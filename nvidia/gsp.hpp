// SPDX-License-Identifier: MIT
// Starts the GSP firmware of an Nvidia GA10x card (RTX 30 series) from user space, and stops it again.
// The card's own firmware then runs clocks, power and memory; everything after this is messages to it.
// The steps follow nouveau (Linux, MIT): fwsec.c, tu102.c and ga102.c in nvkm/subdev/gsp, rm/r535/rpc.c, rm/r570/gsp.c.
#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace windfall::nvidia {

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
    virtual Memory alloc(size_t size) = 0; // zeroed, page aligned, stays until the bus goes away
    virtual void log(const std::string &line) = 0;
};

struct PciInfo {
    uint64_t bar0 = 0, bar1 = 0, bar3 = 0; // registers, VRAM, instance memory
    uint32_t id = 0, subsystem = 0;        // (device << 16) | vendor
    uint8_t revision = 0;
    uint16_t busDevFn = 0;
};

struct Identity {
    uint32_t boot0 = 0, chipset = 0;
    const char *name = nullptr; // null: not a GA10x
    uint64_t vram = 0;
    bool booted = false; // the card's boot firmware has finished: clocks and VRAM work
    uint64_t wpr2Low = 0, wpr2High = 0; // the protected part of VRAM; 0: no GSP firmware is loaded
};
Identity identify(Bus &bus);
void wait_booted(Bus &bus);
std::vector<uint8_t> read_rom(Bus &bus); // the VBIOS in the card's flash, without the flash's own header

struct Firmware {
    std::vector<uint8_t> gsp, bootloader, booterLoad, booterUnload; // linux-firmware's nvidia/ga102/gsp, 570.144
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

struct StaticInfo {
    std::string name, shortName;
    uint64_t vram = 0;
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
    bool stop();                         // safe at any point; false: the card needs a reset before it is used again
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
    void prepare();
    void reset_engine(uint32_t base);
    void select_falcon(uint32_t base);
    void falcon_reset(uint32_t base);
    void falcon_start(uint32_t base);
    void gsp_riscv_reset();
    void dma(uint32_t base, uint64_t source, uint32_t offset, uint32_t to, uint32_t size, bool imem);
    std::pair<uint32_t, uint32_t> run(uint32_t base, Ucode &ucode, Memory &memory, uint32_t mailbox0, const uint32_t *mailbox1);
    uint32_t pick_signature(const Ucode &ucode, bool fwsec);
    void run_fwsec(Fwsec command);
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
    uint32_t appVersion_ = 0, elementSequence_ = 0, rpcSequence_ = 0;
    uint8_t *commands_ = nullptr, *status_ = nullptr;
    std::string channelError_;
    bool touched_ = false, running_ = false;
};

} // namespace windfall::nvidia
