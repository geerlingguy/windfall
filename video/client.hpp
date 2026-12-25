// SPDX-License-Identifier: MIT
#pragma once
// Streams that the card encodes or decodes, for any program (protocol.hpp). Portable; the caller maps VRAM.
#include <cerrno>
#include <cstring>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "protocol.hpp"
#include "stream.hpp"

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
// A file descriptor, with one byte
inline bool send_file(int fd, int file) {
    char byte = 0;
    iovec part{&byte, 1};
    alignas(cmsghdr) char room[CMSG_SPACE(sizeof file)]{};
    msghdr m{};
    m.msg_iov = &part, m.msg_iovlen = 1, m.msg_control = room, m.msg_controllen = sizeof room;
    cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof file);
    memcpy(CMSG_DATA(c), &file, sizeof file);
    ssize_t n;
    do n = sendmsg(fd, &m, 0);
    while (n < 0 && errno == EINTR);
    return n == 1;
}
inline int receive_file(int fd) { // -1: none came
    char byte;
    iovec part{&byte, 1};
    int file = -1;
    alignas(cmsghdr) char room[CMSG_SPACE(sizeof file)]{};
    msghdr m{};
    m.msg_iov = &part, m.msg_iovlen = 1, m.msg_control = room, m.msg_controllen = sizeof room;
    ssize_t n;
    do n = recvmsg(fd, &m, 0);
    while (n < 0 && errno == EINTR);
    const cmsghdr *c = n == 1 ? CMSG_FIRSTHDR(&m) : nullptr;
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof file))
        memcpy(&file, CMSG_DATA(c), sizeof file);
    return file;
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

// One connection and the VRAM that its buffers are in.
class Link {
protected:
    Link(volatile uint8_t *vram, uint64_t vramBytes) : vram_(vram), bytes_(vramBytes) {}
    Link(const Link &) = delete;
    ~Link() {
        if (fd_ >= 0) close(fd_);
    }

    // The first question of a stream; its buffers have to lie in the mapping.
    bool open(const Request &q, const char *path, uint64_t picture, uint64_t bitstream) {
        if (fd_ >= 0 || (fd_ = connect_to(path)) < 0 || !ask(q)) return false;
        for (uint32_t i = 0; i < kSlots; ++i)
            if ((!reply_.shared && reply_.pictures[i] + picture > bytes_) || reply_.bitstream[i] + bitstream > bytes_) return false;
        opened_ = reply_;
        return true;
    }
    bool ask(const Request &q, const void *more = nullptr, size_t bytes = 0) {
        return send_all(fd_, &q, sizeof q) && (!more || send_all(fd_, more, bytes)) && receive_all(fd_, &reply_, sizeof reply_) && reply_.ok;
    }

    static void barrier() {
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __sync_synchronize();
#endif
    }
    void arrive(uint64_t at) const { // the writes are there once this comes back
        barrier();
        (void)*reinterpret_cast<volatile uint32_t *>(vram_ + at);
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
    void copy(uint8_t *to, uint64_t at, size_t bytes) const { // any bytes; aligned pieces go straight through
        uint8_t v[16];
        if (const size_t before = at % 16) {
            const size_t n = std::min(bytes, 16 - before);
            load(v, at - before), memcpy(to, v + before, n);
            to += n, at += n, bytes -= n;
        }
#if defined(__aarch64__)
        for (; bytes >= 64 && at % 32 == 0; to += 64, at += 64, bytes -= 64) {
            uint8x16_t a, b, c, d;
            __asm__ volatile("ldp %q0, %q1, [%4]\n\tldp %q2, %q3, [%4, #32]" : "=&w"(a), "=&w"(b), "=&w"(c), "=&w"(d) : "r"(vram_ + at) : "memory");
            vst1q_u8(to, a), vst1q_u8(to + 16, b), vst1q_u8(to + 32, c), vst1q_u8(to + 48, d);
        }
#endif
        for (; bytes >= 16; to += 16, at += 16, bytes -= 16) load(to, at);
        if (bytes) load(v, at), memcpy(to, v, bytes);
    }

    volatile uint8_t *vram_;
    uint64_t bytes_;
    int fd_ = -1;
    Reply reply_, opened_;
};

class Client : Link {
public:
    Client(volatile uint8_t *vram, uint64_t vramBytes) : Link(vram, vramBytes) {}

    bool open(const vcn::Format &f, const char *path = kSocket) {
        if (!vcn::usable(f)) return false;
        Request q;
        q.what = OPEN, q.format = f;
        layout_ = vcn::Layout(f), height_ = f.height, width_ = f.width;
        return Link::open(q, path, layout_.input, layout_.bitstream);
    }

    // The picture for a slot that is not being encoded. Any thread; several may each bring a part of it.
    void put(uint32_t slot, const uint8_t *luma, size_t lumaPitch, const uint8_t *chroma, size_t chromaPitch, uint32_t part = 0,
             uint32_t parts = 1) const {
        const uint64_t at = opened_.pictures[slot];
        const auto start = [&](uint32_t rows, uint32_t i) { return uint32_t(uint64_t(rows) * i / parts); };
        for (uint32_t y = start(height_, part); y < start(height_, part + 1); ++y) row(at + uint64_t(y) * layout_.pitch, luma + y * lumaPitch);
        for (uint32_t y = start(height_ / 2, part); y < start(height_ / 2, part + 1); ++y)
            row(at + uint64_t(layout_.height + y) * layout_.pitch, chroma + y * chromaPitch);
        arrive(at);
    }

    // Encodes the slot's picture and waits for it; one thread at a time, in the stream's order. With start codes.
    bool encode(uint32_t slot, bool key, std::vector<uint8_t> &out, bool &isKey) {
        Request q;
        q.what = ENCODE, q.slot = slot, q.key = key;
        if (!ask(q) || !reply_.bytes || reply_.bytes > layout_.bitstream) return false;
        isKey = reply_.key;
        out.resize(reply_.bytes);
        copy(out.data(), opened_.bitstream[slot], out.size());
        return true;
    }

private:
    void row(uint64_t at, const uint8_t *from) const {
        uint32_t x = 0;
#if defined(__aarch64__)
        for (; x + 64 <= width_; x += 64) { // as much as one write over PCIe takes; rows begin at multiples of 256
            const uint8x16_t a = vld1q_u8(from + x), b = vld1q_u8(from + x + 16), c = vld1q_u8(from + x + 32), d = vld1q_u8(from + x + 48);
            __asm__ volatile("stp %q0, %q1, [%4]\n\tstp %q2, %q3, [%4, #32]" ::"w"(a), "w"(b), "w"(c), "w"(d), "r"(vram_ + at + x) : "memory");
        }
#endif
        for (; x + 16 <= width_; x += 16) store(at + x, from + x);
        if (x == width_) return;
        uint8_t last[16];
        for (uint32_t i = 0; i < 16; ++i) last[i] = from[x + i < width_ ? x + i : width_ - 2 + i % 2]; // chroma comes in pairs
        store(at + x, last);
    }

    uint32_t width_ = 0, height_ = 0;
    vcn::Layout layout_{vcn::Format{}};
};

// A stream that the card decodes. For each picture: put, decode, get, with the same slot.
class DecoderClient : Link {
public:
    DecoderClient(volatile uint8_t *vram, uint64_t vramBytes) : Link(vram, vramBytes) {}
    ~DecoderClient() {
        if (pictures_) munmap(const_cast<uint8_t *>(pictures_), size_t(layout_.output) * kSlots);
    }

    bool open(const vcn::CodedFormat &f, const char *path = kSocket) {
        if (!vcn::usable(f)) return false;
        Request q;
        q.what = OPEN_DECODER, q.coded = f;
        layout_ = vcn::CodedLayout(f), height_ = vcn::align(f.height, 16);
        if (!Link::open(q, path, layout_.output, layout_.bitstream)) return false;
        if (!opened_.shared) return true;
        const int file = receive_file(fd_);
        void *at = file < 0 ? MAP_FAILED : mmap(nullptr, size_t(layout_.output) * kSlots, PROT_READ, MAP_SHARED, file, 0);
        if (file >= 0) close(file);
        if (at == MAP_FAILED) return false;
        pictures_ = static_cast<const uint8_t *>(at);
        return true;
    }

    // The slices of a picture, in multiples of 128 bytes. Any thread, for a slot that nothing else uses.
    bool put(uint32_t slot, const std::vector<uint8_t> &slices) {
        if (slices.empty() || slices.size() % 128 || slices.size() > layout_.bitstream) return false;
        const uint64_t at = opened_.bitstream[slot];
        for (size_t i = 0; i < slices.size(); i += 16) store(at + i, &slices[i]);
        arrive(at);
        return true;
    }
    // Decodes the slot's slices and waits; one thread at a time, in the stream's order.
    bool decode(uint32_t slot, const vcn::Picture &p) {
        Request q;
        q.what = DECODE, q.slot = slot;
        return ask(q, &p, sizeof p);
    }
    // The decoded picture: luma, then pairs of chroma; P010 if the stream has 10 bits. Any thread.
    void get(uint32_t slot, const Crop &c, uint8_t *luma, size_t lumaPitch, uint8_t *chroma, size_t chromaPitch) const {
        const uint64_t at = opened_.pictures[slot] + c.x * layout_.sample;
        const auto copy = [&](uint8_t *to, uint64_t from, size_t bytes) {
            if (pictures_) memcpy(to, pictures_ + from, bytes);
            else Link::copy(to, from, bytes);
        };
        barrier();
        for (uint32_t y = 0; y < c.height; ++y)
            copy(luma + y * lumaPitch, at + uint64_t(c.y + y) * layout_.pitch, c.width * layout_.sample);
        for (uint32_t y = 0; y < c.height / 2; ++y)
            copy(chroma + y * chromaPitch, at + uint64_t(height_ + c.y / 2 + y) * layout_.pitch, c.width * layout_.sample);
    }

private:
    uint32_t height_ = 0;
    const uint8_t *pictures_ = nullptr; // shared memory, if they come there
    vcn::CodedLayout layout_{vcn::CodedFormat{}};
};

} // namespace windfall::video
