/*
 * SPDX-License-Identifier: MIT
 * nvkmd_windfall: Mesa's NVK over WindfallAccelerator instead of Linux's nouveau (docs/nvidia-desktop.md). It answers
 * NVK's nvkmd.h.
 *
 * - Addresses are fixed: windfall-nvidia mapped all of VRAM once for each kind of page, and the host window at its bus
 *   address. So an address follows from where memory is, "binding" memory to an address range only computes it, and
 *   the range has no address before that.
 * - VRAM comes from the kernel in blocks (ALLOC), and this file places buffers in them. NVKMD_MEM_GART is the host window.
 *   In a dock the CPU reaches little of the VRAM: what it needn't write comes from the rest (WF_ALLOC_HIGH).
 * - NVK's growing tables want one address range and add memory to it later. They get all of their memory at once, and
 *   what NVK adds moves there.
 * - Everything a process sends goes to its own channel in order (PUSH). So waiting for its own work on the card takes
 *   nothing, and a semaphore or fence is a list of the kernel's sequence numbers. With WF_CAP_COPY_CHANNELS there is a second
 *   channel, which copies while the first draws, for NVK's transfer queue: one waits for the other on the card.
 * - Where PCIe doesn't snoop the CPU's caches (the Pi 5, no WF_CAP_COHERENT), host memory isn't NVKMD_MEM_COHERENT: Mesa
 *   then cleans and drops the cache lines itself. macOS caches that memory whatever a mapping asks for, so what must be
 *   coherent is in VRAM there.
 * - Left out: sparse memory, compression, sharing with other processes, video.
 */
#include "nvkmd_windfall.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "util/cnd_monotonic.h"
#include "util/log.h"
#include "util/os_time.h"
#include "util/u_dynarray.h"
#include "util/u_memory.h"
#include "util/vma.h"
#include "vk_log.h"
#include "vk_sync.h"

#include "windfall_abi.h"
#include "windfall_nvidia.h"

/* IOKit, declared here: the build has no Apple SDK. On Linux the renderer's tests bring their own (LD_PRELOAD), and
 * without them there is no such card. */
#ifndef __APPLE__
#pragma weak mach_task_self_
#pragma weak IOServiceMatching
#pragma weak IOServiceNameMatching
#pragma weak IOServiceGetMatchingService
#pragma weak IOServiceOpen
#pragma weak IOServiceClose
#pragma weak IOObjectRelease
#pragma weak IOConnectCallMethod
#pragma weak IOConnectMapMemory64
#pragma weak vram_fixup_install
#endif
typedef unsigned io_object_t, io_connect_t;
extern unsigned mach_task_self_;
void *IOServiceMatching(const char *name);
void *IOServiceNameMatching(const char *name);
io_object_t IOServiceGetMatchingService(unsigned main_port, void *matching);
int IOServiceOpen(io_object_t service, unsigned task, uint32_t type, io_connect_t *connect);
int IOServiceClose(io_connect_t connect);
int IOObjectRelease(io_object_t object);
int IOConnectCallMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *in_struct,
                        size_t in_bytes, uint64_t *out, uint32_t *nout, void *out_struct, size_t *out_bytes);
int IOConnectMapMemory64(io_connect_t c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt);
#include "windfall_connect.h"
void vram_fixup_install(void *base, uint64_t size); /* vram_fixup.c */
#define IO_TIMEOUT 0xe00002d6 /* kIOReturnTimeout */
#define IO_BUSY 0xe00002d5    /* kIOReturnBusy */

#define VRAM_STEP (64ull << 20) /* what to ask the kernel for at a time */
#define LOW_STEP (4ull << 20)   /* where the CPU reaches only a part, which is for every program */
#define HOST_STEP (4ull << 20) /* the window is 256 MiB, for every program */
#define PAGE 4096u

/* ------------------------------------------------------------------------------------------------------- the card */

/* One for the process: NVK has one physical device, and it doesn't matter which of its devices a buffer is for. */
static struct card {
   io_connect_t conn;
   bool waits_in_kernel;                /* see card_wait_locked() */
   uint64_t vram_address, vram_visible; /* the GPU's address of VRAM; how much of it the CPU sees */
   uint64_t vram_first, vram_end;       /* the part of it that programs get, as offsets.
                                         * A read before it spoils others for a moment */
   uint64_t host_address, host_bytes;
   uint8_t *vram, *host;

   simple_mtx_t lock; /* the heaps */
   struct util_vma_heap heap[3]; /* enum place: offsets in VRAM, and in the host window from WF_HOST_OFFSET */
   uint64_t high;                /* where VRAM starts that only the card reaches, or 0 */
   uint64_t used, used_low;      /* VRAM from the kernel; that which the CPU sees, where it doesn't see all */
   bool coherent;                /* the card's DMA snoops the CPU's caches */

   mtx_t sync_lock; /* the rest */
   struct u_cnd_monotonic changed;
   uint32_t sent[2], done[2]; /* sequence numbers of PUSH, by channel */
   bool copies;               /* the second channel is there */
   bool lost;
} card;

enum place { VRAM, HOST, VRAM_HIGH };
enum channel { DRAWS, COPIES };

static int call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
   return IOConnectCallMethod(card.conn, sel, in, nin, NULL, 0, out, &nout, NULL, NULL);
}

static bool card_open(uint64_t info[9], uint32_t *device)
{
#ifndef __APPLE__
   if (!IOServiceMatching)
      return false;
#endif
   io_object_t s = IOServiceGetMatchingService(0, IOServiceMatching(WF_SERVICE_CLASS));
   const bool kext = s != 0; /* an extension only has the name */
   if (!s)
      s = IOServiceGetMatchingService(0, IOServiceNameMatching(WF_SERVICE_CLASS));
   if (!s)
      return false;
   const int opened = IOServiceOpen(s, mach_task_self_, 0, &card.conn);
   IOObjectRelease(s);
   if (opened)
      return false;

   uint64_t ids[7], host[2], address, size;
   if (call(WF_SEL_INFO, NULL, 0, info, 9) || !(info[8] & WF_CAP_NVIDIA) || !(info[8] & WF_CAP_CHANNELS) ||
       call(WF_SEL_IDS, NULL, 0, ids, 7) || call(WF_SEL_HOST, NULL, 0, host, 2))
      goto fail;
   card.coherent = info[8] & WF_CAP_COHERENT;
   card.waits_in_kernel = kext && card.coherent;
   /* Not write-combined on the Altra: radeonsi/README.md, test/vram_store.c. WINDFALL_VRAM_MAP=0x400 is, for tests. */
   const char *map = getenv("WINDFALL_VRAM_MAP");
   if (!map && !card.coherent)
      map = "0x400"; /* the Pi, as in ac_windfall_drm.c */
   if (IOConnectMapMemory64(card.conn, WF_MAP_VRAM, mach_task_self_, &address, &size, 1 | (map ? strtoul(map, NULL, 0) : 0)))
      goto fail;
   card.vram = (uint8_t *)(uintptr_t)address;
   card.vram_visible = MIN2(size, info[4] + info[5]);
   card.vram_first = info[4];
   card.vram_end = info[2] << 20;
   card.high = info[1] < info[2] << 20 ? info[1] : 0;
   vram_fixup_install(card.vram, size);
   if (IOConnectMapMemory64(card.conn, WF_MAP_HOST_WINDOW | (card.coherent ? 0 : WF_MAP_CACHED), mach_task_self_, &address, &size, 1))
      goto fail;
   card.host = (uint8_t *)(uintptr_t)address;
   card.host_address = host[0];
   card.host_bytes = MIN2(size, host[1]);
   card.vram_address = info[3];
   *device = ids[0];

   simple_mtx_init(&card.lock, mtx_plain);
   mtx_init(&card.sync_lock, mtx_plain);
   u_cnd_monotonic_init(&card.changed);
   for (unsigned i = 0; i < ARRAY_SIZE(card.heap); i++) {
      util_vma_heap_init(&card.heap[i], 0, 0);
      card.heap[i].alloc_high = false;
   }
   return true;

fail:
   IOServiceClose(card.conn);
   return false;
}

/* An offset as ALLOC gives them, or 0 when there is no room */
static uint64_t card_alloc(enum place where, uint64_t size, uint64_t align)
{
   if (where == VRAM_HIGH && !card.high)
      return 0;
   const uint32_t flags = where == HOST ? WF_ALLOC_HOST : where == VRAM_HIGH ? WF_ALLOC_HIGH : WF_ALLOC_TOP;
   struct util_vma_heap *heap = &card.heap[where];
   const uint64_t step = where == HOST ? HOST_STEP : where == VRAM && card.high ? LOW_STEP : VRAM_STEP;
   simple_mtx_lock(&card.lock);
   uint64_t at = util_vma_heap_alloc(heap, size, align);
   if (!at) {
      /* the kernel's blocks start at multiples of 64 KiB */
      const uint64_t least = align64(size + (align > 0x10000 ? align : 0), 0x10000);
      for (uint64_t bytes = MAX2(least, step); !at; bytes = least) {
         const uint64_t in[2] = {bytes, flags};
         uint64_t block;
         if (!call(WF_SEL_ALLOC, in, 2, &block, 1)) {
            util_vma_heap_free(heap, block, bytes);
            card.used += where == HOST ? 0 : bytes;
            card.used_low += where == VRAM ? bytes : 0;
            at = util_vma_heap_alloc(heap, size, align);
            break;
         }
         if (bytes == least)
            break;
      }
   }
   simple_mtx_unlock(&card.lock);
   return at;
}

static void card_free(uint64_t offset, uint64_t size)
{
   simple_mtx_lock(&card.lock);
   const enum place where = offset >= WF_HOST_OFFSET ? HOST : card.high && offset >= card.high ? VRAM_HIGH : VRAM;
   util_vma_heap_free(&card.heap[where], offset, size);
   simple_mtx_unlock(&card.lock);
}

static uint64_t address_of(uint64_t offset)
{
   return offset >= WF_HOST_OFFSET ? card.host_address + (offset - WF_HOST_OFFSET) : card.vram_address + offset;
}

static void *cpu_of(uint64_t offset)
{
   return offset >= WF_HOST_OFFSET ? card.host + (offset - WF_HOST_OFFSET) : card.vram + offset;
}

/* ------------------------------------------------------------------------------------------------ fences, semaphores */

struct point {
   uint64_t value;
   uint32_t seq[2]; /* both have to be reached */
};
struct wf_sync {
   struct vk_sync base;
   uint64_t value;            /* reached. A binary one is at 0 or 1 */
   struct util_dynarray later; /* struct point, on their way, in order */
};

static struct wf_sync *to_sync(struct vk_sync *s) { return container_of(s, struct wf_sync, base); }
static bool reached(unsigned channel, uint32_t seq) { return (int32_t)(card.done[channel] - seq) >= 0; }
static bool passed_by(const struct point *p) { return reached(DRAWS, p->seq[DRAWS]) && reached(COPIES, p->seq[COPIES]); }
static uint64_t target(const struct vk_sync *s, uint64_t value) { return s->flags & VK_SYNC_IS_TIMELINE ? value : 1; }

/* Drops the points that the card has passed. Holds sync_lock, as all of those below that end in _locked. */
static void sync_update_locked(struct wf_sync *s)
{
   unsigned passed = 0;
   util_dynarray_foreach(&s->later, struct point, p) {
      if (!passed_by(p))
         break;
      s->value = MAX2(s->value, p->value);
      passed++;
   }
   if (!passed)
      return;
   const unsigned left = util_dynarray_num_elements(&s->later, struct point) - passed;
   memmove(s->later.data, util_dynarray_element(&s->later, struct point, passed), left * sizeof(struct point));
   s->later.size = left * sizeof(struct point);
}

static VkResult sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial)
{
   struct wf_sync *s = to_sync(sync);
   s->value = initial;
   s->later = UTIL_DYNARRAY_INIT;
   return VK_SUCCESS;
}

static void sync_finish(struct vk_device *device, struct vk_sync *sync) { util_dynarray_fini(&to_sync(sync)->later); }

static VkResult sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   struct wf_sync *s = to_sync(sync);
   mtx_lock(&card.sync_lock);
   if (!(sync->flags & VK_SYNC_IS_TIMELINE))
      util_dynarray_clear(&s->later);
   s->value = target(sync, value);
   u_cnd_monotonic_broadcast(&card.changed);
   mtx_unlock(&card.sync_lock);
   return VK_SUCCESS;
}

/* Asks the kernel how far the card is, after waiting for seq for up to timeout_us. Doesn't hold the lock meanwhile. */
static VkResult card_wait_locked(unsigned channel, uint32_t seq, uint64_t timeout_us)
{
   mtx_unlock(&card.sync_lock);
   const uint64_t in[3] = {seq, card.waits_in_kernel ? timeout_us : 0, WF_PUSH_COPY}, begin = os_time_get(), end = begin + timeout_us;
   uint64_t last = 0;
   int r;
   /* On a stock Mac the time passes here: its driver takes one call of a process at a time, and a wait there held up the next
    * commands. So it does on the Pi 5, whose four CPU cores have better things to do than the kernel's polling. The Altra's
    * kext wakes this thread sooner than macOS does after a short sleep. */
   for (uint64_t now; (r = call(WF_SEL_WAIT, in, channel == COPIES ? 3 : 2, &last, 1)) == (int)IO_TIMEOUT && (now = os_time_get()) < end;)
      os_time_sleep(CLAMP((now - begin) / 32, 50, 1000)); /* late by a small part of the wait at most, not by 1 ms after 5 */
   mtx_lock(&card.sync_lock);
   if (r && r != (int)IO_TIMEOUT)
      card.lost = true;
   else if (r == 0 && !reached(channel, seq))
      card.done[channel] = seq;
   return card.lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

static VkResult sync_get_value(struct vk_device *device, struct vk_sync *sync, uint64_t *value)
{
   struct wf_sync *s = to_sync(sync);
   VkResult result = VK_SUCCESS;
   mtx_lock(&card.sync_lock);
   sync_update_locked(s);
   /* The kernel tells whether a number is done, so it takes a question for each that may be. */
   while (result == VK_SUCCESS && s->later.size) {
      const struct point p = *util_dynarray_element(&s->later, struct point, 0);
      for (unsigned c = DRAWS; result == VK_SUCCESS && c <= COPIES; c++)
         if (!reached(c, p.seq[c]))
            result = card_wait_locked(c, p.seq[c], 0);
      if (!passed_by(&p))
         break;
      sync_update_locked(s);
   }
   *value = s->value;
   mtx_unlock(&card.sync_lock);
   return result;
}

static VkResult sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   struct wf_sync *s = to_sync(sync);
   mtx_lock(&card.sync_lock);
   s->value = 0;
   util_dynarray_clear(&s->later);
   mtx_unlock(&card.sync_lock);
   return VK_SUCCESS;
}

static VkResult sync_move(struct vk_device *device, struct vk_sync *dst, struct vk_sync *src)
{
   struct wf_sync *d = to_sync(dst), *s = to_sync(src);
   mtx_lock(&card.sync_lock);
   const struct util_dynarray later = d->later;
   d->value = s->value;
   d->later = s->later;
   s->value = 0;
   s->later = later;
   util_dynarray_clear(&s->later);
   u_cnd_monotonic_broadcast(&card.changed);
   mtx_unlock(&card.sync_lock);
   return VK_SUCCESS;
}

static VkResult sync_wait(struct vk_device *device, struct vk_sync *sync, uint64_t value, enum vk_sync_wait_flags flags,
                          uint64_t end_ns)
{
   struct wf_sync *s = to_sync(sync);
   VkResult result = VK_SUCCESS;
   value = target(sync, value);
   mtx_lock(&card.sync_lock);
   while (result == VK_SUCCESS) {
      sync_update_locked(s);
      if (s->value >= value)
         break;
      const struct point *next = NULL;
      util_dynarray_foreach(&s->later, struct point, p) {
         if (p->value >= value) {
            next = p;
            break;
         }
      }
      if (next && (flags & VK_SYNC_WAIT_PENDING))
         break;
      const uint64_t now = os_time_get_nano(), left = end_ns > now ? end_ns - now : 0;
      if (next) {
         const unsigned c = reached(DRAWS, next->seq[DRAWS]) ? COPIES : DRAWS;
         const uint32_t seq = next->seq[c];
         result = card_wait_locked(c, seq, MIN2(left / 1000, 1000000));
         if (result == VK_SUCCESS && !left && !reached(c, seq))
            result = VK_TIMEOUT;
      } else if (!left) {
         result = VK_TIMEOUT;
      } else { /* nobody has sent it yet */
         const uint64_t until = now + MIN2(left, 1000000000ull);
         const struct timespec t = {until / 1000000000ull, until % 1000000000ull};
         u_cnd_monotonic_timedwait(&card.changed, &card.sync_lock, &t);
         if (card.lost)
            result = VK_ERROR_DEVICE_LOST;
      }
   }
   mtx_unlock(&card.sync_lock);
   return result;
}

static const struct vk_sync_type sync_type = {
   .size = sizeof(struct wf_sync),
   .features = VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_TIMELINE | VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_GPU_MULTI_WAIT | VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_WAIT_PENDING,
   .init = sync_init,
   .finish = sync_finish,
   .signal = sync_signal,
   .get_value = sync_get_value,
   .reset = sync_reset,
   .move = sync_move,
   .wait = sync_wait,
};
static const struct vk_sync_type *const sync_types[] = {&sync_type, NULL};

/* --------------------------------------------------------------------------------------------- memory and addresses */

struct nvkmd_windfall_mem {
   struct nvkmd_mem base;
   uint64_t offset;
   bool moved; /* into a table's memory, which isn't this one's to free */
};
struct nvkmd_windfall_va {
   struct nvkmd_va base;
   uint64_t align, offset; /* offset: of a table's own memory, or 0 */
};
struct nvkmd_windfall_ctx {
   struct nvkmd_ctx base;
   enum channel channel;
   bool waits;     /* what comes next has to wait for `after` of the other channel */
   uint32_t after;
   uint32_t count;
   uint64_t entries[WF_PUSH_MAX];
};
NVKMD_DECL_SUBCLASS(mem, windfall);
NVKMD_DECL_SUBCLASS(va, windfall);
NVKMD_DECL_SUBCLASS(ctx, windfall);
extern const struct nvkmd_pdev_ops nvkmd_windfall_pdev_ops;
extern const struct nvkmd_dev_ops nvkmd_windfall_dev_ops;

static VkResult alloc_va(struct nvkmd_dev *dev, struct vk_object_base *log_obj, enum nvkmd_va_flags flags, uint8_t kind,
                         uint64_t size, uint64_t align, uint64_t fixed, struct nvkmd_va **out)
{
   if (flags & (NVKMD_VA_SPARSE | NVKMD_VA_REPLAY | NVKMD_VA_ALLOC_FIXED))
      return vk_errorf(log_obj, VK_ERROR_FEATURE_NOT_PRESENT, "no such address ranges here");
   if (kind >= WF_NV_KINDS)
      return vk_errorf(log_obj, VK_ERROR_FEATURE_NOT_PRESENT, "memory of kind %u isn't mapped", kind);
   struct nvkmd_windfall_va *va = CALLOC_STRUCT(nvkmd_windfall_va);
   if (!va)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
   align = MAX2(align, PAGE);
   va->base = (struct nvkmd_va){.ops = &nvkmd_windfall_va_ops, .dev = dev, .flags = flags, .pte_kind = kind,
                                .size_B = align64(size, align)};
   va->align = align;
   if (!kind) { /* a table (nvk_mem_arena.c) */
      va->offset = card_alloc(VRAM, va->base.size_B, align); /* the CPU fills it */
      if (!va->offset && card.coherent)
         va->offset = card_alloc(HOST, va->base.size_B, align);
      if (!va->offset) {
         FREE(va);
         return vk_errorf(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY, "no VRAM for a table of %" PRIu64 " bytes", size);
      }
      va->base.addr = address_of(va->offset);
   }
   *out = &va->base;
   return VK_SUCCESS;
}

static void va_free(struct nvkmd_va *base)
{
   struct nvkmd_windfall_va *va = nvkmd_windfall_va(base);
   if (va->offset)
      card_free(va->offset, base->size_B);
   FREE(va);
}

static VkResult va_bind_mem(struct nvkmd_va *base, struct vk_object_base *log_obj, uint64_t va_offset,
                            struct nvkmd_mem *base_mem, uint64_t mem_offset, uint64_t range)
{
   struct nvkmd_windfall_va *va = nvkmd_windfall_va(base);
   struct nvkmd_windfall_mem *mem = nvkmd_windfall_mem(base_mem);
   if (va->offset) {
      assert(!mem_offset && range == mem->base.size_B && !mem->moved);
      if (mem->base.map)
         memcpy(cpu_of(va->offset + va_offset), mem->base.map, range);
      card_free(mem->offset, mem->base.size_B);
      mem->offset = va->offset + va_offset;
      mem->moved = true;
      mem->base.va->addr = address_of(mem->offset);
      if (mem->base.map)
         mem->base.map = cpu_of(mem->offset);
      return VK_SUCCESS;
   }
   const uint64_t offset = mem->offset + mem_offset;
   if (va_offset || range != base->size_B || offset >= WF_HOST_OFFSET || offset & (va->align - 1))
      return vk_errorf(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY, "an image can't be at 0x%" PRIx64 ", 0x%" PRIx64 " bytes of 0x%" PRIx64,
                       offset, range, base->size_B);
   base->addr = address_of(offset) + wf_nv_kind(base->pte_kind);
   return VK_SUCCESS;
}

static VkResult va_unbind(struct nvkmd_va *va, struct vk_object_base *log_obj, uint64_t va_offset, uint64_t range)
{
   return vk_errorf(log_obj, VK_ERROR_FEATURE_NOT_PRESENT, "no sparse memory here");
}

const struct nvkmd_va_ops nvkmd_windfall_va_ops = {.free = va_free, .bind_mem = va_bind_mem, .unbind = va_unbind};

static VkResult alloc_mem(struct nvkmd_dev *dev, struct vk_object_base *log_obj, uint64_t size, uint64_t align,
                          enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   struct nvkmd_windfall_mem *mem = CALLOC_STRUCT(nvkmd_windfall_mem);
   struct nvkmd_windfall_va *va = CALLOC_STRUCT(nvkmd_windfall_va);
   if (!mem || !va)
      goto fail;
   /* An image's address follows from its memory's, so all memory is aligned as an image that fills it would be. */
   size = align64(size, MAX2(align, PAGE));
   align = MAX2(align, MIN2(util_next_power_of_two64(size), 0x10000));
   const bool host = flags & NVKMD_MEM_GART && (card.coherent || !(flags & NVKMD_MEM_COHERENT));
   if (!host && !(flags & NVKMD_MEM_CAN_MAP))
      mem->offset = card_alloc(VRAM_HIGH, size, align);
   if (!mem->offset)
      mem->offset = card_alloc(host ? HOST : VRAM, size, align);
   if (!mem->offset && (flags & NVKMD_MEM_LOCAL) && (card.coherent || !(flags & NVKMD_MEM_COHERENT))) {
      static bool said;
      if (!said)
         mesa_logw("the VRAM is full (0x%" PRIx64 " bytes, flags 0x%x); draws that use the host's memory are slow", size, flags);
      said = true;
      mem->offset = card_alloc(HOST, size, align);
   }
   if (!mem->offset && host) { /* the window is small, and for every program: slow is better than nothing */
      static bool said;
      if (!said)
         mesa_logw("the host window is full (0x%" PRIx64 " bytes)", size);
      said = true;
      mem->offset = card_alloc(VRAM, size, align);
   }
   if (!mem->offset)
      goto fail;
   if (card.coherent || mem->offset < WF_HOST_OFFSET)
      flags |= NVKMD_MEM_COHERENT;
   nvkmd_mem_init(dev, &mem->base, &nvkmd_windfall_mem_ops, flags, size, PAGE);
   va->base = (struct nvkmd_va){.ops = &nvkmd_windfall_va_ops, .dev = dev, .addr = address_of(mem->offset), .size_B = size};
   mem->base.va = &va->base;
   *out = &mem->base;
   return VK_SUCCESS;

fail:
   FREE(mem);
   FREE(va);
   return vk_errorf(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY, "no memory for 0x%" PRIx64 " bytes, flags 0x%x; this program has %" PRIu64 " MiB of VRAM, %" PRIu64
                    " of them where the CPU sees them", size, flags, card.used >> 20, card.used_low >> 20);
}

/* Host memory for a second screen's frames (renderer/metal/rwa/malum_vga.h). Buffers have the names that ac_windfall_drm.c
 * gives them: this bit and the MiB in the host window. */
#define IMPORT_HOST (1u << 30)
unsigned ac_windfall_vga_alloc(uint64_t bytes)
{
   static uint64_t offset, size;
   if (geteuid() != 0)
      return 0;
   if (size)
      card_free(offset, size);
   size = align64(bytes, 1 << 20);
   offset = card_alloc(HOST, size, 1 << 20);
   if (!offset) {
      size = 0;
      return 0;
   }
   return IMPORT_HOST | (unsigned)((offset - WF_HOST_OFFSET) >> 20);
}
int ac_windfall_vga_show(unsigned name, unsigned w, unsigned h, unsigned pitch, unsigned *held)
{
   mtx_lock(&card.sync_lock);
   const uint32_t sent = card.sent[DRAWS];
   mtx_unlock(&card.sync_lock);
   const uint64_t in[4] = {WF_HOST_OFFSET + ((uint64_t)(name & ~IMPORT_HOST) << 20), w | (uint64_t)h << 32, pitch, sent};
   uint64_t out = 0;
   const int r = call(WF_SEL_VGA, in, 4, &out, 1);
   *held = out ? IMPORT_HOST | (unsigned)((out - WF_HOST_OFFSET) >> 20) : 0;
   return r;
}

/* Frames that the desktop's renderer reads from this process's VRAM (renderer/metal/rwa/malum_app_frames.h), as
 * ac_windfall_drm.c has them for AMD's cards: each at a whole MiB, whose number is its name. 0: none. The kernel takes them back
 * with the process. All programs see all of VRAM at the same addresses. */
#define MIB (1ull << 20)
#define FRAMES 64
static struct { uint64_t offset, size; } frames[FRAMES];
unsigned ac_windfall_frame_alloc(uint64_t bytes, uint64_t *mc)
{
   unsigned i = 0;
   while (i < FRAMES && frames[i].size)
      i++;
   if (!card.vram || !bytes || i == FRAMES)
      return 0;
   const uint64_t size = align64(bytes, MIB);
   uint64_t offset = card_alloc(VRAM_HIGH, size, MIB); /* no CPU reads them */
   if (!offset)
      offset = card_alloc(VRAM, size, MIB);
   if (!offset)
      return 0;
   frames[i].offset = offset;
   frames[i].size = size;
   *mc = card.vram_address + offset;
   return (unsigned)(offset >> 20);
}
void ac_windfall_frame_free(unsigned name)
{
   for (unsigned i = 0; i < FRAMES; i++) {
      if (!frames[i].size || frames[i].offset >> 20 != name)
         continue;
      card_free(frames[i].offset, frames[i].size);
      frames[i].size = 0;
   }
}
/* The name of another process's frame at the address that it told; 0 where no process has VRAM */
unsigned ac_windfall_frame_guest(uint64_t mc, uint64_t bytes)
{
   const uint64_t offset = mc - card.vram_address;
   if (!card.vram || mc < card.vram_address || offset < card.vram_first || offset & (MIB - 1) || offset >= card.vram_end ||
       bytes > card.vram_end - offset)
      return 0;
   return (unsigned)(offset >> 20);
}

/* The renderer makes its images on one thread. */
static struct { uint64_t offset, size; bool used; } place;
bool nvkmd_windfall_place_next_image(uint64_t offset, uint64_t size)
{
   const bool used = place.used;
   place.offset = offset >> 20 & IMPORT_HOST ? WF_HOST_OFFSET + (offset & (((uint64_t)IMPORT_HOST << 20) - 1)) : offset;
   place.size = size;
   place.used = false;
   return used;
}
uint64_t nvkmd_windfall_placed(uint64_t size)
{
   if (!place.offset || size != place.size)
      return 0;
   const uint64_t address = address_of(place.offset);
   place.offset = 0;
   place.used = true;
   return address;
}

static VkResult alloc_tiled_mem(struct nvkmd_dev *dev, struct vk_object_base *log_obj, uint64_t size, uint64_t align,
                                uint8_t kind, uint16_t tile_mode, enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   const VkResult result = alloc_mem(dev, log_obj, size, align, flags, out);
   if (result == VK_SUCCESS) {
      (*out)->va->pte_kind = kind;
      (*out)->va->addr += wf_nv_kind(kind);
   }
   return result;
}

static VkResult import_dma_buf(struct nvkmd_dev *dev, struct vk_object_base *log_obj, int fd, struct nvkmd_mem **out)
{
   return vk_error(log_obj, VK_ERROR_INVALID_EXTERNAL_HANDLE);
}

static void mem_free(struct nvkmd_mem *base)
{
   struct nvkmd_windfall_mem *mem = nvkmd_windfall_mem(base);
   if (!mem->moved)
      card_free(mem->offset, base->size_B);
   nvkmd_va_free(base->va);
   FREE(mem);
}

static VkResult mem_map(struct nvkmd_mem *base, struct vk_object_base *log_obj, enum nvkmd_mem_map_flags flags, void *fixed,
                        void **out)
{
   const uint64_t offset = nvkmd_windfall_mem(base)->offset;
   if (flags & NVKMD_MEM_MAP_FIXED || (offset < WF_HOST_OFFSET && offset + base->size_B > card.vram_visible))
      return vk_error(log_obj, VK_ERROR_MEMORY_MAP_FAILED);
   *out = cpu_of(offset);
   return VK_SUCCESS;
}

static void mem_unmap(struct nvkmd_mem *mem, enum nvkmd_mem_map_flags flags, void *map) {}

static VkResult mem_overmap(struct nvkmd_mem *mem, struct vk_object_base *log_obj, enum nvkmd_mem_map_flags flags, void *map)
{
   return vk_error(log_obj, VK_ERROR_MEMORY_MAP_FAILED);
}

static VkResult mem_export(struct nvkmd_mem *mem, struct vk_object_base *log_obj, int *fd)
{
   return vk_error(log_obj, VK_ERROR_FEATURE_NOT_PRESENT);
}

static uint32_t mem_log_handle(struct nvkmd_mem *mem) { return (uint32_t)(nvkmd_windfall_mem(mem)->offset >> 12); }

const struct nvkmd_mem_ops nvkmd_windfall_mem_ops = {
   .free = mem_free,
   .map = mem_map,
   .unmap = mem_unmap,
   .overmap = mem_overmap,
   .export_dma_buf = mem_export,
   .log_handle = mem_log_handle,
};

/* --------------------------------------------------------------------------------------------------- work for the card */

static VkResult ctx_flush(struct nvkmd_ctx *base, struct vk_object_base *log_obj)
{
   struct nvkmd_windfall_ctx *ctx = nvkmd_windfall_ctx(base);
   if (!ctx->count)
      return VK_SUCCESS;
   int r;
#ifdef __APPLE__
   if (!card.coherent) { /* what the CPU wrote to VRAM is there before the card starts: a read can't pass it */
      __asm__ volatile("dsb sy" ::: "memory");
      (void)*(volatile uint32_t *)(card.vram + card.vram_first);
      __asm__ volatile("dsb sy" ::: "memory");
   }
#endif
   /* The lock keeps the numbers in order: NVK's upload queue and its main one share the channel. */
   mtx_lock(&card.sync_lock);
   const uint64_t in[2] = {ctx->channel == COPIES ? WF_PUSH_COPY : 0, ctx->after};
   for (unsigned tries = 0;; tries++) {
      uint64_t seq = 0;
      uint32_t n = 1;
      r = IOConnectCallMethod(card.conn, WF_SEL_PUSH, in, ctx->waits ? 2 : 1, ctx->entries, ctx->count * sizeof(ctx->entries[0]), &seq, &n,
                              NULL, NULL);
      if (!r)
         card.sent[ctx->channel] = (uint32_t)seq, ctx->waits = false;
      if (r != (int)IO_BUSY || tries == 10000)
         break;
      mtx_unlock(&card.sync_lock);
      os_time_sleep(500);
      mtx_lock(&card.sync_lock);
   }
   ctx->count = 0;
   card.lost |= r != 0;
   mtx_unlock(&card.sync_lock);
   return r ? vk_errorf(log_obj, VK_ERROR_DEVICE_LOST, "the kernel refuses commands: 0x%x", r) : VK_SUCCESS;
}

static VkResult ctx_exec(struct nvkmd_ctx *base, struct vk_object_base *log_obj, uint32_t count,
                         const struct nvkmd_ctx_exec *execs)
{
   struct nvkmd_windfall_ctx *ctx = nvkmd_windfall_ctx(base);
   for (uint32_t i = 0; i < count; i++) {
      if (!execs[i].size_B)
         continue;
      uint32_t whole = 1; /* those that must stay together */
      while (execs[i + whole - 1].incomplete)
         whole++;
      assert(i + whole <= count && whole <= WF_PUSH_MAX);
      if (ctx->count + whole > WF_PUSH_MAX) {
         const VkResult result = ctx_flush(base, log_obj);
         if (result != VK_SUCCESS)
            return result;
      }
      assert(!(execs[i].addr & 3) && !(execs[i].size_B & 3) && execs[i].size_B < 1u << 23);
      ctx->entries[ctx->count++] =
         wf_nv_entry(execs[i].addr, execs[i].size_B / 4) | (execs[i].no_prefetch ? WF_NV_ENTRY_WAIT : 0);
   }
   return VK_SUCCESS;
}

static VkResult ctx_wait(struct nvkmd_ctx *base, struct vk_object_base *log_obj, uint32_t count, const struct vk_sync_wait *waits)
{
   /* What this process sent before is ahead of it in the channel. The runtime has seen to it that it was sent
    * (VK_SYNC_FEATURE_WAIT_PENDING). The other channel's work the card has to wait for. */
   struct nvkmd_windfall_ctx *ctx = nvkmd_windfall_ctx(base);
   const unsigned other = ctx->channel == DRAWS ? COPIES : DRAWS;
   if (!card.copies)
      return VK_SUCCESS;
   VkResult result = ctx_flush(base, log_obj);
   mtx_lock(&card.sync_lock);
   for (uint32_t i = 0; result == VK_SUCCESS && i < count; i++) {
      struct wf_sync *s = to_sync(waits[i].sync);
      const uint64_t value = target(&s->base, waits[i].wait_value);
      sync_update_locked(s);
      if (s->value >= value)
         continue;
      const struct point *sent = NULL;
      util_dynarray_foreach(&s->later, struct point, p) {
         if (p->value >= value) {
            sent = p;
            break;
         }
      }
      if (!sent)
         result = VK_ERROR_DEVICE_LOST;
      else if (!reached(other, sent->seq[other]) && (!ctx->waits || (int32_t)(sent->seq[other] - ctx->after) > 0))
         ctx->waits = true, ctx->after = sent->seq[other];
   }
   mtx_unlock(&card.sync_lock);
   return result == VK_SUCCESS ? result : vk_errorf(log_obj, result, "a wait for work that nobody has sent");
}

static VkResult ctx_signal(struct nvkmd_ctx *base, struct vk_object_base *log_obj, uint32_t count,
                           const struct vk_sync_signal *signals)
{
   struct nvkmd_windfall_ctx *ctx = nvkmd_windfall_ctx(base);
   const VkResult result = ctx_flush(base, log_obj);
   if (result != VK_SUCCESS)
      return result;
   const unsigned other = ctx->channel == DRAWS ? COPIES : DRAWS;
   mtx_lock(&card.sync_lock);
   for (uint32_t i = 0; i < count; i++) {
      struct wf_sync *s = to_sync(signals[i].sync);
      if (!(s->base.flags & VK_SYNC_IS_TIMELINE)) {
         util_dynarray_clear(&s->later);
         s->value = 0;
      }
      struct point p = {target(&s->base, signals[i].signal_value)};
      p.seq[ctx->channel] = card.sent[ctx->channel];
      p.seq[other] = ctx->waits ? ctx->after : card.done[other]; /* it waited, but had no commands */
      util_dynarray_append(&s->later, p);
   }
   u_cnd_monotonic_broadcast(&card.changed);
   mtx_unlock(&card.sync_lock);
   return VK_SUCCESS;
}

static VkResult ctx_sync(struct nvkmd_ctx *ctx, struct vk_object_base *log_obj)
{
   VkResult result = ctx_flush(ctx, log_obj);
   mtx_lock(&card.sync_lock);
   const unsigned c = nvkmd_windfall_ctx(ctx)->channel;
   const uint32_t seq = card.sent[c];
   for (unsigned i = 0; result == VK_SUCCESS && !reached(c, seq) && i < 10; i++)
      result = card_wait_locked(c, seq, 1000000);
   if (result == VK_SUCCESS && !reached(c, seq))
      result = VK_ERROR_DEVICE_LOST;
   mtx_unlock(&card.sync_lock);
   return result;
}

static void ctx_destroy(struct nvkmd_ctx *ctx) { FREE(nvkmd_windfall_ctx(ctx)); }

static VkResult ctx_bind(struct nvkmd_ctx *ctx, struct vk_object_base *log_obj, uint32_t count, const struct nvkmd_ctx_bind *binds)
{
   return vk_errorf(log_obj, VK_ERROR_FEATURE_NOT_PRESENT, "no sparse memory here");
}

const struct nvkmd_ctx_ops nvkmd_windfall_ctx_ops = {
   .destroy = ctx_destroy,
   .wait = ctx_wait,
   .exec = ctx_exec,
   .bind = ctx_bind,
   .signal = ctx_signal,
   .flush = ctx_flush,
   .sync = ctx_sync,
};

static VkResult create_ctx(struct nvkmd_dev *dev, struct vk_object_base *log_obj, enum nvkmd_engines engines,
                           struct nvkmd_ctx **out)
{
   if (engines & NVKMD_ENGINE_VDEC)
      return vk_error(log_obj, VK_ERROR_FEATURE_NOT_PRESENT);
   struct nvkmd_windfall_ctx *ctx = CALLOC_STRUCT(nvkmd_windfall_ctx);
   if (!ctx)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
   ctx->base = (struct nvkmd_ctx){.ops = &nvkmd_windfall_ctx_ops, .dev = dev};
   ctx->channel = card.copies && engines == (NVKMD_ENGINE_COPY | NVKMD_ENGINE_BIND) ? COPIES : DRAWS;
   *out = &ctx->base;
   return VK_SUCCESS;
}

/* Asks for this process's second channel, with a command that does nothing new: whether one is free shows only then.
 * WINDFALL_COPY_CHANNEL=0 leaves everything on the first one, to compare. */
static bool open_copies(uint64_t caps, uint16_t copy_class)
{
   const char *wanted = getenv("WINDFALL_COPY_CHANNEL");
   if (!(caps & WF_CAP_COPY_CHANNELS) || (wanted && !strcmp(wanted, "0")))
      return false;
   const uint64_t at = card_alloc(HOST, PAGE, PAGE);
   if (!at)
      return false;
   uint32_t *p = cpu_of(at);
   p[0] = wf_nv_method(4, 0, 1); /* SET_OBJECT, on the subchannel that NVK copies with */
   p[1] = copy_class;
   const uint64_t in = WF_PUSH_COPY, entry = wf_nv_entry(address_of(at), 2);
   uint64_t seq = 0, last;
   uint32_t n = 1;
   if (IOConnectCallMethod(card.conn, WF_SEL_PUSH, &in, 1, &entry, sizeof(entry), &seq, &n, NULL, NULL)) {
      card_free(at, PAGE);
      return false;
   }
   const uint64_t wait[3] = {seq, 0, WF_PUSH_COPY};
   for (unsigned i = 0; i < 1000; i++) {
      const int r = call(WF_SEL_WAIT, wait, 3, &last, 1);
      if (!r) {
         card.sent[COPIES] = card.done[COPIES] = (uint32_t)seq;
         card_free(at, PAGE);
         return true;
      }
      if (r != (int)IO_TIMEOUT)
         break;
      os_time_sleep(1000);
   }
   return false; /* the page stays: the card may still read it */
}

/* ----------------------------------------------------------------------------------------------------- the device */

static uint64_t get_timestamp(struct nvkmd_dev *dev) { return os_time_get_nano(); }

static void dev_destroy(struct nvkmd_dev *dev)
{
   simple_mtx_destroy(&dev->mems_mutex);
   FREE(dev);
}

const struct nvkmd_dev_ops nvkmd_windfall_dev_ops = {
   .destroy = dev_destroy,
   .get_gpu_timestamp = get_timestamp,
   .alloc_mem = alloc_mem,
   .alloc_tiled_mem = alloc_tiled_mem,
   .import_dma_buf = import_dma_buf,
   .alloc_va = alloc_va,
   .create_ctx = create_ctx,
};

static VkResult create_dev(struct nvkmd_pdev *pdev, struct vk_object_base *log_obj, struct nvkmd_dev **out)
{
   struct nvkmd_dev *dev = CALLOC_STRUCT(nvkmd_dev);
   if (!dev)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
   dev->ops = &nvkmd_windfall_dev_ops;
   dev->pdev = pdev;
   dev->va_end = card.vram_address + WF_NV_KINDS * WF_NV_TILED;
   list_inithead(&dev->mems);
   simple_mtx_init(&dev->mems_mutex, mtx_plain);
   *out = dev;
   return VK_SUCCESS;
}

static uint64_t get_vram_used(struct nvkmd_pdev *pdev) { return card.used; }
static void pdev_destroy(struct nvkmd_pdev *pdev) { FREE(pdev); } /* the connection stays: buffers may outlive it */

const struct nvkmd_pdev_ops nvkmd_windfall_pdev_ops = {
   .destroy = pdev_destroy,
   .get_vram_used = get_vram_used,
   .create_dev = create_dev,
};

VkResult nvkmd_windfall_try_create_pdev(struct vk_object_base *log_obj, enum nvk_debug debug_flags, struct nvkmd_pdev **out)
{
   static const struct generation {
      uint8_t sm, blocks; /* blocks: that an SM runs at a time */
      uint16_t copy, eng3d, m2mf, compute, gpfifo;
   } ampere = {86, 16, 0xc7b5, 0xc797, 0xa140, 0xc7c0, 0xc56f}, ada = {89, 16, 0xc7b5, 0xc997, 0xa140, 0xc9c0, 0xc56f},
     blackwell = {120, 24, 0xcab5, 0xce97, 0xcd40, 0xcec0, 0xca6f};
   static const struct {
      uint16_t device, chipset;
      uint8_t gpcs, tpcs; /* tpcs: with those that are off, as the card counts them in numbers for scratch memory */
      const struct generation *is;
      const char *name, *chip;
   } cards[] = {
      {0x2503, 0x176, 3, 14, &ampere, "NVIDIA GeForce RTX 3060", "GA106"},
      {0x2504, 0x176, 3, 14, &ampere, "NVIDIA GeForce RTX 3060", "GA106"},
      {0x2571, 0x176, 3, 13, &ampere, "NVIDIA RTX A2000 12GB", "GA106"},
      {0x24b0, 0x174, 6, 24, &ampere, "NVIDIA RTX A4000", "GA104"},
      {0x2208, 0x172, 7, 42, &ampere, "NVIDIA GeForce RTX 3080 Ti", "GA102"},
      {0x2684, 0x192, 12, 72, &ada, "NVIDIA GeForce RTX 4090", "AD102"},
      {0x2702, 0x193, 7, 42, &ada, "NVIDIA GeForce RTX 4080 SUPER", "AD103"},
      {0x2782, 0x194, 5, 30, &ada, "NVIDIA GeForce RTX 4070 Ti", "AD104"},
      {0x2bb4, 0x1b2, 12, 96, &blackwell, "NVIDIA RTX PRO 6000 Blackwell Max-Q", "GB202"},
   };
   static uint64_t info[9];
   static uint32_t device;
   if (!card.conn && !card_open(info, &device)) {
      card.conn = 0;
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   unsigned i = 0;
   while (i < ARRAY_SIZE(cards) && cards[i].device != device)
      i++;
   if (i == ARRAY_SIZE(cards))
      return vk_errorf(log_obj, VK_ERROR_INCOMPATIBLE_DRIVER, "Windfall doesn't know the card %04x", device);

   static bool asked;
   if (!asked)
      card.copies = open_copies(info[8], cards[i].is->copy);
   asked = true;

   struct nvkmd_pdev *pdev = CALLOC_STRUCT(nvkmd_pdev);
   if (!pdev)
      return vk_error(log_obj, VK_ERROR_OUT_OF_HOST_MEMORY);
   pdev->ops = &nvkmd_windfall_pdev_ops;
   pdev->debug_flags = debug_flags;
   /* What Mesa's nouveau_device.c finds out from Linux, */
   pdev->dev_info = (struct nv_device_info){
      .type = NV_DEVICE_TYPE_DIS,
      .device_id = device,
      .chipset = cards[i].chipset,
      .sm = cards[i].is->sm,
      .gpc_count = cards[i].gpcs,
      .tpc_count = cards[i].tpcs,
      .mp_per_tpc = 2,
      .max_warps_per_mp = 48,
      .max_blocks_per_mp = cards[i].is->blocks,
      .nc_atom_size_B = 64,
      .cls_copy = cards[i].is->copy,
      .cls_eng2d = 0x902d,
      .cls_eng3d = cards[i].is->eng3d,
      .cls_m2mf = cards[i].is->m2mf,
      .cls_compute = cards[i].is->compute,
      .cls_gpfifo = cards[i].is->gpfifo,
      .vram_size_B = info[2] << 20,
      /* The CPU reaches all of it, but slowly, so that NVK should have the card copy large things. */
      .bar_size_B = MIN2(card.vram_visible, 256ull << 20),
      .max_smem_per_wg_kB = 100,
      .sm_smem_sizes_kB = {0, 8, 16, 32, 64, 100},
      .sm_smem_size_count = 6,
      .has_transfer_queue = card.copies,
   };
   snprintf(pdev->dev_info.device_name, sizeof(pdev->dev_info.device_name), "%s", cards[i].name);
   snprintf(pdev->dev_info.chipset_name, sizeof(pdev->dev_info.chipset_name), "%s", cards[i].chip);
   pdev->kmd_info.has_get_vram_used = true;
   pdev->kmd_info.no_snoop = !card.coherent;
   pdev->kmd_info.copies_beside = card.copies;
   pdev->bind_align_B = PAGE;
   pdev->sync_types = sync_types;
   *out = pdev;
   return VK_SUCCESS;
}
