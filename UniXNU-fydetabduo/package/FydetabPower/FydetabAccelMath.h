// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure conversion & orientation math for ST LIS2DW12 (I2C3 @ 0x19) on Fydetab Duo.
// Shared verbatim between FydetabPower.cpp (kernel) and host unit tests.
#pragma once
#include <stdint.h>

namespace fydetab_accel {

// HID logical/physical range in 0.1 mg units (UnitExponent = -4 -> 10000 = 1.0000 g).
// Chosen so (physMax - physMin) = 40000 and physMin = -20000 are exact multiples of 10000,
// making IOHIDElementPrivate::getScaledFixedValue(kIOHIDValueScaleTypeExponent) remainder-free.
constexpr int32_t kAccelLimit0p1mg = 20000;

// Convert LIS2DW12 16-bit left-justified signed sample (14-bit High-Performance mode, +/-2g FS,
// 0.244 mg/LSB -> 16384 counts = 1.0000 g) into signed 0.1 mg units (10000 = 1.0000 g).
inline int32_t lis2dw12RawTo0p1mg(int16_t raw16) {
  // Mask off the 2 unused LSBs (14-bit left-justified two's complement) before scaling.
  const int32_t aligned = static_cast<int32_t>(static_cast<int16_t>(raw16 & static_cast<int16_t>(~3)));
  return (aligned * 625) / 1024;
}

inline int16_t clampAccel0p1mg(int32_t v) {
  if (v > kAccelLimit0p1mg) return static_cast<int16_t>(kAccelLimit0p1mg);
  if (v < -kAccelLimit0p1mg) return static_cast<int16_t>(-kAccelLimit0p1mg);
  return static_cast<int16_t>(v);
}

// Map LIS2DW12 chip-frame acceleration (rx, ry, rz) [0.1 mg] into Apple native-portrait
// CMAcceleration / kIOHIDEventTypeAccelerometer coordinates (ax, ay, az) [0.1 mg]:
//   - Upright Portrait (status bar top, Home bar bottom) : ( 0, -10000,  0)
//   - LandscapeLeft (docked on keyboard, webcam top)     : (-10000,  0,  0)
//   - LandscapeRight (webcam bottom)                     : (+10000,  0,  0)
//   - PortraitUpsideDown                                 : ( 0, +10000,  0)
//   - FaceUp (screen facing ceiling)                     : ( 0,  0, -10000)
//   - FaceDown (screen facing floor)                     : ( 0,  0, +10000)
//
// Default mapMode 0 is verified directly against real hardware boot-33.log LIS2DW12 readings:
//   - Docked upright on folio keyboard (~26 deg tilt back): chip = (-8767, +158, -4343) [0.1 mg]
//     -> Apple Portrait LandscapeLeft wants (-0.88g, 0, -0.43g)  => ax = +rx, az = +rz
//   - Held upright in native Portrait:                      chip = (-3505, +6547, -6757) [0.1 mg]
//     -> Apple Portrait Portrait wants (..., -0.65g, -0.68g)     => ay = -ry
//   - Flat FaceUp (chip on back of PCB):                    chip = (0, 0, -10000)
//     -> Apple Portrait FaceUp wants (0, 0, -1.0g)               => az = +rz
// Alternative mapModes 1..7 allow boot-arg override (fydetab-accel-map=N) without rebuilding.
inline void mapChipToApplePortrait(unsigned mapMode, int32_t rx, int32_t ry, int32_t rz,
                                   int16_t &ax, int16_t &ay, int16_t &az) {
  int32_t ox = rx, oy = -ry, oz = rz;
  switch (mapMode & 7u) {
    case 0: ox =  rx; oy = -ry; oz =  rz; break;  // hardware-verified boot-33: docked -> (-g, 0, 0) LandscapeLeft
    case 1: ox = -ry; oy = -rx; oz =  rz; break;  // direct Linux mount-matrix
    case 2: ox = -rx; oy =  ry; oz =  rz; break;  // 180 deg flip of mode 0 in XY
    case 3: ox =  ry; oy =  rx; oz = -rz; break;  // negate all of mode 1
    case 4: ox =  rx; oy =  ry; oz =  rz; break;  // identity
    case 5: ox = -rx; oy = -ry; oz =  rz; break;  // negate X & Y
    case 6: ox =  ry; oy = -rx; oz =  rz; break;  // 90 deg CCW in XY
    case 7: ox = -ry; oy =  rx; oz =  rz; break;  // 90 deg CW in XY
  }
  ax = clampAccel0p1mg(ox);
  ay = clampAccel0p1mg(oy);
  az = clampAccel0p1mg(oz);
}

// Ignore flat readings and diagonal jitter. A new dominant axis/sign
// starts a bounded burst, refreshed inside the GPU governor's 200 ms hold.
// The first sample after boot establishes the baseline.
struct RotationBoost {
  int direction = 0;
  uint64_t untilUs = 0;
  uint64_t nextUs = 0;

  bool sample(int32_t x, int32_t y, int32_t z, uint64_t now) {
    const int32_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    int candidate = 0;
    if (z > -8500 && z < 8500) {
      if (ax >= 5000 && ax > ay + 1200) candidate = x < 0 ? -1 : 1;
      if (ay >= 5000 && ay > ax + 1200) candidate = y < 0 ? -2 : 2;
    }
    if (candidate && candidate != direction) {
      if (direction) {
        untilUs = now + 650000;
        nextUs = now;
      }
      direction = candidate;
    }
    if (now >= untilUs || now < nextUs) return false;
    nextUs = now + 100000;
    return true;
  }
};

// Human-readable posture classification for boot/transition telemetry only.
inline const char *classifyApplePosture(int16_t ax, int16_t ay, int16_t az) {
  const int32_t absX = ax < 0 ? -ax : ax;
  const int32_t absY = ay < 0 ? -ay : ay;
  const int32_t absZ = az < 0 ? -az : az;
  if (absZ >= absX && absZ >= absY && absZ >= 6500) {
    return az < 0 ? "FaceUp" : "FaceDown";
  }
  if (absX >= absY && absX >= 5000) {
    return ax < 0 ? "LandscapeLeft" : "LandscapeRight";
  }
  if (absY >= 5000) {
    return ay < 0 ? "Portrait" : "PortraitUpsideDown";
  }
  return "Unknown";
}

}  // namespace fydetab_accel
