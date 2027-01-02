// SPDX-License-Identifier: MIT
// The display engine of a Battlemage card (version 14.01), without the GuC or any firmware: its five ports with the monitors on
// them, over DisplayPort or HDMI, and four heads that each send one picture. Registers, tables and the order of the steps are
// those of Linux 6.18's i915 display code (MIT), which the xe driver uses too: the names in the comments are from there.
#pragma once
#include "xe2.hpp"
#include "../amdgpu/dp_link.hpp"
#include "../amdgpu/modes.hpp"

namespace windfall::intel {

class Display {
public:
    static constexpr uint32_t kPorts = 5, kHeads = 4; // port 0 is A, 1 to 4 are TC1 to TC4. Head 0 is pipe A with transcoder A

    explicit Display(Bus &bus) : bus_(bus) {}
    void start(); // wakes the display engine up. All heads are off afterwards. Throws Error
    void stop();  // the heads and links only

    struct Output {
        uint32_t id = 0, port = 0; // id: one bit
        bool connected = false, monitorKnown = false;
        bool displayPort = false;  // DisplayPort is sent, maybe to an active adapter
        Monitor monitor;
        uint8_t edid[128] = {};    // its first block
        DpSink sink;
        bool can_send(const Mode &mode) const;
        std::string name() const;
    };
    std::vector<Output> outputs(uint32_t leave = 0); // but not those with an id in `leave`
    bool connected(const Output &output);
    bool same_monitor(const Output &output); // as when outputs() read it
    uint32_t changed(uint32_t head);         // the outputs whose monitor came or went since this head's last call

    struct Picture { // rows of 32-bit pixels, blue in the lowest byte. vram is a multiple of 4096, and pitch of 64
        uint64_t vram = 0;
        uint32_t width = 0, height = 0, pitch = 0;
    };
    void window(uint64_t vram, uint64_t bytes); // where all pictures and pointers are. Before show(); not while a head is on
    void show(const Output &output, const Mode &mode, const Picture &picture, uint32_t head); // a smaller picture fills the screen too
    bool flip(const Picture &picture, uint32_t head); // false: the last one still waits for its frame
    bool settled(uint32_t head);
    void pointer_image(uint64_t vram, uint32_t head); // 128x128, premultiplied
    bool pointer(bool on, int32_t x, int32_t y, uint32_t head);
    void hide(uint32_t head);
    void standby(const Output &output); // after hide()
    bool lost(const Output &output);    // a DisplayPort monitor is there, but receives no link
    DpLink link(uint32_t head) const { return heads_[head].link; }
    bool sound(uint32_t head) const { return heads_[head].sound; } // its monitor plays sound, and the card's codec knows that it is there
    std::string sounds() const; // for each of those a line: the codec's pin, 1 for DisplayPort, the monitor's name
    uint32_t line(uint32_t head);       // that the head sends now
    uint32_t frames(uint32_t head);     // that it has sent
    std::string describe(uint32_t head); // registers, for a test's log

private:
    struct Port { // from the card's own table (VBT), or the usual ones
        bool there = false, reversed = false, dp = true, hdmi = true;
        uint32_t aux = 0, pin = 0;
    };
    struct Head {
        int port = -1;
        bool hdmi = false, powered = false, sound = false;
        DpLink link;
        uint64_t image = 0;
        uint32_t armed = 0; // PLANE_SURF
        uint32_t cursor = 0;
        uint32_t present = ~0u;
        std::string monitor;
    };
    void update(uint32_t reg, uint32_t clear, uint32_t set);
    bool wait(uint32_t reg, uint32_t mask, uint32_t want, uint32_t us);
    void must(uint32_t reg, uint32_t mask, uint32_t want, uint32_t us, const char *what);
    void power(uint32_t well);
    void demand();
    void read_table();
    uint32_t present();

    DpReply aux_send(uint32_t port, uint8_t command, uint32_t address, uint8_t *data, uint32_t length);
    DpChannel channel(uint32_t port);
    bool gmbus(uint32_t port, uint8_t address, const uint8_t *out, uint32_t outBytes, uint8_t *in, uint32_t inBytes);
    bool edid_block(uint32_t port, bool dp, uint32_t block, uint8_t *out);
    void look(Output &output);

    struct Pll;
    static Pll dp_pll(uint8_t rate);
    static Pll hdmi_pll(uint32_t khz);
    void bus_reset(uint32_t port, uint32_t lane);
    bool phy_once(uint32_t port, uint32_t lane, uint32_t command, uint8_t *in);
    uint8_t phy_read(uint32_t port, uint32_t lane, uint16_t address);
    void phy_write(uint32_t port, uint32_t lane, uint16_t address, uint8_t value, bool committed = true);
    void phy_update(uint32_t port, uint32_t lanes, uint16_t address, uint8_t clear, uint8_t set);
    void sram_write(uint32_t port, uint16_t address, uint16_t value);
    void phy_power(uint32_t port, uint32_t state);
    void pll_on(uint32_t port, const Pll &pll, bool dp, uint32_t khz, uint32_t lanes);
    void pll_off(uint32_t port);
    void levels(uint32_t port, uint32_t lanes, const uint8_t (&level)[3]);
    void buffer_on(uint32_t port, uint32_t lanes, const uint8_t (&level)[3]);
    void buffer_off(uint32_t port, uint32_t head);

    uint32_t function(uint32_t port, const Mode &mode, bool dp, bool hdmiSink, uint32_t lanes) const;
    void timings(const Mode &mode, const Picture &picture, uint32_t head);
    void watermarks(const Mode &mode, const Picture &picture, uint32_t head);
    void packets(const Mode &mode, uint32_t head);
    void frame(uint32_t head);
    void begin_sound(const Mode &mode, uint32_t head);
    void end_sound(uint32_t head);
    void adapter_output(uint32_t port, bool on);
    void scrambling(uint32_t port, bool on);
    uint32_t ggtt(uint64_t vram) const;

    Bus &bus_;
    Port ports_[kPorts];
    Head heads_[kHeads];
    uint32_t auxPower_ = 0;
    uint64_t windowAt_ = 0, windowBytes_ = 0;
};

} // namespace windfall::intel
