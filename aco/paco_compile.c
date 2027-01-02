/*
 * paco_compile: compiles a Metal kernel for an AMD GPU (GFX8 to 12), for
 * windfall-aco and the WindfallMetal plug-in.
 *
 * AIR bitcode -> NIR with Pectin's air2nir (pectin's graphics/compiler), then Mesa's
 * ACO compiler, the same back end RADV uses. For an Nvidia card (GA10x), Mesa's NAK
 * instead, NVK's back end (paco_nak.c); there the table is in constant buffer 0.
 *
 * Buffers: air2nir names a Metal [[buffer(n)]] argument by its slot n
 * (load_ubo / load_ssbo / store_ssbo / ssbo_atomic with index n). Here those
 * become global memory accesses through a binding table: 32 entries of
 * 16 bytes { address lo, address hi, size in bytes, 0 } whose VRAM address the
 * kernel receives in user SGPRs s[0:1]. s[2:4] hold the grid size in
 * threadgroups, then the hardware appends the threadgroup id (x, y, z), and
 * v0-v2 hold the thread's position in its threadgroup (paco.h).
 *
 * Textures and samplers: descriptors behind the buffers' entries of the same
 * table (paco_texture_offset), for the GPU's image instructions. The pixel
 * formats are in the descriptors, so a kernel compiles once whatever is bound.
 *
 * The threadgroup size is fixed when compiling, so a Metal pipeline is
 * compiled once per threadgroup size it is dispatched with.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paco_compile.h"

#include "air2nir.h"
#include "air_rays_nv.h"
#include "paco_nak.h"
#include "paco_intel.h"
#include "paco_texture.h"

#include "ac_descriptors.h"
#include "ac_gpu_info.h"
#include "ac_nir.h"
#include "ac_shader_args.h"
#include "aco_interface.h"
#include "amdgpu_devices.h"
#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_range_analysis.h"
#include "util/ralloc.h"

static nir_shader_compiler_options g_nir_options;
static struct radeon_info g_info;
static uint32_t g_gfx = PACO_GFX8;

static bool
is_nvidia(void)
{
   return g_gfx == PACO_SM86 || g_gfx == PACO_SM120;
}

static bool
is_intel(void)
{
   return g_gfx == PACO_XE2;
}

static bool
is_amd(void)
{
   return !is_nvidia() && !is_intel();
}

bool
paco_is_nvidia(void)
{
   return is_nvidia();
}
bool
paco_is_intel(void)
{
   return is_intel();
}
uint32_t
paco_gfx(void)
{
   return g_gfx;
}

/* air2nir asks the driver for its NIR options; this "driver" is ACO, NAK or brw. */
const struct nir_shader_compiler_options *
mf_nir_options(struct mf_device *dev)
{
   (void)dev;
   return is_nvidia() ? paco_nak_options() : is_intel() ? paco_intel_options() : &g_nir_options;
}

/* Nvidia and Intel: the kernel's arguments, a struct paco_nv_args and the binding table */
static nir_def *
argument(nir_builder *b, unsigned components, unsigned bits, nir_def *offset)
{
   return is_intel() ? paco_intel_argument(b, components, bits, offset) : paco_nak_argument(b, components, bits, offset);
}

/* ---- SIMD-groups of 32 on Nvidia's and Intel's cards ---- */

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
      res = nir_u2uN(b, argument(b, 3, 32, nir_imm_int(b, offsetof(struct paco_nv_args, groups))), in->def.bit_size);
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, res);
   return true;
}

void
paco_lower_simd(nir_shader *s)
{
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_simd, nir_metadata_control_flow, NULL);
}

struct lower_state {
   struct ac_shader_args *args;
   struct ac_arg table;
   struct ac_arg grid; /* grid size in threads */
   struct ac_arg first_group; /* y and z of this part's first threadgroup (GFX12) */
   uint32_t written; /* slots stored to (all, if a slot index isn't constant) */
   struct paco_header layout; /* the slots used, for paco_texture_offset and paco_sampler_offset */
   const struct mf_air_info *air;
   const char *fail; /* a texture access that can't be translated */
   struct paco_kernel *out; /* Nvidia: for its constexpr samplers */
};

/* The slots a buffer number can be: a constant, or selects between constants
 * (a store through a pointer into one of several buffers). 0 if unknown. */
static uint32_t
index_slots(nir_scalar s, unsigned depth)
{
   if (nir_scalar_is_const(s))
      return nir_scalar_as_uint(s) < 32 ? 1u << nir_scalar_as_uint(s) : 0;
   if (depth < 8 && nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_bcsel) {
      const uint32_t x = index_slots(nir_scalar_chase_alu_src(s, 1), depth + 1);
      const uint32_t y = index_slots(nir_scalar_chase_alu_src(s, 2), depth + 1);
      return x && y ? x | y : 0;
   }
   return 0;
}

static void
note_write(struct lower_state *st, nir_def *index)
{
   const uint32_t slots = index_slots(nir_get_scalar(index, 0), 0);
   st->written |= slots ? slots : ~0u;
}

/* ---- where a kernel's stores end ----
 *
 * The driver reads back what a kernel may have written. For that, an upper bound of each store's offset that is linear in
 * the number of threadgroups. It takes 32-bit sums and products as if they never wrapped: a wrapped value is only smaller.
 * Anything else, like an offset from memory, a loop's counter or a negative number, has no bound, and the driver reads
 * back all of the buffer. */
struct bounds {
   const unsigned *local;
   struct paco_kernel *out;
   uint32_t unknown; /* slots with a store that has no bound */
   unsigned steps;
};

static const struct paco_bound no_bound = {.base = UINT64_MAX};

static bool
has_bound(struct paco_bound a)
{
   return a.base != UINT64_MAX;
}

static bool
is_constant(struct paco_bound a)
{
   return has_bound(a) && !a.per[0] && !a.per[1] && !a.per[2];
}

static struct paco_bound
bound_sum(struct paco_bound a, struct paco_bound b)
{
   bool over = !has_bound(a) || !has_bound(b) || __builtin_add_overflow(a.base, b.base, &a.base);
   for (unsigned i = 0; i < 3; i++)
      over |= __builtin_add_overflow(a.per[i], b.per[i], &a.per[i]);
   return over ? no_bound : a;
}

static struct paco_bound
bound_times(struct paco_bound a, uint64_t n)
{
   bool over = !has_bound(a) || __builtin_mul_overflow(a.base, n, &a.base);
   for (unsigned i = 0; i < 3; i++)
      over |= __builtin_mul_overflow(a.per[i], n, &a.per[i]);
   return over ? no_bound : a;
}

static struct paco_bound
bound_over(struct paco_bound a, uint64_t n)
{
   if (!has_bound(a) || !n)
      return no_bound;
   a.base = DIV_ROUND_UP(a.base, n);
   for (unsigned i = 0; i < 3; i++)
      a.per[i] = DIV_ROUND_UP(a.per[i], n);
   return a;
}

static struct paco_bound
bound_either(struct paco_bound a, struct paco_bound b)
{
   if (!has_bound(a) || !has_bound(b))
      return no_bound;
   a.base = MAX2(a.base, b.base);
   for (unsigned i = 0; i < 3; i++)
      a.per[i] = MAX2(a.per[i], b.per[i]);
   return a;
}

/* Of two bounds that both hold, the one for the value: a small constant, or else what depends on the grid */
static struct paco_bound
bound_both(struct paco_bound a, struct paco_bound b)
{
   if (!has_bound(a) || !has_bound(b))
      return has_bound(a) ? a : b;
   if (is_constant(a) && is_constant(b))
      return a.base < b.base ? a : b;
   const struct paco_bound c = is_constant(a) ? a : b, other = is_constant(a) ? b : a;
   return is_constant(c) && c.base < 1u << 16 ? c : other;
}

/* a, if it is also right to read the 32-bit value as a signed number */
static struct paco_bound
bound_signed(struct bounds *st, struct paco_bound a, unsigned bits)
{
   if (!has_bound(a) || (bits != 32 && !(is_constant(a) && a.base < 1ull << (bits - 1))))
      return no_bound;
   if (bits == 32)
      st->out->ends.nonnegative = bound_either(st->out->ends.nonnegative, a);
   return a;
}

static struct paco_bound
bound_of(struct bounds *st, nir_scalar s, unsigned depth)
{
   s = nir_scalar_chase_movs(s);
   if (nir_scalar_is_const(s))
      return (struct paco_bound){.base = nir_scalar_as_uint(s)};
   if (depth == 64 || !st->steps)
      return no_bound;
   st->steps--;
   const unsigned bits = s.def->bit_size;
   const nir_instr *instr = nir_def_instr(s.def);
   if (instr->type == nir_instr_type_phi) {
      struct paco_bound r = {0};
      nir_foreach_phi_src(src, nir_instr_as_phi((nir_instr *)instr))
         r = bound_either(r, bound_of(st, nir_get_scalar(src->src.ssa, s.comp), depth + 1));
      return r;
   }
   if (nir_scalar_is_intrinsic(s)) {
      const unsigned i = s.comp, *local = st->local;
      struct paco_bound r = {0};
      switch (nir_scalar_intrinsic_op(s)) {
      case nir_intrinsic_load_workgroup_id:
         r.per[i] = 1;
         return r;
      case nir_intrinsic_load_num_workgroups:
         r.base = r.per[i] = 1;
         return r;
      case nir_intrinsic_load_global_invocation_id:
         r.base = local[i] - 1;
         r.per[i] = local[i];
         return r;
      case nir_intrinsic_load_global_size:
         r.base = r.per[i] = local[i];
         return r;
      case nir_intrinsic_load_local_invocation_id:
         r.base = local[i] - 1;
         return r;
      case nir_intrinsic_load_workgroup_size:
         r.base = local[i];
         return r;
      case nir_intrinsic_load_local_invocation_index:
         r.base = local[0] * local[1] * local[2] - 1;
         return r;
      default:
         return no_bound;
      }
   }
   if (!nir_scalar_is_alu(s))
      return no_bound;
   const nir_op op = nir_scalar_alu_op(s);
   struct paco_bound a, b;
#define SRC(n) bound_of(st, nir_scalar_chase_alu_src(s, n), depth + 1)
   switch (op) {
   case nir_op_u2u8:
   case nir_op_u2u16:
   case nir_op_u2u32:
   case nir_op_u2u64:
      return SRC(0);
   case nir_op_i2i8:
   case nir_op_i2i16:
   case nir_op_i2i32:
   case nir_op_i2i64: {
      const unsigned from = nir_scalar_chase_alu_src(s, 0).def->bit_size;
      a = SRC(0);
      return from >= bits ? a : bound_signed(st, a, from);
   }
   case nir_op_iadd:
   case nir_op_ior: /* never more than the sum */
   case nir_op_ixor:
      a = SRC(0);
      return bound_sum(a, SRC(1));
   case nir_op_imul:
   case nir_op_amul:
      a = SRC(0);
      b = SRC(1);
      return is_constant(a) ? bound_times(b, a.base) : is_constant(b) ? bound_times(a, b.base) : no_bound;
   case nir_op_ishl:
   case nir_op_ushr: {
      const nir_scalar by = nir_scalar_chase_alu_src(s, 1);
      if (!nir_scalar_is_const(by))
         return op == nir_op_ushr ? SRC(0) : no_bound;
      const uint64_t n = 1ull << (nir_scalar_as_uint(by) & (bits - 1));
      a = SRC(0);
      return op == nir_op_ishl ? bound_times(a, n) : bound_over(a, n);
   }
   case nir_op_udiv:
   case nir_op_idiv:
   case nir_op_umod:
   case nir_op_imod:
   case nir_op_irem: {
      const nir_scalar by = nir_scalar_chase_alu_src(s, 1);
      const bool whole = op == nir_op_udiv || op == nir_op_umod;
      if (!nir_scalar_is_const(by) || !nir_scalar_as_uint(by) || (!whole && nir_scalar_as_int(by) < 0))
         return no_bound;
      const uint64_t n = nir_scalar_as_uint(by);
      const struct paco_bound rest = {.base = n - 1};
      a = SRC(0);
      if (op == nir_op_umod)
         return bound_both(a, rest);
      if (!whole)
         a = bound_signed(st, a, bits);
      if (!has_bound(a))
         return no_bound;
      return op == nir_op_udiv || op == nir_op_idiv ? bound_over(a, n) : bound_both(a, rest);
   }
   case nir_op_extract_u8:
   case nir_op_extract_u16:
      return (struct paco_bound){.base = op == nir_op_extract_u8 ? 0xff : 0xffff};
   case nir_op_iand:
   case nir_op_umin:
      a = SRC(0);
      return bound_both(a, SRC(1));
   case nir_op_umax:
      a = SRC(0);
      return bound_either(a, SRC(1));
   case nir_op_bcsel:
      a = SRC(1);
      return bound_either(a, SRC(2));
   default:
      return no_bound;
   }
#undef SRC
}

static bool
note_write_end(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b;
   struct bounds *st = data;
   unsigned slot = 0, bytes = in->def.bit_size / 8;
   switch (in->intrinsic) {
   case nir_intrinsic_store_ssbo:
      slot = 1;
      bytes = in->src[0].ssa->num_components * in->src[0].ssa->bit_size / 8;
      break;
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      break;
   case nir_intrinsic_load_ssbo_address: /* anything may happen through it */
      bytes = 0;
      break;
   default:
      return false;
   }
   const uint32_t slots = index_slots(nir_get_scalar(in->src[slot].ssa, 0), 0);
   st->steps = 4096;
   const struct paco_bound at = bytes ? bound_of(st, nir_get_scalar(in->src[slot + 1].ssa, 0), 0) : no_bound;
   const struct paco_bound end = bound_sum(at, (struct paco_bound){.base = bytes});
   if (!slots || !has_bound(end)) {
      st->unknown |= slots ? slots : ~0u;
      return false;
   }
   u_foreach_bit (i, slots)
      st->out->ends.slot[i] = bound_either(st->out->ends.slot[i], end);
   return false;
}

/* Before lower_buffers */
static void
find_write_ends(nir_shader *s, const unsigned local[3], struct paco_kernel *out)
{
   struct bounds st = {.local = local, .out = out};
   NIR_PASS(_, s, nir_shader_intrinsics_pass, note_write_end, nir_metadata_all, &st);
   out->ends.bounded = ~st.unknown;
}

/* VRAM address of the buffer bound at Metal slot 'index' */
static nir_def *
slot_entry(nir_builder *b, struct lower_state *st, nir_def *index, unsigned component)
{
   if (!is_amd()) {
      nir_def *at = nir_iadd_imm(b, nir_imul_imm(b, index, PACO_TABLE_ENTRY_BYTES),
                                 sizeof(struct paco_nv_args) + (component ? 8 : 0));
      return argument(b, 1, component ? 32 : 64, at);
   }
   nir_def *table = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->table));
   nir_def *entry = nir_iadd(b, table, nir_u2u64(b, nir_imul_imm(b, index, PACO_TABLE_ENTRY_BYTES)));
   if (component == 0)
      return nir_load_global_constant(b, 1, 64, entry, .align_mul = 8, .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
   return nir_load_global_constant(b, 1, 32, nir_iadd_imm(b, entry, 8), .align_mul = 8,
                                   .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
}

/* Can this part of a 32-bit offset be below zero, as -1020 * k in (6434 - k) * 256 + k? True if something in it is negative or
 * subtracts. A value that comes from elsewhere counts as positive. */
struct negative_search {
   nir_def *phi[16]; /* those looked at */
   unsigned phis, steps;
};
static bool
may_be_negative(nir_scalar s, struct negative_search *st)
{
   s = nir_scalar_chase_movs(s);
   if (nir_scalar_is_const(s))
      return nir_scalar_as_int(s) < 0;
   if (st->steps++ == 64)
      return true; /* too long to know */
   if (nir_def_is_phi(s.def)) {
      nir_phi_instr *phi = nir_def_as_phi(s.def);
      for (unsigned i = 0; i < st->phis; i++) {
         if (st->phi[i] == s.def)
            return false; /* its other sources decide */
      }
      if (st->phis == ARRAY_SIZE(st->phi))
         return true;
      st->phi[st->phis++] = s.def;
      nir_foreach_phi_src(src, phi) {
         if (may_be_negative(nir_get_scalar(src->src.ssa, s.comp), st))
            return true;
      }
      return false;
   }
   if (!nir_scalar_is_alu(s))
      return false;
#define SRC(n) may_be_negative(nir_scalar_chase_alu_src(s, n), st)
   switch (nir_scalar_alu_op(s)) {
   case nir_op_ineg:
   case nir_op_isub:
      return true;
   case nir_op_iadd:
   case nir_op_imul:
   case nir_op_amul:
      return SRC(0) || SRC(1);
   case nir_op_bcsel:
      return SRC(1) || SRC(2);
   case nir_op_ishl:
   case nir_op_i2i32:
      return SRC(0);
   case nir_op_u2u32: /* of a 64-bit value: its lower half */
      return nir_scalar_chase_alu_src(s, 0).def->bit_size == 64 && SRC(0);
   default:
      return false;
   }
#undef SRC
}

/*
 * The address of byte 'offset' of the buffer at slot 'index'. Constant terms
 * of the 32-bit offset are added after the widening to 64 bits, so that
 * accesses at x, x + 4, x + 8, ... share one base and differ by a constant:
 * only then can nir_opt_load_store_vectorize merge them (u2u64(x + 4) is not
 * u2u64(x) + 4 as far as NIR knows, since the 32-bit add could wrap). These
 * offsets stay below 4 GiB, so splitting them changes nothing: a kernel with
 * more behind a binding is compiled with 64-bit ones (paco_kernel.wide). Without
 * this, llama.cpp's float4 loads became one flat_load_dword each, with its
 * own 64-bit address arithmetic. It would change something if the rest is
 * negative and only the constant makes the sum positive: the widened rest is
 * then 4 GiB too high. Such an offset stays whole.
 */
static nir_def *
slot_address(nir_builder *b, struct lower_state *st, nir_def *index, nir_def *offset)
{
   nir_def *entry = slot_entry(b, st, index, 0);
   assert(offset->num_components == 1);
   const bool wide = offset->bit_size == 64;
   int64_t c = 0;
   nir_scalar x = nir_get_scalar(offset, 0);
   for (int depth = 0; depth < 8 && nir_scalar_is_alu(x) && nir_scalar_alu_op(x) == nir_op_iadd; depth++) {
      nir_scalar l = nir_scalar_chase_alu_src(x, 0), r = nir_scalar_chase_alu_src(x, 1);
      if (nir_scalar_is_const(r)) {
         c += wide ? nir_scalar_as_int(r) : (int32_t)nir_scalar_as_uint(r);
         x = l;
      } else if (nir_scalar_is_const(l)) {
         c += wide ? nir_scalar_as_int(l) : (int32_t)nir_scalar_as_uint(l);
         x = r;
      } else {
         break;
      }
   }
   if (nir_scalar_is_const(x)) {
      if (!wide)
         return nir_iadd_imm(b, entry, (uint32_t)(c + (int64_t)nir_scalar_as_uint(x)));
      c += (int64_t)nir_scalar_as_uint(x);
      return nir_iadd_imm(b, entry, c);
   }
   struct negative_search search = {0};
   if (c && !wide && may_be_negative(x, &search))
      return nir_iadd(b, entry, nir_u2u64(b, offset));
   nir_def *base = nir_iadd(b, entry, nir_u2u64(b, nir_mov_scalar(b, x)));
   return c ? nir_iadd_imm(b, base, c) : base;
}

static bool
lower_buffers(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct lower_state *st = data;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *res = NULL;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ubo:
      res = nir_load_global_constant(b, intr->def.num_components, intr->def.bit_size,
                                     slot_address(b, st, intr->src[0].ssa, intr->src[1].ssa),
                                     .align_mul = nir_intrinsic_align_mul(intr),
                                     .align_offset = nir_intrinsic_align_offset(intr),
                                     .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
      break;
   case nir_intrinsic_load_ssbo:
      res = nir_load_global(b, intr->def.num_components, intr->def.bit_size,
                            slot_address(b, st, intr->src[0].ssa, intr->src[1].ssa),
                            .align_mul = nir_intrinsic_align_mul(intr),
                            .align_offset = nir_intrinsic_align_offset(intr), .access = nir_intrinsic_access(intr));
      break;
   case nir_intrinsic_store_ssbo:
      note_write(st, intr->src[1].ssa);
      nir_store_global(b, intr->src[0].ssa, slot_address(b, st, intr->src[1].ssa, intr->src[2].ssa),
                       .align_mul = nir_intrinsic_align_mul(intr), .align_offset = nir_intrinsic_align_offset(intr),
                       .write_mask = nir_intrinsic_write_mask(intr), .access = nir_intrinsic_access(intr));
      nir_instr_remove(&intr->instr);
      return true;
   case nir_intrinsic_ssbo_atomic:
      note_write(st, intr->src[0].ssa);
      res = nir_global_atomic(b, intr->def.bit_size, slot_address(b, st, intr->src[0].ssa, intr->src[1].ssa),
                              intr->src[2].ssa, .atomic_op = nir_intrinsic_atomic_op(intr));
      break;
   case nir_intrinsic_ssbo_atomic_swap:
      note_write(st, intr->src[0].ssa);
      res = nir_global_atomic_swap(b, intr->def.bit_size, slot_address(b, st, intr->src[0].ssa, intr->src[1].ssa),
                                   intr->src[2].ssa, intr->src[3].ssa, .atomic_op = nir_intrinsic_atomic_op(intr));
      break;
   case nir_intrinsic_load_ssbo_address:
      if (st->air->stores_addresses) /* perhaps through this one */
         note_write(st, intr->src[0].ssa);
      res = slot_address(b, st, intr->src[0].ssa, intr->src[1].ssa);
      break;
   case nir_intrinsic_get_ssbo_size:
      res = slot_entry(b, st, intr->src[0].ssa, 1);
      break;
   default:
      return false;
   }
   nir_def_replace(&intr->def, res);
   return true;
}

/* the grid's size in threads */
static nir_def *
load_grid(nir_builder *b, struct lower_state *st)
{
   if (!is_amd())
      return argument(b, 3, 32, nir_imm_int(b, offsetof(struct paco_nv_args, grid)));
   return ac_nir_load_arg(b, st->args, st->grid);
}

static bool
lower_grid_size(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct lower_state *st = data;
   if (in->intrinsic != nir_intrinsic_load_global_size)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_u2uN(b, load_grid(b, st), in->def.bit_size));
   return true;
}

/* GFX12 counts threadgroups in y and z in 16 bits: the driver sends more in parts and says where each one starts. */
static bool
add_first_group(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct lower_state *st = data;
   if (in->intrinsic != nir_intrinsic_load_workgroup_id)
      return false;
   b->cursor = nir_after_instr(&in->instr);
   nir_def *first = ac_nir_load_arg(b, st->args, st->first_group), *id = &in->def;
   nir_def *sum = nir_vec3(b, nir_channel(b, id, 0), nir_iadd(b, nir_channel(b, id, 1), nir_channel(b, first, 0)),
                           nir_iadd(b, nir_channel(b, id, 2), nir_channel(b, first, 1)));
   nir_def_rewrite_uses_after(id, sum);
   return true;
}

/* The threadgroups at the grid's far edges hold fewer threads: [[threads_per_threadgroup]] says how many, and their
 * indices, like the wave's lanes, count only the threads that are there. */
static bool
lower_partial_groups(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct lower_state *st = data;
   const bool index = in->intrinsic == nir_intrinsic_load_local_invocation_index;
   if (!index && in->intrinsic != nir_intrinsic_load_workgroup_size)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   const uint16_t *full = b->shader->info.workgroup_size;
   nir_def *id = nir_load_workgroup_id(b), *grid = load_grid(b, st), *size[3], *res;
   for (unsigned i = 0; i < 3; i++) {
      nir_def *left = nir_isub(b, nir_channel(b, grid, i), nir_imul_imm(b, nir_channel(b, id, i), full[i]));
      size[i] = full[i] == 1 ? nir_imm_int(b, 1) : nir_umin(b, left, nir_imm_int(b, full[i]));
   }
   if (index) {
      nir_def *local = nir_load_local_invocation_id(b);
      res = nir_channel(b, local, 0);
      if (full[1] > 1 || full[2] > 1) {
         nir_def *row = nir_channel(b, local, 1);
         if (full[2] > 1)
            row = nir_iadd(b, row, nir_imul(b, nir_channel(b, local, 2), size[1]));
         res = nir_iadd(b, res, nir_imul(b, row, size[0]));
      }
   } else {
      res = nir_u2uN(b, nir_vec(b, size, 3), in->def.bit_size);
   }
   nir_def_replace(&in->def, res);
   return true;
}

/* ---- textures ---- */

/* A descriptor of the binding table: 8 dwords (texture) or 4 (sampler) */
static nir_def *
load_descriptor(nir_builder *b, struct lower_state *st, uint32_t offset, unsigned dwords)
{
   nir_def *table = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->table));
   return nir_load_global_constant(b, dwords, 32, nir_iadd_imm(b, table, offset), .align_mul = 16,
                                   .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
}

static nir_def *
texture_descriptor(nir_builder *b, struct lower_state *st, unsigned slot)
{
   if (slot >= PACO_TEXTURE_SLOTS || !(st->layout.texture_mask >> slot & 1)) {
      st->fail = "a texture that is not a kernel argument";
      return nir_imm_zero(b, 8, 32);
   }
   if (!is_amd()) /* the first dword of paco_nv_texture_entry */
      return argument(b, 1, 32, nir_imm_int(b, sizeof(struct paco_nv_args) + paco_texture_offset(&st->layout, slot)));
   return load_descriptor(b, st, paco_texture_offset(&st->layout, slot), 8);
}

/* backend_flags of a sample that ignores its sampler's filters */
#define SAMPLE_POINT 1u

static struct paco_sampler
inline_sampler(const struct mf_air_info *air, unsigned slot, bool point)
{
   struct paco_sampler s;
   paco_inline_sampler(air->inline_sampler_bits[slot - MF_AIR_INLINE_SAMPLER_BASE], &s);
   if (point) {
      s.mag_linear = s.min_linear = false;
      s.max_aniso = 1;
      s.mip = s.mip ? 1 : 0;
   }
   return s;
}

/* Nvidia and Intel: the place of a constexpr sampler's entry in the binding table */
static uint32_t
inline_sampler_offset(struct lower_state *st, const struct paco_sampler *s)
{
   struct paco_kernel *k = st->out;
   uint32_t header[8], i = 0;
   if (is_intel()) {
      memset(header, 0, sizeof(header));
      paco_xe_sampler_state(s, header);
   } else {
      paco_nv_sampler_header(s, header);
   }
   while (i < k->inline_samplers && memcmp(k->inline_sampler[i], header, sizeof(header)))
      i++;
   if (i == PACO_MAX_INLINE_SAMPLERS) {
      st->fail = "more than 32 samplers of its own";
      return 0;
   }
   if (i == k->inline_samplers)
      memcpy(k->inline_sampler[k->inline_samplers++], header, sizeof(header));
   return paco_table_bytes(&st->layout) + i * PACO_SAMPLER_BYTES;
}

static nir_def *
sampler_descriptor(nir_builder *b, struct lower_state *st, unsigned slot, bool point)
{
   if (slot >= MF_AIR_INLINE_SAMPLER_BASE &&
       slot - MF_AIR_INLINE_SAMPLER_BASE < st->air->inline_sampler_count) {
      const struct paco_sampler s = inline_sampler(st->air, slot, point);
      uint32_t d[4];
      if (!is_amd())
         return argument(b, 1, 32, nir_imm_int(b, sizeof(struct paco_nv_args) + inline_sampler_offset(st, &s)));
      paco_sampler_descriptor(&s, d);
      return nir_imm_ivec4(b, (int)d[0], (int)d[1], (int)d[2], (int)d[3]);
   }
   if (slot >= PACO_SAMPLER_SLOTS || !(st->layout.sampler_mask >> slot & 1)) {
      st->fail = "a sampler that is not a kernel argument";
      return nir_imm_zero(b, 4, 32);
   }
   if (!is_amd())
      return argument(b, 1, 32, nir_imm_int(b, sizeof(struct paco_nv_args) + paco_sampler_offset(&st->layout, slot)));
   return load_descriptor(b, st, paco_sampler_offset(&st->layout, slot), 4);
}

static bool
is_cube(const struct lower_state *st, unsigned slot)
{
   const unsigned d = slot < ARRAY_SIZE(st->air->texture_dim) ? st->air->texture_dim[slot] : 0;
   return d == MF_AIR_TEX_CUBE || d == MF_AIR_TEX_CUBE_ARRAY || d == MF_AIR_TEX_CUBE_DEPTH ||
          d == MF_AIR_TEX_CUBE_ARRAY_DEPTH;
}

static bool
note_image_stores(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b;
   struct lower_state *st = data;
   if (in->intrinsic == nir_intrinsic_image_store && nir_src_is_const(in->src[0]) &&
       nir_src_as_uint(in->src[0]) < PACO_TEXTURE_SLOTS)
      st->layout.texture_write_mask |= 1u << nir_src_as_uint(in->src[0]);
   return false;
}

/* A tex instruction about t's texture, with n sources */
static nir_tex_instr *
like_tex(nir_builder *b, const nir_tex_instr *t, nir_texop op, nir_alu_type type, unsigned n)
{
   nir_tex_instr *r = nir_tex_instr_create(b->shader, n);
   r->op = op;
   r->sampler_dim = t->sampler_dim;
   r->is_array = t->is_array;
   r->dest_type = type;
   r->texture_index = t->texture_index;
   r->sampler_index = t->sampler_index;
   return r;
}

static nir_def *
insert_tex(nir_builder *b, nir_tex_instr *t, unsigned components)
{
   nir_def_init(&t->instr, &t->def, components, 32);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

/* whether the bound texture has a format of the class */
static nir_def *
format_is(nir_builder *b, nir_def *desc, enum paco_format_class class)
{
   uint32_t f[32];
   const unsigned n = paco_format_fields(class, f);
   nir_def *have = nir_iand_imm(b, nir_channel(b, desc, is_amd() ? 1 : 2), paco_format_field_mask());
   nir_def *is = nir_imm_false(b);
   for (unsigned i = 0; i < n; i++)
      is = nir_ior(b, is, nir_ieq_imm(b, have, f[i]));
   return is;
}

/* filter::bicubic in a shader's own sampler. The cards don't have it, so read the 4x4 texels one by one and weigh them
 * as an M3 Max does: a Catmull-Rom spline over fractions in 1/256 steps, clamped to the format's range. 32-bit floats
 * and 1D, 3D and cube textures get the linear filter there as well. */
static bool
lower_bicubic(nir_builder *b, nir_tex_instr *t, void *data)
{
   const struct mf_air_info *air = data;
   if ((t->op != nir_texop_txl && t->op != nir_texop_tex) || t->sampler_dim != GLSL_SAMPLER_DIM_2D || t->is_shadow ||
       t->sampler_index < MF_AIR_INLINE_SAMPLER_BASE || nir_tex_instr_src_index(t, nir_tex_src_texture_handle) >= 0 ||
       t->sampler_index - MF_AIR_INLINE_SAMPLER_BASE >= air->inline_sampler_count ||
       !paco_inline_sampler_is_bicubic(air->inline_sampler_bits[t->sampler_index - MF_AIR_INLINE_SAMPLER_BASE]))
      return false;
   struct paco_sampler smp;
   paco_inline_sampler(air->inline_sampler_bits[t->sampler_index - MF_AIR_INLINE_SAMPLER_BASE], &smp);
   b->cursor = nir_before_instr(&t->instr);
   nir_def *coord = nir_get_tex_src(t, nir_tex_src_coord), *offset = nir_get_tex_src(t, nir_tex_src_offset);
   nir_def *lod = nir_get_tex_src(t, nir_tex_src_lod), *level = nir_imm_int(b, 0);
   if (smp.mip && lod) {
      nir_def *levels = insert_tex(b, like_tex(b, t, nir_texop_query_levels, nir_type_int32, 0), 1);
      lod = nir_fmin(b, nir_fmax(b, lod, nir_imm_float(b, smp.lod_min)), nir_imm_float(b, smp.lod_max));
      level = nir_iclamp(b, nir_f2i32(b, nir_fround_even(b, lod)), nir_imm_int(b, 0), nir_iadd_imm(b, levels, -1));
   }
   nir_tex_instr *q = like_tex(b, t, nir_texop_txs, nir_type_int32, 1);
   q->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, level);
   nir_def *size = nir_i2f32(b, nir_trim_vector(b, insert_tex(b, q, t->is_array ? 3 : 2), 2));
   nir_def *desc = insert_tex(b, like_tex(b, t, nir_texop_descriptor_amd, nir_type_uint32, 0), 8);
   nir_def *linear = format_is(b, desc, PACO_FORMAT_FLOAT32);

   nir_def *pos = nir_trim_vector(b, coord, 2);
   if (!smp.unnormalized)
      pos = nir_fmul(b, pos, size);
   pos = nir_fmul_imm(b, nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, nir_fadd_imm(b, pos, -0.5), 256.0), 0.5)), 1.0 / 256.0);
   nir_def *base = nir_ffloor(b, pos), *f = nir_fsub(b, pos, base);
   if (offset)
      base = nir_fadd(b, base, nir_i2f32(b, nir_trim_vector(b, offset, 2)));
   nir_def *f2 = nir_fmul(b, f, f), *f3 = nir_fmul(b, f2, f), *zero = nir_imm_float(b, 0.0f);
   nir_def *g = nir_fsub_imm(b, 1.0, f);
   nir_def *w[4] = {
      /* (-f^3 + 2f^2 - f) / 2, (3f^3 - 5f^2 + 2) / 2, (-3f^3 + 4f^2 + f) / 2, (f^3 - f^2) / 2 */
      nir_bcsel(b, linear, zero, nir_fmul_imm(b, nir_fmul(b, f, nir_fmul(b, g, g)), -0.5)),
      nir_bcsel(b, linear, g, nir_fadd_imm(b, nir_fsub(b, nir_fmul_imm(b, f3, 1.5), nir_fmul_imm(b, f2, 2.5)), 1.0)),
      nir_bcsel(b, linear, f, nir_fmul_imm(b, nir_fadd(b, nir_fsub(b, nir_fmul_imm(b, f2, 4.0), nir_fmul_imm(b, f3, 3.0)), f), 0.5)),
      nir_bcsel(b, linear, zero, nir_fmul_imm(b, nir_fmul(b, f2, g), -0.5)),
   };
   nir_def *sum = NULL;
   for (unsigned y = 0; y < 4; y++) {
      nir_def *row = NULL;
      for (unsigned x = 0; x < 4; x++) {
         nir_def *at = nir_fadd(b, base, nir_imm_vec2(b, x - 0.5f, y - 0.5f));
         if (!smp.unnormalized)
            at = nir_fdiv(b, at, size);
         if (t->is_array)
            at = nir_vec3(b, nir_channel(b, at, 0), nir_channel(b, at, 1), nir_channel(b, coord, 2));
         nir_tex_instr *s = like_tex(b, t, nir_texop_txl, nir_type_float32, 2);
         s->coord_components = at->num_components;
         s->backend_flags = SAMPLE_POINT;
         s->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, at);
         s->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_i2f32(b, level));
         nir_def *v = nir_fmul(b, insert_tex(b, s, 4), nir_channel(b, w[x], 0));
         row = row ? nir_fadd(b, row, v) : v;
      }
      row = nir_fmul(b, row, nir_channel(b, w[y], 1));
      sum = sum ? nir_fadd(b, sum, row) : row;
   }
   sum = nir_bcsel(b, format_is(b, desc, PACO_FORMAT_UNORM), nir_fsat(b, sum), sum);
   nir_def *one = nir_imm_float(b, 1.0f);
   sum = nir_bcsel(b, format_is(b, desc, PACO_FORMAT_SNORM), nir_fmax(b, nir_fmin(b, sum, one), nir_fneg(b, one)), sum);
   if (t->def.bit_size == 16)
      sum = nir_f2f16(b, sum);
   nir_def_replace(&t->def, nir_trim_vector(b, sum, t->def.num_components));
   return true;
}

/* Nvidia and Intel: which header or state an image access of a level takes. Those of the view's levels follow the one for
 * samplers, and the one at 0 is for nothing (paco_nv_texture_headers, paco_xe_texture_states). */
static nir_def *
image_header(nir_builder *b, struct lower_state *st, unsigned slot, nir_def *level)
{
   nir_def *first = texture_descriptor(b, st, slot);
   if (st->fail)
      return first;
   nir_def *levels = argument(b, 1, 32, nir_imm_int(b, sizeof(struct paco_nv_args) + paco_texture_offset(&st->layout, slot) + 4));
   level = nir_u2u32(b, level);
   nir_def *at = is_intel() ? nir_iadd(b, nir_iadd_imm(b, first, 64), nir_ishl_imm(b, level, 6)) : nir_iadd(b, nir_iadd_imm(b, first, 1), level);
   return nir_bcsel(b, nir_ult(b, level, levels), at, nir_imm_int(b, 0));
}

static nir_def *
widen(nir_builder *b, nir_def *v, nir_alu_type type)
{
   type = nir_alu_type_get_base_type(type);
   return v->bit_size == 32 ? v : type == nir_type_float ? nir_f2f32(b, v) : type == nir_type_int ? nir_i2i32(b, v) : nir_u2u32(b, v);
}

/* The card's instructions take and return 32-bit values only. */
static bool
widen_textures(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   nir_def *def = NULL;
   nir_alu_type type = nir_type_float;
   b->cursor = nir_before_instr(instr);
   if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
      if (in->intrinsic != nir_intrinsic_image_store && in->intrinsic != nir_intrinsic_image_load)
         return false;
      nir_src_rewrite(&in->src[1], widen(b, in->src[1].ssa, nir_type_uint));
      if (in->intrinsic == nir_intrinsic_image_store) {
         type = nir_intrinsic_src_type(in);
         nir_src_rewrite(&in->src[3], widen(b, in->src[3].ssa, type));
         nir_intrinsic_set_src_type(in, nir_alu_type_get_base_type(type) | 32);
         return true;
      }
      def = &in->def;
      type = nir_intrinsic_dest_type(in);
      nir_intrinsic_set_dest_type(in, nir_alu_type_get_base_type(type) | 32);
   } else if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *t = nir_instr_as_tex(instr);
      for (unsigned i = 0; i < t->num_srcs; i++)
         nir_src_rewrite(&t->src[i].src, widen(b, t->src[i].src.ssa, nir_tex_instr_src_type(t, i)));
      def = &t->def;
      type = t->dest_type;
      t->dest_type = nir_alu_type_get_base_type(type) | 32;
   } else {
      return false;
   }
   if (def->bit_size == 32)
      return true;
   const unsigned bits = def->bit_size;
   def->bit_size = 32;
   b->cursor = nir_after_instr(instr);
   nir_def *narrow = nir_alu_type_get_base_type(type) == nir_type_float ? nir_f2fN(b, def, bits) : nir_u2uN(b, def, bits);
   nir_def_rewrite_uses_after(def, narrow);
   return true;
}

/* Textures from memory (argument buffers) and samplers from a constant list. Threads can each pick another one, but AMD's
 * and Intel's instructions take one texture and sampler per wave: those become loops over the different ones. */
static bool
mark_handles(nir_builder *b, nir_tex_instr *t, void *data)
{
   (void)b;
   (void)data;
   t->texture_non_uniform = nir_tex_instr_src_index(t, nir_tex_src_texture_handle) >= 0;
   t->sampler_non_uniform = nir_tex_instr_src_index(t, nir_tex_src_sampler_handle) >= 0;
   return t->texture_non_uniform || t->sampler_non_uniform;
}

/* The descriptors behind the handles. A texture's is the address of its descriptor, or on Nvidia the place of its first
 * header, on Intel of its first state (the driver's side: gpuResourceID in metal/device.m); 0 is no texture. */
static bool
lower_handles(nir_builder *b, nir_tex_instr *t, void *data)
{
   struct lower_state *st = data;
   const int tex = nir_tex_instr_src_index(t, nir_tex_src_texture_handle), smp = nir_tex_instr_src_index(t, nir_tex_src_sampler_handle);
   if (tex < 0 && smp < 0)
      return false;
   b->cursor = nir_before_instr(&t->instr);
   uint32_t bicubic = 0;
   for (unsigned i = 0; i < st->air->inline_sampler_count; i++)
      bicubic |= (uint32_t)paco_inline_sampler_is_bicubic(st->air->inline_sampler_bits[i]) << i;
   if (smp >= 0 ? bicubic & st->air->listed_samplers
                : nir_tex_instr_need_sampler(t) && t->sampler_index >= MF_AIR_INLINE_SAMPLER_BASE &&
                     bicubic >> (t->sampler_index - MF_AIR_INLINE_SAMPLER_BASE) & 1)
      st->fail = "filter::bicubic with a texture from an argument buffer or a list of samplers";
   if (tex >= 0 && is_amd()) {
      uint32_t none[8];
      nir_def *handle = t->src[tex].src.ssa, *null[8];
      paco_null_texture_descriptor(none);
      for (unsigned i = 0; i < 8; i++)
         null[i] = nir_imm_int(b, (int)none[i]);
      nir_def *zeros = nir_vec(b, null, 8);
      nir_push_if(b, nir_ine_imm(b, handle, 0));
      nir_def *desc = nir_load_global_constant(b, 8, 32, handle, .align_mul = 32, .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
      nir_pop_if(b, NULL);
      desc = nir_if_phi(b, desc, zeros);
      nir_src_rewrite(&t->src[tex].src, desc);
   }
   if (smp >= 0) {
      nir_def *pick = t->src[smp].src.ssa, *desc = NULL;
      u_foreach_bit(i, st->air->listed_samplers) {
         nir_def *d = sampler_descriptor(b, st, MF_AIR_INLINE_SAMPLER_BASE + i, false);
         desc = desc ? nir_bcsel(b, nir_ieq_imm(b, pick, i), d, desc) : d;
      }
      nir_src_rewrite(&t->src[smp].src, desc);
   }
   return true;
}

static bool
lower_textures(nir_builder *b, nir_instr *instr, void *data)
{
   struct lower_state *st = data;
   if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
      if (in->intrinsic == nir_intrinsic_barrier) {
         /* air2nir's threadgroup barriers name buffers and threadgroup memory only */
         if (!(nir_intrinsic_memory_modes(in) & nir_var_mem_ssbo))
            return false;
         nir_intrinsic_set_memory_modes(in, nir_intrinsic_memory_modes(in) | nir_var_image);
         return true;
      }
      /* loads: air2nir's, of a texture the kernel also writes */
      if (in->intrinsic != nir_intrinsic_image_store && in->intrinsic != nir_intrinsic_image_load)
         return false;
      b->cursor = nir_before_instr(instr);
      if (!nir_src_is_const(in->src[0])) {
         st->fail = "a texture chosen at run time";
         return false;
      }
      const unsigned slot = nir_src_as_uint(in->src[0]);
      if (is_cube(st, slot))
         st->fail = "unfiltered access to a cube texture it writes";
      nir_def *desc = is_amd() ? texture_descriptor(b, st, slot)
                                   : image_header(b, st, slot, in->src[in->intrinsic == nir_intrinsic_image_store ? 4 : 3].ssa);
      nir_rewrite_image_intrinsic(in, is_intel() ? paco_intel_state(b, desc, false) : desc, nir_image_intrinsic_type_bindless);
      return true;
   }
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(instr);
   const unsigned slot = t->texture_index;
   b->cursor = nir_before_instr(instr);
   if (t->sampler_dim == GLSL_SAMPLER_DIM_MS)
      st->fail = "a multisample texture";
   const bool handle = nir_tex_instr_src_index(t, nir_tex_src_texture_handle) >= 0; /* lower_handles */
   if (t->op == nir_texop_txf && !handle && is_cube(st, slot))
      st->fail = "unfiltered reads of a cube texture"; /* those need a 2D array descriptor */
   if (!is_amd() && t->op == nir_texop_descriptor_amd) { /* lower_bicubic's: the entry of the binding table */
      nir_def *entry = texture_descriptor(b, st, slot);
      if (!st->fail)
         entry = argument(b, 4, 32, nir_imm_int(b, sizeof(struct paco_nv_args) + paco_texture_offset(&st->layout, slot)));
      nir_def_replace(&t->def, nir_pad_vector_imm_int(b, entry, 0, t->def.num_components));
      return true;
   }
   if (!handle)
      nir_tex_instr_add_src(t, nir_tex_src_texture_handle, texture_descriptor(b, st, slot));
   if (nir_tex_instr_need_sampler(t) && nir_tex_instr_src_index(t, nir_tex_src_sampler_handle) < 0)
      nir_tex_instr_add_src(t, nir_tex_src_sampler_handle, sampler_descriptor(b, st, t->sampler_index, t->backend_flags & SAMPLE_POINT));
   t->backend_flags = 0;
   t->texture_index = t->sampler_index = 0;
   for (unsigned i = 0; is_intel() && i < t->num_srcs; i++)
      if (t->src[i].src_type == nir_tex_src_texture_handle || t->src[i].src_type == nir_tex_src_sampler_handle)
         nir_src_rewrite(&t->src[i].src, paco_intel_state(b, t->src[i].src.ssa, t->src[i].src_type == nir_tex_src_sampler_handle));
   return true;
}

/* ac_nir_lower_resinfo's descriptor queries: the texture's descriptor itself */
static bool
lower_descriptor_query(nir_builder *b, nir_instr *instr, void *data)
{
   (void)b;
   (void)data;
   if (instr->type != nir_instr_type_tex || nir_instr_as_tex(instr)->op != nir_texop_descriptor_amd)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(instr);
   nir_def_replace(&t->def, nir_get_tex_src(t, nir_tex_src_texture_handle));
   return true;
}

/*
 * Metal SIMD-groups are 32 threads wide, and Metal code is written for that
 * (llama.cpp's kernels hard-code it). GCN runs 64-lane waves, so each wave
 * holds two SIMD-groups: lane l of a wave is lane l % 32 of SIMD-group
 * l / 32. Threadgroups are linear in waves (thread i is lane i % 64 of wave
 * i / 64), so the SIMD-group of thread i is i / 32, as Metal numbers them.
 * Every subgroup operation air2nir emits is rewritten here to stay inside its
 * own half of the wave; nir_lower_subgroups then lowers them for wave64.
 */
struct simd32_state {
   unsigned wg; /* threads per threadgroup */
};
static _Thread_local unsigned t_wave = 64; /* lanes per wave: 32 makes each SIMD-group a wave of its own (GFX10 on) */

static nir_def *
lane64(nir_builder *b)
{
   return nir_iand_imm(b, nir_load_local_invocation_index(b), 63);
}

/* bit i: lane i of this thread's 32-lane half has 'cond' (active lanes only) */
static nir_def *
ballot32(nir_builder *b, nir_def *cond)
{
   if (t_wave == 32)
      return nir_ballot(b, 1, 32, cond);
   nir_def *all = nir_ballot(b, 1, 64, cond);
   return nir_u2u32(b, nir_ushr(b, all, nir_iand_imm(b, lane64(b), 32)));
}

static nir_def *
first_lane32(nir_builder *b)
{
   return nir_find_lsb(b, ballot32(b, nir_imm_true(b)));
}

/* the value of 'v' in lane 'lane' (0..31) of this thread's SIMD-group */
static nir_def *
shuffle32(nir_builder *b, nir_def *v, nir_def *lane)
{
   nir_def *src = nir_iand_imm(b, lane, 31);
   if (t_wave == 64)
      src = nir_ior(b, src, nir_iand_imm(b, lane64(b), 32));
   return nir_shuffle(b, v, src);
}

/* Metal's simd_prefix_* over the active lanes: each lane takes in the result of the lane it points to, then points
 * to where that one pointed. Where all threads get, that is 1, 2, 4... lanes down; elsewhere (divergent) the lanes
 * between are skipped, since a shuffle from an inactive lane reads garbage. */
static nir_def *
scan32(nir_builder *b, nir_def *v, nir_op op, bool exclusive, bool divergent)
{
   nir_def *l = nir_iand_imm(b, lane64(b), 31);
   nir_def *ident = nir_build_imm(b, 1, v->bit_size, (nir_const_value[]){nir_alu_binop_identity(op, v->bit_size)});
   nir_def *x = v, *prev = NULL, *first = NULL;
   if (divergent) {
      nir_def *below = nir_iand(b, ballot32(b, nir_imm_true(b)),
                                nir_iadd_imm(b, nir_ishl(b, nir_imm_int(b, 1), l), -1));
      prev = nir_ufind_msb(b, below); /* -1: none */
      first = prev;
   }
   for (unsigned d = 1; d < 32; d *= 2) {
      nir_def *from = divergent ? prev : nir_iadd_imm(b, l, -(int)d);
      nir_def *ok = divergent ? nir_ige_imm(b, prev, 0) : nir_uge_imm(b, l, d);
      if (divergent)
         from = nir_bcsel(b, ok, from, l);
      nir_def *y = nir_bcsel(b, ok, shuffle32(b, x, from), ident);
      x = nir_build_alu2(b, op, x, y);
      if (divergent)
         prev = nir_bcsel(b, ok, shuffle32(b, prev, from), prev);
   }
   if (!exclusive)
      return x;
   nir_def *from = divergent ? first : nir_iadd_imm(b, l, -1);
   nir_def *ok = divergent ? nir_ige_imm(b, first, 0) : nir_uge_imm(b, l, 1);
   if (divergent)
      from = nir_bcsel(b, ok, from, l);
   return nir_bcsel(b, ok, shuffle32(b, x, from), ident);
}

/* MPS's convolutions store float4s 20 bytes apart in threadgroup memory and call them 16-byte aligned; GFX8's 64- and
 * 128-bit LDS instructions drop the low address bits. Only the element's own alignment is taken from the AIR;
 * nir_opt_load_store_update_alignments finds more where the offsets show it. */
static bool
distrust_shared_align(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_shared && in->intrinsic != nir_intrinsic_store_shared)
      return false;
   const unsigned bits = in->intrinsic == nir_intrinsic_store_shared ? in->src[0].ssa->bit_size : in->def.bit_size;
   if (nir_intrinsic_align_mul(in) <= bits / 8)
      return false;
   nir_intrinsic_set_align(in, bits / 8, 0);
   return true;
}

/* air.windfall_matmul16 (air2nir.c). GFX11's matrix instruction reads each 16 x 16 input, 16 values a lane, from lanes 0 to 15
 * for one half of the wave's results and from a copy in lanes 16 to 31 for the other. pick says which 16 lanes hold them:
 * bits 0-1 for a, 2-3 for b. nir_opt_cse keeps one copy for all products that need it. */
static bool
lower_wave_matmul(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_cmat_muladd_amd)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   const unsigned pick = nir_intrinsic_neg_hi_amd(in);
   for (unsigned i = 0; i < 2; i++) {
      const unsigned from = pick >> (2 * i) & 3;
      nir_def *half[16];
      for (unsigned j = 0; j < 8; j++) {
         nir_def *v = nir_pack_32_2x16(b, nir_channels(b, in->src[i].ssa, 3u << (2 * j)));
         if (from & 2)
            v = nir_rotate(b, v, nir_imm_int(b, 32), .cluster_size = 64);
         nir_def *x = nir_masked_swizzle_amd(b, v, .swizzle_mask = 0x1f | 16 << 10, .fetch_inactive = true);
         nir_def *low = nir_inverse_ballot_imm(b, 0xffff0000ffffull, 64);
         v = from & 1 ? nir_bcsel(b, low, x, v) : nir_bcsel(b, low, v, x);
         half[2 * j] = nir_unpack_32_2x16_split_x(b, v);
         half[2 * j + 1] = nir_unpack_32_2x16_split_y(b, v);
      }
      nir_src_rewrite(&in->src[i], nir_vec(b, half, 16));
   }
   nir_intrinsic_set_neg_hi_amd(in, 0);
   *(bool *)data = true;
   return true;
}

static bool
lower_simd32(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct simd32_state *st = data;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *res = NULL;
   switch (in->intrinsic) {
   case nir_intrinsic_load_subgroup_size:
      res = nir_imm_intN_t(b, 32, in->def.bit_size);
      break;
   case nir_intrinsic_load_subgroup_invocation:
      res = nir_iand_imm(b, nir_load_local_invocation_index(b), 31);
      break;
   case nir_intrinsic_load_subgroup_id:
      res = nir_ushr_imm(b, nir_load_local_invocation_index(b), 5);
      break;
   case nir_intrinsic_load_num_subgroups:
      if (st->wg <= 32) {
         res = nir_imm_int(b, 1);
      } else {
         nir_def *size = nir_load_workgroup_size(b); /* lower_partial_groups */
         nir_def *n = nir_imul(b, nir_imul(b, nir_channel(b, size, 0), nir_channel(b, size, 1)), nir_channel(b, size, 2));
         res = nir_ushr_imm(b, nir_iadd_imm(b, n, 31), 5);
      }
      break;
   case nir_intrinsic_reduce: {
      const unsigned cl = nir_intrinsic_cluster_size(in);
      if (t_wave == 32 || (cl && cl <= 32))
         return false;
      nir_intrinsic_set_cluster_size(in, 32);
      return true;
   }
   case nir_intrinsic_inclusive_scan:
   case nir_intrinsic_exclusive_scan: {
      if (t_wave == 32) /* the wave's own scan, over its active lanes */
         return false;
      nir_def *c[NIR_MAX_VEC_COMPONENTS];
      for (unsigned i = 0; i < in->def.num_components; i++)
         c[i] = scan32(b, nir_channel(b, in->src[0].ssa, i), nir_intrinsic_reduction_op(in),
                       in->intrinsic == nir_intrinsic_exclusive_scan,
                       in->instr.block->cf_node.parent->type != nir_cf_node_function);
      res = nir_vec(b, c, in->def.num_components);
      break;
   }
   case nir_intrinsic_shuffle:
      res = shuffle32(b, in->src[0].ssa, in->src[1].ssa);
      break;
   case nir_intrinsic_shuffle_xor:
      res = shuffle32(b, in->src[0].ssa, nir_ixor(b, nir_iand_imm(b, lane64(b), 31), in->src[1].ssa));
      break;
   case nir_intrinsic_shuffle_down:
   case nir_intrinsic_shuffle_up: {
      /* a source lane outside the SIMD-group: the thread keeps its own value */
      nir_def *l = nir_iand_imm(b, lane64(b), 31);
      nir_def *d = in->src[1].ssa;
      nir_def *t = in->intrinsic == nir_intrinsic_shuffle_down ? nir_iadd(b, l, d) : nir_isub(b, l, d);
      nir_def *ok = in->intrinsic == nir_intrinsic_shuffle_down ? nir_ult_imm(b, t, 32) : nir_uge(b, l, d);
      res = shuffle32(b, in->src[0].ssa, nir_bcsel(b, ok, t, l));
      break;
   }
   case nir_intrinsic_read_invocation:
      res = shuffle32(b, in->src[0].ssa, in->src[1].ssa);
      break;
   case nir_intrinsic_read_first_invocation:
      res = shuffle32(b, in->src[0].ssa, first_lane32(b));
      break;
   case nir_intrinsic_elect:
      res = nir_ieq(b, nir_iand_imm(b, lane64(b), 31), first_lane32(b));
      break;
   case nir_intrinsic_ballot:
      res = ballot32(b, in->src[0].ssa);
      if (in->def.bit_size != 32)
         res = nir_u2uN(b, res, in->def.bit_size);
      break;
   case nir_intrinsic_vote_any:
      res = nir_ine_imm(b, ballot32(b, in->src[0].ssa), 0);
      break;
   case nir_intrinsic_vote_all:
      res = nir_ieq(b, ballot32(b, in->src[0].ssa), ballot32(b, nir_imm_true(b)));
      break;
   default:
      return false;
   }
   nir_def_replace(&in->def, res);
   return true;
}

/* [[threadgroup(n)]] buffers: air2nir reads buffer n's offset in shared
 * memory from MF_AIR_TG_PARAM_OFF + 4n of MF_AIR_IB_PARAM_UBO. They are laid
 * out after the kernel's own threadgroup memory at the lengths this variant
 * is compiled for, so the offsets are constants. */
/* This thread's stack for ds_bvh_stack_push8_pop1_rtn, as RADV has it (radv_build_bvh_stack_rtn_addr): 32 threads' entries lie
 * between each other. The place in words, from bit 15 on; the bits below it say how full it is. */
static bool
place_ray_stacks(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_ray_tracing_stack_base_lvp)
      return false;
   const uint32_t *at = data;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *id = nir_load_local_invocation_index(b);
   nir_def *word = nir_iadd(b, nir_iand_imm(b, id, 31), nir_imul_imm(b, nir_ushr_imm(b, id, 5), 32 * MF_AIR_RAY_STACK_ENTRIES));
   nir_def_replace(&in->def, nir_ishl_imm(b, nir_iadd_imm(b, word, *at / 4), 15));
   return true;
}

struct tg_place {
   uint32_t off[MF_AIR_MAX_TG_BUFFERS];
   unsigned left;
};

static bool
place_tg_buffers(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct tg_place *tp = data;
   if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]) ||
       nir_src_as_uint(in->src[0]) != MF_AIR_IB_PARAM_UBO)
      return false;
   const uint64_t o = nir_src_is_const(in->src[1]) ? nir_src_as_uint(in->src[1]) : 0;
   if (in->def.bit_size != 32 || !nir_src_is_const(in->src[1]) || o < MF_AIR_TG_PARAM_OFF || (o - MF_AIR_TG_PARAM_OFF) % 4u ||
       o + 4u * in->def.num_components > MF_AIR_TG_PARAM_OFF + 4u * MF_AIR_MAX_TG_BUFFERS) {
      tp->left++;
      return false;
   }
   b->cursor = nir_before_instr(&in->instr);
   nir_def *c[4];
   for (unsigned i = 0; i < in->def.num_components; i++)
      c[i] = nir_imm_int(b, (int)tp->off[(o - MF_AIR_TG_PARAM_OFF) / 4u + i]);
   nir_def_replace(&in->def, nir_vec(b, c, in->def.num_components));
   return true;
}

/*
 * gfx-init sets SH_MEM_CONFIG.ALIGNMENT_MODE = UNALIGNED, so global loads of
 * any width work at any address. llama.cpp's quantized blocks read their
 * bytes one at a time (q[i], i = 0..15) from addresses NIR can't prove
 * aligned: merge them anyway, and give the merged load dword alignment so it
 * stays one flat_load_dwordx4 instead of 16 flat_load_ubyte with their own
 * 64-bit address math. Only loads (no SMEM: the fixup runs after
 * ac_nir_flag_smem_for_loads, which needs real alignment). MFCS_NO_UNALIGNED=1
 * turns it off.
 */
static _Thread_local bool t_unaligned_global;

static bool
paco_vectorize_cb(unsigned align_mul, unsigned align_offset, unsigned bit_size, unsigned num_components,
                  int64_t hole_size, nir_intrinsic_instr *low, nir_intrinsic_instr *high, void *data)
{
   if (t_unaligned_global && low->intrinsic == nir_intrinsic_load_global &&
       high->intrinsic == nir_intrinsic_load_global && bit_size < 32 && hole_size <= 0 &&
       nir_combined_align(align_mul, align_offset) < 4 && bit_size * num_components <= 128)
      return true;
   return ac_nir_mem_vectorize_callback(align_mul, align_offset, bit_size, num_components, hole_size, low, high,
                                        data);
}

/*
 * Private arrays are made of 32-bit words, so an access at byte offset x + 4 arrives as (x + 4) & ~3, in which neither the
 * vectorizer nor ACO sees the constant. This takes the constants out: (x & ~3) + 4, without the mask where x is known to
 * be a multiple of 4.
 */
static nir_def *
word_offset(nir_builder *b, nir_def *x, struct hash_table *lsb, int32_t *add)
{
   nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(x, 0));
   while (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_iadd) {
      nir_scalar l = nir_scalar_chase_alu_src(s, 0), r = nir_scalar_chase_alu_src(s, 1);
      if (nir_scalar_is_const(l)) {
         nir_scalar t = l;
         l = r;
         r = t;
      }
      if (!nir_scalar_is_const(r) || nir_scalar_as_uint(r) & 3)
         break;
      *add += (int32_t)nir_scalar_as_uint(r);
      s = nir_scalar_chase_movs(l);
   }
   nir_def *rest = nir_mov_scalar(b, s);
   if (nir_scalar_is_const(s) || nir_def_num_lsb_zero(lsb, s) >= 2)
      return rest;
   return nir_iand_imm(b, rest, ~3u);
}

static bool
scratch_offsets(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_scratch && in->intrinsic != nir_intrinsic_store_scratch)
      return false;
   nir_src *src = nir_get_io_offset_src(in);
   if (nir_src_is_const(*src))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   int32_t add = 0;
   nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(src->ssa, 0));
   for (bool more = true; more;) {
      more = false;
      if (!nir_scalar_is_alu(s))
         break;
      const nir_op op = nir_scalar_alu_op(s);
      if (op != nir_op_iadd && op != nir_op_iand && op != nir_op_ishl)
         break;
      nir_scalar l = nir_scalar_chase_alu_src(s, 0), r = nir_scalar_chase_alu_src(s, 1);
      if (op != nir_op_ishl && nir_scalar_is_const(l)) {
         nir_scalar t = l;
         l = r;
         r = t;
      }
      if (!nir_scalar_is_const(r))
         break;
      const uint32_t v = nir_scalar_as_uint(r);
      if (op == nir_op_iadd && !(v & 3)) {
         add += (int32_t)v;
      } else if (op == nir_op_iand && v == ~3u) {
         /* the mask comes back in word_offset, where it is needed */
      } else if (op == nir_op_ishl && v == 2 && nir_scalar_is_alu(l) && nir_scalar_alu_op(l) == nir_op_ushr &&
                 nir_scalar_is_const(nir_scalar_chase_alu_src(l, 1)) &&
                 nir_scalar_as_uint(nir_scalar_chase_alu_src(l, 1)) == 2) {
         l = nir_scalar_chase_alu_src(l, 0);
      } else {
         break;
      }
      s = l;
      more = true;
   }
   nir_def *rest = word_offset(b, nir_mov_scalar(b, s), data, &add);
   nir_def *off = add ? nir_iadd_imm(b, rest, add) : rest;
   /* GFX12 adds the instruction's offset as a signed number to one that may be negative, so ACO may always use it */
   if (add > 0 && g_info.gfx_level >= GFX12 && nir_def_is_alu(off))
      nir_def_as_alu(off)->no_unsigned_wrap = true;
   nir_src_rewrite(src, off);
   return true;
}

static bool
assume_dword_aligned(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)b;
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_global || intr->def.bit_size >= 32 ||
       (intr->def.bit_size * intr->def.num_components) % 32 || nir_intrinsic_align(intr) >= 4 ||
       (nir_intrinsic_access(intr) & ACCESS_SMEM_AMD))
      return false;
   nir_intrinsic_set_align(intr, 4, 0);
   return true;
}

/* GFX8's FLAT instructions have no room for a constant, so each load at x, x + 16, ... of a buffer needs a 64-bit addition of
 * its own, and they wait for threadgroup memory too. Buffer instructions add a 32-bit register and 12 bits themselves. This
 * takes them where the address is a scalar one, as a binding's is, plus a 32-bit offset. The size is left at 4 GiB. */
static bool
use_buffer_loads(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_global_amd || nir_intrinsic_access(intr) & ACCESS_SMEM_AMD)
      return false;
   nir_scalar at = nir_scalar_chase_movs(nir_get_scalar(intr->src[0].ssa, 0));
   if (!nir_def_is_intrinsic(at.def))
      return false;
   nir_intrinsic_instr *from = nir_def_as_intrinsic(at.def);
   if (from->intrinsic != nir_intrinsic_load_global_amd || !(nir_intrinsic_access(from) & ACCESS_SMEM_AMD))
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   uint32_t raw[4];
   ac_build_raw_buffer_descriptor(g_info.gfx_level, false, 0, UINT32_MAX, raw);
   nir_def *address = nir_mov_scalar(b, at);
   nir_def *desc = nir_vec4(b, nir_unpack_64_2x32_split_x(b, address), nir_iand_imm(b, nir_unpack_64_2x32_split_y(b, address), 0xffff),
                            nir_imm_int(b, raw[2]), nir_imm_int(b, raw[3]));
   nir_def *zero = nir_imm_int(b, 0);
   nir_def *res = nir_load_buffer_amd(b, intr->def.num_components, intr->def.bit_size, desc, intr->src[1].ssa, zero, zero,
                                      .base = nir_intrinsic_base(intr), .memory_modes = nir_var_mem_ssbo,
                                      .access = nir_intrinsic_access(intr), .align_mul = nir_intrinsic_align_mul(intr),
                                      .align_offset = nir_intrinsic_align_offset(intr));
   nir_def_replace(&intr->def, res);
   return true;
}

/* ACO loads a badly aligned vector in pieces and adds their offsets to the constant one in 32 bits: a constant of -1
 * (UINT32_MAX here, its upper half in the address) became 0 for the second byte, 4 GiB below the buffer. Constants
 * that close to 4 GiB go into the 64-bit address. */
static bool
keep_offsets_low(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   unsigned addr = 0;
   switch (intr->intrinsic) {
   case nir_intrinsic_store_global_amd:
      addr = 1;
      break;
   case nir_intrinsic_load_global_amd:
   case nir_intrinsic_global_atomic_amd:
   case nir_intrinsic_global_atomic_swap_amd:
      break;
   default:
      return false;
   }
   const uint32_t base = nir_intrinsic_base(intr);
   if (base <= UINT32_MAX - 256)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_src_rewrite(&intr->src[addr], nir_iadd_imm(b, intr->src[addr].ssa, base));
   nir_intrinsic_set_base(intr, 0);
   return true;
}

static void
optimize(nir_shader *s)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_lower_vars_to_ssa);
      NIR_PASS(progress, s, nir_opt_copy_prop);
      NIR_PASS(progress, s, nir_opt_remove_phis);
      NIR_PASS(progress, s, nir_opt_dce);
      NIR_PASS(progress, s, nir_opt_dead_cf);
      NIR_PASS(progress, s, nir_opt_cse);
      NIR_PASS(progress, s, nir_opt_peephole_select, &(nir_opt_peephole_select_options){.limit = 8});
      NIR_PASS(progress, s, nir_opt_algebraic);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_opt_if, nir_opt_if_optimize_phi_true_false);
      NIR_PASS(progress, s, nir_opt_loop);
      NIR_PASS(progress, s, nir_opt_undef);
   } while (progress);
}

void
paco_set_gfx(uint32_t gfx)
{
   g_gfx = gfx;
}

bool
paco_gpu_info(struct radeon_info *info)
{
   static const struct {
      uint32_t gfx;
      const char *name; /* same ISA: the table only lists a Polaris 10, a Vega 10, a Navi 10, a Navi 21, a Navi 31, a Navi 33 and a Navi 48 */
      enum radeon_family family;
   } k_chips[] = {
      {PACO_GFX8, "polaris10", CHIP_POLARIS11},
      {PACO_GFX9, "vega10", CHIP_VEGA10},
      {PACO_GFX10, "navi21", CHIP_NAVI22},
      {PACO_GFX10_1, "navi10", CHIP_NAVI14},
      {PACO_GFX11, "navi31", CHIP_NAVI32},
      {PACO_NAVI33, "navi33", CHIP_NAVI33},
      {PACO_GFX12, "gfx1201", CHIP_GFX1201},
   };
   unsigned chip = 0;
   while (chip < ARRAY_SIZE(k_chips) - 1 && k_chips[chip].gfx != g_gfx)
      chip++;
   const struct amdgpu_device *dev = NULL;
   for (int i = 0; i < num_amdgpu_devices; i++)
      if (!strcmp(amdgpu_devices[i].name, k_chips[chip].name))
         dev = &amdgpu_devices[i];
   if (!dev)
      return false;
   memset(info, 0, sizeof(*info));
   ac_fill_hw_ip_info(info, &dev->dev, AMD_IP_GFX, &dev->hw_ip_gfx);
   ac_fill_hw_ip_info(info, &dev->dev, AMD_IP_COMPUTE, &dev->hw_ip_compute);
   ac_identify_chip(info, &dev->dev);
   info->family = k_chips[chip].family;
   ac_fill_hw_info(info, &dev->dev);
   ac_fill_feature_info(info, &dev->dev);
   ac_fill_bug_info(info);
   ac_fill_compiler_info(info, &dev->dev, false);
   /* register, instance, value: what addrlib starts from (paco_texture.c). Linear layouts, the only ones used,
    * don't depend on the card's pipes and banks. */
   for (unsigned i = 0; i + 2 < ARRAY_SIZE(dev->mmr_regs); i += 3) {
      const uint32_t reg = dev->mmr_regs[i], v = dev->mmr_regs[i + 2];
      if (reg == 0x263e) /* GB_ADDR_CONFIG */
         info->gb_addr_config = v;
      else if (reg >= 0x2644 && reg < 0x2664) /* GB_TILE_MODE0-31 */
         info->si_tile_mode_array[reg - 0x2644] = v;
      else if (reg >= 0x2664 && reg < 0x2674) /* GB_MACROTILE_MODE0-15 */
         info->cik_macrotile_mode_array[reg - 0x2664] = v;
   }
   return true;
}

static void
aco_done(void **priv, const aco_callback_params *p)
{
   struct paco_kernel *k = (struct paco_kernel *)priv;
   if (k->disasm && p->disasm_size)
      fwrite(p->disasm_str, 1, p->disasm_size, stdout);
   const struct ac_shader_config *cfg = &p->config;
   struct paco_header *h = &k->h;
   h->code_dw = p->code_dw;
   h->num_sgprs = cfg->num_sgprs;
   h->num_vgprs = cfg->num_vgprs;
   h->scratch_bytes_per_wave = cfg->scratch_bytes_per_wave;
   h->lds_bytes = cfg->lds_size; /* ACO spills into threadgroup memory that is left */
   /* COMPUTE_PGM_RSRC1/2 (radv_postprocess_binary_config) */
   h->rsrc1 = ((cfg->num_vgprs - 1) / (t_wave == 32 ? 8 : 4)) | (cfg->float_mode & 0xff) << 12;
   if (g_info.gfx_level < GFX12)
      h->rsrc1 |= 1u << 21; /* DX10_CLAMP; another field on GFX12 */
   if (h->gfx >= PACO_GFX10) /* fixed SGPR count; CU mode (WGP_MODE 0) */
      h->rsrc1 |= (cfg->mem_ordered ? 1u : 0u) << 30;
   else
      h->rsrc1 |= ((cfg->num_sgprs - 1) / 8) << 6;
   /* counted in 512 bytes, allocated in 1024 from GFX10.3 on (ac_shader_encode_lds_size) */
   const uint32_t lds_granules = g_info.gfx_level >= GFX10_3 ? (h->lds_bytes + 1023) / 1024 * 2 : (h->lds_bytes + 511) / 512;
   h->rsrc2 = (h->scratch_bytes_per_wave ? 1u : 0u) | (h->user_sgprs & ~PACO_WAVE32) << 1 | 1u << 7 | 1u << 8 | 1u << 9 |
              2u << 11 /* TIDIG_COMP_CNT: x, y, z */ | lds_granules << 15;
   k->code = malloc(p->code_dw * 4u);
   if (k->code)
      memcpy(k->code, p->code, p->code_dw * 4u);
}

static bool
paco_init_locked(char *err, size_t errlen)
{
   static bool ready;
   if (ready)
      return true;
   glsl_type_singleton_init_or_ref();
   if (is_nvidia()) {
      if (!paco_nak_options()) {
         snprintf(err, errlen, "Mesa's compiler for Nvidia cards does not start");
         return false;
      }
   } else if (is_intel()) {
      if (!paco_intel_options()) {
         snprintf(err, errlen, "Mesa's compiler for Intel cards does not start");
         return false;
      }
   } else if (!paco_gpu_info(&g_info)) {
      snprintf(err, errlen, "Mesa has no description of this GPU");
      return false;
   } else {
      ac_nir_set_options(&g_info.compiler_info, false, &g_nir_options);
   }
   mf_air_keep_subgroup_ops(true); /* lower_simd32 */
   mf_air_keep_int64(true);         /* nir_lower_int64 / ACO */
   mf_air_image_loads(true);        /* lower_textures */
   mf_air_global_size(true);        /* lower_grid_size */
   mf_air_barrier_flags(!is_amd()); /* its barrier for buffers takes long */
   mf_air_constant_tables(true);         /* they go behind the code */
   mf_air_ray_tracing(is_nvidia() ? mf_air_rays : g_info.gfx_level >= GFX12 ? mf_air_rays_amd : NULL);
   /* Larger arrays go to scratch memory: paco_nak.c, pick_arrays. With 128 words as RDNA4's limit, Blender's shade_background
    * had five times the code and took 72 s to compile instead of 6, and was no faster. WINDFALL_PRIVATE_WORDS=n: another
    * limit; cards before RDNA4 had 1024 until scratch memory had run on an RX 580 and a Radeon Pro W5500. */
   const char *words = getenv("WINDFALL_PRIVATE_WORDS");
   mf_air_private_words(words && atoi(words) > 0 ? (unsigned)atoi(words) : is_nvidia() ? 8 : 32);
   mf_air_private_named_words(is_nvidia() ? 0 : 128);
   ready = true;
   return true;
}

/* Kernels compile in parallel, on the caller's threads */
static bool
paco_init(char *err, size_t errlen)
{
   static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   pthread_mutex_lock(&lock);
   const bool ok = paco_init_locked(err, errlen);
   pthread_mutex_unlock(&lock);
   return ok;
}

/* An Nvidia card stops at a vector that isn't aligned to its whole size. Shaders promise that alignment, but llama.cpp and
 * Apple's MPS read float4 from any multiple of 4, which Apple's and AMD's cards allow. So the promise isn't taken: a vector
 * is read whole only if the arithmetic of its offset says that it is a multiple, and the caller that its buffer is bound at
 * one of 16 bytes (paco_kernel.aligned). Otherwise only the element's own alignment counts.
 * An Intel card reads 32 bits from any multiple of 4, but leaves out an odd multiple of 2: there this is for smaller elements.
 * Kernels with _windfall in their name are written for this and keep their promises (metal/llama.cpp/nvidia.metal): their
 * vectors are read whole, which is faster. */
struct buffer_align {
   uint32_t aligned; /* buffers bound at a multiple of 16 bytes */
   uint32_t used;    /* those for which that matters */
   struct hash_table *lsb;
};

static bool
distrust_buffer_align(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)b;
   struct buffer_align *st = data;
   const bool store = in->intrinsic == nir_intrinsic_store_ssbo;
   const bool stores = store || in->intrinsic == nir_intrinsic_store_global;
   if (is_intel() && (stores || in->intrinsic == nir_intrinsic_load_global || in->intrinsic == nir_intrinsic_load_ssbo ||
                      in->intrinsic == nir_intrinsic_load_ubo) &&
       (stores ? in->src[0].ssa->bit_size : in->def.bit_size) >= 32)
      return false;
   if (in->intrinsic == nir_intrinsic_load_global || in->intrinsic == nir_intrinsic_store_global) {
      /* through an address from memory, of which nothing is known */
      nir_intrinsic_set_align(in, (in->intrinsic == nir_intrinsic_store_global ? in->src[0].ssa->bit_size : in->def.bit_size) / 8, 0);
      return true;
   }
   if (in->intrinsic != nir_intrinsic_load_ssbo && in->intrinsic != nir_intrinsic_load_ubo && !store)
      return false;
   const unsigned bytes = (store ? in->src[0].ssa->bit_size : in->def.bit_size) / 8;
   const nir_src slot = in->src[store];
   nir_scalar at = nir_get_scalar(in->src[store + 1].ssa, 0);
   unsigned mul = bytes, offset = 0;
   if (nir_src_is_const(slot) && nir_src_as_uint(slot) < 32 && (st->aligned & BITFIELD_BIT(nir_src_as_uint(slot)))) {
      uint64_t c = 0;
      at = nir_scalar_chase_movs(at);
      while (nir_scalar_is_alu(at) && nir_scalar_alu_op(at) == nir_op_iadd) {
         const nir_scalar l = nir_scalar_chase_alu_src(at, 0), r = nir_scalar_chase_alu_src(at, 1);
         if (!nir_scalar_is_const(l) && !nir_scalar_is_const(r))
            break;
         c += nir_scalar_as_uint(nir_scalar_is_const(r) ? r : l);
         at = nir_scalar_is_const(r) ? l : r;
      }
      const unsigned proven = 1u << MIN2(nir_def_num_lsb_zero(st->lsb, at), 4);
      if (proven > bytes) {
         mul = proven;
         offset = c % proven;
         st->used |= BITFIELD_BIT(nir_src_as_uint(slot));
      }
   }
   nir_intrinsic_set_align(in, mul, offset);
   return true;
}

static bool compile_nir(nir_shader *s, const char *kernel, const unsigned local[3], const uint32_t *tg_len,
                        const struct mf_air_info *air, bool print_nir, bool disasm, struct paco_kernel *out,
                        char *err, size_t errlen);

static bool
paco_compile_once(const void *air_bytes, size_t air_size, const char *kernel,
                  const struct mf_air_linked_function *linked, unsigned linked_count, const unsigned local[3],
                  const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                  size_t errlen)
{
   if (!paco_init(err, errlen))
      return false;
   const uint32_t aligned = out->aligned, constants = out->constants, wave = out->wave;
   const bool wide = out->wide;
   memset(out, 0, sizeof(*out));
   out->constants = constants;
   out->wave = wave;
   out->wide = wide;
   mf_air_wide_offsets(wide);
   struct mf_air_varyings varyings;
   struct mf_air_info air;
   memset(&varyings, 0, sizeof(varyings));
   memset(&air, 0, sizeof(air));
   nir_shader *s = mf_air_to_nir_linked(NULL, air_bytes, air_size, kernel, NULL, linked, linked_count, &varyings, &air, err,
                                        errlen);
   mf_air_wide_offsets(false);
   if (!s)
      return false;
   out->loads_addresses = air.loads_addresses;
   out->stores_addresses = air.stores_addresses;
   out->texture_handles = air.texture_handles;
   if (s->info.stage != MESA_SHADER_COMPUTE) {
      snprintf(err, errlen, "%s is not a kernel function", kernel);
      ralloc_free(s);
      return false;
   }
   if (air.imageblock_pixel_bytes || air.tile_rt_mask) {
      snprintf(err, errlen, "%s uses imageblocks, not supported yet", kernel);
      ralloc_free(s);
      return false;
   }
   if ((is_nvidia() || is_intel()) && !strstr(kernel, "_windfall")) { /* nor Windfall's own blits, which see to it */
      struct buffer_align st = {.aligned = aligned, .lsb = _mesa_pointer_hash_table_create(NULL)};
      NIR_PASS(_, s, nir_opt_copy_prop);
      NIR_PASS(_, s, nir_opt_constant_folding);
      NIR_PASS(_, s, nir_shader_intrinsics_pass, distrust_buffer_align, nir_metadata_all, &st);
      _mesa_hash_table_destroy(st.lsb, NULL);
      out->aligned = st.used;
   }
   return compile_nir(s, kernel, local, tg_len, &air, print_nir, disasm, out, err, errlen);
}

/* Samples, reads and writes of textures through the binding table. False with a reason in err; frees s then. */
static bool
lower_texture_access(nir_shader *s, struct lower_state *st, const char *kernel, char *err, size_t errlen)
{
   /* what the image instructions of GFX8 lack, as RADV lowers it */
   NIR_PASS(_, s, nir_lower_tex,
            &(nir_lower_tex_options){
               .lower_txp = ~0u,
               .lower_txf_offset = true,
               .lower_tg4_offsets = true,
               .lower_txs_cube_array = is_amd(), /* it counts cubes, not faces */
               .lower_lod_zero_width = true,
               .lower_invalid_implicit_lod = true,
            });
   NIR_PASS(_, s, nir_shader_tex_pass, lower_bicubic, nir_metadata_control_flow, (void *)st->air);
   if (!is_amd())
      NIR_PASS(_, s, nir_shader_instructions_pass, widen_textures, nir_metadata_control_flow, NULL);
   if (st->air->texture_handles || st->air->listed_samplers) {
      if (!is_nvidia() && nir_shader_tex_pass(s, mark_handles, nir_metadata_all, NULL))
         NIR_PASS(_, s, nir_lower_non_uniform_access,
                  &(nir_lower_non_uniform_access_options){
                     .types = nir_lower_non_uniform_texture_access | nir_lower_non_uniform_texture_query,
                  });
      NIR_PASS(_, s, nir_shader_tex_pass, lower_handles, nir_metadata_none, st);
   }
   NIR_PASS(_, s, nir_shader_intrinsics_pass, note_image_stores, nir_metadata_all, st);
   NIR_PASS(_, s, nir_shader_instructions_pass, lower_textures, nir_metadata_control_flow, st);
   s->info.num_textures = s->info.num_images = 0; /* no binding table of Mesa's */
   if (!st->fail)
      return true;
   snprintf(err, errlen, "%s uses %s, not supported yet", kernel, st->fail);
   ralloc_free(s);
   return false;
}

/* The rest for an Nvidia or Intel card: compile_nir's lowering of buffers and grids, then paco_nak.c or paco_intel.c. Frees s. */
static bool
compile_other(nir_shader *s, const char *kernel, const unsigned local[3], const struct mf_air_info *air, bool print_nir,
               bool disasm, struct paco_kernel *out, char *err, size_t errlen)
{
   struct lower_state st = {
      .air = air,
      .layout = {.buffer_mask = air->buffer_mask, .texture_mask = air->texture_mask,
                 .sampler_mask = air->sampler_mask & BITFIELD_MASK(PACO_SAMPLER_SLOTS)},
      .out = out,
   };
   if ((air->texture_mask || air->texture_handles) && !lower_texture_access(s, &st, kernel, err, errlen))
      return false;
   find_write_ends(s, local, out);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_buffers, nir_metadata_control_flow, &st);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_grid_size, nir_metadata_control_flow, &st);
   paco_lower_simd(s);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_partial_groups, nir_metadata_control_flow, &st);
   out->h = (struct paco_header){
      .magic = PACO_MAGIC,
      .version = PACO_VERSION,
      .gfx = g_gfx,
      .local = {local[0], local[1], local[2]},
      .buffer_mask = air->buffer_mask,
      .write_mask = st.written,
      .lds_bytes = s->info.shared_size,
      .texture_mask = st.layout.texture_mask,
      .texture_write_mask = st.layout.texture_write_mask,
      .sampler_mask = st.layout.sampler_mask,
   };
   return (is_intel() ? paco_intel_compile : paco_nak_compile)(s, kernel, print_nir, disasm, out, err, errlen);
}

static bool
find_waiting_source(nir_src *src, void *source)
{
   nir_instr *instr = nir_def_instr(src->ssa);
   if (instr->type != nir_instr_type_alu || !instr->pass_flags)
      return true;
   *(nir_instr **)source = instr;
   return false;
}

/* Moves every calculation down to its first use in the block. Kernels that work out many values long before they use
 * them (tinygrad's unpacked weights) otherwise hold them all in registers. */
static _Thread_local bool t_sink;
static _Thread_local bool t_spills; /* the kernel is known to spill to scratch memory */
static void
sink_to_first_use(nir_function_impl *impl)
{
   nir_foreach_block(block, impl) {
      unsigned n = 0;
      nir_foreach_instr(instr, block) { /* pass_flags: 1 for what can wait for a user in this block */
         instr->pass_flags = instr->type == nir_instr_type_alu && !nir_def_is_unused(&nir_instr_as_alu(instr)->def);
         if (instr->pass_flags) {
            nir_foreach_use_including_if(use, &nir_instr_as_alu(instr)->def) {
               if (nir_src_is_if(use) || nir_src_use_instr(use)->block != block ||
                   nir_src_use_instr(use)->type == nir_instr_type_phi)
                  instr->pass_flags = 0;
            }
         }
         n++;
      }
      nir_instr **stack = malloc((n + 1) * sizeof *stack);
      nir_foreach_instr_safe(instr, block) {
         if (instr->pass_flags || instr->type == nir_instr_type_phi)
            continue;
         stack[0] = instr;
         for (unsigned depth = 1; depth;) { /* what instr needs goes right before it, each value after its own sources */
            nir_instr *top = stack[depth - 1], *source = NULL;
            nir_foreach_src(top, find_waiting_source, &source);
            if (source) {
               stack[depth++] = source;
               continue;
            }
            if (top != instr) {
               nir_instr_move(nir_before_instr(instr), top);
               top->pass_flags = 0;
            }
            depth--;
         }
      }
      free(stack);
   }
   nir_progress(true, impl, nir_metadata_control_flow);
}

/* The back end: a compute shader in NIR to machine code. Frees s. */
/* A private array that is indexed at run time goes to scratch memory. In registers it takes a choice between all its
 * elements for every access, which is only worth it for smaller ones (mf_air_private_words has dealt with those). */
static void
pick_arrays(struct util_dynarray *vars, void *data)
{
   (void)data;
   util_dynarray_foreach(vars, nir_variable *, v)
      (*v)->data.pass_flags = true;
}

static unsigned
setting(const char *name, unsigned otherwise)
{
   const char *e = getenv(name);
   return e ? strtoul(e, NULL, 0) : otherwise;
}

/* On by default where they have run: RDNA4 and Polaris, where PASS_ATOMICS makes Blender 5% faster on an RX 580.
 * WINDFALL_PASSES=bits for another choice. */
enum {
   PASS_SCRATCH = 1, /* merge neighboring accesses to private arrays in scratch memory */
   PASS_ATOMICS = 2, /* one atomic operation per wave where all its threads go to the same address */
};
static unsigned
pick_passes(void)
{
   return !is_amd() ? 0 : setting("WINDFALL_PASSES", g_info.gfx_level >= GFX12 || g_info.gfx_level == GFX8 ? PASS_SCRATCH | PASS_ATOMICS : 0);
}

/* Lanes per wave. Metal's SIMD-groups have 32, and with 32 lanes fewer wait for others that took another way.
 * WINDFALL_WAVE=64 for comparisons, 32 to try it on RDNA1 to 3. Kernels with matrix instructions are written for 64. */
static unsigned
pick_wave(nir_shader *s, unsigned asked)
{
   if (!is_amd() || g_info.gfx_level < GFX10 || (asked ? asked : setting("WINDFALL_WAVE", g_info.gfx_level >= GFX12 ? 32 : 64)) != 32)
      return 64;
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_cmat_muladd_amd)
               return 64;
      }
   }
   return 32;
}

/* WINDFALL_STATS=1: what a kernel is made of, to find out which ones want waves of 32. By how many loops it is in: 0, 1, 2 or more. */
struct stats {
   unsigned alu[3], apart[3], half[3], tex[3], buffer[3], group[3], scratch[3], atomic[3], ifs[3], loops, loops_apart;
};
static void
count(struct exec_list *list, unsigned depth, struct stats *st)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      const unsigned d = MIN2(depth, 2);
      if (node->type == nir_cf_node_if) {
         nir_if *i = nir_cf_node_as_if(node);
         st->ifs[d] += nir_src_is_divergent(&i->condition);
         count(&i->then_list, depth, st);
         count(&i->else_list, depth, st);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *l = nir_cf_node_as_loop(node);
         st->loops++;
         st->loops_apart += nir_loop_is_divergent(l);
         count(&l->body, depth + 1, st);
      } else if (node->type == nir_cf_node_block) {
         nir_foreach_instr(instr, nir_cf_node_as_block(node)) {
            if (instr->type == nir_instr_type_alu) {
               nir_def *def = &nir_instr_as_alu(instr)->def;
               st->alu[d]++;
               st->apart[d] += def->divergent;
               st->half[d] += def->bit_size == 16;
            } else if (instr->type == nir_instr_type_tex) {
               st->tex[d]++;
            } else if (instr->type == nir_instr_type_intrinsic) {
               const char *name = nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
               if (strstr(name, "atomic")) st->atomic[d]++;
               else if (strstr(name, "image")) st->tex[d]++;
               else if (strstr(name, "global") || strstr(name, "smem")) st->buffer[d]++;
               else if (strstr(name, "shared")) st->group[d]++;
               else if (strstr(name, "scratch")) st->scratch[d]++;
            }
         }
      }
   }
}

static bool
compile_nir(nir_shader *s, const char *kernel, const unsigned local[3], const uint32_t *tg_len,
            const struct mf_air_info *airp, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
            size_t errlen)
{
   const struct mf_air_info air = *airp;
   s->info.workgroup_size[0] = local[0];
   s->info.workgroup_size[1] = local[1];
   s->info.workgroup_size[2] = local[2];
   s->info.workgroup_size_variable = false;

   t_wave = pick_wave(s, out->wave);
   bool scratch = false;
   if (is_amd()) {
      NIR_PASS(_, s, nir_lower_vars_to_scratch_global, glsl_get_natural_size_align_bytes, pick_arrays, NULL);
      out->private_bytes = align(align(s->scratch_size, 4) * t_wave, g_info.gfx_level >= GFX11 ? 256 : 1024);
      scratch = g_info.gfx_level < GFX11 && (t_spills || s->scratch_size); /* later cards know the address themselves */
   }

   struct ac_shader_args args;
   memset(&args, 0, sizeof(args));
   struct lower_state st = {
      .args = &args,
      .air = &air,
      .layout = {.buffer_mask = air.buffer_mask, .texture_mask = air.texture_mask,
                 .sampler_mask = air.sampler_mask & BITFIELD_MASK(PACO_SAMPLER_SLOTS)},
   };
   ac_add_arg(&args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &st.table);
   ac_add_arg(&args, AC_ARG_SGPR, 3, AC_ARG_VALUE, &args.num_work_groups);
   ac_add_arg(&args, AC_ARG_SGPR, 3, AC_ARG_VALUE, &st.grid);
   ac_add_arg(&args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &st.first_group);
   if (scratch)
      ac_add_arg(&args, AC_ARG_SGPR, 2, AC_ARG_CONST_ADDR, &args.ring_offsets); /* PACO_SCRATCH_SGPRS */
   for (int i = 0; i < 3; i++) {
      if (g_info.gfx_level >= GFX12)
         args.workgroup_ids[i].used = true; /* in ttmp9 and ttmp7 */
      else
         ac_add_arg(&args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args.workgroup_ids[i]);
   }
   if (scratch)
      ac_add_arg(&args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args.scratch_offset); /* the wave's part, from the hardware */
   if (g_info.compiler_info.local_invocation_ids_packed) {
      ac_add_arg(&args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &args.local_invocation_ids_packed);
   } else {
      ac_add_arg(&args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &args.local_invocation_id_x);
      ac_add_arg(&args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &args.local_invocation_id_y);
      ac_add_arg(&args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &args.local_invocation_id_z);
   }

   const unsigned wg = local[0] * local[1] * local[2];
   NIR_PASS(_, s, nir_lower_returns);
   /* Metal's mix() arrives as flrp, which ACO can't select on GFX8 */
   NIR_PASS(_, s, nir_lower_flrp, 16 | 32 | 64, false);
   NIR_PASS(_, s, nir_lower_vars_to_ssa);
   NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
   const unsigned passes = pick_passes();
   optimize(s);
   out->tg_mask = air.tg_buffer_mask;
   if (air.tg_buffer_mask) {
      struct tg_place tp = {0};
      uint32_t off = (s->info.shared_size + 15u) & ~15u;
      for (unsigned n = 0; n < MF_AIR_MAX_TG_BUFFERS; n++) {
         tp.off[n] = off;
         if (air.tg_buffer_mask & (1u << n)) {
            uint32_t len = tg_len ? tg_len[n] : 0;
            if (len < air.tg_buffer_size[n])
               len = air.tg_buffer_size[n];
            off += (len + 15u) & ~15u;
         }
      }
      s->info.shared_size = off;
      s->info.shared_memory_explicit_layout = true;
      NIR_PASS(_, s, nir_shader_intrinsics_pass, place_tg_buffers, nir_metadata_control_flow, &tp);
      if (tp.left) {
         snprintf(err, errlen, "%s: a threadgroup buffer offset was not resolved", kernel);
         ralloc_free(s);
         return false;
      }
   }
   if (g_info.gfx_level >= GFX12 && is_amd()) { /* the stacks for walks through acceleration structures come last */
      uint32_t at = (s->info.shared_size + 127u) & ~127u;
      bool rays = false;
      NIR_PASS(rays, s, nir_shader_intrinsics_pass, place_ray_stacks, nir_metadata_control_flow, &at);
      if (rays) {
         s->info.shared_size = at + align(wg, 32) * MF_AIR_RAY_STACK_ENTRIES * 4;
         s->info.shared_memory_explicit_layout = true;
      }
   }
   if (s->info.shared_size > 65536) {
      snprintf(err, errlen, "%s needs %u bytes of threadgroup memory; the GPU has 64 KiB", kernel,
               s->info.shared_size);
      ralloc_free(s);
      return false;
   }
   NIR_PASS(_, s, nir_shader_intrinsics_pass, distrust_shared_align, nir_metadata_all, NULL);
   bool matmul = false, warp_matmul = false, xe2_matmul = false;
   nir_foreach_function_impl(impl, s) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic) {
               warp_matmul |= nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_cmat_muladd_nv;
               xe2_matmul |= nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_dpas_intel;
            }
      }
   }
   if (warp_matmul && (!is_nvidia() || wg % 32)) {
      snprintf(err, errlen, is_nvidia() ? "%s uses matrix instructions, which need whole SIMD-groups of 32 threads"
                                        : "%s uses matrix instructions that only Nvidia cards have", kernel);
      ralloc_free(s);
      return false;
   }
   if (xe2_matmul && (!is_intel() || wg % 32)) {
      snprintf(err, errlen, is_intel() ? "%s uses matrix instructions, which need whole SIMD-groups of 32 threads"
                                       : "%s uses matrix instructions that only Intel cards have", kernel);
      ralloc_free(s);
      return false;
   }
   if (!is_amd()) {
      NIR_PASS(matmul, s, nir_shader_intrinsics_pass, lower_wave_matmul, nir_metadata_control_flow, &matmul);
      if (!matmul)
         return compile_other(s, kernel, local, &air, print_nir, disasm, out, err, errlen);
      snprintf(err, errlen, "%s uses matrix instructions that only GFX11 cards have here", kernel);
      ralloc_free(s);
      return false;
   }
   struct simd32_state ss = {.wg = wg};
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_simd32, nir_metadata_control_flow, &ss);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_wave_matmul, nir_metadata_control_flow, &matmul);
   if (matmul && (g_info.gfx_level != GFX11 || wg % 64)) {
      snprintf(err, errlen, g_info.gfx_level != GFX11 ? "%s uses matrix instructions that only GFX11 cards have here"
                                                      : "%s uses matrix instructions, which need whole waves of 64 threads", kernel);
      ralloc_free(s);
      return false;
   }
   const nir_lower_subgroups_options subgroups = {
      .subgroup_size = t_wave,
      .ballot_bit_size = t_wave,
      .ballot_components = 1,
      .lower_to_scalar = 1,
      .lower_subgroup_masks = 1,
      .lower_relative_shuffle = 1,
      .lower_shuffle_to_32bit = 1,
      .lower_vote_feq = 1,
      .lower_vote_ieq = 1,
      .lower_vote_bool_eq = 1,
      .lower_quad_broadcast_dynamic = 1,
      .lower_shuffle_to_swizzle_amd = 1,
      .lower_ballot_bit_count_to_mbcnt_amd = 1,
      .lower_boolean_reduce = 1,
      .lower_boolean_shuffle = true,
   };
   NIR_PASS(_, s, nir_lower_subgroups, &subgroups);
   if (g_info.gfx_level == GFX9 && (air.texture_mask || air.texture_handles || air.sampler_mask || air.listed_samplers)) {
      /* its descriptors and layouts are neither GFX8's nor GFX10's (paco_texture.c) */
      snprintf(err, errlen, "%s uses textures or samplers, not supported on GFX9 yet", kernel);
      ralloc_free(s);
      return false;
   }
   if (air.texture_mask || air.texture_handles) {
      if (!lower_texture_access(s, &st, kernel, err, errlen))
         return false;
      NIR_PASS(_, s, ac_nir_lower_tex_coords,
               &(ac_nir_lower_tex_coords_options){
                  .gfx_level = g_info.gfx_level,
                  .lower_array_layer_round_even = false, /* Metal's layers are integers */
               });
      NIR_PASS(_, s, ac_nir_lower_resinfo, g_info.gfx_level);
      NIR_PASS(_, s, nir_shader_instructions_pass, lower_descriptor_query, nir_metadata_control_flow, NULL);
   }
   find_write_ends(s, local, out);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_buffers, nir_metadata_control_flow, &st);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_grid_size, nir_metadata_control_flow, &st);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_partial_groups, nir_metadata_control_flow, &st);
   nir_lower_compute_system_values_options csv = {.lower_local_invocation_index = true};
   NIR_PASS(_, s, nir_lower_compute_system_values, &csv);
   NIR_PASS(_, s, nir_lower_system_values);
   if (g_info.gfx_level >= GFX12)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, add_first_group, nir_metadata_control_flow, &st);
   NIR_PASS(_, s, nir_lower_memory_model);
   optimize(s);
   if (passes & PASS_ATOMICS) { /* threads that add to one counter: once for the whole wave */
      bool atomics = false;
      NIR_PASS(atomics, s, nir_opt_uniform_atomics, false);
      if (atomics) {
         NIR_PASS(_, s, nir_opt_uniform_subgroup, &subgroups);
         NIR_PASS(_, s, nir_lower_subgroups, &subgroups);
         optimize(s);
      }
   }
   NIR_PASS(_, s, nir_opt_idiv_const, 8);
   NIR_PASS(_, s, nir_lower_idiv, &(nir_lower_idiv_options){.allow_fp16 = false});
   NIR_PASS(_, s, ac_nir_lower_intrinsics_to_args, &args,
            &(ac_nir_lower_intrinsics_to_args_options){
               .gfx_level = g_info.gfx_level,
               .hw_stage = AC_HW_COMPUTE_SHADER,
               .wave_size = t_wave,
               .workgroup_size = wg,
               /* s[2:4] hold the grid size itself (PACO ABI); without this
                * ACO reads it through s[2:3] as a pointer */
               .load_grid_size_from_user_sgpr = true,
            });
   optimize(s);
   /* a binding's address and the kernel's arguments don't change in a loop: without this, each round loads them and waits.
    * Only measured on Polaris */
   const bool licm = setting("WINDFALL_LICM", g_info.gfx_level == GFX8);
   if (licm) {
      NIR_PASS(_, s, nir_opt_licm, NULL);
      optimize(s);
   }
   /* wider memory accesses, as RADV does: adjacent loads and stores merge (dwordx4,
    * ds_read_b64/b128), with alignments derived from the offsets */
   const bool scratch_vec = passes & PASS_SCRATCH;
   if (scratch_vec) {
      struct hash_table *lsb = _mesa_pointer_hash_table_create(NULL);
      NIR_PASS(_, s, nir_shader_intrinsics_pass, scratch_offsets, nir_metadata_control_flow, lsb);
      _mesa_hash_table_destroy(lsb, NULL);
      NIR_PASS(_, s, nir_opt_copy_prop);
      NIR_PASS(_, s, nir_opt_dce);
      NIR_PASS(_, s, nir_opt_cse);
   }
   NIR_PASS(_, s, nir_opt_load_store_update_alignments);
   bool vec = false;
   t_unaligned_global = !getenv("MFCS_NO_UNALIGNED");
   NIR_PASS(vec, s, nir_opt_load_store_vectorize,
            &(nir_load_store_vectorize_options){
               .modes = nir_var_mem_ssbo | nir_var_mem_ubo | nir_var_mem_shared | nir_var_mem_global |
                        (scratch_vec ? nir_var_shader_temp : 0),
               .callback = paco_vectorize_cb,
               .cb_data = &(struct ac_nir_config){g_info.gfx_level, true},
               .robust_modes = 0,
               .bounds_checked_modes = nir_var_mem_ssbo | nir_var_mem_ubo | nir_var_mem_shared,
               .has_shared2_amd = false,
            });
   if (vec) {
      NIR_PASS(_, s, nir_opt_copy_prop);
      NIR_PASS(_, s, nir_opt_shrink_stores, true);
   }
   NIR_PASS(_, s, ac_nir_flag_smem_for_loads, g_info.gfx_level, false);
   if (t_unaligned_global)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, assume_dword_aligned, nir_metadata_all, NULL);
   NIR_PASS(_, s, ac_nir_lower_mem_access_bit_sizes, g_info.gfx_level, false);
   /* as RADV's late pass: pairs of LDS accesses become ds_read2/ds_write2 */
   NIR_PASS(_, s, nir_opt_load_store_vectorize,
            &(nir_load_store_vectorize_options){
               .modes = nir_var_mem_global | nir_var_mem_shared,
               .callback = ac_nir_mem_vectorize_callback,
               .cb_data = &(struct ac_nir_config){g_info.gfx_level, true},
               .robust_modes = 0,
               .bounds_checked_modes = nir_var_mem_ssbo | nir_var_mem_ubo | nir_var_mem_shared,
               .has_shared2_amd = true, /* ds_read2/ds_write2 */
            });
   NIR_PASS(_, s, ac_nir_lower_mem_access_bit_sizes, g_info.gfx_level, false);
   NIR_PASS(_, s, ac_nir_lower_global_access, g_info.gfx_level);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, keep_offsets_low, nir_metadata_control_flow, NULL);
   if (g_info.gfx_level == GFX8 && setting("WINDFALL_BUFFER_LOADS", 1)) {
      NIR_PASS(_, s, nir_shader_intrinsics_pass, use_buffer_loads, nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_opt_cse); /* one descriptor per binding, */
      if (licm)
         NIR_PASS(_, s, nir_opt_licm, NULL); /* made once */
   }
   NIR_PASS(_, s, nir_lower_int64);
   NIR_PASS(_, s, nir_normalize_sin_cos); /* ACO selects fsin/fcos_normalized_2_pi */
   if (ac_nir_might_lower_bit_size(s))
      NIR_PASS(_, s, nir_lower_bit_size, ac_nir_lower_bit_size_callback, &g_info.gfx_level);
   /* without MAD (GFX10.3), dot products become ffma_weak, which only optimize() turns into what ACO selects */
   if (!nir_prefers_fmad(s, 32))
      NIR_PASS(_, s, nir_lower_alu_width, ac_nir_opt_vectorize_cb, &g_info.gfx_level);
   optimize(s);
   /* the late rules turn what the driver options lower (ineg, isub, ...) into
    * instructions ACO selects (radv_optimize_nir_algebraic) */
   bool late;
   do {
      late = false;
      NIR_PASS(late, s, nir_opt_algebraic_late);
      if (late) {
         NIR_PASS(_, s, nir_opt_constant_folding);
         NIR_PASS(_, s, nir_opt_copy_prop);
         NIR_PASS(_, s, nir_opt_dce);
         NIR_PASS(_, s, nir_opt_cse);
      }
   } while (late);
   /* constant parts of threadgroup addresses go into the DS instructions' offset field: without this every access of an
    * unrolled loop kept an address register of its own */
   const nir_opt_offsets_options offsets = {
      .shared_max = UINT16_MAX,
      .shared_atomic_max = UINT16_MAX,
      .allow_offset_wrap_cb = ac_nir_allow_offset_wrap_cb,
      .cb_data = &g_info.gfx_level,
   };
   NIR_PASS(_, s, nir_opt_offsets, &offsets);
   NIR_PASS(_, s, nir_lower_alu_width, ac_nir_opt_vectorize_cb, &g_info.gfx_level);
   NIR_PASS(_, s, nir_lower_load_const_to_scalar);
   NIR_PASS(_, s, nir_opt_copy_prop);
   NIR_PASS(_, s, nir_opt_dce);
   if (t_sink)
      sink_to_first_use(nir_shader_get_entrypoint(s));
   nir_validate_shader(s, "windfall-aco");
   if (print_nir)
      nir_print_shader(s, stdout);

   out->disasm = disasm;
   struct paco_header *hdr = &out->h;
   *hdr = (struct paco_header){
      .magic = PACO_MAGIC,
      .version = PACO_VERSION,
      .gfx = g_gfx,
      .local = {local[0], local[1], local[2]},
      .user_sgprs = (PACO_USER_SGPRS + (scratch ? PACO_SCRATCH_SGPRS : 0)) | (t_wave == 32 ? PACO_WAVE32 : 0),
      .buffer_mask = air.buffer_mask,
      .write_mask = st.written,
      .lds_bytes = s->info.shared_size,
      .texture_mask = st.layout.texture_mask,
      .texture_write_mask = st.layout.texture_write_mask,
      .sampler_mask = st.layout.sampler_mask,
   };
   struct aco_compiler_options o = {
      .compiler_info = &g_info.compiler_info,
      .record_asm = disasm,
      .family = g_info.family,
      .gfx_level = g_info.gfx_level,
      .address32_hi = g_info.address32_hi,
      /* GFX12 only. In Cycles' shade_surface 6 lines were best: 4 and 8 are close, 16 push out code that is still needed. */
      .code_prefetch = setting("WINDFALL_CODE_PREFETCH", 6),
      /* Measured on RDNA4 only: shade_surface takes 829 ms of a render with room for 6 waves (240 registers), 845 with 7, 892 with 256
       * registers, and much more from 10 waves on. */
      .min_waves = setting("WINDFALL_MIN_WAVES", g_info.gfx_level >= GFX12 ? 6 : 0),
   };
   struct aco_shader_info si = {
      .hw_stage = AC_HW_COMPUTE_SHADER,
      .wave_size = t_wave,
      .workgroup_size = wg,
      .lds_size = s->info.shared_size,
   };
   struct stats st2 = {0};
   if (getenv("WINDFALL_STATS")) {
      nir_divergence_analysis(s);
      count(&nir_shader_get_entrypoint(s)->body, 0, &st2);
   }
   aco_compile_shader(&o, &si, 1, &s, &args, aco_done, (void **)out);
   ralloc_free(s);
   if (out->code && getenv("WINDFALL_STATS")) {
#define THREE(x) st2.x[0], st2.x[1], st2.x[2]
      fprintf(stderr, "[stats] %s %ux%ux%u wave %u vgprs %u dwords %u scratch %u private %u alu %u/%u/%u apart %u/%u/%u half %u/%u/%u tex %u/%u/%u "
              "buffer %u/%u/%u group %u/%u/%u scratches %u/%u/%u atomic %u/%u/%u ifs %u/%u/%u loops %u apart %u\n", kernel, local[0], local[1], local[2],
              t_wave, out->h.num_vgprs, out->h.code_dw, out->h.scratch_bytes_per_wave, out->private_bytes, THREE(alu), THREE(apart), THREE(half),
              THREE(tex), THREE(buffer), THREE(group), THREE(scratch), THREE(atomic), THREE(ifs), st2.loops, st2.loops_apart);
   }
   if (!out->code) {
      snprintf(err, errlen, "%s: ACO did not compile the kernel", kernel);
      return false;
   }
   return true;
}

/* Where byte x of a row is in one side's memory; row: from its first */
static nir_def *
plane_address(nir_builder *b, nir_def *side, nir_def *x, nir_def *row)
{
   nir_def *y = nir_iadd(b, nir_channel(b, side, 1), row), *tiling = nir_channel(b, side, 2);
   nir_def *y_log2 = nir_iand_imm(b, tiling, 0xff), *block_log2 = nir_iand_imm(b, nir_ushr_imm(b, tiling, 8), 0xff);
   nir_def *piece = nir_iand(b, nir_ushr_imm(b, y, 3), nir_iadd_imm(b, nir_ishl(b, nir_imm_int(b, 1), y_log2), -1));
   nir_def *at = nir_imul(b, nir_ushr(b, y, nir_iadd_imm(b, y_log2, 3)), nir_channel(b, side, 3));
   at = nir_iadd(b, at, nir_ishl(b, nir_ushr_imm(b, x, 6), block_log2));
   at = nir_iadd(b, at, nir_ishl_imm(b, piece, 9));
   nir_def *in = nir_ishl_imm(b, nir_iand_imm(b, x, 32), 3);
   in = nir_iadd(b, in, nir_ishl_imm(b, nir_iand_imm(b, x, 16), 2));
   in = nir_iadd(b, in, nir_ishl_imm(b, nir_iand_imm(b, y, 4), 5));
   in = nir_iadd(b, in, nir_ishl_imm(b, nir_iand_imm(b, y, 3), 4));
   in = nir_iadd(b, in, nir_iand_imm(b, x, 15));
   if (g_gfx == PACO_SM120) { /* the other two orders of paco_plane_offset */
      nir_def *order = nir_iand_imm(b, nir_ushr_imm(b, tiling, 17), 3);
      nir_def *two = nir_iadd(b, nir_ishl_imm(b, nir_iand_imm(b, x, 48), 3), nir_ishl_imm(b, nir_iand_imm(b, y, 7), 4));
      two = nir_iadd(b, two, nir_iand_imm(b, x, 15));
      nir_def *one = nir_iadd(b, nir_ishl_imm(b, nir_iand_imm(b, x, 56), 3), nir_ishl_imm(b, nir_iand_imm(b, y, 7), 3));
      one = nir_iadd(b, one, nir_iand_imm(b, x, 7));
      in = nir_bcsel(b, nir_ieq_imm(b, order, PACO_ORDER_1), one, nir_bcsel(b, nir_ieq_imm(b, order, PACO_ORDER_2), two, in));
   }
   at = nir_iadd(b, at, in);
   return nir_bcsel(b, nir_ine_imm(b, tiling, 0), at, x);
}

/* The first byte of a row: in memory that isn't tiled, x goes on from row to row */
static nir_def *
plane_row(nir_builder *b, nir_def *side, nir_def *row)
{
   nir_def *next = nir_imul(b, row, nir_channel(b, side, 3));
   return nir_iadd(b, nir_channel(b, side, 0), nir_bcsel(b, nir_ine_imm(b, nir_channel(b, side, 2), 0), nir_imm_int(b, 0), next));
}

/* Thread (i, r) writes the i-th word that row r touches: whole, or only the bytes that belong to the row. */
bool
paco_compile_plane_copy(const unsigned local[3], bool print_nir, bool disasm, struct paco_kernel *out, char *err, size_t errlen)
{
   if (!paco_init(err, errlen))
      return false;
   memset(out, 0, sizeof(*out));
   nir_builder builder = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(NULL), "copy_plane"), *b = &builder;
   nir_def *dst = nir_imm_int(b, 0), *src = nir_imm_int(b, 1), *params = nir_imm_int(b, 2);
   nir_def *p[3];
   for (unsigned i = 0; i < 3; i++)
      p[i] = nir_load_ubo(b, 4, 32, params, nir_imm_int(b, 16 * i), .align_mul = 16, .range = ~0u);
   nir_def *id = nir_load_global_invocation_id(b, 32), *row = nir_channel(b, id, 1);
   nir_def *from = plane_row(b, p[1], row), *to = nir_iadd(b, from, nir_channel(b, p[0], 0));
   nir_def *word = nir_iadd(b, nir_iand_imm(b, from, ~3ull), nir_ishl_imm(b, nir_channel(b, id, 0), 2));
   nir_def *inside = nir_iand(b, nir_ult(b, row, nir_channel(b, p[0], 1)),
                              nir_iand(b, nir_ult(b, nir_channel(b, id, 0), nir_channel(b, p[0], 2)), nir_ult(b, word, to)));
   nir_push_if(b, inside);
   {
      /* bytes [first, first + n) of the word come from the source's byte s on */
      nir_def *first = nir_imax(b, nir_isub(b, from, word), nir_imm_int(b, 0));
      nir_def *n = nir_isub(b, nir_umin(b, nir_isub(b, to, word), nir_imm_int(b, 4)), first);
      nir_def *s = nir_iadd(b, plane_row(b, p[2], row), nir_isub(b, nir_iadd(b, word, first), from));
      nir_def *low = nir_iand_imm(b, s, 3), *shift = nir_ishl_imm(b, low, 3), *at = nir_iand_imm(b, s, ~3ull);
      nir_def *v = nir_ushr(b, nir_load_ssbo(b, 1, 32, src, plane_address(b, p[2], at, row), .align_mul = 4), shift);
      nir_push_if(b, nir_ult(b, nir_imm_int(b, 4), nir_iadd(b, low, n)));
      nir_def *next = nir_load_ssbo(b, 1, 32, src, plane_address(b, p[2], nir_iadd_imm(b, at, 4), row), .align_mul = 4);
      nir_def *both = nir_ior(b, v, nir_ishl(b, next, nir_isub_imm(b, 32, shift)));
      nir_pop_if(b, NULL);
      v = nir_if_phi(b, both, v);
      nir_def *skip = nir_ishl_imm(b, first, 3), *where = plane_address(b, p[1], word, row);
      nir_push_if(b, nir_ieq_imm(b, n, 4));
      nir_store_ssbo(b, v, dst, where, .align_mul = 4);
      nir_push_else(b, NULL);
      nir_def *mask = nir_ishl(b, nir_iadd_imm(b, nir_ishl(b, nir_imm_int(b, 1), nir_ishl_imm(b, n, 3)), -1), skip);
      nir_ssbo_atomic(b, 32, dst, where, nir_inot(b, mask), .atomic_op = nir_atomic_op_iand);
      nir_ssbo_atomic(b, 32, dst, where, nir_iand(b, nir_ishl(b, v, skip), mask), .atomic_op = nir_atomic_op_ior);
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);
   const struct mf_air_info air = {.buffer_mask = 7};
   return compile_nir(b->shader, "copy_plane", local, NULL, &air, print_nir, disasm, out, err, errlen);
}

void
paco_kernel_free(struct paco_kernel *k)
{
   free(k->code);
   k->code = NULL;
}

/* paco_compile_once; again if the kernel turns out to need the address of scratch memory (GFX8 to 10) */
static bool
compile_way(const void *air_bytes, size_t air_size, const char *kernel, const struct mf_air_linked_function *linked,
            unsigned linked_count, const unsigned local[3], const uint32_t *tg_len, bool print_nir, bool disasm,
            struct paco_kernel *out, char *err, size_t errlen)
{
   const struct paco_kernel in = *out;
   if (!paco_compile_once(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir, disasm, out, err,
                          errlen))
      return false;
   if (!is_amd() || g_info.gfx_level >= GFX11 || !out->h.scratch_bytes_per_wave ||
       (out->h.user_sgprs & ~PACO_WAVE32) != PACO_USER_SGPRS)
      return true;
   paco_kernel_free(out);
   *out = in;
   t_spills = true;
   const bool ok = paco_compile_once(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir, disasm,
                                     out, err, errlen);
   t_spills = false;
   return ok;
}

/* A kernel that spills (scratch: slow) is compiled again in two other ways, and the
 * one with the least scratch wins: with simdgroup_matrix loops rolled, as unrolled ones keep every tile in registers,
 * and with every calculation next to its first use. Not a very large one: Blender's shading kernels have 350,000 to
 * 2,200,000 dwords and take minutes each time. */
#define MAX_DWORDS_AGAIN 200000u
static bool
compile_ways(const void *air_bytes, size_t air_size, const char *kernel, const struct mf_air_linked_function *linked,
             unsigned linked_count, const unsigned local[3], const uint32_t *tg_len, bool print_nir, bool disasm,
             struct paco_kernel *out, char *err, size_t errlen)
{
   const uint32_t aligned = out->aligned, constants = out->constants;
   if (!compile_way(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir, disasm, out, err,
                    errlen))
      return false;
   for (int way = 0; way < 2 && out->h.scratch_bytes_per_wave > out->private_bytes && out->h.code_dw < MAX_DWORDS_AGAIN; way++) {
      struct paco_kernel other = {.aligned = aligned, .constants = constants, .wide = out->wide, .wave = out->wave};
      mf_air_matrix_unroll(way != 0);
      t_sink = way == 1;
      const bool ok = compile_way(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir, disasm,
                                  &other, err, errlen);
      mf_air_matrix_unroll(true);
      t_sink = false;
      if (!ok)
         continue;
      if (other.h.scratch_bytes_per_wave < out->h.scratch_bytes_per_wave) {
         struct paco_kernel worse = *out;
         *out = other;
         other = worse;
      }
      paco_kernel_free(&other);
   }
   return true;   /* the caller reports what scratch is left */
}

/* RDNA4: small kernels mostly wait for memory, and waves of 64 let twice as many threads wait, as a processor has room for 16 waves
 * of either size. That takes few registers. Larger kernels, with more branches, run faster with waves of 32. Measured for the kernels
 * of Geekbench, llama.cpp and Blender: particles 2.5 times as fast with 64, Cycles' shade_surface 1.5 times with 32, and most others
 * within 10%. A threadgroup of 32 threads leaves half of a wave of 64 empty. */
enum { WAVE64_VGPRS = 48, WAVE64_DWORDS = 512 };
bool
paco_compile_linked(const void *air_bytes, size_t air_size, const char *kernel,
                    const struct mf_air_linked_function *linked, unsigned linked_count, const unsigned local[3],
                    const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                    size_t errlen)
{
   if (!paco_init(err, errlen)) /* for g_info */
      return false;
   const struct paco_kernel in = *out;
   const bool choose = is_amd() && g_info.gfx_level >= GFX12 && !in.wave && !getenv("WINDFALL_WAVE") && local[0] * local[1] * local[2] > 32;
   if (!compile_ways(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir && !choose, disasm && !choose, out, err,
                     errlen))
      return false;
   const bool wide = choose && (out->h.user_sgprs & PACO_WAVE32) && out->h.num_vgprs <= WAVE64_VGPRS && out->h.code_dw <= WAVE64_DWORDS;
   if (!wide && !(choose && (print_nir || disasm))) /* what is printed is only the kernel that will run */
      return true;
   paco_kernel_free(out);
   *out = in;
   out->wave = wide ? 64 : 0;
   const bool ok = compile_ways(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir, disasm, out, err, errlen);
   out->wave = in.wave;
   return ok;
}

bool
paco_compile(const void *air_bytes, size_t air_size, const char *kernel, const unsigned local[3],
             const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err, size_t errlen)
{
   return paco_compile_linked(air_bytes, air_size, kernel, NULL, 0, local, tg_len, print_nir, disasm, out, err,
                              errlen);
}
