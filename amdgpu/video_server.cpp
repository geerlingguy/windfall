// SPDX-License-Identifier: MIT
#include "video_server.hpp"
#include "../video/client.hpp"
#include "polaris_codec.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <deque>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <string>
#include <string_view>
#include <thread>

namespace {

using namespace windfall;
using amdgpu::VideoWork;
using Clock = std::chrono::steady_clock;

int g_wake[2] = {-1, -1}; // signals and streams that end wake serve_video
void wake(char why) { (void)!write(g_wake[1], &why, 1); }

int listen_at(const char *path) {
    sockaddr_un a;
    const int fd = video::address_of(path, a) ? socket(AF_UNIX, SOCK_STREAM, 0) : -1;
    unlink(path);
    if (fd >= 0 && !bind(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a) && !chmod(path, 0666) && !listen(fd, 16)) return fd;
    perror(path);
    if (fd >= 0) close(fd);
    return -1;
}
struct Door { std::string path; int fd; };
std::mutex g_doorMutex;
std::vector<Door> g_doors; // the first is the service's own
bool open_door(const std::string &path) {
    const std::lock_guard lock(g_doorMutex);
    for (const Door &d : g_doors)
        if (d.path == path) {
            const int fd = video::connect_to(path.c_str()); // still there?
            if (fd >= 0) return close(fd), true;
        }
    const int fd = g_doors.size() < 32 ? listen_at(path.c_str()) : -1;
    if (fd >= 0) g_doors.push_back({path, fd});
    return fd >= 0;
}
bool same_user(int fd) {
#ifdef __APPLE__
    uid_t user;
    gid_t group;
    return !getpeereid(fd, &user, &group) && user == geteuid();
#else
    return fd >= 0; // the simulator
#endif
}

class Server {
    struct Stream;

public:
    explicit Server(const VideoHost &h) : host_(h) {}

    void stream(int fd) { // a thread for each
        video::Request q;
        Stream s;
        const bool asked = receive_all(fd, &q, sizeof q) && q.version == video::kVersion;
        char door[video::kDoorBytes];
        if (asked && q.what == video::DOOR && same_user(fd) && video::receive_all(fd, door, sizeof door)) {
            door[sizeof door - 1] = 0;
            video::Reply r;
            r.ok = std::string_view(door).ends_with(video::kDoor) && open_door(door); // it replaces a file of that name, and no other
            video::send_all(fd, &r, sizeof r);
            wake('d');
        }
        if (asked && q.what == video::OPEN_DECODER && vcn::usable(q.coded)) decode(fd, s, q.coded);
        if (asked && q.what == video::OPEN && vcn::usable(q.format)) {
            video::Reply r = open(s, q.format);
            if (r.ok)
                printf("Video: %s, %ux%u at %.2f fps, %u kbit/s\n", q.format.hevc ? "HEVC" : "H.264", q.format.width, q.format.height,
                       double(q.format.fpsNum) / q.format.fpsDen, q.format.bitrate / 1000), fflush(stdout);
            const std::vector<uint8_t> own = r.ok ? s.encoder->parameters() : std::vector<uint8_t>{};
            r.parameters = uint32_t(own.size());
            if (send_all(fd, &r, sizeof r) && r.ok && (!r.shared || video::send_file(fd, s.file)) &&
                (own.empty() || video::send_all(fd, own.data(), own.size())))
                encode_all(fd, s);
        }
        end(s);
        close(fd);
    }

    // This thread brings the pictures to the card, a second one has them encoded and answers: a program that asks for the next one early
    // keeps the block busy.
    void encode_all(int fd, Stream &s) {
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::pair<video::Request, bool>> jobs; // and whether the picture got there
        uint32_t onTheWay = 0;
        bool over = false, gone = false;
        const auto from = Clock::now();
        const auto since = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
        uint32_t frames = 0;
        uint64_t bytes = 0;
        double busy = 0, bringing = 0; // seconds
        std::thread encoder([&] {
            for (;;) {
                std::pair<video::Request, bool> job;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock, [&] { return over || !jobs.empty(); });
                    if (jobs.empty()) return;
                    job = jobs.front(), jobs.pop_front();
                }
                const auto began = Clock::now();
                const video::Reply r = job.second ? encode(s, job.first) : video::Reply{};
                busy += since(began), frames += r.ok, bytes += r.bytes;
                const bool sent = send_all(fd, &r, sizeof r);
                {
                    const std::lock_guard lock(mutex);
                    --onTheWay, gone |= !sent || !r.ok;
                }
                changed.notify_all();
                if (!r.ok) shutdown(fd, SHUT_RD); // the program gets the answers so far, and no more pictures come
            }
        });
        for (video::Request q; receive_all(fd, &q, sizeof q) && q.version == video::kVersion && q.what == video::ENCODE && q.slot < video::kSlots;) {
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return gone || onTheWay < video::kSlots; });
                if (gone) break;
                ++onTheWay;
            }
            const auto began = Clock::now();
            const bool there = !s.shared || bring(s, q.slot);
            bringing += since(began);
            {
                const std::lock_guard lock(mutex);
                jobs.push_back({q, there});
            }
            changed.notify_all();
        }
        {
            const std::lock_guard lock(mutex);
            over = true;
            if (gone) jobs.clear();
        }
        changed.notify_all();
        encoder.join();
        if (frames)
            printf("Video: %u frames in %.1f s, %.2f ms each to bring there and %.2f to encode, %llu KiB\n", frames, since(from),
                   bringing * 1000 / frames, busy * 1000 / frames, static_cast<unsigned long long>(bytes >> 10));
    }

    // The block without streams, for idleMs: off, and its RAM back, which on the Pi every program shares. Returns whether it hangs.
    bool rest() {
        const std::scoped_lock lock(inputMutex_, ramMutex_, mutex_);
        if (block_ && !stuck_ && !streams_ && Clock::now() - last_ >= std::chrono::milliseconds(host_.idleMs)) {
            block_.reset(), fflush(stdout);
            for (Pieces *pieces : {&ram_, &inputRam_}) {
                if (!host_.forget) break;
                for (const auto &m : *pieces) host_.forget(m);
                pieces->clear();
            }
        }
        return stuck_;
    }
    void stop() {
        const std::lock_guard lock(mutex_);
        block_.reset();
    }

private:
    using Pieces = std::vector<windfall::amdgpu::HostMemory>;
    struct Stream {
        std::unique_ptr<vcn::Encoder> encoder;
        std::unique_ptr<vcn::Decoder> decoder;
        std::vector<uint64_t> memory;
        uint64_t session = 0, references = 0, feedback = 0, context = 0, message = 0;
        video::Reply offsets;
        uint8_t *shared = nullptr; // decoded pictures for the program, which may only read them; with VideoHost::everything all buffers
        size_t sharedBytes = 0;
        uint64_t inputs[video::kSlots]{}; // with VideoHost::everything: the encoder's pictures in VRAM
        uint64_t room = 0; // for a coded picture, in ram_
        uint64_t coded = 0, shown = 0; // with VideoHost::back: the block's own coded and decoded picture in VRAM
        VideoWork work = VideoWork::Decode;
        int file = -1;
        bool begun = false;
    };

    vcn::Encoder::Buffers buffers(const Stream &s, uint32_t slot) const {
        const auto at = [&](uint64_t offset) { return block_->address(offset); };
        return {at(s.session), at(s.references), at(s.offsets.pictures[slot]), at(s.offsets.bitstream[slot]), at(s.feedback), 0};
    }
    bool run(const Stream &s, const std::vector<uint32_t> &ib) {
        if (stuck_ || !block_) return false;
        if (block_->run(ib, s.work)) return true;
        stuck_ = true, wake('h');
        return false;
    }
    volatile uint32_t &feedback(const Stream &s, unsigned i) const {
        return reinterpret_cast<volatile uint32_t *>(host_.vram + s.feedback)[i];
    }

    bool ready() { // with the lock
        if (stuck_ || streams_ >= 16) return false;
        if (!block_ && !(block_ = host_.start())) return printf("Video: the block does not start\n"), false;
        last_ = Clock::now();
        return true;
    }
    bool take(Stream &s, uint64_t bytes, bool high, uint64_t &offset) {
        if (!host_.allocate(bytes, high, offset)) return false;
        s.memory.push_back(offset);
        return host_.clear(offset, bytes);
    }

    video::Reply open(Stream &s, const vcn::Format &f) {
        const std::scoped_lock lock(inputMutex_, ramMutex_, mutex_);
        if (!ready()) return {};
        s.work = f.hevc ? VideoWork::EncodeHevc : VideoWork::EncodeH264;
        if (block_->generation() != 3) s.encoder = std::make_unique<vcn::Encoder>(f, block_->interface(), block_->generation());
        else if (!polaris::usable(f)) return printf("Video: %ux%u is larger than this card encodes\n", f.width, f.height), video::Reply{};
        else if (f.hevc) s.encoder = std::make_unique<polaris::HevcEncoder>(f);
        else s.encoder = std::make_unique<polaris::AvcEncoder>(f, ++handle_, host_.twoPipes);
        const vcn::Layout &l = s.encoder->layout();
        // Only the card uses the references, and there is little VRAM that the CPU reaches where everything else is in RAM
        bool ok = take(s, vcn::kSessionBytes, false, s.session) && take(s, l.references, host_.everything, s.references) &&
                  take(s, vcn::kFeedbackBytes, false, s.feedback);
        // The card gets a copy of each picture: HEVC's encoder reads it so often that it is 3 times slower with the original in RAM
        for (uint32_t i = 0; ok && host_.everything && i < video::kSlots; ++i) ok = take(s, l.input, true, s.inputs[i]);
        if (ok && host_.back) ok = take(s, l.bitstream, true, s.coded);
        if (host_.everything && !(ok && reach(inputRam_, l.input, kMostInput) && share(s, l.input, l.bitstream, 0, l.bitstream)))
            return printf("Video: no room for %ux%u\n", f.width, f.height), video::Reply{};
        for (uint32_t i = 0; ok && !host_.everything && i < video::kSlots; ++i)
            ok = take(s, l.input, false, s.offsets.pictures[i]) && take(s, l.bitstream, false, s.offsets.bitstream[i]);
        if (!ok) return printf("Video: not enough VRAM for %ux%u\n", f.width, f.height), video::Reply{};
        s.begun = run(s, s.encoder->begin(buffers(s, 0)));
        streams_ += s.begun;
        s.offsets.ok = s.begun;
        return s.offsets;
    }

    bool bring(Stream &s, uint32_t slot) { // a picture from the program's shared memory to VRAM
        const vcn::Layout &l = s.encoder->layout();
        uint8_t *const picture = s.shared + s.offsets.pictures[slot];
        fill_edges(picture, s.encoder->format(), l);
        const std::lock_guard lock(inputMutex_);
        store(inputRam_, 0, picture, l.input);
        return host_.copy(inputRam_, l.input, s.inputs[slot]) || (printf("Video: a picture did not get to the card\n"), false);
    }
    video::Reply encode(Stream &s, const video::Request &q) {
        std::unique_lock ram(ramMutex_, std::defer_lock);
        if (s.shared) ram.lock();
        std::unique_lock lock(mutex_);
        video::Reply r;
        if (stuck_ || !block_) return r;
        vcn::Encoder::Buffers b = buffers(s, q.slot);
        if (s.shared && !(b.bitstream = host_.back ? block_->address(s.coded) : block_->share(ram_))) return r;
        if (s.shared) b.input = block_->address(s.inputs[q.slot]);
        if (q.key) s.encoder->force_key();
        r.key = s.encoder->next_is_key();
        for (unsigned i = 0; i < 10; ++i) feedback(s, i) = 0;
        if (!run(s, s.encoder->frame(b))) return r;
        r.bytes = s.encoder->coded_bytes([&](unsigned i) -> uint32_t { return feedback(s, i); });
        r.ok = r.bytes && r.bytes <= s.encoder->layout().bitstream;
        if (!r.ok) printf("Video: the encoder made no picture (status 0x%x, %u bytes)\n", uint32_t(feedback(s, 1)), r.bytes), r.bytes = 0;
        lock.unlock();
        if (r.ok && host_.back && !host_.back(s.coded, (r.bytes + 3) & ~3u, ram_)) return printf("Video: a coded picture did not get back\n"), video::Reply{};
        if (r.ok && s.shared) fetch(s.shared + s.offsets.bitstream[q.slot], r.bytes);
        return r;
    }

    // A decoding stream from its OPEN_DECODER to its end
    void decode(int fd, Stream &s, const vcn::CodedFormat &f) {
        video::Reply r = open(s, f);
        const auto from = Clock::now();
        uint32_t frames = 0;
        double busy = 0;
        if (r.ok) printf("Video: decoding %s, %ux%u, %u bits, %u surfaces\n", f.hevc ? "HEVC" : "H.264", f.width, f.height, f.bits, f.slots);
        video::Request q;
        const auto picture = std::make_unique<vcn::Picture>();
        const auto answer = [&] {
            return send_all(fd, &r, sizeof r) && r.ok && (!r.shared || video::send_file(fd, s.file));
        };
        while (answer() && receive_all(fd, &q, sizeof q) && q.version == video::kVersion &&
               q.what == video::DECODE && q.slot < video::kSlots && video::receive_all(fd, picture.get(), sizeof *picture)) {
            const auto began = Clock::now();
            r = {};
            r.ok = decode(s, q.slot, *picture);
            busy += std::chrono::duration<double>(Clock::now() - began).count();
            frames += r.ok;
        }
        if (frames)
            printf("Video: %u frames in %.1f s, %.2f ms each to decode\n", frames,
                   std::chrono::duration<double>(Clock::now() - from).count(), busy * 1000 / frames);
    }
    vcn::Decoder::Buffers coded_buffers(const Stream &s, uint32_t slot) const {
        const auto at = [&](uint64_t offset) { return block_->address(offset); };
        if (host_.back) return {at(s.session), at(s.context), at(s.message), at(s.coded), at(s.shown), at(s.references)};
        const uint64_t ram = s.shared ? block_->share(ram_) : 0;
        return {at(s.session), at(s.context), at(s.message),
                s.offsets.shared == video::EVERYTHING ? ram + s.decoder->layout().output : at(s.offsets.bitstream[slot]),
                s.shared ? ram : at(s.offsets.pictures[slot]), at(s.references)};
    }
    void write(uint64_t offset, const std::vector<uint32_t> &dwords) const { // the block's start of a frame flushes it
        for (size_t i = 0; i < dwords.size(); ++i) reinterpret_cast<volatile uint32_t *>(host_.vram + offset)[i] = dwords[i];
    }
    // Room in RAM for a picture, on its way to the program's shared memory. Large contiguous pieces are hard to get once macOS
    // has run for a while.
    bool reach(Pieces &pieces, uint64_t bytes, uint64_t most) const {
        constexpr uint64_t kLargest = 4u << 20, kSmallest = 1u << 20;
        uint64_t have = 0;
        for (const auto &m : pieces) have += m.bytes;
        for (uint64_t piece = kLargest; have < bytes;) {
            windfall::amdgpu::HostMemory m;
            if (!host_.memory || have + piece > most || piece < kSmallest) return false;
            if (host_.memory(piece, m)) pieces.push_back(m), have += m.bytes;
            else piece /= 2;
        }
        return true;
    }
    // Calls piece(where, bytes) for each contiguous part of a range of that RAM
    template <class F> static void parts(const Pieces &pieces, size_t from, size_t bytes, F &&piece) {
        for (const auto &m : pieces) {
            if (from >= m.bytes) {
                from -= m.bytes;
                continue;
            }
            const size_t n = std::min<size_t>(bytes, m.bytes - from);
            if (n) piece(m.cpu + from, n);
            from = 0, bytes -= n;
        }
    }
    void fetch(uint8_t *to, size_t bytes, size_t from = 0) const {
        parts(ram_, from, bytes, [&](volatile uint8_t *at, size_t n) {
            windfall::amdgpu::discard_cache(at, n);
            memcpy(to, const_cast<const uint8_t *>(at), n), to += n;
        });
    }
    void store(const Pieces &pieces, size_t to, const uint8_t *from, size_t bytes) const {
        parts(pieces, to, bytes, [&](volatile uint8_t *at, size_t n) { 
            memcpy(const_cast<uint8_t *>(at), from, n), from += n;
            if (host_.back || host_.flush) windfall::amdgpu::discard_cache(at, n);
        });
        std::atomic_thread_fence(std::memory_order_seq_cst); // the block's start of a frame flushes it
    }
    // The encoder takes multiples of 16: the picture's last pixels again, and not what was there before
    static void fill_edges(uint8_t *picture, const vcn::Format &f, const vcn::Layout &l) {
        const auto plane = [&](uint8_t *at, uint32_t rows, uint32_t all, uint32_t sample) {
            const uint32_t end = vcn::align(f.width, 16);
            for (uint32_t y = 0; y < rows && f.width < end; ++y)
                for (uint32_t x = f.width; x < end; ++x) at[size_t(y) * l.pitch + x] = at[size_t(y) * l.pitch + x - sample];
            for (uint32_t y = rows; y < all; ++y) memcpy(at + size_t(y) * l.pitch, at + size_t(rows - 1) * l.pitch, end);
        };
        plane(picture, f.height, l.height, 1);
        plane(picture + size_t(l.height) * l.pitch, f.height / 2, l.height / 2, 2);
    }
    // Shared memory for a program's pictures, by way of that RAM. With VideoHost::everything also for the coded ones, of which
    // `least` bytes have to fit in the RAM behind `front`: a picture that the block writes there, or 0
    bool share(Stream &s, uint64_t picture, uint64_t bitstream, uint64_t front, uint64_t least) {
        s.room = std::min(bitstream, kMostRam - 4096 - std::min(front, kMostRam - 4096));
        if (s.room < least) return printf("Video: larger than this computer's way to the card takes\n"), false;
        if (!reach(ram_, std::max(front + s.room + 4096, host_.back ? picture : 0), kMostRam) || (!host_.back && !block_->share(ram_))) return printf("Video: decoded pictures stay in VRAM, which the CPU reads slowly\n"), false;
        const std::string name = "/windfall.video." + std::to_string(getpid());
        shm_unlink(name.c_str());
        const int own = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (own < 0) return perror("Video: shared memory"), false;
        const size_t bytes = (picture + bitstream) * video::kSlots;
        void *at = ftruncate(own, off_t(bytes)) ? MAP_FAILED : mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, own, 0);
        s.file = at == MAP_FAILED ? -1 : shm_open(name.c_str(), bitstream ? O_RDWR : O_RDONLY, 0);
        shm_unlink(name.c_str()), close(own);
        if (s.file < 0) {
            perror("Video: shared memory");
            if (at != MAP_FAILED) munmap(at, bytes);
            return false;
        }
        s.shared = static_cast<uint8_t *>(at), s.sharedBytes = bytes;
        for (uint32_t i = 0; i < video::kSlots; ++i) s.offsets.pictures[i] = i * picture;
        for (uint32_t i = 0; bitstream && i < video::kSlots; ++i) s.offsets.bitstream[i] = video::kSlots * picture + i * bitstream;
        s.offsets.shared = bitstream ? video::EVERYTHING : video::PICTURES;
        return true;
    }
    video::Reply open(Stream &s, const vcn::CodedFormat &f) {
        const std::scoped_lock lock(ramMutex_, mutex_);
        if (!ready()) return {};
        if (block_->generation() != 3) s.decoder = std::make_unique<vcn::Decoder>(f, ++handle_, block_->generation());
        else if (!polaris::usable(f)) return printf("Video: %ux%u is larger than this card decodes\n", f.width, f.height), video::Reply{};
        else s.decoder = std::make_unique<polaris::Decoder>(f, ++handle_);
        const vcn::CodedLayout &l = s.decoder->layout();
        bool ok = take(s, vcn::kSessionBytes, false, s.session) && take(s, vcn::kCodedMessageBytes, false, s.message) &&
                  take(s, l.context, true, s.context) && take(s, l.references, true, s.references);
        if (ok && host_.back) ok = take(s, l.bitstream, true, s.coded) && take(s, l.output, true, s.shown);
        const bool shared = ok && (host_.everything ? share(s, l.output, l.bitstream, host_.back ? 0 : l.output, std::min(l.bitstream, 4u << 20)) : share(s, l.output, 0, l.output, 0));
        if (host_.everything && !shared) return printf("Video: no room to decode %ux%u\n", f.width, f.height), video::Reply{};
        for (uint32_t i = 0; ok && !host_.everything && i < video::kSlots; ++i)
            ok = (shared || take(s, l.output, false, s.offsets.pictures[i])) && take(s, l.bitstream, false, s.offsets.bitstream[i]);
        if (!ok) return printf("Video: not enough VRAM to decode %ux%u\n", f.width, f.height), video::Reply{};
        std::vector<uint32_t> message;
        const auto ib = s.decoder->begin(coded_buffers(s, 0), message);
        write(s.message, message);
        s.offsets.ok = s.begun = run(s, ib);
        streams_ += s.begun;
        return s.offsets;
    }
    bool decode(Stream &s, uint32_t slot, const vcn::Picture &p) {
        std::unique_lock ram(ramMutex_, std::defer_lock);
        if (s.shared) ram.lock();
        if (s.offsets.shared == video::EVERYTHING) {
            if (p.bytes > s.room) return printf("Video: a coded picture is too large (%u bytes)\n", p.bytes), false;
            store(ram_, host_.back ? 0 : s.decoder->layout().output, s.shared + s.offsets.bitstream[slot], p.bytes);
            if (host_.back && !host_.copy(ram_, (p.bytes + 3) & ~3u, s.coded)) return printf("Video: a coded picture did not get to the card\n"), false;
        }
        std::unique_lock lock(mutex_);
        if (stuck_ || !block_) return false;
        std::vector<uint32_t> message;
        const auto ib = s.decoder->frame(coded_buffers(s, slot), p, message);
        if (ib.empty()) return false;
        write(s.message, message);
        if (!run(s, ib)) return false;
        lock.unlock();
        if (host_.back && !host_.back(s.shown, s.decoder->layout().output, ram_)) return printf("Video: a picture did not get back\n"), false;
        if (s.shared) fetch(s.shared + s.offsets.pictures[slot], s.decoder->layout().output);
        return true;
    }

    void end(Stream &s) {
        const std::lock_guard lock(mutex_);
        if (s.begun) --streams_;
        if (s.begun && s.encoder) run(s, s.encoder->end(buffers(s, 0)));
        if (s.begun && s.decoder && !stuck_) {
            std::vector<uint32_t> message;
            const auto ib = s.decoder->end(coded_buffers(s, 0), message);
            write(s.message, message);
            if (!ib.empty()) run(s, ib);
        }
        // A block that hangs may still write there: leave that to the end of the process
        for (const uint64_t at : s.memory)
            if (!stuck_) host_.release(at);
        if (s.shared) munmap(s.shared, s.sharedBytes);
        if (s.file >= 0) close(s.file);
        last_ = Clock::now();
        fflush(stdout);
    }

    static constexpr uint64_t kMostRam = 32u << 20; // as much as the block's page table has room for
    static constexpr uint64_t kMostInput = 64u << 20; // 8K
    const VideoHost &host_;
    std::mutex ramMutex_; // taken first: one decoded picture at a time, until it is copied. The block goes on with other work
    std::mutex mutex_;    // the block, and everything below
    std::unique_ptr<windfall::amdgpu::VideoBlock> block_;
    Pieces ram_; // with ramMutex_ too: what the block reaches
    std::mutex inputMutex_; // before both of those
    Pieces inputRam_;       // pictures on their way to the encoder, by host_.copy
    unsigned streams_ = 0;
    uint32_t handle_ = 0; // of the last decoding session
    bool stuck_ = false;
    Clock::time_point last_ = Clock::now();
};

} // namespace

int serve_video(const VideoHost &host, const char *path) {
    if (pipe(g_wake) || !open_door(path)) return 1;
    fcntl(g_wake[1], F_SETFL, O_NONBLOCK);
    signal(SIGPIPE, SIG_IGN);
    const auto quit = [](int) { wake('q'); };
    signal(SIGTERM, quit), signal(SIGINT, quit);
    Server server(host);
    struct Peer {
        int fd;
        std::atomic<bool> done{false};
        std::thread thread;
        explicit Peer(int f) : fd(f) {}
    };
    std::list<Peer> peers;
    int result = -1;
    while (result < 0) {
        std::vector<pollfd> p{{g_wake[0], POLLIN, 0}};
        {
            const std::lock_guard lock(g_doorMutex);
            for (const Door &d : g_doors) p.push_back({d.fd, POLLIN, 0});
        }
        const int n = poll(p.data(), nfds_t(p.size()), 500);
        if (n > 0 && p[0].revents) {
            char why = 0;
            if (read(g_wake[0], &why, 1) == 1 && why == 'q') result = 0;
        }
        for (size_t i = 1; n > 0 && i < p.size(); ++i) {
            if (!p[i].revents) continue;
            const int fd = accept(p[i].fd, nullptr, nullptr);
            if (fd >= 0) {
#ifdef SO_NOSIGPIPE
                const int on = 1;
                setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
                Peer &peer = peers.emplace_back(fd);
                peer.thread = std::thread([&server, &peer] { server.stream(peer.fd), peer.done = true; });
            }
        }
        peers.remove_if([](Peer &peer) { return peer.done && (peer.thread.join(), true); });
        if (server.rest() && result < 0) result = 1;
    }
    {
        const std::lock_guard lock(g_doorMutex);
        for (const Door &d : g_doors) unlink(d.path.c_str()), close(d.fd);
        g_doors.clear();
    }
    for (Peer &peer : peers) {
        if (!peer.done) shutdown(peer.fd, SHUT_RDWR);
        peer.thread.join();
    }
    server.stop();
    close(g_wake[0]), close(g_wake[1]);
    return result;
}
