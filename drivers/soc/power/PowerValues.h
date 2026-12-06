// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
namespace erhaipower {
// What the charge model knows: its full decision, the enable the firmware
// took, and the raised input when it is in use.
struct ChargeView {
    bool supervised = false, full = false, enabled = true, raised = false;
    uint32_t mv = 0, ma = 0;
    // Once the model has decided on the USB fields its view of the source
    // stands: online through a pump source's reset (VBUS gone for about a
    // second) until 3 s without power, and charging while it holds.
    bool modelKnown = false, online = false, holding = false;
    // The charge pumps hold the input (a SUPERVOOC or a PPS session): the
    // firmware's charge status does not see their charge. What they draw,
    // 0 before they deliver, and the adapter's rating (a SUPERVOOC model's,
    // or the PPS APDO's highest voltage times the source limit), 0 when not
    // known.
    bool pump = false;
    uint32_t pumpMv = 0, pumpMa = 0, pumpW = 0;
};
struct PowerValues {
    int64_t percent, fullMah, designMah, rawMah, voltageMv;
    int amperageMa;
    bool valid, online, charging, full, contractKnown, pump;
    unsigned toEmpty, toFull;
    int32_t qbgToEmptySec, qbgToFullSec;
    uint32_t mv, ma, watts;
};
inline unsigned minutes(int64_t mah, int64_t ma) {
    if (mah <= 0 || ma <= 0) return 65535;
    const int64_t m = mah * 60 / ma;
    return m > 65534 ? 65534 : unsigned(m);
}

inline uint64_t isqrt64(uint64_t x) {
    uint64_t r = 0, bit = 1ULL << 62;
    while (bit > x) bit >>= 2;
    while (bit) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

// Carlson logarithmic-mean approximation (2*sqrt(a*b) + (a+b)/2) / 3 for CV taper
// without libm/floating-point in kernel context (<0.3 % error for 1 <= a/b <= 5).
inline int64_t logMeanMa(int64_t highMa, int64_t lowMa) {
    if (highMa <= lowMa) return highMa;
    const uint64_t geo = isqrt64(uint64_t(highMa) * uint64_t(lowMa));
    return int64_t((2 * geo + uint64_t(highMa + lowMa) / 2) / 3);
}

// Smoothed current and time-remaining estimator.
// Matches IOPM.h kIOPMPSInvalidWakeSecondsKey (30 s settling window) and
// ChargeCell.h normalLimits cutoffMa (597 mA) for the CV taper above 80 % SOC.
struct TelemetryFilter {
    // PowerValues.h kDrainSettleMs and IOPM.h kIOPMPSInvalidWakeSecondsKey (30 s).
    static constexpr uint64_t kSettleMs = 30000;
    // EWMA time constant (~45 s) matching Linux power_supply / AppleSmartBattery smoothing.
    static constexpr uint64_t kSmoothTauMs = 45000;
    // ChargeCell.h normalLimits cutoffMa (597 mA); CC-to-CV transition at 80 % SOC.
    static constexpr int64_t kCvCutoffMa = 597, kCvStartPercent = 80, kCvHeadMa = 2500;
    // qcom_battmgr.c: reject negative or multi-week stale firmware time estimates (7 days).
    static constexpr int32_t kMaxQbgSeconds = 7 * 24 * 3600;

    bool initialized = false, lastOnline = false, lastCharging = false, lastPump = false;
    uint64_t lastMs = 0, transitionAt = 0;
    int64_t avgMa = 0;

    struct Result {
        int avgMa;
        unsigned toEmpty, toFull;
        bool settled;
    };

    static unsigned qbgMinutes(int32_t sec, unsigned refMin) {
        if (sec <= 0 || sec > kMaxQbgSeconds) return refMin;
        const int64_t m = (int64_t(sec) + 30) / 60;
        const unsigned q = m < 1 ? 1u : m > 65534 ? 65534u : unsigned(m);
        if (refMin == 65535) return q;
        if (uint64_t(q) * 4 < uint64_t(refMin) || uint64_t(q) > uint64_t(refMin) * 4) return refMin;
        return q;
    }

    static unsigned chargeMinutes(const PowerValues &p, int64_t avgMa) {
        if (!p.charging || p.fullMah <= p.rawMah || avgMa <= 0) return 65535;
        const int64_t remMah = p.fullMah - p.rawMah;
        unsigned est = 65535;
        if (p.percent >= kCvStartPercent) {
            const int64_t eff = avgMa > kCvCutoffMa ? logMeanMa(avgMa, kCvCutoffMa) : avgMa;
            est = minutes(remMah, eff);
        } else {
            const int64_t cvMark = p.fullMah * kCvStartPercent / 100;
            const int64_t ccMah = cvMark > p.rawMah ? cvMark - p.rawMah : 0;
            const int64_t cvMah = remMah - ccMah;
            const int64_t tailHead = avgMa < kCvHeadMa ? avgMa : kCvHeadMa;
            const int64_t tailEff = tailHead > kCvCutoffMa ? logMeanMa(tailHead, kCvCutoffMa) : tailHead;
            const unsigned mCc = ccMah > 0 ? minutes(ccMah, avgMa) : 0;
            const unsigned mCv = cvMah > 0 ? minutes(cvMah, tailEff) : 0;
            const uint64_t total = uint64_t(mCc) + uint64_t(mCv);
            est = total > 65534 ? 65534u : unsigned(total);
        }
        return p.pump ? est : qbgMinutes(p.qbgToFullSec, est);
    }

    Result update(const PowerValues &p, uint64_t now) {
        const bool jump = !initialized || p.online != lastOnline || p.charging != lastCharging ||
            p.pump != lastPump || now < lastMs || now - lastMs > kSettleMs * 2;
        if (jump) {
            initialized = true;
            lastOnline = p.online;
            lastCharging = p.charging;
            lastPump = p.pump;
            avgMa = p.amperageMa;
            transitionAt = now;
            lastMs = now;
        } else {
            const uint64_t rawDt = now - lastMs;
            const uint64_t dt = rawDt > kSmoothTauMs ? kSmoothTauMs : rawDt;
            if (dt > 0) avgMa += (int64_t(p.amperageMa) - avgMa) * int64_t(dt) / int64_t(kSmoothTauMs + dt);
            lastMs = now;
        }
        const bool settled = (now - transitionAt) >= kSettleMs;
        if (!settled) return {int(avgMa), 65535u, 65535u, false};
        const unsigned toEmpty = avgMa < 0 ? qbgMinutes(p.qbgToEmptySec, minutes(p.rawMah, -avgMa)) : 65535u;
        const unsigned toFull = chargeMinutes(p, avgMa);
        return {int(avgMa), toEmpty, toFull, true};
    }
};

// The low battery, as macOS acts on it. powerd warns at 10 % and again at 2 % (kSocThresholdEarly and
// kSocThresholdFinal in PowerManagement's pmconfigd/BatteryTimeRemaining.m, publish_IOPSBatteryGetWarningLevel), and
// only while the battery's ExternalConnected is false. The emergency sleep is the battery driver's to start: Apple's
// AppleSmartBattery sets AtCriticalLevel and sends kIOPMPowerEmergency to IOPMrootDomain, which sleeps whatever holds
// the system awake (AppleSmartBattery.cpp, kAtCriticalLevelCmd; IOPMrootDomain::handlePowerNotification). Its
// critical level comes from the SMC; here it is 2 %, with powerd's last warning: this pack cut out under load on a
// computer port and read 1 % at rest afterwards (2026-12-05), so 1 % is not reliably seen before it does. UPower on
// Linux acts at 2 % as well (PercentageAction).
constexpr int64_t kWarnPercent = 10, kCriticalPercent = 2;
// A source online that does not carry the load: the battery discharges and nothing charges it, for this long. Long
// enough to pass a charger's negotiation and a pump source's reset.
constexpr uint64_t kDrainSettleMs = 30000;
struct Reserve {
    bool draining = false;    // a source is online, nothing charges and the battery discharges
    uint64_t drainSince = 0;
    bool drawn = false;       // reported as running on the battery although a source is online
};
struct ReserveView {
    bool external;    // ExternalConnected: the source powers the system
    bool warn;        // AtWarnLevel
    bool critical;    // AtCriticalLevel: time for the emergency sleep
    unsigned remaining;   // TimeRemaining: to full while charging, to empty on the battery
};
// Like a Mac whose adapter cannot keep up, ExternalConnected stays true while the source is only weak. Once the
// battery is down to powerd's first warning and the source still does not carry the load, the system runs on the
// battery: ExternalConnected turns false (AppleRawExternalConnected stays true, as for a Mac whose inflow is off), so
// powerd warns and applies its battery settings, until the source charges or goes. The critical level holds on any
// source that does not carry the load, a weak one included.
inline ReserveView reserve(Reserve &r, const PowerValues &p, uint64_t now) {
    const bool draining = p.online && !p.charging && p.amperageMa < 0;
    if (draining && !r.draining) r.drainSince = now;
    r.draining = draining;
    const bool settled = draining && now - r.drainSince >= kDrainSettleMs;
    if (!p.online || p.charging) r.drawn = false;
    else if (settled && p.percent <= kWarnPercent) r.drawn = true;
    ReserveView v;
    v.external = p.online && !r.drawn;
    v.warn = !v.external && p.percent <= kWarnPercent;
    v.critical = p.percent <= kCriticalPercent && (!p.online || settled);
    v.remaining = p.charging ? p.toFull : v.external ? 65535 : p.toEmpty;
    return v;
}
}
