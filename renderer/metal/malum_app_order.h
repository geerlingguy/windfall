/*
 * SPDX-License-Identifier: MIT
 * Command buffers of different queues that use the same IOSurface run in the order they were committed.
 * Each queue has its own thread, and a texture over an IOSurface is a private copy that is filled before a run and
 * written back after it. Without this, a window's frame could be read before the queue that draws it has written it.
 *
 * Only command buffers that use an IOSurface are listed, so other work takes no lock. A command buffer waits only for
 * ones that were committed before it, so two cannot wait for each other. What an earlier one can wait for besides that
 * is an event, maybe one that a later command buffer signals: a queue that waits for an event holds nobody up. Every
 * wait ends after a while in any case.
 *
 * The includer defines MA_ORDER_LOCK(), MA_ORDER_UNLOCK(), MA_ORDER_SLEEP(address, value, ns), MA_ORDER_WAKE(address)
 * and MA_ORDER_NOW() in ns. Used by MalumAppMetal.m and renderer/test/test_app_order.c.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct ma_order_use { uint32_t surface; int wrote; };
struct ma_order {
    struct ma_order *next;
    uint32_t *stalled; /* its queue's count, which also tells queues apart */
    const struct ma_order_use *use;
    unsigned n; /* 0: not listed */
};
static struct {
    struct ma_order *first;
    uint32_t change, sleepers;
} gOrder;

#define MA_ORDER_WRITER 1000000000ull /* how long to wait for an earlier writer, in ns */
#define MA_ORDER_READER 100000000ull  /* and for an earlier reader, before writing */

static void ma_order_changed(void) { /* with the lock */
    __atomic_add_fetch(&gOrder.change, 1, __ATOMIC_RELEASE); /* the sleepers look at it without the lock */
    if (gOrder.sleepers) MA_ORDER_WAKE(&gOrder.change);
}
/* at commit, in commit order; o and use stay until ma_order_done */
static void ma_order_add(struct ma_order *o, uint32_t *stalled, const struct ma_order_use *use, unsigned n) {
    *o = (struct ma_order){NULL, stalled, use, n};
    if (!n) return;
    MA_ORDER_LOCK();
    struct ma_order **at = &gOrder.first;
    while (*at) at = &(*at)->next;
    *at = o;
    MA_ORDER_UNLOCK();
}
/* 2: an earlier command buffer of another queue still has to write what o uses; 1: only to read what o writes */
static int ma_order_blocked(const struct ma_order *o) { /* with the lock */
    int most = 0;
    for (const struct ma_order *e = gOrder.first; e && e != o; e = e->next) {
        if (e->stalled == o->stalled || *e->stalled) continue;
        for (unsigned i = 0; i < e->n; i++)
            for (unsigned k = 0; k < o->n; k++) {
                if (e->use[i].surface != o->use[k].surface) continue;
                int now = e->use[i].wrote ? 2 : o->use[k].wrote ? 1 : 0;
                if (now > most) most = now;
            }
    }
    return most;
}
/* before o runs; 0 when it gave up waiting for an earlier writer */
static int ma_order_wait(struct ma_order *o) {
    if (!o->n) return 1;
    uint64_t start = 0;
    int why;
    MA_ORDER_LOCK();
    while ((why = ma_order_blocked(o))) {
        uint64_t now = MA_ORDER_NOW(), most = why == 2 ? MA_ORDER_WRITER : MA_ORDER_READER;
        if (!start) start = now;
        if (now - start >= most) break;
        uint32_t seen = gOrder.change;
        gOrder.sleepers++;
        MA_ORDER_UNLOCK();
        MA_ORDER_SLEEP(&gOrder.change, seen, most - (now - start));
        MA_ORDER_LOCK();
        gOrder.sleepers--;
    }
    MA_ORDER_UNLOCK();
    return why != 2;
}
/* o's surfaces have their pixels */
static void ma_order_done(struct ma_order *o) {
    if (!o->n) return;
    MA_ORDER_LOCK();
    for (struct ma_order **at = &gOrder.first; *at; at = &(*at)->next)
        if (*at == o) {
            *at = o->next;
            break;
        }
    o->n = 0;
    ma_order_changed();
    MA_ORDER_UNLOCK();
}
/* a queue starts (1) or stops (-1) waiting for an event */
static void ma_order_stall(uint32_t *stalled, int by) {
    MA_ORDER_LOCK();
    *stalled += (uint32_t)by;
    ma_order_changed();
    MA_ORDER_UNLOCK();
}
