/*
 * SPDX-License-Identifier: MIT
 * ac_windfall_drm: Mesa's ac_linux_drm.h on macOS, over WindfallAccelerator (malum-kext/polaris_accel.hpp)
 * instead of Linux's amdgpu, so radeonsi and its amdgpu winsys run unchanged on the Astra's Polaris card.
 *
 * - The GPU runs VMID 0 without page tables, so a buffer's GPU address is its VRAM's MC address. Each process takes
 *   one large block of VRAM from the kernel and hands out buffers inside it. The whole of VRAM is in the CPU's
 *   aperture, so every buffer can be mapped, and all of it shares one upper 32-bit half (address32_hi).
 * - GFX10 on: only the start of VRAM (low_vram) also has 32-bit addresses. A process takes a small block there for the
 *   buffers that need one and grows it as needed (HEAP_LOW); its other VRAM comes from the end of the client area
 *   (ALLOC_TOP), so that many processes fit and large Metal buffers don't take the start.
 * - GTT is a block of the kext's host window (RAM below 4 GiB the GPU reaches through its AGP aperture), cached for
 *   the CPU, so readbacks are fast; buffers that need a 32-bit address stay in VRAM.
 * - Queries replay amdgpu's own replies, recorded on the Astra's Linux by test/si_probe.c ($AC_DRM_REPLAY), except
 *   the few that describe Linux's virtual memory or rings we don't have.
 * - A Navi 22 card (WF_CAP_GFX10) has no recording: the replies are made from the description windfall-amdgpu gfx-init
 *   --card wrote ($AC_WINDFALL_CARD), by amdgpu's rules. Its buffers are at their MC addresses too, through a page table
 *   that maps all of VRAM and the host window, and it needs no tiling tables.
 * - Everything runs on the one GFX ring the kernel owns: a submission's IBs go to SUBMIT in order, and fences and
 *   syncobjs are the kernel's sequence numbers. With WF_CAP_TURNS other processes' work may go between two of them or
 *   ahead (docs/gpu-queues.md), never this process's own.
 * - As root it programs the tiling tables amdgpu would have (GB_TILE_MODE*, GB_MACROTILE_MODE*), from the same
 *   recording, because addrlib lays surfaces out by them.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ac_gpu_info.h"
#include "ac_linux_drm.h"
#include "util/u_sync_provider.h"
#include "xf86drm.h"

/* IOKit, declared here: the build has no Apple SDK. */
typedef unsigned io_object_t, io_connect_t;
extern unsigned mach_task_self_;
void *IOServiceMatching(const char *name);
void *IOServiceNameMatching(const char *name);
io_object_t IOServiceGetMatchingService(unsigned main_port, void *matching);
int IOServiceOpen(io_object_t service, unsigned task, uint32_t type, io_connect_t *connect);
int IOServiceClose(io_connect_t connect);
int IOConnectCallScalarMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out,
                              uint32_t *nout);
int IOConnectMapMemory64(io_connect_t c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt);
int IOServiceGetMatchingServices(unsigned main_port, void *matching, io_object_t *iterator);
io_object_t IOIteratorNext(io_object_t iterator);
int IOObjectRelease(io_object_t object);
#include "windfall_connect.h"

void vram_fixup_install(void *base, uint64_t size); /* vram_fixup.c */

/* As wf_find_accelerator (windfall_service.h): a driver extension's service (hosts/mac) has this as its name only. */
static io_object_t find_accelerator(void)
{
   const io_object_t s = IOServiceGetMatchingService(0, IOServiceMatching("WindfallAccelerator"));
   return s ? s : IOServiceGetMatchingService(0, IOServiceNameMatching("WindfallAccelerator"));
}

enum { SEL_INFO = 0, SEL_SUBMIT = 1, SEL_WAIT = 2, SEL_ALLOC = 4, SEL_FREE = 5, SEL_HOST = 8, SEL_HOSTALLOC = 9,
       SEL_HOSTFREE = 10, SEL_VGA = 13 };
/* windfall_abi.h: INFO's capability bits and ALLOC's flags */
enum { CAP_HOST_WINDOW = 1u << 0, CAP_COHERENT = 1u << 1, CAP_HOSTALLOC = 1u << 2, CAP_GFX10 = 1u << 8, CAP_VGA = 1u << 10 };
enum { ALLOC_HIGH = 1, ALLOC_HOST = 2, ALLOC_TOP = 4 };
enum { MAP_HOSTALLOC = 0x10 };
#define IO_TIMEOUT 0xe00002d6 /* kIOReturnTimeout */
#define IO_BUSY 0xe00002d5    /* kIOReturnBusy */

#define LOG(...) fprintf(stderr, "ac_windfall: " __VA_ARGS__)

/* ------------------------------------------------------------------------------------------- recorded replies */

struct reply {
   char fn[32];
   uint64_t a, b, c;
   int r;
   uint8_t *data;
   size_t size;
};
static struct reply *replies;
static unsigned nreplies;

static void load_replies(void)
{
   const char *path = getenv("AC_DRM_REPLAY");
   if (!path)
      path = "/usr/local/malum-gpu/polaris/gpu.rec"; /* astra-polaris install: this card's recording */
   FILE *f = fopen(path, "r");
   if (!f) {
      LOG("cannot read %s: %s\n", path, strerror(errno));
      return;
   }
   static char line[1 << 16];
   while (fgets(line, sizeof(line), f)) {
      struct reply r = {0};
      char hex[sizeof(line)];
      unsigned long long a, b, c;
      hex[0] = 0;
      if (sscanf(line, "%31s %llu %llu %llu %d %s", r.fn, &a, &b, &c, &r.r, hex) < 5)
         continue;
      r.a = a, r.b = b, r.c = c;
      r.size = strlen(hex) / 2;
      r.data = malloc(r.size + 1);
      for (size_t i = 0; i < r.size; i++)
         sscanf(hex + 2 * i, "%2hhx", &r.data[i]);
      replies = realloc(replies, (nreplies + 1) * sizeof(*replies));
      replies[nreplies++] = r;
   }
   fclose(f);
   LOG("%u recorded replies from %s\n", nreplies, path);
}

static void answer(const char *fn, uint64_t a, uint64_t b, uint64_t c, const void *data, size_t size)
{
   struct reply r = {.a = a, .b = b, .c = c, .size = size, .data = malloc(size)};
   snprintf(r.fn, sizeof(r.fn), "%s", fn);
   memcpy(r.data, data, size);
   replies = realloc(replies, (nreplies + 1) * sizeof(*replies));
   replies[nreplies++] = r;
}

/* The value-th number on the description's line "name [index...] value value ...", or 0 when there is none. */
static uint32_t card_value(const char *text, const char *name, unsigned value)
{
   const size_t n = strlen(name);
   for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
      if (strncmp(l, name, n) || l[n] != ' ')
         continue;
      char *p = (char *)l + n;
      uint32_t v = 0;
      for (unsigned i = 0; i <= value; i++) {
         if (*p != ' ')
            return 0;
         v = strtoul(p, &p, 0);
      }
      return v;
   }
   return 0;
}

/* Replies for a Navi card, filled in as amdgpu_kms.c, gfx_v1x_0.c, nv.c, soc21.c, soc24.c and libdrm's
 * amdgpu_gpu_info.c do. False without a whole description. */
static bool describe_navi(uint64_t gtt_size, uint64_t *low_vram)
{
   const char *path = getenv("AC_WINDFALL_CARD");
   if (!path)
      path = "/usr/local/malum-gpu/polaris/gpu.card";
   static char text[8192];
   FILE *f = fopen(path, "r");
   if (!f) {
      LOG("cannot read %s: %s\n", path, strerror(errno));
      return false;
   }
   text[fread(text, 1, sizeof(text) - 1, f)] = 0;
   fclose(f);
#define V(name) card_value(text, name, 0)
   const uint32_t se = V("num_se"), sa = V("num_sa_per_se"), addr_config = V("gb_addr_config");
   const uint32_t gc = V("gc_version") << 16 | card_value(text, "gc_version", 1) << 8 | card_value(text, "gc_version", 2);
   static const struct {
      uint32_t gc, external_rev, family, channel_bits; /* memory bits for each L2 bank */
      unsigned navi;
      const char *name;
   } cards[] = {{0x0a0101, 0x14, AMDGPU_FAMILY_NV, 16, 14, "AMD Radeon Pro W5500"},
                {0x0a0302, 0x32, AMDGPU_FAMILY_NV, 16, 22, "AMD Radeon RX 6700 XT"},
                {0x0b0002, 0x10, AMDGPU_FAMILY_GC_11_0_0, 16, 33, "AMD Radeon RX 7600"},
                {0x0b0003, 0x20, AMDGPU_FAMILY_GC_11_0_0, 16, 32, "AMD Radeon PRO W7700"},
                {0x0c0001, 0x50, AMDGPU_FAMILY_GC_12_0_0, 8, 48, "AMD Radeon RX 9070 XT"}}, *c = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(cards); i++)
      if (cards[i].gc == gc)
         c = &cards[i];
   if (!c || !se || se > 4 || !sa || sa > 4 || !addr_config || !V("vram_mib") || !V("num_gl2c") || !V("rb_mask") || !V("fw_mec") ||
       (gc >= 0x0b0000 && !V("gl2c_kib"))) {
      LOG("%s doesn't describe a card this renderer knows\n", path);
      return false;
   }
   struct drm_amdgpu_info_device d = {
      .device_id = V("device"), .chip_rev = card_value(text, "device", 2),
      .external_rev = card_value(text, "device", 2) + c->external_rev, .pci_rev = card_value(text, "device", 1),
      .family = c->family, .num_shader_engines = se, .num_shader_arrays_per_engine = sa,
      .gpu_counter_freq = V("clocks_10khz") * 10, .max_engine_clock = card_value(text, "clocks_10khz", 1) * 10ull,
      .max_memory_clock = card_value(text, "clocks_10khz", 2) * 10ull, .enabled_rb_pipes_mask = V("rb_mask"),
      .num_rb_pipes = V("num_rb_per_se") * se, .num_hw_gfx_contexts = 8, .pcie_gen = 1, .pcie_num_lanes = 1,
      .virtual_address_offset = 2u << 20, .virtual_address_max = 1ull << 47, .virtual_address_alignment = 4096,
      .pte_fragment_size = 2u << 20, .gart_page_size = 4096, .vram_type = AMDGPU_VRAM_TYPE_GDDR6,
      .vram_bit_width = V("num_gl2c") * c->channel_bits,
      .gc_double_offchip_lds_buf = V("double_offchip_lds_buffer"), .wave_front_size = V("wave_size"),
      .num_shader_visible_vgprs = V("num_gprs"), .num_cu_per_sh = 2 * (V("num_wgp0_per_sa") + V("num_wgp1_per_sa")),
      .num_tcc_blocks = V("num_gl2c"), .gs_vgt_table_depth = V("gs_table_depth"),
      .gs_prim_buffer_depth = V("gsprim_buff_depth"), .max_gs_waves_per_vgt = V("num_max_gs_thds"),
      .tcc_disabled_mask = V("tcc_disabled"),
      /* RDNA3 on: Mesa sizes the vertex attribute ring by them, and knows the older chips' itself */
      .tcp_cache_size = V("tcp_l1_kib"), .num_sqc_per_wgp = V("num_sqc_per_wgp"), .sqc_inst_cache_size = V("sqc_inst_kib"),
      .sqc_data_cache_size = V("sqc_data_kib"), .gl1c_cache_size = V("gl1c_kib") * V("gl1c_per_sa"),
      .gl2c_cache_size = V("gl2c_kib"), .pa_sc_tile_steering_override = V("tile_steering"), /* GFX10.1 */
      .mall_size = (uint64_t)V("l3_mib") << 20,
   };
   for (unsigned i = 0; i < se; i++)
      for (unsigned j = 0; j < sa; j++) {
         char name[16];
         snprintf(name, sizeof(name), "wgps %u %u", i, j);
         const uint32_t wgps = V(name);
         for (unsigned k = 0; k < 16; k++)
            if (wgps >> k & 1)
               d.cu_bitmap[i][j] |= 3u << (2 * k), d.cu_active_number += 2;
      }
   if (!d.cu_active_number) {
      LOG("%s lists no compute units\n", path);
      return false;
   }
   memcpy(d.cu_ao_bitmap, d.cu_bitmap, sizeof(d.cu_bitmap));
   answer("query_info", AMDGPU_INFO_DEV_INFO, 0, 0, &d, sizeof(d));

   struct amdgpu_gpu_info g = {
      .asic_id = d.device_id, .chip_rev = d.chip_rev, .chip_external_rev = d.external_rev, .family_id = d.family,
      .max_engine_clk = d.max_engine_clock, .max_memory_clk = d.max_memory_clock, .num_shader_engines = se,
      .num_shader_arrays_per_engine = sa, .num_hw_gfx_contexts = 8, .rb_pipes = d.num_rb_pipes,
      .enabled_rb_pipes_mask = d.enabled_rb_pipes_mask, .gpu_counter_freq = d.gpu_counter_freq,
      .gb_addr_cfg = addr_config, .cu_active_number = d.cu_active_number, .vram_type = d.vram_type,
      .vram_bit_width = d.vram_bit_width, .pci_rev_id = d.pci_rev,
   };
   memcpy(g.cu_bitmap, d.cu_bitmap, sizeof(g.cu_bitmap));
   answer("query_gpu_info", 0, 0, 0, &g, sizeof(g));

   const struct drm_amdgpu_info_hw_ip gfx = {.hw_ip_version_major = gc >> 16, .hw_ip_version_minor = gc >> 8 & 0xff, .ib_start_alignment = 32,
                                             .ib_size_alignment = 32, .available_rings = 1, .ip_discovery_version = gc};
   answer("query_hw_ip_info", AMDGPU_HW_IP_GFX, 0, 0, &gfx, sizeof(gfx));
   const struct { unsigned id; const char *name; } fws[] = {
      {AMDGPU_INFO_FW_GFX_ME, "fw_me"}, {AMDGPU_INFO_FW_GFX_MEC, "fw_mec"}, {AMDGPU_INFO_FW_GFX_PFP, "fw_pfp"}};
   for (unsigned i = 0; i < 3; i++) {
      const uint32_t v[2] = {V(fws[i].name), card_value(text, fws[i].name, 1)};
      answer("query_firmware_version", fws[i].id, 0, 0, v, sizeof(v));
   }

   struct drm_amdgpu_memory_info m = {0};
   m.vram.total_heap_size = m.vram.usable_heap_size = (uint64_t)V("vram_mib") << 20;
   m.vram.max_allocation = m.vram.total_heap_size;
   m.cpu_accessible_vram = m.vram;
   m.gtt.total_heap_size = m.gtt.usable_heap_size = m.gtt.max_allocation = gtt_size;
   answer("query_info", AMDGPU_INFO_MEMORY, 0, 0, &m, sizeof(m));
   /* the bit that tells sparse addresses from others (amdgpu_vamgr.c): one that no address here has */
   const uint32_t prt_bit = 46;
   answer("query_sw_info", amdgpu_sw_info_address_prt_wa_control_bit, 0, 0, &prt_bit, sizeof(prt_bit));
   const uint32_t pci[4] = {0};
   answer("query_pci_bus_info", 0, 0, 0, pci, sizeof(pci));
   const uint8_t always_valid = 1;
   answer("query_has_vm_always_valid", 0, 0, 0, &always_valid, 1);
   const char *name = V("device") == 0x747e ? "AMD Radeon RX 7700 XT" : c->name; /* the PRO W7700's chip */
   answer("get_marketing_name", 0, 0, 0, name, strlen(name) + 1);
   *low_vram = (uint64_t)V("low_vram_mib") << 20;
   LOG("Navi %u as %s describes it: %u CUs, %u MiB\n", c->navi, path, d.cu_active_number, V("vram_mib"));
#undef V
   return true;
}

/* Copies the recorded reply into out (up to size bytes); its return code, or -EINVAL when none was recorded. */
static int replay(const char *fn, uint64_t a, uint64_t b, uint64_t c, void *out, size_t size)
{
   for (unsigned i = 0; i < nreplies; i++) {
      struct reply *r = &replies[i];
      /* query_info's b is the reply's size, which grows as Mesa adds fields (dev_info: 440 bytes for the Astra's
       * recording, 448 in Mesa 26.3): the recorded bytes, then zeros, as an older kernel answers */
      const bool grown = !strcmp(fn, "query_info") && r->b < b;
      if (strcmp(r->fn, fn) || r->a != a || (r->b != b && !grown) || r->c != c)
         continue;
      if (out) {
         memset(out, 0, size);
         memcpy(out, r->data, r->size < size ? r->size : size);
      }
      return r->r;
   }
   LOG("no recorded reply for %s %llu %llu %llu\n", fn, (unsigned long long)a, (unsigned long long)b,
       (unsigned long long)c);
   return -EINVAL;
}

/* -------------------------------------------------------------------------------------------------- the card */

#define HOST_BLOCKS 8
struct ac_drm_device {
   io_connect_t conn;
   int fd;
   uint8_t *aperture;     /* CPU mapping of the whole VRAM aperture */
   uint64_t fb_mc;        /* MC address of aperture offset 0 */
   uint64_t heap_offset;  /* this process's block, in aperture offsets */
   uint64_t client_offset; /* where processes' blocks start; below it is windfall-amdgpu's own (scanout at 16 MiB) */
   uint64_t heap_size;
   /* GTT: the kext's host window, or on a host without one (Pi 5) up to HOST_BLOCKS regions from HOSTALLOC */
   struct {
      uint8_t *cpu;       /* cached: the GPU's DMA snoops the window; for HOSTALLOC's see host_sync */
      uint64_t mc, size;  /* its GPU address: physical (Altra) or on the PCIe bus (Pi 5) */
   } host[HOST_BLOCKS];
   unsigned nhosts;
   uint64_t gtt_size, gtt_block; /* all of it, and the largest buffer that fits */
   bool plain_map;        /* the CPU mapping of VRAM is uncached, not write-combined */
   uint64_t low_vram;     /* Navi: VRAM below this is also at its offset, a 32-bit address */
   bool split;            /* there is client VRAM above low_vram: HEAP_LOW is a heap of its own */
   bool spare;            /* ... but HEAP_VRAM has run out there, and takes what it finds below too */
   uint64_t vram_size;     /* all of the card's */
   uint64_t aperture_size; /* VRAM the CPU reaches; offsets from here on are GPU-only (the high heap) */
   uint64_t high_offset, high_size; /* this process's GPU-only VRAM, above the aperture (WF_ALLOC_HIGH) */
   uint64_t code_offset, code_size; /* the part of it that is kept for shaders, which need 32-bit addresses */
   uint64_t step[5], taken[5]; /* by enum heap: the least to ask the kernel for at a time when the heap grows up to
                                * heap_size, gtt_size or LOW_MOST (0: all was taken at the start), and what it has */
   uint32_t caps;         /* INFO's WF_CAP_* bits; 0 before ABI 1 */
   pthread_mutex_t lock;
   struct util_sync_provider sync;
};
static bool low32(const struct ac_drm_device *d);
static struct ac_drm_device *the_dev; /* the sync provider's callbacks find the device here */

/* --- VRAM: a first-fit list of free ranges in the process's block ----------------------------------------- */

struct range {
   uint64_t offset, size;
   struct range *next;
};
static struct range *free_list, *gtt_free_list, *high_free_list, *code_free_list;

/* Offsets from HOST_OFFSET on are in the host window (the kext's ALLOC flag 2 returns them so): GTT. */
#define HOST_OFFSET (1ull << 48)
/* From one block to the next: the free list never joins two of them */
#define HOST_SPAN (1ull << 32)
static unsigned block_of(uint64_t offset) { return (unsigned)((offset - HOST_OFFSET) / HOST_SPAN); }
static uint64_t mc_of(const struct ac_drm_device *d, uint64_t offset)
{
   return offset >= HOST_OFFSET ? d->host[block_of(offset)].mc + offset % HOST_SPAN : d->fb_mc + offset;
}
static uint8_t *cpu_of(const struct ac_drm_device *d, uint64_t offset)
{
   if (offset >= HOST_OFFSET)
      return d->host[block_of(offset)].cpu + offset % HOST_SPAN;
   return offset < d->aperture_size ? d->aperture + offset : NULL; /* the high heap has no CPU mapping */
}
enum heap { HEAP_VRAM, HEAP_GTT, HEAP_HIGH, HEAP_LOW, HEAP_CODE /* never grows */ };
#define LOW_MOST (512ull << 20)
#define HEAP_LEAST (96ull << 20) /* Maps runs out of memory with 64 MiB */
static struct range **list_of(const struct ac_drm_device *d, uint64_t offset)
{
   if (offset - d->code_offset < d->code_size)
      return &code_free_list;
   return offset >= HOST_OFFSET ? &gtt_free_list : offset >= d->aperture_size ? &high_free_list : &free_list;
}

/* HEAP_LOW and HEAP_VRAM share a list: the first takes what is below low_vram, the second the rest (and, once that has
 * run out, anything). */
static bool heap_alloc(struct ac_drm_device *d, enum heap heap, uint64_t size, uint64_t align, uint64_t *offset)
{
   size = (size + 4095) & ~4095ull;
   if (align < 4096)
      align = 4096;
   pthread_mutex_lock(&d->lock);
   for (struct range **p = heap == HEAP_GTT ? &gtt_free_list : heap == HEAP_HIGH ? &high_free_list : heap == HEAP_CODE ? &code_free_list : &free_list; *p;
        p = &(*p)->next) {
      struct range *r = *p;
      /* align the GPU (MC) address, which is what the hardware sees */
      uint64_t mc = mc_of(d, r->offset);
      uint64_t start = r->offset + (((mc + align - 1) & ~(align - 1)) - mc);
      if (start + size > r->offset + r->size || (heap == HEAP_LOW && start + size > d->low_vram) ||
          (heap == HEAP_VRAM && d->split && !d->spare && start < d->low_vram))
         continue;
      uint64_t end = r->offset + r->size;
      if (start > r->offset) {
         struct range *before = malloc(sizeof(*before));
         *before = (struct range){r->offset, start - r->offset, r};
         *p = before;
         p = &before->next;
      }
      if (start + size < end) {
         r->offset = start + size;
         r->size = end - r->offset;
      } else {
         *p = r->next;
         free(r);
      }
      pthread_mutex_unlock(&d->lock);
      *offset = start;
      return true;
   }
   pthread_mutex_unlock(&d->lock);
   return false;
}

static void heap_free(struct ac_drm_device *d, uint64_t offset, uint64_t size)
{
   size = (size + 4095) & ~4095ull;
   pthread_mutex_lock(&d->lock);
   struct range **list = list_of(d, offset), **p = list;
   while (*p && (*p)->offset < offset)
      p = &(*p)->next;
   struct range *r = malloc(sizeof(*r));
   *r = (struct range){offset, size, *p};
   *p = r;
   /* merge with the next range, then the previous one */
   if (r->next && r->offset + r->size == r->next->offset) {
      struct range *n = r->next;
      r->size += n->size;
      r->next = n->next;
      free(n);
   }
   for (struct range *q = *list; q && q != r; q = q->next) {
      if (q->next == r && q->offset + q->size == r->offset) {
         q->size += r->size;
         q->next = r->next;
         free(r);
         break;
      }
   }
   pthread_mutex_unlock(&d->lock);
}

/* What is left in a heap, in pieces of any size */
static uint64_t free_bytes(struct ac_drm_device *d, struct range **list)
{
   uint64_t bytes = 0;
   pthread_mutex_lock(&d->lock);
   for (const struct range *r = *list; r; r = r->next)
      bytes += r->size;
   pthread_mutex_unlock(&d->lock);
   return bytes;
}
static uint64_t free_mib(struct ac_drm_device *d, struct range **list) { return free_bytes(d, list) >> 20; }

/* Whether to log that memory ran out: 10 times, then once in 10 s. An app that goes on without it asks thousands of
 * times a second, and Maps wrote 313,000 lines in two minutes. */
static bool tell_full(void)
{
   static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t last_s, told, untold;
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   pthread_mutex_lock(&lock);
   const bool tell = told < 10 || (uint64_t)t.tv_sec - last_s >= 10;
   const uint64_t before = tell ? untold : 0;
   if (tell)
      told++, untold = 0, last_s = (uint64_t)t.tv_sec;
   else
      untold++;
   pthread_mutex_unlock(&lock);
   if (before)
      LOG("memory ran out %llu more times\n", (unsigned long long)before);
   return tell;
}
#define LOG_FULL(...) do { if (tell_full()) LOG(__VA_ARGS__); } while (0)

/* --- buffers ----------------------------------------------------------------------------------------------- */

struct amdgpu_bo {
   uint64_t offset, size, align; /* offset: in the aperture, or from HOST_OFFSET in the host window */
   uint32_t handle;
   bool has_va;
   bool imported; /* VRAM outside the heap (a scanout surface): never given back to it */
   bool spilled;  /* asked for GTT, got VRAM, or the other way round */
};
struct amdgpu_va {
   uint64_t offset, size; /* backing it owns, when no buffer came with it */
   bool owns;
   uint64_t address;
};
static struct amdgpu_bo **bos; /* by handle */
static uint32_t nbos;
static __thread struct amdgpu_bo *pending; /* allocated, waiting for va_range_alloc to give it its address */

/* --- fences ---------------------------------------------------------------------------------------------- */

static uint64_t last_submitted, last_done;
static uint64_t *user_fences[16]; /* the winsys's user fence slots: written when a wait sees the GPU finish */
static unsigned nuser_fences;

/* Host memory on a host whose PCIe doesn't snoop (Pi 5): XNU maps HOSTALLOC cacheable even when asked to
 * write-combine (metal/device.m found the same), so the CPU's lines must reach RAM before the GPU reads them and be
 * dropped before the CPU reads what the GPU wrote. */
static void host_sync_range(const struct ac_drm_device *d, uint64_t offset, uint64_t size)
{
   const uintptr_t start = (uintptr_t)cpu_of(d, offset), end = start + size;
   for (uintptr_t a = start & ~63ull; a < end; a += 64)
      __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
}
/* all of GTT: after a wait, which can't tell what the GPU wrote */
static void host_sync(const struct ac_drm_device *d)
{
   if (!d->nhosts || (d->caps & CAP_COHERENT))
      return;
   for (unsigned i = 0; i < d->nhosts; i++)
      host_sync_range(d, HOST_OFFSET + i * HOST_SPAN, d->host[i].size);
   __asm__ volatile("dsb sy" ::: "memory");
}

static unsigned hangs; /* waits that gave up on a GPU that never got there */
unsigned ac_windfall_hangs(void) { return hangs; }

static void note_done(uint64_t done)
{
   if (done <= last_done)
      return;
   last_done = done;
   for (unsigned i = 0; i < nuser_fences; i++)
      *user_fences[i] = done;
}

/* Waits for the GPU to reach seq; timeout in ns (relative), INT64_MAX for ever. True when reached. */
static bool wait_seq(struct ac_drm_device *d, uint64_t seq, int64_t timeout_ns)
{
   if (seq <= last_done)
      return true;
   uint64_t in[2] = {seq, timeout_ns < 0 ? 0 : (uint64_t)(timeout_ns / 1000)}, out = 0;
   uint32_t n = 1;
   if (timeout_ns == INT64_MAX)
      in[1] = 60ull * 1000 * 1000; /* the kernel takes microseconds: a minute, then report a hang */
   int r = IOConnectCallScalarMethod(d->conn, SEL_WAIT, in, 2, &out, &n);
   if (out > last_done) /* what the GPU wrote to host memory, not the CPU's old lines; nothing new if it got no further */
      host_sync(d);
   pthread_mutex_lock(&d->lock);
   note_done(out);
   pthread_mutex_unlock(&d->lock);
   if (r && r != IO_TIMEOUT)
      LOG("WAIT for %llu failed: 0x%x\n", (unsigned long long)seq, r);
   if (r == IO_TIMEOUT && timeout_ns == INT64_MAX)
      __atomic_fetch_add(&hangs, 1, __ATOMIC_RELAXED), LOG("the GPU has not reached %llu after a minute (at %llu): hung?\n", (unsigned long long)seq,
          (unsigned long long)out);
   return out >= seq;
}

static int64_t rel_timeout(int64_t abs_ns)
{
   if (abs_ns == INT64_MAX)
      return INT64_MAX;
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   int64_t now = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
   return abs_ns > now ? abs_ns - now : 0;
}

/* --- freeing: amdgpu's winsys hands buffers back once they are submitted, and Linux keeps their memory until the
 * GPU is done with them; so does this, by the fence of the last submission at the time of the free. */

struct deferred {
   uint64_t offset, size, seq;
   struct deferred *next;
};
static struct deferred *deferred_head, **deferred_tail = &deferred_head;

static void release_later(struct ac_drm_device *d, uint64_t offset, uint64_t size)
{
   static int keep = -1; /* AC_WINDFALL_NOFREE=1, for debugging: never reuse memory */
   if (keep < 0)
      keep = getenv("AC_WINDFALL_NOFREE") != NULL;
   if (keep)
      return;
   pthread_mutex_lock(&d->lock);
   const uint64_t seq = last_submitted;
   if (seq > last_done) {
      struct deferred *r = malloc(sizeof(*r));
      *r = (struct deferred){offset, size, seq, NULL};
      *deferred_tail = r;
      deferred_tail = &r->next;
      pthread_mutex_unlock(&d->lock);
      return;
   }
   pthread_mutex_unlock(&d->lock);
   heap_free(d, offset, size);
}

/* Frees what the GPU has finished with; with wait, first waits for the oldest. False when nothing is deferred. */
static bool reclaim(struct ac_drm_device *d, bool wait)
{
   pthread_mutex_lock(&d->lock);
   const uint64_t oldest = deferred_head ? deferred_head->seq : 0;
   pthread_mutex_unlock(&d->lock);
   if (!oldest)
      return false;
   wait_seq(d, oldest, wait ? INT64_MAX : 0);
   for (;;) {
      pthread_mutex_lock(&d->lock);
      struct deferred *r = deferred_head;
      if (!r || r->seq > last_done) {
         pthread_mutex_unlock(&d->lock);
         return true;
      }
      deferred_head = r->next;
      if (!deferred_head)
         deferred_tail = &deferred_head;
      pthread_mutex_unlock(&d->lock);
      heap_free(d, r->offset, r->size);
      free(r);
   }
}

/* Shaders are GPU-only, but need 32-bit addresses. Where the CPU's window is small, only GPU-only VRAM below low_vram has
 * room for them: textures would fill it, and then every shader went to the few MiB of the window that a process has, until
 * there was no room for descriptors. So up to half of the first block there is theirs. */
static void keep_for_code(struct ac_drm_device *d, uint64_t *offset, uint64_t *size)
{
   uint64_t code = *size / 2 < (128ull << 20) ? *size / 2 & ~65535ull : 128ull << 20;
   if (d->code_size || !code || *offset + code > d->low_vram)
      return;
   d->code_offset = *offset;
   d->code_size = code;
   heap_free(d, *offset, code);
   LOG("%llu MiB of it for shaders\n", (unsigned long long)(code >> 20));
   *offset += code;
   *size -= code;
}

/* A block of the kernel's for that heap. VRAM comes from the client area's end; when that is full, from the part of its
 * start that the kernel keeps from Metal. */
static bool kernel_alloc(struct ac_drm_device *d, enum heap heap, uint64_t size, uint64_t *offset)
{
   uint64_t in[2] = {size, heap == HEAP_GTT ? ALLOC_HOST : heap == HEAP_HIGH ? ALLOC_HIGH : heap == HEAP_VRAM && d->split ? ALLOC_TOP : 0};
   uint32_t n = 1;
   int r = IOConnectCallScalarMethod(d->conn, SEL_ALLOC, in, 2, offset, &n);
   if (r && in[1] == ALLOC_TOP) {
      in[1] = 0, n = 1;
      r = IOConnectCallScalarMethod(d->conn, SEL_ALLOC, in, 2, offset, &n);
      d->spare |= !r;
   }
   if (!r && heap == HEAP_LOW && *offset + size > d->low_vram) { /* the low part is full: this is above it */
      n = 0;
      IOConnectCallScalarMethod(d->conn, SEL_FREE, offset, 1, NULL, &n);
      return false;
   }
   return !r;
}

/* Another block from the kernel, for a process that started small (AC_WINDFALL_STEP_MB): an app's renderer, of which
 * dozens share the card. False at the process's limit or when the kernel has none left. */
static bool heap_grow(struct ac_drm_device *d, enum heap heap, uint64_t size, uint64_t align)
{
   if (!d->step[heap])
      return false;
   const uint64_t limit = heap == HEAP_GTT ? d->gtt_size : heap == HEAP_LOW ? LOW_MOST : heap == HEAP_HIGH ? d->high_size : d->heap_size;
   uint64_t block = (size + (align > 65536 ? align : 0) + 65535) & ~65535ull;
   if (block < d->step[heap])
      block = d->step[heap];
   pthread_mutex_lock(&d->lock);
   const bool ok = d->taken[heap] + block <= limit;
   if (ok)
      d->taken[heap] += block;
   const uint64_t taken = d->taken[heap];
   pthread_mutex_unlock(&d->lock);
   if (!ok)
      return false;
   uint64_t offset = 0;
   bool have = kernel_alloc(d, heap, block, &offset);
   while (!have && heap == HEAP_HIGH && block / 2 >= size + align) { /* the card is nearly full */
      pthread_mutex_lock(&d->lock);
      d->taken[heap] -= block / 2;
      pthread_mutex_unlock(&d->lock);
      block /= 2;
      have = kernel_alloc(d, heap, block, &offset);
   }
   if (!have) {
      pthread_mutex_lock(&d->lock);
      d->taken[heap] -= block;
      pthread_mutex_unlock(&d->lock);
      return false;
   }
   LOG("%s: %llu MiB more, %llu now\n", heap == HEAP_GTT ? "GTT" : heap == HEAP_LOW ? "low VRAM" : heap == HEAP_HIGH ? "GPU-only VRAM" : "VRAM",
       (unsigned long long)(block >> 20), (unsigned long long)(taken >> 20));
   if (heap == HEAP_HIGH && block >= 2 * size + 2 * align)
      keep_for_code(d, &offset, &block);
   heap_free(d, offset, block);
   return true;
}

static bool vram_alloc(struct ac_drm_device *d, enum heap heap, uint64_t size, uint64_t align, uint64_t *offset)
{
   reclaim(d, false);
   if (heap_alloc(d, heap, size, align, offset))
      return true;
   if (heap_grow(d, heap, size, align) && heap_alloc(d, heap, size, align, offset))
      return true;
   while (!heap_alloc(d, heap, size, align, offset)) {
      if (reclaim(d, true))
         continue;
      if (heap != HEAP_VRAM || !d->split || d->spare)
         return false;
      d->spare = true;
   }
   return true;
}

/* --- syncobjs: the sequence number of the submission that signals them ----------------------------------------- */

struct syncobj {
   bool used, signaled;
   uint64_t seq; /* 0: no submission yet */
};
static struct syncobj *syncobjs;
static uint32_t nsyncobjs;

static int sync_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   (void)p;
   pthread_mutex_lock(&the_dev->lock);
   uint32_t h = 1;
   while (h < nsyncobjs && syncobjs[h].used)
      h++;
   if (h >= nsyncobjs) {
      uint32_t n = nsyncobjs ? nsyncobjs * 2 : 256;
      syncobjs = realloc(syncobjs, n * sizeof(*syncobjs));
      memset(syncobjs + nsyncobjs, 0, (n - nsyncobjs) * sizeof(*syncobjs));
      nsyncobjs = n;
      h = h ? h : 1;
   }
   syncobjs[h] = (struct syncobj){true, (flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0, 0};
   pthread_mutex_unlock(&the_dev->lock);
   *handle = h;
   return 0;
}
static int sync_destroy(struct util_sync_provider *p, uint32_t handle)
{
   (void)p;
   if (handle < nsyncobjs)
      syncobjs[handle].used = false;
   return 0;
}
static bool sync_done(uint32_t h)
{
   return h >= nsyncobjs || syncobjs[h].signaled || (syncobjs[h].seq && syncobjs[h].seq <= last_done);
}
static int sync_wait(struct util_sync_provider *p, uint32_t *handles, unsigned n, int64_t abs_ns, unsigned flags,
                     uint32_t *first)
{
   (void)p;
   const bool all = flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
   for (;;) {
      unsigned done = 0, pick = n;
      uint64_t lowest = UINT64_MAX;
      for (unsigned i = 0; i < n; i++) {
         if (sync_done(handles[i])) {
            done++;
            if (!all) {
               if (first)
                  *first = i;
               return 0;
            }
         } else if (syncobjs[handles[i]].seq && syncobjs[handles[i]].seq < lowest) {
            lowest = syncobjs[handles[i]].seq;
            pick = i;
         }
      }
      if (done == n) {
         if (first)
            *first = 0;
         return 0;
      }
      int64_t left = rel_timeout(abs_ns);
      if (pick == n) {
         /* nothing submitted yet: wait for a submission only when asked to */
         if (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
            return -EINVAL;
         if (!left)
            return -ETIME;
         usleep(100);
         continue;
      }
      if (!wait_seq(the_dev, lowest, left))
         return -ETIME;
   }
}
static int sync_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t n)
{
   (void)p;
   for (uint32_t i = 0; i < n; i++)
      if (handles[i] < nsyncobjs)
         syncobjs[handles[i]].signaled = false, syncobjs[handles[i]].seq = 0;
   return 0;
}
static int sync_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t n)
{
   (void)p;
   for (uint32_t i = 0; i < n; i++)
      if (handles[i] < nsyncobjs)
         syncobjs[handles[i]].signaled = true;
   return 0;
}
static int sync_timeline_signal(struct util_sync_provider *p, const uint32_t *h, uint64_t *points, uint32_t n)
{
   (void)points;
   return sync_signal(p, h, n);
}
static int sync_timeline_wait(struct util_sync_provider *p, uint32_t *h, uint64_t *points, unsigned n,
                              int64_t abs_ns, unsigned flags, uint32_t *first)
{
   (void)points;
   return sync_wait(p, h, n, abs_ns, flags, first);
}
static int sync_query(struct util_sync_provider *p, uint32_t *h, uint64_t *points, uint32_t n, uint32_t flags)
{
   (void)p, (void)flags;
   for (uint32_t i = 0; i < n; i++)
      points[i] = sync_done(h[i]) ? UINT64_MAX >> 1 : 0;
   return 0;
}
static int sync_transfer(struct util_sync_provider *p, uint32_t dst, uint64_t dst_point, uint32_t src,
                         uint64_t src_point, uint32_t flags)
{
   (void)p, (void)dst_point, (void)src_point, (void)flags;
   if (dst < nsyncobjs && src < nsyncobjs) {
      syncobjs[dst].signaled = syncobjs[src].signaled;
      syncobjs[dst].seq = syncobjs[src].seq;
   }
   return 0;
}
static int sync_nofd(struct util_sync_provider *p, uint32_t h, int *fd)
{
   (void)p, (void)h, (void)fd;
   return -ENOSYS;
}
static int sync_fd_to_handle(struct util_sync_provider *p, int fd, uint32_t *h)
{
   (void)p, (void)fd, (void)h;
   return -ENOSYS;
}
static int sync_import(struct util_sync_provider *p, uint32_t h, int fd)
{
   (void)p, (void)h, (void)fd;
   return -ENOSYS;
}
static void sync_finalize(struct util_sync_provider *p)
{
   (void)p;
}
static struct util_sync_provider *sync_clone(struct util_sync_provider *p)
{
   return p;
}

/* --- tiling: what amdgpu writes at start-up (gfx_8_0_d.h offsets, checked against amdgpu on the Astra's Linux) */

/* The Pi module's own register mapping (root), for a kernel without WF_CAP_IDS: the PCIe1 function whose BAR 5
 * (AC_WINDFALL_REGS_BAR) maps, which is the GPU's register BAR and not its HDMI audio's. */
static bool map_pcie1_registers(uint64_t *addr)
{
   const unsigned bar = getenv("AC_WINDFALL_REGS_BAR") ? strtoul(getenv("AC_WINDFALL_REGS_BAR"), NULL, 0) : 5;
   io_object_t it = 0, s;
   if (IOServiceGetMatchingServices(0, IOServiceMatching("WindfallPCIDevice"), &it))
      return false;
   bool ok = false;
   while (!ok && (s = IOIteratorNext(it))) {
      io_connect_t c = 0;
      uint64_t size = 0;
      if (!IOServiceOpen(s, mach_task_self_, 0, &c))
         ok = !IOConnectMapMemory64(c, bar, mach_task_self_, addr, &size, 1) && size >= (256u << 10);
      IOObjectRelease(s);
   }
   IOObjectRelease(it);
   return ok;
}

static void program_tiling(struct ac_drm_device *d)
{
   if (geteuid() != 0)
      return;
   struct amdgpu_gpu_info gi;
   if (replay("query_gpu_info", 0, 0, 0, &gi, sizeof(gi)))
      return;
   uint64_t addr = 0, size = 0;
   if (IOConnectMapMemory64(d->conn, 1, mach_task_self_, &addr, &size, 1) && !map_pcie1_registers(&addr)) {
      LOG("cannot map the registers to program tiling\n");
      return;
   }
   volatile uint32_t *regs = (volatile uint32_t *)(uintptr_t)addr;
   unsigned changed = 0;
   /* Write every entry, even equal ones: until rewritten, the CB acts on a stale table here and
    * writes render targets linearly though the registers read 1D-tiled (m13-replay1). */
   for (unsigned i = 0; i < 32; i++)
      changed += regs[0x2644 + i] != gi.gb_tile_mode[i], regs[0x2644 + i] = gi.gb_tile_mode[i];
   for (unsigned i = 0; i < 16; i++)
      changed += regs[0x2664 + i] != gi.gb_macro_tile_mode[i], regs[0x2664 + i] = gi.gb_macro_tile_mode[i];
   uint32_t addr_config = regs[0x263e];
   LOG("tiling: 48 registers written, %u differed; GB_ADDR_CONFIG 0x%08x (amdgpu 0x%08x)\n", changed, addr_config,
       gi.gb_addr_cfg);
}

/* Two kinds of surface still go wrong here and not under Linux's amdgpu, so radeonsi is told to avoid them (it reads
 * AMD_DEBUG before it opens the device, hence before main):
 * - DCC compression: tiled textures read back scrambled, every time (boot 18, m13-render5), even without SDMA;
 *   AC_WINDFALL_DCC=1 keeps it.
 * - 2D (macro) tiling: a cleared texture keeps 7 of its tiles unwritten (boots 19-20); AC_WINDFALL_2D=1 keeps it. */
__attribute__((constructor)) static void avoid_broken_surfaces(void)
{
   /* Polaris only: Navi's tiling (swizzle modes) needs no tables, and it starts with everything on */
   io_object_t svc = find_accelerator();
   io_connect_t conn = 0;
   if (svc && !IOServiceOpen(svc, mach_task_self_, 0, &conn)) {
      uint64_t info[9] = {0};
      uint32_t n = 9;
      const bool gfx10 = !IOConnectCallScalarMethod(conn, SEL_INFO, NULL, 0, info, &n) && n >= 9 && (info[8] & CAP_GFX10);
      IOServiceClose(conn);
      if (gfx10)
         return;
   }
   const char *was = getenv("AMD_DEBUG");
   char flags[256];
   snprintf(flags, sizeof(flags), "%s%s%s", was ? was : "", getenv("AC_WINDFALL_DCC") ? "" : ",nodcc",
            getenv("AC_WINDFALL_2D") ? "" : ",no2d");
   setenv("AMD_DEBUG", flags[0] == ',' ? flags + 1 : flags, 1);
}

/* ------------------------------------------------------------------------------------------- ac_linux_drm.h */

int ac_drm_device_initialize(int fd, bool is_virtio, uint32_t *major, uint32_t *minor, ac_drm_device **out)
{
   (void)is_virtio;
   if (the_dev) {
      *major = 3, *minor = 64;
      *out = the_dev;
      return 0;
   }
   struct ac_drm_device *d = calloc(1, sizeof(*d));
   pthread_mutex_init(&d->lock, NULL);
   d->fd = fd;
   io_object_t svc = find_accelerator();
   if (!svc || IOServiceOpen(svc, mach_task_self_, 0, &d->conn)) {
      LOG("no WindfallAccelerator\n");
      return -ENODEV;
   }
   uint64_t info[9] = {0};
   uint32_t n = 9;
   if (IOConnectCallScalarMethod(d->conn, SEL_INFO, NULL, 0, info, &n) || !info[0]) {
      LOG("the GPU is not running: run 'windfall-amdgpu gfx-init' first\n");
      return -ENODEV;
   }
   d->fb_mc = info[3];
   d->client_offset = info[4];
   d->aperture_size = info[1];
   d->vram_size = info[2] << 20;
   d->caps = n >= 9 ? (uint32_t)info[8] : CAP_HOST_WINDOW | CAP_COHERENT; /* before ABI 1: the Altra's kext */
   LOG("kernel: INFO gave %u values, ABI %llu, capabilities 0x%x\n", n, (unsigned long long)(n >= 9 ? info[7] : 0),
       d->caps);
   /* Altra (coherent host): a gathered write with a gap in it puts 0x01010101 in the gap and loses the word after it
    * (test/vram_store.c), so a plain mapping, 456 MB/s. Elsewhere write-combined. */
   uint32_t map_opt = getenv("AC_WINDFALL_MAP") ? strtoul(getenv("AC_WINDFALL_MAP"), NULL, 0)
                      : d->caps & CAP_COHERENT ? 0 : 0x400;
   d->plain_map = !map_opt;
   uint64_t addr = 0, size = 0;
   if (IOConnectMapMemory64(d->conn, 0, mach_task_self_, &addr, &size, 1 | map_opt)) {
      LOG("cannot map VRAM\n");
      return -ENOMEM;
   }
   d->aperture = (uint8_t *)(uintptr_t)addr;
   if (size < d->aperture_size)
      d->aperture_size = size;
   vram_fixup_install(d->aperture, size); /* Device memory: unaligned accesses and DC ZVA need help */
   /* The CPU's window into VRAM: all of it on the Altra, 256 MiB on the Pi 5, which the desktop and Metal share;
    * there a small heap the CPU reaches, and the rest of this process's VRAM above the window (GPU-only). */
   const bool small = d->aperture_size <= (256ull << 20);
   d->heap_size = (getenv("AC_WINDFALL_HEAP_MB") ? strtoull(getenv("AC_WINDFALL_HEAP_MB"), NULL, 0) : small ? 64 : 1024)
                  << 20;
   /* An app's renderer starts with little and grows (heap_grow); only on a coherent host, since host_sync goes over GTT
    * as one block */
   const char *step = d->caps & CAP_COHERENT ? getenv("AC_WINDFALL_STEP_MB") : NULL;
   const char *gtt_step = d->caps & CAP_COHERENT ? getenv("AC_WINDFALL_GTT_STEP_MB") : NULL;
   d->step[HEAP_VRAM] = step ? strtoull(step, NULL, 0) << 20 : 0;
   d->step[HEAP_GTT] = gtt_step ? strtoull(gtt_step, NULL, 0) << 20 : 0;
   if (!getenv("AC_WINDFALL_HEAP_MB") && info[5] < d->heap_size * 2)
      d->heap_size = 16ull << 20; /* a stock Mac's dock: 32 MiB of the window for every process; what is mapped can be GTT */
   if (d->step[HEAP_VRAM] > d->heap_size)
      d->step[HEAP_VRAM] = 0;
   uint64_t first = d->step[HEAP_VRAM] ? d->step[HEAP_VRAM] : d->heap_size;
   uint64_t high = (getenv("AC_WINDFALL_HIGH_MB") ? strtoull(getenv("AC_WINDFALL_HIGH_MB"), NULL, 0) : 1024) << 20;
   bool have_high = false;
   /* AC_WINDFALL_HIGH_STEP_MB: that much at a time, up to what the card has. Blender's EEVEE needs 8 GiB, a small window none. */
   const char *high_step = getenv("AC_WINDFALL_HIGH_STEP_MB");
   if (high_step && atoi(high_step) > 0 && high && (info[2] << 20) > d->aperture_size) {
      const uint64_t most = (info[2] << 20) - d->aperture_size;
      d->high_size = high < most ? high : most;
      d->step[HEAP_HIGH] = strtoull(high_step, NULL, 0) << 20;
   } else if (high && (info[2] << 20) > d->aperture_size)
      for (;; high /= 2) { /* other processes have some: less is better than none */
         uint64_t in[2] = {high, ALLOC_HIGH};
         n = 1;
         have_high = !IOConnectCallScalarMethod(d->conn, SEL_ALLOC, in, 2, &d->high_offset, &n);
         if (have_high || high < (256ull << 20))
            break;
      }
   if (have_high) {
      d->high_size = high;
      high_free_list = calloc(1, sizeof(*high_free_list));
      *high_free_list = (struct range){d->high_offset, high, NULL};
      LOG("%llu MiB of GPU-only VRAM at +%llu MiB\n", (unsigned long long)(high >> 20),
          (unsigned long long)(d->high_offset >> 20));
   }
   /* GTT: a block of the host window, when the kext has one (AC_WINDFALL_GTT_MB, 0 for none) */
   uint64_t host[2] = {0}, gtt = (getenv("AC_WINDFALL_GTT_MB") ? strtoull(getenv("AC_WINDFALL_GTT_MB"), NULL, 0) : 128) << 20;
   n = 2;
   if (gtt && (d->caps & CAP_HOST_WINDOW) && !IOConnectCallScalarMethod(d->conn, SEL_HOST, NULL, 0, host, &n) && host[1] &&
       !IOConnectMapMemory64(d->conn, 3, mach_task_self_, &addr, &size, 1)) {
      if (d->step[HEAP_GTT] > gtt)
         d->step[HEAP_GTT] = 0;
      uint64_t first_gtt = d->step[HEAP_GTT] ? d->step[HEAP_GTT] : gtt;
      const uint64_t least = first_gtt < (16ull << 20) ? first_gtt : 16ull << 20;
      uint64_t want[2] = {first_gtt, ALLOC_HOST}, off = 0;
      bool none = true;
      /* Other processes share the window: less of it is better than none. On a Mac the share of one that has ended comes
       * back a second later, so wait for that. */
      for (unsigned waited = 0; none && waited < 30; ++waited) {
         if (waited)
            usleep(100000);
         for (want[0] = first_gtt; want[0] >= least; want[0] /= 2) {
            n = 1;
            none = IOConnectCallScalarMethod(d->conn, SEL_ALLOC, want, 2, &off, &n) != 0;
            if (!none)
               break;
         }
      }
      if (!none && want[0] < first_gtt) {
         first_gtt = want[0];
         if (!d->step[HEAP_GTT])
            gtt = first_gtt;
      }
      if (none) {
         LOG("no %llu MiB in the host window for GTT\n", (unsigned long long)(first_gtt >> 20));
      } else {
         d->host[0].cpu = (uint8_t *)(uintptr_t)addr;
         d->host[0].mc = host[0];
         d->host[0].size = gtt;
         d->nhosts = 1;
         d->gtt_size = d->gtt_block = gtt;
         gtt_free_list = calloc(1, sizeof(*gtt_free_list));
         *gtt_free_list = (struct range){off, first_gtt, NULL};
         d->taken[HEAP_GTT] = first_gtt;
         LOG("GTT: %llu MiB of host RAM at 0x%llx\n", (unsigned long long)(first_gtt >> 20),
             (unsigned long long)mc_of(d, off));
      }
   } else if (gtt && (d->caps & CAP_HOSTALLOC)) {
      /* no host window (Pi 5): HOSTALLOC regions of contiguous RAM, at most 32 MiB together. Once the desktop has run
       * a while a big one may not be free, so several smaller ones, down to 2 MiB. The kernel has 16 for everyone. */
      if (gtt > (32ull << 20))
         gtt = 32ull << 20;
      for (uint64_t block = gtt; block >= (2ull << 20) && d->nhosts < HOST_BLOCKS && d->gtt_size < gtt;) {
         uint64_t out[2] = {0};
         n = 2;
         if (d->gtt_size + block > gtt || IOConnectCallScalarMethod(d->conn, SEL_HOSTALLOC, &block, 1, out, &n)) {
            block >>= 1;
            continue;
         }
         /* where 32-bit buffers are in GTT, all of it needs the same upper half */
         const bool apart = d->nhosts && !(d->caps & CAP_GFX10) && low32(d) && out[0] >> 32 != d->host[0].mc >> 32;
         if (apart || IOConnectMapMemory64(d->conn, MAP_HOSTALLOC + (uint32_t)out[1], mach_task_self_, &addr, &size, 1)) {
            n = 0;
            IOConnectCallScalarMethod(d->conn, SEL_HOSTFREE, &out[1], 1, NULL, &n);
            break;
         }
         /* the kernel hands out regions that others gave back, also larger ones: all of it is ours then */
         const uint64_t got = size > gtt - d->gtt_size ? gtt - d->gtt_size : size;
         const unsigned i = d->nhosts++;
         d->host[i].cpu = (uint8_t *)(uintptr_t)addr;
         d->host[i].mc = out[0];
         d->host[i].size = got;
         d->gtt_size += got;
         if (got > d->gtt_block)
            d->gtt_block = got;
         heap_free(d, HOST_OFFSET + i * HOST_SPAN, got);
         LOG("GTT: %llu MiB of host RAM (HOSTALLOC) at bus 0x%llx\n", (unsigned long long)(got >> 20),
             (unsigned long long)out[0]);
      }
      if (!d->nhosts)
         LOG("no host RAM for GTT (HOSTALLOC): GTT buffers go to VRAM\n");
   }
   if (!d->nhosts)
      LOG("no GTT: GTT buffers go to VRAM (kernel capabilities 0x%x)\n", d->caps);
   d->sync = (struct util_sync_provider){
      .create = sync_create, .destroy = sync_destroy, .handle_to_fd = sync_nofd, .fd_to_handle = sync_fd_to_handle,
      .import_sync_file = sync_import, .export_sync_file = sync_nofd, .wait = sync_wait, .reset = sync_reset,
      .signal = sync_signal, .timeline_signal = sync_timeline_signal, .timeline_wait = sync_timeline_wait,
      .query = sync_query, .transfer = sync_transfer, .finalize = sync_finalize, .clone = sync_clone,
   };
   the_dev = d;
   if (d->caps & CAP_GFX10) {
      if (!describe_navi(d->gtt_size, &d->low_vram))
         return -ENODEV;
   } else {
      load_replies();
      program_tiling(d);
   }
   d->split = d->low_vram && info[4] + info[5] > d->low_vram;
   bool have = kernel_alloc(d, HEAP_VRAM, first, &d->heap_offset);
   /* Other processes have most of the window (on the Pi 5 with the third app): a smaller heap is better than no card */
   for (const uint64_t less = first / 8; !have && !d->step[HEAP_VRAM] && first - less >= HEAP_LEAST;) {
      first -= less;
      have = kernel_alloc(d, HEAP_VRAM, first, &d->heap_offset);
   }
   if (!d->step[HEAP_VRAM])
      d->heap_size = first;
   if (!have) {
      LOG("no %llu MiB of VRAM for this process\n", (unsigned long long)(first >> 20));
      return -ENOMEM;
   }
   d->taken[HEAP_VRAM] = first;
   heap_free(d, d->heap_offset, first);
   if (d->split) {
      d->step[HEAP_LOW] = 8ull << 20;
      if (!heap_grow(d, HEAP_LOW, d->step[HEAP_LOW], 0)) {
         /* as when it runs out later: host memory has 32-bit addresses too, if the window is below 4 GiB */
         LOG("no VRAM with 32-bit addresses left for this process\n");
         if (!d->nhosts || d->host[0].mc >> 32)
            return -ENOMEM;
      }
   } else if (!d->low_vram && ((d->fb_mc + d->heap_offset) >> 32) != ((d->fb_mc + d->heap_offset + first - 1) >> 32)) {
      LOG("warning: the heap crosses a 4 GiB boundary; 32-bit addresses may break\n");
   }
   LOG("VRAM at MC 0x%llx; this process has %llu MiB at +%llu MiB\n", (unsigned long long)d->fb_mc,
       (unsigned long long)(first >> 20), (unsigned long long)(d->heap_offset >> 20));
   *major = 3, *minor = 64; /* the amdgpu interface recorded on Linux: DRM 3.64 */
   *out = d;
   return 0;
}

struct util_sync_provider *ac_drm_device_get_sync_provider(ac_drm_device *dev) { return &dev->sync; }
uintptr_t ac_drm_device_get_cookie(ac_drm_device *dev) { return (uintptr_t)dev; }
void ac_drm_device_deinitialize(ac_drm_device *dev) { (void)dev; }
int ac_drm_device_get_fd(ac_drm_device *dev) { return dev->fd; }

int ac_drm_bo_set_metadata(ac_drm_device *dev, uint32_t h, struct amdgpu_bo_metadata *info)
{
   (void)dev, (void)h, (void)info;
   return 0;
}
int ac_drm_bo_query_info(ac_drm_device *dev, uint32_t h, struct amdgpu_bo_info *info)
{
   pthread_mutex_lock(&dev->lock);
   const struct amdgpu_bo *b = h < nbos ? bos[h] : NULL;
   pthread_mutex_unlock(&dev->lock);
   if (!b)
      return -ENOENT;
   /* no tiling metadata: an import is linear */
   memset(info, 0, sizeof(*info));
   info->alloc_size = b->size;
   info->phys_alignment = b->align;
   info->preferred_heap = b->offset >= HOST_OFFSET ? AMDGPU_GEM_DOMAIN_GTT : AMDGPU_GEM_DOMAIN_VRAM;
   return 0;
}
int ac_drm_bo_wait_for_idle(ac_drm_device *dev, ac_drm_bo bo, uint64_t timeout_ns, bool *busy)
{
   (void)bo;
   *busy = !wait_seq(dev, last_submitted, timeout_ns > INT64_MAX ? INT64_MAX : (int64_t)timeout_ns);
   return 0;
}

int ac_drm_bo_va_op(ac_drm_device *dev, uint32_t h, uint64_t offset, uint64_t size, uint64_t addr, uint64_t flags,
                    uint32_t ops)
{
   return ac_drm_bo_va_op_raw(dev, h, offset, size, addr, flags, ops);
}
int ac_drm_bo_va_op_raw(ac_drm_device *dev, uint32_t h, uint64_t offset, uint64_t size, uint64_t addr,
                        uint64_t flags, uint32_t ops)
{
   (void)size, (void)flags;
   /* No page tables of its own: a buffer can only be "mapped" at its VRAM's address, or at its low one on Navi 22. */
   if (ops == AMDGPU_VA_OP_MAP && h < nbos && bos[h] && mc_of(dev, bos[h]->offset) + offset != addr &&
       !(addr < dev->low_vram && bos[h]->offset + offset == addr)) {
      LOG("buffer %u is at 0x%llx, not at 0x%llx\n", h, (unsigned long long)mc_of(dev, bos[h]->offset),
          (unsigned long long)addr);
      return -EINVAL;
   }
   return 0;
}
int ac_drm_bo_va_op_raw2(ac_drm_device *dev, uint32_t h, uint64_t offset, uint64_t size, uint64_t addr,
                         uint64_t flags, uint32_t ops, uint32_t tl_out, uint64_t tl_point, uint64_t in_handles,
                         uint32_t n_in)
{
   (void)tl_out, (void)tl_point, (void)in_handles, (void)n_in;
   return ac_drm_bo_va_op_raw(dev, h, offset, size, addr, flags, ops);
}

int ac_drm_cs_ctx_create2(ac_drm_device *dev, uint32_t priority, uint32_t *ctx_id)
{
   static uint32_t next = 1;
   (void)dev, (void)priority;
   *ctx_id = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
   return 0;
}
int ac_drm_cs_ctx_free(ac_drm_device *dev, uint32_t ctx_id)
{
   (void)dev, (void)ctx_id;
   return 0;
}
int ac_drm_cs_ctx_stable_pstate(ac_drm_device *dev, uint32_t ctx_id, uint32_t op, uint32_t flags, uint32_t *out)
{
   (void)dev, (void)ctx_id, (void)op, (void)flags;
   if (out)
      *out = 0;
   return 0;
}
int ac_drm_cs_query_reset_state2(ac_drm_device *dev, uint32_t ctx_id, uint64_t *flags)
{
   (void)dev, (void)ctx_id;
   *flags = 0;
   return 0;
}
int ac_drm_cs_query_fence_status(ac_drm_device *dev, uint32_t ctx_id, uint32_t ip_type, uint32_t ip_instance,
                                 uint32_t ring, uint64_t seq, uint64_t timeout_ns, uint64_t flags, uint32_t *expired)
{
   (void)ctx_id, (void)ip_type, (void)ip_instance, (void)ring;
   int64_t t = timeout_ns > INT64_MAX ? INT64_MAX : (int64_t)timeout_ns;
   if (flags & AMDGPU_QUERY_FENCE_TIMEOUT_IS_ABSOLUTE)
      t = rel_timeout(t);
   *expired = wait_seq(dev, seq, t);
   return 0;
}

int ac_drm_cs_create_syncobj2(ac_drm_device *dev, uint32_t flags, uint32_t *handle)
{
   return sync_create(&dev->sync, flags, handle);
}
int ac_drm_cs_destroy_syncobj(ac_drm_device *dev, uint32_t handle) { return sync_destroy(&dev->sync, handle); }
int ac_drm_cs_syncobj_wait(ac_drm_device *dev, uint32_t *handles, unsigned n, int64_t timeout_nsec, unsigned flags,
                           uint32_t *first)
{
   return sync_wait(&dev->sync, handles, n, timeout_nsec, flags, first);
}
int ac_drm_cs_syncobj_query2(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned n, uint32_t flags)
{
   return sync_query(&dev->sync, handles, points, n, flags);
}
int ac_drm_cs_import_syncobj(ac_drm_device *dev, int fd, uint32_t *handle)
{
   (void)dev, (void)fd, (void)handle;
   return -ENOSYS;
}
int ac_drm_cs_syncobj_export_sync_file(ac_drm_device *dev, uint32_t h, int *fd)
{
   (void)dev, (void)h, (void)fd;
   return -ENOSYS;
}
int ac_drm_cs_syncobj_import_sync_file(ac_drm_device *dev, uint32_t h, int fd)
{
   (void)dev, (void)h, (void)fd;
   return -ENOSYS;
}
int ac_drm_cs_syncobj_export_sync_file2(ac_drm_device *dev, uint32_t h, uint64_t point, uint32_t flags, int *fd)
{
   (void)dev, (void)h, (void)point, (void)flags, (void)fd;
   return -ENOSYS;
}
int ac_drm_cs_syncobj_transfer(ac_drm_device *dev, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point,
                               uint32_t flags)
{
   return sync_transfer(&dev->sync, dst, dst_point, src, src_point, flags);
}
int ac_drm_cs_syncobj_timeline_wait(ac_drm_device *dev, uint32_t *handles, uint64_t *points, unsigned n,
                                    int64_t timeout_nsec, unsigned flags, uint32_t *first)
{
   return sync_timeline_wait(&dev->sync, handles, points, n, timeout_nsec, flags, first);
}

/* The user fence goes in the context's fence buffer, one 64-bit slot per offset unit, as amdgpu's ABI has it. */
void ac_drm_cs_chunk_fence_info_to_data(uint32_t bo_handle, uint64_t offset, struct drm_amdgpu_cs_chunk_data *data)
{
   data->fence_data.handle = bo_handle;
   data->fence_data.offset = offset * sizeof(uint64_t);
}

/* What the CPU wrote to host memory for this submission: the IBs and the buffers on its list, which is complete because
 * has_vm_always_valid is off here. The whole block at every submission took a fifth of the submit thread's time. */
static void host_sync_submit(ac_drm_device *dev, int nchunks, const struct drm_amdgpu_cs_chunk *chunks)
{
   if (!dev->nhosts || (dev->caps & CAP_COHERENT))
      return;
   static int whole = -1; /* AC_WINDFALL_SYNC_ALL=1, to compare: the whole block each time */
   if (whole < 0)
      whole = getenv("AC_WINDFALL_SYNC_ALL") != NULL;
   bool listed = false;
   for (int i = 0; i < nchunks && !whole; i++) {
      const void *data = (const void *)(uintptr_t)chunks[i].chunk_data;
      if (chunks[i].chunk_id == AMDGPU_CHUNK_ID_IB) {
         const struct drm_amdgpu_cs_chunk_ib *ib = data;
         for (unsigned h = 0; h < dev->nhosts; h++)
            if (ib->va_start >= dev->host[h].mc && ib->va_start + ib->ib_bytes <= dev->host[h].mc + dev->host[h].size)
               host_sync_range(dev, HOST_OFFSET + h * HOST_SPAN + (ib->va_start - dev->host[h].mc), ib->ib_bytes);
      } else if (chunks[i].chunk_id == AMDGPU_CHUNK_ID_BO_HANDLES) {
         const struct drm_amdgpu_bo_list_in *list = data;
         const struct drm_amdgpu_bo_list_entry *e = (const void *)(uintptr_t)list->bo_info_ptr;
         listed = true;
         pthread_mutex_lock(&dev->lock); /* bos may move while another thread makes a buffer */
         for (uint32_t k = 0; k < list->bo_number; k++) {
            const struct amdgpu_bo *b = e[k].bo_handle < nbos ? bos[e[k].bo_handle] : NULL;
            if (b && b->offset >= HOST_OFFSET)
               host_sync_range(dev, b->offset, b->size);
         }
         pthread_mutex_unlock(&dev->lock);
      }
   }
   if (listed)
      __asm__ volatile("dsb sy" ::: "memory");
   else
      host_sync(dev);
}

/* For a renderer that publishes frames before the GPU has finished them: the fence of the newest submission, and a wait
 * for one. */
uint64_t ac_windfall_submitted(void)
{
   pthread_mutex_lock(&the_dev->lock);
   const uint64_t seq = last_submitted;
   pthread_mutex_unlock(&the_dev->lock);
   return seq;
}
bool ac_windfall_wait(uint64_t seq) { return wait_seq(the_dev, seq, INT64_MAX); }
/* Only asks. It doesn't record the answer: the winsys would then read buffers host_sync() hasn't been over. */
bool ac_windfall_done(uint64_t seq)
{
   if (seq <= last_done)
      return true;
   uint64_t in[2] = {seq, 0}, out = 0;
   uint32_t n = 1;
   (void)IOConnectCallScalarMethod(the_dev->conn, SEL_WAIT, in, 2, &out, &n);
   return out >= seq;
}

int ac_drm_cs_submit_raw2(ac_drm_device *dev, uint32_t ctx_id, uint32_t bo_list, int nchunks,
                          struct drm_amdgpu_cs_chunk *chunks, uint64_t *seq_no)
{
   (void)ctx_id, (void)bo_list;
   uint64_t seq = 0;
   uint32_t *signal = NULL;
   unsigned nsignal = 0;
   for (int i = 0; i < nchunks; i++) {
      struct drm_amdgpu_cs_chunk *c = &chunks[i];
      void *data = (void *)(uintptr_t)c->chunk_data;
      if (c->chunk_id == AMDGPU_CHUNK_ID_FENCE) {
         struct drm_amdgpu_cs_chunk_fence *f = data;
         if (f->handle < nbos && bos[f->handle] && nuser_fences < 16) {
            uint64_t *slot = (uint64_t *)(cpu_of(dev, bos[f->handle]->offset) + f->offset);
            bool known = false;
            for (unsigned k = 0; k < nuser_fences; k++)
               known |= user_fences[k] == slot;
            if (!known)
               user_fences[nuser_fences++] = slot;
         }
      } else if (c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_OUT || c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL) {
         /* both start with the handle; the timeline form is 16 bytes, the plain one 8 */
         unsigned stride = c->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_OUT ? 8 : 16;
         unsigned count = c->length_dw * 4 / stride;
         signal = realloc(signal, (nsignal + count) * sizeof(*signal));
         for (unsigned k = 0; k < count; k++)
            signal[nsignal++] = *(uint32_t *)((uint8_t *)data + k * stride);
      }
   }
   /* CPU stores to the VRAM aperture are Device-GRE: posted, and can still be in flight when the kext flushes the
    * HDP and rings the doorbell, so the GPU read descriptors as stale VRAM (boot 30). A barrier, then a read through
    * the aperture, which on PCIe cannot pass the earlier writes, lands them first. */
   __asm__ volatile("dsb sy" ::: "memory");
   (void)*(volatile uint32_t *)dev->aperture;
   __asm__ volatile("dsb sy" ::: "memory");
   host_sync_submit(dev, nchunks, chunks);
   static int urgent = -1; /* WF_SUBMIT_URGENT: malum_gpud sets it when it draws the screen; =0, to compare: an app's turn */
   if (urgent < 0)
      urgent = getenv("AC_WINDFALL_URGENT") && atoi(getenv("AC_WINDFALL_URGENT"));
   /* This process's submissions run in order, so input dependencies are already met. */
   for (int i = 0; i < nchunks; i++) {
      if (chunks[i].chunk_id != AMDGPU_CHUNK_ID_IB)
         continue;
      struct drm_amdgpu_cs_chunk_ib *ib = (void *)(uintptr_t)chunks[i].chunk_data;
      if (ib->flags & AMDGPU_IB_FLAG_CE) {
         LOG("a constant engine IB: not supported\n");
         free(signal);
         return -EINVAL;
      }
      uint64_t in[3] = {ib->va_start, ib->ib_bytes / 4, urgent}, out = 0;
      uint32_t n = 1;
      int r;
      /* a full ring, or too many of this process's held (kIOReturnBusy), drains as the GPU works: wait for it, up to the hang timeout */
      for (int tries = 0; (r = IOConnectCallScalarMethod(dev->conn, SEL_SUBMIT, in, 3, &out, &n)) == IO_BUSY &&
                          tries < 60000; tries++) {
         usleep(1000);
         n = 1;
      }
      if (r) {
         LOG("SUBMIT of %u dwords at 0x%llx failed: 0x%x\n", ib->ib_bytes / 4, (unsigned long long)ib->va_start, r);
         free(signal);
         return -EIO;
      }
      seq = out;
   }
   pthread_mutex_lock(&dev->lock);
   if (seq > last_submitted)
      last_submitted = seq;
   for (unsigned k = 0; k < nsignal; k++)
      if (signal[k] < nsyncobjs)
         syncobjs[signal[k]].seq = seq, syncobjs[signal[k]].signaled = false;
   pthread_mutex_unlock(&dev->lock);
   free(signal);
   *seq_no = seq;
   static int sync = -1; /* AC_WINDFALL_SYNC=1, for debugging: each submission finishes before the next is made */
   if (sync < 0)
      sync = getenv("AC_WINDFALL_SYNC") != NULL;
   if (sync)
      wait_seq(dev, seq, INT64_MAX);
   return 0;
}

/* --- queries -------------------------------------------------------------------------------------------------- */

/* Whether the recording's memory sizes are replaced by what this process has: on a host whose CPU window into VRAM
 * is small (Pi 5), radeonsi must not think it can map all of VRAM. The Altra keeps Linux's answers. */
static bool own_memory_sizes(const struct ac_drm_device *d)
{
   return d->high_size || d->aperture_size <= (256ull << 20);
}
static void set_heap(struct drm_amdgpu_heap_info *h, uint64_t size)
{
   *h = (struct drm_amdgpu_heap_info){.total_heap_size = size, .usable_heap_size = size, .max_allocation = size};
}
int ac_drm_query_info(ac_drm_device *dev, unsigned id, unsigned size, void *value)
{
   int r = replay("query_info", id, size, 0, value, size);
   if (!own_memory_sizes(dev)) {
      /* A plain mapping is slow: with less than all of VRAM CPU-visible, radeonsi writes large buffers and shaders to
       * GTT and has the card copy them. */
      if (!r && dev->plain_map && id == AMDGPU_INFO_MEMORY && size >= sizeof(struct drm_amdgpu_memory_info))
         set_heap(&((struct drm_amdgpu_memory_info *)value)->cpu_accessible_vram, dev->heap_size / 2);
      if (!r && dev->plain_map && id == AMDGPU_INFO_VRAM_GTT && size >= sizeof(struct drm_amdgpu_info_vram_gtt))
         ((struct drm_amdgpu_info_vram_gtt *)value)->vram_cpu_accessible_size = dev->heap_size / 2;
      return r;
   }
   if (id == AMDGPU_INFO_MEMORY && size >= sizeof(struct drm_amdgpu_memory_info)) {
      struct drm_amdgpu_memory_info *m = value;
      set_heap(&m->vram, dev->heap_size + dev->high_size);
      set_heap(&m->cpu_accessible_vram, dev->heap_size);
      set_heap(&m->gtt, dev->gtt_size);
      return 0;
   }
   if (id == AMDGPU_INFO_VRAM_GTT && size >= sizeof(struct drm_amdgpu_info_vram_gtt)) {
      struct drm_amdgpu_info_vram_gtt *v = value;
      v->vram_size = dev->heap_size + dev->high_size;
      v->vram_cpu_accessible_size = dev->heap_size;
      v->gtt_size = dev->gtt_size;
      return 0;
   }
   return r;
}
int ac_drm_read_mm_registers(ac_drm_device *dev, unsigned off, unsigned count, uint32_t instance, uint32_t flags,
                             uint32_t *values)
{
   (void)dev;
   return replay("read_mm_registers", off, count, (uint64_t)instance << 32 | flags, values, count * 4);
}
int ac_drm_query_hw_ip_count(ac_drm_device *dev, unsigned type, uint32_t *count)
{
   (void)dev;
   /* Only the GFX ring is ours: no compute rings, SDMA or video engines. */
   *count = type == AMDGPU_HW_IP_GFX;
   return 0;
}
int ac_drm_query_hw_ip_info(ac_drm_device *dev, unsigned type, unsigned inst, struct drm_amdgpu_info_hw_ip *info)
{
   (void)dev;
   int r = replay("query_hw_ip_info", type, inst, 0, info, sizeof(*info));
   if (type != AMDGPU_HW_IP_GFX)
      info->available_rings = 0;
   return r;
}
int ac_drm_query_firmware_version(ac_drm_device *dev, unsigned fw, unsigned inst, unsigned idx, uint32_t *version,
                                  uint32_t *feature)
{
   (void)dev;
   uint32_t both[2] = {0, 0};
   int r = replay("query_firmware_version", fw, inst, idx, both, sizeof(both));
   *version = both[0], *feature = both[1];
   return r;
}
int ac_drm_query_uq_fw_area_info(ac_drm_device *dev, unsigned type, unsigned inst,
                                 struct drm_amdgpu_info_uq_metadata *info)
{
   (void)dev, (void)type, (void)inst, (void)info;
   return -EINVAL; /* no user queues */
}
int ac_drm_query_gpu_info(ac_drm_device *dev, struct amdgpu_gpu_info *info)
{
   (void)dev;
   return replay("query_gpu_info", 0, 0, 0, info, sizeof(*info));
}
int ac_drm_query_heap_info(ac_drm_device *dev, uint32_t heap, uint32_t flags, struct amdgpu_heap_info *info)
{
   (void)dev;
   memset(info, 0, sizeof(*info));
   if (own_memory_sizes(dev)) {
      info->heap_size = heap == AMDGPU_GEM_DOMAIN_GTT                       ? dev->gtt_size
                        : flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED ? dev->heap_size
                                                                        : dev->heap_size + dev->high_size;
      info->max_allocation = info->heap_size;
      return 0;
   }
   if (replay("query_heap_info", heap, flags, 0, info, sizeof(*info)))
      info->heap_size = dev->heap_size; /* not recorded: say what this process has */
   return 0;
}
int ac_drm_query_sensor_info(ac_drm_device *dev, unsigned type, unsigned size, void *value)
{
   (void)dev, (void)type, (void)size, (void)value;
   return -EINVAL; /* no power management reporting here */
}
int ac_drm_query_video_caps_info(ac_drm_device *dev, unsigned cap, unsigned size, void *value)
{
   (void)dev, (void)cap;
   memset(value, 0, size); /* no video engines */
   return 0;
}
int ac_drm_query_gpuvm_fault_info(ac_drm_device *dev, unsigned size, void *value)
{
   (void)dev;
   memset(value, 0, size);
   return 0;
}
int ac_drm_vm_reserve_vmid(ac_drm_device *dev, uint32_t flags)
{
   (void)dev, (void)flags;
   return 0;
}
int ac_drm_vm_unreserve_vmid(ac_drm_device *dev, uint32_t flags)
{
   (void)dev, (void)flags;
   return 0;
}
const char *ac_drm_get_marketing_name(ac_drm_device *dev)
{
   static char name[128];
   (void)dev;
   if (!name[0] && replay("get_marketing_name", 0, 0, 0, name, sizeof(name) - 1))
      return NULL;
   return name;
}
/* On Navi 22 those that ask for VRAM stay there: its start has 32-bit addresses too (low_vram). Others:
 * 32-bit buffers (descriptors, constants) live in GTT (the host window, or the Pi's HOSTALLOC region): in VRAM the
 * GPU read stale descriptors and the desktop hung (Altra boots 30-34, 38; the Pi's first draws hang the same way).
 * AC_WINDFALL_LOW32=0 puts them back in VRAM. */
static bool low32(const struct ac_drm_device *d)
{
   const char *e = getenv("AC_WINDFALL_LOW32");
   return d->low_vram || (d->nhosts && !(e && e[0] == '0'));
}

int ac_drm_query_sw_info(ac_drm_device *dev, enum amdgpu_sw_info what, void *value)
{
   if (what == amdgpu_sw_info_address32_hi && low32(dev)) {
      *(uint32_t *)value = dev->low_vram ? 0 : (uint32_t)(dev->host[0].mc >> 32);
      return 0;
   }
   if (what == amdgpu_sw_info_address32_hi) {
      /* every buffer is in VRAM, whose MC addresses share one upper half */
      *(uint32_t *)value = (uint32_t)((dev->fb_mc + dev->heap_offset) >> 32);
      return 0;
   }
   return replay("query_sw_info", what, 0, 0, value, 4);
}
int ac_drm_query_pci_bus_info(ac_drm_device *dev, struct radeon_info *info)
{
   (void)dev;
   uint32_t pci[4] = {0, 0, 0, 0};
   int r = replay("query_pci_bus_info", 0, 0, 0, pci, sizeof(pci));
   info->pci.domain = pci[0], info->pci.bus = pci[1], info->pci.dev = pci[2], info->pci.func = pci[3];
   info->pci.valid = true;
   return r;
}
void ac_drm_query_has_vm_always_valid(ac_drm_device *dev, struct radeon_info *info)
{
   uint8_t v = 1;
   replay("query_has_vm_always_valid", 0, 0, 0, &v, 1);
   if (!(dev->caps & CAP_COHERENT))
      v = 0; /* every buffer on each submission's list: host_sync_submit() needs it */
   info->has_vm_always_valid = v;
}

/* --- buffers ------------------------------------------------------------------------------------------------- */

/* The Pi 5 has little GTT, and command buffers in VRAM cost the most: stores there that aren't aligned fault and are
 * done again one by one. So the last of it is theirs. mesa-ib.patch says which buffers they are. */
#define COMMANDS_KEEP (2ull << 20)
/* ... and some before that is for what the CPU reads: from VRAM that is a PCIe request for every few bytes, 0.2 s and more for a
 * frame of 4 MB. What it only writes (GTT_USWC) is hardly slower in VRAM. */
#define READS_KEEP (2ull << 20)
/* Where the CPU's caches are snooped GTT is larger, but copies that wait to be submitted can fill it, and the first of
 * them needs its shader sent through it: without room for that none ever ends. So some is kept for both. */
#define CODE_KEEP (4ull << 20)
static __thread int for_commands; /* 1: in GTT or not at all, as a smaller one may still fit; 2: anywhere */
void ac_windfall_for_commands(int how);
void ac_windfall_for_commands(int how) { for_commands = how; }
/* Draws and dispatches that radeonsi gave up for want of memory (mesa-memory.patch), for who waits for them to say so */
static unsigned left_out;
void ac_windfall_left_out(void);
unsigned ac_windfall_left_outs(void);
void ac_windfall_left_out(void)
{
   __atomic_add_fetch(&left_out, 1, __ATOMIC_RELAXED);
   LOG_FULL("no memory for a draw or a dispatch: left out\n");
}
unsigned ac_windfall_left_outs(void) { return __atomic_load_n(&left_out, __ATOMIC_RELAXED); }
static bool gtt_left(struct ac_drm_device *d, uint64_t size, bool written)
{
   if ((d->caps & CAP_COHERENT) && !for_commands && d->gtt_size >= 4 * CODE_KEEP) {
      reclaim(d, false);
      while (free_bytes(d, &gtt_free_list) < size + CODE_KEEP)
         if (!heap_grow(d, HEAP_GTT, size + CODE_KEEP, 0) && !reclaim(d, true))
            return false;
      return true;
   }
   if (for_commands || (d->caps & CAP_COHERENT) || d->gtt_size < 4 * COMMANDS_KEEP)
      return true;
   const uint64_t need = size + COMMANDS_KEEP + (written ? READS_KEEP : 0);
   reclaim(d, false); /* what the card has finished with still counted as taken */
   while (free_bytes(d, &gtt_free_list) < need)
      if (written || !reclaim(d, true)) /* the CPU waits for the card before it reads, anyway */
         return false;
   return true;
}

/* Whether size bytes leave an eighth of GTT, with what it can still grow by */
static bool gtt_spare(struct ac_drm_device *d, uint64_t size)
{
   reclaim(d, false);
   const uint64_t unused = free_bytes(d, &gtt_free_list);
   pthread_mutex_lock(&d->lock);
   const uint64_t more = d->step[HEAP_GTT] && d->taken[HEAP_GTT] < d->gtt_size ? d->gtt_size - d->taken[HEAP_GTT] : 0;
   pthread_mutex_unlock(&d->lock);
   return unused + more >= size + d->gtt_size / 8;
}

static struct amdgpu_bo *new_bo(ac_drm_device *dev, uint64_t offset, uint64_t size, uint64_t align, bool imported);
int ac_drm_bo_alloc(ac_drm_device *dev, struct amdgpu_bo_alloc_request *req, ac_drm_bo *bo)
{
   uint64_t offset;
   const bool gtt = dev->gtt_size && req->preferred_heap == AMDGPU_GEM_DOMAIN_GTT;
   /* Above the CPU's window when there is room: GPU-only buffers, and large ones the CPU needn't reach (radeonsi
    * reads and fills VRAM buffers through staging copies; Linux would move them on a CPU map, which we can't) */
   const bool high = dev->high_size && !(req->preferred_heap & AMDGPU_GEM_DOMAIN_GTT) &&
                     ((req->flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS) ||
                      (!(req->flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) && req->alloc_size >= (4u << 20)));
   const bool in_gtt = gtt && gtt_left(dev, req->alloc_size, req->flags & AMDGPU_GEM_CREATE_CPU_GTT_USWC) && vram_alloc(dev, HEAP_GTT, req->alloc_size, req->phys_alignment, &offset);
   bool in_vram = !gtt && ((high && vram_alloc(dev, HEAP_HIGH, req->alloc_size, req->phys_alignment, &offset)) ||
                           vram_alloc(dev, HEAP_VRAM, req->alloc_size, req->phys_alignment, &offset));
   static uint64_t emptied[2], asked[2];
   if ((in_gtt || in_vram) && asked[gtt] == req->alloc_size)
      emptied[gtt] = 0; /* it helped */
   if (!in_gtt && !in_vram && req->alloc_size <= (gtt ? dev->gtt_block : dev->heap_size)) {
      /* Mesa's cache may hold the rest of the heap in idle buffers: it empties the cache after -EAGAIN and asks again.
       * Where that didn't help, once in 100 ms is enough: the heap is too small for what is in use (a race only empties
       * it once more). */
      struct timespec t;
      clock_gettime(CLOCK_MONOTONIC, &t);
      const uint64_t now_ms = (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
      if (now_ms - emptied[gtt] > 100) {
         emptied[gtt] = now_ms;
         asked[gtt] = req->alloc_size;
         return -EAGAIN;
      }
      asked[gtt] = 0;
   }
   if (gtt && !in_gtt && for_commands == 1 && !(dev->caps & CAP_COHERENT))
      return -ENOMEM;
   static bool commands_spilled;
   if (gtt && !in_gtt && for_commands && !commands_spilled) {
      commands_spilled = true;
      LOG("GTT has no %llu KiB for command buffers: slow in VRAM (told once)\n", (unsigned long long)(req->alloc_size >> 10));
   }
   if (!in_gtt && !in_vram)
      in_vram = gtt && vram_alloc(dev, HEAP_VRAM, req->alloc_size, req->phys_alignment, &offset);
   /* The small share of a small window (Polaris on the Pi 5) is full: above it, what Mesa doesn't have to map */
   if (!in_gtt && !in_vram && !gtt && dev->high_size && !(req->preferred_heap & AMDGPU_GEM_DOMAIN_GTT) &&
       !(req->flags & AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED) && req->alloc_size >= (64u << 10)) {
      in_vram = vram_alloc(dev, HEAP_HIGH, req->alloc_size, req->phys_alignment, &offset);
      static bool above;
      if (in_vram && !above) {
         above = true;
         LOG("the VRAM that the CPU reaches is full: smaller buffers go above it too (told once)\n");
      }
   }
   /* A full card: host memory, as Linux does. Only where the CPU's caches are snooped is there enough of it. Large buffers
    * leave an eighth: with nothing left for a list of descriptors, Mesa ends the process. */
   if (!in_gtt && !in_vram && (gtt || !dev->gtt_size || !(dev->caps & CAP_COHERENT) ||
                               (req->alloc_size > (1u << 20) && !gtt_spare(dev, req->alloc_size)) ||
                               !vram_alloc(dev, HEAP_GTT, req->alloc_size, req->phys_alignment, &offset))) {
      LOG_FULL("out of VRAM for %llu bytes: %llu of %llu MiB free (AC_WINDFALL_HEAP_MB), %llu of %llu GPU-only "
          "(AC_WINDFALL_HIGH_MB), %llu of %llu GTT\n", (unsigned long long)req->alloc_size,
          (unsigned long long)free_mib(dev, &free_list), (unsigned long long)(dev->heap_size >> 20),
          (unsigned long long)free_mib(dev, &high_free_list), (unsigned long long)(dev->high_size >> 20),
          (unsigned long long)free_mib(dev, &gtt_free_list), (unsigned long long)(dev->gtt_size >> 20));
      return -ENOMEM;
   }
   static bool spilled; /* a racing thread only logs it twice */
   if (gtt && offset < HOST_OFFSET && !spilled) {
      spilled = true;
      LOG("GTT is full: some buffers of host RAM go to VRAM, slow to read back (told once)\n");
   }
   static bool read_spilled;
   if (gtt && offset < HOST_OFFSET && !(req->flags & AMDGPU_GEM_CREATE_CPU_GTT_USWC) && !read_spilled) {
      read_spilled = true;
      LOG("GTT has no %llu KiB for what the CPU reads, %llu KiB are free: slow in VRAM (told once)\n",
          (unsigned long long)(req->alloc_size >> 10), (unsigned long long)(free_bytes(dev, &gtt_free_list) >> 10));
   }
   static bool overflowed;
   if (!gtt && offset >= HOST_OFFSET && !overflowed) {
      overflowed = true;
      LOG("VRAM is full: some of its buffers go to host RAM, slower to draw with (told once)\n");
   }
   struct amdgpu_bo *b = new_bo(dev, offset, req->alloc_size, req->phys_alignment, false);
   b->spilled = gtt != (offset >= HOST_OFFSET);
   bo->abo = b;
   return 0;
}
/* Mesa asks before it keeps a buffer for reuse: a spilled one it kept stayed slow for as long as it was in use, 0.8 s
 * for each desktop frame read back (navi-si-18) */
bool ac_windfall_bo_spilled(ac_drm_bo bo)
{
   return bo.abo && ((struct amdgpu_bo *)bo.abo)->spilled;
}
static struct amdgpu_bo *new_bo(ac_drm_device *dev, uint64_t offset, uint64_t size, uint64_t align, bool imported)
{
   struct amdgpu_bo *b = calloc(1, sizeof(*b));
   b->offset = offset;
   b->size = size;
   b->align = align;
   b->imported = imported;
   pthread_mutex_lock(&dev->lock);
   uint32_t h = 1;
   while (h < nbos && bos[h])
      h++;
   if (h >= nbos) {
      uint32_t n = nbos ? nbos * 2 : 1024;
      bos = realloc(bos, n * sizeof(*bos));
      memset(bos + nbos, 0, (n - nbos) * sizeof(*bos));
      nbos = n;
      h = h ? h : 1;
   }
   b->handle = h;
   bos[h] = b;
   pthread_mutex_unlock(&dev->lock);
   pending = b;
   return b;
}
int ac_drm_bo_export(ac_drm_device *dev, ac_drm_bo bo, enum amdgpu_bo_handle_type type, uint32_t *shared)
{
   (void)dev;
   if (type != amdgpu_bo_handle_type_kms && type != amdgpu_bo_handle_type_kms_noimport)
      return -ENOSYS;
   *shared = ((struct amdgpu_bo *)bo.abo)->handle;
   return 0;
}
/* An import names VRAM by its offset in MiB: the scanout surface windfall-amdgpu's modeset made (VRAM +16 MiB), which
 * the renderer draws the screen into (MALUM_GPU_SCANOUT): only below the processes' area, and only for root. Or this
 * process's own scanout buffers (ac_windfall_scanout_alloc). */
#define IMPORT_BYTES (32ull << 20)

/* This process's own scanout buffers, for a mirror to show (renderer/metal/rwa/malum_mirror.h): VRAM from the kernel's
 * allocator, which an import may name without being root. Asked again, it gives the same block, or a larger one in its
 * place. Returns its offset in MiB, 0 for none; *mc is its address. */
static uint64_t scan_offset, scan_size, scan_block;
unsigned ac_windfall_scanout_alloc(uint64_t bytes, uint64_t *mc)
{
   if (!the_dev)
      return 0;
   if (scan_size >= bytes && scan_size) {
      *mc = the_dev->fb_mc + scan_offset;
      return (unsigned)(scan_offset >> 20);
   }
   const uint64_t mib = 1ull << 20, size = (bytes + 2 * mib - 1) & ~(mib - 1); /* room to start on a whole MiB */
   uint64_t in[2] = {size, ALLOC_HIGH}, offset = 0;
   uint32_t n = 0;
   if (scan_size)
      IOConnectCallScalarMethod(the_dev->conn, SEL_FREE, &scan_block, 1, NULL, &n);
   scan_size = 0;
   n = 1;
   if (IOConnectCallScalarMethod(the_dev->conn, SEL_ALLOC, in, 2, &offset, &n)) {
      in[1] = the_dev->split ? ALLOC_TOP : 0, n = 1;
      if (IOConnectCallScalarMethod(the_dev->conn, SEL_ALLOC, in, 2, &offset, &n))
         return 0;
   }
   scan_block = offset;
   scan_offset = (offset + mib - 1) & ~(mib - 1);
   scan_size = offset + size - scan_offset;
   *mc = the_dev->fb_mc + scan_offset;
   return (unsigned)(scan_offset >> 20);
}
/* Frames that the desktop's renderer reads from this process's VRAM (renderer/metal/rwa/malum_app_frames.h): blocks of the
 * kernel's allocator, each at a whole MiB, whose number is its name. 0: none. The kernel takes them back with the process. */
#define FRAMES 64
static struct { uint64_t block, offset, size; } frames[FRAMES];
unsigned ac_windfall_frame_alloc(uint64_t bytes, uint64_t *mc)
{
   unsigned i = 0;
   while (i < FRAMES && frames[i].size)
      i++;
   if (!the_dev || !bytes || i == FRAMES)
      return 0;
   const uint64_t mib = 1ull << 20, size = (bytes + 2 * mib - 1) & ~(mib - 1); /* room to start on a whole MiB */
   uint64_t in[2] = {size, ALLOC_HIGH}, offset = 0;
   uint32_t n = 1;
   if (IOConnectCallScalarMethod(the_dev->conn, SEL_ALLOC, in, 2, &offset, &n)) {
      in[1] = the_dev->split ? ALLOC_TOP : 0, n = 1;
      if (IOConnectCallScalarMethod(the_dev->conn, SEL_ALLOC, in, 2, &offset, &n))
         return 0;
   }
   frames[i].block = offset;
   frames[i].offset = (offset + mib - 1) & ~(mib - 1);
   frames[i].size = offset + size - frames[i].offset;
   *mc = the_dev->fb_mc + frames[i].offset;
   return (unsigned)(frames[i].offset >> 20);
}
void ac_windfall_frame_free(unsigned name)
{
   for (unsigned i = 0; i < FRAMES; i++) {
      if (!frames[i].size || frames[i].offset >> 20 != name)
         continue;
      uint32_t n = 0;
      IOConnectCallScalarMethod(the_dev->conn, SEL_FREE, &frames[i].block, 1, NULL, &n);
      frames[i].size = 0;
   }
}
/* The name for the next import of another process's frame, at the address that it told; 0 where no process has VRAM */
static __thread uint64_t guest_offset, guest_size;
unsigned ac_windfall_frame_at(uint64_t offset, uint64_t bytes) /* the same, by its place in VRAM */
{
   guest_size = 0;
   bytes = (bytes + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1); /* as frame_alloc made it */
   if (!the_dev || offset < the_dev->client_offset || offset >= the_dev->vram_size || bytes > the_dev->vram_size - offset ||
       offset & ((1u << 20) - 1))
      return 0;
   guest_offset = offset;
   guest_size = bytes;
   return (unsigned)(offset >> 20);
}
unsigned ac_windfall_frame_guest(uint64_t mc, uint64_t bytes)
{
   return the_dev && mc >= the_dev->fb_mc ? ac_windfall_frame_at(mc - the_dev->fb_mc, bytes) : 0;
}
/* Frames for the host's second screen (WF_SEL_VGA): a block of the kext's host window beside GTT, in place of the last
 * one. Returns the name an import takes, 0 for none; the next MiB is the next name. */
#define IMPORT_HOST (1u << 30)
static uint64_t vga_offset, vga_size, vga_block;
unsigned ac_windfall_vga_alloc(uint64_t bytes)
{
   if (!the_dev || !(the_dev->caps & CAP_VGA) || geteuid() != 0)
      return 0;
   uint32_t n = 0;
   if (vga_size)
      IOConnectCallScalarMethod(the_dev->conn, SEL_FREE, &vga_block, 1, NULL, &n);
   vga_size = 0;
   const uint64_t mib = 1ull << 20, size = (bytes + 2 * mib - 1) & ~(mib - 1);
   uint64_t in[2] = {size, ALLOC_HOST};
   n = 1;
   if (IOConnectCallScalarMethod(the_dev->conn, SEL_ALLOC, in, 2, &vga_block, &n))
      return 0;
   vga_offset = (vga_block + mib - 1) & ~(mib - 1);
   vga_size = vga_block + size - vga_offset;
   return IMPORT_HOST | (unsigned)((vga_offset - HOST_OFFSET) >> 20);
}
/* Hands the frame in buffer `name` to the kernel, ready at the newest submission's fence; width 0 ends it. *held: the
 * name of the one the kernel may still read, 0 for none. 0 when that worked. */
int ac_windfall_vga_show(unsigned name, unsigned w, unsigned h, unsigned pitch, unsigned *held)
{
   if (!the_dev || !(the_dev->caps & CAP_VGA))
      return -1;
   const uint64_t in[4] = {HOST_OFFSET + ((uint64_t)(name & ~IMPORT_HOST) << 20), w | (uint64_t)h << 32, pitch,
                           ac_windfall_submitted()};
   uint64_t out = 0;
   uint32_t n = 1;
   const int r = IOConnectCallScalarMethod(the_dev->conn, SEL_VGA, in, 4, &out, &n);
   *held = out ? IMPORT_HOST | (unsigned)((out - HOST_OFFSET) >> 20) : 0;
   return r;
}
int ac_drm_bo_import(ac_drm_device *dev, enum amdgpu_bo_handle_type type, uint32_t shared,
                     struct ac_drm_bo_import_result *out)
{
   const uint64_t offset = (uint64_t)shared << 20;
   uint64_t bytes = IMPORT_BYTES;
   if (type == amdgpu_bo_handle_type_dma_buf_fd && shared & IMPORT_HOST) {
      const uint64_t at = HOST_OFFSET + ((uint64_t)(shared & ~IMPORT_HOST) << 20);
      if (!vga_size || at < vga_offset || at >= vga_offset + vga_size)
         return -EINVAL;
      out->alloc_size = vga_offset + vga_size - at;
      out->bo.abo = new_bo(dev, at, out->alloc_size, 1ull << 16, true);
      return 0;
   }
   bool own = scan_size && offset >= scan_offset && offset < scan_offset + scan_size;
   if (own && bytes > scan_offset + scan_size - offset)
      bytes = scan_offset + scan_size - offset;
   for (unsigned i = 0; i < FRAMES && !own; i++)
      if (frames[i].size && frames[i].offset == offset)
         own = true, bytes = frames[i].size;
   if (!own && guest_size && guest_offset == offset)
      own = true, bytes = guest_size, guest_size = 0;
   if (type != amdgpu_bo_handle_type_dma_buf_fd || !shared ||
       (!own && (geteuid() != 0 || offset + IMPORT_BYTES > dev->client_offset))) {
      LOG("import of VRAM +%u MiB refused: root only, and below the processes' area at +%llu MiB\n", shared,
          (unsigned long long)(dev->client_offset >> 20));
      return -EINVAL;
   }
   out->bo.abo = new_bo(dev, offset, bytes, 1ull << 16, true);
   out->alloc_size = bytes;
   if (!own) /* a window being resized would fill the log */
      LOG("imported VRAM +%u MiB (MC 0x%llx)\n", shared, (unsigned long long)mc_of(dev, offset));
   return 0;
}
int ac_drm_create_bo_from_user_mem(ac_drm_device *dev, void *cpu, uint64_t size, ac_drm_bo *bo)
{
   (void)dev, (void)cpu, (void)size, (void)bo;
   return -ENOSYS; /* the GPU reaches only the kext's host window, not arbitrary memory */
}
int ac_drm_bo_free(ac_drm_device *dev, ac_drm_bo bo)
{
   struct amdgpu_bo *b = bo.abo;
   if (!b)
      return 0;
   if (pending == b)
      pending = NULL;
   pthread_mutex_lock(&dev->lock);
   bos[b->handle] = NULL;
   pthread_mutex_unlock(&dev->lock);
   if (!b->imported)
      release_later(dev, b->offset, b->size);
   free(b);
   return 0;
}
int ac_drm_bo_cpu_map(ac_drm_device *dev, ac_drm_bo bo, void **cpu)
{
   *cpu = cpu_of(dev, ((struct amdgpu_bo *)bo.abo)->offset);
   if (!*cpu)
      LOG("a CPU map of GPU-only VRAM (%llu bytes) refused\n", (unsigned long long)((struct amdgpu_bo *)bo.abo)->size);
   return *cpu ? 0 : -EINVAL;
}
int ac_drm_bo_cpu_unmap(ac_drm_device *dev, ac_drm_bo bo)
{
   (void)dev, (void)bo;
   return 0;
}

int ac_drm_va_range_alloc(ac_drm_device *dev, enum amdgpu_gpu_va_range type, uint64_t size, uint64_t align,
                          uint64_t required, uint64_t *va_out, amdgpu_va_handle *handle, uint64_t flags)
{
   (void)type;
   struct amdgpu_va *va = calloc(1, sizeof(*va));
   if (pending && !required) {
      /* the buffer this thread just allocated: its address is fixed already, but a 32-bit one must share the upper
       * half address32_hi names (VRAM's, or the host window's with AC_WINDFALL_LOW32), so it moves there while it
       * has no contents yet */
      uint64_t offset;
      /* on Navi 22 a host window above 4 GiB (Pi 5) has no 32-bit addresses, VRAM's start does */
      const bool want_host = low32(dev) && !(dev->low_vram && dev->host[0].mc >> 32);
      bool low = (flags & AMDGPU_VA_RANGE_32_BIT) && pending->offset + pending->size <= dev->low_vram;
      const bool misplaced = dev->low_vram && !want_host ? !low : (pending->offset >= HOST_OFFSET) != want_host;
      if ((flags & AMDGPU_VA_RANGE_32_BIT) && !low && misplaced) {
         const bool high = pending->offset >= dev->aperture_size && pending->offset < HOST_OFFSET;
         if ((high && dev->code_size && vram_alloc(dev, HEAP_CODE, pending->size, pending->align, &offset)) ||
             (dev->split && vram_alloc(dev, HEAP_LOW, pending->size, pending->align, &offset)) ||
             vram_alloc(dev, want_host ? HEAP_GTT : HEAP_VRAM, pending->size, pending->align, &offset)) {
            heap_free(dev, pending->offset, pending->size);
            pending->offset = offset;
            low = offset + pending->size <= dev->low_vram;
         } else {
            LOG_FULL("no room for a 32-bit buffer of %llu bytes%s in %s\n", (unsigned long long)pending->size,
                high ? " (GPU-only)" : "",
                want_host ? "GTT (AC_WINDFALL_GTT_MB)" : "VRAM (AC_WINDFALL_HEAP_MB)");
            pending = NULL;
            free(va);
            return -ENOMEM;
         }
      }
      if ((flags & AMDGPU_VA_RANGE_32_BIT) && dev->low_vram && !low && mc_of(dev, pending->offset) >> 32) {
         LOG_FULL("no 32-bit address left for a buffer of %llu bytes\n", (unsigned long long)pending->size);
         pending = NULL; /* the GPU would read another address, and a hang there stops every process */
         free(va);
         return -ENOMEM;
      }
      *va = (struct amdgpu_va){pending->offset, size, false, 0};
      *va_out = low ? pending->offset : mc_of(dev, pending->offset);
      pending = NULL;
   } else {
      /* an address range without a buffer behind it: give it VRAM of its own */
      uint64_t offset;
      if ((flags & AMDGPU_VA_RANGE_32_BIT) && low32(dev))
         LOG("a 32-bit address range without a buffer: in VRAM, outside address32_hi's half\n");
      if (!vram_alloc(dev, HEAP_VRAM, size, align, &offset)) {
         free(va);
         return -ENOMEM;
      }
      if (required && dev->fb_mc + offset != required) {
         heap_free(dev, offset, size);
         free(va);
         return -EINVAL;
      }
      *va = (struct amdgpu_va){offset, size, true, 0};
      *va_out = dev->fb_mc + offset;
   }
   va->address = *va_out;
   *handle = va;
   return 0;
}
int ac_drm_va_range_free(amdgpu_va_handle handle)
{
   struct amdgpu_va *va = handle;
   if (va && va->owns)
      release_later(the_dev, va->offset, va->size);
   free(va);
   return 0;
}
int ac_drm_va_range_query(ac_drm_device *dev, enum amdgpu_gpu_va_range type, uint64_t *start, uint64_t *end)
{
   (void)type;
   if (dev->step[HEAP_VRAM] || dev->split || dev->step[HEAP_HIGH]) { /* blocks anywhere in the clients' area */
      *start = dev->fb_mc + dev->client_offset;
      *end = dev->fb_mc + dev->aperture_size + (dev->step[HEAP_HIGH] ? dev->high_size : 0);
      return 0;
   }
   *start = dev->fb_mc + dev->heap_offset;
   *end = dev->high_size ? dev->fb_mc + dev->high_offset + dev->high_size : *start + dev->heap_size;
   return 0;
}

int ac_drm_create_userqueue(ac_drm_device *dev, uint32_t ip, uint32_t doorbell, uint32_t doorbell_offset,
                            uint64_t queue_va, uint64_t queue_size, uint64_t wptr_va, uint64_t rptr_va, void *mqd,
                            uint32_t flags, uint32_t *id)
{
   (void)dev, (void)ip, (void)doorbell, (void)doorbell_offset, (void)queue_va, (void)queue_size, (void)wptr_va;
   (void)rptr_va, (void)mqd, (void)flags, (void)id;
   return -ENOSYS;
}
int ac_drm_free_userqueue(ac_drm_device *dev, uint32_t id)
{
   (void)dev, (void)id;
   return -ENOSYS;
}
int ac_drm_userq_signal(ac_drm_device *dev, struct drm_amdgpu_userq_signal *s)
{
   (void)dev, (void)s;
   return -ENOSYS;
}
int ac_drm_userq_wait(ac_drm_device *dev, struct drm_amdgpu_userq_wait *w)
{
   (void)dev, (void)w;
   return -ENOSYS;
}

/* ------------------------------------------------------------------- the rest of libdrm that Mesa reaches for */

drmVersionPtr drmGetVersion(int fd)
{
   (void)fd;
   drmVersionPtr v = calloc(1, sizeof(*v));
   v->version_major = 3, v->version_minor = 64;
   v->name = strdup("amdgpu"), v->name_len = 6;
   v->date = strdup(""), v->desc = strdup("");
   return v;
}
void drmFreeVersion(drmVersionPtr v)
{
   if (!v)
      return;
   free(v->name), free(v->date), free(v->desc), free(v);
}
int drmGetCap(int fd, uint64_t cap, uint64_t *value)
{
   (void)fd, (void)cap;
   *value = 0;
   return -EINVAL;
}
char *drmGetFormatModifierName(uint64_t modifier)
{
   (void)modifier;
   return NULL;
}
int drmGetNodeTypeFromFd(int fd)
{
   (void)fd;
   return DRM_NODE_RENDER;
}
char *drmGetRenderDeviceNameFromFd(int fd)
{
   (void)fd;
   return strdup("WindfallAccelerator");
}
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
   (void)fd, (void)prime_fd, (void)handle;
   return -ENOSYS;
}
int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   (void)fd, (void)flags, (void)device;
   return -ENODEV;
}
void drmFreeDevice(drmDevicePtr *device)
{
   (void)device;
}

/* libdrm_amdgpu calls the winsys makes directly */
uint64_t amdgpu_va_get_start_addr(amdgpu_va_handle handle)
{
   return ((struct amdgpu_va *)handle)->address;
}
int amdgpu_va_range_free(amdgpu_va_handle handle) { return ac_drm_va_range_free(handle); }
