// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

// windfall-intel writes the monitors that play sound here, as Display::sounds() says
#define WINDFALL_INTEL_SOUNDS "/var/run/windfall-intel.sounds"

struct SoundCard {
    volatile uint8_t *regs; // BAR0 of the card's HD Audio function
    volatile uint8_t *ram;  // windfall::Hda::kRamBytes of it; the card doesn't see the CPU's caches
    uint64_t bus;           // where the card sees `ram`
    // Whether the link that shows the picture has a monitor, and if that is DisplayPort (an Nvidia card's codec says that itself)
    bool (*connected)(void *cookie, bool &dp);
    void *cookie;
    // For a codec that doesn't know them (Intel): the name and connector of the monitor on this pin. `name` has 19 bytes
    void (*monitor)(void *cookie, uint32_t pin, char *name, bool &dp);
    bool dock; // the card can go away: no look at the registers while `connected` says no
};
// Plays what the Core Audio plug-in writes, until launchd stops it. Runs as root.
[[noreturn]] void run_sound(const SoundCard &card);
