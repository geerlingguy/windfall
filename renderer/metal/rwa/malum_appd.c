/*
 * SPDX-License-Identifier: MIT
 * Metal for apps: `malum_gpud --apps` waits for apps and starts `malum_gpud --serve SURFACE` for each, as nobody.
 * On a card, `malum_gpud --spare PIPE` has opened it before the app comes (malum_app_start.h).
 * One process per app, so a shader that crashes the renderer takes only its own app along, and on the CPU also one that
 * hangs. MALUM_APP_CARD names a build for the graphics card, which goes back to this one if it can't use the card
 * (malum_app_start.h). The protocol is in malum_app_proto.h.
 *
 * The CPU's renderer uses the app's memory in place. The card can't reach it, so there (`copies`) buffers and linear
 * textures have a copy on the card: what the app changed goes there before a command buffer first uses it, and what the
 * card wrote comes back at the command buffer's end, or earlier for a command that reads it on the CPU.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "air_metal.h"
#include "air_stitch.h"
#include "malum_app_proto.h"
#include "malum_rays.h"
#include "tessellator/p_tessellator.h"
#include "util/half_float.h"
#include "util/u_math.h"

#if (defined GALLIUM_RADEONSI && defined WINDFALL_MIRROR || defined WINDFALL_NVK) && !defined WINDFALL_FRAMES_H
#define WINDFALL_FRAMES_H "malum_app_frames.h" /* a test has its own */
#endif

/* ---- shared memory and waiting; the Linux half exists to test the rest without macOS ---- */
#ifdef __APPLE__
extern uint32_t notify_register_file_descriptor(const char *name, int *fd, int flags, int *token);
extern uint32_t notify_register_check(const char *name, int *token);
extern uint32_t notify_set_state(int token, uint64_t state);
extern uint32_t notify_get_state(int token, uint64_t *state);
extern uint32_t notify_post(const char *name);
extern void *IOSurfaceLookup(uint32_t id);
extern int IOSurfaceLock(void *s, uint32_t options, uint32_t *seed);
extern void *IOSurfaceGetBaseAddress(void *s);
extern size_t IOSurfaceGetAllocSize(void *s), IOSurfaceGetHeight(void *s), IOSurfaceGetBytesPerRow(void *s);
extern void CFRelease(const void *o);
extern int os_sync_wait_on_address_with_timeout(void *addr, uint64_t value, size_t size, uint32_t flags, uint32_t clock,
                                                uint64_t timeout_ns);
extern int os_sync_wake_by_address_all(void *addr, size_t size, uint32_t flags);

struct shm {
    void *s;
    uint8_t *p;
    size_t size;
};
static int shm_open_id(uint32_t id, int control, struct shm *m) {
    m->s = IOSurfaceLookup(id);
    if (!m->s) return -1;
    if ((control && IOSurfaceGetHeight(m->s) != MA_CTL_ROWS) || IOSurfaceGetBytesPerRow(m->s) != MA_ROW) {
        CFRelease(m->s);
        return -1;
    }
    m->p = IOSurfaceGetBaseAddress(m->s);
    m->size = IOSurfaceGetAllocSize(m->s);
    return m->p ? 0 : -1;
}
static void shm_close_it(struct shm *m) { CFRelease(m->s); }
/* true when half a second passed without a wake */
static int wait_word(uint32_t *w, uint32_t old) {
    return os_sync_wait_on_address_with_timeout(w, old, 4, 1 /* shared */, 32 /* mach absolute time */, 500000000) < 0 &&
           errno == ETIMEDOUT;
}
static void wake_word(uint32_t *w) { os_sync_wake_by_address_all(w, 4, 1); }
#else
#include <limits.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
struct shm {
    uint8_t *p;
    size_t size;
};
static int shm_open_id(uint32_t id, int control, struct shm *m) {
    char path[64];
    struct stat st;
    snprintf(path, sizeof path, "/dev/shm/malum-app-%u", id);
    int fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    fstat(fd, &st);
    m->size = (size_t)st.st_size;
    m->p = mmap(NULL, m->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return m->p == MAP_FAILED ? -1 : 0;
}
static void shm_close_it(struct shm *m) { munmap(m->p, m->size); }
static int wait_word(uint32_t *w, uint32_t old) {
    struct timespec t = {0, 500000000};
    return syscall(SYS_futex, w, FUTEX_WAIT, old, &t, NULL, 0) < 0 && errno == ETIMEDOUT;
}
static void wake_word(uint32_t *w) { syscall(SYS_futex, w, FUTEX_WAKE, INT_MAX, NULL, NULL, 0); }
#endif

/* ---- objects ---- */
enum { K_NONE, K_ARENA, K_BUFFER, K_TEXTURE, K_SAMPLER, K_DEPTH, K_COMPUTE, K_RENDER };
struct obj {
    /* First what each use, draw and command buffer looks at, in two cache lines: a game names thousands of objects in every
     * command buffer, and each line of one that isn't in the cache costs more than all the work with it */
    int kind;
    uint32_t id;
    struct rwa_texture *tex;
    struct rwa_buffer *buf;
    size_t size;             /* buffer */
    uint8_t *own;            /* an acceleration structure, a buffer whose memory is ours: p */
    uint64_t from;           /* a copied buffer: from this offset on it was read in */
    unsigned seen;           /* linear or a copied buffer: the command buffer it was last read in for */
    unsigned declared;       /* a buffer: the command buffer that has it in `declared` */
    uint32_t covers, waits;  /* a copied buffer: read in with all that the app wrote for its command buffers up to this one: Metal
                              * lets it write no more for one that it has committed, but for one that waits for an event */
    int dirty;               /* linear: drawn into; a copied buffer: written by the card */
    int hidden;              /* a copied buffer: of private storage: the app never reads or writes its memory, only we do */
    int carded;              /* ... the card wrote it at some time */
    int whole;               /* ... once, all of it was read in */
    int ours;                /* ... it was hidden, until a texture used its memory */
    int drawn_over;          /* ... a linear texture of its bytes has newer ones */
    uint32_t in;             /* ... the number of its blocks that were read in (buf_in_range) */
    uint32_t late;           /* a linear texture or its buffer: texels on their way to its memory, ma_ctl.later's number */
    unsigned lent;           /* a buffer: the command buffer that lets shaders write it through one (MA_USE); so for a linear texture */
    uint32_t root;           /* the texture a view is of, else itself */
    uint32_t memory;         /* linear: the buffer the texels are in */
    uint32_t rough;          /* the format of codes that a shader or a draw wrote through, not rounded to them yet */
    uint8_t *texels;         /* linear: where the app sees them */
    struct rwa_sampler *smp;
    struct shm mem;          /* arena */
    uint8_t *p;              /* buffer */
    struct rwa_texture_shape shape;
    uint32_t blocks;         /* the app's format, which the shape's stands in for (malum_app_blocks.h), or 0 */
    int viewed;              /* it has, or had, views */
    uint32_t slice, level;   /* a view's first slice and level */
    uint32_t stride;
    uint8_t *texels2;        /* ... a second plane */
    uint32_t stride2, matrix, full;
    uint32_t *blocks_in;     /* a copied buffer: its blocks whose number here is `in` were read in */
    uint64_t back[2];        /* a dirty one: from and to where its memory is what the card wrote all the same */
    unsigned built;          /* an acceleration structure: when it last was built, in a count of all builds; 0 never */
    struct rays_held { uint32_t id, at; unsigned built; } *held; /* ... of instances: the primitive ones it has copies of */
    uint32_t n_held;
    size_t needs;            /* ... the bytes of size in use */
    uint8_t *last;           /* linear, copied: the texels both sides had when they were last the same */
    int known;               /* ... if they ever were */
    uint8_t *words;          /* a format of codes: what the app wrote, padding bits too, until something draws there */
    int keep, ahead;         /* linear: its texels are to stay on the card (MA_SHOW_KEEP); the card has newer ones */
    double back_at;          /* ... when the app last got them all the same */
    struct rwa_texture *frame; /* ... what the desktop reads (malum_app_frames.h) */
    uint64_t frame_at;
    uint32_t frame_name, frame_pitch;
    int no_frame;            /* ... which could not be made */
    struct rwa_depth_stencil *ds;
    struct rwa_compute *cs;
    struct rwa_compute_info ci;
    int tiles;               /* cs is a tile function */
    int copies_bytes;        /* ... or MoltenVK's loop over a buffer's bytes */
    struct rwa_render *rp;
    struct rwa_render_info ri;
    struct obj *run[2];      /* a mesh pipeline's object and mesh function */
    int meshes;              /* ... or it is one of them */
    int raster;
    struct rwa_render_shape rs;
    uint32_t tess;           /* MA_TESS */
    struct rwa_texture_decl *decl[2];
    unsigned decls[2];
    uint32_t uses[2], writes[2]; /* a pipeline's buffer indices, by stage */
    uint32_t extent[2][MA_BUFS]; /* ... the bytes that a stage reads of each, from its offset on; 0: any */
    int handles[2]; /* whether a stage reads argument buffers */
    int near[2];    /* ... and stores nothing through them */
    int reaches[2]; /* ... or may read any buffer that the app declared (MA_USE) */
    int encoded;    /* an argument buffer with members that only MA_ENCODE tells of */
    uint64_t early[2], now[2]; /* a copied buffer: what the last request but this one compared of it, and this one (malum_early.h) */
    unsigned early_at, early_stop, early_listed, early_same; /* ... the requests that `now` is of, in which its memory was written here,
                              * that a helper last saw it in, and in which one found `same` unchanged */
    uint64_t same[2];
    uint64_t looked, came; /* a copied buffer: bytes compared and read back since the last tally() */
    const char *looked_as, *came_from;
    unsigned drawn_in, out_in; /* a linear texture: the commands that last wrote it and that last sent its texels out */
    int owed;       /* ... an earlier command than drawn_in wrote it too, and that isn't out yet */
    struct obj *linear; /* ... the first of those textures; a linear texture: the next one of the same buffer */
    char name[128];
    uint8_t *code;           /* kept: the library reads constants and linked code from it later */
    struct ma_render_pipe *asked; /* a render pipeline: the request it was made from, with the ID 0, and then its code */
    uint64_t sum;            /* ... of all that */
};
_Static_assert(offsetof(struct obj, seen) + 4 * sizeof(int) == 64 && offsetof(struct obj, smp) + sizeof(void *) == 128, "two lines");
static struct obj **objs;
static uint32_t n_objs;
/* By ID: what a use that only reads has nothing to do for, a private texture (2), or a private buffer that the card has (1) */
static uint8_t *quiet;
/* The IDs of all buffers and textures that are dirty or drawn over, and of some that no longer are: a game has thousands of
 * objects, and looking at each after every command buffer took a fifth of the renderer's time */
static uint32_t *touched, n_touched;
static uint8_t *is_touched; /* by ID */
static struct rwa_device *dev;
static struct ma_ctl *ctl;
static uint8_t *data;
static unsigned cb_no = 1;
static uint32_t cb_commit, waits; /* struct ma_begin; and how many waited for an event */
static int pending; /* draws the renderer has not finished */
static struct ma_viewports further; /* viewports and scissors */
static struct ma_rates rates; /* of the pass, and its runs across and down */
static struct ma_run runs[2][MA_RUNS];
static struct ma_pass pass;
static unsigned cell_bytes; /* the most that a pipeline of this app keeps for a pixel */
static char why[900];
static char named[200]; /* what the failing command was about */

/* cheaper than snprintf, for what happens thousands of times a frame */
static void name_it(const char *what, const char *which) {
    const size_t n = strlen(what), k = strnlen(which, sizeof named - 1 - n);
    memcpy(named, what, n);
    memcpy(named + n, which, k);
    named[n + k] = 0;
}
static void name_no(const char *what, uint32_t no) {
    char digits[11], *p = digits + 10;
    *p = 0;
    do *--p = (char)('0' + no % 10);
    while (no /= 10);
    name_it(what, p);
}

static int replaying;
static int on_card; /* the card draws, not llvmpipe */
static int copies;  /* the renderer can't use the app's memory in place */

static struct obj *get(uint32_t id, int kind) {
    struct obj *o = id && id < n_objs ? objs[id] : NULL;
    return o && o->kind == kind && (kind != K_TEXTURE || o->tex) ? o : NULL;
}
/* a texture that could not be made: its ID stays taken, and work that names it is refused, not run without it */
static int lost(uint32_t id) { return id && id < n_objs && objs[id] && objs[id]->kind == K_TEXTURE && !objs[id]->tex; }
#define NO_TEXTURE "a texture that could not be made"
static void early_quiet(void);
static struct obj *put(uint32_t id, int kind) {
    if (!id || id > 1u << 22) return NULL;
    early_quiet();
    if (id >= n_objs) {
        uint32_t n = id + 1024;
        struct obj **q = realloc(objs, n * sizeof *q);
        if (!q) return NULL;
        memset(q + n_objs, 0, (n - n_objs) * sizeof *q);
        objs = q;
        uint32_t *t = realloc(touched, n * sizeof *t); /* each ID is there once at most */
        if (t) touched = t;
        uint8_t *is = realloc(is_touched, n);
        if (is) is_touched = is;
        uint8_t *none = realloc(quiet, n);
        if (none) quiet = none;
        if (!t || !is || !none) return NULL;
        memset(is + n_objs, 0, n - n_objs), memset(none + n_objs, 0, n - n_objs);
        n_objs = n;
    }
    if (objs[id]) return NULL;
    void *o = NULL;
    if (posix_memalign(&o, 64, sizeof *objs[id])) return NULL;
    memset(o, 0, sizeof *objs[id]);
    objs[id] = o, quiet[id] = 0;
    objs[id]->kind = kind, objs[id]->id = id;
    return o;
}
static void touch(uint32_t id) {
    if (!is_touched[id]) is_touched[id] = 1, touched[n_touched++] = id;
}
static int bad(const char *what) {
    snprintf(why, sizeof why, "%s", what);
    return -1;
}
#include "malum_early.h"
static int settle(void) {
    if (!pending) return 0;
    pending = 0;
    return rwa_finish(dev, why, sizeof why);
}
/* before the CPU touches what the renderer may still use; with copies it touches only the app's side */
static int settle_in_place(void) { return copies ? 0 : settle(); }
/* ---- command buffers that the app was answered for before the card was done ----
 * Another thread waits for the card and puts the picture into the app's memory. Until then `late` marks that memory. */
#define LATES 6 /* on their way at once: frames for the monitor count, too */
#define LATE_SETS 3 /* ... of which so many with pictures in host memory */
#define LATE_PICS 4 /* textures that one command buffer may write */
#define LATE_BYTES (32u << 20) /* ... and what several of them may take: in a Mac's dock the card reaches 256 MiB of its memory, for all programs */
static struct late {
    unsigned n;
    struct rwa_picture *only; /* for one without texels */
    struct late_pic {
        struct rwa_picture *pic;
        uint8_t *to, *last;
        size_t stride, bytes;
    } at[LATE_PICS];
    void (*shown)(uint64_t seq, unsigned slot, int done); /* a frame for the monitor: called when the card is done */
    uint64_t seq;
    unsigned slot;
} lates[LATES];
static struct { struct rwa_picture *pic[LATE_PICS]; uint32_t used; } late_sets[LATE_SETS];
static unsigned late_set;
static pthread_mutex_t late_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t late_change = PTHREAD_COND_INITIALIZER;
static uint32_t late_sent, late_came, late_ended; /* numbers; the last is only this thread's */
static uint32_t late_why;
static int late_on = -1, late_may;                /* the command buffer's struct ma_begin allows it */
static void *late_thread(void *arg) {
    pthread_mutex_lock(&late_lock);
    for (;;) {
        while (late_came == late_sent) pthread_cond_wait(&late_change, &late_lock);
        const uint32_t n = late_came + 1;
        struct late *l = &lates[n % LATES];
        pthread_mutex_unlock(&late_lock);
        char err[sizeof ctl->bad_err];
        int done = 1;
        for (struct late_pic *p = l->at; p < l->at + l->n; p++) {
            if (rwa_picture_wait(p->pic, p->to, p->stride, err, sizeof err)) {
                memcpy(ctl->bad_err, err, sizeof err);
                ctl->bad[n % 8] = n;
                done = 0;
            } else if (p->last) memcpy(p->last, p->to, p->bytes);
        }
        if (l->shown) l->shown(l->seq, l->slot, done);
        __atomic_store_n(&ctl->came, n, __ATOMIC_RELEASE);
        wake_word(&ctl->came);
        pthread_mutex_lock(&late_lock);
        late_came = n;
        pthread_cond_broadcast(&late_change);
    }
    return arg;
}
/* until that number is there */
static void late_wait(uint32_t n) {
    pthread_mutex_lock(&late_lock);
    while ((int32_t)(late_came - n) < 0) pthread_cond_wait(&late_change, &late_lock);
    const uint32_t came = late_came;
    pthread_mutex_unlock(&late_lock);
    while (late_ended != came) {
        struct late *l = &lates[++late_ended % LATES];
        for (unsigned i = 0; i < l->n; i++) rwa_picture_end(l->at[i].pic);
    }
}
/* the place for the next one, or NULL: nothing can come later */
static struct late *late_next(void) {
    static int ready;
    if (!ready) {
        pthread_t thread;
        for (int i = 0; i < LATES + LATE_SETS * LATE_PICS; i++) {
            struct rwa_picture **p = i < LATES ? &lates[i].only : &late_sets[(i - LATES) / LATE_PICS].pic[(i - LATES) % LATE_PICS];
            if (!*p && !(*p = rwa_picture_create(dev))) return NULL;
        }
        if (pthread_create(&thread, NULL, late_thread, NULL)) return late_on = 0, NULL;
        pthread_detach(thread);
        ready = 1;
    }
    late_wait(late_sent + 1 - LATES); /* the one that had this place */
    struct late *l = &lates[(late_sent + 1) % LATES];
    l->shown = NULL;
    return l;
}
static uint32_t late_go(void) {
    pthread_mutex_lock(&late_lock);
    const uint32_t n = ++late_sent;
    pthread_cond_broadcast(&late_change);
    pthread_mutex_unlock(&late_lock);
    return n;
}
static void arrive(struct obj *o) {
    if (o && o->late) late_wait(o->late), o->late = 0, o->early_stop = early.req;
}
#ifdef WINDFALL_FRAMES_H
static void frame_drop(struct obj *t);
#endif
#define GONE (1u << 31) /* put() gives no object this number */
static void forget(struct obj *o) {
    if (!o) return;
    arrive(o);
    if (o->kind == K_ARENA) late_wait(late_sent);
    if (o->kind == K_BUFFER)
        for (struct obj *r = o->linear, *next; r; r = next) /* its bytes may go with it */
            next = r->linear, r->linear = NULL, r->memory = 0, r->texels = r->texels2 = NULL, r->dirty = 0;
    if (o->kind == K_TEXTURE && o->viewed) /* its views are of nothing then, not of the next texture with its number */
        for (uint32_t i = 1; i < n_objs; i++)
            if (objs[i] && objs[i] != o && objs[i]->kind == K_TEXTURE && objs[i]->root == o->root) objs[i]->root = GONE, quiet[i] = 0;
    if (o->kind == K_TEXTURE && o->memory && get(o->memory, K_BUFFER))
        for (struct obj **at = &get(o->memory, K_BUFFER)->linear; *at; at = &(*at)->linear)
            if (*at == o) {
                *at = o->linear;
                break;
            }
#ifdef WINDFALL_FRAMES_H
    frame_drop(o);
#endif
    forget(o->run[0]);
    forget(o->run[1]);
    if (o->buf) rwa_buffer_destroy(o->buf);
    if (o->tex) rwa_texture_destroy(o->tex);
    if (o->smp) rwa_sampler_destroy(o->smp);
    if (o->ds) rwa_depth_stencil_destroy(o->ds);
    if (o->cs) rwa_compute_destroy(o->cs);
    if (o->rp) rwa_render_destroy(o->rp);
    if (o->kind == K_ARENA && !replaying) shm_close_it(&o->mem);
    free(o->decl[0]);
    free(o->decl[1]);
    free(o->code);
    free(o->last);
    free(o->words);
    free(o->own);
    free(o->held);
    free(o->blocks_in);
    free(o->asked);
    free(o);
}
/* Render pipelines that the app dropped, the latest ones, for when it asks for the same again: a game drops and makes all of its
 * hundreds when its window changes size, half a millisecond each */
#define SPARES 1024
static struct obj *spares[SPARES];
static unsigned spare_at;
static uint64_t sum_of(const struct ma_render_pipe *m) {
    const uint8_t *p = (const uint8_t *)m;
    uint64_t h = m->h.len, v;
    size_t i = 0;
    for (; i + 8 <= m->h.len; i += 8) memcpy(&v, p + i, 8), h = (h ^ v) * 0x9e3779b97f4a7c15u, h ^= h >> 32;
    for (; i < m->h.len; i++) h = (h ^ p[i]) * 0x9e3779b97f4a7c15u;
    return h;
}
static struct obj *spare(const struct ma_render_pipe *m, uint64_t sum) {
    for (unsigned i = 0; i < SPARES; i++) {
        struct obj *o = spares[i];
        if (!o || o->sum != sum || o->asked->h.len != m->h.len || memcmp(o->asked, m, m->h.len)) continue;
        spares[i] = NULL;
        return o;
    }
    return NULL;
}
static void drop(uint32_t id) {
    struct obj *o = id < n_objs ? objs[id] : NULL;
    if (!o) return;
    early_quiet();
    quiet[id] = 0;
    if (o->asked) {
        struct obj **at = &spares[spare_at++ % SPARES], *oldest = *at;
        *at = o;
        objs[id] = NULL;
        if (oldest) settle_in_place(), forget(oldest);
        return;
    }
    settle_in_place();
    forget(o);
    objs[id] = NULL;
}

/* ---- buffers whose bytes live in the app's memory, with a copy on the card ---- */
static const char *reading = "a copy", *writing = "a copy"; /* for tally() */
static int in_already(const struct obj *o) {
    return o->seen && (o->seen == cb_no || o->hidden || (cb_commit && o->covers && o->waits == waits && (int32_t)(o->covers - cb_commit) >= 0));
}
static int linear_out(struct obj *b);
static uint64_t in_from(const struct obj *o) { return in_already(o) ? o->from : o->size; }
/* before the first of its bytes are compared */
static void covering(struct obj *o) {
    if (!in_already(o)) o->covers = __atomic_load_n(&ctl->commits, __ATOMIC_ACQUIRE), o->waits = waits;
}
/* what comparing costs, by reason: only while times.on */
static int compares_on;
static struct compared { const char *why; uint32_t times, buffers, last; uint64_t bytes, ns; } compared[16];
static uint64_t compared_ns(void);
static int compare_in(struct obj *o, uint64_t from, uint64_t to) {
    if (early_found(o, from, to)) return 0;
    if (!compares_on) {
        const int rc = rwa_buffer_in(o->buf, from, to, why, sizeof why);
        early_note(o, from, to);
        return rc;
    }
    const uint64_t began = compared_ns();
    const int rc = rwa_buffer_in(o->buf, from, to, why, sizeof why);
    early_note(o, from, to);
    for (unsigned i = 0; i < 16; i++) {
        struct compared *c = &compared[i];
        if (c->why && c->why != reading) continue;
        c->why = reading, c->times++, c->bytes += to - from, c->ns += compared_ns() - began;
        if (c->last != o->id) c->buffers++, c->last = o->id;
        break;
    }
    return rc;
}
static int buf_in(struct obj *o, uint64_t offset) {
    arrive(o);
    if (o->drawn_over && linear_out(o)) return -1;
    if (!copies) return 0;
    uint64_t to = in_from(o);
    if (offset >= to) return 0;
    covering(o);
    o->looked += to - offset, o->looked_as = reading;
    if (compare_in(o, offset, to)) return -1;
    if (to == o->size) o->in++;
    o->from = offset;
    o->seen = cb_no;
    if (!offset) o->whole = 1;
    pending = 1;
    return 0;
}
/* The same for the part from `offset` to `end`, all that a draw fetches: a game may keep all its models in one buffer */
#define BLOCK 65536
static int buf_in_range(struct obj *o, uint64_t offset, uint64_t end) {
    arrive(o);
    if (o->drawn_over && linear_out(o)) return -1;
    if (!copies) return 0;
    const uint64_t to = in_from(o);
    if (end > to) end = to;
    if (offset >= end) return 0;
    if (o->size < 4 * BLOCK || (!o->blocks_in && !(o->blocks_in = calloc(o->size / BLOCK + 1, sizeof *o->blocks_in)))) return buf_in(o, offset);
    if (to == o->size) { /* nothing yet for this command buffer, or no more than blocks */
        if (!in_already(o)) o->in++;
        covering(o);
        o->from = o->size, o->seen = cb_no;
    }
    for (uint64_t i = offset / BLOCK, last = (end - 1) / BLOCK; i <= last; i++) {
        uint64_t n = 0;
        while (i + n <= last && o->blocks_in[i + n] != o->in) o->blocks_in[i + n++] = o->in;
        if (!n) continue;
        const uint64_t a = i * BLOCK, b = MIN2((i + n) * BLOCK, to);
        o->looked += b - a, o->looked_as = reading;
        if (compare_in(o, a, b)) return -1;
        pending = 1;
        i += n - 1;
    }
    return 0;
}
#define BACK_BYTES (4u << 20) /* of host memory at once for what comes back: the Pi 5 has little that the card can reach */
static struct at_once { const char *why; uint32_t id, times; } at_once[16], stops[16], brought[16]; /* for times_report() */
static void count_why(struct at_once *list, const char *reason, uint32_t id) {
    for (unsigned i = 0; i < 16; i++) {
        struct at_once *a = &list[i];
        if (a->why && (a->why != reason || a->id != id)) continue;
        a->why = reason, a->id = id, a->times++;
        break;
    }
}
static int now_for(const char *reason, uint32_t id) { return count_why(at_once, reason, id), 0; }
/* before the CPU reads or writes it in the middle of a command buffer */
static int buf_out(struct obj *o) {
    arrive(o);
    if (o->drawn_over && linear_out(o)) return -1;
    if (!copies || !o->dirty) return 0;
    o->dirty = 0;
    if (pending) count_why(stops, reading, (uint32_t)(o->size >> 10));
    if (rwa_buffer_out_begin(o->buf, BACK_BYTES)) pending = 1;
    if (settle()) return -1;
    o->came += o->size;
    return rwa_buffer_out(o->buf, why, sizeof why);
}
/* the same for a few bytes of it. A game's device memory can be one buffer of many megabytes */
static int buf_out_part(struct obj *o, uint64_t offset, uint64_t n) {
    if (!copies || !o->dirty || !o->hidden || offset > o->size) return buf_out(o);
    if (offset >= o->back[0] && offset + n <= o->back[1]) return 0;
    const uint64_t from = offset & ~65535ull, to = offset + n + 65536; /* the next draw's are probably near */
    o->back[0] = o->back[1] = 0;
    count_why(stops, reading, (uint32_t)(o->size >> 10));
    if (rwa_buffer_out_part(o->buf, from, to, why, sizeof why)) return -1;
    o->back[0] = from, o->back[1] = to;
    return 0;
}
/* the card writes it */
static unsigned marks; /* counts what a stage was found to write */
static const struct obj *in_row; /* the last command was a draw with this pipeline (or a declaration): see draw() */
static void linear_old(struct obj *b) { /* its memory was written: the textures over it look at its bytes again */
    b->early_stop = early.req;
    for (struct obj *r = b->linear; r; r = r->linear)
        if (r->seen == cb_no) r->seen = 0;
}
/* (without o->buf: one of 0 bytes, which has the number of the buffer that samples were counted for) */
static void buf_written(struct obj *o) { linear_old(o), touch(o->id), marks++, o->dirty = copies && o->buf, o->carded = 1, o->back[0] = o->back[1] = 0, o->came_from = writing; }
/* after the CPU wrote it */
static void buf_changed(struct obj *o) { linear_old(o), o->seen = 0, quiet[o->id] = 0; }
/* ... or only these bytes: sent on their own, in the card's order, as its copy may be ahead of ours elsewhere */
static int buf_changed_at(struct obj *o, uint64_t offset, uint64_t n) {
    linear_old(o);
    if (!copies) return 0;
    pending = 1;
    return (o->hidden && !o->carded ? rwa_buffer_in_changed : rwa_buffer_in_part)(o->buf, offset, offset + n, why, sizeof why);
}
/* A copy on the card, for a source that it wrote: its bytes needn't come here first */
static int buf_copy(struct obj *to, uint64_t at, struct obj *from, uint64_t offset, uint64_t n) {
    reading = writing = "a copy";
    if (buf_in(from, offset) || buf_in(to, at)) return -1;
    if (rwa_buffer_copy(from->buf, offset, to->buf, at, n, why, sizeof why)) return -1;
    buf_written(to);
    pending = 1;
    return 0;
}
/* ... and a fill. A small one of a buffer that the card doesn't write stays the CPU's: it may hold arguments that we read */
static int buf_fill(struct obj *o, uint64_t offset, uint8_t value, uint64_t n) {
    writing = "a fill";
    if (buf_in(o, 0) || rwa_buffer_fill(o->buf, offset, n, value, why, sizeof why)) return -1;
    buf_written(o);
    pending = 1;
    return 0;
}

/* ---- textures whose texels live in the app's memory ---- */
#include "malum_app_codes.h"
/* the format that the renderer keeps another one as, or the format itself */
static uint32_t kept_as(uint32_t format) { return codes_plain(format) ? codes_plain(format) : format; }
static const unsigned zero3[3];
static struct ma_block blocks_of(const struct obj *r) {
    struct ma_block b;
    if (!ma_compressed(r->blocks ? r->blocks : r->shape.pixel_format, &b)) b.h = 1;
    return b;
}
/* texels unpacked from blocks, which don't go back into them */
static int unpacked(const struct obj *r) { return r->blocks && !codes_plain(r->blocks); }
static int blocks_write(struct obj *t, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3],
                        const uint8_t *src, uint64_t row, uint64_t image, uint64_t room);
/* with copies: only the rows, of texels or of blocks, that changed since both sides were last the same */
static int tex_in_copied(struct obj *r) {
    struct obj *b = get(r->memory, K_BUFFER);
    size_t row = r->stride;
    if (b && buf_out(b)) return -1;
    const uint32_t bh = blocks_of(r).h, h = r->shape.height, rows = (h + bh - 1) / bh;
    if (!r->last && !(r->last = malloc(row * h))) return bad("out of memory");
    for (unsigned y = 0; y < rows;) {
        unsigned n = 0;
        while (y + n < rows && (!r->known || memcmp(r->last + (y + n) * row, r->texels + (y + n) * row, row))) n++;
        if (n) {
            unsigned at[3] = {0, y * bh, 0}, size[3] = {r->shape.width, y + n == rows ? h - y * bh : n * bh, 1};
            memcpy(r->last + y * row, r->texels + y * row, n * row);
            pending = 1;
            if (unpacked(r) ? blocks_write(r, 0, 0, at, size, r->last + y * row, row, 0, n * row)
                            : rwa_texture_write(r->tex, 0, 0, at, size, r->last + y * row, r->stride, why, sizeof why))
                return r->known = 0, -1;
        }
        y += n + 1;
    }
    r->known = 1;
    return 0;
}
/* formats kept as others: whole images between the app's codes and the renderer's texels */
static size_t codes_size(const struct obj *r) {
    return (size_t)r->stride * r->shape.height + (r->texels2 ? (size_t)r->stride2 * codes_down(r->blocks, r->shape.height) : 0);
}
static struct codes codes_of(const struct obj *r, uint8_t *copy) {
    uint8_t *second = copy ? copy + (size_t)r->stride * r->shape.height : r->texels2;
    return (struct codes){r->blocks, r->matrix, r->full, {copy ? copy : r->texels, r->texels2 ? second : NULL}, {r->stride, r->stride2}};
}
static int codes_in(struct obj *r) {
    const size_t first = (size_t)r->stride * r->shape.height, all = codes_size(r);
    const uint32_t w = r->shape.width, h = r->shape.height;
    struct obj *b = get(r->memory, K_BUFFER);
    if (b && buf_out(b)) return -1;
    if (!r->last && !(r->last = malloc(all))) return bad("out of memory");
    if (r->known && !memcmp(r->last, r->texels, first) && (!r->texels2 || !memcmp(r->last + first, r->texels2, all - first))) return 0;
    memcpy(r->last, r->texels, first);
    if (r->texels2) memcpy(r->last + first, r->texels2, all - first);
    void *plain = malloc((size_t)w * h * codes_plain_bytes(r->blocks));
    if (!plain) return bad("out of memory");
    const struct codes c = codes_of(r, r->last);
    codes_decode(&c, w, h, plain);
    if (copies) pending = 1;
    const unsigned size[3] = {w, h, 1};
    int rc = copies ? 0 : settle();
    if (!rc) rc = rwa_texture_write(r->tex, 0, 0, zero3, size, plain, w * codes_plain_bytes(r->blocks), why, sizeof why);
    free(plain);
    r->known = !rc;
    return rc;
}
static int codes_out(struct obj *r) {
    const uint32_t w = r->shape.width, h = r->shape.height, row = w * codes_plain_bytes(r->blocks);
    const unsigned size[3] = {w, h, 1};
    uint8_t *now = malloc((size_t)row * h), *was = r->known ? malloc((size_t)row * h) : NULL;
    r->dirty = 0;
    int rc = !now || (r->known && !was) ? bad("out of memory") : settle();
    if (!rc) rc = rwa_texture_read(r->tex, 0, 0, zero3, size, now, row, why, sizeof why);
    if (!rc) {
        if (was) {
            const struct codes c = codes_of(r, r->last);
            codes_decode(&c, w, h, was);
        }
        const struct codes c = codes_of(r, NULL);
        codes_encode(&c, w, h, now, was);
        struct obj *b = get(r->memory, K_BUFFER);
        if (b) buf_changed(b);
    }
    r->known = 0; /* what was drawn is finer than its codes: the next use reads them */
    free(now);
    free(was);
    return rc;
}
static int tex_rounded(struct obj *r) {
    const struct rwa_rounding *to = codes_rounding(r->rough);
    const uint32_t slices = r->shape.array_length * (r->shape.type == 5 || r->shape.type == 6 ? 6 : 1);
    r->rough = 0;
    if (r->shape.type == 7 || r->shape.sample_count > 1) return 0;
    for (unsigned at[2] = {0, 0}; at[0] < r->shape.mip_levels; at[0]++)
        for (at[1] = 0; at[1] < slices; at[1]++)
            if (rwa_texture_round(r->tex, to, at, why, sizeof why)) return -1;
    pending = 1;
    return 0;
}
static unsigned commands; /* counts what goes to the card: a texture is marked as written before its command is there */
/* another texture over the same bytes has newer ones */
static int others_newer(const struct obj *r) {
    const struct obj *b = get(r->memory, K_BUFFER);
    if (!b || !b->drawn_over) return 0;
    for (const struct obj *o = b->linear; o; o = o->linear)
        if (o != r && o->dirty && (o->drawn_in != commands || o->owed)) return 1;
    return 0;
}
/* a texture over a private buffer: what the card wrote there can stay on the card until the buffer itself is used */
static int stays(const struct obj *r) {
    const struct obj *b = get(r->memory, K_BUFFER);
    return copies && b && b->ours && !r->blocks && !r->keep;
}
/* after a command buffer */
static void none_over(struct obj *b) {
    b->drawn_over = 0;
    for (const struct obj *r = b->linear; r && b->ours; r = r->linear) b->drawn_over |= r->dirty;
}
static int tex_in(struct obj *t) {
    struct obj *r = get(t->root, K_TEXTURE);
    if (r && r->rough && tex_rounded(r)) return -1;
    if (!r || !r->texels) return 0;
    arrive(r), arrive(get(r->memory, K_BUFFER));
    if (r->dirty && r->texels2) { /* drawn by an earlier pass */
        if (codes_out(r)) return -1;
        r->seen = 0;
    }
    if (others_newer(r) && linear_out(get(r->memory, K_BUFFER))) return -1;
    if (r->seen == cb_no) return 0;
    r->seen = cb_no;
    if (r->ahead) return 0;
    struct obj *b = get(r->memory, K_BUFFER);
    if (r->dirty && !b->dirty && stays(r)) return 0; /* since an earlier command buffer */
    if (b && buf_out(b)) return -1; /* its own newer texels, too, or the app's would go over them */
    if (codes_plain(r->blocks)) return codes_in(r);
    if (copies) return tex_in_copied(r);
    if (settle()) return -1;
    unsigned size[3] = {r->shape.width, r->shape.height, 1};
    if (unpacked(r)) return blocks_write(r, 0, 0, zero3, size, r->texels, r->stride, 0, (uint64_t)r->stride * r->shape.height);
    return rwa_texture_write(r->tex, 0, 0, zero3, size, r->texels, r->stride, why, sizeof why);
}
static void tex_dirty(struct obj *t) {
    struct obj *r = get(t->root, K_TEXTURE);
    if (r && r->texels && !unpacked(r)) {
        struct obj *b = get(r->memory, K_BUFFER);
        if (r->drawn_in != commands) r->owed = r->dirty, r->drawn_in = commands;
        r->dirty = 1, touch(r->id);
        if (b && b->buf) b->drawn_over = 1, touch(b->id);
    }
    if (r) free(r->words), r->words = NULL;
}
/* by a shader or a draw, which leave finer values than a format of codes has */
static void tex_drawn(struct obj *t) {
    marks++;
    struct obj *r = get(t->root, K_TEXTURE);
    if (r && codes_coarse(t->blocks)) {
        if (!r->rough) memset(quiet, 0, n_objs); /* its views are to be rounded before they are used */
        r->rough = t->blocks;
    }
    tex_dirty(t);
}
/* a linear texture's texels, back to the app's memory */
static int tex_out(struct obj *r) {
    arrive(r);
    if (r->blocks) return codes_out(r);
    r->dirty = 0;
    if ((r->ahead = r->keep)) return 0;
    const unsigned size[3] = {r->shape.width, r->shape.height, 1};
    const size_t bytes = (size_t)r->stride * r->shape.height;
    count_why(brought, "before it", r->root);
    if (rwa_texture_read(r->tex, 0, 0, zero3, size, r->texels, r->stride, why, sizeof why)) return r->known = 0, -1;
    struct obj *b = get(r->memory, K_BUFFER);
    if (b) linear_old(b);
    if (b && b->seen && buf_changed_at(b, (uint64_t)(r->texels - b->p), bytes)) return -1; /* the card has a copy of them there, too */
    if (copies && (r->last || (r->last = malloc(bytes)))) memcpy(r->last, r->texels, bytes), r->known = 1;
    return 0;
}
/* before a buffer is used that a texture of its bytes was drawn into. Not for the draws of that very pass: what they would
 * read is undefined, and other parts of a large buffer may be all they want */
static int drawing; /* the command is one of a pass */
static int linear_out(struct obj *b) {
    for (unsigned i = 0; drawing && i < pass.colors && i < 8; i++) {
        const struct obj *t = get(pass.color[i].tex, K_TEXTURE), *r = t ? get(t->root, K_TEXTURE) : NULL;
        if (r && get(r->memory, K_BUFFER) == b) return 0;
    }
    b->drawn_over = 0;
    int rc = buf_out(b); /* what the card wrote there before, first */
    for (struct obj *r = b->linear; r && !rc; r = r->linear) {
        if (!r->dirty) continue;
        const int now = r->drawn_in == commands, later = now || r->lent == cb_no; /* it is written after this, too */
        if (now ? r->owed : r->out_in != commands) {
            rc = settle() || tex_out(r) ? -1 : 0;
            r->owed = 0, r->out_in = commands;
        }
        if (later) r->dirty = b->drawn_over = 1, touch(r->id), touch(b->id);
    }
    return rc;
}
static int by_id(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
/* leaves only those that are dirty or drawn over, in the order of their IDs */
static void touched_sort(void) {
    uint32_t n = 0;
    int sorted = 1;
    for (uint32_t i = 0; i < n_touched; i++) {
        const uint32_t id = touched[i];
        const struct obj *r = objs[id];
        if (r && (r->dirty || r->drawn_over)) {
            if (n && touched[n - 1] > id) sorted = 0;
            touched[n++] = id;
        } else is_touched[id] = 0;
    }
    n_touched = n;
    if (!sorted) qsort(touched, n, sizeof *touched, by_id);
}
/* after a command buffer: which buffers still have newer texels in a texture */
static void touched_over(void) {
    for (uint32_t i = 0; i < n_touched; i++) {
        struct obj *r = objs[touched[i]], *b = r && r->kind == K_TEXTURE ? get(r->memory, K_BUFFER) : r;
        if (b && b->kind == K_BUFFER) none_over(b);
        if (b && b->drawn_over) touch(b->id);
    }
}
static int tex_out_all(void) {
    size_t room = copies ? BACK_BYTES : 0;
    touched_sort();
    for (uint32_t i = 0; i < n_touched && room; i++) {
        struct obj *r = objs[touched[i]];
        size_t n = r->kind == K_BUFFER && r->dirty && !r->hidden ? rwa_buffer_out_begin(r->buf, room) : 0;
        if (n) room -= n, pending = 1;
    }
    int rc = settle(); /* once for all of them */
    for (uint32_t i = 0; i < n_touched; i++) {
        struct obj *r = objs[touched[i]];
        if (r->kind == K_BUFFER && r->dirty && !r->hidden && buf_out(r)) rc = -1;
        if (r->kind == K_TEXTURE && r->dirty && !stays(r) && tex_out(r)) rc = -1;
    }
    touched_over();
    return rc;
}

/* The same after the answer, for a command buffer that wrote a few linear textures, or nothing that the app sees: a game's frame.
 * 0 if this isn't one */
static int out_later(void) {
    static const char *const app[] = {"the app can't take them later", "a part of a command buffer", "it shows a frame", "it wrote memory of the app's own"};
    struct obj *t[LATE_PICS];
    uint32_t ids[LATE_PICS];
    unsigned n = 0;
    size_t room = 0;
    if (late_on <= 0) return 0;
    if (!late_may) return now_for(app[late_why < 4 ? late_why : 0], 0);
    if (!pending) return 0;
    touched_sort();
    for (uint32_t k = 0; k < n_touched; k++) {
        const uint32_t i = touched[k];
        struct obj *r = objs[i];
        if (!r->dirty || (r->kind == K_BUFFER ? r->hidden : r->kind != K_TEXTURE)) continue;
        if (r->kind == K_TEXTURE && stays(r)) continue;
        if (r->kind == K_BUFFER) return now_for("it wrote a buffer that the app sees", i);
        if (r->keep && !r->blocks) continue;
        if (r->blocks || r->shape.type != 2) return now_for("it wrote a texture that is not plain", i);
        if (n == LATE_PICS) return now_for("it wrote many textures that the app sees", i);
        struct obj *b = get(r->memory, K_BUFFER);
        if (b && b->seen) return now_for("the card has a texture's texels as a buffer, too", r->memory);
        for (unsigned k = 0; b && k < n; k++)
            if (t[k]->memory == r->memory && t[k]->texels < r->texels + (size_t)r->stride * r->shape.height &&
                r->texels < t[k]->texels + (size_t)t[k]->stride * t[k]->shape.height) return now_for("it wrote two textures over each other", r->memory);
        room += (size_t)r->stride * r->shape.height;
        if (n && room > LATE_BYTES) return now_for("it wrote more texels than there is room for", i);
        ids[n] = i, t[n++] = r;
    }
    struct late *l = late_next();
    if (!l) return 0;
    for (unsigned i = 0; i < n; i++) arrive(t[i]);
    const unsigned set = late_set % LATE_SETS;
    if (n) late_wait(late_sets[set].used);
    l->n = n ? n : 1; /* without a texture, one that only waits */
    for (unsigned i = 0; i < l->n; i++) {
        struct late_pic *p = &l->at[i];
        p->pic = n ? late_sets[set].pic[i] : l->only;
        struct obj *r = n ? t[i] : NULL;
        const size_t bytes = r ? (size_t)r->stride * r->shape.height : 0;
        if (r && !r->last) r->last = malloc(bytes);
        if (rwa_picture_begin(p->pic, r ? r->tex : NULL)) {
            if (i) pending = 1, settle(); /* the others' pictures are done with, unused */
            while (i) rwa_picture_end(l->at[--i].pic);
            l->n = 0;
            return now_for("no picture of it", 0);
        }
        *p = (struct late_pic){p->pic, r ? r->texels : NULL, r ? r->last : NULL, r ? r->stride : 0, bytes};
    }
    pending = 0;
    ctl->later = late_go();
    if (n) late_sets[set].used = late_sent, late_set++;
    for (unsigned i = 0; i < n; i++) {
        struct obj *b = get(t[i]->memory, K_BUFFER);
        t[i]->dirty = t[i]->ahead = 0, t[i]->known = t[i]->last != NULL, t[i]->late = late_sent;
        count_why(brought, "after the answer", ids[i]);
        if (b) b->late = late_sent;
    }
    for (uint32_t i = 0; i < n_touched; i++) {
        struct obj *r = objs[touched[i]];
        if (r && r->kind == K_TEXTURE && r->keep && r->dirty) r->dirty = 0, r->ahead = 1;
    }
    touched_over();
    return 1;
}

/* The buffers that cost an app the most: comparing them to find what it wrote, and reading them back from the card */
static void tally(unsigned n) {
    for (int back = 0; back < 2; back++)
        for (int k = 0; k < 4; k++) {
            struct obj *most = NULL;
            uint32_t id = 0;
            for (uint32_t i = 1; i < n_objs; i++) {
                struct obj *o = objs[i];
                if (o && o->kind == K_BUFFER && (back ? o->came : o->looked) > (most ? back ? most->came : most->looked : 0)) most = o, id = i;
            }
            const uint64_t bytes = !most ? 0 : back ? most->came : most->looked;
            if (bytes / n < 65536) break;
            printf("app %d: buffer %u of %zu KB: %llu KB for each command buffer %s, last for %s\n", (int)ctl->pid, id, most->size >> 10,
                   (unsigned long long)(bytes / n >> 10), back ? "read back" : "compared", back ? most->came_from : most->looked_as);
            if (back) most->came = 0;
            else most->looked = 0;
        }
    for (uint32_t i = 1; i < n_objs; i++)
        if (objs[i]) objs[i]->looked = objs[i]->came = 0;
}
/* what a shader reads when the app bound nothing: Metal gives zeros */
static struct rwa_texture_shape nothing_shape(const struct rwa_texture_decl *d) {
    unsigned e = d->element == RWA_ELEMENT_INT ? 1 : d->element == RWA_ELEMENT_UINT ? 2 : 0;
    return (struct rwa_texture_shape){.pixel_format = e == 1 ? 74 : e == 2 ? 73 : 70, .type = d->type & 15, .width = 4,
                                      .height = (d->type & 15) == 9 ? 1 : 4, .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 3};
}
static struct rwa_texture *nothing(const struct rwa_texture_decl *d) {
    static struct rwa_texture *have[16][3];
    static uint8_t asked[16][3]; /* some shapes are refused: an empty slot reads as zeros, too */
    unsigned e = d->element == RWA_ELEMENT_INT ? 1 : d->element == RWA_ELEMENT_UINT ? 2 : 0, ty = d->type & 15;
    if (asked[ty][e]++) return asked[ty][e] = 1, have[ty][e];
    struct rwa_texture_shape s = nothing_shape(d);
    return have[ty][e] = rwa_texture_create(dev, &s, why, sizeof why);
}
static struct rwa_sampler *plain_sampler(void) {
    static struct rwa_sampler *s;
    struct rwa_sampler_state st = {.max_anisotropy = 1, .normalized_coordinates = 1, .lod_max = 1000};
    if (!s) s = rwa_sampler_create(dev, &st, why, sizeof why);
    return s;
}

static struct rwa_buffer *zeros(void) {
    static struct rwa_buffer *b;
    if (!b && (b = rwa_buffer_create(dev, 65536, why, sizeof why))) { /* no shader declares more */
        void *p = rwa_buffer_map(b);
        if (p) memset(p, 0, 65536);
    }
    return b;
}

struct bound {
    struct rwa_buffer *buf[MA_BUFS + 1]; /* the last: the pass's explicit imageblock (AIR_CELLS_BUFFER) */
    struct rwa_buffer_bind tab[MA_BUFS + 1];
    struct rwa_sampler *smp[MA_SMPS];
    struct rwa_vertex_stream vs[MA_BUFS];
    struct rwa_texture *tex[MA_ALL_TEXS]; /* set as far as the function's last one: bind() */
};
static uint32_t far_ids[MA_FARS][MA_ALL_TEXS - MA_TEXS]; /* MA_FAR_TEXTURE */
static uint32_t texture_id(const struct ma_stage *s, unsigned i) {
    if (i < MA_TEXS) return s->tex[i];
    return i < MA_ALL_TEXS && s->far && s->far <= MA_FARS ? far_ids[s->far - 1][i - MA_TEXS] : 0;
}
/* streams: the buffer indices the vertex descriptor fetches from, which are not arguments */
static struct rwa_buffer *cells(void);
static struct rwa_buffer *patches; /* AIR_PATCHES_BUFFER or AIR_MESH_BUFFER, during a draw of patches or meshes */
/* what an app's gpuAddress or gpuResourceID names: an address has the ID in its high half */
static struct obj *named_by(uint64_t v, int kind, uint64_t *offset) {
    *offset = v >> 32 ? (uint32_t)v : 0;
    if (v >> 32 && kind != K_BUFFER) return NULL;
    return get(v >> 32 ? (uint32_t)(v >> 32) : (uint32_t)v, kind);
}
/* Buffers that shaders may write through argument buffers, in this command buffer. MoltenVK says so of all that a shader
 * could write, and few are written: they count as such once a shader runs that stores anything that way */
static struct { uint32_t *id; size_t n, room; } lent;
static int lend(struct obj *b, uint32_t id) {
    if (b->lent == cb_no) return 0;
    if (lent.n == lent.room) {
        const size_t room = lent.room * 2 + 64;
        uint32_t *more = realloc(lent.id, room * sizeof *more);
        if (!more) return bad("out of memory");
        lent.id = more, lent.room = room;
    }
    lent.id[lent.n++] = id;
    b->lent = cb_no;
    return 0;
}
static int lent_written(void) {
    reading = writing = "useResource";
    for (size_t i = 0; i < lent.n; i++) {
        struct obj *b = get(lent.id[i], K_BUFFER);
        if (!b || b->lent != cb_no) continue;
        if (buf_in(b, 0)) return -1;
        buf_written(b);
    }
    return 0;
}
/* Buffers that the app declared in this command buffer and nothing has read yet. Games declare all that they have loaded, in
 * every frame, and comparing it takes milliseconds: only a shader that can reach more than what is bound or named needs it */
static struct { uint32_t *id; size_t n, room; } declared;
static int declare_use(struct obj *b, uint32_t id) {
    if (b->declared == cb_no || (in_already(b) && !b->from)) return 0;
    if (declared.n == declared.room) {
        const size_t room = declared.room * 2 + 256;
        uint32_t *more = realloc(declared.id, room * sizeof *more);
        if (!more) return bad("out of memory");
        declared.id = more, declared.room = room;
    }
    declared.id[declared.n++] = id;
    b->declared = cb_no;
    return 0;
}
static int declared_in(void) {
    reading = "useResource";
    for (size_t i = 0; i < declared.n; i++) {
        struct obj *b = get(declared.id[i], K_BUFFER);
        if (!b) continue;
        b->declared = 0;
        if (buf_in(b, 0)) return -1;
    }
    declared.n = 0;
    return 0;
}
/* The members of argument buffers, from the bytes that the app wrote there; 0 leaves what MA_ENCODE set */
static int find_handles(const struct ma_stage *s, const struct obj *p, int stage) {
    static struct rwa_handle h[1024];
    const unsigned n = p->rp ? rwa_render_handles(p->rp, stage, h, 1024) : rwa_compute_handles(p->cs, h, 1024);
    for (unsigned i = 0; i < n; i++) {
        struct obj *b = h[i].buffer < MA_BUFS ? get(s->buf[h[i].buffer].id, K_BUFFER) : NULL;
        const uint64_t base = b ? s->buf[h[i].buffer].offset : 0, at = base + h[i].offset;
        uint64_t v, offset;
        if (!b) continue;
        if (at + sizeof v > b->size) {
            if (declared_in()) return -1;
            continue;
        }
        if (buf_out_part(b, at, sizeof v)) return -1;
        memcpy(&v, b->p + at, sizeof v);
        struct obj *o = named_by(v, h[i].data ? K_BUFFER : h[i].sampler ? K_SAMPLER : K_TEXTURE, &offset);
        if (!v || (h[i].data && (!o || offset > o->size))) {
            if (h[i].data && (v || b->encoded) && declared_in()) return -1; /* what it was before, then */
            continue;
        }
        if (h[i].data) {
            reading = writing = "an argument buffer's member";
            if (buf_in(o, 0)) return -1;
            early_member(o->id);
            if ((copies || o->linear) && h[i].write && !p->near[stage]) buf_written(o);
            if (rwa_argbuf_encode_buffer(b->buf, base, h[i].member, o->buf, offset, why, sizeof why)) return -1;
            continue;
        }
        if (h[i].sampler) {
            if (rwa_argbuf_encode_sampler(b->buf, base, h[i].member, o ? o->smp : plain_sampler(), why, sizeof why)) return -1;
            continue;
        }
        if (o && tex_in(o)) return -1;
        if (o && h[i].write) tex_drawn(o);
        if (rwa_argbuf_encode_texture(b->buf, base, h[i].member, o ? o->tex : NULL, why, sizeof why)) return -1;
    }
    return n == 1024 ? declared_in() : 0; /* there may be more */
}
/* What the draw being prepared fetches of its vertex buffers, in vertices and instances; off: anything, as far as is known */
static struct { int on; uint64_t vertex, vertices, instance, instances; } fetched;
/* takes in what it fetches of a buffer bound as stream k */
static int stream_in(struct obj *o, const struct ma_bind *b, const struct rwa_render_shape *s, unsigned k) {
    if (!fetched.on || s->vertex_layout[k].step_function > 2) return buf_in(o, b->offset);
    uint64_t bytes = 0, first = 0, count = 1, stride = s->vertex_layout[k].stride;
    const uint64_t rate = MAX2(s->vertex_layout[k].step_rate, 1);
    for (unsigned i = 0; i < 31; i++)
        if (s->vertex_attribute[i].format && s->vertex_attribute[i].buffer_index == k)
            bytes = MAX2(bytes, s->vertex_attribute[i].offset + 16ull); /* no format has more */
    if (stride == ~0u) stride = b->stride ? b->stride - 1 : 0;
    if (s->vertex_layout[k].step_function == 1) first = fetched.vertex, count = fetched.vertices;
    if (s->vertex_layout[k].step_function == 2) first = fetched.instance, count = (fetched.instances - 1) / rate + 1;
    return buf_in_range(o, b->offset + first * stride, b->offset + (first + count - 1) * stride + bytes);
}
/* The least and the most of a draw's indices; the indices of large models are looked through once, not in every frame */
static struct looked_through { uint64_t sent, offset; uint32_t count, how, least, most; } looked_through[1024];
static void index_range(const struct obj *ib, uint64_t offset, uint32_t count, int wide, int strip, uint32_t *least, uint32_t *most) {
    const uint64_t sent = rwa_buffer_sent(ib->buf);
    const uint32_t how = (uint32_t)(wide | strip << 1);
    struct looked_through *l = &looked_through[(sent * 31 + offset / 2 * 7 + count) % 1024];
    if (sent && l->sent == sent && l->offset == offset && l->count == count && l->how == how) {
        *least = l->least, *most = l->most;
        return;
    }
    const uint16_t *half = (const void *)(ib->p + offset);
    const uint32_t *whole = (const void *)half;
    uint32_t a = ~0u, b = 0;
    /* a loop for each kind, so that the compiler makes vectors of them; all ones start a strip again */
    if (strip && wide) {
        for (uint32_t i = 0; i < count; i++) a = MIN2(a, whole[i]), b = MAX2(b, whole[i] + 1);
        b = b ? b - 1 : 0;
    } else if (strip) {
        uint16_t c = 0xffff, d = 0;
        for (uint32_t i = 0; i < count; i++) c = MIN2(c, half[i]), d = MAX2(d, (uint16_t)(half[i] + 1));
        a = c == 0xffff ? ~0u : c, b = d ? d - 1u : 0;
    } else if (wide) {
        for (uint32_t i = 0; i < count; i++) a = MIN2(a, whole[i]), b = MAX2(b, whole[i]);
    } else {
        uint16_t c = 0xffff, d = 0;
        for (uint32_t i = 0; i < count; i++) c = MIN2(c, half[i]), d = MAX2(d, half[i]);
        a = c, b = d;
    }
    *l = (struct looked_through){sent, offset, count, how, a, b};
    *least = a, *most = b;
}
/* before prepare(), for a draw whose counts and indices we know */
static void fetches(const struct ma_draw *m) {
    struct obj *ib = get(m->index, K_BUFFER);
    int64_t low = m->start, high = (int64_t)m->start + m->count - 1;
    fetched.on = 0;
    if (!copies || m->indirect || !m->count || !m->instances) return;
    if (m->index_type != ~0u) {
        const unsigned size = m->index_type ? 4 : 2;
        if (!ib || !ib->p || ib->dirty || m->index_offset % size || m->index_offset > ib->size ||
            (m->h.len >= sizeof *m && (m->restart || m->restart_index)) ||
            m->count > (ib->size - m->index_offset) / size) return;
        uint32_t least, most;
        /* first the card gets them, which also says whether they are still the same */
        reading = "indices";
        if (buf_in_range(ib, m->index_offset, m->index_offset + (uint64_t)m->count * size)) return; /* prepare() fails too, and says why */
        index_range(ib, m->index_offset, m->count, size == 4, m->prim == 2 || m->prim == 4, &least, &most);
        if (least > most) return;
        low = (int64_t)least + m->base_vertex, high = (int64_t)most + m->base_vertex;
        if (low < 0) return;
    }
    fetched.vertex = (uint64_t)low, fetched.vertices = (uint64_t)(high - low + 1);
    fetched.instance = m->base_instance, fetched.instances = m->instances;
    fetched.on = 1;
}
static int bind(const struct ma_stage *s, const struct obj *p, int stage, unsigned streams, struct bound *b,
                struct rwa_bindings *out, int dry) {
    unsigned textures = 0;
    for (unsigned i = 0; i < p->decls[stage]; i++)
        if (p->decl[stage][i].index >= textures && p->decl[stage][i].index < MA_ALL_TEXS) textures = p->decl[stage][i].index + 1;
    memset(b, 0, offsetof(struct bound, tex) + textures * sizeof *b->tex);
    if (p->handles[stage] && !dry && find_handles(s, p, stage)) return -1;
    if (declared.n && !dry && p->reaches[stage] && declared_in()) return -1;
    if (lent.n && !dry && !p->near[stage] && lent_written()) return -1;
    for (unsigned i = 0; i < MA_BUFS; i++) {
        struct obj *o = get(s->buf[i].id, K_BUFFER);
        if (o && s->buf[i].offset >= o->size) o = NULL; /* nothing of it is left to read */
        if (!o && streams >> i & 1) b->vs[i] = (struct rwa_vertex_stream){.buffer = zeros()};
        else if (!o && p->uses[stage] >> i & 1) b->buf[i] = zeros(); /* RenderBox leaves some empty */
        if (!o) continue;
        if ((copies || o->linear) && !dry && ((streams | p->uses[stage]) >> i & 1)) {
            reading = streams >> i & 1 ? "vertices" : "an argument", writing = "an argument";
            /* a game may keep its constants for all draws, and for some frames, in one buffer of many megabytes */
            const uint64_t offset = s->buf[i].offset, extent = streams >> i & 1 ? 0 : p->extent[stage][i];
            if (streams >> i & 1 && !(p->uses[stage] >> i & 1) ? stream_in(o, &s->buf[i], &p->rs, i)
                : extent ? buf_in_range(o, offset, offset + extent) : buf_in(o, offset)) return -1;
            if (p->writes[stage] >> i & 1) buf_written(o);
        }
        if (streams >> i & 1) {
            b->vs[i].buffer = o->buf;
            b->vs[i].offset = s->buf[i].offset;
            b->vs[i].stride = s->buf[i].stride;
        } else {
            b->buf[i] = b->tab[i].buffer = o->buf;
            b->tab[i].offset = s->buf[i].offset;
            b->tab[i].stride = s->buf[i].stride;
        }
    }
    if (p->uses[stage] >> MA_BUFS & 1) {
        const int pass_wide = stage || (p->cs && !p->meshes);
        b->buf[MA_BUFS] = b->tab[MA_BUFS].buffer = dry ? zeros() : pass_wide ? cells() : patches;
        if (!b->buf[MA_BUFS]) return pass_wide ? -1 : bad("a draw with a function for patches or meshes");
    }
    for (unsigned i = 0; i < p->decls[stage]; i++) {
        const struct rwa_texture_decl *d = &p->decl[stage][i];
        if (d->index >= MA_ALL_TEXS) continue;
        const uint32_t id = texture_id(s, d->index);
        struct obj *o = get(id, K_TEXTURE);
        if (lost(id)) return bad(NO_TEXTURE);
        if (!o) {
            b->tex[d->index] = nothing(d);
            continue;
        }
        if (!dry && tex_in(o)) return -1;
        if (!dry && d->usage & 2) tex_drawn(o);
        b->tex[d->index] = o->tex;
    }
    for (unsigned i = 0; i < MA_SMPS; i++) {
        struct obj *o = get(s->smp[i], K_SAMPLER);
        b->smp[i] = o ? o->smp : plain_sampler();
    }
    *out = (struct rwa_bindings){.buffers = b->buf, .buffer_count = MA_BUFS + 1, .textures = b->tex, .texture_count = textures,
                                 .samplers = b->smp, .sampler_count = MA_SMPS};
    return 0;
}

/* ---- pipelines ---- */
static void keep_code(const struct obj *o, const struct ma_code *c) {
    const char *dir = getenv("MALUM_APP_DUMP");
    static unsigned n;
    char path[300];
    if (!dir || ++n > 400) return;
    for (int s = 0; s < 2; s++) {
        uint32_t len = s ? c->fs_len : c->vs_len;
        if (!len) continue;
        snprintf(path, sizeof path, "%s/%u-%u-%c.air", dir, ctl->pid, n, s ? 'f' : o->kind == K_COMPUTE ? 'k' : 'v');
        FILE *f = fopen(path, "wb");
        if (!f) return;
        fwrite(o->code + (s ? c->vs_len : 0), 1, len, f);
        fclose(f);
        printf("%s: %s\n", path, s ? c->fs : c->vs);
    }
}
static int take_code(struct obj *o, const struct ma_code *c, const uint8_t *bytes, const uint8_t *end) {
    size_t have = (size_t)(end - bytes);
    if (c->vs_len > have || c->fs_len > have - c->vs_len || c->linked > 256) return bad("cut-off code");
    o->code = malloc(have + 1);
    if (!o->code) return bad("out of memory");
    memcpy(o->code, bytes, have);
    size_t at = c->vs_len + (size_t)c->fs_len;
    struct rwa_linked_function *l = c->linked ? calloc(c->linked, sizeof *l) : NULL;
    for (uint32_t i = 0; i < c->linked; i++) {
        at = (at + 7) & ~(size_t)7;
        struct ma_linked *m = (void *)(o->code + at);
        if (at + sizeof *m > have || m->len > have - at - sizeof *m) {
            free(l);
            return bad("cut-off linked code");
        }
        m->name[sizeof m->name - 1] = 0;
        l[i] = (struct rwa_linked_function){m->name, m + 1, m->len, m->name, c->depth & ~MA_COMMANDS};
        at += sizeof *m + m->len;
    }
    for (uint32_t i = 0; i < c->linked; i++) printf("app %d: links %s (%zu bytes) into %.60s\n", ctl->pid, l[i].name, l[i].size, c->fs_len ? c->fs : c->vs);
    if (l) {
        rwa_linked_register(o->code, c->vs_len, l, c->linked);
        if (c->fs_len) rwa_linked_register(o->code + c->vs_len, c->fs_len, l, c->linked);
    }
    free(l);
    snprintf(o->name, sizeof o->name, "%.60s%s%.60s", c->vs, c->fs_len ? " / " : "", c->fs_len ? c->fs : "");
    keep_code(o, c);
    return 0;
}
/* the function's name, or NULL for a module's only function: CoreImage's joined kernels have names longer than the request holds */
static const char *entry(const char *name) { return name[0] && strlen(name) < 127 ? name : NULL; }
static int declare(struct obj *o, int stage, const uint8_t *bc, size_t size, const char *entry) {
    struct rwa_texture_decl d[MA_ALL_TEXS];
    unsigned n = 0;
    if (rwa_module_textures(dev, bc, size, entry, d, MA_ALL_TEXS, &n, why, sizeof why)) return -1;
    if (n > MA_ALL_TEXS) n = MA_ALL_TEXS;
    o->decls[stage] = n;
    o->decl[stage] = malloc((n + 1) * sizeof *d);
    memcpy(o->decl[stage], d, n * sizeof *d);
    return 0;
}
static double clock_ms(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
#ifdef __APPLE__ /* CLOCK_MONOTONIC costs more there, and this is read for each command */
static double now_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
#else
static double now_ms(void) { return clock_ms(CLOCK_MONOTONIC); }
#endif
static uint64_t compared_ns(void) { return (uint64_t)(now_ms() * 1e6); }
static int answer(const void *p, size_t n) {
    if (n > MA_DATA_SIZE) return bad("a reply that does not fit");
    memcpy(data, p, n);
    ctl->out_len = (uint32_t)n;
    return 0;
}
/* the pipeline of a kernel, with formats of a tile function, or an object or mesh function; bytes: its code */
static int kernel_code(struct obj *o, struct ma_code c, const struct ma_stage_in *staged, const uint32_t *formats, const uint8_t *bytes,
                       const uint8_t *end, struct ma_pipe_info *r) {
    c.vs[127] = c.fs[127] = 0;
    c.fs_len = 0;
    double t = now_ms();
    if (take_code(o, &c, bytes, end)) return -1;
    snprintf(named, sizeof named, "kernel %s", o->name);
    struct rwa_stage_in in = {{{0}}};
    _Static_assert(sizeof in == sizeof *staged, "both are Metal's numbers in the same order");
    if (staged) memcpy(&in, staged, sizeof in);
    rwa_stage_in_register(o->code, c.vs_len, &in);
    o->tiles = formats != NULL;
    rwa_tile_register(o->code, c.vs_len, formats);
    o->cs = rwa_compute_create(dev, o->code, c.vs_len, entry(c.vs), &o->ci, why, sizeof why);
    int rc = !o->cs || declare(o, 0, o->code, c.vs_len, entry(c.vs)) ? -1 : 0;
    rwa_tile_register(o->code, c.vs_len, NULL); /* the memory may hold another stage later */
    if (rc) return rc;
    if (rwa_compute_cell_bytes(o->cs) > cell_bytes) cell_bytes = rwa_compute_cell_bytes(o->cs);
    o->uses[0] = rwa_compute_buffers(o->cs, 0), o->writes[0] = rwa_compute_buffers(o->cs, 1);
    for (unsigned i = 0; i < MA_BUFS; i++) o->extent[0][i] = rwa_compute_extent(o->cs, i);
    o->handles[0] = rwa_compute_handles(o->cs, &(struct rwa_handle){0}, 1);
    o->near[0] = rwa_compute_stores_near(o->cs);
    o->reaches[0] = rwa_compute_reaches(o->cs);
    o->copies_bytes = rwa_compute_copies_bytes(o->cs);
    printf("kernel %s: %.0f ms, %u buffers, %u textures\n", o->name, now_ms() - t, o->ci.buffers, o->decls[0]);
    *r = (struct ma_pipe_info){o->ci.max_threads_per_group, o->ci.thread_execution_width, o->ci.static_shared_bytes,
                               o->ci.argbuf_mask, o->ci.stated_threads};
    if (!formats && !o->meshes && o->ci.stated_threads > 1024) return bad("more than 1024 threads in a threadgroup");
    if (!formats && !o->meshes && o->ci.static_shared_bytes > 32768) return bad("more than 32 KiB of threadgroup memory");
    struct rwa_mesh_info mesh;
    if (c.depth & MA_COMMANDS && rwa_compute_takes_textures(o->cs) && !(rwa_compute_mesh(o->cs, &mesh) && !mesh.object))
        return bad("a texture or sampler argument, and indirect command buffers");
    if (rwa_compute_mesh(o->cs, &mesh) != o->meshes) return bad("a function of another kind than its pipeline");
    return 0;
}
static int kernel_pipe(uint32_t id, struct ma_code c, const struct ma_stage_in *staged, const uint32_t *formats, const uint8_t *bytes,
                       const uint8_t *end) {
    struct ma_pipe_info r;
    struct obj *o = put(id, K_COMPUTE);
    if (!o) return bad("a pipeline ID in use");
    return kernel_code(o, c, staged, formats, bytes, end, &r) ? -1 : answer(&r, sizeof r);
}
static int compute_pipe(const struct ma_compute_pipe *m, const uint8_t *end) {
    return kernel_pipe(m->id, m->code, m->staged ? &m->in : NULL, NULL, (const uint8_t *)(m + 1), end);
}
static int tile_pipe(const struct ma_tile_pipe *m, const uint8_t *end) {
    uint32_t format[8];
    for (int i = 0; i < 8; i++) format[i] = kept_as(m->format[i]);
    return kernel_pipe(m->id, m->code, NULL, format, (const uint8_t *)(m + 1), end);
}
static int render_code(struct obj *o, const struct ma_render_pipe *m, const uint8_t *bytes, const uint8_t *end) {
    struct ma_code c = m->code;
    c.vs[127] = c.fs[127] = 0;
    double t = now_ms();
    if (take_code(o, &c, bytes, end)) return -1;
    snprintf(named, sizeof named, "pipeline %s", o->name);
    o->tess = m->tess;
    struct rwa_render_shape *s = &o->rs;
    s->color_count = m->colors > 8 ? 8 : m->colors;
    s->color_blend_count = s->color_count;
    s->depth_format = m->depth;
    s->stencil_format = m->stencil;
    if (m->depth && m->stencil && m->depth != m->stencil) s->depth_format = s->stencil_format = 260; /* join() */
    s->sample_count = m->samples;
    s->samples_dropped = m->legacy.dropped;
    s->alpha_test = m->legacy.alpha_test;
    s->logic_operation = m->legacy.logic;
    s->covers = m->legacy.covers;
    s->sample_coverage = m->legacy.coverage;
    s->compare_clamps = m->legacy.clamps;
    s->kind = m->legacy.kind;
    s->topology = m->legacy.topology;
    if (!m->samples) return bad("no samples");
    for (unsigned i = 0; i < s->color_count; i++) {
        const struct ma_blend *b = &m->color[i];
        s->color_format[i] = kept_as(b->format);
        if (s->color_format[i] != b->format) s->stand_ins |= 1u << i;
        if (codes_blend_halves(b->format)) s->stand_ins |= 0x10000u << i;
        if (b->on && codes_blend_halves(b->format)) codes_blend_range(b->format, s->blend_range[i]);
        s->color_blend[i] = (struct rwa_color_blend){b->on, b->rgb_op, b->a_op, b->src_rgb, b->dst_rgb, b->src_a,
                                                     b->dst_a, codes_opaque(b->format) ? b->mask & ~1u : b->mask};
    }
    for (unsigned i = 0; i < 31; i++) {
        s->vertex_attribute[i].format = m->attr[i].format;
        s->vertex_attribute[i].offset = m->attr[i].offset;
        s->vertex_attribute[i].buffer_index = m->attr[i].buffer;
        s->vertex_layout[i].stride = m->layout[i].stride;
        s->vertex_layout[i].step_function = m->layout[i].step;
        s->vertex_layout[i].step_rate = m->layout[i].rate;
    }
    const uint8_t *fs = c.fs_len ? o->code + c.vs_len : NULL;
    o->rp = rwa_render_create(dev, o->code, c.vs_len, entry(c.vs), fs, c.fs_len, fs ? entry(c.fs) : NULL, s, &o->ri, why, sizeof why);
    if (!o->rp) return -1;
    if (rwa_render_draws_mesh(o->rp) != !!o->run[1]) return bad("a function of another kind than its pipeline");
    if (c.depth & MA_COMMANDS && ((!o->run[1] && rwa_render_takes_textures(o->rp, false)) ||
                                  (fs && s->color_count && rwa_render_takes_textures(o->rp, true))))
        return bad("a texture or sampler argument, and indirect command buffers");
    if (!o->run[1] && declare(o, 0, o->code, c.vs_len, entry(c.vs))) return -1;
    if (fs && declare(o, 1, fs, c.fs_len, entry(c.fs))) return -1;
    for (int st = 0; st < 2; st++) {
        o->uses[st] = rwa_render_buffers(o->rp, st, 0), o->writes[st] = rwa_render_buffers(o->rp, st, 1);
        for (unsigned i = 0; i < MA_BUFS; i++) o->extent[st][i] = rwa_render_extent(o->rp, st, i);
        o->handles[st] = rwa_render_handles(o->rp, st, &(struct rwa_handle){0}, 1);
        o->near[st] = rwa_render_stores_near(o->rp, st);
        o->reaches[st] = rwa_render_reaches(o->rp, st);
    }
    if (rwa_render_cell_bytes(o->rp) > cell_bytes) cell_bytes = rwa_render_cell_bytes(o->rp);
    printf("pipeline %s: %.0f ms\n", o->name, now_ms() - t);
    return 0;
}
static int render_pipe(const struct ma_render_pipe *m, const uint8_t *end) {
    struct ma_pipe_info r = {0};
    struct obj *o = put(m->id, K_RENDER);
    if (!o) return bad("a pipeline ID in use");
    struct ma_render_pipe *asked = malloc(m->h.len);
    if (!asked) return bad("out of memory");
    memcpy(asked, m, m->h.len);
    asked->id = 0;
    const uint64_t sum = sum_of(asked);
    struct obj *same = spare(asked, sum);
    if (same) {
        free(asked);
        forget(o);
        objs[m->id] = same;
        return answer(&r, sizeof r);
    }
    if (render_code(o, m, (const uint8_t *)(m + 1), end)) {
        free(asked);
        return -1;
    }
    o->asked = asked;
    o->sum = sum;
    return answer(&r, sizeof r);
}
static int mesh_pipe(const struct ma_mesh_pipe *m, const uint8_t *end) {
    const uint8_t *at = (const uint8_t *)(m + 1);
    struct ma_pipe_info r[2] = {{0}};
    if (m->object_bytes > (size_t)(end - at)) return bad("cut-off code");
    const uint8_t *rest = at + m->object_bytes;
    struct obj *o = put(m->r.id, K_RENDER);
    if (!o) return bad("a pipeline ID in use");
    for (int i = m->object_bytes ? 0 : 1; i < 2; i++) {
        struct obj *f = o->run[i] = calloc(1, sizeof *f);
        if (!f) return bad("out of memory");
        f->kind = K_COMPUTE;
        f->meshes = 1;
        struct rwa_mesh_info info;
        if (i ? kernel_code(f, m->r.code, NULL, NULL, rest, end, &r[i]) : kernel_code(f, m->object, NULL, NULL, at, rest, &r[i])) return -1;
        rwa_compute_mesh(f->cs, &info);
        if (info.object == i) return bad("a function of another kind than its pipeline");
    }
    o->raster = m->raster;
    return (m->raster && render_code(o, &m->r, rest, end)) ? -1 : answer(r, sizeof r);
}

/* ---- what an argument buffer leads to, and visibility results ---- */
static int args_of(const struct ma_args *m, const uint8_t *end) {
    static struct rwa_argbuf_layout l[MA_BUFS];
    char name[128];
    unsigned n = 0;
    snprintf(name, sizeof name, "%.127s", m->name);
    snprintf(named, sizeof named, "argument buffer %u of %s", m->index, name);
    if (m->code_len > (size_t)(end - (const uint8_t *)(m + 1))) return bad("cut-off code");
    if (rwa_module_argbufs(dev, m + 1, m->code_len, entry(name), l, MA_BUFS, &n, why, sizeof why)) return -1;
    for (unsigned i = 0; i < n; i++) {
        if (l[i].metal_index != m->index) continue;
        struct ma_args_info r = {l[i].encoded_length, l[i].alignment, l[i].member_count, 0, {{0}}};
        for (unsigned k = 0; k < r.count && k < MA_MEMBERS; k++) {
            const struct rwa_argbuf_member *x = &l[i].members[k];
            r.member[k] = (struct ma_member){x->id, x->kind, x->offset, x->size};
        }
        return answer(&r, sizeof r);
    }
    /* one that the function declares and never reads is not listed: its encoder has nothing to write */
    struct ma_args_info none = {8, 8, 0, 0, {{0}}};
    return answer(&none, sizeof none);
}
static int reflect(const struct ma_args *m, const uint8_t *end) {
    char name[128];
    void *r;
    size_t n = 0;
    snprintf(name, sizeof name, "%.127s", m->name);
    snprintf(named, sizeof named, "the arguments of %s", name);
    if (m->code_len > (size_t)(end - (const uint8_t *)(m + 1))) return bad("cut-off code");
    if (rwa_module_reflect(m + 1, m->code_len, entry(name), &r, &n, why, sizeof why)) return -1;
    int rc = answer(r, n);
    free(r);
    return rc;
}
static int encode(const struct ma_encode *m) {
    struct obj *into = get(m->into, K_BUFFER);
    snprintf(named, sizeof named, "argument buffer member %u", m->member);
    if (!into) return bad("no such argument buffer");
    into->encoded = 1;
    if (m->kind == RWA_ARGBUF_TEXTURE) {
        struct obj *t = get(m->id, K_TEXTURE);
        return rwa_argbuf_encode_texture(into->buf, m->at, m->member, t ? t->tex : NULL, why, sizeof why);
    }
    if (m->kind == RWA_ARGBUF_SAMPLER) {
        struct obj *s = get(m->id, K_SAMPLER);
        return rwa_argbuf_encode_sampler(into->buf, m->at, m->member, s ? s->smp : NULL, why, sizeof why);
    }
    struct obj *b = get(m->id, K_BUFFER);
    if (b && !(b->seen && b->whole) && buf_in(b, 0)) return -1; /* the card needs its copy even if the app forgets MA_USE */
    return rwa_argbuf_encode_buffer(into->buf, m->at, m->member, b ? b->buf : NULL, m->offset, why, sizeof why);
}
static int use(const struct ma_use *m) {
    if (!m->write && m->id < n_objs && quiet[m->id]) {
        if (quiet[m->id] == 2) in_row = NULL;
        return 0;
    }
    struct obj *b = get(m->id, K_BUFFER), *t = get(m->id, K_TEXTURE);
    if (b && copies && !b->own && !m->write && b->declared == cb_no) return 0; /* games declare thousands, for each encoder */
    name_no("use of ", m->id);
    if (t || m->write) in_row = NULL;
    if (b) {
        reading = "useResource";
        if (!copies || b->own ? buf_in(b, 0) : declare_use(b, m->id)) return -1;
        if (copies && !b->own && b->hidden && b->seen && !b->from) quiet[m->id] = 1;
        if ((copies || b->linear) && m->write && lend(b, m->id)) return -1;
    }
    if (t) {
        struct obj *r = get(t->root, K_TEXTURE);
        if (tex_in(t)) return -1;
        if (m->write) tex_drawn(t);
        if (m->write && r) r->lent = cb_no;
        if (r && !r->texels && !r->rough) quiet[m->id] = 2;
    }
    return 0;
}
static struct {
    struct rwa_visibility *v;
    uint32_t buffer, how;
    uint64_t offset;
    uint64_t *seen; /* the offsets that this pass has results at: more of them are added */
    size_t seens, room;
} counting;
static int count_end(void) {
    struct rwa_visibility *v = counting.v;
    if (!v) return 0;
    struct obj *b = get(counting.buffer, K_BUFFER);
    counting.v = NULL;
    writing = "visibility results";
    if (b && copies) buf_written(b);
    pending = 1;
    return rwa_visibility_end(dev, v, b ? b->buf : NULL, counting.offset,
                              !(counting.how & MA_VISIBLE_ADDS) ? RWA_VISIBLE_SET : counting.how & MA_VISIBLE_ANY ? RWA_VISIBLE_FLAG : RWA_VISIBLE_ADD,
                              why, sizeof why);
}
static int count(const struct ma_visible *m) {
    snprintf(named, sizeof named, "visibility result");
    if (count_end()) return -1;
    if (!m->buffer) return 0;
    struct obj *b = get(m->buffer, K_BUFFER);
    if (!b || !b->buf) return bad("no such buffer");
    if (buf_in(b, 0)) return -1;
    counting.how = m->how;
    size_t i = 0;
    while (i < counting.seens && counting.seen[i] != m->offset) i++;
    if (i < counting.seens) counting.how |= MA_VISIBLE_ADDS;
    else {
        if (i == counting.room) {
            uint64_t *more = realloc(counting.seen, (2 * i + 16) * sizeof *more);
            if (!more) return bad("out of memory");
            counting.seen = more, counting.room = 2 * i + 16;
        }
        counting.seen[counting.seens++] = m->offset;
    }
    counting.v = rwa_visibility_begin(dev, why, sizeof why);
    counting.buffer = m->buffer;
    counting.offset = m->offset;
    return counting.v ? 0 : -1;
}

/* ---- work ---- */
static int copy(const struct ma_copy *of);
/* MoltenVK copies what isn't a multiple of 4 bytes in one thread, a byte at a time: 80 ms of the card's time for a game's models.
 * 1 when it was done as a copy; bytes that overlap are not, for the loop repeats them */
static int bytes_copied(const struct ma_dispatch *m) {
    const struct ma_bind *b = m->s.buf;
    const struct obj *from = get(b[0].id, K_BUFFER), *to = get(b[1].id, K_BUFFER), *info = get(b[2].id, K_BUFFER);
    uint32_t v[3];
    for (int i = 0; i < 3; i++)
        if (m->groups[i] != 1 || m->size[i] != 1 || m->threads[i] > 1) return 0;
    if (m->indirect || m->region_buffer || !from || !to || !info || info->dirty || info->hidden || info->size < sizeof v ||
        b[2].offset > info->size - sizeof v || from->own || to->own)
        return 0;
    memcpy(v, info->p + b[2].offset, sizeof v);
    const uint64_t at = b[0].offset + v[0], into = b[1].offset + v[1], n = v[2];
    if (at > from->size || n > from->size - at || into > to->size || n > to->size - into) return 0;
    if (from->p < to->p + to->size && to->p < from->p + from->size && from->p + at < to->p + into + n && to->p + into < from->p + at + n)
        return 0;
    const struct ma_copy c = {.h = {MA_COPY_BB, sizeof c}, .src = b[0].id, .dst = b[1].id, .src_offset = at, .dst_offset = into, .bytes = n};
    return copy(&c) ? -1 : 1;
}
static int dispatch(const struct ma_dispatch *m) {
    struct obj *p = get(m->pipe, K_COMPUTE);
    if (!p || !p->cs || p->tiles) return bad("a dispatch without its kernel");
    name_it("dispatch of ", p->name);
    unsigned groups[3] = {m->groups[0], m->groups[1], m->groups[2]};
    int from = 0;
    if (settle_in_place()) return -1;
    if (m->indirect) {
        struct obj *o = get(m->indirect, K_BUFFER);
        if (!o || o->size < 12 || m->indirect_offset > o->size - 12) return bad("indirect arguments past their buffer");
        if (copies && o->dirty && !(m->indirect_offset & 3) && !m->region_buffer) { /* the card wrote it: no wait for it here */
            rwa_stage_in_region(p->cs, m->region);
            if (buf_in_range(o, m->indirect_offset, m->indirect_offset + 12)) return -1;
            from = rwa_dispatch_from(p->cs, o->buf, m->indirect_offset);
        }
        if (!from && buf_out_part(o, m->indirect_offset, 12)) return -1;
        memcpy(groups, o->p + m->indirect_offset, 12);
        if (from) groups[0] = groups[1] = groups[2] = 1;
    }
    if (!groups[0] || !groups[1] || !groups[2]) return 0;
    if (p->copies_bytes) {
        const int done = bytes_copied(m);
        if (done) return done < 0 ? -1 : 0;
    }
    struct bound b;
    struct rwa_bindings r;
    commands++; /* one MA_EXECUTE has many */
    if (bind(&m->s, p, 0, 0, &b, &r, 0)) {
        rwa_dispatch_from(p->cs, NULL, 0);
        return -1;
    }
    for (unsigned i = 0; i < 8; i++)
        if (m->tgmem[i]) rwa_threadgroup_memory_at(p->cs, i, m->tgmem[i]);
    rwa_imageblock_size(p->cs, m->imageblock & 0xffff, m->imageblock >> 16);
    rwa_grid_threads(p->cs, m->threads[0] ? m->threads : NULL);
    uint32_t region[6];
    memcpy(region, m->region, sizeof region);
    if (m->region_buffer) { /* a MTLStageInRegionIndirectArguments: the origin, then the size */
        struct obj *o = get(m->region_buffer, K_BUFFER);
        uint32_t v[6];
        if (o && buf_out(o)) return -1;
        if (!o || o->size < sizeof v || m->region_offset > o->size - sizeof v) return bad("a stage-in region past its buffer");
        memcpy(v, o->p + m->region_offset, sizeof v);
        region[0] = v[0], region[1] = v[1], region[2] = v[3], region[3] = v[4], region[4] = v[2], region[5] = v[5];
    }
    rwa_stage_in_region(p->cs, region);
    pending = 1; /* with draw waits off, the dispatch no longer waits either: settle() before reading its buffers */
    return rwa_dispatch_buffers(p->cs, &r, b.tab, MA_BUFS + 1, groups, m->size, why, sizeof why);
}
/* a tile function over the current pass, whose color attachments it reads and writes */
static int dispatch_tiles(const struct ma_tile *m) {
    struct obj *p = get(m->pipe, K_COMPUTE);
    if (!p || !p->cs || !p->tiles) return bad("a tile dispatch without its function");
    snprintf(named, sizeof named, "tile dispatch of %s", p->name);
    if (settle_in_place()) return -1;
    struct bound b;
    struct rwa_bindings r;
    if (bind(&m->s, p, 0, 0, &b, &r, 0)) return -1;
    struct rwa_tile_target at[8] = {{0}};
    for (unsigned i = 0; i < pass.colors; i++) {
        struct obj *t = get(pass.color[i].tex, K_TEXTURE);
        if (lost(pass.color[i].tex)) return bad(NO_TEXTURE);
        if (t) at[i] = (struct rwa_tile_target){t->tex, pass.color[i].level, pass.color[i].slice};
    }
    r.targets = at;
    for (unsigned i = 0; i < 8; i++)
        if (m->tgmem[i]) rwa_threadgroup_memory_at(p->cs, i, m->tgmem[i]);
    pending = 1;
    return rwa_dispatch_tiles(p->cs, &r, b.tab, MA_BUFS + 1, m->tile, m->threads, why, sizeof why);
}
/* Depth and stencil in two textures: Mesa draws into one that has both, so a pass draws into a texture of its own, which gets
 * what the two hold and gives it back at the pass's end */
static struct { struct obj both; int on; uint32_t layers, from[2], level[2], slice[2]; } joint = {.both = {.kind = K_TEXTURE}};
static int apart(const struct ma_pass *p) {
    const struct obj *d = get(p->depth, K_TEXTURE), *s = get(p->stencil_tex, K_TEXTURE);
    return d && s && d->root != s->root;
}
static struct obj *depth_of(const struct ma_pass *p) {
    return !apart(p) ? get(p->depth, K_TEXTURE) : p == &pass && joint.on ? &joint.both : NULL;
}
static int join(void) {
    struct obj *part[2] = {get(pass.depth, K_TEXTURE), get(pass.stencil_tex, K_TEXTURE)};
    const uint32_t w = part[0]->shape.width >> pass.depth_level, h = part[0]->shape.height >> pass.depth_level;
    struct rwa_texture_shape *was = &joint.both.shape, is = part[0]->shape;
    const uint32_t layers = pass.layers > 1 ? pass.layers : 1, many = is.sample_count > 1;
    is = (struct rwa_texture_shape){260, layers > 1 ? many ? 8 : 3 : many ? 4 : 2, w ? w : 1, h ? h : 1, 1, layers, 1, is.sample_count, 5};
    if (!joint.both.tex || memcmp(was, &is, sizeof is)) {
        if (joint.both.tex) rwa_texture_destroy(joint.both.tex);
        joint.both.tex = rwa_texture_create(dev, &is, why, sizeof why);
        if (!joint.both.tex) return -1;
        *was = is;
    }
    joint.on = 1;
    joint.layers = layers;
    joint.from[0] = pass.depth, joint.level[0] = pass.depth_level, joint.slice[0] = pass.depth_slice + part[0]->slice;
    joint.from[1] = pass.stencil_tex, joint.level[1] = pass.stencil_level, joint.slice[1] = pass.stencil_slice + part[1]->slice;
    pass.depth_level = pass.depth_slice = 0;
    for (int i = 0; i < 2; i++)
        for (uint32_t l = 0; l < layers && !(i ? pass.clear_stencil : pass.clear_depth); l++)
            if (rwa_texture_copy_aspect(part[i]->tex, joint.level[i], joint.slice[i] + l, joint.both.tex, 0, l, i, why, sizeof why)) return -1;
    return 0;
}
/* the pass has ended */
static int part(void) {
    if (!joint.on) return 0;
    joint.on = 0;
    for (int i = 0; i < 2; i++) {
        struct obj *t = get(joint.from[i], K_TEXTURE);
        for (uint32_t l = 0; l < joint.layers && t && t->tex; l++)
            if (rwa_texture_copy_aspect(joint.both.tex, 0, l, t->tex, joint.level[i], joint.slice[i] + l, i, why, sizeof why)) return -1;
    }
    pending = 1;
    return 0;
}
static struct ma_pass pass_of(const struct ma_cmd *c) {
    struct ma_pass p = {{0}};
    memcpy(&p, c, MIN2(c->len, sizeof p));
    return p;
}
/* whether the pass is as large as this target: it is as large as its smallest one */
static int covers(const struct obj *t) {
    for (unsigned i = 0; i <= pass.colors; i++) {
        const uint32_t id = i < pass.colors ? pass.color[i].tex : pass.depth;
        const unsigned level = i < pass.colors ? pass.color[i].level : pass.depth_level;
        const struct obj *o = i < pass.colors ? get(id, K_TEXTURE) : depth_of(&pass);
        if (id && (!o || o->shape.width >> level < t->shape.width || o->shape.height >> level < t->shape.height)) return 0;
    }
    return 1;
}
/* The pass's explicit imageblock, as AIR_CELLS_BUFFER has it, made when a draw or tile function first uses it. Each pass has
 * a new one: the card may still be drawing the last. */
static struct rwa_buffer *pass_cells;
static struct rwa_buffer *cells(void) {
    if (pass_cells) return pass_cells;
    uint32_t w = 0, h = 0;
    for (unsigned i = 0; i <= pass.colors; i++) {
        const struct obj *t = i < pass.colors ? get(pass.color[i].tex, K_TEXTURE) : depth_of(&pass);
        const unsigned level = i < pass.colors ? pass.color[i].level : pass.depth_level;
        if (!t) continue;
        const uint32_t tw = t->shape.width >> level, th = t->shape.height >> level;
        w = !w || tw < w ? tw : w;
        h = !h || th < h ? th : h;
    }
    if (!w) w = pass.width;
    if (!h) h = pass.height;
    if (!w) w = 1;
    if (!h) h = 1;
    const uint32_t head[4] = {w, h, (cell_bytes + 15) & ~15u, 0};
    const size_t size = sizeof head + (size_t)w * h * head[2];
    struct rwa_buffer *b = rwa_buffer_create(dev, size, why, sizeof why);
    void *p = b ? rwa_buffer_map(b) : NULL;
    if (!p) {
        if (b) rwa_buffer_destroy(b);
        else return NULL;
        bad("an imageblock that cannot be mapped");
        return NULL;
    }
    memcpy(p, head, sizeof head);
    if (rwa_buffer_fill(b, sizeof head, size - sizeof head, 0, why, sizeof why)) {
        rwa_buffer_destroy(b);
        return NULL;
    }
    return pass_cells = b;
}
static int begin_pass(const struct ma_pass *m) {
    if (part()) return -1;
    pass = pass_of(&m->h);
    further.viewports = further.scissors = 0;
    rates.across = rates.down = 0;
    if (pass_cells) rwa_buffer_destroy(pass_cells), pass_cells = NULL;
    if (pass.colors > 8) pass.colors = 8;
    snprintf(named, sizeof named, "pass");
    struct rwa_texture *color[8] = {0}, *depth = NULL;
    unsigned level[8], layer[8], mask = 0;
    float value[8][4];
    for (unsigned i = 0; i < pass.colors; i++) {
        struct obj *t = get(pass.color[i].tex, K_TEXTURE);
        level[i] = pass.color[i].level;
        if (lost(pass.color[i].tex)) return bad(NO_TEXTURE);
        if (!t) continue;
        layer[i] = pass.color[i].slice += t->slice;
        if (copies && t->texels && t->seen != cb_no && (pass.color[i].clear || (pass.fresh >> i & 1 && t->last && !codes_plain(t->blocks))) && covers(t))
            t->seen = cb_no, t->known = 0; /* all of it is new: what the app has there isn't needed. Without a clear, what isn't drawn keeps an older frame's texels */
        if (tex_in(t)) return -1;
        if (!pass.color[i].clear && codes_blend_halves(t->blocks) && t->shape.sample_count < 2 && t->shape.type != 7) {
            const unsigned at[2] = {level[i], layer[i]};
            if (rwa_texture_round(t->tex, codes_blending(t->blocks), at, why, sizeof why)) return -1;
            pending = 1;
        }
        tex_drawn(t);
        color[i] = t->tex;
        memcpy(value[i], pass.color[i].color, sizeof value[i]);
        if (codes_opaque(t->blocks)) value[i][3] = 1;
        if (pass.color[i].clear) mask |= 1u << i;
    }
    if (lost(pass.depth) || lost(pass.stencil_tex)) return bad(NO_TEXTURE);
    if (apart(&pass) && join()) return -1;
    struct obj *d = depth_of(&pass);
    if (d) depth = d->tex, pass.depth_slice += d->slice;
    if (!mask && !pass.clear_depth && !pass.clear_stencil) return 0;
    if (d && d->shape.pixel_format == 250) pass.depth_value = floorf(pass.depth_value * 65535 + 1 / 256.f) / 65535; /* Depth16Unorm: Apple drops the rest */
    pending = 1;
    return rwa_clear_pass_levels(color, level, layer, pass.colors, mask, (const float(*)[4])value, depth,
                                 pass.depth_level, pass.depth_slice, pass.clear_depth ? &pass.depth_value : NULL,
                                 pass.clear_stencil ? &pass.stencil : NULL, pass.layers, why, sizeof why);
}
/* a draw's description for the renderer, with everything it points at kept beside it */
struct prep {
    struct rwa_draw d;
    struct bound v, f;
    int same; /* f is as the last draw's fragment stage left it, and so is `kept` */
    unsigned marks;
    struct rwa_bindings kept;
    struct ma_stage was;
    struct rwa_texture *color[8];
    unsigned level[8], layer[8];
    float vp[4];
};
/* 0 to draw, 1 for nothing to draw, -1 refused; dry: when scanning ahead, so nothing is uploaded or waited for */
static int prepare(const struct ma_draw *m, const struct ma_pass *ps, struct obj *p, int dry, struct prep *w) {
    struct rwa_draw *dp = &w->d;
    memset(w->color, 0, sizeof *w - offsetof(struct prep, color)); /* bind() clears v and f */
    *dp = (struct rwa_draw){.primitive = m->prim, .vertex_start = m->start, .vertex_count = m->count,
                            .base_vertex = m->base_vertex, .instance_count = m->instances, .base_instance = m->base_instance};
    struct obj *ib = get(m->index, K_BUFFER), *ind = get(m->indirect, K_BUFFER);
    /* before bind(): the draw may write to the buffer that its indices are in */
    if (m->index_type != ~0u) {
        if (!ib || !ib->buf) return bad("an indexed draw without its indices");
        reading = "indices";
        dp->index_unread = copies && ib->dirty; /* not worth the wait: only their range is of use */
        if (!dry && ((!dp->index_unread && buf_out(ib)) || (fetched.on ? buf_in_range(ib, m->index_offset, m->index_offset + (uint64_t)m->count * (m->index_type ? 4 : 2))
                                                                           : m->index_offset <= ib->size && buf_in(ib, m->index_offset)))) return -1; /* the CPU reads them too */
        dp->index_buffer = ib->buf;
        dp->index_type = m->index_type;
        dp->index_buffer_offset = m->index_offset;
    }
    if (!dry) commands++;
    if (bind(&m->v, p, 0, p->ri.vertex_stream_mask, &w->v, &dp->vertex, dry)) return -1;
    if (!w->same) {
        w->marks = marks;
        if (bind(&m->f, p, 1, 0, &w->f, &w->kept, dry)) return -1;
        w->marks = marks - w->marks;
    }
    dp->fragment = w->kept;
    dp->fragment_same = w->same;
    unsigned colors = ps->colors > 8 ? 8 : ps->colors;
    for (unsigned i = 0; i < colors; i++) {
        struct obj *t = get(ps->color[i].tex, K_TEXTURE);
        if (lost(ps->color[i].tex)) return bad(NO_TEXTURE);
        if (t) w->color[i] = t->tex;
        w->level[i] = ps->color[i].level;
        w->layer[i] = ps->color[i].slice;
    }
    if (lost(ps->depth)) return bad(NO_TEXTURE);
    if (dry && apart(ps)) return 1;
    struct obj *z = depth_of(ps), *ds = get(m->depth_state, K_DEPTH);
    if (m->indirect) {
        uint32_t a[5];
        size_t n = ib ? 20 : 16;
        if (dry) return 1;
        if (!ind || ind->size < n || m->indirect_offset > ind->size - n) return bad("indirect arguments past their buffer");
        int from = 0;
        if (copies && ind->dirty && !rates.across) { /* the card wrote it: no wait for it here */
            reading = "indirect arguments";
            if (buf_in_range(ind, m->indirect_offset, m->indirect_offset + n)) return -1;
            from = rwa_draw_from(p->rp, ind->buf, m->indirect_offset);
        }
        if (from) memcpy(a, (const uint32_t[5]){1, 1}, sizeof a);
        else if (settle_in_place() || buf_out_part(ind, m->indirect_offset, n)) return -1;
        else memcpy(a, ind->p + m->indirect_offset, n);
        dp->vertex_count = a[0];
        dp->instance_count = a[1];
        if (ib) {
            dp->index_buffer_offset += (size_t)a[2] * (m->index_type ? 4 : 2);
            dp->base_vertex = (int)a[3];
            dp->base_instance = a[4];
        } else {
            dp->vertex_start = a[2];
            dp->base_instance = a[3];
        }
    }
    if (!dp->vertex_count || !dp->instance_count) return 1;
    dp->color = w->color;
    dp->color_count = colors;
    dp->color_level = w->level;
    dp->color_layer = w->layer;
    dp->depth = z ? z->tex : NULL;
    dp->depth_level = ps->depth_level;
    dp->depth_layer = ps->depth_slice;
    dp->width = ps->width;
    dp->height = ps->height;
    dp->layers = ps->layers;
    dp->more_viewport_count = further.viewports, dp->more_viewports = further.viewport;
    dp->more_scissor_count = further.scissors, dp->more_scissors = further.scissor;
    dp->depth_stencil = ds ? ds->ds : NULL;
    dp->stencil_reference[0] = m->stencil_ref[0];
    dp->stencil_reference[1] = m->stencil_ref[1];
    if (m->h.len >= sizeof *m) {
        memcpy(dp->blend_color, m->blend, sizeof m->blend);
        dp->line_width = m->line_width;
        dp->alpha_reference = m->alpha_reference;
        dp->restart = m->restart;
        dp->restart_index = m->restart_index;
        dp->provoking_last = m->provoking_last;
        dp->opengl = m->opengl;
    }
    dp->vertex_streams = w->v.vs;
    dp->vertex_stream_count = p->ri.vertex_streams;
    dp->vertex_buffer_table = w->v.tab;
    dp->fragment_buffer_table = w->f.tab;
    dp->vertex_buffer_table_count = dp->fragment_buffer_table_count = MA_BUFS + 1;
    memcpy(w->vp, m->viewport, sizeof w->vp);
    if (m->viewport[2] != 0) {
        dp->viewport = w->vp;
        dp->depth_range = &m->viewport[4];
    }
    if (m->has_scissor) {
        if (!m->scissor[2] || !m->scissor[3]) return 1;
        dp->scissor = m->scissor;
    }
    dp->cull_mode = m->cull;
    dp->winding = m->winding;
    dp->fill_mode = m->fill;
    dp->depth_clamp = m->depth_clamp;
    dp->depth_bias = m->bias;
    dp->depth_slope_scale = m->slope;
    dp->depth_bias_clamp = m->bias_clamp;
    return 0;
}
static int set_rates(const struct ma_rates *m, const uint8_t *end) {
    const struct ma_run *r = (const void *)(m + 1);
    if (!m->across || !m->down || m->across > MA_RUNS || m->down > MA_RUNS || (size_t)(end - (const uint8_t *)r) / sizeof *r < m->across + m->down)
        return bad("a malformed rasterization rate map");
    rates = *m;
    memcpy(runs[0], r, m->across * sizeof *r);
    memcpy(runs[1], r + m->across, m->down * sizeof *r);
    return 0;
}
/* a place on an axis of the screen, in the texels of a run */
static float rated(const struct ma_run *r, float x) { return (x - (float)r->screen) * (float)r->texels / (float)r->pixels + (float)r->physical; }
static void rate_view(const struct ma_run *const r[2], const float *from, float *to) {
    memcpy(to, from, 6 * sizeof *to);
    for (int k = 0; k < 2; k++) to[k] = rated(r[k], from[k]), to[2 + k] = rated(r[k], from[k] + from[2 + k]) - to[k];
}
static int rate_cut(const struct ma_run *const r[2], const uint32_t *from, uint32_t *to) {
    for (int k = 0; k < 2; k++) {
        uint32_t a = r[k]->physical, b = a + r[k]->texels;
        if (from) {
            const float lo = floorf(rated(r[k], (float)from[k])), hi = ceilf(rated(r[k], (float)from[k] + (float)from[2 + k]));
            if (hi <= (float)a || lo >= (float)b) return 1;
            if (lo > (float)a) a = (uint32_t)lo;
            if (hi < (float)b) b = (uint32_t)hi;
        }
        to[k] = a, to[2 + k] = b - a;
    }
    return 0;
}
static int render(struct obj *p, const struct rwa_draw *d) {
    if (!rates.across) return rwa_render_draw(p->rp, d, why, sizeof why);
    float whole[6] = {0, 0, (float)pass.width, (float)pass.height, 0, 1};
    const struct obj *t = depth_of(&pass);
    uint32_t level = pass.depth_level;
    for (uint32_t i = 0; i < pass.colors && !t; i++) t = get(pass.color[i].tex, K_TEXTURE), level = pass.color[i].level;
    if (t) whole[2] = (float)MAX2(t->shape.width >> level, 1), whole[3] = (float)MAX2(t->shape.height >> level, 1);
    if (d->viewport) memcpy(whole, d->viewport, 4 * sizeof *whole);
    for (uint32_t i = 0; i < rates.across * rates.down; i++) {
        const struct ma_run *const r[2] = {&runs[0][i % rates.across], &runs[1][i / rates.across]};
        struct rwa_draw one = *d;
        float view[6], views[15][6];
        uint32_t cut[4], cuts[15][4];
        rate_view(r, whole, view);
        /* a scissor that cuts all away still has to leave the other viewports theirs */
        if (rate_cut(r, d->scissor, cut)) {
            if (!d->more_viewport_count) continue;
            memcpy(cut, (uint32_t[4]){0, 0, 0, 0}, sizeof cut);
        }
        one.viewport = view, one.scissor = cut;
        for (uint32_t k = 0; k < 15; k++) {
            if (k < d->more_viewport_count) rate_view(r, d->more_viewports[k], views[k]);
            if (rate_cut(r, k < d->more_scissor_count ? d->more_scissors[k] : NULL, cuts[k])) memset(cuts[k], 0, sizeof cuts[k]);
        }
        one.more_viewports = views, one.more_scissors = cuts, one.more_scissor_count = 15;
        if (rwa_render_draw(p->rp, &one, why, sizeof why)) return -1;
    }
    return 0;
}
static int warm_wait(const struct ma_draw *m);
static int draw(const struct ma_draw *m) {
    struct obj *p = get(m->pipe, K_RENDER);
    if (!p || !p->rp || p->run[1]) return bad("a draw without its pipeline");
    name_it("draw with ", p->name);
    if (warm_wait(m)) return -1;
    static struct prep w;
    fetches(m);
    /* Most draws have another mesh with the last one's material: all of that stage was taken in and looked up for this very
     * command buffer, and nothing has come since that changes it. One that writes is looked at again. */
    w.same = in_row == p && !w.marks && !(declared.n && p->reaches[1]) && !(lent.n && !p->near[1]) && !memcmp(&w.was, &m->f, sizeof w.was);
    in_row = NULL;
    int r = prepare(m, &pass, p, 0, &w);
    fetched.on = 0;
    if (r) {
        rwa_draw_from(p->rp, NULL, 0);
        return r < 0 ? -1 : 0;
    }
    struct rwa_draw d = w.d;
    struct obj *z = depth_of(&pass);
    pending = 1;
    static unsigned traced;
    static int dump = -1; /* read once: a draw is too often for it */
    if (dump < 0) dump = getenv("MALUM_APP_DUMP") != NULL;
    if (dump && traced++ < 400) {
        /* what a draw was given, for comparing a wrong picture with its state */
        printf("draw %s: %u targets", p->name, pass.colors);
        for (unsigned i = 0; i < pass.colors && i < 8; i++)
            printf(" [%u: fmt %u blend %u op %u/%u f %u,%u/%u,%u mask %x]", i, p->rs.color_format[i], p->rs.color_blend[i].blending_enabled,
                   p->rs.color_blend[i].rgb_blend_operation, p->rs.color_blend[i].alpha_blend_operation, p->rs.color_blend[i].source_rgb_blend_factor,
                   p->rs.color_blend[i].destination_rgb_blend_factor, p->rs.color_blend[i].source_alpha_blend_factor, p->rs.color_blend[i].destination_alpha_blend_factor,
                   p->rs.color_blend[i].write_mask);
        printf(" depth %s stencil fmt %u ds %u ref %u, %u x%u\n", z ? "yes" : "no", p->rs.stencil_format, m->depth_state,
               m->stencil_ref[0], d.vertex_count, d.instance_count);
    }
    /* the draw and what its stages read from buffers, for replaying it on another machine */
    if (dump && traced < 400 && strstr(p->name, "path_")) {
        char path[300];
        snprintf(path, sizeof path, "%s/%u-%u-draw.bin", getenv("MALUM_APP_DUMP"), ctl->pid, traced);
        FILE *f = fopen(path, "wb");
        if (f && !settle()) {
            fwrite(m, 1, sizeof *m, f);
            for (int st = 0; st < 2; st++)
                for (uint32_t i = 0; i < MA_BUFS; i++) {
                    const struct ma_bind *b = st ? &m->f.buf[i] : &m->v.buf[i];
                    struct obj *o = get(b->id, K_BUFFER);
                    if (!o || !o->p) continue;
                    uint64_t head[3] = {(uint64_t)st << 32 | i, b->offset, o->size};
                    fwrite(head, 1, sizeof head, f);
                    fwrite(o->p, 1, o->size, f);
                }
        }
        if (f) fclose(f);
    }
    rwa_same_pass(dev);
    if (render(p, &d)) return -1;
    if (!w.same) w.was = m->f;
    in_row = p;
    /* RenderBox's path coverage, saved after each step that makes or reads it */
    if (dump && traced < 400 && (strstr(p->name, "path_") || strstr(p->name, "accumulator")))
        for (unsigned i = 0; i < pass.colors && i < 2; i++) {
            struct obj *t = get(pass.color[i].tex, K_TEXTURE);
            unsigned size[3] = {t ? t->shape.width : 0, t ? t->shape.height : 0, 1}, zero[3] = {0, 0, 0};
            size_t row = (size_t)size[0] * 8, n = row * size[1];
            uint8_t *px = n && n <= (16u << 20) ? malloc(n) : NULL;
            char path[300];
            pending = 1;
            if (px && !settle() && !rwa_texture_read(t->tex, pass.color[i].level, pass.color[i].slice + t->slice, zero, size, px,
                                                     (unsigned)row, why, sizeof why)) {
                snprintf(path, sizeof path, "%s/%u-%u-%u-fmt%u-%ux%u.bin", getenv("MALUM_APP_DUMP"), ctl->pid, traced, i,
                         t->shape.pixel_format, size[0], size[1]);
                FILE *f = fopen(path, "wb");
                if (f) fwrite(px, 1, n, f), fclose(f);
            }
            free(px);
        }
    return 0;
}
/* ---- tessellation ----
 * The processor makes the triangles of each patch with Mesa's tessellator, and the vertex function reads their points and its
 * patch from a buffer (AIR_PATCHES_BUFFER). Patches that all have the same factors share the points: they are instances. */
struct factors { float outer[4], inner[2]; };
/* Metal's rounding and limits; 0 for a patch that is not drawn */
static int read_factors(const struct ma_patches *m, float scale, const uint8_t *p, unsigned edges, struct factors *f) {
    const unsigned inside = edges == 4 ? 2 : 1;
    memset(f, 0, sizeof *f);
    for (unsigned i = 0; i < edges + inside; i++) {
        uint16_t half;
        memcpy(&half, p + 2 * i, 2);
        float v = _mesa_half_to_float(half);
        v *= scale;
        if (i < edges && !(v > 0)) return 0;
        if (!(v > 1)) v = 1;
        if (v > (float)m->most) v = (float)m->most;
        if (!m->partition) v = (float)util_next_power_of_two((unsigned)ceilf(v));
        *(i < edges ? &f->outer[i] : &f->inner[i - edges]) = v;
    }
    return 1;
}
struct grow { uint8_t *p; size_t n, room; };
static void *more(struct grow *g, size_t n) {
    if (g->n + n > g->room) {
        size_t room = (g->n + n) * 2;
        uint8_t *p = realloc(g->p, room);
        if (!p) return NULL;
        g->p = p, g->room = room;
    }
    g->n += n;
    return g->p + g->n - n;
}
/* the bytes of a buffer from offset on, for the processor to read; NULL and *n = 0 past its end */
static const uint8_t *readable(uint32_t id, uint64_t offset, uint64_t *n) {
    struct obj *o = get(id, K_BUFFER);
    *n = 0;
    if (!o || offset > o->size || buf_out(o)) return NULL;
    *n = o->size - offset;
    return o->p + offset;
}
static struct grow records, lists, points, indices; /* of the triangles not drawn yet */
/* draws what was collected; instances: of the same triangles */
static int draw_patches(const struct ma_draw *m, struct obj *p, uint32_t per_patch, uint32_t base, uint32_t instances) {
    const size_t head = 16 + records.n, at = head + lists.n, index = at + points.n, size = index + indices.n;
    if (!indices.n) return 0;
    struct rwa_buffer *b = rwa_buffer_create(dev, size, why, sizeof why);
    uint8_t *to = b ? rwa_buffer_map(b) : NULL;
    if (!to) {
        if (b) rwa_buffer_destroy(b), bad("a buffer for patches that cannot be mapped");
        return -1;
    }
    for (size_t i = 8; i < records.n && lists.n; i += 16) *(uint32_t *)(records.p + i) += (uint32_t)head;
    memcpy(to, (const uint32_t[4]){(uint32_t)at, per_patch, base, 0}, 16);
    memcpy(to + 16, records.p, records.n);
    if (lists.n) memcpy(to + head, lists.p, lists.n);
    memcpy(to + at, points.p, points.n);
    memcpy(to + index, indices.p, indices.n);
    static struct prep w;
    patches = b;
    int r = prepare(m, &pass, p, 0, &w);
    patches = NULL;
    if (!r) {
        w.d.index_buffer = b;
        w.d.index_type = 1;
        w.d.index_buffer_offset = index;
        w.d.vertex_count = (unsigned)(indices.n / 4);
        w.d.instance_count = instances;
        pending = 1;
        r = render(p, &w.d) ? -1 : 0;
    }
    rwa_buffer_destroy(b); /* the card keeps it until it has drawn */
    records.n = lists.n = points.n = indices.n = 0;
    return r < 0 ? -1 : 0;
}
#define PATCH_BYTES (8u << 20) /* of points and indices in one draw */
static int tessellate(const struct ma_patches *m) {
    struct obj *p = get(m->d.pipe, K_RENDER);
    if (!p || !p->rp) return bad("a draw without its pipeline");
    snprintf(named, sizeof named, "draw of patches with %s", p->name);
    const unsigned domain = rwa_render_patch_domain(p->rp), edges = domain == 2 ? 4 : 3;
    if (!domain) return bad("a vertex function that is not for patches");
    if (m->partition > 3 || !m->most || m->most > 64) return bad("tessellation settings that Metal does not have");
    struct ma_draw d = m->d;
    uint32_t start = m->start, count = m->count, instances = d.instances, base = d.base_instance;
    uint64_t nf, np, nc, ni;
    if (settle_in_place()) return -1;
    if (d.indirect) {
        const uint8_t *a = readable(d.indirect, d.indirect_offset, &ni);
        uint32_t v[4];
        if (ni < sizeof v) return bad("indirect arguments past their buffer");
        memcpy(v, a, sizeof v);
        count = v[0], instances = v[1], start = v[2], base = v[3];
    }
    const uint8_t *fp = readable(m->factors, m->factor_offset, &nf), *pp = readable(m->patch_index, m->patch_offset, &np);
    const uint8_t *cp = readable(d.index, d.index_offset, &nc);
    if (!fp) return bad("patches without their factors");
    if (d.index && !cp) return bad("control point indices past their buffer");
    const int by_patch = m->step & 1, by_instance = m->step >> 1 & 1;
    const size_t bytes = edges == 4 ? 12 : 8, wide = d.index_type == 1 ? 4 : 2;
    const uint32_t per_patch = m->points;
    const float scale = _mesa_half_to_float(_mesa_float_to_half(m->scale));
    d.prim = 3, d.count = d.instances = 1, d.base_instance = 0, d.index_type = ~0u, d.index = d.indirect = 0;
    static const enum pipe_tess_spacing spacing[4] = {PIPE_TESS_SPACING_EQUAL, PIPE_TESS_SPACING_EQUAL, PIPE_TESS_SPACING_FRACTIONAL_ODD,
                                                      PIPE_TESS_SPACING_FRACTIONAL_EVEN};
    struct pipe_tessellator *t = p_tess_init(edges == 4 ? MESA_PRIM_QUADS : MESA_PRIM_TRIANGLES, spacing[m->partition], m->winding, false);
    if (!t) return bad("no memory for a tessellator");
    records.n = lists.n = points.n = indices.n = 0;
    int same = 1, rc = 0;
    struct factors last, f;
    uint32_t drawn = 0; /* patches in the records */
    struct pipe_tessellator_data made;
    memset(&last, 0, sizeof last);
    for (uint32_t i = 0; i < instances && !rc; i++)
        for (uint32_t k = 0; k < count && !rc; k++) {
            const uint64_t position = (uint64_t)start + k, instance = (uint64_t)base + i;
            const uint64_t at = (by_patch ? position * bytes : 0) + (by_instance ? instance * m->instance_stride : 0);
            if (at + bytes > nf || !read_factors(m, scale, fp + at, edges, &f)) continue;
            uint32_t patch = (uint32_t)position;
            if (m->patch_index) {
                if (position * 4 + 4 > np) continue;
                memcpy(&patch, pp + position * 4, 4);
            }
            if (points.n + indices.n + lists.n > PATCH_BYTES) {
                rc = draw_patches(&d, p, per_patch, base, same ? drawn : 1);
                drawn = 0, same = 1;
                if (rc) break;
            }
            const int again = drawn && !memcmp(&f, &last, sizeof f);
            if (!again) {
                struct pipe_tessellation_factors tf;
                memcpy(tf.outer_tf, f.outer, sizeof tf.outer_tf);
                memcpy(tf.inner_tf, f.inner, sizeof tf.inner_tf);
                p_tessellate(t, &tf, &made);
                last = f;
            }
            /* one patch unlike the first: the instances so far get points of their own */
            if (drawn && same && !again) {
                rc = draw_patches(&d, p, per_patch, base, drawn);
                drawn = 0;
                same = 0;
                if (rc) break;
            }
            uint32_t *r = more(&records, 16);
            uint32_t *l = cp ? more(&lists, 4 * (size_t)per_patch) : NULL;
            if (!r || (cp && per_patch && !l)) {
                rc = bad("no memory for patches");
                break;
            }
            r[0] = patch, r[1] = (uint32_t)instance, r[2] = l ? (uint32_t)(lists.n - 4 * (size_t)per_patch) : 0, r[3] = (uint32_t)position;
            for (uint32_t c = 0; l && c < per_patch; c++) {
                const uint64_t o = ((uint64_t)patch * per_patch + c) * wide;
                l[c] = 0;
                if (o + wide <= nc) memcpy(&l[c], cp + o, wide);
            }
            if (!same || !drawn) {
                const uint32_t first = (uint32_t)(points.n / 12);
                float *v = more(&points, 12 * (size_t)made.num_domain_points);
                uint32_t *x = more(&indices, 4 * (size_t)made.num_indices);
                if (!v || !x) {
                    rc = bad("no memory for patches");
                    break;
                }
                for (uint32_t c = 0; c < made.num_domain_points; c++) {
                    v[3 * c] = made.domain_points_u[c], v[3 * c + 1] = made.domain_points_v[c];
                    memcpy(&v[3 * c + 2], &drawn, 4);
                }
                for (uint32_t c = 0; c < made.num_indices; c++) x[c] = first + made.indices[c];
            }
            drawn++;
        }
    if (!rc) rc = draw_patches(&d, p, per_patch, base, same ? drawn : 1);
    p_tess_destroy(t);
    return rc;
}
/* ---- meshes ----
 * An object function and a mesh function run as kernels that leave their output in a buffer (AIR_MESH_BUFFER), laid out here; the
 * processor reads what an object function launches in between. Then a vertex function made from the mesh function draws it. */
#define MESH_BYTES (16u << 20) /* of output in one buffer */
#define ALIGN16(n) (((n) + 15) & ~(size_t)15)
struct row { /* threadgroups of one grid, dispatched together */
    size_t at, records;
    uint32_t first, count, grid[3], threads[3];
    const uint8_t *payload;
    size_t payload_bytes;
};
static struct row rows[1024];
static unsigned n_rows;
static size_t row_bytes;
static uint64_t grid_of(const uint32_t n[3]) { return n[0] && n[1] && n[2] ? (uint64_t)n[0] * n[1] > 1u << 22 ? ~0ull : (uint64_t)n[0] * n[1] * n[2] : 0; }
/* rows that take no more than one buffer; returns the row's bytes */
static size_t row_size(const struct rwa_mesh_info *f, struct row *r, uint64_t left) {
    r->records = 4 * 12 + ALIGN16(f->object ? 0 : r->payload_bytes > f->payload_bytes ? r->payload_bytes : f->payload_bytes);
    const uint64_t most = r->records < MESH_BYTES ? (MESH_BYTES - r->records) / f->record_bytes : 1;
    r->count = (uint32_t)(left < most ? left : most ? most : 1);
    return r->records + (size_t)r->count * f->record_bytes;
}
static void lay_out(uint8_t *to, const struct rwa_mesh_info *f, const struct row *r) {
    const uint32_t head[12] = {(uint32_t)r->records, 48, r->first, 0, r->grid[0], r->grid[1], r->grid[2], 0,
                               r->threads[0], r->threads[1], r->threads[2], 0};
    to += r->at;
    memcpy(to, head, sizeof head);
    memset(to + sizeof head, 0, r->records - sizeof head);
    if (r->payload) memcpy(to + sizeof head, r->payload, r->payload_bytes);
    for (uint32_t i = 0; i < r->count; i++) memset(to + r->records + (size_t)i * f->record_bytes, 0, f->clear_bytes);
}
static struct rwa_buffer *mesh_buffer(size_t bytes, uint8_t **to) {
    struct rwa_buffer *b = rwa_buffer_create(dev, bytes, why, sizeof why);
    *to = b ? rwa_buffer_map(b) : NULL;
    if (b && !*to) {
        rwa_buffer_destroy(b);
        bad("a buffer for meshes that cannot be mapped");
    }
    return *to ? b : NULL;
}
static int run_rows(struct obj *f, const struct ma_stage *s, struct rwa_buffer *b, const struct row *r, unsigned n, const uint32_t size[3]) {
    struct bound a;
    struct rwa_bindings in;
    patches = b;
    commands++;
    int rc = bind(s, f, 0, 0, &a, &in, 0);
    patches = NULL;
    for (unsigned i = 0; i < n && !rc; i++) {
        a.tab[MA_BUFS].offset = r[i].at;
        pending = 1;
        rc = rwa_dispatch_buffers(f->cs, &in, a.tab, MA_BUFS + 1, (const unsigned[3]){r[i].count, 1, 1}, size, why, sizeof why);
    }
    return rc;
}
/* runs the mesh function for the rows so far and draws what it made */
static int draw_rows(const struct ma_meshes *m, struct obj *p, const struct rwa_mesh_info *f) {
    uint8_t *to;
    if (!n_rows) return 0;
    struct rwa_buffer *b = mesh_buffer(row_bytes, &to);
    if (!b) return -1;
    for (unsigned i = 0; i < n_rows; i++) lay_out(to, f, &rows[i]);
    int rc = run_rows(p->run[1], &m->d.v, b, rows, n_rows, m->mesh_size);
    if (!rc && p->rp) {
        static struct prep w;
        struct ma_draw d = m->d;
        d.prim = f->corners == 1 ? 0 : f->corners == 2 ? 1 : 3;
        d.start = d.base_vertex = d.base_instance = d.index = d.indirect = 0;
        d.count = f->corners, d.instances = 1, d.index_type = ~0u;
        patches = b;
        rc = prepare(&d, &pass, p, 0, &w);
        patches = NULL;
        for (unsigned i = 0; i < n_rows && !rc; i++) {
            w.v.tab[MA_BUFS].offset = rows[i].at;
            w.d.vertex_count = rows[i].count * f->primitives * f->corners;
            pending = 1;
            rc = render(p, &w.d);
        }
    }
    rwa_buffer_destroy(b); /* the card keeps it until it has drawn */
    n_rows = 0, row_bytes = 0;
    return rc < 0 ? -1 : 0;
}
static int mesh_grid(const struct ma_meshes *m, struct obj *p, const struct rwa_mesh_info *f, const uint32_t groups[3], const uint32_t threads[3],
                     const uint8_t *payload, size_t payload_bytes) {
    const uint64_t n = grid_of(groups);
    if (n > 1u << 22) return bad("a grid of meshes that is too large");
    for (uint64_t at = 0; at < n;) {
        struct row r = {.first = (uint32_t)at, .payload = payload, .payload_bytes = payload_bytes};
        memcpy(r.grid, groups, sizeof r.grid);
        memcpy(r.threads, threads, sizeof r.threads);
        const size_t bytes = row_size(f, &r, n - at);
        if ((n_rows == sizeof rows / sizeof *rows || (n_rows && row_bytes + bytes > MESH_BYTES)) && draw_rows(m, p, f)) return -1;
        r.at = row_bytes;
        rows[n_rows++] = r;
        row_bytes += (bytes + 255) & ~(size_t)255;
        at += r.count;
    }
    return 0;
}
static int meshes(const struct ma_meshes *m) {
    struct obj *p = get(m->d.pipe, K_RENDER);
    if (!p || !p->run[1] || (p->raster && !p->rp)) return bad("a draw of meshes without its pipeline");
    struct obj *object = p->run[0];
    snprintf(named, sizeof named, "draw of meshes with %s", p->run[1]->name);
    uint32_t grid[3], threads[3];
    const uint32_t *size = object ? m->object_size : m->mesh_size;
    if (!grid_of(m->mesh_size) || !grid_of(size)) return bad("a threadgroup without threads");
    memcpy(grid, m->grid, sizeof grid);
    if (settle_in_place()) return -1;
    if (m->d.indirect) {
        uint64_t n;
        const uint8_t *a = readable(m->d.indirect, m->d.indirect_offset, &n);
        if (n < sizeof grid) return bad("indirect arguments past their buffer");
        memcpy(grid, a, sizeof grid);
    }
    for (int i = 0; i < 3; i++) {
        threads[i] = m->threads ? grid[i] : grid[i] * size[i];
        if (m->threads) grid[i] = (uint32_t)(((uint64_t)grid[i] + size[i] - 1) / size[i]);
    }
    struct rwa_mesh_info f, o;
    rwa_compute_mesh(p->run[1]->cs, &f);
    n_rows = 0, row_bytes = 0;
    if (!object) return mesh_grid(m, p, &f, grid, threads, NULL, 0) ? -1 : draw_rows(m, p, &f);

    rwa_compute_mesh(object->cs, &o);
    for (unsigned i = 0; i < 8; i++)
        if (m->tgmem[i]) rwa_threadgroup_memory_at(object->cs, i, m->tgmem[i]);
    const uint64_t n = grid_of(grid);
    if (n > 1u << 22) return bad("a grid of objects that is too large");
    int rc = 0;
    for (uint64_t at = 0; at < n && !rc;) {
        struct row r = {.first = (uint32_t)at};
        uint8_t *to;
        memcpy(r.grid, grid, sizeof grid);
        memcpy(r.threads, threads, sizeof threads);
        struct rwa_buffer *b = mesh_buffer(row_size(&o, &r, n - at), &to);
        if (!b) return -1;
        lay_out(to, &o, &r);
        rc = run_rows(object, &m->object, b, &r, 1, m->object_size) || settle() ? -1 : 0;
        for (uint32_t i = 0; i < r.count && !rc; i++) {
            const uint8_t *record = to + r.records + (size_t)i * o.record_bytes;
            uint32_t launch[3], all[3];
            memcpy(launch, record, sizeof launch);
            for (int k = 0; k < 3; k++) all[k] = launch[k] * m->mesh_size[k];
            if (grid_of(launch)) rc = mesh_grid(m, p, &f, launch, all, record + 16, o.payload_bytes);
        }
        if (!rc) rc = draw_rows(m, p, &f); /* the payloads are in this buffer */
        rwa_buffer_destroy(b);
        at += r.count;
    }
    return rc;
}
/* ---- indirect command buffers ---- */
static uint64_t offset_of(const struct ma_pointer *p) { return (uint64_t)p->offset[1] << 32 | p->offset[0]; }
static void commanded(struct ma_bind *to, const struct ma_pointer *from, uint32_t n) {
    memset(to, 0, MA_BUFS * sizeof *to);
    for (uint32_t i = 0; i < n; i++) to[i] = (struct ma_bind){from[i].id, from[i].stride, offset_of(&from[i])};
}
static int one_command(const struct ma_execute *m, const struct ma_commands *h, const struct ma_command *c) {
    const uint32_t pipe = h->inherit & MA_INHERIT_PIPELINE ? 0 : c->pipe;
    const int own = !(h->inherit & MA_INHERIT_BUFFERS);
    if (m->compute != (c->kind <= MA_THREADS)) return bad("a command of the other kind of encoder");
    if (m->compute) {
        static struct ma_dispatch d;
        d = m->dispatch;
        if (pipe) d.pipe = pipe;
        d.indirect = 0;
        const uint32_t *grid = c->dispatch.grid, *size = c->dispatch.size;
        if (!size[0] || !size[1] || !size[2]) return 0;
        for (int i = 0; i < 3; i++) {
            d.groups[i] = c->kind == MA_THREADS ? (uint32_t)(((uint64_t)grid[i] + size[i] - 1) / size[i]) : grid[i];
            d.threads[i] = c->kind == MA_THREADS ? grid[i] : 0;
            d.size[i] = size[i];
        }
        for (int i = 0; i < 8; i++)
            if (c->tgmem[i]) d.tgmem[i] = c->tgmem[i];
        if (c->imageblock) d.imageblock = c->imageblock;
        memcpy(d.region, c->region, sizeof d.region);
        d.region_buffer = 0;
        if (own) commanded(d.s.buf, c->buf, h->buffers[0]);
        return dispatch(&d);
    }
    static struct ma_patches x;
    x = m->patches;
    struct ma_draw *d = &x.d;
    d->h.len = sizeof *d;
    if (pipe) d->pipe = pipe;
    if (c->kind >= MA_MESH_THREADGROUPS) {
        static struct ma_meshes y;
        y = (struct ma_meshes){.d = *d, .threads = c->kind == MA_MESH_THREADS, .object = m->object};
        y.d.v = m->mesh;
        y.d.indirect = 0;
        memcpy(y.grid, c->mesh.grid, sizeof y.grid);
        memcpy(y.object_size, c->mesh.object_size, sizeof y.object_size);
        memcpy(y.mesh_size, c->mesh.mesh_size, sizeof y.mesh_size);
        for (int i = 0; i < 8; i++) y.tgmem[i] = c->tgmem[i] ? c->tgmem[i] : m->tgmem[i];
        if (own) {
            commanded(y.d.v.buf, c->buf, h->buffers[0]);
            commanded(y.d.f.buf, c->buf + h->buffers[0], h->buffers[1]);
            commanded(y.object.buf, c->buf + h->buffers[0] + h->buffers[1], h->objects);
        }
        return meshes(&y);
    }
    if (own) commanded(d->v.buf, c->buf, h->buffers[0]), commanded(d->f.buf, c->buf + h->buffers[0], h->buffers[1]);
    d->instances = c->draw.instances;
    d->base_instance = c->draw.base_instance;
    d->indirect = 0;
    d->index = c->indices.id;
    d->index_offset = offset_of(&c->indices);
    d->index_type = ~0u;
    if (c->kind <= MA_INDEXED) {
        d->prim = c->draw.prim;
        d->start = c->draw.start;
        d->count = c->draw.count;
        d->base_vertex = (int32_t)c->draw.base_vertex;
        if (c->kind == MA_INDEXED) d->index_type = c->draw.wide;
        else d->index = 0, d->base_vertex = 0;
        return draw(d);
    }
    const struct obj *p = get(d->pipe, K_RENDER);
    const uint32_t tess = p ? p->tess : 0;
    d->index_type = tess >> 5 & 1;
    if (c->kind == MA_PATCH) d->index = 0;
    x.points = c->draw.prim;
    x.start = c->draw.start;
    x.count = c->draw.count;
    x.patch_index = c->patch_indices.id;
    x.patch_offset = offset_of(&c->patch_indices);
    x.factors = c->factors.id;
    x.factor_offset = offset_of(&c->factors);
    x.instance_stride = c->draw.base_vertex;
    x.step = tess & 3;
    x.partition = tess >> 2 & 3;
    x.winding = tess >> 4 & 1;
    x.most = tess >> 8;
    memcpy(&x.scale, &c->draw.wide, 4); /* whether or not the pipeline has one */
    return tessellate(&x);
}
static int execute(const struct ma_execute *m) {
    struct obj *o = get(m->commands, K_BUFFER);
    struct ma_commands h;
    uint32_t range[2] = {m->start, m->count};
    snprintf(named, sizeof named, "indirect commands");
    if (settle_in_place() || !o || o->size < sizeof h || buf_out(o)) return bad("no indirect command buffer");
    if (m->range) {
        uint64_t n;
        const uint8_t *r = readable(m->range, m->range_offset, &n);
        if (n < sizeof range) return bad("an execution range past its buffer");
        memcpy(range, r, sizeof range);
    }
    memcpy(&h, o->p, sizeof h);
    if (h.buffers[0] > MA_BUFS || h.buffers[1] > MA_BUFS || h.objects > MA_BUFS ||
        h.stride < sizeof(struct ma_command) + (h.buffers[0] + h.buffers[1] + h.objects) * sizeof(struct ma_pointer) || h.stride > 4096 ||
        (uint64_t)h.count * h.stride > o->size - sizeof h)
        return bad("a broken indirect command buffer");
    int rc = 0;
    static _Alignas(16) uint8_t one[4096];
    for (uint32_t i = 0; i < range[1] && (uint64_t)range[0] + i < h.count; i++) {
        memcpy(one, o->p + sizeof h + (size_t)(range[0] + i) * h.stride, h.stride);
        const struct ma_command *c = (const void *)one;
        if (c->kind > MA_MESH_THREADS) rc = bad("an indirect command of no kind");
        else if (c->kind && one_command(m, &h, c)) rc = -1;
    }
    return rc;
}
/* ---- compiling ahead ----
 * llvmpipe compiles a fragment variant the first time a draw uses a state, a second or more for RenderBox's shaders,
 * on the one thread that draws. So the draws of a request with a state not seen before are drawn first by helpers,
 * each with a device of its own (llvmpipe compiles one shader at a time per screen), into 1x1 stand-ins: the
 * variants are then in the shader cache on disk. */
#define WARMERS 8
#define WARM_JOBS 128
struct job {
    struct obj *p;
    const struct ma_draw *m; /* the command, in this request's copy */
    struct prep w;
    struct rwa_texture_shape cs[8], zs, ts[2][MA_ALL_TEXS]; /* targets, depth, what each stage samples */
    int has_z;
    int state; /* 1 queued, 2 being drawn, 3 done */
};
static struct job jobs[WARM_JOBS];
static unsigned n_jobs, warmers;
static pthread_mutex_t jm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jwork = PTHREAD_COND_INITIALIZER, jdone = PTHREAD_COND_INITIALIZER;
static uint64_t seen[4096];
static unsigned n_seen, warm_failed;

/* A helper draws with nothing of the renderer's but its pipeline's shaders and fixed state: buffers and
 * textures belong to another screen, and may be written or freed while it draws */
static int warm_one(struct rwa_device *wd, struct job *j, char *err, size_t n) {
    static __thread struct rwa_buffer *zeros;
    if (!zeros && !(zeros = rwa_buffer_create(wd, 1 << 20, err, n))) return 0;
    struct rwa_render *r = rwa_render_sibling(wd, j->p->rp, err, n);
    if (!r) return 0;
    struct rwa_texture *c[8] = {0}, *z = NULL, *t[2][MA_ALL_TEXS] = {{0}};
    unsigned zero[8] = {0};
    int ok = 1;
    for (unsigned i = 0; i < j->w.d.color_count && ok; i++)
        if (j->w.color[i] && !(c[i] = rwa_texture_create(wd, &j->cs[i], err, n))) ok = 0;
    if (ok && j->has_z && !(z = rwa_texture_create(wd, &j->zs, err, n))) ok = 0;
    struct bound v = j->w.v, f = j->w.f;
    struct bound *b[2] = {&v, &f};
    for (int st = 0; st < 2; st++)
        for (unsigned i = 0; i <= MA_BUFS; i++) {
            if (b[st]->buf[i]) b[st]->buf[i] = b[st]->tab[i].buffer = zeros, b[st]->tab[i].offset = 0;
            if (i < MA_BUFS && b[st]->vs[i].buffer) b[st]->vs[i].buffer = zeros, b[st]->vs[i].offset = 0;
        }
    for (int st = 0; st < 2; st++)
        for (unsigned i = 0; i < (st ? j->w.d.fragment : j->w.d.vertex).texture_count && ok; i++)
            if (b[st]->tex[i] && !(b[st]->tex[i] = t[st][i] = rwa_texture_create(wd, &j->ts[st][i], err, n))) ok = 0;
    struct rwa_draw d = j->w.d;
    d.vertex.buffers = v.buf, d.vertex.textures = v.tex, d.vertex.samplers = v.smp;
    d.fragment.buffers = f.buf, d.fragment.textures = f.tex, d.fragment.samplers = f.smp;
    d.vertex_streams = v.vs;
    d.vertex_buffer_table = v.tab;
    d.fragment_buffer_table = f.tab;
    d.index_buffer = NULL;
    d.index_type = 0;
    d.index_buffer_offset = 0;
    d.vertex_start = 0;
    d.base_vertex = 0;
    d.base_instance = 0;
    d.color = c;
    d.color_level = d.color_layer = zero;
    d.depth = z;
    d.depth_level = d.depth_layer = 0;
    d.width = d.height = 1;
    d.viewport = NULL;
    d.depth_range = NULL;
    d.scissor = NULL;
    if (d.vertex_count > 3) d.vertex_count = 3;
    d.instance_count = 1;
    if (ok) ok = !rwa_render_draw(r, &d, err, n) && !rwa_finish(wd, err, n);
    rwa_render_sibling_destroy(r);
    for (unsigned i = 0; i < 8; i++)
        if (c[i]) rwa_texture_destroy(c[i]);
    if (z) rwa_texture_destroy(z);
    for (int st = 0; st < 2; st++)
        for (unsigned i = 0; i < MA_ALL_TEXS; i++)
            if (t[st][i]) rwa_texture_destroy(t[st][i]);
    rwa_device_cache_idle(wd);
    return ok;
}
static void *warmer(void *arg) {
    struct rwa_device *wd = arg;
    char err[300];
    pthread_mutex_lock(&jm);
    warmers++;
    for (;;) {
        struct job *j = NULL;
        for (unsigned i = 0; i < n_jobs && !j; i++)
            if (jobs[i].state == 1) j = &jobs[i];
        if (!j) {
            pthread_cond_wait(&jwork, &jm);
            continue;
        }
        j->state = 2;
        pthread_mutex_unlock(&jm);
        int ok = warm_one(wd, j, err, sizeof err);
        pthread_mutex_lock(&jm);
        if (!ok && warm_failed++ < 20) printf("helper: %s: %s\n", j->p->name, err);
        j->state = 3;
        pthread_cond_broadcast(&jdone);
    }
}
static int warm_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MALUM_APP_WARM");
        on = !on_card && (!e || atoi(e) != 0); /* the card's shaders don't depend on so much state */
        if (!on) return 0;
        /* a helper rasterizes its 1x1 draws itself: no threads of its own */
        char *was = getenv("LP_NUM_THREADS") ? strdup(getenv("LP_NUM_THREADS")) : NULL;
        setenv("LP_NUM_THREADS", "0", 1);
        for (int i = 0; on && i < WARMERS; i++) {
            char err[300];
            struct rwa_device *wd = rwa_device_open(err, sizeof err);
            pthread_t t;
            if (!wd) printf("helper: %s\n", err);
            else if (!pthread_create(&t, NULL, warmer, wd)) pthread_detach(t);
            else rwa_device_close(wd);
        }
        if (was) setenv("LP_NUM_THREADS", was, 1), free(was);
        else unsetenv("LP_NUM_THREADS");
    }
    return on;
}
/* what llvmpipe's variant key is made of, as far as the commands show it */
static uint64_t signature(const struct ma_draw *m, const struct ma_pass *ps, const struct obj *p) {
    uint64_t h = 1469598103934665603ull;
#define MIX(x) (h = (h ^ (uint64_t)(x)) * 1099511628211ull)
    MIX(m->pipe), MIX(m->depth_state), MIX(m->prim), MIX(m->cull), MIX(m->winding), MIX(m->fill), MIX(m->depth_clamp), MIX(m->provoking_last);
    MIX(m->bias != 0 || m->slope != 0);
    for (unsigned i = 0; i < ps->colors && i < 8; i++) {
        struct obj *t = get(ps->color[i].tex, K_TEXTURE);
        MIX(t ? t->shape.pixel_format : 0), MIX(t ? t->shape.sample_count : 0);
    }
    struct obj *z = depth_of(ps);
    MIX(z ? z->shape.pixel_format : 0);
    for (int st = 0; st < 2; st++) {
        const struct ma_stage *sg = st ? &m->f : &m->v;
        for (unsigned i = 0; i < p->decls[st]; i++) {
            unsigned x = p->decl[st][i].index;
            struct obj *t = get(texture_id(sg, x), K_TEXTURE);
            unsigned hgt = t ? t->shape.height : 0;
            MIX(x), MIX(t ? t->shape.pixel_format : 0), MIX(t ? t->shape.type : 0), MIX(t ? t->shape.mip_levels : 0);
            MIX(hgt && !(hgt & (hgt - 1)));
        }
        for (unsigned i = 0; i < MA_SMPS; i++) MIX(sg->smp[i]);
    }
#undef MIX
    return h;
}
/* llvmpipe's variant key reads a texture's format, type and mip count, and whether its sizes are powers of two */
static unsigned stand_in_size(unsigned real, unsigned mips) {
    unsigned least = 1u << (mips ? mips - 1 : 0);
    return real && !(real & (real - 1)) ? least : 3 * least;
}
static void stand_in_shape(struct rwa_texture_shape *s, const struct obj *t) {
    *s = t->shape;
    s->width = stand_in_size(t->shape.width, t->shape.mip_levels);
    s->height = stand_in_size(t->shape.height, t->shape.mip_levels);
    s->depth = t->shape.depth > 1 ? stand_in_size(t->shape.depth, t->shape.mip_levels) : 1;
    s->array_length = t->shape.array_length ? 1 : 0;
    s->usage |= 5; /* shader read and render target */
}
/* before a request runs: the draws in it whose state is new go to the helpers */
static void warm_scan(const uint8_t *in, uint32_t len) {
    if (!warm_on()) return;
    struct ma_pass ps = pass;
    for (uint32_t at = 0; at + sizeof(struct ma_cmd) <= len;) {
        const struct ma_cmd *c = (const void *)(in + at);
        if (c->len < sizeof *c || c->len > len - at || c->type == MA_FREE) break;
        if (c->type == MA_PASS && c->len >= MA_PASS_LEAST) ps = pass_of(c);
        if (c->type == MA_DRAW && c->len >= MA_DRAW_LEAST && n_jobs < WARM_JOBS) {
            const struct ma_draw *m = (const void *)c;
            struct obj *p = get(m->pipe, K_RENDER);
            uint64_t sig = p && p->rp ? signature(m, &ps, p) : 0;
            unsigned i = 0;
            while (sig && i < n_seen && seen[i] != sig) i++;
            struct job *j = &jobs[n_jobs];
            if (sig && i == n_seen && !prepare(m, &ps, p, 1, &j->w)) {
                if (n_seen < 4096) seen[n_seen++] = sig;
                j->p = p;
                j->m = m;
                j->has_z = 0;
                for (unsigned k = 0; k < j->w.d.color_count; k++) {
                    struct obj *t = get(ps.color[k].tex, K_TEXTURE);
                    if (t) stand_in_shape(&j->cs[k], t);
                }
                struct obj *z = get(ps.depth ? ps.depth : ps.stencil, K_TEXTURE);
                if (z) stand_in_shape(&j->zs, z), j->has_z = 1;
                for (int st = 0; st < 2; st++)
                    for (unsigned k = 0; k < p->decls[st]; k++) {
                        const struct rwa_texture_decl *d = &p->decl[st][k];
                        if (d->index >= MA_ALL_TEXS) continue;
                        struct obj *t = get(texture_id(st ? &m->f : &m->v, d->index), K_TEXTURE);
                        if (t) stand_in_shape(&j->ts[st][d->index], t);
                        else j->ts[st][d->index] = nothing_shape(d);
                    }
                pthread_mutex_lock(&jm);
                if (warmers) { /* none may have started; then the draw compiles for itself */
                    j->state = 1;
                    n_jobs++;
                    pthread_cond_signal(&jwork);
                }
                pthread_mutex_unlock(&jm);
            }
        }
        at += (c->len + 7) & ~7u;
    }
}
/* a draw waits for its helper, whose variant is then the cache's */
static int warm_wait(const struct ma_draw *m) {
    pthread_mutex_lock(&jm);
    for (unsigned i = 0; i < n_jobs; i++)
        if (jobs[i].m == m)
            while (jobs[i].state != 3) pthread_cond_wait(&jdone, &jm);
    pthread_mutex_unlock(&jm);
    return 0;
}
/* after a request: no helper may still hold its objects */
static void warm_end(void) {
    pthread_mutex_lock(&jm);
    for (unsigned i = 0; i < n_jobs; i++)
        while (jobs[i].state != 3) pthread_cond_wait(&jdone, &jm);
    static unsigned told;
    if (n_jobs && told++ < 100) printf("app %d: %u draws compiled ahead\n", (int)ctl->pid, n_jobs);
    n_jobs = 0;
    pthread_mutex_unlock(&jm);
}
#include "malum_app_blocks.h"
/* ---- acceleration structures: built here, on the CPU, in order with the work around them ---- */
static unsigned rays_builds;
/* room for a structure of this size, zeroed when it is new; what an old one held stays when it still fits */
static uint8_t *rays_room(void *arg, size_t bytes) {
    struct obj *o = arg;
    if (o->own && bytes <= o->size && o->size / 4 <= bytes + 65536) return o->p;
    if (settle()) return NULL;
    const size_t size = (bytes + 65535) & ~(size_t)65535;
    uint8_t *own = NULL;
    if (size > UINT32_MAX - 65535 || posix_memalign((void **)&own, 65536, size)) return NULL;
    memset(own, 0, size);
    struct rwa_buffer *buf = copies ? rwa_buffer_copied(dev, own, size, why, sizeof why) : rwa_buffer_from_memory(dev, own, size, why, sizeof why);
    if (!buf) return free(own), NULL;
    if (o->buf) rwa_buffer_destroy(o->buf);
    free(o->own);
    o->n_held = 0;
    o->buf = buf;
    o->own = o->p = own;
    o->size = size;
    return own;
}
static int make_rays(const struct ma_rays *m) {
    struct obj *o = put(m->id, K_BUFFER);
    snprintf(named, sizeof named, "acceleration structure");
    if (!o) return bad("an acceleration structure's ID in use");
    return rays_room(o, sizeof(struct air_rays_header)) ? 0 : bad("no memory for an acceleration structure");
}
static struct obj *get_rays(uint32_t id) {
    struct obj *o = get(id, K_BUFFER);
    return o && o->own ? o : NULL;
}
/* `count` things of `bytes`, `stride` apart, where the CPU can read them; how many fit is `room`. NULL is refused */
static const uint8_t *rays_input(const struct ma_bind *b, uint64_t count, uint32_t stride, uint32_t bytes, uint64_t *room) {
    struct obj *o = get(b->id, K_BUFFER);
    if (!o || b->offset > o->size) return bad("a build without its buffers"), NULL;
    const uint64_t left = o->size - b->offset, fit = left < bytes ? 0 : stride ? (left - bytes) / stride + 1 : UINT32_MAX;
    if (fit < count) return bad("a build that reads past its buffer's end"), NULL;
    if (room) *room = fit;
    return buf_out(o) ? NULL : o->p + b->offset;
}
static int rays_primitives(struct obj *o, const struct ma_rays_build *m, const uint8_t *end) {
    const struct ma_rays_geometry *in = (const void *)(m + 1);
    if (m->count > (size_t)(end - (const uint8_t *)in) / sizeof *in) return bad("cut-off geometries");
    struct rays_geometry *g = calloc(m->count + 1, sizeof *g);
    int rc = g ? 0 : bad("out of memory");
    uint64_t primitives = 0;
    for (uint32_t i = 0; i < m->count && !rc; i++) {
        int kind, components;
        uint32_t bytes = 24;
        if (!in[i].boxes && !rays_format(in[i].format, &kind, &components, &bytes)) rc = bad("vertices in a format they can't have");
        if (rc || !in[i].count) continue;
        const uint32_t count = in[i].count, wide = in[i].index_wide ? 12 : 6;
        const uint64_t needs = in[i].boxes ? count : in[i].indices.id ? 0 : 3ull * count;
        g[i] = (struct rays_geometry){.boxes = in[i].boxes != 0, .opaque = in[i].opaque != 0, .count = count, .format = in[i].format,
                                      .stride = in[i].stride ? in[i].stride : bytes, .wide = in[i].index_wide != 0,
                                      .data_stride = in[i].data_stride ? in[i].data_stride : in[i].data_size, .data_size = in[i].data_size, .table_offset = in[i].table_offset};
        primitives += count;
        if (count > 1u << 30 || !(g[i].vertices = rays_input(&in[i].vertices, needs, g[i].stride, bytes, &g[i].vertex_count)) ||
            (in[i].indices.id && !in[i].boxes && !(g[i].indices = rays_input(&in[i].indices, count, wide, wide, NULL))) ||
            (in[i].transform.id && !in[i].boxes && !(g[i].transform = rays_input(&in[i].transform, 1, 48, 48, NULL))) ||
            (in[i].data.id && in[i].data_size && !(g[i].data = rays_input(&in[i].data, count, g[i].data_stride, in[i].data_size, NULL))))
            rc = -1;
    }
    snprintf(named, sizeof named, "build of an acceleration structure of %llu primitives", (unsigned long long)primitives);
    const char *wrong = rc ? NULL : rays_build_primitive(g, m->count, rays_room, o);
    free(g);
    return wrong ? bad(wrong) : rc;
}
/* whether the structure still has the copy of its i-th primitive one where it would go now */
struct rays_into { struct obj *o; const uint32_t *ids; };
static uint8_t *rays_into_room(void *arg, size_t bytes) { return rays_room(((struct rays_into *)arg)->o, bytes); }
static int rays_same(void *arg, uint32_t i, uint32_t at) {
    const struct rays_into *to = arg;
    const struct obj *o = to->o, *b = get_rays(to->ids[i]);
    return i < o->n_held && o->held[i].id == to->ids[i] && o->held[i].at == at && b && o->held[i].built == b->built;
}
static int rays_instances(struct obj *o, const struct ma_rays_build *m, const uint8_t *end) {
    static const uint32_t bytes[] = {64, 68, 0, 72}; /* by MTLAccelerationStructureInstanceDescriptorType; 2 is of motion */
    const uint32_t *ids = (const void *)(m + 1);
    snprintf(named, sizeof named, "build of an acceleration structure of %u instances", m->instances);
    if (m->type > 3 || !bytes[m->type]) return bad("instances that move");
    if (m->count > (size_t)(end - (const uint8_t *)ids) / 4) return bad("cut-off acceleration structures");
    if (m->instances >= 1u << 24) return bad("too many instances");
    const uint32_t stride = m->stride ? m->stride : bytes[m->type];
    const uint8_t *p = NULL;
    const struct ma_bind at = {m->buffer, 0, m->offset};
    if (m->instances && !(p = rays_input(&at, m->instances, stride, bytes[m->type], NULL))) return -1;
    struct rays_instance *in = calloc(m->instances + 1, sizeof *in);
    float (*columns)[12] = malloc((m->instances + 1) * sizeof *columns);
    /* the ones the app listed, or for descriptors that name theirs those they name, in the order they come up */
    uint32_t n = 0, most = m->type == 3 ? m->instances : m->count, *list = malloc((most + 1) * sizeof *list);
    uint32_t *place = m->type == 3 ? calloc(n_objs + 1, sizeof *place) : NULL;
    struct rays_blas *blas = NULL;
    const char *wrong = !in || !columns || !list || (m->type == 3 && !place) ? "out of memory" : NULL;
    if (!wrong && m->type != 3) memcpy(list, ids, 4 * (size_t)(n = m->count));
    for (uint32_t i = 0; i < m->instances && !wrong; i++) {
        uint32_t w[6] = {0}; /* options, mask, function table offset; then the structure and the ID, or the ID and the structure's 64 bits */
        memcpy(columns[i], p + (size_t)stride * i, 48);
        memcpy(w, p + (size_t)stride * i + 48, bytes[m->type] - 48);
        in[i] = (struct rays_instance){columns[i], w[1], w[0], m->type == 1 ? w[4] : m->type == 3 ? w[3] : 0, w[2], w[3]};
        if (m->type != 3) continue;
        in[i].blas = ~0u;
        if (w[5] || !get_rays(w[4])) continue;
        if (!place[w[4]]) list[n++] = w[4], place[w[4]] = n;
        in[i].blas = place[w[4]] - 1;
    }
    if (!wrong && !(blas = calloc(n + 1, sizeof *blas))) wrong = "out of memory";
    /* one that no instance uses is left out */
    for (uint32_t i = 0; i < m->instances && !wrong; i++)
        if (in[i].blas < n) blas[in[i].blas].fresh = 1;
    for (uint32_t i = 0; i < n && !wrong; i++) {
        const struct obj *b = get_rays(list[i]);
        if (blas[i].fresh && b == o) wrong = "an acceleration structure in itself";
        if (blas[i].fresh && b && b->built) blas[i].p = b->p, blas[i].size = b->needs;
    }
    struct rays_into to = {o, list};
    if (!wrong) wrong = rays_build_instance(in, m->instances, blas, n, rays_into_room, &to, rays_same);
    free(o->held);
    o->held = wrong ? NULL : calloc(n + 1, sizeof *o->held);
    o->n_held = o->held ? n : 0;
    for (uint32_t i = 0; i < o->n_held; i++) {
        const struct obj *b = get_rays(list[i]);
        if (blas[i].p && b) o->held[i] = (struct rays_held){list[i], blas[i].at, b->built};
    }
    free(in);
    free(columns);
    free(list);
    free(place);
    free(blas);
    return wrong ? bad(wrong) : 0;
}
/* after a structure's memory was written */
static void rays_done(struct obj *o) {
    const struct air_rays_header *h = (const void *)o->p;
    o->needs = h->size_lo;
    o->built = ++rays_builds;
    buf_changed(o);
}
static int build_rays(const struct ma_rays_build *m, const uint8_t *end) {
    struct obj *o = get_rays(m->id);
    if (!o) return bad("a build of no acceleration structure");
    if (settle_in_place()) return -1;
    const double t = now_ms();
    if (m->kind == MA_RAYS_INSTANCES ? rays_instances(o, m, end) : rays_primitives(o, m, end)) return -1;
    rays_done(o);
    if (now_ms() - t > 50) printf("%s: %.0f ms, %zu bytes\n", named, now_ms() - t, o->needs);
    return 0;
}
static int copy_rays(const struct ma_rays_copy *m) {
    struct obj *s = get_rays(m->src), *d = get_rays(m->dst);
    snprintf(named, sizeof named, "copy of an acceleration structure");
    if (!s || !d || !s->built) return bad("no such acceleration structure");
    if (s == d) return 0;
    if (settle_in_place()) return -1;
    d->n_held = 0;
    if (!rays_room(d, s->needs)) return bad("no memory for an acceleration structure");
    memcpy(d->p, s->p, s->needs);
    rays_done(d);
    return 0;
}
static int size_rays(const struct ma_rays_size *m) {
    struct obj *o = get_rays(m->id), *b = get(m->buffer, K_BUFFER);
    const size_t n = m->wide ? 8 : 4;
    snprintf(named, sizeof named, "size of an acceleration structure");
    if (!o || !b || b->size < n || m->offset > b->size - n) return bad("no such acceleration structure, or a buffer too small");
    if (settle_in_place() || buf_out(b)) return -1;
    const struct air_rays_header *h = (const void *)o->p;
    const uint64_t size = !o->built ? 0 : h->magic == AIR_RAYS_INSTANCE ? h->instances + (uint64_t)h->count * sizeof(struct air_rays_instance) : o->needs;
    memcpy(b->p + m->offset, &size, n);
    buf_changed(b);
    return 0;
}
/* The last blocks of a level reach past its edge, and Metal takes sizes that count them whole */
static void to_edge(const struct obj *t, uint32_t level, const uint32_t origin[3], uint32_t size[3]) {
    struct ma_block b;
    if (!t || !ma_compressed(t->shape.pixel_format, &b)) return;
    for (int i = 0; i < 2; i++) {
        const uint32_t full = i ? t->shape.height : t->shape.width, side = level < 32 && full >> level ? full >> level : 1;
        if (origin[i] < side && size[i] > side - origin[i]) size[i] = side - origin[i];
    }
}
/* after a copy into part of a texture of pairs, whose chroma its neighbors take from too */
static int pairs_again(struct obj *t, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3]) {
    const uint32_t w = t->shape.width >> level ? t->shape.width >> level : 1, row = 4 * w;
    if (!codes_paired(t->blocks) || !size[0] || !size[1]) return 0;
    uint8_t *texels = malloc((size_t)row * size[1]);
    int rc = !texels ? bad("out of memory") : 0;
    for (uint32_t z = 0; z < size[2] && !rc; z++) {
        const unsigned at[3] = {0, origin[1], origin[2] + z}, n[3] = {w, size[1], 1};
        rc = settle() || rwa_texture_read(t->tex, level, slice, at, n, texels, row, why, sizeof why) ? -1 : 0;
        for (uint32_t y = 0; y < size[1] && !rc; y++) codes_pairs(texels + (size_t)y * row, w);
        if (!rc) rc = rwa_texture_write(t->tex, level, slice, at, n, texels, row, why, sizeof why);
    }
    free(texels);
    return rc;
}
/* a rectangle's codes, of one plane, into a texture or out of it; images `image` bytes apart, `room` bytes there */
static int codes_io(struct obj *t, int out, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3],
                    uint8_t *mem, uint64_t row, uint64_t image, uint64_t room) {
    const uint32_t w = size[0], h = size[1], texel = codes_plain_bytes(t->blocks);
    const uint64_t line = (uint64_t)w * codes_bytes(t->blocks, 0);
    if (!w || !h || !size[2]) return 0;
    struct codes_video v;
    if (codes_video(t->blocks, &v)) return bad("a copy of a video format");
    if (h == 1) row = line;
    if (size[2] == 1) image = 0;
    if (!row || row > room || image > room || (size[2] - 1) * image + (h - 1) * row + line > room) return bad("cut-off texels");
    void *plain = malloc((size_t)w * h * texel);
    if (!plain) return bad("out of memory");
    int rc = out ? settle() : settle_in_place();
    for (uint32_t z = 0; z < size[2] && !rc; z++) {
        const struct codes c = {t->blocks, 0, 0, {mem + z * image, NULL}, {row, 0}};
        const unsigned at[3] = {origin[0], origin[1], origin[2] + z}, n[3] = {w, h, 1};
        if (!out) codes_decode(&c, w, h, plain);
        if (!out && codes_bytes(t->blocks, 1)) { /* only the colors move: the plane of alpha stays */
            float *was = malloc((size_t)w * h * texel);
            rc = !was ? bad("out of memory") : settle();
            if (!rc) rc = rwa_texture_read(t->tex, level, slice, at, n, was, w * texel, why, sizeof why);
            for (size_t i = 0; !rc && i < (size_t)w * h; i++) ((float *)plain)[4 * i + 3] = was[4 * i + 3];
            free(was);
            if (rc) break;
        }
        rc = out ? rwa_texture_read(t->tex, level, slice, at, n, plain, w * texel, why, sizeof why)
                 : rwa_texture_write(t->tex, level, slice, at, n, plain, w * texel, why, sizeof why);
        if (out && !rc) codes_encode(&c, w, h, plain, NULL);
    }
    free(plain);
    if (!out && !rc && (origin[0] || w < t->shape.width >> level)) rc = pairs_again(t, level, slice, origin, size);
    return rc;
}
/* the same of the words the app wrote, where the texture still has them */
static int words_io(struct obj *t, int out, const uint32_t origin[3], const uint32_t size[3], uint8_t *mem, uint64_t row) {
    struct obj *r = get(t->root, K_TEXTURE);
    if (!r || !r->words || !size[1] || !size[2]) return 0;
    const size_t texel = codes_bytes(r->blocks, 0), line = size[0] * texel, pitch = r->shape.width * texel;
    if ((uint64_t)origin[0] + size[0] > r->shape.width || (uint64_t)origin[1] + size[1] > r->shape.height) return 0;
    for (uint32_t y = 0; y < size[1]; y++) {
        uint8_t *kept = r->words + (origin[1] + y) * pitch + origin[0] * texel, *theirs = mem + y * row;
        memcpy(out ? theirs : kept, out ? kept : theirs, line);
    }
    return 1;
}
static int words_written(struct obj *t, const uint32_t origin[3], const uint32_t size[3], uint8_t *mem, uint64_t row, int rc) {
    if (!rc) words_io(t, 0, origin, size, mem, row);
    return rc;
}
static int keeps_words(const struct obj *t) {
    const struct obj *r = get(t->root, K_TEXTURE);
    return r && r->words;
}
/* blocks into a texture, and into the buffer under it if it has one: unpacked, they can't come back from the texture */
static int blocks_into(struct obj *t, uint32_t level, uint32_t slice, const uint32_t origin[3], const uint32_t size[3],
                       const uint8_t *src, uint64_t row, uint64_t image, uint64_t room) {
    struct obj *r = get(t->root, K_TEXTURE), *b = r && r->texels ? get(r->memory, K_BUFFER) : NULL;
    if (b && buf_out(b)) return -1;
    if (blocks_write(t, level, slice, origin, size, src, row, image, room)) return -1;
    if (!b || !size[0] || !size[1] || !size[2]) return 0;
    const struct ma_block k = blocks_of(r);
    const uint32_t w = r->shape.width - origin[0], h = r->shape.height - origin[1];
    const uint32_t across = ((size[0] < w ? size[0] : w) + k.w - 1) / k.w, down = ((size[1] < h ? size[1] : h) + k.h - 1) / k.h;
    for (uint32_t y = 0; y < down; y++)
        memmove(r->texels + (size_t)(origin[1] / k.h + y) * r->stride + origin[0] / k.w * k.bytes, src + y * row, across * k.bytes);
    buf_changed(b);
    return 0;
}
static int copy(const struct ma_copy *of) {
    struct ma_copy edged = *of;
    const struct ma_copy *const m = &edged;
    snprintf(named, sizeof named, "copy %u", m->h.type - MA_COPY_BB);
    if (settle_in_place()) return -1;
    struct obj *sb = get(m->src, K_BUFFER), *db = get(m->dst, K_BUFFER);
    struct obj *st = get(m->src, K_TEXTURE), *dt = get(m->dst, K_TEXTURE);
    if (lost(m->src) || lost(m->dst)) return bad(NO_TEXTURE);
    if (m->h.type != MA_COPY_BT) to_edge(st, m->src_level, m->src_origin, edged.size);
    if (m->h.type != MA_COPY_TB) to_edge(dt, m->dst_level, m->dst_origin, edged.size);
    if ((st && tex_in(st)) || (dt && tex_in(dt))) return -1;
    if (dt && (m->h.type != MA_COPY_BT || !keeps_words(dt))) tex_dirty(dt);
    const int within = m->h.type == MA_COPY_BB || m->h.type == MA_FILL; /* buffers alone: nothing to wait for */
    if (within && db && db->drawn_over && linear_out(db)) return -1;
    if (!within && ((sb && buf_out(sb)) || (db && buf_out(db)))) return -1;
    if (db && !within) buf_changed(db);
    if (copies) pending = 1;
    switch (m->h.type) {
    case MA_COPY_BB:
        if (!m->bytes) return 0;
        if (!sb || !db || m->bytes > sb->size || m->src_offset > sb->size - m->bytes || m->bytes > db->size ||
            m->dst_offset > db->size - m->bytes)
            return bad("a copy past a buffer's end");
        if (copies && sb->dirty && sb != db) return buf_copy(db, m->dst_offset, sb, m->src_offset, m->bytes);
        if (buf_out(sb)) return -1;
        memmove(db->p + m->dst_offset, sb->p + m->src_offset, m->bytes);
        return buf_changed_at(db, m->dst_offset, m->bytes);
    case MA_FILL:
        if (!m->bytes) return 0;
        if (!db || m->bytes > db->size || m->dst_offset > db->size - m->bytes) return bad("a fill past its buffer's end");
        if (copies && !(m->dst_offset & 3) && !(m->bytes & 3) && (db->dirty || (db->hidden && m->bytes >= 65536)))
            return buf_fill(db, m->dst_offset, (uint8_t)m->value, m->bytes);
        memset(db->p + m->dst_offset, (int)m->value, m->bytes);
        return buf_changed_at(db, m->dst_offset, m->bytes);
    case MA_COPY_BT:
        if (!sb || !sb->buf || !dt) return bad("a copy without its ends");
        if (codes_plain(dt->blocks))
            return m->src_offset > sb->size
                       ? bad("a copy past a buffer's end")
                       : words_written(dt, m->dst_origin, m->size, sb->p + m->src_offset, m->row,
                                       codes_io(dt, 0, m->dst_level, m->dst_slice + dt->slice, m->dst_origin, m->size,
                                                sb->p + m->src_offset, m->row, m->image, sb->size - m->src_offset));
        if (dt->blocks)
            return m->src_offset > sb->size ? bad("a copy past a buffer's end")
                                            : blocks_into(dt, m->dst_level, m->dst_slice + dt->slice, m->dst_origin, m->size,
                                                         sb->p + m->src_offset, m->row, m->image, sb->size - m->src_offset);
        return rwa_buffer_aspect_copy(sb->buf, m->src_offset, m->row, m->image, dt->tex, m->dst_slice + dt->slice,
                                      m->dst_level, m->dst_origin, m->size, m->value, 1, why, sizeof why);
    case MA_COPY_TB:
        if (!st || !db || !db->buf) return bad("a copy without its ends");
        if (codes_plain(st->blocks)) {
            const uint64_t line = (uint64_t)m->size[0] * codes_bytes(st->blocks, 0), row = m->size[1] == 1 ? line : m->row;
            return m->dst_offset > db->size ? bad("a copy past a buffer's end")
                   : row >= line && m->size[1] && row <= (db->size - m->dst_offset) / m->size[1] &&
                             words_io(st, 1, m->src_origin, m->size, db->p + m->dst_offset, row)
                       ? 0
                                            : codes_io(st, 1, m->src_level, m->src_slice + st->slice, m->src_origin, m->size,
                                                       db->p + m->dst_offset, m->row, m->image, db->size - m->dst_offset);
        }
        if (st->blocks) return bad("these blocks can't be read back");
        return rwa_buffer_aspect_copy(db->buf, m->dst_offset, m->row, m->image, st->tex, m->src_slice + st->slice,
                                      m->src_level, m->src_origin, m->size, m->value, 0, why, sizeof why);
    case MA_COPY_TT:
        if (!st || !dt) return bad("a copy without its ends");
        if (codes_plain(st->blocks) != codes_plain(dt->blocks) || (codes_plain(st->blocks) && malum_xr(st->blocks) != malum_xr(dt->blocks)) ||
            codes_paired(st->blocks) != codes_paired(dt->blocks))
            return bad("a copy between a format of codes and another");
        if (unpacked(dt) && get(dt->root, K_TEXTURE) && get(dt->root, K_TEXTURE)->texels) return bad("these blocks can't go into a buffer");
        if (rwa_texture_copy(st->tex, m->src_slice + st->slice, m->src_level, m->src_origin, m->size, dt->tex,
                             m->dst_slice + dt->slice, m->dst_level, m->dst_origin, why, sizeof why))
            return -1;
        return pairs_again(dt, m->dst_level, m->dst_slice + dt->slice, m->dst_origin, m->size);
    case MA_MIPS:
        return dt ? rwa_texture_generate_mipmaps(dt->tex, why, sizeof why) : bad("mipmaps of no texture");
    }
    return -1;
}
/* whether a texture or view has this level and slice, both counted from its own first */
static int has_part(const struct obj *t, uint32_t level, uint32_t slice) {
    const struct obj *r = get(t->root, K_TEXTURE);
    if (!r) return 0;
    const uint32_t faces = r->shape.type == 5 || r->shape.type == 6 ? 6 : 1;
    return (uint64_t)level + t->level < MAX2(r->shape.mip_levels, 1) &&
           (uint64_t)slice + t->slice < (uint64_t)faces * MAX2(r->shape.array_length, 1);
}
static int resolve(const struct ma_resolve *m) {
    struct obj *from = get(m->from, K_TEXTURE), *to[2] = {get(m->depth, K_TEXTURE), get(m->stencil, K_TEXTURE)};
    snprintf(named, sizeof named, "resolve");
    if (settle_in_place()) return -1;
    if (lost(m->from) || lost(m->depth) || lost(m->stencil)) return bad(NO_TEXTURE);
    if (!from || (m->depth && !to[0]) || (m->stencil && !to[1])) return bad("a resolve without its ends");
    if (!has_part(from, m->level, m->slice) || (to[0] && !has_part(to[0], m->depth_level, m->depth_slice)) ||
        (to[1] && !has_part(to[1], m->stencil_level, m->stencil_slice)))
        return bad("a resolve of a level or slice that isn't there");
    if (tex_in(from)) return -1;
    for (int i = 0; i < 2; i++) {
        if (to[i] && tex_in(to[i])) return -1;
        if (to[i]) tex_dirty(to[i]);
    }
    pending = 1;
    const struct rwa_resolve r = {from->tex, to[0] ? to[0]->tex : NULL, to[1] ? to[1]->tex : NULL, m->level, m->slice + from->slice,
                                  m->depth_level, to[0] ? m->depth_slice + to[0]->slice : 0,
                                  m->stencil_level, to[1] ? m->stencil_slice + to[1]->slice : 0, m->filter, m->by_depth};
    return rwa_texture_resolve(&r, why, sizeof why);
}
static int tex_io(const struct ma_tex_io *m, const uint8_t *end) {
    struct obj *t = get(m->tex, K_TEXTURE);
    if (!t) return bad("no such texture");
    if (!t->tex) return bad(NO_TEXTURE);
    struct ma_block b;
    if (!ma_compressed(t->blocks ? t->blocks : t->shape.pixel_format, &b)) b.h = 1;
    const size_t rows = ((size_t)m->size[1] + b.h - 1) / b.h;
    uint32_t size[3];
    memcpy(size, m->size, sizeof size);
    to_edge(t, m->level, m->origin, size);
    if ((m->h.type == MA_TEX_READ ? settle() : settle_in_place()) || tex_in(t)) return -1;
    if (m->h.type == MA_TEX_READ) {
        if (t->blocks && !codes_plain(t->blocks)) return bad("these blocks can't be read back");
        static uint8_t *tmp;
        size_t n = (size_t)m->stride * rows * m->size[2];
        if (!n || n > MA_DATA_SIZE) return bad("a read that does not fit");
        if (!tmp && !(tmp = malloc(MA_DATA_SIZE))) return bad("out of memory");
        if (t->blocks && m->stride >= m->size[0] * codes_bytes(t->blocks, 0) && words_io(t, 1, m->origin, m->size, tmp, m->stride))
            return answer(tmp, n);
        if (t->blocks)
            return codes_io(t, 1, m->level, m->slice + t->slice, m->origin, m->size, tmp, m->stride, m->stride * rows, n) ? -1 : answer(tmp, n);
        return rwa_texture_read(t->tex, m->level, m->slice + t->slice, m->origin, size, tmp, m->stride, why, sizeof why)
                   ? -1
                   : answer(tmp, n);
    }
    /* rows of 0 bytes would be read as full ones, and a volume's slices follow each other */
    const size_t came = (size_t)(end - (const uint8_t *)(m + 1)), slice = (size_t)m->stride * rows;
    if (!slice || slice > came || m->size[2] > came / slice) return bad("cut-off texels");
    if (!keeps_words(t)) tex_dirty(t);
    if (copies) pending = 1;
    if (codes_plain(t->blocks)) {
        uint8_t *from = (uint8_t *)(uintptr_t)(m + 1); /* only read */
        return words_written(t, m->origin, m->size, from, m->stride,
                             codes_io(t, 0, m->level, m->slice + t->slice, m->origin, m->size, from, m->stride, 0, (uint64_t)(end - from)));
    }
    if (t->blocks)
        return blocks_into(t, m->level, m->slice + t->slice, m->origin, m->size, (const uint8_t *)(m + 1), m->stride, 0,
                          (uint64_t)(end - (const uint8_t *)(m + 1)));
    return rwa_texture_write(t->tex, m->level, m->slice + t->slice, m->origin, size, m + 1, m->stride, why, sizeof why);
}
/* a swizzle of a format without alpha */
static uint32_t opaque(uint32_t swizzle) {
    for (int i = 0; i < 32; i += 8)
        if ((swizzle >> i & 255) == 5) swizzle = (swizzle & ~(255u << i)) | 1u << i;
    return swizzle;
}
static int make_texture(const struct ma_texture *m) {
    struct obj *o = put(m->id, K_TEXTURE);
    if (!o) return bad("a texture ID in use");
    snprintf(named, sizeof named, "texture %ux%u format %u type %u", m->w, m->height, m->format, m->type);
    o->root = m->id;
    o->shape = (struct rwa_texture_shape){m->format, m->type, m->w, m->height, m->depth, m->layers, m->levels, m->samples,
                                          m->usage};
    const uint32_t plain = blocks_plain(m->format) ? blocks_plain(m->format) : codes_plain(m->format);
    if (plain) o->blocks = m->format, o->shape.pixel_format = plain;
    if (codes_coarse(m->format) && m->samples < 2) o->shape.usage |= 2; /* rounding writes it */
    struct codes_video video;
    if (codes_bytes(m->format, 1) && (m->mem ? !m->stride2 : codes_video(m->format, &video))) return bad("two planes without a surface");
    o->tex = rwa_texture_create(dev, &o->shape, why, sizeof why);
    if (!o->tex) return -1;
    if (codes_opaque(m->format) && rwa_texture_swizzle(o->tex, opaque(MA_PLAIN), why, sizeof why)) return -1;
    if (m->mem) {
        struct obj *b = get(m->mem, K_BUFFER);
        /* what stands in for blocks and codes has other rows, and blocks_write() looks at theirs */
        const size_t line = codes_plain(m->format) ? (size_t)m->w * codes_bytes(m->format, 0) : o->blocks ? 0 : rwa_texture_row(o->tex);
        const uint32_t stride = m->height < 2 && m->stride < line ? (uint32_t)line : m->stride;
        if (stride < line) return bad("rows shorter than the texture");
        if (!b || !b->buf || m->offset > b->size || (uint64_t)stride * MAX2(m->height, 1) > b->size - m->offset)
            return bad("texels past their buffer's end");
        if (codes_bytes(m->format, 1)) {
            const uint64_t row = (uint64_t)codes_across(m->format, m->w) * codes_bytes(m->format, 1);
            if (m->stride2 < row || m->offset2 > b->size || (uint64_t)m->stride2 * codes_down(m->format, m->height) > b->size - m->offset2)
                return bad("a second plane past its buffer's end");
            o->texels2 = b->p + m->offset2;
            o->stride2 = m->stride2, o->matrix = m->matrix, o->full = m->full;
        }
        o->texels = b->p + m->offset;
        b->ours |= b->hidden, b->hidden = 0, quiet[b->id] = 0; /* both use its memory */
        o->memory = m->mem;
        o->linear = b->linear, b->linear = o;
        o->stride = stride;
    } else if (codes_coarse(m->format) && !codes_bytes(m->format, 1) && m->type == 2 && m->levels == 1 && m->samples < 2 &&
               (uint64_t)m->w * m->height < 1u << 22)
        o->words = calloc((size_t)m->w * m->height, codes_bytes(m->format, 0));
    return 0;
}
/* the name that shaders find it by in memory */
static int named_texture(uint32_t id) {
    struct obj *o = get(id, K_TEXTURE);
    if (o) rwa_texture_name(o->tex, id);
    return 0;
}
static int make_view(const struct ma_view *m) {
    struct obj *of = get(m->of, K_TEXTURE), *o;
    if (!(o = put(m->id, K_TEXTURE))) return bad("a texture ID in use");
    snprintf(named, sizeof named, "view as %u type %u", m->format, m->type);
    if (!of) return bad("a view of no texture"); /* the view is then lost() too */
    snprintf(named, sizeof named, "view of format %u as %u type %u", of->shape.pixel_format, m->format, m->type);
    o->root = of->root;
    if (get(o->root, K_TEXTURE)) get(o->root, K_TEXTURE)->viewed = 1;
    o->slice = of->slice + m->slice;
    o->level = of->level + m->level;
    o->shape = of->shape;
    const uint32_t blocks = blocks_plain(m->format), codes = codes_plain(m->format);
    const int argb = (of->blocks & ~1u) == 84 && (m->format & ~1u) == 84;
    if (!blocks_plain(of->blocks) != !blocks || (codes_plain(of->blocks) != codes && !argb)) return bad("a view of blocks or codes in another kind of format");
    o->blocks = blocks || codes ? m->format : 0;
    o->shape.pixel_format = blocks ? blocks : codes ? codes : m->format;
    o->tex = rwa_texture_view(of->tex, o->shape.pixel_format, why, sizeof why);
    if (o->tex && codes_opaque(m->format) && rwa_texture_swizzle(o->tex, opaque(MA_PLAIN), why, sizeof why)) return -1;
    if (o->tex && (m->level || (m->levels == 1 && of->shape.mip_levels > 1))) {
        struct rwa_texture *whole = o->tex;
        o->tex = rwa_texture_view_level(whole, m->level, why, sizeof why);
        rwa_texture_destroy(whole);
    }
    const uint32_t all = of->shape.type == 5 ? 6 : of->shape.type == 6 ? 6 * of->shape.array_length : of->shape.array_length;
    if (o->tex && (m->slice || m->type != of->shape.type || (all > 1 && m->slices != all))) {
        struct rwa_texture *whole = o->tex;
        o->tex = rwa_texture_view_slices(whole, m->type, m->slice, m->slices, why, sizeof why);
        rwa_texture_destroy(whole);
        o->shape.type = m->type;
        o->shape.array_length = m->type == 6 ? m->slices / 6 : m->type == 1 || m->type == 3 ? m->slices : 1;
    }
    return o->tex ? 0 : -1;
}
static int stitch(const struct ma_stitch *m, const uint8_t *end) {
    void *rec = NULL;
    size_t n = 0;
    char name[128];
    snprintf(name, sizeof name, "%.127s", m->name);
    snprintf(named, sizeof named, "reflection of %s", name);
    if (m->code_len > (size_t)(end - (const uint8_t *)(m + 1))) return bad("cut-off code");
    if (mf_air_stitching_reflection(m + 1, m->code_len, entry(name), &rec, &n, why, sizeof why)) return -1;
    int rc = answer(rec, n);
    free(rec);
    return rc;
}

#if (defined WINDFALL_MIRROR || defined WINDFALL_NVK) && !defined WINDFALL_DIRECT_H
#include "malum_direct.h"
#define DIRECT_BACK_MS 500 /* how often each drawable's texels also go back: macOS has an old picture of the window, not none */
/* 1: the monitor gets this texture. *back: its texels are to go to the app's memory all the same. */
static int direct_show(struct obj *t, int *back) {
    if ((t->shape.pixel_format != 80 && t->shape.pixel_format != 81) || t->shape.sample_count > 1) return 0;
    static uint32_t last;
    struct late *l = NULL;
    if (late_on > 0) late_wait(last), l = late_next(); /* the last frame has to be the display's before the next one's buffer is chosen */
    if (!l) {
        if (!direct_texture(t->tex, t->shape.width, t->shape.height, 0)) return 0;
    } else {
        uint64_t seq;
        const int slot = direct_copy(t->tex, t->shape.width, t->shape.height, 0, &seq);
        if (slot < 0) return 0;
        l->n = !rwa_picture_begin(l->only, NULL);
        if (l->n) l->at[0] = (struct late_pic){.pic = l->only}, l->seq = seq, l->slot = (unsigned)slot, l->shown = direct_publish, last = late_go();
        else direct_publish(seq, (unsigned)slot, !rwa_finish(dev, why, sizeof why));
    }
    pending = 0; /* it has waited for the card, or sent all of it */
    *back = now_ms() - t->back_at >= DIRECT_BACK_MS;
    if (*back) t->back_at = now_ms();
    return 1;
}
#define WINDFALL_DIRECT_H
#elif defined WINDFALL_DIRECT_H
#include WINDFALL_DIRECT_H /* a test has its own */
#endif
#ifdef WINDFALL_FRAMES_H
#include WINDFALL_FRAMES_H
#endif
/* a large frame's texels, a few rows at a time: other work gets the card in between, and little host memory is enough */
static int bring(const struct ma_bring *m) {
    struct obj *t = get(m->tex, K_TEXTURE);
    if (!t || !t->texels) return bad("no such texture");
    const uint32_t h = t->shape.height;
    if (!t->keep || !t->ahead) return 0; /* they are there */
    if (m->row >= h || !m->rows || m->rows > h - m->row) return bad("rows outside the texture");
    const unsigned at[3] = {0, m->row, 0}, size[3] = {t->shape.width, m->rows, 1};
    const size_t first = (size_t)t->stride * m->row, bytes = (size_t)t->stride * m->rows;
    arrive(t);
    t->known = 0; /* until all of them are */
    if (settle() || rwa_texture_read(t->tex, 0, 0, at, size, t->texels + first, t->stride, why, sizeof why)) return t->keep = t->ahead = 0, -1;
    if (copies && (t->last || (t->last = malloc((size_t)t->stride * h)))) memcpy(t->last + first, t->texels + first, bytes);
    if (m->row + m->rows < h) return 0;
    struct obj *b = get(t->memory, K_BUFFER);
    t->keep = t->ahead = 0, t->known = t->last != NULL;
    if (b) linear_old(b);
    return 0;
}
static int show(const struct ma_show *m) {
    struct ma_shown shown = {0, 0, 0};
    struct obj *t = get(m->tex, K_TEXTURE);
    if (t && m->how == MA_SHOW_HOLD) {
        const struct obj *b = get(t->memory, K_BUFFER);
        t->keep = t->tex && t->texels && t->dirty && !t->blocks && t->shape.type == 2 && !(b && b->seen);
        shown.how = t->keep ? MA_SHOWN_KEEPS : 0;
    } else if (t && t->tex && t->texels) {
        int gone = 0;
#ifdef WINDFALL_DIRECT_H
        int back = 0;
        gone = m->how != MA_SHOW_BACK && !tex_in(t) && direct_show(t, &back) && !back;
#endif
#ifdef WINDFALL_FRAMES_H
        if (!gone) gone = m->how != MA_SHOW_BACK && !tex_in(t) && frame_show(t, &shown);
#endif
        if (!gone && t->ahead) t->dirty = 1, touch(t->id); /* MA_END reads them back */
        if (gone && t->dirty) t->dirty = 0, t->ahead = 1;
        t->keep = gone && m->how == MA_SHOW_KEEP;
        shown.how = (gone && t->ahead ? MA_SHOWN : 0) | (t->keep ? MA_SHOWN_KEEPS : 0);
    }
    return answer(&shown, sizeof shown);
}

static int arena_open(const struct ma_arena *m, struct shm *mem);
/* ---- where the card's time goes ----
 * WINDFALL_APP_TIMES=N: every N seconds a clock reading of the card before each pass, dispatch and copy for half a second, and
 * the sums in the log. With WINDFALL_APP_TIMES_DRAWS=1 also before each draw. Reading them waits for the card. */
#define TIMES 8192
static struct {
    double every, next, began;
    int on, draws;
    uint32_t n, buffers;
    struct clocked { char what[88]; uint32_t draws, times; uint64_t ns, sent; } *at; /* sent: to the card, over PCIe */
} times;
static int by_time(const void *a, const void *b) {
    const uint64_t x = ((const struct clocked *)a)->ns, y = ((const struct clocked *)b)->ns;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void times_report(void) {
    uint64_t was = rwa_clock_read(dev, 0), all = 0;
    uint32_t kinds = 0;
    for (uint32_t i = 0; i + 1 < times.n; i++) {
        const uint64_t now = rwa_clock_read(dev, i + 1);
        struct clocked t = times.at[i];
        t.ns = now > was ? now - was : 0, was = now, all += t.ns;
        t.sent = times.at[i + 1].sent - t.sent, t.times = 1;
        uint32_t k = 0;
        while (k < kinds && strcmp(times.at[k].what, t.what)) k++;
        if (k == kinds) times.at[kinds++] = t;
        else times.at[k].ns += t.ns, times.at[k].draws += t.draws, times.at[k].times++, times.at[k].sent += t.sent;
    }
    for (unsigned i = 0; i < 16 && at_once[i].why; i++) {
        const struct obj *o = get(at_once[i].id, K_BUFFER), *t = get(at_once[i].id, K_TEXTURE);
        printf("renderer %d: %u results sent at once: %s", (int)getpid(), at_once[i].times, at_once[i].why);
        if (o) printf(" (%u of %zu KB, last by %s)", at_once[i].id, o->size >> 10, o->came_from ? o->came_from : "nothing");
        if (t) printf(" (%u of %ux%u, format %u)", at_once[i].id, t->shape.width, t->shape.height, t->shape.pixel_format);
        printf("\n");
    }
    for (unsigned i = 0; i < 16 && stops[i].why; i++)
        printf("renderer %d: %u waits for the card within command buffers, last looked at: %s (a buffer of %u KB)\n", (int)getpid(), stops[i].times, stops[i].why, stops[i].id);
    for (unsigned i = 0; i < 16 && brought[i].why; i++) {
        const struct obj *t = get(brought[i].id, K_TEXTURE), *b = t ? get(t->memory, K_BUFFER) : NULL;
        if (t) printf("renderer %d: texture %u (%ux%u, format %u, %u KB%s) brought back %u times %s\n", (int)getpid(), brought[i].id, t->shape.width, t->shape.height,
                      t->shape.pixel_format, (unsigned)((uint64_t)t->stride * t->shape.height >> 10), b && b->ours ? ", private" : "", brought[i].times, brought[i].why);
    }
    for (unsigned i = 0; i < 16 && compared[i].why; i++)
        printf("renderer %d: %.2f ms for %u comparisons of %llu KB in about %u buffers: %s\n", (int)getpid(), (double)compared[i].ns / 1e6, compared[i].times,
               (unsigned long long)(compared[i].bytes >> 10), compared[i].buffers, compared[i].why);
    memset(compared, 0, sizeof compared);
    if (early.threads) printf("renderer %d: helpers saved %llu comparisons of %llu KB\n", (int)getpid(), (unsigned long long)early.saved, (unsigned long long)(early.saved_bytes >> 10));
    early.saved = early.saved_bytes = 0;
    memset(at_once, 0, sizeof at_once), memset(stops, 0, sizeof stops), memset(brought, 0, sizeof brought);
    qsort(times.at, kinds, sizeof *times.at, by_time);
    printf("renderer %d: the card took %.2f of %.2f ms for %u command buffers, %u steps%s\n", (int)getpid(), (double)all / 1e6, now_ms() - times.began, times.buffers, times.n,
           times.n >= TIMES - 1 ? " (cut off)" : "");
    for (uint32_t k = 0; k < kinds && k < 40; k++)
        printf("  %8.2f ms %5u times %6u draws %8llu KB sent  %s\n", (double)times.at[k].ns / 1e6, times.at[k].times, times.at[k].draws,
               (unsigned long long)(times.at[k].sent >> 10), times.at[k].what);
}
static void times_step(const char *what) {
    if (times.n >= TIMES - 1) return;
    struct clocked *t = &times.at[times.n];
    snprintf(t->what, sizeof t->what, "%s", what);
    t->draws = 0, t->ns = 0, t->sent = rwa_sent_bytes();
    rwa_clock_mark(dev, times.n++);
}
static void times_see(const struct ma_cmd *c) {
    char what[sizeof times.at->what];
    if (!times.every) {
        const char *want = getenv("WINDFALL_APP_TIMES"), *each = getenv("WINDFALL_APP_TIMES_DRAWS");
        times.every = want && atof(want) > 0 ? atof(want) * 1000 : -1;
        times.draws = each && atoi(each);
        times.next = now_ms() + times.every;
        if (times.every > 0 && !(times.at = calloc(TIMES, sizeof *times.at))) times.every = -1;
    }
    if (times.every < 0) return;
    const double now = now_ms();
    if (c->type == MA_BEGIN && times.on && (now > times.began + 500 || times.n >= TIMES - 1)) {
        times.at[times.n].sent = rwa_sent_bytes();
        rwa_clock_mark(dev, times.n++);
        times_report();
        times.on = compares_on = 0, times.next = now_ms() + times.every;
    } else if (c->type == MA_BEGIN && !times.on && now > times.next) {
        times.on = compares_on = 1, times.n = times.buffers = 0, times.began = now;
        times_step("the rest");
    }
    if (!times.on) return;
    switch (c->type) {
    case MA_PASS: {
        const struct ma_pass *p = (const void *)c;
        unsigned colors = 0;
        const struct obj *first = NULL, *depth = get(p->depth, K_TEXTURE);
        for (int i = 0; i < 8; i++) {
            const struct obj *o = get(p->color[i].tex, K_TEXTURE);
            if (o) colors++, first = first ? first : o;
        }
        const struct obj *size = first ? first : depth;
        snprintf(what, sizeof what, "pass %ux%u, %u colors (first format %u), depth format %u", size ? size->shape.width : p->width,
                 size ? size->shape.height : p->height, colors, first ? first->shape.pixel_format : 0,
                 depth ? depth->shape.pixel_format : 0);
        times_step(what);
        break;
    }
    case MA_DRAW:
        if (times.draws) {
            const struct ma_draw *d = (const void *)c;
            snprintf(what, sizeof what, "draw with pipeline %u", d->pipe);
            times_step(what);
        }
        if (times.n) times.at[times.n - 1].draws++;
        break;
    case MA_DISPATCH: {
        const struct ma_dispatch *d = (const void *)c;
        snprintf(what, sizeof what, "dispatch with pipeline %u, %ux%ux%u%s", d->pipe, d->groups[0], d->groups[1], d->groups[2],
                 d->indirect ? " indirect" : "");
        times_step(what);
        break;
    }
    case MA_COPY_BB: {
        const struct ma_copy *m = (const void *)c;
        const struct obj *to = get(m->dst, K_BUFFER);
        snprintf(what, sizeof what, "copies into buffer %u of %zu KB%s%s", m->dst, to ? to->size >> 10 : 0, to && to->hidden ? ", private" : "",
                 to && to->carded ? ", the card writes it too" : "");
        times_step(to && to->size >= 1u << 20 ? what : "copies into small buffers");
        break;
    }
    case MA_FILL: times_step("fills of buffers"); break;
    case MA_COPY_BT: case MA_COPY_TB: times_step("copies between buffers and textures"); break;
    case MA_COPY_TT: case MA_MIPS: case MA_RESOLVE: times_step("copies between textures"); break;
    case MA_TEX_WRITE: case MA_TEX_READ: times_step("texels from and to the app"); break;
    case MA_END: times.buffers++; /* fall through */
    case MA_SHOW: times_step("the end of a command buffer"); break;
    default: break;
    }
}

/* The command, or for MA_DRAW_NEXT the draw that it stands for */
static const struct ma_cmd *whole(const struct ma_cmd *c) {
    static struct ma_draw last; /* of this pass; without its type: none */
    if (c->type == MA_PASS) last.h.type = 0;
    if (c->type == MA_DRAW) {
        if (c->len >= sizeof last) memcpy(&last, c, sizeof last), last.h.len = sizeof last;
        else last.h.type = 0;
    }
    if (c->type != MA_DRAW_NEXT) return c;
    if (last.h.type != MA_DRAW) return c; /* run() refuses it */
    if (ma_draw_more(&last, (const void *)c)) return last.h.type = 0, c;
    return &last.h;
}
static int run(const struct ma_cmd *c, const uint8_t *end) {
    static const size_t least[] = {
        [MA_ARENA] = sizeof(struct ma_arena), [MA_BUFFER] = sizeof(struct ma_buffer), [MA_TEXTURE] = sizeof(struct ma_texture),
        [MA_VIEW] = sizeof(struct ma_view), [MA_SAMPLER] = sizeof(struct ma_sampler), [MA_DEPTH] = sizeof(struct ma_depth),
        [MA_FREE] = sizeof(struct ma_free), [MA_COMPUTE_PIPE] = sizeof(struct ma_compute_pipe),
        [MA_RENDER_PIPE] = sizeof(struct ma_render_pipe), [MA_STITCH] = sizeof(struct ma_stitch),
        [MA_BEGIN] = sizeof *c, [MA_DISPATCH] = sizeof(struct ma_dispatch), [MA_PASS] = MA_PASS_LEAST,
        [MA_DRAW] = MA_DRAW_LEAST, [MA_TEX_WRITE] = sizeof(struct ma_tex_io), [MA_TEX_READ] = sizeof(struct ma_tex_io),
        [MA_COPY_BB] = sizeof(struct ma_copy), [MA_COPY_BT] = sizeof(struct ma_copy), [MA_COPY_TB] = sizeof(struct ma_copy),
        [MA_COPY_TT] = sizeof(struct ma_copy), [MA_FILL] = sizeof(struct ma_copy), [MA_MIPS] = sizeof(struct ma_copy), [MA_RESOLVE] = sizeof(struct ma_resolve),
        [MA_END] = sizeof *c, [MA_ARGS] = sizeof(struct ma_args), [MA_ENCODE] = sizeof(struct ma_encode),
        [MA_USE] = sizeof(struct ma_use), [MA_VISIBLE] = sizeof(struct ma_visible),
        [MA_SWIZZLE] = sizeof(struct ma_swizzle), [MA_TILE_PIPE] = sizeof(struct ma_tile_pipe),
        [MA_TILE] = sizeof(struct ma_tile), [MA_RAYS] = sizeof(struct ma_rays), [MA_RAYS_BUILD] = sizeof(struct ma_rays_build),
        [MA_RAYS_COPY] = sizeof(struct ma_rays_copy), [MA_RAYS_SIZE] = sizeof(struct ma_rays_size),
        [MA_REFLECT] = sizeof(struct ma_args), [MA_PATCHES] = sizeof(struct ma_patches),
        [MA_EXECUTE] = sizeof(struct ma_execute), [MA_MESH_PIPE] = sizeof(struct ma_mesh_pipe),
        [MA_MESHES] = sizeof(struct ma_meshes), [MA_VIEWPORTS] = sizeof(struct ma_viewports),
        [MA_RATES] = sizeof(struct ma_rates),
        [MA_FAR_TEXTURE] = sizeof(struct ma_far_texture), [MA_SHOW] = sizeof(struct ma_show),
        [MA_MAPPED] = sizeof(struct ma_mapped), [MA_BARRIER] = sizeof *c, [MA_BRING] = sizeof(struct ma_bring),
        [MA_CRASH] = sizeof *c, [MA_DRAW_NEXT] = sizeof(struct ma_draw_next)};
    name_no("command ", c->type);
    commands++;
    if (c->type > MA_LAST || !c->type || (size_t)(end - (const uint8_t *)c) < least[c->type]) return bad("a malformed command");
    const void *v = c;
    switch (c->type) { /* between the draws of a pass; all others may use what it drew */
    case MA_DRAW: case MA_USE: case MA_ENCODE: case MA_VIEWPORTS: case MA_FAR_TEXTURE: break;
    default: rwa_targets_done(dev);
    }
    if (c->type != MA_DRAW && c->type != MA_USE) in_row = NULL;
    drawing = c->type == MA_DRAW || c->type == MA_PATCHES || c->type == MA_EXECUTE || c->type == MA_MESHES || c->type == MA_TILE;
    switch (c->type) { /* these end a pass */
    case MA_BEGIN: case MA_END: case MA_DISPATCH: case MA_TEX_WRITE: case MA_TEX_READ: case MA_COPY_BB: case MA_COPY_BT:
    case MA_COPY_TB: case MA_COPY_TT: case MA_FILL: case MA_MIPS: case MA_RESOLVE: case MA_RAYS_BUILD: case MA_RAYS_COPY:
    case MA_SHOW: case MA_MAPPED: case MA_BRING:
        if (part()) return -1;
    }
    switch (c->type) {
    case MA_ARENA: {
        const struct ma_arena *m = v;
        struct obj *o = put(m->id, K_ARENA);
        if (!o) return bad("an arena ID in use");
        if (arena_open(m, &o->mem)) {
            o->kind = K_NONE;
            return bad("shared memory that cannot be opened");
        }
        return 0;
    }
    case MA_BUFFER: {
        const struct ma_buffer *m = v;
        struct obj *a = get(m->arena, K_ARENA), *o;
        if (!a || m->size > a->mem.size || m->offset > a->mem.size - m->size) return bad("a buffer outside its arena");
        if (!(o = put(m->id, K_BUFFER))) return bad("a buffer ID in use");
        o->p = a->mem.p + m->offset;
        o->size = m->size;
        o->hidden = m->hidden && copies;
        o->buf = copies ? rwa_buffer_copied(dev, o->p, o->size, why, sizeof why)
                        : rwa_buffer_from_memory(dev, o->p, o->size, why, sizeof why);
        if (o->buf) rwa_buffer_name(o->buf, m->id);
        return o->buf ? 0 : -1;
    }
    case MA_TEXTURE: return make_texture(v) ? -1 : named_texture(((const struct ma_texture *)v)->id);
    case MA_VIEW: return make_view(v) ? -1 : named_texture(((const struct ma_view *)v)->id);
    case MA_SWIZZLE: {
        const struct ma_swizzle *m = v;
        struct obj *o = get(m->id, K_TEXTURE);
        if (!o || !o->tex) return bad("a swizzle of no texture");
        return rwa_texture_swizzle(o->tex, codes_opaque(o->blocks) ? opaque(m->swizzle) : m->swizzle, why, sizeof why);
    }
    case MA_SAMPLER: {
        const struct ma_sampler *m = v;
        struct obj *o = put(m->id, K_SAMPLER);
        if (!o) return bad("a sampler ID in use");
        struct rwa_sampler_state s = {{m->s, m->t, m->r}, m->min, m->mag, m->mip, m->compare, m->aniso, m->normalized,
                                      m->lod_min < m->lod_max ? m->lod_min : m->lod_max, m->lod_max, m->border}; /* the upper clamp wins */
        o->smp = rwa_sampler_create(dev, &s, why, sizeof why);
        if (o->smp) rwa_sampler_name(o->smp, m->id);
        return o->smp ? 0 : -1;
    }
    case MA_DEPTH: {
        const struct ma_depth *m = v;
        struct obj *o = put(m->id, K_DEPTH);
        if (!o) return bad("a depth state ID in use");
        struct rwa_depth_stencil_state s = {.depth_compare_function = m->compare, .depth_write_enabled = m->write};
        const struct ma_stencil *in[2] = {&m->front, &m->back};
        struct rwa_stencil_face *out[2] = {&s.front, &s.back};
        for (int i = 0; i < 2; i++)
            *out[i] = m->stencil ? (struct rwa_stencil_face){in[i]->compare, in[i]->fail, in[i]->depth_fail, in[i]->pass,
                                                             in[i]->read_mask, in[i]->write_mask}
                                 : (struct rwa_stencil_face){7, 0, 0, 0, 0xff, 0xff};
        o->ds = rwa_depth_stencil_create(dev, &s, why, sizeof why);
        return o->ds ? 0 : -1;
    }
    case MA_FREE: drop(((const struct ma_free *)v)->id); return 0;
    case MA_COMPUTE_PIPE: return compute_pipe(v, end);
    case MA_RENDER_PIPE: return render_pipe(v, end);
    case MA_STITCH: return stitch(v, end);
    case MA_BEGIN: {
        const struct ma_begin *m = v;
        const int all = c->len >= sizeof *m;
        cb_commit = all ? m->commit : 0;
        if (all && m->waited) waits++;
        late_may = all && m->later, late_why = all ? m->why : 0;
        cb_no++, lent.n = declared.n = 0;
        return count_end();
    }
    case MA_TILE_PIPE: return tile_pipe(v, end);
    case MA_DISPATCH: return dispatch(v);
    case MA_TILE: return dispatch_tiles(v);
    case MA_PASS:
        if (count_end()) return -1;
        counting.seens = 0;
        return begin_pass(v);
    case MA_DRAW: return draw(v);
    case MA_PATCHES: return tessellate(v);
    case MA_EXECUTE: return execute(v);
    case MA_MESH_PIPE: return mesh_pipe(v, end);
    case MA_MESHES: return meshes(v);
    case MA_TEX_WRITE:
    case MA_TEX_READ: return tex_io(v, end);
    case MA_END: {
        int rc = count_end();
        if (rc || !out_later()) rc |= tex_out_all();
        if (times.on) times_step("what the card waits for between command buffers"), rwa_flush(dev); /* after the texels that go back */
        if (copies && (cb_no == 300 || cb_no == 3000 || cb_no == 30000)) tally(cb_no == 300 ? 300 : cb_no * 9 / 10);
        return rc;
    }
    case MA_SHOW: return show(v);
    case MA_BRING: return bring(v);
    case MA_CRASH: return raise(SIGKILL);
    case MA_DRAW_NEXT: return bad("a draw without the one before it");
    case MA_BARRIER: return 0;
    case MA_MAPPED: {
        const struct ma_mapped *m = v;
        struct obj *o = get(m->id, K_BUFFER);
        if (!o) return bad("no such buffer");
        const int came = o->hidden && m->mapped;
        o->hidden = !m->mapped && copies, quiet[m->id] = 0;
        writing = "contents";
        return came ? buf_out(o) : 0;
    }
    case MA_ARGS: return args_of(v, end);
    case MA_REFLECT: return reflect(v, end);
    case MA_ENCODE: return encode(v);
    case MA_USE: return use(v);
    case MA_FAR_TEXTURE: {
        const struct ma_far_texture *m = v;
        if (!m->set || m->set > MA_FARS || m->index < MA_TEXS || m->index >= MA_ALL_TEXS) return bad("a texture past Metal's last");
        uint32_t *ids = far_ids[m->set - 1];
        if (m->first) memset(ids, 0, sizeof far_ids[0]);
        ids[m->index - MA_TEXS] = m->id;
        return 0;
    }
    case MA_VISIBLE: return count(v);
    case MA_VIEWPORTS:
        further = *(const struct ma_viewports *)v;
        if (further.viewports > 15) further.viewports = 15;
        if (further.scissors > 15) further.scissors = 15;
        return 0;
    case MA_RATES: return set_rates(v, end);
    case MA_RAYS: return make_rays(v);
    case MA_RAYS_BUILD: return build_rays(v, end);
    case MA_RAYS_COPY: return copy_rays(v);
    case MA_RAYS_SIZE: return size_rays(v);
    case MA_RESOLVE: return resolve(v);
    default: return copy(v);
    }
}

/* a renderer that dies says which command it was on: the crash report shows only JIT code */
static void died(int sig) {
    char line[300];
    int n = snprintf(line, sizeof line, "app %d: signal %d during %s\n", ctl ? (int)ctl->pid : 0, sig, named);
    if (n > 0) (void)!write(1, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
    signal(sig, SIG_DFL);
    raise(sig);
}
/* Before open_device(): the card's driver then handles SIGBUS for unaligned accesses to VRAM itself, and passes on the others */
static void report_death(void) {
    signal(SIGSEGV, died);
    signal(SIGBUS, died);
}
static int open_device(void) {
    const char *threads = getenv("WINDFALL_APP_THREADS"); /* 0: the driver works in this thread too, to compare */
    rwa_threaded(!threads || atoi(threads));
    dev = rwa_device_open(why, sizeof why);
    rwa_threaded(0); /* the helpers' are for compiling */
    if (!dev) return -1;
    on_card = strstr(rwa_device_name(dev), "llvmpipe") == NULL;
    copies = on_card || getenv("MALUM_APP_COPIES") != NULL; /* the setting: to test the copies on llvmpipe */
    rwa_draw_wait(0);
    return 0;
}
#include "malum_app_record.h"
#include "malum_app_start.h"
static int arena_open(const struct ma_arena *m, struct shm *mem) {
    if (!replaying) return shm_open_id(m->surface, 0, mem);
    struct rep_arena *a = rep_arena(m->id);
    if (a) *mem = a->m;
    return a ? 0 : -1;
}
/* opened: 1 if a spare has opened the card already */
static int serve(char **argv, uint32_t id, const char *record, int opened) {
    if (!opened) report_death();
    struct shm m;
    if (shm_open_id(id, 1, &m)) return printf("no control surface %u\n", id), 1;
    ctl = (void *)m.p;
    data = m.p + MA_DATA;
    uint32_t done = ctl->rep;
    late_sent = late_came = late_ended = ctl->came; /* not 0 after another renderer, whose numbers the app may still wait for */
    pid_t app = (pid_t)ctl->pid;
    if (!opened && open_device()) {
        printf("app %d: device_open: %s\n", (int)app, why);
        use_software(argv); /* the app hasn't been told of a renderer yet */
        ctl->claimed = MA_NO_RENDERER; /* it needn't wait for one */
        wake_word(&ctl->claimed);
        return 1;
    }
    ctl->server = (uint32_t)getpid();
    ctl->card = on_card;
    ctl->nexts = !warm_on(); /* warm_scan() knows a draw by its place in the request */
    if (__atomic_exchange_n(&ctl->claimed, 2, __ATOMIC_ACQ_REL) == MA_NO_RENDERER) return 0; /* the app gave up */
    wake_word(&ctl->claimed);
    printf("app %d: ready on %s\n", (int)app, rwa_device_name(dev));
    if (record) rec_start(atoi(record));
    const char *want_late = getenv("WINDFALL_APP_LATER"); /* 1 from windfall-mac: elsewhere there is little host memory for the pictures */
    late_on = !record && copies && want_late && atoi(want_late);
    uint8_t *in = malloc(MA_DATA_SIZE); /* the app can't change a command while it is checked, nor can a reply overwrite it */
    if (!in) return 1;
    for (unsigned logged = 0, lost = 0, slow = 0, slow_draws = 0;;) {
        uint32_t want = __atomic_load_n(&ctl->req, __ATOMIC_ACQUIRE);
        if (want == done) {
            /* a wait that ran out with a request there: its wake was lost, or it came just then */
            if (wait_word(&ctl->req, done) && __atomic_load_n(&ctl->req, __ATOMIC_ACQUIRE) != done && lost++ < 50)
                printf("app %d: found a request without a wake, up to 500 ms late\n", (int)app);
            if (kill(app, 0) && errno == ESRCH) return late_wait(late_sent), 0;
            continue;
        }
        double began = now_ms(), cpu = clock_ms(CLOCK_PROCESS_CPUTIME_ID);
        unsigned cmds = 0;
        uint32_t len = ctl->len, refused = 0;
        ctl->out_len = ctl->later = 0;
        ctl->err[0] = 0;
        if (len > MA_DATA_SIZE) len = 0;
        memcpy(in, data, len);
        rec_request(in, len);
        warm_scan(in, len);
        early_start(in, len);
        double t0 = now_ms(), longest = t0 - began;
        char longest_name[sizeof named] = "the scan for new draws";
        for (uint32_t at = 0; at + sizeof(struct ma_cmd) <= len;) {
            const struct ma_cmd *c = (const void *)(in + at);
            if (c->len < sizeof *c || c->len > len - at) {
                refused++;
                snprintf(ctl->err, sizeof ctl->err, "a command of %u bytes", c->len);
                break;
            }
            why[0] = 0;
            int failed;
            const uint32_t bytes = c->len;
            if (c->type == MA_USE && c->len >= sizeof(struct ma_use)) /* most of a game's, and shorter than reading the clock */
                failed = use((const void *)c);
            else {
                const struct ma_cmd *w = whole(c);
                const uint8_t *end = w == c ? in + at + bytes : (const uint8_t *)w + w->len;
                c = w;
                times_see(c);
                failed = run(c, end);
                const double t1 = now_ms(), took = t1 - t0;
                t0 = t1;
                if (took > longest) {
                    longest = took;
                    memcpy(longest_name, named, sizeof named);
                }
                /* llvmpipe compiling a shader variant for this state */
                if (c->type == MA_DRAW && took > 100 && slow_draws++ < 300) printf("slow %s: %.0f ms\n", named, took);
            }
            if (failed) {
                if (!refused++) snprintf(ctl->err, sizeof ctl->err, "%s: %s", named, why);
                if (logged++ < 300) printf("app %d: %s: %s\n", (int)app, named, why);
            }
            at += (bytes + 7) & ~7u;
            cmds++;
        }
        warm_end();
        early_quiet();
        if (now_ms() - began > 200 && slow++ < 200)
            /* little processor time means a wait; work queued earlier counts for the command that waits for it */
            printf("app %d: %u commands took %.0f ms, %.0f ms of processor time, longest %.0f ms in %s\n", (int)app, cmds,
                   now_ms() - began, clock_ms(CLOCK_PROCESS_CPUTIME_ID) - cpu, longest, longest_name);
#ifdef WINDFALL_FRAMES_H
        ctl->frames = (uint32_t)frames_wanted();
#endif
        ctl->refused = refused;
        ctl->status = refused != 0;
        done = want;
        __atomic_store_n(&ctl->rep, done, __ATOMIC_RELEASE);
        wake_word(&ctl->rep);
    }
}

#ifdef __APPLE__
static void renderers_ended(void) {
    struct started s;
    struct shm m;
    int status;
    while (started_ended(&s, &status)) {
        if (shm_open_id(s.surface, 1, &m)) continue; /* the app is gone, too */
        if (claim_back((void *)m.p, s.app))
            printf("app %d: its renderer ended before it was ready (%s %d), it can have another\n", s.app,
                   WIFSIGNALED(status) ? "signal" : "status", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
        shm_close_it(&m);
    }
}
static int listen_for_apps(const char *self) {
    int fd, token, ready;
    if (notify_register_file_descriptor(MA_HELLO, &fd, 0, &token) || notify_register_check(MA_READY, &ready)) {
        printf("notify registration failed\n");
        return 1;
    }
    if (watch_renderers()) return printf("can't watch the renderers: %s\n", strerror(errno)), 1;
    notify_set_state(ready, 1);
    notify_post(MA_READY);
    start_spares(self);
    printf("waiting for apps\n");
    for (;;) {
        int t;
        const int hello = wait_for_apps(fd);
        if (hello < 0) return 1;
        renderers_ended();
        if (!hello) continue;
        if (read(fd, &t, sizeof t) != sizeof t && errno != EINTR) return 1;
        uint64_t last = 0;
        notify_get_state(token, &last);
        if (last > 65536) last = 65536;
        for (uint32_t id = 1; id <= last + 64; id++) {
            struct shm m;
            if (shm_open_id(id, 1, &m)) continue;
            struct ma_ctl *c = (void *)m.p;
            uint32_t claimed = 0;
            if (c->magic == MA_MAGIC && c->version == MA_VERSION &&
                __atomic_compare_exchange_n(&c->claimed, &claimed, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                printf("app %u: surface %u\n", c->pid, id);
                const pid_t child = start_renderer(self, id, (int)c->pid);
                if (child > 0) started_add(child, id, (int)c->pid);
                else claim_back(c, (int)c->pid);
            }
            shm_close_it(&m);
        }
        start_spares(self);
    }
}
#endif

int malum_appd(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--serve"))
        return serve(argv, (uint32_t)strtoul(argv[2], NULL, 0), argc == 4 ? argv[3] : NULL, 0);
    if (argc == 3 && !strcmp(argv[1], "--spare")) {
        report_death();
        const int failed = open_device();
        const uint32_t id = spare_wait(atoi(argv[2]));
        if (failed) spare_again(argv[0], id);
        return serve(argv, id, NULL, 1);
    }
    if ((argc == 4 || argc == 5) && !strcmp(argv[1], "--replay")) return replay(argv[2], argv[3], argc == 5 ? atol(argv[4]) : 0);
#ifdef __APPLE__
    if (argc == 2 && !strcmp(argv[1], "--apps")) return listen_for_apps(argv[0]);
#endif
    fprintf(stderr, "usage: malum_gpud --apps | --serve SURFACE [RECORDING-FD] | --replay FILE DIR [REQUEST]\n");
    return 2;
}
