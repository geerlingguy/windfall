// SPDX-License-Identifier: MIT
// Stands in for macOS's IOKit and Windfall's kernel module on Linux, so that Mesa's Intel driver over radeonsi/xe_windfall_drm.c
// runs there (LD_PRELOAD, with that file built in). With WINDFALL_INTEL_CARD=FILE, which `windfall-intel lend` writes, the
// commands go to the real card; each program takes a context that no other has. Otherwise there is none: this follows the page
// table that the driver wrote, checks that the commands are whole and where they lead, and runs nothing.
// At exit it prints "INTEL KERNEL: PASS" or "FAIL" with what it saw.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "windfall_abi.h"
#include "windfall_blocks.h"
#include "windfall_intel.h"

unsigned mach_task_self_;
#if defined(__aarch64__) // device memory: unaligned accesses need help, as on macOS
#include "../../radeonsi/vram_fixup.c"
#else
void vram_fixup_install(void *base, uint64_t size) { (void)base, (void)size; }
#endif

#define IO_BAD 0xe00002c2
#define IO_NO_MEMORY 0xe00002bd
#define IO_BUSY 0xe00002d5
#define IO_TIMEOUT 0xe00002d6
#define IO_NOT_READY 0xe00002d8

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct wf_block blocks[WF_MAX_BLOCKS];
static uint32_t nblocks, problems, pushes, draws, launches;
static uint64_t vram_bytes = 12ull << 30, client_offset = 192ull << 20, client_bytes;
static const uint64_t host_address = 0xb4c00000, host_bytes = 256ull << 20;
static uint8_t *vram, *host;
static bool real;
static volatile uint32_t *regs;
static uint64_t handoff[16];
static int card_file = -1;
static struct context { // by connection, from 1 on
    bool open, mine;
    uint64_t at; // in VRAM
    uint32_t number, sent, before, put;
} contexts[WF_XE_MAX_CONTEXTS];

static void bad(const char *what, uint64_t v) {
    if (problems++ < 40) fprintf(stderr, "INTEL KERNEL: %s (0x%" PRIx64 ")\n", what, v);
}
static volatile uint32_t *word(uint64_t at) { return (volatile uint32_t *)(vram + at); }

static void *map(const char *dir, const char *name, size_t bytes) {
    char path[300];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    const int fd = open(path, O_RDWR | O_SYNC | O_CLOEXEC);
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0) close(fd);
    return p;
}

static bool open_card(void) {
    static bool done, ok;
    if (done) return ok;
    done = true;
    const char *file = getenv("WINDFALL_INTEL_CARD");
    if (!file) {
        vram = mmap(NULL, vram_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        host = mmap(NULL, host_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        client_bytes = vram_bytes - client_offset - (16ull << 20);
        handoff[14] = 64ull << 20, handoff[15] = WF_XE_CONTEXTS(8, 64, 0);
        // a made-up table of the GuC's, in the form that Mesa's intel_hwconfig_types.h describes: key, length, value
        static const uint32_t table[] = {1, 1, 8, 2, 1, 32, 3, 1, 8, 4, 1, 1, 15, 1, 8, 16, 1, 2048, 17, 1, 2048, 18, 1, 2048, 19, 1, 2048, 21, 1, 2048,
                                         30, 1, 4800, 34, 1, 4096, 36, 1, 1500, 38, 1, 3584, 63, 1, 1, 68, 1, 96};
        struct wf_xe_facts f = {.magic = WF_XE_FACTS, .device = 0xe223, .graphics = 2002, .clock = 19200000, .guc = {1, 29, 2}, .geometry = {~0u},
                                .compute = {~0u}, .units = 0xff, .l3 = ~0u, .dwords = sizeof table / 4};
        memcpy(f.table, table, sizeof table);
        for (uint32_t i = 1; i < 8; i++) {
            memcpy(vram + handoff[14] + i * WF_XE_CONTEXT_BYTES + WF_XE_CONTEXT_FACTS, &f, sizeof f);
            *word(handoff[14] + i * WF_XE_CONTEXT_BYTES + WF_XE_CONTEXT_FENCE) = i * 7; // numbers go on from the last program's
        }
        return ok = vram != MAP_FAILED && host != MAP_FAILED;
    }
    char dir[200];
    FILE *f = fopen(file, "r");
    ok = f && fscanf(f, "pci %199s", dir) == 1;
    for (int i = 0; ok && i < 16; i++) ok = fscanf(f, "%" SCNx64, &handoff[i]) == 1;
    if (f) fclose(f);
    if (!ok || handoff[8] != WF_XE_CARD) return fprintf(stderr, "INTEL KERNEL: %s is not a card's\n", file), ok = false;
    card_file = open(file, O_RDWR | O_CLOEXEC);
    real = true;
    vram_bytes = handoff[6] + handoff[7];
    const uint32_t count = handoff[15] & 255;
    client_bytes = handoff[7] / (count - 1) & ~0xffffffull; // 1 GiB and more
    regs = map(dir, "resource0", 16 << 20);
    vram = map(dir, "resource2", vram_bytes); // not write-combined: test/vram_store.c
    if (regs == MAP_FAILED || vram == MAP_FAILED || card_file < 0) return perror("INTEL KERNEL: can't map the card"), ok = false;
    return ok;
}

static uint32_t fence(const struct context *c) { return *word(c->at + WF_XE_CONTEXT_FENCE); }

static bool take_context(struct context *c) {
    const uint32_t count = handoff[15] & 255, first = handoff[15] >> 8 & 0xffff;
    for (uint32_t i = 1; i < count; i++) {
        bool taken = false;
        for (uint32_t k = 0; k < WF_XE_MAX_CONTEXTS; k++) taken |= contexts[k].mine && contexts[k].number == first + i;
        if (taken) continue;
        if (real) {
            struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 1000 + i, .l_len = 1};
            if (fcntl(card_file, F_OFD_SETLK, &l)) continue;
            if (!client_offset || client_offset == 192ull << 20) client_offset = handoff[6] + (i - 1) * client_bytes;
        }
        c->at = handoff[14] + i * WF_XE_CONTEXT_BYTES, c->number = first + i, c->mine = true;
        if (*word(c->at + WF_XE_CONTEXT_FENCE + WF_XE_LOST)) continue;
        c->before = c->sent = fence(c);
        c->put = *word(c->at + WF_XE_CONTEXT_TAIL) / (WF_XE_JOB_DWORDS * 4);
        for (uint32_t k = 0; k < 4096; k += 4) *word(c->at + WF_XE_CONTEXT_ROOT + k) = 0;
        return true;
    }
    return c->mine = false;
}

// --- the real card: as push_context() and schedule() in kernel/windfall_accel.cpp
static int card_push(struct context *c, uint64_t batch) {
    if (*word(c->at + WF_XE_CONTEXT_FENCE + WF_XE_LOST)) return (int)IO_NOT_READY;
    if (c->sent - fence(c) >= WF_XE_JOBS - 1) return (int)IO_BUSY;
    flock(card_file, LOCK_EX); // the GuC's queue is everyone's
    const uint64_t state = handoff[10], queue = state + WF_XE_SEND_QUEUE;
    uint32_t tail = *word(state + WF_XE_SEND_TAIL), m[WF_XE_SCHEDULE_DWORDS];
    const uint32_t head = *word(state + WF_XE_SEND_HEAD), room = (head - tail - 1) & (WF_XE_SEND_DWORDS - 1);
    int r = *word(state + WF_XE_SEND_STATE) ? (int)IO_NOT_READY : room < 64 ? (int)IO_BUSY : 0;
    if (!r) {
        uint32_t job[WF_XE_JOB_DWORDS] = {0};
        const uint32_t ggtt = handoff[15] >> 32, offset = c->at - handoff[14];
        wf_xe_job(job, 0, 1, batch, 0, ggtt + offset + WF_XE_CONTEXT_FENCE, ++c->sent);
        for (uint32_t i = 0; i < WF_XE_JOB_DWORDS; i++) *word(c->at + (c->put * WF_XE_JOB_DWORDS + i) * 4) = job[i];
        (void)*word(c->at);
        c->put = (c->put + 1) % WF_XE_JOBS;
        *word(c->at + WF_XE_CONTEXT_TAIL) = c->put * WF_XE_JOB_DWORDS * 4;
        (void)*word(c->at + WF_XE_CONTEXT_TAIL);
        if (tail + WF_XE_SCHEDULE_DWORDS > WF_XE_SEND_DWORDS) {
            for (; tail < WF_XE_SEND_DWORDS; tail++) *word(queue + tail * 4) = 0;
            tail = 0;
        }
        wf_xe_message(m, c->sent, WF_XE_SCHEDULE, 1);
        m[WF_XE_MESSAGE_DWORDS] = c->number;
        for (uint32_t i = 0; i < WF_XE_SCHEDULE_DWORDS; i++) *word(queue + (tail + i) * 4) = m[i];
        (void)*word(queue);
        *word(state + WF_XE_SEND_TAIL) = (tail + WF_XE_SCHEDULE_DWORDS) % WF_XE_SEND_DWORDS;
        (void)*word(state + WF_XE_SEND_TAIL);
        __sync_synchronize();
        regs[WF_XE_NOTIFY / 4] = 0;
    }
    flock(card_file, LOCK_UN);
    return r;
}

// --- no card
static uint8_t *at_address(const struct context *c, uint64_t address) { // as the card's own walk
    uint64_t table = c->at + WF_XE_CONTEXT_ROOT;
    for (int level = 4;; level--) {
        const uint32_t shift = 12 + 9 * level;
        const uint64_t e = *(uint64_t *)(vram + table + (address >> shift & 511) * 8);
        if (!(e & 1)) return NULL;
        const bool leaf = !level || e & 1 << 7;
        if (!leaf || level > 2) {
            if (leaf || (e & 0xfff) != 0x1b) return bad("a table's entry", e), NULL;
            table = e & 0xffffffffff000ull;
            if (table < client_offset || table >= client_offset + client_bytes) return bad("a table that isn't the program's", e), NULL;
            continue;
        }
        if (e & 1 << 9) return NULL;
        const uint64_t at = (e & 0xffffffffff000ull & ~((1ull << shift) - 1)) + (address & ((1ull << shift) - 1));
        if (e & 1 << 11) return at >= client_offset && at < client_offset + client_bytes ? vram + at : (bad("memory that isn't the program's", at), NULL);
        return at >= host_address && at < host_address + host_bytes ? host + (at - host_address) : (bad("memory that isn't the host's", at), NULL);
    }
}

static void follow(const struct context *c, uint64_t at, int depth) {
    uint32_t last = 0;
    for (uint32_t n = 0; n < 4000000; n++) {
        uint32_t w[8] = {0};
        for (uint32_t i = 0; i < 8; i++) {
            const uint32_t *p = (const uint32_t *)at_address(c, at + i * 4);
            if (!p && !i) return bad("commands at an address without memory", at);
            if (p) w[i] = *p;
        }
        const uint32_t op = w[0] >> 23;
        uint32_t size;
        if (!(w[0] >> 29)) { // MI
            if (op == 0x0a) return; // MI_BATCH_BUFFER_END
            if (op == 0x31) { // MI_BATCH_BUFFER_START
                const uint64_t to = (w[1] | (uint64_t)w[2] << 32) & 0xffffffffffffull;
                if (!(w[0] >> 22 & 1)) { at = to; continue; }
                if (depth > 2) return bad("commands nested too deep", at);
                follow(c, to, depth + 1);
            }
            size = op < 0x10 ? 1 : (w[0] & 0xff) + 2;
            if (op == 0x20 && !at_address(c, w[1] | (uint64_t)(w[2] & 0xffff) << 32)) bad("a number stored where no memory is", w[1] | (uint64_t)w[2] << 32);
        } else if (w[0] >> 29 == 3) { // 3D
            const uint32_t what = w[0] >> 16;
            size = what == 0x6904 || what == 0x680b ? 1 : (w[0] & 0xff) + 2; // PIPELINE_SELECT, 3DSTATE_VF_STATISTICS
            const bool draw = what >> 8 == 0x7b, launch = what == 0x7208;
            if ((draw && !draws++) || (launch && !launches++)) fprintf(stderr, "INTEL KERNEL: no card, but commands that %s\n", draw ? "draw" : "start kernels");
        } else if (w[0] >> 29 == 2 || w[0] >> 26 == 0x2b) { // the blitter's, on the render engine too, and RESOURCE_BARRIER
            size = (w[0] & 0xff) + 2;
        } else {
            return bad("no command, after this one", (uint64_t)w[0] << 32 | last);
        }
        last = w[0];
        at += size * 4;
    }
    bad("commands without an end", at);
}

// --- IOKit
void *IOServiceMatching(const char *name) { return (void *)name; }
void *IOServiceNameMatching(const char *name) { return (void *)name; }
unsigned IOServiceGetMatchingService(unsigned port, void *matching) { return (void)port, matching && open_card() ? 1 : 0; }
int IOObjectRelease(unsigned o) { return (void)o, 0; }
int IOServiceOpen(unsigned service, unsigned task, uint32_t type, unsigned *connect) {
    (void)service, (void)task, (void)type;
    for (uint32_t i = 1; i < WF_XE_MAX_CONTEXTS; i++)
        if (!contexts[i].open) return contexts[i] = (struct context){.open = true}, *connect = i, 0;
    return (int)IO_BAD;
}
int IOServiceClose(unsigned c) {
    if (c >= WF_XE_MAX_CONTEXTS || !contexts[c].open) return bad("closed twice", c), (int)IO_BAD;
    if (contexts[c].mine && !real && contexts[c].sent != fence(&contexts[c])) bad("closed at work", c);
    return contexts[c].open = contexts[c].mine = false, 0;
}

int IOConnectMapMemory64(unsigned c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt) {
    (void)c, (void)task, (void)opt;
    if (type != WF_MAP_VRAM && (type != WF_MAP_HOST_WINDOW || real)) return (int)IO_BAD;
    *addr = (uintptr_t)(type == WF_MAP_VRAM ? vram : host), *size = type == WF_MAP_VRAM ? vram_bytes : host_bytes;
    return 0;
}

int IOConnectCallMethod(unsigned id, uint32_t sel, const uint64_t *in, uint32_t nin, const void *data, size_t bytes, uint64_t *out,
                        uint32_t *nout, void *data_out, size_t *bytes_out) {
    static const uint8_t kIn[WF_SEL_COUNT] = {[WF_SEL_WAIT] = 2, [WF_SEL_ALLOC] = 2, [WF_SEL_FREE] = 1, [WF_SEL_PUSH] = 1};
    static const uint8_t kOut[WF_SEL_COUNT] = {[WF_SEL_INFO] = 9, [WF_SEL_WAIT] = 1, [WF_SEL_ALLOC] = 1, [WF_SEL_HOST] = 2, [WF_SEL_PUSH] = 1};
    (void)data_out, (void)bytes_out;
    if (sel >= WF_SEL_COUNT || nin < kIn[sel] || (kOut[sel] && (!nout || *nout < kOut[sel])) || id >= WF_XE_MAX_CONTEXTS || !contexts[id].open) return (int)IO_BAD;
    struct context *c = &contexts[id];
    int r = 0;
    pthread_mutex_lock(&lock);
    switch (sel) {
    case WF_SEL_INFO: {
        if (real && !c->mine) take_context(c); // which part of the memory is this program's depends on it
        const uint64_t v[9] = {0, vram_bytes, vram_bytes >> 20, 1ull << 40, client_offset, client_bytes, 0, WF_ABI_VERSION,
                               (real ? 0 : WF_CAP_HOST_WINDOW) | WF_CAP_COHERENT | WF_CAP_IDS | WF_CAP_INTEL | WF_CAP_CHANNELS};
        memcpy(out, v, sizeof v);
        break;
    }
    case WF_SEL_HOST: out[0] = real ? 0 : host_address, out[1] = real ? 0 : host_bytes; break;
    case WF_SEL_ALLOC: {
        const bool h = in[1] & WF_ALLOC_HOST, top = !h && in[1] & WF_ALLOC_TOP;
        const uint64_t lo = h ? WF_HOST_OFFSET : client_offset, hi = h ? WF_HOST_OFFSET + host_bytes : client_offset + client_bytes;
        r = in[0] && !(h && real) && wf_blocks_alloc(blocks, &nblocks, &lock, (in[0] + 0xffff) & ~0xffffull, lo, hi, top, out) ? 0 : (int)IO_NO_MEMORY;
        if (!r && !real && !h) *(uint64_t *)(vram + *out) = 0xdeadbeefdeadbeefull; // what an earlier program left
        break;
    }
    case WF_SEL_FREE: wf_blocks_free(blocks, &nblocks, &lock, in[0], 0); break;
    case WF_SEL_PUSH:
        if (!c->mine && !take_context(c)) r = (int)0xe00002be; // kIOReturnNoResources
        else if (!bytes) out[0] = c->at + WF_XE_CONTEXT_ROOT;
        else if (bytes != 8 || in[0]) r = (int)IO_BAD;
        else if (real) r = card_push(c, *(const uint64_t *)data);
        else follow(c, *(const uint64_t *)data, 0), *word(c->at + WF_XE_CONTEXT_FENCE) = ++c->sent;
        if (!r && bytes) out[0] = c->sent - c->before, pushes++;
        break;
    case WF_SEL_WAIT: {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        const uint64_t start = (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
        pthread_mutex_unlock(&lock);
        while ((int32_t)(fence(c) - c->before - (uint32_t)in[0]) < 0 && !r) {
            if (*word(c->at + WF_XE_CONTEXT_FENCE + WF_XE_LOST)) break;
            usleep(20);
            clock_gettime(CLOCK_MONOTONIC, &t);
            if ((uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000 - start >= in[1]) r = (int)IO_TIMEOUT;
        }
        pthread_mutex_lock(&lock);
        out[0] = fence(c) - c->before;
        break;
    }
    default: r = (int)IO_BAD;
    }
    if (nout) *nout = kOut[sel];
    pthread_mutex_unlock(&lock);
    return r;
}

__attribute__((destructor)) static void report(void) {
    if (pushes) fprintf(stderr, "INTEL KERNEL: %s, %u batches, %u draws, %u launches\n", problems ? "FAIL" : "PASS", pushes, draws, launches);
}
