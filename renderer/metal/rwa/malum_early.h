/* SPDX-License-Identifier: MIT
 * malum_early.h - comparisons ahead of the draws that need them. The app may have written any buffer that it can see before it
 * commits a command buffer, so the first draw that reads one compares it with the card's copy. A game does that for hundreds
 * of buffers, nearly all unchanged, and on a processor with many slow cores it takes a quarter of the thread that draws.
 * When a request comes, one helper looks through its draws for buffers, and all of them compare what the last requests
 * compared of each. Only "nothing changed" counts, and only for that request: for all else the thread compares as ever.
 * Helpers only read. They stop before an object is made or freed, and before the request's bytes go.
 * Included by malum_appd.c, which has the objects. */
#pragma once
#include <pthread.h>
#include <unistd.h>

#define EARLY_MOST (2u << 20)   /* bytes of one buffer */
#define EARLY_PART 65536u       /* ... after which a helper looks whether it has to stop */
#define EARLY_LIST 8192
#define EARLY_MEMBERS 64
static struct {
    int threads;                /* helpers; 0 off */
    unsigned req;               /* counts requests */
    uint32_t least;             /* bytes of a request: a shorter one is done before the helpers are awake */
    uint32_t commits;           /* of the app, when this request came */
    uint64_t saved, saved_bytes;
    uint32_t members[EARLY_MEMBERS], member; /* buffers found through others, which no draw names */
    pthread_mutex_t mu;
    pthread_cond_t work, idle;
    unsigned round;
    int busy, open;             /* open: a round is going on, as the thread that draws sees it */
    /* atomic, of the round */
    int stop, scanner, scanned;
    uint32_t n, next;
    const uint8_t *in;
    uint32_t len;
    struct obj *list[EARLY_LIST];
} early = {.req = 1, .mu = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER};

static int early_stopped(void) { return __atomic_load_n(&early.stop, __ATOMIC_RELAXED); }
/* helper: into the list, if it isn't there and was compared before */
static void early_list(uint32_t id, uint32_t commit) {
    struct obj *o = id && id < n_objs ? objs[id] : NULL;
    if (!o || o->kind != K_BUFFER || o->early_listed == early.req) return;
    o->early_listed = early.req;
    const uint64_t to = __atomic_load_n(&o->early[1], __ATOMIC_ACQUIRE);
    if (!to || o->hidden || early.n >= EARLY_LIST) return;
    if (commit && o->covers && (int32_t)(o->covers - commit) >= 0) return; /* in_already(), as far as can be told here */
    early.list[early.n] = o;
    __atomic_store_n(&early.n, early.n + 1, __ATOMIC_RELEASE);
}
static void early_stage(const struct ma_stage *s, uint32_t commit) {
    for (unsigned i = 0; i < MA_BUFS; i++)
        if (s->buf[i].id) early_list(s->buf[i].id, commit);
}
static void early_scan(void) {
    static struct ma_draw last; /* one helper scans at a time */
    uint32_t commit = 0;
    last.h.type = 0;
    for (unsigned i = 0; i < EARLY_MEMBERS; i++) early_list(early.members[i], 0);
    for (uint32_t at = 0; at + sizeof(struct ma_cmd) <= early.len && !early_stopped();) {
        const struct ma_cmd *c = (const void *)(early.in + at);
        if (c->len < sizeof *c || c->len > early.len - at) break;
        if (c->type == MA_BEGIN) commit = c->len >= sizeof(struct ma_begin) ? ((const struct ma_begin *)c)->commit : 0;
        if (c->type == MA_DRAW && c->len >= MA_DRAW_LEAST) {
            const struct ma_draw *m = (const void *)c;
            if (m->index_type != ~0u) early_list(m->index, commit);
            early_stage(&m->v, commit), early_stage(&m->f, commit);
            if (c->len >= sizeof last) last = *m;
            else last.h.type = 0;
        }
        if (c->type == MA_DRAW_NEXT && last.h.type && c->len >= sizeof(struct ma_draw_next)) {
            const struct ma_draw_next *m = (const void *)c;
            if (ma_draw_more(&last, m)) break;
            if (last.index_type != ~0u) early_list(last.index, commit);
            early_stage(&last.v, commit), early_stage(&last.f, commit);
        }
        if (c->type == MA_DISPATCH && c->len >= sizeof(struct ma_dispatch)) early_stage(&((const struct ma_dispatch *)c)->s, commit);
        at += (c->len + 7) & ~7u;
    }
    __atomic_store_n(&early.scanned, 1, __ATOMIC_RELEASE);
}
static void early_compare(struct obj *o) {
    const uint64_t from = o->early[0] & ~4095ull, to = o->early[1];
    if (from >= to || to > o->size || to - from > EARLY_MOST) return;
    for (uint64_t at = from; at < to; at += EARLY_PART)
        if (early_stopped() || !rwa_buffer_same(o->buf, at, MIN2(at + EARLY_PART, to))) return;
    o->same[0] = from, o->same[1] = to;
    __atomic_store_n(&o->early_same, early.req, __ATOMIC_RELEASE);
}
static void *early_helper(void *arg) {
    unsigned round = 0;
    pthread_mutex_lock(&early.mu);
    for (;;) {
        while (early.round == round) pthread_cond_wait(&early.work, &early.mu);
        round = early.round;
        pthread_mutex_unlock(&early.mu);
        if (!__atomic_exchange_n(&early.scanner, 1, __ATOMIC_RELAXED)) early_scan();
        while (!early_stopped()) {
            const int whole = __atomic_load_n(&early.scanned, __ATOMIC_ACQUIRE); /* before the number */
            uint32_t i = __atomic_load_n(&early.next, __ATOMIC_RELAXED);
            if (i < __atomic_load_n(&early.n, __ATOMIC_ACQUIRE)) {
                if (__atomic_compare_exchange_n(&early.next, &i, i + 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) early_compare(early.list[i]);
            } else if (whole) break;
            else sched_yield();
        }
        pthread_mutex_lock(&early.mu);
        if (!--early.busy) pthread_cond_signal(&early.idle);
    }
    return arg;
}
/* WINDFALL_APP_EARLY=N: N helpers, 0 none. Else only where there are cores to spare: on an M4 comparing is quick */
static int early_on(void) {
    static int on = -1;
    if (on >= 0) return on;
    const char *want = getenv("WINDFALL_APP_EARLY");
    int n = want ? atoi(want) : sysconf(_SC_NPROCESSORS_ONLN) >= 32 ? 3 : 0;
    if (!copies || replaying) n = 0;
    early.least = want ? 0 : 16384;
    for (int i = 0; i < n && i < 16; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, early_helper, NULL)) break;
        pthread_detach(t);
        early.threads++;
    }
    return on = early.threads > 0;
}
/* a request has come, whole */
static void early_start(const uint8_t *in, uint32_t len) {
    if (!++early.req) early.req = 1;
    if (!early_on() || len < early.least) return;
    early.commits = __atomic_load_n(&ctl->commits, __ATOMIC_ACQUIRE); /* before any byte is compared */
    pthread_mutex_lock(&early.mu);
    early.in = in, early.len = len;
    early.stop = early.scanner = early.scanned = 0, early.n = early.next = 0;
    early.busy = early.threads, early.open = 1;
    early.round++;
    pthread_cond_broadcast(&early.work);
    pthread_mutex_unlock(&early.mu);
}
/* until no helper reads an object or the request */
static void early_quiet(void) {
    if (!early.open) return;
    early.open = 0;
    __atomic_store_n(&early.stop, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&early.mu);
    while (early.busy) pthread_cond_wait(&early.idle, &early.mu);
    pthread_mutex_unlock(&early.mu);
}
/* what was compared of a buffer, for the requests after this one */
static void early_note(struct obj *o, uint64_t from, uint64_t to) {
    if (!early.threads) return;
    if (o->early_at == early.req) {
        o->now[0] = MIN2(o->now[0], from), o->now[1] = MAX2(o->now[1], to);
        return;
    }
    if (o->early_at) o->early[0] = o->now[0];
    else o->early[0] = from;
    __atomic_store_n(&o->early[1], o->early_at ? o->now[1] : to, __ATOMIC_RELEASE);
    o->now[0] = from, o->now[1] = to, o->early_at = early.req;
}
static void early_member(uint32_t id) {
    if (!early.threads) return;
    for (unsigned i = 0; i < EARLY_MEMBERS; i++)
        if (early.members[i] == id) return;
    early.members[early.member++ % EARLY_MEMBERS] = id;
}
/* 1 if a helper found these bytes unchanged since the request came */
static int early_found(struct obj *o, uint64_t from, uint64_t to) {
    if (!early.threads || __atomic_load_n(&o->early_same, __ATOMIC_ACQUIRE) != early.req || o->early_stop == early.req ||
        o->same[0] > (from & ~4095ull) || o->same[1] < to) return 0;
    if (o->covers && (int32_t)(o->covers - early.commits) > 0) o->covers = early.commits; /* not what was committed since */
    early.saved++, early.saved_bytes += to - from;
    early_note(o, from, to);
    return 1;
}
