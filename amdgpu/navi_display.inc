// SPDX-License-Identifier: MIT
// The display engines of Navi 14 (DCN 2.0) and Navi 22 (DCN 3.0), part of gfx10.cpp, and Navi 32 (DCN 3.2, part of
// gfx11.cpp): the monitor's EDID, and the display controller's own firmware (DMUB), which programs the pixel clock and the
// transmitter. These cards' VBIOSes have no tables for those, but Navi 14's has, and no such firmware. DisplayPort's link is trained here, with dp_link.hpp.
// After Linux v6.18 (MIT, Copyright Advanced Micro Devices, Inc.): dce_i2c_hw.c, hw_ddc.c, dmub_dcn20.c, dmub_dcn30.c,
// dmub_dcn32.c, dmub_srv.c, dmub_cmd.h, command_table2.c, dcn32_hwseq.c, dcn32_dio_stream_encoder.c; for
// DisplayPort dce_aux.c, dcn10_link_encoder.c, dcn10_stream_encoder.c, dcn20_stream_encoder.c and dce_clock_source.c.
//
// The file that includes this defines DCN32, DCN41, DCN20 and NAVI33 (0 or 1) and OFFSET(name), a register's offset in its block.
// Navi 14 differs from Navi 22 in the registers' fields as dcn20_hubbub.c, dcn20_mpc.c and dcn10_stream_encoder.c say. What Navi 32
// needs beyond Navi 22 is what Linux wrote for 1920x1080 on a W7700.

// The display engine, read only: which timing generators run, and what the hubs scan out. dcn_3_0_0_offset.h and
// dcn_3_2_0_offset.h; the instances are evenly spaced.
constexpr uint32_t kPipes = DCN32 ? 4 : DCN20 ? 5 : 6, kPins = DCN41 ? 4 : DCN32 || DCN20 ? 5 : 6;
constexpr uint32_t kLinks = DCN20 ? 6 : kPins; // Navi 14 has five pins, but a W5500's bottom port is on link F
#define DCN_REG(block, name, i) (REG(DMU, block##0_##name) + (i) * (OFFSET(block##1_##name) - OFFSET(block##0_##name)))
void print_display(const Gpu &g, const char *when) {
    uint32_t running = 0, before[kPipes], after[kPipes];
    for (unsigned i = 0; i < kPipes; ++i) {
        running |= (g.rd(DCN_REG(OTG, OTG_CONTROL, i)) >> 16 & 1) << i; // OTG_CURRENT_MASTER_EN_STATE
        before[i] = g.rd(DCN_REG(OTG, OTG_STATUS_FRAME_COUNT, i));
    }
    if (running) sleep_us(50000);
    printf("Display %s: %s", when, running ? "" : "no timing generator runs\n");
    for (unsigned i = 0; i < kPipes; ++i) {
        if (!(running >> i & 1)) continue;
        after[i] = g.rd(DCN_REG(OTG, OTG_STATUS_FRAME_COUNT, i));
        printf("OTG%u %u frames in 50 ms, ", i, after[i] - before[i]);
    }
    if (running) printf("VM fault 0x%x\n", g.rd(REG(DMU, DCN_VM_FAULT_STATUS)));
}

// Where the monitor's port hangs, from the VBIOS's object table. All from 0. A DisplayPort connector sends HDMI to a passive
// adapter, and DisplayPort to anything else.
struct Port {
    uint32_t phy, hpd, ddc;
    uint8_t encoder;  // object ID
    bool displayPort; // the connector
    bool dp;          // what to send; look_at_port finds out
    uint8_t connector = 0; // object ID
    uint32_t pipe = 0;     // that sends to it: timing generator, hub and the rest, all of this number
    uint32_t others = 0;   // pipes that show other monitors meanwhile, as bits
    bool adapter() const { return displayPort && !dp; }
};
bool monitor_there(const Gpu &g, const Port &port) { return g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, port.hpd)) >> 1 & 1; }

// atomfirmware.h: display_object_info_table_v1_4 (v1_5 begins the same) and atom_gpio_pin_lut_v2_1.
std::vector<Port> list_ports(const Gfx10Vbios &vbios) {
    const uint8_t *t = vbios.connectors, *lut = vbios.gpioPins;
    const auto u16 = [](const uint8_t *p) { return uint32_t(p[0] | p[1] << 8); };
    std::vector<Port> out;
    const uint32_t size = t ? u16(t) : 0, pins = lut ? (u16(lut) - 4) / 8 : 0;
    for (uint32_t i = 0; size > 8 && i < t[6] && 8 + 16 * (i + 1) <= size; ++i) {
        const uint8_t *path = t + 8 + 16 * i;
        const uint32_t encoder = u16(path + 4), id = encoder & 0xff, second = (encoder >> 8 & 7) == 2;
        const bool displayPort = path[0] == 0x13;          // CONNECTOR_OBJECT_ID_DISPLAYPORT
        if (path[0] != 0x0c && !displayPort) continue;     // CONNECTOR_OBJECT_ID_HDMI_TYPE_A
        // ENCODER_OBJECT_ID_INTERNAL_UNIPHY, UNIPHY1 and UNIPHY2, each with two links
        const uint32_t block = id == 0x1e ? 0 : id == 0x20 ? 1 : id == 0x21 ? 2 : 3;
        uint32_t hpd = ~0u, ddc = ~0u;
        for (uint32_t r = u16(path + 2); r + 4 <= size && t[r] != 0xff && t[r + 1]; r += t[r + 1]) {
            for (uint32_t p = 0; p < pins; ++p) {
                const uint8_t *pin = lut + 4 + 8 * p;
                const uint32_t reg = u16(pin) | u16(pin + 2) << 16;
                if (pin[6] != t[r + 2]) continue;
                if (t[r] == 1) ddc = (reg - REG(DMU, DC_GPIO_DDC1_A)) / (OFFSET(DC_GPIO_DDC2_A) - OFFSET(DC_GPIO_DDC1_A));
                const uint32_t shift = pin[4]; // DC_GPIO_HPD_A: HPD1 to HPD6 at bits 0, 8, 16, 24, 26 and 28
                if (t[r] == 2 && reg == REG(DMU, DC_GPIO_HPD_A)) hpd = shift < 24 ? shift / 8 : 3 + (shift - 24) / 2;
            }
        }
        if (block > 2 || hpd >= kPins || ddc >= kPins) continue;
        out.push_back({block * 2 + second, hpd, ddc, uint8_t(id), displayPort, false, path[0]});
    }
    return out;
}

// The first port with a monitor. Without one the first HDMI port, or else the first DisplayPort connector, ready for the
// passive adapter that needs no training.
bool find_port(const Gpu &g, const Gfx10Vbios &vbios, Port &out) {
    const std::vector<Port> ports = list_ports(vbios);
    const Port *best = nullptr;
    if (size_t(vbios.connector) < ports.size()) return out = ports[size_t(vbios.connector)], true; // --connector
    for (const Port &p : ports) {
        if (monitor_there(g, p)) return out = p, true;
        if (!best || (best->displayPort && !p.displayPort)) best = &p;
    }
    if (best) return out = *best, true;
    printf("The VBIOS lists no display port this code can use\n");
    return false;
}

#define DDC(name1, name2) (REG(DMU, name1) + port.ddc * (OFFSET(name2) - OFFSET(name1)))
// A DisplayPort connector's pins are the monitor's DDC lines, or its AUX channel (hw_ddc.c set_config).
void pads_to_i2c(const Gpu &g, const Port &port) {
    const uint32_t mask = DDC(DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK), before = g.rd(mask);
    const uint32_t pads = REG(DMU, DC_GPIO_AUX_CTRL_5), rx = REG(DMU, PHY_AUX_CNTL);
    g.wr(mask, before | 0x1010); // CLK_PD_EN, DATA_PD_EN
    if ((before & 0x1010) != 0x1010) sleep_us(3000);
    g.wr(mask, (before | 0x1010) & ~0x10101u); // AUX_PAD_MODE; CLK_MASK, DATA_MASK: the pins belong to the I2C block
    g.wr(pads, g.rd(pads) | 1u << (12 + port.ddc)); // DDC_PAD_I2CMODE
    g.wr(rx, (g.rd(rx) & ~(3u << (10 + 2 * port.ddc))) | 1u << (10 + 2 * port.ddc)); // AUX_PAD_RXSEL
}
void pads_to_aux(const Gpu &g, const Port &port) {
    const uint32_t mask = DDC(DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK), pads = REG(DMU, DC_GPIO_AUX_CTRL_5);
    g.wr(mask, (g.rd(mask) & ~0x101u) | 1u << 16);
    g.wr(pads, g.rd(pads) & ~(1u << (12 + port.ddc)));
}

// What hangs on a DisplayPort connector: a passive adapter pulls the clock line up, and a DisplayPort sink pulls it down
// (dp_is_sink_present). The pins are read as plain inputs for that.
bool takes_dp(const Gpu &g, const Port &port) {
    const uint32_t mask = DDC(DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK), en = DDC(DC_GPIO_DDC1_EN, DC_GPIO_DDC2_EN);
    pads_to_i2c(g, port);
    const uint32_t before = g.rd(mask), driven = g.rd(en);
    g.wr(en, driven & ~0x101u);
    g.wr(mask, before | 0x101);
    bool high = false;
    for (unsigned i = 0; i < 4 && !high; ++i) {
        sleep_us(1000);
        high = g.rd(DDC(DC_GPIO_DDC1_Y, DC_GPIO_DDC2_Y)) & 1;
    }
    g.wr(en, driven);
    g.wr(mask, before);
    return !high;
}

// One request on the AUX channel (dce_aux.c), whose blocks belong to the DDC lines.
windfall::DpReply aux_transfer(const Gpu &g, const Port &port, uint8_t command, uint32_t address, uint8_t *bytes, uint32_t count) {
#define AUX(name) (REG(DMU, DP_AUX0_AUX_##name) + port.ddc * (OFFSET(DP_AUX1_AUX_CONTROL) - OFFSET(DP_AUX0_AUX_CONTROL)))
    const uint32_t control = AUX(CONTROL), arb = AUX(ARB_CONTROL), data = AUX(SW_DATA), status = AUX(SW_STATUS), go = AUX(SW_CONTROL);
    const bool write = !(command & 0x10);
    windfall::DpReply reply;
    if ((g.rd(arb) >> 2 & 3) == 2) return reply; // the display firmware has it
    const uint32_t wanted = (g.rd(control) & ~(7u << 20 | 1u << 8)) | port.hpd << 20; // HPD_SEL; LS_READ_EN
    if (!(wanted & 1)) {
        g.wr(AUX(DPHY_RX_CONTROL0), 0x103d1010); // dcn32_link_encoder_hw_init's and enc401_hw_init's, with dcn10_aux_initialize's receive window
        g.wr(AUX(DPHY_TX_CONTROL), 0x21c7a);
        g.wr(control, wanted | 0x11); // EN, RESET
        wait_reg(g, control, 1u << 5, 1u << 5, 1);
        g.wr(control, wanted | 1);
        wait_reg(g, control, 1u << 5, 0, 1);
    } else g.wr(control, wanted);
    g.wr(arb, g.rd(arb) | 1u << 16); // SW_USE_AUX_REG_REQ
    if (wait_reg(g, arb, 3u << 2, 1u << 2, 5)) {
        g.wr(AUX(INTERRUPT_CONTROL), g.rd(AUX(INTERRUPT_CONTROL)) | 2); // SW_DONE_ACK
        wait_reg(g, status, 1, 0, 5);
        const uint32_t send = (g.rd(go) & ~(0x1fu << 16 | 0xfu << 4 | 1)) | (3 + (count ? 1 : 0) + (write ? count : 0)) << 16; // WR_BYTES
        g.wr(go, send);
        g.wr(data, 1u << 31 | uint32_t(command | (address >> 16 & 0xf)) << 8); // from the buffer's start on
        g.wr(data, (address >> 8 & 0xff) << 8);
        g.wr(data, (address & 0xff) << 8);
        if (count) g.wr(data, (count - 1) << 8);
        for (uint32_t i = 0; write && i < count; ++i) g.wr(data, uint32_t(bytes[i]) << 8);
        g.wr(go, send | 1);
        wait_reg(g, status, 1, 1, 5);
        const uint32_t s = g.rd(status), got = s >> 24 & 0x1f;
        // Timeouts, HPD_DISCON, and replies that are not one: INVALID_STOP, RECV_NO_DET, RECV_INVALID_H and _L
        if (s & 1 && !(s & 0xd042f0) && got) {
            g.wr(data, 1u << 31 | 1);
            reply = {true, uint8_t(g.rd(data) >> 12 & 0xf), 0};
            if (!reply.code && got - 1 <= count && !write)
                for (; reply.bytes < got - 1; ++reply.bytes) bytes[reply.bytes] = uint8_t(g.rd(data) >> 8);
        }
    }
    g.wr(arb, (g.rd(arb) & ~(1u << 16)) | 1u << 17); // SW_DONE_USING_AUX_REG
#undef AUX
    return reply;
}
windfall::DpChannel aux_channel(const Gpu &g, const Port &port) {
    pads_to_aux(g, port);
    return {[&g, port](uint8_t command, uint32_t address, uint8_t *data, uint32_t count) {
                return aux_transfer(g, port, command, address, data, count);
            },
            [](uint32_t us) { sleep_us(us); }};
}

// Writes `count` bytes to a device on the monitor's DDC line, then reads `want` bytes back (none: only the write), through
// the display engine's I2C block, in the order Linux uses it on this card.
bool ddc_transfer(const Gpu &g, const Port &port, uint8_t device, const uint8_t *bytes, uint32_t count, uint8_t *in, uint32_t want,
                  bool again = true) {
    const uint32_t arb = REG(DMU, DC_I2C_ARBITRATION), control = REG(DMU, DC_I2C_CONTROL), data = REG(DMU, DC_I2C_DATA);
    const uint32_t mask = DDC(DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK), select = port.ddc << 8, two = want ? 1u << 20 : 0;
    if (DCN32 || port.displayPort) pads_to_i2c(g, port);
    else g.wr(mask, g.rd(mask) | 0x1010);                // CLK_PD_EN, DATA_PD_EN: the pins belong to the I2C block
    const uint32_t setup = DDC(DC_I2C_DDC1_SETUP, DC_I2C_DDC2_SETUP), clock = DCN41 ? 1u << 3 : 0; // DC_I2C_DDC1_CLK_EN
    g.wr(control, g.rd(control) & ~3u); // ends a SOFT_RESET, also one an earlier run left: in it the block takes nothing
    if (clock) g.wr(setup, g.rd(setup) | clock); // the I2C block answers nothing without it
    g.wr(arb, (g.rd(arb) & ~(1u << 21)) | 1u << 20);     // SW_USE_I2C_REG_REQ
    if (!wait_reg(g, arb, 3u << 2, 1u << 2, 100)) return printf("The I2C block is busy (0x%x)\n", g.rd(arb)), false;
    g.wr(control, select);
    g.wr(DDC(DC_I2C_DDC1_SPEED, DC_I2C_DDC2_SPEED), 500u << 16 | 2u << 8 | 2); // 100 kHz
    g.wr(control, select | 1u << 3);                     // SW_STATUS_RESET
    g.wr(setup, 3u << 24 | 1u << 6 | clock);             // TIME_LIMIT, ENABLE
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
    const bool ok = done && s & 4 && !(s & 0x1f0), stuck = (s & 3) == 1; // by a cable pulled during a transfer, say
    if (ok && want) {
        g.wr(data, 1u << 31 | (count + 2) << 16 | 1); // read from behind the bytes written
        for (unsigned i = 0; i < want; ++i) in[i] = uint8_t(g.rd(data) >> 8);
    }
    g.wr(control, select | two | 1u << 3 | uint32_t(stuck) << 1); // SW_STATUS_RESET, SOFT_RESET
    g.wr(arb, (g.rd(arb) & ~(1u << 20)) | 1u << 21); // SW_DONE_USING_I2C_REG
    if (stuck && again) return ddc_transfer(g, port, device, bytes, count, in, want, false);
    if (!ok) printf("No answer from I2C device 0x%x: status 0x%x\n", device, s);
    return ok;
}
#undef DDC
bool read_edid(const Gpu &g, const Port &port, uint32_t block, uint8_t *out) {
    if (port.dp) return windfall::dp_read_edid(aux_channel(g, port), block, out);
    const uint8_t from = uint8_t(block * 128);
    return ddc_transfer(g, port, 0x50, &from, 1, out, 128);
}
// Finds out what a DisplayPort connector has to send. Nothing connected: as for a passive adapter.
void look_at_port(const Gpu &g, Port &port) {
    port.dp = false;
    if (!port.displayPort || !monitor_there(g, port)) return;
    windfall::DpSink sink;
    port.dp = takes_dp(g, port);
    if (!port.dp || windfall::dp_read_sink(aux_channel(g, port), sink)) return;
    uint8_t edid[128];
    port.dp = false;
    port.dp = !read_edid(g, port, 0, edid); // on the DDC lines: a passive adapter after all
    printf("The clock line says DisplayPort, but the AUX channel is silent: taken for %s\n", port.dp ? "DisplayPort" : "a passive adapter");
}

// The port, with the hot-plug pins switched on: without UEFI nothing else does it (dcn10_link_encoder_enable_hpd).
bool open_port(const Gpu &g, const Gfx10Vbios &vbios, Port &out) {
    bool woken = false;
    for (const Port &p : list_ports(vbios)) {
        const uint32_t control = DCN_REG(HPD, DC_HPD_CONTROL, p.hpd), on = 1u << 28; // DC_HPD_EN
        if (g.rd(control) & on) continue;
        g.wr(control, g.rd(control) | on);
        woken = true;
    }
    if (woken) sleep_us(20000);
    if (!find_port(g, vbios, out)) return false;
    look_at_port(g, out);
    return true;
}

// The monitor's EDID (the first two blocks) and what it says.
bool read_monitor(const Gpu &g, const Port &port, windfall::Monitor &m, std::vector<uint8_t> &e) {
    uint32_t link = 0; // the most DisplayPort carries
    if (port.dp) {
        windfall::DpSink sink;
        if (!windfall::dp_read_sink(aux_channel(g, port), sink)) return printf("No answer on the AUX channel\n"), false;
        if (!sink.monitor) return false; // only an adapter
        link = windfall::dp_capacity(sink.rate, sink.lanes);
        if (sink.adapterClock) link = std::min(link, sink.adapterClock);
    }
    e.assign(128, 0);
    if (!read_edid(g, port, 0, e.data())) return port.dp && printf("No EDID on the AUX channel\n"), false;
    if (e[126]) {
        e.resize(256);
        if (!read_edid(g, port, 1, e.data() + 128)) e.resize(128);
    }
    if (!windfall::read_monitor(e.data(), e.size(), m, link)) return printf("The EDID is damaged\n"), false;
    if (port.adapter()) { // detect_dp: the adapter's own limit, 165 MHz for the kind that doesn't say
        uint8_t id[32] = {};
        const uint8_t from = 0;
        uint32_t most = 165000;
        if (ddc_transfer(g, port, 0x40, &from, 1, id, sizeof id) && (id[16] & 0xf0) == 0xa0 && id[29]) most = id[29] * 2500u;
        printf("The adapter takes up to %u MHz\n", most / 1000);
        m.maxClock = std::min(m.maxClock, most);
        std::erase_if(m.modes, [&](const windfall::Mode &a) { return a.clock > most; });
    }
    return true;
}

#if DCN20
// The command is one of the VBIOS's own tables here, with the same parameters: by dmub_cmd_vbios_type, their numbers in
// atom_master_list_of_command_functions_v2_1 and the revisions this code knows (command_table2.c).
bool dmub_command(const Gpu &g, const char *what, uint32_t, uint32_t sub, const void *payload, uint32_t bytes) {
    constexpr int kTables[] = {4, 76, 12, 13}; // digxencodercontrol, dig1transmittercontrol, setpixelclock, enabledisppowergating
    uint32_t params[32] = {}; // some tables use what follows for themselves
    memcpy(params, payload, bytes);
    const bool ok = g.vbios && g.vbios->command && g.vbios->command(kTables[sub], params, 32);
    printf("  %-24s %s\n", what, ok ? "done" : "FAILED");
    return ok;
}
bool init_display(const Gpu &g, bool never);
bool start_dmub(Gpu &g, const char *, const Gfx10Vbios &vbios) {
    g.vbios = &vbios;
    return init_display(g, false);
}
#else
// The firmware's memory, in the part of VRAM this code keeps for itself: 64 KiB per window.
constexpr uint64_t kDmub = 208 * kMiB, kDmubWindow = 0x10000, kDmubRom = kDmub + 5 * kDmubWindow; // the ROM takes 128 KiB
constexpr uint32_t kInboxBytes = 0x2000, kInboxCmd = 64;
constexpr uint32_t kDmubCw3 = 0x63000000, kDmubCw4 = 0x64000000, kDmubCw5 = 0x65000000, kDmubCw6 = 0x66000000;

// Navi 48's firmware wants 0x10040 bytes of trace and 0x19f40 of state (dmub_fw_meta_info), and stops without them
constexpr uint64_t kDmubState = kDmub + (DCN41 ? 8 : 3) * kDmubWindow;
constexpr uint32_t kDmubTraceBytes = DCN41 ? 0x10040 : 0x10000, kDmubStateBytes = DCN41 ? 0x20000 : 0x10000;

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

bool init_display(const Gpu &g, bool never);
// Loads the firmware through the PSP and starts it (dm_dmub_hw_init, dmub_srv_hw_init).
bool start_dmub(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios) {
    if (dmub_runs(g)) return true;
    const bool cold = !(g.rd(REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)) >> 12 & 1); // the firmware itself switches the timer on
    std::vector<uint8_t> file;
    if (!load_file(std::string(fwDir) + (DCN41 ? "/dcn_4_0_1_dmcub.bin" : DCN32 ? (NAVI33 ? "/dcn_3_2_1_dmcub.bin" : "/dcn_3_2_0_dmcub.bin") : "/navy_flounder_dmcub.bin"), file)) return false;
    const Bytes b{file};
    const uint32_t at = b.u32(24), code = b.u32(32), bss = b.u32(36); // dmcub_firmware_header_v1_0
    Image image;
    if (!cut(file, "display controller", GFX_FW_TYPE_DMUB, at, code, image)) return false;
    if (image.data.size() > kMiB || bss > kDmubWindow || (bss && at + code + bss > file.size()) ||
        vbios.romBytes > kMiB || !vbios.rom)
        return printf("The display firmware has an unknown layout\n"), false;
    if (!g.psp_runs()) return printf("The PSP does not run: run gfx-init first\n"), false;
    const uint32_t cntl = REG(DMU, DMCUB_CNTL), gpint = REG(DMU, DMCUB_GPINT_DATAIN1), soft = REG(DMU, MMHUBBUB_SOFT_RESET);
    printf("Display firmware 0x%08x; before: CNTL 0x%08x, SCRATCH0 0x%08x\n", b.u32(16), g.rd(cntl),
           g.rd(REG(DMU, DMCUB_SCRATCH0)));
#if DCN32
    const uint32_t reset = REG(DMU, DMCUB_CNTL2), inReset = 1; // DMCUB_SOFT_RESET
    const bool runs = !(g.rd(reset) & inReset) && g.rd(cntl) & 1u << 16;
#else
    const uint32_t reset = cntl, inReset = 1u << 17;
    const bool runs = !(g.rd(reset) & inReset);
#endif
    // dmub_dcn20_reset, dmub_dcn32_reset: ask what runs to stop, then hold it in reset
    if (runs) {
        g.wr(gpint, 1u << 28 | 2u << 16); // DMUB_GPINT__STOP_FW
        wait_for([&] { return g.rd(REG(DMU, DMCUB_SCRATCH7)) == 0xdeaddead; }, 50); // DMUB_GPINT__STOP_FW_RESPONSE
        g.wr(gpint, 0);
    }
    if (!DCN41) { // dmub_dcn401_reset leaves these alone: the PSP sets up windows 0 and 1 while it loads
        g.wr(reset, g.rd(reset) | inReset);
        g.wr(cntl, g.rd(cntl) & ~(1u << 16)); // ENABLE
        g.wr(soft, g.rd(soft) | 1u << 8);     // DMUIF_SOFT_RESET
    }
    for (const uint32_t r : {REG(DMU, DMCUB_INBOX1_RPTR), REG(DMU, DMCUB_INBOX1_WPTR), REG(DMU, DMCUB_OUTBOX1_RPTR),
                             REG(DMU, DMCUB_OUTBOX1_WPTR), REG(DMU, DMCUB_SCRATCH0)})
        g.wr(r, 0);
#if DCN32
    g.wr(REG(DMU, DMCUB_OUTBOX0_RPTR), 0);
    g.wr(REG(DMU, DMCUB_OUTBOX0_WPTR), 0);
#endif
    {
        const CardLock lock;
        g.pspFence = g.fresh(kPspFence); // an earlier process counted it up
        if (!DCN41 && !load_ip_firmware(g, image, kPspBuf)) return false; // Navi 48 has had it since its start
    }

    // dmub_dcn30_setup_windows; the PSP set up windows 0 and 1 (code and stack) itself
    g.fill(kDmub, 5 * kDmubWindow, 0);
    g.fill(kDmubState, kDmubStateBytes, 0);
    g.copy(kDmubRom, vbios.rom, vbios.romBytes);
    if (bss && !DCN32) g.copy(kDmub + 4 * kDmubWindow, file.data() + at + code, bss);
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
    if (!DCN32) WINDOW(2, kDmub + 4 * kDmubWindow, 0x60000000 + code - 0x200, bss); // PSP_HEADER_BYTES and PSP_FOOTER_BYTES
    WINDOW(3, kDmubRom, kDmubCw3, vbios.romBytes);
    WINDOW(4, kDmub + kDmubWindow, kDmubCw4, 2 * kInboxBytes);
    WINDOW(5, kDmub + 2 * kDmubWindow, kDmubCw5, kDmubTraceBytes);
    WINDOW(6, kDmubState, kDmubCw6, kDmubStateBytes);
#undef WINDOW
#if DCN41 // the state it shares with the driver, 0x600 bytes
    const uint64_t shared = g.mc(kDmub + 4 * kDmubWindow);
    g.wr(REG(DMU, DMCUB_REGION6_OFFSET), uint32_t(shared));
    g.wr(REG(DMU, DMCUB_REGION6_OFFSET_HIGH), uint32_t(shared >> 32));
    g.wr(REG(DMU, DMCUB_REGION6_TOP_ADDRESS), 1u << 31 | 0x5ff);
#endif
    const uint64_t trace = g.mc(kDmub + 2 * kDmubWindow);
    g.wr(REG(DMU, DMCUB_REGION5_OFFSET), uint32_t(trace));
    g.wr(REG(DMU, DMCUB_REGION5_OFFSET_HIGH), uint32_t(trace >> 32));
    g.wr(REG(DMU, DMCUB_REGION5_TOP_ADDRESS), 1u << 31 | (kDmubTraceBytes - 1));
    g.wr(REG(DMU, DMCUB_OUTBOX0_BASE_ADDRESS), 0xa0000010); // DMUB_REGION5_BASE + TRACE_BUFFER_ENTRY_OFFSET
    g.wr(REG(DMU, DMCUB_OUTBOX0_SIZE), kDmubTraceBytes - 0x10);
    g.wr(REG(DMU, DMCUB_INBOX1_BASE_ADDRESS), kDmubCw4);
    g.wr(REG(DMU, DMCUB_INBOX1_SIZE), kInboxBytes);
    g.wr(REG(DMU, DMCUB_OUTBOX1_BASE_ADDRESS), kDmubCw4 + kInboxBytes);
    g.wr(REG(DMU, DMCUB_OUTBOX1_SIZE), kInboxBytes);
    g.wr(REG(DMU, DMCUB_SCRATCH14), 0); // no boot options
    g.wr(soft, g.rd(soft) & ~(1u << 8));
    g.wr(REG(DMU, DMCUB_SCRATCH15), 0);
    g.wr(cntl, g.rd(cntl) | 1u << 16 | 1u << 19); // ENABLE, TRACEPORT_EN
    g.wr(reset, g.rd(reset) & ~inReset);
    const bool ok = wait_reg(g, REG(DMU, DMCUB_SCRATCH0), 3, 3, 100); // dal_fw, mailbox_rdy
    printf("The display firmware %s (SCRATCH0 0x%08x)\n", ok ? "runs" : "DOES NOT START", g.rd(REG(DMU, DMCUB_SCRATCH0)));
#if DCN41
    if (!ok) {
        printf("  CNTL 0x%08x CNTL2 0x%08x SEC_CNTL 0x%08x SOFT_RESET 0x%08x\n", g.rd(cntl), g.rd(reset),
               g.rd(REG(DMU, DMCUB_SEC_CNTL)), g.rd(soft));
        printf("  it reports version 0x%08x and wrote %u bytes of trace; bad address 0x%08x\n", g.rd(REG(DMU, DMCUB_SCRATCH1)),
               g.rd(REG(DMU, DMCUB_OUTBOX0_WPTR)), g.rd(REG(DMU, DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR)));
    }
#endif
    return ok && (!cold || init_display(g, true));
}
#endif // DCN20

constexpr uint32_t kDmubVbios = 128; // DMUB_CMD__VBIOS; its sub types are dmub_cmd_vbios_type
// ATOM_ENCODER_MODE_DVI, as UEFI drives HDMI monitors at 1920x1080 (no audio, no info frames), and _HDMI, which faster
// links need
constexpr uint32_t kDvi = 2, kHdmi = 3;
constexpr uint32_t kDviMax = 165000, kUnscrambledMax = 340000; // kHz
constexpr uint32_t encoder_mode(uint32_t khz) { return DCN32 || DCN20 || khz > kDviMax ? kHdmi : kDvi; }
constexpr uint32_t kDp = 0; // ATOM_ENCODER_MODE_DP

bool set_pixel_clock(const Gpu &g, const Port &port, uint32_t khz) { // set_pixel_clock_v7
    uint8_t p[16] = {};
    const uint32_t clk = khz * 10;
    memcpy(p, &clk, 4);
    p[4] = uint8_t(20 + port.phy); // ATOM_COMBOPHY_PLL0
    p[5] = port.encoder, p[6] = uint8_t(encoder_mode(khz)), p[8] = uint8_t(port.pipe); // crtc_id
    return dmub_command(g, "pixel clock", kDmubVbios, 2, p, sizeof p); // no deep color
}
// The front end that sends to a link: the one with the pipe's number, but on DCN 4.0.1 the one with the link's, as in Linux.
// There HDMI on link D was noise or nothing with the first one (navi48-13, -14).
constexpr uint32_t front_of(const Port &port) { return DCN41 ? port.phy : port.pipe; }
#define FRONT(block, name) DCN_REG(block, name, front_of(port))

bool set_up_encoder(const Gpu &g, const Port &port, uint32_t khz) { // encoder_control_digx_v1_5
    uint8_t p[12] = {uint8_t(front_of(port)), 0x0f, uint8_t(encoder_mode(khz)), 4}; // ATOM_ENCODER_CMD_STREAM_SETUP, 4 lanes
    const uint32_t clk = khz / 10;
    memcpy(p + 4, &clk, 4);
    p[8] = 2; // PANEL_8BIT_PER_COLOR
    return dmub_command(g, "encoder", kDmubVbios, 0, p, sizeof p);
}
bool transmitter(const Gpu &g, const Port &port, bool on, uint32_t khz) { // transmitter_control_v1_6
    uint8_t p[60] = {uint8_t(port.phy), on, uint8_t(encoder_mode(khz)), 4};
    const uint32_t clk = khz / 10;
    memcpy(p + 4, &clk, 4);
    p[8] = uint8_t(port.hpd + 1), p[9] = DCN32 ? 0 : uint8_t(1u << front_of(port)); // the front end; from DCN 3.2 on the driver connects it (connect_link)
    return dmub_command(g, on ? "transmitter on" : "transmitter off", kDmubVbios, 1, p, sizeof p);
}
// The same for DisplayPort: 0 off, 1 on, 11 with the drive for each lane (ATOM_TRANSMITTER_ACTION_SETUP_VSEMPH).
bool dp_transmitter(const Gpu &g, const Port &port, uint8_t action, uint8_t drive, uint8_t rate, uint8_t lanes) {
    uint8_t p[60] = {uint8_t(port.phy), action, action == 11 ? drive : uint8_t(kDp), lanes};
    const uint32_t clk = rate * 2700u; // the symbol clock, in 10 kHz
    memcpy(p + 4, &clk, 4);
    p[8] = uint8_t(port.hpd + 1), p[9] = DCN32 ? 0 : uint8_t(1u << front_of(port));
    if (DCN41) { // transmitter_control_v1_7: 0 would name the first of the encoders for DisplayPort 2's faster links
        p[10] = action == 1 ? 0 : port.connector;
        p[11] = 0xf4; // what Linux sends for none of them: 0 - ENGINE_ID_HPO_DP_0
    }
    return dmub_command(g, action == 11 ? "link drive" : action ? "link on" : "link off", kDmubVbios, 1, p, sizeof p);
}

// Any mode on one pipe, as a linear 32-bit surface shown 1:1. The values without a formula are UEFI's on a RX 6700 XT at
// 1920x1080. What stays at its default (the same on an unused pipe, or after reset_pipe) is left out. Linux's order:
// dcn20_enable_stream_timing, then the pipe.
constexpr uint32_t kMaxPixels = 4096 * 2304, kSurfaceBytes = 32 * kMiB; // the scanout buffers are this far apart
constexpr uint32_t pitch_value(uint32_t pixels) { return pixels - DCN32; } // as UEFI and Linux write it on each card
uint32_t pitch_pixels(const windfall::Mode &m) { return (uint32_t(m.hdisplay) + 63) & ~63u; } // 256 bytes
#if DCN32
// Everything but the timing is Linux's for 1920x1080 on a W7700, with its formulas where the mode matters: dcn32_hubp.c,
// dcn32_mpc.c, dcn32_optc.c. The scaler is out of the way until set_frame needs it.
constexpr uint32_t kUpdateWidth = 247, kReady = 328; // in pixels at 148.5 MHz
#else
constexpr uint32_t kUpdateWidth = 320, kReady = 300;
#endif
struct PipeValue { uint32_t reg, value; };
#if !DCN32
// A change of the memory clock takes up to 404 us and the first request after it 6 (dcn30_fpu.c, dcn3_0_soc); UEFI's
// value for the blank adds 3. At its highest clock the memory still pauses, 5 us and those 6, and the SMU stops for good
// if the display never allows that (its "dummy p-state"; seen at 720p120). All in microseconds.
constexpr uint32_t kWatermark = DCN20 ? 1 : 0x10001; // from DCN 3.0 on the upper half has one too
constexpr uint32_t kMemoryChange = 410, kMemoryPause = 20, kUrgent = 8;
void set_change_watermark(const Gpu &g, uint32_t us) { // the same in all four sets
    const uint32_t div = std::max(g.rd(REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)) & 0xf, 1u), v = us * 100 / div * kWatermark;
    for (const uint32_t r : {REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_A), REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_B),
                             REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_C), REG(DMU, DCHUBBUB_ARB_ALLOW_DRAM_CLK_CHANGE_WATERMARK_D)})
        g.wr(r, v);
}
#endif
constexpr uint32_t kBlankSlack = 413;
constexpr uint32_t kOwnLock = 1u << 25; // OTG_MASTER_UPDATE_LOCK_SEL: a pipe that selects another's lock never takes its own
#define P0(name, value) {REG(DMU, name), value} // of all pipes
#define P(block, name, value) {DCN_REG(block, name, pipe), value} // of this one
#if DCN32
// The buffer between the memory and the pipes, in 64 KiB, but for the compressed part; pipes that run have equal shares
constexpr uint32_t kBuffer = DCN41 ? 0x14 : 0x12;
uint32_t buffer_share(uint32_t pipes) { return kBuffer / uint32_t(std::max(std::popcount(pipes), 1)); }
#endif
void write_pipe(const Gpu &g, uint32_t pipe, const windfall::Mode &m, [[maybe_unused]] uint32_t others) {
    const uint32_t w = m.hdisplay, h = m.vdisplay, size = h << 16 | w;
    // The engine counts from the start of the sync pulses
    const uint32_t hStart = m.htotal - (m.hsync_start - w), hEnd = hStart - w, hBlank = hEnd << 16 | hStart;
    const uint32_t vStart = m.vtotal - (m.vsync_start - h), vEnd = vStart - h, vBlank = vEnd << 16 | vStart;
    // The next frame's fetch starts 193 us before its first line, UEFI's 13 lines, and is 44 us shorter
    const double lineUs = m.htotal * 1000.0 / m.clock;
    const uint32_t fetch = std::min<uint32_t>(uint32_t(std::ceil(192.5 / lineUs)), m.vtotal - h - 1);
    const uint32_t prefetch = std::min<uint32_t>(fetch - std::min<uint32_t>(uint32_t(std::ceil(44 / lineUs)), fetch - 1), 63);
    const uint32_t startup = m.vtotal - h - 1; // the whole blank; the memory clock may change until the fetch starts
    const uint32_t offset = (m.htotal + 2u) / 4, width = std::min<uint32_t>(uint32_t(uint64_t(kUpdateWidth) * m.clock / 148500), 1023);
    const uint32_t ready = uint32_t(uint64_t(kReady) * m.clock / 148500);
    // display_rq_dlg_calc_30.c, in cycles of the hub's timer: the 100 MHz crystal over REFDIV
    const uint32_t div = std::max(g.rd(REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)) & 0xf, 1u);
    const double ref = 100000.0 / div / m.clock;
    const uint32_t behindScaler = uint32_t((DCN41 ? 217 : DCN32 ? 220 : 214) * ref); // the pipe's delay in pixels at a display clock like the mode's
    [[maybe_unused]] const uint32_t vblankTtu = uint32_t(std::min<double>(kBlankSlack, (startup - prefetch - 1) * lineUs) * 100 / div);
    const uint32_t lines = std::min<uint32_t>(8, 2744 / ((w + 5) / 6)); // the line buffer holds this many
#if DCN32
    const uint32_t delivery = uint32_t(w * ref); // a line's worth of hub clocks, in requests of 64 pixels
    const PipeValue values[] = {
        P(HUBP, HUBP_CLK_CNTL, 1), P(HUBP, HUBPREQ_DEBUG, 1u << 26), P(DPP_TOP, DPP_CONTROL, 0x70000010),
        P(OPP_PIPE, OPP_PIPE_CONTROL, 1), P(DCHUBBUB_DET, CTRL, buffer_share(others | 1u << pipe)),
        P0(DCHUBBUB_COMPBUF_CTRL, DCN41 ? 1 : 2), P0(DCHUBBUB_ARB_DRAM_STATE_CNTL, DCN41 ? 0x20001002 : 0x1002), // the memory may not go to sleep
        P0(DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A, DCN41 ? 0x348 : 0x32c),
        P0(DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_A, DCN41 ? 0x348 : 0x3f4),
        P0(DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_A, DCN41 ? 0x348 : 0x18f), P0(DCHUBBUB_ARB_FRAC_URG_BW_NOM_A, 0xa9),
#if DCN41
        P0(DCHUBBUB_ARB_REFCYC_PER_META_TRIP_A, 0x348), P0(DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_A, 0x348),
        P0(DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A, 0x7c6), // 40 us; the buffer lasts for more than 500 at 4K
        P(HUBP, HUBPREQ_DEBUG_DB, 1u << 8), P(HUBP, DCHUBP_MCACHEID_CONFIG, 0xffffffff), // no metadata cache
        P(HUBP, DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE, 0xffffffff),
#endif
        // Timing: borders none, sync at the start of the line and of the frame
        P(ODM, OPTC_DATA_SOURCE_SELECT, 0xfff00000 | pipe << 16), P(ODM, OPTC_DATA_FORMAT_CONTROL, 0), P(ODM, OPTC_MEMORY_CONFIG, 0),
        P(ODM, OPTC_INPUT_GLOBAL_CONTROL, 1u << 12), // OPTC_UNDERFLOW_CLEAR
        P(OTG, OTG_H_TOTAL, m.htotal - 1u), P(OTG, OTG_H_BLANK_START_END, hBlank),
        P(OTG, OTG_H_SYNC_A, uint32_t(m.hsync_end - m.hsync_start) << 16), P(OTG, OTG_H_SYNC_A_CNTL, m.nhsync),
        P(OTG, OTG_H_TIMING_CNTL, 0), P(OTG, OTG_V_TOTAL, m.vtotal - 1u), P(OTG, OTG_V_BLANK_START_END, vBlank),
        P(OTG, OTG_V_SYNC_A, uint32_t(m.vsync_end - m.vsync_start) << 16), P(OTG, OTG_V_SYNC_A_CNTL, m.nvsync),
        P(OTG, OTG_VSTARTUP_PARAM, startup), P(OTG, OTG_VUPDATE_PARAM, width << 16 | offset),
        P(OTG, OTG_VREADY_PARAM, ready), P(OTG, OTG_GLOBAL_CONTROL2, kOwnLock * pipe), P(OTG, OTG_STATIC_SCREEN_CONTROL, 0x20000),
        P(VTG, CONTROL, 1u << 31 | vStart << 16 | (startup > vEnd + 1 ? startup - vEnd - 1 : 0)), // ENABLE, VCOUNT_INIT, FP2
        // Formatter, blender: this pipe alone, no dithering
        P(FMT, FMT_BIT_DEPTH_CONTROL, 0x600000), P(FMT, FMT_CONTROL, 1u << 24), P(FMT, FMT_CLAMP_CNTL, 1),
        P(FMT, FMT_DYNAMIC_EXP_CNTL, 0x11), P(FMT, FMT_422_CONTROL, 0), P(DPG, DPG_CONTROL, 0),
        P(DPG, DPG_DIMENSIONS, w << 16 | h), P(MPCC, MPCC_TOP_SEL, pipe), P(MPCC, MPCC_BOT_SEL, 0xf), P(MPCC, MPCC_OPP_ID, pipe),
        P(MPCC, MPCC_CONTROL, 0xffff0422), P(MPCC, MPCC_UPDATE_LOCK_SEL, 0), P(MPC_OUT, MUX, 0x100 | pipe),
        P(MPCC, MPCC_TOP_GAIN, 0x1f000), P(MPCC, MPCC_BOT_GAIN_INSIDE, 0x1f000), P(MPCC, MPCC_BOT_GAIN_OUTSIDE, 0x1f000),
        P(MPCC, MPCC_MOVABLE_CM_LOCATION_CONTROL, 0), P(MPCC_MCM, MPCC_MCM_3DLUT_MODE, 0),
        P(MPCC_MCM, MPCC_MCM_SHAPER_CONTROL, 0), P(MPCC_MCM, MPCC_MCM_1DLUT_CONTROL, 0),
        P(MPCC_OGAM, MPCC_OGAM_CONTROL, 0), P(MPCC_OGAM, MPCC_GAMUT_REMAP_MODE, 0), P(MPC_OUT, CSC_MODE, 0),
        // Pixels: 32 bits, colors untouched, not scaled
        P(CNVC_CFG, CNVC_SURFACE_PIXEL_FORMAT, 8), P(CNVC_CFG, FORMAT_CONTROL, 0x24000101), P(CNVC_CFG, PRE_DEGAM, 0),
        P(CM, CM_CONTROL, 0), P(CM, CM_POST_CSC_CONTROL, 0), P(CM, CM_GAMCOR_CONTROL, 0),
#if DCN41
        P(MPCC_MCM, MPCC_MCM_FIRST_GAMUT_REMAP_MODE, 0), P(MPCC_MCM, MPCC_MCM_SECOND_GAMUT_REMAP_MODE, 0),
#else
        P(CM, CM_GAMUT_REMAP_CONTROL, 0),
#endif
       
        P(CM, CM_HDR_MULT_COEF, 0x1f000), P(DSCL, DSCL_AUTOCAL, 0), P(DSCL, DSCL_CONTROL, 0), P(DSCL, SCL_MODE, 0),
        P(DSCL, LB_DATA_FORMAT, 0), P(DSCL, LB_MEMORY_CTRL, lines << 24 | lines << 16 | (DCN41 ? 0x3f00 : 0x1f00)), P(DSCL, OTG_H_BLANK, hBlank),
        P(DSCL, OTG_V_BLANK, vBlank), P(DSCL, RECOUT_START, 0), P(DSCL, RECOUT_SIZE, size), P(DSCL, MPC_SIZE, size),
        // Surface: linear, not in the last level cache, which would not see what the CPU writes
        P(HUBP, DCSURF_SURFACE_CONFIG, 8), P(HUBP, DCSURF_TILING_CONFIG, 0x80), P(HUBP, DCHUBP_MALL_CONFIG, 0),
        P(HUBP, DCSURF_PRI_VIEWPORT_START, 0), P(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, size),
        P(HUBP, DCSURF_SEC_VIEWPORT_DIMENSION, size), P(HUBP, DCHUBP_REQ_SIZE_CONFIG, DCN41 ? 0x1b00 : 0x33d1b40),
        P(HUBP, DCHUBP_REQ_SIZE_CONFIG_C, DCN41 ? 0x1b00 : 0x3d1b01), P(HUBPREQ, DCSURF_SURFACE_PITCH, pitch_value(pitch_pixels(m))),
        P(HUBPREQ, DCSURF_SURFACE_CONTROL, 0), P(HUBPREQ, VMID_SETTINGS_0, 0), P(HUBPREQ, DCN_EXPANSION_MODE, 0x56),
        P(HUBPRET, HUBPRET_CONTROL, 0xe40000),
        P(HUBPREQ, PREFETCH_SETTINGS, prefetch << 26 | 1u << 19), P(HUBPREQ, PREFETCH_SETTINGS_C, 1u << 19), // 1 line a line
        P(HUBPREQ, VBLANK_PARAMETERS_0, DCN41 ? 0xf04 : 0x201), P(HUBPREQ, VBLANK_PARAMETERS_1, 0), P(HUBPREQ, VBLANK_PARAMETERS_3, 0),
        // When it asks for memory, and how urgently
        P(HUBPREQ, DCN_TTU_QOS_WM, std::min<uint32_t>(uint32_t(4 * m.htotal * ref), 0x3fff) << 16),
        P(HUBPREQ, DCN_GLOBAL_TTU_CNTL, 0xe0000000 | std::min<uint32_t>(uint32_t((startup - 4.75) * m.htotal * ref), DCN41 ? 0xe81 : 0xffff)),
        P(HUBPREQ, DCN_SURF0_TTU_CNTL0, 0x08000000 | std::min<uint32_t>(uint32_t(64 * ref * 1024), 0x7fffff)),
        P(HUBPREQ, DCN_SURF0_TTU_CNTL1, std::min<uint32_t>(uint32_t(64 * ref * 1024), 0x7fffff)),
        P(HUBPREQ, DCN_SURF1_TTU_CNTL0, 0x08000000), P(HUBPREQ, DCN_CUR0_TTU_CNTL0, 0x08000000),
        P(HUBPREQ, DCN_DMDATA_VM_CNTL, 0x80000000),
        P(HUBPREQ, BLANK_OFFSET_0, vEnd << 16 | uint32_t(hEnd * ref)), P(HUBPREQ, BLANK_OFFSET_1, (vStart + 1) * 4),
        P(HUBPREQ, DST_DIMENSIONS, uint32_t(ref * m.htotal * 256)), P(HUBPREQ, DST_AFTER_SCALER, behindScaler),
        P(HUBPREQ, NOM_PARAMETERS_0, 0x200), P(HUBPREQ, NOM_PARAMETERS_1, 0), P(HUBPREQ, NOM_PARAMETERS_4, 0x80),
        P(HUBPREQ, NOM_PARAMETERS_5, 0), P(HUBPREQ, PER_LINE_DELIVERY_PRE, delivery), P(HUBPREQ, PER_LINE_DELIVERY, delivery),
        P(HUBPREQ, REF_FREQ_TO_PIX_FREQ, uint32_t(ref * (1u << 19))), P(HUBPREQ, CURSOR_SETTINGS, 0),
    };
#else
    set_change_watermark(g, kMemoryPause); // until allow_memory_changes
    const uint32_t urgent = kUrgent * 100 / div * kWatermark; // when requests become urgent, in all four sets
    const uint32_t state = REG(DMU, DCHUBBUB_ARB_DRAM_STATE_CNTL), requests = REG(DMU, DCHUBBUB_ARB_DF_REQ_OUTSTAND);
    const PipeValue values[] = {
        P0(DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A, urgent), P0(DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_B, urgent),
        P0(DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_C, urgent), P0(DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_D, urgent),
        {state, (g.rd(state) & ~0x33u) | 2},             // no self-refresh; clock changes as the watermarks say
        {requests, g.rd(requests) | 0x1ffu << (DCN20 ? 16 : 12)},       // no limit on requests (hubbub3_program_watermarks)
        P0(DCHUBBUB_ARB_SAT_LEVEL, 60 * 100 / div),
        P(HUBP, HUBP_CLK_CNTL, 0x00f11111), P(DPP_TOP, DPP_CONTROL, 0x70000010), P(OPP_PIPE, OPP_PIPE_CONTROL, 1),
        // Timing: borders none, sync at the start of the line and of the frame
        P(ODM, OPTC_INPUT_GLOBAL_CONTROL, 1u << 12), // OPTC_UNDERFLOW_CLEAR
        P(OTG, OTG_H_TOTAL, m.htotal - 1u), P(OTG, OTG_H_BLANK_START_END, hBlank),
        P(OTG, OTG_H_SYNC_A, uint32_t(m.hsync_end - m.hsync_start) << 16), P(OTG, OTG_H_SYNC_A_CNTL, m.nhsync),
        P(OTG, OTG_V_TOTAL, m.vtotal - 1u), P(OTG, OTG_V_BLANK_START_END, vBlank),
        P(OTG, OTG_V_SYNC_A, uint32_t(m.vsync_end - m.vsync_start) << 16), P(OTG, OTG_V_SYNC_A_CNTL, m.nvsync),
        P(OTG, OTG_VSTARTUP_PARAM, startup), P(OTG, OTG_VUPDATE_PARAM, width << 16 | offset),
        P(OTG, OTG_VREADY_PARAM, ready), P(OTG, OTG_GLOBAL_CONTROL2, DCN20 ? 0 : kOwnLock * pipe),
#if DCN20
        P(OTG, OTG_GLOBAL_CONTROL0, kOwnLock * pipe),
#endif
        P(OTG, OTG_STATIC_SCREEN_CONTROL, 0x02010000), P(OTG, OTG_DRR_CONTROL, uint32_t(m.vtotal) << 16),
        P(VTG, CONTROL, 1u << 31 | vStart << 16 | (startup > vEnd + 1 ? startup - vEnd - 1 : 0)), // ENABLE, VCOUNT_INIT, FP2
        // Formatter, blender: this pipe alone, no dithering
        P(FMT, FMT_BIT_DEPTH_CONTROL, 0), P(DPG, DPG_CONTROL, 0x30), P(DPG, DPG_DIMENSIONS, w << 16 | h),
        P(MPCC, MPCC_TOP_SEL, pipe), P(MPCC, MPCC_BOT_SEL, pipe || DCN20 ? 0xfu : 0), P(MPCC, MPCC_OPP_ID, pipe), P(MPC_OUT, MUX, (DCN20 ? 0 : 0x4000) | pipe),
#if DCN20 // nothing has set these up before: Linux's values (mpc1_insert_plane)
        P(MPCC, MPCC_CONTROL, 0xffff0422), P(MPCC, MPCC_TOP_GAIN, 0x1f000), P(MPCC, MPCC_BOT_GAIN_INSIDE, 0x1f000),
        P(MPCC, MPCC_BOT_GAIN_OUTSIDE, 0x1f000), P(MPCC_OGAM, MPCC_OGAM_MODE, 0), P(MPC_OUT, CSC_MODE, 0),
        P(DSCL, SCL_BLACK_OFFSET, 0), P(HUBP, HUBPREQ_DEBUG_DB, 1u << 8),
#else
        P(DSCL, SCL_BLACK_COLOR, 0),
#endif
        // Scaler: 1:1
        P(DSCL, SCL_MODE, 1), P(DSCL, DSCL_CONTROL, 1), P(DSCL, DSCL_2TAP_CONTROL, 0x01110111),
        P(DSCL, SCL_HORZ_FILTER_SCALE_RATIO, 1u << 24), P(DSCL, SCL_VERT_FILTER_SCALE_RATIO, 1u << 24),
        P(DSCL, DSCL_AUTOCAL, 0x100), P(DSCL, OTG_H_BLANK, hBlank),
        P(DSCL, OTG_V_BLANK, vBlank), P(DSCL, RECOUT_SIZE, size), P(DSCL, MPC_SIZE, size),
        P(DSCL, LB_MEMORY_CTRL, lines << 24 | lines << 16 | 0x3f00), P(CM, CM_CONTROL, 1), // CM_BYPASS
        // Surface: linear, 32 bits
        P(HUBP, DCSURF_SURFACE_CONFIG, 8), P(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, size),
        P(HUBP, DCSURF_SEC_VIEWPORT_DIMENSION, size), P(HUBP, DCHUBP_REQ_SIZE_CONFIG, 0x055d0300),
        P(HUBPREQ, DCSURF_SURFACE_PITCH, pitch_pixels(m)), P(HUBPREQ, DCN_SURF0_TTU_CNTL0, 0x08000000),
        P(HUBPREQ, PREFETCH_SETTINGS, prefetch << 26 | 1u << 19), P(HUBPREQ, PREFETCH_SETTINGS_C, 1u << 19), // 1 line a line
        P(HUBPREQ, VBLANK_PARAMETERS_0, 0x301),
        // When it asks for memory, and how urgently
        P(HUBPREQ, DCN_TTU_QOS_WM, std::min<uint32_t>(uint32_t(4 * m.htotal * ref), 0x3fff) << 16),
        P(HUBPREQ, DCN_GLOBAL_TTU_CNTL, 0xe0000000 | vblankTtu),
        P(HUBPREQ, BLANK_OFFSET_0, vEnd << 16 | uint32_t(hEnd * ref)), P(HUBPREQ, BLANK_OFFSET_1, vStart * 4),
        P(HUBPREQ, DST_DIMENSIONS, uint32_t(ref * m.htotal * 256)), P(HUBPREQ, DST_AFTER_SCALER, behindScaler),
        P(HUBPREQ, VBLANK_PARAMETERS_1, 0x1a4), P(HUBPREQ, VBLANK_PARAMETERS_3, 0x1a4),
        P(HUBPREQ, NOM_PARAMETERS_0, 0x200), P(HUBPREQ, NOM_PARAMETERS_1, 0xd249), P(HUBPREQ, NOM_PARAMETERS_4, 0x20),
        P(HUBPREQ, NOM_PARAMETERS_5, 0xd24), P(HUBPREQ, REF_FREQ_TO_PIX_FREQ, uint32_t(ref * (1u << 19))),
        P(HUBPREQ, CURSOR_SETTINGS, 0x300), P(HUBPRET, HUBPRET_MEM_PWR_CTRL, 0x00100020),
        P(CURSOR0_, CURSOR_MEM_PWR_CTRL, 0x20),
    };
#endif
    for (const PipeValue &v : values) g.wr(v.reg, v.value);
#if DCN20 // one input: OPTC_SEG0_SRC_SEL, and none for OPTC_SEG1_SRC_SEL
    g.wr(DCN_REG(ODM, OPTC_DATA_SOURCE_SELECT, pipe), 0xf000 | pipe << 8);
#elif !DCN32
    if (pipe) g.wr(DCN_REG(ODM, OPTC_DATA_SOURCE_SELECT, pipe), 0xfff000 | pipe << 8); // the first one's is right already
#endif
    const uint32_t hub = DCN_REG(HUBP, DCHUBP_CNTL, pipe);
    const bool late = startup - double(ready + width + offset) / m.htotal <= vEnd; // VREADY_AT_OR_AFTER_VSYNC
    // HUBP_VTG_SEL: the timing that its fetches follow. Left at pipe 0's, a second monitor ran dry on a W5500
    g.wr(hub, (g.rd(hub) & ~0x1f0u) | uint32_t(late) << 8 | pipe << 4);
}
#undef P0
#undef P

// Switches the pipe's hub and scaler off and on again, which resets their registers (dcn20_hubp_pg_control).
bool reset_pipe(const Gpu &g, uint32_t pipe) {
    const uint32_t request = REG(DMU, DC_IP_REQUEST_CNTL), before = g.rd(request);
    g.wr(request, 1); // IP_REQUEST_EN
    bool ok = true;
    for (const uint32_t gate : {1u << 8, 0u}) // DOMAIN_POWER_GATE
        for (const uint32_t domain : {
#if !DCN32 // where a pipe's scaler has a domain of its own
                 2 * pipe + 1, 2 * pipe}) {
#else
                 pipe}) {
#endif
            const uint32_t at = domain * (OFFSET(DOMAIN1_PG_CONFIG) - OFFSET(DOMAIN0_PG_CONFIG));
            g.wr(REG(DMU, DOMAIN0_PG_CONFIG) + at, gate);
            ok &= wait_reg(g, REG(DMU, DOMAIN0_PG_STATUS) + at, 3u << 30, gate ? 2u << 30 : 0, 10); // DOMAIN_PGFSM_PWR_STATUS
        }
    g.wr(request, before);
    if (!ok) printf("The display pipe does not switch off and on\n");
    return ok;
}

constexpr uint32_t kDisplayPllMHz = DCN32 ? 4300 : DCN20 ? 3850 : 3650, kBootDid = DCN32 ? 89 : 76;
constexpr uint32_t did_quarters(uint32_t did) { return did < 64 ? 8 + (did - 8) : 64 + (did - 64) * 2; }
constexpr uint32_t kDpReference = DCN41 ? 720000 : DCN32 ? 4300000 / 6 : DCN20 ? 700000 : 3650000 / 5; // kHz
#if DCN20
constexpr uint32_t kPllRequest = 0x1720e, kReferenceDivider = 0x17254; // CLK3_CLK_PLL_REQ, CLK3_CLK2_DFS_CNTL
#endif

// What UEFI's display driver does once and nobody has done on a host without UEFI (dcn30_init_hw, dcn32_init_hw,
// dcn401_init_hw, dcn10_init_hw, hubbub3_init_dchub_sys_ctx): the firmware's own first setup, where VRAM is, and the hub's timer.
bool init_display(const Gpu &g, bool never) {
    const uint32_t base = REG(DMU, DCN_VM_FB_LOCATION_BASE), top = REG(DMU, DCN_VM_FB_LOCATION_TOP);
    const uint32_t offset = REG(DMU, DCN_VM_FB_OFFSET), timer = REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL);
    const uint32_t first = uint32_t(g.fbMc >> 24), last = uint32_t((g.fbMc + g.memBytes - 1) >> 24);
    if (!never && g.rd(base) == first && g.rd(timer) >> 12 & 1) return true; // UEFI may end VRAM higher than memBytes does
    printf("The display engine was never set up: VRAM 0x%x to 0x%x + 0x%x, timer 0x%x\n", g.rd(base), g.rd(top),
           g.rd(offset), g.rd(timer));
#if DCN41 // dccg401_init, hubbub401_init_crb. Linux leaves the firmware's own setup out here
    const uint32_t streams = REG(DMU, SYMCLK32_SE_CNTL); // from the reference clock: a link that is off would hang them
    g.wr(streams, g.rd(streams) & ~0xffffu);
    g.wr(REG(DMU, HPO_TOP_HW_CONTROL), g.rd(REG(DMU, HPO_TOP_HW_CONTROL)) | 1u); // HPO_IO_EN
    g.wr(REG(DMU, COMPBUF_RESERVED_SPACE), 256);
#else
    // enable_disp_power_gating_v2_1: ATOM_INIT for all, then ATOM_DISABLE for each pipe
    for (int pipe = -1; pipe < (DCN32 ? 4 : 5); ++pipe) {
        const uint8_t p[20] = {uint8_t(std::max(pipe, 0)), uint8_t(pipe < 0 ? 7 : 0)};
        if (!dmub_command(g, pipe < 0 ? "display engine" : "pipe", kDmubVbios, 3, p, sizeof p)) return false;
    }
#endif
#if DCN20 // dccg2_init, dcn10_disable_vga: the display firmware's part on later cards
    g.wr(REG(DMU, MICROSECOND_TIME_BASE_DIV), 0x120264); // 100 MHz; the I2C block's clock is half of it
    g.wr(REG(DMU, MILLISECOND_TIME_BASE_DIV), 0x1186a0);
    g.wr(REG(DMU, DISPCLK_FREQ_CHANGE_CNTL), 0xe01003c);
    for (const uint32_t r : {REG(DMU, D1VGA_CONTROL), REG(DMU, D2VGA_CONTROL), REG(DMU, D3VGA_CONTROL), REG(DMU, D4VGA_CONTROL),
                             REG(DMU, D5VGA_CONTROL), REG(DMU, D6VGA_CONTROL)})
        g.wr(r, 0);
    // The clocks below are fractions of a PLL that ASIC_Init starts (dcn20_clk_mgr_construct)
    const uint32_t pll = g.rd(kPllRequest), did = g.rd(kReferenceDivider) & 0x7f;
    const uint32_t mhz = (pll & 0x1ff) * 100 + uint32_t(uint64_t(pll >> 16) * 100 >> 16);
    printf("  display PLL %u MHz, DisplayPort reference divider %u%s\n", mhz, did,
           mhz == kDisplayPllMHz && kDisplayPllMHz * 4000 / did_quarters(did) == kDpReference ? "" : ": NOT what this code counts with");
#endif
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

// The highest pixel clock, in kHz, that set_display_clocks() can serve now. Without the SMU's display clocks, a mode has to do
// with the boot voltage
uint32_t fastest_pixels([[maybe_unused]] const Gpu &g) {
#if !DCN32
    uint64_t on = 0;
    if (!g.rd(REG(MP0, MP0_SMN_C2PMSG_81)) || !smu_features(g, on) || !(on >> FEATURE_DPM_DCEFCLK_BIT & 1))
        return (kDisplayPllMHz * 4 / did_quarters(kBootDid) - 1) * 100 / 103 * 1000;
#endif
    return ~0u;
}

// The display and pixel pipe clocks are one PLL's, divided (dcn20_update_clocks_update_dentist). Navi 22's
// firmware leaves 166 MHz; on Navi 32 Linux goes no lower than 150. DIDs count from 8 in steps of 1/4 from 2, and from 64 in steps of 1/2 from 16.
bool set_display_clocks(const Gpu &g, [[maybe_unused]] uint32_t pipe, uint32_t khz, uint32_t others) {
    const uint32_t want = khz / 1000 * 103 / 100 + 1; // the link's spread and the clock's own ramp
    uint32_t did = kBootDid;
    while (did > 8 && kDisplayPllMHz * 4 / did_quarters(did) < want) --did;
    const uint32_t r = REG(DMU, DENTIST_DISPCLK_CNTL), before = g.rd(r) & 0x7f;
    if (others && before >= 8) did = std::min(did, before); // another monitor may need it
    const uint32_t mhz = kDisplayPllMHz * 4 / did_quarters(did);
    // More than the boot voltage is sure to carry (dcn3_02_soc's lowest state) has to be asked for
    if ((DCN32 || did < kBootDid) && !display_power(g, mhz, others != 0)) return false;
    bool ok = true;
    if (before != did) {
        g.wr(r, (g.rd(r) & ~0x7fu) | did);
        ok = wait_reg(g, r, 1u << 19, 1u << 19, 100); // DISPCLK_CHG_DONE
    }
    if ((g.rd(r) >> 24 & 0x7f) != did) {
        g.wr(r, (g.rd(r) & ~(0x7fu << 24)) | did << 24);
        ok &= wait_reg(g, r, 1u << 20, 1u << 20, 100); // DPPCLK_CHG_DONE
    }
#if DCN32
    g.wr(DCN_REG(DPPCLK, DTO_PARAM, pipe), 0xff00ff); // the pipe gets all of it
#if DCN41
    g.wr(REG(DMU, DPPCLK_CTRL), g.rd(REG(DMU, DPPCLK_CTRL)) | 1u << 3 * pipe);
#else
    g.wr(REG(DMU, DPPCLK_DTO_CTRL), g.rd(REG(DMU, DPPCLK_DTO_CTRL)) | 1u << 4 * pipe);
#endif
#endif
    printf("Display clock %u MHz%s\n", mhz, ok ? "" : ": NOT reached");
    return ok;
}

#if DCN20
#define PACKET_WORD(i) (FRONT(DIG, AFMT_GENERIC_HDR) + (i)) // _HDR, then _0 to _7
#else
#define PACKET_WORD(i) FRONT(VPG, VPG_GENERIC_PACKET_DATA)
#endif
// HDMI mode's own packets, and scrambling above 340 MHz (enc3_stream_encoder_hdmi_set_stream_attribute, vpg3).
void set_up_hdmi(const Gpu &g, const Port &port, const windfall::Mode &m) {
    const uint32_t control = FRONT(DIG, HDMI_CONTROL), vbi = FRONT(DIG, HDMI_VBI_PACKET_CONTROL);
    const uint32_t generic = FRONT(DIG, HDMI_GENERIC_PACKET_CONTROL0), gc = FRONT(DIG, HDMI_GC);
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
#if DCN41
    const uint32_t power = FRONT(VPG, VPG_MEM_PWR);
    if (g.rd(power) >> 8 & 3) g.wr(power, 1); // the packets' memory sleeps (vpg31_poweron)
#endif
#if DCN20 // enc1_update_generic_info_packet
    const uint32_t access = FRONT(DIG, AFMT_VBI_PACKET_CONTROL), sent = FRONT(DIG, AFMT_VBI_PACKET_CONTROL1);
    g.wr(FRONT(DIG, HDMI_DB_CONTROL), 1u << 12); // HDMI_DB_DISABLE
    g.wr(FRONT(DIG, AFMT_CNTL), g.rd(FRONT(DIG, AFMT_CNTL)) | 1); // AFMT_AUDIO_CLOCK_EN: the packets' memory runs on it
    wait_reg(g, access, 1u << 16, 0, 5); // AFMT_GENERIC_CONFLICT
    g.wr(access, (g.rd(access) & ~(0xfu << 28)) | 1u << 17); // AFMT_GENERIC_INDEX 0, _CONFLICT_CLR
#else
    g.wr(FRONT(VPG, VPG_GENERIC_PACKET_ACCESS_CTRL), 0);
#endif
    for (unsigned i = 0; i < 9; ++i) {
        uint32_t v;
        memcpy(&v, p + 4 * i, 4);
        g.wr(PACKET_WORD(i), v);
    }
#if DCN20
    g.wr(sent, g.rd(sent) | 1u << 2); // AFMT_GENERIC0_IMMEDIATE_UPDATE
#else
    g.wr(FRONT(VPG, VPG_GSP_IMMEDIATE_UPDATE_CTRL), 1);
#endif
    const uint32_t line = FRONT(DIG, HDMI_GENERIC_PACKET_CONTROL1);
    g.wr(line, (g.rd(line) & 0xffff0000u) | 2);
    g.wr(generic, g.rd(generic) | 3); // GENERIC0_SEND, _CONT
}

void update(const Gpu &g, uint32_t reg, uint32_t clear, uint32_t set) { g.wr(reg, (g.rd(reg) & ~clear) | set); }

#if DCN32
// The front end's buffer between the pixel clock and the link's (enc32_reset_fifo, enc32_enable_fifo).
void restart_fifo(const Gpu &g, const Port &port) {
    const uint32_t r = FRONT(DIG, DIG_FIFO_CTRL0), level = 7u << 2; // READ_START_LEVEL
#if DCN41
    const bool clocked = g.rd(FRONT(DIG, DIG_FE_CLK_CNTL)) >> 11 & 1; // DIG_FE_SYMCLK_FE_G_CLOCK_ON
#else
    const bool clocked = g.rd(FRONT(DIG, DIG_FE_CNTL)) >> 24 & 1;   // DIG_SYMCLK_FE_ON
#endif
    for (const uint32_t reset : {2u, 0u}) {
        g.wr(r, level | reset);
        if (!clocked) sleep_us(10);
        else if (!wait_reg(g, r, 1u << 20, reset << 19, 5)) printf("The link's buffer does not reset\n"); // RESET_DONE
    }
    g.wr(r, level | 1);
}
#if DCN41
// Both ends have clocks, modes and switches of their own (dcn401_link_encoder_setup, dccg401_enable_symclk_se,
// enc401_stream_encoder_enable, _map_to_link).
void connect_ends(const Gpu &g, const Port &port, uint32_t mode) {
    update(g, REG(DMU, SYMCLKA_CLOCK_ENABLE) + front_of(port), 7u << 8, port.phy << 8 | 1u << 4); // SYMCLKA_FE_SRC_SEL, _EN
    update(g, FRONT(DIG, STREAM_MAPPER_CONTROL), 7, port.phy);
    update(g, FRONT(DIG, DIG_FE_CNTL), 7, 1u << 8 | port.pipe); // DIG_SOURCE_SELECT; bit 8 as in connect_link
    update(g, FRONT(DIG, DIG_FE_CLK_CNTL), 7, mode | 1u << 4); // DIG_FE_MODE, _CLK_EN
    g.wr(FRONT(DIG, DIG_FE_EN_CNTL), 1);
    g.wr(DCN_REG(DIG, DIG_BE_CNTL, port.phy), port.hpd << 28 | 1u << (8 + front_of(port)));
    update(g, DCN_REG(DIG, DIG_BE_CLK_CNTL, port.phy), 7, mode | 1u << 4);
    g.wr(DCN_REG(DIG, DIG_BE_EN_CNTL, port.phy), 1);
}
#endif
#endif
#if DCN32 || DCN20
// The link's back end takes the pipe's front end, in HDMI mode (dcn10_link_encoder_setup, _connect_dig_be_to_fe).
void connect_link(const Gpu &g, const Port &port) {
#if DCN41
    connect_ends(g, port, 3);
#elif DCN20
    update(g, FRONT(DIG, DIG_FE_CNTL), 7, port.pipe); // DIG_SOURCE_SELECT
    g.wr(DCN_REG(DIG, DIG_BE_CNTL, port.phy), port.hpd << 28 | 3u << 16 | 1u << (8 + front_of(port)));
    // The clock channel's bits come from the link's own block (dcn10_link_encoder_enable_tmds_output_with_clk_pattern_wa)
    g.wr(DCN_REG(DIG, DIG_CLOCK_PATTERN, port.phy), 0x1f);
#else
    const uint32_t front = FRONT(DIG, DIG_FE_CNTL);
    g.wr(front, (g.rd(front) & ~7u) | 0x100 | port.pipe); // DIG_SOURCE_SELECT; bit 8 as amdgpu leaves it
    g.wr(DCN_REG(DIG, DIG_BE_CNTL, port.phy), port.hpd << 28 | 3u << 16 | 1u << (8 + front_of(port)));
    // The clock channel's bits come from the link's own block, and the firmware only sets the first front end's. The default
    // of 0x63 gives no picture (enc32_stream_encoder_hdmi_set_stream_attribute)
    g.wr(DCN_REG(DIG, DIG_CLOCK_PATTERN, port.phy), 0x1f);
#endif
#if DCN32
    g.wr(FRONT(DIG, HDMI_DB_CONTROL), 1u << 12); // HDMI_DB_DISABLE
    restart_fifo(g, port);
#endif
}
#endif

#include "navi_sound.inc"

// The pixel clock of DisplayPort is a fraction of the display engine's reference, not the PHY's (dcn20_program_pix_clk).
void set_dp_clock(const Gpu &g, uint32_t pipe, uint32_t khz) {
#if DCN41 // dccg401_set_dp_dto: the whole multiples of the reference have a field of their own
    update(g, REG(DMU, DCCG_GATE_DISABLE_CNTL5), 0, 1u << pipe);                 // DTBCLK_P0_GATE_DISABLE
    update(g, REG(DMU, DCCG_GATE_DISABLE_CNTL3), 0, 0x300300u << 2 * pipe);      // SYMCLK32_SE0, _LE0 and their roots
    update(g, REG(DMU, DTBCLK_P_CNTL), 3u << 3 * pipe, 4u << 3 * pipe);          // DTBCLK_P0_SRC_SEL: the reference; EN
    update(g, REG(DMU, OTG_PIXEL_RATE_DIV), 0xfu << (1 + 5 * pipe), khz / kDpReference << (1 + 5 * pipe)); // DPDTO0_INT
    khz %= kDpReference;
#endif
    g.wr(DCN_REG(DP_DTO, PHASE, pipe), khz * 1000);
    g.wr(DCN_REG(DP_DTO, MODULO, pipe), kDpReference * 1000);
#if DCN32 && !DCN41
    update(g, REG(DMU, OTG_PIXEL_RATE_DIV), 7u << 3 * pipe, 6u << 3 * pipe); // K1 by 1, K2 by 4: one pixel a clock
#endif
    g.wr(DCN_REG(OTG, PIXEL_RATE_CNTL, pipe), 1u << 4 | uint32_t(DCN32) << 12); // DP_DTO0_ENABLE, PIPE0_DTO_SRC_SEL
}

// What the picture is, for the monitor (enc1_stream_encoder_dp_set_stream_attribute): RGB, 8 bits, the timing.
void set_up_dp(const Gpu &g, const Port &port, const windfall::Mode &m) {
    const uint32_t hsync = m.hsync_end - m.hsync_start, vsync = m.vsync_end - m.vsync_start;
    if (DCN41) update(g, FRONT(DP, DP_PIXEL_FORMAT), 0x10731, 1u << 8);
    else update(g, FRONT(DP, DP_PIXEL_FORMAT), 0x47000007, 1u << 24);
    g.wr(FRONT(DP, DP_MSA_COLORIMETRY), 0x20u << 24); // MISC0
    update(g, FRONT(DP, DP_MSA_MISC), 0xc0, 0);
    g.wr(FRONT(DP, DP_MSA_TIMING_PARAM1), uint32_t(m.htotal) << 16 | m.vtotal);
    g.wr(FRONT(DP, DP_MSA_TIMING_PARAM2), uint32_t(m.htotal - m.hsync_start) << 16 | (m.vtotal - m.vsync_start));
    g.wr(FRONT(DP, DP_MSA_TIMING_PARAM3), uint32_t(m.nhsync) << 31 | hsync << 16 | uint32_t(m.nvsync) << 15 | vsync);
    g.wr(FRONT(DP, DP_MSA_TIMING_PARAM4), uint32_t(m.hdisplay) << 16 | m.vdisplay);
    update(g, FRONT(DP, DP_SEC_FRAMING4), 1, 0); // DP_SST_SDP_SPLITTING
}

// The front end sends DisplayPort to the port's link.
void connect_dp(const Gpu &g, const Port &port) {
#if DCN41
    connect_ends(g, port, kDp);
#else
    update(g, FRONT(DIG, DIG_FE_CNTL), 7, (DCN32 ? 0x100 : 0) | port.pipe); // DIG_SOURCE_SELECT; bit 8 as in connect_link
    g.wr(DCN_REG(DIG, DIG_BE_CNTL, port.phy), port.hpd << 28 | kDp << 16 | 1u << (8 + front_of(port)));
#endif
#if DCN32
    restart_fifo(g, port);
#endif
}

// dcn10_link_encoder_dp_set_phy_pattern: a training pattern, or 0: what the front end sends, idle or a picture.
void send_pattern(const Gpu &g, const Port &port, uint8_t pattern) {
#define BE(name) DCN_REG(DP, name, port.phy)
    if (pattern) {
        g.wr(BE(DP_DPHY_TRAINING_PATTERN_SEL), pattern - 1u);
        update(g, BE(DP_LINK_CNTL), 1u << 4, 0); // DP_LINK_TRAINING_COMPLETE
    } else {
#if !DCN20
        g.wr(BE(DP_DPHY_INTERNAL_CTRL), 0);
#endif
        update(g, BE(DP_LINK_FRAMING_CNTL), 0x103ffff, 1u << 28 | 0x2000); // IDLE_BS_INTERVAL, VBID_DISABLE, ENHANCED_FRAME
        update(g, BE(DP_DPHY_SCRAM_CNTL), 0x3ffu << 8, 0x1ffu << 8);        // SCRAMBLER_BS_COUNT
        update(g, BE(DP_LINK_CNTL), 0, 1u << 4);
    }
    update(g, BE(DP_DPHY_CNTL), 1u << 16, 0);  // DPHY_BYPASS
    update(g, BE(DP_DPHY_PRBS_CNTL), 1, 0);    // DPHY_PRBS_EN
}
bool train_dp(const Gpu &g, const Port &port, uint32_t khz, windfall::DpLink &link) {
    const windfall::DpChannel aux = aux_channel(g, port);
    windfall::DpSink sink;
    if (!windfall::dp_read_sink(aux, sink)) return printf("The DisplayPort monitor does not answer\n"), false;
    windfall::DpLink now;
    windfall::DpPhy phy;
    phy.on = [&](uint8_t rate, uint8_t lanes) {
        now = {rate, lanes};
#if !DCN32 // dcn30_notify_link_rate_change
        hold_display_clock(g, "link clock", PPCLK_PHYCLK, port.others ? 540u : rate * 27u); // another link may have the highest
#endif
        g.wr(BE(DP_CONFIG), lanes - 1u);
        update(g, BE(DP_DPHY_SCRAM_CNTL), 0, 1u << 4); // SCRAMBLER_ADVANCE
        const bool ok = dp_transmitter(g, port, 1, 0, rate, lanes);
        connect_dp(g, port); // the display firmware has just disconnected it
        return ok;
    };
    phy.off = [&] { dp_transmitter(g, port, 0, 0, DCN41 ? 0 : now.rate, DCN41 ? 0 : now.lanes); };
    phy.send = [&](uint8_t pattern) { send_pattern(g, port, pattern); };
    phy.drive = [&](uint8_t set) {
        const bool ok = dp_transmitter(g, port, 11, set, now.rate, now.lanes);
        if (!(g.rd(DCN_REG(DIG, DIG_BE_CNTL, port.phy)) >> (8 + front_of(port)) & 1)) connect_dp(g, port); // in case it disconnects here too
        return ok;
    };
    if (sink.adapter && sink.hdmi && sink.revision >= 0x13) windfall::dp_write(aux, 0x3050, uint8_t(1)); // HDMI, not DVI
    return windfall::dp_train(aux, sink, phy, khz, link);
#undef BE
}

constexpr uint32_t kSteerReset = DCN41 ? 2 : 1; // DP_STEER_FIFO_RESET
// The picture on the trained link (enc1_stream_encoder_dp_unblank); blank_dp takes it off.
void show_dp(const Gpu &g, const Port &port, uint32_t khz, const windfall::DpLink &link) {
    const uint32_t stream = FRONT(DP, DP_VID_STREAM_CNTL), steer = FRONT(DP, DP_STEER_FIFO);
    constexpr uint32_t kN = 0x8000;
    g.wr(FRONT(DP, DP_VID_N), kN);
    g.wr(FRONT(DP, DP_VID_M), uint32_t(uint64_t(kN) * khz / (link.rate * 27000u)));
    update(g, FRONT(DP, DP_VID_TIMING), DCN41 ? 3u << 14 : 3u << 10, 1u << 8); // N_INTERVAL or N_MUL: 1; M_N_GEN_EN: it measures M itself from here on
    update(g, stream, 1, 0);
    wait_reg(g, stream, 1u << 16, 0, 10); // DP_VID_STREAM_STATUS
    update(g, steer, 0, kSteerReset);
    sleep_us(10);
    update(g, steer, kSteerReset, DCN41); // DP_STEER_FIFO_ENABLE
#if DCN41 // enc401_stream_encoder_dp_unblank enables it before the front end's buffer restarts, and once more after
    update(g, stream, 3u << 8, 2u << 8 | 1); // DP_VID_STREAM_DIS_DEFER
    sleep_us(200);
#endif
#if DCN32
    restart_fifo(g, port);
#else
    update(g, FRONT(DIG, DIG_FE_CNTL), 0, 1u << 10); // DIG_START
    update(g, FRONT(DIG, DIG_FE_CNTL), 1u << 10, 0);
#endif
    sleep_us(100);
    update(g, stream, 0, 1); // DP_VID_STREAM_ENABLE
}

// The link that gets a pipe's picture now. False if there is none.
bool link_in_use(const Gpu &g, uint32_t pipe, Port &out) {
    for (uint32_t phy = 0; phy < kLinks; ++phy) {
        const uint32_t v = g.rd(DCN_REG(DIG, DIG_BE_CNTL, phy)), front = DCN41 ? phy : pipe;
        if (!(v >> (8 + front) & 1)) continue;
#if DCN41
        if ((g.rd(DCN_REG(DIG, DIG_FE_CNTL, front)) & 7) != pipe) continue; // DIG_SOURCE_SELECT
        const uint32_t mode = g.rd(DCN_REG(DIG, DIG_BE_CLK_CNTL, phy)) & 7;
#else
        const uint32_t mode = v >> 16 & 7;
#endif
        out = {phy, v >> 28 & 7, 0, 0, false, mode == kDp, 0, pipe};
        return true;
    }
    return false;
}
void blank_dp(const Gpu &g, uint32_t pipe) {
    Port port{};
    port.pipe = pipe;
    link_in_use(g, pipe, port);
    const uint32_t stream = FRONT(DP, DP_VID_STREAM_CNTL);
    if (!(g.rd(stream) & 1)) return;
    update(g, stream, 3u << 8 | 1, 2u << 8); // DP_VID_STREAM_DIS_DEFER: at the end of the frame
    if (!wait_reg(g, stream, 1u << 16, 0, 102)) printf("The picture does not leave the link\n");
    update(g, FRONT(DP, DP_STEER_FIFO), 0, kSteerReset);
}
// Whether the card sends to this port, and what the port takes. A DisplayPort monitor also has to receive it.
bool port_is_fed(const Gpu &g, const Port &port) {
    Port now{};
    if (!link_in_use(g, port.pipe, now)) return !port.dp; // can't tell; for HDMI the picture was set at the start
    if (now.phy != port.phy || now.dp != port.dp) return false;
    bool answered;
    return !port.dp || windfall::dp_link_ok(aux_channel(g, port), answered);
}
bool switch_link_off(const Gpu &g, const Gfx10Vbios &vbios, const Port &port) {
    Port old{};
    const bool any = link_in_use(g, port.pipe, old), dp = any ? old.dp : DCN41 && port.dp; // none: after a failed training, say
    if (!any || old.phy == port.phy) old = port, old.dp = dp;
    for (const Port &p : list_ports(vbios))
        if (p.phy == old.phy) old.connector = p.connector;
    if (!old.dp) {
        if (!transmitter(g, old, false, 0)) return false;
    } else {
        if (!dp_transmitter(g, old, 0, 0, 0, DCN41 ? 0 : uint8_t((g.rd(DCN_REG(DP, DP_CONFIG, old.phy)) & 3) + 1))) return false;
        g.wr(DCN_REG(DP, DP_DPHY_TRAINING_PATTERN_SEL, old.phy), 0);
        update(g, DCN_REG(DP, DP_LINK_CNTL, old.phy), 1u << 4, 0);
    }
    if (old.phy != port.phy) update(g, DCN_REG(DIG, DIG_BE_CNTL, old.phy), 0x7fu << 8, 0); // DIG_FE_SOURCE_SELECT
    return true;
}

// DisplayPort monitors on ports without a picture are told to sleep: one left awake may keep looking for a signal,
// as an LG did on the RTX 3060. Training wakes it up.
void sleep_others(const Gpu &g, const Gfx10Vbios &vbios, const Port &port) {
    for (const Port &p : list_ports(vbios))
        if (p.phy != port.phy && !(g.rd(DCN_REG(DIG, DIG_BE_CNTL, p.phy)) >> 8 & 0x7f) && p.displayPort && monitor_there(g, p) && takes_dp(g, p)) windfall::dp_write(aux_channel(g, p), 0x600, uint8_t(2));
}

// Scrambling is on both ends or on neither (link_ddc.c write_scdc_data).
constexpr uint8_t kScdc = 0x54;
bool set_monitor_scrambling(const Gpu &g, const Port &port, bool on) {
    const uint8_t source[] = {0x02, 1}, config[] = {0x20, uint8_t(on ? 3 : 0)}; // SCRAMBLING_ENABLE, a clock of 1/40
    return ddc_transfer(g, port, kScdc, source, 2, nullptr, 0) && ddc_transfer(g, port, kScdc, config, 2, nullptr, 0);
}

#if !DCN32
// Lets the SMU change the memory clock if the running mode's blanks are long enough and the display engine really gives
// its permission in them. Otherwise the clock stays at its highest, as Linux does it.
bool allow_memory_changes(const Gpu &g, uint32_t pipe, const windfall::Mode &m) { // the only pipe that runs
    const double lineUs = m.htotal * 1000.0 / m.clock;
    const uint32_t startup = g.rd(DCN_REG(OTG, OTG_VSTARTUP_PARAM, pipe)) & 0x3ff, prefetch = g.rd(DCN_REG(HUBPREQ, PREFETCH_SETTINGS, pipe)) >> 26;
    const double blank = (double(startup) - prefetch - 1) * lineUs;
    if (blank < kBlankSlack) {
        printf("  the memory clock stays high: %.0f us between frames, %u needed\n", std::max(blank, 0.0), kBlankSlack);
        return count_display(g, false);
    }
    set_change_watermark(g, kMemoryChange);
    g.wr(REG(DMU, DCHUBBUB_TEST_DEBUG_INDEX), 0xb); // hubbub1_verify_allow_pstate_change_high
    unsigned allowed = 0, looks = 0;
    for (; looks < 1000; ++looks, sleep_us(50)) allowed += g.rd(REG(DMU, DCHUBBUB_TEST_DEBUG_DATA)) >> 30 & 1;
    printf("  the display allows memory clock changes in %u of %u looks\n", allowed, looks);
    if (!allowed) set_change_watermark(g, kMemoryPause);
    return count_display(g, allowed > 0);
}
#endif

// Ends a pipe's picture and its link.
bool stop_pipe(const Gpu &g, const Gfx10Vbios &vbios, const Port &port) {
    const uint32_t hub = DCN_REG(HUBP, DCHUBP_CNTL, port.pipe), otg = DCN_REG(OTG, OTG_CONTROL, port.pipe);
    g.wr(hub, g.rd(hub) | 1u); // HUBP_BLANK_EN
    sleep_us(40000);
    stop_sound(g, port.pipe);
    blank_dp(g, port.pipe);
    if (!DCN41 && !switch_link_off(g, vbios, port)) return false;
    g.wr(otg, g.rd(otg) & ~1u);
    // It ends its frame only while the link's clock runs. Stopped halfway, Navi 48's next mode was black in 38 of 165 changes
    if (!DCN41) sleep_us(40000);
    else if (!wait_reg(g, otg, 1u << 16, 0, 100)) printf("The timing generator does not stop\n"); // OTG_CURRENT_MASTER_EN_STATE
    return !DCN41 || switch_link_off(g, vbios, port);
}

bool set_mode(Gpu &g, const char *fwDir, const Gfx10Vbios &vbios, const Port &port, const windfall::Mode &m,
              const windfall::Monitor *monitor, windfall::DpLink *trained = nullptr) {
    if (!start_dmub(g, fwDir, vbios)) return false;
    printf("Setting %ux%u at %.2f Hz, %.2f MHz, %s\n", m.hdisplay, m.vdisplay, m.millihertz() / 1000.0, m.clock / 1000.0,
           monitor_there(g, port) ? (port.dp ? "for the connected DisplayPort monitor" : "for the connected monitor") : "without a monitor");
#if !DCN32
    if (!hold_memory_clock(g)) return false;
#endif
    const uint32_t pipe = port.pipe;
    const uint32_t otg = DCN_REG(OTG, OTG_CONTROL, pipe), clock = DCN_REG(OTG, OTG_CLOCK_CONTROL, pipe);
    if (g.rd(otg) & 1 && !stop_pipe(g, vbios, port)) return false;
    if (!init_display(g, false)) return false;
    if (!reset_pipe(g, pipe) || !set_display_clocks(g, pipe, m.clock, port.others)) return false;
    const bool fast = !port.dp && m.clock > kUnscrambledMax;
    if (!port.dp && monitor && monitor->scdc && !set_monitor_scrambling(g, port, fast) && fast) return false;
    if (!port.dp) g.wr(DCN_REG(OTG, PIXEL_RATE_CNTL, pipe), 0); // from the PHY's PLL
#if DCN32
    const uint32_t fabric = REG(DMU, DCHUBBUB_SDPIF_CFG0);
    g.wr(fabric, g.rd(fabric) | 1u << 15); // SDPIF_PORT_CONTROL (hubbub32_init)
#endif
#if DCN41 // dccg401_set_pixel_rate_div: TMDS sends a pixel in 4 clocks; the display clock's change makes it safe
    const uint32_t dentist = REG(DMU, DENTIST_DISPCLK_CNTL);
    if (!port.dp && !(g.rd(REG(DMU, OTG_PIXEL_RATE_DIV)) >> 5 * pipe & 1)) {
        update(g, REG(DMU, OTG_PIXEL_RATE_DIV), 0, 1u << 5 * pipe);
        g.wr(dentist, g.rd(dentist));
        if (!wait_reg(g, dentist, 1u << 19, 1u << 19, 100)) printf("The display clock does not settle\n"); // DISPCLK_CHG_DONE
    }
#endif
    if (port.dp) set_dp_clock(g, pipe, m.clock);
    else if (!set_pixel_clock(g, port, m.clock)) return false;
    g.wr(DCN_REG(ODM, OPTC_INPUT_CLOCK_CONTROL, pipe), 2 + DCN32); // OPTC_INPUT_CLK_EN; Navi 32: not gated
    g.wr(clock, 1 + 2 * DCN32);                                // OTG_CLOCK_EN, the same
    if (!wait_reg(g, clock, 1u << 8, 1u << 8, 10)) return printf("The timing generator's clock does not start\n"), false;
    write_pipe(g, pipe, m, port.others);
    g.wr(otg, (DCN32 ? 0x201 : 0x301) | uint32_t(DCN41 && port.dp) << 12); // OTG_MASTER_EN; OTG_START_POINT_CNTL, as Linux has it for DisplayPort
    if (port.dp) {
        windfall::DpLink link;
        connect_dp(g, port);
        set_up_dp(g, port, m);
        if (!train_dp(g, port, m.clock, link)) return false;
        // The front end has the link's clock only now. Linux tells it everything once more here, and HDMI needs that too
        if (DCN41) connect_dp(g, port), set_up_dp(g, port, m);
        show_dp(g, port, m.clock, link);
        if (trained) *trained = link;
    } else {
        if (!set_up_encoder(g, port, m.clock)) return false;
        set_up_hdmi(g, port, m);
#if DCN32 || DCN20
        connect_link(g, port);
#endif
        if (!transmitter(g, port, true, m.clock)) return false;
#if DCN32
        connect_link(g, port); // the display firmware has just disconnected it
        if (DCN41) set_up_hdmi(g, port, m); // the front end has its clock only now, and takes no packets without it
#elif DCN20
        connect_link(g, port); // in case the table left it otherwise
#else
        // Another pipe's front end, or DisplayPort's mode, may be left
        update(g, FRONT(DIG, DIG_FE_CNTL), 7, pipe); // DIG_SOURCE_SELECT
        g.wr(DCN_REG(DIG, DIG_BE_CNTL, port.phy), port.hpd << 28 | encoder_mode(m.clock) << 16 | 1u << (8 + pipe));
#endif
    }
#if DCN32
    // The hub's registers count from the next frame on, so once more now that there are frames
    const uint32_t lock = DCN_REG(OTG, OTG_MASTER_UPDATE_LOCK, pipe);
    g.wr(lock, 1);
    if (!wait_reg(g, lock, 1u << 8, 1u << 8, 40)) printf("The pipe does not take its lock\n");
    write_pipe(g, pipe, m, port.others);
    g.wr(lock, 0);
#endif
    if (monitor) start_sound(g, port, m.clock, *monitor);
    if (fast) {
        sleep_us(200000);
        const uint8_t at = 0x21; // SCRAMBLER_STATUS
        uint8_t status = 0;
        if (!ddc_transfer(g, port, kScdc, &at, 1, &status, 1) || !(status & 1))
            printf("The monitor does NOT report a scrambled signal\n");
        else printf("The monitor reports a scrambled signal\n");
    }
    sleep_others(g, vbios, port);
    return true;
}

// The pipe reads frames of w x h and enlarges them to fit the mode, with black bars if the shapes differ: between two
// pixels each way (dcn10_dpp_dscl.c, and dc_resource.c's calculate_init_and_vp).
bool set_frame(const Gpu &g, uint32_t pipe, const windfall::Mode &m, uint32_t w, uint32_t h) {
    const uint32_t mw = m.hdisplay, mh = m.vdisplay;
    if (w < 320 || h < 200 || w > mw || h > mh) return printf("Frames of %ux%u can't be shown at %ux%u\n", w, h, mw, mh), false;
    const bool wide = w * mh >= h * mw;
    const uint32_t ow = wide ? mw : w * mh / h & ~1u, oh = wide ? h * mw / w & ~1u : mh;
    const auto ratio = [](uint32_t from, uint32_t to) { return uint32_t((uint64_t(from) << 19) / to); };
    const uint32_t rh = ratio(w, ow), rv = ratio(h, oh), ih = (rh + (3u << 19)) / 2, iv = (rv + (3u << 19)) / 2; // two taps
    const uint32_t lock = DCN_REG(OTG, OTG_MASTER_UPDATE_LOCK, pipe);
    g.wr(lock, 1); // all of it in one vertical blank
    const bool held = wait_reg(g, lock, 1u << 8, 1u << 8, 40);
    const PipeValue values[] = {
        {DCN_REG(DSCL, SCL_HORZ_FILTER_SCALE_RATIO, pipe), rh << 5}, {DCN_REG(DSCL, SCL_HORZ_FILTER_SCALE_RATIO_C, pipe), rh << 5},
        {DCN_REG(DSCL, SCL_VERT_FILTER_SCALE_RATIO, pipe), rv << 5}, {DCN_REG(DSCL, SCL_VERT_FILTER_SCALE_RATIO_C, pipe), rv << 5},
        {DCN_REG(DSCL, SCL_HORZ_FILTER_INIT, pipe), ih << 5}, {DCN_REG(DSCL, SCL_HORZ_FILTER_INIT_C, pipe), ih << 5},
        {DCN_REG(DSCL, SCL_VERT_FILTER_INIT, pipe), iv << 5}, {DCN_REG(DSCL, SCL_VERT_FILTER_INIT_C, pipe), iv << 5},
        {DCN_REG(DSCL, SCL_VERT_FILTER_INIT_BOT, pipe), (iv + rv) << 5}, {DCN_REG(DSCL, SCL_VERT_FILTER_INIT_BOT_C, pipe), (iv + rv) << 5},
        {DCN_REG(DSCL, SCL_TAP_CONTROL, pipe), 0x1111}, // two taps
        {DCN_REG(DSCL, DSCL_2TAP_CONTROL, pipe), w == ow && h == oh ? 0x01110111u : 0x00010001u}, // UEFI's; no sharpening
        {DCN_REG(DSCL, RECOUT_START, pipe), (mh - oh) / 2 << 16 | (mw - ow) / 2}, {DCN_REG(DSCL, RECOUT_SIZE, pipe), oh << 16 | ow},
        {DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, pipe), h << 16 | w}, {DCN_REG(HUBP, DCSURF_SEC_VIEWPORT_DIMENSION, pipe), h << 16 | w},
        {DCN_REG(HUBPREQ, DCSURF_SURFACE_PITCH, pipe), pitch_value((w + 63) & ~63u)},
#if DCN32
        {DCN_REG(DSCL, DSCL_CONTROL, pipe), 1}, {DCN_REG(DSCL, SCL_MODE, pipe), w != ow || h != oh}, // out of the way at 1:1
#endif
    };
    for (const PipeValue &v : values) g.wr(v.reg, v.value);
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

int display_status(const Bus &bus) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    print_display(g, "now");
    const struct { const char *name; uint32_t reg; } one[] = {
        {"FB_LOCATION_BASE", REG(DMU, DCN_VM_FB_LOCATION_BASE)}, {"FB_LOCATION_TOP", REG(DMU, DCN_VM_FB_LOCATION_TOP)},
        {"FB_OFFSET", REG(DMU, DCN_VM_FB_OFFSET)}, {"AGP_BASE", REG(DMU, DCN_VM_AGP_BASE)},
        {"AGP_BOT", REG(DMU, DCN_VM_AGP_BOT)}, {"AGP_TOP", REG(DMU, DCN_VM_AGP_TOP)},
        {"CONTEXT0_CNTL", REG(DMU, DCN_VM_CONTEXT0_CNTL)}, {"FAULT_STATUS", REG(DMU, DCN_VM_FAULT_STATUS)},
        {"FAULT_ADDR_MSB", REG(DMU, DCN_VM_FAULT_ADDR_MSB)}, {"FAULT_ADDR_LSB", REG(DMU, DCN_VM_FAULT_ADDR_LSB)},
        {"GLOBAL_TIMER", REG(DMU, DCHUBBUB_GLOBAL_TIMER_CNTL)}, {"SOFT_RESET", REG(DMU, DCHUBBUB_SOFT_RESET)},
#if !DCN20
        {"DMCUB_CNTL", REG(DMU, DMCUB_CNTL)}, {"DMCUB_SCRATCH0", REG(DMU, DMCUB_SCRATCH0)},
        {"DMCUB_INBOX1_BASE", REG(DMU, DMCUB_INBOX1_BASE_ADDRESS)}, {"DMCUB_INBOX1_SIZE", REG(DMU, DMCUB_INBOX1_SIZE)},
        {"DMCUB_INBOX1_RPTR", REG(DMU, DMCUB_INBOX1_RPTR)}, {"DMCUB_INBOX1_WPTR", REG(DMU, DMCUB_INBOX1_WPTR)},
        {"DMCUB_CW4_OFFSET", REG(DMU, DMCUB_REGION3_CW4_OFFSET)}, {"DMCUB_CW4_HIGH", REG(DMU, DMCUB_REGION3_CW4_OFFSET_HIGH)},
        {"DMCUB_CW4_BASE", REG(DMU, DMCUB_REGION3_CW4_BASE_ADDRESS)}, {"DMCUB_CW4_TOP", REG(DMU, DMCUB_REGION3_CW4_TOP_ADDRESS)},
        {"DMCUB_FAULT_ADDR", REG(DMU, DMCUB_INST_FETCH_FAULT_ADDR)},
#endif
    };
    for (const auto &r : one) printf("  %-18s [0x%05x] 0x%08x\n", r.name, r.reg, g.rd(r.reg));
#define ROW(block, name) \
    do { \
        printf("  %-40s", #block " " #name); \
        for (unsigned i = 0; i < kPipes; ++i) printf(" %08x", g.rd(DCN_REG(block, name, i))); \
        printf("\n"); \
    } while (0)
    // DC_HPD_SENSE: a monitor (or anything that pulls hot-plug detect up) is connected to this pin
    for (unsigned i = 0; i < kPins; ++i)
        if (g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, i)) >> 1 & 1) printf("  A monitor is connected to HPD pin %u\n", i + 1);
    ROW(HPD, DC_HPD_INT_STATUS);
    ROW(HPD, DC_HPD_CONTROL);
    ROW(OTG, OTG_CONTROL);
    ROW(OTG, OTG_CLOCK_CONTROL);
#if !DCN32
    ROW(OTG, OTG_BLANK_CONTROL);
#endif
    ROW(OTG, OTG_H_TOTAL);
    ROW(OTG, OTG_H_BLANK_START_END);
    ROW(OTG, OTG_H_SYNC_A);
    ROW(OTG, OTG_V_TOTAL);
    ROW(OTG, OTG_V_BLANK_START_END);
    ROW(OTG, OTG_V_SYNC_A);
    ROW(HUBP, DCHUBP_CNTL);
    ROW(HUBP, HUBP_CLK_CNTL);
    ROW(HUBP, DCSURF_SURFACE_CONFIG);
    ROW(HUBP, DCSURF_ADDR_CONFIG);
    ROW(HUBP, DCSURF_TILING_CONFIG);
    ROW(HUBP, DCSURF_PRI_VIEWPORT_START);
    ROW(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION);
    ROW(HUBPREQ, DCSURF_SURFACE_PITCH);
    ROW(HUBPREQ, VMID_SETTINGS_0);
    ROW(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH);
    ROW(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS);
    ROW(HUBPREQ, DCSURF_SURFACE_INUSE_HIGH);
    ROW(HUBPREQ, DCSURF_SURFACE_INUSE);
    ROW(HUBPREQ, DCSURF_SURFACE_CONTROL);
    ROW(HUBPREQ, DCSURF_FLIP_CONTROL);
    ROW(HUBPREQ, DCN_VM_SYSTEM_APERTURE_LOW_ADDR);
    ROW(HUBPREQ, DCN_VM_SYSTEM_APERTURE_HIGH_ADDR);
    ROW(HUBPREQ, DCN_VM_MX_L1_TLB_CNTL);
    ROW(DIG, DIG_FE_CNTL);
    ROW(DIG, HDMI_CONTROL);
    for (unsigned i = 0; i < kLinks; ++i)
        printf("  Link %u: DIG_BE_CNTL %08x, DIG_BE_EN_CNTL %08x, DIG_CLOCK_PATTERN %08x\n", i, g.rd(DCN_REG(DIG, DIG_BE_CNTL, i)),
               g.rd(DCN_REG(DIG, DIG_BE_EN_CNTL, i)), g.rd(DCN_REG(DIG, DIG_CLOCK_PATTERN, i)));
#undef ROW
    return 0;
}

constexpr uint64_t kScanout = 16 * kMiB;
void show_picture(const Gpu &g, uint32_t pipe, uint64_t mc) {
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, pipe), uint32_t(mc >> 32)); // the low half latches both
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, pipe), uint32_t(mc));
    const uint32_t hub = DCN_REG(HUBP, DCHUBP_CNTL, pipe), otg = DCN_REG(OTG, OTG_CONTROL, pipe);
    g.wr(hub, g.rd(hub) & ~0x1005u); // HUBP_BLANK_EN, HUBP_DISABLE, HUBP_TTU_DISABLE
    g.wr(otg, g.rd(otg) | 1u);  // OTG_MASTER_EN
}
void show_scanout(const Gpu &g, uint32_t pipe) { show_picture(g, pipe, g.mc(kScanout)); }
// Starting may run the pipe dry once; after that it must not. Returns the register whose bit 10 tells.
uint32_t clear_underflow(const Gpu &g, uint32_t pipe) {
    const uint32_t input = REG(DMU, ODM0_OPTC_INPUT_GLOBAL_CONTROL) + pipe * (OFFSET(ODM1_OPTC_INPUT_GLOBAL_CONTROL) - OFFSET(ODM0_OPTC_INPUT_GLOBAL_CONTROL));
    g.wr(input, g.rd(input) | 1u << 12); // OPTC_UNDERFLOW_CLEAR
    g.wr(input, g.rd(input) & ~(1u << 12));
    const uint32_t hub = DCN_REG(HUBP, DCHUBP_CNTL, pipe); // HUBP_UNDERFLOW_CLEAR, for display_status
    g.wr(hub, g.rd(hub) | 1u << 31);
    g.wr(hub, g.rd(hub) & ~(1u << 31));
    return input;
}

// Shows the surface 16 MiB into VRAM. Without `want` in the mode UEFI set: the PSP's start only switches the timing
// generator off; UEFI's timing, HDMI link and scaler setup all stay (macos-on-ampere navi-si-10). Without a mode of UEFI's
// (no monitor at power-on), or with one this code can't show, or if own is true, it sets 1920x1080 itself: a monitor
// connected later then just shows the desktop.
int modeset(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool own, const ModeRequest &want,
            wf_display *follow = nullptr) {
    Gpu g(bus);
    if (!open_gpu(g, false)) return 1;
    int pipe = -1;
    for (unsigned i = 0; i < kPipes && pipe < 0; ++i)
        if (g.rd(DCN_REG(OTG, OTG_H_TOTAL, i)) && g.rd(DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, i))) pipe = int(i);
    uint32_t w = 0, h = 0, pitch = 0;
    const auto shown = [&] {
        const uint32_t size = g.rd(DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, pipe));
        w = size & 0xffff, h = size >> 16, pitch = (g.rd(DCN_REG(HUBPREQ, DCSURF_SURFACE_PITCH, pipe)) & 0x3fff) + DCN32;
        const uint32_t format = g.rd(DCN_REG(HUBP, DCSURF_SURFACE_CONFIG, pipe));
        if (format == 8 && uint64_t(pitch) * h * 4 <= kSurfaceBytes && pitch >= w) return true;
        printf("UEFI's surface is %ux%u, pitch %u, format 0x%x: not one this code shows\n", w, h, pitch, format);
        return false;
    };
    if (pipe < 0) printf("UEFI set no display mode on this card\n");
    windfall::Mode mode = *windfall::cta_mode(16); // 1920x1080 at 60 Hz
    windfall::Monitor monitor;
    std::vector<uint8_t> edid;
    bool listed = false;
    [[maybe_unused]] bool ours = false; // this code set the mode, not UEFI
    if ((DCN20 || DCN32) && !DCN41 && !start_dmub(g, fwDir, vbios)) return 1; // before the monitor is read: without UEFI the DDC lines need its setup
    if (follow && !want.width && !own) {
        Port port{};
        if (open_port(g, vbios, port) && monitor_there(g, port) && read_monitor(g, port, monitor, edid)) {
            windfall::Monitor fits = monitor;
            fits.modes.clear();
            for (const windfall::Mode &m : usable_modes(monitor)) // the host's own port has no scrambling without a monitor
                if (m.clock <= kUnscrambledMax) fits.modes.push_back(m);
            listed = windfall::shared_mode({fits}, 0, mode);
        }
    }
    if (want.width) {
        Port port{};
        if (!open_port(g, vbios, port) || !monitor_there(g, port) || !read_monitor(g, port, monitor, edid))
            return printf("No monitor to take a mode from\n"), 1;
        listed = windfall::find_mode(usable_modes(monitor), want.width, want.height, want.hz, mode);
        if (!listed) return printf("The monitor does not list %ux%u%s\n", want.width, want.height, want.hz ? " at that rate" : ""), 1;
    }
    if (DCN32) own = true, pipe = -1; // UEFI's setup of Navi 32 isn't one this code goes on with
    if (own || listed || pipe < 0 || !shown()) {
        if (pipe > 0) return printf("UEFI's mode runs on pipe %d, not pipe 0\n", pipe), 1;
        Port port{};
        if (!open_port(g, vbios, port)) return 1;
        if (edid.empty() && monitor_there(g, port) && !read_monitor(g, port, monitor, edid)) edid.clear();
        if (!set_mode(g, fwDir, vbios, port, mode, edid.empty() ? nullptr : &monitor)) return 1;
        pipe = 0;
        if (!shown()) return 1;
        ours = true;
        if (follow && mode.clock <= kUnscrambledMax) {
            *follow = {};
            follow->count = 1;
            follow->modes[0] = {mode.clock, mode.hdisplay, mode.hsync_start, mode.hsync_end, mode.htotal,
                                mode.vdisplay, mode.vsync_start, mode.vsync_end, mode.vtotal,
                                uint32_t(mode.nhsync) | uint32_t(mode.nvsync) << 1};
            windfall::one_mode_edid(edid.empty() ? nullptr : edid.data(), mode, follow->edid);
        }
    }
    const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const bool edge = !x || !y || x == w - 1 || y == h - 1;
            const uint32_t gray = x * 255 / w;
            g.vw(kScanout + (uint64_t(y) * pitch + x) * 4,
                 edge ? 0xffff0000 : y < h * 3 / 4 ? bars[x * 8 / w] : 0xff000000 | gray * 0x10101);
        }
    g.flush();
    show_scanout(g, uint32_t(pipe));
    sleep_us(100000);
    const uint32_t input = clear_underflow(g, uint32_t(pipe));
    print_display(g, "after the mode");
    const bool on = g.rd(DCN_REG(OTG, OTG_CONTROL, pipe)) >> 16 & 1, dry = g.rd(input) >> 10 & 1; // OPTC_UNDERFLOW_OCCURRED_STATUS
    printf("%ux%u test pattern on pipe %d: %s%s\n", w, h, pipe, on ? "the timing generator runs" : "NOT shown",
           dry ? ", but the pipe RUNS DRY" : "");
#if !DCN32
    if (!(ours ? allow_memory_changes(g, 0, mode) : hold_memory_clock(g) && count_display(g, false))) return 1;
#endif
    return on && !dry ? 0 : 1;
}

int display_watch(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, const DisplayHost &host, unsigned rounds) {
    Gpu g(bus);
    Port port{};
    if (!open_gpu(g, false) || !open_port(g, vbios, port)) return 1;
    std::vector<uint8_t> known;
    std::vector<windfall::Mode> modes;
    windfall::Monitor monitor;
    // The mode on the card now, as far as its registers tell: a rate near 60 Hz is a guess that UEFI's and our own fit
    windfall::Mode now{};
    uint32_t frameW = 0, frameH = 0;
    const auto same = [](const windfall::Mode &a, const windfall::Mode &b) {
        return a.clock == b.clock && a.hdisplay == b.hdisplay && a.vdisplay == b.vdisplay && a.htotal == b.htotal && a.vtotal == b.vtotal;
    };
    const auto set = [&](const windfall::Mode &m) {
        host.hold();
        const bool ok = set_mode(g, fwDir, vbios, port, m, &monitor);
        if (ok) show_scanout(g, 0), now = m, frameW = m.hdisplay, frameH = m.vdisplay;
        host.shown(now.millihertz());
        if (ok) {
            sleep_us(100000);
            const uint32_t input = clear_underflow(g, 0);
            sleep_us(100000);
            if (g.rd(input) >> 10 & 1) printf("The pipe RUNS DRY\n");
#if !DCN32
            allow_memory_changes(g, port.pipe, m);
#endif
        }
        fflush(stdout);
        return ok;
    };
    bool there = false;
    uint32_t served = 0;
    unsigned poll = 0, lost = 0; // rounds since the last look at a DisplayPort link; attempts to bring it back
    unsigned earlier = 0;        // rounds since a connector before this one got a monitor
    for (unsigned round = 0; !rounds || round < rounds; ++round, sleep_us(100000)) {
        if (!there && !monitor_there(g, port)) find_port(g, vbios, port); // it may come back on another port
        bool connected = monitor_there(g, port);
        if (connected && there && port.dp && ++poll >= 10) { // once a second
            poll = 0;
            const windfall::DpChannel aux = aux_channel(g, port);
            uint8_t count = 1;
            bool answered = false;
            if (windfall::dp_link_ok(aux, answered)) lost = 0;
            else if (answered && now.clock && lost < 3) { // a monitor that sleeps may drop the link: don't keep at it
                ++lost;
                printf("The monitor lost the DisplayPort link\n");
                set(now);
            }
            // An adapter stays connected when its own monitor goes
            if (windfall::dp_read(aux, 0x200, &count, 1) && !(count & 0x3f)) connected = false;
        }
        if (!connected && there) stop_sound(g, port.pipe), printf("The monitor was unplugged\n"), fflush(stdout), there = false;
        // The first connector with a monitor has the desktop, as after a start: one that was only off gets it back
        Port first{};
        if (!there || !find_port(g, vbios, first) || first.phy == port.phy || !monitor_there(g, first)) earlier = 0;
        else if (++earlier % 10 == 0 && earlier <= 30) { // it may need a moment before it answers
            windfall::Monitor m;
            std::vector<uint8_t> edid;
            look_at_port(g, first);
            if (read_monitor(g, first, m, edid)) {
                printf("A monitor is on an earlier connector: the desktop moves there\n"), fflush(stdout);
                stop_sound(g, port.pipe);
                port = first, there = false, earlier = 0;
            }
        }
        if (connected && !there) {
            sleep_us(500000); // the plug may still bounce, and the monitor's memory wake up
            std::vector<uint8_t> edid;
            windfall::Monitor m;
            look_at_port(g, port);
            if (!monitor_there(g, port) || !read_monitor(g, port, m, edid)) continue;
            there = true, poll = lost = 0;
            const bool fed = port_is_fed(g, port);
            if (edid == known && m.maxClock == monitor.maxClock) { // it forgot that its signal is scrambled, or its DisplayPort link
                printf("The same monitor is back\n"), fflush(stdout);
                if (now.clock > kUnscrambledMax || (now.clock && !fed)) set(now);
                else if (now.clock) start_sound(g, port, now.clock, monitor), fflush(stdout);
                continue;
            }
            std::vector<windfall::Mode> list = usable_modes(m);
            if (list.size() > WF_DISPLAY_MAX_MODES) list.resize(WF_DISPLAY_MAX_MODES);
            printf("%s: %zu modes\n", m.name[0] ? m.name : "A monitor without a name", list.size()), fflush(stdout);
            known = edid;
            if (list.empty()) continue;
            monitor = m, modes = list;
            if (!now.clock && g.rd(REG(DMU, OTG0_OTG_CONTROL)) >> 16 & 1) {
                const uint32_t size = g.rd(REG(DMU, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION));
                for (const windfall::Mode &a : modes)
                    if (size == (uint32_t(a.vdisplay) << 16 | a.hdisplay) && g.rd(REG(DMU, OTG0_OTG_H_TOTAL)) == a.htotal - 1u &&
                        g.rd(REG(DMU, OTG0_OTG_V_TOTAL)) == a.vtotal - 1u && a.millihertz() / 1000 >= 59 && a.millihertz() / 1000 <= 60)
                        now = a;
                if (now.clock) frameW = now.hdisplay, frameH = now.vdisplay;
            }
            wf_display d{};
            d.count = uint32_t(modes.size());
            memcpy(d.edid, edid.data(), sizeof d.edid);
            for (size_t i = 0; i < modes.size(); ++i) {
                const windfall::Mode &a = modes[i];
                d.modes[i] = {a.clock, a.hdisplay, a.hsync_start, a.hsync_end, a.htotal, a.vdisplay, a.vsync_start, a.vsync_end,
                              a.vtotal, uint32_t(a.nhsync) | uint32_t(a.nvsync) << 1};
            }
            // The host picks a mode only if it wants another one, so the link has to be right first
            if (!fed) {
                const bool listed = std::any_of(modes.begin(), modes.end(), [&](const windfall::Mode &a) { return same(a, now); });
                set(listed ? now : *windfall::cta_mode(16));
            } else if (now.clock && !sound_is_on(g)) start_sound(g, port, now.clock, monitor);
            if (!host.modes(d)) return printf("The host takes no display modes\n"), 1;
        }
        const DisplayPick pick = host.wanted();
        if (pick.serial != served) {
            served = pick.serial;
            const windfall::Mode before = now;
            if (pick.index < modes.size() && !same(modes[pick.index], now) && !set(modes[pick.index])) {
                printf("The mode was NOT set%s\n", before.clock ? ": back to the last one" : ""), fflush(stdout);
                if (before.clock) set(before);
            }
        }
        if (served && now.clock && pick.width && pick.height && (pick.width != frameW || pick.height != frameH)) {
            set_frame(g, port.pipe, now, pick.width, pick.height);
            frameW = pick.width, frameH = pick.height; // a size that can't be shown is not tried again
            fflush(stdout);
        }
    }
    return 0;
}

int display_edid(const Bus &bus, const Gfx10Vbios &vbios) {
    Gpu g(bus);
    Port port{};
    if (!open_gpu(g, false) || !open_port(g, vbios, port)) return 1;
    const bool there = monitor_there(g, port);
    printf("%s port: link %u, hot-plug pin %u, DDC line %u; %s%s\n", port.displayPort ? "DisplayPort" : "HDMI", port.phy, port.hpd + 1,
           port.ddc + 1, there ? "a monitor is connected" : "no monitor",
           !there || !port.displayPort ? "" : port.dp ? ", by DisplayPort" : ", by a passive adapter");
    windfall::DpSink sink;
    if (port.dp && windfall::dp_read_sink(aux_channel(g, port), sink)) {
        printf("DisplayPort %u.%u, %u lanes at %.2f Gbit/s: up to %u MHz\n", sink.revision >> 4, sink.revision & 15, sink.lanes,
               sink.rate * 0.27, windfall::dp_capacity(sink.rate, sink.lanes) / 1000);
        if (sink.adapter) printf("It is an adapter%s%s\n", sink.hdmi ? " to HDMI" : "", sink.monitor ? "" : " without a monitor");
        if (sink.adapterClock) printf("The adapter takes up to %u MHz\n", sink.adapterClock / 1000);
        bool answered;
        printf("The link is %s\n", windfall::dp_link_ok(aux_channel(g, port), answered) ? "trained" : "not trained");
    }
    windfall::Monitor m;
    std::vector<uint8_t> e;
    const bool ok = read_monitor(g, port, m, e);
    for (size_t i = 0; i < e.size(); ++i) printf("%02x%s", e[i], i % 32 == 31 ? "\n" : "");
    if (!ok) return 1;
    printf("%s: %s, up to %u MHz%s%s\nModes (* the preferred one):\n", m.name[0] ? m.name : "Unnamed", m.hdmi ? "HDMI" : "DVI",
           m.maxClock / 1000, m.scdc ? ", scrambling" : "", m.pcm ? ", sound" : "");
    for (const windfall::Mode &a : usable_modes(m))
        printf("  %ux%u@%u%s  (%.2f MHz, %.2f Hz)\n", a.hdisplay, a.vdisplay, (a.millihertz() + 500) / 1000,
               a.clock == m.modes[0].clock && a.htotal == m.modes[0].htotal ? " *" : "", a.clock / 1000.0,
               a.millihertz() / 1000.0);
    return 0;
}

// What desk-auto.sh reads of `info`, and the picture for a mirror outside the kernel (gfx10.hpp).
int display_port(const Bus &bus, const Gfx10Vbios &vbios) {
    Gpu g(bus);
    Port port{};
    if (!open_gpu(g, false) || !open_port(g, vbios, port)) return 1;
    const bool there = monitor_there(g, port);
    uint32_t index = 0; // among the VBIOS's: desk-auto.sh sets the mode again when the monitor moves to another one
    for (const Port &p : list_ports(vbios)) {
        if (p.phy == port.phy) break;
        ++index;
    }
    printf("Connector %u: %s, link %u, DDC line %u, HPD %u%s\n    HPD pin %s\n", index, port.displayPort ? "DisplayPort" : "HDMI", port.phy, port.ddc + 1, port.hpd + 1,
           there ? ", monitor present" : "", there ? "HIGH" : "low");
    bool answered;
    if (port.dp) printf("    DisplayPort link %s\n", windfall::dp_link_ok(aux_channel(g, port), answered) ? "trained" : "not trained");
    else if (there && !port_is_fed(g, port)) printf("    HDMI link not sent\n"); // the card still sends to the last monitor
    return 0;
}

// A number for the monitor on the link in use, the same each time; 0 without one
uint32_t monitor_id(const Bus &bus, const Gfx10Vbios &vbios) {
    Gpu g(bus);
    Port port{};
    uint8_t edid[128];
    if (!open_gpu(g, false) || !open_port(g, vbios, port) || !read_edid(g, port, 0, edid) || !windfall::edid_block_ok(edid)) return 0;
    return windfall::edid_hash(edid);
}

Gfx10Screen screen_of(const Gpu &g, uint32_t pipe, uint32_t hpd) {
    const uint32_t size = g.rd(DCN_REG(HUBP, DCSURF_PRI_VIEWPORT_DIMENSION, pipe));
    const auto active = [&](uint32_t startEnd) { return (startEnd & 0x7fff) - (startEnd >> 16 & 0x7fff); };
    return {pipe, hpd, size & 0xffff, size >> 16, (g.rd(DCN_REG(HUBPREQ, DCSURF_SURFACE_PITCH, pipe)) & 0x3fff) + DCN32,
           active(g.rd(DCN_REG(OTG, OTG_H_BLANK_START_END, pipe))), active(g.rd(DCN_REG(OTG, OTG_V_BLANK_START_END, pipe))),
           g.rd(DCN_REG(HUBPREQ, REF_FREQ_TO_PIX_FREQ, pipe)) >> 3, // from 2.19
           g.mc(kScanout), uint64_t(g.rd(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, pipe))) << 32 |
                               g.rd(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, pipe))};
}
bool screen(const Bus &bus, const Gfx10Vbios &vbios, Gfx10Screen &out) {
    Gpu g(bus);
    Port port{};
    if (!open_gpu(g, false) || !open_port(g, vbios, port)) return false;
    uint32_t pipe = 0;
    while (pipe < kPipes && !(g.rd(DCN_REG(OTG, OTG_CONTROL, pipe)) >> 16 & 1)) ++pipe; // OTG_CURRENT_MASTER_EN_STATE
    if (pipe == kPipes) return printf("The card shows no picture: run 'modeset' first\n"), false;
    out = screen_of(g, pipe, port.hpd);
    if (out.width && out.height && out.pitch >= out.width) return true;
    printf("The card's picture has an odd size: %ux%u, pitch %u\n", out.width, out.height, out.pitch);
    return false;
}

void screen_flip(const Bus &bus, const Gfx10Screen &s, uint64_t mc) {
    const Gpu g(bus);
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, s.pipe), uint32_t(mc >> 32)); // the low half latches both
    g.wr(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, s.pipe), uint32_t(mc));
}

bool screen_flip_pending(const Bus &bus, const Gfx10Screen &s) { // hubp2_is_flip_pending
    const Gpu g(bus);
    return (g.rd(DCN_REG(HUBPREQ, DCSURF_FLIP_CONTROL, s.pipe)) >> 8 & 1) || // SURFACE_FLIP_PENDING
           g.rd(DCN_REG(HUBPREQ, DCSURF_SURFACE_EARLIEST_INUSE, s.pipe)) !=
               g.rd(DCN_REG(HUBPREQ, DCSURF_PRIMARY_SURFACE_ADDRESS, s.pipe));
}

bool screen_frame(const Bus &bus, Gfx10Screen &s, uint32_t w, uint32_t h) {
    const Gpu g(bus);
    windfall::Mode m{};
    m.hdisplay = uint16_t(s.modeWidth), m.vdisplay = uint16_t(s.modeHeight);
    if (!set_frame(g, s.pipe, m, w, h)) return false;
    s.width = w, s.height = h, s.pitch = (w + 63) & ~63u;
    return true;
}

// The values of kernel/windfall_accel.cpp's hw_cursor, after dcn20_hubp.c and dcn20_dpp.c, and dcn401_hubp.c.
#if DCN41
#define regCNVC_CUR0_CURSOR0_CONTROL regCM_CUR0_CURSOR0_CONTROL // the same register under another name
#define regCNVC_CUR0_CURSOR0_CONTROL_BASE_IDX regCM_CUR0_CURSOR0_CONTROL_BASE_IDX
#define regCNVC_CUR1_CURSOR0_CONTROL regCM_CUR1_CURSOR0_CONTROL
#endif
void screen_cursor(const Bus &bus, const Gfx10Screen &s, uint64_t mc, int32_t x, int32_t y) {
    const Gpu g(bus);
#define CURSOR(name) (REG(DMU, CURSOR0_0_##name) + s.pipe * (OFFSET(CURSOR0_1_CURSOR_CONTROL) - OFFSET(CURSOR0_0_CURSOR_CONTROL)))
    // CURSOR_ENABLE, premultiplied, 128 pixels a row, CURSOR_LINES_PER_CHUNK; on Navi 32 CURSOR_REQ_MODE, as Linux leaves it
    constexpr uint32_t on = 1u | uint32_t(DCN32) << 2 | 2u << 8 | 1u << 16 | 3u << 24, mode = 7u << 4, premultiplied = 2u << 4;
    constexpr int32_t last = int32_t(kGfx10CursorSide) - 1;
    const uint32_t blend = DCN_REG(CNVC_CUR, CURSOR0_CONTROL, s.pipe);
    if (!mc) {
        g.wr(CURSOR(CURSOR_CONTROL), on & ~1u);
        g.wr(blend, g.rd(blend) & ~1u);
        return;
    }
    // The position is unsigned: a cursor past the left or top edge moves its hot spot instead
    const uint32_t hx = uint32_t(std::clamp(-x, 0, last)), hy = uint32_t(std::clamp(-y, 0, last));
    const uint32_t px = uint32_t(std::max(x, 0)), py = uint32_t(std::max(y, 0));
    g.wr(CURSOR(CURSOR_SURFACE_ADDRESS_HIGH), uint32_t(mc >> 32));
    g.wr(CURSOR(CURSOR_SURFACE_ADDRESS), uint32_t(mc));
    g.wr(CURSOR(CURSOR_SIZE), kGfx10CursorSide << 16 | kGfx10CursorSide);
    g.wr(DCN_REG(HUBPREQ, CURSOR_SETTINGS, s.pipe), 3u << 8); // CURSOR0_CHUNK_HDL_ADJUST
#if DCN41 // it draws the cursor behind the scaler, on the monitor's own pixels
    const uint32_t start = g.rd(DCN_REG(DSCL, RECOUT_START, s.pipe)), size = g.rd(DCN_REG(DSCL, RECOUT_SIZE, s.pipe));
    const uint32_t shownW = size & 0xffff, shownH = size >> 16;
    const uint32_t twice = 2 * shownW >= 3 * s.width ? 1u << 4 : 0; // CURSOR_2X_MAGNIFY
    g.wr(CURSOR(CURSOR_POSITION), (px * shownW / s.width + (start & 0xffff)) << 15 | (py * shownH / s.height + (start >> 16)));
#else
    constexpr uint32_t twice = 0;
    g.wr(CURSOR(CURSOR_POSITION), px << 16 | py);
#endif
    g.wr(CURSOR(CURSOR_HOT_SPOT), hx << 16 | hy);
    const uint32_t wide = std::min(s.modeWidth, s.width * s.modeHeight / s.height); // the picture on the monitor
    g.wr(CURSOR(CURSOR_DST_OFFSET), uint32_t(uint64_t(px) * wide / s.width * s.hubPerPixel >> 16));
    g.wr(blend, (g.rd(blend) & ~mode) | premultiplied | 1u);
    g.wr(CURSOR(CURSOR_CONTROL), on | twice);
#undef CURSOR
}

bool screen_plugged(const Bus &bus, const Gfx10Screen &s) {
    const Gpu g(bus);
    return g.rd(DCN_REG(HPD, DC_HPD_INT_STATUS, s.hpd)) >> 1 & 1;
}

// Whether the link that shows the picture has a monitor. Read only, and without the sound endpoint's index register:
// another process may be setting a mode.
bool sound_connected(const Bus &bus, bool &dp) {
    static bool opened = false;
    Gpu g(bus);
    Port port{};
    if (!opened && !(opened = open_gpu(g, false))) return false;
    const int sound = sound_front(g); // with several monitors one has the sound
    bool found = false;
    for (uint32_t pipe = 0; pipe < kPipes && !found; ++pipe)
        found = link_in_use(g, pipe, port) && (sound < 0 || (DCN41 ? port.phy : pipe) == uint32_t(sound));
    if (!found) return false;
    dp = port.dp;
    return monitor_there(g, port);
}

#include "navi_heads.inc"

#if !DCN32
int display_link(const Bus &bus, const char *fwDir, const Gfx10Vbios &vbios, bool on) {
    Gpu g(bus);
    Port port{};
    if (!open_gpu(g, false) || !open_port(g, vbios, port) || !start_dmub(g, fwDir, vbios)) return 1;
    if (port.dp) return printf("This only switches HDMI\n"), 1;
    constexpr uint32_t kHz = 148500; // CEA-861 1920x1080 at 60 Hz, UEFI's mode
    const uint32_t otg = REG(DMU, OTG0_OTG_CONTROL);
    bool ok;
    if (on) {
        ok = set_pixel_clock(g, port, kHz);
        g.wr(otg, g.rd(otg) | 1u); // OTG_MASTER_EN
        ok = ok && set_up_encoder(g, port, kHz) && transmitter(g, port, true, kHz);
    } else {
        ok = transmitter(g, port, false, 0);
        g.wr(otg, g.rd(otg) & ~1u);
    }
    sleep_us(100000);
    print_display(g, on ? "with the link on" : "with the link off");
    return ok ? 0 : 1;
}
#endif
