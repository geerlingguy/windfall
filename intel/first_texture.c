/* SPDX-License-Identifier: MIT */
/* For first.sh: prints the texture that shaders.cpp uses, as aco/paco_xe_texture.c lays it out and describes it at a fixed address. */
#include <stdio.h>
#include <string.h>

#include "paco_compile.h"
#include "paco_texture.h"

static void print_words(const uint32_t *w, int n, const char *end) {
   printf("    {");
   for (int i = 0; i < n; i++) printf("0x%x%s", w[i], i < n - 1 ? ", " : "}");
   printf("%s\n", end);
}

int main(void) {
   const uint64_t va = 0x4000080000;
   char err[200] = "";
   struct paco_texture_layout t = {.format = 70 /* rgba8Unorm */, .type = PACO_TEX_2D_ARRAY, .width = 64, .height = 32, .depth = 1, .layers = 3, .levels = 3};
   const struct paco_texture_view v = {.format = t.format, .type = t.type, .levels = t.levels, .layers = t.layers, .swizzle = {2, 3, 4, 5}};
   uint32_t states[PACO_XE_MAX_STATES][16];
   paco_set_gfx(PACO_XE2);
   const unsigned n = paco_texture_layout(&t, 0, err, sizeof err) ? paco_xe_texture_states(&t, &v, va, states) : 0;
   if (!n) {
      fprintf(stderr, "no texture: %s\n", err);
      return 1;
   }
   printf("// A texture of %u x %u texels of 4 bytes, %u layers and %u levels\n", t.width, t.height, t.layers, t.levels);
   printf("inline constexpr uint64_t kTextureAddress = 0x%llx;\n", (unsigned long long)va);
   printf("inline constexpr uint32_t kTextureWidth = %u, kTextureHeight = %u, kTextureLayers = %u, kTextureLevels = %u, kTextureBytes = %u;\n", t.width, t.height, t.layers, t.levels, (unsigned)t.size);
   printf("struct Level { uint32_t offset, pitch, layerBytes; };\ninline constexpr Level kTexture[] = {\n");
   for (uint32_t l = 0; l < t.levels; l++) printf("    {%u, %u, %u},\n", (unsigned)t.level[l].offset, t.level[l].pitch, (unsigned)t.level[l].slice_bytes);
   printf("};\ninline constexpr uint32_t kTextureStates[][16] = {\n");
   for (unsigned i = 0; i < n; i++) print_words(states[i], 16, ",");
   printf("};\n");
   struct paco_sampler s;
   uint32_t sampler[4];
   paco_inline_sampler(34901797600496201ull, &s); /* first.ll's */
   paco_xe_sampler_state(&s, sampler);
   printf("inline constexpr uint32_t kSamplerState[] =\n");
   print_words(sampler, 4, ";");
   return 0;
}
