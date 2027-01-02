// SPDX-License-Identifier: MIT
// Gives a card that runs to macOS's kernel, for the jobs of every program (include/windfall_intel.h): one address space with all
// of the VRAM in it, and one queue on the render engine.
#pragma once
#include "../include/windfall_intel.h"
#include "work.hpp"

#include <array>
#include <memory>
#include <vector>

namespace windfall::intel {

struct HostWindow { // memory of the machine's for all programs, or none
    uint64_t address = 0, bytes = 0; // on the bus, where shaders find it too; whole 4 KiB
    volatile uint32_t *cpu = nullptr;
};

wf_xe_facts facts(Guc &guc, const Identity &id, const Details &details, const GucFile &file, uint32_t device); // once the GuC runs

class Shared {
public:
    // Runs a first job, so that the GuC has the queue on the card. With a window it writes there and reads from there, and throws if
    // either doesn't arrive: the card may have to start again then
    Shared(Guc &guc, const Details &details, const HostWindow &host = {});
    using Handoff = std::array<uint64_t, 16>;          // windfall_intel.h. From then on only the kernel talks to the GuC
    // kept: bytes of VRAM from kClients on that programs don't get, such as pictures on monitors. Whole 2 MiB
    Handoff handoff(uint64_t kept = 0);
    void returned(); // the kernel has stopped
    void open_contexts(uint32_t count, const wf_xe_facts &facts); // for programs that want a space of their own (WF_XE_CONTEXTS). Before handoff()
    // While the kernel has the card, now and then: what the programs' job does that takes longer than `us`, once for each, else empty.
    // Names the kernels in front of where the engine waits by address, as Metal's log does (WINDFALL_TRACE), and a hash of their code
    std::string watch(uint32_t us = 400000);
    const Engine &engine() const { return queue_.engine(); }
    static constexpr uint64_t kAddress = 1ull << 40;    // of VRAM's first byte
    static constexpr uint64_t kClients = 128ull << 20;  // the programs' part of VRAM starts there, behind the GuC's

private:
    Guc &guc_;
    const uint64_t usable_;
    Space space_;
    Queue queue_;
    uint32_t contexts_ = 0; // in the GuC's memory
    uint32_t ring_ = 0, first_ = 0, seen_ = 0; // in the GuC's memory; the kernel's first slot; the last fence
    uint64_t fence_ = 0, since_ = 0; // where the kernel's jobs write it
    bool told_ = false;
    std::vector<std::unique_ptr<Queue>> own_; // from context 1 on
};

// Gives the card jobs as kernel/windfall_accel.cpp does, 700 one after the other, so that both rings go around. Returns microseconds for each
double test_shared(Guc &guc, const Details &details);
// The same in three programs' own contexts, each with its own page table
void test_contexts(Guc &guc, const Details &details, const wf_xe_facts &facts);

} // namespace windfall::intel
