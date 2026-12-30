// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Fydetab Duo LIS2DW12 accelerometer conversion, hardware-verified
// boot-33 axis mapping, HID report descriptor encoding, and IOHIDElementPrivate::getScaledFixedValue(2) math.
#include "../FydetabAccelMath.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace fydetab_accel;

namespace {

// Exact model of IOHIDElementPrivate::getScaledFixedValue(kIOHIDValueScaleTypeExponent = 2)
// verified against iPadOS 17.7.11 (21H461) kernelcache @ 0xfffffff005ae847c..0xfffffff005ae8698.
int32_t evalIOHIDScaledFixedExponent(int32_t val, int32_t logMin, int32_t logMax,
                                     int32_t physMin, int32_t physMax, uint8_t unitExpNibble) {
  const uint32_t e = unitExpNibble & 0x0fu;
  int64_t mul = 1, denom = 1;
  if (e > 0 && e <= 7) {
    for (uint32_t i = 0; i < e; ++i) mul *= 10;
  } else if (e >= 8) {
    for (uint32_t i = 0; i < (16u - e); ++i) denom *= 10;
  }
  const int64_t physRange = static_cast<int64_t>(physMax) - static_cast<int64_t>(physMin);
  const int64_t logRange = (logMax != logMin) ? (static_cast<int64_t>(logMax) - static_cast<int64_t>(logMin)) : 1;
  const int64_t offset = static_cast<int64_t>(val) - static_cast<int64_t>(logMin);
  // A physical minimum can be negative. Left-shifting it is undefined in C++17.
  constexpr int64_t fixedOne = 65536;
  const int64_t physRangeFixed = (physRange * fixedOne) / denom;
  const int64_t physMinFixed = (physMin * fixedOne) / denom;
  const int64_t scaled = (offset * mul * physRangeFixed) / logRange + physMinFixed * mul;
  return static_cast<int32_t>(scaled);
}

void testRawConversion() {
  // +/-2g 14-bit left-justified: 16384 counts = +1.0000 g -> 10000 in 0.1 mg units.
  assert(lis2dw12RawTo0p1mg(0) == 0);
  assert(lis2dw12RawTo0p1mg(16384) == 10000);
  assert(lis2dw12RawTo0p1mg(-16384) == -10000);
  // Unused 2 LSBs in 14-bit mode must be masked off cleanly.
  assert(lis2dw12RawTo0p1mg(16384 | 3) == 10000);
  assert(lis2dw12RawTo0p1mg(static_cast<int16_t>(-16384)) == -10000);
  // Saturation extremes stay within [-20000, +20000].
  assert(clampAccel0p1mg(lis2dw12RawTo0p1mg(32764)) == 19997);
  assert(clampAccel0p1mg(lis2dw12RawTo0p1mg(-32768)) == -20000);
  assert(clampAccel0p1mg(25000) == 20000);
  assert(clampAccel0p1mg(-25000) == -20000);
}

void testBoot33HardwareSamplesAndSixPostures() {
  int16_t ax = 0, ay = 0, az = 0;

  // Real boot-33.log:233 hardware sample while docked upright on folio keyboard (~26 deg tilt back):
  //   raw16=(-14364, 260, -7116) -> chip=(-8767, +158, -4343) -> Apple (-8767, -158, -4343) = LandscapeLeft!
  const int32_t rxDock = lis2dw12RawTo0p1mg(-14364);
  const int32_t ryDock = lis2dw12RawTo0p1mg(260);
  const int32_t rzDock = lis2dw12RawTo0p1mg(-7116);
  assert(rxDock == -8767 && ryDock == 158 && rzDock == -4343);
  mapChipToApplePortrait(0, rxDock, ryDock, rzDock, ax, ay, az);
  assert(ax == -8767 && ay == -158 && az == -4343);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "LandscapeLeft") == 0);

  // Real boot-33.log upright Portrait sample: chip=(-3552, +6848, -6330) -> Apple (-3552, -6848, -6330) = Portrait!
  mapChipToApplePortrait(0, -3552, 6848, -6330, ax, ay, az);
  assert(ax == -3552 && ay == -6848 && az == -6330);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "Portrait") == 0);

  // Pure canonical 6 postures under mapMode=0 (+rx, -ry, +rz):
  // 1. Docked LandscapeLeft: chip (-1g, 0, 0) -> Apple (-1g, 0, 0)
  mapChipToApplePortrait(0, -10000, 0, 0, ax, ay, az);
  assert(ax == -10000 && ay == 0 && az == 0);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "LandscapeLeft") == 0);

  // 2. Upright Portrait: chip (0, +1g, 0) -> Apple (0, -1g, 0)
  mapChipToApplePortrait(0, 0, 10000, 0, ax, ay, az);
  assert(ax == 0 && ay == -10000 && az == 0);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "Portrait") == 0);

  // 3. LandscapeRight (webcam bottom): chip (+1g, 0, 0) -> Apple (+1g, 0, 0)
  mapChipToApplePortrait(0, 10000, 0, 0, ax, ay, az);
  assert(ax == 10000 && ay == 0 && az == 0);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "LandscapeRight") == 0);

  // 4. PortraitUpsideDown: chip (0, -1g, 0) -> Apple (0, +1g, 0)
  mapChipToApplePortrait(0, 0, -10000, 0, ax, ay, az);
  assert(ax == 0 && ay == 10000 && az == 0);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "PortraitUpsideDown") == 0);

  // 5. FaceUp: chip (0, 0, -1g) -> Apple (0, 0, -1g)
  mapChipToApplePortrait(0, 0, 0, -10000, ax, ay, az);
  assert(ax == 0 && ay == 0 && az == -10000);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "FaceUp") == 0);

  // 6. FaceDown: chip (0, 0, +1g) -> Apple (0, 0, +1g)
  mapChipToApplePortrait(0, 0, 0, 10000, ax, ay, az);
  assert(ax == 0 && ay == 0 && az == 10000);
  assert(std::strcmp(classifyApplePosture(ax, ay, az), "FaceDown") == 0);
}

void testIOHIDFixedScalingBitExact() {
  // Verify UnitExponent -4 (0x0C) with [-20000, +20000] yields bit-exact IOFixed 16.16 g values.
  assert(evalIOHIDScaledFixedExponent(10000, -20000, 20000, -20000, 20000, 0x0c) == 65536);
  assert(evalIOHIDScaledFixedExponent(-10000, -20000, 20000, -20000, 20000, 0x0c) == -65536);
  assert(evalIOHIDScaledFixedExponent(0, -20000, 20000, -20000, 20000, 0x0c) == 0);
  // Match real boot-33.log:184 kernel output bit-for-bit: raw=(8767, 158, -4343) -> fixed=(57455, 1035, -28463)
  assert(evalIOHIDScaledFixedExponent(8767, -20000, 20000, -20000, 20000, 0x0c) == 57455);
  assert(evalIOHIDScaledFixedExponent(158, -20000, 20000, -20000, 20000, 0x0c) == 1035);
  assert(evalIOHIDScaledFixedExponent(-4343, -20000, 20000, -20000, 20000, 0x0c) == -28463);
  assert(evalIOHIDScaledFixedExponent(-8767, -20000, 20000, -20000, 20000, 0x0c) == -57456);
}

void testDescriptorConstants() {
  const int16_t lo = static_cast<int16_t>(static_cast<uint16_t>(0xe0u | (0xb1u << 8)));
  const int16_t hi = static_cast<int16_t>(static_cast<uint16_t>(0x20u | (0x4eu << 8)));
  assert(lo == -20000);
  assert(hi == 20000);
}

}  // namespace

int main() {
  testRawConversion();
  testBoot33HardwareSamplesAndSixPostures();
  testIOHIDFixedScalingBitExact();
  testDescriptorConstants();
  std::printf("PASS: FydetabAccelMath (boot-33 live samples, 6 postures, IOHID Fixed16.16 bit-exact)\n");
  return 0;
}
