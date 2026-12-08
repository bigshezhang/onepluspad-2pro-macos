// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GopCompose.h"
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace swaplayer {

constexpr unsigned kLayers = gopcompose::kLayers;
constexpr unsigned kBins = 1u << kLayers;
constexpr size_t kTextBytes = 3072; // Fits both sets of layer rows and all bins at maximum field widths.

struct Layer {
    uint64_t width, height, stride[2], offset[2];
    uint32_t fourcc, planes;
    uint64_t seen; // Swap ID plus one, so ID zero is distinct from never supplied.
};

struct Selection {
    uint64_t ticks;
    uint32_t id;
    uint8_t changed, supplied, active, reserved;
};

struct YuvSwap {
    Selection swap;
    Layer layers[kLayers];
    gopcompose::BaseGeometry base;
};

struct Summary {
    uint64_t submits{}, accepted{}, selected{}, two{}, multi{}, changed[kBins]{}, supplied[kBins]{};
    uint64_t yuv_swaps{}, multi_layer_rgb_swaps{}, multi_layer_yuv_swaps{};
    Selection last{};
    Layer layers[kLayers]{};
    gopcompose::BaseGeometry base{};
    YuvSwap last_yuv{};
};

// Use aligned scalar atomics for the payload as well as the epoch. These records are
// only copied as scalars and the serializer emits named metadata fields.
template<class T> struct AtomicRecord {
    static_assert(sizeof(T) % sizeof(uint64_t) == 0);
    struct Words { uint64_t values[sizeof(T) / sizeof(uint64_t)]; } words{};
    void store(const T &value)
    {
        const auto data = __builtin_bit_cast(Words, value);
        for (unsigned i = 0; i < sizeof(T) / sizeof(uint64_t); ++i) __atomic_store_n(&words.values[i], data.values[i], __ATOMIC_RELAXED);
    }
    T load() const
    {
        Words data;
        for (unsigned i = 0; i < sizeof(T) / sizeof(uint64_t); ++i) data.values[i] = __atomic_load_n(&words.values[i], __ATOMIC_RELAXED);
        return __builtin_bit_cast(T, data);
    }
};

class Telemetry {
    uint64_t submits{}, accepted{}, epoch{};
    uint64_t changedBins[kBins]{}, suppliedBins[kBins]{};
    AtomicRecord<Selection> last;
    AtomicRecord<Layer> latest[kLayers];
    AtomicRecord<gopcompose::BaseGeometry> latestBase;
    uint64_t yuvSwaps{}, multiLayerRgbSwaps{}, multiLayerYuvSwaps{};
    AtomicRecord<YuvSwap> lastYuv;

    static uint64_t load(const uint64_t &n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); }
    static void count(uint64_t &n) { __atomic_store_n(&n, load(n) + 1, __ATOMIC_RELAXED); }

public:
    void submit() { __atomic_fetch_add(&submits, 1, __ATOMIC_RELAXED); }
    void accept() { __atomic_fetch_add(&accepted, 1, __ATOMIC_RELEASE); }

    void select(uint32_t id, uint64_t ticks, unsigned changed, const Layer (&layers)[kLayers],
                const gopcompose::BaseGeometry &base = {})
    {
        changed &= kBins - 1;
        const uint64_t start = load(epoch);
        __atomic_store_n(&epoch, start + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        unsigned supplied = 0;
        bool yuv = false;
        for (unsigned i = 0; i < kLayers; ++i) {
            if (!(changed & (1u << i)) || !layers[i].seen) continue;
            supplied |= 1u << i;
            const auto &layer = layers[i];
            latest[i].store(layer);
            const bool rgb = gopcompose::baseFormat(layer.fourcc) || layer.fourcc == gopcompose::kFormatBGRALossless ||
                             layer.fourcc == gopcompose::fourcc('-', 'B', 'G', 'A'); // Apple TN3121: lossy BGRA.
            yuv |= !rgb || layer.planes > 1; // Count multiple planes even for a known RGB fourcc.
        }
        count(changedBins[changed]);
        count(suppliedBins[supplied]);
        const unsigned active = (last.load().active & ~changed) | supplied;
        const Selection selection{ticks, id, uint8_t(changed), uint8_t(supplied), uint8_t(active), 0};
        last.store(selection);
        if (supplied & 1u) latestBase.store(base);
        // Count surfaces supplied by this request, so cursor-only changes never replay older video evidence.
        if (__builtin_popcount(supplied) >= 2) count(yuv ? multiLayerYuvSwaps : multiLayerRgbSwaps);
        if (yuv) {
            count(yuvSwaps);
            YuvSwap evidence{selection, {}, (supplied & 1u) ? base : gopcompose::BaseGeometry{}};
            for (unsigned i = 0; i < kLayers; ++i)
                if (supplied & (1u << i)) evidence.layers[i] = layers[i];
            lastYuv.store(evidence);
        }
        __atomic_store_n(&epoch, start + 2, __ATOMIC_RELEASE);
    }

    bool read(Summary &out) const
    {
        const uint64_t start = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
        out = {.last = last.load()};
        for (unsigned i = 0; i < kBins; ++i) {
            out.changed[i] = load(changedBins[i]);
            const auto count = out.supplied[i] = load(suppliedBins[i]);
            out.selected += count;
            const unsigned layers = __builtin_popcount(i);
            if (layers >= 2) (layers == 2 ? out.two : out.multi) += count;
        }
        for (unsigned i = 0; i < kLayers; ++i) out.layers[i] = latest[i].load();
        out.base = latestBase.load();
        out.yuv_swaps = load(yuvSwaps);
        out.multi_layer_rgb_swaps = load(multiLayerRgbSwaps);
        out.multi_layer_yuv_swaps = load(multiLayerYuvSwaps);
        out.last_yuv = lastYuv.load();
        out.accepted = __atomic_load_n(&accepted, __ATOMIC_ACQUIRE);
        out.submits = load(submits);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        return !(start & 1) && start == load(epoch);
    }
};

inline bool format(const Summary &s, char *out, size_t left)
{
    const auto append = [&](const char *format, auto... args) {
        const int n = snprintf(out, left, format, args...);
        if (n < 0 || size_t(n) >= left) return false;
        out += n;
        left -= size_t(n);
        return true;
    };
    const auto wide = [](uint64_t x) { return static_cast<unsigned long long>(x); };
    if (!append("submits=%llu accepted=%llu selected=%llu two=%llu multi=%llu last=%u ticks=%llu changed=%x supplied=%x active=%x bins(changed/supplied)=",
                wide(s.submits), wide(s.accepted), wide(s.selected), wide(s.two), wide(s.multi), s.last.id, wide(s.last.ticks),
                unsigned(s.last.changed), unsigned(s.last.supplied), unsigned(s.last.active))) return false;
    for (unsigned i = 0; i < kBins; ++i)
        if (!append("%s%llu/%llu", i ? "," : "", wide(s.changed[i]), wide(s.supplied[i]))) return false;
    const auto rows = [&](const Layer (&layers)[kLayers], const gopcompose::BaseGeometry &base) {
        for (unsigned i = 0; i < kLayers; ++i) {
            const auto &l = layers[i];
            if (!l.seen) continue;
            if (!append(" L%u@%u=%08x/%llux%llu planes=%u stride=%llu,%llu offset=%llu,%llu",
                        i, uint32_t(l.seen - 1), l.fourcc, wide(l.width), wide(l.height), l.planes,
                        wide(l.stride[0]), wide(l.stride[1]), wide(l.offset[0]), wide(l.offset[1]))) return false;
            if (i == 0 && !append(" src=%d,%d,%d,%d dst=%d,%d,%d,%d",
                                  base.source.x, base.source.y, base.source.w, base.source.h,
                                  base.destination.x, base.destination.y, base.destination.w, base.destination.h)) return false;
        }
        return true;
    };
    if (!rows(s.layers, s.base) ||
        !append(" yuv_swaps=%llu multi_layer_rgb_swaps=%llu multi_layer_yuv_swaps=%llu",
                wide(s.yuv_swaps), wide(s.multi_layer_rgb_swaps), wide(s.multi_layer_yuv_swaps))) return false;
    if (!s.yuv_swaps) return true;
    const auto &yuv = s.last_yuv;
    return append(" last_yuv={id=%u changed=%x supplied=%x", yuv.swap.id,
                  unsigned(yuv.swap.changed), unsigned(yuv.swap.supplied)) &&
           rows(yuv.layers, yuv.base) && append("%c", '}');
}

} // namespace swaplayer
