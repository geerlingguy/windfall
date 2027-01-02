// SPDX-License-Identifier: MIT
// display.cpp against a simulated display engine, with a DisplayPort monitor on port A and an HDMI one on TC1. It answers the
// driver's requests and checks their order; that the numbers are the real card's it can't know.
#include "display.hpp"

#include <cmath>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

using namespace windfall;
using namespace windfall::intel;

namespace {
void check(bool ok, const char *what) {
    if (ok) return;
    printf("FAIL: display: %s\n", what);
    exit(1);
}

struct Screen : Bus {
    std::map<uint32_t, uint32_t> regs{{0x42000, 1u << 27}, {0xc4000, 1u << 16 | 1u << 24}, {0x45780, 12u << 16 | 4}, {0x45784, 40u << 16 | 25}, {0x45788, 90u << 16 | 60},
                                      {0x64004, 1u << 24 | 1u << 7}, {0x16f200, 1u << 24 | 1u << 7}, {0x16f400, 1u << 24}, {0x16f600, 1u << 24}, {0x16f800, 1u << 24}};
    std::map<uint64_t, uint64_t> ggtt;
    std::map<uint32_t, std::array<uint8_t, 65536>> phys; // by M2P's address: registers of a lane
    uint64_t time = 0;
    std::array<uint8_t, 128> edid[2];
    uint8_t dpcd[0x10000] = {};
    uint8_t ddcAt = 0, dpAt = 0, drive = 1; // what the monitor wants before it locks
    std::vector<uint8_t> i2c;
    uint32_t i2cLeft = 0;
    bool scrambled = false, lanesTrained = false;
    bool ofAdapter = false;
    uint8_t adapterOff = 1; // the switch of a passive adapter from DisplayPort, in front of the HDMI monitor

    Screen() {
        const Mode dp{533250, 3840, 3888, 3920, 4000, 2160, 2163, 2168, 2222, false, true}, hdmi{148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, false, false};
        one_mode_edid(nullptr, dp, edid[0].data());
        one_mode_edid(nullptr, hdmi, edid[1].data());
        const uint8_t caps[] = {0x12, 0x14, 0xc4, 0, 0, 0};
        memcpy(dpcd, caps, sizeof caps);
    }
    bool sending(uint32_t port) { return regs[port ? 0x64300 + (port - 1) * 0x100 : 0x64000] >> 31; }
    uint32_t rd32(uint32_t r) override {
        for (uint32_t h = 0; h < 4; h++) {
            const uint32_t at = r - h * 0x1000;
            if (at == 0x70000 || at == 0x70040) return uint32_t(time / (at == 0x70000 ? 15 : 16667));
            if (at == 0x701ac) return regs[0x7019c + h * 0x1000];
            if (at == 0x60544) return 1u << 25;
        }
        if (r == 0xc5108) return i2cLeft ? 1u << 11 : 1u << 14;
        if (r == 0xc510c) {
            uint32_t v = 0;
            for (uint32_t i = 0; i < 4 && i2cLeft; i++, i2cLeft--) v |= uint32_t(ofAdapter ? adapterOff : edid[1][ddcAt++ & 127]) << 8 * i;
            return v;
        }
        return regs[r];
    }
    void wr32(uint32_t r, uint32_t v) override {
        uint32_t &old = regs[r];
        if (r == 0x45404) {
            check(regs[0x42000] >> 27 & 1, "a power well before the fuses are ready");
            for (uint32_t i = 0; i < 16; i++)
                if (v >> (2 * i + 1) & 1) v |= 1u << 2 * i, regs[0x42000] |= i < 27 ? 1u << (26 - i) : 0;
        }
        if (r == 0x46070 || r == 0x45008 || r == 0x44fe8 || r == 0x44300 || r == 0x44304) v = (v & ~(1u << 30)) | (v >> 31) << 30;
        if (r == 0x45234) v &= ~(1u << 31);
        for (uint32_t p = 0; p < 5; p++) port(p, r, v);
        for (uint32_t h = 0; h < 4; h++)
            if (r == 0x70008 + h * 0x1000) {
                v = (v & ~(1u << 30)) | (v >> 31) << 30;
                if (v >> 31) {
                    const uint32_t f = regs[0x60400 + h * 0x1000], at = f >> 27 & 15, port = at == 1 ? 0 : at - 3;
                    check(f >> 31 && regs[0x46140 + 4 * h] >> 28 == (port ? port + 5 : 1), "a head started without its port's clock");
                    check(regs[0x45404] >> (2 * (5 + h)) & 1, "a head started without power");
                    check(regs[0x70240 + h * 0x1000] >> 31 && regs[0x7027c + h * 0x1000], "a head started without watermarks");
                    if ((f >> 24 & 7) == 2) check(lanesTrained && (regs[0x60540 + h * 0x1000] >> 8 & 7) == 3, "a head started before its link");
                }
            }
        if (r == 0xc5104 && v >> 30 & 1 && v >> 25 & 1) { // GMBUS: a transfer
            check(regs[0xc5100] == 9, "the wrong DDC pin");
            const uint32_t address = v >> 1 & 127, bytes = v >> 16 & 511;
            if (v & 1) {
                ofAdapter = address == 0x40;
                check(v >> 26 & 1 && (ofAdapter ? (v >> 8 & 0xff) == 0x20 && bytes == 1 : address == 0x50), "a read of something else than the EDID or the adapter's switch");
                ddcAt = uint8_t(v >> 8), i2cLeft = bytes;
            } else if (address == 0x40 && (regs[0xc510c] & 0xff) == 0x20) adapterOff = uint8_t(regs[0xc510c] >> 8);
            else if (address == 0x54 && (regs[0xc510c] & 0xff) == 0x20) scrambled = regs[0xc510c] >> 8 & 3;
        }
        if (r == 0xc510c) regs[r] = v;
        old = v;
    }
    void port(uint32_t p, uint32_t r, uint32_t &v) {
        const uint32_t buf = p ? 0x16f000 + p * 0x200 : 0x64004, aux = p ? buf + 0x10 : 0x64010, msg = p ? buf + 0x40 : 0x64040, clock = p ? buf + 0x60 : 0x640e0;
        if (r == buf) v = (v & ~(1u << 28 | 1u << 7)) | (v >> 29 & 1) << 28 | (sending(p) ? 0 : 1u << 7) | 1u << 24;
        if (r == (p ? 0x64300 + (p - 1) * 0x100 : 0x64000)) {
            if (v >> 31) check(regs[clock] >> 28 & 5 && regs[buf] >> 28 & 1, "a port sends without its clock or its connection");
            regs[buf] = (regs[buf] & ~(1u << 7)) | (v >> 31 ? 0 : 1u << 7);
        }
        if (r == buf + 4) v = (v & ~(3u << 28 | 3u << 24)) | (v >> 30) << 28;
        if (r == clock) v = (v & ~0x55000000u) | (v & 0xaa000000) >> 1;
        for (uint32_t lane = 0; lane < 2; lane++) {
            if (r == msg + lane * 4 + 8) v &= ~(1u << 31 | 1u << 15);
            if (r != msg + lane * 4) continue;
            if (v >> 31) {
                check(regs[clock] & 0x55000000, "a message to a transmitter without a clock");
                const uint32_t type = v >> 27 & 15;
                uint8_t &byte = phys[r][v & 0xfff];
                if (type != 3) byte = uint8_t(v >> 16);
                regs[r + 8] = 1u << 31 | (type == 3 ? 4u : 5u) << 27 | uint32_t(byte) << 16;
            }
            v &= ~(1u << 31 | 1u << 15);
        }
        if (r == aux && v >> 31) {
            check(v >> 19 & 1, "AUX without power");
            v = p == 0 ? talk(v) : 1u << 28 | 1u << 19;
        }
    }
    uint32_t talk(uint32_t v) { // the DisplayPort monitor
        uint8_t m[20];
        for (uint32_t i = 0; i < 20; i++) m[i] = uint8_t(regs[0x64014 + i / 4 * 4] >> (24 - i % 4 * 8));
        const uint32_t command = m[0] >> 4, address = (m[0] & 15u) << 16 | m[1] << 8 | m[2], sent = v >> 20 & 31, length = sent > 3 ? m[3] + 1u : 0;
        uint8_t reply[20] = {};
        uint32_t bytes = 1;
        if (command == 9) {
            if (address <= 0x207 && address + length > 0x202) status();
            memcpy(reply + 1, dpcd + address, length), bytes += length;
        } else if (command == 8) {
            check(sent == 4 + length, "the length of a write");
            memcpy(dpcd + address, m + 4, length);
        } else if (command & 1) {
            for (uint32_t i = 0; i < length; i++) reply[bytes++] = edid[0][dpAt++ & 127];
        } else if (length) {
            dpAt = m[4];
        }
        for (uint32_t i = 0; i < 5; i++) regs[0x64014 + i * 4] = uint32_t(reply[i * 4]) << 24 | reply[i * 4 + 1] << 16 | reply[i * 4 + 2] << 8 | reply[i * 4 + 3];
        return 1u << 30 | bytes << 20 | 1u << 19;
    }
    void status() {
        const uint8_t pattern = dpcd[0x102] & 7;
        uint32_t control = 2; // idle, unless a head drives the link
        for (uint32_t h = 0; h < 4; h++)
            if (const uint32_t t = regs[0x60540 + h * 0x1000]; t >> 31) control = t >> 8 & 7;
        if (pattern) {
            check(sending(0) && control == (pattern == 1 ? 0u : pattern == 2 ? 1u : 4u), "the card sends another pattern than it says");
            const bool strong = (dpcd[0x103] & 3) >= drive && (phys[0x64040][0xd81] & 0x3f) == 29;
            dpcd[0x202] = dpcd[0x203] = strong ? pattern == 1 ? 0x11 : 0x77 : 0;
            dpcd[0x204] = lanesTrained = strong && pattern != 1;
            dpcd[0x206] = dpcd[0x207] = drive * 0x11;
        } else if (control != 3 && control != 2) {
            lanesTrained = false;
        }
    }
    void wr64(uint32_t reg, uint64_t v) override { ggtt[reg] = v; }
    uint32_t vram32(uint64_t) override { return 0; }
    void set_vram32(uint64_t, uint32_t) override {}
    uint64_t now_us() override { return time += 1; }
    void delay_us(uint32_t us) override { time += us; }
};
} // namespace

void display_tests() {
    Screen card;
    Display d(card);
    d.start();
    const auto all = d.outputs();
    check(all.size() == 5 && all[0].connected && all[1].connected && !all[2].connected, "the monitors that are there");
    check(all[0].monitorKnown && all[0].displayPort && all[0].sink.lanes == 4 && all[1].monitorKnown && !all[1].displayPort, "what they are");
    const Mode dp = all[0].monitor.modes.at(0), hdmi = all[1].monitor.modes.at(0);
    check(all[0].can_send(dp) && all[1].can_send(hdmi), "their modes");
    d.window(512 << 20, 256 << 20);
    const Display::Picture big{512 << 20, 3840, 2160, 15360}, small{600 << 20, 1280, 720, 5120};
    d.show(all[0], dp, big, 0);
    check(d.link(0).lanes == 4 && d.link(0).rate == 0x14 && d.settled(0), "the DisplayPort link");
    check((card.dpcd[0x103] & 3) >= 1, "the weakest swing isn't used");
    const auto share = [&](uint32_t m, uint32_t n) { return double(card.regs[m] & 0xffffff) / (card.regs[n] & 0xffffff); }; // the registers hold 24 bits
    check(card.regs[0x60030] >> 25 == 63 && std::abs(share(0x60030, 0x60034) * 4 * 540000 * 8 - dp.clock * 24.0) < 50 && std::abs(share(0x60040, 0x60044) * 540000 - dp.clock) < 5, "how full the link is");
    d.show(all[1], hdmi, small, 1); // on a larger screen
    check(card.regs[0x68980] >> 31 && card.regs[0x68974] == (1920u << 16 | 1080), "the scaler");
    check(!card.adapterOff, "the adapter's output");
    const uint32_t surface = card.regs[0x7019c];
    check(card.ggtt.at((8 << 20) + surface / 4096 * 8) == ((512ull << 20) | 3ull << 52 | 3), "the picture's place");
    check(d.flip({560 << 20, 3840, 2160, 15360}, 0) && card.regs[0x7019c] == surface + (48 << 20), "another picture");
    d.pointer_image(700 << 20, 0);
    d.pointer(true, -5, 7, 0);
    check(card.regs[0x70080] == 0x22 && card.regs[0x70088] == (0x8005 | 7 << 16), "the pointer");
    check(d.same_monitor(all[0]) && d.same_monitor(all[1]) && !d.lost(all[0]), "the same monitors");
    d.changed(0);
    card.regs[0xc4000] = 1u << 16;
    check(d.changed(0) == 2 && !d.connected(all[1]), "a cable that was pulled");
    d.hide(0), d.hide(1);
    check(!card.sending(0) && !card.sending(1) && !(card.regs[0x640e0] >> 31) && !(card.regs[0x70008] >> 31) && card.dpcd[0x600] == 2, "off");
    d.show(all[0], dp, big, 2); // and again, on another head. The transmitter's other set of values is used
    check(card.regs[0x7227c] == (512u | 991u << 16), "the third head's part of the buffer");
    d.stop();
    check(d.sounds().empty() && !(card.regs[0x650c0] & 0x4444), "no sound for monitors without");
    auto loud = all; // and with sound
    loud[0].monitor.pcm = loud[1].monitor.pcm = 4;
    d.show(loud[1], hdmi, small, 0);
    d.show(loud[0], dp, big, 1);
    check(card.regs[0x650c0] == 0x44 && card.regs[0x65000] == 9u << 16 && card.regs[0x65100] == 1u << 29 && card.regs[0x65ef0] == 1u << 25 && card.regs[0x65f1c] == 1u << 18, "sound on both");
    check(d.sounds().starts_with("10 0 ") && d.sounds().find("\n4 1 ") != std::string::npos, "the codec's nodes");
    d.hide(0);
    check(card.regs[0x650c0] == 0x40 && card.regs[0x65f1c] && d.sounds().starts_with("4 1 "), "sound on one");
    d.stop();
    check(!card.regs[0x650c0] && !card.regs[0x65f1c] && card.regs[0x65ea0] == (1u << 31 | 60) && card.regs[0x65ea4] == 1632, "no sound at the end");
}
