// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../DmaWindow.h"
#include <cassert>
#include <cstdio>

using namespace fydetab_venc;

static void tables() {
  static_assert(kBase == 0x6a000000 && kLimit == 0x6d000000);
  uint64_t empty[16] = {};
  assert(!coversWindow(nullptr, sizeof(empty)));
  assert(!coversWindow(empty, sizeof(empty)));
  const uint64_t kept[] = {0x62000000, 0x200000, kBase, kBytes};
  assert(coversWindow(kept, sizeof(kept)));
  // Simulate an ADT property aligned to 4 bytes, padded with empty slots.
  const uint64_t ranges[16] = {0x40000000, 0xa6180000, 0x1f8000000, 0x8000000};
  alignas(8) uint8_t raw[sizeof(ranges) + 4] = {};
  memcpy(raw + 4, ranges, sizeof(ranges));
  assert(coversWindow(raw + 4, sizeof(ranges)));
  assert(!coversWindow(raw + 4, sizeof(ranges) - 1));
  assert(!coversWindow(raw + 4, 0));
  uint64_t tooLong[130] = {kBase, kBytes};
  assert(coversWindow(tooLong, 64 * 16));
  assert(!coversWindow(tooLong, sizeof(tooLong)));

  const uint64_t rejected[][4] = {
      {kBase, kBytes - 4096, 0, 0},
      {kBase + 4096, kBytes, 0, 0},
      {kBase, 4096, kBase + 8192, kBytes - 8192},  // gap
      {kBase, 4096, kBase + 4096, kBytes - 4096},  // no single covering run
      {0, 0, kBase, kBytes},                      // data after padding
      {kBase, kBytes, kLimit - 4096, 8192},      // overlap
      {kBase, kBytes, 0x62000000, 0x200000},    // unsorted
      {kBase, kBytes, kLimit, 0},
      {kBase - 1, kBytes + 1, 0, 0},             // unaligned
      {kBase, kBytes, kLimit, UINT64_MAX - 4095},
      {kBase, UINT64_MAX - 4095, 0, 0},
  };
  for (const auto &t : rejected) assert(!coversWindow(t, sizeof(t)));
}

static void addresses() {
  uint32_t regs[184] = {};
  assert(!validAddresses(regs));
  regs[160] = kBase;
  regs[161] = regs[162] = kBase + 4096;
  regs[172] = kLimit;
  regs[173] = regs[174] = kLimit - 4096;
  regs[175] = regs[173] + 64;
  assert(validAddresses(regs));
  regs[172]--;  // H.264 inclusive stream top
  assert(validAddresses(regs));
  for (unsigned i = 160; i <= 183; ++i) {
    const uint32_t save = regs[i];
    regs[i] = kBase - 1;
    assert(!validAddresses(regs));
    regs[i] = kLimit + 1;
    assert(!validAddresses(regs));
    regs[i] = kLimit;
    assert(validAddresses(regs) == (i == 172 || i == 182));
    regs[i] = 0;
    if (i <= 161 || (i >= 172 && i <= 175)) assert(!validAddresses(regs));
    regs[i] = save;
  }
  regs[174] = regs[173] - 1;
  assert(!validAddresses(regs));
  regs[174] = regs[173];
  regs[175] = regs[172];
  assert(!validAddresses(regs));
  regs[175] = regs[173];
  regs[172] = regs[173];
  assert(!validAddresses(regs));
}

int main() {
  tables();
  addresses();
  assert(mmuIdle(0, 0x18, 0, 0));
  assert(!mmuIdle(0, 0, 0, 0));
  assert(!mmuIdle(0, 0x19, 0, 0));
  assert(!mmuIdle(0, 0x1a, 0, 0));
  assert(!mmuIdle(4096, 0x18, 0, 0));
  assert(!mmuIdle(0, 0x18, 1, 0));
  assert(!mmuIdle(0, 0x18, 0, 1));
  std::puts("PASS: VENC DMA ownership, MMU and translated addresses");
}
