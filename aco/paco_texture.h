/* SPDX-License-Identifier: MIT */
/*
 * Textures for WindfallMetal: linear layouts in VRAM and the descriptors that
 * the image instructions of a compiled kernel read (paco_texture.c).
 * Metal's enum values are taken as numbers (MTLPixelFormat, MTLTextureType, ...).
 */
#ifndef WINDFALL_PACO_TEXTURE_H
#define WINDFALL_PACO_TEXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
   PACO_TEX_1D = 0,
   PACO_TEX_1D_ARRAY = 1,
   PACO_TEX_2D = 2,
   PACO_TEX_2D_ARRAY = 3,
   PACO_TEX_CUBE = 5,
   PACO_TEX_CUBE_ARRAY = 6,
   PACO_TEX_3D = 7,
   PACO_TEX_MAX_LEVELS = 15,
   PACO_TEX_BASE_ALIGN = 256, /* of a texture's address */
};

/* A texture's memory. Every level is rows of texels; slices (array layers, cube faces, or the
 * planes of a 3D texture) follow each other within their level. */
struct paco_texture_layout {
   uint32_t format, type;            /* MTLPixelFormat, PACO_TEX_* */
   uint32_t width, height, depth;    /* of level 0; depth 1 unless 3D */
   uint32_t layers, levels;          /* layers: array layers x 6 for cubes */
   uint32_t bpp;                     /* bytes per texel */
   uint64_t size;
   struct {
      uint64_t offset, slice_bytes;
      uint32_t pitch;                /* bytes from one row to the next */
   } level[PACO_TEX_MAX_LEVELS];
};

/* Bytes per texel of an MTLPixelFormat, 0 if textures don't support it. */
uint32_t paco_format_bytes(uint32_t mtl_format);
/* What a row pitch chosen by the app (a texture on a buffer) must be a multiple of. */
uint32_t paco_linear_pitch_align(uint32_t mtl_format);

/* Fills in bpp, size and level[] from the fields before them. bytes_per_row: 0, or the pitch of a
 * single-level 1D or 2D texture on a buffer. False with a reason in err when it can't be made. */
bool paco_texture_layout(struct paco_texture_layout *t, uint32_t bytes_per_row, char *err, size_t errlen);

/* A view of a texture: the whole of it, or newTextureViewWithPixelFormat:... */
struct paco_texture_view {
   uint32_t format, type;
   uint32_t first_level, levels, first_layer, layers;
   uint8_t swizzle[4];               /* MTLTextureSwizzle: 0 zero, 1 one, 2-5 red to alpha */
};
/* The descriptor of a view of the texture at GPU address va. */
bool paco_texture_descriptor(const struct paco_texture_layout *t, const struct paco_texture_view *v, uint64_t va,
                             uint32_t desc[8]);
/* Reads as zeros (alpha one), has size 0, ignores writes: for a slot with nothing bound. */
void paco_null_texture_descriptor(uint32_t desc[8]);

/* MTLSamplerDescriptor, by its numbers */
struct paco_sampler {
   uint8_t min_linear, mag_linear, mip; /* mip: MTLSamplerMipFilter */
   uint8_t address[3];                  /* MTLSamplerAddressMode of s, t, r */
   uint8_t border;                      /* MTLSamplerBorderColor */
   uint8_t compare;                     /* MTLCompareFunction */
   uint8_t max_aniso;
   uint8_t unnormalized;
   float lod_min, lod_max;
};
void paco_sampler_descriptor(const struct paco_sampler *s, uint32_t desc[4]);
/* A constexpr sampler, from AIR's packed bits; filter::bicubic is linear here (paco_compile.c does it in the shader) */
void paco_inline_sampler(uint64_t bits, struct paco_sampler *s);
bool paco_inline_sampler_is_bicubic(uint64_t bits);

/* The formats Metal's bicubic filter treats apart, as the format field of a texture descriptor's second dword. */
enum paco_format_class {
   PACO_FORMAT_FLOAT32, /* filtered linearly */
   PACO_FORMAT_UNORM,   /* clamped to [0, 1] */
   PACO_FORMAT_SNORM,   /* clamped to [-1, 1] */
};
uint32_t paco_format_field_mask(void);
/* Fills fields with a class's formats, returns their number (at most 32). */
unsigned paco_format_fields(enum paco_format_class c, uint32_t fields[32]);

#ifdef __cplusplus
}
#endif

#endif
