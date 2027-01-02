/*
 * SPDX-License-Identifier: MIT
 * Records what one app draws and draws it again elsewhere, to find a wrong picture without the app or its Mac.
 * MALUM_APP_RECORD=NAME:DIR in the daemon's environment records the app with that process name into DIR/NAME-PID.rec,
 * up to MALUM_APP_RECORD_MB (2048). `--replay FILE DIR` saves the last target of each request that draws;
 * with a request's number, also every draw's target in it and the textures the draw reads.
 * A recording holds what the app showed: keep it private. Included by malum_appd.c.
 *
 * The file: struct rec_head, then its bytes. The shared memory a request can see is saved before it, only the pages
 * that changed since the last one.
 */
#define REC_PAGE 16384u
enum { REC_ARENA = 0x4d524541, REC_PAGES, REC_REQUEST };
struct rec_head { uint32_t type, id; uint64_t at, len; double ms; }; /* ms: when; for an arena, len is its size */

/* ---- recording ---- */
struct rec_arena { uint32_t id; struct shm m; uint8_t *last; struct rec_arena *next; };
static FILE *rec_file;
static uint64_t rec_left;
static struct rec_arena *rec_arenas;

static void rec_put(uint32_t type, uint32_t id, uint64_t at, const void *p, uint64_t len) {
    if (!rec_file) return;
    struct rec_head h = {type, id, at, len, now_ms()};
    uint64_t bytes = sizeof h + (p ? len : 0);
    if (bytes > rec_left || fwrite(&h, sizeof h, 1, rec_file) != 1 || (p && len && fwrite(p, len, 1, rec_file) != 1)) {
        printf("app %d: the recording ends here: no room\n", (int)ctl->pid);
        fclose(rec_file);
        rec_file = NULL;
        return;
    }
    rec_left -= bytes;
}
/* fd: opened by the daemon, see rec_open */
static void rec_start(int fd) {
    const char *mb = getenv("MALUM_APP_RECORD_MB");
    rec_file = fdopen(fd, "wb");
    rec_left = (mb ? strtoull(mb, NULL, 0) : 2048) << 20;
    if (rec_file) printf("app %d: recording\n", (int)ctl->pid);
    else printf("app %d: not recorded: %s\n", (int)ctl->pid, strerror(errno));
}
static void rec_pages(struct rec_arena *a) {
    for (size_t at = 0; at < a->m.size;) {
        size_t n = 0;
        while (at + n < a->m.size) {
            size_t k = a->m.size - at - n < REC_PAGE ? a->m.size - at - n : REC_PAGE;
            if (!memcmp(a->last + at + n, a->m.p + at + n, k)) break;
            memcpy(a->last + at + n, a->m.p + at + n, k); /* from the copy: the app may write meanwhile */
            n += k;
        }
        if (n) rec_put(REC_PAGES, a->id, at, a->last + at, n);
        at += n ? n : REC_PAGE;
    }
}
static void rec_request(const uint8_t *in, uint32_t len) {
    if (!rec_file) return;
    for (uint32_t at = 0; at + sizeof(struct ma_cmd) <= len;) {
        const struct ma_cmd *c = (const void *)(in + at);
        if (c->len < sizeof *c || c->len > len - at) break;
        if (c->type == MA_ARENA && c->len >= sizeof(struct ma_arena)) {
            const struct ma_arena *m = (const void *)c;
            struct rec_arena *a = calloc(1, sizeof *a);
            if (a && !shm_open_id(m->surface, 0, &a->m) && (a->last = calloc(1, a->m.size))) {
                a->id = m->id;
                a->next = rec_arenas;
                rec_arenas = a;
                rec_put(REC_ARENA, a->id, 0, NULL, a->m.size);
            } else printf("app %d: arena %u is not recorded\n", (int)ctl->pid, m->id);
        }
        at += (c->len + 7) & ~7u;
    }
    for (struct rec_arena *a = rec_arenas; a; a = a->next) rec_pages(a);
    rec_put(REC_REQUEST, 0, 0, in, len);
    if (rec_file) fflush(rec_file);
    for (uint32_t at = 0; at + sizeof(struct ma_cmd) <= len;) { /* its memory is still needed until here */
        const struct ma_cmd *c = (const void *)(in + at);
        if (c->len < sizeof *c || c->len > len - at) break;
        if (c->type == MA_FREE && c->len >= sizeof(struct ma_free))
            for (struct rec_arena **p = &rec_arenas; *p; p = &(*p)->next)
                if ((*p)->id == ((const struct ma_free *)c)->id) {
                    struct rec_arena *a = *p;
                    *p = a->next;
                    shm_close_it(&a->m);
                    free(a->last);
                    free(a);
                    break;
                }
        at += (c->len + 7) & ~7u;
    }
}

/* ---- replaying ---- */
struct rep_arena { uint32_t id; struct shm m; struct rep_arena *next; };
static struct rep_arena *rep_arenas;
static struct rep_arena *rep_arena(uint32_t id) {
    struct rep_arena *a = rep_arenas;
    while (a && a->id != id) a = a->next;
    return a;
}
static void rep_save(const char *dir, unsigned req, unsigned n, const char *what, uint32_t id, unsigned level, unsigned slice) {
    struct obj *t = get(id, K_TEXTURE);
    if (!t) return;
    unsigned w = t->shape.width >> level, h = t->shape.height >> level;
    unsigned size[3] = {w ? w : 1, h ? h : 1, 1};
    size_t row = (size_t)size[0] * 16; /* no format is wider; rows are padded */
    uint8_t *px = calloc(size[1], row);
    char path[600];
    struct rwa_texture *from = t->tex, *one = NULL;
    unsigned from_level = level, from_slice = slice + t->slice;
    pending = 1;
    int ok = px && !settle() && !tex_in(t);
    if (ok && t->shape.sample_count > 1) { /* only its average can be read */
        struct rwa_texture_shape s = t->shape;
        s.type = 2, s.sample_count = s.mip_levels = s.array_length = 1, s.usage = 5;
        one = rwa_texture_create(dev, &s, why, sizeof why);
        ok = one && !rwa_texture_copy(from, from_slice, 0, zero3, size, one, 0, 0, zero3, why, sizeof why) &&
             !rwa_finish(dev, why, sizeof why);
        from = one, from_level = from_slice = 0;
    }
    if (ok && !rwa_texture_read(from, from_level, from_slice, zero3, size, px, (unsigned)row, why, sizeof why)) {
        snprintf(path, sizeof path, "%s/%05u-%04u-%s-id%u-fmt%u-%ux%u.bin", dir, req, n, what, id, t->shape.pixel_format, size[0],
                 size[1]);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(px, row, size[1], f), fclose(f);
    } else printf("request %u: texture %u is not saved: %s\n", req, id, why);
    if (one) rwa_texture_destroy(one);
    free(px);
}
static int replay(const char *file, const char *dir, long only) {
    static struct ma_ctl fake;
    FILE *f = fopen(file, "rb");
    if (!f) return perror(file), 1;
    ctl = &fake;
    replaying = 1;
    data = malloc(MA_DATA_SIZE);
    uint8_t *in = malloc(MA_DATA_SIZE);
    if (open_device() || !in || !data) return printf("device_open: %s\n", why), 1;
    printf("replaying on %s\n", rwa_device_name(dev));
    struct rec_head h;
    double first = 0;
    unsigned req = 0, refused = 0;
    for (; fread(&h, sizeof h, 1, f) == 1;) {
        if (h.type == REC_ARENA) {
            struct rep_arena *a = calloc(1, sizeof *a);
            if (!a || !(a->m.p = aligned_alloc(65536, (h.len + 65535) & ~65535ull))) return printf("out of memory\n"), 1;
            memset(a->m.p, 0, h.len);
            a->m.size = h.len;
            a->id = h.id;
            a->next = rep_arenas;
            rep_arenas = a;
            continue;
        }
        if (h.type == REC_PAGES) {
            struct rep_arena *a = rep_arena(h.id);
            if (!a || h.len > a->m.size || h.at > a->m.size - h.len) return printf("a damaged recording\n"), 1;
            if (settle()) printf("request %u: %s\n", req, why);
            if (fread(a->m.p + h.at, 1, h.len, f) != h.len) break;
            continue;
        }
        if (h.type != REC_REQUEST || h.len > MA_DATA_SIZE) return printf("a damaged recording\n"), 1;
        if (fread(in, 1, h.len, f) != h.len) break;
        uint32_t len = (uint32_t)h.len;
        unsigned draws = 0, passes = 0;
        struct ma_target last = {0};
        if (!req++) first = h.ms;
        for (uint32_t at = 0; at + sizeof(struct ma_cmd) <= len;) {
            const struct ma_cmd *c = (const void *)(in + at);
            if (c->len < sizeof *c || c->len > len - at) break;
            why[0] = 0;
            const uint32_t bytes = c->len;
            const struct ma_cmd *w = whole(c);
            const uint8_t *end = w == c ? in + at + bytes : (const uint8_t *)w + w->len;
            c = w;
            if (run(c, end) && refused++ < 300) printf("request %u: %s: %s\n", req, named, why);
            passes += c->type == MA_PASS;
            if (c->type == MA_PASS) last = pass.color[0];
            if (c->type == MA_COPY_TT) { /* what a multisample target is resolved into */
                const struct ma_copy *m = (const void *)c;
                last = (struct ma_target){.tex = m->dst, .level = m->dst_level, .slice = m->dst_slice};
            }
            if (c->type == MA_DRAW) {
                const struct ma_draw *m = (const void *)c;
                struct obj *p = get(m->pipe, K_RENDER);
                draws++;
                if (req == only && p) {
                    printf("request %u draw %u: %s, %u vertices x%u\n", req, draws, p->name, m->count, m->instances);
                    for (unsigned i = 0; i < p->decls[1]; i++)
                        if (p->decl[1][i].index < MA_ALL_TEXS)
                            rep_save(dir, req, draws, "reads", texture_id(&m->f, p->decl[1][i].index), 0, 0);
                    rep_save(dir, req, draws, "target", pass.color[0].tex, pass.color[0].level, pass.color[0].slice);
                }
            }
            at += (bytes + 7) & ~7u;
        }
        if (passes) {
            printf("request %u at %.3f s: %u passes, %u draws\n", req, (h.ms - first) / 1e3, passes, draws);
            rep_save(dir, req, 0, "last", last.tex, last.level, last.slice);
        }
    }
    printf("%u requests, %u commands refused\n", req, refused);
    fclose(f);
    return 0;
}
