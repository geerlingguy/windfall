// SPDX-License-Identifier: MIT
// Starts the GuC, the processor on the card that all work goes through, and asks it what the card has. Everything it uses is in
// VRAM, so the card needs no access to the computer's memory. Steps and names are those of Linux 6.18's xe driver (MIT):
// xe_guc.c, xe_guc_ads.c, xe_wopcm.c, xe_ggtt.c, xe_mocs.c, xe_pat.c. This is its first, minimal start
// (xe_guc_min_load_for_hwconfig): enough to get answers, not yet to submit work.
#pragma once
#include "xe2.hpp"

#include <memory>

namespace windfall::intel {

class Awake;

class Guc {
public:
    // Keeps the graphics part awake until it's destroyed, which also stops the GuC
    Guc(Bus &bus, const Identity &id, const Details &details, const std::vector<uint8_t> &file, uint16_t device, uint8_t revision);
    ~Guc();
    Guc(const Guc &) = delete;

    void start(); // throws Error with the GuC's own reason. May be called again: it resets the GuC first
    void stop();  // puts it in reset and takes its memory out of the GGTT
    std::vector<uint32_t> hardware(); // the card's table of its own features: key, length in words, values, and so on

    uint32_t status = 0;    // GUC_STATUS after the start
    uint64_t startedIn = 0; // microseconds

    static constexpr uint64_t kVram = 64ull << 20; // where its memory is in VRAM, and
    static constexpr uint32_t kGgtt = 16u << 20;   // where the GuC sees it
    uint32_t size() const { return size_; }        // bytes

private:
    void reset();
    void caches();
    void reserve();
    void map(bool on);
    void fill();
    uint32_t ask(const std::vector<uint32_t> &request);
    void put(uint32_t at, const void *data, size_t bytes);

    Bus &bus_;
    std::unique_ptr<Awake> awake_;
    GucFile file_;
    std::vector<uint8_t> bytes_;
    uint32_t device_;
    bool first_; // graphics 20.01 (B580, B570), which needs workarounds that 20.02 (the larger chip) doesn't
    uint32_t tables_ = 0, private_ = 0, log_ = 0, answer_ = 0, size_ = 0; // offsets
    bool mapped_ = false;
};

} // namespace windfall::intel
