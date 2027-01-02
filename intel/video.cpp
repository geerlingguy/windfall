// SPDX-License-Identifier: MIT
#include "video.hpp"
#include "../video/test_pattern.hpp"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <map>

namespace windfall::intel {
namespace {
constexpr uint32_t kMocs = 3; // not cached

void write(Bus &bus, uint64_t vram, const void *data, size_t bytes) {
    const auto *from = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t w = 0;
        memcpy(&w, from + i, std::min<size_t>(4, bytes - i));
        bus.set_vram32(vram + i, w);
    }
}
void read(Bus &bus, uint64_t vram, uint8_t *to, size_t bytes) {
    for (size_t i = 0; i < bytes; i += 4) {
        const uint32_t w = bus.vram32(vram + i);
        memcpy(to + i, &w, std::min<size_t>(4, bytes - i));
    }
}
} // namespace

VideoEngines::VideoEngines(Guc &part, Guc &graphics, uint32_t copies, uint64_t vram, uint64_t bytes)
    : bus_(graphics.bus()), part_(part), space_(part), copier_(graphics, copies, vram, bytes) {
    space_.map(address(vram), vram, bytes);
    uint32_t id = 0;
    for (const auto &e : part.engines())
        if (e.kind == 1) {
            engines_.push_back(std::make_unique<Engine>());
            engines_.back()->queue = std::make_unique<Queue>(part, e, ++id, space_);
        }
}

bool VideoEngines::run(uint32_t which, uint64_t commands, std::string &problem) {
    Engine *e = nullptr;
    for (size_t i = 0; i < engines_.size() && !e; i++) // a session's state is in memory, so any will do
        if (Engine &x = *engines_[(which + i) % engines_.size()]; !x.lost) e = &x;
    if (!e) return problem = "no video engine is left", false;
    const std::lock_guard lock(e->mutex);
    const uint64_t begin = bus_.now_us();
    try {
        {
            const std::lock_guard guard(partMutex_);
            e->queue->submit(address(commands));
        }
        const auto done = [&] {
            const std::lock_guard guard(partMutex_);
            return e->queue->done();
        };
        while (!done()) {
            if (bus_.now_us() - begin > kTimeout) {
                const std::lock_guard guard(partMutex_);
                fail("%s doesn't end: %s", e->queue->engine().name, part_.describe(e->queue->engine()).c_str());
            }
            bus_.delay_us(50);
        }
    } catch (const Error &error) { // the GuC may have said it about another one. That one finds out by itself
        e->lost = true;
        return problem = error.what(), false;
    }
    busy_ += bus_.now_us() - begin;
    return true;
}

bool VideoEngines::copied(std::string &problem, const std::function<void()> &what) {
    const std::lock_guard lock(copyMutex_);
    const uint64_t begin = bus_.now_us();
    try {
        if (!copier_.done()) return problem = "an earlier copy doesn't end", false;
        what();
        copier_.start();
        while (!copier_.done()) {
            if (bus_.now_us() - begin > kTimeout) return problem = "the copy engine doesn't answer", false;
            bus_.delay_us(50);
        }
    } catch (const Error &error) {
        return problem = error.what(), false;
    }
    busy_ += bus_.now_us() - begin;
    return true;
}
bool VideoEngines::copy(const Surface &from, const Rows &to, uint32_t width, uint32_t height, std::string &problem) {
    return copied(problem, [&] {
        const uint64_t bytes = uint64_t(to.pitch) * to.rows / 2 * 3, out = to.host ? copier_.host(displays::Copier::Host::Target, to.address, bytes) : copier_.vram(to.address);
        if (!out) fail("the picture is too large to copy");
        const uint32_t row = (width + 3) & ~3u;
        copier_.rows(copier_.vram(from.vram), from.pitch, out, to.pitch, row, height, Copier::Tiled::From);
        copier_.rows(copier_.vram(from.vram + uint64_t(from.pitch) * from.rows), from.pitch, out + uint64_t(to.pitch) * to.rows, to.pitch, row, height / 2, Copier::Tiled::From);
    });
}
bool VideoEngines::copy(const Rows &from, const Surface &to, uint32_t width, uint32_t height, std::string &problem) {
    return copied(problem, [&] {
        const uint64_t bytes = uint64_t(from.pitch) * from.rows / 2 * 3, in = from.host ? copier_.host(displays::Copier::Host::Target, from.address, bytes) : copier_.vram(from.address);
        if (!in) fail("the picture is too large to copy");
        const uint32_t row = (width + 3) & ~3u;
        copier_.rows(in, from.pitch, copier_.vram(to.vram), to.pitch, row, height, Copier::Tiled::To);
        copier_.rows(in + uint64_t(from.pitch) * from.rows, from.pitch, copier_.vram(to.vram + uint64_t(to.pitch) * to.rows), to.pitch, row, height / 2, Copier::Tiled::To);
    });
}
bool VideoEngines::copy_bytes(uint64_t vram, uint64_t to, bool host, uint32_t bytes, std::string &problem) {
    constexpr uint32_t kRow = 4096;
    const uint32_t count = (bytes + kRow - 1) / kRow;
    return copied(problem, [&] {
        const uint64_t out = host ? copier_.host(displays::Copier::Host::Target, to, uint64_t(count) * kRow) : copier_.vram(to);
        if (!out) fail("the slices are too large to copy");
        copier_.rows(copier_.vram(vram), kRow, out, kRow, kRow, count);
    });
}

// ---- decoding ----

DecodeSession::DecodeSession(VideoEngines &engines, const VideoMemory &memory, uint32_t which, const vcn::CodedFormat &f)
    : engines_(engines), memory_(memory), which_(which), f_(f), decoder_(f, kMocs), out_(f), sessionAt_(vcn::align(uint32_t(slicesAt_) + out_.bitstream + 0x1000, 0x10000)) {}
DecodeSession::~DecodeSession() {
    for (const auto &p : {vram_, host_})
        if (p.address) memory_.release(p);
}
bool DecodeSession::open() {
    return engines_.decoders() && memory_.allocate(sessionAt_ + decoder_.layout().total, false, vram_) && memory_.allocate(out_.output, true, host_);
}

bool DecodeSession::decode(const uint8_t *slices, const vcn::Picture &p, uint8_t *out) {
    problem_.clear();
    Bus &bus = engines_.bus();
    if (!p.bytes || p.bytes > out_.bitstream) return problem_ = "no slices", false;
    const uint64_t base = vram_.address;
    VideoCommands c{decoder_.frame({engines_.address(base + sessionAt_), engines_.address(base + slicesAt_)}, p, slices)};
    if (c.words.empty()) return problem_ = "the picture doesn't fit the stream", false;
    // What the engine found, from its registers (mhw_mmio_xe2_lpm_base.h, mhw_vdbox_hcp_impl.h)
    const uint64_t status = engines_.address(base + kStatus);
    const uint32_t registers[2] = {f_.hevc ? 0x2800u : 0x800u, f_.hevc ? 0x2804u : 0x868u};
    for (uint32_t i = 0; i < 2; i++) // MI_STORE_REGISTER_MEM, of this engine's
        c.raw({0x24u << 23 | 1 << 19 | 2, registers[i], uint32_t(status) + i * 4, uint32_t(status >> 32)});
    c.raw({0xau << 23, 0}); // MI_BATCH_BUFFER_END
    if (c.words.size() * 4 > kCommandBytes) return problem_ = "too many slices", false;
    write(bus, base + slicesAt_, slices, p.bytes);
    for (uint32_t i = 0; i < 64; i++) bus.set_vram32(base + slicesAt_ + ((p.bytes + 3) & ~3u) + i * 4, 0);
    for (const uint32_t at : {0, 4}) bus.set_vram32(base + kStatus + at, ~0u);
    write(bus, base + kCommands, c.words.data(), c.words.size() * 4);
    bus.vram32(base + kCommands); // all of it has arrived

    const uint64_t begin = bus.now_us();
    if (!engines_.run(which_, base + kCommands, problem_)) return false;
    const uint64_t decoded = bus.now_us();
    const DecodeLayout &l = decoder_.layout();
    const uint32_t width = f_.width * out_.sample, rows = vcn::align(f_.height, 16);
    if (!engines_.copy({base + sessionAt_ + l.surfaces + uint64_t(p.slot) * l.surface, l.pitch, l.rows}, {host_.address, out_.pitch, rows, host_.cpu != nullptr}, width, f_.height, problem_)) return false;
    const uint64_t end = bus.now_us();
    card_ += end - begin, copy_ += end - decoded;

    if (host_.cpu) memcpy(out, host_.cpu, out_.output);
    else
        for (uint32_t plane = 0; plane < 2; plane++)
            for (uint32_t y = 0; y < f_.height >> plane; y++) {
                const uint64_t at = uint64_t(plane * rows + y) * out_.pitch;
                read(bus, host_.address + at, out + at, width);
            }
    const uint32_t found[2] = {bus.vram32(base + kStatus), bus.vram32(base + kStatus + 4)};
    if (f_.hevc && found[0] >> 18) { // the blocks in error
        char text[100];
        snprintf(text, sizeof text, "the decoder found errors: 0x%x, 0x%x", found[0], found[1]);
        problem_ = text; // the engine hides them as well as it can
    }
    if (getenv("WINDFALL_VIDEO_STATUS")) printf("  slot %u: %zu words, status 0x%x, 0x%x, %" PRIu64 " us, copied in %" PRIu64 "\n", p.slot, c.words.size(), found[0], found[1], decoded - begin, end - decoded);
    return true;
}

// ---- encoding ----

EncodeSession::EncodeSession(VideoEngines &engines, const VideoMemory &memory, uint32_t which, const vcn::Format &f)
    : engines_(engines), memory_(memory), which_(which), f_(f), in_(f), encoder_(f.hevc ? std::unique_ptr<const Encode>(new EncodeHevc(f, in_.bitstream, kMocs)) : std::unique_ptr<const Encode>(new EncodeAvc(f, in_.bitstream, kMocs))), rate_(f) {}
EncodeSession::~EncodeSession() {
    for (const auto &p : {vram_, host_})
        if (p.address) memory_.release(p);
}
bool EncodeSession::open() {
    return usable(f_) && engines_.decoders() && memory_.allocate(kSession + encoder_->layout().total, false, vram_) &&
           memory_.allocate(host_at(kInputs) + in_.bitstream + 4096, true, host_);
}

void EncodeSession::prepare(uint32_t input, const uint8_t *picture) {
    const uint64_t begin = engines_.bus().now_us();
    const EncodeLayout &l = encoder_->layout();
    if (host_.cpu) memcpy(host_.cpu + host_at(input), picture, in_.input), std::atomic_thread_fence(std::memory_order_seq_cst);
    else write(engines_.bus(), host_.address + host_at(input), picture, in_.input), engines_.bus().vram32(host_.address + host_at(input));
    unprepared_[input].clear();
    engines_.copy({host_.address + host_at(input), in_.pitch, in_.height, host_.cpu != nullptr}, {vram_.address + kSession + l.input[input], l.pitch, l.rows}, in_.width, in_.height, unprepared_[input]);
    card_ += engines_.bus().now_us() - begin;
}

uint32_t EncodeSession::encode_input(uint32_t input, bool key, uint8_t *out, bool &isKey) {
    problem_ = unprepared_[input];
    if (!problem_.empty()) return 0;
    Bus &bus = engines_.bus();
    const uint64_t base = vram_.address, begin = bus.now_us(), status = engines_.address(base + kStatus), stream = base + kSession + encoder_->layout().bitstream;
    if (!keys_ || key || (f_.keyInterval && frame_ >= f_.keyInterval)) frame_ = 0;
    isKey = frame_ == 0;
    uint32_t bytes = 0, qp = rate_.qp(isKey);
    for (uint32_t attempt = 0;; attempt++) {
        VideoCommands c{encoder_->commands(engines_.address(base + kSession), {frame_, keys_, turn_, input, qp})};
        for (uint32_t i = 0; i < 2; i++) // MI_STORE_REGISTER_MEM, of this engine's: the size, and what it says of the picture
            c.raw({0x24u << 23 | 1 << 19 | 2, i ? encoder_->kStatus : encoder_->kBytes, uint32_t(status) + i * 4, uint32_t(status >> 32)});
        c.raw({0xau << 23, 0});
        if (c.words.size() * 4 > kCommandBytes) return problem_ = "too many commands", 0;
        for (const uint32_t at : {0, 4}) bus.set_vram32(base + kStatus + at, ~0u);
        write(bus, base + kCommands, c.words.data(), c.words.size() * 4);
        bus.vram32(base + kCommands); // all of it has arrived
        const uint64_t ready = bus.now_us();
        if (!engines_.run(which_, base + kCommands, problem_)) return 0;
        const uint64_t ran = bus.now_us() - ready;
        bytes = bus.vram32(base + kStatus);
        if (getenv("WINDFALL_VIDEO_STATUS")) printf("  %s %u: quantizer %u, %u bytes, status 0x%x, %" PRIu64 " us at %u MHz\n", isKey ? "key frame" : "picture", frame_, qp, bytes, bus.vram32(base + kStatus + 4), ran, engines_.clock());
        if (bytes < 8 || bytes > in_.bitstream) {
            char text[80];
            snprintf(text, sizeof text, "the encoder says it wrote %u bytes", bytes);
            return problem_ = text, keys_ = 0;
        }
        if (attempt || !rate_.too_large(isKey, qp, bytes * 8ull)) break;
        rate_.learn(isKey, qp, bytes * 8ull);
        qp = std::min(std::max(qp + 2, rate_.qp(isKey)), RateControl::kMost);
    }
    if (!engines_.copy_bytes(stream, host_.address + host_at(kInputs), host_.cpu != nullptr, bytes, problem_)) return keys_ = 0;
    if (host_.cpu) memcpy(out, host_.cpu + host_at(kInputs), bytes);
    else read(bus, host_.address + host_at(kInputs), out, bytes);
    if (out[0] || out[1] || out[2] + 256u * out[3] != 256) return problem_ = "what the encoder wrote doesn't start a slice", keys_ = 0;
    rate_.sent(isKey, qp, bytes * 8ull);
    keys_ += isKey, frame_++, turn_ ^= 1;
    card_ += bus.now_us() - begin;
    return bytes;
}

// ---- tests ----
namespace {

struct Decoding {
    VideoEngines &engines;
    const VideoMemory &memory;
    const bool hevc;
    const std::function<void(const std::vector<uint8_t> &)> show; // each, cropped, in the order of showing: NV12, or P010
    uint32_t frames = 0, skipped = 0, damaged = 0;
    uint64_t card = 0, copy = 0;
    std::string error{};

    void all(const std::vector<uint8_t> &data) {
        std::unique_ptr<video::Stream> stream;
        if (hevc) stream = std::make_unique<video::HevcStream>();
        else stream = std::make_unique<video::AvcStream>();
        std::unique_ptr<DecodeSession> session;
        vcn::CodedFormat format{};
        std::map<int32_t, std::vector<uint8_t>> waiting; // for those that come before them
        const auto flush = [&](size_t keep) { for (; waiting.size() > keep; waiting.erase(waiting.begin())) show(waiting.begin()->second); };
        const auto times = [&] { if (session) card += session->card_us(), copy += session->copy_us(); };
        for (const auto &units : video::pictures(data, hevc)) {
            vcn::Picture p;
            std::vector<uint8_t> slices;
            const auto result = stream->picture(units, p, slices);
            if (result == video::Stream::UNSUPPORTED) error = "a kind of stream that the card doesn't decode";
            if (!error.empty()) break;
            if (result != video::Stream::READY) { skipped++; continue; }
            vcn::CodedFormat f;
            video::Crop crop;
            stream->format(f, crop);
            if (!session || f != format) {
                times(), session.reset(); // gives its memory back first
                session = std::make_unique<DecodeSession>(engines, memory, frames, format = f);
                if (!session->open()) { error = "no memory to decode with"; break; }
            }
            const vcn::CodedLayout &l = session->layout();
            std::vector<uint8_t> out(l.output);
            if (!session->decode(slices.data(), p, out.data())) { error = "picture " + std::to_string(frames) + ": " + session->problem(); break; }
            if (!session->problem().empty() && damaged++ < 4) printf("  picture %u: %s\n", frames, session->problem().c_str());
            if (stream->cut()) flush(0);
            std::vector<uint8_t> &picture = waiting[stream->order()];
            picture.clear();
            for (uint32_t plane = 0; plane < 2; plane++)
                for (uint32_t y = 0; y < crop.height >> plane; y++) {
                    const uint8_t *from = &out[size_t((plane ? vcn::align(f.height, 16) : 0) + (crop.y >> plane) + y) * l.pitch + crop.x * l.sample];
                    picture.insert(picture.end(), from, from + crop.width * l.sample);
                }
            frames++, flush(16);
        }
        flush(0), times();
        if (error.empty() && damaged) error = "damaged pictures";
    }
};

struct Case { const char *name; uint32_t width, height, preset, bitrate, frames, profile; }; // no profile: HEVC
constexpr Case kCases[] = {
    {"small.h264", 320, 192, 1, 0, 12, 100},        {"baseline.h264", 320, 192, 0, 0, 12, 66},       {"odd.h264", 1366, 766, 2, 0, 12, 77},
    {"720p.h264", 1280, 720, 0, 8000000, 60, 100}, {"1080p.h264", 1920, 1080, 2, 12000000, 60, 100}, {"2160p.h264", 3840, 2160, 1, 40000000, 20, 100},
    {"small.hevc", 320, 192, 1, 0, 12, 0},          {"odd.hevc", 1366, 766, 2, 0, 12, 0},            {"720p.hevc", 1280, 720, 0, 6000000, 60, 0},
    {"1080p.hevc", 1920, 1080, 2, 8000000, 60, 0},  {"2160p.hevc", 3840, 2160, 1, 30000000, 20, 0},
};

std::string encode_test(const Case &k, VideoEngines &engines, const VideoMemory &memory, const std::string &out) {
    vcn::Format f;
    f.width = k.width, f.height = k.height, f.fpsNum = 60, f.fpsDen = 1, f.keyInterval = 30, f.preset = k.preset, f.bitrate = k.bitrate, f.qp = 22, f.hevc = !k.profile;
    if (k.profile) f.profile = k.profile;
    std::vector<uint8_t> stream = EncodeSession::parameter_sets(f);
    uint64_t us = 0;
    {
        EncodeSession e(engines, memory, 0, f);
        if (!e.open()) return "no session to encode with";
        const vcn::Layout &l = e.layout();
        std::vector<uint8_t> picture(l.input), coded(l.bitstream);
        for (uint32_t n = 0; n < k.frames; n++) {
            const auto p = video::pattern(f.width, f.height, n);
            for (uint32_t plane = 0; plane < 2; plane++)
                for (uint32_t y = 0; y < l.height >> plane; y++) { // what is cut off, below and on the right, repeats the edge
                    const uint8_t *const from = &p[size_t(plane * f.height + std::min(y, (f.height >> plane) - 1)) * f.width];
                    uint8_t *const to = &picture[size_t(plane * l.height + y) * l.pitch];
                    for (uint32_t x = 0; x < l.width; x++) to[x] = from[x < f.width ? x : f.width - 1 - plane + (x - f.width) % (plane + 1)];
                }
            bool key = false;
            e.prepare(n % 2, picture.data());
            const uint64_t begin = e.card_us();
            const uint32_t bytes = e.encode_input(n % 2, n == 7, coded.data(), key);
            us += e.card_us() - begin;
            if (!bytes) return "picture " + std::to_string(n) + ": " + e.problem();
            if (key != (!n || n == 7 || n == 37)) return "picture " + std::to_string(n) + " isn't of the kind that was asked for";
            stream.insert(stream.end(), coded.data(), coded.data() + bytes);
        }
    }
    if (!out.empty())
        if (FILE *file = fopen((out + "/" + k.name).c_str(), "wb")) fwrite(stream.data(), 1, stream.size(), file), fclose(file);
    double worst = 99;
    uint32_t shown = 0;
    Decoding d{engines, memory, !k.profile, [&](const std::vector<uint8_t> &p) { worst = std::min(worst, video::psnr(p, video::pattern(f.width, f.height, shown++))); }};
    d.all(stream);
    if (!d.error.empty()) return "decoding, " + d.error;
    const double rate = double(stream.size()) * 8 * 60 / k.frames;
    printf("%s: %u pictures, %.2f ms each to encode, %.1f Mbit/s, at worst %.1f dB\n", k.name, shown, double(us) / 1e3 / k.frames, rate / 1e6, worst), fflush(stdout);
    if (shown != k.frames) return "pictures are missing";
    if (k.bitrate && rate > 1.3 * k.bitrate) return "more than " + std::to_string(k.bitrate / 1000) + " kbit/s";
    return worst < 30 ? "the pictures are wrong" : "";
}

} // namespace

uint32_t encode_tests(VideoEngines &engines, const VideoMemory &memory, const std::string &out) {
    uint32_t bad = 0;
    for (const Case &k : kCases)
        if (const std::string error = encode_test(k, engines, memory, out); !error.empty()) printf("%s: FAILED: %s\n", k.name, error.c_str()), fflush(stdout), bad++;
    return bad;
}

uint32_t decode_files(VideoEngines &engines, const VideoMemory &memory, const std::vector<std::string> &files) {
    uint32_t bad = 0;
    for (const std::string &name : files) {
        std::vector<uint8_t> data, part(1 << 20);
        FILE *in = fopen(name.c_str(), "rb"), *to = in ? fopen((name + ".yuv").c_str(), "wb") : nullptr;
        if (!to) {
            printf("%s: %s\n", name.c_str(), strerror(errno)), bad++;
            if (in) fclose(in);
            continue;
        }
        for (size_t n; (n = fread(part.data(), 1, part.size(), in)) > 0;) data.insert(data.end(), part.data(), part.data() + n);
        fclose(in);
        bool written = true;
        Decoding d{engines, memory, !name.ends_with("264"), [&](const std::vector<uint8_t> &p) { written &= fwrite(p.data(), 1, p.size(), to) == p.size(); }};
        d.all(data);
        written &= !fclose(to);
        if (d.error.empty() && !written) d.error = "can't write";
        printf("%s: %u pictures, %u skipped, %u damaged, %.2f ms each on the card, %.2f of them to copy%s%s\n", name.c_str(), d.frames, d.skipped, d.damaged, double(d.card) / 1e3 / std::max(d.frames, 1u),
               double(d.copy) / 1e3 / std::max(d.frames, 1u), d.error.empty() ? "" : ". FAILED: ", d.error.c_str());
        fflush(stdout);
        bad += !d.error.empty();
    }
    return bad;
}

} // namespace windfall::intel
