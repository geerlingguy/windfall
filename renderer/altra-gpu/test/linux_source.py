# SPDX-License-Identifier: MIT
"""linux_source.py MALUM_METAL OUT: the daemon's source with macOS's paths and crash registers replaced, to run on Linux."""
import pathlib, re, sys

metal, out = map(pathlib.Path, sys.argv[1:])
proto = (metal / "malum_gpu_proto.h").read_text()
(out / "malum_gpu_proto.h").write_text(proto.replace("/private/tmp/malum", "/tmp/gpu/malum"))
s = (metal / "rwa/malum_gpud.c").read_text()
s = s.replace("#include <mach/arm/thread_status.h>\n", "#include <ucontext.h>\n")
s = re.sub(r"    const ucontext_t \*u = uc;\n.*?get_lr\(\*r\)\);\n",
           '    int n = snprintf(b, sizeof b, "\\\\nCRASH sig=%d addr=%p\\\\n", sig, si->si_addr);\n', s, flags=re.S)
(out / "malum_gpud.c").write_text(s)
