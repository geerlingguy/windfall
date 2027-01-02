/* SPDX-License-Identifier: MIT
 * malum_frame.h - an app's frame on its way to the desktop without leaving the card.
 *
 * The app's renderer copies a frame into a buffer in VRAM, in plain rows. The app's plug-in writes where that is on the
 * drawable's IOSurface, whose own texels are then old. WindowServer's plug-in tells the desktop's renderer (MG_FRAME),
 * which copies it to its own texture. With AMD's cards every program's work is in one
 * ring, so a frame is never half there. With Nvidia's each program has a channel of its own, and the app's renderer answers
 * once the card has finished the frame. */
#ifndef MALUM_FRAME_H
#define MALUM_FRAME_H
#include <stdint.h>

#define MALUM_FRAME_KEY "WindfallFrame" /* the value on the IOSurface: struct malum_frame in an NSData */
struct malum_frame {
    uint64_t at; /* the card's address */
    uint32_t w, h, pitch, format, pid;
    uint32_t seed; /* the surface's own then, or 0: another one, and its texels are newer */
};

/* There with MALUM_FRAMES_MAGIC while the desktop's renderer takes frames so; apps look every MALUM_FRAMES_MS */
#define MALUM_FRAMES "/private/tmp/windfall-frames"
#define MALUM_FRAMES_OFF "/private/tmp/windfall-no-frames" /* a file that turns it off, for comparisons */
#define MALUM_FRAMES_MAGIC 0x464d5246u
#define MALUM_FRAMES_MS 500
struct malum_frames {
    uint32_t magic, pid;
};

/* a texel's bytes, for the formats that go this way; 0: another one. The two sides may differ in sRGB */
static inline uint32_t malum_frame_texel(uint32_t format) {
    switch (format) {
    case 70: case 71: case 80: case 81: case 90: case 94: return 4; /* RGBA8, BGRA8, RGB10A2, BGR10A2 */
    case 115: return 8;                                             /* RGBA16Float */
    }
    return 0;
}
#endif
