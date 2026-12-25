// SPDX-License-Identifier: MIT
#include "video_server.hpp"
#include "../video/client.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <poll.h>
#include <sys/stat.h>
#include <thread>

namespace {

using namespace windfall;
using Clock = std::chrono::steady_clock;

int g_wake[2] = {-1, -1}; // signals and streams that end wake serve_video
void wake(char why) { (void)!write(g_wake[1], &why, 1); }

class Server {
public:
    explicit Server(const VideoHost &h) : host_(h) {}

    void stream(int fd) { // a thread for each
        video::Request q;
        Stream s;
        if (receive_all(fd, &q, sizeof q) && q.version == video::kVersion && q.what == video::OPEN && vcn::usable(q.format)) {
            video::Reply r = open(s, q.format);
            const auto from = Clock::now();
            uint32_t frames = 0;
            uint64_t bytes = 0;
            double busy = 0; // seconds in the encoder
            if (r.ok)
                printf("Video: %s, %ux%u at %.2f fps, %u kbit/s\n", q.format.hevc ? "HEVC" : "H.264", q.format.width, q.format.height,
                       double(q.format.fpsNum) / q.format.fpsDen, q.format.bitrate / 1000);
            while (send_all(fd, &r, sizeof r) && r.ok && receive_all(fd, &q, sizeof q) && q.version == video::kVersion &&
                   q.what == video::ENCODE && q.slot < video::kSlots) {
                const auto began = Clock::now();
                r = encode(s, q);
                busy += std::chrono::duration<double>(Clock::now() - began).count();
                frames += r.ok, bytes += r.bytes;
            }
            const double seconds = std::chrono::duration<double>(Clock::now() - from).count();
            if (frames) printf("Video: %u frames in %.1f s, %.2f ms each to encode, %llu KiB\n", frames, seconds, busy * 1000 / frames,
                               static_cast<unsigned long long>(bytes >> 10));
        }
        end(s);
        close(fd);
    }

    // The block without streams, for idleMs: off. Returns whether it hangs.
    bool rest() {
        const std::lock_guard lock(mutex_);
        if (block_ && !streams_ && Clock::now() - last_ >= std::chrono::milliseconds(host_.idleMs)) block_.reset(), fflush(stdout);
        return stuck_;
    }
    void stop() {
        const std::lock_guard lock(mutex_);
        block_.reset();
    }

private:
    struct Stream {
        std::unique_ptr<vcn::Encoder> encoder;
        std::vector<uint64_t> memory;
        uint64_t session = 0, references = 0, feedback = 0;
        video::Reply offsets;
        bool begun = false;
    };

    vcn::Encoder::Buffers buffers(const Stream &s, uint32_t slot) const {
        const auto at = [&](uint64_t offset) { return block_->address(offset); };
        return {at(s.session), at(s.references), at(s.offsets.input[slot]), at(s.offsets.bitstream[slot]), at(s.feedback), 0};
    }
    bool run(const std::vector<uint32_t> &ib) {
        if (stuck_ || !block_) return false;
        if (block_->run(ib)) return true;
        stuck_ = true, wake('h');
        return false;
    }
    volatile uint32_t &feedback(const Stream &s, unsigned i) const {
        return reinterpret_cast<volatile uint32_t *>(host_.vram + s.feedback)[i];
    }

    video::Reply open(Stream &s, const vcn::Format &f) {
        const std::lock_guard lock(mutex_);
        if (stuck_ || streams_ >= 16) return {};
        if (!block_ && !(block_ = host_.start())) return printf("Video: the encoder does not start\n"), video::Reply{};
        last_ = Clock::now();
        s.encoder = std::make_unique<vcn::Encoder>(f, block_->interface());
        const vcn::Layout &l = s.encoder->layout();
        const auto take = [&](uint64_t bytes, uint64_t &offset) {
            if (!host_.allocate(bytes, offset)) return false;
            s.memory.push_back(offset);
            return true;
        };
        bool ok = take(vcn::kSessionBytes, s.session) && take(l.references, s.references) && take(vcn::kFeedbackBytes, s.feedback);
        for (uint32_t i = 0; ok && i < video::kSlots; ++i)
            ok = take(l.input, s.offsets.input[i]) && take(l.bitstream, s.offsets.bitstream[i]);
        if (!ok) return printf("Video: not enough VRAM for %ux%u\n", f.width, f.height), video::Reply{};
        s.begun = run(s.encoder->begin(buffers(s, 0)));
        streams_ += s.begun;
        s.offsets.ok = s.begun;
        return s.offsets;
    }

    video::Reply encode(Stream &s, const video::Request &q) {
        const std::lock_guard lock(mutex_);
        video::Reply r;
        if (q.key) s.encoder->force_key();
        r.key = s.encoder->next_is_key();
        feedback(s, 1) = 0;
        if (!run(s.encoder->frame(buffers(s, q.slot)))) return r;
        r.bytes = vcn::coded_bytes([&](unsigned i) -> uint32_t { return feedback(s, i); });
        r.ok = r.bytes && r.bytes <= s.encoder->layout().bitstream;
        if (!r.ok) printf("Video: the encoder made no picture (status 0x%x, %u bytes)\n", uint32_t(feedback(s, 1)), r.bytes), r.bytes = 0;
        return r;
    }

    void end(Stream &s) {
        const std::lock_guard lock(mutex_);
        if (s.begun) run(s.encoder->end(buffers(s, 0))), --streams_;
        // A block that hangs may still write there: leave that to the end of the process
        for (const uint64_t at : s.memory)
            if (!stuck_) host_.release(at);
        last_ = Clock::now();
        fflush(stdout);
    }

    const VideoHost &host_;
    std::mutex mutex_; // the block, and everything below
    std::unique_ptr<windfall::amdgpu::VideoBlock> block_;
    unsigned streams_ = 0;
    bool stuck_ = false;
    Clock::time_point last_ = Clock::now();
};

} // namespace

int serve_video(const VideoHost &host, const char *path) {
    sockaddr_un a;
    const int listener = video::address_of(path, a) ? socket(AF_UNIX, SOCK_STREAM, 0) : -1;
    unlink(path);
    if (listener < 0 || pipe(g_wake) || bind(listener, reinterpret_cast<const sockaddr *>(&a), sizeof a) || chmod(path, 0666) ||
        listen(listener, 16))
        return perror(path), 1;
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
        pollfd p[2] = {{listener, POLLIN, 0}, {g_wake[0], POLLIN, 0}};
        const int n = poll(p, 2, 500);
        if (n > 0 && p[1].revents) {
            char why = 0;
            if (read(g_wake[0], &why, 1) == 1 && why == 'q') result = 0;
        }
        if (n > 0 && p[0].revents) {
            const int fd = accept(listener, nullptr, nullptr);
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
    unlink(path), close(listener);
    for (Peer &peer : peers) {
        if (!peer.done) shutdown(peer.fd, SHUT_RDWR);
        peer.thread.join();
    }
    server.stop();
    close(g_wake[0]), close(g_wake[1]);
    return result;
}
