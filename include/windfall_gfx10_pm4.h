/* SPDX-License-Identifier: MIT */
/* The GFX10.3 packets that differ from GFX8's, for the kernel module, windfall-amdgpu and the Metal plug-in.
 * Names and bits: amdgpu's nvd.h and navi10_enum.h; sequences: gfx_v10_0_emit_mem_sync and
 * gfx_v10_0_ring_emit_fence. Freestanding C and C++. Each function writes at p and returns the dwords written. */
#ifndef WINDFALL_GFX10_PM4_H
#define WINDFALL_GFX10_PM4_H

enum {
    WF10_PACKET_DWORDS = 8,       /* of both packets below */
    WF10_VMID = 1,                /* shaders and indirect buffers run in it: VMID 0 cannot fetch shader code */
    WF10_ORDER_MODE = 1 << 6,     /* COMPUTE_DISPATCH_INITIATOR; CS_W32_EN stays 0: wave64 */
    WF10_COMPUTE_PGM_RSRC3 = 0x2e28,
    WF10_CACHE_FLUSH_AND_INV_TS = 0x14,
    WF10_BOTTOM_OF_PIPE_TS = 0x28,
};

/* ACQUIRE_MEM: the shader caches forget what they hold. all: the instruction cache and L2 as well (for what the CPU
 * wrote), after writing L2 back; without it only the caches in front of L2. */
static inline unsigned wf10_acquire(unsigned *p, int all) {
    p[0] = 3u << 30 | 6u << 16 | 0x58u << 8;
    p[1] = 0;           /* ENGINE_SEL: the PFP waits too */
    p[2] = 0xffffffffu; /* all addresses */
    p[3] = 0x00ffffffu;
    p[4] = 0;
    p[5] = 0;
    p[6] = 10;          /* poll interval */
    /* GLK_INV, GLV_INV, GL1_INV; GLI_INV, GLM_WB, GLM_INV, GL2_INV, GL2_WB */
    p[7] = 1u << 7 | 1u << 8 | 1u << 9 | (all ? 1u << 0 | 1u << 4 | 1u << 5 | 1u << 14 | 1u << 15 : 0u);
    return WF10_PACKET_DWORDS;
}

/* RELEASE_MEM: once all earlier work is done and L2 is written back, stores value (dataSel 1: 32 bits, 2: 64 bits,
 * 3: the GPU's clock instead) at the GPU address. */
static inline unsigned wf10_release(unsigned *p, unsigned event, unsigned dataSel, unsigned long long address,
                                    unsigned long long value) {
    p[0] = 3u << 30 | 6u << 16 | 0x49u << 8;
    /* EVENT_INDEX 5; GLM_WB, GLM_INV, GL2_WB, SEQ; CACHE_POLICY bypass */
    p[1] = event | 5u << 8 | 1u << 12 | 1u << 13 | 1u << 21 | 1u << 22 | 3u << 25;
    p[2] = dataSel << 29;
    p[3] = (unsigned)address;
    p[4] = (unsigned)(address >> 32);
    p[5] = (unsigned)value;
    p[6] = (unsigned)(value >> 32);
    p[7] = 0;
    return WF10_PACKET_DWORDS;
}

/* The same on GFX12, which has no metadata cache: GLM_WB and GLM_INV stay 0 (gfx_v12_0_ring_emit_fence). */
static inline unsigned wf12_release(unsigned *p, unsigned event, unsigned dataSel, unsigned long long address,
                                    unsigned long long value) {
    const unsigned n = wf10_release(p, event, dataSel, address, value);
    p[1] &= ~(1u << 12 | 1u << 13);
    return n;
}

#endif
