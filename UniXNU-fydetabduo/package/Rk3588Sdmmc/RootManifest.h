// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// RootManifest.h -- the SHNGROOT manifest of the `userdata` partition.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace sdmmc {

constexpr uint32_t kRootManifestBytes = 4096;
constexpr uint32_t kRootHeaderBytes = 24;
constexpr uint32_t kRootEntryBytes = 128;
constexpr uint32_t kRootDigestOffset = 4064;
constexpr uint32_t kRootNameBytes = 32;
constexpr uint32_t kRootMaxWindows = 4;
constexpr uint32_t kRootSectorBytes = 512;
constexpr uint32_t kRootReadOnly = 1;

struct RootWindow {
  char name[kRootNameBytes];
  uint64_t offset;
  uint64_t size;
  uint8_t sha256[32];
};

struct RootManifest {
  uint32_t count;
  uint64_t imageBytes;
  RootWindow window[kRootMaxWindows];
};

enum RootStatus : int {
  kRootOk = 0,
  kRootNoMagic = 1,
  kRootBadVersion = 2,
  kRootBadDigest = 3,
  kRootBadBounds = 4,
  kRootBadName = 5,
  kRootOverlap = 6,
  kRootBadAttributes = 7
};

inline const char *rootStatusName(int status) {
  switch (status) {
    case kRootOk: return "ok";
    case kRootNoMagic: return "no SHNGROOT magic";
    case kRootBadVersion: return "unsupported version or window count";
    case kRootBadDigest: return "manifest digest mismatch";
    case kRootBadBounds: return "window outside the image or the partition";
    case kRootBadName: return "bad or repeated window name";
    case kRootOverlap: return "overlapping windows";
    case kRootBadAttributes: return "window is not a read-only 512-byte-sector image";
    default: return "unknown";
  }
}

namespace root_detail {
inline uint32_t le32(const uint8_t *p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t le64(const uint8_t *p) { return le32(p) | (static_cast<uint64_t>(le32(p + 4)) << 32); }
inline bool sameText(const char *a, const char *b) {
  while (*a && *a == *b) {
    ++a;
    ++b;
  }
  return *a == *b;
}
constexpr uint64_t roundUp(uint64_t value, uint64_t unit) { return (value + unit - 1) / unit * unit; }
}  // namespace root_detail

template <class Sha256>
int parseRootManifest(const uint8_t *page, uint64_t partitionBytes, Sha256 &&sha256, RootManifest &out) {
  out = RootManifest{};
  static const char magic[8] = {'S', 'H', 'N', 'G', 'R', 'O', 'O', 'T'};
  for (unsigned i = 0; i < 8; ++i)
    if (page[i] != static_cast<uint8_t>(magic[i])) return kRootNoMagic;
  const uint32_t version = root_detail::le32(page + 8), count = root_detail::le32(page + 12);
  const uint64_t imageBytes = root_detail::le64(page + 16);
  if (version != 1 || !count || count > kRootMaxWindows) return kRootBadVersion;

  uint8_t digest[32];
  sha256(page, kRootDigestOffset, digest);
  for (unsigned i = 0; i < 32; ++i)
    if (digest[i] != page[kRootDigestOffset + i]) return kRootBadDigest;

  if (imageBytes < 4096 || (imageBytes & 4095) || imageBytes > partitionBytes) return kRootBadBounds;
  for (uint32_t index = 0; index < count; ++index) {
    const uint8_t *entry = page + kRootHeaderBytes + kRootEntryBytes * index;
    const uint64_t offset = root_detail::le64(entry + 32), size = root_detail::le64(entry + 40);
    if ((offset & 4095) || offset < 4096 || (size & 511) || !size || offset >= imageBytes || size > imageBytes - offset ||
        root_detail::roundUp(size, 4096) > imageBytes - offset) {
      return kRootBadBounds;
    }
    if (root_detail::le32(entry + 48) != kRootSectorBytes || root_detail::le32(entry + 52) != kRootReadOnly) return kRootBadAttributes;
    unsigned length = 0;
    while (length < kRootNameBytes && entry[length] >= 0x20 && entry[length] <= 0x7e) ++length;
    if (!length || length == kRootNameBytes || entry[length] != 0) return kRootBadName;

    RootWindow &window = out.window[index];
    for (unsigned i = 0; i < kRootNameBytes; ++i) window.name[i] = static_cast<char>(entry[i]);
    window.name[kRootNameBytes - 1] = 0;
    window.offset = offset;
    window.size = size;
    for (unsigned i = 0; i < 32; ++i) window.sha256[i] = entry[56 + i];
    for (uint32_t prior = 0; prior < index; ++prior) {
      const RootWindow &other = out.window[prior];
      if (root_detail::sameText(window.name, other.name)) return kRootBadName;
      if (offset < other.offset + root_detail::roundUp(other.size, 4096) && other.offset < offset + root_detail::roundUp(size, 4096)) return kRootOverlap;
    }
  }
  out.count = count;
  out.imageBytes = imageBytes;
  return kRootOk;
}

struct RootPlan {
  unsigned count;
  unsigned order[kRootMaxWindows];
};

inline bool buildRootPlan(const RootManifest &manifest, RootPlan &plan) {
  plan = RootPlan{};
  if (!manifest.count || manifest.count > kRootMaxWindows) return false;
  unsigned system = manifest.count, os = manifest.count;
  for (unsigned i = 0; i < manifest.count; ++i) {
    if (root_detail::sameText(manifest.window[i].name, "SystemOS")) system = i;
    if (root_detail::sameText(manifest.window[i].name, "OS")) os = i;
  }
  if (os == manifest.count) return false;
  unsigned position = 0;
  if (system != manifest.count) plan.order[position++] = system;
  for (unsigned i = 0; i < manifest.count; ++i)
    if (i != system && i != os) plan.order[position++] = i;
  plan.order[position++] = os;
  plan.count = position;
  return true;
}

}  // namespace sdmmc
