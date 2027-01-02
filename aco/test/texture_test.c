/* SPDX-License-Identifier: MIT */
/* Checks aco/paco_texture.c on the host: layouts that the plug-in's row copies rely on, and the fields of the
 * descriptors as the GPU decodes them (SQ_IMG_RSRC_WORD*, SQ_IMG_SAMP_WORD* of GFX8, or GFX10.3, GFX10.1 or GFX12 with argument 10, 10.1 or 12).
 * With argument 9: GFX9 has no textures yet and says so.
 * Run by test.sh. */
#include <stdio.h>
#include <string.h>

#include "paco_compile.h"
#include "paco_texture.h"

static int failures, checks;
static bool navi, gfx12;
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

static uint32_t bits(const uint32_t *d, unsigned word, unsigned lo, unsigned n) {
   return d[word] >> lo & (n == 32 ? ~0u : (1u << n) - 1);
}
static uint32_t pow2(uint32_t n) { uint32_t p = 1; while (p < n) p *= 2; return p; }
static uint32_t mip(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }

static const uint32_t formats[] = {1,  10, 11, 12, 13, 14, 20, 22, 23, 24, 25, 30, 31, 32,  33,  34,  53,  54,  55,  60,  62, 63, 64,
                                   65, 70, 71, 72, 73, 74, 80, 81, 90, 91, 92, 93, 94, 103, 104, 105, 110, 112, 113, 114, 115,
                                   123, 124, 125, 250, 252};

static void check_levels(const uint32_t *r, uint32_t first, uint32_t last, uint32_t max, const char *what) {
   if (gfx12) CHECK(bits(r, 1, 25, 5) == first && bits(r, 3, 15, 5) == last && bits(r, 1, 12, 5) == max, "%s: levels", what);
   else CHECK(bits(r, 3, 12, 4) == first && bits(r, 3, 16, 4) == last && bits(r, 5, 4, 4) == max, "%s: levels", what);
}

static void check_texture(uint32_t format, uint32_t type, uint32_t w, uint32_t h, uint32_t d, uint32_t layers, uint32_t levels) {
   char err[200] = "", what[100];
   snprintf(what, sizeof what, "format %u type %u %ux%ux%u, %u layers, %u levels", format, type, w, h, d, layers, levels);
   struct paco_texture_layout t = {.format = format, .type = type, .width = w, .height = h, .depth = d, .layers = layers,
                                   .levels = levels};
   CHECK(paco_texture_layout(&t, 0, err, sizeof err), "%s: %s", what, err);
   if (!t.size) return;
   const uint32_t slices0 = type == PACO_TEX_3D ? d : layers;
   uint64_t end = 0;
   if (navi) { /* a slice holds every level, without overlaps */
      for (uint32_t l = 0; l < levels; ++l) {
         const uint64_t from = t.level[l].offset, to = from + (uint64_t)t.level[l].pitch * mip(h, l);
         CHECK(from % (gfx12 ? 128 : 256) == 0 && t.level[l].pitch % (gfx12 ? 128 : 256) == 0 && t.level[l].pitch >= mip(w, l) * t.bpp, "%s: level %u at %llu, pitch %u",
               what, l, (unsigned long long)from, t.level[l].pitch);
         CHECK(to <= t.level[l].slice_bytes && t.level[l].slice_bytes == t.level[0].slice_bytes, "%s: level %u ends at %llu", what, l,
               (unsigned long long)to);
         for (uint32_t m = 0; m < l; ++m)
            CHECK(to <= t.level[m].offset || from >= t.level[m].offset + (uint64_t)t.level[m].pitch * mip(h, m),
                  "%s: levels %u and %u overlap", what, m, l);
      }
      end = slices0 * t.level[0].slice_bytes;
   } else for (uint32_t l = 0; l < levels; ++l) {
      const uint32_t slices = type == PACO_TEX_3D ? mip(slices0, l) : slices0;
      CHECK(t.level[l].offset >= end, "%s: level %u overlaps the one before", what, l);
      CHECK(t.level[l].offset % 256 == 0 && t.level[l].pitch % 8 == 0, "%s: level %u alignment", what, l);
      CHECK(t.level[l].pitch >= mip(w, l) * t.bpp, "%s: level %u pitch %u", what, l, t.level[l].pitch);
      CHECK(t.level[l].slice_bytes >= (uint64_t)t.level[l].pitch * mip(h, l), "%s: level %u slice", what, l);
      if (levels > 1) { /* the GPU pads every size to a power of two, level 0 too */
         CHECK(t.level[l].pitch == pow2(t.level[l].pitch) && t.level[l].pitch >= t.bpp * pow2(mip(w, l)) &&
                  t.level[l].slice_bytes % ((uint64_t)t.level[l].pitch * pow2(mip(h, l))) == 0,
               "%s: level %u pitch %u, slice of %llu", what, l, t.level[l].pitch, (unsigned long long)t.level[l].slice_bytes);
         CHECK(!l || t.level[l].offset >= t.level[l - 1].offset + pow2(type == PACO_TEX_3D ? mip(d, l - 1) : layers) *
                                                                      t.level[l - 1].slice_bytes,
               "%s: level %u starts at %llu", what, l, (unsigned long long)t.level[l].offset);
      }
      end = t.level[l].offset + slices * t.level[l].slice_bytes;
   }
   CHECK(end <= t.size, "%s: %llu bytes, size %llu", what, (unsigned long long)end, (unsigned long long)t.size);

   const uint64_t va = 0xf412345600ull;
   uint32_t r[8];
   struct paco_texture_view v = {.format = format, .type = type, .levels = levels, .layers = layers, .swizzle = {2, 3, 4, 5}};
   CHECK(paco_texture_descriptor(&t, &v, va, r), "%s", what);
   CHECK((bits(r, 0, 0, 32) | (uint64_t)bits(r, 1, 0, 8) << 32) == va >> 8, "%s: base", what);
   static const uint8_t hw[8] = {8, 12, 9, 13, 0, 11, 11, 10}; /* SQ_RSRC_IMG_* */
   CHECK(bits(r, 3, 28, 4) == hw[type], "%s: type %u", what, bits(r, 3, 28, 4));
   CHECK(bits(r, 6, 21, 1) == 0, "%s: DCC on", what);
   if (navi) {
      CHECK((bits(r, 1, 30, 2) | bits(r, 2, 0, 12) << 2) == w - 1 && bits(r, 2, 14, 14) == h - 1, "%s: size", what);
      CHECK(gfx12 ? bits(r, 1, 17, 8) : bits(r, 1, 20, 9), "%s: no hardware format", what);
      check_levels(r, 0, levels - 1, levels - 1, what);
      CHECK(bits(r, 3, 20, 5) == 0, "%s: swizzle mode %u, not linear", what, bits(r, 3, 20, 5));
      CHECK(bits(r, 4, 0, 13) == (type == PACO_TEX_3D ? d : layers) - 1 && bits(r, 4, 16, 13) == 0, "%s: slices", what);
      const uint32_t row = gfx12 ? 128 : 256; /* bytes the GPU pads a row to, if the descriptor names no pitch */
      if (levels == 1) CHECK(t.level[0].pitch == (w * t.bpp + row - 1) / row * row, "%s: pitch %u", what, t.level[0].pitch);
      return;
   }
   CHECK(bits(r, 2, 0, 14) == w - 1 && bits(r, 2, 14, 14) == h - 1, "%s: size", what);
   CHECK(bits(r, 3, 12, 4) == 0 && bits(r, 3, 16, 4) == levels - 1, "%s: levels", what);
   CHECK(bits(r, 3, 20, 5) == 8, "%s: tiling index %u, not linear", what, bits(r, 3, 20, 5));
   CHECK((bits(r, 4, 13, 14) + 1) * t.bpp == t.level[0].pitch, "%s: pitch", what);
   if (type == PACO_TEX_3D) CHECK(bits(r, 4, 0, 13) == d - 1, "%s: depth", what);
   else CHECK(bits(r, 5, 0, 13) == 0 && bits(r, 5, 13, 13) == layers - 1, "%s: layers", what);
}

int main(int argc, char **argv) {
   const bool navi14 = argc > 1 && !strcmp(argv[1], "10.1");
   gfx12 = argc > 1 && !strcmp(argv[1], "12");
   navi = gfx12 || navi14 || (argc > 1 && !strcmp(argv[1], "10"));
   paco_set_gfx(gfx12 ? PACO_GFX12 : navi14 ? PACO_GFX10_1 : navi ? PACO_GFX10 : PACO_GFX8);
   if (argc > 1 && !strcmp(argv[1], "9")) {
      struct paco_texture_layout t = {.format = 125, .type = PACO_TEX_2D, .width = 64, .height = 8, .depth = 1, .layers = 1, .levels = 1};
      const struct paco_texture_view v = {.format = 125, .type = PACO_TEX_2D, .levels = 1, .layers = 1};
      char err[200] = "";
      uint32_t desc[8];
      CHECK(paco_texture_layout(&t, 0, err, sizeof err), "%s", err);
      paco_set_gfx(PACO_GFX9);
      CHECK(!paco_texture_descriptor(&t, &v, 0, desc), "GFX9 gets a descriptor");
      CHECK(!paco_texture_layout(&t, 0, err, sizeof err) && strstr(err, "GFX9"), "GFX9 gets a layout");
      const struct paco_sampler sampler = {.min_linear = 1, .mag_linear = 1, .lod_max = 1e30f};
      desc[0] = desc[1] = desc[2] = desc[3] = ~0u;
      paco_sampler_descriptor(&sampler, desc);
      CHECK(!(desc[0] | desc[1] | desc[2] | desc[3]), "GFX9 gets a sampler");
      printf("GFX9 refuses textures: %s\n", failures ? "FAIL" : "PASS");
      return failures != 0;
   }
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

   /* a texture on a buffer keeps the app's pitch */
   char err[200] = "";
   struct paco_texture_layout t = {.format = 125, .type = PACO_TEX_2D, .width = 100, .height = 10, .depth = 1, .layers = 1, .levels = 1};
   uint32_t r[8];
   struct paco_texture_view v = {.format = 125, .type = PACO_TEX_2D, .levels = 1, .layers = 1, .swizzle = {2, 3, 4, 5}};
   if (navi14) { /* which it can't on RDNA1, unless it is the one the GPU takes anyway */
      CHECK(!paco_texture_layout(&t, 4096, err, sizeof err) && strstr(err, "1792"), "a pitch this GPU can't use: %s", err);
      CHECK(paco_linear_pitch_align(125) == 256, "the pitch's alignment");
      CHECK(paco_texture_layout(&t, 1792, err, sizeof err) && t.size == 9 * 1792 + 1600, "%s", err);
      CHECK(paco_texture_descriptor(&t, &v, 0x100000, r) && bits(r, 4, 0, 14) == 0, "a pitch in the descriptor");
      t.height = 1;
      CHECK(paco_texture_layout(&t, 4096, err, sizeof err), "one row has no pitch: %s", err);
      t.height = 10;
   } else {
      CHECK(paco_texture_layout(&t, 4096, err, sizeof err) && t.size == 9 * 4096 + 1600, "%s", err);
      CHECK(paco_texture_descriptor(&t, &v, 0x100000, r) && (navi ? bits(r, 4, 0, 14) : bits(r, 4, 13, 14)) == 255, "pitch");
   }
   CHECK(!paco_texture_layout(&t, 1600, err, sizeof err), "a pitch the GPU can't use");

   /* a view: levels 2-3 of layer 4 as 2D, another format of the same size, channels swapped, alpha one */
   t = (struct paco_texture_layout){.format = 70, .type = PACO_TEX_2D_ARRAY, .width = 256, .height = 128, .depth = 1, .layers = 6,
                                    .levels = 5};
   v = (struct paco_texture_view){.format = 55, .type = PACO_TEX_2D, .first_level = 2, .levels = 2, .first_layer = 4, .layers = 1,
                                  .swizzle = {2, 3, 4, 5}};
   CHECK(paco_texture_layout(&t, 0, err, sizeof err), "%s", err);
   CHECK(paco_texture_descriptor(&t, &v, 0, r), "view");
   if (navi) {
      check_levels(r, 2, 3, 4, "view");
      CHECK(bits(r, 0, 0, 32) == 4 * t.level[0].slice_bytes >> 8 && (bits(r, 1, 30, 2) | bits(r, 2, 0, 12) << 2) == 255 &&
               bits(r, 2, 14, 14) == 127 && bits(r, 4, 0, 14) == 0 && bits(r, 4, 16, 13) == 0,
            "a 2D view starts at its slice and has the size of level 0");
      CHECK((gfx12 ? bits(r, 1, 17, 8) : bits(r, 1, 20, 9)) == 22, "R32F is GFX10_FORMAT_32_FLOAT and GFX11_FORMAT_32_FLOAT");
      v.type = PACO_TEX_2D_ARRAY, v.first_layer = 3, v.layers = 2;
      CHECK(paco_texture_descriptor(&t, &v, 0, r) && !bits(r, 0, 0, 32) && bits(r, 4, 0, 13) == 4 && bits(r, 4, 16, 13) == 3,
            "an array view keeps the address, and names its first and last layer");
      v.type = PACO_TEX_2D, v.first_layer = 4, v.layers = 1;
   } else {
      CHECK(bits(r, 3, 12, 4) == 0 && bits(r, 3, 16, 4) == 1, "view levels, counted from its first");
      CHECK(bits(r, 0, 0, 32) == t.level[2].offset >> 8 && bits(r, 2, 0, 14) == 63 && bits(r, 2, 14, 14) == 31 &&
               (bits(r, 4, 13, 14) + 1) * 4 == t.level[2].pitch && bits(r, 3, 25, 1) == 1 && bits(r, 3, 20, 5) == 8,
            "a view starts at its first level");
      CHECK(bits(r, 5, 0, 13) == 4 && bits(r, 5, 13, 13) == 4, "view layers");
      CHECK(bits(r, 1, 20, 6) == 4 && bits(r, 1, 26, 4) == 7, "R32F is DATA_FORMAT_32, NUM_FORMAT_FLOAT");
   }
   CHECK(bits(r, 3, 0, 12) == (4u | 0u << 3 | 0u << 6 | 1u << 9), "R32F reads (r, 0, 0, 1): 0x%x", bits(r, 3, 0, 12));
   v.format = 70;
   v.swizzle[0] = 4, v.swizzle[2] = 2, v.swizzle[3] = 1;
   CHECK(paco_texture_descriptor(&t, &v, 0, r) && bits(r, 3, 0, 12) == (6u | 5u << 3 | 4u << 6 | 1u << 9), "swizzle 0x%x",
         bits(r, 3, 0, 12));
   v.format = 125;
   CHECK(!paco_texture_descriptor(&t, &v, 0, r), "a view with another texel size");
   v.format = 70, v.first_level = 4;
   CHECK(!paco_texture_descriptor(&t, &v, 0, r), "a view past the last level");

   /* what can't be made says so */
   static const struct paco_texture_layout bad[] = {
      {.format = 130, .type = 2, .width = 4, .height = 4, .depth = 1, .layers = 1, .levels = 1},     /* BC1 */
      {.format = 70, .type = 4, .width = 4, .height = 4, .depth = 1, .layers = 1, .levels = 1},      /* multisample */
      {.format = 70, .type = 2, .width = 16385, .height = 4, .depth = 1, .layers = 1, .levels = 1},
      {.format = 70, .type = 2, .width = 4, .height = 4, .depth = 1, .layers = 1, .levels = 4},
      {.format = 70, .type = 2, .width = 4, .height = 0, .depth = 1, .layers = 1, .levels = 1},
   };
   for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
      t = bad[i];
      err[0] = 0;
      CHECK(!paco_texture_layout(&t, 0, err, sizeof err) && err[0], "bad texture %u", i);
   }

   /* samplers: linear, repeat, LOD clamps in 1/256 */
   const struct paco_sampler linear = {.min_linear = 1, .mag_linear = 1, .mip = 2, .address = {2, 0, 4}, .lod_min = 1.5f, .lod_max = 1e30f};
   uint32_t s[4];
   paco_sampler_descriptor(&linear, s);
   CHECK(bits(s, 0, 0, 3) == 0 && bits(s, 0, 3, 3) == 2 && bits(s, 0, 6, 3) == 6, "address modes");
   const unsigned lod = gfx12 ? 13 : 12; /* bits of each clamp */
   CHECK(bits(s, 1, 0, lod) == 384 && bits(s, 1, lod, lod) >= 14 * 256, "LOD clamps %u %u", bits(s, 1, 0, lod), bits(s, 1, lod, lod));
   CHECK(bits(s, 2, 20, 2) == 1 && bits(s, 2, 22, 2) == 1 && bits(s, 2, 26, 2) == 2, "filters");
   printf("%d checks, %d failed\n", checks, failures);
   return failures != 0;
}
