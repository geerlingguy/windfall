/* SPDX-License-Identifier: MIT
 * malum_mirror.h - the renderer's frames on the card's own outputs, without a copy to the CPU (WINDFALL_MIRROR).
 *
 * The protocol of include/rx_scanout.h: each finished screen is converted
 * into one of five BGRA buffers in this process's VRAM and published, and windfall-amdgpu's mirror (`desktop --scanout`,
 * root) flips the display to it. While no mirror is alive, frames go to WindowServer through the CPU as before.
 * Needs no root here. Included by malum_gpud.c. */
#include "rx_scanout.h"
#include <mach/mach_time.h>

unsigned ac_windfall_scanout_alloc(uint64_t bytes, uint64_t *mc); /* ac_windfall_drm.c */

static struct {
    int state; /* 0: not set up, 1: ready, -1: cannot */
    RvRxsFile *file;
    const RvRxsAck *ack;
    struct rwa_texture *buf[RV_RXS_BUFFERS];
    unsigned w, h;
    uint64_t seq;
    double retry_at;
    double at; /* when the buffers were set up */
    uint64_t shown[2]; /* fences of the last two frames published before the GPU finished them */
} mir;

/* Presents answered by the request reader, before the frame's draws are done: WindowServer then prepares its next frame
 * meanwhile. Such a frame gets its number at once (RvRxsFile.promised). One at a time: with one waiting, the next present
 * is answered when it is done. */
static struct {
    pthread_mutex_t mu;
    int ok;            /* the last screen was published ahead of the GPU: the next will be too */
    uint64_t newest;   /* the last frame number given out */
    uint64_t waiting;  /* the frame answered and not published yet (0: none) */
    unsigned long long n;
} prom = {.mu = PTHREAD_MUTEX_INITIALIZER};

static int mirror_beats(void) {
    const uint64_t beat = __atomic_load_n(&mir.ack->beat, __ATOMIC_ACQUIRE), now = mach_absolute_time();
    return beat && (now < beat || now - beat < RV_RXS_BEAT_TICKS);
}

/* On the reader thread. 1: answer this present now. */
static int mirror_test(void) { /* TEST ONLY: /private/tmp/windfall-test starting with n: WindowServer waits for each frame */
    static double next;
    static int now;
    const double t = now_ms();
    if (t < next) return now;
    next = t + 200;
    char b[8] = "";
    FILE *f = fopen("/private/tmp/windfall-test", "r");
    if (f) {
        if (!fgets(b, sizeof b, f)) b[0] = 0;
        fclose(f);
    }
    if (now != (b[0] == 'n')) printf("TEST: %s\n", now ? "early again" : "no early");
    return now = b[0] == 'n';
}
static int mirror_promise(const struct mg_present *m) {
    if (mirror_test()) return 0;
    int yes = 0;
    pthread_mutex_lock(&prom.mu);
    if (prom.ok && !prom.waiting && m->slot && m->surface && !m->dw && m->w == mir.w && m->h == mir.h && mirror_beats()) {
        prom.waiting = ++prom.newest;
        prom.n++;
        mir.file->surface[prom.waiting % RV_RXS_RING] = m->surface;
        __atomic_store_n(&mir.file->promised, prom.waiting, __ATOMIC_RELEASE);
        yes = 1;
    }
    pthread_mutex_unlock(&prom.mu);
    return yes;
}

/* The present being drawn: whether it was answered already */
static int mirror_promised(void) {
    pthread_mutex_lock(&prom.mu);
    const int yes = prom.waiting != 0;
    pthread_mutex_unlock(&prom.mu);
    return yes;
}

/* After a present. ahead: the next one may be answered early. */
static void mirror_settle(int ahead) {
    static double at;
    static int late; /* /private/tmp/windfall_rx_scanout_late: answer when done, to compare */
    if (now_ms() - at > 500) {
        at = now_ms();
        late = access("/private/tmp/windfall_rx_scanout_late", F_OK) == 0;
    }
    pthread_mutex_lock(&prom.mu);
    prom.waiting = 0;
    prom.ok = ahead && !late && mir.ack->promises;
    pthread_mutex_unlock(&prom.mu);
}

/* a new client: nothing it sent is waiting */
static void mirror_forget(void) {
    pthread_mutex_lock(&prom.mu);
    prom.waiting = 0;
    prom.ok = 0;
    pthread_mutex_unlock(&prom.mu);
}

/* the mirror's heartbeat is fresh */
static int mirror_alive(void) {
    if (!mir.ack) {
        if (now_ms() < mir.retry_at) return 0;
        mir.retry_at = now_ms() + 500;
        int fd = open(RV_RXS_ACK_PATH, O_RDONLY | O_NOFOLLOW);
        struct stat st;
        if (fd < 0) return 0;
        void *m = !fstat(fd, &st) && st.st_size >= RV_RXS_FILE_BYTES
                      ? mmap(NULL, RV_RXS_FILE_BYTES, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
        close(fd);
        if (m == MAP_FAILED) return 0;
        mir.ack = m;
    }
    if (mir.ack->magic != RV_RXS_ACK_MAGIC || mir.ack->version != RV_RXS_VERSION) return 0;
    return mirror_beats();
}

static int mirror_setup(const struct tex *e) {
    char why[300] = "";
    const unsigned pitch = (e->w * 4 + 255) & ~255u, step = (pitch * e->h + (1u << 20) - 1) >> 20; /* MiB each */
    uint64_t mc = 0;
    mir.state = -1;
    const unsigned at = ac_windfall_scanout_alloc((uint64_t)step * RV_RXS_BUFFERS << 20, &mc);
    if (!at) {
        printf("mirror: no VRAM for %u scanout buffers\n", RV_RXS_BUFFERS);
        return 0;
    }
    struct rwa_texture_shape sh = {.pixel_format = 80, /* BGRA8Unorm: the screen's halves are gamma-encoded */
                                   .type = 2, .width = e->w, .height = e->h, .depth = 1, .array_length = 1,
                                   .mip_levels = 1, .sample_count = 1, .usage = 1 | 4};
    for (unsigned i = 0; i < RV_RXS_BUFFERS; i++) {
        mir.buf[i] = rwa_texture_from_surface(dev, &sh, (int)(at + i * step), 0, pitch, why, sizeof why);
        if (!mir.buf[i]) {
            printf("mirror: scanout buffer %u: %s\n", i, why);
            return 0;
        }
    }
    int fd = mir.file ? -1 : open(RV_RXS_PATH, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
    void *m = mir.file ? (void *)mir.file : MAP_FAILED;
    if (fd >= 0 && !ftruncate(fd, RV_RXS_FILE_BYTES))
        m = mmap(NULL, RV_RXS_FILE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0) fchmod(fd, 0644), close(fd);
    if (m == MAP_FAILED) {
        printf("mirror: cannot write %s: %s\n", RV_RXS_PATH, strerror(errno));
        return 0;
    }
    RvRxsFile *f = mir.file = m;
    __atomic_store_n(&f->active, 0u, __ATOMIC_SEQ_CST);
    f->head = f->promised = f->other = 0;
    memset(f->ring, 0, sizeof f->ring);
    memset(f->rect, 0, sizeof f->rect);
    memset(f->surface, 0, sizeof f->surface);
    memset(f->owner, 0, sizeof f->owner);
    for (unsigned i = 0; i < RV_RXS_BUFFERS; i++) f->mc[i] = mc + ((uint64_t)i * step << 20);
    f->pid = getpid();
    f->width = e->w, f->height = e->h, f->pitch = pitch, f->format = 0;
    f->version = RV_RXS_VERSION, f->magic = RV_RXS_MAGIC;
    __atomic_store_n(&f->generation, mach_absolute_time(), __ATOMIC_SEQ_CST);
    __atomic_store_n(&f->active, 1u, __ATOMIC_SEQ_CST);
    mir.w = e->w, mir.h = e->h;
    mir.at = now_ms();
    mir.state = 1;
    printf("mirror: %ux%u screens go to %u scanout buffers at MC 0x%llx, without the CPU\n", e->w, e->h,
           RV_RXS_BUFFERS, (unsigned long long)mc);
    return 1;
}

/* The desktop got another size: new buffers for it. Only while the mirror follows none of ours, so nothing on screen is
 * taken away, and a second screen of another size doesn't take the buffers from the first: the mirror looks whether
 * `surface` is what the host's display shows, and lets go of them then. */
static int mirror_resize(const struct tex *e, uint32_t surface) {
    char why[300] = "";
    if (__atomic_load_n(&mir.ack->generation, __ATOMIC_ACQUIRE) == mir.file->generation) {
        __atomic_store_n(&mir.file->other, (uint64_t)surface, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&mir.file->active, 0u, __ATOMIC_SEQ_CST);
    if (rwa_finish(dev, why, sizeof why)) printf("mirror: %s\n", why);
    for (unsigned i = 0; i < RV_RXS_BUFFERS; i++) {
        if (mir.buf[i]) rwa_texture_destroy(mir.buf[i]);
        mir.buf[i] = NULL;
    }
    pthread_mutex_lock(&prom.mu); /* the reader thread compares sizes */
    prom.ok = 0;
    mir.w = mir.h = 0;
    pthread_mutex_unlock(&prom.mu);
    mir.seq = 0;
    return mirror_setup(e);
}

/* Whether the next screen can be published before the GPU has finished it. MALUM_GPU_WAIT=1, to compare: never. */
static int mirror_ahead(void) {
    static int off = -1;
    if (off < 0) off = getenv("MALUM_GPU_WAIT") || getenv("MALUM_GPU_SYNC") || getenv("MALUM_GPU_DUMP");
    return !off && !mirror_test() && mir.state > 0 && mirror_alive();
}

/* At most two frames wait for the GPU: more would only add delay */
static void mirror_pace(void) {
    if (mir.shown[0]) ac_windfall_wait(mir.shown[0]);
}

/* Publish this screen, of which x, y, w, h changed since its last present. With `fence`, without waiting for the GPU:
 * it gets the fence the frame is ready at, which the mirror checks before it shows the frame. 1 when the mirror shows it; 0 leaves it to the copy through the CPU. */
static int mirror_present(const struct tex *e, uint32_t surface, unsigned x, unsigned y, unsigned w, unsigned h,
                          uint64_t *fence) {
    static int want = -1;
    static unsigned missed; /* the last screen went through the CPU: the next one's change is unknown */
    char why[300] = "";
    if (want < 0) {
        const char *v = getenv("MALUM_GPU_MIRROR");
        want = v && v[0] == '1';
    }
    if (!want || mir.state < 0 || !mirror_alive() || (!mir.state && !mirror_setup(e)) ||
        ((e->w != mir.w || e->h != mir.h) && !mirror_resize(e, surface))) {
        missed = 1;
        return 0;
    }
    RvRxsFile *f = mir.file;
    if (!mir.seq) missed = 1; /* new buffers */
    /* before the mirror follows this generation, its taken and pending belong to another */
    const int follows = __atomic_load_n(&mir.ack->generation, __ATOMIC_ACQUIRE) == f->generation;
    pthread_mutex_lock(&prom.mu);
    const uint64_t seq = prom.waiting ? prom.waiting : ++prom.newest;
    pthread_mutex_unlock(&prom.mu);
    unsigned slot = RV_RXS_BUFFERS;
    for (unsigned tried = 0; tried < 1u << RV_RXS_BUFFERS && slot == RV_RXS_BUFFERS;) {
        const uint64_t taken = follows ? __atomic_load_n(&mir.ack->taken, __ATOMIC_SEQ_CST) : 0;
        const uint64_t pend = follows ? __atomic_load_n(&mir.ack->pending, __ATOMIC_SEQ_CST) : 0;
        unsigned best = RV_RXS_BUFFERS;
        for (unsigned i = 0; i < RV_RXS_BUFFERS; i++) {
            const uint64_t o = f->owner[i];
            if (tried >> i & 1 || (o && (o == mir.seq || o == taken || o == pend))) continue;
            if (best == RV_RXS_BUFFERS || o < f->owner[best]) best = i;
        }
        if (best == RV_RXS_BUFFERS) break;
        const uint64_t was = f->owner[best];
        __atomic_store_n(&f->owner[best], seq, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (was && follows && (__atomic_load_n(&mir.ack->pending, __ATOMIC_SEQ_CST) == was ||
                               __atomic_load_n(&mir.ack->taken, __ATOMIC_SEQ_CST) == was)) {
            __atomic_store_n(&f->owner[best], was, __ATOMIC_SEQ_CST); /* the display has just taken it */
            tried |= 1u << best;
            continue;
        }
        slot = best;
    }
    if (slot == RV_RXS_BUFFERS) {
        missed = 1;
        return 0;
    }
    unsigned o[3] = {0, 0, 0}, sz[3] = {e->w, e->h, 1};
    if (rwa_texture_copy(e->t, 0, 0, o, sz, mir.buf[slot], 0, 0, o, why, sizeof why) ||
        (!fence && rwa_finish(dev, why, sizeof why))) {
        printf("mirror: %s\n", why);
        __atomic_store_n(&f->owner[slot], 0ull, __ATOMIC_SEQ_CST);
        missed = 1;
        return 0;
    }
    if (fence) {
        rwa_submit(dev);
        *fence = ac_windfall_submitted();
        mir.shown[0] = mir.shown[1], mir.shown[1] = *fence;
    }
    RvRxsFrame *r = &f->ring[seq % RV_RXS_RING];
    __atomic_store_n(&r->seq, 0ull, __ATOMIC_SEQ_CST);
    r->index = slot;
    r->fence = fence ? (uint32_t)*fence : 0; /* 0: finished above */
    r->pi = 0;
    f->surface[seq % RV_RXS_RING] = surface; /* shown once WindowServer swaps this surface */
    r->handle = 0;
    f->rect[seq % RV_RXS_RING] = missed ? (RvRxsRect){0, 0, 0, 0}
                                        : (RvRxsRect){(uint16_t)x, (uint16_t)y, (uint16_t)(x + w), (uint16_t)(y + h)};
    missed = 0;
    __atomic_store_n(&r->seq, seq, __ATOMIC_SEQ_CST);
    __atomic_store_n(&f->head, seq, __ATOMIC_SEQ_CST);
    __atomic_store_n(&f->other, 0ull, __ATOMIC_RELEASE); /* this size after all */
    mir.seq = seq;
    /* a mirror whose display has another size shows the host's screen instead: that needs the pixels too */
    return follows || now_ms() - mir.at < 1000;
}
