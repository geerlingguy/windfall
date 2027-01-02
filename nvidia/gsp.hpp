// SPDX-License-Identifier: MIT
// Starts the GSP firmware of an Nvidia GA10x (RTX 30 series), AD10x (RTX 40 series) or GB20x card (Blackwell) from user space, and stops it again.
// The card's own firmware then runs clocks, power and memory; everything after this is messages to it.
// The steps follow nouveau (Linux, MIT): fwsec.c, tu102.c, ga102.c and ad102.c in nvkm/subdev/gsp, rm/r535/rpc.c, rm/r570/gsp.c;
// for Blackwell gh100.c there and in nvkm/subdev/fsp.
#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace windfall::nvidia {

namespace abi { struct FspBoot; }
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] void fail(const char *format, ...) __attribute__((format(printf, 1, 2)));

// Host memory the card can reach. Addresses hold for one 4 KiB page; a piece of up to 2 MiB is contiguous.
struct Memory {
    uint8_t *cpu = nullptr;
    size_t size = 0;
    std::vector<uint64_t> pages; // the address the card uses, per 4 KiB
    uint64_t address(size_t offset = 0) const { return pages.at(offset >> 12) + (offset & 0xfff); }
};

struct Bus {
    virtual ~Bus() = default;
    virtual uint32_t rd32(uint32_t reg) = 0;
    virtual void wr32(uint32_t reg, uint32_t value) = 0;
    virtual uint64_t now_us() = 0;
    virtual void delay_us(uint32_t us) = 0;
    virtual void barrier() = 0;            // between host memory and registers, both ways
    // Writes the CPU's cached copy of host memory back and drops it: after the CPU wrote what the card reads, and before the
    // CPU reads what the card wrote. Only where the card's DMA doesn't see the caches (the Pi 5). Whole lines of 64 bytes
    virtual void sync(const void *, size_t) {}
    virtual Memory alloc(size_t size) = 0; // zeroed, page aligned, stays until the bus goes away
    virtual void log(const std::string &line) = 0;
    virtual bool reset() { return false; } // the whole card, over PCI. False: this host can't, or it failed
    // The CPU's window into VRAM, once Compute::share() has set it up
    virtual uint64_t bar1_size() { return 0; }
    virtual uint32_t bar1_rd32(uint64_t) { return ~0u; }
    virtual void bar1_wr32(uint64_t, uint32_t) {}
};

struct PciInfo {
    uint64_t bar0 = 0, bar1 = 0, bar3 = 0; // registers, VRAM, instance memory. If the registers' address has 64 bits, the others come one later
    uint32_t id = 0, subsystem = 0;        // (device << 16) | vendor
    uint8_t revision = 0;
    uint16_t busDevFn = 0;
    uint8_t pcieGen = 0; // the fastest PCIe generation the firmware may use, 2 to 4, and it keeps to that while it starts. 0: as it likes
};

enum class Generation : uint8_t { Ampere, Ada, Blackwell }; // GA10x, AD10x, GB20x. Ada starts as Ampere does, with signed programs of its own
struct Identity {
    uint32_t boot0 = 0, chipset = 0;
    const char *name = nullptr; // null: neither of them
    Generation generation = Generation::Ampere;
    // The PCI configuration space, among the registers
    uint32_t config() const { return generation == Generation::Blackwell ? 0x92000 : 0x88000; }
    uint64_t vram = 0;
    bool booted = false; // the card's boot firmware has finished: clocks and VRAM work
    uint64_t wpr2Low = 0, wpr2High = 0; // the protected part of VRAM; 0: no GSP firmware is loaded
};
Identity identify(Bus &bus);
void wait_booted(Bus &bus);
// After a run that didn't end cleanly: true if a reset took its firmware off the card, which can start again then. Never throws
bool reset_card(Bus &bus);
std::vector<uint8_t> read_rom(Bus &bus); // the VBIOS in the card's flash, without the flash's own header

struct Firmware {
    // linux-firmware's nvidia/ga102/gsp, 570.144. Ada and Blackwell: gsp from there, the others from nvidia/ad102/gsp and nvidia/gb202/gsp
    std::vector<uint8_t> gsp, bootloader;
    std::vector<uint8_t> booterLoad, booterUnload; // GA10x, AD10x
    std::vector<uint8_t> fmc;                      // GB20x
};

// A signed program for one of the card's small processors (Falcons)
struct Ucode {
    std::string name;
    std::vector<uint8_t> image, signatures;
    uint32_t signatureSize = 0, signatureAt = 0;
    uint32_t imemAt = 0, imemBase = 0, imemSize = 0; // At: in the image. Base: in the Falcon
    uint32_t dmemAt = 0, dmemBase = 0, dmemSize = 0;
    uint32_t dmemSignature = 0, bootVector = 0;
    uint32_t fuseVersion = 0, engine = 0, id = 0;
};
struct Region {
    uint64_t address = 0, size = 0;
};
// Where everything goes at the top of VRAM
struct Layout {
    uint64_t vram = 0, wprEnd = 0;
    Region vga, frts, boot, elf, heap, wpr2, plainHeap;
};
Layout make_layout(uint64_t vram, uint32_t vgaRegister, uint64_t bootSize, uint64_t elfSize);

enum class Fwsec : uint32_t { Frts = 0x15, Sb = 0x19 };
Ucode fwsec_from_rom(const std::vector<uint8_t> &rom, Fwsec command, Region frts);
Ucode booter_from_file(const std::vector<uint8_t> &file, const char *name);
std::pair<size_t, size_t> elf_section(const std::vector<uint8_t> &elf, const char *name); // offset, size
// The GSP's first program on Blackwell, which the card's security processor checks and starts
struct Fmc {
    std::vector<uint8_t> image, hash, publicKey, signature;
};
Fmc fmc_from_file(const std::vector<uint8_t> &file);
const char *firmware_signature(Generation g); // the name of its section in gsp.bin
uint64_t heap_size(uint64_t vram, Generation g); // what the firmware needs of VRAM for itself

struct StaticInfo {
    std::string name, shortName;
    uint64_t vram = 0;
    uint64_t bar1Root = 0; // VRAM address of BAR1's page directory
    std::vector<Region> usable;
    uint32_t client = 0, device = 0, subdevice = 0; // handles for later control calls
};

class Gsp {
public:
    Gsp(Bus &bus, const PciInfo &pci, const Firmware &firmware, std::vector<uint8_t> rom);
    void start();                        // throws Error; call stop() then too
    StaticInfo static_info();
    void poll(uint32_t us);              // handles the firmware's messages for a while
    std::vector<uint8_t> request(uint32_t function, const std::vector<uint8_t> &payload); // and its answer
    const std::string &channel_error() const { return channelError_; } // empty: no channel has failed
    struct LostChannel { uint32_t engine, id; }; // each kind of engine numbers its own
    void forget_channel_error() { channelError_.clear(), lostChannels_.clear(); } // the one that failed is given up
    std::vector<LostChannel> take_lost_channels() { return std::exchange(lostChannels_, {}); } // those since the last call
    struct Event { uint32_t client, object; std::vector<uint8_t> data; };
    std::vector<Event> take_events() { return std::exchange(events_, {}); } // likewise
    bool stop();                         // safe at any point; false: the card needs a reset before it is used again
    Generation generation() const { return generation_; }
    const Layout &layout() const { return layout_; }
    const Memory &log_buffer(int i) const { return logs_[i]; } // "LOGINIT", "LOGINTR", "LOGRM"
    static const char *log_name(int i);

private:
    struct Message {
        uint32_t function = 0, result = 0;
        std::vector<uint8_t> data;
    };
    uint32_t mask(uint32_t reg, uint32_t clear, uint32_t set);
    template <class F> bool wait(uint32_t us, F done);
    bool firmware_runs();
    void prepare();
    void queue_first_messages();
    void start_ampere(); // and Ada
    void start_blackwell();
    void ask_fsp(const abi::FspBoot &message);
    void set_flush_page(uint64_t address);
    void reset_engine(uint32_t base);
    void select_falcon(uint32_t base);
    void falcon_reset(uint32_t base);
    void falcon_start(uint32_t base);
    void gsp_riscv_reset();
    void dma(uint32_t base, uint64_t source, uint32_t offset, uint32_t to, uint32_t size, bool imem);
    std::pair<uint32_t, uint32_t> run(uint32_t base, Ucode &ucode, Memory &memory, uint32_t mailbox0, const uint32_t *mailbox1);
    uint32_t pick_signature(const Ucode &ucode, bool fwsec);
    void run_fwsec(Fwsec command);
    uint32_t load(const uint8_t *p);
    void store(uint8_t *p, uint32_t v);
    void send(uint32_t function, const void *payload, size_t size, bool counted);
    bool receive(Message &message);
    void handle(const Message &message);
    Message wait_for(uint32_t function, uint32_t us);
    void sequencer(const std::vector<uint8_t> &data);
    void say(const char *format, ...) __attribute__((format(printf, 2, 3)));

    Bus &bus_;
    PciInfo pci_;
    const Firmware &firmware_;
    std::vector<uint8_t> rom_;
    Layout layout_;
    Memory image_, radix_, signature_, boot_, meta_, libos_, rmArgs_, queues_, logs_[3], ucodeMemory_[4];
    Memory fmcImage_, fmcArguments_, flushPage_;
    Generation generation_ = Generation::Ampere;
    uint64_t oldFlushPage_ = 0;
    uint32_t appVersion_ = 0, elementSequence_ = 0, rpcSequence_ = 0;
    uint8_t *commands_ = nullptr, *status_ = nullptr;
    std::string channelError_;
    std::vector<LostChannel> lostChannels_;
    std::vector<Event> events_;
    bool touched_ = false, running_ = false, asked_ = false; // asked_: the FSP to start the GSP
};

} // namespace windfall::nvidia
