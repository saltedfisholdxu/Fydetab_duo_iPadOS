// SPDX-License-Identifier: BSD-2-Clause-Patent
// 21H461 AVE2 layout reference: Ken-u, UniXNU-rk3588-common (BSD-2-Clause-Patent),
// scripts/data/Rk3588Venc/Rk3588VencAve2.cpp, encodeFrame().
#pragma once

#include <stdint.h>
#include <string.h>

namespace fydetab_ave2 {

// One serialized writer per encoder session. The caller checks hardware completion
// and supplies one immutable, complete MPP access unit. Annex B alone has no packet
// length or checksum with which to detect a truncated entropy-coded slice body.
struct SampleWriter {
 private:
  static constexpr uint32_t kMaxSlices = 31;  // reserve entry 32 for the terminator
  static constexpr uint32_t kEntry = 0x180, kStride = 0x220, kTrim = 0x20c;
  static constexpr uint32_t kMaxPacket = 4096u * 4096u * 3u / 2u;  // MPP NV12 buffer
  uint8_t cache_[512] = {};
  uint32_t cacheBytes_ = 0;
  bool hevc_ = false;
  struct Config {
    uint32_t vps, sps, pps, extraBits;
  } cached_ = {};

  struct Nal { uint32_t offset, size; };  // excluding the start code
  struct Range { const void *p; uint64_t n; };
  static bool separate(const Range *r, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
      const uintptr_t a = reinterpret_cast<uintptr_t>(r[i].p);
      if (!a || !r[i].n || r[i].n > UINTPTR_MAX - a) return false;
      for (unsigned j = 0; j < i; ++j) {
        const uintptr_t b = reinterpret_cast<uintptr_t>(r[j].p);
        if (a < b + r[j].n && b < a + r[i].n) return false;
      }
    }
    return true;
  }

  // Read just the syntax needed to link parameter sets and classify slices.
  // Skip emulation-prevention bytes without copying RBSPs onto the kernel stack.
  struct Bits {
    const uint8_t *p;
    uint32_t bytes;
    unsigned left = 0, zeros = 0;
    uint8_t current = 0;
    bool ok = true;

    uint32_t get(unsigned count) {
      uint32_t value = 0;
      while (count--) {
        if (!left) {
          if (zeros == 2 && bytes && *p == 3) {
            ++p;
            --bytes;
            zeros = 0;
            if (bytes && *p > 3) ok = false;
          }
          if (!bytes || !ok) { ok = false; return 0; }
          current = *p++;
          --bytes;
          zeros = current ? 0 : zeros + 1;
          left = 8;
        }
        value = (value << 1) | ((current >> --left) & 1u);
      }
      return value;
    }
    uint32_t ue() {
      unsigned leading = 0;
      while (!get(1)) {
        if (!ok || ++leading > 31) { ok = false; return 0; }
      }
      return ((1u << leading) - 1u) + get(leading);
    }
  };

  // MPP emits one ordered set of headers on random access pictures.
  static bool parameter(bool hevc, unsigned index, Bits b, Config &cfg) {
    if (index == 0) {  // HEVC VPS
      cfg.vps = b.get(4);
      b.get(12);
      if (b.get(16) != 0xffff) return false;
      b.get(96);  // general profile_tier_level
    } else if (index == 1) {  // SPS
      if (hevc) {
        if (b.get(4) != cfg.vps) return false;
        const unsigned layers = b.get(3);
        if (layers > 6) return false;
        b.get(1);
        b.get(96);  // general profile_tier_level
        if (layers) {
          const unsigned flags = b.get(16);
          for (unsigned i = 0; i < layers; ++i) {
            if (flags & (0x8000u >> (2 * i))) b.get(88);
            if (flags & (0x4000u >> (2 * i))) b.get(8);
          }
        }
      } else {
        b.get(24);  // profile, constraints, level
      }
      cfg.sps = b.ue();
      if (cfg.sps > (hevc ? 15u : 31u)) return false;
      b.ue();
      b.ue();
      b.ue();
    } else {  // PPS
      cfg.pps = b.ue();
      if (cfg.pps > (hevc ? 63u : 255u) || b.ue() != cfg.sps) return false;
      b.get(2);
      cfg.extraBits = hevc ? b.get(3) : 0;
      b.get(2);
    }
    return b.ok && b.bytes + b.left != 0;
  }

  static bool slice(bool hevc, unsigned type, Bits b, const Config &cfg, unsigned count,
                    uint32_t &lastMb, uint32_t &frame) {
    const bool sync = hevc ? type >= 16 : type == 5;
    uint32_t kind;
    if (hevc) {
      const bool first = b.get(1) != 0;
      if (first != (count == 0)) return false;
      if (sync) b.get(1);
      if (b.ue() != cfg.pps) return false;
      // Subsequent segments may be dependent and lack a slice_type field.
      if (!first) return b.ok && b.bytes && sync == (frame == 3);
      b.get(cfg.extraBits);
      kind = b.ue();
      if (kind > 2) return false;
      kind = kind == 2 ? 0 : (kind == 1 ? 1 : 2);  // I, P, B
    } else {
      const uint32_t mb = b.ue();
      if (count ? mb <= lastMb : mb != 0) return false;
      lastMb = mb;
      kind = b.ue();
      if (kind > 9 || b.ue() != cfg.pps) return false;
      kind %= 5;
      kind = kind == 1 ? 2 : (kind == 0 || kind == 3 ? 1 : 0);
    }
    if (!b.ok || !b.bytes || (sync && kind != 0)) return false;
    const uint32_t sample = sync ? 3 : kind;
    if (count && frame != sample) return false;
    frame = sample;
    return true;
  }

  static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }
  static void copyNal(uint8_t *dst, const uint8_t *annex, Nal nal) {
    dst[0] = dst[1] = dst[2] = 0;
    dst[3] = 1;
    memcpy(dst + 4, annex + nal.offset, nal.size);
  }

 public:
  // Failure leaves all four surfaces and the previous parameter cache intact.
  bool write(bool hevc, const uint8_t *annex, uint32_t n, uint8_t *out, uint64_t outSize,
             uint8_t *params, uint64_t paramSize, uint8_t *header, uint64_t headerSize,
             uint8_t *record, uint64_t recordSize) {
    const Range ranges[] = {{annex, n}, {out, outSize}, {params, paramSize}, {header, headerSize},
                            {record, recordSize}, {this, sizeof(*this)}};
    if (n > kMaxPacket || recordSize < 0x5b38 || !separate(ranges, 6)) return false;

    Nal sets[3], slices[kMaxSlices];
    uint32_t setCount = 0, setBytes = 0, count = 0, written = 0, frame = 0, lastMb = 0;
    const unsigned required = hevc ? 3 : 2, prefix = hevc ? 2 : 1;
    Config cfg = cached_;
    uint32_t pos = 0;
    while (pos < n && !annex[pos]) ++pos;
    if (pos < 2 || pos == n || annex[pos++] != 1) return false;
    for (;;) {
      const uint32_t start = pos;
      unsigned zeros = 0;
      while (pos < n && !(annex[pos] == 1 && zeros >= 2)) {
        zeros = annex[pos++] == 0 ? zeros + 1 : 0;
      }
      const Nal nal{start, pos - start - zeros};
      if (nal.size <= prefix) return false;
      const uint8_t *p = annex + start;
      if (p[0] & 0x80) return false;
      if (hevc && ((p[0] & 1) || (p[1] & 0xf8) || !(p[1] & 7))) return false;
      const unsigned type = hevc ? (p[0] >> 1) : (p[0] & 31);
      const bool isSet = hevc ? (type >= 32 && type <= 34) : (type == 7 || type == 8);
      const bool isVcl = hevc ? (type <= 9 || (type >= 16 && type <= 21)) : (type == 1 || type == 5);
      Bits b{p + prefix, nal.size - prefix};
      if (isSet) {
        if (count || setCount >= required || type != (hevc ? 32 : 7) + setCount ||
            nal.size + 4 > sizeof(cache_) - setBytes ||
            !parameter(hevc, setCount + 3 - required, b, cfg)) return false;
        sets[setCount++] = nal;
        setBytes += nal.size + 4;
      } else if (isVcl) {
        if ((setCount ? setCount != required : !cacheBytes_ || hevc != hevc_) ||
            count == kMaxSlices || nal.size + 4 > outSize - written ||
            !slice(hevc, type, b, cfg, count, lastMb, frame)) return false;
        slices[count++] = nal;
        written += nal.size + 4;
      } else {
        // Ignore AUD, SEI, filler and end markers. Never drop an unsupported VCL.
        if (hevc ? type < 35 || type > 40 : type != 6 && (type < 9 || type > 12)) return false;
        if (count && type == (hevc ? 35u : 9u)) return false;
      }
      if (pos == n) break;
      ++pos;  // skip the 01 of the next start code, including a dangling one
    }
    if (!count || (setCount && frame != 3) || headerSize < (setCount ? setBytes : cacheBytes_) ||
        paramSize < kEntry + (count + 1) * kStride) return false;

    if (setCount) {
      cacheBytes_ = 0;
      for (unsigned i = 0; i < setCount; ++i) {
        copyNal(cache_ + cacheBytes_, annex, sets[i]);
        cacheBytes_ += sets[i].size + 4;
      }
      cached_ = cfg;
      hevc_ = hevc;
    }
    memcpy(header, cache_, cacheBytes_);
    put32(params + 0x98, cacheBytes_ * 8);
    put32(record + 0x5528, cacheBytes_ * 8);
    put32(record + 0x5b34, frame);
    memset(params + 0xf4, 0, 12);  // no filler
    uint32_t offset = 0;
    for (unsigned i = 0; i <= count; ++i) {
      uint8_t *entry = params + kEntry + i * kStride;
      const uint32_t bytes = i == count ? 0 : slices[i].size + 4;
      put32(entry, bytes);
      entry[kTrim] = 0;  // the receiver subtracts this byte from the slice length
      if (bytes) copyNal(out + offset, annex, slices[i]);
      offset += bytes;
    }
    // 21H461 H264H9 CollectSlicesSizes reads params+0xf0 as m_numCABACzeroWordToBeInserted
    // (appending 3*val bytes of 00 00 03 to the final slice); slice count is terminated by 0.
    put32(params + 0xf0, 0);
    return true;
  }
};

}  // namespace fydetab_ave2
