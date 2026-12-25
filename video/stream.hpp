// SPDX-License-Identifier: MIT
#pragma once
// Reads the headers of an H.264 or HEVC stream and keeps track of its reference pictures, for the card's video decoder:
// the card decodes a picture's slices by itself, but has to be told all this with each. Follows ITU-T H.264 (7.3, 8.2) and
// H.265 (7.3, 8.3). Portable, and careful with damaged streams. Not for interlaced H.264, slice groups, anything but 4:2:0, or HEVC's range extensions.
#include <array>
#include <cstdlib>

#include "vcn_decode.hpp"

namespace windfall::video {

using vcn::CodedFormat;
using vcn::Picture;
using vcn::ScalingLists;

struct Unit { // a NAL unit without its start code or length
    const uint8_t *data;
    size_t bytes;
};

// Bits, the most significant first, without the bytes that only prevent start codes. Zeros after the end.
class BitReader {
public:
    BitReader(const uint8_t *p, size_t bytes, size_t most = 65536) {
        unsigned zeros = 0;
        for (size_t i = 0; i < bytes && data_.size() < most; ++i) {
            if (zeros >= 2 && p[i] == 3) {
                zeros = 0;
                continue;
            }
            zeros = p[i] ? 0 : zeros + 1;
            data_.push_back(p[i]);
        }
        end_ = data_.size() * 8; // of the payload: before the stop bit
        while (end_ && !(data_[(end_ - 1) / 8] >> (7 - (end_ - 1) % 8) & 1)) --end_;
        if (end_) --end_;
    }
    uint32_t u(unsigned n) {
        uint32_t v = 0;
        for (; n--; ++at_) v = v << 1 | (at_ / 8 < data_.size() ? data_[at_ / 8] >> (7 - at_ % 8) & 1u : 0u);
        return v;
    }
    bool flag() { return u(1); }
    uint32_t ue() {
        unsigned n = 0;
        while (n < 32 && !u(1))
            if (++n, at_ >= data_.size() * 8) return bad_ = true, 0;
        if (n == 32) return bad_ = true, 0;
        return (1u << n) - 1 + u(n);
    }
    int32_t se() {
        const uint32_t v = ue();
        return v & 1 ? int32_t(v / 2 + 1) : -int32_t(v / 2);
    }
    void skip(size_t n) { at_ += n; }
    size_t at() const { return at_; }
    bool more() const { return at_ < end_; }
    bool good() const { return !bad_ && at_ <= data_.size() * 8; }

private:
    std::vector<uint8_t> data_;
    size_t at_ = 0, end_ = 0;
    bool bad_ = false;
};

struct Crop { uint32_t x = 0, y = 0, width = 0, height = 0; }; // of a coded picture

constexpr uint8_t kZigzag4[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
constexpr uint8_t kZigzag8[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                  41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                  30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
// Default scaling lists in the order of the stream: H.264 tables 7-3 and 7-4, H.265 table 7-6; intra, then inter
constexpr uint8_t kAvcSmall[2][16] = {{6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42},
                                      {10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34}};
constexpr uint8_t kAvcMedium[2][64] = {
    {6,  10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
     27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42},
    {9,  13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
     24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35}};
constexpr uint8_t kHevcMedium[2][64] = {
    {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 16, 17, 16, 17, 18, 17, 18, 18, 17, 18, 21, 19, 20, 21, 20, 19, 21, 24, 22, 22, 24,
     24, 22, 22, 24, 25, 25, 27, 30, 27, 25, 25, 29, 31, 35, 35, 31, 29, 36, 41, 44, 41, 36, 47, 54, 54, 47, 65, 70, 65, 88, 88, 115},
    {16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 17, 17, 17, 17, 17, 18, 18, 18, 18, 18, 18, 20, 20, 20, 20, 20, 20, 20, 24, 24, 24, 24,
     24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 28, 28, 28, 28, 28, 28, 33, 33, 33, 33, 33, 41, 41, 41, 41, 54, 54, 54, 71, 71, 91}};

class Stream {
public:
    enum Result {
        READY,
        SKIPPED,     // it can't be decoded from here on, and isn't meant to be: a leading picture after a cut
        BAD,         // damaged, or its references are missing
        UNSUPPORTED, // not for this decoder
    };
    virtual ~Stream() = default;
    // A parameter set; others are ignored.
    virtual void parameters(Unit) = 0;
    // One picture's units, in order. READY: `p` describes it, and `slices` is what goes into the bitstream buffer.
    virtual Result picture(const std::vector<Unit> &units, Picture &p, std::vector<uint8_t> &slices) = 0;
    // What a session for the stream needs. The first parameter sets say it, and a key picture may change it.
    virtual bool format(CodedFormat &f, Crop &crop) const = 0;
    // The next picture doesn't follow the last one.
    virtual void reset() = 0;
    // Where the last picture is in the output. They count from anew if `cut`: all before it come first.
    int32_t order() const { return order_; }
    bool cut() const { return cut_; }

protected:
    int32_t order_ = 0;
    bool cut_ = false;

    static void add_slice(std::vector<uint8_t> &out, Unit u) {
        out.insert(out.end(), {0, 0, 1}), out.insert(out.end(), u.data, u.data + u.bytes);
    }
    static uint32_t finish(std::vector<uint8_t> &out) {
        out.resize((out.size() + 127) & ~size_t(127));
        return uint32_t(out.size());
    }
    // The lowest surface that no reference holds; -1: none
    template <class References> static int free_slot(const References &refs, uint32_t slots) {
        uint32_t used = 0;
        for (const auto &r : refs) used |= 1u << r.slot;
        for (uint32_t i = 0; i < slots; ++i)
            if (!(used >> i & 1)) return int(i);
        return -1;
    }
};

class AvcStream final : public Stream {
    struct Lists { // as coded
        bool present = false;
        enum State : uint8_t { FALL_BACK, DEFAULT, CODED } state[8]{};
        uint8_t small[6][16], medium[2][64];
    };
    struct Sps {
        bool present = false, supported = false;
        uint32_t profile, level, frameNumBits, pocType, pocBits, references, widthMbs, heightMbs;
        bool deltaZero, gaps, direct8x8;
        int32_t offsetNonRef, offsetTopToBottom;
        std::vector<int32_t> offsets;
        Crop crop;
        Lists lists;
    };
    struct Pps {
        bool present = false, supported = false;
        uint32_t sps, active[2], bipred;
        bool cabac, bottomPoc, weighted, deblocking, constrainedIntra, redundant, transform8x8;
        int32_t qp, qs, cb, cr;
        Lists lists;
    };
    struct Reference {
        uint32_t slot, frameNum;
        int32_t poc[2];
        bool longTerm, missing;
        uint32_t index; // of a long-term one
    };
    struct Operation { uint32_t what, a, b; };
    struct Slice {
        const Sps *sps;
        const Pps *pps;
        bool idr, reference, longTerm = false, adaptive = false;
        uint32_t type, frameNum, pocLsb = 0;
        int32_t deltaBottom = 0, delta[2] = {0, 0};
        std::vector<Operation> operations;
    };

public:
    void parameters(Unit u) override {
        if (u.bytes < 4) return;
        BitReader b(u.data + 1, u.bytes - 1);
        if ((u.data[0] & 31) == 7) read_sps(b);
        if ((u.data[0] & 31) == 8) read_pps(b);
    }

    bool format(CodedFormat &f, Crop &crop) const override {
        for (const Pps &p : pps_)
            if (p.present && &p == (active_ ? active_ : &p) && sps_[p.sps].present) {
                const Sps &s = sps_[p.sps];
                f = {0, s.widthMbs * 16, s.heightMbs * 16, 8, std::max(s.references, 1u) + 1}, crop = s.crop;
                return s.supported && p.supported && usable(f);
            }
        return false;
    }

    void reset() override { refs_.clear(), previousFrameNum_ = previousReferenceNum_ = 0, prevMsb_ = prevLsb_ = 0, frameNumOffset_ = 0; }

    Result picture(const std::vector<Unit> &units, Picture &p, std::vector<uint8_t> &slices) override {
        slices.clear();
        Unit first{nullptr, 0};
        for (const Unit &u : units) {
            const uint32_t type = u.bytes ? u.data[0] & 31 : 0;
            if (type == 7 || type == 8) parameters(u);
            if (type >= 2 && type <= 4) return UNSUPPORTED; // data partitioning
            if (type != 1 && type != 5) continue;
            if (!first.data) first = u;
            add_slice(slices, u);
        }
        Slice s;
        if (!first.data || !read_slice(first, s)) return BAD;
        active_ = s.pps;
        CodedFormat f;
        Crop crop;
        if (!format(f, crop)) return UNSUPPORTED;
        const Sps &sps = *s.sps;
        const uint32_t most = 1u << sps.frameNumBits;
        if (s.idr) reset();
        else fill_gaps(s, most);
        int32_t poc[2];
        place(s, poc);
        order_ = std::min(poc[0], poc[1]), cut_ = s.idr;
        for (const Operation &o : s.operations) cut_ |= o.what == 5;
        if (s.type % 5 != 2 && s.type % 5 != 4 && refs_.empty()) return BAD;
        const int slot = free_slot(refs_, f.slots);
        if (slot < 0) return BAD;

        p = Picture();
        p.slot = uint32_t(slot), p.bytes = finish(slices);
        p.references = std::min(sps.references, 16u);
        describe(s, poc, p);
        if (s.reference) mark(s, most, poc, uint32_t(slot));
        else previousFrameNum_ = s.frameNum;
        return READY;
    }

private:
    static void read_lists(BitReader &b, Lists &l, unsigned count) {
        l.present = true;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned n = i < 6 ? 16 : 64;
            uint8_t unused[64];
            uint8_t *to = i < 6 ? l.small[i] : i < 8 ? l.medium[i - 6] : unused;
            Lists::State state = Lists::FALL_BACK;
            if (b.flag()) {
                state = Lists::CODED;
                int32_t last = 8, next = 8;
                for (unsigned k = 0; k < n; ++k) {
                    if (next) {
                        next = (last + b.se() + 256) & 255;
                        if (!k && !next) state = Lists::DEFAULT;
                    }
                    to[k] = uint8_t(last = next ? next : last);
                }
            }
            if (i < 8) l.state[i] = state;
        }
    }

    void read_sps(BitReader &b) {
        Sps s;
        s.profile = b.u(8), b.u(8), s.level = b.u(8);
        const uint32_t id = b.ue();
        uint32_t chroma = 1, luma = 0, chromaBits = 0;
        for (const uint32_t high : {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135})
            if (s.profile == high) {
                if ((chroma = b.ue()) == 3) b.flag();
                luma = b.ue(), chromaBits = b.ue(), b.flag();
                if (b.flag()) read_lists(b, s.lists, chroma == 3 ? 12 : 8);
                break;
            }
        s.frameNumBits = b.ue() + 4, s.pocType = b.ue(), s.pocBits = 4;
        s.deltaZero = false, s.offsetNonRef = s.offsetTopToBottom = 0;
        if (!s.pocType) s.pocBits = b.ue() + 4;
        if (s.pocType == 1) {
            s.deltaZero = b.flag(), s.offsetNonRef = b.se(), s.offsetTopToBottom = b.se();
            for (uint32_t n = std::min(b.ue(), 255u); n--;) s.offsets.push_back(b.se());
        }
        s.references = b.ue(), s.gaps = b.flag();
        s.widthMbs = b.ue() + 1, s.heightMbs = b.ue() + 1;
        const bool progressive = b.flag();
        if (!progressive) b.flag();
        s.direct8x8 = b.flag();
        if (id > 31 || s.frameNumBits > 16 || s.pocBits > 16 || s.pocType > 2 || s.references > 16 || s.widthMbs > 256 || s.heightMbs > 256) return;
        uint32_t cut[4] = {};
        if (b.flag())
            for (uint32_t &c : cut) c = b.ue() * 2; // left, right, top, bottom in 4:2:0
        const uint32_t w = s.widthMbs * 16, h = s.heightMbs * 16;
        if (!b.good() || cut[0] >= w || cut[1] >= w - cut[0] || cut[2] >= h || cut[3] >= h - cut[2]) return;
        s.crop = {cut[0], cut[2], w - cut[0] - cut[1], h - cut[2] - cut[3]};
        s.present = true;
        s.supported = progressive && chroma == 1 && !luma && !chromaBits && (s.profile == 66 || s.profile == 77 || s.profile == 100);
        sps_[id] = s;
    }

    void read_pps(BitReader &b) {
        Pps p;
        const uint32_t id = b.ue();
        p.sps = b.ue(), p.cabac = b.flag(), p.bottomPoc = b.flag();
        const bool groups = b.ue();
        if (id > 255 || p.sps > 31) return;
        p.present = true, p.supported = !groups;
        if (groups) return void(pps_[id] = p); // what follows is of no use without them
        p.active[0] = b.ue(), p.active[1] = b.ue();
        p.weighted = b.flag(), p.bipred = b.u(2);
        p.qp = b.se(), p.qs = b.se(), p.cb = b.se(), p.cr = p.cb;
        p.deblocking = b.flag(), p.constrainedIntra = b.flag(), p.redundant = b.flag();
        p.transform8x8 = false;
        if (p.active[0] > 31 || p.active[1] > 31 || !b.good()) return;
        if (b.more()) {
            p.transform8x8 = b.flag();
            if (b.flag()) read_lists(b, p.lists, 6 + (p.transform8x8 ? 2 : 0));
            p.cr = b.se();
        }
        if (b.good()) pps_[id] = p;
    }

    bool read_slice(Unit u, Slice &s) const {
        BitReader b(u.data + 1, u.bytes - 1, 4096);
        s.idr = (u.data[0] & 31) == 5, s.reference = u.data[0] >> 5 & 3;
        b.ue(), s.type = b.ue();
        const uint32_t id = b.ue();
        if (id > 255 || !pps_[id].present || !sps_[pps_[id].sps].present || s.type > 9) return false;
        s.pps = &pps_[id], s.sps = &sps_[s.pps->sps];
        if (!s.sps->supported || !s.pps->supported) return true; // the caller looks
        const uint32_t type = s.type % 5; // P, B, I, SP, SI
        s.frameNum = b.u(s.sps->frameNumBits);
        if (s.idr) b.ue();
        if (!s.sps->pocType) {
            s.pocLsb = b.u(s.sps->pocBits);
            if (s.pps->bottomPoc) s.deltaBottom = b.se();
        }
        if (s.sps->pocType == 1 && !s.sps->deltaZero) {
            s.delta[0] = b.se();
            if (s.pps->bottomPoc) s.delta[1] = b.se();
        }
        if (s.pps->redundant) b.ue();
        if (type == 1) b.flag();
        uint32_t active[2] = {s.pps->active[0] + 1, s.pps->active[1] + 1};
        if ((type == 0 || type == 1 || type == 3) && b.flag()) {
            active[0] = b.ue() + 1;
            if (type == 1) active[1] = b.ue() + 1;
        }
        if (active[0] > 32 || active[1] > 32) return false;
        const unsigned lists = type == 1 ? 2 : type == 2 || type == 4 ? 0 : 1;
        for (unsigned l = 0; l < lists; ++l) // ref_pic_list_modification
            if (b.flag())
                while (b.ue() != 3) {
                    b.ue();
                    if (!b.good()) return false;
                }
        if ((s.pps->weighted && (type == 0 || type == 3)) || (s.pps->bipred == 1 && type == 1)) { // pred_weight_table
            b.ue(), b.ue();
            for (unsigned l = 0; l < lists; ++l)
                for (uint32_t i = 0; i < active[l]; ++i) {
                    if (b.flag()) b.se(), b.se();
                    if (b.flag()) b.se(), b.se(), b.se(), b.se();
                }
        }
        if (s.reference && s.idr) b.flag(), s.longTerm = b.flag();
        else if (s.reference && (s.adaptive = b.flag())) {
            for (uint32_t what; (what = b.ue());) {
                Operation o{what, 0, 0};
                if (what > 6 || !b.good() || s.operations.size() > 64) return false;
                if (what != 5) o.a = b.ue();
                if (what == 3) o.b = b.ue();
                s.operations.push_back(o);
            }
        }
        return b.good();
    }

    // 8.2.5.3: the oldest short-term reference goes when there are enough
    void slide(uint32_t frameNum, uint32_t most, uint32_t limit) {
        while (refs_.size() >= std::max(limit, 1u)) {
            size_t oldest = refs_.size();
            for (size_t i = 0; i < refs_.size(); ++i)
                if (!refs_[i].longTerm && (oldest == refs_.size() || wrapped(refs_[i], frameNum, most) < wrapped(refs_[oldest], frameNum, most)))
                    oldest = i;
            refs_.erase(refs_.begin() + long(oldest < refs_.size() ? oldest : 0));
        }
    }
    static int32_t wrapped(const Reference &r, uint32_t frameNum, uint32_t most) {
        return int32_t(r.frameNum) - (r.frameNum > frameNum ? int32_t(most) : 0);
    }

    // 8.2.5.2: pictures that the stream left out, or that got lost. They share the surface of the last one there is.
    void fill_gaps(const Slice &s, uint32_t most) {
        if (s.frameNum == previousReferenceNum_ || refs_.empty()) return;
        uint32_t next = (previousReferenceNum_ + 1) % most;
        const uint32_t count = (s.frameNum + most - next) % most, kept = std::min(count, s.sps->references);
        next = (next + count - kept) % most;
        for (uint32_t i = 0; i < kept; ++i, next = (next + 1) % most) {
            Reference r = refs_.back();
            slide(next, most, s.sps->references);
            r.frameNum = next, r.longTerm = false, r.missing = true;
            refs_.push_back(r);
            if (next < previousFrameNum_) frameNumOffset_ += int32_t(most);
            previousFrameNum_ = next, previousReferenceNum_ = next;
        }
    }

    // 8.2.1: the picture's place in the output, for its two fields
    void place(const Slice &s, int32_t poc[2]) {
        const Sps &q = *s.sps;
        if (!q.pocType) {
            const int32_t most = 1 << q.pocBits, lsb = int32_t(s.pocLsb);
            if (s.idr) prevMsb_ = prevLsb_ = 0;
            int32_t msb = prevMsb_;
            if (lsb < prevLsb_ && prevLsb_ - lsb >= most / 2) msb += most;
            else if (lsb > prevLsb_ && lsb - prevLsb_ > most / 2) msb -= most;
            poc[0] = msb + lsb, poc[1] = poc[0] + s.deltaBottom;
            if (s.reference) prevMsb_ = msb, prevLsb_ = lsb;
            return;
        }
        if (s.idr) frameNumOffset_ = 0;
        else if (previousFrameNum_ > s.frameNum) frameNumOffset_ += 1 << q.frameNumBits;
        int32_t n = frameNumOffset_ + int32_t(s.frameNum);
        if (q.pocType == 2) {
            poc[0] = poc[1] = s.idr ? 0 : 2 * n - !s.reference;
            return;
        }
        const int32_t cycle = int32_t(q.offsets.size());
        if (!cycle) n = 0;
        if (!s.reference && n > 0) --n;
        int32_t expected = 0;
        if (n > 0) {
            int32_t all = 0;
            for (const int32_t o : q.offsets) all += o;
            expected = (n - 1) / cycle * all;
            for (int32_t i = 0; i <= (n - 1) % cycle; ++i) expected += q.offsets[size_t(i)];
        }
        if (!s.reference) expected += q.offsetNonRef;
        poc[0] = expected + s.delta[0], poc[1] = poc[0] + q.offsetTopToBottom + s.delta[1];
    }

    // 8.2.5: what becomes of the references after this picture
    void mark(const Slice &s, uint32_t most, int32_t poc[2], uint32_t slot) {
        Reference now{slot, s.frameNum, {poc[0], poc[1]}, false, false, 0};
        const auto drop = [&](const auto &which) { std::erase_if(refs_, which); };
        if (s.idr) now.longTerm = s.longTerm;
        else if (!s.adaptive) slide(s.frameNum, most, s.sps->references);
        previousFrameNum_ = previousReferenceNum_ = s.frameNum;
        for (const Operation &o : s.operations) {
            const int32_t number = int32_t(s.frameNum) - int32_t(o.a) - 1;
            const auto shortTerm = [&](const Reference &r) { return !r.longTerm && wrapped(r, s.frameNum, most) == number; };
            switch (o.what) {
            case 1: drop(shortTerm); break;
            case 2: drop([&](const Reference &r) { return r.longTerm && r.index == o.a; }); break;
            case 3:
                drop([&](const Reference &r) { return r.longTerm && r.index == o.b; });
                for (Reference &r : refs_)
                    if (shortTerm(r)) {
                        r.longTerm = true, r.index = o.b;
                        break;
                    }
                break;
            case 4: drop([&](const Reference &r) { return r.longTerm && r.index >= o.a; }); break;
            case 5: {
                refs_.clear();
                const int32_t least = std::min(poc[0], poc[1]);
                now.frameNum = 0, now.poc[0] -= least, now.poc[1] -= least;
                previousFrameNum_ = previousReferenceNum_ = 0, frameNumOffset_ = 0;
                prevMsb_ = 0, prevLsb_ = now.poc[0];
                break;
            }
            case 6:
                drop([&](const Reference &r) { return r.longTerm && r.index == o.a; });
                now.longTerm = true, now.index = o.a;
                break;
            }
        }
        if (s.adaptive) slide(now.frameNum, most, s.sps->references); // a damaged stream may keep too many
        refs_.push_back(now);
    }

    void describe(const Slice &s, const int32_t poc[2], Picture &p) const {
        const Sps &q = *s.sps;
        const Pps &r = *s.pps;
        vcn::AvcMessage &m = p.avc;
        m.profile = q.profile == 66 ? 0 : q.profile == 77 ? 1 : 2, m.level = q.level;
        m.spsFlags = uint32_t(q.direct8x8) | 1u << 2 | uint32_t(q.deltaZero) << 3 | uint32_t(q.gaps) << 5;
        m.ppsFlags = uint32_t(r.transform8x8) | uint32_t(r.redundant) << 1 | uint32_t(r.constrainedIntra) << 2 | uint32_t(r.deblocking) << 3 |
                     r.bipred << 4 | uint32_t(r.weighted) << 6 | uint32_t(r.bottomPoc) << 7 | uint32_t(r.cabac) << 8;
        m.chromaFormat = 1, m.frameNumBits = uint8_t(q.frameNumBits - 4);
        m.pocType = uint8_t(q.pocType), m.pocBits = uint8_t(q.pocBits - 4), m.refFrames = uint8_t(q.references);
        m.qp = int8_t(r.qp), m.qs = int8_t(r.qs), m.cbOffset = int8_t(r.cb), m.crOffset = int8_t(r.cr);
        m.active0 = uint8_t(r.active[0]), m.active1 = uint8_t(r.active[1]);
        m.frameNum = s.frameNum, m.poc[0] = poc[0], m.poc[1] = poc[1], m.slot = p.slot;
        memset(m.slots, 0xff, sizeof m.slots);
        uint32_t n = 0;
        for (const bool longTerm : {false, true})
            for (size_t i = refs_.size(); i-- && n < 16;) { // the newest first
                const Reference &e = refs_[i];
                if (e.longTerm != longTerm) continue;
                m.frameNums[n] = longTerm ? e.index : e.frameNum, m.pocs[n][0] = e.poc[0], m.pocs[n][1] = e.poc[1];
                m.slots[n] = uint8_t(e.slot | (longTerm ? 0x80 : 0)), m.fields |= 3u << 2 * n;
                m.missing = uint16_t(m.missing | e.missing << n), ++n;
            }
        m.references = n;
        scaling(q.lists, r.lists, p.lists);
    }

    // The lists of a picture: its own, or those of the sequence, or the standard's; by rows
    static void scaling(const Lists &sps, const Lists &pps, ScalingLists &out) {
        memset(&out, 16, sizeof out);
        if (!sps.present && !pps.present) return;
        uint8_t small[6][16], medium[2][64];
        memset(small, 16, sizeof small), memset(medium, 16, sizeof medium);
        for (const Lists *l : {&sps, &pps}) {
            if (!l->present) continue;
            const bool above = l == &pps && sps.present; // fall back to the sequence's, not to the default ones
            for (unsigned i = 0; i < 6; ++i) {
                if (l->state[i] == Lists::CODED) memcpy(small[i], l->small[i], 16);
                else if (l->state[i] == Lists::DEFAULT || (i % 3 == 0 && !above)) memcpy(small[i], kAvcSmall[i / 3], 16);
                else if (i % 3) memcpy(small[i], small[i - 1], 16);
            }
            for (unsigned i = 0; i < 2; ++i) {
                if (l->state[6 + i] == Lists::CODED) memcpy(medium[i], l->medium[i], 64);
                else if (l->state[6 + i] == Lists::DEFAULT || !above) memcpy(medium[i], kAvcMedium[i], 64);
            }
        }
        for (unsigned i = 0; i < 6; ++i)
            for (unsigned k = 0; k < 16; ++k) out.small[i][kZigzag4[k]] = small[i][k];
        for (unsigned i = 0; i < 2; ++i)
            for (unsigned k = 0; k < 64; ++k) out.medium[i][kZigzag8[k]] = medium[i][k];
    }

    std::array<Sps, 32> sps_;
    std::array<Pps, 256> pps_;
    const Pps *active_ = nullptr;
    std::vector<Reference> refs_; // in decoding order
    uint32_t previousFrameNum_ = 0, previousReferenceNum_ = 0;
    int32_t prevMsb_ = 0, prevLsb_ = 0, frameNumOffset_ = 0;
};

class HevcStream final : public Stream {
    struct Set { // a short-term reference picture set: distances in output order, nearest first
        uint32_t before = 0, after = 0;
        int32_t delta[32]{}; // those before, then those after
        bool used[32]{};
        uint32_t count() const { return before + after; }
    };
    struct Lists {
        uint8_t small[6][16], medium[6][64], large[6][64], huge[6][64], dc16[6], dc32[6];
    };
    struct Sps {
        bool present = false, supported = false;
        uint32_t width, height, bits, bitsChroma, pocBits, pictures;
        uint32_t minBlock, blockRange, minTransform, transformRange, interDepth, intraDepth;
        bool lists, amp, sao, pcm, longTerm, temporal, smoothing;
        uint32_t pcmLuma = 0, pcmChroma = 0, minPcm = 0, pcmRange = 0;
        bool pcmFilterOff = false;
        std::vector<Set> sets;
        std::vector<std::pair<uint32_t, bool>> longPictures; // the low bits of the order, used by the current picture
        Lists list;
        Crop crop;
    };
    struct Pps {
        bool present = false, ownLists = false;
        uint32_t sps, flags = 0, extraBits, active[2], qpDeltaDepth = 0, columns = 1, rows = 1, mergeLevel;
        int32_t qp, cb, cr, beta = 0, tc = 0;
        std::vector<uint32_t> widths, heights; // not uniform: all but the last
        Lists list;
    };
    struct Reference {
        uint32_t slot;
        int32_t poc;
        bool longTerm;
    };

public:
    void parameters(Unit u) override {
        if (u.bytes < 4 || (u.data[0] & 1) || u.data[1] >> 3) return; // another layer
        BitReader b(u.data + 2, u.bytes - 2);
        const uint32_t type = u.data[0] >> 1 & 63;
        if (type == 33) read_sps(b);
        if (type == 34) read_pps(b);
    }

    bool format(CodedFormat &f, Crop &crop) const override {
        for (const Pps &p : pps_)
            if (p.present && &p == (active_ ? active_ : &p) && sps_[p.sps].present) {
                const Sps &s = sps_[p.sps];
                f = {1, s.width, s.height, std::max(s.bits, s.bitsChroma) > 8 ? 10u : 8u, s.pictures}, crop = s.crop;
                return s.supported && usable(f);
            }
        return false;
    }

    void reset() override { refs_.clear(), fresh_ = true; }

    Result picture(const std::vector<Unit> &units, Picture &p, std::vector<uint8_t> &slices) override {
        slices.clear();
        Unit first{nullptr, 0};
        bool ends = false;
        for (const Unit &u : units) {
            if (u.bytes < 3 || (u.data[0] & 1) || u.data[1] >> 3) continue;
            const uint32_t type = u.data[0] >> 1 & 63;
            if (type == 33 || type == 34) parameters(u);
            if (type == 36 || type == 37) ends = first.data || (reset(), false); // the end of the sequence
            if (type > 21 || (type > 9 && type < 16)) continue;
            if (!first.data) first = u;
            add_slice(slices, u);
        }
        const Result r = first.data ? one(first, p, slices) : BAD;
        if (ends) reset();
        return r;
    }

private:
    Result one(Unit u, Picture &p, std::vector<uint8_t> &slices) {
        const uint32_t type = u.data[0] >> 1 & 63, layer = (u.data[1] & 7) - 1;
        const bool irap = type >= 16, idr = type == 19 || type == 20;
        BitReader b(u.data + 2, u.bytes - 2, 4096);
        if (!b.flag()) return BAD; // the first slice is missing
        if (irap) b.flag();
        const uint32_t id = b.ue();
        if (id > 63 || !pps_[id].present || !sps_[pps_[id].sps].present) return BAD;
        active_ = &pps_[id];
        const Pps &pps = pps_[id];
        const Sps &sps = sps_[pps.sps];
        CodedFormat f;
        Crop crop;
        if (!format(f, crop)) return UNSUPPORTED;
        const bool starts = idr || (irap && (type <= 18 || fresh_)); // NoRaslOutputFlag: IDR, BLA, or a CRA after a cut
        if (!irap && fresh_) return BAD;
        if (irap) skipRasl_ = starts;
        if ((type == 8 || type == 9) && skipRasl_) return SKIPPED;
        fresh_ = false;

        b.skip(pps.extraBits);
        const uint32_t kind = b.ue(); // B, P, I
        if (kind > 2) return BAD;
        if (pps.flags & 2) b.flag();
        int32_t poc = 0;
        uint32_t setBits = 0, deltaPocs = 0;
        Set set;
        struct Long { int32_t poc; bool whole, used; };
        std::vector<Long> longs;
        if (!idr) {
            const int32_t most = 1 << sps.pocBits, lsb = int32_t(b.u(sps.pocBits));
            int32_t msb = 0;
            if (!starts) {
                const int32_t prevLsb = prevPoc_ & (most - 1);
                msb = prevPoc_ - prevLsb;
                if (lsb < prevLsb && prevLsb - lsb >= most / 2) msb += most;
                else if (lsb > prevLsb && lsb - prevLsb > most / 2) msb -= most;
            }
            poc = msb + lsb;
            const uint32_t sets = uint32_t(sps.sets.size());
            if (!b.flag()) {
                const size_t from = b.at();
                if (!read_set(b, sps.sets, sets, set, &deltaPocs)) return BAD;
                setBits = uint32_t(b.at() - from);
            } else {
                const uint32_t i = sets > 1 ? b.u(width_of(sets)) : 0;
                if (i >= sets) return BAD;
                set = sps.sets[i];
            }
            if (sps.longTerm) {
                const uint32_t known = uint32_t(sps.longPictures.size()), fromSps = known ? b.ue() : 0, own = b.ue();
                if (fromSps + uint64_t(own) > 32) return BAD;
                uint32_t cycles = 0;
                for (uint32_t i = 0; i < fromSps + own; ++i) {
                    Long l{};
                    if (i < fromSps) {
                        const uint32_t k = known > 1 ? b.u(width_of(known)) : 0;
                        if (k >= known) return BAD;
                        l.poc = int32_t(sps.longPictures[k].first), l.used = sps.longPictures[k].second;
                    } else {
                        l.poc = int32_t(b.u(sps.pocBits)), l.used = b.flag();
                    }
                    l.whole = b.flag();
                    if (!i || i == fromSps) cycles = 0;
                    if (l.whole) cycles += b.ue(), l.poc += poc - int32_t(cycles) * most - (poc & (most - 1));
                    longs.push_back(l);
                }
            }
        }
        if (!b.good()) return BAD;
        if (!layer && !(type >= 6 && type <= 9) && !(type < 16 && type % 2 == 0)) prevPoc_ = poc;

        // 8.3.2: which pictures stay, and which of them this one uses
        if (starts) refs_.clear();
        struct Entry { int32_t poc; int slot; };
        std::vector<Entry> before, after, longTerm, later;
        std::vector<Reference> keep;
        const auto find = [&](int32_t want, bool whole, bool asLong) {
            for (const Reference &r : refs_)
                if ((whole ? r.poc : r.poc & ((1 << sps.pocBits) - 1)) == want && (asLong || !r.longTerm)) {
                    keep.push_back({r.slot, r.poc, asLong});
                    return Entry{r.poc, int(r.slot)};
                }
            return Entry{want, -1};
        };
        for (const Long &l : longs) {
            const Entry e = find(l.poc, l.whole, true);
            if (l.used) longTerm.push_back(e);
            else if (e.slot >= 0) later.push_back(e);
        }
        for (uint32_t i = 0; i < set.count(); ++i) {
            const Entry e = find(poc + set.delta[i], true, false);
            if (set.used[i]) (i < set.before ? before : after).push_back(e);
            else if (e.slot >= 0) later.push_back(e);
        }
        if (before.size() > 8 || after.size() > 8 || longTerm.size() > 8) return BAD;
        const std::vector<Reference> had = std::exchange(refs_, keep);
        if (kind != 2 && had.empty()) return BAD;

        p = Picture();
        vcn::HevcMessage &m = p.hevc;
        memset(m.slots, 0x7f, sizeof m.slots), memset(m.before, 0xff, sizeof m.before + sizeof m.after + sizeof m.longTerm);
        uint32_t n = 0;
        const auto add = [&](const std::vector<Entry> &from, uint8_t *indices) {
            for (size_t i = 0; i < from.size() && n < 16; ++i, ++n) {
                Entry e = from[i];
                if (e.slot < 0) { // lost: the nearest one instead
                    int32_t distance = INT32_MAX;
                    for (const Reference &r : refs_.empty() ? had : refs_)
                        if (std::abs(r.poc - e.poc) < distance) distance = std::abs(r.poc - e.poc), e.slot = int(r.slot);
                }
                if (e.slot < 0) return; // a key picture, which doesn't use what its set names
                m.slots[n] = uint8_t(e.slot), m.pocs[n] = e.poc;
                if (indices) indices[i] = uint8_t(n);
            }
        };
        add(before, m.before), add(after, m.after), add(longTerm, m.longTerm), add(later, nullptr);
        const int slot = free_slot(refs_, f.slots);
        if (slot < 0) return BAD;
        order_ = poc, cut_ = starts;
        p.slot = uint32_t(slot), p.bytes = finish(slices), p.references = std::max(n, std::min(sps.pictures, 16u));
        m.slot = uint8_t(slot), m.poc = poc, m.setBits = setBits, m.deltaPocs = uint8_t(deltaPocs);
        describe(sps, pps, p);
        refs_.push_back({uint32_t(slot), poc, false});
        return READY;
    }

    static unsigned width_of(uint32_t count) { // Ceil(Log2(count))
        unsigned n = 0;
        while ((1u << n) < count) ++n;
        return n;
    }

    // 7.3.7 and 7.4.8; `index` is sets.size() in a slice header
    static bool read_set(BitReader &b, const std::vector<Set> &sets, uint32_t index, Set &s, uint32_t *deltaPocs = nullptr) {
        s = {};
        if (index && b.flag()) { // from another set
            const uint32_t back = deltaPocs ? b.ue() + 1 : 1;
            if (back > index) return false;
            const Set &from = sets[index - back];
            const bool negative = b.flag();
            const int32_t shift = (negative ? -1 : 1) * int32_t(b.ue() + 1);
            const uint32_t n = from.count();
            if (deltaPocs) *deltaPocs = n;
            struct Item { int32_t delta; bool used; };
            std::vector<Item> items;
            for (uint32_t j = 0; j <= n; ++j) {
                const bool used = b.flag(), keep = used || b.flag();
                if (const int32_t delta = (j < n ? from.delta[j] : 0) + shift; keep && delta) items.push_back({delta, used});
            }
            std::sort(items.begin(), items.end(), [](const Item &x, const Item &y) {
                return (x.delta < 0) != (y.delta < 0) ? x.delta < 0 : std::abs(x.delta) < std::abs(y.delta);
            });
            if (items.size() > 16) return false;
            for (const Item &i : items) {
                s.delta[s.count()] = i.delta, s.used[s.count()] = i.used;
                ++(i.delta < 0 ? s.before : s.after);
            }
            return b.good();
        }
        const uint32_t before = b.ue(), after = b.ue();
        if (before > 16 || after > 16 || before + after > 16) return false;
        for (const bool later : {false, true}) {
            int32_t at = 0;
            for (uint32_t i = 0; i < (later ? after : before); ++i) {
                const int32_t step = int32_t(b.ue() + 1);
                at += later ? step : -step;
                s.delta[s.count()] = at, s.used[s.count()] = b.flag();
                ++(later ? s.after : s.before);
            }
        }
        return b.good();
    }

    static void default_list(Lists &l, unsigned size, unsigned i) {
        const uint8_t *from = kHevcMedium[i / 3];
        if (!size) memset(l.small[i], 16, 16);
        if (size == 1) memcpy(l.medium[i], from, 64);
        if (size == 2) memcpy(l.large[i], from, 64), l.dc16[i] = 16;
        if (size == 3) memcpy(l.huge[i], from, 64), l.dc32[i] = 16;
    }
    static void default_lists(Lists &l) {
        for (unsigned size = 0; size < 4; ++size)
            for (unsigned i = 0; i < 6; ++i) default_list(l, size, i);
    }
    static void read_lists(BitReader &b, Lists &l) {
        default_lists(l);
        for (unsigned size = 0; size < 4; ++size)
            for (unsigned i = 0; i < 6; i += size == 3 ? 3 : 1) {
                uint8_t *all[] = {l.small[0], l.medium[0], l.large[0], l.huge[0]};
                const unsigned n = size ? 64 : 16;
                uint8_t *to = all[size] + i * n, *dc = size == 2 ? &l.dc16[i] : size == 3 ? &l.dc32[i] : nullptr;
                if (!b.flag()) {
                    const unsigned back = b.ue() * (size == 3 ? 3 : 1);
                    if (!back || back > i) {
                        default_list(l, size, i);
                        continue;
                    }
                    memcpy(to, to - back * n, n);
                    if (dc) *dc = dc[-int(back)];
                    continue;
                }
                int32_t v = 8;
                if (dc) v = b.se() + 8, *dc = uint8_t(v);
                for (unsigned k = 0; k < n; ++k) to[k] = uint8_t(v = (v + b.se() + 256) & 255);
            }
    }

    void read_sps(BitReader &b) {
        Sps s;
        b.u(4);
        const uint32_t layers = b.u(3) + 1;
        b.flag();
        // profile_tier_level
        b.u(3);
        const uint32_t profile = b.u(5), compatible = b.u(32);
        b.skip(48 + 8);
        uint32_t there = 0;
        for (uint32_t i = 0; i + 1 < layers; ++i) there |= b.u(2) << 2 * i;
        if (layers > 1) b.skip(2 * (8 - (layers - 1)));
        for (uint32_t i = 0; i + 1 < layers; ++i) b.skip((there >> 2 * i & 2 ? 88 : 0) + (there >> 2 * i & 1 ? 8 : 0));
        const uint32_t id = b.ue(), chroma = b.ue();
        if (chroma == 3) b.flag();
        s.width = b.ue(), s.height = b.ue();
        uint32_t cut[4] = {};
        if (b.flag())
            for (uint32_t &c : cut) c = b.ue() * 2;
        if (id > 15 || layers > 7 || !s.width || !s.height || s.width > 16384 || s.height > 16384 || cut[0] >= s.width ||
            cut[1] >= s.width - cut[0] || cut[2] >= s.height || cut[3] >= s.height - cut[2])
            return;
        s.crop = {cut[0], cut[2], s.width - cut[0] - cut[1], s.height - cut[2] - cut[3]};
        s.bits = b.ue() + 8, s.bitsChroma = b.ue() + 8, s.pocBits = b.ue() + 4;
        for (uint32_t i = b.flag() ? 0 : layers - 1; i < layers; ++i) s.pictures = b.ue() + 1, b.ue(), b.ue();
        s.minBlock = b.ue(), s.blockRange = b.ue(), s.minTransform = b.ue(), s.transformRange = b.ue();
        s.interDepth = b.ue(), s.intraDepth = b.ue();
        s.lists = b.flag();
        default_lists(s.list);
        if (s.lists && b.flag()) read_lists(b, s.list);
        s.amp = b.flag(), s.sao = b.flag(), s.pcm = b.flag();
        if (s.pcm) s.pcmLuma = b.u(4), s.pcmChroma = b.u(4), s.minPcm = b.ue(), s.pcmRange = b.ue(), s.pcmFilterOff = b.flag();
        const uint32_t sets = b.ue();
        if (sets > 64 || s.pocBits > 16 || s.pictures > 16 || s.minBlock > 3 || s.blockRange > 3) return;
        for (uint32_t i = 0; i < sets; ++i) {
            Set set;
            if (!read_set(b, s.sets, i, set)) return;
            s.sets.push_back(set);
        }
        s.longTerm = b.flag();
        if (s.longTerm) {
            const uint32_t n = b.ue();
            if (n > 32) return;
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t lsb = b.u(s.pocBits);
                s.longPictures.push_back({lsb, b.flag()});
            }
        }
        s.temporal = b.flag(), s.smoothing = b.flag();
        if (!b.good()) return;
        s.present = true;
        const bool known = (profile >= 1 && profile <= 3) || (!profile && compatible >> 28 & 7); // Main, Main 10, Main Still Picture
        s.supported = known && chroma == 1 && s.bits <= 10 && s.bitsChroma <= 10;
        sps_[id] = s;
    }

    void read_pps(BitReader &b) {
        Pps p;
        const uint32_t id = b.ue();
        p.sps = b.ue();
        const auto keep = [&](unsigned bit) { const bool on = b.flag(); return p.flags |= uint32_t(on) << bit, on; };
        keep(0), keep(1), p.extraBits = b.u(3), keep(2), keep(3);
        p.active[0] = b.ue(), p.active[1] = b.ue(), p.qp = b.se();
        keep(4), keep(5);
        if (keep(6)) p.qpDeltaDepth = b.ue();
        p.cb = b.se(), p.cr = b.se();
        keep(7), keep(8), keep(9), keep(10);
        const bool tiles = keep(11);
        keep(12);
        if (tiles) {
            p.columns = b.ue() + 1, p.rows = b.ue() + 1;
            if (p.columns > 20 || p.rows > 22) return;
            if (!keep(13)) {
                for (uint32_t i = 1; i < p.columns; ++i) p.widths.push_back(b.ue() + 1);
                for (uint32_t i = 1; i < p.rows; ++i) p.heights.push_back(b.ue() + 1);
            }
            keep(14);
        } else {
            p.flags |= 1u << 13 | 1u << 14; // inferred
        }
        keep(15);
        if (b.flag()) {
            keep(16);
            if (!keep(17)) p.beta = b.se(), p.tc = b.se();
        }
        if ((p.ownLists = b.flag())) read_lists(b, p.list);
        keep(18), p.mergeLevel = b.ue(), keep(19);
        if (id > 63 || p.sps > 15 || p.active[0] > 14 || p.active[1] > 14 || !b.good()) return;
        p.present = true;
        pps_[id] = p;
    }

    static void describe(const Sps &s, const Pps &q, Picture &p) {
        vcn::HevcMessage &m = p.hevc;
        m.spsFlags = uint32_t(s.lists) | uint32_t(s.amp) << 1 | uint32_t(s.sao) << 2 | uint32_t(s.pcm) << 3 | uint32_t(s.pcmFilterOff) << 4 |
                     uint32_t(s.longTerm) << 5 | uint32_t(s.temporal) << 6 | uint32_t(s.smoothing) << 7 | uint32_t(m.setBits != 0) << 11;
        m.ppsFlags = q.flags;
        m.chromaFormat = 1, m.lumaBits = uint8_t(s.bits - 8), m.chromaBits = uint8_t(s.bitsChroma - 8), m.pocBits = uint8_t(s.pocBits - 4);
        m.dpbPictures = uint8_t(s.pictures - 1), m.minBlock = uint8_t(s.minBlock), m.blockRange = uint8_t(s.blockRange);
        m.minTransform = uint8_t(s.minTransform), m.transformRange = uint8_t(s.transformRange);
        m.interDepth = uint8_t(s.interDepth), m.intraDepth = uint8_t(s.intraDepth);
        m.pcmLumaBits = uint8_t(s.pcmLuma), m.pcmChromaBits = uint8_t(s.pcmChroma), m.minPcm = uint8_t(s.minPcm), m.pcmRange = uint8_t(s.pcmRange);
        m.extraSliceBits = uint8_t(q.extraBits);
        m.shortSets = uint8_t(s.sets.size()), m.longPictures = uint8_t(s.longPictures.size());
        m.active0 = uint8_t(q.active[0]), m.active1 = uint8_t(q.active[1]);
        m.cbOffset = int8_t(q.cb), m.crOffset = int8_t(q.cr), m.beta = int8_t(q.beta), m.tc = int8_t(q.tc);
        m.qpDeltaDepth = uint8_t(q.qpDeltaDepth), m.mergeLevel = uint8_t(q.mergeLevel), m.qp = int8_t(q.qp);
        m.tileColumns = uint8_t(q.columns - 1), m.tileRows = uint8_t(q.rows - 1);
        const uint32_t block = 8u << (s.minBlock + s.blockRange);
        const auto split = [&](uint32_t samples, uint32_t parts, const std::vector<uint32_t> &given, uint16_t *out, size_t room) {
            const uint32_t blocks = (samples + block - 1) / block;
            uint32_t at = 0;
            for (uint32_t i = 0; i < parts && i < room; ++i) {
                const uint32_t size = i < given.size() ? given[i] : given.empty() ? (i + 1) * blocks / parts - i * blocks / parts : blocks - at;
                out[i] = uint16_t(size - 1), at += size;
            }
        };
        if (q.flags >> 11 & 1) split(s.width, q.columns, q.widths, m.columns, 19), split(s.height, q.rows, q.heights, m.rows, 21);
        m.highestLayer = 0xff;
        if (s.bits > 8 || s.bitsChroma > 8) m.p010 = m.high = 1;
        memset(&p.lists, 16, sizeof p.lists), memset(m.dc16, 16, sizeof m.dc16 + sizeof m.dc32);
        if (!s.lists) return;
        const Lists &l = q.ownLists ? q.list : s.list;
        memcpy(p.lists.small, l.small, sizeof l.small), memcpy(p.lists.medium, l.medium, sizeof l.medium);
        memcpy(p.lists.large, l.large, sizeof l.large), memcpy(m.dc16, l.dc16, sizeof m.dc16);
        for (unsigned i = 0; i < 2; ++i) memcpy(p.lists.huge[i], l.huge[i * 3], 64), m.dc32[i] = l.dc32[i * 3];
    }

    std::array<Sps, 16> sps_;
    std::array<Pps, 64> pps_;
    const Pps *active_ = nullptr;
    std::vector<Reference> refs_;
    int32_t prevPoc_ = 0;           // of the last picture that others count from
    bool fresh_ = true, skipRasl_ = true; // nothing came before; leading pictures refer to what isn't there
};

// The units of each picture in a stream with start codes.
inline std::vector<std::vector<Unit>> pictures(const std::vector<uint8_t> &data, bool hevc) {
    std::vector<std::vector<Unit>> out;
    bool open = false; // the last one may get more slices
    for (const auto &[at, bytes] : vcn::nal_units(data.data(), data.size())) {
        const uint8_t *p = &data[at];
        if (bytes < 3) continue;
        const uint32_t type = hevc ? p[0] >> 1 & 63 : p[0] & 31;
        const bool slice = hevc ? type < 32 : type >= 1 && type <= 5, first = slice && p[hevc ? 2 : 1] & 0x80;
        const bool trails = hevc && (type == 36 || type == 37 || type == 40); // ends of sequences, SEI
        if (out.empty() || (open && (first || (!slice && !trails)))) out.emplace_back(), open = false;
        out.back().push_back({p, bytes}), open |= slice;
    }
    if (!open && !out.empty()) out.pop_back();
    return out;
}

} // namespace windfall::video
