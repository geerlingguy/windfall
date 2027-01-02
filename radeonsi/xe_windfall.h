/* SPDX-License-Identifier: MIT */
/* What Mesa's Intel driver calls instead of Linux's kernel (xe_windfall_drm.c, mesa-anv.patch) */
#ifndef XE_WINDFALL_H
#define XE_WINDFALL_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WF_XE_NODE "/dev/null" /* what it opens as the card. It only passes the descriptor on */

#ifdef __APPLE__
#define WF_XE_THERE 1
#else /* without the file, Linux's own driver */
#pragma weak wf_xe_ioctl
#pragma weak wf_xe_map
#pragma weak wf_xe_placing
#define WF_XE_THERE (wf_xe_ioctl != 0)
#endif

int wf_xe_ioctl(int fd, unsigned long request, void *arg); /* as ioctl(): -1 and errno */
void *wf_xe_map(uint32_t handle, uint64_t offset);         /* a buffer's place in memory. It's always there, so nothing is unmapped. MAP_FAILED */

bool wf_xe_placing(void);                                  /* whether new memory goes into a monitor's buffer */

#ifdef __cplusplus
}
#endif
#endif
