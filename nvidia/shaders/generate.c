// SPDX-License-Identifier: MIT
// Compiles the test shader for GA10x with NAK, Mesa's compiler for Nvidia cards, and prints it as a header.
// It is run by hand (generate.sh), the result is in the repository: nothing else here needs Mesa.
#include "compiler/nir/nir_builder.h"
#include "compiler/glsl_types.h"
#include "nak.h"
#include "nv_device_info.h"
#include <stdio.h>

// NAK wants these from its driver, for fragment shaders only.
const struct nak_constant_offset_info nak_const_offsets_base, nak_const_offsets_turing_graphics;

// for each i: out[i] = steps(in[i]) << 16 ^ workgroup, where steps counts the Collatz sequence down to 1.
// Neighbours take different numbers of rounds, so loops, branches and the workgroup's numbers all have to work.
static nir_shader *collatz(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "collatz");
    b.shader->info.workgroup_size[0] = 64;
    b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
    nir_variable *value = nir_local_variable_create(b.impl, glsl_uint_type(), "value");
    nir_variable *steps = nir_local_variable_create(b.impl, glsl_uint_type(), "steps");

    nir_def *group = nir_channel(&b, nir_load_workgroup_id(&b), 0);
    nir_def *i = nir_iadd(&b, nir_imul_imm(&b, group, 64), nir_channel(&b, nir_load_local_invocation_id(&b), 0));
    nir_def *at = nir_u2u64(&b, nir_imul_imm(&b, i, 4));
    nir_def *none = nir_imm_int(&b, 0);
    nir_def *in = nir_ldc_nv(&b, 1, 64, none, none, .align_mul = 8);
    nir_def *out = nir_ldc_nv(&b, 1, 64, none, nir_imm_int(&b, 8), .align_mul = 8);

    nir_store_var(&b, value, nir_load_global(&b, 1, 32, nir_iadd(&b, in, at), .align_mul = 4), 1);
    nir_store_var(&b, steps, none, 1);
    nir_push_loop(&b);
    {
        nir_def *v = nir_load_var(&b, value);
        nir_break_if(&b, nir_ult_imm(&b, v, 2));
        nir_push_if(&b, nir_test_mask(&b, v, 1));
        nir_store_var(&b, value, nir_iadd_imm(&b, nir_imul_imm(&b, v, 3), 1), 1);
        nir_push_else(&b, NULL);
        nir_store_var(&b, value, nir_ushr_imm(&b, v, 1), 1);
        nir_pop_if(&b, NULL);
        nir_store_var(&b, steps, nir_iadd_imm(&b, nir_load_var(&b, steps), 1), 1);
    }
    nir_pop_loop(&b, NULL);
    nir_store_global(&b, nir_ixor(&b, nir_ishl_imm(&b, nir_load_var(&b, steps), 16), group), nir_iadd(&b, out, at), .align_mul = 4);
    return b.shader;
}

static void words(const char *name, const uint32_t *w, uint32_t count) {
    printf("constexpr uint32_t %s[] = {", name);
    for (uint32_t i = 0; i < count; i++) printf("%s0x%08x,", i % 8 ? " " : "\n    ", w[i]);
    printf("\n};\n");
}

int main(int argc, char **argv) {
    glsl_type_singleton_init_or_ref();
    // An RTX 3060. The counts matter only for the limits, not for the code.
    struct nv_device_info dev = {.type = NV_DEVICE_TYPE_DIS, .device_id = 0x2503, .chipset = 0x176, .sm = 86,
                                 .gpc_count = 3, .tpc_count = 14, .mp_per_tpc = 2, .max_warps_per_mp = 16, .cls_compute = 0xc7c0,
                                 .sm_smem_sizes_kB = {0, 8, 16, 32, 64, 100}, .sm_smem_size_count = 6, .max_smem_per_wg_kB = 100};
    struct nak_compiler *nak = nak_compiler_create(&dev);
    nir_shader *nir = collatz(nak_nir_options(nak));
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    nak_preprocess_nir(nir, nak);
    struct nak_shader_bin *bin = nak_compile_shader(nir, argc > 1, nak, 0, NULL, NULL);
    if (argc > 1) {
        puts(bin->asm_str);
        return 0;
    }
    printf("// SPDX-License-Identifier: MIT\n// Made by generate.sh with NAK from Mesa. Do not edit.\n#pragma once\n#include <cstdint>\n\n"
           "namespace windfall::nvidia::collatz {\n\n");
    printf("constexpr uint32_t kRegisters = %u, kScratch = %u, kBarriers = %u, kLocalSize = %u;\n", bin->info.num_gprs,
           bin->info.slm_size, bin->info.num_control_barriers, bin->info.cs.local_size[0]);
    words("kCode", bin->code, bin->code_size / 4);
    // What Mesa hands the card to start it, for made-up addresses: gsp_sim.cpp compares ours with it.
    struct nak_qmd_info q = {.addr = 0x123456700, .global_size = {77, 1, 1}, .num_cbufs = 1, .cbufs = {{0, 0x100, 0x2345678900}}};
    uint32_t qmd[64] = {0};
    nak_fill_qmd(&dev, &bin->info, &q, qmd, sizeof qmd);
    words("kMesaQmd", qmd, 64);
    printf("\n} // namespace windfall::nvidia::collatz\n");
    return 0;
}
