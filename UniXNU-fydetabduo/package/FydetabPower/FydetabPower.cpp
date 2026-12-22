// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// FydetabPower: RK3588S I2C4/5/6 peripheral drivers for Fyde Innovations Fydetab Duo:
//   - I2C6 (0xFEC80000, i2c6m3_xfer) @ 0x51: Haoyu HYM8563 RTC -> armdt_platform_clock_register + clock_set_calendar_microtime
//   - I2C5 (0xFEAD0000, i2c5m3_xfer) @ 0x0b: SBS-1.1 Smart Battery -> IOPMPowerSource (real %, mV, mA, charging)
//   - I2C4 (0xFEAC0000, i2c4m3_xfer) @ 0x48: Himax HX83121 TDDI Touch (GPIO1_PB5 IRQ, GPIO1_PB4 RST, 1600x2560)
//                                            -> native_touch_* seqlock + NativeHidInput digitizer sink
//
// Boot-args:
//   fydetab-power=0|1   enable RTC + SBS battery (default 1)
//   fydetab-touch=0|1   enable Himax I2C4 touchscreen (default 1)
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds)) __attribute__((weak_import));

// Strong touch-screen seqlock symbols consumed by NativeHidInput (overriding weak stubs in FydetabHidProbe.cpp).
extern "C" {
volatile uint32_t native_touch_seq = 0;
volatile uint32_t native_touch_count = 0;
volatile uint32_t native_touch_hid_reports = 0;
volatile int native_touch_xs[12] = {};
volatile int native_touch_ys[12] = {};
volatile int native_touch_ids[12] = {};
}

namespace {

void (*volatile gTouchSink)(void *) = nullptr;
void *volatile gTouchSinkCtx = nullptr;

// ---- RK3588S MMIO addresses (verified against edk2-rk3588 RK3588.h & Soc.h) ----
constexpr uint64_t kCruBase     = 0xfd7c0000ull;
constexpr uint64_t kBusIocBase  = 0xfd5f8000ull;
constexpr uint64_t kGpio1Base   = 0xfec20000ull;
constexpr uint64_t kI2c4Base    = 0xfeac0000ull;
constexpr uint64_t kI2c5Base    = 0xfead0000ull;
constexpr uint64_t kI2c6Base    = 0xfec80000ull;

constexpr uint32_t kCruClkGateCon = 0x0800;
constexpr uint32_t kBusIocGpio1AL = 0x0020;  // GPIO1_PA2/PA3 = i2c4m3 (func 9)
constexpr uint32_t kBusIocGpio1BH = 0x002c;  // GPIO1_PB6/PB7 = i2c5m3 (func 9)
constexpr uint32_t kBusIocGpio4BL = 0x0088;  // GPIO4_PB0/PB1 = i2c6m3 (func 9)

constexpr uint32_t kGpioSwportDrL  = 0x0000;
constexpr uint32_t kGpioSwportDdrL = 0x0008;
constexpr uint32_t kGpioExtPort    = 0x0070;

constexpr uint8_t kAddrHimax = 0x48;
constexpr uint8_t kAddrSbs   = 0x0b;
constexpr uint8_t kAddrRtc   = 0x51;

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
  volatile uint32_t *base = nullptr;
  IOLock *lock = nullptr;
  uint32_t cfg = 0;
  bool ready = false;
  static constexpr uint64_t kTimeoutUs = 50000;

  bool init(uint64_t p, uint32_t khz) {
    if (ready) return true;
    phys = p;
    targetKhz = khz;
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
    cfg = (1u << 8) | (1u << 12);  // SDA_CFG(1) | STA_CFG(1)
    if (!force && rd32(base, kClkDiv) != 0) return;
    // RK3588 CLK_I2C_SEL defaults to 100 MHz (or 200 MHz); compute conservative divider for targetKhz.
    const uint32_t clkRate = 100000000u;
    const uint64_t rateKhz = clkRate / 1000u;
    const uint64_t sclKhz = targetKhz;
    const uint32_t minTotal = divUp(rateKhz, sclKhz * 8u);
    uint32_t minHigh = divUp(rateKhz * (targetKhz >= 400 ? 900u : 5000u), 8000000ull);
    uint32_t minLow  = divUp(rateKhz * (targetKhz >= 400 ? 1600u : 5000u), 8000000ull);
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

RkI2c gI2c4, gI2c5, gI2c6;
volatile uint32_t *gCru = nullptr;
volatile uint32_t *gBusIoc = nullptr;
volatile uint32_t *gGpio1 = nullptr;

void ungateCruClock(uint32_t gateId) {
  if (!gCru) return;
  const uint32_t con = gateId / 16u;
  const uint32_t bit = gateId % 16u;
  wr32(gCru, kCruClkGateCon + con * 4u, 1u << (bit + 16u));  // write 0 to gate bit -> ungate
}

void initHardwareClocksAndMux(bool wantI2c4, bool wantI2c5, bool wantI2c6) {
  if (!gCru) gCru = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kCruBase), 0x1000));
  if (!gBusIoc) gBusIoc = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kBusIocBase), 0x1000));
  if (wantI2c4) {
    ungateCruClock(171);  // PCLK_I2C4_GATE
    ungateCruClock(179);  // CLK_I2C4_GATE
    if (gBusIoc) {
      wr32(gBusIoc, kBusIocGpio1AL, (0xff00u << 16) | 0x9900u);  // GPIO1_PA2/PA3 = func 9 (i2c4m3)
      wr32(gBusIoc, kBusIocGpio1BH, (0x00ffu << 16) | 0x0000u);  // GPIO1_PB4/PB5 = func 0 (Himax RST/IRQ GPIO)
    }
    gI2c4.init(kI2c4Base, 400);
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

  const OSSymbol *kRawCur = nullptr;
  const OSSymbol *kRawMax = nullptr;
  const OSSymbol *kDesign = nullptr;
  const OSSymbol *kFull   = nullptr;
  const OSSymbol *kInstAmp = nullptr;
  const OSSymbol *kTemp   = nullptr;

 public:
  bool init() override {
    if (!IOPMPowerSource::init()) return false;
    kRawCur  = OSSymbol::withCString("AppleRawCurrentCapacity");
    kRawMax  = OSSymbol::withCString("AppleRawMaxCapacity");
    kDesign  = OSSymbol::withCString("DesignCapacity");
    kFull    = OSSymbol::withCString("FullyCharged");
    kInstAmp = OSSymbol::withCString("InstantAmperage");
    kTemp    = OSSymbol::withCString("Temperature");
    return true;
  }

  void apply(const SbsReading &r) {
    const bool discharging = (r.status & 0x0040u) != 0 || r.currentMa < 0;
    const bool full = (r.status & 0x0020u) != 0 || r.rsoc >= 100;
    const bool external = !discharging || r.currentMa > 0;
    const bool charging = external && !full && r.currentMa > 0;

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
    updateStatus();
  }
};

OSDefineMetaClassAndStructors(FydetabBattery, IOPMPowerSource)

namespace {

FydetabBattery *gBattery = nullptr;

void batteryThread(void *, wait_result_t) {
  initHardwareClocksAndMux(false, true, false);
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
  gBattery->apply(first);
  gBattery->registerService();

  unsigned logEvery = 0;
  for (;;) {
    IOSleep(5000);
    SbsReading cur;
    if (sbsPoll(cur)) {
      gBattery->apply(cur);
      if ((++logEvery % 12u) == 0u) {
        printf("fydetab-power: battery %u%% %u mV %d mA status=%#x\n",
               cur.rsoc, cur.voltageMv, cur.currentMa, cur.status);
      }
    }
  }
}

// ---- Himax HX83121 Touchscreen (I2C4 @ 0x48, GPIO1_PB5 IRQ low, GPIO1_PB4 RST high) ----
constexpr int kPanelW = 1600;
constexpr int kPanelH = 2560;
constexpr unsigned kMaxFingers = 10;

bool himaxReadStack(uint8_t *buf, unsigned len) {
  const uint8_t dis[2] = {0x11, 0x00};
  const uint8_t en[2]  = {0x11, 0x01};
  if (gI2c4.writeReg(kAddrHimax, dis, 2, true) != 0) return false;
  const int r = gI2c4.readReg(kAddrHimax, 0x30, buf, len, true);
  (void)gI2c4.writeReg(kAddrHimax, en, 2, true);
  return r == 0;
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
  initHardwareClocksAndMux(true, false, false);
  if (!gGpio1) gGpio1 = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kGpio1Base), 0x100));
  if (!gGpio1 || !gI2c4.ready) return;

  // Ensure GPIO1_PB4 (pin 12, RST) is HIGH and GPIO1_PB5 (pin 13, IRQ) is input.
  wr32(gGpio1, kGpioSwportDrL,  (1u << (12 + 16)) | (1u << 12));
  wr32(gGpio1, kGpioSwportDdrL, (1u << (12 + 16)) | (1u << 12) | (1u << (13 + 16)));
  IOSleep(20);

  uint8_t buf[68] = {};
  bool probed = himaxReadStack(buf, sizeof(buf));
  if (!probed) {
    // One clean reset pulse on GPIO1_PB4 if controller did not ACK on first read.
    wr32(gGpio1, kGpioSwportDrL, (1u << (12 + 16)));
    IOSleep(20);
    wr32(gGpio1, kGpioSwportDrL, (1u << (12 + 16)) | (1u << 12));
    IOSleep(120);
    probed = himaxReadStack(buf, sizeof(buf));
  }
  if (!probed) {
    printf("fydetab-touch: Himax @ I2C4 0x48 did not ACK (CLKDIV=%#x EXT=%#x)\n",
           rd32(gI2c4.base, kClkDiv), rd32(gGpio1, kGpioExtPort));
    return;
  }
  printf("fydetab-touch: Himax HX83121 online @ I2C4 0x48 (irq=%u, hdr=%02x %02x %02x %02x)\n",
         (rd32(gGpio1, kGpioExtPort) >> 13) & 1u, buf[0], buf[1], buf[2], buf[3]);

  unsigned active = 0;
  unsigned logged = 0;
  unsigned badLogged = 0;
  unsigned idleTicks = 0;

  for (;;) {
    const bool irqLow = ((rd32(gGpio1, kGpioExtPort) >> 13) & 1u) == 0;
    if (!irqLow && active == 0) {
      IOSleep(8);
      continue;
    }
    if (!irqLow && active > 0) {
      if (++idleTicks >= 6) {  // ~24 ms without IRQ while fingers were down -> lift all
        active = 0;
        idleTicks = 0;
        int z[kMaxFingers] = {};
        publishTouch(0, z, z, z);
      }
      IOSleep(4);
      continue;
    }
    idleTicks = 0;
    memset(buf, 0, sizeof(buf));
    if (!himaxReadStack(buf, sizeof(buf))) {
      IOSleep(8);
      continue;
    }
    unsigned pktLen = 0;
    if (himaxChecksumOk(buf, 68)) pktLen = 68;
    else if (himaxChecksumOk(buf, 56)) pktLen = 56;
    if (!pktLen) {
      if (badLogged < 3) {
        ++badLogged;
        printf("fydetab-touch: irq packet bad csum: %02x %02x %02x %02x | [52..55]=%02x %02x %02x %02x\n",
               buf[0], buf[1], buf[2], buf[3], buf[52], buf[53], buf[54], buf[55]);
      }
      IOSleep(4);
      continue;
    }
    // Check raw_data_sel (buf[52] >> 4): 0x00 = normal coordinate event.
    const uint8_t pointByte = buf[52];
    const uint8_t fingerNum = pointByte & 0x0fu;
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
    if (count > 0 || active > 0) {
      if (count > 0 && logged < 8) {
        ++logged;
        printf("fydetab-touch: contact #%u n=%u (%d,%d) pkt=%u\n", logged, count, xs[0], ys[0], pktLen);
      }
      active = count;
      publishTouch(count, ids, xs, ys);
    }
    IOSleep(4);
  }
}

bool gRtcRegistered = false;
bool gStarted = false;

}  // namespace

extern "C" void native_touch_set_sink(void (*sink)(void *), void *ctx) {
  gTouchSinkCtx = ctx;
  __asm__ volatile("dmb ish" ::: "memory");
  gTouchSink = sink;
}

extern "C" void fydetab_rtc_early_init(void) {
  if (gRtcRegistered) return;
  unsigned enabled = 1;
  PE_parse_boot_argn("fydetab-power", &enabled, sizeof(enabled));
  if (!enabled) return;
  gRtcRegistered = true;
  initHardwareClocksAndMux(false, false, true);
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
    if (kernel_thread_start(touchThread, nullptr, &t) == KERN_SUCCESS && t) thread_deallocate(t);
  }
}
