// SPDX-License-Identifier: MIT
/* vram_store: do CPU writes to VRAM arrive? Each pattern goes through one mapping and is read back through an
 * uncached one. Any user, with the card started; it uses only VRAM the kernel gives it.
 * usage: vram_store [MAP_OPTIONS...]   (IOKit's cache modes: 0x400 write-combine, 0 default, 0x100 inhibited) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef unsigned io_object_t, io_connect_t;
extern unsigned mach_task_self_;
void *IOServiceMatching(const char *name);
void *IOServiceNameMatching(const char *name);
io_object_t IOServiceGetMatchingService(unsigned main_port, void *matching);
int IOServiceOpen(io_object_t service, unsigned task, uint32_t type, io_connect_t *connect);
int IOConnectCallScalarMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out,
                              uint32_t *nout);
int IOConnectMapMemory64(io_connect_t c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt);

#define BYTES (4u << 20)
#define N (BYTES / 4)
static uint32_t want[N] __attribute__((aligned(16)));
static volatile uint32_t *plain;

static void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static void dmb(void) { __asm__ volatile("dmb st" ::: "memory"); }

static void check(const char *what)
{
   dsb();
   unsigned bad = 0;
   for (unsigned i = 0; i < N; i++) {
      const uint32_t v = plain[i];
      if (v != want[i] && bad++ < 4)
         printf("    [0x%x] 0x%08x, want 0x%08x\n", i * 4, v, want[i]);
   }
   printf("  %-44s %u of %u dwords wrong\n", what, bad, N);
}

static void fill(uint32_t base)
{
   for (unsigned i = 0; i < N; i++)
      want[i] = base + i;
}

int main(int argc, char **argv)
{
   io_connect_t conn;
   io_object_t svc = IOServiceGetMatchingService(0, IOServiceMatching("WindfallAccelerator"));
   if (!svc) /* the driver extension on a stock Mac */
      svc = IOServiceGetMatchingService(0, IOServiceNameMatching("WindfallAccelerator"));
   if (!svc || IOServiceOpen(svc, mach_task_self_, 0, &conn)) {
      fprintf(stderr, "no WindfallAccelerator\n");
      return 1;
   }
   uint64_t in[2] = {BYTES, 0}, off = 0, a = 0, s = 0;
   uint32_t n = 1;
   if (IOConnectCallScalarMethod(conn, 4, in, 2, &off, &n)) {
      fprintf(stderr, "no VRAM: start the card first\n");
      return 1;
   }
   if (IOConnectMapMemory64(conn, 0, mach_task_self_, &a, &s, 1 | 0x100) || off + BYTES > s) {
      fprintf(stderr, "cannot map VRAM\n");
      return 1;
   }
   plain = (volatile uint32_t *)(a + off);
   static const char *defaults[] = {"", "0x400", "0", "0x100"};
   if (argc < 2)
      argc = 4, argv = (char **)defaults;
   for (int m = 1; m < argc; m++) {
      const uint32_t opt = (uint32_t)strtoul(argv[m], NULL, 0);
      if (IOConnectMapMemory64(conn, 0, mach_task_self_, &a, &s, 1 | opt)) {
         printf("map options 0x%x: refused\n", opt);
         continue;
      }
      volatile uint32_t *w = (volatile uint32_t *)(a + off);
      printf("map options 0x%x\n", opt);
      fflush(stdout);
      for (unsigned i = 0; i < N; i++)
         plain[i] = 0xaaaaaaaa;
      fill(0x10000000);
      struct timespec t0, t1;
      memcpy((void *)w, want, BYTES); /* takes the page faults */
      dsb();
      clock_gettime(CLOCK_MONOTONIC, &t0);
      memcpy((void *)w, want, BYTES);
      dsb();
      clock_gettime(CLOCK_MONOTONIC, &t1);
      printf("  memcpy %.0f MB/s\n",
             BYTES / 1e6 / ((double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9));
      check("memcpy");
      for (unsigned i = 0; i < N; i++)
         w[i] = want[i] = 0x20000000 + i;
      check("dwords in order");
      for (int bar = 0; bar < 3; bar++) { /* a shader: copied, then two words patched */
         fill(0x30000000 + ((uint32_t)bar << 26));
         for (unsigned i = 0; i < N; i += 64) {
            memcpy((void *)(w + i), want + i, 256);
            if (bar)
               bar == 1 ? dmb() : dsb();
            w[i + 1] = want[i + 1] = ~i;
            w[i + 3] = want[i + 3] = ~i - 1;
         }
         check(bar == 0 ? "copy, then patch" : bar == 1 ? "copy, dmb st, patch" : "copy, dsb, patch");
      }
      for (unsigned i = 0; i < N; i++)
         w[i] = want[i] = 0;
      for (unsigned i = 0; i < N; i++)
         if ((i * 2654435761u >> 28) < 6)
            w[i] = want[i] = 0x50000000 + i;
      check("zeros, then scattered dwords");
      fill(0x60000000);
      for (unsigned i = 0; i < N; i += 64)
         for (unsigned k = 0; k < 64; k++)
            w[i + (k * 37 & 63)] = want[i + (k * 37 & 63)];
      check("each dword once, out of order");
      for (unsigned i = 0; i < N; i++) { /* 5 bytes in the middle of each 8 */
         volatile uint8_t *b = (volatile uint8_t *)(w + i), *e = (uint8_t *)(want + i);
         for (unsigned k = i & 1 ? 0 : 2; k < (i & 1 ? 3 : 4); k++)
            b[k] = e[k] = (uint8_t)(i * 7 + k);
      }
      check("5 bytes in a row, 3 untouched");
      /* As descriptors: 16 bytes at a time, in order and 256 bytes apart */
      typedef uint32_t four __attribute__((vector_size(16)));
      for (unsigned apart = 4; apart <= 64; apart += 60) {
         fill(0x70000000 + apart);
         for (unsigned i = 0; i < N; i++)
            w[i] = want[i];
         dsb();
         clock_gettime(CLOCK_MONOTONIC, &t0);
         for (unsigned i = 0; i < N; i += apart)
            *(volatile four *)(w + i) = *(four *)(want + i) = (four){i, ~i, i + 1, ~i - 1};
         clock_gettime(CLOCK_MONOTONIC, &t1);
         printf("  16-byte stores, %3u bytes apart: %.1f ns each\n", apart * 4,
                ((double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec)) / (N / apart));
         check(apart == 4 ? "16 bytes at a time" : "16 bytes of each 256");
      }
      uint64_t sum = 0;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      for (unsigned i = 0; i < N / 8; i += 2)
         sum += *(volatile uint64_t *)(w + i);
      clock_gettime(CLOCK_MONOTONIC, &t1);
      printf("  8-byte reads %.0f MB/s (%llx)\n",
             BYTES / 8e6 / ((double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9),
             (unsigned long long)(sum & 15));
      fflush(stdout);
   }
   return 0;
}
