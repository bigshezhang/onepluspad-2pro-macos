// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "PianoCameraABI.h"
#include <stddef.h>
namespace pianocamera {
// Caller holds the service lock. A held slot can never be overwritten by DMA
// or reused until the consumer releases the exact sequence it received.
enum LiveSlotState { slotFree, slotWriting, slotReady, slotHeld };
inline unsigned leaseOldest(LiveSlotState *state, const PianoCameraLiveFrame *frames) {
    unsigned best=kPianoCameraSlots;
    for (unsigned i=0;i<kPianoCameraSlots;++i)
        if (state[i]==slotReady && (best==kPianoCameraSlots || frames[i].sequence<frames[best].sequence)) best=i;
    if (best<kPianoCameraSlots) state[best]=slotHeld;
    return best;
}
inline bool releaseLease(LiveSlotState *state, const PianoCameraLiveFrame *frames, const PianoCameraLiveReleaseArgs &arg) {
    if (arg.version!=kPianoCameraLiveVersion || arg.slot>=kPianoCameraSlots || state[arg.slot]!=slotHeld ||
        frames[arg.slot].sequence!=arg.sequence) return false;
    state[arg.slot]=slotFree;
    return true;
}
static_assert(kPianoCameraLiveStart==2 && kPianoCameraLiveStop==3 && kPianoCameraLiveInfo==4 &&
              kPianoCameraLiveWait==5 && kPianoCameraLiveRelease==6, "UserClient method ABI");
static_assert(sizeof(PianoCameraLiveStartArgs)==8 && sizeof(PianoCameraLiveReleaseArgs)==16, "Request ABI");
static_assert(sizeof(PianoCameraLiveFrame)==72 && offsetof(PianoCameraLiveFrame,sequence)==48, "Frame ABI");
static_assert(sizeof(PianoCameraLiveStatus)==56 && sizeof(PianoCameraFrameInfo)==192, "Status ABI");
}

namespace pianocamera {
// Both SmartSens sensors read out BGGR in the binned modes used here (no mirror or flip,
// 0x3221 = 0, even window start). The Linux reference drivers declare RGGB from Android
// bus captures without a colour target, which swaps red and blue in the software ISP.
constexpr uint32_t kSensorBayer = kPianoCameraBGGR;
inline PianoCameraLiveFrame describeLiveFrame(uint32_t sensor, uint32_t slot, uint32_t width, uint32_t height,
    uint32_t bytes, uint32_t exposure, uint32_t gain, uint64_t sequence, uint64_t sof, uint64_t drops) {
    return {kPianoCameraLiveVersion,sensor,slot,width,height,bytes/height,kSensorBayer,64,
            exposure,gain,1024,bytes,sequence,sof,drops};
}
}
