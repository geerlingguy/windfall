// SPDX-License-Identifier: MIT
// A picture on the own outputs of a GA10x or Blackwell card. The GSP firmware finds the monitors and runs clocks and links; the picture itself goes
// through the display engine's channels. The steps follow nouveau (Linux, MIT): rm/r535/disp.c and rm/r570/disp.c in
// nvkm/subdev/gsp, and dispnv50. HDMI up to 340 MHz, and DisplayPort up to four lanes of
// 5.4 Gbit/s with one monitor behind each connector. Each head sends one picture of its own.
#pragma once
#include "compute.hpp"
#include "dp_link.hpp"
#include "modes.hpp"

#include <array>

namespace windfall::nvidia {

class Display {
public:
    explicit Display(Compute &compute); // for its VRAM and its way to the firmware; it needn't be started
    void start();                       // throws Error; Gsp::stop() cleans up on the card, also then
    void stop();                        // before Gsp::stop() and Compute::stop(), if all went well

    struct Output {
        uint32_t id = 0, connector = 0, protocol = 0; // id: one bit; connector: rm::ConnectorType; protocol: rm::Protocol
        bool connected = false, monitorKnown = false;
        Monitor monitor; // from its EDID, if monitorKnown
        uint8_t edid[128] = {}; // its first block
        DpSink sink;            // over DisplayPort: what it and the way to it can do
        uint32_t repeaters = 0; // on that way, each with its own training
        bool hdmi_port() const;
        bool display_port() const; // sends DisplayPort; the connector may also have an adapter to HDMI, which doesn't
        bool can_send(const Mode &mode) const;
        std::string name() const; // of the connector
    };
    static constexpr uint32_t kHeads = 4; // at most
    std::vector<Output> outputs(uint32_t leave = 0); // asks the firmware again each time, but not about the displays in `leave`
    bool connected(const Output &output); // now; doesn't read its EDID
    bool same_monitor(const Output &output); // as when outputs() read it; leaves the link alone
    // Displays whose monitor came, went or asked for attention since the last call. The firmware tells of them if tells()
    uint32_t changed(uint32_t head = 0); // for each head's caller by itself
    bool tells() const { return tells_; }
    uint32_t heads() const { return heads_; }
    uint32_t windows() const { return windows_; }
    bool has_head(uint32_t head) const { return head < kHeads && headMask_ >> head & 1 && windows_ >> head * 2 & 1; } // with a window

    // Rows of 32-bit pixels (blue in the lowest byte), in VRAM
    struct Picture {
        uint64_t vram = 0;
        uint32_t width = 0, height = 0, pitch = 0;
    };
    Picture make_picture(uint32_t width, uint32_t height);
    void draw_black(const Picture &picture);
    void draw_test(const Picture &picture); // color bars, a gray ramp and a white frame; through the slow window
    void show(const Output &output, const Mode &mode, const Picture &picture, uint32_t head = 0); // A smaller picture fills the screen too
    // Shows another picture of the same size from the next frame on. False: the last one still waits for its frame
    bool flip(const Picture &picture, uint32_t head = 0);
    bool settled(uint32_t head = 0); // the last flip's picture is on the monitor, and the one before isn't any more
    // The pointer: 128x128 premultiplied pixels, for every show() from now on, which begins with it hidden
    void pointer_image(uint64_t vram, uint32_t head = 0) { head_[head].pointerImage = vram; }
    bool pointer(bool on, int32_t x, int32_t y, uint32_t head = 0); // its top left corner, in the picture's pixels. False: not now
    void hide(uint32_t head = 0);
    bool sound(uint32_t head = 0) const { return head_[head].soundDisplay; } // the monitor plays sound, and the card's HD Audio function knows of it
    void standby(const Output &o); // after hide()
    bool lost(const Output &output); // a DisplayPort monitor is there, but receives no link: it was off, or away. show() brings it back
    DpLink link(uint32_t head = 0) const { return head_[head].link; } // DisplayPort's, while a picture is on; otherwise 0 lanes
    uint32_t line(uint32_t head = 0); // the line that the head is sending now: it changes while a picture is on
    static const Mode *best_mode(const Output &output); // the first, which the monitor prefers, that this code can send

private:
    struct Channel {
        uint32_t cls = 0, instance = 0, id = 0, user = 0; // user: its registers
        uint64_t commands = 0;                            // in VRAM, 4 KiB
        uint32_t put = 0;                                 // in words
    };
    struct Head {
        Channel window;           // cls 0: not open yet
        uint32_t at = 0;          // its number
        int sor = -1;             // that has the picture
        DpLink link;
        uint32_t linkDisplay = 0;
        uint32_t soundDisplay = 0; // that has sound on
        bool soundOnPort = false;  // over DisplayPort
        uint64_t pointerImage = 0;
        bool pointerOpen = false;
        uint32_t width = 0, height = 0; // the picture's
        uint32_t flips = 0;             // which of the window's two notifiers the last one has
        uint64_t flipUntil = 0;         // 0: none is under way
        uint32_t silent = 0;            // flips in a row whose beginning nobody told
        uint32_t changed = 0;           // displays, since its caller last asked
        uint32_t window_bit() const { return 1u << at * 2; }
        uint32_t notifier(uint32_t which) const { return 0x100 + at * 32 + which * 16; }
    };
    static uint32_t number(const Head &h) { return h.at; }
    uint32_t head_step() const { return blackwell() ? 0x800 : 0x400; } // between two heads' settings in the core
    template <class T> T ask(uint32_t command, T params); // of the common object
    template <class T> T ask_internal(uint32_t command, T params);
    bool blackwell() const { return c_.generation() == Generation::Blackwell; }
    uint32_t cls(uint32_t kind) const; // the card's class of a kind: the last ones of rm::DisplayClass
    uint32_t root() const { return cls(0x70) << 16; }
    void open(Channel &channel, uint32_t cls, uint32_t instance, uint32_t id, uint32_t user);
    void name_memory(const Channel &channel, uint32_t handle, uint64_t start, uint64_t last, bool hugePages);
    void push(Channel &channel, const std::vector<uint32_t> &commands);
    void show_from(std::vector<uint32_t> &commands, uint64_t vram) const;
    void put_at(Channel &channel, uint32_t put);
    void update(const Head *withWindow = nullptr); // sends the core's settings, and waits until the card uses them
    uint64_t make_lut(bool half);
    template <class F> void wait(const char *what, F done);
    DpChannel aux(uint32_t display);
    void look_at_sink(Output &output);
    bool train(const Output &output, uint32_t target, DpLink link);
    void start_link(Head &head, const Output &output, const Mode &mode);
    void end_link(Head &head);
    void start_sound(Head &head, const Output &output);
    void end_sound(Head &head);

    Compute &c_;
    bool started_ = false, opened_ = false, prepared_ = false; // prepared: the core has the settings that stay
    uint32_t heads_ = 0, headMask_ = 0, windows_ = 0;
    uint64_t instance_ = 0, objects_ = 0, notifier_ = 0, inputLut_ = 0, outputLut_ = 0;
    Channel core_;
    std::array<Head, kHeads> head_;
    uint32_t portsInUse_ = 0; // DisplayPort connectors with a monitor, by id
    uint64_t slowest_ = 0; // connected(), in us
    bool moreWatermark_ = false, tells_ = false;
};

} // namespace windfall::nvidia
