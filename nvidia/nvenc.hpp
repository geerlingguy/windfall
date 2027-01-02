// SPDX-License-Identifier: MIT
#pragma once
// What the video encoder (NVENC) of a GA10x, AD10x or Blackwell card is told, for one H.264 or HEVC stream of 8-bit NV12 pictures. Portable, without
// any access to a card.
// Nvidia documents the structures and methods up to class C9B7 (video_abi.hpp). Which values the engine wants, and what the headers
// leave out, follows mickys' nvenc client (github.com/mickys/nvenc: enc.c, h264hdr.c, hevchdr.c; MIT, Copyright (c) 2026 mickys).
#include "nvdec.hpp"
#include "nvenc_controls.hpp"

namespace windfall::nvidia::video {

constexpr uint32_t kFrameNumBits = 8, kPocBits = 8;
constexpr uint32_t references(const vcn::Format &f) { return f.preset ? 2 : 1; } // pictures that one may refer to

// The parameter sets, each with a start code: the engine makes only the slices. Nothing in them depends on the card's answers.
inline std::vector<uint8_t> parameter_sets(const vcn::Format &f) {
    using vcn::Bits;
    std::vector<uint8_t> out;
    const uint32_t unit = f.hevc ? 32 : 16, width = vcn::align(f.width, unit), height = vcn::align(f.height, unit);
    const uint32_t cropX = (width - f.width) / 2, cropY = (height - f.height) / 2, refs = references(f);
    const auto crop = [&](Bits &b) {
        b.u(cropX || cropY, 1);
        if (cropX || cropY) b.ue(0), b.ue(cropX), b.ue(0), b.ue(cropY);
    };
    if (!f.hevc) {
        Bits s;
        s.u(0x67, 8), s.u(f.profile, 8);
        s.u(f.profile == 66 ? 0xc0 : f.profile == 77 ? 0x40 : 0, 8); // constraint_set0 and 1
        s.u(vcn::h264_level(f), 8), s.ue(0);
        if (f.profile == 100) s.ue(1), s.ue(0), s.ue(0), s.u(0, 2); // 4:2:0, 8 bits
        s.ue(kFrameNumBits - 4), s.ue(2), s.ue(refs), s.u(0, 1);    // shown in the order of decoding
        s.ue(width / 16 - 1), s.ue(height / 16 - 1), s.u(1, 1), s.u(1, 1);
        crop(s);
        s.u(1, 1), vcn::put_vui_start(s, f);
        s.u(f.timing, 1);
        if (f.timing) s.u(f.fpsDen, 32), s.u(f.fpsNum * 2, 32), s.u(0, 1); // two ticks per frame
        s.u(0, 1), s.u(0, 1), s.u(0, 1);                                // no HRD, no pic_struct
        s.u(1, 1), s.u(1, 1), s.ue(0), s.ue(0), s.ue(16), s.ue(16), s.ue(0), s.ue(refs); // nothing is reordered
        s.trailing(), vcn::put_nal(out, s, 1);
        Bits p;
        p.u(0x68, 8), p.ue(0), p.ue(0), p.u(f.profile != 66, 1), p.u(0, 1), p.ue(0); // CABAC but for Baseline
        p.ue(refs - 1), p.ue(0), p.u(0, 3), p.se(0), p.se(0), p.se(0);
        p.u(1, 1), p.u(0, 1), p.u(0, 1); // deblocking_filter_control_present
        if (f.profile == 100) p.u(1, 1), p.u(0, 1), p.se(0); // 8x8 transforms
        p.trailing(), vcn::put_nal(out, p, 1);
        return out;
    }
    const auto profile = [&](Bits &b) {
        b.u(1, 8), b.u(0x60000000, 32);    // Main tier, Main profile
        b.u(9, 4), b.u(0, 32), b.u(0, 12); // progressive, frames only
        b.u(vcn::hevc_level(f), 8);
    };
    const auto pictures = [&](Bits &b) { b.u(1, 1), b.ue(refs), b.ue(0), b.ue(0); }; // in the buffer, minus 1; nothing reordered
    Bits v;
    v.u(0x4001, 16), v.u(0, 4), v.u(3, 2), v.u(0, 6), v.u(0, 3), v.u(1, 1), v.u(0xffff, 16);
    profile(v), pictures(v);
    v.u(0, 6), v.ue(0), v.u(0, 1), v.u(0, 1);
    v.trailing(), vcn::put_nal(out, v, 2);
    Bits s;
    s.u(0x4201, 16), s.u(0, 4), s.u(0, 3), s.u(1, 1);
    profile(s);
    s.ue(0), s.ue(1), s.ue(width), s.ue(height);
    crop(s);
    s.ue(0), s.ue(0), s.ue(kPocBits - 4);
    pictures(s);
    s.ue(1), s.ue(1), s.ue(0), s.ue(3), s.ue(3), s.ue(3); // blocks of 16 and 32, transforms of 4 to 32
    s.u(0, 1), s.u(1, 1), s.u(1, 1), s.u(0, 1);           // no scaling lists; AMP; SAO; no PCM
    s.ue(1), s.ue(refs), s.ue(0);                         // a reference picture set that no slice uses: they bring their own
    for (uint32_t i = 0; i < refs; ++i) s.ue(0), s.u(0, 1);
    s.u(0, 1), s.u(0, 1), s.u(0, 1);                      // no long-term pictures, temporal vectors or strong smoothing
    s.u(1, 1), vcn::put_vui_start(s, f);
    s.u(0, 3), s.u(0, 1);                                         // neutral chroma, fields, frame_field_info; window
    s.u(f.timing, 1);
    if (f.timing) s.u(f.fpsDen, 32), s.u(f.fpsNum, 32), s.u(0, 2); // without HRD
    s.u(0, 1), s.u(0, 1);                                         // no restrictions, no extension
    s.trailing(), vcn::put_nal(out, s, 2);
    Bits p;
    p.u(0x4401, 16), p.ue(0), p.ue(0);
    p.u(0, 5), p.u(0, 1), p.u(1, 1);              // no dependent slices; the engine can't hide signs; cabac_init_present
    p.ue(refs - 1), p.ue(0), p.se(0);
    p.u(0, 1), p.u(1, 1), p.u(1, 1), p.ue(0);     // transform_skip_enabled, cu_qp_delta_enabled
    p.se(0), p.se(0), p.u(0, 1);
    p.u(0, 3), p.u(0, 2);                         // no weights, bypass, tiles, wavefronts
    p.u(1, 1);                                    // loop filter across slices
    p.u(1, 1), p.u(0, 2), p.se(0), p.se(0);       // deblocking_filter_control_present, neither overridden nor off
    p.u(0, 2), p.ue(0), p.u(0, 2);
    p.trailing(), vcn::put_nal(out, p, 2);
    return out;
}

struct EncodeLayout { // sizes in bytes
    static constexpr uint32_t kSetupBytes = 0x1000, kStatusBytes = 0x10000, kRateBytes = 0x10000; // two of the last
    uint32_t pitch, luma, input;               // the picture in blocks (tiled_offset); the engine reads a little further than its end
    uint32_t bitstream;
    uint32_t recPitch, recLuma, reconstructed; // the engine's own pictures
    uint32_t history, colocated, predictors;
    uint64_t total;                            // of the session's VRAM: pictures, history, colocated, two times predictors
    explicit EncodeLayout(const vcn::Format &f) {
        using vcn::align;
        const uint32_t w = align(f.width, 16), h = align(f.height, 16), blocks = w / 16 * (h / 16), rows = align(h, 32);
        pitch = align(w, 64), luma = align(pitch * (f.hevc ? rows : h), 256);
        input = align(luma + pitch * align((f.hevc ? rows : h) / 2, 16) + 0x10000, 0x1000);
        bitstream = align(blocks * 384 + (1 << 20), 0x10000);
        recPitch = align(w, 256), recLuma = recPitch * rows;
        reconstructed = align(recLuma + recPitch * align(h / 2, 32), 0x10000) + (f.hevc ? 0x10000 : 0);
        history = align(f.hevc ? (f.width + 31) / 32 * 768 : (w / 16 + 16) * 224, 0x10000);
        colocated = predictors = align(blocks * 64, 0x10000);
        total = uint64_t(reconstructed) * (references(f) + 1) + history + colocated + 2ull * predictors;
    }
};

// One encoding session
class Nvenc {
public:
    struct Buffers { uint64_t setup, input, bitstream, status, session, rate; }; // the card's addresses. rate: 2 * kRateBytes
    Nvenc(const vcn::Format &f, uint32_t cls) : f_(f), l_(f), refs_(references(f)), magic_(cls << 16 | 6) {}
    const EncodeLayout &layout() const { return l_; }
    bool next_is_key() const { return !frames_ || force_ || (f_.keyInterval && sinceKey_ >= f_.keyInterval); }
    void force_key() { force_ = true; }

    // What `rate` holds at first; the engine goes on with it from picture to picture
    void begin(uint8_t *rate) const {
        memset(rate, 0, 2 * EncodeLayout::kRateBytes);
        if (!f_.bitrate) return;
        // How many bits pictures take, for P, B and I; else it believes at first that they are free. The buffer is half full.
        nvenc_persistent_state_s s{};
        const int32_t weight[3] = {16, 6, 38};
        for (int i = 0; i < 3; ++i) s.Wpbi[i] = s.Whist[i][0] = s.Whist[i][1] = s.Whist[i][2] = weight[i];
        if (f_.keyInterval) s.np = shifted(f_.keyInterval - 1);
        s.nal_cpb_fullness = s.vcl_cpb_fullness = int32_t(std::min<uint64_t>(buffer() * 8, INT32_MAX));
        memcpy(rate, &s, sizeof s);
    }

    // Fills `setup` (kSetupBytes) and returns the commands, without a fence. `status` has to be zero until the engine writes it.
    std::vector<uint32_t> frame(const Buffers &b, uint8_t *setup) {
        const bool key = next_is_key();
        if (key) sinceKey_ = 0, force_ = false, held_.clear();
        uint32_t target = 0; // the first of the pictures that holds no reference
        while (std::any_of(held_.begin(), held_.end(), [&](const Held &h) { return h.slot == target; })) ++target;
        memset(setup, 0, EncodeLayout::kSetupBytes);
        if (f_.hevc) hevc(setup, key);
        else avc(setup, key);

        const uint64_t picture = b.session + uint64_t(target) * l_.reconstructed;
        const uint64_t history = b.session + uint64_t(refs_ + 1) * l_.reconstructed, colocated = history + l_.history;
        const uint64_t predictors[2] = {colocated + l_.colocated, colocated + l_.colocated + l_.predictors};
        Methods m;
        m.put(0x200, f_.hevc ? 3 : 1);
        const uint32_t mode = !f_.bitrate ? 0 : constant() ? 2 : 1; // constant quality, CBR, VBR
        m.put(0x700, (f_.hevc ? 4 : 3) | 1 << 8 | mode << 24);      // always write the picture
        m.put(0x704, frames_);
        m.at(0x710, b.setup), m.at(0x720, history);
        if (!f_.hevc) m.at(0x72c, colocated);
        m.at(0x730, picture), m.at(0x74c, picture + l_.recLuma);
        m.at(0x718, b.status), m.at(0x71c, b.bitstream);
        m.at(0x734, b.input), m.at(0x740, b.input + l_.luma), m.at(0x744, b.input + l_.luma);
        m.at(0x724, b.rate), m.at(0x70c, b.rate + EncodeLayout::kRateBytes);
        if (!key) {
            if (!f_.hevc) m.at(0x728, colocated);
            m.at(0x738, predictors[frames_ & 1]), m.at(0x73c, predictors[~frames_ & 1]);
            for (uint32_t i = 0; i < held_.size(); ++i) { // H.264 has them by their slot, HEVC by their place in the list
                const uint32_t n = f_.hevc ? i : held_[i].slot;
                const uint64_t at = b.session + uint64_t(held_[i].slot) * l_.reconstructed;
                m.at(0x400 + 4 * n, at), m.at(0x440 + 4 * n, at + l_.recLuma);
            }
        }
        m.put(0x300, 0);

        held_.insert(held_.begin(), {target, sinceKey_});
        if (held_.size() > refs_) held_.pop_back();
        ++frames_, ++sinceKey_;
        return std::move(m.words);
    }

    struct Result { uint32_t offset = 0, bytes = 0; }; // in the bitstream; 0 bytes: there is no picture, and the next is a key picture
    Result result(const nvenc_pic_stat_s &s) {
        const uint32_t bytes = s.total_bit_count / 8;
        // error_status alone means nothing: it is 2 for good pictures too
        if (!s.ucode_error_status && bytes && s.bitstream_start_pos < l_.bitstream && bytes < l_.bitstream - s.bitstream_start_pos)
            return {s.bitstream_start_pos, bytes};
        force_ = true;
        return {};
    }

private:
    enum At : uint32_t { MOTION = 0x400, MODES = 0x500, QUANTIZER = 0x600, SLICE = 0x700 }; // in the setup
    struct Held { uint32_t slot, count; };                                                 // count: of pictures since the key picture

    static int32_t shifted(uint32_t pictures) { return int32_t(std::min(pictures, 0x7ffffffu) << 4); }
    bool constant() const { return f_.peak <= f_.bitrate; }
    uint32_t buffer() const { return f_.vbvBits ? f_.vbvBits : std::max(f_.bitrate, f_.peak); }
    uint32_t quality(bool key) const { return key ? f_.qp : std::min(f_.qp + 2, 51u); }

    // The same fields in both standards
    template <class Setup> void start(Setup &s, uint32_t recWidth, uint32_t recHeight) const {
        s.magic = magic_;
        auto &in = s.input_cfg;
        in.frame_width_minus1 = uint16_t(f_.width - 1), in.frame_height_minus1 = uint16_t(f_.height - 1);
        in.sfc_pitch = in.sfc_pitch_chroma = uint16_t(l_.pitch), in.block_height = 2;
        s.refpic_cfg = in;
        s.refpic_cfg.frame_width_minus1 = uint16_t(recWidth - 1), s.refpic_cfg.frame_height_minus1 = uint16_t(recHeight - 1);
        s.refpic_cfg.sfc_pitch = s.refpic_cfg.sfc_pitch_chroma = uint16_t(l_.recPitch);

        auto &r = s.rate_control;
        r.QP[0] = uint8_t(quality(false)), r.QP[1] = r.QP[0], r.QP[2] = uint8_t(quality(true)); // P, B, I
        for (int i = 0; i < 3; ++i) r.maxQP[i] = 51, r.rhopbi[i] = 256;
        const double fps = double(f_.fpsNum) / f_.fpsDen;
        r.framerate = std::max(1, int32_t(fps + 0.5)), r.gop_length = f_.keyInterval && f_.bitrate ? f_.keyInterval : ~0u;
        if (f_.bitrate) {
            const uint32_t peak = std::max(f_.bitrate, f_.peak);
            const auto each = [&](uint32_t rate) { return std::max(1, int32_t(rate / fps / f_.width / f_.height * 256)); }; // bits of a pixel, 8 of them behind the point
            r.maxQPD = 6, r.baseQPD = 3, r.framerate = std::max(1, int32_t(fps * 256 + 0.5));
            r.buffersize = std::min(buffer(), uint32_t(INT32_MAX)), r.nal_cpb_size = r.vcl_cpb_size = int32_t(r.buffersize);
            r.nal_bitrate = r.vcl_bitrate = int32_t(peak);
            r.Np = f_.keyInterval ? shifted(f_.keyInterval - 1) : INT32_MAX;
            r.hrd_type = 2, r.Ravg = each(f_.bitrate), r.R = each(peak);
            if (constant()) {
                r.hrd_type = 34, r.rhopbi[0] = 286, r.rhopbi[1] = 317, r.Bmin = int32_t(r.buffersize / 81920), r.Ravg = 0;
                if (f_.keyInterval) r.Np = int32_t(f_.keyInterval - 1);
            }
        }
        auto &c = s.pic_control;
        memset(c.l0, -2, sizeof c.l0), memset(c.l1, -2, sizeof c.l1); // -2: none
        c.slice_control_offset = SLICE, c.me_control_offset = MOTION, c.md_control_offset = MODES, c.q_control_offset = QUANTIZER;
        c.hist_buf_size = l_.history, c.bitstream_buf_size = l_.bitstream;
        c.ref_pic_flag = 1, c.e4byteStartCode = 1; // slice_mode 1 would hang the engine
    }

    template <size_t N> static void copy(uint8_t *setup, At at, const uint8_t (&from)[N]) {
        static_assert(N <= 0x100);
        memcpy(setup + at, from, N);
    }

    void avc(uint8_t *setup, bool key) const {
        nvenc_h264_drv_pic_setup_s s{};
        // GA10x's engine stops at a reference that isn't whole blocks wide (seen on an RTX A2000); Blackwell's takes any. Ada's: not tried without
        const uint32_t unit = magic_ >> 16 == 0xcfb7 ? 1 : 16;
        start(s, vcn::align(f_.width, unit), vcn::align(f_.height, unit));
        s.rate_control.iSizeRatioX = s.rate_control.iSizeRatioY = f_.bitrate != 0;
        s.outputpic_cfg = s.refpic_cfg;
        s.sps_data.profile_idc = f_.profile, s.sps_data.level_idc = vcn::h264_level(f_), s.sps_data.chroma_format_idc = 1;
        s.sps_data.pic_order_cnt_type = 2, s.sps_data.log2_max_frame_num_minus4 = kFrameNumBits - 4;
        s.sps_data.log2_max_pic_order_cnt_lsb_minus4 = kPocBits - 4, s.sps_data.frame_mbs_only = 1;
        s.pps_data.num_ref_idx_l0_active_minus1 = refs_ - 1, s.pps_data.deblocking_filter_control_present_flag = 1;
        s.pps_data.entropy_coding_mode_flag = f_.profile != 66, s.pps_data.transform_8x8_mode_flag = f_.profile == 100;
        auto &c = s.pic_control;
        for (size_t i = 0; i < held_.size(); ++i) c.l0[i] = int8_t(2 * held_[i].slot), c.temp_dist_l0[i] = int8_t(std::min(sinceKey_ - held_[i].count, 127u));
        for (auto &row : c.dist_scale_factor)
            for (int16_t &v : row) v = 256;
        if (!key) c.diff_pic_order_cnt_zero[0] = c.diff_pic_order_cnt_zero[1] = 0xfcfcfcfc;
        c.frame_num = uint16_t(sinceKey_ % (1 << kFrameNumBits)), c.pic_order_cnt_lsb = uint16_t(sinceKey_ * 2 % (1 << kPocBits));
        c.pic_type = key ? 3 : 0, c.cabac_zero_word_enable = 1;
        if (key) c.idr_pic_id = uint16_t(keys_++ & 1); // tells two key pictures in a row apart
        memcpy(setup, &s, sizeof s);

        nvenc_h264_slice_control_s slice{};
        slice.num_mb = vcn::align(f_.width, 16) / 16 * (vcn::align(f_.height, 16) / 16);
        slice.qp_avr = quality(key), slice.qp_slice_max = 51;
        if (!key) slice.num_ref_idx_active_override_flag = 1, slice.num_ref_idx_l0_active_minus1 = uint32_t(held_.size() - 1);
        memcpy(setup + SLICE, &slice, sizeof slice);
        nvenc_h264_md_control_s d{};
        if (f_.preset >= 2) {
            if (key) copy(setup, MOTION, kAvcMotionKey), copy(setup, MODES, kAvcModesKey);
            else copy(setup, MOTION, kAvcMotion), copy(setup, MODES, kAvcModes);
            memcpy(&d, setup + MODES, sizeof d);
        } else {
            const nvenc_h264_me_control_s m = avc_motion(key);
            memcpy(setup + MOTION, &m, sizeof m);
            d = avc_modes(key);
        }
        if (f_.profile == 100) d.intra_luma8x8_mode_enable = 0x1ff;
        memcpy(setup + MODES, &d, sizeof d);
        copy(setup, QUANTIZER, kAvcQuantizer);
    }

    void hevc(uint8_t *setup, bool key) const {
        nvenc_h265_drv_pic_setup_s s{};
        const uint32_t width = vcn::align(f_.width, 32), height = vcn::align(f_.height, 32);
        start(s, width, height);
        s.rate_control.i_size_ratio_x = s.rate_control.i_size_ratio_y = f_.bitrate != 0;
        s.refpic_cfg.luma_bot_offset = height / 2 * l_.recPitch / 256;
        s.refpic_cfg.chroma_bot_offset = vcn::align(height / 2, 32) / 2 * l_.recPitch / 256;
        s.outputpic_cfg = s.refpic_cfg;
        auto &sps = s.sps_data; // as parameter_sets() has them
        sps.chroma_format_idc = 1, sps.log2_max_pic_order_cnt_lsb_minus4 = kPocBits - 4;
        sps.min_cu_size = 1, sps.max_cu_size = 2, sps.min_tu_size = 0, sps.max_tu_size = 3;
        sps.max_transform_depth_inter = sps.max_transform_depth_intra = 3;
        sps.amp_enabled_flag = 1, sps.num_short_term_ref_pic_sets = 1, sps.sample_adaptive_offset_enabled_flag = 1;
        auto &pps = s.pps_data;
        pps.num_ref_idx_l0_active_minus1 = refs_ - 1, pps.transform_skip_enabled_flag = 1, pps.pps_loop_filter_across_slices_enabled_flag = 1;
        pps.cu_qp_delta_enabled_flag = 1, pps.cabac_init_present_flag = 1;
        const uint32_t blocks = width / 32 * (height / 32);
        auto &c = s.pic_control;
        memset(c.poc_entry_l0, -1, sizeof c.poc_entry_l0), memset(c.poc_entry_l1, -1, sizeof c.poc_entry_l1);
        c.pic_output_flag = 1, c.pic_type = key ? 3 : 0, c.codec = 5;
        while (1u << c.ceil_log2_pic_size_in_ctbs < blocks) c.ceil_log2_pic_size_in_ctbs++;
        c.sao_luma_mode = c.sao_chroma_mode = 31;
        c.nal_unit_type = key ? 19 : 1, c.nuh_temporal_id_plus1 = 1; // IDR_W_RADL, TRAIL_R
        c.qpfifo = 1, c.enable_source_image_padding = 1, c.strips_in_frame = 1, c.chroma_skip_threshold_4x4 = 8;
        c.pic_order_cnt_lsb = uint16_t(sinceKey_ % (1 << kPocBits));
        if (!key) { // the slice brings its reference picture set
            memset(c.temp_dist_l0, -1, sizeof c.temp_dist_l0), memset(c.temp_dist_l1, -1, sizeof c.temp_dist_l1);
            memset(c.dist_scale_factor, -1, sizeof c.dist_scale_factor);
            const size_t n = held_.size();
            const auto distance = [&](size_t i) { return int32_t(sinceKey_ - held_[i].count); };
            c.short_term_rps.num_negative_pics = int16_t(n);
            for (size_t i = 0; i < n; ++i) {
                c.l0[i] = int8_t(2 * held_[i].slot), c.poc_entry_l0[i] = int8_t(i), c.temp_dist_l0[i] = int8_t(distance(i));
                c.short_term_rps.delta_poc_s0_minus1[i] = int16_t(distance(i) - (i ? distance(i - 1) : 0) - 1);
                c.short_term_rps.used_by_curr_pic_s0_flag = uint16_t(c.short_term_rps.used_by_curr_pic_s0_flag | 1u << i);
                for (size_t k = 0; k < n; ++k) { // 8.5.3.2.7; 256 is 1
                    const int32_t to = distance(k), from = distance(i), inverse = (16384 + from / 2) / from;
                    c.dist_scale_factor[i][k] = int16_t(std::clamp((to * inverse + 32) >> 6, -4096, 4095));
                }
                c.same_poc[i * 9 / 32] |= 1u << i * 9 % 32; // each entry is the same picture as itself
            }
            const uint32_t others = 0xffu << n & 0xff;
            c.diff_pic_order_cnt_zero[0] = c.diff_pic_order_cnt_zero[1] = others * 0x01010101;
        }
        memcpy(setup, &s, sizeof s);

        nvenc_h265_slice_control_s slice{};
        slice.num_ctus = blocks, slice.qp_avr = quality(key), slice.slice_type = key ? 2 : 0; // P is 0 here, not what the header says
        slice.slice_loop_filter_across_slices_enabled_flag = 1, slice.slice_sao_luma_flag = slice.slice_sao_chroma_flag = 1;
        if (!key) slice.num_ref_idx_active_override_flag = 1, slice.num_ref_idx_l0_active_minus1 = uint32_t(held_.size() - 1);
        memcpy(setup + SLICE, &slice, sizeof slice);
        if (f_.preset >= 2) {
            if (key) copy(setup, MOTION, kHevcMotionKey), copy(setup, MODES, kHevcModesKey);
            else copy(setup, MOTION, kHevcMotion), copy(setup, MODES, kHevcModes);
            nvenc_h264_me_control_s m;
            memcpy(&m, setup + MOTION, sizeof m);
            const int32_t far = f_.width > 1920 || f_.height > 1088 ? 2 : 1; // how far it looks, as the driver has it for 1080p and 4K
            m.limit_mv.left_mvx_int = -1024 * far, m.limit_mv.right_mvx_int = 1024 * far - 1;
            m.limit_mv.top_mvy_int = -256 * far, m.limit_mv.bottom_mvy_int = 256 * far - 1;
            memcpy(setup + MOTION, &m, sizeof m);
            copy(setup, QUANTIZER, kHevcQuantizer);
            return;
        }
        const nvenc_h264_me_control_s m = hevc_motion();
        const nvenc_h265_md_control_s d = hevc_modes();
        nvenc_h265_quant_control_s q{};
        q.qpp_run_vector_4x4 = 0x56b, q.qpp_run_vector_8x8[0] = 0xaaff, q.qpp_run_vector_8x8[1] = 0xffaa, q.qpp_run_vector_8x8[2] = 0xf;
        q.qpp_luma8x8_cost = q.qpp_luma16x16_cost = q.qpp_chroma_cost = 15;
        memcpy(setup + MOTION, &m, sizeof m), memcpy(setup + MODES, &d, sizeof d), memcpy(setup + QUANTIZER, &q, sizeof q);
    }

    // The fast presets: mickys' setup_me, setup_md, setup_me_hevc and setup_md_hevc
    static void search(nvenc_h264_me_control_s &m) {
        m.refinement_mode = 1, m.refine_on_search_enable = 1, m.fps_mvcost = 1, m.sps_mvcost = 1, m.sps_cost_func = 1, m.partDecisionMadeByFPP = 1;
        m.predsrc.self_spatial_search = 1, m.predsrc.self_spatial_enable = 1, m.predsrc.const_mv_search = 1, m.predsrc.const_mv_enable = 1;
    }
    static void hints(nvenc_h264_me_control_s &m) {
        m.predsrc.self_temporal_search = 1, m.predsrc.self_temporal_enable = 1;
        m.spatial_hint_pattern = 6, m.temporal_hint_pattern = 4, m.Cu16partDecisionMadeByFPP = 1;
        m.fbm_op_winner_num_p_frame = 1, m.fbm_op_winner_num_b_frame_l0 = 1, m.fbm_op_winner_num_b_frame_l1 = 1;
        m.fbm_select_best_cu32_parttype_num = 3, m.fps_quad_thresh_hold = 50, m.external_hint_order = 1, m.coloc_hint_order = 1;
        m.hint_type0 = 0, m.hint_type1 = 1, m.hint_type2 = 2, m.hint_type3 = 3, m.hint_type4 = 4;
    }
    static nvenc_h264_me_stamp_s shape(uint32_t a, uint32_t b, uint32_t across, uint32_t down = 0) {
        nvenc_h264_me_stamp_s s{};
        s.bitmask[0] = a, s.bitmask[1] = b, s.hor_adjust = across & 1, s.ver_adjust = down & 1;
        return s;
    }
    static nvenc_h264_me_control_s avc_motion(bool key) {
        nvenc_h264_me_control_s m{};
        search(m);
        if (key) return m.shape0 = shape(0x1c1c0000, 0x1c, 0), m;
        hints(m);
        auto &h = m.predsrc;
        h.self_temporal_stamp_l0 = 4, h.self_temporal_stamp_l1 = 5, h.coloc_stamp_l0 = 1, h.coloc_stamp_l1 = 1;
        h.self_spatial_stamp_l0 = 2, h.self_spatial_stamp_l1 = 3, h.const_mv_stamp_l1 = 1;
        h.stamp_refidx1_stamp = 6, h.stamp_refidx2_stamp = 6, h.stamp_refidx3_stamp = 6;
        m.shape0 = m.shape1 = m.shape2 = m.shape3 = m.shape4 = m.shape5 = m.shape6 = shape(0x1e0c0000, 0xc, 1);
        m.sps_evaluate_merge_cand_num = 5;
        return m;
    }
    nvenc_h264_md_control_s avc_modes(bool key) const {
        nvenc_h264_md_control_s d{};
        d.intra_luma16x16_mode_enable = 0xf, d.intra_chroma_mode_enable = 0xf, d.inter_penalty_factor_for_ip1 = 16;
        d.l0_part_16x16_enable = 1, d.l0_part_16x8_enable = 1, d.l0_part_8x16_enable = 1, d.l0_part_8x8_enable = 1, d.pskip_enable = 1;
        d.bias_inter_16x8 = d.bias_inter_8x16 = d.bias_inter_8x8 = d.bias_pskip = -1, d.bias_bdir = 2;
        d.bias_intra_over_inter = -2, d.bias_intra_16x16 = -4, d.bias_intra_8x8 = -2, d.bias_intra_4x4 = -1;
        d.intra_nxn_bias_multiplier = 32, d.intra_most_prob_bias_multiplier = 3, d.pskip_bias_multiplier = 2;
        d.pskip_esc_threshold = 9, d.bdirect_esc_threshold = 19, d.tempmv_wt_spread_threshold = 0xffff, d.tempmv_wt_distort_threshold = 0xffff;
        d.mv_cost_enable = 1, d.early_intra_mode_type_16x16dc = 1, d.early_intra_mode_type_16x16h = 1, d.early_intra_mode_type_16x16v = 1;
        d.ip_search_mode = 7, d.multiply_bias_with_lambda = 1, d.early_termination_ip1 = 1, d.priority_ipred_type_ip1 = f_.profile == 100 ? 3 : 1;
        d.intra_ssd_cnt_4x4 = 1, d.intra_ssd_cnt_8x8 = 1, d.intra_ssd_cnt_16x16 = 1; // 0 would hang the engine
        d.skip_evaluate_enable = 1, d.rdo_level = 1, d.tu_search_num = 3, d.num_1div8_lambda_ssd = 1, d.luma_residual_zero_eval = key ? 0 : 2;
        return d;
    }
    static nvenc_h264_me_control_s hevc_motion() {
        nvenc_h264_me_control_s m{};
        search(m), hints(m);
        auto &h = m.predsrc;
        h.self_temporal_stamp_l0 = 1, h.self_temporal_stamp_l1 = 1, h.const_mv_stamp_l0 = 2, h.const_mv_stamp_l1 = 2;
        h.stamp_refidx1_stamp = 3, h.stamp_refidx2_stamp = 3, h.stamp_refidx3_stamp = 3;
        m.shape0 = m.shape2 = shape(0xff0c0c00, 0xc0c, 1), m.shape1 = shape(0x1e1e0c00, 0xc, 1, 1), m.shape3 = shape(0x1e0c0000, 0xc, 1);
        m.penalty_factor_FPP = 15, m.sps_evaluate_merge_cand_num = 3;
        return m;
    }
    static nvenc_h265_md_control_s hevc_modes() {
        nvenc_h265_md_control_s d{};
        d.h265_intra_luma4x4_mode_enable = d.h265_intra_luma8x8_mode_enable = 0x55555557;
        d.h265_intra_luma16x16_mode_enable = d.h265_intra_luma32x32_mode_enable = 0x55555557;
        d.h265_intra_luma_mode_enable_leftbits = 0xb6d, d.h265_intra_chroma_mode_enable = 0x1f;
        d.cu16x16_part_2Nx2N_enable = 1, d.cu16x16_part_2NxN_enable = 1, d.cu16x16_part_Nx2N_enable = 1, d.cu16x16_part_NxN_enable = 1;
        d.cu32x32_part_2Nx2N_enable = 1, d.cu32x32_part_2NxN_enable = 1, d.cu32x32_part_Nx2N_enable = 1;
        d.cu32x32_part_2NxnU_enable = 1, d.cu32x32_part_2NxnD_enable = 1, d.cu32x32_part_nLx2N_enable = 1, d.cu32x32_part_nRx2N_enable = 1;
        d.intra_mode_4x4_enable = 1, d.intra_mode_8x8_enable = 1, d.intra_mode_16x16_enable = 1, d.intra_mode_32x32_enable = 1;
        d.tusize_4x4_enable = 1, d.tusize_8x8_enable = 1, d.tusize_16x16_enable = 1, d.tusize_32x32_enable = 1;
        d.pskip_enable = 1, d.mv_cost_enable = 1, d.ip_search_mode = 7, d.tu_search_num_cu16 = 2, d.tu_search_num_cu32 = 1;
        d.intra_ssd_cnt_4x4 = 1, d.intra_ssd_cnt_8x8 = 1, d.intra_ssd_cnt_16x16 = 1, d.intra_ssd_cnt_32x32 = 1;
        return d;
    }

    const vcn::Format f_;
    const EncodeLayout l_;
    const uint32_t refs_, magic_;
    uint32_t frames_ = 0, sinceKey_ = 0;
    mutable uint32_t keys_ = 0;
    bool force_ = false;
    std::vector<Held> held_; // the references, the newest first
};

} // namespace windfall::nvidia::video
