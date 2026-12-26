// SPDX-License-Identifier: MIT
// Runs compute shaders on a GA10x card whose GSP firmware is up: an address space, a channel to send commands through, and
// launches on it. The steps follow nouveau (Linux, MIT): fifo.c, gr.c and vmm.c in nvkm/subdev/gsp/rm, vmmgp100.c.
#pragma once
#include "gsp.hpp"

#include <array>
#include <map>
#include <memory>

namespace windfall::nvidia {

struct Shader {
    const uint32_t *code = nullptr;
    size_t words = 0;
    uint32_t registers = 0, barriers = 0, localSize = 0; // no scratch or shared memory yet
};
// The description of a launch that the card reads (QMD version 3)
std::array<uint32_t, 64> make_qmd(const Shader &shader, uint64_t code, uint64_t constants, uint32_t constantBytes, uint32_t groups);

class Compute;
// Page tables in VRAM (MMU version 2), for 48-bit addresses
class AddressSpace {
public:
    explicit AddressSpace(Compute &compute);
    enum Flags : uint32_t { kHost = 1, kReadOnly = 2, kPrivileged = 4 };
    void map(uint64_t address, uint64_t physical, bool huge, uint32_t flags); // 4 KiB, or 2 MiB
    uint64_t reserve(uint64_t size, uint64_t alignment);                      // an address range that is still free
    uint64_t table(int level, uint64_t address); // VRAM address of a table, made if it is missing. 0: the root
    uint64_t root() const { return root_; }

private:
    Compute &c_;
    uint64_t root_ = 0, next_ = 1ull << 36;
    std::map<std::pair<int, uint64_t>, uint64_t> tables_;
};

class Compute {
public:
    Compute(Bus &bus, Gsp &gsp, const StaticInfo &info);
    void start(); // throws Error; Gsp::stop() cleans up on the card, also then
    void stop();  // before Gsp::stop(), if all went well

    struct Buffer {
        uint64_t address = 0, size = 0; // address: for shaders
        uint64_t vram = 0;              // where in VRAM, or 0 and
        Memory host;                    // in host memory
    };
    Buffer host_buffer(size_t size);
    Buffer vram_buffer(uint64_t size);
    void upload(const Buffer &to, const void *data, size_t size);
    void download(const Buffer &from, void *data, size_t size);
    void fence(); // sends nothing but a fence through the channel, and waits for it
    void run(const Shader &shader, const std::vector<uint64_t> &constants, uint32_t groups); // and waits

private:
    friend class AddressSpace;
    struct ContextBuffer {
        uint16_t id;
        uint64_t size, alignment;
        bool global, initialize, readOnly;
        uint64_t vram = 0;
    };
    uint32_t vram_rd32(uint64_t address);
    void vram_wr32(uint64_t address, uint32_t value);
    void vram_wr64(uint64_t address, uint64_t value);
    uint64_t vram_alloc(uint64_t size, uint64_t alignment, bool clear);
    std::vector<uint8_t> control(uint32_t client, uint32_t object, uint32_t command, const void *params, size_t size);
    void alloc(uint32_t client, uint32_t parent, uint32_t object, uint32_t cls, const void *params, size_t size);
    void free(uint32_t client, uint32_t object);
    void make_client(uint32_t client);
    void make_channel(uint32_t client, uint32_t id, bool privileged, uint64_t instance, uint64_t ring, uint32_t ringEntries);
    void promote(uint32_t client, uint32_t channel, AddressSpace &space, bool golden);
    void query();
    void golden_context();
    void flush_tlb();
    void submit(const std::vector<uint32_t> &commands);

    Bus &bus_;
    Gsp &gsp_;
    const StaticInfo info_;
    uint64_t vramNext_ = 0, vramEnd_ = 0, window_ = ~0ull;
    std::vector<ContextBuffer> contextBuffers_;
    uint32_t runlist_ = 0, methodBufferSize_ = 0;
    std::vector<Memory> methodBuffers_;
    std::unique_ptr<AddressSpace> space_;
    uint64_t instance_ = 0;
    Buffer ring_, commands_, fence_, launch_;
    uint32_t put_ = 0, fenceValue_ = 0;
};

// Runs the Collatz shader on 64 * groups numbers and compares the results with the CPU's. Throws Error if one is wrong.
void test_collatz(Compute &compute, uint32_t groups, bool inVram);

} // namespace windfall::nvidia
