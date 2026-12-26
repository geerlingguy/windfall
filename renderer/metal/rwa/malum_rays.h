/*
 * SPDX-License-Identifier: MIT
 * Building the acceleration structures that apps' shaders trace rays through (air_rays.h has their layout), on the CPU: a
 * binary hierarchy split by the surface area heuristic in bins, with threads for the large ones.
 */
#ifndef MALUM_RAYS_H
#define MALUM_RAYS_H
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "air_rays.h"

struct rays_box { float lo[3], hi[3]; };
struct rays_ref { struct rays_box b; uint32_t prim; };

static const struct rays_box rays_nothing = {{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
static inline void rays_grow(struct rays_box *b, const struct rays_box *by) {
    for (int k = 0; k < 3; k++) {
        if (by->lo[k] < b->lo[k]) b->lo[k] = by->lo[k];
        if (by->hi[k] > b->hi[k]) b->hi[k] = by->hi[k];
    }
}
static inline void rays_grow_point(struct rays_box *b, const float *p) {
    rays_grow(b, &(struct rays_box){{p[0], p[1], p[2]}, {p[0], p[1], p[2]}});
}
static inline float rays_area(const struct rays_box *b) {
    const float x = b->hi[0] - b->lo[0], y = b->hi[1] - b->lo[1], z = b->hi[2] - b->lo[2];
    return x < 0 ? 0 : x * y + y * z + z * x;
}
static inline float rays_middle(const struct rays_ref *r, int axis) { return r->b.lo[axis] * 0.5f + r->b.hi[axis] * 0.5f; }

struct rays_build {
    struct rays_ref *refs;
    struct air_rays_node *nodes; /* one fewer than refs: a range's node is where the range starts, or right after its parent */
    uint32_t leaf;               /* primitives in one; 1 for instances, whose leaves are their numbers */
};
struct rays_task {
    struct rays_build *w;
    uint32_t first, count, node, parent;
    int level, threads;
};

/* how many leaves of a range, split in halves, are still too many for the levels left */
static inline int rays_halves(uint32_t count, uint32_t leaf) {
    int n = 0;
    for (uint64_t room = leaf; room < count; room *= 2) n++;
    return n;
}

static int rays_by_middle(const struct rays_ref *a, float middle, const struct rays_ref *b, float other) {
    return middle != other ? middle < other : a->prim < b->prim;
}
/* the refs in two halves by the middles along an axis, as nth_element does it; equal middles go by number, so it always ends */
static void rays_halve(struct rays_ref *r, uint32_t n, uint32_t at, int axis) {
    int64_t lo = 0, hi = (int64_t)n - 1;
    while (lo < hi) {
        const struct rays_ref p = r[lo + (hi - lo) / 2];
        const float pm = rays_middle(&p, axis);
        int64_t i = lo, j = hi;
        while (i <= j) {
            while (rays_by_middle(&r[i], rays_middle(&r[i], axis), &p, pm)) i++;
            while (rays_by_middle(&p, pm, &r[j], rays_middle(&r[j], axis))) j--;
            if (i <= j) {
                const struct rays_ref t = r[i];
                r[i++] = r[j], r[j--] = t;
            }
        }
        if ((int64_t)at <= j) hi = j;
        else if ((int64_t)at >= i) lo = i;
        else break;
    }
}

#define RAYS_BINS 16
/* where to split a range: how many of its refs go left (they are moved there), or 0 for a leaf */
static uint32_t rays_split(struct rays_build *w, struct rays_ref *r, uint32_t n, int levels_left) {
    if (n <= 1) return 0;
    struct rays_box all = rays_nothing, mid = rays_nothing;
    for (uint32_t i = 0; i < n; i++) {
        const float m[3] = {rays_middle(&r[i], 0), rays_middle(&r[i], 1), rays_middle(&r[i], 2)};
        rays_grow(&all, &r[i].b);
        rays_grow_point(&mid, m);
    }
    int widest = 0;
    for (int k = 1; k < 3; k++)
        if (mid.hi[k] - mid.lo[k] > mid.hi[widest] - mid.lo[widest]) widest = k;
    const int may_leaf = n <= w->leaf;
    /* the halves must fit below: near the last level only an even split does */
    if (rays_halves(n, w->leaf) >= levels_left || !(mid.hi[widest] > mid.lo[widest])) {
        if (may_leaf) return 0;
        rays_halve(r, n, n / 2, widest);
        return n / 2;
    }
    float best = may_leaf ? rays_area(&all) * (float)n : INFINITY; /* a node costs as much as a primitive */
    int axis = -1, bin = 0;
    for (int k = 0; k < 3; k++) {
        const float width = mid.hi[k] - mid.lo[k], scale = RAYS_BINS / width;
        if (!(width > 0) || !isfinite(scale)) continue;
        struct rays_box box[RAYS_BINS], from_right[RAYS_BINS];
        uint32_t count[RAYS_BINS] = {0};
        for (int i = 0; i < RAYS_BINS; i++) box[i] = rays_nothing;
        for (uint32_t i = 0; i < n; i++) {
            int b = (int)((rays_middle(&r[i], k) - mid.lo[k]) * scale);
            if (b > RAYS_BINS - 1) b = RAYS_BINS - 1;
            count[b]++;
            rays_grow(&box[b], &r[i].b);
        }
        from_right[RAYS_BINS - 1] = box[RAYS_BINS - 1];
        for (int i = RAYS_BINS - 2; i > 0; i--) {
            from_right[i] = box[i];
            rays_grow(&from_right[i], &from_right[i + 1]);
        }
        struct rays_box left = rays_nothing;
        uint32_t on_left = 0;
        for (int i = 0; i < RAYS_BINS - 1; i++) {
            rays_grow(&left, &box[i]);
            on_left += count[i];
            if (!on_left || on_left == n) continue;
            const float cost = rays_area(&all) + rays_area(&left) * (float)on_left + rays_area(&from_right[i + 1]) * (float)(n - on_left);
            if (cost < best) best = cost, axis = k, bin = i;
        }
    }
    if (axis < 0) {
        if (may_leaf) return 0;
        rays_halve(r, n, n / 2, widest);
        return n / 2;
    }
    const float scale = RAYS_BINS / (mid.hi[axis] - mid.lo[axis]);
    uint32_t left = 0;
    for (uint32_t i = 0; i < n; i++) {
        int b = (int)((rays_middle(&r[i], axis) - mid.lo[axis]) * scale);
        if (b > RAYS_BINS - 1) b = RAYS_BINS - 1;
        if (b <= bin) {
            const struct rays_ref t = r[i];
            r[i] = r[left], r[left++] = t;
        }
    }
    const uint32_t most = left > n - left ? left : n - left;
    if (rays_halves(most, w->leaf) > levels_left - 1) { /* too uneven for the levels below */
        rays_halve(r, n, n / 2, axis);
        return n / 2;
    }
    return left;
}

static struct rays_box rays_bounds(const struct rays_ref *r, uint32_t n) {
    struct rays_box b = rays_nothing;
    for (uint32_t i = 0; i < n; i++) rays_grow(&b, &r[i].b);
    return b;
}

/* a range that is more than a leaf, or the root: its node, then its children */
static void *rays_range(void *arg) {
    struct rays_task t = *(struct rays_task *)arg;
    struct rays_build *w = t.w;
    struct rays_ref *r = w->refs + t.first;
    struct air_rays_node *n = &w->nodes[t.node];
    /* the root is never a leaf: with one's worth of primitives they are its first child */
    uint32_t left = rays_split(w, r, t.count, AIR_RAYS_LEVELS - t.level);
    if (!left) left = t.count;
    const uint32_t first[2] = {t.first, t.first + left}, count[2] = {left, t.count - left};
    struct rays_task below[2];
    int go[2] = {0, 0};
    n->parent = t.parent;
    n->pad = 0;
    for (int c = 0; c < 2; c++) {
        const struct rays_box b = rays_bounds(w->refs + first[c], count[c]);
        memcpy(c ? n->lo1 : n->lo0, b.lo, 12);
        memcpy(c ? n->hi1 : n->hi0, b.hi, 12);
        uint32_t *child = c ? &n->child1 : &n->child0;
        if (!count[c]) {
            *child = AIR_RAYS_NO_CHILD;
            continue;
        }
        const int leaf = count[c] == 1 || (count[c] <= w->leaf && !rays_split(w, w->refs + first[c], count[c], AIR_RAYS_LEVELS - t.level - 1));
        if (leaf) {
            *child = AIR_RAYS_IS_LEAF | (w->leaf == 1 ? w->refs[first[c]].prim : first[c] << AIR_RAYS_COUNT_BITS | count[c]);
            continue;
        }
        *child = c ? t.node + left : t.node + 1; /* the first child's range has at most left - 1 nodes */
        below[c] = (struct rays_task){w, first[c], count[c], *child, t.node, t.level + 1, t.threads / 2};
        go[c] = 1;
    }
    pthread_t other;
    int started = go[0] && go[1] && t.threads > 1 && t.count > 20000 && !pthread_create(&other, NULL, rays_range, &below[1]);
    if (go[0]) rays_range(&below[0]);
    if (started) pthread_join(other, NULL);
    else if (go[1]) rays_range(&below[1]);
    return NULL;
}

/* the nodes that are used, moved together in the order they are found: parents come before children */
static uint32_t rays_pack(struct air_rays_node *to, const struct air_rays_node *from) {
    struct { uint32_t at, parent; int side; } stack[2 * AIR_RAYS_LEVELS + 2];
    int depth = 0;
    uint32_t n = 0;
    stack[depth].at = 0, stack[depth].parent = 0, stack[depth++].side = -1;
    while (depth) {
        depth--;
        const uint32_t at = stack[depth].at, parent = stack[depth].parent;
        const int side = stack[depth].side;
        to[n] = from[at];
        to[n].parent = parent;
        if (side == 0) to[parent].child0 = n;
        if (side == 1) to[parent].child1 = n;
        for (int c = 1; c >= 0; c--) {
            const uint32_t child = c ? from[at].child1 : from[at].child0;
            if (child & AIR_RAYS_IS_LEAF) continue;
            stack[depth].at = child, stack[depth].parent = n, stack[depth++].side = c;
        }
        n++;
    }
    return n;
}

/* ---- what is built ---- */
enum { RAYS_FLOAT, RAYS_HALF, RAYS_SNORM16, RAYS_UNORM16, RAYS_SNORM8, RAYS_UNORM8, RAYS_SNORM10, RAYS_UNORM10 };
/* a vertex format in Metal's numbers (MTLAttributeFormat); false for one that vertices can't have */
static int rays_format(uint32_t format, int *kind, int *components, uint32_t *bytes) {
    static const uint8_t f[][4] = {
        {7, RAYS_UNORM8, 2, 2}, {8, RAYS_UNORM8, 3, 3}, {9, RAYS_UNORM8, 4, 4}, {10, RAYS_SNORM8, 2, 2}, {11, RAYS_SNORM8, 3, 3},
        {12, RAYS_SNORM8, 4, 4}, {19, RAYS_UNORM16, 2, 4}, {20, RAYS_UNORM16, 3, 6}, {21, RAYS_UNORM16, 4, 8}, {22, RAYS_SNORM16, 2, 4},
        {23, RAYS_SNORM16, 3, 6}, {24, RAYS_SNORM16, 4, 8}, {25, RAYS_HALF, 2, 4}, {26, RAYS_HALF, 3, 6}, {27, RAYS_HALF, 4, 8},
        {29, RAYS_FLOAT, 2, 8}, {30, RAYS_FLOAT, 3, 12}, {31, RAYS_FLOAT, 4, 16}, {40, RAYS_SNORM10, 3, 4}, {41, RAYS_UNORM10, 3, 4}};
    for (size_t i = 0; i < sizeof f / sizeof *f; i++)
        if (f[i][0] == format) return *kind = f[i][1], *components = f[i][2], *bytes = f[i][3], 1;
    return 0;
}
static float rays_half(uint16_t h) {
    const uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = h >> 10 & 31, m = h & 0x3ff;
    union { uint32_t u; float f; } v;
    if (!e) return (sign ? -1.0f : 1.0f) * (float)m * 0x1p-24f;
    v.u = sign | (e == 31 ? 0xffu << 23 : (e + 112) << 23) | m << 13;
    return v.f;
}
static void rays_vertex(const uint8_t *p, int kind, int components, float out[3]) {
    out[0] = out[1] = out[2] = 0;
    if (kind == RAYS_SNORM10 || kind == RAYS_UNORM10) {
        uint32_t w;
        memcpy(&w, p, 4);
        for (int i = 0; i < 3; i++) {
            const uint32_t x = w >> (10 * i) & 1023;
            out[i] = kind == RAYS_UNORM10 ? (float)x / 1023.0f : fmaxf((float)((int32_t)(x << 22) >> 22) / 511.0f, -1.0f);
        }
        return;
    }
    for (int i = 0; i < components && i < 3; i++) {
        uint16_t w = 0;
        if (kind == RAYS_FLOAT) memcpy(&out[i], p + 4 * i, 4);
        else if (kind == RAYS_HALF || kind == RAYS_SNORM16 || kind == RAYS_UNORM16) memcpy(&w, p + 2 * i, 2);
        if (kind == RAYS_HALF) out[i] = rays_half(w);
        if (kind == RAYS_UNORM16) out[i] = (float)w / 65535.0f;
        if (kind == RAYS_SNORM16) out[i] = fmaxf((float)(int16_t)w / 32767.0f, -1.0f);
        if (kind == RAYS_UNORM8) out[i] = (float)p[i] / 255.0f;
        if (kind == RAYS_SNORM8) out[i] = fmaxf((float)(int8_t)p[i] / 127.0f, -1.0f);
    }
}

/* one geometry; the memory has been checked to hold all of it */
struct rays_geometry {
    int boxes, opaque;
    uint32_t count;          /* triangles or boxes */
    const uint8_t *vertices; /* or the boxes: two packed corners each */
    uint64_t vertex_count;   /* that fit: a triangle with an index past them is left out */
    uint32_t stride, format;
    const uint8_t *indices;  /* NULL: the vertices in order */
    int wide;                /* 32-bit indices */
    const uint8_t *transform; /* a packed 4x3 matrix of columns, or NULL */
    const uint8_t *data;     /* per primitive, or NULL */
    uint32_t data_stride, data_size;
    uint32_t table_offset;   /* of its intersection functions */
};
struct rays_instance {
    const float *columns; /* a packed 4x3 matrix */
    uint32_t mask, options, user_id, table_offset;
    uint32_t blas;        /* in the list of primitive structures; ~0 for none */
};

/* The build makes its result with this: `bytes` of zeroed memory, or NULL */
typedef uint8_t *(*rays_memory)(void *arg, size_t bytes);

static size_t rays_align(size_t n) { return (n + 63) & ~(size_t)63; }

static int rays_threads(uint32_t count) {
    return count < 20000 ? 1 : 8;
}
/* the hierarchy over the refs, reordered; its nodes' number, 0 when out of memory */
static uint32_t rays_hierarchy(struct rays_ref *refs, uint32_t count, uint32_t leaf, struct air_rays_node **out) {
    const size_t most = count > 2 ? count : 2;
    struct air_rays_node *loose = malloc(most * sizeof *loose), *nodes = malloc(most * sizeof *nodes);
    if (loose && nodes) {
        struct rays_build w = {refs, loose, leaf};
        struct rays_task t = {&w, 0, count, 0, 0, 1, rays_threads(count)};
        rays_range(&t);
        const uint32_t n = rays_pack(nodes, loose);
        free(loose);
        *out = nodes;
        return n;
    }
    free(loose);
    free(nodes);
    return 0;
}

/* NULL, or what is wrong */
static const char *rays_build_primitive(const struct rays_geometry *g, uint32_t geometries, rays_memory memory, void *arg) {
    uint64_t total = 0, extra = 0;
    int tables = 0;
    for (uint32_t i = 0; i < geometries; i++) {
        total += g[i].count;
        if (g[i].data) extra += (uint64_t)g[i].count * ((g[i].data_size + 15u) & ~15u);
        tables |= g[i].table_offset != 0;
    }
    if (total >= 1u << (31 - AIR_RAYS_COUNT_BITS)) return "too many primitives";
    struct rays_ref *refs = malloc((total + 1) * sizeof *refs);
    struct air_rays_prim *prims = malloc((total + 1) * sizeof *prims);
    struct air_rays_node *nodes = NULL;
    const char *wrong = !refs || !prims ? "out of memory" : NULL;
    uint32_t n = 0, n_nodes = 0;
    for (uint32_t i = 0; i < geometries && !wrong; i++) {
        int kind = RAYS_FLOAT, components = 3;
        uint32_t bytes;
        if (!g[i].count) continue;
        if (!g[i].boxes && !rays_format(g[i].format, &kind, &components, &bytes)) wrong = "vertices in a format they can't have";
        float m[12];
        if (g[i].transform) memcpy(m, g[i].transform, sizeof m);
        for (uint32_t k = 0; k < g[i].count && !wrong; k++) {
            struct air_rays_prim *p = &prims[n];
            *p = (struct air_rays_prim){.id = k, .geometry = i | (g[i].opaque ? 0 : AIR_RAYS_NON_OPAQUE) | (g[i].boxes ? AIR_RAYS_BOX : 0)};
            struct rays_box b = rays_nothing;
            if (g[i].boxes) {
                float c[6];
                memcpy(c, g[i].vertices + (size_t)g[i].stride * k, sizeof c);
                memcpy(p->v0, c, 12), memcpy(p->v1, c + 3, 12);
                memcpy(b.lo, c, 12), memcpy(b.hi, c + 3, 12);
                if (!(b.lo[0] <= b.hi[0] && b.lo[1] <= b.hi[1] && b.lo[2] <= b.hi[2])) continue;
            } else {
                int gone = 0;
                for (int c = 0; c < 3; c++) {
                    uint32_t at = 3 * k + (uint32_t)c;
                    uint16_t narrow;
                    if (g[i].indices && g[i].wide) memcpy(&at, g[i].indices + 4 * (size_t)at, 4);
                    else if (g[i].indices) memcpy(&narrow, g[i].indices + 2 * (size_t)at, 2), at = narrow;
                    float v[3], *to = c == 0 ? p->v0 : c == 1 ? p->v1 : p->v2;
                    if (at >= g[i].vertex_count) {
                        gone = 1;
                        break;
                    }
                    rays_vertex(g[i].vertices + (size_t)g[i].stride * at, kind, components, v);
                    for (int a = 0; a < 3; a++) to[a] = g[i].transform ? m[a] * v[0] + m[3 + a] * v[1] + m[6 + a] * v[2] + m[9 + a] : v[a];
                    /* a triangle with a corner that is no number is not there (Metal's way to leave one out) */
                    gone |= !isfinite(to[0]) || !isfinite(to[1]) || !isfinite(to[2]);
                    rays_grow_point(&b, to);
                }
                if (gone) continue;
            }
            refs[n] = (struct rays_ref){b, n};
            n++;
        }
    }
    if (!wrong && !(n_nodes = rays_hierarchy(refs, n, AIR_RAYS_LEAF, &nodes))) wrong = "out of memory";
    if (!wrong) {
        const size_t at_nodes = sizeof(struct air_rays_header), at_prims = rays_align(at_nodes + n_nodes * sizeof *nodes),
                     at_data = rays_align(at_prims + n * sizeof *prims), at_tables = at_data + extra,
                     size = at_tables + (tables ? 16 * (size_t)geometries : 0);
        uint8_t *out = size > UINT32_MAX - 64 ? NULL : memory(arg, rays_align(size));
        if (!out) wrong = size > UINT32_MAX - 64 ? "an acceleration structure over 4 GB" : "out of memory";
        else {
            struct air_rays_header h = {.magic = AIR_RAYS_PRIMITIVE, .nodes = (uint32_t)at_nodes, .prims = (uint32_t)at_prims, .count = n,
                                        .size_lo = (uint32_t)rays_align(size), .tables = tables ? (uint32_t)at_tables : 0};
            const struct rays_box all = rays_bounds(refs, n);
            memcpy(h.lo, all.lo, 12), memcpy(h.hi, all.hi, 12);
            memcpy(out, &h, sizeof h);
            memcpy(out + at_nodes, nodes, n_nodes * sizeof *nodes);
            for (uint32_t i = 0; tables && i < geometries; i++) memcpy(out + at_tables + 16 * (size_t)i, (uint32_t[4]){g[i].table_offset}, 16);
            size_t data = at_data;
            for (uint32_t i = 0; i < n; i++) {
                struct air_rays_prim p = prims[refs[i].prim];
                const struct rays_geometry *of = &g[p.geometry & AIR_RAYS_GEOMETRY];
                if (of->data) {
                    memcpy(out + data, of->data + (size_t)of->data_stride * p.id, of->data_size);
                    p.data = (uint32_t)data;
                    data += (of->data_size + 15u) & ~15u;
                }
                memcpy(out + at_prims + i * sizeof p, &p, sizeof p);
            }
        }
    }
    free(refs);
    free(prims);
    free(nodes);
    return wrong;
}

/* the inverse of a 4x3 matrix of columns, as rows; false when it has none */
static int rays_invert(const float *c, float out[3][4]) {
    const double a = c[0], b = c[3], d = c[6], e = c[1], f = c[4], g = c[7], h = c[2], i = c[5], j = c[8];
    const double det = a * (f * j - g * i) - b * (e * j - g * h) + d * (e * i - f * h);
    if (!(fabs(det) > 0) || !isfinite(det)) return 0;
    const double r[3][3] = {{(f * j - g * i) / det, (d * i - b * j) / det, (b * g - d * f) / det},
                            {(g * h - e * j) / det, (a * j - d * h) / det, (d * e - a * g) / det},
                            {(e * i - f * h) / det, (b * h - a * i) / det, (a * f - b * e) / det}};
    for (int k = 0; k < 3; k++) {
        for (int n = 0; n < 3; n++) out[k][n] = (float)(r[k][n] + 0.0); /* no -0 */
        out[k][3] = (float)-(r[k][0] * c[9] + r[k][1] * c[10] + r[k][2] * c[11]);
    }
    return 1;
}

/* A primitive structure for the instances: its bytes, and its size. One that is empty or missing can't be hit */
struct rays_blas { const uint8_t *p; size_t size; uint32_t at; int fresh; };
/* `same` says whether the memory may still hold blas[i] at blas[i].at from the last build; it is then not copied again */
static const char *rays_build_instance(const struct rays_instance *in, uint32_t count, struct rays_blas *blas, uint32_t n_blas,
                                       rays_memory memory, void *arg, int (*same)(void *arg, uint32_t i, uint32_t at)) {
    if (count >= 1u << 24) return "too many instances";
    struct rays_ref *refs = malloc((count + 1) * sizeof *refs);
    struct air_rays_instance *all = calloc(count + 1, sizeof *all);
    struct air_rays_node *nodes = NULL;
    const char *wrong = !refs || !all ? "out of memory" : NULL;
    uint32_t n = 0, n_nodes = 0;
    /* the nodes' room is the most they can need, so that nothing after them moves when only the instances do */
    const size_t at_nodes = sizeof(struct air_rays_header), at_all = at_nodes + (count > 1 ? count : 1) * sizeof *nodes;
    size_t size = rays_align(at_all + count * sizeof *all);
    for (uint32_t i = 0; i < n_blas; i++) {
        if (!blas[i].p) continue;
        blas[i].at = (uint32_t)size;
        size += rays_align(blas[i].size);
        if (size > UINT32_MAX - 64) wrong = "an acceleration structure over 4 GB";
    }
    for (uint32_t i = 0; i < count && !wrong; i++) {
        const float *c = in[i].columns;
        struct air_rays_instance *o = &all[i];
        o->mask = in[i].mask, o->options = in[i].options, o->user_id = in[i].user_id, o->table_offset = in[i].table_offset;
        for (int k = 0; k < 3; k++)
            for (int m = 0; m < 4; m++) o->to_world[k][m] = c[3 * m + k];
        const struct rays_blas *b = in[i].blas < n_blas && blas[in[i].blas].p ? &blas[in[i].blas] : NULL;
        if (!rays_invert(c, o->to_object) || !b) continue;
        o->blas = b->at;
        struct air_rays_header h;
        memcpy(&h, b->p, sizeof h);
        if (h.magic != AIR_RAYS_PRIMITIVE || h.lo[0] > h.hi[0]) continue;
        struct rays_box w;
        int finite = 1;
        for (int k = 0; k < 3; k++) {
            /* a little larger than it is: the ray is moved into the object's space, and rounded there */
            double lo = c[9 + k], hi = lo, big = fabs(lo);
            for (int m = 0; m < 3; m++) {
                const double x = (double)c[3 * m + k] * h.lo[m], y = (double)c[3 * m + k] * h.hi[m];
                lo += fmin(x, y), hi += fmax(x, y), big += fmax(fabs(x), fabs(y));
            }
            w.lo[k] = (float)(lo - big * 1e-6), w.hi[k] = (float)(hi + big * 1e-6);
            finite &= isfinite(w.lo[k]) && isfinite(w.hi[k]);
        }
        if (finite) refs[n++] = (struct rays_ref){w, i};
    }
    if (!wrong && !(n_nodes = rays_hierarchy(refs, n, 1, &nodes))) wrong = "out of memory";
    if (!wrong) {
        uint8_t *out = memory(arg, size);
        if (!out) wrong = "out of memory";
        else {
            struct air_rays_header h = {.magic = AIR_RAYS_INSTANCE, .nodes = (uint32_t)at_nodes, .instances = (uint32_t)at_all, .count = count,
                                        .size_lo = (uint32_t)size};
            const struct rays_box bounds = rays_bounds(refs, n);
            memcpy(h.lo, bounds.lo, 12), memcpy(h.hi, bounds.hi, 12);
            memcpy(out, &h, sizeof h);
            memcpy(out + at_nodes, nodes, n_nodes * sizeof *nodes);
            memcpy(out + at_all, all, count * sizeof *all);
            for (uint32_t i = 0; i < n_blas; i++)
                if (blas[i].p && !(same && same(arg, i, blas[i].at))) memcpy(out + blas[i].at, blas[i].p, blas[i].size);
        }
    }
    free(refs);
    free(all);
    free(nodes);
    return wrong;
}
#endif
