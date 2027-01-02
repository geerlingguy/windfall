/* SPDX-License-Identifier: MIT */
/* What Windfall sends to an Intel Battlemage card once its GuC runs (intel/README.md): jobs in the ring of the one context that all
 * clients share, and the message that tells the GuC about them. For the kernel module and windfall-intel.
 *
 * Clients share one GPU address space, in which VRAM offset 0 is at INFO's out[3] and the host window at its bus address. A client's
 * buffer for SUBMIT holds commands for a compute engine, one for PUSH those for the render engine. Each ends with
 * MI_BATCH_BUFFER_END. 4 KiB behind it have to be mapped: the engine reads ahead.
 *
 * Commands from Linux's xe driver (xe_ring_ops.c, MIT). */
#ifndef WINDFALL_INTEL_H
#define WINDFALL_INTEL_H

#include <stdint.h>

/* HANDOFF for such a card: in[0] ring offset, [1] WF_XE_RING_BYTES / 4, [2] the next dword, at a multiple of WF_XE_JOB_DWORDS, [3] fence
 * offset (64 KiB + 192 behind the client area, where clients read it themselves), [4] last sequence, [5] VRAM's GPU address, [6] client area offset, [7] its bytes, [8] WF_XE_CARD, [9] offset of the ring's
 * tail in the context's registers, [10] offset of the queue for the GuC: its state, and WF_XE_SEND_QUEUE behind it WF_XE_SEND_DWORDS,
 * [11] bytes at the start of the host window that are windfall-intel's, [12] the context's number, which the GuC runs already, [13]
 * VRAM MiB. windfall-intel can have other contexts of its own, whose jobs PUSH
 * announces. Optional [14] the offset of contexts for programs that want an address space of their own, [15] WF_XE_CONTEXTS(). With [1] 0 the card stops taking work, and windfall-intel writes to the GuC again. */
#define WF_XE_CARD 20u
#define WF_XE_RING_BYTES 0x4000u
#define WF_XE_JOB_DWORDS 64u /* each job has as many, so that the ring holds 64 */
#define WF_XE_JOBS (WF_XE_RING_BYTES / 4u / WF_XE_JOB_DWORDS)
#define WF_XE_SEND_QUEUE 0x1000u
#define WF_XE_SEND_DWORDS 1024u
#define WF_XE_SEND_HEAD 0u /* in its state, in bytes: what the GuC has read */
#define WF_XE_SEND_TAIL 4u
#define WF_XE_SEND_STATE 8u /* not 0: broken */

/* Such a context has WF_XE_CONTEXT_BYTES of VRAM: its ring first, as above, its fence, where windfall-intel writes 1 WF_XE_LOST
 * bytes behind once the GuC has taken it off the card, the root of its page table (five levels; the program writes all of it, in
 * the format of Linux's xe_pt.c), and its registers. A program gets one with its first PUSH and keeps it until it closes the connection:
 *   without a structure: the card's nothing to do with it yet. out[0] the aperture offset of the root, 4 KiB of zeros, and
 *   WF_XE_ROOT_TO_FACTS behind it is a wf_xe_facts
 *   with one 64-bit word: the address of commands in that space, which end as those for SUBMIT. out[0] the sequence */
#define WF_XE_CONTEXTS(count, first, ggtt) ((uint64_t)(count) | (uint64_t)(first) << 8 | (uint64_t)(ggtt) << 32) /* first: the number of context 0, which nobody gets; ggtt: where the GuC has them */
#define WF_XE_MAX_CONTEXTS 32u
#define WF_XE_CONTEXT_BYTES 0x10000u
#define WF_XE_CONTEXT_FENCE 0x4000u
#define WF_XE_LOST 128u
#define WF_XE_CONTEXT_ROOT 0x5000u
#define WF_XE_CONTEXT_IMAGE 0x6000u
#define WF_XE_CONTEXT_FACTS 0xc000u
#define WF_XE_ROOT_TO_FACTS (WF_XE_CONTEXT_FACTS - WF_XE_CONTEXT_ROOT)
#define WF_XE_CONTEXT_TAIL (WF_XE_CONTEXT_IMAGE + 0x1000u + 7u * 4u)
#define WF_XE_FACTS 0x58454632u
struct wf_xe_facts {                  /* what Mesa asks Linux's driver for */
    uint32_t magic;                   /* WF_XE_FACTS */
    uint32_t device, graphics, step;  /* PCI ID; 2002 is 20.02; its revision */
    uint32_t clock;                   /* Hz of the engines' timestamps */
    uint32_t guc[3];                  /* the version of its interface for submitting */
    uint32_t geometry[3], compute[3]; /* masks of Xe cores */
    uint32_t units, l3;               /* masks of the vector engines in a core, and of the L3's banks */
    uint32_t dwords, table[1024 - 17]; /* the GuC's own table */
};
#define WF_XE_NOTIFY 0x1901f0u /* GUC_HOST_INTERRUPT: 0 makes the GuC look */

#define WF_XE_PIPE_CONTROL (3u << 29 | 3u << 27 | 2u << 24 | 4u)
/* Runs the commands at batch and stores value at fence once all that they started is done and in memory. started: an address where
 * it stores value before them, or 0. Both are addresses of the clients' space, or with ggtt of the GuC's. compute: for a
 * compute engine, which has no 3D. At most WF_XE_JOB_DWORDS, an even number of them */
static inline uint32_t wf_xe_job(uint32_t *p, int compute, int ggtt, uint64_t batch, uint64_t started, uint64_t fence, uint32_t value) {
    const uint32_t k3d = 1u << 12 | 1u << 0 | 1u << 28 | 1u << 13 | 1u << 1 | 1u << 17 | 1u << 25 | 1u << 4 | 1u << 19;
    const uint32_t without = compute ? k3d : 0;
    /* CS stall, TLB, and the command, instruction, texture, vertex, constant and state caches */
    const uint32_t drop = (1u << 20 | 1u << 18 | 1u << 29 | 1u << 11 | 1u << 10 | 1u << 4 | 1u << 3 | 1u << 2 | 1u << 14 | 1u << 21) & ~without;
    const uint32_t check = 0x5u << 23 | 1u << 8; /* MI_ARB_CHECK, and whether not to read ahead */
    uint32_t n = 0;
    p[n++] = check | 1u;
    p[n++] = WF_XE_PIPE_CONTROL | (drop & 1u << 4 ? 1u << 10 : 0);
    p[n++] = drop;
    p[n++] = 0x34u * 4u;
    p[n++] = 0, p[n++] = 0, p[n++] = 0;
    p[n++] = check;
    if (started) {
        p[n++] = 0x20u << 23 | (ggtt ? 1u << 22 : 0) | 2u; /* MI_STORE_DATA_IMM */
        p[n++] = (uint32_t)started, p[n++] = (uint32_t)(started >> 32), p[n++] = value;
    }
    p[n++] = 0x31u << 23 | 1u << 8 | 1u; /* MI_BATCH_BUFFER_START */
    p[n++] = (uint32_t)batch, p[n++] = (uint32_t)(batch >> 32);
    /* CS stall, and the tile, render target, depth, data and other caches written back */
    p[n++] = WF_XE_PIPE_CONTROL | 1u << 9;
    p[n++] = (1u << 20 | 1u << 28 | 1u << 12 | 1u << 0 | 1u << 5 | 1u << 7) & ~without;
    p[n++] = 0, p[n++] = 0, p[n++] = 0, p[n++] = 0;
    p[n++] = WF_XE_PIPE_CONTROL;
    p[n++] = 1u << 20 | (ggtt ? 1u << 24 : 0) | 1u << 14 | 1u << 7;
    p[n++] = (uint32_t)fence, p[n++] = (uint32_t)(fence >> 32), p[n++] = value, p[n++] = 0;
    if (n & 1) p[n++] = 0;
    return n;
}

/* A message to the GuC that it answers only when it refuses: what is in the queue before action's own count dwords behind the first */
#define WF_XE_MESSAGE_DWORDS 2u
static inline void wf_xe_message(uint32_t p[WF_XE_MESSAGE_DWORDS], uint32_t number, uint32_t action, uint32_t count) {
    p[0] = (number & 0x7fffu) << 16 | (count + 1u);
    p[1] = 2u << 28 | action; /* GUC_HXG_TYPE_FAST_REQUEST */
}
#define WF_XE_SCHEDULE 0x1000u /* an action with the context's number: its tail has moved */
#define WF_XE_SCHEDULE_DWORDS (WF_XE_MESSAGE_DWORDS + 1u)

#endif
