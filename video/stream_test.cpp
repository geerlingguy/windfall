// SPDX-License-Identifier: MIT
// Checks stream.hpp with headers written by hand: what encoders at hand don't make. The expected references follow from
// ITU-T H.264 (8.2) and H.265 (8.3). Built and run by ci/video_stream.sh.
#include <cstdio>
#include <string>

#include "stream.hpp"

using namespace windfall::video;
using windfall::vcn::Bits;

namespace {

int g_failed = 0;
void expect(const char *what, const std::string &got, const std::string &want) {
    if (got == want) return;
    printf("FAIL: %s\n  got  %s\n  want %s\n", what, got.c_str(), want.c_str()), ++g_failed;
}

std::vector<uint8_t> nal(std::initializer_list<uint8_t> header, Bits b) {
    b.trailing();
    std::vector<uint8_t> out(header);
    unsigned zeros = 0;
    for (const uint8_t v : b.bytes()) {
        if (zeros >= 2 && v <= 3) out.push_back(3), zeros = 0;
        out.push_back(v), zeros = v ? 0 : zeros + 1;
    }
    return out;
}
Stream::Result feed(Stream &s, const std::vector<uint8_t> &unit, Picture &p) {
    std::vector<uint8_t> slices;
    const auto r = s.picture({{unit.data(), unit.size()}}, p, slices);
    if (r == Stream::READY && (slices.size() % 128 || memcmp(&slices[3], unit.data(), unit.size()) || p.bytes != slices.size()))
        printf("FAIL: the slices\n"), ++g_failed;
    return r;
}

struct Avc {
    AvcStream s;
    uint32_t pocType;
    explicit Avc(uint32_t type, uint32_t references) : pocType(type) {
        Bits b;
        b.u(66, 8), b.u(0, 8), b.u(40, 8), b.ue(0), b.ue(0), b.ue(type); // frame_num has 4 bits
        if (!type) b.ue(0);
        if (type == 1) b.u(0, 1), b.se(-1), b.se(1), b.ue(2), b.se(4), b.se(6); // offsets of 4 and 6, 1 less without a reference
        b.ue(references), b.u(1, 1), b.ue(9), b.ue(9), b.u(1, 1), b.u(1, 1), b.u(1, 1);
        b.ue(1), b.ue(2), b.ue(0), b.ue(3), b.u(0, 1);
        const auto sps = nal({0x67}, b);
        s.parameters({sps.data(), sps.size()});
        Bits q;
        q.ue(0), q.ue(0), q.u(0, 2), q.ue(0), q.ue(0), q.ue(0), q.u(0, 3), q.se(0), q.se(0), q.se(0), q.u(0, 3);
        const auto pps = nal({0x68}, q);
        s.parameters({pps.data(), pps.size()});
    }
    // `marking`: memory_management_control_operations and their operands
    std::string picture(uint32_t frameNum, uint32_t lsb, bool reference, std::initializer_list<uint32_t> marking = {}, bool idr = false, bool longTerm = false) {
        Bits b;
        b.ue(0), b.ue(idr ? 7 : 5), b.ue(0), b.u(frameNum, 4);
        if (idr) b.ue(0);
        if (!pocType) b.u(lsb, 4);
        if (pocType == 1) b.se(0);
        if (!idr) b.u(0, 1), b.u(0, 1); // the usual count and list
        if (idr) b.u(0, 1), b.u(longTerm, 1);
        else if (reference) {
            b.u(marking.size() > 0, 1);
            for (const uint32_t v : marking) b.ue(v);
            if (marking.size()) b.ue(0);
        }
        b.se(0), b.u(0x5a5a, 16);
        Picture p;
        const auto r = feed(s, nal({uint8_t((reference ? 0x60 : 0) | (idr ? 5 : 1))}, b), p);
        if (r) return "result " + std::to_string(r);
        std::string out = std::to_string(p.avc.poc[0]) + ":";
        uint32_t used = 1u << p.slot;
        for (uint32_t i = 0; i < p.avc.references; ++i) {
            const bool missing = p.avc.missing >> i & 1;
            out += (p.avc.slots[i] & 0x80 ? " L" : missing ? " ?" : " ") + std::to_string(p.avc.frameNums[i]);
            if (used >> (p.avc.slots[i] & 0x7f) & 1 && !missing) out += " shares a surface";
            if (!missing) used |= 1u << (p.avc.slots[i] & 0x7f);
        }
        return out;
    }
};

struct Hevc {
    HevcStream s;
    Hevc() {
        Bits b;
        b.u(0, 4), b.u(0, 3), b.u(1, 1);
        b.u(1, 8), b.u(0x60000000, 32), b.u(0, 32), b.u(0, 16), b.u(93, 8); // Main
        b.ue(0), b.ue(1), b.ue(416), b.ue(240), b.u(1, 1), b.ue(0), b.ue(3), b.ue(0), b.ue(2); // 410x236 of it
        b.ue(0), b.ue(0), b.ue(0), b.u(1, 1), b.ue(4), b.ue(2), b.ue(0); // 4 bits of the order, 5 surfaces
        b.ue(0), b.ue(3), b.ue(0), b.ue(3), b.ue(0), b.ue(0), b.u(0, 1), b.u(0, 1), b.u(1, 1), b.u(0, 1);
        b.ue(2);
        b.ue(2), b.ue(1), b.ue(0), b.u(1, 1), b.ue(1), b.u(1, 1), b.ue(1), b.u(1, 1); // -1 -3 | 2
        b.u(1, 1), b.u(1, 1), b.ue(0); // the second from the first, 1 less
        b.u(1, 1), b.u(0, 1), b.u(1, 1), b.u(1, 1), b.u(1, 1); // -2, -4 (not used), 1, and the picture it is from: -1
        b.u(1, 1), b.ue(0), b.u(1, 1), b.u(0, 1), b.u(0, 1); // long-term ones, none listed
        const auto sps = nal({33 << 1, 1}, b);
        s.parameters({sps.data(), sps.size()});
        Bits q;
        q.ue(0), q.ue(0), q.u(0, 2), q.u(0, 3), q.u(0, 2), q.ue(0), q.ue(0), q.se(0), q.u(0, 3), q.se(0), q.se(0), q.u(0, 4);
        q.u(1, 1), q.u(0, 1), q.ue(2), q.ue(1), q.u(1, 1), q.u(1, 1); // three columns, two rows
        q.u(0, 1), q.u(0, 1), q.u(0, 1), q.u(0, 1), q.ue(0), q.u(0, 2);
        const auto pps = nal({34 << 1, 1}, q);
        s.parameters({pps.data(), pps.size()});
    }
    Picture p;
    // `set`: one of the parameter set's, or 2 for one of the slice's own: the picture before. `longLsb`: a long-term one
    std::string picture(uint32_t type, uint32_t lsb, uint32_t set = 0, int longLsb = -1) {
        Bits b;
        const bool idr = type == 19;
        b.u(1, 1);
        if (type >= 16) b.u(0, 1);
        b.ue(0), b.ue(type >= 16 ? 2 : 1);
        if (!idr) {
            b.u(lsb, 4), b.u(set < 2, 1);
            if (set < 2) b.u(set, 1);
            else b.u(0, 1), b.ue(1), b.ue(0), b.ue(0), b.u(1, 1);
            b.ue(longLsb >= 0);
            if (longLsb >= 0) b.u(uint32_t(longLsb), 4), b.u(1, 1), b.u(0, 1);
        }
        b.u(0x5a5a, 16);
        const auto r = feed(s, nal({uint8_t(type << 1), 1}, b), p);
        if (r) return "result " + std::to_string(r);
        const auto &m = p.hevc;
        std::string out = std::to_string(m.poc) + ":";
        for (const uint8_t *list : {m.before, m.after, m.longTerm}) {
            for (uint32_t i = 0; i < 8 && list[i] != 0xff; ++i) out += " " + std::to_string(m.pocs[list[i]]) + (m.slots[list[i]] == p.slot ? "!" : "");
            out += list == m.longTerm ? "" : " |";
        }
        return out;
    }
};

} // namespace

int main() {
    {
        Avc a(0, 3); // long-term references and the operations on them
        expect("IDR", a.picture(0, 0, true, {}, true), "0:");
        expect("P", a.picture(1, 2, true), "2: 0");
        expect("it makes picture 0 a long-term one", a.picture(2, 4, true, {4, 2, 3, 1, 0}), "4: 1 0");
        expect("which comes last", a.picture(3, 6, true), "6: 2 1 L0");
        expect("and stays; the oldest other one went", a.picture(4, 8, false), "8: 3 2 L0");
        expect("not a reference itself, and one goes", a.picture(4, 10, true, {1, 0}), "10: 3 2 L0");
        expect("then", a.picture(5, 12, true, {2, 0, 6, 1}), "12: 4 2 L0");
        expect("now this one is the long-term one", a.picture(6, 14, true, {5}), "14: 4 2 L1");
        expect("a new start without an IDR picture", a.picture(1, 2, true), "2: 0");
        expect("the order goes past its bits", a.picture(2, 10, true), "10: 1 0");
        expect("and on", a.picture(3, 2, true), "18: 2 1 0");
        expect("frames 4 and 5 are missing", a.picture(6, 8, true), "24: ?5 ?4 3");
        expect("a long-term IDR picture", a.picture(0, 0, true, {}, true, true), "0:");
        expect("after it", a.picture(1, 2, true), "2: L0");
    }
    {
        Avc a(1, 2);
        expect("order 1: IDR", a.picture(0, 0, true, {}, true), "0:");
        expect("order 1: +4", a.picture(1, 0, true), "4: 0");
        expect("order 1: +6", a.picture(2, 0, true), "10: 1 0");
        expect("order 1: +4, and 1 less", a.picture(3, 0, false), "9: 2 1");
        expect("order 1: +4", a.picture(3, 0, true), "14: 2 1");
    }
    {
        Avc a(2, 1);
        expect("order 2: IDR", a.picture(0, 0, true, {}, true), "0:");
        for (uint32_t i = 1; i < 16; ++i) a.picture(i, 0, true);
        expect("order 2: frame_num starts again", a.picture(0, 0, true), "32: 15");
        expect("order 2: not a reference", a.picture(1, 0, false), "33: 0");
    }
    {
        AvcStream s;
        Picture p;
        expect("no parameter sets", std::to_string(feed(s, {0x65, 0x88, 0x80, 0x40}, p)), std::to_string(Stream::BAD));
    }
    {
        Hevc h;
        expect("leading pictures without their start", h.picture(1, 1), "result 2");
        expect("CRA first", h.picture(21, 8), "8: | |");
        expect("its RASL picture", h.picture(8, 6, 2), "result 1");
        expect("P", h.picture(1, 9, 2), "9: 8 | |");
        expect("a set of the parameter set's", h.picture(1, 11, 0, 9), "11: 10 8 | 13 | 9"); // 10 and 13 are lost
        CodedFormat f;
        Crop c;
        const bool usable = h.s.format(f, c);
        expect("format", std::to_string(usable) + " " + std::to_string(f.width) + "x" + std::to_string(f.height) + " " +
                             std::to_string(f.slots) + " " + std::to_string(c.width) + "x" + std::to_string(c.height), "1 416x240 5 410x236");
        expect("columns and rows", std::to_string(h.p.hevc.columns[0]) + " " + std::to_string(h.p.hevc.columns[1]) + " " +
                             std::to_string(h.p.hevc.columns[2]) + ", " + std::to_string(h.p.hevc.rows[0]) + " " + std::to_string(h.p.hevc.rows[1]), "1 1 2, 1 1");
    }
    {
        Hevc h;
        expect("IDR", h.picture(19, 0), "0: | |");
        expect("P", h.picture(1, 1, 2), "1: 0 | |");
        expect("the bits of its own set", std::to_string(h.p.hevc.setBits), "7");
        h.picture(1, 2, 2);
        expect("a derived set", h.picture(1, 6, 1), "6: 5 4 | 7 |");
        expect("the nearest one for those that are lost", std::to_string(h.p.hevc.slots[0]) + " " + std::to_string(h.p.hevc.slots[2]), "0 0");
        h.s.reset();
        expect("after a cut", h.picture(1, 7), "result 2");
    }
    if (!g_failed) printf("The stream reader passes\n");
    return g_failed != 0;
}
