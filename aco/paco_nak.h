/* paco_nak: the part of paco_compile.c for Nvidia cards (paco_nak.c). SPDX-License-Identifier: MIT */
#ifndef WINDFALL_PACO_NAK_H
#define WINDFALL_PACO_NAK_H

#include "nir_builder.h"
#include "paco_compile.h"
#include "paco_texture.h"
#include "util/format/u_formats.h"

/* NAK's options for NIR; starts it on the first call. NULL if it fails. */
const struct nir_shader_compiler_options *paco_nak_options(void);
/* The card, as Mesa describes it */
const struct nv_device_info *paco_nak_device(void);

/* Reads constant buffer 0, which holds the kernel's arguments (struct paco_nv_args, then the binding table). */
nir_def *paco_nak_argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset);
/* Fills in out->h, which has all that doesn't depend on the card, and out->code. Frees s. */
bool paco_nak_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                      size_t errlen);

/* paco_texture.c's, for paco_nv_texture.c and the other way round */
bool paco_is_nvidia(void);
bool paco_is_intel(void);
uint32_t paco_gfx(void);
enum pipe_format paco_pipe_format(uint32_t mtl_format);
bool paco_view_fits(const struct paco_texture_layout *t, const struct paco_texture_view *v);
bool paco_nv_format(enum pipe_format format);
bool paco_nv_layout(struct paco_texture_layout *t, enum pipe_format format);
bool paco_xe_format(enum pipe_format format); /* paco_xe_texture.c's */
bool paco_xe_layout(struct paco_texture_layout *t, uint32_t pitch);

#endif
