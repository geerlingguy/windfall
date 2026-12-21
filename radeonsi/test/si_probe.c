/*
 * SPDX-License-Identifier: MIT
 * si_probe: radeonsi on the RX 460 without WindowServer. Makes a screen and a context, clears a buffer and a
 * texture on the GPU and reads them back.
 *
 *   si_probe DEVICE      (Linux: /dev/dri/renderD128; macOS: any file, the card comes from PectinPolarisAccelerator)
 *
 * Built with SI_RECORD on Linux, it also writes every reply of amdgpu that radeonsi's start-up asks for to
 * $AC_DRM_RECORD (link with --wrap for each ac_drm_query function below), and the radeon_info that results to
 * $AC_DRM_RECORD.info. ac_pectin_drm.c replays those replies on macOS, where no amdgpu answers.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "radeonsi/si_public.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "util/format/u_format.h"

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

   /* Textures, linear and tiled, cleared by the GPU or uploaded by the CPU, read back through the CPU. */
   texture_test(screen, ctx, "linear texture clear", PIPE_BIND_LINEAR, false);
   texture_test(screen, ctx, "linear texture upload", PIPE_BIND_LINEAR, true);
   texture_test(screen, ctx, "tiled texture upload", 0, true);
   texture_test(screen, ctx, "texture clear", 0, false);

   pipe_resource_reference(&buf, NULL);
   ctx->destroy(ctx);
   screen->destroy(screen);
   extern unsigned ac_pectin_hangs(void) __attribute__((weak));
   if (ac_pectin_hangs && ac_pectin_hangs()) {
      printf("GPU hangs (waits that gave up): %u\n", ac_pectin_hangs());
      fails++;
   }
   printf("RESULT: %s\n", fails ? "FAIL" : "all checks passed");
   return fails ? 1 : 0;
}
