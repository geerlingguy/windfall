// SPDX-License-Identifier: MIT
#pragma once
// Shares a card's video encoders and decoders between programs (protocol.hpp), on threads of its own. For cards whose pictures go
// through shared memory. The AMD cards' service is amdgpu/video_server.hpp.
#include "protocol.hpp"

#include <atomic>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace windfall::video {

struct Encoder { // one stream
    static constexpr uint32_t kInputs = 2;
    virtual ~Encoder() = default;
    virtual std::vector<uint8_t> parameter_sets() const = 0; // with start codes
    virtual bool open() = 0;
    // One thread may prepare the next picture while another one has an earlier one encoded, from another input. 0: no picture
    virtual void prepare(uint32_t input, const uint8_t *picture) = 0;
    virtual uint32_t encode_input(uint32_t input, bool key, uint8_t *out, bool &isKey) = 0;
    virtual const std::string &problem() const = 0;
    virtual const vcn::Layout &layout() const = 0;
    virtual uint64_t card_us() const = 0;
};
struct Decoder {
    virtual ~Decoder() = default;
    virtual bool open() = 0;
    virtual bool decode(const uint8_t *slices, const vcn::Picture &picture, uint8_t *out) = 0;
    virtual const std::string &problem() const = 0;
    virtual const vcn::CodedLayout &layout() const = 0;
    virtual uint64_t card_us() const = 0;
};

// Makes sessions. `which`: how many streams there were before. nullptr: the card can't have such a stream
struct Card {
    std::function<std::unique_ptr<Encoder>(uint32_t which, const vcn::Format &)> encoder;
    std::function<std::unique_ptr<Decoder>(uint32_t which, const vcn::CodedFormat &)> decoder;
};

// A card whose EncodeSession and DecodeSession have these functions
template <class Encodes, class Decodes, class Engines, class Memory>
Card card(Engines &engines, const Memory &memory, std::vector<uint8_t> (*sets)(const vcn::Format &)) {
    struct E final : Encoder {
        static_assert(Encodes::kInputs == kInputs);
        const std::vector<uint8_t> sets;
        Encodes s;
        E(Engines &e, const Memory &m, uint32_t which, const vcn::Format &f, std::vector<uint8_t> v) : sets(std::move(v)), s(e, m, which, f) {}
        std::vector<uint8_t> parameter_sets() const override { return sets; }
        bool open() override { return s.open(); }
        void prepare(uint32_t input, const uint8_t *picture) override { s.prepare(input, picture); }
        uint32_t encode_input(uint32_t input, bool key, uint8_t *out, bool &isKey) override { return s.encode_input(input, key, out, isKey); }
        const std::string &problem() const override { return s.problem(); }
        const vcn::Layout &layout() const override { return s.layout(); }
        uint64_t card_us() const override { return s.card_us(); }
    };
    struct D final : Decoder {
        Decodes s;
        D(Engines &e, const Memory &m, uint32_t which, const vcn::CodedFormat &f) : s(e, m, which, f) {}
        bool open() override { return s.open(); }
        bool decode(const uint8_t *slices, const vcn::Picture &picture, uint8_t *out) override { return s.decode(slices, picture, out); }
        const std::string &problem() const override { return s.problem(); }
        const vcn::CodedLayout &layout() const override { return s.layout(); }
        uint64_t card_us() const override { return s.card_us(); }
    };
    return {[&engines, &memory, sets](uint32_t which, const vcn::Format &f) -> std::unique_ptr<Encoder> {
                if constexpr (requires { Encodes::usable(f); })
                    if (!Encodes::usable(f)) return nullptr;
                return std::make_unique<E>(engines, memory, which, f, sets(f));
            },
            [&engines, &memory](uint32_t which, const vcn::CodedFormat &f) -> std::unique_ptr<Decoder> { return std::make_unique<D>(engines, memory, which, f); }};
}

class Service {
public:
    Service(Card card, const char *path); // throws std::runtime_error if it can't listen there
    ~Service();                           // ends all streams

private:
    struct Peer {
        int fd;
        std::atomic<bool> done{false};
        std::thread thread{};
        explicit Peer(int f) : fd(f) {}
    };
    struct Door {
        std::string path;
        int fd;
    };
    void listen();
    bool open_door(const std::string &path);
    void stream(int fd);
    void encode(int fd, const vcn::Format &format);
    void decode(int fd, const vcn::CodedFormat &format);

    const Card card_;
    std::mutex doorMutex_;
    std::vector<Door> doors_; // where it listens; the first is the service's own, others are in the containers of sandboxed apps
    std::atomic<bool> quit_{false};
    std::atomic<uint32_t> streams_{0}; // so far: which engines the next one takes
    std::list<Peer> peers_;
    std::thread thread_;
};

} // namespace windfall::video
