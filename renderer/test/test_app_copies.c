/*
 * SPDX-License-Identifier: MIT
 * The renderer of one app with a copy of the app's memory on its own side (as on the graphics card), against the same
 * renderer using that memory in place. Both run on llvmpipe on Linux, get the same random command buffers, and must
 * leave the same bytes in the app's memory after each. Built and run by test_app_copies.sh.
 *   test_app_copies GPUD DIR SEED ROUNDS      DIR has add.air, corner.air, plain.air, member.air, answers.air, detail.air and the rest
 */
#include <math.h>
#define ARENA_BYTES (4u << 20)
#include "app_side.h"
#include "malum_app_rates.h"

enum { ARENA = 1, BUF0 = 10, BUFS = 5, LINEAR = 20, CARD = 21, KERNEL = 30, DRAWS, BLENDS, SETS, ANSWERS, DETAIL, TRILINEAR, DEPTH, DEPTH_SMALL, TEXEL, PEEK = 60, STAGED, TINT, ORDERED, CUBIC, IMPULSE, ROW, ROW_IN, ROW_OUT, TILE, ALIAS, TILED, TILED_RAW, PRODUCT, GAPS, GAP_TEXELS, GAP_BLOCK, SAMPLES, LAYERS, CELLS, PATCHES, ENCODE, COMMANDS, MESHES, MESH_COMMANDS, SPREAD, SPREAD_COLOR, SPREAD_DEPTH, SPREAD_STENCIL, COUNT_UP, HANDLES, HANDLE_A, HANDLE_B, NUMBERS, CHOSEN, TABLE, TURNS, RATED, CHAIN, KEPT, LEGACY, LEGACY_ALPHA, SLOTS = 900, FAR, SLOT_IN, SLOT_OUT };
#define W 64u
#define H 48u
#define STRIDE 512u /* wider than a row: the padding is the app's */
/* offsets and sizes in the arena: a big buffer, one of odd size, small ones, and the window's texels */
static const uint64_t at[BUFS] = {0, 3u << 20, (3u << 20) + 65536, (3u << 20) + 131072, (3u << 20) + 262144};
static const uint64_t size[BUFS] = {(2u << 20) + 4096, 10007, 65536, 65536, STRIDE * H + 256};
enum { BIG, ODD, SMALL, POINTS, WINDOW };

static void setup(uint32_t surface, uint8_t (*air)[65536], const uint32_t *n) {
    len = 0;
    struct ma_arena *a = add(MA_ARENA, sizeof *a);
    a->id = ARENA, a->surface = surface, a->size = ARENA_BYTES;
    for (uint32_t i = 0; i < BUFS; i++) {
        struct ma_buffer *b = add(MA_BUFFER, sizeof *b);
        b->id = BUF0 + i, b->arena = ARENA, b->offset = at[i], b->size = size[i];
    }
    for (uint32_t i = 0; i < 2; i++) { /* as large as the window, and smaller */
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
        *t = (struct ma_texture){t->h, i ? DEPTH_SMALL : DEPTH, 252, 2, i ? W / 2 : W, i ? H - 1 : H, 1, 1, 1, 1, 5, 0, 0, 0};
    }
    for (uint32_t i = 0; i < 2; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
        *t = (struct ma_texture){t->h, i ? CARD : LINEAR, 80, 2, W, H, 1, 1, 1, 1, 5, i ? 0 : BUF0 + WINDOW, i ? 0 : STRIDE, i ? 0 : 128};
    }
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n[0]);
    k->id = KERNEL;
    code(&k->code, "add", n[0], NULL, 0);
    memcpy(k + 1, air[0], n[0]);
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[2]);
    r->id = DRAWS, r->colors = 1, r->samples = 1;
    r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&r->code, "corner", n[1], "plain", n[2]);
    memcpy(r + 1, air[1], n[1]);
    memcpy((uint8_t *)(r + 1) + n[1], air[2], n[2]);
    struct ma_render_pipe *b = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[2]);
    const struct ma_cmd h = b->h;
    memcpy(b, r, sizeof *r + n[1] + n[2]);
    b->h = h, b->id = BLENDS;
    b->color[0] = (struct ma_blend){80, 1, 0, 0, 13, 14, 13, 14, 15}; /* BlendAlpha, OneMinusBlendAlpha */
    struct ma_render_pipe *m = add(MA_RENDER_PIPE, sizeof *m + n[1] + n[3]);
    m->id = SETS, m->colors = 1, m->samples = 1;
    m->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&m->code, "corner", n[1], "member", n[3]);
    memcpy(m + 1, air[1], n[1]);
    memcpy((uint8_t *)(m + 1) + n[1], air[3], n[3]);
}

/* ---- random work: offsets are multiples of 4, or 16 where a shader reads vectors ---- */
static void dispatch(void) {
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    unsigned b = rnd(4) ? rnd(3) : POINTS + rnd(2), threads = 1 + rnd(b == BIG ? 200000 : 2000);
    d->pipe = KERNEL;
    uint64_t room = size[b] / 4 - threads;
    d->s.buf[0] = (struct ma_bind){BUF0 + b, 0, rnd(2) ? 0 : 4ull * rnd((uint32_t)room)};
    d->s.buf[1] = (struct ma_bind){BUF0 + (b == SMALL ? POINTS : SMALL), 0, 16ull * rnd(4000)}; /* another buffer: the kernel must not write its own constants */
    d->s.buf[7] = (struct ma_bind){BUF0 + BIG, 0, 0}; /* bound, but not the kernel's */
    d->size[0] = 1, d->size[1] = d->size[2] = 1;
    d->groups[0] = threads, d->groups[1] = d->groups[2] = 1;
    if (!rnd(3)) { /* one of 24 threadgroup sizes, more than the compiled kernels that are kept; the last group may be cut */
        d->size[0] = 1 + rnd(24);
        d->groups[0] = (threads + d->size[0] - 1) / d->size[0];
        d->threads[0] = threads, d->threads[1] = d->threads[2] = 1;
    } else if (!rnd(4)) { /* the count comes from a buffer, which a kernel may have written: kept small by a copy just before */
        d->groups[0] = 0;
        d->indirect = BUF0 + ODD;
        d->indirect_offset = 4000;
        struct ma_dispatch keep = *d;
        len -= (uint32_t)((sizeof *d + 7) & ~7ul);
        for (unsigned i = 0; i < 3; i++) {
            struct ma_copy *f = add(MA_FILL, sizeof *f);
            f->dst = BUF0 + ODD, f->dst_offset = 4000 + 4 * i, f->bytes = 4, f->value = 0;
            f = add(MA_FILL, sizeof *f);
            f->dst = BUF0 + ODD, f->dst_offset = 4000 + 4 * i, f->bytes = 1, f->value = i ? 1 : 1 + rnd(200); /* one thread for each word */
        }
        *(struct ma_dispatch *)add(MA_DISPATCH, sizeof keep) = keep;
    }
}
static void copy(void) {
    struct ma_copy *c;
    unsigned s = rnd(BUFS), d = rnd(BUFS - 1), t = LINEAR + rnd(2);
    uint32_t w = 1 + rnd(W), h = 1 + rnd(H), x = rnd(W - w + 1), y = rnd(H - h + 1);
    switch (rnd(5)) {
    case 0:
        c = add(MA_COPY_BB, sizeof *c);
        c->src = BUF0 + s, c->dst = BUF0 + d, c->bytes = 1 + rnd(9000);
        c->src_offset = rnd((uint32_t)(size[s] - c->bytes)), c->dst_offset = rnd((uint32_t)(size[d] - c->bytes));
        break;
    case 1:
        c = add(MA_FILL, sizeof *c);
        c->dst = BUF0 + d, c->bytes = 1 + rnd(9000), c->value = rnd(256);
        c->dst_offset = rnd((uint32_t)(size[d] - c->bytes));
        break;
    case 2:
    case 3:
        c = add(rnd(2) ? MA_COPY_BT : MA_COPY_TB, sizeof *c);
        c->src = c->h.type == MA_COPY_BT ? BUF0 + BIG : t, c->dst = c->h.type == MA_COPY_BT ? t : BUF0 + BIG;
        *(c->h.type == MA_COPY_BT ? &c->src_offset : &c->dst_offset) = 4ull * rnd(100000);
        c->row = W * 4, c->image = c->row * h;
        c->size[0] = w, c->size[1] = h, c->size[2] = 1;
        (c->h.type == MA_COPY_BT ? c->dst_origin : c->src_origin)[0] = x;
        (c->h.type == MA_COPY_BT ? c->dst_origin : c->src_origin)[1] = y;
        break;
    default:
        c = add(MA_COPY_TT, sizeof *c);
        c->src = t, c->dst = LINEAR + CARD - t;
        c->size[0] = w, c->size[1] = h, c->size[2] = 1;
        c->dst_origin[0] = x, c->dst_origin[1] = y;
    }
}
static void pass(void) {
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->colors = 1;
    p->color[0].tex = LINEAR + rnd(2);
    p->color[0].clear = rnd(2);
    for (int i = 0; i < 4; i++) p->color[0].color[i] = (float)rnd(5) / 4;
    if (!rnd(3)) { /* only clears, no larger than the depth texture: the rest of the window has to stay */
        p->depth = DEPTH + rnd(2), p->clear_depth = rnd(2), p->depth_value = 0.5f;
        return;
    }
    for (uint32_t n = rnd(4); n; n--) {
        struct ma_draw *d = add(MA_DRAW, sizeof *d);
        d->pipe = DRAWS, d->prim = 3, d->instances = 1, d->index_type = ~0u;
        d->count = 3;
        d->v.buf[0] = (struct ma_bind){BUF0 + POINTS, 0, 32768 + 48ull * rnd(600)};
        d->f.buf[0] = (struct ma_bind){BUF0 + POINTS, 0, 32768 + 16ull * rnd(1800)};
        if (rnd(2)) {
            d->index = BUF0 + POINTS, d->index_type = 0, d->index_offset = 61440 + 6ull * rnd(600);
            d->v.buf[0].offset = 32768;
        }
    }
}
/* the app writes its memory between command buffers: points and colors that make sense, indices, and noise elsewhere */
static void app_writes(uint8_t *m, int first) {
    float *points = (void *)(m + at[POINTS] + 32768);
    uint16_t *indices = (void *)(m + at[POINTS] + 61440);
    for (uint32_t i = 0, n = first ? 7168 : rnd(40); i < n; i++) {
        uint32_t k = first ? i : rnd(7168);
        points[k] = k % 4 == 3 ? 1.0f : (float)rnd(257) / 128 - 1; /* w is 1 */
        if (k % 4 == 2) points[k] = 0.5f;
    }
    for (uint32_t i = 0, n = first ? 2048 : rnd(20); i < n; i++) indices[first ? i : rnd(2048)] = (uint16_t)rnd(1700);
    for (uint32_t i = 0, n = first ? 300 : rnd(6); i < n; i++) {
        unsigned b = rnd(BUFS);
        uint32_t most = b == POINTS ? 32768 : (uint32_t)size[b], k = rnd(most);
        m[at[b] + k] = (uint8_t)rnd(256);
    }
    if (!rnd(8)) memset(m + at[BIG] + rnd(1 << 20), (int)rnd(256), rnd(1 << 20));
}

/* Kinds of textures that apps make: BC1 with mip levels, whose rows are of blocks, a stencil without depth, and views of
 * slices. What is written has to come back, and a texture that can't be made must only refuse what uses it. */
enum { BC1 = 40, STENCIL, SLICES, ONE, SOME, LINES, LINE, BAD, MIPS, Z16, Z32, FOUR, SWAPPED, TWICE, ALPHA, GRAY, BOTH, HALF, BLOCKS = 140, ETC = 2000, UNPACKED = 3000, WHOLE = 3100, KINDRED = 3200 };
static int texels(struct side *s, uint32_t type, uint32_t id, uint32_t slice, uint32_t level, uint32_t w, uint32_t rows,
                  uint32_t bytes, uint8_t seed) {
    len = 0;
    const uint32_t n = type == MA_TEX_WRITE ? rows * bytes : 0;
    struct ma_tex_io *m = add(type, sizeof *m + n);
    m->tex = id, m->slice = slice, m->level = level, m->stride = bytes;
    m->size[0] = w, m->size[1] = id == BC1 ? w : rows, m->size[2] = 1;
    for (uint32_t i = 0; i < n; i++) ((uint8_t *)(m + 1))[i] = (uint8_t)(i * 7 + seed);
    if (post(s)) return 1;
    if (type == MA_TEX_READ)
        for (uint32_t i = 0; i < rows * bytes; i++)
            if (s->data[i] != (uint8_t)(i * 7 + seed)) return printf("texture %u slice %u level %u: byte %u\n", id, slice, level, i), 1;
    return 0;
}
/* one texel of a depth texture that a pass cleared, as an app reads the depth under the pointer */
static int depths(struct side *s) {
    len = 0;
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->depth = DEPTH, p->clear_depth = 1, p->depth_value = 0.75f;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    len = 0;
    struct ma_tex_io *m = add(MA_TEX_READ, sizeof *m);
    m->tex = DEPTH, m->stride = 4;
    m->origin[0] = W / 3, m->origin[1] = H / 3;
    m->size[0] = m->size[1] = m->size[2] = 1;
    if (post(s)) return 1;
    float z;
    memcpy(&z, s->data, sizeof z);
    if (z != 0.75f) return printf("a depth cleared to 0.75 is read as %g\n", z), 1;
    static const uint32_t formats[2] = {113, 74}; /* RGBA16Uint and RGBA8Sint take the numbers, as far as they fit */
    static const uint8_t cleared[2][8] = {{7, 0, 0, 0, 0xff, 0xff, 2, 0}, {7, 0xfd, 127, 2}};
    for (uint32_t i = 0; i < 2; i++) {
        len = 0;
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
        *t = (struct ma_texture){t->h, WHOLE + i, formats[i], 2, 4, 4, 1, 1, 1, 1, 5, 0, 0, 0};
        add(MA_BEGIN, sizeof(struct ma_cmd));
        p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = WHOLE + i, p->color[0].clear = 1;
        p->color[0].color[0] = 7, p->color[0].color[1] = -3, p->color[0].color[2] = 70000, p->color[0].color[3] = 2.9f;
        add(MA_END, sizeof(struct ma_cmd));
        m = add(MA_TEX_READ, sizeof *m);
        m->tex = WHOLE + i, m->stride = 4 * (i ? 4 : 8), m->size[0] = m->size[1] = 4, m->size[2] = 1;
        if (post(s)) return 1;
        if (memcmp(s->data, cleared[i], i ? 4 : 8)) return printf("a target of integers is cleared to %02x %02x %02x %02x ...\n", s->data[0], s->data[1], s->data[2], s->data[3]), 1;
    }
    /* a clear of the window's left half, which is all that the depth texture has: the right half stays the app's */
    uint8_t *left = s->mem + at[WINDOW] + 128, *right = left + 4 * (W - 1);
    memset(left, 0x33, 4);
    memset(right, 0x33, 4);
    len = 0;
    add(MA_BEGIN, sizeof(struct ma_cmd));
    p = add(MA_PASS, sizeof *p);
    p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
    p->depth = DEPTH_SMALL, p->clear_depth = 1;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    if (*left || *right != 0x33) return printf("a clear of the left half gave %02x and %02x\n", *left, *right), 1;
    return 0;
}
/* copies between depth or stencil and color formats as large move the bytes: from a buffer through both textures into another */
static int kindred(struct side *s) {
    static const uint32_t from[6] = {252, 53, 250, 25, 253, 10}, to[6] = {70, 252, 23, 250, 14, 253}, bytes[6] = {4, 4, 2, 2, 1, 1};
    static const uint32_t words[4] = {0x3f000000, 0x3e800000, 0x3f800000, 0x3dcccccd};
    for (uint32_t i = 0; i < 6; i++) {
        uint8_t *mem = s->mem + at[BIG];
        memcpy(mem, words, 16);
        memset(mem + 256, 0xab, 16);
        len = 0;
        for (uint32_t k = 0; k < 2; k++) {
            struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
            *t = (struct ma_texture){t->h, KINDRED + 2 * i + k, k ? to[i] : from[i], 2, 4, 1, 1, 1, 1, 1, 5, 0, 0, 0};
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        for (uint32_t k = 0; k < 3; k++) {
            struct ma_copy *m = add(k == 0 ? MA_COPY_BT : k == 1 ? MA_COPY_TT : MA_COPY_TB, sizeof *m);
            m->src = k ? KINDRED + 2 * i + k - 1 : BUF0 + BIG, m->dst = k == 2 ? BUF0 + BIG : KINDRED + 2 * i + k;
            m->dst_offset = k == 2 ? 256 : 0, m->row = m->image = 4 * bytes[i];
            m->size[0] = 4, m->size[1] = m->size[2] = 1;
        }
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        if (memcmp(mem, mem + 256, 4 * bytes[i])) return printf("a copy from format %u to %u changed the bytes\n", from[i], to[i]), 1;
    }
    return 0;
}
/* white, a quarter covered by a color from a slot nothing is bound to, which is zero */
static int blends(struct side *s) {
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    len = 0;
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
    for (int i = 0; i < 4; i++) p->color[0].color[i] = 1;
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = BLENDS, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3, d->blend[3] = 0.25f;
    d->v.buf[0].id = BUF0 + POINTS;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (H / 2) + 4 * (W / 2);
    for (int i = 0; i < 4; i++)
        if (t[i] < 190 || t[i] > 192) return printf("a blend color gave %u instead of 191\n", t[i]), 1;
    return 0;
}
/* what only Apple's OpenGL layer asks for: XOR as the logic operation, and an alpha test that a draw fails and one passes */
static int legacies(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const float points[16] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1, 90 / 255.f, 90 / 255.f, 90 / 255.f, 90 / 255.f};
    memcpy(s->mem + at[POINTS], points, sizeof points);
    for (uint32_t k = 0; k < 3; k++) {
        len = 0;
        if (k < 2) {
            struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[2]);
            r->id = LEGACY + k, r->colors = 1, r->samples = 1;
            r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
            r->legacy.logic = k ? 0 : 11, r->legacy.alpha_test = k ? 5 : 0; /* XOR; greater */
            code(&r->code, "corner", n[1], "plain", n[2]);
            memcpy(r + 1, air[1], n[1]);
            memcpy((uint8_t *)(r + 1) + n[1], air[2], n[2]);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
        for (int i = 0; i < 4; i++) p->color[0].color[i] = 1;
        struct ma_draw *d = add(MA_DRAW, sizeof *d);
        d->pipe = LEGACY + (k > 0), d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
        d->v.buf[0].id = BUF0 + POINTS, d->f.buf[0] = (struct ma_bind){BUF0 + POINTS, 0, 48};
        d->alpha_reference = k == 1 ? 0.5f : 0.25f;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (H / 2) + 4 * (W / 2), want = k ? k == 1 ? 255 : 90 : 165;
        for (int i = 0; i < 4; i++)
            if (t[i] != want) return printf("the OpenGL layer's draw %u gave %u instead of %u\n", k, t[i], want), 1;
    }
    return 0;
}
/* A color that the shader reaches through an argument buffer, and visibility results: of a draw over the whole target, of
 * none, and of a copy of them in the same command buffer. Twice, for a color that the app changed in between, and once
 * without the color's buffer, which then reads as zeros */
static int arguments(struct side *s, const uint8_t *air, uint32_t n) {
    enum { SET = 1024, COLOR = 48, RESULTS = 4096 };
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    len = 0;
    struct ma_args *a = add(MA_ARGS, sizeof *a + n);
    a->code_len = n, a->index = 25;
    strcpy(a->name, "member");
    memcpy(a + 1, air, n);
    if (post(s)) return 1;
    const struct ma_args_info *i = (const void *)s->data;
    if (i->length != 16 || i->alignment != 8 || i->count != 2 || i->member[1].id != 1 || i->member[1].kind)
        return printf("an argument buffer of %u bytes with %u members\n", i->length, i->count), 1;
    len = 0;
    for (uint32_t k = 0; k < 2; k++) {
        struct ma_encode *e = add(MA_ENCODE, sizeof *e);
        e->into = BUF0 + SMALL, e->at = SET, e->member = k, e->id = BUF0 + POINTS, e->offset = k ? COLOR : 0;
    }
    if (post(s)) return 1;
    for (int round = 1; round < 4; round++) {
        const int unset = round == 3;
        const float color[4] = {(float)round / 5, 0.2f, 0.4f, 1};
        memcpy(s->mem + at[POINTS] + COLOR, color, sizeof color);
        memset(s->mem + at[SMALL] + RESULTS, 0x55, 32);
        len = 0;
        if (unset) {
            struct ma_encode *e = add(MA_ENCODE, sizeof *e);
            e->into = BUF0 + SMALL, e->at = SET, e->member = 1;
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
        for (int c = 0; c < 4; c++) p->color[0].color[c] = 1;
        struct ma_use *u = add(MA_USE, sizeof *u);
        u->id = BUF0 + POINTS;
        for (uint32_t k = 0; k < 2; k++) {
            struct ma_visible *v = add(MA_VISIBLE, sizeof *v);
            v->buffer = BUF0 + SMALL, v->offset = RESULTS + 8 * k;
            if (k) break;
            struct ma_draw *d = add(MA_DRAW, sizeof *d);
            d->pipe = SETS, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
            d->v.buf[0].id = BUF0 + POINTS;
            d->f.buf[25] = (struct ma_bind){BUF0 + SMALL, 0, SET};
        }
        add(MA_VISIBLE, sizeof(struct ma_visible));
        struct ma_copy *c = add(MA_COPY_BB, sizeof *c);
        c->src = c->dst = BUF0 + SMALL, c->src_offset = RESULTS, c->dst_offset = RESULTS + 16, c->bytes = 16;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (H / 2) + 4 * (W / 2); /* BGRA */
        if (t[0] != (unset ? 0 : 102) || t[1] != (unset ? 0 : 51) || t[2] != (unset ? 0 : 51 * round))
            return printf("a color from an argument buffer is %u %u %u\n", t[2], t[1], t[0]), 1;
        uint64_t r[4];
        memcpy(r, s->mem + at[SMALL] + RESULTS, sizeof r);
        if (r[0] != W * H || r[1] || r[2] != r[0] || r[3])
            return printf("visibility results %llu %llu, copied %llu %llu\n", (unsigned long long)r[0], (unsigned long long)r[1],
                          (unsigned long long)r[2], (unsigned long long)r[3]), 1;
    }
    return 0;
}
/* comparisons with and without NaN, words at offsets that the shader's data layout decides, and a texture's levels */
static int answers(struct side *s, const uint8_t *air, uint32_t n) {
    static const uint32_t want[2][10] = {{1, 0, 1, 1, 1, 1, 0, 1, 5, 44}, {0, 1, 0, 0, 1, 1, 1, 1, 5, 33}};
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    for (int nan = 1; nan >= 0; nan--) {
        const float two = 2, one = 1;
        memset(b, 0x55, 64);
        b[16] = 0x7fc00000;
        if (!nan) memcpy(b + 16, &one, 4);
        memcpy(b + 17, &two, 4);
        b[18] = 2 + (uint32_t)nan;
        len = 0;
        if (nan) {
            struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
            *t = (struct ma_texture){t->h, MIPS, 80, 2, 16, 16, 1, 1, 5, 1, 3, 0, 0, 0};
            struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
            k->id = ANSWERS;
            code(&k->code, "answers", n, NULL, 0);
            memcpy(k + 1, air, n);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
        d->pipe = ANSWERS, d->s.buf[0].id = BUF0 + SMALL, d->s.tex[0] = MIPS;
        for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        for (int i = 0; i < 10; i++)
            if (b[i] != want[!nan][i]) return printf("answer %d %s NaN is %x\n", i, nan ? "with" : "without", b[i]), 1;
    }
    return 0;
}
/* a bicubic sampler on one texel of 1 at (1, 1) of 4x4 halves: at its center, halfway to the next one on both axes, at that
 * one's center, and halfway on from there */
static int cubics(struct side *s, const uint8_t *air, uint32_t n) {
    static const float at_x[8] = {1.5f / 4, 2.f / 4, 2.5f / 4, 3.f / 4, 1.5f / 4, 2.f / 4, 1.5f / 4, 1.5f / 4};
    static const float want[4] = {1, .31640625f, 0, -.0625f};
    float *b = (void *)(s->mem + at[SMALL]);
    memcpy(b, at_x, sizeof at_x);
    len = 0;
    struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
    *t = (struct ma_texture){t->h, IMPULSE, 115, 2, 4, 4, 1, 1, 1, 1, 1, 0, 0, 0};
    struct ma_tex_io *w = add(MA_TEX_WRITE, sizeof *w + 128);
    w->tex = IMPULSE, w->stride = 32, w->size[0] = w->size[1] = 4, w->size[2] = 1;
    ((uint16_t *)(w + 1))[(4 + 1) * 4] = 0x3c00;
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = CUBIC;
    code(&k->code, "cubic", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = CUBIC, d->s.buf[0].id = BUF0 + SMALL, d->s.tex[0] = IMPULSE;
    for (int i = 0; i < 3; i++) d->size[i] = 1, d->groups[i] = i ? 1 : 4;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (int i = 0; i < 4; i++)
        if (b[i] < want[i] - .001f || b[i] > want[i] + .001f) return printf("bicubic sample %d is %f, not %f\n", i, b[i], want[i]), 1;
    return 0;
}
/* 256 texels of two halves of 16 bits from one texture buffer to another, in the app's memory: twice, as the app changes them */
static int rows(struct side *s, const uint8_t *air, uint32_t n) {
    uint16_t *b = (void *)(s->mem + at[SMALL]);
    for (int turn = 0; turn < 2; turn++) {
        for (int i = 0; i < 1024; i++) b[i] = i < 512 ? (uint16_t)(i * 3 + turn) : 0xffff;
        len = 0;
        if (!turn) {
            for (uint32_t i = 0; i < 2; i++) {
                struct ma_texture *t = add(MA_TEXTURE, sizeof *t); /* RG16Uint */
                *t = (struct ma_texture){t->h, ROW_IN + i, 63, 9, 256, 1, 1, 1, 1, 1, 1 + i, BUF0 + SMALL, 1024, 1024 * i};
            }
            struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
            k->id = ROW;
            code(&k->code, "row", n, NULL, 0);
            memcpy(k + 1, air, n);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
        d->pipe = ROW, d->s.tex[0] = ROW_IN, d->s.tex[1] = ROW_OUT;
        for (int i = 0; i < 3; i++) d->size[i] = i ? 1 : 16, d->groups[i] = i ? 1 : 16;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        for (int i = 0; i < 512; i++)
            if (b[512 + i] != i * 3 + turn + 256) return printf("texture buffer value %d is %u\n", i, b[512 + i]), 1;
    }
    return 0;
}
/* what the front end refused or got wrong before: signed texture atomics, a block read, a SIMD group's copy, texture slot 20 */
static int gaps(struct side *s, const uint8_t *air, uint32_t n) {
    static const uint32_t want[16] = {5, (uint32_t)-3, 2, (uint32_t)-8, 0, (uint32_t)-12, 0, 0x55ff55ff, 101, 102, 0, 105, 106, 0, 0, 1};
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    memset(b, 0x55, 128);
    for (uint32_t i = 0; i < 8; i++) b[20 + i] = 100 + i;
    len = 0;
    for (uint32_t i = 0; i < 2; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t); /* R32Sint */
        *t = (struct ma_texture){t->h, GAP_TEXELS + i, 54, 2, 4, 4, 1, 1, 1, 1, i ? 1 : 3, 0, 0, 0};
        struct ma_tex_io *w = add(MA_TEX_WRITE, sizeof *w + 64);
        w->tex = GAP_TEXELS + i, w->stride = 16, w->size[0] = w->size[1] = 4, w->size[2] = 1;
        for (int k = 0; k < 16; k++) ((int32_t *)(w + 1))[k] = i ? -k - 1 : k;
    }
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = GAPS;
    code(&k->code, "gaps", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = GAPS, d->s.buf[0].id = BUF0 + SMALL, d->s.tex[0] = GAP_TEXELS, d->s.tex[20] = GAP_BLOCK;
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (int i = 0; i < 16; i++)
        if (b[i] != want[i]) return printf("gap %d is %x, not %x\n", i, b[i], want[i]), 1;
    return 0;
}
/* a pass without attachments: the shader runs once for each of the 4 samples, at the pixel's center, and knows their places */
static int samples(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    static const uint32_t eighths[4] = {3, 7, 1, 5}; /* from the left, in Direct3D's and Metal's order */
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    memset(b, 0, 8 * 6 * 4 * 4);
    len = 0;
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[19]);
    r->id = SAMPLES, r->samples = 4;
    code(&r->code, "corner", n[1], "samples", n[19]);
    memcpy(r + 1, air[1], n[1]);
    memcpy((uint8_t *)(r + 1) + n[1], air[19], n[19]);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->width = 8, p->height = 5;
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = SAMPLES, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
    d->v.buf[0].id = BUF0 + POINTS, d->f.buf[0].id = BUF0 + SMALL;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (uint32_t i = 0; i < 8 * 6 * 4; i++) {
        const uint32_t x = i / 4 % 8, y = i / 32, want = y < 5 ? 2 * x + 1 + 16 * (2 * y + 1) + 256 * eighths[i % 4] : 0;
        if (b[i] != want) return printf("sample %u of pixel %u, %u is %x, not %x\n", i % 4, x, y, b[i], want), 1;
    }
    return 0;
}
/* a pass's explicit imageblock: three layers of fragments that each show what the last one left in it, and then add to it */
static int imageblock(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    len = 0;
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[20]);
    r->id = CELLS, r->colors = 1, r->samples = 1;
    r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&r->code, "corner", n[1], "cells", n[20]);
    memcpy(r + 1, air[1], n[1]);
    memcpy((uint8_t *)(r + 1) + n[1], air[20], n[20]);
    for (int k = 0; k < 2; k++) { /* and the next pass starts with a new one */
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
        struct ma_draw *d = add(MA_DRAW, sizeof *d);
        d->pipe = CELLS, d->prim = 3, d->instances = 3, d->index_type = ~0u, d->count = 3;
        d->v.buf[0].id = BUF0 + POINTS;
        add(MA_END, sizeof(struct ma_cmd));
    }
    if (post(s)) return 1;
    for (uint32_t i = 0; i < W * H; i++) {
        const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (i / W) + 4 * (i % W); /* BGRA */
        if (t[2] != 2 || t[1] != 4) return printf("the imageblock of pixel %u, %u gave %u and %u, not 2 and 4\n", i % W, i / W, t[2], t[1]), 1;
    }
    return 0;
}
/* four patches side by side in two instances one above the other, through a list of patches and one of control points: the first
 * is not cut, one has uneven factors, one a factor of 0 and one the most. Then the same with the counts from a buffer, and
 * with one set of factors for all */
static int patches(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const uint16_t factors[5][6] = {{0}, {0x3c00, 0x3c00, 0x3c00, 0x3c00, 0x3c00, 0x3c00}, {0x4200, 0x3e00, 0x4100, 0x4500, 0x4000, 0x4700},
                                           {0x3c00, 0, 0x3c00, 0x3c00, 0x3c00, 0x3c00}, {0x7c00, 0x7c00, 0x7c00, 0x7c00, 0x7c00, 0x7c00}};
    static const uint32_t which[5] = {9, 3, 2, 1, 0}, counts[4] = {4, 2, 1, 1};
    enum { CORNERS = 0, COLORS = 64, DOWN = 128, FACTORS = 192, WHICH = 256, POINT = 320, COUNTS = 352 };
    uint8_t *b = s->mem + at[SMALL];
    float corners[16], colors[4], down[3] = {9, 0, 1};
    uint16_t point[8];
    for (uint32_t i = 0; i < 8; i++) {
        point[i] = (uint16_t)(7 - i);
        corners[2 * (7 - i)] = -1 + 0.5f * (float)((i + 1) / 2), corners[2 * (7 - i) + 1] = (float)(i % 2);
        if (i < 4) colors[i] = (float)(100 + i);
    }
    memcpy(b + CORNERS, corners, sizeof corners), memcpy(b + COLORS, colors, sizeof colors), memcpy(b + DOWN, down, sizeof down);
    memcpy(b + FACTORS, factors, sizeof factors), memcpy(b + WHICH, which, sizeof which), memcpy(b + POINT, point, sizeof point);
    memcpy(b + COUNTS, counts, sizeof counts);
    len = 0;
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[21] + n[22]);
    r->id = PATCHES, r->colors = 1, r->samples = 1;
    r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    for (uint32_t i = 0; i < 3; i++) { /* float2 for each control point, a float for each patch and one for each instance */
        r->attr[i].format = i ? 28 : 29, r->attr[i].buffer = i;
        r->layout[i].stride = i ? 4 : 8, r->layout[i].step = i == 0 ? 4 : i == 1 ? 3 : 2, r->layout[i].rate = 1;
    }
    code(&r->code, "patch", n[21], "band", n[22]);
    memcpy(r + 1, air[21], n[21]);
    memcpy((uint8_t *)(r + 1) + n[21], air[22], n[22]);
    for (uint32_t k = 0; k < 6; k++) {
        const int counted = k == 1, constant = k == 2; /* and 3 to 5: the other ways to round the factors */
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
        struct ma_patches *m = add(MA_PATCHES, sizeof *m);
        m->d.pipe = PATCHES, m->d.index = BUF0 + SMALL, m->d.index_type = 0, m->d.index_offset = POINT;
        m->d.v.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, CORNERS}, m->d.v.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, COLORS};
        m->d.v.buf[2] = (struct ma_bind){BUF0 + SMALL, 0, DOWN};
        if (counted) m->d.indirect = BUF0 + SMALL, m->d.indirect_offset = COUNTS;
        else m->start = 1, m->count = 4, m->d.instances = 2, m->d.base_instance = 1;
        m->points = 2, m->patch_index = BUF0 + SMALL, m->patch_offset = WHICH, m->factors = BUF0 + SMALL;
        m->factor_offset = FACTORS + (constant ? 24 : 0), m->step = constant ? 0 : 1;
        m->partition = k > 2 ? k - 2 : 0, m->most = 16, m->scale = 1.5f;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        for (uint32_t i = 0; i < W * H; i++) {
            const uint32_t x = i % W / (W / 4), y = i / W / (H / 2), position = 4 - x;
            const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (i / W) + 4 * (i % W); /* BGRA */
            const uint32_t want[3] = {100 + x, 16 * (y + 1) + x, position}, drawn = constant || position != 3;
            if (t[2] != want[0] * drawn || t[1] != want[1] * drawn || t[0] != want[2] * drawn)
                return printf("draw %u of patches, pixel %u, %u: %u %u %u\n", k, i % W, i / W, t[2], t[1], t[0]), 1;
        }
        len = 0;
    }
    return 0;
}
/* An indirect command buffer. A kernel writes three commands and clears one that the app wrote, with the pipeline of the random work,
 * the buffers of its own and a size that differs from the others'; they run in the same command buffer. Then two of them
 * again, from a range in a buffer, one of which the app changed in between; then a draw that the app wrote. The kernel also has a
 * buffer at Metal's last index, and compares the command buffer's ID */
static int commands(struct side *s, const uint8_t *air, uint32_t n) {
    enum { SET = 1024, KS = 2048, RANGE = 3072, ID = 3584, DATA = 4096, AT = (3u << 20) + 524288, SLOT = sizeof(struct ma_command) + 2 * sizeof(struct ma_pointer) };
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    static const uint32_t range[2] = {1, 3};
    uint8_t *b = s->mem + at[SMALL], *all = s->mem + AT;
    uint32_t want[256], k[16];
    const uint64_t pipe = KERNEL, id = COMMANDS;
    for (uint32_t i = 0; i < 256; i++) want[i] = i * 7;
    for (uint32_t i = 0; i < 16; i++) k[i] = i % 4 ? 3 : 1000 * (i / 4 + 1);
    memcpy(b + DATA, want, sizeof want), memcpy(b + KS, k, sizeof k), memcpy(b + RANGE, range, sizeof range), memcpy(b + SET + 8, &pipe, 8), memcpy(b + ID, &id, 8);
    *(struct ma_commands *)all = (struct ma_commands){.count = 4, .stride = SLOT, .buffers = {2, 0}};
    struct ma_command *c = (void *)(all + sizeof(struct ma_commands) + 2 * SLOT);
    *c = (struct ma_command){.kind = MA_THREADS, .pipe = KERNEL, .dispatch = {{64, 1, 1}, {1, 1, 1}}};
    c->buf[0] = (struct ma_pointer){BUF0 + SMALL, {DATA + 512, 0}, 0}, c->buf[1] = (struct ma_pointer){BUF0 + SMALL, {KS, 0}, 0};
    len = 0;
    struct ma_buffer *m = add(MA_BUFFER, sizeof *m);
    m->id = COMMANDS, m->arena = ARENA, m->offset = AT, m->size = sizeof(struct ma_commands) + 4 * SLOT;
    struct ma_compute_pipe *p = add(MA_COMPUTE_PIPE, sizeof *p + n);
    p->id = ENCODE;
    code(&p->code, "encode", n, NULL, 0);
    memcpy(p + 1, air, n);
    struct ma_encode *e = add(MA_ENCODE, sizeof *e);
    e->into = BUF0 + SMALL, e->at = SET, e->id = COMMANDS;
    for (uint32_t round = 0; round < 2; round++) {
        add(MA_BEGIN, sizeof(struct ma_cmd));
        if (!round) {
            struct ma_use *u = add(MA_USE, sizeof *u);
            u->id = COMMANDS, u->write = 1;
            struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
            d->pipe = ENCODE, d->groups[0] = 4, d->groups[1] = d->groups[2] = d->size[0] = d->size[1] = d->size[2] = 1;
            d->s.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, SET}, d->s.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, DATA};
            d->s.buf[2] = (struct ma_bind){BUF0 + SMALL, 0, KS}, d->s.buf[30] = (struct ma_bind){BUF0 + SMALL, 0, ID};
        }
        struct ma_execute *x = add(MA_EXECUTE, sizeof *x);
        x->commands = COMMANDS, x->compute = 1, x->count = 4;
        if (round) x->range = BUF0 + SMALL, x->range_offset = RANGE;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        if (*(uint64_t *)(b + ID) != 1) return printf("an indirect command buffer has another ID to a shader\n"), 1;
        for (uint32_t i = round; i < 4; i++)
            for (uint32_t t = 0; i != 2 && t < (round && i == 1 ? 2 : i * 10 + 5); t++) want[64 * i + t] = want[64 * i + t] * 3 + 1000 * (i + 1) + t;
        for (uint32_t i = 0; i < 256; i++) {
            const uint32_t is = ((uint32_t *)(b + DATA))[i];
            if (is != want[i]) return printf("indirect commands, round %u: number %u is %u, not %u\n", round, i, is, want[i]), 1;
        }
        ((struct ma_command *)(all + sizeof(struct ma_commands) + SLOT))->dispatch.grid[0] = 2;
        len = 0;
    }
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    memset(all, 0, sizeof(struct ma_commands) + SLOT);
    *(struct ma_commands *)all = (struct ma_commands){.count = 1, .stride = SLOT, .buffers = {1, 1}, .inherit = MA_INHERIT_PIPELINE};
    c = (void *)(all + sizeof(struct ma_commands));
    c->kind = MA_PRIMITIVES, c->draw.prim = 3, c->draw.count = 3, c->draw.instances = 1;
    /* the third corner is the color. Not from SMALL: llvmpipe then loses what a later pass writes there, since for a buffer that
     * a scene both reads and writes, lp_scene_is_resource_referenced says that it only reads */
    c->buf[0] = c->buf[1] = (struct ma_pointer){BUF0 + POINTS, {0, 0}, 0};
    c->buf[1].offset[0] = 32;
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *a = add(MA_PASS, sizeof *a);
    a->colors = 1, a->color[0].tex = LINEAR, a->color[0].clear = 1;
    struct ma_execute *x = add(MA_EXECUTE, sizeof *x);
    x->commands = COMMANDS, x->count = 1, x->patches.d.pipe = DRAWS;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint8_t *t = s->mem + at[WINDOW] + 128;
    if (t[0] != 0 || t[1] != 255 || t[2] != 0 || t[3] != 255) return printf("a color of %u %u %u %u from an indirect draw\n", t[0], t[1], t[2], t[3]), 1;
    return 0;
}
/* Meshes: each of four object threadgroups starts as many mesh threadgroups as a buffer says, and each of those draws a
 * quarter of the width, half as high. With the grid in the draw, in a buffer, and from an indirect command buffer */
static int meshes(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const uint32_t counts[4] = {1, 2, 0, 1}, grid[3] = {4, 1, 1}, one[3] = {1, 1, 1}, four[3] = {4, 1, 1};
    enum { COUNTS = 0, GRID = 64, AT = (3u << 20) + 524288, SLOT = sizeof(struct ma_command) + 2 * sizeof(struct ma_pointer) };
    uint8_t *b = s->mem + at[SMALL], *all = s->mem + AT;
    const uint32_t room = (n[24] + 7) & ~7u;
    memcpy(b + COUNTS, counts, sizeof counts), memcpy(b + GRID, grid, sizeof grid);
    memset(all, 0, sizeof(struct ma_commands) + SLOT);
    *(struct ma_commands *)all = (struct ma_commands){.count = 1, .stride = SLOT, .buffers = {1, 0}, .objects = 1};
    struct ma_command *c = (void *)(all + sizeof(struct ma_commands));
    *c = (struct ma_command){.kind = MA_MESH_THREADS, .pipe = MESHES, .mesh = {{4, 1, 1}, {1, 1, 1}, {4, 1, 1}}};
    c->buf[1] = (struct ma_pointer){BUF0 + SMALL, {COUNTS, 0}, 0};
    len = 0;
    struct ma_buffer *a = add(MA_BUFFER, sizeof *a);
    a->id = MESH_COMMANDS, a->arena = ARENA, a->offset = AT, a->size = sizeof(struct ma_commands) + SLOT;
    struct ma_mesh_pipe *p = add(MA_MESH_PIPE, sizeof *p + room + n[25] + n[22]);
    p->raster = 1, p->object_bytes = room;
    code(&p->object, "herd", n[24], NULL, 0);
    p->r.id = MESHES, p->r.colors = 1, p->r.samples = 1, p->r.color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&p->r.code, "leaf", n[25], "band", n[22]);
    uint8_t *to = (uint8_t *)(p + 1);
    memcpy(to, air[24], n[24]), memcpy(to + room, air[25], n[25]), memcpy(to + room + n[25], air[22], n[22]);
    for (uint32_t k = 0; k < 3; k++) {
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *q = add(MA_PASS, sizeof *q);
        q->colors = 1, q->color[0].tex = LINEAR, q->color[0].clear = 1;
        if (k == 2) {
            struct ma_execute *x = add(MA_EXECUTE, sizeof *x);
            x->commands = MESH_COMMANDS, x->count = 1;
        } else {
            struct ma_meshes *m = add(MA_MESHES, sizeof *m);
            m->d.pipe = MESHES, m->object.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, COUNTS};
            if (k) m->d.indirect = BUF0 + SMALL, m->d.indirect_offset = GRID;
            else memcpy(m->grid, grid, sizeof grid);
            memcpy(m->object_size, one, sizeof one), memcpy(m->mesh_size, four, sizeof four);
        }
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        for (uint32_t i = 0; i < W * H; i++) {
            const uint32_t x = i % W / (W / 4), y = i / W / (H / 2), drawn = y < counts[x];
            const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (i / W) + 4 * (i % W); /* BGRA */
            if (t[2] != (100 + x) * drawn || t[1] != y * drawn || t[0] != (9 + x) * drawn)
                return printf("draw %u of meshes, pixel %u, %u: %u %u %u\n", k, i % W, i / W, t[2], t[1], t[0]), 1;
        }
        len = 0;
    }
    return 0;
}
/* a pass that clears one slice and level of a depth texture leaves the others alone */
static int layers(struct side *s) {
    len = 0;
    struct ma_texture *t = add(MA_TEXTURE, sizeof *t); /* Depth32Float, an array of 3 with 2 levels */
    *t = (struct ma_texture){t->h, LAYERS, 252, 3, 16, 16, 1, 3, 2, 1, 5, 0, 0, 0};
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->depth = LAYERS, p->clear_depth = 1, p->depth_value = 0.5f, p->depth_slice = 2, p->depth_level = 1;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (uint32_t i = 0; i < 6; i++) {
        len = 0;
        struct ma_tex_io *m = add(MA_TEX_READ, sizeof *m);
        m->tex = LAYERS, m->slice = i / 2, m->level = i % 2, m->stride = 4;
        m->size[0] = m->size[1] = m->size[2] = 1;
        if (post(s)) return 1;
        float z;
        memcpy(&z, s->data, sizeof z);
        if (z != (i == 5 ? 0.5f : 0)) return printf("the depth in slice %u, level %u is %g\n", i / 2, i % 2, z), 1;
    }
    return 0;
}
/* textures whose IDs the app wrote into a buffer that says nothing of them, exchanged for the second round */
static int handles(struct side *s, const uint8_t *air, uint32_t n) {
    enum { IDS = 256, OUT = 1024 };
    len = 0;
    for (uint32_t i = 0; i < 2; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t); /* R32Uint */
        *t = (struct ma_texture){t->h, HANDLE_A + i, 53, 2, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0};
        struct ma_tex_io *w = add(MA_TEX_WRITE, sizeof *w + 4);
        w->tex = HANDLE_A + i, w->stride = 4, w->size[0] = w->size[1] = w->size[2] = 1;
        *(uint32_t *)(w + 1) = 5 + i;
    }
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = HANDLES;
    code(&k->code, "handles", n, NULL, 0);
    memcpy(k + 1, air, n);
    if (post(s)) return 1;
    for (uint32_t r = 0; r < 2; r++) {
        const uint64_t ids[4] = {0, HANDLE_A + r, 0, HANDLE_B - r};
        memcpy(s->mem + at[SMALL] + IDS, ids, sizeof ids);
        len = 0;
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
        d->pipe = HANDLES;
        d->s.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, IDS}, d->s.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, OUT};
        for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
        d->size[0] = 2;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        const uint32_t *b = (const void *)(s->mem + at[SMALL] + OUT);
        if (b[0] != 1005 + r || b[1] != 2006 - r) return printf("textures by their IDs: %u and %u in round %u\n", b[0], b[1], r), 1;
    }
    return 0;
}
/* functions where only the exact answer is right: signs of zero, poles, NaN, denormals, ties and bfloat */
/* more textures than a GPU has slots for: 64 to read and 64 to write, picked at run time, and single ones at 64 and 100 */
static int slots(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const uint32_t pick[] = {0, 41, 63};
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    len = 0;
    for (uint32_t i = 0; i < 2; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t); /* R32Uint */
        *t = (struct ma_texture){t->h, i ? SLOT_OUT : SLOT_IN, 53, 2, 1, 1, 1, 1, 1, 1, 1 + 2 * i, 0, 0, 0};
        struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n[i]);
        k->id = i ? FAR : SLOTS;
        code(&k->code, i ? "far" : "slots", n[i], NULL, 0);
        memcpy(k + 1, air[i], n[i]);
    }
    if (post(s)) return 1;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t far = i == 3;
        len = 0;
        struct ma_tex_io *w = add(MA_TEX_WRITE, sizeof *w + 8);
        w->tex = SLOT_IN, w->stride = 4, w->size[0] = w->size[1] = w->size[2] = 1;
        *(uint32_t *)(w + 1) = 7 + i;
        b[0] = far ? 0 : pick[i];
        add(MA_BEGIN, sizeof(struct ma_cmd));
        const uint32_t from = far ? 64 : 64 + pick[i], to = far ? 100 : pick[i];
        struct ma_far_texture *x = add(MA_FAR_TEXTURE, sizeof *x);
        x->set = 1 + i, x->first = 1, x->index = from, x->id = SLOT_IN;
        if (to >= 32) {
            x = add(MA_FAR_TEXTURE, sizeof *x);
            x->set = 1 + i, x->index = to, x->id = SLOT_OUT;
        }
        struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
        d->pipe = far ? FAR : SLOTS, d->s.buf[0].id = BUF0 + SMALL;
        d->s.far = 1 + i;
        if (!far) d->s.tex[pick[i] % 32] = pick[i] < 32 ? SLOT_OUT : 0;
        for (int k = 0; k < 3; k++) d->size[k] = d->groups[k] = 1;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        len = 0;
        struct ma_tex_io *m = add(MA_TEX_READ, sizeof *m);
        m->tex = SLOT_OUT, m->stride = 4, m->size[0] = m->size[1] = m->size[2] = 1;
        if (post(s)) return 1;
        const uint32_t got = *(uint32_t *)s->data;
        if (got != (far ? 1007 + i : 3 * (7 + i))) return printf("%s, texture %u: %u\n", far ? "far" : "slots", b[0], got), 1;
    }
    return 0;
}
static int numbers(struct side *s, const uint8_t *air, uint32_t n) {
    static const uint32_t in[20] = {0xc0000000 /* -2 */, 0x40400000 /* 3 */, 0x3fc00000 /* 1.5 */, 0xbe99999a /* -0.3 */,
                                    0xb2000000 /* just below 0 */, 0x7fc00000 /* NaN */, 0x3f800000, 1 /* a denormal */,
                                    0x3e2aaaab, 0x3f800000, 0x7fc00000, 0x3f000000, 0x02020001, 0, 0, 0,
                                    0x7fc12345 /* a NaN with a number in it */, 0, 0x40000000, 0x7f000000 /* 2^127 */};
    /* pow(-2, 3) = -8, tanpi(1.5), sinpi(3) = -0, round(-0.3) = 0, fract, min(NaN, 1), bool, 2 * bfloat(0x02020001) */
    static const uint32_t want[24] = {0xc1000000, 0xff800000, 0x80000000, 0, 0x3f7fffff, 0x3f800000, 0, 0x4c810000,
                                     0x800ffcab /* 170.5 and a little, 1023, 0 for NaN, 2 */,
                                     0x81810040, 0xfffffffc /* in 33 bits */,
                                     0x3f490fda /* fast atan2(1, 1), as an M3 Max has it */, 0 /* fmod(-2, 1) */, 0 /* sign(-0) */,
                                     0x7fc00000 /* NaN + 3 */, 0xffc12345 /* -NaN */, 0x3abb7e00 /* as halves: NaN, sin(1) */,
                                     0x7fc00000 /* 0 / 0 */, 0x00800000 /* 2 / 2^127 */,
                                     0x447a0000 /* 10^3 as halves */, 0x7f000000 /* mix(2, 2^127, 1) */,
                                     0x3f482b8f /* cos(2^127) */, 0x40000000 /* 2^127 modulo 3 */, 0x3f13cd3a /* 1 / sqrt(3) */};
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    memcpy(b, in, sizeof in);
    len = 0;
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = NUMBERS;
    code(&k->code, "numbers", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = NUMBERS, d->s.buf[0].id = BUF0 + SMALL, d->s.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, 256};
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (int i = 0; i < 24; i++)
        if (b[64 + i] != want[i]) return printf("number %d is %x, not %x\n", i, b[64 + i], want[i]), 1;
    return 0;
}
/* functions out of a table with an entry that was never set: 2 * i, i - 5, and what the shader says of the missing one, plus the
 * table's length */
static int table(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const uint64_t entries[4] = {1, 2, 0, 1};
    static const uint32_t want[4] = {4 + 0, 4 + 1 - 5, 4 + 1000, 4 + 6};
    memcpy(s->mem + at[SMALL], entries, sizeof entries);
    len = 0;
    struct ma_buffer *b = add(MA_BUFFER, sizeof *b);
    b->id = TABLE, b->arena = ARENA, b->offset = at[SMALL], b->size = sizeof entries;
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n[0]);
    k->id = CHOSEN;
    code(&k->code, "chosen", n[0], NULL, 0);
    memcpy(k + 1, air[0], n[0]);
    linked(&k->h, &k->code, "twice", air[1], n[1]);
    linked(&k->h, &k->code, "less", air[2], n[2]);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = CHOSEN, d->s.buf[0].id = TABLE, d->s.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, 256};
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    d->size[0] = 4;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint32_t *got = (const void *)(s->mem + at[SMALL] + 256);
    for (int i = 0; i < 4; i++)
        if (got[i] != want[i]) return printf("the table's function %d said %u, not %u\n", i, got[i], want[i]), 1;
    return 0;
}
/* a loop that is entered at either of its two blocks, which take turns: i rounds of * 2 and + 3, the first by i's lowest bit */
static int turns(struct side *s, const uint8_t *air, uint32_t n) {
    len = 0;
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = TURNS;
    code(&k->code, "turns", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = TURNS, d->s.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, 256};
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    d->size[0] = 16;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint32_t *got = (const void *)(s->mem + at[SMALL] + 256);
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t want = 1, r = 0;
        do want = (i + r) & 1 ? want + 3 : want * 2;
        while (++r < i);
        if (got[i] != want) return printf("%u turns make %u, not %u\n", i, got[i], want), 1;
    }
    return 0;
}
/* lists whose nodes hold the addresses of the next ones, in two buffers, and are written on the way */
static int chain(struct side *s, const uint8_t *air, uint32_t n) {
    enum { HEADS = 128, OUT = 512, NODES = 1024 };
    struct node { uint64_t next; uint32_t value, seen; } *a = (void *)(s->mem + at[SMALL] + NODES), *b = (void *)(s->mem + at[POINTS] + NODES);
    const uint64_t in_a = (uint64_t)(BUF0 + SMALL) << 32 | NODES, in_b = (uint64_t)(BUF0 + POINTS) << 32 | NODES;
    a[0] = (struct node){in_b + 16, 1, 0}, b[1] = (struct node){in_a + 32, 2, 0}, a[2] = (struct node){0, 3, 0};
    a[1] = (struct node){0, 9, 0};
    memcpy(s->mem + at[SMALL] + HEADS, (const uint64_t[4]){in_a, 0, in_a + 16, 0}, 32);
    len = 0;
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = CHAIN;
    code(&k->code, "chain", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_use *u = add(MA_USE, sizeof *u);
    u->id = BUF0 + POINTS, u->write = 1;
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = CHAIN, d->s.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, HEADS}, d->s.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, OUT};
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    d->size[0] = 4;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint32_t *got = (const void *)(s->mem + at[SMALL] + OUT);
    if (got[0] != 123 || got[1] != 7 || got[2] != 9 || got[3] != 7 || a[0].seen != 1 || b[1].seen != 12 || a[2].seen != 123)
        return printf("lists by address: %u %u %u %u, on the way %u %u %u\n", got[0], got[1], got[2], got[3], a[0].seen, b[1].seen, a[2].seen), 1;
    return 0;
}
/* generic pointers kept in a buffer, into threadgroup memory and into the buffer itself */
static int kept(struct side *s, const uint8_t *air, uint32_t n) {
    enum { WORDS = 128, OUT = 512 };
    uint64_t *k = (void *)(s->mem + at[SMALL] + WORDS);
    for (uint32_t i = 0; i < 12; i++) k[i] = i < 8 ? 0 : 40 + i;
    len = 0;
    struct ma_compute_pipe *p = add(MA_COMPUTE_PIPE, sizeof *p + n);
    p->id = KEPT;
    code(&p->code, "kept", n, NULL, 0);
    memcpy(p + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = KEPT, d->s.buf[0] = (struct ma_bind){BUF0 + SMALL, 0, WORDS}, d->s.buf[1] = (struct ma_bind){BUF0 + SMALL, 0, OUT};
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    d->size[0] = 4;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint32_t *got = (const void *)(s->mem + at[SMALL] + OUT);
    if (got[0] != 49 || got[1] != 107 || got[2] != 51 || got[3] != 105 || k[9] != 59 || k[11] != 61)
        return printf("pointers kept in a buffer: %u %u %u %u, words %u %u\n", got[0], got[1], got[2], got[3], (unsigned)k[9], (unsigned)k[11]), 1;
    return 0;
}
/* the tiles Apple's GPUs make, as metal2vulkan's authors measured them, and the same places by the table's way there and back */
static int rate_tiles(void) {
    static const struct { uint32_t pixels, count; float quality[3]; uint32_t tile[4][2]; } known[] = {
        {80, 1, {.5f}, {{63, 32}, {17, 16}}},       {40, 1, {.5f}, {{40, 32}}},
        {128, 1, {.25f}, {{126, 32}, {2, 1}}},      {32, 1, {.25f}, {{32, 16}}},
        {37, 2, {.5f, 1}, {{33, 32}, {4, 4}}},      {23, 2, {1, .5f}, {{23, 23}}},
        {60, 2, {.25f, 1}, {{41, 32}, {19, 19}}},   {120, 3, {1, .25f, 1}, {{32, 32}, {53, 32}, {32, 32}, {3, 3}}}};
    for (uint32_t i = 0; i < sizeof known / sizeof *known; i++) {
        static struct rate_map m;
        const struct rate_samples s[1][2] = {{{known[i].quality, known[i].count}, {known[i].quality, known[i].count}}};
        rate_map_make(&m, s, 1, known[i].pixels, known[i].pixels);
        for (uint32_t k = 0; k < 4; k++)
            if (m.down.tile[k].pixels != known[i].tile[k][0] || m.down.tile[k].texels != known[i].tile[k][1] || (known[i].tile[k][0] && k >= m.down.count))
                return printf("tile %u of %u pixels: %u to %u\n", k, known[i].pixels, m.down.tile[k].pixels, m.down.tile[k].texels), 1;
        for (float x = .5f; x < (float)known[i].pixels; x++) {
            const float to = rate_to_physical(m.words + RATE_ACROSS_TO_PHYSICAL, known[i].pixels, x);
            const float back = rate_to_screen(m.words + RATE_ACROSS_TO_SCREEN, m.across[0].texels, to);
            if (fabsf(back - x) > .02f) return printf("pixel %g of %u is at %g, which is %g\n", x, known[i].pixels, to, back), 1;
        }
    }
    return 0;
}
/* the right and lower part of the screen in a pass with a rate map, below a scissor's edge */
static int rated(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    if (rate_tiles()) return 1;
    static const float quality[3] = {1, .25f, 1};
    static struct rate_map m;
    const struct rate_samples sample[1][2] = {{{quality, 3}, {quality + 1, 2}}};
    rate_map_make(&m, sample, 1, W, H);
    const float left = -.3f, top = .4f, white[4] = {1, 1, 1, 1};
    const float corners[16] = {left, top, 0, 1, 1, top, 0, 1, left, -1, 0, 1, 1, -1, 0, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    memcpy(s->mem + at[SMALL], white, sizeof white);
    len = 0;
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[2]);
    r->id = RATED, r->colors = 1, r->samples = 1;
    r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&r->code, "corner", n[1], "plain", n[2]);
    memcpy(r + 1, air[1], n[1]);
    memcpy((uint8_t *)(r + 1) + n[1], air[2], n[2]);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
    struct ma_run run[2 * RATE_ENTRIES];
    const uint32_t across = rate_runs(&m.across[0], run), down = rate_runs(&m.down, run + across);
    struct ma_rates *rates = add(MA_RATES, sizeof *rates + (across + down) * sizeof *run);
    rates->across = across, rates->down = down;
    memcpy(rates + 1, run, (across + down) * sizeof *run);
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = RATED, d->prim = 4, d->instances = 1, d->index_type = ~0u, d->count = 4;
    d->v.buf[0].id = BUF0 + POINTS, d->f.buf[0].id = BUF0 + SMALL;
    d->has_scissor = 1, d->scissor[0] = 0, d->scissor[1] = 0, d->scissor[2] = W, d->scissor[3] = m.down.tile[0].pixels;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (uint32_t i = 0; i < W * H; i++) {
        const uint32_t x = i % W, y = i / W;
        const float sx = rate_to_screen(m.words + RATE_ACROSS_TO_SCREEN, m.across[0].texels, (float)x + .5f);
        const float sy = rate_to_screen(m.words + RATE_DOWN_TO_SCREEN, m.down.texels, (float)y + .5f);
        const float ex = sx - (left + 1) / 2 * W, ey = sy - (1 - top) / 2 * H;
        if (fabsf(ex) < .1f || fabsf(ey) < .1f) continue;
        const int in = ex > 0 && ey > 0 && x < m.across[0].texels && y < m.down.tile[0].texels;
        const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * y + 4 * x;
        if (t[0] != (in ? 255 : 0)) return printf("texel %u, %u is %u, at %g, %g of the screen\n", x, y, t[0], sx, sy), 1;
    }
    return 0;
}
/* a pass over three layers, two viewports, depth and stencil in a texture each, and vertices from the buffer at index 30:
 * five instances cover the left halves of all layers and the right halves of the first two. Last, because llvmpipe misses a
 * shader's write to a buffer that is still bound as constants, as this one leaves it */
static int spreads(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    enum { SW = 16, SH = 8 };
    static const float corners[12] = {-1, -1, 0.25f, 1, 3, -1, 0.25f, 1, -1, 3, 0.25f, 1}, color[4] = {1, 0, 1, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    memcpy(s->mem + at[SMALL], color, sizeof color);
    len = 0;
    static const uint32_t made[3][2] = {{SPREAD_COLOR, 70}, {SPREAD_DEPTH, 252}, {SPREAD_STENCIL, 253}}; /* RGBA8Unorm, Depth32Float, Stencil8 */
    for (int i = 0; i < 3; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
        *t = (struct ma_texture){t->h, made[i][0], made[i][1], 3, SW, SH, 1, 3, 1, 1, 5, 0, 0, 0};
    }
    struct ma_depth *z = add(MA_DEPTH, sizeof *z);
    z->id = COUNT_UP, z->compare = 1, z->write = 1, z->stencil = 1; /* less; then add one */
    z->front = z->back = (struct ma_stencil){7, 0, 0, 3, 255, 255};
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[26] + n[2]);
    r->id = SPREAD, r->colors = 1, r->samples = 1, r->depth = 252, r->stencil = 253;
    r->color[0] = (struct ma_blend){.format = 70, .mask = 15};
    r->attr[0].format = 31, r->attr[0].buffer = 30;
    r->layout[30].stride = 16, r->layout[30].step = r->layout[30].rate = 1;
    code(&r->code, "spread", n[26], "plain", n[2]);
    memcpy(r + 1, air[26], n[26]);
    memcpy((uint8_t *)(r + 1) + n[26], air[2], n[2]);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->colors = 1, p->color[0].tex = SPREAD_COLOR, p->color[0].clear = 1, p->layers = 3;
    p->depth = SPREAD_DEPTH, p->clear_depth = 1, p->depth_value = 0.5f;
    p->stencil_tex = SPREAD_STENCIL, p->clear_stencil = 1, p->stencil = 7;
    struct ma_viewports *v = add(MA_VIEWPORTS, sizeof *v);
    v->viewports = 1;
    memcpy(v->viewport[0], (float[6]){SW / 2, 0, SW / 2, SH, 0, 1}, sizeof v->viewport[0]);
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = SPREAD, d->depth_state = COUNT_UP, d->prim = 3, d->instances = 5, d->index_type = ~0u, d->count = 3;
    memcpy(d->viewport, (float[6]){0, 0, SW / 2, SH, 0, 1}, sizeof d->viewport);
    d->v.buf[30].id = BUF0 + POINTS, d->f.buf[0].id = BUF0 + SMALL;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (uint32_t l = 0; l < 3; l++)
        for (int k = 0; k < 3; k++) {
            len = 0;
            struct ma_tex_io *m = add(MA_TEX_READ, sizeof *m);
            m->tex = made[k][0], m->slice = l, m->stride = SW * 4;
            m->size[0] = SW, m->size[1] = SH, m->size[2] = 1;
            if (post(s)) return 1;
            for (uint32_t i = 0; i < SW * SH; i++) {
                const int drawn = l < 2 || i % SW < SW / 2;
                const uint8_t *row = (const uint8_t *)s->data + SW * 4 * (i / SW);
                const float depth = drawn ? 0.25f : 0.5f;
                const uint32_t rgba = drawn ? 0xffff00ff : 0;
                if (k == 2 ? row[i % SW] != 7 + drawn : memcmp(row + 4 * (i % SW), k ? (const void *)&depth : &rgba, 4) != 0)
                    return printf("layer %u, pixel %u, %u: wrong %s\n", l, i % SW, i / SW, k == 2 ? "stencil" : k ? "depth" : "color"), 1;
            }
        }
    return 0;
}
/* tile functions on a pass whose size is not a multiple of the tile's: one halves an sRGB color, in linear values, and one
 * adds each thread's place in the tile to the pixel's bytes, with fewer threads than the tile has pixels in the second round */
static int tiles(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    enum { TW = 20, TH = 12 };
    len = 0;
    for (uint32_t i = 0; i < 2; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
        *t = (struct ma_texture){t->h, i ? TILED_RAW : TILED, i ? 70 : 81, 3, TW * 2, TH * 2, 1, 2, 2, 1, 4, 0, 0, 0};
        struct ma_tile_pipe *k = add(MA_TILE_PIPE, sizeof *k + n[i]);
        k->id = i ? ALIAS : TILE, k->format[0] = i ? 70 : 81;
        code(&k->code, i ? "alias" : "tile", n[i], NULL, 0);
        memcpy(k + 1, air[i], n[i]);
    }
    if (post(s)) return 1;
    for (uint32_t i = 0; i < 3; i++) {
        const uint32_t id = i ? TILED_RAW : TILED;
        len = 0;
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0] = (struct ma_target){id, 1, 1, 1, {i ? 0 : 1, i ? 0 : 0.5f, 0, 1}};
        struct ma_tile *d = add(MA_TILE, sizeof *d);
        d->pipe = i ? ALIAS : TILE, d->tile[0] = 16, d->tile[1] = 8;
        d->threads[0] = i == 2 ? 4 : 16, d->threads[1] = i == 2 ? 2 : 8;
        add(MA_END, sizeof(struct ma_cmd));
        struct ma_tex_io *r = add(MA_TEX_READ, sizeof *r);
        r->tex = id, r->level = r->slice = 1, r->stride = TW * 4, r->size[0] = TW, r->size[1] = TH, r->size[2] = 1;
        if (post(s)) return 1;
        for (uint32_t y = 0; y < TH; y++)
            for (uint32_t x = 0; x < TW; x++) {
                const uint8_t *c = s->data + 4 * (TW * y + x), px = x % 16, py = y % 8, on = i == 1 || (px < 4 && py < 2);
                const uint8_t want[4] = {i ? on * px : 0, i ? on * py : 137, i ? 0 : 188, 255};
                for (int k = 0; k < 4; k++)
                    if (c[k] + 1 < want[k] || c[k] > want[k] + (i ? 0 : 1))
                        return printf("tile round %u: byte %d at %u, %u is %u, not %u\n", i, k, x, y, c[k], want[k]), 1;
            }
    }
    return 0;
}
/* a matrix multiplication of tensors in two SIMD groups of 32, added to what is there and into a cooperative tensor */
static int products(struct side *s, const uint8_t *air, uint32_t n) {
    float *b = (void *)(s->mem + at[SMALL]), sum[143], old[143];
    for (int i = 0; i < 423; i++) b[i] = (float)(i * 7 % 23 - 11);
    for (int k = 0; k < 5; k++) b[3 * 5 + k] = b[64 + k] < 0 ? 0.f : -0.f; /* -0 five times, which adds up to +0 */
    memcpy(old, b + 132, sizeof old);
    for (int i = 0; i < 143; i++) {
        sum[i] = 0;
        for (int k = 0; k < 5; k++) sum[i] += b[i / 13 * 5 + k] * b[64 + i % 13 * 5 + k];
    }
    len = 0;
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = PRODUCT;
    code(&k->code, "product", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = PRODUCT, d->s.buf[0].id = BUF0 + SMALL;
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    d->size[0] = 64;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (int i = 0; i < 143; i++)
        if (b[132 + i] != old[i] + sum[i] || b[280 + i] != sum[i])
            return printf("element %d of a product is %g and %g instead of %g and %g\n", i, b[132 + i], b[280 + i], old[i] + sum[i], sum[i]), 1;
    if (signbit(b[280 + 3 * 13])) return printf("a sum of zeros is -0\n"), 1;
    return 0;
}
/* the levels that a shader asks for: 64 texels of a texture with levels 0 to 4 for each pixel are level 6, clamped to 4 */
static int details(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    len = 0;
    struct ma_sampler *f = add(MA_SAMPLER, sizeof *f);
    f->id = TRILINEAR, f->min = f->mag = 1, f->mip = 2, f->aniso = 1, f->normalized = 1, f->lod_max = 1000;
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[5]);
    r->id = DETAIL, r->colors = 1, r->samples = 1;
    r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&r->code, "corner", n[1], "detail", n[5]);
    memcpy(r + 1, air[1], n[1]);
    memcpy((uint8_t *)(r + 1) + n[1], air[5], n[5]);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = DETAIL, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
    d->v.buf[0].id = BUF0 + POINTS, d->f.tex[0] = MIPS, d->f.smp[0] = TRILINEAR;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    const uint8_t *t = s->mem + at[WINDOW] + 128 + STRIDE * (H / 2) + 4 * (W / 2); /* BGRA */
    if (t[2] < 127 || t[2] > 128 || t[1] < 190 || t[1] > 192)
        return printf("levels of detail %u and %u instead of 128 and 191\n", t[2], t[1]), 1;
    return 0;
}
/* the stencil half of a texture that has depth too, through a view of it, as the OpenGL layer reads it */
static int stencils(struct side *s, const uint8_t *air, uint32_t n) {
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    *b = 0;
    len = 0;
    struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
    *t = (struct ma_texture){t->h, BOTH, 260, 2, 16, 16, 1, 1, 1, 1, 5, 0, 0, 0};
    struct ma_view *v = add(MA_VIEW, sizeof *v);
    *v = (struct ma_view){v->h, HALF, BOTH, 261, 0, 1, 0, 1, 2};
    struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
    k->id = PEEK;
    code(&k->code, "stencil", n, NULL, 0);
    memcpy(k + 1, air, n);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->depth = BOTH, p->clear_depth = p->clear_stencil = 1, p->depth_value = 0.5f, p->stencil = 77;
    struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
    d->pipe = PEEK, d->s.buf[0].id = BUF0 + SMALL, d->s.tex[0] = HALF;
    for (int i = 0; i < 3; i++) d->size[i] = d->groups[i] = 1;
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    if (*b != 77) return printf("a stencil cleared to 77 is read as %u\n", *b), 1;
    /* each half to a buffer and back, without the other one: rows of 16 and 64 bytes, and room between them */
    uint8_t *m = s->mem + at[BIG];
    for (int i = 0; i < 16 * 20; i++) m[i] = (uint8_t)(i * 3 + 1);
    memset(m + 4096, 0x55, 3 * 4096);
    static const struct { uint32_t type, half, src, dst, row; } way[] = {
        {MA_COPY_BT, 2, 0, 0, 20}, {MA_COPY_TB, 1, 0, 4096, 70}, {MA_COPY_TB, 2, 0, 8192, 20}, {MA_COPY_BT, 1, 4096 + 70, 0, 70},
        {MA_COPY_TB, 2, 0, 12288, 20}};
    len = 0;
    add(MA_BEGIN, sizeof(struct ma_cmd));
    for (unsigned i = 0; i < sizeof way / sizeof *way; i++) {
        struct ma_copy *c = add(way[i].type, sizeof *c);
        const int in = way[i].type == MA_COPY_BT;
        c->src = in ? BUF0 + BIG : BOTH, c->dst = in ? BOTH : BUF0 + BIG;
        c->src_offset = way[i].src, c->dst_offset = way[i].dst, c->row = way[i].row, c->image = 16 * way[i].row, c->value = way[i].half;
        c->size[0] = 16, c->size[1] = i == 3 ? 15 : 16, c->size[2] = 1;
    }
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 20; x++) {
            const float half = 0.5f;
            const uint8_t want = x < 16 ? m[y * 20 + x] : 0x55;
            if (x < 16 && memcmp(m + 4096 + 70 * y + 4 * x, &half, 4)) return printf("the depth at %d, %d is not 0.5 after a stencil copy\n", x, y), 1;
            if (m[8192 + 20 * y + x] != want || m[12288 + 20 * y + x] != want) return printf("the stencil at %d, %d is wrong\n", x, y), 1;
        }
    return 0;
}
/* swizzled textures, a view of a swizzled one, and a vertex shader whose buffer names no address space. In a swizzle,
 * red's comes last, and 0 to 5 are zero, one, red, green, blue and alpha */
static int swizzles(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    static const uint8_t texel[4] = {10, 20, 30, 40}; /* BGRA */
    static const struct { uint32_t id, of, swizzle; uint8_t bgra[4]; } t[] = {
        {FOUR, 0, 0, {10, 20, 30, 40}}, {SWAPPED, FOUR, 0x02030405, {20, 10, 40, 30}},
        {TWICE, SWAPPED, 0x02020401, {40, 20, 255, 40}}, {ALPHA, 0, 0x02000000, {0, 0, 0, 30}},
        {GRAY, 0, 0x01020202, {30, 30, 30, 255}}};
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        len = 0;
        if (!i) {
            struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[7] + n[6]);
            r->id = TEXEL, r->colors = 1, r->samples = 1;
            r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
            code(&r->code, "corner", n[7], "texel", n[6]);
            memcpy(r + 1, air[7], n[7]);
            memcpy((uint8_t *)(r + 1) + n[7], air[6], n[6]);
        }
        if (t[i].of) {
            struct ma_view *v = add(MA_VIEW, sizeof *v);
            *v = (struct ma_view){v->h, t[i].id, t[i].of, 80, 0, 1, 0, 1, 2};
        } else {
            struct ma_texture *m = add(MA_TEXTURE, sizeof *m);
            *m = (struct ma_texture){m->h, t[i].id, 80, 2, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0};
        }
        if (t[i].swizzle) {
            struct ma_swizzle *z = add(MA_SWIZZLE, sizeof *z);
            z->id = t[i].id, z->swizzle = t[i].swizzle;
        }
        if (!t[i].of) {
            struct ma_tex_io *w = add(MA_TEX_WRITE, sizeof *w + 4);
            w->tex = t[i].id, w->stride = 4, w->size[0] = w->size[1] = w->size[2] = 1;
            memcpy(w + 1, texel, 4);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
        struct ma_draw *d = add(MA_DRAW, sizeof *d);
        d->pipe = TEXEL, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
        d->v.buf[0].id = BUF0 + POINTS, d->f.tex[0] = t[i].id, d->f.smp[0] = TRILINEAR;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        const uint8_t *g = s->mem + at[WINDOW] + 128 + STRIDE * (H / 2) + 4 * (W / 2);
        if (memcmp(g, t[i].bgra, 4))
            return printf("swizzle %08x of texture %u reads as %u %u %u %u\n", t[i].swizzle, t[i].of, g[0], g[1], g[2], g[3]), 1;
    }
    return 0;
}
/* a kernel's stage-in: shorts at offset 4 of 8 bytes for each thread, first all of them, then a region of 5 from the 3rd,
 * whose last one the threads after it get too, by value and from a buffer. Of 10 threads in groups of 4, the last group has 2 */
static int stages(struct side *s, const uint8_t *air, uint32_t n) {
    uint32_t *b = (void *)(s->mem + at[SMALL]);
    for (uint32_t region = 0; region < 3; region++) {
        uint16_t *v = (void *)(s->mem + at[SMALL] + 1024);
        for (uint32_t i = 0; i < 64; i++) v[i] = (uint16_t)(100 + i);
        memset(b, 0, 40);
        static const uint32_t third[6] = {3, 0, 0, 5, 1, 1};
        if (region == 2) memcpy(s->mem + at[ODD] + 4, third, sizeof third);
        len = 0;
        if (!region) {
            struct ma_compute_pipe *k = add(MA_COMPUTE_PIPE, sizeof *k + n);
            k->id = STAGED, k->staged = 1;
            k->in.attr[0].format = 49, k->in.attr[0].offset = 4, k->in.attr[0].buffer = 5; /* UShort */
            k->in.layout[5].stride = 8, k->in.layout[5].step = 5, k->in.layout[5].rate = 1; /* ThreadPositionInGridX */
            code(&k->code, "staged", n, NULL, 0);
            memcpy(k + 1, air, n);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_dispatch *d = add(MA_DISPATCH, sizeof *d);
        d->pipe = STAGED, d->s.buf[0].id = BUF0 + SMALL, d->s.buf[5] = (struct ma_bind){BUF0 + SMALL, 0, 1024};
        d->size[0] = 4, d->groups[0] = 3, d->threads[0] = 10;
        d->size[1] = d->size[2] = d->groups[1] = d->groups[2] = d->threads[1] = d->threads[2] = 1;
        if (region) d->region[0] = 5 - 2 * (region == 1), d->region[2] = 5, d->region[3] = 1;
        if (region == 2) d->region_buffer = BUF0 + ODD, d->region_offset = 4; /* comes before the values */
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        for (uint32_t i = 0; i < 10; i++) {
            const uint32_t from = region ? 3 + (i < 4 ? i : 4) : i, want = (102 + 4 * from) * 16 + (i < 8 ? 4 : 2);
            if (b[i] != want) return printf("thread %u %s region gave %u instead of %u\n", i, region ? "with a" : "without a", b[i], want), 1;
        }
    }
    return 0;
}
/* a flat color comes from a triangle's first vertex, and a clip distance cuts off the left half. With the winding set, the renderer takes another path to its raster state */
static int flats(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    for (uint32_t k = 0; k < 2; k++) {
        len = 0;
        if (!k) {
            struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[10] + n[11]);
            r->id = TINT, r->colors = 1, r->samples = 1;
            r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
            code(&r->code, "shade", n[10], "tint", n[11]);
            memcpy(r + 1, air[10], n[10]);
            memcpy((uint8_t *)(r + 1) + n[10], air[11], n[11]);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_pass *p = add(MA_PASS, sizeof *p);
        p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
        struct ma_draw *d = add(MA_DRAW, sizeof *d);
        d->pipe = TINT, d->prim = 3, d->instances = 1, d->index_type = ~0u, d->count = 3;
        d->v.buf[0].id = BUF0 + POINTS, d->winding = k;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        const uint8_t *g = s->mem + at[WINDOW] + 128 + STRIDE * (H / 2) + 4 * (W / 2);
        if (g[8] != 64 || g[-8]) return printf("flat color %u instead of 64, and %u where it is clipped (%u)\n", g[8], g[-8], k), 1;
    }
    return 0;
}
/* a raster order group on a member of an argument buffer: 16 triangles over the whole target, each of which turns v into
 * 3v + 1 at every pixel, and one that ran beside another would lose a turn */
static int orders(struct side *s, uint8_t (*air)[65536], const uint32_t *n) {
    enum { SET = 1024, SUMS = 16384 };
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    memcpy(s->mem + at[POINTS], corners, sizeof corners);
    uint32_t *sum = (void *)(s->mem + at[SMALL] + SUMS);
    for (uint32_t i = 0; i < W * H; i++) sum[i] = i;
    len = 0;
    struct ma_args *a = add(MA_ARGS, sizeof *a + n[12]);
    a->code_len = n[12], a->index = 25;
    strcpy(a->name, "ordered");
    memcpy(a + 1, air[12], n[12]);
    if (post(s)) return 1;
    len = 0;
    const uint64_t address = (uint64_t)(BUF0 + SMALL) << 32 | SUMS; /* as the app writes a gpuAddress */
    memcpy(s->mem + at[SMALL] + SET, &address, sizeof address);
    struct ma_render_pipe *r = add(MA_RENDER_PIPE, sizeof *r + n[1] + n[12]);
    r->id = ORDERED, r->colors = 1, r->samples = 1;
    r->color[0] = (struct ma_blend){.format = 80, .mask = 15};
    code(&r->code, "corner", n[1], "ordered", n[12]);
    memcpy(r + 1, air[1], n[1]);
    memcpy((uint8_t *)(r + 1) + n[1], air[12], n[12]);
    add(MA_BEGIN, sizeof(struct ma_cmd));
    struct ma_pass *p = add(MA_PASS, sizeof *p);
    p->colors = 1, p->color[0].tex = LINEAR, p->color[0].clear = 1;
    struct ma_use *u = add(MA_USE, sizeof *u);
    u->id = BUF0 + SMALL, u->write = 1;
    struct ma_draw *d = add(MA_DRAW, sizeof *d);
    d->pipe = ORDERED, d->prim = 3, d->instances = 16, d->index_type = ~0u, d->count = 3;
    d->v.buf[0].id = BUF0 + POINTS;
    d->f.buf[25] = (struct ma_bind){BUF0 + SMALL, 0, SET};
    add(MA_END, sizeof(struct ma_cmd));
    if (post(s)) return 1;
    for (uint32_t i = 0; i < W * H; i++) {
        uint32_t want = i;
        for (int k = 0; k < 16; k++) want = want * 3 + 1;
        if (sum[i] != want) return printf("ordered pixel %u is %u instead of %u\n", i, sum[i], want), 1;
    }
    return 0;
}
/* ASTC blocks of one color each, in every block size: from a buffer into a level of a slice, by the CPU into the next level,
 * one block over another through a view, and what the renderer must refuse */
static int blocks(struct side *s) {
    static const uint8_t dims[15][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {0, 0}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    enum { AW = 400, AH = 250 }; /* no multiple of any height but 5 and 10; large enough for threads */
    uint8_t *mem = s->mem + at[BIG];
    for (uint32_t f = 0; f < 45; f++) { /* sRGB, LDR and HDR, whose texels are half floats */
        const uint32_t bw = dims[f % 15][0], bh = dims[f % 15][1], format = 186 + f / 15 * 18 + f % 15, id = BLOCKS + 2 * f;
        const int hdr = f >= 30;
        if (!bw) continue;
        len = 0;
        for (uint32_t i = 0; i < 2; i++) {
            struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
            *t = (struct ma_texture){t->h, i ? UNPACKED + f : id, i ? hdr ? 115 : f < 15 ? 71 : 70 : format, 3, AW, AH, 1, 2, 2, 1, 1, 0, 0, 0};
        }
        struct ma_view *v = add(MA_VIEW, sizeof *v);
        *v = (struct ma_view){v->h, id + 1, id, hdr ? format : f < 15 ? format + 18 : format - 18, 0, 1, 1, 1, 2};
        if (post(s)) return 1;
        for (uint32_t l = 0; l < 2; l++) {
            const uint32_t w = AW >> l, h = AH >> l, across = (w + bw - 1) / bw, down = (h + bh - 1) / bh, row = across * 16 + 32 * !l;
            uint8_t *to = mem;
            len = 0;
            if (l) {
                struct ma_tex_io *m = add(MA_TEX_WRITE, sizeof *m + row * down);
                m->tex = id, m->slice = 1, m->level = 1, m->stride = row, m->size[0] = w, m->size[1] = h, m->size[2] = 1;
                to = (uint8_t *)(m + 1);
            }
            for (uint32_t i = 0; i < across * down; i++) {
                static const uint8_t solid[8] = {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
                uint8_t *b = to + i / across * row + i % across * 16;
                memcpy(b, solid, 8);
                for (uint32_t c = 0; c < 4; c++) b[8 + 2 * c] = b[9 + 2 * c] = (uint8_t)(i * (2 * c + 1) + c + l);
            }
            if (l) {
                if (post(s)) return 1;
                len = 0;
            }
            add(MA_BEGIN, sizeof(struct ma_cmd));
            for (uint32_t k = 0; !l && k < 2; k++) { /* sizes in whole blocks, then the third block over the second one of row 2 */
                struct ma_copy *m = add(MA_COPY_BT, sizeof *m);
                m->src = BUF0 + BIG, m->dst = k ? id + 1 : id, m->dst_slice = !k, m->row = row, m->image = row * down;
                m->src_offset = k ? 32 : 0, m->dst_origin[0] = k ? bw : 0, m->dst_origin[1] = k ? bh : 0;
                m->size[0] = k ? bw : across * bw, m->size[1] = k ? bh : down * bh, m->size[2] = 1;
            }
            struct ma_copy *m = add(MA_COPY_TT, sizeof *m);
            m->src = id, m->dst = UNPACKED + f, m->src_slice = 1, m->src_level = m->dst_level = l;
            m->size[0] = w, m->size[1] = h, m->size[2] = 1;
            add(MA_END, sizeof(struct ma_cmd));
            if (post(s)) return 1;
            len = 0;
            struct ma_tex_io *g = add(MA_TEX_READ, sizeof *g);
            g->tex = UNPACKED + f, g->level = l, g->stride = w * (hdr ? 8 : 4), g->size[0] = w, g->size[1] = h, g->size[2] = 1;
            if (post(s)) return 1;
            for (uint32_t i = 0; i < w * h * 4; i++) {
                const uint32_t x = i / 4 % w / bw, y = i / 4 / w / bh, c = i % 4, n = !l && x == 1 && y == 1 ? 2 : y * across + x;
                const uint8_t want = (uint8_t)(n * (2 * c + 1) + c + l);
                if (hdr) { /* the 16-bit number / 65536, rounded towards zero, and 65535 as 1 */
                    const uint32_t v = want * 257u, half = ((const uint16_t *)s->data)[i];
                    const double is = half >> 10 ? ldexp(1024 + (half & 1023), (int)(half >> 10) - 9) : ldexp(half, -8);
                    if (v == 65535 ? half != 0x3c00 : is > v || v - is >= v / 1024.0 + !v)
                        return printf("ASTC %ux%u HDR level %u: channel %u of %u is %x\n", bw, bh, l, i, v, half), 1;
                } else if (s->data[i] != want)
                    return printf("ASTC %ux%u format %u level %u: byte %u is %u\n", bw, bh, format, l, i, s->data[i]), 1;
            }
        }
    }
    printf("three refusals follow, as they should: ");
    for (uint32_t k = 0; k < 3; k++) { /* reading blocks back, a block in the middle of another, fewer bytes than blocks */
        len = 0;
        struct ma_tex_io *m = add(k ? MA_TEX_WRITE : MA_TEX_READ, sizeof *m + (k ? 16 : 0));
        m->tex = BLOCKS, m->stride = k == 2 ? 8 : 16, m->origin[0] = k == 1 ? 2 : 0, m->size[0] = 4, m->size[1] = k == 2 ? 8 : 4, m->size[2] = 1;
        if (post(s) != 1) return 1;
    }
    return 0;
}
/* ETC2 and EAC blocks whose texels all are the block's base color, in a level of 14x10: the last blocks reach past its edges */
static int etc(struct side *s) {
    static const uint32_t format[10][2] = {{170, 20}, {172, 22}, {174, 60}, {176, 62}, {178, 70}, {179, 71}, {180, 70}, {181, 71}, {182, 70}, {183, 71}};
    enum { EW = 14, EH = 10 };
    for (uint32_t f = 0; f < 10; f++) {
        const uint32_t eac = f < 4, both = f == 2 || f == 3 || f == 4 || f == 5, bytes = both ? 16 : 8, texel = f < 2 ? 2 : 4;
        len = 0;
        for (uint32_t i = 0; i < 2; i++) {
            struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
            *t = (struct ma_texture){t->h, ETC + 2 * f + i, format[f][i], 2, EW, EH, 1, 1, 1, 1, 1, 0, 0, 0};
        }
        struct ma_tex_io *m = add(MA_TEX_WRITE, sizeof *m + 3 * 4 * bytes);
        m->tex = ETC + 2 * f, m->stride = 4 * bytes, m->size[0] = EW, m->size[1] = EH, m->size[2] = 1;
        uint8_t *b = (uint8_t *)(m + 1);
        for (uint32_t i = 0; i < 12; i++, b += bytes) {
            uint8_t *color = b;
            for (uint32_t k = 0; k < (eac ? 1 + both : both); k++) { /* base, multiplier 1 and table 13, whose fifth step is 0 */
                static const uint8_t fifth[6] = {0x92, 0x49, 0x24, 0x92, 0x49, 0x24};
                b[8 * k] = (uint8_t)(i * 9 + 100 * k), b[8 * k + 1] = 0x1d;
                memcpy(b + 8 * k + 2, fifth, 6);
                color = b + 8 * k + 8;
            }
            /* T mode, whose third color is the second base: red overflows, then 4 bits each of red, green and blue */
            static const uint8_t third[4] = {0xff, 0xff, 0, 0};
            if (eac) continue;
            color[0] = 0x04, color[1] = 0;
            color[2] = (uint8_t)(i << 4 | (15 - i)), color[3] = 0x32;
            memcpy(color + 4, third, 4);
        }
        add(MA_BEGIN, sizeof(struct ma_cmd));
        struct ma_copy *c = add(MA_COPY_TT, sizeof *c);
        c->src = ETC + 2 * f, c->dst = ETC + 2 * f + 1, c->size[0] = EW, c->size[1] = EH, c->size[2] = 1;
        add(MA_END, sizeof(struct ma_cmd));
        if (post(s)) return 1;
        len = 0;
        struct ma_tex_io *g = add(MA_TEX_READ, sizeof *g);
        g->tex = ETC + 2 * f + 1, g->stride = EW * texel, g->size[0] = EW, g->size[1] = EH, g->size[2] = 1;
        if (post(s)) return 1;
        for (uint32_t i = 0; i < EW * EH; i++) {
            const uint32_t n = i / EW / 4 * 4 + i % EW / 4;
            uint8_t want[4] = {(uint8_t)(n * 17), (uint8_t)((15 - n) * 17), 3 * 17, both ? (uint8_t)(n * 9) : 255};
            for (uint32_t k = 0; eac && k <= both; k++) {
                const uint32_t base = (n * 9 + 100 * k) & 255;
                const int32_t v = (int8_t)base < -127 ? -127 : (int8_t)base, a = (v < 0 ? -v : v) * 8;
                const uint32_t u = base * 8 + 4;
                const uint16_t t = f & 1 ? (uint16_t)((v < 0 ? -1 : 1) * (a << 5 | a >> 5)) : (uint16_t)(u << 5 | u >> 6);
                memcpy(want + 2 * k, &t, 2);
            }
            if (memcmp(s->data + i * texel, want, texel)) {
                const uint8_t *is = s->data + i * texel;
                return printf("format %u texel %u is %02x%02x%02x%02x, not %02x%02x%02x%02x\n", format[f][0], i, is[0], is[1], is[2], is[3], want[0], want[1], want[2], want[3]), 1;
            }
        }
    }
    return 0;
}
static int kinds(struct side *s) {
    static const uint32_t made[][8] = {/* id, format, type, w, h, layers, levels, usage */
        {BC1, 130, 2, 64, 64, 1, 7, 7}, {STENCIL, 253, 2, 64, 64, 1, 1, 4}, {SLICES, 80, 3, 16, 16, 4, 1, 1}, {LINES, 80, 1, 16, 1, 4, 1, 1},
        {Z16, 250, 2, 16, 16, 1, 1, 5}, {Z32, 252, 2, 16, 16, 1, 1, 5}};
    static const uint32_t views[][5] = {{ONE, SLICES, 2, 1, 2}, {SOME, SLICES, 2, 2, 3}, {LINE, LINES, 3, 1, 0}}; /* id, of, slice, slices, type */
    len = 0;
    for (unsigned i = 0; i < sizeof made / sizeof *made; i++) {
        struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
        const uint32_t *k = made[i];
        *t = (struct ma_texture){t->h, k[0], k[1], k[2], k[3], k[4], 1, k[5], k[6], 1, k[7], 0, 0, 0};
    }
    for (unsigned i = 0; i < 3; i++) {
        struct ma_view *v = add(MA_VIEW, sizeof *v);
        const uint32_t *k = views[i];
        *v = (struct ma_view){v->h, k[0], k[1], 80, 0, 1, k[2], k[3], k[4]};
    }
    if (post(s)) return 1;
    for (uint32_t l = 0; l < 7; l++) {
        const uint32_t w = 64 >> l, blocks = (w + 3) / 4;
        if (texels(s, MA_TEX_WRITE, BC1, 0, l, w, blocks, 8 * blocks, (uint8_t)l) ||
            texels(s, MA_TEX_READ, BC1, 0, l, w, blocks, 8 * blocks, (uint8_t)l)) return 1;
    }
    if (texels(s, MA_TEX_WRITE, SLICES, 2, 0, 16, 16, 64, 1) || texels(s, MA_TEX_READ, ONE, 0, 0, 16, 16, 64, 1) ||
        texels(s, MA_TEX_WRITE, SOME, 1, 0, 16, 16, 64, 2) || texels(s, MA_TEX_READ, SLICES, 3, 0, 16, 16, 64, 2) ||
        texels(s, MA_TEX_WRITE, LINES, 3, 0, 16, 1, 64, 3) || texels(s, MA_TEX_READ, LINE, 0, 0, 16, 1, 64, 3)) return 1;
    if (texels(s, MA_TEX_WRITE, Z16, 0, 0, 16, 16, 32, 4) || texels(s, MA_TEX_READ, Z16, 0, 0, 16, 16, 32, 4) ||
        texels(s, MA_TEX_WRITE, Z32, 0, 0, 16, 16, 64, 5) || texels(s, MA_TEX_READ, Z32, 0, 0, 16, 16, 64, 5)) return 1;
    len = 0;
    struct ma_texture *t = add(MA_TEXTURE, sizeof *t);
    *t = (struct ma_texture){t->h, BAD, 9999, 2, 4, 4, 1, 1, 1, 1, 1, 0, 0, 0};
    printf("two refusals follow, as they should: ");
    return post(s) != 1 || texels(s, MA_TEX_WRITE, BAD, 0, 0, 4, 4, 16, 0) != 1;
}

int main(int argc, char **argv) {
    if (argc != 5) return fprintf(stderr, "usage: %s GPUD DIR SEED ROUNDS\n", argv[0]), 2;
    static const char *const names[] = {"add", "corner", "plain", "member", "answers", "detail", "texel", "bare", "stencil", "staged", "shade", "tint", "ordered", "cubic", "row", "tile", "alias", "product", "gaps", "samples", "cells", "patch", "band", "encode", "herd", "leaf", "spread", "handles", "numbers", "chosen", "twice", "less", "turns", "slots", "far", "chain", "kept"};
    static uint8_t air[37][65536];
    uint32_t n[37];
    for (int i = 0; i < 37; i++) {
        char path[600];
        snprintf(path, sizeof path, "%s/%s.air", argv[2], names[i]);
        FILE *f = fopen(path, "rb");
        n[i] = f ? (uint32_t)fread(air[i], 1, sizeof air[i], f) : 0;
        if (!n[i]) return perror(path), 1;
        fclose(f);
    }
    int seed = atoi(argv[3]), rounds = atoi(argv[4]), rc = 0;
    srand((unsigned)seed);
    struct side s[2];
    int id = (getpid() % 100000) * 4;
    for (int i = 0; i < 2; i++) start(&s[i], argv[1], id + 2 * i, i);
    app_writes(s[0].mem, 1);
    memcpy(s[1].mem, s[0].mem, ARENA_BYTES);
    for (int i = 0; i < 2 && !rc; i++) {
        setup((uint32_t)(id + 2 * i + 1), air, n);
        if (!(rc = post(&s[i])) && (rc = kinds(&s[i]) || blocks(&s[i]) || etc(&s[i]) || depths(&s[i]) || kindred(&s[i]) || blends(&s[i]) || legacies(&s[i], air, n) || arguments(&s[i], air[3], n[3]) || answers(&s[i], air[4], n[4]) || gaps(&s[i], air[18], n[18]) || samples(&s[i], air, n) || layers(&s[i]) || imageblock(&s[i], air, n) || patches(&s[i], air, n) || commands(&s[i], air[23], n[23]) || meshes(&s[i], air, n) || details(&s[i], air, n) || swizzles(&s[i], air, n) || stencils(&s[i], air[8], n[8]) || stages(&s[i], air[9], n[9]) || flats(&s[i], air, n) || orders(&s[i], air, n) || cubics(&s[i], air[13], n[13]) || rows(&s[i], air[14], n[14]) || tiles(&s[i], air + 15, n + 15) || products(&s[i], air[17], n[17]) || handles(&s[i], air[27], n[27]) || numbers(&s[i], air[28], n[28]) || table(&s[i], air + 29, n + 29) || turns(&s[i], air[32], n[32]) || rated(&s[i], air, n) || slots(&s[i], air + 33, n + 33) || chain(&s[i], air[35], n[35]) || kept(&s[i], air[36], n[36]) || spreads(&s[i], air, n)))
            printf("textures of some kind, ASTC, ETC2 or EAC blocks, depths, copies between depth and color, blend colors, the OpenGL layer's state, argument buffers, swizzles, stage-in, flat colors, raster order, bicubic samples, texture buffers, tile functions, a matrix product, signed texture atomics, block reads, SIMD group copies, a pass with 4 samples and no attachments, a depth slice, an imageblock, patches, indirect commands, meshes, layers and viewports, texture IDs in a buffer, math at its edges, a rate map, more textures than slots or a shader's answers are wrong\n");
    }
    unsigned changed = 0;
    static uint8_t before[ARENA_BYTES];
    for (int r = 0; r < rounds && !rc; r++) {
        memcpy(before, s[0].mem, ARENA_BYTES);
        len = 0;
        add(MA_BEGIN, sizeof(struct ma_cmd));
        for (uint32_t k = 1 + rnd(8); k; k--) {
            uint32_t w = rnd(3);
            w == 0 ? dispatch() : w == 1 ? copy() : pass();
        }
        add(MA_END, sizeof(struct ma_cmd));
        if ((rc = post(&s[0]) | post(&s[1]))) break;
        changed += memcmp(before, s[0].mem, ARENA_BYTES) != 0;
        for (uint32_t k = 0; k < ARENA_BYTES; k++)
            if (s[0].mem[k] != s[1].mem[k]) {
                printf("seed %d, command buffer %d: byte %u is %02x in place and %02x with copies\n", seed, r, k, s[0].mem[k], s[1].mem[k]);
                rc = 1;
                break;
            }
        app_writes(s[0].mem, 0);
        /* the same writes for the other: from the first one's memory, now that both were the same */
        if (!rc) memcpy(s[1].mem, s[0].mem, ARENA_BYTES);
    }
    for (int i = 0; i < 2; i++) {
        kill(s[i].pid, 9);
        waitpid(s[i].pid, NULL, 0);
        unshare(s[i].id);
        unshare(s[i].id + 1);
    }
    if (!rc && changed < (unsigned)rounds / 2) rc = 1, printf("the work changed nothing: a broken test\n");
    printf("seed %d: %d command buffers, %u changed memory: %s\n", seed, rounds, changed, rc ? "FAIL" : "PASS");
    return rc;
}
