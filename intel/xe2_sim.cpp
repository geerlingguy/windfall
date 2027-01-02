// SPDX-License-Identifier: MIT
// Runs xe2.cpp, guc.cpp, work.cpp and shaders.cpp against a simulated Arc B580 and made-up GuC files. Offsets are written out here again. The card
// answers the graphics part's registers only while it's awake, and takes writes only where the tool may write. Its GuC reads
// everything through the GGTT and checks what it's given. It can't tell whether a real card agrees: the fuses, the VRAM's
// layout and how the GuC behaves are made up. It can't run shaders either: it knows what the ones of first.ll should do, and
// does that for every thread that a launch asks for.
// Usage: xe2_sim [GUC.bin]
#include "first_shaders.hpp"
#include "displays.hpp"
#include "share.hpp"
#include "shaders.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>

using namespace windfall::intel;

static void check(bool ok, const char *what) {
    if (ok) return;
    printf("FAIL: %s\n", what);
    exit(1);
}
static void refuses(const char *text, const std::function<void()> &f) {
    try {
        f();
    } catch (const Error &e) {
        if (strstr(e.what(), text)) return;
        printf("FAIL: \"%s\" instead of \"%s\"\n", e.what(), text);
        exit(1);
    }
    printf("FAIL: no error, want \"%s\"\n", text);
    exit(1);
}

struct Card : Bus {
    std::map<uint32_t, uint32_t> regs{
        {0xd8c, 20u << 22 | 1u << 14 | 4}, {0x380d8c, 13u << 22 | 1u << 14 | 4}, // 20.01, 13.01
        {0x138320, 1u << 1}, {0x101010, 1u << 7}, {0x138434, 0x12340029}, {0x1382c0, 46},
        {0x9118, 0x003f00f0}, {0x9134, 0xff}, {0xc000, 1}, {0xd00, 2 << 3 | 2 << 1},
        {0x913c, 0xfffff}, {0x9150, 0}, {0x9154, 0}, {0x9144, 0xfffff}, {0x9148, 0}, {0x914c, 0},
        {0x4900, 12u << 8 | 1}, {0x108100, 0}, {0x108104, 0}, {0x8800, 0}, {0x8804, 0},
    };
    bool sleepy = false, taken = false, awake = false, locked = false, steered = false;
    uint64_t time = 0;
    int writes = 0;
    Card() { layout((12ull << 30) - (64ull << 20), 6); }
    void layout(uint64_t ggtt, uint32_t nodes) {
        regs[0x108100] = uint32_t(ggtt), regs[0x108104] = uint32_t(ggtt >> 32);
        const uint64_t ccs = ggtt - (12ull << 30) / 512;
        const uint64_t share = (ccs / nodes) & ~0x3full; // may be rounded down: the tool has to round up again
        regs[0x8800] = uint32_t(share) | 1, regs[0x8804] = uint32_t(share >> 32);
    }
    uint32_t rd32(uint32_t r) override {
        if (r == 0xdfc) return awake;
        if (r == 0xfd0) {
            check(awake, "the semaphore was asked for while the card sleeps");
            if (locked || taken) return 0; // taken: by the card's firmware, for good
            locked = true;
            return 1;
        }
        check(regs.contains(r), "a register was read that the tool doesn't need");
        const bool always = r >= 0x40000 || r == 0xd8c;
        if (!always) check(awake, "a graphics register was read while the card sleeps");
        if (r == 0x4900 || r == 0x8800 || r == 0x8804) check(locked && steered, "a steered register was read without the selector");
        if (r == 0x138434 && !awake) return 0; // as the real B70
        return regs[r];
    }
    void wr32(uint32_t r, uint32_t v) override {
        writes++;
        if (r == 0xa188) {
            check(v == 0x10001 || v == 0x10000, "FORCEWAKE_GT");
            if (v == 0x10000) check(!locked, "the card went to sleep with the semaphore taken");
            awake = v & 1 && !sleepy;
        } else if (r == 0xfd4) {
            check(locked && v == 1u << 31, "the selector");
            steered = true;
        } else if (r == 0xfd0) {
            check(locked && v == 1, "the semaphore");
            locked = steered = false;
        } else {
            check(false, "a write to another register");
        }
    }
    void wr64(uint32_t, uint64_t) override { check(false, "a write to the GGTT"); }
    uint32_t vram32(uint64_t) override { check(false, "a read of the VRAM"); return 0; }
    void set_vram32(uint64_t, uint32_t) override { check(false, "a write to the VRAM"); }
    uint64_t now_us() override { return time += 1; }
    void delay_us(uint32_t us) override { time += us; }
};

static std::vector<uint8_t> guc_file(uint32_t release) {
    constexpr uint32_t code = 10000, key = 96, modulus = 96, exponent = 1;
    std::vector<uint32_t> w(32 + code + key);
    w[0] = 6, w[1] = 32 + key + modulus + exponent, w[4] = 0x8086, w[6] = w[1] + code;
    w[7] = key, w[8] = modulus, w[9] = exponent, w[16] = release, w[17] = 1 << 16 | 46 << 8, w[30] = 9 << 20;
    for (uint32_t i = 32; i < w.size(); i++) w[i] = i * 0x01000193;
    std::vector<uint8_t> b(w.size() * 4);
    memcpy(b.data(), w.data(), b.size());
    return b;
}

struct GucCard : Card {
    enum Fault { None, BadSignature, Silent, Exception, StuckReset, StuckCopy, NotInReset, WopcmFixed, Refuses, Mute, EmptyTable, BadVram, LaterAnswer };
    Fault fault = None;
    std::vector<uint8_t> file;
    std::vector<uint32_t> vram = std::vector<uint32_t>(32 << 18); // 32 MiB from 64 MiB on
    std::map<uint64_t, uint32_t> top; // the end of VRAM, where the clients' fence is
    std::map<uint32_t, uint64_t> ggtt; // by page
    std::map<uint32_t, uint32_t> set;  // steered and GuC registers that were written
    std::vector<uint32_t> table{1, 1, 5, 2, 1, 20, 70, 2, 7, 8};
    bool larger = false; // graphics 20.02, 32 GiB
    bool video = false;  // this is the video part, behind a VideoCard
    bool flushed = false, running = false, copied = false;
    int starts = 0, polls = 0, busy = 0, unflushed = 0;
    explicit GucCard(const std::vector<uint8_t> &f, Fault x = None) : fault(x), file(f) {
        if (x == WopcmFixed) regs[0xc050] = 0x100000 | 1, regs[0xc340] = 0x4000 | 1;
        else regs[0xc050] = regs[0xc340] = 0;
        regs[0x138000] = 24u << 16 | 171; // 2850 MHz
        regs[0xa168] = ~0u;
        regs[0xc014] = 0;
    }
    void enlarge() {
        larger = true;
        regs[0xd8c] = 20u << 22 | 2u << 14, regs[0x380d8c] = 13u << 22 | 1u << 14;
        regs[0x4900] = 32u << 8 | 1, regs[0x9118] = 0x00ff00f0, regs[0x913c] = regs[0x9144] = ~0u;
        const uint64_t ggtt = (32ull << 30) - (64ull << 20), share = (ggtt - (64ull << 20)) / 8 & ~0x3full;
        regs[0x108100] = uint32_t(ggtt), regs[0x108104] = uint32_t(ggtt >> 32);
        regs[0x8800] = uint32_t(share) | 1, regs[0x8804] = uint32_t(share >> 32);
    }
    uint32_t guc32(uint32_t at) { // what the GuC reads
        check(flushed, "the GuC used the GGTT before its old entries were dropped");
        check(at >= 4u << 20 && at < 0xfee00000, "the GuC can't see this address");
        const auto e = ggtt.find(at >> 12);
        check(e != ggtt.end() && (e->second & 3) == 3 && e->second >> 52 == 2, "a GGTT entry");
        const uint64_t v = (e->second & 0xffffffffff000ull) + (at & 0xfff);
        check(v < details(), "a GGTT entry is past the usable VRAM");
        return word(v);
    }
    uint32_t &word(uint64_t at) {
        if (at >= details() - (4ull << 20) && at < 32ull << 30 && !(at & 3)) return top[at];
        if (at >= 128ull << 20 && at < 130ull << 20 && !(at & 3)) return top[at]; // pictures
        const uint64_t from = (video ? 96ull : 64ull) << 20;
        check(at >= from && at < from + (32ull << 20) && !(at & 3), "a VRAM address");
        return vram[(at - from) / 4];
    }
    uint64_t details() const { return (12ull << 30) - (88ull << 20); }
    uint32_t file32(uint32_t at) const {
        uint32_t v;
        memcpy(&v, &file[at], 4);
        return v;
    }
    static bool steeredRegister(uint32_t r) {
        return (r >= 0x4000 && r < 0x4040) || r == 0x4194 || (r >= 0x47fc && r <= 0x4820) || (r >= 0x4848 && r < 0x48a8) || r == 0xb1ac;
    }
    uint32_t rd32(uint32_t r) override {
        if (r == 0x1901f8) return 0;
        if (r >= 0x190240 && r < 0x190250) {
            if (r == 0x190240 && busy && !--busy) set[r] = 0xf0000000 | uint32_t(table.size() * 4);
            return set[r];
        }
        if (r == 0x4194 || r == 0xa168 || r == 0x941c || r == 0xc314 || (r >= 0xc180 && r < 0xc1c0)) {
            check(awake, "a GuC register was read while the card sleeps");
            if (r == 0x4194) check(locked && steered, "a steered register was read without the selector");
            return r == 0xa168 && !set.contains(r) ? regs[r] : set[r];
        }
        if (r == 0xc000 && running) {
            polls++;
            if (fault == Silent) return 0x0100;
            if (fault == BadSignature) return 0x50 << 1;
            if (fault == Exception) return 0x7000 | 0x76 << 1;
            return polls < 5 ? 0x3000 | 0x76 << 1 : 0x8003f000 | 0x76 << 1;
        }
        return Card::rd32(r);
    }
    void wr32(uint32_t r, uint32_t v) override {
        if (r == 0xa188 || r == 0xfd0 || r == 0xfd4) return Card::wr32(r, v);
        check(awake, "a write while the card sleeps");
        if (steeredRegister(r)) {
            check(video || (locked && steered), "a steered register was written without the selector");
            set[r] = v;
        } else if (r == 0xd8c) {
            check(v == 0, "GMD_ID");
            unflushed = 0;
        } else if (r == 0xcf80) {
            check(v == 1u << 6, "PVC_GUC_TLB_INV_DESC1");
            set[r] = v;
        } else if (r == 0xcf7c) {
            check(v == 1 && set[0xcf80] && (larger || !unflushed), "PVC_GUC_TLB_INV_DESC0");
            flushed = true;
        } else if (r == 0x941c) {
            check(v == 1u << 3, "something other than the GuC was reset");
            running = copied = false, polls = 0;
            regs[0xc000] = fault != NotInReset;
            set[r] = fault == StuckReset ? v : 0;
        } else if (r == 0xc050 || r == 0xc340) {
            check(!(regs[r] & 1), "the protected memory was set twice");
            regs[r] = v | 1;
        } else if (r == 0xc314) {
            if (v == 0x110011) copy();
            else check(v == 0x100000, "DMA_CTRL");
        } else if (r == 0x1901f0) {
            check(v == 0 && ready(), "the GuC was rung before it's ready");
            answer();
        } else if ((r >= 0xc180 && r < 0xc1bc) || r == 0xc200 || (r >= 0xc300 && r <= 0xc310) || r == 0xc064 || r == 0x13816c ||
                   r == 0xa008 || r == 0xa024 || r == 0xa168 || (r >= 0x190240 && r < 0x190250)) {
            set[r] = v;
        } else {
            check(false, "a write to another register");
        }
    }
    bool ready() const { return running && polls >= 5; }
    void wr64(uint32_t r, uint64_t v) override {
        check(awake && r >= 8u << 20 && r < 16u << 20 && !(r & 7), "a GGTT write");
        check(!running, "the GGTT was changed under a running GuC");
        check(++unflushed <= 1100 || larger, "too many GGTT writes in a row");
        flushed = false;
        const uint32_t page = (r - (8u << 20)) / 8;
        if (v) ggtt[page] = v;
        else ggtt.erase(page);
    }
    uint32_t vram32(uint64_t at) override { return fault == BadVram ? 0 : word(at); }
    virtual bool works() const { return false; }
    void set_vram32(uint64_t at, uint32_t v) override {
        check(!running || works(), "the VRAM was changed under a running GuC");
        word(at) = v;
    }
    void copy() {
        check(regs[0xc000] & 1, "the copy started without a reset");
        // caches
        check(set[0x4000] == 0xc && set[0x400c] == 0x13c && set[0x403c] == 0x100, "caches");
        check(larger ? !set.contains(0xb1ac) && !set.contains(0x4194) && set[0x48a4] == 0xcf : set[0xb1ac] == 0xf && set[0x4194] & 64 && !set.contains(0x4898), "workarounds");
        check(set[0x4808] == 0xf && set[0x4894] == 0x8f && set[0x480c] == 0x3c && set[0x4848] == 0x30 && set[0x4820] == 0xc && set[0x47fc] == 0xf, "PAT entries");
        check(set[0xc064] == 0x03008602 && set[0x13816c] == 1 && set[0xa168] == ~0x200u, "the GuC's own settings");
        check(set[0xa008] == (larger ? 171u : 128u) << 23 && set[0xa024] == 0, "the clock");
        // the file
        const uint32_t from = set[0xc300], code = (file32(24) - file32(4)) * 4;
        check(set[0xc304] == 8u << 16 && set[0xc308] == 0x2000 && set[0xc30c] == 7u << 16 && set[0xc310] == 128 + code, "the copy's addresses");
        for (uint32_t at = 0; at < 128 + code; at += 4) check(guc32(from + at) == file32(at), "the firmware as the GuC sees it");
        for (uint32_t at = 0; at < 384; at += 4) check(guc32(set[0xc200] + at) == file32(128 + code + at), "the key as the GuC sees it");
        check((regs[0xc050] & ~0xfffu) >= 128 + code + 0x6000, "the protected memory is too small");
        // the parameters
        check(set[0xc180] == 0 && set[0xc188] == (works() && !video ? 0x800u : 0) && set[0xc18c] == (works() ? 20u : 0) && set[0xc190] == 64 && set[0xc198] == 0xe20b0000, "parameters");
        const uint32_t log = set[0xc184];
        check((log & 0xfff) == (7 | 3 << 4 | 15 << 6), "the log's sizes");
        for (uint32_t at = 0; at < 4096 + (16 << 10) + (64 << 10) + (1 << 20); at += 4096) check(guc32((log & ~0xfffu) + at) == 0, "the log");
        const uint32_t ads = set[0xc194] >> 1 << 12;
        const uint32_t policies = guc32(ads + 4100), system = guc32(ads + 4104), own = guc32(ads + 4244);
        check(policies == ads + 4572 && guc32(policies + 64) == 500000 && guc32(policies + 68) == 1 && guc32(policies + 72) == 15, "policies");
        check(system == ads + 4668 && guc32(system + 508) == 0x20202020, "engines");
        check_engines(ads, system);
        check(!(own & 0xfff), "the GuC's own memory isn't aligned");
        for (uint32_t at = 0; at < file32(120); at += 4096) check(guc32(own + at) == 0, "the GuC's own memory");
        check(own >= ads + 21820 && own + file32(120) <= (log & ~0xfffu), "the GuC's tables overlap");
        set[0xc314] = fault == StuckCopy ? 1 : 0;
        running = true, starts++;
    }
    virtual void check_engines(uint32_t, uint32_t system) { check(guc32(system) == 0x20202020 && guc32(system + 512) == 0, "engines"); }
    virtual void answer() {
        check(set[0x190240] == 0x4100 && set[0x190248] == 0, "the request");
        if (fault == Mute) return;
        if (fault == Refuses) { set[0x190240] = 0xe0070030; return; }
        const uint32_t to = set[0x190244], size = set[0x19024c];
        if (size && fault != EmptyTable) {
            check(size == table.size() * 4, "the table's size");
            for (uint32_t i = 0; i < table.size(); i++) {
                guc32(to + i * 4);
                word((ggtt[to >> 12] & 0xffffffffff000ull) + (to & 0xfff) + i * 4) = table[i];
            }
        }
        if (fault == LaterAnswer) busy = 4;
        set[0x190240] = fault == LaterAnswer ? 0xb0000000 : 0xf0000000 | uint32_t(table.size() * 4);
    }
};

static void guc_tests(const std::vector<uint8_t> &file) {
    for (const bool larger : {false, true})
    for (const auto fault : {GucCard::None, GucCard::LaterAnswer}) {
        GucCard card(file, fault);
        if (larger) card.enlarge();
        const Identity id = identify(card);
        const Details d = details(card, id);
        check(!larger || (d.vram == 32ull << 30 && d.computeCores == 32 && d.l3Nodes == 8), "the larger card");
        check(d.clock == 19200000 && d.l3 == (larger ? ~0u : 0xffffffu) && d.units == 0xff && d.geometry[0] == (larger ? ~0u : 0xfffffu), "the card's masks and clock");
        {
            Guc guc(card, id, d, file, 0xe20b, 0);
            for (int i = 1; i <= 2; i++) {
                guc.start();
                check(card.starts == i && guc.status == 0x8003f0ec && guc.startedIn > 0, "the GuC's start");
                check(guc.hardware() == card.table, "the GuC's table");
                guc.stop();
                check(!card.running && card.ggtt.empty() && card.flushed, "the GuC's stop");
            }
            guc.start(); // the destructor stops it
        }
        check(!card.running && card.ggtt.empty() && !card.awake && !card.locked, "the card was left in use");
    }
    const struct {
        GucCard::Fault fault;
        const char *text;
    } faults[] = {{GucCard::BadSignature, "signature is wrong"}, {GucCard::Silent, "no answer within 3 s"}, {GucCard::Exception, "exception in the firmware"},
                  {GucCard::StuckReset, "reset doesn't end"}, {GucCard::StuckCopy, "doesn't finish copying"}, {GucCard::NotInReset, "isn't in reset"},
                  {GucCard::Refuses, "error 0x30, hint 0x7"}, {GucCard::Mute, "doesn't answer"}, {GucCard::EmptyTable, "didn't reach the VRAM"},
                  {GucCard::BadVram, "doesn't keep what is written"}};
    for (const auto &f : faults) {
        GucCard card(file, f.fault);
        const Identity id = identify(card);
        const Details d = details(card, id);
        refuses(f.text, [&] {
            Guc guc(card, id, d, file, 0xe20b, 0);
            guc.start();
            guc.hardware();
        });
        check(!card.awake && !card.locked, "left awake after an error of the GuC");
        check(f.fault == GucCard::StuckReset || f.fault == GucCard::NotInReset || (!card.running && card.ggtt.empty()), "left running after an error");
    }
    { // set by an earlier driver
        GucCard card(file, GucCard::WopcmFixed);
        const Identity id = identify(card);
        Guc guc(card, id, details(card, id), file, 0xe20b, 0);
        guc.start();
        guc.stop();
        card.regs[0xc050] = 0x5000 | 1;
        refuses("doesn't fit this file", [&] { guc.start(); });
    }
    GucCard other(file);
    Identity id = identify(other);
    const Details d = details(other, id);
    id.graphics = 2004;
    refuses("only 20.01", [&] { Guc guc(other, id, d, file, 0xe212, 0); });
}

// Takes jobs too: its GuC reads messages from the queue in VRAM, and its engines run the few commands that the jobs are made of,
// through the page table. They run at once, so nothing here is about timing.
struct WorkCard final : GucCard {
    enum Trouble { Fine, Hang, NotMapped, Refusal, WrongNumber, LostEvent, StuckFullReset, LostThreads, NoClocks };
    Trouble trouble;
    struct Context {
        uint32_t kind, mask, at;
        bool on, policy;
    };
    std::map<uint32_t, Context> contexts;
    std::map<uint32_t, bool> wholeGroups; // contexts that let whole threadgroups end before another has the engine
    std::map<uint32_t, bool> noDrawing; // contexts that have set a drawing state of their own
    std::map<uint32_t, uint64_t> queue; // settings by key
    bool open = false, render = false, ccs = false, controlled = false;
    std::map<uint32_t, uint32_t> clocks; // settings by number
    int resets = 0, jobs = 0, copies = 0, wraps = 0, launches = 0;
    uint32_t sendHead = 0, receiveTail = 0;
    explicit WorkCard(const std::vector<uint8_t> &f, Trouble t = Fine) : GucCard(f), trouble(t) { regs[0x9114] = 0xfu << 16; }
    bool works() const override { return true; }
    static bool engine(uint32_t r) {
        for (const uint32_t base : {0x2000u, 0x1a000u, 0x1c000u, 0x1e000u, 0x26000u, 0x22000u, 0x3ee000u, 0x1c0000u, 0x1d0000u, 0x1c8000u})
            if (r >= base && r < base + 0x400) return true;
        return r == 0x14800 || r == 0x14804;
    }
    static bool cores(uint32_t r) { return (r >= 0xe000 && r < 0xf000) || r == 0x7044; }
    static bool tuning(uint32_t r) { return r == 0xb158 || r == 0x8828 || r == 0xb108 || r == 0xb104 || r == 0x4148 || r == 0xb0c8; }
    uint32_t rd32(uint32_t r) override {
        if (r == 0xd84) return render;
        if (video) {
            if (r == 0x9140) return 1u << 16 | 5;
            if (r == 0xd50 || r == 0xd58) return set[r - 0xd50 + 0xa540];
            if (r == 0xd70) return set[0xa560];
            if (r == 0x4148 || r == 0xa210 || (r >= 0x1c0000 && (r & 0x3fff) >= 0x3f00)) return r == 0xa210 && !set.contains(r) ? 0xffff : set[r];
        }
        if (r == 0xc60) return controlled ? 168 : 24;
        if (engine(r)) {
            check(awake && render, "an engine's register was read while it sleeps");
            return set[r];
        }
        if (cores(r) || tuning(r)) {
            check(locked && steered && (render || !cores(r)), "a core's register was read without the selector");
            return set.contains(r) ? set[r] : 0x00040000;
        }
        return GucCard::rd32(r);
    }
    void wr32(uint32_t r, uint32_t v) override {
        if (video && (r == 0xa540 || r == 0xa548 || r == 0xa560)) {
            check(awake && (v == 0x10001 || v == 0x10000), "FORCEWAKE_MEDIA");
            set[r] = v & 1;
            render = set[0xa540] && set[0xa548] && set[0xa560];
        } else if (video && (r == 0x4148 || r == 0xa210 || (r >= 0x1c0000 && (r & 0x3fff) >= 0x3f00))) {
            set[r] = v;
        } else if (r == 0xa278) {
            check(!video, "the render engine of the video part");
            check(awake && (v == 0x10001 || v == 0x10000), "FORCEWAKE_RENDER");
            render = v & 1;
        } else if (r == 0x941c && v == 1) {
            check(awake && render, "a reset while the card sleeps");
            resets++, running = copied = open = ccs = controlled = false, polls = 0, clocks.clear();
            contexts.clear(), queue.clear();
            for (auto i = set.begin(); i != set.end();) i = engine(i->first) || cores(i->first) || tuning(i->first) ? set.erase(i) : std::next(i);
            set[r] = trouble == StuckFullReset;
        } else if (engine(r)) {
            check(awake && render, "an engine's register was written while it sleeps");
            const uint32_t o = r & 0x3ff;
            const bool whole = r < 0x14000 || r > 0x14fff ? o == 0x98 || o == 0x80 : false;
            set[r] = whole ? v : (set[r] & ~(v >> 16)) | (v & v >> 16); // the others take a mask in their upper half
            if (!whole) check(!(v & 0xffff & ~(v >> 16)), "a masked register without its mask");
        } else if (cores(r) || tuning(r)) {
            check(locked && steered, "a core's register was written without the selector");
            const bool masked = cores(r) && r != 0xe530 && r != 0xe7c8 && r != 0xe7cc;
            set[r] = masked ? (set[r] & ~(v >> 16)) | (v & v >> 16) : v;
        } else {
            GucCard::wr32(r, v);
        }
    }
    void check_engines(uint32_t ads, uint32_t system) override {
        if (video) {
            check(guc32(system) == 0x20202020 && guc32(system + 32) == 0x20200200 && guc32(system + 64) == 0x20202000 && guc32(system + 516) == 5 && guc32(system + 520) == 1 && !guc32(system + 512), "the video engines");
            check(set[0xa210] == (0xffffu & ~0x198u) && set[0x1c3f1c] == 0 && set[0x1d029c] == 8, "the video engines' settings");
            check(guc32(ads + 32 * 8 + 4) == 8 && guc32(ads + 34 * 8 + 4) == 8 && guc32(ads + 64 * 8 + 4) == 6, "the video engines' registers");
            return;
        }
        check(guc32(system) == 0x20202000 && guc32(system + 96) == 0x20200800 && guc32(system + 128) == 0x03020100, "the engines' numbers");
        check(guc32(system + 512) == 1 && guc32(system + 524) == 0x101 && guc32(system + 528) == 15 && guc32(system + 516) == 0, "the engines that are there");
        check(guc32(ads + 4116 + 64) == 4 * 4096 - 4096 - 384 && guc32(ads + 4116 + 64 + 12) == 2 * 4096 - 4096 - 384 && guc32(ads + 4116 + 64 + 16) == 3 * 4096 - 4096 - 384, "the contexts' sizes");
        for (const uint32_t kind : {0u, 3u, 4u}) check(guc32(guc32(ads + 4116 + kind * 4)) == 0, "the empty contexts");
        const auto list = [&](uint32_t kind, uint32_t instance) {
            std::map<uint32_t, uint32_t> l;
            const uint32_t at = guc32(ads + (kind * 32 + instance) * 8), n = guc32(ads + (kind * 32 + instance) * 8 + 4);
            for (uint32_t i = 0; i < n; i++) l[guc32(at + i * 16)] = guc32(at + i * 16 + 8);
            return l;
        };
        const auto r = list(0, 0), b = list(3, 8), c = list(4, 3);
        check(r.size() == 17 && r.at(0x229c) == 1 && r.at(0x2080) == 0 && r.at(0xe4f0) == 3 && r.at(0xe7c8) == 2 && r.at(0x14804) == 1, "the render engine's registers");
        check(b.size() == 6 && b.contains(0x3ee29c) && c.size() == 6 && c.contains(0x260a8) && list(1, 0).empty(), "the other engines' registers");
        const uint32_t faults = guc32(ads + 4248);
        check(faults == ads + 21692 && guc32(faults) == ~0u && guc32(faults + 4) == ~0u, "the fault queues");
        for (uint32_t i = 0; i < 3; i++) {
            const uint32_t q = faults + 32 + i * 32, at = guc32(q + 8);
            check(guc32(q + 12) == 65536 && guc32(q + 4) == 0 && guc32(at) == 0 && guc32(at + 65532) == 0, "a fault queue");
            check(guc32(q) == uint32_t(ggtt[at >> 12] & 0xfffff000), "a fault queue's two addresses");
        }
        for (uint32_t i = 0; i < 2; i++)
            for (uint32_t k = 0; k < 6; k++)
                for (const uint32_t at : {4252u, 4380u}) check(guc32(guc32(ads + at + (i * 16 + k) * 4)) == 0, "what to record after a hang");
        check(guc32(guc32(ads + 4508)) == 0, "what to record after a hang");
        const uint32_t keys = guc32(ads + 4516), bytes = guc32(ads + 4524);
        check(bytes == (larger ? 8 : 16) && guc32(keys) == (larger ? 0x90090000u : 0x90050000u) && guc32(keys + bytes - 4) == 0x900b0000, "workarounds of the GuC");
        for (const uint32_t base : {0x2000u, 0x26000u, 0x3ee000u})
            check(set[base + 0x29c] == 8 && set[base + 0x98] == ~0u && guc32(set[base + 0x80]) == 0 && !(set[base + 0x9c] & 256), "an engine isn't on");
        check(set[0x14800] & 1 && set[0xb158] == 0x0004007f && set[0x8828] == 1u << 23 && (set.contains(0xb0c8) && set[0xb0c8] == 0x11111000u) == !larger, "graphics settings");
    }
    void answer() override {
        if (open) return messages();
        if (set[0x190240] == 0x4100) return GucCard::answer();
        const uint32_t key = set[0x190244] >> 16;
        if (set[0x190240] == 0x4509) {
            check(set[0x190244] == 1 && queue.size() == 6 && queue[0x904] == 4096 && queue[0x907] == 131072, "the queues' settings");
            open = true, sendHead = receiveTail = 0;
            set[0x190240] = 0xf0000000;
            return;
        }
        check(set[0x190240] == 0x508 && key >= 0x902 && key <= 0x907 && (set[0x190244] & 0xffff) == (key == 0x904 || key == 0x907 ? 1u : 2u), "a setting");
        queue[key] = set[0x190248] | uint64_t(set[0x19024c]) << 32;
        set[0x190240] = 0xf0000001;
    }
    uint32_t &cell(uint32_t at) { // in the GGTT
        guc32(at);
        return word((ggtt[at >> 12] & 0xffffffffff000ull) + (at & 0xfff));
    }
    void send(std::vector<uint32_t> m, uint32_t type = 1) {
        const uint32_t at = uint32_t(queue[0x905]), state = uint32_t(queue[0x906]);
        m[0] |= 1u << 31 | type << 28;
        m.insert(m.begin(), uint32_t(m.size()));
        for (const uint32_t w : m) cell(at + receiveTail * 4) = w, receiveTail = (receiveTail + 1) % 32768;
        cell(state + 4) = receiveTail;
    }
    void messages() {
        const uint32_t at = uint32_t(queue[0x902]), state = uint32_t(queue[0x903]);
        while (sendHead != cell(state + 4)) {
            if (cell(state + 4) < sendHead && !cell(at + sendHead * 4)) { // no room for the next message there
                for (; sendHead < 1024; sendHead++) check(cell(at + sendHead * 4) == 0, "the end of the queue isn't empty");
                sendHead = 0, wraps++;
                continue;
            }
            const uint32_t n = cell(at + sendHead * 4) & 0xff;
            check(n && !(cell(at + sendHead * 4) & 0xff00) && sendHead + 1 + n <= 1024, "a message's length");
            std::vector<uint32_t> m(n);
            for (uint32_t i = 0; i < n; i++) m[i] = cell(at + (sendHead + 1 + i) * 4);
            sendHead = (sendHead + 1 + n) % 1024;
            cell(state) = sendHead;
            check(m[0] >> 28 == 2, "a message's type");
            handle(m[0] & 0xffff, m);
        }
    }
    void handle(uint32_t action, const std::vector<uint32_t> &m) {
        if (trouble == Refusal) return send({0x30 | 7 << 16}, 6);
        if (action == 0x3003) {
            check(m.size() == 4 && (m[1] & 255) == 2, "a message about clocks");
            const uint32_t event = m[1] >> 8;
            if (event == 6) {
                check(controlled, "a clock's setting before they are controlled");
                clocks[m[2]] = m[3];
                return;
            }
            check((event == 0 || event == 5) && !m[3] && cell(m[2]) == 8192, "the clocks' memory");
            if (event == 0) cell(m[2] + 4) = trouble == NoClocks ? 5 : 3, controlled = true;
            else cell(m[2] + 132) = 24u << 8 | 180;
            return;
        }
        if (action == 0x4502) {
            check(m.size() == 12 && m[1] == 1 && !contexts.contains(m[2]) && (m[3] == 0 || (video && m[3] < 3) || m[3] == 3 || m[3] == 4) && m[11] == 0, "a context");
            check((m[10] & 0xfff) == 0x119, "a context's descriptor");
            contexts[m[2]] = {m[3], m[4], m[10] & ~0xfffu, false, false};
            return;
        }
        check(m.size() > 1 && contexts.contains(m[1]), "a message about an unknown context");
        Context &c = contexts[m[1]];
        if (action == 0x100b) {
            check(m.size() == 10 && m[2] == 0x20030001 && m[4] == 0x20010001 && m[6] == 0x20020001, "policies of a context");
            c.policy = true;
        } else if (action == 0x1001) {
            check(m.size() == 3 && c.policy && c.on != bool(m[2]), "a context's switch");
            c.on = m[2];
            if (trouble != LostEvent) send({0x1002, m[1], m[2]});
            if (c.on) run(m[1], c);
        } else if (action == 0x1000) {
            check(c.on, "a job for a context that is off");
            run(m[1], c);
        } else {
            check(action == 0x4503 && !c.on, "a message");
            contexts.erase(m[1]);
            send({0x4600, m[1]});
        }
    }
    uint64_t root = 0;
    static constexpr uint64_t kHostAddress = 0xa4800000;
    uint32_t host[16384] = {}; // the start of a window of 2 MiB and 4 KiB
    uint32_t *job(uint64_t address) { // through the page table
        uint64_t table = root;
        for (int level = 4; level >= 0; level--) {
            check((table & 0xfff) == 0x1b, "a page table's entry");
            const uint64_t at = (table & 0xffffffffff000ull) + (address >> (12 + 9 * level) & 511) * 8;
            const uint64_t v = uint64_t(word(at + 4)) << 32 | word(at);
            if (!v) return nullptr;
            if (level == 0 || (level == 1 && v & 128)) {
                if (!(v & 1 << 11)) { // the host's: an uncached page that snoops
                    check((v & 0xc1b) == 0xb && v >> 61 == 0 && v & (level ? 1 << 12 : 1 << 7), "a page of the host's");
                    const uint64_t mask = level ? 0x1fffff : 0xfff, to = (v & 0xffffffffff000ull & ~mask) + (address & mask & ~3ull);
                    return (to == address || address >> 44 == 1) && to >= kHostAddress && to < kHostAddress + sizeof host ? &host[(to - kHostAddress) / 4] : nullptr;
                }
                check((v & 0xc03) == 0xc03 && ((v & 0x18) == 0x18 || !(v & 0x18)), "a page");
                const uint64_t mask = level ? 0x1fffff : 0xfff;
                return &word((v & 0xffffffffff000ull & ~mask) + (address & mask & ~3ull));
            }
            table = v;
        }
        return nullptr;
    }
    void run(uint32_t id, const Context &c) {
        const uint32_t image = c.at + 4096;
        const uint32_t base = c.kind == 1 ? (c.mask == 1 ? 0x1c0000 : 0x1d0000) : c.kind == 2 ? 0x1c8000 : c.kind == 0 ? 0x2000 : c.kind == 3 ? (c.mask == 1 ? 0x22000 : 0x3ee000) : std::map<uint32_t, uint32_t>{{1, 0x1a000}, {2, 0x1c000}, {4, 0x1e000}, {8, 0x26000}}[c.mask];
        check(base && cell(image + 4) == (0x11081000u | 29) && cell(image + 0x84) == (0x11081000u | 17), "a context's lists");
        check(cell(image + 8) == base + 0x244 && cell(image + 0xc) == 0x90009 && cell(image + 0x10) == base + 0x34 && cell(image + 0xc8) == base + 0x270, "a context's registers");
        check(cell(image + (c.kind == 0 ? 68 : c.kind == 3 ? 70 : 52) * 4) == 0x05000001, "the end of a context's list");
        if (c.kind == 3) check(cell(image + 65 * 4) == (0x11081000u | 3) && cell(image + 66 * 4) == base + 0x200, "a copy engine's list");
        if (c.kind == 0) check(cell(image + 54 * 4) == (0x11081000u | 3), "a render engine's list");
        check(cell(image + 0x71 * 4) == 1u << 24 && cell(image + 11 * 4) == 0x3001, "a context's settings");
        check(set[base + 0xc4] == (c.kind == 4 ? 0x308u : 0x306u) && set[base + 0xd4] == (video ? 0xc000 : 0xc080) && set[base + 0x50] == 0x1000, "an engine's settings");
        check(set[0xe4f0] == 2 && set[0xe7cc] == 0x00049000 && set[0xe7c8] == (larger ? 0x00042000u : 0x04042000u) && set[0x14800] == 3 && set[0x14804] == 0, "the cores' settings");
        root = uint64_t(cell(image + 49 * 4)) << 32 | cell(image + 51 * 4);
        const uint32_t ring = cell(image + 9 * 4), tail = cell(image + 7 * 4);
        uint32_t &head = cell(image + 5 * 4);
        check(!(tail & 7) && tail < 16384, "the ring's tail");
        if (trouble == Hang) return;
        bool flushed = false, drained = false;
        while (head != tail) {
            const auto next = [&] { const uint32_t v = cell(ring + head); head = (head + 4) % 16384; return v; };
            const uint32_t w = next();
            if (w == 0 || w == 0x04000001) continue;
            if ((w & ~1u) == 0x02800100) continue; // parsing ahead
            if ((w & 0xff800000) == 0x13000000) {
                check(c.kind != 0 && c.kind != 4 && (w & 0x4003) == 0x4002, "a flush");
                const uint32_t at = next();
                check(at & 4 && next() == 0, "a flush's address");
                if (w & 1 << 18) flushed = true;
                else check(drained, "done before the job");
                cell(at & ~7u) = next();
            } else if ((w & 0xffff0000) == 0x7a000000) {
                check(c.kind != 3 && (w & 255) == 4, "a flush on a copy engine");
                const uint32_t flags = next(), at = next(), high = next();
                check(!high || !(flags & 1 << 24), "a flush's address");
                const uint32_t v = next();
                next();
                check(flags & 1 << 20 && (c.kind == 0 || !(flags & 0x120b3013u)), "a flush's flags");
                if (flags & 1 << 18) flushed = true;
                if ((flags & (1 << 14 | 1 << 21 | 1 << 24)) == 1 << 14) { // an address of the job's
                    uint32_t *fence = job(uint64_t(high) << 32 | at);
                    check(drained && fence, "a fence");
                    *fence = v;
                }
                if (flags & 1 << 24) check(drained && flags & 1 << 14, "done before the job"), cell(at) = v;
            } else if (w == 0x10400002) {
                const uint32_t at = next();
                check(next() == 0, "a number's address");
                cell(at) = next();
            } else if (w == 0x18800101) {
                const uint64_t low = next(), batch = uint64_t(next()) << 32 | low;
                check(flushed, "a job before the old addresses were dropped");
                check((c.kind != 0 && c.kind != 4) || wholeGroups.count(id), "threads can stop halfway for another context");
                check(c.kind != 0 || noDrawing.count(id), "a context with the drawing state of the one before it");
                if (!commands(batch, c)) return send({0x6000, id});
                drained = true, jobs++;
            } else if (w >> 23 == 0x22) { // MI_LOAD_REGISTER_IMM: a context's own settings
                const uint32_t pairs = ((w & 255) + 1) / 2;
                check((c.kind == 0 || c.kind == 4) && !(w & 1 << 19), "settings of a context that doesn't draw");
                for (uint32_t i = 0; i < pairs; i++) {
                    const uint32_t at = next(), v = next();
                    if ((at & 0xfff) == 0x580) { // CS_CHICKEN1
                        check(at == base + 0x580 && v == 0x60002, "where threads stop for another context");
                        wholeGroups[id] = true;
                        continue;
                    }
                    check(c.kind == 0, "settings of a context that doesn't draw");
                    check((at == 0x6208 || at == 0x83a8 || at == 0x6204 || at == 0x7300 || (!larger && (at == 0x5588 || at == 0x62a8 || at == 0x7010))) && v >> 16 == (v & 0xffff) && v, "a setting for drawing");
                }
            } else if (w >> 24 == 0x78) { // 3DSTATE: all zeros
                check(c.kind == 0, "drawing state on an engine that doesn't draw");
                for (uint32_t i = 0; i < (w & 255) + 1; i++) check(!next(), "drawing state at a context's start");
                if ((w >> 16 & 255) == 0x77) noDrawing[id] = true; // MESH_CONTROL
            } else {
                check(false, "a command in the ring");
            }
        }
    }
    template <size_t N> bool is(uint64_t code, const uint32_t (&file)[N]) {
        for (size_t i = 19; i < N; i++) {
            const uint32_t *v = job(code + (i - 19) * 4);
            if (!v || *v != file[i]) return false;
        }
        return true;
    }
    void launch(const uint32_t (&w)[40], uint64_t heap, uint64_t heapOfStates, uint32_t mocs, uint64_t scratch) {
        check(heap && (w[0] & ~(1u << 14)) == 0x72080026 && !w[1] && !w[2] && !w[3] && !w[13] && !w[14] && !w[18] && !w[20] && !w[21] && !w[22] && !w[23] && !w[25], "a launch");
        check(w[27] == mocs << 5 && (w[4] & 0xc206007f) == 0x82040000, "a launch's settings");
        const uint64_t code = heap + w[19], block = uint64_t(w[33]) << 32 | w[32];
        check(!(w[19] & 63) && !(block & 63), "a launch's addresses");
        uint32_t a[24];
        for (uint32_t i = 0; i < 24; i++) {
            const uint32_t *v = job(block + i * 4);
            check(v, "a launch's block isn't mapped");
            a[i] = *v;
        }
        const bool places = is(code, kPlaces), shared = is(code, kShared), loops = is(code, kSteps), count = is(code, kCount), priv = is(code, kPrivate), matrix = is(code, kMatrix), products = is(code, kProducts), speed = is(code, kSpeed), paint = is(code, kPaint), look = is(code, kLook), multiply = is(code, kMultiply), waits = is(code, kWaits);
        const bool vector = is(code, kVector), stream = is(code, kStreamq4) || is(code, kStreamq6) || is(code, kStreamq8);
        check(paint || look || places || shared || loops || count || priv || matrix || products || speed || multiply || vector || stream || waits || is(code, kNumbers), "a launch's code");
        const uint32_t full[] = {(w[6] & 1023) + 1, (w[6] >> 10 & 1023) + 1, (w[6] >> 20) + 1};
        check(full[0] == (places || paint || look ? 8u : loops || matrix || products ? 32u : multiply ? 1024u : waits ? 256u : 64u) && full[1] == (places ? 4u : paint || look ? 8u : 1u) && full[2] == (places ? 2u : 1u), "a launch's threadgroup size");
        uint32_t local[3];
        for (int d = 0; d < 3; d++) {
            const uint32_t left = a[4 + d] - w[10 + d] * full[d];
            check(w[7 + d] > w[10 + d] && w[10 + d] == a[8 + d] && a[d] == (a[4 + d] + full[d] - 1) / full[d] && w[7 + d] <= a[d], "a launch's threadgroups");
            local[d] = left < full[d] ? left : full[d];
            check(local[d] == full[d] ? left >= (w[7 + d] - w[10 + d]) * full[d] : w[7 + d] == w[10 + d] + 1, "a partial threadgroup");
        }
        check((w[0] >> 14 & 1) == (matrix || products || multiply), "a launch's matrix unit");
        check((priv || multiply) == !!scratch, "scratch memory");
        if (scratch) {
            const uint32_t want[16] = {0xc7fdc000, mocs << 25, 31u << 16 | 127, multiply ? 2047u : 8191u, 0, mocs == 3 ? 0x10000u : 0x20000u, 0, 0, 0, 0x50};
            for (uint32_t i = 0; i < 16; i++) {
                const uint32_t *v = job(scratch + i * 4);
                check(v && *v == want[i], "the scratch memory's description");
            }
        }
        const uint32_t threads = local[0] * local[1] * local[2];
        const bool partial = threads != full[0] * full[1] * full[2];
        check(a[11] == partial && (w[24] & 1023) == (threads + 31) / 32 && w[5] == (threads % 32 ? (1u << threads % 32) - 1 : ~0u), "a launch's threads");
        check((w[24] >> 16) == (shared ? 0x1001u : waits ? 0x1005u : multiply ? 0x1009u : 0u) && w[26] == (shared ? 1u : multiply || waits ? 4u : 0u), "a launch's threadgroup memory and barrier");
        check((w[4] >> 26 & 15) == (places ? 15u : paint || look ? 11u : 9u) && !(w[4] & 0x01f80000), "a launch's numbers of threads");
        const auto cell = [&](int slot, uint32_t i) -> uint32_t & {
            uint32_t *v = job((uint64_t(a[17 + slot * 4]) << 32 | a[16 + slot * 4]) + i * 4);
            check(i * 4 < a[18 + slot * 4] && v, "a shader wrote outside of its buffer");
            return *v;
        };
        const auto number = [](float f) { uint32_t v; memcpy(&v, &f, 4); return v; };
        const auto product = [&](uint32_t row, uint32_t column) { // of shaders.cpp's weights and numbers
            float sum = 0;
            for (uint32_t k = 0; k < 1024; k++) {
                const auto byte = [&](uint32_t n) { const uint32_t o = (2 << 20) + row * 576 + k / 256 * 144 + n; return cell(0, o / 4) >> (o % 4 * 8) & 255; };
                const uint32_t j = k % 256 / 32, low = j % 4, n = byte(16 + k % 256 / 64 * 32 + k % 32);
                const uint32_t s6 = j < 4 ? byte(4 + j) & 63 : (byte(8 + j) & 15) | byte(4 + low) >> 6 << 4, m6 = j < 4 ? byte(8 + j) & 63 : byte(8 + j) >> 4 | byte(8 + low) >> 6 << 4;
                float y;
                memcpy(&y, &cell(0, (3 << 18) + column * 1024 + k), 4);
                sum += float(int(s6 * (k % 64 < 32 ? n & 15 : n >> 4)) - int(m6)) / 64 * y;
            }
            return number(sum);
        };
        launches++;
        if (speed || products || multiply || stream) time += 50000;
        if (stream) return;
        for (uint32_t g2 = w[12]; g2 < w[9]; g2++) for (uint32_t g1 = w[11]; g1 < w[8]; g1++) for (uint32_t g0 = w[10]; g0 < w[7]; g0++)
            for (uint32_t t = 0; t < threads; t++) {
                if (trouble == LostThreads && t == 40) continue;
                const uint32_t g[] = {g0, g1, g2}, l[] = {t % local[0], t / local[0] % local[1], t / local[0] / local[1]};
                const uint32_t x = g[0] * full[0] + l[0], y = g[1] * full[1] + l[1], z = g[2] * full[2] + l[2];
                if (multiply) { // only the numbers that the test reads
                    const uint32_t row = g1 * 256 + t;
                    if (z || t >= 256) continue;
                    for (uint32_t column = g0 * 128; column < g0 * 128 + 128; column++) {
                        const uint32_t at = column * 1024 + row;
                        if (at % 997) continue;
                        cell(0, at) = product(row, column);
                    }
                } else if (vector) { // a SIMD-group has 4 rows
                    if (t % 32 < 4) cell(0, g0 * 8 + t / 32 * 4 + t % 32) = product(g0 * 8 + t / 32 * 4 + t % 32, 0);
                } else if (paint || look) {
                    const int entry = look ? 24 : 16; // behind the table's buffers
                    const uint32_t first = uint32_t(*job(block + entry * 4)), levels = *job(block + entry * 4 + 4);
                    const auto state = [&](uint32_t at, int i) { const uint32_t *v = job(heapOfStates + at + i * 4); check(v, "a state that isn't mapped"); return *v; };
                    const auto texel = [&](uint32_t at, uint32_t level, uint32_t tx, uint32_t ty) -> uint32_t & {
                        check(state(at, 0) >> 29 == 1 && (state(at, 1) >> 25 & 63) == mocs && (uint64_t(state(at, 9)) << 32 | state(at, 8)) == kTextureAddress, "a texture's state");
                        return *job(kTextureAddress + kTexture[level].offset + z * kTexture[level].layerBytes + ty * kTexture[level].pitch + tx * 4);
                    };
                    check(levels == 3 && first, "a texture's entry");
                    if (paint) {
                        texel(first + 64, 0, x, y) = x | y << 8 | z << 16 | 255u << 24;
                    } else {
                        const uint32_t sampler = *job(block + 32 * 4);
                        check(sampler % 32 == 0 && (state(sampler, 0) >> 14 & 63) == 9, "a sampler's filters");
                        const uint32_t left = texel(first, 0, x, y), right = texel(first, 0, std::min(x + 1, 63u), y), low = texel(first, 1, x / 2, y / 2);
                        const uint32_t n = ((z * 32 + y) * 64 + x) * 2;
                        cell(0, n) = ((left & 255) + (right & 255)) | (left >> 8 & 255) << 10 | (left >> 16 & 255) << 20 | 3u << 30;
                        cell(0, n + 1) = (low & 255) * 2 | (low >> 8 & 255) << 10 | (low >> 16 & 255) << 20 | 3u << 30;
                    }
                } else if (places) {
                    cell(0, (z * a[5] + y) * a[4] + x) = l[0] | l[1] << 5 | l[2] << 10 | g[0] << 15 | g[1] << 20 | g[2] << 25;
                } else if (shared) {
                    cell(0, x) = (g[0] * 64 + 63 - l[0]) * 5 + 1;
                } else if (waits) {
                    cell(0, x) = (g[0] * 256 + 255 - l[0]) * 5 + 1;
                } else if (loops) {
                    static const int32_t table[] = {3, 1415926, -5, 35897, 932384, -6264, 33832, 795};
                    uint32_t k = 0;
                    for (uint32_t n = x + 1; n != 1; k++) n = n % 2 ? 3 * n + 1 : n / 2;
                    cell(0, x) = k + uint32_t(table[x % 8]);
                } else if (count) {
                    cell(0, 0)++;
                    cell(0, x + 1) = number(float(x) * 0.5f + 1.25f);
                } else if (priv) {
                    uint32_t m[64];
                    for (uint32_t k = 0; k < 64; k++) m[k] = x * 31 + k;
                    for (uint32_t r = 0, k = x; r < 200; r++, k += 7) m[k % 64] += m[(k + 13) % 64] ^ r;
                    cell(0, x) = m[x % 64];
                } else if (matrix) {
                    for (uint32_t r = l[0] / 16; r < 8; r += 2) {
                        float sum = float(r);
                        for (uint32_t k = 0; k < 16; k++) sum += (float((r * 16 + k) % 7) - 3) * (float((k * 5 + l[0] % 16 * 3 + g[0]) % 11) - 5);
                        cell(0, g[0] * 128 + r * 16 + l[0] % 16) = number(sum);
                    }
                } else if (products) {
                    cell(0, x) = number(32769);
                } else if (speed) {
                    check(cell(1, 0) == number(1) && cell(1, 1) == number(1), "the speed test's numbers");
                    cell(0, x) = number(131100);
                } else {
                    cell(0, x) = x * 3 + 7;
                }
            }
    }
    bool commands(uint64_t at, const Context &c) {
        bool waited = true, mode = false;
        uint64_t heap = 0, states = 0;
        uint32_t cores = 0, mocs = 0, scratch = 0;
        for (;;) {
            const auto next = [&] { const uint32_t *v = job(at); check(v, "commands that aren't mapped"); at += 4; return *v; };
            const uint32_t w = next();
            if (w == 0x05000000) {
                check(waited, "the end doesn't wait for the shaders");
                check(job(at - 4 + (c.kind == 0 ? 4096 : 1024)), "nothing mapped where the engine reads ahead"); // a page fault on the real card
                return true;
            }
            if (w == 0x7a000a04) {
                check(c.kind != 3 && next() == 1u << 20 && !next() && !next() && !next() && !next(), "a wait");
                waited = true;
                continue;
            }
            if (w == 0x61050001) {
                check(waited && next() == 0x039f0000 && next() == 0xffff0040, "the compute mode");
                mode = true;
                continue;
            }
            if (w == 0x61010014) {
                uint32_t v[22] = {w};
                for (int i = 1; i < 22; i++) v[i] = next();
                mocs = v[3] >> 17 & 63;
                check((mocs == 3 && v[3] == (3u << 17 | 1u << 23)) || (mocs == 1 && v[3] == (1u << 17 | 2u << 23)), "the memory's cache settings");
                for (const int i : {1, 8, 19}) check(v[i] == (mocs << 5 | 1) && !v[i + 1], "a base address");
                for (const int i : {12, 13, 14, 15}) check(v[i] == 0xfffff001, "a base address' size");
                check((v[10] & 4095) == (mocs << 5 | 1) && v[18] == ~0u && !v[21] && v[4] == v[16] && v[5] == v[17] && v[4] == v[6] && v[5] == v[7] && (v[4] & 4095) == (mocs << 5 | 1), "the shaders' base address");
                states = uint64_t(v[5]) << 32 | (v[4] & ~4095u);
                heap = uint64_t(v[11]) << 32 | (v[10] & ~4095u);
                continue;
            }
            if (w == 0x72000004) {
                const uint32_t v[] = {next(), next(), next(), next(), next()};
                scratch = v[0] >> 10 << 6;
                check(!(v[0] & 1023) && !v[1] && !v[3] && !v[4] && v[2] == ((larger ? 2048u : 1280u) << 16 | 0x8000), "the number of threads");
                cores = v[2] >> 16;
                continue;
            }
            if ((w & 0xffff0000) == 0x72080000) {
                check(c.kind != 3 && mode && cores, "a launch before the setup");
                uint32_t v[40] = {w};
                for (int i = 1; i < 40; i++) v[i] = next();
                launch(v, heap, states, mocs, scratch ? states + scratch : 0);
                waited = false;
                continue;
            }
            if (w == 0x10000002) {
                const uint64_t low = next(), to = uint64_t(next()) << 32 | low;
                const uint32_t v = next();
                uint32_t *cell = trouble == NotMapped ? nullptr : job(to);
                if (!cell) return false;
                *cell = trouble == WrongNumber ? ~v : v;
            } else if (w == 0x17000003) {
                const uint64_t low = next(), to = uint64_t(next()) << 32 | low, from = next();
                uint32_t *d = job(to), *s = job(uint64_t(next()) << 32 | from);
                check(d && s, "a copy's memory");
                *d = *s;
            } else if (w == 0x13000002) { // MI_FLUSH_DW between two copies
                check(c.kind == 3 && !next() && !next() && !next(), "a flush");
            } else if (w == 0x50800008) {
                check(c.kind == 3, "a copy on another engine");
                const uint32_t d1 = next(), d2 = next(), d3 = next();
                const uint64_t tl = next(), to = uint64_t(next()) << 32 | tl;
                const uint32_t d6 = next(), d7 = next();
                const uint64_t fl = next(), from = uint64_t(next()) << 32 | fl;
                check((d1 & 0x3fff0000) == 0x03300000 && !d2 && !d6 && (d7 & ~0xffffu) == 0x00300000, "a copy");
                check((d3 & 0xffff) * 4 <= std::min(d1 & 0xffff, d7 & 0xffff), "a copy's rows are longer than they are apart");
                for (uint64_t i = 0; i < (d3 >> 16); i++)
                    for (uint64_t x = 0; x < (d3 & 0xffff) * 4; x += 4) {
                        const uint32_t *a = job(from + i * (d7 & 0xffff) + x);
                        uint32_t *b = job(to + i * (d1 & 0xffff) + x);
                        if (!a || !b) return false;
                        *b = *a;
                    }
                copies++;
            } else {
                check(false, "a command of a job");
            }
        }
    }
};

// The video part as the card shows it: in front of a WorkCard, which knows the registers by their usual numbers
struct VideoCard final : Bus {
    explicit VideoCard(WorkCard &part) : part_(part) { part.video = true; }
    static uint32_t at(uint32_t r) {
        if (r >= 0x380000 && r < 0x3c0000) return r - 0x380000;
        if (r >= 0x190310 && r < 0x190320) return r - 0x190310 + 0x190240;
        if (r == 0x190304) return 0x1901f0;
        if (r == 0x138020) return 0x138000;
        check(r == 0x1901f8 || r == 0x13816c || (r >= 0x1c0000 && r < 0x200000), "a register that isn't the video part's");
        return r;
    }
    uint32_t rd32(uint32_t r) override { return part_.rd32(at(r)); }
    void wr32(uint32_t r, uint32_t v) override { part_.wr32(at(r), v); }
    void wr64(uint32_t r, uint64_t v) override { part_.wr64(r, v); }
    uint32_t vram32(uint64_t a) override { return part_.vram32(a); }
    void set_vram32(uint64_t a, uint32_t v) override { part_.set_vram32(a, v); }
    uint64_t now_us() override { return part_.now_us(); }
    void delay_us(uint32_t us) override { part_.delay_us(us); }

private:
    WorkCard &part_;
};
static void video_tests(const std::vector<uint8_t> &file) {
    WorkCard card(file);
    card.enlarge();
    const Identity id = identify(card);
    const Details d = details(card, id);
    VideoCard whole(card);
    VideoBus part(whole);
    Guc guc(part, id, d, file, 0xe20b, 0, Guc::Mode::Video);
    for (int i = 1; i <= 2; i++) {
        guc.start();
        check(guc.engines().size() == 3 && first_jobs(guc).size() == 3 && card.jobs == i * 60, "the video engines' jobs");
        const Clocks clocks(guc);
        check(clocks.lowest < clocks.highest, "the video part's clocks");
        guc.stop();
    }
}

static void work_tests(const std::vector<uint8_t> &file) {
    for (const bool larger : {false, true}) {
        WorkCard card(file);
        if (larger) card.enlarge();
        const Identity id = identify(card);
        const Details d = details(card, id);
        {
            Guc guc(card, id, d, file, 0xe20b, 0, Guc::Mode::Work);
            for (int i = 1; i <= 2; i++) {
                const int before = card.jobs;
                guc.start();
                check(guc.engines().size() == 7, "the engines");
                check(first_jobs(guc).size() == 7 && card.contexts.empty(), "the first jobs");
                check(card.jobs - before == 142 && card.copies == i * 2, "the number of jobs");
                const Clocks clocks(guc);
                check(clocks.highest == 2850 && clocks.lowest == 1200 && Clocks::now(card) == 2800, "the clocks");
                check(card.clocks[7] == 2850 && card.clocks[26] == 1 && card.clocks.size() == 4 && card.clocks[6] == 1200 && card.clocks[28] == 1, "the clocks' settings");
                const int launches = card.launches;
                check(first_shaders(guc, d).size() == 10 && card.contexts.empty() && card.launches - launches >= 200, "the first shaders");
            }
            Space space(guc); // large pages, and mistakes
            space.map(4 << 20, 4ull << 30, 4 << 20, Space::kCached);
            refuses("mapped already", [&] { space.map(5 << 20, 5ull << 30, 4096); });
            refuses("mapped already", [&] { space.map(6 << 20, 6ull << 30, 2 << 20); });
            refuses("can't map", [&] { space.map(1ull << 48, 0, 4096); });
            const uint32_t batch = guc.take(8192);
            guc.set_word(batch, 0x05000000);
            space.map(0x1000, Guc::kVram + batch, 8192);
            {
                Queue queue(guc, guc.engines()[1], 9, space); // many jobs: both rings go around
                for (int i = 0; i < 600; i++) {
                    queue.submit(0x1000);
                    if (i % 60 == 59) queue.wait(1000);
                }
                queue.wait(1000);
            }
            check(card.wraps > 0 && card.contexts.empty(), "the queue didn't go around");
            const int before = card.jobs;
            test_shared(guc, d);
            check(card.jobs - before == 701, "the kernel's jobs");
            { // a job that doesn't end: nobody tells the GuC about it
                Shared shared(guc, d);
                const Shared::Handoff h = shared.handoff();
                check(shared.watch(0).empty(), "a slow job, without any");
                const uint32_t at = guc.take(8192);
                const uint64_t address = Shared::kAddress + Guc::kVram + at;
                const auto put = [&](uint32_t i, std::initializer_list<uint32_t> w) { for (const uint32_t v : w) guc.set_word(at + i++ * 4, v); };
                put(0, {0x61010014});
                put(10, {uint32_t(address) + 4096, uint32_t(address >> 32)});
                put(22, {0x7a000a04, 1u << 20});
                put(28, {0x72080026});
                put(28 + 7, {5, 6, 7});
                put(28 + 19, {64});
                put(28 + 32, {uint32_t(address) + 2048, uint32_t(address >> 32)});
                put(68, {0x05000000});
                put(512 + 12, {uint32_t(address) + 4096 + 64 + 4, uint32_t(address >> 32)});
                put(1024 + 16, {0x61626364}); // "dcba"
                uint32_t job[WF_XE_JOB_DWORDS] = {};
                check(shared.engine().kind == 4, "the programs' jobs on the engine that draws");
                wf_xe_job(job, 1, 0, address, 0, h[5] + h[3] + 64, 1); // kTurnFence in kernel/windfall_accel.cpp
                for (uint32_t i = 0; i < WF_XE_JOB_DWORDS; i++) card.set_vram32(h[0] + (h[2] + i) * 4, job[i]);
                for (const uint32_t r : {0x74, 0x5c, 0x68, 0x6c, 0x580, 0x234, 0x238}) card.regs[shared.engine().base + r] = 0;
                card.regs[0x7100] = 0;
                const std::string slow = shared.watch(0);
                char hash[16];
                uint32_t v = 0x811c9dc5;
                for (const char c : {'d', 'c', 'b', 'a'}) v = (v ^ uint8_t(c)) * 0x01000193;
                snprintf(hash, sizeof hash, "%08x", v);
                check(slow.find("job 1 takes long") == 0 && slow.find(std::string("(4 bytes, ") + hash + ") to 5,6,7") != slow.npos, slow.c_str());
                check(shared.watch(0).empty(), "a slow job twice");
                shared.returned();
            }
            test_contexts(guc, d, facts(guc, id, d, parse_guc(file), 0xe20b));
            test_copier(guc, Shared::kClients);
            { // from the machine's memory, which moves
                Copier copier(guc, 3, Shared::kClients, 2 << 20);
                uint32_t others = 0;
                copier.through([&](uint32_t id) { others += id, guc.tell({0x1000, id}); });
                for (uint32_t k = 0; k < 8; k++) {
                    for (uint32_t i = 0; i < 1024; i++) card.host[k * 1024 + 16 + i] = (k + 1) * 1000 + i;
                    const uint64_t from = copier.host(windfall::displays::Copier::Host::Picture, WorkCard::kHostAddress + k * 4096 + 64, 4096);
                    check(from && from == copier.host(windfall::displays::Copier::Host::Picture, WorkCard::kHostAddress + k * 4096 + 64, 4096), "a picture's place");
                    copier.rows(from, 4096, copier.vram(Shared::kClients + k * 4096), 4096, 4096, 1);
                    copier.start();
                    while (!copier.done()) card.delay_us(1);
                    check(card.vram32(Shared::kClients + k * 4096 + 400) == (k + 1) * 1000 + 100, "a picture from the machine's memory");
                }
                check(others == 24 && !copier.host(windfall::displays::Copier::Host::Pointer, WorkCard::kHostAddress, 3 << 20), "the kernel's part");
                copier.through({});
            }
            {
                const Shared shared(guc, d, {WorkCard::kHostAddress, (2 << 20) + 4096, card.host});
                check(card.job(WorkCard::kHostAddress + 64) == &card.host[16] && !card.job(WorkCard::kHostAddress + (4 << 20)), "the host's window");
            }
            {
                uint32_t other[32];
                card.host[0] = 0;
                refuses("from the host's memory", [&] { const Shared shared(guc, d, {WorkCard::kHostAddress, 4096, other}); });
            }
            guc.stop();
            check(!card.running && card.ggtt.empty() && card.resets >= 3, "the stop");
            refuses("aren't open", [&] { guc.tell({0x1000, 1}); });
        }
        check(!card.awake && !card.render && !card.locked, "the card was left in use");
    }
    const struct {
        WorkCard::Trouble trouble;
        const char *text;
    } faults[] = {{WorkCard::Hang, "job 1 of 1 isn't done"}, {WorkCard::NotMapped, "isn't mapped (0x6000, 1). Started 1, done 0 of 1. render engine"}, {WorkCard::Refusal, "refuses a message: error 0x30, hint 0x7"},
                  {WorkCard::WrongNumber, "render engine wrote"}, {WorkCard::LostEvent, "doesn't send 0x1002"}, {WorkCard::StuckFullReset, "graphics part doesn't end"}, {WorkCard::LostThreads, "one threadgroup on the render engine, uncached: word 40 is 0xdeadbeef instead of 0x0000007f (never written), 1 of 64 wrong"}, {WorkCard::NoClocks, "doesn't control the clocks (state 5)"}};
    for (const auto &f : faults) {
        WorkCard card(file, f.trouble);
        const Identity id = identify(card);
        const Details d = details(card, id);
        refuses(f.text, [&] {
            Guc guc(card, id, d, file, 0xe20b, 0, Guc::Mode::Work);
            guc.start();
            first_jobs(guc);
            const Clocks clocks(guc);
            first_shaders(guc, d);
        });
        check(!card.awake && !card.render && !card.locked && !card.running, "left in use after an error");
    }
}

void display_tests(); // display_sim.cpp

int main(int argc, char **argv) {
    check(is_battlemage(0xe20b) && !strcmp(model(0xe20b), "Arc B580") && !is_battlemage(0x56a1), "PCI IDs");
    {
        Card card;
        const Identity id = identify(card);
        check(card.writes == 0, "identify wrote to the card");
        check(id.known && id.graphics == 2001 && id.media == 1301 && id.graphicsStep == 4, "versions");
        check(!id.bootFailed && id.vramReady && id.vramTemperature == 46, "state");
        const Details d = details(card, id);
        check(!card.awake && !card.locked, "the card was left awake or locked");
        check(d.vram == 12ull << 30 && d.ggtt == (12ull << 30) - (64ull << 20) && d.usable == d.ggtt - (24ull << 20), "VRAM");
        check(d.geometryCores == 20 && d.computeCores == 20 && d.unitsPerCore == 8 && d.l3Nodes == 6 && d.gucInReset, "fuses");
        check((d.packageTemperature & 0xff) == 41, "temperature");
    }
    for (const uint32_t nodes : {5u, 4u}) { // a share that isn't a whole number of 64 bytes
        Card card;
        card.regs[0x9118] = ((1u << nodes) - 1) << 16;
        card.layout((12ull << 30) - (64ull << 20), nodes);
        check(details(card, identify(card)).usable == (12ull << 30) - (88ull << 20), "VRAM with fewer L3 nodes");
    }
    {
        Card card;
        card.regs[0xd8c] = ~0u;
        refuses("all ones", [&] { identify(card); });
    }
    {
        Card card;
        card.regs[0xd8c] = 12u << 22 | 55u << 14; // Alchemist
        refuses("12.55", [&] { details(card, identify(card)); });
        check(card.writes == 0, "another card was written to");
    }
    for (const uint32_t status : {4u, 7u}) {
        Card card;
        card.regs[0x138320] = status << 1;
        refuses("failed start", [&] { details(card, identify(card)); });
        check(card.writes == 0, "a card that didn't start was written to");
    }
    {
        Card card;
        card.regs[0x101010] = 0;
        refuses("hasn't started the VRAM", [&] { details(card, identify(card)); });
        check(card.writes == 0, "a card without VRAM was written to");
    }
    {
        Card card;
        card.sleepy = true;
        refuses("doesn't wake up", [&] { details(card, identify(card)); });
    }
    {
        Card card;
        card.taken = true;
        refuses("semaphore isn't free", [&] { details(card, identify(card)); });
        check(!card.awake, "left awake without the semaphore");
    }
    {
        Card card;
        card.regs[0x8800] += 1 << 20;
        refuses("makes no sense", [&] { details(card, identify(card)); });
        check(!card.awake && !card.locked, "left awake after an error");
    }
    const auto file = guc_file(70 << 16 | 83 << 8);
    const GucFile g = parse_guc(file);
    check(g.major == 70 && g.minor == 83 && g.submitMajor == 1 && g.submitMinor == 46, "GuC version");
    check(g.codeAt == 128 && g.codeSize == 40000 && g.keyAt == 40128 && g.keySize == 384 && g.privateSize == 9 << 20, "GuC file");
    refuses("needs 70.49.4", [] { parse_guc(guc_file(70 << 16 | 36 << 8)); });
    refuses("cut short", [&] { parse_guc({file.begin(), file.end() - 4}); });
    refuses("only 100 bytes", [&] { parse_guc({file.begin(), file.begin() + 100}); });
    refuses("isn't a GuC file", [] { parse_guc(std::vector<uint8_t>(4096)); });
    guc_tests(file);
    work_tests(file);
    display_tests();
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        check(f, "could not open the GuC file");
        std::vector<uint8_t> b(4 << 20);
        b.resize(fread(b.data(), 1, b.size(), f));
        fclose(f);
        const GucFile real = parse_guc(b);
        guc_tests(b);
        work_tests(b);
    video_tests(b);
        printf("%s: GuC %u.%u.%u\n", argv[1], real.major, real.minor, real.patch);
    }
    printf("PASS: simulated B580\n");
}
