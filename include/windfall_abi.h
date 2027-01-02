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
 *               With 10, and WF_CAP_RESET: [9] how many submissions there
 *               were from all clients, ever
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
 *               22) also [8] 10 (WF_HANDOFF_GFX10_1 for Navi 14, WF_HANDOFF_NAVI33), [9] CP_RB0_RPTR, [10] CP_RB0_WPTR (its _HI
 *               follows), [11] the HDP flush and [12] the HDP invalidate
 *               register, as dword offsets, [13] VRAM MiB, and with compute
 *               queues [14] their offset, [15] WF_QUEUES(). For an Nvidia
 *               card see windfall_nvidia.h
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
 *               [1] its bytes. With 4 outputs: [2] bus address of memory that
 *               is only for the card's HD Audio controller, [3] its bytes, 0
 *               if the host has no such controller to offer. A HANDOFF leaves
 *               that memory alone. Older kernels return 2.
 *               On the Pi 5 the window is made of pieces: [0] is then only
 *               where shaders see it, and with in[0], an offset, [0]
 *               is that byte's bus address and [1] how many bytes follow it
 *               without a gap. Older kernels ignore in[0]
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
 *               the client does too). With WF_CAP_DISPLAYS one more input
 *               for TARGET and FLIP is a display's number, and TARGET has
 *               out[4] the IOSurface swapped in last. WF_SCANOUT_VIEW with in[1] a display's
 *               number (WF_CAP_DISPLAYS): out as without inputs, for that one, and
 *               out[3] with WF_SCANOUT_OFF while macOS has turned it off;
 *               NotReady while macOS doesn't have it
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
 *               first timing when it has no monitor of its own. With
 *               WF_CAP_DISPLAYS in[1] is the number of the display that the
 *               monitor is for, WF_DISPLAY_GONE says that it was unplugged, and
 *               WF_DISPLAY_COUNT gives out[0]: how many displays there can be,
 *               [1] how many of them, the first ones, have a picture in RAM.
 *               The others are for monitors on the card alone, which has to
 *               draw them: they take all of the monitor's modes and start with
 *               the first, and SCANOUT gives no picture and as out[3] the rate
 *               in mHz that macOS picked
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
 *  15 PUSH      (WF_CAP_CHANNELS) the structure input is an array of up to
 *               WF_PUSH_MAX wf_nv_entry() (windfall_nvidia.h): commands that
 *               run one after the other on a channel that is this client's
 *               alone, with nothing of anyone's between them. in[0] 0 ->
 *               out[0] sequence, which counts this client's PUSHes, and from
 *               the first on that is what its WAIT takes and gives. A client
 *               that has PUSHed can't SUBMIT. Busy: no room yet.
 *               kIOReturnNoResources: other clients have all the channels.
 *               With WF_CAP_COPY_CHANNELS in[0] may be WF_PUSH_COPY: to the
 *               client's channel on another copy engine, which runs beside
 *               the first and counts for itself. Optional in[1]: a sequence
 *               of the client's other channel that has to be done before
 *               these commands start. WAIT takes WF_PUSH_COPY as in[2]
 *               With WF_CAP_INTEL see windfall_intel.h. There root can also
 *               give in[0] the number of a context of windfall-intel's own,
 *               whose ring got longer: the kernel tells the card's GuC
 *  16 SCREEN    (WF_CAP_NVIDIA, on a host with CURSOR_FLIP) root: what
 *               windfall-nvidia is to show on the card's monitor. in[0] the
 *               aperture offset of WF_GLYPH_SIDE x WF_GLYPH_SIDE BGRA8
 *               pixels, where the kernel writes the pointer's picture
 *               (premultiplied); 0 stops that. out[0] the scanout buffer
 *               (0 to 2) of the framebuffer that WindowServer swapped in
 *               last, + 1, or 0 for none yet, [1] the pointer's top left
 *               corner x | y << 32, both signed, [2] whether it shows
 *
 *  17 RESET     (WF_CAP_RESET, a stock Mac) in[0] WF_RESET_STOP: other clients
 *               get errors from here on, and the card's DMA is off.
 *               WF_RESET_BUS: that, and then a reset of the card over PCI.
 *               WF_RESET_RESTORE, after a STOP and a reset that the card did
 *               by itself: its PCI configuration as it was at the STOP.
 *               WF_RESET_REPLUG, for a card that is silent since the Mac
 *               slept (BUS refuses that): a reset over PCI, and macOS looks
 *               for the card anew. The service goes, and a new one comes.
 *               WF_RESET_WINDOW, the only call that a service called
 *               WF_LARGE_WINDOW_SERVICE takes: the card's window into its
 *               memory is too large for macOS. The same with a smaller one
 *
 * clientMemoryForType: WF_MAP_* below. A new HANDOFF forgets all VRAM and
 * host-window allocations.
 */
#ifndef WINDFALL_ABI_H
#define WINDFALL_ABI_H

#define WF_SERVICE_CLASS "WindfallAccelerator"
#define WF_LARGE_WINDOW_SERVICE "WindfallLargeWindow"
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
    WF_SEL_PUSH = 15,
    WF_SEL_SCREEN = 16,
    WF_SEL_RESET = 17,
    WF_SEL_COUNT = 18,
};
enum { WF_SUBMIT_URGENT = 1, WF_SUBMIT_COMPUTE = 2 };
enum { WF_RESET_STOP = 1, WF_RESET_BUS = 2, WF_RESET_RESTORE = 3, WF_RESET_REPLUG = 4, WF_RESET_WINDOW = 5 };
enum { WF_TURNS_ON = 1, WF_TURNS_OFF = 2 };
enum { WF_SCANOUT_TARGET = 1, WF_SCANOUT_FLIP = 2, WF_SCANOUT_RELEASE = 3, WF_SCANOUT_VIEW = 4 };
enum { WF_DISPLAY_MODES = 1, WF_DISPLAY_WANTED = 2, WF_DISPLAY_HOLD = 3, WF_DISPLAY_SHOWN = 4, WF_DISPLAY_GONE = 5, WF_DISPLAY_COUNT = 6 };
#define WF_SCANOUT_OFF (1ull << 32)    /* the monitor should get no signal */
#define WF_DISPLAYS 4u                 /* that a host with WF_CAP_DISPLAYS can have: as many as a card has heads */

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
#define WF_CAP_NVIDIA (1u << 15)       /* an Nvidia GA10x or GB20x card runs (windfall_nvidia.h). INFO out[0] is 0, so that clients for AMD's cards leave it alone. Buffers hold its commands, INFO out[3] is VRAM's GPU address */
#define WF_CAP_CHANNELS (1u << 17)     /* with WF_CAP_NVIDIA: PUSH */
#define WF_CAP_NVIDIA_BLACKWELL (1u << 18) /* with WF_CAP_NVIDIA: a GB20x card, whose shaders and launches differ */
#define WF_CAP_COPY_CHANNELS (1u << 19) /* with WF_CAP_CHANNELS: WF_PUSH_COPY */
#define WF_CAP_RESET (1u << 20)        /* RESET, and INFO out[9] */
#define WF_EXIT_REPLUGGED 75           /* a tool's exit status after REPLUG: worth another start once the card is back */
#define WF_CAP_GFX10_1 (1u << 21)      /* with WF_CAP_GFX10: a GFX10.1 card (RDNA1), whose shaders and display engine differ */
#define WF_CAP_DISPLAYS (1u << 22)     /* with WF_CAP_SCANOUT and DISPLAY: the host has a display for each of several monitors on the card */
#define WF_CAP_NAVI33 (1u << 23)       /* with WF_CAP_GFX11: Navi 33, whose SIMDs have a third fewer registers than Navi 32's */
#define WF_CAP_INTEL (1u << 24)        /* an Intel Battlemage card runs (windfall_intel.h). As with WF_CAP_NVIDIA, INFO out[0] is 0, and buffers hold its own commands */
#define WF_GLYPH_SIDE 128u             /* SCREEN */
#define WF_PUSH_MAX 128u               /* entries in one PUSH */
#define WF_PUSH_COPY 1u                /* PUSH in[0], WAIT in[2] */
/* 1 << 16 was MCLK_HIGH (pin the memory clock): kernels up to Dec 2026 may still set it, and nothing reads it */

#define WF_HANDOFF_GFX10_1 101u /* HANDOFF in[8] */
#define WF_HANDOFF_NAVI33 1102u /* the same */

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
#define WF_MAP_SOUND 4u         /* the card's HD Audio controller's registers, uncached, root only (HOST out[3]) */
#define WF_MAP_SOUND_MEMORY 5u  /* the memory for it, root only: cached if WF_CAP_COHERENT, else write-combined */
#define WF_MAP_HOSTALLOC 0x10u  /* + HOSTALLOC index: write-combined */
#define WF_MAP_CACHED 0x100u    /* with a host type: cacheable; on a non-coherent host the client cleans */

#endif
