// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianodpu::perf {

// linux-sm8750@658c139d, catalog/dpu_12_0_sm8750.h:439-465.
constexpr uint64_t kPrefillLines = 35;
constexpr uint64_t kMinDramIbKBps = 800000;
constexpr uint64_t kLowBwKBps = 18900000, kHighBwKBps = 28500000;
constexpr uint64_t kBwPercent = 120, kClockPercent = 105;

constexpr uint32_t fourCC(char a, char b, char c, char d)
{
  return uint32_t(a) << 24 | uint32_t(b) << 16 | uint32_t(c) << 8 | uint32_t(d);
}

// CoreVideo/CVPixelBuffer.h. RGB8 is packed 24-bit RGB.
enum class Format : uint32_t {
  Bgra8 = fourCC('B', 'G', 'R', 'A'),
  Rgb8 = 24,
  Nv12Video = fourCC('4', '2', '0', 'v'),
  Nv12Full = fourCC('4', '2', '0', 'f'),
  P010 = fourCC('x', '4', '2', '0'),
};

enum class Reject {
  None, ZeroSize, ZeroRefresh, InvalidBlanking, UnsupportedFormat, ChromaAlignment,
  Overflow, AboveHighBandwidth,
};

struct Timing {
  uint32_t refreshHz, vtotal, activeHeight, frontPorchLines, mixerWidth;
};

// A linear source crop and its destination on one fetch pipe. The caller
// supplies each crop, including any scaler overlap at split boundaries.
struct Pipe {
  Format format;
  uint32_t srcWidth, srcHeight, dstWidth, dstHeight;
};

struct PipeDemand {
  uint64_t plane0Bytes = 0, plane1Bytes = 0; // active bytes per frame
  uint64_t fetchBps = 0, coreHz = 0;        // before the core perf margins
};

template <unsigned N>
struct DpuPerfPlan {
  Reject reject = Reject::None;
  uint64_t linear_payload_kbps = 0; // active Y + UV or packed RGB at refresh, rounded up to kB/s
  uint64_t ab_kbps = 0;             // Linux real-time admission bandwidth, in kB/s
  uint64_t dram_ib_kbps = 0, max_pipe_bw_kbps = 0;
  uint64_t per_lm_clk_khz = 0;
  uint64_t frameNs = 0, blankNs = 0;
  bool aboveLowBandwidth = false;
  PipeDemand pipes[N] = {};
};

namespace detail {

constexpr uint64_t roundUp(uint64_t value, uint64_t divisor)
{
  return value / divisor + (value % divisor != 0);
}

inline Reject pipeDemand(const Pipe &pipe, uint64_t lineRate, uint64_t prefillWindow, PipeDemand &out)
{
  if (!pipe.srcWidth || !pipe.srcHeight || !pipe.dstWidth || !pipe.dstHeight)
    return Reject::ZeroSize;
  unsigned bytesPerPixel, linuxBpp;
  unsigned bytesPerChromaPair = 0;
  // disp/mdp_format.c:267-285,308-327,366-384,497-520. Both linear YUV
  // formats use fmt->bpp = 2 for AB, independently of their Y/UV byte counts.
  switch (pipe.format) {
    case Format::Bgra8: bytesPerPixel = linuxBpp = 4; break;
    case Format::Rgb8: bytesPerPixel = linuxBpp = 3; break;
    case Format::Nv12Video:
    case Format::Nv12Full: bytesPerPixel = 1; bytesPerChromaPair = 2; linuxBpp = 2; break;
    case Format::P010: bytesPerPixel = linuxBpp = 2; bytesPerChromaPair = 4; break;
    default: return Reject::UnsupportedFormat;
  }
  if (bytesPerChromaPair && ((pipe.srcWidth | pipe.srcHeight) & 1))
    return Reject::ChromaAlignment;

  const uint64_t pixels = uint64_t(pipe.srcWidth) * pipe.srcHeight;
  if (__builtin_mul_overflow(pixels, bytesPerPixel, &out.plane0Bytes))
    return Reject::Overflow;
  // One interleaved UV pair per 2x2 block. This payload excludes pitch padding.
  out.plane1Bytes = pixels / 4 * bytesPerChromaPair;

  const bool downscale = pipe.srcHeight > pipe.dstHeight;
  // dpu_plane.c:129-155. Truncate the vertical ratio first (mult_frac(h, 1, dst_h)).
  // Fetch is src_w * vtotal * fps * fmt->bpp * scale. Prefill can only dominate
  // with a window shorter than min_prefill_lines, and do_div truncates.
  const uint64_t scale = downscale ? pipe.srcHeight / pipe.dstHeight : 1;
  uint64_t fetch, clk;
  if (__builtin_mul_overflow(uint64_t(pipe.srcWidth) * linuxBpp, lineRate, &fetch) ||
      __builtin_mul_overflow(fetch, scale, &fetch))
    return Reject::Overflow;
  if (prefillWindow < kPrefillLines) {
    if (__builtin_mul_overflow(fetch, kPrefillLines, &fetch))
      return Reject::Overflow;
    fetch /= prefillWindow;
  }

  // dpu_plane.c:165-184. Clock scaling multiplies before dividing.
  if (__builtin_mul_overflow(pipe.dstWidth, lineRate, &clk) ||
      (downscale && __builtin_mul_overflow(clk, pipe.srcHeight, &clk)))
    return Reject::Overflow;
  out.fetchBps = fetch;
  out.coreHz = downscale ? clk / pipe.dstHeight : clk;
  return Reject::None;
}

} // namespace detail

template <unsigned N>
DpuPerfPlan<N> plan(const Timing &mode, const Pipe (&pipes)[N])
{
  if (!mode.activeHeight || !mode.mixerWidth || !mode.vtotal)
    return {Reject::ZeroSize};
  if (!mode.refreshHz)
    return {Reject::ZeroRefresh};
  if (mode.vtotal <= mode.activeHeight || mode.frontPorchLines > mode.vtotal - mode.activeHeight)
    return {Reject::InvalidBlanking};

  const uint64_t blankLines = mode.vtotal - mode.activeHeight;
  const uint64_t syncAndBackPorch = blankLines - mode.frontPorchLines;
  const uint64_t prefillWindow = syncAndBackPorch > kPrefillLines ? syncAndBackPorch :
                                  (blankLines < kPrefillLines ? blankLines : kPrefillLines);
  const uint64_t lineRate = uint64_t(mode.vtotal) * mode.refreshHz;
  constexpr uint64_t nsPerSecond = 1000000000;
  DpuPerfPlan<N> result;
  result.frameNs = nsPerSecond / mode.refreshHz;
  result.blankNs = blankLines * nsPerSecond / lineRate;

  // dpu_core_perf.c:87-107 uses hdisplay for the Linux single-CRTC floor
  // (3392 px). Erhai scans out four 848 px LMs in parallel. Estimate one LM
  // clock from the mixer-width floor and the largest pipe clock.
  uint64_t payloadBytes = 0, sum = 0, peak = 0, clock;
  if (__builtin_mul_overflow(mode.mixerWidth, lineRate, &clock))
    return {Reject::Overflow};
  for (unsigned i = 0; i < N; ++i) {
    PipeDemand &demand = result.pipes[i];
    const Reject reject = detail::pipeDemand(pipes[i], lineRate, prefillWindow, demand);
    if (reject != Reject::None)
      return {reject};
    uint64_t pipeBytes;
    if (__builtin_add_overflow(demand.plane0Bytes, demand.plane1Bytes, &pipeBytes) ||
        __builtin_add_overflow(payloadBytes, pipeBytes, &payloadBytes) ||
        __builtin_add_overflow(sum, demand.fetchBps, &sum))
      return {Reject::Overflow};
    if (demand.fetchBps > peak) peak = demand.fetchBps;
    if (demand.coreHz > clock) clock = demand.coreHz;
  }
  uint64_t payloadBps;
  if (__builtin_mul_overflow(payloadBytes, mode.refreshHz, &payloadBps) ||
      __builtin_mul_overflow(sum, kBwPercent, &sum) ||
      __builtin_mul_overflow(peak, kBwPercent, &peak) ||
      __builtin_mul_overflow(clock, kClockPercent, &clock))
    return {Reject::Overflow};

  result.linear_payload_kbps = detail::roundUp(payloadBps, 1000);
  // dpu_core_perf.c:60-77,184-209. Sum fetch on the shared path, truncate
  // the 120% factor to B/s, then round up to kB/s for high-limit admission.
  // The separate ICC average conversion truncates (lines 233-242).
  result.ab_kbps = detail::roundUp(sum / 100, 1000);
  result.aboveLowBandwidth = result.ab_kbps > kLowBwKBps;
  if (result.ab_kbps > kHighBwKBps)
    result.reject = Reject::AboveHighBandwidth;

  // dpu_core_perf.c:117-136 takes the ICC peak directly from min_dram_ib.
  // Busiest-pipe fetch with the 120% margin is a separate diagnostic.
  result.dram_ib_kbps = kMinDramIbKBps;
  result.max_pipe_bw_kbps = detail::roundUp(peak / 100, 1000);
  // dpu_core_perf.c:40-51 truncates the clock margin in Hz. Report whole kHz.
  result.per_lm_clk_khz = clock / (100 * 1000);
  return result;
}

} // namespace pianodpu::perf
