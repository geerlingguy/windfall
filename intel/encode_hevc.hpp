// SPDX-License-Identifier: MIT
// What the video engines of a Xe2 card are told, to encode one HEVC stream of 8-bit NV12 pictures: key frames, and pictures that refer
// to the one before. Portable, without any access to a card.
// The commands follow Mesa's genX_cmd_video_enc.c and h265_vdenc_tables.h (MIT) for the generation before. Battlemage's own lengths
// and values are from Intel's media-driver (MIT): mhw_vdbox_vdenc_hwcmd_xe2_hpm.h, mhw_vdbox_hcp_hwcmd_xe2_hpm.h,
// encode_hevc_vdenc_const_settings_xe2_hpm{,_open}.{cpp,h}, encode_hevc_vdenc_scc_xe2_hpm.cpp, encode_hevc_basic_feature.cpp,
// encode_hevc_vdenc_packet.cpp.
#pragma once
#include "encode.hpp"

#include <array>
#include <cmath>

namespace windfall::intel {

// `lines` is DecodeLayout::scratch: what the codec keeps of the blocks above, as when it decodes. more: what both parts of the encoder
// tell each other (0) and keep of the picture (1 to 3), then notes that nobody reads
inline void EncodeLayout::hevc(const vcn::Format &f, const std::function<uint64_t(uint64_t)> &take) {
    using vcn::align;
    const uint64_t wide = (f.width + 63) / 64, high = (f.height + 63) / 64, blocks = wide * (high + 1), tiles = 2 * wide * high;
    for (uint64_t &e : eighths) e = take(eighth.bytes);
    lines = take(DecodeLayout({1, align(f.width, 64), align(f.height, 64), 8, 1}).surfaces);
    more[0] = take(2 * 4 * 517 * blocks);              // the blocks as the first part decided them
    more[1] = take(wide * 64 * 4 * 2);                 // rows for VDENC: of all, and of a tile
    more[2] = take(wide * 64 * 4 * 2);
    more[3] = take(2 * 1024 * (wide + 6 * wide + 6));  // source pixels for the measured error
    more[4] = take(wide * high * 64 * 20 + 0x1000);    // of each smallest block
    more[5] = take((wide * 4 + 64) * 16 * 2);          // sample adaptive offsets
    more[6] = take(tiles * (1216 + 512));              // counts for the picture
    more[7] = take(blocks * 4 * 2);                    // blocks so far
    more[8] = take(wide * high * 16 * 64);             // where each block starts
}

class EncodeHevc final : public Encode {
public:
    // HCP_BITSTREAM_BYTECOUNT_FRAME, HCP_IMAGE_STATUS_CONTROL
    EncodeHevc(const vcn::Format &f, uint32_t stream, uint32_t mocs) : Encode(f, stream, mocs, 0x28a0, 0x28bc), width_(vcn::align(f.width, 8)), height_(vcn::align(f.height, 8)) {}

    // The parameter sets, each with a start code. The program puts them in front of the stream
    static std::vector<uint8_t> parameter_sets(const vcn::Format &f) {
        std::vector<uint8_t> out;
        const auto profile = [&](vcn::Bits &b) {
            b.u(1, 8), b.u(0x60000000, 32);    // Main tier, Main profile
            b.u(9, 4), b.u(0, 32), b.u(0, 12); // progressive, frames only
            b.u(vcn::hevc_level(f), 8);
        };
        const auto pictures = [](vcn::Bits &b) { b.u(1, 1), b.ue(1), b.ue(0), b.ue(0); }; // two in the buffer, nothing reordered
        vcn::Bits v;
        v.u(0x4001, 16), v.u(0, 4), v.u(3, 2), v.u(0, 6), v.u(0, 3), v.u(1, 1), v.u(0xffff, 16);
        profile(v), pictures(v);
        v.u(0, 6), v.ue(0), v.u(0, 1), v.u(0, 1);
        v.trailing(), vcn::put_nal(out, v, 2);
        vcn::Bits s;
        const uint32_t width = vcn::align(f.width, 8), height = vcn::align(f.height, 8), cropX = (width - f.width) / 2, cropY = (height - f.height) / 2;
        s.u(0x4201, 16), s.u(0, 4), s.u(0, 3), s.u(1, 1);
        profile(s);
        s.ue(0), s.ue(1), s.ue(width), s.ue(height);
        s.u(cropX || cropY, 1);
        if (cropX || cropY) s.ue(0), s.ue(cropX), s.ue(0), s.ue(cropY);
        s.ue(0), s.ue(0), s.ue(vcn::kPocBits - 4);
        pictures(s);
        s.ue(0), s.ue(3), s.ue(0), s.ue(3), s.ue(kDepth), s.ue(kDepth); // blocks of 8 to 64, transforms of 4 to 32
        s.u(0, 1), s.u(1, 1), s.u(1, 1), s.u(0, 1);                     // no scaling lists; AMP; SAO; no PCM
        s.ue(1), s.ue(1), s.ue(0), s.ue(0), s.u(1, 1);                  // one reference picture set: the picture before
        s.u(0, 1), s.u(0, 1), s.u(0, 1);                                // no long-term pictures, temporal vectors or strong smoothing
        s.u(1, 1), vcn::put_vui_start(s, f);
        s.u(0, 3), s.u(0, 1);                                           // neutral chroma, fields, frame_field_info; window
        s.u(f.timing, 1);
        if (f.timing) s.u(f.fpsDen, 32), s.u(f.fpsNum, 32), s.u(0, 2); // without HRD
        s.u(0, 1), s.u(0, 1);                                          // no restrictions, no extension
        s.trailing(), vcn::put_nal(out, s, 2);
        vcn::Bits p;
        p.u(0x4401, 16), p.ue(0), p.ue(0);
        p.u(0, 7);                                // no dependent slices, output flags, extra bits, hidden signs, cabac_init
        p.ue(0), p.ue(0), p.se(0), p.u(0, 2);     // one reference each; no constrained_intra_pred, no transforms skipped
        p.u(1, 1), p.ue(0), p.se(0), p.se(0);     // cu_qp_delta_enabled: the engine wants it
        p.u(0, 4), p.u(0, 2), p.u(1, 1);          // no offsets, weights, bypass, tiles, wavefronts; loop filter across slices
        p.u(0, 3), p.ue(0), p.u(0, 2);
        p.trailing(), vcn::put_nal(out, p, 2);
        return out;
    }

    std::vector<uint32_t> commands(uint64_t session, const Frame &p) const override {
        const bool inter = p.frame != 0;
        const uint32_t last = p.turn ^ 1, qp = std::clamp(p.qp, RateControl::kLeast, RateControl::kMost), use = Encode::use();
        const uint64_t input = session + l_.input[p.input], own = session + l_.own[p.turn], other = session + l_.own[inter ? last : p.turn];
        const uint32_t wide = (width_ + 63) / 64, high = (height_ + 63) / 64, size = (width_ - 1) | (height_ - 1) << 16;
        VideoCommands c;
        c.raw({0x26u << 23 | 1 << 7 | 3, 0, 0, 0, 0});          // MI_FLUSH_DW: Video Pipeline Cache Invalidate
        c.raw({0x1du << 23, 1u << 8 | 1u << 9 | 0x300u << 16}); // MI_FORCE_WAKEUP: HEVC's power and H.264's
        c.begin(0x708b, 2), c[1] = 1 << 1;                      // VDENC_CONTROL_STATE: Vdenc Initialization
        c.begin(0x738a, 3), c[1] = 1;                           // VD_CONTROL_STATE: Pipeline Initialization
        c.raw({kWait});
        c.begin(0x7380, 7), c[1] = 1 | 1 << 2 | 1 << 10 | 1 << 12; // HCP_PIPE_MODE_SELECT: HEVC, encode, notes, with VDEnc
        c.raw({kWait});
        for (const uint32_t id : {1u, 0u, 5u}) { // HCP_SURFACE_STATE: the input, the encoder's own picture, those it refers to
            c.begin(0x7381, 5);
            c[1] = (l_.pitch - 1) | id << 28, c[2] = l_.rows | 4u << 27, c[3] = l_.rows << 16;
        }
        c.begin(0x7382, 121); // HCP_PIPE_BUF_ADDR_STATE
        constexpr uint32_t kTiles = 3 << 13;
        for (const uint32_t i : {85u, 88u, 91u, 94u, 106u, 109u, 112u, 115u, 118u}) c[i] = mocs_;
        c.buffer(1, own, mocs_ | kTiles);
        for (uint32_t i = 0; i < 9; ++i) c.buffer(4 + 3 * i, session + l_.lines + lines_.scratch[i], mocs_);
        c.buffer(31, session + l_.motion[p.turn], mocs_);
        for (uint32_t i = 0; i < 8; ++i) c.address(37 + 2 * i, other), c.address(66 + 2 * i, session + l_.motion[inter ? last : p.turn]);
        c[53] = mocs_ | kTiles, c[82] = mocs_;
        c.buffer(54, input, mocs_ | kTiles), c.buffer(57, session + l_.more[4], mocs_), c.buffer(60, session + l_.more[8], mocs_);
        c.buffer(63, session + l_.notes[0], mocs_), c.buffer(95, session + l_.more[5], mocs_), c.buffer(98, session + l_.more[6], mocs_);
        c.buffer(101, session + l_.more[3], mocs_);
        c.begin(0x7383, 29); // HCP_IND_OBJ_BASE_ADDR_STATE: where the stream goes
        for (const uint32_t i : {3u, 16u, 19u, 22u, 25u, 28u}) c[i] = mocs_;
        c.buffer(6, session + l_.more[0], mocs_), c.buffer(9, session + l_.bitstream, mocs_), c.address(12, session + l_.total);
        for (uint32_t k = 0; k < 8; ++k) { // HCP_FQM_STATE and HCP_QM_STATE: nothing is weighted. Bit 0: inter; then the size
            c.begin(0x7385, 34), c[1] = k | (k > 3 ? 0x1000u << 16 : 0);
            for (uint32_t i = 0; i < (k < 2 ? 8u : 32u); ++i) c[2 + i] = 0x10001000;
        }
        for (uint32_t k = 0; k < 8; ++k)
            for (uint32_t color = 0; color < (k < 6 ? 3u : 1u); ++color) {
                c.begin(0x7384, 18), c[1] = k | color << 3 | (k > 3 ? 16u << 5 : 0);
                for (uint32_t i = 0; i < (k < 2 ? 4u : 16u); ++i) c[2 + i] = 0x10101010;
            }

        c.begin(0x7080, 7); // VDENC_PIPE_MODE_SELECT
        c[1] = 1 << 15 | 1 << 17, c[2] = 1 | 1 << 3 | 2 << 4 | 3 << 8 | 6 << 16 | 2 << 20, c[3] = 3 | 3 << 8 | 4 << 24, c[5] = 1 << 17;
        c.begin(0x7081, 6), surface(c, 2, width_, height_, l_.pitch, l_.rows); // VDENC_SRC_SURFACE_STATE
        c.begin(0x7082, 6), surface(c, 2, width_, height_, l_.pitch, l_.rows); // VDENC_REF_SURFACE_STATE
        c.begin(0x7083, 10);                                                   // VDENC_DS_REF_SURFACE_STATE
        surface(c, 2, l_.eighth.width, l_.eighth.rows, l_.eighth.pitch, l_.eighth.rows), surface(c, 6, l_.quarter.width, l_.quarter.rows, l_.quarter.pitch, l_.quarter.rows);
        c.begin(0x7084, 89); // VDENC_PIPE_BUF_ADDR_STATE
        for (uint32_t i = 1; i <= 58; i += 3) c[i + 2] = mocs_;
        for (const uint32_t i : {62u, 65u, 68u, 77u, 83u, 86u}) c[i + 2] = mocs_;
        if (inter) {
            c.buffer(1, session + l_.eighths[last], mocs_), c.buffer(37, session + l_.quarters[last], mocs_), c.buffer(22, other, mocs_);
            c.buffer(19, session + l_.motion[last], mocs_);
        }
        c.buffer(10, input, mocs_), c.buffer(16, session + l_.more[1], mocs_), c.buffer(34, session + l_.notes[1], mocs_), c.buffer(46, session + l_.more[0], mocs_);
        c.buffer(49, session + l_.eighths[p.turn], mocs_), c.buffer(52, session + l_.quarters[p.turn], mocs_);
        c.buffer(62, session + l_.more[2], mocs_), c.buffer(65, session + l_.more[7], mocs_), c.buffer(77, session + l_.scratch[0], mocs_);

        cost(c, inter, qp);
        c.begin(0x7390, 41); // HCP_PIC_STATE
        c[1] = (width_ / 8 - 1) | (height_ / 8 - 1) << 16;
        c[2] = 3 << 2 | 3 << 6 | 1 << 29;                       // blocks of 8 to 64, transforms of 4 to 32, 4:2:0
        c[4] = 1 << 3 | 1 << 5 | 1 << 23;                       // SAO, quantizers of blocks, AMP
        c[5] = kDepth << 10 | kDepth << 13;
        constexpr uint32_t kMostBits = 64 * 64 * 3 / 2 * 8 * 5 / 3; // of one block, as the standard has it
        c[6] = (kMostBits & 0xffff) | kMostBits >> 16 << 17;
        c[19] = 1 << 6 | 1 << 7 | qp << 8 | 1 << 16 | 1 << 24 | 1u << 31;
        choices(c, p.frame, qp, use, size);

        if (inter)
            for (const uint32_t list : {0u, 1u}) c.begin(0x7392, 18), c[1] = list, c[2] = 1 | 1 << 15; // HCP_REF_IDX_STATE: the picture before
        c.begin(0x7394, 13);                                                                           // HCP_SLICE_STATE: one slice, all of the picture
        c[3] = (inter ? 0 : 2) | 1 << 2 | qp << 6;
        c[4] = 1 << 10 | 1 << 11 | 1 << 12 | 1 << 14 | 1 << 15 | 4 << 23;
        c[6] = kRoundIntra << 20 | kRoundInter << 26, c[7] = 1 << 2 | 1 << 9 | 1 << 10;
        vcn::Bits h;
        h.u(1, 32), h.u(inter ? 1 << 1 : 19 << 1, 8), h.u(1, 8); // TRAIL_R, IDR_W_RADL
        h.u(1, 1);
        if (!inter) h.u(0, 1);
        h.ue(0), h.ue(inter ? 0 : 2); // the engine makes pictures with two lists, which here are the same
        if (inter) h.u(p.frame & ((1 << vcn::kPocBits) - 1), vcn::kPocBits), h.u(1, 1);
        h.u(3, 2);                                // SAO of both
        if (inter) h.u(0, 1), h.u(0, 1), h.ue(0); // the usual number of references; vectors of both lists; 5 candidates to merge with
        h.se(int32_t(qp) - 26), h.u(1, 1);
        h.trailing();
        const uint32_t words = (h.count() + 31) / 32;
        c.begin(0x73a2, 2 + words); // HCP_PAK_INSERT_OBJECT
        c[1] = 1 << 2 | 1 << 3 | 4 << 4 | (h.count() % 32 ? h.count() % 32 : 32) << 8 | 1 << 14; // the last one; start codes in it are prevented after 4 bytes
        c.bytes(2, h.bytes().data(), uint32_t(h.bytes().size()));
        c.begin(0x7088, 7); // VDENC_WEIGHTSOFFSETS_STATE
        for (uint32_t i = 1; i < 3; ++i) c[i] = 1 | 1 << 16;
        tile(c, qp, use, size);
        c.begin(0x7087, 3), c[2] = high | wide << 16;            // VDENC_WALKER_STATE: go
        c.raw({0x77800000, 1 << 1 | 1 << 3 | 1 << 4 | 1 << 17}); // VD_PIPELINE_FLUSH: once VDEnc is done
        c.raw({0x26u << 23 | 3, 0, 0, 0, 0});                    // MI_FLUSH_DW
        c.raw({0x77800000, 1 | 1 << 4 | 1 << 16});               // and HEVC
        c.raw({0x26u << 23 | 3, 0, 0, 0, 0});
        return std::move(c.words);
    }

private:
    static constexpr uint32_t kDepth = 2, kRoundIntra = 10, kRoundInter = 4; // kDepth: how often transforms are split
    // VDENC_CMD1: what the choices of the encoder cost
    static void cost(VideoCommands &c, bool inter, uint32_t qp) {
        c.begin(0x708a, 39);
        c[1] = 0x05030200, c[2] = 0x0b090806;
        for (const uint32_t i : {3u, 6u}) c[i] = 0x1c140c04, c[i + 1] = 0x3c342c24, c[i + 2] = 0x5c544c44;
        c[9] = 50u << 24, c[10] = 0x1a0e170b, c[11] = 0x26141a0e;
        c[12] = inter ? 0x186e1a6e : 0x155c175c, c[13] = inter ? 0x3604001a : 0x2a040017;
        c[16] = inter ? 0x04070000 : 0x00150000, c[17] = inter ? 0x14141407 : 0x10102f15, c[18] = inter ? 0x441e : 0x1e1e, c[19] = 20 << 16;
        c[20] = c[21] = 0x0c0c0c0c;
        const double lambda = (inter ? 0.65 : 0.60) * std::exp2(std::max(0.0, (double(std::min(qp - 1, 50u)) - 11) / 3)); // and for differences its root
        c[22] = uint32_t(std::min(65535.0, lambda * 4 + 0.5)) | uint32_t(std::sqrt(lambda) * 4 + 0.5) << 16;
        for (uint32_t i = 23; i < 31; ++i) c[i] = 0x10101010;
        c[31] = inter ? 0x141414 : 0x2f1010;
        c[33] = 0x292a2b17, c[34] = 0x18191d1e, c[35] = 0x1f111213, c[36] = 0x1d1e1f11, c[37] = 0x12131a1b, c[38] = 0x1d0e0f11;
    }
    // VDENC_CMD2: what it tries
    static void choices(VideoCommands &c, uint32_t frame, uint32_t qp, uint32_t use, uint32_t size) {
        struct Use { uint32_t inter8, intra9, inter9, w12, w51, w52, w53, w54; };
        static constexpr Use kUses[] = {{0x90908090, 0xc40000, 0xc461e4, 0xffffffff, 0x33430952, 0x77f5b5b, 0xffff, 0x10080c0},
                                        {0xfffdfcaa, 0x840000, 0x84fcff, 0xffffffff, 0x3431552, 0x77f5bdb, 0xffffffff, 0x1008000},
                                        {0x55550000, 0x830000, 0x830000, 0xce4014a0, 0x22223552, 0x72d5959, 0xff000000, 0xc5008000},
                                        {0x55550000, 0x320000, 0x320000, 0x89800dc0, 0x12127006, 0x9294a5a, 0x8000, 0xbd00800c}};
        const Use &u = kUses[use == 1 ? 0 : use == 2 ? 1 : use < 6 ? 2 : 3];
        const bool inter = frame != 0;
        const uint32_t far = std::min(frame, 16u); // how long ago those were that aren't there
        c.begin(0x7089, 62);
        c[1] = size, c[2] = 3 | (inter ? 3 << 20 : 0);
        if (inter) c[3] = 1 | 1 << 8 | far << 16 | far << 24, c[4] = far | far << 8 | 4 << 16 | 0xfcu << 24;
        c[5] = 0xc0a000 | 3 << 10, c[7] = inter ? 0xe4003 : 0x64003;
        c[8] = inter ? u.inter8 : 0, c[9] = inter ? u.inter9 : u.intra9;
        c[11] = inter ? 0x87070700 : 0x87070707, c[12] = u.w12; // 7: no such picture
        c[16] = 0xf000000 | RateControl::kLeast | RateControl::kMost << 8;
        c[19] = 0x98000000, c[23] = 0xcccc0000, c[27] = qp << 8;
        c[28] = 0x7d00fa0, c[29] = 0x2bc0bb8, c[30] = 0x32003e8, c[31] = 0x1f4012c;
        constexpr uint32_t a = kRoundIntra, e = kRoundInter;
        c[32] = 0x190 | e << 16 | e << 20 | a << 24 | a << 28;
        c[33] = e * 0x1111 | a << 16 | a << 20 | e << 24 | e << 28;
        c[34] = e | e << 4 | a << 8 | a << 12 | e << 16 | e << 20;
        c[35] = 0xecc, c[51] = u.w51, c[52] = u.w52, c[53] = u.w53, c[54] = u.w54, c[61] = 0x11111111;
    }
    static void tile(VideoCommands &c, uint32_t qp, uint32_t use, uint32_t size) { // VDENC_HEVC_VP9_TILE_SLICE_STATE
        const auto limits = [](uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a7, uint32_t a8) { // in the order of Intel's table
            return std::array<uint32_t, 4>{a7 | 6 << 8 | 1 << 16 | a8 << 18 | 1 << 24, a4 | a2 << 16, a3 | a1 << 8 | a5 << 16 | 2 << 21 | 72 << 24 | 1u << 31, a0 << 16};
        };
        const auto l = qp <= 22   ? limits(16, 16, 2, 4, 10, 16, 1, 1)
                       : qp <= 27 ? limits(16, 16, 4, 8, 10, 12, 2, 1)
                       : qp <= 32 ? limits(32, 32, 8, 4, 10, 4, 2, 2)
                       : qp <= 37 ? limits(48, 32, 12, 6, 16, 4, 2, 2)
                       : qp <= 42 ? limits(64, 63, 12, 6, 24, 1, 2, 2)
                       : qp <= 47 ? limits(96, 63, 12, 6, 24, 1, 2, 3)
                       : qp <= 49 ? limits(128, 63, 16, 12, 32, 1, 2, 6)
                                  : limits(256, 48, 24, 6, 48, 1, 3, 8);
        c.begin(0x708d, 28);
        c[5] = size;
        for (uint32_t i = 0; i < 4; ++i) c[12 + i] = l[i];
        c[16] = (use > 5 ? 0x313131 : 0x3f3f3f) | 6 << 24 | 5u << 29;
    }
    const uint32_t width_, height_;
    const DecodeLayout lines_{{1, vcn::align(f_.width, 64), vcn::align(f_.height, 64), 8, 1}};
};

} // namespace windfall::intel
