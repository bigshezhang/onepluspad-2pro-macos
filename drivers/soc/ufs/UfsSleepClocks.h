// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 UFS sleep clock gating for NativeUfs (leaves UFS GDSCs untouched: PWRSTS_OFF_ON).
// Hardware spec (facts only): Linux drivers/clk/qcom/gcc-sm8750.c, clk-branch.c,
// drivers/ufs/host/ufs-qcom.c, and sm8750.dtsi at commit 658c139dd9f3f51acd019545febb65f7a7956be2.
#ifndef NATIVE_UFS_SLEEP_CLOCKS_H
#define NATIVE_UFS_SLEEP_CLOCKS_H

#include <stdint.h>
#include "Erhai.h"

namespace ufs_sleep_clocks {

// GCC branch CBCR bits (drivers/clk/qcom/clk-branch.h).
constexpr uint32_t kCbcrEnable = 1U << 0, kCbcrHwCtl = 1U << 1, kCbcrClkOff = 1U << 31;
constexpr uint32_t kCbcrNocFsmShift = 28U, kCbcrNocFsmMask = 7U, kFsmStatusOn = 2U;
// Linux drivers/clk/qcom/clk-branch.c clk_branch_wait(): 10 us delay, 200 us enable poll.
constexpr uint32_t kBranchDelayUs = 10U, kBranchPollUs = 200U;

struct Branch {
  const char *name;
  uint32_t pageOff;
  bool voted;  // gcc-sm8750.c: true = BRANCH_HALT_VOTED + hwcg bit 1; false = BRANCH_HALT_DELAY
};

// Suspend gate order (sm8750.dtsi, ufs-qcom.c, gcc-sm8750.c): HC symbols -> ICE/UniPro ->
// UFS AXI -> GCC_AGGRE_UFS_PHY_AXI_ENABLE -> AHB -> PHY aux. Wake restores strictly in reverse.
constexpr Branch kBranches[] = {
  { "tx_symbol_0",       GCC_UFS_PHY_TX_SYMBOL0_ENABLE - GCC_UFS_PAGE_OFFSET,  false },
  { "rx_symbol_0",       GCC_UFS_PHY_RX_SYMBOL0_ENABLE - GCC_UFS_PAGE_OFFSET,  false },
  { "rx_symbol_1",       GCC_UFS_PHY_RX_SYMBOL1_ENABLE - GCC_UFS_PAGE_OFFSET,  false },
  { "ice_core",          GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET,    true  },
  { "unipro_core",       GCC_UFS_PHY_UNIPRO_CORE_ENABLE - GCC_UFS_PAGE_OFFSET, true  },
  { "ufs_phy_axi",       GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET,         true  },
  { "aggre_ufs_phy_axi", GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET,   true  },
  { "ufs_phy_ahb",       GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET,         true  },
  { "phy_aux",           GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET,     true  },
};
constexpr unsigned kBranchCount = sizeof (kBranches) / sizeof (kBranches[0]);

struct Io {
  void *ctx = nullptr;
  bool hasGcc = false;
  uint32_t (*gccRead) (void *, uint32_t) = nullptr;
  void (*gccWrite) (void *, uint32_t, uint32_t) = nullptr;
  void (*delayUs) (void *, uint32_t) = nullptr;
};

struct State {
  bool active = false;
  uint32_t gatedMask = 0, failedReg = 0;
  const char *failedName = "";
};

inline bool branchEnabledReady (uint32_t v)
{
  return !(v & kCbcrClkOff) || (((v >> kCbcrNocFsmShift) & kCbcrNocFsmMask) == kFsmStatusOn);
}

// Follows Linux drivers/clk/qcom/clk-branch.c clk_branch_wait() + clk_branch2_check_halt():
// - HW_CTL (hwcg_bit = 1) skips halt polling on both enable and disable.
// - BRANCH_HALT_DELAY (both directions) and BRANCH_HALT_VOTED on disable wait 10 us without
//   polling CLK_OFF (another voter or FSM may hold CLK_OFF=0 after ENABLE clears, e.g. phy_aux).
// - BRANCH_HALT_VOTED on enable polls CLK_OFF==0 or NOC_FSM_STATUS==ON up to 200 us.
inline bool branchSet (const Io &io, const Branch &b, bool enable, uint32_t *lastVal)
{
  const uint32_t before = io.gccRead (io.ctx, b.pageOff);
  io.gccWrite (io.ctx, b.pageOff, enable ? (before | kCbcrEnable) : (before & ~kCbcrEnable));
  if (b.voted && (before & kCbcrHwCtl)) {
    *lastVal = io.gccRead (io.ctx, b.pageOff);
    return enable ? ((*lastVal & kCbcrEnable) != 0) : true;
  }
  if (!b.voted || !enable) {
    // drivers/clk/qcom/clk-branch.c: BRANCH_HALT_DELAY or (!enabling && BRANCH_VOTED) -> udelay(10).
    io.delayUs (io.ctx, kBranchDelayUs);
    *lastVal = io.gccRead (io.ctx, b.pageOff);
    return true;
  }
  // drivers/clk/qcom/clk-branch.c clk_branch_wait(): enabling && voted polls up to 200 us.
  for (uint32_t i = 0; i <= kBranchPollUs; ++i) {
    const uint32_t v = io.gccRead (io.ctx, b.pageOff);
    *lastVal = v;
    if (branchEnabledReady (v)) return true;
    if (i < kBranchPollUs) io.delayUs (io.ctx, 1U);
  }
  return false;
}

inline bool ungate (const Io &io, State &st, const char **why)
{
  if (!st.active && !st.gatedMask) return true;
  if (!io.hasGcc) { st = State{}; return true; }
  uint32_t lastVal = 0;
  for (unsigned idx = kBranchCount; idx > 0; --idx) {
    const unsigned i = idx - 1;
    if (!(st.gatedMask & (1U << i))) continue;
    if (!branchSet (io, kBranches[i], true, &lastVal)) {
      st.failedName = kBranches[i].name;
      st.failedReg = lastVal;
      if (why) *why = "UFS GCC clock did not ungate";
      return false;
    }
    st.gatedMask &= ~(1U << i);
  }
  st.active = false;
  st.failedName = "";
  st.failedReg = 0;
  return true;
}

inline bool gate (const Io &io, State &st, const char **why)
{
  if (st.active || !io.hasGcc) return true;
  st = State{};
  uint32_t lastVal = 0;
  for (unsigned i = 0; i < kBranchCount; ++i) {
    if (!(io.gccRead (io.ctx, kBranches[i].pageOff) & kCbcrEnable)) continue;
    st.gatedMask |= (1U << i);
    if (!branchSet (io, kBranches[i], false, &lastVal)) {
      const char *undoWhy = nullptr;
      (void) ungate (io, st, &undoWhy);
      st.failedName = kBranches[i].name;
      st.failedReg = lastVal;
      if (why) *why = "UFS GCC clock did not halt";
      return false;
    }
  }
  st.active = true;
  return true;
}

inline unsigned gatedCount (const State &st)
{
  unsigned n = 0;
  for (unsigned i = 0; i < kBranchCount; ++i) if (st.gatedMask & (1U << i)) ++n;
  return n;
}

}  // namespace ufs_sleep_clocks

#endif  // NATIVE_UFS_SLEEP_CLOCKS_H
