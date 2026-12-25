/*
 * SPDX-License-Identifier: MIT
 * Draws have to give back their references to the vertex buffers: the driver keeps its own, and one too many keeps a
 * buffer for good. Makes a pipeline and its buffers, draws, and frees them, again and again, on llvmpipe, and counts
 * the driver's buffers: with vertex streams, and without, where a draw binds the pipeline's own small quad. Built and
 * run by test_app_copies.sh.
 *   test_app_streams DIR      DIR has corner.air, fetch.air and plain.air
 */
#include "air_metal.c" /* for the screen, which counts */

enum { ROUNDS = 20, DRAWS = 5 };
static struct pipe_resource *(*create)(struct pipe_screen *, const struct pipe_resource *);
static void (*destroy)(struct pipe_screen *, struct pipe_resource *);
static int buffers; /* that the driver has */
static char err[900];

static struct pipe_resource *counted_create(struct pipe_screen *s, const struct pipe_resource *t) {
    struct pipe_resource *r = create(s, t);
    if (r && t->target == PIPE_BUFFER) p_atomic_inc(&buffers);
    return r;
}
static void counted_destroy(struct pipe_screen *s, struct pipe_resource *r) {
    if (r->target == PIPE_BUFFER) p_atomic_dec(&buffers);
    destroy(s, r);
}
static struct rwa_buffer *filled(struct rwa_device *d, const float *v, size_t n) {
    struct rwa_buffer *b = rwa_buffer_create(d, n, err, sizeof err);
    if (b) memcpy(rwa_buffer_map(b), v, n);
    return b;
}
static int round_of(struct rwa_device *d, struct rwa_texture *t, int streams, uint8_t (*air)[65536], const size_t *n) {
    static const float corners[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1}, color[4] = {0.2f, 0.4f, 0.6f, 1}, black[4];
    static const unsigned zero[3], one[3] = {1, 1, 1};
    struct rwa_render_shape s = {.color_format = {80}, .color_count = 1, .sample_count = 1};
    if (streams) { /* from buffer 2, with nothing in slots 0 and 1; a float4 is format 31 */
        s.vertex_attribute[0] = (struct rwa_vertex_attribute){31, 0, 2};
        s.vertex_layout[2] = (struct rwa_vertex_layout){16, 1, 1};
    }
    struct rwa_render_info info;
    struct rwa_render *p = rwa_render_create(d, air[streams], n[streams], streams ? "fetch" : "corner", air[2], n[2], "plain",
                                             &s, &info, err, sizeof err);
    struct rwa_buffer *v = filled(d, corners, sizeof corners), *c = filled(d, color, sizeof color);
    if (!p || !v || !c) return -1;
    struct rwa_buffer *vb[1] = {v}, *fb[1] = {c};
    const struct rwa_vertex_stream vs[3] = {[2] = {v, 0}};
    struct rwa_draw w = {.color = &t, .color_count = 1, .clear_color = black, .primitive = 3, .vertex_count = 3};
    w.fragment.buffers = fb, w.fragment.buffer_count = 1;
    if (streams) w.vertex_streams = vs, w.vertex_stream_count = 3;
    else w.vertex.buffers = vb, w.vertex.buffer_count = 1;
    for (int i = 0; i < DRAWS; i++)
        if (rwa_render_draw(p, &w, err, sizeof err)) return -1;
    uint8_t px[4]; /* BGRA */
    if (rwa_finish(d, err, sizeof err) || rwa_texture_read(t, 0, 0, zero, one, px, 4, err, sizeof err)) return -1;
    if (px[0] != 153 || px[1] != 102 || px[2] != 51) return snprintf(err, sizeof err, "drew %u %u %u", px[2], px[1], px[0]), -1;
    rwa_buffer_destroy(v);
    rwa_buffer_destroy(c);
    rwa_render_destroy(p);
    return 0;
}
int main(int argc, char **argv) {
    static const char *const names[] = {"corner", "fetch", "plain"};
    static uint8_t air[3][65536];
    size_t n[3];
    if (argc != 2) return fprintf(stderr, "usage: %s DIR\n", argv[0]), 2;
    for (int i = 0; i < 3; i++) {
        char path[600];
        snprintf(path, sizeof path, "%s/%s.air", argv[1], names[i]);
        FILE *f = fopen(path, "rb");
        n[i] = f ? fread(air[i], 1, sizeof air[i], f) : 0;
        if (!n[i]) return perror(path), 1;
        fclose(f);
    }
    struct rwa_device *d = rwa_device_open(err, sizeof err);
    if (!d) return printf("%s\n", err), 1;
    create = d->screen->resource_create, d->screen->resource_create = counted_create;
    destroy = d->screen->resource_destroy, d->screen->resource_destroy = counted_destroy;
    const struct rwa_texture_shape shape = {80, 2, 16, 16, 1, 1, 1, 1, 5};
    struct rwa_texture *t = rwa_texture_create(d, &shape, err, sizeof err);
    if (!t) return printf("%s\n", err), 1;
    int rc = 0;
    for (int streams = 0; streams < 2; streams++) {
        int first = 0; /* what the first round leaves is the context's */
        for (int r = 0; r < ROUNDS; r++) {
            if (round_of(d, t, streams, air, n)) return printf("%s\n", err), 1;
            if (!r) first = buffers;
        }
        const int more = buffers - first;
        printf("%s vertex streams: %d buffers more after %d rounds than after one: %s\n", streams ? "with" : "without", more, ROUNDS,
               more ? "FAIL" : "PASS");
        rc |= more != 0;
    }
    return rc;
}
