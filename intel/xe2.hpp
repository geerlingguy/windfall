// SPDX-License-Identifier: MIT
// Intel Arc B-series cards (Battlemage, Xe2), without a driver. So far: what the card is, whether its own firmware started it
// well, how much VRAM can be used, and what is in the GuC firmware file. Registers and steps are those of Linux 6.18's xe
// driver (MIT), drivers/gpu/drm/xe: the names in the comments are from there.
#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace windfall::intel {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] void fail(const char *format, ...) __attribute__((format(printf, 1, 2)));

struct Bus {
    virtual ~Bus() = default;
    virtual uint32_t rd32(uint32_t reg) = 0; // BAR0: registers, and from 8 MiB on the GGTT
    virtual void wr32(uint32_t reg, uint32_t value) = 0;
    virtual void wr64(uint32_t reg, uint64_t value) = 0; // the GGTT's entries, in one piece
    virtual uint32_t vram32(uint64_t at) = 0;            // VRAM, through BAR2
    virtual void set_vram32(uint64_t at, uint32_t value) = 0;
    virtual uint64_t now_us() = 0;
    virtual void delay_us(uint32_t us) = 0;
};

bool is_battlemage(uint16_t device);  // INTEL_BMG_IDS
const char *model(uint16_t device);   // null: a Battlemage whose name isn't known here

struct Identity {
    uint32_t graphics = 0, graphicsStep = 0, media = 0, mediaStep = 0; // 2001 is 20.01
    bool known = false;       // the two versions are a Battlemage's
    uint32_t bootStatus = 0;  // of the card's own firmware (pcode)
    bool bootFailed = false;
    bool vramReady = false;   // trained by that firmware. Nothing else of the card may be touched before
    uint32_t vramTemperature = 0; // degrees Celsius
};
Identity identify(Bus &bus); // only reads

struct Details {
    uint64_t vram = 0, usable = 0; // bytes. The rest is for compression data, the GGTT and the card's firmware
    uint64_t ggtt = 0;             // GSMBASE: where the GGTT's entries are in VRAM
    uint32_t geometryCores = 0, computeCores = 0, unitsPerCore = 0; // Xe cores that aren't fused off, and vector engines in each
    uint32_t l3Nodes = 0;
    uint32_t geometry[3] = {}, compute[3] = {}, units = 0, l3 = 0; // the same as masks, l3 of the banks
    uint32_t clock = 0;            // Hz of the engines' timestamps
    uint32_t guc = 0;              // GUC_STATUS
    bool gucInReset = false;
    uint32_t packageTemperature = 0; // BMG_PACKAGE_TEMPERATURE, degrees Celsius in the low 8 bits. The B70 gave 0 while asleep
};
// Wakes the graphics part up for a moment, which writes to its FORCEWAKE and steering registers and to no others. Throws Error
// if the card hasn't started, or if the numbers contradict each other.
Details details(Bus &bus, const Identity &id);

struct GucFile {
    uint32_t major = 0, minor = 0, patch = 0;    // its release
    uint32_t submitMajor = 0, submitMinor = 0, submitPatch = 0; // of the interface that work is submitted through
    uint32_t codeAt = 0, codeSize = 0, keyAt = 0, keySize = 0; // bytes in the file
    uint32_t privateSize = 0;                    // VRAM that it wants for itself
};
GucFile parse_guc(const std::vector<uint8_t> &file); // parse_css_header

} // namespace windfall::intel
