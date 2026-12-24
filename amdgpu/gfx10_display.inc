// SPDX-License-Identifier: MIT
// The display engine (DCN 3.0) of Navi 22, part of gfx10.cpp: the monitor's EDID, and the display controller's own
// firmware (DMUB), which programs the pixel clock and the HDMI transmitter. This card's VBIOS has no tables for those.
// After Linux v6.18 (MIT, Copyright Advanced Micro Devices, Inc.): dce_i2c_hw.c, dmub_dcn20.c, dmub_dcn30.c,
// dmub_srv.c, dmub_cmd.h and command_table2.c.

// Where the HDMI port hangs, from the VBIOS's object table. All from 0.
struct Hdmi {
    uint32_t phy, hpd, ddc;
    uint8_t encoder; // object ID
};

// atomfirmware.h: display_object_info_table_v1_4 and atom_gpio_pin_lut_v2_1
bool find_hdmi(const Gfx10Vbios &vbios, Hdmi &out) {
    const uint8_t *t = vbios.connectors, *lut = vbios.gpioPins;
    const auto u16 = [](const uint8_t *p) { return uint32_t(p[0] | p[1] << 8); };
    const uint32_t size = t ? u16(t) : 0, pins = lut ? (u16(lut) - 4) / 8 : 0;
    for (uint32_t i = 0; size > 8 && i < t[6] && 8 + 16 * (i + 1) <= size; ++i) {
        const uint8_t *path = t + 8 + 16 * i;
        const uint32_t encoder = u16(path + 4), id = encoder & 0xff, second = (encoder >> 8 & 7) == 2;
        if (path[0] != 0x0c) continue; // CONNECTOR_OBJECT_ID_HDMI_TYPE_A
        // ENCODER_OBJECT_ID_INTERNAL_UNIPHY, UNIPHY1 and UNIPHY2, each with two links
        const uint32_t block = id == 0x1e ? 0 : id == 0x20 ? 1 : id == 0x21 ? 2 : 3;
        uint32_t hpd = ~0u, ddc = ~0u;
        for (uint32_t r = u16(path + 2); r + 4 <= size && t[r] != 0xff && t[r + 1]; r += t[r + 1]) {
            for (uint32_t p = 0; p < pins; ++p) {
                const uint8_t *pin = lut + 4 + 8 * p;
                const uint32_t reg = u16(pin) | u16(pin + 2) << 16;
                if (pin[6] != t[r + 2]) continue;
                if (t[r] == 1) ddc = (reg - REG(DMU, DC_GPIO_DDC1_A)) / (mmDC_GPIO_DDC2_A - mmDC_GPIO_DDC1_A);
                const uint32_t shift = pin[4]; // DC_GPIO_HPD_A: HPD1 to HPD6 at bits 0, 8, 16, 24, 26 and 28
                if (t[r] == 2 && reg == REG(DMU, DC_GPIO_HPD_A)) hpd = shift < 24 ? shift / 8 : 3 + (shift - 24) / 2;
            }
        }
        if (block > 2 || hpd > 5 || ddc > 5) continue;
        out = {block * 2 + second, hpd, ddc, uint8_t(id)};
        return true;
    }
    printf("The VBIOS lists no HDMI port this code can use\n");
    return false;
}
// The port, with its hot-plug pin switched on: without UEFI nothing else does it (dcn10_link_encoder_enable_hpd).
bool open_hdmi(const Gpu &g, const Gfx10Vbios &vbios, Hdmi &out) {
    if (!find_hdmi(vbios, out)) return false;
    const uint32_t control = DCN_REG(HPD, DC_HPD_CONTROL, out.hpd), on = 1u << 28; // DC_HPD_EN
    if (!(g.rd(control) & on)) {
        g.wr(control, g.rd(control) | on);
        sleep_us(20000);
    }
    return true;
}
bool monitor_there(const Gpu &g, const Hdmi &port) { return g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, port.hpd)) >> 1 & 1; }

// Writes `count` bytes to a device on the monitor's DDC line, then reads `want` bytes back (none: only the write), through
// the display engine's I2C block, in the order Linux uses it on this card.
bool ddc_transfer(const Gpu &g, const Hdmi &port, uint8_t device, const uint8_t *bytes, uint32_t count, uint8_t *in, uint32_t want) {
#define DDC(name1, name2) (REG(DMU, name1) + port.ddc * (mm##name2 - mm##name1))
    const uint32_t arb = REG(DMU, DC_I2C_ARBITRATION), control = REG(DMU, DC_I2C_CONTROL), data = REG(DMU, DC_I2C_DATA);
    const uint32_t mask = DDC(DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK), select = port.ddc << 8, two = want ? 1u << 20 : 0;
    g.wr(mask, g.rd(mask) | 0x1010);                     // CLK_PD_EN, DATA_PD_EN: the pins belong to the I2C block
    g.wr(arb, (g.rd(arb) & ~(1u << 21)) | 1u << 20);     // SW_USE_I2C_REG_REQ
    if (!wait_reg(g, arb, 3u << 2, 1u << 2, 100)) return printf("The I2C block is busy (0x%x)\n", g.rd(arb)), false;
    g.wr(DDC(DC_I2C_DDC1_SPEED, DC_I2C_DDC2_SPEED), 500u << 16 | 2u << 8 | 2); // 100 kHz
    g.wr(control, select | 1u << 3);                     // SW_STATUS_RESET
    g.wr(DDC(DC_I2C_DDC1_SETUP, DC_I2C_DDC2_SETUP), 3u << 24 | 1u << 6); // TIME_LIMIT, ENABLE
    g.wr(REG(DMU, DC_I2C_TRANSACTION0), count << 16 | (want ? 0 : 1u << 13) | 1u << 12 | 1u << 8); // STOP, START, STOP_ON_NACK
    g.wr(data, 1u << 31 | uint32_t(device) << 9);
    for (uint32_t i = 0; i < count; ++i) g.wr(data, uint32_t(bytes[i]) << 8);
    if (want) {
        g.wr(REG(DMU, DC_I2C_TRANSACTION1), want << 16 | 1u << 13 | 1u << 12 | 1u << 8 | 1); // read: STOP, START
        g.wr(data, (uint32_t(device) << 1 | 1) << 8);
    }
    g.wr(control, select | two);
    g.wr(control, select | two | 1);
    const uint32_t status = REG(DMU, DC_I2C_SW_STATUS);
    const bool done = wait_for([&] { return (g.rd(status) & 3) != 1 && g.rd(status) & 0x1f4; }, 200);
    const uint32_t s = g.rd(status);
    const bool ok = done && s & 4 && !(s & 0x1f0);
    if (ok && want) {
        g.wr(data, 1u << 31 | (count + 2) << 16 | 1); // read from behind the bytes written
        for (unsigned i = 0; i < want; ++i) in[i] = uint8_t(g.rd(data) >> 8);
    }
    g.wr(control, select | two | 1u << 3);
    g.wr(arb, (g.rd(arb) & ~(1u << 20)) | 1u << 21); // SW_DONE_USING_I2C_REG
#undef DDC
    if (!ok) printf("No answer from I2C device 0x%x: status 0x%x\n", device, s);
    return ok;
}
bool read_edid(const Gpu &g, const Hdmi &port, uint32_t block, uint8_t *out) {
    const uint8_t from = uint8_t(block * 128);
    return ddc_transfer(g, port, 0x50, &from, 1, out, 128);
}
// The monitor's EDID (the first two blocks) and what it says.
bool read_monitor(const Gpu &g, const Hdmi &port, windfall::Monitor &m, std::vector<uint8_t> &e) {
    e.assign(128, 0);
    if (!read_edid(g, port, 0, e.data())) return false;
    if (e[126]) {
        e.resize(256);
        if (!read_edid(g, port, 1, e.data() + 128)) e.resize(128);
    }
    return windfall::read_monitor(e.data(), e.size(), m) || (printf("The EDID is damaged\n"), false);
}

// The firmware's memory, in the part of VRAM this code keeps for itself: 64 KiB per window.
constexpr uint64_t kDmub = 208 * kMiB, kDmubWindow = 0x10000, kDmubRom = kDmub + 5 * kDmubWindow; // the ROM takes 128 KiB
constexpr uint32_t kInboxBytes = 0x2000, kInboxCmd = 64;
constexpr uint32_t kDmubCw3 = 0x63000000, kDmubCw4 = 0x64000000, kDmubCw5 = 0x65000000, kDmubCw6 = 0x66000000;

bool dmub_runs(const Gpu &g) {
    return (g.rd(REG(DMU, DMCUB_SCRATCH0)) & 3) == 3 && g.rd(REG(DMU, DMCUB_INBOX1_BASE_ADDRESS)) == kDmubCw4 &&
           (uint64_t(g.rd(REG(DMU, DMCUB_REGION3_CW4_OFFSET_HIGH))) << 32 | g.rd(REG(DMU, DMCUB_REGION3_CW4_OFFSET))) ==
               g.mc(kDmub + kDmubWindow);
}

// Sends one command and waits until the firmware has taken it (dmub_srv_fb_cmd_queue and _execute, wait_for_idle).
bool dmub_command(const Gpu &g, const char *what, uint32_t type, uint32_t sub, const void *payload, uint32_t bytes) {
    uint32_t cmd[kInboxCmd / 4] = {type | sub << 8 | bytes << 24}; // dmub_cmd_header
    memcpy(cmd + 1, payload, bytes);
    const uint32_t rptr = REG(DMU, DMCUB_INBOX1_RPTR), wptr = REG(DMU, DMCUB_INBOX1_WPTR);
    const uint32_t at = g.rd(wptr) % kInboxBytes, next = (at + kInboxCmd) % kInboxBytes;
    g.copy(kDmub + kDmubWindow + at, cmd, sizeof cmd);
    g.flush();
    g.fresh(kDmub + kDmubWindow + at);
    g.wr(wptr, next);
    const bool ok = wait_reg(g, rptr, ~0u, next, 500);
    printf("  %-24s %s\n", what, ok ? "done" : "TIMED OUT");
    return ok;
}

// Loads the firmware through the PSP and starts it (dm_dmub_hw_init, dmub_srv_hw_init).
bool start_dmub(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios) {
    if (dmub_runs(g)) return true;
    std::vector<uint8_t> file;
    if (!load_file(std::string(fwDir) + "/navy_flounder_dmcub.bin", file)) return false;
    const Bytes b{file};
    const uint32_t at = b.u32(24), code = b.u32(32), bss = b.u32(36); // dmcub_firmware_header_v1_0
    Image image;
    if (!cut(file, "display controller", GFX_FW_TYPE_DMUB, at, code, image)) return false;
    if (image.data.size() > kMiB || bss > kDmubWindow || (bss && at + code + bss > file.size()) ||
        vbios.romBytes > kMiB || !vbios.rom)
        return printf("The display firmware has an unknown layout\n"), false;
    if (!g.rd(REG(MP0, MP0_SMN_C2PMSG_81))) return printf("The PSP does not run: run gfx-init first\n"), false;
    const uint32_t cntl = REG(DMU, DMCUB_CNTL), gpint = REG(DMU, DMCUB_GPINT_DATAIN1), soft = REG(DMU, MMHUBBUB_SOFT_RESET);
    printf("Display firmware 0x%08x; before: CNTL 0x%08x, SCRATCH0 0x%08x\n", b.u32(16), g.rd(cntl),
           g.rd(REG(DMU, DMCUB_SCRATCH0)));
    // dmub_dcn20_reset: ask what runs to stop, then hold it in reset
    if (!(g.rd(cntl) & 1u << 17)) {
        g.wr(gpint, 1u << 28 | 2u << 16); // DMUB_GPINT__STOP_FW
        wait_for([&] { return g.rd(REG(DMU, DMCUB_SCRATCH7)) == 0xdeaddead; }, 50); // DMUB_GPINT__STOP_FW_RESPONSE
        g.wr(gpint, 0);
    }
    g.wr(cntl, g.rd(cntl) | 1u << 17);    // SOFT_RESET
    g.wr(cntl, g.rd(cntl) & ~(1u << 16)); // ENABLE
    g.wr(soft, g.rd(soft) | 1u << 8);     // DMUIF_SOFT_RESET
    for (const uint32_t r : {REG(DMU, DMCUB_INBOX1_RPTR), REG(DMU, DMCUB_INBOX1_WPTR), REG(DMU, DMCUB_OUTBOX1_RPTR),
                             REG(DMU, DMCUB_OUTBOX1_WPTR), REG(DMU, DMCUB_SCRATCH0)})
        g.wr(r, 0);
    g.pspFence = g.fresh(kPspFence); // an earlier process counted it up
    if (!load_ip_firmware(g, image, kPspBuf)) return false;

    // dmub_dcn30_setup_windows; the PSP set up windows 0 and 1 (code and stack) itself
    g.fill(kDmub, 5 * kDmubWindow, 0);
    g.copy(kDmubRom, vbios.rom, vbios.romBytes);
    if (bss) g.copy(kDmub + 4 * kDmubWindow, file.data() + at + code, bss);
    g.flush();
    const auto window = [&](uint32_t offLo, uint32_t offHi, uint32_t base, uint32_t top, uint64_t vram, uint32_t from,
                            uint32_t bytes) {
        g.wr(offLo, bytes ? uint32_t(g.mc(vram)) : 0);
        g.wr(offHi, bytes ? uint32_t(g.mc(vram) >> 32) : 0);
        g.wr(base, bytes ? from : 0);
        g.wr(top, bytes ? 1u << 31 | ((from + bytes) & 0x1fffffff) : 0);
    };
#define WINDOW(n, vram, from, bytes)                                                                                    \
    window(REG(DMU, DMCUB_REGION3_CW##n##_OFFSET), REG(DMU, DMCUB_REGION3_CW##n##_OFFSET_HIGH),                         \
           REG(DMU, DMCUB_REGION3_CW##n##_BASE_ADDRESS), REG(DMU, DMCUB_REGION3_CW##n##_TOP_ADDRESS), vram, from, bytes)
    WINDOW(2, kDmub + 4 * kDmubWindow, 0x60000000 + code - 0x200, bss); // PSP_HEADER_BYTES and PSP_FOOTER_BYTES
    WINDOW(3, kDmubRom, kDmubCw3, vbios.romBytes);
    WINDOW(4, kDmub + kDmubWindow, kDmubCw4, 2 * kInboxBytes);
    WINDOW(5, kDmub + 2 * kDmubWindow, kDmubCw5, kDmubWindow);
    WINDOW(6, kDmub + 3 * kDmubWindow, kDmubCw6, kDmubWindow);
#undef WINDOW
    const uint64_t trace = g.mc(kDmub + 2 * kDmubWindow);
    g.wr(REG(DMU, DMCUB_REGION5_OFFSET), uint32_t(trace));
    g.wr(REG(DMU, DMCUB_REGION5_OFFSET_HIGH), uint32_t(trace >> 32));
    g.wr(REG(DMU, DMCUB_REGION5_TOP_ADDRESS), 1u << 31 | (kDmubWindow - 1));
    g.wr(REG(DMU, DMCUB_OUTBOX0_BASE_ADDRESS), 0xa0000010); // DMUB_REGION5_BASE + TRACE_BUFFER_ENTRY_OFFSET
    g.wr(REG(DMU, DMCUB_OUTBOX0_SIZE), kDmubWindow - 0x10);
    g.wr(REG(DMU, DMCUB_INBOX1_BASE_ADDRESS), kDmubCw4);
    g.wr(REG(DMU, DMCUB_INBOX1_SIZE), kInboxBytes);
    g.wr(REG(DMU, DMCUB_OUTBOX1_BASE_ADDRESS), kDmubCw4 + kInboxBytes);
    g.wr(REG(DMU, DMCUB_OUTBOX1_SIZE), kInboxBytes);
    g.wr(REG(DMU, DMCUB_SCRATCH14), 0); // no boot options
    g.wr(soft, g.rd(soft) & ~(1u << 8));
    g.wr(REG(DMU, DMCUB_SCRATCH15), 0);
    g.wr(cntl, g.rd(cntl) | 1u << 16 | 1u << 19); // ENABLE, TRACEPORT_EN
    g.wr(cntl, g.rd(cntl) & ~(1u << 17));
    const bool ok = wait_reg(g, REG(DMU, DMCUB_SCRATCH0), 3, 3, 100); // dal_fw, mailbox_rdy
    printf("The display firmware %s (SCRATCH0 0x%08x)\n", ok ? "runs" : "DOES NOT START", g.rd(REG(DMU, DMCUB_SCRATCH0)));
    return ok;
}

constexpr uint32_t kDmubVbios = 128; // DMUB_CMD__VBIOS; its sub types are dmub_cmd_vbios_type
// ATOM_ENCODER_MODE_DVI, as UEFI drives HDMI monitors at 1920x1080 (no audio, no info frames), and _HDMI, which faster
// links need
constexpr uint32_t kDvi = 2, kHdmi = 3;
constexpr uint32_t kDviMax = 165000, kUnscrambledMax = 340000; // kHz
constexpr uint32_t encoder_mode(uint32_t khz) { return khz > kDviMax ? kHdmi : kDvi; }

bool set_pixel_clock(const Gpu &g, const Hdmi &port, uint32_t khz) { // set_pixel_clock_v7
    uint8_t p[16] = {};
    const uint32_t clk = khz * 10;
    memcpy(p, &clk, 4);
    p[4] = uint8_t(20 + port.phy); // ATOM_COMBOPHY_PLL0
    p[5] = port.encoder, p[6] = uint8_t(encoder_mode(khz));
    return dmub_command(g, "pixel clock", kDmubVbios, 2, p, sizeof p); // crtc_id 0, no deep color
}
bool set_up_encoder(const Gpu &g, uint32_t khz) { // encoder_control_digx_v1_5
    uint8_t p[12] = {0, 0x0f, uint8_t(encoder_mode(khz)), 4};  // DIG0, ATOM_ENCODER_CMD_STREAM_SETUP, 4 lanes
    const uint32_t clk = khz / 10;
    memcpy(p + 4, &clk, 4);
    p[8] = 2; // PANEL_8BIT_PER_COLOR
    return dmub_command(g, "encoder", kDmubVbios, 0, p, sizeof p);
}
bool transmitter(const Gpu &g, const Hdmi &port, bool on, uint32_t khz) { // transmitter_control_v1_6
    uint8_t p[60] = {uint8_t(port.phy), on, uint8_t(encoder_mode(khz)), 4};
    const uint32_t clk = khz / 10;
    memcpy(p + 4, &clk, 4);
    p[8] = uint8_t(port.hpd + 1), p[9] = 1; // front end DIG0
    return dmub_command(g, on ? "transmitter on" : "transmitter off", kDmubVbios, 1, p, sizeof p);
}

// Any mode on pipe 0, as a linear 32-bit surface shown 1:1. The values without a formula are UEFI's on a RX 6700 XT at
// 1920x1080. What stays at its default (the same on an unused pipe, or after reset_pipe0) is left out. Linux's order:
// dcn20_enable_stream_timing, then the pipe.
constexpr uint32_t kMaxPixels = 4096 * 2304, kSurfaceBytes = 32 * kMiB; // the scanout buffers are this far apart
uint32_t pitch_pixels(const windfall::Mode &m) { return (uint32_t(m.hdisplay) + 63) & ~63u; } // 256 bytes
struct Pipe0Value { uint32_t reg, value; };
#define P0(name, value) {REG(DMU, name), value}
void write_pipe0(const Gpu &g, const windfall::Mode &m) {
    const uint32_t w = m.hdisplay, h = m.vdisplay, size = h << 16 | w;
    // The engine counts from the start of the sync pulses
    const uint32_t hStart = m.htotal - (m.hsync_start - w), hEnd = hStart - w, hBlank = hEnd << 16 | hStart;
    const uint32_t vStart = m.vtotal - (m.vsync_start - h), vEnd = vStart - h, vBlank = vEnd << 16 | vStart;
    // The next frame's fetch starts 193 us before its first line, UEFI's 13 lines, and is 44 us shorter
    const double lineUs = m.htotal * 1000.0 / m.clock;
    const uint32_t startup = std::min<uint32_t>(uint32_t(std::ceil(192.5 / lineUs)), m.vtotal - h - 1);
    const uint32_t prefetch = std::min<uint32_t>(startup - std::min<uint32_t>(uint32_t(std::ceil(44 / lineUs)), startup - 1), 63);
    const uint32_t offset = (m.htotal + 2u) / 4, width = std::min<uint32_t>(uint32_t(uint64_t(320) * m.clock / 148500), 1023);
    const uint32_t ready = uint32_t(uint64_t(300) * m.clock / 148500);
    // display_rq_dlg_calc_30.c, in cycles of the hub's timer: the 100 MHz crystal over REFDIV
    const uint32_t div = std::max(g.rd(REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)) & 0xf, 1u);
    const double ref = 100000.0 / div / m.clock;
    const uint32_t behindScaler = uint32_t(214 * ref); // the pipe's delay in pixels at a display clock like the mode's
    const uint32_t vblankTtu = std::min<uint32_t>(0x50aa, uint32_t((m.vtotal - h) * lineUs * 0.6 * 100 / div));
    const uint32_t lines = std::min<uint32_t>(8, 2744 / ((w + 5) / 6)); // the line buffer holds this many
    const Pipe0Value values[] = {
        P0(HUBP0_HUBP_CLK_CNTL, 0x00f11111), P0(DPP_TOP0_DPP_CONTROL, 0x70000010), P0(OPP_PIPE0_OPP_PIPE_CONTROL, 1),
        // Timing: borders none, sync at the start of the line and of the frame
        P0(ODM0_OPTC_INPUT_GLOBAL_CONTROL, 1u << 12), // OPTC_UNDERFLOW_CLEAR
        P0(OTG0_OTG_H_TOTAL, m.htotal - 1u), P0(OTG0_OTG_H_BLANK_START_END, hBlank),
        P0(OTG0_OTG_H_SYNC_A, uint32_t(m.hsync_end - m.hsync_start) << 16), P0(OTG0_OTG_H_SYNC_A_CNTL, m.nhsync),
        P0(OTG0_OTG_V_TOTAL, m.vtotal - 1u), P0(OTG0_OTG_V_BLANK_START_END, vBlank),
        P0(OTG0_OTG_V_SYNC_A, uint32_t(m.vsync_end - m.vsync_start) << 16), P0(OTG0_OTG_V_SYNC_A_CNTL, m.nvsync),
        P0(OTG0_OTG_VSTARTUP_PARAM, startup), P0(OTG0_OTG_VUPDATE_PARAM, width << 16 | offset),
        P0(OTG0_OTG_VREADY_PARAM, ready), P0(OTG0_OTG_GLOBAL_CONTROL2, 0),
        P0(OTG0_OTG_STATIC_SCREEN_CONTROL, 0x02010000), P0(OTG0_OTG_DRR_CONTROL, uint32_t(m.vtotal) << 16),
        P0(VTG0_CONTROL, 1u << 31 | vStart << 16 | (startup > vEnd + 1 ? startup - vEnd - 1 : 0)), // ENABLE, VCOUNT_INIT, FP2
        // Formatter, blender: pipe 0 alone, no dithering
        P0(FMT0_FMT_BIT_DEPTH_CONTROL, 0), P0(DPG0_DPG_CONTROL, 0x30), P0(DPG0_DPG_DIMENSIONS, w << 16 | h),
        P0(MPCC0_MPCC_TOP_SEL, 0), P0(MPCC0_MPCC_BOT_SEL, 0), P0(MPCC0_MPCC_OPP_ID, 0), P0(MPC_OUT0_MUX, 0x4000),
        // Scaler: 1:1
        P0(DSCL0_SCL_MODE, 1), P0(DSCL0_DSCL_CONTROL, 1), P0(DSCL0_DSCL_2TAP_CONTROL, 0x01110111),
        P0(DSCL0_SCL_HORZ_FILTER_SCALE_RATIO, 1u << 24), P0(DSCL0_SCL_VERT_FILTER_SCALE_RATIO, 1u << 24),
        P0(DSCL0_SCL_BLACK_COLOR, 0), P0(DSCL0_DSCL_AUTOCAL, 0x100), P0(DSCL0_OTG_H_BLANK, hBlank),
        P0(DSCL0_OTG_V_BLANK, vBlank), P0(DSCL0_RECOUT_SIZE, size), P0(DSCL0_MPC_SIZE, size),
        P0(DSCL0_LB_MEMORY_CTRL, lines << 24 | lines << 16 | 0x3f00), P0(CM0_CM_CONTROL, 1), // CM_BYPASS
        // Surface: linear, 32 bits
        P0(HUBP0_DCSURF_SURFACE_CONFIG, 8), P0(HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION, size),
        P0(HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION, size), P0(HUBP0_DCHUBP_REQ_SIZE_CONFIG, 0x055d0300),
        P0(HUBPREQ0_DCSURF_SURFACE_PITCH, pitch_pixels(m)), P0(HUBPREQ0_DCN_SURF0_TTU_CNTL0, 0x08000000),
        P0(HUBPREQ0_PREFETCH_SETTINGS, prefetch << 26 | 1u << 19), P0(HUBPREQ0_PREFETCH_SETTINGS_C, 1u << 19), // 1 line a line
        P0(HUBPREQ0_VBLANK_PARAMETERS_0, 0x301),
        // When it asks for memory, and how urgently
        P0(HUBPREQ0_DCN_TTU_QOS_WM, std::min<uint32_t>(uint32_t(4 * m.htotal * ref), 0x3fff) << 16),
        P0(HUBPREQ0_DCN_GLOBAL_TTU_CNTL, 0xe0000000 | vblankTtu),
        P0(HUBPREQ0_BLANK_OFFSET_0, vEnd << 16 | uint32_t(hEnd * ref)), P0(HUBPREQ0_BLANK_OFFSET_1, vStart * 4),
        P0(HUBPREQ0_DST_DIMENSIONS, uint32_t(ref * m.htotal * 256)), P0(HUBPREQ0_DST_AFTER_SCALER, behindScaler),
        P0(HUBPREQ0_VBLANK_PARAMETERS_1, 0x1a4), P0(HUBPREQ0_VBLANK_PARAMETERS_3, 0x1a4),
        P0(HUBPREQ0_NOM_PARAMETERS_0, 0x200), P0(HUBPREQ0_NOM_PARAMETERS_1, 0xd249), P0(HUBPREQ0_NOM_PARAMETERS_4, 0x20),
        P0(HUBPREQ0_NOM_PARAMETERS_5, 0xd24), P0(HUBPREQ0_REF_FREQ_TO_PIX_FREQ, uint32_t(ref * (1u << 19))),
        P0(HUBPREQ0_CURSOR_SETTINGS, 0x300), P0(HUBPRET0_HUBPRET_MEM_PWR_CTRL, 0x00100020),
        P0(CURSOR0_0_CURSOR_MEM_PWR_CTRL, 0x20),
    };
    for (const Pipe0Value &v : values) g.wr(v.reg, v.value);
    const uint32_t hub = REG(DMU, HUBP0_DCHUBP_CNTL);
    const bool late = startup - double(ready + width + offset) / m.htotal <= vEnd; // VREADY_AT_OR_AFTER_VSYNC
    g.wr(hub, (g.rd(hub) & ~(1u << 8)) | uint32_t(late) << 8);
}
#undef P0

// Switches the pipe's hub and scaler off and on again, which resets their registers (dcn20_hubp_pg_control).
bool reset_pipe0(const Gpu &g) {
    const uint32_t request = REG(DMU, DC_IP_REQUEST_CNTL), before = g.rd(request);
    g.wr(request, 1); // IP_REQUEST_EN
    bool ok = true;
    for (const uint32_t gate : {1u << 8, 0u}) // DOMAIN_POWER_GATE
        for (const auto &d : {Pipe0Value{REG(DMU, DOMAIN1_PG_CONFIG), REG(DMU, DOMAIN1_PG_STATUS)},
                              Pipe0Value{REG(DMU, DOMAIN0_PG_CONFIG), REG(DMU, DOMAIN0_PG_STATUS)}}) {
            g.wr(d.reg, gate);
            ok &= wait_reg(g, d.value, 3u << 30, gate ? 2u << 30 : 0, 10); // DOMAIN_PGFSM_PWR_STATUS
        }
    g.wr(request, before);
    if (!ok) printf("The display pipe does not switch off and on\n");
    return ok;
}

// What UEFI's display driver does once and nobody has done on a host without UEFI (dcn30_init_hw,
// hubbub3_init_dchub_sys_ctx): the firmware's own first setup, where VRAM is, and the hub's timer.
bool init_display(const Gpu &g) {
    const uint32_t base = REG(DMU, DCN_VM_FB_LOCATION_BASE), top = REG(DMU, DCN_VM_FB_LOCATION_TOP);
    const uint32_t offset = REG(DMU, DCN_VM_FB_OFFSET), timer = REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL);
    const uint32_t first = uint32_t(g.fbMc >> 24), last = uint32_t((g.fbMc + g.memBytes - 1) >> 24);
    if (g.rd(base) == first && g.rd(timer) >> 12 & 1) return true; // UEFI may end VRAM higher than memBytes does
    printf("The display engine was never set up: VRAM 0x%x to 0x%x + 0x%x, timer 0x%x\n", g.rd(base), g.rd(top),
           g.rd(offset), g.rd(timer));
    // enable_disp_power_gating_v2_1: ATOM_INIT for all, then ATOM_DISABLE for each pipe
    for (int pipe = -1; pipe < 5; ++pipe) {
        const uint8_t p[20] = {uint8_t(std::max(pipe, 0)), uint8_t(pipe < 0 ? 7 : 0)};
        if (!dmub_command(g, pipe < 0 ? "display engine" : "pipe", kDmubVbios, 3, p, sizeof p)) return false;
    }
    g.wr(base, first);
    g.wr(top, std::max(g.rd(top), last)); // ASIC_Init may count the reserved end too
    g.wr(offset, uint32_t(g.fbPa >> 24));
    g.wr(REG(DMU, DCN_VM_AGP_BOT), 0xffffff); // none
    g.wr(REG(DMU, DCN_VM_AGP_TOP), 0);
    g.wr(REG(DMU, DCN_VM_AGP_BASE), 0);
    if (!(g.rd(timer) >> 12 & 1)) g.wr(timer, 1u << 12 | 2); // 100 MHz over 2
    g.wr(REG(DMU, DIO_MEM_PWR_CTRL), 0);
    return true;
}

// The display and pixel pipe clocks are one PLL's, divided (dcn20_update_clocks_update_dentist). The firmware leaves
// 166 MHz. DIDs count from 8 in steps of 1/4 from 2, and from 64 in steps of 1/2 from 16.
constexpr uint32_t kDisplayPllMHz = 3650, kBootDid = 76;
constexpr uint32_t did_quarters(uint32_t did) { return did < 64 ? 8 + (did - 8) : 64 + (did - 64) * 2; }
bool set_display_clocks(const Gpu &g, uint32_t khz) {
    const uint32_t want = khz / 1000 * 103 / 100 + 1; // the link's spread and the clock's own ramp
    uint32_t did = kBootDid;
    while (did > 8 && kDisplayPllMHz * 4 / did_quarters(did) < want) --did;
    const uint32_t mhz = kDisplayPllMHz * 4 / did_quarters(did), r = REG(DMU, DENTIST_DISPCLK_CNTL), before = g.rd(r) & 0x7f;
    // More than the boot voltage is sure to carry (dcn3_02_soc's lowest state) has to be asked for
    if (did < kBootDid && !display_power(g, mhz)) return false;
    bool ok = true;
    if (before != did) {
        g.wr(r, (g.rd(r) & ~0x7fu) | did);
        ok = wait_reg(g, r, 1u << 19, 1u << 19, 100); // DISPCLK_CHG_DONE
    }
    if ((g.rd(r) >> 24 & 0x7f) != did) {
        g.wr(r, (g.rd(r) & ~(0x7fu << 24)) | did << 24);
        ok &= wait_reg(g, r, 1u << 20, 1u << 20, 100); // DPPCLK_CHG_DONE
    }
    printf("Display clock %u MHz%s\n", mhz, ok ? "" : ": NOT reached");
    return ok;
}

// HDMI mode's own packets, and scrambling above 340 MHz (enc3_stream_encoder_hdmi_set_stream_attribute, vpg3).
void set_up_hdmi(const Gpu &g, const windfall::Mode &m) {
    const uint32_t control = REG(DMU, DIG0_HDMI_CONTROL), vbi = REG(DMU, DIG0_HDMI_VBI_PACKET_CONTROL);
    const uint32_t generic = REG(DMU, DIG0_HDMI_GENERIC_PACKET_CONTROL0), gc = REG(DMU, DIG0_HDMI_GC);
    const bool hdmi = encoder_mode(m.clock) == kHdmi, fast = m.clock > kUnscrambledMax;
    // KEEPOUT_MODE, NO_EXTRA_NULL_PACKET_FILLED, PACKET_GEN_VERSION; DATA_SCRAMBLE_EN, CLOCK_CHANNEL_RATE
    g.wr(control, (g.rd(control) & ~0x31000006u) | 0x19 | (fast ? 6 : 0));
    g.wr(generic, g.rd(generic) & ~3u);
    if (!hdmi) return;
    g.wr(vbi, g.rd(vbi) | 0x31); // NULL_SEND, GC_SEND, GC_CONT
    g.wr(gc, g.rd(gc) & ~1u);    // AVMUTE
    // The AVI info frame (CTA-861): RGB with the full range of values. The code of a 4K mode up to 30 Hz stays 0, as HDMI
    // wants.
    uint8_t p[36] = {0x82, 2, 13, 0, 0, 0x02, 0x08, 0x08};
    for (const windfall::CtaMode &c : windfall::kCta)
        if (c.mode.clock == m.clock && c.mode.hdisplay == m.hdisplay && c.mode.vdisplay == m.vdisplay &&
            c.mode.htotal == m.htotal && !(m.vdisplay == 2160 && m.clock <= 297000))
            p[8] = c.vic;
    uint8_t sum = 0;
    for (const uint8_t v : p) sum = uint8_t(sum + v);
    p[4] = uint8_t(-sum);
    g.wr(REG(DMU, VPG0_VPG_GENERIC_PACKET_ACCESS_CTRL), 0);
    for (unsigned i = 0; i < 9; ++i) {
        uint32_t v;
        memcpy(&v, p + 4 * i, 4);
        g.wr(REG(DMU, VPG0_VPG_GENERIC_PACKET_DATA), v);
    }
    g.wr(REG(DMU, VPG0_VPG_GSP_IMMEDIATE_UPDATE_CTRL), 1);
    const uint32_t line = REG(DMU, DIG0_HDMI_GENERIC_PACKET_CONTROL1);
    g.wr(line, (g.rd(line) & 0xffff0000u) | 2);
    g.wr(generic, g.rd(generic) | 3); // GENERIC0_SEND, _CONT
}

// Scrambling is on both ends or on neither (link_ddc.c write_scdc_data).
constexpr uint8_t kScdc = 0x54;
bool set_monitor_scrambling(const Gpu &g, const Hdmi &port, bool on) {
    const uint8_t source[] = {0x02, 1}, config[] = {0x20, uint8_t(on ? 3 : 0)}; // SCRAMBLING_ENABLE, a clock of 1/40
    return ddc_transfer(g, port, kScdc, source, 2, nullptr, 0) && ddc_transfer(g, port, kScdc, config, 2, nullptr, 0);
}

bool set_mode(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios, const windfall::Mode &m, const windfall::Monitor *monitor) {
    Hdmi port{};
    if (!open_hdmi(g, vbios, port) || !start_dmub(g, fwDir, vbios)) return false;
    printf("Setting %ux%u at %.2f Hz, %.2f MHz, %s\n", m.hdisplay, m.vdisplay, m.millihertz() / 1000.0, m.clock / 1000.0,
           monitor_there(g, port) ? "for the connected monitor" : "without a monitor");
    const uint32_t hub = REG(DMU, HUBP0_DCHUBP_CNTL), otg = REG(DMU, OTG0_OTG_CONTROL), clock = REG(DMU, OTG0_OTG_CLOCK_CONTROL);
    if (g.rd(otg) & 1) {
        g.wr(hub, g.rd(hub) | 1u); // HUBP_BLANK_EN
        sleep_us(40000);
        if (!transmitter(g, port, false, 0)) return false;
        g.wr(otg, g.rd(otg) & ~1u);
        sleep_us(40000);
    }
    if (!init_display(g) || !reset_pipe0(g) || !set_display_clocks(g, m.clock)) return false;
    const bool fast = m.clock > kUnscrambledMax;
    if (monitor && monitor->scdc && !set_monitor_scrambling(g, port, fast) && fast) return false;
    g.wr(REG(DMU, OTG0_PIXEL_RATE_CNTL), 0); // from the PHY's PLL
    if (!set_pixel_clock(g, port, m.clock)) return false;
    g.wr(REG(DMU, ODM0_OPTC_INPUT_CLOCK_CONTROL), 2); // OPTC_INPUT_CLK_EN
    g.wr(clock, 1);                                    // OTG_CLOCK_EN
    if (!wait_reg(g, clock, 1u << 8, 1u << 8, 10)) return printf("The timing generator's clock does not start\n"), false;
    write_pipe0(g, m);
    g.wr(otg, 0x301); // OTG_MASTER_EN
    if (!set_up_encoder(g, m.clock)) return false;
    set_up_hdmi(g, m);
    if (!transmitter(g, port, true, m.clock)) return false;
    if (fast) {
        sleep_us(200000);
        const uint8_t at = 0x21; // SCRAMBLER_STATUS
        uint8_t status = 0;
        if (!ddc_transfer(g, port, kScdc, &at, 1, &status, 1) || !(status & 1))
            printf("The monitor does NOT report a scrambled signal\n");
        else printf("The monitor reports a scrambled signal\n");
    }
    return true;
}

// The pipe reads frames of w x h and enlarges them to fit the mode, with black bars if the shapes differ: between two
// pixels each way (dcn10_dpp_dscl.c, and dc_resource.c's calculate_init_and_vp).
bool set_frame(const Gpu &g, const windfall::Mode &m, uint32_t w, uint32_t h) {
    const uint32_t mw = m.hdisplay, mh = m.vdisplay;
    if (w < 320 || h < 200 || w > mw || h > mh) return printf("Frames of %ux%u can't be shown at %ux%u\n", w, h, mw, mh), false;
    const bool wide = w * mh >= h * mw;
    const uint32_t ow = wide ? mw : w * mh / h & ~1u, oh = wide ? h * mw / w & ~1u : mh;
    const auto ratio = [](uint32_t from, uint32_t to) { return uint32_t((uint64_t(from) << 19) / to); };
    const uint32_t rh = ratio(w, ow), rv = ratio(h, oh), ih = (rh + (3u << 19)) / 2, iv = (rv + (3u << 19)) / 2; // two taps
    const uint32_t lock = REG(DMU, OTG0_OTG_MASTER_UPDATE_LOCK);
    g.wr(lock, 1); // all of it in one vertical blank
    const bool held = wait_reg(g, lock, 1u << 8, 1u << 8, 40);
    const Pipe0Value values[] = {
        {REG(DMU, DSCL0_SCL_HORZ_FILTER_SCALE_RATIO), rh << 5}, {REG(DMU, DSCL0_SCL_HORZ_FILTER_SCALE_RATIO_C), rh << 5},
        {REG(DMU, DSCL0_SCL_VERT_FILTER_SCALE_RATIO), rv << 5}, {REG(DMU, DSCL0_SCL_VERT_FILTER_SCALE_RATIO_C), rv << 5},
        {REG(DMU, DSCL0_SCL_HORZ_FILTER_INIT), ih << 5}, {REG(DMU, DSCL0_SCL_HORZ_FILTER_INIT_C), ih << 5},
        {REG(DMU, DSCL0_SCL_VERT_FILTER_INIT), iv << 5}, {REG(DMU, DSCL0_SCL_VERT_FILTER_INIT_C), iv << 5},
        {REG(DMU, DSCL0_SCL_VERT_FILTER_INIT_BOT), (iv + rv) << 5}, {REG(DMU, DSCL0_SCL_VERT_FILTER_INIT_BOT_C), (iv + rv) << 5},
        {REG(DMU, DSCL0_SCL_TAP_CONTROL), 0x1111}, // two taps
        {REG(DMU, DSCL0_DSCL_2TAP_CONTROL), w == ow && h == oh ? 0x01110111u : 0x00010001u}, // UEFI's; no sharpening
        {REG(DMU, DSCL0_RECOUT_START), (mh - oh) / 2 << 16 | (mw - ow) / 2}, {REG(DMU, DSCL0_RECOUT_SIZE), oh << 16 | ow},
        {REG(DMU, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION), h << 16 | w}, {REG(DMU, HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION), h << 16 | w},
        {REG(DMU, HUBPREQ0_DCSURF_SURFACE_PITCH), (w + 63) & ~63u},
    };
    for (const Pipe0Value &v : values) g.wr(v.reg, v.value);
    g.wr(lock, 0);
    printf("Frames of %ux%u, shown at %ux%u%s\n", w, h, ow, oh, held ? "" : " (without the lock)");
    return true;
}

// The modes this code can show, of those the monitor lists.
std::vector<windfall::Mode> usable_modes(const windfall::Monitor &m) {
    std::vector<windfall::Mode> out;
    for (const windfall::Mode &a : m.modes)
        if (a.hdisplay >= 1024 && a.vdisplay >= 720 && a.hdisplay % 2 == 0 && a.clock <= 600000 &&
            uint32_t(a.hdisplay) * a.vdisplay <= kMaxPixels && uint64_t(pitch_pixels(a)) * a.vdisplay * 4 <= kSurfaceBytes)
            out.push_back(a);
    return out;
}
