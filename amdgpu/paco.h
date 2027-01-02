/*
 * PACO: a compiled compute kernel, as windfall-aco writes it and
 * `windfall-amdgpu run-kernel` loads it. Little-endian; the header is followed
 * by code_dw dwords of machine code for the GPU family in `gfx`.
 *
 * Kernel ABI (see aco/windfall_aco.c):
 *   s[0:1]  VRAM address of the binding table: PACO_TABLE_SLOTS entries of
 *           PACO_TABLE_ENTRY_BYTES { address lo, address hi, size, 0 },
 *           indexed by Metal [[buffer(n)]] slot; a kernel with textures or
 *           samplers finds their descriptors behind the buffers it uses
 *           (paco_texture_offset, paco_sampler_offset)
 *   s[2:4]  grid size in threadgroups (x, y, z)
 *   s[5:7]  grid size in threads (x, y, z): less than whole threadgroups when the last ones are partial
 *   s[8:9]  GFX12: this part's first threadgroup (y, z). The hardware counts those in 16 bits, so a grid with more
 *           than PACO_GFX12_MAX_GROUPS goes in parts. Unused before GFX12
 *   s10..12 threadgroup id (x, y, z), loaded by the hardware (TGID_*_EN); on GFX12 in ttmp9 and ttmp7 instead
 *           On GFX8 to 10, a kernel that needs scratch memory (user_sgprs 12) has its address in s[10:11], the
 *           threadgroup id in s12..14 and the wave's offset, from the hardware, in s15
 *   v0..v2  thread position in the threadgroup (TIDIG_COMP_CNT 2)
 *
 * On an Nvidia card (PACO_SM86, PACO_SM120) constant buffer 0 starts with a struct paco_nv_args, and the binding table follows it.
 * A launch there has whole threadgroups only, so a grid with partial ones takes up to eight launches of the same code,
 * each with its own threadgroup size and first threadgroup.
 *
 * On an Intel card (PACO_XE2) the same block, a struct paco_nv_args and the binding table, lies in memory at a multiple of 64
 * bytes, and the walker's inline data starts with its address. Launches are as on Nvidia's cards, but the card adds the first
 * threadgroup itself, and `spread` is not 0 for a launch of partial threadgroups: the card can't number the threads of those.
 */
#ifndef WINDFALL_PACO_H
#define WINDFALL_PACO_H

#include <stdint.h>

#define PACO_MAGIC 0x4f434150u /* "PACO" */
#define PACO_VERSION 5u
#define PACO_GFX8 8u    /* Polaris: gfx803 */
#define PACO_GFX9 9u    /* Vega 10: gfx900, wave64. No textures or samplers yet */
#define PACO_GFX10 10u  /* Navi 22: gfx1031, wave64 */
#define PACO_GFX10_1 101u /* Navi 14: gfx1012, wave64. RDNA1 lacks some of RDNA2's instructions and has hazards of its own */
#define PACO_GFX11 11u  /* Navi 32: gfx1101, wave64 */
#define PACO_NAVI33 1102u /* gfx1102: as Navi 32, but a SIMD has 1024 registers of 32 lanes instead of 1536 */
#define PACO_GFX12 12u  /* Navi 48: gfx1201, wave32 or 64 (PACO_WAVE32) */
#define PACO_SM86 86u   /* Nvidia GA10x, shader model 8.6, and AD10x (8.9), for which NAK makes the same code */
#define PACO_SM120 120u /* Nvidia GB20x (Blackwell), shader model 12.0 */
#define PACO_XE2 20u    /* Intel Battlemage: Xe2, SIMD32 */
#define PACO_USER_SGPRS 10u
/* GFX8 to 10, kernels that need scratch memory only (paco_header.user_sgprs says so): behind those, two more with its
 * address, as the start of a buffer descriptor */
#define PACO_SCRATCH_SGPRS 2u
/* In paco_header.user_sgprs, beside how many warps of 32 threads a threadgroup can be taken apart into: 16 threads a warp are fine too */
#define PACO_NV_HALVES (1u << 30)
#define PACO_WAVE32 (1u << 31) /* in paco_header.user_sgprs: waves of 32 lanes instead of 64 (GFX10 on; CS_W32_EN) */
#define PACO_GFX12_MAX_GROUPS 65536u
#define PACO_TABLE_SLOTS 32u
#define PACO_TABLE_ENTRY_BYTES 16u
#define PACO_TEXTURE_SLOTS 32u
#define PACO_TEXTURE_BYTES 32u /* a GFX8 image resource descriptor (T#) */
#define PACO_SAMPLER_SLOTS 16u
#define PACO_SAMPLER_BYTES 16u /* a sampler descriptor (S#) */
#define PACO_TABLE_MAX_BYTES (PACO_TABLE_SLOTS * PACO_TABLE_ENTRY_BYTES + PACO_TEXTURE_SLOTS * PACO_TEXTURE_BYTES + \
                              PACO_SAMPLER_SLOTS * PACO_SAMPLER_BYTES)

struct paco_nv_args {
   uint32_t groups[3], zero0; /* the whole grid, in threadgroups */
   uint32_t grid[3], zero1;   /* and in threads */
   uint32_t first[3];         /* this launch's first threadgroup */
   uint32_t spread;           /* not 0: each warp was launched as a threadgroup of its own, that many for a real one (paco_header.user_sgprs) */
   uint64_t code_end;         /* the kernel's constant tables are the last bytes of its code */
   uint32_t zero3[2];
};

/* What the card's constant cache is given to read a buffer at a multiple of 64 bytes, and 64 KiB from there on */
static inline uint64_t paco_nv_constants(uint32_t gfx, uint64_t address) {
   const uint64_t size = (64u << 10) / 16u;
   return gfx == PACO_SM120 ? address >> 6 | size << 51 : address >> 4 | size << 45;
}

/* In paco_header.rsrc1 on Intel cards: what the kernel needs of the launch */
#define PACO_XE_BARRIER 1u
#define PACO_XE_SYSTOLIC 2u
#define PACO_XE_LOCAL_ID(rsrc1) ((rsrc1) >> 4 & 7u) /* which parts of the thread's position the card makes: x 1, y 2, z 4 */

struct paco_header {
   uint32_t magic;
   uint32_t version;
   uint32_t rsrc1;          /* COMPUTE_PGM_RSRC1; Nvidia: control barriers */
   uint32_t rsrc2;          /* COMPUTE_PGM_RSRC2; Nvidia: slots whose table entry has a paco_nv_constants in place of the size */
   uint32_t code_dw;
   uint32_t local[3];       /* threadgroup size the kernel was compiled for */
   uint32_t user_sgprs;     /* Nvidia: not 0: the warps of a threadgroup, which can run on different processors */
   uint32_t buffer_mask;    /* Metal buffer slots the kernel uses */
   uint32_t lds_bytes;
   uint32_t scratch_bytes_per_wave; /* Nvidia: per warp of 32 threads */
   uint32_t num_sgprs;
   uint32_t num_vgprs;      /* Nvidia: registers */
   uint32_t write_mask;     /* buffer slots the kernel may store to or atomically update */
   uint32_t texture_mask;   /* Metal texture slots the kernel uses */
   uint32_t texture_write_mask; /* ... of those, the ones it stores to */
   uint32_t sampler_mask;   /* Metal sampler slots the kernel uses (constexpr samplers are in the code) */
   uint32_t gfx;            /* PACO_GFX8, PACO_GFX9, PACO_GFX10, PACO_GFX10_1, PACO_GFX11, PACO_NAVI33, PACO_GFX12, PACO_SM86, PACO_SM120 or PACO_XE2 */
};

/* As windfall-aco --gfx takes it. */
static inline const char *paco_gfx_name(uint32_t gfx) {
   return gfx == PACO_GFX12 ? "12" : gfx == PACO_NAVI33 ? "1102" : gfx == PACO_GFX11 ? "11" : gfx == PACO_GFX10_1 ? "10.1" : gfx == PACO_GFX10 ? "10" : gfx == PACO_GFX9 ? "9" : gfx == PACO_GFX8 ? "8" : gfx == PACO_SM86 ? "sm86" : gfx == PACO_SM120 ? "sm120" : gfx == PACO_XE2 ? "xe2" : "?";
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
