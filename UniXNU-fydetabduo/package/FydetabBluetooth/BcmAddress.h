// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "BcmPatch.h"

namespace fydetab_bt {

// The Wi-Fi driver supplies cur_etheraddr in network order. The controller
// uses the opposite byte order for both Read_BD_ADDR and BCM Write_BD_ADDR.
inline bool sameAddress(const uint8_t *a, const uint8_t *b) {
  for (unsigned i = 0; i < 6; ++i)
    if (a[i] != b[i]) return false;
  return true;
}

inline bool usableAddress(const uint8_t *mac) {
  if (!mac || (mac[0] & 1u)) return false;
  // Reject the Broadcom reference prefix used by the AP6275P NVRAM
  // template, plus unicast placeholders from Linux btbcm_check_bdaddr().
  // The other known defaults (including the openFyde override) have the
  // group bit set or all six bytes equal.
  if (mac[0] == 0 && mac[1] == 0x90 && mac[2] == 0x4c) return false;
  constexpr uint8_t defaults[][6] = {
    {0x00, 0x20, 0x70, 0x02, 0xa0, 0},
    {0x20, 0x70, 0x02, 0xa0, 0, 0},
    {0x20, 0x76, 0xa0, 0, 0x56, 0x79},
  };
  for (const auto &address : defaults)
    if (sameAddress(mac, address)) return false;
  for (unsigned i = 1; i < 6; ++i)
    if (mac[i] != mac[0]) return true;
  return false;
}

// Only called after the patch has booted. Preserve a working controller
// address. If no valid address is available, use the board's globally
// assigned Wi-Fi identity to derive a stable, locally administered unicast
// address for this power cycle. No persistent configuration writes.
template <class Port>
const char *prepareAddress(Port &port, Report &report, const uint8_t *wifiMac) {
  report.hasBdAddr = false;
  if (!bcm4362A2(report.version)) return "bdaddr-wrong-rom";
  if (const char *err = command(port, kReadBdAddr, report)) return err;
  uint8_t mac[6];
  for (unsigned i = 0; i < 6; ++i) mac[i] = report.bdAddr[5 - i];
  if (usableAddress(mac) && (!wifiMac || !sameAddress(mac, wifiMac))) return nullptr;

  report.hasBdAddr = false;
  if (!usableAddress(wifiMac) || (wifiMac[0] & 2u)) return "bdaddr-no-source";
  for (unsigned i = 0; i < 6; ++i) mac[i] = wifiMac[i];
  mac[0] |= 2u;
  // Avoid synthesizing a uniform placeholder from an otherwise valid MAC.
  if (!usableAddress(mac)) return "bdaddr-derived-invalid";
  uint8_t candidate[6];
  for (unsigned i = 0; i < 6; ++i) candidate[i] = mac[5 - i];
  if (const char *err = command(port, 0xfc01, report, candidate, 6)) return err;
  if (const char *err = command(port, kReadBdAddr, report)) return err;
  if (!sameAddress(report.bdAddr, candidate)) {
    report.hasBdAddr = false;
    return "bdaddr-readback";
  }
  return nullptr;
}

}  // namespace fydetab_bt
