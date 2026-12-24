// SPDX-License-Identifier: MIT
#pragma once
// A stream that the card's video encoder makes, for any program (protocol.hpp). Portable; the caller maps VRAM.
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "protocol.hpp"

namespace windfall::video {

inline bool send_all(int fd, const void *data, size_t bytes) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0; // SO_NOSIGPIPE
#endif
    for (const char *p = static_cast<const char *>(data); bytes;) {
        const ssize_t n = send(fd, p, bytes, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n, bytes -= size_t(n);
    }
    return true;
}
inline bool receive_all(int fd, void *data, size_t bytes) {
    for (char *p = static_cast<char *>(data); bytes;) {
        const ssize_t n = recv(fd, p, bytes, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n, bytes -= size_t(n);
    }
    return true;
}
inline bool address_of(const char *path, sockaddr_un &a) {
    a = {};
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) return false;
    strcpy(a.sun_path, path);
    return true;
}
inline int connect_to(const char *path) { // -1: nobody serves it
    sockaddr_un a;
    const int fd = address_of(path, a) ? socket(AF_UNIX, SOCK_STREAM, 0) : -1;
    if (fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    if (!connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a)) return fd;
    close(fd);
    return -1;
}

class Client {
public:
    explicit Client(volatile uint8_t *vram, uint64_t vramBytes) : vram_(vram), bytes_(vramBytes) {}
    Client(const Client &) = delete;
    ~Client() {
        if (fd_ >= 0) close(fd_);
    }

    bool open(const vcn::Format &f, const char *path = kSocket) {
        if (fd_ >= 0 || !vcn::usable(f) || (fd_ = connect_to(path)) < 0) return false;
        Request q;
        q.what = OPEN, q.format = f;
        layout_ = vcn::Layout(f), height_ = f.height, width_ = f.width;
        if (!ask(q)) return false;
        for (uint32_t i = 0; i < kSlots; ++i)
            if (reply_.input[i] + layout_.input > bytes_ || reply_.bitstream[i] + layout_.bitstream > bytes_) return false;
        opened_ = reply_;
        return true;
    }

    // The picture for a slot that is not being encoded. Any thread.
    void put(uint32_t slot, const uint8_t *luma, size_t lumaPitch, const uint8_t *chroma, size_t chromaPitch) {
        const uint64_t at = opened_.input[slot];
        for (uint32_t y = 0; y < height_; ++y) row(at + uint64_t(y) * layout_.pitch, luma + y * lumaPitch);
        for (uint32_t y = 0; y < height_ / 2; ++y)
            row(at + uint64_t(layout_.height + y) * layout_.pitch, chroma + y * chromaPitch);
        barrier();
        (void)*reinterpret_cast<volatile uint32_t *>(vram_ + at); // the writes are there once this comes back
    }

    // Encodes the slot's picture and waits for it; one thread at a time, in the stream's order. With start codes.
    bool encode(uint32_t slot, bool key, std::vector<uint8_t> &out, bool &isKey) {
        Request q;
        q.what = ENCODE, q.slot = slot, q.key = key;
        if (!ask(q) || !reply_.bytes || reply_.bytes > layout_.bitstream) return false;
        isKey = reply_.key;
        out.resize((reply_.bytes + 15) & ~size_t(15));
        for (size_t i = 0; i < out.size(); i += 16) load(&out[i], opened_.bitstream[slot] + i);
        out.resize(reply_.bytes);
        return true;
    }

private:
    static void barrier() {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __sync_synchronize();
#endif
    }
    // 16 bytes at a time, aligned in VRAM: the mapping isn't ordinary memory
    void store(uint64_t at, const uint8_t *from) const {
#if defined(__aarch64__)
        const uint8x16_t v = vld1q_u8(from);
        __asm__ volatile("str %q0, [%1]" ::"w"(v), "r"(vram_ + at) : "memory");
#else
        uint64_t v[2];
        memcpy(v, from, 16);
        for (int i = 0; i < 2; ++i) reinterpret_cast<volatile uint64_t *>(vram_ + at)[i] = v[i];
#endif
    }
    void load(uint8_t *to, uint64_t at) const {
#if defined(__aarch64__)
        uint8x16_t v;
        __asm__ volatile("ldr %q0, [%1]" : "=w"(v) : "r"(vram_ + at) : "memory");
        vst1q_u8(to, v);
#else
        const uint64_t v[2] = {reinterpret_cast<volatile uint64_t *>(vram_ + at)[0], reinterpret_cast<volatile uint64_t *>(vram_ + at)[1]};
        memcpy(to, v, 16);
#endif
    }
    void row(uint64_t at, const uint8_t *from) const {
        uint32_t x = 0;
        for (; x + 16 <= width_; x += 16) store(at + x, from + x);
        if (x == width_) return;
        uint8_t last[16];
        for (uint32_t i = 0; i < 16; ++i) last[i] = from[x + i < width_ ? x + i : width_ - 2 + i % 2]; // chroma comes in pairs
        store(at + x, last);
    }
    bool ask(const Request &q) { return send_all(fd_, &q, sizeof q) && receive_all(fd_, &reply_, sizeof reply_) && reply_.ok; }

    volatile uint8_t *vram_;
    uint64_t bytes_;
    int fd_ = -1;
    uint32_t width_ = 0, height_ = 0;
    vcn::Layout layout_{vcn::Format{}};
    Reply reply_, opened_;
};

} // namespace windfall::video
