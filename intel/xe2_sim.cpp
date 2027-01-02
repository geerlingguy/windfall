// SPDX-License-Identifier: MIT
// Runs xe2.cpp against a simulated Arc B580 and made-up GuC files. Offsets are written out here again. The card answers the
// graphics part's registers only while it's awake, and takes writes only where the tool may write. It can't tell whether a
// real card agrees: the fuses and the VRAM's layout are made up.
// Usage: xe2_sim [GUC.bin]
#include "xe2.hpp"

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

struct Card final : Bus {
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
    uint64_t now_us() override { return time += 1; }
    void delay_us(uint32_t us) override { time += us; }
};

static std::vector<uint8_t> guc_file(uint32_t release) {
    constexpr uint32_t code = 1000, key = 96, modulus = 96, exponent = 1;
    std::vector<uint32_t> w(32 + code + key);
    w[0] = 6, w[1] = 32 + key + modulus + exponent, w[4] = 0x8086, w[6] = w[1] + code;
    w[7] = key, w[8] = modulus, w[9] = exponent, w[16] = release, w[17] = 1 << 16 | 46 << 8, w[30] = 9 << 20;
    std::vector<uint8_t> b(w.size() * 4);
    memcpy(b.data(), w.data(), b.size());
    return b;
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
    check(g.codeAt == 128 && g.codeSize == 4000 && g.keyAt == 4128 && g.keySize == 384 && g.privateSize == 9 << 20, "GuC file");
    refuses("needs 70.49.4", [] { parse_guc(guc_file(70 << 16 | 36 << 8)); });
    refuses("cut short", [&] { parse_guc({file.begin(), file.end() - 4}); });
    refuses("only 100 bytes", [&] { parse_guc({file.begin(), file.begin() + 100}); });
    refuses("isn't a GuC file", [] { parse_guc(std::vector<uint8_t>(4096)); });
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        check(f, "could not open the GuC file");
        std::vector<uint8_t> b(4 << 20);
        b.resize(fread(b.data(), 1, b.size(), f));
        fclose(f);
        const GucFile real = parse_guc(b);
        printf("%s: GuC %u.%u.%u\n", argv[1], real.major, real.minor, real.patch);
    }
    printf("PASS: simulated B580\n");
}
