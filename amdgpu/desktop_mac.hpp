// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace windfall_desktop {

struct Target {
    volatile uint32_t *fb; // scanout surface in the VRAM aperture
    uint32_t width, height, pitch;
    void (*flush)(void *cookie); // makes CPU writes visible to scanout (HDP flush)
    void *cookie;
    // Optional GPU path: copies the rectangles {x, y, w, h} of a BGRA frame into
    // the scanout surface and returns 1 when they have landed; 0 = failed (the
    // tool falls back to CPU stores for good).
    int (*copy_rects)(void *cookie, const uint8_t *base, size_t stride, const uint32_t (*rects)[4],
                      unsigned count) = nullptr;
    void (*gpu_stats)(void *cookie, double *gpuMs, uint64_t *submits) = nullptr;
    const char *name = "Radeon RX 460 (PCIe1)"; // of the virtual display, and its product
    uint32_t product = 0x67ef;
    double seconds = 0; // stop after this long (0: until Ctrl-C)
    bool capture_main = false; // diagnostic: show the main display's frames instead of the virtual display's
};

// Runs until Ctrl-C. Returns only on failure.
int run(const Target &target, double fps, bool left);

} // namespace windfall_desktop
