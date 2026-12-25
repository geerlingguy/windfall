# SPDX-License-Identifier: MIT
# Metal functions of constants, for values.sh: writes one AIR kernel per row, and checks what each was folded to.
# The results are an M3 Max's, from metal2vulkan's recorded cases, or follow from the Metal specification.
import re
import struct
import subprocess
import sys

INF, NAN = float("inf"), float("nan")


def bits(kind, v):
    if kind[0] == "i":
        return int(v) & ((1 << int(kind[1:])) - 1)
    return struct.unpack("<I", struct.pack("<f", v))[0] if kind == "float" else struct.unpack("<H", struct.pack("<e", v))[0]


def const(kind, v):
    if kind[0] == "i" or kind[0] == "<" or kind == "ptr":
        return f"{kind} {v}"
    if kind == "half":
        return f"half 0xH{bits('half', v):04X}"
    return f"float 0x{struct.unpack('<Q', struct.pack('<d', v))[0]:016X}"


# function, result type, expected result, arguments, and the fast-math flags of the call
ROWS = [
    # floats to integers clamp, and NaN is 0
    ("air.convert.s.i16.f.f32", "i16", 32767, [("float", INF)]),
    ("air.convert.s.i16.f.f32", "i16", -32768, [("float", -40000.0)]),
    ("air.convert.u.i8.f.f32", "i8", 255, [("float", 300.0)]),
    ("air.convert.u.i8.f.f32", "i8", 0, [("float", -3.0)]),
    ("air.convert.s.i32.f.f32", "i32", 2147483647, [("float", 1e10)]),
    ("air.convert.s.i16.f.f32", "i16", 0, [("float", NAN)]),
    # rounding modes and .sat
    ("air.convert.s.i32.f.f32.rte", "i32", 2, [("float", 2.5)]),
    ("air.convert.s.i32.f.f32.rtp", "i32", 3, [("float", 2.25)]),
    ("air.convert.s.i32.f.f32.rtn", "i32", -3, [("float", -2.25)]),
    ("air.convert.f.f32.u.i32.rtz", "float", 16777216.0, [("i32", 16777217)]),
    ("air.convert.f.f32.u.i32.rtp", "float", 16777218.0, [("i32", 16777217)]),
    ("air.convert.f.f32.s.i32.rtn", "float", -16777218.0, [("i32", -16777217)]),
    ("air.convert.f.f16.f.f32.rtz", "half", 65504.0, [("float", 65535.0)]),
    ("air.convert.f.f16.f.f32.rtp", "half", INF, [("float", 65535.0)]),
    ("air.convert.u.i8.s.i32.rtz.sat", "i8", 255, [("i32", 1000)]),
    ("air.convert.u.i8.s.i32.rtz.sat", "i8", 0, [("i32", -1000)]),
    # sRGB: red, green and blue through the curve, alpha linear
    ("air.pack.unorm4x8.srgb.v4f32", "i32", 0x80FF00BC,
     [("<4 x float>", "<float 5.000000e-01, float 0.000000e+00, float 1.000000e+00, float 5.000000e-01>")]),
    # fmod is that of the rounded quotient
    ("air.fast_fmod.f32", "float", -512.0, [("float", 1e10), ("float", 3.0)], "fast"),
    ("air.fmod.f32", "float", -0.0, [("float", -2.0), ("float", 0.5)]),
    ("air.fmod.f32", "float", 1.0, [("float", 1.0), ("float", INF)]),
    ("air.fma.f32", "float", struct.unpack("<f", bytes.fromhex("feff7f33"))[0],
     [("float", 1.0 + 2**-23), ("float", 1.0 - 2**-24), ("float", -1.0)]),
    # C's special values
    ("air.pow.f32", "float", -0.0, [("float", -0.0), ("float", 3.0)]),
    ("air.pow.f32", "float", -8.0, [("float", -2.0), ("float", 3.0)]),
    ("air.pow.f32", "float", 1.0, [("float", 1.0), ("float", INF)]),
    ("air.pow.f32", "float", 1.0, [("float", 0.0), ("float", 0.0)]),
    ("air.atan2.f32", "float", -0.0, [("float", -0.0), ("float", 1.0)]),
    ("air.atan2.f32", "float", 3.1415927410125732, [("float", 0.0), ("float", -0.0)]),
    ("air.sinpi.f32", "float", -0.0, [("float", 1.0)]),
    ("air.cospi.f32", "float", 0.0, [("float", 0.5)]),
    ("air.tanpi.f32", "float", INF, [("float", 0.5)]),
]


def module(rows):
    out = ['target triple = "air64_v29-apple-macosx27.2.0"']
    declared, meta = set(), []
    for n, row in enumerate(rows):
        name, ret, _, args = row[:4]
        flags = row[4] + " " if len(row) > 4 else ""
        if name not in declared:
            declared.add(name)
            out.append(f"declare {ret} @{name}({', '.join(k for k, _ in args)})")
        call = f"  %r = call {flags}{ret} @{name}({', '.join(const(k, v) for k, v in args)})"
        size = {"float": 32, "half": 16}.get(ret) or int(ret[1:])
        cast = [] if ret[0] == "i" else [f"  %i = bitcast {ret} %r to i{size}"]
        value = "%r" if ret[0] == "i" else "%i"
        if size < 32:
            cast.append(f"  %w = zext i{size} {value} to i32")
            value = "%w"
        out += [f"define void @k{n}(ptr addrspace(1) %o) {{", call, *cast,
                f"  store i32 {value}, ptr addrspace(1) %o, align 4", "  ret void", "}"]
        meta.append(f"!{n + 10} = !{{ptr @k{n}, !0, !1}}")
    out.append("!air.kernel = !{" + ", ".join(f"!{n + 10}" for n in range(len(rows))) + "}")
    out += ["!0 = !{}", "!1 = !{!2}", '!2 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", '
            '!"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, '
            '!"air.arg_type_name", !"uint", !"air.arg_name", !"o"}', *meta]
    return "\n".join(out) + "\n"


def stored(text):
    """The constant that the last NIR of a kernel stores, or None."""
    text = text[text.rindex("shader: MESA_SHADER_COMPUTE"):]
    value = re.search(r"@store_\w+ \(%(\d+)", text)
    found = value and re.search(rf"%{value.group(1)} = load_const \(0x([0-9a-f]+)", text)
    return int(found.group(1), 16) if found else None


if sys.argv[1] == "write":
    open(sys.argv[2], "w").write(module(ROWS))
else:
    tool, air = sys.argv[2:4]
    failed = False
    for gfx in ("8", "11"):
        for n, row in enumerate(ROWS):
            name, ret, want, args = row[:4]
            r = subprocess.run([tool, "--gfx", gfx, "--air", air, "--kernel", f"k{n}", "--local", "64,1,1", "--nir",
                                "-o", air + ".paco"], capture_output=True, text=True, errors="replace")
            got = stored(r.stdout + r.stderr) if r.returncode == 0 else None
            if got != bits(ret, want):
                failed = True
                shown = "no constant" if got is None else f"0x{got:x}"
                print(f"{name}({', '.join(str(v) for _, v in args)}) (GFX{gfx}): FAIL, {shown} instead of 0x{bits(ret, want):x}")
        print(f"{len(ROWS)} values (GFX{gfx}): {'FAIL' if failed else 'PASS'}")
    sys.exit(failed)
