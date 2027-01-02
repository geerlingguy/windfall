// SPDX-License-Identifier: MIT
#include "display.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

namespace windfall::intel {

namespace {
// Of the whole engine
constexpr uint32_t CPU_VGACNTRL = 0x41000, SKL_FUSE_STATUS = 0x42000, CHICKEN_MISC_2 = 0x42084, DE_MISC_PMDEMAND_0 = 0x45230, DE_MISC_PMDEMAND_1 = 0x45234;
constexpr uint32_t HSW_PWR_WELL_CTL2 = 0x45404, DC_STATE_EN = 0x45504, MTL_LATENCY = 0x45780, CDCLK_CTL = 0x46000, CDCLK_SQUASH_CTL = 0x46008;
constexpr uint32_t BXT_DE_PLL_ENABLE = 0x46070, HSW_NDE_RSTWRN_OPT = 0x46408, GEN12_DCPR_STATUS_1 = 0x46440, MBUS_CTL = 0x4438c;
constexpr uint32_t SOUTH_CHICKEN1 = 0xc2000, SDEISR = 0xc4000, SHOTPLUG_CTL_DDI = 0xc4030, SHOTPLUG_CTL_TC = 0xc4034, SHPD_FILTER_CNT = 0xc4038;
constexpr uint32_t kDbufSlices[] = {0x45008, 0x44fe8, 0x44300, 0x44304}; // DBUF_CTL_S
constexpr uint32_t GMBUS0 = 0xc5100, GMBUS1 = 0xc5104, GMBUS2 = 0xc5108, GMBUS3 = 0xc510c, GMBUS4 = 0xc5110;
constexpr uint32_t PRIMARY_SPI_TRIGGER = 0x102040, PRIMARY_SPI_ADDRESS = 0x102080, PRIMARY_SPI_REGIONID = 0x102084, SPI_STATIC_REGIONS = 0x102090, OROM_OFFSET = 0x1020c0;
// Of the sound codec: its functions are behind a PCI device of its own, but the display engine tells it which heads have a listener
constexpr uint32_t AUD_PIN_BUF_CTL = 0x48414, AUD_PIN_ELD_CP_VLD = 0x650c0, AUD_TS_CDCLK_M = 0x65ea0, AUD_TS_CDCLK_N = 0x65ea4, AUD_CONFIG_BE = 0x65ef0, AUD_CHICKENBIT = 0x65f10;
constexpr uint32_t AUD_CHICKENBIT_REG3 = 0x65f1c, AUD_CFG = 0x65000, AUD_M_CTS_ENABLE = 0x65028; // the last two: +0x100 for each head
constexpr uint32_t kGgttEntries = 8 << 20, kPage = 4096;

// Of a pipe or transcoder: +0x1000 for each
constexpr uint32_t HTOTAL = 0x60000, HBLANK = 0x60004, HSYNC = 0x60008, VTOTAL = 0x6000c, VBLANK = 0x60010, VSYNC = 0x60014, PIPESRC = 0x6001c, VSYNCSHIFT = 0x60028;
constexpr uint32_t TRANS_MULT = 0x6002c, DATA_M1 = 0x60030, DATA_N1 = 0x60034, LINK_M1 = 0x60040, LINK_N1 = 0x60044, SET_CONTEXT_LATENCY = 0x6007c;
constexpr uint32_t DIP_CTL = 0x60200, DIP_GCP = 0x60210, DIP_AVI = 0x60220, DDI_FUNC_CTL = 0x60400, DDI_FUNC_CTL2 = 0x60404, MSA_MISC = 0x60410, VRR_CTL = 0x60420;
constexpr uint32_t CHICKEN_TRANS = 0x604e0, DP_TP_CTL = 0x60540, DP_TP_STATUS = 0x60544, PS_CTRL = 0x68180, PS_WIN_POS = 0x68170, PS_WIN_SZ = 0x68174, PS_VPHASE = 0x68188, PS_HPHASE = 0x68194;
constexpr uint32_t PIPEDSL = 0x70000, TRANSCONF = 0x70008, PIPE_MISC = 0x70030, PIPE_CHICKEN = 0x70038, MBUS_DBOX_CTL = 0x7003c, FRMCOUNT = 0x70040;
constexpr uint32_t CURCNTR = 0x70080, CURBASE = 0x70084, CURPOS = 0x70088, CUR_FBC_CTL = 0x700a0, CUR_WM = 0x70140, CUR_WM_TRANS = 0x70168, CUR_BUF_CFG = 0x7017c;
constexpr uint32_t PLANE_CTL = 0x70180, PLANE_STRIDE = 0x70188, PLANE_POS = 0x7018c, PLANE_SIZE = 0x70190, PLANE_KEYVAL = 0x70194, PLANE_KEYMSK = 0x70198, PLANE_SURF = 0x7019c;
constexpr uint32_t PLANE_KEYMAX = 0x701a0, PLANE_OFFSET = 0x701a4, PLANE_SURFLIVE = 0x701ac, PLANE_CUS_CTL = 0x701c8, PLANE_COLOR_CTL = 0x701cc, PLANE_WM = 0x70240, PLANE_WM_TRANS = 0x70268, PLANE_BUF_CFG = 0x7027c;
constexpr uint32_t GAMMA_MODE = 0x4a480, PIPE_CSC_MODE = 0x49028, SKL_BOTTOM_COLOR = 0x70034;
constexpr uint32_t pipe(uint32_t reg, uint32_t head) { return reg + head * 0x1000; }
constexpr uint32_t color(uint32_t reg, uint32_t head) { return reg + head * (reg == GAMMA_MODE ? 0x800 : 0x100); }
constexpr uint32_t linetime(uint32_t head) { return 0x45270 + head * 4; }
constexpr uint32_t pipe_imr(uint32_t head) { return 0x44404 + head * 0x10; } // GEN8_DE_PIPE_IMR; the next one is _IIR
constexpr uint32_t clock_select(uint32_t head) { return 0x46140 + head * 4; }

// Of a port
constexpr uint32_t port_reg(uint32_t port, uint32_t a, uint32_t tc) { return port ? tc + (port - 1) * 0x200 : a; }
constexpr uint32_t buf1(uint32_t p) { return port_reg(p, 0x64004, 0x16f200); } // XELPDP_PORT_BUF_CTL1
constexpr uint32_t buf2(uint32_t p) { return buf1(p) + 4; }
constexpr uint32_t buf3(uint32_t p) { return buf1(p) + 8; }
constexpr uint32_t aux_ctl(uint32_t c) { return port_reg(c, 0x64010, 0x16f210); }
constexpr uint32_t to_phy(uint32_t p, uint32_t lane) { return port_reg(p, 0x64040, 0x16f240) + lane * 4; }
constexpr uint32_t from_phy(uint32_t p, uint32_t lane) { return to_phy(p, lane) + 8; }
constexpr uint32_t phy_timer(uint32_t p, uint32_t lane) { return port_reg(p, 0x640d8, 0x16f258) + lane * 4; }
constexpr uint32_t port_clock(uint32_t p) { return port_reg(p, 0x640e0, 0x16f260); }
constexpr uint32_t buf_ctl(uint32_t p) { return p ? 0x64300 + (p - 1) * 0x100 : 0x64000; } // DDI_BUF_CTL
constexpr uint32_t valid_freq(uint32_t p) { return buf_ctl(p) + 0x30; }
constexpr uint32_t ddi(uint32_t p) { return p ? p + 2 : 0; }  // enum port: TC1 is the fourth
constexpr uint32_t phy(uint32_t p) { return p ? p + 4 : 0; }  // enum phy: TC1 has PHY F

std::string port_name(uint32_t p) { return p ? "TC" + std::to_string(p) : "A"; }

constexpr uint32_t kEnable = 1u << 31;
constexpr uint32_t kDviMax = 165000, kUnscrambledMax = 340000, kHdmiMax = 600000; // kHz
constexpr uint32_t kDotMax = 1305600; // twice CDCLK
constexpr uint32_t kCdclk = 652800;
constexpr uint8_t kScdc = 0x54;

// mtl_c20_trans_dp14 and mtl_c20_trans_hdmi: swing, and the emphasis before and after
constexpr uint8_t kDpLevels[10][3] = {{20, 0, 0}, {24, 0, 4}, {30, 0, 9}, {34, 0, 14}, {29, 0, 0}, {34, 0, 5}, {38, 0, 10}, {36, 0, 0}, {40, 0, 6}, {48, 0, 0}};
constexpr uint8_t kHdmiLevel[3] = {48, 0, 0};
} // namespace

// ---- registers

void Display::update(uint32_t reg, uint32_t clear, uint32_t set) { bus_.wr32(reg, (bus_.rd32(reg) & ~clear) | set); }
bool Display::wait(uint32_t reg, uint32_t mask, uint32_t want, uint32_t us) {
    for (const uint64_t begin = bus_.now_us();;) {
        const bool late = bus_.now_us() - begin > us; // one more look after the time
        if ((bus_.rd32(reg) & mask) == want) return true;
        if (late) return false;
        bus_.delay_us(us > 1000 ? 20 : 1);
    }
}
void Display::must(uint32_t reg, uint32_t mask, uint32_t want, uint32_t us, const char *what) {
    if (!wait(reg, mask, want, us)) fail("%s (register 0x%x is 0x%08x)", what, reg, bus_.rd32(reg));
}

// ---- the whole engine

void Display::power(uint32_t well) { // hsw_power_well_enable
    update(HSW_PWR_WELL_CTL2, 0, 2u << 2 * well);
    must(HSW_PWR_WELL_CTL2, 1u << 2 * well, 1u << 2 * well, 2000, "a power well of the display engine stays off");
    must(SKL_FUSE_STATUS, 1u << (26 - well), 1u << (26 - well), 2000, "a part of the display engine gets no power");
}

// Asks the power controller for all that the engine may need, once: memory speed, voltage, and every pipe, link and slice
void Display::demand() { // intel_pmdemand_program_params
    must(DE_MISC_PMDEMAND_1, kEnable, 0, 10000, "the card's power controller is busy with the display");
    must(GEN12_DCPR_STATUS_1, 1u << 26, 0, 10000, "the card's power controller is busy with the display");
    bus_.wr32(DE_MISC_PMDEMAND_0, 0xffffu << 16 | 3u << 12 | 0u << 8 | 3u << 6 | 3u << 4 | 4);
    const uint32_t clocks = (kCdclk + 999) / 1000 << 20 | 810u << 8 | 7u << 4 | 5;
    bus_.wr32(DE_MISC_PMDEMAND_1, clocks);
    bus_.wr32(DE_MISC_PMDEMAND_1, clocks | kEnable);
    must(DE_MISC_PMDEMAND_1, kEnable, 0, 20000, "the card's power controller doesn't answer the display");
}

void Display::start() { // icl_display_core_init
    bus_.wr32(DC_STATE_EN, 0);
    update(HSW_NDE_RSTWRN_OPT, 0, 0x50);
    must(SKL_FUSE_STATUS, 1u << 27, 1u << 27, 2000, "the display engine has no power");
    power(0);
    update(DC_STATE_EN, 0x300000, 0);
    if ((bus_.rd32(BXT_DE_PLL_ENABLE) & 0xc00000ff) != (0xc0000000 | 34) || !(bus_.rd32(CDCLK_SQUASH_CTL) & kEnable)) { // bxt_set_cdclk: 38.4 MHz * 34 / 2
        bus_.wr32(CDCLK_SQUASH_CTL, 0);
        update(BXT_DE_PLL_ENABLE, kEnable, 0);
        must(BXT_DE_PLL_ENABLE, 1u << 30, 0, 1000, "the display engine's clock doesn't stop");
        bus_.wr32(BXT_DE_PLL_ENABLE, 34);
        bus_.wr32(BXT_DE_PLL_ENABLE, kEnable | 34);
        must(BXT_DE_PLL_ENABLE, 1u << 30, 1u << 30, 1000, "the display engine's clock doesn't start");
        bus_.wr32(CDCLK_SQUASH_CTL, 0x8f00ffff);
        bus_.wr32(CDCLK_CTL, 7u << 19 | ((kCdclk - 1000) + 250) / 500);
    }
    demand();
    for (const uint32_t slice : kDbufSlices) update(slice, 0, kEnable);
    for (const uint32_t slice : kDbufSlices) must(slice, 1u << 30, 1u << 30, 100, "the display engine's buffer gets no power");
    update(CHICKEN_MISC_2, 1u << 27, 1);
    power(1); // and the four pipes
    for (uint32_t head = 0; head < kHeads; head++) power(5 + head);
    // The sound codec: intel_audio_cdclk_change_post and intel_audio_component_get_power. Its wake signal stays on, because
    // the program that plays sound resets the controller whenever it likes
    bus_.wr32(AUD_TS_CDCLK_N, kCdclk * 60 / 24000);
    bus_.wr32(AUD_TS_CDCLK_M, kEnable | 60);
    update(AUD_PIN_BUF_CTL, 0, kEnable);
    update(AUD_CHICKENBIT, 1u << 15, 0);
    bus_.delay_us(1000);
    update(AUD_CHICKENBIT, 0, 1u << 15);
    if (!(bus_.rd32(CPU_VGACNTRL) & kEnable)) bus_.wr32(CPU_VGACNTRL, kEnable); // VGA_DISP_DISABLE
    read_table();
    for (uint32_t head = 0; head < kHeads; head++) { // whatever a driver before this one left on
        const uint32_t f = bus_.rd32(pipe(DDI_FUNC_CTL, head)), at = f >> 27 & 15;
        heads_[head] = {};
        if (!(bus_.rd32(pipe(TRANSCONF, head)) & kEnable) && !(f & kEnable)) continue;
        heads_[head].port = at == 1 ? 0 : at >= 4 && at <= 7 ? int(at - 3) : -1;
        heads_[head].hdmi = (f >> 24 & 7) < 2;
        hide(head);
    }
    for (uint32_t p = 0; p < kPorts; p++)
        if (bus_.rd32(port_clock(p)) & kEnable) pll_off(p);
    update(MBUS_CTL, 0xc0000000 | 7u << 26, 7u << 26); // two halves with two slices each
    bus_.wr32(SHPD_FILTER_CNT, 0xf8); // mtp_hpd_irq_setup
    update(SOUTH_CHICKEN1, 0, 0x1f838000);
    update(SHOTPLUG_CTL_DDI, 0, 8);
    update(SHOTPLUG_CTL_TC, 0, 0x8888);
    bus_.wr32(GMBUS0, 0), bus_.wr32(GMBUS4, 0);
    bus_.delay_us(20000); // the filter, and a monitor's answer
}

void Display::stop() {
    for (uint32_t head = 0; head < kHeads; head++) hide(head);
}

// The table in the card's ROM that says which ports have connectors, and how they are wired (intel_bios.c). Without one: all ports
void Display::read_table() {
    for (uint32_t p = 0; p < kPorts; p++) ports_[p] = {true, false, true, true, p, p ? p + 8 : 1};
    const uint32_t rom = bus_.rd32(OROM_OFFSET) & 0x1f0000;
    bus_.wr32(PRIMARY_SPI_REGIONID, bus_.rd32(SPI_STATIC_REGIONS) & 0xff);
    const auto word = [&](uint32_t at) { return bus_.wr32(PRIMARY_SPI_ADDRESS, rom + at), bus_.rd32(PRIMARY_SPI_TRIGGER); };
    uint32_t at = 0;
    constexpr uint32_t kSize = 0x200000;
    while (at < kSize && word(at) != 0x54425624) at += 4; // "$VBT"
    if (at >= kSize) return void(printf("the card's ROM has no display table: trying all ports\n"));
    std::vector<uint8_t> b(std::min<uint32_t>(word(at + 24) & 0xffff, kSize - at) & ~3u);
    for (uint32_t i = 0; i < b.size(); i += 4) {
        const uint32_t v = word(at + i);
        memcpy(&b[i], &v, 4);
    }
    const auto u16 = [&](size_t i) { return i + 2 <= b.size() ? uint32_t(b[i] | b[i + 1] << 8) : 0; };
    const size_t bdb = b.size() >= 32 ? u16(28) | u16(30) << 16 : 0;
    if (!bdb || bdb + 22 > b.size()) return void(printf("the card's display table can't be read: trying all ports\n"));
    Port found[kPorts];
    bool any = false;
    const size_t end = std::min<size_t>(b.size(), bdb + u16(bdb + 20));
    for (size_t i = bdb + u16(bdb + 18); i + 3 <= end; i += 3 + u16(i + 1)) {
        if (b[i] != 2) continue; // BDB_GENERAL_DEFINITIONS
        const size_t last = std::min<size_t>(end, i + 3 + u16(i + 1)), each = i + 8 <= last ? b[i + 7] : 0;
        for (size_t c = i + 8; each >= 27 && c + each <= last; c += each) { // child_device_config
            const uint32_t type = u16(c + 2);
            if (!type) continue;
            static constexpr int8_t kPortOf[] = {0, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, -1, -1, 1, 1, 2, 2, 3, 3, 4, 4}; // xelpd_port_mapping
            const int p = b[c + 16] < sizeof kPortOf ? kPortOf[b[c + 16]] : -1;
            if (p < 0 || found[p].there) continue;
            Port &o = found[p];
            o = {true, bool(b[c + 23] & 2), bool(type & 4), (type & 0x10) && !(type & 0x800), uint32_t(p), uint32_t(p ? p + 8 : 1)};
            const uint8_t aux = b[c + 25], pin = b[c + 19];
            if (aux == 0x40) o.aux = 0;
            else if (aux >= 0x60 && aux <= 0x90) o.aux = (aux >> 4) - 5;
            if (pin == 1) o.pin = 1;
            else if (pin >= 3 && pin <= 6) o.pin = pin + 6;
            any = true;
        }
    }
    if (!any) return void(printf("the card's display table names no port: trying all\n"));
    std::copy(found, found + kPorts, ports_);
    for (uint32_t p = 0; p < kPorts; p++)
        if (const Port &o = ports_[p]; o.there) printf("port %s:%s%s%s, AUX %u, DDC pin %u\n", port_name(p).c_str(), o.dp ? " DisplayPort" : "", o.hdmi ? " HDMI" : "", o.reversed ? ", lanes reversed" : "", o.aux, o.pin);
}

// ---- monitors

uint32_t Display::present() { // mtp_hotplug: the live state
    const uint32_t v = bus_.rd32(SDEISR);
    uint32_t ids = (v >> 16 & 1) | (v >> 24 & 15) << 1;
    for (uint32_t p = 0; p < kPorts; p++)
        if (!ports_[p].there) ids &= ~(1u << p);
    return ids;
}
bool Display::connected(const Output &o) { return present() & o.id; }
uint32_t Display::changed(uint32_t head) {
    const uint32_t now = present(), before = heads_[head].present == ~0u ? now : heads_[head].present;
    heads_[head].present = now;
    return now ^ before;
}

DpReply Display::aux_send(uint32_t port, uint8_t command, uint32_t address, uint8_t *data, uint32_t length) { // intel_dp_aux_xfer
    const uint32_t at = aux_ctl(ports_[port].aux), bit = 1u << ports_[port].aux;
    if (!(auxPower_ & bit)) {
        update(at, 0, 1u << 19);
        bus_.delay_us(1000);
        auxPower_ |= bit;
    }
    if (!wait(at, kEnable, 0, 3000)) return {};
    const bool reads = command & 0x10;
    uint8_t m[20] = {uint8_t(command | (address >> 16 & 15)), uint8_t(address >> 8), uint8_t(address), uint8_t(length ? length - 1 : 0)};
    if (!reads && length) memcpy(m + 4, data, length);
    const uint32_t bytes = (length ? 4 : 3) + (reads ? 0 : length);
    for (uint32_t i = 0; i < bytes; i += 4) bus_.wr32(at + 4 + i, uint32_t(m[i]) << 24 | m[i + 1] << 16 | m[i + 2] << 8 | m[i + 3]);
    constexpr uint32_t kDone = 1u << 30, kTimeout = 1u << 28, kWrong = 1u << 25;
    bus_.wr32(at, kEnable | kDone | 1u << 29 | kTimeout | 3u << 26 | kWrong | bytes << 20 | 1u << 19 | 17u << 5 | 31); // skl_get_aux_send_ctl
    wait(at, kEnable, 0, 10000);
    const uint32_t status = bus_.rd32(at);
    bus_.wr32(at, (status & ~kEnable) | kDone | kTimeout | kWrong);
    const uint32_t got = status >> 20 & 31;
    if (status & (kEnable | kTimeout | kWrong) || !(status & kDone) || !got || got > 20) return {};
    uint8_t r[20];
    for (uint32_t i = 0; i < got; i += 4) {
        const uint32_t v = bus_.rd32(at + 4 + i);
        for (uint32_t k = 0; k < 4; k++) r[i + k] = uint8_t(v >> (24 - 8 * k));
    }
    DpReply reply{true, uint8_t(r[0] >> 4), 0};
    if (reads) reply.bytes = std::min(got - 1, length), memcpy(data, r + 1, reply.bytes);
    return reply;
}
DpChannel Display::channel(uint32_t port) {
    return {[this, port](uint8_t command, uint32_t address, uint8_t *data, uint32_t length) { return aux_send(port, command, address, data, length); }, [this](uint32_t us) { bus_.delay_us(us); }};
}

// One transfer on HDMI's own two wires: `out`, then with a repeated start `in` (do_gmbus_xfer)
bool Display::gmbus(uint32_t port, uint8_t address, const uint8_t *out, uint32_t outBytes, uint8_t *in, uint32_t inBytes) {
    constexpr uint32_t kReady = 1u << 30, kWait = 1u << 25, kIndex = 2u << 25, kStop = 4u << 25, kNak = 1u << 10, kHasData = 1u << 11, kPhase = 1u << 14, kActive = 1u << 9;
    const auto until = [&](uint32_t bit) { // gmbus_wait
        for (const uint64_t begin = bus_.now_us(); bus_.now_us() - begin < 50000; bus_.delay_us(20)) {
            const uint32_t v = bus_.rd32(GMBUS2);
            if (v & kNak) return false;
            if (v & bit) return true;
        }
        return false;
    };
    bool ok = false;
    for (uint32_t attempt = 0; attempt < 2 && !ok; attempt++) { // a passive adapter may miss the first
        bus_.wr32(GMBUS0, ports_[port].pin);
        ok = true;
        uint32_t command = kWait | kReady | uint32_t(address) << 1;
        if (in) {
            if (outBytes) command |= kIndex | uint32_t(out[0]) << 8;
            bus_.wr32(GMBUS1, command | inBytes << 16 | 1);
            for (uint32_t i = 0; ok && i < inBytes; i += 4) {
                if (!(ok = until(kHasData))) break;
                const uint32_t v = bus_.rd32(GMBUS3);
                for (uint32_t k = 0; k < 4 && i + k < inBytes; k++) in[i + k] = uint8_t(v >> 8 * k);
            }
        } else {
            uint32_t v = 0;
            for (uint32_t i = 0; i < outBytes && i < 4; i++) v |= uint32_t(out[i]) << 8 * i;
            bus_.wr32(GMBUS3, v);
            bus_.wr32(GMBUS1, command | outBytes << 16);
        }
        ok = ok && until(kPhase);
        if (ok) bus_.wr32(GMBUS1, kStop | kReady);
        wait(GMBUS2, kActive, 0, 10000);
        if (!ok) bus_.wr32(GMBUS1, kEnable), bus_.wr32(GMBUS1, 0); // GMBUS_SW_CLR_INT
        bus_.wr32(GMBUS0, 0);
    }
    return ok;
}
bool Display::edid_block(uint32_t port, bool dp, uint32_t block, uint8_t *out) {
    if (dp) return dp_read_edid(channel(port), block, out);
    const uint8_t from = uint8_t(block * 128);
    return gmbus(port, 0x50, &from, 1, out, 128);
}

std::string Display::Output::name() const { return port_name(port); }
bool Display::Output::can_send(const Mode &m) const {
    if (m.hdisplay > 5120 || m.clock > kDotMax || m.htotal > 8192 || m.vtotal > 8192) return false;
    if (displayPort) return m.clock <= dp_capacity(sink.rate, sink.lanes) && (!sink.adapterClock || m.clock <= sink.adapterClock);
    return m.clock >= 25175 && m.clock <= std::min(monitor.hdmi ? kHdmiMax : kDviMax, monitor.maxClock);
}

void Display::look(Output &o) {
    const Port &p = ports_[o.port];
    o.connected = present() & o.id;
    if (!o.connected) return;
    for (const bool dp : {true, false}) {
        if (dp ? !p.dp : !p.hdmi) continue;
        if (dp) {
            const DpChannel c = channel(o.port);
            bool there = dp_read_sink(c, o.sink);
            if (!there) dp_write(c, 0x600, uint8_t(1)), bus_.delay_us(2000), there = dp_read_sink(c, o.sink);
            if (!there || (o.sink.adapter && !o.sink.monitor)) continue;
            o.sink.spread = false; // the link's clock is made without
        }
        std::vector<uint8_t> e(128);
        bool ok = false;
        for (uint32_t attempt = 0; attempt < 3 && !ok; attempt++) ok = edid_block(o.port, dp, 0, e.data()) && edid_block_ok(e.data());
        if (!ok) continue;
        for (uint32_t i = 1, n = std::min<uint32_t>(e[126], dp || p.hdmi ? 3 : 0); i <= n && i < 2; i++) { // later ones need another I2C segment
            e.resize(e.size() + 128);
            if (!edid_block(o.port, dp, i, &e[i * 128])) e.resize(e.size() - 128);
        }
        const uint32_t link = !dp ? 0 : o.sink.adapterClock ? std::min(o.sink.adapterClock, dp_capacity(o.sink.rate, o.sink.lanes)) : dp_capacity(o.sink.rate, o.sink.lanes);
        if (!read_monitor(e.data(), e.size(), o.monitor, link)) continue;
        memcpy(o.edid, e.data(), sizeof o.edid);
        o.displayPort = dp, o.monitorKnown = true;
        return;
    }
}
std::vector<Display::Output> Display::outputs(uint32_t leave) {
    std::vector<Output> all;
    for (uint32_t p = 0; p < kPorts; p++) {
        if (!ports_[p].there || leave >> p & 1) continue;
        Output o;
        o.id = 1u << p, o.port = p;
        look(o);
        all.push_back(o);
    }
    return all;
}
bool Display::same_monitor(const Output &o) {
    uint8_t e[128];
    return connected(o) && edid_block(o.port, o.displayPort, 0, e) && !memcmp(e, o.edid, sizeof e);
}
bool Display::lost(const Output &o) {
    if (!o.displayPort || !connected(o)) return false;
    bool answered;
    return !dp_link_ok(channel(o.port), answered) && answered;
}

// ---- the transmitter (intel_cx0_phy.c: C20)

struct Display::Pll {
    uint16_t tx[3], common[4], mpllb[11];
};
Display::Pll Display::dp_pll(uint8_t rate) { // mtl_c20_dp_rbr, _hbr1, _hbr2
    switch (rate) {
    case 0x06: return {{0xbe88, 0x5800, 0}, {0x0500, 5, 0, 0}, {0x50a8, 0x2120, 0xcd9a, 0xbfc1, 0x5ab8, 0x4c34, 0x2000, 1, 0x6000, 0, 0}};
    case 0x0a: return {{0xbe88, 0x4800, 0}, {0x0500, 5, 0, 0}, {0x308c, 0x2110, 0xcc9c, 0xbfc1, 0x4b9a, 0x3f81, 0x2000, 1, 0x5000, 0, 0}};
    case 0x14: return {{0xbe88, 0x4800, 0}, {0x0500, 5, 0, 0}, {0x108c, 0x2108, 0xcc9c, 0xbfc1, 0x4b9a, 0x3f81, 0x2000, 1, 0x5000, 0, 0}};
    }
    fail("no clock for a DisplayPort rate of 0x%02x", rate);
}
Display::Pll Display::hdmi_pll(uint32_t khz) { // intel_c20_compute_hdmi_tmds_pll, with what mtl_c20_hdmi_* have where the two differ
    const uint64_t rate = uint64_t(khz) * 10000;
    const auto log2 = [](uint64_t v) { return uint32_t(std::bit_width(v) - 1); };
    const uint32_t divider = log2(9999999999ull / rate), shift = log2(4999999999ull * 256 / rate);
    const uint64_t vco = (rate << shift) >> 8, multiplier = (vco << 28) / (38400000 >> 4);
    const uint32_t range = vco <= 3000000000ull ? 3 : vco <= 3500000000ull ? 2 : vco <= 4000000000ull ? 1 : 0;
    const uint32_t times = uint32_t(std::min<uint64_t>((vco * 16 + (rate >> 1)) / rate, 255));
    return {{0xbe88, 4u << 13 | 1u << 12 | 8u << 8, 0}, {0x0500, 5, 0, 0},
            {uint16_t(divider << 13 | 2 * uint32_t(multiplier >> 32)), uint16_t(31u << 10 | 1u << 8 | times), uint16_t(range << 14 | 20u << 7 | 6),
             uint16_t(2u << 14 | 124u << 7 | 64), 0, 0, 1u << 13 | 1u << 9, uint16_t(multiplier & 0xffff ? 0xffff : 1), uint16_t(multiplier >> 16), uint16_t(multiplier), 1}};
}

void Display::bus_reset(uint32_t port, uint32_t lane) {
    bus_.wr32(to_phy(port, lane), 1u << 15);
    wait(to_phy(port, lane), 1u << 15, 0, 1000);
    update(from_phy(port, lane), 0, kEnable | 1u << 15); // written back to clear them
}
bool Display::phy_once(uint32_t port, uint32_t lane, uint32_t command, uint8_t *in) {
    const uint32_t type = command >> 27 & 15; // 1: a write, 2: one that is answered, 3: a read
    uint32_t v = 0;
    bool ok = wait(to_phy(port, lane), kEnable, 0, 1000);
    if (ok) {
        bus_.wr32(to_phy(port, lane), kEnable | command);
        if (type != 3) ok = wait(to_phy(port, lane), kEnable, 0, 1000);
        if (ok && type != 1) ok = wait(from_phy(port, lane), kEnable, kEnable, 1000);
        v = bus_.rd32(from_phy(port, lane));
        ok = ok && !(v & 1u << 15) && (type == 1 || (v >> 27 & 15) == (type == 3 ? 4u : 5u));
    }
    if (ok && in) *in = uint8_t(v >> 16);
    if (ok) update(from_phy(port, lane), 0, kEnable | 1u << 15);
    bus_reset(port, lane);
    return ok;
}
uint8_t Display::phy_read(uint32_t port, uint32_t lane, uint16_t address) {
    uint8_t v = 0;
    for (uint32_t i = 0; i < 3; i++)
        if (phy_once(port, lane, 3u << 27 | address, &v)) return v;
    fail("port %u's transmitter doesn't answer (read 0x%03x, lane %u, 0x%08x)", port, address, lane, bus_.rd32(from_phy(port, lane)));
}
void Display::phy_write(uint32_t port, uint32_t lane, uint16_t address, uint8_t value, bool committed) {
    for (uint32_t i = 0; i < 3; i++)
        if (phy_once(port, lane, (committed ? 2u : 1u) << 27 | uint32_t(value) << 16 | address, nullptr)) return;
    fail("port %u's transmitter doesn't answer (write 0x%03x, lane %u, 0x%08x)", port, address, lane, bus_.rd32(from_phy(port, lane)));
}
void Display::phy_update(uint32_t port, uint32_t lanes, uint16_t address, uint8_t clear, uint8_t set) {
    for (uint32_t lane = 0; lane < 2; lane++) {
        if (!(lanes >> lane & 1)) continue;
        const uint8_t old = phy_read(port, lane, address), v = uint8_t((old & ~clear) | set);
        if (v != old) phy_write(port, lane, address, v);
    }
}
void Display::sram_write(uint32_t port, uint16_t address, uint16_t value) { // intel_c20_sram_write, on lane 0
    phy_write(port, 0, 0xc03, uint8_t(address >> 8), false);
    phy_write(port, 0, 0xc02, uint8_t(address), false);
    phy_write(port, 0, 0xc05, uint8_t(value >> 8), false);
    phy_write(port, 0, 0xc04, uint8_t(value), true);
}
void Display::phy_power(uint32_t port, uint32_t state) { // intel_cx0_powerdown_change_sequence
    update(buf2(port), 0xffu << 16, state << 20 | state << 16);
    for (uint32_t lane = 0; lane < 2; lane++)
        if (!wait(to_phy(port, lane), kEnable, 0, 1000)) bus_reset(port, lane);
    update(buf2(port), 0, 3u << 24);
    if (!wait(buf2(port), 3u << 24, 0, 200)) printf("port %u's transmitter doesn't change its power state\n", port);
}

void Display::pll_on(uint32_t port, const Pll &pll, bool dp, uint32_t khz, uint32_t lanes) { // __intel_cx0pll_enable
    const bool reversed = ports_[port].reversed;
    const uint32_t first = reversed ? 1 : 0;
    const auto lane_bit = [](uint32_t bit, uint32_t lane) { return 1u << (bit - 4 * lane); };
    for (uint32_t lane = 0; lane < 2; lane++) update(phy_timer(port, lane), 0xffffff, 0xa000);
    update(buf1(port), 1u << 16 | 1u << 11, reversed ? 1u << 16 : 0);
    update(port_clock(port), 1u << 8 | 1u << 10 | 15u << 12 | 3, (reversed ? 1u << 8 : 0) | 1u << 10 | 8u << 12); // XELPDP_DDI_CLOCK_SELECT_MAXPCLK
    // intel_cx0_phy_lane_reset
    must(buf1(port), 1u << 24, 1u << 24, 1000, "the card's own firmware hasn't started a port's transmitter");
    update(buf2(port), 0, 3u << 30);
    if (!wait(buf2(port), 3u << 28, 3u << 28, 100)) printf("port %u's transmitter doesn't go into reset\n", port);
    update(port_clock(port), lane_bit(29, 0) | lane_bit(29, 1), lane_bit(29, first));
    must(port_clock(port), lane_bit(28, 0) | lane_bit(28, 1), lane_bit(28, first), 200, "a port's transmitter gets no clock");
    phy_power(port, 2);
    update(buf2(port), 15u << 4, 2u << 4);
    update(buf3(port), 0xff0f, 0);
    update(buf2(port), 3u << 30, 0);
    must(buf2(port), 3u << 28, 0, 15000, "a port's transmitter stays in reset");
    phy_power(port, 2);
    // intel_c20_pll_program: into the set of values that isn't in use, then a switch to it
    const bool a = phy_read(port, 0, 0xd00) & 1;
    for (uint32_t i = 0; i < 3; i++) sram_write(port, uint16_t((a ? 0xcf5e : 0xcf5a) - i), pll.tx[i]);
    for (uint32_t i = 0; i < 4; i++) sram_write(port, uint16_t((a ? 0xce8e : 0xce89) - i), pll.common[i]);
    for (uint32_t i = 0; i < 11; i++) sram_write(port, uint16_t((a ? 0xccc2 : 0xccb6) - i), pll.mpllb[i]);
    phy_update(port, 3, 0xd02, 3, 0);
    if (dp) {
        phy_update(port, 3, 0xd00, 0x5e, uint8_t(0x40 | (khz == 162000 ? 0 : khz == 270000 ? 1 : 2) << 1));
    } else {
        phy_update(port, 3, 0xd00, 0xde, 0); // 0x40: DisplayPort
        for (uint32_t lane = 0; lane < 2; lane++) phy_write(port, lane, 0xd01, 0);
    }
    phy_update(port, 3, 0xd00, 1, a ? 0 : 1);
    const uint32_t off = reversed ? 15u >> lanes : 15u << lanes & 15; // intel_cx0_program_phy_lane
    for (uint32_t i = 0; i < 4; i++) phy_update(port, 1u << i / 2, uint16_t(0x402 + i % 2 * 0x200), 0x40, off >> i & 1 ? 0x40 : 0);
    bus_.wr32(valid_freq(port), khz);
    update(port_clock(port), lane_bit(31, 0) | lane_bit(31, 1), lane_bit(31, first));
    must(port_clock(port), lane_bit(30, 0) | lane_bit(30, 1), lane_bit(30, first), 5000, "a port's clock doesn't start");
}
void Display::pll_off(uint32_t port) { // intel_cx0pll_disable
    for (uint32_t lane = 0; lane < 2; lane++) update(phy_timer(port, lane), 0xffffff, 0xa000);
    phy_power(port, port ? 12 : 9);
    update(port_clock(port), 0xaa000000, 0);
    bus_.wr32(valid_freq(port), 0);
    if (!wait(port_clock(port), 0x55000000, 0, 200)) printf("port %u's clock doesn't stop\n", port);
    update(port_clock(port), 15u << 12, 0);
    update(port_clock(port), 1u << 10, 0);
}
void Display::levels(uint32_t port, uint32_t lanes, const uint8_t (&level)[3]) { // intel_cx0_phy_set_signal_levels
    for (uint32_t i = 0; i < lanes; i++) {
        const uint16_t at = uint16_t(0xd80 + ((i / 2) ^ (i % 2)) * 0x10);
        phy_update(port, 1u << i / 2, at, 0x3f, level[1]);
        phy_update(port, 1u << i / 2, uint16_t(at + 1), 0x3f, level[0]);
        phy_update(port, 1u << i / 2, uint16_t(at + 2), 0x3f, level[2]);
    }
    phy_update(port, 3, 0xd71, 0, 5);
}
void Display::buffer_on(uint32_t port, uint32_t lanes, const uint8_t (&level)[3]) {
    update(buf1(port), 0, 1u << 29); // mtl_ddi_enable_d2d
    must(buf1(port), 1u << 28, 1u << 28, 1000, "a port's transmitter isn't connected to the display engine");
    levels(port, lanes, level);
    const uint32_t reversed = ports_[port].reversed ? 1u << 16 : 0;
    update(buf1(port), 7u << 1 | 3u << 18 | 1u << 16, (lanes - 1) << 1 | reversed);
    bus_.wr32(buf_ctl(port), kEnable | (lanes - 1) << 1 | reversed);
    must(buf1(port), 1u << 7, 0, 10000, "a port doesn't start to send");
}
void Display::buffer_off(uint32_t port, uint32_t head) { // intel_ddi_buf_disable
    update(buf_ctl(port), kEnable, 0);
    if (!wait(buf1(port), 1u << 7, 1u << 7, 10000)) printf("port %u doesn't stop sending\n", port);
    update(buf1(port), 1u << 29, 0);
    wait(buf1(port), 1u << 28, 0, 1000);
    update(pipe(DP_TP_CTL, head), kEnable, 0);
}

// ---- pictures

void Display::window(uint64_t vram, uint64_t bytes) {
    constexpr uint64_t kAhead = 168; // pages that the engine may read past a picture's end
    windowAt_ = vram & ~uint64_t(0xffff), windowBytes_ = (vram + bytes - windowAt_ + kPage - 1) & ~uint64_t(kPage - 1);
    if (windowBytes_ > 2ull << 30) fail("too much memory for pictures");
    for (uint64_t at = 0; at < windowBytes_ + kAhead * kPage; at += kPage) { // not cached: PAT 3
        const uint64_t page = windowAt_ + std::min(at, windowBytes_ - kPage);
        bus_.wr64(kGgttEntries + uint32_t((ggtt(windowAt_) + at) / kPage * 8), page | 3ull << 52 | 3);
        if (at / kPage % 1000 == 999) bus_.rd32(SDEISR);
    }
    bus_.rd32(SDEISR);
}
uint32_t Display::ggtt(uint64_t vram) const { // from 1 GiB on, far from the GuC's memory
    if (vram < windowAt_ || vram - windowAt_ >= windowBytes_ || vram & (kPage - 1)) fail("the picture at 0x%llx isn't where pictures are", (unsigned long long)vram);
    return uint32_t((1u << 30) + (vram - windowAt_));
}

uint32_t Display::function(uint32_t port, const Mode &m, bool dp, bool hdmiSink, uint32_t lanes) const { // intel_ddi_transcoder_func_reg_val_get, without the enable bit
    uint32_t v = (ddi(port) + 1) << 27 | (m.nvsync ? 0 : 1u << 17) | (m.nhsync ? 0 : 1u << 16) | (lanes - 1) << 1;
    if (dp) return v | 2u << 24;
    if (m.clock > kUnscrambledMax) v |= 1 | 1u << 4; // scrambled, with a clock of 1/40
    return v | (hdmiSink ? 0 : 1u << 24);
}
void Display::timings(const Mode &m, const Picture &p, uint32_t head) { // intel_set_transcoder_timings, hsw_configure_cpu_transcoder
    const auto two = [](uint32_t low, uint32_t high) { return (low - 1) | (high - 1) << 16; };
    bus_.wr32(pipe(PIPESRC, head), (p.height - 1) | (p.width - 1) << 16);
    bus_.wr32(pipe(PIPE_MISC, head), 1u << 8); // 8 bits, PIPE_MISC_PIXEL_ROUNDING_TRUNC
    bus_.wr32(pipe(VRR_CTL, head), 0);
    bus_.wr32(pipe(SET_CONTEXT_LATENCY, head), 0);
    bus_.wr32(pipe(VSYNCSHIFT, head), 0);
    bus_.wr32(pipe(HTOTAL, head), two(m.hdisplay, m.htotal));
    bus_.wr32(pipe(HBLANK, head), two(m.hdisplay, m.htotal));
    bus_.wr32(pipe(HSYNC, head), two(m.hsync_start, m.hsync_end));
    bus_.wr32(pipe(VTOTAL, head), two(m.vdisplay, m.vtotal));
    bus_.wr32(pipe(VBLANK, head), two(1, m.vtotal));
    bus_.wr32(pipe(VSYNC, head), two(m.vsync_start, m.vsync_end));
    bus_.wr32(pipe(TRANS_MULT, head), 0);
    update(pipe(CHICKEN_TRANS, head), 3u << 27, 0); // framestart_delay 1
    bus_.wr32(pipe(TRANSCONF, head), 0);
}

// How much of its buffer a plane fills before it may let the memory sleep, for each of the memory's latencies (skl_compute_plane_wm).
// A head has one of the four slices, 512 blocks of 512 bytes: 480 for the picture, 32 for the pointer
void Display::watermarks(const Mode &m, const Picture &p, uint32_t head) {
    constexpr uint32_t kPicture = 480, kAll = 512, kBlock = 512;
    const uint32_t first = head == 0 || head == 1 ? 0 : kAll; // A has slice 1, D 2, B 3 and C 4; A and D count from slice 1, B and C from 3
    bus_.wr32(pipe(MBUS_DBOX_CTL, head), 16u << 20 | 1u << 17 | 1u << 16 | 10u << 8 | 2u << 5 | 8);
    bus_.wr32(linetime(head), std::min<uint32_t>((m.htotal * 8000u + m.clock - 1) / m.clock, 0x1ff));
    uint32_t latency[6];
    for (uint32_t i = 0; i < 6; i++) latency[i] = bus_.rd32(MTL_LATENCY + i / 2 * 4) >> i % 2 * 16 & 0x1fff;
    for (uint32_t i = 1; i < 6; i++)
        if (!latency[i]) std::fill(latency + i, latency + 6, 0); // adjust_wm_latency
    if (!latency[0])
        for (uint32_t i = 0; i < 6; i++)
            if (!i || latency[i]) latency[i] += 6;
    const uint64_t rate = m.clock; // kHz
    const uint32_t perLine = (p.width * 4 + kBlock - 1) / kBlock + 1, lineUs = m.htotal * 1000 / m.clock;
    const auto level = [&](uint32_t bytesPerLine, uint32_t us, uint32_t room, uint32_t &blocks) {
        blocks = us < lineUs ? uint32_t((uint64_t(us) * rate * 4 + 1000 * kBlock - 1) / (1000 * kBlock)) + 1
                             : uint32_t((uint64_t(us) * rate + uint64_t(m.htotal) * 1000 - 1) / (uint64_t(m.htotal) * 1000)) * bytesPerLine + 1;
        blocks = std::max(blocks, bytesPerLine) + 1;
        const uint32_t lines = (blocks + bytesPerLine - 1) / bytesPerLine;
        return us && lines < 4096 && blocks + blocks / 10 + 2 <= room ? kEnable | lines << 14 | blocks : 0;
    };
    uint32_t blocks, lowest = 0;
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t v = i < 6 ? level(perLine, latency[i], kPicture, blocks) : 0;
        if (!i) {
            if (!v) fail("%ux%u needs more of the display engine's buffer than a head has", m.hdisplay, m.vdisplay);
            lowest = blocks;
        }
        bus_.wr32(pipe(PLANE_WM, head) + i * 4, v);
        bus_.wr32(pipe(CUR_WM, head) + i * 4, i < 6 ? level(2, latency[i], kAll - kPicture, blocks) : 0);
    }
    const uint32_t change = lowest + 14; // skl_compute_transition_wm
    bus_.wr32(pipe(PLANE_WM_TRANS, head), change + 1 < kPicture ? kEnable | change : 0);
    bus_.wr32(pipe(CUR_WM_TRANS, head), 0);
    bus_.wr32(pipe(PLANE_BUF_CFG, head), first | (first + kPicture - 1) << 16);
    bus_.wr32(pipe(CUR_BUF_CFG, head), (first + kPicture) | (first + kAll - 1) << 16);
}

void Display::packets(const Mode &m, uint32_t head) { // hsw_set_infoframes: the AVI info frame (CTA-861), RGB with the full range of values
    bus_.wr32(pipe(DIP_CTL, head), 0);
    uint8_t p[32] = {0x82, 2, 13, 0, 0, 0x02, 0x08, 0x08};
    for (const CtaMode &c : kCta)
        if (c.mode.clock == m.clock && c.mode.hdisplay == m.hdisplay && c.mode.vdisplay == m.vdisplay && c.mode.htotal == m.htotal && !(m.vdisplay == 2160 && m.clock <= 297000)) p[8] = c.vic;
    uint8_t sum = 0;
    for (const uint8_t v : p) sum = uint8_t(sum + v);
    p[4] = uint8_t(-sum);
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t v;
        memcpy(&v, p + 4 * i, 4);
        bus_.wr32(pipe(DIP_AVI, head) + 4 * i, v);
    }
    bus_.wr32(pipe(DIP_GCP, head), 0);
    bus_.wr32(pipe(DIP_CTL, head), 1u << 16 | 1u << 12);
}
void Display::scrambling(uint32_t port, bool on) { // both ends or neither
    const uint8_t source[] = {0x02, 1}, config[] = {0x20, uint8_t(on ? 3 : 0)};
    const bool ok = gmbus(port, kScdc, source, 2, nullptr, 0) && gmbus(port, kScdc, config, 2, nullptr, 0);
    if (!ok && on) printf("the monitor doesn't take the scrambled signal's setting\n");
}

// A passive adapter from DisplayPort to HDMI may have a switch for its output, on the monitor's own wires (VESA's dual-mode standard, type 2)
void Display::adapter_output(uint32_t port, bool on) {
    const uint8_t want[] = {0x20, uint8_t(on ? 0 : 1)};
    for (uint32_t i = 0; i < 3; i++) {
        uint8_t is = 0xff;
        if (!gmbus(port, 0x40, want, 2, nullptr, 0)) return; // none, or one without a switch
        if (gmbus(port, 0x40, want, 1, &is, 1) && is == want[1]) return void(printf("port %u: the adapter's output is %s\n", port, on ? "on" : "off"));
    }
    printf("port %u: the adapter's output doesn't change\n", port);
}

void Display::frame(uint32_t head) { // waits for the next one
    const uint32_t was = bus_.rd32(pipe(FRMCOUNT, head));
    for (uint32_t i = 0; i < 50 && bus_.rd32(pipe(FRMCOUNT, head)) == was; i++) bus_.delay_us(1000);
}

void Display::begin_sound(const Mode &m, uint32_t head) { // hsw_audio_codec_enable
    const uint32_t config = AUD_CFG + head * 0x100, presence = 4u << 4 * head;
    if (!heads_[head].hdmi) update(AUD_CONFIG_BE, 0, 1u << (24 + head));
    update(AUD_CHICKENBIT_REG3, 0, 1u << 18); // Wa_14020863754: else the blank part of a line may be too short for it
    update(AUD_PIN_ELD_CP_VLD, 0, presence);
    frame(head);
    update(AUD_PIN_ELD_CP_VLD, 1u << 4 * head, 0); // there is no ELD in the card: windfall-amdgpu learns the monitor's name from us
    if (heads_[head].hdmi) { // the time stamps come from the pixel clock
        static constexpr uint32_t kClocks[] = {25175, 25200, 27000, 27027, 54000, 54054, 74176, 74250, 148352, 148500, 296703, 297000, 593407, 594000};
        uint32_t which = 1;
        for (uint32_t i = 0; i < std::size(kClocks); i++)
            if (m.clock == kClocks[i]) which = i;
        update(config, 1u << 29 | 1u << 28 | 15u << 16, which << 16);
        update(AUD_M_CTS_ENABLE + head * 0x100, 3u << 20, 0);
    } else {
        update(config, 1u << 28 | 0xffu << 20 | 15u << 16 | 0xfffu << 4, 1u << 29);
    }
    heads_[head].sound = true;
}
void Display::end_sound(uint32_t head) { // hsw_audio_codec_disable
    if (!std::exchange(heads_[head].sound, false)) return;
    update(AUD_CFG + head * 0x100, 1u << 29 | 0xffu << 20 | 0xfffu << 4, 1u << 28 | (heads_[head].hdmi ? 0 : 1u << 29));
    update(AUD_PIN_ELD_CP_VLD, 1u << 4 * head, 0);
    frame(head), frame(head);
    update(AUD_PIN_ELD_CP_VLD, 4u << 4 * head, 0);
    bool any = false;
    for (const Head &h : heads_) any |= h.sound;
    if (!any) update(AUD_CHICKENBIT_REG3, 1u << 18, 0);
}

std::string Display::sounds() const {
    static constexpr uint32_t kPins[] = {4, 6, 8, 10, 11, 12, 13}; // the codec's node for each `enum port`
    std::string all;
    for (const Head &h : heads_)
        if (h.sound) all += std::to_string(kPins[ddi(uint32_t(h.port))]) + (h.hdmi ? " 0 " : " 1 ") + h.monitor + "\n";
    return all;
}

void Display::show(const Output &o, const Mode &m, const Picture &p, uint32_t head) { // hsw_crtc_enable
    if (!o.can_send(m)) fail("%s can't send %ux%u at %.2f Hz to this monitor", o.name().c_str(), m.hdisplay, m.vdisplay, m.millihertz() / 1e3);
    if (p.width > m.hdisplay || p.height > m.vdisplay || p.pitch % 64 || p.width < 8 || p.height < 8) fail("a picture of %ux%u doesn't fit", p.width, p.height);
    const uint32_t surface = ggtt(p.vram);
    hide(head);
    for (uint32_t i = 0; i < kHeads; i++)
        if (heads_[i].port == int(o.port)) fail("%s has another head's picture", o.name().c_str());
    Head &h = heads_[head];
    h.port = int(o.port), h.hdmi = !o.displayPort;
    try {
        const uint32_t select = (phy(o.port) + 1) << 28;
        uint32_t f;
        if (o.displayPort) { // mtl_ddi_pre_enable_dp
            bool running = false;
            const DpChannel c = channel(o.port);
            const DpPhy transmitter{
                [&](uint8_t rate, uint8_t lanes) {
                    pll_on(o.port, dp_pll(rate), true, rate * 27000u, lanes);
                    bus_.wr32(clock_select(head), select);
                    bus_.wr32(pipe(DDI_FUNC_CTL, head), function(o.port, m, true, false, lanes));
                    bus_.wr32(pipe(DP_TP_CTL, head), kEnable | 1u << 18);
                    buffer_on(o.port, lanes, kDpLevels[0]);
                    h.link = {rate, lanes};
                    return running = true;
                },
                [&] {
                    if (!std::exchange(running, false)) return;
                    buffer_off(o.port, head);
                    bus_.wr32(pipe(DDI_FUNC_CTL, head), 0);
                    bus_.wr32(clock_select(head), 0);
                    pll_off(o.port);
                },
                [&](uint8_t pattern) {
                    static constexpr uint32_t kPatterns[] = {2, 0, 1, 4, 5}; // idle, then 1 to 4
                    update(pipe(DP_TP_CTL, head), 7u << 8, kPatterns[pattern] << 8);
                    if (!pattern) wait(pipe(DP_TP_STATUS, head), 1u << 25, 1u << 25, 2000);
                },
                [&](uint8_t set) {
                    static constexpr uint8_t kFirst[] = {0, 4, 7, 9};
                    levels(o.port, h.link.lanes, kDpLevels[std::min(kFirst[set & 3] + (set >> 3 & 3), 9)]);
                    return true;
                },
                1}; // with swing 0 a 4K monitor passed the training on the Arc Pro B70, but one link in five didn't hold
            if (!dp_train(c, o.sink, transmitter, m.clock, h.link)) {
                transmitter.off();
                h.port = -1, h.link = {};
                fail("the link to %s doesn't come up", o.name().c_str());
            }
            update(pipe(DP_TP_CTL, head), 7u << 8, 3u << 8); // normal
            f = function(o.port, m, true, false, h.link.lanes);
            const uint64_t symbols = h.link.rate * 27000ull; // intel_link_compute_m_n
            bus_.wr32(pipe(MSA_MISC, head), 0x21);           // 8 bits, a clock that follows the link's
            bus_.wr32(pipe(DATA_M1, head), uint32_t((m.clock * 24ull << 23) / (symbols * h.link.lanes * 8)) | 63u << 25);
            bus_.wr32(pipe(DATA_N1, head), 1u << 23); // the registers hold 24 bits
            bus_.wr32(pipe(LINK_M1, head), uint32_t((uint64_t(m.clock) << 19) / symbols));
            bus_.wr32(pipe(LINK_N1, head), 1u << 19);
            bus_.wr32(pipe(DIP_CTL, head), 0);
        } else {
            adapter_output(o.port, true);
            pll_on(o.port, hdmi_pll(m.clock), false, m.clock, 4);
            bus_.wr32(clock_select(head), select);
            f = function(o.port, m, false, o.monitor.hdmi, 4);
            if (o.monitor.hdmi) packets(m, head);
            else bus_.wr32(pipe(DIP_CTL, head), 0);
        }
        timings(m, p, head);
        if (p.width != m.hdisplay || p.height != m.vdisplay) { // skl_pfit_enable
            const auto phase = [](uint32_t from, uint32_t to) { return uint32_t((0x8000 + ((uint64_t(from) << 16) / to) / 2) >> 2) & 0xfffe; };
            bus_.wr32(PS_CTRL + head * 0x800, kEnable);
            bus_.wr32(PS_VPHASE + head * 0x800, phase(p.height, m.vdisplay));
            bus_.wr32(PS_HPHASE + head * 0x800, phase(p.width, m.hdisplay));
            bus_.wr32(PS_WIN_POS + head * 0x800, 0);
            bus_.wr32(PS_WIN_SZ + head * 0x800, uint32_t(m.hdisplay) << 16 | m.vdisplay);
        }
        bus_.wr32(pipe(SKL_BOTTOM_COLOR, head), 0);
        bus_.wr32(color(GAMMA_MODE, head), 0);
        bus_.wr32(color(PIPE_CSC_MODE, head), 0);
        update(pipe(PIPE_CHICKEN, head), 0, 0x40008080);
        watermarks(m, p, head);
        bus_.wr32(pipe(DDI_FUNC_CTL2, head), 0);
        bus_.wr32(pipe(DDI_FUNC_CTL, head), f | kEnable);
        update(pipe(CHICKEN_TRANS, head), 1u << 4, 1u << 15);
        bus_.wr32(pipe(TRANSCONF, head), kEnable);
        bus_.rd32(pipe(TRANSCONF, head));
        if (!o.displayPort) { // intel_ddi_enable_hdmi
            if (o.monitor.scdc) scrambling(o.port, m.clock > kUnscrambledMax);
            buffer_on(o.port, 4, kHdmiLevel);
        }
        must(pipe(TRANSCONF, head), 1u << 30, 1u << 30, 100000, "the head doesn't start");
    } catch (...) {
        if (h.port >= 0) hide(head);
        throw;
    }
    // icl_plane_update_noarm, _arm
    bus_.wr32(pipe(PLANE_STRIDE, head), p.pitch / 64);
    bus_.wr32(pipe(PLANE_POS, head), 0);
    bus_.wr32(pipe(PLANE_SIZE, head), (p.height - 1) << 16 | (p.width - 1));
    for (const uint32_t reg : {PLANE_KEYVAL, PLANE_KEYMSK, PLANE_KEYMAX, PLANE_OFFSET, PLANE_CUS_CTL}) bus_.wr32(pipe(reg, head), 0);
    bus_.wr32(pipe(PLANE_COLOR_CTL, head), 1u << 13);
    bus_.wr32(pipe(PLANE_CTL, head), kEnable | 4u << 24);
    bus_.wr32(pipe(PLANE_SURF, head), h.armed = surface);
    bus_.wr32(pipe_imr(head), ~kEnable); // GEN8_PIPE_FIFO_UNDERRUN is noted for describe(), but nobody is interrupted
    bus_.wr32(pipe_imr(head) + 4, ~0u);
    h.monitor = o.monitor.name;
    if (o.monitor.pcm) begin_sound(m, head);
}

bool Display::flip(const Picture &p, uint32_t head) {
    if (!settled(head)) return false;
    bus_.wr32(pipe(PLANE_SURF, head), heads_[head].armed = ggtt(p.vram));
    return true;
}
bool Display::settled(uint32_t head) { return bus_.rd32(pipe(PLANE_SURFLIVE, head)) == heads_[head].armed; }
void Display::pointer_image(uint64_t vram, uint32_t head) { heads_[head].image = vram; }
bool Display::pointer(bool on, int32_t x, int32_t y, uint32_t head) { // i9xx_cursor_update_arm
    Head &h = heads_[head];
    if (h.port < 0 || !h.image) return true;
    on = on && x > -128 && y > -128;
    const uint32_t control = on ? 0x22 : 0; // MCURSOR_MODE_128_ARGB_AX
    const auto place = [](int32_t v) { return v < 0 ? 0x8000u | uint32_t(-v) : uint32_t(v); };
    if (control != h.cursor) {
        bus_.wr32(pipe(CUR_FBC_CTL, head), 0);
        bus_.wr32(pipe(CURCNTR, head), h.cursor = control);
    }
    if (on) bus_.wr32(pipe(CURPOS, head), place(x) | place(y) << 16);
    bus_.wr32(pipe(CURBASE, head), on ? ggtt(h.image) : 0); // also after a move alone: it makes the engine take it
    return true;
}

void Display::hide(uint32_t head) { // hsw_crtc_disable, for the links intel_ddi_post_disable_dp and _hdmi
    Head &h = heads_[head];
    if (h.port < 0 && !(bus_.rd32(pipe(TRANSCONF, head)) & kEnable)) return;
    end_sound(head);
    bus_.wr32(pipe(CURCNTR, head), 0), bus_.wr32(pipe(CURBASE, head), 0);
    bus_.wr32(pipe(PLANE_CTL, head), 0), bus_.wr32(pipe(PLANE_SURF, head), 0);
    if (bus_.rd32(pipe(TRANSCONF, head)) & kEnable) {
        frame(head); // until the plane is off
        update(pipe(TRANSCONF, head), kEnable, 0);
        if (!wait(pipe(TRANSCONF, head), 1u << 30, 0, 100000)) printf("head %u doesn't stop\n", head);
    }
    bus_.wr32(pipe(DDI_FUNC_CTL2, head), 0);
    update(pipe(DDI_FUNC_CTL, head), kEnable | 15u << 27 | 7u << 24, 0);
    bus_.wr32(PS_CTRL + head * 0x800, 0);
    bus_.wr32(PS_WIN_POS + head * 0x800, 0), bus_.wr32(PS_WIN_SZ + head * 0x800, 0);
    bus_.wr32(pipe(DIP_CTL, head), 0);
    if (h.port >= 0) {
        const uint32_t port = uint32_t(h.port);
        if (!h.hdmi && present() & 1u << port) dp_write(channel(port), 0x600, uint8_t(2)); // D3, before the link goes
        buffer_off(port, head);
        bus_.wr32(clock_select(head), 0);
        pll_off(port);
    }
    const uint32_t seen = h.present;
    const uint64_t image = h.image;
    h = {};
    h.present = seen, h.image = image;
}
void Display::standby(const Output &) {} // hide() has put a DisplayPort monitor to sleep, and HDMI ones sleep without a signal
uint32_t Display::frames(uint32_t head) { return bus_.rd32(pipe(FRMCOUNT, head)); }
uint32_t Display::line(uint32_t head) { return bus_.rd32(pipe(PIPEDSL, head)) & 0xfffff; }

std::string Display::describe(uint32_t head) {
    char t[400];
    const uint32_t port = heads_[head].port < 0 ? 0 : uint32_t(heads_[head].port);
    snprintf(t, sizeof t, "TRANSCONF 0x%08x, FUNC_CTL 0x%08x, DP_TP 0x%08x, CLK_SEL 0x%08x, BUF_CTL 0x%08x, PORT_BUF 0x%08x 0x%08x, CLOCK 0x%08x, PLANE 0x%08x at 0x%08x live 0x%08x, frame %u, IIR 0x%08x",
             bus_.rd32(pipe(TRANSCONF, head)), bus_.rd32(pipe(DDI_FUNC_CTL, head)), bus_.rd32(pipe(DP_TP_CTL, head)), bus_.rd32(clock_select(head)), bus_.rd32(buf_ctl(port)), bus_.rd32(buf1(port)),
             bus_.rd32(buf2(port)), bus_.rd32(port_clock(port)), bus_.rd32(pipe(PLANE_CTL, head)), bus_.rd32(pipe(PLANE_SURF, head)), bus_.rd32(pipe(PLANE_SURFLIVE, head)), bus_.rd32(pipe(FRMCOUNT, head)),
             bus_.rd32(pipe_imr(head) + 4));
    return t;
}

} // namespace windfall::intel
