/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Built and run by test_app_texels.sh */
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "malum_app_proto.h"

typedef unsigned long NSUInteger;
typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
static int logged;
static void app_log(const char *f, ...) { (void)f; logged++; }
#define IOSurfaceLock(...) ((void)0)
#define IOSurfaceUnlock(...) ((void)0)
#define IOSurfaceGetPlaneCount(s) 0
#define IOSurfaceGetBaseAddressOfPlane(s, p) ((uint8_t *)NULL)
#define IOSurfaceGetBaseAddress(s) ((uint8_t *)NULL)

/* the renderer: checks each write against the texture's blocks and keeps the bytes; reads give them back */
static uint8_t got[1 << 20];
static size_t got_len;
static uint32_t rows_seen, last_size[3];
static int app_run(const uint8_t *p, size_t len, char *err, size_t n, void *out, size_t outlen) {
    const struct ma_tex_io *m = (const void *)p;
    (void)err, (void)n;
    if (out) return memcpy(out, got, outlen), 0;
    if (m->h.len > len || got_len + m->h.len - sizeof *m > sizeof got) return 1;
    memcpy(got + got_len, m + 1, m->h.len - sizeof *m);
    got_len += m->h.len - sizeof *m;
    rows_seen = m->origin[1] + m->size[1];
    memcpy(last_size, m->size, sizeof last_size);
    return 0;
}
#include "bpp.inc"

__attribute__((objc_root_class)) @interface Buffer { @public Class isa; uint8_t *_user, *_mem; } @end
@implementation Buffer @end
__attribute__((objc_root_class)) @interface Texture {
@public
    Class isa;
    NSUInteger _pf, _offset, _stride, _plane, _samples;
    uint32_t _id, _kept;
    void *_surface;
    Buffer *_buffer;
}
@end
static void app_show(Texture *t, uint32_t how) { (void)t, (void)how; }
static void app_canvas_back(void *surface) { (void)surface; }
@implementation Texture
- (Texture *)root { return self; }
#include "texels.inc"
@end

static int failed;
/* rows of `row` bytes end right before a page that can't be read; `want` bytes must arrive (0: refused) */
static void check(const char *name, NSUInteger pf, NSUInteger w, NSUInteger h, size_t row, size_t rows, size_t want) {
    size_t page = (size_t)getpagesize(), n = row * rows, room = (n + page - 1) / page * page;
    uint8_t *m = mmap(NULL, room + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0), *src = m + room - n;
    mprotect(m + room, page, PROT_NONE);
    for (size_t i = 0; i < n; i++) src[i] = (uint8_t)(i * 7 + i / 256);
    Texture *t = class_createInstance(objc_getClass("Texture"), 0);
    MTLRegion r = {{0, 0, 0}, {w, h, 1}};
    t->_pf = pf, t->_samples = 1;
    got_len = rows_seen = 0;
    [t texels:src to:NULL row:row image:0 region:r level:0 slice:0];
    size_t line = want / rows;
    int ok = got_len == want && (want ? !logged && rows_seen == h : logged == 1); /* refusals come last and are logged once */
    for (size_t y = 0; ok && want && y < rows; y++) ok = !memcmp(got + y * line, src + y * row, line);
    if (ok && want) { /* and back into memory of the same size */
        uint8_t *was = malloc(n);
        memcpy(was, src, n);
        memset(src, 0, n);
        [t texels:NULL to:src row:row image:0 region:r level:0 slice:0];
        for (size_t y = 0; ok && y < rows; y++) ok = !memcmp(src + y * row, was + y * row, line);
        free(was);
    }
    printf("%s %s: %zu bytes, size %ux%u\n", ok ? "ok  " : "FAIL", name, got_len, last_size[0], last_size[1]);
    failed |= !ok;
    munmap(m, room + page);
}
/* one texel of a depth texture of two samples, as Chess reads what was clicked: 8 bytes, whatever its rows are */
static void samples(void) {
    uint8_t to[24];
    memset(to, 0xaa, sizeof to);
    for (int i = 0; i < 24; i++) got[i] = (uint8_t)i;
    Texture *t = class_createInstance(objc_getClass("Texture"), 0);
    MTLRegion r = {{900, 1219, 0}, {1, 1, 1}};
    t->_pf = 252, t->_samples = 2;
    [t texels:NULL to:to row:14512 image:0 region:r level:0 slice:0];
    int ok = !logged && !memcmp(to, got, 8) && to[8] == 0xaa;
    printf("%s two samples of one texel\n", ok ? "ok  " : "FAIL");
    failed |= !ok;
}
int main(void) {
    samples();
    check("Maps' BC1 512x512", 130, 512, 512, 1024, 128, 131072);
    check("BC1 2x2, a small mip level", 130, 2, 2, 8, 1, 8);
    check("BC1 10x6, not whole blocks", 130, 10, 6, 24, 2, 48);
    check("BC7 64x64 in wider rows", 152, 64, 64, 512, 16, 4096);
    check("ASTC 8x8 512x512", 194, 512, 512, 1024, 64, 65536);
    check("ASTC 12x12 LDR 100x100", 218, 100, 100, 144, 9, 1296);
    check("ETC2 RGB8 16x16", 180, 16, 16, 32, 4, 128);
    check("RGBA8 16x16", 70, 16, 16, 64, 16, 1024);
    check("R8 16x16 in rows of 64", 10, 16, 16, 64, 16, 256);
    check("RGBA16Float 8x8", 115, 8, 8, 64, 8, 512);
    check("RGBA8 in rows too short", 70, 16, 16, 32, 16, 0);
    check("an unknown format", 999, 16, 16, 16, 16, 0);
    struct ma_block b;
    int gaps = ma_compressed(191, &b) || ma_compressed(209, &b) || ma_compressed(201, &b) || ma_compressed(70, &b) ||
               ma_compressed(240, &b) || ma_compressed(184, &b);
    printf("%s numbers that are no compressed format\n", gaps ? "FAIL" : "ok  ");
    return failed | gaps;
}
