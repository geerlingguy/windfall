// SPDX-License-Identifier: MIT
// What the video engines of a Xe2 card are told, to encode one H.264 stream of 8-bit NV12 pictures: key frames, and pictures that refer
// to the one before. HEVC is in encode_hevc.hpp. Portable, without any access to a card.
// The commands follow Mesa's genX_cmd_video_enc.c and h264_vdenc_tables.h (MIT) for the generation before. Battlemage's own lengths
// and values are from Intel's media-driver (MIT): mhw_vdbox_vdenc_hwcmd_xe2_hpm.h, encode_avc_vdenc_const_settings_xe2_hpm_open.h,
// encode_avc_basic_feature.cpp, encode_avc_vdenc_packet.cpp, encode_avc_vdenc_const_settings.cpp.
#pragma once
#include "decode.hpp"

#include <cmath>
#include <functional>

namespace windfall::intel {

// Chooses each picture's quantizer, so that the stream keeps to its rate. In software: no firmware of the card's is needed for it
class RateControl {
public:
    explicit RateControl(const vcn::Format &f) : f_(f), perFrame_(double(f.bitrate) * f.fpsDen / f.fpsNum), window_(f.vbvBits ? f.vbvBits : f.bitrate) {
        const double pixels = double(f.width) * f.height;
        needs_[0] = pixels * 0.4 * step(26), needs_[1] = pixels * 0.05 * step(26);
    }
    uint32_t qp(bool key) const {
        if (!f_.bitrate) return std::clamp(f_.qp, kLeast, kMost);
        const double wanted = 6 * std::log2(needs_[!key] / budget(key));
        double q = std::clamp(std::ceil(wanted), double(kLeast), double(kMost));
        if (seen_ > 1 && !key) q = std::clamp(q, last_ - 4, last_ + 6); // no flicker
        return uint32_t(std::clamp(q, double(kLeast), double(kMost)));
    }
    // Whether it has to be encoded again, smaller: it came out far too large, as after a cut
    bool too_large(bool key, uint32_t qp, uint64_t bits) const { return f_.bitrate && qp < kMost && double(bits) > std::max(2.5 * budget(key), 4096.0); }
    void learn(bool key, uint32_t qp, uint64_t bits) {
        double &n = needs_[!key];
        const double now = double(bits) * step(qp);
        n = now > n ? now : (n + now) / 2;
        if (!key) last_ = qp;
    }
    void sent(bool key, uint32_t qp, uint64_t bits) {
        learn(key, qp, bits);
        ++seen_;
        if (!f_.bitrate) return;
        ahead_ = std::clamp(ahead_ + double(bits) - perFrame_, -window_ / 2, 4 * window_);
    }
    static constexpr uint32_t kLeast = 10, kMost = 51; // what the engine takes

private:
    static double step(double qp) { return std::exp2(qp / 6); } // a quantizer's step doubles every 6
    double budget(bool key) const {
        const double rate = double(f_.fpsNum) / f_.fpsDen, group = std::max(2.0, std::min<double>(f_.keyInterval ? f_.keyInterval : 2 * rate, 10 * rate));
        const double ratio = std::clamp(0.7 * needs_[0] / std::max(needs_[1], 1.0), 1.0, 10.0); // a key frame's share
        const double share = perFrame_ * group / (group - 1 + ratio) * (key ? ratio : 1);
        const double most = (f_.peak > f_.bitrate ? double(f_.peak) / f_.bitrate : 1.5) * share;
        return std::clamp(share - ahead_ / std::max(rate / 2, 1.0), share / 4, most); // what is too much is saved within half a second
    }
    const vcn::Format f_;
    const double perFrame_, window_;
    double needs_[2], last_ = 26; // bits times the quantizer's step: key frames, others
    double ahead_ = 0;            // bits more than it should have been
    uint64_t seen_ = 0;
};

// Sizes in bytes, and offsets in the session's VRAM. Surfaces are NV12 in tiles of 4 KiB
struct EncodeLayout {
    uint32_t pitch, rows, surface;        // of the inputs and the encoder's own pictures
    struct Small { uint32_t width, rows, pitch, bytes; };
    Small quarter, eighth;                // those a quarter and an eighth as wide and high, which the search for motion starts with
    uint32_t vectors;
    uint32_t scratch[5], notes[3];        // rows that the engines keep; statistics that nobody reads
    uint64_t input[2], own[2], quarters[2], motion[2], bitstream, total;
    uint64_t eighths[2] = {}, lines = 0, more[9] = {}; // HEVC: and what encode_hevc.hpp says
    explicit EncodeLayout(const vcn::Format &f, uint32_t stream) {
        using vcn::align;
        const uint32_t width = align(f.width, 16), height = align(f.height, 16);
        pitch = align(width, 128), rows = align(height, 64), surface = align(pitch * rows / 2 * 3, 0x10000);
        const auto small = [](uint32_t w, uint32_t h) { return Small{w, h, align(w, 128), align(align(w, 128) * h / 2 * 3, 0x10000)}; };
        quarter = small((width + 63) / 64 * 16, align(((height + 63) / 64 + 1) / 2 * 16, 32) * 2);
        eighth = small(quarter.width / 2, align(quarter.rows / 2, 32) * 2);
        vectors = align(align(width, 32) / 16 * (align(height, 32) / 16) * 128 * 2, 0x10000);
        uint64_t at = 0;
        const auto take = [&](uint64_t bytes) { const uint64_t a = at; at = (at + bytes + 0xffff) & ~0xffffull; return a; };
        for (uint32_t &s : scratch) s = uint32_t(take(width / 16 * 64 * 16)); // four times what Mesa has, at least
        for (uint32_t &n : notes) n = uint32_t(take(0x40000));
        for (uint32_t i = 0; i < 2; ++i) input[i] = take(surface), own[i] = take(surface), quarters[i] = take(quarter.bytes), motion[i] = take(vectors);
        if (f.hevc) hevc(f, take);
        bitstream = take(uint64_t(stream) + 0x10000);
        total = at;
    }

private:
    void hevc(const vcn::Format &f, const std::function<uint64_t(uint64_t)> &take); // in encode_hevc.hpp
};

class Encode {
public:
    // kBytes: the register with the picture's size. kStatus: the one with how it went
    Encode(const vcn::Format &f, uint32_t stream, uint32_t mocs, uint32_t bytes, uint32_t status) : kBytes(bytes), kStatus(status), f_(f), l_(f, stream), mocs_(mocs << 1) {}
    virtual ~Encode() = default;
    const EncodeLayout &layout() const { return l_; }
    const uint32_t kBytes, kStatus;
    // frame: pictures since the key frame. turn: 0 or 1, in turns; the other one is the picture before
    struct Frame { uint32_t frame, key, turn, input, qp; };
    // Without an end. session: EncodeLayout::total bytes, as the engine sees them
    virtual std::vector<uint32_t> commands(uint64_t session, const Frame &p) const = 0;

protected:
    static constexpr uint32_t kWait = 0x68000100; // MFX_WAIT, and it stalls
    uint32_t use() const { return f_.preset == 0 ? 7 : f_.preset == 1 ? 4 : f_.preset == 2 ? 2 : 1; } // Intel's target usage: 1 is the best, 7 the fastest
    static void surface(VideoCommands &c, uint32_t i, uint32_t width, uint32_t height, uint32_t pitch, uint32_t rows) { // VDENC_SURFACE_STATE_FIELDS
        c[i] = (width - 1) << 4 | (height - 1) << 18, c[i + 1] = 3 | (pitch - 1) << 3 | 4 << 27, c[i + 2] = c[i + 3] = rows;
    }
    const vcn::Format f_;
    const EncodeLayout l_;
    const uint32_t mocs_;
};

class EncodeAvc final : public Encode {
public:
    // MFC_BITSTREAM_BYTECOUNT_FRAME, MFC_IMAGE_STATUS_CONTROL
    EncodeAvc(const vcn::Format &f, uint32_t stream, uint32_t mocs) : Encode(f, stream, mocs, 0x8a0, 0x8b8), wide_(vcn::align(f.width, 16) / 16), high_(vcn::align(f.height, 16) / 16) {}
    static constexpr uint32_t kFrameNumBits = 8;

    // The parameter sets, each with a start code. The program puts them in front of the stream
    static std::vector<uint8_t> parameter_sets(const vcn::Format &f) {
        std::vector<uint8_t> out;
        vcn::Bits s;
        const uint32_t width = vcn::align(f.width, 16), height = vcn::align(f.height, 16), cropX = (width - f.width) / 2, cropY = (height - f.height) / 2;
        s.u(0x67, 8), s.u(f.profile, 8), s.u(f.profile == 66 ? 0xc0 : f.profile == 77 ? 0x40 : 0, 8);
        s.u(vcn::h264_level(f), 8), s.ue(0);
        if (f.profile == 100) s.ue(1), s.ue(0), s.ue(0), s.u(0, 2); // 4:2:0, 8 bits
        s.ue(kFrameNumBits - 4), s.ue(2), s.ue(1), s.u(0, 1);       // shown in the order of decoding
        s.ue(width / 16 - 1), s.ue(height / 16 - 1), s.u(1, 1), s.u(1, 1);
        s.u(cropX || cropY, 1);
        if (cropX || cropY) s.ue(0), s.ue(cropX), s.ue(0), s.ue(cropY);
        s.u(1, 1), vcn::put_vui_start(s, f);
        s.u(f.timing, 1);
        if (f.timing) s.u(f.fpsDen, 32), s.u(f.fpsNum * 2, 32), s.u(0, 1);
        s.u(0, 1), s.u(0, 1), s.u(0, 1);
        s.u(1, 1), s.u(1, 1), s.ue(0), s.ue(0), s.ue(16), s.ue(16), s.ue(0), s.ue(1); // nothing is reordered
        s.trailing(), vcn::put_nal(out, s, 1);
        vcn::Bits p;
        p.u(0x68, 8), p.ue(0), p.ue(0), p.u(f.profile != 66, 1), p.u(0, 1), p.ue(0), p.ue(0), p.ue(0), p.u(0, 3); // CABAC but for Baseline
        p.se(0), p.se(0), p.se(0), p.u(1, 1), p.u(0, 1), p.u(0, 1); // slices say how they are filtered
        if (f.profile == 100) p.u(1, 1), p.u(0, 1), p.se(0);        // 8x8 transforms
        p.trailing(), vcn::put_nal(out, p, 1);
        return out;
    }

    std::vector<uint32_t> commands(uint64_t session, const Frame &p) const override {
        const bool inter = p.frame != 0, cabac = f_.profile != 66, large = f_.profile == 100;
        const uint32_t last = p.turn ^ 1, qp = std::clamp(p.qp, RateControl::kLeast, RateControl::kMost), before = (p.frame - 1) * 2;
        const uint64_t input = session + l_.input[p.input], own = session + l_.own[p.turn], other = session + l_.own[inter ? last : p.turn];
        VideoCommands c;
        c.raw({0x26u << 23 | 1 << 7 | 3, 0, 0, 0, 0});          // MI_FLUSH_DW: Video Pipeline Cache Invalidate
        c.raw({0x1du << 23, 1u << 9 | 0x300u << 16});           // MI_FORCE_WAKEUP: H.264's power
        c.begin(0x708b, 2), c[1] = 1 << 1;                      // VDENC_CONTROL_STATE: Vdenc Initialization
        c.raw({kWait});
        c.begin(0x7000, 5);                                     // MFX_PIPE_MODE_SELECT
        c[1] = 2 | 1 << 4 | 1 << 6 | 1 << 9 | 1 << 13 | 1 << 17; // H.264, encode, statistics, after the deblocking filter, with VDEnc, long format
        c.raw({kWait});
        const auto mfx = [&](uint32_t id, uint32_t width, uint32_t height, uint32_t pitch, uint32_t rows) { // MFX_SURFACE_STATE
            c.begin(0x7001, 6);
            c[1] = id, c[2] = (width - 1) << 4 | (height - 1) << 18, c[3] = 3 | (pitch - 1) << 3 | 1 << 27 | 4u << 28, c[4] = c[5] = rows;
        };
        mfx(0, wide_ * 16, high_ * 16, l_.pitch, l_.rows), mfx(4, wide_ * 16, high_ * 16, l_.pitch, l_.rows), mfx(5, l_.quarter.width, l_.quarter.rows, l_.quarter.pitch, l_.quarter.rows);
        c.begin(0x7002, 68); // MFX_PIPE_BUF_ADDR_STATE
        for (const uint32_t i : {3u, 51u, 57u, 60u, 64u}) c[i] = mocs_;
        c.buffer(4, own, mocs_), c.buffer(7, input, mocs_);
        c.buffer(10, session + l_.notes[0], mocs_), c.buffer(52, session + l_.notes[0], mocs_), c.buffer(65, session + l_.notes[1], mocs_);
        c.buffer(13, session + l_.scratch[0], mocs_), c.buffer(16, session + l_.scratch[1], mocs_);
        for (uint32_t i = 0; i < 16; ++i) c.address(19 + 2 * i, other);
        c.begin(0x7003, 26); // MFX_IND_OBJ_BASE_ADDR_STATE: where the stream goes
        for (const uint32_t i : {3u, 8u, 13u, 18u}) c[i] = mocs_;
        c.buffer(21, session + l_.bitstream, mocs_), c.address(24, session + l_.total);
        c.begin(0x7004, 10); // MFX_BSP_BUF_BASE_ADDR_STATE
        c.buffer(1, session + l_.scratch[2], mocs_), c[6] = c[9] = mocs_;

        const uint32_t use = Encode::use();
        c.begin(0x7080, 7); // VDENC_PIPE_MODE_SELECT
        c[1] = 2 | 1 << 15, c[2] = 1 | 1 << 3 | 15 << 8 | 5 << 16, c[3] = 3 | 3 << 8 | 4 << 24, c[5] = 1 << 17 | uint32_t(use > 2) << 8;
        c.begin(0x7081, 6), surface(c, 2, wide_ * 16, high_ * 16, l_.pitch, l_.rows), c[2] |= 1 << 3; // VDENC_SRC_SURFACE_STATE
        c.begin(0x7082, 6), surface(c, 2, wide_ * 16, high_ * 16, l_.pitch, l_.rows);                 // VDENC_REF_SURFACE_STATE
        c.begin(0x7083, 10), surface(c, 2, l_.quarter.width, l_.quarter.rows, l_.quarter.pitch, l_.quarter.rows); // VDENC_DS_REF_SURFACE_STATE
        c.begin(0x7084, 89);                                                                    // VDENC_PIPE_BUF_ADDR_STATE
        for (uint32_t i = 1; i <= 58; i += 3) c[i + 2] = mocs_;
        for (const uint32_t i : {62u, 65u, 68u, 86u}) c[i + 2] = mocs_;
        if (inter) c.buffer(1, session + l_.quarters[last], mocs_), c.buffer(22, other, mocs_), c.buffer(83, session + l_.motion[p.turn], mocs_);
        c[85] = mocs_;
        c.buffer(10, input, mocs_), c.buffer(16, session + l_.scratch[3], mocs_), c.buffer(34, session + l_.notes[2], mocs_);
        c.buffer(49, session + l_.quarters[p.turn], mocs_), c.buffer(77, session + l_.scratch[0], mocs_);

        c.begin(0x7100, 21); // MFX_AVC_IMG_STATE
        c[1] = std::min(wide_ * high_, 0xffffu), c[2] = (wide_ - 1) | (high_ - 1) << 16;
        c[4] = 1 << 2 | uint32_t(large) << 3 | 1 << 4 | uint32_t(cabac) << 7 | 1 << 8 | 1 << 10 | 1 << 12;
        c[5] = 0xf | 1 << 7 | 1 << 27;     // the limits of c[6] count; blocks that don't fit become plain samples
        c[6] = 2700 | 4095 << 16, c[10] = 1 << 14 | 1 << 15 | 0x3fff << 16 | 3u << 30; // any size is fine
        c[13] = inter ? 1 << 8 | 1 << 24 : 0;
        c[14] = 2 << 2 | 1 << 15 | (kFrameNumBits - 4) << 16;
        c.begin(0x708a, 23), cost(&c[1], inter, qp); // VDENC_CMD3
        c.begin(0x7085, 26);                         // VDENC_AVC_IMG_STATE
        c[1] = 0x301 | uint32_t(inter) << 2 | uint32_t(large) << 4 | uint32_t(inter) << 5 | 3 << 6;
        c[2] = use == 1 ? 0xc0029400u : use == 2 ? 0x70029400u : use < 6 ? 0x40028240u : 0x400281e0u;
        if (inter) c[2] |= use < 6 ? 7 : 4;
        c[3] = (high_ - 1) | wide_ << 16;
        c[4] = use < 3 ? 0x2000000 : use < 6 ? 0 : 0x800;
        if (inter) c[5] = 1u << 31 | 0xf << 8 | 0xf << 16;
        c[7] = 0xffff0000;
        const uint32_t level = vcn::h264_level(f_);
        c[8] = (level < 21 ? 0x2000000 : level < 31 ? 0x4000000 : 0x8000000) | 0x2000; // how far up and down vectors reach
        c[10] = inter ? 0x3200000 : 0x3e80000, c[11] = inter ? 0x9600640 : 0xbb807d0;
        c[12] = (inter && use > 5 ? 0xfff0000 : 0xf000000) | RateControl::kLeast | RateControl::kMost << 8;
        c[13] = inter ? 0x6400000 : 0x7d00000, c[14] = (inter && use > 5 ? 0xffe00000 : 0xff200000) | qp;
        c[15] = 0xbb80002 | (p.frame * 2 & 255) << 8, c[16] = 0xe100004 | (inter ? (before & 255) << 8 : 0), c[17] = 0x13880006, c[18] = 0x1f40000a, c[19] = 0x23280012;
        c[22] = 0x33000000, c[25] = use == 2 ? 0 : 0x6000c0;
        for (uint32_t k = 0; k < 4; ++k) { // MFX_QM_STATE and MFX_FQM_STATE: nothing is weighted
            c.begin(0x7007, 18), c[1] = k;
            for (uint32_t i = 0; i < (k < 2 ? 12u : 16u); ++i) c[2 + i] = 0x10101010;
        }
        for (uint32_t k = 0; k < 4; ++k) {
            c.begin(0x7008, 34), c[1] = k;
            for (uint32_t i = 0; i < (k < 2 ? 24u : 32u); ++i) c[2 + i] = 0x10001000;
        }

        if (inter) { // MFX_AVC_REF_IDX_STATE
            c.begin(0x7104, 10);
            for (uint32_t i = 2; i < 10; ++i) c[i] = 0x80808080;
            c[2] = 0x80808000;
        }
        const uint32_t intraRound = !inter ? 5 : qp < 35 ? 4 : qp < 39 ? 3 : qp < 43 ? 2 : qp < 47 ? 1 : 0, interRound = !inter ? 2 : qp < 31 ? 3 : qp < 39 ? 2 : qp < 43 ? 1 : 0;
        c.begin(0x7103, 11); // MFX_AVC_SLICE_STATE: one slice, all of the picture
        c[1] = inter ? 0 : 2, c[2] = inter ? 1 << 16 : 0, c[3] = qp << 16, c[5] = high_ << 16;
        c[6] = 1 << 13 | 1 << 16 | 1 << 17 | 1 << 19;
        c[9] = intraRound << 24 | 1 << 27 | interRound << 28 | uint32_t(inter) << 31;
        c.begin(0x708c, 4); // VDENC_AVC_SLICE_STATE
        c[1] = intraRound | 1 << 3 | interRound << 4 | uint32_t(inter) << 7;
        // MFX_PAK_INSERT_OBJECT: the first byte of the start code on its own, as the engine wants it, then the rest and the slice's header
        c.begin(0x7048, 3), c[1] = 8 << 8;
        vcn::Bits h;
        h.u(1, 24), h.u(inter ? 0x61 : 0x65, 8);
        h.ue(0), h.ue(inter ? 5 : 7), h.ue(0), h.u(p.frame & ((1 << kFrameNumBits) - 1), kFrameNumBits);
        if (!inter) h.ue(p.key & 1);  // two key frames in a row differ
        if (inter) h.u(0, 1), h.u(0, 1), h.u(0, 1); // the usual number of references, in the usual order, and none goes
        else h.u(0, 2);
        if (inter && cabac) h.ue(0);
        h.se(int32_t(qp) - 26), h.ue(0), h.se(0), h.se(0);
        const uint32_t words = (h.count() + 31) / 32;
        c.begin(0x7048, 2 + words);
        c[1] = 1 << 2 | 1 << 3 | 4 << 4 | (h.count() % 32 ? h.count() % 32 : 32) << 8 | 1 << 14; // the last one; start codes in it are prevented after 4 bytes
        c.bytes(2, h.bytes().data(), uint32_t(h.bytes().size()));
        c.begin(0x7088, 7); // VDENC_WEIGHTSOFFSETS_STATE
        for (uint32_t i = 1; i < 3; ++i) c[i] = 1 | 1 << 16;
        c.begin(0x7087, 3), c[1] = 1 << 28, c[2] = high_; // VDENC_WALKER_STATE: go
        c.raw({0x77800000, 1 << 1 | 1 << 3 | 1 << 4 | 1 << 17}); // VD_PIPELINE_FLUSH
        c.raw({0x26u << 23 | 3, 0, 0, 0, 0});                    // MI_FLUSH_DW
        return std::move(c.words);
    }

private:
    // VDENC_CMD3: what the choices of the encoder cost. Words 1 to 22 of h264_vdenc_cmd3_table, for streams without B pictures
    static void cost(uint32_t *w, bool inter, uint32_t qp) {
        static constexpr uint8_t kIntra[] = {28, 28, 28, 32, 36, 44, 48, 26, 30, 32, 36, 26, 30, 30, 24, 28, 24, 24, 20, 20, 22, 20, 20, 20, 18, 18, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 14, 14, 14, 14, 14};
        static constexpr uint8_t kInter[] = {12, 12, 12, 14, 16, 18, 20, 10, 12, 14, 16, 12, 14, 14, 14, 14, 12, 14, 14, 12, 14}; // and 14 from there on
        // Quantizers from 10: one value for a difference, one for its square
        static constexpr uint32_t kLambdas[2][42] = {
            {0x20002, 0x20002, 0x20002, 0x20003, 0x30004, 0x30005, 0x40006, 0x40008, 0x5000a, 0x5000d, 0x60010, 0x70014, 0x8001a, 0x90021,
             0xa0029, 0xb0034, 0xd0042, 0xe0053, 0x100068, 0x120084, 0x1400a6, 0x1700d1, 0x1a0108, 0x1d014c, 0x2101a3, 0x250210, 0x290299, 0x2e0346,
             0x340420, 0x3a0533, 0x42068d, 0x4a0841, 0x530a66, 0x5d0d1a, 0x681082, 0x7514cc, 0x841a34, 0x942104, 0xa62999, 0xba3469, 0xd14209, 0xeb5333},
            {0x30003, 0x30003, 0x30003, 0x40004, 0x40005, 0x50006, 0x50008, 0x6000a, 0x7000c, 0x80010, 0x90014, 0xa0019, 0xb0020, 0xc0028,
             0xe0033, 0x100040, 0x120051, 0x140066, 0x160081, 0x1900a2, 0x1c00cc, 0x200102, 0x240145, 0x280199, 0x2d0204, 0x33028a, 0x390333, 0x400408,
             0x480514, 0x510666, 0x5b0810, 0x660a28, 0x730ccc, 0x811020, 0x911451, 0xa21999, 0xb62041, 0xcd28a3, 0xe63333, 0x1024082, 0x1225146, 0x1456666}};
        const uint32_t i = qp - 10;
        w[0] = 0x05010000, w[1] = qp < 42 ? 0x1a1a0a0a : qp == 42 ? 0x1f1a0a0a : qp == 43 ? 0x2a1a0a0a : 0x2d1f0a0a;
        if (inter) {
            w[2] = 0x1c140c04, w[3] = 0x3c342c24, w[4] = 0x5c544c44, w[5] = 0x16100a03, w[6] = 0x302a231d, w[7] = 0x4a433d36;
            w[11] = 0x101a061d, w[12] = 0x0c040000;
        } else w[12] = 4;
        w[13] = 0x0c240400, w[15] = uint32_t(!inter ? kIntra[i] : i < sizeof kInter ? kInter[i] : 14) << 16, w[16] = inter ? 0x20103506 : 0x0c0e2406;
        w[21] = kLambdas[inter][i];
    }
    const uint32_t wide_, high_;
};

} // namespace windfall::intel
