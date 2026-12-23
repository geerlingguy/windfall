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
bool monitor_there(const Gpu &g, const Hdmi &port) { return g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, port.hpd)) >> 1 & 1; }

// One 128-byte EDID block through the display engine's I2C block, in the order Linux uses it on this card.
bool read_edid(const Gpu &g, const Hdmi &port, uint32_t block, uint8_t *out) {
#define DDC(name1, name2) (REG(DMU, name1) + port.ddc * (mm##name2 - mm##name1))
    const uint32_t arb = REG(DMU, DC_I2C_ARBITRATION), control = REG(DMU, DC_I2C_CONTROL), data = REG(DMU, DC_I2C_DATA);
    const uint32_t mask = DDC(DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK), select = port.ddc << 8;
    g.wr(mask, g.rd(mask) | 0x1010);                     // CLK_PD_EN, DATA_PD_EN: the pins belong to the I2C block
    g.wr(arb, (g.rd(arb) & ~(1u << 21)) | 1u << 20);     // SW_USE_I2C_REG_REQ
    if (!wait_reg(g, arb, 3u << 2, 1u << 2, 100)) return printf("The I2C block is busy (0x%x)\n", g.rd(arb)), false;
    g.wr(DDC(DC_I2C_DDC1_SPEED, DC_I2C_DDC2_SPEED), 500u << 16 | 2u << 8 | 2); // 100 kHz
    g.wr(control, select | 1u << 3);                     // SW_STATUS_RESET
    g.wr(DDC(DC_I2C_DDC1_SETUP, DC_I2C_DDC2_SETUP), 3u << 24 | 1u << 6); // TIME_LIMIT, ENABLE
    g.wr(REG(DMU, DC_I2C_TRANSACTION0), 1u << 16 | 1u << 12 | 1u << 8);  // write one byte: START, STOP_ON_NACK
    g.wr(data, 1u << 31 | 0xa0u << 8);
    g.wr(data, (block * 128) << 8);
    g.wr(REG(DMU, DC_I2C_TRANSACTION1), 128u << 16 | 1u << 13 | 1u << 12 | 1u << 8 | 1); // read 128: STOP, START
    g.wr(data, 0xa1u << 8);
    g.wr(control, select | 1u << 20); // two transactions
    g.wr(control, select | 1u << 20 | 1);
    const uint32_t status = REG(DMU, DC_I2C_SW_STATUS);
    const bool done = wait_for([&] { return (g.rd(status) & 3) != 1 && g.rd(status) & 0x1f4; }, 200);
    const uint32_t s = g.rd(status);
    const bool ok = done && s & 4 && !(s & 0x1f0);
    if (ok) {
        g.wr(data, 1u << 31 | 3u << 16 | 1); // read from index 3 on, behind the three bytes written
        for (unsigned i = 0; i < 128; ++i) out[i] = uint8_t(g.rd(data) >> 8);
    }
    g.wr(control, select | 1u << 20 | 1u << 3);
    g.wr(arb, (g.rd(arb) & ~(1u << 20)) | 1u << 21); // SW_DONE_USING_I2C_REG
#undef DDC
    if (!ok) printf("No EDID: I2C status 0x%x\n", s);
    return ok;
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
constexpr uint32_t kDvi = 2;         // ATOM_ENCODER_MODE_DVI, as UEFI drives HDMI monitors: no audio, no info frames

bool set_pixel_clock(const Gpu &g, const Hdmi &port, uint32_t khz) { // set_pixel_clock_v7
    uint8_t p[16] = {};
    const uint32_t clk = khz * 10;
    memcpy(p, &clk, 4);
    p[4] = uint8_t(20 + port.phy); // ATOM_COMBOPHY_PLL0
    p[5] = port.encoder, p[6] = kDvi;
    return dmub_command(g, "pixel clock", kDmubVbios, 2, p, sizeof p); // crtc_id 0, no deep color
}
bool set_up_encoder(const Gpu &g, uint32_t khz) { // encoder_control_digx_v1_5
    uint8_t p[12] = {0, 0x0f, uint8_t(kDvi), 4};  // DIG0, ATOM_ENCODER_CMD_STREAM_SETUP, 4 lanes
    const uint32_t clk = khz / 10;
    memcpy(p + 4, &clk, 4);
    p[8] = 2; // PANEL_8BIT_PER_COLOR
    return dmub_command(g, "encoder", kDmubVbios, 0, p, sizeof p);
}
bool transmitter(const Gpu &g, const Hdmi &port, bool on, uint32_t khz) { // transmitter_control_v1_6
    uint8_t p[60] = {uint8_t(port.phy), on, uint8_t(kDvi), 4};
    const uint32_t clk = khz / 10;
    memcpy(p + 4, &clk, 4);
    p[8] = uint8_t(port.hpd + 1), p[9] = 1; // front end DIG0
    return dmub_command(g, on ? "transmitter on" : "transmitter off", kDmubVbios, 1, p, sizeof p);
}

// 1920x1080 at 60 Hz on pipe 0, for a boot whose UEFI set no mode or one this code can't show: the values UEFI
// writes on a RX 6700 XT when a monitor is connected. What stays at its default (the same on an unused pipe, or
// after reset_pipe0) is left out. Linux's order: dcn20_enable_stream_timing, then the pipe.
struct Pipe0Value { uint32_t reg, value; };
#define P0(name, value) {REG(DMU, name), value}
void write_pipe0(const Gpu &g) {
    const Pipe0Value values[] = {
        P0(HUBP0_HUBP_CLK_CNTL, 0x00f11111), P0(DPP_TOP0_DPP_CONTROL, 0x70000010), P0(OPP_PIPE0_OPP_PIPE_CONTROL, 1),
        // Timing: 2200 x 1125, borders none, sync at the start of the line and of the frame
        P0(ODM0_OPTC_INPUT_GLOBAL_CONTROL, 1u << 12), // OPTC_UNDERFLOW_CLEAR
        P0(OTG0_OTG_H_TOTAL, 2199), P0(OTG0_OTG_H_BLANK_START_END, 0x00c00840), P0(OTG0_OTG_H_SYNC_A, 0x002c0000),
        P0(OTG0_OTG_V_TOTAL, 1124), P0(OTG0_OTG_V_BLANK_START_END, 0x00290461), P0(OTG0_OTG_V_SYNC_A, 0x00050000),
        P0(OTG0_OTG_VSTARTUP_PARAM, 0x0000000d), P0(OTG0_OTG_VUPDATE_PARAM, 0x01400226),
        P0(OTG0_OTG_VREADY_PARAM, 0x0000012c), P0(OTG0_OTG_GLOBAL_CONTROL2, 0),
        P0(OTG0_OTG_STATIC_SCREEN_CONTROL, 0x02010000), P0(OTG0_OTG_DRR_CONTROL, 0x04650000),
        P0(VTG0_CONTROL, 0x84610000),
        // Formatter, blender: pipe 0 alone, no dithering
        P0(FMT0_FMT_BIT_DEPTH_CONTROL, 0), P0(DPG0_DPG_CONTROL, 0x30), P0(DPG0_DPG_DIMENSIONS, 0x07800438),
        P0(MPCC0_MPCC_TOP_SEL, 0), P0(MPCC0_MPCC_BOT_SEL, 0), P0(MPCC0_MPCC_OPP_ID, 0), P0(MPC_OUT0_MUX, 0x4000),
        // Scaler: 1:1
        P0(DSCL0_SCL_MODE, 1), P0(DSCL0_DSCL_CONTROL, 1), P0(DSCL0_DSCL_2TAP_CONTROL, 0x01110111),
        P0(DSCL0_SCL_HORZ_FILTER_SCALE_RATIO, 1u << 24), P0(DSCL0_SCL_VERT_FILTER_SCALE_RATIO, 1u << 24),
        P0(DSCL0_SCL_BLACK_COLOR, 0), P0(DSCL0_DSCL_AUTOCAL, 0x100), P0(DSCL0_OTG_H_BLANK, 0x00c00840),
        P0(DSCL0_OTG_V_BLANK, 0x00290461), P0(DSCL0_RECOUT_SIZE, 0x04380780), P0(DSCL0_MPC_SIZE, 0x04380780),
        P0(DSCL0_LB_MEMORY_CTRL, 0x08083f00), P0(CM0_CM_CONTROL, 1), // CM_BYPASS
        // Surface: 1920x1080, linear, 32 bits
        P0(HUBP0_DCSURF_SURFACE_CONFIG, 8), P0(HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION, 0x04380780),
        P0(HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION, 0x04380780), P0(HUBP0_DCHUBP_REQ_SIZE_CONFIG, 0x055d0300),
        P0(HUBPREQ0_DCSURF_SURFACE_PITCH, 1920), P0(HUBPREQ0_DCN_SURF0_TTU_CNTL0, 0x08000000),
        P0(HUBPREQ0_PREFETCH_SETTINGS, 0x28080000), P0(HUBPREQ0_PREFETCH_SETTINGS_C, 0x00080000),
        P0(HUBPREQ0_VBLANK_PARAMETERS_0, 0x301),
        // When it asks for memory, and how urgently
        P0(HUBPREQ0_DCN_TTU_QOS_WM, 0x06920000), P0(HUBPREQ0_DCN_GLOBAL_TTU_CNTL, 0xe00050aa),
        P0(HUBPREQ0_BLANK_OFFSET_0, 0x00130035), P0(HUBPREQ0_BLANK_OFFSET_1, 0x1136),
        P0(HUBPREQ0_DST_DIMENSIONS, 0x0001e641), P0(HUBPREQ0_VBLANK_PARAMETERS_1, 0x1a4),
        P0(HUBPREQ0_VBLANK_PARAMETERS_3, 0x1a4), P0(HUBPREQ0_NOM_PARAMETERS_0, 0x200),
        P0(HUBPREQ0_NOM_PARAMETERS_1, 0xd249), P0(HUBPREQ0_NOM_PARAMETERS_4, 0x20),
        P0(HUBPREQ0_NOM_PARAMETERS_5, 0xd24), P0(HUBPREQ0_REF_FREQ_TO_PIX_FREQ, 0x00014e5e),
        P0(HUBPREQ0_CURSOR_SETTINGS, 0x300), P0(HUBPRET0_HUBPRET_MEM_PWR_CTRL, 0x00100020),
        P0(CURSOR0_0_CURSOR_MEM_PWR_CTRL, 0x20),
    };
    for (const Pipe0Value &v : values) g.wr(v.reg, v.value);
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

bool set_1080p(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios) {
    constexpr uint32_t kHz = 148500; // CEA-861 1920x1080 at 60 Hz
    Hdmi port{};
    if (!find_hdmi(vbios, port) || !start_dmub(g, fwDir, vbios)) return false;
    printf("Setting 1920x1080 at 60 Hz, %s\n", monitor_there(g, port) ? "for the connected monitor" : "without a monitor");
    const uint32_t hub = REG(DMU, HUBP0_DCHUBP_CNTL), otg = REG(DMU, OTG0_OTG_CONTROL), clock = REG(DMU, OTG0_OTG_CLOCK_CONTROL);
    if (g.rd(otg) & 1) {
        g.wr(hub, g.rd(hub) | 1u); // HUBP_BLANK_EN
        sleep_us(40000);
        if (!transmitter(g, port, false, 0)) return false;
        g.wr(otg, g.rd(otg) & ~1u);
        sleep_us(40000);
    }
    if (!reset_pipe0(g)) return false;
    g.wr(REG(DMU, OTG0_PIXEL_RATE_CNTL), 0); // from the PHY's PLL
    if (!set_pixel_clock(g, port, kHz)) return false;
    g.wr(REG(DMU, ODM0_OPTC_INPUT_CLOCK_CONTROL), 2); // OPTC_INPUT_CLK_EN
    g.wr(clock, 1);                                    // OTG_CLOCK_EN
    if (!wait_reg(g, clock, 1u << 8, 1u << 8, 10)) return printf("The timing generator's clock does not start\n"), false;
    write_pipe0(g);
    g.wr(otg, 0x301); // OTG_MASTER_EN
    return set_up_encoder(g, kHz) && transmitter(g, port, true, kHz);
}
