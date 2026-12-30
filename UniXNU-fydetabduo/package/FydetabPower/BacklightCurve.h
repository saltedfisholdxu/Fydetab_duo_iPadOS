// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure host-testable helpers for Fydetab Duo PWM14 backlight dimming and
// GPIO3_C1/C2 charge status LEDs.
#pragma once

#include <stdint.h>

namespace fydetab_backlight {

constexpr uint32_t kMaxLevel = 1024;
constexpr uint32_t kDefaultPeriod = 600;
constexpr uint32_t kDefaultDuty = 480;
constexpr uint32_t kMinNits = 2;
constexpr uint32_t kMidNits = 140;
constexpr uint32_t kMaxNits = 500;
constexpr uint32_t kFadeStepMs = 16;
constexpr uint32_t kMaxFadeMs = 5000;

// Map CoreBrightness level [0..1024] to PWM14 positive-polarity duty [0..period].
// Duty 0 is reserved for power-off. Level 1 maps to ~7% (matching the board DTS minimum
// 20/255 ~= 7.8% with margin so SY7203DBC stays stable without flicker).
inline uint32_t levelToDuty(uint32_t level, uint32_t period) {
  if (!period || !level) return 0;
  if (level >= kMaxLevel) return period;
  const uint32_t minDuty = (period * 18u + 127u) / 255u;
  const uint32_t floorDuty = minDuty > 0u ? (minDuty < period ? minDuty : period) : 1u;
  const uint32_t span = period - floorDuty;
  return floorDuty + static_cast<uint32_t>((static_cast<uint64_t>(level - 1u) * span + (kMaxLevel - 2u) / 2u) /
                                           (kMaxLevel - 1u));
}

// Inverse of levelToDuty() for seeding CoreBrightness from UEFI's initial PWM14 duty.
inline uint32_t dutyToLevel(uint32_t duty, uint32_t period) {
  if (!period || !duty) return 0;
  if (duty >= period) return kMaxLevel;
  const uint32_t minDuty = (period * 18u + 127u) / 255u;
  const uint32_t floorDuty = minDuty > 0u ? (minDuty < period ? minDuty : period) : 1u;
  if (duty <= floorDuty) return 1;
  const uint32_t span = period - floorDuty;
  const uint32_t level = 1u + static_cast<uint32_t>(
      (static_cast<uint64_t>(duty - floorDuty) * (kMaxLevel - 1u) + span / 2u) / span);
  return level > kMaxLevel ? kMaxLevel : level;
}

// Map signed 16.16 nits to [1..1024]. Zero signals no positive brightness request.
inline uint32_t nitsQ16ToLevel(int32_t nitsQ16) {
  if (nitsQ16 <= 0) return 0;
  const uint64_t maxQ16 = static_cast<uint64_t>(kMaxNits) << 16;
  const uint64_t v = static_cast<uint64_t>(nitsQ16);
  if (v >= maxQ16) return kMaxLevel;
  const uint32_t lvl = static_cast<uint32_t>((v * kMaxLevel + maxQ16 / 2u) / maxQ16);
  return lvl ? lvl : 1u;
}

// Convert 16.16 seconds FadePeriod to clamped milliseconds [0..5000].
inline uint32_t fadePeriodQ16ToMs(int64_t fadeQ16) {
  if (fadeQ16 <= 0) return 0;
  const uint64_t ms = (static_cast<uint64_t>(fadeQ16) * 1000u + 32768u) >> 16;
  return ms > kMaxFadeMs ? kMaxFadeMs : static_cast<uint32_t>(ms);
}

struct FadePlan {
  uint32_t startLevel = 0;
  uint32_t targetLevel = 0;
  uint32_t currentLevel = 0;
  uint32_t totalSteps = 0;
  uint32_t step = 0;
  bool active = false;

  // Returns true if hardware should be updated immediately to currentLevel.
  // If active remains true after begin(), schedule kFadeStepMs ticks calling advance().
  bool begin(uint32_t fromLevel, uint32_t toLevel, uint32_t fadeMs) {
    fromLevel = fromLevel > kMaxLevel ? kMaxLevel : fromLevel;
    toLevel = toLevel > kMaxLevel ? kMaxLevel : toLevel;
    startLevel = fromLevel;
    targetLevel = toLevel;
    if (fromLevel == toLevel) {
      currentLevel = toLevel;
      totalSteps = 0;
      step = 0;
      active = false;
      return false;
    }
    const uint32_t steps = fadeMs / kFadeStepMs;
    if (steps <= 1u) {
      currentLevel = toLevel;
      totalSteps = 1;
      step = 1;
      active = false;
      return true;
    }
    currentLevel = fromLevel;
    totalSteps = steps;
    step = 0;
    active = true;
    return false;
  }

  // Advance by one 16 ms tick. Returns true if active continues; writes new level into outLevel.
  bool advance(uint32_t &outLevel) {
    if (!active) {
      outLevel = currentLevel;
      return false;
    }
    ++step;
    if (step >= totalSteps) {
      currentLevel = targetLevel;
      active = false;
      outLevel = currentLevel;
      return false;
    }
    const int64_t delta = static_cast<int64_t>(targetLevel) - static_cast<int64_t>(startLevel);
    const int64_t interp = static_cast<int64_t>(startLevel) + (delta * static_cast<int64_t>(step)) /
                                                                  static_cast<int64_t>(totalSteps);
    currentLevel = interp < 0 ? 0u : (interp > static_cast<int64_t>(kMaxLevel) ? kMaxLevel : static_cast<uint32_t>(interp));
    outLevel = currentLevel;
    return true;
  }
};

// Board charging/power LEDs on GPIO3 (0xFEC40000), RK3588S rk3588s-fydetab_duo.dts:
//   red_led   = GPIO3_C1 (pin 17 -> DR_H/DDR_H bit 1, active-high, charging)
//   green_led = GPIO3_C2 (pin 18 -> DR_H/DDR_H bit 2, active-high, power-on / full)
// BUS_IOC (0xFD5F8000) GPIO3C_L = 0x70: C1 = bits [7:4], C2 = bits [11:8].
// High-halfword write masks ensure GPIO3_C6 (LCD_RST_N), GPIO3_D1 (Wi-Fi PERST#)
// and GPIO3_D2..D5 (BT UART9) are never disturbed.
constexpr uint64_t kGpio3Base = 0xfec40000ull;
constexpr uint32_t kBusIocGpio3CL = 0x70u;
constexpr uint32_t kGpioSwPortDrH = 0x04u;
constexpr uint32_t kGpioSwPortDdrH = 0x0cu;
constexpr uint32_t kLedRedBit = 1u << 1;
constexpr uint32_t kLedGreenBit = 1u << 2;
constexpr uint32_t kLedMask = kLedRedBit | kLedGreenBit;

constexpr uint32_t kLedMuxGpio = (0x0ff0u << 16) | 0x0000u;     // C1 & C2 -> GPIO func 0
constexpr uint32_t kLedDirOut = (kLedMask << 16) | kLedMask;    // C1 & C2 -> output

inline uint32_t encodeLedDrH(bool redOn, bool greenOn) {
  const uint32_t val = (redOn ? kLedRedBit : 0u) | (greenOn ? kLedGreenBit : 0u);
  return (kLedMask << 16) | val;
}

}  // namespace fydetab_backlight
