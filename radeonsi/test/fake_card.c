/*
 * SPDX-License-Identifier: MIT
 * fake_card: stands in for macOS's IOKit, Windfall's kernel module and a Navi 22, 32 or 48 card (as AC_WINDFALL_CARD says), so that radeonsi over
 * ac_windfall_drm.c runs on any Linux machine (radeonsi/build.sh linux). It has the memory (VRAM and the host window at
 * the addresses the page table gives them) and reads the command buffers as the card's command processor would: every
 * packet must be whole and known, and every address must be in that memory. It follows waits, fences, writes and copies,
 * but runs no shaders and draws nothing: a program's pixels stay as they were.
 *
 * At exit it prints "FAKE CARD: PASS" or "FAIL" with what it saw, and FAIL makes the exit status 9.
 * FAKE_CARD_HOST=pi5 gives the card the Pi 5 as its host: a 1 GiB window into VRAM, no coherent host window, and host
 * memory above 4 GiB.
 * FAKE_CARD_TAKEN=LOW,TOP takes that many MiB of VRAM for others first: from the start, as Metal buffers used to be
 * placed, and from the end (WF_ALLOC_TOP), -1 for all it gives.
 * FAKE_CARD_DUMP=FILE writes every command buffer there, decoded by Mesa.
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ac_debug.h"
#include "amdgfxregs.h"
#include "sid.h"
#include "windfall_abi.h"
#include "windfall_blocks.h"

#define FB_MC 0x8000000000ull
#define VRAM_BYTES (12272ull << 20)
#define HOST_PA (pi5 ? 0x104bc00000ull : 0xb4c00000ull)
#define WINDOW_BYTES (pi5 ? 1024ull << 20 : VRAM_BYTES)
#define HOST_BYTES (256ull << 20)
#define CLIENT_OFFSET (224ull << 20)

static bool pi5;
#define LOW_VRAM (2048ull << 20) /* low_vram_mib */
static uint8_t *vram, *host;
static uint64_t host_sizes[8]; /* the Pi 5's regions, HOST_APART from each other */
#define HOST_APART (32ull << 20)
static struct wf_block blocks[WF_MAX_BLOCKS];
static uint32_t nblocks;
static uint64_t in_low, in_low_most; /* what the program has below low_vram_mib */
static uint32_t seq;
static uint32_t regs[0x10000]; /* by dword offset: SH, context and uconfig registers */
static unsigned problems, draws, ordered, dispatches, copies;
static FILE *dump;
static unsigned gfx = 10, gfx_minor = 3, gfx_rev; /* the generation */

unsigned mach_task_self_;
void vram_fixup_install(void *base, uint64_t size) { (void)base, (void)size; } /* Linux maps this memory as normal */

static void bad(const char *what, uint64_t v)
{
   if (problems++ < 40)
      printf("FAKE CARD: %s (0x%" PRIx64 ")\n", what, v);
}

/* The CPU's pointer to size bytes at a GPU address, or NULL with a complaint. */
static void *at(uint64_t va, uint64_t size, const char *what)
{
   if (va >= FB_MC && va + size <= FB_MC + VRAM_BYTES)
      return vram + (va - FB_MC);
   if (va >= 2ull << 20 && va + size <= LOW_VRAM)
      return vram + va;
   if (pi5) {
      for (unsigned i = 0; i < 8; i++)
         if (va >= HOST_PA + i * HOST_APART && va + size <= HOST_PA + i * HOST_APART + host_sizes[i])
            return host + (va - HOST_PA);
   } else if (va >= HOST_PA && va + size <= HOST_PA + HOST_BYTES)
      return host + (va - HOST_PA);
   bad(what, va);
   return NULL;
}

static uint64_t va_from(const uint32_t *b) { return (uint64_t)(b[1] & 0xffff) << 32 | b[0]; }
static uint32_t reg(unsigned byte_offset) { return regs[byte_offset / 4]; }

/* A shader must be mapped and end (s_endpgm) before its padding does. */
static void check_shader(const char *what, uint32_t lo, uint32_t hi)
{
   const uint64_t va = (uint64_t)(hi & 0xff) << 40 | (uint64_t)lo << 8;
   const uint32_t *code = at(va, 4, what), end = gfx >= 11 ? 0xbfb00000 : 0xbf810000;
   if (dump && code)
      for (unsigned i = 0; i < 1024 && (!i || code[i - 1] != end); i++)
         fprintf(dump, "%s %08x", i % 8 ? "" : "\n  code", code[i]);
   for (unsigned i = 0; code && i < 65536; i++)
      if (code[i] == end)
         return;
   if (code)
      bad("a shader without an end", va);
}

/* The vertex shaders' outputs go through this memory: a share for each shader engine. */
static void check_attribute_ring(void)
{
   const uint64_t bytes = (gfx == 12 ? 4 : 3) * (G_03111C_MEM_SIZE(reg(R_03111C_SPI_ATTRIBUTE_RING_SIZE)) + 1ull) << 16;
   if (bytes > 16ull << 20)
      bad("an attribute ring of a wrong size", bytes);
   else
      at((uint64_t)reg(R_031118_SPI_ATTRIBUTE_RING_BASE) << 16, bytes, "an attribute ring outside memory");
}

static void check_draw(void)
{
   draws++;
   check_shader("a pixel shader outside memory", reg(R_00B020_SPI_SHADER_PGM_LO_PS), reg(R_00B024_SPI_SHADER_PGM_HI_PS));
   /* fragments that wait for each other: only an export ends that, and GFX11+ hangs without one */
   const uint32_t control = reg(gfx == 12 ? R_02806C_DB_SHADER_CONTROL : R_02880C_DB_SHADER_CONTROL);
   if (G_02880C_PRIMITIVE_ORDERED_PIXEL_SHADER(control)) {
      ordered++;
      if (!reg(gfx == 12 ? R_028650_SPI_SHADER_Z_FORMAT : R_028710_SPI_SHADER_Z_FORMAT) &&
          !reg(gfx == 12 ? R_028654_SPI_SHADER_COL_FORMAT : R_028714_SPI_SHADER_COL_FORMAT))
         bad("an ordered pixel shader without an export", control);
      if (gfx >= 11 ? !G_02880C_OVERRIDE_INTRINSIC_RATE_ENABLE(control)
                    : !G_00B02C_LOAD_COLLISION_WAVEID(reg(R_00B02C_SPI_SHADER_PGM_RSRC2_PS)) ||
                      !G_028C40_LOAD_COLLISION_WAVEID(reg(R_028C40_PA_SC_SHADER_CONTROL)))
         bad("an ordered pixel shader without its registers", control);
   }
   if (gfx >= 11)
      check_attribute_ring();
   if (gfx == 12) {
      check_shader("an NGG shader outside memory", reg(R_00B224_SPI_SHADER_PGM_LO_ES), reg(R_00B218_SPI_SHADER_PGM_HI_ES));
      for (unsigned i = 0; i < 8; i++)
         if (G_028EC0_FORMAT(reg(R_028EC0_CB_COLOR0_INFO + i * 4)) && (reg(R_028850_CB_TARGET_MASK) >> (4 * i) & 0xf))
            at((uint64_t)reg(R_028C60_CB_COLOR0_BASE + i * 0x24) << 8 | (uint64_t)(reg(R_028E40_CB_COLOR0_BASE_EXT + i * 4) & 0xff) << 40,
               256, "a color buffer outside memory");
      if (G_028018_FORMAT(reg(R_028018_DB_Z_INFO)))
         at((uint64_t)reg(R_028020_DB_Z_READ_BASE) << 8 | (uint64_t)(reg(R_028024_DB_Z_READ_BASE_HI) & 0xff) << 40, 256,
            "a depth buffer outside memory");
      return;
   }
   const uint32_t stages = reg(R_028B54_VGT_SHADER_STAGES_EN);
   if (gfx == 11 || G_028B54_PRIMGEN_EN(stages))
      check_shader("an NGG shader outside memory", reg(R_00B320_SPI_SHADER_PGM_LO_ES), reg(R_00B324_SPI_SHADER_PGM_HI_ES));
   else
      check_shader("a vertex shader outside memory", reg(R_00B120_SPI_SHADER_PGM_LO_VS), reg(R_00B124_SPI_SHADER_PGM_HI_VS));
   for (unsigned i = 0; i < 8; i++)
      if ((gfx == 11 ? G_028C70_FORMAT_GFX11(reg(R_028C70_CB_COLOR0_INFO + i * 0x3c))
                 : G_028C70_FORMAT_GFX6(reg(R_028C70_CB_COLOR0_INFO + i * 0x3c))) && (reg(R_028238_CB_TARGET_MASK) >> (4 * i) & 0xf))
         at((uint64_t)reg(R_028C60_CB_COLOR0_BASE + i * 0x3c) << 8 | (uint64_t)(reg(R_028E40_CB_COLOR0_BASE_EXT + i * 4) & 0xff) << 40,
            256, "a color buffer outside memory");
   if (G_028040_FORMAT(reg(R_028040_DB_Z_INFO)))
      at((uint64_t)reg(R_028048_DB_Z_READ_BASE) << 8 | (uint64_t)(reg(R_028068_DB_Z_READ_BASE_HI) & 0xff) << 40, 256,
         "a depth buffer outside memory");
}

static bool compare(unsigned func, uint32_t a, uint32_t b)
{
   switch (func) {
   case 0: return true;
   case 1: return a < b;
   case 2: return a <= b;
   case 3: return a == b;
   case 4: return a != b;
   case 5: return a >= b;
   default: return a > b;
   }
}

static void walk(uint64_t va, uint32_t dwords, unsigned depth);

static void packet(uint32_t header, const uint32_t *b, unsigned n, unsigned depth)
{
   const unsigned op = PKT3_IT_OPCODE_G(header);
   uint32_t *p;
   switch (op) {
   case PKT3_SET_SH_REG:
   case PKT3_SET_SH_REG_INDEX:
   case PKT3_SET_CONTEXT_REG:
   case PKT3_SET_UCONFIG_REG:
   case PKT3_SET_UCONFIG_REG_INDEX: {
      const unsigned base = op == PKT3_SET_CONTEXT_REG                             ? SI_CONTEXT_REG_OFFSET
                            : op == PKT3_SET_SH_REG || op == PKT3_SET_SH_REG_INDEX ? SI_SH_REG_OFFSET
                                                                                   : CIK_UCONFIG_REG_OFFSET;
      const unsigned first = base / 4 + (b[0] & 0xffff);
      for (unsigned i = 1; i < n; i++)
         if (first + i - 1 < 0x10000)
            regs[first + i - 1] = b[i];
         else
            bad("a register out of range", first + i - 1);
      break;
   }
   case PKT3_SET_CONTEXT_REG_PAIRS_PACKED:
      if (gfx != 11 || b[0] & 1 || n != 1 + b[0] / 2 * 3)
         bad("a malformed SET_CONTEXT_REG_PAIRS_PACKED", header);
      else
         for (unsigned i = 1; i < n; i += 3)
            for (unsigned k = 0; k < 2; k++)
               regs[SI_CONTEXT_REG_OFFSET / 4 + (b[i] >> 16 * k & 0xffff)] = b[i + 1 + k];
      break;
   case PKT3_SET_CONTEXT_REG_PAIRS:
   case PKT3_SET_SH_REG_PAIRS:
   case PKT3_SET_UCONFIG_REG_PAIRS: {
      const unsigned base = op == PKT3_SET_CONTEXT_REG_PAIRS ? SI_CONTEXT_REG_OFFSET
                            : op == PKT3_SET_SH_REG_PAIRS    ? SI_SH_REG_OFFSET
                                                             : CIK_UCONFIG_REG_OFFSET;
      if (gfx != 12 || n % 2)
         bad("a malformed SET_*_REG_PAIRS", header);
      else
         for (unsigned i = 0; i < n; i += 2)
            if (base / 4 + (b[i] & 0xffff) < 0x10000)
               regs[base / 4 + (b[i] & 0xffff)] = b[i + 1];
            else
               bad("a register out of range", b[i]);
      break;
   }
   case PKT3_CLEAR_STATE:
      memset(&regs[SI_CONTEXT_REG_OFFSET / 4], 0, 0x1000);
      break;
   case PKT3_INDIRECT_BUFFER:
      if (n != 3)
         bad("an INDIRECT_BUFFER of the wrong length", n);
      else if (!(b[2] >> 20 & 1) && depth)
         bad("an indirect buffer three levels deep", va_from(b));
      else
         walk(va_from(b), b[2] & 0xfffff, (b[2] >> 20 & 1) ? depth : depth + 1);
      break;
   case PKT3_WRITE_DATA:
      if (G_371_DST_SEL(b[0]) == V_371_MEMORY) {
         if ((p = at(va_from(b + 1), (n - 3) * 4, "WRITE_DATA outside memory")))
            memcpy(p, b + 3, (n - 3) * 4);
      }
      break;
   case PKT3_RELEASE_MEM: {
      const unsigned sel = b[1] >> 29;
      if (n != 7)
         bad("a RELEASE_MEM of the wrong length", n);
      else if (sel && (p = at(va_from(b + 2), sel == 1 ? 4 : 8, "RELEASE_MEM outside memory")))
         memcpy(p, b + 4, sel == 1 ? 4 : sel == 2 ? 8 : 0);
      break;
   }
   case PKT3_WAIT_REG_MEM:
      if ((b[0] >> 4 & 1) && (p = at(va_from(b + 1), 4, "WAIT_REG_MEM outside memory")) &&
          !compare(b[0] & 7, *p & b[4], b[3]))
         bad("a wait for something that never comes", va_from(b + 1));
      break;
   case PKT3_DMA_DATA: {
      const uint32_t bytes = b[5] & 0x3ffffff;
      const unsigned src = b[0] >> 29 & 3, dst = b[0] >> 20 & 3;
      if (!bytes)
         break; /* only waits for earlier copies */
      copies++;
      void *to = dst == 0 || dst == 3 ? at(va_from(b + 3), bytes, "a DMA_DATA target outside memory") : NULL;
      if (src == 2 && to)
         for (uint32_t i = 0; i + 4 <= bytes; i += 4)
            memcpy((uint8_t *)to + i, &b[1], 4);
      else if (src == 0 || src == 3) {
         const void *from = at(va_from(b + 1), bytes, "a DMA_DATA source outside memory");
         if (from && to)
            memmove(to, from, bytes);
      }
      break;
   }
   case PKT3_DISPATCH_DIRECT:
      dispatches++;
      check_shader("a compute shader outside memory", reg(R_00B830_COMPUTE_PGM_LO), reg(R_00B834_COMPUTE_PGM_HI));
      break;
   case PKT3_DRAW_INDEX_2:
      at(va_from(b + 1), 2, "an index buffer outside memory");
      check_draw();
      break;
   case PKT3_DRAW_INDEX_AUTO:
   case PKT3_DRAW_INDEX_OFFSET_2:
      check_draw();
      break;
   case PKT3_NOP:
   case PKT3_CONTEXT_CONTROL:
   case PKT3_ACQUIRE_MEM:
   case PKT3_EVENT_WRITE:
   case PKT3_PFP_SYNC_ME:
   case PKT3_NUM_INSTANCES:
   case PKT3_INDEX_TYPE:
   case PKT3_INDEX_BASE:
   case PKT3_INDEX_BUFFER_SIZE:
   case PKT3_SET_BASE:
   case PKT3_COPY_DATA:
      break;
   default:
      bad("a packet this program doesn't know", header);
   }
}

static void walk(uint64_t va, uint32_t dwords, unsigned depth)
{
   const uint32_t *ib = va & 3 ? NULL : at(va, dwords * 4ull, "a command buffer outside memory");
   if (!ib || !dwords) {
      bad("no command buffer", va);
      return;
   }
   if (dump) {
      struct ac_ib_parser parser = {.f = dump, .ib = (uint32_t *)ib, .num_dw = dwords, .gfx_level = gfx == 12 ? GFX12 : gfx == 11 ? GFX11 : gfx_minor == 1 ? GFX10 : GFX10_3,
                                    .family = gfx == 12 ? CHIP_GFX1201 : gfx == 11 ? (gfx_rev == 2 ? CHIP_NAVI33 : CHIP_NAVI32) : gfx_minor == 1 ? CHIP_NAVI14 : CHIP_NAVI22, .ip_type = AMD_IP_GFX};
      fprintf(dump, "\nIB at 0x%" PRIx64 ", %u dwords, submission %u\n", va, dwords, seq + 1);
      ac_parse_ib(&parser, "IB");
      fflush(dump);
   }
   for (uint32_t i = 0; i < dwords;) {
      const uint32_t h = ib[i++];
      if (h >> 30 != 3) {
         bad("not a type 3 packet", h);
         return;
      }
      const unsigned n = PKT_COUNT_G(h) + 1;
      if (PKT3_IT_OPCODE_G(h) == PKT3_NOP && n == 0x4000)
         continue; /* a one-dword NOP */
      if (n > dwords - i) {
         bad("a packet runs past the end of its buffer", h);
         return;
      }
      packet(h, ib + i, n, depth);
      i += n;
   }
}

__attribute__((destructor)) static void verdict(void)
{
   if (!seq)
      return;
   const bool ok = !problems && draws;
   printf("FAKE CARD: %s: %u submissions, %u draws (%u ordered), %u dispatches, %u CP copies, %u problems\n", ok ? "PASS" : "FAIL", seq,
          draws, ordered, dispatches, copies, problems);
   printf("FAKE CARD: at most %" PRIu64 " MiB in the part of VRAM with 32-bit addresses\n", in_low_most >> 20);
   fflush(stdout);
   if (!ok)
      _exit(9);
}

/* The kernel's alloc(), over its own allocator */
static int vram_block(const void *owner, uint64_t bytes, uint64_t flags, uint64_t *offset)
{
   const uint64_t size = (bytes + 0xffff) & ~0xffffull, client = WINDOW_BYTES - CLIENT_OFFSET;
   uint64_t lo = CLIENT_OFFSET, hi = WINDOW_BYTES;
   if (flags & WF_ALLOC_HIGH)
      lo = WINDOW_BYTES, hi = VRAM_BYTES;
   if (flags & WF_ALLOC_HOST)
      lo = WF_HOST_OFFSET, hi = lo + HOST_BYTES;
   const bool top = flags == WF_ALLOC_TOP;
   if (top)
      lo += wf_reserve(client);
   return wf_blocks_alloc(blocks, &nblocks, owner, size, lo, hi, top, offset);
}
static void count_low(void)
{
   in_low = 0;
   for (uint32_t i = 0; i < nblocks; i++)
      if (!blocks[i].owner && blocks[i].offset < LOW_VRAM)
         in_low += blocks[i].size;
   if (in_low > in_low_most)
      in_low_most = in_low;
}
static void take_for_others(void)
{
   const char *e = getenv("FAKE_CARD_TAKEN");
   long mib[2] = {0};
   if (!e || sscanf(e, "%ld,%ld", &mib[0], &mib[1]) != 2)
      return;
   uint64_t offset;
   for (unsigned k = 0; k < 2; k++)
      for (uint64_t step = 64; step; step >>= 1)
         while ((mib[k] < 0 || mib[k] >= (long)step) && vram_block(blocks, step << 20, k ? WF_ALLOC_TOP : 0, &offset))
            mib[k] -= mib[k] < 0 ? 0 : (long)step;
}

/* --- IOKit ---------------------------------------------------------------------------------------------------- */

static void *map(uint64_t bytes)
{
   void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (p == MAP_FAILED) {
      perror("fake card memory");
      exit(1);
   }
   return p;
}
void *IOServiceMatching(const char *name) { return (void *)name; }
void *IOServiceNameMatching(const char *name) { return (void *)name; }
unsigned IOServiceGetMatchingService(unsigned port, void *matching)
{
   (void)port;
   return !strcmp(matching, WF_SERVICE_CLASS);
}
int IOServiceOpen(unsigned service, unsigned task, uint32_t type, unsigned *connect)
{
   (void)service, (void)task, (void)type;
   if (!vram) {
      pi5 = getenv("FAKE_CARD_HOST") && !strcmp(getenv("FAKE_CARD_HOST"), "pi5");
      vram = map(VRAM_BYTES);
      host = map(HOST_BYTES);
      char line[32] = "";
      FILE *card = getenv("AC_WINDFALL_CARD") ? fopen(getenv("AC_WINDFALL_CARD"), "r") : NULL;
      if (card) {
         if (fgets(line, sizeof(line), card))
            sscanf(line, "gc_version %u %u %u", &gfx, &gfx_minor, &gfx_rev);
         fclose(card);
      }
      take_for_others();
      if (getenv("FAKE_CARD_DUMP"))
         dump = fopen(getenv("FAKE_CARD_DUMP"), "w");
   }
   *connect = 1;
   return 0;
}
int IOServiceClose(unsigned connect) { return (void)connect, 0; }
int IOServiceGetMatchingServices(unsigned port, void *matching, unsigned *it) { return (void)port, (void)matching, *it = 0, 1; }
unsigned IOIteratorNext(unsigned it) { return (void)it, 0; }
int IOObjectRelease(unsigned object) { return (void)object, 0; }
int IOConnectMapMemory64(unsigned c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt)
{
   (void)c, (void)task, (void)opt;
   if (pi5 && type >= WF_MAP_HOSTALLOC && type < WF_MAP_HOSTALLOC + 8) {
      *addr = (uintptr_t)host + (type - WF_MAP_HOSTALLOC) * HOST_APART;
      *size = host_sizes[type - WF_MAP_HOSTALLOC];
      return 0;
   }
   if (type != WF_MAP_VRAM && (pi5 || type != WF_MAP_HOST_WINDOW))
      return -1;
   *addr = (uintptr_t)(type == WF_MAP_VRAM ? vram : host);
   *size = type == WF_MAP_VRAM ? WINDOW_BYTES : HOST_BYTES;
   return 0;
}
int IOConnectCallScalarMethod(unsigned c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout)
{
   (void)c, (void)nin, (void)nout;
   switch (sel) {
   case WF_SEL_INFO: {
      const uint64_t info[9] = {1, WINDOW_BYTES, VRAM_BYTES >> 20, FB_MC, CLIENT_OFFSET, WINDOW_BYTES - CLIENT_OFFSET, seq, WF_ABI_VERSION,
                                (pi5 ? WF_CAP_HOSTALLOC : WF_CAP_HOST_WINDOW | WF_CAP_COHERENT) | WF_CAP_IDS | WF_CAP_GFX10 |
                                   (gfx == 12 ? WF_CAP_GFX12 : gfx == 11 ? WF_CAP_GFX11 | (gfx_rev == 2 ? WF_CAP_NAVI33 : 0) : gfx_minor == 1 ? WF_CAP_GFX10_1 : 0)};
      memcpy(out, info, *nout * 8);
      return 0;
   }
   case WF_SEL_SUBMIT:
      if (in[1] > 0xfffff)
         bad("a command buffer the kernel refuses", in[1]);
      walk(in[0], in[1], 0);
      out[0] = ++seq;
      return 0;
   case WF_SEL_WAIT:
      out[0] = seq;
      return in[0] > seq ? (int)0xe00002d6 : 0;
   case WF_SEL_ALLOC:
      if (!vram_block(NULL, in[0], in[1], out))
         return -1;
      count_low();
      return 0;
   case WF_SEL_FREE:
      wf_blocks_free(blocks, &nblocks, NULL, in[0], 0);
      count_low();
      return 0;
   case WF_SEL_HOSTALLOC: { /* FAKE_CARD_HOST_MB: no region of the RAM is larger */
      const char *most = getenv("FAKE_CARD_HOST_MB");
      unsigned i = 0;
      while (i < 8 && host_sizes[i])
         i++;
      if (!pi5 || i == 8 || in[0] > (most ? strtoull(most, NULL, 0) << 20 : 32ull << 20))
         return -1;
      host_sizes[i] = in[0];
      out[0] = HOST_PA + i * HOST_APART, out[1] = i;
      return 0;
   }
   case WF_SEL_HOSTFREE:
      host_sizes[in[0]] = 0;
      return 0;
   case WF_SEL_HOST:
      out[0] = HOST_PA, out[1] = HOST_BYTES;
      return 0;
   }
   return -1;
}
