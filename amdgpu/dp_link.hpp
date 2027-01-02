// SPDX-License-Identifier: MIT
#pragma once
// DisplayPort, as far as it is the same on every card: the monitor's registers (DPCD) and EDID over the AUX channel, active
// adapters, and link training. The card sends the requests and the patterns through the callbacks below.
// After Linux v6.18 (MIT): drm_dp_helper.c, link_dp_training.c, link_dp_training_8b_10b.c, link_detection.c.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>

namespace windfall {

// One request on the AUX channel, up to 16 bytes. `code`: the reply's upper four bits, 0 if it was taken.
struct DpReply {
    bool answered = false;
    uint8_t code = 0;
    uint32_t bytes = 0; // read
};
struct DpChannel {
    std::function<DpReply(uint8_t command, uint32_t address, uint8_t *data, uint32_t length)> send;
    std::function<void(uint32_t us)> wait;
};
constexpr uint8_t kDpI2cWrite = 0x00, kDpI2cRead = 0x10, kDpI2cMore = 0x40, kDpWrite = 0x80, kDpRead = 0x90;

// Repeats a request until the monitor takes it. It may ask for time (a slow EDID, an adapter that asks its own monitor),
// and one that sleeps misses the first requests.
inline bool dp_request(const DpChannel &c, uint8_t command, uint32_t address, uint8_t *data, uint32_t length) {
    const bool reads = command & 0x10;
    for (unsigned lost = 0, later = 0; lost < 8 && later < 100;) {
        const DpReply r = c.send(command, address, data, length);
        if (!r.answered) ++lost, c.wait(1000);
        else if (r.code & 0xa) ++later, c.wait(500);  // DEFER, or I2C DEFER
        else if (r.code) return false;                // NACK, or I2C NACK
        else if (!reads || r.bytes == length) return true;
        else if (!r.bytes) ++later, c.wait(500);
        else data += r.bytes, address += command >= kDpWrite ? r.bytes : 0, length -= r.bytes; // the rest
    }
    return false;
}
inline bool dp_read(const DpChannel &c, uint32_t address, uint8_t *out, uint32_t bytes) {
    for (uint32_t n; bytes; address += n, out += n, bytes -= n)
        if (n = std::min(bytes, 16u); !dp_request(c, kDpRead, address, out, n)) return false;
    return true;
}
inline bool dp_write(const DpChannel &c, uint32_t address, const uint8_t *in, uint32_t bytes) {
    uint8_t copy[16];
    if (bytes > sizeof copy) return false;
    std::copy(in, in + bytes, copy);
    return dp_request(c, kDpWrite, address, copy, bytes);
}
inline bool dp_write(const DpChannel &c, uint32_t address, uint8_t value) { return dp_write(c, address, &value, 1); }

// The EDID's 128 byte blocks (I2C device 0x50, one transaction with a repeated start).
inline bool dp_read_edid(const DpChannel &c, uint32_t block, uint8_t *out) {
    uint8_t from = uint8_t(block * 128);
    bool ok = dp_request(c, kDpI2cWrite | kDpI2cMore, 0x50, &from, 1);
    for (uint32_t at = 0; ok && at < 128; at += 16)
        ok = dp_request(c, at < 112 ? kDpI2cRead | kDpI2cMore : kDpI2cRead, 0x50, out + at, 16);
    if (!ok) c.send(kDpI2cWrite, 0x50, nullptr, 0); // an empty request: STOP
    return ok;
}

struct DpSink {
    uint8_t revision = 0;            // 0x12 is DisplayPort 1.2
    uint8_t rate = 0, lanes = 0;     // the fastest link: `rate` in steps of 0.27 Gbit/s a lane
    uint8_t pattern = 2;             // the training pattern for the second phase
    bool spread = false;
    bool enhanced = false;           // it wants enhanced framing
    uint32_t clockUs = 100, settleUs = 400; // before a look at the link in the first phase, and in the second
    bool adapter = false;            // an active one, to HDMI, DVI or VGA
    bool monitor = true;             // there is one behind the adapter
    bool hdmi = false;               // the adapter can send HDMI, not only DVI
    uint32_t adapterClock = 0;       // the most it can send, in kHz; 0: it sets no limit
};
constexpr uint8_t kDpRates[] = {0x06, 0x0a, 0x14}; // 1.62, 2.7 and 5.4 Gbit/s. 8.1 is left out: nothing here needs it

// The pixel clock a link carries at 24 bits, less the spread: 8 of 10 bits are data.
constexpr uint32_t dp_capacity(uint8_t rate, uint8_t lanes) { return uint32_t(rate * 27000ull * lanes * 8 / 24 * 994 / 1000); }

inline bool dp_read_sink(const DpChannel &c, DpSink &s) {
    uint8_t d[16];
    s = {};
    if (!dp_read(c, 0x000, d, sizeof d)) return false;
    if (d[14] & 0x80) dp_read(c, 0x2200, d, sizeof d); // newer monitors tell all they can only here
    s.revision = d[0], s.lanes = d[2] & 0x1f;
    for (const uint8_t r : kDpRates)
        if (r <= d[1]) s.rate = r;
    if (s.revision < 0x10 || !s.rate || (s.lanes != 1 && s.lanes != 2 && s.lanes != 4)) return false;
    s.spread = d[3] & 1;
    s.enhanced = d[2] & 0x80;
    s.pattern = d[3] & 0x80 ? 4 : d[2] & 0x40 ? 3 : 2;
    if (const uint8_t n = d[14] & 0x7f; n && s.revision >= 0x12) {
        s.settleUs = n < 5 ? n * 4000u : n == 5 ? 32000 : n == 6 ? 64000 : 400;
        s.clockUs = std::min<uint32_t>(n, 16) * 4000;
    }
    if (!(d[5] & 1)) return true;
    s.adapter = true;
    uint8_t port[4] = {}, count = 0;
    dp_read(c, 0x080, port, d[5] & 0x10 ? 4 : 1);
    if (dp_read(c, 0x200, &count, 1)) s.monitor = count & 0x3f;
    const uint8_t type = port[0] & 7; // 1 VGA, 2 DVI, 3 HDMI, 5 a passive adapter's connector
    s.hdmi = type == 3;
    if (type == 1) s.adapterClock = port[1] * 8000u;
    if (type == 2 || type == 3 || type == 5) s.adapterClock = port[1] ? port[1] * 2500u : 165000;
    return true;
}

// What the card does while a link is trained.
struct DpPhy {
    std::function<bool(uint8_t rate, uint8_t lanes)> on;
    std::function<void()> off;
    std::function<void(uint8_t pattern)> send; // a training pattern, 1 to 4, or 0: idle
    std::function<bool(uint8_t set)> drive;    // swing (bits 0, 1) and pre-emphasis (3, 4), all lanes the same
    uint8_t least = 0;                         // the lowest swing to use, 0 to 2, whatever the monitor asks for
};
struct DpLink { uint8_t rate = 0, lanes = 0; };

inline bool dp_lanes_have(const uint8_t *status, uint8_t lanes, uint8_t bits) { // status: from 0x202
    for (unsigned i = 0; i < lanes; ++i)
        if ((status[i / 2] >> (i % 2 * 4) & bits) != bits) return false;
    return true;
}
// Whether the monitor still receives the link it was trained for. One that was away has forgotten it: no lanes.
inline bool dp_link_ok(const DpChannel &c, bool &answered) {
    uint8_t set = 0, status[3];
    answered = dp_read(c, 0x101, &set, 1) && dp_read(c, 0x202, status, sizeof status);
    return answered && set & 0x1f && dp_lanes_have(status, set & 0x1f, 7) && status[2] & 1;
}

// One attempt: first the clock (pattern 1), then the symbols (pattern 2, 3 or 4), with the drive the monitor asks for.
inline bool dp_train_once(const DpChannel &c, const DpSink &s, const DpPhy &phy, uint8_t rate, uint8_t lanes) {
    if (!phy.on(rate, lanes)) return false;
    const uint8_t spread[] = {uint8_t(s.spread ? 0x10 : 0), 1}; // DOWNSPREAD_CTRL; 8b/10b
    const uint8_t link[] = {rate, uint8_t(lanes | 0x80)}; // enhanced framing, as the cards send it
    if (!dp_write(c, 0x107, spread, 2) || !dp_write(c, 0x100, link, 2)) return false;
    uint8_t set = phy.least, status[6]; // 0x202 to 0x207
    const auto tell = [&](uint8_t first) { // the pattern (0: only the drive), then each lane's drive
        const uint8_t b[] = {first, set, set, set, set};
        return first ? dp_write(c, 0x102, b, 1u + lanes) : dp_write(c, 0x103, b + 1, lanes);
    };
    const auto asked = [&] { // the strongest of what the lanes ask for
        uint32_t swing = phy.least, pre = 0;
        for (unsigned i = 0; i < lanes; ++i) {
            const uint32_t v = status[4 + i / 2] >> (i % 2 * 4) & 0xf;
            swing = std::max(swing, v & 3), pre = std::max(pre, v >> 2);
        }
        pre = std::min(pre, 3 - swing);
        return uint8_t(swing | (swing == 3 ? 4 : 0) | pre << 3 | (swing + pre == 3 ? 0x20 : 0));
    };
    phy.send(1);
    if (!phy.drive(set) || !tell(0x21)) return false; // not scrambled
    bool locked = false;
    for (unsigned round = 0, same = 0; round < 10; ++round) {
        c.wait(s.clockUs);
        if (!dp_read(c, 0x202, status, sizeof status)) return false;
        if ((locked = dp_lanes_have(status, lanes, 1))) break;
        const uint8_t next = asked();
        same = next == set ? same + 1 : 0;
        if (same == 5 || (set & 3) == 3) break;
        set = next;
        if (!phy.drive(set) || !tell(0)) return false;
    }
    if (!locked) return printf("  the monitor does not find the link's clock (drive 0x%02x)\n", set), false;
    set = asked();
    phy.send(s.pattern);
    if (!phy.drive(set) || !tell(s.pattern == 4 ? 7 : s.pattern | 0x20)) return false;
    for (unsigned round = 0; round < 6; ++round) {
        c.wait(s.settleUs);
        if (!dp_read(c, 0x202, status, sizeof status)) return false;
        if (!dp_lanes_have(status, lanes, 1)) return printf("  the monitor loses the link's clock\n"), false;
        if (dp_lanes_have(status, lanes, 7) && status[2] & 1) return true;
        set = asked();
        if (!phy.drive(set) || !tell(0)) return false;
    }
    return printf("  the monitor does not find the link's symbols (drive 0x%02x)\n", set), false;
}

// Trains the slowest link that carries `khz`, on as many lanes as there are; if that fails, the next faster or narrower.
// Up to four times, as Linux does, with the monitor asleep and the link off for a while in between: another RX 9070 XT
// driver needed a second attempt in each of its first tests with a 4K monitor (RX4Darwin/AMDRadeonRDNA4, docs/todo-dptest.md).
inline bool dp_train(const DpChannel &c, const DpSink &s, const DpPhy &phy, uint32_t khz, DpLink &out) {
    if (khz > dp_capacity(s.rate, s.lanes))
        return printf("The monitor's link does not carry %.2f MHz\n", khz / 1000.0), false;
    for (unsigned attempt = 0; attempt < 4; ++attempt)
        for (const uint8_t rate : kDpRates)
            for (uint8_t lanes = s.lanes; lanes && rate <= s.rate; lanes /= 2) {
                if (khz > dp_capacity(rate, lanes)) continue;
                printf("  DisplayPort link: %u lanes at %.2f Gbit/s\n", lanes, rate * 0.27);
                if (!dp_write(c, 0x600, uint8_t(1))) printf("The monitor does not wake up\n"); // SET_POWER: D0
                c.wait(1000);
                bool answered;
                bool ok = dp_train_once(c, s, phy, rate, lanes);
                phy.send(0); // idle, before the monitor leaves the training
                ok = dp_write(c, 0x102, uint8_t(0)) && ok;
                if (ok) c.wait(5000), ok = dp_link_ok(c, answered);
                if (ok) return out = {rate, lanes}, true;
                dp_write(c, 0x600, uint8_t(2)); // D3
                phy.off();
                c.wait(100000 + attempt * 50000);
            }
    dp_write(c, 0x600, uint8_t(1)); // awake, so that it can be asked again
    return printf("The DisplayPort link does NOT train\n"), false;
}

} // namespace windfall
