// SPDX-License-Identifier: MIT
// Starts the video block (VCN) of a running card and gives it work, for gfx11.cpp (VCN 4.0) and gfx12.cpp (VCN 5.0), which
// define VCN5, NAVI33 and kPteUc.
//
// The sequence follows Linux amdgpu at v6.18 (MIT, Copyright Advanced Micro Devices, Inc.): vcn_v4_0.c and vcn_v5_0_0.c with
// DPG (the block saves power by itself between frames; without it Navi 32 does not let the firmware start), vcn_v2_0.c
// (packets), amdgpu_vcn.c and amdgpu_vcn.h. What the block uses is in VRAM, but for decoded pictures (share()), and the CPU
// polls a fence: no interrupts or doorbells.
#if VCN5
constexpr const char *kVideoFirmware = "/vcn_5_0_0.bin";
constexpr uint32_t kVideoFirst = 0x100;    // vcn_v5_0_0.h: where the registers begin that aren't always on
constexpr uint32_t kVideoPresent = 1u << 2; // what the firmware's settings hold: the unified queue
#define MMVM_FAULT_STATUS MMVM_L2_PROTECTION_FAULT_STATUS_LO32
#define UVD_TILES UVD_IPX_DLDO_STATUS
#else
constexpr const char *kVideoFirmware = NAVI33 ? "/vcn_4_0_4.bin" : "/vcn_4_0_0.bin";
constexpr uint32_t kVideoFirst = 0xc0;
constexpr uint32_t kVideoPresent = 1u << 2 | 1u << 11; // also the SMU's interface (0: a card's)
#define MMVM_FAULT_STATUS MMVM_L2_PROTECTION_FAULT_STATUS
#define UVD_TILES UVD_PGFSM_STATUS
#endif
constexpr uint64_t kVideo = 184 * kMiB, kVideoBytes = 2 * kMiB; // not a client's: a killed process leaves the block running
constexpr uint64_t kVideoShare = 32 * kMiB;                     // where the block finds shared RAM, in VMID 0's page table
constexpr uint64_t kVideoRuns = kPspFence + 0x100;              // not 0 while it does; a new start of the card clears it
#define OF(ip, name) REG(ip, name) // a name that is a macro
struct Vcn final : VideoBlock {
    // Offsets in its own memory
    static constexpr uint32_t kStackBytes = 128u << 10, kContext = 0, kContextBytes = 512u << 10;
    static constexpr uint32_t kShared = kContext + kContextBytes, kRing = kShared + 0x1000, kRingDwords = 512, kFence = kRing + 0x1000,
                              kIb = kFence + 0x1000, kIbBytes = 0x4000, kImage = 1u << 20;
    static constexpr uint32_t kQueue = kShared + 16; // amdgpu_vcn4_fw_shared.sq, and 5's: is_enabled, queue_mode, queue_status
    enum { RING_RESET = 1, HOLD_OFF = 2 };           // fw_queue_mode
    static_assert(kIb + kIbBytes <= kImage && kVideo + kVideoBytes <= kWorkEnd && kVideoRuns < kFaultPage);

    Bus bus; // the caller's may go before this does
    Gpu g;
    static constexpr uint64_t mem = kVideo;
    uint32_t encoder = 0, wptr = 0, fence = 0;
    bool powered = false, stuck = false;
    std::vector<HostMemory> shared;
    uint64_t arrival = 0; // the shared RAM's last page

    explicit Vcn(const Bus &b) : bus(b), g(bus) {}
    Vcn(const Vcn &) = delete;
    ~Vcn() override { stop(); }

    void change(uint32_t reg, uint32_t clear, uint32_t set) const { g.wr(reg, (g.rd(reg) & ~clear) | set); }
    void queue_mode(uint32_t mode) const { g.vw(mem + kQueue, 1 | mode << 8), g.flush(); }

    bool start(const char *fwDir) {
        const CardLock lock;
        if (!open_gpu(g, false)) return false;
        const IpInfo &ip = g_ip[VCN];
        if (!ip.found || ip.major != 4 + VCN5 || ip.minor || ip.rev != (NAVI33 ? 4 : 0)) return printf("No video encoder this code knows\n"), false;
        if (!g.psp_runs()) return printf("The PSP does not run: run gfx-init first\n"), false;
        if (g.fresh(kVideoRuns)) {
            printf("An earlier process left the video block running\n");
            powered = true, stop();
        }
        std::vector<uint8_t> file;
        if (!load_file(std::string(fwDir) + kVideoFirmware, file)) return false;
        const Bytes b{file};
        const uint32_t version = b.u32(16), bytes = b.u32(20);
        encoder = version >> 12 & 0xff;
        printf("Video firmware: encoder %u.%u, revision %u; block %u\n", version >> 20 & 0xf, encoder, version & 0xfff, ip.inst);
        Image image;
        if ((version >> 20 & 0xf) != 1 || !cut(file, "video", ip.inst ? GFX_FW_TYPE_VCN1 : GFX_FW_TYPE_VCN, b.u32(24), bytes, image) ||
            image.data.size() > kVideoBytes - kImage)
            return printf("The video firmware has an unknown layout\n"), false;
        image.data.resize((image.data.size() + 0xfff) & ~size_t(0xfff));
        g.pspFence = g.fresh(kPspFence); // an earlier process counted it up
        if (!load_ip_firmware(g, image, mem + kImage)) return false;
        g.fill(mem, kImage, 0);
        g.vw(mem + kShared, kVideoPresent);
        queue_mode(0);
        if (!smu_call(g, "power up the video block", PPSMC_MSG_PowerUpVcn, uint32_t(ip.inst) << 16)) return false;
        powered = true;
        g.vw(kVideoRuns, 1), g.flush();
        return boot() && test();
    }

    // The registers that say what its processor runs and where are the PSP's to write: from here they take no value. It
    // takes them as a list of (address within the block, value), which it also runs again after each power saving.
    std::vector<uint32_t> list;
    void later(uint32_t offset, uint32_t value) { // SOC15_DPG_MODE_OFFSET: the always-on registers come first
        list.push_back(offset >= kVideoFirst ? offset - kVideoFirst : offset + 0xc000), list.push_back(value);
    }
#define LATER(name, value) later(reg##name, value)

    bool boot() { // vcn_v4_0_start_dpg_mode, vcn_v5_0_0_start_dpg_mode
        const auto window = [&](uint32_t low, uint32_t high, uint64_t mc) { later(low, uint32_t(mc)), later(high, uint32_t(mc >> 32)); };
        change(REG(VCN, UVD_POWER_STATUS), UVD_POWER_STATUS__UVD_POWER_STATUS_MASK, 1);
        change(REG(VCN, UVD_POWER_STATUS), 0, UVD_POWER_STATUS__UVD_PG_MODE_MASK | UVD_POWER_STATUS__UVD_PG_EN_MASK);
        // Linux leaves this card's clock gating to the block itself (AMD_CG_SUPPORT_VCN_MGCG)
        const uint32_t cntl = FIELD(UVD_VCPU_CNTL, PRB_TIMEOUT_VAL, 0xff) | UVD_VCPU_CNTL__CLK_EN_MASK;
        change(REG(MMHUB, MMVM_L2_PROTECTION_FAULT_CNTL), 0, MMVM_L2_PROTECTION_FAULT_CNTL__CLEAR_PROTECTION_FAULT_STATUS_ADDR_MASK); // so report() shows ours
        list.clear();
        LATER(UVD_VCPU_CNTL, cntl | UVD_VCPU_CNTL__BLK_RST_MASK);
        LATER(UVD_MASTINT_EN, 0);
        LATER(UVD_LMI_CTRL, UVD_LMI_CTRL__WRITE_CLEAN_TIMER_EN_MASK | UVD_LMI_CTRL__REQ_MODE_MASK | UVD_LMI_CTRL__CRC_RESET_MASK |
                                UVD_LMI_CTRL__MASK_MC_URGENT_MASK | UVD_LMI_CTRL__DATA_COHERENCY_EN_MASK |
                                UVD_LMI_CTRL__VCPU_DATA_COHERENCY_EN_MASK | FIELD(UVD_LMI_CTRL, WRITE_CLEAN_TIMER, 8) | 0x100000);
#if !VCN5
        LATER(UVD_MPC_CNTL, FIELD(UVD_MPC_CNTL, REPLACEMENT_MODE, 2));
        LATER(UVD_MPC_SET_MUXA0, FIELD(UVD_MPC_SET_MUXA0, VARA_1, 1) | FIELD(UVD_MPC_SET_MUXA0, VARA_2, 2) |
                                     FIELD(UVD_MPC_SET_MUXA0, VARA_3, 3) | FIELD(UVD_MPC_SET_MUXA0, VARA_4, 4));
        LATER(UVD_MPC_SET_MUXB0, FIELD(UVD_MPC_SET_MUXB0, VARB_1, 1) | FIELD(UVD_MPC_SET_MUXB0, VARB_2, 2) |
                                     FIELD(UVD_MPC_SET_MUXB0, VARB_3, 3) | FIELD(UVD_MPC_SET_MUXB0, VARB_4, 4));
        LATER(UVD_MPC_SET_MUX, FIELD(UVD_MPC_SET_MUX, SET_1, 1) | FIELD(UVD_MPC_SET_MUX, SET_2, 2));
#endif
        // vcn_v4_0_mc_resume_dpg_mode; 0: the PSP knows where it put the firmware and its stack
        window(regUVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH, 0);
        LATER(UVD_VCPU_CACHE_OFFSET0, 0);
        LATER(UVD_VCPU_CACHE_SIZE0, 0);
        window(regUVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH, 0);
        LATER(UVD_VCPU_CACHE_OFFSET1, 0);
        LATER(UVD_VCPU_CACHE_SIZE1, kStackBytes);
        window(regUVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW, regUVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH, g.mc(mem + kContext));
        LATER(UVD_VCPU_CACHE_OFFSET2, 0);
        LATER(UVD_VCPU_CACHE_SIZE2, kContextBytes);
        window(regUVD_LMI_VCPU_NC0_64BIT_BAR_LOW, regUVD_LMI_VCPU_NC0_64BIT_BAR_HIGH, g.mc(mem + kShared));
        LATER(UVD_VCPU_NONCACHE_OFFSET0, 0);
        LATER(UVD_VCPU_NONCACHE_SIZE0, 0x1000);
        LATER(UVD_GFX10_ADDR_CONFIG, g.rd(REG(GC, GB_ADDR_CONFIG)));
        LATER(UVD_VCPU_CNTL, cntl);
        LATER(UVD_LMI_CTRL2, FIELD(UVD_LMI_CTRL2, RE_OFLD_MIF_WR_REQ_NUM, 0x1f));
        LATER(UVD_MASTINT_EN, UVD_MASTINT_EN__VCPU_EN_MASK);
        Image image;
        image.name = "video registers", image.type = g_ip[VCN].inst ? GFX_FW_TYPE_VCN1_RAM : GFX_FW_TYPE_VCN0_RAM;
        const auto *bytes = reinterpret_cast<const uint8_t *>(list.data());
        image.data.assign(bytes, bytes + list.size() * 4);
        if (!load_ip_firmware(g, image, mem + kImage)) return false; // amdgpu_vcn_psp_update_sram
        // The ring, which UVD_RB_WPTR moves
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
        g.wr(REG(VCN, VCN_RB1_DB_CTRL), 0);
        g.rd(REG(VCN, UVD_STATUS));
        return true;
    }
#undef LATER

    void report() const { // for a block that does not answer
        const struct { const char *name; uint32_t reg; } all[] = {
            {"status", REG(VCN, UVD_STATUS)}, {"processor", REG(VCN, UVD_VCPU_CNTL)}, {"power", REG(VCN, UVD_POWER_STATUS)},
            {"tiles", OF(VCN, UVD_TILES)}, {"memory", REG(VCN, UVD_LMI_STATUS)}, {"pause", REG(VCN, UVD_DPG_PAUSE)},
            {"code", REG(VCN, UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW)}, {"ring", REG(VCN, VCN_RB_ENABLE)}, {"read", REG(VCN, UVD_RB_RPTR)},
            {"write", REG(VCN, UVD_RB_WPTR)}, {"hub fault", OF(MMHUB, MMVM_FAULT_STATUS)},
            {"at page", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_ADDR_LO32)}, {"and", REG(MMHUB, MMVM_L2_PROTECTION_FAULT_ADDR_HI32)}};
        printf(" ");
        for (const auto &r : all) printf(" %s 0x%x", r.name, g.rd(r.reg));
        unsigned context = 0; // what its processor wrote
        for (uint32_t i = 0; i < kContextBytes; i += 4) context += g.fresh(mem + kContext + i) != 0;
        printf(", context %u dwords\n", context);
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
        if (!ok) stuck = true, report();
        printf("The video block %s\n", ok ? "runs" : "DOES NOT ANSWER");
        return ok;
    }

    bool run(const std::vector<uint32_t> &ib, VideoWork = VideoWork::Decode) override {
        if (stuck || ib.size() * 4 > kIbBytes) return false;
        std::vector<uint32_t> p;
        if (!ib.empty()) {
            g.copy(mem + kIb, ib.data(), ib.size() * 4);
            const uint64_t at = g.mc(mem + kIb);
            p = {2, 0, uint32_t(at), uint32_t(at >> 32), uint32_t(ib.size())}; // VCN_ENC_CMD_IB in VMID 0
        }
        const uint64_t at = g.mc(mem + kFence);
        p.insert(p.end(), {3, uint32_t(at), uint32_t(at >> 32), ++fence, 4, 1}); // FENCE, TRAP, END
        // A fence in shared RAM comes after the pictures there, on the same way
        volatile uint32_t *const arrived = shared.empty() ? nullptr : reinterpret_cast<volatile uint32_t *>(shared.back().cpu + shared.back().bytes - 4096);
        if (arrived) p.insert(p.end() - 2, {3, uint32_t(arrival), uint32_t(arrival >> 32), fence});
        submit(p);
        if (wait_for([&] { return g.fresh(mem + kFence) == fence && (!arrived || (discard_cache(arrived, 4), *arrived == fence)); }, 2000))
            return true;
        printf("The video block stopped at fence %u, not %u\n", g.fresh(mem + kFence), fence);
        report();
        stuck = true;
        return false;
    }
    uint64_t address(uint64_t offset) const override { return g.mc(offset); }
    uint32_t interface() const override { return encoder; }
    uint32_t generation() const override { return 4 + VCN5; }

    // amdgpu_vm.h: AMDGPU_PTE_VALID, SYSTEM, SNOOPED, READABLE, WRITEABLE; without RAM the fault page again (start_mmhub)
    bool point(bool there) {
        uint64_t entry = kGartTable + kVideoShare / 4096 * 8;
        for (const HostMemory &m : shared)
            for (uint64_t at = 0; at < m.bytes; at += 4096, entry += 8) {
                const uint64_t pte = (there ? (m.bus + at) | 0x67 : g.pa(kFaultPage) | 0x71) | kPteUc;
                g.vw(entry, uint32_t(pte)), g.vw(entry + 4, uint32_t(pte >> 32));
            }
        g.flush();
        bool ok = false;
        FLUSH_HUB(g, MMHUB, MM, ok);
        if (!there) shared.clear();
        return ok;
    }
    uint64_t share(const std::vector<HostMemory> &pieces) override {
        if (!shared.empty() && shared == pieces) return kVideoShare;
        uint64_t bytes = 0;
        for (const HostMemory &m : pieces) {
            if (!m.bus || !m.bytes || (m.bus | m.bytes) % 4096) return 0;
            bytes += m.bytes;
        }
        if (stuck || !bytes || bytes > kGartBytes - kVideoShare) return 0;
        const CardLock lock;
        if (!shared.empty()) point(false);
        shared = pieces;
        if (point(true)) return arrival = kVideoShare + bytes - 4096, kVideoShare;
        printf("The video block does not get RAM: the TLB flush timed out\n"), point(false);
        return 0;
    }

    void stop() { // vcn_v4_0_stop_dpg_mode
        if (!powered) return;
        const CardLock lock;
        powered = false;
        const uint32_t power = REG(VCN, UVD_POWER_STATUS), off = UVD_POWER_STATUS__UVD_POWER_STATUS_MASK;
        const bool ok = wait_reg(g, power, off, 1, 100) &&
                        wait_reg(g, REG(VCN, UVD_RB_RPTR), ~0u, g.rd(REG(VCN, UVD_RB_WPTR)), 1000) && wait_reg(g, power, off, 1, 100);
        if (!ok) printf("The video block did not stop cleanly (power 0x%x)\n", g.rd(power));
        change(power, UVD_POWER_STATUS__UVD_PG_MODE_MASK, 0);
        g.rd(power);
        smu_call(g, "power down the video block", PPSMC_MSG_PowerDownVcn, uint32_t(g_ip[VCN].inst) << 16);
        if (!shared.empty()) point(false);
        g.vw(kVideoRuns, 0), g.flush();
    }
};
#undef OF
#undef MMVM_FAULT_STATUS
#undef UVD_TILES
