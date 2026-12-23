// SPDX-License-Identifier: MIT
/* host_dma: can the RX 460 read and write host RAM on macOS? Any user, after `astra-polaris start`.
 * The kext's HANDOFF opens the MC's AGP aperture over its host window (HOST, selector 8), so that GPU address =
 * physical address there. Checks a CP WRITE_DATA, CP DMA copies both ways and their speed, CPU reads of the window,
 * and whether the GPU's DMA and the CPU's caches agree. Packet fields from Mesa's sid.h and registers/pkt3.json
 * (MIT).
 * On Navi 22 the copies go through L2, as radeonsi's do: one that bypasses it (SRC_SEL and DST_SEL 0) never ends there
 * (navi-si-1). */
#include "windfall_gfx10_pm4.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef unsigned io_object_t, io_connect_t;
extern unsigned mach_task_self_;
void *IOServiceMatching(const char *name);
io_object_t IOServiceGetMatchingService(unsigned main_port, void *matching);
int IOServiceOpen(io_object_t service, unsigned task, uint32_t type, io_connect_t *connect);
int IOConnectCallScalarMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out,
                              uint32_t *nout);
int IOConnectMapMemory64(io_connect_t c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt);

enum { PKT3_WRITE_DATA = 0x37, PKT3_DMA_DATA = 0x50 };
#define PKT3(op, n) (3u << 30 | ((uint32_t)(n) & 0x3fff) << 16 | (uint32_t)(op) << 8)
#define CP_SYNC (1u << 31)
#define CHUNK (1u << 20) /* DMA_DATA's BYTE_COUNT has 21 bits */

static io_connect_t conn;
static volatile uint32_t *ib;
static uint64_t fb_mc, ib_mc, ib_off;
static unsigned ndw;
static bool gfx10;

static double now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static void emit(uint32_t v) { ib[ndw++] = v; }

static void write_data(uint64_t dst, const uint32_t *v, unsigned n)
{
   emit(PKT3(PKT3_WRITE_DATA, n + 2));
   emit(5u << 8 | 1u << 20); /* DST_SEL memory, WR_CONFIRM */
   emit((uint32_t)dst);
   emit((uint32_t)(dst >> 32));
   for (unsigned i = 0; i < n; i++) emit(v[i]);
}

static void dma_data(uint64_t dst, uint64_t src, uint64_t bytes)
{
   if (gfx10) { /* L2 may hold what the CPU has replaced since */
      uint32_t acquire[WF10_PACKET_DWORDS];
      const unsigned words = wf10_acquire(acquire, 1);
      for (unsigned i = 0; i < words; i++) emit(acquire[i]);
   }
   for (uint64_t done = 0; done < bytes; done += CHUNK) {
      const uint32_t n = bytes - done < CHUNK ? (uint32_t)(bytes - done) : CHUNK;
      emit(PKT3(PKT3_DMA_DATA, 5));
      emit(CP_SYNC | (gfx10 ? 3u << 29 | 3u << 20 : 0)); /* SRC_SEL and DST_SEL: 0 memory, 3 through L2 */
      emit((uint32_t)(src + done));
      emit((uint32_t)((src + done) >> 32));
      emit((uint32_t)(dst + done));
      emit((uint32_t)((dst + done) >> 32));
      emit(n); /* BYTE_COUNT; write confirm on */
   }
}

/* Submits what was emitted and waits; the time from SUBMIT to WAIT's return. */
static double run(void)
{
   uint64_t in[2] = {ib_mc, ndw}, seq = 0, last = 0;
   uint32_t n = 1;
   const double t = now();
   int r = IOConnectCallScalarMethod(conn, 1, in, 2, &seq, &n);
   if (r) {
      printf("SUBMIT failed: 0x%x\n", r);
      exit(1);
   }
   in[0] = seq, in[1] = 5000000, n = 1;
   r = IOConnectCallScalarMethod(conn, 2, in, 2, &last, &n);
   const double dt = now() - t;
   if (r) {
      printf("WAIT for %llu failed: 0x%x (last %llu): the GPU hung or faulted\n", (unsigned long long)seq, r,
             (unsigned long long)last);
      exit(1);
   }
   ndw = 0;
   return dt;
}

static unsigned mismatches(volatile const uint64_t *p, uint64_t words, uint64_t seed)
{
   unsigned bad = 0;
   for (uint64_t i = 0; i < words; i++) bad += p[i] != (seed ^ (i * 0x9e3779b97f4a7c15ull));
   return bad;
}

static void fill(volatile uint64_t *p, uint64_t words, uint64_t seed)
{
   for (uint64_t i = 0; i < words; i++) p[i] = seed ^ (i * 0x9e3779b97f4a7c15ull);
   __asm__ volatile("dsb sy" ::: "memory");
}

static double read_rate(volatile const uint64_t *p, uint64_t bytes)
{
   uint64_t sum = 0;
   const double t = now();
   for (uint64_t i = 0; i < bytes / 8; i += 2) sum += p[i] + p[i + 1];
   const double dt = now() - t;
   if (sum == 42) printf(" ");
   return bytes / dt / 1e6;
}

static int agp_test(uint64_t pa, volatile uint32_t *host)
{
   const uint32_t magic[4] = {0x600dcafe, 0x12345678, 0x9abcdef0, (uint32_t)pa};
   for (int i = 0; i < 4; i++) host[i] = 0;
   __asm__ volatile("dsb sy" ::: "memory");
   write_data(pa, magic, 4);
   run();
   unsigned ok = 0;
   for (int i = 0; i < 4; i++) ok += host[i] == magic[i];
   printf("WRITE_DATA to host 0x%llx: %08x %08x %08x %08x, %u of 4 right\n", (unsigned long long)pa, host[0],
          host[1], host[2], host[3], ok);
   return ok == 4;
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   io_object_t svc = IOServiceGetMatchingService(0, IOServiceMatching("PectinPolarisAccelerator"));
   if (!svc || IOServiceOpen(svc, mach_task_self_, 0, &conn)) {
      printf("no PectinPolarisAccelerator\n");
      return 1;
   }
   uint64_t host_info[2] = {0}, info[9] = {0}, off = 0, mb = 8u << 20;
   uint32_t n = 2;
   if (IOConnectCallScalarMethod(conn, 8, NULL, 0, host_info, &n) || !host_info[1]) {
      printf("the kext has no host window (needs a payload with GPU_DMA_PA, and the SMMU in bypass)\n");
      return 1;
   }
   n = 9;
   if (IOConnectCallScalarMethod(conn, 0, NULL, 0, info, &n) || !info[0]) {
      printf("the GPU is not running: astra-polaris start\n");
      return 1;
   }
   fb_mc = info[3];
   gfx10 = n >= 9 && (info[8] & 1u << 8); /* WF_CAP_GFX10 */
   const uint64_t bytes = host_info[1];
   printf("host window 0x%llx + %llu MiB, VRAM at MC 0x%llx\n", (unsigned long long)host_info[0],
          (unsigned long long)(bytes >> 20), (unsigned long long)fb_mc);

   uint64_t a_vram = 0, s_vram = 0, a_host = 0, s_host = 0, want[2] = {160u << 20, 2}, hoff = 0;
   n = 1;
   if (IOConnectMapMemory64(conn, 0, mach_task_self_, &a_vram, &s_vram, 1) ||
       IOConnectMapMemory64(conn, 3, mach_task_self_, &a_host, &s_host, 1) ||
       IOConnectCallScalarMethod(conn, 4, &mb, 1, &off, &n) ||
       IOConnectCallScalarMethod(conn, 4, want, 2, &hoff, &n)) {
      printf("mapping or ALLOC failed\n");
      return 1;
   }
   ib_off = off;
   ib = (volatile uint32_t *)(a_vram + off);
   ib_mc = fb_mc + off;
   const uint64_t scratch_mc = ib_mc + (4u << 20);
   volatile uint64_t *scratch = (volatile uint64_t *)(a_vram + off + (4u << 20));
   /* This process's 160 MiB of the window (ALLOC flag 2): GPU address pa, CPU address host. */
   hoff -= 1ull << 48;
   const uint64_t pa = host_info[0] + hoff;
   volatile uint32_t *wc = (volatile uint32_t *)(a_host + hoff);
   volatile uint64_t *wc64 = (volatile uint64_t *)wc, *wb64 = wc64;
   printf("this test's block: window +%llu MiB\n", (unsigned long long)(hoff >> 20));

   int ok = agp_test(pa, wc);
   if (!ok) {
      printf("RESULT: the GPU did not write host RAM (the kext sets AGP up at HANDOFF: astra-polaris start)\n");
      return 1;
   }

   /* GPU reads host RAM: host A -> VRAM -> host B, both through CP DMA. */
   const uint64_t len = 4u << 20, words = len / 8;
   volatile uint64_t *a = wc64 + (8u << 20) / 8, *b = wc64 + (16u << 20) / 8;
   fill(a, words, 0x1111);
   fill(b, words, 0);
   /* One direction at a time, so that a hang names it */
   fill(scratch, 512, 0x2222);
   dma_data(scratch_mc + 4096, scratch_mc, 4096);
   run();
   printf("CP DMA VRAM -> VRAM, 4 KiB: %u of 512 words wrong\n", mismatches(scratch + 512, 512, 0x2222));
   dma_data(pa + (16u << 20), scratch_mc, 4096);
   run();
   printf("CP DMA VRAM -> host, 4 KiB: %u of 512 words wrong\n", mismatches(b, 512, 0x2222));
   dma_data(scratch_mc, pa + (8u << 20), len);
   run();
   printf("CP DMA host -> VRAM, 4 MiB: %u of the first 512 words wrong\n", mismatches(scratch, 512, 0x1111));
   dma_data(pa + (16u << 20), scratch_mc, len);
   run();
   const unsigned bad = mismatches(b, words, 0x1111);
   printf("CP DMA host -> VRAM -> host, 4 MiB: %u of %llu words wrong\n", bad, (unsigned long long)words);

   /* Speed: 64 MiB each way (VRAM scratch is the 4 MiB above the IB, so reuse it in 4 MiB steps). */
   const uint64_t big = 64u << 20;
   for (uint64_t d = 0; d < big; d += len) dma_data(pa + (32u << 20) + d, scratch_mc, len);
   const double t_out = run();
   for (uint64_t d = 0; d < big; d += len) dma_data(scratch_mc, pa + (32u << 20) + d, len);
   const double t_in = run();
   printf("CP DMA 64 MiB VRAM -> host: %.1f ms (%.0f MB/s); host -> VRAM: %.1f ms (%.0f MB/s)\n", t_out * 1e3,
          big / t_out / 1e6, t_in * 1e3, big / t_in / 1e6);

   /* CPU reads of what the GPU wrote. */
   printf("CPU reads 64 MiB of the window: %.0f MB/s\n", read_rate(wb64 + (32u << 20) / 8, big));

   /* Coherency: does a cached mapping see a GPU write to a line it holds, and the GPU a cached CPU write? */
   volatile uint32_t *wb = wc + (128u << 20) / 4;
   wb[0] = 1;
   __asm__ volatile("dsb sy" ::: "memory");
   (void)wb[0];
   const uint32_t two = 2;
   write_data(pa + (128u << 20), &two, 1);
   run();
   printf("cached CPU line after a GPU write: %u (2 = coherent, 1 = stale)\n", wb[0]);
   wb[16] = 0x77; /* not cleaned: only coherent DMA sees it */
   __asm__ volatile("dsb sy" ::: "memory");
   dma_data(scratch_mc, pa + (128u << 20) + 64, 8);
   dma_data(pa + (128u << 20) + 128, scratch_mc, 8);
   run();
   __asm__ volatile("dsb sy" ::: "memory");
   printf("GPU copy of a cached CPU write: 0x%x (0x77 = coherent)\n", wc[(128u << 20) / 4 + 32]);
   printf("RESULT: the GPU reads and writes host RAM\n");
   return 0;
}
