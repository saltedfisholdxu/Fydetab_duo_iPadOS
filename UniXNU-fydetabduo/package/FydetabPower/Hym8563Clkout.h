// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace fydetab_power {

// I2C6 HYM8563 CLKOUT supplies the AP6275P (Wi-Fi and Bluetooth).
// rtc-hym8563.c: register 0x0d, FE[7] enables, FD[1:0]=0 selects 32768 Hz.
// Like the board's critical Linux clock, this has no Bluetooth-only teardown.
// Leave an active clock untouched even if it is at an unexpected rate.
template <class Bus>
const char *prepareBtClkout(const char *mode, Bus &bus, uint8_t address) {
  // The isolated ROM probe and the resident driver need the same clock
  // before BT_REG_ON rises. Boots without either option leave I2C6 alone.
  if (!mode || (mode[0] != '1' && mode[0] != '2') || mode[1]) return nullptr;
  constexpr uint8_t kClkout = 0x0d, kEnable = 0x80, kDivider = 3;
  uint8_t value = 0;
  if (bus.readReg(address, kClkout, &value, 1)) return "read-failed";
  if (value & kEnable)
    return (value & kDivider) ? "other-rate-preserved" : "32768-inherited";

  const uint8_t packet[] = {kClkout, static_cast<uint8_t>((value & ~kDivider) | kEnable)};
  if (bus.writeReg(address, packet, sizeof(packet))) return "write-failed";
  if (bus.readReg(address, kClkout, &value, 1)) return "readback-failed";
  return (value & (kEnable | kDivider)) == kEnable ? "32768-enabled" : "readback-mismatch";
}

}  // namespace fydetab_power
