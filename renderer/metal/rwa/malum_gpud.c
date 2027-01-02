/*
 * Project Malum -- malum_gpud: the GPU process behind WindowServer's Metal plug-in.
 *
 * Receives the Metal command stream of malum_gpu_proto.h and runs it on the Pi 5's V3D 7.1 through the HakiOS/DarwinTV
 * Metal-over-Gallium library (air_metal.c, MIT, Copyright (c) 2026 HakiOS contributors) and Mesa's v3d driver.
 *
 *   malum_gpud LIB.metallib MANIFEST        (LIB: QuartzCore's default.metallib; MANIFEST: rwa/mk_manifest.py's output)
 *
 * The plug-in is arm64e and freestanding and cannot link Mesa, which is why this is a process of its own.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <mach/arm/thread_status.h>

#include "air_metal.h"
#include "nir_air.h"
#include "util/ralloc.h"
#include "malum_gpu_proto.h"
#include "malum_xr.h"
#include "malum_zones.h"
#if TARGET_ALTRA
/* MALUM_GPU_FIFO=PREFIX: other FIFOs and frame file, so that a second daemon can replay a recording beside
 * WindowServer's (windfall/radeonsi/test/rec_replay.c) */
static char mg_req[256] = MG_REQ, mg_rep[256] = MG_REP, mg_fb[256] = MG_FB, mg_fb_new[264] = MG_FB ".new",
            mg_sizes[256] = MG_SIZES, mg_ring[256] = MG_RING, mg_ready[256] = MG_READY;
static void mg_paths(void) {
    const char *p = getenv("MALUM_GPU_FIFO");
    if (!p) return;
    snprintf(mg_sizes, sizeof mg_sizes, "%s.sizes", p);
    snprintf(mg_ring, sizeof mg_ring, "%s.ring", p);
    snprintf(mg_ready, sizeof mg_ready, "%s.ready", p);
    snprintf(mg_req, sizeof mg_req, "%s.req", p);
    snprintf(mg_rep, sizeof mg_rep, "%s.rep", p);
    snprintf(mg_fb, sizeof mg_fb, "%s.fb", p);
    snprintf(mg_fb_new, sizeof mg_fb_new, "%s.fb.new", p);
}
#define MG_REQ_PATH mg_req
#define MG_REP_PATH mg_rep
#define MG_FB_PATH mg_fb
#define MG_FB_NEW_PATH mg_fb_new
#else
#define MG_REQ_PATH MG_REQ
#define MG_REP_PATH MG_REP
#define MG_FB_PATH MG_FB
#define MG_FB_NEW_PATH MG_FB ".new"
#endif

/* ---- manifest -------------------------------------------------------------------------------------------------- */
struct spec {
    char name[96], base[64];
    struct rwa_constant c[96];
    unsigned nc;
    void *bc;
    size_t bcsize;
};
#if TARGET_ALTRA
#define MAX_PIPES 2048
#else
#define MAX_PIPES 256
#endif
static struct spec specs[MAX_PIPES];
static unsigned nspecs;

struct pipe_ent {
    char label[160];
    struct spec *v, *fs;
    struct rwa_render_shape shape;
};
static struct pipe_ent pipes[MAX_PIPES];
static unsigned npipes;

enum pipeline_state { PIPE_QUEUED, PIPE_BUILDING, PIPE_READY };

struct rcache {
    const struct pipe_ent *pipeline;
    unsigned fmt;
    enum pipeline_state state;
    int requested, warm;
    struct rwa_render *r;
    struct rwa_render_info info;
    struct rwa_texture_decl td[16]; /* the fragment stage's textures, as the module declares them */
    unsigned ntd;
    char why[600];
};
static struct rcache rcaches[2 * MAX_PIPES];
static unsigned nrcache, nwarm;
static pthread_mutex_t pipeline_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pipeline_work = PTHREAD_COND_INITIALIZER;
#if TARGET_ALTRA
static pthread_cond_t pipeline_done = PTHREAD_COND_INITIALIZER;
#endif

/* RWA takes this lock during the Gallium phase of creation. AIR translation can run beside drawing. */
static pthread_mutex_t pipe_lock = PTHREAD_MUTEX_INITIALIZER;
static void pipe_enter(void) {
    pthread_mutex_lock(&pipe_lock);
}
static void pipe_leave(void) {
    pthread_mutex_unlock(&pipe_lock);
}

static unsigned hexval(const char *h, uint8_t *out) {
    unsigned n = (unsigned)strlen(h) / 2;
    if (n > 32) n = 32;
    for (unsigned i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
    return n;
}

static struct spec *find_spec(const char *name) {
    for (unsigned i = 0; i < nspecs; i++)
        if (!strcmp(specs[i].name, name)) return &specs[i];
    return NULL;
}

#if TARGET_ALTRA
static struct air_metallib library[4];
static unsigned nlibrary;
static int pipe_log = -1; /* every MG_PIPE payload seen, so the next start can build them ahead */

/* "name: fc_x; type: MTLDataTypeUChar4; value: (1, 2)" or "index: 3; ...", one per constant */
static void describe_constants(struct spec *s, const char *p, const char *end) {
    void *ctx = ralloc_context(NULL);
    const char **names;
    unsigned *index, n = air_module_constant_names(ctx, s->bc, s->bcsize, &names, &index);
    while (p < end && s->nc < sizeof s->c / sizeof *s->c) {
        char key[96], type[32], values[200];
        const char *q = memchr(p, '"', (size_t)(end - p));
        if (!q) break;
        p = q + 1;
        unsigned ix = ~0u;
        if (sscanf(p, "name: %95[^;]; type: MTLDataType%31[^;]; value: (%199[^)])", key, type, values) == 3) {
            for (unsigned i = 0; i < n; i++)
                if (names[i] && !strcmp(names[i], key)) ix = index[i];
        } else if (sscanf(p, "index: %u; type: MTLDataType%31[^;]; value: (%199[^)])", &ix, type, values) != 3)
            continue;
        if (ix == ~0u) continue; /* a constant this function does not have */
        struct rwa_constant *c = &s->c[s->nc];
        unsigned size = !strncmp(type, "Bool", 4) || strstr(type, "Char") ? 1 : strstr(type, "Short") || !strncmp(type, "Half", 4) ? 2 : 4;
        memset(c, 0, sizeof *c);
        c->index = ix;
        for (char *v = strtok(values, ", "); v && c->size + size <= 16; v = strtok(NULL, ", ")) {
            union { int i; float f; __fp16 h; } u = {.i = (int)strtol(v, NULL, 0)};
            if (!strncmp(type, "Float", 5)) u.f = strtof(v, NULL);
            if (!strncmp(type, "Half", 4)) u.h = (__fp16)strtof(v, NULL);
            memcpy(c->bytes + c->size, &u, size);
            c->size += size;
        }
        s->nc++;
    }
    ralloc_free(ctx);
}

static struct spec *describe_stage(const char *p, const char *end) {
    struct spec *s = &specs[nspecs];
    if (nspecs == MAX_PIPES) return NULL;
    memset(s, 0, sizeof *s);
    if (sscanf(p, "stage %*c %95s %63s", s->name, s->base) != 2) return NULL;
    for (unsigned k = 0; k < nlibrary; k++)
        for (unsigned i = 0; i < library[k].num_functions; i++) {
            const struct air_metallib_function *f = &library[k].functions[i];
            if (!f->name || strcmp(f->name, s->base)) continue;
            s->bcsize = f->bitcode_size;
            s->bc = malloc(s->bcsize); /* constants are registered by address, so each needs its own copy */
            memcpy(s->bc, f->bitcode, s->bcsize);
            describe_constants(s, p, end);
            rwa_constants_register(s->bc, s->bcsize, s->c, s->nc);
            nspecs++;
            return s;
        }
    printf("no function %s in the library\n", s->base);
    return NULL;
}

static struct kernel {
    struct spec *s;
    struct rwa_compute *c;
    struct rwa_compute_info info;
    int tried;
} kernels[256];
static unsigned nkernels;

static struct kernel *find_kernel(const char *name) {
    for (unsigned i = 0; i < nkernels; i++)
        if (!strcmp(kernels[i].s->name, name)) return &kernels[i];
    return NULL;
}

static int describe_kernel(const char *t) {
    char name[96];
    if (sscanf(t, "stage k %95s", name) != 1 || find_kernel(name) || nkernels == 256) return 0;
    struct spec *s = describe_stage(t, t + strlen(t));
    if (!s) return 0;
    kernels[nkernels++].s = s;
    return 1;
}

static const struct pipe_ent *find_pipeline(const char *label);
/* One MG_PIPE payload, NUL-terminated. Returns 1 if it is new. */
static int describe_pipeline(const char *t) {
    if (!strncmp(t, "stage k ", 8)) return describe_kernel(t);
    const char *f = strstr(t, "\nstage f "), *l = f ? strstr(f + 1, "\nlabel ") : NULL;
    char label[160];
    if (!l || npipes == MAX_PIPES || sscanf(l, "\nlabel %159s", label) != 1) return 0;
    if (find_pipeline(label)) return 0;
    struct pipe_ent e;
    memset(&e, 0, sizeof e);
    snprintf(e.label, sizeof e.label, "%s", label);
    e.v = describe_stage(t, f);
    e.fs = e.v ? describe_stage(f + 1, l) : NULL;
    if (!e.fs) return 0;
    struct rwa_render_shape *sh = &e.shape;
    sh->sample_count = 1;
    for (const char *p = l + 1; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        unsigned i, v[9];
        if (sscanf(p, "color %u fmt=%u blend=%u op=%u aop=%u srgb=%u drgb=%u salpha=%u dalpha=%u mask=%u", &i, v, v + 1,
                   v + 2, v + 3, v + 4, v + 5, v + 6, v + 7, v + 8) == 10 && i == 0) {
            sh->color_format[0] = v[0];
            sh->color_count = sh->color_blend_count = 1;
            sh->color_blend[0] = (struct rwa_color_blend){.blending_enabled = v[1],
                                                          .rgb_blend_operation = v[2],
                                                          .alpha_blend_operation = v[3],
                                                          .source_rgb_blend_factor = v[4],
                                                          .destination_rgb_blend_factor = v[5],
                                                          .source_alpha_blend_factor = v[6],
                                                          .destination_alpha_blend_factor = v[7],
                                                          .write_mask = v[8]};
        } else if (sscanf(p, "attr %u fmt=%u off=%u buf=%u", &i, v, v + 1, v + 2) == 4 && i < RWA_MAX_VERTEX_ATTRIBUTES &&
                   v[2] < RWA_MAX_VERTEX_BUFFERS) {
            sh->vertex_attribute[i] = (struct rwa_vertex_attribute){.format = v[0], .offset = v[1], .buffer_index = v[2]};
        } else if (sscanf(p, "layout %u stride=%u step=%u rate=%u", &i, v, v + 1, v + 2) == 4 && i < RWA_MAX_VERTEX_BUFFERS) {
            sh->vertex_layout[i] = (struct rwa_vertex_layout){.stride = v[0], .step_function = v[1], .step_rate = v[2]};
        }
    }
    pipes[npipes++] = e;
    return 1;
}

static void on_pipe(const uint8_t *bytes, uint32_t len) {
    static char t[60001];
    memcpy(t, bytes, len);
    t[len] = 0;
    if (describe_pipeline(t) && pipe_log >= 0) {
        struct iovec v[2] = {{&len, sizeof len}, {t, len}};
        if (writev(pipe_log, v, 2) < 0) perror("pipeline log");
    }
}

static void read_pipe_log(int fd) {
    static char t[65537];
    uint32_t len;
    while (read(fd, &len, sizeof len) == sizeof len && len < sizeof t && read(fd, t, len) == (ssize_t)len) {
        t[len] = 0;
        describe_pipeline(t);
    }
}

/* Reads what earlier runs logged and keeps the file open to add to it. One we may only read (installed by root) gives
 * the first pipelines, and ours go to a second file beside the shader cache. */
static int load_pipe_log(const char *path) {
    pipe_log = open(path, O_RDWR | O_CREAT | O_APPEND, 0644);
    if (pipe_log < 0 && errno == EACCES) {
        const int fd = open(path, O_RDONLY);
        const char *dir = getenv("MESA_SHADER_CACHE_DIR");
        char own[1024];
        if (fd < 0) {
            perror(path);
            return -1;
        }
        read_pipe_log(fd);
        close(fd);
        snprintf(own, sizeof own, "%s/pipelines.bin", dir ? dir : ".");
        pipe_log = open(own, O_RDWR | O_CREAT | O_APPEND, 0644);
        if (pipe_log < 0) printf("%s: %s; new pipelines are not kept\n", own, strerror(errno));
    } else if (pipe_log < 0) {
        perror(path);
        return -1;
    }
    if (pipe_log >= 0) read_pipe_log(pipe_log);
    printf("pipelines from earlier runs: %u\n", npipes);
    return 0;
}
#endif

static int load_manifest(const char *libpath, const char *manifest) {
    int fd = open(libpath, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        perror(libpath);
        return -1;
    }
    void *data = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        perror("mmap");
        return -1;
    }
    void *ctx = ralloc_context(NULL);
    struct air_metallib lib;
    const char *err = NULL;
    if (!air_metallib_parse(ctx, data, (size_t)st.st_size, &lib, &err)) {
        printf("metallib: %s\n", err ? err : "?");
        return -1;
    }
#if TARGET_ALTRA
    if (nlibrary < sizeof library / sizeof *library) library[nlibrary++] = lib;
    if (!manifest) return 0;
    const char *dot = strrchr(manifest, '.');
    if (!dot || strcmp(dot, ".txt")) return load_pipe_log(manifest);
#endif
    FILE *f = fopen(manifest, "r");
    if (!f) {
        perror(manifest);
        return -1;
    }
    static char line[8192];
    while (fgets(line, sizeof line, f)) {
#if TARGET_ALTRA
        char *tok[128]; /* macOS 27.2's uber shader has 60 constants; a dropped one draws wrong, silently */
#else
        char *tok[48];
#endif
        unsigned nt = 0;
        for (char *p = strtok(line, " \r\n"); p && nt < sizeof tok / sizeof *tok; p = strtok(NULL, " \r\n"))
            tok[nt++] = p;
        if (!nt) continue;
        if (tok[0][0] == 'S' && nt >= 3 && nspecs < MAX_PIPES) {
            struct spec *s = &specs[nspecs++];
            snprintf(s->name, sizeof s->name, "%s", tok[1]);
            snprintf(s->base, sizeof s->base, "%s", tok[2]);
            for (unsigned i = 3; i < nt && s->nc < 96; i++) {
                char *eq = strchr(tok[i], '=');
                if (!eq) continue;
                *eq = 0;
                s->c[s->nc].index = (unsigned)atoi(tok[i]);
                s->c[s->nc].size = hexval(eq + 1, s->c[s->nc].bytes);
                s->nc++;
            }
            const struct air_metallib_function *fn = NULL;
            for (unsigned i = 0; i < lib.num_functions; i++)
                if (lib.functions[i].name && !strcmp(lib.functions[i].name, s->base)) fn = &lib.functions[i];
            if (fn) {
                s->bcsize = fn->bitcode_size;
                s->bc = malloc(s->bcsize);
                memcpy(s->bc, fn->bitcode, s->bcsize);
                rwa_constants_register(s->bc, s->bcsize, s->c, s->nc);
            }
        } else if (tok[0][0] == 'P' && nt >= 5 && npipes < MAX_PIPES) {
            struct spec *v = find_spec(tok[2]), *fs = find_spec(tok[3]);
            if (!v || !fs || !v->bc || !fs->bc) continue;
            struct pipe_ent *pe = &pipes[npipes++];
            memset(pe, 0, sizeof *pe);
            snprintf(pe->label, sizeof pe->label, "%s", tok[1]);
            pe->v = v;
            pe->fs = fs;
            struct rwa_render_shape *shape = &pe->shape;
            shape->color_format[0] = (unsigned)atoi(tok[4]);
            shape->color_count = 1;
            shape->sample_count = 1;
            if (nt >= 12 && atoi(tok[5])) {
                shape->color_blend_count = 1;
                shape->color_blend[0] =
                    (struct rwa_color_blend){.blending_enabled = 1,
                                             .rgb_blend_operation = (unsigned)atoi(tok[6]),
                                             .alpha_blend_operation = (unsigned)atoi(tok[6]),
                                             .source_rgb_blend_factor = (unsigned)atoi(tok[7]),
                                             .destination_rgb_blend_factor = (unsigned)atoi(tok[8]),
                                             .source_alpha_blend_factor = (unsigned)atoi(tok[9]),
                                             .destination_alpha_blend_factor = (unsigned)atoi(tok[10]),
                                             .write_mask = (unsigned)atoi(tok[11])};
            }
            for (unsigned i = 12; i < nt; i++) {
                unsigned a, b, c, d;
                if (tok[i][0] == 'a' && sscanf(tok[i] + 1, "%u:%u:%u:%u", &a, &b, &c, &d) == 4 &&
                    a < RWA_MAX_VERTEX_ATTRIBUTES && d < RWA_MAX_VERTEX_BUFFERS)
                    shape->vertex_attribute[a] =
                        (struct rwa_vertex_attribute){.format = b, .offset = c, .buffer_index = d};
                else if (tok[i][0] == 'l' && sscanf(tok[i] + 1, "%u:%u:%u:%u", &a, &b, &c, &d) == 4 &&
                         a < RWA_MAX_VERTEX_BUFFERS)
                    shape->vertex_layout[a] =
                        (struct rwa_vertex_layout){.stride = b, .step_function = c, .step_rate = d};
            }
        }
    }
    fclose(f);
    printf("manifest: %u specs, %u pipelines\n", nspecs, npipes);
    return 0;
}

/* ---- device state ----------------------------------------------------------------------------------------------- */
static struct rwa_device *dev;

struct tex {
    uint64_t id;
    struct rwa_texture *t;
    unsigned w, h, fmt, bpp;
#if TARGET_ALTRA
    unsigned mips;
#endif
    uint32_t sw; /* the swizzle that its reads have; an MG_TEX's is in the texels */
    int rt;
    unsigned next; /* 1 + the next one in its bucket */
    uint64_t last_use;
    unsigned dx0, dy0, dx1, dy1;
};
static void dirty_full(struct tex *t) {
    t->dx0 = 0;
    t->dy0 = 0;
    t->dx1 = t->w;
    t->dy1 = t->h;
}
static void dirty_add(struct tex *t, long x, long y, long w, long h) {
    long x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (long)t->w) x1 = t->w;
    if (y1 > (long)t->h) y1 = t->h;
    if (x1 <= x || y1 <= y) return;
    if (t->dx1 <= t->dx0 || t->dy1 <= t->dy0) {
        t->dx0 = (unsigned)x;
        t->dy0 = (unsigned)y;
        t->dx1 = (unsigned)x1;
        t->dy1 = (unsigned)y1;
        return;
    }
    if ((unsigned)x < t->dx0) t->dx0 = (unsigned)x;
    if ((unsigned)y < t->dy0) t->dy0 = (unsigned)y;
    if ((unsigned)x1 > t->dx1) t->dx1 = (unsigned)x1;
    if ((unsigned)y1 > t->dy1) t->dy1 = (unsigned)y1;
}
/* A texture stays until the client releases it. Core Animation keeps many small ones: a desktop with a few windows passed
 * 1024 (52 MB). The buckets hold 1 + an index in texs[]. */
#define MAX_TEXS 16384u
#define TEX_BUCKETS 4096u
static struct tex texs[MAX_TEXS];
static unsigned ntex, tex_bucket[TEX_BUCKETS];
static uint64_t frame_no;
static uint32_t client_caps;
static uint64_t textures_released;
static int dirty_since_finish;
static int inflight; /* a published frame may still be on the GPU, though nothing new was recorded (WINDFALL_MIRROR) */

static unsigned *tex_head(uint64_t id) {
    return &tex_bucket[id * 0x9e3779b97f4a7c15ull >> 52]; /* 12 bits: TEX_BUCKETS */
}
static struct tex *tex_add(uint64_t id) {
    struct tex *e = &texs[ntex++];
    memset(e, 0, sizeof *e);
    unsigned *head = tex_head(id);
    e->id = id;
    e->next = *head;
    *head = ntex;
    return e;
}
/* what points at texs[i] */
static unsigned *tex_link(unsigned i) {
    unsigned *l = tex_head(texs[i].id);
    while (*l != i + 1)
        l = &texs[*l - 1].next;
    return l;
}
/* takes e out of the table; the last one moves to its place */
static void tex_remove(struct tex *e) {
    const unsigned i = (unsigned)(e - texs), last = ntex - 1;
    *tex_link(i) = e->next;
    if (i != last) {
        *tex_link(last) = i + 1;
        *e = texs[last];
    }
    ntex--;
}

static struct tex *tex_find(uint64_t id) {
    for (unsigned i = *tex_head(id); i; i = texs[i - 1].next)
        if (texs[i - 1].id == id) return &texs[i - 1];
#if TARGET_ALTRA
    if (id & MG_LEVELS) { /* a level not used before */
        char why[200];
        struct tex *of = tex_find(id & ~(uint64_t)MG_LEVELS);
        struct rwa_texture *v = of && ntex < MAX_TEXS ? rwa_texture_view_level(of->t, id & MG_LEVELS, why, sizeof why) : NULL;
        if (!v) return NULL;
        struct tex *e = tex_add(id);
        const unsigned next = e->next;
        *e = *of;
        e->id = id;
        e->next = next;
        e->t = v;
        e->w = of->w >> (id & MG_LEVELS) ? of->w >> (id & MG_LEVELS) : 1;
        e->h = of->h >> (id & MG_LEVELS) ? of->h >> (id & MG_LEVELS) : 1;
        e->mips = 1;
        e->dx0 = e->dy0 = e->dx1 = e->dy1 = 0;
        return e;
    }
#endif
    return NULL;
}

static unsigned fmt_bpp(unsigned fmt) {
    switch (fmt) {
    case 1:
    case 10:
        return 1;
    case 30:
        return 2;
#if TARGET_ALTRA
    case 20:
    case 25:
        return 2;
    case 105:
    case 110:
        return 8;
    case 125:
        return 16;
#endif
    case 115:
        return 8;
    default:
        return 4;
    }
}

/* what the GPU keeps a texture of the client's format as */
static unsigned store_fmt(unsigned fmt) { return malum_xr(fmt) ? 115 : fmt; }

/* The client's bytes for an extended-range texture as half floats, malloc'd; NULL when they are too few. */
static uint8_t *xr_upload(const uint8_t *bytes, size_t len, unsigned fmt, unsigned w, unsigned h, unsigned pitch) {
    const size_t row = (size_t)w * malum_xr_bpp(fmt);
    if (!w || !h || pitch < row || (size_t)pitch * (h - 1) + row > len) return NULL;
    uint16_t *px = malloc((size_t)w * h * 8);
    if (px) malum_xr_to_half(px, (size_t)w * 8, bytes, pitch, fmt, w, h);
    return (uint8_t *)px;
}

static void finish(void) {
    char why[300] = "";
    if ((dirty_since_finish || inflight) && rwa_finish(dev, why, sizeof why)) printf("finish: %s\n", why);
    dirty_since_finish = inflight = 0;
}

static void tex_drop(struct tex *e) {
    /* the driver keeps its memory until the fence of what was submitted. WindowServer lets go of about 18 a frame: no wait for each */
#if TARGET_ALTRA
    if (dirty_since_finish) rwa_flush(dev), dirty_since_finish = 0, inflight = 1;
#else
    if (dirty_since_finish) finish();
#endif
    rwa_texture_destroy(e->t);
#if TARGET_ALTRA
    const uint64_t id = e->id;
    const unsigned mips = id & MG_LEVELS ? 1 : e->mips;
#endif
    tex_remove(e);
#if TARGET_ALTRA
    for (unsigned lv = 1; lv < mips; lv++) /* and its levels */
        for (unsigned i = *tex_head(id | lv); i; i = texs[i - 1].next)
            if (texs[i - 1].id == (id | lv)) {
                rwa_texture_destroy(texs[i - 1].t);
                tex_remove(&texs[i - 1]);
                break;
            }
#endif
}

#if TARGET_ALTRA
static unsigned want_mips = 1; /* for the next tex_make() */
#endif
static struct tex *tex_make(uint64_t id, unsigned w, unsigned h, unsigned fmt, int rt, char *why, size_t ws) {
    if (ntex >= MAX_TEXS) {
        snprintf(why, ws, "texture table full");
        return NULL;
    }
    struct rwa_texture_shape sh = {
        .pixel_format = store_fmt(fmt),
        .type = 2,
        .width = w,
        .height = h,
        .depth = 1,
        .array_length = 1,
        .mip_levels = 1,
        .sample_count = 1,
        .usage = 1 | 4}; /* read + render target: a texture CoreAnimation sent may be drawn into later */
#if TARGET_ALTRA
    sh.mip_levels = want_mips;
    sh.usage |= 2; /* and kernels write */
#endif
    struct rwa_texture *t = rwa_texture_create(dev, &sh, why, ws);
#if TARGET_ALTRA
    if (!t) { /* no kernel can write some formats, such as BGR10A2Unorm on Zink over NVK, but shaders read them */
        sh.usage &= ~2u;
        t = rwa_texture_create(dev, &sh, why, ws);
    }
#endif
    if (!t) return NULL;
    struct tex *e = tex_add(id);
    e->t = t;
    e->w = w;
    e->h = h;
    e->fmt = fmt;
#if TARGET_ALTRA
    e->mips = want_mips;
#endif
    e->bpp = fmt_bpp(store_fmt(fmt));
    e->rt = rt;
    e->last_use = frame_no;
    return e;
}

static uint64_t tex_bytes(void) {
    uint64_t n = 0;
    for (unsigned i = 0; i < ntex; i++)
        n += (uint64_t)texs[i].w * texs[i].h * texs[i].bpp;
    return n;
}

static void evict(void) {
    const uint64_t limit = 700ull << 20, target = 500ull << 20;
    /* Legacy clients never send releases. A negotiated client retains texture
     * IDs across presents, including render targets reused by later passes. */
    if ((client_caps & MG_CAP_TEX_RELEASE) || tex_bytes() < limit) return;
    while (tex_bytes() > target) {
        struct tex *old = NULL;
        for (unsigned i = 0; i < ntex; i++)
            if (texs[i].last_use + 2 < frame_no && (!old || texs[i].last_use < old->last_use)) old = &texs[i];
        if (!old) break;
        tex_drop(old);
    }
}

/* ---- upload pool: one ring of big buffers per frame, so a draw does not make a buffer object per argument --------------- */
struct pool_buf {
    struct rwa_buffer *b;
    size_t cap, used;
#ifdef WINDFALL_MIRROR
    int open;     /* the frame being drawn uses it */
    uint64_t seq; /* the fence of the last published frame that did */
#endif
};
#define POOL_MAX 256 /* buffers one frame can fill: 256 MiB at the smaller POOL_BUF */
static struct pool_buf pool[POOL_MAX];
static unsigned npool;
static struct rwa_buffer *oversize[POOL_MAX];
static unsigned noversize;
#ifdef WINDFALL_MIRROR
#define POOL_BUF (1u << 20) /* small: on a host without snooping, every buffer a submission uses is flushed whole */
uint64_t ac_windfall_submitted(void); /* these three: ac_windfall_drm.c */
bool ac_windfall_wait(uint64_t seq);
bool ac_windfall_done(uint64_t seq);

/* A buffer whose frames the GPU has finished, emptied; or, when `wait`, the one that will be first. -1: none. */
static int pool_reclaim(int wait) {
    int oldest = -1;
    for (unsigned i = 0; i < npool; i++)
        if (!pool[i].open && pool[i].used && (oldest < 0 || pool[i].seq < pool[oldest].seq)) oldest = (int)i;
    if (oldest < 0 || !(ac_windfall_done(pool[oldest].seq) || (wait && ac_windfall_wait(pool[oldest].seq)))) return -1;
    pool[oldest].used = 0;
    return oldest;
}
#else
#define POOL_BUF (4u << 20)
#endif

static int pool_alloc(const void *bytes, size_t len, struct rwa_buffer **out, size_t *off) {
    char why[300] = "";
    if (!len) return -1;
    size_t need = (len + 255) & ~(size_t)255;
#if TARGET_ALTRA
    if (need + MG_TABLE_MAX > POOL_BUF) {
        need += MG_TABLE_MAX;
#else
    if (need > POOL_BUF) {
#endif
        if (noversize >= POOL_MAX) return -1;
        struct rwa_buffer *b = rwa_buffer_create(dev, need, why, sizeof why);
        if (!b) return -1;
        memcpy(rwa_buffer_map(b), bytes, len);
        oversize[noversize++] = b;
        *out = b;
        *off = 0;
        return 0;
    }
    for (unsigned i = 0; i <= npool; i++) {
#ifdef WINDFALL_MIRROR
        int r = -1;
        if (i == npool && (r = pool_reclaim(0)) >= 0) i = (unsigned)r;
#endif
        if (i == npool) {
            struct rwa_buffer *b = npool < POOL_MAX ? rwa_buffer_create(dev, POOL_BUF, why, sizeof why) : NULL;
#ifdef WINDFALL_MIRROR
            if (!b && (r = pool_reclaim(1)) >= 0) { /* no memory for another: wait for a frame */
                i = (unsigned)r - 1;
                continue;
            }
#endif
            if (!b) return -1;
            pool[npool].b = b;
            pool[npool].cap = POOL_BUF;
            pool[npool].used = 0;
            npool++;
        }
#if TARGET_ALTRA
        /* a shader may declare more than was sent; the library refuses a draw whose buffer ends before that */
        if (pool[i].used + need + MG_TABLE_MAX <= pool[i].cap) {
#else
        if (pool[i].used + need <= pool[i].cap) {
#endif
            memcpy((uint8_t *)rwa_buffer_map(pool[i].b) + pool[i].used, bytes, len);
            *out = pool[i].b;
            *off = pool[i].used;
            pool[i].used += need;
#ifdef WINDFALL_MIRROR
            pool[i].open = 1;
#endif
            return 0;
        }
    }
    return -1;
}

/* the GPU is idle: every buffer is free again */
static void pool_reset(void) {
    for (unsigned i = 0; i < npool; i++) {
        pool[i].used = 0;
#ifdef WINDFALL_MIRROR
        pool[i].open = 0;
#endif
    }
    for (unsigned i = 0; i < noversize; i++)
        rwa_buffer_destroy(oversize[i]);
    noversize = 0;
}

#ifdef WINDFALL_MIRROR
/* the frame's uploads belong to the GPU until fence seq */
static void pool_retire(uint64_t seq) {
    for (unsigned i = 0; i < npool; i++)
        if (pool[i].open) pool[i].open = 0, pool[i].seq = seq;
    for (unsigned i = 0; i < noversize; i++)
        rwa_buffer_destroy(oversize[i]); /* the driver keeps the memory until its last submission is done */
    noversize = 0;
}
#endif

/* ---- draw accounting --------------------------------------------------------------------------------------------- */
static unsigned n_draws, n_ok, n_refused;
#if TARGET_ALTRA
static unsigned long long all_refused; /* a refused draw stays missing on screen */
#endif
static int logged_drawn;
static char sentences[32][220];
static unsigned sentence_n[32], nsent;

#if TARGET_ALTRA
/* MALUM_GPU_TRACE=ID (hex, as dump file names): logs each pass, upload, draw, dispatch and copy that writes or reads
 * that texture, and what each draw into it left there, to find the one two renderers disagree on. Draws are tagged with
 * the presents so far: a dump at present N shows the draws tagged N-1. A debugging switch. */
static int traced(uint64_t id) {
    static int init;
    static uint64_t want;
    if (!init) {
        const char *e = getenv("MALUM_GPU_TRACE");
        want = e ? strtoull(e, NULL, 16) : 0;
        init = 1;
    }
    return want && id && (id & ~(uint64_t)MG_LEVELS) == (want & ~(uint64_t)MG_LEVELS);
}
#endif

static void note(const char *label, const char *why) {
    char key[220];
    snprintf(key, sizeof key, "%.60s: %.150s", label, why);
    for (unsigned i = 0; i < nsent; i++)
        if (!strcmp(sentences[i], key)) {
            sentence_n[i]++;
            return;
        }
    if (nsent < 32) {
        snprintf(sentences[nsent], sizeof sentences[0], "%s", key);
        sentence_n[nsent++] = 1;
        printf("refusal: %s\n", key);
    }
}

/* ---- texture swizzle baked into the texels (the library has none) --------------------------------------------------- */
static unsigned char *bake_swizzle(const unsigned char *src, unsigned fmt, unsigned w, unsigned h,
                                   unsigned pitch, unsigned sw) {
    unsigned bpp = fmt == 1 || fmt == 10 ? 1 : fmt == 30 ? 2 : (fmt == 70 || fmt == 80) ? 4 : 0;
    if (!bpp) return NULL;
    unsigned char *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            const unsigned char *p = src + (size_t)y * pitch + (size_t)x * bpp;
            unsigned char c[6] = {0, 255, 0, 0, 0, 255};
            if (fmt == 1)
                c[5] = p[0];
            else if (fmt == 10)
                c[2] = p[0];
            else if (fmt == 30) {
                c[2] = p[0];
                c[3] = p[1];
            } else if (fmt == 70) {
                c[2] = p[0];
                c[3] = p[1];
                c[4] = p[2];
                c[5] = p[3];
            } else {
                c[2] = p[2];
                c[3] = p[1];
                c[4] = p[0];
                c[5] = p[3];
            }
            unsigned char *o = out + ((size_t)y * w + x) * 4;
            for (int k = 0; k < 4; k++) {
                unsigned code = (sw >> (8 * k)) & 0xff;
                o[k] = c[code > 5 ? 2 + k : code];
            }
        }
    return out;
}

/* ---- messages ----------------------------------------------------------------------------------------------------- */
static void on_pass(const struct mg_pass *m, const uint8_t *init) {
    char why[600] = "";
#if TARGET_ALTRA
    /* serve() holds the pipe lock; the last pass starts on the GPU now, not at present. MALUM_GPU_FLUSH_DRAWS: only after so
     * many draws. On the Pi 5 each submission also cleans the CPU's caches of all the host memory that it uses. */
    static int least = -1;
    static unsigned since;
    if (least < 0) least = getenv("MALUM_GPU_SYNC") ? 1 << 30 : getenv("MALUM_GPU_FLUSH_DRAWS") ? atoi(getenv("MALUM_GPU_FLUSH_DRAWS")) : 0;
    if (since > n_draws) since = 0; /* counted for each present */
    if (dirty_since_finish && n_draws - since >= (unsigned)least) rwa_flush(dev), since = n_draws;
#endif
    struct tex *e = tex_find(m->id);
    int fresh = 0;
    if (traced(m->id))
        printf("trace #%llu pass: %llx %ux%u fmt %u load %u clear %g,%g,%g,%g%s\n", (unsigned long long)frame_no,
               (unsigned long long)m->id, m->w, m->h, m->fmt, m->load, m->clear[0], m->clear[1], m->clear[2],
               m->clear[3], e ? "" : " (new)");
#if TARGET_ALTRA
    unsigned mips = m->pad && m->pad <= MG_LEVELS ? m->pad : 1;
    if (!e && m->id & MG_LEVELS) return; /* a level of a texture that is not here */
    if (e && e->mips < mips && !(m->id & MG_LEVELS)) {
        tex_drop(e);
        e = NULL;
    }
#endif
    if (e && (e->w != m->w || e->h != m->h || e->fmt != m->fmt)) {
        tex_drop(e);
        e = NULL;
    }
    if (!e) {
#if TARGET_ALTRA
        want_mips = mips;
#endif
        e = tex_make(m->id, m->w, m->h, m->fmt, 1, why, sizeof why);
#if TARGET_ALTRA
        want_mips = 1;
#endif
        fresh = 1;
        if (!e) {
            printf("pass target %ux%u fmt %u: %s\n", m->w, m->h, m->fmt, why);
            return;
        }
    }
    e->rt = 1;
    e->last_use = frame_no;
    if (fresh || m->load != 1) dirty_full(e);
    struct rwa_texture *const col[1] = {e->t};
    float c4[1][4] = {{m->clear[0], m->clear[1], m->clear[2], m->clear[3]}};
    uint8_t *half = NULL;
    if (m->load == 2 || (fresh && !(m->load == 1 && m->init_len))) {
        if (m->load != 2) memset(c4, 0, sizeof c4);
        if (malum_xr_opaque(m->fmt)) c4[0][3] = 1;
        if (rwa_clear_pass(col, 1, 1, c4, NULL, NULL, NULL, why, sizeof why)) printf("pass clear: %s\n", why);
        dirty_since_finish = 1;
    } else if (init && m->init_len >= (size_t)m->pitch * m->h) {
        unsigned o3[3] = {0, 0, 0}, s3[3] = {m->w, m->h, 1}, pitch = m->pitch;
        if (malum_xr(m->fmt)) {
            init = half = xr_upload(init, m->init_len, m->fmt, m->w, m->h, pitch);
            pitch = m->w * 8;
        }
        if (!init)
            printf("pass init: %u bytes for %ux%u fmt %u\n", m->init_len, m->w, m->h, m->fmt);
        else if (rwa_texture_write(e->t, 0, 0, o3, s3, init, pitch, why, sizeof why))
            printf("pass init: %s\n", why);
        free(half);
    }
}

static void on_tex(const struct mg_tex *m, const uint8_t *bytes) {
    char why[600] = "";
    if (traced(m->id))
        printf("trace #%llu texture: %llx %ux%u fmt %u sw %#x\n", (unsigned long long)frame_no, (unsigned long long)m->id,
               m->w, m->h, m->fmt, m->sw);
    unsigned fmt = m->fmt, pitch = m->pitch;
    unsigned char *baked = NULL;
    const uint8_t *src = bytes;
    if (m->sw && m->sw != 0x05040302u) {
        baked = bake_swizzle(bytes, m->fmt, m->w, m->h, m->pitch, m->sw);
        if (baked) {
            src = baked;
            fmt = 70;
            pitch = m->w * 4;
        }
    }
    if (malum_xr(fmt)) {
        src = baked = xr_upload(bytes, m->len, fmt, m->w, m->h, pitch);
        pitch = m->w * 8;
        if (!src) {
            note("texture create", "too few bytes for its extended-range format");
            return;
        }
    }
    struct tex *e = tex_find(m->id);
    if (e && (e->w != m->w || e->h != m->h || e->fmt != fmt || e->rt || e->sw)) {
        tex_drop(e);
        e = NULL;
    }
    if (e) finish(); /* queued draws must not see the new contents */
    if (!e) {
        evict();
        e = tex_make(m->id, m->w, m->h, fmt, 0, why, sizeof why);
    }
    if (!e) {
        note("texture create", why);
        free(baked);
        return;
    }
    e->last_use = frame_no;
    unsigned o3[3] = {0, 0, 0}, s3[3] = {m->w, m->h, 1};
    if (rwa_texture_write(e->t, 0, 0, o3, s3, src, pitch, why, sizeof why)) note("texture write", why);
    free(baked);
}

#if TARGET_ALTRA && (defined(GALLIUM_RADEONSI) || defined(WINDFALL_NVK))
#define DESK_VIDEO MG_CAP_VIDEO
/* as on_tex, but the card makes RGB of it, in the order of the draws: nothing has to wait */
static void on_video(const struct mg_video *m, const uint8_t *bytes, size_t len) {
    char why[600] = "";
    struct tex *e = tex_find(m->id);
    if (e && (e->w != m->w || e->h != m->h || e->fmt != 70 || e->rt || e->sw)) {
        tex_drop(e);
        e = NULL;
    }
    if (!e) {
        evict();
        e = tex_make(m->id, m->w, m->h, 70, 0, why, sizeof why);
    }
    if (!e) {
        note("video texture create", why);
        return;
    }
    e->last_use = frame_no;
    const struct rwa_video how = {.width = m->w, .height = m->h, .luma_pitch = m->ypitch, .chroma_at = m->ypitch * m->h,
                                  .chroma_pitch = m->cpitch, .luma_scale = m->scale, .luma_zero = m->zero, .red = m->red,
                                  .green_cb = m->green_cb, .green_cr = m->green_cr, .blue = m->blue};
    if (rwa_texture_video(e->t, &how, bytes, len, why, sizeof why)) note("video", why);
    dirty_since_finish = 1;
}
#else
#define DESK_VIDEO 0u /* the CPU's renderer is built without air-video.patch */
#endif

#if TARGET_ALTRA && (defined(GALLIUM_RADEONSI) && defined(WINDFALL_MIRROR) || defined(WINDFALL_NVK))
#define DESK_FRAMES 1
#include "malum_desk_frames.h"
#endif

#if TARGET_ALTRA && defined(WINDFALL_NVK)
#include "windfall_ahead.h"
/* tested only where WindowServer's swaps say which buffer to show: there `serve` makes this file */
#define DESK_KEEP (access(WF_AHEAD_PATH, F_OK) ? 0u : MG_CAP_KEEP)
#else
#define DESK_KEEP 0u
#endif

static struct rwa_sampler *dflt_sampler(void) {
    static struct rwa_sampler *s;
    if (!s) {
        char why[300] = "";
        struct rwa_sampler_state ss = {.address = {0, 0, 0},
                                       .min_filter = 1,
                                       .mag_filter = 1,
                                       .mip_filter = 0,
                                       .compare_function = 0,
                                       .max_anisotropy = 1,
                                       .normalized_coordinates = 1,
                                       .lod_min = 0,
                                       .lod_max = 1000};
        s = rwa_sampler_create(dev, &ss, why, sizeof why);
    }
    return s;
}

#if TARGET_ALTRA
/* the sampler for a MG_SAMPLER() value; WindowServer uses a handful */
static struct rwa_sampler *sampler_for(uint32_t v) {
    static struct {
        uint32_t v;
        struct rwa_sampler *s;
    } have[64];
    if (!v) return dflt_sampler();
    unsigned i = 0;
    while (i < 64 && have[i].v && have[i].v != v)
        i++;
    if (i == 64) return dflt_sampler();
    if (!have[i].v) {
        char why[300] = "";
        struct rwa_sampler_state ss = {.address = {v & 15, v >> 4 & 15, v >> 8 & 15},
                                       .min_filter = v >> 12 & 1,
                                       .mag_filter = v >> 13 & 1,
                                       .mip_filter = v >> 14 & 3,
                                       .max_anisotropy = 1,
                                       .normalized_coordinates = v >> 16 & 1,
                                       .lod_max = 1000};
        have[i].v = v;
        have[i].s = rwa_sampler_create(dev, &ss, why, sizeof why);
        if (!have[i].s) note("sampler create", why);
    }
    return have[i].s ? have[i].s : dflt_sampler();
}
#endif

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static const struct pipe_ent *find_pipeline(const char *label) {
    static unsigned short seen[1024]; /* 1 + the place of the last one with such a hash: asked for each draw, of hundreds */
    uint32_t h = 2166136261u;
    for (const char *c = label; *c; c++) h = (h ^ (unsigned char)*c) * 16777619u;
    unsigned short *at = &seen[(h ^ h >> 10 ^ h >> 20) & 1023];
    if (*at && *at <= npipes && !strcmp(pipes[*at - 1].label, label)) return &pipes[*at - 1];
    for (unsigned i = 0; i < npipes; i++)
        if (!strcmp(pipes[i].label, label)) return *at = (unsigned short)(i + 1), &pipes[i];
    return NULL;
}

/* The entries never move, and only the worker that took one writes its build results, before publishing PIPE_READY. */
static struct rcache *pipeline_slot(const struct pipe_ent *pipeline, unsigned fmt) {
    for (unsigned i = 0; i < nrcache; i++)
        if (rcaches[i].pipeline == pipeline && rcaches[i].fmt == fmt) return &rcaches[i];
    if (nrcache == sizeof rcaches / sizeof *rcaches) return NULL;
    struct rcache *rc = &rcaches[nrcache++];
    rc->pipeline = pipeline;
    rc->fmt = fmt;
    rc->state = PIPE_QUEUED;
    return rc;
}

static struct rcache *render_for(const struct pipe_ent *pipeline, unsigned fmt, const char **why) {
    pthread_mutex_lock(&pipeline_lock);
    struct rcache *rc = pipeline_slot(pipeline, fmt);
    if (!rc) {
        *why = "pipeline table full";
#if TARGET_ALTRA
    }
    /* WindowServer redraws only what changed, so a skipped draw would stay missing: wait for the build */
    while (rc && rc->state != PIPE_READY) {
        rc->requested = 1;
        pthread_cond_signal(&pipeline_work);
        pthread_cond_wait(&pipeline_done, &pipeline_lock);
    }
    if (!rc) {
#endif
    } else if (rc->state != PIPE_READY) {
        rc->requested = 1;
        pthread_cond_signal(&pipeline_work);
        *why = "pipeline build pending";
        rc = NULL;
    } else if (!rc->r) {
        *why = rc->why;
        rc = NULL;
    }
    pthread_mutex_unlock(&pipeline_lock);
    return rc;
}

#if TARGET_ALTRA
static void note_sizes(const char *label, const struct rwa_render *r);
#endif
static void build_pipeline(struct rcache *rc) {
    const struct pipe_ent *pe = rc->pipeline;
    const char *label = pe->label;
    struct rwa_render_shape shape = pe->shape;
    shape.color_format[0] = store_fmt(rc->fmt);
    if (malum_xr_opaque(rc->fmt)) { /* the stored alpha stays 1, which is what reading a format without one gives */
        if (!shape.color_blend_count) {
            shape.color_blend_count = 1;
            shape.color_blend[0] = (struct rwa_color_blend){.write_mask = 15};
        }
        shape.color_blend[0].write_mask &= ~1u; /* MTLColorWriteMaskAlpha */
    }
    double t0 = now_ms();
    rc->r = rwa_render_create(dev, pe->v->bc, pe->v->bcsize, pe->v->base, pe->fs->bc, pe->fs->bcsize,
                              pe->fs->base, &shape, &rc->info, rc->why, sizeof rc->why);
    double dt = now_ms() - t0;
    if (dt > 500) printf("pipeline %s fmt %u: %.0f ms\n", label, rc->fmt, dt);
    if (rc->r) {
#if TARGET_ALTRA
        note_sizes(label, rc->r);
#endif
        char w2[400] = "";
        if (rwa_render_textures(rc->r, rc->td, 16, &rc->ntd, w2, sizeof w2)) {
            printf("textures of %s: %s\n", label, w2);
            rc->ntd = 0;
        }
    }
}

static struct rcache *queued_pipeline(void) {
    struct rcache *warm = NULL;
    for (unsigned i = 0; i < nrcache; i++) {
        struct rcache *rc = &rcaches[i];
        if (rc->state != PIPE_QUEUED) continue;
        if (rc->requested) return rc;
        if (!warm) warm = rc;
    }
    return warm;
}

static void *pipeline_worker(void *unused) {
    (void)unused;
    static unsigned warmed, refused; /* under pipeline_lock */
    static double start;
    zone_for_this_thread();
    pthread_mutex_lock(&pipeline_lock);
    if (!start) start = now_ms();
    for (;;) {
        struct rcache *rc = queued_pipeline();
        if (!rc) {
            pthread_cond_wait(&pipeline_work, &pipeline_lock);
            continue;
        }
        rc->state = PIPE_BUILDING;
        pthread_mutex_unlock(&pipeline_lock);
        build_pipeline(rc);
        pthread_mutex_lock(&pipeline_lock);
        if (rc->warm) {
            if (rc->r)
                warmed++;
            else {
                refused++;
                printf("warm %s fmt %u: %s\n", rc->pipeline->label, rc->fmt, rc->why);
            }
            if (warmed + refused == nwarm)
                printf("warmed %u pipelines (%u refused) in %.1f s\n", warmed, refused,
                       (now_ms() - start) / 1e3);
        }
        rc->state = PIPE_READY;
#if TARGET_ALTRA
        pthread_cond_broadcast(&pipeline_done);
#endif
    }
    return NULL;
}

static int start_pipeline_worker(int ahead) {
    for (unsigned i = 0; ahead && i < npipes; i++) {
        const struct pipe_ent *pe = find_pipeline(pipes[i].label);
        unsigned fmt = pipes[i].shape.color_format[0] ? pipes[i].shape.color_format[0] : 80;
        pipeline_slot(pe, fmt)->warm = 1; /* at most npipes entries, fewer than the cache capacity */
    }
    nwarm = nrcache;
#if TARGET_ALTRA
    /* Turning AIR into NIR is most of a build and shares nothing: one core stays free for drawing. The driver's own
     * part is under the pipe lock. */
    long workers = sysconf(_SC_NPROCESSORS_ONLN) - 1;
    workers = workers < 1 ? 1 : workers > 8 ? 8 : workers;
#else
    const long workers = 1;
#endif
    for (long i = 0; i < workers; i++) {
        pthread_t worker;
        int error = pthread_create(&worker, NULL, pipeline_worker, NULL);
        if (error) {
            fprintf(stderr, "pipeline worker: %s\n", strerror(error));
            if (!i) return -1;
            break;
        }
        pthread_detach(worker);
    }
    return 0;
}

/* What a declared slot gets when CoreAnimation bound nothing the daemon has, or bound a 2D texture where the shader wants
 * another kind (the plug-in only sends 2D ones): a transparent 1x1 for 2D, and for 3D a 2x2x2 cube whose corners are
 * their own coordinates -- with linear filtering that is the identity, so a colour LUT the daemon lacks changes nothing. */
static struct rwa_texture *dummy_tex(unsigned type, unsigned element) {
    static struct rwa_texture *cache[2][3];
    unsigned ti = type == 7 ? 1 : 0, ei = element == RWA_ELEMENT_INT    ? 1
                                          : element == RWA_ELEMENT_UINT ? 2
                                                                        : 0;
    if (type != 2 && type != 7) return NULL;
    if (cache[ti][ei]) return cache[ti][ei];
    char why[400] = "";
    unsigned fmt = ei == 1 ? 74 : ei == 2 ? 73 : 70; /* RGBA8Sint, RGBA8Uint, RGBA8Unorm */
    unsigned n = ti ? 2 : 1;
    struct rwa_texture_shape sh = {.pixel_format = fmt,
                                   .type = type,
                                   .width = n,
                                   .height = n,
                                   .depth = ti ? 2 : 1,
                                   .array_length = 1,
                                   .mip_levels = 1,
                                   .sample_count = 1,
                                   .usage = 1};
    struct rwa_texture *t = rwa_texture_create(dev, &sh, why, sizeof why);
    if (!t) {
        printf("dummy texture type %u: %s\n", type, why);
        return NULL;
    }
    uint8_t px[2 * 2 * 2 * 4];
    memset(px, 0, sizeof px);
    if (ti)
        for (unsigned z = 0; z < 2; z++)
            for (unsigned y = 0; y < 2; y++)
                for (unsigned x = 0; x < 2; x++) {
                    uint8_t *q = px + ((z * 2 + y) * 2 + x) * 4;
                    q[0] = x ? 255 : 0;
                    q[1] = y ? 255 : 0;
                    q[2] = z ? 255 : 0;
                    q[3] = 255;
                }
    unsigned o3[3] = {0, 0, 0}, s3[3] = {n, n, ti ? 2 : 1};
    if (rwa_texture_write(t, 0, 0, o3, s3, px, n * 4, why, sizeof why))
        printf("dummy texture write: %s\n", why);
    return cache[ti][ei] = t;
}

#if TARGET_ALTRA
/* ---- the draw states seen, so that their shaders can be compiled ahead ------------------------------------------- */
/* llvmpipe compiles a shader again for each new state it is drawn with, up to 6 s for the largest, at the draw. What it
 * looks at, without any contents: `malum_gpud --warm` draws each of these once into a fresh shader cache, before a
 * renderer that changed the shaders draws the screen. */
struct draw_state {
    char label[160];
    uint32_t rt_fmt, prim;
    uint32_t sampler[16]; /* MG_SAMPLER() */
    struct {
        uint16_t fmt; /* 0: nothing the daemon has */
        uint8_t mips, pot; /* bit 0: the width is a power of two, bit 1: the height is */
    } tex[32];
};
#define MAX_STATES 8192
static struct draw_state *states;
static unsigned nstates;
static uint64_t state_key[MAX_STATES];
static int state_log = -1;

static uint64_t state_hash(const struct draw_state *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *b = (const uint8_t *)s;
    for (size_t i = 0; i < sizeof *s; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h | 1;
}

/* 1 if it is new */
static int state_add(const struct draw_state *s) {
    const uint64_t h = state_hash(s);
    unsigned i = h % MAX_STATES;
    while (state_key[i] && state_key[i] != h) i = (i + 1) % MAX_STATES;
    if (state_key[i] || nstates >= MAX_STATES / 2) return 0;
    if (!states && !(states = malloc(MAX_STATES / 2 * sizeof *states))) return 0;
    state_key[i] = h;
    states[nstates++] = *s;
    return 1;
}

static void state_note(const struct mg_draw *m, const struct tex *rt) {
    struct draw_state s;
    if (state_log < 0) return;
    memset(&s, 0, sizeof s);
    snprintf(s.label, sizeof s.label, "%s", m->label);
    s.rt_fmt = rt->fmt;
    s.prim = m->prim;
    memcpy(s.sampler, m->fs_state, sizeof s.sampler);
    for (unsigned i = 0; i < 32; i++) {
        const struct tex *t = m->ft_kind[i] ? tex_find(m->ft_id[i]) : NULL;
        if (!t) continue;
        s.tex[i].fmt = (uint16_t)t->fmt;
        s.tex[i].mips = (uint8_t)t->mips;
        s.tex[i].pot = (uint8_t)(!(t->w & (t->w - 1)) | !(t->h & (t->h - 1)) << 1);
    }
    if (state_add(&s) && write(state_log, &s, sizeof s) != (ssize_t)sizeof s) perror("draw states");
}

/* draws.bin beside the pipelines' log */
static void state_open(const char *pipelines) {
    char path[1024];
    struct draw_state s;
    const char *slash = strrchr(pipelines, '/');
    snprintf(path, sizeof path, "%.*sdraws.bin", slash ? (int)(slash + 1 - pipelines) : 0, pipelines);
    state_log = open(path, O_RDWR | O_CREAT | O_APPEND, 0644);
    if (state_log < 0) {
        perror(path);
        return;
    }
    while (read(state_log, &s, sizeof s) == (ssize_t)sizeof s) {
        s.label[sizeof s.label - 1] = 0;
        state_add(&s);
    }
    /* a write cut short would shift every later entry */
    if (ftruncate(state_log, (off_t)(lseek(state_log, 0, SEEK_END) / (off_t)sizeof s * (off_t)sizeof s))) perror(path);
    printf("draw states from earlier runs: %u\n", nstates);
}
#endif

static void draw_ready(const struct mg_draw *m, const uint8_t *data, struct tex *rt, struct rcache *rc) {
    char why[1024] = "";
    const struct pipe_ent *pe = rc->pipeline;

    int is_stream[16] = {0};
    unsigned nstreams = 0;
    for (unsigned k = 0; k < RWA_MAX_VERTEX_ATTRIBUTES; k++)
        if (pe->shape.vertex_attribute[k].format && pe->shape.vertex_attribute[k].buffer_index < 16) {
            unsigned bi = pe->shape.vertex_attribute[k].buffer_index;
            is_stream[bi] = 1;
            if (bi + 1 > nstreams) nstreams = bi + 1;
        }
    struct rwa_buffer *vbufs[16] = {0}, *fbufs[16] = {0};
    struct rwa_buffer_bind vtab[16], ftab[16];
    struct rwa_vertex_stream streams[16];
    memset(vtab, 0, sizeof vtab);
    memset(ftab, 0, sizeof ftab);
    memset(streams, 0, sizeof streams);
    unsigned nvb = 0, nfb = 0;
    const uint8_t *p = data;
    for (unsigned i = 0; i < 16; i++) {
        if (m->vb_len[i]) {
            struct rwa_buffer *b;
            size_t off;
            if (pool_alloc(p, m->vb_len[i], &b, &off)) {
                n_refused++;
                note(m->label, "upload pool exhausted");
                return;
            }
            if (is_stream[i]) {
                streams[i].buffer = b;
                streams[i].offset = off;
            } else {
                vbufs[i] = b;
                vtab[i].buffer = b;
                vtab[i].offset = off;
                nvb = i + 1;
            }
            p += m->vb_len[i];
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        if (m->fb_len[i]) {
            struct rwa_buffer *b;
            size_t off;
            if (pool_alloc(p, m->fb_len[i], &b, &off)) {
                n_refused++;
                note(m->label, "upload pool exhausted");
                return;
            }
            fbufs[i] = b;
            ftab[i].buffer = b;
            ftab[i].offset = off;
            nfb = i + 1;
            p += m->fb_len[i];
        }
    }
    struct rwa_buffer *ib = NULL;
    size_t ibo = 0;
#ifdef WINDFALL_MIRROR
    const void *indices = NULL;
#endif
    if (m->indexed) {
        if (!m->ib_len || pool_alloc(p, m->ib_len, &ib, &ibo)) {
            n_refused++;
            note(m->label, "index data missing");
            return;
        }
#ifdef WINDFALL_MIRROR
        if (m->ib_len >= (uint64_t)m->count * (m->itype ? 4 : 2)) indices = p; /* the pool may be the card's memory: slow to read */
#endif
        p += m->ib_len;
    }
    struct rwa_texture *ftex[32] = {0};
    unsigned nft = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (!m->ft_kind[i]) continue;
        struct tex *t = tex_find(m->ft_id[i]);
        if (t) {
            ftex[i] = t->t;
            nft = i + 1;
            t->last_use = frame_no;
        }
    }
    for (unsigned k = 0; k < rc->ntd; k++) {
        unsigned ix = rc->td[k].index;
        if (ix >= 32) continue;
        unsigned ty = rc->td[k].type_known ? rc->td[k].type : 2;
        if (ftex[ix] && ty == 2) continue;
        struct rwa_texture *dt = dummy_tex(ty, rc->td[k].element);
        if (!dt) {
            n_refused++;
            note(m->label, "a texture slot of a kind the daemon cannot stand in for");
            return;
        }
        ftex[ix] = dt;
        if (ix + 1 > nft) nft = ix + 1;
    }
    struct rwa_sampler *fsmp[16] = {0};
    unsigned ns = rc->info.fragment_samplers > 16 ? 16 : rc->info.fragment_samplers;
    for (unsigned i = 0; i < ns; i++)
#if TARGET_ALTRA
        fsmp[i] = sampler_for(m->fs_state[i]);
#else
        fsmp[i] = dflt_sampler();
#endif

    struct rwa_texture *const col[1] = {rt->t};
    struct rwa_draw d;
    memset(&d, 0, sizeof d);
    d.color = col;
    d.color_count = 1;
    d.primitive = m->prim;
    d.vertex_start = m->indexed ? 0 : m->start;
    d.vertex_count = m->count;
    d.instance_count = m->inst ? m->inst : 1;
    d.vertex.buffers = vbufs;
    d.vertex.buffer_count = nvb;
    d.fragment.buffers = fbufs;
    d.fragment.buffer_count = nfb;
    d.fragment.textures = ftex;
    d.fragment.texture_count = nft;
    d.fragment.samplers = fsmp;
    d.fragment.sampler_count = ns;
    d.vertex_streams = streams;
    d.vertex_stream_count = nstreams;
    d.vertex_buffer_table = vtab;
    d.vertex_buffer_table_count = nvb;
    d.fragment_buffer_table = ftab;
    d.fragment_buffer_table_count = nfb;
    if (m->indexed) {
        d.index_buffer = ib;
        d.index_type = m->itype;
        d.index_buffer_offset = ibo;
        d.base_vertex = m->base_vertex;
#ifdef WINDFALL_MIRROR
        d.index_data = indices;
#endif
    }
    if (m->has_vp) d.viewport = m->vp;
    if (m->has_sc) d.scissor = m->sc;
    double td = now_ms();
    if (rwa_render_draw(rc->r, &d, why, sizeof why)) {
        n_refused++;
        note(m->label, why);
        return;
    }
    td = now_ms() - td;
    if (td > 200) printf("slow draw %s fmt %u: %.0f ms\n", m->label, rt->fmt, td);
    dirty_since_finish = 1;
    n_ok++;
    if (m->has_sc)
        dirty_add(rt, m->sc[0], m->sc[1], m->sc[2], m->sc[3]);
    else if (m->has_vp)
        dirty_add(rt, (long)m->vp[0], (long)m->vp[1], (long)m->vp[2], (long)m->vp[3]);
    else
        dirty_full(rt);
}

/* MG_SAME: each slot's last bytes, as the plug-in keeps them */
static uint8_t same_bytes[32][MG_SAME_MAX];
static uint32_t same_len[32];

/* A draw with every MG_SAME slot filled in from the last bytes of that slot, in a buffer of its own; NULL when a slot
 * was never sent (the plug-in and the daemon disagree: refuse the draw rather than draw with other constants). */
static const struct mg_draw *draw_unsame(const struct mg_draw *m, const uint8_t *data, size_t data_len) {
    static uint8_t *out;
    static size_t out_cap;
    size_t total = data_len;
    int any = 0;
    for (unsigned k = 0; k < 32; k++) {
        uint32_t len = k < 16 ? m->vb_len[k] : m->fb_len[k - 16];
        if (!(len & MG_SAME)) continue;
        len &= ~MG_SAME;
        if (len > MG_SAME_MAX || same_len[k] != len) {
            note(m->label, "constants sent as unchanged, but never sent");
            n_refused++;
            return NULL;
        }
        total += len;
        any = 1;
    }
    /* remember what this draw sends, in order: vertex buffers, then fragment buffers */
    const uint8_t *p = data;
    for (unsigned k = 0; k < 32; k++) {
        uint32_t len = k < 16 ? m->vb_len[k] : m->fb_len[k - 16];
        if (!len || len & MG_SAME) continue;
        if (len <= MG_SAME_MAX) {
            memcpy(same_bytes[k], p, len);
            same_len[k] = len;
        }
        p += len;
    }
    if (!any) return m;
    if (sizeof *m + total > out_cap) {
        free(out);
        out_cap = sizeof *m + total + 65536;
        out = malloc(out_cap);
        if (!out) {
            out_cap = 0;
            return NULL;
        }
    }
    struct mg_draw *d = (struct mg_draw *)out;
    memcpy(d, m, sizeof *m);
    uint8_t *w = out + sizeof *m;
    p = data;
    for (unsigned k = 0; k < 32; k++) {
        uint32_t *len = k < 16 ? &d->vb_len[k] : &d->fb_len[k - 16];
        if (!*len) continue;
        if (*len & MG_SAME) {
            *len &= ~MG_SAME;
            memcpy(w, same_bytes[k], *len);
        } else {
            memcpy(w, p, *len);
            p += *len;
        }
        w += *len;
    }
    memcpy(w, p, data + data_len - p); /* index data */
    return d;
}

static void on_draw(const struct mg_draw *m, const uint8_t *data) {
    n_draws++;
#if TARGET_ALTRA
    int tr = traced(m->rt_id);
    for (unsigned i = 0; i < 32; i++) tr |= m->ft_kind[i] && traced(m->ft_id[i]);
    if (tr) {
        printf("trace #%llu draw %s: rt %llx prim %u count %u inst %u indexed %u sc %u:%u,%u %ux%u vp %.0f,%.0f %.0fx%.0f; "
               "reads",
               (unsigned long long)frame_no, m->label, (unsigned long long)m->rt_id, m->prim, m->count, m->inst,
               m->indexed, m->has_sc, m->sc[0], m->sc[1], m->sc[2], m->sc[3], m->vp[0], m->vp[1], m->vp[2], m->vp[3]);
        for (unsigned i = 0; i < 32; i++)
            if (m->ft_kind[i]) printf(" %u:%llx", i, (unsigned long long)m->ft_id[i]);
        printf("\n");
    }
#endif
    struct tex *rt = tex_find(m->rt_id);
    if (!rt) {
        n_refused++;
        note(m->label, "no render target");
        return;
    }
    const struct pipe_ent *pe = find_pipeline(m->label);
    if (!pe) {
        n_refused++;
        note(m->label, "no pipeline in the manifest");
        return;
    }
    const char *why;
    struct rcache *rc = render_for(pe, rt->fmt, &why);
    if (!rc) {
        n_refused++;
        note(m->label, why);
        return;
    }
    pipe_enter();
#if TARGET_ALTRA
    state_note(m, rt);
#endif
    draw_ready(m, data, rt, rc);
    pipe_leave();
#if TARGET_ALTRA
    if (tr && traced(m->rt_id) && rt->bpp == 8) { /* what the draw left in the traced target, read back at once */
        static uint16_t px[1024 * 4];
        unsigned w = rt->w < 1024 ? rt->w : 1024, nz = 0, o3[3] = {0, 0, 0}, s3[3] = {w, 1, 1};
        char why[300] = "";
        finish();
        for (unsigned y = 0; y < rt->h && y < 64; y++) {
            o3[1] = y;
            if (rwa_texture_read(rt->t, 0, 0, o3, s3, px, w * 8, why, sizeof why)) break;
            for (unsigned x = 0; x < w * 4; x++) nz += (px[x] & 0x7fff) != 0;
        }
        printf("trace   after it: %u non-zero channels in the first 64 rows%s%s\n", nz, *why ? ": " : "", why);
    }
#endif
}

#if TARGET_ALTRA
/* Draws one state's triangle with zeros for every buffer: enough for the driver to compile what it needs */
static int warm_state(const struct draw_state *s) {
    struct {
        struct mg_draw m;
        uint8_t data[];
    } *d = NULL;
    const uint32_t each = 65536; /* more than a shader's buffers declare, but QuartzCore's largest table */
    char why[400] = "";
    const struct pipe_ent *pe = find_pipeline(s->label);
    const char *no = "no such pipeline";
    struct rcache *rc = pe ? render_for(pe, s->rt_fmt, &no) : NULL;
    if (!rc) {
        note(s->label, no);
        return -1;
    }
    if (!(d = calloc(1, sizeof d->m + 32 * (size_t)each))) return -1;
    snprintf(d->m.label, sizeof d->m.label, "%s", s->label);
    d->m.prim = s->prim;
    d->m.count = 3;
    d->m.inst = 1;
    for (unsigned i = 0; i < 16; i++) d->m.vb_len[i] = d->m.fb_len[i] = each;
    memcpy(d->m.fs_state, s->sampler, sizeof s->sampler);
    pipe_enter();
    int bad = 0;
    for (unsigned i = 0; i < 32 && !bad; i++) {
        if (!s->tex[i].fmt) continue;
        const unsigned mips = s->tex[i].mips ? s->tex[i].mips : 1, least = 1u << (mips - 1);
        want_mips = mips;
        bad = !tex_make((i + 2) << 4, s->tex[i].pot & 1 ? least : 3 * least, s->tex[i].pot & 2 ? least : 3 * least,
                        s->tex[i].fmt, 0, why, sizeof why);
        want_mips = 1;
        d->m.ft_kind[i] = 2;
        d->m.ft_id[i] = (i + 2) << 4;
    }
    d->m.rt_id = 1 << 4;
    struct tex *rt = bad ? NULL : tex_make(1 << 4, 64, 64, s->rt_fmt, 1, why, sizeof why);
    const unsigned refused = n_refused;
    if (rt) draw_ready(&d->m, d->data, rt, rc);
    else note(s->label, why);
    finish();
    pool_reset();
    while (ntex) tex_drop(&texs[ntex - 1]);
    pipe_leave();
    free(d);
    return rt && n_refused == refused ? 0 : -1;
}

/* malum_gpud --warm PART OF, then the usual arguments: every OF-th draw state, from PART */
static int warm_states(unsigned part, unsigned of) {
    unsigned ok = 0, bad = 0;
    const double t0 = now_ms();
    for (unsigned i = part; i < nstates; i += of) warm_state(&states[i]) ? bad++ : ok++;
    printf("warmed %u draw states (%u refused) in %.1f s\n", ok, bad, (now_ms() - t0) / 1e3);
    rwa_device_close(dev); /* the shader cache writes on a thread, and this waits for it */
    return 0;
}

static void on_compute(const struct mg_compute *m, const uint8_t *data) {
    char why[600] = "";
    n_draws++;
    for (unsigned i = 0; i < 16; i++)
        if (traced(m->tex[i])) {
            printf("trace #%llu dispatch %s: texture %u of %llx\n", (unsigned long long)frame_no, m->name, i,
                   (unsigned long long)m->tex[i]);
            break;
        }
    struct kernel *k = find_kernel(m->name);
    if (k && !k->tried) { /* takes the pipe lock itself */
        k->tried = 1;
        double t0 = now_ms();
        k->c = rwa_compute_create(dev, k->s->bc, k->s->bcsize, k->s->base, &k->info, why, sizeof why);
        printf("kernel %s: %s, %.0f ms\n", m->name, k->c ? "ok" : why, now_ms() - t0);
    }
    pipe_enter();
    if (!k || !k->c) {
        if (!k) snprintf(why, sizeof why, "no such kernel");
        else if (!*why) snprintf(why, sizeof why, "the kernel was not built");
        goto refuse;
    }
    struct rwa_buffer *buf[16] = {0};
    struct rwa_buffer_bind tab[16];
    memset(tab, 0, sizeof tab);
    for (unsigned i = 0; i < 16; i++) {
        if (!m->buf_len[i]) continue;
        if (pool_alloc(data, m->buf_len[i], &buf[i], &tab[i].offset)) {
            snprintf(why, sizeof why, "upload pool exhausted");
            goto refuse;
        }
        tab[i].buffer = buf[i];
        data += m->buf_len[i];
    }
    struct rwa_texture *tex[16] = {0};
    for (unsigned i = 0; i < 16; i++) {
        struct tex *t = m->tex[i] ? tex_find(m->tex[i]) : NULL;
        if (!t) continue;
        tex[i] = t->t;
        t->last_use = frame_no;
        dirty_full(t);
    }
    struct rwa_sampler *smp[16];
    for (unsigned i = 0; i < 16; i++)
        smp[i] = sampler_for(m->smp[i]);
    for (unsigned i = 0; i < 8; i++)
        if (m->tgmem[i]) rwa_threadgroup_memory_at(k->c, i, m->tgmem[i]);
    rwa_imageblock_size(k->c, m->imageblock & 0xffff, m->imageblock >> 16);
    rwa_grid_threads(k->c, m->threads[0] ? m->threads : NULL);
    struct rwa_bindings b = {.buffers = buf, .buffer_count = 16, .textures = tex, .texture_count = 16,
                             .samplers = smp, .sampler_count = 16};
    if (getenv("MALUM_GPU_SYNC")) finish(); /* otherwise the dispatch keeps the GPU's order without waiting (air.patch) */
    if (rwa_dispatch_buffers(k->c, &b, tab, 16, m->groups, m->size, why, sizeof why)) goto refuse;
    n_ok++;
    pipe_leave();
    return;
refuse:
    pipe_leave();
    n_refused++;
    note(m->name, why);
}

static void on_copy(const struct mg_copy *m) {
    char why[300] = "";
    struct tex *s = tex_find(m->src), *d = tex_find(m->dst);
    if (traced(m->src) || traced(m->dst))
        printf("trace #%llu copy %llx %u,%u -> %llx %u,%u %ux%u\n", (unsigned long long)frame_no,
               (unsigned long long)m->src, m->sx, m->sy, (unsigned long long)m->dst, m->dx, m->dy, m->w, m->h);
    if (!s || !d || m->sx >= s->w || m->sy >= s->h || m->dx >= d->w || m->dy >= d->h) return;
    unsigned n[3] = {m->w, m->h, 1}, so[3] = {m->sx, m->sy, 0}, dorg[3] = {m->dx, m->dy, 0};
    if (n[0] > s->w - m->sx) n[0] = s->w - m->sx;
    if (n[0] > d->w - m->dx) n[0] = d->w - m->dx;
    if (n[1] > s->h - m->sy) n[1] = s->h - m->sy;
    if (n[1] > d->h - m->dy) n[1] = d->h - m->dy;
    if (rwa_texture_copy(s->t, 0, 0, so, n, d->t, 0, 0, dorg, why, sizeof why)) note("copy", why);
    s->last_use = d->last_use = frame_no;
    dirty_full(d);
    dirty_since_finish = 1;
}

static void on_mips(uint64_t id) {
    char why[300] = "";
    struct tex *t = tex_find(id);
    if (traced(id)) printf("trace #%llu mipmaps of %llx%s\n", (unsigned long long)frame_no, (unsigned long long)id, t ? "" : " (not here)");
    if (!t) return;
    if (rwa_texture_generate_mipmaps(t->t, why, sizeof why)) note("mipmaps", why);
    t->last_use = frame_no;
    dirty_since_finish = 1;
}
#endif

static uint8_t *fb_map;
#if !TARGET_ALTRA
static unsigned char *rb_buf;
static size_t rb_cap;
#endif

static float half_to_f(uint16_t h) {
    unsigned e = (h >> 10) & 31, mnt = h & 1023;
    if (h & 0x8000) return 0.0f;
    if (e == 0) return mnt * (1.0f / 16777216.0f);
    if (e == 31) return 1.0f;
    union {
        uint32_t u;
        float f;
    } u = {.u = ((e + 112u) << 23) | (mnt << 13)};
    return u.f;
}

#if TARGET_ALTRA
/* MALUM_GPU_DUMP=N:DIR writes every texture's level 0 at the Nth present to DIR/ID.bin (u32 w, h, bpp, fmt, then rows),
 * so that two renderers' replays of one recording can be compared texture by texture (test/cmptex.py) */
static void dump_textures(void) {
    const char *env = getenv("MALUM_GPU_DUMP");
    unsigned long long at;
    char dir[200], path[260], why[200];
    if (!env || sscanf(env, "%llu:%199s", &at, dir) != 2 || frame_no != at) return;
    for (unsigned i = 0; i < ntex; i++) {
        struct tex *t = &texs[i];
        if (t->id & MG_LEVELS) continue; /* a view of one level: dumped with its texture */
        /* every mip level: Core Animation's blurs build theirs with compute kernels, and its glass shaders sample them */
        for (unsigned lv = 0; lv < (t->mips > 1 ? t->mips : 1); lv++) {
            unsigned w = t->w >> lv ? t->w >> lv : 1, h = t->h >> lv ? t->h >> lv : 1;
            size_t row = (size_t)w * t->bpp, size = row * h;
            uint8_t *px = malloc(size);
            unsigned zero[3] = {0, 0, 0}, extent[3] = {w, h, 1};
            if (!px) continue;
            if (!rwa_texture_read(t->t, lv, 0, zero, extent, px, row, why, sizeof why)) {
                if (lv) snprintf(path, sizeof path, "%s/%llx-lv%u.bin", dir, (unsigned long long)t->id, lv);
                else snprintf(path, sizeof path, "%s/%llx.bin", dir, (unsigned long long)t->id);
                FILE *f = fopen(path, "wb");
                uint32_t hdr[4] = {w, h, t->bpp, store_fmt(t->fmt)};
                if (f) {
                    fwrite(hdr, sizeof hdr, 1, f);
                    fwrite(px, size, 1, f);
                    fclose(f);
                }
            }
            free(px);
        }
    }
    printf("dumped %u textures (each mip level) at present %llu to %s\n", ntex, at, dir);
}
#endif

#if TARGET_ALTRA
/* MALUM_GPU_SCANOUT=MIB (radeonsi): the screen also goes, GPU to GPU, into one of three display surfaces from VRAM +MIB
 * on (the first is what windfall-amdgpu's modeset scans out), MALUM_GPU_SCANOUT_STEP MiB apart, 8 without it. That comes
 * before the copy to the CPU that WindowServer
 * gets. Each new frame of one of WindowServer's two framebuffers goes into the buffer neither holds now: never the
 * one on screen, nor the one waiting for the next vertical blank. The plug-in tags the framebuffer with it, and the
 * kext shows it when it swaps that framebuffer in. With several displays, there are more of both: windfall_desktop.h. */
static struct rwa_texture *scanout[24];
#if TARGET_ALTRA && defined(WINDFALL_NVK)
#define DESK_AHEAD /* tested on Nvidia cards only */
#include "malum_ahead.h"
static void ahead_open(void);
#define scanout_of ahead.buffer_of
#define scanout_last_fb ahead.last
#else
static int scanout_of[2] = {-1, -1}, scanout_last_fb = -1;
#endif
static unsigned scanout_mib, scanout_step = 8, scanout_w[sizeof scanout / sizeof *scanout], scanout_h[sizeof scanout / sizeof *scanout]; /* the sizes follow the display's mode */
static int scanout_only; /* MALUM_GPU_SCANOUT_ONLY=1: no copy for WindowServer, so VGA stops changing */
#ifdef DESK_FRAMES
#define DESK_DISPLAYS /* several monitors on the card, each with a display of macOS's */
#include "windfall_desktop.h"
#ifndef WINDFALL_NVK
unsigned ac_windfall_frame_at(uint64_t offset, uint64_t bytes); /* ac_windfall_drm.c */
#endif
_Static_assert(WF_DESKTOP_BUFFERS <= sizeof scanout / sizeof *scanout, "room for every buffer");
static struct wf_desktop *desktop_file; /* MALUM_GPU_DESKTOP=FILE: where the buffers are, and whose frames are in them */
/* serve gives it to WindowServer's user, whose plug-in writes to it too. This renderer runs as that user, or as root on the Altra */
static int desktop_owner(uid_t owner) {
    if (owner == geteuid()) return 1;
    const struct passwd *const user = geteuid() ? NULL : getpwnam("_windowserver");
    return user && owner == user->pw_uid;
}
static void desktop_open(void) {
    const char *path = getenv("MALUM_GPU_DESKTOP");
    const int fd = path ? open(path, O_RDWR | O_NOFOLLOW) : -1;
    struct stat st;
    if (fd < 0) return;
    void *m = !fstat(fd, &st) && S_ISREG(st.st_mode) && desktop_owner(st.st_uid) && st.st_size >= (off_t)sizeof *desktop_file
                  ? mmap(NULL, sizeof *desktop_file, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    if (m == MAP_FAILED) return;
    desktop_file = m;
    if (desktop_file->magic != WF_DESKTOP_MAGIC || desktop_file->version != WF_DESKTOP_VERSION) munmap(m, sizeof *desktop_file), desktop_file = NULL;
    if (!desktop_file) return;
    scanout_mib = desktop_file->vram_mib, scanout_step = desktop_file->step_mib, scanout_only = 1;
}
static uint32_t desktop_behind[32]; /* WindowServer's framebuffers (surfaces) that lack pixels which a monitor got */
static int desktop_lacks(uint32_t surface, int now) { /* now: from this frame on. Returns whether it did */
    static unsigned next;
    unsigned at = 0;
    while (at < 32 && desktop_behind[at] != surface) at++;
    if (now && at == 32) desktop_behind[next++ % 32] = surface;
    if (!now && at < 32) desktop_behind[at] = 0;
    return at < 32;
}
/* before each frame: the program that has the monitors may have ended, and its buffers with it */
static void desktop_look(void) {
    static unsigned n;
    char why[300] = "";
    if (desktop_file) {
        const int32_t server = desktop_file->server;
        if (__atomic_load_n(&desktop_file->magic, __ATOMIC_SEQ_CST) == WF_DESKTOP_MAGIC && server > 0 && (!kill(server, 0) || errno != ESRCH)) return;
        if (rwa_finish(dev, why, sizeof why)) printf("scanout finish: %s\n", why);
        for (unsigned i = 0; i < sizeof scanout / sizeof *scanout; i++)
            if (scanout[i]) rwa_texture_destroy(scanout[i]), scanout[i] = NULL;
        munmap(desktop_file, sizeof *desktop_file);
        desktop_file = NULL, scanout_mib = 0, scanout_only = 0, n = 0;
        printf("scanout: the card's monitors are gone\n");
    }
    if (n++ % 32 == 0) desktop_open(); /* with a monitor on the host's own port the desktop is there first */
}
#endif
#ifdef DESK_AHEAD
/* serve's file; again when serve is another one. MALUM_GPU_WAIT=1 or AHEAD_OFF, to compare: every present waits */
#define AHEAD_OFF "/private/var/run/windfall-nvidia.wait"
static void ahead_open(void) {
    static double next;
    static int never = -1;
    if (never < 0) never = getenv("MALUM_GPU_WAIT") || getenv("MALUM_GPU_SYNC") || getenv("MALUM_GPU_DUMP") || desktop_file;
    if (never || (now_ms() < next && !ahead.leave)) return;
    next = now_ms() + 1000;
    struct wf_ahead *f = ahead.file;
    const int off = !access(AHEAD_OFF, F_OK);
    if (f && !off && f->server > 0 && (!kill(f->server, 0) || errno != ESRCH)) return;
    if (!ahead_leave()) return; /* a promised frame needs the file it was promised with */
    ahead_use(NULL);
    if (f) munmap(f, sizeof *f);
    const int fd = off ? -1 : open(WF_AHEAD_PATH, O_RDWR | O_NOFOLLOW);
    struct stat st;
    if (fd < 0) return;
    void *m = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= (off_t)sizeof *f ? mmap(NULL, sizeof *f, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    if (m == MAP_FAILED) return;
    f = m;
    if (f->magic != WF_AHEAD_MAGIC || f->version != WF_AHEAD_VERSION || f->server <= 0) {
        munmap(f, sizeof *f);
        return;
    }
    ahead_use(f);
    printf("WindowServer needn't wait for its frames: the monitor does\n");
}
/* before the frame is written to buffer s (from 0): not while the monitor still reads the one before it there */
static void ahead_writes(unsigned s) {
    static unsigned long long late;
    if (!ahead.file) return;
    wf_ahead_begin(ahead.file, s + 1);
    const double from = now_ms();
    while (wf_ahead_busy(ahead.file, s + 1) && now_ms() - from < 50) usleep(200);
    if (now_ms() - from >= 50 && (++late < 5 || late % 1000 == 0)) printf("the monitor still reads buffer %u, for %llu frames so far\n", s, late);
}
#endif

/* Per present, in ms: since the last one, the draws' wait, the scanout blit, the copy to the CPU. Averages are
 * printed with the "present #" line, for docs/METRICS.md. */
static double tm_last, tm_sum[5], tm_busy; /* tm_busy: in other requests since the last present */
static double tm_gap_max; /* longest gap between presents while frames come, per log line */
static unsigned tm_gaps[3];
static double tm_pres, tm_pwait, tm_pscan, tm_gsum[3]; /* last present's own time; over 25 ms gaps: present, requests, idle */
static int tm_moving;
static unsigned long long tm_req_n[16], tm_req_bytes[16]; /* requests by type since the last times line */
static unsigned tm_n;
static unsigned scanout_copy(struct tex *e, unsigned fb, uint32_t surface, unsigned x, unsigned y, unsigned w, unsigned h) {
    static int tried;
    char why[300] = "";
    if (!tried) {
        tried = 1;
        const char *v = getenv("MALUM_GPU_SCANOUT");
        scanout_mib = v ? (unsigned)strtoul(v, NULL, 0) : 0;
        v = getenv("MALUM_GPU_SCANOUT_STEP");
        if (v && strtoul(v, NULL, 0)) scanout_step = (unsigned)strtoul(v, NULL, 0);
        v = getenv("MALUM_GPU_SCANOUT_ONLY");
        scanout_only = scanout_mib && v && v[0] == '1';
    }
#ifdef DESK_DISPLAYS
    if (fb && !(scanout_mib && !desktop_file)) desktop_look(); /* MALUM_GPU_SCANOUT has its own buffers */
#endif
    (void)surface;
    if (!scanout_mib || !fb || fb > 2) return 0; /* only WindowServer's display framebuffers */
    const unsigned pitch = (e->w + 63) / 64 * 64 * 4; /* as windfall-amdgpu's modeset sets it */
    if ((uint64_t)pitch * e->h > (uint64_t)scanout_step << 20) return 0;
    fb--;
    int full = 0;
    unsigned slot;
#ifdef DESK_DISPLAYS
    if (desktop_file) { /* a framebuffer of any display; fb only says that it is one */
        static uint64_t filled[WF_DESKTOP_BUFFERS], frames;
        slot = wf_desktop_pick(desktop_file, surface, filled);
        filled[slot] = ++frames;
    } else
#endif
    {
#ifdef DESK_AHEAD
    ahead_open();
#endif
    if (scanout_of[fb] < 0 || (int)fb != scanout_last_fb) { /* a new frame of this framebuffer */
#ifdef DESK_AHEAD
        const uint32_t promised = ahead_promised();
        const int s = ahead_take((int)fb);
        if (promised && promised != (uint32_t)s + 1) printf("buffer %d, but WindowServer was told %u\n", s, promised);
#else
        int s = 0;
        while (s == scanout_of[0] || s == scanout_of[1]) s++;
#endif
        scanout_of[fb] = s;
        full = 1;
    }
    scanout_last_fb = (int)fb;
    slot = (unsigned)scanout_of[fb];
    }
    if (scanout[slot] && (e->w != scanout_w[slot] || e->h != scanout_h[slot])) { /* another mode */
        rwa_texture_destroy(scanout[slot]);
        scanout[slot] = NULL;
    }
    if (!scanout[slot]) {
        struct rwa_texture_shape sh = {.pixel_format = 80, /* BGRA8Unorm: the screen's halves are gamma-encoded */
                                       .type = 2,
                                       .width = e->w,
                                       .height = e->h,
                                       .depth = 1,
                                       .array_length = 1,
                                       .mip_levels = 1,
                                       .sample_count = 1,
                                       .usage = 1 | 4};
        const unsigned mib = scanout_mib + scanout_step * slot;
#if defined(DESK_DISPLAYS) && !defined(WINDFALL_NVK)
        if (desktop_file) ac_windfall_frame_at((uint64_t)mib << 20, (uint64_t)pitch * e->h); /* another process's memory */
#endif
        scanout[slot] = rwa_texture_from_surface(dev, &sh, (int)mib, 0, pitch, why, sizeof why);
        if (!scanout[slot]) {
            printf("scanout at VRAM +%u MiB: %s\n", mib, why);
            scanout_mib = 0, scanout_only = 0;
            return 0;
        }
        scanout_w[slot] = e->w, scanout_h[slot] = e->h;
        printf("scanout: %ux%u screens also go to VRAM +%u MiB\n", e->w, e->h, mib);
    }
    /* All of it, every time: draws are not all the writes to a framebuffer (copies, clears), so what changed is not
     * known, and the buffer must equal the framebuffer when it is swapped in. */
    (void)full, (void)x, (void)y, (void)w, (void)h;
#ifdef DESK_AHEAD
    if (full) ahead_writes(slot);
#endif
    x = y = 0, w = e->w, h = e->h;
    unsigned o[3] = {x, y, 0}, sz[3] = {w, h, 1};
#ifdef DESK_DISPLAYS
    if (desktop_file) wf_desktop_begin(desktop_file, slot, getpid());
#endif
    if (rwa_texture_copy(e->t, 0, 0, o, sz, scanout[slot], 0, 0, o, why, sizeof why)) {
        printf("scanout: %s\n", why);
        return 0;
    }
    return slot + 1;
}
#endif

#ifdef WINDFALL_MIRROR
#include "malum_mirror.h"
#endif
#if TARGET_ALTRA && (defined(GALLIUM_RADEONSI) || defined(WINDFALL_NVK))
#include "malum_vga.h"
#endif
#if TARGET_ALTRA && (defined(WINDFALL_MIRROR) || defined(WINDFALL_NVK))
/* A stock Mac's desktop that the card draws: straight on the card's monitor, if a display has its size and `desktop` runs. */
#define DESK_DIRECT
#include "malum_direct.h"
static uint32_t desk_surface; /* the framebuffer whose pixels the monitor got last */
#define DESK_BACK_MS 100 /* a large change goes back to macOS this often at most, for Screen Sharing and screenshots */
#endif

/* shown_ahead: set when the mirror got the frame before the GPU finished it */
#ifdef DESK_DIRECT
/* A display's 10-bit picture, kept as half floats, for the CPU: the card makes 10-bit texels of it first, so half as many bytes
 * cross the dock (4K: 33 MB, not 66). What lies outside of 0-1, a display's HDR highlights, is cut off. 0: read it the other way */
static int desk_read10(struct tex *e, unsigned x, unsigned y, unsigned w, unsigned h) {
    static struct { struct rwa_texture *t; unsigned w, h; } to[2]; /* two displays of different sizes take turns */
    static int off;
    static unsigned next;
    char why[300] = "";
    if (off || (e->fmt != 550 && e->fmt != 554)) return 0;
    unsigned i = 0;
    while (i < 2 && (!to[i].t || to[i].w != e->w || to[i].h != e->h)) i++;
    if (i == 2) {
        i = next++ & 1;
        if (to[i].t) rwa_texture_destroy(to[i].t);
        const struct rwa_texture_shape sh = {.pixel_format = 90 /* RGB10A2Unorm */, .type = 2, .width = e->w, .height = e->h, .depth = 1,
                                             .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 | 4};
        to[i].t = rwa_texture_create(dev, &sh, why, sizeof why);
        to[i].w = e->w, to[i].h = e->h;
    }
    const unsigned at[3] = {x, y, 0}, size[3] = {w, h, 1};
    uint8_t *out = fb_map + (size_t)y * MG_FB_STRIDE + (size_t)x * 4;
    if (!to[i].t || rwa_texture_copy(e->t, 0, 0, at, size, to[i].t, 0, 0, at, why, sizeof why) ||
        rwa_texture_read(to[i].t, 0, 0, at, size, out, MG_FB_STRIDE, why, sizeof why)) {
        printf("10-bit pictures go to the CPU as half floats: %s\n", why);
        off = 1;
        return 0;
    }
    malum_xr_from_rgb10(out, MG_FB_STRIDE, e->fmt, w, h);
    return 1;
}
#endif

static void on_present(const struct mg_present *m, struct mg_reply *rep, int *shown_ahead) {
    (void)shown_ahead;
    char why[300] = "";
    memset(rep, 0, sizeof *rep);
#if TARGET_ALTRA
    double t0 = now_ms();
    const int timed = !m->dw && tm_last && t0 - tm_last < 100; /* while things move, not after a pause */
    if (timed) tm_sum[0] += t0 - tm_last, tm_sum[4] += tm_busy, tm_n++;
    /* hitches: gaps a mean hides, counted while frames come (a gap up to 0.5 s after one under 100 ms) */
    if (!m->dw && tm_last && tm_moving && t0 - tm_last < 500) {
        const double g = t0 - tm_last;
        tm_gap_max = g > tm_gap_max ? g : tm_gap_max;
        tm_gaps[0] += g > 25, tm_gaps[1] += g > 50, tm_gaps[2] += g > 100;
        if (g > 25) tm_gsum[0] += tm_pres, tm_gsum[1] += tm_busy, tm_gsum[2] += g - tm_pres - tm_busy;
    }
    if (!m->dw) tm_moving = timed || !tm_last || t0 - tm_last < 100;
    if (!m->dw) tm_busy = 0;
    if (!m->dw) tm_last = t0;
#endif
#ifdef WINDFALL_MIRROR
    /* WindowServer needn't wait for the GPU when the mirror shows the frame: it is published with its fence */
    const int early = !m->dw && m->slot && mirror_promised(), ahead = !m->dw && m->slot && mirror_ahead();
    if (ahead)
        mirror_pace();
    else
        finish();
#elif defined(DESK_AHEAD)
    /* a screen's frame is waited for once, together with its copy for the monitor */
    const int promised = !m->dw && m->slot && ahead_promised(), once = !m->dw && m->slot && ahead.file;
    if (!once) finish();
#else
    finish();
#endif
#if TARGET_ALTRA
    double t1 = now_ms();
    if (timed) tm_sum[1] += t1 - t0;
    tm_pwait = t1 - t0, tm_pscan = 0;
#endif
    rep->draws = n_draws;
    rep->drawn = n_ok;
    rep->refused = n_refused;
#if TARGET_ALTRA
    all_refused += n_refused;
#endif
    n_draws = n_ok = n_refused = 0;
    struct tex *e = tex_find(m->id);
    frame_no++;
#ifdef DESK_FRAMES
    if ((client_caps & MG_CAP_FRAMES) && !(frame_no & 255)) frames_offer(1); /* macOS cleans the file away once the clock is set */
#endif
#if TARGET_ALTRA
    dump_textures();
#endif
    if (!e) {
        rep->status = 1;
        return;
    }
    e->last_use = frame_no;
#ifdef DESK_AHEAD
    if (promised && ahead_more()) { /* the frame's next part has come: one wait and one copy, with that */
        *shown_ahead = 1;
        return;
    }
#endif
    unsigned x = m->x, y = m->y, w = m->dw, h = m->dh;
    if (!w || !h) {
        if (e->dx1 <= e->dx0 || e->dy1 <= e->dy0) {
#ifdef DESK_AHEAD
            if (!promised) { /* the monitor waits for a promised frame */
                finish();
#endif
#ifdef WINDFALL_MIRROR
            if (!early) { /* the mirror waits for a promised frame */
                if (ahead) finish();
#endif
                pool_reset();
                evict();
                return;
#if defined(WINDFALL_MIRROR) || defined(DESK_AHEAD)
            }
            e->dx1 = e->dy1 = 1, e->dx0 = e->dy0 = 0;
#endif
        } /* nothing changed: status 0, no pixels */
        x = e->dx0;
        y = e->dy0;
        w = e->dx1 - e->dx0;
        h = e->dy1 - e->dy0;
    }
#if TARGET_ALTRA
    if (!m->dw) /* a copy for the CPU leaves the screen's damage alone */
#endif
        e->dx0 = e->dy0 = e->dx1 = e->dy1 = 0;
    if (x >= e->w || y >= e->h) {
        rep->status = 3;
        return;
    }
    if (x + w > e->w) w = e->w - x;
    if (y + h > e->h) h = e->h - y;
    if ((size_t)(x + w) * e->bpp > MG_FB_STRIDE || y + h > MG_FB_ROWS) {
        rep->status = 4;
        return;
    }
#if TARGET_ALTRA
    double t2 = now_ms();
    const unsigned shown = m->dw ? 0 : scanout_copy(e, m->slot, m->surface, x, y, w, h);
    rep->slot = shown;
#ifdef DESK_DISPLAYS
    if (desktop_file) rep->slot = 0; /* the file says whose frame it is, not a tag on the framebuffer */
#endif
    int to_cpu = m->dw || !scanout_only; /* else WindowServer keeps its old pixels: the screen is the card's */
#ifdef DESK_DISPLAYS
    if (!m->dw && m->slot && m->surface && desktop_lacks(m->surface, !to_cpu) && to_cpu) x = y = 0, w = e->w, h = e->h;
#endif
#ifdef DESK_DIRECT
    static uint32_t behind[8]; /* WindowServer's framebuffers (surfaces) that lack pixels which the monitor got */
    static double back_at;
    if (!m->dw && m->slot && to_cpu) {
        unsigned at = 0, room = 8;
        for (; at < 8 && behind[at] != m->surface; at++)
            if (!behind[at]) room = at;
        const int direct_now = direct_texture(e->t, e->w, e->h, 1);
        if (direct_now) desk_surface = m->surface;
        if (direct_now && m->surface && (at < 8 || room < 8) && (uint64_t)w * h * 8 > (uint64_t)e->w * e->h && now_ms() - back_at < DESK_BACK_MS) {
            to_cpu = 0;
            behind[at < 8 ? at : room] = m->surface;
        } else {
            if (at < 8) x = y = 0, w = e->w, h = e->h, behind[at] = 0;
            if ((uint64_t)w * h * 8 > (uint64_t)e->w * e->h) back_at = now_ms();
        }
    }
#endif
#if defined(GALLIUM_RADEONSI) || defined(WINDFALL_NVK)
    if (shown && to_cpu && vga_setup(e)) { /* the VGA gets the frame from the card, after the reply */
        to_cpu = 0;
        vga_due = e;
    }
#endif
#ifdef WINDFALL_MIRROR
    static unsigned stale; /* WindowServer's framebuffers (by slot) that missed pixels while the mirror showed ours */
    uint64_t fence = 0; /* not 0: the frame is still on the GPU */
    if (!m->dw && m->slot && mirror_present(e, m->surface, x, y, w, h, ahead ? &fence : NULL)) {
        to_cpu = 0;
        stale = ~0u;
        *shown_ahead = fence != 0;
    } else if (early) { /* WindowServer has gone on: the next present brings it these pixels */
        to_cpu = 0;
        stale = ~0u;
    } else if (!m->dw && m->slot && stale >> (m->slot & 31) & 1) {
        x = y = 0, w = e->w, h = e->h;
        stale &= ~(1u << (m->slot & 31));
    }
#endif
#ifdef WINDFALL_MIRROR
    if (ahead && !fence) finish();
    if (!to_cpu && !fence && rwa_finish(dev, why, sizeof why)) printf("scanout finish: %s\n", why);
#else
#ifdef DESK_AHEAD
    if (once && to_cpu) finish();
#endif
    if (!to_cpu && rwa_finish(dev, why, sizeof why)) printf("scanout finish: %s\n", why);
#ifdef DESK_AHEAD
    if (once) dirty_since_finish = inflight = 0;
#endif
#endif
#ifdef DESK_AHEAD
    /* a frame that WindowServer didn't wait for must need nothing more of it */
    if (shown && !why[0]) ahead_done(shown);
    *shown_ahead = shown && ahead.file && !to_cpu && !why[0];
#endif
#ifdef DESK_DISPLAYS
    if (shown && desktop_file) wf_desktop_done(desktop_file, shown - 1, m->surface, e->w, e->h);
#endif
    double t3 = now_ms();
    if (timed) tm_sum[2] += t3 - t2;
    tm_pscan = t3 - t2;
    /* straight into the shared frame: a 16 MB half-float screen is a copy saved per frame */
    unsigned f3[3] = {x, y, 0}, fs3[3] = {w, h, 1};
#ifdef DESK_DIRECT
    if (to_cpu && !m->dw && m->slot && desk_read10(e, x, y, w, h)) {
    } else
#endif
    if (to_cpu && malum_xr(e->fmt)) { /* the client expects its own format's texels */
        const unsigned cb = malum_xr_bpp(e->fmt);
        uint16_t *px = malloc((size_t)w * h * 8);
        if (!px || rwa_texture_read(e->t, 0, 0, f3, fs3, px, w * 8, why, sizeof why)) {
            printf("present read: %s\n", px ? why : "no memory");
            free(px);
            rep->status = 6;
            return;
        }
        malum_xr_from_half(fb_map + (size_t)y * MG_FB_STRIDE + (size_t)x * cb, MG_FB_STRIDE, px, (size_t)w * 8, e->fmt, w, h);
        free(px);
    } else if (to_cpu && rwa_texture_read(e->t, 0, 0, f3, fs3, fb_map + (size_t)y * MG_FB_STRIDE + (size_t)x * e->bpp,
                                   MG_FB_STRIDE, why, sizeof why)) {
        printf("present read: %s\n", why);
        rep->status = 6;
        return;
    }
    if (timed) tm_sum[3] += now_ms() - t3;
#else
    size_t need = (size_t)w * h * e->bpp;
    if (need > rb_cap) {
        free(rb_buf);
        rb_buf = malloc(need);
        rb_cap = rb_buf ? need : 0;
    }
    if (!rb_buf) {
        rep->status = 5;
        return;
    }
    unsigned o3[3] = {x, y, 0}, s3[3] = {w, h, 1};
    if (rwa_texture_read(e->t, 0, 0, o3, s3, rb_buf, w * e->bpp, why, sizeof why)) {
        printf("present read: %s\n", why);
        rep->status = 6;
        return;
    }
    /* raw texels in the target's own format, at the target's position: the plug-in writes them back into the drawable,
     * which the display (IOMFB) composes from */
    for (unsigned r = 0; r < h; r++)
        memcpy(fb_map + (size_t)(y + r) * MG_FB_STRIDE + (size_t)x * e->bpp, rb_buf + (size_t)r * w * e->bpp,
               (size_t)w * e->bpp);
#endif
#if TARGET_ALTRA
    if (to_cpu) {
#endif
        rep->x = x;
        rep->y = y;
        rep->w = w;
        rep->h = h;
#if TARGET_ALTRA
    }
#endif
    if ((rep->drawn && !logged_drawn) || (frame_no % 30) == 1)
        printf(
#if TARGET_ALTRA
               "all refused %llu; "
#endif
               "present #%llu: %ux%u rect %u,%u %ux%u; draws %u ok %u refused %u; %u textures %lluMB, %llu "
               "released\n",
#if TARGET_ALTRA
               all_refused,
#endif
               (unsigned long long)frame_no, e->w, e->h, x, y, w, h, rep->draws, rep->drawn, rep->refused,
               ntex, (unsigned long long)(tex_bytes() >> 20), (unsigned long long)textures_released);
    if (rep->drawn) logged_drawn = 1;
#if TARGET_ALTRA
    if (tm_n >= 300) {
        printf("present times, mean of %u: every %.1f ms; other requests %.2f, draws' wait %.2f, scanout %.2f, copy to "
               "CPU %.2f ms; gaps over 25/50/100 ms %u/%u/%u, longest %.1f ms\n",
               tm_n, tm_sum[0] / tm_n, tm_sum[4] / tm_n, tm_sum[1] / tm_n, tm_sum[2] / tm_n, tm_sum[3] / tm_n,
               tm_gaps[0], tm_gaps[1], tm_gaps[2], tm_gap_max);
#ifdef WINDFALL_MIRROR
        printf("answered before their draws were done: %llu presents so far\n", prom.n);
#endif
#ifdef DESK_AHEAD
        printf("answered before their draws were done: %llu presents so far, %llu of them failed\n", ahead.n, ahead.failed);
#endif
        /* idle: the renderer waited for WindowServer, so the late frame was decided upstream */
        if (tm_gaps[0])
            printf("gaps over 25 ms, mean: last present %.2f, other requests %.2f, idle %.2f ms\n",
                   tm_gsum[0] / tm_gaps[0], tm_gsum[1] / tm_gaps[0], tm_gsum[2] / tm_gaps[0]);
        memset(tm_gsum, 0, sizeof tm_gsum);
        /* what the plug-in sends a frame: the FIFO is a copy each way, so bytes here are WindowServer's time too */
        printf("requests a frame: draws %.0f (%.2f MB), textures %.1f (%.2f MB), passes %.1f (%.2f MB), copies %.1f\n",
               (double)tm_req_n[MG_DRAW] / tm_n, tm_req_bytes[MG_DRAW] / 1048576.0 / tm_n, (double)tm_req_n[MG_TEX] / tm_n,
               tm_req_bytes[MG_TEX] / 1048576.0 / tm_n, (double)tm_req_n[MG_PASS] / tm_n,
               tm_req_bytes[MG_PASS] / 1048576.0 / tm_n, (double)tm_req_n[MG_COPY] / tm_n);
        memset(tm_req_n, 0, sizeof tm_req_n);
        memset(tm_req_bytes, 0, sizeof tm_req_bytes);
        memset(tm_sum, 0, sizeof tm_sum);
        memset(tm_gaps, 0, sizeof tm_gaps);
        tm_gap_max = 0;
        tm_n = 0;
    }
#endif
#ifdef WINDFALL_MIRROR
    if (fence) {
        dirty_since_finish = 0, inflight = 1;
        pool_retire(fence);
    } else
#endif
        pool_reset();
    evict();
}

static void reset_state(void) {
    finish();
    while (ntex) {
        tex_drop(&texs[ntex - 1]);
    }
    pool_reset();
    textures_released = 0;
    n_draws = n_ok = n_refused = 0;
    logged_drawn = 0;
    printf("client connected: state reset\n");
}

/* ---- transport ---------------------------------------------------------------------------------------------------- */
static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

#if TARGET_ALTRA
/* XNU makes a FIFO out of a socket of 8 KB: WindowServer, writing a frame of 1.5 MB into it, waited on every draw being
 * drawn. A thread keeps the FIFO empty into this ring, so the two run side by side. */
#define RQ_SIZE (64u << 20)
static uint8_t *rq_ring;
static size_t rq_head, rq_tail; /* bytes ever read in, and ever taken out */
static int rq_fd, rq_eof, rq_stop;
static pthread_mutex_t rq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rq_cv = PTHREAD_COND_INITIALIZER;

#ifdef __APPLE__
extern int os_sync_wait_on_address_with_timeout(void *addr, uint64_t value, size_t size, uint32_t flags, uint32_t clock,
                                                uint64_t timeout_ns);
extern int os_sync_wake_by_address_all(void *addr, size_t size, uint32_t flags);
static struct mg_ring *ring; /* MG_RING, and whether this client's requests come through it */
static int rq_shm;

static int map_ring(void) {
    if (ring) munmap(ring, MG_RING_SIZE), ring = NULL;
    int fd = open(mg_ring, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 || ftruncate(fd, MG_RING_SIZE)) {
        perror(mg_ring);
        if (fd >= 0) close(fd);
        return -1;
    }
    fchmod(fd, 0666); /* WindowServer writes it */
    void *m = mmap(NULL, MG_RING_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m != MAP_FAILED) ring = m;
    return ring ? 0 : -1;
}

static void ring_wake(uint32_t *wait, uint32_t *seq) {
    if (!__atomic_load_n(wait, __ATOMIC_SEQ_CST)) return;
    __atomic_store_n(wait, 0, __ATOMIC_RELAXED);
    __atomic_fetch_add(seq, 1, __ATOMIC_SEQ_CST);
    os_sync_wake_by_address_all(seq, 4, 1 /* shared */);
}

/* Bytes taken from MG_RING; 0 after a wait with nothing; -1 when the client's FIFO ended, or sent bytes it shouldn't */
static ssize_t ring_take(uint8_t *dst, size_t n) {
    const uint64_t t = ring->tail;
    uint64_t h = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    if (h == t) {
        const uint32_t seq = __atomic_load_n(&ring->rd_seq, __ATOMIC_ACQUIRE);
#ifdef DESK_AHEAD
        /* more comes within microseconds while WindowServer draws, and waking a sleeper costs it 5 of them for each draw */
        const uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 100000;
        while ((h = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE)) == t && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until)
            for (int i = 0; i < 32; i++) __asm__ volatile("yield");
        if (h != t) return ring_take(dst, n);
#endif
        __atomic_store_n(&ring->rd_wait, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&ring->head, __ATOMIC_SEQ_CST) == t)
            os_sync_wait_on_address_with_timeout(&ring->rd_seq, seq, 4, 1 /* shared */, 32 /* mach absolute time */,
                                                 50000000);
        /* macOS's poll() doesn't tell that a FIFO's last writer has gone, select() does */
        fd_set end;
        FD_ZERO(&end);
        FD_SET(rq_fd, &end);
        if (select(rq_fd + 1, &end, NULL, NULL, &(struct timeval){0}) > 0) return errno = EPIPE, -1;
        return 0;
    }
    const size_t off = t % MG_RING_DATA;
    size_t k = h - t;
    if (k > n) k = n;
    if (k > MG_RING_DATA - off) k = MG_RING_DATA - off;
    memcpy(dst, (uint8_t *)ring + MG_RING_HDR + off, k);
    __atomic_store_n(&ring->tail, t + k, __ATOMIC_SEQ_CST);
    ring_wake(&ring->wr_wait, &ring->wr_seq);
    return (ssize_t)k;
}
#endif

#ifdef DESK_AHEAD
#define mirror_promise(p) (ahead_comes(p, rq_msg.h.seq), 0) /* it answers itself */
#endif
#if defined(WINDFALL_MIRROR) || defined(DESK_AHEAD)
static int write_full(int fd, const void *buf, size_t n);
static int rq_reply_fd = -1;
static struct {
    struct mg_hdr h;
    size_t got, skip; /* of the header or of a present; bytes of another message still to pass */
    struct mg_present p;
    int in_present;
} rq_msg;

/* Follows the messages in what was read, before the renderer sees it, and answers a present at once when it may */
static void rq_scan(const uint8_t *b, size_t n) {
    while (n) {
        if (rq_msg.skip) {
            const size_t k = rq_msg.skip < n ? rq_msg.skip : n;
            rq_msg.skip -= k, b += k, n -= k;
            continue;
        }
        uint8_t *to = rq_msg.in_present ? (uint8_t *)&rq_msg.p : (uint8_t *)&rq_msg.h;
        const size_t want = rq_msg.in_present ? sizeof rq_msg.p : sizeof rq_msg.h, k = want - rq_msg.got < n ? want - rq_msg.got : n;
        memcpy(to + rq_msg.got, b, k);
        rq_msg.got += k, b += k, n -= k;
        if (rq_msg.got < want) return;
        rq_msg.got = 0;
        if (!rq_msg.in_present) {
#ifdef DESK_AHEAD
            ahead_sees(rq_msg.h.type);
#endif
            if (rq_msg.h.type == MG_PRESENT && rq_msg.h.len == sizeof rq_msg.p) rq_msg.in_present = 1;
            else rq_msg.skip = rq_msg.h.len;
            continue;
        }
        rq_msg.in_present = 0;
        if (!mirror_promise(&rq_msg.p)) continue;
        struct { struct mg_hdr h; struct mg_reply r; } a = {.h = {MG_MAGIC, MG_REPLY, sizeof(struct mg_reply), rq_msg.h.seq}};
        _Static_assert(sizeof a == sizeof(struct mg_hdr) + sizeof(struct mg_reply), "the reply is one piece");
        (void)write_full(rq_reply_fd, &a, sizeof a); /* a client that is gone ends the requests too */
    }
}
#endif
#ifdef DESK_AHEAD
static void ahead_answer(uint32_t seq, const struct mg_reply *r) {
    const struct { struct mg_hdr h; struct mg_reply r; } a = {.h = {MG_MAGIC, MG_REPLY, sizeof *r, seq}, .r = *r};
    (void)write_full(rq_reply_fd, &a, sizeof a);
}
#endif

static void *rq_reader(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&rq_mu);
        while (rq_head - rq_tail == RQ_SIZE && !rq_stop) pthread_cond_wait(&rq_cv, &rq_mu);
        size_t off = rq_head % RQ_SIZE, n = RQ_SIZE - (rq_head - rq_tail);
        int stop = rq_stop;
#ifdef __APPLE__
        int shm = rq_shm;
#endif
        pthread_mutex_unlock(&rq_mu);
        if (n > RQ_SIZE - off) n = RQ_SIZE - off;
        if (stop) return NULL;
        ssize_t r;
#ifdef __APPLE__
        if (shm) {
            r = ring_take(rq_ring + off, n);
            if (r == 0) continue;
        } else
#endif
        {
            struct pollfd pf = {.fd = rq_fd, .events = POLLIN};
            if (poll(&pf, 1, 100) == 0) continue; /* look at rq_stop now and then */
            r = read(rq_fd, rq_ring + off, n);    /* the reader alone writes past rq_head */
        }
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
#if defined(WINDFALL_MIRROR) || defined(DESK_AHEAD)
        if (r > 0) rq_scan(rq_ring + off, (size_t)r);
#endif
        pthread_mutex_lock(&rq_mu);
        if (r <= 0) rq_eof = 1;
        else rq_head += (size_t)r;
        pthread_cond_broadcast(&rq_cv);
        pthread_mutex_unlock(&rq_mu);
        if (r <= 0) return NULL;
    }
}

static int rq_read(void *buf, size_t n) {
    uint8_t *p = buf;
    pthread_mutex_lock(&rq_mu);
    while (n) {
        while (rq_head == rq_tail && !rq_eof) pthread_cond_wait(&rq_cv, &rq_mu);
        if (rq_head == rq_tail) break;
        size_t off = rq_tail % RQ_SIZE, k = rq_head - rq_tail;
        if (k > RQ_SIZE - off) k = RQ_SIZE - off;
        if (k > n) k = n;
        pthread_mutex_unlock(&rq_mu);
        memcpy(p, rq_ring + off, k);
        p += k;
        n -= k;
        pthread_mutex_lock(&rq_mu);
        int was_full = rq_head - rq_tail == RQ_SIZE;
        rq_tail += k;
        if (was_full) pthread_cond_broadcast(&rq_cv);
    }
    pthread_mutex_unlock(&rq_mu);
    return n ? -1 : 0;
}

static int rq_start(int fd, pthread_t *t) {
    if (!rq_ring && !(rq_ring = malloc(RQ_SIZE))) return -1;
    rq_fd = fd;
    rq_head = rq_tail = 0;
    rq_eof = rq_stop = 0;
#if defined(WINDFALL_MIRROR) || defined(DESK_AHEAD)
    memset(&rq_msg, 0, sizeof rq_msg);
#endif
#ifdef WINDFALL_MIRROR
    mirror_forget();
#endif
#ifdef DESK_AHEAD
    ahead_forget();
#endif
#ifdef __APPLE__
    rq_shm = 0;
#endif
    return pthread_create(t, NULL, rq_reader, NULL);
}

static void rq_end(pthread_t t) {
    pthread_mutex_lock(&rq_mu);
    rq_stop = 1;
    pthread_cond_broadcast(&rq_cv);
    pthread_mutex_unlock(&rq_mu);
    pthread_join(t, NULL);
}
#define read_full(fd, buf, n) rq_read(buf, n)

/* MALUM_GPU_RECORD=FILE keeps the requests, for replay on Linux; stops at 8 GB. With MALUM_GPU_RECORD_SMALL=1 the texels of pictures
 * over 4 MB, such as a moving wallpaper's, are left out as holes in the file: they replay as zeros. Holes may take room on the disk
 * all the same, so the file ends at 32 GB with them. The process's number is added to FILE then: a crashed renderer's stays */
static FILE *rec_file;
static int rec_small;
static long long rec_left = 8ll << 30, rec_room = 32ll << 30;
#endif

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

#if TARGET_ALTRA
/* MG_SIZES: the plug-in's table of constant buffer sizes, kept from the start; none means the plug-in guesses as before */
static struct mg_sizes_ent *sizes;
static void map_sizes(void) {
    int fd = open(mg_sizes, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, MG_SIZES_SIZE)) {
        perror(mg_sizes);
        if (fd >= 0) close(fd);
        return;
    }
    fchmod(fd, 0644);
    void *m = mmap(NULL, MG_SIZES_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m != MAP_FAILED) sizes = m;
}

static void note_sizes(const char *label, const struct rwa_render *r) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!sizes) return;
    const uint64_t key = mg_label_key(label);
    uint16_t vb[16], fb[16];
    for (unsigned i = 0; i < 16; i++) {
        unsigned v = rwa_render_buffer_bytes(r, 0, i), f = rwa_render_buffer_bytes(r, 1, i);
        vb[i] = v > 0xffff ? 0 : (uint16_t)v;
        fb[i] = f > 0xffff ? 0 : (uint16_t)f;
    }
    pthread_mutex_lock(&lock);
    for (unsigned j = 0; j < MG_SIZES_N; j++) {
        struct mg_sizes_ent *e = &sizes[(key + j) % MG_SIZES_N];
        const uint64_t k = __atomic_load_n(&e->key, __ATOMIC_ACQUIRE);
        if (k == key) { /* two pipelines of one label: the larger, and unknown wins */
            for (unsigned i = 0; i < 16; i++) {
                e->vb[i] = !e->vb[i] || !vb[i] ? 0 : e->vb[i] > vb[i] ? e->vb[i] : vb[i];
                e->fb[i] = !e->fb[i] || !fb[i] ? 0 : e->fb[i] > fb[i] ? e->fb[i] : fb[i];
            }
            break;
        }
        if (!k) {
            memcpy(e->vb, vb, sizeof vb);
            memcpy(e->fb, fb, sizeof fb);
            __atomic_store_n(&e->key, key, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&lock);
}

/* The frame file, made whole under a new name and then renamed into place. */
static int map_fb(void) {
    int ffd = open(MG_FB_NEW_PATH, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (ffd < 0 || ftruncate(ffd, MG_FB_SIZE)) {
        perror(MG_FB_PATH);
        if (ffd >= 0) close(ffd);
        return 1;
    }
    fchmod(ffd, 0666);
    uint8_t *m = mmap(NULL, MG_FB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ffd, 0);
    close(ffd);
    if (m == MAP_FAILED || rename(MG_FB_NEW_PATH, MG_FB_PATH)) {
        perror("mmap fb");
        if (m != MAP_FAILED) munmap(m, MG_FB_SIZE);
        return 1;
    }
    if (fb_map) munmap(fb_map, MG_FB_SIZE);
    fb_map = m;
    return 0;
}
#endif

static int dispatch(const struct mg_hdr *h, uint8_t *buf, struct mg_reply *rep) {
    int reply = 0;
    switch (h->type) {
    case MG_HELLO: {
        if (h->len != 0 && h->len != sizeof client_caps) return -1;
        client_caps = 0;
        if (h->len) memcpy(&client_caps, buf, sizeof client_caps);
#ifdef DESK_FRAMES
        client_caps &= MG_CAP_TEX_RELEASE | MG_CAP_SAME | MG_CAP_RING | MG_CAP_FRAMES | DESK_VIDEO | DESK_KEEP;
        if (!frames_offer((client_caps & MG_CAP_FRAMES) != 0)) client_caps &= ~MG_CAP_FRAMES;
#else
        client_caps &= MG_CAP_TEX_RELEASE | MG_CAP_SAME | MG_CAP_RING | DESK_VIDEO;
#endif
        memset(same_len, 0, sizeof same_len); /* MG_SAME starts again with each client */
        printf("client hello (texture release %s, unchanged constants %s)\n", client_caps & MG_CAP_TEX_RELEASE ? "enabled" : "disabled",
               client_caps & MG_CAP_SAME ? "as a flag" : "sent");
#if TARGET_ALTRA
        /* We start while the clock reads 1970, so macOS's tmp_cleaner deletes the file once the clock is set.
         * One client at a time: whoever mapped the old file has gone. */
        struct stat st;
        if (stat(MG_FB_PATH, &st) && errno == ENOENT) {
            printf("%s was deleted; making it again\n", MG_FB_PATH);
            if (map_fb()) return -1;
        }
#ifdef __APPLE__
        if ((client_caps & MG_CAP_RING) && (!ring || (stat(mg_ring, &st) && errno == ENOENT)) && map_ring()) printf("no %s\n", mg_ring);
        if (!ring) client_caps &= ~MG_CAP_RING;
        if (client_caps & MG_CAP_RING) {
            memset(ring, 0, sizeof *ring); /* the client starts writing at 0 once it has the reply */
            pthread_mutex_lock(&rq_mu);
            rq_shm = 1;
            pthread_mutex_unlock(&rq_mu);
        }
#else
        client_caps &= ~MG_CAP_RING;
#endif
        printf("requests through %s\n", client_caps & MG_CAP_RING ? "shared memory" : "the FIFO");
#endif
        memset(rep, 0, sizeof *rep);
        rep->draws = client_caps;
        reply = 1;
        break;
    }
    case MG_TEX_RELEASE: {
        uint64_t id;
        if (!(client_caps & MG_CAP_TEX_RELEASE) || h->len != sizeof id) return -1;
        memcpy(&id, buf, sizeof id);
        struct tex *e = tex_find(id);
        if (e) {
            tex_drop(e);
            textures_released++;
        }
        break;
    }
#if TARGET_ALTRA
    case MG_PIPE:
        if (h->len < 60000) on_pipe(buf, h->len);
        break;
#endif
#if TARGET_ALTRA
    case MG_COPY:
        if (h->len == sizeof(struct mg_copy)) on_copy((const struct mg_copy *)buf);
        break;
#ifdef DESK_FRAMES
    case MG_FRAME:
        if (h->len == sizeof(struct mg_frame)) on_frame((const struct mg_frame *)buf);
        break;
#endif
#if DESK_VIDEO
    case MG_VIDEO:
        if (h->len >= sizeof(struct mg_video)) on_video((const struct mg_video *)buf, buf + sizeof(struct mg_video), h->len - sizeof(struct mg_video));
        break;
#endif
    case MG_WHOLE: {
#ifdef DESK_DIRECT
        uint32_t surface;
        if (h->len != sizeof surface) return -1;
        memcpy(&surface, buf, sizeof surface);
        if (surface && surface == desk_surface) direct_whole();
#endif
        break;
    }
    case MG_MIPS: {
        uint64_t id;
        if (h->len != sizeof id) return -1;
        memcpy(&id, buf, sizeof id);
        on_mips(id);
        break;
    }
    case MG_COMPUTE:
        if (h->len >= sizeof(struct mg_compute)) {
            const struct mg_compute *c = (const struct mg_compute *)buf;
            size_t need = sizeof *c;
            for (unsigned i = 0; i < 16; i++) need += c->buf_len[i];
            if (need > h->len || !memchr(c->name, 0, sizeof c->name)) return -1;
            on_compute(c, buf + sizeof *c);
        }
        break;
#endif
    case MG_PASS:
        if (h->len >= sizeof(struct mg_pass)) on_pass((struct mg_pass *)buf, buf + sizeof(struct mg_pass));
        break;
    case MG_TEX:
        if (h->len >= sizeof(struct mg_tex)) {
            struct mg_tex *t = (struct mg_tex *)buf;
            if (h->len >= sizeof *t + t->len) on_tex(t, buf + sizeof *t);
        }
        break;
    case MG_DRAW:
        if (h->len >= sizeof(struct mg_draw)) {
            const struct mg_draw *draw = (const struct mg_draw *)buf;
            size_t need = (size_t)draw->ib_len + sizeof *draw;
            for (unsigned i = 0; i < 16; i++)
                need += (size_t)(draw->vb_len[i] & MG_SAME ? 0 : draw->vb_len[i]) +
                        (draw->fb_len[i] & MG_SAME ? 0 : draw->fb_len[i]);
            if (need > h->len || !memchr(draw->label, 0, sizeof draw->label)) return -1;
            draw = draw_unsame(draw, buf + sizeof *draw, h->len - sizeof *draw);
            if (draw) on_draw(draw, (const uint8_t *)(draw + 1));
        }
        break;
    case MG_PRESENT:
        if (h->len >= sizeof(struct mg_present)) {
            int shown_ahead = 0;
            on_present((struct mg_present *)buf, rep, &shown_ahead);
            reply = 1;
#ifdef WINDFALL_MIRROR
            if (!((struct mg_present *)buf)->dw && ((struct mg_present *)buf)->slot && mir.ack) {
                if (mirror_promised()) reply = 0; /* rq_scan() has answered it */
                mirror_settle(shown_ahead);
            }
#endif
#ifdef DESK_AHEAD
            if (!((struct mg_present *)buf)->dw) reply = ahead_settle((struct mg_present *)buf, rep, shown_ahead);
#endif
        }
        break;
    default:
        break;
    }
    return reply;
}

static int locks_itself(uint32_t type) {
#if TARGET_ALTRA
    if (type == MG_COMPUTE) return 1;
#endif
    return type == MG_DRAW;
}

/* Keep MG_REQ open for nonblocking client opens until the first request has bytes.
 * Then let client close (including a partial packet) produce EOF on the real reader. */
static int serve(int rfd, int fd, int keeper) {
    static uint8_t *buf;
    static size_t cap;
#if TARGET_ALTRA
    (void)rfd; /* the reader thread has it */
    pthread_mutex_lock(&rq_mu);
    while (rq_head == rq_tail && !rq_eof) pthread_cond_wait(&rq_cv, &rq_mu);
    int ready = rq_head != rq_tail;
    pthread_mutex_unlock(&rq_mu);
    close(keeper);
    if (!ready) return 0;
#else
    struct pollfd request = {.fd = rfd, .events = POLLIN};
    int ready;
    do {
        ready = poll(&request, 1, -1);
    } while (ready < 0 && errno == EINTR);
    close(keeper);
    if (ready < 0 || !(request.revents & POLLIN)) return 0;
#endif
    int reset_pending = 0;
    for (;;) {
        struct mg_hdr h;
        if (read_full(rfd, &h, sizeof h)) return 0;
#if TARGET_ALTRA
        if (h.magic != MG_MAGIC || h.len > MG_TEX_MAX + (1u << 20)) {
#else
        if (h.magic != MG_MAGIC || h.len > (96u << 20)) {
#endif
            printf("bad request header (magic %08x len %u)\n", h.magic, h.len);
            return 1;
        }
        if (h.len > cap) {
            free(buf);
            buf = malloc(h.len);
            cap = buf ? h.len : 0;
            if (!buf) return 1;
        }
        if (h.len && read_full(rfd, buf, h.len)) return 0;
#if TARGET_ALTRA
        if (h.type < 16) tm_req_n[h.type]++, tm_req_bytes[h.type] += sizeof h + h.len;
        if (rec_file) {
            fwrite(&h, sizeof h, 1, rec_file);
            const size_t kept = rec_small && (h.type == MG_TEX || h.type == MG_VIDEO) && h.len > 4u << 20 ? 4096 : h.len;
            fwrite(buf, 1, kept, rec_file);
            if (kept < h.len && fseeko(rec_file, (off_t)(h.len - kept), SEEK_CUR)) rec_left = -1;
            rec_left -= (long long)(sizeof h + kept), rec_room -= (long long)(sizeof h + h.len);
            if (h.type == MG_PRESENT) fflush(rec_file); /* launchd's bootout kills the job: keep whole frames on disk */
            if (rec_left < 0 || rec_room < 0 || ferror(rec_file)) {
                fclose(rec_file);
                rec_file = NULL;
                printf("recording ended\n");
            }
        }
#endif
        struct mg_reply rep;
        int reply;
        if (h.type == MG_HELLO) {
            /* Answer without waiting on compilation. Discard old GPU resources before the next command. */
            reply = dispatch(&h, buf, &rep);
            reset_pending = 1;
        } else {
            if (reset_pending) {
                pipe_enter();
                reset_state();
                pipe_leave();
                reset_pending = 0;
            }
            if (!locks_itself(h.type)) pipe_enter();
#if TARGET_ALTRA
            const double td = now_ms();
#endif
            reply = dispatch(&h, buf, &rep);
#if TARGET_ALTRA
            if (h.type != MG_PRESENT) tm_busy += now_ms() - td;
            else if (tm_last >= td) { /* a screen present, not a copy for the CPU */
                tm_pres = now_ms() - td;
                if (tm_pres > 50)
                    printf("slow present #%llu: %.1f ms, draws' wait %.1f, scanout %.1f\n", (unsigned long long)frame_no,
                           tm_pres, tm_pwait, tm_pscan);
            }
#endif
            if (!locks_itself(h.type)) pipe_leave();
        }
        if (reply < 0) return 1;
        if (reply) {
            struct mg_hdr rh = {MG_MAGIC, MG_REPLY, sizeof rep, h.seq};
            if (write_full(fd, &rh, sizeof rh) || write_full(fd, &rep, sizeof rep)) return 0;
        }
#if TARGET_ALTRA && (defined(GALLIUM_RADEONSI) || defined(WINDFALL_NVK))
        if (vga_due) {
            pipe_enter();
            vga_send(vga_due);
            pipe_leave();
            vga_due = NULL;
        }
#endif
    }
}

static void crash(int sig, siginfo_t *si, void *uc) {
    char b[240];
    const ucontext_t *u = uc;
    const _STRUCT_ARM_THREAD_STATE64 *r = &u->uc_mcontext->__ss;
    int n = snprintf(b, sizeof b, "\nCRASH sig=%d addr=%p pc=%p lr=%p\n", sig, si->si_addr,
                     (void *)arm_thread_state64_get_pc(*r), (void *)arm_thread_state64_get_lr(*r));
    write(1, b, (size_t)n);
    void *bt[40];
    int k = backtrace(bt, 40);
    backtrace_symbols_fd(bt, k, 1);
    _exit(128 + sig);
}

static int open_listener(void) {
    unlink(MG_REQ_PATH);
    unlink(MG_REP_PATH);
    if (mkfifo(MG_REQ_PATH, 0666) || mkfifo(MG_REP_PATH, 0666)) {
        perror("mkfifo");
        return -1;
    }
    chmod(MG_REQ_PATH, 0666);
    chmod(MG_REP_PATH, 0666);
    int keeper = open(MG_REQ_PATH, O_RDWR);
    if (keeper < 0) perror(MG_REQ_PATH);
    return keeper;
}

#if TARGET_ALTRA
int malum_appd(int argc, char **argv);

/* At a shutdown every process is asked to end at the same time, but WindowServer draws until its own end, and waits 10 s for
 * another renderer when this one has gone. So stay until it has closed the FIFOs, or for 5 s. */
static volatile sig_atomic_t has_client, asked_to_end;
static void end_as_asked(void) { /* by the signal, so that launchd starts another one if this isn't a shutdown */
    signal(SIGTERM, SIG_DFL);
    raise(SIGTERM);
}
static void on_term(int sig) {
    (void)sig;
    asked_to_end = 1;
    if (!has_client) end_as_asked();
    alarm(5);
}
#endif
int main(int argc, char **argv) {
#if TARGET_ALTRA
    unsigned warm_part = 0, warm_of = 0;
    if (argc > 4 && !strcmp(argv[1], "--warm")) {
        warm_part = (unsigned)atoi(argv[2]);
        warm_of = (unsigned)atoi(argv[3]);
        argc -= 3;
        argv += 3;
    }
    if (argc > 1 && argv[1][0] == '-') return malum_appd(argc, argv);
    mg_paths();
#endif
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) {
        fprintf(stderr, "usage: malum_gpud LIB.metallib MANIFEST\n");
        return 2;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
#if TARGET_ALTRA
    sa.sa_handler = on_term;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, NULL);
#endif

    unlink(MG_SOCK);
#if TARGET_ALTRA
    if (!warm_of) unlink(mg_ready); /* the renderer that draws the screen meanwhile keeps its files */
#endif
    int keeper = -1;
#if TARGET_ALTRA
    if (!warm_of)
#endif
        keeper = open_listener();
#if TARGET_ALTRA
    if (keeper < 0 && !warm_of) return 1;
#else
    if (keeper < 0) return 1;
#endif

#if TARGET_ALTRA
    if (!warm_of) setenv("AC_WINDFALL_URGENT", "1", 0); /* this one draws the screen: ahead of the apps' work */
#endif
    char why[512] = "";
    dev = rwa_device_open(why, sizeof why);
    if (!dev) {
        printf("device_open: %s\n", why);
        return 1;
    }
    printf("device: %s\n", rwa_device_name(dev));
#if TARGET_ALTRA
    rec_small = getenv("MALUM_GPU_RECORD_SMALL") != NULL;
    if (getenv("MALUM_GPU_RECORD")) {
        char path[1024];
        snprintf(path, sizeof path, rec_small ? "%s.%d" : "%s", getenv("MALUM_GPU_RECORD"), (int)getpid());
        rec_file = fopen(path, "wb");
    }
#endif
#if TARGET_ALTRA
    for (int i = 3; i < argc; i++) /* more libraries, e.g. SkyLight's: WindowServer draws with those shaders too */
        if (load_manifest(argv[i], NULL)) return 1;
#endif
    if (load_manifest(argv[1], argv[2])) return 1;

#if TARGET_ALTRA
    state_open(argv[2]);
    if (warm_of) {
        rwa_set_pipe_lock(pipe_enter, pipe_leave);
        if (start_pipeline_worker(0)) return 1;
        return warm_states(warm_part, warm_of);
    }
    map_sizes();
    if (map_fb()) return 1;
#else
    int ffd = open(MG_FB_PATH, O_RDWR | O_CREAT, 0666);
    if (ffd < 0 || ftruncate(ffd, MG_FB_SIZE)) {
        perror(MG_FB_PATH);
        return 1;
    }
    fchmod(ffd, 0666);
    fb_map = mmap(NULL, MG_FB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ffd, 0);
    if (fb_map == MAP_FAILED) {
        perror("mmap fb");
        return 1;
    }

    close(ffd);
#endif
    rwa_set_pipe_lock(pipe_enter, pipe_leave);
#if TARGET_ALTRA
    rwa_draw_wait(getenv("MALUM_GPU_SYNC") != NULL); /* finish() waits, once for all draws */
#endif
    if (start_pipeline_worker(1)) return 1;
#if TARGET_ALTRA
    int ready = open(mg_ready, O_WRONLY | O_CREAT, 0644);
    if (ready >= 0) close(ready);
#endif
    printf("listening on %s / %s\n", MG_REQ_PATH, MG_REP_PATH);
    for (;;) {
        int rq = open(MG_REQ_PATH, O_RDONLY);
        if (rq < 0) {
            perror(MG_REQ_PATH);
            return 1;
        }
        int rp;
        do {
            rp = open(MG_REP_PATH, O_WRONLY);
        } while (rp < 0 && errno == EINTR);
        if (rp < 0) {
            perror(MG_REP_PATH);
            return 1;
        }
        printf("client connected\n");
#if TARGET_ALTRA
        pthread_t reader;
#if defined(WINDFALL_MIRROR) || defined(DESK_AHEAD)
        rq_reply_fd = rp;
#endif
        if (rq_start(rq, &reader)) {
            perror("request reader");
            return 1;
        }
        has_client = 1;
        int broken = serve(rq, rp, keeper);
        has_client = 0;
        if (asked_to_end) end_as_asked();
        rq_end(reader);
#else
        int broken = serve(rq, rp, keeper);
#endif
        close(rp);
        close(rq);
        if (broken) {
            printf("request stream broken; reopening FIFOs\n");
            keeper = open_listener();
        } else {
            printf("client gone\n");
            keeper = open(MG_REQ_PATH, O_RDWR);
            if (keeper < 0) perror(MG_REQ_PATH);
        }
        if (keeper < 0) return 1;
    }
}
