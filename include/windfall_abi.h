/* SPDX-License-Identifier: MIT */
/* Windfall's kernel interface: the user client of WindfallAccelerator.
 *
 * One header for the kernel module (windfall/kernel), windfall-amdgpu, the
 * WindfallMetal Metal bundle and Mesa's winsys (ac_windfall_drm.c), on every
 * host. Scalars only. Selectors 0-8 keep the numbers the Pi 5 (0-5) and the
 * Ampere Altra (6-8) already used; the Pi's host memory and scanout view
 * moved from 6-8 to 9-11 in ABI 1.
 *
 *   0 INFO      out[0] ring ready, [1] VRAM aperture bytes, [2] VRAM MiB,
 *               [3] VRAM MC base, [4] client area offset, [5] its bytes,
 *               [6] last fence. With 9 outputs: [7] WF_ABI_VERSION,
 *               [8] WF_CAP_* bits. A kernel before ABI 1 returns 7.
 *   1 SUBMIT    in[0] IB MC address, [1] dwords -> out[0] fence sequence.
 *               Optional in[2] WF_SUBMIT_URGENT (root, WF_CAP_TURNS): the
 *               desktop's, ahead of what other clients have waiting; or
 *               WF_SUBMIT_COMPUTE (WF_CAP_QUEUES): the buffer holds only what
 *               a compute queue runs. Without it in a client's first
 *               submission, that client stays on the graphics ring
 *   2 WAIT      in[0] sequence, [1] timeout us -> out[0] last sequence: all
 *               of this client's submissions up to it are done. With
 *               WF_CAP_TURNS a client's submissions run in order, but
 *               another's with a higher sequence may finish before them
 *   3 HANDOFF   root: in[0] ring offset, [1] ring dwords, [2] wptr,
 *               [3] fence offset, [4] last sequence, [5] VRAM MC base,
 *               [6] client area offset, [7] its bytes. For a GFX10 card (Navi
 *               22) also [8] 10, [9] CP_RB0_RPTR, [10] CP_RB0_WPTR (its _HI
 *               follows), [11] the HDP flush and [12] the HDP invalidate
 *               register, as dword offsets, [13] VRAM MiB, and with compute
 *               queues [14] their offset, [15] WF_QUEUES()
 *   4 ALLOC     in[0] bytes, [1] WF_ALLOC_* flags -> out[0] offset
 *   5 FREE      in[0] offset ALLOC returned
 *   6 IDS       (WF_CAP_IDS) out[0] PCI device, [1] revision, [2] subsystem
 *               vendor, [3] subsystem, [4] ROM copy bytes, [5] register BAR
 *               bytes, [6] VRAM aperture bytes
 *   7 MIRROR    (WF_CAP_MIRROR) root: in[0] aperture offset of a linear
 *               XRGB8888 surface the card scans out, [1] width, [2] height,
 *               [3] bytes per row: the host's display copies its frames
 *               there. Width 0 stops it
 *   8 HOST      (WF_CAP_HOST_WINDOW) out[0] bus address of the host window,
 *               [1] its bytes
 *   9 HOSTALLOC (WF_CAP_HOSTALLOC) in[0] bytes (up to 32 MiB) -> out[0] bus
 *               address of contiguous host RAM, [1] index
 *  10 HOSTFREE  (WF_CAP_HOSTALLOC) in[0] index
 *  11 SCANOUT   (WF_CAP_SCANOUT) root: the host display's scanout, for a
 *               mirror that reads it over PCIe: out[0] bus address,
 *               [1] width | height << 32, [2] pitch, [3] flip count; with 7
 *               outputs also the cursor: [4] bus address (0 none),
 *               [5] x | y << 32, [6] w | h << 16 | pitch << 32; with 8 (a
 *               host that has it) [7] the IOSurface ID of WindowServer's
 *               newest desktop swap | swap count << 32.
 *               With inputs (WF_CAP_SCANOUT_FLIP), for a mirror that writes
 *               its picture back: in[0] WF_SCANOUT_TARGET -> out[0-2] as
 *               above for the hidden buffer, [3] its index (NotReady: no
 *               monitor; Busy: the last flip is not taken yet; other errors:
 *               no second buffer), WF_SCANOUT_FLIP with in[1] the index
 *               shows it, WF_SCANOUT_RELEASE gives the buffers back (closing
 *               the client does too)
 *  12 DISPLAY   (WF_CAP_DISPLAY) root: the card's display, for the host's.
 *               in[0] WF_DISPLAY_MODES with a wf_display as the structure
 *               input: a monitor was connected; the host offers its modes.
 *               WF_DISPLAY_WANTED -> out[0] a number that changes with each
 *               mode the host picks (0: none yet), [1] its index | the
 *               width << 16 | height << 32 of the frames it draws for it,
 *               smaller than the mode's when the card is to enlarge them.
 *               WF_DISPLAY_HOLD: a mode change begins, so the kernel leaves
 *               the display engine alone. WF_DISPLAY_SHOWN with in[1] the
 *               rate in mHz: it is over. A host without CURSOR_FLIP has
 *               only WF_DISPLAY_MODES, and takes the size of the EDID's
 *               first timing when it has no monitor of its own
 *  13 VGA       (WF_CAP_VGA) root: a finished frame for the host's second
 *               screen, which the GPU copied to the host window: in[0] its
 *               offset there (from WF_HOST_OFFSET), [1] width | height << 32
 *               in BGRA8 pixels, [2] bytes per row, [3] the fence it is
 *               ready at. The host copies it out by itself, and only the
 *               newest. out[0] the offset of the one it may still read, 0
 *               for none: that and the one just given stay as they are until
 *               the next call. Width 0 stops it: the host shows
 *               WindowServer's surfaces again
 *  14 TURNS     (WF_CAP_TURNS) root: in[0] 0, or WF_TURNS_ON or _OFF, for
 *               taking turns or first come, first served. out[0] whether
 *               clients take turns, [1] submissions held now, then of those
 *               that ended since the last call [2] how many were urgent, [3]
 *               microseconds they waited, together, [4] the longest wait, [5]
 *               the card's time on them, and [6-9] the same of the others
 *
 * clientMemoryForType: WF_MAP_* below. A new HANDOFF forgets all VRAM and
 * host-window allocations.
 */
#ifndef WINDFALL_ABI_H
#define WINDFALL_ABI_H

#define WF_SERVICE_CLASS "WindfallAccelerator"
#define WF_CLIENT_CLASS "WindfallUserClient"

#define WF_ABI_VERSION 1u

enum {
    WF_SEL_INFO = 0,
    WF_SEL_SUBMIT = 1,
    WF_SEL_WAIT = 2,
    WF_SEL_HANDOFF = 3,
    WF_SEL_ALLOC = 4,
    WF_SEL_FREE = 5,
    WF_SEL_IDS = 6,
    WF_SEL_MIRROR = 7,
    WF_SEL_HOST = 8,
    WF_SEL_HOSTALLOC = 9,
    WF_SEL_HOSTFREE = 10,
    WF_SEL_SCANOUT = 11,
    WF_SEL_DISPLAY = 12,
    WF_SEL_VGA = 13,
    WF_SEL_TURNS = 14,
    WF_SEL_COUNT = 15,
};
enum { WF_SUBMIT_URGENT = 1, WF_SUBMIT_COMPUTE = 2 };
enum { WF_TURNS_ON = 1, WF_TURNS_OFF = 2 };
enum { WF_SCANOUT_TARGET = 1, WF_SCANOUT_FLIP = 2, WF_SCANOUT_RELEASE = 3 };
enum { WF_DISPLAY_MODES = 1, WF_DISPLAY_WANTED = 2, WF_DISPLAY_HOLD = 3, WF_DISPLAY_SHOWN = 4 };

#include <stdint.h>
#define WF_DISPLAY_MAX_MODES 32u
struct wf_mode {
    uint32_t clock; /* kHz */
    uint16_t hdisplay, hsync_start, hsync_end, htotal;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal;
    uint32_t negative; /* sync pulses: 1 horizontal, 2 vertical */
};
struct wf_display {
    uint32_t count, zero;
    uint8_t edid[128]; /* the first block */
    struct wf_mode modes[WF_DISPLAY_MAX_MODES]; /* the monitor's preferred one first */
};

/* INFO out[8]: what this host's kernel offers. */
#define WF_CAP_HOST_WINDOW (1u << 0)   /* ALLOC flag 2, HOST, map type 3 */
#define WF_CAP_COHERENT (1u << 1)      /* the GPU's DMA snoops CPU caches: no cache maintenance */
#define WF_CAP_HOSTALLOC (1u << 2)     /* HOSTALLOC, HOSTFREE, map types 0x10 + index */
#define WF_CAP_IDS (1u << 3)           /* IDS, map type 1 (root) and 2 */
#define WF_CAP_MIRROR (1u << 4)        /* MIRROR */
#define WF_CAP_SCANOUT (1u << 5)       /* SCANOUT */
#define WF_CAP_CURSOR_FLIP (1u << 6)   /* the host display drives CRTC0's cursor and flips */
#define WF_CAP_SCANOUT_FLIP (1u << 7)  /* SCANOUT's inputs */
#define WF_CAP_GFX10 (1u << 8)         /* after HANDOFF: a GFX10.3 card (windfall_gfx10_pm4.h); IBs run in VMID 1 */
#define WF_CAP_DISPLAY (1u << 9)       /* DISPLAY */
#define WF_CAP_VGA (1u << 10)          /* VGA */
#define WF_CAP_GFX11 (1u << 11)        /* with WF_CAP_GFX10: a GFX11 card, whose packets are the same but whose shaders are not */
#define WF_CAP_GFX12 (1u << 12)        /* with WF_CAP_GFX10, not GFX11: a GFX12 card; fences with wf12_release, other shaders */
#define WF_CAP_TURNS (1u << 13)        /* clients take turns on the card (docs/gpu-queues.md); SUBMIT in[2], TURNS */
#define WF_CAP_QUEUES (1u << 14)       /* after HANDOFF: compute queues that run beside the graphics ring; WF_SUBMIT_COMPUTE */
/* 1 << 16 was MCLK_HIGH (pin the memory clock): kernels up to Dec 2026 may still set it, and nothing reads it */

/* ALLOC in[1] */
#define WF_ALLOC_HIGH 1u /* VRAM above the CPU aperture, GPU-only */
#define WF_ALLOC_HOST 2u /* the host window; offsets start at WF_HOST_OFFSET */
#define WF_ALLOC_TOP 4u  /* from the end of the client area down, and not in its first wf_reserve() bytes. For whatever
                          * doesn't need the area's start: only there does VRAM have 32-bit addresses (GFX10 on), which
                          * every process's renderer needs some of. Older kernels ignore it */
#define WF_HOST_OFFSET (1ull << 48)
/* What WF_ALLOC_TOP leaves, so that an app can still draw on a card that a large model fills */
static inline uint64_t wf_reserve(uint64_t clientBytes) { return clientBytes > 4ull << 30 ? 512ull << 20 : 0; }

/* The compute queues windfall-amdgpu starts (HANDOFF in[14] and [15]). Each has WF_QUEUE_BYTES of VRAM: the ring, where
 * the card reports how far it has read, its write pointer in dwords (64 bits, never wraps), and a fence, all starting at
 * whatever windfall-amdgpu's tests left. */
#define WF_QUEUES_MAX 8u
#define WF_QUEUE_BYTES 0x10000u
#define WF_QUEUE_DWORDS 1024u
#define WF_QUEUE_RPTR 0x1000u
#define WF_QUEUE_WPTR 0x1040u
#define WF_QUEUE_FENCE 0x1080u
/* What makes the card look at the write pointer: with POLL, 1 << queue in register a; with REGISTER, the pointer in
 * registers a and a + 1 once register b selects the queue (WF_QUEUE_SELECT). Dword offsets. */
enum { WF_KICK_POLL = 1, WF_KICK_REGISTER = 2 };
#define WF_QUEUES(count, kick, a, b) ((uint64_t)(count) | (uint64_t)(kick) << 8 | (uint64_t)(a) << 16 | (uint64_t)(b) << 40)
#define WF_QUEUE_SELECT(q) (1u << 2 | ((q) >> 2) | ((q) & 3u) << 8) /* GRBM_GFX_CNTL: ME 1, 4 queues in each pipe */

/* clientMemoryForType */
#define WF_MAP_VRAM 0u          /* the VRAM aperture, write-combined */
#define WF_MAP_REGS 1u          /* the register BAR, uncached, root only (WF_CAP_IDS) */
#define WF_MAP_ROM 2u           /* the kernel's copy of the option ROM (WF_CAP_IDS) */
#define WF_MAP_HOST_WINDOW 3u   /* the host window: cached if WF_CAP_COHERENT, else write-combined */
#define WF_MAP_HOSTALLOC 0x10u  /* + HOSTALLOC index: write-combined */
#define WF_MAP_CACHED 0x100u    /* with a host type: cacheable; on a non-coherent host the client cleans */

#endif
