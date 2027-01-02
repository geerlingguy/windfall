/* SPDX-License-Identifier: MIT */
/*
 * paco_xe_texture: textures and samplers for Intel's Battlemage cards, for paco_texture.c.
 *
 * ISL, Mesa's library for surfaces on Intel, lays the textures out and describes them. All are linear for now: rows of texels, as
 * on AMD's cards, so that copies can fill and read them. A kernel names a texture or a sampler by the byte offset of its state in
 * one heap (paco_xe2.h), where the driver puts what is made here.
 */
#include <string.h>

#include "paco_nak.h"
#include "paco_texture.h"
#include "paco_xe2.h"

#include "util/format/u_format.h"
#include "util/u_math.h"

#ifndef PACO_NO_BRW

#include <pthread.h>

#include "dev/intel_device_info.h"
#include "isl/isl.h"
#include "paco_intel.h"

#define GFX_VERx10 200
#define __gen_address_type uint64_t
#define __gen_user_data void
static inline uint64_t
__gen_combine_address(void *data, void *loc, uint64_t address, uint32_t delta)
{
   (void)data, (void)loc;
   return address + delta;
}
#include "genxml/gen_macros.h"
#include "genxml/genX_pack.h"

static struct isl_device g_isl;
static pthread_once_t g_isl_once = PTHREAD_ONCE_INIT;

static void
start_isl(void)
{
   paco_intel_options();
   isl_device_init(&g_isl, paco_intel_device());
}

/* The card's format, and where the sampler finds the texel's red to alpha in what that gives. Depth textures are only read and
 * compared here, so they have a color format's layout. */
static enum isl_format
card_format(enum pipe_format f, uint8_t swizzle[4])
{
   static const uint8_t k_all[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
   static const uint8_t k_red[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1};
   const bool red = f == PIPE_FORMAT_R8_SRGB; /* the card has it as luminance only */
   memcpy(swizzle, red ? k_red : k_all, 4);
   switch (f) {
   case PIPE_FORMAT_NONE:
   case PIPE_FORMAT_R8G8_SRGB: /* the card has no such format */
      return ISL_FORMAT_UNSUPPORTED;
   case PIPE_FORMAT_A8_UNORM: return ISL_FORMAT_A8_UNORM; /* Mesa takes R8_UNORM, whose writes store red */
   case PIPE_FORMAT_Z16_UNORM: return ISL_FORMAT_R16_UNORM;
   case PIPE_FORMAT_Z32_FLOAT: return ISL_FORMAT_R32_FLOAT;
   default: return isl_format_for_pipe_format(f);
   }
}

bool
paco_xe_format(enum pipe_format format)
{
   uint8_t swizzle[4];
   pthread_once(&g_isl_once, start_isl);
   const enum isl_format f = card_format(format, swizzle);
   return f != ISL_FORMAT_UNSUPPORTED && isl_format_supports_sampling(g_isl.info, f);
}

static bool
is_cube(uint32_t type)
{
   return type == PACO_TEX_CUBE || type == PACO_TEX_CUBE_ARRAY;
}

static bool
make_surface(const struct paco_texture_layout *t, uint32_t pitch, struct isl_surf *surf)
{
   uint8_t swizzle[4];
   pthread_once(&g_isl_once, start_isl);
   const enum isl_format format = card_format(paco_pipe_format(t->format), swizzle);
   if (format == ISL_FORMAT_UNSUPPORTED)
      return false;
   const struct isl_surf_init_info info = {
      .dim = t->type == PACO_TEX_3D                                          ? ISL_SURF_DIM_3D
             : t->type == PACO_TEX_1D || t->type == PACO_TEX_1D_ARRAY ? ISL_SURF_DIM_1D
                                                                             : ISL_SURF_DIM_2D,
      .format = format,
      .width = t->width,
      .height = t->height,
      .depth = t->depth,
      .levels = t->levels,
      .array_len = t->layers,
      .samples = 1,
      .row_pitch_B = pitch,
      .usage = ISL_SURF_USAGE_TEXTURE_BIT | ISL_SURF_USAGE_STORAGE_BIT | (is_cube(t->type) ? ISL_SURF_USAGE_CUBE_BIT : 0),
      .tiling_flags = ISL_TILING_LINEAR_BIT,
   };
   if (!isl_surf_init_s(&g_isl, surf, &info))
      return false;
   if (pitch || surf->row_pitch_B % 64 == 0)
      return true;
   /* ISL would pack the rows; whole cache lines are better for copies */
   struct isl_surf_init_info wide = info;
   wide.row_pitch_B = align(surf->row_pitch_B, 64);
   return isl_surf_init_s(&g_isl, surf, &wide);
}

static uint64_t
slice_offset(const struct isl_surf *surf, uint32_t bpp, unsigned level, unsigned slice)
{
   uint32_t x, y, z, a;
   const bool deep = surf->dim == ISL_SURF_DIM_3D;
   isl_surf_get_image_offset_el(surf, level, deep ? 0 : slice, deep ? slice : 0, &x, &y, &z, &a);
   return (uint64_t)y * surf->row_pitch_B + (uint64_t)x * bpp;
}

/* The rest of paco_texture_layout; pitch: 0, or that of a texture on a buffer */
bool
paco_xe_layout(struct paco_texture_layout *t, uint32_t pitch)
{
   struct isl_surf surf;
   if (!make_surface(t, pitch, &surf))
      return false;
   for (unsigned l = 0; l < t->levels; l++) {
      const unsigned slices = t->type == PACO_TEX_3D ? u_minify(t->depth, l) : t->layers;
      t->level[l].offset = slice_offset(&surf, t->bpp, l, 0);
      t->level[l].slice_bytes = slices > 1 ? slice_offset(&surf, t->bpp, l, 1) - t->level[l].offset : surf.size_B;
      t->level[l].pitch = surf.row_pitch_B;
   }
   t->size = surf.size_B;
   return true;
}

static enum isl_channel_select
channel(uint8_t swizzle)
{
   static const uint8_t k[6] = {
      [PIPE_SWIZZLE_X] = ISL_CHANNEL_SELECT_RED,   [PIPE_SWIZZLE_Y] = ISL_CHANNEL_SELECT_GREEN,
      [PIPE_SWIZZLE_Z] = ISL_CHANNEL_SELECT_BLUE,  [PIPE_SWIZZLE_W] = ISL_CHANNEL_SELECT_ALPHA,
      [PIPE_SWIZZLE_0] = ISL_CHANNEL_SELECT_ZERO,  [PIPE_SWIZZLE_1] = ISL_CHANNEL_SELECT_ONE,
   };
   return k[swizzle];
}

void
paco_xe_null_state(uint32_t state[PACO_XE2_SURFACE_DWORDS])
{
   pthread_once(&g_isl_once, start_isl);
   isl_null_fill_state(&g_isl, state, .size = {{1}, {1}, {1}});
}

unsigned
paco_xe_texture_states(const struct paco_texture_layout *t, const struct paco_texture_view *v, uint64_t va,
                       uint32_t states[PACO_XE_MAX_STATES][PACO_XE2_SURFACE_DWORDS])
{
   static const uint8_t k_swizzle[6] = {PIPE_SWIZZLE_0, PIPE_SWIZZLE_1, PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
   const bool one_d = v->type == PACO_TEX_1D || v->type == PACO_TEX_1D_ARRAY;
   uint8_t own[4], view_swizzle[4], swz[4];
   struct isl_surf surf;
   if (!paco_view_fits(t, v) || va % PACO_TEX_BASE_ALIGN || one_d != (t->type == PACO_TEX_1D || t->type == PACO_TEX_1D_ARRAY) ||
       !paco_xe_format(paco_pipe_format(v->format)) || !make_surface(t, t->level[0].pitch, &surf))
      return 0;
   if (is_cube(v->type)) /* a cube view of a 2D array: the layout is the same */
      surf.usage |= ISL_SURF_USAGE_CUBE_BIT;
   const enum isl_format format = card_format(paco_pipe_format(v->format), own);
   for (unsigned i = 0; i < 4; i++)
      view_swizzle[i] = v->swizzle[i] < 6 ? k_swizzle[v->swizzle[i]] : PIPE_SWIZZLE_X + i;
   util_format_compose_swizzles(own, view_swizzle, swz);
   struct isl_view view = {
      .usage = ISL_SURF_USAGE_TEXTURE_BIT | (is_cube(v->type) ? ISL_SURF_USAGE_CUBE_BIT : 0),
      .format = format,
      .base_level = v->first_level,
      .levels = v->levels,
      .base_array_layer = v->first_layer,
      .array_len = v->layers,
      .swizzle = {channel(swz[0]), channel(swz[1]), channel(swz[2]), channel(swz[3])},
   };
   const uint32_t mocs = PACO_XE2_CACHED << 1;
   isl_surf_fill_state(&g_isl, states[0], .surf = &surf, .view = &view, .address = va, .mocs = mocs);
   /* Unfiltered access as an image: one level each, and no swizzle. Where the format can't do that, nothing is there. */
   view.usage = ISL_SURF_USAGE_STORAGE_BIT;
   view.levels = 1;
   view.swizzle = ISL_SWIZZLE_IDENTITY;
   for (unsigned l = 0; l < v->levels; l++) {
      if (!isl_format_supports_typed_writes(g_isl.info, format) || !isl_format_supports_typed_reads(g_isl.info, format)) {
         paco_xe_null_state(states[1 + l]);
         continue;
      }
      view.base_level = v->first_level + l;
      if (v->type == PACO_TEX_3D)
         view.array_len = u_minify(t->depth, view.base_level);
      isl_surf_fill_state(&g_isl, states[1 + l], .surf = &surf, .view = &view, .address = va, .mocs = mocs);
   }
   return 1 + v->levels;
}

/* As ANV, Mesa's Vulkan driver (genX_init_state.c) */
void
paco_xe_sampler_state(const struct paco_sampler *s, uint32_t state[4])
{
   /* MTLSamplerAddressMode: clamp to edge, mirror clamp to edge, repeat, mirror repeat, clamp to zero, to border */
   static const uint8_t wrap[6] = {TCM_CLAMP, TCM_MIRROR_ONCE, TCM_WRAP, TCM_MIRROR, TCM_CLAMP_BORDER, TCM_CLAMP_BORDER};
   /* by MTLCompareFunction. The card gives 0 where "texel op reference" holds, and Metal 1 where "reference op texel" does */
   static const uint8_t compare[8] = {PREFILTEROP_ALWAYS, PREFILTEROP_LEQUAL, PREFILTEROP_NOTEQUAL, PREFILTEROP_LESS,
                                      PREFILTEROP_GEQUAL, PREFILTEROP_EQUAL,  PREFILTEROP_GREATER,  PREFILTEROP_NEVER};
   const bool border = s->address[0] == 5 || s->address[1] == 5 || s->address[2] == 5, aniso = s->max_aniso > 1;
   const unsigned min = !s->min_linear ? MAPFILTER_NEAREST : aniso ? MAPFILTER_ANISOTROPIC : MAPFILTER_LINEAR;
   const unsigned mag = !s->mag_linear ? MAPFILTER_NEAREST : aniso ? MAPFILTER_ANISOTROPIC : MAPFILTER_LINEAR;
   const struct GENX(SAMPLER_STATE) st = {
      .TextureBorderColorMode = DX10OGL,
      .LODPreClampMode = CLAMP_MODE_OGL,
      .MipModeFilter = s->mip == 2 ? MIPFILTER_LINEAR : s->mip == 1 ? MIPFILTER_NEAREST : MIPFILTER_NONE,
      .MagModeFilter = mag,
      .MinModeFilter = min,
      .AnisotropicAlgorithm = aniso ? EWAApproximation : LEGACY,
      .MinLOD = CLAMP(s->lod_min, 0.0f, 14.0f),
      .MaxLOD = CLAMP(s->lod_max, 0.0f, 14.0f),
      .ShadowFunction = compare[s->compare & 7],
      .CubeSurfaceControlMode = OVERRIDE, /* seamless */
      .LODClampMagnificationMode = MIPNONE,
      .BorderColorPointer = PACO_XE2_BORDERS + 64 * (border && s->border < 3 ? s->border : 0),
      .MaximumAnisotropy = aniso ? (MIN2(s->max_aniso, 16) - 2) / 2 : 0,
      .RAddressMinFilterRoundingEnable = s->min_linear,
      .RAddressMagFilterRoundingEnable = s->mag_linear,
      .VAddressMinFilterRoundingEnable = s->min_linear,
      .VAddressMagFilterRoundingEnable = s->mag_linear,
      .UAddressMinFilterRoundingEnable = s->min_linear,
      .UAddressMagFilterRoundingEnable = s->mag_linear,
      .NonnormalizedCoordinateEnable = s->unnormalized,
      .TCXAddressControlMode = wrap[s->address[0] < 6 ? s->address[0] : 0],
      .TCYAddressControlMode = wrap[s->address[1] < 6 ? s->address[1] : 0],
      .TCZAddressControlMode = wrap[s->address[2] < 6 ? s->address[2] : 0],
   };
   GENX(SAMPLER_STATE_pack)(NULL, state, &st);
}

#else /* built without brw (aco/build.sh) */

bool
paco_xe_format(enum pipe_format format)
{
   (void)format;
   return false;
}
bool
paco_xe_layout(struct paco_texture_layout *t, uint32_t pitch)
{
   (void)t, (void)pitch;
   return false;
}
void
paco_xe_null_state(uint32_t state[PACO_XE2_SURFACE_DWORDS])
{
   memset(state, 0, PACO_XE2_SURFACE_DWORDS * sizeof(*state));
}
unsigned
paco_xe_texture_states(const struct paco_texture_layout *t, const struct paco_texture_view *v, uint64_t va,
                       uint32_t states[PACO_XE_MAX_STATES][PACO_XE2_SURFACE_DWORDS])
{
   (void)t, (void)v, (void)va, (void)states;
   return 0;
}
void
paco_xe_sampler_state(const struct paco_sampler *s, uint32_t state[4])
{
   (void)s;
   memset(state, 0, 4 * sizeof(*state));
}

#endif
