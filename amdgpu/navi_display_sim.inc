// SPDX-License-Identifier: MIT
// The display engine of the simulated cards of gfx11_sim.cpp and gfx12_sim.cpp: with CARD_PART the members of Card, without it
// the checks. The including file defines DCN41, NAVI(name) and SCREEN_CALLS for its driver's functions, and REG.
#ifdef CARD_PART
#define EACH(block, name, i) (REG(DMU, block##0_##name) + (i) * (REG(DMU, block##1_##name) - REG(DMU, block##0_##name)))
#if DCN41 // the DisplayPort monitor's connector: link C on DDC3, or link E on DDC5
#define LINK(block, name) REG(DMU, block##2##name)
#define DP_PINS(name) REG(DMU, DC_GPIO_DDC3_##name)
    static constexpr uint32_t kLink = 2;
#define HDMI(block, name) REG(DMU, block##3##name) // the adapter is on link D
    static constexpr uint32_t kHdmiLink = 3;
#else
#define LINK(block, name) REG(DMU, block##4##name)
#define DP_PINS(name) REG(DMU, DC_GPIO_DDC5_##name)
    static constexpr uint32_t kLink = 4;
#define HDMI(block, name) REG(DMU, block##0##name) // the adapter is on link A
    static constexpr uint32_t kHdmiLink = 0;
#endif
#if DCN41 // the front end that sends to the DisplayPort monitor
#define FRONT LINK
#else
#define FRONT(block, name) REG(DMU, block##0##name)
#endif
    std::vector<uint32_t> display; // the display firmware's commands: sub type, size, then the first payload dwords
    std::vector<uint8_t> i2c;
    size_t i2cAt = 0;
    uint32_t held[PPCLK_COUNT] = {}; // the display's clocks
    // A monitor with 1920x1080 at 60 Hz and 1280x720 behind a passive adapter in the DisplayPort connector on DDC4
    static std::vector<uint8_t> edid() {
        std::vector<uint8_t> e(256);
        const auto put = [&](size_t at, std::initializer_list<int> v) { for (const int x : v) e[at++] = uint8_t(x); };
        put(0, {0, 255, 255, 255, 255, 255, 255, 0, 0x5c, 0x85, 1, 0});
        for (unsigned i = 38; i < 54; ++i) e[i] = 1;
        put(54, {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e});
        put(72, {0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0, 0, 0, 0, 0, 0, 0x1a}); // too fast for the adapter
        put(90, {0x01, 0x1d, 0x00, 0x72, 0x51, 0xd0, 0x1e, 0x20, 0x6e, 0x28, 0x55, 0, 0, 0, 0, 0, 0, 0x1e});
        put(90 + 18, {0, 0, 0, 0xfc, 0, 'S', 'i', 'm', '\n', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '});
        put(126, {1});
        // Sound: PCM at 48 kHz with 16 and 24 bits, AC-3; front speakers; HDMI 1.4b
        put(128, {2, 3, 4 + 7 + 4 + 6, 0, 0x26, 0x09, 0x04, 0x05, 0x15, 0x07, 0x50, 0x83, 1, 0, 0, 0x65, 0x03, 0x0c, 0, 0x10, 0});
        for (const size_t b : {0, 128}) {
            uint8_t sum = 0;
            for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + e[b + i]);
            e[b + 127] = uint8_t(-sum);
        }
        return e;
    }
    std::map<uint32_t, uint32_t> sound; // the first endpoint's registers
    bool announced() const { return sound.count(0x54) && sound.at(0x54) >> 31; }
    bool i2cStuck = false; // until a SOFT_RESET
    bool adapterMoved = false; // to the DisplayPort monitor's connector on DDC5
    void i2c_transfer(uint32_t control) {
        const uint32_t first = reg[REG(DMU, DC_I2C_TRANSACTION0)], second = reg[REG(DMU, DC_I2C_TRANSACTION1)];
        const uint32_t setup = adapterMoved ? REG(DMU, DC_I2C_DDC5_SETUP) : REG(DMU, DC_I2C_DDC4_SETUP);
        const uint32_t mask = adapterMoved ? REG(DMU, DC_GPIO_DDC5_MASK) : REG(DMU, DC_GPIO_DDC4_MASK);
        if ((control >> 8 & 7) != (adapterMoved ? 4 : 3) || !(reg[setup] >> 6 & 1)) bad("I2C on a line without a monitor", control);
        if (!(reg[REG(DMU, DC_GPIO_AUX_CTRL_5)] >> (adapterMoved ? 16 : 15) & 1) || reg[mask] & 0x10101 ||
            (reg[REG(DMU, PHY_AUX_CNTL)] >> 16 & 3) != 1)
            bad("I2C on pins that are an AUX channel", control);
        if (first != 0x11100 || (second & 0xffff) != 0x3101 || i2c[2] != (i2c[0] | 1)) bad("odd I2C transactions", first);
        const uint8_t to = i2c[0] >> 1;
        reg[REG(DMU, DC_I2C_SW_STATUS)] = to == 0x50 ? 4 : 0x100; // this adapter doesn't say what it is
        for (uint32_t i = 0; to == 0x50 && i < second >> 16; ++i) i2c[3 + i] = edid()[(i2c[1] + i) % 256];
    }
    // A DisplayPort monitor, and what its link sends it
    DpMonitor dp;
    static DpMonitor::Block aux() {
        return {LINK(DP_AUX, _AUX_CONTROL), LINK(DP_AUX, _AUX_SW_CONTROL), LINK(DP_AUX, _AUX_ARB_CONTROL),
                LINK(DP_AUX, _AUX_INTERRUPT_CONTROL), LINK(DP_AUX, _AUX_SW_STATUS), LINK(DP_AUX, _AUX_SW_DATA)};
    }
    void dp_link(uint32_t r, uint32_t v) {
        if (r == aux().softwareControl && v & 1 && (!(reg[DP_PINS(MASK)] >> 16 & 1) || reg[REG(DMU, DC_GPIO_AUX_CTRL_5)] >> (12 + kLink) & 1))
            bad("an AUX request on pins that are DDC lines", v);
        const uint32_t back = reg[LINK(DIG, _DIG_BE_CNTL)];
#if DCN41
        const uint32_t ends[] = {reg[LINK(DIG, _DIG_BE_CLK_CNTL)], reg[FRONT(DIG, _DIG_FE_CLK_CNTL)]}; // mode 0 with a clock
        dp.fed = back >> (8 + kLink) & 1 && (ends[0] & 0x17) == 0x10 && (ends[1] & 0x17) == 0x10 && reg[LINK(DIG, _DIG_BE_EN_CNTL)] & 1 &&
                 reg[FRONT(DIG, _DIG_FE_EN_CNTL)] & 1 && reg[FRONT(DIG, _STREAM_MAPPER_CONTROL)] == kLink &&
                 (reg[REG(DMU, SYMCLKA_CLOCK_ENABLE) + kLink] & 0x710) == (kLink << 8 | 0x10);
#else
        dp.fed = back >> 8 & 0xf && !(back >> 16 & 7);
#endif
        dp.pattern = reg[LINK(DP, _DP_LINK_CNTL)] >> 4 & 1 ? 0 : uint8_t(reg[LINK(DP, _DP_DPHY_TRAINING_PATTERN_SEL)] + 1);
        dp.write(aux(), reg, r, v);
#if DCN41 // the front end takes nothing without the link's clock
        for (const uint32_t t : {FRONT(DP, _DP_MSA_TIMING_PARAM1), FRONT(DP, _DP_MSA_TIMING_PARAM2), FRONT(DP, _DP_MSA_TIMING_PARAM3),
                                 FRONT(DP, _DP_MSA_TIMING_PARAM4)})
            if (r == t && !dp.on) reg[r] = 0;
#endif
        for (uint32_t i = 0; i < 4; ++i)
            if (r == EACH(DP, DP_VID_STREAM_CNTL, i)) reg[r] = (v & ~(1u << 16)) | (v & 1) << 16;
    }
    void dp_command(const uint32_t *c) { // the display firmware's transmitter command
        const uint8_t link = c[1] & 0xff, action = c[1] >> 8 & 0xff, what = c[1] >> 16 & 0xff, lanes = uint8_t(c[1] >> 24);
        if (link != kLink) return;
        if (action == 11) dp.drive = what;
        else dp.on = action && !what, dp.lanes = lanes, dp.rate = uint8_t(c[2] / 2700), dp.drive = 0;
        if (DCN41 && c[3] >> 24 != 0xf4) bad("the link is given an encoder for DisplayPort 2", c[3]);
        if (dp.on && lanes != reg[LINK(DP, _DP_CONFIG)] + 1) bad("the link has another number of lanes", lanes);
    }
#if DCN41
    std::vector<uint32_t> packet; // what the HDMI front end has of its info frame
    void hdmi_packet(uint32_t r, uint32_t v) {
        if (r == HDMI(VPG, _VPG_MEM_PWR) && v & 1) reg[r] = 1; // awake
        if (r == HDMI(VPG, _VPG_GENERIC_PACKET_ACCESS_CTRL)) packet.clear();
        const bool takes = reg[HDMI(DIG, _DIG_FE_CLK_CNTL)] >> 4 & 1 && !(reg[HDMI(VPG, _VPG_MEM_PWR)] >> 8 & 3);
        if (r == HDMI(VPG, _VPG_GENERIC_PACKET_DATA) && takes) packet.push_back(v);
    }
#endif
    void display_engine(uint32_t r, uint32_t v) {
        dp_link(r, v);
#if DCN41
        hdmi_packet(r, v);
#endif
        if (r == REG(DMU, DC_I2C_ARBITRATION)) reg[r] = v >> 21 & 1 ? 1 : v >> 20 & 1 ? 5 : reg[r];
#if DCN41
        const bool i2cClock = reg[REG(DMU, DC_I2C_DDC4_SETUP)] >> 3 & 1; // without it the block reads 0 and takes nothing
        if (!i2cClock) reg[REG(DMU, DC_I2C_ARBITRATION)] = 0;
        else if (r == REG(DMU, DC_I2C_DDC4_SETUP) && !reg[REG(DMU, DC_I2C_ARBITRATION)]) reg[REG(DMU, DC_I2C_ARBITRATION)] = 1;
#endif
        if (r == REG(DMU, DC_I2C_DATA)) {
            if (v >> 31) i2cAt = v >> 16 & 0x3ff;
            if (v & 1) return;
            i2c.resize(300), i2c[i2cAt++] = uint8_t(v >> 8);
        }
        if (r == REG(DMU, DC_I2C_CONTROL)) {
            if (v & 2) i2cStuck = false;
            if (v & 1 && i2cStuck) reg[REG(DMU, DC_I2C_SW_STATUS)] = 1;
            else if (v & 1) i2c_transfer(v);
            if (!(v & 2) && !reg[REG(DMU, DC_I2C_ARBITRATION)]) reg[REG(DMU, DC_I2C_ARBITRATION)] = 1;
        }
        if (reg[REG(DMU, DC_I2C_CONTROL)] & 2) reg[REG(DMU, DC_I2C_ARBITRATION)] = 0; // in reset it takes nothing
#if DCN41 // the front end takes no sound without its clock and the sound's
        if (r == HDMI(AFMT, _AFMT_AUDIO_PACKET_CONTROL) && v & 1 &&
            (!(reg[HDMI(DIG, _DIG_FE_CLK_CNTL)] >> 4 & 1) || !(reg[HDMI(DIG, _AFMT_CNTL)] & 1)))
            bad("sound for a front end without a clock", v);
#endif
        if (r == REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA)) {
            const uint32_t index = reg[REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX)];
            if (index != 0x54 && !(sound[0x54] & 1)) bad("a sound register while its clock may be off", index);
            sound[index] = v;
        }
        for (uint32_t i = 0; i < 4; ++i) { // each pipe
            const uint32_t domain = i * (REG(DMU, DOMAIN1_PG_CONFIG) - REG(DMU, DOMAIN0_PG_CONFIG));
            if (r == REG(DMU, DOMAIN0_PG_CONFIG) + domain) {
                if (!(reg[REG(DMU, DC_IP_REQUEST_CNTL)] & 1)) bad("a pipe's power switched without asking", v);
                if (reg[EACH(OTG, OTG_CONTROL, i)] & 1) bad("a running pipe's power is switched", i);
                reg[REG(DMU, DOMAIN0_PG_STATUS) + domain] = v >> 8 & 1 ? 2u << 30 : 0;
            }
            if (r == EACH(OTG, OTG_CLOCK_CONTROL, i)) reg[r] = v | (v & 1) << 8;
            if (r == EACH(OTG, OTG_CONTROL, i)) reg[r] = (v & ~(1u << 16)) | (v & 1) << 16;
            if (r == EACH(OTG, OTG_MASTER_UPDATE_LOCK, i)) { // it reports the lock that its pipe selects
                if (v & 1 && (reg[EACH(OTG, OTG_GLOBAL_CONTROL2, i)] >> 25 & 7) != i) bad("a pipe takes another one's lock", i);
                reg[r] = v | (v & 1) << 8;
            }
            if (r == EACH(DIG, DIG_FIFO_CTRL0, i)) reg[r] = v | (v >> 1 & 1) << 20;
            if (r == EACH(DIG, AFMT_CNTL, i)) reg[r] = (v & ~0x100u) | (v & 1) << 8;
            if (r == EACH(DCHUBBUB_DET, CTRL, i)) {
                uint32_t all = 0;
                reg[r] = (v & 0x1f) | (v & 0x1f) << 8;
                for (uint32_t k = 0; k < 4; ++k) all += reg[EACH(DCHUBBUB_DET, CTRL, k)] & 0x1f;
                if (all > (DCN41 ? 0x14 : 0x12)) bad("the pipes have more of the buffer than there is", all);
            }
        }
        if (r == REG(DMU, DENTIST_DISPCLK_CNTL)) reg[r] = v | 3u << 19;
        if (r == REG(DMU, DMCUB_CNTL2) && !(v & 1) && reg[REG(DMU, DMCUB_CNTL)] >> 16 & 1) {
            if (std::find(loaded.begin(), loaded.end(), GFX_FW_TYPE_DMUB) == loaded.end()) bad("the display controller starts without its firmware", v);
            if (reg[REG(DMU, MMHUBBUB_SOFT_RESET)] & 1u << 8) bad("the display controller's memory is in reset", v);
            reg[REG(DMU, DMCUB_SCRATCH0)] = 3;
            reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0x1002; // the firmware does that
        }
        if (r == REG(DMU, DMCUB_INBOX1_WPTR) && v != reg[REG(DMU, DMCUB_INBOX1_RPTR)]) {
            const uint64_t box = uint64_t(reg[REG(DMU, DMCUB_REGION3_CW4_OFFSET_HIGH)]) << 32 | reg[REG(DMU, DMCUB_REGION3_CW4_OFFSET)];
            const uint32_t *c = at(box + (v ? v : 0x2000) - 64); // 0: at the end of the ring
            if (reg[REG(DMU, DMCUB_SCRATCH0)] != 3 || (c[0] & 0xff) != 128) bad("odd display command", c[0]);
            for (const uint32_t d : {c[0] >> 8 & 0xff, c[0] >> 24, c[1], c[2], c[3]}) display.push_back(d);
            if (DCN41 && (c[0] >> 8 & 0xff) == 1 && (c[1] & 0xffff) == kHdmiLink && reg[EACH(OTG, OTG_CONTROL, reg[HDMI(DIG, _DIG_FE_CNTL)] & 7)] >> 16 & 1)
                bad("the link goes off under a running timing generator", c[1]);
            if ((c[0] >> 8 & 0xff) == 1) dp_command(c);
            if ((c[0] >> 8 & 0xff) == 1) reg[(c[1] & 0xff) == kLink ? LINK(DIG, _DIG_BE_CNTL) : HDMI(DIG, _DIG_BE_CNTL)] &= ~0x7f00u; // as the card did
            reg[REG(DMU, DMCUB_INBOX1_RPTR)] = v;
        }
        if (r == REG(MP1, MP1_SMN_C2PMSG_74)) { // the display driver's mailbox
            const uint32_t arg = reg[REG(MP1, MP1_SMN_C2PMSG_51)], clk = arg >> 16;
            if (v == 9 && (clk == PPCLK_DCFCLK || clk == PPCLK_DISPCLK || clk == PPCLK_DPPCLK || clk == PPCLK_UCLK)) held[clk] = arg & 0xffff;
            else if ((DCN41 ? v != 0x15 && v != 0x16 : v != 0xe && v != 0x14 && v != 0x15) || arg) bad("odd display clock message", v << 24 | clk);
            // DCN 4.0.1's 0x15 says which clocks have reached their minimum
            reg[REG(MP1, MP1_SMN_C2PMSG_51)] = DCN41 && v == 0x15 ? 1u << PPCLK_DCFCLK | 1u << PPCLK_DISPCLK | 1u << PPCLK_DPPCLK : (arg & 0xffff) * 1000;
            reg[REG(MP1, MP1_SMN_C2PMSG_52)] = smu ? 1 : 0xff;
        }
    }
#else
// Two DisplayPort connectors as the VBIOS lists them, the second with the adapter.
void put_connectors(windfall::amdgpu::Gfx10Vbios &vbios) {
    static std::vector<uint8_t> objects(58), pins(4 + 4 * 8);
    objects[0] = 58, objects[2] = 1, objects[3] = 5, objects[6] = 2;
    const uint16_t paths[] = {0x3213, 40, DCN41 ? 0x2120 : 0x2121, 0, 0, 0, 0x400, 0, 0x3113, 49, DCN41 ? 0x2220 : 0x211e, 0, 0, 0, 0x400, 0};
    const uint8_t records[] = {1, 4, 0x94, 0, 2, 4, 1, 0, 0xff, 1, 4, 0x93, 0, 2, 4, 4, 0, 0xff};
    memcpy(&objects[8], paths, sizeof paths), memcpy(&objects[40], records, sizeof records);
    const auto pin = [&](unsigned i, uint32_t r, uint8_t shift, uint8_t id) {
        memcpy(&pins[4 + 8 * i], &r, 4), pins[8 + 8 * i] = shift, pins[10 + 8 * i] = id;
    };
    pins[0] = uint8_t(pins.size());
    pin(0, REG(DMU, DC_GPIO_HPD_A), 0, 1), pin(1, REG(DMU, DC_GPIO_HPD_A), 24, 4);
    pin(2, REG(DMU, DC_GPIO_DDC4_A), 8, 0x93), pin(3, DP_PINS(A), 8, 0x94);
    vbios.connectors = objects.data(), vbios.gpioPins = pins.data(), vbios.rom = objects.data(), vbios.romBytes = 58;
}

constexpr uint32_t kHdmiMode = DCN41 ? 0 : 3u << 16; // elsewhere on DCN 4.0.1
constexpr uint32_t kHdmiBack = 0x100u << Card::kHdmiLink | kHdmiMode; // the front end with the link's number, or the first

#if DCN41 // the same register under another name
#define regCNVC_CUR0_CURSOR0_CONTROL regCM_CUR0_CURSOR0_CONTROL
#define regCNVC_CUR0_CURSOR0_CONTROL_BASE_IDX regCM_CUR0_CURSOR0_CONTROL_BASE_IDX
#endif
// The picture for a mirror outside the kernel, on the 1080p mode of check_display, and what a host that follows it hears.
bool check_screen(Card &c, const windfall::amdgpu::Bus &bus, const char *dir, const windfall::amdgpu::Gfx10Vbios &vbios) {
    using namespace windfall::amdgpu;
    const ScreenCalls &calls = SCREEN_CALLS;
    const uint64_t home = kFbMc + (16u << 20), other = kFbMc + (5ull << 30);
    Gfx10Screen s;
    if (NAVI(display_port)(bus, vbios) || !NAVI(screen)(bus, vbios, s) || s.pipe || s.hpd != 3 || s.width != 1920 ||
        s.height != 1080 || s.pitch != 1920 || s.home != home || s.shown != home || s.modeWidth != 1920 || s.modeHeight != 1080 ||
        s.hubPerPixel != uint32_t(50000.0 / 148500 * 65536))
        return printf("SIM: %ux%u, pitch %u, mode %ux%u, 0x%x\n", s.width, s.height, s.pitch, s.modeWidth, s.modeHeight, s.hubPerPixel), false;
    uint32_t &inUse = c.reg[REG(DMU, HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE)];
    calls.flip(bus, s, other);
    if (!calls.flip_pending(bus, s) || !NAVI(screen)(bus, vbios, s) || s.shown != other) return false;
    inUse = uint32_t(other);
    if (calls.flip_pending(bus, s)) return false;
    calls.flip(bus, s, home), inUse = uint32_t(home);
    // The same registers and values as the kernel's cursor, which has run on a W7700 and an RX 9070 XT
    calls.cursor(bus, s, other, -5, 600);
    if (c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] != 0x3010205 || c.reg[REG(DMU, HUBPREQ0_CURSOR_SETTINGS)] != 0x300 ||
        c.reg[REG(DMU, CNVC_CUR0_CURSOR0_CONTROL)] != 0x21 || c.reg[REG(DMU, CURSOR0_0_CURSOR_POSITION)] != 600 ||
        c.reg[REG(DMU, CURSOR0_0_CURSOR_HOT_SPOT)] != 5u << 16)
        return printf("SIM: the cursor is wrong\n"), false;
    calls.cursor(bus, s, 0, 0, 0);
    if (c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] & 1) return false;
    if (!calls.frame(bus, s, 1024, 768) || c.reg[REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH)] != 1023 || !NAVI(screen)(bus, vbios, s) ||
        s.width != 1024 || s.pitch != 1024 || s.modeWidth != 1920 || !calls.frame(bus, s, 1920, 1080))
        return printf("SIM: a smaller desktop is wrong\n"), false;
#if DCN41 // the cursor is on the monitor's own pixels, and grows with the picture
    if (!calls.frame(bus, s, 1280, 720)) return false;
    calls.cursor(bus, s, other, 100, 50);
    if (c.reg[REG(DMU, CURSOR0_0_CURSOR_POSITION)] != (150u << 15 | 75) || c.reg[REG(DMU, CURSOR0_0_CURSOR_CONTROL)] != 0x3010215)
        return printf("SIM: the cursor of an enlarged picture is wrong\n"), false;
    calls.cursor(bus, s, 0, 0, 0);
    if (!calls.frame(bus, s, 1920, 1080)) return false;
#endif
    wf_display d{};
    windfall::Mode m{};
    return calls.plugged(bus, s) && !NAVI(modeset)(bus, dir, vbios, {}, &d) && d.count == 1 && d.modes[0].hdisplay == 1920 &&
           d.modes[0].clock == 148500 && windfall::detailed_timing(d.edid + 54, m) && m.hdisplay == 1920;
}

// A mode as Linux sets it for that adapter.
bool check_display(Card &c, const windfall::amdgpu::Bus &bus, const char *dir, const windfall::amdgpu::Gfx10Vbios &vbios) {
    if (windfall::amdgpu::NAVI(display_edid)(bus, vbios)) return false;
    // Linux's commands and registers for this monitor on a W7700 or RX 9070 XT, where this code means to write the same
    const std::vector<uint32_t> want{2, 16, 1485000, DCN41 ? 0x00032017u : 0x00031e14u, 0,
                                     0, 12, 0x04030f00 | Card::kHdmiLink, 14850, 2, 1, 60, 0x04030100 | Card::kHdmiLink, 14850, 4};
    const auto is = [&](std::initializer_list<std::pair<uint32_t, uint32_t>> values) {
        bool ok = true;
        for (const auto &[r, v] : values)
            if (c.reg[r] != v) printf("  register 0x%x holds 0x%x, not 0x%x\n", r, c.reg[r], v), ok = false;
        return ok;
    };
    if (windfall::amdgpu::NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60}) || c.display != want || c.held[PPCLK_DCFCLK] != 199 ||
        c.held[PPCLK_DISPCLK] < 149 ||
        !is({{REG(DMU, OTG0_OTG_H_TOTAL), 0x897}, {REG(DMU, OTG0_OTG_H_BLANK_START_END), 0xc00840},
             {REG(DMU, OTG0_OTG_H_SYNC_A), 0x2c0000}, {REG(DMU, OTG0_OTG_V_TOTAL), 0x464},
             {REG(DMU, OTG0_OTG_V_BLANK_START_END), 0x290461}, {REG(DMU, OTG0_OTG_V_SYNC_A), 0x50000},
             {REG(DMU, OTG0_OTG_VSTARTUP_PARAM), 0x2c}, {REG(DMU, OTG0_OTG_VUPDATE_PARAM), 0xf70226},
             {REG(DMU, OTG0_OTG_VREADY_PARAM), 0x148}, {REG(DMU, VTG0_CONTROL), 0x84610002},
             {REG(DMU, ODM0_OPTC_DATA_SOURCE_SELECT), 0xfff00000}, {REG(DMU, DPG0_DPG_DIMENSIONS), 0x7800438},
             {REG(DMU, HUBP0_DCHUBP_REQ_SIZE_CONFIG), DCN41 ? 0x1b00 : 0x33d1b40}, {REG(DMU, HUBPREQ0_BLANK_OFFSET_0), 0x290040},
             {REG(DMU, HUBPREQ0_BLANK_OFFSET_1), 0x1188}, {REG(DMU, HUBPREQ0_DST_DIMENSIONS), 0x2e4bd},
             {REG(DMU, HUBPREQ0_DST_AFTER_SCALER), DCN41 ? 0x49 : 0x4a}, {REG(DMU, HUBPREQ0_REF_FREQ_TO_PIX_FREQ), 0x2b18f},
             {REG(DMU, HUBPREQ0_PER_LINE_DELIVERY), 0x286}, {REG(DMU, HUBPREQ0_DCN_TTU_QOS_WM), 0xb920000},
             {REG(DMU, HUBPREQ0_DCN_SURF0_TTU_CNTL0), 0x8005631}, {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 0x77f},
             {REG(DMU, DSCL0_RECOUT_SIZE), 0x4380780}, {REG(DMU, DENTIST_DISPCLK_CNTL), 0x58180058},
             {HDMI(DIG, _DIG_BE_CNTL), 0x30000000 | kHdmiBack}, {HDMI(DIG, _HDMI_CONTROL), 0x19},
             {HDMI(DIG, _DIG_FIFO_CTRL0), 0x1d}, {REG(DMU, OTG0_OTG_MASTER_UPDATE_LOCK), 0},
             {REG(DMU, HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS), uint32_t(kFbMc + (16u << 20))}}))
        return false;
    // Its sound: the clock from the pixels, 48 kHz as N and CTS, and what the sound controller says of the monitor
    if (!c.announced() || c.sound[0x25] != 0x10001 || c.sound[0x28] != 0x04050401 || c.sound[0x29] || c.sound[0x3a] != 0x0001855c ||
        c.sound[0x3b] != 4 || c.sound[0x3e] != 0x006d6953 ||
        !is({{REG(DMU, DCCG_AUDIO_DTO_SOURCE), 0}, {REG(DMU, DCCG_AUDIO_DTO0_MODULE), 1485000}, {REG(DMU, DCCG_AUDIO_DTO0_PHASE), 240000},
             {HDMI(DIG, _AFMT_CNTL), 0x101}, {HDMI(AFMT, _AFMT_AUDIO_PACKET_CONTROL), 0x04000001},
             {HDMI(AFMT, _AFMT_AUDIO_PACKET_CONTROL2), 0x300}, {HDMI(DIG, _HDMI_ACR_PACKET_CONTROL), 0x1000},
             {HDMI(DIG, _HDMI_ACR_44_0), 165000u << 12}, {HDMI(DIG, _HDMI_ACR_44_1), 6272},
             {HDMI(DIG, _HDMI_ACR_48_0), 148500u << 12}, {HDMI(DIG, _HDMI_ACR_48_1), 6144},
             {HDMI(DIG, _HDMI_INFOFRAME_CONTROL0), 0x10}, {HDMI(DP, _DP_SEC_CNTL), 0}}))
        return printf("SIM: HDMI's sound is wrong\n"), false;
#if DCN41
    if (c.packet.size() != 9 || c.packet[0] != 0x000d0282) return printf("  the info frame has %zu words\n", c.packet.size()), false;
    c.i2cStuck = true; // the I2C block hangs once
    if (windfall::amdgpu::gfx12_display_edid(bus, vbios)) return false;
    // Without UEFI the display engine needs its first setup too, which has no commands here
    c.display.clear();
    c.reg[REG(DMU, OTG0_OTG_CONTROL)] = 0, c.reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0;
    c.reg[REG(DMU, DMCUB_SCRATCH0)] = 0, c.reg[REG(DMU, DCN_VM_FB_LOCATION_BASE)] = 0, c.reg[REG(DMU, SYMCLK32_SE_CNTL)] = 0xffff;
    windfall::amdgpu::Gfx10Screen screen;
    if (windfall::amdgpu::gfx12_modeset(bus, dir, vbios, {1920, 1080, 60}) || c.display != want ||
        !is({{REG(DMU, DCN_VM_FB_LOCATION_BASE), uint32_t(kFbMc >> 24)}, {REG(DMU, DCN_VM_FB_LOCATION_TOP), uint32_t((kFbMc + kMem - 1) >> 24)},
             {REG(DMU, DCN_VM_FB_OFFSET), uint32_t(kFbPa >> 24)}, {REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL), 0x1002},
             {REG(DMU, SYMCLK32_SE_CNTL), 0}, {REG(DMU, HPO_TOP_HW_CONTROL), 1}, {REG(DMU, COMPBUF_RESERVED_SPACE), 256}}) ||
        !windfall::amdgpu::gfx12_screen(bus, vbios, screen) || screen.width != 1920 || screen.height != 1080 || screen.pitch != 1920 ||
        screen.shown != kFbMc + (16u << 20))
        return printf("SIM: the first mode without UEFI is wrong\n"), false;
    if (!check_screen(c, bus, dir, vbios)) return printf("SIM: the picture for a mirror is wrong\n"), false;
#else
    if (!is({{REG(DMU, DIG0_DIG_CLOCK_PATTERN), 0x1f}})) return false;
    // The same adapter on the second link, in front of an I2C block that hangs once
    std::vector<uint8_t> second(vbios.connectors, vbios.connectors + 58);
    windfall::amdgpu::Gfx10Vbios moved = vbios;
    second[29] = 0x22, moved.connectors = second.data();
    c.reg[REG(DMU, DIG1_DIG_CLOCK_PATTERN)] = 0x63, c.i2cStuck = true;
    if (windfall::amdgpu::NAVI(display_edid)(bus, moved) ||
        windfall::amdgpu::NAVI(modeset)(bus, dir, moved, {1920, 1080, 60}) ||
        !is({{REG(DMU, DIG1_DIG_BE_CNTL), 0x30030100}, {REG(DMU, DIG1_DIG_CLOCK_PATTERN), 0x1f}, {REG(DMU, DIG0_DIG_BE_CNTL), 0x30030000}}) ||
        windfall::amdgpu::NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60}))
        return printf("SIM: HDMI on the second link is wrong\n"), false;
    if (!check_screen(c, bus, dir, vbios)) return printf("SIM: the picture for a mirror is wrong\n"), false;
    // Without UEFI the display engine needs its first setup too: ATOM_INIT, then each pipe off
    c.display.clear();
    c.reg[REG(DMU, OTG0_OTG_CONTROL)] = 0, c.reg[REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)] = 0;
    c.reg[REG(DMU, DMCUB_SCRATCH0)] = 0; // the firmware isn't loaded either, but ASIC_Init has set FB_LOCATION
    std::vector<uint32_t> first{3, 20, 0x700, 0, 0};
    for (uint32_t i = 0; i < 4; ++i) first.insert(first.end(), {3, 20, i, 0, 0});
    first.insert(first.end(), want.begin(), want.end());
    if (windfall::amdgpu::NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60}) || c.display != first ||
        !is({{REG(DMU, DCN_VM_FB_LOCATION_BASE), uint32_t(kFbMc >> 24)}, {REG(DMU, DCN_VM_FB_LOCATION_TOP), uint32_t((kFbMc + kMem - 1) >> 24)},
             {REG(DMU, DCN_VM_FB_OFFSET), uint32_t(kFbPa >> 24)}, {REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL), 0x1002},
             {REG(DMU, HUBPREQ0_DST_DIMENSIONS), 0x2e4bd}}))
        return printf("SIM: the first mode without UEFI is wrong\n"), false;
#endif
    // The adapter carries no more than 165 MHz, so 1440p isn't offered
    if (!windfall::amdgpu::NAVI(modeset)(bus, dir, vbios, {2560, 1440, 0})) return false;
    unsigned offered = 0, held = 0, asked = 0;
    windfall::amdgpu::DisplayHost host;
    host.modes = [&](const wf_display &d) { return ++offered, d.count == 2 && d.modes[1].hdisplay == 1280; };
    host.wanted = [&]() -> windfall::amdgpu::DisplayPick {
        return ++asked < 3 ? windfall::amdgpu::DisplayPick{1, 0, 1920, 1080} : windfall::amdgpu::DisplayPick{1, 0, 1024, 768};
    };
    host.hold = [&] { ++held; };
    host.shown = [](uint32_t) {};
    return !windfall::amdgpu::NAVI(display_watch)(bus, dir, vbios, host, 5) && offered == 1 && !held && // it is there already
           is({{REG(DMU, DSCL0_SCL_MODE), 1}, {REG(DMU, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION), 768u << 16 | 1024},
               {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), 1023}, {REG(DMU, DSCL0_RECOUT_SIZE), 1080u << 16 | 1440}});
}

#if !DCN41
// Does `info` print this about the port?
bool port_says(const windfall::amdgpu::Bus &bus, const windfall::amdgpu::Gfx10Vbios &vbios, const char *what) {
    fflush(stdout);
    const int out = dup(1);
    FILE *f = tmpfile();
    if (out < 0 || !f) return false;
    dup2(fileno(f), 1);
    windfall::amdgpu::NAVI(display_port)(bus, vbios);
    fflush(stdout);
    dup2(out, 1), close(out);
    rewind(f);
    std::string text(4096, 0);
    text.resize(fread(text.data(), 1, text.size(), f));
    fclose(f);
    return text.find(what) != std::string::npos;
}
#endif

// A DisplayPort monitor on the first connector, after the picture on the second one's adapter; then what can go wrong.
bool check_displayport(Card &c, const windfall::amdgpu::Bus &bus, const char *dir, const windfall::amdgpu::Gfx10Vbios &vbios) {
    using namespace windfall::amdgpu;
    const uint32_t hpd = REG(DMU, HPD0_DC_HPD_INT_STATUS);
    const auto plug = [&](bool in) { c.reg[hpd] = in ? 0x12 : 0, c.dp.plugged = in, c.dp.forget(); };
    const auto fail = [](const char *what) { return printf("SIM: DisplayPort: %s\n", what), false; };
    const auto is = [&](std::initializer_list<std::pair<uint32_t, uint32_t>> values) {
        bool ok = true;
        for (const auto &[r, v] : values)
            if (c.reg[r] != v) printf("  register 0x%x holds 0x%x, not 0x%x\n", r, c.reg[r], v), ok = false;
        return ok;
    };
    c.dp = DpMonitor(Card::edid());
    plug(true);
    if (NAVI(display_edid)(bus, vbios)) return fail("no EDID");
    c.display.clear();
    constexpr uint32_t none = DCN41 ? 0xf4000000 : 0, own = none | (DCN41 ? 0x13 << 16 : 0); // no DisplayPort 2; the connector
    const std::vector<uint32_t> want{1, 60, 0x04030000 | Card::kHdmiLink, 0, 4, // the adapter's link off, then 4 lanes at 2.7 Gbit/s and their drive
                                     1, 60, 0x04000100 | Card::kLink, 27000, 1 | none, 1, 60, 0x04000b00 | Card::kLink, 27000, 1 | own,
                                     1, 60, 0x04090b00 | Card::kLink, 27000, 1 | own, 1, 60, 0x04090b00 | Card::kLink, 27000, 1 | own};
    if (NAVI(modeset)(bus, dir, vbios, {2560, 1440, 60}) || !c.dp.receives() || c.display != want ||
        !is({{REG(DMU, DP_DTO0_PHASE), 241500000}, {REG(DMU, DP_DTO0_MODULO), DCN41 ? 720000000 : 716666000}, {REG(DMU, OTG0_PIXEL_RATE_CNTL), 0x1010},
             {REG(DMU, OTG_PIXEL_RATE_DIV), DCN41 ? 1 : 6}, {LINK(DIG, _DIG_BE_CNTL), DCN41 ? 0x400 : 0x100}, {HDMI(DIG, _DIG_BE_CNTL), 0x30000000 | kHdmiMode},
             {LINK(DP, _DP_CONFIG), 3}, {FRONT(DP, _DP_MSA_TIMING_PARAM1), 2720u << 16 | 1481},
             {FRONT(DP, _DP_MSA_TIMING_PARAM2), 112u << 16 | 38}, {FRONT(DP, _DP_MSA_TIMING_PARAM3), 32u << 16 | 1u << 15 | 5},
             {FRONT(DP, _DP_MSA_TIMING_PARAM4), 2560u << 16 | 1440}, {FRONT(DP, _DP_VID_N), 0x8000},
             {FRONT(DP, _DP_VID_M), 29309}, {FRONT(DP, _DP_VID_STREAM_CNTL), DCN41 ? 0x10201 : 0x10001}, {FRONT(DP, _DP_STEER_FIFO), DCN41},
             {REG(DMU, OTG0_OTG_CONTROL), DCN41 ? 0x11201 : 0x10201}}))
        return fail("2560x1440 is not set as it should be");
    // Its sound comes from the front end that has the link now, and the adapter's gets no more
    if (!c.announced() || c.sound[0x25] != 0x20001 ||
        !is({{REG(DMU, DCCG_AUDIO_DTO_SOURCE), 0x100010}, {REG(DMU, DCCG_AUDIO_DTO1_MODULE), DCN41 ? 7200000 : 7166660},
             {REG(DMU, DCCG_AUDIO_DTO1_PHASE), 240000}, {FRONT(DIG, _AFMT_CNTL), 0x101}, {FRONT(DP, _DP_SEC_CNTL), 0x1111},
             {FRONT(DP, _DP_SEC_AUD_N), 0x8000}, {FRONT(AFMT, _AFMT_AUDIO_PACKET_CONTROL), 0x04000001}, {HDMI(DIG, _HDMI_INFOFRAME_CONTROL0), 0}}) ||
        (DCN41 && !is({{HDMI(DIG, _AFMT_CNTL), 0}, {HDMI(AFMT, _AFMT_AUDIO_PACKET_CONTROL), 0x04000000}, {REG(DMU, DIG0_AFMT_CNTL), 0}})))
        return fail("the sound is wrong");
#if !DCN41
    // `info` tells desk-auto.sh when a passive adapter takes the monitor's place in the same connector
    if (port_says(bus, vbios, "HDMI link not sent") || !port_says(bus, vbios, "DisplayPort link trained")) return fail("the port with the monitor");
    c.adapterMoved = true, c.dp.plugged = false, c.reg[REG(DMU, DC_GPIO_DDC5_Y)] = 0x101; // the adapter's pull-ups
    if (!port_says(bus, vbios, "HDMI link not sent") || windfall::amdgpu::NAVI(modeset)(bus, dir, vbios) || port_says(bus, vbios, "HDMI link not sent"))
        return fail("an adapter in the monitor's place");
    c.adapterMoved = false, c.dp.plugged = true, c.reg[REG(DMU, DC_GPIO_DDC5_Y)] = 0;
    if (!port_says(bus, vbios, "DisplayPort link not trained") || windfall::amdgpu::NAVI(modeset)(bus, dir, vbios, {2560, 1440, 60}) || !c.dp.receives())
        return fail("the monitor back in the adapter's place");
#endif

    // The picture is there already. Then the monitor loses the link, is unplugged (the adapter takes over), and comes back.
    unsigned rounds = 0, held = 0, offered = 0;
    DisplayHost host;
    bool wrong = false;
    host.modes = [&](const wf_display &d) { return ++offered, d.count == (offered == 1 ? 3u : 2u); };
    host.hold = [&] { ++held; };
    host.shown = [](uint32_t) {};
    host.wanted = [&]() -> DisplayPick {
        ++rounds;
        if (rounds == 5) wrong |= held != 0, c.dp.forget();                         // the poll in round 11 finds that
        if (rounds == 14) wrong |= held != 1 || !c.dp.receives(), plug(false);
        if (rounds == 18) wrong |= c.reg[HDMI(DIG, _DIG_BE_CNTL)] != (0x30000000 | kHdmiBack) || c.reg[LINK(DIG, _DIG_BE_CNTL)] & 0x7f00;
        return {0, 0, 0, 0};
    };
    if (NAVI(display_watch)(bus, dir, vbios, host, 20) || wrong || held != 2 || offered != 2) return fail("lost links and cables");
    // The DisplayPort monitor comes back while the adapter has the desktop: first only its active adapter, which gets nothing
    held = offered = rounds = 0;
    host.modes = [&](const wf_display &) { return ++offered, true; };
    host.wanted = [&]() -> DisplayPick {
        if (++rounds == 3) plug(true), c.dp.dpcd[5] |= 1, c.dp.dpcd[0x200] = 0;
        if (rounds == 15) wrong |= held != 0, c.dp.dpcd[5] &= ~1, c.dp.dpcd[0x200] = 1;
        return {0, 0, 0, 0};
    };
    if (NAVI(display_watch)(bus, dir, vbios, host, 30) || wrong || held != 1 || offered != 2 || !c.dp.receives())
        return fail("the monitor that comes back does not get the desktop");
    if (NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60})) return false;
    // The adapter gets the picture while the monitor stays: it goes to sleep, and wakes up when its turn comes again
    Gfx10Vbios second = vbios;
    second.connector = 1;
    if (NAVI(modeset)(bus, dir, second, {1920, 1080, 60}) || c.dp.on || c.dp.dpcd[0x600] != 2) return fail("the monitor without a picture stays awake");
    if (NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60}) || !c.dp.receives() || c.dp.dpcd[0x600] != 1) return fail("the monitor does not wake up");
    plug(false);
    if (NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60})) return false; // the adapter again
    // Without the adapter it finds the DisplayPort connector by itself
    c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0;
    held = offered = rounds = 0;
    host.modes = [&](const wf_display &) { return ++offered, true; };
    host.wanted = [&]() -> DisplayPick {
        if (++rounds == 3) plug(true);
        if (rounds == 6) wrong |= !c.announced(), c.dp.dpcd[0x200] = 0; // an adapter whose monitor goes keeps the pin up
        return {0, 0, 0, 0};
    };
    if (NAVI(display_watch)(bus, dir, vbios, host, 5) || held != 1 || offered != 1 || !c.dp.receives()) return fail("a late monitor");

    // A cable with two good lanes: 1440p needs them at 5.4 Gbit/s. One without any
    c.dp.goodLanes = 2;
    if (NAVI(modeset)(bus, dir, vbios, {2560, 1440, 60}) || !c.dp.receives() || c.dp.lanes != 2 || c.dp.rate != 0x14)
        return fail("two lanes");
    c.dp.goodLanes = 4, c.dp.deaf = 9; // three links that carry the mode, three times each: only the fourth round works
    if (NAVI(modeset)(bus, dir, vbios, {2560, 1440, 60}) || !c.dp.receives()) return fail("a monitor that needs more attempts");
    c.dp.goodLanes = 0;
    if (!NAVI(modeset)(bus, dir, vbios, {2560, 1440, 60})) return fail("a dead cable is not noticed");
    c.dp.goodLanes = 4;
    // An active HDMI adapter for 165 MHz (no 1440p), then without a monitor
    c.dp.dpcd[5] = 0x15, c.dp.dpcd[0x80] = 3, c.dp.dpcd[0x81] = 66;
    if (!NAVI(modeset)(bus, dir, vbios, {2560, 1440, 60}) || NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60}) || !c.dp.receives() ||
        c.dp.dpcd[0x3050] != 1 || c.dp.rate != 0x06)
        return fail("an active adapter");
    held = offered = rounds = 0;
    host.wanted = [&]() -> DisplayPick {
        ++rounds;
        if (rounds == 2) wrong |= !c.announced(), c.dp.dpcd[0x200] = 0;
        return {0, 0, 0, 0};
    };
    if (NAVI(display_watch)(bus, dir, vbios, host, 16) || offered != 1 || held || wrong || c.announced())
        return fail("an adapter without a monitor");
    c.dp.dpcd[0x200] = 1; // the monitor is back: the picture still runs, and the sound has to start again
    if (NAVI(display_watch)(bus, dir, vbios, host, 3) || offered != 2 || held || !c.announced()) return fail("no sound after a cable came back");
    // Back to the passive adapter
    plug(false), c.reg[REG(DMU, HPD3_DC_HPD_INT_STATUS)] = 0x12;
    return !NAVI(modeset)(bus, dir, vbios, {1920, 1080, 60}) && !c.dp.problems &&
           is({{REG(DMU, OTG0_PIXEL_RATE_CNTL), 0}, {HDMI(DIG, _DIG_BE_CNTL), 0x30000000 | kHdmiBack}, {LINK(DIG, _DIG_BE_CNTL), 0},
               {FRONT(DP, _DP_VID_STREAM_CNTL), 0x200}});
}

#define DCN32 1
constexpr uint32_t kSecondOut = 0x101, kSecondSource = 0xfff10000;
#include "navi_heads_sim.inc"
#endif
