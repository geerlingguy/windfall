// SPDX-License-Identifier: MIT
#pragma once
// Display modes, and the ones a monitor lists in its EDID (VESA E-EDID 1.4, CTA-861, HDMI 1.4b and 2.0).
#include <cstddef>
#include <cstdint>
#include <vector>

namespace windfall {

struct Mode {
    uint32_t clock; // kHz
    uint16_t hdisplay, hsync_start, hsync_end, htotal;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal;
    bool nhsync, nvsync;
    uint32_t millihertz() const { return htotal && vtotal ? uint32_t(clock * 1000000ull / (uint32_t(htotal) * vtotal)) : 0; }
};

// CTA-861 formats, by video identification code
struct CtaMode { uint8_t vic; Mode mode; };
inline constexpr CtaMode kCta[] = {
    {4, {74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, false, false}},
    {16, {148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, false, false}},
    {19, {74250, 1280, 1720, 1760, 1980, 720, 725, 730, 750, false, false}},
    {31, {148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, false, false}},
    {32, {74250, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, false, false}},
    {33, {74250, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, false, false}},
    {34, {74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, false, false}},
    {63, {297000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, false, false}},
    {64, {297000, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, false, false}},
    {90, {198000, 2560, 2808, 2852, 3000, 1080, 1084, 1089, 1100, false, false}},
    {93, {297000, 3840, 5116, 5204, 5500, 2160, 2168, 2178, 2250, false, false}},
    {94, {297000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, false, false}},
    {95, {297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, false, false}},
    {96, {594000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, false, false}},
    {97, {594000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, false, false}},
    {98, {297000, 4096, 5116, 5204, 5500, 2160, 2168, 2178, 2250, false, false}},
    {99, {297000, 4096, 5064, 5152, 5280, 2160, 2168, 2178, 2250, false, false}},
    {100, {297000, 4096, 4184, 4272, 4400, 2160, 2168, 2178, 2250, false, false}},
    {101, {594000, 4096, 5064, 5152, 5280, 2160, 2168, 2178, 2250, false, false}},
    {102, {594000, 4096, 4184, 4272, 4400, 2160, 2168, 2178, 2250, false, false}},
};
// VESA DMT at 60 Hz, for the sizes an EDID names without a timing
inline constexpr Mode kDmt[] = {
    {65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, true, true},
    {71000, 1280, 1328, 1360, 1440, 800, 803, 809, 823, false, true},
    {108000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, false, false},
    {88750, 1440, 1488, 1520, 1600, 900, 903, 909, 926, false, true},
    {108000, 1600, 1624, 1704, 1800, 900, 901, 904, 1000, false, false},
    {162000, 1600, 1664, 1856, 2160, 1200, 1201, 1204, 1250, false, false},
    {119000, 1680, 1728, 1760, 1840, 1050, 1053, 1059, 1080, false, true},
    {154000, 1920, 1968, 2000, 2080, 1200, 1203, 1209, 1235, false, true},
};

inline const Mode *cta_mode(unsigned vic) {
    if (vic >= 103 && vic <= 107) vic -= 10; // the same timings for 64:27 screens
    for (const CtaMode &m : kCta)
        if (m.vic == vic) return &m.mode;
    return nullptr;
}

// An 18-byte detailed timing; false for a descriptor that holds none, or an interlaced or stereo one.
inline bool detailed_timing(const uint8_t *d, Mode &m) {
    const uint32_t clock = (d[0] | d[1] << 8) * 10u;
    if (!clock || d[17] & 0x80 || d[17] & 0x60) return false;
    const uint16_t hact = uint16_t(d[2] | (d[4] & 0xf0) << 4), hbl = uint16_t(d[3] | (d[4] & 0x0f) << 8);
    const uint16_t vact = uint16_t(d[5] | (d[7] & 0xf0) << 4), vbl = uint16_t(d[6] | (d[7] & 0x0f) << 8);
    const uint16_t hso = uint16_t(d[8] | (d[11] & 0xc0) << 2), hsw = uint16_t(d[9] | (d[11] & 0x30) << 4);
    const uint16_t vso = uint16_t((d[10] >> 4) | (d[11] & 0x0c) << 2), vsw = uint16_t((d[10] & 0x0f) | (d[11] & 0x03) << 4);
    if (!hact || !vact || !hsw || !vsw || hso + hsw > hbl || vso + vsw > vbl) return false;
    m = {clock,
         hact, uint16_t(hact + hso), uint16_t(hact + hso + hsw), uint16_t(hact + hbl),
         vact, uint16_t(vact + vso), uint16_t(vact + vso + vsw), uint16_t(vact + vbl),
         !(d[17] & 0x02), !(d[17] & 0x04)};
    return true;
}

struct Monitor {
    char name[14] = {};
    bool hdmi = false;       // it understands HDMI, not only DVI
    bool scdc = false;       // it has the registers that switch scrambling on (HDMI 2.0)
    uint32_t maxClock = 165000; // kHz on its link
    uint16_t width = 0, height = 0; // its preferred size, also when no mode in the list has it
    uint8_t pcm = 0;         // the sample rates it plays in stereo: bit 0 is 32 kHz, 1 is 44.1, 2 is 48, ...; 0: no sound
    uint8_t pcmBits = 0;     // bit 0: 16 bits, 1: 20, 2: 24
    uint8_t speakers = 1;    // CTA-861's speaker allocation: front left and right
    uint16_t maker = 0, product = 0;
    std::vector<Mode> modes; // its preferred one first, without duplicates
};

inline bool edid_block_ok(const uint8_t *b) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) sum = uint8_t(sum + b[i]);
    return !sum;
}

// `size` bytes of EDID, whole blocks. False without a valid first block; a bad extension is skipped. `link`: what a
// DisplayPort link carries, in kHz; what the EDID says of HDMI's limits does not count there.
inline bool read_monitor(const uint8_t *e, size_t size, Monitor &out, uint32_t link = 0) {
    static constexpr uint8_t kHeader[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    if (size < 128 || !edid_block_ok(e)) return false;
    for (unsigned i = 0; i < 8; ++i)
        if (e[i] != kHeader[i]) return false;
    out = {};
    out.maker = uint16_t(e[8] | e[9] << 8), out.product = uint16_t(e[10] | e[11] << 8);
    std::vector<Mode> all;
    const auto add = [&](const Mode &m) { all.push_back(m); };
    const auto add_size = [&](unsigned w, unsigned h) {
        for (const Mode &m : kDmt)
            if (m.hdisplay == w && m.vdisplay == h) add(m);
        for (const unsigned vic : {4u, 16u}) // DMT has these two with the same timings
            if (cta_mode(vic)->hdisplay == w && cta_mode(vic)->vdisplay == h) add(*cta_mode(vic));
    };
    Mode m;
    for (unsigned at = 54; at < 126; at += 18) {
        if (detailed_timing(e + at, m)) {
            if (!out.width) out.width = m.hdisplay, out.height = m.vdisplay;
            add(m);
        }
        if (!e[at] && !e[at + 1] && e[at + 3] == 0xfc)
            for (unsigned i = 0; i < 13 && e[at + 5 + i] != '\n'; ++i)
                out.name[i] = e[at + 5 + i] >= 0x20 && e[at + 5 + i] < 0x7f ? char(e[at + 5 + i]) : '?';
    }
    for (size_t b = 128; b + 128 <= size; b += 128) {
        const uint8_t *c = e + b;
        if (c[0] != 2 || !edid_block_ok(c)) continue; // CTA-861
        if (c[1] >= 2 && c[3] & 0x40) out.pcm |= 7, out.pcmBits |= 1; // basic audio
        const unsigned end = c[2] >= 4 && c[2] <= 127 ? c[2] : 127;
        for (unsigned at = 4; c[1] >= 3 && c[2] >= 4 && at < end; at += 1 + (c[at] & 31)) {
            const uint8_t *d = c + at + 1;
            const unsigned tag = c[at] >> 5, length = c[at] & 31;
            if (at + 1 + length > end) break;
            if (tag == 2) // video: a native format's code has bit 7 set, up to 192
                for (unsigned i = 0; i < length; ++i)
                    if (const Mode *v = cta_mode(d[i] > 128 && d[i] <= 192 ? d[i] & 0x7f : d[i])) add(*v);
            for (unsigned i = 0; tag == 1 && i + 3 <= length; i += 3) // sound: the linear PCM formats
                if ((d[i] >> 3 & 15) == 1) out.pcm |= d[i + 1] & 0x7f, out.pcmBits |= d[i + 2] & 7;
            if (tag == 4 && length >= 1 && d[0] & 0x7f) out.speakers = d[0] & 0x7f;
            if (tag != 3 || length < 3) continue;
            const uint32_t oui = d[0] | d[1] << 8 | d[2] << 16;
            if (oui == 0x000c03) { // HDMI 1.4b
                out.hdmi = true;
                if (length >= 7 && d[6] && d[6] * 5000u > out.maxClock) out.maxClock = d[6] * 5000u;
                if (length >= 8 && d[7] & 0x20) { // its own 4K formats
                    unsigned p = 8 + (d[7] & 0x80 ? 2 : 0) + (d[7] & 0x40 ? 2 : 0) + 1;
                    const unsigned count = p < length ? d[p] >> 5 : 0;
                    static constexpr uint8_t kHdmiVic[] = {0, 95, 94, 93, 98};
                    for (unsigned i = 1; i <= count && p + i < length; ++i)
                        if (d[p + i] && d[p + i] < sizeof kHdmiVic) add(*cta_mode(kHdmiVic[d[p + i]]));
                }
            } else if (oui == 0xc45dd8) { // HDMI Forum
                out.hdmi = true;
                if (length >= 5 && d[4] * 5000u > out.maxClock) out.maxClock = d[4] * 5000u;
                if (length >= 6) out.scdc = d[5] & 0x80;
            }
        }
        for (unsigned at = c[2]; c[2] >= 4 && at + 18 <= 127; at += 18)
            if (detailed_timing(c + at, m)) add(m);
    }
    if (e[35] & 1) add_size(1280, 1024); // established timings; 1280x1024 is listed at 75 Hz, and 60 is easier
    if (e[36] & 8) add_size(1024, 768);
    for (unsigned at = 38; at < 54; at += 2) { // standard timings
        if (e[at] < 2 || (e[at + 1] & 0x3f)) continue; // unused, or not 60 Hz
        const unsigned w = (e[at] + 31) * 8, ratio = e[at + 1] >> 6;
        add_size(w, ratio == 0 ? w * 10 / 16 : ratio == 1 ? w * 3 / 4 : ratio == 2 ? w * 4 / 5 : w * 9 / 16);
    }
    if (!out.scdc && out.maxClock > 340000) out.maxClock = 340000; // above that the link needs scrambling
    if (link) out.maxClock = link;
    for (const Mode &a : all) {
        bool seen = false;
        for (const Mode &b : out.modes)
            seen |= a.hdisplay == b.hdisplay && a.vdisplay == b.vdisplay &&
                    (a.millihertz() + 500) / 1000 == (b.millihertz() + 500) / 1000;
        if (!seen && a.clock <= out.maxClock) out.modes.push_back(a);
    }
    return true;
}

// One picture for several monitors: the largest size that all of them show at 50 Hz or more, and that none has to
// shrink. False if there is none. `out` is that size's mode nearest to 60 Hz on monitors[mine].
inline bool shared_mode(const std::vector<Monitor> &monitors, size_t mine, Mode &out) {
    const auto find = [](const Monitor &t, uint32_t w, uint32_t h) {
        const Mode *best = nullptr;
        const auto off = [](const Mode &m) { return m.millihertz() > 60000 ? m.millihertz() - 60000 : 60000 - m.millihertz(); };
        for (const Mode &m : t.modes)
            if (m.hdisplay == w && m.vdisplay == h && m.millihertz() >= 49500 && (!best || off(m) < off(*best))) best = &m;
        return best;
    };
    const Mode *best = nullptr;
    for (const Mode &m : monitors[mine].modes) {
        bool all = !best || uint32_t(m.hdisplay) * m.vdisplay > uint32_t(best->hdisplay) * best->vdisplay;
        for (const Monitor &t : monitors)
            all = all && (!t.width || (m.hdisplay <= t.width && m.vdisplay <= t.height)) && find(t, m.hdisplay, m.vdisplay);
        if (all) best = find(monitors[mine], m.hdisplay, m.vdisplay);
    }
    if (best) out = *best;
    return best != nullptr;
}

// A first EDID block with `m` as the only mode, for a host that is to run at that size. `e`: the monitor's own first
// block, for its name and identity, or null.
inline void one_mode_edid(const uint8_t *e, const Mode &m, uint8_t out[128]) {
    static constexpr uint8_t kPlain[54] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0x5c, 0xc4, 1, 0, 0, 0, 0, 0, 0, 30, // "WFD"
                                           1, 3, 0x80, 0, 0, 120, 0x0a, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    for (unsigned i = 0; i < 128; ++i) out[i] = i < 54 ? (e ? e[i] : kPlain[i]) : 0;
    // Pectin and macOS take equal IDs for the same monitor and keep its size: the serial number differs by size.
    const uint32_t size = m.hdisplay | uint32_t(m.vdisplay) << 16;
    for (unsigned i = 0; i < 4; ++i) out[12 + i] ^= uint8_t(size >> 8 * i);
    out[24] = uint8_t((out[24] | 2) & ~1); // the first timing is the preferred one; no others by formula
    for (unsigned i = 35; i < 54; ++i) out[i] = i < 38 ? 0 : 1; // no established and standard timings
    const uint32_t hbl = m.htotal - m.hdisplay, vbl = m.vtotal - m.vdisplay;
    const uint32_t hso = m.hsync_start - m.hdisplay, hsw = m.hsync_end - m.hsync_start;
    const uint32_t vso = m.vsync_start - m.vdisplay, vsw = m.vsync_end - m.vsync_start, clock = m.clock / 10;
    const uint8_t d[12] = {uint8_t(clock), uint8_t(clock >> 8),
                           uint8_t(m.hdisplay), uint8_t(hbl), uint8_t((m.hdisplay >> 8) << 4 | hbl >> 8),
                           uint8_t(m.vdisplay), uint8_t(vbl), uint8_t((m.vdisplay >> 8) << 4 | vbl >> 8),
                           uint8_t(hso), uint8_t(hsw), uint8_t(vso << 4 | (vsw & 15)),
                           uint8_t((hso >> 8) << 6 | (hsw >> 8) << 4 | (vso >> 4) << 2 | vsw >> 4)};
    for (unsigned i = 0; i < 12; ++i) out[54 + i] = d[i];
    if (e)
        for (unsigned i = 66; i < 69; ++i) out[i] = e[i]; // the picture's size in mm
    out[71] = uint8_t(0x18 | (m.nvsync ? 0 : 4) | (m.nhsync ? 0 : 2));
    for (unsigned at = 72; at < 126; at += 18) out[at + 3] = 0x10; // unused
    for (unsigned from = 54, at = 72; e && from < 126; from += 18) // name and serial number
        if (!e[from] && !e[from + 1] && (e[from + 3] == 0xfc || e[from + 3] == 0xff) && at < 126) {
            for (unsigned i = 0; i < 18; ++i) out[at + i] = e[from + i];
            at += 18;
        }
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + out[i]);
    out[127] = uint8_t(-sum);
}

} // namespace windfall
