/*
 * SPDX-License-Identifier: MIT
 * paco_nak: compiles for Nvidia's GA10x and GB20x cards with NAK, Mesa's compiler for them. The passes before it are those that
 * NVK, Mesa's Vulkan driver, runs (nvk_shader.c).
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paco_nak.h"
#include "util/ralloc.h"

#ifndef PACO_NO_NAK

#include "nak_private.h"
#include "nv_device_info.h"

/* NAK wants these from its driver, for fragment shaders and printf */
const struct nak_constant_offset_info nak_const_offsets_base, nak_const_offsets_turing_graphics;

static struct nak_compiler *g_nak;

/* An RTX 3060, for Ada cards too. The counts matter only for limits, not for the code. */
static const struct nv_device_info k_ampere = {
   .type = NV_DEVICE_TYPE_DIS,
   .device_id = 0x2503,
   .chipset = 0x176,
   .sm = PACO_SM86,
   .gpc_count = 3,
   .tpc_count = 14,
   .mp_per_tpc = 2,
   .max_warps_per_mp = 16,
   .cls_eng3d = 0xc797,
   .cls_compute = 0xc7c0,
   .sm_smem_sizes_kB = {0, 8, 16, 32, 64, 100},
   .sm_smem_size_count = 6,
   .max_smem_per_wg_kB = 100,
};
/* An RTX Pro 6000 Blackwell */
static const struct nv_device_info k_blackwell = {
   .type = NV_DEVICE_TYPE_DIS,
   .device_id = 0x2bb4,
   .chipset = 0x1b2,
   .sm = PACO_SM120,
   .gpc_count = 12,
   .tpc_count = 94,
   .mp_per_tpc = 2,
   .max_warps_per_mp = 16,
   .cls_eng3d = 0xce97,
   .cls_compute = 0xcec0,
   .sm_smem_sizes_kB = {0, 8, 16, 32, 64, 100},
   .sm_smem_size_count = 6,
   .max_smem_per_wg_kB = 100,
};
const struct nv_device_info *
paco_nak_device(void)
{
   return paco_gfx() == PACO_SM120 ? &k_blackwell : &k_ampere;
}

const struct nir_shader_compiler_options *
paco_nak_options(void)
{
   if (!g_nak) {
      g_nak = nak_compiler_create(paco_nak_device());
   }
   return g_nak ? nak_nir_options(g_nak) : NULL;
}

nir_def *
paco_nak_argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset)
{
   return nir_ldc_nv(b, components, bits, nir_imm_int(b, 0), offset, .align_mul = bits / 8);
}

/* Whether the warps of a threadgroup can run on different processors (paco_nv_spreads): they are whole, and neither wait for
 * each other nor share threadgroup memory. */
static bool
cannot_spread(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b;
   const char *name = nir_intrinsic_infos[in->intrinsic].name;
   if (in->intrinsic == nir_intrinsic_barrier
          ? nir_intrinsic_execution_scope(in) > SCOPE_SUBGROUP || nir_intrinsic_memory_scope(in) > SCOPE_SUBGROUP
          : strstr(name, "shared") != NULL)
      *(bool *)data = true;
   return false;
}

static unsigned
spread_warps(nir_shader *s)
{
   const unsigned threads = s->info.workgroup_size[0] * s->info.workgroup_size[1] * s->info.workgroup_size[2];
   bool no = threads <= 32 || threads % 32 || s->info.shared_size || s->info.derivative_group != DERIVATIVE_GROUP_NONE;
   nir_shader_intrinsics_pass(s, cannot_spread, nir_metadata_all, &no);
   return no ? 0 : threads / 32;
}

/* Whether the kernel might tell which threads share a warp, as SIMD-group functions and matrix instructions do, and samples
 * that take their level from the threads beside. If not, a warp may hold 16 threads, and others than those that follow each
 * other. Only what each thread does by itself is listed: anything new keeps its warps. Asked before anything here uses them. */
static bool
sees_warps(nir_builder *b, nir_instr *instr, void *data)
{
   (void)b;
   if (instr->type == nir_instr_type_tex)
      *(bool *)data |= nir_tex_instr_has_implicit_derivative(nir_instr_as_tex(instr));
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_store_global:
   case nir_intrinsic_global_atomic:
   case nir_intrinsic_global_atomic_swap:
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_ldc_nv:
   case nir_intrinsic_load_scratch:
   case nir_intrinsic_store_scratch:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_load_num_workgroups:
      break;
   default:
      *(bool *)data = true;
   }
   return false;
}

struct split {
   unsigned warps; /* of 32 threads, 0: it can't be taken apart */
   bool free;      /* !sees_warps */
};

/* The threadgroup and the thread's place in it, from what the card counts. data: struct split */
static bool
add_first_group(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct split *split = data;
   const unsigned warps = split->warps;
   const bool local = in->intrinsic == nir_intrinsic_load_local_invocation_id;
   if (in->intrinsic != nir_intrinsic_load_workgroup_id && !(local && warps))
      return false;
   b->cursor = nir_after_instr(&in->instr);
   /* How many warps the threadgroup is in: 0 as it is, or `warps`, or twice that, half full */
   nir_def *count = warps ? paco_nak_argument(b, 1, 32, nir_imm_int(b, offsetof(struct paco_nv_args, spread))) : NULL;
   nir_def *spread = warps ? nir_ine_imm(b, count, 0) : NULL, *half = warps && split->free ? nir_ugt_imm(b, count, warps) : NULL;
   if (local) {
      const uint16_t *size = b->shader->info.workgroup_size;
      nir_def *group = nir_channel(b, nir_load_workgroup_id(b), 0), *lane = nir_load_subgroup_invocation(b);
      nir_def *warp = nir_umod_imm(b, group, warps), *first = nir_ishl_imm(b, warp, 5);
      if (half) {
         warp = nir_bcsel(b, half, nir_umod_imm(b, group, 2 * warps), warp);
         first = nir_bcsel(b, half, nir_ishl_imm(b, warp, 4), first);
      }
      nir_def *index = nir_ior(b, first, lane), *id[3];
      nir_def *row = nir_udiv_imm(b, index, size[0]);
      id[0] = nir_umod_imm(b, index, size[0]);
      id[1] = nir_umod_imm(b, row, size[1]);
      id[2] = nir_udiv_imm(b, row, size[1]);
      if (half && size[0] == 8 && size[1] % 8 == 0 && size[2] == 1) {
         /* Blocks of 4x8 or 4x4 threads instead of 8x4 or 8x2: a load takes the longer the more cache lines a warp reads
          * with it, and in a matrix product those are a line for each row and each column of the block. */
         nir_def *down = nir_ushr_imm(b, warp, 1);
         id[0] = nir_ior(b, nir_iand_imm(b, lane, 3), nir_ishl_imm(b, nir_iand_imm(b, warp, 1), 2));
         id[1] = nir_ior(b, nir_ushr_imm(b, lane, 2), nir_bcsel(b, half, nir_ishl_imm(b, down, 2), nir_ishl_imm(b, down, 3)));
      }
      for (unsigned i = 0; i < 3; i++)
         id[i] = nir_bcsel(b, spread, nir_u2uN(b, id[i], in->def.bit_size), nir_channel(b, &in->def, i));
      nir_def *all = nir_vec3(b, id[0], id[1], id[2]);
      nir_def_rewrite_uses_after(&in->def, all);
      return true;
   }
   nir_def *first = paco_nak_argument(b, 3, 32, nir_imm_int(b, offsetof(struct paco_nv_args, first)));
   nir_def *at = &in->def;
   if (warps) {
      nir_def *x = nir_channel(b, at, 0), *whole = nir_udiv_imm(b, x, warps);
      if (half)
         whole = nir_bcsel(b, half, nir_udiv_imm(b, x, 2 * warps), whole);
      at = nir_vector_insert_imm(b, at, nir_bcsel(b, spread, whole, x), 0);
   }
   nir_def *id = nir_iadd(b, at, nir_u2uN(b, nir_trim_vector(b, first, in->def.num_components), in->def.bit_size));
   nir_def_rewrite_uses_after(&in->def, id);
   return true;
}

/* Loads that are not of whole words, or not at one, merge whatever their alignment: read_whole_words follows. The rest as NAK does it. */
static bool
merge_loads(unsigned align_mul, unsigned align_offset, unsigned bit_size, unsigned num_components, int64_t hole_size,
            nir_intrinsic_instr *low, nir_intrinsic_instr *high, void *data)
{
   (void)data;
   const unsigned bytes = bit_size / 8 * num_components;
   if (hole_size > 0 || bytes > 16 || !nir_num_components_valid(num_components))
      return false;
   if (low->intrinsic == nir_intrinsic_load_global && high->intrinsic == nir_intrinsic_load_global &&
       (bit_size < 32 || nir_combined_align(align_mul, align_offset) < 4))
      return true;
   return (num_components <= 4 || util_is_power_of_two_nonzero(num_components)) &&
          bytes <= nir_combined_align(align_mul, align_offset);
}

/* The card stops at a load that isn't aligned to its size, so NAK would read llama.cpp's quantized blocks byte by byte.
 * This reads the words that hold the bytes and shifts them into place. No word, or pair of them, is read that holds none of
 * them: it could be on a page that isn't there. */
static bool
read_whole_words(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic != nir_intrinsic_load_global ||
       (nir_intrinsic_access(in) & (ACCESS_COHERENT | ACCESS_VOLATILE)))
      return false;
   const unsigned bytes = in->def.bit_size / 8 * in->def.num_components, align = nir_intrinsic_align(in);
   if (bytes < 3 || align >= 4)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   /* pairs of words for longer ones: a processor looks up few addresses at a time */
   const unsigned unit = bytes >= 8 ? 8 : 4, start = align < unit ? unit - align : 0;
   const unsigned words = DIV_ROUND_UP(bytes, 4), reads = DIV_ROUND_UP(bytes + start, unit);
   nir_def *address = in->src[0].ssa, *first = nir_iand_imm(b, address, ~(uint64_t)(unit - 1));
   nir_def *shift = nir_ishl_imm(b, nir_iand_imm(b, nir_u2u32(b, address), unit - 1), 3);
   nir_def *read[4], *word[4];
   assert(words <= ARRAY_SIZE(word) && reads <= ARRAY_SIZE(read));
   for (unsigned i = 0; i < reads; i++) {
      nir_def *at = i && i == reads - 1 ? nir_iand_imm(b, nir_iadd_imm(b, address, bytes - 1), ~(uint64_t)(unit - 1))
                                        : nir_iadd_imm(b, first, unit * i);
      read[i] = nir_load_global(b, unit / 4, 32, at, .align_mul = unit, .access = nir_intrinsic_access(in));
   }
   if (unit == 4) {
      for (unsigned i = 0; i < words; i++) {
         word[i] = i + 1 < reads
                      ? nir_unpack_64_2x32_split_x(b, nir_ushr(b, nir_pack_64_2x32_split(b, read[i], read[i + 1]), shift))
                      : nir_ushr(b, read[i], shift);
      }
   } else {
      nir_def *odd = nir_ine_imm(b, nir_iand_imm(b, shift, 32), 0), *rest = nir_iand_imm(b, shift, 31), *w[5];
      for (unsigned i = 0; i <= words; i++) { /* w: the words from the one with the first byte */
         nir_def *even = i / 2 < reads ? nir_channel(b, read[i / 2], i % 2) : nir_imm_int(b, 0);
         nir_def *next = (i + 1) / 2 < reads ? nir_channel(b, read[(i + 1) / 2], (i + 1) % 2) : nir_imm_int(b, 0);
         w[i] = nir_bcsel(b, odd, next, even);
      }
      for (unsigned i = 0; i < words; i++)
         word[i] = nir_unpack_64_2x32_split_x(b, nir_ushr(b, nir_pack_64_2x32_split(b, w[i], w[i + 1]), rest));
   }
   nir_def_replace(&in->def, nir_extract_bits(b, word, words, 0, in->def.num_components, in->def.bit_size));
   return true;
}

/* The card converts integers to floats in a unit of its own, slowly, and the shader has to wait for each result. Small ones
 * can do without it: with the exponent of 2^23 above its bits an integer is the float 2^23 + x, and subtracting 2^23 is
 * exact. For signed ones 1.5 * 2^23, so that negative ones don't change the exponent. */
struct small_integers {
   struct hash_table *range;
   nir_def *zero; /* that the compiler doesn't know to be 0 */
};

/* |x| < 2^22 */
static bool
is_small(nir_builder *b, nir_scalar x, struct hash_table *range, bool *is_signed)
{
   *is_signed = false;
   if (x.def->bit_size < 32 || nir_unsigned_upper_bound(b->shader, range, x) < 1u << 22)
      return true;
   if (!nir_scalar_is_alu(x))
      return false;
   *is_signed = true;
   const nir_op op = nir_scalar_alu_op(x);
   if (op == nir_op_i2i32 || op == nir_op_extract_i8 || op == nir_op_extract_i16)
      return op != nir_op_i2i32 || nir_scalar_chase_alu_src(x, 0).def->bit_size <= 16;
   if (op != nir_op_iadd)
      return false;
   const nir_scalar c = nir_scalar_chase_alu_src(x, 1);
   return nir_scalar_is_const(c) && llabs(nir_scalar_as_int(c)) < 1 << 21 &&
          nir_unsigned_upper_bound(b->shader, range, nir_scalar_chase_alu_src(x, 0)) < 1u << 21;
}

static bool
convert_small_integers(nir_builder *b, nir_alu_instr *alu, void *data)
{
   struct small_integers *st = data;
   if ((alu->op != nir_op_u2f32 && alu->op != nir_op_i2f32) || alu->def.num_components != 1)
      return false;
   nir_scalar src = nir_get_scalar(alu->src[0].src.ssa, alu->src[0].swizzle[0]);
   const unsigned bits = src.def->bit_size;
   bool is_signed;
   if (bits > 32 || !is_small(b, nir_scalar_chase_movs(src), st->range, &is_signed) || (is_signed && alu->op == nir_op_u2f32))
      return false;
   if (bits < 32)
      is_signed = alu->op == nir_op_i2f32;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_mov_scalar(b, src);
   x = is_signed ? nir_iadd_imm(b, nir_i2i32(b, x), 0x4b400000) : nir_ior_imm(b, nir_u2u32(b, x), 0x4b000000);
   const unsigned old = b->fp_math_ctrl;
   b->fp_math_ctrl = nir_fp_no_fast_math; /* or the constant would be added to the next one */
   nir_def *f = nir_fadd_imm(b, x, is_signed ? -12582912.0 : -8388608.0);
   b->fp_math_ctrl = old;
   nir_def_replace(&alu->def, f);
   return true;
}

/* An instruction has room for one constant. (x & 15) | exponent has two, so NAK would load the second one into a register
 * every time; this has it loaded once, at the start. The same for two 16-bit floats. */
static bool
share_exponents(nir_builder *b, nir_alu_instr *alu, void *data)
{
   struct small_integers *st = data;
   if (alu->op != nir_op_ior || alu->def.num_components != 1 || alu->def.bit_size != 32)
      return false;
   const nir_scalar c = nir_scalar_chase_alu_src(nir_get_scalar(&alu->def, 0), 1);
   if (!nir_scalar_is_const(c))
      return false;
   const uint32_t v = nir_scalar_as_uint(c);
   if (!v || (v & 0x807fffff && (v >> 16 != (v & 0xffff) || v & 0x83ff83ff)))
      return false;
   if (!st->zero) {
      b->cursor = nir_before_impl(b->impl);
      st->zero = nir_ushr_imm(b, nir_load_subgroup_invocation(b), 5);
   }
   b->cursor = nir_after_instr(nir_def_instr(st->zero));
   nir_src_rewrite(&alu->src[1].src, nir_ior_imm(b, st->zero, nir_scalar_as_uint(c)));
   alu->src[1].swizzle[0] = 0;
   return true;
}

/* What barriers are for. nak_preprocess_nir ends with nir_opt_barrier_modes, which looks for the memory's variables: there
 * are none left, so it would take every kind of memory off every barrier. Loads would then move across them, and NAK would
 * neither wait for global memory nor empty the processor's cache, where plain loads may come from
 * (mesa/patches/nak-weak-loads.patch). So other names go in, and the right ones come back after it. */
static const struct {
   nir_variable_mode memory, stand_in;
} k_barrier_modes[] = {
   {nir_var_mem_shared, nir_var_mem_task_payload},
   {nir_var_mem_ssbo | nir_var_mem_global, nir_var_mem_push_const}, /* air2nir.c says ssbo, NAK global */
   {nir_var_image, nir_var_mem_ubo},
};

static bool
swap_barrier_modes(nir_builder *b, nir_intrinsic_instr *in, void *restore)
{
   (void)b;
   if (in->intrinsic != nir_intrinsic_barrier)
      return false;
   const nir_variable_mode old = nir_intrinsic_memory_modes(in);
   nir_variable_mode modes = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(k_barrier_modes); i++) {
      if (old & (restore ? k_barrier_modes[i].stand_in : k_barrier_modes[i].memory))
         modes |= restore ? k_barrier_modes[i].memory : k_barrier_modes[i].stand_in;
   }
   nir_intrinsic_set_memory_modes(in, modes);
   return true;
}

/* Metal's constant buffers: read through the card's constant cache, straight into an instruction, rather than as global
 * memory, where every value is a round trip to the L1 cache that the threads wait for. The cache takes an address that is a
 * multiple of 64 and up to 64 KiB behind it. Nobody writes them while the kernel runs, and every barrier and every batch
 * empties the cache (wf_nv_barrier). The driver puts what the cache is given (paco_nv_constants) where the size is in the
 * binding table: working it out in each thread costs a short kernel more than the cache saves. */
struct constant_buffers {
   uint32_t bound; /* paco_kernel.constants, less those whose size the kernel reads */
   uint32_t used;
   nir_def *handle[32];
};

static bool
keep_sizes(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b;
   struct constant_buffers *st = data;
   if (in->intrinsic != nir_intrinsic_ldc_nv)
      return false;
   if (!nir_src_is_const(in->src[0]) || !nir_src_is_const(in->src[1])) {
      st->bound = 0; /* any buffer's */
      return false;
   }
   const uint32_t from = nir_intrinsic_base(in) + nir_src_as_uint(in->src[1]);
   const uint32_t end = from + in->def.bit_size / 8 * in->def.num_components;
   for (uint32_t slot = 0; slot < PACO_TABLE_SLOTS && !nir_src_as_uint(in->src[0]); slot++) {
      const uint32_t size = sizeof(struct paco_nv_args) + slot * PACO_TABLE_ENTRY_BYTES + 8;
      if (from < size + 8 && end > size)
         st->bound &= ~BITFIELD_BIT(slot);
   }
   return false;
}

/* each takes two of the 63 uniform registers in divergent blocks, beside those of nak-uniform-bases.patch */
enum { MAX_CONSTANT_BUFFERS = 10 };

static bool
read_constant_buffers(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct constant_buffers *st = data;
   if (in->intrinsic != nir_intrinsic_load_global_constant)
      return false;
   nir_scalar at = nir_scalar_chase_movs(nir_get_scalar(in->src[0].ssa, 0));
   uint64_t offset = 0;
   while (nir_scalar_is_alu(at) && nir_scalar_alu_op(at) == nir_op_iadd) {
      const nir_scalar l = nir_scalar_chase_alu_src(at, 0), r = nir_scalar_chase_alu_src(at, 1);
      if (!nir_scalar_is_const(l) && !nir_scalar_is_const(r))
         return false;
      offset += nir_scalar_as_uint(nir_scalar_is_const(r) ? r : l);
      at = nir_scalar_is_const(r) ? l : r;
   }
   const unsigned bytes = in->def.bit_size / 8 * in->def.num_components;
   if (offset > (64 << 10) - bytes || offset % MIN2(bytes, 4))
      return false;
   if (!nir_scalar_is_intrinsic(at) || nir_scalar_intrinsic_op(at) != nir_intrinsic_ldc_nv)
      return false;
   nir_intrinsic_instr *ldc = nir_def_as_intrinsic(at.def);
   if (ldc->def.bit_size != 64 || ldc->def.num_components != 1 || !nir_src_is_const(ldc->src[0]) ||
       nir_src_as_uint(ldc->src[0]) || !nir_src_is_const(ldc->src[1]))
      return false;
   const uint32_t from = nir_intrinsic_base(ldc) + nir_src_as_uint(ldc->src[1]) - sizeof(struct paco_nv_args);
   const uint32_t slot = from / PACO_TABLE_ENTRY_BYTES;
   if (from % PACO_TABLE_ENTRY_BYTES || slot >= 32 || !(st->bound & BITFIELD_BIT(slot)))
      return false;
   if (!st->handle[slot]) {
      if (util_bitcount(st->used) == MAX_CONSTANT_BUFFERS)
         return false;
      b->cursor = nir_before_impl(b->impl);
      st->handle[slot] = paco_nak_argument(b, 1, 64, nir_imm_int(b, sizeof(struct paco_nv_args) + from + 8));
      st->used |= BITFIELD_BIT(slot);
   }
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_ldcx_nv(b, in->def.num_components, in->def.bit_size, st->handle[slot], nir_imm_int(b, 0),
                                         .base = offset, .align_mul = 64, .align_offset = offset % 64));
   return true;
}

/* Vectors that may or may not be aligned. The card stops at a vector that isn't aligned to its size, and the compiler can't
 * know it of one whose address counts with strides from a constant buffer (Apple's matrix products): it is read word by
 * word, for four times the work. If all those strides and the buffers' addresses are multiples, so is every such vector. So
 * the kernel gets two bodies: a test of these values, which all threads share, picks the one that reads whole vectors. */
struct multiples {
   nir_scalar value[12], phi[12]; /* what must be a multiple, and what is one if the values are */
   unsigned log2[12], phi_log2[12], count, phis;
};
struct whole_vectors {
   struct multiples need;
   nir_intrinsic_instr *in[256]; /* the loads and stores that gain */
   unsigned accesses;
   bool loop;
};

/* A constant buffer's or the argument table's value at a constant place: can be read at the start of the kernel */
static bool
is_argument(nir_def *def)
{
   if (nir_def_instr_type(def) != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_def_as_intrinsic(def);
   if (in->intrinsic == nir_intrinsic_ldc_nv)
      return nir_src_is_const(in->src[0]) && nir_src_is_const(in->src[1]);
   return in->intrinsic == nir_intrinsic_ldcx_nv && nir_src_is_const(in->src[1]) && is_argument(in->src[0].ssa);
}

/* Is it a multiple of 1 << log2, if the noted values are? */
static bool
is_multiple(struct multiples *st, nir_scalar v, unsigned log2, unsigned depth)
{
   v = nir_scalar_chase_movs(v);
   if (!log2)
      return true;
   if (nir_scalar_is_const(v))
      return !(nir_scalar_as_uint(v) & BITFIELD64_MASK(log2));
   if (!depth)
      return false;
   if (nir_def_is_phi(v.def)) {
      unsigned i = 0;
      while (i < st->phis && !nir_scalar_equal(st->phi[i], v))
         i++;
      if (i < st->phis && st->phi_log2[i] >= log2)
         return true; /* true if it is for the others */
      if (i == ARRAY_SIZE(st->phi))
         return false;
      st->phi[i] = v;
      st->phi_log2[i] = log2;
      st->phis = MAX2(st->phis, i + 1);
      nir_foreach_phi_src(src, nir_def_as_phi(v.def)) {
         if (!is_multiple(st, nir_get_scalar(src->src.ssa, v.comp), log2, depth - 1))
            return false;
      }
      return true;
   }
   if (is_argument(v.def)) {
      for (unsigned i = 0; i < st->count; i++) {
         if (nir_scalar_equal(st->value[i], v)) {
            st->log2[i] = MAX2(st->log2[i], log2);
            return true;
         }
      }
      if (st->count == ARRAY_SIZE(st->value))
         return false;
      st->value[st->count] = v;
      st->log2[st->count++] = log2;
      return true;
   }
   if (!nir_scalar_is_alu(v))
      return false;
   const nir_scalar l = nir_scalar_chase_alu_src(v, 0);
   switch (nir_scalar_alu_op(v)) {
   case nir_op_u2u64:
   case nir_op_i2i64:
   case nir_op_u2u32:
   case nir_op_i2i32:
   case nir_op_ineg:
      return l.def->bit_size >= 32 && is_multiple(st, l, log2, depth - 1);
   case nir_op_iadd:
   case nir_op_isub:
      return is_multiple(st, l, log2, depth - 1) && is_multiple(st, nir_scalar_chase_alu_src(v, 1), log2, depth - 1);
   case nir_op_ishl: {
      const nir_scalar r = nir_scalar_chase_alu_src(v, 1);
      if (!nir_scalar_is_const(r))
         return is_multiple(st, l, log2, depth - 1);
      const unsigned by = nir_scalar_as_uint(r) & (v.def->bit_size - 1);
      return by >= log2 || is_multiple(st, l, log2 - by, depth - 1);
   }
   case nir_op_imul: {
      nir_scalar f[2] = {l, nir_scalar_chase_alu_src(v, 1)};
      for (unsigned i = 0; i < 2; i++) {
         if (nir_scalar_is_const(f[i])) {
            const uint64_t c = nir_scalar_as_uint(f[i]);
            const unsigned by = c ? ffsll(c) - 1 : 64;
            return by >= log2 || is_multiple(st, f[!i], log2 - by, depth - 1);
         }
      }
      /* one is enough: the one that needs fewer values */
      struct multiples with[2] = {*st, *st};
      const bool ok[2] = {is_multiple(&with[0], f[0], log2, depth - 1), is_multiple(&with[1], f[1], log2, depth - 1)};
      if (!ok[0] && !ok[1])
         return false;
      *st = with[!ok[0] || (ok[1] && with[1].count < with[0].count)];
      return true;
   }
   default:
      return false;
   }
}

static bool
find_vectors(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b;
   struct whole_vectors *st = data;
   const bool store = in->intrinsic == nir_intrinsic_store_global;
   if ((in->intrinsic != nir_intrinsic_load_global && !store) || st->accesses == ARRAY_SIZE(st->in))
      return false;
   const nir_def *value = store ? in->src[0].ssa : &in->def;
   const unsigned bytes = value->bit_size / 8 * value->num_components;
   if ((bytes != 8 && bytes != 16) || nir_intrinsic_align(in) >= bytes ||
       (store && nir_intrinsic_write_mask(in) != nir_component_mask(value->num_components)))
      return false;
   const struct multiples before = st->need;
   if (!is_multiple(&st->need, nir_get_scalar(in->src[store].ssa, 0), util_logbase2(bytes), 24)) {
      st->need = before;
      return false;
   }
   st->in[st->accesses++] = in;
   for (nir_cf_node *n = &in->instr.block->cf_node; n; n = n->parent)
      st->loop |= n->type == nir_cf_node_loop;
   return false;
}

/* The same value once more, at the builder's place */
static nir_def *
read_argument(nir_builder *b, nir_def *def)
{
   nir_intrinsic_instr *in = nir_def_as_intrinsic(def);
   nir_def *offset = nir_imm_int(b, nir_src_as_uint(in->src[1]));
   nir_def *from = in->intrinsic == nir_intrinsic_ldcx_nv ? read_argument(b, in->src[0].ssa)
                                                          : nir_imm_int(b, nir_src_as_uint(in->src[0]));
   nir_intrinsic_instr *copy = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));
   copy->src[0] = nir_src_for_ssa(from);
   copy->src[1] = nir_src_for_ssa(offset);
   nir_builder_instr_insert(b, &copy->instr);
   return &copy->def;
}

static bool
read_whole_vectors(nir_shader *s)
{
   struct whole_vectors st = {0};
   nir_shader_intrinsics_pass(s, find_vectors, nir_metadata_all, &st);
   if (!st.loop) /* read once, the vectors aren't worth a second body */
      return false;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_cf_list whole, words;
   nir_cf_extract(&whole, nir_before_impl(impl), nir_after_impl(impl));
   struct hash_table *remap = _mesa_pointer_hash_table_create(NULL);
   nir_cf_list_clone(&words, &whole, &impl->cf_node, remap);
   _mesa_hash_table_destroy(remap, NULL);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *low = nir_imm_int(&b, 0);
   for (unsigned i = 0; i < st.need.count; i++) {
      nir_def *v = nir_channel(&b, read_argument(&b, st.need.value[i].def), st.need.value[i].comp);
      low = nir_ior(&b, low, nir_iand_imm(&b, nir_u2u32(&b, v), BITFIELD_MASK(st.need.log2[i])));
   }
   nir_push_if(&b, nir_ieq_imm(&b, low, 0));
   nir_cf_reinsert(&whole, b.cursor);
   nir_push_else(&b, NULL);
   nir_cf_reinsert(&words, b.cursor);
   nir_pop_if(&b, NULL);
   for (unsigned i = 0; i < st.accesses; i++) {
      const nir_def *value = st.in[i]->intrinsic == nir_intrinsic_store_global ? st.in[i]->src[0].ssa : &st.in[i]->def;
      nir_intrinsic_set_align(st.in[i], value->bit_size / 8 * value->num_components, 0);
   }
   nir_progress(true, impl, nir_metadata_none);
   return true;
}

#define SLOW_THREAD_BYTES 4096
#define ROOM_REGISTERS 192

/* A private array that is indexed at run time goes to scratch memory. NAK makes a tree of branches over registers instead,
 * which is only worth it for a few elements. */
static void
pick_arrays(struct util_dynarray *vars, void *data)
{
   (void)data;
   util_dynarray_foreach(vars, nir_variable *, v)
      (*v)->data.pass_flags = glsl_get_component_slots((*v)->type) > 8;
}

/* air.windfall_matmul16x8 (air2nir.c): 16-bit floats in, 32-bit sums */
static bool
set_matmul_flags(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b, (void)data;
   if (in->intrinsic != nir_intrinsic_cmat_muladd_nv)
      return false;
   const struct nak_nir_cmat_mul_add_flags flags = {
      .cmat_type = NAK_CMAT_TYPE_M16N8K16_FLOAT, .a_type = GLSL_TYPE_FLOAT16, .b_type = GLSL_TYPE_FLOAT16};
   nir_intrinsic_set_flags(in, NAK_AS_U32(flags));
   return true;
}

/* The kernel's constant tables: the last `bytes` of its code */
static bool
read_tables(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_constant)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *end = paco_nak_argument(b, 1, 64, nir_imm_int(b, offsetof(struct paco_nv_args, code_end)));
   nir_def *at = nir_iadd(b, nir_iadd_imm(b, end, (int64_t)nir_intrinsic_base(in) - *(const uint32_t *)data), nir_u2u64(b, in->src[0].ssa));
   nir_def_replace(&in->def, nir_load_global(b, in->def.num_components, in->def.bit_size, at, .align_mul = nir_intrinsic_align_mul(in),
                                             .align_offset = nir_intrinsic_align_offset(in),
                                             .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE));
   return true;
}

/* The last of a warp's running threads, which NAK has no instruction for. nir_opt_uniform_atomics asks for it when threads add
 * different amounts. */
static bool
lower_last_invocation(nir_builder *b, nir_intrinsic_instr *i, UNUSED void *data)
{
   if (i->intrinsic != nir_intrinsic_last_invocation)
      return false;
   b->cursor = nir_before_instr(&i->instr);
   nir_def_replace(&i->def, nir_ufind_msb(b, nir_ballot(b, 1, 32, nir_imm_true(b))));
   return true;
}

static bool
mark_source(nir_src *src, void *data)
{
   nir_instr *from = nir_def_instr(src->ssa);
   if (from->block == data && from->type != nir_instr_type_phi)
      from->pass_flags = 1;
   return true;
}

/* Registers that one round of a loop may take for load_first */
#define FIRST_REGISTERS 208

/* A loop over a matrix product loads some rows, multiplies, and loads the next ones into the same registers, so each round
 * waits for memory several times, once after the other. This puts all loads of a round, and what their addresses need, at
 * its start, where they wait together. NAK would take them apart again to save registers, but it moves nothing across a
 * barrier; this one makes no thread wait. Metal's 256 products a round (MPSGraph's MatrixMultiplyTN) take about half the
 * time. Only for blocks that do little else: no stores, no other memory, and at least two products for each load. */
static bool
load_first(nir_shader *s)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s) {
      bool here = false;
      nir_foreach_block(block, impl) {
         if (!block->cf_node.parent || block->cf_node.parent->type != nir_cf_node_loop)
            continue;
         unsigned loads = 0, words = 0, carried = 0, products = 0;
         bool other = false;
         nir_foreach_instr(instr, block) {
            instr->pass_flags = 0;
            if (instr->type == nir_instr_type_phi) {
               const nir_def *d = &nir_instr_as_phi(instr)->def;
               carried += d->num_components * MAX2(d->bit_size, 32) / 32;
            } else if (instr->type == nir_instr_type_alu) {
               const nir_alu_instr *alu = nir_instr_as_alu(instr);
               if (alu->op == nir_op_ffma || alu->op == nir_op_ffmaz || alu->op == nir_op_fmul)
                  products += alu->def.num_components;
            } else if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic == nir_intrinsic_load_global &&
                   !(nir_intrinsic_access(in) & (ACCESS_COHERENT | ACCESS_VOLATILE))) {
                  instr->pass_flags = 1;
                  loads++;
                  words += DIV_ROUND_UP(in->def.num_components * in->def.bit_size, 32);
               } else if (!(nir_intrinsic_infos[in->intrinsic].flags & NIR_INTRINSIC_CAN_REORDER)) {
                  other = true;
               }
            } else if (instr->type != nir_instr_type_load_const && instr->type != nir_instr_type_undef &&
                       instr->type != nir_instr_type_jump) {
               other = true;
            }
         }
         if (other || loads < 8 || products < 2 * loads || words + carried > FIRST_REGISTERS)
            continue;
         nir_foreach_instr_reverse(instr, block) {
            if (instr->pass_flags)
               nir_foreach_src(instr, mark_source, block);
         }
         nir_cursor at = nir_after_phis(block);
         nir_foreach_instr_safe(instr, block) {
            if (!instr->pass_flags || instr->type == nir_instr_type_phi)
               continue;
            nir_instr_move(at, instr);
            at = nir_after_instr(instr);
         }
         nir_builder b = nir_builder_at(at);
         nir_barrier(&b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_NONE);
         here = true;
      }
      nir_progress(here, impl, nir_metadata_control_flow);
      progress |= here;
   }
   return progress;
}

static bool
inside(const nir_cf_node *node, const nir_cf_node *outer)
{
   for (; node; node = node->parent)
      if (node == outer)
         return true;
   return false;
}

static bool
used_in(struct set *part, nir_src *use)
{
   return _mesa_set_search(part, nir_src_is_if(use) ? (void *)nir_src_use_if(use) : (void *)nir_src_use_instr(use)) != NULL;
}

static bool
is_store_shared(const nir_instr *instr)
{
   return instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_shared;
}

struct later {
   nir_def *def;
   nir_phi_instr *phi;
};

/* Registers that the next round's values may take while a round computes */
#define AHEAD_REGISTERS 64

/* A loop that reads buffers into threadgroup memory, waits for the other threads and computes (Metal's convolutions,
 * MPSGraph's ndArrayConvolution2D) reads the next round's values while it computes this one's. The first round's are read
 * ahead of the loop, and the last round reads its own again, which nobody uses: no address is read that wasn't before.
 * Only where nothing in the loop writes buffers or orders them, and where it ends in one place, so that a next round that
 * the counter allows does come. */
static bool
read_ahead_loop(nir_function_impl *impl, nir_loop *loop)
{
   nir_block *head = nir_loop_first_block(loop), *tail = nir_loop_last_block(loop);
   if (nir_loop_has_continue_construct(loop) || nir_block_num_preds(head) != 2 || tail->successors[0] != head ||
       nir_block_num_preds(nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node))) != 1)
      return false;

   /* It ends with "if (counter + step == count) break" and nothing behind it */
   nir_cf_node *last = nir_cf_node_prev(&tail->cf_node);
   if (!last || last->type != nir_cf_node_if || !exec_list_is_empty(&tail->instr_list))
      return false;
   nir_if *leave = nir_cf_node_as_if(last);
   if (!nir_block_ends_in_break(nir_if_last_then_block(leave)) || nir_if_first_then_block(leave) != nir_if_last_then_block(leave) ||
       nir_if_first_else_block(leave) != nir_if_last_else_block(leave) || !exec_list_is_empty(&nir_if_first_else_block(leave)->instr_list))
      return false;
   nir_instr *test = nir_def_instr(leave->condition.ssa);
   if (test->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *cond = nir_instr_as_alu(test);
   if (nir_op_infos[cond->op].num_inputs != 2 || cond->def.num_components != 1)
      return false;
   nir_phi_instr *counter = NULL;
   nir_def *next = NULL;
   unsigned side = 0;
   nir_foreach_phi(phi, head) {
      nir_def *from = nir_phi_get_src_from_block(phi, tail)->src.ssa;
      for (unsigned i = 0; i < 2; i++) {
         if (cond->src[i].src.ssa == from && from->num_components == 1 &&
             !inside(&nir_def_block(cond->src[!i].src.ssa)->cf_node, &loop->cf_node)) {
            counter = phi;
            next = from;
            side = i;
         }
      }
   }
   if (!counter || nir_def_instr(next)->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *step = nir_instr_as_alu(nir_def_instr(next));
   if (step->op != nir_op_iadd || step->src[0].src.ssa != &counter->def || !nir_src_is_const(step->src[1].src))
      return false;
   const uint64_t by = nir_alu_src_as_uint(step->src[1]);

   /* What it does with memory */
   nir_instr *wait = NULL;
   unsigned loads = 0;
   nir_foreach_block_in_cf_node(block, &loop->cf_node) {
      const bool top = block->cf_node.parent == &loop->cf_node;
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_tex || instr->type == nir_instr_type_call)
            return false;
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_barrier) {
            if ((nir_intrinsic_memory_modes(in) & ~nir_var_mem_shared) || (!wait && !top))
               return false;
            wait = wait ? wait : instr;
         } else if (in->intrinsic == nir_intrinsic_load_global) {
            if (nir_intrinsic_access(in) & (ACCESS_COHERENT | ACCESS_VOLATILE))
               return false;
            loads += !wait;
         } else if (in->intrinsic == nir_intrinsic_load_shared) {
            if (!wait)
               return false;
         } else if (in->intrinsic == nir_intrinsic_store_shared) {
            if (!wait && !top)
               return false;
         } else if (!(nir_intrinsic_infos[in->intrinsic].flags & NIR_INTRINSIC_CAN_REORDER)) {
            return false;
         }
      }
   }
   if (!wait || !loads)
      return false;

   /* The part that reads: everything before the first barrier but the stores to threadgroup memory, which go behind it */
   nir_instr *put = wait;
   nir_foreach_instr(instr, wait->block) {
      if (instr == wait || is_store_shared(instr)) {
         put = instr;
         break;
      }
   }
   struct set *part = _mesa_pointer_set_create(NULL);
   nir_foreach_block_in_cf_node(block, &loop->cf_node) {
      for (nir_cf_node *n = block->cf_node.parent; n != &loop->cf_node; n = n->parent)
         _mesa_set_add(part, n);
      nir_foreach_instr(instr, block) {
         if (instr == put)
            break;
         if ((instr->type != nir_instr_type_phi || block != head) && !is_store_shared(instr))
            _mesa_set_add(part, instr);
      }
      if (block == wait->block)
         break;
   }
   bool good = !_mesa_set_search(part, nir_def_instr(next));
   nir_foreach_phi(phi, head) {
      if (phi != counter)
         nir_foreach_use_including_if(use, &phi->def)
            good &= !used_in(part, use);
   }

   /* The values that the round's own work takes from it */
   struct util_dynarray later = UTIL_DYNARRAY_INIT;
   unsigned words = 0;
   nir_foreach_block_in_cf_node(block, &loop->cf_node) {
      nir_foreach_instr(instr, block) {
         nir_def *def = _mesa_set_search(part, instr) ? nir_instr_def(instr) : NULL;
         bool out = false;
         if (def)
            nir_foreach_use_including_if(use, def)
               out |= !used_in(part, use);
         if (out) {
            struct later l = {.def = def};
            util_dynarray_append(&later, l);
            words += def->num_components * MAX2(def->bit_size, 32) / 32;
         }
      }
      if (block == wait->block)
         break;
   }
   if (!good || words > AHEAD_REGISTERS) {
      util_dynarray_fini(&later);
      _mesa_set_destroy(part, NULL);
      return false;
   }

   nir_instr *const behind = put;
   nir_foreach_block_in_cf_node(block, &loop->cf_node) {
      if (block == wait->block)
         break;
      nir_foreach_instr_safe(instr, block) {
         if (is_store_shared(instr)) {
            nir_instr_move(nir_before_instr(behind), instr);
            put = put == behind ? instr : put;
         }
      }
   }

   nir_cf_list reads;
   nir_cf_extract(&reads, nir_after_phis(head), nir_before_instr(put));
   struct hash_table *remap = _mesa_pointer_hash_table_create(NULL);
   nir_block *before = nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));
   _mesa_hash_table_insert(remap, &counter->def, nir_phi_get_src_from_block(counter, before)->src.ssa);
   nir_cf_list_clone_and_reinsert(&reads, loop->cf_node.parent, nir_before_cf_node(&loop->cf_node), remap);
   nir_cf_reinsert(&reads, nir_after_phis(nir_loop_first_block(loop)));
   before = nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));
   head = nir_loop_first_block(loop);
   tail = nir_loop_last_block(loop);

   nir_builder b = nir_builder_create(impl);
   util_dynarray_foreach(&later, struct later, l) {
      l->phi = nir_phi_instr_create(b.shader);
      nir_def_init(&l->phi->instr, &l->phi->def, l->def->num_components, l->def->bit_size);
      nir_foreach_use_including_if_safe(use, l->def) {
         if (!used_in(part, use))
            nir_src_rewrite(use, &l->phi->def);
      }
      struct hash_entry *first = _mesa_hash_table_search(remap, l->def);
      nir_phi_instr_add_src(l->phi, before, first->data);
      nir_phi_instr_add_src(l->phi, tail, l->def);
      nir_instr_insert(nir_before_block(head), &l->phi->instr);
   }

   /* The part in the loop is the next round's */
   b.cursor = nir_after_phis(head);
   nir_def *ahead = nir_iadd_imm(&b, &counter->def, by);
   nir_def *src[2];
   src[side] = ahead;
   src[!side] = nir_ssa_for_alu_src(&b, cond, !side);
   nir_def *round = nir_bcsel(&b, nir_build_alu2(&b, cond->op, src[0], src[1]), &counter->def, ahead);
   nir_foreach_use_including_if_safe(use, &counter->def) {
      if (used_in(part, use))
         nir_src_rewrite(use, round);
   }
   util_dynarray_fini(&later);
   _mesa_hash_table_destroy(remap, NULL);
   _mesa_set_destroy(part, NULL);
   return true;
}

/* Words that addresses worked out a round early may take */
#define EARLY_WORDS 16

static bool
is_outside(nir_src *src, void *part)
{
   return !_mesa_set_search(part, nir_def_instr(src->ssa));
}

/* Copies the instructions of `chain` to the cursor, with `to` for `from`. map: gets the copies */
static void
copy_chain(nir_builder *b, struct util_dynarray *chain, nir_def *from, nir_def *to, struct hash_table *map)
{
   _mesa_hash_table_insert(map, from, to);
   util_dynarray_foreach(chain, nir_instr *, instr)
      nir_builder_instr_insert(b, nir_instr_clone_deep(b->shader, *instr, map));
}

/* A loop whose rounds start with arithmetic on the counter (Metal's convolutions divide it twice, some 80 cycles) before they
 * read and wait does the next round's behind its barrier, while it waits for threadgroup memory. The same arithmetic on the
 * same numbers, and nothing that can fail: for the round that never comes, nobody uses it. */
static bool
early_loop(nir_function_impl *impl, nir_loop *loop)
{
   nir_block *head = nir_loop_first_block(loop), *tail = nir_loop_last_block(loop);
   if (nir_loop_has_continue_construct(loop) || nir_block_num_preds(head) != 2 || tail->successors[0] != head)
      return false;
   nir_block *before = nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));

   nir_instr *wait = NULL;
   nir_foreach_block_in_cf_node(block, &loop->cf_node) {
      if (block->cf_node.parent != &loop->cf_node || block == head || wait)
         continue;
      nir_foreach_instr(instr, block)
         if (!wait && instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_barrier)
            wait = instr;
   }
   if (!wait)
      return false;

   nir_phi_instr *counter = NULL;
   uint64_t by = 0;
   nir_foreach_phi(phi, head) {
      nir_instr *from = nir_def_instr(nir_phi_get_src_from_block(phi, tail)->src.ssa);
      if (from->type != nir_instr_type_alu || phi->def.num_components != 1 || phi->def.bit_size != 32)
         continue;
      nir_alu_instr *step = nir_instr_as_alu(from);
      if (step->op != nir_op_iadd || step->src[0].src.ssa != &phi->def || !nir_src_is_const(step->src[1].src))
         continue;
      if (counter) /* which one? */
         return false;
      counter = phi;
      by = nir_alu_src_as_uint(step->src[1]);
   }
   if (!counter)
      return false;

   /* The arithmetic in the first block that takes nothing from the loop but the counter */
   struct set *part = _mesa_pointer_set_create(NULL);
   struct util_dynarray chain = UTIL_DYNARRAY_INIT, later = UTIL_DYNARRAY_INIT;
   _mesa_set_add(part, &counter->instr);
   nir_foreach_instr(instr, head) {
      if (instr->type == nir_instr_type_load_const)
         util_dynarray_append(&chain, instr); /* copied too, it may be of use */
      if (instr->type != nir_instr_type_alu || nir_foreach_src(instr, is_outside, part))
         continue; /* nothing of the chain in it */
      bool own = true;
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
         nir_def *src = alu->src[i].src.ssa;
         own &= _mesa_set_search(part, nir_def_instr(src)) || (nir_src_is_const(alu->src[i].src) && nir_def_block(src) == head) ||
                !inside(&nir_def_block(src)->cf_node, &loop->cf_node);
      }
      if (own) {
         _mesa_set_add(part, instr);
         util_dynarray_append(&chain, instr);
      }
   }
   unsigned words = 0, count = 0;
   util_dynarray_foreach(&chain, nir_instr *, instr) {
      if ((*instr)->type == nir_instr_type_load_const)
         continue;
      nir_def *def = nir_instr_def(*instr);
      bool out = false;
      nir_foreach_use_including_if(use, def)
         out |= !used_in(part, use);
      count++;
      if (out) {
         struct later l = {.def = def};
         util_dynarray_append(&later, l);
         words += def->num_components * MAX2(def->bit_size, 32) / 32;
      }
   }
   const bool good = count >= 12 && words && words <= EARLY_WORDS;
   if (good) {
      nir_builder b = nir_builder_at(nir_after_block_before_jump(before));
      struct hash_table *first = _mesa_pointer_hash_table_create(NULL), *next = _mesa_pointer_hash_table_create(NULL);
      copy_chain(&b, &chain, &counter->def, nir_phi_get_src_from_block(counter, before)->src.ssa, first);
      b.cursor = nir_after_instr(wait);
      copy_chain(&b, &chain, &counter->def, nir_iadd_imm(&b, &counter->def, by), next);
      util_dynarray_foreach(&later, struct later, l) {
         l->phi = nir_phi_instr_create(b.shader);
         nir_def_init(&l->phi->instr, &l->phi->def, l->def->num_components, l->def->bit_size);
         nir_phi_instr_add_src(l->phi, before, _mesa_hash_table_search(first, l->def)->data);
         nir_phi_instr_add_src(l->phi, tail, _mesa_hash_table_search(next, l->def)->data);
         b.cursor = nir_before_block(head);
         nir_builder_instr_insert(&b, &l->phi->instr);
         nir_def_rewrite_uses(l->def, &l->phi->def);
      }
      _mesa_hash_table_destroy(first, NULL);
      _mesa_hash_table_destroy(next, NULL);
   }
   util_dynarray_fini(&chain);
   util_dynarray_fini(&later);
   _mesa_set_destroy(part, NULL);
   return good;
}

typedef bool (*loop_pass)(nir_function_impl *impl, nir_loop *loop);

/* Runs the pass on the innermost loops, and on those around them where it did nothing inside */
static bool
each_loop(nir_function_impl *impl, struct exec_list *list, loop_pass pass)
{
   bool progress = false;
   foreach_list_typed_safe(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         progress |= each_loop(impl, &nir_cf_node_as_if(node)->then_list, pass);
         progress |= each_loop(impl, &nir_cf_node_as_if(node)->else_list, pass);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);
         const bool inner = each_loop(impl, &loop->body, pass);
         progress |= inner || pass(impl, loop);
      }
   }
   return progress;
}

static bool
change_loops(nir_shader *s, loop_pass pass)
{
   bool progress = false;
   nir_foreach_function_impl(impl, s)
      progress |= nir_progress(each_loop(impl, &impl->body, pass), impl, nir_metadata_none);
   return progress;
}

bool
paco_nak_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                 size_t errlen)
{
   const uint32_t tables = align(s->constant_data_size, 16);
   uint8_t *table = calloc(1, tables + 1);
   if (!table) {
      snprintf(err, errlen, "%s: out of memory", kernel);
      ralloc_free(s);
      return false;
   }
   if (tables) {
      memcpy(table, s->constant_data, s->constant_data_size);
      NIR_PASS(_, s, nir_shader_intrinsics_pass, read_tables, nir_metadata_control_flow, (void *)&tables);
   }
   NIR_PASS(_, s, nir_shader_intrinsics_pass, set_matmul_flags, nir_metadata_all, NULL);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, swap_barrier_modes, nir_metadata_all, NULL);
   nak_preprocess_nir(s, g_nak);
   NIR_PASS(_, s, nir_lower_vars_to_scratch_global, glsl_get_natural_size_align_bytes, pick_arrays, NULL);
   out->private_bytes = align(s->scratch_size, 16) * NAK_SUBGROUP_SIZE;
   NIR_PASS(_, s, nir_shader_intrinsics_pass, swap_barrier_modes, nir_metadata_all, s);
   const nir_lower_compute_system_values_options csv = {.lower_local_invocation_index = true};
   NIR_PASS(_, s, nir_lower_compute_system_values, &csv);
   paco_lower_simd(s);
   struct split split = {.warps = spread_warps(s)};
   bool sees = paco_gfx() != PACO_SM120; /* not measured on older cards */
   nir_shader_instructions_pass(s, sees_warps, nir_metadata_all, &sees);
   split.free = !sees;
   NIR_PASS(_, s, nir_shader_intrinsics_pass, add_first_group, nir_metadata_control_flow, &split);
   NIR_PASS(_, s, nir_lower_load_const_to_scalar);
   struct small_integers small = {.range = _mesa_pointer_hash_table_create(NULL)};
   NIR_PASS(_, s, nir_shader_alu_pass, convert_small_integers, nir_metadata_control_flow, &small);
   _mesa_hash_table_destroy(small.range, NULL);
   NIR_PASS(_, s, nir_shader_alu_pass, share_exponents, nir_metadata_control_flow, &small);
   nak_optimize_nir(s, g_nak);
   /* Threads that add to one counter do it once for their whole warp (Cycles counts the paths in its queues so). NAK's own
    * passes turn the subgroup operations this makes into instructions. */
   if (!getenv("WINDFALL_NO_WARP_ATOMICS")) {
      bool atomics = false;
      NIR_PASS(atomics, s, nir_opt_uniform_atomics, false);
      if (atomics) {
         NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_last_invocation, nir_metadata_control_flow, NULL);
         nak_optimize_nir(s, g_nak);
      }
   }
   NIR_PASS(_, s, nir_opt_load_store_update_alignments);
   NIR_PASS(_, s, nir_opt_load_store_vectorize,
            &(nir_load_store_vectorize_options){.modes = nir_var_mem_global, .callback = merge_loads});
   struct constant_buffers constants = {.bound = out->constants};
   nir_shader_intrinsics_pass(s, keep_sizes, nir_metadata_all, &constants);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, read_constant_buffers, nir_metadata_control_flow, &constants);
   out->constants = constants.used;
   bool two = false;
   NIR_PASS(two, s, read_whole_vectors);
   if (two)
      nak_optimize_nir(s, g_nak);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, read_whole_words, nir_metadata_control_flow, NULL);
   s->info.io_lowered = true;
   if (paco_gfx() == PACO_SM120) { /* not measured on older cards, which have fewer processors to spread the registers over */
      NIR_PASS(_, s, change_loops, read_ahead_loop);
      NIR_PASS(_, s, change_loops, early_loop);
      NIR_PASS(_, s, load_first);
   }
   nir_validate_shader(s, "paco_nak");
   if (print_nir)
      nir_print_shader(s, stdout);
   const unsigned threads = s->info.workgroup_size[0] * s->info.workgroup_size[1] * s->info.workgroup_size[2];
   struct nak_shader_bin *bin = nak_compile_shader(s, disasm, g_nak, 0, NULL, false);
   ralloc_free(s);
   if (!bin) {
      snprintf(err, errlen, "%s: NAK did not compile the kernel", kernel);
      free(table);
      return false;
   }
   if (disasm && bin->asm_str)
      fputs(bin->asm_str, stdout);
   struct paco_header *h = &out->h;
   h->code_dw = (bin->code_size + tables) / 4;
   h->num_vgprs = bin->info.num_gprs;
   /* A kernel that spills into much thread memory waits for that memory, not for the processor: with every group that its
    * registers have room for, they push each other's out of the cache. So it is launched as if it had more registers, and
    * fewer groups run at a time. Blender's shade_surface (12 KiB a thread) takes less than half the time with it. A whole
    * threadgroup still has to fit into the 64 Ki registers of a processor. */
   if (bin->info.num_spills_to_mem && bin->info.slm_size >= SLOW_THREAD_BYTES) {
      const unsigned room = MIN2(ROOM_REGISTERS, 65536 / MAX2(align(threads, 128), 128) & ~7u); /* as NAK's own limit */
      h->num_vgprs = MAX2(h->num_vgprs, room);
   }
   h->rsrc1 = bin->info.num_control_barriers;
   h->rsrc2 = constants.used;
   h->lds_bytes = bin->info.cs.smem_size;
   h->user_sgprs = h->rsrc1 || h->lds_bytes ? 0 : split.warps | (split.warps && split.free ? PACO_NV_HALVES : 0);
   h->scratch_bytes_per_wave = bin->info.slm_size * NAK_SUBGROUP_SIZE + bin->info.crs_size;
   out->code = malloc(bin->code_size + tables);
   if (out->code) {
      memcpy(out->code, bin->code, bin->code_size);
      memcpy((uint8_t *)out->code + bin->code_size, table, tables);
   } else {
      snprintf(err, errlen, "%s: out of memory", kernel);
   }
   free(table);
   nak_shader_bin_destroy(bin);
   return out->code != NULL;
}

#else /* built without Rust (aco/build.sh) */

const struct nir_shader_compiler_options *
paco_nak_options(void)
{
   return NULL;
}
nir_def *
paco_nak_argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset)
{
   (void)offset;
   return nir_undef(b, components, bits);
}
bool
paco_nak_compile(nir_shader *s, const char *kernel, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                 size_t errlen)
{
   (void)print_nir, (void)disasm, (void)out;
   snprintf(err, errlen, "%s: this build has no compiler for Nvidia cards", kernel);
   ralloc_free(s);
   return false;
}

#endif
