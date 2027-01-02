#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""For first.sh: the matrix kernels of metal/llama.cpp/nvidia.metal as C++ for clang, and what clang makes of them as AIR.
Usage: multiply.py source | multiply.py air <clang's.ll"""
import re
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
VECTORS = [("vector", "q4_K", 0, 1024, 576), ("streamq4", "q4_K", 0, 4096, 2304), ("streamq6", "q6_K", 0, 4096, 3360), ("streamq8", "q8_0", 0, 4096, 4352)]


def between(text, first, behind):
    return text[text.index(first):text.index(behind)]


def source():
    metal = (here / "../metal/llama.cpp/nvidia.metal").read_text()
    text = between(metal, "#define NV_EACH2", "// Weights and activations are rounded") + between(metal, "// The same for Intel", "// The types of 2 and 3 bits")
    text += between(metal, "// What a thread reads for 64 values", "// What the matrix unit wants from a thread")
    text, n = re.subn(r"__attribute__\(\(noinline\)\)\nfloat4 windfall_matmul8x16.*?\n}\n", "", text, flags=re.S)
    text, arrays = re.subn(r"\n    threadgroup (uint[24]? \w+\[)", r"\n    static threadgroup \1", text)
    assert n == 1 and arrays == 3
    # 1024 rows of q4_K times 512 of 1024 numbers: the result, the weights 2 MiB behind it, the numbers 3 MiB behind it. Every
    # layer of the grid does the same
    return f'''#include "{here}/metal_shim.hpp"
{text}
static constant ggml_metal_kargs_mul_mm args = {{.ne00 = 1024, .ne02 = 1, .nb01 = 576, .nb02 = 0, .nb03 = 0, .ne12 = 1, .nb10 = 4,
    .nb11 = 4096, .nb12 = 0, .nb13 = 0, .ne0 = 1024, .ne1 = 512, .r2 = 1, .r3 = 1}};
extern "C" void multiply(device char * b, uint3 g, uint t, uint s, uint l) {{
    g.z = 0;
    kernel_mul_mm_xmx<xmx_weights_q4_K>(args, b + (2 << 20), b + (3 << 20), b, g, t, s, l);
}}
{vectors(metal)}
'''


def vectors(metal):
    """Matrix times vector: first the same 1024 rows times the first 1024 numbers, then rows of 4096 weights from the second buffer, for the speed"""
    text = between(metal, "// Matrix times vector for", "constant short FC_nv_nsg") + between(metal, "template<typename row_t, int steps, bool wide>", "typedef decltype(kernel_mul_mv_windfall").replace("constant ggml_metal_kargs_mul_mv &", "const ggml_metal_kargs_mul_mv &").replace(" [[threadgroup(0)]]", "").replace("threadgroup float parts[", "static threadgroup float parts[").replace("threadgroup float pieces[", "static threadgroup float pieces[")
    text = "#define NV_MAX_NSG 16\nstatic constexpr bool FC_nv_split = false; static constexpr short FC_nv_nsg = 2, FC_nv_ne12 = 1, FC_nv_r2 = 1, FC_nv_r3 = 1;\n" + text
    for name, kind, steps, length, size in VECTORS:
        weights = "b + (2 << 20)" if name == "vector" else "w"
        # The third dimension is always 0, but the compiler doesn't know that, as it doesn't know llama.cpp's sizes
        text += f'''
extern "C" void {name}(device char * b, device char * w, uint3 g, uint t, uint s, uint l) {{
    const ggml_metal_kargs_mul_mv args = {{.ne00 = int({length} + 256*g.z), .ne01 = {"1024" if name == "vector" else "1 << 30"}, .nb01 = {size} + 16*g.z, .ne0 = 1 << 20, .ne1 = 1}};
    g.y = g.z = 0;
    kernel_mul_mv_windfall<nv_row_{kind}, {steps}, false>(args, {weights}, b + (3 << 20), b, nullptr, g, l, s);
}}
'''
    return text


def air(text):
    text = text.replace("spir_func ", "")
    numbers = [("threadgroup_position_in_grid", "uint3"), ("thread_index_in_threadgroup", "uint"), ("simdgroup_index_in_threadgroup", "uint"),
               ("thread_index_in_simdgroup", "uint")]
    lines, kernels, at = ["!9000 = !{}"], [], 9001
    for kernel, buffers in [("multiply", 1)] + [(v[0], 2) for v in VECTORS]:
        args = []
        for i in range(buffers):
            args.append(f'i32 {i}, !"air.buffer", !"air.location_index", i32 {i}, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, '
                        f'!"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"char", !"air.arg_name", !"b{i}"')
        for i, (name, kind) in enumerate(numbers):
            args.append(f'i32 {buffers + i}, !"air.{name}", !"air.arg_type_name", !"{kind}", !"air.arg_name", !"n{i}"')
        lines += [f"!{at + i} = !{{{a}}}" for i, a in enumerate(args)]
        n = len(args)
        lines += [f"!{at + n} = !{{{', '.join(f'!{at + i}' for i in range(n))}}}", f"!{at + n + 1} = !{{ptr @{kernel}, !9000, !{at + n}}}"]
        kernels.append(f"!{at + n + 1}")
        at += n + 2
    lines.append(f"!air.kernel = !{{{', '.join(kernels)}}}")
    return text + "\n".join(lines) + "\n"


print(source() if sys.argv[1] == "source" else air(sys.stdin.read()), end="")
