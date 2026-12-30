// SPDX-License-Identifier: MIT
// The video block of the simulated cards of gfx11_sim.cpp and gfx12_sim.cpp: with CARD_PART the members of Card, without it
// the checks. The including file defines VCN5 (before vcn_sim.hpp), NAVI(name) for its driver's functions, and REG.
#ifdef CARD_PART
    // RAM that the video block may write, at a bus address above 64 GiB, and what the MM hub's VMID 0 makes of an address
    static constexpr uint64_t kRam = (1ull << 36) + (3ull << 20);
    std::vector<uint32_t> ram = std::vector<uint32_t>((8u << 20) / 4);
    uint64_t gart(uint32_t page) {
        const uint32_t lo = REG(MMHUB, MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32);
        const uint32_t *e = at(((uint64_t(reg[lo + 1]) << 32 | reg[lo]) & ~0xfffull) - kFbPa + kFbMc + uint64_t(page) * 8);
        return uint64_t(e[1]) << 32 | e[0];
    }
    uint32_t *video_at(uint64_t mc) {
        if (mc >= 64u << 20) return at(mc);
        const uint64_t pte = gart(uint32_t(mc >> 12)), to = (pte & 0xfffffffff000ull) + (mc & 0xffc);
        if ((pte & 0x67) == 0x67 && pte >> 48 == (VCN5 ? 0x80c0 : 3) && to >= kRam && to - kRam < ram.size() * 4) return &ram[(to - kRam) / 4];
        return bad("the video block misses its RAM", mc), at(kFbMc);
    }
    VcnSim video{reg, [this](uint64_t mc) { return video_at(mc); }, [this](const char *what, uint64_t v) { bad(what, v); }};
#else
// Two sessions at once, whose streams ci/check_streams.sh decodes; then a block that hangs, and a process that was killed.
bool check_video(Card &c, const windfall::amdgpu::Bus &bus, const std::string &dir) {
    using namespace windfall::vcn;
    const auto fail = [](const char *what) { return printf("SIM: video: %s\n", what), false; };
    struct Stream { const char *name; Format f; std::unique_ptr<Encoder> encoder; Encoder::Buffers b; std::vector<uint8_t> out; uint64_t base; };
    std::vector<Stream> streams;
    const auto add = [&](const char *name, Format f) { streams.push_back({name, f, nullptr, {}, headers(f), 0}); };
    Format f;
    f.width = 330, f.height = 242, f.profile = 66, f.keyInterval = 4;
    add("baseline.h264", f);
    f.width = 1280, f.height = 720, f.profile = 100, f.bitrate = 5000000, f.primaries = f.transfer = f.matrix = 1;
    add("high.h264", f);
    f.hevc = 1, f.fpsNum = 30000, f.fpsDen = 1001, f.height = 714;
    add("main.hevc", f);
    auto v = windfall::amdgpu::NAVI(video)(bus, dir.c_str());
    if (!v || !c.video.running || v->interface() != VcnSim::kEncoder || v->generation() != 4 + VCN5) return fail("it does not start");
    const auto put = [&](uint64_t at, uint32_t x) { c.vram[at / 4] = x; };
    uint64_t next = 224u << 20;
    for (Stream &s : streams) {
        const Layout l(s.f);
        s.encoder = std::make_unique<Encoder>(s.f, v->interface(), v->generation()), s.base = next;
        s.b.session = v->address(next), next += kSessionBytes;
        s.b.references = v->address(next), next += l.references;
        s.b.feedback = v->address(next), next += kFeedbackBytes;
        s.b.input = v->address(next), next += l.input;
        s.b.bitstream = v->address(next), next += l.bitstream, s.b.offset = 0;
        if (next > kBar || !v->run(s.encoder->begin(s.b))) return fail("a session does not begin");
    }
    if (c.video.sessions != streams.size()) return fail("the sessions mix");
    FILE *raw = fopen((dir + "/baseline.nv12").c_str(), "wb");
    if (!raw) return fail("no file");
    std::vector<uint8_t> shown;
    for (unsigned n = 0; n < 9; ++n)
        for (Stream &s : streams) {
            const Layout l(s.f);
            const bool key = s.encoder->next_is_key();
            const uint64_t in = s.b.input - v->address(0), out = s.b.bitstream - v->address(0), back = s.b.feedback - v->address(0);
            for (uint32_t i = 0; i < l.input; i += 4) put(in + i, (i * 2654435761u + n) & (i % 1024 < 960 ? ~0u : 0)); // zeros too
            put(back + 4, 0);
            if (!v->run(s.encoder->frame(s.b))) return fail("a frame fails");
            const uint32_t bytes = coded_bytes([&](unsigned i) { return c.vram[(back + 4 * i) / 4]; });
            if (!bytes || bytes > l.bitstream) return fail("a frame has no size");
            const auto *p = reinterpret_cast<const uint8_t *>(&c.vram[out / 4]);
            s.out.insert(s.out.end(), p, p + bytes);
            if (&s != &streams[0]) continue;
            if (key) { // what a decoder shows of it, until the next key frame
                shown.clear();
                const auto *q = reinterpret_cast<const uint8_t *>(&c.vram[in / 4]);
                for (uint32_t i = 0; i < s.f.height * 3 / 2; ++i) {
                    const uint8_t *row = q + (i < s.f.height ? i : l.height + i - s.f.height) * l.pitch;
                    shown.insert(shown.end(), row, row + s.f.width);
                }
            }
            fwrite(shown.data(), 1, shown.size(), raw);
        }
    fclose(raw);
    for (Stream &s : streams) {
        if (!v->run(s.encoder->end(s.b))) return fail("a session does not end");
        FILE *file = fopen((dir + "/" + s.name).c_str(), "wb");
        if (!file) return fail("no file");
        fwrite(s.out.data(), 1, s.out.size(), file), fclose(file);
    }
    v.reset();
    if (c.video.sessions || c.video.powered || c.video.frames != 27) return fail("it does not stop");
    if (!(v = windfall::amdgpu::NAVI(video)(bus, dir.c_str()))) return fail("it does not start again");
    c.video.hang = true;
    if (v->run({0}) || v->run({0})) return fail("a hang is not noticed");
    v.reset();
    if (c.video.powered) return fail("a stuck block keeps its power");
    c.video.hang = false;
    // Killed: nobody has stopped it
    if (!(v = windfall::amdgpu::NAVI(video)(bus, dir.c_str()))) return fail("it does not start after a hang");
    auto second = windfall::amdgpu::NAVI(video)(bus, dir.c_str());
    const bool ok = second && c.video.powered;
    second.reset(), sim_killed = v.release(); // its owner never stops it
    return ok && !c.video.powered;
}

// `windfall-amdgpu video` with two programs at once, one that goes away in the middle, and a block that hangs.
bool check_video_server(Card &c, const windfall::amdgpu::Bus &bus, const std::string &dir) {
    using namespace windfall;
    const auto fail = [](const char *what) { return printf("SIM: video service: %s\n", what), false; };
    const std::string path = dir + "/video.sock";
    std::map<uint64_t, uint64_t> taken; // offset, bytes
    int starts = 0, result = -1;
    VideoHost host;
    host.vram = bus.vram, host.idleMs = 700;
    host.start = [&] { return ++starts, windfall::amdgpu::NAVI(video)(bus, dir.c_str()); };
    host.allocate = [&](uint64_t bytes, bool, uint64_t &offset) {
        offset = 224u << 20;
        for (const auto &[at, size] : taken) {
            if (offset + bytes <= at) break;
            offset = (at + size + 4095) & ~4095ull;
        }
        if (offset + bytes > kBar || !taken.emplace(offset, bytes).second) return false;
        memset(const_cast<uint8_t *>(bus.vram) + offset, 0xdb, bytes); // what others leave there
        return true;
    };
    host.clear = [&](uint64_t offset, uint64_t bytes) { return memset(const_cast<uint8_t *>(bus.vram) + offset, 0, bytes), true; };
    host.memory = [&](uint64_t bytes, windfall::amdgpu::HostMemory &m) {
        static uint64_t given = 0; // small pieces that don't follow each other
        const uint64_t at = given += 128u << 10;
        bytes = 64u << 10;
        if (at + bytes > c.ram.size() * 4) return false;
        m = {Card::kRam + at, bytes, reinterpret_cast<volatile uint8_t *>(c.ram.data()) + at};
        return true;
    };
    host.copy = [&](const std::vector<windfall::amdgpu::HostMemory> &from, uint64_t bytes, uint64_t to) {
        for (const auto &m : from) {
            const uint64_t n = std::min(bytes, m.bytes);
            memcpy(const_cast<uint8_t *>(bus.vram) + to, const_cast<const uint8_t *>(m.cpu), n), to += n, bytes -= n;
        }
        return !bytes;
    };
    host.release = [&](uint64_t offset) { if (!taken.erase(offset)) c.bad("VRAM is given back twice", offset); };
    std::thread server([&] { result = serve_video(host, path.c_str()); });
    const auto wait = [](const std::function<bool()> &what) {
        for (int i = 0; i < 300; ++i, usleep(10000))
            if (what()) return true;
        return false;
    };
    const auto program = [&](uint32_t seed, unsigned frames, bool leaves) {
        vcn::Format f;
        f.width = 330, f.height = 242, f.profile = 66;
        volatile uint8_t *const vram = host.everything ? nullptr : bus.vram; // a program that maps none
        const uint64_t reach = host.everything ? 0 : kBar;
        video::Client client(vram, reach);
        if (!client.open(f, path.c_str())) return false;
        std::vector<uint8_t> stream = vcn::headers(f), one, shown, last;
        std::vector<uint8_t> luma(340 * 242), chroma(336 * 121);
        for (unsigned n = 0; n < frames; ++n) {
            for (size_t i = 0; i < luma.size(); ++i) luma[i] = uint8_t(i * seed + n + 1);
            for (size_t i = 0; i < chroma.size(); ++i) chroma[i] = uint8_t(i * seed / 3 + n + 1);
            client.put(n % video::kSlots, luma.data(), 340, chroma.data(), 336);
            bool key = false;
            if (!client.encode(n % video::kSlots, n == 5, one, key) || key != (n == 0 || n == 5)) return false;
            if (vcn::nal_units(one.data(), one.size()).size() != 1) return false;
            stream.insert(stream.end(), one.begin(), one.end());
            if (key) {
                last.clear();
                for (size_t y = 0; y < 242; ++y) last.insert(last.end(), &luma[y * 340], &luma[y * 340] + 330);
                for (size_t y = 0; y < 121; ++y) last.insert(last.end(), &chroma[y * 336], &chroma[y * 336] + 330);
            }
            shown.insert(shown.end(), last.begin(), last.end());
        }
        if (leaves) return true;
        // And back
        video::AvcStream reader;
        video::DecoderClient decoder(vram, reach);
        std::vector<uint8_t> slices, seen;
        uint32_t n = 0;
        for (const auto &units : video::pictures(stream, false)) {
            vcn::Picture p;
            vcn::CodedFormat coded;
            video::Crop crop;
            if (reader.picture(units, p, slices) != video::Stream::READY || !reader.format(coded, crop) || reader.order() != int32_t(n % 5 * 2)) return false;
            if (!n && !decoder.open(coded, path.c_str())) return false;
            const uint32_t slot = n++ % video::kSlots;
            if (!decoder.put(slot, slices) || !decoder.decode(slot, p)) return false;
            const size_t at = seen.size();
            seen.resize(at + 330 * 363);
            decoder.get(slot, crop, &seen[at], 330, &seen[at + 330 * 242], 330);
        }
        if (n != frames || seen != shown) return false;
        const std::string name = dir + "/service" + std::to_string(seed);
        for (const auto &[suffix, data] : {std::pair{".h264", &stream}, std::pair{".nv12", &shown}}) {
            FILE *file = fopen((name + suffix).c_str(), "wb");
            if (!file) return false;
            fwrite(data->data(), 1, data->size(), file), fclose(file);
        }
        return true;
    };
    bool ok[3] = {};
    const bool up = wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); });
    if (up) {
        std::thread a([&] { ok[0] = program(7, 8, false); }), b([&] { ok[1] = program(11, 8, false); });
        ok[2] = program(13, 2, true);
        a.join(), b.join();
    }
    const bool off = wait([&] { return !c.video.powered; });
    vcn::Format bad;
    bad.width = 100;
    video::Client refused(bus.vram, kBar);
    const bool strict = !refused.open(bad, path.c_str());
    const bool again = program(17, 1, true);
    kill(getpid(), SIGTERM), server.join();
    if (!up || !ok[0] || !ok[1] || !ok[2]) return fail("a stream fails");
    if (std::all_of(c.ram.begin(), c.ram.end(), [](uint32_t v) { return !v; })) return fail("no picture came through RAM");
    if (c.gart((32u << 20) >> 12) & 2) return fail("the block keeps its way to RAM");
    if (!off || !strict || !again || starts != 2 || result || c.video.powered || !taken.empty()) return fail("it does not clean up");
    // Everything through RAM. Two programs at once share it
    host.everything = true;
    server = std::thread([&] { result = serve_video(host, path.c_str()); });
    const auto serves = [&] { return wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); }); };
    const std::string door = dir + video::kDoor;
    mkdir((dir + "/tmp").c_str(), 0700);
    const auto more = [&] { // as `video-door` does, and then a sandboxed program with the directory as its HOME
        video::Request q;
        q.what = video::DOOR;
        char name[video::kDoorBytes] = {};
        strncpy(name, door.c_str(), sizeof name - 1);
        video::Reply r;
        const int fd = video::connect_to(path.c_str());
        const bool there = video::send_all(fd, &q, sizeof q) && video::send_all(fd, name, sizeof name) && video::receive_all(fd, &r, sizeof r) && r.ok;
        close(fd);
        const int through = there ? video::connect_to(door.c_str()) : -1;
        return through >= 0 && !close(through);
    };
    if ((ok[0] = ok[1] = serves() && more() && more())) {
        std::thread a([&] { ok[0] = program(23, 8, false); }), b([&] { ok[1] = program(29, 8, false); });
        a.join(), b.join();
    }
    kill(getpid(), SIGTERM), server.join();
    if (!ok[0] || !ok[1] || result || !taken.empty()) return fail("a stream through RAM alone fails");
    host.everything = false;
    host.memory = nullptr; // now they stay in VRAM
    server = std::thread([&] { result = serve_video(host, path.c_str()); });
    if (!wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); }) || !program(19, 8, false)) return fail("a stream without shared RAM fails");
    vcn::Format f;
    f.width = 640, f.height = 360, f.hevc = 1;
    bool key = false;
    std::vector<uint8_t> one;
    bool hangs = false;
    {
        video::Client client(bus.vram, kBar);
        hangs = wait([&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); }) && client.open(f, path.c_str()) &&
                client.encode(0, false, one, key);
        c.video.hang = true;
        hangs = hangs && !client.encode(1, false, one, key);
    }
    server.join();
    c.video.hang = false;
    return hangs && result == 1 ? true : fail("a hang does not end it");
}
#endif
