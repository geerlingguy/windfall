// SPDX-License-Identifier: MIT
// Runs the kernel module's submissions (kernel/windfall_accel.cpp as every host builds it) against a simulated ring that
// takes time, with the thread that hands out turns, on a clock of its own. Shows who waits for whom, and checks what WAIT
// tells each client. It can't tell how long a real card's work takes. Usage: ci/kernel/turns_test.sh
#include "windfall_accel.hpp"

#include <ucontext.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace {
constexpr uint64_t kVramCpu = 0x100000000, kRegsCpu = 0x200000000, kFbMc = 0x8000000000, kVram = 64u << 20;
constexpr uint32_t kRptr = 0x100, kWptr = 0x102, kFlush = 0x110; // the simulated GFX12 card's registers
constexpr uint32_t kPoll = 0x120, kQueueWptr = 0x130, kSelect = 0x138;
constexpr uint32_t kQueuesAt = 24u << 20;
unsigned problems;
#define CHECK(cond, ...) \
    do { if (!(cond)) ++problems, printf("  WRONG (line %d): ", __LINE__), printf(__VA_ARGS__), printf("\n"); } while (0)

uint64_t clock_us;
std::vector<uint32_t> vram(kVram / 4), regs(1 << 16);
bool gfx8;

// ---- the card: runs what the ring says, in order; an indirect buffer takes the time its address was given
struct Step { uint64_t at; uint64_t ib; uint64_t fence; uint32_t value, rptr; };
std::deque<Step> steps;
std::map<uint64_t, uint32_t> cost;  // by IB address
std::vector<uint64_t> ran;          // IB addresses in the order they ended
uint64_t busyUntil, busy;
uint32_t parsed, ringDwords, ringAt;

void ring_written(uint32_t wptr) {
    uint64_t ib = 0;
    const auto dw = [&](uint32_t i) { return vram[ringAt / 4 + ((parsed + i) & (ringDwords - 1))]; };
    while (gfx8 ? parsed != wptr : parsed != regs[kWptr]) {
        const uint32_t head = dw(0), op = head >> 8 & 0xff, count = head >> 16 & 0x3fff;
        CHECK(head >> 30 == 3, "not a packet in the ring: 0x%08x", head);
        if (head >> 30 != 3) exit(1);
        const uint32_t n = op == 0x10 && count == 0x3fff ? 1 : count + 2;
        if (op == 0x3f) {
            ib = uint64_t(dw(2)) << 32 | dw(1);
            const uint64_t start = std::max(clock_us, busyUntil);
            CHECK(cost.count(ib), "an indirect buffer nobody submitted");
            busyUntil = start + cost[ib];
            busy += cost[ib];
        } else if (op == 0x49 || op == 0x47) {
            const uint32_t a = op == 0x49 ? 3 : 2;
            steps.push_back({busyUntil, ib, uint64_t(dw(a + 1) & 0xffff) << 32 | dw(a), dw(op == 0x49 ? 5 : 4), 0});
        }
        parsed += n;
        if (gfx8) parsed &= ringDwords - 1;
        if (!steps.empty()) steps.back().rptr = parsed;
    }
}
// ---- its compute queues: each runs its own buffers in order, beside the ring (what they cost the others is not simulated)
struct SimQueue { std::deque<Step> steps; uint64_t parsed = 0, busyUntil = 0; unsigned ran = 0; };
SimQueue queues[8];
unsigned queueCount, kick;
void queue_written(uint32_t i, uint64_t wptr) {
    SimQueue &q = queues[i];
    const uint32_t at = kQueuesAt + i * WF_QUEUE_BYTES;
    CHECK(i < queueCount && wptr > q.parsed && wptr - q.parsed <= WF_QUEUE_DWORDS && !(wptr & 7), "queue %u: a bad write pointer", i);
    uint64_t ib = 0;
    while (q.parsed < wptr) {
        const auto dw = [&](uint32_t k) { return vram[at / 4 + (q.parsed + k) % WF_QUEUE_DWORDS]; };
        const uint32_t head = dw(0), op = head >> 8 & 0xff, count = head >> 16 & 0x3fff;
        CHECK(head >> 30 == 3, "not a packet in queue %u: 0x%08x", i, head);
        if (head >> 30 != 3) exit(1);
        if (op == 0x3f) {
            ib = uint64_t(dw(2)) << 32 | dw(1);
            CHECK(dw(3) == (64u | 1u << 24 | 1u << 23), "a compute queue's buffer needs VMID 1 and the valid bit: 0x%08x", dw(3));
            q.busyUntil = std::max(clock_us, q.busyUntil) + cost.at(ib);
        } else if (op == 0x49) {
            q.steps.push_back({q.busyUntil, ib, uint64_t(dw(4)) << 32 | dw(3), dw(5), 0});
        }
        q.parsed += op == 0x10 && count == 0x3fff ? 1 : count + 2;
    }
}
void queues_until(uint64_t t) {
    for (SimQueue &q : queues)
        for (; !q.steps.empty() && q.steps.front().at <= t; q.steps.pop_front()) {
            const Step &s = q.steps.front();
            CHECK(s.fence == kFbMc + kQueuesAt + uint64_t(&q - queues) * WF_QUEUE_BYTES + WF_QUEUE_FENCE, "a fence in the wrong place");
            vram[(s.fence - kFbMc) / 4] = s.value;
            ran.push_back(s.ib), ++q.ran;
        }
}
void card_until(uint64_t t) {
    queues_until(t);
    while (!steps.empty() && steps.front().at <= t) {
        const Step s = steps.front();
        steps.pop_front();
        ran.push_back(s.ib);
        const uint64_t at = s.fence - (gfx8 ? kFbMc & 0xffffffffffff : kFbMc);
        CHECK(at < kVram, "a fence outside VRAM: 0x%llx", (unsigned long long)s.fence);
        if (at < kVram) vram[at / 4] = s.value;
        regs[gfx8 ? 0x21c0 : kRptr] = s.rptr;
    }
}

// ---- the kernel's thread, a coroutine that runs when it is woken or its time has come
ucontext_t mainContext, threadContext;
void (*threadBody)(void *);
void *threadArg;
uint64_t wakeAt = ~0ull;
bool inThread, woken;
uint32_t late = 60; // microseconds a sleep lasts longer than asked
void run_thread() {
    inThread = true;
    swapcontext(&mainContext, &threadContext);
    inThread = false;
}
void advance(uint64_t us) { // the clock, with everything that happens on the way
    const uint64_t end = clock_us + us;
    for (;;) {
        if (threadBody && !inThread && (woken || wakeAt <= clock_us)) {
            woken = false;
            run_thread();
            continue;
        }
        uint64_t next = end;
        if (threadBody && !inThread) next = std::min(next, wakeAt);
        if (!steps.empty()) next = std::min(next, std::max(steps.front().at, clock_us));
        for (const SimQueue &q : queues)
            if (!q.steps.empty()) next = std::min(next, std::max(q.steps.front().at, clock_us));
        clock_us = std::max(clock_us, next);
        card_until(clock_us);
        if (clock_us == end && (inThread || !threadBody || (wakeAt > end && !woken))) return;
    }
}

struct Region { uint64_t phys, bytes; };
std::map<const void *, Region> regions;
uint32_t &word(const void *r, uint64_t off) {
    const Region &m = regions.at(r);
    CHECK(off + 4 <= m.bytes, "an access outside its mapping: 0x%llx", (unsigned long long)off);
    const uint64_t p = m.phys + off;
    return p >= kRegsCpu ? regs[(p - kRegsCpu) / 4] : vram[(p - kVramCpu) / 4];
}
int locked;
uint64_t *svcTable;
bool asRoot;
} // namespace

// ---- the kernel calls windfall_accel.cpp makes
namespace wfci {
bool MmioRegion::map(uint64_t phys, uint64_t bytes) noexcept { return regions[this] = {phys, bytes}, true; }
bool MmioRegion::valid() const noexcept { return regions.count(this); }
uint32_t MmioRegion::rd32(uint64_t off) const noexcept { return word(this, off); }
void MmioRegion::wr32(uint64_t off, uint32_t v) const noexcept {
    word(this, off) = v;
    if (regions.at(this).phys != kRegsCpu) return;
    if (off == (gfx8 ? 0x3045 : kWptr + 1) * 4) ring_written(v); // the high half comes last
    if (gfx8 || !kick) return;
    if (kick == WF_KICK_POLL && off == kPoll * 4) {
        const uint32_t i = uint32_t(__builtin_ctz(v)), w = (kQueuesAt + i * WF_QUEUE_BYTES + WF_QUEUE_WPTR) / 4;
        CHECK(v == 1u << i && i < 8, "a poll of 0x%x", v);
        queue_written(i, uint64_t(vram[w + 1]) << 32 | vram[w]);
    }
    if (kick == WF_KICK_REGISTER && off == (kQueueWptr + 1) * 4) {
        const uint32_t sel = regs[kSelect];
        CHECK((sel >> 2 & 3) == 1 && (sel & 3) < 2, "the write pointer of no compute queue: 0x%x", sel);
        queue_written((sel & 3) * 4 + (sel >> 8 & 3), uint64_t(v) << 32 | regs[kQueueWptr]);
    }
}
bool CustomMetaClass::init(const char *, const void *, uint32_t, MetaFactory) noexcept { return true; }
const OSMetaClass *CustomMetaClass::as_meta() const noexcept { return reinterpret_cast<const OSMetaClass *>(this); }
uint64_t *clone_vtable(const void *, unsigned slots) noexcept {
    return static_cast<uint64_t *>(calloc(slots + 1, 8)) + 1;
}
void install_vptr(void *object, uint64_t *table) noexcept { *static_cast<uint64_t **>(object) = table; }
void mem_zero(void *p, size_t n) noexcept { memset(p, 0, n); }
void klog(const char *, ...) noexcept {}
bool DmaRegion::alloc(size_t, size_t) noexcept { return false; }
} // namespace wfci
extern "C" {
const uint64_t kpi_gMetaClass_IOGPU = 0, kpi_gMetaClass_IOAccelerator = 0, kpi_gMetaClass_IOUserClient = 0;
const uint64_t kpi_vtable_IOUserClient[1] = {}, kpi_vtable_IOGPU[1] = {}, kpi_vtable_IOAccelerator[1] = {};
void *kpi_IOMallocData(size_t n) { return malloc(n); }
void kpi_IOFreeData(void *p, size_t) { free(p); }
IOLock *kpi_IOLockAlloc() { return reinterpret_cast<IOLock *>(&locked); }
void kpi_IOLockLock(IOLock *) { CHECK(!locked, "locked twice"); locked = 1; }
void kpi_IOLockUnlock(IOLock *) { CHECK(locked, "unlocked twice"); locked = 0; }
void kpi_IODelay(uint32_t us) { CHECK(!locked, "waits with the lock held"); advance(us); }
void kpi_IOSleep(uint32_t ms) { CHECK(!locked, "sleeps with the lock held"); advance(ms * 1000 + 100); }
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *) { return nullptr; }
IOMemoryDescriptor *kpi_IOMemoryDescriptor_withPhysicalAddress(uint64_t, uint64_t, uint32_t) { return nullptr; }
void kpi_OSObject_retain(const OSObject *) {}
void kpi_OSObject_release(const OSObject *) {}
OSObject *kpi_OSData_withBytes(const void *, unsigned) { return nullptr; }
int kpi_OSKextLoadKextWithIdentifier(const char *) { return 0; }
void *kpi_OSMetaClass_preModLoad(const char *) { return &locked; }
int kpi_OSMetaClass_postModLoad(void *) { return 0; }
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void kpi_IOUserClient_ctor(void *, const OSMetaClass *) {}
void kpi_IOGPU_ctor(void *, const OSMetaClass *) {}
void kpi_IOAccelerator_ctor(void *, const OSMetaClass *) {}
IOReturn kpi_IOUserClient_clientHasPrivilege(void *, const char *) { return asRoot ? kIOReturnSuccess : kIOReturnError; }
bool kpi_IOUserClient_initWithTask4(void *, task_t, void *, uint32_t, OSDictionary *) { return true; }
bool kpi_IOService_init(void *, OSDictionary *) { return true; }
bool kpi_IOService_attach(void *, IOService *) { return true; }
bool kpi_IOService_start(void *s, IOService *) { svcTable = svcTable ? svcTable : *static_cast<uint64_t **>(s); return true; }
void kpi_IOService_registerService(void *, uint32_t) {}
bool kpi_IOService_terminate(IOService *, uint32_t) { return true; }
void kpi_IORegistryEntry_setName(void *, const char *, const void *) {}
void kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) {}
void kpi_IORegistryEntry_setPropObj(void *, const char *, OSObject *) {}
void kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned) {}
}
namespace windfall::host {
bool before_register() { return true; }
RegisterGuard::RegisterGuard() {}
RegisterGuard::~RegisterGuard() {}
void clean_inv(void *, size_t) {}
bool scanout_view(const void *, ScanoutView &) { return false; }
wfci::IOReturn scanout_target(const void *, uintptr_t, ScanoutView &) { return kIOReturnNotReady; }
bool scanout_flip(const void *, uintptr_t, uint32_t) { return false; }
void scanout_release(const void *, uintptr_t) {}
void display_modes(const void *, const wf_display &) {}
uint32_t display_wanted(uint32_t &, uint32_t &, uint32_t &) { return 0; }
void display_shown() {}
wfci::IOReturn vga_frame(uint64_t, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, void *, uint64_t &) { return 0; }
bool mirror(uint64_t, uint32_t, uint32_t, uint32_t, void (*)(void *), void *) { return false; }
uint64_t now_us() { return clock_us; }
void thread_main() { threadBody(threadArg); }
bool start_thread(void (*fn)(void *), void *ctx) {
    static std::vector<char> stack(256 << 10);
    getcontext(&threadContext);
    threadContext.uc_stack.ss_sp = stack.data();
    threadContext.uc_stack.ss_size = stack.size();
    threadBody = fn, threadArg = ctx;
    makecontext(&threadContext, thread_main, 0);
    run_thread();
    return true;
}
void polling_thread() {}
void sleep(wfci::IOLock *, void *, uint32_t us) {
    CHECK(locked && inThread, "sleeps without the lock");
    locked = 0;
    wakeAt = us ? clock_us + us + late : ~0ull;
    swapcontext(&threadContext, &mainContext);
    CHECK(!locked, "the thread woke while a client held the lock");
    locked = 1;
    wakeAt = ~0ull;
}
void wake(wfci::IOLock *, void *) { woken = true; }
} // namespace windfall::host

namespace {
struct Client {
    void *uc = nullptr;
    explicit Client(bool root = false) {
        asRoot = root;
        using New = IOReturn (*)(void *, task_t, void *, uint32_t, OSDictionary *, IOUserClient **);
        void *svc[2] = {svcTable, nullptr};
        IOUserClient *h = nullptr;
        reinterpret_cast<New>(svcTable[kpi::kSlotNewUserClient5])(svc, nullptr, nullptr, 0, nullptr, &h);
        uc = h;
    }
    IOReturn call(uint32_t sel, std::vector<uint64_t> in, uint64_t *out, uint32_t n) {
        IOExternalMethodArguments args{};
        args.scalarInput = in.data(), args.scalarInputCount = uint32_t(in.size());
        args.scalarOutput = out, args.scalarOutputCount = n;
        using Call = IOReturn (*)(void *, uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *);
        const auto table = *static_cast<uint64_t **>(uc);
        return reinterpret_cast<Call>(table[kpi::kSlotUCExternalMethod])(uc, sel, &args, nullptr, nullptr, nullptr);
    }
    void close() {
        reinterpret_cast<IOReturn (*)(void *)>((*static_cast<uint64_t **>(uc))[kpi::kSlotUCClientClose])(uc);
    }
    std::vector<std::pair<uint32_t, uint64_t>> sent; // tickets and their buffers
    uint32_t submit(uint32_t us, uint64_t flags = 0, IOReturn *result = nullptr) { // 0: refused
        static uint64_t ib = 0x100000;
        ib += 0x100;
        cost[ib] = us;
        uint64_t seq = 0;
        const IOReturn r = call(WF_SEL_SUBMIT, {ib, 64, flags}, &seq, 1);
        if (result) *result = r;
        if (r) return 0;
        sent.push_back({uint32_t(seq), ib});
        return uint32_t(seq);
    }
    bool done(uint32_t ticket, uint64_t timeout = 0, uint64_t *last = nullptr) {
        uint64_t v = 0;
        const bool ok = !call(WF_SEL_WAIT, {ticket, timeout}, &v, 1);
        CHECK(ok == (int32_t(uint32_t(v) - ticket) >= 0), "WAIT for %u says %d but the last is %u", ticket, ok, uint32_t(v));
        if (last) *last = v;
        return ok;
    }
};
bool has_run(uint64_t ib) { return std::find(ran.begin(), ran.end(), ib) != ran.end(); }

void hand_off(Client &root, uint32_t dwords, uint32_t seq, unsigned computeQueues = 0, unsigned how = 0) {
    steps.clear();
    queueCount = computeQueues, kick = how;
    for (unsigned i = 0; i < 8; ++i) { // as windfall-amdgpu's tests leave them
        queues[i] = {};
        queues[i].parsed = 72;
        vram[(kQueuesAt + i * WF_QUEUE_BYTES + WF_QUEUE_WPTR) / 4] = 72, vram[(kQueuesAt + i * WF_QUEUE_BYTES + WF_QUEUE_WPTR) / 4 + 1] = 0;
        vram[(kQueuesAt + i * WF_QUEUE_BYTES + WF_QUEUE_FENCE) / 4] = 4;
    }
    ran.clear();
    busyUntil = busy = parsed = 0;
    ringAt = 1u << 20, ringDwords = dwords;
    std::fill(regs.begin(), regs.end(), 0);
    std::vector<uint64_t> in{ringAt, dwords, 0, 0x180000 + 128, seq, kFbMc, 32u << 20, 16u << 20};
    if (!gfx8) in.insert(in.end(), {12, kRptr, kWptr, kFlush, 0, kVram >> 20});
    if (computeQueues)
        in.insert(in.end(), {kQueuesAt, how == WF_KICK_POLL ? WF_QUEUES(computeQueues, how, kPoll, 0)
                                                            : WF_QUEUES(computeQueues, how, kQueueWptr, kSelect)});
    uint64_t none = 0;
    CHECK(!root.call(WF_SEL_HANDOFF, in, &none, 0), "HANDOFF was refused");
}
void turns(Client &root, uint64_t mode) {
    uint64_t v[10];
    CHECK(!root.call(WF_SEL_TURNS, {mode}, v, 10), "TURNS was refused");
}

struct Result { double worst, mean, app; }; // the desktop's milliseconds from submission to the end; the app's share of the time
// A desktop that draws a frame of `parts` buffers, 1 ms together, 60 times a second, and `apps` that always have `ahead`
// buffers of `us` submitted.
Result desktop_and_apps(Client &root, unsigned apps, uint32_t us, unsigned ahead, unsigned parts = 1) {
    std::vector<Client> app;
    for (unsigned i = 0; i < apps; ++i) app.emplace_back();
    std::vector<std::deque<uint32_t>> out(apps);
    std::deque<std::pair<uint32_t, uint64_t>> frames;
    const uint64_t begin = clock_us, busy0 = busy;
    uint64_t next = begin + 5000;
    double worst = 0, sum = 0;
    unsigned n = 0;
    while (clock_us - begin < 2000000) {
        for (unsigned i = 0; i < apps; ++i) {
            while (!out[i].empty() && app[i].done(out[i].front())) out[i].pop_front();
            while (out[i].size() < ahead) {
                const uint32_t t = app[i].submit(us);
                CHECK(t, "an app's submission was refused");
                if (!t) break;
                out[i].push_back(t);
            }
        }
        if (clock_us >= next) {
            uint32_t t = 0;
            for (unsigned i = 0; i < parts; ++i) t = root.submit(1000 / parts, WF_SUBMIT_URGENT);
            frames.push_back({t, clock_us});
            next += 16667;
        }
        while (!frames.empty() && root.done(frames.front().first)) {
            const double ms = double(clock_us - frames.front().second) / 1000;
            worst = std::max(worst, ms), sum += ms, ++n;
            frames.pop_front();
        }
        advance(50);
    }
    const double total = double(clock_us - begin);
    const Result r{worst, n ? sum / n : 0, double(busy - busy0 - n * 1000) / total};
    for (Client &c : app) c.close();
    if (!frames.empty()) root.done(frames.back().first, 1000000);
    advance(200000);
    return r;
}

void who_waits(Client &root) {
    struct Case { const char *what; unsigned apps; uint32_t us; unsigned ahead, parts; double most, busy; } const cases[] = {
        {"one app, 10 ms buffers, 3 ahead", 1, 10000, 3, 1, 12.5, 0.90},
        {"one app, 30 ms buffers, 3 ahead", 1, 30000, 3, 1, 32.5, 0.90},
        {"three apps, 10 ms buffers, 3 ahead", 3, 10000, 3, 1, 12.5, 0.90},
        {"one app, 0.1 ms buffers, 60 ahead", 1, 100, 60, 1, 4.5, 0.90},
        {"three apps, 10 ms, a desktop of 20 parts", 3, 10000, 3, 20, 12.5, 0.90},
    };
    for (const Case &c : cases) {
        turns(root, WF_TURNS_OFF);
        const Result before = desktop_and_apps(root, c.apps, c.us, c.ahead, c.parts);
        turns(root, WF_TURNS_ON);
        const Result after = desktop_and_apps(root, c.apps, c.us, c.ahead, c.parts);
        printf("  %-42s frame done after %5.1f ms (worst %5.1f), was %5.1f (%5.1f); apps have %.0f%% of the card, had %.0f%%\n",
               c.what, after.mean, after.worst, before.mean, before.worst, after.app * 100, before.app * 100);
        CHECK(after.worst < c.most, "a frame took %.1f ms", after.worst);
        CHECK(after.app > c.busy, "the card stood still");
    }
}

void alone() { // nobody else: as fast as without turns
    for (const uint32_t us : {50u, 500u, 5000u}) {
        Client a;
        std::deque<uint32_t> out;
        const uint64_t begin = clock_us, before = busy;
        while (clock_us - begin < 1000000) {
            while (!out.empty() && a.done(out.front())) out.pop_front();
            while (out.size() < 100) out.push_back(a.submit(us));
            advance(1000); // it comes back rarely: the thread has to keep the card busy
        }
        const double share = double(busy - before - (steps.empty() ? 0 : busyUntil - clock_us)) / double(clock_us - begin);
        CHECK(share > 0.98, "alone with %u us buffers, the card worked %.1f%% of the time", us, share * 100);
        a.close();
        advance(200000);
    }
}

void fair_shares() {
    Client a, b;
    std::deque<uint32_t> x, y;
    std::map<uint64_t, int> whose;
    const size_t from = ran.size();
    for (const uint64_t begin = clock_us; clock_us - begin < 1000000; advance(100)) {
        while (!x.empty() && a.done(x.front())) x.pop_front();
        while (!y.empty() && b.done(y.front())) y.pop_front();
        while (x.size() < 12) x.push_back(a.submit(4000)), whose[a.sent.back().second] = 1; // greedy
        while (y.size() < 2) y.push_back(b.submit(4000)), whose[b.sent.back().second] = 2;
    }
    int n[3] = {};
    for (size_t i = from; i < ran.size(); ++i) ++n[whose[ran[i]]];
    CHECK(n[1] && n[2] > n[1] * 9 / 10, "an app with 12 buffers waiting got %d turns, one with 2 got %d", n[1], n[2]);
    a.close(), b.close();
    advance(200000);
}

// Clients at random: WAIT never says that something is done before it is, and says so once it is.
void random_clients(Client &root) {
    srand(1);
    for (unsigned round = 0; round < 20; ++round) {
        std::vector<Client> c(6);
        for (unsigned step = 0; step < 1500; ++step) {
            Client &u = c[unsigned(rand()) % c.size()];
            const unsigned what = unsigned(rand()) % 10;
            if (what < 5) {
                if (!u.submit(1u + unsigned(rand()) % 3000)) advance(1000);
            } else if (what < 6) {
                root.submit(200, WF_SUBMIT_URGENT);
            } else {
                advance(unsigned(rand()) % 1500);
            }
            if (u.sent.empty()) continue;
            const size_t k = unsigned(rand()) % u.sent.size();
            uint64_t last;
            const bool done = u.done(u.sent[k].first, 0, &last);
            CHECK(!done || has_run(u.sent[k].second), "ticket %u is done but its buffer has not run", u.sent[k].first);
            if (!done) advance(0);
            for (size_t i = u.sent.size() > 40 ? u.sent.size() - 40 : 0; i < u.sent.size(); ++i)
                if (int32_t(uint32_t(last) - u.sent[i].first) >= 0)
                    CHECK(has_run(u.sent[i].second), "the last is %u, but %u has not run", uint32_t(last), u.sent[i].first);
            if (what == 9) { // the same through somebody else
                uint64_t theirs;
                const bool too = root.done(u.sent[k].first, 0, &theirs);
                CHECK(!too || has_run(u.sent[k].second), "another client hears that %u is done", u.sent[k].first);
            }
        }
        for (Client &u : c) {
            CHECK(u.sent.empty() || u.done(u.sent.back().first, 60000000), "the last submission never ends");
            size_t at = 0;
            for (const uint64_t ib : ran)
                if (at < u.sent.size() && ib == u.sent[at].second) ++at;
            CHECK(at == u.sent.size(), "a client's buffers ran out of order (%zu of %zu)", at, u.sent.size());
            u.close();
        }
        ran.clear();
        root.sent.clear();
        advance(100000);
        uint64_t v = 0;
        CHECK(!root.done(uint32_t(root.submit(10) + 5)), "a ticket nobody has is done");
        (void)v;
        advance(1000);
    }
}

void closing(Client &root) {
    Client a, b;
    std::vector<uint32_t> t;
    for (int i = 0; i < 10; ++i) t.push_back(a.submit(5000));
    b.submit(100);
    a.close();
    const uint64_t begin = clock_us;
    CHECK(b.done(b.sent[0].second ? b.sent[0].first : 0, 1000000), "a client waits for one that has gone");
    CHECK(clock_us - begin < 26000, "work of a client that has gone still runs: %llu us", (unsigned long long)(clock_us - begin));
    CHECK(root.done(t.back(), 1000000), "the ticket of a client that has gone never ends");
    CHECK(!has_run(a.sent.back().second), "the last buffer of a client that has gone ran");
    b.close();
    advance(100000);
}

void limits(Client &root) {
    Client a;
    IOReturn r = 0;
    unsigned n = 0;
    while (n < 1000 && a.submit(20000, 0, &r)) ++n;
    CHECK(n > 128 && n < 200 && r == kIOReturnBusy, "a client could submit %u buffers, then 0x%x", n, unsigned(r));
    // Marked urgent, but not root: it waits like everyone
    Client b;
    const uint32_t mine = b.submit(100, WF_SUBMIT_URGENT);
    uint64_t v[10] = {};
    CHECK(!root.call(WF_SEL_TURNS, {0}, v, 10) && v[0] == 1 && v[1] > 100, "TURNS says %llu held", (unsigned long long)v[1]);
    CHECK(a.call(WF_SEL_TURNS, {WF_TURNS_OFF}, v, 10) == kIOReturnNotPrivileged, "anyone may turn the turns off");
    a.close();
    CHECK(b.done(mine, 1000000), "a small buffer never ran");
    root.call(WF_SEL_TURNS, {0}, v, 10);
    CHECK(!v[2] && v[6], "a client without rights was urgent (%llu urgent, %llu others)", (unsigned long long)v[2], (unsigned long long)v[6]);
    b.close();
    advance(1000000);
}
uint64_t allocate(Client &c, uint64_t bytes) { // ~0: no room
    uint64_t at = ~0ull;
    return c.call(WF_SEL_ALLOC, {bytes, 0}, &at, 1) ? ~0ull : at;
}

void compute_queues(Client &root) {
    uint64_t info[9] = {};
    root.call(WF_SEL_INFO, {}, info, 9);
    CHECK(info[8] & WF_CAP_QUEUES, "INFO has no compute queues");
    { // four-second buffers beside the desktop
        Client model;
        CHECK(model.submit(4000000, WF_SUBMIT_COMPUTE) && model.submit(4000000, WF_SUBMIT_COMPUTE), "a compute buffer was refused");
        root.submit(100, WF_SUBMIT_URGENT); // the desktop is in use: the app beside it gets the shared part of the ring
        const Result r = desktop_and_apps(root, 1, 5000, 3);
        printf("  %-42s frame done after %5.1f ms (worst %5.1f)\n", "one app, 5 ms, and 4 s compute buffers", r.mean, r.worst);
        CHECK(r.worst < 7.5, "a frame took %.1f ms beside a compute program", r.worst);
        CHECK(!model.done(model.sent[0].first), "a buffer of 4 s is done early");
        CHECK(model.done(model.sent[1].first, 9000000), "a compute buffer never ends");
        // Its queue is its own for good, with the flag or without
        const auto total = [] {
            unsigned n = 0;
            for (const SimQueue &q : queues) n += q.ran;
            return n;
        };
        const unsigned before = total();
        model.done(model.submit(100), 1000000);
        CHECK(total() == before + 1, "a compute client's later buffer went to the ring");
        model.close();
    }
    { // the host's second screen asks for a frame without being a client (this crashed the Astra)
        const uint32_t frame = root.submit(3000, WF_SUBMIT_URGENT);
        CHECK(!windfall::frame_done(threadArg, frame, 0), "a frame is done early");
        CHECK(windfall::frame_done(threadArg, frame, 1000000), "a frame is never done");
    }
    { // as many clients as queues: one each
        std::vector<Client> c(queueCount);
        const uint64_t begin = clock_us;
        for (Client &u : c) u.submit(50000, WF_SUBMIT_COMPUTE);
        for (Client &u : c) CHECK(u.done(u.sent[0].first, 1000000), "a compute buffer never ends");
        CHECK(clock_us - begin < 60000, "%u clients shared queues: %llu us", queueCount, (unsigned long long)(clock_us - begin));
        for (Client &u : c) u.close();
    }
    { // too much for one queue, and the ring's end
        Client u;
        IOReturn r = 0;
        unsigned n = 0;
        while (n < 1000 && u.submit(1000, WF_SUBMIT_COMPUTE, &r)) ++n;
        CHECK(n == 32 && r == kIOReturnBusy, "a compute client could submit %u, then 0x%x", n, unsigned(r));
        for (int i = 0; i < 200; ++i) {
            while (!u.submit(10, WF_SUBMIT_COMPUTE)) advance(500);
        }
        CHECK(u.done(u.sent.back().first, 1000000), "the ring's end stops a compute queue");
        u.close();
    }
    { // memory of a client that has gone, while its buffer still writes there
        Client u, v;
        const uint64_t mine = allocate(u, 12u << 20);
        CHECK(mine != ~0ull, "no memory");
        u.submit(300000, WF_SUBMIT_COMPUTE);
        const uint64_t ib = u.sent[0].second;
        u.close();
        CHECK(allocate(v, 12u << 20) == ~0ull, "memory that the card still writes to was given away");
        CHECK(!has_run(ib), "the test is too slow");
        advance(400000);
        CHECK(has_run(ib) && allocate(v, 12u << 20) == mine, "memory of a client that has gone is lost");
        v.close();
    }
    { // a buffer that never ends: the others go on, and new clients keep away from it
        Client stuck;
        stuck.submit(2000000000, WF_SUBMIT_COMPUTE);
        stuck.close();
        for (int i = 0; i < 20; ++i) {
            Client u;
            CHECK(u.done(u.submit(1000, WF_SUBMIT_COMPUTE), 10000), "a compute client got the queue that hangs");
            u.close();
        }
        CHECK(root.done(root.submit(1000, WF_SUBMIT_URGENT), 5000), "a compute queue that hangs stops the desktop");
    }
}

// Clients at random, some on the compute queues
void random_mix(Client &root) {
    for (unsigned round = 0; round < 10; ++round) {
        std::vector<Client> c(12);
        for (unsigned step = 0; step < 2000; ++step) {
            const size_t k = unsigned(rand()) % c.size();
            Client &u = c[k];
            if (rand() % 2) {
                if (!u.submit(1u + unsigned(rand()) % 3000, k % 2 ? WF_SUBMIT_COMPUTE : 0)) advance(1000);
            } else {
                advance(unsigned(rand()) % 1000);
            }
            if (u.sent.empty()) continue;
            const auto &[ticket, ib] = u.sent[unsigned(rand()) % u.sent.size()];
            uint64_t last;
            CHECK(!u.done(ticket, 0, &last) || has_run(ib), "ticket %u is done but its buffer has not run", ticket);
            for (size_t i = u.sent.size() > 40 ? u.sent.size() - 40 : 0; i < u.sent.size(); ++i)
                if (int32_t(uint32_t(last) - u.sent[i].first) >= 0)
                    CHECK(has_run(u.sent[i].second), "the last is %u, but %u has not run", uint32_t(last), u.sent[i].first);
            CHECK(!root.done(ticket) || has_run(ib), "another client hears that %u is done", ticket);
        }
        for (Client &u : c) {
            CHECK(u.sent.empty() || u.done(u.sent.back().first, 60000000), "the last submission never ends");
            size_t at = 0;
            for (const uint64_t ib : ran)
                if (at < u.sent.size() && ib == u.sent[at].second) ++at;
            CHECK(at == u.sent.size(), "a client's buffers ran out of order (%zu of %zu)", at, u.sent.size());
            u.close();
        }
        ran.clear();
        advance(100000);
    }
}
} // namespace

int main() {
    windfall::Card card{};
    card.vramCpu = kVramCpu, card.vramBytes = kVram, card.regsCpu = kRegsCpu, card.regsBytes = 256u << 10;
    card.device = 0x7550;
    windfall::publish(card);
    if (!svcTable) return puts("the service was not published"), 1;
    Client root(true);
    for (const bool old : {false, true}) {
        gfx8 = old;
        for (const uint32_t seq : {7u, 0xfffffff0u}) { // the second wraps
            printf("%s, tickets from %u:\n", old ? "GFX8" : "GFX12", seq);
            hand_off(root, 16384, seq);
            limits(root);
            closing(root);
            random_clients(root);
            if (seq == 7) {
                alone();
                fair_shares();
                who_waits(root);
            }
        }
    }
    gfx8 = false;
    for (const unsigned how : {WF_KICK_POLL, WF_KICK_REGISTER})
        for (const uint32_t seq : {7u, 0xfffffff0u}) {
            printf("GFX12 with compute queues, told %s, tickets from %u:\n", how == WF_KICK_POLL ? "to poll" : "by register", seq);
            hand_off(root, 16384, seq, 8, how);
            random_mix(root);
            compute_queues(root);
        }
    hand_off(root, 16384, 7); // without them, the flag means nothing
    Client plain;
    CHECK(plain.done(plain.submit(1000, WF_SUBMIT_COMPUTE), 100000), "a compute buffer on the ring never ends");
    CHECK(steps.empty() && ran.size() == 1, "it did not run on the ring");
    printf("%s\n", problems ? "FAILED" : "Clients take turns, and compute queues: passed");
    return problems != 0;
}
