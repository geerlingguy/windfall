// SPDX-License-Identifier: MIT
// Runs compute shaders on a GA10x card whose GSP firmware is up: an address space, a channel to send commands through, and
// launches on it. The steps follow nouveau (Linux, MIT): fifo.c, gr.c and vmm.c in nvkm/subdev/gsp/rm, vmmgp100.c.
#pragma once
#include "gsp.hpp"
#include "windfall_nvidia.h"

#include <array>
#include <map>
#include <memory>
#include <utility>

namespace windfall::nvidia {

struct Shader {
    const uint32_t *code = nullptr;
    size_t words = 0;
    uint32_t registers = 0, barriers = 0, localSize = 0; // no scratch memory yet
};
// The description of a launch: 64 words, or 96 for Blackwell
std::vector<uint32_t> make_qmd(Generation generation, const Shader &shader, uint64_t code, uint64_t constants, uint32_t constantBytes, uint32_t groups);

class Compute;
// Page tables in VRAM (MMU version 2, and 3 on Blackwell), for 48-bit addresses
class AddressSpace {
public:
    // Host memory that clients see has its own address here, so all of it must lie below this: on the Altra that is within
    // the first 4 GiB, on the Pi 5 in the 16 GiB from 1 << 36.
    static constexpr uint64_t kPrivate = 5ull << 34;
    explicit AddressSpace(Compute &compute, uint64_t root = 0); // 0: a new one
    enum Flags : uint32_t { kHost = 1, kReadOnly = 2, kPrivileged = 4, kKind = 8 }; // kKind times wf_nv_kind()'s argument
    void map(uint64_t address, uint64_t physical, bool huge, uint32_t flags); // 4 KiB, or 2 MiB
    uint64_t reserve(uint64_t size, uint64_t alignment);                      // an address range that is still free
    // VRAM address of the table whose entries each stand for 2^shift bytes (47, 38, 29, 21 or 12), made if it is missing
    uint64_t table(int shift, uint64_t address);
    int top() const { return version3_ ? 56 : 47; } // the root's shift
    uint64_t root() const { return root_; }

private:
    Compute &c_;
    const bool version3_;
    uint64_t root_ = 0, next_ = kPrivate;
    std::map<std::pair<int, uint64_t>, uint64_t> tables_;
};

class Compute {
public:
    Compute(Bus &bus, Gsp &gsp, const StaticInfo &info);
    // What the kernel's WindfallAccelerator needs to put its clients' work into the channel (WF_SEL_HANDOFF)
    using Handoff = std::array<uint64_t, 14>;
    // Lets every client's shaders reach the VRAM that is left at kVramBase and the host window, from `taken` on, at its bus
    // address, and the CPU that VRAM through BAR1. The channels are the kernel's from then on: call only watch(), handoff(),
    // finished() and stop(). The answer is for the first channel. With host: the window is that memory, wherever it is on the bus.
    Handoff share(uint64_t window, uint64_t windowSize, uint64_t taken, const Memory *host = nullptr);
    uint32_t finished() const; // after share(): how much of the clients' work the card has done, all channels together. Only differences say something
    uint64_t copies() const;     // after share(): in[14] for the kernel (WF_NV_COPIES), or 0
    Handoff handoff(uint32_t channel) const; // after share(): the same for another channel, which has its own ring and fence
    // VRAM for the display, 2 MiB aligned, which every client's shaders reach too: before share(). `more`: other bytes, zero at first,
    // which the CPU reaches. far: it doesn't need to reach the pictures, so they don't take any of what it reaches
    struct ShowArea { uint64_t pictures = 0, rest = 0; };
    ShowArea show_area(uint64_t size, uint64_t more, bool far = false);
    // Addresses that show the card other host memory than its own, which it can only read, unless `write`: range() before share(), point() at any
    // time. physical: on the bus. was: how many bytes the last point() there had
    uint64_t range(uint64_t size);
    void point(uint64_t address, uint64_t physical, uint64_t size, uint64_t was, bool write = false);
    void watch(uint32_t us); // handles the firmware's messages for a while; throws Error if the first channel has failed. Another
                             // one's client hears of it from the kernel (WF_NV_LOST), and the rest goes on
    static constexpr uint64_t kVramBase = 1ull << 37; // and again wf_nv_kind() further on

    Generation generation() const { return gsp_.generation(); }
    uint32_t copy_class() const { return classes().copy; }
    void start(uint32_t channels = 1); // 1 to 32, each with an engine state of its own; throws Error; Gsp::stop() cleans up on the card, also then
    // Right after start(): up to `most` channels on a copy engine that works while the graphics engine draws. Each has copied something
    // when this returns. 0: this card has none for us, `why` says why, and everything else goes on
    uint32_t open_copies(uint32_t most, std::string &why);
    void stop();  // before Gsp::stop(), if all went well
    int performance_state();     // 0 (fastest) to 15, or -1 if the firmware doesn't say
    bool boost(bool on);         // asks for the fastest state until boost(false); false: refused

    // Engines beside the graphics engine, each with a channel of its own: open them after start() and before share(). Commands
    // then go in through BAR1 (video.cpp), from any thread, but one at a time.
    enum class Unit { Copy, Decoder, Encoder };
    static constexpr uint32_t kUnitRing = 0x4000, kUnitSlots = 16, kUnitSlot = 0x400; // the ring, then room for that many pieces of commands
    struct UnitChannel {
        uint32_t id = 0, handle = 0, cls = 0, engine = 0, doorbell = 0;
        uint32_t put = 0; // where the ring goes on
        uint64_t ring = 0, userd = 0; // in VRAM
    };
    std::vector<UnitChannel> open_units(Unit unit, uint32_t most); // none: the card has no such engine
    std::vector<uint32_t> take_lost_units() { return std::exchange(lostUnits_, {}); } // the handles of those that watch() heard of

    struct Buffer {
        uint64_t address = 0, size = 0; // address: for shaders
        uint64_t vram = 0;              // where in VRAM, or 0 and
        Memory host;                    // in host memory
    };
    Buffer host_buffer(size_t size);
    Buffer vram_buffer(uint64_t size);
    void upload(const Buffer &to, const void *data, size_t size);
    void download(const Buffer &from, void *data, size_t size);
    void fence(uint32_t channel = 0); // sends nothing but a fence through the channel, and waits for it
    void run(const Shader &shader, const std::vector<uint64_t> &constants, uint32_t groups); // and waits

private:
    friend class AddressSpace;
    friend class Display;
    friend class Sensors;
    struct ContextBuffer {
        uint16_t id;
        uint64_t size, alignment;
        bool global, initialize, readOnly;
        uint64_t vram = 0;
    };
    struct Classes { uint32_t channel, graphics, compute, copy, inlined, decoder, encoder; };
    const Classes &classes() const;
    bool blackwell() const { return gsp_.generation() == Generation::Blackwell; }
    uint32_t doorbell(uint32_t channel) const { return doorbell(runlist_, channel); }
    uint32_t doorbell(uint32_t runlist, uint32_t channel) const;
    uint64_t video_state(uint32_t engine); // how much memory an engine wants for its state
    void move_window(uint64_t address);
    uint32_t vram_rd32(uint64_t address);
    void vram_wr32(uint64_t address, uint32_t value);
    void vram_wr64(uint64_t address, uint64_t value);
    uint64_t vram_alloc(uint64_t size, uint64_t alignment, bool clear);     // from the end of VRAM
    uint64_t vram_alloc_low(uint64_t size, uint64_t alignment, bool clear); // from its start, where BAR1 reaches
    std::vector<uint8_t> control(uint32_t client, uint32_t object, uint32_t command, const void *params, size_t size);
    uint32_t try_control(uint32_t client, uint32_t object, uint32_t command, void *params, size_t size); // 0, or why it's refused; `params` may tell more
    void alloc(uint32_t client, uint32_t parent, uint32_t object, uint32_t cls, const void *params, size_t size);
    void free(uint32_t client, uint32_t object);
    void make_client(uint32_t client);
    void make_channel(uint32_t client, uint32_t id, bool privileged, uint64_t instance, uint64_t ring, uint32_t ringEntries, uint32_t engine = 1);
    UnitChannel open_unit(Unit unit, uint32_t engine, uint32_t instance, uint32_t runlist);
    UnitChannel open_copier();
    void promote(uint32_t client, uint32_t channel, AddressSpace &space, bool golden);
    void query();
    void golden_context();
    void flush_tlb();
    void flush_tlb(uint64_t root, uint32_t what);
    void clear(uint64_t vram, uint64_t size);
    struct Channel {
        uint32_t id = 0;
        uint64_t instance = 0; // in VRAM, and its USERD behind it
        Buffer ring;           // also the kernel's commands and its fence
        uint32_t put = 0;
        uint32_t doorbell = 0, objects = 0; // objects: of one for copies, that the firmware has
    };
    void open_channel(Channel &channel);
    void place_channel(Channel &channel);
    void open_copy(Channel &channel, uint32_t engine, uint32_t runlist);
    void submit(Channel &channel, const std::vector<uint32_t> &commands);

    Bus &bus_;
    Gsp &gsp_;
    const StaticInfo info_;
    uint64_t showArea_ = 0, far_ = 0, farSize_ = 0, vramStart_ = 0, vramEnd_ = 0, window_ = ~0ull;
    uint64_t bar1Entry_ = 0; // what the firmware had in BAR1's page directory
    bool shared_ = false;
    std::vector<ContextBuffer> contextBuffers_;
    uint32_t runlist_ = 0, copyEngine_ = 0, methodBufferSize_ = 0; // copyEngine_: the one that a graphics channel's copies go to, or 0
    std::vector<Memory> methodBuffers_;
    std::unique_ptr<AddressSpace> space_;
    std::vector<Channel> channels_, copies_;
    uint32_t copiesEngine_ = 0;
    std::vector<UnitChannel> units_;
    std::vector<uint32_t> lostUnits_;
    struct EngineEntry { uint32_t engine, runlist, description; };
    std::vector<EngineEntry> engines_; // the device table
    Handoff sharedArea_{};
    Buffer commands_, fence_, launch_;
    uint32_t fenceValue_ = 0;
};

// Runs the Collatz shader on 64 * groups numbers and compares the results with the CPU's. Throws Error if one is wrong.
void test_collatz(Compute &compute, uint32_t groups, bool inVram);

} // namespace windfall::nvidia
