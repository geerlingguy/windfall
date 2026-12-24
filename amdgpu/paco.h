/*
 * PACO: a compiled compute kernel, as pectin-aco writes it and
 * `windfall-amdgpu run-kernel` loads it. Little-endian; the header is followed
 * by code_dw dwords of machine code for the GPU family in `gfx`.
 *
 * Kernel ABI (see aco/pectin_aco.c):
 *   s[0:1]  VRAM address of the binding table: PACO_TABLE_SLOTS entries of
 *           PACO_TABLE_ENTRY_BYTES { address lo, address hi, size, 0 },
 *           indexed by Metal [[buffer(n)]] slot; a kernel with textures or
 *           samplers finds their descriptors behind the buffers it uses
 *           (paco_texture_offset, paco_sampler_offset)
 *   s[2:4]  grid size in threadgroups (x, y, z)
 *   s[5:7]  grid size in threads (x, y, z): less than whole threadgroups when the last ones are partial
 *   s8..s10 threadgroup id (x, y, z), loaded by the hardware (TGID_*_EN); on GFX12 in ttmp9 and ttmp7 instead
 *   v0..v2  thread position in the threadgroup (TIDIG_COMP_CNT 2)
 */
#ifndef PECTIN_PACO_H
#define PECTIN_PACO_H

#include <stdint.h>

#define PACO_MAGIC 0x4f434150u /* "PACO" */
#define PACO_VERSION 4u
#define PACO_GFX8 8u    /* Polaris: gfx803 */
#define PACO_GFX10 10u  /* Navi 22: gfx1031, wave64 */
#define PACO_GFX10_1 101u /* Navi 14: gfx1012, wave64. RDNA1 lacks some of RDNA2's instructions and has hazards of its own */
#define PACO_GFX11 11u  /* Navi 32: gfx1101, wave64 */
#define PACO_GFX12 12u  /* Navi 48: gfx1201, wave64 */
#define PACO_USER_SGPRS 8u
#define PACO_TABLE_SLOTS 32u
#define PACO_TABLE_ENTRY_BYTES 16u
#define PACO_TEXTURE_SLOTS 32u
#define PACO_TEXTURE_BYTES 32u /* a GFX8 image resource descriptor (T#) */
#define PACO_SAMPLER_SLOTS 16u
#define PACO_SAMPLER_BYTES 16u /* a sampler descriptor (S#) */
#define PACO_TABLE_MAX_BYTES (PACO_TABLE_SLOTS * PACO_TABLE_ENTRY_BYTES + PACO_TEXTURE_SLOTS * PACO_TEXTURE_BYTES + \
                              PACO_SAMPLER_SLOTS * PACO_SAMPLER_BYTES)

struct paco_header {
   uint32_t magic;
   uint32_t version;
   uint32_t rsrc1;          /* COMPUTE_PGM_RSRC1 */
   uint32_t rsrc2;          /* COMPUTE_PGM_RSRC2 */
   uint32_t code_dw;
   uint32_t local[3];       /* threadgroup size the kernel was compiled for */
   uint32_t user_sgprs;
   uint32_t buffer_mask;    /* Metal buffer slots the kernel uses */
   uint32_t lds_bytes;
   uint32_t scratch_bytes_per_wave;
   uint32_t num_sgprs;
   uint32_t num_vgprs;
   uint32_t write_mask;     /* buffer slots the kernel may store to or atomically update */
   uint32_t texture_mask;   /* Metal texture slots the kernel uses */
   uint32_t texture_write_mask; /* ... of those, the ones it stores to */
   uint32_t sampler_mask;   /* Metal sampler slots the kernel uses (constexpr samplers are in the code) */
   uint32_t gfx;            /* PACO_GFX8, PACO_GFX10, PACO_GFX10_1, PACO_GFX11 or PACO_GFX12 */
};

/* As pectin-aco --gfx takes it. */
static inline const char *paco_gfx_name(uint32_t gfx) {
   return gfx == PACO_GFX12 ? "12" : gfx == PACO_GFX11 ? "11" : gfx == PACO_GFX10_1 ? "10.1" : gfx == PACO_GFX10 ? "10" : gfx == PACO_GFX8 ? "8" : "?";
}

/* The binding table holds only what the kernel uses, since the CPU writes it over PCIe for every
 * dispatch: buffer entries up to the highest slot used, then a descriptor for each texture slot
 * used, then for each sampler slot used. Byte offsets from the table's start: */
static inline uint32_t paco_buffer_slots(const struct paco_header *h) {
   if (h->buffer_mask) return 32u - (uint32_t)__builtin_clz(h->buffer_mask);
   return h->texture_mask ? 0u : PACO_TABLE_SLOTS; /* 0: not declared, so all of them */
}
static inline uint32_t paco_texture_offset(const struct paco_header *h, uint32_t slot) {
   return ((paco_buffer_slots(h) * PACO_TABLE_ENTRY_BYTES + 31u) & ~31u) +
          PACO_TEXTURE_BYTES * (uint32_t)__builtin_popcount(h->texture_mask & ((1u << slot) - 1u));
}
static inline uint32_t paco_sampler_offset(const struct paco_header *h, uint32_t slot) {
   return ((paco_buffer_slots(h) * PACO_TABLE_ENTRY_BYTES + 31u) & ~31u) +
          PACO_TEXTURE_BYTES * (uint32_t)__builtin_popcount(h->texture_mask) +
          PACO_SAMPLER_BYTES * (uint32_t)__builtin_popcount(h->sampler_mask & ((1u << slot) - 1u));
}
static inline uint32_t paco_table_bytes(const struct paco_header *h) {
   if (!h->texture_mask && !h->sampler_mask) return paco_buffer_slots(h) * PACO_TABLE_ENTRY_BYTES;
   return paco_sampler_offset(h, 31);
}

#endif
