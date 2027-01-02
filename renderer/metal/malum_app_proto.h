/*
 * SPDX-License-Identifier: MIT
 * Between an app's Metal device (MalumAppMetal.m) and its renderer process (rwa/malum_appd.c).
 * All memory is global IOSurfaces, the one kind of shared memory that app sandboxes allow. The app creates a control
 * surface and posts MA_HELLO; the daemon finds the surface by its size and magic and starts a renderer for it.
 * One request at a time: the app fills `data`, raises `req` and waits until `rep` has the same value.
 * Where ma_begin allows it, that answer may come before the card is done: `later` is then a number, and once `came` has
 * reached it, what the command buffer wrote is in the app's memory. The numbers come in order.
 */
#ifndef MALUM_APP_PROTO_H
#define MALUM_APP_PROTO_H
#include <stddef.h>
#include <stdint.h>

#define MA_HELLO "org.malum.gpu.hello"
#define MA_READY "org.malum.gpu.ready" /* its state is 1 while the daemon runs */
#define MA_MAGIC 0x4d475041u
#define MA_VERSION 14u
#define MA_ROW 65536u      /* bytes per row of every surface we create */
#define MA_CTL_ROWS 1031u  /* an unusual height, to tell our control surface from others before mapping it */
#define MA_DATA 65536u     /* offset of the request and reply data */
#define MA_DATA_SIZE ((MA_CTL_ROWS - 1u) * MA_ROW)
#define MA_BUFS 31u
#define MA_TEXS 32u /* in each draw; the others, of Metal's 128, come by MA_FAR_TEXTURE */
#define MA_ALL_TEXS 128u
#define MA_FARS 64u
#define MA_SMPS 16u
#define MA_NO_RENDERER 3u

struct ma_ctl {
    uint32_t magic, version, pid;
    uint32_t claimed;  /* by the app daemon: 1, and 0 again if the renderer ended before it was ready; by the renderer: 2 once
                        * it is ready, MA_NO_RENDERER if it can't start; by the app: MA_NO_RENDERER once it waits no longer */
    uint32_t req, rep; /* waited on with os_sync_wait_on_address */
    uint32_t len;      /* bytes of commands in data */
    uint32_t status;   /* 0 ok, else `err` says what went wrong first */
    uint32_t refused;  /* commands that failed */
    uint32_t out_len;  /* bytes of reply in data */
    uint32_t server;   /* the renderer's process ID */
    uint32_t frames;   /* 1: the desktop takes frames from VRAM, so a present sends MA_SHOW */
    uint32_t commits;  /* command buffers that the app has committed */
    char err[1000];
    uint32_t later;    /* in the reply: 0, or the number to wait for in `came` */
    uint32_t came;     /* waited on, too */
    uint32_t bad[8];   /* a number that went wrong, at itself modulo 8; bad_err has the last one's reason */
    char bad_err[300];
    uint32_t card;     /* set before `claimed` is 2: the renderer draws on a card, not on llvmpipe */
    uint32_t nexts;    /* so is this: it takes MA_DRAW_NEXT */
};

/* every command starts on 8 bytes with this; len covers the whole command */
struct ma_cmd {
    uint32_t type, len;
};
struct ma_begin {
    struct ma_cmd cmd;
    uint32_t commit; /* what ma_ctl.commits was once the app committed it; 0: not a command buffer of the app's */
    uint32_t waited; /* for an event that came after the app may have written more */
    uint32_t later;  /* ma_ctl.later may be used */
    uint32_t why;    /* ... or not: 1 for a part of a command buffer, 2 for one that shows a frame, 3 for one that wrote memory of the app's own */
};

enum {
    MA_ARENA = 1, MA_BUFFER, MA_TEXTURE, MA_VIEW, MA_SAMPLER, MA_DEPTH, MA_FREE,
    MA_COMPUTE_PIPE, MA_RENDER_PIPE, MA_STITCH,
    MA_BEGIN, /* a command buffer starts: memory behind linear textures may have changed */
    MA_DISPATCH, MA_PASS, MA_DRAW, MA_TEX_WRITE, MA_TEX_READ,
    MA_COPY_BB, MA_COPY_BT, MA_COPY_TB, MA_COPY_TT, MA_FILL, MA_MIPS,
    MA_END, /* write linear textures back to their memory */
    MA_ARGS,    /* a function's argument buffer: the reply is struct ma_args_info */
    MA_ENCODE,  /* one member of an argument buffer */
    MA_USE,     /* a resource that the next draws or dispatches reach through an argument buffer */
    MA_VISIBLE, /* count the samples that the next draws leave visible */
    MA_SWIZZLE, /* what shaders read from a texture or view, sent right after it */
    MA_TILE_PIPE, /* a tile function's pipeline: the reply is a compute pipeline's */
    MA_TILE,    /* dispatch one over the tiles of the current pass */
    MA_RAYS,       /* an acceleration structure, empty: bound, used and freed like a buffer */
    MA_RAYS_BUILD, /* ... built, or built again */
    MA_RAYS_COPY,
    MA_RAYS_SIZE,  /* the bytes it needs, into a buffer */
    MA_REFLECT, /* a function's arguments: a struct ma_args without its index; the reply is struct ma_reflected */
    MA_PATCHES, /* draw patches */
    MA_EXECUTE, /* the commands of an indirect command buffer */
    MA_MESH_PIPE, /* a mesh pipeline: the reply is a compute pipeline's, for the object and the mesh function */
    MA_MESHES,  /* draw with one */
    MA_VIEWPORTS, /* the viewports and scissors after the first, for the pass's next draws */
    MA_RATES,   /* the pass's rasterization rate map, right after MA_PASS */
    MA_FAR_TEXTURE, /* a texture past the first MA_TEXS */
    MA_RESOLVE, /* a depth or stencil of several samples into textures of one */
    MA_SHOW,    /* the app presents this texture: struct ma_show; the reply is struct ma_shown */
    MA_MAPPED,  /* struct ma_mapped */
    MA_BARRIER, /* a barrier in a pass: the next draws see what the earlier ones wrote */
    MA_BRING,   /* struct ma_bring */
    MA_CRASH,   /* for tests: the renderer ends here, without a crash report */
    MA_DRAW_NEXT, /* struct ma_draw_next */
    MA_LAST = MA_DRAW_NEXT,
};
#define MA_NO_TEXTURE "a texture that could not be made" /* in the reason why work was refused */

/* IDs are the app's, unique over all kinds, never 0 */
struct ma_arena { struct ma_cmd h; uint32_t id, surface; uint64_t size; };
struct ma_buffer { struct ma_cmd h; uint32_t id, arena; uint64_t offset, size; uint32_t hidden, pad; }; /* hidden: private storage, which the app never reads or writes */
struct ma_free { struct ma_cmd h; uint32_t id, pad; };
/* whether the app has asked where a shared buffer's memory is. Until then it is hidden too; then what the card wrote comes back */
struct ma_mapped { struct ma_cmd h; uint32_t id, mapped; };
/* Sent before MA_END, only by an app that asks for it (WINDFALL_DIRECT), or while ma_ctl.frames is set. With MA_SHOW_KEEP, for an app that presents after
 * the command buffer that draws, the texels of the next frames stay on the card until their own MA_SHOW: MA_SHOWN_KEEPS in
 * the reply. MA_SHOW_BACK only brings them back. */
enum { MA_SHOW_NOW, MA_SHOW_KEEP, MA_SHOW_BACK, MA_SHOW_HOLD }; /* how. MA_SHOW_HOLD shows nothing: this command buffer's texels
 * stay on the card until MA_BRING, if the reply is MA_SHOWN_KEEPS */
enum { MA_SHOWN = 1 /* on the card's monitor or its way to the desktop from VRAM, and the app's memory has older texels */, MA_SHOWN_KEEPS = 2 };
struct ma_show { struct ma_cmd h; uint32_t tex, how; };
/* these rows of a held texture to the app's memory; with the last ones it isn't held any more */
struct ma_bring { struct ma_cmd h; uint32_t tex, row, rows; };
struct ma_shown { uint32_t how, pitch; uint64_t at; }; /* at: the frame for the desktop (malum_frame.h), or 0 */
struct ma_texture {
    struct ma_cmd h;
    uint32_t id, format, type, w, height, depth, layers, levels, samples, usage;
    uint32_t mem, stride; /* a buffer ID: the texels live there, in rows of stride bytes */
    uint64_t offset;
    uint32_t matrix, full, stride2, pad; /* a second plane, of chroma or alpha: 0 BT.601, 1 BT.709, 2 BT.2020; luma from 0 */
    uint64_t offset2;
};
struct ma_view { struct ma_cmd h; uint32_t id, of, format, level, levels, slice, slices, type; };
#define MA_PLAIN 0x05040302u /* red, green, blue, alpha */
struct ma_swizzle { struct ma_cmd h; uint32_t id, swizzle; }; /* MTLTextureSwizzleChannels, red in the low byte */
struct ma_sampler {
    struct ma_cmd h;
    uint32_t id, s, t, r, min, mag, mip, compare, aniso, normalized;
    float lod_min, lod_max;
    uint32_t border; /* MTLSamplerBorderColor */
};
struct ma_stencil { uint32_t compare, fail, depth_fail, pass, read_mask, write_mask; };
struct ma_depth { struct ma_cmd h; uint32_t id, compare, write, stencil; struct ma_stencil front, back; };

/* code: vs_len and fs_len bytes follow (a kernel is the vertex part), then `linked` struct ma_linked with their code.
 * depth: maxCallStackDepth */
struct ma_code { uint32_t vs_len, fs_len, linked, depth; char vs[128], fs[128]; };
#define MA_COMMANDS 0x80000000u /* in depth: the pipeline may be in an indirect command buffer */
struct ma_linked { uint32_t len, pad; char name[128]; };
/* a compute pipeline's stageInputDescriptor, in Metal's numbers; a format of 0 is an attribute it does not describe */
struct ma_stage_in {
    struct { uint32_t format, offset, buffer; } attr[31];
    struct { uint32_t stride, step, rate; } layout[31];
    uint32_t index_buffer, index_type;
};
struct ma_compute_pipe { struct ma_cmd h; uint32_t id, staged; struct ma_stage_in in; struct ma_code code; };
struct ma_tile_pipe { struct ma_cmd h; uint32_t id, pad, format[8]; struct ma_code code; }; /* format: the color attachments' */
struct ma_blend { uint32_t format, on, rgb_op, a_op, src_rgb, dst_rgb, src_a, dst_a, mask; };
/* What Apple's OpenGL layer sets in a pipeline's descriptor through private API; all 0 without any. dropped: the complement of
 * the sample mask; alpha_test: 1 + MTLCompareFunction; logic: 1 + Apple's number of the operation; clamps: samplers whose
 * comparisons clamp the reference, the shader's own at bit 31; covers: 1 with `coverage`, 2 alpha to coverage, 4 alpha to
 * one; kind: 1 without rasterization, 2 in OpenGL mode */
struct ma_legacy { uint32_t dropped, alpha_test, logic, covers; float coverage; uint32_t clamps, kind, topology; }; /* topology: 1 + the class */
struct ma_render_pipe {
    struct ma_cmd h;
    uint32_t id, colors, depth, stencil, samples, tess; /* tess: MA_TESS */
    struct ma_blend color[8];
    struct { uint32_t format, offset, buffer; } attr[31];
    struct { uint32_t stride, step, rate; } layout[31];
    struct ma_legacy legacy;
    struct ma_code code;
};
/* A mesh pipeline: object_bytes of code follow, the object function's or none, padded to 8, and then what follows a
 * struct ma_render_pipe, with the mesh function in the vertex function's place. raster: 0 for a pipeline that only runs. */
struct ma_mesh_pipe { struct ma_cmd h; uint32_t raster, object_bytes; struct ma_code object; struct ma_render_pipe r; };
/* replies to a pipeline: one, or a mesh pipeline's two, the object and the mesh function's */
struct ma_pipe_info { uint32_t max_threads, width, tgmem, argbufs, stated; }; /* stated: the most threads the source allows, or 0 */
static inline uint32_t ma_pipe_reply(uint32_t type) { return (type == MA_MESH_PIPE ? 2 : 1) * (uint32_t)sizeof(struct ma_pipe_info); }
/* len bytes of code follow; the reply is Metal's reflection record */
struct ma_stitch { struct ma_cmd h; uint32_t code_len, pad; char name[128]; };

/* argument buffers: code_len bytes of code follow. The renderer remembers what was encoded at each offset of a buffer and
 * never reads handles from its memory */
struct ma_args { struct ma_cmd h; uint32_t code_len, index; char name[128]; };
struct ma_member { uint32_t id, kind, offset, size; }; /* kind: 0 buffer, 1 texture, 2 sampler, 3 a value, at offset */
#define MA_MEMBERS 64u
struct ma_args_info { uint32_t length, alignment, count, pad; struct ma_member member[MA_MEMBERS]; };
/* what a pipeline's reflection says: `nodes` nodes and `names` bytes of names follow. Node 0 is empty, and its `next` is
 * the first argument. This is air_reflect's format, in radeonsi/air-reflection.patch */
struct ma_reflected { uint32_t nodes, names; };
struct ma_node {
    uint32_t next, child; /* the next argument or member; the first member, or an array's or pointer's element */
    uint32_t name, type;  /* an offset into the names; MTLDataType */
    uint32_t kind, index, offset, access, used; /* kind: MTLBindingType, or 0xffff for a vertex attribute */
    uint32_t count, stride, index_stride, size, align, argument_buffer; /* for a pointer, of what it points to */
    uint32_t texture_type, texture_data, depth;
};
struct ma_encode { struct ma_cmd h; uint32_t into, member, kind, id; uint64_t at, offset; }; /* at: in the argument buffer */
struct ma_use { struct ma_cmd h; uint32_t id, write; };
struct ma_viewports { struct ma_cmd h; uint32_t viewports, scissors; float viewport[15][6]; uint32_t scissor[15][4]; };
/* A run of pixels on one axis of the screen, and the texels it covers. across + down runs follow the command: every draw is
 * done once for each pair, with the viewports and scissors that take the screen there. */
struct ma_run { uint32_t screen, physical, pixels, texels; };
struct ma_rates { struct ma_cmd h; uint32_t across, down; };
#define MA_RUNS 512u
/* buffer 0 ends the count, as do a new pass and the command buffer's end; the result is 64 bits at offset */
/* a depth's or stencil's resolve; depth and stencil: the textures it goes to, or 0. filter: MTLMultisampleDepthResolveFilter */
struct ma_resolve { struct ma_cmd h; uint32_t from, slice, level, depth, depth_slice, depth_level, stencil, stencil_slice, stencil_level, filter, by_depth, pad; };
enum { MA_VISIBLE_ANY = 1, MA_VISIBLE_ADDS = 2 }; /* how: only whether there are any; to what the word holds */
struct ma_visible { struct ma_cmd h; uint32_t buffer, how; uint64_t offset; };

struct ma_bind { uint32_t id, stride; uint64_t offset; }; /* stride: one more than the attribute stride given with it, or 0 */
struct ma_stage { struct ma_bind buf[MA_BUFS]; uint32_t tex[MA_TEXS]; uint32_t smp[MA_SMPS]; uint32_t far, pad; };
/* sets texture `index` of set `set`, 1 to MA_FARS, for the draws and dispatches after it whose stage has that set as `far` */
struct ma_far_texture { struct ma_cmd h; uint32_t set, first, index, id; }; /* first: the set is emptied before */
struct ma_dispatch {
    struct ma_cmd h;
    uint32_t pipe, indirect; /* a buffer ID with the group counts */
    uint64_t indirect_offset;
    uint32_t groups[3], size[3], threads[3], tgmem[8], imageblock;
    uint32_t region_buffer;  /* a buffer ID with the stage-in region at region_offset, or 0 */
    uint32_t region[6]; /* the stage-in region: its origin's x and y, its width and height, its origin's z, its depth */
    uint64_t region_offset;
    struct ma_stage s;
};
struct ma_tile {
    struct ma_cmd h;
    uint32_t pipe, pad, tile[2], threads[2], tgmem[8]; /* a tile's pixels and threads */
    struct ma_stage s;
};
/* Acceleration structures. The renderer has their memory, whatever sizes the app was told. */
struct ma_rays { struct ma_cmd h; uint32_t id, pad; };
enum { MA_RAYS_GEOMETRIES, MA_RAYS_INSTANCES };
struct ma_rays_build {
    struct ma_cmd h;
    uint32_t id, kind;
    uint32_t count; /* geometries: a struct ma_rays_geometry each follows; or primitive structures: their IDs follow */
    /* the instances: descriptors of a type in Metal's numbers, `stride` bytes apart */
    uint32_t instances, type, stride, buffer, pad;
    uint64_t offset;
};
struct ma_rays_geometry {
    uint32_t boxes, opaque, count, format, stride; /* format: of the vertices, MTLAttributeFormat */
    uint32_t index_wide, data_stride, data_size;
    struct ma_bind vertices, indices, transform, data; /* vertices, or the boxes; the rest may be buffer 0 */
    uint32_t table_offset, pad;                        /* of its intersection functions */
};
struct ma_rays_copy { struct ma_cmd h; uint32_t src, dst; };
/* without the primitive structures that one of instances has copies of */
struct ma_rays_size { struct ma_cmd h; uint32_t id, buffer; uint64_t offset; uint32_t wide, pad; }; /* 64 bits, not 32 */
/* the most that MA_RAYS_SIZE says: a header, and a node and a primitive or an instance each (air_rays.h) */
static inline uint64_t ma_rays_most(uint64_t primitives, uint64_t data, uint64_t instances) {
    const uint64_t nodes = primitives + instances;
    return (64 + 64 * (nodes > 1 ? nodes : 2) + 48 * primitives + 128 * instances + data + 511) & ~255ull;
}
struct ma_target { uint32_t tex, level, slice, clear; float color[4]; };
struct ma_pass {
    struct ma_cmd h;
    struct ma_target color[8];
    uint32_t depth, clear_depth, clear_stencil, stencil;
    float depth_value;
    uint32_t colors;
    uint32_t depth_level, depth_slice, width, height; /* width, height: the size of a pass without attachments */
    uint32_t stencil_tex, stencil_level, stencil_slice, layers; /* a stencil texture beside `depth`; `stencil` is the clear value */
    uint32_t fresh; /* bits: the whole of that color target may hold anything before the pass (MTLLoadActionDontCare) */
};
#define MA_PASS_LEAST offsetof(struct ma_pass, fresh) /* what a plug-in from before that sends */
struct ma_draw {
    struct ma_cmd h;
    uint32_t pipe, depth_state, prim, start, count, instances, base_instance, index_type;
    int32_t base_vertex;
    uint32_t index, indirect, cull, winding, fill, depth_clamp, has_scissor, stencil_ref[2];
    float bias, slope, bias_clamp, viewport[6];
    uint32_t scissor[4];
    uint64_t index_offset, indirect_offset;
    struct ma_stage v, f;
    float blend[4]; /* at the end: a plug-in from before it sends a shorter message */
    /* Apple's OpenGL layer's own. restart: 1 lists restart too, 2 not even strips; restart_index: 1 + the index, or 0 for all ones */
    float line_width, alpha_reference;
    uint32_t restart, restart_index, provoking_last, opengl; /* opengl: the pass is in OpenGL mode */
};
#define MA_DRAW_LEAST offsetof(struct ma_draw, blend)
/* A draw as what it has other than the one before it, which came in the same pass: most change a few offsets of these
 * 1584 bytes, and each draw is copied three times on its way. A bit for each 8 bytes of struct ma_draw, and those that changed */
enum { MA_DRAW_WORDS = sizeof(struct ma_draw) / 8 };
struct ma_draw_next { struct ma_cmd h; uint64_t changed[4], word[]; };
typedef uint64_t ma_draw_word __attribute__((may_alias));
#define MA_DRAW_NEXT_MOST (sizeof(struct ma_draw_next) + sizeof(struct ma_draw))
_Static_assert(sizeof(struct ma_draw) % 8 == 0 && MA_DRAW_WORDS <= 256, "struct ma_draw_next");
/* to has room for MA_DRAW_NEXT_MOST bytes, and was becomes now; the bytes of the command */
static inline uint32_t ma_draw_less(struct ma_draw_next *to, struct ma_draw *was, const struct ma_draw *now) {
    ma_draw_word *a = (ma_draw_word *)was;
    const ma_draw_word *b = (const ma_draw_word *)now;
    uint32_t n = 0;
    for (unsigned i = 0; i < 4; i++) to->changed[i] = 0;
    for (unsigned i = 1; i < MA_DRAW_WORDS; i++) /* not the header */
        if (a[i] != b[i]) to->changed[i / 64] |= 1ull << i % 64, to->word[n++] = a[i] = b[i];
    to->h = (struct ma_cmd){MA_DRAW_NEXT, (uint32_t)(sizeof *to + n * 8)};
    return to->h.len;
}
/* d, the draw before, becomes this one: 0, or -1 where the command is cut off or damaged */
static inline int ma_draw_more(struct ma_draw *d, const struct ma_draw_next *m) {
    ma_draw_word *a = (ma_draw_word *)d;
    if (m->h.len < sizeof *m) return -1;
    const size_t room = (m->h.len - sizeof *m) / 8;
    size_t n = 0;
    for (unsigned k = 0; k < 4; k++)
        for (uint64_t left = m->changed[k]; left; left &= left - 1) {
            const unsigned i = k * 64 + (unsigned)__builtin_ctzll(left);
            if (!i || i >= MA_DRAW_WORDS || n == room) return -1;
            a[i] = m->word[n++];
        }
    return 0;
}
/* A draw of patches. In d the index buffer holds the control points' indices, the indirect buffer patch counts; prim, start and
 * count say nothing. The settings are the pipeline's, in Metal's numbers. */
struct ma_patches {
    struct ma_draw d;
    uint32_t points, start, count; /* control points of a patch, patches */
    uint32_t patch_index, factors; /* buffers: patch numbers or 0, half-float factors */
    uint32_t step, partition, winding, most;
    float scale;
    uint64_t patch_offset, factor_offset, instance_stride;
};
/* A draw of meshes: v is the mesh function's stage, prim, start, count and the indices say nothing, and the indirect buffer
 * holds the grid. The grid is of threadgroups or with `threads` of threads, the object function's if there is one. */
struct ma_meshes {
    struct ma_draw d;
    uint32_t grid[3], threads, object_size[3], mesh_size[3], tgmem[8], pad[2]; /* tgmem: the object function's */
    struct ma_stage object;
};
/* the same settings for draws of patches out of an indirect command buffer. step: MTLTessellationFactorStepFunction; partition;
 * winding; wide: 32-bit control point indices; most: the largest factor */
#define MA_TESS(step, partition, winding, wide, most) ((step) | (partition) << 2 | (winding) << 4 | (wide) << 5 | (most) << 8)

/* An indirect command buffer is a buffer: this, then `count` commands of `stride` bytes. The app writes them, and so do its
 * shaders (radeonsi/air-commands.patch, the same words in nir_air.h). Zeros are a command that does nothing. */
struct ma_commands { uint32_t count, stride, buffers[2], inherit, objects, pad[2]; }; /* buffers: the vertex, mesh or kernel ones, the
                                                                               * fragment ones; objects: the object ones */
enum { MA_INHERIT_BUFFERS = 1, MA_INHERIT_PIPELINE = 2 };
struct ma_pointer { uint32_t id, offset[2], stride; }; /* a buffer; stride as in ma_bind */
enum { MA_NOTHING, MA_THREADGROUPS, MA_THREADS, MA_PRIMITIVES, MA_INDEXED, MA_PATCH, MA_INDEXED_PATCH, MA_MESH_THREADGROUPS, MA_MESH_THREADS };
struct ma_command {
    uint32_t kind, pipe, barrier, imageblock; /* imageblock: its width, and its height in the high half */
    union {
        struct { uint32_t grid[3], size[3]; } dispatch;
        struct { uint32_t grid[3], object_size[3], mesh_size[3]; } mesh;
        /* a draw of patches has its control points per patch, a factor stride and a factor scale in place of prim, base_vertex
         * and wide */
        struct { uint32_t prim, start, count, instances, base_instance, base_vertex, wide; } draw;
        uint32_t words[12];
    };
    struct ma_pointer indices, patch_indices, factors;
    uint32_t tgmem[8], region[6], pad[2];
    struct ma_pointer buf[];
};
/* the rest of what a command needs, and what it inherits, is as in a draw or dispatch of the encoder */
struct ma_execute {
    struct ma_cmd h;
    uint32_t commands, compute, start, count;
    uint32_t range, pad; /* a buffer ID with start and count, or 0 */
    uint64_t range_offset;
    union { struct ma_dispatch dispatch; struct ma_patches patches; };
    struct ma_stage object, mesh; /* for commands that draw meshes */
    uint32_t tgmem[8];
};
/* A compressed format's blocks, from Metal's pixel format numbers; false for every other format. The sizes are those of the
 * Khronos Data Format Specification. */
struct ma_block { uint32_t w, h, bytes; };
static inline int ma_compressed(uint32_t format, struct ma_block *b) {
    static const uint8_t astc[15][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {0, 0}, {8, 5}, {8, 6},
                                        {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    *b = (struct ma_block){4, 4, 16};
    switch (format) {
    case 130: case 131: case 140: case 141:                     /* BC1, BC4 */
    case 162: case 163: case 166: case 167:                     /* PVRTC, 4 bits */
    case 170: case 172: case 180: case 181: case 182: case 183: /* EAC R11, ETC2 RGB8 and RGB8A1 */
        b->bytes = 8;
        return 1;
    case 160: case 161: case 164: case 165: /* PVRTC, 2 bits */
        b->w = b->bytes = 8;
        return 1;
    case 132: case 133: case 134: case 135: case 142: case 143: case 150: case 151: case 152: case 153: /* BC2, 3, 5, 6H, 7 */
    case 174: case 176: case 178: case 179: /* EAC RG11 and RGBA8 */
        return 1;
    }
    for (uint32_t first = 186; first <= 222; first += 18) /* ASTC: sRGB, LDR, HDR */
        if (format >= first && format < first + 15 && astc[format - first][0]) {
            b->w = astc[format - first][0], b->h = astc[format - first][1];
            return 1;
        }
    return 0;
}

/* data follows a write; a read answers with tightly packed rows of `stride` bytes. origin and size are in texels, a row of
 * a compressed format is a row of blocks */
struct ma_tex_io { struct ma_cmd h; uint32_t tex, level, slice, stride; uint32_t origin[3], size[3]; };
struct ma_copy {
    struct ma_cmd h;
    uint32_t src, dst, src_slice, src_level, dst_slice, dst_level;
    uint32_t src_origin[3], dst_origin[3], size[3];
    uint32_t value; /* a fill's byte; between a buffer and a texture, MTLBlitOption's 1 for the depth only and 2 for the stencil only */
    uint64_t src_offset, dst_offset, bytes, row, image;
};

#endif
