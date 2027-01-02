/* SPDX-License-Identifier: MIT */
/* Launches of a compiled Metal kernel (paco.h, PACO_XE2) on an Intel Battlemage card: the commands that set its compute part up,
 * and COMPUTE_WALKER. A grid takes one launch for the whole threadgroups and up to seven more where the last ones are partial.
 * Field names are those of Mesa's src/intel/genxml/xe2.xml and gen125.xml (MIT), steps those of its Vulkan driver.
 * mocs: 1 reads and writes through the card's L3 cache, 3 is uncached. */
#ifndef WINDFALL_PACO_XE2_H
#define WINDFALL_PACO_XE2_H

#include "paco.h"

#define PACO_XE2_CACHED 1u
#define PACO_XE2_UNCACHED 3u
#define PACO_XE2_SETUP_DWORDS 37u
#define PACO_XE2_WAIT_DWORDS 6u
#define PACO_XE2_WALKER_DWORDS 40u
#define PACO_XE2_SURFACE_DWORDS 16u
/* The heap of states that kernels name by their byte offsets, at a multiple of 4 KiB: what an unbound texture is (paco_xe_null_state),
 * paco_xe2_scratch's, the border colors of samplers, then those of textures (64 bytes each, paco_xe_texture_states) and of samplers
 * (16 bytes, each at a multiple of 32, paco_xe_sampler_state), in any order */
#define PACO_XE2_NO_TEXTURE 0u
#define PACO_XE2_SCRATCH 64u
#define PACO_XE2_BORDERS 128u
#define PACO_XE2_FIRST_STATE 320u
#define PACO_XE2_SCRATCH_THREADS (128u * 32u) /* numbers that threads on a card can have: 128 on each of up to 32 cores */

struct paco_xe2_grid {
    uint32_t groups[3];  /* in threadgroups, with the partial ones */
    uint32_t partial[3]; /* threads in the last one, 0: it is whole */
};
struct paco_xe2_launch {
    uint32_t first[3], groups[3], local[3];
};

/* How many launches: 0 for an empty grid */
static inline uint32_t paco_xe2_launches(const struct paco_xe2_grid *g) {
    uint32_t n = 1;
    for (unsigned d = 0; d < 3; d++) n *= (g->groups[d] > !!g->partial[d]) + !!g->partial[d];
    return n;
}
static inline struct paco_xe2_launch paco_xe2_part(const struct paco_xe2_grid *g, const struct paco_header *h, uint32_t index) {
    struct paco_xe2_launch l;
    for (unsigned d = 0; d < 3; d++) {
        const uint32_t whole = g->groups[d] - !!g->partial[d], parts = !!whole + !!g->partial[d];
        const int last = g->partial[d] && index % parts == parts - 1;
        index /= parts;
        l.first[d] = last ? whole : 0;
        l.groups[d] = last ? 1 : whole;
        l.local[d] = last ? g->partial[d] : h->local[d];
    }
    return l;
}
/* The block that the kernel reads (paco.h); the binding table follows it. code: the kernel's address */
static inline struct paco_nv_args paco_xe2_args(const struct paco_xe2_grid *g, const struct paco_xe2_launch *l, const struct paco_header *h, uint64_t code) {
    struct paco_nv_args a;
    for (unsigned d = 0; d < 3; d++) {
        a.groups[d] = g->groups[d];
        a.grid[d] = g->partial[d] ? (g->groups[d] - 1) * h->local[d] + g->partial[d] : g->groups[d] * h->local[d];
        a.first[d] = l->first[d];
    }
    a.zero0 = a.zero1 = a.zero3[0] = a.zero3[1] = 0;
    a.spread = l->local[0] != h->local[0] || l->local[1] != h->local[1] || l->local[2] != h->local[2];
    a.code_end = code + (uint64_t)h->code_dw * 4u;
    return a;
}

/* Waits for the launches before it, and writes back what they left in the cores' caches */
static inline void paco_xe2_wait(uint32_t w[PACO_XE2_WAIT_DWORDS]) {
    w[0] = 3u << 29 | 3u << 27 | 2u << 24 | 1u << 11 | 1u << 9 | 4; /* PIPE_CONTROL, Untyped Data Port Cache Flush, HDC Pipeline Flush */
    w[1] = 1u << 20;                                                /* Command Streamer Stall Enable */
    w[2] = w[3] = w[4] = w[5] = 0;
}
/* The same between two launches, with the command that Battlemage has for it. Not before writes by the command streamer */
static inline void paco_xe2_next(uint32_t w[PACO_XE2_WAIT_DWORDS]) {
    w[0] = 5u << 29 | 3u << 26 | 3;  /* RESOURCE_BARRIER */
    w[1] = 4u << 12 | 1;             /* Immediate; Signal Stage: Gpgpu; Wait Stage: TOP */
    w[2] = 1u << 24 | 1u << 21;      /* L1 Dataport UAV Flush, L1 Dataport Cache Invalidate */
    w[3] = w[4] = w[5] = 0;
}
/* The border colors, at PACO_XE2_BORDERS: transparent black, opaque black, opaque white (MTLSamplerBorderColor) */
static inline void paco_xe2_borders(uint32_t c[48]) {
    for (unsigned i = 0; i < 48; i++) c[i] = (i % 16 == 3 && i > 16) || (i >= 32 && i < 35) ? 0x3f800000u : 0;
}
/* What a kernel with scratch memory needs for each thread: a power of two, as paco_intel.c gives it. The memory itself has
 * PACO_XE2_SCRATCH_THREADS times that. s: a RENDER_SURFACE_STATE that describes it. bytes: up to 256 KiB, the most that the card can do */
static inline void paco_xe2_scratch(uint32_t s[PACO_XE2_SURFACE_DWORDS], uint64_t memory, uint32_t bytes, uint32_t mocs) {
    const uint32_t last = PACO_XE2_SCRATCH_THREADS - 1;
    for (unsigned i = 0; i < PACO_XE2_SURFACE_DWORDS; i++) s[i] = 0;
    s[0] = 6u << 29 | 511u << 18 | 1u << 16 | 3u << 14; /* SURFTYPE_SCRATCH, RAW, VALIGN_4, HALIGN_128 */
    s[1] = mocs << 25;
    s[2] = (last >> 7) << 16 | (last & 127);            /* Height, Width */
    s[3] = bytes - 1;                                   /* Surface Pitch */
    s[5] = (mocs == PACO_XE2_UNCACHED ? 1u : 2u) << 16; /* L1 Cache Control */
    s[8] = (uint32_t)memory, s[9] = (uint32_t)(memory >> 32);
}
/* Once in a batch, before its launches. heap: where all kernels are, at a multiple of 4 KiB. states: where surface states are,
 * the heap described above. scratch: PACO_XE2_SCRATCH, or 0 for none. threads: of the whole card */
static inline void paco_xe2_setup(uint32_t w[PACO_XE2_SETUP_DWORDS], uint64_t heap, uint64_t states, uint32_t scratch, uint32_t threads, uint32_t mocs) {
    const uint32_t cache = mocs << 5; /* bits 10:4, the lowest of them for encrypted memory */
    uint32_t *s = w + 9, *c = w + 31;
    paco_xe2_wait(w);                                    /* Wa_14015782607 */
    w[6] = 3u << 29 | 1u << 24 | 5u << 16 | 1;           /* STATE_COMPUTE_MODE */
    w[7] = (7u << 7 | 3u << 3 | 7u) << 16;               /* no limits for compute beside 3D */
    w[8] = 0xffffu << 16 | 1u << 6;                      /* UAV Coherency Mode: Flush Dataport L1 */
    s[0] = 3u << 29 | 1u << 24 | 1u << 16 | 20;          /* STATE_BASE_ADDRESS */
    for (unsigned i = 1; i < 22; i++) s[i] = 0;
    s[1] = s[4] = s[6] = s[8] = s[16] = s[19] = cache | 1; /* general, surface, dynamic, indirect, bindless */
    s[4] |= (uint32_t)states, s[5] = (uint32_t)(states >> 32);
    s[6] |= (uint32_t)states, s[7] = (uint32_t)(states >> 32); /* dynamic state: samplers and their colors */
    s[16] |= (uint32_t)states, s[17] = (uint32_t)(states >> 32), s[18] = 0xffffffffu; /* Bindless Surface State Size */
    s[3] = mocs << 17 | (mocs == PACO_XE2_UNCACHED ? 1u : 2u) << 23; /* Stateless Data Port Access MOCS; L1 Cache Control: UC or WB */
    s[10] = (uint32_t)heap | cache | 1, s[11] = (uint32_t)(heap >> 32); /* Instruction Base Address */
    s[12] = s[13] = s[14] = s[15] = 0xfffffu << 12 | 1;  /* their sizes */
    c[0] = 3u << 29 | 2u << 27 | 2u << 24 | 4;           /* CFE_STATE */
    c[1] = scratch >> 6 << 10; /* Scratch Space Buffer */
    c[2] = c[4] = c[5] = 0;
    c[3] = (threads > 0xffffu ? 0xffffu : threads) << 16 | 2u << 14; /* Over Dispatch Normal */
}

static inline uint32_t paco_xe2_shared_size(uint32_t bytes) { /* intel_compute_slm_encode_size */
    static const uint16_t sizes[][2] = {{0, 0}, {1, 1}, {2, 2}, {4, 3}, {8, 4}, {16, 5}, {24, 8}, {32, 6}, {48, 9}, {64, 7}, {96, 10}, {128, 11}, {192, 12}, {256, 13}};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++)
        if (bytes <= sizes[i][0] * 1024u) return sizes[i][1];
    return 14; /* 384 KiB */
}
/* How much threadgroup memory a core sets aside: for as many threadgroups as fit on it, up to 128 KiB (intel_compute_preferred_slm_calc_encode_size) */
static inline uint32_t paco_xe2_shared_room(uint32_t bytes, uint32_t threads, uint32_t threadsPerCore) {
    static const uint16_t sizes[] = {0, 16, 32, 64, 96, 128, 160, 192, 224, 256, 384};
    const uint64_t groups = threadsPerCore * 32u / threads, all = (groups ? groups : 1) * bytes;
    const uint64_t most = bytes > 128u << 10 ? bytes : 128u << 10, room = all < most ? all : most;
    for (uint32_t i = 0; i < sizeof sizes / sizeof *sizes; i++)
        if (room <= sizes[i] * 1024u) return i;
    return 10;
}
/* code: bytes from the heap's start, a multiple of 64. args: the address of its block, a multiple of 64 */
static inline void paco_xe2_walker(uint32_t w[PACO_XE2_WALKER_DWORDS], const struct paco_header *h, const struct paco_xe2_launch *l, uint32_t code,
                                   uint64_t args, uint32_t threadsPerCore, uint32_t mocs) {
    const uint32_t threads = l->local[0] * l->local[1] * l->local[2], ids = PACO_XE_LOCAL_ID(h->rsrc1);
    for (unsigned i = 0; i < PACO_XE2_WALKER_DWORDS; i++) w[i] = 0;
    w[0] = 3u << 29 | 2u << 27 | 2u << 24 | 2u << 18 | (h->rsrc1 & PACO_XE_SYSTOLIC ? 1u << 14 : 0) | 38;
    w[4] = 2u << 30 | (ids ? 1u << 29 : 0) | ids << 26 | 1u << 25 | 2u << 17; /* SIMT32, Generate Local ID, Emit Local, Emit Inline Parameter, Message SIMD */
    w[5] = threads % 32 ? (1u << threads % 32) - 1 : ~0u;                     /* Execution Mask, of the last SIMD-group */
    /* A partial threadgroup's threads number themselves (paco_intel.c). The card still makes its numbers, for a size that it can do */
    w[6] = (h->local[2] - 1) << 20 | (h->local[1] - 1) << 10 | (h->local[0] - 1);
    for (unsigned d = 0; d < 3; d++) w[7 + d] = l->first[d] + l->groups[d], w[10 + d] = l->first[d]; /* the dimension is where it ends */
    w[19] = code; /* INTERFACE_DESCRIPTOR_DATA */
    w[24] = (threads + 31) / 32 | paco_xe2_shared_size(h->lds_bytes) << 16 | (h->rsrc1 & PACO_XE_BARRIER ? 1u << 28 : 0);
    w[26] = paco_xe2_shared_room(h->lds_bytes, threads, threadsPerCore);
    w[27] = mocs << 5; /* POSTSYNC_DATA */
    w[32] = (uint32_t)args, w[33] = (uint32_t)(args >> 32); /* Inline Data */
}

#endif
