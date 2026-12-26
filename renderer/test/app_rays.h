/*
 * SPDX-License-Identifier: MIT
 * Random scenes of acceleration structures, rays through them, and the search in double precision that says what they should
 * meet. For test_app_rays.c (the renderer alone, on llvmpipe) and app_rays_mac.m (through Metal, on any Mac). Both have before it
 * add(), which appends a command of malum_app_proto.h, rnd(), and RAYS_ID(), what an indirect instance names a structure by.
 */
#ifndef APP_RAYS_H
#define APP_RAYS_H
enum { ARENA = 1, ALL = 2, SCENE = 3, TARGET = 4, AS = 10, TOP = 40, TOP2, PACKED, KERNEL = 50, GROUND = 60 };
enum { SOUP, BALLS, MESH, ONE, EMPTY, SHAPES }; /* the primitive structures */
/* where things are in the arena */
#define AT_RAYS (1u << 20)
#define AT_HITS (2u << 20)
#define AT_SETTINGS 4096u
#define AT_SPHERES 65536u
#define AT_TABLE 1024u /* intersection functions */
#define TABLE_ENTRIES 6u
#define AT_INSTANCES (4u << 20)
#define AT_GEOMETRY (6u << 20)
#define AT_TEXELS (30u << 20)
#define RAYS 2048u
#define INSTANCES 60u
#define SIDE 90u /* of the mesh, in vertices */

struct ray { float o[3], tmin, d[3], tmax; };
struct settings { uint32_t winding, cull, geometry_cull, opacity_cull, opacity, mask, any; };
struct hit {
    uint32_t type;
    float t;
    uint32_t primitive, geometry, instance, user;
    float bary[2];
    uint32_t front, data;
    float to_object[4][3], to_world[4][3], origin[3], direction[3];
};
/* the scene as the search below sees it: in the object's space */
struct prim { double v[3][3]; uint32_t id, geometry, data; int box, opaque; };
static struct prim *prims[SHAPES];
static uint32_t n_prims[SHAPES], room[SHAPES];
struct instance { float m[12]; uint32_t options, mask, shape, user; };
static struct instance inst[INSTANCES];

static float f(double lo, double hi) { return (float)(lo + (hi - lo) * rand() / RAND_MAX); }
static struct prim *more(uint32_t shape) {
    if (n_prims[shape] == room[shape]) prims[shape] = realloc(prims[shape], (room[shape] = room[shape] * 2 + 64) * sizeof(struct prim));
    return memset(&prims[shape][n_prims[shape]++], 0, sizeof(struct prim));
}
static uint32_t at_geometry;
static void *place(uint8_t *mem, uint32_t bytes, struct ma_bind *b) {
    *b = (struct ma_bind){ALL, 0, at_geometry};
    void *p = mem + at_geometry;
    at_geometry = (at_geometry + bytes + 63) & ~63u;
    return p;
}
static uint16_t half(float x) { /* of numbers a half holds exactly */
    if (x == 0) return 0;
    int e;
    const float m = frexpf(fabsf(x), &e);
    return (uint16_t)((x < 0) << 15 | (e + 14) << 10 | ((uint32_t)(m * 2048) & 1023));
}
static struct ma_rays_build *build(uint32_t id, uint32_t geometries) {
    struct ma_rays *r = add(MA_RAYS, sizeof *r);
    r->id = id;
    struct ma_rays_build *b = add(MA_RAYS_BUILD, sizeof *b + geometries * sizeof(struct ma_rays_geometry));
    b->id = id, b->kind = MA_RAYS_GEOMETRIES, b->count = geometries;
    return b;
}

/* triangles anywhere, in two geometries: indexed floats; and halves in a row, moved by a matrix and not opaque */
static void soup(uint8_t *mem) {
    enum { VERTICES = 200, TRIANGLES = 220, LOOSE = 90 };
    struct ma_rays_geometry *g = (void *)(build(AS + SOUP, 2) + 1);
    g[0] = (struct ma_rays_geometry){.opaque = 1, .count = TRIANGLES, .format = 30, .stride = 20, .data_stride = 12, .data_size = 4};
    float *v = place(mem, VERTICES * 20, &g[0].vertices);
    uint16_t *x = place(mem, TRIANGLES * 6, &g[0].indices);
    uint32_t *d = place(mem, TRIANGLES * 12, &g[0].data);
    for (int i = 0; i < VERTICES; i++)
        for (int k = 0; k < 3; k++) v[5 * i + k] = f(-2, 2);
    for (uint32_t i = 0; i < TRIANGLES; i++) {
        struct prim *p = more(SOUP);
        p->id = i, p->opaque = 1, p->data = d[3 * i] = 7000 + i;
        for (int c = 0; c < 3; c++) {
            x[3 * i + c] = (uint16_t)rnd(VERTICES);
            for (int k = 0; k < 3; k++) p->v[c][k] = v[5 * x[3 * i + c] + k];
        }
    }
    g[1] = (struct ma_rays_geometry){.count = LOOSE, .format = 27, .data_size = 4};
    uint16_t *h = place(mem, LOOSE * 24, &g[1].vertices);
    float *m = place(mem, 48, &g[1].transform);
    d = place(mem, LOOSE * 4, &g[1].data);
    for (int k = 0; k < 12; k++) m[k] = f(-1, 1);
    for (uint32_t i = 0; i < LOOSE; i++) {
        struct prim *p = more(SOUP);
        p->id = i, p->geometry = 1, p->data = d[i] = 9000 + i;
        for (int c = 0; c < 3; c++) {
            float w[3];
            for (int k = 0; k < 3; k++) w[k] = (float)((int)rnd(4096) - 2048) / 1024, h[4 * (3 * i + c) + k] = half(w[k]);
            for (int k = 0; k < 3; k++) p->v[c][k] = m[k] * w[0] + m[3 + k] * w[1] + m[6 + k] * w[2] + m[9 + k];
        }
    }
}
static void balls(uint8_t *mem) {
    struct ma_rays_geometry *g = (void *)(build(AS + BALLS, 1) + 1);
    *g = (struct ma_rays_geometry){.boxes = 1, .count = 100, .stride = 32, .table_offset = 1};
    float *v = place(mem, 100 * 32, &g->vertices), *s = (void *)(mem + AT_SPHERES);
    for (uint32_t i = 0; i < 100; i++) {
        struct prim *p = more(BALLS);
        p->id = i, p->box = 1;
        const float r = s[4 * i + 3] = f(0.05, 0.4);
        for (int k = 0; k < 3; k++) {
            const float c = s[4 * i + k] = f(-2, 2);
            p->v[0][k] = v[8 * i + k] = c - r * 1.001f, p->v[1][k] = v[8 * i + 3 + k] = c + r * 1.001f;
        }
    }
}
/* a sheet of hills without a hole, whose edges and corners rays are aimed at; its corners' x and y are whole numbers */
static float hills[SIDE][SIDE];
static void mesh(uint8_t *mem) {
    struct ma_rays_geometry *g = (void *)(build(AS + MESH, 1) + 1);
    *g = (struct ma_rays_geometry){.opaque = 1, .count = 2 * (SIDE - 1) * (SIDE - 1), .format = 30, .index_wide = 1};
    float *v = place(mem, SIDE * SIDE * 12, &g->vertices);
    uint32_t *x = place(mem, g->count * 12, &g->indices);
    for (uint32_t j = 0; j < SIDE; j++)
        for (uint32_t i = 0; i < SIDE; i++) {
            float *w = &v[3 * (j * SIDE + i)];
            w[0] = (float)i, w[1] = (float)j, w[2] = hills[j][i] = f(0, 1.5);
        }
    for (uint32_t i = 0; i < g->count; i++) {
        const uint32_t q = i / 2 / (SIDE - 1) * SIDE + i / 2 % (SIDE - 1);
        const uint32_t c[2][3] = {{q, q + 1, q + SIDE}, {q + SIDE, q + 1, q + SIDE + 1}};
        struct prim *p = more(MESH);
        p->id = i, p->opaque = 1;
        for (int k = 0; k < 3; k++) {
            x[3 * i + k] = c[i & 1][k];
            for (int a = 0; a < 3; a++) p->v[k][a] = v[3 * c[i & 1][k] + a];
        }
    }
}
static void small(uint8_t *mem) {
    static const float corner[9] = {-1, -1, 0, 1, -1, 0, 0, 1, 0};
    struct ma_rays_geometry *g = (void *)(build(AS + ONE, 1) + 1);
    *g = (struct ma_rays_geometry){.opaque = 1, .count = 1, .format = 30};
    memcpy(place(mem, 36, &g->vertices), corner, 36);
    struct prim *p = more(ONE);
    p->opaque = 1;
    for (int k = 0; k < 9; k++) p->v[k / 3][k % 3] = corner[k];
    /* no geometry, or one without a triangle */
    if (rnd(2)) *(struct ma_rays_geometry *)(build(AS + EMPTY, 1) + 1) = (struct ma_rays_geometry){.format = 30};
    else build(AS + EMPTY, 0);
}
/* the instances, described in one of Metal's ways */
static void instances(uint8_t *mem, uint32_t top, uint32_t type) {
    static const uint32_t bytes[] = {64, 68, 0, 72};
    struct ma_rays_build *b = add(MA_RAYS_BUILD, sizeof *b + (type == 3 ? 0 : 4 * SHAPES));
    b->id = top, b->kind = MA_RAYS_INSTANCES, b->instances = INSTANCES, b->type = type, b->buffer = ALL, b->offset = AT_INSTANCES;
    b->stride = type ? bytes[type] + 4 * rnd(3) : 0;
    if (type != 3) {
        b->count = SHAPES;
        for (uint32_t i = 0; i < SHAPES; i++) ((uint32_t *)(b + 1))[i] = AS + SHAPES - 1 - i;
    }
    for (uint32_t i = 0; i < INSTANCES; i++) {
        uint8_t *to = mem + AT_INSTANCES + i * (b->stride ? b->stride : 64);
        const struct instance *n = &inst[i];
        const uint32_t index = SHAPES - 1 - n->shape;
        uint32_t w[6] = {n->options, n->mask, 2 * (n->shape % 3), index, n->user, 0};
        if (type == 3) w[3] = n->user, w[4] = (uint32_t)RAYS_ID(n->shape), w[5] = (uint32_t)((uint64_t)RAYS_ID(n->shape) >> 32);
        memcpy(to, n->m, 48);
        memcpy(to + 48, w, bytes[type] - 48);
    }
}
static void scatter(uint32_t type) {
    for (uint32_t i = 0; i < INSTANCES; i++) {
        struct instance *n = &inst[i];
        n->shape = i < SHAPES ? i : rnd(SHAPES);
        if (n->shape == MESH && rnd(3)) n->shape = SOUP;
        n->options = rnd(3) ? 0 : 1u << rnd(4);
        n->mask = 1u << rnd(8);
        n->user = type ? rnd(1u << 20) : 0;
        const float scale = n->shape == MESH ? 0.05f : 1;
        do
            for (int k = 0; k < 12; k++) n->m[k] = k < 9 ? f(-1, 1) * scale : f(-5, 5);
        while (fabsf(n->m[0] * (n->m[4] * n->m[8] - n->m[7] * n->m[5]) - n->m[3] * (n->m[1] * n->m[8] - n->m[7] * n->m[2]) +
                     n->m[6] * (n->m[1] * n->m[5] - n->m[4] * n->m[2])) < 0.2f * scale * scale * scale);
    }
}
static void aim(uint8_t *mem, double reach) {
    struct ray *r = (void *)(mem + AT_RAYS);
    for (uint32_t i = 0; i < RAYS; i++) {
        float to[3];
        for (int k = 0; k < 3; k++) r[i].o[k] = f(-reach, reach), to[k] = f(-reach / 2, reach / 2);
        for (int k = 0; k < 3; k++) r[i].d[k] = (to[k] - r[i].o[k]) * 0.25f;
        if (i % 7 == 0) /* along an axis */
            for (int k = 0; k < 3; k++) r[i].d[k] = k == (int)(i / 7 % 3) ? (i & 1 ? 1 : -1) : i & 2 ? 0.0f : -0.0f;
        r[i].tmin = i % 3 ? 0 : f(0, 3);
        r[i].tmax = i % 5 ? INFINITY : f(1, 6);
    }
}

/* ---- the search that looks at everything ---- */
struct found { struct hit h; double unsure; int close; }; /* close: rounding could change the answer; unsure: where the nearest hit is that it could make or take away */
static double dot(const double *a, const double *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void cross(const double *a, const double *b, double *o) {
    o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
}
/* whether a line passes a shape by, far from the sphere around it: only to be quicker */
static int passes(const double *o, const double *d, uint32_t shape) {
    static double middle[SHAPES][3], radius[SHAPES];
    static struct prim *of[SHAPES];
    if (of[shape] != prims[shape]) {
        double lo[3] = {1e9, 1e9, 1e9}, hi[3] = {-1e9, -1e9, -1e9};
        for (uint32_t i = 0; i < 3 * n_prims[shape]; i++)
            if (!prims[shape][i / 3].box || i % 3 < 2)
                for (int k = 0; k < 3; k++) lo[k] = fmin(lo[k], prims[shape][i / 3].v[i % 3][k]), hi[k] = fmax(hi[k], prims[shape][i / 3].v[i % 3][k]);
        radius[shape] = 0;
        for (int k = 0; k < 3; k++) middle[shape][k] = (lo[k] + hi[k]) / 2, radius[shape] += (hi[k] - lo[k]) * (hi[k] - lo[k]) / 4;
        of[shape] = prims[shape];
    }
    double w[3], x[3];
    for (int k = 0; k < 3; k++) w[k] = middle[shape][k] - o[k];
    cross(w, d, x);
    return dot(x, x) > 1.1 * radius[shape] * dot(d, d);
}
static const struct settings plain = {.mask = ~0u};
static void look(const double *o, const double *d, const struct ray *r, uint32_t shape, const struct instance *n, uint32_t number,
                 const struct settings *s, int judge, const float *spheres, struct found *best) {
    const uint32_t options = n ? n->options : 0;
    if (n_prims[shape] > 1000 && passes(o, d, shape)) return;
    for (uint32_t i = 0; i < n_prims[shape]; i++) {
        const struct prim *p = &prims[shape][i];
        int opaque = options & 4 ? 1 : options & 8 ? 0 : p->opaque, front = 0;
        if (s->opacity) opaque = s->opacity == 1;
        if (s->opacity_cull == (opaque ? 1u : 2u) || s->geometry_cull & (p->box ? 2 : 1) || (p->box && !judge)) continue;
        double t, u = 0, v = 0, edge = 1, blur = 1e-4; /* blur: how far the shader's floats may move the edge */
        if (p->box) {
            const float *c = &spheres[4 * p->id];
            const double q[3] = {o[0] - c[0], o[1] - c[1], o[2] - c[2]}, a = dot(d, d), b = dot(q, d);
            const double e = b * b - a * (dot(q, q) - (double)c[3] * c[3]);
            edge = e / (a * c[3] * c[3]);
            blur = 1e-6 * dot(q, q) / ((double)c[3] * c[3]);
            t = (-b - sqrt(fmax(e, 0))) / a;
        } else {
            double e1[3], e2[3], q[3], h[3], w[3];
            for (int k = 0; k < 3; k++) e1[k] = p->v[1][k] - p->v[0][k], e2[k] = p->v[2][k] - p->v[0][k], w[k] = o[k] - p->v[0][k];
            cross(d, e2, h);
            const double det = dot(e1, h);
            if (det == 0) continue;
            cross(w, e1, q);
            u = dot(w, h) / det, v = dot(d, q) / det, t = dot(e2, q) / det;
            edge = fmin(fmin(u, v), 1 - u - v);
            double nn[3];
            cross(e1, e2, nn);
            if (fabs(det) < 1e-4 * sqrt(dot(nn, nn) * dot(d, d))) { /* seen from its edge */
                if (edge > -0.1) best->unsure = r->tmin;
                continue;
            }
            blur = fmax(blur, 1e-5 * sqrt(dot(nn, nn) * dot(d, d)) / fabs(det));
            front = (dot(nn, d) < 0) != (s->winding || options & 2);
            if (s->cull == (front ? 1u : 2u) && !(options & 1)) continue;
            if (judge && !opaque && (p->id + number) & 1) continue;
        }
        if (edge < -blur) continue;
        const double near = 1e-4 * (1 + fabs(t));
        if (t < r->tmin - near || t > r->tmax + near) continue;
        if (edge < blur || fabs(t - r->tmin) < near || fabs(t - r->tmax) < near || fabs(t - best->h.t) < near) best->unsure = fmin(best->unsure, t);
        if (t >= best->h.t || edge < 0 || t < r->tmin) continue;
        best->h = (struct hit){.type = p->box ? 2 : 1, .t = (float)t, .primitive = p->id, .geometry = p->geometry, .instance = number,
                               .user = n ? n->user : 0, .bary = {(float)u, (float)v}, .front = (uint32_t)front, .data = p->data};
    }
}
static void to_object(const struct instance *n, const float *v, int point, double *out) {
    double c[3][3], x[3], w[3];
    for (int k = 0; k < 9; k++) c[k / 3][k % 3] = n->m[k];
    for (int k = 0; k < 3; k++) w[k] = v[k] - (point ? (double)n->m[9 + k] : 0);
    cross(c[1], c[2], x);
    const double det = dot(c[0], x);
    out[0] = dot(w, x) / det;
    cross(c[2], c[0], x), out[1] = dot(w, x) / det;
    cross(c[0], c[1], x), out[2] = dot(w, x) / det;
}
static struct found search(const struct ray *r, uint32_t shape, const struct settings *s, int judge, const float *spheres) {
    struct found best = {{.t = r->tmax}, INFINITY, 0};
    double o[3], d[3];
    if (shape != ~0u) {
        for (int k = 0; k < 3; k++) o[k] = r->o[k], d[k] = r->d[k];
        look(o, d, r, shape, NULL, 0, s, judge, spheres, &best);
    }
    for (uint32_t i = 0; i < INSTANCES && shape == ~0u; i++) {
        if (!(inst[i].mask & s->mask)) continue;
        to_object(&inst[i], r->o, 1, o), to_object(&inst[i], r->d, 0, d);
        look(o, d, r, inst[i].shape, &inst[i], i, s, judge, spheres, &best);
    }
    best.close = best.unsure < INFINITY && best.unsure < best.h.t + 1e-4 * (1 + fabs(best.unsure));
    return best;
}
static int off(float a, double b, double by) { return !(fabs(a - b) <= by * (1 + fabs(b))); }
enum { TRANSFORMS = 1, OBJECT_RAY = 2, DATA = 4, NO_NUMBERS = 8, QUERY = 16 };
/* how many rays the renderer has wrong; too many that can't be told are a broken test */
static int check(const char *what, const uint8_t *mem, uint32_t (*shape)(uint32_t), const struct settings *s, int flags) {
    const struct ray *r = (const void *)(mem + AT_RAYS);
    const struct hit *h = (const void *)(mem + AT_HITS);
    const float *spheres = (const void *)(mem + AT_SPHERES);
    unsigned wrong = 0, unclear = 0, hits = 0;
    for (uint32_t i = 0; i < RAYS; i++) {
        const struct found w = search(&r[i], shape ? shape(i) : ~0u, s, flags & QUERY, spheres);
        hits += w.h.type != 0;
        if (w.close) {
            unclear++;
            continue;
        }
        int bad = (h[i].type != 0) != (w.h.type != 0);
        if (!bad && w.h.type && !s->any)
            bad = h[i].type != w.h.type || off(h[i].t, w.h.t, 1e-3) ||
                  (!(flags & NO_NUMBERS) && (h[i].primitive != w.h.primitive || h[i].geometry != w.h.geometry || h[i].instance != w.h.instance ||
                                             h[i].user != w.h.user || h[i].front != w.h.front || off(h[i].bary[0], w.h.bary[0], 1e-2) ||
                                             off(h[i].bary[1], w.h.bary[1], 1e-2))) ||
                  (flags & DATA && h[i].data != w.h.data);
        if (!bad && w.h.type && flags & TRANSFORMS && !s->any) {
            const struct instance *n = &inst[h[i].instance];
            for (int k = 0; k < 12; k++) bad |= h[i].to_world[k / 3][k % 3] != n->m[k];
            for (int c = 0; c < 3; c++) { /* object to world, then back */
                double back[3];
                to_object(n, h[i].to_world[c], 0, back);
                for (int k = 0; k < 3; k++) {
                    const float *x = &h[i].to_object[0][k];
                    bad |= off(x[0] * n->m[3 * c] + x[3] * n->m[3 * c + 1] + x[6] * n->m[3 * c + 2], c == k, 1e-3) || off((float)back[k], c == k, 1e-3);
                }
            }
        }
        if (!bad && w.h.type && flags & OBJECT_RAY && !s->any) {
            double o[3], d[3];
            to_object(&inst[h[i].instance], r[i].o, 1, o), to_object(&inst[h[i].instance], r[i].d, 0, d);
            for (int k = 0; k < 3; k++) bad |= off(h[i].origin[k], o[k], 1e-2) || off(h[i].direction[k], d[k], 1e-2);
        }
        if (bad && !wrong++)
            printf("%s, ray %u: type %u t %g primitive %u of %u, instance %u user %u, at %g %g, front %u, data %u\n   instead of type %u t %g "
                   "primitive %u of %u, instance %u user %u, at %g %g, front %u, data %u\n", what, i, h[i].type, h[i].t, h[i].primitive,
                   h[i].geometry, h[i].instance, h[i].user, h[i].bary[0], h[i].bary[1], h[i].front, h[i].data, w.h.type, w.h.t,
                   w.h.primitive, w.h.geometry, w.h.instance, w.h.user, w.h.bary[0], w.h.bary[1], w.h.front, w.h.data);
    }
    if (wrong) printf("%s: %u of %u rays are wrong (%u hit something)\n", what, wrong, RAYS, hits);
    if (getenv("VERBOSE")) printf("%s: %u hit something, %u unclear, %u wrong\n", what, hits, unclear, wrong);
    if (unclear > RAYS / 5) return printf("%s: %u rays too close to tell: a broken test\n", what, unclear), 1;
    return wrong != 0;
}
#endif
