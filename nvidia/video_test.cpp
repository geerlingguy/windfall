// SPDX-License-Identifier: MIT
#include "video_test.hpp"
#include "../video/stream.hpp"
#include "../video/test_pattern.hpp"

#include <cerrno>
#include <cstring>
#include <map>

namespace windfall::nvidia {
namespace {

std::unique_ptr<windfall::video::Stream> reader(bool hevc) {
    if (hevc) return std::make_unique<windfall::video::HevcStream>();
    return std::make_unique<windfall::video::AvcStream>();
}

// Decodes a stream picture by picture. `show` gets each, cropped, in the order of showing: NV12, or P010
struct Decoding {
    Bus &bus;
    VideoEngines &engines;
    const VideoMemory &memory;
    bool hevc;
    std::function<void(const std::vector<uint8_t> &)> show;
    uint32_t frames = 0, skipped = 0, damaged = 0;
    uint64_t us = 0;
    std::string error{}, note{};
    std::unique_ptr<windfall::video::Stream> stream = reader(hevc);
    std::unique_ptr<DecodeSession> session{};
    vcn::CodedFormat format{};
    std::map<int32_t, std::vector<uint8_t>> waiting{}; // for those that come before them

    void flush(size_t keep) {
        for (; waiting.size() > keep; waiting.erase(waiting.begin())) show(waiting.begin()->second);
    }
    bool add(const std::vector<windfall::video::Unit> &units) { // false: `error` says why
        vcn::Picture p;
        std::vector<uint8_t> slices;
        const auto result = stream->picture(units, p, slices);
        if (result == windfall::video::Stream::UNSUPPORTED) return error = "a kind of stream that the card doesn't decode", false;
        if (result != windfall::video::Stream::READY) return ++skipped, true;
        vcn::CodedFormat f;
        windfall::video::Crop crop;
        stream->format(f, crop);
        if (!session || f != format) {
            session.reset(); // gives its memory back first
            session = std::make_unique<DecodeSession>(engines, memory, 0, format = f);
            if (!session->open()) return error = "no session to decode with", false;
        }
        const vcn::CodedLayout &l = session->layout();
        std::vector<uint8_t> out(l.output);
        const uint64_t begin = bus.now_us();
        if (!session->decode(slices.data(), p, out.data())) return error = "picture " + std::to_string(frames) + ": " + session->problem(), false;
        us += bus.now_us() - begin;
        if (!session->problem().empty() && damaged++ < 4) note += "\n    picture " + std::to_string(frames) + ", " + std::to_string(p.bytes) + " bytes, " + std::to_string(p.references) + " references: " + session->problem();
        if (stream->cut()) flush(0);
        const size_t row = crop.width * l.sample;
        std::vector<uint8_t> &picture = waiting[stream->order()];
        picture.clear();
        for (uint32_t plane = 0; plane < 2; ++plane)
            for (uint32_t y = 0; y < crop.height >> plane; ++y) {
                const uint8_t *from = &out[size_t((plane ? vcn::align(f.height, 16) : 0) + (crop.y >> plane) + y) * l.pitch + crop.x * l.sample];
                picture.insert(picture.end(), from, from + row);
            }
        ++frames, flush(16);
        return true;
    }
};

struct Case { const char *name; uint32_t hevc, width, height, preset, bitrate, frames; };
constexpr Case kCases[] = {
    {"720p-fast.h264", 0, 1280, 720, 0, 0, 20},          {"720p-fast.hevc", 1, 1280, 720, 0, 0, 20},
    {"1080p-good.h264", 0, 1920, 1080, 2, 20000000, 30}, {"1080p-good.hevc", 1, 1920, 1080, 2, 20000000, 30},
    {"odd-size.h264", 0, 1366, 766, 2, 0, 5},            {"odd-size.hevc", 1, 1366, 766, 2, 0, 5},
    {"2160p-fast.h264", 0, 3840, 2160, 0, 60000000, 10}, {"2160p-good.hevc", 1, 3840, 2160, 2, 60000000, 10},
};

std::string round_trip(const Case &k, Bus &bus, VideoEngines &engines, const VideoMemory &memory, const std::string &out) {
    vcn::Format f;
    f.hevc = k.hevc, f.width = k.width, f.height = k.height, f.fpsNum = 60, f.fpsDen = 1, f.timing = 1, f.keyInterval = 15;
    f.preset = k.preset, f.profile = 100, f.bitrate = k.bitrate, f.peak = k.bitrate / 2 * 3, f.qp = 22;
    if (!vcn::usable(f)) return "not a usable format";
    std::vector<uint8_t> stream = video::parameter_sets(f);
    uint64_t us = 0;
    {
        EncodeSession e(engines, memory, 0, f);
        if (!e.open()) return "no session to encode with";
        const vcn::Layout &l = e.layout();
        std::vector<uint8_t> picture(l.input), coded(l.bitstream);
        for (uint32_t n = 0; n < k.frames; ++n) {
            const auto p = windfall::video::pattern(f.width, f.height, n);
            for (uint32_t y = 0; y < f.height * 3 / 2; ++y)
                memcpy(&picture[size_t(y < f.height ? y : l.height + y - f.height) * l.pitch], &p[size_t(y) * f.width], f.width);
            bool key = false;
            const uint64_t begin = bus.now_us();
            const uint32_t bytes = e.encode(picture.data(), false, coded.data(), key);
            us += bus.now_us() - begin;
            if (!bytes) return "picture " + std::to_string(n) + ": " + e.problem();
            stream.insert(stream.end(), coded.data(), coded.data() + bytes);
        }
    }
    if (!out.empty())
        if (FILE *file = fopen((out + "/" + k.name).c_str(), "wb")) fwrite(stream.data(), 1, stream.size(), file), fclose(file);
    double worst = 99;
    uint32_t shown = 0;
    Decoding d{.bus = bus, .engines = engines, .memory = memory, .hevc = k.hevc != 0, .show = [&](const std::vector<uint8_t> &p) { worst = std::min(worst, windfall::video::psnr(p, windfall::video::pattern(f.width, f.height, shown++))); }};
    for (const auto &units : windfall::video::pictures(stream, d.hevc))
        if (!d.add(units)) return "decoding, " + d.error;
    d.flush(0);
    char text[1400];
    snprintf(text, sizeof text, "%u pictures, %zu KiB, %.2f ms each to encode, %.2f ms to decode, at worst %.1f dB%s", shown, stream.size() >> 10,
             double(us) / k.frames / 1e3, double(d.us) / std::max(d.frames, 1u) / 1e3, worst, d.note.c_str());
    printf("%s: %s\n", k.name, text), fflush(stdout);
    if (shown != k.frames) return "pictures are missing";
    return worst < 30 ? "the pictures are wrong" : "";
}

std::string decode_file(const std::string &name, Bus &bus, VideoEngines &engines, const VideoMemory &memory) {
    FILE *in = fopen(name.c_str(), "rb");
    if (!in) return strerror(errno);
    std::vector<uint8_t> data, part(1 << 20);
    for (size_t n; (n = fread(part.data(), 1, part.size(), in)) > 0;) data.insert(data.end(), part.data(), part.data() + n);
    fclose(in);
    FILE *out = fopen((name + ".yuv").c_str(), "wb");
    if (!out) return strerror(errno);
    bool written = true;
    Decoding d{.bus = bus, .engines = engines, .memory = memory, .hevc = !name.ends_with("264"), .show = [&](const std::vector<uint8_t> &p) { written &= fwrite(p.data(), 1, p.size(), out) == p.size(); }};
    for (const auto &units : windfall::video::pictures(data, d.hevc))
        if (!d.add(units)) break;
    d.flush(0);
    written &= !fclose(out);
    printf("%s: %u pictures, %u skipped, %u damaged, %.2f ms each (%.2f to decode, %.2f to copy)%s\n", name.c_str(), d.frames, d.skipped, d.damaged, double(d.us) / std::max(d.frames, 1u) / 1e3,
           d.session ? double(d.session->card_us() - d.session->copy_us()) / std::max(d.frames, 1u) / 1e3 : 0, d.session ? double(d.session->copy_us()) / std::max(d.frames, 1u) / 1e3 : 0,
           d.note.c_str());
    fflush(stdout);
    return !d.error.empty() ? d.error : !written ? "can't write" : d.damaged ? "damaged pictures" : "";
}

} // namespace

VideoArena::VideoArena(uint64_t hostAddress, uint8_t *hostCpu, uint64_t hostBytes, uint64_t vramAddress, uint64_t vramBytes) {
    allocate = [=, this](uint64_t bytes, bool host, Piece &p) {
        const std::lock_guard lock(mutex_);
        uint64_t &taken = host ? hostTaken_ : vramTaken_;
        bytes = (bytes + 0xffff) & ~0xffffull;
        if (bytes > (host ? hostBytes : vramBytes) - taken) return printf("%llu MiB of %s memory are too much\n", (unsigned long long)bytes >> 20, host ? "host" : "card"), false;
        p = {(host ? hostAddress : vramAddress) + taken, host ? hostCpu + taken : nullptr, 0};
        taken += bytes, ++pieces_;
        return true;
    };
    release = [this](const Piece &) {
        const std::lock_guard lock(mutex_);
        if (!--pieces_) hostTaken_ = vramTaken_ = 0;
    };
}

uint32_t test_video(Bus &bus, Compute &c, VideoEngines &engines, const VideoMemory &memory, const std::string &out,
                    const std::vector<std::string> &files, const std::function<bool()> &stop) {
    if (!engines.decoders() || !engines.encoders()) return printf("the card has no video engines, or no copy engine for them\n"), 1;
    engines.probe(c);
    if (!engines.works()) printf("not every kind of engine works\n"), fflush(stdout);
    uint32_t bad = !engines.works();
    const auto run = [&](const std::string &name, const auto &test) {
        if (stop()) return;
        const size_t before = engines.check(c);
        const std::string error = test();
        if (!error.empty()) printf("%s: FAILED: %s\n", name.c_str(), error.c_str()), fflush(stdout), ++bad;
        c.watch(error.empty() ? 0 : 200000); // what the firmware has to say about it
        if (const size_t n = engines.check(c); n != before) printf("%zu channels are off the card now\n", n), fflush(stdout), bad += error.empty();
    };
    bool own = false;
    for (const std::string &name : files) { // encode:HEVC,WIDTH,HEIGHT,PRESET,BITRATE,PICTURES is one test of the encoder instead of the usual ones
        Case k{name.c_str(), 0, 0, 0, 0, 0, 0};
        if (sscanf(name.c_str(), "encode:%u,%u,%u,%u,%u,%u", &k.hevc, &k.width, &k.height, &k.preset, &k.bitrate, &k.frames) == 6 && k.frames)
            own = true, run(name, [&] { return round_trip(k, bus, engines, memory, ""); });
        else run(name, [&] { return decode_file(name, bus, engines, memory); });
    }
    if (own) return bad;
    for (const Case &k : kCases) run(k.name, [&] { return round_trip(k, bus, engines, memory, out); });
    return bad;
}

} // namespace windfall::nvidia
