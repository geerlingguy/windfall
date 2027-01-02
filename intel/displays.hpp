// SPDX-License-Identifier: MIT
// The display engine and a copy engine of a Battlemage card, for the desktop on several monitors (displays/).
#pragma once
#include "display.hpp"
#include "share.hpp"
#include "../displays/card.hpp"

#include <cstring>
#include <map>
#include <memory>
#include <utility>

namespace windfall::intel {

class Heads final : public displays::Heads {
public:
    static_assert(kMost == Display::kHeads);
    Heads(Display &display, Bus &bus) : d_(display), bus_(bus) {}
    std::vector<displays::Output> monitors(uint32_t leave) override {
        std::vector<displays::Output> all;
        for (const Display::Output &o : d_.outputs(leave)) {
            if (!o.connected || !o.monitorKnown) continue;
            displays::Output to{o.id, !o.displayPort, o.displayPort && !o.sink.adapter, o.name(), o.monitor, {}, {}};
            memcpy(to.edid, o.edid, sizeof to.edid);
            for (const Mode &m : o.monitor.modes)
                if (o.can_send(m)) to.modes.push_back(m);
            all.push_back(std::move(to));
            known_[o.id] = o;
        }
        return all;
    }
    bool connected(const displays::Output &o) override { return d_.connected(known_.at(o.id)); }
    bool same_monitor(const displays::Output &o) override { return d_.same_monitor(known_.at(o.id)); }
    uint32_t changed(uint32_t head) override { return d_.changed(head); }
    bool tells() const override { return true; }
    void draw_black(const displays::Picture &p) override {
        for (uint64_t at = 0; at < uint64_t(p.pitch) * p.height; at += 4) bus_.set_vram32(p.vram + at, 0xff000000);
    }
    void show(const displays::Output &o, const Mode &m, const displays::Picture &p, uint32_t head) override { d_.show(known_.at(o.id), m, ours(p), head); }
    bool flip(const displays::Picture &p, uint32_t head) override { return d_.flip(ours(p), head); }
    bool settled(uint32_t head) override { return d_.settled(head); }
    void pointer_image(uint64_t vram, uint32_t head) override { d_.pointer_image(vram, head); }
    bool pointer(bool on, int32_t x, int32_t y, uint32_t head) override { return d_.pointer(on, x, y, head); }
    void hide(uint32_t head) override { d_.hide(head); }
    void standby(const displays::Output &o) override { d_.standby(known_.at(o.id)); }
    bool sound(uint32_t head) const override { return d_.sound(head); }
    bool lost(const displays::Output &o) override { return d_.lost(known_.at(o.id)); }
    DpLink link(uint32_t head) const override { return d_.link(head); }

private:
    static Display::Picture ours(const displays::Picture &p) { return {p.vram, p.width, p.height, p.pitch}; }
    Display &d_;
    Bus &bus_;
    std::map<uint32_t, Display::Output> known_; // by id, as monitors() last found it
};

// One of its own context on a copy engine, which runs beside the programs' work. Its space has the pictures, and the machine's memory as host() says
class Copier final : public displays::Copier {
public:
    // vram, bytes: where the pictures are, in whole 2 MiB. Before Shared::handoff(). id: a context's that nobody else has
    Copier(Guc &guc, uint32_t id, uint64_t vram, uint64_t bytes) : guc_(guc), space_(with(guc, vram, bytes)), commands_(guc.take(kCommandBytes + Queue::kAhead, 4096)) {
        space_.map(kCommands, Guc::kVram + commands_, kCommandBytes + Queue::kAhead);
        for (const Engine &e : guc.engines())
            if (e.kind == 3 && !queue_) queue_ = std::make_unique<Queue>(guc, e, id, space_);
        if (!queue_) fail("the card has no copy engine");
        start(); // the GuC takes it up with a first job
        queue_->wait(1000000);
    }
    void through(std::function<void(uint32_t)> kernel) { queue_->through(std::move(kernel)); }
    uint64_t vram(uint64_t offset) const override { return Shared::kAddress + offset; }
    uint64_t host(Host what, uint64_t bus, uint64_t size) override {
        const uint64_t from = bus & ~(kPage - 1), end = (bus + size + kPage - 1) & ~(kPage - 1);
        if (!bus || !size || end - from > (what == Host::Pointer ? kMostPointer : what == Host::Target ? kStep : kMostPicture)) return 0;
        Range *const all = ranges_ + (what == Host::Pointer ? kEach : 0), *oldest = all;
        for (Range *r = all; r < all + kEach; r++) {
            if (r->from == from && r->size >= end - from) return r->used = ++uses_, address(r) + (bus - from);
            if (r->used < oldest->used) oldest = r;
        }
        space_.point(address(oldest), from, end - from, Space::kHost);
        *oldest = {from, end - from, ++uses_};
        return address(oldest) + (bus - from);
    }
    void rows(uint64_t from, uint32_t fromPitch, uint64_t to, uint32_t toPitch, uint32_t bytes, uint32_t count) override { rows(from, fromPitch, to, toPitch, bytes, count, Tiled::None); }
    // What is in tiles of 4 KiB (Tile4), as the video engines have it. emit_copy in xe_migrate.c, prepare_blit in i915_gem_client_blt.c
    enum class Tiled { None, From, To };
    void rows(uint64_t from, uint32_t fromPitch, uint64_t to, uint32_t toPitch, uint32_t bytes, uint32_t count, Tiled tiled) {
        constexpr uint32_t XY_FAST_COPY_BLT = 2u << 29 | 0x42 << 22, kLinear32 = 3 << 24, kMocs = 3 << 20;
        if (fromPitch > INT16_MAX || toPitch > INT16_MAX || bytes % 4 || count > INT16_MAX) fail("can't copy %u rows of %u bytes, %u and %u apart", count, bytes, fromPitch, toPitch);
        if (!words_.empty()) put({0x26u << 23 | 2, 0, 0, 0}); // MI_FLUSH_DW: the one before is done
        const bool source = tiled == Tiled::From, target = tiled == Tiled::To;
        put({XY_FAST_COPY_BLT | 8 | (source ? 2u << 20 : 0) | (target ? 2u << 13 : 0), kLinear32 | (source ? 1u << 31 : 0) | (target ? 1u << 30 : 0) | (target ? toPitch / 4 : toPitch) | kMocs,
             0, count << 16 | bytes / 4, uint32_t(to), uint32_t(to >> 32), 0, (source ? fromPitch / 4 : fromPitch) | kMocs, uint32_t(from), uint32_t(from >> 32)});
    }
    void start() override {
        put({0xau << 23}); // MI_BATCH_BUFFER_END
        if (words_.size() * 4 > kCommandBytes) fail("too many copies at once");
        for (uint32_t i = 0; i < words_.size(); i++) guc_.set_word(commands_ + i * 4, words_[i]);
        words_.clear();
        queue_->submit(kCommands);
        runs_ = true;
    }
    bool done() override {
        if (runs_ && queue_->done()) runs_ = false;
        return !runs_;
    }
    uint64_t now_us() override { return guc_.bus().now_us(); }

private:
    static constexpr uint64_t kPage = 4096, kCommands = 1ull << 32, kRanges = 1ull << 44, kStep = 64 << 20;
    static constexpr uint32_t kCommandBytes = 4096, kEach = 4; // framebuffers that stay mapped
    struct Range { uint64_t from = 0, size = 0, used = 0; };
    static Space with(Guc &guc, uint64_t vram, uint64_t bytes) {
        Space s(guc);
        s.map(Shared::kAddress + vram, vram, bytes);
        return s;
    }
    uint64_t address(const Range *r) const { return kRanges + uint64_t(r - ranges_) * kStep; }
    void put(std::initializer_list<uint32_t> w) { words_.insert(words_.end(), w); }
    static_assert(kMostPicture <= kStep && kMostPointer <= kStep);
    Guc &guc_;
    Space space_;
    const uint32_t commands_;
    std::unique_ptr<Queue> queue_;
    std::vector<uint32_t> words_;
    Range ranges_[2 * kEach];
    uint64_t uses_ = 0;
    bool runs_ = false;
};

// Copies rows from one place to another and from there on, before the card is anyone else's. Throws Error when a pixel is wrong
inline void test_copier(Guc &guc, uint64_t vram) { // 2 MiB of it
    constexpr uint32_t kFrom = 1984, kTo = 2304, kWidth = 477 * 4, kRows = 200, kOffset = 64, kStep = 512 << 10;
    Bus &bus = guc.bus();
    Copier c(guc, 2, vram, 2 << 20);
    const auto pixel = [](uint32_t i) { return i * 0x9e3779b1u; };
    for (uint32_t i = 0; i < 2 * kStep; i += 4) bus.set_vram32(vram + i, pixel(i)), bus.set_vram32(vram + 2 * kStep + i, 0);
    c.rows(c.vram(vram + kOffset), kFrom, c.vram(vram + 2 * kStep), kTo, kWidth, kRows);
    c.rows(c.vram(vram + 2 * kStep), kTo, c.vram(vram + 3 * kStep), kTo, kWidth, kRows);
    c.start();
    for (const uint64_t begin = bus.now_us(); !c.done();)
        if (bus.now_us() - begin > 1000000) fail("the copies don't end");
    for (const uint32_t to : {2 * kStep, 3 * kStep})
        for (uint32_t i = 0; i < kTo * (kRows + 1); i += 4) {
            const uint32_t row = i / kTo, x = i % kTo, want = row < kRows && x < kWidth ? pixel(kOffset + row * kFrom + x) : 0, is = bus.vram32(vram + to + i);
            if (is != want) fail("a copy has 0x%08x instead of 0x%08x at %u in row %u", is, want, x, row);
        }
}

} // namespace windfall::intel
