// SPDX-License-Identifier: MIT
#pragma once
// What the video encoder of a VCN 4.0 or 5.0 block (RDNA3, RDNA4) is told: its command packages, and the H.264 and HEVC headers that
// the driver writes itself. Portable, without any access to a card.
// The packages follow Mesa's radeonsi (radeon_vcn_enc*.c, ac_vcn_enc.c: MIT, Copyright Advanced Micro Devices, Inc.); the
// headers follow ITU-T H.264 and H.265. One reference picture, no B pictures, 8 bits, 4:2:0.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace windfall::vcn {

struct Format {
    uint32_t hevc = 0;
    uint32_t width = 0, height = 0;
    uint32_t fpsNum = 30, fpsDen = 1;
    uint32_t timing = 1;  // the headers say the frame rate; 0: it is a guess, and they allow for 60
    uint32_t bitrate = 0; // bits per second; 0: constant quality by qp
    uint32_t peak = 0;    // above bitrate: variable up to this; else constant
    uint32_t vbvBits = 0; // 0: one second's worth
    uint32_t qp = 24;
    uint32_t keyInterval = 0; // in frames; 0: only the first and those asked for
    uint32_t preset = 2;      // 0 speed, 1 balance, 2 quality, 3 high quality
    uint32_t profile = 100;   // H.264's profile_idc: 66, 77 or 100. HEVC is always Main
    uint32_t fullRange = 0;
    uint32_t primaries = 0, transfer = 0, matrix = 0; // ITU-T H.273; 0: not said
};

constexpr uint32_t kSessionBytes = 128u << 10, kFeedbackBytes = 4096, kPictures = 34;
constexpr uint32_t kNotesBytes = 1024; // VCN 5: the encoder's own, for each reference picture
constexpr uint32_t align(uint32_t v, uint32_t to) { return (v + to - 1) / to * to; }
constexpr bool usable(const Format &f) {
    const uint32_t most = f.hevc ? 8192 : 4096;
    return f.width >= 128 && f.height >= 128 && f.width <= most && f.height <= (f.hevc ? 4352 : 4096) && !(f.width % 2) &&
           !(f.height % 2) && f.fpsNum && f.fpsDen && f.fpsNum <= 1u << 30 && f.fpsNum / f.fpsDen <= 1000 && f.fpsDen / f.fpsNum < 8 &&
           f.bitrate <= 400000000 && f.peak <= 400000000 && f.qp <= 51 && f.preset <= 3 && f.hevc <= 1 &&
           f.fullRange <= 1 && f.timing <= 1 && (f.primaries | f.transfer | f.matrix) <= 255 &&
           (f.hevc || f.profile == 66 || f.profile == 77 || f.profile == 100);
}

// Sizes of the buffers a session needs in VRAM.
struct Layout {
    uint32_t width, height;    // aligned as the encoder wants them
    uint32_t pitch, input;     // the input picture (NV12): bytes per line, bytes
    uint32_t recPitch, recLuma, recChroma, references; // the encoder's own two pictures
    uint32_t bitstream;
    explicit Layout(const Format &f) {
        width = align(f.width, f.hevc ? 64 : 16), height = align(f.height, 16);
        pitch = align(width, 256);
        input = align(pitch * height * 3 / 2, 4096);
        recPitch = align(width, 256);
        recLuma = align(recPitch * std::max(256u, align(height, f.hevc ? 64 : 16)), 256);
        recChroma = align(recLuma / 2, 256);
        references = align(2 * (recLuma + recChroma + kNotesBytes), 4096);
        bitstream = align(width * height * 3 / 2 + 4096, 4096); // no picture is larger than its input
    }
};

// Bits, the most significant first.
class Bits {
public:
    void u(uint32_t v, unsigned n) {
        while (n--) {
            if (!(count_ % 8)) bytes_.push_back(0);
            bytes_.back() |= uint8_t((v >> n & 1) << (7 - count_++ % 8));
        }
    }
    void ue(uint32_t v) {
        unsigned n = 0;
        while ((v + 1) >> (n + 1)) ++n;
        u(0, n), u(v + 1, n + 1);
    }
    void se(int32_t v) { ue(v > 0 ? 2 * uint32_t(v) - 1 : 2 * uint32_t(-v)); }
    void trailing() {
        u(1, 1);
        if (count_ % 8) u(0, 8 - count_ % 8);
    }
    unsigned count() const { return count_; }
    const std::vector<uint8_t> &bytes() const { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
    unsigned count_ = 0;
};

// One NAL unit with a start code; `header` bytes of it are the NAL unit header.
inline void put_nal(std::vector<uint8_t> &out, const Bits &b, unsigned header) {
    out.insert(out.end(), {0, 0, 0, 1});
    unsigned zeros = 0;
    for (size_t i = 0; i < b.bytes().size(); ++i) {
        const uint8_t v = b.bytes()[i];
        if (i >= header && zeros >= 2 && v <= 3) out.push_back(3), zeros = 0;
        out.push_back(v);
        zeros = i < header || v ? 0 : zeros + 1;
    }
}

// The frame rate a level has to allow.
inline Format at_most(Format f) {
    if (!f.timing && f.fpsNum / f.fpsDen < 60) f.fpsNum = 60, f.fpsDen = 1;
    return f;
}
// The smallest level that allows the picture size, the rate of blocks and the bit rate (H.264 table A-1, H.265 A.8, A.9).
inline uint32_t h264_level(const Format &given) {
    const Format f = at_most(given);
    struct Level { uint32_t idc, blocksPerSecond, blocks, kbits; };
    constexpr Level levels[] = {{30, 40500, 1620, 10000}, {31, 108000, 3600, 14000}, {32, 216000, 5120, 20000},
                                {40, 245760, 8192, 20000}, {41, 245760, 8192, 50000}, {42, 522240, 8704, 50000},
                                {50, 589824, 22080, 135000}, {51, 983040, 36864, 240000}, {52, 2073600, 36864, 240000},
                                {60, 4177920, 139264, 240000}, {61, 8355840, 139264, 480000}, {62, 16711680, 139264, 800000}};
    const uint64_t blocks = uint64_t(align(f.width, 16) / 16) * (align(f.height, 16) / 16);
    const uint32_t side = std::max(align(f.width, 16), align(f.height, 16)) / 16;
    const uint64_t kbits = std::max(f.bitrate, f.peak) / 1000 * (f.profile == 100 ? 4ull : 5ull) / 5;
    for (const Level &l : levels)
        if (blocks <= l.blocks && uint64_t(side) * side <= 8ull * l.blocks && kbits <= l.kbits &&
            blocks * f.fpsNum <= uint64_t(l.blocksPerSecond) * f.fpsDen)
            return l.idc;
    return 62;
}
inline uint32_t hevc_level(const Format &given) {
    const Format f = at_most(given);
    struct Level { uint32_t idc, samples; uint64_t samplesPerSecond; uint32_t kbits; };
    constexpr Level levels[] = {{90, 552960, 16588800, 6000}, {93, 983040, 33177600, 10000}, {120, 2228224, 66846720, 12000},
                                {123, 2228224, 133693440, 20000}, {150, 8912896, 267386880, 25000}, {153, 8912896, 534773760, 40000},
                                {156, 8912896, 1069547520, 60000}, {180, 35651584, 1069547520, 60000},
                                {183, 35651584, 2139095040, 120000}, {186, 35651584, 4278190080, 240000}};
    const uint64_t samples = uint64_t(align(f.width, 64)) * align(f.height, 16);
    const uint32_t side = std::max(align(f.width, 64), align(f.height, 16));
    for (const Level &l : levels)
        if (samples <= l.samples && uint64_t(side) * side <= 8ull * l.samples && std::max(f.bitrate, f.peak) / 1000 <= l.kbits &&
            samples * f.fpsNum <= l.samplesPerSecond * f.fpsDen)
            return l.idc;
    return 186;
}

constexpr unsigned kFrameNumBits = 8, kPocBits = 8; // both count from each key frame

// Colors and frame rate, which both standards write alike up to here.
inline void put_vui_start(Bits &b, const Format &f) {
    b.u(1, 1), b.u(1, 8); // aspect_ratio_info: square
    b.u(0, 1);            // overscan
    b.u(1, 1), b.u(5, 3), b.u(f.fullRange, 1);
    const bool colors = f.primaries || f.transfer || f.matrix;
    b.u(colors, 1);
    if (colors)
        for (const uint32_t v : {f.primaries, f.transfer, f.matrix}) b.u(v ? v : 2, 8); // 2: unspecified
    b.u(0, 1); // chroma_loc_info
}

// The parameter sets, each with a start code (Annex B).
inline std::vector<uint8_t> headers(const Format &f) {
    std::vector<uint8_t> out;
    const Layout l(f);
    const uint32_t cropX = (l.width - f.width) / 2, cropY = (l.height - f.height) / 2;
    if (!f.hevc) {
        Bits s;
        s.u(0x67, 8), s.u(f.profile, 8);
        s.u(f.profile == 66 ? 0xc0 : f.profile == 77 ? 0x40 : 0, 8); // constraint_set0 and 1
        s.u(h264_level(f), 8), s.ue(0);
        if (f.profile == 100) s.ue(1), s.ue(0), s.ue(0), s.u(0, 2); // 4:2:0, 8 bits
        s.ue(kFrameNumBits - 4), s.ue(0), s.ue(kPocBits - 4);
        s.ue(1), s.u(0, 1); // one reference picture
        s.ue(l.width / 16 - 1), s.ue(l.height / 16 - 1), s.u(1, 1), s.u(1, 1);
        s.u(cropX || cropY, 1);
        if (cropX || cropY) s.ue(0), s.ue(cropX), s.ue(0), s.ue(cropY);
        s.u(1, 1), put_vui_start(s, f);
        s.u(f.timing, 1);
        if (f.timing) s.u(f.fpsDen, 32), s.u(f.fpsNum * 2, 32), s.u(0, 1); // two ticks per frame
        s.u(0, 1), s.u(0, 1), s.u(0, 1);                                // no HRD, no pic_struct
        s.u(1, 1), s.u(1, 1), s.ue(0), s.ue(0), s.ue(16), s.ue(16), s.ue(0), s.ue(1); // nothing is reordered
        s.trailing(), put_nal(out, s, 1);
        Bits p;
        p.u(0x68, 8), p.ue(0), p.ue(0);
        p.u(f.profile != 66, 1), p.u(0, 1), p.ue(0), p.ue(0), p.ue(0), p.u(0, 3); // CABAC but for Baseline
        p.se(0), p.se(0), p.se(0), p.u(0, 3);
        p.trailing(), put_nal(out, p, 1);
        return out;
    }
    const auto profile = [&](Bits &b) {
        b.u(1, 8), b.u(0x60000000, 32); // Main tier, Main profile
        b.u(9, 4), b.u(0, 32), b.u(0, 12); // progressive, frames only
        b.u(hevc_level(f), 8);
    };
    const auto pictures = [](Bits &b) { b.u(1, 1), b.ue(1), b.ue(0), b.ue(0); }; // two in the buffer, nothing reordered
    Bits v;
    v.u(0x4001, 16), v.u(0, 4), v.u(3, 2), v.u(0, 6), v.u(0, 3), v.u(1, 1), v.u(0xffff, 16);
    profile(v), pictures(v);
    v.u(0, 6), v.ue(0), v.u(0, 1), v.u(0, 1);
    v.trailing(), put_nal(out, v, 2);
    Bits s;
    s.u(0x4201, 16), s.u(0, 4), s.u(0, 3), s.u(1, 1);
    profile(s);
    s.ue(0), s.ue(1), s.ue(l.width), s.ue(l.height);
    s.u(cropX || cropY, 1);
    if (cropX || cropY) s.ue(0), s.ue(cropX), s.ue(0), s.ue(cropY);
    s.ue(0), s.ue(0), s.ue(kPocBits - 4);
    pictures(s);
    s.ue(0), s.ue(3), s.ue(0), s.ue(3), s.ue(4), s.ue(4); // blocks of 8 to 64, transforms of 4 to 32, as Mesa has them
    s.u(0, 1), s.u(1, 1), s.u(1, 1), s.u(0, 1);           // no scaling lists; AMP; SAO; no PCM
    s.ue(1), s.ue(1), s.ue(0), s.ue(0), s.u(1, 1);        // one reference picture set: the picture before
    s.u(0, 1), s.u(0, 1), s.u(0, 1);                      // no long-term pictures, temporal vectors or strong smoothing
    s.u(1, 1), put_vui_start(s, f);
    s.u(0, 3), s.u(0, 1);                                         // neutral chroma, fields, frame_field_info; window
    s.u(f.timing, 1);
    if (f.timing) s.u(f.fpsDen, 32), s.u(f.fpsNum, 32), s.u(0, 2); // without HRD
    s.u(0, 1), s.u(0, 1);                                         // no restrictions, no extension
    s.trailing(), put_nal(out, s, 2);
    Bits p;
    p.u(0x4401, 16), p.ue(0), p.ue(0);
    p.u(1, 1); // dependent_slice_segments_enabled: the firmware's slice headers have it so
    p.u(0, 1), p.u(0, 3), p.u(0, 1), p.u(0, 1), p.ue(0), p.ue(0), p.se(0), p.u(0, 1), p.u(0, 1);
    p.u(f.bitrate != 0, 1); // cu_qp_delta_enabled: the rate control needs it
    if (f.bitrate) p.ue(0);
    p.se(0), p.se(0), p.u(0, 1), p.u(0, 2), p.u(0, 1), p.u(0, 1), p.u(0, 1); // no offsets, weights, bypass, tiles, wavefronts
    p.u(1, 1), p.u(0, 1), p.u(0, 1), p.u(0, 1), p.ue(0), p.u(0, 1), p.u(0, 1); // loop filter across slices
    p.trailing(), put_nal(out, p, 2);
    return out;
}

// The packages for one session. Each function gives the commands of one submission.
class Encoder {
public:
    struct Buffers {
        uint64_t session, references;           // for the session's whole life
        uint64_t input, bitstream, feedback;    // for one frame; addresses as the card has them
        uint32_t offset;                        // where the frame goes in bitstream, in bytes, a multiple of 16
    };
    // generation: of VCN. firmwareInterface: the minor version; Mesa knows them up to these
    Encoder(const Format &f, uint32_t firmwareInterface, uint32_t generation = 4)
        : f_(f), l_(f), five_(generation >= 5), minor_(std::min(firmwareInterface, five_ ? 10u : 15u)) {}
    const Layout &layout() const { return l_; }
    const Format &format() const { return f_; }
    bool next_is_key() const { return !frames_ || force_ || (f_.keyInterval && sinceKey_ >= f_.keyInterval); }
    void force_key() { force_ = true; }

    std::vector<uint32_t> begin(const Buffers &b) {
        start(b, 0);
        op(kInitialize);
        std::vector<uint32_t> init = {f_.hevc ? 0u : 1u, l_.width, l_.height, l_.width - f_.width, l_.height - f_.height};
        init.resize(five_ ? 10 : 11);
        put(3, init);
        put(4, {1, 1});
        put(6, {rate_control(), 64}); // the buffer starts full
        put(0x18, {0});
        put(5, {0});
        const uint32_t peak = std::max(f_.peak, f_.bitrate);
        const auto each = [&](uint32_t rate) { return uint64_t(rate) * f_.fpsDen / f_.fpsNum; };
        const uint64_t rest = uint64_t(peak) * f_.fpsDen % f_.fpsNum;
        put(7, {f_.bitrate, peak, f_.fpsNum, f_.fpsDen, f_.vbvBits ? f_.vbvBits : peak, uint32_t(each(f_.bitrate)),
                uint32_t(each(peak)), uint32_t((rest << 32) / f_.fpsNum)});
        put(5, {0});
        put(five_ ? 8 : 0x1d, {f_.qp, std::min(f_.qp + 2, 51u), std::min(f_.qp + 4, 51u), 0, 51, 0, 51, 0, 51, 0, 0, 0, 0, 0, 0, 0});
        op(kInitRc), op(kInitRcVbv);
        return finish();
    }

    std::vector<uint32_t> frame(const Buffers &b) {
        const bool key = next_is_key();
        if (key) sinceKey_ = 0, force_ = false, idr_ += frames_ != 0;
        const uint32_t recon = sinceKey_ & 1, poc = sinceKey_ * (f_.hevc ? 1 : 2);
        start(b, 1);
        slices();
        put(5, {0});
        put(9, {f_.bitrate != 0, 0, 0, 0, 0}); // variance-based quantization wants rate control
        slices();
        const bool cabac = f_.profile != 66;
        if (f_.hevc) {
            if (five_) put(0x100002, {0, 0, 0, 0, 0, 1, 1, 1, 0, f_.bitrate != 0});
            else put(0x100002, {0, 0, 0, 0, 0, 1, 1, 1, f_.bitrate != 0});
            put(0x100003, {1, 0, 0, 0, 0, 0, 0});
        } else {
            if (five_) put(0x200002, {0, cabac, 0, /* 8x8 transforms: */ 0, 1, 1, f_.profile, h264_level(f_), 0, 0});
            else put(0x200002, {0, cabac, 0, 1, 1, f_.profile, h264_level(f_), 0, 0});
            put(0x200004, {0, 0, 0, 0, 0});
        }
        put(0xb, f_.hevc ? hevc_slice(key) : h264_slice(key));
        const uint64_t chroma = b.input + uint64_t(l_.pitch) * l_.height;
        // The second pitch counts pairs of U and V
        const uint32_t before = key ? ~0u : recon ^ 1;
        std::vector<uint32_t> params = {key ? 2u : 1u, l_.bitstream - b.offset, hi(b.input), lo(b.input), hi(chroma), lo(chroma),
                                        l_.pitch, l_.pitch / 2, 0};
        if (!five_) params.push_back(before);
        params.push_back(recon);
        put(0xf, params);
        if (five_) reference_lists(before, poc);
        else if (!f_.hevc)
            put(0x200003, {0, poc, 0, key ? 0u : sinceKey_ == 1 ? 2u : 1u, 0, 0, key ? 0 : poc - 2, ~0u, 0, 0, 0, 0, ~0u, 0, 0, 0, 0, 1});
        if (five_) references5(b.references);
        else references(b.references);
        put(0x12, {0, hi(b.bitstream), lo(b.bitstream), l_.bitstream, b.offset});
        put(0x15, {0, hi(b.feedback), lo(b.feedback), 16, 40});
        put(0x10, {0, 0, 0});
        put(0x14, {0, 0, 0, 0});
        put(0xc, {0, 0, 0, 0, 0, 0, 0}); // NV12; both ranges alike, so that nothing is converted
        put(0xd, std::vector<uint32_t>(five_ ? 5 : 4)); // 8 bits
        // The fastest preset can't do SAO
        op(kPreset + std::max(f_.preset, f_.hevc ? 1u : 0u));
        op(kEncode);
        ++frames_, ++sinceKey_;
        return finish();
    }

    std::vector<uint32_t> end(const Buffers &b) {
        start(b, 0);
        op(kClose);
        return finish();
    }

private:
    static constexpr uint32_t kInitialize = 0x01000001, kClose = 0x01000002, kEncode = 0x01000003, kInitRc = 0x01000004,
                              kInitRcVbv = 0x01000005, kPreset = 0x01000006;
    static uint32_t hi(uint64_t v) { return uint32_t(v >> 32); }
    static uint32_t lo(uint64_t v) { return uint32_t(v); }
    uint32_t rate_control() const { return !f_.bitrate ? 0 : f_.peak > f_.bitrate ? 2 : 3; }

    void put(uint32_t id, const std::vector<uint32_t> &payload) {
        ib_.push_back(uint32_t(payload.size() + 2) * 4), ib_.push_back(id);
        ib_.insert(ib_.end(), payload.begin(), payload.end());
    }
    void op(uint32_t id) { put(id, {}); }
    void start(const Buffers &b, uint32_t feedbacks) {
        ib_ = {16, 0x30000001, 2, 0}; // RADEON_VCN_ENGINE_INFO, for the encoder; finish() fills in the size
        put(1, {1u << 16 | minor_, hi(b.session), lo(b.session), 0});
        task_ = ib_.size();
        put(2, {0, ++taskId_, feedbacks});
    }
    std::vector<uint32_t> finish() {
        ib_[3] = uint32_t(ib_.size()) * 4;
        ib_[task_ + 2] = uint32_t(ib_.size() - task_) * 4;
        return std::move(ib_);
    }
    void slices() { // one for the whole picture
        if (f_.hevc) {
            const uint32_t blocks = (l_.width / 64) * (align(l_.height, 64) / 64);
            put(0x100001, {0, blocks, blocks});
        } else {
            put(0x200001, {0, (l_.width / 16) * (l_.height / 16)});
        }
    }
    void references(uint64_t at) {
        std::vector<uint32_t> p = {hi(at), lo(at), 2, l_.recPitch, l_.recPitch, 2}; // tiled as RENCODE_REC_SWIZZLE_MODE_256B_D
        for (uint32_t i = 0; i < kPictures; ++i) {
            const uint32_t from = i * (l_.recLuma + l_.recChroma);
            p.insert(p.end(), {i < 2 ? from : 0, i < 2 ? from + l_.recLuma : 0, 0, 0});
        }
        p.resize(p.size() + 2 + 4 * kPictures + 5); // no first pass
        put(0x11, p);
    }

    // VCN 5: which reference picture each picture uses, or ~0 (radeon_enc_encode_params_h264 and _hevc)
    void reference_lists(uint32_t before, uint32_t poc) {
        const bool none = before == ~0u;
        std::vector<uint32_t> p;
        if (f_.hevc) {
            p.resize(17);
            p[0] = before, p[15] = !none; // 15 entries, how many count, the one for long starts of motion vectors
            put(0x100004, p);
        } else {
            p.resize(75);
            p[1] = poc, p[5] = before, p[37] = !none; // from 5: list 0 and its count, list 1 and its count
            p[72] = none ? ~0u : 0, p[74] = ~0u;      // two pairs of a list and an entry in it
            put(0x200003, p);
        }
    }
    void references5(uint64_t at) { // radeon_enc_ctx_tier2: each picture by its address
        std::vector<uint32_t> p = {0, 0, 2};
        const uint32_t each = l_.recLuma + l_.recChroma;
        for (uint32_t i = 0; i < 2; ++i) {
            const uint64_t luma = at + i * each, chroma = luma + l_.recLuma, notes = at + 2 * each + i * kNotesBytes;
            p.insert(p.end(), {hi(luma), lo(luma), l_.recPitch, hi(chroma), lo(chroma), l_.recPitch / 2, 0, 0, 0,
                               1, // RENCODE_REC_SWIZZLE_MODE_256B_D_VCN5
                               hi(notes), lo(notes), f_.hevc ? 0 : ~0u, 0, 0}); // ~0: nothing for B pictures
        }
        p.resize(3 + 2 * 15 * kPictures + 6); // no first pass
        put(0x11, p);
    }

    // A slice header with gaps that the firmware fills in: bits to copy, and what goes between them.
    struct Template {
        std::vector<uint32_t> words, steps;
        void copy(const Bits &b) { // Mesa has steps of 0 bits too
            for (size_t i = 0; i < b.bytes().size(); i += 4) {
                uint32_t w = 0;
                for (size_t k = 0; k < 4; ++k) w = w << 8 | (i + k < b.bytes().size() ? b.bytes()[i + k] : 0);
                words.push_back(w);
            }
            steps.insert(steps.end(), {1, b.count()});
        }
        void gap(uint32_t what) { steps.insert(steps.end(), {what, 0}); }
        std::vector<uint32_t> payload() {
            words.resize(16), steps.resize(32); // step 0 ends it
            words.insert(words.end(), steps.begin(), steps.end());
            return words;
        }
    };
    std::vector<uint32_t> h264_slice(bool key) const {
        Template t;
        Bits nal, a;
        nal.u(key ? 0x65 : 0x61, 8), t.copy(nal);
        t.gap(0x20000); // first_mb_in_slice
        a.ue(key ? 7 : 5), a.ue(0), a.u(sinceKey_, kFrameNumBits);
        if (key) a.ue(idr_ & 1);
        a.u(sinceKey_ * 2, kPocBits);
        if (key) a.u(0, 2);          // dec_ref_pic_marking
        else a.u(0, 3);              // the usual one reference in the usual list; dec_ref_pic_marking
        if (!key && f_.profile != 66) a.ue(0); // cabac_init_idc
        t.copy(a);
        t.gap(0x20001); // slice_qp_delta
        return t.payload();
    }
    std::vector<uint32_t> hevc_slice(bool key) const {
        Template t;
        Bits nal, a, c, d;
        nal.u((key ? 19u : 1u) << 9 | 1, 16), t.copy(nal); // IDR_W_RADL, TRAIL_R
        t.gap(0x10001); // first_slice_segment_in_pic_flag
        if (key) a.u(0, 1);
        a.ue(0), t.copy(a);
        if (five_ && minor_ >= 8) t.gap(0x10007), t.gap(0x10006); // dependent_slice_segment_flag, the segment's address
        else t.gap(0x10002);                                      // both
        t.gap(0x10000);
        c.ue(key ? 2 : 1);
        if (!key) c.u(sinceKey_, kPocBits), c.u(1, 1); // the parameter set's only reference picture set
        t.copy(c);
        t.gap(0x10004); // SAO
        if (!key) d.u(0, 1), d.ue(0); // one reference; five merge candidates
        t.copy(d);
        t.gap(0x10003); // slice_qp_delta
        t.gap(0x10005); // slice_loop_filter_across_slices_enabled_flag
        return t.payload();
    }

    Format f_;
    Layout l_;
    bool five_;
    uint32_t minor_;
    std::vector<uint32_t> ib_;
    size_t task_ = 0;
    uint32_t taskId_ = 0, frames_ = 0, sinceKey_ = 0, idr_ = 0;
    bool force_ = false;
};

// The bytes of a frame from what the encoder writes into the feedback buffer; 0: it failed.
template <class Read> uint32_t coded_bytes(const Read &dword) { return dword(1) ? dword(6) - dword(8) : 0; }

// Where the NAL units of a stream with start codes are: offset and size of each, without its start code.
inline std::vector<std::pair<size_t, size_t>> nal_units(const uint8_t *p, size_t bytes) {
    std::vector<std::pair<size_t, size_t>> out;
    size_t at = 0;
    bool in = false;
    const auto end = [&](size_t to) {
        while (to > at && !p[to - 1]) --to; // a longer start code, or padding
        if (in && to > at) out.push_back({at, to - at});
    };
    for (size_t i = 0; i + 3 <= bytes; ++i)
        if (!p[i] && !p[i + 1] && p[i + 2] == 1) end(i), in = true, at = i + 3, i += 2;
    end(bytes);
    return out;
}

} // namespace windfall::vcn
