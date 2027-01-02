// SPDX-License-Identifier: MIT
// Runs xe2.cpp and guc.cpp against a simulated Arc B580 and made-up GuC files. Offsets are written out here again. The card
// answers the graphics part's registers only while it's awake, and takes writes only where the tool may write. Its GuC reads
// everything through the GGTT and checks what it's given. It can't tell whether a real card agrees: the fuses, the VRAM's
// layout and how the GuC behaves are made up.
// Usage: xe2_sim [GUC.bin]
#include "guc.hpp"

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
        {0x9118, 0x003f00f0}, {0x9134, 0xff}, {0xc000, 1},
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

struct GucCard final : Card {
    enum Fault { None, BadSignature, Silent, Exception, StuckReset, StuckCopy, NotInReset, WopcmFixed, Refuses, Mute, EmptyTable, BadVram, LaterAnswer };
    Fault fault = None;
    std::vector<uint8_t> file;
    std::vector<uint32_t> vram = std::vector<uint32_t>(32 << 18); // 32 MiB from 64 MiB on
    std::map<uint32_t, uint64_t> ggtt; // by page
    std::map<uint32_t, uint32_t> set;  // steered and GuC registers that were written
    std::vector<uint32_t> table{1, 1, 5, 2, 1, 20, 70, 2, 7, 8};
    bool larger = false; // graphics 20.02, 32 GiB
    bool flushed = false, running = false, copied = false;
    int starts = 0, polls = 0, busy = 0, unflushed = 0;
    explicit GucCard(const std::vector<uint8_t> &f, Fault x = None) : fault(x), file(f) {
        if (x == WopcmFixed) regs[0xc050] = 0x100000 | 1, regs[0xc340] = 0x4000 | 1;
        else regs[0xc050] = regs[0xc340] = 0;
        regs[0x138000] = 171; // 2850 MHz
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
        check(at >= 64ull << 20 && at < 96ull << 20 && !(at & 3), "a VRAM address");
        return vram[(at - (64ull << 20)) / 4];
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
            check(locked && steered, "a steered register was written without the selector");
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
    void set_vram32(uint64_t at, uint32_t v) override {
        check(!running, "the VRAM was changed under a running GuC");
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
        check(set[0xc180] == 0 && set[0xc188] == 0 && set[0xc18c] == 0 && set[0xc190] == 64 && set[0xc198] == 0xe20b0000, "parameters");
        const uint32_t log = set[0xc184];
        check((log & 0xfff) == (7 | 3 << 4 | 15 << 6), "the log's sizes");
        for (uint32_t at = 0; at < 4096 + (16 << 10) + (64 << 10) + (1 << 20); at += 4096) check(guc32((log & ~0xfffu) + at) == 0, "the log");
        const uint32_t ads = set[0xc194] >> 1 << 12;
        const uint32_t policies = guc32(ads + 4100), system = guc32(ads + 4104), own = guc32(ads + 4244);
        check(policies == ads + 4572 && guc32(policies + 64) == 500000 && guc32(policies + 68) == 1 && guc32(policies + 72) == 15, "policies");
        check(system == ads + 4668 && guc32(system) == 0x20202020 && guc32(system + 508) == 0x20202020 && guc32(system + 512) == 0, "engines");
        check(!(own & 0xfff), "the GuC's own memory isn't aligned");
        for (uint32_t at = 0; at < file32(120); at += 4096) check(guc32(own + at) == 0, "the GuC's own memory");
        check(own >= ads + 21820 && own + file32(120) <= (log & ~0xfffu), "the GuC's tables overlap");
        set[0xc314] = fault == StuckCopy ? 1 : 0;
        running = true, starts++;
    }
    void answer() {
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

int main(int argc, char **argv) {
    check(is_battlemage(0xe20b) && !strcmp(model(0xe20b), "Arc B580") && !is_battlemage(0x56a1), "PCI IDs");
    {
        Card card;
        const Identity id = identify(card);
        check(card.writes == 0, "identify wrote to the card");
        check(id.known && id.graphics == 2001 && id.media == 1301 && id.graphicsStep == 4, "versions");
        check(!id.bootFailed && id.vramReady && id.packageTemperature == 41 && id.vramTemperature == 46, "state");
        const Details d = details(card, id);
        check(!card.awake && !card.locked, "the card was left awake or locked");
        check(d.vram == 12ull << 30 && d.ggtt == (12ull << 30) - (64ull << 20) && d.usable == d.ggtt - (24ull << 20), "VRAM");
        check(d.geometryCores == 20 && d.computeCores == 20 && d.unitsPerCore == 8 && d.l3Nodes == 6 && d.gucInReset, "fuses");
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
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        check(f, "could not open the GuC file");
        std::vector<uint8_t> b(4 << 20);
        b.resize(fread(b.data(), 1, b.size(), f));
        fclose(f);
        const GucFile real = parse_guc(b);
        guc_tests(b);
        printf("%s: GuC %u.%u.%u\n", argv[1], real.major, real.minor, real.patch);
    }
    printf("PASS: simulated B580\n");
}
