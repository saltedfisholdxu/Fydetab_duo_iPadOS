// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include <string.h>
#include "Evb10AudioAbi.h"

// RK3588S PDM1. See linux-fydetabduo d3afa2e:
// rk3588s-fydetab_duo.dts, rk3588-base-pinctrl.dtsi, clk-rk3588.c,
// pinctrl-rockchip.c and sound/soc/rockchip/rockchip_pdm.{c,h}.
namespace FydetabPdm {

constexpr uint64_t kBase = 0xfe4c0000, kPullBase = 0xfd5f9000;
constexpr uint32_t kSel36 = 0x390, kClockMask = 0x1fc, kGates9 = 0x824, kGates = 0xc0;
constexpr uint32_t kReset9 = 0xa24;  // SOFTRST_CON9 uses the same bits as CLKGATE_CON9
constexpr uint32_t kMux1B = 0x28, kMuxMask = 0xff00, kMuxValue = 0x2200;
constexpr uint32_t kPull1B = 0x114, kPullMask = 0xf0;
inline bool pinsAvailable(uint32_t mux) {
  return !(mux & (kMuxMask & ~kMuxValue));  // both functions must be GPIO (0) or PDM1 (2)
}
// Use the already-running GPLL, without retuning AUPLL or changing I2S0.
constexpr uint64_t kGpll = 1188000000;
constexpr uint32_t kDiv = 4, kNum = 128, kDen = 12375;
static_assert(kGpll / kDiv <= 300000000 && kDen / kNum >= 40, "RK3588 PDM clock limits");
static_assert(kGpll * kNum == uint64_t(EVB10_AUDIO_RATE) * 64 * kDiv * kDen, "3.072 MHz, 64fs");
static_assert(EVB10_AUDIO_RATE == 48000 && EVB10_AUDIO_IN_CHANNELS == 1, "fixed input format");

enum : uint32_t {
  kSys = 0x00, kControl = 0x04, kFraction = 0x08, kClock = 0x0c, kHighPass = 0x10,
  kFifo = 0x14, kDma = 0x18, kIrq = 0x1c, kIrqClear = 0x20, kStatus = 0x24, kData = 0x30,
  kDepth = 128, kOverflow = 1u << 1,
  kClear = 1, kReceive = 4, kClockOn = 1 << 5,
  kStereo16 = (1u << 31) | (1u << 27) | (3u << 5) | 15u,  // LJ, path 0, 48 kHz, S16
  kClockConfig = (3u << 8) | (2u << 10) | (1u << 12) | 1u,  // SDI 3/2/1/0, CIC ratio 1
};

// RK3588 TRM Part 1, ch. 39, pp. 2276, 2280, 2283-2284. With HWT=0
// each FIFO entry is a packed pair (left low, right high).
inline int16_t mono(uint32_t pair) {
  const int32_t left = static_cast<int16_t>(pair);
  const int32_t right = static_cast<int16_t>(pair >> 16);
  return static_cast<int16_t>((left + right) / 2);
}

// Diagnostic input gain. Linear to half scale, then a continuous soft knee
// with unit slope at the join. Even INT16_MIN stays within the S16 range.
constexpr int32_t kLinearLimit = 1024;
inline int16_t boost16(int16_t sample) {
  constexpr int32_t knee = kLinearLimit * 16;
  const int32_t scaled = static_cast<int32_t>(sample) * 16;
  const int32_t magnitude = scaled < 0 ? -scaled : scaled;
  if (magnitude <= knee) return static_cast<int16_t>(scaled);
  const int32_t value = 2 * knee - (knee * knee + magnitude - 1) / magnitude;
  return static_cast<int16_t>(scaled < 0 ? -value : value);
}

// Suppress the PDM CIC filter power-on DC transient (~200 ms) and fade in
// linearly over ~20 ms so voice recordings start cleanly without a pop.
constexpr uint32_t kDefaultSettleMuteFrames = EVB10_AUDIO_RATE / 5;   // 200 ms (9600 frames)
constexpr uint32_t kDefaultSettleRampFrames = EVB10_AUDIO_RATE / 50;  //  20 ms  (960 frames)
inline int16_t applySettle(int16_t sample, uint32_t frameIdx, uint32_t muteFrames, uint32_t rampFrames) {
  if (frameIdx < muteFrames) return 0;
  const uint32_t rampIdx = frameIdx - muteFrames;
  if (rampFrames && rampIdx < rampFrames) {
    return static_cast<int16_t>((static_cast<int32_t>(sample) * static_cast<int32_t>(rampIdx + 1)) /
                                static_cast<int32_t>(rampFrames));
  }
  return sample;
}

// Count only observed, distinct ReadInput updates. Several callbacks may
// coalesce between polls, and StartInput alone never qualifies as a read.
inline uint64_t requestedRead(uint32_t want, uint64_t readAt, uint64_t now, uint64_t timeout) {
  return (want & Evb10AudioInputRunning) && evb10AudioReadTimeRecent(readAt, now, timeout) ? readAt : 0;
}

inline Evb10PdmStats *publishStats(void *page, uint64_t bytes, bool enabled) {
  if (!enabled || !page || bytes < 4096) return nullptr;
  auto *stats = reinterpret_cast<Evb10PdmStats *>(static_cast<uint8_t *>(page) + EVB10_PDM_STATS_OFFSET);
  __atomic_store_n(&stats->cap, EVB10_PDM_STATS_CAP, __ATOMIC_RELEASE);
  return stats;
}

struct PluginTotals {
  uint64_t before = 0, hit = 0, after = 0, invalid = 0, nonzero = 0;

  bool update(const Evb10PdmStats *stats, bool heartbeat = false) {
    if (!stats || __atomic_load_n(&stats->ready, __ATOMIC_ACQUIRE) != EVB10_PDM_STATS_READY) return false;
    // Independent counters can settle on different ticks, including after StopInput.
    const PluginTotals current{
      __atomic_load_n(&stats->before, __ATOMIC_RELAXED),
      __atomic_load_n(&stats->hit, __ATOMIC_RELAXED),
      __atomic_load_n(&stats->after, __ATOMIC_RELAXED),
      __atomic_load_n(&stats->invalid, __ATOMIC_RELAXED),
      __atomic_load_n(&stats->nonzero, __ATOMIC_RELAXED)
    };
    if (!heartbeat && before == current.before && hit == current.hit && after == current.after &&
        invalid == current.invalid && nonzero == current.nonzero) return false;
    *this = current;
    return true;
  }
};

struct Counters {
  uint64_t readsSeen = 0, starts = 0, stops = 0, frames = 0, failures = 0;
};

// Per reporting interval within one successful start. Bit 0 left,
// bit 1 right, bit 2 mono. Only compare within a drain so no sample
// survives in diagnostic state. Zero comparisons means change is unknown.
struct Activity {
  uint64_t frames = 0, comparisons = 0;
  uint64_t session = 0;
  uint64_t changes[3] = {}, delta[3] = {};
  unsigned nonzero = 0;
  bool tail = false;

  // Energy in left, right, original mono and ring mono. Only report
  // aggregates. Short blocks do not span a discontinuity or report.
  static constexpr unsigned kBlock = 128;
  uint64_t energy[4] = {}, rawBlock = 0, outBlock = 0;
  uint64_t blocks = 0, rawAbove = 0, outAbove = 0, limited = 0;
  unsigned partial = 0;

  void resetBlock() {
    rawBlock = outBlock = 0;
    partial = 0;
  }

  static uint64_t square(int32_t sample) {
    return static_cast<uint64_t>(sample * sample);
  }

  void noteLevel(uint32_t pair, int16_t raw, int16_t out, bool boosted) {
    ++frames;
    energy[0] += square(static_cast<int16_t>(pair));
    energy[1] += square(static_cast<int16_t>(pair >> 16));
    energy[2] += square(raw);
    energy[3] += square(out);
    limited += boosted && (raw > kLinearLimit || raw < -kLinearLimit);
    rawBlock += square(raw);
    outBlock += square(out);
    if (++partial == kBlock) {
      // A normalized block RMS of 0.005 is the two-decimal display boundary.
      constexpr uint64_t threshold = (uint64_t(kBlock) * 32768 * 32768 + 39999) / 40000;
      ++blocks;
      rawAbove += rawBlock >= threshold;
      outAbove += outBlock >= threshold;
      resetBlock();
    }
  }

  // Integer square root at report time, outside the engine lock.
  unsigned rms(unsigned channel) const {
    if (!frames) return 0;
    const uint64_t mean = energy[channel] / frames;
    unsigned root = 0;
    for (unsigned bit = 1u << 15; bit; bit >>= 1) {
      const unsigned trial = root | bit;
      if (uint64_t(trial) * trial <= mean) root = trial;
    }
    return root;
  }

  void compare(unsigned channel, int16_t a, int16_t b) {
    const int32_t diff = static_cast<int32_t>(a) - b;
    changes[channel] += diff != 0;
    delta[channel] += static_cast<unsigned>(diff < 0 ? -diff : diff);
  }

  // Mean absolute adjacent difference in S16 LSBs. Only bin at report time.
  unsigned bin(unsigned channel) const {
    const uint64_t sum = delta[channel];
    if (!comparisons || !sum) return 0;
    if (sum < comparisons) return 1;
    if (sum < comparisons * 8) return 2;
    if (sum < comparisons * 64) return 3;
    return sum < comparisons * 512 ? 4 : 5;
  }

  static unsigned mask(uint32_t pair, bool mixed) {
    return ((pair & 0xffffu) ? 1u : 0u) | ((pair >> 16) ? 2u : 0u) | (mixed ? 4u : 0u);
  }
};

struct Capture {
  Activity activity;
  static constexpr unsigned kTails = 4;
  Activity tails[kTails];
  unsigned head = 0, queued = 0, dropped = 0;

  // Caller holds the engine lock. Preserve short sessions between reports.
  bool take(Activity &out) {
    if (queued) {
      out = tails[head];
      head = (head + 1) % kTails;
      --queued;
      return true;
    }
    if (!activity.frames) return false;
    out = activity;
    activity = {};
    activity.session = out.session;
    return true;
  }
  bool active = false, failed = false, gain16 = false;
  uint32_t settleMuteFrames = 0, settleRampFrames = 0, sessionFrames = 0;
  uint64_t next = 0, lastProgress = 0, lastRead = 0;
  Counters totals;  // Boot totals, independent of playback and ring resets.

  // The clear bit is self-clearing. Never poll indefinitely on the shared
  // playback worker. A failed clear prevents reuse of a stale FIFO.
  template <class Io> static bool clear(Io &io) {
    io.write(kSys, kClear);
    for (unsigned i = 0; i < 64; ++i) {
      if (!(io.read(kSys) & kClear)) return true;
      io.delay();
    }
    return false;
  }

  template <class Io> static void off(Io &io) {
    io.write(kSys, 0);
    clear(io);
    io.write(kClock, kClockConfig);
    // Do not restore an ungated MCLK if the receiver failed to shut down.
    const bool stopped = !(io.read(kSys) & kReceive) && !(io.read(kClock) & kClockOn);
    io.disable(stopped);
  }

  template <class Io> static bool start(Io &io) {
    if (!io.enable()) return false;
    io.write(kSys, 0);
    io.write(kDma, 0);  // PIO only, no DMA request or descriptor
    io.write(kIrq, 0);
    io.write(kIrqClear, kOverflow);
    io.write(kClock, kClockConfig);
    io.write(kFraction, (kNum << 16) | kDen);
    io.write(kControl, kStereo16);
    io.write(kHighPass, 0x0d);  // 60 Hz, both microphones
    io.write(kClock, kClockConfig | kClockOn);
    if (!clear(io) || !io.connect()) {
      off(io);
      return false;
    }
    io.write(kSys, kReceive);
    return true;
  }

  void begin(Evb10AudioControl *c, uint64_t frame) {
    activity.resetBlock();
    next = frame;
    __atomic_store_n(&c->in_written, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&c->in_valid_from, frame, __ATOMIC_RELEASE);
    c->in_frames = frame;
  }

  template <class Io> void stop(Io &io, Evb10AudioControl *c, int16_t *ring) {
    failed = false;
    if (!active) return;
    off(io);
    active = false;
    ++totals.stops;
    if (activity.frames) {
      if (queued == kTails) {
        head = (head + 1) % kTails;
        --queued;
        ++dropped;
      }
      activity.tail = true;
      tails[(head + queued) % kTails] = activity;
      ++queued;
      activity = {};
    }
    begin(c, 0);
    memset(ring, 0, EVB10_AUDIO_RING_FRAMES * sizeof(*ring));
  }

  template <class Io> unsigned drain(Io &io, Evb10AudioControl *c, int16_t *ring, uint64_t wire) {
    // Snapshot once, excluding the adjacent interrupt threshold. Reject
    // impossible levels and a stuck FIFO instead of polling or reading empty.
    const uint32_t count = io.read(kFifo) & 0xff;
    const bool overflow = count == kDepth || (io.read(kStatus) & kOverflow);
    const bool stalled = wire > lastProgress && wire - lastProgress >= EVB10_AUDIO_RATE / 10;
    if (count > kDepth || (stalled && (!count || overflow))) {
      stop(io, c, ring);
      failed = true;
      return 0;
    }
    // A full FIFO can lose data even when the interrupt is masked. Flush
    // instead of presenting old words at the current CoreAudio timestamp.
    if (overflow) {
      c->in_late = c->in_late + 1;
      io.write(kSys, 0);
      io.write(kIrqClear, kOverflow);
      if (!clear(io)) {
        stop(io, c, ring);
        failed = true;
        return 0;
      }
      begin(c, wire);
      io.write(kSys, kReceive);
      return 0;
    }
    if (!count) return 0;
    lastProgress = wire;
    const uint64_t first = wire > count ? wire - count : 0;
    if (first > next && first - next > kDepth) {
      c->in_late = c->in_late + 1;
      begin(c, first);
    }
    uint32_t previous = 0;
    int16_t previousMono = 0;
    activity.comparisons += count - 1;
    for (unsigned i = 0; i < count; ++i) {
      const uint32_t pair = io.read(kData);
      const int16_t mixed = mono(pair);
      const bool settling = sessionFrames < settleMuteFrames;
      const int16_t boosted = gain16 ? boost16(mixed) : mixed;
      const int16_t delivered = applySettle(boosted, sessionFrames, settleMuteFrames, settleRampFrames);
      if (sessionFrames < 0xffffffffu) ++sessionFrames;
      ring[next % EVB10_AUDIO_RING_FRAMES] = delivered;
      activity.noteLevel(pair, mixed, delivered, gain16 && !settling);
      activity.nonzero |= Activity::mask(pair, mixed != 0);
      if (i) {
        activity.compare(0, static_cast<int16_t>(pair), static_cast<int16_t>(previous));
        activity.compare(1, static_cast<int16_t>(pair >> 16), static_cast<int16_t>(previous >> 16));
        activity.compare(2, mixed, previousMono);
      }
      previous = pair;
      previousMono = mixed;
      ++next;
    }
    c->in_frames = next;
    __atomic_store_n(&c->in_written, next, __ATOMIC_RELEASE);
    return count;
  }

  // StopInput calls stop() synchronously. Demand can also end without a
  // StopInput when the last reader disappears but playback continues.
  template <class Io> unsigned poll(Io &io, Evb10AudioControl *c, int16_t *ring, uint64_t readAt, uint64_t wire) {
    if (!readAt) {
      stop(io, c, ring);
      return 0;
    }
    if (readAt > lastRead) {
      ++totals.readsSeen;
      lastRead = readAt;
    }
    if (failed) return 0;
    unsigned frames = 0;
    if (!active) {
      active = start(io);
      lastProgress = wire;
      if (active) {
        activity = {};
        activity.session = ++totals.starts;
        sessionFrames = 0;
        begin(c, wire);
      } else failed = true;
    } else {
      frames = drain(io, c, ring, wire);
      totals.frames += frames;
    }
    if (failed) ++totals.failures;
    return frames;
  }
};

}  // namespace FydetabPdm
