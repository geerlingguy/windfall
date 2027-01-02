// SPDX-License-Identifier: MIT
#pragma once
// What the video decoder (NVDEC) of a GA10x, AD10x or Blackwell card is told, for the pictures that video/stream.hpp describes: H.264, and HEVC
// with 8 or 10 bits. Portable, without any access to a card.
// Nvidia documents the engine's structures and methods up to class C9B0 (video_abi.hpp), GA10x's C7B0 and Ada's C9B0 among them. What they leave out follows mickys'
// nvenc client (MIT: dec.c, hevcdec.c) and, for Blackwell's class CFB0, tinygrad (MIT: ops_nv.py).
#include "../amdgpu/vcn_decode.hpp"
#include "video_abi.hpp"
#include "windfall_nvidia.h"

#include <algorithm>
#include <array>

namespace windfall::nvidia::video {

constexpr uint32_t kVideoUnit = 4; // the subchannel that the engine's object is on
struct Methods {                   // commands for a channel
    std::vector<uint32_t> words;
    void put(uint32_t method, uint32_t value) { words.insert(words.end(), {wf_nv_method(kVideoUnit, method, 1), value}); }
    void at(uint32_t method, uint64_t address) { put(method, uint32_t(address >> 8)); } // all of them are multiples of 256
};

// Both engines have pictures in blocks of 64 bytes by 16 lines, block after block, row after row. A block has pieces of 16 bytes by
// 4 lines: two side by side, those over the next two, that beside the same again, and all of it over the same again.
constexpr uint64_t tiled_offset(uint64_t x, uint64_t y, uint64_t pitch) { // x and pitch in bytes
    return y / 16 * pitch * 16 + x / 64 * 1024 + x % 16 + y % 4 * 16 + x / 16 % 2 * 64 + y / 4 % 2 * 128 + x / 32 % 2 * 256 + y / 8 % 2 * 512;
}
// Between such a plane and plain rows. `Out`: out of the tiles
template <bool Out> inline void convert_plane(uint8_t *tiles, uint64_t pitch, uint8_t *rows, uint64_t rowBytes, uint32_t width, uint32_t height) {
    for (uint32_t y = 0; y < height; y += 16)
        for (uint32_t x = 0; x < width; x += 64) {
            uint8_t *t = tiles + uint64_t(y) * pitch + uint64_t(x) * 16;
            for (uint32_t piece = 0; piece < 16; ++piece) {
                const uint32_t px = x + (piece & 1) * 16 + (piece >> 2 & 1) * 32, py = y + (piece >> 1 & 1) * 4 + (piece >> 3) * 8;
                if (px >= width) {
                    t += 64;
                    continue;
                }
                const uint32_t n = std::min(16u, width - px);
                for (uint32_t i = 0; i < 4; ++i, t += 16) {
                    if (py + i >= height) continue;
                    uint8_t *r = rows + (py + i) * rowBytes + px;
                    if (n == 16) memcpy(Out ? r : t, Out ? t : r, 16);
                    else memcpy(Out ? r : t, Out ? t : r, n);
                }
            }
        }
}

// Blackwell's H.264 decoder has another order inside a block, by the size of a texel (seen on a card, 2026-12-29). Luma: pieces of
// 8 bytes by 8 lines. Chroma: 16 bytes by 8 lines. Four of them side by side or two, that twice, and all of it over the same again.
constexpr uint64_t avc_offset(uint64_t x, uint64_t y, uint64_t pitch, uint32_t plane) {
    const uint64_t piece = plane ? x % 16 + y % 8 * 16 : x % 8 + y % 8 * 8 + x / 8 % 2 * 64;
    return y / 16 * pitch * 16 + x / 64 * 1024 + piece + x / 16 % 4 * 128 + y / 8 % 2 * 512;
}
inline void rows_of_avc(const uint8_t *tiles, uint64_t pitch, uint8_t *rows, uint64_t rowBytes, uint32_t width, uint32_t height, uint32_t plane) {
    const uint32_t whole = width & ~63u;
    for (uint32_t y = 0; y < height; ++y, rows += rowBytes) {
        const uint8_t *t = tiles + avc_offset(0, y, pitch, plane);
        uint8_t *r = rows;
        for (uint32_t x = 0; x < whole; x += 64, t += 1024, r += 64)
            if (plane) memcpy(r, t, 16), memcpy(r + 16, t + 128, 16), memcpy(r + 32, t + 256, 16), memcpy(r + 48, t + 384, 16);
            else
                for (uint32_t i = 0; i < 8; ++i) memcpy(r + i * 8, t + i * 64, 8);
        for (uint32_t x = whole; x < width; x += 8) memcpy(rows + x, tiles + avc_offset(x, y, pitch, plane), std::min(8u, width - x));
    }
}

struct DecodeLayout { // sizes in bytes, and offsets in the session's VRAM
    static constexpr uint32_t kSlack = 0x10000;
    static constexpr uint32_t kSetupBytes = 0x4000, kSlicesAt = 0x1000, kTilesAt = 0x3000, kScalingAt = 0x3800; // in the setup buffer
    static constexpr uint32_t kMostSlices = (kTilesAt - kSlicesAt) / 4;
    static constexpr uint32_t kHistory = 8 << 20;
    uint32_t pitch, lumaTiles, chromaTiles; // a surface: what the engine fills of each plane
    uint32_t chroma, surface;               // where the second plane starts; all of it
    uint32_t colocated;                     // motion vectors, for each surface
    uint32_t vectors, history, blocks;      // H.264
    uint32_t filter, sao, control, filterAbove, saoAbove, edge, intra, slices; // HEVC
    uint32_t extra;                         // see kExtraBuffer
    uint32_t work;                          // all of these: zero at first
    uint32_t surfaces;                      // where they start, behind the work memory
    uint64_t total;

    DecodeLayout(const vcn::CodedFormat &f, bool blackwell) {
        using vcn::align;
        const uint32_t w = align(f.width, 64), h = align(f.height, 64);
        pitch = w * (f.bits > 8 ? 2 : 1);
        lumaTiles = pitch * align(f.height, 16), chromaTiles = pitch * align(f.height / 2, 16);
        chroma = align(pitch * h, 0x1000) + kSlack, surface = align(chroma + pitch * h / 2 + kSlack, 0x10000);
        const auto unit = [](uint32_t v) { return align(v, 256); };
        const uint32_t w16 = w / 16 + 2, h16 = h / 16 + 2, side = std::max(w, h);
        uint32_t at = 0;
        const auto take = [&](uint32_t bytes) { return std::exchange(at, at + align(bytes, 0x1000)); };
        history = blocks = filter = sao = control = filterAbove = saoAbove = edge = intra = slices = 0;
        colocated = unit(w / 16 * (h / 16) * (f.hevc ? 128 : 256));
        vectors = take(colocated * f.slots);
        if (f.hevc) { // the filters' areas, from nvdec_drv.h, per line for as many tiles as there can be
            const auto room = [&](uint32_t bytes, uint32_t each) { return unit(std::max(bytes, h * each)); }; // each: tinygrad's, on Blackwell
            sao = room(unit(w16 * 640) + unit(h16 * 512), 608);
            control = sao + room(unit(h16 * 768) * 8, 4864);
            filterAbove = control + room(h * 4 * 24, 152);
            saoAbove = filterAbove + room(side * 16 * 24, 2000);
            edge = saoAbove + unit(side * 16 * 24);
            filter = take(edge + unit(w * 64));
            intra = take(pitch * 8), slices = take(0x10000);
        } else {
            history = take(kHistory), blocks = take(kHistory);
        }
        extra = blackwell ? take(2 << 20) : 0;
        work = at;
        surfaces = align(work, 0x10000);
        total = surfaces + uint64_t(surface) * f.slots;
    }
};

struct DecodeStatus { // nvdec_status_s; the engine counts in blocks of 16 by 16 for H.264
    uint32_t good, bad, cycles, error;
    nvdec_status_hevc_s hevc;
    uint32_t sliceError;
};

// One decoding session
class Nvdec {
public:
    struct Buffers { uint64_t setup, bitstream, status, session; }; // the card's addresses. session: DecodeLayout::total
    Nvdec(const vcn::CodedFormat &f, bool blackwell) : f_(f), blackwell_(blackwell), l_(f, blackwell) { places_.fill(-1); }
    const DecodeLayout &layout() const { return l_; }

    // Fills `setup` (kSetupBytes) and returns the commands, without a fence. Empty: the picture doesn't fit the session.
    std::vector<uint32_t> frame(const Buffers &b, const vcn::Picture &p, const uint8_t *bitstream, uint8_t *setup) {
        if (p.slot >= f_.slots || !p.bytes) return {};
        uint32_t bytes = p.bytes;
        while (bytes && !bitstream[bytes - 1]) --bytes; // no NAL unit ends with a zero
        if (!bytes) return {};
        memset(setup, 0, DecodeLayout::kSetupBytes);
        if (f_.hevc ? !hevc(p, bytes, setup) : !avc(p, bytes, bitstream, setup)) return {};

        Methods m;
        m.put(0x200, f_.hevc ? 7 : 3);
        // the codec, a time limit, hidden errors, a time limit for each block, and what tinygrad calls a "prod run"
        m.put(0x400, (f_.hevc ? 7 : 3) | 1 << 4 | 1 << 6 | 1 << 13 | 1 << 18);
        m.at(0x404, b.setup), m.at(0x408, b.bitstream), m.put(0x40c, p.slot);
        if (!f_.hevc) m.at(0x410, b.setup + DecodeLayout::kSlicesAt);
        m.at(0x414, b.session + l_.vectors);
        if (!f_.hevc) m.at(0x418, b.session + l_.history);
        m.at(0x424, b.status);
        if (f_.hevc) {
            m.at(0x4c8, b.session + l_.intra);
            m.at(0x580, b.setup + DecodeLayout::kScalingAt), m.at(0x584, b.setup + DecodeLayout::kTilesAt);
            m.at(0x588, b.session + l_.filter), m.at(0x58c, b.session + l_.filter + l_.sao), m.at(0x590, b.session + l_.slices);
        } else {
            m.at(0x500, b.session + l_.blocks);
        }
        if (blackwell_) m.at(kExtraBuffer, b.session + l_.extra);
        for (uint32_t i = 0; i < vcn::kMaxSlots; ++i) { // one that the session doesn't have points somewhere harmless
            const uint64_t at = surface(b.session, i < f_.slots ? i : p.slot);
            m.at(0x430 + 4 * i, at), m.at(0x474 + 4 * i, at + l_.chroma);
        }
        m.put(0x300, 0);
        return std::move(m.words);
    }
    uint64_t surface(uint64_t session, uint32_t slot) const { return session + l_.surfaces + uint64_t(slot) * l_.surface; }

private:
    static constexpr uint32_t kTicks = 92720000; // the time limit for a picture, as tinygrad has it. Nvidia: three times what one takes
    // Not in any header: Blackwell's engine wants 2 MiB more here (tinygrad)
    static constexpr uint32_t kExtraBuffer = 0x4dc;

    // The co-located vectors of a picture name its references by their place in this list, so each keeps its place for as long as it
    // is a reference. A surface has one picture until it is none any more, and the one after that isn't in the list yet.
    void keep_places(const vcn::AvcMessage &a, std::array<int, 16> &entry) {
        entry.fill(-1);
        std::array<bool, 16> placed{};
        for (int &place : places_) {
            const size_t i = size_t(&place - places_.data());
            uint32_t n = 0;
            while (n < 16 && (a.slots[n] == 0xff || (a.slots[n] & 0x7f) != place || a.missing >> n & 1)) ++n;
            if (place >= 0 && n < 16) entry[i] = int(n), placed[n] = true;
            else place = -1;
        }
        for (uint32_t n = 0; n < 16; ++n) {
            if (a.slots[n] == 0xff || placed[n]) continue;
            size_t i = 0;
            while (i < 16 && entry[i] >= 0) ++i;
            if (i == 16) return;
            entry[i] = int(n);
            if (!(a.missing >> n & 1)) places_[i] = a.slots[n] & 0x7f;
        }
    }

    bool avc(const vcn::Picture &p, uint32_t bytes, const uint8_t *bitstream, uint8_t *setup) {
        const vcn::AvcMessage &a = p.avc;
        for (const uint8_t slot : a.slots)
            if (slot != 0xff && (slot & 0x7f) >= f_.slots) return false;
        nvdec_h264_pic_s s{};
        auto *starts = reinterpret_cast<uint32_t *>(setup + DecodeLayout::kSlicesAt);
        for (uint32_t i = 0; i + 3 < bytes; ++i)
            if (!bitstream[i] && !bitstream[i + 1] && bitstream[i + 2] == 1) {
                if (s.slice_count == DecodeLayout::kMostSlices) return false;
                starts[s.slice_count++] = i, i += 2;
            }
        if (!s.slice_count) return false;
        const auto sps = [&](unsigned bit) { return a.spsFlags >> bit & 1; };
        const auto pps = [&](unsigned bit) { return a.ppsFlags >> bit & 1; };
        const uint8_t end[8] = {0, 0, 1, 0xb, 0, 0, 1, 0xb};
        memcpy(s.eos, end, sizeof end), s.explicitEOSPresentFlag = 1;
        s.gptimer_timeout_value = kTicks, s.stream_len = bytes, s.mbhist_buffer_size = DecodeLayout::kHistory;
        s.log2_max_pic_order_cnt_lsb_minus4 = a.pocBits, s.delta_pic_order_always_zero_flag = int32_t(sps(3)), s.frame_mbs_only_flag = 1;
        s.PicWidthInMbs = int32_t(f_.width / 16), s.FrameHeightInMbs = int32_t(f_.height / 16);
        s.tileFormat = 1;
        s.entropy_coding_mode_flag = int32_t(pps(8)), s.pic_order_present_flag = int32_t(pps(7));
        s.num_ref_idx_l0_active_minus1 = a.active0, s.num_ref_idx_l1_active_minus1 = a.active1;
        s.deblocking_filter_control_present_flag = int32_t(pps(3)), s.redundant_pic_cnt_present_flag = int32_t(pps(1));
        s.transform_8x8_mode_flag = int32_t(pps(0));
        s.pitch_luma = s.pitch_chroma = l_.pitch;
        s.HistBufferSize = DecodeLayout::kHistory >> 8;
        s.direct_8x8_inference_flag = sps(0), s.weighted_pred_flag = pps(6), s.constrained_intra_pred_flag = pps(2);
        s.weighted_bipred_idc = a.ppsFlags >> 4 & 3;
        s.ref_pic_flag = (p.flags & vcn::Picture::REFERENCE) != 0;
        s.log2_max_frame_num_minus4 = a.frameNumBits, s.chroma_format_idc = a.chromaFormat, s.pic_order_cnt_type = a.pocType;
        s.pic_init_qp_minus26 = a.qp, s.chroma_qp_index_offset = a.cbOffset, s.second_chroma_qp_index_offset = a.crOffset;
        s.CurrPicIdx = p.slot, s.CurrColIdx = p.slot, s.frame_num = a.frameNum, s.frame_surfaces = 1;
        s.CurrFieldOrderCnt[0] = a.poc[0], s.CurrFieldOrderCnt[1] = a.poc[1];
        std::array<int, 16> entry;
        keep_places(a, entry);
        for (size_t i = 0; i < 16; ++i) {
            if (entry[i] < 0) continue;
            const size_t n = size_t(entry[i]);
            const bool longTerm = a.slots[n] & 0x80;
            nvdec_dpb_entry_s &e = s.dpb[i];
            e.index = e.col_idx = a.slots[n] & 0x7f, e.state = 3, e.is_long_term = longTerm;
            e.top_field_marking = e.bottom_field_marking = longTerm ? 2 : 1;
            e.FieldOrderCnt[0] = uint32_t(a.pocs[n][0]), e.FieldOrderCnt[1] = uint32_t(a.pocs[n][1]);
            e.FrameIdx = int32_t(a.frameNums[n]);
        }
        memcpy(s.WeightScale, p.lists.small, sizeof s.WeightScale), memcpy(s.WeightScale8x8, p.lists.medium, sizeof s.WeightScale8x8);
        memcpy(setup, &s, sizeof s);
        return true;
    }

    bool hevc(const vcn::Picture &p, uint32_t bytes, uint8_t *setup) const {
        const vcn::HevcMessage &h = p.hevc;
        const auto sps = [&](unsigned bit) { return h.spsFlags >> bit & 1; };
        const auto pps = [&](unsigned bit) { return h.ppsFlags >> bit & 1; };
        nvdec_hevc_pic_s s{};
        s.gptimer_timeout_value = kTicks, s.stream_len = bytes, s.tileformat = 1, s.sw_start_code_e = 1;
        s.framestride[0] = s.framestride[1] = l_.pitch / (f_.bits > 8 ? 2 : 1); // in samples
        s.colMvBuffersize = l_.colocated >> 8, s.HevcSaoBufferOffset = l_.sao >> 8, s.HevcBsdCtrlOffset = l_.control >> 8;
        s.pic_width_in_luma_samples = uint16_t(f_.width), s.pic_height_in_luma_samples = uint16_t(f_.height);
        const uint32_t minBlock = h.minBlock + 3u, maxBlock = minBlock + h.blockRange;
        s.chroma_format_idc = 1, s.bit_depth_luma = h.lumaBits + 8u, s.bit_depth_chroma = h.chromaBits + 8u;
        s.log2_min_luma_coding_block_size = minBlock, s.log2_max_luma_coding_block_size = maxBlock;
        s.log2_min_transform_block_size = h.minTransform + 2u, s.log2_max_transform_block_size = h.minTransform + 2u + h.transformRange;
        s.max_transform_hierarchy_depth_inter = h.interDepth, s.max_transform_hierarchy_depth_intra = h.intraDepth;
        s.scalingListEnable = sps(0), s.amp_enable_flag = sps(1), s.sample_adaptive_offset_enabled_flag = sps(2), s.pcm_enabled_flag = sps(3);
        if (sps(3)) {
            s.pcm_sample_bit_depth_luma = h.pcmLumaBits + 1u, s.pcm_sample_bit_depth_chroma = h.pcmChromaBits + 1u;
            s.log2_min_pcm_luma_coding_block_size = h.minPcm + 3u, s.log2_max_pcm_luma_coding_block_size = h.minPcm + 3u + h.pcmRange;
            s.pcm_loop_filter_disabled_flag = sps(4);
        }
        s.sps_temporal_mvp_enabled_flag = sps(6), s.strong_intra_smoothing_enabled_flag = sps(7);
        s.dependent_slice_segments_enabled_flag = pps(0), s.output_flag_present_flag = pps(1), s.num_extra_slice_header_bits = h.extraSliceBits;
        s.sign_data_hiding_enabled_flag = pps(2), s.cabac_init_present_flag = pps(3);
        s.num_ref_idx_l0_default_active = h.active0 + 1u, s.num_ref_idx_l1_default_active = h.active1 + 1u;
        s.init_qp = uint32_t(26 + h.qp + 6 * h.lumaBits) & 127; // may be below 0 with 10 bits
        s.constrained_intra_pred_flag = pps(4), s.transform_skip_enabled_flag = pps(5);
        s.cu_qp_delta_enabled_flag = pps(6), s.diff_cu_qp_delta_depth = h.qpDeltaDepth;
        s.pps_cb_qp_offset = h.cbOffset, s.pps_cr_qp_offset = h.crOffset;
        s.pps_beta_offset = int8_t(h.beta * 2), s.pps_tc_offset = int8_t(h.tc * 2);
        s.pps_slice_chroma_qp_offsets_present_flag = pps(7), s.weighted_pred_flag = pps(8), s.weighted_bipred_flag = pps(9);
        s.transquant_bypass_enabled_flag = pps(10), s.tiles_enabled_flag = pps(11), s.entropy_coding_sync_enabled_flag = pps(12);
        const uint32_t columns = h.tileColumns + 1u, rows = h.tileRows + 1u;
        if (columns > 20 || rows > 22) return false;
        s.num_tile_columns = columns, s.num_tile_rows = rows;
        s.loop_filter_across_tiles_enabled_flag = pps(14), s.loop_filter_across_slices_enabled_flag = pps(15);
        s.deblocking_filter_control_present_flag = (p.flags & vcn::Picture::DEBLOCKING_CONTROL) != 0;
        s.deblocking_filter_override_enabled_flag = pps(16), s.pps_deblocking_filter_disabled_flag = pps(17);
        s.lists_modification_present_flag = pps(18), s.log2_parallel_merge_level = h.mergeLevel + 2u;
        s.slice_segment_header_extension_present_flag = pps(19);

        for (uint32_t i = 0; i < 16; ++i) { // all that are kept, by surface
            if (h.slots[i] == 0x7f) continue;
            if (h.slots[i] >= std::min(f_.slots, 16u)) return false;
            s.RefDiffPicOrderCnts[h.slots[i]] = int16_t(std::clamp(int64_t(h.poc) - h.pocs[i], int64_t(-128), int64_t(127)));
        }
        std::vector<uint8_t> parts[3]; // before, after, long-term: only those that this picture uses
        const uint8_t *const lists[] = {h.before, h.after, h.longTerm};
        for (unsigned l = 0; l < 3; ++l)
            for (unsigned i = 0; i < 8; ++i)
                if (const uint8_t n = lists[l][i]; n < 16 && h.slots[n] != 0x7f) {
                    parts[l].push_back(h.slots[n]);
                    if (l == 2) s.longtermflag = uint16_t(s.longtermflag | 1u << (15 - h.slots[n]));
                }
        const size_t used = parts[0].size() + parts[1].size() + parts[2].size();
        if (used > 16) return false;
        s.num_ref_frames = uint8_t(used);
        for (unsigned list = 0; list < 2 && used; ++list) {
            std::vector<uint8_t> all = parts[list];
            all.insert(all.end(), parts[1 - list].begin(), parts[1 - list].end());
            all.insert(all.end(), parts[2].begin(), parts[2].end());
            for (size_t i = 0; i < 16; ++i) (list ? s.initreflistidxl1 : s.initreflistidxl0)[i] = all[i % used];
        }
        s.IDR_picture_flag = (p.flags & vcn::Picture::IDR) != 0, s.RAP_picture_flag = (p.flags & vcn::Picture::KEY) != 0;
        if (f_.bits > 8 && blackwell_) s.reserved7 = 4; // or Blackwell reads the references as 8-bit samples: found by trying on a card, in no header
        s.curr_pic_idx = uint8_t(p.slot), s.sw_hdr_skip_length = uint16_t(p.headerBits);
        s.log2_max_pic_order_cnt_lsb_minus4 = h.pocBits, s.num_short_term_ref_pic_sets = h.shortSets, s.num_long_term_ref_pics_sps = h.longPictures;
        s.num_delta_pocs_of_rps_idx = h.deltaPocs, s.long_term_ref_pics_present_flag = sps(5), s.num_bits_short_term_ref_pics_in_slice = h.setBits;
        if (pps(5)) s.v1.hevc_main10_444_ext.log2MaxTransformSkipSize = 2; // the only size without range extensions
        s.v1.hevc_main10_444_ext.HevcFltAboveOffset = l_.filterAbove >> 8, s.v1.hevc_main10_444_ext.HevcSaoAboveOffset = l_.saoAbove >> 8;
        s.v3.HevcSliceEdgeOffset = l_.edge >> 8;
        memcpy(setup, &s, sizeof s);
        // Behind the documented structure Blackwell's engine has three words more (tinygrad). The third is where something starts in the
        // memory at kExtraBuffer, in units of 256 bytes, as page faults showed; without it, pictures with references fail.
        const uint32_t more[] = {0, 0, 0x1000 >> 8};
        if (blackwell_) memcpy(setup + sizeof s, more, sizeof more);

        // The size of every tile in coding tree blocks, row after row
        auto *tiles = reinterpret_cast<uint16_t *>(setup + DecodeLayout::kTilesAt);
        const uint32_t block = 1u << maxBlock;
        const auto size = [&](const uint16_t *sizes, uint32_t i, uint32_t count, uint32_t samples) { // the last has no room in the message
            uint32_t left = (samples + block - 1) / block;
            if (count == 1) return left;
            if (i + 1 < count) return sizes[i] + 1u;
            for (uint32_t k = 0; k + 1 < count; ++k) left -= std::min(left, sizes[k] + 1u);
            return left;
        };
        for (uint32_t y = 0; y < rows; ++y)
            for (uint32_t x = 0; x < columns; ++x)
                *tiles++ = uint16_t(size(h.columns, x, columns, f_.width)), *tiles++ = uint16_t(size(h.rows, y, rows, f_.height));

        // The first values of the large lists, then all lists, column by column
        uint8_t *q = setup + DecodeLayout::kScalingAt;
        memcpy(q, h.dc16, 6), memcpy(q + 6, h.dc32, 2);
        q += 16;
        const auto put = [&](const uint8_t *list, uint32_t n) { // from the stream's order: diagonals, each upwards to the right
            uint32_t i = 0;
            for (uint32_t d = 0; d < 2 * n - 1; ++d)
                for (uint32_t x = 0; x <= d; ++x)
                    if (const uint32_t y = d - x; x < n && y < n) q[x * n + y] = list[i++];
            q += n * n;
        };
        for (const auto &l : p.lists.small) put(l, 4);
        for (const auto &l : p.lists.medium) put(l, 8);
        for (const auto &l : p.lists.large) put(l, 8);
        for (const auto &l : p.lists.huge) put(l, 8);
        return true;
    }

    const vcn::CodedFormat f_;
    const bool blackwell_;
    const DecodeLayout l_;
    std::array<int, 16> places_; // which surface has this place in H.264's list of references
};
static_assert(sizeof(nvdec_h264_pic_s) <= DecodeLayout::kSlicesAt && sizeof(nvdec_hevc_pic_s) <= DecodeLayout::kSlicesAt);
static_assert(DecodeLayout::kTilesAt + 20 * 22 * 4 <= DecodeLayout::kScalingAt && DecodeLayout::kScalingAt + 16 * 64 <= DecodeLayout::kSetupBytes);

} // namespace windfall::nvidia::video
