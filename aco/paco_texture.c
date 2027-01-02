/* SPDX-License-Identifier: MIT */
/*
 * paco_texture: textures for WindfallMetal. Lays a texture out in VRAM and
 * builds the GFX8, GFX10.1, GFX10.3, GFX11 or GFX12 descriptors that kernels compiled by paco_compile read.
 *
 * Every texture is linear (GFX8: GB_TILE_MODE8, ARRAY_LINEAR_ALIGNED; GFX10: ADDR_SW_LINEAR): rows of texels
 * the plug-in's buffer copies can fill and read, as radeonsi does on macOS,
 * where 2D tiling still goes wrong. Mesa's addrlib computes the layout, since
 * the GPU derives the address of every level past 0 itself.
 * Nvidia and Intel cards are different: paco_nv_texture.c, paco_xe_texture.c.
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "paco_compile.h"
#include "paco_nak.h"
#include "paco_texture.h"

#include "ac_descriptors.h"
#include "ac_gpu_info.h"
#include "ac_surface.h"
#include "amdgfxregs.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/macros.h"
#include "util/u_math.h"

static struct radeon_info g_tex_info;
static struct ac_addrlib *g_addrlib;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* addrlib */

static void
texture_init(void)
{
   if (paco_gpu_info(&g_tex_info))
      g_addrlib = ac_addrlib_create(&g_tex_info, NULL);
}

static bool
is_gfx10(void)
{
   pthread_once(&g_once, texture_init);
   return g_tex_info.gfx_level >= GFX10;
}

/* MTLPixelFormat values from Apple's Metal documentation */
static const struct {
   uint16_t mtl, pipe;
} k_formats[] = {
   {1, PIPE_FORMAT_A8_UNORM},
   {10, PIPE_FORMAT_R8_UNORM},
   {11, PIPE_FORMAT_R8_SRGB},
   {12, PIPE_FORMAT_R8_SNORM},
   {13, PIPE_FORMAT_R8_UINT},
   {14, PIPE_FORMAT_R8_SINT},
   {20, PIPE_FORMAT_R16_UNORM},
   {22, PIPE_FORMAT_R16_SNORM},
   {23, PIPE_FORMAT_R16_UINT},
   {24, PIPE_FORMAT_R16_SINT},
   {25, PIPE_FORMAT_R16_FLOAT},
   {30, PIPE_FORMAT_R8G8_UNORM},
   {31, PIPE_FORMAT_R8G8_SRGB},
   {32, PIPE_FORMAT_R8G8_SNORM},
   {33, PIPE_FORMAT_R8G8_UINT},
   {34, PIPE_FORMAT_R8G8_SINT},
   {53, PIPE_FORMAT_R32_UINT},
   {54, PIPE_FORMAT_R32_SINT},
   {55, PIPE_FORMAT_R32_FLOAT},
   {60, PIPE_FORMAT_R16G16_UNORM},
   {62, PIPE_FORMAT_R16G16_SNORM},
   {63, PIPE_FORMAT_R16G16_UINT},
   {64, PIPE_FORMAT_R16G16_SINT},
   {65, PIPE_FORMAT_R16G16_FLOAT},
   {70, PIPE_FORMAT_R8G8B8A8_UNORM},
   {71, PIPE_FORMAT_R8G8B8A8_SRGB},
   {72, PIPE_FORMAT_R8G8B8A8_SNORM},
   {73, PIPE_FORMAT_R8G8B8A8_UINT},
   {74, PIPE_FORMAT_R8G8B8A8_SINT},
   {80, PIPE_FORMAT_B8G8R8A8_UNORM},
   {81, PIPE_FORMAT_B8G8R8A8_SRGB},
   {90, PIPE_FORMAT_R10G10B10A2_UNORM},
   {91, PIPE_FORMAT_R10G10B10A2_UINT},
   {92, PIPE_FORMAT_R11G11B10_FLOAT},
   {93, PIPE_FORMAT_R9G9B9E5_FLOAT},
   {94, PIPE_FORMAT_B10G10R10A2_UNORM},
   {103, PIPE_FORMAT_R32G32_UINT},
   {104, PIPE_FORMAT_R32G32_SINT},
   {105, PIPE_FORMAT_R32G32_FLOAT},
   {110, PIPE_FORMAT_R16G16B16A16_UNORM},
   {112, PIPE_FORMAT_R16G16B16A16_SNORM},
   {113, PIPE_FORMAT_R16G16B16A16_UINT},
   {114, PIPE_FORMAT_R16G16B16A16_SINT},
   {115, PIPE_FORMAT_R16G16B16A16_FLOAT},
   {123, PIPE_FORMAT_R32G32B32A32_UINT},
   {124, PIPE_FORMAT_R32G32B32A32_SINT},
   {125, PIPE_FORMAT_R32G32B32A32_FLOAT},
   {250, PIPE_FORMAT_Z16_UNORM},
   {252, PIPE_FORMAT_Z32_FLOAT},
};

enum pipe_format
paco_pipe_format(uint32_t mtl)
{
   for (unsigned i = 0; i < ARRAY_SIZE(k_formats); i++)
      if (k_formats[i].mtl == mtl)
         return (enum pipe_format)k_formats[i].pipe;
   return PIPE_FORMAT_NONE;
}

uint32_t
paco_format_bytes(uint32_t mtl_format)
{
   const enum pipe_format f = paco_pipe_format(mtl_format);
   return f == PIPE_FORMAT_NONE || (paco_is_nvidia() && !paco_nv_format(f)) || (paco_is_intel() && !paco_xe_format(f)) ? 0 : util_format_get_blocksize(f);
}

/* addrlib's rule for linear-aligned surfaces: 64 texels, and 256 bytes. RDNA1 always takes the width rounded up to 256
 * bytes (paco_texture_layout), so there an app that rounds up to more would never get it right. Nvidia cards need only
 * 32 bytes. */
uint32_t
paco_linear_pitch_align(uint32_t mtl_format)
{
   const uint32_t bpp = paco_format_bytes(mtl_format);
   if (is_gfx10() && g_tex_info.gfx_level == GFX10)
      return 256;
   return bpp ? MAX2(64 * bpp, 256) : 256;
}

static bool
compute_surface(const struct paco_texture_layout *t, struct radeon_surf *surf)
{
   pthread_once(&g_once, texture_init);
   if (!g_addrlib)
      return false;
   const bool cube = t->type == PACO_TEX_CUBE || t->type == PACO_TEX_CUBE_ARRAY;
   const struct ac_surf_config cfg = {
      .info = {.width = t->width, .height = t->height, .depth = t->depth, .samples = 1, .storage_samples = 1,
               .levels = t->levels, .num_channels = 4, .array_size = t->layers},
      .is_1d = t->type == PACO_TEX_1D || t->type == PACO_TEX_1D_ARRAY,
      .is_3d = t->type == PACO_TEX_3D,
      .is_cube = cube,
      /* GFX12: as a 2D array, or Mesa pads the rows of a 2D texture to 256 bytes instead of the GPU's 128 */
      .is_array = t->type == PACO_TEX_1D_ARRAY || t->type == PACO_TEX_2D_ARRAY || t->type == PACO_TEX_CUBE_ARRAY ||
                  (t->type == PACO_TEX_2D && g_tex_info.gfx_level >= GFX12),
      .blk_w = 1,
      .blk_h = 1,
      .bpe = t->bpp,
      .surf_flags = RADEON_SURF_DISABLE_DCC | RADEON_SURF_NO_FMASK | RADEON_SURF_NO_HTILE,
      /* 0 means linear, and that path skips the power-of-two padding mipmaps need */
      .modifier = DRM_FORMAT_MOD_INVALID,
   };
   pthread_mutex_lock(&g_lock);
   const int r = ac_compute_surface(g_addrlib, &g_tex_info, &cfg, RADEON_SURF_MODE_LINEAR_ALIGNED, surf);
   pthread_mutex_unlock(&g_lock);
   return !r && surf->is_linear;
}

bool
paco_texture_layout(struct paco_texture_layout *t, uint32_t bytes_per_row, char *err, size_t errlen)
{
   const bool cube = t->type == PACO_TEX_CUBE || t->type == PACO_TEX_CUBE_ARRAY;
   const uint32_t largest = MAX3(t->width, t->height, t->depth), limit = t->type == PACO_TEX_3D ? 2048 : 16384;
   t->bpp = paco_format_bytes(t->format);
   t->size = 0;
   memset(t->level, 0, sizeof(t->level));
   if (paco_gfx() == PACO_GFX9) {
      snprintf(err, errlen, "textures are not supported on GFX9 yet");
      return false;
   }
   if (!t->bpp) {
      snprintf(err, errlen, "pixel format %u is not supported", t->format);
      return false;
   }
   if (t->type > PACO_TEX_3D || t->type == 4) {
      snprintf(err, errlen, "texture type %u is not supported", t->type);
      return false;
   }
   if (!t->width || !t->height || !t->depth || !t->layers || largest > limit || t->layers > 2048 ||
       (t->type != PACO_TEX_3D && t->depth != 1) || (cube && (t->width != t->height || t->layers % 6)) ||
       ((t->type == PACO_TEX_1D || t->type == PACO_TEX_1D_ARRAY) && t->height != 1) ||
       ((t->type == PACO_TEX_1D || t->type == PACO_TEX_2D || t->type == PACO_TEX_3D) && t->layers != 1) ||
       (t->type == PACO_TEX_CUBE && t->layers != 6)) {
      snprintf(err, errlen, "a texture of type %u can't be %ux%ux%u with %u layers", t->type, t->width, t->height,
               t->depth, t->layers);
      return false;
   }
   if (!t->levels || t->levels > util_logbase2(largest) + 1) {
      snprintf(err, errlen, "a %ux%ux%u texture can't have %u mipmap levels", t->width, t->height, t->depth, t->levels);
      return false;
   }
   if (bytes_per_row) {
      const uint32_t align = paco_linear_pitch_align(t->format);
      if (t->levels != 1 || t->layers != 1 || t->depth != 1 || (paco_is_nvidia() && t->type != PACO_TEX_2D)) {
         snprintf(err, errlen, "a texture on a buffer must have one level and one slice");
         return false;
      }
      if (bytes_per_row % align || bytes_per_row / t->bpp < t->width || bytes_per_row / t->bpp > 16384) {
         snprintf(err, errlen, "%u bytes per row don't suit %u texels of %u bytes: a multiple of %u is needed",
                  bytes_per_row, t->width, t->bpp, align);
         return false;
      }
      struct radeon_surf surf = {0};
      if (paco_is_intel() ? !paco_xe_layout(t, bytes_per_row) : !compute_surface(t, &surf)) {
         snprintf(err, errlen, "no layout for a %ux%u texture on a buffer", t->width, t->height);
         return false;
      }
      /* GFX10.1 has no field for the pitch: it takes the width's, rounded up (ac_build_texture_descriptor) */
      const uint32_t own = surf.u.gfx9.surf_pitch * t->bpp;
      if (g_tex_info.gfx_level == GFX10 && t->height > 1 && bytes_per_row != own) {
         snprintf(err, errlen, "%u bytes per row: this GPU can only read %u texels of %u bytes in rows of %u bytes",
                  bytes_per_row, t->width, t->bpp, own);
         return false;
      }
      t->level[0].pitch = bytes_per_row;
      t->level[0].slice_bytes = (uint64_t)bytes_per_row * t->height;
      /* the last row ends at its last texel: that is all of the buffer the app must have */
      t->size = (uint64_t)bytes_per_row * (t->height - 1) + (uint64_t)t->width * t->bpp;
      return true;
   }
   if (paco_is_nvidia() || paco_is_intel()) {
      if (paco_is_intel() ? !paco_xe_layout(t, 0) : !paco_nv_layout(t, paco_pipe_format(t->format)))
         snprintf(err, errlen, "no layout for a %ux%ux%u texture", t->width, t->height, t->depth);
      return t->size != 0;
   }
   struct radeon_surf surf;
   if (!compute_surface(t, &surf)) {
      snprintf(err, errlen, "no layout for a %ux%ux%u texture", t->width, t->height, t->depth);
      return false;
   }
   for (unsigned l = 0; l < t->levels; l++) {
      if (is_gfx10()) { /* a slice holds all its levels, the smallest first */
         t->level[l].offset = surf.u.gfx9.offset[l];
         t->level[l].slice_bytes = surf.u.gfx9.surf_slice_size;
         t->level[l].pitch = surf.u.gfx9.pitch[l] * t->bpp;
         continue;
      }
      const struct legacy_surf_level *s = &surf.u.legacy.level[l];
      t->level[l].offset = (uint64_t)s->offset_256B * 256;
      t->level[l].slice_bytes = (uint64_t)s->slice_size_dw * 4;
      t->level[l].pitch = s->nblk_x * t->bpp;
   }
   t->size = surf.surf_size;
   return true;
}

static const uint8_t k_hw_type[] = {
   [PACO_TEX_1D] = V_008F1C_SQ_RSRC_IMG_1D,         [PACO_TEX_1D_ARRAY] = V_008F1C_SQ_RSRC_IMG_1D_ARRAY,
   [PACO_TEX_2D] = V_008F1C_SQ_RSRC_IMG_2D,         [PACO_TEX_2D_ARRAY] = V_008F1C_SQ_RSRC_IMG_2D_ARRAY,
   [PACO_TEX_CUBE] = V_008F1C_SQ_RSRC_IMG_CUBE,     [PACO_TEX_CUBE_ARRAY] = V_008F1C_SQ_RSRC_IMG_CUBE,
   [PACO_TEX_3D] = V_008F1C_SQ_RSRC_IMG_3D,
};

/* Whether a texture has what the view asks for, in texels of the same size */
bool
paco_view_fits(const struct paco_texture_layout *t, const struct paco_texture_view *v)
{
   const enum pipe_format format = paco_pipe_format(v->format);
   const bool cube = v->type == PACO_TEX_CUBE || v->type == PACO_TEX_CUBE_ARRAY;
   const bool plain = v->type == PACO_TEX_1D || v->type == PACO_TEX_2D;
   return format != PIPE_FORMAT_NONE && util_format_get_blocksize(format) == t->bpp && v->type <= PACO_TEX_3D &&
          v->type != 4 && (v->type == PACO_TEX_3D) == (t->type == PACO_TEX_3D) && v->levels && v->layers &&
          v->first_level + v->levels <= t->levels && v->first_layer + v->layers <= t->layers && !(cube && v->layers % 6) &&
          !(plain && v->layers != 1);
}

bool
paco_texture_descriptor(const struct paco_texture_layout *t, const struct paco_texture_view *v, uint64_t va,
                        uint32_t desc[8])
{
   const enum pipe_format format = paco_pipe_format(v->format);
   const bool cube = v->type == PACO_TEX_CUBE || v->type == PACO_TEX_CUBE_ARRAY;
   const bool plain = v->type == PACO_TEX_1D || v->type == PACO_TEX_2D;
   if (!paco_view_fits(t, v) || va % PACO_TEX_BASE_ALIGN || paco_is_nvidia() || paco_is_intel() || paco_gfx() == PACO_GFX9)
      return false;
   struct radeon_surf surf;
   if (!compute_surface(t, &surf))
      return false;
   const bool gfx10 = is_gfx10();
   const uint32_t pitch = t->level[0].pitch / t->bpp; /* the app's, on a buffer */
   if (gfx10) {
      surf.u.gfx9.uses_custom_pitch = plain && t->levels == 1 && pitch != surf.u.gfx9.surf_pitch;
      surf.u.gfx9.surf_pitch = pitch;
   } else {
      surf.u.legacy.level[0].nblk_x = pitch;
   }

   /* the format's own channel order, then the view's */
   const struct util_format_description *fd = util_format_description(format);
   const bool depth = util_format_has_depth(fd);
   static const uint8_t k_swizzle[6] = {PIPE_SWIZZLE_0, PIPE_SWIZZLE_1, PIPE_SWIZZLE_X,
                                        PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
   static const uint8_t k_depth[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_1};
   uint8_t view[4], swz[4];
   for (unsigned i = 0; i < 4; i++)
      view[i] = v->swizzle[i] < 6 ? k_swizzle[v->swizzle[i]] : PIPE_SWIZZLE_X + i;
   util_format_compose_swizzles(depth ? k_depth : fd->swizzle, view, swz);

   /* On GFX8 the view's first level becomes level 0 of the descriptor, as radv and radeonsi do for storage images there.
    * GFX10 finds the levels from the size of level 0. */
   const unsigned base = gfx10 ? 0 : v->first_level, first = gfx10 ? v->first_level : 0;
   /* GFX10 has no layers in a 1D or 2D view: it starts at its slice */
   const unsigned layer = gfx10 && plain ? 0 : v->first_layer;
   if (gfx10 && plain)
      va += v->first_layer * t->level[0].slice_bytes;
   struct ac_texture_state st = {
      .surf = &surf,
      .format = format,
      .img_format = format,
      .width = u_minify(t->width, base),
      .height = u_minify(t->height, base),
      .depth = v->type == PACO_TEX_3D ? u_minify(t->depth, base) : cube ? t->layers / 6 : t->layers,
      .type = k_hw_type[v->type],
      .swizzle = {swz[0], swz[1], swz[2], swz[3]},
      .num_samples = 1,
      .num_storage_samples = 1,
      .first_level = first,
      .last_level = first + v->levels - 1,
      .num_levels = t->levels,
      .first_layer = layer,
      .last_layer = layer + v->layers - 1,
   };
   if (gfx10) /* the last slice, not their number */
      st.depth = v->type == PACO_TEX_3D ? t->depth - 1 : st.last_layer;
   ac_build_texture_descriptor(&g_tex_info, &st, desc);
   struct ac_mutable_tex_state mut = {
      .surf = &surf,
      .va = va,
   };
   if (!gfx10) {
      mut.gfx6.base_level_info = &surf.u.legacy.level[base];
      mut.gfx6.base_level = base;
      mut.gfx6.block_width = 1;
   }
   ac_set_mutable_tex_desc_fields(&g_tex_info, &mut, desc);
   return true;
}

void
paco_null_texture_descriptor(uint32_t desc[8])
{
   memset(desc, 0, 8 * sizeof(*desc)); /* as radeonsi's null_texture_descriptor */
   desc[3] = S_008F1C_DST_SEL_W(V_008F1C_SQ_SEL_1) | S_008F1C_TYPE(V_008F1C_SQ_RSRC_IMG_1D);
}

void
paco_sampler_descriptor(const struct paco_sampler *s, uint32_t desc[4])
{
   if (paco_gfx() == PACO_GFX9) { /* not supported yet; GFX8's would have a bit that means something else */
      memset(desc, 0, 4 * sizeof *desc);
      return;
   }
   /* MTLSamplerAddressMode: clamp to edge, mirror clamp to edge, repeat, mirror repeat, clamp to zero, to border */
   static const uint8_t wrap[6] = {V_008F30_SQ_TEX_CLAMP_LAST_TEXEL, V_008F30_SQ_TEX_MIRROR_ONCE_LAST_TEXEL,
                                   V_008F30_SQ_TEX_WRAP,             V_008F30_SQ_TEX_MIRROR,
                                   V_008F30_SQ_TEX_CLAMP_BORDER,     V_008F30_SQ_TEX_CLAMP_BORDER};
   const bool border = s->address[0] == 5 || s->address[1] == 5 || s->address[2] == 5;
   const unsigned aniso = s->max_aniso < 2 ? 0 : MIN2(util_logbase2(s->max_aniso), 4);
   const unsigned bilinear = aniso ? V_008F38_SQ_TEX_XY_FILTER_ANISO_BILINEAR : V_008F38_SQ_TEX_XY_FILTER_BILINEAR;
   const unsigned point = aniso ? V_008F38_SQ_TEX_XY_FILTER_ANISO_POINT : V_008F38_SQ_TEX_XY_FILTER_POINT;
   const struct ac_sampler_state st = {
      .address_mode_u = wrap[s->address[0] < 6 ? s->address[0] : 0],
      .address_mode_v = wrap[s->address[1] < 6 ? s->address[1] : 0],
      .address_mode_w = wrap[s->address[2] < 6 ? s->address[2] : 0],
      .max_aniso_ratio = aniso,
      .depth_compare_func = s->compare & 7, /* the GPU numbers them as MTLCompareFunction does */
      .unnormalized_coords = s->unnormalized,
      .cube_wrap = 1,
      .trunc_coord = !s->min_linear && !s->mag_linear && !s->compare, /* as radeonsi */
      .mag_filter = s->mag_linear ? bilinear : point,
      .min_filter = s->min_linear ? bilinear : point,
      .mip_filter = s->mip == 2 ? V_008F38_SQ_TEX_Z_FILTER_LINEAR
                    : s->mip == 1 ? V_008F38_SQ_TEX_Z_FILTER_POINT
                                  : V_008F38_SQ_TEX_Z_FILTER_NONE,
      .border_color_type = border && s->border < 3 ? s->border : V_008F3C_SQ_TEX_BORDER_COLOR_TRANS_BLACK,
      .min_lod = s->lod_min > 0 ? s->lod_min : 0,
      .max_lod = s->lod_max > 0 ? s->lod_max : 0,
   };
   ac_build_sampler_descriptor(is_gfx10() ? g_tex_info.gfx_level : GFX8, &st, desc);
}

void
paco_inline_sampler(uint64_t bits, struct paco_sampler *s)
{
   static const uint8_t address[8] = {4, 0, 2, 3, 5, 1, 0, 0};
   static const uint8_t compare[16] = {0, 1, 3, 4, 6, 2, 5, 7};
   *s = (struct paco_sampler){
      .mag_linear = (bits >> 9 & 3) != 0,
      .min_linear = (bits >> 11 & 3) != 0,
      .mip = bits >> 13 & 3,
      .address = {address[bits & 7], address[bits >> 3 & 7], address[bits >> 6 & 7]},
      .border = bits >> 56 & 3,
      .compare = compare[bits >> 16 & 15],
      .max_aniso = (bits >> 20 & 15) + 1,
      .unnormalized = bits >> 15 & 1,
      .lod_min = _mesa_half_to_float((uint16_t)(bits >> 24)),
      .lod_max = _mesa_half_to_float((uint16_t)(bits >> 40)),
   };
   /* Apple's compiler writes clamp_to_border as clamp_to_zero, with a color */
   for (unsigned i = 0; i < 3; i++)
      if (s->border && s->address[i] == 4)
         s->address[i] = 5;
}

bool
paco_inline_sampler_is_bicubic(uint64_t bits)
{
   return (bits >> 9 & 3) == 2 || (bits >> 11 & 3) == 2;
}

static bool
in_class(enum pipe_format f, enum paco_format_class c)
{
   return c == PACO_FORMAT_FLOAT32 ? util_format_is_float(f) &&
                                        util_format_get_component_bits(f, UTIL_FORMAT_COLORSPACE_RGB, 0) == 32
          : c == PACO_FORMAT_UNORM ? util_format_is_unorm(f) || util_format_is_srgb(f)
                                   : util_format_is_snorm(f);
}

void
paco_nv_texture_entry(const struct paco_texture_view *v, uint32_t first, uint32_t entry[8])
{
   memset(entry, 0, 8 * sizeof(*entry));
   if (!v)
      return;
   entry[0] = first;
   entry[1] = v->levels;
   for (unsigned c = PACO_FORMAT_FLOAT32; c <= PACO_FORMAT_SNORM; c++)
      if (in_class(paco_pipe_format(v->format), (enum paco_format_class)c))
         entry[2] = 1 + c;
}

uint32_t
paco_format_field_mask(void)
{
   if (paco_is_nvidia() || paco_is_intel())
      return ~0u;
   pthread_once(&g_once, texture_init);
   const enum amd_gfx_level gfx = g_tex_info.gfx_level;
   return gfx >= GFX12   ? S_00A004_FORMAT_GFX12(~0u)
          : gfx >= GFX11 ? 0xffu << 20 /* the bit above is MAX_MIP's */
          : gfx >= GFX10 ? S_00A004_FORMAT_GFX10(~0u)
                         : S_008F14_DATA_FORMAT(~0u) | S_008F14_NUM_FORMAT(~0u);
}

unsigned
paco_format_fields(enum paco_format_class c, uint32_t fields[32])
{
   const uint32_t mask = paco_format_field_mask();
   unsigned n = 0;
   if (paco_is_nvidia() || paco_is_intel()) {
      fields[0] = 1 + c;
      return 1;
   }
   for (unsigned i = 0; i < ARRAY_SIZE(k_formats) && n < 32; i++) {
      const enum pipe_format f = (enum pipe_format)k_formats[i].pipe;
      if (!in_class(f, c))
         continue;
      const uint32_t mtl = k_formats[i].mtl;
      struct paco_texture_layout t = {.format = mtl, .type = PACO_TEX_2D, .width = 1, .height = 1, .depth = 1, .layers = 1, .levels = 1};
      const struct paco_texture_view v = {.format = mtl, .type = PACO_TEX_2D, .levels = 1, .layers = 1, .swizzle = {2, 3, 4, 5}};
      uint32_t desc[8];
      char err[128];
      if (!paco_texture_layout(&t, 0, err, sizeof(err)) || !paco_texture_descriptor(&t, &v, 0, desc))
         continue;
      unsigned j = 0;
      while (j < n && fields[j] != (desc[1] & mask))
         j++;
      if (j == n)
         fields[n++] = desc[1] & mask;
   }
   return n;
}
