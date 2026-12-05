// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8750 UFS sleep clock gating (UfsSleepClocks.h).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "UfsSleepClocks.h"

namespace {

using namespace ufs_sleep_clocks;

enum class OpKind : uint8_t { GccOff, GccOn };

struct Op {
  OpKind kind;
  uint32_t off;
  uint32_t val;
};

struct MockHw {
  uint32_t gccRegs[0x400] = {};
  uint32_t totalDelayUs = 0;

  // Fault/behavior injection hooks
  uint32_t noClkOffOnDisableOff = 0xffffffffU;  // stays CLK_OFF=0 on disable (real board phy_aux: 0x08000000)
  uint32_t fsmOnOnlyOnEnableOff = 0xffffffffU;  // keeps CLK_OFF=1 but sets NOC_FSM_STATUS=ON (2) on enable
  uint32_t stuckOnBranchOff = 0xffffffffU;      // never clears CLK_OFF on enable
  unsigned stuckOnRemaining = 0;

  std::vector<Op> ops;

  MockHw ()
  {
    for (unsigned i = 0; i < kBranchCount; ++i) {
      gccRegs[kBranches[i].pageOff >> 2] = 0x08000001U;
    }
    gccRegs[(GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = 0x88000003U;
    gccRegs[(GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = 0x08004001U;
  }

  uint32_t readGcc (uint32_t off) const { return gccRegs[off >> 2]; }

  void writeGcc (uint32_t off, uint32_t v)
  {
    const bool enable = (v & kCbcrEnable) != 0;
    ops.push_back ({ enable ? OpKind::GccOn : OpKind::GccOff, off, v });
    if (!enable) {
      gccRegs[off >> 2] = (off == noClkOffOnDisableOff) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
    } else {
      if (off == stuckOnBranchOff && stuckOnRemaining > 0) {
        --stuckOnRemaining;
        gccRegs[off >> 2] = (v | kCbcrClkOff) & ~(kCbcrNocFsmMask << kCbcrNocFsmShift);
        return;
      }
      if (off == fsmOnOnlyOnEnableOff) {
        gccRegs[off >> 2] = (v | kCbcrClkOff) | (kFsmStatusOn << kCbcrNocFsmShift);
      } else if (v & kCbcrHwCtl) {
        gccRegs[off >> 2] = v | kCbcrClkOff;
      } else {
        gccRegs[off >> 2] = v & ~kCbcrClkOff;
      }
    }
  }

  Io makeIo (bool hasGcc = true)
  {
    Io io;
    io.ctx = this;
    io.hasGcc = hasGcc;
    io.gccRead = [] (void *c, uint32_t off) { return static_cast<MockHw *> (c)->readGcc (off); };
    io.gccWrite = [] (void *c, uint32_t off, uint32_t v) { static_cast<MockHw *> (c)->writeGcc (off, v); };
    io.delayUs = [] (void *c, uint32_t us) { static_cast<MockHw *> (c)->totalDelayUs += us; };
    return io;
  }
};

// 1. All 9 GCC branch clocks gate in HC->bridge->PHY order and restore strictly in reverse.
void testOrderAndHwCtl ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, &why));
  assert (st.active && gatedCount (st) == kBranchCount);
  assert (hw.ops.size () == kBranchCount);
  for (unsigned i = 0; i < kBranchCount; ++i) {
    assert (hw.ops[i].kind == OpKind::GccOff && hw.ops[i].off == kBranches[i].pageOff);
    assert ((hw.readGcc (kBranches[i].pageOff) & kCbcrEnable) == 0);
  }
  // 8 non-HW_CTL branches delay 10 us each on disable; HW_CTL (AHB) skips wait (clk_branch_in_hwcg_mode).
  assert (hw.totalDelayUs == 8 * kBranchDelayUs);
  assert (hw.ops[5].off == GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[6].off == GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[7].off == GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[8].off == GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET);

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0 && hw.ops.size () == kBranchCount);
  for (unsigned i = 0; i < kBranchCount; ++i) {
    const unsigned expected = kBranchCount - 1 - i;
    assert (hw.ops[i].kind == OpKind::GccOn && hw.ops[i].off == kBranches[expected].pageOff);
    assert ((hw.readGcc (kBranches[expected].pageOff) & kCbcrEnable) != 0);
  }
  const uint32_t ahb = hw.readGcc (GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert ((ahb & (kCbcrEnable | kCbcrHwCtl | kCbcrClkOff)) == (kCbcrEnable | kCbcrHwCtl | kCbcrClkOff));
}

// 2. Real SM8750 hardware regression: phy_aux (BRANCH_HALT_VOTED) reads 0x08000000 (CLK_OFF=0) after
//    ENABLE is cleared; disable must succeed with 10 us delay per clk-branch.c, and enable accepts NOC_FSM_STATUS=ON.
void testVotedDisableNoClkOffAndFsmReady ()
{
  MockHw hw;
  hw.noClkOffOnDisableOff = GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET;
  hw.fsmOnOnlyOnEnableOff = GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, &why));
  assert (st.active && gatedCount (st) == kBranchCount);
  assert (hw.readGcc (GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET) == 0x08000000U);

  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0);
  const uint32_t aggre = hw.readGcc (GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (branchEnabledReady (aggre) && (aggre & kCbcrEnable) != 0);
}

// 3. Pre-disabled optional clocks are neither written on suspend nor enabled on resume.
void testSkipAlreadyDisabledClocks ()
{
  MockHw hw;
  hw.gccRegs[(GCC_UFS_PHY_RX_SYMBOL1_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = kCbcrClkOff;
  hw.gccRegs[(GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = kCbcrClkOff;

  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();
  assert (gate (io, st, &why));
  assert (gatedCount (st) == kBranchCount - 2);
  assert ((st.gatedMask & (1U << 2)) == 0);  // rx_symbol_1
  assert ((st.gatedMask & (1U << 3)) == 0);  // ice_core

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (hw.ops.size () == kBranchCount - 2);
  assert ((hw.readGcc (GCC_UFS_PHY_RX_SYMBOL1_ENABLE - GCC_UFS_PAGE_OFFSET) & kCbcrEnable) == 0);
  assert ((hw.readGcc (GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET) & kCbcrEnable) == 0);
}

// 4. Idempotency and conservative no-op when GCC is unmapped.
void testIdempotencyAndUnmappedGcc ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (ungate (io, st, &why));
  assert (hw.ops.empty ());

  assert (gate (io, st, &why));
  const size_t firstOps = hw.ops.size ();
  assert (gate (io, st, &why));
  assert (hw.ops.size () == firstOps);

  assert (ungate (io, st, &why));
  const size_t afterWakeOps = hw.ops.size ();
  assert (ungate (io, st, &why));
  assert (hw.ops.size () == afterWakeOps);

  MockHw hw2;
  State st2;
  const Io noGcc = hw2.makeIo (false);
  assert (gate (noGcc, st2, &why));
  assert (hw2.ops.empty () && !st2.active);
  assert (ungate (noGcc, st2, &why));
  assert (hw2.ops.empty ());
}

// 5. Resumable wake retry: transient ungate timeout on ufs_phy_axi succeeds on retry without repeating earlier items.
void testWakeRetryResumable ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, &why));
  hw.ops.clear ();

  hw.stuckOnBranchOff = GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET;
  hw.stuckOnRemaining = 1;
  assert (!ungate (io, st, &why));
  assert (st.active);
  assert (std::strcmp (st.failedName, "ufs_phy_axi") == 0);
  // phy_aux (8), AHB (7), and aggre_ufs_phy_axi (6) already cleared; 5..0 remain.
  assert ((st.gatedMask & ((1U << 8) | (1U << 7) | (1U << 6))) == 0);
  assert ((st.gatedMask & (1U << 5)) != 0);

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0);
  // Retry only restored branches 5..0 (6 ops), without re-touching phy_aux, AHB, or aggre AXI.
  assert (hw.ops.size () == 6);
  assert (hw.ops[0].kind == OpKind::GccOn && hw.ops[0].off == GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[5].kind == OpKind::GccOn && hw.ops[5].off == GCC_UFS_PHY_TX_SYMBOL0_ENABLE - GCC_UFS_PAGE_OFFSET);
}

}  // namespace

int main ()
{
  testOrderAndHwCtl ();
  testVotedDisableNoClkOffAndFsmReady ();
  testSkipAlreadyDisabledClocks ();
  testIdempotencyAndUnmappedGcc ();
  testWakeRetryResumable ();
  std::printf ("ufs-sleep-clocks: all 5 host tests passed\n");
  return 0;
}
