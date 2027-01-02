/* SPDX-License-Identifier: MIT */
/* What `windfall-amdgpu audio` and the Core Audio plug-in (sound/plugin.c) share: the names of their XPC messages, and
 * the memory the samples go through.
 *
 *   plug-in -> program  {"do": "hello"}  reply: {"memory": wf_sound, and as below}
 *                       {"do": "start"}, {"do": "stop"}  reply: {"ok": bool}
 *   program -> plug-in  {"name": the monitor's, "dp": it is on DisplayPort}, or an empty message without a monitor
 */
#ifndef WINDFALL_SOUND_SHARED_H
#define WINDFALL_SOUND_SHARED_H
#include <stdint.h>

#ifndef WF_SOUND_SERVICE /* a test can have another */
#define WF_SOUND_SERVICE "org.windfall.audio"
#endif
#define WF_SOUND_RATE 48000u
#define WF_SOUND_FRAMES 16384u /* both rings, and the time between two time stamps */
#define WF_SOUND_LEAD 480u     /* the program copies samples this long before they play */
#define WF_SOUND_SAFETY 720u   /* and the plug-in has them ready this long before */

struct wf_sound {
    uint32_t sequence; /* odd while the next three change */
    uint32_t seed;     /* changes when the clock jumps */
    uint64_t zeroFrame;
    uint64_t zeroTime; /* mach_absolute_time when it plays */
    uint64_t consumed; /* frames up to here are copied: too late to write them */
    float ring[WF_SOUND_FRAMES * 2];
};
#endif
