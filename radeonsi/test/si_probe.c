/*
 * SPDX-License-Identifier: MIT
 * si_probe: radeonsi on the RX 460 without WindowServer. Makes a screen and a context, clears a buffer and a
 * texture on the GPU and reads them back.
 *
 *   si_probe DEVICE      (Linux: /dev/dri/renderD128; macOS: any file, the card comes from WindfallAccelerator)
 *
 * Built with SI_RECORD on Linux, it also writes every reply of amdgpu that radeonsi's start-up asks for to
 * $AC_DRM_RECORD (link with --wrap for each ac_drm_query function below), and the radeon_info that results to
 * $AC_DRM_RECORD.info. ac_windfall_drm.c replays those replies on macOS, where no amdgpu answers.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "compiler/nir/nir_builder.h"
#include "nir/pipe_nir.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "radeonsi/si_public.h"
#include "drm-uapi/drm_fourcc.h"
#include "frontend/winsys_handle.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "util/format/u_format.h"
#include "util/u_draw.h"
#include "util/u_sampler.h"
#include "util/u_simple_shaders.h"

#ifdef SI_RECORD
#include "ac_linux_drm.h"
#include "ac_gpu_info.h"

static FILE *rec;

/* One line per reply: function, its inputs, the return code, then the reply's bytes in hex. */
static void put(const char *fn, uint64_t a, uint64_t b, uint64_t c, int r, const void *data, size_t size)
{
   if (!rec) {
      const char *path = getenv("AC_DRM_RECORD");
      if (!path || !(rec = fopen(path, "w")))
         return;
   }
   fprintf(rec, "%s %llu %llu %llu %d ", fn, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, r);
   for (size_t i = 0; i < size; i++)
      fprintf(rec, "%02x", ((const uint8_t *)data)[i]);
   fprintf(rec, "\n");
   fflush(rec);
}

#define WRAP(ret, name, params, args) \
   ret __real_##name params;         \
   ret __wrap_##name params

WRAP(int, ac_drm_query_info, (ac_drm_device *d, unsigned id, unsigned size, void *v), (d, id, size, v))
{
   int r = __real_ac_drm_query_info(d, id, size, v);
   put("query_info", id, size, 0, r, v, r ? 0 : size);
   return r;
}
WRAP(int, ac_drm_read_mm_registers, (ac_drm_device *d, unsigned off, unsigned n, uint32_t inst, uint32_t fl, uint32_t *v), 0)
{
   int r = __real_ac_drm_read_mm_registers(d, off, n, inst, fl, v);
   put("read_mm_registers", off, n, (uint64_t)inst << 32 | fl, r, v, r ? 0 : n * 4);
   return r;
}
WRAP(int, ac_drm_query_hw_ip_count, (ac_drm_device *d, unsigned type, uint32_t *count), 0)
{
   int r = __real_ac_drm_query_hw_ip_count(d, type, count);
   put("query_hw_ip_count", type, 0, 0, r, count, r ? 0 : 4);
   return r;
}
WRAP(int, ac_drm_query_hw_ip_info, (ac_drm_device *d, unsigned type, unsigned inst, struct drm_amdgpu_info_hw_ip *i), 0)
{
   int r = __real_ac_drm_query_hw_ip_info(d, type, inst, i);
   put("query_hw_ip_info", type, inst, 0, r, i, r ? 0 : sizeof(*i));
   return r;
}
WRAP(int, ac_drm_query_firmware_version, (ac_drm_device *d, unsigned fw, unsigned inst, unsigned idx, uint32_t *ver, uint32_t *feat), 0)
{
   int r = __real_ac_drm_query_firmware_version(d, fw, inst, idx, ver, feat);
   uint32_t both[2] = {r ? 0 : *ver, r ? 0 : *feat};
   put("query_firmware_version", fw, inst, idx, r, both, r ? 0 : 8);
   return r;
}
WRAP(int, ac_drm_query_uq_fw_area_info, (ac_drm_device *d, unsigned type, unsigned inst, struct drm_amdgpu_info_uq_metadata *i), 0)
{
   int r = __real_ac_drm_query_uq_fw_area_info(d, type, inst, i);
   put("query_uq_fw_area_info", type, inst, 0, r, i, r ? 0 : sizeof(*i));
   return r;
}
WRAP(int, ac_drm_query_gpu_info, (ac_drm_device *d, struct amdgpu_gpu_info *i), 0)
{
   int r = __real_ac_drm_query_gpu_info(d, i);
   put("query_gpu_info", 0, 0, 0, r, i, r ? 0 : sizeof(*i));
   return r;
}
WRAP(int, ac_drm_query_heap_info, (ac_drm_device *d, uint32_t heap, uint32_t flags, struct amdgpu_heap_info *i), 0)
{
   int r = __real_ac_drm_query_heap_info(d, heap, flags, i);
   put("query_heap_info", heap, flags, 0, r, i, r ? 0 : sizeof(*i));
   return r;
}
WRAP(int, ac_drm_query_sensor_info, (ac_drm_device *d, unsigned type, unsigned size, void *v), 0)
{
   int r = __real_ac_drm_query_sensor_info(d, type, size, v);
   put("query_sensor_info", type, size, 0, r, v, r ? 0 : size);
   return r;
}
WRAP(int, ac_drm_query_video_caps_info, (ac_drm_device *d, unsigned cap, unsigned size, void *v), 0)
{
   int r = __real_ac_drm_query_video_caps_info(d, cap, size, v);
   put("query_video_caps_info", cap, size, 0, r, v, r ? 0 : size);
   return r;
}
WRAP(const char *, ac_drm_get_marketing_name, (ac_drm_device *d), 0)
{
   const char *s = __real_ac_drm_get_marketing_name(d);
   put("get_marketing_name", 0, 0, 0, s ? 0 : -1, s, s ? strlen(s) + 1 : 0);
   return s;
}
WRAP(int, ac_drm_query_sw_info, (ac_drm_device *d, enum amdgpu_sw_info what, void *v), 0)
{
   int r = __real_ac_drm_query_sw_info(d, what, v);
   put("query_sw_info", what, 0, 0, r, v, r ? 0 : 4);
   return r;
}
WRAP(int, ac_drm_query_pci_bus_info, (ac_drm_device *d, struct radeon_info *info), 0)
{
   int r = __real_ac_drm_query_pci_bus_info(d, info);
   uint32_t pci[4] = {info->pci.domain, info->pci.bus, info->pci.dev, info->pci.func};
   put("query_pci_bus_info", 0, 0, 0, r, pci, r ? 0 : sizeof(pci));
   return r;
}
WRAP(void, ac_drm_query_has_vm_always_valid, (ac_drm_device *d, struct radeon_info *info), 0)
{
   __real_ac_drm_query_has_vm_always_valid(d, info);
   uint8_t v = info->has_vm_always_valid;
   put("query_has_vm_always_valid", 0, 0, 0, 0, &v, 1);
}
WRAP(bool, ac_query_gpu_info, (int fd, void *dev, struct radeon_info *info, bool pci, bool compat), 0)
{
   bool ok = __real_ac_query_gpu_info(fd, dev, info, pci, compat);
   char path[512];
   snprintf(path, sizeof(path), "%s.info", getenv("AC_DRM_RECORD") ? getenv("AC_DRM_RECORD") : "/dev/null");
   FILE *f = fopen(path, "wb");
   if (f) {
      fwrite(info, sizeof(*info), 1, f);
      fclose(f);
   }
   return ok;
}
#endif

static int fails;
static void check(const char *what, bool ok)
{
   printf("%s: %s\n", what, ok ? "PASS" : "FAIL");
   fails += !ok;
}

/* A compute shader with scratch memory, as macOS's larger blurs have: each of 512 threads writes 16 words of its own to
 * scratch and adds them up again, starting at one that the compiler can't know. */
static void scratch_test(struct pipe_screen *screen, struct pipe_context *ctx)
{
   enum { THREADS = 512 };
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, screen->nir_options[MESA_SHADER_COMPUTE], "scratch");
   b.shader->info.workgroup_size[0] = 64, b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;
   b.shader->scratch_size = 1024;
   nir_def *id = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0), *sum = nir_imm_int(&b, 0);
   for (unsigned i = 0; i < 16; i++)
      nir_store_scratch(&b, nir_iadd_imm(&b, nir_imul_imm(&b, id, 16), i), nir_imm_int(&b, i * 64), .align_mul = 4);
   for (unsigned i = 0; i < 16; i++) {
      nir_def *slot = nir_iand_imm(&b, nir_iadd_imm(&b, id, i), 15);
      sum = nir_iadd(&b, sum, nir_load_scratch(&b, 1, 32, nir_imul_imm(&b, slot, 64), .align_mul = 4));
   }
   nir_store_ssbo(&b, sum, nir_imm_int(&b, 0), nir_imul_imm(&b, id, 4), .align_mul = 4);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   if (screen->finalize_nir)
      screen->finalize_nir(screen, b.shader, true);
   void *cs = ctx->create_compute_state(ctx, &(struct pipe_compute_state){.ir_type = PIPE_SHADER_IR_NIR, .prog = b.shader});
   struct pipe_resource *out = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, THREADS * 4);
   ctx->bind_compute_state(ctx, cs);
   ctx->set_shader_buffers(ctx, MESA_SHADER_COMPUTE, 0, 1, &(struct pipe_shader_buffer){.buffer = out, .buffer_size = THREADS * 4}, 1);
   ctx->launch_grid(ctx, &(struct pipe_grid_info){.work_dim = 1, .block = {64, 1, 1}, .grid = {THREADS / 64, 1, 1}});
   ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);
   struct pipe_transfer *t = NULL;
   const uint32_t *m = pipe_buffer_map(ctx, out, PIPE_MAP_READ, &t);
   unsigned bad = 0;
   for (unsigned i = 0; m && i < THREADS; i++)
      bad += m[i] != i * 256 + 120;
   printf("compute with scratch: %u of %u words wrong\n", bad, THREADS);
   check("compute with scratch", m && !bad);
   if (m)
      pipe_buffer_unmap(ctx, t);
   ctx->bind_compute_state(ctx, NULL);
   ctx->delete_compute_state(ctx, cs);
   pipe_resource_reference(&out, NULL);
}

/* A 256x256 BGRA8 texture, cleared by the GPU or written by the CPU, read back; prints which 16x16 blocks are right
 * ('.'), wrong ('x') or partly wrong ('+'), so a tiling mismatch shows its shape. */
static void texture_test(struct pipe_screen *screen, struct pipe_context *ctx, const char *name, unsigned bind,
                         bool upload)
{
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = 256, .height0 = 256,
      .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW | bind,
   };
   struct pipe_resource *tex = screen->resource_create(screen, &templ);
   struct pipe_box box = {.width = 256, .height = 256, .depth = 1};
   static uint32_t img[256 * 256];
   uint32_t want = 0;
   if (upload) {
      for (unsigned i = 0; i < 256 * 256; i++)
         img[i] = 0xff000000u | (i & 0xff) << 16 | (i >> 8) << 8 | ((i * 7) & 0xff);
      ctx->texture_subdata(ctx, tex, 0, PIPE_MAP_WRITE, &box, img, 1024, 0);
   } else {
      const float rgba[4] = {0.0f, 1.0f, 0.5f, 1.0f};
      union pipe_color_union color;
      uint8_t packed[16];
      memcpy(color.f, rgba, sizeof(rgba));
      util_format_pack_rgba(templ.format, packed, color.ui, 1);
      ctx->clear_texture(ctx, tex, 0, &box, packed);
      memcpy(&want, packed, 4);
   }
   ctx->flush(ctx, NULL, 0);
   struct pipe_transfer *t;
   const uint32_t *px = pipe_texture_map(ctx, tex, 0, 0, PIPE_MAP_READ, 0, 0, 256, 256, &t);
   unsigned wrong = 0, shown = 0, block[16][16] = {{0}};
   for (unsigned y = 0; px && y < 256; y++)
      for (unsigned x = 0; x < 256; x++) {
         const uint32_t got = px[y * t->stride / 4 + x], w = upload ? img[y * 256 + x] : want;
         if (got == w)
            continue;
         wrong++;
         block[y / 16][x / 16]++;
         if (shown++ < 3)
            printf("  %s: (%u,%u) is 0x%08x, want 0x%08x\n", name, x, y, got, w);
      }
   if (px)
      ctx->texture_unmap(ctx, t);
   printf("%s: %u of 65536 pixels wrong\n", name, wrong);
   for (unsigned by = 0; wrong && by < 16; by++) {
      char row[17];
      for (unsigned bx = 0; bx < 16; bx++)
         row[bx] = !block[by][bx] ? '.' : block[by][bx] == 256 ? 'x' : '+';
      row[16] = 0;
      printf("  %s\n", row);
   }
   check(name, px && !wrong);
   pipe_resource_reference(&tex, NULL);
}

/* An app's frame on its way to the desktop (renderer/metal/malum_frame.h): from a tiled texture into rows in a block of
 * the kernel's, and from there, found by its address, into another tiled texture */
unsigned ac_windfall_frame_alloc(uint64_t bytes, uint64_t *mc) __attribute__((weak));
void ac_windfall_frame_free(unsigned name) __attribute__((weak));
unsigned ac_windfall_frame_guest(uint64_t mc, uint64_t bytes) __attribute__((weak));
static void frame_test(struct pipe_screen *screen, struct pipe_context *ctx)
{
   enum { W = 1366, H = 770, PITCH = (W * 4 + 255) & ~255 };
   if (!ac_windfall_frame_alloc)
      return;
   uint64_t mc = 0;
   const unsigned name = ac_windfall_frame_alloc(PITCH * H, &mc);
   if (!name) {
      printf("no VRAM left for a frame\n");
      return;
   }
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = W, .height0 = H,
      .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
   };
   struct winsys_handle own = {.type = WINSYS_HANDLE_TYPE_FD, .handle = name, .stride = PITCH, .modifier = DRM_FORMAT_MOD_LINEAR};
   struct winsys_handle guest = own;
   struct pipe_resource *from = screen->resource_create(screen, &templ), *to = screen->resource_create(screen, &templ);
   templ.bind |= PIPE_BIND_LINEAR;
   struct pipe_resource *out = screen->resource_from_handle(screen, &templ, &own, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   guest.handle = ac_windfall_frame_guest(mc, PITCH * H);
   struct pipe_resource *in = guest.handle ? screen->resource_from_handle(screen, &templ, &guest, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE) : NULL;
   check("a frame by its address", from && to && out && in && guest.handle == name);
   check("no frame outside the apps' memory", !ac_windfall_frame_guest(mc - ((uint64_t)name << 20), 4096) && !ac_windfall_frame_guest(~0ull << 20, 4096) &&
                                                 !ac_windfall_frame_guest(mc + 4096, 4096) && !ac_windfall_frame_guest(mc, 1ull << 50));
   if (from && to && out && in) {
      uint32_t *img = malloc(W * H * 4);
      for (unsigned i = 0; i < W * H; i++)
         img[i] = i * 2654435761u;
      const struct pipe_box box = {.width = W, .height = H, .depth = 1};
      ctx->texture_subdata(ctx, from, 0, PIPE_MAP_WRITE, &box, img, W * 4, 0);
      ctx->resource_copy_region(ctx, out, 0, 0, 0, 0, from, 0, &box);
      ctx->flush(ctx, NULL, 0);
      ctx->resource_copy_region(ctx, to, 0, 0, 0, 0, in, 0, &box);
      ctx->flush(ctx, NULL, 0);
      struct pipe_transfer *t;
      const uint32_t *px = pipe_texture_map(ctx, to, 0, 0, PIPE_MAP_READ, 0, 0, W, H, &t);
      unsigned wrong = 0;
      for (unsigned i = 0; px && i < W * H; i++)
         wrong += px[i / W * t->stride / 4 + i % W] != img[i];
      if (px)
         ctx->texture_unmap(ctx, t);
      printf("a frame through VRAM: %u of %u pixels wrong\n", wrong, W * H);
      check("a frame through VRAM", px && !wrong);
      free(img);
   }
   pipe_resource_reference(&from, NULL);
   pipe_resource_reference(&to, NULL);
   pipe_resource_reference(&out, NULL);
   pipe_resource_reference(&in, NULL);
   ctx->flush(ctx, NULL, 0);
   ac_windfall_frame_free(name);
   uint64_t again = 0;
   const unsigned next = ac_windfall_frame_alloc(PITCH * H, &again);
   check("a frame's memory is given back", next && again == mc);
   ac_windfall_frame_free(next);
}

/* Real 3D: a 256x256 tiled BGRA8 target with a Z32 depth buffer. A green quad at depth 0.5, a red triangle in front
 * (0.25), a blue triangle behind (0.75, must be hidden), then a half-transparent white quad over the bottom-right
 * corner with depth off and alpha blending. Checks pixel colours and counts. */
static void triangle_test(struct pipe_screen *screen, struct pipe_context *ctx)
{
   struct pipe_resource ct = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = 256, .height0 = 256,
      .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
   };
   struct pipe_resource zt = ct;
   zt.format = PIPE_FORMAT_Z32_FLOAT;
   zt.bind = PIPE_BIND_DEPTH_STENCIL;
   struct pipe_resource *color = screen->resource_create(screen, &ct), *depth = screen->resource_create(screen, &zt);
   if (!color || !depth) {
      check("triangles: targets", false);
      return;
   }
   /* x, y, z, w, r, g, b, a */
   static const float v[][8] = {
      {-1, -1, 0.5f, 1, 0, 1, 0, 1}, {1, -1, 0.5f, 1, 0, 1, 0, 1}, {-1, 1, 0.5f, 1, 0, 1, 0, 1},
      {1, -1, 0.5f, 1, 0, 1, 0, 1}, {1, 1, 0.5f, 1, 0, 1, 0, 1}, {-1, 1, 0.5f, 1, 0, 1, 0, 1},
      {-0.5f, -0.5f, 0.25f, 1, 1, 0, 0, 1}, {0.5f, -0.5f, 0.25f, 1, 1, 0, 0, 1}, {0, 0.5f, 0.25f, 1, 1, 0, 0, 1},
      {-1, -1, 0.75f, 1, 0, 0, 1, 1}, {1, -1, 0.75f, 1, 0, 0, 1, 1}, {-1, 1, 0.75f, 1, 0, 0, 1, 1},
      {0.6f, 0.6f, 0, 1, 1, 1, 1, 0.5f}, {1, 0.6f, 0, 1, 1, 1, 1, 0.5f}, {0.6f, 1, 0, 1, 1, 1, 1, 0.5f},
      {1, 0.6f, 0, 1, 1, 1, 1, 0.5f}, {1, 1, 0, 1, 1, 1, 1, 0.5f}, {0.6f, 1, 0, 1, 1, 1, 1, 0.5f},
   };
   struct pipe_resource *vbuf =
      pipe_buffer_create_with_data(ctx, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof(v), v);
   struct pipe_vertex_element ve[2] = {
      {.src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
      {.src_offset = 16, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
   };
   void *velems = ctx->create_vertex_elements_state(ctx, 2, ve);
   struct pipe_vertex_buffer vb = {.buffer.resource = vbuf};
   const enum tgsi_semantic names[2] = {TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_COLOR};
   const unsigned indexes[2] = {0, 0};
   void *vs = util_make_vertex_passthrough_shader(ctx, 2, names, indexes, false);
   void *fs = util_make_fragment_passthrough_shader(ctx, TGSI_SEMANTIC_COLOR, TGSI_INTERPOLATE_PERSPECTIVE, false);
   struct pipe_rasterizer_state rs = {
      .half_pixel_center = 1, .bottom_edge_rule = 1, .depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = 1,
      .line_width = 1, .point_size = 1,
   };
   void *rast = ctx->create_rasterizer_state(ctx, &rs);
   struct pipe_depth_stencil_alpha_state zon = {.depth_enabled = 1, .depth_writemask = 1, .depth_func = PIPE_FUNC_LESS};
   struct pipe_depth_stencil_alpha_state zoff = {0};
   void *dsa_on = ctx->create_depth_stencil_alpha_state(ctx, &zon);
   void *dsa_off = ctx->create_depth_stencil_alpha_state(ctx, &zoff);
   struct pipe_blend_state opaque = {0}, mix = {0};
   opaque.rt[0].colormask = PIPE_MASK_RGBA;
   mix.rt[0].colormask = PIPE_MASK_RGBA;
   mix.rt[0].blend_enable = 1;
   mix.rt[0].rgb_func = mix.rt[0].alpha_func = PIPE_BLEND_ADD;
   mix.rt[0].rgb_src_factor = mix.rt[0].alpha_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA;
   mix.rt[0].rgb_dst_factor = mix.rt[0].alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
   void *b_opaque = ctx->create_blend_state(ctx, &opaque), *b_mix = ctx->create_blend_state(ctx, &mix);

   struct pipe_framebuffer_state fb = {.width = 256, .height = 256, .layers = 1, .nr_cbufs = 1};
   fb.cbufs[0] = (struct pipe_surface){.texture = color, .format = ct.format};
   fb.zsbuf = (struct pipe_surface){.texture = depth, .format = zt.format};
   ctx->set_framebuffer_state(ctx, &fb);
   struct pipe_viewport_state vp = {.scale = {128, 128, 1}, .translate = {128, 128, 0}};
   ctx->set_viewport_states(ctx, 0, 1, &vp);
   ctx->set_sample_mask(ctx, ~0u);
   ctx->bind_rasterizer_state(ctx, rast);
   ctx->bind_vertex_elements_state(ctx, velems);
   ctx->set_vertex_buffers(ctx, 1, &vb); /* the driver takes a reference of its own */
   ctx->bind_vs_state(ctx, vs);
   ctx->bind_fs_state(ctx, fs);

   /* clear_texture, not clear: its signature moves between Mesa releases */
   const struct pipe_box all = {.width = 256, .height = 256, .depth = 1};
   const uint32_t black = 0xff000000u;
   const float far = 1.0f;
   ctx->clear_texture(ctx, color, 0, &all, &black);
   ctx->clear_texture(ctx, depth, 0, &all, &far);
   ctx->bind_depth_stencil_alpha_state(ctx, dsa_on);
   ctx->bind_blend_state(ctx, b_opaque);
   util_draw_arrays(ctx, MESA_PRIM_TRIANGLES, 0, 12); /* green, red, blue */
   ctx->bind_depth_stencil_alpha_state(ctx, dsa_off);
   ctx->bind_blend_state(ctx, b_mix);
   util_draw_arrays(ctx, MESA_PRIM_TRIANGLES, 12, 6); /* white at alpha 0.5 */
   struct pipe_fence_handle *fence = NULL;
   ctx->flush(ctx, &fence, 0);
   screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
   screen->fence_reference(screen, &fence, NULL);

   struct pipe_transfer *t;
   const uint32_t *px = pipe_texture_map(ctx, color, 0, 0, PIPE_MAP_READ, 0, 0, 256, 256, &t);
   unsigned red = 0, green = 0, blue = 0, black_px = 0, mixed = 0, other = 0;
   uint32_t at_center = 0, at_corner = 0, at_mix = 0;
   for (unsigned y = 0; px && y < 256; y++)
      for (unsigned x = 0; x < 256; x++) {
         const uint32_t c = px[y * t->stride / 4 + x];
         const unsigned r = c >> 16 & 0xff, g = c >> 8 & 0xff, b = c & 0xff;
         if (c == 0xffff0000u)
            red++;
         else if (c == 0xff00ff00u)
            green++;
         else if (c == 0xff0000ffu)
            blue++;
         else if (c == 0xff000000u)
            black_px++;
         else if (g == 0xff && r >= 0x7e && r <= 0x81 && b >= 0x7e && b <= 0x81)
            mixed++;
         else
            other++;
      }
   if (px) {
      at_center = px[128 * t->stride / 4 + 128];
      at_corner = px[20 * t->stride / 4 + 20];
      at_mix = px[240 * t->stride / 4 + 240];
      ctx->texture_unmap(ctx, t);
   }
   /* red triangle: base 128 px, height 128 px = 8192; blended square: x and y from 0.6 to 1 = pixels 205-255, 51 x 51 = 2601 */
   printf("triangles: red %u (want ~8192), green %u, blue %u (want 0), black %u (want 0), blended %u (want 2601), "
          "other %u; centre 0x%08x corner 0x%08x blended 0x%08x\n",
          red, green, blue, black_px, mixed, other, at_center, at_corner, at_mix);
   check("triangles: depth test", px && blue == 0 && red > 7900 && red < 8500 && at_center == 0xffff0000u &&
                                    at_corner == 0xff00ff00u);
   check("triangles: blending", px && mixed > 2500 && mixed < 2700 && ((at_mix >> 8) & 0xff) == 0xff &&
                                  (at_mix >> 16 & 0xff) >= 0x7e && (at_mix >> 16 & 0xff) <= 0x81);
   check("triangles: coverage", px && black_px == 0 && other < 600);

   struct pipe_framebuffer_state none = {0};
   ctx->set_framebuffer_state(ctx, &none);
   ctx->set_vertex_buffers(ctx, 0, NULL);
   ctx->bind_vs_state(ctx, NULL);
   ctx->bind_fs_state(ctx, NULL);
   ctx->delete_vs_state(ctx, vs);
   ctx->delete_fs_state(ctx, fs);
   ctx->delete_rasterizer_state(ctx, rast);
   ctx->delete_depth_stencil_alpha_state(ctx, dsa_on);
   ctx->delete_depth_stencil_alpha_state(ctx, dsa_off);
   ctx->delete_blend_state(ctx, b_opaque);
   ctx->delete_blend_state(ctx, b_mix);
   ctx->delete_vertex_elements_state(ctx, velems);
   pipe_resource_reference(&vbuf, NULL);
   pipe_resource_reference(&color, NULL);
   pipe_resource_reference(&depth, NULL);
}

/* Metal's raster order groups: 32 triangles over the same 128x128 pixels, and each fragment does v = v * 3 + k on its
 * pixel's word of a buffer, with a k for each triangle. Only one after another and in order gives the right words.
 * Without a color, as such shaders often are, and with one. Unordered as well, to see that the test can fail. */
static void order_test(struct pipe_screen *screen, struct pipe_context *ctx)
{
   enum { SIDE = 128, LAYERS = 32, WORDS = SIDE * SIDE };
   if (!screen->caps.fragment_shader_interlock) {
      printf("ordered fragments: not on this card\n");
      return;
   }
   struct pipe_resource ct = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = SIDE, .height0 = SIDE,
      .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_RENDER_TARGET,
   };
   struct pipe_resource *color = screen->resource_create(screen, &ct);
   float v[LAYERS * 3][8];
   uint32_t want = 0;
   for (unsigned i = 0; i < LAYERS * 3; i++) {
      const float k = (i / 3 * 7 % 32 + 1) / 64.0f;
      const float corner[8] = {i % 3 == 1 ? 3 : -1, i % 3 == 2 ? 3 : -1, 0, 1, k, k, k, 1};
      memcpy(v[i], corner, sizeof(corner));
      if (i % 3 == 0)
         want = want * 3 + i / 3 * 7 % 32 + 1;
   }
   struct pipe_resource *vbuf = pipe_buffer_create_with_data(ctx, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof(v), v);
   struct pipe_resource *words = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, WORDS * 4);
   struct pipe_vertex_element ve[2] = {
      {.src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
      {.src_offset = 16, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
   };
   void *velems = ctx->create_vertex_elements_state(ctx, 2, ve);
   const enum tgsi_semantic names[2] = {TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_COLOR};
   const unsigned indexes[2] = {0, 0};
   void *vs = util_make_vertex_passthrough_shader(ctx, 2, names, indexes, false);
   void *rast = ctx->create_rasterizer_state(ctx, &(struct pipe_rasterizer_state){
      .half_pixel_center = 1, .bottom_edge_rule = 1, .depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = 1,
      .line_width = 1, .point_size = 1});
   void *dsa = ctx->create_depth_stencil_alpha_state(ctx, &(struct pipe_depth_stencil_alpha_state){0});
   struct pipe_blend_state opaque = {0};
   opaque.rt[0].colormask = PIPE_MASK_RGBA;
   void *blend = ctx->create_blend_state(ctx, &opaque);
   struct pipe_framebuffer_state fb = {.width = SIDE, .height = SIDE, .layers = 1, .nr_cbufs = 1};
   fb.cbufs[0] = (struct pipe_surface){.texture = color, .format = ct.format};
   ctx->set_framebuffer_state(ctx, &fb);
   ctx->set_viewport_states(ctx, 0, 1, &(struct pipe_viewport_state){.scale = {SIDE / 2, SIDE / 2, 1}, .translate = {SIDE / 2, SIDE / 2, 0}});
   ctx->set_sample_mask(ctx, ~0u);
   ctx->bind_rasterizer_state(ctx, rast);
   ctx->bind_depth_stencil_alpha_state(ctx, dsa);
   ctx->bind_blend_state(ctx, blend);
   ctx->bind_vertex_elements_state(ctx, velems);
   struct pipe_vertex_buffer vb = {.buffer.resource = vbuf};
   ctx->set_vertex_buffers(ctx, 1, &vb); /* the driver takes a reference of its own */
   ctx->bind_vs_state(ctx, vs);
   ctx->set_shader_buffers(ctx, MESA_SHADER_FRAGMENT, 0, 1, &(struct pipe_shader_buffer){.buffer = words, .buffer_size = WORDS * 4}, 1);

   static const char *const kinds[3] = {"unordered fragments", "ordered fragments", "ordered fragments with a color"};
   for (unsigned kind = 0; kind < 3; kind++) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, screen->nir_options[MESA_SHADER_FRAGMENT], "%s", kinds[kind]);
      b.shader->info.num_ssbos = 1;
      b.shader->info.io_lowered = true;
      nir_def *k = nir_load_interpolated_input(&b, 4, 32, nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH),
                                               nir_imm_int(&b, 0), .dest_type = nir_type_float32,
                                               .io_semantics = {.location = VARYING_SLOT_COL0, .num_slots = 1});
      nir_def *at = nir_u2u32(&b, nir_load_pixel_coord(&b));
      nir_def *offset = nir_imul_imm(&b, nir_iadd(&b, nir_imul_imm(&b, nir_channel(&b, at, 1), SIDE), nir_channel(&b, at, 0)), 4);
      nir_def *add = nir_f2u32(&b, nir_fround_even(&b, nir_fmul_imm(&b, nir_channel(&b, k, 0), 64)));
      if (kind) {
         b.shader->info.fs.pixel_interlock_ordered = true;
         nir_begin_invocation_interlock(&b);
         nir_barrier(&b, .execution_scope = SCOPE_NONE, .memory_scope = SCOPE_QUEUE_FAMILY,
                     .memory_semantics = NIR_MEMORY_ACQUIRE, .memory_modes = nir_var_mem_ssbo);
      }
      nir_def *old = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), offset, .align_mul = 4);
      nir_store_ssbo(&b, nir_iadd(&b, nir_imul_imm(&b, old, 3), add), nir_imm_int(&b, 0), offset, .align_mul = 4);
      if (kind) {
         nir_barrier(&b, .execution_scope = SCOPE_NONE, .memory_scope = SCOPE_QUEUE_FAMILY,
                     .memory_semantics = NIR_MEMORY_RELEASE, .memory_modes = nir_var_mem_ssbo);
         nir_end_invocation_interlock(&b);
      }
      if (kind == 2)
         nir_store_output(&b, k, nir_imm_int(&b, 0), .write_mask = 0xf, .src_type = nir_type_float32,
                          .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
      void *fs = pipe_shader_from_nir(ctx, b.shader);
      const uint32_t zero = 0;
      ctx->clear_buffer(ctx, words, 0, WORDS * 4, &zero, 4);
      ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);
      ctx->bind_fs_state(ctx, fs);
      util_draw_arrays(ctx, MESA_PRIM_TRIANGLES, 0, LAYERS * 3);
      ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);
      struct pipe_transfer *t = NULL;
      const uint32_t *m = pipe_buffer_map(ctx, words, PIPE_MAP_READ, &t);
      unsigned bad = 0;
      for (unsigned i = 0; m && i < WORDS; i++)
         bad += m[i] != want;
      printf("%s: %u of %u words wrong%s\n", kinds[kind], bad, WORDS, kind ? "" : " (some are expected)");
      if (kind)
         check(kinds[kind], m && !bad);
      if (m)
         pipe_buffer_unmap(ctx, t);
      ctx->bind_fs_state(ctx, NULL);
      ctx->delete_fs_state(ctx, fs);
   }

   ctx->set_framebuffer_state(ctx, &(struct pipe_framebuffer_state){0});
   ctx->set_shader_buffers(ctx, MESA_SHADER_FRAGMENT, 0, 1, NULL, 0);
   ctx->set_vertex_buffers(ctx, 0, NULL);
   ctx->bind_vs_state(ctx, NULL);
   ctx->delete_vs_state(ctx, vs);
   ctx->delete_rasterizer_state(ctx, rast);
   ctx->delete_depth_stencil_alpha_state(ctx, dsa);
   ctx->delete_blend_state(ctx, blend);
   ctx->delete_vertex_elements_state(ctx, velems);
   pipe_resource_reference(&vbuf, NULL);
   pipe_resource_reference(&words, NULL);
   pipe_resource_reference(&color, NULL);
}

/* Metal lets every pixel choose its texture, also inside a quad. 17 textures of 4, 8 and 16 texels have the level number
 * in every texel, and at a quarter of a texture a pixel the level is 0, 1 or 2, by the size. Each pixel asks for the
 * level of its texture or samples it: both need the coordinates of the pixels beside it, which use another texture and
 * may have their result already. One shader for each, so that nothing else keeps the coordinates. */
static void pixel_textures_test(struct pipe_screen *screen, struct pipe_context *ctx, const char *what, nir_texop op)
{
   enum { SIDE = 68, COUNT = 17, WORDS = SIDE * SIDE };
   struct pipe_resource ct = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = SIDE, .height0 = SIDE,
      .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_RENDER_TARGET,
   };
   struct pipe_resource *color = screen->resource_create(screen, &ct), *textures[COUNT] = {0};
   struct pipe_sampler_view *views[COUNT] = {0};
   struct pipe_sampler_state sampler = {
      .wrap_s = PIPE_TEX_WRAP_REPEAT, .wrap_t = PIPE_TEX_WRAP_REPEAT, .wrap_r = PIPE_TEX_WRAP_REPEAT,
      .min_img_filter = PIPE_TEX_FILTER_LINEAR, .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
      .min_mip_filter = PIPE_TEX_MIPFILTER_LINEAR, .max_lod = 15};
   void *state = ctx->create_sampler_state(ctx, &sampler), *states[COUNT];
   for (unsigned i = 0; i < COUNT; i++) {
      const unsigned size = 4 << i % 3;
      struct pipe_resource tt = {.target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R32_FLOAT, .width0 = size, .height0 = size,
                                 .depth0 = 1, .array_size = 1, .last_level = 2, .bind = PIPE_BIND_SAMPLER_VIEW};
      textures[i] = screen->resource_create(screen, &tt);
      for (unsigned level = 0; level < 3; level++) {
         float texels[16 * 16];
         for (unsigned j = 0; j < ARRAY_SIZE(texels); j++)
            texels[j] = level;
         struct pipe_box box = {.width = size >> level, .height = size >> level, .depth = 1};
         ctx->texture_subdata(ctx, textures[i], level, PIPE_MAP_WRITE, &box, texels, (size >> level) * 4, 0);
      }
      struct pipe_sampler_view sv;
      u_sampler_view_default_template(&sv, textures[i], textures[i]->format);
      views[i] = ctx->create_sampler_view(ctx, textures[i], &sv);
      states[i] = state;
   }
   static const float corners[3][4] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
   struct pipe_resource *vbuf = pipe_buffer_create_with_data(ctx, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof(corners), corners);
   struct pipe_resource *words = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, WORDS * 4);
   struct pipe_vertex_element ve = {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 16};
   void *velems = ctx->create_vertex_elements_state(ctx, 1, &ve);
   const enum tgsi_semantic name = TGSI_SEMANTIC_POSITION;
   const unsigned index = 0;
   void *vs = util_make_vertex_passthrough_shader(ctx, 1, &name, &index, false);
   void *rast = ctx->create_rasterizer_state(ctx, &(struct pipe_rasterizer_state){
      .half_pixel_center = 1, .bottom_edge_rule = 1, .depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = 1,
      .line_width = 1, .point_size = 1});
   void *dsa = ctx->create_depth_stencil_alpha_state(ctx, &(struct pipe_depth_stencil_alpha_state){0});
   struct pipe_blend_state opaque = {0};
   opaque.rt[0].colormask = PIPE_MASK_RGBA;
   void *blend = ctx->create_blend_state(ctx, &opaque);

   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, screen->nir_options[MESA_SHADER_FRAGMENT], "textures by pixel");
   b.shader->info.io_lowered = true;
   b.shader->info.num_ssbos = 1;
   b.shader->info.num_textures = COUNT;
   BITSET_SET_COUNT(b.shader->info.textures_used, 0, COUNT);
   BITSET_SET_COUNT(b.shader->info.samplers_used, 0, COUNT);
   nir_variable *images = nir_variable_create(b.shader, nir_var_uniform,
      glsl_array_type(glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT), COUNT, 0), "images");
   images->data.binding = 0;
   nir_def *at = nir_u2u32(&b, nir_load_pixel_coord(&b));
   nir_def *place = nir_fmul_imm(&b, nir_fadd_imm(&b, nir_u2f32(&b, at), 0.5), 0.25);
   nir_deref_instr *image = nir_build_deref_array(&b, nir_build_deref_var(&b, images), nir_umod_imm(&b, nir_channel(&b, at, 0), COUNT));
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 3);
   tex->op = op;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_float32;
   tex->coord_components = 2;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, place);
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &image->def);
   tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_sampler_deref, &image->def);
   nir_def_init(&tex->instr, &tex->def, op == nir_texop_lod ? 2 : 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_def *word = nir_iadd(&b, nir_imul_imm(&b, nir_channel(&b, at, 1), SIDE), nir_channel(&b, at, 0));
   nir_store_ssbo(&b, nir_channel(&b, &tex->def, 0), nir_imm_int(&b, 0), nir_imul_imm(&b, word, 4), .align_mul = 4);
   void *fs = pipe_shader_from_nir(ctx, b.shader);

   struct pipe_framebuffer_state fb = {.width = SIDE, .height = SIDE, .layers = 1, .nr_cbufs = 1};
   fb.cbufs[0] = (struct pipe_surface){.texture = color, .format = ct.format};
   ctx->set_framebuffer_state(ctx, &fb);
   ctx->set_viewport_states(ctx, 0, 1, &(struct pipe_viewport_state){.scale = {SIDE / 2, SIDE / 2, 1}, .translate = {SIDE / 2, SIDE / 2, 0}});
   ctx->set_sample_mask(ctx, ~0u);
   ctx->bind_rasterizer_state(ctx, rast);
   ctx->bind_depth_stencil_alpha_state(ctx, dsa);
   ctx->bind_blend_state(ctx, blend);
   ctx->bind_vertex_elements_state(ctx, velems);
   ctx->set_vertex_buffers(ctx, 1, &(struct pipe_vertex_buffer){.buffer.resource = vbuf});
   ctx->set_sampler_views(ctx, MESA_SHADER_FRAGMENT, 0, COUNT, 0, views);
   ctx->bind_sampler_states(ctx, MESA_SHADER_FRAGMENT, 0, COUNT, states);
   ctx->set_shader_buffers(ctx, MESA_SHADER_FRAGMENT, 0, 1, &(struct pipe_shader_buffer){.buffer = words, .buffer_size = WORDS * 4}, 1);
   ctx->bind_vs_state(ctx, vs);
   ctx->bind_fs_state(ctx, fs);
   const uint32_t none = 0xffffffff;
   ctx->clear_buffer(ctx, words, 0, WORDS * 4, &none, 4);
   util_draw_arrays(ctx, MESA_PRIM_TRIANGLES, 0, 3);
   ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);
   struct pipe_transfer *t = NULL;
   const float *m = pipe_buffer_map(ctx, words, PIPE_MAP_READ, &t);
   unsigned bad = 0;
   for (unsigned i = 0; m && i < WORDS; i++)
      bad += !(fabsf(m[i] - i % SIDE % COUNT % 3) < 0.02f);
   if (m)
      pipe_buffer_unmap(ctx, t);
   printf("%s: %u of %u wrong\n", what, bad, WORDS);
   check(what, m && !bad);

   ctx->set_framebuffer_state(ctx, &(struct pipe_framebuffer_state){0});
   ctx->set_shader_buffers(ctx, MESA_SHADER_FRAGMENT, 0, 1, NULL, 0);
   ctx->set_sampler_views(ctx, MESA_SHADER_FRAGMENT, 0, 0, COUNT, NULL);
   memset(states, 0, sizeof(states));
   ctx->bind_sampler_states(ctx, MESA_SHADER_FRAGMENT, 0, COUNT, states);
   ctx->set_vertex_buffers(ctx, 0, NULL);
   ctx->bind_vs_state(ctx, NULL);
   ctx->bind_fs_state(ctx, NULL);
   ctx->delete_vs_state(ctx, vs);
   ctx->delete_fs_state(ctx, fs);
   ctx->delete_sampler_state(ctx, state);
   ctx->delete_rasterizer_state(ctx, rast);
   ctx->delete_depth_stencil_alpha_state(ctx, dsa);
   ctx->delete_blend_state(ctx, blend);
   ctx->delete_vertex_elements_state(ctx, velems);
   for (unsigned i = 0; i < COUNT; i++) {
      ctx->sampler_view_release(ctx, views[i]);
      pipe_resource_reference(&textures[i], NULL);
   }
   pipe_resource_reference(&vbuf, NULL);
   pipe_resource_reference(&words, NULL);
   pipe_resource_reference(&color, NULL);
}

/* Textures by handle, as an app names thousands of them (renderer/metal): a new one before each of so many dispatches that
 * the driver's array of handles grows, all in one submission. With the array uploaded for each new handle, the memory with
 * 32-bit addresses ran out. Each dispatch writes its texture's number. */
static void handles_test(struct pipe_screen *screen, struct pipe_context *ctx)
{
   enum { COUNT = 1500, TEXTURES = 8 };
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, screen->nir_options[MESA_SHADER_COMPUTE], "handles");
   b.shader->info.workgroup_size[0] = b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 1;
   b.shader->info.num_ubos = 1;
   b.shader->info.uses_bindless = true;
   nir_def *in = nir_load_ubo(&b, 2, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0), .align_mul = 16, .range = 8);
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 3);
   tex->op = nir_texop_txf;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_uint32;
   tex->coord_components = 2;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_imm_ivec2(&b, 1, 1));
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
   tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, nir_channel(&b, in, 0));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_store_ssbo(&b, nir_channel(&b, &tex->def, 0), nir_imm_int(&b, 0), nir_imul_imm(&b, nir_channel(&b, in, 1), 4), .align_mul = 4);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   if (screen->finalize_nir)
      screen->finalize_nir(screen, b.shader, true);
   void *cs = ctx->create_compute_state(ctx, &(struct pipe_compute_state){.ir_type = PIPE_SHADER_IR_NIR, .prog = b.shader});

   struct pipe_resource *textures[TEXTURES];
   struct pipe_sampler_view *views[TEXTURES];
   for (unsigned i = 0; i < TEXTURES; i++) {
      struct pipe_resource tt = {.target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R32_UINT, .width0 = 4, .height0 = 4,
                                 .depth0 = 1, .array_size = 1, .bind = PIPE_BIND_SAMPLER_VIEW};
      uint32_t texels[16];
      for (unsigned j = 0; j < 16; j++)
         texels[j] = 100 + i;
      textures[i] = screen->resource_create(screen, &tt);
      ctx->texture_subdata(ctx, textures[i], 0, PIPE_MAP_WRITE, &(struct pipe_box){.width = 4, .height = 4, .depth = 1}, texels, 16, 0);
      struct pipe_sampler_view sv;
      u_sampler_view_default_template(&sv, textures[i], textures[i]->format);
      views[i] = ctx->create_sampler_view(ctx, textures[i], &sv);
   }
   struct pipe_resource *out = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, COUNT * 4);
   ctx->bind_compute_state(ctx, cs);
   ctx->set_shader_buffers(ctx, MESA_SHADER_COMPUTE, 0, 1, &(struct pipe_shader_buffer){.buffer = out, .buffer_size = COUNT * 4}, 1);
   static uint64_t handles[COUNT];
   unsigned made = 0;
   for (unsigned i = 0; i < COUNT; i++) {
      handles[i] = ctx->create_texture_handle(ctx, views[i % TEXTURES], &(struct pipe_sampler_state){0});
      if (!handles[i])
         break;
      made++;
      const uint32_t words[4] = {(uint32_t)handles[i], i};
      ctx->make_texture_handle_resident(ctx, handles[i], true);
      ctx->set_constant_buffer(ctx, MESA_SHADER_COMPUTE, 0, &(struct pipe_constant_buffer){.user_buffer = words, .buffer_size = sizeof(words)});
      ctx->launch_grid(ctx, &(struct pipe_grid_info){.work_dim = 1, .block = {1, 1, 1}, .grid = {1, 1, 1}});
      ctx->make_texture_handle_resident(ctx, handles[i], false);
   }
   ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);
   struct pipe_transfer *t = NULL;
   const uint32_t *m = pipe_buffer_map(ctx, out, PIPE_MAP_READ, &t);
   unsigned bad = 0;
   for (unsigned i = 0; m && i < COUNT; i++)
      bad += m[i] != 100 + i % TEXTURES;
   if (m)
      pipe_buffer_unmap(ctx, t);
   printf("textures by handle: %u of %u wrong\n", bad, (unsigned)COUNT);
   check("textures by handle: room", made == COUNT);
   check("textures by handle", m && !bad);
   ctx->bind_compute_state(ctx, NULL);
   ctx->delete_compute_state(ctx, cs);
   ctx->set_constant_buffer(ctx, MESA_SHADER_COMPUTE, 0, NULL);
   ctx->set_shader_buffers(ctx, MESA_SHADER_COMPUTE, 0, 1, NULL, 0);
   while (made)
      ctx->delete_texture_handle(ctx, handles[--made]);
   for (unsigned i = 0; i < TEXTURES; i++) {
      ctx->sampler_view_release(ctx, views[i]);
      pipe_resource_reference(&textures[i], NULL);
   }
   pipe_resource_reference(&out, NULL);
}

int main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: si_probe DEVICE\n");
      return 2;
   }
   alarm(300); /* a hung GPU or a fault loop ends the run instead of the boot */
   int fd = open(argv[1], O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      fprintf(stderr, "cannot open %s: %s\n", argv[1], strerror(errno));
      return 1;
   }
   static const driOptionDescription si_driconf[] = {
#include "radeonsi/driinfo_radeonsi.h"
   };
   driOptionCache cache, info;
   driParseOptionInfo(&info, si_driconf, ARRAY_SIZE(si_driconf));
   driParseConfigFiles(&cache, &info, &(driConfigFileParseParams){.driverName = "radeonsi"});
   struct pipe_screen_config config = {.options = &cache, .options_info = &info};
   struct pipe_screen *screen = radeonsi_screen_create(fd, &config);
   if (!screen) {
      printf("radeonsi made no screen\n");
      return 1;
   }
   printf("screen: %s (%s)\n", screen->get_name(screen), screen->get_vendor(screen));
#ifdef SI_RECORD
   /* The registers amdgpu programmed that macOS has to program the same (gfx_8_0_d.h offsets, checked here
    * against amdgpu's own reply to query_gpu_info): GB_ADDR_CONFIG, GB_TILE_MODE0-31, GB_MACROTILE_MODE0-15,
    * PA_SC_RASTER_CONFIG and _1 of each shader engine. */
   {
      ac_drm_device *dev;
      uint32_t major, minor, v[32];
      struct amdgpu_gpu_info gi;
      if (!ac_drm_device_initialize(fd, false, &major, &minor, &dev) && !ac_drm_query_gpu_info(dev, &gi)) {
         bool ok = !ac_drm_read_mm_registers(dev, 0x263e, 1, 0xffffffff, 0, v) && v[0] == gi.gb_addr_cfg;
         printf("GB_ADDR_CONFIG 0x%08x: %s\n", v[0], ok ? "matches" : "DIFFERS");
         ok = !ac_drm_read_mm_registers(dev, 0x2644, 32, 0xffffffff, 0, v) && !memcmp(v, gi.gb_tile_mode, 128);
         printf("GB_TILE_MODE0-31 at 0x2644: %s\n", ok ? "match" : "DIFFER");
         ok = !ac_drm_read_mm_registers(dev, 0x2664, 16, 0xffffffff, 0, v) && !memcmp(v, gi.gb_macro_tile_mode, 64);
         printf("GB_MACROTILE_MODE0-15 at 0x2664: %s\n", ok ? "match" : "DIFFER");
         for (unsigned se = 0; se < 4; se++) {
            uint32_t r[2] = {0, 0};
            int e = ac_drm_read_mm_registers(dev, 0xa0d4, 1, se << 16 | 0xffff, 0, &r[0]) |
                    ac_drm_read_mm_registers(dev, 0xa0d5, 1, se << 16 | 0xffff, 0, &r[1]);
            printf("SE%u PA_SC_RASTER_CONFIG 0x%08x _1 0x%08x (gpu_info 0x%08x 0x%08x)%s\n", se, r[0], r[1],
                   gi.pa_sc_raster_cfg[se], gi.pa_sc_raster_cfg1[se], e ? " read refused" : "");
         }
         ac_drm_device_deinitialize(dev);
      }
   }
#endif
   struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
   check("context", ctx != NULL);
   if (!ctx)
      return 1;

   /* A buffer in VRAM, cleared by the GPU, read back by the CPU. */
   const unsigned size = 1 << 20;
   struct pipe_resource *buf = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, size);
   const uint32_t pattern = 0xa5c3e10f;
   ctx->clear_buffer(ctx, buf, 4096, size - 8192, &pattern, 4);
   ctx->flush(ctx, NULL, 0);
   struct pipe_transfer *t;
   const uint32_t *p = pipe_buffer_map(ctx, buf, PIPE_MAP_READ, &t);
   unsigned wrong = 0;
   for (unsigned i = 4096 / 4; p && i < (size - 4096) / 4; i++)
      wrong += p[i] != pattern;
   if (p)
      pipe_buffer_unmap(ctx, t);
   printf("buffer clear: %u of %u words wrong\n", wrong, (size - 8192) / 4);
   check("buffer clear", p && !wrong);

   /* CPU writes, unaligned as memcpy and memset make them, then a GPU copy and a CPU readback. */
   {
      const unsigned n = 65536;
      uint8_t *src = malloc(n);
      for (unsigned i = 0; i < n; i++)
         src[i] = (uint8_t)(i * 7 + 3);
      struct pipe_resource *a = pipe_buffer_create(screen, 0, PIPE_USAGE_STAGING, n);
      struct pipe_resource *b = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, n);
      uint8_t *m = pipe_buffer_map(ctx, a, PIPE_MAP_WRITE, &t);
      if (m) {
         memset(m, 0, n);
         memcpy(m + 3, src + 3, 1001);
         memcpy(m + 1004, src + 1004, n - 1004 - 5);
         memset(m + n - 5, 0x5a, 5);
         pipe_buffer_unmap(ctx, t);
      }
      struct pipe_box all = {.width = n, .height = 1, .depth = 1};
      ctx->resource_copy_region(ctx, b, 0, 0, 0, 0, a, 0, &all);
      ctx->flush(ctx, NULL, 0);
      const uint8_t *r = pipe_buffer_map(ctx, b, PIPE_MAP_READ, &t);
      unsigned bad = 0;
      for (unsigned i = 0; r && i < n; i++)
         bad += r[i] != (i < 3 ? 0 : i >= n - 5 ? 0x5a : src[i]);
      if (r)
         pipe_buffer_unmap(ctx, t);
      extern unsigned long vram_fixup_count(void) __attribute__((weak));
      printf("CPU write, GPU copy: %u of %u bytes wrong; %lu accesses emulated\n", bad, n,
             vram_fixup_count ? vram_fixup_count() : 0ul);
      check("CPU write, GPU copy", m && r && !bad);
      pipe_resource_reference(&a, NULL);
      pipe_resource_reference(&b, NULL);
      free(src);
   }

   /* Throughput: a 64 MiB copy in VRAM by the GPU, timed to its fence. */
   {
      const unsigned n = 64u << 20;
      struct pipe_resource *a = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, n);
      struct pipe_resource *b = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, n);
      struct pipe_box all = {.width = n, .height = 1, .depth = 1};
      struct pipe_fence_handle *fence = NULL;
      check("64 MiB VRAM buffers", a && b);
      if (!a || !b)
         return 1;
      ctx->resource_copy_region(ctx, b, 0, 0, 0, 0, a, 0, &all); /* warm up: shaders compiled */
      ctx->flush(ctx, &fence, 0);
      screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      screen->fence_reference(screen, &fence, NULL);
      struct timespec t0, t1;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      for (int i = 0; i < 4; i++)
         ctx->resource_copy_region(ctx, i & 1 ? a : b, 0, 0, 0, 0, i & 1 ? b : a, 0, &all);
      ctx->flush(ctx, &fence, 0);
      screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      clock_gettime(CLOCK_MONOTONIC, &t1);
      screen->fence_reference(screen, &fence, NULL);
      const double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
      printf("GPU copy in VRAM: 4 x 64 MiB in %.1f ms, %.1f GB/s read + written\n", s * 1e3, 4.0 * 2 * n / s / 1e9);
      pipe_resource_reference(&a, NULL);
      pipe_resource_reference(&b, NULL);
   }

   /* Readback: the GPU fills a VRAM buffer and copies it to a staging buffer (GTT: host RAM when the kernel has
    * some for the GPU), and the CPU reads that. 16 MiB: the Pi 5's GTT is one 32 MiB region. */
   {
      const unsigned n = 16u << 20;
      struct pipe_resource *a = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, n);
      struct pipe_resource *b = pipe_buffer_create(screen, 0, PIPE_USAGE_STAGING, n);
      struct pipe_box all = {.width = n, .height = 1, .depth = 1};
      const uint32_t pattern = 0x5eedf00d;
      check("fill and staging buffers", a && b);
      if (!a || !b)
         return 1;
      ctx->clear_buffer(ctx, a, 0, n, &pattern, 4);
      ctx->resource_copy_region(ctx, b, 0, 0, 0, 0, a, 0, &all);
      struct pipe_transfer *t = NULL;
      struct timespec t0, t1;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      const uint32_t *m = pipe_buffer_map_range(ctx, b, 0, n, PIPE_MAP_READ, &t); /* waits for the copy */
      clock_gettime(CLOCK_MONOTONIC, &t1);
      unsigned bad = 0;
      uint64_t sum = 0;
      struct timespec t2;
      if (m) {
         for (unsigned i = 0; i < n / 4; i++)
            sum += m[i];
         clock_gettime(CLOCK_MONOTONIC, &t2);
         for (unsigned i = 0; i < n / 4; i++)
            bad += m[i] != pattern;
         pipe_buffer_unmap(ctx, t);
      }
      const double w = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
      const double r = m ? (t2.tv_sec - t1.tv_sec) + (t2.tv_nsec - t1.tv_nsec) * 1e-9 : 0;
      printf("readback: GPU fill and copy to staging waited %.1f ms; CPU read %u MiB in %.1f ms (%.0f MB/s); "
             "%u of %u words wrong\n", w * 1e3, n >> 20, r * 1e3, r ? n / r / 1e6 : 0.0, bad, n / 4);
      check("readback", m && !bad && sum);
      pipe_resource_reference(&a, NULL);
      pipe_resource_reference(&b, NULL);
   }

   /* Small buffers that only the GPU reaches, as an app's renderer makes them: 96 MiB, more than the CPU's part of VRAM
    * has room for with an app's settings on the Pi 5 (fake_card.sh). The last one is written and read by copies. */
   {
      enum { COUNT = 1536, BYTES = 64 << 10 };
      static struct pipe_resource *small[COUNT];
      const struct pipe_resource shape = {
         .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM, .bind = PIPE_BIND_SHADER_BUFFER, .usage = PIPE_USAGE_DEFAULT,
         .flags = PIPE_RESOURCE_FLAG_UNMAPPABLE, .width0 = BYTES, .height0 = 1, .depth0 = 1, .array_size = 1};
      unsigned made = 0, bad = 0;
      while (made < COUNT && (small[made] = screen->resource_create(screen, &shape)))
         made++;
      printf("small GPU-only buffers: %u of %u\n", made, (unsigned)COUNT);
      check("small GPU-only buffers: room", made == COUNT);
      if (made) {
         const uint32_t pattern = 0x600dcafe;
         struct pipe_transfer *t = NULL;
         ctx->clear_buffer(ctx, small[made - 1], 0, BYTES, &pattern, 4);
         const uint32_t *m = pipe_buffer_map_range(ctx, small[made - 1], 0, BYTES, PIPE_MAP_READ, &t);
         for (unsigned i = 0; m && i < BYTES / 4; i++)
            bad += m[i] != pattern;
         check("small GPU-only buffers: contents", m && !bad);
         if (m)
            pipe_buffer_unmap(ctx, t);
      }
      while (made)
         pipe_resource_reference(&small[--made], NULL);
   }

   /* Textures, linear and tiled, cleared by the GPU or uploaded by the CPU, read back through the CPU. */
   texture_test(screen, ctx, "linear texture clear", PIPE_BIND_LINEAR, false);
   texture_test(screen, ctx, "linear texture upload", PIPE_BIND_LINEAR, true);
   texture_test(screen, ctx, "tiled texture upload", 0, true);
   texture_test(screen, ctx, "texture clear", 0, false);
   frame_test(screen, ctx);
   triangle_test(screen, ctx);
   scratch_test(screen, ctx);
   order_test(screen, ctx);
   pixel_textures_test(screen, ctx, "a level for each pixel's texture", nir_texop_lod);
   pixel_textures_test(screen, ctx, "a sample of each pixel's texture", nir_texop_tex);
   handles_test(screen, ctx);

   pipe_resource_reference(&buf, NULL);
   ctx->destroy(ctx);
   screen->destroy(screen);
   extern unsigned ac_windfall_hangs(void) __attribute__((weak));
   if (ac_windfall_hangs && ac_windfall_hangs()) {
      printf("GPU hangs (waits that gave up): %u\n", ac_windfall_hangs());
      fails++;
   }
   printf("RESULT: %s\n", fails ? "FAIL" : "all checks passed");
   return fails ? 1 : 0;
}
