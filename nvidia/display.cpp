// SPDX-License-Identifier: MIT
#include "display.hpp"
#include "rm_abi.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace windfall::nvidia {
namespace {

constexpr uint32_t kClient = 0xc1d00003, kDeviceHandle = 0xde1d0000, kSubdeviceHandle = 0x5d1d0000, kCommonHandle = 0x00730000;
constexpr uint32_t kHotplugHandle = 0x007e0000, kInterruptHandle = 0x007e0001;
constexpr uint32_t kNotifierMemory = 0xf0000000, kAllMemory = 0xf0000001, kPictureMemory = 0xfb000000; // names that commands use
constexpr uint32_t kInstanceSize = 0x10000, kTableSize = 0x2000, kTableBits = 10; // the names' hash table comes first
constexpr uint32_t kCommandWords = 1024, kSilentFlips = 3;
constexpr uint32_t kPointer = 0x6d8000; // head 0's; its channel is registers, not commands. 4 KiB for each
constexpr uint32_t kInfoframe = 0x6f0000, kInfoframeStep = 0x400; // HDMI's packets, a set for each head
constexpr uint32_t kNowhere = 0x7000;   // a place that no picture reaches
constexpr uint32_t kMostClock = 340000; // kHz: above this, HDMI needs scrambling

using Commands = std::vector<uint32_t>;
void set(Commands &c, uint32_t method, std::initializer_list<uint32_t> values) { // for the registers from "method" on
    c.push_back(uint32_t(values.size()) << 18 | method);
    c.insert(c.end(), values);
}
constexpr uint32_t pair(uint32_t x, uint32_t y) { return y << 16 | x; }
// Blackwell's channels take addresses in VRAM instead of names: the upper half goes in one register, this in another
constexpr uint32_t kOn = 1, kVram = 1 << 2;
constexpr uint32_t high(uint64_t vram) { return uint32_t(vram >> 32); }
constexpr uint32_t low(uint64_t vram) { return (uint32_t(vram) & ~15u) | kVram | kOn; }

} // namespace

bool Display::Output::hdmi_port() const { return connector == rm::kHdmi; }
bool Display::Output::display_port() const { return protocol == rm::kDpA || protocol == rm::kDpB; }
bool Display::Output::can_send(const Mode &m) const {
    if (display_port()) return m.clock <= dp_capacity(sink.rate, sink.lanes) && (!sink.adapterClock || m.clock <= sink.adapterClock);
    return m.clock <= kMostClock;
}
std::string Display::Output::name() const {
    if (connector == rm::kHdmi) return "HDMI";
    if (connector == rm::kDisplayPort) return "DisplayPort";
    if (connector == rm::kMiniDisplayPort) return "Mini DisplayPort";
    char text[32];
    snprintf(text, sizeof text, "connector 0x%x", connector);
    return text;
}

Display::Display(Compute &compute) : c_(compute) {
    for (uint32_t i = 0; i < kHeads; i++) head_[i].at = i;
}
uint32_t Display::cls(uint32_t kind) const {
    const bool ada = c_.generation() == Generation::Ada && (kind == rm::kDisplayRoot || kind == rm::kDisplayCore);
    return (blackwell() ? rm::kBlackwellFamily : ada ? rm::kAdaFamily : rm::kAmpereFamily) | kind;
}

template <class T> T Display::ask(uint32_t command, T params) {
    const auto b = c_.control(kClient, kCommonHandle, command, &params, sizeof params);
    memcpy(&params, b.data(), sizeof params);
    return params;
}
template <class T> T Display::ask_internal(uint32_t command, T params) {
    const auto b = c_.control(c_.info_.client, c_.info_.subdevice, command, &params, sizeof params);
    memcpy(&params, b.data(), sizeof params);
    return params;
}
template <class F> void Display::wait(const char *what, F done) {
    for (const uint64_t end = c_.bus_.now_us() + 2000000; !done();) {
        c_.gsp_.poll(0); // the firmware takes part in a change of mode, and says what the display engine complains about
        if (c_.bus_.now_us() > end) fail("the display engine: no %s after 2 s", what);
        c_.bus_.delay_us(50);
    }
}

void Display::start() {
    instance_ = c_.vram_alloc(kInstanceSize, kInstanceSize, true);
    objects_ = instance_ + kTableSize;
    ask_internal(rm::kDisplayMemory, rm::DisplayMemory{instance_, kInstanceSize, rm::kVideoMemory, 2});
    c_.make_client(kClient);
    c_.alloc(kClient, kDeviceHandle, kCommonHandle, rm::kDisplayCommon, nullptr, 0);
    started_ = true;
    windows_ = ask_internal(rm::kDisplayStaticInfo, rm::DisplayStaticInfo{}).windows;
    ask(rm::kManualDisplayPort, rm::SubdeviceOnly{});
    rm::DisplayPortCaps caps{};
    caps.sor = ~0u;
    moreWatermark_ = ask(rm::kDisplayPortCaps, caps).moreWatermark;
    heads_ = ask(rm::kHeadCount, rm::HeadCount{}).heads;
    headMask_ = ask(rm::kHeadMask, rm::HeadMask{}).mask;
    try {
        for (const auto &[handle, index] : {std::pair{kHotplugHandle, rm::kHotplug}, {kInterruptHandle, rm::kPortInterrupt}}) {
            const rm::EventParams event{kClient, 0, rm::kEvent, rm::kEventForHost | index, 0};
            c_.alloc(kClient, kSubdeviceHandle, handle, rm::kEvent, &event, sizeof event);
            const rm::SetNotification repeat{index, rm::kRepeat, 0, {}, 0, 0, 0};
            c_.control(kClient, kSubdeviceHandle, rm::kSetNotification, &repeat, sizeof repeat);
        }
        tells_ = true;
    } catch (const Error &e) {
        c_.bus_.log(std::string("the firmware won't tell of monitors that come and go: ") + e.what());
    }
}

std::vector<Display::Output> Display::outputs(uint32_t leave) {
    std::vector<Output> all;
    const uint32_t supported = ask(rm::kSupported, rm::Supported{}).mask;
    for (uint32_t id = 1; id; id <<= 1) {
        if (!(supported & ~leave & id)) continue;
        rm::OutputInfo info{};
        info.display = id;
        info = ask(rm::kOutputInfo, info);
        if (info.type != rm::kSor) continue; // none, or not one of a GA10x's
        rm::ConnectorData connector{};
        connector.display = id;
        connector = ask(rm::kConnectorData, connector);
        Output o;
        o.id = id;
        o.protocol = info.protocol;
        o.connector = connector.count ? connector.entry[0].type : ~0u;
        o.connected = ask(rm::kConnected, rm::Connected{0, 0, id, 0}).mask & id;
        if (o.connected && o.display_port()) look_at_sink(o);
        else if (o.connected) try {
            rm::Edid edid{};
            edid.display = id;
            edid = ask(rm::kEdid, edid);
            memcpy(o.edid, edid.bytes, sizeof o.edid);
            o.monitorKnown = read_monitor(edid.bytes, std::min<size_t>(edid.size, sizeof edid.bytes), o.monitor);
        } catch (const Error &) { // refused: the monitor doesn't answer
        }
        all.push_back(o);
        if (o.connected && o.display_port()) portsInUse_ |= id;
        else portsInUse_ &= ~id;
    }
    return all;
}
bool Display::connected(const Output &o) {
    const uint64_t since = c_.bus_.now_us();
    const bool is = ask(rm::kConnected, rm::Connected{0, 0, o.id, 0}).mask & o.id;
    if (const uint64_t took = c_.bus_.now_us() - since; took > slowest_ && took > 2000) { // no frame is shown meanwhile
        slowest_ = took;
        c_.bus_.log("asking for the monitor took " + std::to_string(took) + " us");
    }
    return is;
}
bool Display::same_monitor(const Output &o) {
    if (o.display_port()) {
        uint8_t block[128];
        return dp_read_edid(aux(o.id), 0, block) && !memcmp(block, o.edid, sizeof block);
    }
    rm::Edid edid{};
    edid.display = o.id;
    if (c_.try_control(kClient, kCommonHandle, rm::kEdid, &edid, sizeof edid)) return false;
    return edid.size >= sizeof o.edid && !memcmp(edid.bytes, o.edid, sizeof o.edid);
}
uint32_t Display::changed(uint32_t head) {
    uint32_t all = 0;
    for (const auto &e : c_.gsp_.take_events()) {
        uint32_t words[2] = {}; // the displays that came and went, or the one that asks
        if (e.client != kClient) continue;
        memcpy(words, e.data.data(), std::min(e.data.size(), sizeof words));
        all |= words[0] | words[1];
        char text[96];
        if (e.object == kHotplugHandle) snprintf(text, sizeof text, "displays 0x%x have a monitor now, 0x%x have none", words[0], words[1]);
        else snprintf(text, sizeof text, "display 0x%x asks for attention", words[0]);
        c_.bus_.log(text);
    }
    for (Head &h : head_) h.changed |= all; // each asks for itself
    return std::exchange(head_[head].changed, 0);
}
const Mode *Display::best_mode(const Output &o) {
    for (const Mode &m : o.monitor.modes)
        if (o.can_send(m)) return &m;
    return nullptr;
}

// ---------------------------------------------------------------------------
// DisplayPort. The firmware sends the requests and trains the link; which link, and what is read, is decided here
// ---------------------------------------------------------------------------
DpChannel Display::aux(uint32_t display) {
    DpChannel channel;
    channel.wait = [this](uint32_t us) { c_.bus_.delay_us(us); };
    channel.send = [this, display](uint8_t command, uint32_t address, uint8_t *data, uint32_t length) -> DpReply {
        rm::AuxChannel a{};
        a.display = display;
        a.addressOnly = !length;
        a.command = command >> 4;
        a.address = address;
        a.size = length ? length - 1 : 0;
        const bool reads = command & 0x10;
        if (length && !reads) memcpy(a.data, data, length);
        if (c_.try_control(kClient, kCommonHandle, rm::kAuxChannel, &a, sizeof a)) {
            if (a.retryMs) c_.bus_.delay_us(std::min(a.retryMs, 100u) * 1000);
            return {};
        }
        if (a.reply == rm::kAuxTimeout || a.reply > 15) return {};
        const uint32_t count = std::min(a.size, length);
        if (reads && !a.reply) memcpy(data, a.data, count);
        return {true, uint8_t(a.reply), count};
    };
    return channel;
}
void Display::look_at_sink(Output &o) {
    const DpChannel channel = aux(o.id);
    // Repeaters on the way answer for themselves. In their transparent mode they'd follow the monitor's training; each is trained
    // on its own instead, as nouveau does
    uint8_t way[8] = {};
    if (dp_read(channel, 0xf0000, way, sizeof way) && way[0] >= 0x14 && way[2]) {
        for (uint32_t i = 0; i < 8; i++)
            if (way[2] == 0x80 >> i) o.repeaters = i + 1;
        dp_write(channel, 0xf0003, uint8_t(0x55)); // transparent
        if (o.repeaters && !dp_write(channel, 0xf0003, uint8_t(0xaa))) o.repeaters = 0, dp_write(channel, 0xf0003, uint8_t(0x55));
    }
    if (!dp_read_sink(channel, o.sink) || !o.sink.monitor) {
        o.connected = false; // or an adapter with nothing behind it
        return;
    }
    if (o.repeaters && way[4] & 0x1f) o.sink.lanes = std::min<uint8_t>(o.sink.lanes, way[4] & 0x1f);
    if (o.repeaters)
        while (o.sink.rate > way[1] && o.sink.rate > kDpRates[0]) o.sink.rate = o.sink.rate == kDpRates[2] ? kDpRates[1] : kDpRates[0];
    uint8_t blocks[256];
    if (!dp_read_edid(channel, 0, blocks)) return;
    memcpy(o.edid, blocks, sizeof o.edid);
    const bool more = blocks[126] && dp_read_edid(channel, 1, blocks + 128);
    uint32_t most = dp_capacity(o.sink.rate, o.sink.lanes);
    if (o.sink.adapterClock) most = std::min(most, o.sink.adapterClock);
    o.monitorKnown = read_monitor(blocks, more ? 256 : 128, o.monitor, most);
}
// Target 0 is the monitor, and the repeaters count from its side on. No lanes: the link goes off
bool Display::train(const Output &o, uint32_t target, DpLink link) {
    rm::TrainLink t{};
    for (int tries = 0; tries < 3; tries++) { // again only if the firmware asks for time
        t = {};
        t.display = o.id;
        t.command = rm::kSetLanes | rm::kSetRate | rm::kTrainRepeater | (o.sink.enhanced ? uint32_t(rm::kEnhancedFraming) : 0);
        t.data = link.lanes | uint32_t(link.rate) << 8 | target << 19;
        const uint32_t status = c_.try_control(kClient, kCommonHandle, rm::kTrainLink, &t, sizeof t);
        if (!status) return !t.error;
        if (!t.retryMs) return false;
        c_.bus_.delay_us(std::min(t.retryMs, 1000u) * 1000);
    }
    return false;
}
void Display::start_link(Head &h, const Output &o, const Mode &m) {
    h.linkDisplay = o.id;
    const DpChannel channel = aux(o.id);
    for (uint32_t attempt = 0; attempt < 4 && !h.link.lanes; attempt++) {
        if (attempt) { // some monitors only listen after a sleep
            dp_write(channel, 0x600, uint8_t(2));
            c_.bus_.delay_us(50000 + attempt * 50000);
        }
        dp_write(channel, 0x600, uint8_t(1)); // SET_POWER: awake
        c_.bus_.delay_us(1000);
        // The fastest first: a cable that doesn't carry it gets a slower one
        for (uint8_t lanes = o.sink.lanes; lanes && !h.link.lanes; lanes /= 2)
            for (size_t i = std::size(kDpRates); i-- && !h.link.lanes;) {
                const DpLink link{kDpRates[i], lanes};
                if (link.rate > o.sink.rate || m.clock > dp_capacity(link.rate, lanes)) continue;
                bool good = true;
                for (uint32_t target = o.repeaters + 1; good && target--;) good = train(o, target, link);
                if (good) h.link = link;
            }
    }
    if (!h.link.lanes) fail("%s: the link doesn't train", o.name().c_str());

    // How full a unit of 64 symbols is before it is sent, and what fits into the blanks (nouveau's nv50_sor_dp_watermark_sst)
    constexpr uint64_t kOne = 100000, kDepth = 24;
    const uint64_t pixels = m.clock * 1000ull, symbols = h.link.rate * 27000000ull, lanes = h.link.lanes;
    const uint64_t full = pixels * kDepth * kOne / (8 * symbols * lanes);
    const uint64_t unit = full * 64 * (kOne - full) / kOne;
    const uint64_t watermark = (moreWatermark_ ? 8 : 2) + (2 * (kDepth * kOne / (8 * lanes)) + unit) / kOne;
    if (watermark > 39 || watermark > m.hdisplay * kDepth / (8 * lanes)) fail("%s: a watermark of %u", o.name().c_str(), uint32_t(watermark));
    const uint64_t steering = m.hdisplay % lanes ? (lanes - m.hdisplay % lanes) * kDepth : 0;
    const uint64_t blankBits = 24 * lanes * (o.sink.enhanced ? 2 : 1) + 24 * 4 + steering;
    const uint64_t least = blankBits * kOne / (8 * lanes) * pixels / symbols / kOne + 12, blank = m.htotal - m.hdisplay;
    if (least > blank) fail("%s: the mode's lines leave no room for the link's own symbols", o.name().c_str());
    const int64_t horizontal = int64_t((blank - least) * symbols / pixels) - 4 - (lanes == 1 ? 9 : lanes == 2 ? 6 : 3);
    const int64_t vertical = int64_t((m.hdisplay - 40) * symbols / pixels) - 1 - (lanes == 1 ? 39 : lanes == 2 ? 21 : 12);
    rm::ConfigureStream s{};
    s.head = number(h);
    s.sor = uint32_t(h.sor);
    s.linkB = o.protocol == rm::kDpB;
    s.override_ = 1;
    s.horizontalBlank = uint32_t(std::max<int64_t>(horizontal, 0));
    s.verticalBlank = uint32_t(std::max<int64_t>(vertical, 0));
    s.enhancedFraming = o.sink.enhanced;
    s.unit = 64;
    s.watermark = std::max(uint32_t(watermark), moreWatermark_ ? 22u : 20u);
    ask(rm::kConfigureStream, s);
}
void Display::end_link(Head &h) {
    if (!h.linkDisplay) return;
    Output o;
    o.id = h.linkDisplay;
    train(o, 0, {h.link.rate ? h.link.rate : kDpRates[0], 0});
    h.link = {}, h.linkDisplay = 0;
}
void Display::standby(const Output &o) { // left alone, a monitor may keep waking to look for a picture. start_link() wakes it
    if (o.display_port()) dp_write(aux(o.id), 0x600, uint8_t(2));
}
bool Display::lost(const Output &o) {
    bool answered = false;
    return o.display_port() && !dp_link_ok(aux(o.id), answered) && answered;
}

// ---------------------------------------------------------------------------
// Sound. The card's HD Audio function plays it (amdgpu/hda.hpp); here it learns which monitor there is, as nouveau tells it
// ---------------------------------------------------------------------------
void Display::start_sound(Head &h, const Output &o) {
    const Monitor &m = o.monitor;
    if (!m.pcm || (!o.display_port() && !m.hdmi)) return;
    h.soundDisplay = o.id, h.soundOnPort = o.display_port();
    if (h.soundOnPort) {
        ask(rm::kSoundEnable, rm::SoundEnable{0, o.id, 1, {}});
        ask(rm::kPortSoundMute, rm::PortSoundMute{0, o.id, 0});
    } else {
        rm::Packet p{};
        p.display = o.id;
        p.control = 1;
        p.size = 10;
        p.head = number(h);
        p.bytes[0] = 3, p.bytes[3] = 0x10; // a general control packet: not muted
        ask(rm::kSendPacket, p);
        rm::HdmiSoundMute mute{};
        mute.display = o.id;
        ask(rm::kHdmiSoundMute, mute);
        Bus &bus = c_.bus_;
        const uint32_t at = kInfoframe + number(h) * kInfoframeStep;
        bus.wr32(at + 0xc0, bus.rd32(at + 0xc0) & ~1u); // the same packet in the display engine
        bus.wr32(at + 0xcc, 0x10);
        bus.wr32(at + 0xc0, bus.rd32(at + 0xc0) | 1);
    }
    rm::SoundCaps caps{};
    caps.display = o.id;
    const uint32_t name = uint32_t(strlen(m.name));
    uint8_t *const e = caps.eld;
    e[0] = 2 << 3; // CEA-861-D
    e[4] = uint8_t(3 << 5 | name);
    e[5] = uint8_t(1 << 4 | (h.soundOnPort ? 1 << 2 : 0)); // one format
    e[7] = m.speakers;
    e[16] = uint8_t(m.maker), e[17] = uint8_t(m.maker >> 8), e[18] = uint8_t(m.product), e[19] = uint8_t(m.product >> 8);
    memcpy(e + 20, m.name, name);
    e[20 + name] = 1 << 3 | 1, e[21 + name] = m.pcm, e[22 + name] = uint8_t(m.pcmBits | 1); // linear PCM, two channels
    e[2] = uint8_t((16 + name + 3 + 3) / 4); // words from e[4] on
    caps.size = sizeof caps.eld; // all of it, or the codec gives an error for what is behind: Linux reads on
    caps.present = 3; // the monitor, and its ELD
    caps.maxRate = 3; // 48 kHz
    caps.entry = number(h);
    ask(rm::kSoundCaps, caps);
}
void Display::end_sound(Head &h) {
    if (!h.soundDisplay) return;
    rm::SoundCaps none{};
    none.display = std::exchange(h.soundDisplay, 0);
    none.entry = number(h);
    ask(rm::kSoundCaps, none);
    if (h.soundOnPort) {
        ask(rm::kPortSoundMute, rm::PortSoundMute{0, none.display, 1});
        ask(rm::kSoundEnable, rm::SoundEnable{0, none.display, 0, {}});
    } else {
        rm::HdmiSoundMute mute{};
        mute.display = none.display;
        mute.mute = 1;
        ask(rm::kHdmiSoundMute, mute);
    }
}

// ---------------------------------------------------------------------------
// Channels
// ---------------------------------------------------------------------------
void Display::open(Channel &c, uint32_t cls, uint32_t instance, uint32_t id, uint32_t user) {
    c = {cls, instance, id, user, c_.vram_alloc(kCommandWords * 4, 4096, true), 0};
    rm::DisplayPushbuffer buffer{};
    buffer.space = rm::kVideoMemory;
    buffer.address = c.commands;
    buffer.limit = kCommandWords * 4 - 1;
    buffer.cls = cls;
    buffer.instance = instance;
    buffer.valid = 1;
    buffer.aperture = 1;
    buffer.subdevices = 1;
    ask_internal(rm::kDisplayPushbuffer, buffer);
    rm::DisplayChannelParams params{};
    params.instance = instance;
    params.subdevices = 1;
    c_.alloc(kClient, root(), cls << 16 | instance, cls, &params, sizeof params);
}
// Lets a channel's commands use a piece of VRAM under a name
void Display::name_memory(const Channel &c, uint32_t handle, uint64_t start, uint64_t last, bool hugePages) {
    const uint32_t words[] = {1u | 1u << 2 | (hugePages ? 0 : 1u << 6), uint32_t(start >> 8), uint32_t(start >> 40), uint32_t(last >> 8), uint32_t(last >> 40)};
    for (uint32_t i = 0; i < std::size(words); i++) c_.vram_wr32(objects_ + i * 4, words[i]);
    uint32_t slot = c.id << (kTableBits - 4);
    for (uint32_t h = handle; h; h >>= kTableBits) slot ^= h & ((1u << kTableBits) - 1);
    while (c_.vram_rd32(instance_ + slot * 8)) slot = (slot + 1) % (kTableSize / 8);
    c_.vram_wr32(instance_ + slot * 8 + 4, c.id << 25 | uint32_t(objects_ - instance_) << 9 | (kClient & 0x3fff));
    c_.vram_wr32(instance_ + slot * 8, handle);
    objects_ += 32;
}
void Display::put_at(Channel &c, uint32_t put) {
    c_.bus_.barrier();
    // The card fetches commands from VRAM: they must have arrived there
    if (blackwell()) c_.vram_rd32(c.commands); // a read waits for the writes before it, as nouveau does it with this firmware
    else {
        c_.bus_.wr32(0x70000, 1);
        wait("end to the writes into VRAM", [&] { return !(c_.bus_.rd32(0x70000) & 2); });
    }
    c.put = put;
    c_.bus_.wr32(c.user, put * 4);
}
void Display::push(Channel &c, const Commands &commands) {
    const auto taken = [&] { return c_.bus_.rd32(c.user + 4) == c.put * 4; };
    if (c.put + commands.size() >= kCommandWords - 1) { // back to the start, once all is read
        wait("room for commands", taken);
        c_.vram_wr32(c.commands + c.put * 4, 1u << 29);
        put_at(c, 0);
        wait("return to the first command", taken);
    }
    for (uint32_t i = 0; i < commands.size(); i++) c_.vram_wr32(c.commands + (c.put + i) * 4, commands[i]);
    put_at(c, c.put + uint32_t(commands.size()));
}
void Display::update(const Head *withWindow) {
    for (uint32_t i = 0; i < 16; i += 4) c_.vram_wr32(notifier_ + i, 0);
    Commands c;
    if (blackwell()) set(c, 0x260, {high(notifier_), low(notifier_)}); // SET_SURFACE_ADDRESS_HI_NOTIFIER, _LO_NOTIFIER
    set(c, 0x20c, {1u << 12});             // SET_NOTIFIER_CONTROL: write it, at offset 0
    set(c, 0x218, {0, withWindow ? withWindow->window_bit() : 0}); // SET_INTERLOCK_FLAGS, SET_WINDOW_INTERLOCK_FLAGS: together with the head's window
    set(c, 0x200, {1});                    // UPDATE
    set(c, 0x20c, {0});
    push(core_, c);
    wait("answer to new settings", [&] { return c_.vram_rd32(notifier_) >> 30 == 2; });
}

// 1025 entries that change nothing. "half": as 16-bit floats, for a window's input; otherwise 16-bit integers, for a head's output
uint64_t Display::make_lut(bool half) {
    const uint64_t at = c_.vram_alloc(0x20 + 1025 * 8, 4096, true); // a header of zeros comes first
    const auto value = [&](uint32_t i) -> uint32_t {
        uint32_t v = std::min(i, 1023u) << 6;
        if (!half || !v) return v;
        uint32_t exponent = 14;
        for (; !(v & 0x8000); v <<= 1) exponent--;
        return exponent << 10 | (v >> 5 & 0x3ff);
    };
    for (uint32_t i = 0; i <= 1024; i++) {
        const uint32_t v = value(i);
        c_.vram_wr32(at + 0x20 + i * 8, v << 16 | v);
        c_.vram_wr32(at + 0x24 + i * 8, v);
    }
    return at;
}

// ---------------------------------------------------------------------------
// Pictures
// ---------------------------------------------------------------------------
Display::Picture Display::make_picture(uint32_t width, uint32_t height) {
    Picture p{0, width, height, (width * 4 + 255) & ~255u};
    p.vram = c_.vram_alloc(uint64_t(p.pitch) * height, 2 << 20, false);
    return p;
}
void Display::draw_black(const Picture &p) { c_.clear(p.vram, uint64_t(p.pitch) * p.height); }
void Display::draw_test(const Picture &p) {
    static constexpr uint32_t kBars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000};
    for (uint32_t y = 0; y < p.height; y++)
        for (uint32_t x = 0; x < p.width; x++) {
            const uint32_t gray = x * 255 / (p.width - 1);
            const bool frame = x < 4 || y < 4 || x >= p.width - 4 || y >= p.height - 4;
            c_.vram_wr32(p.vram + uint64_t(y) * p.pitch + x * 4, 0xff000000 | (frame ? 0xffffff : y >= p.height * 3 / 4 ? gray * 0x10101 : kBars[x * 8 / p.width]));
        }
}
uint32_t Display::line(uint32_t head) { return c_.bus_.rd32(0x616330 + head * 0x800) & 0xffff; }

void Display::show_from(std::vector<uint32_t> &c, uint64_t vram) const { // the picture's place, for a window
    if (!blackwell()) return set(c, 0x260, {uint32_t(vram >> 8)});
    set(c, 0x658, {high(vram)});
    set(c, 0x670, {low(vram)}); // rows, not tiles
}
void Display::show(const Output &o, const Mode &m, const Picture &p, uint32_t head) {
    Head &h = head_.at(head);
    if (!o.connected) fail("%s: no monitor", o.name().c_str());
    if (o.protocol != rm::kTmdsA && o.protocol != rm::kTmdsB && o.protocol != rm::kDualTmds && !o.display_port()) fail("%s: protocol %u isn't written", o.name().c_str(), o.protocol);
    if (!o.can_send(m)) fail("%s: %u kHz is more than it can send", o.name().c_str(), m.clock);
    if (!p.width || !p.height || p.width > m.hdisplay || p.height > m.vdisplay) fail("a picture of %ux%u for a mode of %ux%u", p.width, p.height, m.hdisplay, m.vdisplay);
    if (!has_head(head)) fail("head %u or its window is missing (heads 0x%x, windows 0x%x)", head, headMask_, windows_);
    if (h.sor >= 0) hide(head);
    if (!opened_) {
        c_.alloc(kClient, kDeviceHandle, root(), cls(rm::kDisplayRoot), nullptr, 0);
        notifier_ = c_.vram_alloc(4096, 4096, true);
        inputLut_ = make_lut(true);
        outputLut_ = make_lut(false);
        open(core_, cls(rm::kDisplayCore), 0, 0, 0x680000);
        opened_ = true;
        if (!blackwell()) {
            const uint64_t last = c_.info_.vram - 1;
            name_memory(core_, kNotifierMemory, notifier_, notifier_ + 4095, false);
            name_memory(core_, kAllMemory, 0, last, false);
        }

        // UEFI's picture goes off in an update of its own, before anything touches its link: a change from its DisplayPort mode
        // straight to ours never ended. The SORs' armed settings say what is still on.
        Commands off;
        if (!blackwell()) set(off, 0x208, {kNotifierMemory}); // SET_CONTEXT_DMA_NOTIFIER
        const size_t none = off.size();
        for (uint32_t i = 0; i < 4; i++)
            if (c_.bus_.rd32(0x688300 + i * 0x20) & 0xff) set(off, 0x300 + i * 0x20, {0});
        if (off.size() > none) {
            push(core_, off);
            update();
            // Left with a link but no picture, a monitor on another port may keep waking to look for one: it's told to sleep
            for (uint32_t left = portsInUse_ & ~o.id; left; left &= left - 1) {
                Output other;
                other.id = left & -left;
                dp_write(aux(other.id), 0x600, uint8_t(2)); // SET_POWER: asleep
                train(other, 0, {kDpRates[0], 0});
            }
        }
    }

    if (!h.window.cls) { // window 2n is for head n. Its channel comes after the core's, which has number 0
        open(h.window, cls(rm::kDisplayWindow), head * 2, 1 + head * 2, 0x690000 + head * 2 * 0x1000);
        if (!blackwell()) {
            const uint64_t last = c_.info_.vram - 1;
            name_memory(h.window, kNotifierMemory, notifier_, notifier_ + 4095, false);
            name_memory(h.window, kAllMemory, 0, last, false);
            name_memory(h.window, kPictureMemory, 0, last, true);
        }
    }
    if (h.pointerImage && !h.pointerOpen) {
        rm::DisplayPushbuffer none{};
        none.cls = cls(rm::kDisplayPointer);
        none.instance = head;
        none.subdevices = 1;
        ask_internal(rm::kDisplayPushbuffer, none);
        const rm::PointerChannelParams params{head, 0, 0};
        c_.alloc(kClient, root(), none.cls << 16 | head, none.cls, &params, sizeof params);
        h.pointerOpen = true;
    }

    rm::AssignSor assign{};
    assign.display = o.id;
    assign.flags = o.monitor.pcm ? 1 : 0; // one that can send sound
    assign = ask(rm::kAssignSor, assign);
    for (int i = 0; i < 4 && h.sor < 0; i++)
        if (assign.sor[i].displays & o.id) h.sor = i;
    if (h.sor < 0) fail("%s: the firmware assigns no SOR", o.name().c_str());

    Bus &bus = c_.bus_;
    const uint32_t infoframe = kInfoframe + head * kInfoframeStep;
    bus.wr32(infoframe, bus.rd32(infoframe) & ~1u); // no AVI infoframe
    if (o.display_port()) {
        try {
            start_link(h, o, m);
        } catch (const Error &) { // nothing is shown, and the next show() starts anew
            end_link(h);
            h.sor = -1;
            throw;
        }
    } else if (o.monitor.hdmi) {
        ask(rm::kHdmiSink, rm::HdmiSink{0, o.id, 0}); // no scrambling
        rm::HdmiEnable enable{};
        enable.display = o.id;
        enable.enable = 1;
        ask(rm::kHdmiEnable, enable);
        uint8_t info[17] = {0x82, 2, 13, 0, 0x10, 0x08, 0x08}; // RGB, the picture's own shape, all 256 levels
        info[5] |= m.hdisplay * 9 == m.vdisplay * 16 ? 0x20 : 0;
        for (const CtaMode &cta : kCta)
            if (cta.vic < 93 && cta.mode.hdisplay == m.hdisplay && cta.mode.vdisplay == m.vdisplay && cta.mode.clock == m.clock && cta.mode.htotal == m.htotal) info[7] = cta.vic;
        uint8_t sum = 0;
        for (const uint8_t b : info) sum = uint8_t(sum + b);
        info[3] = uint8_t(-sum);
        const auto bytes = [&](size_t at, size_t count) {
            uint32_t v = 0;
            for (size_t i = 0; i < count; i++) v |= uint32_t(info[at + i]) << 8 * i;
            return v;
        };
        const uint32_t words[] = {bytes(0, 3), bytes(3, 4), bytes(7, 3), bytes(10, 4), bytes(14, 3)};
        for (uint32_t i = 0; i < std::size(words); i++) bus.wr32(infoframe + 8 + i * 4, words[i]);
        bus.wr32(infoframe, bus.rd32(infoframe) | 1);
    }

    Commands c;
    if (!prepared_) {
        if (!blackwell()) set(c, 0x208, {kNotifierMemory}); // SET_CONTEXT_DMA_NOTIFIER
        for (uint32_t i = 0; i < 8; i++) {
            set(c, 0x1004 + i * 0x80, {0xf, 0});                                   // formats of 1 to 8 bytes a pixel; none rotated
            set(c, 0x1010 + i * 0x80, {0x7fff | 1 << 16 | 1 << 20}); // any width, an input LUT, no scaling
            if (blackwell()) set(c, 0x1014 + i * 0x80, {1u << i});    // WINDOW_SET_PHYSICAL
        }
        for (uint32_t i = 0; blackwell() && i < 4; i++) {
            set(c, 0x2060 + i * head_step(), {1u << i}); // HEAD_SET_TILE_MASK: each head draws with the tile of its number
            set(c, 0x6000 + i * 0x200, {0});       // TILE_SET_TILE_SIZE
        }
    }
    const uint32_t own = 0x2000 + head * head_step(); // the head's settings
    const uint32_t blankEndX = m.htotal - m.hsync_start - 1u, blankEndY = m.vtotal - m.vsync_start - 1u; // counted from the sync's second pixel and line
    set(c, 0x300 + uint32_t(h.sor) * 0x20, {(o.display_port() ? o.protocol : o.protocol == rm::kTmdsB ? 2u : 1u) << 8 | 1u << head}); // SOR_SET_CONTROL
    set(c, own + 0x20, {o.id});
    set(c, own + 0x4c, {pair(p.width, p.height)}); // the viewport, in and out: the head enlarges
    set(c, own + 0x58, {pair(m.hdisplay, m.vdisplay)});
    set(c, own + 0x64, {pair(m.htotal, m.vtotal), pair(m.hsync_end - m.hsync_start - 1u, m.vsync_end - m.vsync_start - 1u), pair(blankEndX, blankEndY), pair(blankEndX + m.hdisplay, blankEndY + m.vdisplay)});
    set(c, own + 0x74, {1}); // not interlaced
    set(c, own + 0x8, {0});
    set(c, own + 0xc, {m.clock * 1000});
    set(c, own + 0x28, {m.clock * 1000});
    if (blackwell()) set(c, own + 0xc0, {0, 0}); // the same two clocks' bits above 2 GHz
    set(c, own + 0x30, {4 | 1 << 4 | 1 << 8 | 1 << 12}); // what the head may use: a cursor of 256x256, an output LUT, scaling
    set(c, own + 0x18, {0});                             // no dithering
    set(c, own, {0});                             // RGB, all levels
    set(c, own + 0x4, {(m.nhsync ? 1u << 2 : 0) | (m.nvsync ? 1u << 3 : 0) | 4 << 4 | 0x3fu << 26}); // 24 bits a pixel
    if (!prepared_)
        for (uint32_t i = 0; i < 8; i++) set(c, 0x1000 + i * 0x80, {i / 2}); // which head a window is for: alone in an update
    push(core_, c);
    prepared_ = true;
    update();

    c.clear();
    set(c, own + 0x280, {1 | 2 << 2 | 1029 << 8, ~0u}); // the head's output LUT: 10 bits, interpolated
    if (blackwell()) set(c, own + 0x158, {high(outputLut_), low(outputLut_)});
    else set(c, own + 0x288, {kAllMemory, uint32_t(outputLut_ >> 8)});
    if (h.pointerImage) {
        set(c, own + 0x9c, {1u << 31 | 2 << 8 | 0xcf, 0xff | 2 << 8 | 7 << 12}); // on, 128x128 A8R8G8B8, premultiplied
        if (blackwell()) {
            set(c, own + 0x170, {high(h.pointerImage)});
            set(c, own + 0x178, {low(h.pointerImage)});
        } else {
            set(c, own + 0x88, {kAllMemory});
            set(c, own + 0x90, {uint32_t(h.pointerImage >> 8)});
        }
    }
    push(core_, c);
    c.clear();
    set(c, 0x308, {1}); // SET_PRESENT_CONTROL: with the next frame
    set(c, 0x224, {pair(p.width, p.height), 0, 0xcf, p.pitch >> 6}); // SET_SIZE, SET_STORAGE, SET_PARAMS: A8R8G8B8, SET_PLANAR_STORAGE
    if (!blackwell()) set(c, 0x240, {kPictureMemory});
    show_from(c, p.vram);
    set(c, 0x290, {0}); // from its first pixel on
    set(c, 0x298, {pair(p.width, p.height)});
    set(c, 0x2a4, {pair(p.width, p.height)});
    set(c, 0x400, {0x10000, 0, 0, 0, 0, 0x10000, 0, 0, 0, 0, 0x10000, 0}); // colors as they are
    set(c, 0x440, {2 << 2 | 1029 << 8});
    if (blackwell()) set(c, 0x688, {high(inputLut_), low(inputLut_)});
    else set(c, 0x444, {kAllMemory, uint32_t(inputLut_ >> 8)});
    set(c, 0x2ec, {255 << 4, 0xff, 0x4422, 0xffff0000, 0xffff0000, 0xffff0000, 0xffff0000}); // opaque, whatever its alpha says
    if (blackwell()) set(c, 0x650, {high(notifier_ + h.notifier(0)), low(notifier_ + h.notifier(0))}), set(c, 0x220, {0});
    else set(c, 0x21c, {kNotifierMemory, h.notifier(0)});
    set(c, 0x370, {1, h.window_bit()}); // together with the core
    set(c, 0x200, {1});
    push(h.window, c);
    update(&h);
    h.width = p.width, h.height = p.height;
    h.flips = h.silent = 0, h.flipUntil = 0;
    pointer(false, 0, 0, head);
    try {
        start_sound(h, o);
    } catch (const Error &e) { // the picture is what counts
        h.soundDisplay = 0;
        c_.bus_.log(std::string("no sound on the monitor: ") + e.what());
    }
}
bool Display::settled(uint32_t head) {
    Head &h = head_[head];
    if (!h.flipUntil) return true;
    // Never told: rather a torn picture than five a second
    if (h.silent >= kSilentFlips) return c_.bus_.rd32(h.window.user + 4) == h.window.put * 4;
    // The card fetches the commands long before the next frame begins. Only the notifier says that it has begun with this picture
    if (!(c_.vram_rd32(notifier_ + h.notifier(h.flips % 2)) >> 30)) {
        if (c_.bus_.now_us() < h.flipUntil) return false;
        if (++h.silent == kSilentFlips) printf("the display engine doesn't say when a frame begins\n"), fflush(stdout);
    } else {
        h.silent = 0;
    }
    h.flipUntil = 0;
    return true;
}
bool Display::flip(const Picture &p, uint32_t head) {
    Head &h = head_[head];
    if (h.sor < 0 || p.width != h.width || p.height != h.height) fail("a flip to a picture of %ux%u while %ux%u are shown", p.width, p.height, h.width, h.height);
    if (!settled(head)) return false;
    const uint32_t notifier = h.notifier(++h.flips % 2); // the other one gets a word when this picture replaces its own
    for (uint32_t i = 0; i < 16; i += 4) c_.vram_wr32(notifier_ + notifier + i, 0);
    c_.vram_rd32(notifier_ + notifier); // it has arrived
    Commands c;
    if (!blackwell()) set(c, 0x220, {notifier});
    else set(c, 0x650, {high(notifier_ + notifier), low(notifier_ + notifier)});
    show_from(c, p.vram);
    set(c, 0x370, {0, 0}); // the core has nothing new
    set(c, 0x200, {1});
    push(h.window, c);
    h.flipUntil = c_.bus_.now_us() + 200000; // over four frames at 24 Hz
    return true;
}
bool Display::pointer(bool on, int32_t x, int32_t y, uint32_t head) {
    const uint32_t channel = kPointer + head * 0x1000;
    if (!head_[head].pointerOpen || (c_.bus_.rd32(channel + 8) & 0x3f) < 2) return false; // no room
    if (!on) x = y = kNowhere;
    c_.bus_.wr32(channel + 0x208, uint32_t(x & 0xffff) | uint32_t(y & 0xffff) << 16);
    c_.bus_.wr32(channel + 0x200, 1);
    return true;
}
void Display::hide(uint32_t head) {
    Head &h = head_[head];
    if (h.sor < 0) return;
    try {
        end_sound(h);
    } catch (const Error &) { // the picture still has to go
    }
    Commands c;
    set(c, 0x308, {0});
    static constexpr uint32_t kPlaces[2][3] = {{0x240, 0x444, 0x21c}, {0x670, 0x68c, 0x654}}; // of the picture, the LUT, the notifier
    for (const uint32_t place : kPlaces[blackwell()]) set(c, place, {0});
    set(c, 0x370, {1, h.window_bit()});
    set(c, 0x200, {1});
    push(h.window, c);
    c.clear();
    const uint32_t own = 0x2000 + head * head_step();
    set(c, own + (blackwell() ? 0x15c : 0x288), {0});
    if (h.pointerOpen) {
        set(c, own + 0x9c, {0xcf});
        set(c, own + (blackwell() ? 0x178 : 0x88), {0});
    }
    set(c, 0x300 + uint32_t(h.sor) * 0x20, {0});
    push(core_, c);
    update(&h);
    const uint32_t infoframe = kInfoframe + head * kInfoframeStep;
    c_.bus_.wr32(infoframe, c_.bus_.rd32(infoframe) & ~1u);
    end_link(h);
    h.sor = -1;
}

void Display::stop() {
    if (!started_) return;
    for (uint32_t i = 0; i < kHeads; i++) hide(i);
    for (uint32_t i = 0; i < kHeads; i++) {
        if (head_[i].pointerOpen) c_.free(kClient, cls(rm::kDisplayPointer) << 16 | i);
        if (const Channel &w = head_[i].window; w.cls) c_.free(kClient, w.cls << 16 | w.instance);
        head_[i].pointerOpen = false, head_[i].window = {};
    }
    if (opened_)
        for (const uint32_t object : {core_.cls << 16, root()}) c_.free(kClient, object);
    if (tells_) c_.free(kClient, kInterruptHandle), c_.free(kClient, kHotplugHandle);
    tells_ = false;
    for (const uint32_t object : {kCommonHandle, kSubdeviceHandle, kDeviceHandle, kClient}) c_.free(kClient, object);
    started_ = opened_ = prepared_ = false;
}

} // namespace windfall::nvidia
