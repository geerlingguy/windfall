/*
 * SPDX-License-Identifier: MIT
 * One app's renderer process under test on Linux: starting it, its shared memory, and requests to it. For test_app_copies.c
 * and test_app_rays.c, which say how large the app's memory is (ARENA_BYTES).
 */
#ifndef APP_SIDE_H
#define APP_SIDE_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <linux/futex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "malum_app_proto.h"

enum { PATIENCE = 120 }; /* seconds for a request; the longest takes a few */
struct side {
    struct ma_ctl *ctl;
    uint8_t *data, *mem;
    pid_t pid;
    int id, copies;
};
static uint8_t req[1 << 20];
static uint32_t len;
static void *add(uint32_t type, size_t n) {
    struct ma_cmd *c = memset(req + len, 0, n);
    *c = (struct ma_cmd){type, (uint32_t)n};
    len += (uint32_t)((n + 7) & ~7ul);
    return c;
}
static uint8_t *shared(int id, size_t n) {
    char path[64];
    snprintf(path, sizeof path, "/dev/shm/malum-app-%d", id);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)n)) exit((perror(path), 1));
    uint8_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}
static void unshare(int id) {
    char path[64];
    snprintf(path, sizeof path, "/dev/shm/malum-app-%d", id);
    unlink(path);
}
static void start(struct side *s, const char *gpud, int id, int copies) {
    s->id = id, s->copies = copies;
    s->ctl = (void *)shared(id, MA_DATA + (size_t)MA_DATA_SIZE);
    s->mem = shared(id + 1, ARENA_BYTES);
    s->data = (uint8_t *)s->ctl + MA_DATA;
    s->ctl->pid = (uint32_t)getpid();
    s->ctl->version = MA_VERSION;
    s->ctl->magic = MA_MAGIC;
    if (!(s->pid = fork())) {
        char name[16];
        snprintf(name, sizeof name, "%d", id);
        /* the one with copies can run on a card (test_nvidia.sh) */
        if (!copies || !(getenv("RWA_ZINK") || getenv("RWA_NVC0"))) setenv("RWA_SOFTWARE", "1", 1);
        setenv("MALUM_APP_WARM", "0", 1);
        if (copies) setenv("MALUM_APP_COPIES", "1", 1), setenv("WINDFALL_APP_LATER", "1", 1);
        execl(gpud, gpud, "--serve", name, NULL);
        _exit(1);
    }
}
/* what a renderer without an answer is doing: its threads' states and processor time, and, as it dies of it, its command */
static int stuck(struct side *s) {
    char line[200];
    printf("no answer from the renderer for %d s\n", PATIENCE);
    fflush(stdout);
    snprintf(line, sizeof line, "grep -m1 'model name' /proc/cpuinfo; for t in /proc/%d/task/*; do cut -d' ' -f1-3,14,15 $t/stat; cat $t/wchan; echo; done", (int)s->pid);
    if (system(line)) printf("(and its threads can't be read)\n");
    kill(s->pid, SIGSEGV);
    usleep(500000);
    return 2;
}
/* The request as the plug-in sends it to a renderer that takes MA_DRAW_NEXT; the bytes of it */
static uint32_t shortened(uint8_t *to) {
    struct ma_draw last;
    uint32_t n = 0;
    last.h.type = 0;
    for (uint32_t at = 0; at < len;) {
        const struct ma_cmd *c = (const void *)(req + at);
        const uint32_t bytes = (c->len + 7) & ~7u;
        if (c->type == MA_PASS) last.h.type = 0;
        if (c->type == MA_DRAW && c->len == sizeof last && last.h.type) {
            uint64_t b[MA_DRAW_NEXT_MOST / 8];
            const uint32_t l = ma_draw_less((void *)b, &last, (const void *)c);
            memcpy(to + n, b, l);
            n += l;
        } else {
            memcpy(to + n, c, bytes);
            n += bytes;
            if (c->type == MA_DRAW && c->len == sizeof last) memcpy(&last, c, sizeof last);
        }
        at += bytes;
    }
    return n;
}
static int post(struct side *s) {
    if (s->copies && __atomic_load_n(&s->ctl->nexts, __ATOMIC_ACQUIRE)) /* the other one gets whole draws, and has to draw the same */
        s->ctl->len = shortened(s->data);
    else memcpy(s->data, req, len), s->ctl->len = len;
    uint32_t was = __atomic_load_n(&s->ctl->rep, __ATOMIC_ACQUIRE), want = s->ctl->req + 1;
    __atomic_store_n(&s->ctl->req, want, __ATOMIC_RELEASE);
    syscall(SYS_futex, &s->ctl->req, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
    const time_t began = time(NULL);
    while ((was = __atomic_load_n(&s->ctl->rep, __ATOMIC_ACQUIRE)) != want) {
        struct timespec t = {0, 100000000};
        syscall(SYS_futex, &s->ctl->rep, FUTEX_WAIT, was, &t, NULL, 0);
        int st;
        if (waitpid(s->pid, &st, WNOHANG) == s->pid) return printf("the renderer died (status %x)\n", st), 2;
        if (time(NULL) - began > PATIENCE) return stuck(s);
    }
    if (s->ctl->status) return printf("refused: %s\n", s->ctl->err), 1;
    uint32_t reply = 0; /* the plug-in takes a pipeline of another reply for one that was refused */
    for (uint32_t at = 0; at < len;) {
        const struct ma_cmd *c = (const void *)(req + at);
        const uint32_t t = c->type;
        if (t == MA_COMPUTE_PIPE || t == MA_TILE_PIPE || t == MA_RENDER_PIPE || t == MA_MESH_PIPE) reply = ma_pipe_reply(t);
        at += (c->len + 7) & ~7u;
    }
    if (reply && s->ctl->out_len != reply) return printf("a reply of %u bytes, not %u\n", s->ctl->out_len, reply), 1;
    return 0;
}
static uint32_t rnd(uint32_t n) { return (uint32_t)(((uint64_t)rand() * n) / ((uint64_t)RAND_MAX + 1)); }

static void code(struct ma_code *c, const char *vs, uint32_t vl, const char *fs, uint32_t fl) {
    c->vs_len = vl, c->fs_len = fl;
    snprintf(c->vs, sizeof c->vs, "%s", vs);
    if (fs) snprintf(c->fs, sizeof c->fs, "%s", fs);
}
/* a function linked into a pipeline, the request's last command so far, whose code is `c` */
static void linked(struct ma_cmd *pipe, struct ma_code *c, const char *name, const uint8_t *air, uint32_t n) {
    struct ma_linked l = {n, 0, {0}};
    snprintf(l.name, sizeof l.name, "%s", name);
    memset(req + len, 0, sizeof l + n + 8);
    memcpy(req + len, &l, sizeof l);
    memcpy(req + len + sizeof l, air, n);
    len += (uint32_t)sizeof l + n;
    pipe->len = (uint32_t)(req + len - (uint8_t *)pipe);
    len = (len + 7) & ~7u;
    c->linked++;
}
#endif
