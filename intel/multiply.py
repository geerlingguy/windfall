#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""For first.sh: the matrix kernel of metal/llama.cpp/nvidia.metal as C++ for clang, and what clang makes of it as AIR.
Usage: multiply.py source | multiply.py air <clang's.ll"""
import re
import sys
from pathlib import Path

here = Path(__file__).resolve().parent


def between(text, first, behind):
    return text[text.index(first):text.index(behind)]


def source():
    metal = (here / "../metal/llama.cpp/nvidia.metal").read_text()
    text = between(metal, "#define NV_EACH2", "// Weights and activations are rounded") + between(metal, "// The same for Intel", "typedef decltype(kernel_mul_mm_hmma")
    text, n = re.subn(r"__attribute__\(\(noinline\)\)\nfloat4 windfall_matmul8x16.*?\n}\n", "", text, flags=re.S)
    text, arrays = re.subn(r"\n    threadgroup (uint4 \w+\[)", r"\n    static threadgroup \1", text)
    assert n == 1 and arrays == 2
    # 1024 rows of q4_K times 512 of 1024 numbers: the result, the weights 2 MiB behind it, the numbers 3 MiB behind it. Every
    # layer of the grid does the same
    return f'''#include "{here}/metal_shim.hpp"
{text}
static constant ggml_metal_kargs_mul_mm args = {{.ne00 = 1024, .ne02 = 1, .nb01 = 576, .nb02 = 0, .nb03 = 0, .ne12 = 1, .nb10 = 4,
    .nb11 = 4096, .nb12 = 0, .nb13 = 0, .ne0 = 1024, .ne1 = 512, .r2 = 1, .r3 = 1}};
extern "C" void multiply(device char * b, uint3 g, uint t, uint s, uint l) {{
    g.z = 0;
    kernel_mul_mm_xmx<nv_weights_q4_K>(args, b + (2 << 20), b + (3 << 20), b, g, t, s, l);
}}
'''


def air(text):
    text = text.replace("spir_func ", "")
    buffer = ('!{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, '
              '!"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"char", !"air.arg_name", !"b"}')
    numbers = [("threadgroup_position_in_grid", "uint3"), ("thread_index_in_threadgroup", "uint"), ("simdgroup_index_in_threadgroup", "uint"),
               ("thread_index_in_simdgroup", "uint")]
    lines = ["!9000 = !{}", f"!9001 = {buffer}"]
    for i, (name, kind) in enumerate(numbers):
        lines.append(f'!{9002 + i} = !{{i32 {1 + i}, !"air.{name}", !"air.arg_type_name", !"{kind}", !"air.arg_name", !"n{i}"}}')
    lines += ["!9006 = !{!9001, !9002, !9003, !9004, !9005}", "!9007 = !{ptr @multiply, !9000, !9006}", "!air.kernel = !{!9007}"]
    return text + "\n".join(lines) + "\n"


print(source() if sys.argv[1] == "source" else air(sys.stdin.read()), end="")
