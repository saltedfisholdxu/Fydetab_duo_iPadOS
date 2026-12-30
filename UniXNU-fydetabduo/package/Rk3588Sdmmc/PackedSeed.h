// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// PackedSeed.h -- parser and validator for raw NXSB and DarwinBoot DBRDISK1 Data seeds.
// Pure C++, no kernel dependency: tests/test-sdmmc-host.cpp exercises this exact header.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace sdmmc {

constexpr uint64_t kSeedPageBytes = 4096;
constexpr uint64_t kSeedMinContainerBytes = 64ull << 20;
constexpr uint64_t kSeedDefaultZeroBytes = 64ull << 20;
constexpr uint64_t kSeedZeroTailPadBytes = 16ull << 20;
constexpr uint64_t kSeedMaxPackedInput = 256ull << 20;
constexpr uint64_t kSeedMaxExtents = 65536;

struct SeedInfo {
  bool packed = false;
  uint32_t apfsBlock = 0;
  uint64_t apfsCount = 0;
  uint64_t containerBytes = 0;
  uint64_t extentCount = 0;
  uint64_t payloadOffset = 0;
  uint64_t maxExtentEnd = 0;
  uint64_t zeroEndBytes = 0;
};

namespace seed_detail {

inline uint32_t le32(const uint8_t *p) {
  uint32_t v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

inline uint64_t le64(const uint8_t *p) {
  uint64_t v = 0;
  memcpy(&v, p, sizeof(v));
  return v;
}

inline uint64_t maxU64(uint64_t a, uint64_t b) { return a > b ? a : b; }
inline uint64_t minU64(uint64_t a, uint64_t b) { return a < b ? a : b; }

inline bool parseNxsb(const uint8_t *block0, uint64_t maxContainerBytes, SeedInfo &out, uint64_t &xpEndBytes) {
  xpEndBytes = 0;
  if (memcmp(block0 + 32, "NXSB", 4) != 0) return false;
  const uint32_t apfsBlock = le32(block0 + 36);
  const uint64_t apfsCount = le64(block0 + 40);
  if (apfsBlock < 4096u || apfsBlock > 65536u || (apfsBlock & (apfsBlock - 1u)) != 0) return false;
  if (!apfsCount || apfsCount > maxContainerBytes / apfsBlock) return false;
  const uint64_t containerBytes = static_cast<uint64_t>(apfsBlock) * apfsCount;
  if ((containerBytes & 0xfffffull) != 0 || containerBytes < kSeedMinContainerBytes) return false;

  // APFS checkpoint descriptor & data rings (nx_superblock_t offsets +104..+127).
  // Bit 63 of nx_xp_desc_base marks a b-tree checkpoint area rather than a contiguous ring; ignore if set.
  const uint32_t xpDescBlocks = le32(block0 + 104);
  const uint32_t xpDataBlocks = le32(block0 + 108);
  const uint64_t xpDescBase = le64(block0 + 112);
  const uint64_t xpDataBase = le64(block0 + 120);
  if ((xpDescBase & (1ull << 63)) == 0 && xpDescBlocks > 0 && xpDescBase <= apfsCount &&
      xpDescBlocks <= apfsCount - xpDescBase) {
    xpEndBytes = maxU64(xpEndBytes, (xpDescBase + xpDescBlocks) * static_cast<uint64_t>(apfsBlock));
  }
  if ((xpDataBase & (1ull << 63)) == 0 && xpDataBlocks > 0 && xpDataBase <= apfsCount &&
      xpDataBlocks <= apfsCount - xpDataBase) {
    xpEndBytes = maxU64(xpEndBytes, (xpDataBase + xpDataBlocks) * static_cast<uint64_t>(apfsBlock));
  }

  out.apfsBlock = apfsBlock;
  out.apfsCount = apfsCount;
  out.containerBytes = containerBytes;
  return true;
}

}  // namespace seed_detail

inline bool isPackedSeed(const uint8_t *seed, uint64_t seedBytes) {
  return seed && seedBytes >= 8 && memcmp(seed, "DBRDISK1", 8) == 0;
}

inline bool parseSeed(const uint8_t *seed, uint64_t seedBytes, uint64_t maxContainerBytes, SeedInfo &out) {
  out = SeedInfo{};
  if (!seed || !seedBytes || maxContainerBytes < kSeedMinContainerBytes) return false;

  if (isPackedSeed(seed, seedBytes)) {
    if (seedBytes < 32 || seedBytes > kSeedMaxPackedInput) return false;
    if (seed_detail::le32(seed + 8) != 1u || seed_detail::le32(seed + 12) != kSeedPageBytes) return false;
    const uint64_t logical = seed_detail::le64(seed + 16);
    const uint64_t count = seed_detail::le64(seed + 24);
    if (!logical || logical > maxContainerBytes || (logical & (kSeedPageBytes - 1u)) != 0) return false;
    if (!count || count > kSeedMaxExtents || count > (seedBytes - 32u) / 16u) return false;

    const uint64_t tableEnd = 32u + count * 16u;
    uint64_t cursor = tableEnd;
    uint64_t prevEnd = 0;
    const uint8_t *block0 = nullptr;

    for (uint64_t i = 0; i < count; ++i) {
      const uint64_t off = seed_detail::le64(seed + 32u + i * 16u);
      const uint64_t len = seed_detail::le64(seed + 40u + i * 16u);
      if (!len || ((off | len) & (kSeedPageBytes - 1u)) != 0) return false;
      if (off < prevEnd || off > logical || len > logical - off || len > seedBytes - cursor) return false;
      if (i == 0 && off == 0 && len >= kSeedPageBytes) block0 = seed + cursor;
      prevEnd = off + len;
      cursor += len;
    }
    if (cursor != seedBytes || !block0) return false;

    uint64_t xpEndBytes = 0;
    if (!seed_detail::parseNxsb(block0, maxContainerBytes, out, xpEndBytes)) return false;
    if (out.containerBytes != logical) return false;

    out.packed = true;
    out.extentCount = count;
    out.payloadOffset = tableEnd;
    out.maxExtentEnd = prevEnd;

    // Zero at least 64 MiB and at least 16 MiB past the highest non-zero APFS metadata extent & checkpoint ring
    // so any all-zero spaceman bitmap or checkpoint blocks start clean on previously used microSD media.
    uint64_t padEnd = (prevEnd <= out.containerBytes - kSeedZeroTailPadBytes) ? (prevEnd + kSeedZeroTailPadBytes)
                                                                              : out.containerBytes;
    uint64_t zeroEnd = seed_detail::maxU64(kSeedDefaultZeroBytes, seed_detail::maxU64(padEnd, xpEndBytes));
    zeroEnd = (zeroEnd + kSeedPageBytes - 1u) & ~(kSeedPageBytes - 1u);
    out.zeroEndBytes = seed_detail::minU64(zeroEnd, out.containerBytes);
    return true;
  }

  // Raw trimmed APFS container image (legacy RAMDisk format).
  if (seedBytes < kSeedPageBytes || (seedBytes & (kSeedPageBytes - 1u)) != 0) return false;
  uint64_t xpEndBytes = 0;
  if (!seed_detail::parseNxsb(seed, maxContainerBytes, out, xpEndBytes)) return false;
  if (out.containerBytes < seedBytes) return false;

  out.packed = false;
  out.extentCount = 1;
  out.payloadOffset = 0;
  out.maxExtentEnd = seedBytes;
  uint64_t zeroEnd = seed_detail::maxU64(kSeedDefaultZeroBytes, seed_detail::maxU64(seedBytes, xpEndBytes));
  zeroEnd = (zeroEnd + kSeedPageBytes - 1u) & ~(kSeedPageBytes - 1u);
  out.zeroEndBytes = seed_detail::minU64(zeroEnd, out.containerBytes);
  return true;
}

template <class Fn>
inline bool forEachSeedExtent(const uint8_t *seed, const SeedInfo &info, Fn &&fn) {
  if (!seed) return false;
  if (!info.packed) {
    return fn(0ull, seed, info.maxExtentEnd);
  }
  uint64_t cursor = info.payloadOffset;
  for (uint64_t i = 0; i < info.extentCount; ++i) {
    const uint64_t off = seed_detail::le64(seed + 32u + i * 16u);
    const uint64_t len = seed_detail::le64(seed + 40u + i * 16u);
    if (!fn(off, seed + cursor, len)) return false;
    cursor += len;
  }
  return true;
}

}  // namespace sdmmc
