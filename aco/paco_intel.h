/* paco_intel: the part of paco_compile.c for Intel cards (paco_intel.c). SPDX-License-Identifier: MIT */
#ifndef WINDFALL_PACO_INTEL_H
#define WINDFALL_PACO_INTEL_H

#include "nir_builder.h"
#include "paco_compile.h"

/* brw's options for NIR; starts it on the first call. NULL if it fails. */
const struct nir_shader_compiler_options *paco_intel_options(void);
/* The card, as Mesa describes it, after paco_intel_options */
const struct intel_device_info *paco_intel_device(void);
/* Names a texture's state, or a sampler's, by its byte offset in the heap (paco_xe2.h). */
nir_def *paco_intel_state(nir_builder *b, nir_def *offset, bool sampler);
/* Reads the kernel's arguments (struct paco_nv_args, then the binding table), whose address the walker hands to each thread. */
nir_def *paco_intel_argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset);
/* Fills in out->h, which has all that doesn't depend on the card, and out->code. Frees s. */
bool paco_intel_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                        size_t errlen);

#endif
