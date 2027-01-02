/* SPDX-License-Identifier: MIT */
/* Checks aco/paco_xe_texture.c on the host: the layouts that row copies rely on, and the fields of the states as the card decodes them
 * (RENDER_SURFACE_STATE and SAMPLER_STATE in Mesa's src/intel/genxml). Run by test.sh. */
#include <stdio.h>
#include <string.h>

#include "paco_compile.h"
#include "paco_texture.h"

static int failures, checks;
#define CHECK(c, ...)                                                                                                  \
   do {                                                                                                                \
      checks++;                                                                                                        \
      if (!(c)) {                                                                                                      \
         failures++;                                                                                                   \
         printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #c);                                                            \
         printf(__VA_ARGS__);                                                                                          \
         printf("\n");                                                                                                 \
      }                                                                                                                \
   } while (0)

static uint32_t bits(const uint32_t *d, unsigned word, unsigned lo, unsigned n) { return d[word] >> lo & (n == 32 ? ~0u : (1u << n) - 1); }
static uint32_t mip(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }

static const uint32_t formats[] = {1,  10, 11, 12, 13, 14, 20, 22, 23, 24, 25, 30, 32,  33,  34,  53,  54,  55,  60,  62, 63, 64, 65, 70,
                                   71, 72, 73, 74, 80, 81, 90, 91, 92, 93, 94, 103, 104, 105, 110, 112, 113, 114, 115, 123, 124, 125, 250, 252};

static void check_texture(uint32_t format, uint32_t type, uint32_t w, uint32_t h, uint32_t d, uint32_t layers, uint32_t levels) {
   static unsigned char used[1 << 20]; /* by 16 bytes */
   char err[200] = "", what[100];
   snprintf(what, sizeof what, "format %u type %u %ux%ux%u, %u layers, %u levels", format, type, w, h, d, layers, levels);
   struct paco_texture_layout t = {.format = format, .type = type, .width = w, .height = h, .depth = d, .layers = layers, .levels = levels};
   CHECK(paco_texture_layout(&t, 0, err, sizeof err), "%s: %s", what, err);
   if (!t.size) return;
   memset(used, 0, sizeof used);
   bool apart = true, inside = true;
   for (uint32_t l = 0; l < levels; l++)
      for (uint32_t s = 0; s < (type == PACO_TEX_3D ? mip(d, l) : layers); s++) {
         const struct paco_plane p = paco_plane(&t, l, s);
         for (uint32_t y = 0; y < mip(h, l); y++) {
            const uint64_t from = paco_plane_offset(&p, 0, y), to = from + mip(w, l) * t.bpp;
            inside &= to <= t.size;
            for (uint64_t b = from / 16; b < (to + 15) / 16 && b < sizeof used; b++) apart &= !used[b], used[b] = 1;
         }
      }
   CHECK(inside, "%s: past its end", what);
   CHECK(apart, "%s: rows overlap", what);

   const uint64_t va = 0xf412345600ull;
   uint32_t s[PACO_XE_MAX_STATES][16];
   const struct paco_texture_view v = {.format = format, .type = type, .levels = levels, .layers = layers, .swizzle = {2, 3, 4, 5}};
   CHECK(paco_xe_texture_states(&t, &v, va, s) == 1 + levels, "%s: states", what);
   static const uint8_t hw[8] = {0, 0, 1, 1, 0, 3, 3, 2}; /* SURFTYPE_* */
   for (uint32_t i = 0; i <= levels; i++) {
      const uint32_t *r = s[i];
      if (i && bits(r, 0, 29, 3) == 7) { /* no access as an image */
         CHECK(format == 11 || format == 93 || format == 71 || format == 81, "%s: no image", what);
         continue;
      }
      const bool cube = type == PACO_TEX_CUBE || type == PACO_TEX_CUBE_ARRAY;
      CHECK(bits(r, 0, 29, 3) == (i && cube ? 1u : hw[type]), "%s: type %u", what, bits(r, 0, 29, 3));
      CHECK((bits(r, 8, 0, 32) | (uint64_t)bits(r, 9, 0, 32) << 32) == va, "%s: address", what);
      CHECK(bits(r, 0, 12, 2) == 0 && bits(r, 1, 24, 7) == 2, "%s: tiling %u, MOCS %u", what, bits(r, 0, 12, 2), bits(r, 1, 24, 7));
      CHECK(bits(r, 2, 0, 14) == w - 1 && bits(r, 2, 16, 14) == h - 1 && (type < PACO_TEX_2D || bits(r, 3, 0, 18) == t.level[0].pitch - 1), "%s: size", what);
      if (i) CHECK(bits(r, 5, 0, 4) == 0 && bits(r, 5, 4, 4) == i - 1, "%s: level %u of an image", what, bits(r, 5, 4, 4));
      else CHECK(bits(r, 5, 0, 4) == levels - 1 && bits(r, 5, 4, 4) == 0, "%s: levels", what);
   }
}

int main(void) {
   char err[200] = "";
   uint32_t s[PACO_XE_MAX_STATES][16];
   paco_set_gfx(PACO_XE2);
   for (unsigned i = 0; i < sizeof formats / sizeof *formats; ++i) {
      const uint32_t f = formats[i];
      CHECK(paco_format_bytes(f), "format %u", f);
      check_texture(f, PACO_TEX_1D, 1000, 1, 1, 1, 1);
      check_texture(f, PACO_TEX_2D, 1, 1, 1, 1, 1);
      check_texture(f, PACO_TEX_2D, 641, 479, 1, 1, 1);
      check_texture(f, PACO_TEX_2D, 640, 300, 1, 1, 10);
      check_texture(f, PACO_TEX_2D, 16384, 7, 1, 1, 1);
      check_texture(f, PACO_TEX_2D_ARRAY, 100, 60, 1, 5, 7);
      check_texture(f, PACO_TEX_CUBE, 64, 64, 1, 6, 7);
      check_texture(f, PACO_TEX_3D, 33, 17, 9, 1, 1);
      check_texture(f, PACO_TEX_3D, 64, 32, 16, 1, 7);
   }
   CHECK(!paco_format_bytes(31), "rg8Unorm_srgb, which the card lacks");

   /* a texture on a buffer keeps the app's pitch */
   struct paco_texture_layout t = {.format = 125, .type = PACO_TEX_2D, .width = 100, .height = 10, .depth = 1, .layers = 1, .levels = 1};
   struct paco_texture_view v = {.format = 125, .type = PACO_TEX_2D, .levels = 1, .layers = 1, .swizzle = {2, 3, 4, 5}};
   CHECK(paco_texture_layout(&t, 4096, err, sizeof err) && t.size == 9 * 4096 + 1600, "%s", err);
   CHECK(paco_xe_texture_states(&t, &v, 0x100000, s) == 2 && bits(s[0], 3, 0, 18) == 4095, "pitch");
   CHECK(!paco_texture_layout(&t, 1600, err, sizeof err), "a pitch that isn't aligned");

   /* a view: levels 2-3 of layer 4 as 2D, red and blue swapped, alpha one */
   t = (struct paco_texture_layout){.format = 70, .type = PACO_TEX_2D_ARRAY, .width = 256, .height = 128, .depth = 1, .layers = 6, .levels = 5};
   v = (struct paco_texture_view){.format = 70, .type = PACO_TEX_2D, .first_level = 2, .levels = 2, .first_layer = 4, .layers = 1, .swizzle = {4, 3, 2, 1}};
   CHECK(paco_texture_layout(&t, 0, err, sizeof err), "%s", err);
   CHECK(paco_xe_texture_states(&t, &v, 0, s) == 3, "view");
   CHECK(bits(s[0], 5, 0, 4) == 1 && bits(s[0], 5, 4, 4) == 2 && bits(s[0], 4, 18, 11) == 4, "a view's levels and layer");
   CHECK(bits(s[0], 7, 16, 12) == (6u << 9 | 5u << 6 | 4u << 3 | 1u), "swizzle 0x%x", bits(s[0], 7, 16, 12));
   CHECK(bits(s[2], 5, 0, 4) == 0 && bits(s[2], 5, 4, 4) == 3 && bits(s[2], 4, 18, 11) == 4 && bits(s[2], 7, 16, 12) == (4u << 9 | 5u << 6 | 6u << 3 | 7u), "an image of its second level");
   v.format = 125;
   CHECK(!paco_xe_texture_states(&t, &v, 0, s), "a view with another texel size");

   /* samplers: linear, repeat, LOD clamps in 1/256 */
   const struct paco_sampler linear = {.min_linear = 1, .mag_linear = 1, .mip = 2, .address = {2, 0, 5}, .border = 2, .compare = 1, .lod_min = 1.5f, .lod_max = 1e30f};
   uint32_t r[4];
   paco_xe_sampler_state(&linear, r);
   CHECK(bits(r, 0, 14, 3) == 1 && bits(r, 0, 17, 3) == 1 && bits(r, 0, 20, 2) == 3, "filters");
   CHECK(bits(r, 1, 20, 12) == 384 && bits(r, 1, 8, 12) == 14 * 256 && bits(r, 1, 1, 3) == 4, "LOD clamps and comparison");
   CHECK(bits(r, 2, 6, 18) == (128 + 128) / 64, "the border color's place");
   CHECK(bits(r, 3, 6, 3) == 0 && bits(r, 3, 3, 3) == 2 && bits(r, 3, 0, 3) == 4, "address modes");
   printf("%d checks, %d failed\n", checks, failures);
   return failures != 0;
}
