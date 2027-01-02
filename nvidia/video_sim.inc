// SPDX-License-Identifier: MIT
// The video engines of the simulated card (gsp_sim.cpp): with CARD_PART the members of Card, without it the checks. They look at
// what they are told and move pictures, but don't code any: a "coded" picture is a start code and a checksum.
#ifdef CARD_PART
    // Pictures, pixel by pixel, from the layout's description: blocks of two GOBs, each 64 bytes by 8 lines in sectors of 16 by 2 in pairs
    static uint64_t pixel_at(uint64_t x, uint64_t y, uint64_t pitch) {
        const uint64_t block = y / 16 * (pitch / 64) + x / 64, gob = y / 8 % 2, gx = x % 64, gy = y % 8;
        const uint64_t half = gx / 32, tall = gy / 4, wide = gx % 32 / 16;
        return block * 1024 + gob * 512 + half * 256 + tall * 128 + wide * 64 + gy % 4 * 16 + gx % 16;
    }
    // The H.264 decoder's order, as it was found on a card: which 8 bytes stand in the 8 places of a block's first lines, in the order above
    static uint64_t avc_at(uint64_t x, uint64_t y, uint64_t pitch, bool chroma) {
        static const uint8_t luma[8][2] = {{0, 0}, {0, 1}, {8, 0}, {8, 1}, {32, 0}, {32, 1}, {40, 0}, {40, 1}}, both[8][2] = {{0, 0}, {8, 0}, {0, 4}, {8, 4}, {32, 0}, {40, 0}, {32, 4}, {40, 4}};
        for (uint32_t row = 0; row < 8; row++)
            for (uint32_t i = 0; i < 8; i++) {
                const auto &t = chroma ? both[i] : luma[i];
                if (x % 64 / 8 * 8 == t[0] + row / 4 * 16u && y % 8 == t[1] + row % 4 * (chroma ? 1u : 2u)) return pixel_at(x / 64 * 64 + i * 8 + x % 8, y / 8 * 8 + row, pitch);
            }
        return ~0ull;
    }
    static uint8_t shade(uint64_t x, uint64_t y, uint32_t seed) { return uint8_t(x * 7 + y * 13 + (x * y >> 4) + seed); }
    Bytes read(uint64_t address, size_t bytes) {
        Bytes b(bytes);
        gpu(address, b.data(), bytes);
        return b;
    }
    void write(uint64_t address, Bytes b) { gpu(address, b.data(), b.size(), true); }
    uint32_t field(uint32_t m) {
        CHECK(now->methods.count(m));
        return now->methods[m];
    }
    uint64_t address(uint32_t m) { return uint64_t(field(m)) << 8; }
    void touch(uint64_t at, uint64_t bytes) { // as far as the engine may write there; the memory was cleared
        for (const uint64_t a : {at, at + bytes - 4}) {
            uint32_t v = gpu<uint32_t>(a);
            gpu(a, &v, 4, true);
        }
    }
    uint32_t coded = 0, decoded = 0, copies = 0;
    Bytes seenInput; // the encoder's: luma, then chroma, width by height
    void video_method(uint32_t m, uint32_t v) {
        const uint32_t cls = running == 1 || running == copies_unit() ? (gb ? 0xcab5 : 0xc7b5) : (gb ? 0xcf00 : ad ? 0xc900 : 0xc700) | (running < 0x1b ? 0xb0 : 0xb7);
        CHECK(m == 0 ? v == cls : now->methods[0] == cls);
        now->methods[m] = v;
        if (m == 0x304 && running != 1) {
            CHECK(v == 0);
            release();
        }
        if (m != 0x300) return;
        if (running == 1 || running == copies_unit()) copy_engine(v);
        else if (running < 0x1b) decode();
        else encode();
    }
    void release() {
        uint32_t value = field(0x248);
        gpu(uint64_t(field(0x240)) << 32 | field(0x244), &value, 4, true);
    }
    void copy_engine(uint32_t v) {
        if ((v & 3) == 0) {
            CHECK(v == 0xc);
            return release();
        }
        CHECK((v & ~0x400u) == 0x186 && field(0x41c) == 1);
        const uint64_t to = uint64_t(field(0x408)) << 32 | field(0x40c);
        if (fault == COPIES_NOTHING && running == copies_unit()) return;
        ++copies;
        if (v & 0x400) {
            CHECK(field(0x708) == 0x30004);
            Bytes b(field(0x418) * 4ull);
            for (size_t i = 0; i < b.size(); i += 4) set(b, i, field(0x700));
            return write(to, b);
        }
        write(to, read(uint64_t(field(0x400)) << 32 | field(0x404), field(0x418)));
    }
    void decode() {
        namespace v = windfall::nvidia::video;
        const bool hevc = field(0x200) == 7;
        CHECK(field(0x400) == (0x42050u | (hevc ? 7 : 3)));
        const Bytes setup = read(address(0x404), 0x4000);
        uint32_t width, height, sample = 1, pitch, bytes, slot;
        if (hevc) {
            const auto s = at<v::nvdec_hevc_pic_s>(setup, 0);
            width = s.pic_width_in_luma_samples, height = s.pic_height_in_luma_samples, sample = s.bit_depth_luma > 8 ? 2 : 1;
            CHECK(s.reserved7 == (gb && sample == 2 ? 4 : 0) && at<uint32_t>(setup, sizeof s + 8) == (gb ? 16 : 0));
            pitch = s.framestride[0] * sample, bytes = s.stream_len, slot = s.curr_pic_idx;
            touch(address(0x588), uint64_t(s.v3.HevcSliceEdgeOffset) << 8), touch(address(0x590), 0x10000), touch(address(0x4c8), pitch * 8);
        } else {
            const auto s = at<v::nvdec_h264_pic_s>(setup, 0);
            width = uint32_t(s.PicWidthInMbs) * 16, height = uint32_t(s.FrameHeightInMbs) * 16, pitch = s.pitch_luma, bytes = s.stream_len, slot = s.CurrPicIdx;
            CHECK(s.slice_count == 1 && gpu<uint32_t>(address(0x410)) == 0);
            touch(address(0x418), uint64_t(s.HistBufferSize) << 8), touch(address(0x500), 8 * M);
        }
        CHECK(slot == field(0x40c));
        if (gb) touch(address(0x4dc), 2 * M);
        else CHECK(!now->methods.count(0x4dc)); // GA10x has no such method
        touch(address(0x414), 256);
        const Bytes stream = read(address(0x408), bytes);
        CHECK(stream[0] == 0 && stream[1] == 0 && stream[2] == 1 && stream.back());
        const auto plane = [&](uint64_t to, uint32_t rows, uint32_t seed) {
            Bytes tiles(size_t(pitch) * ((rows + 15) & ~15u));
            for (uint32_t y = 0; y < rows; y++)
                for (uint32_t x = 0; x < width * sample; x++) tiles[hevc || !gb ? pixel_at(x, y, pitch) : avc_at(x, y, pitch, seed != stream.back())] = shade(x, y, seed);
            write(to, tiles);
        };
        plane(address(0x430 + 4 * slot), height, stream.back()), plane(address(0x474 + 4 * slot), height / 2, stream.back() + 1u);
        Bytes status(64);
        words(status, 0, {width / 16 * height / 16, 0, 1000, 0});
        write(address(0x424), status);
        ++decoded;
    }
    void encode() {
        namespace v = windfall::nvidia::video;
        const bool hevc = field(0x200) == 3;
        CHECK((field(0x700) & 0xfff) == (hevc ? 0x104 : 0x103) && field(0x704) == coded);
        const Bytes setup = read(address(0x710), 0x1000);
        CHECK(at<uint32_t>(setup, 0) == (gb ? 0xcfb70006 : ad ? 0xc9b70006 : 0xc7b70006));
        const auto in = at<v::nvenc_h264_drv_pic_setup_s>(setup, 0).input_cfg; // the same place in both
        const uint32_t width = in.frame_width_minus1 + 1u, height = in.frame_height_minus1 + 1u, pitch = in.sfc_pitch;
        seenInput.clear();
        for (const uint32_t plane : {0u, 1u}) {
            const uint32_t rows = height >> plane;
            const Bytes tiles = read(address(plane ? 0x740 : 0x734), size_t(pitch) * ((rows + 15) & ~15u));
            for (uint32_t y = 0; y < rows; y++)
                for (uint32_t x = 0; x < width; x++) seenInput.push_back(tiles[pixel_at(x, y, pitch)]);
        }
        const uint64_t picture = address(0x730);
        touch(picture, address(0x74c) - picture), touch(address(0x74c), 256), touch(address(0x720), 0x10000), touch(address(0x724), 0x20000);
        if (coded % 4) { // not a key picture: the reference is the one before
            CHECK(hevc ? address(0x400) == lastPicture : address(0x400 + 4 * uint32_t(at<v::nvenc_h264_drv_pic_setup_s>(setup, 0).pic_control.l0[0] / 2)) == lastPicture);
            CHECK(picture != lastPicture);
            touch(address(0x738), 0x10000), touch(address(0x73c), 0x10000);
        }
        lastPicture = picture;
        uint32_t sum = 0;
        for (const uint8_t b : seenInput) sum = sum * 31 + b;
        const Bytes out = {0, 0, 0, 1, uint8_t(hevc ? 2 : 0x65), uint8_t(sum | 1), uint8_t(sum >> 8 | 1), 0x80};
        write(address(0x71c) + 256, out);
        v::nvenc_pic_stat_s s{};
        s.total_bit_count = uint32_t(out.size()) * 8, s.bitstream_start_pos = 256;
        Bytes status(sizeof s);
        memcpy(status.data(), &s, sizeof s);
        if (failNext) set(status, 4, 7u << 2), failNext = false;
        write(address(0x718), status);
        ++coded;
    }
    uint64_t lastPicture = 0;
    bool failNext = false;
#else
void run_video(const Files &files) {
    {
        windfall::nvidia::VideoClocks c; // us, busy us: flat out, then in its own time, then nothing
        uint64_t now = 1000000, busy = 0;
        CHECK(!c.fast(now, busy));
        const auto pass = [&](uint32_t steps, uint32_t part) { bool fast = false; while (steps--) now += 250000, busy += 2500 * part, fast = c.fast(now, busy); return fast; };
        CHECK(!pass(20, 25) && pass(1, 60) && pass(20, 25) && pass(7, 0) && !pass(1, 0) && !pass(20, 25));
        windfall::nvidia::VideoClocks copies(20, 5, 50000); // the Mac's frames: 1080p in the slowest state, then in the fastest; a small window
        const auto copy = [&](uint32_t steps, uint32_t part) { bool fast = false; while (steps--) now += 50000, busy += 500 * part, fast = copies.fast(now, busy); return fast; };
        copies.fast(now, busy = 0);
        CHECK(!copy(20, 11) && copy(1, 55) && copy(20, 15) && copy(39, 3) && !copy(1, 3));
        windfall::nvidia::FrameClocks frames; // a blinking cursor, a movement, a pause, then a light one that goes on
        uint32_t done = 7;
        const auto draw = [&](uint32_t steps, uint32_t each, int32_t part) { bool fast = false; while (steps--) now += 50000, done += each, fast = frames.fast(now, done, part); return fast; };
        CHECK(!draw(1, 0, 0));
        for (int i = 0; i < 10; i++) CHECK(!draw(1, 1, 0) && !draw(9, 0, 0));
        CHECK(!draw(2, 1, 0) && draw(1, 1, 0) && draw(200, 3, 30) && draw(39, 0, 0) && !draw(1, 0, 0));
        CHECK(draw(99, 1, 2) && !draw(20, 1, 2) && !draw(200, 1, 50) && !draw(40, 0, 0) && draw(3, 1, -1) && draw(300, 1, -1));
    }
    using namespace windfall;
    current = "video";
    for (uint32_t lines = 1; lines < 4400; lines++) {
        uint32_t next = 0; // one after another here
        in_bands(lines, [&](uint32_t first, uint32_t end) { CHECK(first == next && first % 16 == 0 && end > first); next = end; });
        CHECK(next == lines);
    }
    Card card(NONE, files);
    card.load = files.load, card.unload = files.unload;
    const PciInfo pci{0x50000000, 0x280000000000, 0x280400000000, card_id(), 0x12345678, 0xa1, 0x300};
    Gsp gsp(card, pci, files.fw, gb ? Bytes() : read_rom(card));
    try {
        gsp.start();
        Compute compute(card, gsp, gsp.static_info());
        compute.start(2);
        VideoEngines engines(compute, card);
        CHECK(engines.decoders() == (gb ? 4 : 1) && engines.encoders() == (gb ? 3 : 1) && engines.copiers() == 2);
        card.set_vram(card.bar1Root, uint64_t(gb ? 0x7770012 : 0x7770002));
        const uint64_t window = Card::snoops ? 0x90000000 : 0x1300000000; // the Altra's, and a Pi 5's with 16 GB
        const Memory host = card.alloc(8 * M); // in pieces
        memset(host.cpu, 0x5a, host.size);     // an earlier owner's, still in the CPU's caches
        const auto handoff = compute.share(window, host.size, 0, &host);
        engines.probe(compute);
        CHECK(engines.check(compute) == 0);
        VideoArena arena(window, host.cpu, host.size, Compute::kVramBase + handoff[6], handoff[7]);
        for (const bool hevc : {false, true}) {
            vcn::CodedFormat f;
            f.hevc = hevc, f.width = 208, f.height = hevc ? 144 : 560, // the taller one in several parts
                f.bits = hevc ? 10 : 8, f.slots = 3;
            DecodeSession d(engines, arena, 0, f);
            CHECK(d.open());
            std::vector<uint8_t> out(d.layout().output);
            for (uint32_t n = 0; n < 70; n++) { // more than there are slots for commands
                vcn::Picture p;
                Bytes slices(128);
                words(slices, 0, {0x65010000, 0x42 + n});
                p.bytes = 128, p.slot = n % 3;
                if (hevc) memset(p.hevc.slots, 0x7f, 16), p.hevc.lumaBits = p.hevc.chromaBits = 2;
                else memset(p.avc.slots, 0xff, 16);
                CHECK(d.decode(slices.data(), p, out.data()) && d.problem().empty());
                uint32_t wrong = 0;
                for (uint32_t plane = 0; plane < 2; plane++)
                    for (uint32_t y = 0; y < f.height >> plane; y++)
                        for (uint32_t x = 0; x < f.width * d.layout().sample; x++)
                            wrong += out[size_t((plane ? f.height : 0) + y) * d.layout().pitch + x] != Card::shade(x, y, 0x42 + n + plane);
                CHECK(!wrong);
            }
        }
        for (const bool hevc : {false, true}) {
            vcn::Format f;
            f.hevc = hevc, f.width = 202, f.height = 134, f.keyInterval = 4, f.preset = hevc ? 2 : 0;
            EncodeSession e(engines, arena, 0, f);
            CHECK(e.open());
            card.coded = 0;
            Bytes picture(e.layout().input), out(e.layout().bitstream), want;
            for (uint32_t y = 0; y < f.height * 3 / 2; y++)
                for (uint32_t x = 0; x < f.width; x++)
                    want.push_back(picture[size_t(y < f.height ? y : e.layout().height + y - f.height) * e.layout().pitch + x] = Card::shade(x, y, 5));
            for (uint32_t n = 0; n < 9; n++) {
                bool key = false;
                CHECK(e.encode(picture.data(), false, out.data(), key) == 8 && key == (n % 4 == 0) && out[3] == 1 && card.seenInput == want);
            }
            bool key = false;
            card.failNext = true;
            CHECK(!e.encode(picture.data(), false, out.data(), key) && e.problem().find("0x7") != std::string::npos);
        }
        const std::string path = "/tmp/windfall-video-sim." + std::to_string(getpid());
        { // a program that goes away without waiting; the service ends with its pictures
            windfall::video::Service service(windfall::video::card<EncodeSession, DecodeSession>(engines, arena, windfall::nvidia::video::parameter_sets), path.c_str());
            vcn::Format f;
            f.width = 202, f.height = 134;
            const Bytes picture(f.width * f.height * 3 / 2);
            windfall::video::Client gone(nullptr, 0);
            card.coded = 0;
            CHECK(gone.open(f, path.c_str()));
            for (uint32_t n = 0; n < 3; n++) {
                gone.put(n, picture.data(), f.width, &picture[f.width * f.height], f.width);
                CHECK(gone.request(n, false));
            }
        }
        { // the same through the service, as programs do it
            windfall::video::Service service(windfall::video::card<EncodeSession, DecodeSession>(engines, arena, windfall::nvidia::video::parameter_sets), path.c_str());
            vcn::Format f;
            f.width = 202, f.height = 134, f.keyInterval = 4, f.hevc = 1;
            windfall::video::Client c(nullptr, 0);
            card.coded = 0;
            { // as `video-door` asks for it, twice: a sandboxed app's own way in. No other name than that
                const std::string dir = path + ".home", door = dir + windfall::video::kDoor;
                mkdir(dir.c_str(), 0700), mkdir((dir + "/tmp").c_str(), 0700);
                const auto ask = [&](const std::string &name) {
                    windfall::video::Request q;
                    q.what = windfall::video::DOOR;
                    char at[windfall::video::kDoorBytes] = {};
                    strncpy(at, name.c_str(), sizeof at - 1);
                    windfall::video::Reply r;
                    const int fd = windfall::video::connect_to(path.c_str());
                    const bool there = windfall::video::send_all(fd, &q, sizeof q) && windfall::video::send_all(fd, at, sizeof at) && windfall::video::receive_all(fd, &r, sizeof r) && r.ok;
                    return close(fd), there;
                };
                CHECK(ask(door) && ask(door) && !ask(dir + "/other.sock"));
                windfall::video::Client boxed(nullptr, 0);
                CHECK(boxed.open(f, door.c_str()));
            }
            CHECK(c.open(f, path.c_str()) && c.parameters() == nvidia::video::parameter_sets(f));
            Bytes picture(f.width * f.height * 3 / 2);
            for (size_t i = 0; i < picture.size(); i++) picture[i] = Card::shade(i % f.width, i / f.width, 9);
            std::vector<uint8_t> coded;
            for (uint32_t n = 0; n < 5; n++) {
                bool key = false;
                c.put(n % 3, picture.data(), f.width, &picture[f.width * f.height], f.width);
                CHECK(c.encode(n % 3, false, coded, key) && key == (n % 4 == 0) && coded.size() == 8 && card.seenInput == picture);
            }
            { // asked for before the earlier ones are finished; each has to come from its own picture
                windfall::video::Client early(nullptr, 0);
                card.coded = 0;
                CHECK(early.open(f, path.c_str()));
                for (uint32_t n = 0; n < 12; n++) {
                    if (n >= 3) {
                        bool key = false;
                        CHECK(early.finish(n % 3, coded, key) && key == ((n - 3) % 4 == 0) && coded.size() == 8 && coded[3] == 1);
                    }
                    Bytes own(picture.size(), uint8_t(n + 1));
                    early.put(n % 3, own.data(), f.width, &own[f.width * f.height], f.width);
                    CHECK(early.request(n % 3, false));
                }
                bool key = false;
                for (uint32_t n = 0; n < 3; n++) CHECK(early.finish(n, coded, key));
                CHECK(card.seenInput == Bytes(picture.size(), 12) && !key);
            }
            vcn::CodedFormat g;
            g.width = 208, g.height = 144;
            windfall::video::DecoderClient d(nullptr, 0);
            CHECK(d.open(g, path.c_str()));
            Bytes slices(128), luma(200 * 140), chroma(200 * 70);
            words(slices, 0, {0x65010000, 0x77});
            vcn::Picture p;
            p.bytes = 128, p.slot = 1;
            memset(p.avc.slots, 0xff, 16);
            CHECK(d.put(2, slices) && d.decode(2, p));
            d.get(2, {4, 2, 200, 140}, luma.data(), 200, chroma.data(), 200);
            CHECK(luma[200 * 139 + 199] == Card::shade(203, 141, 0x77) && chroma[200 * 69 + 199] == Card::shade(203, 70, 0x78) && luma[0] == Card::shade(4, 2, 0x77));
            p.slot = 9;
            CHECK(!d.decode(2, p));
            for (const uint32_t bits : {8u, 10u}) {
                g.hevc = 1, g.bits = bits;
                const uint32_t sample = bits / 8 + (bits > 8);
                windfall::video::DecoderClient h(nullptr, 0);
                CHECK(h.open(g, path.c_str()) && h.put(0, slices));
                vcn::Picture q;
                q.bytes = 128, memset(q.hevc.slots, 0x7f, 16), q.hevc.lumaBits = q.hevc.chromaBits = uint8_t(bits - 8);
                CHECK(h.decode(0, q));
                Bytes y(200 * sample * 140), uv(200 * sample * 70);
                for (uint32_t part = 0; part < 3; part++) h.get(0, {4, 2, 200, 140}, y.data(), 200 * sample, uv.data(), 200 * sample, part, 3);
                CHECK(y[0] == Card::shade(4 * sample, 2, 0x77) && y.back() == Card::shade(204 * sample - 1, 141, 0x77) && uv.back() == Card::shade(204 * sample - 1, 70, 0x78));
            }
            f.width = f.height = 4096; // more than there is memory
            CHECK(!windfall::video::Client(nullptr, 0).open(f, path.c_str()));
        }
        Bytes b(0x28); // the decoder's channel goes, and only that
        set(b, 0, 0x13u), set(b, 4, 50u), set(b, 16, 31u);
        card.answer(0x1004, b);
        compute.watch(1000);
        CHECK(engines.check(compute) == 1 && engines.works() == gb && (!gb || engines.decode(0, {}) && engines.clear(0, Compute::kVramBase + handoff[6], 16)));
        compute.stop();
        CHECK(card.objects.empty());
    } catch (const Error &e) {
        bad("%s", e.what());
    }
    CHECK(gsp.stop());
    printf("%-36s %u decoded, %u copies\n", "video engines", card.decoded, card.copies);
}
#endif
