// SPDX-License-Identifier: MIT
// Starts the GuC, the processor on the card that all work goes through, and asks it what the card has. Everything it uses is in
// VRAM, so the card needs no access to the computer's memory. Steps and names are those of Linux 6.18's xe driver (MIT):
// xe_guc.c, xe_guc_ads.c, xe_wopcm.c, xe_ggtt.c, xe_mocs.c, xe_pat.c. This is its first, minimal start
// (xe_guc_min_load_for_hwconfig): enough to get answers. With Mode::Work it also gets what it needs to run jobs, which work.hpp
// builds on.
#pragma once
#include "xe2.hpp"

#include <mutex>
#include <functional>
#include <map>

#include <memory>

namespace windfall::intel {

class Awake;
struct Tables;

struct Engine {
    const char *name;
    uint32_t kind;              // GuC class: 0 render, 1 video, 2 video enhancement, 3 copy, 4 compute
    uint32_t instance, logical; // its number in the hardware, and among those that are there
    uint32_t base;              // of its registers
    uint32_t pages;             // of 4 KiB in its context, with the page in front (xe_gt_lrc_size)
};

// The video part is a second one of everything on the card: its registers are those of the graphics part, 0x380000 further, and it
// has its own GuC, which runs the same file (xe_gt_types.h, MEDIA_GT_GSI_OFFSET)
class VideoBus final : public Bus {
public:
    explicit VideoBus(Bus &card) : card_(card) {}
    uint32_t rd32(uint32_t reg) override { return card_.rd32(at(reg)); }
    void wr32(uint32_t reg, uint32_t value) override { card_.wr32(at(reg), value); }
    void wr64(uint32_t reg, uint64_t value) override { card_.wr64(at(reg), value); }
    uint32_t vram32(uint64_t at) override { return card_.vram32(at); }
    void set_vram32(uint64_t at, uint32_t value) override { card_.set_vram32(at, value); }
    uint64_t now_us() override { return card_.now_us(); }
    void delay_us(uint32_t us) override { card_.delay_us(us); }

private:
    static uint32_t at(uint32_t reg) { return reg < 0x40000 ? reg + 0x380000 : reg; }
    Bus &card_;
};

class Guc {
public:
    // Keeps the graphics part awake until it's destroyed, which also stops the GuC
    enum class Mode { Ask, Work, Video }; // Video: the one of the video part, on a VideoBus, to work too
    Guc(Bus &bus, const Identity &id, const Details &details, const std::vector<uint8_t> &file, uint16_t device, uint8_t revision, Mode mode = Mode::Ask);
    ~Guc();
    Guc(const Guc &) = delete;

    void start(); // throws Error with the GuC's own reason. May be called again: it resets the GuC first
    void stop();  // puts it in reset and takes its memory out of the GGTT
    std::vector<uint32_t> hardware() { return work_ ? table_ : ask_hardware(); } // the card's table of its own features: key, length in words, values, and so on

    uint32_t status = 0;    // GUC_STATUS after the start
    uint64_t startedIn = 0; // microseconds

    static constexpr uint64_t kVram = 64ull << 20, kVideoVram = 96ull << 20;
    bool video() const { return video_; }
    uint64_t vram() const { return video_ ? kVideoVram : kVram; } // where its memory is in VRAM, and
    uint32_t ggtt() const { return video_ ? 64u << 20 : 16u << 20; } // where the GuC sees it
    uint32_t size() const { return size_; }        // bytes

    // Mode::Work, in work.cpp
    const std::vector<Engine> &engines() const { return engines_; }
    void tell(const std::vector<uint32_t> &action);                      // puts a message in its queue
    std::vector<uint32_t> hear(uint32_t action, uint32_t id, uint32_t us); // waits for that event. Throws when it reports an error
    std::function<bool(uint32_t context, const char *what)> lost; // of a context that the GuC took off the card: true if its owner knows now
    std::map<uint32_t, uint32_t> spaces; // each address space's number, and the context that uses it, to name who made a page fault
    void listen();                                                       // takes what is there. Throws the same
    uint32_t take(uint32_t bytes, uint32_t alignment = 4096);            // memory until the next start, zeroed. An offset for these:
    uint32_t word(uint32_t at) { return bus_.vram32(vram() + at); }
    void set_word(uint32_t at, uint32_t value) { bus_.set_vram32(vram() + at, value); }
    uint32_t sender() const;                                             // where its queue is, for the kernel (windfall_intel.h)
    void take_back();                                                    // the kernel wrote to that
    std::string describe(const Engine &engine); // its registers, for an error message
    Bus &bus() { return bus_; }

private:
    std::vector<uint32_t> ask_hardware();
    std::vector<uint32_t> table_;
    void work_tables(Tables &tables);
    void work_engines();
    void work_settings();
    void work_connect();
    void reset_all();
    std::vector<uint32_t> message();
    void judge(const std::vector<uint32_t> &message);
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

    bool work_;
    const bool video_;
    std::vector<Engine> engines_;
    uint32_t computeMask_ = 0;
    uint32_t extra_ = 0, pool_ = 0, taken_ = 0; // offsets
    std::mutex takeMutex_; // the desktop and the video service map pictures at the same time
    uint32_t sendTail_ = 0, receiveHead_ = 0, fence_ = 0; // words
    bool connected_ = false;
};

} // namespace windfall::intel
