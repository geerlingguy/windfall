// SPDX-License-Identifier: MIT
#include "share.hpp"

#include "../include/windfall_intel.h"

namespace windfall::intel {

namespace {
constexpr uint64_t kLarge = 2 << 20;
constexpr uint64_t kTop = 128 << 10, kFence = (64 << 10) + 192; // behind the clients' part, and where they look for the fence there (gFenceOff in metal/device.m)
const Engine &render(Guc &guc) {
    for (const Engine &e : guc.engines())
        if (e.kind == 0) return e;
    fail("the card has no render engine");
}
Space all_of(Guc &guc, uint64_t bytes, const HostWindow &host) {
    Space s(guc);
    s.map(Shared::kAddress, 0, bytes, Space::kCached);
    if (host.bytes && host.address + host.bytes > Shared::kAddress) fail("the host's memory is at 0x%llx, where VRAM is", (unsigned long long)host.address);
    if (host.bytes) s.map(host.address, host.address, host.bytes, Space::kHost);
    return s;
}
} // namespace

Shared::Shared(Guc &guc, const Details &details, const HostWindow &host)
    : guc_(guc), usable_(details.usable & ~(kLarge - 1)), space_(all_of(guc, usable_, host)), queue_(guc, render(guc), 1, space_) {
    if (Guc::kVram + guc.size() > kClients || usable_ <= kClients + kTop) fail("no room for programs in VRAM");
    for (uint32_t i = 0; i < 4096; i += 4) guc.bus().set_vram32(usable_ - kTop + (64 << 10) + i, 0);
    constexpr uint32_t kRead = 2048, kWritten = 64, kFromCpu = 0x5ca1ab1e, kFromCard = 0xb0a710ad;
    const uint32_t first = guc.take(4096 + Queue::kAhead);
    const uint64_t copy = kAddress + Guc::kVram + first + kRead, written = host.address + kWritten;
    std::vector<uint32_t> w;
    if (host.bytes) {
        host.cpu[0] = kFromCpu;
        host.cpu[kWritten / 4] = 0;
        w = {0x20u << 23 | 2, uint32_t(written), uint32_t(written >> 32), kFromCard,                                             // MI_STORE_DATA_IMM
             0x2eu << 23 | 3, uint32_t(copy), uint32_t(copy >> 32), uint32_t(host.address), uint32_t(host.address >> 32)}; // MI_COPY_MEM_MEM
    }
    w.push_back(0xau << 23); // MI_BATCH_BUFFER_END
    for (uint32_t i = 0; i < w.size(); i++) guc.set_word(first + i * 4, w[i]);
    queue_.submit(kAddress + Guc::kVram + first);
    queue_.wait(1000000);
    if (!host.bytes) return;
    if (guc.word(first + kRead) != kFromCpu) fail("the card read 0x%08x from the host's memory, not 0x%08x", guc.word(first + kRead), kFromCpu);
    for (const uint64_t begin = guc.bus().now_us(); host.cpu[kWritten / 4] != kFromCard;) // it can come after the fence in VRAM
        if (guc.bus().now_us() - begin > 10000) fail("what the card wrote to the host's memory didn't arrive");
}

Shared::Handoff Shared::handoff(uint64_t kept) {
    if (kept % kLarge || kept >= usable_ - kClients - kTop) fail("can't keep %llu MiB of VRAM", (unsigned long long)(kept >> 20));
    const Queue::Place p = queue_.hand_over();
    // The fence counts from 0
    return {Guc::kVram + p.ring, WF_XE_RING_BYTES / 4, p.next, usable_ - kTop + kFence, 0, kAddress, kClients + kept, usable_ - kClients - kept - kTop, WF_XE_CARD,
            Guc::kVram + p.tail, Guc::kVram + guc_.sender(), 0, p.id, usable_ >> 20};
}

void Shared::returned() {
    guc_.take_back();
    queue_.take_back();
}

double test_shared(Guc &guc, const Details &details) {
    constexpr uint32_t kJobs = 700, kNumber = 2048;
    Bus &bus = guc.bus();
    const uint32_t batch = guc.take(4096 + Queue::kAhead);
    Shared shared(guc, details);
    const Shared::Handoff h = shared.handoff();
    const uint64_t address = h[5] + Guc::kVram + batch;
    uint64_t position = h[2];
    const uint64_t begin = bus.now_us();
    for (uint32_t n = 1; n <= kJobs; n++) {
        const uint32_t commands[] = {0x20u << 23 | 2, uint32_t(address + kNumber), uint32_t((address + kNumber) >> 32), n * 3, 0xau << 23}; // MI_STORE_DATA_IMM
        for (uint32_t i = 0; i < std::size(commands); i++) guc.set_word(batch + i * 4, commands[i]);
        uint32_t job[WF_XE_JOB_DWORDS] = {}, m[WF_XE_SCHEDULE_DWORDS];
        wf_xe_job(job, 0, 0, address, 0, h[5] + h[3], n);
        for (uint32_t i = 0; i < WF_XE_JOB_DWORDS; i++) bus.set_vram32(h[0] + (position % h[1] + i) * 4, job[i]);
        bus.vram32(h[0]);
        position += WF_XE_JOB_DWORDS;
        bus.set_vram32(h[9], uint32_t(position % h[1] * 4));
        const uint64_t queue = h[10] + WF_XE_SEND_QUEUE;
        uint32_t tail = bus.vram32(h[10] + WF_XE_SEND_TAIL);
        if (tail + WF_XE_SCHEDULE_DWORDS > WF_XE_SEND_DWORDS) {
            for (; tail < WF_XE_SEND_DWORDS; tail++) bus.set_vram32(queue + tail * 4, 0);
            tail = 0;
        }
        wf_xe_message(m, n, WF_XE_SCHEDULE, 1);
        m[WF_XE_MESSAGE_DWORDS] = uint32_t(h[12]);
        for (uint32_t i = 0; i < WF_XE_SCHEDULE_DWORDS; i++) bus.set_vram32(queue + (tail + i) * 4, m[i]);
        bus.vram32(queue);
        bus.set_vram32(h[10] + WF_XE_SEND_TAIL, (tail + WF_XE_SCHEDULE_DWORDS) % WF_XE_SEND_DWORDS);
        bus.vram32(h[10] + WF_XE_SEND_TAIL);
        bus.wr32(WF_XE_NOTIFY, 0);
        for (const uint64_t sent = bus.now_us(); bus.vram32(h[3]) != n;)
            if (bus.now_us() - sent > 1000000) {
                guc.listen(); // throws if the GuC says why
                fail("job %u of the kernel's kind isn't done: %s", n, guc.describe(shared.engine()).c_str());
            }
        if (guc.word(batch + kNumber) != n * 3) fail("job %u of the kernel's kind wrote %u instead of %u", n, guc.word(batch + kNumber), n * 3);
    }
    const double each = double(bus.now_us() - begin) / kJobs;
    guc.listen();
    shared.returned();
    return each;
}

} // namespace windfall::intel
