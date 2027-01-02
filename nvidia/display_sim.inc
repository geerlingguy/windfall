// SPDX-License-Identifier: MIT
// Part of gsp_sim.cpp's Card: the display engine, and the firmware's side of it. An HDMI monitor on display 0x100, and
// DisplayPort connectors on 0x200 to 0x800, as on the RTX 3060: empty, or with a monitor on 0x200. Blackwell's
// takes addresses where the RTX 3060's takes names. What the monitor would show is compared with the picture in VRAM.

DisplayChannel screenCore;
HeadState second = second_head();
static HeadState second_head() { HeadState h; h.sorNumber = 2; return h; }

uint32_t headNow = 0, lastOff = 0; // lastOff: the head whose picture went off last
template <class F> void on_head(uint32_t head, F f) {
    CHECK(head < 2);
    if (head == headNow) return f();
    const uint32_t before = headNow;
    std::swap(static_cast<HeadState &>(*this), second), headNow = head;
    f();
    std::swap(static_cast<HeadState &>(*this), second), headNow = before;
}
static uint32_t display_class(uint32_t kind) { return (gb ? 0xca00 : ad && (kind == 0x70 || kind == 0x7d) ? 0xc700 : 0xc600) | kind; }
uint64_t screenMemory = 0;
DpMonitor dp; // on 0x200, if it's plugged in; the firmware trains its link when told
uint32_t uefiSor = 0; // what UEFI left on: 0x901 on number 1 when it had a picture on DisplayPort
uint32_t streams = 0, streamHz = 0, repeaters = 0, repeatersTrained = 0; // repeaters: on the way to it
uint8_t repeaterMode = 0;
uint32_t dpBusy = 0; // so many trainings are put off
uint32_t soundOn = 0, soundMuted = 0x300, soundTold = 0, sounds = 0; // displays, as bits
bool flushed = true;
bool framesPass = true;                  // false: a flip waits for next_frame()
bool testPicture = true;

bool hdmiPlugged = true, otherMonitor = false, fastMonitor = false, noEvents = false;
uint32_t hotplugClient = 0, asked = 0; // asked: how often whether there is a monitor
void tell(uint32_t came, uint32_t went, bool interrupt = false) { // or the display that asks for attention
    if (!hotplugClient) return;
    Bytes b(29 + (interrupt ? 4 : 8));
    words(b, 0, {hotplugClient, 0x7e0000u + interrupt, interrupt ? 7u : 1u, 0, 0, 0, uint32_t(b.size() - 29)});
    memcpy(&b[29], &came, 4);
    if (!interrupt) memcpy(&b[33], &went, 4);
    answer(0x1003, b);
}
static Bytes monitor_edid(bool other = false, bool fast = false) {
    Bytes e(256);
    windfall::one_mode_edid(nullptr, other ? windfall::Mode{25200, 640, 656, 752, 800, 480, 490, 492, 525, true, true} : *windfall::cta_mode(4), e.data());
    e[126] = 1;
    e[127] = uint8_t(e[127] - 1);
    uint8_t cta[] = {2, 3, 4 + 10, 0, 0x23, 0x09, 0x07, 0x05, 0x65, 0x03, 0x0c, 0x00, 0x10, 0x00}; // stereo at 32 to 48 kHz, 16 and 24 bits; HDMI, at 1.0.0.0
    std::copy(std::begin(cta), std::end(cta), e.begin() + 128);
    if (fast) { // also at 120 Hz: the same timing in half the time
        std::copy(e.begin() + 54, e.begin() + 72, e.begin() + 142);
        e[142] = uint8_t(14850), e[143] = 14850 >> 8;
    }
    uint8_t sum = 0;
    for (size_t i = 128; i < 255; i++) sum = uint8_t(sum + e[i]);
    e[255] = uint8_t(-sum);
    return e;
}
static constexpr uint32_t kDisplays = 0xf00;
void train_link(uint32_t command, uint32_t data) {
    const uint32_t lanes = data & 31, rate = data >> 8 & 0xff, target = data >> 19;
    CHECK(!uefiSor); // a link that still carries a picture: the RTX 3060's display engine got stuck
    CHECK((command & ~0x80u) == 0x2003 && !(data & 0x7e0e0));
    if (!lanes) { // off, and only once nothing is shown
        CHECK(!picture && !target && !(command & 0x80));
        dp.on = false, dp.fed = false, dp.lanes = 0, streams = 0;
        return;
    }
    CHECK(!!(command & 0x80) == !!(dp.dpcd[2] & 0x80) && sorOf == 0x200 && !picture);
    if (target) { // the one next to the card first
        CHECK(repeaterMode == 0xaa && target == repeaters - repeatersTrained);
        repeatersTrained++;
        return;
    }
    CHECK(repeatersTrained == repeaters);
    repeatersTrained = 0;
    dp.on = dp.fed = true, dp.rate = uint8_t(rate), dp.lanes = uint8_t(lanes), dp.drive = 9;
    dp.dpcd[0x100] = dp.rate, dp.dpcd[0x101] = uint8_t(lanes | (command & 0x80));
    for (uint32_t i = 0; i < 4; i++) dp.dpcd[0x103 + i] = dp.drive;
    for (const auto &[told, pattern] : {std::pair<uint8_t, uint8_t>{0x21, 1}, {7, 4}, {0, 0}}) dp.dpcd[0x102] = told, dp.pattern = pattern, dp.train();
}

// The firmware's calls. False: not one of the display's
bool display_control(uint32_t client, uint32_t object, uint32_t command, const Bytes &p, Bytes &b) {
    uint32_t head = 0;
    if (command >> 16 == 0x73 && p.size() >= 8) {
        const uint32_t d = at<uint32_t>(p, 4);
        head = command == 0x731362 ? d : second.sorOf == d;
        if (command == 0x731152) {
            CHECK((!picture || sorOf != d) && (!second.picture || second.sorOf != d) && !(picture && second.picture)); // it is for a head without a picture
            head = picture ? 1 : second.picture ? 0 : lastOff;
            (head ? sorOf : second.sorOf) &= ~d;
        }
    }
    bool known = false;
    on_head(head, [&] { known = control_on_head(client, object, command, p, b); });
    return known;
}
bool control_on_head(uint32_t client, uint32_t object, uint32_t command, const Bytes &p, Bytes &b) {
    const bool internal = command == 0x20800a01 || command == 0x20800a49 || command == 0x20800a58;
    if (command == 0x20800301) {
        const uint32_t index = at<uint32_t>(p, 0);
        CHECK(class_of(client, object) == 0x2080 && p.size() == 20 && at<uint32_t>(p, 4) == 2 && !at<uint32_t>(p, 8) && !at<uint64_t>(p, 12) && (index == 1 || index == 7));
        if (index == 7) hotplugClient = client;
        return true;
    }
    if (!internal && command >> 16 != 0x73) return false;
    if (internal) CHECK(client == 0xc1e00004 && object == 0xcaf00001);
    else CHECK(class_of(client, object) == 0x73 && at<uint32_t>(p, 0) == 0);
    const auto display = [&] {
        const uint32_t d = at<uint32_t>(p, 4);
        CHECK(d && !(d & (d - 1)) && d & kDisplays);
        return d;
    };
    switch (command) {
    case 0x20800a49:
        CHECK(p.size() == 24 && at<uint64_t>(p, 8) == 0x10000 && at<uint32_t>(p, 16) == 2 && at<uint32_t>(p, 20) == 2 && !screenMemory);
        screenMemory = at<uint64_t>(p, 0);
        CHECK(!(screenMemory & 0xffff));
        for (uint32_t i = 0; i < 0x10000; i += 4) CHECK(vram<uint32_t>(screenMemory + i) == 0);
        break;
    case 0x20800a01:
        CHECK(p == Bytes(36));
        set(b, 24 + 4, 0xffu);
        break;
    case 0x20800a58: {
        const uint32_t cls = at<uint32_t>(p, 0x1c), instance = at<uint32_t>(p, 0x20), head = cls == display_class(0x7e) ? instance / 2 : instance;
        CHECK(head < 2 && (cls != display_class(0x7e) || !(instance & 1)) && (cls != display_class(0x7d) || !instance));
        if (cls == display_class(0x7a)) { // the pointer's has no memory
            for (uint32_t i = 0; i < 0x38; i += 4) CHECK(at<uint32_t>(p, i) == (i == 0x1c ? cls : i == 0x20 ? head : i == 0x30 ? 1u : 0u));
            on_head(head, [&] { pointerBuffer = true; });
            break;
        }
        CHECK(p.size() == 0x38 && at<uint32_t>(p, 0) == 2 && at<uint64_t>(p, 16) == 4095 && at<uint32_t>(p, 0x18) == 0);
        CHECK(at<uint32_t>(p, 0x24) == 1 && at<uint32_t>(p, 0x28) == 1 && at<uint32_t>(p, 0x2c) == 0 && at<uint32_t>(p, 0x30) == 1);
        CHECK(cls == display_class(0x7d) || cls == display_class(0x7e));
        on_head(head, [&] {
            DisplayChannel &c = cls == display_class(0x7d) ? screenCore : screenWindow;
            CHECK(!c.open);
            c.commands = at<uint64_t>(p, 8);
            CHECK(c.commands && !(c.commands & 4095));
        });
        break;
    }
    case 0x731365: CHECK(p.size() == 4); break;
    case 0x731369:
        CHECK(p.size() == 64 && at<uint32_t>(p, 4) == ~0u);
        set(b, 24 + 8, 4u);
        b[24 + 26] = 1;
        break;
    case 0x731341: { // a request to the monitor
        CHECK(p.size() == 48 && display() == 0x200 && !p[9] && !at<uint32_t>(p, 40) && !at<uint32_t>(p, 44));
        const uint32_t kind = at<uint32_t>(p, 12), address = at<uint32_t>(p, 16), size = at<uint32_t>(p, 36) + 1;
        CHECK(kind < 16 && address < 1 << 20 && size <= 16 && (!p[8] || (size == 1 && !(kind & 5))));
        uint32_t count = 0, reply = 0;
        if (address >= 0xf0000) { // the repeaters answer
            CHECK(kind == 8 || kind == 9);
            const uint8_t caps[8] = {0x14, 0x14, uint8_t(repeaters ? 0x80 >> (repeaters - 1) : 0), repeaterMode, 4, 0, 0, 0};
            if (!repeaters) reply = 1;
            else if (kind == 8) {
                CHECK(address == 0xf0003 && size == 1);
                repeaterMode = p[20], count = 1;
            } else for (count = 0; count < size; count++) b[24 + 20 + count] = caps[(address + count) & 7];
        } else {
            Bytes q{uint8_t(kind << 4 | address >> 16), uint8_t(address >> 8), uint8_t(address)};
            if (!p[8]) q.push_back(uint8_t(size - 1));
            if (!p[8] && !(kind & 1)) q.insert(q.end(), p.begin() + 20, p.begin() + 20 + size);
            const auto r = dp.answer(q);
            reply = r.empty() ? 3 : r[0] >> 4;
            if (r.size() > 1) std::copy(r.begin() + 1, r.end(), b.begin() + 24 + 20), count = uint32_t(r.size() - 1);
            else if (!reply && !(kind & 1) && !p[8]) count = size;
        }
        set(b, 24 + 36, count);
        set(b, 24 + 40, reply);
        break;
    }
    case 0x731343: {
        CHECK(p.size() == 28 && display() == 0x200 && !at<uint32_t>(p, 16) && !at<uint32_t>(p, 20) && !at<uint32_t>(p, 24));
        const uint32_t data = at<uint32_t>(p, 12);
        if (dpBusy) { // it wants time first
            dpBusy--;
            set(b, 12, 3u);
            set(b, 24 + 20, 5u);
            break;
        }
        train_link(at<uint32_t>(p, 8), data);
        if (data & 31 && !(data >> 19) && !dp.receives()) set(b, 24 + 16, 1u << 31 | 1 << 5);
        break;
    }
    case 0x731362: { // for 1280x720 at 60 or 120 Hz: worked out by hand from nouveau's formulas
        CHECK(p.size() == 84 && at<uint32_t>(p, 4) == headNow && at<uint32_t>(p, 8) == sorNumber && at<uint32_t>(p, 12) == 1 && at<uint32_t>(p, 16) == 1 && !at<uint32_t>(p, 20));
        CHECK(dp.receives() && p[68] == !!(dp.dpcd[2] & 0x80) && at<uint32_t>(p, 72) == 64);
        const uint32_t want[] = {at<uint32_t>(p, 76), at<uint32_t>(p, 24), at<uint32_t>(p, 28)};
        const double symbols = dp.rate * 27e6, pixels = fastMonitor && want[2] < 1860 * symbols / 148.5e6 ? 148.5e6 : 74.25e6, lanes = dp.lanes;
        const double ratio = pixels * 3 / (symbols * lanes);
        CHECK(want[0] == std::max(22u, uint32_t(8 + 6 / lanes + ratio * (1 - ratio) * 64 + 1e-3)));
        CHECK(std::abs(want[1] - (std::floor(370 - 12 - std::floor((6 + 12 / lanes) * pixels / symbols)) * symbols / pixels - 4 - (lanes == 1 ? 9 : lanes == 2 ? 6 : 3))) < 1.01);
        CHECK(std::abs(want[2] - (1240 * symbols / pixels - 1 - (lanes == 1 ? 39 : lanes == 2 ? 21 : 12))) < 1.01);
        streams++, streamHz = uint32_t(pixels);
        break;
    }
    case 0x730102: CHECK(p == Bytes(12)); set(b, 24 + 8, 4u); break;
    case 0x730287: CHECK(p == Bytes(8)); set(b, 24 + 4, 0xfu); break;
    case 0x730107: CHECK(p == Bytes(12)); set(b, 24 + 4, kDisplays); break;
    case 0x73028b:
        CHECK(p.size() == 56);
        set(b, 24 + 12, 2u);
        set(b, 24 + 16, display() == 0x100 ? 1u : display() == 0x200 ? 9u : 8u);
        break;
    case 0x730250:
        CHECK(p.size() == 72);
        set(b, 24 + 16, 1u);
        set(b, 24 + 24, display() == 0x100 ? 0x61u : 0x46u);
        break;
    case 0x730108:
        CHECK(p.size() == 16 && at<uint32_t>(p, 4) == 0);
        asked++;
        set(b, 24 + 8, at<uint32_t>(p, 8) & ((fault == NO_MONITOR || !hdmiPlugged ? 0u : 0x100u) | (dp.plugged ? 0x200u : 0u)));
        break;
    case 0x730245: {
        CHECK(p.size() == 16 + 2048 && display() == 0x100 && hdmiPlugged);
        const Bytes e = monitor_edid(otherMonitor);
        set(b, 24 + 8, uint32_t(e.size()));
        std::copy(e.begin(), e.end(), b.begin() + 24 + 16);
        break;
    }
    case 0x731152:
        CHECK(p.size() == 80 && p[8] == 0 && at<uint32_t>(p, 76) == 1 && (display() & 0x300) && screenCore.open);
        sorOf = display();
        set(b, 24 + 40 + sorNumber * 8, sorOf);
        break;
    case 0x730293: CHECK(p.size() == 12 && display() == sorOf && at<uint32_t>(p, 8) == 0); break;
    case 0x730273: CHECK(p.size() == 12 && display() == sorOf && p[8] == 1); hdmiOn = true; break;
    case 0x730288:
        CHECK(p.size() == 60 && display() == 0x100 && picture && at<uint32_t>(p, 8) == 1 && at<uint32_t>(p, 12) == 10 && at<uint32_t>(p, 16) == headNow);
        CHECK(p[21] == 3 && p[24] == 0x10 && !p[20]);
        soundOn |= 0x100;
        break;
    case 0x730275:
        CHECK(p.size() == 12 && display() == 0x100 && p[8] < 2);
        soundMuted = (soundMuted & ~0x100u) | (p[8] ? 0x100 : 0);
        if (p[8]) soundOn &= ~0x100u;
        break;
    case 0x731150: CHECK(p.size() == 12 && display() == 0x200 && p[8] < 2); soundOn = (soundOn & ~0x200u) | (p[8] ? 0x200 : 0); break;
    case 0x731359: CHECK(p.size() == 12 && display() == 0x200 && at<uint32_t>(p, 8) < 2); soundMuted = (soundMuted & ~0x200u) | (p[8] ? 0x200 : 0); break;
    case 0x731144: {
        CHECK(p.size() == 120 && at<uint32_t>(p, 116) == headNow);
        if (!at<uint32_t>(p, 112)) { // gone, while the picture is still there
            CHECK(soundTold & display() && picture && !at<uint32_t>(p, 8));
            soundTold &= ~display();
            break;
        }
        const uint32_t name = p[16] & 31, size = 4 + p[14] * 4u;
        CHECK(at<uint32_t>(p, 8) == 96 && at<uint32_t>(p, 108) == 3); // all of the ELD, and 48 kHz
        CHECK(!(soundTold & sorOf) && display() == sorOf && soundOn & sorOf && !(soundMuted & sorOf) && at<uint32_t>(p, 112) == 3);
        CHECK(p[12] == 0x10 && size >= 23 + name && size < 23 + name + 4 && (p[17] >> 2 & 3) == (sorOf == 0x200) && p[17] >> 4 == 1);
        CHECK(p[12 + 20 + name] == 9 && p[12 + 21 + name] == 7 && p[12 + 22 + name] == 5 && p[19] == 1);
        soundTold |= sorOf, sounds++;
        break;
    }
    default: bad("display command 0x%x", command);
    }
    return true;
}
void display_object(uint32_t cls, uint32_t above, uint32_t object, const Bytes &a) {
    if (cls == 0x73 || cls == display_class(0x70)) {
        CHECK(above == 0x80 && a.empty() && screenMemory && (cls == 0x73 || object == display_class(0x70) << 16));
        return;
    }
    const uint32_t instance = object & 0xffff, head = cls == display_class(0x7e) ? instance / 2 : instance;
    CHECK(above == display_class(0x70) && object >> 16 == cls && head < 2 && at<uint32_t>(a, 0) == instance);
    CHECK((cls != display_class(0x7e) || !(instance & 1)) && (cls != display_class(0x7d) || !instance));
    on_head(head, [&] { object_on_head(cls, instance, a); });
}
void object_on_head(uint32_t cls, uint32_t instance, const Bytes &a) {
    if (cls == display_class(0x7a)) {
        CHECK(a.size() == 16 && !at<uint32_t>(a, 4) && !at<uint64_t>(a, 8) && pointerBuffer && !pointerOpen);
        pointerOpen = true;
        return;
    }
    CHECK(a.size() == 0x28);
    for (uint32_t i = 0; i < 0x28; i += 4) CHECK(at<uint32_t>(a, i) == (i == 0x20 ? 1u : i ? 0u : instance));
    DisplayChannel &c = cls == display_class(0x7d) ? screenCore : screenWindow;
    CHECK(c.commands && !c.open);
    c.open = true;
    c.get = 0;
}
void display_free(uint32_t cls) {
    for (HeadState *const h : {static_cast<HeadState *>(this), &second}) {
        if (cls == display_class(0x7a)) h->pointerOpen = h->pointerBuffer = false;
        if (cls != display_class(0x7d) && cls != display_class(0x7e)) continue;
        CHECK(!h->picture); // it is taken off first
        if (cls == display_class(0x7e)) h->screenWindow = {};
        else screenCore = {};
    }
}

// The second head's registers, as the first's
uint32_t head_of(uint32_t &r) {
    for (const auto &[from, size, step] : {std::tuple{0x690000u, 0x1000u, 0x2000u}, {0x6d8000u, 0x1000u, 0x1000u}, {0x6f0000u, 0x100u, 0x400u}, {0x616330u, 4u, 0x800u}})
        if (r >= from + step && r < from + step + size) return r -= step, 1;
    return 0;
}
bool display_read(uint32_t r, uint32_t &v) {
    const uint32_t head = head_of(r);
    bool known = false;
    on_head(head, [&] { known = read_on_head(r, v); });
    return known;
}
bool display_write(uint32_t r, uint32_t v) {
    const uint32_t head = head_of(r);
    bool known = false;
    on_head(head, [&] { known = write_on_head(r, v); });
    return known;
}
bool read_on_head(uint32_t r, uint32_t &v) {
    if (r == 0x70000 && !gb) v = 0, flushed = true;
    else if (r == 0x680004) v = screenCore.get;
    else if (r == 0x690004) v = screenWindow.get;
    else if (r == 0x6d8008) v = pointerOpen ? pointerRoom : 0;
    else if (r >= 0x688300 && r < 0x688380 && !(r & 31)) v = r == 0x688320 && uefiSor ? uefiSor : r == 0x688320 || r == 0x688340 ? screenCore.used[r - 0x688000] : 0x100;
    else if (r == 0x616330) v = picture ? uint32_t(time / 20 % 750) : 0;
    else if (r == 0x6f0000 || r == 0x6f00c0) v = infoframe[r];
    else return false;
    return true;
}
bool write_on_head(uint32_t r, uint32_t v) {
    if (r == 0x70000 && !gb) CHECK(v == 1);
    else if (r == 0x680000) display_commands(screenCore, 0, v);
    else if (r == 0x690000) display_commands(screenWindow, 1 + headNow * 2, v);
    else if (r == 0x6d8208 || r == 0x6d8200) {
        CHECK(pointerOpen && pointerRoom && (r & 8 || v == 1));
        (r & 8 ? pointerNext : pointerAt) = r & 8 ? v : pointerNext;
    }
    else if (r >= 0x6f0000 && r < 0x6f001c) {
        CHECK(r == 0x6f0000 || !(infoframe[0x6f0000] & 1)); // changed only while it isn't sent
        infoframe[r] = v;
    } else if (r == 0x6f00c0 || r == 0x6f00cc) {
        CHECK(r == 0x6f00c0 || (v == 0x10 && !(infoframe[0x6f00c0] & 1)));
        infoframe[r] = v;
    } else return false;
    return true;
}
void display_commands(DisplayChannel &c, uint32_t id, uint32_t put) {
    CHECK(c.open && flushed && put < 4096 && !(put & 3));
    flushed = false;
    for (uint32_t steps = 0; c.get != put && steps < 1024; steps++) {
        const uint32_t header = vram<uint32_t>(c.commands + c.get);
        if (header >> 29 == 1) {
            c.get = header & 0xffc;
            continue;
        }
        const uint32_t count = header >> 18 & 0x3ff;
        uint32_t method = header & (gb ? 0xfffc : 0x3ffc);
        CHECK(!(header >> 28) && count && !(header & (gb ? 0x30003 : 0x3c003)) && c.get + 4 + count * 4 <= put);
        for (uint32_t i = 0; i < count; i++, method += 4) {
            const uint32_t v = vram<uint32_t>(c.commands + c.get + 4 + i * 4);
            c.next[method] = v;
            if (method == 0x200) display_update(c, id, v);
        }
        c.get += 4 + count * 4;
    }
    CHECK(c.get == put);
}
// The memory behind a name, for one channel
std::pair<uint64_t, uint64_t> named(uint32_t id, uint32_t handle, bool hugePages) {
    uint32_t slot = id << 6;
    for (uint32_t h = handle; h; h >>= 10) slot ^= h & 1023;
    for (uint32_t i = 0; i < 1024; i++, slot = (slot + 1) & 1023) {
        const uint32_t name = vram<uint32_t>(screenMemory + slot * 8), context = vram<uint32_t>(screenMemory + slot * 8 + 4);
        if (!name) break;
        if (name != handle || context >> 25 != id) continue;
        CHECK((context & 0x3fff) == 3); // the client's number
        const uint64_t o = screenMemory + (context >> 9 & 0xffe0);
        CHECK(o >= screenMemory + 0x2000 && vram<uint32_t>(o) == (hugePages ? 5u : 0x45u));
        const auto wide = [&](uint64_t a) { return (uint64_t(vram<uint32_t>(a + 4)) << 32 | vram<uint32_t>(a)) << 8; };
        return {wide(o + 4), wide(o + 12) + 255};
    }
    bad("channel %u knows no memory 0x%x", id, handle);
    return {0, 0};
}
// Blackwell's: an address, whose lower half says that it is on, in VRAM, and rows; 0 if it's off
uint64_t direct(DisplayChannel &c, uint32_t highAt, uint32_t lowAt) {
    const uint32_t lower = c.used[lowAt];
    if (!lower) return 0;
    CHECK((lower & 15) == 5);
    return uint64_t(c.used[highAt]) << 32 | (lower & ~15u);
}
uint64_t place(uint32_t id, uint32_t highAt, uint32_t lowAt, uint32_t name, uint32_t offset, bool hugePages = false) {
    DisplayChannel &c = id ? screenWindow : screenCore;
    if (gb) {
        CHECK(!c.used.count(name)); // it has no such register
        return direct(c, highAt, lowAt);
    }
    return named(id, c.used[name], hugePages).first + (uint64_t(c.used[offset]) << 8);
}
uint64_t flip_notifier(DisplayChannel &c) { // where the window's flips are told
    return gb ? direct(c, 0x650, 0x654) : named(1 + headNow * 2, c.used[0x21c], false).first + c.used[0x220];
}
void next_frame() { // the monitor's: a flip under way takes place
    if (!flipNotifier) return;
    CHECK(!(vram<uint32_t>(flipNotifier) >> 30)); // cleared before
    set_vram(flipNotifier ^ 16, 2u << 30);
    set_vram(flipNotifier, 1u << 30);
    pictureAt = place(1 + headNow * 2, 0x658, 0x670, 0x240, 0x260, true);
    flips++;
    flipNotifier = 0;
}
void display_update(DisplayChannel &c, uint32_t id, uint32_t v) {
    CHECK(v == 1);
    c.waits = true;
    CHECK(!id || id == 1 + headNow * 2);
    if (!id && !uefiSor) { // which head it is for: the window says so, or the SOR that changes
        CHECK(!headNow);
        const uint32_t windows = c.next[0x21c], sor = 0x340; // the second head's
        CHECK(!windows || windows == 1 || windows == 4);
        const bool one = windows ? windows == 4 : c.next.count(sor) && c.next[sor] != c.used[sor];
        return on_head(one, [&] { update_on_head(c, id); });
    }
    update_on_head(c, id);
}
void update_on_head(DisplayChannel &c, uint32_t id) {
    const uint32_t window = 1u << headNow * 2;
    const bool together = id ? c.next[0x370] & 1 : c.next[0x21c] & window;
    if (id && !c.next[0x370]) { // the window alone: another picture like the last
        const uint64_t last = flip_notifier(c);
        for (const uint32_t place : {gb ? 0x658u : 0x260u, gb ? 0x670u : 0x220u, 0x650u, 0x654u})
            if (c.next.count(place)) c.used[place] = c.next[place];
        c.used[0x370] = c.used[0x374] = 0;
        CHECK(picture && pictureAt && c.used == c.next && !c.next[0x374] && flip_notifier(c) != last && !flipNotifier);
        flipNotifier = flip_notifier(c);
        if (framesPass) next_frame();
        c.waits = false;
        return;
    }
    if (id) CHECK(c.next[0x370] == 1 && c.next[0x374] == window);
    if (together && !(screenCore.waits && screenWindow.waits)) return;
    for (DisplayChannel *x : {&screenCore, &screenWindow})
        if (x->waits) x->used = x->next, x->waits = false;
    CHECK(screenCore.used[0x20c] == 0x1000 && screenCore.used[0x218] == 0);
    display_check(together);
    if (fault == DISPLAY_HANGS) return;
    if (gb) CHECK(!screenCore.used[0x208]);
    else CHECK(named(0, screenCore.used[0x208], false).second == named(0, screenCore.used[0x208], false).first + 4095);
    set_vram(gb ? direct(screenCore, 0x260, 0x264) : named(0, screenCore.used[0x208], false).first, 2u << 30);
}
void display_check(bool together) {
    auto &s = screenCore.used;
    auto &w = screenWindow.used;
    const uint32_t own = 0x2000 + headNow * (gb ? 0x800 : 0x400);
    const bool otherMonitor = this->otherMonitor && sorOf == 0x100;
    const uint32_t sor = s[0x300 + sorNumber * 0x20];
    CHECK(!s[0x300]);
    if (uefiSor) { // its picture goes off first, and nothing else changes with it
        CHECK(!sor && !together && s.count(0x300 + sorNumber * 0x20) && !s.count(own + 0x064));
        uefiSor = 0;
        return;
    }
    if (!sor) { // taken off
        lastOff = headNow;
        CHECK(!(soundTold & sorOf) && !(soundOn & sorOf) && soundMuted & sorOf); // its sound first
        CHECK(together && !w[0x240] && !w[0x444] && !s[own + 0x288] && !(s[own + 0x09c] >> 31) && !s[own + 0x088]);
        if (gb) CHECK(!w[0x670] && !w[0x68c] && !w[0x654] && !s[own + 0x15c] && !s[own + 0x178]);
        picture = false;
        return;
    }
    // 1280x720 at 60 Hz, counted from the second pixel and line of the syncs: 40 and 5 wide, 220 and 20 before the picture
    CHECK(s[own + 0x020] == sorOf && sor == ((sorOf == 0x200 ? 0x900u : 0x100u) | 1u << headNow));
    CHECK(sorOf == 0x200 ? dp.receives() && streams == 1 : hdmiOn);
    if (otherMonitor) CHECK(s[own + 0x064] == (525u << 16 | 800) && s[own + 0x068] == (1u << 16 | 95) && s[own + 0x06c] == (34u << 16 | 143) && s[own + 0x070] == (514u << 16 | 783));
    else CHECK(s[own + 0x064] == (750u << 16 | 1650) && s[own + 0x068] == (4u << 16 | 39) && s[own + 0x06c] == (24u << 16 | 259) && s[own + 0x070] == (744u << 16 | 1539));
    const uint32_t clock = otherMonitor ? 25200000 : fastMonitor && s[own + 0x00c] == 148500000 ? 148500000 : 74250000, shape = otherMonitor ? 480u << 16 | 640 : 720u << 16 | 1280;
    CHECK(s[own + 0x00c] == clock && s[own + 0x028] == clock && s[own + 0x074] == 1 && !s[own + 0x008] && !s[own + 0x000] && !s[own + 0x018]);
    CHECK(sorOf != 0x200 || streamHz == clock);
    clockHz = clock;
    const uint32_t size = pictureHeight << 16 | pictureWidth, pitch = w[0x230] * 64;
    CHECK(s[own + 0x04c] == size && s[own + 0x058] == shape && s[own + 0x004] == (0x3fu << 26 | 4 << 4 | (otherMonitor ? 3 << 2 : 0)) && s[own + 0x030] == 0x1114);
    for (uint32_t i = 0; i < 8; i++) CHECK(s[0x1000 + i * 0x80] == i / 2 && s[0x1004 + i * 0x80] == 0xf && s[0x1010 + i * 0x80] == 0x117fff);
    if (gb) {
        CHECK(s.count(own + 0x0c0) && !s[own + 0x0c0] && !s[own + 0x0c4]);
        for (uint32_t i = 0; i < 8; i++) CHECK(s[0x1014 + i * 0x80] == 1u << i);
        for (uint32_t i = 0; i < 4; i++) CHECK(s[0x2060 + i * 0x800] == 1u << i && s.count(0x6000 + i * 0x200) && !s[0x6000 + i * 0x200]);
    }
    CHECK((infoframe[0x6f0000] & 1) == (sorOf == 0x100));
    if (sorOf == 0x100) {
        CHECK(infoframe[0x6f0008] == 0x0d0282);
        uint32_t sum = 0x82 + 2 + 13;
        for (uint32_t r = 0x6f000c; r <= 0x6f0018; r += 4)
            for (uint32_t i = 0; i < 4; i++) sum += infoframe[r] >> 8 * i & 0xff;
        CHECK(!(sum & 0xff) && (infoframe[0x6f0010] & 0xff) == (otherMonitor ? 0 : 4)); // format 4, or none of the known
    }
    if (!together) return; // the windows' heads may only change without a window
    CHECK(s[own + 0x280] == (1 | 2 << 2 | 1029 << 8) && s[own + 0x284] == ~0u && w[0x440] == (2 << 2 | 1029 << 8));
    const uint64_t output = place(0, own + 0x158, own + 0x15c, own + 0x288, own + 0x28c), input = place(1 + headNow * 2, 0x688, 0x68c, 0x444, 0x448);
    const uint64_t pixels = place(1 + headNow * 2, 0x658, 0x670, 0x240, 0x260, true);
    CHECK(output && input && (gb || named(1 + headNow * 2, w[0x240], true).second == model.vram - 1) && w[0x224] == size && w[0x298] == w[0x224] && w[0x2a4] == w[0x224] && !w[0x290] && !w[0x228]);
    CHECK(w[0x22c] == 0xcf && pitch >= pictureWidth * 4 && pitch < pictureWidth * 4 + 256 && w[0x308] == 1 && w[0x2ec] == 0xff0 && w[0x2f0] == 0xff && w[0x2f4] == 0x4422);
    for (uint32_t i = 0; i < 12; i++) CHECK(w[0x400 + i * 4] == (i % 5 ? 0u : 0x10000u));
    if (gb) CHECK(direct(screenWindow, 0x650, 0x654) == direct(screenCore, 0x260, 0x264) + 0x100 + headNow * 32 && !w[0x220]);
    else named(1 + headNow * 2, w[0x21c], false);
    // Pixel by pixel: 8 bits to 10, through both tables, and back
    uint8_t through[256];
    for (uint32_t i = 0; i < 256; i++) {
        const uint32_t half = vram<uint32_t>(input + 0x20 + (i << 2 | i >> 6) * 8) & 0xffff;
        const double value = half ? (1 + (half & 1023) / 1024.0) * double(1u << (half >> 10)) / 32768.0 : 0; // 0 to 1
        const auto place = std::min(1023u, uint32_t(value * 1024));
        through[i] = uint8_t((vram<uint32_t>(output + 0x20 + place * 8) & 0xffff) >> 8);
        CHECK(through[i] == i);
    }
    pictureAt = pixels;
    if (pointerOpen) {
        CHECK(s[own + 0x09c] == 0x800002cf && s[own + 0x0a0] == 0x72ff);
        pointerPicture = place(0, own + 0x170, own + 0x178, own + 0x88, own + 0x90);
    }
    picture = true;
    pictures++;
    if (!testPicture) return;
    static constexpr uint32_t kBars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0};
    for (uint32_t i = 0; i < 8; i++) CHECK((vram<uint32_t>(pixels + 100 * 5120 + (i * 160 + 80) * 4) & 0xffffff) == kBars[i]);
    for (const uint32_t at : {0u, 1279u, 719u * 1280, 720u * 1280 - 1}) CHECK((vram<uint32_t>(pixels + at * 4) & 0xffffff) == 0xffffff);
    CHECK((vram<uint32_t>(pixels + 600 * 5120 + 640 * 4) & 0xffffff) == 0x7f7f7f);
}
