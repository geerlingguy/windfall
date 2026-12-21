// SPDX-License-Identifier: MIT
/* vram_peek: print GPU memory as dwords, to read a hung IB. Any user, after `astra-polaris start`.
 * usage: vram_peek GPU_ADDRESS DWORDS [VALUE]   (VRAM at the MC address INFO gives, or the host window by its address)
 * With VALUE, prints only the dwords equal to it, each with the 24 dwords before and 8 after. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef unsigned io_object_t, io_connect_t;
extern unsigned mach_task_self_;
void *IOServiceMatching(const char *name);
io_object_t IOServiceGetMatchingService(unsigned main_port, void *matching);
int IOServiceOpen(io_object_t service, unsigned task, uint32_t type, io_connect_t *connect);
int IOConnectCallScalarMethod(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out,
                              uint32_t *nout);
int IOConnectMapMemory64(io_connect_t c, uint32_t type, unsigned task, uint64_t *addr, uint64_t *size, uint32_t opt);

int main(int argc, char **argv)
{
   if (argc != 3 && argc != 4) {
      fprintf(stderr, "usage: vram_peek GPU_ADDRESS DWORDS [VALUE]\n");
      return 2;
   }
   const uint64_t want = strtoull(argv[1], NULL, 0), count = strtoull(argv[2], NULL, 0);
   io_connect_t conn;
   io_object_t svc = IOServiceGetMatchingService(0, IOServiceMatching("PectinPolarisAccelerator"));
   if (!svc || IOServiceOpen(svc, mach_task_self_, 0, &conn)) {
      fprintf(stderr, "no PectinPolarisAccelerator\n");
      return 1;
   }
   uint64_t info[7] = {0}, host[2] = {0}, a = 0, s = 0;
   uint32_t n = 7;
   if (IOConnectCallScalarMethod(conn, 0, NULL, 0, info, &n) || !info[0]) {
      fprintf(stderr, "the GPU is not running: astra-polaris start\n");
      return 1;
   }
   n = 2;
   IOConnectCallScalarMethod(conn, 8, NULL, 0, host, &n);
   uint32_t type = 0;
   uint64_t base = info[3];
   if (host[1] && want >= host[0] && want < host[0] + host[1])
      type = 3, base = host[0];
   if (IOConnectMapMemory64(conn, type, mach_task_self_, &a, &s, 1) || want < base || want - base + count * 4 > s) {
      fprintf(stderr, "0x%llx is outside VRAM and the host window\n", (unsigned long long)want);
      return 1;
   }
   volatile uint32_t *p = (volatile uint32_t *)(a + (want - base));
   if (argc == 4) {
      const uint32_t value = (uint32_t)strtoull(argv[3], NULL, 0);
      for (uint64_t i = 0; i < count; i++) {
         if (p[i] != value)
            continue;
         for (uint64_t j = i >= 24 ? i - 24 : 0; j < count && j <= i + 8; j++)
            printf("%016llx %08x%s\n", (unsigned long long)(want + j * 4), p[j], j == i ? " <" : "");
         printf("--\n");
      }
      return 0;
   }
   for (uint64_t i = 0; i < count; i++)
      printf("%016llx %08x\n", (unsigned long long)(want + i * 4), p[i]);
   return 0;
}
