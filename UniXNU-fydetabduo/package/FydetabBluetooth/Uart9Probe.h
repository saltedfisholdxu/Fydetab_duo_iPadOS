// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "H4Probe.h"

namespace fydetab_bt {

// RK3588S DW APB UART9. Only the GPIO0, IOC and UART9-specific CRU
// fields below are writable. GPIO3_D1 (PERST#) and GPIO0_C7 (WLAN_EN)
// share registers with BT pins, so never restore a whole register.
enum Bank { Cru, Pmu2Ioc, BusIoc, Gpio0, Gpio3, Uart9, BankCount };
constexpr uint32_t kBase[BankCount] = {
    0xfd7c0000, 0xfd5f4000, 0xfd5f8000, 0xfd8a0000, 0xfec40000, 0xfebc0000};

struct Field {
  Bank bank;
  uint16_t offset;
  uint16_t mask;
};

constexpr Field kBaudSource = {Cru, 0x3ec, 3};      // CLKSEL_CON59
constexpr Field kPclk = {Cru, 0x830, 1u << 10};    // CLKGATE_CON12
constexpr Field kSclk = {Cru, 0x838, 1u << 5};     // CLKGATE_CON14
constexpr Field kFlow = {BusIoc, 0x78, 0xff00};    // D2 RTSn, D3 CTSn
constexpr Field kData = {BusIoc, 0x7c, 0x00ff};    // D4 RX, D5 TX
// VCCIO3_5_IOC + 0x13c is inside the 16 KiB mapping at BUS_IOC.
// rk3588-base-pinctrl.dtsi uart9m2: D2/D3 no pull, D4/D5 pull up (3).
constexpr Field kPull = {BusIoc, 0x213c, 0x0ff0};
constexpr uint32_t kWake = 1u << 6;                // GPIO0_C6 in DR_H
constexpr uint32_t kEnable = 1u << 12;             // GPIO0_D4 in DR_H
constexpr Field kOutputs = {Gpio0, 4, kEnable | kWake};
constexpr Field kDirections = {Gpio0, 12, kEnable | kWake};
constexpr Field kEnableOutput = {Gpio0, 4, kEnable};

enum : unsigned {
  kDataReg = 0x00, kIer = 0x04, kFcr = 0x08, kLcr = 0x0c,
  kMcr = 0x10, kLsr = 0x14, kMsr = 0x18, kUsr = 0x7c, kSrr = 0x88,
  kCpr = 0xf4, kCtr = 0xfc
};
// DW APB UART FCR: FIFO enable (bit 0) + RX/TX FIFO reset (bits 2:1) +
// RT=10 (bits 7:6 = 0x80 -> 32-byte RX trigger on 64-byte FIFO, matching
// Linux 8250_dw). RT=00 (1-byte trigger) with Auto-RTS (MCR=0x22) deasserts
// RTSn after every single RX byte and caps 1.5 Mbaud traffic to ~500 B/s.
constexpr uint32_t kFcrEnable = 0x87;

template <class Io>
struct Uart9Probe {
  Io &io;
  Report &report;
  unsigned resetAttempts = 0, txBytes = 0, rxBytes = 0, offMs = 0;
  // Unlike report.modemStatus (last send poll), sample MSR immediately
  // before powering down. -1 means GPIO ownership was never established.
  int liveMsr = -1;
  uint32_t pclk = 0, sclk = 0, source = 2, pulls = 0;
  uint32_t outputs = 0, directions = 0;
  bool uartOwned = false, pinsOwned = false, active = false;

  uint32_t uart(unsigned offset) { return io.read(Uart9, offset); }
  void put(unsigned offset, uint32_t value) { io.write(Uart9, offset, value); }
  uint32_t get(Field f) { return io.read(f.bank, f.offset) & f.mask; }
  bool set(Field f, uint32_t value) {
    io.write(f.bank, f.offset, (uint32_t(f.mask) << 16) | (f.mask & value));
    return get(f) == (f.mask & value);
  }
  uint64_t nowUs() { return io.nowUs(); }
  void sleepMs(unsigned ms) { io.sleepMs(ms); }

  // The same worker owns open, H4 traffic, baud changes and close.
  // 1: consumed a byte, 0: would block, -1: closed or a UART error.
  int trySend(uint8_t byte) {
    if (!active) return -1;
    report.modemStatus = static_cast<uint8_t>(uart(kMsr));
    if (!(report.modemStatus & 0x10) || !(uart(kUsr) & 2)) return 0;
    put(kDataReg, byte);
    ++txBytes;
    return 1;
  }

  int tryReceive(uint8_t &byte) {
    if (!active) return -1;
    report.lineStatus = static_cast<uint8_t>(uart(kLsr));
    if (report.lineStatus & 0x9e) return -1;  // FIFO/line errors
    if (!(report.lineStatus & 1)) return 0;
    byte = static_cast<uint8_t>(uart(kDataReg));
    ++rxBytes;
    return 1;
  }

  bool send(uint8_t byte, uint64_t start) {
    unsigned spins = 0;
    while (nowUs() - start < kCommandTimeoutUs) {
      const int result = trySend(byte);
      if (result) return result > 0;
      if (spins < 16) {
        ++spins;
        io.delayUs(25);
      } else {
        io.sleepMs(1);
      }
    }
    return false;
  }

  bool receive(uint8_t &byte, uint64_t start) {
    unsigned spins = 0;
    while (nowUs() - start < kCommandTimeoutUs) {
      const int result = tryReceive(byte);
      if (result) return result > 0;
      if (spins < 16) {
        ++spins;
        io.delayUs(25);
      } else {
        io.sleepMs(1);
      }
    }
    return false;
  }

  // Only write DLL/DLH after verifying DLAB. A rejected LCR write would
  // otherwise inject the divisor as an H4 byte into the transmit FIFO.
  bool programDivisor(uint32_t divisor) {
    if (!(uart(kLcr) & 0x80)) return false;
    put(kDataReg, divisor);
    put(kIer, 0);
    const bool ok = uart(kDataReg) == divisor && !uart(kIer);
    put(kLcr, 3); // Clear DLAB, select 8N1.
    return uart(kLcr) == 3 && ok;
  }

  bool setBaud(uint32_t baud) {
    if (!active || (baud != 115200 && baud != 1500000)) return false;
    // Wait for the shift register as well as the FIFO. Preserve pending
    // events: a baud transition is never a reason to flush the RX FIFO.
    for (unsigned i = 0; i < 20; ++i) {
      const uint32_t status = uart(kLsr);
      if (status & 0x9f) return false;
      if ((status & 0x40) && !(uart(kUsr) & 1)) {
        put(kLcr, 0x83);
        active = programDivisor(baud == 115200 ? 13 : 1);
        return active;
      }
      io.sleepMs(1);
    }
    return false;
  }

  const char *powerAndQuery() {
    outputs = get(kOutputs);
    directions = get(kDirections);
    pulls = get(kPull);
    if (!set(kOutputs, kWake) || !set(kDirections, kWake | kEnable)) {
      // Do not assume ownership on a failed setup. Restore the original
      // direction before restoring a possibly high input latch.
      return set(kDirections, directions) && set(kOutputs, outputs)
                 ? "gpio-setup" : "gpio-restore";
    }
    pinsOwned = true;
    // The external level matters even if D4 was an input (boots 59–62).
    // Match the board's bluetooth-fix block interval for a powered radio.
    // A reopen after our own verified power-down keeps the short guard.
    offMs = (report.initExt & (kEnable << 16)) ? 2000 : 50;
    io.sleepMs(offMs);
    if (io.read(Gpio0, 0x70) & (kEnable << 16)) return "bt-reset-high";
    if (!set(kPull, 0x0f00)) return "uart-pull";
    if (!set(kFlow, 0xaa00) || !set(kData, 0xaa)) return "uart-mux";
    if (!set(kOutputs, kWake | kEnable)) return "bt-enable";
    // Rockchip rfkill-bt: 20 ms after enable, assert RTSn for 100 ms,
    // then release it before automatic flow control. Use only the DW MCR;
    // never drive GPIO3 (shared with PCIe) or HOST_WAKE (controller output).
    io.sleepMs(20);
    put(kMcr, 2);
    if (uart(kMcr) != 2) return "uart-rts";
    io.sleepMs(100);
    put(kMcr, 0);
    if (uart(kMcr)) return "uart-rts";
    io.sleepMs(1);
    put(kMcr, 0x22);
    if (uart(kMcr) != 0x22) return "uart-rts";
    // Match the board's bluetooth-fix one-second post-unblock wait.
    io.sleepMs(1000);
    if (((io.read(Gpio0, 0x70) >> 16) & kOutputs.mask) != kOutputs.mask)
      return "gpio-level";
    put(kFcr, kFcrEnable); // Discard transitions while the controller was off.
    (void)uart(kLsr);
    active = true;
    ++resetAttempts;
    if (const char *failure = command(*this, kReset, report)) {
      // Retry once only on complete silence after *all* four bytes left the
      // shift register. Never replay partial H4, a rejection or a line error.
      if (txBytes != 4 || rxBytes || report.lineStatus != 0x60 ||
          (uart(kLsr) & 0xff) != 0x60) return failure;
      ++resetAttempts;
      if (const char *retry = command(*this, kReset, report)) return retry;
    }
    if (const char *failure = command(*this, kReadVersion, report)) return failure;
    // Best-effort BD_ADDR read; keep ROM version success even if a ROM omits it.
    (void)command(*this, kReadBdAddr, report);
    return nullptr;
  }

  const char *configureAndQuery() {
    // Only a cold, unclaimed DW UART with hardware flow control and FIFO.
    const uint32_t capabilities = uart(kCpr);
    if (uart(kCtr) != 0x44570110 || !(capabilities & 0x10) ||
        !(capabilities & 0xff0000)) return "uart-id";
    if (uart(kLcr) || uart(kMcr) || uart(kIer) || (uart(kFcr) & 0xc0) ||
        (uart(kUsr) & 9)) return "uart-in-use";

    put(kLcr, 0x80); // DLAB only; DW may reject LCR writes while busy.
    if (uart(kLcr) != 0x80) {
      put(kLcr, 0);
      return "uart-dlab";
    }
    if (uart(kDataReg) || uart(kIer)) {
      put(kLcr, 0);
      return "uart-divisor-in-use";
    }
    // Preserve the inherited baud clock through every ownership check,
    // including both divisor latches. Leave DLAB set for programming.
    source = get(kBaudSource);
    if (source != 2) {
      if (!set(kBaudSource, 2)) {
        put(kLcr, 0);
        return "uart-clock";
      }
      io.sleepMs(1);
    }
    uartOwned = true;
    if (!programDivisor(13)) return "uart-setup";  // 24 MHz / 16 / 13
    put(kFcr, kFcrEnable);
    if ((uart(kFcr) & 0xc0) != 0xc0) return "uart-setup";
    return powerAndQuery();
  }

  // May also be called after a failed open or a failed runtime baud switch.
  const char *close() {
    active = false;
    const char *error = nullptr;
    if (pinsOwned) {
      liveMsr = static_cast<int>(uart(kMsr) & 0xff);
      // D4 is pulled up on this board. Returning it to an inherited input
      // would power the controller back on. Drop only BT_EN here, then
      // restore WAKE's direction and latch while keeping D4 driven low.
      bool restored = set(kEnableOutput, 0);
      io.sleepMs(20);
      if (io.read(Gpio0, 0x70) & (kEnable << 16)) restored = false;
      restored &= set(kData, 0);
      restored &= set(kFlow, 0);
      restored &= set(kPull, pulls);
      if (set(kDirections, directions | kEnable))
        restored &= set(kOutputs, outputs & kWake);
      else
        restored = false;
      if (io.read(Gpio0, 0x70) & (kEnable << 16)) restored = false;
      if (!restored) error = "gpio-restore";
      pinsOwned = false;
    }
    if (uartOwned) {
      put(kSrr, 1); // Local DW reset only, back to the cold UART state.
      io.sleepMs(1);
      if (uart(kLcr) || uart(kMcr) || uart(kIer) || (uart(kFcr) & 0xc0))
        error = "uart-restore";
      uartOwned = false;
    }
    if (source != 2 && !set(kBaudSource, source)) error = "clock-restore";
    if (sclk && !set(kSclk, sclk)) error = "clock-restore";
    if (pclk && !set(kPclk, pclk)) error = "clock-restore";
    source = 2;
    sclk = pclk = 0;
    return error;
  }

  const char *open() {
    if (uartOwned) return "uart-in-use";
    resetAttempts = txBytes = rxBytes = offMs = 0;
    liveMsr = -1;
    report = {};
    report.initDr = io.read(Gpio0, 4);
    report.initDdr = io.read(Gpio0, 12);
    report.initExt = io.read(Gpio0, 0x70);
    report.preHigh = (report.initDr & report.initDdr & kEnable) != 0;
    // Refuse to touch mux owners, an already-active UART9, or held resets.
    // If UART9 itself is completely cold, proceed with a clean BT_EN low
    // reset even when GPIO0_D4 was pulled high or left high by earlier firmware.
    if ((io.read(Pmu2Ioc, 0x08) & 0x0f00) || (io.read(Pmu2Ioc, 0x10) & 0x000f) ||
        get(kFlow) || get(kData)) return "mux-in-use";
    if ((io.read(Cru, 0x844) & 4) || (io.read(Cru, 0xa44) & 4))
      return "gpio3-unavailable";
    if (io.read(Gpio3, 0x0c) & 0x3c00) return "uart-pins-in-use";
    if ((io.read(Cru, 0xa30) & kPclk.mask) || (io.read(Cru, 0xa38) & kSclk.mask))
      return "uart-held-reset";

    pclk = get(kPclk);
    const char *error = "uart-clock";
    if (!pclk || set(kPclk, 0)) {
      sclk = get(kSclk);
      if (!sclk || set(kSclk, 0)) {
        io.sleepMs(1);
        error = configureAndQuery();
      }
    }
    if (!error) return nullptr;
    const char *cleanup = close();
    return cleanup ? cleanup : error;
  }

  const char *run() {
    if (const char *error = open()) return error;
    return close();
  }
};

}  // namespace fydetab_bt
