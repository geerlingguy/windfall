// SPDX-License-Identifier: MIT
// Runs jobs on the card through the GuC: an address space for them, and a queue for each engine that is used. Steps and names are
// those of Linux 6.18's xe driver (MIT): xe_guc_ct.c, xe_guc_submit.c, xe_lrc.c, xe_pt.c, xe_ring_ops.c, xe_hw_engine.c, xe_wa.c, xe_guc_pc.c.
// All of it is in VRAM.
#pragma once
#include "guc.hpp"

#include <array>
#include <functional>

namespace windfall::intel {

// What jobs see as their memory: 48 bits of addresses, in a page table of five levels
class Space {
public:
    explicit Space(Guc &guc);
    Space(Guc &guc, uint32_t root) : guc_(guc), root_(root) {} // with its first table there: 4 KiB of the GuC's memory, zeros
    // VRAM at `vram` appears at `address`. All three in whole 4 KiB; 2 MiB pages where they fit. Don't change a mapping in use
    void map(uint64_t address, uint64_t vram, uint64_t bytes, uint32_t cache = kUncached);
    // The same in 4 KiB pages, for addresses that may have been mapped this way before. Jobs sent after it see the change
    void point(uint64_t address, uint64_t vram, uint64_t bytes, uint32_t cache = kUncached) { write(address, vram, bytes, cache, true); }
    uint32_t number() const { return root_ >> 12; } // the card tells spaces apart by it
    uint64_t root() const; // what a context takes
    static constexpr uint32_t kCached = 0, kUncached = 3; // entries of the card's table of cache settings (xe2_pat_table)
    static constexpr uint32_t kHost = 5; // for the machine's own memory, where `vram` is then its bus address: reads and writes see what the CPU's caches hold

private:
    void write(uint64_t address, uint64_t vram, uint64_t bytes, uint32_t cache, bool again);
    Guc &guc_;
    uint32_t root_;
};

class Queue {
public:
    Queue(Guc &guc, const Engine &engine, uint32_t id, const Space &space); // id: one that no other queue has
    Queue(Guc &guc, const Engine &engine, uint32_t id, const Space &space, uint32_t ring, uint32_t context); // its memory is there already, zeros
    ~Queue();
    Queue(const Queue &) = delete;
    void submit(uint64_t batch); // commands in the space, which end with MI_BATCH_BUFFER_END. kAhead bytes after them must be mapped
    static constexpr uint32_t kAhead = 4096; // the render engine reads that far ahead, others less (Mesa's engine_class_prefetch)
    void set_registers(const std::vector<std::array<uint32_t, 2>> &all); // of its context: register and value. From the ring, as commands in a batch may not
    void wait(uint32_t us);      // for everything submitted. Throws Error with what the GuC and the engine say
    bool done(); // all of it
    // While another program talks to the GuC: what has it say that the queue with this id got longer. After the first job. Empty: this one does again
    void through(std::function<void(uint32_t id)> other) { other_ = std::move(other); }
    const Engine &engine() const { return engine_; }
    // Another program goes on with the ring, in slots of WF_XE_JOB_DWORDS (windfall_intel.h)
    struct Place {
        uint32_t ring, tail; // offsets in the GuC's memory: the ring, and its tail among the context's registers
        uint32_t next;       // the dword to go on at
        uint32_t id;
    };
    Place hand_over(); // once all is done
    void take_back();

private:
    void emit(const std::vector<uint32_t> &words);
    Guc &guc_;
    const Engine engine_;
    const uint32_t id_;
    uint32_t ring_ = 0, context_ = 0; // offsets in the GuC's memory
    uint32_t tail_ = 0, count_ = 0;   // bytes, jobs
    bool enabled_ = false;
    std::function<void(uint32_t)> other_;
};

// Lets the GuC choose the graphics clock, by how much there is to do (SLPC). Without it the card stays at the clock that it started with
class Clocks {
public:
    explicit Clocks(Guc &guc); // once after each start of the GuC
    static uint32_t now(Bus &bus); // MHz
    uint32_t lowest = 0, highest = 0; // MHz
};

// Gives every engine jobs that write numbers, and the copy engines one that copies 1 MiB. Checks the results in VRAM, and throws
// Error when one is wrong. Returns a line for each engine
std::vector<std::string> first_jobs(Guc &guc);

} // namespace windfall::intel
