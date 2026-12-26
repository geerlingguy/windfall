// SPDX-License-Identifier: MIT
#include "compute.hpp"
#include "rm_abi.hpp"
#include "shaders/collatz.hpp"

#include <algorithm>
#include <cstring>

namespace windfall::nvidia {
namespace {

constexpr uint64_t kPage = 4096, kHugePage = 2 << 20;
constexpr uint32_t kGoldenClient = 0xc1d00001, kClient = 0xc1d00002; // our handles, the same numbers as nouveau's
constexpr uint32_t kDeviceHandle = 0xde1d0000, kSubdeviceHandle = 0x5d1d0000, kSpaceHandle = 0x90f10000;
constexpr uint32_t kChannelHandle = 0xf1f00000, k3dHandle = 0x97000000, kComputeHandle = 0xc7c00000;
constexpr uint32_t kGoldenChannel = 1, kChannel = 2;
constexpr uint32_t kUserd = 0x1000, kGpPut = 0x8c; // within a channel's VRAM: the instance block, then USERD
constexpr uint32_t kRingEntries = 512, kCommandWords = 1024;

uint64_t up(uint64_t v, uint64_t to) { return (v + to - 1) / to * to; }

// Commands: "count" values for the registers of an engine from "method" on
enum { kHostUnit = 0, kComputeUnit = 1 };
void put(std::vector<uint32_t> &c, uint32_t unit, uint32_t method, std::initializer_list<uint32_t> values) {
    c.push_back(1u << 29 | uint32_t(values.size()) << 16 | unit << 13 | method >> 2);
    c.insert(c.end(), values);
}
uint32_t low(uint64_t v) { return uint32_t(v); }
uint32_t high(uint64_t v) { return uint32_t(v >> 32); }

} // namespace

std::array<uint32_t, 64> make_qmd(const Shader &s, uint64_t code, uint64_t constants, uint32_t constantBytes, uint32_t groups) {
    // Bit numbers from clc6c0qmd.h (NVC6C0_QMDV03_00)
    std::array<uint32_t, 64> q{};
    const auto set = [&](uint32_t lowest, uint32_t bits, uint64_t value) {
        if (bits < 64 && value >> bits) fail("launch: 0x%llx doesn't fit the %u bits at %u", (unsigned long long)value, bits, lowest);
        for (uint32_t i = 0; i < bits; i++) q[(lowest + i) / 32] |= uint32_t(value >> i & 1) << (lowest + i) % 32;
    };
    set(134, 1, 1);           // cache global memory
    set(368, 2, 1);           // at the end, make its writes visible to the host
    set(378, 1, 1);           // no limit on calls
    set(384, 32, groups);     // width, height, depth
    set(416, 16, 1);
    set(448, 16, 1);
    set(562, 6, 1);           // shared memory: at least none
    set(569, 6, 100 / 4 + 1); // at most 100 KiB
    set(580, 4, 3);           // version 3.0
    set(592, 16, s.localSize);
    set(608, 16, 1);
    set(624, 16, 1);
    set(640, 1, 1); // constant buffer 0
    set(648, 9, s.registers);
    set(657, 6, 1);
    set(763, 5, s.barriers);
    set(1024, 40, constants);
    set(1075, 13, constantBytes / 16);
    set(1536, 49, code);
    return q;
}

// ---------------------------------------------------------------------------
// VRAM and page tables
// ---------------------------------------------------------------------------
Compute::Compute(Bus &bus, Gsp &gsp, const StaticInfo &info) : bus_(bus), gsp_(gsp), info_(info) {
    const auto largest = std::max_element(info_.usable.begin(), info_.usable.end(), [](const Region &a, const Region &b) { return a.size < b.size; });
    if (largest == info_.usable.end()) fail("the firmware names no usable VRAM");
    vramNext_ = up(largest->address, kHugePage);
    vramEnd_ = largest->address + largest->size;
}

// A window of 1 MiB into VRAM, among the registers. Slow, but there on every card.
uint32_t Compute::vram_rd32(uint64_t a) {
    if (const uint64_t base = a & ~0xfffffull; base != window_) bus_.wr32(0x1700, uint32_t((window_ = base) >> 16));
    return bus_.rd32(0x700000 + uint32_t(a & 0xfffff));
}
void Compute::vram_wr32(uint64_t a, uint32_t v) {
    if (const uint64_t base = a & ~0xfffffull; base != window_) bus_.wr32(0x1700, uint32_t((window_ = base) >> 16));
    bus_.wr32(0x700000 + uint32_t(a & 0xfffff), v);
}
void Compute::vram_wr64(uint64_t a, uint64_t v) {
    vram_wr32(a, low(v));
    vram_wr32(a + 4, high(v));
}
uint64_t Compute::vram_alloc(uint64_t size, uint64_t alignment, bool clear) {
    const uint64_t at = up(vramNext_, std::max(alignment, kPage));
    size = up(size, kPage);
    if (at + size > vramEnd_) fail("no VRAM left for 0x%llx bytes", (unsigned long long)size);
    vramNext_ = at + size;
    for (uint64_t i = 0; clear && i < size; i += 4) vram_wr32(at + i, 0);
    return at;
}

AddressSpace::AddressSpace(Compute &c) : c_(c), root_(c.vram_alloc(kPage, kPage, true)) {}

// Levels: 0 has an entry per 128 TiB, 1 per 256 GiB, 2 per 512 MiB, 3 per 2 MiB (16 bytes each), 4 per page.
constexpr int kShift[] = {47, 38, 29, 21, 12};
uint64_t AddressSpace::table(int level, uint64_t address) {
    if (!level) return root_;
    const uint64_t number = address >> kShift[level - 1];
    uint64_t &t = tables_[{level, number}];
    if (t) return t;
    const uint64_t parent = table(level - 1, address);
    t = c_.vram_alloc(kPage, kPage, true);
    // An entry per 2 MiB has two halves: a table for 64 KiB pages, which we don't use, and one for 4 KiB pages.
    const uint64_t index = level == 1 ? number & 3 : level == 4 ? number & 255 : number & 511;
    c_.vram_wr64(parent + index * (level == 4 ? 16 : 8) + (level == 4 ? 8 : 0), t >> 4 | 1 << 1);
    return t;
}
void AddressSpace::map(uint64_t address, uint64_t physical, bool huge, uint32_t flags) {
    const uint64_t size = huge ? kHugePage : kPage;
    if ((address | physical) & (size - 1) || address >> 48) fail("can't map 0x%llx to 0x%llx", (unsigned long long)address, (unsigned long long)physical);
    uint64_t entry = physical >> 4 | 1;
    if (flags & kHost) entry |= 2 << 1 | 1 << 3; // coherent, not cached on the card
    if (flags & kPrivileged) entry |= 1 << 5;
    if (flags & kReadOnly) entry |= 1 << 6;
    const int level = huge ? 3 : 4;
    c_.vram_wr64(table(level, address) + (huge ? (address >> 21 & 255) * 16 : (address >> 12 & 511) * 8), entry);
}
uint64_t AddressSpace::reserve(uint64_t size, uint64_t alignment) {
    const uint64_t at = up(next_, std::max(alignment, kHugePage)); // so that no 2 MiB hold both page sizes
    next_ = at + size + kPage;                                    // and an access past the end faults
    return at;
}
void Compute::flush_tlb() {
    vram_rd32(space_->root()); // our writes to the tables have arrived
    bus_.wr32(0xb830a0, uint32_t(space_->root() >> 8));
    bus_.wr32(0xb830a4, 0);
    bus_.wr32(0xb830b0, 0x80000001); // everything in this address space
    for (const uint64_t end = bus_.now_us() + 2000000; bus_.rd32(0xb830b0) & 0x80000000;) {
        if (bus_.now_us() > end) fail("the card doesn't drop its old address translations");
        bus_.delay_us(1);
    }
}

Compute::Buffer Compute::host_buffer(size_t size) {
    Buffer b;
    b.host = bus_.alloc(size);
    b.size = b.host.size;
    b.address = space_->reserve(b.size, kPage);
    for (uint64_t i = 0; i < b.size; i += kPage) space_->map(b.address + i, b.host.address(i), false, AddressSpace::kHost);
    flush_tlb();
    return b;
}
Compute::Buffer Compute::vram_buffer(uint64_t size) {
    Buffer b;
    b.size = up(size, kHugePage);
    b.vram = vram_alloc(b.size, kHugePage, false);
    b.address = space_->reserve(b.size, kHugePage);
    for (uint64_t i = 0; i < b.size; i += kHugePage) space_->map(b.address + i, b.vram + i, true, 0);
    flush_tlb();
    return b;
}
void Compute::upload(const Buffer &to, const void *data, size_t size) {
    if (size > to.size || size & 3) fail("an upload of 0x%zx bytes into 0x%llx", size, (unsigned long long)to.size);
    if (!to.vram) memcpy(to.host.cpu, data, size);
    else for (size_t i = 0; i < size; i += 4) {
        uint32_t v;
        memcpy(&v, static_cast<const uint8_t *>(data) + i, 4);
        vram_wr32(to.vram + i, v);
    }
}
void Compute::download(const Buffer &from, void *data, size_t size) {
    if (size > from.size || size & 3) fail("a download of 0x%zx bytes from 0x%llx", size, (unsigned long long)from.size);
    if (!from.vram) memcpy(data, from.host.cpu, size);
    else for (size_t i = 0; i < size; i += 4) {
        const uint32_t v = vram_rd32(from.vram + i);
        memcpy(static_cast<uint8_t *>(data) + i, &v, 4);
    }
}

// ---------------------------------------------------------------------------
// Objects in the firmware
// ---------------------------------------------------------------------------
std::vector<uint8_t> Compute::control(uint32_t client, uint32_t object, uint32_t command, const void *params, size_t size) {
    rm::ControlHeader h{client, object, command, 0, uint32_t(size), 0};
    std::vector<uint8_t> b(sizeof h + size);
    memcpy(b.data(), &h, sizeof h);
    memcpy(b.data() + sizeof h, params, size);
    b = gsp_.request(rm::kControl, b);
    window_ = ~0ull; // in case the firmware moved the window into VRAM for itself
    if (b.size() < sizeof h) fail("command 0x%x: the answer has 0x%zx bytes", command, b.size());
    memcpy(&h, b.data(), sizeof h);
    if (h.status) fail("the firmware refuses command 0x%x with 0x%x", command, h.status);
    if (b.size() < sizeof h + size) fail("command 0x%x: the answer has 0x%zx bytes", command, b.size());
    return {b.begin() + sizeof h, b.end()};
}
void Compute::alloc(uint32_t client, uint32_t parent, uint32_t object, uint32_t cls, const void *params, size_t size) {
    rm::AllocHeader h{client, parent, object, cls, 0, uint32_t(size), 0, 0};
    std::vector<uint8_t> b(sizeof h + size);
    memcpy(b.data(), &h, sizeof h);
    if (size) memcpy(b.data() + sizeof h, params, size);
    b = gsp_.request(rm::kAlloc, b);
    window_ = ~0ull;
    if (b.size() < sizeof h) fail("object of class 0x%x: the answer has 0x%zx bytes", cls, b.size());
    memcpy(&h, b.data(), sizeof h);
    if (h.status) fail("the firmware refuses an object of class 0x%x with 0x%x", cls, h.status);
}
void Compute::free(uint32_t client, uint32_t object) {
    const rm::Free f{client, 0, object, 0};
    std::vector<uint8_t> b(sizeof f);
    memcpy(b.data(), &f, sizeof f);
    gsp_.request(rm::kFree, b);
    window_ = ~0ull;
}

void Compute::make_client(uint32_t client) {
    rm::RootParams root{};
    root.client = client;
    root.process = ~0u;
    alloc(client, client, client, rm::kRoot, &root, sizeof root);
    rm::DeviceParams device{};
    device.clientShare = client;
    alloc(client, client, kDeviceHandle, rm::kDevice, &device, sizeof device);
    const rm::SubdeviceParams subdevice{};
    alloc(client, kDeviceHandle, kSubdeviceHandle, rm::kSubdevice, &subdevice, sizeof subdevice);
}

void Compute::query() {
    const auto ask = [&](uint32_t command, auto params) {
        const auto b = control(info_.client, info_.subdevice, command, &params, sizeof params);
        memcpy(&params, b.data(), sizeof params);
        return params;
    };
    const auto table = ask(rm::kDeviceTable, rm::DeviceTable{});
    bool found = false;
    for (uint32_t i = 0; i < std::min(table.count, 32u) && !found; i++)
        if (table.entry[i].data[rm::kEngineType] == rm::kGraphicsEngine) runlist_ = table.entry[i].data[rm::kRunlist], found = true;
    if (!found) fail("the firmware lists no graphics engine among %u", table.count);
    struct MethodBufferSize { uint32_t size; };
    methodBufferSize_ = ask(rm::kMethodBufferSize, MethodBufferSize{}).size;
    if (!methodBufferSize_ || methodBufferSize_ > kHugePage) fail("a method buffer of 0x%x bytes", methodBufferSize_);

    // The memory that the graphics engine wants for a context. In: the firmware's numbers for them, by query and by use.
    static constexpr struct { uint8_t number; uint16_t id; bool global, initialize, readOnly; } kBuffers[] = {
        {0x00, 0, false, true, false},  // the context itself
        {0x10, 2, false, true, false},  // patch
        {0x11, 3, true, false, false},  // bundles
        {0x12, 4, true, false, false},  // page pool
        {0x13, 5, true, false, false},  // attributes
        {0x14, 6, true, false, false},  // RTV
        {0x17, 9, true, true, false},   // events
        {0x18, 10, true, true, true},   // map of registers that are allowed
        {0x18, 11, true, true, true},   // and one without limits
    };
    const auto sizes = ask(rm::kContextBuffers, rm::ContextBuffers{});
    for (const auto &k : kBuffers) {
        uint64_t size = sizes.engine[0][k.number].size;
        if (!size || size > 256 << 20) fail("context buffer %u has 0x%llx bytes", k.id, (unsigned long long)size);
        if (!k.id) size = up(size, kPage) + 64 * kPage; // headers for sub-contexts
        uint64_t alignment = size >= kHugePage ? kHugePage : size >= 0x10000 ? 0x10000 : kPage;
        if (k.id == 5) while (alignment < size) alignment *= 2;
        contextBuffers_.push_back({k.id, size, alignment, k.global, k.initialize, k.readOnly, 0});
    }
}

void Compute::make_channel(uint32_t client, uint32_t id, bool privileged, uint64_t instance, uint64_t ring, uint32_t ringEntries) {
    methodBuffers_.push_back(bus_.alloc(methodBufferSize_));
    rm::ChannelParams p{};
    p.ring = ring;
    p.ringEntries = ringEntries;
    // The number of the channel follows from its place among the USERDs, 8 in a page.
    p.flags = (privileged ? 1 << 5 : 0) | id % 8 << 8 | id / 8 << 12 | 1 << 21;
    p.addressSpace = kSpaceHandle;
    p.engine = rm::kGraphicsEngine;
    p.instance = {instance, 0x1000, rm::kVideoMemory, 1};
    p.userd = {instance + kUserd, 0x200, rm::kVideoMemory, 1};
    p.ramfc = {instance, 0x200, rm::kVideoMemory, 1};
    p.methodBuffer = {methodBuffers_.back().address(), methodBufferSize_, rm::kHostMemory, 0};
    p.internalFlags = (privileged ? 1 : 0) | 1 << 2 | 1 << 4; // no error notifiers
    alloc(client, kDeviceHandle, kChannelHandle | id, rm::kAmpereChannel, &p, sizeof p);
}

// Gives the firmware the memory for a channel's context. Some of it is shared by all channels: the golden one brings it.
void Compute::promote(uint32_t client, uint32_t channel, AddressSpace &space, bool golden) {
    rm::PromoteContext p{};
    p.engine = rm::kGraphicsEngine;
    p.channelClient = client;
    p.object = channel;
    for (auto &b : contextBuffers_) {
        const bool own = golden || !b.global;
        if (!own && b.id == 11) continue;
        auto &e = p.entry[p.count++];
        e.id = b.id;
        e.initialize = own && b.initialize;
        e.notMapped = golden && b.id == 10;
        const bool huge = b.size >= kHugePage;
        const uint64_t page = huge ? kHugePage : kPage, size = up(b.size, page);
        uint64_t vram = b.vram;
        if (own) {
            vram = vram_alloc(size, huge ? kHugePage : b.size >= 0x10000 ? 0x10000 : kPage, b.initialize);
            if (b.global) b.vram = vram;
        }
        if (!e.notMapped) {
            e.address = space.reserve(size, b.alignment);
            for (uint64_t i = 0; i < size; i += page)
                space.map(e.address + i, vram + i, huge, AddressSpace::kPrivileged | (b.readOnly ? uint32_t(AddressSpace::kReadOnly) : 0));
        }
        if (e.initialize) e.physical = vram, e.size = b.size, e.attributes = 4;
    }
    vram_rd32(space.root());
    control(client, kSubdeviceHandle, rm::kPromoteContext, &p, sizeof p);
}

// The firmware makes the state every context starts from when the first graphics object appears. That takes a channel.
void Compute::golden_context() {
    make_client(kGoldenClient);
    const rm::AddressSpaceParams space{};
    alloc(kGoldenClient, kDeviceHandle, kSpaceHandle, rm::kAddressSpace, &space, sizeof space);
    AddressSpace tables(*this);
    rm::ReservedPdes r{};
    r.pageSize = rm::kReservedSize;
    r.low = rm::kReservedStart;
    r.high = rm::kReservedStart + rm::kReservedSize - 1;
    r.levels = 3;
    for (int i = 0; i < 3; i++) {
        auto &l = r.level[i];
        l.address = tables.table(i, rm::kReservedStart);
        l.size = i ? kPage : 4 * 8;
        l.aperture = 1;
        l.shift = uint8_t(kShift[i]);
    }
    vram_rd32(tables.root());
    control(kGoldenClient, kSpaceHandle, rm::kCopyReservedPdes, &r, sizeof r);
    const uint32_t channel = kChannelHandle | kGoldenChannel;
    make_channel(kGoldenClient, kGoldenChannel, true, vram_alloc(0x2000, kPage, true), 0, kRingEntries);
    promote(kGoldenClient, channel, tables, true);
    alloc(kGoldenClient, channel, k3dHandle, rm::kAmpere3d, nullptr, 0);
    // The firmware keeps a copy of its own.
    for (const uint32_t object : {k3dHandle, channel, kSpaceHandle, kSubdeviceHandle, kDeviceHandle, kGoldenClient}) free(kGoldenClient, object);
}

void Compute::start() {
    query();
    golden_context();
    make_client(kClient);
    space_ = std::make_unique<AddressSpace>(*this);
    rm::AddressSpaceParams space{};
    space.flags = rm::kExternallyOwned;
    alloc(kClient, kDeviceHandle, kSpaceHandle, rm::kAddressSpace, &space, sizeof space);
    rm::PageDirectory directory{};
    directory.address = space_->root();
    directory.entries = 4;
    directory.addressSpace = kSpaceHandle;
    control(kClient, kDeviceHandle, rm::kSetPageDirectory, &directory, sizeof directory);

    ring_ = host_buffer(kRingEntries * 8);
    commands_ = host_buffer(kCommandWords * 4);
    fence_ = host_buffer(kPage);
    launch_ = host_buffer(0x10000);
    instance_ = vram_alloc(0x2000, kPage, true);
    const uint32_t channel = kChannelHandle | kChannel;
    make_channel(kClient, kChannel, false, instance_, ring_.address, kRingEntries);
    const rm::Bind bind{rm::kGraphicsEngine};
    control(kClient, channel, rm::kBind, &bind, sizeof bind);
    const rm::Schedule schedule{1, 0};
    control(kClient, channel, rm::kSchedule, &schedule, sizeof schedule);
    promote(kClient, channel, *space_, false);
    flush_tlb();
    alloc(kClient, channel, kComputeHandle, rm::kAmpereCompute, nullptr, 0);

    // Where shaders see shared and scratch memory: below everything that reserve() gives out
    std::vector<uint32_t> c;
    put(c, kComputeUnit, 0x0000, {rm::kAmpereCompute});
    put(c, kComputeUnit, 0x02a0, {0, 0xfe000000});
    put(c, kComputeUnit, 0x07b0, {0, 0xff000000});
    submit(c);
}

void Compute::stop() {
    const uint32_t channel = kChannelHandle | kChannel;
    free(kClient, kComputeHandle);
    free(kClient, channel);
    const rm::UnsetPageDirectory unset{kSpaceHandle, 0};
    control(kClient, kDeviceHandle, rm::kUnsetPageDirectory, &unset, sizeof unset);
    for (const uint32_t object : {kSpaceHandle, kSubdeviceHandle, kDeviceHandle, kClient}) free(kClient, object);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
// One at a time: each waits for its fence, so the next may overwrite its commands.
void Compute::submit(const std::vector<uint32_t> &commands) {
    std::vector<uint32_t> c = commands;
    // The fence: once the engine is idle, write the next number
    put(c, kHostUnit, 0x005c, {low(fence_.address), high(fence_.address), ++fenceValue_, 0, 1 | 1 << 20});
    if (c.size() > kCommandWords) fail("too many commands");
    memcpy(commands_.host.cpu, c.data(), c.size() * 4);
    const uint64_t entry = commands_.address | uint64_t(c.size()) << 42;
    memcpy(ring_.host.cpu + put_ * 8, &entry, 8);
    put_ = (put_ + 1) % kRingEntries;
    window_ = ~0ull;
    bus_.barrier();
    vram_wr32(instance_ + kUserd + kGpPut, put_);
    vram_rd32(instance_ + kUserd + kGpPut); // it has arrived
    bus_.wr32(0xbb0090, runlist_ << 16 | kChannel);

    const auto *value = reinterpret_cast<const uint32_t *>(fence_.host.cpu);
    for (const uint64_t end = bus_.now_us() + 5000000; __atomic_load_n(value, __ATOMIC_ACQUIRE) != fenceValue_;) {
        gsp_.poll(0);
        if (const std::string error = gsp_.channel_error(); !error.empty()) fail("%s", error.c_str());
        if (bus_.now_us() > end) fail("no fence %u from the card after 5 s (at %u, ring read up to %u of %u)", fenceValue_, *value,
                                      vram_rd32(instance_ + kUserd + 0x88), put_);
        bus_.delay_us(10);
    }
    bus_.barrier();
}
void Compute::fence() { submit({}); }

void Compute::run(const Shader &s, const std::vector<uint64_t> &constants, uint32_t groups) {
    constexpr size_t kConstants = 0x100, kCode = 0x1000;
    const size_t bytes = s.words * 4;
    // The card reads ahead of the code, so the end of it must not be the end of the memory.
    if (constants.size() * 8 > 0x100 || kCode + bytes + 0x1000 > launch_.size) fail("the shader or its constants are too large");
    const auto qmd = make_qmd(s, launch_.address + kCode, launch_.address + kConstants, 0x100, groups);
    uint8_t *const p = launch_.host.cpu;
    memcpy(p, qmd.data(), sizeof qmd);
    memset(p + kConstants, 0, 0x100);
    memcpy(p + kConstants, constants.data(), constants.size() * 8);
    memcpy(p + kCode, s.code, bytes);
    std::vector<uint32_t> c;
    put(c, kComputeUnit, 0x021c, {1 << 12 | 1 << 4 | 1}); // forget cached code, data and constants
    put(c, kComputeUnit, 0x0298, {0});                    // and launches
    put(c, kComputeUnit, 0x02b4, {uint32_t(launch_.address >> 8)});
    put(c, kComputeUnit, 0x02c0, {3}); // fetch it and go
    submit(c);
}

void test_collatz(Compute &c, uint32_t groups, bool inVram) {
    const Shader shader{collatz::kCode, std::size(collatz::kCode), collatz::kRegisters, collatz::kBarriers, collatz::kLocalSize};
    const uint32_t n = groups * collatz::kLocalSize;
    if (n > 77670) fail("%u numbers are too many: the next one's sequence is close to 32 bits", n);
    std::vector<uint32_t> in(n), out(n, 0xffffffff);
    for (uint32_t i = 0; i < n; i++) in[i] = i;
    const auto buffer = [&] { return inVram ? c.vram_buffer(n * 4) : c.host_buffer(n * 4); };
    const auto from = buffer(), to = buffer();
    c.upload(from, in.data(), n * 4);
    c.upload(to, out.data(), n * 4);
    c.run(shader, {from.address, to.address}, groups);
    c.download(to, out.data(), n * 4);
    uint32_t wrong = 0, first = 0, want = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t steps = 0;
        for (uint32_t v = i; v > 1; steps++) v = v & 1 ? 3 * v + 1 : v / 2;
        const uint32_t right = steps << 16 ^ i / collatz::kLocalSize;
        if (out[i] != right && !wrong++) first = i, want = right;
    }
    if (wrong) fail("%u of %u results are wrong, the first at %u: 0x%x, want 0x%x", wrong, n, first, out[first], want);
}

} // namespace windfall::nvidia
