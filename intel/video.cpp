// SPDX-License-Identifier: MIT
#include "video.hpp"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <map>

namespace windfall::intel {
namespace {
constexpr uint32_t kMocs = 3; // not cached
}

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

bool VideoEngines::copy(const Surface &from, const Rows &to, uint32_t width, uint32_t height, std::string &problem) {
    const std::lock_guard lock(copyMutex_);
    const uint64_t begin = bus_.now_us();
    try {
        if (!copier_.done()) return problem = "an earlier copy doesn't end", false;
        const uint64_t bytes = uint64_t(to.pitch) * to.rows / 2 * 3;
        const uint64_t out = to.host ? copier_.host(displays::Copier::Host::Target, to.address, bytes) : copier_.vram(to.address);
        if (!out) return problem = "the picture is too large to copy", false;
        width = (width + 3) & ~3u;
        copier_.rows(copier_.vram(from.vram), from.pitch, out, to.pitch, width, height, true);
        copier_.rows(copier_.vram(from.vram + uint64_t(from.pitch) * from.rows), from.pitch, out + uint64_t(to.pitch) * to.rows, to.pitch, width, height / 2, true);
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

void DecodeSession::write(uint64_t at, const void *data, size_t bytes) {
    const auto *from = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < bytes; i += 4) {
        uint32_t w = 0;
        memcpy(&w, from + i, std::min<size_t>(4, bytes - i));
        engines_.bus().set_vram32(vram_.address + at + i, w);
    }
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
    write(slicesAt_, slices, p.bytes);
    for (uint32_t i = 0; i < 64; i++) bus.set_vram32(base + slicesAt_ + ((p.bytes + 3) & ~3u) + i * 4, 0);
    for (const uint32_t at : {0, 4}) bus.set_vram32(base + kStatus + at, ~0u);
    write(kCommands, c.words.data(), c.words.size() * 4);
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
            for (uint32_t y = 0; y < f_.height >> plane; y++)
                for (uint32_t x = 0; x < width; x += 4) {
                    const uint64_t at = uint64_t(plane * rows + y) * out_.pitch + x;
                    const uint32_t w = bus.vram32(host_.address + at);
                    memcpy(out + at, &w, 4);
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
        const bool hevc = !name.ends_with("264");
        std::unique_ptr<video::Stream> stream;
        if (hevc) stream = std::make_unique<video::HevcStream>();
        else stream = std::make_unique<video::AvcStream>();
        std::unique_ptr<DecodeSession> session;
        vcn::CodedFormat format{};
        std::map<int32_t, std::vector<uint8_t>> waiting; // for those that come before them
        bool written = true;
        uint32_t frames = 0, skipped = 0, damaged = 0;
        uint64_t card = 0, copy = 0;
        std::string error;
        const auto flush = [&](size_t keep) {
            for (; waiting.size() > keep; waiting.erase(waiting.begin())) written &= fwrite(waiting.begin()->second.data(), 1, waiting.begin()->second.size(), to) == waiting.begin()->second.size();
        };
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
        written &= !fclose(to);
        if (error.empty() && !written) error = "can't write";
        if (error.empty() && damaged) error = "damaged pictures";
        printf("%s: %u pictures, %u skipped, %u damaged, %.2f ms each on the card, %.2f of them to copy%s%s\n", name.c_str(), frames, skipped, damaged, double(card) / 1e3 / std::max(frames, 1u),
               double(copy) / 1e3 / std::max(frames, 1u), error.empty() ? "" : ". FAILED: ", error.c_str());
        fflush(stdout);
        bad += !error.empty();
    }
    return bad;
}

} // namespace windfall::intel
