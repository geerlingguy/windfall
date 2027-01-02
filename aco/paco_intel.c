/*
 * SPDX-License-Identifier: MIT
 * paco_intel: compiles for Intel's Battlemage cards with Jay, Mesa's compiler for them, which takes its options and many passes
 * from the older one, brw. What runs before it is as in ANV, Mesa's Vulkan driver (anv_shader_compile.c).
 * A kernel for which Jay runs out of registers is also compiled with brw, and the better one is taken. WINDFALL_BRW=1 compiles all
 * with brw, WINDFALL_BRW=0 none, to find out whose fault something is.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paco_intel.h"
#include "util/ralloc.h"

#include "brw/brw_compiler.h"
#include "brw/brw_nir.h"
#include "gen/gen.h"
#include "jay/jay.h"
#include "dev/intel_debug.h"
#include "dev/intel_device_info.h"

/* One for each of the two compilers, as their options and passes ask the device which one it is */
static struct compiler {
   struct intel_device_info dev;
   struct brw_compiler *brw;
} g_jay, g_old;

static void
debug_log(void *data, unsigned *id, const char *fmt, ...)
{
   (void)data, (void)id, (void)fmt;
}

static bool
start(struct compiler *c, bool no_jay)
{
   /* An Arc Pro B70. The code is the same for every Battlemage; only the counts of cores differ. */
   if (!intel_get_device_info_from_pci_id(0xe223, &c->dev) || c->dev.verx10 != 200)
      return false;
   c->dev.no_jay = no_jay;
   c->brw = brw_compiler_create(NULL, &c->dev);
   if (c->brw)
      c->brw->shader_debug_log = c->brw->shader_perf_log = debug_log;
   return c->brw != NULL;
}

static int
wanted(void) /* -1: not said */
{
   const char *e = getenv("WINDFALL_BRW");
   return e ? atoi(e) != 0 : -1;
}

const struct nir_shader_compiler_options *
paco_intel_options(void)
{
   if (!g_jay.brw && !start(&g_jay, false))
      return NULL;
   if (!g_old.brw && !start(&g_old, true))
      return NULL;
   return &(wanted() == 1 ? &g_old : &g_jay)->brw->nir_options[MESA_SHADER_COMPUTE];
}

const struct intel_device_info *
paco_intel_device(void)
{
   return &g_jay.dev;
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

/* Our copies write part of a word as an atomic AND and OR. Here as single bytes: the card has no atomics in the computer's memory */
static bool
store_bytes(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_global_atomic || nir_intrinsic_atomic_op(in) != nir_atomic_op_ior)
      return false;
   nir_intrinsic_instr *and = NULL;
   for (nir_instr *i = nir_instr_prev(&in->instr); i && !and; i = nir_instr_prev(i))
      if (i->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(i)->intrinsic == nir_intrinsic_global_atomic)
         and = nir_instr_as_intrinsic(i);
   if (!and || nir_intrinsic_atomic_op(and) != nir_atomic_op_iand)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *to = in->src[0].ssa, *value = in->src[1].ssa, *keep = and->src[1].ssa;
   for (unsigned i = 0; i < 4; i++) {
      nir_push_if(b, nir_ieq_imm(b, nir_iand_imm(b, keep, 0xffu << 8 * i), 0));
      nir_store_global(b, nir_u2u8(b, nir_ushr_imm(b, value, 8 * i)), nir_iadd_imm(b, to, i), .align_mul = 1);
      nir_pop_if(b, NULL);
   }
   nir_instr_remove(&and->instr);
   nir_instr_remove(&in->instr);
   return true;
}

/* Made of nothing but constants and the block that the launch names: the same for all threads, and there on any way through the
 * kernel. Addresses that come out of the block itself are not followed. */
static bool
is_argument(nir_def *def, unsigned depth, bool loads)
{
   nir_instr *in = nir_def_instr(def);
   if (in->type == nir_instr_type_load_const)
      return true;
   if (!depth)
      return false;
   if (in->type == nir_instr_type_alu) {
      const nir_alu_instr *alu = nir_instr_as_alu(in);
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
         if (!is_argument(alu->src[i].src.ssa, depth - 1, loads))
            return false;
      return true;
   }
   if (in->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *load = nir_instr_as_intrinsic(in);
   return load->intrinsic == nir_intrinsic_load_inline_data_intel || load->intrinsic == nir_intrinsic_load_workgroup_id ||
          (loads && load->intrinsic == nir_intrinsic_load_global_constant && is_argument(load->src[0].ssa, 3, false));
}

/* Loops read buffers' addresses and sizes again in each round otherwise, and wait for them */
static bool
is_invariant(nir_instr *in, nir_loop *loop, bool dominates_exit)
{
   nir_def *def = nir_instr_def(in);
   return def && is_argument(def, 4, true);
}

/* NIR shifts by 32-bit counts. air2nir.c leaves narrower ones, which brw stops at */
static bool
widen_counts(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_ishl && alu->op != nir_op_ishr && alu->op != nir_op_ushr) || nir_src_bit_size(alu->src[1].src) == 32)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *count = nir_u2u32(b, nir_ssa_for_alu_src(b, alu, 1));
   nir_src_rewrite(&alu->src[1].src, count);
   for (unsigned i = 0; i < alu->def.num_components; i++)
      alu->src[1].swizzle[i] = i;
   return true;
}

/* The bytes of the code without its tables, 0 if it failed */
static uint32_t
compile(const struct compiler *c, nir_shader *s, const char *kernel, bool print_nir, struct paco_kernel *out, char *err, size_t errlen)
{
   const uint32_t tables = align(s->constant_data_size, 64);
   union brw_any_prog_data prog_any = {0};
   struct brw_cs_prog_data *prog = &prog_any.cs;
   union brw_any_prog_key key = {0};
   const uint16_t *size = s->info.workgroup_size;

   NIR_PASS(_, s, nir_shader_alu_pass, widen_counts, nir_metadata_control_flow, NULL);
   if (!strncmp(kernel, "pectin_", 7))
      NIR_PASS(_, s, nir_shader_intrinsics_pass, store_bytes, nir_metadata_none, NULL);
   if (tables)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, read_tables, nir_metadata_control_flow, (void *)&tables);
   s->info.min_subgroup_size = s->info.max_subgroup_size = s->info.api_subgroup_size = 32;
   s->info.float_controls_execution_mode |= FLOAT_CONTROLS_DENORM_PRESERVE_FP16; /* as on Apple's GPUs: the scales of Q4_K weights are that small */
   s->info.bit_sizes_float |= 16; /* Jay asks that, and nothing has set it for a compute kernel */
   brw_preprocess_nir(c->brw, s, &(struct brw_nir_compiler_opts){0});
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
   unsigned arrays = s->scratch_size; /* what is left of them goes to scratch memory */
   nir_foreach_function_temp_variable(var, nir_shader_get_entrypoint(s))
      arrays += glsl_get_explicit_size(var->type, false) ?: glsl_get_component_slots(var->type) * 4;
   if (arrays > 8192) { /* Jay never ends */
      snprintf(err, errlen, "%s: private arrays of %u bytes, and the card has 8192 for each thread", kernel, arrays);
      ralloc_free(s);
      return 0;
   }
   NIR_PASS(_, s, nir_opt_licm, is_invariant);
   nir_validate_shader(s, "paco_intel");
   if (print_nir)
      nir_print_shader(s, stdout);

   uint8_t *table = calloc(1, tables + 1);
   if (!table) {
      snprintf(err, errlen, "%s: out of memory", kernel);
      ralloc_free(s);
      return 0;
   }
   if (tables)
      memcpy(table, s->constant_data, s->constant_data_size);
   s->constant_data_size = 0;
   void *mem = ralloc_context(NULL);
   const uint32_t *code = NULL;
   uint32_t code_bytes = 0;
   if (!c->dev.no_jay) {
      const struct jay_compile_params params = {.mem_ctx = mem, .nir = s, .key = &key, .prog_data = &prog_any};
      const struct jay_shader_bin *bin = jay_compile(&c->dev, &params);
      if (bin) {
         code = bin->kernel;
         code_bytes = bin->size;
      }
      if (!code)
         snprintf(err, errlen, "%s: Jay did not compile it", kernel);
   } else {
      struct brw_compile_params params = {.mem_ctx = mem, .nir = s, .key = &key.base, .prog_data = &prog->base};
      code = brw_compile(c->brw, &params);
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
   return out->code ? code_bytes : 0;
}

extern _Thread_local unsigned jay_stride_percent[2]; /* mesa/patches/jay-partitions.patch */
extern _Thread_local unsigned jay_spare_gprs[2];
extern _Thread_local float jay_work;

/* Jay keeps registers for 64-bit and 16-bit values apart from the others, and moves values between them when one kind is full.
 * For our own kernels, which run for most of a language model's time, this tries a few ways to divide them: the matrix product
 * of Q4_K has half the instructions with the best of them. */
static uint32_t
compile_best(nir_shader *s, const char *kernel, bool print_nir, struct paco_kernel *out, char *err, size_t errlen)
{
   /* percent of 64-bit and 16-bit registers, and how many the scheduler leaves free without and with matrix products */
   static const unsigned ways[][4] = {{50, 50, 0, 0}, {20, 50, 0, 0}, {20, 50, 12, 0}, {0, 50, 0, 0}, {0, 50, 12, 0}, {20, 50, 8, 8}, {0, 50, 8, 8}};
   nir_shader *again[ARRAY_SIZE(ways)];
   const unsigned n = strstr(kernel, "_windfall") || getenv("WINDFALL_TRY") ? ARRAY_SIZE(ways) : 0;
   const struct paco_kernel in = *out;
   for (unsigned i = 0; i < n; i++)
      again[i] = nir_shader_clone(NULL, s);
   uint32_t bytes = compile(&g_jay, s, kernel, print_nir, out, err, errlen);
   float work = jay_work;
   for (unsigned i = 0; i < n; i++) {
      struct paco_kernel other = in;
      char why[200];
      jay_stride_percent[0] = ways[i][0], jay_stride_percent[1] = ways[i][1], jay_spare_gprs[0] = ways[i][2], jay_spare_gprs[1] = ways[i][3];
      const uint32_t b = compile(&g_jay, again[i], kernel, false, &other, why, sizeof why);
      jay_stride_percent[0] = jay_stride_percent[1] = 100, jay_spare_gprs[0] = jay_spare_gprs[1] = 0;
      if (b && (!bytes || other.h.scratch_bytes_per_wave < out->h.scratch_bytes_per_wave ||
                (other.h.scratch_bytes_per_wave == out->h.scratch_bytes_per_wave && jay_work < work))) {
         free(out->code);
         *out = other;
         bytes = b;
         work = jay_work;
      } else {
         free(other.code);
      }
   }
   return bytes;
}

bool
paco_intel_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                   size_t errlen)
{
   const int old = wanted();
   nir_shader *again = old < 0 ? nir_shader_clone(NULL, s) : NULL;
   struct paco_kernel second = *out;
   uint32_t bytes = old == 1 ? compile(&g_old, s, kernel, print_nir, out, err, errlen) : compile_best(s, kernel, print_nir, out, err, errlen);
   if (again && (!bytes || out->h.scratch_bytes_per_wave > out->private_bytes)) {
      char why[200];
      again->options = &g_old.brw->nir_options[MESA_SHADER_COMPUTE];
      const uint32_t other = compile(&g_old, again, kernel, print_nir, &second, why, sizeof why);
      const uint32_t a = out->h.scratch_bytes_per_wave, b = second.h.scratch_bytes_per_wave;
      if (other && (!bytes || b < a || (b == a && second.h.code_dw < out->h.code_dw))) {
         free(out->code);
         *out = second;
         bytes = other;
      } else {
         free(second.code);
      }
      again = NULL;
   }
   ralloc_free(again);
   if (bytes && disasm)
      gen_print(&(gen_print_params){.devinfo = &g_jay.dev, .fp = stdout, .raw_bytes = out->code, .raw_bytes_size = bytes});
   return bytes != 0;
}
