// SPDX-License-Identifier: MIT
// vega10_baco.hpp against a simulated Vega 10 NBIF + THM register file. Checks exact enter/exit ordering,
// zero access to powered-off blocks while in BACO, EnterBaco refusal rollback, timeouts, and dead-link handling.
// ci/vega10_baco_sim.sh builds and runs it.
#include "vega10_baco.hpp"

#include <cstdio>
#include <map>
#include <utility>
#include <vector>

using namespace windfall::amdgpu;

namespace {

struct Chip {
    std::map<uint32_t, uint32_t> reg;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    std::vector<uint32_t> sleeps;
    bool dead = false;
    bool socIdle = true;
    bool capOk = true;
    bool stickExit = false;
    bool stickMode = false;
    bool badAccess = false;
    bool enterMsgOk = true;
    unsigned enterMsgs = 0;

    static bool powered_in_baco(uint32_t r) {
        return r == kVega10RccBifStrap0 || r == kVega10BifDoorbellCntl || r == kVega10BifFbEn ||
               r == kVega10BacoCntl || r == kVega10BiosScratch6 || r == kVega10BiosScratch7 ||
               r == kVega10ThmBacoCntl || r == kVega10BacoCapIndex || r == kVega10BacoCapData;
    }
    uint32_t rd(uint32_t r) {
        if (dead) return 0xffffffffu;
        if ((reg[kVega10BacoCntl] & (BACO_CNTL__BACO_EN_MASK | BACO_CNTL__BACO_MODE_MASK)) && !powered_in_baco(r)) {
            badAccess = true;
            return 0xffffffffu;
        }
        if (r == kVega10BacoCapData) return (capOk && reg[kVega10BacoCapIndex] == kVega10BacoCapValue) ? 1u : 0u;
        if (r == kVega10BacoCntl) {
            uint32_t v = reg[r];
            if (stickMode) return v;
            return (v & BACO_CNTL__BACO_EN_MASK) ? (v | BACO_CNTL__BACO_MODE_MASK) : (v & ~BACO_CNTL__BACO_MODE_MASK);
        }
        if (r == kVega10ThmBacoCntl) {
            uint32_t v = reg[r];
            if (socIdle) v |= THM_BACO_CNTL__SOC_DOMAIN_IDLE_MASK;
            else v &= ~THM_BACO_CNTL__SOC_DOMAIN_IDLE_MASK;
            if (!stickExit && !(reg[kVega10BacoCntl] & BACO_CNTL__BACO_POWER_OFF_MASK)) v &= ~THM_BACO_CNTL__BACO_EXIT_MASK;
            return v;
        }
        return reg[r];
    }
    void wr(uint32_t r, uint32_t v) {
        if (dead) return;
        if ((reg[kVega10BacoCntl] & (BACO_CNTL__BACO_EN_MASK | BACO_CNTL__BACO_MODE_MASK)) && !powered_in_baco(r))
            badAccess = true;
        writes.push_back({r, v});
        reg[r] = v;
    }
    bool smu(uint32_t msg, uint32_t arg) {
        if (msg != PPSMC_MSG_EnterBaco || arg != 0) { badAccess = true; return false; }
        ++enterMsgs;
        return enterMsgOk;
    }
    void sleep(uint32_t ms) { sleeps.push_back(ms); }
};

unsigned g_failed = 0;
void check(bool ok, const char *what) {
    printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    g_failed += !ok;
}

} // namespace

int main() {
    auto rd = [](Chip &c) { return [&](uint32_t r) { return c.rd(r); }; };
    auto wr = [](Chip &c) { return [&](uint32_t r, uint32_t v) { c.wr(r, v); }; };
    auto smu = [](Chip &c) { return [&](uint32_t m, uint32_t a) { return c.smu(m, a); }; };
    auto slp = [](Chip &c) { return [&](uint32_t ms) { c.sleep(ms); }; };

    // 1. Full enter -> exit cycle
    {
        Chip c;
        c.reg[kVega10RccBifStrap0] = RCC_BIF_STRAP0__STRAP_PX_CAPABLE_MASK;
        c.reg[kVega10BifFbEn] = 1;
        c.reg[kVega10ThmBacoCntl] = THM_BACO_CNTL__BACO_PWROKRAW_CNTL_MASK;
        c.reg[kVega10BiosScratch6] = 0x12345678u;
        c.reg[kVega10BiosScratch7] = 0x200u;

        check(!vega10_in_baco(rd(c)), "running card is not in BACO");
        check(vega10_baco_supported(rd(c), wr(c)), "capability handshake + STRAP_PX_CAPABLE");
        c.writes.clear();
        const bool entered = vega10_baco_enter(rd(c), wr(c), smu(c), slp(c), 10);
        check(entered && vega10_in_baco(rd(c)) && c.enterMsgs == 1 && !c.badAccess, "enter reaches BACO cleanly");
        check(c.reg[kVega10BifFbEn] == 0 && (c.reg[kVega10BifDoorbellCntl] & BIF_DOORBELL_CNTL__DOORBELL_MONITOR_EN_MASK),
              "pre_baco_tbl clears FB_EN and enables doorbell monitor");
        check((c.reg[kVega10BacoCntl] & BACO_CNTL__BACO_POWER_OFF_MASK) &&
                  (c.reg[kVega10ThmBacoCntl] & THM_BACO_CNTL__BACO_RESET_EN_MASK) &&
                  !(c.reg[kVega10ThmBacoCntl] & THM_BACO_CNTL__BACO_PWROKRAW_CNTL_MASK),
              "enter_baco_tbl asserts power-off and reset, clears PWROKRAW");

        // Exact order check for exit: 20 ms, POWER_OFF=0, 10 ms, ..., SCRATCH_6=0, SCRATCH_7=0
        c.writes.clear();
        c.sleeps.clear();
        c.reg[kVega10ThmBacoCntl] |= THM_BACO_CNTL__BACO_SB_AXI_FENCE_MASK;
        const bool exited = vega10_baco_exit(rd(c), wr(c), slp(c), 10);
        check(exited && !vega10_in_baco(rd(c)) && !c.badAccess, "exit leaves BACO cleanly with no powered-off accesses");
        check(c.sleeps.size() >= 2 && c.sleeps[0] == 20 && c.sleeps[1] == 10, "exit sleeps 20 ms then 10 ms");
        check(c.reg[kVega10BiosScratch6] == 0 && c.reg[kVega10BiosScratch7] == 0, "clean_baco_tbl clears BIOS_SCRATCH_6/7");
        check((c.reg[kVega10ThmBacoCntl] &
               (THM_BACO_CNTL__BACO_ISO_EN_MASK | THM_BACO_CNTL__BACO_AEB_ISO_EN_MASK |
                THM_BACO_CNTL__BACO_ANA_ISO_EN_MASK | THM_BACO_CNTL__BACO_SOC_REFCLK_OFF_MASK |
                THM_BACO_CNTL__BACO_SOC_VDCI_RESET_MASK | THM_BACO_CNTL__BACO_SMNCLK_MUX_MASK |
                THM_BACO_CNTL__BACO_RESET_EN_MASK | THM_BACO_CNTL__BACO_SB_AXI_FENCE_MASK |
                THM_BACO_CNTL__BACO_EXIT_MASK | THM_BACO_CNTL__BACO_PWROKRAW_CNTL_MASK)) ==
                  THM_BACO_CNTL__BACO_PWROKRAW_CNTL_MASK,
              "exit leaves only PWROKRAW set among THM control bits");
        const size_t n = c.writes.size();
        check(n >= 2 && c.writes[n - 2].first == kVega10BiosScratch6 && c.writes[n - 2].second == 0 &&
                  c.writes[n - 1].first == kVega10BiosScratch7 && c.writes[n - 1].second == 0,
              "SCRATCH_6/7 are written last");
    }

    // 2. Refused EnterBaco rolls back pre_baco_tbl
    {
        Chip c;
        c.reg[kVega10RccBifStrap0] = RCC_BIF_STRAP0__STRAP_PX_CAPABLE_MASK;
        c.reg[kVega10BifFbEn] = 0x55u;
        c.reg[kVega10BifDoorbellCntl] = 0x100u;
        c.reg[kVega10BacoCntl] = 0x0u;
        c.enterMsgOk = false;
        check(!vega10_baco_enter(rd(c), wr(c), smu(c), slp(c), 5), "refused EnterBaco fails");
        check(c.reg[kVega10BifFbEn] == 0x55u && c.reg[kVega10BifDoorbellCntl] == 0x100u && c.reg[kVega10BacoCntl] == 0x0u,
              "refused EnterBaco restores pre_baco_tbl registers");
    }

    // 3. Unsupported card / failed handshake
    {
        Chip c;
        c.capOk = false;
        c.reg[kVega10RccBifStrap0] = RCC_BIF_STRAP0__STRAP_PX_CAPABLE_MASK;
        check(!vega10_baco_supported(rd(c), wr(c)), "failed RSMU handshake is unsupported");
        c.capOk = true;
        c.reg[kVega10RccBifStrap0] = 0;
        check(!vega10_baco_supported(rd(c), wr(c)), "missing STRAP_PX_CAPABLE is unsupported");
    }

    // 4. Timeouts on SOC_DOMAIN_IDLE, EXIT, and BACO_MODE
    {
        Chip c;
        c.reg[kVega10RccBifStrap0] = RCC_BIF_STRAP0__STRAP_PX_CAPABLE_MASK;
        c.socIdle = false;
        check(!vega10_baco_enter(rd(c), wr(c), smu(c), slp(c), 3), "enter times out when SOC_DOMAIN_IDLE stays low");
        check(!(c.reg[kVega10BacoCntl] & BACO_CNTL__BACO_EN_MASK), "BACO_EN not set after SOC_DOMAIN_IDLE timeout");
    }
    {
        Chip c;
        c.reg[kVega10BacoCntl] = BACO_CNTL__BACO_EN_MASK | BACO_CNTL__BACO_MODE_MASK | BACO_CNTL__BACO_POWER_OFF_MASK;
        c.stickExit = true;
        check(!vega10_baco_exit(rd(c), wr(c), slp(c), 3), "exit times out when THM EXIT never clears");
        check(c.reg[kVega10BacoCntl] & BACO_CNTL__BACO_EN_MASK, "BACO_EN kept on EXIT timeout");
    }
    {
        Chip c;
        c.reg[kVega10BacoCntl] = BACO_CNTL__BACO_EN_MASK | BACO_CNTL__BACO_MODE_MASK | BACO_CNTL__BACO_POWER_OFF_MASK;
        c.stickMode = true;
        check(!vega10_baco_exit(rd(c), wr(c), slp(c), 3), "exit times out when BACO_MODE stays high");
    }

    // 5. Dead link (all ones)
    {
        Chip c;
        c.dead = true;
        check(!vega10_in_baco(rd(c)), "dead link is not BACO");
        check(!vega10_baco_exit(rd(c), wr(c), slp(c), 2), "exit refuses dead link");
        check(!vega10_baco_enter(rd(c), wr(c), smu(c), slp(c), 2), "enter refuses dead link");
    }

    if (g_failed) printf("%u checks FAILED\n", g_failed);
    return g_failed ? 1 : 0;
}
