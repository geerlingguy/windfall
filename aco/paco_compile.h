/*
 * paco_compile: AIR kernel -> machine code for one GPU family (paco_compile.c).
 * Not thread-safe: callers compile one kernel at a time.
 */
#ifndef PECTIN_PACO_COMPILE_H
#define PECTIN_PACO_COMPILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "paco.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The GPU family to compile for: PACO_GFX8 (the default), PACO_GFX10, PACO_GFX10_1, PACO_GFX11 or PACO_GFX12. Once per process, before anything else here. */
void paco_set_gfx(uint32_t gfx);

struct paco_kernel {
   struct paco_header h;
   uint32_t *code; /* h.code_dw dwords, malloc'd */
   bool disasm;    /* print ACO's disassembly to stdout */
   uint32_t tg_mask; /* out: [[threadgroup(n)]] buffer arguments the kernel declares */
};

/* Compiles the kernel function 'kernel' of an AIR module for a fixed
 * threadgroup size. tg_len: PACO_MAX_TG_BUFFERS lengths in bytes bound
 * with setThreadgroupMemoryLength:atIndex: (NULL: the sizes the AIR
 * declares). On failure returns false with a reason in err. */
#define PACO_MAX_TG_BUFFERS 31
bool paco_compile(const void *air, size_t air_size, const char *kernel, const unsigned local[3],
                  const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                  size_t errlen);
/* The same for a kernel that calls visible functions its pipeline links (MTLLinkedFunctions; air2nir.h): each
 * one it calls is inlined. */
struct mf_air_linked_function;
bool paco_compile_linked(const void *air, size_t air_size, const char *kernel,
                         const struct mf_air_linked_function *linked, unsigned linked_count, const unsigned local[3],
                         const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                         size_t errlen);
void paco_kernel_free(struct paco_kernel *k);

/* Mesa's description of the GPU (for paco_texture.c); false if it has none. */
struct radeon_info;
bool paco_gpu_info(struct radeon_info *info);

#ifdef __cplusplus
}
#endif

#endif
