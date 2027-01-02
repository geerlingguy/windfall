/*
 * SPDX-License-Identifier: MIT
 * xe_windfall_drm: what Mesa's Vulkan driver for Intel (anv) asks Linux's xe driver and libdrm for, answered over
 * WindfallAccelerator (include/windfall_intel.h). The structures are those of include/drm-uapi/xe_drm.h.
 *
 * - A VM is a context of the kernel's with a page table of its own, which this file writes: one connection for each. Its
 *   jobs run one after the other, so every exec queue of a VM is the same.
 * - VRAM comes from the kernel in blocks, all of it mapped. "System memory" is the host window, or VRAM once that is full.
 * - Every job starts with new translations (wf_xe_job), so a changed table only has to be in VRAM before it is sent.
 * - A fence is a number of a context's. Waiting for another context, or for what isn't sent yet, happens here on the CPU.
 * - Left out: memory of the program's own (userptr), sharing with other processes, compression, other engines than the
 *   render engine, counters.
 */
#include "xe_windfall.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <xf86drm.h>

#include "drm-uapi/xe_drm.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"
#include "util/vma.h"

#include "windfall_abi.h"
#include "windfall_intel.h"

/* IOKit, declared here: the build has no Apple SDK. On Linux the tests bring their own. */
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
#define IO_BUSY 0xe00002d5u    /* kIOReturnBusy */
#define IO_TIMEOUT 0xe00002d6u /* kIOReturnTimeout */

#define PAGE 4096ull
#define LARGE (2ull << 20)
#define VRAM_STEP (64ull << 20) /* what to ask the kernel for at a time */
#define HOST_STEP (4ull << 20)  /* the window is small, and for every program */
#define CLEARED (4ull << 20)    /* new buffers up to this size are zeros, as Linux's all are */

/* Entries of the page table (Linux's xe_pt.c, xelp_pte_encode_bo). Tables are read uncached */
#define PTE_PRESENT 3ull /* and writable */
#define PTE_TABLE (PTE_PRESENT | 3ull << 3)
#define PTE_LARGE (1ull << 7)
#define PTE_NULL (1ull << 9)
#define PTE_ATOMICS (1ull << 10)
#define PTE_VRAM (1ull << 11)
#define PTE_ADDRESS 0xffffffffff000ull

struct table {
   uint64_t at; /* in VRAM */
   uint32_t used;
   uint32_t released; /* after this job of its context, once it's on the list of free ones */
   struct table *next;
   uint64_t none; /* what the card sees where entry[] is 0 */
   uint64_t entry[512];
   struct table *below[512];
};

struct vm {
   bool there, lost;
   io_connect_t conn;
   uint32_t sent, done;
   const volatile uint32_t *fence; /* in VRAM, with the numbers from before this program had the context */
   uint32_t before;
   struct table root, *spare;
   uint64_t none[4]; /* struct table's, by level. With a scratch page, which anv wants: there the card reads past the ends of
                      * buffers. All of it reads as 0 */
   uint64_t scratch; /* two tables, or 0 */
};

struct place { /* of a buffer, in a VM */
   uint32_t vm;
   uint64_t address, size;
};
struct bo {
   bool there;
   uint64_t offset, size; /* as ALLOC gives them */
   struct util_dynarray places;
   bool lent;    /* another program's memory, or a monitor's */
   bool scanned; /* a monitor reads it, which doesn't look into the card's caches */
};

struct point {
   uint64_t value;
   uint32_t vm, seq;
};
struct sync { /* a binary one counts from 0 to 1 */
   bool there;
   uint64_t value;             /* reached */
   struct util_dynarray later; /* struct point, on their way, in order */
};

static struct {
   bool there;
   io_connect_t conn; /* owns the memory. The first VM's too */
   bool conn_used;
   uint32_t before; /* as in struct vm */
   uint64_t vram_first, vram_bytes, used_vram, used_host;
   uint64_t host_address, host_bytes;
   uint8_t *vram, *host;
   bool coherent;
   struct wf_xe_facts facts;
   struct util_vma_heap heap[2]; /* VRAM, host window */
   struct util_dynarray vms, bos, syncs, queues; /* struct vm *, bo, sync, uint32_t: the VM. Their handles are the index + 1 */
} card;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER; /* something was sent or signaled */
static pthread_once_t once = PTHREAD_ONCE_INIT;

static int call(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
   return IOConnectCallMethod(c, sel, in, nin, NULL, 0, out, &nout, NULL, NULL);
}

static io_connect_t connect_card(void)
{
#ifndef __APPLE__
   if (!IOServiceMatching)
      return 0;
#endif
   io_connect_t conn = 0;
   io_object_t s = IOServiceGetMatchingService(0, IOServiceMatching(WF_SERVICE_CLASS));
   if (!s)
      s = IOServiceGetMatchingService(0, IOServiceNameMatching(WF_SERVICE_CLASS)); /* an extension only has the name */
   if (!s)
      return 0;
   const int r = IOServiceOpen(s, mach_task_self_, 0, &conn);
   IOObjectRelease(s);
   return r ? 0 : conn;
}

/* Gives a connection its context. Returns the offset of its root, or 0 */
static uint64_t open_context(io_connect_t c)
{
   uint64_t none = 0, root = 0;
   uint32_t n = 1;
   return IOConnectCallMethod(c, WF_SEL_PUSH, &none, 1, NULL, 0, &root, &n, NULL, NULL) ? 0 : root;
}

static void card_open(void)
{
   uint64_t info[9], host[2], address, size;
   if (!(card.conn = connect_card()))
      return;
   if (call(card.conn, WF_SEL_INFO, NULL, 0, info, 9) || !(info[8] & WF_CAP_INTEL) || !(info[8] & WF_CAP_CHANNELS) ||
       call(card.conn, WF_SEL_HOST, NULL, 0, host, 2))
      goto fail;
   card.coherent = info[8] & WF_CAP_COHERENT;
   /* Not write-combined on the Altra, as in nvkmd_windfall.c */
   const char *map = getenv("WINDFALL_VRAM_MAP");
   if (IOConnectMapMemory64(card.conn, WF_MAP_VRAM, mach_task_self_, &address, &size, 1 | (map ? strtoul(map, NULL, 0) : 0)))
      goto fail;
   card.vram = (uint8_t *)(uintptr_t)address;
   card.vram_first = info[4];
   card.vram_bytes = info[5];
   if (size < info[4] + info[5]) {
      fprintf(stderr, "windfall: the CPU doesn't reach all of the card's memory (resizable BAR)\n");
      goto fail;
   }
   vram_fixup_install(card.vram, size);
   if (host[1] && !IOConnectMapMemory64(card.conn, WF_MAP_HOST_WINDOW, mach_task_self_, &address, &size, 1)) {
      card.host = (uint8_t *)(uintptr_t)address;
      card.host_address = host[0];
      card.host_bytes = MIN2(size, host[1]);
   }
   const uint64_t root = open_context(card.conn);
   if (!root) {
      fprintf(stderr, "windfall: no context for drawing is free\n");
      goto fail;
   }
   card.before = *(const volatile uint32_t *)(card.vram + root - WF_XE_CONTEXT_ROOT + WF_XE_CONTEXT_FENCE);
   const volatile uint32_t *facts = (const volatile uint32_t *)(card.vram + root + WF_XE_ROOT_TO_FACTS);
   for (unsigned i = 0; i < sizeof(card.facts) / 4; i++)
      ((uint32_t *)&card.facts)[i] = facts[i];
   if (card.facts.magic != WF_XE_FACTS) {
      fprintf(stderr, "windfall: windfall-intel is another version than this program\n");
      goto fail;
   }
   for (unsigned i = 0; i < ARRAY_SIZE(card.heap); i++) {
      util_vma_heap_init(&card.heap[i], 0, 0);
      card.heap[i].alloc_high = false;
   }
   card.vms = card.bos = card.syncs = card.queues = UTIL_DYNARRAY_INIT;
   card.there = true;
   return;
fail:
   IOServiceClose(card.conn);
   card.conn = 0;
}

static bool have_card(void)
{
   pthread_once(&once, card_open);
   return card.there;
}

/* Before Mesa reads it. The kernel's contexts have no memory for what compression needs cleared */
__attribute__((constructor)) static void no_compression(void)
{
   const char *is = getenv("INTEL_DEBUG");
   char all[256];
   snprintf(all, sizeof(all), "%s%snoccs", is ? is : "", is && *is ? "," : "");
   setenv("INTEL_DEBUG", all, 1);
}

static int fail(int error)
{
   errno = error;
   return -1;
}

/* ---------------------------------------------------------------------------------------------------------- memory */

static uint64_t memory_alloc(bool host, uint64_t size, uint64_t align)
{
   if (host && !card.host_bytes)
      return 0;
   struct util_vma_heap *heap = &card.heap[host];
   uint64_t at = util_vma_heap_alloc(heap, size, align);
   if (!at) {
      /* the kernel's blocks start at multiples of 64 KiB */
      const uint64_t least = align64(size + (align > 0x10000 ? align : 0), 0x10000), step = host ? HOST_STEP : VRAM_STEP;
      for (uint64_t bytes = MAX2(least, step);; bytes = least) {
         const uint64_t in[2] = {bytes, host ? WF_ALLOC_HOST : WF_ALLOC_TOP};
         uint64_t block;
         if (!call(card.conn, WF_SEL_ALLOC, in, 2, &block, 1)) {
            util_vma_heap_free(heap, block, bytes);
            at = util_vma_heap_alloc(heap, size, align);
            break;
         }
         if (bytes == least)
            break;
      }
   }
   if (at)
      *(host ? &card.used_host : &card.used_vram) += size;
   return at;
}

static void memory_free(uint64_t at, uint64_t size)
{
   const bool host = at >= WF_HOST_OFFSET;
   util_vma_heap_free(&card.heap[host], at, size);
   *(host ? &card.used_host : &card.used_vram) -= size;
}

static uint8_t *cpu_of(uint64_t at)
{
   return at >= WF_HOST_OFFSET ? card.host + (at - WF_HOST_OFFSET) : card.vram + at;
}

static void clear(uint64_t at, uint64_t size) /* memset() may use instructions that the card's memory doesn't take */
{
   volatile uint64_t *p = (volatile uint64_t *)cpu_of(at);
   for (uint64_t i = 0; i < size / 8; i++)
      p[i] = 0;
}

static void *lookup(struct util_dynarray *all, uint32_t handle, size_t size)
{
   return handle && handle <= all->size / size ? (char *)all->data + (handle - 1) * size : NULL;
}
static struct bo *bo_of(uint32_t handle)
{
   struct bo *bo = lookup(&card.bos, handle, sizeof(*bo));
   return bo && bo->there ? bo : NULL;
}
static struct vm *vm_of(uint32_t handle)
{
   struct vm **vm = lookup(&card.vms, handle, sizeof(*vm));
   return vm && (*vm)->there ? *vm : NULL;
}
static struct sync *sync_of(uint32_t handle)
{
   struct sync *s = lookup(&card.syncs, handle, sizeof(*s));
   return s && s->there ? s : NULL;
}

/* Where the next buffer goes, if it has about this size: the renderer makes its images on one thread */
static struct { uint64_t offset, size; bool used; } place;

static int bo_create(struct drm_xe_gem_create *c)
{
   const bool host = c->placement == 1;
   if (!c->size || c->size % PAGE || !c->placement)
      return fail(EINVAL);
   const uint64_t align = !host && c->size >= LARGE ? LARGE : c->size >= 0x10000 ? 0x10000 : PAGE;
   const bool lent = place.offset && c->size >= place.size && c->size < align64(place.size, 0x10000) + 0x10000;
   uint64_t at = lent ? place.offset : memory_alloc(host, c->size, align);
   if (!at && host)
      at = memory_alloc(false, c->size, align);
   if (!at)
      return fail(ENOMEM);
   if (lent)
      place.offset = 0, place.used = true;
   else if (c->size <= CLEARED)
      clear(at, c->size);
   uint32_t i = 0, n = util_dynarray_num_elements(&card.bos, struct bo);
   while (i < n && util_dynarray_element(&card.bos, struct bo, i)->there)
      i++;
   if (i == n)
      (void)!util_dynarray_grow(&card.bos, struct bo, 1);
   *util_dynarray_element(&card.bos, struct bo, i) = (struct bo){true, at, c->size, UTIL_DYNARRAY_INIT, lent, lent && at < card.vram_first};
   c->handle = i + 1;
   return 0;
}

/* ------------------------------------------------------------------------------------------------------ page tables */

static bool reached(const struct vm *vm, uint32_t seq) { return vm->lost || (int32_t)(vm->done - seq) >= 0; }

static void look(struct vm *vm) /* how far its context is, which takes no call */
{
   if (!vm->there || vm->done == vm->sent)
      return;
   vm->done = vm->fence[0] - vm->before;
   if (vm->fence[WF_XE_LOST / 4])
      vm->lost = true;
}

static void set_entry(struct table *t, unsigned i, uint64_t v)
{
   t->used += !!v - !!t->entry[i];
   t->entry[i] = v;
   ((volatile uint64_t *)(card.vram + t->at))[i] = v ? v : t->none;
}

static void fill(uint64_t at, uint64_t v)
{
   for (unsigned i = 0; i < 512; i++)
      ((volatile uint64_t *)(card.vram + at))[i] = v;
}

static struct table *table_new(struct vm *vm, int level)
{
   struct table *t = vm->spare;
   if (t) {
      if (!reached(vm, t->released))
         look(vm);
      if (reached(vm, t->released)) {
         vm->spare = t->next;
         t->used = 0;
         if (t->none != vm->none[level])
            fill(t->at, t->none = vm->none[level]);
         return t; /* nothing is in it any more */
      }
   }
   t = calloc(1, sizeof(*t));
   if (t && !(t->at = memory_alloc(false, PAGE, PAGE))) {
      free(t);
      return NULL;
   }
   if (t)
      fill(t->at, t->none = vm->none[level]);
   return t;
}

static void table_release(struct vm *vm, struct table *t)
{
   for (unsigned i = 0; i < 512; i++) {
      if (t->below[i])
         table_release(vm, t->below[i]);
      t->below[i] = NULL;
      if (t->entry[i])
         set_entry(t, i, 0);
   }
   t->released = vm->sent;
   t->next = NULL;
   struct table **last = &vm->spare;
   while (*last)
      last = &(*last)->next;
   *last = t;
}

enum kind { MAP, NOTHING, NOTHING_OF }; /* NOTHING_OF: only what shows the memory from `from` to `to` */
struct change {
   enum kind kind;
   uint64_t flags; /* of MAP, without the bits that differ with the size */
   unsigned pat2;  /* bit 2 of the PAT index, which is elsewhere in large entries */
   bool memory;    /* not PTE_NULL */
   uint64_t from, to;
};

static uint64_t entry_for(const struct change *c, uint64_t from, int level)
{
   return c->flags | (c->memory ? from : 0) | (level ? PTE_LARGE | (uint64_t)c->pat2 << 12 : (uint64_t)c->pat2 << 7);
}

/* `from` is the memory at the address `at` */
static int change(struct vm *vm, struct table *t, int level, uint64_t at, uint64_t end, const struct change *c, uint64_t from)
{
   const int shift = 12 + 9 * level;
   const uint64_t span = 1ull << shift;
   while (at < end) {
      const unsigned i = at >> shift & 511;
      const uint64_t stop = MIN2(end, (at & ~(span - 1)) + span);
      const bool whole = stop - at == span;
      const uint64_t old = t->entry[i];
      if (c->kind == NOTHING_OF && !t->below[i]) {
         const uint64_t shows = old & PTE_ADDRESS & ~(span - 1);
         const bool same = old && !(old & PTE_NULL) && shows >= c->from && shows < c->to;
         if (same)
            set_entry(t, i, 0);
      } else if (c->kind == NOTHING && !old) {
         /* nothing there */
      } else if (c->kind != NOTHING_OF && whole &&
                 (c->kind == NOTHING || !level || (level <= 2 && (!c->memory || from % span == 0)))) {
         if (t->below[i])
            table_release(vm, t->below[i]);
         t->below[i] = NULL;
         set_entry(t, i, c->kind == NOTHING ? 0 : entry_for(c, from, level));
      } else {
         struct table *below = t->below[i];
         if (!below) {
            if (!(below = table_new(vm, level - 1)))
               return fail(ENOMEM);
            if (old) { /* the same as smaller ones */
               const uint64_t small = span >> 9;
               const bool pat2 = old >> 12 & 1, last = level == 1;
               const uint64_t memory = old & PTE_NULL ? 0 : old & PTE_ADDRESS & ~(span - 1);
               const uint64_t flags = (old & ~PTE_ADDRESS & ~PTE_LARGE) | (last ? (uint64_t)pat2 << 7 : PTE_LARGE | (uint64_t)pat2 << 12);
               for (unsigned k = 0; k < 512; k++)
                  set_entry(below, k, flags | (old & PTE_NULL ? 0 : memory + k * small));
            }
            t->below[i] = below;
            set_entry(t, i, below->at | PTE_TABLE);
         }
         const int r = change(vm, below, level - 1, at, stop, c, from);
         if (!below->used) {
            t->below[i] = NULL;
            set_entry(t, i, 0);
            table_release(vm, below);
         }
         if (r)
            return r;
      }
      from += stop - at;
      at = stop;
   }
   return 0;
}

/* What is written so far is in VRAM before anything that follows */
static void settle(struct vm *vm)
{
   __sync_synchronize();
   (void)*(const volatile uint64_t *)(card.vram + vm->root.at);
}

static int vm_create(struct drm_xe_vm_create *c)
{
   struct vm *vm = calloc(1, sizeof(*vm));
   if (!vm)
      return fail(ENOMEM);
   const bool first = !card.conn_used;
   vm->conn = first ? card.conn : connect_card();
   vm->root.at = vm->conn ? open_context(vm->conn) : 0;
   if (!vm->root.at) {
      if (vm->conn && !first)
         IOServiceClose(vm->conn);
      free(vm);
      return fail(ENOSPC);
   }
   if (first) {
      card.conn_used = true;
      clear(vm->root.at, PAGE); /* an earlier VM's */
   }
   if (c->flags & DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE && (vm->scratch = memory_alloc(false, 2 * PAGE, PAGE))) {
      const uint64_t large = PTE_PRESENT | PTE_NULL | PTE_LARGE;
      vm->none[0] = PTE_PRESENT | PTE_NULL;
      vm->none[1] = vm->none[2] = large; /* a large entry can't be higher than that */
      vm->none[3] = vm->scratch | PTE_TABLE;
      vm->root.none = (vm->scratch + PAGE) | PTE_TABLE;
      fill(vm->scratch, large);
      fill(vm->scratch + PAGE, vm->none[3]);
      fill(vm->root.at, vm->root.none);
   }
   vm->fence = (const volatile uint32_t *)(card.vram + vm->root.at - WF_XE_CONTEXT_ROOT + WF_XE_CONTEXT_FENCE);
   if (!first)
      vm->before = vm->fence[0];
   else
      vm->before = card.before; /* the kernel goes on counting, also for another VM */
   vm->sent = vm->done = vm->fence[0] - vm->before;
   vm->there = true;
   util_dynarray_append(&card.vms, vm);
   c->vm_id = util_dynarray_num_elements(&card.vms, struct vm *);
   return 0;
}

static int wait_for(struct vm *vm, uint32_t seq, uint64_t end_ns);
static void tables_free(struct table *t)
{
   for (unsigned i = 0; i < 512; i++) {
      if (!t->below[i])
         continue;
      tables_free(t->below[i]);
      memory_free(t->below[i]->at, PAGE);
      free(t->below[i]);
   }
}
static int vm_destroy(uint32_t id)
{
   struct vm *vm = vm_of(id);
   if (!vm)
      return fail(ENOENT);
   wait_for(vm, vm->sent, UINT64_MAX);
   vm->there = false;
   tables_free(&vm->root);
   clear(vm->root.at, PAGE);
   if (vm->scratch)
      memory_free(vm->scratch, 2 * PAGE);
   for (struct table *t = vm->spare, *next; t; t = next) {
      next = t->next;
      memory_free(t->at, PAGE);
      free(t);
   }
   vm->spare = NULL;
   if (vm->conn == card.conn)
      card.conn_used = false;
   else
      IOServiceClose(vm->conn);
   util_dynarray_foreach(&card.bos, struct bo, bo) {
      if (!bo->there)
         continue;
      struct place *to = bo->places.data;
      util_dynarray_foreach(&bo->places, struct place, p)
         if (p->vm != id)
            *to++ = *p;
      bo->places.size = (char *)to - (char *)bo->places.data;
   }
   return 0; /* the structure stays, for fences */
}

static int bind(uint32_t id, struct vm *vm, const struct drm_xe_vm_bind_op *o)
{
   struct change c = {.kind = NOTHING};
   uint64_t from = 0;
   struct bo *bo = NULL;
   if (o->op == DRM_XE_VM_BIND_OP_UNMAP_ALL) {
      if (!(bo = bo_of(o->obj)))
         return fail(ENOENT);
      const bool host = bo->offset >= WF_HOST_OFFSET;
      c.kind = NOTHING_OF;
      c.from = host ? card.host_address + (bo->offset - WF_HOST_OFFSET) : bo->offset;
      c.to = c.from + bo->size;
      struct place *to = bo->places.data;
      util_dynarray_foreach(&bo->places, struct place, p) {
         if (p->vm == id)
            change(vm, &vm->root, 4, p->address, p->address + p->size, &c, 0);
         else
            *to++ = *p;
      }
      bo->places.size = (char *)to - (char *)bo->places.data;
      return 0;
   }
   if (!o->range || (o->range | o->addr) % PAGE || o->addr >> 48 || o->range > (1ull << 48) - o->addr)
      return fail(EINVAL);
   if (o->op == DRM_XE_VM_BIND_OP_MAP) {
      c.kind = MAP;
      c.flags = PTE_PRESENT;
      if (o->flags & DRM_XE_VM_BIND_FLAG_NULL) {
         c.flags |= PTE_NULL;
      } else {
         if (!(bo = bo_of(o->obj)))
            return fail(ENOENT);
         if (o->obj_offset % PAGE || o->obj_offset > bo->size || o->range > bo->size - o->obj_offset)
            return fail(EINVAL);
         const bool host = bo->offset >= WF_HOST_OFFSET;
         from = (host ? card.host_address + (bo->offset - WF_HOST_OFFSET) : bo->offset) + o->obj_offset;
         /* the compressed kinds as their plain ones: 9 as 0, and 11, for pictures on a monitor, as 6 */
         const unsigned pat = bo->scanned ? 3 /* uncached */ : o->pat_index == 9 ? 0 : o->pat_index == 11 ? 6 : o->pat_index;
         c.memory = true;
         c.flags |= (host ? 0 : PTE_VRAM | PTE_ATOMICS) | (uint64_t)(pat & 3) << 3 | (uint64_t)(pat >> 3 & 1) << 62 | (uint64_t)(pat >> 4 & 1) << 61;
         c.pat2 = pat >> 2 & 1;
         const struct place p = {id, o->addr, o->range};
         bool known = false;
         util_dynarray_foreach(&bo->places, struct place, is)
            known |= is->vm == id && is->address <= p.address && is->address + is->size >= p.address + p.size;
         if (!known)
            util_dynarray_append(&bo->places, p);
      }
   } else if (o->op != DRM_XE_VM_BIND_OP_UNMAP) {
      return o->op == DRM_XE_VM_BIND_OP_PREFETCH ? 0 : fail(ENOMEM); /* Mesa takes that for an answer */
   }
   return change(vm, &vm->root, 4, o->addr, o->addr + o->range, &c, from);
}

/* ---------------------------------------------------------------------------------------------------------- fences */

/* Waits without the lock. 0, or ETIME */
static int wait_for(struct vm *vm, uint32_t seq, uint64_t end_ns)
{
   look(vm);
   const io_connect_t conn = vm->conn;
   while (!reached(vm, seq)) {
      const uint64_t now = os_time_get_nano();
      if (now >= end_ns)
         return ETIME;
      const uint64_t in[2] = {seq, MIN2((end_ns - now) / 1000 + 1, 1000000)};
      uint64_t last = 0;
      pthread_mutex_unlock(&lock);
      const int r = call(conn, WF_SEL_WAIT, in, 2, &last, 1);
      pthread_mutex_lock(&lock);
      if (r && (uint32_t)r != IO_TIMEOUT)
         vm->lost = true;
      look(vm);
      if (!r && !reached(vm, seq))
         vm->done = seq;
   }
   return 0;
}

static struct vm *vm_ever(uint32_t handle) { return *(struct vm **)lookup(&card.vms, handle, sizeof(struct vm *)); }

static void sync_look(struct sync *s)
{
   struct point *p = s->later.data;
   unsigned n = util_dynarray_num_elements(&s->later, struct point), passed = 0;
   while (passed < n) {
      struct vm *vm = vm_ever(p[passed].vm);
      if (!reached(vm, p[passed].seq))
         look(vm);
      if (!reached(vm, p[passed].seq))
         break;
      s->value = MAX2(s->value, p[passed].value);
      passed++;
   }
   if (passed) {
      memmove(p, p + passed, (n - passed) * sizeof(*p));
      s->later.size = (n - passed) * sizeof(*p);
   }
}

static const struct point *sync_point(const struct sync *s, uint64_t value) /* the first that gets it there */
{
   util_dynarray_foreach(&s->later, struct point, p)
      if (p->value >= value)
         return p;
   return NULL;
}

static void sync_send(struct sync *s, bool timeline, uint64_t value, uint32_t vm, uint32_t seq)
{
   if (!timeline) {
      util_dynarray_clear(&s->later);
      s->value = 0;
      value = 1;
   }
   const struct point p = {value, vm, seq};
   util_dynarray_append(&s->later, p);
}

static void sync_set(struct sync *s, bool timeline, uint64_t value)
{
   if (!timeline)
      util_dynarray_clear(&s->later);
   s->value = timeline ? MAX2(s->value, value) : 1;
}

/* points: NULL for binary ones. A wait for any, or for all */
static int sync_wait(const uint32_t *handles, const uint64_t *points, unsigned n, int64_t end, uint32_t flags, uint32_t *first)
{
   const bool all = flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, sent = flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
   const uint64_t end_ns = end < 0 ? 0 : (uint64_t)end;
   for (;;) {
      unsigned left = 0;
      uint32_t vm = 0, seq = 0;
      for (unsigned i = 0; i < n; i++) {
         struct sync *s = sync_of(handles[i]);
         if (!s)
            return fail(ENOENT);
         const uint64_t value = points ? points[i] : 1;
         sync_look(s);
         const struct point *p = s->value >= value ? NULL : sync_point(s, value);
         if (s->value >= value || (p && sent)) {
            if (!all) {
               if (first)
                  *first = i;
               return 0;
            }
            continue;
         }
         if (!p && !sent && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
            return fail(EINVAL);
         if (p && !vm)
            vm = p->vm, seq = p->seq;
         left++;
      }
      if (!left) {
         if (first)
            *first = 0;
         return 0;
      }
      const uint64_t now = os_time_get_nano();
      if (now >= end_ns)
         return fail(ETIME);
      if (vm && (all || left == 1)) {
         wait_for(vm_ever(vm), seq, end_ns);
      } else if (vm) { /* any of several: in short steps */
         wait_for(vm_ever(vm), seq, MIN2(end_ns, now + 200000));
      } else { /* nobody has sent it yet. The clock of the condition is the wall's */
         struct timespec t;
         clock_gettime(CLOCK_REALTIME, &t);
         const uint64_t until = t.tv_sec * 1000000000ull + t.tv_nsec + MIN2(end_ns - now, 1000000000ull);
         t.tv_sec = until / 1000000000ull, t.tv_nsec = until % 1000000000ull;
         pthread_cond_timedwait(&changed, &lock, &t);
      }
   }
}

/* Before a job of vm's (0: of none), what it has to wait for */
static int syncs_before(uint32_t vm, const struct drm_xe_sync *s, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      if (s[i].type > DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ || !sync_of(s[i].handle))
         return fail(EINVAL);
      if (s[i].flags & DRM_XE_SYNC_FLAG_SIGNAL)
         continue;
      const bool timeline = s[i].type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;
      const uint64_t value = timeline ? s[i].timeline_value : 1;
      struct sync *is = sync_of(s[i].handle);
      const struct point *p = is->value >= value ? NULL : sync_point(is, value);
      if (is->value >= value || (p && p->vm == vm))
         continue; /* a context's jobs are in order */
      if (sync_wait(&s[i].handle, &value, 1, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL))
         return -1;
   }
   return 0;
}

static void syncs_after(uint32_t id, const struct drm_xe_sync *s, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      struct sync *is = sync_of(s[i].handle);
      if (!is || !(s[i].flags & DRM_XE_SYNC_FLAG_SIGNAL))
         continue;
      const bool timeline = s[i].type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;
      if (id)
         sync_send(is, timeline, s[i].timeline_value, id, vm_ever(id)->sent);
      else
         sync_set(is, timeline, s[i].timeline_value);
   }
   pthread_cond_broadcast(&changed);
}

static int exec(const struct drm_xe_exec *e)
{
   const uint32_t *queue = lookup(&card.queues, e->exec_queue_id, sizeof(*queue));
   const uint32_t id = queue ? *queue : 0;
   struct vm *vm = vm_of(id);
   const struct drm_xe_sync *syncs = (const void *)(uintptr_t)e->syncs;
   if (!vm || e->num_batch_buffer > 1)
      return fail(EINVAL);
   if (syncs_before(id, syncs, e->num_syncs))
      return -1;
   look(vm);
   if (vm->lost)
      return fail(ECANCELED);
   if (e->num_batch_buffer) {
      const uint64_t zero = 0, batch = e->address & 0xffffffffffffull;
      __sync_synchronize();
      for (;;) {
         uint64_t seq = 0;
         uint32_t n = 1;
         const uint32_t r = IOConnectCallMethod(vm->conn, WF_SEL_PUSH, &zero, 1, &batch, 8, &seq, &n, NULL, NULL);
         if (!r) {
            vm->sent = seq;
            break;
         }
         if (r != IO_BUSY) {
            fprintf(stderr, "windfall: the card doesn't take commands any more (0x%x)\n", r);
            vm->lost = true;
            return fail(ECANCELED);
         }
         if (vm->done == vm->sent)
            usleep(100); /* another program's messages are in the way */
         else
            wait_for(vm, vm->done + 1, UINT64_MAX);
      }
   }
   syncs_after(id, syncs, e->num_syncs);
   return 0;
}

static int vm_bind(const struct drm_xe_vm_bind *b)
{
   struct vm *vm = vm_of(b->vm_id);
   const struct drm_xe_sync *syncs = (const void *)(uintptr_t)b->syncs;
   if (!vm)
      return fail(ENOENT);
   if (syncs_before(0, syncs, b->num_syncs))
      return -1;
   const struct drm_xe_vm_bind_op *o = b->num_binds > 1 ? (const void *)(uintptr_t)b->vector_of_binds : &b->bind;
   int r = 0;
   for (uint32_t i = 0; !r && i < b->num_binds; i++)
      r = bind(b->vm_id, vm, &o[i]);
   if (b->num_binds)
      settle(vm);
   if (!r)
      syncs_after(0, syncs, b->num_syncs);
   return r;
}

/* ------------------------------------------------------------------------------------------------------- the card */

static int give(struct drm_xe_device_query *q, const void *data, size_t size)
{
   if (!q->size) {
      q->size = size;
      return 0;
   }
   if (q->size != size)
      return fail(EINVAL);
   memcpy((void *)(uintptr_t)q->data, data, size);
   return 0;
}

static int query(struct drm_xe_device_query *q)
{
   const struct wf_xe_facts *f = &card.facts;
   switch (q->query) {
   case DRM_XE_DEVICE_QUERY_ENGINES: {
      uint64_t data[(sizeof(struct drm_xe_query_engines) + sizeof(struct drm_xe_engine)) / 8] = {0};
      struct drm_xe_query_engines *e = (void *)data;
      e->num_engines = 1;
      e->engines[0].instance.engine_class = DRM_XE_ENGINE_CLASS_RENDER;
      return give(q, data, sizeof(data));
   }
   case DRM_XE_DEVICE_QUERY_MEM_REGIONS: {
      uint64_t data[(sizeof(struct drm_xe_query_mem_regions) + 2 * sizeof(struct drm_xe_mem_region)) / 8] = {0};
      struct drm_xe_query_mem_regions *m = (void *)data;
      m->num_mem_regions = 2;
      m->mem_regions[0] = (struct drm_xe_mem_region){
         .mem_class = DRM_XE_MEM_REGION_CLASS_SYSMEM, .instance = 0, .min_page_size = PAGE, .used = card.used_host,
         .total_size = card.host_bytes ? card.host_bytes : card.vram_bytes / 4}; /* without a window, as on Linux, it's VRAM: programs refuse a heap of 0 bytes */
      m->mem_regions[1] = (struct drm_xe_mem_region){
         .mem_class = DRM_XE_MEM_REGION_CLASS_VRAM, .instance = 1, .min_page_size = PAGE, .total_size = card.vram_bytes, .used = card.used_vram,
         .cpu_visible_size = card.vram_bytes, .cpu_visible_used = card.used_vram};
      return give(q, data, sizeof(data));
   }
   case DRM_XE_DEVICE_QUERY_CONFIG: {
      uint64_t data[sizeof(struct drm_xe_query_config) / 8 + DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY + 1] = {0};
      struct drm_xe_query_config *c = (void *)data;
      c->num_params = DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY + 1;
      c->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] = f->device | f->step << 16;
      c->info[DRM_XE_QUERY_CONFIG_FLAGS] = DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM;
      c->info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT] = PAGE;
      c->info[DRM_XE_QUERY_CONFIG_VA_BITS] = 48;
      c->info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] = 1; /* DRM_SCHED_PRIORITY_NORMAL */
      return give(q, data, sizeof(data));
   }
   case DRM_XE_DEVICE_QUERY_GT_LIST: {
      uint64_t data[(sizeof(struct drm_xe_query_gt_list) + sizeof(struct drm_xe_gt)) / 8] = {0};
      struct drm_xe_query_gt_list *g = (void *)data;
      g->num_gt = 1;
      g->gt_list[0] = (struct drm_xe_gt){.type = DRM_XE_QUERY_GT_TYPE_MAIN, .reference_clock = f->clock, .near_mem_regions = 2, .far_mem_regions = 1,
                                         .ip_ver_major = f->graphics / 100, .ip_ver_minor = f->graphics % 100, .ip_ver_rev = f->step};
      return give(q, data, sizeof(data));
   }
   case DRM_XE_DEVICE_QUERY_HWCONFIG:
      return give(q, f->table, MIN2(f->dwords, ARRAY_SIZE(f->table)) * 4);
   case DRM_XE_DEVICE_QUERY_GT_TOPOLOGY: {
      const struct {
         uint16_t type;
         uint32_t bytes;
         const void *mask;
      } all[] = {{DRM_XE_TOPO_DSS_GEOMETRY, 12, f->geometry}, {DRM_XE_TOPO_DSS_COMPUTE, 12, f->compute},
                 {DRM_XE_TOPO_L3_BANK, 4, &f->l3}, {DRM_XE_TOPO_SIMD16_EU_PER_DSS, 4, &f->units}};
      uint8_t data[4 * sizeof(struct drm_xe_query_topology_mask) + 32], *to = data;
      for (unsigned i = 0; i < ARRAY_SIZE(all); i++) {
         const struct drm_xe_query_topology_mask m = {.gt_id = 0, .type = all[i].type, .num_bytes = all[i].bytes};
         memcpy(to, &m, sizeof(m));
         memcpy(to + sizeof(m), all[i].mask, all[i].bytes);
         to += sizeof(m) + all[i].bytes;
      }
      return give(q, data, to - data);
   }
   case DRM_XE_DEVICE_QUERY_UC_FW_VERSION: {
      struct drm_xe_query_uc_fw_version v;
      if (q->size != sizeof(v))
         return fail(EINVAL);
      memcpy(&v, (void *)(uintptr_t)q->data, sizeof(v));
      if (v.uc_type != XE_QUERY_UC_TYPE_GUC_SUBMISSION)
         return fail(ENODEV);
      v.branch_ver = 0, v.major_ver = f->guc[0], v.minor_ver = f->guc[1], v.patch_ver = f->guc[2];
      return give(q, &v, sizeof(v));
   }
   default:
      return fail(EINVAL);
   }
}

static int sync_create(uint32_t flags, uint32_t *handle)
{
   uint32_t i = 0;
   const uint32_t n = util_dynarray_num_elements(&card.syncs, struct sync);
   while (i < n && util_dynarray_element(&card.syncs, struct sync, i)->there)
      i++;
   if (i == n)
      (void)!util_dynarray_grow(&card.syncs, struct sync, 1);
   *util_dynarray_element(&card.syncs, struct sync, i) = (struct sync){true, flags & DRM_SYNCOBJ_CREATE_SIGNALED ? 1 : 0, UTIL_DYNARRAY_INIT};
   *handle = i + 1;
   return 0;
}

static int sync_destroy(uint32_t handle)
{
   struct sync *s = sync_of(handle);
   if (!s)
      return fail(ENOENT);
   util_dynarray_fini(&s->later);
   s->there = false;
   return 0;
}

static int answer(unsigned long request, void *arg)
{
   switch (request) {
   case DRM_IOCTL_XE_DEVICE_QUERY:
      return query(arg);
   case DRM_IOCTL_XE_GEM_CREATE:
      return bo_create(arg);
   case DRM_IOCTL_GEM_CLOSE: {
      const uint32_t handle = ((struct drm_gem_close *)arg)->handle;
      struct bo *bo = bo_of(handle);
      if (!bo)
         return fail(ENOENT);
      while (bo->places.size) { /* Linux takes it out of every space too */
         const struct place p = *util_dynarray_element(&bo->places, struct place, 0);
         struct vm *vm = vm_of(p.vm);
         const struct drm_xe_vm_bind_op o = {.op = DRM_XE_VM_BIND_OP_UNMAP_ALL, .obj = handle};
         bind(p.vm, vm, &o);
         settle(vm);
      }
      util_dynarray_fini(&bo->places);
      if (!bo->lent)
         memory_free(bo->offset, bo->size);
      bo->there = false;
      return 0;
   }
   case DRM_IOCTL_XE_VM_CREATE:
      return vm_create(arg);
   case DRM_IOCTL_XE_VM_DESTROY:
      return vm_destroy(((struct drm_xe_vm_destroy *)arg)->vm_id);
   case DRM_IOCTL_XE_VM_BIND:
      return vm_bind(arg);
   case DRM_IOCTL_XE_EXEC_QUEUE_CREATE: {
      struct drm_xe_exec_queue_create *c = arg;
      if (!vm_of(c->vm_id) || c->width != 1)
         return fail(EINVAL);
      util_dynarray_append(&card.queues, c->vm_id);
      c->exec_queue_id = util_dynarray_num_elements(&card.queues, uint32_t);
      return 0;
   }
   case DRM_IOCTL_XE_EXEC_QUEUE_DESTROY:
      return 0;
   case DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY: {
      struct drm_xe_exec_queue_get_property *p = arg;
      const uint32_t *queue = lookup(&card.queues, p->exec_queue_id, sizeof(*queue));
      struct vm *vm = queue ? vm_of(*queue) : NULL;
      if (!vm || p->property != DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN)
         return fail(EINVAL);
      look(vm);
      p->value = vm->lost;
      return 0;
   }
   case DRM_IOCTL_XE_EXEC:
      return exec(arg);
   case DRM_IOCTL_SYNCOBJ_CREATE: {
      struct drm_syncobj_create *c = arg;
      return sync_create(c->flags, &c->handle);
   }
   case DRM_IOCTL_SYNCOBJ_DESTROY:
      return sync_destroy(((struct drm_syncobj_destroy *)arg)->handle);
   case DRM_IOCTL_SYNCOBJ_WAIT: {
      struct drm_syncobj_wait *w = arg;
      return sync_wait((const uint32_t *)(uintptr_t)w->handles, NULL, w->count_handles, w->timeout_nsec, w->flags, &w->first_signaled);
   }
   case DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT: {
      struct drm_syncobj_timeline_wait *w = arg;
      return sync_wait((const uint32_t *)(uintptr_t)w->handles, (const uint64_t *)(uintptr_t)w->points, w->count_handles, w->timeout_nsec, w->flags,
                       &w->first_signaled);
   }
   default:
      return fail(EINVAL); /* VM_GET_PROPERTY too: what faulted is in windfall-intel's log */
   }
}

int wf_xe_ioctl(int fd, unsigned long request, void *arg)
{
   if (!have_card())
      return fail(ENODEV);
   pthread_mutex_lock(&lock);
   const int r = answer(request, arg);
   const int error = errno;
   pthread_mutex_unlock(&lock);
   errno = error;
   return r;
}

void *wf_xe_map(uint32_t handle, uint64_t offset)
{
   pthread_mutex_lock(&lock);
   const struct bo *bo = bo_of(handle);
   void *p = bo && offset < bo->size ? cpu_of(bo->offset) + offset : MAP_FAILED;
   pthread_mutex_unlock(&lock);
   if (p == MAP_FAILED)
      errno = EINVAL;
   return p;
}

/* --------------------------------------------------------------------------------------------------------- libdrm */

static drmPciBusInfo bus_info;
static drmPciDeviceInfo device_info = {.vendor_id = 0x8086};
static drmDevice the_device;
static char *nodes[DRM_NODE_MAX];

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max)
{
   if (!have_card())
      return 0;
   static char render[] = WF_XE_NODE, none[] = "";
   for (unsigned i = 0; i < DRM_NODE_MAX; i++)
      nodes[i] = i == DRM_NODE_RENDER ? render : none;
   device_info.device_id = card.facts.device;
   device_info.revision_id = card.facts.step;
   the_device = (drmDevice){.nodes = nodes, .available_nodes = 1 << DRM_NODE_RENDER, .bustype = DRM_BUS_PCI, .businfo.pci = &bus_info, .deviceinfo.pci = &device_info};
   if (devices && max > 0)
      devices[0] = &the_device;
   return 1;
}
int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device) { return drmGetDevices2(flags, device, 1) == 1 ? 0 : -ENODEV; }
int drmDevicesEqual(drmDevicePtr a, drmDevicePtr b) { return a == b; } /* there is one */
void drmFreeDevice(drmDevicePtr *device) { *device = NULL; }
void drmFreeDevices(drmDevicePtr devices[], int n) {}

drmVersionPtr drmGetVersion(int fd)
{
   static char name[] = "xe", empty[] = "";
   static drmVersion version = {.version_major = 1, .version_minor = 1, .name_len = 2, .name = name, .date = empty, .desc = empty};
   return have_card() ? &version : NULL;
}
void drmFreeVersion(drmVersionPtr version) {}

int drmGetCap(int fd, uint64_t cap, uint64_t *value)
{
   *value = cap == DRM_CAP_SYNCOBJ || cap == DRM_CAP_SYNCOBJ_TIMELINE;
   return 0;
}
int drmIoctl(int fd, unsigned long request, void *arg) { return wf_xe_ioctl(fd, request, arg); }

#define LOCKED(what) \
   ({ \
      pthread_mutex_lock(&lock); \
      const int r_ = (what); \
      const int error_ = errno; \
      pthread_mutex_unlock(&lock); \
      errno = error_; \
      r_; \
   })

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) { return LOCKED(sync_create(flags, handle)); }
int drmSyncobjDestroy(int fd, uint32_t handle) { return LOCKED(sync_destroy(handle)); }
int drmSyncobjWait(int fd, uint32_t *handles, unsigned n, int64_t end, unsigned flags, uint32_t *first)
{
   return LOCKED(sync_wait(handles, NULL, n, end, flags, first)) ? -errno : 0;
}
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned n, int64_t end, unsigned flags, uint32_t *first)
{
   return LOCKED(sync_wait(handles, points, n, end, flags, first)) ? -errno : 0;
}

static int sync_each(const uint32_t *handles, const uint64_t *points, uint32_t n, bool reset)
{
   for (uint32_t i = 0; i < n; i++) {
      struct sync *s = sync_of(handles[i]);
      if (!s)
         return fail(ENOENT);
      if (reset) {
         util_dynarray_clear(&s->later);
         s->value = 0;
      } else {
         sync_set(s, points, points ? points[i] : 1);
      }
   }
   pthread_cond_broadcast(&changed);
   return 0;
}
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t n) { return LOCKED(sync_each(handles, NULL, n, true)); }
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t n) { return LOCKED(sync_each(handles, NULL, n, false)); }
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t n) { return LOCKED(sync_each(handles, points, n, false)); }

static int sync_values(const uint32_t *handles, uint64_t *points, uint32_t n, uint32_t flags)
{
   for (uint32_t i = 0; i < n; i++) {
      struct sync *s = sync_of(handles[i]);
      if (!s)
         return fail(ENOENT);
      sync_look(s);
      points[i] = s->value;
      if (flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED && s->later.size)
         points[i] = MAX2(points[i], util_dynarray_top_ptr(&s->later, struct point)->value);
   }
   return 0;
}
int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t n, uint32_t flags) { return LOCKED(sync_values(handles, points, n, flags)); }

static int sync_transfer(uint32_t to, uint64_t to_point, uint32_t from, uint64_t from_point, uint32_t flags)
{
   if (!sync_of(to) || !sync_of(from))
      return fail(ENOENT);
   const uint64_t value = from_point ? from_point : 1;
   if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT &&
       sync_wait(&from, &value, 1, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL))
      return -1;
   struct sync *d = sync_of(to), *s = sync_of(from);
   sync_look(s);
   const struct point *p = s->value >= value ? NULL : sync_point(s, value);
   if (s->value < value && !p)
      return fail(EINVAL);
   if (p) {
      const struct point is = *p; /* s may be d */
      sync_send(d, to_point, to_point, is.vm, is.seq);
   } else {
      sync_set(d, to_point, to_point);
   }
   pthread_cond_broadcast(&changed);
   return 0;
}
int drmSyncobjTransfer(int fd, uint32_t to, uint64_t to_point, uint32_t from, uint64_t from_point, uint32_t flags)
{
   return LOCKED(sync_transfer(to, to_point, from, from_point, flags));
}

/* Nothing is shared with other programs */
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *out) { return fail(ENOSYS); }
int drmSyncobjFDToHandle(int fd, int in, uint32_t *handle) { return fail(ENOSYS); }
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int file) { return fail(ENOSYS); }
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *file) { return fail(ENOSYS); }
int drmPrimeFDToHandle(int fd, int prime, uint32_t *handle) { return fail(ENOSYS); }

/* --------------------------------------------------------------------- for the renderer, as in nvkmd_windfall.c */

/* A second screen behind the card, such as the Altra's BMC, would need host memory. Not for these cards yet */
unsigned ac_windfall_vga_alloc(uint64_t bytes) { return 0; }
int ac_windfall_vga_show(unsigned name, unsigned w, unsigned h, unsigned pitch, unsigned *held) { return *held = 0, (int)0xe00002c7; /* kIOReturnUnsupported */ }

/* Frames that the desktop's renderer reads from this process's VRAM: each at a whole MiB, whose number is its name. 0: none.
 * The address is of the space that all programs of the kernel part share (WF_SEL_INFO) */
#define MIB (1ull << 20)
#define VRAM_ADDRESS (1ull << 40)
static struct { uint64_t offset, size; } frames[64];
unsigned ac_windfall_frame_alloc(uint64_t bytes, uint64_t *mc)
{
   if (!have_card() || !bytes)
      return 0;
   pthread_mutex_lock(&lock);
   unsigned i = 0, name = 0;
   while (i < ARRAY_SIZE(frames) && frames[i].size)
      i++;
   const uint64_t size = align64(bytes, MIB), offset = i < ARRAY_SIZE(frames) ? memory_alloc(false, size, MIB) : 0;
   if (offset) {
      frames[i].offset = offset, frames[i].size = size;
      *mc = VRAM_ADDRESS + offset;
      name = (unsigned)(offset >> 20);
   }
   pthread_mutex_unlock(&lock);
   return name;
}
void ac_windfall_frame_free(unsigned name)
{
   pthread_mutex_lock(&lock);
   for (unsigned i = 0; i < ARRAY_SIZE(frames); i++) {
      if (!frames[i].size || frames[i].offset >> 20 != name)
         continue;
      memory_free(frames[i].offset, frames[i].size);
      frames[i].size = 0;
   }
   pthread_mutex_unlock(&lock);
}
/* The name of another process's frame at the address that it told; 0 where no process has VRAM */
unsigned ac_windfall_frame_guest(uint64_t mc, uint64_t bytes)
{
   const uint64_t offset = mc - VRAM_ADDRESS, end = card.vram_first + card.vram_bytes;
   if (!have_card() || mc < VRAM_ADDRESS || offset < card.vram_first || offset & (MIB - 1) || offset >= end || bytes > end - offset)
      return 0;
   return (unsigned)(offset >> 20);
}

bool nvkmd_windfall_place_next_image(uint64_t offset, uint64_t size) /* the name that air_metal.c knows */
{
   pthread_mutex_lock(&lock);
   const bool used = place.used;
   place.offset = offset < (1ull << 40) ? offset : 0; /* not a second screen's */
   place.size = size;
   place.used = false;
   pthread_mutex_unlock(&lock);
   return used;
}
bool wf_xe_placing(void) { return place.offset != 0; }
