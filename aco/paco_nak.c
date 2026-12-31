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

/* An RTX 3060. The counts matter only for limits, not for the code. */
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

static nir_def *
lane(nir_builder *b)
{
   return nir_load_subgroup_invocation(b);
}

static bool
lower_simd(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *res;
   switch (in->intrinsic) {
   case nir_intrinsic_load_subgroup_size:
      res = nir_imm_intN_t(b, 32, in->def.bit_size);
      break;
   /* by the threads that are there, in a partial threadgroup (lower_partial_groups) */
   case nir_intrinsic_load_subgroup_id:
      res = nir_ushr_imm(b, nir_load_local_invocation_index(b), 5);
      break;
   case nir_intrinsic_load_num_subgroups: {
      nir_def *size = nir_load_workgroup_size(b);
      nir_def *n = nir_imul(b, nir_imul(b, nir_channel(b, size, 0), nir_channel(b, size, 1)), nir_channel(b, size, 2));
      res = nir_ushr_imm(b, nir_iadd_imm(b, n, 31), 5);
      break;
   }
   case nir_intrinsic_shuffle_xor:
      res = nir_shuffle(b, in->src[0].ssa, nir_ixor(b, lane(b), in->src[1].ssa));
      break;
   case nir_intrinsic_shuffle_down:
   case nir_intrinsic_shuffle_up: {
      /* a source lane outside the SIMD-group: the thread keeps its own value */
      const bool down = in->intrinsic == nir_intrinsic_shuffle_down;
      nir_def *l = lane(b), *d = in->src[1].ssa;
      nir_def *from = down ? nir_iadd(b, l, d) : nir_isub(b, l, d);
      nir_def *ok = down ? nir_ult_imm(b, from, 32) : nir_uge(b, l, d);
      res = nir_shuffle(b, in->src[0].ssa, nir_bcsel(b, ok, from, l));
      break;
   }
   case nir_intrinsic_load_num_workgroups:
      res = nir_u2uN(b, paco_nak_argument(b, 3, 32, nir_imm_int(b, offsetof(struct paco_nv_args, groups))), in->def.bit_size);
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, res);
   return true;
}

void
paco_nak_lower_simd(nir_shader *s)
{
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_simd, nir_metadata_control_flow, NULL);
}

static bool
add_first_group(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic != nir_intrinsic_load_workgroup_id)
      return false;
   b->cursor = nir_after_instr(&in->instr);
   nir_def *first = paco_nak_argument(b, 3, 32, nir_imm_int(b, offsetof(struct paco_nv_args, first)));
   nir_def *id = nir_iadd(b, &in->def, nir_u2uN(b, nir_trim_vector(b, first, in->def.num_components), in->def.bit_size));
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

/* For a try, not for master. WINDFALL_NV_VECTORS=1: arrays start at multiples of 16 bytes, so that accesses to neighbouring
 * words merge */
static void
array_size_align(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   glsl_get_natural_size_align_bytes(type, size, align);
   if (*size >= 16)
      *align = 16;
}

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
   const char *vectors = getenv("WINDFALL_NV_VECTORS");
   NIR_PASS(_, s, nir_lower_vars_to_scratch_global, vectors && atoi(vectors) ? array_size_align : glsl_get_natural_size_align_bytes, pick_arrays, NULL);
   out->private_bytes = align(s->scratch_size, 16) * NAK_SUBGROUP_SIZE;
   NIR_PASS(_, s, nir_shader_intrinsics_pass, swap_barrier_modes, nir_metadata_all, s);
   const nir_lower_compute_system_values_options csv = {.lower_local_invocation_index = true};
   NIR_PASS(_, s, nir_lower_compute_system_values, &csv);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_simd, nir_metadata_control_flow, NULL);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, add_first_group, nir_metadata_control_flow, NULL);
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
      const char *set = getenv("WINDFALL_NV_ROOM");
      h->num_vgprs = MAX2(h->num_vgprs, set && atoi(set) ? MIN2((unsigned)atoi(set), room > 192 ? 255u : room) : room);
   }
   if (getenv("WINDFALL_SIZES"))
      fprintf(stderr, "SIZES %s: %u instructions, %u registers, launched as %u, %u spills and %u fills, %u bytes of thread memory, %u of them arrays\n",
              kernel, bin->info.num_instrs, bin->info.num_gprs, h->num_vgprs, bin->info.num_spills_to_mem,
              bin->info.num_fills_from_mem, bin->info.slm_size, out->private_bytes / NAK_SUBGROUP_SIZE);
   h->rsrc1 = bin->info.num_control_barriers;
   h->rsrc2 = constants.used;
   h->lds_bytes = bin->info.cs.smem_size;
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
void
paco_nak_lower_simd(nir_shader *s)
{
   (void)s;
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
