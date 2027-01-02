/*
 * SPDX-License-Identifier: MIT
 * paco_intel: compiles for Intel's Battlemage cards with Jay, Mesa's compiler for them, which takes its options and many passes
 * from the older one, brw. What runs before it is as in ANV, Mesa's Vulkan driver (anv_shader_compile.c).
 * WINDFALL_BRW=1 compiles with brw instead, to find out whose fault something is.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paco_intel.h"
#include "util/ralloc.h"

#ifndef PACO_NO_BRW

#include "brw/brw_compiler.h"
#include "brw/brw_nir.h"
#include "gen/gen.h"
#include "jay/jay.h"
#include "dev/intel_debug.h"
#include "dev/intel_device_info.h"

static struct intel_device_info g_dev;
static struct brw_compiler *g_brw;

static void
debug_log(void *data, unsigned *id, const char *fmt, ...)
{
   (void)data, (void)id, (void)fmt;
}

const struct nir_shader_compiler_options *
paco_intel_options(void)
{
   if (!g_brw) {
      /* An Arc Pro B70. The code is the same for every Battlemage; only the counts of cores differ. */
      if (!intel_get_device_info_from_pci_id(0xe223, &g_dev) || g_dev.verx10 != 200)
         return NULL;
      g_dev.no_jay = getenv("WINDFALL_BRW") != NULL;
      g_brw = brw_compiler_create(NULL, &g_dev);
      if (!g_brw)
         return NULL;
      g_brw->shader_debug_log = g_brw->shader_perf_log = debug_log;
   }
   return &g_brw->nir_options[MESA_SHADER_COMPUTE];
}

const struct intel_device_info *
paco_intel_device(void)
{
   return &g_dev;
}

nir_def *
paco_intel_state(nir_builder *b, nir_def *offset, bool sampler)
{
   return nir_resource_intel(b, 1, 32, nir_imm_int(b, 0), offset, nir_imm_int(b, 0), nir_imm_int(b, 0), .desc_set = -1, .binding = -1,
                             .resource_block_intel = UINT32_MAX,
                             .resource_access_intel = nir_resource_intel_bindless | (sampler ? nir_resource_intel_sampler : 0));
}

nir_def *
paco_intel_argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset)
{
   nir_def *block = nir_load_inline_data_intel(b, 1, 64, nir_imm_int(b, 0), .base = 0, .range = 8);
   nir_def *at = nir_iadd(b, block, nir_u2u64(b, offset));
   const enum gl_access_qualifier access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE;
   if (bits == 64 && components == 1) /* in halves: only loads of 32 bits are done once for all threads */
      return nir_pack_64_2x32(b, nir_load_global_constant(b, 2, 32, at, .align_mul = 8, .access = access));
   return nir_load_global_constant(b, components, bits, at, .align_mul = bits / 8, .access = access);
}

/* The kernel's constant tables: the last `bytes` of its code */
static bool
read_tables(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_constant)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *end = paco_intel_argument(b, 1, 64, nir_imm_int(b, offsetof(struct paco_nv_args, code_end)));
   nir_def *at = nir_iadd(b, nir_iadd_imm(b, end, (int64_t)nir_intrinsic_base(in) - *(const uint32_t *)data),
                          nir_u2u64(b, in->src[0].ssa));
   nir_def_replace(&in->def, nir_load_global_constant(b, in->def.num_components, in->def.bit_size, at,
                                                      .align_mul = nir_intrinsic_align_mul(in),
                                                      .align_offset = nir_intrinsic_align_offset(in),
                                                      .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE));
   return true;
}

/* The thread's position in the threadgroup. The card makes it if the size is a power of two in x and y (Generate Local ID of
 * COMPUTE_WALKER), which it isn't where the grid cuts threadgroups off: those are launched with paco_nv_args.spread set, and
 * count from the number of the SIMD-group, as do sizes that are no powers of two. */
static bool
number_threads(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const bool card = *(const bool *)data;
   if (in->intrinsic != nir_intrinsic_load_local_invocation_id)
      return false;
   b->cursor = nir_after_instr(&in->instr);
   nir_def *id[3], *made = nir_mov(b, &in->def);
   if (card)
      nir_push_if(b, nir_ine_imm(b, paco_intel_argument(b, 1, 32, nir_imm_int(b, offsetof(struct paco_nv_args, spread))), 0));
   nir_def *index = nir_ior(b, nir_ishl_imm(b, nir_load_subgroup_id(b), 5), nir_load_subgroup_invocation(b));
   nir_def *group = nir_load_workgroup_id(b);
   nir_def *grid = paco_intel_argument(b, 3, 32, nir_imm_int(b, offsetof(struct paco_nv_args, grid))), *size[2];
   for (unsigned i = 0; i < 2; i++) {
      const unsigned full = b->shader->info.workgroup_size[i];
      nir_def *left = nir_isub(b, nir_channel(b, grid, i), nir_imul_imm(b, nir_channel(b, group, i), full));
      size[i] = nir_umin(b, left, nir_imm_int(b, full));
   }
   nir_def *row = nir_udiv(b, index, size[0]);
   id[0] = nir_isub(b, index, nir_imul(b, row, size[0]));
   id[2] = nir_udiv(b, row, size[1]);
   id[1] = nir_isub(b, row, nir_imul(b, id[2], size[1]));
   nir_def *all = nir_u2uN(b, nir_vec(b, id, 3), in->def.bit_size);
   if (card) {
      nir_pop_if(b, NULL);
      all = nir_if_phi(b, all, made);
   }
   nir_def_rewrite_uses(&in->def, all);
   nir_src_rewrite(&nir_def_as_alu(made)->src[0].src, &in->def); /* all but this one */
   return true;
}

bool
paco_intel_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                   size_t errlen)
{
   const uint32_t tables = align(s->constant_data_size, 64);
   union brw_any_prog_data prog_any = {0};
   struct brw_cs_prog_data *prog = &prog_any.cs;
   union brw_any_prog_key key = {0};
   const uint16_t *size = s->info.workgroup_size;

   if (tables)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, read_tables, nir_metadata_control_flow, (void *)&tables);
   s->info.min_subgroup_size = s->info.max_subgroup_size = s->info.api_subgroup_size = 32;
   brw_preprocess_nir(g_brw, s, &(struct brw_nir_compiler_opts){0});
   const nir_lower_compute_system_values_options csv = {.lower_local_invocation_index = true};
   NIR_PASS(_, s, nir_lower_compute_system_values, &csv);
   paco_lower_simd(s); /* again, for what came of the passes above */
   NIR_PASS(_, s, nir_lower_compute_system_values, &csv);

   const bool card = util_is_power_of_two_nonzero(size[0]) && util_is_power_of_two_nonzero(size[1]);
   if (size[0] * size[1] * size[2] > 1)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, number_threads, nir_metadata_none, (void *)&card);
   if (card)
      prog->generate_local_id = (size[0] > 1 ? 1 : 0) | (size[1] > 1 ? 3 : 0) | (size[2] > 1 ? 7 : 0);
   prog->walk_order = INTEL_WALK_ORDER_XYZ;
   NIR_PASS(_, s, nir_lower_memory_model);
   NIR_PASS(_, s, nir_lower_vars_to_ssa);
   nir_validate_shader(s, "paco_intel");
   if (print_nir)
      nir_print_shader(s, stdout);

   uint8_t *table = calloc(1, tables + 1);
   if (!table) {
      snprintf(err, errlen, "%s: out of memory", kernel);
      ralloc_free(s);
      return false;
   }
   if (tables)
      memcpy(table, s->constant_data, s->constant_data_size);
   s->constant_data_size = 0;
   void *mem = ralloc_context(NULL);
   const uint32_t *code = NULL;
   uint32_t code_bytes = 0;
   if (intel_use_jay(&g_dev, s)) {
      const struct jay_compile_params params = {.mem_ctx = mem, .nir = s, .key = &key, .prog_data = &prog_any};
      const struct jay_shader_bin *bin = jay_compile(&g_dev, &params);
      if (bin) {
         code = bin->kernel;
         code_bytes = bin->size;
      }
      if (!code)
         snprintf(err, errlen, "%s: Jay did not compile it", kernel);
   } else {
      struct brw_compile_params params = {.mem_ctx = mem, .nir = s, .key = &key.base, .prog_data = &prog->base};
      code = brw_compile(g_brw, &params);
      code_bytes = prog->base.program_size;
      if (!code)
         snprintf(err, errlen, "%s: %s", kernel, params.error_str ? params.error_str : "brw did not compile it");
   }
   if (!code)
      goto out;
   if (prog->prog_mask != 1u << 2 || prog->prog_offset[2] || prog->base.num_relocs || prog->push.cross_thread.size ||
       prog->push.per_thread.size) {
      snprintf(err, errlen, "%s: the compiler asks for something unexpected (programs %x, %u relocations)", kernel, prog->prog_mask,
               prog->base.num_relocs);
      goto out;
   }
   if (disasm)
      gen_print(&(gen_print_params){.devinfo = &g_dev, .fp = stdout, .raw_bytes = code, .raw_bytes_size = code_bytes});
   const uint32_t bytes = align(code_bytes, 64);
   struct paco_header *h = &out->h;
   h->code_dw = (bytes + tables) / 4;
   h->num_vgprs = prog->base.grf_used;
   h->rsrc1 = (prog->uses_barrier ? PACO_XE_BARRIER : 0) | (prog->uses_systolic ? PACO_XE_SYSTOLIC : 0) |
              (uint32_t)prog->generate_local_id << 4;
   h->lds_bytes = prog->base.total_shared;
   h->scratch_bytes_per_wave = prog->base.total_scratch;
   out->private_bytes = s->scratch_size * 32;
   out->code = calloc(1, bytes + tables);
   if (out->code) {
      memcpy(out->code, code, code_bytes);
      memcpy((uint8_t *)out->code + bytes, table, tables);
   } else {
      snprintf(err, errlen, "%s: out of memory", kernel);
   }
out:
   free(table);
   ralloc_free(mem);
   ralloc_free(s);
   return out->code != NULL;
}

#else /* built without brw (aco/build.sh) */

const struct nir_shader_compiler_options *
paco_intel_options(void)
{
   return NULL;
}
nir_def *
paco_intel_state(nir_builder *b, nir_def *offset, bool sampler)
{
   (void)b, (void)sampler;
   return offset;
}
nir_def *
paco_intel_argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset)
{
   (void)offset;
   return nir_undef(b, components, bits);
}
bool
paco_intel_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                   size_t errlen)
{
   (void)print_nir, (void)disasm, (void)out;
   snprintf(err, errlen, "%s: this build has no compiler for Intel cards", kernel);
   ralloc_free(s);
   return false;
}

#endif
