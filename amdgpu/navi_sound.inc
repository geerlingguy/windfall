// SPDX-License-Identifier: MIT
// Sound with the picture on DCN 3.0 and 3.2; part of navi_display.inc. The samples come from the card's second PCI
// function, an HD Audio controller that `windfall-amdgpu audio` drives; this is the display engine's half: the clock,
// what that controller says of the monitor, and the packets on the link. Stereo only.
// After Linux v6.18 (MIT, Copyright Advanced Micro Devices, Inc.): dce_audio.c, dcn30_afmt.c,
// dcn30_dio_stream_encoder.c, dcn10_stream_encoder.c, dcn31_dccg.c.

#if !DCN41
// The first sound endpoint's registers, behind an index: the pin that the HD Audio controller shows.
constexpr uint32_t kHotPlug = 0x54, kSpeakers = 0x25, kDescriptors = 0x28, kSink = 0x3a;
uint32_t endpoint(const Gpu &g, uint32_t index) {
    g.wr(REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX), index);
    return g.rd(REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA));
}
void set_endpoint(const Gpu &g, uint32_t index, uint32_t value) {
    g.wr(REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX), index);
    g.wr(REG(DMU, AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA), value);
}
void announce_sound(const Gpu &g, bool on) { // dce_aud_az_enable, _disable
    const uint32_t v = endpoint(g, kHotPlug) | 1; // CLOCK_GATING_DISABLE
    set_endpoint(g, kHotPlug, v);
    set_endpoint(g, kHotPlug, (v & ~(1u << 31)) | uint32_t(on) << 31); // AUDIO_ENABLED
    set_endpoint(g, kHotPlug, (v & ~(1u << 31 | 1)) | uint32_t(on) << 31);
}
bool sound_is_on(const Gpu &g) { return endpoint(g, kHotPlug) >> 31; }

void stop_sound(const Gpu &g) {
    if (!sound_is_on(g)) return;
    announce_sound(g, false);
    update(g, REG(DMU, AFMT0_AFMT_AUDIO_PACKET_CONTROL), 1, 0); // AUDIO_SAMPLE_SEND
    update(g, REG(DMU, DP0_DP_SEC_CNTL), 0x1111, 0);
    update(g, REG(DMU, DIG0_HDMI_INFOFRAME_CONTROL0), 1u << 4, 0);
    update(g, REG(DMU, DIG0_AFMT_CNTL), 1, 0);
}

// How an HDMI monitor gets the sample rate back from the pixel clock: N, and CTS in kHz of that clock (HDMI 1.4b, 7.2).
struct SoundClock { uint32_t n, cts; };
constexpr SoundClock sound_clock(unsigned rate, uint32_t khz) { // rate: 0 for 32 kHz, 1 for 44.1, 2 for 48
    constexpr uint32_t kN[] = {4096, 6272, 6144};
    constexpr SoundClock k297[] = {{3072, 222750}, {4704, 247500}, {5120, 247500}};
    constexpr SoundClock k594[] = {{3072, 445500}, {9408, 990000}, {6144, 594000}};
    if (khz == 297000) return k297[rate];
    if (khz == 594000) return k594[rate];
    // The clock times N over 128 times the rate, rounded; the hardware measures the exact value itself
    return {kN[rate], rate == 1 ? uint32_t(uint64_t(khz) * 1000 * kN[1] / (128 * 44100)) : khz};
}

// The picture has to run already. A monitor without sound gets none.
void start_sound(const Gpu &g, const Port &port, uint32_t khz, const windfall::Monitor &m) {
    stop_sound(g);
    if (!m.pcm || (!port.dp && (!m.hdmi || encoder_mode(khz) != kHdmi))) return;
    // The controller's 24 MHz, from the pixel clock or from DisplayPort's reference; in units of 100 Hz
    const uint32_t source = REG(DMU, DCCG_AUDIO_DTO_SOURCE);
#if DCN32
    g.wr(REG(DMU, DCCG_AUDIO_DTBCLK_DTO_PHASE), 0); // only for HDMI 2.1's faster links
    g.wr(REG(DMU, DCCG_AUDIO_DTBCLK_DTO_MODULO), 0);
#endif
    if (port.dp) {
        update(g, source, DCN32 ? 0x70 : 0x30, 1u << 4 | 1u << 20); // DTO_SEL; DTO2_USE_512FBR_DTO
        g.wr(REG(DMU, DCCG_AUDIO_DTO1_MODULE), kDpReference * 10);
        g.wr(REG(DMU, DCCG_AUDIO_DTO1_PHASE), 240000);
    } else {
        update(g, source, DCN32 ? 0x77 : 0x37, 0); // from OTG0
        g.wr(REG(DMU, DCCG_AUDIO_DTO0_MODULE), khz * 10);
        g.wr(REG(DMU, DCCG_AUDIO_DTO0_PHASE), 240000);
    }
    // What the controller says it can do (dce_aud_hw_init), and what the monitor is and takes (dce_aud_az_configure)
    update(g, REG(DMU, AZALIA_F0_CODEC_FUNCTION_PARAMETER_SUPPORTED_SIZE_RATES), 0xfff, 0x70); // 32, 44.1 and 48 kHz
    update(g, REG(DMU, AZALIA_F0_CODEC_FUNCTION_PARAMETER_POWER_STATES), 0, 3u << 30);         // CLKSTOP, EPSS
    set_endpoint(g, kHotPlug, endpoint(g, kHotPlug) | 1);
    set_endpoint(g, kSpeakers, (endpoint(g, kSpeakers) & ~0x0307007fu) | (m.speakers & 0x7f) | 1u << (port.dp ? 17 : 16));
    const uint32_t rates = m.pcm & 7;
    for (uint32_t i = 0; i < 14; ++i) // by CTA-861's format code: linear PCM is the first; the 9th and 13th are left alone
        if (i != 8 && i != 12) set_endpoint(g, kDescriptors + i, i ? 0 : 1 | rates << 8 | uint32_t(m.pcmBits & 7) << 16 | rates << 24);
    char name[20] = {};
    memcpy(name, m.name[0] ? m.name : "Display", m.name[0] ? sizeof m.name : 8);
    set_endpoint(g, kSink, m.maker | uint32_t(m.product) << 16);
    set_endpoint(g, kSink + 1, uint32_t(strlen(name)) + 1);
    set_endpoint(g, kSink + 2, 1); // the port's ID: any number but 0
    set_endpoint(g, kSink + 3, 0);
    for (uint32_t i = 0; i < 5; ++i) {
        uint32_t v;
        memcpy(&v, name + 4 * i, 4);
        set_endpoint(g, kSink + 4 + i, i < 4 ? v : v & 0xffff);
    }
    // The packets (afmt3_se_audio_setup, afmt3_setup_hdmi_audio, afmt3_setup_dp_audio)
    const uint32_t clock = REG(DMU, DIG0_AFMT_CNTL), packets = REG(DMU, AFMT0_AFMT_AUDIO_PACKET_CONTROL);
    update(g, clock, 0, 1); // AFMT_AUDIO_CLOCK_EN
    if (!wait_reg(g, clock, 1u << 8, 1u << 8, 10)) printf("The sound's clock does not start\n");
    update(g, REG(DMU, AFMT0_AFMT_MEM_PWR), 3u << 4, 0);
    update(g, REG(DMU, AFMT0_AFMT_AUDIO_SRC_CONTROL), 7, 0);
    update(g, REG(DMU, AFMT0_AFMT_AUDIO_PACKET_CONTROL2), 0x1000ff01, 3u << 8); // two channels
    update(g, packets, 0, 1u << 26);                                             // 60958_CS_UPDATE
    update(g, REG(DMU, AFMT0_AFMT_60958_0), 0x30f00000, 1u << 20);               // channel numbers
    update(g, REG(DMU, AFMT0_AFMT_60958_1), 0x00f00000, 2u << 20);
    g.wr(REG(DMU, AFMT0_AFMT_60958_2), 0x876543);
    update(g, REG(DMU, AFMT0_AFMT_INFOFRAME_CONTROL0), 0, 1u << 7); // AUDIO_INFO_UPDATE
    if (port.dp) {
        const uint32_t send = REG(DMU, DP0_DP_SEC_CNTL);
        g.wr(REG(DMU, DP0_DP_SEC_AUD_N), 0x8000);
        g.wr(REG(DMU, DP0_DP_SEC_TIMESTAMP), 1); // calculated by the hardware
        update(g, send, 0, 0x1110);              // samples, time stamps, info frame
        update(g, send, 0, 1);
    } else {
        update(g, REG(DMU, DIG0_HDMI_AUDIO_PACKET_CONTROL), 3u << 4, 1u << 4); // DELAY_EN
        update(g, REG(DMU, DIG0_HDMI_ACR_PACKET_CONTROL), 1u << 31 | 1u << 8, 1u << 12); // AUTO_SEND; CTS as measured
#define ACR(name) REG(DMU, DIG0_HDMI_ACR_##name)
        const uint32_t acr[3][2] = {{ACR(32_0), ACR(32_1)}, {ACR(44_0), ACR(44_1)}, {ACR(48_0), ACR(48_1)}};
#undef ACR
        for (unsigned r = 0; r < 3; ++r) {
            const SoundClock c = sound_clock(r, khz);
            g.wr(acr[r][0], c.cts << 12);
            g.wr(acr[r][1], c.n);
        }
        update(g, REG(DMU, DIG0_HDMI_VBI_PACKET_CONTROL), 1u << 12, 0); // ACP_SEND
        update(g, REG(DMU, DIG0_HDMI_INFOFRAME_CONTROL1), 0x3f00, 2u << 8);
        update(g, REG(DMU, DIG0_HDMI_INFOFRAME_CONTROL0), 0, 1u << 4); // AUDIO_INFO_SEND
    }
    update(g, packets, 0, 1); // AUDIO_SAMPLE_SEND
    announce_sound(g, true);
    printf("Sound: on, stereo%s\n", rates & 4 ? "" : ", but the monitor does NOT list 48 kHz");
}
#else // Navi 48 has no sound yet
void stop_sound(const Gpu &) {}
bool sound_is_on(const Gpu &) { return true; }
void start_sound(const Gpu &, const Port &, uint32_t, const windfall::Monitor &) {}
#endif
