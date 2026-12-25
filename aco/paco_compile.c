/*
 * paco_compile: compiles a Metal kernel for an AMD GPU (GFX8 and GFX10 to 12), for
 * windfall-aco and the WindfallMetal plug-in.
 *
 * AIR bitcode -> NIR with Pectin's air2nir (pectin's graphics/compiler), then Mesa's
 * ACO compiler, the same back end RADV uses.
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "paco_compile.h"

#include "air2nir.h"
#include "paco_texture.h"

#include "ac_gpu_info.h"
#include "ac_nir.h"
#include "ac_shader_args.h"
#include "aco_interface.h"
#include "amdgpu_devices.h"
#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "util/ralloc.h"

static nir_shader_compiler_options g_nir_options;
static struct radeon_info g_info;

/* air2nir asks the driver for its NIR options; this "driver" is ACO. */
const struct nir_shader_compiler_options *
mf_nir_options(struct mf_device *dev)
{
   (void)dev;
   return &g_nir_options;
}

struct lower_state {
   struct ac_shader_args *args;
   struct ac_arg table;
   struct ac_arg grid; /* grid size in threads */
   uint32_t written; /* slots stored to (all, if a slot index isn't constant) */
   struct paco_header layout; /* the slots used, for paco_texture_offset and paco_sampler_offset */
   const struct mf_air_info *air;
   const char *fail; /* a texture access that can't be translated */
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

/* VRAM address of the buffer bound at Metal slot 'index' */
static nir_def *
slot_entry(nir_builder *b, struct lower_state *st, nir_def *index, unsigned component)
{
   nir_def *table = nir_pack_64_2x32(b, ac_nir_load_arg(b, st->args, st->table));
   nir_def *entry = nir_iadd(b, table, nir_u2u64(b, nir_imul_imm(b, index, PACO_TABLE_ENTRY_BYTES)));
   if (component == 0)
      return nir_load_global_constant(b, 1, 64, entry, .align_mul = 8, .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
   return nir_load_global_constant(b, 1, 32, nir_iadd_imm(b, entry, 8), .align_mul = 8,
                                   .access = ACCESS_CAN_REORDER | ACCESS_NON_WRITEABLE);
}

/*
 * The address of byte 'offset' of the buffer at slot 'index'. Constant terms
 * of the 32-bit offset are added after the widening to 64 bits, so that
 * accesses at x, x + 4, x + 8, ... share one base and differ by a constant:
 * only then can nir_opt_load_store_vectorize merge them (u2u64(x + 4) is not
 * u2u64(x) + 4 as far as NIR knows, since the 32-bit add could wrap). Buffer
 * offsets stay far below 4 GiB, so splitting them changes nothing. Without
 * this, llama.cpp's float4 loads became one flat_load_dword each, with its
 * own 64-bit address arithmetic.
 */
static nir_def *
slot_address(nir_builder *b, struct lower_state *st, nir_def *index, nir_def *offset)
{
   nir_def *entry = slot_entry(b, st, index, 0);
   if (offset->bit_size != 32 || offset->num_components != 1)
      return nir_iadd(b, entry, nir_u2u64(b, offset));
   int64_t c = 0;
   nir_scalar x = nir_get_scalar(offset, 0);
   for (int depth = 0; depth < 8 && nir_scalar_is_alu(x) && nir_scalar_alu_op(x) == nir_op_iadd; depth++) {
      nir_scalar l = nir_scalar_chase_alu_src(x, 0), r = nir_scalar_chase_alu_src(x, 1);
      if (nir_scalar_is_const(r)) {
         c += (int32_t)nir_scalar_as_uint(r);
         x = l;
      } else if (nir_scalar_is_const(l)) {
         c += (int32_t)nir_scalar_as_uint(l);
         x = r;
      } else {
         break;
      }
   }
   if (nir_scalar_is_const(x)) {
      c += (int64_t)(uint32_t)nir_scalar_as_uint(x);
      return nir_iadd_imm(b, entry, c);
   }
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

static bool
lower_grid_size(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct lower_state *st = data;
   if (in->intrinsic != nir_intrinsic_load_global_size)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_u2uN(b, ac_nir_load_arg(b, st->args, st->grid), in->def.bit_size));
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
   nir_def *id = nir_load_workgroup_id(b), *grid = ac_nir_load_arg(b, st->args, st->grid), *size[3], *res;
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
   return load_descriptor(b, st, paco_texture_offset(&st->layout, slot), 8);
}

/* backend_flags of a sample that ignores its sampler's filters */
#define SAMPLE_POINT 1u

static void
inline_sampler_descriptor(const struct mf_air_info *air, unsigned slot, bool point, uint32_t d[4])
{
   struct paco_sampler s;
   paco_inline_sampler(air->inline_sampler_bits[slot - MF_AIR_INLINE_SAMPLER_BASE], &s);
   if (point) {
      s.mag_linear = s.min_linear = false;
      s.max_aniso = 1;
      s.mip = s.mip ? 1 : 0;
   }
   paco_sampler_descriptor(&s, d);
}

static nir_def *
sampler_descriptor(nir_builder *b, struct lower_state *st, unsigned slot, bool point)
{
   if (slot >= MF_AIR_INLINE_SAMPLER_BASE &&
       slot - MF_AIR_INLINE_SAMPLER_BASE < st->air->inline_sampler_count) {
      uint32_t d[4];
      inline_sampler_descriptor(st->air, slot, point, d);
      return nir_imm_ivec4(b, (int)d[0], (int)d[1], (int)d[2], (int)d[3]);
   }
   if (slot >= PACO_SAMPLER_SLOTS || !(st->layout.sampler_mask >> slot & 1)) {
      st->fail = "a sampler that is not a kernel argument";
      return nir_imm_zero(b, 4, 32);
   }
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
   nir_def *have = nir_iand_imm(b, nir_channel(b, desc, 1), paco_format_field_mask());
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
       t->sampler_index < MF_AIR_INLINE_SAMPLER_BASE ||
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
      nir_rewrite_image_intrinsic(in, texture_descriptor(b, st, slot), nir_image_intrinsic_type_bindless);
      return true;
   }
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(instr);
   const unsigned slot = t->texture_index;
   b->cursor = nir_before_instr(instr);
   if (t->sampler_dim == GLSL_SAMPLER_DIM_MS)
      st->fail = "a multisample texture";
   if (t->op == nir_texop_txf && is_cube(st, slot))
      st->fail = "unfiltered reads of a cube texture"; /* those need a 2D array descriptor */
   nir_tex_instr_add_src(t, nir_tex_src_texture_handle, texture_descriptor(b, st, slot));
   if (nir_tex_instr_need_sampler(t))
      nir_tex_instr_add_src(t, nir_tex_src_sampler_handle, sampler_descriptor(b, st, t->sampler_index, t->backend_flags & SAMPLE_POINT));
   t->backend_flags = 0;
   t->texture_index = t->sampler_index = 0;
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

static nir_def *
lane64(nir_builder *b)
{
   return nir_iand_imm(b, nir_load_local_invocation_index(b), 63);
}

/* bit i: lane i of this thread's 32-lane half has 'cond' (active lanes only) */
static nir_def *
ballot32(nir_builder *b, nir_def *cond)
{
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
   nir_def *src = nir_ior(b, nir_iand_imm(b, lane64(b), 32), nir_iand_imm(b, lane, 31));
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
      if (cl && cl <= 32)
         return false;
      nir_intrinsic_set_cluster_size(in, 32);
      return true;
   }
   case nir_intrinsic_inclusive_scan:
   case nir_intrinsic_exclusive_scan: {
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
static bool g_unaligned_global;

static bool
paco_vectorize_cb(unsigned align_mul, unsigned align_offset, unsigned bit_size, unsigned num_components,
                  int64_t hole_size, nir_intrinsic_instr *low, nir_intrinsic_instr *high, void *data)
{
   if (g_unaligned_global && low->intrinsic == nir_intrinsic_load_global &&
       high->intrinsic == nir_intrinsic_load_global && bit_size < 32 && hole_size <= 0 &&
       nir_combined_align(align_mul, align_offset) < 4 && bit_size * num_components <= 128)
      return true;
   return ac_nir_mem_vectorize_callback(align_mul, align_offset, bit_size, num_components, hole_size, low, high,
                                        data);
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

static uint32_t g_gfx = PACO_GFX8;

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
      const char *name; /* same ISA: the table only lists a Polaris 10, a Navi 21, a Navi 31 and a Navi 48 */
      enum radeon_family family;
   } k_chips[] = {
      {PACO_GFX8, "polaris10", CHIP_POLARIS11},
      {PACO_GFX10, "navi21", CHIP_NAVI22},
      {PACO_GFX11, "navi31", CHIP_NAVI32},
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
   /* COMPUTE_PGM_RSRC1/2 (radv_postprocess_binary_config) */
   h->rsrc1 = ((cfg->num_vgprs - 1) / 4) | (cfg->float_mode & 0xff) << 12;
   if (h->gfx < PACO_GFX12)
      h->rsrc1 |= 1u << 21; /* DX10_CLAMP; another field on GFX12 */
   if (h->gfx >= PACO_GFX10) /* fixed SGPR count; CU mode (WGP_MODE 0) */
      h->rsrc1 |= (cfg->mem_ordered ? 1u : 0u) << 30;
   else
      h->rsrc1 |= ((cfg->num_sgprs - 1) / 8) << 6;
   /* counted in 512 bytes, allocated in 1024 from GFX10.3 on (ac_shader_encode_lds_size) */
   const uint32_t lds_granules = h->gfx >= PACO_GFX10 ? (h->lds_bytes + 1023) / 1024 * 2 : (h->lds_bytes + 511) / 512;
   h->rsrc2 = (h->scratch_bytes_per_wave ? 1u : 0u) | PACO_USER_SGPRS << 1 | 1u << 7 | 1u << 8 | 1u << 9 |
              2u << 11 /* TIDIG_COMP_CNT: x, y, z */ | lds_granules << 15;
   k->code = malloc(p->code_dw * 4u);
   if (k->code)
      memcpy(k->code, p->code, p->code_dw * 4u);
}

static bool
paco_init(char *err, size_t errlen)
{
   static bool ready;
   if (ready)
      return true;
   glsl_type_singleton_init_or_ref();
   if (!paco_gpu_info(&g_info)) {
      snprintf(err, errlen, "Mesa has no description of this GPU");
      return false;
   }
   ac_nir_set_options(&g_info.compiler_info, false, &g_nir_options);
   mf_air_keep_subgroup_ops(true); /* lower_simd32 */
   mf_air_keep_int64(true);         /* nir_lower_int64 / ACO */
   mf_air_image_loads(true);        /* lower_textures */
   mf_air_global_size(true);        /* lower_grid_size */
   ready = true;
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
   memset(out, 0, sizeof(*out));
   struct mf_air_varyings varyings;
   struct mf_air_info air;
   memset(&varyings, 0, sizeof(varyings));
   memset(&air, 0, sizeof(air));
   nir_shader *s = mf_air_to_nir_linked(NULL, air_bytes, air_size, kernel, NULL, linked, linked_count, &varyings, &air, err,
                                        errlen);
   if (!s)
      return false;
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
   return compile_nir(s, kernel, local, tg_len, &air, print_nir, disasm, out, err, errlen);
}

/* The back end: a compute shader in NIR to gfx803 code. Frees s. */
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
   for (int i = 0; i < 3; i++) {
      if (g_info.gfx_level >= GFX12)
         args.workgroup_ids[i].used = true; /* in ttmp9 and ttmp7 */
      else
         ac_add_arg(&args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &args.workgroup_ids[i]);
   }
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
   if (s->info.shared_size > 65536) {
      snprintf(err, errlen, "%s needs %u bytes of threadgroup memory; the RX 460 has 64 KiB", kernel,
               s->info.shared_size);
      ralloc_free(s);
      return false;
   }
   NIR_PASS(_, s, nir_shader_intrinsics_pass, distrust_shared_align, nir_metadata_all, NULL);
   struct simd32_state ss = {.wg = wg};
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_simd32, nir_metadata_control_flow, &ss);
   NIR_PASS(_, s, nir_lower_subgroups,
            &(nir_lower_subgroups_options){
               .subgroup_size = 64,
               .ballot_bit_size = 64,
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
            });
   if (air.texture_mask) {
      /* what the image instructions of GFX8 lack, as RADV lowers it */
      NIR_PASS(_, s, nir_lower_tex,
               &(nir_lower_tex_options){
                  .lower_txp = ~0u,
                  .lower_txf_offset = true,
                  .lower_tg4_offsets = true,
                  .lower_txs_cube_array = true,
                  .lower_lod_zero_width = true,
                  .lower_invalid_implicit_lod = true,
               });
      NIR_PASS(_, s, nir_shader_tex_pass, lower_bicubic, nir_metadata_control_flow, (void *)&air);
      NIR_PASS(_, s, nir_shader_intrinsics_pass, note_image_stores, nir_metadata_all, &st);
      NIR_PASS(_, s, nir_shader_instructions_pass, lower_textures, nir_metadata_control_flow, &st);
      if (st.fail) {
         snprintf(err, errlen, "%s uses %s, not supported yet", kernel, st.fail);
         ralloc_free(s);
         return false;
      }
      NIR_PASS(_, s, ac_nir_lower_tex_coords,
               &(ac_nir_lower_tex_coords_options){
                  .gfx_level = g_info.gfx_level,
                  .lower_array_layer_round_even = false, /* Metal's layers are integers */
               });
      NIR_PASS(_, s, ac_nir_lower_resinfo, g_info.gfx_level);
      NIR_PASS(_, s, nir_shader_instructions_pass, lower_descriptor_query, nir_metadata_control_flow, NULL);
      s->info.num_textures = s->info.num_images = 0; /* no binding table of Mesa's */
   }
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_buffers, nir_metadata_control_flow, &st);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_grid_size, nir_metadata_control_flow, &st);
   NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_partial_groups, nir_metadata_control_flow, &st);
   nir_lower_compute_system_values_options csv = {.lower_local_invocation_index = true};
   NIR_PASS(_, s, nir_lower_compute_system_values, &csv);
   NIR_PASS(_, s, nir_lower_system_values);
   NIR_PASS(_, s, nir_lower_memory_model);
   optimize(s);
   NIR_PASS(_, s, nir_opt_idiv_const, 8);
   NIR_PASS(_, s, nir_lower_idiv, &(nir_lower_idiv_options){.allow_fp16 = false});
   NIR_PASS(_, s, ac_nir_lower_intrinsics_to_args, &args,
            &(ac_nir_lower_intrinsics_to_args_options){
               .gfx_level = g_info.gfx_level,
               .hw_stage = AC_HW_COMPUTE_SHADER,
               .wave_size = 64,
               .workgroup_size = wg,
               /* s[2:4] hold the grid size itself (PACO ABI); without this
                * ACO reads it through s[2:3] as a pointer */
               .load_grid_size_from_user_sgpr = true,
            });
   optimize(s);
   /* wider memory accesses, as RADV does: adjacent loads and stores merge (dwordx4,
    * ds_read_b64/b128), with alignments derived from the offsets */
   NIR_PASS(_, s, nir_opt_load_store_update_alignments);
   bool vec = false;
   g_unaligned_global = !getenv("MFCS_NO_UNALIGNED");
   NIR_PASS(vec, s, nir_opt_load_store_vectorize,
            &(nir_load_store_vectorize_options){
               .modes = nir_var_mem_ssbo | nir_var_mem_ubo | nir_var_mem_shared | nir_var_mem_global,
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
   if (g_unaligned_global)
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
      .user_sgprs = PACO_USER_SGPRS,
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
   };
   struct aco_shader_info si = {
      .hw_stage = AC_HW_COMPUTE_SHADER,
      .wave_size = 64,
      .workgroup_size = wg,
      .lds_size = s->info.shared_size,
   };
   aco_compile_shader(&o, &si, 1, &s, &args, aco_done, (void **)out);
   ralloc_free(s);
   if (!out->code) {
      snprintf(err, errlen, "%s: ACO did not compile the kernel", kernel);
      return false;
   }
   return true;
}

void
paco_kernel_free(struct paco_kernel *k)
{
   free(k->code);
   k->code = NULL;
}

/* Fully unrolled simdgroup_matrix loops keep every tile in registers; when that spills (scratch,
 * which the driver has no support for yet), compile the kernel again with the loops rolled. */
bool
paco_compile_linked(const void *air_bytes, size_t air_size, const char *kernel,
                    const struct mf_air_linked_function *linked, unsigned linked_count, const unsigned local[3],
                    const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err,
                    size_t errlen)
{
   if (!paco_compile_once(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir, disasm, out,
                          err, errlen))
      return false;
   if (!out->h.scratch_bytes_per_wave)
      return true;
   struct paco_kernel rolled;
   mf_air_matrix_unroll(false);
   const bool ok = paco_compile_once(air_bytes, air_size, kernel, linked, linked_count, local, tg_len, print_nir,
                                     disasm, &rolled, err, errlen);
   mf_air_matrix_unroll(true);
   if (!ok || rolled.h.scratch_bytes_per_wave >= out->h.scratch_bytes_per_wave) {
      if (ok)
         paco_kernel_free(&rolled);
      return true;   /* the first result stands (the caller reports its scratch) */
   }
   paco_kernel_free(out);
   *out = rolled;
   return true;
}

bool
paco_compile(const void *air_bytes, size_t air_size, const char *kernel, const unsigned local[3],
             const uint32_t *tg_len, bool print_nir, bool disasm, struct paco_kernel *out, char *err, size_t errlen)
{
   return paco_compile_linked(air_bytes, air_size, kernel, NULL, 0, local, tg_len, print_nir, disasm, out, err,
                              errlen);
}
