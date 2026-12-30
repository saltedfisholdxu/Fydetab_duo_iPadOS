// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Ave2Input.h"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace fydetab_ave2;

static void inputTest() {
  const uint8_t image[] = {90, 1,2,3,4, 91,92, 5,6,7,8, 93,94, 9,10,11,12};
  Input in{image, sizeof(image), 4,2, {1,6,2}, {13,4,1}};
  uint8_t y[24] = {}, uv[12] = {};
  const uint8_t expectedY[] = {1,2,3,4,4,4,5,6,7,8,8,8,5,6,7,8,8,8,5,6,7,8,8,8};
  const uint8_t expectedUV[] = {9,10,11,12,11,12,9,10,11,12,11,12};
  assert(copyNV12(in, y, uv, 6, 4));
  assert(!memcmp(y, expectedY, sizeof(y)) && !memcmp(uv, expectedUV, sizeof(uv)));
  assert(!copyNV12(in, y, uv, 2, 4) && !copyNV12(in, y, uv, 5, 4));
  assert(!copyNV12(in, y, uv, 6, 3) && !copyNV12(in, y, nullptr, 6, 4));
  for (uint64_t length = 0; length < sizeof(image); ++length) {
    auto cut = in;
    cut.bytes = length;
    assert(!copyNV12(cut, y, uv, 6, 4));
  }
  for (uint64_t wrong : {0ull, 1ull, 3ull, 0xffffffffffffffffull}) {
    auto bad = in;
    bad.luma.stride = wrong;
    assert(!bad.valid());
    bad = in;
    bad.chroma.offset = wrong;
    assert(!bad.valid());
  }
  auto bad = in;
  bad.luma.rows = 1;
  assert(!bad.valid());
  bad = in;
  bad.chroma.stride = 2;
  assert(!bad.valid());
  bad = in;
  bad.width = 0x100000004ull;
  assert(!bad.valid());
  bad = in;
  bad.data = nullptr;
  assert(!bad.valid());
  assert(validSize(1600, 2560) && validSize(2560,1600) && validSize(1280,720));
  assert(!validSize(0,0) && !validSize(1599,2560) && !validSize(4096,4096));
  assert(!validSize(UINT64_MAX - 1, 2560));
}

static void ringTest() {
  std::vector<uint8_t> records(kRingSize);
  Request request{};
  auto get = [&](uint32_t seq, uint32_t selector, size_t bytes = kRingSize) {
    return findRequest(records.data(), bytes, seq, selector, request);
  };
  auto set = [&](uint32_t seq, uint32_t index, uint32_t kind) {
    auto *p = records.data() + index * kRecord;
    p[0] = 1;
    memcpy(p + 4, &seq, 4);
    memcpy(p + 0xc0, &kind, 4);
  };
  assert(!get(0, 7));
  set(31, 31, 0x4569);
  assert(!get(31, 7, kRingSize-1) && !get(31, 3));
  assert(get(31, 7) && request.record == records.data() + 31 * kRecord);
  set(32, 0, 0x4569);
  assert(!get(0, 7));    // stale sequence at the same slot
  assert(get(32, 7));
  set(33, 2, 0x4569);
  assert(!get(33, 7));   // number does not point at the live record
  set(UINT32_MAX, 31, 0x4569);
  assert(get(UINT32_MAX, 7));
  for (uint32_t sel = 3; sel <= 8; ++sel) {
    const uint32_t kinds[] = {0x4568, 0x4567, 0x456b, 0x456a, 0x4569, 0x456c};
    set(sel, sel, kinds[sel - 3]);
    for (uint32_t other = 0; other <= 9; ++other) assert(get(sel, other) == (sel == other));
  }
}

int main() {
  inputTest();
  ringTest();
  puts("AVE2 NV12 and request ring tests passed");
}
