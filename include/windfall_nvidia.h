/* SPDX-License-Identifier: MIT */
/* What Windfall sends to an Nvidia GA10x, AD10x (Ada) or GB20x (Blackwell) card once its firmware runs (nvidia/README.md): commands in a client's buffer,
 * the ring's entries, and the description of a launch. For the kernel module, windfall-nvidia and the WindfallMetal bundle.
 *
 * Clients share one channel, except for those that PUSH, and one GPU address space, in which VRAM offset 0 is at INFO's out[3] and the host window at its
 * bus address. VRAM is mapped again WF_NV_TILED bytes further on, for textures in the card's tiled layout, and at
 * wf_nv_kind() for depth and stencil, which the card arranges in ways of their own. Only the client area and the host window are mapped. A client's buffer holds commands for the compute
 * engine; the kernel puts a fence of its own behind each.
 *
 * Bit numbers from Nvidia's cl_c56f.h, clc7c0.h, clc6c0qmd.h and, for Blackwell, clcec0.h, clcec0qmd.h and, for the wait
 * between channels, clc86f.h, which Nvidia's own kernel module goes by on Blackwell, too (MIT). */
#ifndef WINDFALL_NVIDIA_H
#define WINDFALL_NVIDIA_H

#include <stdint.h>

/* HANDOFF for such a card: in[0] ring offset, [1] its dwords (two per entry), [2] the next entry, [3] fence offset, [4] last
 * sequence, [5] VRAM's GPU address, [6] client area offset, [7] its bytes, [8] WF_NV_CARD or WF_NV_CARD_BLACKWELL, [9] offset of the channel's USERD,
 * [10] what the doorbell takes, [11] bytes at the start of the host window that are windfall-nvidia's, [12] WF_NV_CHANNELS() or
 * 0, [13] VRAM MiB. With several channels these are the first one's; the next one's ring, fence and USERD are a stride further,
 * and its doorbell takes one more. WF_NV_LOST bytes behind its fence windfall-nvidia writes 1 when the firmware has taken a
 * channel but the first off the card: nobody waits for it any more, and its client's next PUSH fails.
 * Optional in[14] WF_NV_COPIES(): channels on another copy engine, which copy while the card draws. They come after the others at
 * the same stride, and their doorbells count up from the one given. Kernels from before December 30, 2026 don't look at it.
 * The kernel's own commands start WF_NV_PUSH bytes behind the ring's start. With [1] 0 the card stops taking work. */
#define WF_NV_CARD 86u /* the shader model: what its programs are compiled for. Ada's is 89, but Mesa makes the same code for both, and all
                        * commands and descriptions here are the same (clc9c0.h, clc9c0qmd.h, clc997tex.h), so an Ada card says 86 too */
#define WF_NV_CARD_BLACKWELL 120u
#define WF_NV_LOST 128u
#define WF_NV_PUSH 0x4000u
#define WF_NV_PUSH_SLOT 32u /* bytes, one slot per ring entry */
#define WF_NV_RING_ENTRIES 512u
#define WF_NV_MAX_CHANNELS 32u /* every app that draws has one. 8 until December 2026 */
#define WF_NV_CHANNELS(count, stride) ((uint64_t)(stride) << 32 | (count))
#define WF_NV_MAX_COPIES 8u
#define WF_NV_COPIES(count, doorbell) ((uint64_t)(doorbell) << 32 | (count))
#define WF_NV_GP_GET 0x88u /* in USERD */
#define WF_NV_GP_PUT 0x8cu
#define WF_NV_DOORBELL 0xbb0090u
#define WF_NV_DOORBELL_LOCAL (1u << 30) /* Blackwell wants it with every channel's number */
#define WF_NV_TILED (1ull << 37)
/* How far past VRAM's first mapping the one for a kind of page is: 0 plain, 1 to 5 16-bit depth, stencil, stencil with 24-bit
 * depth, 32-bit depth with stencil, 24-bit depth with stencil (NV_MMU_PTE_KIND_*), and 6, all other textures */
#define WF_NV_KINDS 7u
static inline uint64_t wf_nv_kind(uint32_t kind) { return !kind ? 0 : kind == 6u ? WF_NV_TILED : WF_NV_TILED * (kind + 1u); }

enum { WF_NV_HOST = 0, WF_NV_COMPUTE = 1 }; /* subchannels */

static inline uint32_t wf_nv_method(uint32_t unit, uint32_t method, uint32_t count) {
    return 1u << 29 | count << 16 | unit << 13 | method >> 2;
}
/* An entry of the ring: the commands' address and how many dwords they have */
static inline uint64_t wf_nv_entry(uint64_t address, uint32_t dwords) { return address | (uint64_t)dwords << 42; }
#define WF_NV_ENTRY_WAIT (1ull << 63) /* the card reads these commands only once everything before them has run */

/* Writes value to address once all work before it is done, and what it wrote is where the CPU sees it */
#define WF_NV_FENCE_DWORDS 6u
static inline uint32_t wf_nv_fence(uint32_t *p, uint64_t address, uint32_t value) {
    p[0] = wf_nv_method(WF_NV_HOST, 0x005c, 5);
    p[1] = (uint32_t)address;
    p[2] = (uint32_t)(address >> 32);
    p[3] = value;
    p[4] = 0;
    p[5] = 1u | 1u << 20; /* release, after the engine is idle */
    return WF_NV_FENCE_DWORDS;
}
/* What comes after it on this channel starts once the number at address, another channel's fence, has reached value */
#define WF_NV_AWAIT_DWORDS 6u
static inline uint32_t wf_nv_await(uint32_t *p, uint64_t address, uint32_t value) {
    (void)wf_nv_fence(p, address, value);
    p[5] = 3u | 1u << 12; /* acquire: at least value, counting around; others may run meanwhile */
    return WF_NV_AWAIT_DWORDS;
}
/* Shaders after this see what those before it wrote, through textures too. everything: also what the CPU changed, code and
 * launches included */
#define WF_NV_BARRIER_DWORDS 8u
static inline uint32_t wf_nv_barrier(uint32_t *p, int everything) {
    p[0] = wf_nv_method(WF_NV_COMPUTE, 0x0110, 1); /* WAIT_FOR_IDLE */
    p[1] = 0;
    p[2] = wf_nv_method(WF_NV_COMPUTE, 0x021c, 1); /* INVALIDATE_SHADER_CACHES: constants, data, instructions */
    p[3] = 1u << 12 | 1u << 4 | (everything ? 1u : 0u);
    p[4] = wf_nv_method(WF_NV_COMPUTE, 0x1338, 1); /* INVALIDATE_TEXTURE_DATA_CACHE: all lines */
    p[5] = 0;
    if (!everything) return 6;
    p[6] = wf_nv_method(WF_NV_COMPUTE, 0x0298, 1); /* INVALIDATE_SKED_CACHES */
    p[7] = 0;
    return WF_NV_BARRIER_DWORDS;
}
/* The tables that shaders find textures and samplers in, WF_NV_HEADER_BYTES per entry. The channel remembers them, and all
 * clients share it: each buffer of commands that uses textures sets its own, after a barrier. */
#define WF_NV_HEADER_BYTES 32u
#define WF_NV_MAX_HEADERS (1u << 20)
#define WF_NV_MAX_SAMPLERS 4096u
#define WF_NV_TABLES_DWORDS 12u
static inline uint32_t wf_nv_tables(uint32_t *p, uint64_t headers, uint32_t headerCount, uint64_t samplers, uint32_t samplerCount) {
    p[0] = wf_nv_method(WF_NV_COMPUTE, 0x155c, 3); /* SET_TEX_SAMPLER_POOL_A..C */
    p[1] = (uint32_t)(samplers >> 32);
    p[2] = (uint32_t)samplers;
    p[3] = samplerCount - 1u;
    p[4] = wf_nv_method(WF_NV_COMPUTE, 0x1574, 3); /* SET_TEX_HEADER_POOL_A..C */
    p[5] = (uint32_t)(headers >> 32);
    p[6] = (uint32_t)headers;
    p[7] = headerCount - 1u;
    p[8] = wf_nv_method(WF_NV_COMPUTE, 0x1330, 1); /* INVALIDATE_SAMPLER_CACHE: all lines */
    p[9] = 0;
    p[10] = wf_nv_method(WF_NV_COMPUTE, 0x1334, 1); /* INVALIDATE_TEXTURE_HEADER_CACHE: all lines */
    p[11] = 0;
    return WF_NV_TABLES_DWORDS;
}
/* Where shaders keep what doesn't fit into registers: each processor pair (TPC) has bytes, a multiple of
 * WF_NV_SCRATCH_STEP, from address on. After a barrier; the channel remembers it. */
#define WF_NV_SCRATCH_STEP 0x8000u
#define WF_NV_SCRATCH_ALIGN 0x20000u /* of the address */
#define WF_NV_SCRATCH_DWORDS 7u
static inline uint32_t wf_nv_scratch(uint32_t *p, uint64_t address, uint64_t bytes) {
    p[0] = wf_nv_method(WF_NV_COMPUTE, 0x0790, 2); /* SET_SHADER_LOCAL_MEMORY_A..B */
    p[1] = (uint32_t)(address >> 32);
    p[2] = (uint32_t)address;
    p[3] = wf_nv_method(WF_NV_COMPUTE, 0x02e4, 3); /* SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A..C */
    p[4] = (uint32_t)(bytes >> 32);
    p[5] = (uint32_t)bytes;
    p[6] = 0xff; /* for all processors */
    return WF_NV_SCRATCH_DWORDS;
}
/* Starts the launch described at address, which is a multiple of 256 */
#define WF_NV_LAUNCH_DWORDS 4u
static inline uint32_t wf_nv_launch(uint32_t card, uint32_t *p, uint64_t address) {
    p[0] = wf_nv_method(WF_NV_COMPUTE, 0x02b4, 1); /* SEND_PCAS_A */
    p[1] = (uint32_t)(address >> 8);
    p[2] = wf_nv_method(WF_NV_COMPUTE, 0x02c0, 1); /* SEND_SIGNALING_PCAS2_B: fetch it and go */
    p[3] = card == WF_NV_CARD_BLACKWELL ? 10 : 3; /* 10 starts to fetch what the launch needs right away. Older cards know it too: not tried */
    return WF_NV_LAUNCH_DWORDS;
}

/* The dwords behind these commands, a multiple of 4 bytes, go to address in VRAM. They may be in the ring's next entry. A
 * barrier with everything before a launch uses them. */
#define WF_NV_INLINE_DWORDS 7u
#define WF_NV_MAX_INLINE_DWORDS 0x1ffeu
static inline uint32_t wf_nv_inline(uint32_t *p, uint64_t address, uint32_t dwords) {
    p[0] = wf_nv_method(WF_NV_COMPUTE, 0x0180, 4); /* LINE_LENGTH_IN, LINE_COUNT, OFFSET_OUT_UPPER, OFFSET_OUT */
    p[1] = dwords * 4u;
    p[2] = 1;
    p[3] = (uint32_t)(address >> 32);
    p[4] = (uint32_t)address;
    p[5] = 5u << 29 | (dwords + 1u) << 16 | WF_NV_COMPUTE << 13 | 0x01b0 >> 2; /* one to LAUNCH_DMA, all others to LOAD_INLINE_DATA */
    p[6] = 1u << 4 | 1u; /* flush at the end; not tiled */
    return WF_NV_INLINE_DWORDS;
}

struct wf_nv_dispatch {
    uint64_t code, constants;     /* constants: a multiple of 256, on Blackwell of 64 */
    uint32_t constantBytes;       /* up to 64 KiB, a multiple of 16 */
    uint32_t registers, barriers; /* what the compiler says the shader needs */
    uint32_t sharedBytes;         /* threadgroup memory */
    uint32_t scratchBytes;        /* per thread, a multiple of 16 */
    uint32_t local[3], groups[3];
};
#define WF_NV_MAX_GROUPS_YZ 65535u /* in one launch; x takes 32 bits */
#define WF_NV_MAX_SHARED (100u << 10)
/* card: WF_NV_CARD or WF_NV_CARD_BLACKWELL, from here on */
#define WF_NV_QMD_MAX_DWORDS 96u
static inline uint32_t wf_nv_qmd_dwords(uint32_t card) { return card == WF_NV_CARD_BLACKWELL ? 96u : 64u; }

static inline void wf_nv_set(uint32_t *q, uint32_t lowest, uint32_t bits, uint64_t value) {
    if (bits < 64) value &= (1ull << bits) - 1;
    for (uint32_t i = lowest / 32, at = lowest % 32; value; i++, at = 0) { /* a word at a time: launches are made by the hundred */
        q[i] |= (uint32_t)(value << at);
        value >>= 32 - at;
    }
}
/* The card can give a processor's memory to shaders in these steps of 4 KiB; the smallest that holds bytes, plus 1 */
static inline uint32_t wf_nv_shared_step(uint32_t bytes) {
    static const uint8_t kKiB[] = {0, 8, 16, 32, 64, 100};
    uint32_t i = 0;
    while (i < 5 && kKiB[i] * 1024u < bytes) i++;
    return kKiB[i] / 4u + 1u;
}
/* What the launch writes stays in the card's memory: a fence still shows it to the CPU, but a launch after it needn't wait
 * for that. Blackwell only; not tried on older cards (their bits 369:368). */
static inline void wf_nv_qmd_stays(uint32_t card, uint32_t *q) {
    if (card == WF_NV_CARD_BLACKWELL) q[624 / 32] &= ~(3u << 624 % 32);
}
/* Blackwell: a launch can start up to WF_NV_STARTS others itself when it is done, without a command. As q's k-th, it starts the
 * one at address: right away, or, if that waits for several launches (wf_nv_qmd_awaits), once the last of them is done. A launch
 * without a flush at its end (wf_nv_qmd_stays) is done while its last atomics are still on their way to the card's memory. Commands
 * that wait see to those, a launch it starts doesn't, so it gets a flush as far as that memory. */
#define WF_NV_STARTS 2u
static inline void wf_nv_qmd_starts(uint32_t *q, uint32_t k, uint64_t address, uint32_t several) {
    q[10] |= (1u | (several ? 4u : 1u) << 1 | 1u << 4) << (16 + 8 * k); /* enable, DECREMENT_DEPENDENCE or SCHEDULE, prefetch */
    q[12 + k] = (uint32_t)(address >> 8);
    if (!(q[624 / 32] >> 624 % 32 & 3u)) q[624 / 32] |= 3u << 624 % 32; /* L1_MEMBAR */
}
static inline void wf_nv_qmd_starts_none(uint32_t *q) { q[10] &= ~0x1f1f0000u; }
/* What such launches start: it sees what they wrote. launches: how many it waits for; 0: a command starts it after all. The card
 * counts down in q[6], and reports SKEDCHECK36_DEPENDENCE_COUNTER_UNDERFLOW if only q[4] has the number. */
static inline void wf_nv_qmd_awaits(uint32_t *q, uint32_t launches) {
    const uint32_t count = launches > 1 ? launches : 0;
    q[4] = (q[4] & ~0xffffu) | count;
    q[6] = (q[6] & ~0xffffu) | count;
    q[14] |= 0x2fu << 24; /* it empties the texture, shader data and constant caches, as wf_nv_barrier does */
}
/* The description of a launch (QMD version 3, Blackwell 5), as Mesa's nak_fill_qmd makes it: wf_nv_qmd_dwords() of them */
static inline void wf_nv_qmd(uint32_t card, uint32_t *q, const struct wf_nv_dispatch *d) {
    const uint32_t shared = (d->sharedBytes + 255u) & ~255u;
    const uint32_t warps = (d->local[0] * d->local[1] * d->local[2] + 31u) / 32u; /* of a threadgroup */
    /* What one processor holds at once, measured: 48 warps with 64 Ki registers between them, in up to 16 threadgroups */
    uint32_t most = 65536u / (((d->registers + 7u) & ~7u) * 32u), together;
    if (most > 48u) most = 48u;
    together = most / warps;
    if (together > 16u) together = 16u;
    if (shared && together > WF_NV_MAX_SHARED / shared) together = WF_NV_MAX_SHARED / shared;
    if (!together) together = 1;
    for (uint32_t i = 0; i < wf_nv_qmd_dwords(card); i++) q[i] = 0;
    if (card == WF_NV_CARD_BLACKWELL) {
        wf_nv_set(q, 144, 6, 0x1f); /* no group of launches */
        wf_nv_set(q, 151, 3, 2);    /* a grid */
        wf_nv_set(q, 456, 1, 1);    /* no limit on calls */
        wf_nv_set(q, 468, 4, 5);    /* version 5.0 */
        wf_nv_set(q, 624, 2, 1);    /* at the end, make its writes visible to the host */
        wf_nv_set(q, 1024, 53, d->code >> 4);
        wf_nv_set(q, 1088, 16, d->local[0]);
        wf_nv_set(q, 1104, 16, d->local[1]);
        wf_nv_set(q, 1120, 8, d->local[2]);
        wf_nv_set(q, 1128, 9, d->registers);
        wf_nv_set(q, 1137, 5, d->barriers);
        wf_nv_set(q, 1152, 11, shared >> 7);
        wf_nv_set(q, 1163, 6, wf_nv_shared_step(shared)); /* as below */
        wf_nv_set(q, 1169, 6, WF_NV_MAX_SHARED / 4096u + 1u);
        wf_nv_set(q, 1175, 6, wf_nv_shared_step(shared * together));
        wf_nv_set(q, 1184, 16, d->scratchBytes >> 4);
        wf_nv_set(q, 1248, 32, d->groups[0]);
        wf_nv_set(q, 1280, 16, d->groups[1]);
        wf_nv_set(q, 1312, 16, d->groups[2]);
        wf_nv_set(q, 1344, 51, d->constants >> 6);
        wf_nv_set(q, 1395, 13, d->constantBytes / 16u);
        wf_nv_set(q, 1856, 1, 1); /* constant buffer 0 */
        return;
    }
    wf_nv_set(q, 134, 1, 1);  /* cache global memory */
    wf_nv_set(q, 368, 2, 1);  /* at the end, make its writes visible to the host */
    wf_nv_set(q, 378, 1, 1);  /* no limit on calls */
    wf_nv_set(q, 384, 32, d->groups[0]);
    wf_nv_set(q, 416, 16, d->groups[1]);
    wf_nv_set(q, 448, 16, d->groups[2]);
    wf_nv_set(q, 544, 18, shared);
    wf_nv_set(q, 562, 6, wf_nv_shared_step(shared)); /* a processor's share for it: at least room for one threadgroup, */
    wf_nv_set(q, 569, 6, WF_NV_MAX_SHARED / 4096u + 1u);
    wf_nv_set(q, 580, 4, 3); /* version 3.0 */
    wf_nv_set(q, 592, 16, d->local[0]);
    wf_nv_set(q, 608, 16, d->local[1]);
    wf_nv_set(q, 624, 16, d->local[2]);
    wf_nv_set(q, 640, 1, 1); /* constant buffer 0 */
    wf_nv_set(q, 648, 9, d->registers);
    wf_nv_set(q, 657, 6, wf_nv_shared_step(shared * together)); /* better for as many as can run on it */
    wf_nv_set(q, 736, 24, d->scratchBytes);
    wf_nv_set(q, 763, 5, d->barriers);
    wf_nv_set(q, 1024, 40, d->constants);
    wf_nv_set(q, 1075, 13, d->constantBytes / 16u);
    wf_nv_set(q, 1536, 49, d->code);
}

#endif
