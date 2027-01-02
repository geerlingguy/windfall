/*
 * SPDX-License-Identifier: MIT
 * What radeonsi links against but the RX 460 on macOS never reaches: libelf (only for LLVM-compiled shaders; ACO
 * shaders are raw), the legacy radeon kernel interface and dma-buf export.
 * And what NVK does: libelf for CUDA's shaders, and Linux's fences.
 * Each fails, so a path that does reach one reports an error instead of crashing.
 */
#include <stddef.h>
#include <stdint.h>

#define FAIL_NULL(name) void *name(void) { return NULL; }
#define FAIL_INT(name, v) int name(void) { return v; }
#define NOTHING(name) void name(void) {}

/* libelf: elf_version() answering EV_NONE makes ac_rtld give up before calling anything else. */
FAIL_INT(elf_version, 0)
FAIL_NULL(elf_memory)
FAIL_NULL(elf64_getehdr)
FAIL_NULL(elf64_getshdr)
FAIL_NULL(elf_getdata)
FAIL_NULL(elf_getscn)
FAIL_NULL(elf_nextscn)
FAIL_NULL(elf_strptr)
FAIL_INT(elf_getshdrnum, -1)
FAIL_INT(elf_getshdrstrndx, -1)
FAIL_INT(elf_ndxscn, 0)
FAIL_INT(elf_end, 0)
FAIL_INT(elf_kind, 0)
FAIL_INT(elf_errno, 0)
const char *elf_errmsg(int e) { (void)e; return "no libelf on macOS"; }

/* libdrm: the radeon (pre-amdgpu) kernel interface and dma-buf sharing. */
#ifndef WINDFALL_XE /* xe_windfall_drm.c */
FAIL_INT(drmIoctl, -1)
#endif
FAIL_INT(drmCommandWrite, -19)
FAIL_INT(drmCommandWriteRead, -19)
FAIL_INT(drmPrimeHandleToFD, -38)

#ifndef WINDFALL_XE
FAIL_INT(vk_drm_syncobj_copy_payloads, -13) /* VK_ERROR_UNKNOWN */
#endif
