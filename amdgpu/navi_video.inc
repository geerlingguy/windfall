// SPDX-License-Identifier: MIT
// Starts the video block (VCN 4.0) of a running card and gives it work, for gfx11.cpp.
//
// The sequence follows Linux amdgpu at v6.18 (MIT, Copyright Advanced Micro Devices, Inc.): vcn_v4_0.c without DPG,
// vcn_v2_0.c (packets), amdgpu_vcn.c and amdgpu_vcn.h. Everything the block uses is in VRAM, and the CPU polls a fence:
// no interrupts, doorbells or bus mastering.
constexpr uint64_t kVideo = 184 * kMiB, kVideoBytes = 2 * kMiB; // not a client's: a killed process leaves the block running
constexpr uint64_t kVideoRuns = kPspFence + 0x100;              // not 0 while it does; a new start of the card clears it
struct Vcn4 final : VideoBlock {
    // Offsets in its own memory
    static constexpr uint32_t kStack = 0, kStackBytes = 128u << 10, kContext = kStackBytes, kContextBytes = 512u << 10;
    static constexpr uint32_t kShared = kContext + kContextBytes, kRing = kShared + 0x1000, kRingDwords = 512, kFence = kRing + 0x1000,
                              kIb = kFence + 0x1000, kIbBytes = 0x4000, kImage = 1u << 20;
    static constexpr uint32_t kQueue = kShared + 16; // amdgpu_vcn4_fw_shared.sq: is_enabled, queue_mode, queue_status
    enum { RING_RESET = 1, HOLD_OFF = 2 };           // fw_queue_mode
    static_assert(kIb + kIbBytes <= kImage && kVideo + kVideoBytes <= kWorkEnd && kVideoRuns < kFaultPage);

    Bus bus; // the caller's may go before this does
    Gpu g;
    static constexpr uint64_t mem = kVideo;
    uint32_t encoder = 0, wptr = 0, fence = 0;
    bool powered = false, stuck = false;

    explicit Vcn4(const Bus &b) : bus(b), g(bus) {}
    Vcn4(const Vcn4 &) = delete;
    ~Vcn4() override { stop(); }

    void change(uint32_t reg, uint32_t clear, uint32_t set) const { g.wr(reg, (g.rd(reg) & ~clear) | set); }
    void queue_mode(uint32_t mode) const { g.vw(mem + kQueue, 1 | mode << 8), g.flush(); }

    bool start(const char *fwDir) {
        const CardLock lock;
        if (!open_gpu(g, false)) return false;
        const IpInfo &ip = g_ip[VCN];
        if (!ip.found || ip.major != 4 || ip.minor || ip.rev) return printf("No video encoder this code knows\n"), false;
        if (!g.psp_runs()) return printf("The PSP does not run: run gfx-init first\n"), false;
        if (g.fresh(kVideoRuns)) {
            printf("An earlier process left the video block running\n");
            powered = true, stop();
        }
        std::vector<uint8_t> file;
        if (!load_file(std::string(fwDir) + "/vcn_4_0_0.bin", file)) return false;
        const Bytes b{file};
        const uint32_t version = b.u32(16), bytes = b.u32(20);
        encoder = version >> 12 & 0xff;
        printf("Video firmware: encoder %u.%u, revision %u; block %u\n", version >> 20 & 0xf, encoder, version & 0xfff, ip.inst);
        Image image;
        if ((version >> 20 & 0xf) != 1 || !cut(file, "video", ip.inst ? GFX_FW_TYPE_VCN1 : GFX_FW_TYPE_VCN, b.u32(24), bytes, image) ||
            image.data.size() > kVideoBytes - kImage)
            return printf("The video firmware has an unknown layout\n"), false;
        image.data.resize((image.data.size() + 0xfff) & ~size_t(0xfff));
        uint64_t code = 0;
        g.pspFence = g.fresh(kPspFence); // an earlier process counted it up
        if (!load_ip_firmware(g, image, mem + kImage, &code)) return false;
        if (code < g.mc(0) || code >= g.mc(g.memBytes)) return printf("The PSP put the video firmware at 0x%llx?\n", (unsigned long long)code), false;
        g.fill(mem, kImage, 0);
        g.vw(mem + kShared, 1u << 2 | 1u << 11); // present: the unified queue, the SMU's interface (0: a card's)
        queue_mode(0);
        if (!smu_call(g, "power up the video block", PPSMC_MSG_PowerUpVcn, uint32_t(ip.inst) << 16)) return false;
        powered = true;
        g.vw(kVideoRuns, 1), g.flush();
        return boot(code, (bytes + 8 + 0xfff) & ~0xfffu) && test();
    }

    // For a start that fails: what the block, its memory hub and its clocks look like.
    void report(uint64_t code) const {
        const struct { const char *name; uint32_t reg; } all[] = {
            {"status", REG(VCN, UVD_STATUS)},       {"processor", REG(VCN, UVD_VCPU_CNTL)},   {"reset", REG(VCN, UVD_SOFT_RESET)},
            {"power", REG(VCN, UVD_POWER_STATUS)},  {"tiles", REG(VCN, UVD_PGFSM_STATUS)},    {"gating", REG(VCN, UVD_CGC_CTRL)},
            {"gates", REG(VCN, UVD_CGC_GATE)},      {"memory", REG(VCN, UVD_LMI_STATUS)},     {"memory control", REG(VCN, UVD_LMI_CTRL)},
            {"memory control 2", REG(VCN, UVD_LMI_CTRL2)}, {"arbiter", REG(VCN, UVD_RB_ARB_CTRL)},
            {"code low", REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW)}, {"code high", REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH)},
            {"code bytes", REG(VCN, UVD_VCPU_CACHE_SIZE0)}, {"hub fault", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_STATUS)},
            {"fault page low", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_ADDR_LO32)}, {"fault page high", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_ADDR_HI32)}};
        printf("  firmware at 0x%llx;", (unsigned long long)code);
        for (const auto &r : all) printf(" %s 0x%x,", r.name, g.rd(r.reg));
        unsigned stack = 0, context = 0; // what its processor wrote
        for (uint32_t i = 0; i < kStackBytes; i += 4) stack += g.fresh(mem + kStack + i) != 0;
        for (uint32_t i = 0; i < kContextBytes; i += 4) context += g.fresh(mem + kContext + i) != 0;
        printf(" stack %u, context %u dwords\n  shared:", stack, context);
        for (uint32_t i = 0; i < 0x80; i += 4) printf(" %x", g.fresh(mem + kShared + i));
        uint64_t on = 0;
        if (smu_features(g, on)) printf("\n  power features 0x%llx", (unsigned long long)on);
        if (table_address(g) && smu_call(g, "read metrics", PPSMC_MSG_TransferTableSmu2Dram, TABLE_SMU_METRICS)) {
            SmuMetricsExternal_t e;
            read_table(g, kSmuTable, e);
            const auto &c = e.SmuMetrics.CurrClock;
            printf("; clocks: video %u and %u, %u and %u, SoC %u, fabric %u, memory %u MHz", c[PPCLK_VCLK_0], c[PPCLK_DCLK_0], c[PPCLK_VCLK_1],
                   c[PPCLK_DCLK_1], c[PPCLK_SOCCLK], c[PPCLK_FCLK], c[PPCLK_UCLK]);
        }
        printf("\n");
    }

    bool boot(uint64_t code, uint32_t codeBytes) {
        const unsigned v = video_variant();
        printf("Variant %u\n", v);
        if (v & 1)
            for (const uint32_t clk : {uint32_t(PPCLK_VCLK_0), uint32_t(PPCLK_DCLK_0), uint32_t(PPCLK_VCLK_1), uint32_t(PPCLK_DCLK_1)}) {
                uint32_t lo = 0, hi = 0;
                smu_call(g, "lowest video clock", PPSMC_MSG_GetMinDpmFreq, clk << 16, &lo);
                smu_call(g, "highest video clock", PPSMC_MSG_GetMaxDpmFreq, clk << 16, &hi);
                printf("  clock %u: %u to %u MHz\n", clk, lo, hi);
                if (hi) smu_call(g, "hold the video clock", PPSMC_MSG_SetHardMinByFreq, clk << 16 | (hi & 0xffff));
            }
        // vcn_v4_0_disable_static_power_gating
        uint32_t tiles = 0;
        for (const uint32_t shift : {4, 6, 8, 10, 14, 16, 18, 20, 24, 26, 28}) tiles |= 2u << shift;
        g.wr(REG(VCN, UVD_PGFSM_CONFIG), tiles | FIELD(UVD_PGFSM_CONFIG, UVDM_PWR_CONFIG, 1) | FIELD(UVD_PGFSM_CONFIG, UVDS_PWR_CONFIG, 1) |
                                             FIELD(UVD_PGFSM_CONFIG, UVDLM_PWR_CONFIG, 1));
        if (v & 2) {
            tiles = 0;
            for (uint32_t shift = 0; shift <= 28; shift += 2) tiles |= shift == 22 ? 0 : 1u << shift;
            g.wr(REG(VCN, UVD_PGFSM_CONFIG), tiles);
            if (!wait_reg(g, REG(VCN, UVD_PGFSM_STATUS), 0x3f3fffff, g_ip[VCN].inst ? 0x2200800 : 0, 100)) printf("  tiles 0x%x\n", g.rd(REG(VCN, UVD_PGFSM_STATUS)));
        } else if (!wait_reg(g, REG(VCN, UVD_PGFSM_STATUS), 0x3f3fffff, 0x2a2a8aa0, 100)) // UVDM_UVDU_UVDLM_PWR_ON_3_0
            return printf("The video block has no power (0x%x)\n", g.rd(REG(VCN, UVD_PGFSM_STATUS))), false;
        change(REG(VCN, UVD_POWER_STATUS), 0x103, v & 2 ? 0 : 2 | UVD_POWER_STATUS__UVD_PG_EN_MASK);
        change(REG(VCN, UVD_STATUS), 0, 4); // UVD_BUSY
        if (v & 4) { // vcn_v4_0_disable_clock_gating
            change(REG(VCN, UVD_CGC_CTRL), UVD_CGC_CTRL__DYN_CLOCK_MODE_MASK, FIELD(UVD_CGC_CTRL, CLK_GATE_DLY_TIMER, 1) | FIELD(UVD_CGC_CTRL, CLK_OFF_DELAY, 4));
            g.wr(REG(VCN, UVD_CGC_GATE), 0);
            g.wr(REG(VCN, UVD_CGC_CTRL), g.rd(REG(VCN, UVD_CGC_CTRL)) & (UVD_CGC_CTRL__CLK_GATE_DLY_TIMER_MASK | UVD_CGC_CTRL__CLK_OFF_DELAY_MASK));
        }
        // Linux leaves this card's clock gating to the block itself (AMD_CG_SUPPORT_VCN_MGCG)
        change(REG(VCN, UVD_VCPU_CNTL), 0, UVD_VCPU_CNTL__CLK_EN_MASK);
        change(REG(VCN, UVD_MASTINT_EN), UVD_MASTINT_EN__VCPU_EN_MASK, 0);
        change(REG(VCN, UVD_LMI_CTRL2), UVD_LMI_CTRL2__STALL_ARB_UMC_MASK, 0);
        change(REG(VCN, UVD_SOFT_RESET), UVD_SOFT_RESET__LMI_SOFT_RESET_MASK | UVD_SOFT_RESET__LMI_UMC_SOFT_RESET_MASK, 0);
        if (v & 8) g.wr(REG(VCN, UVD_SOFT_RESET), 0);
        if (v & 16) change(REG(VCN, UVD_LMI_CTRL), 0, UVD_LMI_CTRL__REQ_MODE_MASK | UVD_LMI_CTRL__CRC_RESET_MASK | 8 | 0x100000);
        if (v & 32) change(REG(VCN, UVD_VCPU_CNTL), 0, 0xffu << UVD_VCPU_CNTL__PRB_TIMEOUT_VAL__SHIFT);
        change(REG(VCN, UVD_LMI_CTRL), 0,
               UVD_LMI_CTRL__WRITE_CLEAN_TIMER_EN_MASK | UVD_LMI_CTRL__MASK_MC_URGENT_MASK | UVD_LMI_CTRL__DATA_COHERENCY_EN_MASK |
                   UVD_LMI_CTRL__VCPU_DATA_COHERENCY_EN_MASK);
        change(REG(VCN, UVD_MPC_CNTL), UVD_MPC_CNTL__REPLACEMENT_MODE_MASK, FIELD(UVD_MPC_CNTL, REPLACEMENT_MODE, 2));
        g.wr(REG(VCN, UVD_MPC_SET_MUXA0), FIELD(UVD_MPC_SET_MUXA0, VARA_1, 1) | FIELD(UVD_MPC_SET_MUXA0, VARA_2, 2) |
                                              FIELD(UVD_MPC_SET_MUXA0, VARA_3, 3) | FIELD(UVD_MPC_SET_MUXA0, VARA_4, 4));
        g.wr(REG(VCN, UVD_MPC_SET_MUXB0), FIELD(UVD_MPC_SET_MUXB0, VARB_1, 1) | FIELD(UVD_MPC_SET_MUXB0, VARB_2, 2) |
                                              FIELD(UVD_MPC_SET_MUXB0, VARB_3, 3) | FIELD(UVD_MPC_SET_MUXB0, VARB_4, 4));
        g.wr(REG(VCN, UVD_MPC_SET_MUX), FIELD(UVD_MPC_SET_MUX, SET_1, 1) | FIELD(UVD_MPC_SET_MUX, SET_2, 2));
        // vcn_v4_0_mc_resume
        const auto window = [&](uint32_t low, uint32_t high, uint64_t mc, uint32_t offset, uint32_t size, uint32_t bytes) {
            g.wr(low, uint32_t(mc)), g.wr(high, uint32_t(mc >> 32)), g.wr(offset, 0), g.wr(size, bytes);
        };
        window(REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW), REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH), code,
               REG(VCN, UVD_VCPU_CACHE_OFFSET0), REG(VCN, UVD_VCPU_CACHE_SIZE0), codeBytes);
        if (v & 64) { // the unsigned copy the PSP read, as Linux without the PSP
            g.wr(REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW), uint32_t(g.mc(mem + kImage) - 256));
            g.wr(REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH), uint32_t(g.mc(mem + kImage) >> 32));
            g.wr(REG(VCN, UVD_VCPU_CACHE_OFFSET0), 256 >> 3);
        }
        window(REG(VCN, UVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW), REG(VCN, UVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH), g.mc(mem + kStack),
               REG(VCN, UVD_VCPU_CACHE_OFFSET1), REG(VCN, UVD_VCPU_CACHE_SIZE1), kStackBytes);
        window(REG(VCN, UVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW), REG(VCN, UVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH), g.mc(mem + kContext),
               REG(VCN, UVD_VCPU_CACHE_OFFSET2), REG(VCN, UVD_VCPU_CACHE_SIZE2), kContextBytes);
        window(REG(VCN, UVD_LMI_VCPU_NC0_64BIT_BAR_LOW), REG(VCN, UVD_LMI_VCPU_NC0_64BIT_BAR_HIGH), g.mc(mem + kShared),
               REG(VCN, UVD_VCPU_NONCACHE_OFFSET0), REG(VCN, UVD_VCPU_NONCACHE_SIZE0), 0x1000);
        g.wr(REG(VCN, UVD_GFX10_ADDR_CONFIG), g.rd(REG(GC, GB_ADDR_CONFIG)));
        change(REG(VCN, UVD_RB_ARB_CTRL), UVD_RB_ARB_CTRL__VCPU_DIS_MASK, 0);
        const uint32_t cntl = REG(VCN, UVD_VCPU_CNTL), status = REG(VCN, UVD_STATUS);
        change(cntl, UVD_VCPU_CNTL__BLK_RST_MASK, 0);
        bool up = false;
        for (int i = 0; i < (v ? 1 : 3) && !(up = wait_reg(g, status, 2, 2, 1000)); ++i) {
            change(cntl, 0, UVD_VCPU_CNTL__BLK_RST_MASK), sleep_us(10000);
            change(cntl, UVD_VCPU_CNTL__BLK_RST_MASK, 0), sleep_us(10000);
        }
        report(code);
        if (!up) return stuck = true, printf("The video firmware does not start (status 0x%x)\n", g.rd(status)), false;
        change(REG(VCN, UVD_MASTINT_EN), 0, UVD_MASTINT_EN__VCPU_EN_MASK);
        change(status, 2u << UVD_STATUS__VCPU_REPORT__SHIFT, 0);
        // The ring, which UVD_RB_WPTR moves
        g.wr(REG(VCN, VCN_RB1_DB_CTRL), 0);
        g.wr(REG(VCN, UVD_RB_BASE_LO), uint32_t(g.mc(mem + kRing)));
        g.wr(REG(VCN, UVD_RB_BASE_HI), uint32_t(g.mc(mem + kRing) >> 32));
        g.wr(REG(VCN, UVD_RB_SIZE), kRingDwords);
        change(REG(VCN, VCN_RB_ENABLE), VCN_RB_ENABLE__RB1_EN_MASK, 0);
        queue_mode(RING_RESET);
        g.wr(REG(VCN, UVD_RB_RPTR), 0);
        g.wr(REG(VCN, UVD_RB_WPTR), 0);
        wptr = g.rd(REG(VCN, UVD_RB_RPTR));
        g.wr(REG(VCN, UVD_RB_WPTR), wptr);
        change(REG(VCN, VCN_RB_ENABLE), 0, VCN_RB_ENABLE__RB1_EN_MASK);
        queue_mode(0);
        g.rd(status);
        return true;
    }

    void submit(std::vector<uint32_t> packets) {
        packets.resize((packets.size() + 63) & ~size_t(63)); // 0 is VCN_ENC_CMD_NO_OP
        for (const uint32_t v : packets) g.vw(mem + kRing + wptr * 4, v), wptr = (wptr + 1) % kRingDwords;
        g.flush();
        g.wr(REG(VCN, UVD_RB_WPTR), wptr);
    }
    bool test() { // vcn_v2_0_enc_ring_test_ring, then a fence
        submit({1}); // VCN_ENC_CMD_END
        bool ok = wait_for([&] { return g.rd(REG(VCN, UVD_RB_RPTR)) == wptr; }, 1000);
        if (ok) ok = run({});
        if (!ok) stuck = true;
        printf("The video block's ring %s (status 0x%x)\n", ok ? "works" : "DOES NOT MOVE", g.rd(REG(VCN, UVD_STATUS)));
        return ok;
    }

    bool run(const std::vector<uint32_t> &ib) override {
        if (stuck || ib.size() * 4 > kIbBytes) return false;
        std::vector<uint32_t> p;
        if (!ib.empty()) {
            g.copy(mem + kIb, ib.data(), ib.size() * 4);
            const uint64_t at = g.mc(mem + kIb);
            p = {2, 0, uint32_t(at), uint32_t(at >> 32), uint32_t(ib.size())}; // VCN_ENC_CMD_IB in VMID 0
        }
        const uint64_t at = g.mc(mem + kFence);
        p.insert(p.end(), {3, uint32_t(at), uint32_t(at >> 32), ++fence, 4, 1}); // FENCE, TRAP, END
        submit(p);
        if (wait_for([&] { return g.fresh(mem + kFence) == fence; }, 2000)) return true;
        printf("The video block stopped at fence %u, not %u (status 0x%x, read pointer %u of %u, hub fault 0x%x)\n", g.fresh(mem + kFence),
               fence, g.rd(REG(VCN, UVD_STATUS)), g.rd(REG(VCN, UVD_RB_RPTR)), wptr, g.rd(REG(MMHUB, MMVM_L2_PROTECTION_FAULT_STATUS)));
        stuck = true;
        return false;
    }
    uint64_t address(uint64_t offset) const override { return g.mc(offset); }
    uint32_t interface() const override { return encoder; }

    void stop() { // vcn_v4_0_stop
        if (!powered) return;
        const CardLock lock;
        powered = false;
        const uint32_t lmi = REG(VCN, UVD_LMI_STATUS);
        const uint32_t clean = UVD_LMI_STATUS__VCPU_LMI_WRITE_CLEAN_MASK | UVD_LMI_STATUS__READ_CLEAN_MASK |
                               UVD_LMI_STATUS__WRITE_CLEAN_MASK | UVD_LMI_STATUS__WRITE_CLEAN_RAW_MASK;
        const uint32_t raw = UVD_LMI_STATUS__UMC_READ_CLEAN_RAW_MASK | UVD_LMI_STATUS__UMC_WRITE_CLEAN_RAW_MASK;
        queue_mode(HOLD_OFF);
        bool ok = wait_reg(g, REG(VCN, UVD_STATUS), 7, 2, 1000) && wait_reg(g, lmi, clean, clean, 100); // UVD_STATUS__IDLE
        if (ok) {
            change(REG(VCN, UVD_LMI_CTRL2), 0, UVD_LMI_CTRL2__STALL_ARB_UMC_MASK);
            ok = wait_reg(g, lmi, raw, raw, 100);
        }
        { // a block that hangs as well: the reset is what stops it
            change(REG(VCN, UVD_RB_ARB_CTRL), 0, UVD_RB_ARB_CTRL__VCPU_DIS_MASK);
            change(REG(VCN, UVD_VCPU_CNTL), 0, UVD_VCPU_CNTL__BLK_RST_MASK);
            change(REG(VCN, UVD_VCPU_CNTL), UVD_VCPU_CNTL__CLK_EN_MASK, 0);
            change(REG(VCN, UVD_SOFT_RESET), 0, UVD_SOFT_RESET__LMI_UMC_SOFT_RESET_MASK);
            change(REG(VCN, UVD_SOFT_RESET), 0, UVD_SOFT_RESET__LMI_SOFT_RESET_MASK);
            g.wr(REG(VCN, UVD_STATUS), 0);
            change(REG(VCN, UVD_POWER_STATUS), UVD_POWER_STATUS__UVD_POWER_STATUS_MASK, 1); // TILES_OFF
            uint32_t tiles = 0;
            for (uint32_t shift = 0; shift <= 28; shift += 2) tiles |= shift == 22 ? 0 : 2u << shift; // but for UVDJ
            g.wr(REG(VCN, UVD_PGFSM_CONFIG), tiles);
            ok = wait_reg(g, REG(VCN, UVD_PGFSM_STATUS), 0x3f3fffff, tiles & 0x3f3fffff, 100) && ok;
        }
        if (!ok) printf("The video block did not stop cleanly (status 0x%x, memory 0x%x)\n", g.rd(REG(VCN, UVD_STATUS)), g.rd(lmi));
        smu_call(g, "power down the video block", PPSMC_MSG_PowerDownVcn, uint32_t(g_ip[VCN].inst) << 16);
        g.vw(kVideoRuns, 0), g.flush();
    }
};
