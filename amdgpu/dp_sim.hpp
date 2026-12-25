// SPDX-License-Identifier: MIT
#pragma once
// A DisplayPort monitor, or an active adapter, on a simulated card's AUX channel, for gfx10_sim.cpp and gfx11_sim.cpp. It
// receives a link only if the card's registers, the display firmware's commands and what the monitor was told agree.
#include <cstdint>
#include <cstdio>
#include <vector>

struct DpMonitor {
    bool plugged = false;
    std::vector<uint8_t> edid;
    std::vector<uint8_t> dpcd = std::vector<uint8_t>(0x3100);
    unsigned goodLanes = 4, goodRate = 0x14; // what its cable carries
    unsigned deaf = 0; // it misses this many attempts, and hears the next only after a sleep
    unsigned problems = 0;

    // The card's side, which the simulator keeps up to date
    bool on = false;
    uint8_t rate = 0, lanes = 0, drive = 0, pattern = 0; // pattern 0: no training
    bool fed = false;                                    // the back end has a front end, and sends DisplayPort

    explicit DpMonitor(std::vector<uint8_t> e = {}) : edid(std::move(e)) {
        const uint8_t caps[] = {0x14, 0x14, 0xc4, 0x81, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1}; // 1.4, 4 lanes at 5.4, pattern 4
        for (unsigned i = 0; i < sizeof caps; ++i) dpcd[i] = caps[i];
        dpcd[0x200] = 1;
    }
    void bad(const char *what, uint32_t v) { ++problems, printf("SIM: DisplayPort: %s (0x%x)\n", what, v); }

    // One AUX transaction: the request as sent, the reply with its code in the first byte.
    std::vector<uint8_t> answer(const std::vector<uint8_t> &q) {
        if (!plugged || q.size() < 3) return {};
        if (++requests % 5 == 0) return {uint8_t(q[0] >> 7 ? 0x20 : 0x80)}; // later
        const uint32_t at = uint32_t(q[0] & 0xf) << 16 | q[1] << 8 | q[2], count = q.size() > 3 ? q[3] + 1u : 0;
        const uint8_t command = q[0] & 0xf0;
        if (count > 16 || (!(command & 0x10) && q.size() != (count ? 4 : 3) + count)) bad("odd request", command);
        std::vector<uint8_t> r{0};
        if (command == 0x90) {
            if (at + count > dpcd.size()) return {0x10};
            train();
            const uint32_t some = requests % 7 == 0 && count > 8 ? 8 : count; // a short answer
            r.insert(r.end(), dpcd.begin() + at, dpcd.begin() + at + some);
        } else if (command == 0x80) {
            for (uint32_t i = 0; i < count; ++i) {
                if (at + i < 0x100) bad("a write to what the monitor can", at);
                if (at + i < dpcd.size()) dpcd[at + i] = q[4 + i];
            }
            if (at <= 0x101 && at + count > 0x100) clock = symbols = false;
            if (at == 0x600 && count) {
                if (dpcd[0x600] == 2) asleep = true;
                else if (dpcd[0x600] == 1 && asleep) asleep = false, deaf -= deaf > 0;
            }
            train();
        } else if ((command & 0xb0) == 0 || (command & 0xb0) == 0x10) { // I2C over AUX
            if (at != 0x50 || edid.empty()) return {0x40};
            if (command & 0x10) for (uint32_t i = 0; i < count; ++i) r.push_back(edid[from++ % edid.size()]);
            else if (count) from = q[4];
        } else bad("unknown request", command);
        return r;
    }
    void train() {
        const uint8_t set = dpcd[0x101] & 0x1f, told = dpcd[0x102] & 0xf, swing = drive & 3, pre = drive >> 3 & 3;
        const bool carried = on && fed && rate == dpcd[0x100] && lanes == set && lanes <= goodLanes && rate <= goodRate &&
                             !deaf && !asleep;
        if (!carried) clock = symbols = false;
        else if (told && (told == 7 ? 4 : told) != pattern) bad("the card sends another pattern than it told", told << 4 | pattern);
        else if (told) {
            if ((told == 7) == !!(dpcd[0x102] & 0x20)) bad("scrambling is wrong for the pattern", dpcd[0x102]);
            for (unsigned i = 0; i < lanes; ++i)
                if (dpcd[0x103 + i] != (drive & 0x3f)) bad("the drive is not what the monitor was told", dpcd[0x103 + i]);
            if (told == 1) clock = swing >= 1, symbols = false;
            else symbols = clock && pre >= 1;
        } else if (pattern) symbols = false;
        for (unsigned i = 0; i < 4; ++i) {
            const uint8_t v = i < set ? uint8_t(clock | (symbols ? 6 : 0)) : 0;
            uint8_t &b = dpcd[0x202 + i / 2];
            b = uint8_t(i % 2 ? (b & 0x0f) | v << 4 : v);
        }
        dpcd[0x204] = symbols;
        dpcd[0x206] = dpcd[0x207] = 0x55; // swing 1, pre-emphasis 1
    }
    bool receives() { return train(), symbols && !dpcd[0x102]; }
    void forget() { dpcd[0x100] = dpcd[0x101] = dpcd[0x102] = 0, clock = symbols = false; }

    // The AUX block's registers, `r` counted from its AUX_CONTROL (the order is the same on DCN 3.0 and 3.2).
    struct Block { uint32_t control, softwareControl, arbitration, interrupt, status, data; };
    template <class Regs> void write(const Block &b, Regs &reg, uint32_t r, uint32_t v) {
        if (r == b.control) reg[r] = (v & ~0x20u) | (v & 0x10) << 1; // RESET_DONE
        if (r == b.arbitration) reg[r] = v & 1u << 17 ? 0 : v & 1u << 16 ? v | 4 : v;
        if (r == b.interrupt && v & 2) reg[b.status] = 0;
        if (r == b.data) {
            if (v >> 31) at = v >> 16 & 0x1f;
            if (v & 1) return;
            buffer.resize(32), buffer[at++ % 32] = uint8_t(v >> 8);
        }
        if (r == b.softwareControl && v & 1) {
            if (!(reg[b.control] & 1) || (reg[b.arbitration] >> 2 & 3) != 1) bad("the AUX channel is not the driver's", reg[b.control]);
            const uint32_t size = v >> 16 & 0x1f;
            if (size != at) bad("the request has another length", size << 16 | at);
            buffer.resize(size);
            buffer = answer(buffer), at = 0;
            reg[b.status] = buffer.empty() ? 0x81 : uint32_t(buffer.size()) << 24 | 1;
        }
    }
    uint32_t readData() { return at < buffer.size() ? uint32_t(buffer[at++]) << 8 : 0; }

private:
    unsigned requests = 0;
    uint32_t from = 0, at = 0;
    bool clock = false, symbols = false, asleep = false;
    std::vector<uint8_t> buffer;
};
