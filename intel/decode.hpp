// SPDX-License-Identifier: MIT
// What the video engines of a Xe2 card are told, for the pictures that video/stream.hpp describes: H.264, and HEVC with 8 or 10
// bits. Portable, without any access to a card.
// The commands follow Mesa's genX_cmd_video.c and genxml (MIT), also an older version that reads HEVC's slice headers by itself as
// this does, and Intel's media-driver (MIT): decode_avc_picture_packet.cpp, decode_hevc_slice_packet.cpp, decode_hevc_tile_coding.cpp.
#pragma once
#include "../video/stream.hpp"

#include <algorithm>
#include <initializer_list>

namespace windfall::intel {

// Commands of the video engines. Each starts with its number and its length; what isn't set is 0
struct VideoCommands {
    std::vector<uint32_t> words;
    VideoCommands() = default;
    explicit VideoCommands(std::vector<uint32_t> w) : words(std::move(w)) {}
    void raw(std::initializer_list<uint32_t> all) { words.insert(words.end(), all); }
    void begin(uint32_t number, uint32_t length) { at_ = words.size(), words.resize(at_ + length), words[at_] = number << 16 | (length - 2); }
    uint32_t &operator[](uint32_t i) { return words[at_ + i]; }
    void address(uint32_t i, uint64_t a) { (*this)[i] = uint32_t(a), (*this)[i + 1] = uint32_t(a >> 32); }
    void buffer(uint32_t i, uint64_t a, uint32_t attributes) { address(i, a), (*this)[i + 2] = attributes; }
    void bytes(uint32_t i, const uint8_t *from, uint32_t count) { memcpy(&(*this)[i], from, count); }

private:
    size_t at_ = 0;
};

// Sizes in bytes, and offsets in the session's VRAM. Surfaces are NV12 or P010 in tiles of 4 KiB (Tile4: 128 bytes by 32 lines)
struct DecodeLayout {
    uint32_t pitch, rows;        // of a surface: bytes, and the lines before its second plane starts
    uint32_t surface, vectors;   // one of each for every slot
    uint32_t scratch[9];         // where the engine's own memory starts, see frame()
    uint64_t surfaces, total;

    explicit DecodeLayout(const vcn::CodedFormat &f) {
        using vcn::align;
        pitch = align(f.width * (f.bits > 8 ? 2 : 1), 128), rows = align(f.height, 64);
        surface = align(pitch * rows / 2 * 3, 0x10000);
        vectors = align((f.hevc ? align(f.width, 64) / 32 * (align(f.height, 64) / 32) * 64 : align(f.width, 32) / 16 * (align(f.height, 32) / 16) * 128) * 2, 0x1000);
        uint32_t at = 0;
        // Mesa's get_h264_video_mem_size and get_h265_video_mem_size, four times as much: no page fault tells when it's too little
        const auto take = [&](uint32_t i, uint32_t lines) { scratch[i] = at, at += align(lines * 64 * 4, 0x1000); };
        if (f.hevc) {
            const uint32_t shift = f.bits > 8 ? 2 : 3, w = f.width, h = f.height, wide = (w + 63) / 64, high = (h + 63) / 64;
            take(0, align(w, 32) >> shift), take(1, align(w, 32) >> shift), take(2, align(h + 6 * high, 32) >> shift);
            take(3, ((w + 15) / 16 * 188 + wide * 9 + 1023) / 512), take(4, ((w + 15) / 16 * 172 + wide * 9 + 1023) / 512), take(5, ((h + 15) / 16 * 176 + high * 89 + 1023) / 512);
            take(6, align(w / 2 + wide * 3, 16) >> shift), take(7, align(w / 2 + wide * 6, 16) >> shift), take(8, align(h / 2 + high * 6, 16) >> shift);
        } else {
            const uint32_t w = f.width / 16;
            take(0, w), take(1, w * 4), take(2, w * 2), take(3, w * 2);
        }
        surfaces = align(at, 0x10000);
        total = surfaces + uint64_t(surface + vectors) * f.slots;
    }
};

// What H.265 (7.3.6) has in a slice segment's header behind what stream.hpp reads
struct HevcSlice {
    uint32_t type = 2; // 0 B, 1 P, 2 I
    bool first = false, dependent = false, temporal = false, saoLuma = false, saoChroma = false, zeroL1 = false, cabacInit = false, fromL0 = true;
    bool filterOff = false, filterAcross = false;
    uint32_t address = 0, active[2] = {}, collocated = 0, mergeCandidates = 5;
    uint8_t entry[2][16] = {}; // the lists, as indices of HevcMessage::slots
    bool longTerm[2][16] = {};
    bool weighted = false;
    uint32_t lumaShift = 0, chromaShift = 0;
    int32_t weight[2][16][3] = {}, offset[2][16][3] = {}; // luma, Cb, Cr
    int32_t qp = 0, cb = 0, cr = 0, beta = 0, tc = 0;
    std::vector<uint32_t> parts; // where the next tiles or rows of blocks start: bytes from one to the next
    uint32_t header = 0, coded = 0; // its bytes with the two of the NAL unit: without, and with those that only prevent start codes

    // u: the unit, without its start code. `before`: the slice segment before this one, for what a dependent one leaves out
    bool read(const video::Unit &u, const vcn::Picture &p, const HevcSlice &before, uint32_t blocks) {
        const vcn::HevcMessage &m = p.hevc;
        const auto sps = [&](unsigned bit) { return m.spsFlags >> bit & 1; };
        const auto pps = [&](unsigned bit) { return m.ppsFlags >> bit & 1; };
        if (u.bytes < 3) return false;
        const uint32_t kind = u.data[0] >> 1 & 63;
        video::BitReader b(u.data + 2, u.bytes - 2, 8192);
        const bool isFirst = b.flag();
        if (kind >= 16 && kind <= 23) b.flag();
        b.ue();
        bool isDependent = false;
        uint32_t at = 0;
        if (!isFirst) {
            if (pps(0)) isDependent = b.flag();
            at = b.u(width_of(blocks));
        }
        if (isDependent) *this = before;
        first = isFirst, dependent = isDependent, address = at, parts.clear();
        if (at >= blocks) return false;
        if (!dependent) {
            b.skip(m.extraSliceBits);
            type = b.ue();
            if (type > 2) return false;
            b.skip(p.headerBits);
            if (sps(6) && kind != 19 && kind != 20) temporal = b.flag();
            if (sps(2)) saoLuma = b.flag(), saoChroma = b.flag();
            if (type != 2 && !lists(b, m, pps(18), pps(3), type == 1 ? pps(8) : pps(9))) return false;
            qp = 26 + m.qp + b.se();
            if (pps(7)) cb = b.se(), cr = b.se();
            const bool changed = pps(16) && b.flag();
            filterOff = pps(17), beta = m.beta, tc = m.tc;
            if (changed && !(filterOff = b.flag())) beta = b.se(), tc = b.se();
            filterAcross = pps(15);
            if (filterAcross && (saoLuma || saoChroma || !filterOff)) filterAcross = b.flag();
        }
        if (pps(11) || pps(12)) {
            const uint32_t count = b.ue();
            if (count > 22 * 272) return false;
            if (const uint32_t bits = count ? b.ue() + 1 : 0; bits <= 32)
                for (uint32_t i = 0; i < count; ++i) parts.push_back(b.u(bits) + 1);
        }
        if (pps(19)) b.skip(b.ue() * size_t(8));
        header = 2 + uint32_t(b.at() / 8 + 1); // with the bit that aligns
        coded = 2;
        for (uint32_t zeros = 0, left = header - 2; left && coded < u.bytes; ++coded) {
            const uint8_t v = u.data[coded];
            if (zeros >= 2 && v == 3) zeros = 0;
            else zeros = v ? 0 : zeros + 1, --left;
        }
        return b.good() && coded < u.bytes;
    }
    static unsigned width_of(uint32_t count) { // Ceil(Log2(count))
        unsigned n = 0;
        while ((1u << n) < count) ++n;
        return n;
    }

private:
    bool lists(video::BitReader &b, const vcn::HevcMessage &m, bool changes, bool init, bool weights) {
        const bool two = type == 0;
        active[0] = m.active0 + 1u, active[1] = two ? m.active1 + 1u : 0;
        if (b.flag()) {
            active[0] = b.ue() + 1;
            if (two) active[1] = b.ue() + 1;
        }
        if (active[0] > 15 || active[1] > 15) return false;
        struct Entry { uint8_t index; bool longTerm; };
        std::vector<Entry> all[2];
        for (const unsigned l : {0u, 1u}) {
            const uint8_t *const order[] = {l ? m.after : m.before, l ? m.before : m.after, m.longTerm};
            for (const uint8_t *from : order)
                for (unsigned i = 0; i < 8; ++i)
                    if (from[i] < 8 && m.slots[from[i]] != 0x7f) all[l].push_back({from[i], from == m.longTerm});
        }
        const uint32_t count = uint32_t(all[0].size());
        if (!count) return false;
        for (const unsigned l : {0u, 1u}) {
            if (l && !two) break;
            const bool own = changes && count > 1 && b.flag();
            for (uint32_t i = 0; i < active[l]; ++i) {
                const uint32_t n = own ? b.u(width_of(count)) : i % count;
                if (n >= count) return false;
                entry[l][i] = all[l][n].index, longTerm[l][i] = all[l][n].longTerm;
            }
        }
        if (two) zeroL1 = b.flag();
        if (init) cabacInit = b.flag();
        if (temporal) {
            if (two) fromL0 = b.flag();
            if (active[!fromL0] > 1) collocated = b.ue();
            if (collocated >= active[!fromL0]) return false;
        }
        if ((weighted = weights)) {
            lumaShift = b.ue(), chromaShift = uint32_t(int32_t(lumaShift) + b.se());
            if (lumaShift > 7 || chromaShift > 7) return false;
            for (const unsigned l : {0u, 1u}) {
                const uint32_t luma = active[l] ? b.u(active[l]) : 0, chroma = active[l] ? b.u(active[l]) : 0;
                for (uint32_t i = 0, bit = active[l]; i < active[l]; ++i) {
                    --bit;
                    if (luma >> bit & 1) weight[l][i][0] = b.se(), offset[l][i][0] = b.se();
                    if (!(chroma >> bit & 1)) continue;
                    for (const unsigned c : {1u, 2u}) { // 7-56
                        weight[l][i][c] = b.se();
                        const int32_t delta = b.se(), w = (1 << chromaShift) + weight[l][i][c];
                        offset[l][i][c] = std::clamp(128 + delta - (128 * w >> chromaShift), -128, 127);
                    }
                }
            }
        }
        mergeCandidates = 5 - b.ue();
        return mergeCandidates >= 1 && mergeCandidates <= 5;
    }
};

// One decoding session
class Decode {
public:
    struct Buffers { uint64_t session, bitstream; }; // as the engine sees them: DecodeLayout::total bytes of VRAM, and the slices, at whole 4 KiB
    Decode(const vcn::CodedFormat &f, uint32_t mocs) : f_(f), l_(f), mocs_(mocs << 1) {}
    const DecodeLayout &layout() const { return l_; }
    uint64_t surface(uint64_t session, uint32_t slot) const { return session + l_.surfaces + uint64_t(slot) * l_.surface; }

    // Without an end. Empty: the picture doesn't fit the session. `bitstream`: the slices as video/stream.hpp makes them
    std::vector<uint32_t> frame(const Buffers &b, const vcn::Picture &p, const uint8_t *bitstream) const {
        if (p.slot >= f_.slots || !p.bytes) return {};
        std::vector<video::Unit> units;
        uint32_t bytes = p.bytes;
        while (bytes && !bitstream[bytes - 1]) --bytes; // no NAL unit ends with a zero
        for (uint32_t i = 0; i + 3 < bytes; ++i)
            if (!bitstream[i] && !bitstream[i + 1] && bitstream[i + 2] == 1) {
                if (!units.empty()) units.back().bytes = size_t(bitstream + i - units.back().data);
                units.push_back({bitstream + i + 3, bytes - i - 3}), i += 2;
            }
        for (video::Unit &u : units)
            while (u.bytes && !u.data[u.bytes - 1]) --u.bytes; // belongs to the next start code
        if (units.empty()) return {};
        VideoCommands c;
        c.raw({MI_FLUSH_DW | 1 << 7 | 3, 0, 0, 0, 0}); // Video Pipeline Cache Invalidate
        c.raw({MI_FORCE_WAKEUP, (f_.hevc ? 1u << 8 : 1u << 9) | 0x300u << 16}); // that codec's power, and only that
        if (!(f_.hevc ? hevc(c, b, p, units, bitstream) : avc(c, b, p, units, bitstream))) return {};
        return std::move(c.words);
    }

private:
    static constexpr uint32_t MI_FLUSH_DW = 0x26 << 23, MI_FORCE_WAKEUP = 0x1d << 23, MFX_WAIT = 0x68000100; // and it stalls
    uint64_t vectors(uint64_t session, uint32_t slot) const { return session + l_.surfaces + uint64_t(f_.slots) * l_.surface + uint64_t(slot) * l_.vectors; }

    bool avc(VideoCommands &c, const Buffers &b, const vcn::Picture &p, const std::vector<video::Unit> &units, const uint8_t *bitstream) const {
        const vcn::AvcMessage &a = p.avc;
        const auto sps = [&](unsigned bit) { return a.spsFlags >> bit & 1; };
        const auto pps = [&](unsigned bit) { return a.ppsFlags >> bit & 1; };
        uint32_t references = 0;
        for (const uint8_t slot : a.slots) {
            if (slot == 0xff) continue;
            if ((slot & 0x7f) >= f_.slots) return false;
            ++references;
        }
        const uint32_t wide = f_.width / 16, high = f_.height / 16;

        c.raw({MFX_WAIT});
        c.begin(0x7000, 5); // MFX_PIPE_MODE_SELECT: H.264, decode, after the deblocking filter, short slice headers
        c[1] = 2 | 1 << 9;
        c.raw({MFX_WAIT});
        c.begin(0x7001, 6); // MFX_SURFACE_STATE
        c[2] = (f_.width - 1) << 4 | (f_.height - 1) << 18;
        c[3] = 1 | 1 << 1 | (l_.pitch - 1) << 3 | 1 << 27 | 4u << 28; // tiles of Y's order, both halves of chroma together, 4:2:0
        c[4] = c[5] = l_.rows;
        c.begin(0x7002, 65); // MFX_PIPE_BUF_ADDR_STATE
        for (const uint32_t i : {3u, 9u, 12u, 51u, 54u, 57u, 60u, 64u}) c[i] = mocs_;
        c.buffer(4, surface(b.session, p.slot), mocs_);
        c.buffer(13, b.session + l_.scratch[0], mocs_), c.buffer(16, b.session + l_.scratch[1], mocs_);
        for (uint32_t i = 0; i < 16; ++i) // one that isn't there points somewhere harmless
            c.address(19 + 2 * i, surface(b.session, a.slots[i] == 0xff ? p.slot : a.slots[i] & 0x7f));
        c.begin(0x7003, 26); // MFX_IND_OBJ_BASE_ADDR_STATE
        for (const uint32_t i : {8u, 13u, 18u, 23u}) c[i] = mocs_;
        c.buffer(1, b.bitstream, mocs_);
        c.begin(0x7004, 10); // MFX_BSP_BUF_BASE_ADDR_STATE
        c.buffer(1, b.session + l_.scratch[2], mocs_), c.buffer(4, b.session + l_.scratch[3], mocs_), c[9] = mocs_;
        c.begin(0x7126, 27); // MFD_AVC_DPB_STATE
        for (uint32_t i = 0; i < 16; ++i) {
            if (a.slots[i] == 0xff) continue;
            c[1] |= (a.missing >> i & 1u) << i | (a.slots[i] >> 7 & 1u) << (16 + i);
            c[2] |= 3u << 2 * i; // both fields
            c[3 + i / 2] |= (a.frameNums[i] & 0xffff) << i % 2 * 16;
        }
        c.begin(0x7125, 10); // MFD_AVC_PICID_STATE: a name for each that stays the same from picture to picture
        for (uint32_t i = 0; i < 16; ++i) c[2 + i / 2] |= (a.slots[i] == 0xff ? 0xffffu : a.slots[i] & 0x7fu) << i % 2 * 16;
        c.begin(0x7100, 21); // MFX_AVC_IMG_STATE
        c[1] = wide * high, c[2] = (wide - 1) | (high - 1) << 16;
        c[3] = (a.ppsFlags >> 4 & 3) << 10 | pps(6) << 12 | (uint32_t(a.cbOffset) & 31) << 16 | (uint32_t(a.crOffset) & 31) << 24;
        c[4] = 1 << 2 | pps(0) << 3 | sps(0) << 4 | pps(2) << 5 | (p.flags & vcn::Picture::REFERENCE ? 0u : 1u << 6) | pps(8) << 7 | uint32_t(a.chromaFormat & 3) << 10;
        c[5] = 1 << 27; // no trellis quantization of chroma
        c[13] = uint8_t(a.qp) | (a.active0 + 1u) << 8 | (a.active1 + 1u) << 16 | references << 24;
        c[14] = pps(7) | sps(3) << 1 | uint32_t(a.pocType) << 2 | pps(1) << 11 | pps(3) << 15 | uint32_t(a.frameNumBits) << 16 | uint32_t(a.pocBits) << 24;
        c[15] = (a.frameNum & 0xffff) << 16;
        for (uint32_t k = 0; k < 4; ++k) { // MFX_QM_STATE: 4x4 intra, inter, 8x8 intra, inter
            c.begin(0x7007, 18);
            c[1] = k;
            if (k < 2) c.bytes(2, p.lists.small[3 * k], 48);
            else c.bytes(2, p.lists.medium[k - 2], 64);
        }
        c.begin(0x7102, 71); // MFX_AVC_DIRECTMODE_STATE
        for (uint32_t i = 0; i < 16; ++i) {
            const bool there = a.slots[i] != 0xff;
            c.address(1 + 2 * i, vectors(b.session, there ? a.slots[i] & 0x7f : p.slot));
            if (there) c[37 + 2 * i] = uint32_t(a.pocs[i][0]), c[38 + 2 * i] = uint32_t(a.pocs[i][1]);
        }
        c[33] = mocs_;
        c.buffer(34, vectors(b.session, p.slot), mocs_);
        c[69] = uint32_t(a.poc[0]), c[70] = uint32_t(a.poc[1]);

        const auto place = [&](uint32_t i, const video::Unit &u) { c[i] = uint32_t(u.bytes), c[i + 1] = uint32_t(u.data - bitstream); };
        for (size_t i = 0; i < units.size(); ++i) {
            const bool last = i + 1 == units.size();
            if (!last) c.begin(0x7127, 4), place(1, units[i + 1]); // MFD_AVC_SLICEADDR: the next one, for where this ends
            c.begin(0x7128, 7);                                    // MFD_AVC_BSD_OBJECT
            place(1, units[i]);
            c[4] = uint32_t(last) << 3 | 1 << 7; // Fix Prev MB Skipped
            c[5] = 1 | 1 << 1 | 1u << 31;        // what is wrong is made up from its surroundings
        }
        return true;
    }

    bool hevc(VideoCommands &c, const Buffers &b, const vcn::Picture &p, const std::vector<video::Unit> &units, const uint8_t *bitstream) const {
        const vcn::HevcMessage &m = p.hevc;
        const auto sps = [&](unsigned bit) { return m.spsFlags >> bit & 1; };
        const auto pps = [&](unsigned bit) { return m.ppsFlags >> bit & 1; };
        const uint32_t minBlock = m.minBlock + 3u, block = 1u << (minBlock + m.blockRange);
        const uint32_t wide = (f_.width + block - 1) / block, high = (f_.height + block - 1) / block;
        for (const uint8_t slot : m.slots)
            if (slot != 0x7f && slot >= f_.slots) return false;
        // Where tiles start, in coding tree blocks. The message has all sizes but the last
        const uint32_t columns = pps(11) ? m.tileColumns + 1u : 1, rows = pps(11) ? m.tileRows + 1u : 1;
        if (columns > 20 || rows > 22) return false;
        std::array<uint32_t, 23> left{}, top{};
        for (uint32_t i = 1; i < columns; ++i) left[i] = left[i - 1] + m.columns[i - 1] + 1;
        for (uint32_t i = 1; i < rows; ++i) top[i] = top[i - 1] + m.rows[i - 1] + 1;
        if (left[columns - 1] >= wide || top[rows - 1] >= high) return false;
        left[columns] = wide, top[rows] = high;
        const auto tile_of = [&](uint32_t address) {
            uint32_t x = columns - 1, y = rows - 1;
            while (left[x] > address % wide) --x;
            while (top[y] > address / wide) --y;
            return y * columns + x;
        };
        const auto start_of = [&](uint32_t tile) { return top[tile / columns] * wide + left[tile % columns]; };

        c.begin(0x738a, 3), c[1] = 1; // VD_CONTROL_STATE: Pipeline Initialization
        c.raw({MFX_WAIT});
        c.begin(0x7380, 7); // HCP_PIPE_MODE_SELECT: HEVC, decode
        c.raw({MFX_WAIT});
        for (const uint32_t reference : {0u, 1u}) { // HCP_SURFACE_STATE
            c.begin(0x7381, 5);
            c[1] = (l_.pitch - 1) | (reference ? 5u : 0u) << 28;
            c[2] = l_.rows | (f_.bits > 8 ? kP010 : 4u) << 27;
            c[3] = 0xffff;
        }
        c.begin(0x7382, 121); // HCP_PIPE_BUF_ADDR_STATE
        constexpr uint32_t kTiles = 3 << 13; // as Mesa has it on all cards since Alchemist
        for (const uint32_t i : {36u, 56u, 59u, 62u, 65u, 82u, 85u, 88u, 91u, 94u, 97u, 100u, 103u, 106u, 109u, 112u, 115u, 118u}) c[i] = mocs_;
        c.buffer(1, surface(b.session, p.slot), mocs_ | kTiles);
        for (uint32_t i = 0; i < 9; ++i) c.buffer(4 + 3 * i, b.session + l_.scratch[i], mocs_);
        c.buffer(31, vectors(b.session, p.slot), mocs_);
        for (uint32_t i = 0; i < 8; ++i) { // the first ones are those that this picture uses
            const uint32_t slot = m.slots[i] == 0x7f ? p.slot : m.slots[i];
            c.address(37 + 2 * i, surface(b.session, slot)), c.address(66 + 2 * i, vectors(b.session, slot));
        }
        c[53] = mocs_ | kTiles;
        c.begin(0x7383, 29); // HCP_IND_OBJ_BASE_ADDR_STATE
        for (const uint32_t i : {8u, 11u, 16u, 19u, 22u, 25u, 28u}) c[i] = mocs_;
        c.buffer(1, b.bitstream, mocs_), c.address(4, b.bitstream + vcn::align(p.bytes, 4096));
        for (uint32_t size = 0; size < 4; ++size) // HCP_QM_STATE
            for (uint32_t i = 0; i < (size < 3 ? 6u : 2u); ++i) {
                const uint32_t inter = size < 3 ? i / 3 : i, color = size < 3 ? i % 3 : 0;
                const uint8_t *const from = !size ? p.lists.small[i] : size == 1 ? p.lists.medium[i] : size == 2 ? p.lists.large[i] : p.lists.huge[i];
                c.begin(0x7384, 18);
                c[1] = inter | size << 1 | color << 3 | (size == 2 ? sps(0) ? m.dc16[i] : 16u : size == 3 ? sps(0) ? m.dc32[i] : 16u : 0u) << 5;
                uint8_t list[64];
                memset(list, 16, sizeof list);
                const uint32_t n = size ? 8 : 4;
                if (sps(0)) // from the stream's order: diagonals, each upwards to the right
                    for (uint32_t d = 0, k = 0; d < 2 * n - 1; ++d)
                        for (uint32_t x = 0; x <= d; ++x)
                            if (const uint32_t y = d - x; x < n && y < n) list[y * n + x] = from[k++];
                c.bytes(2, list, n * n);
            }
        c.begin(0x7390, 41); // HCP_PIC_STATE
        c[1] = ((f_.width >> minBlock) - 1) | ((f_.height >> minBlock) - 1) << 16;
        c[2] = (m.minBlock & 3u) | ((m.minBlock + m.blockRange) & 3u) << 2 | (m.minTransform & 3u) << 4 | ((m.minTransform + m.transformRange) & 3u) << 6 |
               (sps(3) ? (m.minPcm & 3u) << 8 | ((m.minPcm + m.pcmRange) & 3u) << 10 : 0) | 1 << 29;
        c[3] = 2 << 20; // the only size of transforms to skip, without range extensions
        c[4] = sps(2) << 3 | sps(3) << 4 | pps(6) << 5 | (m.qpDeltaDepth & 3u) << 6 | sps(4) << 8 | pps(4) << 9 | (m.mergeLevel & 7u) << 10 | pps(2) << 13 |
               pps(14) << 15 | pps(12) << 16 | pps(11) << 17 | pps(9) << 18 | pps(8) << 19 | 1 << 21 | pps(5) << 22 | sps(1) << 23 | pps(10) << 25 | sps(7) << 26;
        c[5] = (uint32_t(m.cbOffset) & 31) | (uint32_t(m.crOffset) & 31) << 5 | (m.intraDepth & 7u) << 10 | (m.interDepth & 7u) << 13 | (m.pcmChromaBits & 15u) << 16 |
               (m.pcmLumaBits & 15u) << 20 | (m.chromaBits & 7u) << 24 | (m.lumaBits & 7u) << 27;
        if (pps(11)) {
            c.begin(0x7391, 17); // HCP_TILE_STATE
            c[1] = (rows - 1) | (columns - 1) << 5;
            for (uint32_t i = 0; i < columns; ++i) c[2 + i / 4] |= (left[i] & 255) << i % 4 * 8, c[13 + i / 16] |= left[i] >> 8 << i % 16 * 2;
            for (uint32_t i = 0; i < rows; ++i) c[7 + i / 4] |= (top[i] & 255) << i % 4 * 8, c[15 + i / 16] |= top[i] >> 8 << i % 16 * 2;
        }

        std::vector<HevcSlice> slices;
        const HevcSlice none;
        for (const video::Unit &u : units) {
            HevcSlice s;
            if (!s.read(u, p, slices.empty() ? none : slices.back(), wide * high) || s.dependent > !slices.empty()) return false;
            if (!slices.empty() && s.address <= slices.back().address && !pps(11)) return false;
            slices.push_back(std::move(s));
        }
        if (slices[0].address) return false; // the engine starts at the first block
        uint32_t whole = 0;                  // where the independent slice segment started
        uint32_t kept = 1u << 15;            // the first collocated picture goes on for slices without one: it may still be read
        bool keeps = false;
        for (size_t i = 0; i < slices.size(); ++i) {
            const HevcSlice &s = slices[i];
            const bool last = i + 1 == slices.size();
            if (!s.dependent) whole = s.address;
            // Each tile in it gets commands of its own
            const uint32_t tile = tile_of(s.address), next = last ? 0 : slices[i + 1].address, end = last ? columns * rows : tile_of(next);
            const uint32_t tiles = std::max(1u, end > tile ? end - tile : 0);
            if (end < tile) return false;
            uint32_t from = 0, used = 0;
            for (uint32_t t = 0; t < tiles; ++t) {
                const bool lastTile = t + 1 == tiles;
                const uint32_t here = t ? start_of(tile + t) : s.address, then = !lastTile ? start_of(tile + t + 1) : next;
                uint32_t bytes = uint32_t(units[i].bytes) - from;
                if (!lastTile) {
                    const uint32_t row = (tile + t) / columns, parts = pps(12) ? top[row + 1] - here / wide : 1;
                    if (used + parts > s.parts.size()) return false;
                    bytes = t ? 0 : s.coded;
                    for (uint32_t k = 0; k < parts; ++k) bytes += s.parts[used++];
                    if (from + uint64_t(bytes) >= units[i].bytes) return false;
                }
                c.begin(0x7394, 13); // HCP_SLICE_STATE
                c[1] = here % wide | here / wide << 16, c[2] = then % wide | then / wide << 16;
                c[3] = s.type | uint32_t(last && lastTile) << 2 | uint32_t(s.qp < 0) << 3 | uint32_t(s.dependent) << 4 | uint32_t(s.temporal) << 5 | uint32_t(std::abs(s.qp)) << 6 |
                       (uint32_t(s.cb) & 31) << 12 | (uint32_t(s.cr) & 31) << 17 | uint32_t(tiles > 1 || end > tile) << 24;
                bool low = s.type != 2;
                for (const unsigned l : {0u, 1u})
                    for (uint32_t k = 0; k < s.active[l]; ++k) low = low && m.pocs[s.entry[l][k]] <= m.poc;
                uint32_t collocated = uint32_t(s.fromL0) << 15;
                if (s.type != 2 && s.temporal) {
                    collocated |= uint32_t(s.entry[!s.fromL0][s.collocated]) << 26;
                    if (!keeps) kept = collocated, keeps = true;
                } else if (keeps) collocated = kept;
                c[4] = uint32_t(s.filterOff) | (uint32_t(s.tc) & 15) << 1 | (uint32_t(s.beta) & 15) << 5 | uint32_t(s.filterAcross) << 10 | uint32_t(s.saoChroma) << 11 |
                       uint32_t(s.saoLuma) << 12 | uint32_t(s.zeroL1) << 13 | uint32_t(low) << 14 | collocated | s.chromaShift << 16 | s.lumaShift << 19 |
                       uint32_t(s.cabacInit) << 22 | (s.mergeCandidates - 1) << 23;
                c[5] = t ? 0 : s.header;
                c[11] = whole % wide | whole / wide << 16;
                for (const unsigned l : {0u, 1u}) {
                    if (!s.active[l]) continue;
                    c.begin(0x7392, 18); // HCP_REF_IDX_STATE
                    c[1] = l | (s.active[l] - 1) << 1;
                    for (uint32_t k = 0; k < s.active[l]; ++k) {
                        const int64_t distance = std::clamp(int64_t(m.poc) - m.pocs[s.entry[l][k]], int64_t(-128), int64_t(127));
                        c[2 + k] = uint8_t(distance) | uint32_t(s.entry[l][k]) << 8 | uint32_t(s.longTerm[l][k]) << 13 | 1 << 15;
                    }
                }
                for (const unsigned l : {0u, 1u}) {
                    if (!s.weighted || !s.active[l]) continue;
                    c.begin(0x7393, 42); // HCP_WEIGHTOFFSET_STATE
                    c[1] = l;
                    for (uint32_t k = 0; k < s.active[l]; ++k) {
                        const auto &w = s.weight[l][k], &o = s.offset[l][k];
                        c[2 + k] = uint8_t(w[0]) | uint32_t(uint8_t(o[0])) << 8 | (o[0] < 0 ? 0xffu << 24 : 0);
                        c[18 + k] = uint8_t(w[1]) | uint32_t(uint8_t(o[1])) << 8 | uint32_t(uint8_t(w[2])) << 16 | uint32_t(uint8_t(o[2])) << 24;
                        c[34 + k / 2] |= ((o[1] < 0 ? 0xffu : 0) | (o[2] < 0 ? 0xffu << 16 : 0)) << k % 2 * 8;
                    }
                }
                c.begin(0x73a0, 3); // HCP_BSD_OBJECT
                c[1] = bytes, c[2] = uint32_t(units[i].data - bitstream) + from;
                from += bytes;
            }
        }
        c.begin(0x738a, 3), c[2] = 1 << 2; // VD_CONTROL_STATE: Memory Implicit Flush
        c.raw({0x77800000, 1 | 1 << 4 | 1 << 16}); // VD_PIPELINE_FLUSH: once HEVC and its parser are done
        return true;
    }

    static constexpr uint32_t kP010 = 13;
    const vcn::CodedFormat f_;
    const DecodeLayout l_;
    const uint32_t mocs_;
};

} // namespace windfall::intel
