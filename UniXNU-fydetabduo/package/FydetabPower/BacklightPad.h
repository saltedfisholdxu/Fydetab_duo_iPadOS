// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// GPIO4_B2 (LCD_BL_PWM14_M1) -> SY7203DBC EN backlight pad sequences, kept free of kernel headers so that
// package/FydetabPower/tests/test-backlight-pad.cpp can check them on the host.
//
// Schematic p.19/p.29: GPIO4_B2_u (VCCIO6, 3.3 V) -> R5207 0R -> SY7203DBC EN, R5209 100k to ground, nothing else. The pad resets with
// its internal pull-up enabled, so with PWM14 merely disabled EN floats to ~2.3 V and the backlight stays fully on. Blanking therefore
// drives the pad as a GPIO output low (pull-down as a backstop); restoring re-arms PWM14 while the pad is still held low and only then
// hands the pad back to PWM14_M1, so the panel never sees a full-on glitch.
//
// All three register blocks take a write-enable mask in bits [31:16]; every value below touches only GPIO4_B2's own field, so the
// shared GPIO4 bank (FydetabAudio's GPIO4_A4 hp-con / GPIO4_A5 spk-con, and GPIO4_A2, the board's vcc_5v0 enable) is never written.
#pragma once
#include <stdint.h>

namespace fydetab_backlight {

enum Block : uint8_t { kGpio4 = 0, kVccIo6Ioc = 1, kBusIoc = 2 };

struct RegWrite {
  Block block;
  uint32_t offset;
  uint32_t value;
};

constexpr uint64_t kGpio4Base = 0xfec50000ull;
constexpr uint64_t kVccIo6IocBase = 0xfd5fc000ull;
constexpr uint64_t kBusIocBase = 0xfd5f8000ull;

constexpr uint32_t kGpioSwportDrL = 0x0000;
constexpr uint32_t kGpioSwportDdrL = 0x0008;
constexpr uint32_t kVccIo6IocGpio4BP = 0x0144;  // GPIO4B_P, GPIO4_B2 pull in [5:4] (1V8-only encoding: 0 none, 1 down, 3 up)
constexpr uint32_t kBusIocGpio4BL = 0x0088;     // GPIO4B_IOMUX_SEL_L, GPIO4_B2 function in [11:8]

constexpr uint32_t kPin = 10;  // GPIO4_B2 = bank 4 pin 8 + 2
constexpr uint32_t kGpioBit = 1u << kPin;
constexpr uint32_t kGpioMask = kGpioBit << 16;
constexpr uint32_t kPullMask = 0x3u << (4 + 16);
constexpr uint32_t kPullNone = 0x0u << 4;
constexpr uint32_t kPullDown = 0x1u << 4;
constexpr uint32_t kMuxMask = 0xfu << (8 + 16);
constexpr uint32_t kMuxGpio = 0x0u << 8;
constexpr uint32_t kMuxPwm14M1 = 0xbu << 8;

// Blank: output value 0 first, then direction, then the pull, then the mux (the pad is driven low the moment it leaves PWM14).
constexpr RegWrite kHoldLow[] = {
    {kGpio4, kGpioSwportDrL, kGpioMask | 0u},
    {kGpio4, kGpioSwportDdrL, kGpioMask | kGpioBit},
    {kVccIo6Ioc, kVccIo6IocGpio4BP, kPullMask | kPullDown},
    {kBusIoc, kBusIocGpio4BL, kMuxMask | kMuxGpio},
};

// Restore (after PWM14 runs again): no pull, as Linux's pcfg_pull_none, then back to PWM14_M1.
constexpr RegWrite kToPwm[] = {
    {kVccIo6Ioc, kVccIo6IocGpio4BP, kPullMask | kPullNone},
    {kBusIoc, kBusIocGpio4BL, kMuxMask | kMuxPwm14M1},
};

// The reset-default pull-up dropped while the pad is PWM14_M1 (boot), so a disabled PWM14 cannot float EN high.
constexpr RegWrite kDropPullUp = {kVccIo6Ioc, kVccIo6IocGpio4BP, kPullMask | kPullNone};

constexpr bool padIsPwm(uint32_t busIocGpio4BL) { return ((busIocGpio4BL >> 8) & 0xfu) == 0xbu; }

template <unsigned N, typename Writer>
inline void apply(const RegWrite (&seq)[N], Writer &&write) {
  for (unsigned i = 0; i < N; ++i) write(seq[i]);
}

}  // namespace fydetab_backlight
