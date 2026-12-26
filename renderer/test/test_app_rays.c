/*
 * SPDX-License-Identifier: MIT
 * Ray tracing in the renderer of an app, on llvmpipe: acceleration structures of random geometry, and what Apple's own
 * compiler made of app_rays.metal shooting random rays through them, against a search in double precision that looks at every
 * triangle and box. Built and run by test_app_copies.sh.
 *   test_app_rays GPUD DIR SEED ROUNDS      DIR has a module for each function: closest.air and the rest
 */
#include <math.h>
#define ARENA_BYTES (32u << 20)
#include "app_side.h"

#define RAYS_ID(shape) (AS + (shape))
#include "app_rays.h"

/* ---- the renderer's side ---- */
static const char *const names[] = {"closest", "settings", "query", "scene", "sky", "ground", "judged", "even", "ball"};
enum { CLOSEST, SETTINGS, QUERIES, SCENES, SKY, GROUNDS, JUDGED, EVEN, BALL, FUNCTIONS };
enum { TABLE = 70 };
static uint8_t air[FUNCTIONS][100000];
static uint32_t n_air[FUNCTIONS];
static struct ma_dispatch *shoot(uint32_t kernel) {
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = KERNEL + kernel;
    d->s.buf[2] = (struct ma_bind){ALL, 0, AT_RAYS};
    d->s.buf[3] = (struct ma_bind){ALL, 0, AT_HITS};
    d->s.buf[4] = (struct ma_bind){ALL, 0, AT_SETTINGS};
    d->s.buf[5] = (struct ma_bind){ALL, 0, AT_SPHERES};
    d->size[0] = 32, d->groups[0] = RAYS / 32;
    d->size[1] = d->size[2] = d->groups[1] = d->groups[2] = 1;
    return d;
}
static void begin(uint8_t *mem) {
    memset(mem + AT_HITS, 0, RAYS * sizeof(struct hit));
    len = 0;
    add(MA_BEGIN, sizeof(struct ma_cmd));
}
static int end(struct side *s) {
    add(MA_END, sizeof(struct ma_cmd));
    return post(s);
}
static uint32_t soup_or_mesh(uint32_t i) { return i & 1 ? MESH : SOUP; }
static uint32_t only_soup(uint32_t i) { return (void)i, SOUP; }

/* rays at the mesh's edges and corners, from right above and from the side: each meets it */
static int no_holes(struct side *s) {
    struct ray *r = (void *)(s->mem + AT_RAYS);
    for (uint32_t i = 0; i < RAYS; i++) {
        const uint32_t x = 1 + rnd(SIDE - 3), y = 1 + rnd(SIDE - 3), k = rnd(3);
        const float a = k ? (float)rnd(65536) / 65536 : 0; /* a corner; on an edge along x, or on a square's diagonal */
        const float z = k == 2 ? hills[y][x + 1] * (1 - a) + hills[y + 1][x] * a : hills[y][x] * (1 - a) + hills[y][x + 1] * a;
        const float to[3] = {(float)x + (k == 2 ? 1 - a : a), (float)y + (k == 2 ? a : 0), z};
        const float from[3] = {i & 1 ? f(-0.5, 0.5) : 0, i & 1 ? f(-0.5, 0.5) : 0, f(3, 90)};
        for (int c = 0; c < 3; c++) r[i].o[c] = to[c] + from[c], r[i].d[c] = -from[c];
        r[i].tmin = 0, r[i].tmax = INFINITY;
    }
    *(uint32_t *)(s->mem + AT_SETTINGS) = 0;
    begin(s->mem);
    struct ma_dispatch *d = shoot(CLOSEST);
    d->s.buf[0].id = d->s.buf[1].id = AS + MESH;
    if (end(s)) return 1;
    const struct hit *h = (const void *)(s->mem + AT_HITS);
    for (uint32_t i = 0; i < RAYS; i++)
        if (h[i].type != 1) return printf("ray %u slipped through the mesh at %g %g\n", i, r[i].o[0] + r[i].d[0], r[i].o[1] + r[i].d[1]), 1;
    return 0;
}
/* structures copied, measured, built again smaller, empty, missing and never built; and builds that must be refused */
static int odd_ones(struct side *s) {
    begin(s->mem);
    struct ma_rays *r = add(MA_RAYS, sizeof *r);
    r->id = PACKED;
    struct ma_rays_copy *c = add(MA_RAYS_COPY, sizeof *c);
    c->src = AS + SOUP, c->dst = PACKED;
    struct ma_rays_size *z = add(MA_RAYS_SIZE, sizeof *z);
    z->id = AS + SOUP, z->buffer = ALL, z->offset = AT_SETTINGS + 256, z->wide = 1;
    struct ma_dispatch *d = shoot(CLOSEST);
    d->s.buf[0].id = PACKED;
    aim(s->mem, 4);
    *(uint32_t *)(s->mem + AT_SETTINGS) = 0;
    if (end(s) || check("a copy", s->mem, only_soup, &plain, DATA)) return 1;
    const uint64_t size = *(uint64_t *)(s->mem + AT_SETTINGS + 256);
    if (size < n_prims[SOUP] * 48 || size > ma_rays_most(n_prims[SOUP], 16 * n_prims[SOUP], 0)) return printf("a structure of %llu bytes\n", (unsigned long long)size), 1;

    static const uint32_t nothing[] = {AS + EMPTY, 0, TOP2};
    for (int i = 0; i < 3; i++) {
        begin(s->mem);
        if (i == 2) r = add(MA_RAYS, sizeof *r), r->id = TOP2;
        d = shoot(i == 2 ? SETTINGS : CLOSEST);
        d->s.buf[0].id = nothing[i];
        if (end(s)) return 1;
        for (uint32_t k = 0; k < RAYS; k++)
            if (((struct hit *)(s->mem + AT_HITS))[k].type) return printf("a hit where there is nothing (%d)\n", i), 1;
    }
    printf("three refusals follow, as they should: ");
    for (int i = 0; i < 3; i++) {
        begin(s->mem);
        struct ma_rays_build *b = add(MA_RAYS_BUILD, sizeof *b + sizeof(struct ma_rays_geometry));
        struct ma_rays_geometry *g = (void *)(b + 1);
        b->id = PACKED, b->count = 1;
        *g = (struct ma_rays_geometry){.count = 1000, .format = i == 1 ? 33 : 30, .vertices = {ALL, 0, i ? 0 : ARENA_BYTES - 36000 + 4}};
        if (i == 2) b->kind = MA_RAYS_INSTANCES, b->count = 0, b->instances = 1u << 20, b->buffer = ALL;
        if (end(s) != 1) return 1;
    }
    return 0;
}
/* a kernel with two functions linked into it, and a table of them: the triangles' at even places, the boxes' at odd ones */
static int functions(struct side *s) {
    len = 0;
    struct ma_compute_pipe *c = add(MA_COMPUTE_PIPE, sizeof *c + n_air[JUDGED]);
    c->id = KERNEL + JUDGED;
    code(&c->code, names[JUDGED], n_air[JUDGED], NULL, 0);
    memcpy(c + 1, air[JUDGED], n_air[JUDGED]);
    for (int k = EVEN; k <= BALL; k++) linked(&c->h, &c->code, names[k], air[k], n_air[k]);
    for (uint64_t k = 0; k < TABLE_ENTRIES; k++) ((uint64_t *)(s->mem + AT_TABLE))[k] = 1 + k % 2;
    struct ma_buffer *b = add(MA_BUFFER, sizeof *b);
    b->id = TABLE, b->arena = ARENA, b->offset = AT_TABLE, b->size = 8 * TABLE_ENTRIES;
    struct ma_encode *e = add(MA_ENCODE, sizeof *e);
    e->into = TABLE, e->id = ALL, e->offset = AT_SPHERES;
    return post(s);
}
/* in an argument buffer, and with no more than the plug-in's MA_USE for it */
static int in_arguments(struct side *s) {
    const uint32_t n = n_air[SCENES];
    len = 0;
    struct ma_args *a = add(MA_ARGS, sizeof *a + n);
    a->code_len = n;
    strcpy(a->name, "scene");
    memcpy(a + 1, air[SCENES], n);
    if (post(s)) return 1;
    const struct ma_args_info *o = (const void *)s->data;
    if (o->count != 2 || o->member[0].kind || o->member[1].kind || o->length != 16)
        return printf("the argument buffer has other members than it should\n"), 1;
    aim(s->mem, 8);
    begin(s->mem);
    struct ma_buffer *b = add(MA_BUFFER, sizeof *b);
    b->id = SCENE, b->arena = ARENA, b->offset = 512, b->size = 64;
    struct ma_encode *e = add(MA_ENCODE, sizeof *e);
    e->into = SCENE, e->id = TOP;
    e = add(MA_ENCODE, sizeof *e);
    e->into = SCENE, e->member = 1, e->id = ALL, e->offset = AT_HITS;
    struct ma_use *u = add(MA_USE, sizeof *u);
    u->id = TOP;
    u = add(MA_USE, sizeof *u);
    u->id = ALL, u->write = 1;
    struct ma_dispatch *d = shoot(SCENES);
    memset(&d->s, 0, sizeof d->s);
    d->s.buf[0].id = SCENE;
    d->s.buf[2] = (struct ma_bind){ALL, 0, AT_RAYS};
    if (end(s) || check("an argument buffer", s->mem, NULL, &plain, NO_NUMBERS)) return 1;
    for (uint32_t i = 0; i < RAYS; i++)
        if (((struct hit *)(s->mem + AT_HITS))[i].instance != INSTANCES) return printf("another number of instances\n"), 1;
    return 0;
}
static int in_fragments(struct side *s) {
    const uint32_t vl = n_air[SKY], fl = n_air[GROUNDS];
    enum { PIXELS = 64 };
    len = 0;
    struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
    *t = (struct ma_texture){t->h, TARGET, 70, 2, PIXELS, PIXELS, 1, 1, 1, 1, 5, ALL, PIXELS * 4, AT_TEXELS};
    struct ma_render_pipe *p = add(MA_RENDER_PIPE, sizeof *p + vl + fl);
    p->id = GROUND, p->colors = 1, p->samples = 1;
    p->color[0] = (struct ma_blend){.format = 70, .mask = 15};
    code(&p->code, "sky", vl, "ground", fl);
    memcpy(p + 1, air[SKY], vl);
    memcpy((uint8_t *)(p + 1) + vl, air[GROUNDS], fl);
    if (post(s)) return 1;
    begin(s->mem);
    struct ma_pass *ps = add(MA_PASS, sizeof *ps);
    ps->colors = 1, ps->color[0].tex = TARGET, ps->color[0].clear = 1;
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = GROUND, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
    d->f.buf[1].id = TOP;
    if (end(s)) return 1;
    unsigned wrong = 0, hits = 0;
    for (uint32_t i = 0; i < PIXELS * PIXELS; i++) {
        const uint8_t *g = s->mem + AT_TEXELS + 4 * i;
        const struct ray r = {{(((float)(i % PIXELS) + 0.5f) / PIXELS * 2 - 1) * 4, (1 - ((float)(i / PIXELS) + 0.5f) / PIXELS * 2) * 4, 20}, 0, {0, 0, -1}, INFINITY};
        const struct found w = search(&r, ~0u, &plain, 0, NULL);
        hits += w.h.type != 0;
        if (!w.close && (w.h.type ? g[0] != w.h.instance + 1 || g[1] != 255 * w.h.front || g[2] : g[0] || g[1] || g[2] != 255)) wrong++;
    }
    if (hits < 100) return printf("the picture has %u hits: a broken test\n", hits), 1;
    return wrong ? printf("%u of %u pixels are wrong\n", wrong, PIXELS * PIXELS), 1 : 0;
}

int main(int argc, char **argv) {
    if (argc != 5) return fprintf(stderr, "usage: %s GPUD DIR SEED ROUNDS\n", argv[0]), 2;
    for (int i = 0; i < FUNCTIONS; i++) {
        char path[600];
        snprintf(path, sizeof path, "%s/%s.air", argv[2], names[i]);
        FILE *file = fopen(path, "rb");
        n_air[i] = file ? (uint32_t)fread(air[i], 1, sizeof air[i], file) : 0;
        if (!n_air[i] || n_air[i] == sizeof air[i]) return perror(path), 1;
        fclose(file);
    }
    const int seed = atoi(argv[3]), rounds = atoi(argv[4]), id = (getpid() % 100000) * 4 + 2000000;
    int rc = 0;
    srand((unsigned)seed);
    struct side s[2];
    for (int i = 0; i < 2; i++) start(&s[i], argv[1], id + 2 * i, i);
    for (int i = 0; i < 2 && !rc; i++) {
        uint8_t *mem = s[i].mem;
        memset(n_prims, 0, sizeof n_prims);
        at_geometry = AT_GEOMETRY;
        len = 0;
        struct ma_arena *a = add(MA_ARENA, sizeof *a);
        a->id = ARENA, a->surface = (uint32_t)(id + 2 * i + 1), a->size = ARENA_BYTES;
        struct ma_buffer *b = add(MA_BUFFER, sizeof *b);
        b->id = ALL, b->arena = ARENA, b->size = ARENA_BYTES;
        soup(mem), balls(mem), mesh(mem), small(mem);
        struct ma_rays *r = add(MA_RAYS, sizeof *r);
        r->id = TOP;
        rc = post(&s[i]);
        for (uint32_t k = 0; k < 4 && !rc; k++) {
            len = 0;
            struct ma_compute_pipe *c = add(MA_COMPUTE_PIPE, sizeof *c + n_air[k]);
            c->id = KERNEL + k;
            code(&c->code, names[k], n_air[k], NULL, 0);
            memcpy(c + 1, air[k], n_air[k]);
            rc = post(&s[i]);
        }
        rc = rc || functions(&s[i]) || no_holes(&s[i]) || odd_ones(&s[i]);
        for (int round = 0; round < rounds && !rc; round++) {
            aim(mem, 4);
            begin(mem);
            *(uint32_t *)(mem + AT_SETTINGS) = 1;
            struct ma_dispatch *d = shoot(CLOSEST);
            d->s.buf[0].id = AS + SOUP, d->s.buf[1].id = AS + MESH;
            struct settings *w = (void *)(mem + AT_SETTINGS), now;
            /* (the mesh has no data to compare) */
            if ((rc = end(&s[i]) || check("two structures", mem, soup_or_mesh, &plain, 0))) break;

            const uint32_t type = (uint32_t)round % 3 == 2 ? 3 : (uint32_t)round % 3;
            scatter(type);
            for (int k = 0; k < 3 && !rc; k++) {
                aim(mem, 8);
                now = *w = round ? (struct settings){rnd(2), rnd(3), rnd(4) ? 0 : 1u << rnd(2), rnd(3) ? 0 : 1 + rnd(2), rnd(3) ? 0 : 1 + rnd(2),
                                                     rnd(3) ? 255 : rnd(256), !rnd(5)} : plain;
                begin(mem);
                if (!k) instances(mem, TOP, type);
                d = shoot(k == 2 ? JUDGED : k ? QUERIES : SETTINGS);
                d->s.buf[0].id = TOP;
                if (k == 2) d->s.buf[6].id = TABLE;
                rc = end(&s[i]) || check(k == 2 ? "functions in a table" : k ? "a query" : "an intersector", mem, NULL, &now,
                                          TRANSFORMS | (k ? QUERY : 0) | (k == 1 ? OBJECT_RAY : 0));
                if (rc) printf("   round %d, winding %u, cull %u, geometry %u, opacity %u, forced %u, mask %x, any %u\n", round, now.winding,
                               now.cull, now.geometry_cull, now.opacity_cull, now.opacity, now.mask, now.any);
            }
        }
        rc = rc || in_arguments(&s[i]) || in_fragments(&s[i]);
    }
    for (int i = 0; i < 2; i++) {
        kill(s[i].pid, 9);
        waitpid(s[i].pid, NULL, 0);
        unshare(s[i].id);
        unshare(s[i].id + 1);
    }
    printf("seed %d, rays: %s\n", seed, rc ? "FAIL" : "PASS");
    return rc;
}
