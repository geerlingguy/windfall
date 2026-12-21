/*
 * SPDX-License-Identifier: MIT
 * Between an app's Metal device (MalumAppMetal.m) and its renderer process (rwa/malum_appd.c).
 * All memory is global IOSurfaces, the one kind of shared memory that app sandboxes allow. The app creates a control
 * surface and posts MA_HELLO; the daemon finds the surface by its size and magic and starts a renderer for it.
 * One request at a time: the app fills `data`, raises `req` and waits until `rep` has the same value.
 */
#ifndef MALUM_APP_PROTO_H
#define MALUM_APP_PROTO_H
#include <stdint.h>

#define MA_HELLO "org.malum.gpu.hello"
#define MA_READY "org.malum.gpu.ready" /* its state is 1 while the daemon runs */
#define MA_MAGIC 0x4d475041u
#define MA_VERSION 1u
#define MA_ROW 65536u      /* bytes per row of every surface we create */
#define MA_CTL_ROWS 1031u  /* an unusual height, to tell our control surface from others before mapping it */
#define MA_DATA 65536u     /* offset of the request and reply data */
#define MA_DATA_SIZE ((MA_CTL_ROWS - 1u) * MA_ROW)
#define MA_BUFS 31u
#define MA_TEXS 32u
#define MA_SMPS 16u

struct ma_ctl {
    uint32_t magic, version, pid, claimed;
    uint32_t req, rep; /* waited on with os_sync_wait_on_address */
    uint32_t len;      /* bytes of commands in data */
    uint32_t status;   /* 0 ok, else `err` says what went wrong first */
    uint32_t refused;  /* commands that failed */
    uint32_t out_len;  /* bytes of reply in data */
    uint32_t server;   /* the renderer's process ID */
    char err[1000];
};

/* every command starts on 8 bytes with this; len covers the whole command */
struct ma_cmd {
    uint32_t type, len;
};

enum {
    MA_ARENA = 1, MA_BUFFER, MA_TEXTURE, MA_VIEW, MA_SAMPLER, MA_DEPTH, MA_FREE,
    MA_COMPUTE_PIPE, MA_RENDER_PIPE, MA_STITCH,
    MA_BEGIN, /* a command buffer starts: memory behind linear textures may have changed */
    MA_DISPATCH, MA_PASS, MA_DRAW, MA_TEX_WRITE, MA_TEX_READ,
    MA_COPY_BB, MA_COPY_BT, MA_COPY_TB, MA_COPY_TT, MA_FILL, MA_MIPS,
    MA_END, /* write linear textures back to their memory */
};

/* IDs are the app's, unique over all kinds, never 0 */
struct ma_arena { struct ma_cmd h; uint32_t id, surface; uint64_t size; };
struct ma_buffer { struct ma_cmd h; uint32_t id, arena; uint64_t offset, size; };
struct ma_free { struct ma_cmd h; uint32_t id, pad; };
struct ma_texture {
    struct ma_cmd h;
    uint32_t id, format, type, w, height, depth, layers, levels, samples, usage;
    uint32_t mem, stride; /* a buffer ID: the texels live there, in rows of stride bytes */
    uint64_t offset;
};
struct ma_view { struct ma_cmd h; uint32_t id, of, format, level, levels, slice, slices, type; };
struct ma_sampler {
    struct ma_cmd h;
    uint32_t id, s, t, r, min, mag, mip, compare, aniso, normalized;
    float lod_min, lod_max;
};
struct ma_stencil { uint32_t compare, fail, depth_fail, pass, read_mask, write_mask; };
struct ma_depth { struct ma_cmd h; uint32_t id, compare, write, stencil; struct ma_stencil front, back; };

/* code: vs_len and fs_len bytes follow (a kernel is the vertex part), then `linked` struct ma_linked with their code */
struct ma_code { uint32_t vs_len, fs_len, linked, pad; char vs[128], fs[128]; };
struct ma_linked { uint32_t len, pad; char name[128]; };
struct ma_compute_pipe { struct ma_cmd h; uint32_t id, pad; struct ma_code code; };
struct ma_blend { uint32_t format, on, rgb_op, a_op, src_rgb, dst_rgb, src_a, dst_a, mask; };
struct ma_render_pipe {
    struct ma_cmd h;
    uint32_t id, colors, depth, stencil, samples, pad;
    struct ma_blend color[8];
    struct { uint32_t format, offset, buffer; } attr[31];
    struct { uint32_t stride, step, rate; } layout[31];
    struct ma_code code;
};
/* replies to a pipeline */
struct ma_pipe_info { uint32_t max_threads, width, tgmem, argbufs; };
/* len bytes of code follow; the reply is Metal's reflection record */
struct ma_stitch { struct ma_cmd h; uint32_t code_len, pad; char name[128]; };

struct ma_bind { uint32_t id, pad; uint64_t offset; };
struct ma_stage { struct ma_bind buf[MA_BUFS]; uint32_t tex[MA_TEXS]; uint32_t smp[MA_SMPS]; };
struct ma_dispatch {
    struct ma_cmd h;
    uint32_t pipe, indirect; /* a buffer ID with the group counts */
    uint64_t indirect_offset;
    uint32_t groups[3], size[3], threads[3], tgmem[8], imageblock, pad;
    struct ma_stage s;
};
struct ma_target { uint32_t tex, level, slice, clear; float color[4]; };
struct ma_pass {
    struct ma_cmd h;
    struct ma_target color[8];
    uint32_t depth, clear_depth, clear_stencil, stencil;
    float depth_value;
    uint32_t colors;
};
struct ma_draw {
    struct ma_cmd h;
    uint32_t pipe, depth_state, prim, start, count, instances, base_instance, index_type;
    int32_t base_vertex;
    uint32_t index, indirect, cull, winding, fill, depth_clamp, has_scissor, stencil_ref[2];
    float bias, slope, bias_clamp, viewport[6];
    uint32_t scissor[4];
    uint64_t index_offset, indirect_offset;
    struct ma_stage v, f;
};
/* data follows a write; a read answers with tightly packed rows of `stride` bytes */
struct ma_tex_io { struct ma_cmd h; uint32_t tex, level, slice, stride; uint32_t origin[3], size[3]; };
struct ma_copy {
    struct ma_cmd h;
    uint32_t src, dst, src_slice, src_level, dst_slice, dst_level;
    uint32_t src_origin[3], dst_origin[3], size[3], value;
    uint64_t src_offset, dst_offset, bytes, row, image;
};

#endif
