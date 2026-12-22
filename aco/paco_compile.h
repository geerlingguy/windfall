/*
 * paco_compile: AIR kernel -> gfx803 machine code (paco_compile.c).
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

/* The same back end for a compute shader built directly in NIR (the RX 580
 * compositor's kernels): buffers are load_ubo / load_ssbo / store_ssbo by
 * binding-table slot, as from AIR; buffer_mask lists the slots it reads.
 * Takes ownership of s. paco_nir_options: the NIR options to build it with
 * (NULL if Mesa has no Polaris description). */
struct nir_shader;
struct nir_shader_compiler_options;
const struct nir_shader_compiler_options *paco_nir_options(void);
bool paco_compile_nir(struct nir_shader *s, const unsigned local[3], uint32_t buffer_mask, bool print_nir,
                      bool disasm, struct paco_kernel *out, char *err, size_t errlen);

/* Mesa's description of the GPU (for paco_texture.c); false if it has none. */
struct radeon_info;
bool paco_gpu_info(struct radeon_info *info);

#ifdef __cplusplus
}
#endif

#endif
