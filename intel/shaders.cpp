// SPDX-License-Identifier: MIT
#include "shaders.hpp"

#include "first_shaders.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace windfall::intel {

namespace {

constexpr uint64_t kHeap = 0x1000000000, kBlocks = 0x2000000000, kBatch = 0x3000000000, kData = 0x4000000000, kScratch = 0x5000000000; // any will do
constexpr uint32_t kHeapBytes = 64 << 10, kBlocksBytes = 64 << 10, kBatchBytes = 4096, kDataBytes = 6 << 20;
constexpr uint32_t kInput = kDataBytes - 4096; // of the second buffer
constexpr uint32_t kStates = kBlocksBytes - 4096; // surface states, in the same memory as the blocks
constexpr uint32_t kSampler = PACO_XE2_FIRST_STATE + sizeof kTextureStates; // and its state after the texture's
constexpr uint64_t kScratchVram = 1ull << 30;       // the card has more than that, and nothing else is there
constexpr uint32_t kScratchBytes = 128 << 20;
constexpr uint32_t kThreadsPerUnit = 8, kUntouched = 0xdeadbeef;

// One address space with everything in it, read and written with one setting of the caches
class Shaders {
public:
    Shaders(Guc &guc, const Details &details, uint32_t mocs)
        : guc_(guc), space_(guc), perCore_(details.unitsPerCore * kThreadsPerUnit), threads_(perCore_ * details.computeCores), mocs_(mocs), heap_(guc.take(kHeapBytes)),
          blocks_(guc.take(kBlocksBytes)), batch_(guc.take(kBatchBytes + Queue::kAhead)), data_(guc.take(kDataBytes)) {
        const uint32_t cache = mocs == PACO_XE2_UNCACHED ? Space::kUncached : Space::kCached;
        space_.map(kHeap, Guc::kVram + heap_, kHeapBytes, cache);
        space_.map(kBlocks, Guc::kVram + blocks_, kBlocksBytes, cache);
        space_.map(kBatch, Guc::kVram + batch_, kBatchBytes + Queue::kAhead);
        space_.map(kData, Guc::kVram + data_, kDataBytes, cache);
        uint32_t borders[48];
        paco_xe2_borders(borders);
        for (uint32_t i = 0; i < 48; i++) set_state(PACO_XE2_BORDERS + i * 4, borders[i]);
        for (uint32_t i = 0; i < 4; i++) set_state(kSampler + i * 4, kSamplerState[i]);
        for (uint32_t s = 0; s < std::size(kTextureStates); s++)
            for (uint32_t i = 0; i < PACO_XE2_SURFACE_DWORDS; i++) {
                uint32_t v = kTextureStates[s][i];
                if (mocs == PACO_XE2_UNCACHED) v = i == 1 ? (v & ~(127u << 24)) | mocs << 25 : i == 5 ? (v & ~(7u << 16)) | 1u << 16 : v; // MOCS, L1 Cache Control
                set_state(PACO_XE2_FIRST_STATE + s * 64 + i * 4, v);
            }
        if (details.usable < kScratchVram + kScratchBytes) fail("too little VRAM");
        space_.map(kScratch, kScratchVram, kScratchBytes, cache);
    }
    const Space &space() const { return space_; }
    uint32_t data(uint32_t at) { return guc_.word(data_ + at * 4); }
    void set_data(uint32_t at, uint32_t value) { guc_.set_word(data_ + at * 4, value); }

    // A texel of the texture
    void set_texel(uint32_t x, uint32_t y, uint32_t layer, uint32_t level, uint32_t value) { guc_.set_word(data_ + texel(x, y, layer, level), value); }
    uint32_t get_texel(uint32_t x, uint32_t y, uint32_t layer, uint32_t level) { return guc_.word(data_ + texel(x, y, layer, level)); }

    uint64_t second = kData + kInput; // where the second buffer is
    uint32_t clock = 0; // the highest that was seen during a run, in MHz
    // Microseconds from the submission to the end
    template <size_t N> uint64_t run(Queue &queue, const uint32_t (&file)[N], const uint32_t (&grid)[3]) {
        paco_header h;
        memcpy(&h, file, sizeof h);
        constexpr uint32_t header = sizeof h / 4;
        if (h.magic != PACO_MAGIC || h.version != PACO_VERSION || h.gfx != PACO_XE2 || N != header + h.code_dw || N * 4 > kHeapBytes - 4096) fail("not a kernel for this card");
        if (uint64_t(h.scratch_bytes_per_wave) * PACO_XE2_SCRATCH_THREADS > kScratchBytes) fail("the kernel needs too much scratch memory");
        for (uint32_t i = 0; i < h.code_dw; i++) guc_.set_word(heap_ + i * 4, file[header + i]);
        paco_xe2_grid g{};
        for (int d = 0; d < 3; d++) g.groups[d] = (grid[d] + h.local[d] - 1) / h.local[d], g.partial[d] = grid[d] % h.local[d];
        uint32_t w[PACO_XE2_SETUP_DWORDS], at = batch_, block = 0;
        const auto add = [&](const uint32_t *words, uint32_t n) {
            if (at + n * 4 > batch_ + kBatchBytes) fail("too many commands");
            for (uint32_t i = 0; i < n; i++) guc_.set_word(at, words[i]), at += 4;
        };
        if (h.scratch_bytes_per_wave) {
            uint32_t state[PACO_XE2_SURFACE_DWORDS];
            paco_xe2_scratch(state, kScratch, h.scratch_bytes_per_wave, mocs_);
            for (uint32_t i = 0; i < PACO_XE2_SURFACE_DWORDS; i++) guc_.set_word(blocks_ + kStates + PACO_XE2_SCRATCH + i * 4, state[i]);
        }
        paco_xe2_setup(w, kHeap, kBlocks + kStates, h.scratch_bytes_per_wave ? PACO_XE2_SCRATCH : 0, threads_, mocs_);
        add(w, PACO_XE2_SETUP_DWORDS);
        for (uint32_t i = 0; i < paco_xe2_launches(&g); i++) {
            const paco_xe2_launch l = paco_xe2_part(&g, &h, i);
            const paco_nv_args a = paco_xe2_args(&g, &l, &h, kHeap);
            uint32_t words[64], walker[PACO_XE2_WALKER_DWORDS];
            const uint32_t table[] = {uint32_t(kData), uint32_t(kData >> 32), kInput, 0, uint32_t(second), uint32_t(second >> 32), kDataBytes - kInput, 0};
            memset(words, 0, sizeof words);
            memcpy(words, &a, sizeof a);
            if (!h.texture_mask) {
                memcpy(words + sizeof a / 4, table, sizeof table);
            } else { // one buffer or none, the texture, and the kernel's own sampler if it has one
                if (h.buffer_mask) memcpy(words + sizeof a / 4, table, PACO_TABLE_ENTRY_BYTES);
                uint32_t *const texture = words + (sizeof a + paco_texture_offset(&h, 0)) / 4;
                texture[0] = PACO_XE2_FIRST_STATE, texture[1] = kTextureLevels;
                words[(sizeof a + paco_table_bytes(&h)) / 4] = kSampler;
            }
            for (uint32_t k = 0; k < std::size(words); k++) guc_.set_word(blocks_ + block + k * 4, words[k]);
            paco_xe2_walker(walker, &h, &l, 0, kBlocks + block, perCore_, mocs_);
            add(walker, PACO_XE2_WALKER_DWORDS);
            block += 256;
        }
        paco_xe2_wait(w);
        add(w, PACO_XE2_WAIT_DWORDS);
        const uint32_t end[] = {0xau << 23, 0}; // MI_BATCH_BUFFER_END
        add(end, 2);
        guc_.word(at - 4); // all of it has arrived
        const uint64_t begin = guc_.bus().now_us();
        queue.submit(kBatch);
        while (!queue.done() && guc_.bus().now_us() - begin < 100000) clock = std::max(clock, Clocks::now(guc_.bus()));
        queue.wait(5000000);
        return guc_.bus().now_us() - begin;
    }

private:
    static uint32_t texel(uint32_t x, uint32_t y, uint32_t layer, uint32_t level) {
        const Level &l = kTexture[level];
        return uint32_t(kTextureAddress - kData) + l.offset + layer * l.layerBytes + y * l.pitch + x * 4;
    }
    void set_state(uint32_t at, uint32_t value) { guc_.set_word(blocks_ + kStates + at, value); }
    Guc &guc_;
    Space space_;
    const uint32_t perCore_, threads_, mocs_, heap_, blocks_, batch_, data_;
};

uint32_t steps(uint32_t i) {
    constexpr int32_t table[] = {3, 1415926, -5, 35897, 932384, -6264, 33832, 795};
    uint32_t k = 0;
    for (uint32_t n = i + 1; n != 1; k++) n = n & 1 ? 3 * n + 1 : n >> 1;
    return k + uint32_t(table[i & 7]);
}

uint32_t scrambled(uint32_t i) {
    uint32_t a[64];
    for (uint32_t k = 0; k < 64; k++) a[k] = i * 31 + k;
    for (uint32_t r = 0; r < 200; r++) a[(i + r * 7) % 64] += a[(i + r * 7 + 13) % 64] ^ r;
    return a[i % 64];
}

// The matrix product of multiply.py: weights are whole 64ths, so that every sum is exact
constexpr uint32_t kSample = 997; // checks every so many of its results
constexpr uint32_t kRows = 1024, kColumns = 512, kLength = 1024, kLayers = 32;
constexpr uint32_t kWeights = (2 << 20) / 4, kActivations = (3 << 20) / 4; // words in front of them
uint32_t nibble(uint32_t row, uint32_t k) { return (row * 7 + k * 5 + k / 64) % 16; }          // a weight's 4 bits
uint32_t scale(uint32_t row, uint32_t k) { return 1 + (row + k / 32) % 3; }                     // and its group's
uint32_t lowest(uint32_t row, uint32_t k) { return (row * 3 + k / 32) % 32; }
float activation(uint32_t column, uint32_t k) { return float(int((column * 7 + k * 3) % 9) - 4); }

// Word i of a row, as ggml's block_q4_K has it: the two scales as 16-bit floats, 8 scales and 8 minima of 6 bits, 256 weights
uint32_t weights_word(uint32_t row, uint32_t i) {
    const uint32_t block = i / 36 * 256, w = i % 36;
    if (!w) return 0x24002400; // 1/64
    uint32_t v = 0;
    for (uint32_t b = 0; b < 4; b++) {
        uint32_t byte;
        if (w < 4) {
            const uint32_t n = (w - 1) * 4 + b, j = n % 4;
            const auto s = [&](uint32_t g) { return scale(row, block + g * 32); };
            const auto m = [&](uint32_t g) { return lowest(row, block + g * 32); };
            byte = n < 4 ? s(j) | (s(j + 4) >> 4) << 6 : n < 8 ? m(j) | (m(j + 4) >> 4) << 6 : (s(j + 4) & 15) | (m(j + 4) & 15) << 4;
        } else {
            const uint32_t n = (w - 4) * 4 + b, k = block + n / 32 * 64 + n % 32;
            byte = nibble(row, k) | nibble(row, k + 32) << 4;
        }
        v |= byte << 8 * b;
    }
    return v;
}

float product(uint32_t row, uint32_t column) {
    float sum = 0;
    for (uint32_t k = 0; k < kLength; k++) sum += (float(scale(row, k) * nibble(row, k)) - float(lowest(row, k))) * activation(column, k);
    return sum / 64;
}

} // namespace

std::vector<std::string> first_shaders(Guc &guc, const Details &details) {
    std::vector<std::string> lines;
    uint32_t id = 1;
    for (const uint32_t mocs : {PACO_XE2_UNCACHED, PACO_XE2_CACHED}) {
        Shaders shaders(guc, details, mocs);
        for (const Engine &e : guc.engines()) {
            if (e.kind != 0 && e.kind != 4) continue;
            Queue queue(guc, e, id++, shaders.space());
            uint32_t ran = 0;
            // want(i): what the i-th of the n words should be. The ones behind them must stay as they were
            const auto test = [&](const char *name, const auto &kernel, const uint32_t(&grid)[3], uint32_t n, const auto &want) {
                for (uint32_t i = 0; i < n + 64; i++) shaders.set_data(i, i < n ? kUntouched : ~kUntouched);
                shaders.run(queue, kernel, grid);
                for (uint32_t i = 0; i < n + 64; i++) {
                    const uint32_t is = shaders.data(i), should = i < n ? want(i) : ~kUntouched;
                    if (is == should) continue;
                    uint32_t wrong = 0;
                    for (uint32_t k = i; k < n + 64; k++) wrong += shaders.data(k) != (k < n ? want(k) : ~kUntouched);
                    fail("%s on the %s engine, %s: word %u is 0x%08x instead of 0x%08x%s, %u of %u wrong", name, e.name, mocs == PACO_XE2_CACHED ? "cached" : "uncached", i, is, should,
                         is == kUntouched ? " (never written)" : "", wrong, n);
                }
                ran++;
            };
            test("one threadgroup", kNumbers, {64, 1, 1}, 64, [](uint32_t i) { return i * 3 + 7; });
            test("numbers", kNumbers, {8192, 1, 1}, 8192, [](uint32_t i) { return i * 3 + 7; });
            test("a partial threadgroup", kNumbers, {8192 + 37, 1, 1}, 8192 + 37, [](uint32_t i) { return i * 3 + 7; });
            const auto places = [](uint32_t x, uint32_t y) {
                return [=](uint32_t i) {
                    const uint32_t at[] = {i % x, i / x % y, i / x / y};
                    return at[0] % 8 | (at[1] % 4) << 5 | (at[2] % 2) << 10 | at[0] / 8 << 15 | at[1] / 4 << 20 | at[2] / 2 << 25;
                };
            };
            test("places", kPlaces, {32, 16, 8}, 32 * 16 * 8, places(32, 16));
            test("places with partial threadgroups", kPlaces, {37, 23, 11}, 37 * 23 * 11, places(37, 23)); // eight launches
            test("threadgroup memory", kShared, {8192, 1, 1}, 8192, [](uint32_t i) { return (i / 64 * 64 + 63 - i % 64) * 5 + 1; });
            test("waiting twice", kWaits, {8192, 1, 1}, 8192, [](uint32_t i) { return (i / 256 * 256 + 255 - i % 256) * 5 + 1; });
            test("loops", kSteps, {8192, 1, 1}, 8192, steps);
            test("counting", kCount, {4096, 1, 1}, 4097, [](uint32_t i) { return i ? std::bit_cast<uint32_t>(float(i - 1) * 0.5f + 1.25f) : kUntouched + 4096; });
            test("scratch memory", kPrivate, {65536, 1, 1}, 65536, scrambled); // enough for every thread of the card
            test("the matrix unit", kMatrix, {32 * 64, 1, 1}, 128 * 64, [](uint32_t i) {
                const int g = int(i / 128), r = int(i % 128 / 16), n = int(i % 16);
                int sum = r;
                for (int k = 0; k < 16; k++) sum += ((r * 16 + k) % 7 - 3) * ((k * 5 + n * 3 + g) % 11 - 5);
                return std::bit_cast<uint32_t>(float(sum));
            });
            constexpr uint32_t kTexels = kTextureWidth * kTextureHeight * kTextureLayers;
            static_assert(kTextureAddress >= kData + (kTexels * 2 + 64) * 4 && kTextureAddress + kTextureBytes <= kData + kInput);
            const auto each = [](const auto &f) {
                for (uint32_t i = 0; i < kTexels; i++) f(i % kTextureWidth, i / kTextureWidth % kTextureHeight, i / (kTextureWidth * kTextureHeight));
            };
            each([&](uint32_t x, uint32_t y, uint32_t z) {
                shaders.set_texel(x, y, z, 0, kUntouched);
                if (x < kTextureWidth / 2 && y < kTextureHeight / 2) shaders.set_texel(x, y, z, 1, (x * 3 + 1) | (y * 5 + 2) << 8 | (z + 77) << 16 | 0xffu << 24);
            });
            shaders.run(queue, kPaint, {kTextureWidth, kTextureHeight, kTextureLayers});
            each([&](uint32_t x, uint32_t y, uint32_t z) {
                const uint32_t is = shaders.get_texel(x, y, z, 0), should = x | y << 8 | z << 16 | 0xffu << 24;
                if (is != should) fail("writing a texture on the %s engine, %s: texel %u, %u, %u is 0x%08x instead of 0x%08x", e.name, mocs == PACO_XE2_CACHED ? "cached" : "uncached", x, y, z, is, should);
            });
            ran++;
            test("reading a texture", kLook, {kTextureWidth, kTextureHeight, kTextureLayers}, kTexels * 2, [](uint32_t i) {
                const uint32_t x = i / 2 % kTextureWidth, y = i / 2 / kTextureWidth % kTextureHeight, z = i / 2 / (kTextureWidth * kTextureHeight);
                if (i % 2) return (x / 2 * 3 + 1) * 2 | (y / 2 * 5 + 2) << 10 | (z + 77) << 20 | 3u << 30;
                return std::min(x * 2 + 1, kTextureWidth * 2 - 2) | y << 10 | z << 20 | 3u << 30;
            });
            // For the speed
            shaders.set_data(kInput / 4, std::bit_cast<uint32_t>(1.0f));
            shaders.set_data(kInput / 4 + 1, std::bit_cast<uint32_t>(1.0f));
            constexpr uint32_t kThreads = 65536;
            const auto speed = [&](const char *name, const auto &kernel, float want, double operations) { // of each thread. Returns 10^12 a second
                uint64_t us = ~0ull, all = 0;
                for (int i = 0; i < 50 && all < 100000; i++) { // the clock takes a while to go up
                    const uint64_t took = std::max<uint64_t>(shaders.run(queue, kernel, {kThreads, 1, 1}), 1);
                    us = std::min(us, took), all += took;
                }
                for (uint32_t i = 0; i < kThreads; i++)
                    if (shaders.data(i) != std::bit_cast<uint32_t>(want))
                        fail("%s on the %s engine: word %u is 0x%08x instead of 0x%08x", name, e.name, i, shaders.data(i), std::bit_cast<uint32_t>(want));
                ran++;
                return kThreads * operations / double(us) / 1e6;
            };
            const double plain = speed("speed", kSpeed, 8 * 16384.0f + 28, 8.0 * 2 * 16384);
            const double matrix = speed("speed of the matrix unit", kProducts, 2 * 16384.0f + 1, 2.0 * 1024 * 8 * 16 * 16 * 2 / 32);
            // llama.cpp's: 1024 rows of q4_K weights times 512 columns
            for (uint32_t i = 0; i < kRows * kLength / 256 * 36; i++) shaders.set_data(kWeights + i, weights_word(i / (kLength / 256 * 36), i % (kLength / 256 * 36)));
            for (uint32_t i = 0; i < kColumns * kLength; i++) shaders.set_data(kActivations + i, std::bit_cast<uint32_t>(activation(i / kLength, i % kLength)));
            for (uint32_t i = 0; i < kRows * kColumns; i += kSample) shaders.set_data(i, kUntouched);
            uint64_t fastest = ~0ull;
            uint64_t all = 0;
            for (int i = 0; i < 50 && all < 100000; i++) {
                const uint64_t took = std::max<uint64_t>(shaders.run(queue, kMultiply, {kColumns / 128 * 1024, kRows / 256, kLayers}), 1);
                fastest = std::min(fastest, took), all += took;
            }
            for (uint32_t i = 0; i < kRows * kColumns; i += kSample) {
                const float is = std::bit_cast<float>(shaders.data(i)), should = product(i % kRows, i / kRows);
                if (is != should) fail("llama.cpp's matrix product on the %s engine: row %u, column %u is %g instead of %g", e.name, i % kRows, i / kRows, double(is), double(should));
            }
            ran++;
            test("llama.cpp's product with a vector", kVector, {kRows / 8 * 64, 1, 1}, kRows, [](uint32_t i) { return std::bit_cast<uint32_t>(product(i, 0)); });
            // The same with rows of 4096 weights, for the speed: whatever is in the memory for scratch
            const auto stream = [&](const auto &kernel, uint32_t row, uint32_t rows) { // GB/s
                constexpr uint32_t kTimes = 8;
                const uint32_t groups = kScratchBytes / (row * rows);
                shaders.second = kScratch;
                uint64_t us = ~0ull, all = 0;
                for (int i = 0; i < 50 && all < 100000; i++) {
                    const uint64_t took = std::max<uint64_t>(shaders.run(queue, kernel, {groups * 64, kTimes, 1}), 1);
                    us = std::min(us, took), all += took;
                }
                shaders.second = kData + kInput;
                return double(groups) * row * rows * kTimes / double(us) / 1e3;
            };
            const double q4 = stream(kStreamq4, 2304, 8), q6 = stream(kStreamq6, 3360, 8), q8 = stream(kStreamq8, 4352, 16);
            const double llama = 2.0 * kRows * kColumns * kLength * kLayers / double(fastest) / 1e6;
            char line[320];
            snprintf(line, sizeof line, "%s, %s: %u shaders right, %.2f TFLOPS, matrix unit %.2f TFLOPS, llama.cpp's matrix product %.2f TFLOPS, its products with a vector %.0f, %.0f and %.0f GB/s (q4_K, q6_K, q8_0), at up to %u MHz", e.name, mocs == PACO_XE2_CACHED ? "cached" : "uncached", ran, plain, matrix, llama, q4, q6, q8, shaders.clock);
            lines.push_back(line);
        }
    }
    return lines;
}

Storm::Storm(Guc &guc, const Details &details, const char *how) : guc_(guc), moved_(guc.bus().now_us()), hz_(details.clock) {
    const auto is = [&](const char *word) { return strstr(how, word) != nullptr; };
    const Engine *engine = nullptr;
    for (const Engine &e : guc.engines())
        if (!engine && e.kind == (is("compute") ? 4u : 0u)) engine = &e;
    if (!engine) fail("no such engine");
    constexpr uint32_t kCode = 4096, kArgs = 16 << 10, kCommands = 32 << 10, kTimes = 60 << 10, kOut = 64 << 10, kAll = 1 << 20;
    memory_ = guc.take(kAll);
    space_ = std::make_unique<Space>(guc);
    space_->map(kHeap, Guc::kVram + memory_, kAll, Space::kCached);
    queue_ = std::make_unique<Queue>(guc, *engine, 2, *space_); // Shared has 1
    const uint32_t perCore = details.unitsPerCore * kThreadsPerUnit;
    for (uint32_t i = 0; i < kAll; i += 4) guc.set_word(memory_ + i, 0);
    // at 0 the heap of states, which these kernels don't use
    paco_header h[3];
    const uint32_t *const files[] = {kWaits, kShared, kNumbers};
    uint32_t code[3], end = kCode;
    for (int k = 0; k < 3; k++) {
        memcpy(&h[k], files[k], sizeof h[k]);
        code[k] = end;
        for (uint32_t i = 0; i < h[k].code_dw; i++) guc.set_word(memory_ + end + i * 4, files[k][sizeof h[k] / 4 + i]);
        end += (h[k].code_dw * 4 + 1024 + 63) & ~63u; // the engines read ahead
        if (end > kArgs) fail("too much code");
    }
    uint32_t at = kCommands, block = kArgs;
    const auto add = [&](const uint32_t *w, uint32_t n) { for (uint32_t i = 0; i < n; i++) guc.set_word(memory_ + at, w[i]), at += 4; };
    const auto time = [&](uint32_t where) {
        uint32_t w[PACO_XE2_WAIT_DWORDS];
        paco_xe2_wait(w);
        add(w, PACO_XE2_WAIT_DWORDS);
        w[1] |= 3u << 14 | 1u << 7;
        w[2] = uint32_t(kHeap + where), w[3] = uint32_t((kHeap + where) >> 32);
        add(w, PACO_XE2_WAIT_DWORDS);
    };
    uint32_t w[PACO_XE2_SETUP_DWORDS];
    paco_xe2_setup(w, kHeap, kHeap, 0, perCore * details.computeCores, PACO_XE2_CACHED);
    time(kTimes);
    add(w, PACO_XE2_SETUP_DWORDS);
    // kernel and threadgroups, in the order of the jobs that hung
    constexpr uint32_t kLaunches[][2] = {{1, 16}, {0, 4}, {0, 9}, {2, 1}, {2, 1}, {1, 256}, {1, 16}, {2, 1}, {0, 32}, {2, 32}, {1, 1}, {0, 1}, {1, 256}, {2, 4}, {0, 9}, {1, 512}};
    uint32_t limit = ~0u;
    for (const auto &[which, groups] : kLaunches) {
        if (is("still")) break;
        const uint32_t k = is("plain") ? 2 : which;
        if (is("limits") && limit != (k == 2 ? 0u : 2u)) { // Max 8 threads, Max 32 behind depth tests: 8 is the most that one of these has
            limit = k == 2 ? 0 : 2;
            const uint32_t mode[] = {3u << 29 | 1u << 24 | 5u << 16 | 1, (7u << 7 | 3u << 3 | 7u) << 16 | limit << 7 | (limit ? 1u << 3 : 0), 0xffffu << 16 | 1u << 6};
            uint32_t wait[PACO_XE2_WAIT_DWORDS];
            paco_xe2_wait(wait);
            add(wait, PACO_XE2_WAIT_DWORDS);
            add(mode, 3);
        }
        const paco_xe2_grid g = {{groups, 1, 1}, {}};
        const paco_xe2_launch l = paco_xe2_part(&g, &h[k], 0);
        const paco_nv_args a = paco_xe2_args(&g, &l, &h[k], kHeap + code[k]);
        uint32_t words[64] = {}, walker[PACO_XE2_WALKER_DWORDS], next[PACO_XE2_WAIT_DWORDS];
        const uint32_t table[] = {uint32_t(kHeap + kOut), uint32_t(kHeap >> 32), kAll - kOut, 0};
        memcpy(words, &a, sizeof a);
        memcpy(words + sizeof a / 4, table, sizeof table);
        for (uint32_t i = 0; i < std::size(words); i++) guc.set_word(memory_ + block + i * 4, words[i]);
        paco_xe2_walker(walker, &h[k], &l, code[k], kHeap + block, perCore, PACO_XE2_CACHED);
        if (is("progress")) walker[24] |= 1u << 13;
        if (is("alone") && h[k].lds_bytes) walker[26] = paco_xe2_shared_room(h[k].lds_bytes, perCore * 32, perCore);
        add(walker, PACO_XE2_WALKER_DWORDS);
        paco_xe2_next(next);
        if (!is("free")) add(next, PACO_XE2_WAIT_DWORDS);
        block += 256;
    }
    time(kTimes + 8);
    jump_ = at;
    const uint32_t again[] = {0x31u << 23 | 1u << 8 | 1u, uint32_t(kHeap + kCommands), uint32_t((kHeap + kCommands) >> 32), 0xau << 23, 0}; // MI_BATCH_BUFFER_START, and its end
    add(again, std::size(again));
    if (at + Queue::kAhead > kTimes) fail("too many commands");
    guc.word(at - 4);
    queue_->submit(kHeap + kCommands);
}

std::string Storm::look() {
    const auto time = [&](uint32_t i) { return uint64_t(guc_.word(memory_ + (60 << 10) + i * 8 + 4)) << 32 | guc_.word(memory_ + (60 << 10) + i * 8); };
    const uint64_t is = time(1), now = guc_.bus().now_us();
    if (is != last_) {
        const uint64_t since = now - moved_, before = time(0);
        last_ = is, moved_ = now, rounds_++;
        char t[120];
        snprintf(t, sizeof t, "storm: goes on, seen %llu times, %llu us since the last look, a round of %.0f us", (unsigned long long)rounds_, (unsigned long long)since,
                 is > before ? double(is - before) * 1e6 / double(hz_) : 0.0);
        return t;
    }
    if (now - moved_ > 2000000) {
        Bus &bus = guc_.bus();
        const uint32_t base = engine().base;
        const uint64_t at = bus.rd32(base + 0x74) | uint64_t(bus.rd32(base + 0x5c)) << 32;
        uint32_t walkers = 0;
        for (uint64_t p = kHeap + (32 << 10); p < at && p < kHeap + (60 << 10); p += 4) walkers += guc_.word(memory_ + uint32_t(p - kHeap)) == 0x72080026;
        fail("the storm stands still at 0x%llx, behind launch %u of its round, command 0x%08x, INSTDONE 0x%08x, SC_INSTDONE 0x%08x", (unsigned long long)at, walkers, bus.rd32(base + 0x68), bus.rd32(base + 0x6c),
             bus.rd32(0x7100));
    }
    return {};
}

void Storm::end() {
    guc_.set_word(memory_ + jump_, 0xau << 23); // MI_BATCH_BUFFER_END
    guc_.word(memory_ + jump_);
}

} // namespace windfall::intel
