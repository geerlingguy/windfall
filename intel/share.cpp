// SPDX-License-Identifier: MIT
#include "share.hpp"

#include "../amdgpu/paco.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace windfall::intel {

namespace {
constexpr uint64_t kLarge = 2 << 20;
constexpr uint32_t kFirstContext = 64; // after those of windfall-intel's own
constexpr uint64_t kTop = 128 << 10, kFence = (64 << 10) + 192; // behind the clients' part, and where they look for the fence there (gFenceOff in metal/device.m)
const Engine &engine_of(Guc &guc, uint32_t kind) {
    for (const Engine &e : guc.engines())
        if (e.kind == kind) return e;
    fail("the card has no %s engine", kind ? "compute" : "render");
}
// The programs' jobs only compute, so they leave the render engine to those that draw: they needn't take turns, and a compute
// engine has no drawing state. WINDFALL_XE_ENGINE=render puts them there, to compare
const Engine &for_jobs(Guc &guc) {
    const char *e = getenv("WINDFALL_XE_ENGINE");
    return engine_of(guc, e && !strcmp(e, "render") ? 0 : 4);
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
    : guc_(guc), usable_(details.usable & ~(kLarge - 1)), space_(all_of(guc, usable_, host)), queue_(guc, for_jobs(guc), 1, space_) {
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
    ring_ = p.ring, first_ = p.next / WF_XE_JOB_DWORDS, fence_ = 0, seen_ = 0, since_ = guc_.bus().now_us(), told_ = false;
    // The fence counts from 0
    return {Guc::kVram + p.ring, WF_XE_RING_BYTES / 4, p.next, usable_ - kTop + kFence, 0, kAddress, kClients + kept, usable_ - kClients - kept - kTop, WF_XE_CARD,
            Guc::kVram + p.tail, Guc::kVram + guc_.sender(), 0, p.id, usable_ >> 20,
            Guc::kVram + contexts_, own_.empty() ? 0 : WF_XE_CONTEXTS(own_.size() + 1, kFirstContext, guc_.ggtt() + contexts_)};
}

std::string Shared::watch(uint32_t us) {
    Bus &bus = guc_.bus();
    const auto word = [&](uint32_t slot, uint32_t i) { return guc_.word(ring_ + (slot * WF_XE_JOB_DWORDS + i) * 4); }; // wf_xe_job's, without `started`
    if (!fence_ && word(first_, 8) >> 23 == 0x31) fence_ = word(first_, 19) | uint64_t(word(first_, 20)) << 32; // the kernel has two to choose from
    if (!fence_) return {};
    const uint32_t done = bus.vram32(fence_ - kAddress);
    if (done != seen_ || !since_) seen_ = done, since_ = bus.now_us(), told_ = false;
    if (told_ || bus.now_us() - since_ < us) return {};
    uint64_t batch = 0;
    for (uint32_t slot = 0; slot < WF_XE_JOBS && !batch; slot++)
        if (word(slot, 21) == done + 1 && word(slot, 8) >> 23 == 0x31) batch = word(slot, 9) | uint64_t(word(slot, 10)) << 32;
    if (!batch) return since_ = bus.now_us(), ""; // nothing to do
    told_ = true;
    const auto read = [&](uint64_t at) { return at >= kAddress && at - kAddress < usable_ ? bus.vram32((at - kAddress) & ~3ull) : 0; };
    const uint32_t base = engine().base;
    const uint64_t at = bus.rd32(base + 0x74) | uint64_t(bus.rd32(base + 0x5c)) << 32; // RING_ACTHD
    char t[384];
    snprintf(t, sizeof t, "job %u takes long. The engine is at 0x%llx of the batch at 0x%llx, command 0x%08x, INSTDONE 0x%08x, SC_INSTDONE 0x%08x, CS_CHICKEN1 0x%x, EXECLIST_STATUS 0x%08x 0x%08x. Its last kernels:", done + 1,
             (unsigned long long)at, (unsigned long long)batch, bus.rd32(base + 0x68), bus.rd32(base + 0x6c), bus.rd32(0x7100), bus.rd32(base + 0x580), bus.rd32(base + 0x234), bus.rd32(base + 0x238));
    std::vector<std::string> kernels;
    uint64_t heap = 0;
    for (uint64_t p = batch; p < batch + (4 << 20) && !(at > batch && p > at);) { // if the engine is elsewhere, all
        const uint32_t w = read(p), type = w >> 29, op = w >> 23 & 63;
        if (!type && op == 0xa) break; // MI_BATCH_BUFFER_END
        if (w == 0x61010014) heap = (read(p + 40) & ~4095u) | uint64_t(read(p + 44)) << 32; // STATE_BASE_ADDRESS
        if ((w & 0xffff0000) == 0x72080000) { // COMPUTE_WALKER (paco_xe2.h)
            const uint64_t code = heap + read(p + 76), args = read(p + 128) | uint64_t(read(p + 132)) << 32;
            const uint64_t end = read(args + offsetof(paco_nv_args, code_end)) | uint64_t(read(args + offsetof(paco_nv_args, code_end) + 4)) << 32;
            uint32_t hash = 0x811c9dc5;
            for (uint64_t c = code; c < end && c < code + (256 << 10); c += 4)
                for (uint32_t i = 0, v = read(c); i < 4; i++) hash = (hash ^ (v >> 8 * i & 255)) * 0x01000193;
            char k[160];
            snprintf(k, sizeof k, " 0x%llx (%llu bytes, %08x) to %u,%u,%u at 0x%llx;", (unsigned long long)code, (unsigned long long)(end - code), hash, read(p + 28), read(p + 32), read(p + 36),
                     (unsigned long long)p);
            kernels.push_back(k);
            if (kernels.size() > 6) kernels.erase(kernels.begin());
        }
        p += !type && op < 0x10 ? 4 : ((w & 255) + 2) * 4ull;
    }
    std::string all = t;
    for (const std::string &k : kernels) all += k;
    return all;
}

void Shared::returned() {
    guc_.take_back();
    queue_.take_back();
    guc_.lost = {};
}

wf_xe_facts facts(Guc &guc, const Identity &id, const Details &d, const GucFile &file, uint32_t device) {
    wf_xe_facts f = {WF_XE_FACTS, device, id.graphics, id.graphicsStep, d.clock, {file.submitMajor, file.submitMinor, file.submitPatch}, {}, {}, d.units, d.l3, 0, {}};
    std::copy(d.geometry, d.geometry + 3, f.geometry);
    std::copy(d.compute, d.compute + 3, f.compute);
    const std::vector<uint32_t> table = guc.hardware();
    if (table.size() > std::size(f.table)) fail("the GuC's table has %zu words", table.size());
    std::copy(table.begin(), table.end(), f.table);
    f.dwords = uint32_t(table.size());
    return f;
}

void Shared::open_contexts(uint32_t count, const wf_xe_facts &facts) {
    static_assert(sizeof facts == 4096);
    const Engine &render = engine_of(guc_, 0);
    if (WF_XE_CONTEXT_IMAGE + render.pages * 4096 > WF_XE_CONTEXT_FACTS) fail("a context's registers take %u pages", render.pages);
    uint32_t words[1024];
    memcpy(words, &facts, sizeof words);
    if (!count || count >= WF_XE_MAX_CONTEXTS || !own_.empty()) fail("can't have %u contexts", count);
    contexts_ = guc_.take((count + 1) * WF_XE_CONTEXT_BYTES, WF_XE_CONTEXT_BYTES);
    const uint32_t nothing = guc_.take(4096 + Queue::kAhead, 4096);
    const auto on = [](uint32_t bits) { return bits << 16 | bits; };
    // lrc_was of Linux's xe_wa.c that Mesa doesn't know of: CHICKEN_RASTER_2, VF_SCRATCHPAD, CHICKEN_RASTER_1, COMMON_SLICE_CHICKEN4
    std::vector<std::array<uint32_t, 2>> drawing = {{0x6208, on(1 << 5)}, {0x83a8, on(1 << 13)}, {0x6204, on(1 << 6)}, {0x7300, on(1 << 12)}};
    if (facts.graphics == 2001) // CHICKEN_RASTER_1, WM_CHICKEN3, VFLSKPD, COMMON_SLICE_CHICKEN1. Without FF_MODE, for mesh shaders
        drawing.insert(drawing.end(), {{0x6204, on(1 << 8)}, {0x5588, on(1 << 10)}, {0x62a8, on(1 << 9 | 1 << 6)}, {0x7010, on(1 << 14)}});
    guc_.set_word(nothing, 0xau << 23); // MI_BATCH_BUFFER_END
    for (uint32_t i = 1; i <= count; i++) {
        const uint32_t at = contexts_ + i * WF_XE_CONTEXT_BYTES;
        Space space(guc_, at + WF_XE_CONTEXT_ROOT);
        space.map(kAddress, Guc::kVram + nothing, 4096 + Queue::kAhead);
        own_.push_back(std::make_unique<Queue>(guc_, render, kFirstContext + i, space, at, at + WF_XE_CONTEXT_IMAGE));
        own_.back()->set_registers(drawing);
        own_.back()->submit(kAddress); // the GuC takes it up with a first job
        own_.back()->wait(1000000);
        const Queue::Place p = own_.back()->hand_over();
        for (uint32_t k = 0; k < std::size(words); k++) guc_.set_word(at + WF_XE_CONTEXT_FACTS + k * 4, words[k]);
        guc_.set_word(p.tail, p.next * 4); // the kernel goes on from what the registers say
    }
    guc_.lost = [this](uint32_t id, const char *what) {
        if (id <= kFirstContext || id > kFirstContext + own_.size()) return false;
        printf("a program's context %u is off the card: %s\n", id - kFirstContext, what), fflush(stdout);
        guc_.set_word(contexts_ + (id - kFirstContext) * WF_XE_CONTEXT_BYTES + WF_XE_CONTEXT_FENCE + WF_XE_LOST, 1);
        return true;
    };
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
        wf_xe_job(job, 1, 0, address, 0, h[5] + h[3], n);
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

void test_contexts(Guc &guc, const Details &details, const wf_xe_facts &facts) {
    constexpr uint32_t kPrograms = 3, kJobs = 150, kNumber = 2048;
    constexpr uint64_t kHere = 0x7f0012345000; // the same address in each space
    Bus &bus = guc.bus();
    Shared shared(guc, details);
    shared.open_contexts(kPrograms, facts);
    const Shared::Handoff h = shared.handoff();
    const uint32_t first = uint32_t(h[15] >> 8 & 0xffff), ggtt = uint32_t(h[15] >> 32);
    struct Program { uint32_t at, batch, slot, start; };
    std::vector<Program> programs;
    for (uint32_t i = 1; i <= kPrograms; i++) {
        const uint32_t at = uint32_t(h[14] - Guc::kVram) + i * WF_XE_CONTEXT_BYTES, batch = guc.take(4096 + Queue::kAhead, 4096);
        for (uint32_t k = 0; k < 4096; k += 4) guc.set_word(at + WF_XE_CONTEXT_ROOT + k, 0);
        Space(guc, at + WF_XE_CONTEXT_ROOT).map(kHere, Guc::kVram + batch, 4096 + Queue::kAhead);
        programs.push_back({at, batch, guc.word(at + WF_XE_CONTEXT_TAIL) / (WF_XE_JOB_DWORDS * 4), guc.word(at + WF_XE_CONTEXT_FENCE)});
    }
    for (uint32_t n = 1; n <= kJobs; n++) {
        for (uint32_t i = 0; i < kPrograms; i++) {
            Program &p = programs[i];
            const uint32_t commands[] = {0x20u << 23 | 2, uint32_t(kHere + kNumber), uint32_t((kHere + kNumber) >> 32), n * 8 + i, 0xau << 23};
            for (uint32_t k = 0; k < std::size(commands); k++) guc.set_word(p.batch + k * 4, commands[k]);
            uint32_t job[WF_XE_JOB_DWORDS] = {};
            wf_xe_job(job, 0, 1, kHere, 0, ggtt + (i + 1) * WF_XE_CONTEXT_BYTES + WF_XE_CONTEXT_FENCE, p.start + n);
            for (uint32_t k = 0; k < WF_XE_JOB_DWORDS; k++) guc.set_word(p.at + (p.slot * WF_XE_JOB_DWORDS + k) * 4, job[k]);
            p.slot = (p.slot + 1) % WF_XE_JOBS;
            guc.word(p.at);
            guc.set_word(p.at + WF_XE_CONTEXT_TAIL, p.slot * WF_XE_JOB_DWORDS * 4);
            guc.word(p.at + WF_XE_CONTEXT_TAIL);
            guc.tell({WF_XE_SCHEDULE, first + i + 1});
        }
        for (uint32_t i = 0; i < kPrograms; i++) {
            const Program &p = programs[i];
            for (const uint64_t sent = bus.now_us(); guc.word(p.at + WF_XE_CONTEXT_FENCE) != p.start + n;)
                if (bus.now_us() - sent > 1000000) {
                    guc.listen();
                    fail("job %u of program %u isn't done: %s", n, i, guc.describe(shared.engine()).c_str());
                }
            if (guc.word(p.batch + kNumber) != n * 8 + i) fail("job %u of program %u wrote %u", n, i, guc.word(p.batch + kNumber));
        }
    }
    guc.listen();
    shared.returned();
}

} // namespace windfall::intel
