/* v3d71_hw_engine.h — Native Hardware Broadcom VideoCore VII (V3D 7.1.7)
 * 3D + 2D + Liquid Glass + Z-Buffer + Alpha-Blend CLE Engine for macOS 27 Metal.
 *
 * Uses Mesa's bit-exact V3D 7.1.7 packet encoder (`v3d_packet_v71_pack.h`) and
 * Mesa-compiled 16-QPU SIMD16 shaders (`v3d71_shaders_gen.h`) submitted via
 * IOAccelV3DUserClient Selector 11 (SUBMIT_CL_BATCH) & Selector 8 (IMPORT_IOSURFACE).
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Configure Mesa v3d_packet_v71_pack.h for direct 32-bit V3D GPU VAs */
#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
static inline void __gen_emit_reloc(void *data, const uint32_t *reloc) { (void)data; (void)reloc; }

#include "v3d_packet_v71_pack.h"
#include "v3d71_shaders_gen.h"

/* Ensure math helpers are available */
#ifndef RAVYN_V3D_HW_PACK_MACRO
#define RAVYN_V3D_HW_PACK_MACRO 1
#define V3D_EMIT(buf, pkt, name)                                               \
    for (struct V3D71_##pkt name = { V3D71_##pkt##_header },                   \
         *_once = &name; _once;                                                \
         V3D71_##pkt##_pack(NULL, (buf)->cur, &name),                          \
         (buf)->cur += V3D71_##pkt##_length, _once = NULL)
#endif

typedef struct {
    uint32_t handle;
    uint32_t gpuVa;
    uint64_t size;
    uint8_t *cpu;
} RavynHwBo;

typedef struct {
    uint8_t *base;
    uint8_t *cur;
    uint32_t gpuBase;
    uint32_t cap;
} RavynClStream;

/* Packed 2D vertex: 32 bytes (pos_ndc.xy, uv.xy, color.rgba) */
typedef struct {
    float x, y;
    float u, v;
    float r, g, b, a;
} RavynHw2DVert;

/* Packed 3D vertex: 48 bytes (pos.xyz, normal.xyz, color.rgba, uv.xy) */
typedef struct {
    float px, py, pz;
    float nx, ny, nz;
    float r, g, b, a;
    float u, v;
} RavynHw3DVert;

/* Packed 3D UBO 0: 176 bytes (44 dwords, matches gen_v3d71_shaders.cpp) */
typedef struct {
    float mvp[16];
    float model[16];
    float lightDir[4];   /* xyz = norm light dir, w = ambient */
    float camPos[4];     /* xyz = eye pos, w = specStrength */
    uint32_t texW;
    uint32_t texH;
    uint32_t texPitchU32;
    uint32_t texFlags;
} RavynHw3DUbo;

/* Packed 2D UBO 0: 48 bytes (12 dwords) */
typedef struct {
    uint32_t w;
    uint32_t h;
    uint32_t pitchU32;
    union {
        float    radiusPx;
        uint32_t flags;
    };
    union {
        float    tint[4];
        struct {
            uint32_t pitch1Bytes;
            uint32_t reserved[3];
        };
    };
    float    extra[4];
} RavynHw2DUbo;

/* Kernel ABI for Selector 11 (SUBMIT_CL_BATCH) */
typedef struct {
    uint32_t bcl_start;
    uint32_t bcl_end;
    uint32_t rcl_start;
    uint32_t rcl_end;
    uint32_t qma;
    uint32_t qms;
    uint32_t qts;
    uint32_t pre_sync_count;
    uint32_t post_sync_count;
    uint32_t pre_sync_handles[32];
    uint32_t post_sync_handles[4];
} RavynClBatchReq;

/* Kernel ABI for Selector 4 (SUBMIT_TFU) */
typedef struct {
    uint32_t icfg;
    uint32_t iia;
    uint32_t iis;
    uint32_t ica;
    uint32_t iua;
    uint32_t ioa;
    uint32_t ios;
    uint32_t ioc;
    uint32_t coef[4];
} RavynTfuReq;

/* Kernel ABI for Selector 5/6 (SUBMIT_CSD) */
typedef struct {
    uint32_t cfg[7];
    uint32_t cfg7;
} RavynCsdReq;

enum {
    RV_PIPE_2D_SOLID = 0,
    RV_PIPE_2D_TEX_BGRA = 1,
    RV_PIPE_2D_GLASS = 2,
    RV_PIPE_2D_TEX_RGBA16F = 3,
    RV_PIPE_2D_TEX_XR10_2P = 4,
    RV_PIPE_2D_TEX_A8 = 5,
    RV_PIPE_2D_TMU = 6,
    RV_PIPE_3D_LIT = 7,
    RV_PIPE_3D_TEX = 8,
    RV_PIPE_3D_TMU = 9,
    RV_PIPE_COUNT = 10
};

typedef struct {
    const RavynV3dShaderBlob *cs;
    const RavynV3dShaderBlob *vs;
    const RavynV3dShaderBlob *fs;
    uint32_t csGpuVa;
    uint32_t vsGpuVa;
    uint32_t fsGpuVa;
} RavynHwPipelineSlot;

typedef struct {
    mach_port_t conn;
    int initialized;

    RavynHwBo shaderBo;     /* 64 KiB resident QPU code */
    RavynHwBo tileAllocBo;  /* 2 MiB PTB tile alloc pool */
    RavynHwBo tileStateBo;  /* 256 KiB PTB tile state array */
    RavynHwBo bclBo;        /* 1 MiB Binning Command List */
    RavynHwBo rclBo;        /* 256 KiB Rendering Command List */
    RavynHwBo indirectBo;   /* 2 MiB SSR + Attrs + Uniform streams */
    RavynHwBo dynVbo;       /* 4 MiB Dynamic vertex buffer */

    RavynHwPipelineSlot pipes[RV_PIPE_COUNT];
    uint32_t csSaxpyVa;
    uint32_t csFillVa;

    /* Active render pass state */
    int inPass;
    uint32_t dstGpuVa;
    uint32_t dstHandle;
    uint32_t dstW, dstH, dstPitch;
    uint32_t clearBgra;
    int loadExisting;
    int enableDepth;
    int drawCount;
    float vpScaleX, vpScaleY, vpTransX, vpTransY;
    float vpScaleZ, vpTransZ;

    RavynClStream bcl;
    RavynClStream rcl;
    uint32_t indirectOff;
    uint32_t dynVboOff;

    uint32_t extraPreSync[28];
    uint32_t extraPreSyncCount;

    uint64_t totalHwPasses;
    uint64_t totalHwDraws;
    uint64_t totalHwCsd;
    uint64_t totalHwUs;
} RavynV3dHwCtx;

static inline int ravyn_hw_alloc_bo(mach_port_t conn, uint64_t bytes, RavynHwBo *bo) {
    memset(bo, 0, sizeof(*bo));
    uint64_t out3[3] = {0, 0, 0};
    uint32_t oc = 3;
    if (IOConnectCallScalarMethod(conn, 2 /* CREATE_BO */, &bytes, 1, out3, &oc) != KERN_SUCCESS)
        return 0;
    bo->handle = (uint32_t)out3[0];
    bo->gpuVa  = (uint32_t)out3[1];
    bo->size   = out3[2];
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    if (IOConnectMapMemory64(conn, bo->handle, mach_task_self(), &addr, &sz, kIOMapAnywhere | 0x300u) != KERN_SUCCESS) {
        uint64_t h = bo->handle;
        IOConnectCallScalarMethod(conn, 3, &h, 1, NULL, NULL);
        memset(bo, 0, sizeof(*bo));
        return 0;
    }
    bo->cpu = (uint8_t *)(uintptr_t)addr;
    return 1;
}

static inline int ravyn_hw_import_iosurface(mach_port_t conn, uint32_t surfaceID,
                                            uint32_t *outHandle, uint32_t *outGpuVa, uint64_t *outSize) {
    if (!conn || !surfaceID) return 0;
    uint64_t in1 = surfaceID;
    uint64_t out3[3] = {0, 0, 0};
    uint32_t oc = 3;
    if (IOConnectCallScalarMethod(conn, 8 /* IMPORT_IOSURFACE */, &in1, 1, out3, &oc) != KERN_SUCCESS)
        return 0;
    if (outHandle) *outHandle = (uint32_t)out3[0];
    if (outGpuVa)  *outGpuVa  = (uint32_t)out3[1];
    if (outSize)   *outSize   = out3[2];
    return 1;
}

static inline void ravyn_hw_free_bo(mach_port_t conn, RavynHwBo *bo) {
    if (conn && bo && bo->handle) {
        uint64_t h = bo->handle;
        IOConnectCallScalarMethod(conn, 3 /* FREE_BO */, &h, 1, NULL, NULL);
    }
    if (bo) memset(bo, 0, sizeof(*bo));
}

static inline uint32_t ravyn_hw_upload_shader(RavynV3dHwCtx *ctx, uint32_t *off, const RavynV3dShaderBlob *sh) {
    *off = (*off + 63u) & ~63u;
    uint32_t va = ctx->shaderBo.gpuVa + *off;
    volatile uint64_t *dst = (volatile uint64_t *)(ctx->shaderBo.cpu + *off);
    for (uint32_t i = 0; i < sh->qpu_count; ++i) dst[i] = sh->qpu[i];
    dst[sh->qpu_count] = 0ULL;
    dst[sh->qpu_count + 1u] = 0ULL;
    *off += (sh->qpu_count + 2u) * 8u;
    return va;
}

static inline int ravyn_hw_ctx_init(RavynV3dHwCtx *ctx, mach_port_t conn) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->conn = conn;
    if (!conn) return 0;
    if (!ravyn_hw_alloc_bo(conn, 64u * 1024u, &ctx->shaderBo)) return 0;
    if (!ravyn_hw_alloc_bo(conn, 2u * 1024u * 1024u, &ctx->tileAllocBo)) return 0;
    if (!ravyn_hw_alloc_bo(conn, 256u * 1024u, &ctx->tileStateBo)) return 0;
    if (!ravyn_hw_alloc_bo(conn, 1u * 1024u * 1024u, &ctx->bclBo)) return 0;
    if (!ravyn_hw_alloc_bo(conn, 256u * 1024u, &ctx->rclBo)) return 0;
    if (!ravyn_hw_alloc_bo(conn, 2u * 1024u * 1024u, &ctx->indirectBo)) return 0;
    if (!ravyn_hw_alloc_bo(conn, 4u * 1024u * 1024u, &ctx->dynVbo)) return 0;

    uint32_t soff = 0;
    struct { int id; const RavynV3dShaderBlob *cs, *vs, *fs; } defs[RV_PIPE_COUNT] = {
        { RV_PIPE_2D_SOLID,       &kSh_p2d_solid_cs, &kSh_p2d_solid_vs, &kSh_p2d_solid_fs },
        { RV_PIPE_2D_TEX_BGRA,    &kSh_p2d_tex_cs,   &kSh_p2d_tex_vs,   &kSh_p2d_tex_bgra_fs },
        { RV_PIPE_2D_GLASS,       &kSh_p2d_glass_cs, &kSh_p2d_glass_vs, &kSh_p2d_glass_fs },
        { RV_PIPE_2D_TEX_RGBA16F, &kSh_p2d_r16f_cs,  &kSh_p2d_r16f_vs,  &kSh_p2d_tex_rgba16f_fs },
        { RV_PIPE_2D_TEX_XR10_2P, &kSh_p2d_xr10_cs,  &kSh_p2d_xr10_vs,  &kSh_p2d_tex_xr10_2p_fs },
        { RV_PIPE_2D_TEX_A8,      &kSh_p2d_a8_cs,    &kSh_p2d_a8_vs,    &kSh_p2d_tex_a8_fs },
        { RV_PIPE_2D_TMU,         &kSh_p2d_tmu_cs,   &kSh_p2d_tmu_vs,   &kSh_p2d_tmu_fs },
        { RV_PIPE_3D_LIT,         &kSh_p3d_lit_cs,   &kSh_p3d_lit_vs,   &kSh_p3d_lit_fs },
        { RV_PIPE_3D_TEX,         &kSh_p3d_tex_cs,   &kSh_p3d_tex_vs,   &kSh_p3d_tex_fs },
        { RV_PIPE_3D_TMU,         &kSh_p3d_tmu_cs,   &kSh_p3d_tmu_vs,   &kSh_p3d_tmu_fs },
    };
    for (int i = 0; i < RV_PIPE_COUNT; ++i) {
        RavynHwPipelineSlot *sl = &ctx->pipes[defs[i].id];
        sl->cs = defs[i].cs; sl->vs = defs[i].vs; sl->fs = defs[i].fs;
        sl->csGpuVa = ravyn_hw_upload_shader(ctx, &soff, sl->cs);
        sl->vsGpuVa = ravyn_hw_upload_shader(ctx, &soff, sl->vs);
        sl->fsGpuVa = ravyn_hw_upload_shader(ctx, &soff, sl->fs);
    }
    ctx->csSaxpyVa = ravyn_hw_upload_shader(ctx, &soff, &kSh_cs_saxpy_f32);
    ctx->csFillVa  = ravyn_hw_upload_shader(ctx, &soff, &kSh_cs_fill_u32);
    uint64_t shH = ctx->shaderBo.handle;
    IOConnectCallScalarMethod(conn, 7 /* CACHE_SYNC */, &shH, 1, NULL, NULL);
    ctx->initialized = 1;
    return 1;
}

static inline uint32_t ravyn_hw_write_uniforms_ex(RavynV3dHwCtx *ctx,
                                                  const RavynV3dShaderBlob *sh,
                                                  const uint32_t *ubo0_dwords,
                                                  const uint32_t ssbo_vas[3]) {
    ctx->indirectOff = (ctx->indirectOff + 3u) & ~3u;
    uint32_t need = (sh->u_count + 2u) * 4u;
    if (ctx->indirectOff + need > (uint32_t)ctx->indirectBo.size) return 0u;
    uint32_t gpuVa = ctx->indirectBo.gpuVa + ctx->indirectOff;
    uint32_t *out = (uint32_t *)(ctx->indirectBo.cpu + ctx->indirectOff);
    for (uint32_t i = 0; i < sh->u_count; ++i) {
        uint32_t c = sh->u_contents[i];
        uint32_t d = sh->u_data[i];
        switch (c) {
            case RV_QUNIFORM_CONSTANT:
                out[i] = d; break;
            case RV_QUNIFORM_VIEWPORT_X_SCALE:
                out[i] = fui(ctx->vpScaleX * 64.0f); break; /* V3D 7.1.7 clipper_xy_granularity = 64 */
            case RV_QUNIFORM_VIEWPORT_Y_SCALE:
                out[i] = fui(ctx->vpScaleY * 64.0f); break;
            case RV_QUNIFORM_VIEWPORT_Z_OFFSET:
                out[i] = fui(ctx->vpTransZ); break;
            case RV_QUNIFORM_VIEWPORT_Z_SCALE:
                out[i] = fui(ctx->vpScaleZ); break;
            case RV_QUNIFORM_SSBO_OFFSET:
                out[i] = (ssbo_vas && d < 3u) ? ssbo_vas[d] : 0u; break;
            case RV_QUNIFORM_TMU_CONFIG_P0:
                out[i] = (ssbo_vas ? ssbo_vas[0] : 0u) | (d & 0x00ffffffu); break;
            case RV_QUNIFORM_TMU_CONFIG_P1:
                out[i] = (ssbo_vas ? ssbo_vas[1] : 0u) | (d & 0x00ffffffu); break;
            case 29u: /* QUNIFORM_WORK_GROUP_BASE */
                out[i] = 0u; break;
            case 37u: /* QUNIFORM_INLINE_UBO_0 */
                out[i] = ubo0_dwords ? ubo0_dwords[d] : 0u; break;
            default:
                out[i] = d; break;
        }
    }
    out[sh->u_count] = 0u; /* Mandatory V3D uniform prefetch guard word */
    ctx->indirectOff += need;
    return gpuVa;
}

static inline void ravyn_hw_add_presync(RavynV3dHwCtx *ctx, uint32_t handle) {
    if (!handle) return;
    for (uint32_t i = 0; i < ctx->extraPreSyncCount; ++i)
        if (ctx->extraPreSync[i] == handle) return;
    if (ctx->extraPreSyncCount < 28u)
        ctx->extraPreSync[ctx->extraPreSyncCount++] = handle;
}

static inline int ravyn_hw_begin_pass(RavynV3dHwCtx *ctx,
                                      uint32_t dstGpuVa, uint32_t dstHandle,
                                      uint32_t dstW, uint32_t dstH, uint32_t dstPitch,
                                      uint32_t clearBgra, int loadExisting, int enableDepth) {
    if (!ctx || !ctx->initialized || !dstGpuVa || !dstW || !dstH) return 0;
    ctx->inPass = 1;
    ctx->dstGpuVa = dstGpuVa;
    ctx->dstHandle = dstHandle;
    ctx->dstW = dstW;
    ctx->dstH = dstH;
    ctx->dstPitch = dstPitch;
    ctx->clearBgra = clearBgra;
    ctx->loadExisting = loadExisting;
    ctx->enableDepth = enableDepth;
    ctx->drawCount = 0;
    ctx->indirectOff = 0;
    ctx->dynVboOff = 0;
    ctx->extraPreSyncCount = 0;

    /* Metal Y-down screen space: NDC (+1) = top (y=0), NDC (-1) = bottom (y=H) */
    ctx->vpScaleX = (float)dstW * 0.5f;
    ctx->vpScaleY = -(float)dstH * 0.5f;
    ctx->vpTransX = (float)dstW * 0.5f;
    ctx->vpTransY = (float)dstH * 0.5f;
    ctx->vpScaleZ = 1.0f;
    ctx->vpTransZ = 0.0f;

    ctx->bcl.base = ctx->bclBo.cpu;
    ctx->bcl.cur  = ctx->bclBo.cpu;
    ctx->bcl.gpuBase = ctx->bclBo.gpuVa;
    ctx->bcl.cap  = (uint32_t)ctx->bclBo.size;

    ctx->rcl.base = ctx->rclBo.cpu;
    ctx->rcl.cur  = ctx->rclBo.cpu;
    ctx->rcl.gpuBase = ctx->rclBo.gpuVa;
    ctx->rcl.cap  = (uint32_t)ctx->rclBo.size;

    /* 1. BCL prefix: TILE_BINNING_MODE_CFG + FLUSH_VCD + OQ + START_TILE_BINNING */
    V3D_EMIT(&ctx->bcl, TILE_BINNING_MODE_CFG, cfg) {
        cfg.width_in_pixels = dstW;
        cfg.height_in_pixels = dstH;
        cfg.log2_tile_width = TILE_WIDTH_64_PIXELS;
        cfg.log2_tile_height = TILE_HEIGHT_64_PIXELS;
        cfg.tile_allocation_initial_block_size = TILE_ALLOCATION_INITIAL_BLOCK_SIZE_128B;
        cfg.tile_allocation_block_size = TILE_ALLOCATION_BLOCK_SIZE_128B;
    }
    V3D_EMIT(&ctx->bcl, FLUSH_VCD_CACHE, fvc) { (void)fvc; }
    V3D_EMIT(&ctx->bcl, OCCLUSION_QUERY_COUNTER, oq) { (void)oq; }
    V3D_EMIT(&ctx->bcl, START_TILE_BINNING, stb) { (void)stb; }

    /* 2. Initial global binning state */
    V3D_EMIT(&ctx->bcl, VCM_CACHE_SIZE, vcm) {
        vcm.number_of_16_vertex_batches_for_binning = 4;
        vcm.number_of_16_vertex_batches_for_rendering = 4;
    }
    V3D_EMIT(&ctx->bcl, POINT_SIZE, ps) { ps.point_size = 1.0f; }
    V3D_EMIT(&ctx->bcl, LINE_WIDTH, lw) { lw.line_width = 1.0f; }
    V3D_EMIT(&ctx->bcl, CLIP_WINDOW, cw) {
        cw.clip_window_left_pixel_coordinate = 0;
        cw.clip_window_bottom_pixel_coordinate = 0;
        cw.clip_window_width_in_pixels = dstW;
        cw.clip_window_height_in_pixels = dstH;
    }
    V3D_EMIT(&ctx->bcl, CLIPPER_XY_SCALING, cxy) {
        cxy.viewport_half_width_in_1_64th_of_pixel = ctx->vpScaleX * 64.0f;
        cxy.viewport_half_height_in_1_64th_of_pixel = ctx->vpScaleY * 64.0f;
    }
    V3D_EMIT(&ctx->bcl, CLIPPER_Z_SCALE_AND_OFFSET, cz) {
        cz.viewport_z_scale_zc_to_zs = ctx->vpScaleZ;
        cz.viewport_z_offset_zc_to_zs = ctx->vpTransZ;
    }
    V3D_EMIT(&ctx->bcl, CLIPPER_Z_MIN_MAX_CLIPPING_PLANES, zmm) {
        zmm.minimum_zw = 0.0f;
        zmm.maximum_zw = 1.0f;
    }
    V3D_EMIT(&ctx->bcl, VIEWPORT_OFFSET, vp) {
        vp.coarse_x = 0; vp.fine_x = ctx->vpTransX;
        vp.coarse_y = 0; vp.fine_y = ctx->vpTransY;
    }
    return 1;
}

static inline void ravyn_hw_set_scissor(RavynV3dHwCtx *ctx, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!ctx || !ctx->inPass) return;
    if (x >= ctx->dstW || y >= ctx->dstH) { x = 0; y = 0; w = 0; h = 0; }
    if (x + w > ctx->dstW) w = ctx->dstW - x;
    if (y + h > ctx->dstH) h = ctx->dstH - y;
    V3D_EMIT(&ctx->bcl, CLIP_WINDOW, cw) {
        cw.clip_window_left_pixel_coordinate = x;
        cw.clip_window_bottom_pixel_coordinate = y;
        cw.clip_window_width_in_pixels = w;
        cw.clip_window_height_in_pixels = h;
    }
}

/* Internal helper: emit CFG_BITS + BLEND + GL_SHADER_STATE_RECORD + attrs + VERTEX_ARRAY_PRIMS */
static inline int ravyn_hw_emit_draw_ex(RavynV3dHwCtx *ctx,
                                        int pipeId,
                                        uint32_t vboVa, uint32_t stride, uint32_t maxIndex,
                                        const uint32_t *attrOffs, const uint32_t *attrVecSizes, uint32_t numAttrs,
                                        uint32_t firstVertex, uint32_t vertexCount,
                                        const uint32_t *ubo0, uint32_t ssbo0Va, uint32_t ssbo1Va,
                                        int cullBack, int depthTest, int depthWrite,
                                        int blendMode /* 0=off, 1=premul-over, 2=straight-alpha */) {
    if (!ctx || !ctx->inPass || pipeId < 0 || pipeId >= RV_PIPE_COUNT || vertexCount < 3) return 0;
    if ((uint32_t)(ctx->bcl.cur - ctx->bcl.base) + 256u > ctx->bcl.cap) return 0;

    const RavynHwPipelineSlot *sl = &ctx->pipes[pipeId];
    const uint32_t ssbos[3] = { ssbo0Va, ssbo1Va, 0u };
    uint32_t csUnif = ravyn_hw_write_uniforms_ex(ctx, sl->cs, ubo0, ssbos);
    uint32_t vsUnif = ravyn_hw_write_uniforms_ex(ctx, sl->vs, ubo0, ssbos);
    uint32_t fsUnif = ravyn_hw_write_uniforms_ex(ctx, sl->fs, ubo0, ssbos);
    if (!csUnif || !vsUnif || !fsUnif) return 0;

    /* 32-byte align GL_SHADER_STATE_RECORD + N attribute records */
    ctx->indirectOff = (ctx->indirectOff + 31u) & ~31u;
    uint32_t ssrBytes = V3D71_GL_SHADER_STATE_RECORD_length +
                        numAttrs * V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length;
    if (ctx->indirectOff + ssrBytes > (uint32_t)ctx->indirectBo.size) return 0;
    uint32_t ssrVa = ctx->indirectBo.gpuVa + ctx->indirectOff;
    uint8_t *p = ctx->indirectBo.cpu + ctx->indirectOff;

    struct V3D71_GL_SHADER_STATE_RECORD ssr = {0};
    ssr.enable_clipping = true;
    ssr.fragment_shader_does_z_writes = sl->fs->writes_z != 0;
    ssr.turn_off_early_z_test = sl->fs->disable_ez != 0;
    ssr.fragment_shader_uses_real_pixel_centre_w_in_addition_to_centroid_w2 = sl->fs->uses_center_w != 0;
    ssr.do_scoreboard_wait_on_first_thread_switch = sl->fs->lock_sb != 0;
    ssr.disable_implicit_point_line_varyings = (sl->fs->impl_pl == 0);
    ssr.number_of_varyings_in_fragment_shader = sl->fs->num_inputs;

    ssr.coordinate_shader_code_address = sl->csGpuVa;
    ssr.coordinate_shader_uniforms_address = csUnif;
    ssr.coordinate_shader_4_way_threadable = (sl->cs->threads == 4);
    ssr.coordinate_shader_start_in_final_thread_section = (sl->cs->single_seg != 0);
    ssr.coordinate_shader_input_vpm_segment_size = sl->cs->vpm_in;
    ssr.coordinate_shader_output_vpm_segment_size = sl->cs->vpm_out;
    ssr.min_coord_shader_input_segments_required_in_play = sl->cs->As;
    ssr.min_coord_shader_output_segments_required_in_play_in_addition_to_vcm_cache_size = sl->cs->Ve;

    ssr.vertex_shader_code_address = sl->vsGpuVa;
    ssr.vertex_shader_uniforms_address = vsUnif;
    ssr.vertex_shader_4_way_threadable = (sl->vs->threads == 4);
    ssr.vertex_shader_start_in_final_thread_section = (sl->vs->single_seg != 0);
    ssr.vertex_shader_input_vpm_segment_size = sl->vs->vpm_in;
    ssr.vertex_shader_output_vpm_segment_size = sl->vs->vpm_out;
    ssr.min_vertex_shader_input_segments_required_in_play = sl->vs->As;
    ssr.min_vertex_shader_output_segments_required_in_play_in_addition_to_vcm_cache_size = sl->vs->Ve;

    ssr.fragment_shader_code_address = sl->fsGpuVa;
    ssr.fragment_shader_uniforms_address = fsUnif;
    ssr.fragment_shader_4_way_threadable = (sl->fs->threads == 4);
    ssr.fragment_shader_start_in_final_thread_section = (sl->fs->single_seg != 0);

    V3D71_GL_SHADER_STATE_RECORD_pack(NULL, p, &ssr);
    p += V3D71_GL_SHADER_STATE_RECORD_length;

    for (uint32_t a = 0; a < numAttrs; ++a) {
        struct V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD ar = {0};
        ar.address = vboVa + attrOffs[a];
        ar.vec_size = attrVecSizes[a] & 3u; /* 0 means 4 components in V3D hardware! */
        ar.type = ATTRIBUTE_FLOAT;
        ar.number_of_values_read_by_coordinate_shader = sl->cs->vattr_sizes[a];
        ar.number_of_values_read_by_vertex_shader = sl->vs->vattr_sizes[a];
        ar.stride = stride;
        ar.maximum_index = maxIndex;
        V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_pack(NULL, p, &ar);
        p += V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length;
    }
    ctx->indirectOff += ssrBytes;

    /* Emit CFG_BITS + optional BLEND_ENABLES/BLEND_CFG + GL_SHADER_STATE + VERTEX_ARRAY_PRIMS */
    V3D_EMIT(&ctx->bcl, CFG_BITS, cfg) {
        cfg.enable_forward_facing_primitive = true;
        cfg.enable_reverse_facing_primitive = !cullBack;
        cfg.clockwise_primitives = true; /* Y-down flip maps CCW NDC -> CW screen space */
        cfg.z_clipping_mode = V3D_Z_CLIP_MODE_ZERO_TO_ONE;
        cfg.depth_test_function = depthTest ? V3D_COMPARE_FUNC_LESS : V3D_COMPARE_FUNC_ALWAYS;
        cfg.z_updates_enable = (depthWrite != 0);
        cfg.blend_enable = (blendMode != 0);
    }
    if (blendMode != 0) {
        V3D_EMIT(&ctx->bcl, BLEND_ENABLES, be) { be.mask = 0x1u; }
        V3D_EMIT(&ctx->bcl, BLEND_CFG, bc) {
            bc.render_target_mask = 0x1u;
            bc.color_blend_mode = V3D_BLEND_MODE_ADD;
            bc.color_blend_src_factor = (blendMode == 1) ? V3D_BLEND_FACTOR_ONE : V3D_BLEND_FACTOR_SRC_ALPHA;
            bc.color_blend_dst_factor = V3D_BLEND_FACTOR_INV_SRC_ALPHA;
            bc.alpha_blend_mode = V3D_BLEND_MODE_ADD;
            bc.alpha_blend_src_factor = V3D_BLEND_FACTOR_ONE;
            bc.alpha_blend_dst_factor = V3D_BLEND_FACTOR_INV_SRC_ALPHA;
        }
    } else {
        V3D_EMIT(&ctx->bcl, BLEND_ENABLES, be) { be.mask = 0x0u; }
    }
    V3D_EMIT(&ctx->bcl, GL_SHADER_STATE, gss) {
        gss.address = ssrVa;
        gss.number_of_attribute_arrays = numAttrs;
    }
    V3D_EMIT(&ctx->bcl, VERTEX_ARRAY_PRIMS, vap) {
        vap.mode = V3D_PRIM_TRIANGLES;
        vap.index_of_first_vertex = firstVertex;
        vap.length = vertexCount;
    }
    ctx->drawCount++;
    return 1;
}

/* Internal helper: emit CFG_BITS + BLEND + GL_SHADER_STATE_RECORD + attrs + INDEX_BUFFER_SETUP + INDEXED_PRIM_LIST
 * Zero-copy GPU index buffer draw with hardware VCM post-transform vertex caching! */
static inline int ravyn_hw_emit_draw_indexed_ex(RavynV3dHwCtx *ctx,
                                                int pipeId,
                                                uint32_t vboVa, uint32_t stride, uint32_t maxIndex,
                                                const uint32_t *attrOffs, const uint32_t *attrVecSizes, uint32_t numAttrs,
                                                uint32_t idxVa, uint32_t idxBytes, int is32BitIdx, uint32_t indexCount,
                                                const uint32_t *ubo0, uint32_t ssbo0Va, uint32_t ssbo1Va,
                                                int cullBack, int depthTest, int depthWrite, int blendMode) {
    if (!ctx || !ctx->inPass || pipeId < 0 || pipeId >= RV_PIPE_COUNT || !idxVa || indexCount < 3) return 0;
    if ((uint32_t)(ctx->bcl.cur - ctx->bcl.base) + 256u > ctx->bcl.cap) return 0;

    const RavynHwPipelineSlot *sl = &ctx->pipes[pipeId];
    const uint32_t ssbos[3] = { ssbo0Va, ssbo1Va, 0u };
    uint32_t csUnif = ravyn_hw_write_uniforms_ex(ctx, sl->cs, ubo0, ssbos);
    uint32_t vsUnif = ravyn_hw_write_uniforms_ex(ctx, sl->vs, ubo0, ssbos);
    uint32_t fsUnif = ravyn_hw_write_uniforms_ex(ctx, sl->fs, ubo0, ssbos);
    if (!csUnif || !vsUnif || !fsUnif) return 0;

    ctx->indirectOff = (ctx->indirectOff + 31u) & ~31u;
    uint32_t ssrBytes = V3D71_GL_SHADER_STATE_RECORD_length +
                        numAttrs * V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length;
    if (ctx->indirectOff + ssrBytes > (uint32_t)ctx->indirectBo.size) return 0;
    uint32_t ssrVa = ctx->indirectBo.gpuVa + ctx->indirectOff;
    uint8_t *p = ctx->indirectBo.cpu + ctx->indirectOff;

    struct V3D71_GL_SHADER_STATE_RECORD ssr = {0};
    ssr.enable_clipping = true;
    ssr.fragment_shader_does_z_writes = sl->fs->writes_z != 0;
    ssr.turn_off_early_z_test = sl->fs->disable_ez != 0;
    ssr.fragment_shader_uses_real_pixel_centre_w_in_addition_to_centroid_w2 = sl->fs->uses_center_w != 0;
    ssr.do_scoreboard_wait_on_first_thread_switch = sl->fs->lock_sb != 0;
    ssr.disable_implicit_point_line_varyings = (sl->fs->impl_pl == 0);
    ssr.number_of_varyings_in_fragment_shader = sl->fs->num_inputs;

    ssr.coordinate_shader_code_address = sl->csGpuVa;
    ssr.coordinate_shader_uniforms_address = csUnif;
    ssr.coordinate_shader_4_way_threadable = (sl->cs->threads == 4);
    ssr.coordinate_shader_start_in_final_thread_section = (sl->cs->single_seg != 0);
    ssr.coordinate_shader_input_vpm_segment_size = sl->cs->vpm_in;
    ssr.coordinate_shader_output_vpm_segment_size = sl->cs->vpm_out;
    ssr.min_coord_shader_input_segments_required_in_play = sl->cs->As;
    ssr.min_coord_shader_output_segments_required_in_play_in_addition_to_vcm_cache_size = sl->cs->Ve;

    ssr.vertex_shader_code_address = sl->vsGpuVa;
    ssr.vertex_shader_uniforms_address = vsUnif;
    ssr.vertex_shader_4_way_threadable = (sl->vs->threads == 4);
    ssr.vertex_shader_start_in_final_thread_section = (sl->vs->single_seg != 0);
    ssr.vertex_shader_input_vpm_segment_size = sl->vs->vpm_in;
    ssr.vertex_shader_output_vpm_segment_size = sl->vs->vpm_out;
    ssr.min_vertex_shader_input_segments_required_in_play = sl->vs->As;
    ssr.min_vertex_shader_output_segments_required_in_play_in_addition_to_vcm_cache_size = sl->vs->Ve;

    ssr.fragment_shader_code_address = sl->fsGpuVa;
    ssr.fragment_shader_uniforms_address = fsUnif;
    ssr.fragment_shader_4_way_threadable = (sl->fs->threads == 4);
    ssr.fragment_shader_start_in_final_thread_section = (sl->fs->single_seg != 0);

    V3D71_GL_SHADER_STATE_RECORD_pack(NULL, p, &ssr);
    p += V3D71_GL_SHADER_STATE_RECORD_length;

    for (uint32_t a = 0; a < numAttrs; ++a) {
        struct V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD ar = {0};
        ar.address = vboVa + attrOffs[a];
        ar.vec_size = attrVecSizes[a] & 3u;
        ar.type = ATTRIBUTE_FLOAT;
        ar.number_of_values_read_by_coordinate_shader = sl->cs->vattr_sizes[a];
        ar.number_of_values_read_by_vertex_shader = sl->vs->vattr_sizes[a];
        ar.stride = stride;
        ar.maximum_index = maxIndex;
        V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_pack(NULL, p, &ar);
        p += V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length;
    }
    ctx->indirectOff += ssrBytes;

    V3D_EMIT(&ctx->bcl, CFG_BITS, cfg) {
        cfg.enable_forward_facing_primitive = true;
        cfg.enable_reverse_facing_primitive = !cullBack;
        cfg.clockwise_primitives = true;
        cfg.z_clipping_mode = V3D_Z_CLIP_MODE_ZERO_TO_ONE;
        cfg.depth_test_function = depthTest ? V3D_COMPARE_FUNC_LESS : V3D_COMPARE_FUNC_ALWAYS;
        cfg.z_updates_enable = (depthWrite != 0);
        cfg.blend_enable = (blendMode != 0);
    }
    if (blendMode != 0) {
        V3D_EMIT(&ctx->bcl, BLEND_ENABLES, be) { be.mask = 0x1u; }
        V3D_EMIT(&ctx->bcl, BLEND_CFG, bc) {
            bc.render_target_mask = 0x1u;
            bc.color_blend_mode = V3D_BLEND_MODE_ADD;
            bc.color_blend_src_factor = (blendMode == 1) ? V3D_BLEND_FACTOR_ONE : V3D_BLEND_FACTOR_SRC_ALPHA;
            bc.color_blend_dst_factor = V3D_BLEND_FACTOR_INV_SRC_ALPHA;
            bc.alpha_blend_mode = V3D_BLEND_MODE_ADD;
            bc.alpha_blend_src_factor = V3D_BLEND_FACTOR_ONE;
            bc.alpha_blend_dst_factor = V3D_BLEND_FACTOR_INV_SRC_ALPHA;
        }
    } else {
        V3D_EMIT(&ctx->bcl, BLEND_ENABLES, be) { be.mask = 0x0u; }
    }
    V3D_EMIT(&ctx->bcl, GL_SHADER_STATE, gss) {
        gss.address = ssrVa;
        gss.number_of_attribute_arrays = numAttrs;
    }
    V3D_EMIT(&ctx->bcl, INDEX_BUFFER_SETUP, ibs) {
        ibs.address = idxVa;
        ibs.size = idxBytes;
    }
    V3D_EMIT(&ctx->bcl, INDEXED_PRIM_LIST, ipl) {
        ipl.mode = V3D_PRIM_TRIANGLES;
        ipl.index_type = is32BitIdx ? INDEX_TYPE_32_BIT : INDEX_TYPE_16_BIT;
        ipl.length = indexCount;
        ipl.enable_primitive_restarts = false;
        ipl.index_offset = 0u;
    }
    ctx->drawCount++;
    return 1;
}

/* High-level 2D Hardware Textured / Solid / Liquid Glass / RGBA16F / XR10_2P Quad Draw */
static inline int ravyn_hw_draw_2d_quad_ex(RavynV3dHwCtx *ctx,
                                           int pipeId,
                                           float dx, float dy, float dw, float dh,
                                           float u0, float v0, float u1, float v1,
                                           float r, float g, float b, float a,
                                           const RavynHw2DUbo *ubo,
                                           uint32_t ssbo0Va, uint32_t ssbo1Va, uint32_t srcHandle,
                                           int blendMode) {
    if (!ctx || !ctx->inPass) return 0;
    ctx->dynVboOff = (ctx->dynVboOff + 15u) & ~15u;
    uint32_t vBytes = 6u * (uint32_t)sizeof(RavynHw2DVert);
    if (ctx->dynVboOff + vBytes > (uint32_t)ctx->dynVbo.size) return 0;

    float x0 = (dx / (float)ctx->dstW) * 2.0f - 1.0f;
    float x1 = ((dx + dw) / (float)ctx->dstW) * 2.0f - 1.0f;
    float y0 = 1.0f - (dy / (float)ctx->dstH) * 2.0f;
    float y1 = 1.0f - ((dy + dh) / (float)ctx->dstH) * 2.0f;

    RavynHw2DVert *v = (RavynHw2DVert *)(ctx->dynVbo.cpu + ctx->dynVboOff);
    v[0] = (RavynHw2DVert){ x0, y0, u0, v0, r, g, b, a };
    v[1] = (RavynHw2DVert){ x1, y0, u1, v0, r, g, b, a };
    v[2] = (RavynHw2DVert){ x1, y1, u1, v1, r, g, b, a };
    v[3] = (RavynHw2DVert){ x0, y0, u0, v0, r, g, b, a };
    v[4] = (RavynHw2DVert){ x1, y1, u1, v1, r, g, b, a };
    v[5] = (RavynHw2DVert){ x0, y1, u0, v1, r, g, b, a };

    uint32_t vboVa = ctx->dynVbo.gpuVa + ctx->dynVboOff;
    ctx->dynVboOff += vBytes;
    if (srcHandle) ravyn_hw_add_presync(ctx, srcHandle);

    static const uint32_t offs[3] = { 0u, 8u, 16u };
    static const uint32_t vecs[3] = { 2u, 2u, 4u };
    return ravyn_hw_emit_draw_ex(ctx, pipeId, vboVa, sizeof(RavynHw2DVert), 6u,
                                 offs, vecs, 3u, 0u, 6u,
                                 ubo ? (const uint32_t *)ubo : NULL, ssbo0Va, ssbo1Va,
                                 0 /* no cull */, 0 /* no depth */, 0, blendMode);
}

static inline int ravyn_hw_draw_2d_quad(RavynV3dHwCtx *ctx,
                                        int pipeId,
                                        float dx, float dy, float dw, float dh,
                                        float u0, float v0, float u1, float v1,
                                        float r, float g, float b, float a,
                                        const RavynHw2DUbo *ubo,
                                        uint32_t srcGpuVa, uint32_t srcHandle,
                                        int blendMode) {
    return ravyn_hw_draw_2d_quad_ex(ctx, pipeId, dx, dy, dw, dh, u0, v0, u1, v1,
                                    r, g, b, a, ubo, srcGpuVa, 0u, srcHandle, blendMode);
}

/* High-level 3D Hardware Lit / Textured Mesh Draw */
static inline int ravyn_hw_draw_3d_mesh(RavynV3dHwCtx *ctx,
                                        uint32_t vboGpuVa, uint32_t vboHandle,
                                        uint32_t vboByteOff, uint32_t firstVertex, uint32_t vertexCount,
                                        const RavynHw3DUbo *ubo,
                                        uint32_t texGpuVa, uint32_t texHandle,
                                        int cullBack, int depthTest, int depthWrite, int blendMode) {
    if (!ctx || !ctx->inPass || !vboGpuVa || vertexCount < 3) return 0;
    if (vboHandle) ravyn_hw_add_presync(ctx, vboHandle);
    if (texHandle) ravyn_hw_add_presync(ctx, texHandle);
    int pipeId = (texGpuVa != 0u) ? RV_PIPE_3D_TEX : RV_PIPE_3D_LIT;
    static const uint32_t offs[4] = { 0u, 12u, 24u, 40u };
    static const uint32_t vecs[4] = { 3u, 3u, 4u, 2u };
    return ravyn_hw_emit_draw_ex(ctx, pipeId, vboGpuVa + vboByteOff, sizeof(RavynHw3DVert),
                                 firstVertex + vertexCount,
                                 offs, vecs, 4u, firstVertex, vertexCount,
                                 (const uint32_t *)ubo, texGpuVa, 0u,
                                 cullBack, depthTest, depthWrite, blendMode);
}

/* Finalize BCL + build RCL + submit CT0/CT1 to physical VideoCore VII silicon! */
static inline int ravyn_hw_end_pass(RavynV3dHwCtx *ctx, uint64_t *outHwUs) {
    if (!ctx || !ctx->inPass) return 0;
    ctx->inPass = 0;

    /* Finish BCL with FLUSH */
    V3D_EMIT(&ctx->bcl, FLUSH, fl) { (void)fl; }
    uint32_t bclStart = ctx->bcl.gpuBase;
    uint32_t bclEnd   = ctx->bcl.gpuBase + (uint32_t)(ctx->bcl.cur - ctx->bcl.base);

    /* Compute 64x64 tile & supertile grid */
    uint32_t tilesX = (ctx->dstW + 63u) / 64u;
    uint32_t tilesY = (ctx->dstH + 63u) / 64u;
    uint32_t stW = 1u, stH = 1u, fwSt = 0u, fhSt = 0u;
    for (;;) {
        fwSt = (tilesX + stW - 1u) / stW;
        fhSt = (tilesY + stH - 1u) / stH;
        if (fwSt < 256u && fhSt < 256u && fwSt * fhSt <= 256u) break;
        if (stW < stH) stW++; else stH++;
    }

    /* Per-tile generic sub-list at offset 0 of rclBo */
    RavynClStream sub = { ctx->rclBo.cpu, ctx->rclBo.cpu, ctx->rclBo.gpuVa, 512u };
    uint32_t subStart = sub.gpuBase;
    V3D_EMIT(&sub, TILE_COORDINATES_IMPLICIT, tci) { (void)tci; }
    if (ctx->loadExisting) {
        V3D_EMIT(&sub, LOAD_TILE_BUFFER_GENERAL, ltb) {
            ltb.buffer_to_load = RENDER_TARGET_0;
            ltb.memory_format = V3D_MEMORY_FORMAT_RASTER;
            ltb.input_image_format = V3D_OUTPUT_IMAGE_FORMAT_RGBA8;
            ltb.height_in_ub_or_stride = ctx->dstPitch;
            ltb.height = ctx->dstH;
            ltb.address = ctx->dstGpuVa;
        }
    }
    V3D_EMIT(&sub, END_OF_LOADS, eol) { (void)eol; }
    if (ctx->drawCount > 0) {
        V3D_EMIT(&sub, PRIM_LIST_FORMAT, plf) { plf.primitive_type = LIST_TRIANGLES; }
        V3D_EMIT(&sub, SET_INSTANCEID, siid) { siid.instance_id = 0; }
        V3D_EMIT(&sub, BRANCH_TO_IMPLICIT_TILE_LIST, btl) { btl.tile_list_set_number = 0; }
    }
    V3D_EMIT(&sub, STORE_TILE_BUFFER_GENERAL, stb) {
        stb.buffer_to_store = RENDER_TARGET_0;
        stb.memory_format = V3D_MEMORY_FORMAT_RASTER;
        stb.output_image_format = V3D_OUTPUT_IMAGE_FORMAT_RGBA8;
        stb.clear_buffer_being_stored = false;
        stb.height_in_ub_or_stride = ctx->dstPitch;
        stb.height = ctx->dstH;
        stb.address = ctx->dstGpuVa;
    }
    V3D_EMIT(&sub, CLEAR_RENDER_TARGETS, crt) { (void)crt; }
    V3D_EMIT(&sub, END_OF_TILE_MARKER, eot) { (void)eot; }
    V3D_EMIT(&sub, RETURN_FROM_SUB_LIST, ret) { (void)ret; }
    uint32_t subEnd = sub.gpuBase + (uint32_t)(sub.cur - sub.base);

    /* Main RCL at 256-byte aligned offset inside rclBo */
    ctx->rcl.base = ctx->rclBo.cpu + 256u;
    ctx->rcl.cur  = ctx->rcl.base;
    ctx->rcl.gpuBase = ctx->rclBo.gpuVa + 256u;

    V3D_EMIT(&ctx->rcl, TILE_RENDERING_MODE_CFG_COMMON, trc) {
        trc.number_of_render_targets = 1;
        trc.image_width_pixels = ctx->dstW;
        trc.image_height_pixels = ctx->dstH;
        trc.depth_buffer_disable = (ctx->enableDepth == 0);
        trc.early_z_disable = (ctx->enableDepth == 0);
        trc.early_z_test_and_update_direction = EARLY_Z_DIRECTION_LT_LE;
        trc.internal_depth_type = V3D_INTERNAL_TYPE_DEPTH_32F;
        trc.log2_tile_width = TILE_WIDTH_64_PIXELS;
        trc.log2_tile_height = TILE_HEIGHT_64_PIXELS;
    }
    V3D_EMIT(&ctx->rcl, TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1, rt1) {
        rt1.render_target_number = 0;
        rt1.base_address = 0;
        rt1.stride = 32; /* 32 * 128b = 64px * 32bpp */
        rt1.internal_bpp = V3D_INTERNAL_BPP_32;
        rt1.internal_type_and_clamping = V3D_RENDER_TARGET_TYPE_CLAMP_8;
        rt1.clear_color_low_bits = ctx->clearBgra;
    }
    V3D_EMIT(&ctx->rcl, TILE_RENDERING_MODE_CFG_ZS_CLEAR_VALUES, zs) {
        zs.z_clear_value = 1.0f;
        zs.stencil_clear_value = 0;
    }
    V3D_EMIT(&ctx->rcl, TILE_LIST_INITIAL_BLOCK_SIZE, tbs) {
        tbs.use_auto_chained_tile_lists = true;
        tbs.size_of_first_block_in_chained_tile_lists = TILE_ALLOCATION_BLOCK_SIZE_128B;
    }
    V3D_EMIT(&ctx->rcl, MULTICORE_RENDERING_TILE_LIST_SET_BASE, mbase) {
        mbase.address = ctx->tileAllocBo.gpuVa;
        mbase.tile_list_set_number = 0;
    }
    V3D_EMIT(&ctx->rcl, MULTICORE_RENDERING_SUPERTILE_CFG, stc) {
        stc.supertile_width_in_tiles = stW;
        stc.supertile_height_in_tiles = stH;
        stc.total_frame_width_in_supertiles = fwSt;
        stc.total_frame_height_in_supertiles = fhSt;
        stc.total_frame_width_in_tiles = tilesX;
        stc.total_frame_height_in_tiles = tilesY;
        stc.number_of_bin_tile_lists = 1;
    }
    /* GFXH-1742 initial tile clear */
    for (int i = 0; i < 2; ++i) {
        V3D_EMIT(&ctx->rcl, TILE_COORDINATES, tc) { tc.tile_column_number = 0; tc.tile_row_number = 0; }
        V3D_EMIT(&ctx->rcl, END_OF_LOADS, eol) { (void)eol; }
        V3D_EMIT(&ctx->rcl, STORE_TILE_BUFFER_GENERAL, stb) { stb.buffer_to_store = NONE; }
        if (i == 0) { V3D_EMIT(&ctx->rcl, CLEAR_RENDER_TARGETS, crt) { (void)crt; } }
        V3D_EMIT(&ctx->rcl, END_OF_TILE_MARKER, eot) { (void)eot; }
    }
    V3D_EMIT(&ctx->rcl, FLUSH_VCD_CACHE, fvc) { (void)fvc; }
    V3D_EMIT(&ctx->rcl, START_ADDRESS_OF_GENERIC_TILE_LIST, gtl) {
        gtl.start = subStart;
        gtl.end   = subEnd;
    }
    for (uint32_t sy = 0; sy < fhSt; ++sy) {
        for (uint32_t sx = 0; sx < fwSt; ++sx) {
            V3D_EMIT(&ctx->rcl, SUPERTILE_COORDINATES, sc) {
                sc.column_number_in_supertiles = sx;
                sc.row_number_in_supertiles = sy;
            }
        }
    }
    V3D_EMIT(&ctx->rcl, END_OF_RENDERING, eor) { (void)eor; }

    uint32_t rclStart = ctx->rcl.gpuBase;
    uint32_t rclEnd   = ctx->rcl.gpuBase + (uint32_t)(ctx->rcl.cur - ctx->rcl.base);

    /* Submit single-syscall batch: pre-sync BOs -> CT0+CT1 -> post-sync dst */
    RavynClBatchReq req;
    memset(&req, 0, sizeof(req));
    req.bcl_start = (ctx->drawCount > 0) ? bclStart : 0u;
    req.bcl_end   = (ctx->drawCount > 0) ? bclEnd : 0u;
    req.rcl_start = rclStart;
    req.rcl_end   = rclEnd;
    req.qma       = ctx->tileAllocBo.gpuVa;
    req.qms       = (uint32_t)ctx->tileAllocBo.size;
    req.qts       = ctx->tileStateBo.gpuVa;

    uint32_t pn = 0;
    req.pre_sync_handles[pn++] = ctx->bclBo.handle;
    req.pre_sync_handles[pn++] = ctx->rclBo.handle;
    req.pre_sync_handles[pn++] = ctx->indirectBo.handle;
    if (ctx->dynVboOff > 0) req.pre_sync_handles[pn++] = ctx->dynVbo.handle;
    if (ctx->loadExisting && ctx->dstHandle) req.pre_sync_handles[pn++] = ctx->dstHandle;
    for (uint32_t i = 0; i < ctx->extraPreSyncCount && pn < 32u; ++i)
        req.pre_sync_handles[pn++] = ctx->extraPreSync[i];
    req.pre_sync_count = pn;

    if (ctx->dstHandle) {
        req.post_sync_handles[0] = ctx->dstHandle;
        req.post_sync_count = 1u;
    }

    uint64_t dtUs = 0;
    uint32_t oc = 1;
    kern_return_t kr = IOConnectCallMethod(ctx->conn, 11 /* SUBMIT_CL_BATCH */,
                                           NULL, 0, &req, sizeof(req),
                                           &dtUs, &oc, NULL, NULL);
    if (kr != KERN_SUCCESS) return 0;
    ctx->totalHwPasses++;
    ctx->totalHwDraws += (uint64_t)ctx->drawCount;
    ctx->totalHwUs += dtUs;
    if (outHwUs) *outHwUs = dtUs;
    return 1;
}

/* Compute exact V3D 7.1.7 bottom-up UIF mipmap memory layout for 4Bpp (BGRA8/RGBA8) textures.
 * Matches Mesa v3d_setup_slices(): mip levels [maxLevel..1] live BEFORE level 0 (4K aligned)! */
static inline void ravyn_hw_uif_mip_layout(uint32_t w, uint32_t h, uint32_t maxLevel,
                                           uint32_t *outLevel0Off, uint32_t *outTotalBytes) {
    uint32_t off = 0u;
    for (int i = (int)maxLevel; i >= 1; --i) {
        uint32_t lw = w >> i; if (!lw) lw = 1u;
        uint32_t lh = h >> i; if (!lh) lh = 1u;
        if (lw <= 4u || lh <= 4u) {
            lw = (lw + 3u) & ~3u;
            lh = (lh + 3u) & ~3u;
        } else if (lw <= 8u) {
            lw = (lw + 7u) & ~7u;
            lh = (lh + 7u) & ~7u;
        } else if (lw <= 16u) {
            lw = (lw + 15u) & ~15u;
            lh = (lh + 7u) & ~7u;
        } else {
            lw = (lw + 31u) & ~31u;
            lh = (lh + 7u) & ~7u;
        }
        uint32_t ssz = lw * lh * 4u;
        if (i == 1 && lw > 32u && lh > 116u) ssz = (ssz + 4095u) & ~4095u;
        off += ssz;
    }
    uint32_t level0Off = (off + 4095u) & ~4095u;
    uint32_t lw0 = (w + 31u) & ~31u;
    uint32_t lh0 = (h + 7u) & ~7u;
    uint32_t level0Sz = lw0 * lh0 * 4u;
    if (outLevel0Off) *outLevel0Off = level0Off;
    if (outTotalBytes) *outTotalBytes = level0Off + level0Sz + 4096u;
}

/* Convert linear BGRA8 texture -> V3D 7.1.7 UIF tiled layout + optional hardware mipmap chain
 * via Hardware TFU engine (Selector 4, ~3.17 GB/s). dstLevel0Va MUST point to Level 0! */
static inline int ravyn_hw_tfu_linear_to_uif(mach_port_t conn,
                                             uint32_t srcLinearVa, uint32_t dstLevel0Va,
                                             uint32_t w, uint32_t h, uint32_t srcStridePx,
                                             uint32_t numMips, uint64_t *outHwUs) {
    if (!conn || !srcLinearVa || !dstLevel0Va || !w || !h) return 0;
    /* UIF block height for 4Bpp = 8 px (2 * 4px utile height) */
    uint32_t paddedUbH = (h + 7u) / 8u;
    int level0Xor = ((paddedUbH % 16u) == 0u);
    uint32_t dstFmt = level0Xor ? 7u /* UIF_XOR */ : 6u /* UIF_NO_XOR */;
    RavynTfuReq tfu;
    memset(&tfu, 0, sizeof(tfu));
    tfu.iia  = srcLinearVa;
    tfu.iis  = srcStridePx & 0xffffu;
    tfu.ioa  = dstLevel0Va;
    tfu.ios  = (h << 16) | (w & 0xffffu); /* Mesa V3D71: (height << 16) | width */
    tfu.icfg = (0u /* RASTER */ << 23) | ((uint32_t)TEXTURE_DATA_FORMAT_RGBA8 << 16);
    tfu.ioc  = (dstFmt << 12) | (paddedUbH << 16) | ((numMips & 0xfu) << 4);
    uint64_t dtUs = 0;
    uint32_t oc = 1;
    kern_return_t kr = IOConnectCallMethod(conn, 4 /* SUBMIT_TFU */,
                                           NULL, 0, &tfu, sizeof(tfu),
                                           &dtUs, &oc, NULL, NULL);
    if (kr != KERN_SUCCESS) return 0;
    if (outHwUs) *outHwUs = dtUs;
    return 1;
}

/* Emit 32-byte aligned V3D71_TEXTURE_SHADER_STATE + V3D71_SAMPLER_STATE for hardware TMU sampling
 * with hardware trilinear mipmapping & 16x anisotropic filtering! */
static inline int ravyn_hw_write_tmu_state(RavynV3dHwCtx *ctx,
                                           uint32_t uifLevel0Va, uint32_t w, uint32_t h,
                                           uint32_t maxLevel, int rBSwap, int bilinear, int clampEdge,
                                           uint32_t *outTexStateVa, uint32_t *outSampStateVa) {
    if (!ctx || !uifLevel0Va || !w || !h) return 0;
    ctx->indirectOff = (ctx->indirectOff + 31u) & ~31u;
    if (ctx->indirectOff + 64u > (uint32_t)ctx->indirectBo.size) return 0;

    uint32_t paddedUbH = (h + 7u) / 8u;
    int level0Xor = ((paddedUbH % 16u) == 0u);

    uint32_t texVa = ctx->indirectBo.gpuVa + ctx->indirectOff;
    struct V3D71_TEXTURE_SHADER_STATE tss = {0};
    tss.texture_base_pointer = uifLevel0Va;
    tss.texture_type = TEXTURE_DATA_FORMAT_RGBA8;
    tss.image_width = w;
    tss.image_height = h;
    tss.image_depth = 1;
    tss.base_level = 0;
    tss.max_level = maxLevel;
    tss.level_0_is_strictly_uif = true;
    tss.level_0_xor_enable = level0Xor;
    tss.uif_xor_disable = false;
    tss.extended = true;
    tss.r_b_swap = (rBSwap != 0);
    tss.swizzle_r = SWIZZLE_RED;
    tss.swizzle_g = SWIZZLE_GREEN;
    tss.swizzle_b = SWIZZLE_BLUE;
    tss.swizzle_a = SWIZZLE_ALPHA;
    V3D71_TEXTURE_SHADER_STATE_pack(NULL, ctx->indirectBo.cpu + ctx->indirectOff, &tss);
    ctx->indirectOff += 32u;

    uint32_t sampVa = ctx->indirectBo.gpuVa + ctx->indirectOff;
    struct V3D71_SAMPLER_STATE ss = {0};
    ss.mag_filter_nearest = !bilinear;
    ss.min_filter_nearest = !bilinear;
    ss.mip_filter_nearest = (maxLevel == 0);
    ss.anisotropy_enable = (maxLevel > 0 && bilinear);
    ss.maximum_anisotropy = 3; /* 16x hardware anisotropic filtering! */
    ss.min_level_of_detail = 0.0f;
    ss.max_level_of_detail = (float)maxLevel;
    ss.wrap_s = clampEdge ? V3D_WRAP_MODE_CLAMP : V3D_WRAP_MODE_REPEAT;
    ss.wrap_t = clampEdge ? V3D_WRAP_MODE_CLAMP : V3D_WRAP_MODE_REPEAT;
    ss.wrap_r = V3D_WRAP_MODE_CLAMP;
    V3D71_SAMPLER_STATE_pack(NULL, ctx->indirectBo.cpu + ctx->indirectOff, &ss);
    ctx->indirectOff += 32u;

    if (outTexStateVa) *outTexStateVa = texVa;
    if (outSampStateVa) *outSampStateVa = sampVa;
    return 1;
}

/* Dispatch a real V3D 7.1.7 16-QPU Compute Shader via CSD (Selector 6)!
 * Fixed local_size = {64, 1, 1} (4 SIMD16 batches per workgroup). */
static inline int ravyn_hw_dispatch_csd(RavynV3dHwCtx *ctx,
                                        uint32_t shaderVa,
                                        const RavynV3dShaderBlob *sh,
                                        const uint32_t *ubo0,
                                        uint32_t ssbo0Va, uint32_t ssbo1Va, uint32_t ssbo2Va,
                                        uint32_t numWgsX,
                                        const uint32_t *preHandles, uint32_t preCount,
                                        uint32_t postHandle,
                                        uint64_t *outHwUs) {
    if (!ctx || !ctx->initialized || !shaderVa || !sh || !numWgsX) return 0;
    uint32_t savedOff = ctx->indirectOff;
    if (ctx->indirectOff + 256u > (uint32_t)ctx->indirectBo.size) ctx->indirectOff = 0u;
    const uint32_t ssbos[3] = { ssbo0Va, ssbo1Va, ssbo2Va };
    uint32_t unifVa = ravyn_hw_write_uniforms_ex(ctx, sh, ubo0, ssbos);
    ctx->indirectOff = savedOff;
    if (!unifVa) return 0;

    uint64_t ih = ctx->indirectBo.handle;
    IOConnectCallScalarMethod(ctx->conn, 7 /* CACHE_SYNC */, &ih, 1, NULL, NULL);
    for (uint32_t i = 0; i < preCount; ++i) {
        if (preHandles[i]) {
            uint64_t h = preHandles[i];
            IOConnectCallScalarMethod(ctx->conn, 7, &h, 1, NULL, NULL);
        }
    }

    const uint32_t wgSize = 64u;
    const uint32_t batchesPerWg = 4u; /* 64 / 16 */
    const uint32_t totalBatches = numWgsX * batchesPerWg;
    RavynCsdReq csd;
    memset(&csd, 0, sizeof(csd));
    csd.cfg[0] = (numWgsX << 16);
    csd.cfg[1] = (1u << 16);
    csd.cfg[2] = (1u << 16);
    csd.cfg[3] = (1u << 26) | (15u << 20) | ((batchesPerWg - 1u) << 12) | (1u << 8) | (wgSize & 0xffu);
    csd.cfg[4] = totalBatches; /* V3D 7.1.7 (rev >= 6) takes exact batch count */
    csd.cfg[5] = shaderVa | (sh->single_seg ? 2u : 0u) | (sh->threads == 4u ? 1u : 0u);
    csd.cfg[6] = unifVa;
    csd.cfg7   = 0u;

    uint64_t dtUs = 0;
    uint32_t oc = 1;
    kern_return_t kr = IOConnectCallMethod(ctx->conn, 6 /* SUBMIT_CSD */,
                                           NULL, 0, &csd, sizeof(csd),
                                           &dtUs, &oc, NULL, NULL);
    if (kr != KERN_SUCCESS) return 0;
    if (postHandle) {
        uint64_t ph = postHandle;
        IOConnectCallScalarMethod(ctx->conn, 7, &ph, 1, NULL, NULL);
    }
    ctx->totalHwCsd++;
    ctx->totalHwUs += dtUs;
    if (outHwUs) *outHwUs = dtUs;
    return 1;
}
