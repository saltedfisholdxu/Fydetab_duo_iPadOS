// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Ave2Sample.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

using fydetab_ave2::SampleWriter;
using Bytes = std::vector<uint8_t>;

// libx264 and libx265, 32x32 black at 2 Hz, no B frames. No network or codec
// dependencies in the host tests. Vary prefix widths to exercise normalization.
static const Bytes sps = {0x67,0x64,0,10,0xac,0xb2,0x12,0xd8,8,0x80,0,0,3,0,0x80,0,0,3,2,7,0x89,0x13,0x24};
static const Bytes pps = {0x68,0xeb,0xc3,0xcb,0x22,0xc0};
static const Bytes idr = {0x65,0x88,0x84,5,0x3f,0xfe,0xf7,0xc7,0x4f,0xc0,0xa6,0xea,0xdc,0x22,0xcb,0x9c,0x49,0,0x7f,0xe1};
static const Bytes pred = {0x41,0x9a,0x3b,0x10,0x4b,0xff,0xfe,0xb5,0xc0};
static const Bytes hvps = {0x40,1,12,1,0xff,0xff,1,0x60,0,0,3,0,0x90,0,0,3,0,0,3,0,0x1e,0x92,0x80,0x90};
static const Bytes hsps = {0x42,1,1,1,0x60,0,0,3,0,0x90,0,0,3,0,0,3,0,0x1e,0xa0,0x42,8,0x59,0x64,0xab,0x93,0x2b,
                           0xc0,0x5a,2,0,0,3,0,2,0,0,3,0,4,0x10};
static const Bytes hpps = {0x44,1,0xc1,0x73,0xd0,0x89};
static const Bytes hidr = {0x28,1,0xaf,0x78,0xf8,0x5e,0x75,0xff,0xfe,0x51,0xa9,0xc0};
static const Bytes hpred = {2,1,0xd0,9,0x7e,0x10,0xc6,0xf0,0xf5,0x7c};

static Bytes pack(std::initializer_list<Bytes> nals, bool mixed = false) {
  Bytes result;
  for (const auto &nal : nals) {
    if (!mixed || result.size() % 2) result.push_back(0);
    result.insert(result.end(), {0, 0, 1});
    result.insert(result.end(), nal.begin(), nal.end());
  }
  return result;
}

static uint32_t word(const Bytes &v, unsigned offset) {
  assert(offset + 4 <= v.size());
  uint32_t x;
  memcpy(&x, v.data() + offset, sizeof(x));
  return x;
}

struct Fixture {
  SampleWriter writer{};
  Bytes out = Bytes(65536, 0xaa), params = Bytes(0x180 + 32 * 0x220, 0xbb);
  Bytes header = Bytes(512, 0xcc), record = Bytes(0x5b38, 0xdd);

  bool write(bool hevc, const Bytes &b) {
    return writer.write(hevc, b.data(), static_cast<uint32_t>(b.size()), out.data(), out.size(),
                        params.data(), params.size(), header.data(), header.size(), record.data(), record.size());
  }

  void reject(bool hevc, const Bytes &b) {
    const auto old = *this;
    assert(!write(hevc, b));
    assert(out == old.out && params == old.params && header == old.header && record == old.record);
  }

  // Read back only what the receiver can see through its descriptors.
  Bytes read(Bytes &sets, unsigned *sliceCount = nullptr) const {
    const unsigned bits = word(params, 0x98);
    assert(bits && !(bits & 7) && bits / 8 <= header.size() && bits == word(record, 0x5528));
    sets.assign(header.begin(), header.begin() + bits / 8);
    assert(word(params, 0xf0) == 0);  // m_numCABACzeroWordToBeInserted must be 0
    assert(std::all_of(params.begin() + 0xf4, params.begin() + 0x100, [](uint8_t b) { return !b; }));
    unsigned bytes = 0, n = 0;
    for (; n <= 31; ++n) {
      const unsigned at = 0x180 + n * 0x220, size = word(params, at);
      assert(params.at(at + 0x20c) == 0);
      if (!size) break;
      assert(n < 31 && size > 4 && size <= out.size() - bytes);
      assert(!memcmp(out.data() + bytes, "\0\0\0\1", 4));
      bytes += size;
    }
    assert(n && n <= 31);
    if (sliceCount) *sliceCount = n;
    return Bytes(out.begin(), out.begin() + bytes);
  }
};

static void sessions() {
  const auto avc = pack({{9,16},sps,pps,{6,5,0x80},idr}, true);
  const auto hevc = pack({{0x46,1,16},hvps,hsps,hpps,hidr}, true);
  Fixture f;
  Bytes sets;
  f.reject(false, pack({idr}));
  f.reject(false, pack({sps,pps,pred}));
  f.reject(true, pack({hidr}));
  assert(f.write(false, avc));
  unsigned slices = 0;
  assert(f.read(sets, &slices) == pack({idr}) && sets == pack({sps,pps}));
  assert(word(f.record, 0x5b34) == 3 && word(f.params, 0xf0) == 0 && slices == 1);
  assert(f.out[4 + idr.size()] == 0xaa && f.header[sets.size()] == 0xcc);
  f.reject(true, pack({hpred}));
  f.reject(false, pack({sps,idr}));
  f.reject(false, pack({pps,idr}));
  f.reject(false, pack({sps,pps}));
  f.reject(false, pack({sps,pps,sps,pps,idr}));
  f.reject(false, pack({pred,pred}));
  f.reject(false, pack({pred, {9,16}}));
  f.reject(false, pack({pred, {}}));
  f.reject(false, pack({pred, {0x41}}));
  f.reject(false, pack({{0xc1,0x88,0x84}}));
  f.reject(false, pack({{0x41,0x9a}}));
  f.reject(false, pack({{0x41,0x94,0xff,0xff}}));  // unmatched PPS
  f.reject(false, pack({{0x42,1,2,3}}));  // unsupported partition
  auto big = sps;
  big.resize(512, 1);
  f.reject(false, pack({big,pps,idr}));
  auto mismatch = pps;
  mismatch[1] = 0xa0;
  f.reject(false, pack({sps,mismatch,idr}));
  f.header.assign(512, 0);
  assert(f.write(false, pack({pred}, true)));
  assert(f.read(sets) == pack({pred}) && sets == pack({sps,pps}) && word(f.record, 0x5b34) == 1);
  assert(f.write(true, hevc));
  assert(f.read(sets) == pack({hidr}) && sets == pack({hvps,hsps,hpps}) && word(f.record, 0x5b34) == 3);
  f.reject(false, pack({pred}));
  f.reject(true, pack({hsps,hpps,hidr}));
  f.reject(true, pack({hvps,hpps,hidr}));
  f.reject(true, pack({hvps,hsps,hidr}));
  f.reject(true, pack({hvps,{0x42,1,1,1},hpps,hidr}));
  f.reject(true, pack({{2,0,0xd0,9}}));
  f.reject(true, pack({{2,1}}));
  f.reject(true, pack({{2,1,0xd0}}));
  f.reject(true, pack({{2,1,0x50,9,1}}));  // missing first segment
  f.reject(true, pack({hpred,hpred}));
  assert(f.write(true, pack({hpred})));
  assert(f.read(sets) == pack({hpred}) && sets == pack({hvps,hsps,hpps}) && word(f.record, 0x5b34) == 1);
}

static void limits() {
  Fixture f;
  const auto avc = pack({sps,pps,idr}, true);
  f.reject(false, {});
  f.reject(false, {0,0,1});
  f.reject(false, {0,0,0,1,0});
  auto junk = avc;
  junk.insert(junk.begin(), 1);
  f.reject(false, junk);
  f.out.resize(4 + idr.size());
  f.header.resize(pack({sps,pps}).size());
  f.params.resize(0x180 + 2 * 0x220);
  for (Bytes *b : {&f.out, &f.header, &f.params, &f.record}) {
    b->pop_back();
    f.reject(false, avc);
    b->push_back(0);
    f.reject(false, pack({pred}));  // a rejected keyframe must not seed the cache
  }
  assert(!f.writer.write(false, avc.data(), UINT32_MAX, f.out.data(), f.out.size(), f.params.data(),
                         f.params.size(), f.header.data(), f.header.size(), f.record.data(), f.record.size()));
  for (uint64_t size : {uint64_t(0), UINT64_MAX}) {
    assert(!f.writer.write(false, avc.data(), avc.size(), f.out.data(), size, f.params.data(),
                           f.params.size(), f.header.data(), f.header.size(), f.record.data(), f.record.size()));
  }
  for (uint8_t *p : {static_cast<uint8_t *>(nullptr), f.params.data(), f.record.data() + 1}) {
    assert(!f.writer.write(false, avc.data(), avc.size(), p, f.out.size(), f.params.data(),
                           f.params.size(), f.header.data(), f.header.size(), f.record.data(), f.record.size()));
  }
  assert(f.write(false, avc));
  // Structural test of the maximum descriptor count, terminator, slot reuse
  // and failure on a final slice that does not fit.
  Fixture g;
  auto multi = pack({hvps,hsps,hpps,hidr});
  auto payload = pack({hidr});
  auto next = pack({{0x28,1,0x20,0x80}});
  for (unsigned i = 1; i < 31; ++i) {
    multi.insert(multi.end(), next.begin(), next.end());
    payload.insert(payload.end(), next.begin(), next.end());
  }
  g.out.resize(payload.size() - 1);
  g.reject(true, multi);
  g.out.push_back(0);
  assert(g.write(true, multi));
  Bytes sets;
  unsigned slices = 0;
  assert(g.read(sets, &slices) == payload && slices == 31 && word(g.params, 0xf0) == 0);
  multi.insert(multi.end(), next.begin(), next.end());
  g.out.resize(payload.size() + next.size());
  g.reject(true, multi);
  assert(g.write(true, pack({hpred})));
  assert(g.read(sets, &slices) == pack({hpred}) && slices == 1 && word(g.params, 0xf0) == 0);
}

int main(int argc, char **argv) {
  if (argc == 1) {
    sessions();
    limits();
    std::puts("AVE2 Annex B and 21H461 sample descriptors passed");
    return 0;
  }
  // Optional codec integration test. Supply 264|265 and complete packets in
  // decode order (split at ffprobe packet offsets). Pipe stdout to ffmpeg.
  assert(argc >= 3 && (!strcmp(argv[1], "264") || !strcmp(argv[1], "265")));
  Fixture f;
  f.out.resize(1u << 20);
  Bytes sets;
  for (int i = 2; i < argc; ++i) {
    std::ifstream file(argv[i], std::ios::binary);
    Bytes data{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    assert(f.write(!strcmp(argv[1], "265"), data));
    const auto out = f.read(sets);
    if (word(f.record, 0x5b34) == 3) assert(fwrite(sets.data(), 1, sets.size(), stdout) == sets.size());
    assert(fwrite(out.data(), 1, out.size(), stdout) == out.size());
  }
}
