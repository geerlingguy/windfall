// SPDX-License-Identifier: MIT
#pragma once
// The HD Audio controller on an AMD, Nvidia or Intel card's other PCI function, for stereo sound at 48 kHz over HDMI and DisplayPort.
// From the Intel High Definition Audio Specification 1.0a. The AMD verbs (0x77x, 0x78x, 0xf8x) are facts from the
// comments and constants of Linux's atihdmi.c; none of its code (GPL) is here. An Nvidia codec takes the specification's own
// verbs for HDMI (7.3.3.33 to 7.3.3.41). An Intel codec takes those too, but hides outputs until its own verb (0x781 and 0xf81, a
// fact from Linux's intelhdmi.c) shows them, and never gets the monitor's ELD: whoever runs the display knows the name.
// No operating system calls: sound_mac.cpp runs it on macOS, and hda_sim.cpp against a simulated controller.
#include <cstdint>
#include <cstdio>
#include <functional>

namespace windfall {

struct HdaBus {
    volatile uint8_t *regs;  // BAR0
    volatile uint8_t *ram;   // kRamBytes the controller reaches at `bus`; it doesn't see the CPU's caches
    uint64_t bus;
    std::function<void(uint32_t us)> sleep;
    // Writes these bytes of `ram` back and drops them from the caches, before any later access
    std::function<void(const volatile void *at, uint32_t bytes)> clean;
};

class Hda {
public:
    static constexpr uint32_t kRate = 48000, kFrames = 16384, kFrameBytes = 4; // 16 bits, stereo
    static constexpr uint32_t kRingBytes = kFrames * kFrameBytes;
    static constexpr uint32_t kRamBytes = kRingBytes + 0x2000; // the ring first; then the descriptors, CORB and RIRB

    explicit Hda(const HdaBus &b) : bus(b) {}

    // Resets the controller and finds the outputs. False if it doesn't answer.
    bool open() {
        const uint16_t cap = r16(kGcap);
        if (cap == 0xffff) return fail("the sound controller does not answer");
        w32(kGctl, r32(kGctl) & ~1u);
        if (!wait([&] { return !(r32(kGctl) & 1); })) return fail("the sound controller does not go into reset");
        bus.sleep(200);
        w32(kGctl, r32(kGctl) | 1u);
        if (!wait([&] { return r32(kGctl) & 1; })) return fail("the sound controller does not leave reset");
        bus.sleep(2000); // codecs have 521 us to report
        const uint16_t codecs = r16(kStatests);
        if (!codecs) return fail("the sound controller has no codec");
        codec = uint32_t(__builtin_ctz(codecs));
        if (!(cap >> 12)) return fail("the sound controller has no output stream");
        stream = 0x80 + 0x20 * (cap >> 8 & 15); // the first output's, behind the inputs'
        w32(kIntctl, 0);
        start_rings();
        return find_outputs();
    }

    // The output that has a monitor with sound, by index; -1 for none. An answer that isn't one sets `gone`.
    int monitor() {
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t sense = verb(outputs[i].pin, 0xf09, 0);
            if (gone) return -1;
            if (sense >> 31 && (maker != kNvidia || sense >> 30 & 1)) return int(i); // Nvidia: with its ELD, or it has no sound
        }
        return -1;
    }
    // Its name, as the display engine was told. `out` has 19 bytes.
    void name(int output, char *out) {
        const uint32_t pin = outputs[output].pin;
        if (maker == kIntel) return void(out[0] = 0);
        if (maker == kNvidia) {
            const uint32_t length = eld(pin, 4) & 31;
            uint32_t i = 0;
            for (; i < length && i < 18; ++i) {
                const uint32_t c = eld(pin, 20 + i);
                out[i] = c < 0x20 || c > 0x7e ? '?' : char(c);
            }
            out[i] = 0;
            return;
        }
        verb(pin, 0x780, 2); // ATI: sink information, by index; 2 is the length
        uint32_t n = verb(pin, 0xf81, 0) & 0xff;
        if (n > 18) n = 18;
        for (uint32_t i = 0; i < n; ++i) {
            verb(pin, 0x780, 5 + i);
            const uint32_t c = verb(pin, 0xf81, 0) & 0xff;
            out[i] = c && (c < 0x20 || c > 0x7e) ? '?' : char(c);
        }
        out[n] = 0;
    }

    // Whether it is on DisplayPort, where the codec says so (Nvidia).
    void port(int output, bool &dp) {
        if (maker == kNvidia) dp = (eld(outputs[output].pin, 5) >> 2 & 3) == 1;
    }
    uint32_t pin(int output) const { return outputs[output].pin; }

    // Plays the ring over and over, from its start. dp: on DisplayPort, for a codec that doesn't say so.
    bool start(int output, bool dp = false) {
        const Output &o = outputs[output];
        stop();
        displayPort = dp;
        w8(stream, r8(stream) | 1); // SRST
        if (!wait([&] { return r8(stream) & 1; })) return fail("the sound stream does not reset");
        w8(stream, r8(stream) & ~1);
        if (!wait([&] { return !(r8(stream) & 1); })) return fail("the sound stream does not leave reset");
        for (uint32_t i = 0; i < kParts; ++i) { // the descriptors: address, bytes, no interrupt
            const uint64_t at = bus.bus + i * (kRingBytes / kParts);
            put(kBdl + 16 * i, uint32_t(at)), put(kBdl + 16 * i + 4, uint32_t(at >> 32));
            put(kBdl + 16 * i + 8, kRingBytes / kParts), put(kBdl + 16 * i + 12, 0);
        }
        bus.clean(bus.ram, kRingBytes + 16 * kParts);
        w8(stream + 3, 0x1c);                   // SDSTS: clear what is left
        const uint32_t lines = maker != kNvidia || !(parameter(outputs[output].converter, 9) & 0x20) ? 0 : r16(kGcap) >> 1 & 3; // how many wires carry it, as Linux does
        w8(stream + 2, kTag << 4 | lines);
        if (maker == kNvidia) verb(outputs[output].converter, 0x724, lines); // the converter's end
        w32(stream + 8, kRingBytes);            // SDCBL
        w16(stream + 12, kParts - 1);           // SDLVI
        w16(stream + 18, kFormat);              // SDFMT
        w32(stream + 24, uint32_t(bus.bus + kBdl));
        w32(stream + 28, uint32_t((bus.bus + kBdl) >> 32));

        connect(o);
        if (gone) return false;
        w8(stream, r8(stream) | 2); // RUN
        playing = &o;
        return true;
    }
    // For a stream that runs on through a new mode: sets the output up again if it forgot the stream.
    void keep() {
        if (!playing) return;
        const bool same = verb(playing->converter, 0xf06, 0) == kTag << 4 && verb(playing->pin, 0xf07, 0) == 0x40;
        if (!same && !gone) printf("Sound: the output forgot its stream\n"), connect(*playing);
    }
    void stop() {
        w8(stream, r8(stream) & ~2);
        wait([&] { return !(r8(stream) & 2); });
        if (playing) verb(playing->converter, 0x706, 0);
        playing = nullptr;
    }
    // Where the controller is in the ring, in frames.
    uint32_t position() const { return r32(stream + 4) / kFrameBytes % kFrames; }
    volatile int16_t *ring() const { return reinterpret_cast<volatile int16_t *>(bus.ram); }
    // Frames `from` to `to`, counted without end, are written: the controller may read them.
    void written(uint64_t from, uint64_t to) const {
        if (to - from >= kFrames) return bus.clean(bus.ram, kRingBytes);
        const uint32_t a = uint32_t(from % kFrames), b = uint32_t(to % kFrames);
        if (a > b) bus.clean(bus.ram + a * kFrameBytes, (kFrames - a) * kFrameBytes);
        const uint32_t first = a > b ? 0 : a;
        if (b > first) bus.clean(bus.ram + first * kFrameBytes, (b - first) * kFrameBytes);
    }
    bool lost() const { return gone; } // it stopped answering: open() again

private:
    struct Output { uint32_t pin, converter, choice; bool amplifier; };
    static constexpr uint32_t kGcap = 0, kGctl = 8, kStatests = 14, kIntctl = 0x20;
    static constexpr uint32_t kCorbLow = 0x40, kCorbWp = 0x48, kCorbRp = 0x4a, kCorbCtl = 0x4c, kCorbSize = 0x4e;
    static constexpr uint32_t kRirbLow = 0x50, kRirbWp = 0x58, kRirbCount = 0x5a, kRirbCtl = 0x5c, kRirbSts = 0x5d, kRirbSize = 0x5e;
    static constexpr uint32_t kBdl = kRingBytes, kCorb = kRingBytes + 0x800, kRirb = kRingBytes + 0x1000;
    static constexpr uint32_t kParts = 4, kTag = 1, kFormat = 0x0011; // 48 kHz, 16 bits, two channels

    HdaBus bus;
    uint32_t codec = 0, stream = 0x80, count = 0, asked = 0;
    Output outputs[8] = {};
    const Output *playing = nullptr;
    enum { kAmd, kNvidia, kIntel } maker = kAmd;
    bool gone = false, displayPort = false;

    uint8_t r8(uint32_t r) const { return bus.regs[r]; }
    uint16_t r16(uint32_t r) const { return *reinterpret_cast<volatile uint16_t *>(bus.regs + r); }
    uint32_t r32(uint32_t r) const { return *reinterpret_cast<volatile uint32_t *>(bus.regs + r); }
    void w8(uint32_t r, uint32_t v) { bus.regs[r] = uint8_t(v); }
    void w16(uint32_t r, uint32_t v) { *reinterpret_cast<volatile uint16_t *>(bus.regs + r) = uint16_t(v); }
    void w32(uint32_t r, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(bus.regs + r) = v; }
    void put(uint32_t at, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(bus.ram + at) = v; }
    uint32_t get(uint32_t at) const { return *reinterpret_cast<volatile uint32_t *>(bus.ram + at); }
    template <class F> bool wait(F done) {
        for (unsigned i = 0; i < 1000; ++i, bus.sleep(20))
            if (done()) return true;
        return false;
    }
    bool fail(const char *what) { return printf("Sound: %s\n", what), gone = true, false; }

    void connect(const Output &o) {
        verb(o.pin, 0x705, 0), verb(o.converter, 0x705, 0);    // power: D0
        if (maker == kIntel) {
            verb(o.pin, 0x735, 0);                             // the first of the pin's devices, which is the only one without a hub
            for (uint32_t i = 0; i < count; ++i)               // one converter plays on every pin that has it
                if (outputs[i].pin != o.pin) verb(outputs[i].pin, 0x701, o.choice ? 0 : 1);
        }
        verb(o.pin, 0x701, o.choice);                          // which converter
        verb(o.converter, 0x2, kFormat);
        verb(o.converter, 0x70d, 1);                           // digital
        if (maker == kAmd) verb(o.converter, 0x706, kTag << 4);
        if (o.amplifier) verb(o.pin, 0x3, 0xb000);             // not muted
        if (maker != kAmd) {
            infoframe(o);
            verb(o.pin, 0x707, 0x40);
            verb(o.converter, 0x706, kTag << 4); // last, as Linux does
            return;
        }
        verb(o.pin, 0x771, 0), verb(o.pin, 0x772, 0);          // ATI: front left and right; no downmix
        verb(o.pin, 0x789, 0);                                 // ATI: channels in pairs
        verb(o.pin, 0x777, 1);                                 // ATI: channels 0 and 1 on, the others off
        for (uint32_t v = 0x778; v <= 0x77a; ++v) verb(o.pin, v, 0);
        verb(o.pin, 0x707, 0x40);                              // output on
    }
    uint32_t eld(uint32_t pin, uint32_t at) {
        const uint32_t v = verb(pin, 0xf2f, at);
        return v >> 31 ? v & 0xff : 0;
    }
    // CTA-861's for sound, which the monitor needs: stereo, front left and right. DisplayPort's header has no sum, but Nvidia's cards
    // want one there too, as for HDMI (Linux: nv_dp_workaround)
    void infoframe(const Output &o) {
        bool dp = displayPort;
        if (maker == kNvidia) dp = (eld(o.pin, 5) >> 2 & 3) == 1;
        const uint8_t hdmi[14] = {0x84, 1, 10, 0x70, 1}, port[14] = {0x84, 0x1b, 0x11 << 2, 0x1c, 1}; // the fourth: the sum of all is 0
        const uint8_t plain[14] = {0x84, 0x1b, 0x11 << 2, 1};
        verb(o.converter, 0x72d, 1);                           // two channels
        verb(o.pin, 0x734, 0x00), verb(o.pin, 0x734, 0x11);    // each in its own place
        verb(o.pin, 0x730, 0);                                 // the first packet, from its first byte on
        verb(o.pin, 0x732, 0);                                 // not sent while it changes
        for (uint32_t i = 0; i < sizeof hdmi; ++i) verb(o.pin, 0x731, !dp ? hdmi[i] : maker == kNvidia ? port[i] : plain[i]);
        verb(o.pin, 0x730, 0);
        verb(o.pin, 0x732, 0xc0);                              // with every frame
    }
    void start_rings() { // 256 commands of 4 bytes, 256 answers of 8
        w8(kCorbCtl, 0), w8(kRirbCtl, 0);
        wait([&] { return !(r8(kCorbCtl) & 2) && !(r8(kRirbCtl) & 2); });
        w32(kCorbLow, uint32_t(bus.bus + kCorb)), w32(kCorbLow + 4, uint32_t((bus.bus + kCorb) >> 32));
        w32(kRirbLow, uint32_t(bus.bus + kRirb)), w32(kRirbLow + 4, uint32_t((bus.bus + kRirb) >> 32));
        w8(kCorbSize, 2), w8(kRirbSize, 2);
        w16(kCorbWp, 0);
        w16(kCorbRp, 0x8000); // reset; not every controller shows the bit
        wait([&] { return r16(kCorbRp) & 0x8000; });
        w16(kCorbRp, 0);
        wait([&] { return !(r16(kCorbRp) & 0x8000); });
        w16(kRirbWp, 0x8000);
        w16(kRirbCount, 255);
        w8(kRirbCtl, 3); // DMA; and the interrupt flag, which INTCTL keeps from going anywhere
        w8(kCorbCtl, 2);
        asked = 0, gone = false, playing = nullptr;
    }
    // One command and its answer. 12-bit verbs carry 8 bits, 4-bit ones 16.
    uint32_t verb(uint32_t node, uint32_t id, uint32_t payload) {
        if (gone) return 0;
        const uint32_t next = (asked + 1) & 255;
        put(kCorb + 4 * next, codec << 28 | node << 20 | (id > 15 ? id << 8 : id << 16) | payload);
        const uint32_t answer = kRirb + 8 * next;
        put(answer + 4, ~0u); // no answer has this
        bus.clean(bus.ram + answer, 8);
        bus.clean(bus.ram + kCorb + 4 * next, 4);
        w16(kCorbWp, next);
        // Without unsolicited answers the answers' ring moves with the commands'
        const bool answered = wait([&] {
            if (r8(kRirbSts) & 5) w8(kRirbSts, 5); // the controller stops at its count of answers until this is clear
            if ((r16(kRirbWp) & 255) != next) return false;
            bus.clean(bus.ram + answer, 8);
            return get(answer + 4) != ~0u;
        });
        if (!answered) {
            printf("Sound: no answer to command %u (node %u, 0x%x, 0x%x): CORB %u of %u, control %02x, status %02x; RIRB %u, "
                   "control %02x, status %02x; GCAP %04x, GCTL %x, codecs %x, bus 0x%llx\n",
                   next, node, id, payload, r16(kCorbRp), r16(kCorbWp), r8(kCorbCtl), r8(kCorbCtl + 1), r16(kRirbWp), r8(kRirbCtl),
                   r8(kRirbSts), r16(kGcap), r32(kGctl), r16(kStatests), static_cast<unsigned long long>(bus.bus));
            return fail("the codec does not answer"), 0;
        }
        asked = next;
        return get(answer);
    }
    uint32_t parameter(uint32_t node, uint32_t which) { return verb(node, 0xf00, which); }

    bool find_outputs() {
        count = 0;
        const uint32_t vendor = parameter(0, 0) >> 16;
        maker = vendor == 0x1002 ? kAmd : vendor == 0x8086 ? kIntel : kNvidia;
        if (maker == kIntel) verb(2, 0x781, (verb(2, 0xf81, 0) & 0xff) | 3); // all pins and converters, as for DisplayPort 1.2
        const uint32_t groups = parameter(0, 4);
        for (uint32_t g = groups >> 16 & 0xff, end = g + (groups & 0xff); g < end && !gone; ++g) {
            if ((parameter(g, 5) & 0x7f) != 1) continue; // an audio function group
            verb(g, 0x705, 0);
            const uint32_t nodes = parameter(g, 4);
            for (uint32_t n = nodes >> 16 & 0xff, last = n + (nodes & 0xff); n < last && !gone; ++n) {
                const uint32_t what = parameter(n, 9);
                if ((what >> 20 & 15) != 4 || !(what >> 9 & 1) || count == 8) continue; // a digital pin
                const uint32_t length = parameter(n, 14);
                if (!(length & 0x7f) || length & 0x80) continue;
                outputs[count++] = {n, verb(n, 0xf02, 0) & 0xff, 0, bool(what >> 2 & 1)};
            }
        }
        if (!gone && !count) return printf("Sound: root nodes 0x%x\n", groups), fail("the codec has no digital output");
        return !gone;
    }
};

} // namespace windfall
