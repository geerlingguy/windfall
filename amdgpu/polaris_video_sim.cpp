// SPDX-License-Identifier: MIT
// polaris_video.inc and the video service against simulated UVD and VCE blocks, which read polaris_codec.hpp's commands as the
// firmware would. H.264 pictures are real streams in Baseline: a key frame holds the input's samples, every other frame repeats
// the last. Of HEVC only the headers are right. Usage: polaris_video_sim DIR
#include "../video/client.hpp"
#include "../video/stream.hpp"
#include "gfx8.hpp"
#include "polaris_codec.hpp"
#include "video_server.hpp"

#include <atomic>
#include <csignal>
#include <map>
#include <mutex>
#include <string>
#include <thread>

extern "C" int windfall_pm_enable(const windfall_pm_host *, int) { return 0; }

namespace {

using namespace windfall;
constexpr uint64_t kFb = 0xf400000000, kBar = 256u << 20;
constexpr uint32_t kLevels = 0x05060000, kTable = 0x30000; // UVD's levels, VCE's; the SMC's table
int g_bad = 0;
void bad(const char *what, uint64_t v) { ++g_bad, printf("SIM: %s (0x%llx)\n", what, static_cast<unsigned long long>(v)); }

struct Card {
    std::map<uint32_t, uint32_t> reg, smc{{0x3f000, 1}, {0x3f010, 0x2000}, {0x80000370, 0x20100}, {0x20034, kTable}, {kTable + 212, kLevels}};
    std::vector<uint32_t> vram = std::vector<uint32_t>(kBar / 4);
    std::map<uint32_t, uint32_t> messages; // the SMC's
    bool uvd = false, vce = false, hang = false;
    unsigned decoded = 0, avc = 0, hevc = 0, ended = 0;
    std::map<uint32_t, uint32_t> sessions; // the codec, by handle
    std::map<uint32_t, std::vector<uint8_t>> last;

    uint32_t *at(uint64_t mc) {
        if (mc >= kFb && mc < kFb + kBar && mc % 4 == 0) return &vram[(mc - kFb) / 4];
        return bad("a video block leaves the memory", mc), &vram[0];
    }
    uint8_t &byte(uint64_t mc) { return reinterpret_cast<uint8_t *>(at(mc & ~3ull))[mc & 3]; }
    static uint64_t join(uint32_t hi, uint32_t lo) { return uint64_t(hi) << 32 | lo; }

    uint32_t rd(uint32_t x) {
        if (x == 0x809) return 0xffu << 24 >> 8 << 8 | uint32_t(kFb >> 24);
        if (x == 0x1ad) return smc[reg[0x1ac]];
        if (x == 0x95) return 1;
        vce_index(x);
        return reg[x];
    }
    void vce_index(uint32_t x) {
        if (x >= 0x8000 && x < 0x8700 && reg[0xc200] != 7) bad("a VCE register without its index", x);
    }
    void wr(uint32_t x, uint32_t v) {
        vce_index(x);
        if (x == 0x1ad) smc[reg[0x1ac]] = v;
        if (x == 0x94) messages[v] = reg[0xa4];
        reg[x] = v;
        if (x == 0x3da0 && !v && reg[0x3d98] & 1u << 9) boot_uvd();
        if (x == 0x3d98 && !v) uvd = false;
        if (x == 0x8048 && !(v & 1) && reg[0x8005] & 1) boot_vce();
        if (x == 0x8005 && !(v & 1)) vce = false;
        if (hang) return;
        if (x == 0x3da5 && uvd && !(reg[0x3da9] & 1u << 16)) decode_ring(v);
        if (x == 0x3c2a && uvd) encode_ring(0x3c26, v);
        if (x == 0x8064 && vce) encode_ring(0x8060, v);
    }
    void boot_uvd() {
        const uint64_t base = join(reg[0x3c5e], reg[0x3c5f]);
        uint32_t end = 0;
        for (uint32_t r = 0x3d82; r < 0x3d88; r += 2) {
            if (end && reg[r] * 8 != end) bad("UVD's memory has holes", r);
            end = reg[r] * 8 + reg[r + 1];
        }
        at(base + end - 4);
        if (*at(base + 256) != 0x11111111 || reg[0x3d38] != 40 || reg[0x3d3d] & 0x100 || !messages.count(0x154)) bad("UVD starts wrong", base);
        if (messages[0x12d] != 1u << 4 || smc[kTable + 1576] != 0x04050000) bad("the video clocks are wrong", smc[kTable + 1576]);
        uvd = true, reg[0x3daf] = 2, reg[0x3d67] = 0x2a, sessions.clear();
    }
    void boot_vce() {
        const uint64_t base = uint64_t(reg[0x8616]) << 8;
        if (*at(base + reg[0x8009]) != 0x22222222 || reg[0x800e] != (308u << 10) || !messages.count(0x15a)) bad("VCE starts wrong", base);
        at(base + reg[0x800d] + reg[0x800e] - 4);
        vce = true, reg[0x8001] |= 2, reg[0x85a7] = 0x2a;
    }

    void decode_ring(uint32_t wptr) {
        const uint64_t base = join(reg[0x3c68], reg[0x3c69]);
        std::map<uint32_t, uint32_t> r;
        uint32_t &rptr = reg[0x3da4];
        if (wptr % 16) bad("the decoder's ring isn't padded", wptr);
        for (; rptr != wptr; rptr = (rptr + 2) % 1024) {
            const uint32_t x = *at(base + rptr * 4), v = *at(base + rptr * 4 + 4);
            r[x] = v;
            if (x == 0x3da2) decode(join(r[0x3c66], r[0x3c67]), v);
            if (x == 0x3bc3 && !v) *at(join(r[0x3bc5], r[0x3bc4])) = r[0x3dbd];
        }
    }
    void decode(uint64_t from, uint32_t dwords) {
        std::map<uint32_t, uint64_t> b;
        uint32_t lo = 0, hi = 0;
        bool go = false;
        if (dwords % 16) bad("the decoder's commands aren't padded", dwords);
        for (uint32_t i = 0; i < dwords; ++i) {
            const uint32_t x = *at(from + 4 * i);
            if (x == 0x80000000) continue;
            const uint32_t v = *at(from + 4 * ++i);
            if (x == 0x3bc4) lo = v;
            else if (x == 0x3bc5) hi = v;
            else if (x == 0x3bc3) b[v >> 1] = join(hi, lo);
            else if (x == 0x3bc6) go = v == 1;
            else return bad("the decoder gets a wrong register", x);
        }
        const uint32_t *m = at(b[0]);
        if (m[0] != 0xde4 || !b.count(5)) return bad("a bad decoding message", m[0]);
        if (m[1] == 0) return void(sessions[m[2]] = m[4]);
        if (m[1] == 2) return void(ended += uint32_t(sessions.erase(m[2])));
        const uint32_t *d = m + 4;
        if (!go || m[1] != 1 || b.size() != 8 || sessions[m[2]] != d[0] || d[820] != 1 || *at(b[3]) != 2048) return bad("a bad decoding command", m[1]);
        const uint32_t width = (d[2] + 15) & ~15u, height = (d[3] + 15) & ~15u;
        at(b[1] + d[5] - 4), at(b[0x206] + d[7] - 4), at(b[0x100] + d[18] - 4), at(b[0x204] + 988), at(b[2] + d[30] * 3 / 2 - 4);
        if (d[9] != width || d[30] != d[24] * height * (d[0] == 16 && d[24] >= 2 * width ? 2 : 1)) bad("the shown picture is wrong", d[30]);
        ++decoded;
        if (d[0] != 7) return;
        vcn::AvcMessage a;
        memcpy(static_cast<void *>(&a), d + 52, offsetof(vcn::AvcMessage, slot));
        if (d[52 + offsetof(vcn::AvcMessage, slot) / 4] != a.frameNum) bad("the picture's number is missing", a.frameNum);
        std::vector<uint8_t> coded(d[18]);
        for (uint32_t i = 0; i < d[18]; i += 4) memcpy(&coded[i], at(b[0x100] + i), 4);
        const auto units = vcn::nal_units(coded.data(), coded.size());
        if (units.size() != 1) return bad("not a stream for the simulated decoder", units.size());
        const uint8_t *nal = &coded[units[0].first];
        const bool key = (nal[0] & 31) == 5;
        video::BitReader r(nal + 1, units[0].second - 1, SIZE_MAX);
        r.ue(), r.ue(), r.ue();
        if (r.u(a.frameNumBits + 4u) != a.frameNum) bad("the frame number is wrong", a.frameNum);
        if (key) r.ue();
        if (int32_t(r.u(a.pocBits + 4u)) != (a.poc[0] & ((16 << a.pocBits) - 1))) bad("the picture's order is wrong", uint32_t(a.poc[0]));
        r.u(key ? 2 : 3), r.se();
        std::vector<uint8_t> &p = last[m[2]];
        if (key) {
            p.resize(width * height * 3 / 2);
            for (uint32_t my = 0; my < height; my += 16)
                for (uint32_t mx = 0; mx < width; mx += 16) {
                    if (r.ue() != 25) return bad("not a block for the simulated decoder", my);
                    r.skip((8 - r.at() % 8) % 8);
                    for (uint32_t i = 0; i < 256; ++i) p[(my + i / 16) * width + mx + i % 16] = uint8_t(r.u(8));
                    for (uint32_t c = 0; c < 2; ++c)
                        for (uint32_t i = 0; i < 64; ++i) p[(height + my / 2 + i / 8) * width + mx + i % 8 * 2 + c] = uint8_t(r.u(8));
                }
        }
        for (uint32_t y = 0; y < height * 3 / 2; ++y)
            for (uint32_t x = 0; x < width; ++x) byte(b[2] + (y < height ? uint64_t(y) * d[24] : d[30] + uint64_t(y - height) * d[24]) + x) = p[y * width + x];
    }

    void encode_ring(uint32_t regs, uint32_t wptr) {
        const uint64_t base = join(reg[regs + 1], reg[regs]);
        uint32_t &rptr = reg[regs + 3];
        const auto next = [&] { const uint32_t v = *at(base + rptr * 4); rptr = (rptr + 1) % reg[regs + 2]; return v; };
        while (rptr != wptr) {
            const uint32_t op = next();
            if (op == 0x102) {
                if (next()) bad("a video command buffer outside VMID 0", op);
                const uint32_t lo = next(), hi = next(), n = next();
                std::vector<uint32_t> ib(n);
                for (uint32_t i = 0; i < n; ++i) ib[i] = *at(join(hi, lo) + i * 4);
                regs == 0x8060 ? encode_avc(ib) : encode_hevc(ib);
            } else if (op == 3) {
                const uint32_t lo = next(), hi = next();
                *at(join(hi, lo)) = next();
            } else if (op > 4) return bad("unknown video command", op);
        }
    }
    using Packages = std::map<uint32_t, std::vector<uint32_t>>;
    static Packages packages(const std::vector<uint32_t> &ib) {
        Packages p;
        for (size_t i = 0; i < ib.size() && ib[i] != 0x80000000; i += ib[i] / 4) {
            if (ib[i] % 4 || ib[i] < 8 || i + ib[i] / 4 > ib.size()) return bad("a video package runs past the end", ib[i]), p;
            p[ib[i + 1]].assign(ib.begin() + long(i) + 2, ib.begin() + long(i + ib[i] / 4));
        }
        return p;
    }
    void save(const std::vector<uint8_t> &out, uint64_t to, uint32_t most) {
        if (out.size() > most) return bad("the picture does not fit", out.size());
        for (size_t i = 0; i < out.size(); ++i) byte(to + i) = out[i];
    }
    std::map<uint32_t, std::vector<uint32_t>> formats; // what created each H.264 session
    void encode_avc(const std::vector<uint32_t> &ib) {
        Packages p = packages(ib);
        const uint32_t op = p[2].size() == 6 ? p[2][1] : ~0u;
        const auto sized = [&](uint32_t id, size_t n) { if (p[id].size() != n) bad("a VCE package has the wrong size", id); };
        sized(0x05000005, 3);
        if (op == 0) {
            sized(0x01000001, 14), sized(0x04000005, 26), sized(0x04000007, 24), sized(0x04000008, 17), sized(0x04000002, 27);
            sessions[p[1][0]] = 1, formats[p[1][0]] = p[0x01000001];
            return;
        }
        if (op == 1) return void(ended += uint32_t(sessions.erase(p[1][0])));
        std::vector<uint32_t> &e = p[0x03000001];
        if (op != 3 || !sessions.count(p[1][0]) || e.size() != 96) return bad("a bad VCE task", e.size());
        ++avc;
        sized(0x05000002, 16); // two pipes
        const bool key = e[16] == 3;
        const std::vector<uint32_t> &opened = formats[p[1][0]];
        const uint32_t width = opened[4], height = opened[5], size = opened[6] * height * 3 / 2;
        const uint32_t *l0 = &e[53], *own = &e[71];
        const uint64_t refs = join(p[0x05000001][0], p[0x05000001][1]);
        at(refs + own[1] + opened[6] * height / 2 - 4);
        if (own[0] < 8 * 163840 || own[1] - own[0] != opened[6] * height || (key ? l0[4] != ~0u : l0[4] + size != own[0] && l0[4] != own[0] + size) ||
            (!key && (l0[2] + 1) % 128 != own[8]))
            bad("VCE's references are wrong", own[0]);
        vcn::Bits b;
        b.u(key ? 0x65 : 0x61, 8), b.ue(0), b.ue(key ? 7 : 5), b.ue(0), b.u(own[8], 7);
        if (key) b.ue(e[18]);
        b.u(own[9], 8);
        if (key) b.u(0, 2);
        else b.u(0, 3);
        b.se(0);
        if (!key) b.ue(width / 16 * (height / 16));
        const uint64_t luma = join(e[7], e[8]), chroma = join(e[9], e[10]);
        for (uint32_t my = 0; key && my < height; my += 16)
            for (uint32_t mx = 0; mx < width; mx += 16) {
                b.ue(25);
                if (b.count() % 8) b.u(0, 8 - b.count() % 8);
                for (uint32_t i = 0; i < 256; ++i) b.u(byte(luma + (my + i / 16) * e[12] + mx + i % 16), 8);
                for (uint32_t c = 0; c < 2; ++c)
                    for (uint32_t i = 0; i < 64; ++i) b.u(byte(chroma + (my / 2 + i / 8) * e[13] + mx + i % 8 * 2 + c), 8);
            }
        b.trailing();
        std::vector<uint8_t> out;
        vcn::put_nal(out, b, 1);
        save(out, join(p[0x05000004][0], p[0x05000004][1]), p[0x05000004][2]);
        uint32_t *f = at(join(p[0x05000005][0], p[0x05000005][1]));
        f[1] = 1, f[4] = uint32_t(out.size()) + 64, f[9] = 64;
    }
    void encode_hevc(const std::vector<uint32_t> &ib) {
        Packages p = packages(ib);
        if (p[1].size() != 4 || p[2].size() != 3 || p[1][1] != 0x10001) return bad("a bad HEVC task", p[2].size());
        if (p.count(0x08000001)) return void(sessions[p[1][3]] = 2);
        if (p.count(0x08000002)) return void(ended += uint32_t(sessions.erase(p[1][3])));
        if (!sessions.count(p[1][3]) || !p.count(0x08000003) || p[0xb].size() != 48 || p[0xc].size() != 12 || p[0x10].size() != 7 + 68 + 2 + 68 + 2) return bad("a bad HEVC frame", p[0x10].size());
        ++hevc;
        vcn::Bits b;
        const auto &h = p[0xb];
        size_t word = 0;
        for (size_t k = 16; h[k]; k += 2) {
            if (h[k] == 2) {
                for (uint32_t i = 0; i < h[k + 1]; ++i) b.u(h[word + i / 32] >> (31 - i % 32) & 1, 1);
                word += (h[k + 1] + 31) / 32;
            } else if (h[k] == 3) b.u(1, 1);
            else if (h[k] == 5) b.se(0);
            else if (h[k] != 1 && h[k] != 4) bad("an unknown step in a slice header", h[k]);
        }
        b.trailing(), b.u(0x5a5a, 16);
        std::vector<uint8_t> out;
        vcn::put_nal(out, b, 2);
        save(out, join(p[0x11][1], p[0x11][2]), p[0x11][3]);
        at(join(p[0x12][1], p[0x12][2]))[6] = uint32_t(out.size());
    }
};

bool firmware(const std::string &path, uint32_t bytes, uint32_t fill) {
    std::vector<uint32_t> f(64 + bytes / 4, fill);
    std::fill(f.begin(), f.begin() + 64, 0);
    f[0] = uint32_t(f.size() * 4), f[3] = 6, f[5] = bytes, f[6] = 256;
    f[64 + 64] = fill; // what the blocks look at: 256 bytes in
    FILE *file = fopen(path.c_str(), "wb");
    return file && fwrite(f.data(), 4, f.size(), file) == f.size() && !fclose(file);
}
bool write(const std::string &path, const std::vector<uint8_t> &data) {
    FILE *file = fopen(path.c_str(), "wb");
    return file && fwrite(data.data(), 1, data.size(), file) == data.size() && !fclose(file);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const std::string dir = argv[1], path = dir + "/video.sock";
    const auto fail = [](const char *what) { return printf("SIM: Polaris video: %s\n", what), 1; };
    if (!firmware(dir + "/polaris10_uvd.bin", 0x5b980, 0x11111111) || !firmware(dir + "/polaris10_vce.bin", 0x28aa0, 0x22222222)) return fail("no files");
    auto card = std::make_unique<Card>();
    Card &c = *card;
    amdgpu::Bus bus{};
    bus.cookie = &c, bus.vram = reinterpret_cast<volatile uint8_t *>(c.vram.data()), bus.vramSize = kBar, bus.deviceId = 0x67df, bus.revision = 0xe7;
    bus.rd = [](void *at, uint32_t x) { return static_cast<Card *>(at)->rd(x); };
    bus.wr = [](void *at, uint32_t x, uint32_t v) { static_cast<Card *>(at)->wr(x, v); };

    std::map<uint64_t, uint64_t> taken;
    std::mutex mutex;
    std::vector<uint8_t> ram(48u << 20);
    int starts = 0, result = -1;
    VideoHost host;
    host.vram = bus.vram, host.idleMs = 300, host.everything = host.twoPipes = true;
    host.start = [&] { return ++starts, amdgpu::gfx8_video(bus, dir.c_str()); };
    host.allocate = [&](uint64_t bytes, bool, uint64_t &offset) {
        const std::lock_guard lock(mutex);
        offset = 64u << 20;
        for (const auto &[at, size] : taken) {
            if (offset + bytes <= at) break;
            offset = (at + size + 4095) & ~4095ull;
        }
        return offset + bytes <= kBar && taken.emplace(offset, bytes).second;
    };
    host.clear = [&](uint64_t offset, uint64_t bytes) { return memset(&c.vram[offset / 4], 0, bytes), true; };
    uint64_t given = 0;
    std::atomic<unsigned> pieces{0};
    host.memory = [&](uint64_t bytes, amdgpu::HostMemory &m) {
        if (given + bytes > ram.size()) return false;
        m = {(1ull << 36) + given, bytes, &ram[given]}, given += bytes, ++pieces;
        return true;
    };
    host.forget = [&](const amdgpu::HostMemory &) {
        if (c.uvd || c.vce) bad("RAM is given back while a block runs", 0);
        if (!--pieces) given = 0;
    };
    const auto move = [&](const std::vector<amdgpu::HostMemory> &pieces, uint64_t bytes, uint64_t offset, bool back) {
        auto *v = reinterpret_cast<uint8_t *>(c.vram.data()) + offset;
        for (const auto &m : pieces) {
            const uint64_t n = std::min(bytes, m.bytes);
            auto *r = const_cast<uint8_t *>(m.cpu);
            back ? memcpy(r, v, n) : memcpy(v, r, n), v += n, bytes -= n;
        }
        return !bytes;
    };
    host.copy = [&](const std::vector<amdgpu::HostMemory> &from, uint64_t bytes, uint64_t to) { return move(from, bytes, to, false); };
    host.back = [&](uint64_t from, uint64_t bytes, const std::vector<amdgpu::HostMemory> &to) { return move(to, bytes, from, true); };
    host.release = [&](uint64_t offset) {
        const std::lock_guard lock(mutex);
        if (!taken.erase(offset)) bad("VRAM is given back twice", offset);
    };
    std::thread server([&] { result = serve_video(host, path.c_str()); });
    const auto wait = [](const std::function<bool()> &what) {
        for (int i = 0; i < 500; ++i, usleep(10000))
            if (what()) return true;
        return false;
    };
    const auto up = [&] { const int fd = video::connect_to(path.c_str()); return fd >= 0 && !close(fd); };

    // Encodes, and decodes H.264 again
    const auto program = [&](uint32_t seed, bool hevc, uint32_t width, uint32_t height, unsigned frames) {
        vcn::Format f;
        f.width = width, f.height = height, f.hevc = hevc, f.profile = hevc ? 1 : 66, f.bitrate = hevc ? 5000000 : 0;
        video::Client client(nullptr, 0);
        if (!client.open(f, path.c_str())) return false;
        std::vector<uint8_t> stream = client.parameters(), one, shown, last;
        if (stream != vcn::headers(f, true)) return false;
        std::vector<uint8_t> luma(width * height), chroma(width * height / 2);
        for (unsigned n = 0; n < frames; ++n) {
            for (size_t i = 0; i < luma.size(); ++i) luma[i] = uint8_t(i * seed + n + 1);
            for (size_t i = 0; i < chroma.size(); ++i) chroma[i] = uint8_t(i * seed / 3 + n + 1);
            client.put(n % video::kSlots, luma.data(), width, chroma.data(), width);
            bool key = false;
            if (!client.encode(n % video::kSlots, n == 5, one, key) || key != (n == 0 || n == 5)) return false;
            stream.insert(stream.end(), one.begin(), one.end());
            if (key) last = luma, last.insert(last.end(), chroma.begin(), chroma.end());
            shown.insert(shown.end(), last.begin(), last.end());
        }
        const std::string name = dir + "/polaris" + std::to_string(seed);
        if (hevc) return write(name + ".hevc", stream);
        video::AvcStream reader;
        video::DecoderClient decoder(nullptr, 0);
        std::vector<uint8_t> slices, seen;
        uint32_t n = 0;
        for (const auto &units : video::pictures(stream, false)) {
            vcn::Picture p;
            vcn::CodedFormat coded;
            video::Crop crop;
            if (reader.picture(units, p, slices) != video::Stream::READY || !reader.format(coded, crop)) return false;
            if (!n && !decoder.open(coded, path.c_str())) return false;
            const uint32_t slot = n++ % video::kSlots;
            if (!decoder.put(slot, slices) || !decoder.decode(slot, p)) return false;
            const size_t at = seen.size();
            seen.resize(at + width * height * 3 / 2);
            decoder.get(slot, crop, &seen[at], width, &seen[at + width * height], width);
        }
        return n == frames && seen == shown && write(name + ".h264", stream) && write(name + ".nv12", shown);
    };
    bool ok[3] = {};
    if (wait(up)) {
        std::thread a([&] { ok[0] = program(7, false, 330, 242, 140); }), b([&] { ok[1] = program(11, true, 640, 360, 8); });
        ok[2] = program(13, false, 320, 192, 8);
        a.join(), b.join();
    }
    if (!ok[0] || !ok[1] || !ok[2]) g_bad += fail("a stream fails");
    if (!wait([&] { return !c.uvd && !c.vce; }) || !c.messages.count(0x155) || !c.messages.count(0x15b)) g_bad += fail("the blocks go on without streams");
    if (!wait([&] { return !pieces; })) g_bad += fail("the service keeps its RAM without streams");
    if (c.ended != 5 || c.avc != 148 || c.hevc != 8 || c.decoded != 148) g_bad += fail("the counts are wrong");
    for (const uint32_t width : {4096u, 7680u}) { // larger than the blocks take
        vcn::Format f;
        f.width = width, f.height = width == 4096 ? 2320 : 4320, f.hevc = 1;
        video::Client client(nullptr, 0);
        if (client.open(f, path.c_str())) g_bad += fail("too large a picture is taken");
    }
    // A block that hangs ends the service
    {
        vcn::Format f;
        f.width = 640, f.height = 360, f.hevc = 1;
        video::Client client(nullptr, 0);
        std::vector<uint8_t> one;
        bool key = false;
        const bool first = client.open(f, path.c_str()) && client.encode(0, false, one, key);
        c.hang = true;
        if (!first || client.encode(1, false, one, key)) g_bad += fail("a hang is not noticed");
    }
    server.join();
    if (result != 1 || c.uvd || c.vce) g_bad += fail("a hang does not end it");
    c.hang = false;
    // A process that was killed leaves the blocks running
    auto killed = amdgpu::gfx8_video(bus, dir.c_str());
    auto next = amdgpu::gfx8_video(bus, dir.c_str());
    if (!killed || !next) g_bad += fail("it does not start after a kill");
    next.reset(), killed.reset();
    printf(g_bad ? "polaris_video_sim: %d problems\n" : "polaris_video_sim: all good\n", g_bad);
    return g_bad != 0;
}
