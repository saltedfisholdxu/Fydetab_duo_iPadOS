// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "H4Probe.h"

namespace fydetab_bt {

struct PatchProgress {
  Version rom;
  uint32_t records;
};

// Linux v6.12 drivers/bluetooth/btbcm.c, bcm_uart_subver_table.
inline bool bcm4362A2(const Version &v) {
  return v.manufacturer == 0x000f && v.subversion == 0x1111;
}

// Only the build-time SHA-256 pinned HCD can be embedded. Check all record
// boundaries and the write/launch sequence again before changing the baud.
// The ranges below bound the destinations in that particular AP6275P image.
inline bool validBcmPatch(const uint8_t *data, uint32_t size) {
  if (!data || size > 128u * 1024u) return false;
  bool wrote = false;
  while (size >= 7) {
    const uint16_t op = little16(data);
    const uint32_t n = data[2];
    if (n < 4 || n > size - 3) return false;
    const uint32_t addr = little16(data + 3) | (uint32_t(little16(data + 5)) << 16);
    if (op == 0xfc4e) return wrote && size == 7 && addr == 0xffffffffu;
    if (op != 0xfc4c || n == 4) return false;
    const uint64_t end = uint64_t(addr) + n - 4;
    if (!((addr >= 0x160800 && end <= 0x170274) ||
          (addr >= 0x221d9c && end <= 0x222524) ||
          (addr >= 0x240000 && end <= 0x242afa))) return false;
    wrote = true;
    data += 3 + n;
    size -= 3 + n;
  }
  return false;
}

// Both the mini-driver download and the final H4 link use the board speed.
template <class Port>
const char *setBcmLineSpeed(Port &port, Report &report) {
  const uint8_t baud[] = {0, 0, 0x60, 0xe3, 0x16, 0}; // 1,500,000 LE
  if (const char *err = command(port, 0xfc18, report, baud, sizeof(baud))) return err;
  port.sleepMs(200);
  return port.setBaud(1500000) ? nullptr : "hcd-fast-baud";
}

// Caller owns the powered UART, just completed Reset + Read Local Version,
// and must power down on failure. Follow openFyde's brcm_patchram_plus1
// --no2bytes --use_baudrate_for_download --tosleep 200000 --baudrate 1500000.
// Leave both sides at 115200 after the RAM launch for the caller to take over.
template <class Port>
const char *downloadBcmPatch(Port &port, Report &report, const uint8_t *data,
                             uint32_t size, PatchProgress &progress, void (*onProgress)() = nullptr) {
  progress = {report.version, 0};
  if (!bcm4362A2(progress.rom)) return "hcd-wrong-rom";
  if (!size) return "hcd-missing";
  if (!validBcmPatch(data, size)) return "hcd-format";

  const uint64_t start = port.nowUs();
  if (const char *err = setBcmLineSpeed(port, report)) return err;
  if (const char *err = command(port, 0xfc2e, report)) return err;
  port.sleepMs(200);

  while (size) {
    // A stream of slowly acknowledged commands must not occupy the worker
    // for hundreds of per-command deadlines.
    if (port.nowUs() - start >= 15000000u) return "hcd-timeout";
    const uint8_t n = data[2];
    if (const char *err = command(port, little16(data), report, data + 3, n)) return err;
    ++progress.records;
    // Eight acknowledged records take at most 8 x 300 ms of command
    // budgets. Failed or unrelated responses never extend the boot wait.
    if (onProgress && progress.records % 8u == 0) onProgress();
    data += 3 + n;
    size -= 3 + n;
  }
  port.sleepMs(200);
  if (!port.setBaud(115200)) return "hcd-boot-baud";
  if (const char *err = command(port, kReset, report)) return err;
  if (const char *err = command(port, kReadVersion, report)) return err;
  return bcm4362A2(report.version) ? nullptr : "hcd-wrong-version";
}

}  // namespace fydetab_bt
