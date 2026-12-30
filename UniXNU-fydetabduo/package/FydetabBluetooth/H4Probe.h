// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace fydetab_bt {

struct Version {
  uint8_t hci;
  uint16_t revision;
  uint8_t lmp;
  uint16_t manufacturer;
  uint16_t subversion;
};

struct Report {
  Version version;
  uint8_t bdAddr[6];
  bool hasBdAddr;
  uint16_t opcode;
  uint8_t status;
  uint8_t lineStatus;
  uint8_t modemStatus;
  uint32_t initDr;
  uint32_t initDdr;
  uint32_t initExt;
  bool preHigh;
};

constexpr uint16_t kReset = 0x0c03;
constexpr uint16_t kReadVersion = 0x1001;
constexpr uint16_t kReadBdAddr = 0x1009;
constexpr uint32_t kCommandTimeoutUs = 300000;

inline uint16_t little16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

// The ROM probe expects only H4 events. Consume every byte of unrelated
// events, including vendor events with embedded 04 0e sequences. An unknown
// packet type is fatal: guessing at frame boundaries risks a false match.
template <class Port>
const char *command(Port &port, uint16_t opcode, Report &report,
                    const uint8_t *params = nullptr, uint8_t paramLength = 0) {
  report.opcode = opcode;
  report.status = 0;
  if (paramLength && !params) return "missing-parameters";
  if (opcode == kReadBdAddr) report.hasBdAddr = false;
  const uint64_t start = port.nowUs();
  const uint8_t request[] = {0x01, static_cast<uint8_t>(opcode),
                            static_cast<uint8_t>(opcode >> 8), paramLength};
  for (uint8_t byte : request) {
    if (!port.send(byte, start)) return "tx-timeout";
  }
  for (unsigned i = 0; i < paramLength; ++i) {
    if (!port.send(params[i], start)) return "tx-timeout";
  }

  for (;;) {
    uint8_t header[3];
    for (auto &byte : header) {
      if (!port.receive(byte, start)) return "rx-failed";
    }
    if (header[0] != 0x04) return "unexpected-h4-type";
    const unsigned length = header[2];
    uint8_t payload[12] = {};
    for (unsigned i = 0; i < length; ++i) {
      uint8_t byte;
      if (!port.receive(byte, start)) return "rx-failed";
      if (i < sizeof(payload)) payload[i] = byte;
    }

    if (header[1] == 0x10) return "hardware-error";
    if (header[1] == 0x0f) {  // Initialization commands require Command Complete.
      if (length != 4) return "bad-status-length";
      if (little16(payload + 2) == opcode && payload[0]) {
        report.status = payload[0];
        return "command-rejected";
      }
      continue;
    }
    if (header[1] != 0x0e) continue;
    if (length < 3) return "bad-complete-length";
    if (little16(payload + 1) != opcode) continue;
    if (length < 4) return "missing-status";
    report.status = payload[3];
    if (report.status) return "command-failed";
    if (!payload[0]) return "no-command-credit";
    if (opcode == kReset) {
      if (length != 4) return "bad-reset-length";
    } else if (opcode == kReadVersion) {
      if (length != sizeof(payload)) return "bad-version-length";
      report.version = {payload[4], little16(payload + 5), payload[7],
                        little16(payload + 8), little16(payload + 10)};
    } else if (opcode == kReadBdAddr) {
      if (length != 10) return "bad-bdaddr-length";
      for (unsigned i = 0; i < 6; ++i) report.bdAddr[i] = payload[4 + i];
      report.hasBdAddr = true;
    } else if (length != 4) {
      return "bad-vendor-length";
    }
    return nullptr;
  }
}

}  // namespace fydetab_bt
