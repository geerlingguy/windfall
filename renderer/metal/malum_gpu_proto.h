/*
 * Project Malum -- wire protocol between the WindowServer Metal plug-in (RavynV3DMetal, arm64e, freestanding) and the
 * GPU daemon (malum_gpud, arm64, Mesa v3d + the HakiOS/DarwinTV Metal-over-Gallium library).
 *
 * The plug-in sends rendering commands to one daemon. PRESENT replies with the damaged rectangle written
 * into MG_FB in the drawable's pixel format and at the shared row stride MG_FB_STRIDE. The plug-in copies it
 * back into the drawable.
 *
 * Everything is little-endian and naturally aligned; every payload begins with its struct, then the byte runs the
 * struct's *_len fields announce, in the order of the fields.
 * SPDX-License-Identifier: MIT
 */
#ifndef MALUM_GPU_PROTO_H
#define MALUM_GPU_PROTO_H
#include <stdint.h>

#define MG_SOCK                                                                                              \
    "/private/tmp/malum-gpu.sock" /* unused: WindowServer's sandbox refuses unix-socket connects (EPERM) */
/* The transport: two FIFOs, which the sandbox treats as files. The daemon keeps MG_REQ open read-write (so a client's
 * non-blocking write open succeeds exactly when the daemon runs) and answers on MG_REP. Every client begins with MG_HELLO,
 * which resets the daemon's state. */
#define MG_REQ "/private/tmp/malum-gpu.req"
#define MG_REP "/private/tmp/malum-gpu.rep"
#define MG_FB "/private/tmp/malum-gpu.fb"
#define MG_READY "/private/tmp/malum-gpu.ready" /* there once the daemon reads requests; removed as it starts */
#if TARGET_ALTRA
#define MG_FB_STRIDE (4096u * 8u) /* bytes per row of the shared frame: a half-float 4K screen fits */
#else
#define MG_FB_STRIDE (4096u * 4u) /* bytes per row of the shared frame */
#endif
#define MG_FB_ROWS 2304u
#define MG_FB_SIZE ((size_t)MG_FB_STRIDE * MG_FB_ROWS)
#define MG_MAGIC 0x4d475055u /* 'MGPU' */
/* What each pipeline's shaders can read of each constant buffer (air.buffer_size), by label: the daemon fills it as it
 * makes pipelines, and the plug-in sends that many bytes of a bound buffer instead of its 4096-byte guess. 0: unknown.
 * Entries are found from mg_label_key and written key last. */
#define MG_SIZES "/private/tmp/malum-gpu.sizes"
#define MG_SIZES_N 4096u
struct mg_sizes_ent {
    uint64_t key;
    uint16_t vb[16], fb[16];
};
#define MG_SIZES_SIZE ((size_t)MG_SIZES_N * sizeof(struct mg_sizes_ent))
static inline uint64_t mg_label_key(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull; /* FNV-1a of what fits in mg_draw's label */
    for (unsigned n = 0; *s && n < 159; n++) h = (h ^ (uint8_t)*s++) * 0x100000001b3ull;
    return h | 1;
}

enum {
    MG_HELLO = 1, /* empty for legacy clients or uint32_t feature mask; accepted bits in mg_reply.draws */
    MG_PASS = 2,  /* a render pass begins on a target */
    MG_TEX = 3,   /* texture contents (new or changed) */
    MG_DRAW = 4,
    MG_PRESENT = 5, /* finish the queued work, answer with the damage rectangle */
    MG_REPLY = 6,
    MG_TEX_RELEASE = 7, /* uint64_t texture ID, when MG_CAP_TEX_RELEASE was accepted */
#if TARGET_ALTRA
    /* text, before the first draw with a pipeline: "stage v NAME BASE", its constants as their Metal object describes them,
     * the same for "stage f", then "label LABEL" and the fixed state as malum_dump_pso() writes it */
    MG_PIPE = 8, /* also a kernel: "stage k NAME BASE" and its constants, nothing else */
    MG_COMPUTE = 9,
    MG_COPY = 10, /* pixels between two textures that are here */
    MG_MIPS = 11, /* uint64_t texture ID: its smaller levels from its largest; older renderers ignore it */
#endif
};

#define MG_CAP_TEX_RELEASE (1u << 0)
#define MG_CAP_SAME (1u << 1) /* draws may carry MG_SAME lengths */
#define MG_CAP_RING (1u << 2) /* requests after HELLO go through MG_RING; the FIFO then only says the client has gone */

/* MG_RING: a shared byte ring for requests. XNU's FIFO holds 8 KB, so a frame of 1.3 MB took ~160 sleeps and wakes.
 * Each side sleeps on its *_seq word only when the ring is empty (reader) or full (writer), and says so in *_wait. */
#define MG_RING "/private/tmp/malum-gpu.ring"
#define MG_RING_DATA (32u << 20)
struct mg_ring {
    uint64_t head, tail; /* bytes ever written, ever read */
    uint32_t rd_wait, rd_seq, wr_wait, wr_seq;
};
#define MG_RING_HDR 4096u
#define MG_RING_SIZE ((size_t)MG_RING_HDR + MG_RING_DATA)

struct mg_hdr {
    uint32_t magic, type, len, seq;
};

struct mg_pass {
    uint64_t id;
    uint32_t w, h, fmt, pitch;
    uint32_t load; /* MTLLoadAction: 0 dont care, 1 load, 2 clear */
    float clear[4];
    uint32_t
        init_len; /* bytes of initial contents that follow: only when the daemon has no such target and load == 1 */
    uint32_t pad;
};

struct mg_tex {
    uint64_t id;
    uint32_t w, h, fmt, pitch;
    uint32_t sw; /* MTLTextureSwizzleChannels, 0 for none */
    uint32_t len;
    uint32_t pad;
};

struct mg_draw {
    char label[160];
    uint32_t prim, start, count, indexed, itype, inst;
    int32_t base_vertex;
    uint32_t has_vp, has_sc;
    float vp[6];
    uint32_t sc[4];
    uint32_t vb_len[16], fb_len[16]; /* bytes of each bound buffer, from its bound offset; 0: nothing bound */
    uint32_t ft_kind[32]; /* 0 none, 1 a render target the daemon has, 2 a texture sent with MG_TEX */
    uint64_t ft_id[32];
    uint64_t rt_id; /* the render target the draw is for */
    uint32_t ib_len;
    uint32_t pad;
#if TARGET_ALTRA
    uint32_t fs_state[16]; /* MG_SAMPLER() of each fragment sampler; 0: nothing bound */
#endif
};
#if TARGET_ALTRA
#define MG_SAMPLER(s, t, r, min, mag, mip, norm)                                                             \
    (1u << 31 | (uint32_t)((s) & 15) | (uint32_t)((t) & 15) << 4 | (uint32_t)((r) & 15) << 8 |               \
     (uint32_t)((min) & 1) << 12 | (uint32_t)((mag) & 1) << 13 | (uint32_t)((mip) & 3) << 14 | (uint32_t)!!(norm) << 16)
#define MG_TABLE_MAX 131072u /* the largest constant table a shader declares: QuartzCore's generic shader, buffer 7 */
#define MG_TEX_MAX (200u << 20) /* a 5K half-float wallpaper is 113 MiB */
#endif

#if TARGET_ALTRA
/* One mip level of a texture is a texture of its own: its ID is the texture's, a multiple of 16, plus the level.
 * mg_pass.pad is the number of levels of the target; 0 means 1. */
#define MG_LEVELS 15u
/* With MG_CAP_SAME, a draw's vb_len or fb_len with this bit: the same bytes as the last draw sent for that slot (of up to MG_SAME_MAX
 * bytes), and none follow. Both ends keep each slot's last bytes and forget them at MG_HELLO. */
#define MG_SAME 0x80000000u
#define MG_SAME_MAX 4096u
struct mg_compute {
    char name[96];
    uint32_t groups[3], size[3];
    uint32_t threads[3]; /* of dispatchThreads:, else 0 */
    uint32_t tgmem[8];   /* threadgroup memory lengths */
    uint32_t buf_len[16];
    uint32_t smp[16]; /* MG_SAMPLER() */
    uint32_t imageblock; /* width | height << 16; 0: one pixel per thread */
    uint64_t tex[16];
};
struct mg_copy {
    uint64_t src, dst;
    uint32_t sx, sy, dx, dy, w, h;
};
#endif

struct mg_present {
    uint64_t id;
    uint32_t w, h;         /* of the target */
    uint32_t x, y, dw, dh; /* rectangle wanted; dw == 0: all of it */
#if TARGET_ALTRA
    uint32_t slot; /* 1 + which of WindowServer's two display framebuffers this is, 0 for neither */
    uint32_t surface; /* its IOSurface ID, which its swap names (0 in recordings from before it: it was padding) */
#endif
};

struct mg_reply {
    uint32_t status;     /* 0 ok */
    uint32_t x, y, w, h; /* what was written to MG_FB */
    uint32_t draws, drawn, refused;
#if TARGET_ALTRA
    uint32_t slot; /* 1 + the RX 460 scanout buffer that now holds this framebuffer's frame, 0 for none */
#endif
};

#endif
