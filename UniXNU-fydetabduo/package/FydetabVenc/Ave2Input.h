// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace fydetab_ave2 {

inline bool validSize(uint64_t width, uint64_t height) {
  return width >= 2 && height >= 2 && width <= 2560 && height <= 2560 &&
         ((width | height) & 1) == 0 && width * height <= 1600 * 2560;
}

struct Plane {
  uint64_t offset, stride, rows;

  bool fits(uint64_t bytes, uint64_t width, uint64_t usedRows) const {
    return offset <= bytes && width <= bytes - offset && rows >= usedRows &&
           stride >= width && usedRows - 1 <= (bytes - offset - width) / stride;
  }
};

struct Input {
  const uint8_t *data;
  uint64_t bytes, width, height;
  Plane luma, chroma;

  bool valid() const {
    return data && validSize(width, height) && chroma.offset <= bytes &&
           luma.fits(chroma.offset, width, height) &&
           chroma.fits(bytes, width, height / 2);
  }
};

// The MPP session owns both destination planes and supplies their padded size.
// Extend the image at the right/bottom edges without reading IOSurface padding.
inline bool copyNV12(const Input &in, uint8_t *y, uint8_t *uv, uint32_t stride, uint32_t rows) {
  if (!in.valid() || !y || !uv || ((stride | rows) & 1) || stride < in.width ||
      rows < in.height || stride > 4096 || rows > 4096) return false;
  for (unsigned plane = 0; plane < 2; ++plane) {
    const Plane &p = plane ? in.chroma : in.luma;
    const uint64_t count = in.height >> plane;
    const size_t step = 1u << plane;
    uint8_t *dst = plane ? uv : y;
    for (uint32_t row = 0; row < (rows >> plane); ++row, dst += stride) {
      if (row >= count) {
        memcpy(dst, dst - stride, stride);
        continue;
      }
      memcpy(dst, in.data + p.offset + row * p.stride, in.width);
      for (size_t x = in.width; x < stride; x += step)
        memcpy(dst + x, dst + in.width - step, step);
    }
  }
  return true;
}

constexpr size_t kRecord = 0x10630;
constexpr size_t kSlots = 32;
constexpr size_t kRingSize = kSlots * kRecord;

struct Request {
  uint8_t *record;
};

inline bool findRequest(uint8_t *ring, size_t bytes, uint32_t seq, uint32_t selector,
                        Request &req) {
  constexpr uint32_t kind[] = {0x4568, 0x4567, 0x456b, 0x456a, 0x4569, 0x456c};
  req = {};
  if (!ring || bytes < kRingSize || selector < 3 || selector > 8) return false;
  uint8_t *p = ring + (seq % kSlots) * kRecord;
  uint32_t counter, type;
  memcpy(&counter, p + 4, sizeof(counter));
  memcpy(&type, p + 0xc0, sizeof(type));
  if (!p[0] || counter != seq || type != kind[selector - 3]) return false;
  req.record = p;
  return true;
}
}  // namespace fydetab_ave2
