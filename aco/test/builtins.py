# SPDX-License-Identifier: MIT
# For builtins.sh: writes a module with two kernels per built-in value, one that takes it as an argument and one that has it
# declared outside, which Metal 3.1's compiler turns into a call.
import sys

VALUES = [  # the argument's kind, the call's name, components
    ("thread_position_in_grid", "global_id", 3),
    ("thread_position_in_threadgroup", "local_id", 3),
    ("threadgroup_position_in_grid", "group_id", 3),
    ("threads_per_grid", "global_size", 3),
    ("threads_per_threadgroup", "local_size", 3),
    ("threadgroups_per_grid", "num_groups", 3),
    ("dispatch_threads_per_threadgroup", "dispatch_threads_per_threadgroup", 3),
    ("thread_index_in_threadgroup", "local_linear_id", 1),
    ("thread_index_in_simdgroup", "thread_index_in_simdgroup", 1),
    ("simdgroup_index_in_threadgroup", "simdgroup_index_in_threadgroup", 1),
    ("simdgroups_per_threadgroup", "simdgroups_per_threadgroup", 1),
    ("thread_index_in_quadgroup", "thread_index_in_quadgroup", 1),
    ("quadgroup_index_in_threadgroup", "quadgroup_index_in_threadgroup", 1),
    ("quadgroups_per_threadgroup", "quadgroups_per_threadgroup", 1),
    ("threads_per_simdgroup", "simdgroup_size", 1),
]
out, declared, kernels, meta = [], [], [], ['!0 = !{}']
meta.append('!1 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, '
            '!"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}')
meta.append("!2 = !{!1}")
n = 3
for bits in 32, 16:
    for kind, call, width in VALUES:
        for way in "arg", "call":
            name = f"{way}_{kind}_{bits}"
            ty = f"i{bits}" if width == 1 else f"<3 x i{bits}>"
            code = [f"define void @{name}(ptr addrspace(1) %o{f', {ty} %v' if way == 'arg' else ''}) {{"]
            for c in range(width):
                if way == "arg":
                    code.append(f"  %e{c} = " + (f"extractelement {ty} %v, i64 {c}" if width > 1 else f"add i{bits} %v, 0"))
                else:
                    code.append(f"  %e{c} = call i{bits} @air.get_{call}.i{bits}({f'i{bits} {c}' if width > 1 else ''})")
                code.append(f"  %w{c} = {'zext i16' if bits == 16 else 'or i32'} %e{c}{' to i32' if bits == 16 else ', 0'}")
                code.append(f"  %p{c} = getelementptr inbounds i32, ptr addrspace(1) %o, i64 {c}")
                code.append(f"  store i32 %w{c}, ptr addrspace(1) %p{c}, align 4")
            out += code + ["  ret void", "}"]
            args = "!2"
            if way == "arg":
                meta.append(f'!{n} = !{{i32 1, !"air.{kind}", !"air.arg_type_name", !"value", !"air.arg_name", !"v"}}')
                meta.append(f"!{n + 1} = !{{!1, !{n}}}")
                args = f"!{n + 1}"
                n += 2
            else:
                declared.append(f"declare i{bits} @air.get_{call}.i{bits}({f'i{bits}' if width > 1 else ''}) #0")
            meta.append(f"!{n} = !{{ptr @{name}, !0, {args}}}")
            kernels.append(f"!{n}")
            n += 1
with open(sys.argv[1], "w") as f:
    f.write(next(line for line in open(sys.argv[2]) if line.startswith("target datalayout")))
    f.write('target triple = "air64_v29-apple-macosx27.2.0"\n' + "\n".join(declared + out))
    f.write("\nattributes #0 = { nounwind readnone willreturn }\n!air.kernel = !{" + ", ".join(kernels) + "}\n" + "\n".join(meta) + "\n")
print("\n".join(f"{kind}_{bits}" for bits in (32, 16) for kind, _, _ in VALUES))
