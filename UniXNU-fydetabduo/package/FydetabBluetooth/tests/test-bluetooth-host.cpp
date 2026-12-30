// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../Uart9Probe.h"
#include "../../FydetabPower/Hym8563Clkout.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace fydetab_bt;
using Bytes = std::vector<uint8_t>;

static const Bytes resetOk = {4, 14, 4, 1, 3, 12, 0};
static const Bytes versionOk = {4, 14, 12, 1, 1, 16, 0, 11, 0x34, 0x12, 10,
                                0x0f, 0x00, 0x11, 0x11};
static const Bytes bdAddrOk = {4, 14, 10, 1, 9, 16, 0, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
static const Bytes expectedTx = {1, 3, 12, 0, 1, 1, 16, 0, 1, 9, 16, 0};

struct FakeRtc {
  uint8_t value = 0;
  unsigned reads = 0, writes = 0, failRead = 0;
  bool failWrite = false, ignore = false;
  int readReg(uint8_t address, uint8_t reg, uint8_t *out, unsigned len) {
    assert(address == 0x51 && reg == 0x0d && len == 1);
    if (++reads == failRead) return -1;
    *out = value;
    return 0;
  }
  int writeReg(uint8_t address, const uint8_t *bytes, unsigned len) {
    assert(address == 0x51 && len == 2 && bytes[0] == 0x0d);
    assert(!(value & 0x80) && (bytes[1] & 0x83) == 0x80);
    assert((bytes[1] & 0x7c) == (value & 0x7c));
    ++writes;
    if (failWrite) return -1;
    if (!ignore) value = bytes[1];
    return 0;
  }
};

static void testClock() {
  using fydetab_power::prepareBtClkout;
  FakeRtc rtc;
  const char *disabled[] = {nullptr, "", "0", "01", "02", "1x", "2x", "3"};
  for (const char *mode : disabled) assert(!prepareBtClkout(mode, rtc, 0x51));
  assert(!rtc.reads && !rtc.writes);
  for (const char *mode : {"1", "2"}) {
    for (unsigned n = 0; n <= 255; ++n) {
      FakeRtc bus{static_cast<uint8_t>(n)};
      const char *status = prepareBtClkout(mode, bus, 0x51);
      assert(status);
      if (n & 0x80) {
        assert(!std::strcmp(status, n & 3 ? "other-rate-preserved" : "32768-inherited"));
        assert(bus.value == n && bus.reads == 1 && !bus.writes);
      } else {
        assert(!std::strcmp(status, "32768-enabled"));
        assert(bus.value == ((n & 0x7c) | 0x80) && bus.reads == 2 && bus.writes == 1);
      }
    }
  }
  rtc.failRead = 1;
  assert(!std::strcmp(prepareBtClkout("2", rtc, 0x51), "read-failed") && !rtc.writes);
  rtc.failWrite = true;
  assert(!std::strcmp(prepareBtClkout("2", rtc, 0x51), "write-failed") && !rtc.value);
  rtc.failWrite = false;
  rtc.ignore = true;
  assert(!std::strcmp(prepareBtClkout("2", rtc, 0x51), "readback-mismatch"));
  rtc.failRead = rtc.reads + 2;
  assert(!std::strcmp(prepareBtClkout("2", rtc, 0x51), "readback-failed"));
}

struct FakeIo {
  uint32_t regs[BankCount][0x1000 / 4] = {};
  uint32_t gpio3Pull = 0x5aaf;
  uint64_t us = 0, powerTime = 0, rtsTime = 0, releaseTime = 0;
  Bytes first = resetOk, second = versionOk, third = bdAddrOk, tx, rx;
  size_t cursor = 0, txBase = 0;
  bool cts = true, noisy = false, lineError = false, inputPullUp = false;
  bool gpioClaimed = false, dropCtsAfterTx = false, finalEnableHigh = false;
  uint32_t inputLevels = 0;
  bool loseReset = false, runtime = false, rejectDlab = false, txBusy = false;
  unsigned writes = 0, powerUps = 0, sourceWrites = 0, delayCalls = 0;
  Field ignoreOnce = {};
  uint32_t ignoredValue = 0;
  uint32_t divisor = 0, lastFcr = 0;

  FakeIo() {
    reg(Cru, 0x3ec) = 0xbee1;
    reg(Cru, 0x830) = 0xabcd | 0x400;
    reg(Cru, 0x838) = 0x5678;
    reg(BusIoc, 0x78) = 0x15;
    reg(BusIoc, 0x7c) = 0xe000;
    reg(Gpio0, 4) = 0x1080;  // WLAN on, saved BT latch high but configured input
    reg(Gpio0, 12) = 0x80;
    reg(Gpio3, 12) = 0x200; // PERST# is an output
    reg(Uart9, kCtr) = 0x44570110;
    reg(Uart9, kCpr) = 0x43ff2;
    reg(Uart9, kUsr) = 6;
  }
  uint64_t nowUs() { return us += 5; }
  void sleepMs(unsigned ms) { us += ms * 1000; }
  void delayUs(unsigned d) { ++delayCalls; us += d; }
  uint32_t &reg(Bank bank, unsigned off) {
    if (bank == BusIoc && off == 0x213c) return gpio3Pull;
    assert(off % 4 == 0 && off < 4096);
    return regs[bank][off / 4];
  }
  uint32_t read(Bank bank, unsigned off) {
    if (bank == Gpio0 && off == 0x70) {
      uint32_t driven = ((reg(Gpio0, 4) & reg(Gpio0, 12)) << 16) |
                        (inputLevels & ~(reg(Gpio0, 12) << 16));
      if (inputPullUp && !(reg(Gpio0, 12) & kEnable)) driven |= (kEnable << 16);
      if (finalEnableHigh && powerUps && !(reg(Gpio0, 12) & kWake))
        driven |= kEnable << 16;
      return driven;
    }
    if (bank != Uart9) return reg(bank, off);
    assert(!(reg(Cru, 0x830) & 0x400) && !(reg(Cru, 0x838) & 0x20));
    if (off == kMsr) {
      if (!(reg(Gpio0, 4) & kEnable)) return 0;
      return cts && !(dropCtsAfterTx && tx.size() >= 4) ? 0x10 : 0;
    }
    if (off == kLsr) return (txBusy ? 0x20 : 0x60) |
        (cursor < rx.size() || noisy ? 1 : 0) | (lineError ? 8 : 0);
    if (off == kDataReg) {
      if (reg(Uart9, kLcr) & 0x80) return divisor;
      if (noisy) {
        const uint8_t vendor[] = {4, 0xff, 0};
        return vendor[cursor++ % 3];
      }
      assert(cursor < rx.size());
      return rx[cursor++];
    }
    return reg(bank, off);
  }
  void write(Bank bank, unsigned off, uint32_t value) {
    ++writes;
    if (bank != Uart9) {
      if (bank == Cru && off == 0x3ec) ++sourceWrites;
      // Check the write mask itself. A final comparison alone would miss
      // temporary toggles of PCIe, WLAN power, Hall or shared clock fields.
      unsigned mask = value >> 16;
      assert((value & 0xffff & ~mask) == 0);
      assert((bank == Cru && ((off == 0x3ec && mask == 3) ||
                             (off == 0x830 && mask == 0x400) ||
                             (off == 0x838 && mask == 0x20))) ||
             (bank == BusIoc && ((off == 0x78 && mask == 0xff00) ||
                                (off == 0x7c && mask == 0xff) ||
                                (off == 0x213c && mask == 0xff0))) ||
             (bank == Gpio0 && (off == 4 || off == 12) && mask == 0x1040) ||
             (bank == Gpio0 && off == 4 && mask == kEnable && !(value & kEnable)));
      if (bank == ignoreOnce.bank && off == ignoreOnce.offset &&
          mask == ignoreOnce.mask && (value & mask) == ignoredValue) {
        ignoreOnce = {};
        return;
      }
      const bool powered = (reg(Gpio0, 4) & reg(Gpio0, 12) & kEnable) != 0;
      reg(bank, off) = (reg(bank, off) & ~mask) | (value & mask);
      if (bank == Gpio0 && off == 12 && (value & mask) == (kEnable | kWake))
        gpioClaimed = true;
      if (gpioClaimed) assert(reg(Gpio0, 12) & kEnable);
      if (gpioClaimed && !powered && ((reg(Gpio0, 4) & reg(Gpio0, 12) & kEnable) != 0)) {
        assert(us >= 51000 && (read(Gpio0, 0x70) & (1u << 22)));
        assert((reg(BusIoc, 0x78) & 0xff00) == 0xaa00);
        assert((reg(BusIoc, 0x7c) & 0xff) == 0xaa);
        assert(gpio3Pull == 0x5f0f && !reg(Uart9, kMcr));
        powerTime = us;
        txBase = tx.size();
        ++powerUps;
      }
      return;
    }
    if (off == kLcr && rejectDlab && (value & 0x80)) return;
    if (off == kMcr) {
      assert(powerTime);
      if (value == 2) {
        assert(us - powerTime >= 20000);
        rtsTime = us;
      } else if (!value) {
        assert(rtsTime && us - rtsTime >= 100000);
        releaseTime = us;
      } else {
        assert(value == 0x22 && releaseTime && us > releaseTime);
      }
    }
    if (off == kDataReg && (reg(Uart9, kLcr) & 0x80)) divisor = value;
    else if (off == kDataReg) {
      if (runtime) {
        assert(reg(Uart9, kLcr) == 3 && reg(Uart9, kMcr) == 0x22);
        tx.push_back(static_cast<uint8_t>(value));
        return;
      }
      assert(divisor == 13 && reg(Uart9, kLcr) == 3 && reg(Uart9, kMcr) == 0x22);
      assert((reg(Cru, 0x3ec) & 3) == 2 && powerUps && us - releaseTime >= 1000000);
      const size_t sent = tx.size() - txBase;
      const size_t index = sent - (loseReset && sent >= 4 ? 4 : 0);
      assert(index < expectedTx.size() && value == expectedTx[index]);
      tx.push_back(static_cast<uint8_t>(value));
      if (loseReset && sent == 3) return;
      if ((sent + 1) % 4 == 0) {
        const auto &reply = index == 3 ? first : (index == 7 ? second : third);
        rx.insert(rx.end(), reply.begin(), reply.end());
      }
    } else if (off == kSrr) {
      assert(value == 1);
      divisor = lastFcr = reg(Uart9, kFcr) = reg(Uart9, kLcr) = reg(Uart9, kMcr) = 0;
    } else if (off == kFcr) {
      lastFcr = value;
      reg(bank, off) = (value & 1) ? 0xc0 : 0;
    } else reg(bank, off) = value;
  }

  void checkClosed(FakeIo saved) {
    if (gpioClaimed) {
      saved.reg(Gpio0, 4) &= ~kEnable;
      saved.reg(Gpio0, 12) |= kEnable;
      assert(!(read(Gpio0, 0x70) & (kEnable << 16)));
    }
    assert(!std::memcmp(saved.regs, regs, sizeof(regs)));
    assert(gpio3Pull == saved.gpio3Pull && divisor == saved.divisor);
  }
  Report check(const char *expected) {
    Report report{};
    const auto saved = *this;
    Uart9Probe<FakeIo> probe{*this, report};
    const char *result = probe.run();
    assert(expected ? result && !std::strcmp(result, expected) : !result);
    checkClosed(saved);
    const bool wasHigh = report.initExt & (kEnable << 16);
    assert(powerUps <= 1 && us < (wasHigh ? 3950000u : 2000000u));
    if (powerUps) assert(wasHigh ? powerTime >= 2000000u : powerTime < 60000u);
    if (!expected) assert(tx == expectedTx && powerUps == 1);
    return report;
  }
};

int main() {
  testClock();
  {
    // boot-62: WLAN and pogo powered, BT_EN and WAKE high as inputs.
    // Both a silent probe and the next successful session must leave D4
    // actively low without changing C6, WLAN, pogo or the PCIe registers.
    FakeIo io;
    io.reg(Gpio0, 4) = io.reg(Gpio0, 12) = 0x180;
    io.inputLevels = 0x1fe1eb52;
    const auto saved = io;
    Report report{};
    Uart9Probe<FakeIo> probe{io, report};
    io.loseReset = true;
    io.first.clear();
    const char *error = probe.open();
    assert(error && !std::strcmp(error, "rx-failed"));
    assert(report.initExt == io.inputLevels && probe.resetAttempts == 2 && !probe.rxBytes);
    // Match the board's two-second off interval when the pin was high on
    // entry. Neither reset attempt should spill past the five-second wait.
    assert(io.powerTime >= 2000000u && io.us < 5000000u);
    assert(probe.liveMsr == 0x10 && !probe.close() && probe.liveMsr == 0x10);
    io.checkClosed(saved);
    io.loseReset = false;
    io.first = resetOk;
    const auto before = io.us;
    assert(!probe.open() && io.powerUps == 2 && probe.resetAttempts == 1 && probe.liveMsr == -1);
    assert(io.powerTime - before >= 50000u && io.powerTime - before < 60000u);
    assert((report.initDdr & kEnable) && !(report.initExt & (kEnable << 16)));
    assert(!probe.close());
    io.checkClosed(saved);
  }
  {
    // CTS can disappear between the final successful TX poll and timeout.
    FakeIo io;
    io.dropCtsAfterTx = true;
    io.first.resize(2);
    Report report{};
    Uart9Probe<FakeIo> probe{io, report};
    const char *error = probe.open();
    assert(error && !std::strcmp(error, "rx-failed") && probe.rxBytes == 2);
    assert(report.modemStatus == 0x10 && probe.liveMsr == 0);
    assert(!probe.close() && probe.liveMsr == 0);
    io.reg(BusIoc, 0x78) |= 0xa000;
    error = probe.open();
    assert(error && !std::strcmp(error, "mux-in-use") && probe.liveMsr == -1);
  }
  for (Field failed : {kOutputs, kDirections}) {
    // Failure before GPIO ownership must restore both original latches,
    // directions and the pulled-up input, even with a saved high D4 latch.
    FakeIo io;
    io.inputPullUp = true;
    io.ignoreOnce = failed;
    io.ignoredValue = failed.offset == kOutputs.offset ? kWake : kEnable | kWake;
    io.check("gpio-setup");
    assert(!io.gpioClaimed && !io.powerUps && (io.read(Gpio0, 0x70) & (kEnable << 16)));
  }
  {
    FakeIo io;
    io.reg(Gpio0, 12) |= kEnable;
    io.ignoreOnce = kDirections;
    io.ignoredValue = kEnable | kWake;
    io.check("gpio-setup");
    assert(!io.gpioClaimed && (io.read(Gpio0, 0x70) & (kEnable << 16)));
  }
  for (bool wakeOutput : {false, true}) {
    for (bool wakeHigh : {false, true}) {
      FakeIo io;
      if (wakeOutput) io.reg(Gpio0, 12) |= kWake;
      if (wakeHigh) io.reg(Gpio0, 4) |= kWake;
      io.inputPullUp = true;
      io.check(nullptr);
      assert(io.gpioClaimed);
    }
  }
  {
    // A successful low read before releasing WAKE cannot mask a later high.
    FakeIo io;
    io.finalEnableHigh = true;
    Report report{};
    Uart9Probe<FakeIo> probe{io, report};
    const char *error = probe.run();
    assert(error && !std::strcmp(error, "gpio-restore"));
    assert((io.reg(Gpio0, 12) & kEnable) && !(io.reg(Gpio0, 4) & kEnable));
  }
  {
    FakeIo io;
    const auto r = io.check(nullptr);
    const auto v = r.version;
    assert(v.hci == 11 && v.revision == 0x1234 && v.lmp == 10);
    assert(v.manufacturer == 15 && v.subversion == 0x1111);
    assert(r.hasBdAddr && r.bdAddr[5] == 0x11 && r.bdAddr[0] == 0x66);
  }
  {
    // Cold input GPIO0_D4 pulled high externally/internally (boot-57 hardware state)
    // must NOT false-trigger bt-in-use or gpio-restore.
    FakeIo io;
    io.inputPullUp = true;
    const auto r = io.check(nullptr);
    assert(r.version.subversion == 0x1111 && r.hasBdAddr && (r.initExt & (kEnable << 16)));
  }
  {
    // Lost cold Reset. Retry once, stay open, handle transport backpressure
    // without blocking, switch baud both ways, then restore every field.
    FakeIo io;
    io.loseReset = true;
    const auto saved = io;
    Report report{};
    Uart9Probe<FakeIo> probe{io, report};
    uint8_t byte = 0;
    assert(!probe.close() && !probe.setBaud(115200) && !io.writes);
    assert(probe.tryReceive(byte) < 0 && probe.trySend(1) < 0);
    assert(!probe.open() && probe.resetAttempts == 2 && probe.txBytes == 16);
    assert(probe.rxBytes == resetOk.size() + versionOk.size() + bdAddrOk.size());
    assert(report.hasBdAddr && io.powerUps == 1 && io.divisor == 13 && io.lastFcr == kFcrEnable);
    const auto writes = io.writes;
    assert(!std::strcmp(probe.open(), "uart-in-use") && io.writes == writes);
    assert(probe.tryReceive(byte) == 0);
    io.cts = false;
    assert(!probe.trySend(1));
    io.cts = true;
    io.reg(Uart9, kUsr) = 4;
    assert(!probe.trySend(1));
    io.reg(Uart9, kUsr) = 6;
    io.rx.push_back(0x42);
    assert(!probe.setBaud(1500000));
    assert(probe.tryReceive(byte) == 1 && byte == 0x42);
    assert(!probe.setBaud(921600) && io.writes == writes);
    io.txBusy = true;
    const auto before = io.us;
    assert(!probe.setBaud(1500000) && io.us - before == 20000 && io.writes == writes);
    io.txBusy = false;
    assert(probe.setBaud(1500000) && io.divisor == 1);
    io.runtime = true;
    assert(probe.trySend(0x02) == 1 && io.tx.back() == 0x02);
    assert(probe.setBaud(115200) && io.divisor == 13);
    io.rejectDlab = true;
    assert(!probe.setBaud(1500000) && io.tx.size() == 17 && io.divisor == 13);
    assert(probe.trySend(0x02) < 0);
    assert(!probe.close());
    io.checkClosed(saved);
    const auto finalWrites = io.writes;
    assert(!probe.close() && io.writes == finalWrites);
    assert(probe.tryReceive(byte) < 0 && probe.trySend(1) < 0);
  }
  {
    FakeIo io;
    io.loseReset = true;
    io.first.clear();
    const auto r = io.check("rx-failed");
    assert(r.lineStatus == 0x60 && r.modemStatus == 0x10 && io.tx.size() == 8);
  }
  for (unsigned i = 1; i < resetOk.size(); ++i) {
    FakeIo io;
    io.first.resize(i);
    io.check("rx-failed");
    assert(io.tx.size() == 4);  // Never replay a partially received command.
  }
  {
    FakeIo io;
    io.third.clear();
    const auto r = io.check(nullptr);
    assert(!r.hasBdAddr && r.version.subversion == 0x1111);
  }
  {
    FakeIo io;
    io.first = {4, 0xff, 255};
    io.first.insert(io.first.end(), resetOk.begin(), resetOk.end());
    io.first.resize(258, 0);
    io.first.insert(io.first.end(), versionOk.begin(), versionOk.end());
    io.first.insert(io.first.end(), resetOk.begin(), resetOk.end());
    io.check(nullptr);
  }
  for (unsigned i = 0; i < versionOk.size(); ++i) {
    FakeIo io;
    io.second.resize(i);
    io.check("rx-failed");
    assert(io.us >= kCommandTimeoutUs);
  }
  {
    FakeIo io; io.second = {4, 14, 4, 1, 1, 16, 0};
    io.check("bad-version-length");
  }
  {
    FakeIo io; io.second = {4, 14, 4, 1, 1, 16, 1};
    assert(io.check("command-failed").status == 1);
  }
  {
    FakeIo io; io.first = {4, 15, 4, 12, 1, 3, 12};
    assert(io.check("command-rejected").status == 12 && io.tx.size() == 4);
  }
  {
    FakeIo io; io.first[3] = 0; io.check("no-command-credit");
  }
  {
    FakeIo io; io.first[0] = 2; io.check("unexpected-h4-type");
  }
  {
    FakeIo io; io.first = {4, 16, 1, 1}; io.check("hardware-error");
  }
  {
    FakeIo io; io.noisy = true; io.check("rx-failed");
    assert(io.us >= kCommandTimeoutUs);
  }
  {
    FakeIo io; io.cts = false; io.check("tx-timeout"); assert(io.tx.empty());
  }
  {
    FakeIo io; io.lineError = true; assert(io.check("rx-failed").lineStatus & 8);
    assert(io.tx.size() == 4);
  }
  {
    FakeIo io;
    io.reg(Gpio0, 4) |= kWake;
    io.reg(Gpio0, 12) |= kWake;
    assert(!io.check(nullptr).preHigh);  // Restore WAKE independently of BT_EN.
  }
  {
    // Even if earlier firmware left GPIO0_D4 driven high while UART9 is cold,
    // probe must perform a clean low-reset cycle, query ROM, and leave BT powered down.
    FakeIo io;
    io.reg(Gpio0, 12) |= 0x1000;
    Report report{};
    Uart9Probe<FakeIo> probe{io, report};
    const char *error = probe.run();
    assert(!error && report.preHigh && report.version.subversion == 0x1111 && report.hasBdAddr);
    assert(io.powerTime >= 2000000u && io.us < 5000000u);
    assert(io.powerUps == 1 && !(io.read(Gpio0, 0x70) & (1u << 28)));
    assert((io.reg(Gpio0, 4) & 0x80) == 0x80);  // WLAN_EN untouched
  }
  {
    FakeIo io; io.reg(BusIoc, 0x78) |= 0xa000;
    io.check("mux-in-use"); assert(!io.writes);
  }
  {
    FakeIo io; io.reg(Gpio3, 12) |= 0x400;
    io.check("uart-pins-in-use"); assert(!io.writes);
  }
  {
    FakeIo io; io.reg(Cru, 0xa38) = 0x20;
    io.check("uart-held-reset"); assert(!io.writes);
  }
  {
    FakeIo io; io.reg(Uart9, kCtr) = 0;
    io.check("uart-id"); assert(!io.powerUps && !io.sourceWrites);
  }
  {
    FakeIo io; io.reg(Uart9, kUsr) |= 1;
    io.check("uart-in-use"); assert(!io.powerUps && !io.sourceWrites);
  }
  {
    FakeIo io; io.reg(Uart9, kIer) = 1;
    io.reg(Cru, 0x830) &= ~0x400u;
    io.reg(Cru, 0x838) &= ~0x20u;
    io.check("uart-in-use"); assert(!io.writes);
  }
  {
    FakeIo io; io.divisor = 5;
    io.check("uart-divisor-in-use"); assert(!io.powerUps && !io.sourceWrites);
  }
  {
    FakeIo io; io.ignoreOnce = kPclk;
    io.check("uart-clock"); assert(!io.powerUps && !io.sourceWrites);
  }
  {
    FakeIo io; io.ignoreOnce = kBaudSource; io.ignoredValue = 2;
    io.check("uart-clock"); assert(!io.powerUps && io.sourceWrites == 2);
  }
  {
    FakeIo io; io.reg(Cru, 0x3ec) = 0xbee2;
    io.check(nullptr); assert(!io.sourceWrites);
  }
  {
    FakeIo io; io.ignoreOnce = kData; io.ignoredValue = 0xaa;
    io.check("uart-mux"); assert(!io.powerUps);
  }
  {
    FakeIo io; io.ignoreOnce = kPull; io.ignoredValue = 0x0f00;
    io.check("uart-pull"); assert(!io.powerUps);
  }
  {
    FakeIo io; io.rejectDlab = true;
    io.check("uart-dlab"); assert(!io.powerUps && !io.sourceWrites);
  }
  for (Field failed : {kDirections, kEnableOutput}) {
    // Even when a cleanup write fails, never release D4 to its pull-up.
    FakeIo io;
    io.inputPullUp = true;
    io.ignoreOnce = failed;
    io.ignoredValue = failed.offset == kDirections.offset ? kEnable : 0;
    Report report{};
    Uart9Probe<FakeIo> probe{io, report};
    const char *error = probe.run();
    assert(error && !std::strcmp(error, "gpio-restore"));
    assert(io.powerUps == 1 && !(io.read(Gpio0, 0x70) & (1u << 28)));
  }
  std::puts("Bluetooth UART9 H4 probe tests passed");
}
