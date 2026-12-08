// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750DpuPerfPlan.h"

#include <cassert>
#include <cstdio>

using namespace pianodpu::perf;

constexpr Timing mode120{120, 2658, 2400, 26, 848};
constexpr Pipe bgra{Format::Bgra8, 848, 2400, 848, 2400};
constexpr Pipe native[]{bgra, bgra, bgra, bgra};

template <unsigned N>
void expect(const DpuPerfPlan<N> &result, uint64_t payload, uint64_t ab,
            uint64_t maxPipe, uint64_t perLmKHz)
{
  assert(result.reject == Reject::None);
  assert(result.linear_payload_kbps == payload);
  assert(result.ab_kbps == ab);
  assert(result.dram_ib_kbps == 800000);
  assert(result.max_pipe_bw_kbps == maxPipe);
  assert(result.per_lm_clk_khz == perLmKHz);
}

void rgbModes()
{
  // 4 × 848 × 2400 × 4 × 120 = 3,907,584,000 B/s of active payload.
  // dpu_plane.c: 848 × 2658 × 120 × 4 = 1,081,912,320 B/s per pipe.
  // Sync + back porch = 232 > 35, so prefill does not dominate.
  // dpu_core_perf.c: AB = 4 × pipe × 1.20; clock = 848 × 2658 × 120 × 1.05.
  const auto full = plan(mode120, native);
  expect(full, 3907584, 5193180, 1298295, 284001);
  assert(full.pipes[0].plane0Bytes == 8140800 && full.pipes[0].plane1Bytes == 0);
  assert(full.pipes[0].fetchBps == 1081912320);
  assert(full.frameNs == 8333333 && full.blankNs == 808878);
  assert(!full.aboveLowBandwidth);

  const Timing mode60{60, 2658, 2400, 26, 848};
  expect(plan(mode60, native), 1953792, 2596590, 649148, 142000);
  // At the same line rate, AB and clock stay constant while active payload halves.
  const Timing longVfp60{60, 5316, 2400, 2684, 848};
  expect(plan(longVfp60, native), 1953792, 5193180, 1298295, 284001);

  // 150% HiDPI: 4522 × 3200 backing. DpuScale.h's bilinear source crops
  // cover 4525 pixels across the four pipes due to seam overlap.
  constexpr Pipe scaled{Format::Bgra8, 1131, 3200, 848, 2400};
  constexpr Pipe atSeam{Format::Bgra8, 1132, 3200, 848, 2400};
  expect(plan(mode120, {scaled, scaled, atSeam, scaled}), 6950400, 6927812, 1733102, 378669);

  // dpu_plane.c:137-143 truncates 3200/2400 to 1 for AB. The pipe
  // clock at lines 176-181 multiplies before dividing, retaining the 4/3 scale.
  constexpr Pipe vertical{Format::Bgra8, 848, 3200, 848, 2400};
  expect(plan(mode120, {vertical, vertical, vertical, vertical}), 5210112, 5193180, 1298295, 378669);
  constexpr Pipe horizontal{Format::Bgra8, 1131, 2400, 848, 2400};
  constexpr Pipe horizontalSeam{Format::Bgra8, 1132, 2400, 848, 2400};
  expect(plan(mode120, {horizontal, horizontal, horizontalSeam, horizontal}), 5212800, 6927812, 1733102, 284001);

  constexpr Pipe rgb{Format::Rgb8, 848, 2400, 848, 2400};
  const auto packed = plan(mode120, {rgb, rgb, rgb, rgb});
  expect(packed, 2930688, 3894885, 973722, 284001);
  assert(packed.pipes[0].plane0Bytes == 6105600 && packed.pipes[0].plane1Bytes == 0);
}

void videoLayers()
{
  // A 3840 × 2160 source scales to the full 3392 px panel width and 1908 px
  // active height. Each pipe fetches 960 × 2160 luma samples and 480 × 1080 UV pairs.
  constexpr Pipe nv12{Format::Nv12Video, 960, 2160, 848, 1908};
  constexpr Pipe nv12Full{Format::Nv12Full, 960, 2160, 848, 1908};
  constexpr Pipe p010{Format::P010, 960, 2160, 848, 1908};
  const auto video8 = plan(mode120, {nv12, nv12, nv12, nv12});
  const auto video10 = plan(mode120, {p010, p010, p010, p010});
  // Active payload × 4 pipes × 120 Hz = 1,492,992,000 and 2,985,984,000 B/s.
  assert(video8.pipes[0].plane0Bytes == 2073600 && video8.pipes[0].plane1Bytes == 1036800);
  assert(video10.pipes[0].plane0Bytes == 4147200 && video10.pipes[0].plane1Bytes == 2073600);
  // dpu_plane.c:129-155 uses fmt->bpp=2 for both formats (mdp_format.c)
  // and floors 2160/1908 to 1. Each pipe contributes 960 × 2658 × 120 × 2 B/s.
  assert(video8.pipes[0].fetchBps == 612403200 && video10.pipes[0].fetchBps == 612403200);
  expect(video8, 1492992, 2939536, 734884, 321511);
  expect(video10, 2985984, 2939536, 734884, 321511);
  expect(plan(mode120, {nv12Full, nv12Full, nv12Full, nv12Full}), 1492992, 2939536, 734884, 321511);

  // An extra RGB layer adds to AB. Max-pipe comes from RGB, and the
  // clock comes from the vertically downscaled video pipe.
  expect(plan(mode120, {bgra, bgra, bgra, bgra, nv12, nv12, nv12, nv12}), 5400576, 8132715, 1298295, 321511);
  expect(plan(mode120, {bgra, bgra, bgra, bgra, p010, p010, p010, p010}), 6893568, 8132715, 1298295, 321511);
}

void prefillAndLimits()
{
  // Short blanking: the Linux 35-line prefill fits in only 20 lines.
  const Timing shortBlank{120, 2420, 2400, 4, 848};
  expect(plan(shortBlank, native), 3907584, 8274310, 2068578, 258572);
  // Long VFP: back porch + sync <= 35 but full blanking >= 35.
  const Timing longFrontPorch{120, 2658, 2400, 242, 848};
  expect(plan(longFrontPorch, native), 3907584, 5193180, 1298295, 284001);

  // Floor 7/3 to 2 before fetch, then floor prefill (4 × 7 × 4 × 2 × 35)/3.
  const auto fractional = plan({1, 7, 4, 1, 4}, {{Format::Bgra8, 4, 7, 4, 3}});
  assert(fractional.pipes[0].fetchBps == 2613);
  assert(fractional.pipes[0].coreHz == 65); // floor(4 × 7 × 7/3)
  expect(fractional, 1, 4, 4, 0);

  // floor(10 × 31 × 2 × 35/26) = 834 B/s. AB truncates 1000.8 B/s
  // to 1000 B/s before the rounded-up conversion to kB/s.
  const auto abFraction = plan({1, 31, 5, 0, 10}, {{Format::Nv12Video, 10, 4, 10, 4}});
  assert(abFraction.pipes[0].fetchBps == 834);
  expect(abFraction, 1, 1, 1, 0);

  const Timing limitMode{1000, 100, 1, 0, 1};
  const auto low = plan(limitMode, {{Format::Bgra8, 39375, 1, 1, 1}});
  const auto aboveLow = plan(limitMode, {{Format::Bgra8, 39376, 1, 1, 1}});
  const auto high = plan(limitMode, {{Format::Bgra8, 59375, 1, 1, 1}});
  const auto aboveHigh = plan(limitMode, {{Format::Bgra8, 59376, 1, 1, 1}});
  assert(low.reject == Reject::None && low.ab_kbps == 18900000 && !low.aboveLowBandwidth);
  assert(aboveLow.reject == Reject::None && aboveLow.aboveLowBandwidth);
  assert(high.reject == Reject::None && high.ab_kbps == 28500000 && high.aboveLowBandwidth);
  assert(aboveHigh.reject == Reject::AboveHighBandwidth && aboveHigh.ab_kbps == 28500480);
}

void invalidInputs()
{
  assert(plan({0, 2658, 2400, 26, 848}, native).reject == Reject::ZeroRefresh);
  assert(plan({120, 2658, 0, 26, 848}, native).reject == Reject::ZeroSize);
  assert(plan({120, 2400, 2400, 0, 848}, native).reject == Reject::InvalidBlanking);
  assert(plan({120, 2658, 2400, 259, 848}, native).reject == Reject::InvalidBlanking);
  assert(plan(mode120, {{Format::Bgra8, 0, 2400, 848, 2400}}).reject == Reject::ZeroSize);
  assert(plan(mode120, {{Format::Bgra8, 848, 2400, 848, 0}}).reject == Reject::ZeroSize);
  assert(plan(mode120, {{Format{}, 848, 2400, 848, 2400}}).reject == Reject::UnsupportedFormat);
  assert(plan(mode120, {{Format::Nv12Video, 959, 2160, 848, 1908}}).reject == Reject::ChromaAlignment);
  assert(plan(mode120, {{Format::P010, 960, 2159, 848, 1908}}).reject == Reject::ChromaAlignment);

  constexpr uint32_t max = UINT32_MAX;
  const Timing extreme{1, max, 1, 0, 1};
  constexpr Pipe largeFetch{Format::Bgra8, 1000000000, 1, 1, 1};
  assert(plan(mode120, {{Format::Bgra8, max, max, 848, 2400}}).reject == Reject::Overflow);
  assert(plan(extreme, {largeFetch, largeFetch}).reject == Reject::Overflow);  // sum
  assert(plan(extreme, {largeFetch}).reject == Reject::Overflow);             // margin
  assert(plan({max, max, 1, 0, max}, native).reject == Reject::Overflow);      // clock floor

  // With no vertical scale, fetch fits. The P010 planes fit at 16e18 and
  // 8e18 bytes, but their sum overflows.
  constexpr Pipe largeP010{Format::P010, 4000000000u, 2000000000u, 1, 2000000000u};
  assert(plan({1, 36, 1, 0, 1}, {largeP010}).reject == Reject::Overflow);
  // One blank line: the 528e15 B/s base fits, but ×35 overflows.
  const Timing oneBlankLine{1000000000, 2, 1, 0, 1};
  assert(plan(oneBlankLine, {{Format::Bgra8, 66000000, 1, 1, 1}}).reject == Reject::Overflow);
  // Fetch and its margin fit. The mixer floor is 1e18 Hz, so ×105 overflows.
  assert(plan({1, 1000000000, 1, 0, 1000000000}, {{Format::Bgra8, 1, 1, 1, 1}}).reject == Reject::Overflow);
}

int main()
{
  rgbModes();
  videoLayers();
  prefillAndLimits();
  invalidInputs();
  puts("DpuPerfPlan: RGB, YUV, prefill, limits and rejection cases passed");
}
