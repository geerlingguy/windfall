// SPDX-License-Identifier: MIT
#include "compute.hpp"
#include "rm_abi.hpp"
#include "shaders/collatz.hpp"
#include "shaders/collatz_blackwell.hpp"

#include <algorithm>
#include <cstring>

namespace windfall::nvidia {
namespace {

constexpr uint64_t kPage = 4096, kHugePage = 2 << 20;
// Where shaders see shared and scratch memory, 16 MiB each. Blackwell wants the shared window at a multiple of 4 GiB (Mesa's
// nvk_push_dispatch_state_init) and stops the channel with error 69 otherwise.
constexpr uint64_t kSharedWindow = 0xfe000000, kSharedWindowBlackwell = 1ull << 32, kScratchWindow = 0xff000000;
constexpr uint32_t kGoldenClient = 0xc1d00001, kClient = 0xc1d00002; // our handles, the same numbers as nouveau's
constexpr uint32_t kDeviceHandle = 0xde1d0000, kSubdeviceHandle = 0x5d1d0000, kSpaceHandle = 0x90f10000;
constexpr uint32_t kChannelHandle = 0xf1f00000, k3dHandle = 0x97000000, kComputeHandle = 0xc7c00000, k2dHandle = 0x2d000000, kInlineHandle = 0xa1400000, kCopyHandle = 0xc7b50000;
constexpr uint32_t kGoldenChannel = 1, kFirstChannel = 2, kMostChannels = WF_NV_MAX_CHANNELS;
constexpr uint32_t kFirstCopy = kFirstChannel + kMostChannels; // channels that copy beside them
constexpr uint32_t kFirstUnit = 48, kUnitHandle = 0xcfb00000; // channels of other engines
static_assert(kFirstUnit >= kFirstCopy + WF_NV_MAX_COPIES);
constexpr uint32_t kCopyUnit = 4; // the subchannel that NVK uses, too
constexpr uint32_t kUserd = 0x1000; // within a channel's VRAM: the instance block, then USERD
constexpr uint32_t kRingEntries = WF_NV_RING_ENTRIES, kCommandWords = 1024;

uint64_t up(uint64_t v, uint64_t to) { return (v + to - 1) / to * to; }
uint64_t down(uint64_t v, uint64_t to) { return v / to * to; }

// Commands: "count" values for the registers of an engine from "method" on
void put(std::vector<uint32_t> &c, uint32_t unit, uint32_t method, std::initializer_list<uint32_t> values) {
    c.push_back(wf_nv_method(unit, method, uint32_t(values.size())));
    c.insert(c.end(), values);
}
uint32_t low(uint64_t v) { return uint32_t(v); }
uint32_t high(uint64_t v) { return uint32_t(v >> 32); }
template <class F> void append(std::vector<uint32_t> &c, uint32_t words, F write) { // with a function of windfall_nvidia.h
    c.resize(c.size() + words);
    write(&c[c.size() - words]);
}

} // namespace

std::vector<uint32_t> make_qmd(Generation g, const Shader &s, uint64_t code, uint64_t constants, uint32_t constantBytes, uint32_t groups) {
    const uint32_t card = g == Generation::Blackwell ? WF_NV_CARD_BLACKWELL : WF_NV_CARD;
    std::vector<uint32_t> q(wf_nv_qmd_dwords(card));
    const wf_nv_dispatch d{code, constants, constantBytes, s.registers, s.barriers, 0, 0, {s.localSize, 1, 1}, {groups, 1, 1}};
    wf_nv_qmd(card, q.data(), &d);
    return q;
}

// ---------------------------------------------------------------------------
// VRAM and page tables
// ---------------------------------------------------------------------------
Compute::Compute(Bus &bus, Gsp &gsp, const StaticInfo &info) : bus_(bus), gsp_(gsp), info_(info) {
    const auto largest = std::max_element(info_.usable.begin(), info_.usable.end(), [](const Region &a, const Region &b) { return a.size < b.size; });
    if (largest == info_.usable.end()) fail("the firmware names no usable VRAM");
    vramStart_ = up(largest->address, kHugePage);
    vramEnd_ = largest->address + largest->size;
}

// A window of 1 MiB into VRAM, among the registers. Slow, but there on every card.
void Compute::move_window(uint64_t a) {
    if (const uint64_t base = a & ~0xfffffull; base != window_) bus_.wr32(blackwell() ? 0x10fd40 : 0x1700, uint32_t((window_ = base) >> 16));
}
uint32_t Compute::vram_rd32(uint64_t a) {
    move_window(a);
    return bus_.rd32(0x700000 + uint32_t(a & 0xfffff));
}
void Compute::vram_wr32(uint64_t a, uint32_t v) {
    move_window(a);
    bus_.wr32(0x700000 + uint32_t(a & 0xfffff), v);
}
void Compute::vram_wr64(uint64_t a, uint64_t v) {
    vram_wr32(a, low(v));
    vram_wr32(a + 4, high(v));
}
void Compute::clear(uint64_t vram, uint64_t size) {
    for (uint64_t i = 0; i < size; i += 4) vram_wr32(vram + i, 0);
}
uint64_t Compute::vram_alloc(uint64_t size, uint64_t alignment, bool zero) {
    size = up(size, kPage);
    if (size > vramEnd_ - vramStart_ || down(vramEnd_ - size, std::max(alignment, kPage)) < vramStart_) fail("no VRAM left for 0x%llx bytes", (unsigned long long)size);
    vramEnd_ = down(vramEnd_ - size, std::max(alignment, kPage));
    if (zero) clear(vramEnd_, size);
    return vramEnd_;
}
uint64_t Compute::vram_alloc_low(uint64_t size, uint64_t alignment, bool zero) {
    const uint64_t at = up(vramStart_, std::max(alignment, kPage));
    size = up(size, kPage);
    if (at + size > vramEnd_) fail("no VRAM left for 0x%llx bytes", (unsigned long long)size);
    vramStart_ = at + size;
    if (zero) clear(at, size);
    return at;
}

AddressSpace::AddressSpace(Compute &c, uint64_t root) : c_(c), version3_(c.blackwell()), root_(root ? root : c.vram_alloc(kPage, kPage, true)) {}

// An entry stands for 64 PiB (version 3 only), 128 TiB, 256 GiB, 512 MiB, 2 MiB (16 bytes each) or a page.
constexpr int kShift[] = {56, 47, 38, 29, 21, 12};
uint64_t AddressSpace::table(int shift, uint64_t address) {
    if (shift == top()) return root_;
    const int above = *(std::find(std::begin(kShift), std::end(kShift), shift) - 1);
    const uint64_t number = address >> above;
    uint64_t &t = tables_[{shift, number}];
    if (t) return t;
    const uint64_t parent = table(above, address);
    t = c_.vram_alloc(kPage, kPage, true);
    // An entry per 2 MiB has two halves: a table for 64 KiB pages, which we don't use, and one for 4 KiB pages.
    const bool halves = above == 21;
    const uint64_t index = number & (above == 56 ? 1 : halves ? 255 : above == 47 && !version3_ ? 3 : 511);
    // in VRAM; version 3 also says that the card may remember it, and that the host's own page tables don't count
    c_.vram_wr64(parent + index * (halves ? 16 : 8) + (halves ? 8 : 0), version3_ ? t | 2 << 3 | 1 << 1 : t >> 4 | 1 << 1);
    return t;
}
void AddressSpace::map(uint64_t address, uint64_t physical, bool huge, uint32_t flags) {
    const uint64_t size = huge ? kHugePage : kPage;
    if ((address | physical) & (size - 1) || address >> 48) fail("can't map 0x%llx to 0x%llx", (unsigned long long)address, (unsigned long long)physical);
    uint64_t entry;
    if (version3_) {
        // what is allowed is one number: 0x10, 1 more for not cached on the card, 2 for privileged, 4 for read-only
        const uint64_t access = 0x10 | (flags & kHost ? 1 : 0) | (flags & kPrivileged ? 2 : 0) | (flags & kReadOnly ? 4 : 0);
        entry = physical | uint64_t(flags / kKind) << 8 | access << 3 | (flags & kHost ? 2 << 1 : 0) | 1; // 2: host memory, coherent
    } else {
        entry = physical >> 4 | 1;
        if (flags & kHost) entry |= 2 << 1 | 1 << 3; // coherent, not cached on the card
        if (flags & kPrivileged) entry |= 1 << 5;
        if (flags & kReadOnly) entry |= 1 << 6;
        entry |= uint64_t(flags / kKind) << 56;
    }
    c_.vram_wr64(table(huge ? 21 : 12, address) + (huge ? (address >> 21 & 255) * 16 : (address >> 12 & 511) * 8), entry);
}
uint64_t AddressSpace::reserve(uint64_t size, uint64_t alignment) {
    const uint64_t at = up(next_, std::max(alignment, kHugePage)); // so that no 2 MiB hold both page sizes
    next_ = at + size + kPage;                                    // and an access past the end faults
    return at;
}
void Compute::flush_tlb(uint64_t root, uint32_t what) {
    vram_rd32(root); // our writes to the tables have arrived
    bus_.wr32(0xb830a0, uint32_t(root >> 8));
    bus_.wr32(0xb830a4, 0);
    bus_.wr32(0xb830b0, 0x80000000 | what);
    for (const uint64_t end = bus_.now_us() + 2000000; bus_.rd32(0xb830b0) & 0x80000000;) {
        if (bus_.now_us() > end) fail("the card doesn't drop its old address translations");
        bus_.delay_us(1);
    }
}
void Compute::flush_tlb() { flush_tlb(space_->root(), 1); } // everything in this address space

Compute::Buffer Compute::host_buffer(size_t size) {
    Buffer b;
    b.host = bus_.alloc(size);
    b.size = b.host.size;
    b.address = space_->reserve(b.size, kPage);
    for (uint64_t i = 0; i < b.size; i += kPage) space_->map(b.address + i, b.host.address(i), false, AddressSpace::kHost);
    flush_tlb();
    return b;
}
uint64_t Compute::range(uint64_t size) {
    if (shared_) fail("no tables for more addresses after share()");
    const uint64_t at = space_->reserve(size, kHugePage);
    for (uint64_t i = 0; i < size; i += kHugePage) space_->table(12, at + i);
    return at;
}
void Compute::point(uint64_t address, uint64_t physical, uint64_t size, uint64_t was, bool write) {
    for (uint64_t i = 0; i < std::max(size, was); i += kPage) {
        if (i < size) space_->map(address + i, physical + i, false, AddressSpace::kHost | (write ? 0u : uint32_t(AddressSpace::kReadOnly)));
        else vram_wr64(space_->table(12, address + i) + ((address + i) >> 12 & 511) * 8, 0);
    }
    flush_tlb();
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
    if (!to.vram) {
        memcpy(to.host.cpu, data, size);
        bus_.sync(to.host.cpu, size);
    } else for (size_t i = 0; i < size; i += 4) {
        uint32_t v;
        memcpy(&v, static_cast<const uint8_t *>(data) + i, 4);
        vram_wr32(to.vram + i, v);
    }
}
void Compute::download(const Buffer &from, void *data, size_t size) {
    if (size > from.size || size & 3) fail("a download of 0x%zx bytes from 0x%llx", size, (unsigned long long)from.size);
    if (!from.vram) {
        bus_.sync(from.host.cpu, size);
        memcpy(data, from.host.cpu, size);
    } else for (size_t i = 0; i < size; i += 4) {
        const uint32_t v = vram_rd32(from.vram + i);
        memcpy(static_cast<uint8_t *>(data) + i, &v, 4);
    }
}

// ---------------------------------------------------------------------------
// Objects in the firmware
// ---------------------------------------------------------------------------
uint32_t Compute::try_control(uint32_t client, uint32_t object, uint32_t command, void *params, size_t size) {
    rm::ControlHeader h{client, object, command, 0, uint32_t(size), 0};
    std::vector<uint8_t> b(sizeof h + size);
    memcpy(b.data(), &h, sizeof h);
    memcpy(b.data() + sizeof h, params, size);
    b = gsp_.request(rm::kControl, b);
    window_ = ~0ull; // in case the firmware moved the window into VRAM for itself
    if (b.size() < sizeof h) fail("command 0x%x: the answer has 0x%zx bytes", command, b.size());
    memcpy(&h, b.data(), sizeof h);
    if (b.size() >= sizeof h + size) memcpy(params, b.data() + sizeof h, size);
    else if (!h.status) fail("command 0x%x: the answer has 0x%zx bytes", command, b.size());
    return h.status;
}
std::vector<uint8_t> Compute::control(uint32_t client, uint32_t object, uint32_t command, const void *params, size_t size) {
    std::vector<uint8_t> b(static_cast<const uint8_t *>(params), static_cast<const uint8_t *>(params) + size);
    if (const uint32_t status = try_control(client, object, command, b.data(), size)) fail("the firmware refuses command 0x%x with 0x%x", command, status);
    return b;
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

const Compute::Classes &Compute::classes() const {
    static constexpr Classes kAmpere{rm::kAmpereChannel, rm::kAmpere3d, rm::kAmpereCompute, rm::kAmpereCopy, rm::kKeplerInline, rm::kAmpereDecoder, rm::kAmpereEncoder};
    static constexpr Classes kAda{rm::kAmpereChannel, rm::kAda3d, rm::kAdaCompute, rm::kAmpereCopy, rm::kKeplerInline, rm::kAdaDecoder, rm::kAdaEncoder};
    static constexpr Classes kBlackwell{rm::kBlackwellChannel, rm::kBlackwell3d, rm::kBlackwellCompute, rm::kBlackwellCopy, rm::kBlackwellInline, rm::kBlackwellDecoder, rm::kBlackwellEncoder};
    return blackwell() ? kBlackwell : generation() == Generation::Ada ? kAda : kAmpere;
}
uint32_t Compute::doorbell(uint32_t runlist, uint32_t channel) const { // Blackwell: the number is a runlist's, not another card's
    return (blackwell() ? WF_NV_DOORBELL_LOCAL : 0) | runlist << 16 | channel;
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

int Compute::performance_state() try {
    const uint32_t none = 0;
    const auto b = control(info_.client, info_.subdevice, rm::kPerformanceState, &none, sizeof none);
    uint32_t state;
    memcpy(&state, b.data(), sizeof state);
    return state ? __builtin_ctz(state) : -1;
} catch (const Error &) {
    return -1;
}
bool Compute::boost(bool on) try {
    const rm::BoostParams p{uint8_t(on ? 2 : 0), {}, on ? ~0u : 0};
    control(info_.client, info_.subdevice, rm::kBoost, &p, sizeof p);
    return true;
} catch (const Error &) {
    return false;
}

void Compute::query() {
    const auto ask = [&](uint32_t command, auto params) {
        const auto b = control(info_.client, info_.subdevice, command, &params, sizeof params);
        memcpy(&params, b.data(), sizeof params);
        return params;
    };
    const auto table = ask(rm::kDeviceTable, rm::DeviceTable{});
    for (auto part = table;; part = ask(rm::kDeviceTable, rm::DeviceTable{part.first + 32, 0, 0, {}, {}})) { // a large card has more than 32
        for (uint32_t i = 0; i < std::min(part.count, 32u); i++) engines_.push_back({part.entry[i].data[rm::kEngineType], part.entry[i].data[rm::kRunlist], part.entry[i].data[rm::kEngineDescription]});
        if (!part.more || part.first >= 512) break;
    }
    bool found = false;
    for (uint32_t i = 0; i < std::min(table.count, 32u) && !found; i++)
        if (table.entry[i].data[rm::kEngineType] == rm::kGraphicsEngine) runlist_ = table.entry[i].data[rm::kRunlist], found = true;
    for (uint32_t i = 0; i < std::min(table.count, 32u) && !copyEngine_; i++) {
        const uint32_t engine = table.entry[i].data[rm::kEngineType];
        if (engine >= rm::kFirstCopyEngine && engine <= rm::kLastCopyEngine && table.entry[i].data[rm::kRunlist] == runlist_) copyEngine_ = engine;
    }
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

void Compute::make_channel(uint32_t client, uint32_t id, bool privileged, uint64_t instance, uint64_t ring, uint32_t ringEntries, uint32_t engine) {
    methodBuffers_.push_back(bus_.alloc(methodBufferSize_));
    rm::ChannelParams p{};
    p.ring = ring;
    p.ringEntries = ringEntries;
    // The number of the channel follows from its place among the USERDs, 8 in a page.
    p.flags = (privileged ? 1 << 5 : 0) | id % 8 << 8 | id / 8 << 12 | 1 << 21;
    p.addressSpace = kSpaceHandle;
    p.engine = engine;
    p.instance = {instance, 0x1000, rm::kVideoMemory, 1};
    p.userd = {instance + kUserd, 0x200, rm::kVideoMemory, 1};
    p.ramfc = {instance, 0x200, rm::kVideoMemory, 1};
    p.methodBuffer = {methodBuffers_.back().address(), methodBufferSize_, rm::kHostMemory, 0};
    p.internalFlags = (privileged ? 1 : 0) | 1 << 2 | 1 << 4; // no error notifiers
    alloc(client, kDeviceHandle, kChannelHandle | id, classes().channel, &p, sizeof p);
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
    const uint32_t rootEntries = blackwell() ? 2 : 4;
    rm::ReservedPdes r{};
    r.pageSize = rm::kReservedSize;
    r.low = rm::kReservedStart;
    r.high = rm::kReservedStart + rm::kReservedSize - 1;
    for (const int shift : kShift) { // down to the one where the firmware's own tables go
        if (shift > tables.top() || shift < 29) continue;
        auto &l = r.level[r.levels++];
        l.address = tables.table(shift, rm::kReservedStart);
        l.size = shift < tables.top() ? kPage : rootEntries * 8;
        l.aperture = 1;
        l.shift = uint8_t(shift);
    }
    vram_rd32(tables.root());
    control(kGoldenClient, kSpaceHandle, rm::kCopyReservedPdes, &r, sizeof r);
    const uint32_t channel = kChannelHandle | kGoldenChannel;
    make_channel(kGoldenClient, kGoldenChannel, true, vram_alloc(0x2000, kPage, true), 0, kRingEntries);
    promote(kGoldenClient, channel, tables, true);
    alloc(kGoldenClient, channel, k3dHandle, classes().graphics, nullptr, 0);
    // The firmware keeps a copy of its own.
    for (const uint32_t object : {k3dHandle, channel, kSpaceHandle, kSubdeviceHandle, kDeviceHandle, kGoldenClient}) free(kGoldenClient, object);
}

void Compute::start(uint32_t channels) {
    if (!channels || channels > kMostChannels) fail("%u channels, not 1 to %u", channels, kMostChannels);
    query();
    golden_context();
    make_client(kClient);
    space_ = std::make_unique<AddressSpace>(*this);
    rm::AddressSpaceParams space{};
    space.flags = rm::kExternallyOwned;
    alloc(kClient, kDeviceHandle, kSpaceHandle, rm::kAddressSpace, &space, sizeof space);
    rm::PageDirectory directory{};
    directory.address = space_->root();
    directory.entries = blackwell() ? 2 : 4;
    directory.addressSpace = kSpaceHandle;
    control(kClient, kDeviceHandle, rm::kSetPageDirectory, &directory, sizeof directory);

    commands_ = host_buffer(kCommandWords * 4);
    fence_ = host_buffer(kPage);
    launch_ = host_buffer(0x10000);
    channels_.resize(channels);
    for (uint32_t i = 0; i < channels; i++) {
        channels_[i].id = kFirstChannel + i;
        open_channel(channels_[i]);
    }
}

void Compute::place_channel(Channel &c) {
    // The ring is where the kernel can reach it too, then its commands (WF_NV_PUSH) and its fence.
    c.ring.size = WF_NV_PUSH + WF_NV_RING_ENTRIES * WF_NV_PUSH_SLOT + kPage;
    c.ring.vram = vram_alloc_low(c.ring.size, kPage, true);
    c.ring.address = kVramBase + c.ring.vram;
    for (uint64_t i = 0; i < c.ring.size; i += kPage) space_->map(c.ring.address + i, c.ring.vram + i, false, 0);
    c.instance = vram_alloc_low(0x2000, kPage, true);
}
void Compute::open_channel(Channel &c) {
    place_channel(c);
    c.doorbell = doorbell(c.id);
    const uint32_t channel = kChannelHandle | c.id;
    make_channel(kClient, c.id, false, c.instance, c.ring.address, kRingEntries);
    const rm::Bind bind{rm::kGraphicsEngine};
    control(kClient, channel, rm::kBind, &bind, sizeof bind);
    const rm::Schedule schedule{1, 0};
    control(kClient, channel, rm::kSchedule, &schedule, sizeof schedule);
    promote(kClient, channel, *space_, false);
    flush_tlb();
    alloc(kClient, channel, k3dHandle | c.id, classes().graphics, nullptr, 0);
    alloc(kClient, channel, kComputeHandle | c.id, classes().compute, nullptr, 0);
    alloc(kClient, channel, k2dHandle | c.id, rm::kFermi2d, nullptr, 0);
    alloc(kClient, channel, kInlineHandle | c.id, classes().inlined, nullptr, 0);
    if (!copyEngine_) fail("the firmware lists no copy engine beside the graphics engine");
    const rm::CopyParams copy{1, copyEngine_};
    alloc(kClient, channel, kCopyHandle | c.id, classes().copy, &copy, sizeof copy);

    // The windows are below everything that reserve() gives out
    const uint64_t shared = blackwell() ? kSharedWindowBlackwell : kSharedWindow;
    std::vector<uint32_t> first;
    put(first, WF_NV_COMPUTE, 0x0000, {classes().compute});
    put(first, WF_NV_COMPUTE, 0x02a0, {high(shared), low(shared)});
    put(first, WF_NV_COMPUTE, 0x07b0, {0, uint32_t(kScratchWindow)});
    submit(c, first);
}

void Compute::open_copy(Channel &c, uint32_t engine, uint32_t runlist) {
    place_channel(c);
    flush_tlb();
    const uint32_t channel = kChannelHandle | c.id;
    make_channel(kClient, c.id, false, c.instance, c.ring.address, kRingEntries, engine);
    c.objects = 1;
    const rm::Bind bind{engine};
    control(kClient, channel, rm::kBind, &bind, sizeof bind);
    const rm::Schedule schedule{1, 0};
    control(kClient, channel, rm::kSchedule, &schedule, sizeof schedule);
    const rm::CopyParams copy{1, engine};
    alloc(kClient, channel, kCopyHandle | c.id, classes().copy, &copy, sizeof copy);
    c.objects = 2;
    uint32_t number = c.id; // as the firmware counts them
    if (const uint32_t status = try_control(kClient, channel, rm::kDoorbell, &number, sizeof number)) fail("no doorbell: 0x%x", status);
    c.doorbell = doorbell(runlist, number & 0xffff);

    // An engine that isn't connected to anything may take commands and copy nothing. This also tells the channel which class
    // it talks to, and that a wait for a number that is there already ends.
    const uint32_t bytes = 256, pattern = 0x5a170000 | c.id;
    auto *const words = reinterpret_cast<uint32_t *>(launch_.host.cpu);
    for (uint32_t i = 0; i < bytes / 4; i++) words[i] = pattern ^ i << 8, words[bytes / 4 + i] = 0;
    bus_.sync(words, 2 * bytes);
    std::vector<uint32_t> test;
    append(test, WF_NV_AWAIT_DWORDS, [&](uint32_t *p) { wf_nv_await(p, c.ring.address + c.ring.size - kPage, 0); });
    put(test, kCopyUnit, 0, {classes().copy});
    put(test, kCopyUnit, 0x400, {high(launch_.address), low(launch_.address), high(launch_.address + bytes), low(launch_.address + bytes)});
    put(test, kCopyUnit, 0x418, {bytes, 1});
    put(test, kCopyUnit, 0x300, {2 | 1 << 2 | 1 << 7 | 1 << 8}); // as in video.cpp
    submit(c, test);
    const auto copied = [&] { return bus_.sync(words, 2 * bytes), !memcmp(words, words + bytes / 4, bytes); };
    if (!copied()) fail("it copies nothing");

    // A wait for a number that isn't there yet has to hold the copy back until it is, or pictures would be copied half drawn.
    // Blackwell's own header lacks the bits for this wait; Nvidia's kernel module (uvm_hal.c) uses Hopper's there, the same as ours.
    const uint64_t number_at = c.ring.size - kPage + 64;
    vram_wr32(c.ring.vram + number_at, 0);
    memset(words + bytes / 4, 0, bytes);
    bus_.sync(words, 2 * bytes);
    test.clear();
    append(test, WF_NV_AWAIT_DWORDS, [&](uint32_t *p) { wf_nv_await(p, c.ring.address + number_at, 1); });
    put(test, kCopyUnit, 0x300, {2 | 1 << 2 | 1 << 7 | 1 << 8}); // from and to where it was
    send(c, test);
    bus_.delay_us(1000);
    const bool early = copied();
    vram_wr32(c.ring.vram + number_at, 1);
    finish(c);
    if (early) fail("it doesn't wait for the drawing");
    if (!copied()) fail("it copies nothing after a wait");
}

uint32_t Compute::open_copies(uint32_t most, std::string &why) {
    why = "the firmware lists no copy engine that runs beside the graphics engine";
    if (shared_ || !copies_.empty()) fail("channels for copies come once, before share()");
    // On its own: a GB202 has three more graphics engines, for cards split in parts, each with a copy engine in its runlist.
    // Channels on those end with fault type 4 and take every other channel with them. An RTX 5090 lists those copy engines without their
    // graphics engines (issue 526), and an RTX 5090 Laptop fails the same way (498). On every GB20x the first four belong to graphics,
    // and the ones that work on their own follow (Nvidia's kernel_ce_gb202.c, NV_CE_GRCE_ALLOWED_LCE_MASK).
    const uint32_t lowest = rm::kFirstCopyEngine + (blackwell() ? rm::kGraphicsCopyEngines : 0);
    const auto e = std::find_if(engines_.begin(), engines_.end(), [&](const EngineEntry &x) {
        return x.engine >= lowest && x.engine <= rm::kLastCopyEngine &&
               std::none_of(engines_.begin(), engines_.end(), [&](const EngineEntry &y) { return y.runlist == x.runlist && y.engine != x.engine; });
    });
    std::string list = "engines and their runlists:";
    for (const EngineEntry &x : engines_) list += " " + std::to_string(x.engine) + ":" + std::to_string(x.runlist);
    bus_.log(list + (e == engines_.end() ? ", none for copies" : ", copies on " + std::to_string(e->engine)));
    if (e == engines_.end()) return 0;
    copiesEngine_ = e->engine;
    for (uint32_t i = 0; i < std::min(most, WF_NV_MAX_COPIES); i++) {
        Channel c;
        c.id = kFirstCopy + i;
        try {
            open_copy(c, e->engine, e->runlist);
            // The kernel finds them by the first one's numbers
            const Channel &before = i ? copies_.back() : channels_.back();
            const uint64_t stride = channels_.size() > 1 ? channels_[1].ring.vram - channels_[0].ring.vram : 0;
            if (c.ring.vram - before.ring.vram != stride || c.instance - before.instance != stride || (i && c.doorbell != before.doorbell + 1))
                fail("channel %u is not where the kernel looks for it", c.id);
        } catch (const Error &error) {
            why = error.what();
            gsp_.forget_channel_error();
            if (c.objects > 1) free(kClient, kCopyHandle | c.id);
            if (c.objects) free(kClient, kChannelHandle | c.id);
            break;
        }
        copies_.push_back(std::move(c));
    }
    return uint32_t(copies_.size());
}

std::vector<Compute::UnitChannel> Compute::open_units(Unit unit, uint32_t most) {
    if (shared_) return {};
    std::vector<UnitChannel> opened;
    if (unit == Unit::Copy) {
        while (opened.size() < most) opened.push_back(open_copier());
        return opened;
    }
    // The first of each kind, in the numbers that channels are asked for with. NVENC3's isn't next to the others'.
    const uint32_t first = unit == Unit::Decoder ? rm::kFirstDecoder : rm::kFirstEncoder, count = unit == Unit::Decoder ? 8 : 3;
    for (uint32_t i = 0; i < count && opened.size() < most; i++)
        for (const auto &[engine, runlist, description] : engines_)
            if (engine == first + i + rm::kVideoInTable) {
                opened.push_back(open_unit(unit, first + i, i, runlist));
                break;
            }
    return opened;
}

// Copies go through a channel like the clients', to the copy engine beside the graphics engine
Compute::UnitChannel Compute::open_copier() {
    Channel c;
    c.id = kFirstUnit + uint32_t(units_.size());
    open_channel(c);
    UnitChannel u;
    u.id = u.handle = c.id, u.cls = classes().copy, u.engine = rm::kGraphicsEngine, u.doorbell = doorbell(c.id), u.put = c.put;
    u.ring = c.ring.vram, u.userd = c.instance + kUserd;
    static_assert(kUnitRing == WF_NV_PUSH && kUnitSlots * kUnitSlot == WF_NV_RING_ENTRIES * WF_NV_PUSH_SLOT);
    units_.push_back(u);
    return u;
}

uint64_t Compute::video_state(uint32_t engine) {
    uint32_t description = 0;
    for (const EngineEntry &e : engines_)
        if (e.engine == engine + rm::kVideoInTable) description = e.description;
    rm::VideoStates s{};
    if (try_control(info_.client, info_.subdevice, rm::kVideoStates, &s, sizeof s)) return kPage;
    for (uint32_t i = 0; i < std::min(s.count, uint32_t(std::size(s.entry))); i++)
        if (s.entry[i].engine == description && s.entry[i].size <= 16 << 20) return std::max(up(s.entry[i].size, kPage), kPage);
    return kPage; // as tinygrad has it
}

Compute::UnitChannel Compute::open_unit(Unit unit, uint32_t engine, uint32_t instance, uint32_t runlist) { // in tinygrad's order
    UnitChannel u;
    u.id = u.handle = kFirstUnit + uint32_t(units_.size()), u.engine = engine;
    u.cls = unit == Unit::Decoder ? classes().decoder : classes().encoder;
    const uint64_t size = kUnitRing + kUnitSlots * kUnitSlot;
    u.ring = vram_alloc_low(size, kPage, true);
    const uint64_t block = vram_alloc_low(0x2000, kPage, true); // the instance block, then USERD
    u.userd = block + kUserd;
    for (uint64_t i = 0; i < size; i += kPage) space_->map(kVramBase + u.ring + i, u.ring + i, false, 0);
    const uint64_t stateSize = video_state(engine);
    const uint64_t state = vram_alloc(stateSize, kPage, true), address = space_->reserve(stateSize, kPage); // where the engine's processor leaves its state
    for (uint64_t i = 0; i < stateSize; i += kPage) space_->map(address + i, state + i, false, 0); // the engine writes there as its channel: a privileged page stops it with fault type 5
    flush_tlb();
    const uint32_t channel = kChannelHandle | u.handle, object = kUnitHandle | u.handle;
    make_channel(kClient, u.handle, false, block, kVramBase + u.ring, kRingEntries, engine);
    const rm::VideoParams video{sizeof video, 0, instance};
    alloc(kClient, channel, object, u.cls, &video, sizeof video);
    for (const bool physical : {true, false}) { // the state: first where it is, then where the channel sees it
        rm::PromoteContext p{};
        p.engine = engine, p.channelClient = kClient, p.object = channel, p.count = 1;
        auto &e = p.entry[0];
        if (physical) e.physical = state, e.size = stateSize, e.attributes = 4, e.initialize = 1, e.notMapped = 1;
        else e.address = address;
        control(kClient, kSubdeviceHandle, rm::kPromoteContext, &p, sizeof p);
    }
    const rm::Bind bind{engine};
    control(kClient, channel, rm::kBind, &bind, sizeof bind);
    const rm::Schedule on{1, 0};
    control(kClient, channel, rm::kSchedule, &on, sizeof on);
    // The firmware says the channel's number, without the runlist that the doorbell also wants
    uint32_t number = ~0u;
    const uint32_t status = try_control(kClient, channel, rm::kDoorbell, &number, sizeof number);
    if (!status) u.id = number & 0xffff;
    u.doorbell = doorbell(runlist, u.id);
    if (status || number != u.handle) {
        char text[160];
        snprintf(text, sizeof text, "%s %u: class 0x%x, engine 0x%x, runlist %u, channel %u of our %u (0x%x, status 0x%x), doorbell 0x%x",
                 unit == Unit::Decoder ? "decoder" : "encoder", instance, u.cls, engine, runlist, u.id, u.handle, number, status, u.doorbell);
        bus_.log(text);
    }
    units_.push_back(u);
    return u;
}

Compute::ShowArea Compute::show_area(uint64_t size, uint64_t more, bool far) {
    if (shared_ || showArea_) fail("the display's memory comes before share(), once");
    ShowArea a;
    if (far) far_ = a.pictures = vram_alloc(size, kHugePage, false), farSize_ = up(size, kHugePage);
    showArea_ = vram_alloc_low((far ? 0 : size) + more, kHugePage, false);
    if (!far) a.pictures = showArea_;
    a.rest = showArea_ + (far ? 0 : size);
    clear(a.rest, more);
    return a;
}

Compute::Handoff Compute::share(uint64_t window, uint64_t windowSize, uint64_t taken, const Memory *host) {
    taken = up(taken, 0x10000);
    const uint64_t windowsEnd = blackwell() ? 2 * kSharedWindowBlackwell : 1ull << 32;
    if (taken > windowSize || (window & (kPage - 1)) || window + windowSize > AddressSpace::kPrivate || (window < windowsEnd && window + windowSize > kSharedWindow))
        fail("shaders can't see host memory at 0x%llx, 0x%llx bytes", (unsigned long long)window, (unsigned long long)windowSize);
    if (!info_.bar1Root || info_.bar1Root & (kPage - 1)) fail("the firmware has no page directory for BAR1");
    for (uint64_t i = taken; i < windowSize; i += kPage) space_->map(window + i, host ? host->address(i) : window + i, false, AddressSpace::kHost);
    // The page tables themselves come from the end of VRAM, so they are made first, for more than will be mapped.
    const uint64_t kernelArea = down(channels_[0].ring.vram, kHugePage), start = up(vramStart_, kHugePage), most = vramEnd_;
    const uint64_t first = showArea_ ? showArea_ : start; // for shaders
    const uint64_t aperture = down(std::min(bus_.bar1_size(), most), kHugePage);
    AddressSpace bar1(*this, info_.bar1Root);
    bar1Entry_ = uint64_t(vram_rd32(info_.bar1Root + 4)) << 32 | vram_rd32(info_.bar1Root);
    shared_ = true;
    for (uint64_t i = first; i < most; i += kHugePage)
        for (uint32_t kind = 0; kind < WF_NV_KINDS; kind++) space_->table(21, kVramBase + wf_nv_kind(kind) + i);
    for (uint64_t i = far_; i < far_ + farSize_; i += kHugePage)
        for (uint32_t kind = 0; kind < WF_NV_KINDS; kind++) space_->map(kVramBase + wf_nv_kind(kind) + i, i, true, kind * AddressSpace::kKind);
    for (uint64_t i = kernelArea; i < aperture; i += kHugePage) bar1.table(21, i);
    const uint64_t end = down(vramEnd_, kHugePage), clientEnd = std::min(aperture, end - kHugePage); // the card reads ahead of code
    if (start + (64 << 20) > clientEnd) fail("BAR1 reaches only 0x%llx bytes of VRAM", (unsigned long long)aperture);
    for (uint64_t i = first; i < end; i += kHugePage)
        for (uint32_t kind = 0; kind < WF_NV_KINDS; kind++) space_->map(kVramBase + wf_nv_kind(kind) + i, i, true, kind * AddressSpace::kKind);
    for (uint64_t i = kernelArea; i < std::min(aperture, end); i += kHugePage) bar1.map(i, i, true, 0);
    flush_tlb();
    flush_tlb(info_.bar1Root, 7); // BAR1's too, in every address space

    // Does BAR1 show what we think it does? At both ends, both ways
    for (const uint64_t at : {start, clientEnd - 4}) {
        const uint32_t a = uint32_t(at) ^ 0x5a5a1234, b = ~a;
        bus_.bar1_wr32(at, a);
        bus_.bar1_rd32(at);
        const uint32_t seen = vram_rd32(at);
        vram_wr32(at, b);
        vram_rd32(at);
        const uint32_t back = bus_.bar1_rd32(at);
        if (seen != a || back != b) fail("BAR1 doesn't show VRAM 0x%llx: 0x%x and 0x%x, want 0x%x and 0x%x", (unsigned long long)at, seen, back, a, b);
    }
    // The kernel keeps clients away from the last 16 MiB of the size it is told.
    sharedArea_ = {0, 0, 0, 0, 0, kVramBase, start, clientEnd - start, blackwell() ? WF_NV_CARD_BLACKWELL : WF_NV_CARD, 0, 0, taken, 0, ((end - kHugePage) >> 20) + 16};
    const Handoff one = handoff(0);
    if (channels_.size() == 1) return one;
    const uint64_t stride = handoff(1)[0] - one[0];
    for (uint32_t i = 1; i < channels_.size(); i++) // the kernel gets only the first one's numbers and the stride
        for (const size_t field : {0, 3, 9, 10})
            if (handoff(i)[field] != one[field] + i * (field == 10 ? 1 : stride)) fail("channel %u is not where the kernel looks for it", i);
    sharedArea_[12] = WF_NV_CHANNELS(channels_.size(), stride);
    return handoff(0);
}
uint64_t Compute::copies() const { return copies_.empty() ? 0 : WF_NV_COPIES(copies_.size(), copies_[0].doorbell); }
Compute::Handoff Compute::handoff(uint32_t channel) const {
    if (!shared_ || channel >= channels_.size()) fail("no channel %u to hand over", channel);
    const Channel &c = channels_[channel];
    Handoff h = sharedArea_;
    h[0] = c.ring.vram, h[1] = 2 * kRingEntries, h[2] = c.put, h[3] = c.ring.vram + c.ring.size - kPage;
    h[9] = c.instance + kUserd, h[10] = doorbell(c.id);
    return h;
}
uint32_t Compute::finished() const {
    uint32_t all = 0;
    for (const auto *some : {&channels_, &copies_})
        for (const Channel &c : *some) all += bus_.bar1_rd32(c.ring.vram + c.ring.size - kPage); // the kernel's fences count up by one
    return all;
}
void Compute::watch(uint32_t us) {
    gsp_.poll(us);
    for (const auto &[engine, id] : gsp_.take_lost_channels()) {
        const auto unit = std::find_if(units_.begin(), units_.end(), [&, e = engine, n = id](const UnitChannel &u) { return u.id == n && u.engine == e; });
        if (unit != units_.end()) {
            lostUnits_.push_back(unit->handle); // only its own work is lost
            continue;
        }
        const auto copy = std::find_if(copies_.begin(), copies_.end(), [&, e = engine, n = id](const Channel &c) { return e == copiesEngine_ && (c.doorbell & 0xffff) == n; });
        const uint32_t i = id - kFirstChannel;
        if (!shared_ || (copy == copies_.end() && (!i || i >= channels_.size()))) fail("%s", gsp_.channel_error().c_str());
        const Channel &c = copy != copies_.end() ? *copy : channels_[i];
        vram_wr32(c.ring.vram + c.ring.size - kPage + WF_NV_LOST, 1);
        printf("channel %u is off the card, and the program that drew with it has to start again\n", id);
        fflush(stdout);
    }
}

void Compute::stop() {
    if (shared_) {
        vram_wr64(info_.bar1Root, bar1Entry_);
        flush_tlb(info_.bar1Root, 7);
        shared_ = false;
    }
    for (const Channel &c : channels_) {
        for (const uint32_t object : {kCopyHandle, kInlineHandle, k2dHandle, kComputeHandle, k3dHandle, kChannelHandle}) free(kClient, object | c.id);
    }
    channels_.clear();
    for (const Channel &c : copies_)
        for (const uint32_t object : {kCopyHandle, kChannelHandle}) free(kClient, object | c.id);
    copies_.clear();
    for (const UnitChannel &u : units_) {
        if (u.engine != rm::kGraphicsEngine) free(kClient, kUnitHandle | u.handle), free(kClient, kChannelHandle | u.handle);
        else for (const uint32_t object : {kCopyHandle, kInlineHandle, k2dHandle, kComputeHandle, k3dHandle, kChannelHandle}) free(kClient, object | u.handle);
    }
    units_.clear();
    const rm::UnsetPageDirectory unset{kSpaceHandle, 0};
    control(kClient, kDeviceHandle, rm::kUnsetPageDirectory, &unset, sizeof unset);
    for (const uint32_t object : {kSpaceHandle, kSubdeviceHandle, kDeviceHandle, kClient}) free(kClient, object);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
// One at a time: each waits for its fence, so the next may overwrite its commands.
void Compute::submit(Channel &to, const std::vector<uint32_t> &commands) {
    send(to, commands);
    finish(to);
}
void Compute::send(Channel &to, const std::vector<uint32_t> &commands) {
    std::vector<uint32_t> c = commands;
    // The fence: once the engine is idle, write the next number
    append(c, WF_NV_FENCE_DWORDS, [&](uint32_t *p) { wf_nv_fence(p, fence_.address, ++fenceValue_); });
    if (c.size() > kCommandWords) fail("too many commands");
    upload(commands_, c.data(), c.size() * 4);
    window_ = ~0ull;
    vram_wr64(to.ring.vram + to.put * 8, wf_nv_entry(commands_.address, uint32_t(c.size())));
    to.put = (to.put + 1) % kRingEntries;
    bus_.barrier();
    vram_wr32(to.instance + kUserd + WF_NV_GP_PUT, to.put);
    vram_rd32(to.instance + kUserd + WF_NV_GP_PUT); // it has arrived
    bus_.wr32(WF_NV_DOORBELL, to.doorbell);
}
void Compute::finish(const Channel &to) {
    const auto *value = reinterpret_cast<const uint32_t *>(fence_.host.cpu);
    const auto reached = [&] {
        bus_.sync(value, sizeof *value);
        return __atomic_load_n(value, __ATOMIC_ACQUIRE) == fenceValue_;
    };
    for (const uint64_t end = bus_.now_us() + 5000000; !reached();) {
        gsp_.poll(0);
        if (const std::string error = gsp_.channel_error(); !error.empty()) fail("%s", error.c_str());
        if (bus_.now_us() > end) fail("no fence %u from the card after 5 s (at %u, ring read up to %u of %u)", fenceValue_, *value,
                                      vram_rd32(to.instance + kUserd + WF_NV_GP_GET), to.put);
        bus_.delay_us(10);
    }
    bus_.barrier();
}
void Compute::fence(uint32_t channel) {
    if (channel >= channels_.size()) fail("no channel %u", channel);
    submit(channels_[channel], {});
}

void Compute::run(const Shader &s, const std::vector<uint64_t> &constants, uint32_t groups) {
    constexpr size_t kConstants = 0x200, kCode = 0x1000;
    const size_t bytes = s.words * 4;
    // The card reads ahead of the code, so the end of it must not be the end of the memory.
    if (constants.size() * 8 > 0x100 || kCode + bytes + 0x1000 > launch_.size) fail("the shader or its constants are too large");
    const auto qmd = make_qmd(gsp_.generation(), s, launch_.address + kCode, launch_.address + kConstants, 0x100, groups);
    uint8_t *const p = launch_.host.cpu;
    memcpy(p, qmd.data(), qmd.size() * 4);
    memset(p + kConstants, 0, 0x100);
    memcpy(p + kConstants, constants.data(), constants.size() * 8);
    memcpy(p + kCode, s.code, bytes);
    bus_.sync(p, kCode + bytes);
    std::vector<uint32_t> c;
    append(c, WF_NV_BARRIER_DWORDS, [](uint32_t *p) { wf_nv_barrier(p, 1); });
    append(c, WF_NV_LAUNCH_DWORDS, [&](uint32_t *p) { wf_nv_launch(blackwell() ? WF_NV_CARD_BLACKWELL : WF_NV_CARD, p, launch_.address); });
    submit(channels_[0], c);
}

void test_collatz(Compute &c, uint32_t groups, bool inVram) {
    static constexpr Shader kAmpere{collatz::kCode, std::size(collatz::kCode), collatz::kRegisters, collatz::kBarriers, collatz::kLocalSize};
    static constexpr Shader kBlackwell{collatz_blackwell::kCode, std::size(collatz_blackwell::kCode), collatz_blackwell::kRegisters,
                                       collatz_blackwell::kBarriers, collatz_blackwell::kLocalSize};
    static_assert(kAmpere.localSize == kBlackwell.localSize);
    const Shader &shader = c.generation() == Generation::Blackwell ? kBlackwell : kAmpere;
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
