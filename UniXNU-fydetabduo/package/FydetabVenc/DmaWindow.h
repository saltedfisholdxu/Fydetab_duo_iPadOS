// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include <string.h>

namespace fydetab_venc {
constexpr uint32_t kBase = 0x6a000000u;
constexpr uint32_t kBytes = 48u << 20;
constexpr uint32_t kLimit = kBase + kBytes;
static_assert(kLimit > kBase && (kBase | kBytes) % 0x10000 == 0);

// DarwinBoot writes sorted little-endian (base,size) pairs at ExitBootServices.
// ADT properties can be only four-byte aligned. Never span a hole, combine
// fragments or accept a partly initialized table.
inline bool coversWindow(const void *table, unsigned bytes) {
  if (!table || !bytes || bytes % 16 || bytes > 64u * 16) return false;
  const auto *p = static_cast<const uint8_t *>(table);
  uint64_t previousEnd = 0;
  bool covered = false, padding = false;
  for (unsigned i = 0; i < bytes; i += 16) {
    uint64_t range[2];
    memcpy(range, p + i, sizeof(range));
    const uint64_t start = range[0], size = range[1];
    if (!start && !size) {
      padding = true;
      continue;
    }
    if (padding || !size || (start | size) % 4096 || start < previousEnd ||
        size > UINT64_MAX - start) return false;
    previousEnd = start + size;
    if (start <= kBase && previousEnd >= kLimit) covered = true;
  }
  return covered;
}

// VEPU580's two IOMMUs must both be idle, without translation, pending
// faults or page tables. This is the RK3588S reset signature.
inline bool mmuIdle(uint32_t dte, uint32_t status, uint32_t raw, uint32_t irq) {
  return dte == 0 && status == 0x18u && raw == 0 && irq == 0;
}

// EncShim translates words 160..183. An unused plane can be zero and
// the bitstream and external line-buffer top pointers can be one past.
inline bool validAddresses(const uint32_t *regs) {
  for (unsigned i = 160; i <= 183; ++i) {
    const uint32_t addr = regs[i];
    if (!addr) continue;
    if (addr < kBase || addr > kLimit ||
        (addr == kLimit && i != 172 && i != 182)) return false;
  }
  const uint32_t top = regs[172], bottom = regs[173];
  return regs[160] && regs[161] && bottom && bottom < top &&
         regs[174] >= bottom && regs[174] < top &&
         regs[175] >= bottom && regs[175] < top;
}
}  // namespace fydetab_venc
