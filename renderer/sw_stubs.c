// SPDX-License-Identifier: MIT
// The renderer's software fallback (llvmpipe over the null winsys) isn't built for radeonsi-only Windfall: the
// fallback finds no software screen and the renderer reports why instead.
#include <stddef.h>
struct sw_winsys;
struct sw_winsys *null_sw_create(void);
struct sw_winsys *null_sw_create(void) { return NULL; }
