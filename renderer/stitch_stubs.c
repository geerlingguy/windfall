// SPDX-License-Identifier: MIT
// air_stitch.c needs LLVM's bitcode reader; builds without LLVM for macOS (CI's zig build) use this instead, and
// app Metal's stitched functions are refused with the reason.
#include <stdio.h>
#include "air_stitch.h"

int mf_air_stitching_reflection(const void *bitcode, size_t size, const char *function, void **out, size_t *out_size,
                                char *err, size_t err_size)
{
   (void)bitcode, (void)size, (void)function, (void)out, (void)out_size;
   snprintf(err, err_size, "this renderer was built without LLVM (no AIR stitching)");
   return -1;
}
