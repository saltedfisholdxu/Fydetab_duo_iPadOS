// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// FydetabPower: RK3588S I2C3/4/5/6 peripheral drivers for Fyde Innovations Fydetab Duo:
//   - I2C6 (0xFEC80000, i2c6m3_xfer) @ 0x51: Haoyu HYM8563 RTC -> armdt_platform_clock_register + clock_set_calendar_microtime
//   - I2C5 (0xFEAD0000, i2c5m3_xfer) @ 0x0b: SBS-1.1 Smart Battery -> IOPMPowerSource (real %, mV, mA, charging)
//   - I2C4 (0xFEAC0000, i2c4m3_xfer) @ 0x48: Himax HX83121 TDDI Touch (GPIO1_PB5 IRQ, GPIO1_PB4 RST, 1600x2560)
//                                            -> native_touch_* seqlock + NativeHidInput digitizer sink
//   - I2C3 (0xFEAB0000, i2c3m1_xfer) @ 0x19: ST LIS2DW12 3-axis Accelerometer (25 Hz ODR HP 14-bit, +/-2g, polled at 20 Hz, 400 kHz)
//                                            -> native_accel_* seqlock + NativeHidInput sensor sink
//
// Boot-args:
//   fydetab-power=0|1      enable RTC + SBS battery (default 1)
//   fydetab-touch=0|1      enable Himax I2C4 touchscreen (default 1)
//   fydetab-accel=0|1      enable LIS2DW12 I2C3 accelerometer & auto-rotation (default 1)
//   fydetab-accel-map=0..7 override chip->Apple axis mapping (default 0)
#include "FydetabAccelMath.h"
#include "Hym8563Clkout.h"
#include "BacklightCurve.h"
#include "BacklightPad.h"
#include "PanelState.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
extern "C" void thread_set_thread_name(thread_t thread, const char *name);
extern "C" void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds)) __attribute__((weak_import));

// Strong touch-screen & accelerometer seqlock symbols consumed by NativeHidInput (overriding weak stubs in FydetabHidProbe.cpp).
extern "C" {
volatile uint32_t native_touch_seq = 0;
volatile uint32_t native_touch_count = 0;
volatile uint32_t native_touch_hid_reports = 0;
volatile int native_touch_xs[12] = {};
volatile int native_touch_ys[12] = {};
volatile int native_touch_ids[12] = {};
volatile uint32_t native_accel_seq = 0;
volatile int16_t native_accel_x = 0;
volatile int16_t native_accel_y = 0;
volatile int16_t native_accel_z = 0;
volatile uint32_t native_accel_hid_reports = 0;
volatile uint32_t native_lid_closed = 0;
extern volatile uint32_t native_display_blanked __attribute__((weak_import));
volatile uint32_t native_rotation_activity = 0;
}

namespace {

void (*volatile gTouchSink)(void *) = nullptr;
void *volatile gTouchSinkCtx = nullptr;
void (*volatile gButtonsSink)(void *, uint32_t) = nullptr;
void *volatile gButtonsSinkCtx = nullptr;
void (*volatile gAccelSink)(void *) = nullptr;
void *volatile gAccelSinkCtx = nullptr;

// ---- RK3588S MMIO addresses (verified against edk2-rk3588 RK3588.h & Soc.h) ----
constexpr uint64_t kCruBase     = 0xfd7c0000ull;
constexpr uint64_t kPmu1IocBase = 0xfd5f0000ull;
constexpr uint64_t kPmu2IocBase = 0xfd5f4000ull;
constexpr uint64_t kBusIocBase  = 0xfd5f8000ull;
constexpr uint64_t kGpio0Base   = 0xfd8a0000ull;
constexpr uint64_t kGpio1Base   = 0xfec20000ull;
constexpr uint64_t kSpi2Base    = 0xfeb20000ull;
constexpr uint64_t kPwm3Base    = 0xfebf0000ull;
constexpr uint64_t kSaradcBase  = 0xfec10000ull;
constexpr uint64_t kI2c3Base    = 0xfeab0000ull;
constexpr uint64_t kI2c4Base    = 0xfeac0000ull;
constexpr uint64_t kI2c5Base    = 0xfead0000ull;
constexpr uint64_t kI2c6Base    = 0xfec80000ull;
constexpr uint64_t kVccIo6IocBase = fydetab_backlight::kVccIo6IocBase;
constexpr uint64_t kGpio4Base   = fydetab_backlight::kGpio4Base;

constexpr uint32_t kCruClkSel38    = 0x0398;  // bit 8 = CLK_I2C3_SEL, bit 9 = CLK_I2C4_SEL (0=100MHz, 1=200MHz)
constexpr uint32_t kCruClkSel40    = 0x03a0;  // CLK_SARADC_SEL bit 14 (1=24MHz), CLK_SARADC_DIV [13:6]
constexpr uint32_t kCruClkGateCon  = 0x0800;
constexpr uint32_t kCruSoftRst11   = 0x0a2c;  // SRST_P_SARADC = 190 -> bit 14
constexpr uint32_t kBusIocGpio1AL  = 0x0020;  // GPIO1_PA2/PA3 = i2c4m3 (func 9)
constexpr uint32_t kBusIocGpio1BH  = 0x002c;  // GPIO1_PB6/PB7 = i2c5m3 (func 9)
constexpr uint32_t kBusIocGpio3BH  = 0x006c;  // GPIO3_PB7 = i2c3m1_scl (func 9, bits [15:12])
constexpr uint32_t kBusIocGpio3CL  = 0x0070;  // GPIO3_PC0 = i2c3m1_sda (func 9, bits [3:0])
constexpr uint32_t kBusIocGpio4BL  = 0x0088;  // GPIO4_PB0/PB1 = i2c6m3 (func 9); GPIO4_PB2 [11:8] = PWM14_M1 (func 0xB)

constexpr uint32_t kGpioSwportDrL  = 0x0000;
constexpr uint32_t kGpioSwportDdrL = 0x0008;
constexpr uint32_t kGpioSwportDdrH = 0x000c;
constexpr uint32_t kGpioExtPort    = 0x0070;
constexpr uint32_t kPmu2IocGpio0DL = 0x000c;  // GPIO0D_IOMUX_SEL_L[15:12] = GPIO0_D3 (func 0 = GPIO)
constexpr uint32_t kPmu2IocGpio0DP = 0x0030;  // GPIO0D_P[7:6] = GPIO0_D3 pull (1V8-only: 0b11 = PULL_UP)

constexpr uint8_t kAddrLis2dw12 = 0x19;
constexpr uint8_t kAddrHimax    = 0x48;
constexpr uint8_t kAddrSbs      = 0x0b;
constexpr uint8_t kAddrRtc      = 0x51;
constexpr uint8_t kAddrSc8886   = 0x6b;

inline uint32_t rd32(volatile uint32_t *base, uint32_t off) { return base[off / 4]; }
inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t v) {
  base[off / 4] = v;
  __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t nowUs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

uint32_t divUp(uint64_t a, uint64_t b) { return static_cast<uint32_t>((a + b - 1) / b); }

// ---- RK3588 polled I2C master (rk3399-style controller, adapted from Rk3588Pmic.cpp) ----
enum : uint32_t {
  kCon = 0x00, kClkDiv = 0x04, kMrxAddr = 0x08, kMrxRaddr = 0x0c,
  kMtxCnt = 0x10, kMrxCnt = 0x14, kIen = 0x18, kIpd = 0x1c,
  kTxData = 0x100, kRxData = 0x200,
};
enum : uint32_t {
  kConEn = 1u << 0, kConStart = 1u << 3, kConStop = 1u << 4,
  kConLastAck = 1u << 5, kConActAck = 1u << 6,
  kModeTx = 0, kModeTrx = 1, kModeRx = 2,
  kIntMbtf = 1u << 2, kIntMbrf = 1u << 3, kIntStart = 1u << 4,
  kIntStop = 1u << 5, kIntNak = 1u << 6, kIntAll = 0x7f,
};
constexpr unsigned kI2cFifo = 32;

struct RkI2c {
  uint64_t phys = 0;
  uint32_t targetKhz = 100;
  uint32_t srcClkHz = 100000000u;
  volatile uint32_t *base = nullptr;
  IOLock *lock = nullptr;
  uint32_t cfg = 0;
  bool ready = false;
  static constexpr uint64_t kTimeoutUs = 50000;

  bool init(uint64_t p, uint32_t khz, uint32_t clkHz = 100000000u) {
    if (ready) return true;
    phys = p;
    targetKhz = khz;
    srcClkHz = clkHz ? clkHz : 100000000u;
    if (!lock) lock = IOLockAlloc();
    if (!base) base = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(p), 0x1000));
    ready = (lock != nullptr && base != nullptr);
    return ready;
  }

  void disable() {
    wr32(base, kIen, 0);
    wr32(base, kIpd, kIntAll);
    wr32(base, kCon, 0);
  }

  void setSpeed(bool force) {
    const bool fastMode = targetKhz > 100u;
    cfg = (1u << 8) | (fastMode ? 0u : (1u << 12));  // SDA_CFG(1) | STA_CFG(1 for <=100 kHz)
    if (!force && rd32(base, kClkDiv) != 0) return;
    const uint64_t rateKhz = srcClkHz / 1000u;
    const uint64_t sclKhz = targetKhz;
    const uint32_t minTotal = divUp(rateKhz, sclKhz * 8u);
    // Use Fast-Mode timings (900/1600 ns) whenever targetKhz > 100, Standard-Mode (5000/5000 ns) for <=100 kHz.
    uint32_t minHigh = divUp(rateKhz * (fastMode ? 900u : 5000u), 8000000ull);
    uint32_t minLow  = divUp(rateKhz * (fastMode ? 1600u : 5000u), 8000000ull);
    if (minHigh < 2) minHigh = 2;
    if (minLow < 2) minLow = 2;
    const uint32_t minHold = minHigh + minLow;
    uint32_t high = minHigh, low = minLow;
    if (minHold < minTotal) {
      const uint32_t extra = minTotal - minHold;
      const uint32_t extraLow = divUp(static_cast<uint64_t>(minLow) * extra, minHold);
      low = minLow + extraLow;
      high = minHigh + (extra - extraLow);
    }
    if (high > 0) high--;
    if (low > 0) low--;
    wr32(base, kClkDiv, (high << 16) | low);
  }

  int waitIpd(uint32_t bit, uint32_t alsoNak) {
    const uint64_t began = nowUs();
    for (;;) {
      const uint32_t ipd = rd32(base, kIpd);
      if ((alsoNak & kIntNak) && (ipd & kIntNak)) {
        wr32(base, kIpd, kIntNak);
        return -2;
      }
      if (ipd & bit) {
        wr32(base, kIpd, bit);
        return 0;
      }
      if (nowUs() - began > kTimeoutUs) return -1;
      IODelay(1);
    }
  }

  int startBit(uint32_t con) {
    wr32(base, kIpd, kIntAll);
    wr32(base, kIen, kIntStart);
    wr32(base, kCon, kConEn | kConStart | cfg | con);
    const int r = waitIpd(kIntStart, 0);
    if (r) return r;
    wr32(base, kCon, kConEn | cfg | con);
    return 0;
  }

  int stopBit() {
    wr32(base, kIpd, kIntAll);
    wr32(base, kCon, kConEn | cfg | kConStop);
    wr32(base, kIen, kIntStop);
    const int r = waitIpd(kIntStop, 0);
    IODelay(1);
    return r;
  }

  int writeRaw(uint8_t chip, const uint8_t *buf, unsigned len) {
    unsigned remain = len + 1;
    bool first = true, next = false;
    while (remain) {
      const unsigned now = remain > kI2cFifo ? kI2cFifo : remain;
      const unsigned words = (now + 3) / 4;
      for (unsigned i = 0; i < words; ++i) {
        uint32_t data = 0;
        for (unsigned j = 0; j < 4; ++j) {
          if (i * 4 + j == now) break;
          if (first && i == 0 && j == 0) data |= static_cast<uint32_t>(chip) << 1;
          else data |= static_cast<uint32_t>(*buf++) << (j * 8);
        }
        wr32(base, kTxData + i * 4, data);
      }
      first = false;
      if (!next) {
        const int r = startBit(kConEn | (kModeTx << 1));
        if (r) return r;
        next = true;
      } else {
        wr32(base, kCon, kConEn | (kModeTx << 1) | cfg);
      }
      wr32(base, kIen, kIntMbtf | kIntNak);
      wr32(base, kMtxCnt, now);
      const int r = waitIpd(kIntMbtf, kIntNak);
      if (r) return r;
      remain -= now;
    }
    return 0;
  }

  // Write register address (1..3 bytes) then repeated-start read arbitrary length (>32 bytes supported).
  int regReadRaw(uint8_t chip, uint8_t reg, uint8_t *buf, unsigned len) {
    wr32(base, kMrxAddr, (1u << 24) | (static_cast<uint32_t>(chip) << 1) | 1u);
    wr32(base, kMrxRaddr, (1u << 24) | static_cast<uint32_t>(reg));
    unsigned remain = len;
    bool chunk = false;
    while (remain) {
      uint32_t con = kConEn;
      unsigned now = remain > kI2cFifo ? kI2cFifo : remain;
      if (remain <= kI2cFifo) con |= kConLastAck;
      if (chunk) {
        con |= (kModeRx << 1);
        wr32(base, kCon, con | cfg);
      } else {
        con |= (kModeTrx << 1);
        const int r = startBit(con);
        if (r) return r;
      }
      wr32(base, kIen, kIntMbrf | kIntNak);
      wr32(base, kMrxCnt, now);
      const int r = waitIpd(kIntMbrf, kIntNak);
      if (r) return r;
      const unsigned words = (now + 3) / 4;
      for (unsigned i = 0; i < words; ++i) {
        const uint32_t data = rd32(base, kRxData + i * 4);
        for (unsigned j = 0; j < 4; ++j) {
          if (i * 4 + j == now) break;
          *buf++ = static_cast<uint8_t>(data >> (j * 8));
        }
      }
      remain -= now;
      chunk = true;
    }
    return 0;
  }

  // Two-phase write-then-repeated-start-read matching Evb10Touch / Rk3588Pmic / edk2 I2cDxe.
  int readAfterWriteRaw(uint8_t chip, uint8_t reg, uint8_t *buf, unsigned len) {
    const int wrRes = writeRaw(chip, &reg, 1);
    if (wrRes) return wrRes;
    wr32(base, kCon, 0);
    wr32(base, kMrxAddr, (1u << 24) | (static_cast<uint32_t>(chip) << 1) | 1u);
    wr32(base, kMrxRaddr, 0);
    unsigned remain = len;
    bool chunk = false;
    while (remain) {
      uint32_t con = kConEn;
      unsigned now = remain > kI2cFifo ? kI2cFifo : remain;
      if (remain <= kI2cFifo) con |= kConLastAck;
      if (chunk) {
        con |= (kModeRx << 1);
        wr32(base, kCon, con | cfg);
      } else {
        con |= (kModeTrx << 1);
        const int r = startBit(con);
        if (r) return r;
      }
      wr32(base, kIen, kIntMbrf | kIntNak);
      wr32(base, kMrxCnt, now);
      const int r = waitIpd(kIntMbrf, kIntNak);
      if (r) return r;
      const unsigned words = (now + 3) / 4;
      for (unsigned i = 0; i < words; ++i) {
        const uint32_t data = rd32(base, kRxData + i * 4);
        for (unsigned j = 0; j < 4; ++j) {
          if (i * 4 + j == now) break;
          *buf++ = static_cast<uint8_t>(data >> (j * 8));
        }
      }
      remain -= now;
      chunk = true;
    }
    return 0;
  }

  int readRegXfer(uint8_t chip, uint8_t reg, uint8_t *buf, unsigned len, bool forceSpeed = false) {
    if (!ready) return -1;
    IOLockLock(lock);
    setSpeed(forceSpeed);
    cfg |= kConActAck;
    const int r = readAfterWriteRaw(chip, reg, buf, len);
    stopBit();
    disable();
    IOLockUnlock(lock);
    return r;
  }

  int readReg(uint8_t chip, uint8_t reg, uint8_t *buf, unsigned len, bool forceSpeed = false) {
    if (!ready) return -1;
    IOLockLock(lock);
    setSpeed(forceSpeed);
    cfg |= kConActAck;
    const int r = regReadRaw(chip, reg, buf, len);
    stopBit();
    disable();
    IOLockUnlock(lock);
    return r;
  }

  int writeReg(uint8_t chip, const uint8_t *buf, unsigned len, bool forceSpeed = false) {
    if (!ready) return -1;
    IOLockLock(lock);
    setSpeed(forceSpeed);
    cfg |= kConActAck;
    const int r = writeRaw(chip, buf, len);
    stopBit();
    disable();
    IOLockUnlock(lock);
    return r;
  }
};

RkI2c gI2c3, gI2c4, gI2c5, gI2c6;
volatile uint32_t *gCru = nullptr;
volatile uint32_t *gPmu1Ioc = nullptr;
volatile uint32_t *gPmu2Ioc = nullptr;
volatile uint32_t *gBusIoc = nullptr;
volatile uint32_t *gGpio0 = nullptr;
volatile uint32_t *gGpio1 = nullptr;
volatile uint32_t *gGpio3 = nullptr;
volatile uint32_t *gSpi2 = nullptr;
volatile uint32_t *gPwm3 = nullptr;
volatile uint32_t *gSaradc = nullptr;
volatile uint32_t *gVccIo6Ioc = nullptr;
volatile uint32_t *gGpio4 = nullptr;
fydetab_backlight::PanelState gPanelState;
IOLock *gBacklightLock = nullptr;
uint32_t gSavedPwmPeriod = fydetab_backlight::kDefaultPeriod;
uint32_t gSavedPwmDuty = fydetab_backlight::kDefaultDuty;
uint32_t gSavedPwmCtrl = 0x0bu;
uint32_t gBacklightLevel = fydetab_backlight::dutyToLevel(fydetab_backlight::kDefaultDuty, fydetab_backlight::kDefaultPeriod);
volatile uint32_t gBacklightBlanked = 0;
volatile uint32_t gShutdownInProgress = 0;
bool gChargeLedsInit = false;

// Color-vision-friendly charge indicator:
//   - actively charging: red LED ON, green LED OFF
//   - full (100%) or unplugged: BOTH LEDs OFF (on/off contrast instead of red/green)
// Logs GPIO3 register readback on init and transitions to confirm physical LED polarity.
void setChargeLeds(bool charging, bool allOff = false, bool logState = true) {
  if (!gGpio3 || !gBusIoc) return;
  if (!allOff && __atomic_load_n(&gShutdownInProgress, __ATOMIC_ACQUIRE) != 0u) return;
  if (!gChargeLedsInit) {
    wr32(gBusIoc, fydetab_backlight::kBusIocGpio3CL, fydetab_backlight::kLedMuxGpio);
    wr32(gGpio3, fydetab_backlight::kGpioSwPortDdrH, fydetab_backlight::kLedDirOut);
    gChargeLedsInit = true;
  }
  const bool red = !allOff && charging;
  const bool green = false;
  wr32(gGpio3, fydetab_backlight::kGpioSwPortDrH, fydetab_backlight::encodeLedDrH(red, green));
  if (logState && !allOff) {
    printf("fydetab-led: chrg=%u red=%u green=%u (mux3cl=%#x ddr_h=%#x dr_h=%#x ext=%#x)\n",
           charging ? 1u : 0u, red ? 1u : 0u, green ? 1u : 0u,
           rd32(gBusIoc, fydetab_backlight::kBusIocGpio3CL),
           rd32(gGpio3, fydetab_backlight::kGpioSwPortDdrH),
           rd32(gGpio3, fydetab_backlight::kGpioSwPortDrH),
           rd32(gGpio3, kGpioExtPort));
  }
}

void ungateCruClock(uint32_t gateId) {
  if (!gCru) return;
  const uint32_t con = gateId / 16u;
  const uint32_t bit = gateId % 16u;
  wr32(gCru, kCruClkGateCon + con * 4u, 1u << (bit + 16u));  // write 0 to gate bit -> ungate
}

void initHardwareClocksAndMux(bool wantI2c4, bool wantI2c5, bool wantI2c6, bool wantI2c3 = false) {
  if (!gCru) gCru = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kCruBase), 0x1000));
  if (!gBusIoc) gBusIoc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kBusIocBase), 0x1000));
  if (wantI2c3) {
    ungateCruClock(170);  // PCLK_I2C3_GATE
    ungateCruClock(178);  // CLK_I2C3_GATE
    if (gBusIoc) {
      wr32(gBusIoc, kBusIocGpio3BH, (0xf000u << 16) | 0x9000u);  // GPIO3_PB7 = func 9 (i2c3m1_scl)
      wr32(gBusIoc, kBusIocGpio3CL, (0x000fu << 16) | 0x0009u);  // GPIO3_PC0 = func 9 (i2c3m1_sda)
    }
    const uint32_t i2c3ClkHz = (gCru && ((rd32(gCru, kCruClkSel38) >> 8) & 1u)) ? 200000000u : 100000000u;
    // LIS2DW12 supports 400 kHz Fast Mode; accelThread falls back to 100 kHz if the probe fails.
    unsigned accelKhz = 400;
    PE_parse_boot_argn("fydetab-accel-khz", &accelKhz, sizeof(accelKhz));
    if (accelKhz < 100u || accelKhz > 400u) accelKhz = 400u;
    gI2c3.init(kI2c3Base, accelKhz, i2c3ClkHz);
  }
  if (wantI2c4) {
    ungateCruClock(171);  // PCLK_I2C4_GATE
    ungateCruClock(179);  // CLK_I2C4_GATE
    if (gBusIoc) {
      wr32(gBusIoc, kBusIocGpio1AL, (0xff00u << 16) | 0x9900u);  // GPIO1_PA2/PA3 = func 9 (i2c4m3)
      wr32(gBusIoc, kBusIocGpio1BH, (0x00ffu << 16) | 0x0000u);  // GPIO1_PB4/PB5 = func 0 (Himax RST/IRQ GPIO)
    }
    // Read CLK_I2C4_SEL (CRU_CLKSEL_CON38 bit 9: 0=100 MHz, 1=200 MHz). Default 400 kHz Fast Mode (overridable via fydetab-touch-khz).
    const uint32_t i2c4ClkHz = (gCru && ((rd32(gCru, kCruClkSel38) >> 9) & 1u)) ? 200000000u : 100000000u;
    unsigned touchKhz = 400;
    PE_parse_boot_argn("fydetab-touch-khz", &touchKhz, sizeof(touchKhz));
    if (touchKhz < 50u || touchKhz > 400u) touchKhz = 400u;
    gI2c4.init(kI2c4Base, touchKhz, i2c4ClkHz);
  }
  if (wantI2c5) {
    ungateCruClock(172);  // PCLK_I2C5_GATE
    ungateCruClock(180);  // CLK_I2C5_GATE
    if (gBusIoc) wr32(gBusIoc, kBusIocGpio1BH, (0xff00u << 16) | 0x9900u);  // GPIO1_PB6/PB7 = func 9 (i2c5m3)
    // 50 kHz assuming 100 MHz clk (yields 50-100 kHz SMBus even if CLK_I2C5_SEL is 200 MHz).
    gI2c5.init(kI2c5Base, 50);
  }
  if (wantI2c6) {
    ungateCruClock(173);  // PCLK_I2C6_GATE
    ungateCruClock(181);  // CLK_I2C6_GATE
    if (gBusIoc) wr32(gBusIoc, kBusIocGpio4BL, (0x00ffu << 16) | 0x0099u);  // GPIO4_PB0/PB1 = func 9 (i2c6m3)
    gI2c6.init(kI2c6Base, 100);
  }
}

// ---- HYM8563 RTC (I2C6 @ 0x51) ----
uint8_t fromBcd(uint8_t v) { return static_cast<uint8_t>((v >> 4) * 10u + (v & 0x0fu)); }
uint8_t toBcd(uint8_t v) { return static_cast<uint8_t>(((v / 10u) << 4) | (v % 10u)); }

uint64_t civilToEpoch(unsigned year, unsigned month, unsigned day, unsigned hour, unsigned min, unsigned sec) {
  const unsigned y = month <= 2 ? year - 1 : year;
  const unsigned m = month <= 2 ? month + 9 : month - 3;
  const uint64_t era = y / 400u;
  const uint64_t yoe = y - era * 400u;
  const uint64_t doy = (153u * m + 2u) / 5u + day - 1u;
  const uint64_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const uint64_t days = era * 146097ull + doe - 719468ull;
  return days * 86400ull + hour * 3600ull + min * 60ull + sec;
}

void epochToCivil(uint64_t secs, unsigned &year, unsigned &month, unsigned &day, unsigned &wday,
                  unsigned &hour, unsigned &min, unsigned &sec) {
  sec = static_cast<unsigned>(secs % 60u);
  secs /= 60u;
  min = static_cast<unsigned>(secs % 60u);
  secs /= 60u;
  hour = static_cast<unsigned>(secs % 24u);
  const uint64_t z = secs / 24u + 719468ull;
  wday = static_cast<unsigned>((secs / 24u + 4u) % 7u);
  const uint64_t era = z / 146097ull;
  const uint64_t doe = z - era * 146097ull;
  const uint64_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
  const uint64_t y = yoe + era * 400ull;
  const uint64_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
  const uint64_t mp = (5u * doy + 2u) / 153u;
  day = static_cast<unsigned>(doy - (153u * mp + 2u) / 5u + 1u);
  month = static_cast<unsigned>(mp < 10u ? mp + 3u : mp - 9u);
  year = static_cast<unsigned>(y + (month <= 2u ? 1u : 0u));
}

int hym8563Read(uint64_t *outSecs) {
  if (!gI2c6.ready) initHardwareClocksAndMux(false, false, true);
  uint8_t b[7] = {};
  if (gI2c6.readReg(kAddrRtc, 0x02, b, sizeof(b)) != 0) return -1;
  if (b[0] & 0x80u) return -2;  // VL (voltage low / clock integrity invalid)
  const unsigned sec = fromBcd(b[0] & 0x7fu);
  const unsigned min = fromBcd(b[1] & 0x7fu);
  const unsigned hour = fromBcd(b[2] & 0x3fu);
  const unsigned day = fromBcd(b[3] & 0x3fu);
  const unsigned month = fromBcd(b[5] & 0x1fu);
  const unsigned year = 2000u + fromBcd(b[6]);
  if (year < 2024 || year > 2099 || month < 1 || month > 12 || day < 1 || day > 31 ||
      hour > 23 || min > 59 || sec > 59) return -3;
  *outSecs = civilToEpoch(year, month, day, hour, min, sec);
  return 0;
}

void hym8563Write(uint64_t secs) {
  if (!gI2c6.ready) initHardwareClocksAndMux(false, false, true);
  unsigned year = 0, month = 0, day = 0, wday = 0, hour = 0, min = 0, sec = 0;
  epochToCivil(secs, year, month, day, wday, hour, min, sec);
  if (year < 2024 || year > 2099) return;
  const uint8_t pkt[8] = {
    0x02,
    static_cast<uint8_t>(toBcd(static_cast<uint8_t>(sec)) & 0x7fu),
    toBcd(static_cast<uint8_t>(min)),
    toBcd(static_cast<uint8_t>(hour)),
    toBcd(static_cast<uint8_t>(day)),
    static_cast<uint8_t>(wday & 7u),
    toBcd(static_cast<uint8_t>(month)),
    toBcd(static_cast<uint8_t>(year - 2000u)),
  };
  (void)gI2c6.writeReg(kAddrRtc, pkt, sizeof(pkt));
}

// ---- Southchip SC8886 / BQ25703A USB-C Charger (I2C6 @ 0x6b, shares bus with HYM8563 RTC) ----
bool sc8886Read16(uint8_t reg, uint16_t *out) {
  if (!gI2c6.ready) initHardwareClocksAndMux(false, false, true);
  uint8_t b[2] = {};
  if (gI2c6.readReg(kAddrSc8886, reg, b, 2, false) != 0) return false;
  *out = static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8));
  return true;
}

// Measure current CPU clock rate (8 dependent adds/iter = 1 cycle each on Cortex-A76/A55).
unsigned measureCurrentCpuMhz(int *outCpu) {
  if (outCpu) *outCpu = cpu_number();
  constexpr uint64_t kIters = 1500000ull;
  uint64_t bestNs = ~0ull;
  for (unsigned run = 0; run < 5; ++run) {
    uint64_t x = 0, n = kIters;
    const uint64_t t0 = mach_absolute_time();
    __asm__ volatile(
        "1:\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "add %0, %0, #1\n\t"
        "subs %1, %1, #1\n\t"
        "b.ne 1b\n\t"
        : "+r"(x), "+r"(n)
        :
        : "cc");
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    if (ns > 0 && ns < bestNs) bestNs = ns;
  }
  if (!bestNs || bestNs == ~0ull) return 0;
  return static_cast<unsigned>((kIters * 8ull * 1000ull) / bestNs);
}

// ---- SBS-1.1 Smart Battery (I2C5 @ 0x0b) -> IOPMPowerSource ----
int gLastSbsErr = 0;

int sbsReadWord(uint8_t cmd, uint16_t *out) {
  uint8_t b[2] = {};
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    // Force proper 50-100 kHz SMBus CLKDIV: UEFI leaves I2C5 CLKDIV at reset garbage 0x0006 (~2 MHz).
    const int r = gI2c5.readReg(kAddrSbs, cmd, b, 2, true);
    gLastSbsErr = r;
    if (r == 0) {
      *out = static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8));
      return 0;
    }
    IODelay(2000);
  }
  return -1;
}

struct SbsReading {
  uint16_t rsoc = 0;       // 0..100 %
  uint16_t voltageMv = 0;
  int16_t currentMa = 0;
  uint16_t remMah = 0;
  uint16_t fullMah = 0;
  uint16_t designMah = 0;
  uint16_t status = 0;
  uint16_t cycles = 0;
  uint16_t temp01K = 2980;
  uint16_t timeToEmpty = 0;
  uint16_t timeToFull = 0;
};

bool sbsPoll(SbsReading &r) {
  if (sbsReadWord(0x0d, &r.rsoc) != 0) return false;
  if (r.rsoc > 100) r.rsoc = 100;
  if (sbsReadWord(0x09, &r.voltageMv) != 0) return false;
  uint16_t cur = 0;
  if (sbsReadWord(0x0a, &cur) == 0) r.currentMa = static_cast<int16_t>(cur);
  (void)sbsReadWord(0x0f, &r.remMah);
  (void)sbsReadWord(0x10, &r.fullMah);
  (void)sbsReadWord(0x18, &r.designMah);
  (void)sbsReadWord(0x16, &r.status);
  (void)sbsReadWord(0x17, &r.cycles);
  (void)sbsReadWord(0x08, &r.temp01K);
  (void)sbsReadWord(0x12, &r.timeToEmpty);
  (void)sbsReadWord(0x13, &r.timeToFull);
  return true;
}

}  // namespace

class FydetabBattery : public IOPMPowerSource {
  OSDeclareDefaultStructors(FydetabBattery)

  const OSSymbol *kRawCur   = nullptr;
  const OSSymbol *kRawMax   = nullptr;
  const OSSymbol *kDesign   = nullptr;
  const OSSymbol *kFull     = nullptr;
  const OSSymbol *kInstAmp  = nullptr;
  const OSSymbol *kTemp     = nullptr;
  const OSSymbol *kRawExt   = nullptr;
  const OSSymbol *kAdapter  = nullptr;

 public:
  bool init() override {
    if (!IOPMPowerSource::init()) return false;
    kRawCur  = OSSymbol::withCString("AppleRawCurrentCapacity");
    kRawMax  = OSSymbol::withCString("AppleRawMaxCapacity");
    kDesign  = OSSymbol::withCString("DesignCapacity");
    kFull    = OSSymbol::withCString("FullyCharged");
    kInstAmp = OSSymbol::withCString("InstantAmperage");
    kTemp    = OSSymbol::withCString("Temperature");
    kRawExt  = OSSymbol::withCString("AppleRawExternalConnected");
    kAdapter = OSSymbol::withCString("AdapterDetails");
    return true;
  }

  void apply(const SbsReading &r, bool scOk, uint16_t scStatus, bool *outExt = nullptr, bool *outChrg = nullptr) {
    const bool sbsDischarging = (r.status & 0x0040u) != 0;
    const bool full = (r.status & 0x0020u) != 0 || r.rsoc >= 100;
    // SC8886 ChargerStatus (reg 0x20/0x21): bit 15 = AC_STAT, bit 10 = IN_FCHRG, bit 9 = IN_PCHRG.
    const bool scAc = scOk && ((scStatus & 0x8000u) != 0);
    const bool scChrg = scOk && ((scStatus & 0x0600u) != 0);
    const bool external = scOk ? (scAc || r.currentMa > 0) : (!sbsDischarging || r.currentMa > 0);
    const bool charging = external && !full && (scChrg || r.currentMa > 0 || !sbsDischarging || scAc);
    if (outExt) *outExt = external;
    if (outChrg) *outChrg = charging;

    setBatteryInstalled(true);
    setExternalConnected(external);
    setExternalChargeCapable(external);
    setIsCharging(charging);
    setCurrentCapacity(r.rsoc);
    setMaxCapacity(100);
    setVoltage(r.voltageMv);
    setAmperage(r.currentMa);
    setCycleCount(r.cycles);
    setAtWarnLevel(!external && r.rsoc <= 15);
    setAtCriticalLevel(!external && r.rsoc <= 5);
    const int remMin = charging ? (r.timeToFull != 0xffff ? r.timeToFull : -1)
                                : (r.timeToEmpty != 0xffff ? r.timeToEmpty : -1);
    setTimeRemaining(remMin);

    auto setNum = [&](const OSSymbol *key, uint64_t v) {
      if (!key) return;
      if (OSNumber *n = OSNumber::withNumber(v, 32)) {
        setPSProperty(key, n);
        n->release();
      }
    };
    setNum(kRawCur, r.remMah ? r.remMah : r.rsoc * 50u);
    setNum(kRawMax, r.fullMah ? r.fullMah : 5000u);
    setNum(kDesign, r.designMah ? r.designMah : (r.fullMah ? r.fullMah : 5000u));
    setNum(kInstAmp, static_cast<uint64_t>(static_cast<int64_t>(r.currentMa)));
    setNum(kTemp, r.temp01K);
    if (kFull) setPSProperty(kFull, full ? kOSBooleanTrue : kOSBooleanFalse);
    if (kRawExt) setPSProperty(kRawExt, external ? kOSBooleanTrue : kOSBooleanFalse);
    if (kAdapter) {
      if (OSDictionary *ad = OSDictionary::withCapacity(6)) {
        if (external) {
          auto putN = [&](const char *k, uint64_t v) {
            if (OSNumber *n = OSNumber::withNumber(v, 32)) {
              ad->setObject(k, n);
              n->release();
            }
          };
          putN("Watts", 45);
          putN("Current", 3000);
          putN("Voltage", 15000);
          putN("FamilyCode", 0xe000400au);
          putN("AdapterID", 1);
          ad->setObject("IsWireless", kOSBooleanFalse);
        }
        setPSProperty(kAdapter, ad);
        ad->release();
      }
    }
    updateStatus();
  }
};

OSDefineMetaClassAndStructors(FydetabBattery, IOPMPowerSource)

namespace {

FydetabBattery *gBattery = nullptr;

void batteryThread(void *, wait_result_t) {
  initHardwareClocksAndMux(false, true, true);
  int probedCpu = -1;
  const unsigned cpuMhz = measureCurrentCpuMhz(&probedCpu);
  printf("fydetab-power: cpu%d measured %u MHz\n", probedCpu, cpuMhz);

  uint16_t scId = 0, scSt = 0;
  bool scOk = sc8886Read16(0x20, &scSt);
  (void)sc8886Read16(0x2e, &scId);
  if (scOk) {
    printf("fydetab-power: sc8886 @ I2C6 0x6b online: id=%#04x status=%#04x (ac=%u fchrg=%u pchrg=%u)\n",
           scId, scSt, (scSt >> 15) & 1u, (scSt >> 10) & 1u, (scSt >> 9) & 1u);
  } else {
    printf("fydetab-power: sc8886 @ I2C6 0x6b unavailable\n");
  }

  SbsReading first;
  bool ok = false;
  for (unsigned attempt = 0; attempt < 5; ++attempt) {
    if (sbsPoll(first)) { ok = true; break; }
    IOSleep(100);
  }
  if (!ok) {
    printf("fydetab-power: sbs-battery @ I2C5 0x0b did not respond (err=%d CLKDIV=%#x IPD=%#x)\n",
           gLastSbsErr, gI2c5.base ? rd32(gI2c5.base, kClkDiv) : 0u, gI2c5.base ? rd32(gI2c5.base, kIpd) : 0u);
    return;
  }
  printf("fydetab-power: sbs-battery online: %u%% %u mV %d mA (%u/%u mAh, status=%#x, cycles=%u)\n",
         first.rsoc, first.voltageMv, first.currentMa, first.remMah, first.fullMah, first.status, first.cycles);

  gBattery = new FydetabBattery;
  IOService *provider = IOService::getPlatform();
  if (!provider) provider = IOService::getResourceService();
  if (!gBattery || !provider || !gBattery->init() || !gBattery->attach(provider) || !gBattery->start(provider)) {
    printf("fydetab-power: failed to attach FydetabBattery IOPMPowerSource\n");
    if (gBattery) { gBattery->release(); gBattery = nullptr; }
    return;
  }
  bool prevExt = false, prevChrg = false;
  uint16_t prevSc = scSt;
  gBattery->apply(first, scOk, scSt, &prevExt, &prevChrg);
  setChargeLeds(prevChrg);
  gBattery->registerService();

  unsigned logEvery = 0;
  for (;;) {
    IOSleep(2000);
    SbsReading cur;
    uint16_t curSc = 0;
    const bool curScOk = sc8886Read16(0x20, &curSc);
    if (sbsPoll(cur)) {
      bool ext = false, chrg = false;
      gBattery->apply(cur, curScOk, curSc, &ext, &chrg);
      if (chrg != prevChrg) setChargeLeds(chrg);
      const bool changed = (ext != prevExt) || (chrg != prevChrg) || (curScOk && curSc != prevSc);
      if (changed || (++logEvery % 30u) == 0u) {
        prevExt = ext;
        prevChrg = chrg;
        if (curScOk) prevSc = curSc;
        printf("fydetab-power: battery %u%% %u mV %d mA sbs=%#x sc=%#x ext=%u chrg=%u\n",
               cur.rsoc, cur.voltageMv, cur.currentMa, cur.status, curScOk ? curSc : 0xffffu,
               ext ? 1u : 0u, chrg ? 1u : 0u);
      }
    }
  }
}

// ---- Himax HX83121A Touchscreen (I2C4 @ 0x48, GPIO1_PB5 IRQ low, GPIO1_PB4 RST high) ----
// UEFI holds TP_RST low through the DCS table and raises it only after DSI
// VIDEO_MODE. boot-8 released the master first: the 1s slave handshake
// watchdog fired during init (rst=0x10, eb0=1, slot 0x0a, excp 0xec).
// boot-11 already has FydeOS LP2HS (0x8dd26) and a pin-only retry, and eb0
// stayed 1. The untested combination is Linux hx83121a_sense_off (TCON
// 0x80020020 only, not ADC 0x80020094) plus himax_mcu_power_on_init, which
// is what himax_tp runs after the panel is already scanning. Then read 0x30.
constexpr int kPanelW = 1600;
constexpr int kPanelH = 2560;
constexpr unsigned kMaxFingers = 10;

bool hxBusWriteByte(uint8_t cmd, uint8_t val) {
  const uint8_t pkt[2] = {cmd, val};
  return gI2c4.writeReg(kAddrHimax, pkt, sizeof(pkt), true) == 0;
}

bool hxBusRead(uint8_t cmd, uint8_t *buf, unsigned len, bool forceSpeed = true) {
  return gI2c4.readRegXfer(kAddrHimax, cmd, buf, len, forceSpeed) == 0;
}

bool hxBurstEnable(uint8_t autoAdd4) {
  return hxBusWriteByte(0x13, 0x31) &&
         hxBusWriteByte(0x0d, static_cast<uint8_t>(0x12u | autoAdd4));
}

bool hxRegWrite(uint32_t addr, uint32_t val) {
  if (!hxBurstEnable(0)) return false;
  const uint8_t pkt[9] = {
    0x00,
    static_cast<uint8_t>(addr & 0xffu),
    static_cast<uint8_t>((addr >> 8) & 0xffu),
    static_cast<uint8_t>((addr >> 16) & 0xffu),
    static_cast<uint8_t>((addr >> 24) & 0xffu),
    static_cast<uint8_t>(val & 0xffu),
    static_cast<uint8_t>((val >> 8) & 0xffu),
    static_cast<uint8_t>((val >> 16) & 0xffu),
    static_cast<uint8_t>((val >> 24) & 0xffu),
  };
  return gI2c4.writeReg(kAddrHimax, pkt, sizeof(pkt), true) == 0;
}

bool hxRegRead(uint32_t addr, uint32_t *out) {
  if (!hxBurstEnable(0)) return false;
  const uint8_t apkt[5] = {
    0x00,
    static_cast<uint8_t>(addr & 0xffu),
    static_cast<uint8_t>((addr >> 8) & 0xffu),
    static_cast<uint8_t>((addr >> 16) & 0xffu),
    static_cast<uint8_t>((addr >> 24) & 0xffu),
  };
  uint8_t d[4] = {};
  if (gI2c4.writeReg(kAddrHimax, apkt, sizeof(apkt), true) != 0) return false;
  if (!hxBusWriteByte(0x0c, 0x00)) return false;
  if (!hxBusRead(0x08, d, 4, true)) return false;
  *out = static_cast<uint32_t>(d[0]) | (static_cast<uint32_t>(d[1]) << 8) |
         (static_cast<uint32_t>(d[2]) << 16) | (static_cast<uint32_t>(d[3]) << 24);
  return true;
}

bool himaxReadStack(uint8_t *buf, unsigned len, bool forceSpeed = false) {
  return hxBusRead(0x30, buf, len, forceSpeed);
}

bool isHimaxException(const uint8_t *buf, unsigned coordLen) {
  const uint8_t first = buf[0];
  if (first != 0xebu && first != 0xecu && first != 0xedu && first != 0xeeu) return false;
  for (unsigned i = 1; i < coordLen; ++i) {
    if (buf[i] != first) return false;
  }
  return true;
}

void himaxPulseReset(unsigned lowMs, unsigned highMs) {
  if (!gGpio1) return;
  // Electrical low resets the master. Linux RST_LOW is 5 ms and RST_HIGH is
  // 50 ms (HX_ZERO_FLASH is off). hx83121a_sense_off's own retry is 20/50.
  wr32(gGpio1, kGpioSwportDrL, (1u << (12 + 16)));
  wr32(gGpio1, kGpioSwportDdrL, (1u << (12 + 16)) | (1u << 12) | (1u << (13 + 16)));
  IOSleep(lowMs);
  wr32(gGpio1, kGpioSwportDrL, (1u << (12 + 16)) | (1u << 12));
  IOSleep(highMs);
}

// Stop the firmware and enter safe mode. boot-12 ran hx83121a_sense_off
// (TCON 0x80020020 only): safe mode 0x0C, reload 0x72c0, eb0 stayed 1.
// Linux chip detect calls hx83121_sense_off first, which also pulses ADC
// 0x80020094 0 then 1. That step has not run on top of the matched LP2HS.
bool hx83121aSenseOff() {
  uint32_t ctrl = 0xffffffffu;
  for (unsigned cnt = 0; cnt < 35; ++cnt) {
    const uint32_t b = ctrl & 0xffu;
    if (cnt == 0 || (b != 0xA5u && b != 0x00u && b != 0x87u)) {
      if (!hxRegWrite(0x9000005cu, 0xA5u)) return false;
    }
    IOSleep(10);
    uint32_t st = 0;
    if (!hxRegRead(0x900000a8u, &st)) return false;
    if ((st & 0xffu) != 0x05u) break;
    if (!hxRegRead(0x9000005cu, &ctrl)) return false;
    if ((ctrl & 0xffu) == 0x87u) break;
  }
  for (unsigned cnt = 0; cnt < 6; ++cnt) {
    if (!hxBusWriteByte(0x31, 0x27)) return false;
    if (!hxBusWriteByte(0x32, 0x95)) return false;
    uint32_t st = 0;
    if (!hxRegRead(0x900000a8u, &st)) return false;
    printf("fydetab-touch: linux-reinit safe st=%#x try=%u\n", st, cnt);
    if ((st & 0xffu) == 0x0Cu) {
      if (!hxRegWrite(0x80020020u, 0)) return false;
      IODelay(1000);
      if (!hxRegWrite(0x80020094u, 0)) return false;
      IODelay(1000);
      if (!hxRegWrite(0x80020094u, 1u)) return false;
      printf("fydetab-touch: linux-detect tcon+adc reset\n");
      return true;
    }
    IOSleep(5);
    himaxPulseReset(20, 50);
  }
  return false;
}

void hxInterfaceOn();

// himax_mcu_power_on_init + hx83121a_sense_on(0): clear the scan setup,
// drop the firmware-stop bit, pin-reset, then wait for reload 0x000072C0.
bool hx83121aPowerOnInit() {
  const bool wr = hxRegWrite(0x100072ecu, 0) &&
                   hxRegWrite(0x10007f04u, 0) &&
                   hxRegWrite(0x10007294u, 1u) &&
                   hxRegWrite(0x100072c0u, 0);
  hxInterfaceOn();
  const bool clr = hxRegWrite(0x9000005cu, 0);
  IOSleep(10);
  himaxPulseReset(5, 50);
  uint32_t rel = 0xffffffffu;
  for (unsigned i = 0; i < 30; ++i) {
    if (hxRegRead(0x100072c0u, &rel) && rel == 0x000072c0u) break;
    IOSleep(10);
  }
  printf("fydetab-touch: linux-reinit reload=%#x wr=%u clr=%u\n",
         rel, wr ? 1u : 0u, clr ? 1u : 0u);
  return wr && clr && rel == 0x000072c0u;
}

// himax_resume_proc -> _ap_notify_fw_sus(0): 0x10007FD0 = 0 leaves LPWUG.
bool hxNotifyAwake() {
  return hxRegWrite(0x10007fd0u, 0x00000000u);
}

uint32_t hxWaitDisplayOn() {
  uint32_t eb0 = 0xffffffffu;
  // Master waits up to 1.0 s for the slave handshake. Poll past that window.
  for (unsigned i = 0; i < 150; ++i) {
    if (hxRegRead(0x20017eb0u, &eb0) && (eb0 & 0xffu) == 4u) return eb0;
    IOSleep(10);
  }
  return eb0;
}

void hxInterfaceOn() {
  uint8_t tmp[4] = {};
  (void)hxBusRead(0x08, tmp, 4, true);
  for (unsigned cnt = 0; cnt < 10; ++cnt) {
    (void)hxBusWriteByte(0x13, 0x31);
    (void)hxBusWriteByte(0x0d, 0x12);
    uint8_t r13 = 0, r0d = 0;
    if (hxBusRead(0x13, &r13, 1, true) && hxBusRead(0x0d, &r0d, 1, true) &&
        r13 == 0x31u && r0d == 0x12u) {
      break;
    }
    IODelay(1100);
  }
}

void hxReadDiagRegs(uint32_t *state, uint32_t *reload, uint32_t *dbgMsg, uint32_t *ddSt, uint32_t *rstEvt) {
  if (state)  { *state = 0xffffffffu;  (void)hxRegRead(0x900000a8u, state); }
  if (reload) { *reload = 0xffffffffu; (void)hxRegRead(0x100072c0u, reload); }
  if (dbgMsg) { *dbgMsg = 0xffffffffu; (void)hxRegRead(0x10007f40u, dbgMsg); }
  if (ddSt)   { *ddSt = 0xffffffffu;   (void)hxRegRead(0x900000e8u, ddSt); }
  if (rstEvt) { *rstEvt = 0xffffffffu; (void)hxRegRead(0x900000e4u, rstEvt); }
}

void hxReadTraceRegs(uint32_t *casc, uint32_t *cp, uint32_t *f4, uint32_t *f8, uint32_t *fc) {
  if (casc) { *casc = 0xffffffffu; (void)hxRegRead(0x900000ecu, casc); }
  if (cp)   { *cp = 0xffffffffu;   (void)hxRegRead(0x900000f0u, cp); }
  if (f4)   { *f4 = 0xffffffffu;   (void)hxRegRead(0x900000f4u, f4); }
  if (f8)   { *f8 = 0xffffffffu;   (void)hxRegRead(0x900000f8u, f8); }
  if (fc)   { *fc = 0xffffffffu;   (void)hxRegRead(0x900000fcu, fc); }
}

// Read-only 1:1 hardware telemetry vs FydeOS (HX83121A FW/TCON/IRQ/DDIC + RK3588 CRU/VOP2/DSI0/DCPHY0).
void hxLogExtendedDiag(const char *tag, bool includeSocDisplay) {
  uint32_t a0 = 0xffffffffu, c4 = 0xffffffffu, tcon0 = 0xffffffffu, tcon1 = 0xffffffffu;
  uint32_t dbg224 = 0xffffffffu, c6010 = 0xffffffffu, i7000c = 0xffffffffu, i78008 = 0xffffffffu;
  uint32_t e7b0_4 = 0xffffffffu, e7b0_8 = 0xffffffffu, e7b1_4 = 0xffffffffu, e7b1_8 = 0xffffffffu;
  uint32_t e7b2_4 = 0xffffffffu, e7b2_8 = 0xffffffffu;
  uint32_t s4c = 0xffffffffu, s50 = 0xffffffffu, s54 = 0xffffffffu, s58 = 0xffffffffu;
  (void)hxRegRead(0x900000a0u, &a0);
  (void)hxRegRead(0x900000c4u, &c4);
  (void)hxRegRead(0x800205f0u, &tcon0);
  IOSleep(20);
  (void)hxRegRead(0x800205f0u, &tcon1);
  (void)hxRegRead(0x80021224u, &dbg224);
  (void)hxRegRead(0x80060010u, &c6010);
  (void)hxRegRead(0x9007000cu, &i7000c);
  (void)hxRegRead(0x90078008u, &i78008);
  (void)hxRegRead(0x300e7004u, &e7b0_4);
  (void)hxRegRead(0x300e7008u, &e7b0_8);
  (void)hxRegRead(0x300e7404u, &e7b1_4);
  (void)hxRegRead(0x300e7408u, &e7b1_8);
  (void)hxRegRead(0x300e7804u, &e7b2_4);
  (void)hxRegRead(0x300e7808u, &e7b2_8);
  (void)hxRegRead(0x10007c4cu, &s4c);
  (void)hxRegRead(0x10007c50u, &s50);
  (void)hxRegRead(0x10007c54u, &s54);
  (void)hxRegRead(0x10007c58u, &s58);
  printf("fydetab-touch: %s ahb a0=%#x c4=%#x tcon5f0=%#x->%#x dbg224=%#x c6010=%#x i70=%#x i78=%#x\n",
         tag, a0, c4, tcon0, tcon1, dbg224, c6010, i7000c, i78008);
  printf("fydetab-touch: %s e7 b0=%#x/%#x b1=%#x/%#x b2=%#x/%#x tmr=%#x/%#x/%#x/%#x\n",
         tag, e7b0_4, e7b0_8, e7b1_4, e7b1_8, e7b2_4, e7b2_8, s4c, s50, s54, s58);

  // Firmware main-loop handshake flags (0x20017dxx / 0x10007bxx) & IRQ controllers (0x900200xx / 0x900a00xx)
  uint32_t m78 = 0xffffffffu, m80 = 0xffffffffu, m88 = 0xffffffffu, ma8 = 0xffffffffu;
  uint32_t mb4 = 0xffffffffu, mc4 = 0xffffffffu, mdc = 0xffffffffu, meb0 = 0xffffffffu;
  uint32_t mf48 = 0xffffffffu, mf54 = 0xffffffffu, mf58 = 0xffffffffu, dbb0 = 0xffffffffu;
  uint32_t db74 = 0xffffffffu, db78 = 0xffffffffu;
  (void)hxRegRead(0x20017d78u, &m78);
  (void)hxRegRead(0x20017d80u, &m80);
  (void)hxRegRead(0x20017d88u, &m88);
  (void)hxRegRead(0x20017da8u, &ma8);
  (void)hxRegRead(0x20017db4u, &mb4);
  (void)hxRegRead(0x20017dc4u, &mc4);
  (void)hxRegRead(0x20017ddcu, &mdc);
  (void)hxRegRead(0x20017eb0u, &meb0);
  (void)hxRegRead(0x20017f48u, &mf48);
  (void)hxRegRead(0x20017f54u, &mf54);
  (void)hxRegRead(0x20017f58u, &mf58);
  (void)hxRegRead(0x10007bb0u, &dbb0);
  (void)hxRegRead(0x10007b74u, &db74);
  (void)hxRegRead(0x10007b78u, &db78);
  printf("fydetab-touch: %s fwram d78=%#x d80=%#x d88=%#x da8=%#x db4=%#x dc4=%#x ddc=%#x eb0=%#x f48=%#x f54=%#x f58=%#x bb0=%#x b74=%#x/%#x\n",
         tag, m78, m80, m88, ma8, mb4, mc4, mdc, meb0, mf48, mf54, mf58, dbb0, db74, db78);

  uint32_t i92[6] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
  uint32_t i9a[5] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
  uint32_t tc620 = 0xffffffffu, tc654 = 0xffffffffu, tce00 = 0xffffffffu, tce04 = 0xffffffffu;
  for (unsigned k = 0; k < 6; ++k) (void)hxRegRead(0x90020000u + k * 4u, &i92[k]);
  for (unsigned k = 0; k < 5; ++k) (void)hxRegRead(0x900a0000u + k * 4u, &i9a[k]);
  (void)hxRegRead(0x80020620u, &tc620);
  (void)hxRegRead(0x80020654u, &tc654);
  (void)hxRegRead(0x80020e00u, &tce00);
  (void)hxRegRead(0x80020e04u, &tce04);
  printf("fydetab-touch: %s irq 9002=%#x/%#x/%#x/%#x/%#x/%#x 900a=%#x/%#x/%#x/%#x/%#x tc=%#x/%#x/%#x/%#x\n",
         tag, i92[0], i92[1], i92[2], i92[3], i92[4], i92[5],
         i9a[0], i9a[1], i9a[2], i9a[3], i9a[4], tc620, tc654, tce00, tce04);

  // Rapid 8-sample trace across ~24 ms (>1 full 60 Hz frame): TCON slot (0x80020e08), dbg224, e20, 90020010.
  uint32_t sl[8] = {}, d2[8] = {}, e2[8] = {}, s10[8] = {};
  for (unsigned k = 0; k < 8; ++k) {
    (void)hxRegRead(0x80020e08u, &sl[k]);
    (void)hxRegRead(0x80021224u, &d2[k]);
    (void)hxRegRead(0x80020e20u, &e2[k]);
    (void)hxRegRead(0x90020010u, &s10[k]);
    if (k + 1 < 8) IOSleep(3);
  }
  printf("fydetab-touch: %s slots %02x/%02x/%#x/%#x | %02x/%02x/%#x/%#x | %02x/%02x/%#x/%#x | %02x/%02x/%#x/%#x\n",
         tag,
         sl[0] & 0xffu, d2[0] & 0xffu, e2[0], s10[0],
         sl[1] & 0xffu, d2[1] & 0xffu, e2[1], s10[1],
         sl[2] & 0xffu, d2[2] & 0xffu, e2[2], s10[2],
         sl[3] & 0xffu, d2[3] & 0xffu, e2[3], s10[3]);
  printf("fydetab-touch: %s slot2 %02x/%02x/%#x/%#x | %02x/%02x/%#x/%#x | %02x/%02x/%#x/%#x | %02x/%02x/%#x/%#x\n",
         tag,
         sl[4] & 0xffu, d2[4] & 0xffu, e2[4], s10[4],
         sl[5] & 0xffu, d2[5] & 0xffu, e2[5], s10[5],
         sl[6] & 0xffu, d2[6] & 0xffu, e2[6], s10[6],
         sl[7] & 0xffu, d2[7] & 0xffu, e2[7], s10[7]);

  if (!includeSocDisplay) return;
  uint32_t ddb1 = 0xffffffffu, ddb2 = 0xffffffffu, ddb4 = 0xffffffffu, ddba = 0xffffffffu;
  uint32_t ddbf = 0xffffffffu, ddcb = 0xffffffffu, ddd1 = 0xffffffffu, ddd3 = 0xffffffffu;
  (void)hxRegRead(0x300b1004u, &ddb1);
  (void)hxRegRead(0x300b2004u, &ddb2);
  (void)hxRegRead(0x300b4004u, &ddb4);
  (void)hxRegRead(0x300ba004u, &ddba);
  (void)hxRegRead(0x300bf004u, &ddbf);
  (void)hxRegRead(0x300cb004u, &ddcb);
  (void)hxRegRead(0x300d1004u, &ddd1);
  (void)hxRegRead(0x300d3004u, &ddd3);
  printf("fydetab-touch: %s ddic b1=%#x b2=%#x b4=%#x ba=%#x bf=%#x cb=%#x d1=%#x d3=%#x\n",
         tag, ddb1, ddb2, ddb4, ddba, ddbf, ddcb, ddd1, ddd3);

  static volatile uint32_t *sVop2 = nullptr;
  static volatile uint32_t *sVop2Dsc = nullptr;
  static volatile uint32_t *sDsi0 = nullptr;
  static volatile uint32_t *sVopGrf = nullptr;
  static volatile uint32_t *sDcPhy0 = nullptr;
  static volatile uint32_t *sDcPhy0Grf = nullptr;
  if (!sVop2) sVop2 = reinterpret_cast<volatile uint32_t *>(ml_io_map(0xfdd90000ull, 0x1000));
  if (!sVop2Dsc) sVop2Dsc = reinterpret_cast<volatile uint32_t *>(ml_io_map(0xfdd94000ull, 0x200));
  if (!sDsi0) sDsi0 = reinterpret_cast<volatile uint32_t *>(ml_io_map(0xfde20000ull, 0x400));
  if (!sVopGrf) sVopGrf = reinterpret_cast<volatile uint32_t *>(ml_io_map(0xfd5a4000ull, 0x100));
  if (!sDcPhy0) sDcPhy0 = reinterpret_cast<volatile uint32_t *>(ml_io_map(0xfeda0000ull, 0x800));
  if (!sDcPhy0Grf) sDcPhy0Grf = reinterpret_cast<volatile uint32_t *>(ml_io_map(0xfd5e8000ull, 0x100));
  if (gCru && sVop2 && sVop2Dsc && sDsi0 && sVopGrf && sDcPhy0 && sDcPhy0Grf) {
    printf("fydetab-touch: %s soc v0pll=%#x/%#x/%#x/%#x mode00=%#x sel112=%#x vp2=%#x/%#x/%#x/%#x dsc0=%#x/%#x/%#x vopgrf=%#x/%#x\n",
           tag,
           rd32(gCru, 0x160), rd32(gCru, 0x164), rd32(gCru, 0x168), rd32(gCru, 0x178),
           rd32(gCru, 0x280), rd32(gCru, 0x4c0),
           rd32(sVop2, 0xe00), rd32(sVop2, 0xe0c), rd32(sVop2, 0xe48), rd32(sVop2, 0xe50),
           rd32(sVop2, 0x200), rd32(sVop2, 0x20c), rd32(sVop2Dsc, 0x0a0),
           rd32(sVopGrf, 0x000), rd32(sVopGrf, 0x008));
    printf("fydetab-touch: %s dsi0 mst=%#x core=%#x mode=%#x clk=%#x gen=%#x lp2hs=%#x hs2lp=%#x ipir=%#x sysr=%#x vidtx=%#x col=%#x pix=%#x hline=%#x\n",
           tag,
           rd32(sDsi0, 0x01c), rd32(sDsi0, 0x020), rd32(sDsi0, 0x100), rd32(sDsi0, 0x104),
           rd32(sDsi0, 0x200), rd32(sDsi0, 0x10c), rd32(sDsi0, 0x114), rd32(sDsi0, 0x134),
           rd32(sDsi0, 0x13c), rd32(sDsi0, 0x20c), rd32(sDsi0, 0x300), rd32(sDsi0, 0x344),
           rd32(sDsi0, 0x31c));
    printf("fydetab-touch: %s dcphy0 pll=%#x/%#x/%#x/%#x mc=%#x/%#x/%#x/%#x/%#x md0=%#x/%#x/%#x/%#x grf=%#x\n",
           tag,
           rd32(sDcPhy0, 0x100), rd32(sDcPhy0, 0x104), rd32(sDcPhy0, 0x108), rd32(sDcPhy0, 0x140),
           rd32(sDcPhy0, 0x300), rd32(sDcPhy0, 0x330), rd32(sDcPhy0, 0x334), rd32(sDcPhy0, 0x338), rd32(sDcPhy0, 0x33c),
           rd32(sDcPhy0, 0x400), rd32(sDcPhy0, 0x430), rd32(sDcPhy0, 0x434), rd32(sDcPhy0, 0x438),
           rd32(sDcPhy0Grf, 0x000));
  }
}

bool himaxChecksumOk(const uint8_t *buf, unsigned len) {
  uint32_t sum = 0;
  unsigned zeros = 0;
  for (unsigned i = 0; i < len; ++i) {
    sum += buf[i];
    if (buf[i] == 0) ++zeros;
  }
  return (sum & 0xffu) == 0 && zeros < len;
}

void publishTouch(unsigned count, const int ids[kMaxFingers], const int xs[kMaxFingers], const int ys[kMaxFingers]) {
  const uint32_t seq = native_touch_seq;
  native_touch_seq = seq + 1;
  __asm__ volatile("dmb ish" ::: "memory");
  native_touch_count = count;
  for (unsigned i = 0; i < count && i < kMaxFingers; ++i) {
    native_touch_ids[i] = ids[i];
    native_touch_xs[i]  = xs[i];
    native_touch_ys[i]  = ys[i];
  }
  __asm__ volatile("dmb ish" ::: "memory");
  native_touch_seq = seq + 2;
  void (*sink)(void *) = gTouchSink;
  void *ctx = gTouchSinkCtx;
  if (sink) sink(ctx);
}

void touchThread(void *, wait_result_t) {
  // Preload TP_RST high before the IOMUX switch. Switching GPIO1_B4 to GPIO while
  // the data register is low is another reset, after display-on.
  if (!gGpio1) gGpio1 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kGpio1Base), 0x100));
  if (!gGpio1) return;
  wr32(gGpio1, kGpioSwportDrL,  (1u << (12 + 16)) | (1u << 12));
  wr32(gGpio1, kGpioSwportDdrL, (1u << (12 + 16)) | (1u << 12) | (1u << (13 + 16)));
  initHardwareClocksAndMux(true, false, false);
  if (!gI2c4.ready) return;

  // Wait up to 4 s for NativeHidInput (and VOP2/DSI) to settle before initializing TDDI,
  // mirroring FydeOS 99-install-himax-mod.rules waiting for GPU/display bring-up.
  for (unsigned wait = 0; wait < 80 && gTouchSink == nullptr; ++wait) IOSleep(50);

  // Keep TP_RST high. Do not pulse it low: UEFI already released the MCU, and a
  // later falling edge drops the display-on handshake.
  wr32(gGpio1, kGpioSwportDrL,  (1u << (12 + 16)) | (1u << 12));
  wr32(gGpio1, kGpioSwportDdrL, (1u << (12 + 16)) | (1u << 12) | (1u << (13 + 16)));

  unsigned touchDiag = 0;
  PE_parse_boot_argn("fydetab-touch-diag", &touchDiag, sizeof(touchDiag));

  {
    const uint32_t preDr = rd32(gGpio1, kGpioSwportDrL);
    const uint32_t preDdr = rd32(gGpio1, kGpioSwportDdrL);
    const uint32_t preExt = rd32(gGpio1, kGpioExtPort);
    uint8_t preAckByte = 0;
    bool preAck = hxBusRead(0x13, &preAckByte, 1, true);
    if (!preAck && gI2c4.targetKhz > 100u) {
      printf("fydetab-touch: no ACK at %u kHz, falling back to 100 kHz\n", gI2c4.targetKhz);
      gI2c4.targetKhz = 100u;
      preAck = hxBusRead(0x13, &preAckByte, 1, true);
    }
    if (preAck) {
      uint32_t ps = 0, pr = 0, pd = 0, pdd = 0, pre = 0;
      uint32_t pec = 0, pf0 = 0, pf4 = 0, pf8 = 0, pfc = 0;
      hxReadDiagRegs(&ps, &pr, &pd, &pdd, &pre);
      hxReadTraceRegs(&pec, &pf0, &pf4, &pf8, &pfc);
      printf("fydetab-touch: attach %ukHz ack=1 dr=%#x ddr=%#x ext=%#x st=%#x rel=%#x dbg=%#x dd=%#x rst=%#x ec=%#x f0=%#x f4=%#x f8=%#x fc=%#x\n",
             gI2c4.targetKhz, preDr, preDdr, preExt, ps, pr, pd, pdd, pre, pec, pf0, pf4, pf8, pfc);
    } else {
      printf("fydetab-touch: attach ack=0 dr=%#x ddr=%#x ext=%#x\n", preDr, preDdr, preExt);
      printf("fydetab-touch: Himax @ I2C4 0x48 did not ACK (CLK=%uMHz CLKDIV=%#x EXT=%#x)\n",
             gI2c4.srcClkHz / 1000000u, rd32(gI2c4.base, kClkDiv), rd32(gGpio1, kGpioExtPort));
      return;
    }
  }

  hxInterfaceOn();
  (void)hxNotifyAwake();
  uint32_t eb0 = hxWaitDisplayOn();
  printf("fydetab-touch: display-on eb0=%#x %s\n", eb0, (eb0 & 0xffu) == 4u ? "ok" : "STUCK");
  if ((eb0 & 0xffu) != 4u) {
    // Video is already scanning and LP2HS matches FydeOS. Pin-only reset left
    // eb0 at 1 (boot-11). Run the Linux post-display sequence once.
    printf("fydetab-touch: linux-reinit sense-off + power-on-init\n");
    const bool off = hx83121aSenseOff();
    printf("fydetab-touch: linux-reinit sense-off %s\n", off ? "ok" : "FAIL");
    if (off) (void)hx83121aPowerOnInit();
    hxInterfaceOn();
    (void)hxNotifyAwake();
    eb0 = hxWaitDisplayOn();
    printf("fydetab-touch: linux-reinit eb0=%#x %s\n", eb0, (eb0 & 0xffu) == 4u ? "ok" : "STUCK");
  }

  uint32_t state = 0, reload = 0xffffffffu, dbgMsg = 0, ddSt = 0, rstEvt = 0;
  uint32_t fwVer = 0xffffffffu, cfgVer = 0xffffffffu, cidVer = 0xffffffffu;
  hxReadDiagRegs(&state, &reload, &dbgMsg, &ddSt, &rstEvt);
  (void)hxRegRead(0x10007004u, &fwVer);
  (void)hxRegRead(0x10007084u, &cfgVer);
  (void)hxRegRead(0x10007000u, &cidVer);
  printf("fydetab-touch: ready %ukHz st=%#x rel=%#x fw=%#x cfg=%#x cid=%#x dbg=%#x dd=%#x rst=%#x irq=%u\n",
         gI2c4.targetKhz, state, reload, fwVer, cfgVer, cidVer, dbgMsg, ddSt, rstEvt,
         (rd32(gGpio1, kGpioExtPort) >> 13) & 1u);
  const bool verboseDiag = (touchDiag != 0) || ((eb0 & 0xffu) != 4u);
  if (verboseDiag) {
    uint32_t casc = 0, cpReg = 0, f4Reg = 0, f8Reg = 0, fcReg = 0;
    hxReadTraceRegs(&casc, &cpReg, &f4Reg, &f8Reg, &fcReg);
    printf("fydetab-touch: trace0 ec=%#x f0=%#x f4=%#x f8=%#x fc=%#x\n",
           casc, cpReg, f4Reg, f8Reg, fcReg);
    hxLogExtendedDiag("init", true);
  }

  // Sample live NDS32 firmware step progression (+120/350/700/1000 ms) only in diagnostic/fallback mode.
  const uint64_t readyUs = nowUs();
  static constexpr unsigned kTraceMs[4] = {120, 350, 700, 1000};
  unsigned traceIdx = verboseDiag ? 0u : 4u;

  uint8_t buf[128] = {};
  unsigned active = 0;
  unsigned logged = 0;
  unsigned liftLogged = 0;
  unsigned badLogged = 0;
  unsigned excpCount = 0;
  unsigned irqSeen = 0;
  unsigned loops = 0;
  uint64_t lastTouchUs = 0;
  int strokeX0 = 0, strokeY0 = 0, strokeX1 = 0, strokeY1 = 0;
  bool diagPrinted = false;

  for (;;) {
    ++loops;
    if (active && __atomic_load_n(&native_lid_closed, __ATOMIC_ACQUIRE)) {
      int z[kMaxFingers] = {};
      active = 0;
      publishTouch(0, z, z, z);
    }
    const bool irqLow = ((rd32(gGpio1, kGpioExtPort) >> 13) & 1u) == 0;
    if (!irqLow && active == 0) {
      if (traceIdx < 4 && !irqSeen) {
        const uint64_t elapsedMs = (nowUs() - readyUs) / 1000ull;
        if (elapsedMs >= kTraceMs[traceIdx]) {
          uint32_t ts = 0, tr = 0, td = 0, tdd = 0, tre = 0;
          uint32_t tec = 0, tf0 = 0, tf4 = 0, tf8 = 0, tfc = 0;
          hxReadDiagRegs(&ts, &tr, &td, &tdd, &tre);
          hxReadTraceRegs(&tec, &tf0, &tf4, &tf8, &tfc);
          printf("fydetab-touch: trace+%llums st=%#x rel=%#x dbg=%#x dd=%#x rst=%#x ec=%#x f0=%#x f4=%#x f8=%#x fc=%#x irq=%u\n",
                 static_cast<unsigned long long>(elapsedMs), ts, tr, td, tdd, tre,
                 tec, tf0, tf4, tf8, tfc, (rd32(gGpio1, kGpioExtPort) >> 13) & 1u);
          if (traceIdx == 1) hxLogExtendedDiag("t350", false);
          ++traceIdx;
        }
      }
      if (!diagPrinted && !irqSeen && loops >= 8000) {  // ~16 s with zero IRQs -> log live chip state once
        diagPrinted = true;
        uint8_t p[8] = {};
        const bool ok2 = himaxReadStack(p, sizeof(p));
        uint32_t s2 = 0, r2 = 0, d2 = 0, dd2 = 0, re2 = 0;
        uint32_t ec2 = 0, f02 = 0, f42 = 0, f82 = 0, fc2 = 0;
        hxReadDiagRegs(&s2, &r2, &d2, &dd2, &re2);
        hxReadTraceRegs(&ec2, &f02, &f42, &f82, &fc2);
        printf("fydetab-touch: idle diag (0 irqs): EXT=%#x st=%#x rel=%#x dbg=%#x dd=%#x rst=%#x ec=%#x f0=%#x f4=%#x f8=%#x fc=%#x rd0x30=%u [%02x %02x %02x %02x]\n",
               rd32(gGpio1, kGpioExtPort), s2, r2, d2, dd2, re2, ec2, f02, f42, f82, fc2, ok2 ? 1u : 0u, p[0], p[1], p[2], p[3]);
      }
      IOSleep(2);
      continue;
    }
    if (!irqLow && active > 0) {
      // Himax HX83121A sends an explicit 0xFF all-leave packet when fingers lift; never prematurely
      // drop a resting finger mid-swipe. Only lift after 1.5 s if an all-leave IRQ was genuinely lost.
      if (nowUs() - lastTouchUs >= 1500000ull) {
        active = 0;
        int z[kMaxFingers] = {};
        publishTouch(0, z, z, z);
      }
      IOSleep(1);
      continue;
    }
    ++irqSeen;
    memset(buf, 0, sizeof(buf));
    if (!himaxReadStack(buf, 68)) {
      IOSleep(2);
      continue;
    }
    if (isHimaxException(buf, 56)) {
      ++excpCount;
      const uint64_t now = nowUs();
      if (excpCount <= 4) {
        uint32_t s2 = 0, r2 = 0, d2 = 0, dd2 = 0, re2 = 0;
        uint32_t ec2 = 0, f02 = 0, f42 = 0, f82 = 0, fc2 = 0;
        hxReadDiagRegs(&s2, &r2, &d2, &dd2, &re2);
        hxReadTraceRegs(&ec2, &f02, &f42, &f82, &fc2);
        printf("fydetab-touch: excp 0x%02x #%u (+%llums) st=%#x rel=%#x dbg=%#x dd=%#x rst=%#x ec=%#x f0=%#x f4=%#x f8=%#x fc=%#x\n",
               buf[0], excpCount, static_cast<unsigned long long>((now - readyUs) / 1000ull),
               s2, r2, d2, dd2, re2, ec2, f02, f42, f82, fc2);
        if (excpCount == 1) hxLogExtendedDiag("excp1", false);
      }
      if (active > 0) {
        active = 0;
        int z[kMaxFingers] = {};
        publishTouch(0, z, z, z);
      }
      // A TP_RST pulse here reboots the MCU after display-on and restalls slot 0x0a.
      IOSleep(20);
      continue;
    }
    unsigned pktLen = 0;
    if (himaxChecksumOk(buf, 68)) pktLen = 68;
    else if (himaxChecksumOk(buf, 56)) pktLen = 56;
    if (!pktLen) {
      if (badLogged < 8) {
        ++badLogged;
        printf("fydetab-touch: irq#%u bad csum: [0..7]=%02x %02x %02x %02x %02x %02x %02x %02x [52..55]=%02x %02x %02x %02x [64..67]=%02x %02x %02x %02x\n",
               irqSeen, buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7],
               buf[52], buf[53], buf[54], buf[55], buf[64], buf[65], buf[66], buf[67]);
      }
      IOSleep(2);
      continue;
    }
    const uint8_t pointByte = buf[52];
    const uint8_t rawDataSel = (pointByte >> 4) & 0x0fu;
    if (rawDataSel != 0x0fu && rawDataSel != 0x00u) {
      // Non-coordinate diag packet: drain remainder of 128-byte event stack (matches himax_common.c:1728).
      uint8_t drain[60] = {};
      (void)himaxReadStack(drain, sizeof(drain));
      continue;
    }
    const uint8_t fingerNum = (pointByte == 0xffu) ? 0u : (pointByte & 0x0fu);
    int ids[kMaxFingers] = {}, xs[kMaxFingers] = {}, ys[kMaxFingers] = {};
    unsigned count = 0;
    if (fingerNum != 0 && fingerNum != 0x0fu) {
      for (unsigned i = 0; i < kMaxFingers; ++i) {
        const unsigned x = (static_cast<unsigned>(buf[i * 4 + 0]) << 8) | buf[i * 4 + 1];
        const unsigned y = (static_cast<unsigned>(buf[i * 4 + 2]) << 8) | buf[i * 4 + 3];
        if (x < static_cast<unsigned>(kPanelW) && y < static_cast<unsigned>(kPanelH)) {
          ids[count] = static_cast<int>(i);
          xs[count] = static_cast<int>(x);
          ys[count] = static_cast<int>(y);
          ++count;
        }
      }
    }
    // Keep draining the controller while covered, without waking the UI.
    if (__atomic_load_n(&native_lid_closed, __ATOMIC_ACQUIRE)) count = 0;
    if (count > 0) {
      lastTouchUs = nowUs();
      if (active == 0) {
        strokeX0 = xs[0];
        strokeY0 = ys[0];
        if (logged < 8) {
          ++logged;
          printf("fydetab-touch: down #%u n=%u (%d,%d) pkt=%u\n", logged, count, xs[0], ys[0], pktLen);
        }
      }
      strokeX1 = xs[0];
      strokeY1 = ys[0];
      active = count;
      publishTouch(count, ids, xs, ys);
    } else if (active > 0) {
      if (liftLogged < 5) {
        ++liftLogged;
        printf("fydetab-touch: lift #%u (%d,%d)->(%d,%d)\n", liftLogged, strokeX0, strokeY0, strokeX1, strokeY1);
      }
      active = 0;
      publishTouch(0, ids, xs, ys);
    }
  }
}

bool gRtcRegistered = false;
bool gStarted = false;

// ---- Shutdown/panic lock-free helpers (pre-mapped at boot, zero allocations in halt path) ----
enum : uint32_t {
  kSpiCtrl0 = 0x00, kSpiCtrl1 = 0x04, kSpiEnable = 0x08, kSpiSer = 0x0c, kSpiBaud = 0x10,
  kSpiTxThreshold = 0x14, kSpiRxThreshold = 0x18, kSpiRxLevel = 0x20, kSpiStatus = 0x24,
  kSpiDmaTxLevel = 0x40, kSpiDmaRxLevel = 0x44, kSpiTxData = 0x400, kSpiRxData = 0x800,
};
constexpr uint32_t kSpiCtrl0Base = (1u << 0) | (1u << 10) | (1u << 11) | (1u << 13);
constexpr uint32_t kSpiXferTx = 1u << 18, kSpiXferRx = 2u << 18;
constexpr unsigned kSpiFifo = 64;

bool spi2WaitIdle() {
  if (!gSpi2) return false;
  const uint64_t began = nowUs();
  while (rd32(gSpi2, kSpiStatus) & 1u) {
    if (nowUs() - began > 100000ull) return false;
    IODelay(1);
  }
  return true;
}

void spi2Config(uint32_t transfer) {
  wr32(gSpi2, kSpiEnable, 0);
  wr32(gSpi2, kSpiCtrl0, kSpiCtrl0Base | transfer);
  wr32(gSpi2, kSpiTxThreshold, kSpiFifo / 2 - 1);
  wr32(gSpi2, kSpiRxThreshold, kSpiFifo / 2 - 1);
  wr32(gSpi2, kSpiDmaTxLevel, kSpiFifo / 2 - 1);
  wr32(gSpi2, kSpiDmaRxLevel, 0);
  wr32(gSpi2, kSpiBaud, 12);
}

}  // namespace

// GPIO4_B2 (LCD_BL_PWM14_M1) drives SY7203DBC EN, which has only R5209 (100k) to ground. The pad resets with its internal pull-up on
// (GPIO4_B2_u) and the firmware never clears it: once PWM14 is disabled the pad stops driving and the pull-up holds EN near 2.3 V, so
// the backlight stays fully lit. Blank by driving the pad as a GPIO low (pull-down as a backstop), restore by re-arming PWM14 while
// the pad is still held low and only then muxing it back. GPIO4 DR_L/DDR_L and the IOC registers take a write mask in their upper
// halves, so FydetabAudio's GPIO4_A4/A5 writes are not disturbed. Lock-free: also used on the shutdown/panic path.
static void backlightPadWrite(const fydetab_backlight::RegWrite &w) {
  volatile uint32_t *base = w.block == fydetab_backlight::kGpio4 ? gGpio4 : w.block == fydetab_backlight::kVccIo6Ioc ? gVccIo6Ioc : gBusIoc;
  if (base) wr32(base, w.offset, w.value);
}
static void backlightPadHoldLow() { fydetab_backlight::apply(fydetab_backlight::kHoldLow, backlightPadWrite); }
static void backlightPadToPwm() { fydetab_backlight::apply(fydetab_backlight::kToPwm, backlightPadWrite); }
static void pwm14Disable() {
  if (!gPwm3) return;
  // PWM14 is channel 2 at +0x20 of PWM3 (0xFEBF0000): PERIOD +0x24, DUTY +0x28, CTRL +0x2C (bit 0 = ENABLE, bit 6 = CONLOCK).
  const uint32_t ctrl = rd32(gPwm3, 0x2c);
  wr32(gPwm3, 0x2c, ctrl | 0x40u);            // CONLOCK
  wr32(gPwm3, 0x28, 0u);                      // DUTY_LPR = 0
  IODelay(2);                                 // let the lock latch (>= 10 PWM clocks)
  wr32(gPwm3, 0x2c, ctrl & ~(0x40u | 1u));    // unlock & disable
}

extern "C" void fydetab_backlight_off(void) {
  // Lock-free shutdown/panic path: latch gShutdownInProgress so no trailing display frame can re-enable PWM14.
  __atomic_store_n(&gShutdownInProgress, 1u, __ATOMIC_RELEASE);
  backlightPadHoldLow();
  pwm14Disable();
  if (gGpio3 && gBusIoc) setChargeLeds(false, true, false);
  __atomic_store_n(&gBacklightBlanked, 1u, __ATOMIC_RELEASE);
}

static void snapshotPwm14Locked() {
  if (!gPwm3) return;
  const uint32_t period = rd32(gPwm3, 0x24);
  const uint32_t duty = rd32(gPwm3, 0x28);
  const uint32_t ctrl = rd32(gPwm3, 0x2c);
  if ((ctrl & 1u) && period > 0u && duty > 0u && duty <= period) {
    gSavedPwmPeriod = period;
    gSavedPwmDuty = duty;
    gSavedPwmCtrl = (ctrl & ~0x40u) | 0x0bu;
    // A PWM count can represent several levels. Keep the requested level
    // across sleep when the hardware still matches it (e.g. 512 -> 321).
    if (fydetab_backlight::levelToDuty(gBacklightLevel, period) != duty)
      gBacklightLevel = fydetab_backlight::dutyToLevel(duty, period);
  }
}

static void applyBacklightStateLocked(bool logTransition) {
  if (!gPwm3 || __atomic_load_n(&gShutdownInProgress, __ATOMIC_ACQUIRE) != 0u) return;
  const bool wantOff = gPanelState.lidClosed || gPanelState.displayBlank;
  if (wantOff) {
    if (__atomic_load_n(&gBacklightBlanked, __ATOMIC_RELAXED) == 0u) {
      snapshotPwm14Locked();
      backlightPadHoldLow();
      pwm14Disable();
      __atomic_store_n(&gBacklightBlanked, 1u, __ATOMIC_RELEASE);
      if (logTransition) {
        printf("fydetab-backlight: OFF (saved period=%u duty=%u ctrl=%#x level=%u)\n",
               gSavedPwmPeriod, gSavedPwmDuty, gSavedPwmCtrl, gBacklightLevel);
      }
    }
    return;
  }
  const uint32_t period = gSavedPwmPeriod ? gSavedPwmPeriod : fydetab_backlight::kDefaultPeriod;
  const uint32_t duty = fydetab_backlight::levelToDuty(gBacklightLevel ? gBacklightLevel : 1u, period);
  const uint32_t ctrl = (gSavedPwmCtrl & ~0x40u) | 0x0bu;
  gSavedPwmDuty = duty;
  if (__atomic_load_n(&gBacklightBlanked, __ATOMIC_RELAXED) != 0u) {
    // Re-arm PWM14 while the pad is still held low, let it run two 40 kHz periods, then hand the pad back: no full-on glitch.
    wr32(gPwm3, 0x2c, rd32(gPwm3, 0x2c) | 0x40u);  // CONLOCK
    IODelay(1);
    wr32(gPwm3, 0x24, period);                      // PERIOD_HPR
    wr32(gPwm3, 0x28, duty);                        // DUTY_LPR
    IODelay(2);
    wr32(gPwm3, 0x2c, ctrl);                        // unlock & enable PWM14
    IODelay(50);
    if (!__atomic_load_n(&gShutdownInProgress, __ATOMIC_ACQUIRE)) backlightPadToPwm();
    __atomic_store_n(&gBacklightBlanked, 0u, __ATOMIC_RELEASE);
    // Shutdown cannot take this lock. If it raced the restore, leave the pad low.
    if (__atomic_load_n(&gShutdownInProgress, __ATOMIC_ACQUIRE)) fydetab_backlight_off();
    else if (logTransition) {
      printf("fydetab-backlight: ON (restored period=%u duty=%u ctrl=%#x level=%u)\n",
             period, duty, ctrl, gBacklightLevel);
    }
  } else {
    // Already lit: latch new duty atomically via CONLOCK (< 3 us, glitch-free).
    wr32(gPwm3, 0x2c, rd32(gPwm3, 0x2c) | 0x40u);
    wr32(gPwm3, 0x28, duty);
    IODelay(2);
    wr32(gPwm3, 0x2c, ctrl);
    if (__atomic_load_n(&gShutdownInProgress, __ATOMIC_ACQUIRE)) fydetab_backlight_off();
  }
}

static void updateBacklight(bool fromLid, bool off) {
  if (!gPwm3 || !gBacklightLock) return;
  IOLockLock(gBacklightLock);
  (void)gPanelState.update(fromLid, off);
  applyBacklightStateLocked(true);
  IOLockUnlock(gBacklightLock);
}

extern "C" void fydetab_backlight_set_blank(bool blank) {
  updateBacklight(false, blank);
}

// ---- CoreBrightness AppleARMBacklight service (PWM14 smooth manual brightness) ----
namespace {
const OSMetaClass *gAppleArmBacklightMeta = nullptr;
bool gBacklightControlProp = true;
}  // namespace

class FydetabBacklightBase : public IOService {
  OSDeclareDefaultStructors(FydetabBacklightBase)
 protected:
  IOWorkLoop *workLoop_ = nullptr;
  IOTimerEventSource *fadeTimer_ = nullptr;
  fydetab_backlight::FadePlan fade_;
  uint32_t reqCount_ = 0;
  uint32_t lastLoggedLevel_ = 0xffffffffu;

 public:
  void publishBrightnessProperty(uint32_t level) {
    OSDictionary *params = OSDictionary::withCapacity(2);
    OSDictionary *br = OSDictionary::withCapacity(3);
    if (params && br) {
      auto putNum = [](OSDictionary *d, const char *k, uint32_t v) {
        if (OSNumber *n = OSNumber::withNumber(v, 32)) {
          d->setObject(k, n);
          n->release();
        }
      };
      putNum(br, "min", 1);  // Lowest visible level. Display power controls blanking.
      putNum(br, "max", fydetab_backlight::kMaxLevel);
      putNum(br, "value", level);
      params->setObject("brightness", br);
      setProperty("IODisplayParameters", params);
    }
    if (br) br->release();
    if (params) params->release();
  }

  void publishMetadata(uint32_t initialLevel) {
    setProperty("NativeSandboxGrantProcess", "backboardd");
    if (gBacklightControlProp) setProperty("backlight-control", kOSBooleanTrue);
    publishBrightnessProperty(initialLevel);
    if (OSNumber *n = OSNumber::withNumber(fydetab_backlight::kMinNits, 32)) { setProperty("LminProduct", n); n->release(); }
    if (OSNumber *n = OSNumber::withNumber(fydetab_backlight::kMidNits, 32)) { setProperty("LmidProduct", n); n->release(); }
    const uint32_t maxQ16 = fydetab_backlight::kMaxNits << 16;
    if (OSData *d = OSData::withBytes(&maxQ16, sizeof(maxQ16))) { setProperty("LmaxProduct", d); d->release(); }
  }

  void onFadeTick() {
    uint32_t nextLevel = 0;
    bool more = false;
    IOLockLock(gBacklightLock);
    more = fade_.advance(nextLevel);
    gBacklightLevel = nextLevel;
    applyBacklightStateLocked(false);
    IOLockUnlock(gBacklightLock);
    publishBrightnessProperty(nextLevel);
    if (more && fadeTimer_) fadeTimer_->setTimeoutMS(fydetab_backlight::kFadeStepMs);
  }

  static void fadeTimerAction(OSObject *owner, IOTimerEventSource *) {
    if (auto *self = static_cast<FydetabBacklightBase *>(owner)) self->onFadeTick();
  }

  bool start(IOService *provider) override {
    if (!IOService::start(provider)) return false;
    workLoop_ = IOWorkLoop::workLoop();
    if (workLoop_) {
      fadeTimer_ = IOTimerEventSource::timerEventSource(this, fadeTimerAction);
      if (fadeTimer_) workLoop_->addEventSource(fadeTimer_);
    }
    uint32_t initialLevel = fydetab_backlight::kMaxLevel;
    if (gBacklightLock) {
      IOLockLock(gBacklightLock);
      initialLevel = gBacklightLevel;
      fade_.currentLevel = initialLevel;
      fade_.targetLevel = initialLevel;
      IOLockUnlock(gBacklightLock);
    }
    publishMetadata(initialLevel);
    return true;
  }

  IOReturn setProperties(OSObject *properties) override {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return kIOReturnBadArgument;

    bool haveTarget = false;
    uint32_t target = 0;
    if (OSNumber *n = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
      const uint64_t raw = n->unsigned64BitValue();
      target = raw > fydetab_backlight::kMaxLevel ? fydetab_backlight::kMaxLevel : static_cast<uint32_t>(raw);
      haveTarget = true;
    } else if (OSDictionary *sub = OSDynamicCast(OSDictionary, dict->getObject("IODisplayParameters"))) {
      if (OSNumber *sn = OSDynamicCast(OSNumber, sub->getObject("brightness"))) {
        const uint64_t raw = sn->unsigned64BitValue();
        target = raw > fydetab_backlight::kMaxLevel ? fydetab_backlight::kMaxLevel : static_cast<uint32_t>(raw);
        haveTarget = true;
      }
    } else if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
      target = fydetab_backlight::nitsQ16ToLevel(static_cast<int32_t>(nits->unsigned32BitValue()));
      haveTarget = true;
    }

    if (!haveTarget) return kIOReturnSuccess;

    uint32_t fadeMs = 0;
    if (OSNumber *fp = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"))) {
      fadeMs = fydetab_backlight::fadePeriodQ16ToMs(static_cast<int64_t>(fp->unsigned64BitValue()));
    }

    uint32_t req = 0, duty = 0, period = fydetab_backlight::kDefaultPeriod;
    bool blanked = false, startTimer = false, immediate = false;
    IOLockLock(gBacklightLock);
    req = ++reqCount_;
    const uint32_t from = gBacklightLevel;
    // 21H461 can send zero after restoring brightness (boots 59/60).
    // Leave the level and any fade intact. Display power and the lid
    // control blanking independently of CoreBrightness.
    if (target == 0u) {
      blanked = __atomic_load_n(&gBacklightBlanked, __ATOMIC_RELAXED) != 0u;
      duty = blanked ? 0u : gSavedPwmDuty;
      period = gSavedPwmPeriod;
      IOLockUnlock(gBacklightLock);
      if (req <= 8u || req % 20u == 0u)
        printf("fydetab-backlight: req=#%u target=0 keep=%u duty=%u/%u blank=%u\n",
               req, from, duty, period, blanked ? 1u : 0u);
      return kIOReturnSuccess;
    }
    immediate = fade_.begin(from, target, fadeMs);
    startTimer = fade_.active && fadeTimer_ != nullptr;
    if (immediate || !startTimer) {
      fade_.active = false;
      fade_.currentLevel = target;
      gBacklightLevel = target;
      applyBacklightStateLocked(false);
    }
    blanked = __atomic_load_n(&gBacklightBlanked, __ATOMIC_RELAXED) != 0u;
    duty = blanked ? 0u : gSavedPwmDuty;
    period = gSavedPwmPeriod;
    IOLockUnlock(gBacklightLock);

    if (fadeTimer_) {
      fadeTimer_->cancelTimeout();
      if (startTimer) fadeTimer_->setTimeoutMS(fydetab_backlight::kFadeStepMs);
    }
    if (!startTimer) publishBrightnessProperty(target);

    const uint32_t diff = (lastLoggedLevel_ == 0xffffffffu)
                              ? 9999u
                              : (target > lastLoggedLevel_ ? target - lastLoggedLevel_ : lastLoggedLevel_ - target);
    if (req == 1u || (req % 20u) == 0u || diff >= 64u || target == fydetab_backlight::kMaxLevel) {
      lastLoggedLevel_ = target;
      printf("fydetab-backlight: req=#%u target=%u duty=%u/%u fade=%ums blank=%u\n",
             req, target, duty, period, fadeMs, blanked ? 1u : 0u);
    }
    return kIOReturnSuccess;
  }
};

OSDefineMetaClassAndStructors(FydetabBacklightBase, IOService)

class FydetabBacklight : public FydetabBacklightBase {
 public:
  const OSMetaClass *getMetaClass() const override {
    return (gAppleArmBacklightMeta && gBacklightControlProp)
               ? gAppleArmBacklightMeta
               : FydetabBacklightBase::getMetaClass();
  }
};
static_assert(sizeof(FydetabBacklight) == sizeof(FydetabBacklightBase),
              "FydetabBacklight must share FydetabBacklightBase allocation size");

namespace {
FydetabBacklight *gBacklightService = nullptr;

void backlightServiceThread(void *, wait_result_t) {
  unsigned controlOn = 1;
  PE_parse_boot_argn("backlight-control", &controlOn, sizeof(controlOn));
  gBacklightControlProp = (controlOn != 0u);

  const OSSymbol *sym = OSSymbol::withCString("AppleARMBacklight");
  for (unsigned attempt = 0; attempt < 25 && !gAppleArmBacklightMeta && sym; ++attempt) {
    gAppleArmBacklightMeta = OSMetaClass::getMetaClassWithName(sym);
    if (!gAppleArmBacklightMeta) IOSleep(200);
  }
  if (sym) sym->release();

  IOService *provider = IOService::getPlatform();
  if (!provider) provider = IOService::getResourceService();
  gBacklightService = new FydetabBacklight;
  if (!gBacklightService || !provider || !gBacklightService->init() ||
      !gBacklightService->attach(provider) || !gBacklightService->start(provider)) {
    printf("fydetab-backlight: failed to start FydetabBacklight service\n");
    if (gBacklightService) { gBacklightService->release(); gBacklightService = nullptr; }
    return;
  }
  gBacklightService->setName("backlight");
  gBacklightService->registerService();
  printf("fydetab-backlight: service online (class=%s control=%u level=%u duty=%u/%u)\n",
         gBacklightService->getMetaClass()->getClassName(),
         gBacklightControlProp ? 1u : 0u, gBacklightLevel, gSavedPwmDuty, gSavedPwmPeriod);
}
}  // namespace

extern "C" int fydetab_rk806_raw_rw(int write, uint8_t reg, uint8_t *value) {
  if (!gSpi2 || !value) return -1;
  (void)spi2WaitIdle();
  int result = 0;
  const uint8_t header[4] = {static_cast<uint8_t>(write ? 0x80u : 0x00u), reg, 0x00u, write ? *value : static_cast<uint8_t>(0)};
  wr32(gSpi2, kSpiSer, rd32(gSpi2, kSpiSer) | 1u);
  spi2Config(kSpiXferTx);
  wr32(gSpi2, kSpiEnable, 1);
  for (unsigned i = 0; i < (write ? 4u : 3u); ++i) wr32(gSpi2, kSpiTxData, header[i]);
  if (!spi2WaitIdle()) result = -1;
  wr32(gSpi2, kSpiEnable, 0);
  if (!write && !result) {
    spi2Config(kSpiXferRx);
    wr32(gSpi2, kSpiCtrl1, 0);
    wr32(gSpi2, kSpiEnable, 1);
    const uint64_t began = nowUs();
    while (!rd32(gSpi2, kSpiRxLevel)) {
      if (nowUs() - began > 100000ull) { result = -1; break; }
      IODelay(1);
    }
    if (!result) *value = static_cast<uint8_t>(rd32(gSpi2, kSpiRxData));
    if (!spi2WaitIdle()) result = -1;
    wr32(gSpi2, kSpiEnable, 0);
  }
  wr32(gSpi2, kSpiSer, rd32(gSpi2, kSpiSer) & ~1u);
  return result;
}

extern "C" void fydetab_pmic_pwrctrl1_high(void) {
  // Switch GPIO0_A2 (PMIC_SLEEP1 / RK806 PWRCTRL1) to GPIO output HIGH as backup power-down signal.
  if (gPmu1Ioc) wr32(gPmu1Ioc, 0x0000, (0x0f00u << 16) | 0x0000u);  // GPIO0A_IOMUX_SEL_L[11:8] = 0 (GPIO)
  if (gGpio0) {
    wr32(gGpio0, kGpioSwportDrL,  (1u << (2 + 16)) | (1u << 2));
    wr32(gGpio0, kGpioSwportDdrL, (1u << (2 + 16)) | (1u << 2));
  }
}

// ---- Hardware Volume Keys via RK3588 SARADC v2 channel 1 (rk3588s-fydetab_duo.dts adc-keys) ----
// VREF = 1.8 V (12-bit 0..4095): idle ~1800 mV, Vol+ ~20 mV (bit 2 = 0x04, HID 0xE9), Vol- ~500 mV (bit 3 = 0x08, HID 0xEA).
enum : uint32_t {
  kSaradcConvCon  = 0x0000,  // BIT5=SINGLE_PD_MODE, BIT4=START_ADC, [3:0]=channel (upper 16 bits = write mask)
  kSaradcTPdSoc   = 0x0004,
  kSaradcTDasSoc  = 0x000c,
  kSaradcEndIntEn = 0x0104,
  kSaradcEndIntSt = 0x0110,
  kSaradcDataBase = 0x0120,
};

static bool saradcReadCh(uint32_t ch, uint32_t *rawOut) {
  if (!gSaradc || !gCru || ch >= 8u || !rawOut) return false;
  // Reset SARADC before conversion (matches edk2-rk3588 SaradcLib.c: prevents cross-channel glitches).
  wr32(gCru, kCruSoftRst11, (1u << (14u + 16u)) | (1u << 14u));
  IODelay(10);
  wr32(gCru, kCruSoftRst11, 1u << (14u + 16u));

  wr32(gSaradc, kSaradcTPdSoc, 0x20u);
  wr32(gSaradc, kSaradcTDasSoc, 0x0cu);
  wr32(gSaradc, kSaradcEndIntEn, (1u << 16u) | 1u);
  const uint32_t conv = (1u << 5u) | (1u << 4u) | (ch & 0x7u);
  wr32(gSaradc, kSaradcConvCon, (conv << 16u) | conv);

  for (unsigned retry = 0; retry < 5000u; ++retry) {
    if (rd32(gSaradc, kSaradcEndIntSt) & 1u) {
      wr32(gSaradc, kSaradcEndIntSt, 1u);
      *rawOut = rd32(gSaradc, kSaradcDataBase + ch * 4u) & 0xfffu;
      return true;
    }
    IODelay(1);
  }
  return false;
}

static uint32_t saradcVolMask(uint32_t raw) {
  const uint32_t mv = (raw * 1800u) / 4095u;
  if (mv < 260u) return 0x04u;   // Volume Up   (20 mV nominal, Report 2 bit 2 -> HID Consumer 0xE9)
  if (mv < 1150u) return 0x08u;  // Volume Down (500 mV nominal, Report 2 bit 3 -> HID Consumer 0xEA)
  return 0u;                     // Released    (1800 mV nominal)
}

static void keysThread(void *, wait_result_t) {
  if (!gCru) gCru = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kCruBase), 0x1000));
  if (!gSaradc) gSaradc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kSaradcBase), 0x1000));
  if (!gCru || !gSaradc) {
    printf("fydetab-keys: cannot map CRU/SARADC\n");
    return;
  }
  ungateCruClock(190);  // PCLK_SARADC_GATE (CLKGATE_CON11 bit 14)
  ungateCruClock(191);  // CLK_SARADC_GATE  (CLKGATE_CON11 bit 15)
  const uint32_t sel40 = rd32(gCru, kCruClkSel40);
  if (((sel40 >> 6u) & 0xffu) == 0u) {
    // Configure 24 MHz OSC / 24 = 1 MHz if firmware left divider unset.
    wr32(gCru, kCruClkSel40, ((0x1ffu << 6u) << 16u) | (1u << 14u) | (23u << 6u));
  }

  uint32_t raw = 0;
  if (saradcReadCh(1u, &raw)) {
    printf("fydetab-keys: SARADC ch1 online (raw=%u, %u mV, sel40=%08x -> %08x)\n",
           raw, (raw * 1800u) / 4095u, sel40, rd32(gCru, kCruClkSel40));
  } else {
    printf("fydetab-keys: SARADC ch1 initial read timed out (sel40=%08x)\n", sel40);
  }

  // Configure KTH1604SU Hall lid switch on GPIO0_D3 (PMU2_IOC 0xFD5F4000, active-low: 0=CLOSED, 1=OPEN).
  unsigned lidMode = 1;  // 0=off, 1=SmartCover(0xFF09:1)+auto-Power-fallback, 2=Power-pulse-only
  PE_parse_boot_argn("fydetab-lid-mode", &lidMode, sizeof(lidMode));
  bool hallReady = false;
  if (lidMode != 0u && gGpio0 && gPmu2Ioc) {
    wr32(gPmu2Ioc, kPmu2IocGpio0DL, 0xf0000000u);  // GPIO0_D3 func 0 = GPIO
    wr32(gPmu2Ioc, kPmu2IocGpio0DP, 0x00c000c0u);  // PULL_TYPE_IO_1V8_ONLY: 0b11 = PULL_UP
    wr32(gGpio0, kGpioSwportDdrH, 0x08000000u);    // GPIO0_D3 (bit 11 of DDR_H) = input
    hallReady = true;
  }

  auto readLidClosed = [&]() -> bool {
    if (!hallReady) return false;
    return ((rd32(gGpio0, kGpioExtPort) >> 27u) & 1u) == 0u;  // HALL_INT_L: 0=CLOSED, 1=OPEN
  };

  bool stableLid = readLidClosed();
  bool pendingLid = stableLid;
  unsigned pendingLidCount = 0;
  __atomic_store_n(&native_lid_closed, stableLid ? 1u : 0u, __ATOMIC_RELEASE);
  // Hold PWM14 low even on a closed boot, independent of HID and the first swap.
  if (stableLid) updateBacklight(true, true);
  printf("fydetab-lid: Hall GPIO0_D3 %s (mode=%u initial=%s)\n",
         hallReady ? "online" : "disabled", lidMode, stableLid ? "CLOSED" : "OPEN");

  uint32_t stableVol = 0, pendingVol = 0;
  unsigned pendingVolCount = 0, logged = 0, lidLogged = 0;
  bool initialLidPushed = false;
  uint32_t pwrPulseBit = 0;
  unsigned pwrPulseTicks = 0;
  // Self-healing fallback: if Smart Cover (0xFF09:0x0001) did not blank/unblank display within timeout,
  // fire one display-state-gated Consumer Power (0x0C:0x30) pulse so closing/opening the lid ALWAYS works.
  bool lidFallbackArmed = false;
  bool lidFallbackWantClosed = false;
  unsigned lidFallbackTicks = 0;
  auto pushCombinedMask = [&]() {
    const uint32_t lidBit = (lidMode == 1u && stableLid) ? 0x10u : 0u;
    const uint32_t combined = (stableVol & 0x0cu) | (pwrPulseBit & 0x02u) | lidBit;
    auto sink = gButtonsSink;
    if (sink) sink(gButtonsSinkCtx, combined);
  };

  for (;;) {
    IOSleep(20);
    bool changed = false;

    if (!initialLidPushed && gButtonsSink != nullptr) {
      initialLidPushed = true;
      pushCombinedMask();
    }

    if (pwrPulseTicks > 0u) {
      if (--pwrPulseTicks == 0u) {
        pwrPulseBit = 0u;
        changed = true;
      }
    }

    if (saradcReadCh(1u, &raw)) {
      const uint32_t mask = saradcVolMask(raw);
      if (mask == stableVol) {
        pendingVol = mask;
        pendingVolCount = 0;
      } else if (mask == pendingVol) {
        if (++pendingVolCount >= 2u) {
          stableVol = mask;
          pendingVolCount = 0;
          changed = true;
          if (logged++ < 24u) {
            printf("fydetab-keys: vol %s (raw=%u, %u mV, mask=0x%x)\n",
                   mask == 0x04u ? "UP" : mask == 0x08u ? "DOWN" : "RELEASE",
                   raw, (raw * 1800u) / 4095u, mask);
          }
        }
      } else {
        pendingVol = mask;
        pendingVolCount = 1u;
      }
    }

    if (hallReady) {
      const bool lidNow = readLidClosed();
      if (lidNow == stableLid) {
        pendingLid = lidNow;
        pendingLidCount = 0;
      } else if (lidNow == pendingLid) {
        if (++pendingLidCount >= 3u) {  // 60 ms debounce (KTH1604SU 5 Hz Hall switch)
          stableLid = lidNow;
          pendingLidCount = 0;
          __atomic_store_n(&native_lid_closed, stableLid ? 1u : 0u, __ATOMIC_RELEASE);
          const bool blanked = (&native_display_blanked != nullptr) &&
                               (__atomic_load_n(&native_display_blanked, __ATOMIC_ACQUIRE) != 0u);
          if (lidLogged++ < 48u) {
            printf("fydetab-lid: %s (gpio0_d3=%u blanked=%u mode=%u)\n",
                   stableLid ? "CLOSED" : "OPEN", stableLid ? 0u : 1u, blanked ? 1u : 0u, lidMode);
          }
          updateBacklight(true, stableLid);
          if (lidMode == 1u) {
            changed = true;  // emit native Smart Cover 0xFF09:0x0001 state change immediately
            // Arm fallback check (600 ms close / 400 ms open) in case MobileGestalt/Lock-Unlock is disabled.
            lidFallbackArmed = true;
            lidFallbackWantClosed = stableLid;
            lidFallbackTicks = stableLid ? 30u : 20u;
          } else if (lidMode == 2u) {
            if ((stableLid && !blanked) || (!stableLid && blanked)) {
              pwrPulseBit = 0x02u;
              pwrPulseTicks = 4u;  // 80 ms press
              changed = true;
            }
          }
        }
      } else {
        pendingLid = lidNow;
        pendingLidCount = 1u;
      }
    }

    if (lidFallbackArmed) {
      if (stableLid != lidFallbackWantClosed) {
        lidFallbackArmed = false;
      } else if (lidFallbackTicks > 0u && --lidFallbackTicks == 0u) {
        lidFallbackArmed = false;
        const bool blanked = (&native_display_blanked != nullptr) &&
                             (__atomic_load_n(&native_display_blanked, __ATOMIC_ACQUIRE) != 0u);
        if ((lidFallbackWantClosed && !blanked) || (!lidFallbackWantClosed && blanked)) {
          printf("fydetab-lid: smartcover did not %s display -> fallback Consumer Power pulse\n",
                 lidFallbackWantClosed ? "blank" : "wake");
          pwrPulseBit = 0x02u;
          pwrPulseTicks = 4u;  // 80 ms press
          changed = true;
        }
      }
    }

    if (changed) {
      pushCombinedMask();
    }
  }
}

extern "C" void native_touch_set_sink(void (*sink)(void *), void *ctx) {
  gTouchSinkCtx = ctx;
  __asm__ volatile("dmb ish" ::: "memory");
  gTouchSink = sink;
}

extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *ctx) {
  gButtonsSinkCtx = ctx;
  __asm__ volatile("dmb ish" ::: "memory");
  gButtonsSink = sink;
}

extern "C" void native_accel_set_sink(void (*sink)(void *), void *ctx) {
  gAccelSinkCtx = ctx;
  __asm__ volatile("dmb ish" ::: "memory");
  gAccelSink = sink;
}

// ---- ST LIS2DW12 3-Axis Accelerometer (I2C3 @ 0x19, 50 Hz HP 14-bit, +/-2g) ----
enum : uint8_t {
  kLisRegWhoAmI = 0x0f,
  kLisRegCtrl1  = 0x20,
  kLisRegCtrl2  = 0x21,
  kLisRegCtrl6  = 0x25,
  kLisRegStatus = 0x27,
  kLisRegOutXL  = 0x28,
  kLisWhoAmIVal = 0x44,
};

static void publishAccel(int16_t ax, int16_t ay, int16_t az) {
  const uint32_t seq = native_accel_seq;
  native_accel_seq = seq + 1;
  __asm__ volatile("dmb ish" ::: "memory");
  native_accel_x = ax;
  native_accel_y = ay;
  native_accel_z = az;
  __asm__ volatile("dmb ish" ::: "memory");
  native_accel_seq = seq + 2;
  void (*sink)(void *) = gAccelSink;
  void *ctx = gAccelSinkCtx;
  if (sink) sink(ctx);
}

static bool lis2dw12WriteReg(uint8_t reg, uint8_t val) {
  const uint8_t pkt[2] = {reg, val};
  return gI2c3.writeReg(kAddrLis2dw12, pkt, sizeof(pkt), true) == 0;
}

static void accelThread(void *, wait_result_t) {
  initHardwareClocksAndMux(false, false, false, true);
  if (!gI2c3.ready) {
    printf("fydetab-accel: cannot map I2C3\n");
    return;
  }

  unsigned mapMode = 0;
  PE_parse_boot_argn("fydetab-accel-map", &mapMode, sizeof(mapMode));
  unsigned accelMs = 50;
  PE_parse_boot_argn("fydetab-accel-ms", &accelMs, sizeof(accelMs));
  if (accelMs < 20u || accelMs > 200u) accelMs = 50u;

  uint8_t who = 0;
  bool probed = false;
  for (unsigned pass = 0; pass < 2 && !probed; ++pass) {
    if (pass == 1) {
      if (gI2c3.targetKhz <= 100u) break;
      printf("fydetab-accel: LIS2DW12 probe at %u kHz failed, falling back to 100 kHz\n", gI2c3.targetKhz);
      gI2c3.targetKhz = 100u;
    }
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
      if (gI2c3.readReg(kAddrLis2dw12, kLisRegWhoAmI, &who, 1, true) == 0 && who == kLisWhoAmIVal) {
        probed = true;
        break;
      }
      IOSleep(20);
    }
  }
  if (!probed) {
    printf("fydetab-accel: LIS2DW12 @ I2C3 0x19 probe failed (who=%#02x CLK=%uMHz CLKDIV=%#x)\n",
           who, gI2c3.srcClkHz / 1000000u, rd32(gI2c3.base, kClkDiv));
    return;
  }

  // Soft-reset, then enable BDU + auto-increment, +/-2g low-noise, 25 Hz High-Performance 14-bit. Sampled at 20 Hz below:
  // CoreMotion's accel-only CLOrientationDetector runs at 10 Hz, and every sample is one HID report plus Mach IPC into
  // backboardd and locationd, so 50 Hz only cost CPU.
  (void)lis2dw12WriteReg(kLisRegCtrl2, 0x40u);
  IOSleep(10);
  const bool cfgOk = lis2dw12WriteReg(kLisRegCtrl2, 0x0cu) &&
                     lis2dw12WriteReg(kLisRegCtrl6, 0x04u) &&
                     lis2dw12WriteReg(kLisRegCtrl1, 0x34u);
  uint8_t c1 = 0, c2 = 0, c6 = 0;
  (void)gI2c3.readReg(kAddrLis2dw12, kLisRegCtrl1, &c1, 1, false);
  (void)gI2c3.readReg(kAddrLis2dw12, kLisRegCtrl2, &c2, 1, false);
  (void)gI2c3.readReg(kAddrLis2dw12, kLisRegCtrl6, &c6, 1, false);
  const unsigned hallPin = gGpio0 ? ((rd32(gGpio0, kGpioExtPort) >> 27u) & 1u) : 2u;
  printf("fydetab-accel: LIS2DW12 @ I2C3 0x19 online (who=%#02x cfg=%u ctrl=%02x/%02x/%02x map=%u clk=%uMHz scl=%ukHz period=%ums hall_gpio0d3=%u)\n",
         who, cfgOk ? 1u : 0u, c1, c2, c6, mapMode, gI2c3.srcClkHz / 1000000u, gI2c3.targetKhz, accelMs, hallPin);

  // Wait briefly for first valid conversion (40 ms @ 25 Hz) and for NativeHidInput to register its sink.
  IOSleep(50);
  for (unsigned wait = 0; wait < 60 && gAccelSink == nullptr; ++wait) IOSleep(50);

  fydetab_accel::RotationBoost boost;
  const char *lastPosture = "";
  unsigned postureLogs = 0;
  unsigned readErrs = 0;
  bool firstLogged = false;
  for (;;) {
    uint8_t raw[6] = {};
    if (gI2c3.readReg(kAddrLis2dw12, kLisRegOutXL, raw, sizeof(raw), false) == 0) {
      const int16_t rx16 = static_cast<int16_t>(static_cast<uint16_t>(raw[0]) | (static_cast<uint16_t>(raw[1]) << 8));
      const int16_t ry16 = static_cast<int16_t>(static_cast<uint16_t>(raw[2]) | (static_cast<uint16_t>(raw[3]) << 8));
      const int16_t rz16 = static_cast<int16_t>(static_cast<uint16_t>(raw[4]) | (static_cast<uint16_t>(raw[5]) << 8));
      const int32_t rx = fydetab_accel::lis2dw12RawTo0p1mg(rx16);
      const int32_t ry = fydetab_accel::lis2dw12RawTo0p1mg(ry16);
      const int32_t rz = fydetab_accel::lis2dw12RawTo0p1mg(rz16);
      int16_t ax = 0, ay = 0, az = 0;
      fydetab_accel::mapChipToApplePortrait(mapMode, rx, ry, rz, ax, ay, az);
      // Notify the governors before CoreMotion starts the transition. Only
      // the boost hint is filtered, never the actual accelerometer report.
      if (boost.sample(ax, ay, az, nowUs()) &&
          !__atomic_load_n(&native_lid_closed, __ATOMIC_ACQUIRE) &&
          !__atomic_load_n(&gBacklightBlanked, __ATOMIC_ACQUIRE))
        __atomic_add_fetch(&native_rotation_activity, 1u, __ATOMIC_RELAXED);
      publishAccel(ax, ay, az);
      const char *posture = fydetab_accel::classifyApplePosture(ax, ay, az);
      if (!firstLogged) {
        firstLogged = true;
        lastPosture = posture;
        printf("fydetab-accel: sample0 raw16=(%d,%d,%d) chip=(%d,%d,%d) apple=(%d,%d,%d) [0.1mg] posture=%s sink=%u\n",
               static_cast<int>(rx16), static_cast<int>(ry16), static_cast<int>(rz16),
               static_cast<int>(rx), static_cast<int>(ry), static_cast<int>(rz),
               static_cast<int>(ax), static_cast<int>(ay), static_cast<int>(az),
               posture, gAccelSink ? 1u : 0u);
      } else if (posture != lastPosture && strcmp(posture, "Unknown") != 0 && postureLogs < 32u) {
        lastPosture = posture;
        ++postureLogs;
        printf("fydetab-accel: posture -> %s apple=(%d,%d,%d) chip=(%d,%d,%d) [0.1mg]\n",
               posture, static_cast<int>(ax), static_cast<int>(ay), static_cast<int>(az),
               static_cast<int>(rx), static_cast<int>(ry), static_cast<int>(rz));
      }
    } else if (++readErrs <= 4u) {
      printf("fydetab-accel: I2C3 read OUT_X_L failed (#%u)\n", readErrs);
    }
    IOSleep(accelMs);  // 20 Hz by default (fydetab-accel-ms)
  }
}

extern "C" void fydetab_rtc_early_init(void) {
  if (gRtcRegistered) return;
  unsigned enabled = 1;
  PE_parse_boot_argn("fydetab-power", &enabled, sizeof(enabled));
  if (!enabled) return;
  gRtcRegistered = true;
  initHardwareClocksAndMux(false, false, true);
  // The RTC owns I2C6. Prepare the shared radio clock once, before the
  // Bluetooth worker and other I2C6 clients start. Never change RTC time here.
  char btMode[8] = {};
  if (PE_parse_boot_arg_str("fydetab-bt", btMode, sizeof(btMode))) {
    if (const char *state = fydetab_power::prepareBtClkout(btMode, gI2c6, kAddrRtc))
      printf("fydetab-bt: HYM8563 CLKOUT %s\n", state);
  }
  if (&armdt_platform_clock_register) {
    armdt_platform_clock_register(hym8563Read, hym8563Write);
  }
  uint64_t secs = 0;
  if (hym8563Read(&secs) == 0) {
    unsigned y = 0, mo = 0, d = 0, wd = 0, h = 0, mi = 0, s = 0;
    epochToCivil(secs, y, mo, d, wd, h, mi, s);
    clock_set_calendar_microtime(static_cast<clock_sec_t>(secs), 0);
    printf("fydetab-power: HYM8563 RTC synced %04u-%02u-%02u %02u:%02u:%02u UTC (epoch %llu)\n",
           y, mo, d, h, mi, s, static_cast<unsigned long long>(secs));
  } else {
    printf("fydetab-power: HYM8563 RTC @ I2C6 0x51 unavailable or VL set\n");
  }
}

extern "C" void fydetab_power_start(void) {
  if (gStarted) return;
  gStarted = true;
  fydetab_rtc_early_init();

  // Pre-map shutdown/backlight/hall registers now so halt/panic paths never allocate or call ml_io_map.
  if (!gBacklightLock) gBacklightLock = IOLockAlloc();
  if (!gPwm3) gPwm3 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kPwm3Base), 0x1000));
  if (gPwm3 && gBacklightLock) {
    IOLockLock(gBacklightLock);
    snapshotPwm14Locked();
    IOLockUnlock(gBacklightLock);
  }
  if (!gSpi2) gSpi2 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kSpi2Base), 0x1000));
  if (!gGpio0) gGpio0 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kGpio0Base), 0x1000));
  if (!gGpio3) gGpio3 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(fydetab_backlight::kGpio3Base), 0x1000));
  if (!gPmu1Ioc) gPmu1Ioc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kPmu1IocBase), 0x1000));
  if (!gPmu2Ioc) gPmu2Ioc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kPmu2IocBase), 0x1000));
  if (!gBusIoc) gBusIoc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kBusIocBase), 0x1000));
  if (!gVccIo6Ioc) gVccIo6Ioc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kVccIo6IocBase), 0x1000));
  if (!gGpio4) gGpio4 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kGpio4Base), 0x1000));
  // GPIO4_B2 is PWM14_M1 and actively driven while the backlight is on; drop the reset-default pull-up now so that a disabled PWM14
  // can never float EN high again.
  if (gVccIo6Ioc && gBusIoc && fydetab_backlight::padIsPwm(rd32(gBusIoc, kBusIocGpio4BL))) backlightPadWrite(fydetab_backlight::kDropPullUp);

  unsigned backlightOn = 1;
  PE_parse_boot_argn("fydetab-backlight", &backlightOn, sizeof(backlightOn));
  if (backlightOn && gPwm3 && gBacklightLock) {
    thread_t t = nullptr;
    if (kernel_thread_start(backlightServiceThread, nullptr, &t) == KERN_SUCCESS && t) {
      thread_set_thread_name(t, "fydetab-backlight");
      thread_deallocate(t);
    }
  }

  unsigned powerOn = 1;
  PE_parse_boot_argn("fydetab-power", &powerOn, sizeof(powerOn));
  if (powerOn) {
    thread_t t = nullptr;
    if (kernel_thread_start(batteryThread, nullptr, &t) == KERN_SUCCESS && t) thread_deallocate(t);
  }

  unsigned touchOn = 1;
  PE_parse_boot_argn("fydetab-touch", &touchOn, sizeof(touchOn));
  if (touchOn) {
    thread_t t = nullptr;
    if (kernel_thread_start_priority(touchThread, nullptr, 92, &t) == KERN_SUCCESS && t) {
      thread_set_thread_name(t, "fydetab-touch");
      thread_deallocate(t);
    }
  }

  unsigned keysOn = 1;
  PE_parse_boot_argn("fydetab-keys", &keysOn, sizeof(keysOn));
  if (keysOn) {
    thread_t t = nullptr;
    if (kernel_thread_start(keysThread, nullptr, &t) == KERN_SUCCESS && t) {
      thread_set_thread_name(t, "fydetab-keys");
      thread_deallocate(t);
    }
  }

  unsigned accelOn = 1;
  PE_parse_boot_argn("fydetab-accel", &accelOn, sizeof(accelOn));
  if (accelOn) {
    thread_t t = nullptr;
    if (kernel_thread_start(accelThread, nullptr, &t) == KERN_SUCCESS && t) {
      thread_set_thread_name(t, "fydetab-accel");
      thread_deallocate(t);
    }
  }
}
