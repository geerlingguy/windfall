// SPDX-License-Identifier: MIT
// A card whose window into its memory (BAR) is larger than 1 GiB gets no address for it from macOS on Apple silicon: IOPCIFamily's
// MAX_BAR_SIZE. Most cards can make it smaller (Resizable BAR, PCI Express 7.8.6), but a reset brings the large one back, and macOS measures
// it only when it finds the card anew, which takes a reset. IOPCIFamily's function reset with "terminate" (726.0.5) sleeps for 100 ms
// before it gives the card up, though: keep_small() makes the window small again in that time. Without DriverKit: test_accel.cpp runs it.
#pragma once
#include <stdint.h>

namespace windfall::mac {

struct PciConfig {
    void *ctx;
    uint32_t (*read)(void *, uint32_t at);
    void (*write)(void *, uint32_t at, uint32_t v);
};

constexpr uint32_t kLargestWindow = 10, kSmallWindow = 8; // as the card counts: 1 << n MiB. 256 MiB is what the other cards here have

struct Window {
    uint32_t control = 0; // where its register is; 0: this BAR can't be resized
    uint32_t sizes = 0;   // bit n: it can have 1 << n MiB
};
inline uint32_t window_size(uint32_t control) { return control >> 8 & 0x3f; }

inline Window find_window(const PciConfig &c, uint32_t bar) {
    uint32_t at = 0x100;
    for (int i = 0; i < 64 && at >= 0x100 && at < 0xff8; ++i) {
        const uint32_t head = c.read(c.ctx, at);
        if (!head || head == 0xffffffffu) break;
        if ((head & 0xffff) == 0x15) {
            const uint32_t count = c.read(c.ctx, at + 8) >> 5 & 7;
            for (uint32_t n = 0; n < count && n < 6 && at + 12 + n * 8 <= 0x1000; ++n) {
                const uint32_t control = c.read(c.ctx, at + 8 + n * 8);
                if (control != 0xffffffffu && (control & 7) == bar) return {at + 8 + n * 8, c.read(c.ctx, at + 4 + n * 8) >> 4};
            }
        }
        at = head >> 20 & 0xffc;
    }
    return {};
}

// The card must not answer to memory addresses meanwhile. False: it didn't take the size
inline bool set_window(const PciConfig &c, const Window &w, uint32_t size) {
    const uint32_t v = c.read(c.ctx, w.control);
    if (v == 0xffffffffu) return false;
    c.write(c.ctx, w.control, (v & ~0x3f00u) | size << 8);
    const uint32_t now = c.read(c.ctx, w.control);
    return now != 0xffffffffu && window_size(now) == size;
}

// Runs beside the reset, until that has returned: from then on macOS keeps the driver from the card. The window was made small before, so
// that a large one shows that the reset has happened. `held`: it was small when the card last answered, and had been large in between.
struct Watch {
    volatile bool done = false; // the reset has returned
    bool held = false;
    uint32_t writes = 0;
};
inline void keep_small(const PciConfig &c, const Window &w, uint32_t id, Watch &watch, void (*pause)(void *), void *ctx) {
    while (!__atomic_load_n(&watch.done, __ATOMIC_ACQUIRE)) {
        const uint32_t control = c.read(c.ctx, w.control);
        // Still busy with its reset, it answers with ones or with another ID
        if (c.read(c.ctx, 0) == id && control != 0xffffffffu && (control & 7) == 1 && window_size(control) != kSmallWindow) {
            watch.held = set_window(c, w, kSmallWindow);
            ++watch.writes;
        }
        pause(ctx);
    }
}

} // namespace windfall::mac
