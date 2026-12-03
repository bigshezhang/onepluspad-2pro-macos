// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// Shared C ABI. ABI 1 capture and RAW mapping are administrator diagnostics;
// status and ABI 2 live capture accept the camera client entitlement.
#pragma once
#include <stdint.h>

#define kPianoCameraABIVersion 1u

enum {
  kPianoCameraInfo = 0,
  kPianoCameraCapture = 1,
};
enum { kPianoCameraMemoryRaw = 0 };
enum { kPianoCameraRear = 1, kPianoCameraFront = 2 };
// Bayer order of the first two rows (the kext reports the sensors' order in each frame description).
enum { kPianoCameraRGGB = 0, kPianoCameraGRBG = 1, kPianoCameraGBRG = 2, kPianoCameraBGGR = 3 };

typedef struct {
  uint32_t version;     // kPianoCameraABIVersion
  uint32_t sensor;      // kPianoCameraRear or kPianoCameraFront
  uint32_t pattern;     // the rear's colour bars (1) or the scene (0)
  uint32_t ae;          // the exposure loop (1) or the drivers' defaults (0)
  uint32_t aeTarget;    // its target above the black level (0: the kext's piano-camera-ae-target)
  uint32_t timeoutMs;   // how long the call waits (0: 20000)
} PianoCameraCaptureArgs;

typedef struct {
  uint32_t version;     // kPianoCameraABIVersion
  uint32_t status;      // 0: a frame is in memory 0; else the step the capture failed at (3xx, 2xx), or 1 (no capture yet)
  uint32_t sensor, width, height, stride, bayer, black;
  uint64_t bytes;       // stride x height
  uint32_t exposure, gain, gainUnit;   // the frame's controls (gainUnit: the gain code of 1x)
  uint32_t aeVerdict, aeSamples;       // CameraStream.h AeVerdict (0 not run, 1 converged, 2 dark, 3 dim, 4 saturated, ...)
  uint32_t means[4];    // the frame's mean per Bayer position (with the black level)
  uint32_t sequence;    // captures since boot
  uint32_t level;       // piano-camera's level
  uint64_t timeNs;      // when the frame was kept (mach_absolute_time in ns)
  char verdict[96];     // the result line's text
} PianoCameraFrameInfo;

// ABI v2. Start owns one sensor and one ring until Stop/close. A connection
// starts at most once. Wait sleeps until it leases a ready slot or times out;
// Release must return that slot's sequence. Memory 1 exposes only the payloads.
#define kPianoCameraLiveVersion 2u
#define kPianoCameraSlotBytes (16u * 1024u * 1024u)
enum { kPianoCameraSlots = 3 };
enum {
  kPianoCameraLiveStart = 2,
  kPianoCameraLiveStop,
  kPianoCameraLiveInfo,
  kPianoCameraLiveWait,
  kPianoCameraLiveRelease,
};
enum { kPianoCameraMemoryRing = 1 };
enum { kPianoCameraStarting = 1, kPianoCameraStreaming, kPianoCameraStopped, kPianoCameraFailed };

typedef struct {
  uint32_t version, sensor;
} PianoCameraLiveStartArgs;

typedef struct {
  uint32_t version, slot;
  uint64_t sequence;
} PianoCameraLiveReleaseArgs;

typedef struct {
  uint32_t version, sensor, slot, width, height, stride, bayer, black;
  uint32_t exposure, gain, gainUnit, bytes;
  uint64_t sequence, sofTicks, drops;
} PianoCameraLiveFrame;

typedef struct {
  uint32_t version, sensor, state, failedStep, guardFault, smmuFault, cleanOff, aeSamples;
  uint64_t produced, dropped, paced;
} PianoCameraLiveStatus;
