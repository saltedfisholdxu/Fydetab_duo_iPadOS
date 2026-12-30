// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for the GPIO4_B2 backlight pad sequences (package/FydetabPower/BacklightPad.h): register addresses, write masks
// that touch only GPIO4_B2, and the ordering that keeps SY7203DBC EN at 0 V while blanked and glitch-free on restore.
#include "../BacklightPad.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace fydetab_backlight;

namespace {

// Model of the three register blocks with Rockchip's write-enable-in-high-half semantics.
struct Model {
  uint32_t gpioDr = 0, gpioDdr = 0, pull = 0, mux = 0;
  std::vector<RegWrite> log;
  static uint32_t merge(uint32_t old, uint32_t value) {
    const uint32_t mask = value >> 16;
    return (old & ~mask) | (value & mask);
  }
  void write(const RegWrite &w) {
    log.push_back(w);
    switch (w.block) {
      case kGpio4:
        assert(w.offset == kGpioSwportDrL || w.offset == kGpioSwportDdrL);
        if (w.offset == kGpioSwportDrL) gpioDr = merge(gpioDr, w.value);
        else gpioDdr = merge(gpioDdr, w.value);
        break;
      case kVccIo6Ioc:
        assert(w.offset == kVccIo6IocGpio4BP);
        pull = merge(pull, w.value);
        break;
      case kBusIoc:
        assert(w.offset == kBusIocGpio4BL);
        mux = merge(mux, w.value);
        break;
    }
  }
  unsigned muxB2() const { return (mux >> 8) & 0xfu; }
  unsigned pullB2() const { return (pull >> 4) & 0x3u; }
  bool drivenLow() const { return muxB2() == 0 && (gpioDdr & kGpioBit) && !(gpioDr & kGpioBit); }
};

void testAddresses() {
  assert(kGpio4Base == 0xfec50000ull);
  assert(kVccIo6IocBase == 0xfd5fc000ull);  // RK3588 IOC 0xFD5F0000 + VCCIO6 0xC000
  assert(kBusIocBase == 0xfd5f8000ull);     // RK3588 IOC 0xFD5F0000 + BUS 0x8000
  assert(kVccIo6IocGpio4BP == 0x0144);      // pinctrl-rockchip.c rk3588_p_regs: RK_GPIO4_B0 -> VCCIO6 + 0x0144
  assert(kBusIocGpio4BL == 0x0088);         // same register the I2C6 M3 mux (GPIO4_B0/B1) uses
  assert(kPin == 10);
}

void testMasksTouchOnlyB2() {
  for (const RegWrite &w : kHoldLow) {
    const uint32_t mask = w.value >> 16;
    if (w.block == kGpio4) assert(mask == kGpioBit);  // not GPIO4_A2 (vcc_5v0), A4 (hp-con), A5 (spk-con)
    if (w.block == kVccIo6Ioc) assert(mask == (0x3u << 4));
    if (w.block == kBusIoc) assert(mask == (0xfu << 8));  // GPIO4_B0/B1 = I2C6 untouched
    assert((w.value & 0xffffu & ~mask) == 0);  // no value bits outside the enabled field
  }
  for (const RegWrite &w : kToPwm) {
    const uint32_t mask = w.value >> 16;
    assert(w.block != kGpio4);
    assert((w.value & 0xffffu & ~mask) == 0);
  }
  // Exact legacy encodings documented in the RCA.
  assert(kHoldLow[0].value == 0x04000000u && kHoldLow[1].value == 0x04000400u);
  assert(kHoldLow[2].value == 0x00300010u && kHoldLow[3].value == 0x0f000000u);
  assert(kToPwm[0].value == 0x00300000u && kToPwm[1].value == 0x0f000b00u);
}

void testBlankDrivesLowBeforeLeavingPwm() {
  Model m;
  // Boot state: UEFI left IOC_4B_L = 0x0b99 (B2 PWM14_M1, B1/B0 I2C6), reset pull-up on B2, GPIO4_A4/A5 outputs high.
  m.mux = 0x0b99u;
  m.pull = 0x3u << 4;
  m.gpioDdr = (1u << 4) | (1u << 5) | (1u << 2);
  m.gpioDr = (1u << 4) | (1u << 5) | (1u << 2);
  const uint32_t otherDr = m.gpioDr & ~kGpioBit, otherDdr = m.gpioDdr & ~kGpioBit;
  bool sawGpioMux = false;
  apply(kHoldLow, [&](const RegWrite &w) {
    m.write(w);
    if (m.muxB2() == 0 && !sawGpioMux) {
      sawGpioMux = true;
      assert(m.drivenLow());  // the first instant the pad is a GPIO, it already drives 0
    }
  });
  assert(sawGpioMux);
  assert(m.drivenLow());
  assert(m.pullB2() == 1);                       // pull-down backstop
  assert((m.mux & 0xffu) == 0x99u);              // I2C6 mux untouched
  assert((m.gpioDr & ~kGpioBit) == otherDr);     // vcc_5v0 / hp / spk lines untouched
  assert((m.gpioDdr & ~kGpioBit) == otherDdr);
}

void testRestoreReturnsToPwmWithoutPullUp() {
  Model m;
  m.mux = 0x0b99u;
  m.pull = 0x3u << 4;
  apply(kHoldLow, [&](const RegWrite &w) { m.write(w); });
  // The caller re-arms PWM14 here, while the pad is still a low GPIO.
  assert(m.drivenLow());
  apply(kToPwm, [&](const RegWrite &w) {
    m.write(w);
    if (m.muxB2() == 0xb) assert(m.pullB2() == 0);  // never PWM14 with the pull-up
  });
  assert(m.muxB2() == 0xb);
  assert(m.pullB2() == 0);
  assert((m.mux & 0xffu) == 0x99u);
}

void testDropPullUpAtBoot() {
  assert(padIsPwm(0x0b99u));
  assert(!padIsPwm(0x0099u));
  Model m;
  m.mux = 0x0b99u;
  m.pull = (0x3u << 4) | (0x3u << 2);  // B2 up, B1 up (I2C6 SDA keeps its own pull)
  m.write(kDropPullUp);
  assert(m.pullB2() == 0);
  assert(((m.pull >> 2) & 0x3u) == 0x3u);
  assert(m.muxB2() == 0xb);
}

}  // namespace

int main() {
  testAddresses();
  testMasksTouchOnlyB2();
  testBlankDrivesLowBeforeLeavingPwm();
  testRestoreReturnsToPwmWithoutPullUp();
  testDropPullUpAtBoot();
  std::printf("test-backlight-pad: all tests passed\n");
  return 0;
}
