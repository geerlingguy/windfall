/* SPDX-License-Identifier: MIT */
/*
 * Textures for WindfallMetal: layouts in VRAM (linear, or tiled on an Nvidia card) and the descriptors that
 * the image instructions of a compiled kernel read (paco_texture.c, paco_nv_texture.c).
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
 * planes of a 3D texture) follow each other within their level.
 * A tiled level is made of blocks instead, which follow each other in rows, and those in planes. A block is
 * 2^y_log2 pieces of 512 bytes high and 2^z_log2 deep; a piece holds 8 rows of 64 bytes, in runs of 16,
 * in the order that the level names: Blackwell cards have their own for texels of 1 byte (runs of 8 there) and of 2. */
enum { PACO_ORDER_ANY = 0, PACO_ORDER_2 = 1, PACO_ORDER_1 = 2 };
struct paco_texture_layout {
   uint32_t format, type;            /* MTLPixelFormat, PACO_TEX_* */
   uint32_t width, height, depth;    /* of level 0; depth 1 unless 3D */
   uint32_t layers, levels;          /* layers: array layers x 6 for cubes */
   uint32_t bpp;                     /* bytes per texel */
   uint64_t size;
   struct {
      uint64_t offset, slice_bytes;
      uint32_t pitch;                /* bytes from one row to the next; tiled: a row's, with its padding */
      bool tiled;                    /* slice_bytes is then for array layers and cube faces only */
      uint8_t y_log2, z_log2;
      uint8_t order;                 /* PACO_ORDER_* */
   } level[PACO_TEX_MAX_LEVELS];
};

/* Where slice's rows are, for paco_plane_offset: a plane of a tiled level is found through its blocks. */
struct paco_plane {
   uint64_t offset;                  /* from the texture's start */
   uint32_t row_bytes;               /* from one row to the next; tiled: from one row of blocks to the next */
   uint8_t tiled, y_log2, block_log2, order; /* 2^block_log2 bytes per block */
};
static inline struct paco_plane paco_plane(const struct paco_texture_layout *t, uint32_t level, uint32_t slice) {
   const uint32_t height = t->height >> level ? t->height >> level : 1, y = t->level[level].y_log2, z = t->level[level].z_log2;
   struct paco_plane p = {t->level[level].offset, t->level[level].pitch, t->level[level].tiled, (uint8_t)y, (uint8_t)(9 + y + z), t->level[level].order};
   if (!p.tiled || t->type != PACO_TEX_3D)
      p.offset += slice * t->level[level].slice_bytes;
   if (p.tiled) {
      p.row_bytes = (p.row_bytes / 64) << p.block_log2;
      if (t->type == PACO_TEX_3D)
         p.offset += (uint64_t)(slice >> z) * ((height + (8u << y) - 1) >> (3 + y)) * p.row_bytes +
                     ((uint64_t)(slice & ((1u << z) - 1)) << (9 + y));
   }
   return p;
}
/* Byte x of row y in a plane, from the texture's start. Bytes up to the next multiple of paco_plane_run follow it. */
static inline uint32_t paco_plane_run(const struct paco_plane *p) { return p->order == PACO_ORDER_1 ? 8 : 16; }
static inline uint64_t paco_plane_offset(const struct paco_plane *p, uint32_t x, uint32_t y) {
   if (!p->tiled) return p->offset + (uint64_t)y * p->row_bytes + x;
   const uint32_t in = p->order == PACO_ORDER_1   ? (x & 56) << 3 | (y & 7) << 3 | (x & 7)
                       : p->order == PACO_ORDER_2 ? (x & 48) << 3 | (y & 7) << 4 | (x & 15)
                                                  : (x & 32) << 3 | (x & 16) << 2 | (y & 4) << 5 | (y & 3) << 4 | (x & 15);
   return p->offset + (uint64_t)(y >> (3 + p->y_log2)) * p->row_bytes + ((uint64_t)(x >> 6) << p->block_log2) +
          ((y >> 3 & ((1u << p->y_log2) - 1)) << 9) + in;
}
/* A tiled plane for struct paco_plane_side; 0 stands for memory that isn't tiled */
static inline uint32_t paco_plane_tiling(const struct paco_plane *p) {
   return (uint32_t)p->order << 17 | 1u << 16 | (uint32_t)p->block_log2 << 8 | p->y_log2;
}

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
/* The descriptor of a view of the texture at GPU address va. Only for AMD. */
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

/* Nvidia: a shader names a texture and a sampler by their places in two tables of 32-byte entries, the card's "headers".
 * A view takes a row of places: one for reading with a sampler, then one per level for access as an image. */
#define PACO_NV_MAX_HEADERS (1 + PACO_TEX_MAX_LEVELS)
#define PACO_NV_MAX_TEXTURE_HEADERS (1u << 20)
#define PACO_NV_MAX_SAMPLER_HEADERS (1u << 12)
/* Fills in a view's headers and returns how many, or 0 if it can't be made. Place 0 of the texture table must be all zeros:
 * it reads as zeros and ignores writes. Place 0 of the sampler table must be the fetch sampler. */
unsigned paco_nv_texture_headers(const struct paco_texture_layout *t, const struct paco_texture_view *v, uint64_t va,
                                 uint32_t headers[PACO_NV_MAX_HEADERS][8]);
void paco_nv_sampler_header(const struct paco_sampler *s, uint32_t header[8]);
void paco_nv_fetch_sampler_header(uint32_t header[8]);
/* What the binding table holds for a view whose first header is at place first (with v NULL: for nothing), and for a sampler. */
void paco_nv_texture_entry(const struct paco_texture_view *v, uint32_t first, uint32_t entry[8]);
static inline void paco_nv_sampler_entry(uint32_t place, uint32_t entry[4]) {
   entry[0] = place << 20;
   entry[1] = entry[2] = entry[3] = 0;
}

/* Intel: a shader names a texture and a sampler by where their states are in a heap (amdgpu/paco_xe2.h). As on Nvidia, a view
 * takes a row of them: one for reading with a sampler, then one per level for access as an image. Returns how many, 0 if it
 * can't be made. The binding table's entry is paco_nv_texture_entry's, with the first one's byte offset; a sampler's is its offset. */
#define PACO_XE_MAX_STATES (1 + PACO_TEX_MAX_LEVELS)
unsigned paco_xe_texture_states(const struct paco_texture_layout *t, const struct paco_texture_view *v, uint64_t va,
                                uint32_t states[PACO_XE_MAX_STATES][16]);
void paco_xe_null_state(uint32_t state[16]);
void paco_xe_sampler_state(const struct paco_sampler *s, uint32_t state[4]);

/* The formats Metal's bicubic filter treats apart, as the format field of a texture descriptor's second dword (Nvidia and Intel: as the third of its
 * entry in the binding table). */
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
