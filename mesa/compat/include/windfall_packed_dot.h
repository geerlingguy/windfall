#pragma once
#include "compiler/nir/nir_builder.h"

// Recognize a reduction over two packed 32-bit words after Mesa has
// unrolled the loop and folded the extraction shifts. Each of the four
// products must have the same operands, lane alignment and signedness.
struct windfall_byte {
   nir_scalar word;
   unsigned index;
   bool sign;
};

static inline bool
windfall_alu(nir_scalar s, nir_op op)
{
   return nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == op;
}

static inline bool
windfall_constant(nir_scalar s, unsigned value)
{
   return nir_scalar_is_const(s) && nir_scalar_as_uint(s) == value;
}

static bool
windfall_extract(nir_scalar s, struct windfall_byte *out)
{
   if (s.def->bit_size != 32 || !nir_scalar_is_alu(s))
      return false;
   nir_scalar value = nir_scalar_chase_alu_src(s, 0);
   unsigned offset = 0;
   bool sign = windfall_alu(s, nir_op_ishr);
   if (sign || windfall_alu(s, nir_op_ushr)) {
      if (!windfall_constant(nir_scalar_chase_alu_src(s, 1), 24))
         return false;
      offset = 24;
      if (sign && windfall_alu(value, nir_op_ishl)) {
         nir_scalar shift = nir_scalar_chase_alu_src(value, 1);
         if (!nir_scalar_is_const(shift) || nir_scalar_as_uint(shift) > 24)
            return false;
         offset -= nir_scalar_as_uint(shift);
         value = nir_scalar_chase_alu_src(value, 0);
      }
   } else if (windfall_alu(s, nir_op_iand)) {
      nir_scalar mask = nir_scalar_chase_alu_src(s, 1);
      if (windfall_constant(value, 255))
         value = mask;
      else if (!windfall_constant(mask, 255))
         return false;
      if (windfall_alu(value, nir_op_ushr)) {
         nir_scalar shift = nir_scalar_chase_alu_src(value, 1);
         if (!nir_scalar_is_const(shift) || nir_scalar_as_uint(shift) > 24)
            return false;
         offset = nir_scalar_as_uint(shift);
         value = nir_scalar_chase_alu_src(value, 0);
      }
   } else {
      return false;
   }
   if (offset % 8 || value.def->bit_size != 32)
      return false;
   *out = (struct windfall_byte){value, offset / 8, sign};
   return true;
}

struct windfall_dot {
   struct windfall_byte a, b;
   unsigned lanes;
};

static inline bool
windfall_same_word(struct windfall_byte a, struct windfall_byte b)
{
   return a.sign == b.sign && nir_scalar_equal(a.word, b.word);
}

static bool
windfall_products(nir_scalar s, unsigned depth, struct windfall_dot *dot)
{
   if (s.def->bit_size != 32)
      return false;
   if (windfall_alu(s, nir_op_iadd))
      return depth < 3 &&
             windfall_products(nir_scalar_chase_alu_src(s, 0), depth + 1, dot) &&
             windfall_products(nir_scalar_chase_alu_src(s, 1), depth + 1, dot);
   if (!windfall_alu(s, nir_op_imul) && !windfall_alu(s, nir_op_umul24))
      return false;
   struct windfall_byte a, b;
   if (!windfall_extract(nir_scalar_chase_alu_src(s, 0), &a) ||
       !windfall_extract(nir_scalar_chase_alu_src(s, 1), &b) ||
       a.index != b.index || (dot->lanes & (1u << a.index)))
      return false;
   // An unsigned 24-bit multiply truncates a sign-extended operand.
   if (windfall_alu(s, nir_op_umul24) && (a.sign || b.sign))
      return false;
   if (!dot->lanes) {
      dot->a = a;
      dot->b = b;
   } else if (!(windfall_same_word(a, dot->a) && windfall_same_word(b, dot->b)) &&
              !(windfall_same_word(b, dot->a) && windfall_same_word(a, dot->b))) {
      return false;
   }
   dot->lanes |= 1u << a.index;
   return true;
}

static bool
windfall_fold_byte_dot(nir_builder *builder, nir_alu_instr *alu, void *data)
{
   (void)data;
   if (alu->op != nir_op_iadd || alu->def.num_components != 1)
      return false;
   struct windfall_dot dot = {0};
   if (!windfall_products((nir_scalar){&alu->def, 0}, 0, &dot) || dot.lanes != 15)
      return false;
   builder->cursor = nir_before_instr(&alu->instr);
   nir_def *a = nir_channel(builder, dot.a.word.def, dot.a.word.comp);
   nir_def *b = nir_channel(builder, dot.b.word.def, dot.b.word.comp);
   nir_def *zero = nir_imm_int(builder, 0);
   nir_def *sum;
   if (dot.a.sign != dot.b.sign)
      sum = nir_sudot_4x8_iadd(builder, dot.a.sign ? a : b, dot.a.sign ? b : a, zero);
   else if (dot.a.sign)
      sum = nir_sdot_4x8_iadd(builder, a, b, zero);
   else
      sum = nir_udot_4x8_uadd(builder, a, b, zero);
   nir_def_rewrite_uses(&alu->def, sum);
   return true;
}
