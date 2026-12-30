// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined test-pdm-host.cpp -o /tmp/test-pdm && /tmp/test-pdm
#include "../FydetabPdm.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace FydetabPdm;

struct FakeIo {
  bool enabled = false, connected = false, stuck = false, badMux = false, noClock = false;
  bool stuckClock = false, restoredGates = false;
  unsigned enables = 0, waits = 0, reads = 0, count = 0;
  uint32_t regs[32] = {}, fifo[128] = {};
  bool enable() {
    assert(!enabled);
    ++enables;
    enabled = !noClock;
    return enabled;
  }
  bool connect() {
    assert(enabled && !connected && !regs[kSys/4]);
    connected = !badMux;
    return connected;
  }
  void disable(bool restoreGates) {
    assert(enabled && !(regs[kSys/4] & kReceive));
    assert(restoreGates == !(regs[kClock/4] & kClockOn));
    restoredGates = restoreGates;
    connected = enabled = false;
  }
  uint32_t read(uint32_t off) {
    assert(enabled && off % 4 == 0 && off < sizeof(regs));
    if (off == kData) {
      assert(connected && count && regs[kSys/4] == kReceive);
      --count;
      return fifo[reads++];
    }
    if (off == kFifo) return (0x33 << 8) | count;
    return regs[off/4];
  }
  void write(uint32_t off, uint32_t val) {
    assert(enabled && off % 4 == 0 && off < sizeof(regs));
    assert(off != kData && off != kFifo);
    if (off == kDma || off == kIrq) assert(val == 0);
    if (off == kIrqClear) regs[kStatus/4] &= ~val;
    if (off == kClock && stuckClock) val |= kClockOn;
    if (off == kSys && val == kReceive) assert(connected && (regs[kClock/4] & kClockOn));
    if (off == kSys && val == kClear && !stuck) {
      count = 0;
      val = 0;
    }
    regs[off/4] = val;
  }
  void delay() { ++waits; }
};

static int16_t ring[EVB10_AUDIO_RING_FRAMES];

static void session() {
  FakeIo io;
  Capture capture;
  Evb10AudioControl c{};
  c.pdm_enabled = 1;
  const uint64_t start = EVB10_AUDIO_RING_FRAMES - 1;
  // Playback, armed input, silence, future timestamps and expired reads
  // must not cause even a clock or pin write.
  auto tick = [&](uint32_t want, uint64_t timestamp, uint64_t now, uint64_t frame) {
    c.input_read_host = timestamp;
    const uint64_t demand = requestedRead(want, c.input_read_host, now, 100);
    return capture.poll(io, &c, ring, demand, frame);
  };
  tick(Evb10AudioOutputRunning, 200, 200, start);
  tick(Evb10AudioInputRunning, 0, 200, start);
  tick(Evb10AudioInputRunning, EVB10_AUDIO_READ_DISABLED, 200, start);
  tick(Evb10AudioInputRunning, EVB10_AUDIO_READ_PENDING | 20, 200, start);
  tick(Evb10AudioInputRunning, 201, 200, start);
  tick(Evb10AudioInputRunning, 100, 200, start);
  assert(!io.enables && !io.connected);
  assert(!capture.totals.readsSeen && !capture.totals.starts && !capture.totals.stops);
  io.count = 7;  // stale hardware FIFO
  tick(Evb10AudioInputRunning, 101, 200, start);
  assert(capture.active && io.connected && !io.count);
  for (unsigned i = 0; i < 10; ++i) tick(Evb10AudioInputRunning, 101, 200, start);
  assert(capture.totals.readsSeen == 1 && capture.totals.starts == 1 && !capture.totals.frames);
  assert(io.regs[0x04/4] == 0x8800006f && io.regs[0x08/4] == ((128u << 16) | 12375));
  assert(io.regs[0x0c/4] == 0x1b21 && io.regs[0x10/4] == 0x0d);
  assert(c.in_valid_from == start && !c.in_written);
  io.fifo[0] = 0x80008000;
  io.fifo[1] = 0x7fff7fff;
  io.fifo[2] = 0x0004fffa;
  io.count = 3;
  assert(tick(Evb10AudioInputRunning, 201, 201, start + 3) == 3);
  assert(ring[start] == -32768 && ring[0] == 32767 && ring[1] == -1);
  assert(c.in_written == start + 3 && c.in_frames == start + 3 && io.reads == 3);
  assert(capture.totals.readsSeen == 2 && capture.totals.frames == 3);
  tick(Evb10AudioInputRunning, 201, 301, start + 4);
  assert(!capture.active && !io.enabled && !c.in_written && !c.in_valid_from);
  assert(capture.totals.stops == 1 && capture.totals.frames == 3);
  for (int16_t v : ring) assert(v == 0);
  tick(Evb10AudioInputRunning, 302, 302, start + 500);
  assert(io.enables == 2 && c.in_valid_from == start + 500);
  tick(Evb10AudioInputRunning, EVB10_AUDIO_READ_DISABLED, 303, start + 501);
  assert(!io.enabled && !c.in_written);
  capture.stop(io, &c, ring);
  assert(capture.totals.readsSeen == 3 && capture.totals.starts == 2 && capture.totals.stops == 2);
  assert(capture.totals.frames == 3 && !capture.totals.failures);
}

static void startupErrors() {
  for (int fault = 0; fault < 3; ++fault) {
    FakeIo io;
    io.noClock = fault == 0;
    io.badMux = fault == 1;
    io.stuck = fault == 2;
    Capture capture;
    Evb10AudioControl c{};
    for (int i = 0; i < 100; ++i) capture.poll(io, &c, ring, 1 + i / 10, i);
    assert(io.enables == 1 && !io.enabled && !io.connected && io.waits <= 128);
    assert(!c.in_written && capture.failed && !capture.active);
    assert(capture.totals.readsSeen == 10 && capture.totals.failures == 1);
    assert(!capture.totals.starts && !capture.totals.stops && !capture.totals.frames);
    capture.stop(io, &c, ring);
    io.noClock = io.badMux = io.stuck = false;
    capture.poll(io, &c, ring, 11, 100);
    assert(capture.active && io.connected && !capture.failed);
    capture.stop(io, &c, ring);
    assert(capture.totals.starts == 1 && capture.totals.stops == 1 && capture.totals.failures == 1);
  }
}

static void gapsAndOverflows() {
  FakeIo io;
  Capture capture;
  Evb10AudioControl c{};
  capture.poll(io, &c, ring, 1000, 1000);
  io.count = 1;
  io.fifo[0] = 0x00070003;
  assert(capture.poll(io, &c, ring, 1000, 1001) == 1);
  assert(c.in_valid_from == 1000 && c.in_written == 1001 && ring[1000] == 5);
  // Discard an untrustworthy full FIFO even if masked status reads as 0.
  io.count = 128;
  assert(!capture.poll(io, &c, ring, 1200, 1200));
  assert(c.in_valid_from == 1200 && !c.in_written && c.in_late == 1);
  assert(!io.count && io.reads == 1 && io.connected);
  io.count = 7;
  io.regs[kStatus/4] = kOverflow;
  assert(!capture.poll(io, &c, ring, 1200, 1207));
  assert(!io.count && !io.regs[kStatus/4] && io.reads == 1 && c.in_late == 2);
  io.count = 2;
  io.fifo[1] = 0xfffefffe;
  io.fifo[2] = 0x00640032;
  assert(capture.poll(io, &c, ring, 2500, 2500) == 2);
  assert(c.in_valid_from == 2498 && c.in_written == 2500 && c.in_late == 3);
  assert(ring[2498] == -2 && ring[2499] == 75);
  // No new samples for 100 ms: stop and clear, even with a live reader.
  assert(capture.totals.starts == 1 && !capture.totals.stops && capture.totals.frames == 3);
  capture.poll(io, &c, ring, 7300, 7300);
  assert(capture.failed && !io.enabled && !c.in_written && !c.in_valid_from);
  assert(capture.totals.stops == 1 && capture.totals.failures == 1 && capture.totals.frames == 3);
  for (int16_t v : ring) assert(!v);
  capture.stop(io, &c, ring);
  capture.poll(io, &c, ring, 7400, 7400);
  io.count = 255;
  capture.poll(io, &c, ring, 7400, 7401);
  assert(capture.failed && !io.enabled && io.reads == 3);
  capture.stop(io, &c, ring);
  capture.poll(io, &c, ring, 7500, 7500);
  io.stuck = true;
  io.count = 128;
  capture.poll(io, &c, ring, 7500, 7630);
  assert(capture.failed && !io.enabled && io.waits == 128);
  // The overflow recovery path must not reset the no-progress watchdog.
  capture.stop(io, &c, ring);
  io.stuck = false;
  capture.poll(io, &c, ring, 8000, 8000);
  for (uint64_t wire = 8100; wire <= 12800; wire += 100) {
    io.count = 128;
    capture.poll(io, &c, ring, wire, wire);
  }
  assert(capture.failed && !io.enabled && io.restoredGates);
  capture.stop(io, &c, ring);
  capture.poll(io, &c, ring, 13000, 13000);
  io.stuckClock = true;
  capture.stop(io, &c, ring);
  assert(!io.enabled && !io.restoredGates);
  assert(capture.totals.starts == 5 && capture.totals.stops == 5 && capture.totals.failures == 4);
  assert(capture.totals.frames == 3);
}

static void activity() {
  FakeIo io;
  Capture capture;
  Evb10AudioControl c{};
  auto check = [&](uint32_t a, uint32_t b, unsigned nz, unsigned changed) {
    assert(!capture.poll(io, &c, ring, 1, 100));
    io.fifo[io.reads] = a;
    io.fifo[io.reads + 1] = b;
    io.count = 2;
    assert(capture.poll(io, &c, ring, 2, 102) == 2);
    assert(ring[100] == mono(a) && ring[101] == mono(b));
    capture.poll(io, &c, ring, 0, 103);
    Activity stats{};
    assert(capture.take(stats) && stats.tail);
    assert(stats.frames == 2 && stats.comparisons == 1);
    assert(stats.nonzero == nz);
    for (unsigned i = 0; i < 3; ++i) assert(stats.changes[i] == ((changed >> i) & 1u));
  };
  // Bit 0 left, bit 1 right, bit 2 mono. Restart must discard prior flags.
  check(0, 0, 0, 0);
  check(0x00020002, 0x00020002, 7, 0);
  check(2, 4, 5, 5);
  check(0x00020000, 0x00040000, 6, 6);
  check(0xfffe0002, 0x0002fffe, 3, 3);
  check(0x80008000, 0x7fff7fff, 7, 7);
  check(0, 0, 0, 0);

  assert(!capture.poll(io, &c, ring, 3, 200));
  io.fifo[io.reads] = 2;
  io.count = 1;
  assert(capture.poll(io, &c, ring, 4, 201) == 1);
  assert(!capture.activity.comparisons && !capture.activity.changes[0]);
  io.fifo[io.reads] = 0;
  io.fifo[io.reads + 1] = 0x00020000;
  io.count = 2;
  assert(capture.poll(io, &c, ring, 5, 203) == 2);
  assert(capture.activity.frames == 3 && capture.activity.comparisons == 1);
  assert(capture.activity.nonzero == 7 && !capture.activity.changes[0] && capture.activity.changes[1] == 1 && capture.activity.changes[2] == 1);
  capture.poll(io, &c, ring, 0, 204);
}

static void intervals() {
  FakeIo io;
  Capture capture;
  Evb10AudioControl c{};
  uint64_t wire = 0;
  auto start = [&] { assert(!capture.poll(io, &c, ring, 1, wire)); };
  auto batch = [&](uint32_t a, uint32_t b) {
    for (unsigned i = 0; i < 4; ++i) io.fifo[io.reads + i] = i % 2 ? b : a;
    io.count = 4;
    wire += 4;
    assert(capture.poll(io, &c, ring, 2, wire) == 4);
  };
  Activity s{};
  start();
  batch(0, 0x7fff7fff);
  assert(capture.take(s) && !s.tail && s.session == 1 && s.bin(2) == 5);
  batch(0, 0);
  assert(capture.take(s) && !s.nonzero && !s.changes[2] && !s.bin(2));
  batch(0x40004000, 0x40004000);
  assert(capture.take(s) && s.nonzero == 7 && !s.bin(0) && !s.changes[0]);
  batch(0, 0x00010001);
  batch(0, 0);
  assert(capture.take(s) && s.frames == 8 && s.comparisons == 6 && s.bin(2) == 1);
  batch(0, 0x00010001);
  assert(capture.take(s) && s.changes[1] == 3 && s.bin(1) == 2);
  batch(0, 0x00400008);
  capture.stop(io, &c, ring);
  start();
  batch(0x80007fff, 0x7fff8000);
  assert(capture.take(s) && s.tail && s.session == 1 && s.frames == 4);
  assert(s.bin(0) == 3 && s.bin(1) == 4 && s.bin(2) == 3);
  assert(capture.take(s) && !s.tail && s.session == 2 && s.bin(0) == 5 && !s.bin(2));
  assert(!capture.take(s));
  capture.stop(io, &c, ring);
  for (unsigned i = 0; i < 5; ++i) {
    start();
    batch(0, 0x02000200);
    capture.stop(io, &c, ring);
  }
  assert(capture.dropped == 1);
  for (unsigned i = 4; i <= 7; ++i)
    assert(capture.take(s) && s.session == i && s.tail && s.bin(2) == 5);
  assert(!capture.take(s));
}

static void inputLevel() {
  // Raw mode is the original bit-exact mono average. The boost must never wrap.
  int last = -32768;
  for (int v = -32768; v <= 32767; ++v) {
    const int out = boost16(static_cast<int16_t>(v));
    assert(out >= last && out >= -32768 && out <= 32767);
    assert(!v ? !out : (v < 0 ? out < 0 : out > 0));
    if (v >= -1024 && v <= 1024) assert(out == v * 16);
    if (v != -32768) assert(out == -boost16(static_cast<int16_t>(-v)));
    last = out;
  }
  FakeIo io;
  Capture capture;
  Evb10AudioControl c{};
  Activity s{};
  uint64_t wire = 0;
  auto batch = [&](int value, unsigned n, bool invert = false) {
    assert(n < kDepth);
    io.reads = 0;
    io.count = n;
    for (unsigned i = 0; i < n; ++i) {
      const int v = i & 1 ? -value : value;
      io.fifo[i] = uint16_t(v) | (uint32_t(uint16_t(invert ? -v : v)) << 16);
    }
    wire += n;
    assert(capture.poll(io, &c, ring, wire + 1, wire) == n);
  };
  assert(!capture.poll(io, &c, ring, 1, wire));
  batch(11, 64);
  batch(11, 64);
  assert(capture.take(s) && ring[0] == 11 && ring[1] == -11);
  assert(s.rms(2) == 11 && s.rms(3) == 11 && !s.rawAbove && !s.outAbove);
  capture.stop(io, &c, ring);
  capture.gain16 = true;
  assert(!capture.poll(io, &c, ring, wire + 1, wire));
  for (int v : {0, 10, 11, 163, 164, 1024, 1025, 32767}) {
    batch(v, 32);
    batch(v, 96);
    assert(capture.take(s) && s.frames == 128 && s.blocks == 1 && !s.tail);
    assert(s.rms(0) == unsigned(v) && s.rms(1) == unsigned(v) && s.rms(2) == unsigned(v));
    assert(s.rms(3) == unsigned(boost16(v)) && ring[wire - 1] == -boost16(v));
    assert(s.rawAbove == (v >= 164) && s.outAbove == (v >= 11));
    assert(s.limited == (v > 1024 ? 128u : 0u));
  }
  batch(1000, 64, true);
  batch(1000, 64, true);
  assert(capture.take(s) && s.rms(0) == 1000 && !s.rms(2) && !s.rms(3) && !s.outAbove);
  // Don't join the ends of two discontinuous buffers into one loud block.
  batch(3000, 64);
  io.count = kDepth;
  wire += kDepth;
  assert(!capture.poll(io, &c, ring, wire + 1, wire));
  batch(3000, 64);
  assert(capture.take(s) && s.frames == 128 && !s.blocks && !s.rawAbove && !s.outAbove);
  Activity full{};
  for (unsigned i = 0; i < 5 * EVB10_AUDIO_RATE; ++i)
    full.noteLevel(0x80008000u, -32768, boost16(-32768), true);
  assert(full.rms(0) == 32768 && full.rms(2) == 32768 && full.rms(3) == 32256);
  assert(full.limited == full.frames && full.blocks == 1875);
  assert(full.rawAbove == full.blocks && full.outAbove == full.blocks);
  batch(3000, 127);
  capture.stop(io, &c, ring);
  assert(capture.take(s) && s.tail && !s.rawAbove && !s.outAbove);
  assert(!capture.poll(io, &c, ring, wire + 1, wire));
  batch(0, 64);
  batch(0, 64);
  assert(capture.take(s) && !s.rawAbove && !s.outAbove && !s.rms(3));
  capture.stop(io, &c, ring);
}

static void pluginStats() {
  alignas(8) uint8_t page[4096] = {};
  PluginTotals seen{};
  assert(!seen.update(nullptr));
  assert(!publishStats(page, sizeof(page) - 1, true));
  assert(!publishStats(page, sizeof(page), false));
  auto *s = reinterpret_cast<Evb10PdmStats *>(page + 1920);
  assert(!s->cap);
  assert(publishStats(page, sizeof(page), true) == s);
  assert(__atomic_load_n(&s->cap, __ATOMIC_ACQUIRE) == EVB10_PDM_STATS_CAP);
  // A diagnostic zero is evidence only after acknowledgement by the HAL.
  assert(!seen.update(nullptr, true) && !seen.update(s, true));
  s->ready = EVB10_PDM_STATS_READY;
  assert(!seen.update(s) && seen.update(s, true) && seen.hit == 0);
  s->ready = 0;
  s->hit = 128;
  assert(!seen.update(s));  // Old HAL never publishes ready.
  s->ready = EVB10_PDM_STATS_READY ^ 1u;
  assert(!seen.update(s));
  __atomic_store_n(&s->ready, EVB10_PDM_STATS_READY, __ATOMIC_RELEASE);
  assert(seen.update(s) && seen.hit == 128);
  assert(!seen.update(s));
  // Hardware and writes remain zero. A late nonzero increment after stop
  // must still be reported even though the number of hits did not change.
  __atomic_fetch_add(&s->nonzero, 7, __ATOMIC_RELAXED);
  assert(seen.update(s) && seen.nonzero == 7 && seen.hit == 128);
  ++s->before;
  assert(seen.update(s) && seen.before == 1);
  ++s->after;
  assert(seen.update(s) && seen.after == 1);
  ++s->invalid;
  assert(seen.update(s) && seen.invalid == 1);
  __atomic_store_n(&s->ready, EVB10_PDM_STATS_READY, __ATOMIC_RELEASE);
  assert(!seen.update(s) && seen.nonzero == 7);
}

static void startupSettle() {
  assert(applySettle(16000, 0, 10, 4) == 0);
  assert(applySettle(-32768, 9, 10, 4) == 0);
  assert(applySettle(16000, 10, 10, 4) == 4000);
  assert(applySettle(16000, 11, 10, 4) == 8000);
  assert(applySettle(16000, 12, 10, 4) == 12000);
  assert(applySettle(16000, 13, 10, 4) == 16000);
  assert(applySettle(-32768, 13, 10, 4) == -32768);
  assert(applySettle(-32768, 10, 10, 4) == -8192);
  assert(applySettle(1234, 0, 0, 0) == 1234);

  FakeIo io;
  Capture capture;
  capture.gain16 = true;
  capture.settleMuteFrames = 128;
  capture.settleRampFrames = 4;
  Evb10AudioControl c{};
  uint64_t wire = 0;
  auto push = [&](int v, unsigned n) {
    io.reads = 0;
    io.count = n;
    for (unsigned i = 0; i < n; ++i) io.fifo[i] = uint16_t(v) | (uint32_t(uint16_t(v)) << 16);
    wire += n;
    assert(capture.poll(io, &c, ring, wire + 1, wire) == n);
  };
  assert(!capture.poll(io, &c, ring, 1, wire));
  // First 128 frames hold a large CIC startup transient; output must stay muted and not count as limited.
  push(3000, 64);
  push(3000, 64);
  Activity s{};
  assert(capture.take(s) && s.frames == 128 && s.rms(2) == 3000 && s.rms(3) == 0 && s.limited == 0);
  for (unsigned i = 0; i < 128; ++i) assert(ring[i] == 0);
  // Next 4 frames fade linearly from 1/4 to 4/4, then full steady-state gain.
  push(100, 6);
  assert(ring[128] == 400 && ring[129] == 800 && ring[130] == 1200 && ring[131] == 1600);
  assert(ring[132] == 1600 && ring[133] == 1600);
  // Stopping and restarting must re-arm the startup mute window.
  capture.stop(io, &c, ring);
  assert(!capture.poll(io, &c, ring, wire + 1, wire));
  push(3000, 4);
  for (uint64_t i = wire - 4; i < wire; ++i) assert(ring[i % EVB10_AUDIO_RING_FRAMES] == 0);
  capture.stop(io, &c, ring);
}

int main() {
  startupSettle();
  inputLevel();
  intervals();
  pluginStats();
  activity();
  for (unsigned i = 0; i < 256; ++i) {
    const unsigned b2 = i & 15, b3 = i >> 4;
    const bool available = (b2 == 0 || b2 == 2) && (b3 == 0 || b3 == 2);
    assert(pinsAvailable((i << 8) | 0xff) == available);
  }
  session();
  startupErrors();
  gapsAndOverflows();
  std::puts("PDM1 host tests passed");
}
