// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// FydetabAudio: Everest ES8323 (ES8388-compatible) on I2C7 + I2S0 for Fyde Innovations Fydetab Duo (RK3588S).
//
// Authoritative Fydetab Duo pinout (refs/linux-fydetabduo/arch/arm64/boot/dts/rockchip/rk3588s-fydetab_duo.dts
// & docs/hw-index/devices.md):
//   - Codec       : Everest ES8323 @ I2C7 (0xfec90000) 7-bit address 0x11; i2c7m0 = GPIO1_D0 (SCL), GPIO1_D1 (SDA), func 9
//   - I2S0 (8ch)  : 0xfe470000 (PD_AUDIO domain 38), MCLK = 12.288 MHz (GPLL / 4 = 297 MHz, frac 512/12375)
//                   GPIO1_C2=MCLK(1), GPIO1_C3=SCLK(1), GPIO1_C5=LRCK(1), GPIO1_C7=SDO0(1), GPIO1_D4=SDI0(2)
//   - Headphone   : LOUT1 / ROUT1, amp enable hp-con-gpio = GPIO4_A4 (bank 4 pin 4, active-high)
//   - Speaker     : LOUT2 / ROUT2, amp enable spk-con-gpio = GPIO4_A5 (bank 4 pin 5, active-high)
//                   [SAFETY: NEVER touch GPIO4_A2 (EVB10's spk-con) — on Fydetab Duo GPIO4_A2 is main vcc_5v0!]
//   - Jack detect : hp-det-gpio = GPIO1_C0 (bank 1 pin 16, active-low: 0 = headphones plugged in, 1 = speaker)
//   - PDM1        : optional digital microphones on GPIO1_B3 (CLK1) and GPIO1_B2 (SDI3), mux 2
//
// Derived from UniXNU-evb10 Evb10Audio.cpp & UniXNU-sheng ShengAudioService.cpp (BSD-2-Clause-Patent).
// Publishes IOService class "Evb10Audio" for CoreAudio HAL plug-in Evb10Audio.driver.
//
// Boot-args:
//   evb10-audio=N          0: disabled; 1: I2C7 probe only; 2: I2S0 tone check; 4: full IOService (default 4)
//   evb10-audio-addr=N     codec 7-bit I2C address (default 0x11)
//   evb10-audio-khz=N      I2C7 SCL rate 100..400 (default 100)
//   evb10-audio-ms=N       level-2 tone duration ms (default 2000)
//   evb10-audio-out=N      0: auto via GPIO1_C0 hp-det (default), 1: headphone only, 2: speaker only, 3: both
//   evb10-audio-vol=N      ES8323 LOUT1/ROUT1/LOUT2/ROUT2 analog volume 0..33 (30 = 0 dB, 1.5 dB/step; default 28)
//   evb10-audio-linger=N   ms hardware stays powered after last StopIO (default 3000)
//   evb10-audio-selftest=N with level 4: play a 480 Hz triangle wave through the rings for N seconds (1..120)
//   fydetab-pdm=0|1        level 4 only: select PDM1 for actual HAL input reads (default 1)
//   fydetab-mic-gain=1|16  PDM1 only: boost weak inputs, compress strong ones (default 16)
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "Evb10AudioAbi.h"
#include "FydetabPdm.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
extern "C" void thread_set_thread_name(thread_t thread, const char *name);
extern "C" void thread_deallocate(thread_t thread);
extern "C" kern_return_t thread_terminate(thread_t thread);
extern "C" thread_t current_thread(void);

namespace {

constexpr uint64_t kI2c7 = 0xfec90000ULL;
constexpr uint64_t kBusIoc = 0xfd5f8000ULL;
constexpr uint64_t kCru = 0xfd7c0000ULL;

// Rockchip RK3399/RK3588 I2C controller registers
enum : uint32_t {
  kCon = 0x00, kClkDiv = 0x04, kMrxAddr = 0x08, kMrxRaddr = 0x0c, kMtxCnt = 0x10, kMrxCnt = 0x14, kIen = 0x18, kIpd = 0x1c,
  kTxData = 0x100, kRxData = 0x200,
};
enum : uint32_t {
  kConEn = 1u << 0, kConStart = 1u << 3, kConStop = 1u << 4, kConLastAck = 1u << 5, kConActAck = 1u << 6,
  kModeTx = 0, kModeTrx = 1, kModeRx = 2,
  kIntMbtf = 1u << 2, kIntMbrf = 1u << 3, kIntStart = 1u << 4, kIntStop = 1u << 5, kIntNak = 1u << 6, kIntAll = 0x7f,
};
constexpr unsigned kFifo = 32;

volatile uint32_t *gI2c, *gIoc, *gCru;

inline uint32_t rd(volatile uint32_t *base, uint32_t off) { return base[off / 4]; }
inline void wr(volatile uint32_t *base, uint32_t off, uint32_t value) { base[off / 4] = value; }

uint64_t nowUs() {
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

uint32_t divUp(uint64_t a, uint64_t b) { return static_cast<uint32_t>((a + b - 1) / b); }

// ---------------------------------------------------------------------------------------------------------------- I2C7

struct I2c {
  unsigned cfg = 0;
  static constexpr uint64_t kTimeoutUs = 100000;

  void disable() {
    wr(gI2c, kIen, 0);
    wr(gI2c, kIpd, kIntAll);
    wr(gI2c, kCon, 0);
  }

  bool setSpeed(uint32_t sclRate, uint32_t clkRate) {
    unsigned startSetup = 0;
    uint32_t minLowNs, minHighNs, maxRiseNs, maxFallNs;
    if (sclRate <= 100000 && sclRate >= 1000) {
      startSetup = 1; minLowNs = 4700; minHighNs = 4000; maxRiseNs = 1000; maxFallNs = 300;
    } else if (sclRate <= 400000 && sclRate >= 100000) {
      minLowNs = 1300; minHighNs = 600; maxRiseNs = 300; maxFallNs = 300;
    } else {
      return false;
    }
    const uint64_t rateKhz = divUp(clkRate, 1000);
    const uint64_t sclKhz = divUp(sclRate, 1000);
    const uint32_t minTotal = divUp(rateKhz, sclKhz * 8);
    uint32_t minHigh = divUp(rateKhz * (maxRiseNs + minHighNs), 8ULL * 1000000);
    uint32_t minLow = divUp(rateKhz * (maxFallNs + minLowNs), 8ULL * 1000000);
    minHigh = minHigh < 1 ? 2 : minHigh;
    minLow = minLow < 1 ? 2 : minLow;
    const uint32_t minHold = minHigh + minLow;
    uint32_t high, low;
    if (minHold >= minTotal) {
      high = minHigh; low = minLow;
    } else {
      const uint32_t extra = minTotal - minHold;
      const uint32_t extraLow = divUp(static_cast<uint64_t>(minLow) * extra, minHold);
      low = minLow + extraLow;
      high = minHigh + (extra - extraLow);
    }
    high--; low--;
    if (high > 0xffff || low > 0xffff) return false;
    cfg = (1u << 8) | (startSetup << 12);
    wr(gI2c, kClkDiv, (high << 16) | low);
    return true;
  }

  int waitIpd(uint32_t bit, uint32_t alsoNak) {
    const uint64_t began = nowUs();
    for (;;) {
      const uint32_t ipd = rd(gI2c, kIpd);
      if ((alsoNak & kIntNak) && (ipd & kIntNak)) {
        wr(gI2c, kIpd, kIntNak);
        return -2;
      }
      if (ipd & bit) {
        wr(gI2c, kIpd, bit);
        return 0;
      }
      if (nowUs() - began > kTimeoutUs) return -1;
      IODelay(1);
    }
  }

  int startBit(uint32_t con) {
    wr(gI2c, kIpd, kIntAll);
    wr(gI2c, kIen, kIntStart);
    wr(gI2c, kCon, kConEn | kConStart | cfg | con);
    const int r = waitIpd(kIntStart, 0);
    if (r) return r;
    wr(gI2c, kCon, kConEn | cfg | con);
    return 0;
  }

  int stopBit() {
    wr(gI2c, kIpd, kIntAll);
    wr(gI2c, kCon, kConEn | cfg | kConStop);
    wr(gI2c, kIen, kIntStop);
    const int r = waitIpd(kIntStop, 0);
    IODelay(1);
    return r;
  }

  int write(uint8_t chip, const uint8_t *buf, unsigned len) {
    unsigned remain = len + 1;
    bool first = true, next = false;
    while (remain) {
      const unsigned now = remain > kFifo ? kFifo : remain;
      const unsigned words = (now + 3) / 4;
      for (unsigned i = 0; i < words; ++i) {
        uint32_t data = 0;
        for (unsigned j = 0; j < 4; ++j) {
          if (i * 4 + j == now) break;
          if (first && i == 0 && j == 0) data |= static_cast<uint32_t>(chip) << 1;
          else data |= static_cast<uint32_t>(*buf++) << (j * 8);
        }
        wr(gI2c, kTxData + i * 4, data);
      }
      first = false;
      if (!next) {
        const int r = startBit(kConEn | (kModeTx << 1));
        if (r) return r;
        next = true;
      } else {
        wr(gI2c, kCon, kConEn | (kModeTx << 1) | cfg);
      }
      wr(gI2c, kIen, kIntMbtf | kIntNak);
      wr(gI2c, kMtxCnt, now);
      const int r = waitIpd(kIntMbtf, kIntNak);
      if (r) return r;
      remain -= now;
    }
    return 0;
  }

  int read(uint8_t chip, uint8_t *buf, unsigned len, bool snd) {
    unsigned remain = len;
    bool chunk = false;
    if (snd) wr(gI2c, kCon, 0);
    wr(gI2c, kMrxAddr, (1u << 24) | (static_cast<uint32_t>(chip) << 1) | 1u);
    wr(gI2c, kMrxRaddr, 0);
    while (remain) {
      uint32_t con;
      unsigned now;
      if (remain > kFifo) {
        con = kConEn;
        now = kFifo;
      } else {
        con = kConEn | kConLastAck;
        now = remain;
      }
      const unsigned words = (now + 3) / 4;
      if (chunk) {
        con |= kModeRx << 1;
        wr(gI2c, kCon, con | cfg);
      } else {
        con |= kModeTrx << 1;
        const int r = startBit(con);
        if (r) return r;
      }
      wr(gI2c, kIen, kIntMbrf | kIntNak);
      wr(gI2c, kMrxCnt, now);
      const int r = waitIpd(kIntMbrf, kIntNak);
      if (r) return r;
      for (unsigned i = 0; i < words; ++i) {
        const uint32_t data = rd(gI2c, kRxData + i * 4);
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

  int xfer(uint8_t chip, const uint8_t *wbuf, unsigned wlen, uint8_t *rbuf, unsigned rlen) {
    int r = 0;
    cfg |= kConActAck;
    if (wlen) r = write(chip, wbuf, wlen);
    if (!r && rlen) r = read(chip, rbuf, rlen, wlen != 0);
    stopBit();
    disable();
    return r;
  }

  bool probe(uint8_t chip) {
    uint8_t dummy = 0;
    cfg |= kConActAck;
    const int r = write(chip, &dummy, 0);
    stopBit();
    disable();
    return r == 0;
  }
} gBus;

// ---------------------------------------------------------------------------------------------------------------- ES8323 codec

uint8_t gAddr = 0x11;

int codecRead(uint8_t reg, uint8_t *value) { return gBus.xfer(gAddr, &reg, 1, value, 1); }
int codecWrite(uint8_t reg, uint8_t value) {
  const uint8_t w[2] = {reg, value};
  return gBus.xfer(gAddr, w, 2, nullptr, 0);
}

uint8_t gRegs[0x35];

uint32_t clockRate() {
  const uint32_t sel = rd(gCru, 0x398), g10 = rd(gCru, 0x828), g11 = rd(gCru, 0x82c);
  printf("fydetab: audio: CRU sel38 %08x gate10 %08x gate11 %08x (i2c7: %s MHz, pclk %s, clk %s)\n", sel, g10, g11,
         (sel >> 12) & 1 ? "100" : "200", (g10 >> 14) & 1 ? "GATED" : "on", (g11 >> 6) & 1 ? "GATED" : "on");
  if ((g10 >> 14) & 1) wr(gCru, 0x828, 1u << (14 + 16));
  if ((g11 >> 6) & 1) wr(gCru, 0x82c, 1u << (6 + 16));
  return (sel >> 12) & 1 ? 100000000u : 200000000u;
}

void iocSet(uint32_t off, uint32_t mask, uint32_t bits, const char *what) {
  const uint32_t before = rd(gIoc, off);
  if ((before & mask) != (bits & mask)) wr(gIoc, off, (mask << 16) | (bits & mask));
  printf("fydetab: audio: IOC %02x (%s) %08x -> %08x\n", off, what, before, rd(gIoc, off));
}

void i2cPins() {
  // GPIO1_D0 / D1: func 9 = I2C7 (i2c7m0)
  iocSet(0x38, 0x00ff, 0x0099, "GPIO1D_L: D0 D1 = I2C7");
}

void dumpRegisters() {
  unsigned failed = 0;
  for (unsigned r = 0; r < sizeof gRegs; ++r) {
    if (codecRead(static_cast<uint8_t>(r), &gRegs[r])) ++failed;
  }
  for (unsigned r = 0; r < sizeof gRegs; r += 8) {
    char line[96];
    unsigned at = 0;
    for (unsigned i = r; i < r + 8 && i < sizeof gRegs; ++i) at += static_cast<unsigned>(snprintf(line + at, sizeof line - at, " %02x", gRegs[i]));
    printf("fydetab: audio: regs %02x:%s\n", r, line);
  }
  printf("fydetab: audio: ES8323 register dump: %u of %u reads failed\n", failed, static_cast<unsigned>(sizeof gRegs));
}

void writeCheck() {
  constexpr uint8_t kReg = 0x2e;
  uint8_t before = 0, after = 0, restored = 0;
  int r = codecRead(kReg, &before);
  if (r) {
    printf("fydetab: audio: write check: first read of %02x failed (%d)\n", kReg, r);
    return;
  }
  const uint8_t test = (before & 0x3f) == 0x15 ? 0x0a : 0x15;
  const int w = codecWrite(kReg, test);
  r = codecRead(kReg, &after);
  const int w2 = codecWrite(kReg, before);
  const int r2 = codecRead(kReg, &restored);
  printf("fydetab: audio: write check reg %02x: was %02x, wrote %02x (%d), read %02x (%d), restored %02x (%d): %s\n", kReg, before,
         test, w, after, r, restored, r2,
         (!w && !r && !w2 && !r2 && (after & 0x3f) == test && restored == before) ? "PASS" : "FAIL");
}

// ---------------------------------------------------------------------------------------------------------------- I2S0 & PD_AUDIO

constexpr uint64_t kPmuPhys = 0xfd8d8000ULL, kGrfPhys = 0xfd58c000ULL, kI2s0Phys = 0xfe470000ULL;
volatile uint32_t *gPmu, *gGrf, *gI2s;

// RK3588 PMU domain 38 (PD_AUDIO):
//   pwr 0x150 bit 4, req 0x110 bit 1, ack 0x118 bit 17, idle 0x120 bit 17, repair 0x290 bit 19 (1 = on), mem 0x1a8 bit 28 (0 = on)
enum : uint32_t { kPmuReq = 0x110, kPmuAck = 0x118, kPmuIdle = 0x120, kPmuPwr = 0x150, kPmuMem = 0x1a8, kPmuRepair = 0x290 };
constexpr uint32_t kPdPwrBit = 1u << 4, kPdReqBit = 1u << 1, kPdAckBit = 1u << 17, kPdIdleBit = 1u << 17, kPdOnBit = 1u << 19;

enum : uint32_t { kSel24 = 0x360, kSel25 = 0x364, kSel26 = 0x368, kSel28 = 0x370, kGate7 = 0x81c, kGrfMclkOut = 0x318 };
constexpr unsigned kGpllCon = 112;

enum : uint32_t {
  kIsTxcr = 0x00, kIsRxcr = 0x04, kIsCkr = 0x08, kIsTxFifo = 0x0c, kIsDmacr = 0x10, kIsIntcr = 0x14, kIsIntsr = 0x18, kIsXfer = 0x1c,
  kIsClr = 0x20, kIsTxdr = 0x24, kIsRxdr = 0x28, kIsRxFifo = 0x2c, kIsTdmTx = 0x30, kIsTdmRx = 0x34, kIsClkdiv = 0x38,
};

inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

void maskWrite(volatile uint32_t *base, uint32_t off, uint32_t mask, uint32_t bits) {
  wr(base, off, (mask << 16) | (bits & mask));
  dsb();
}

uint64_t pllHz(unsigned con) {
  const uint32_t c0 = gCru[con], c1 = gCru[con + 1], c2 = gCru[con + 2];
  const uint64_t m = c0 & 0x3ff, p = c1 & 0x3f, s = (c1 >> 6) & 7, k = c2 & 0xffff;
  if (!p || (c1 & (1u << 13))) return 0;
  return ((24000000ull * (m * 65536 + k)) / 65536 / p) >> s;
}

uint64_t gcd(uint64_t a, uint64_t b) {
  while (b) {
    const uint64_t t = a % b;
    a = b;
    b = t;
  }
  return a;
}

uint32_t pmu(uint32_t off) { return rd(gPmu, off); }

template <typename Condition> bool waitUs(unsigned limit, Condition done) {
  for (unsigned t = 0; t <= limit; t += 10) {
    if (done()) return true;
    IODelay(10);
  }
  return false;
}

bool ensureAudioDomainOn() {
  if ((pmu(kPmuRepair) & kPdOnBit) != 0) {
    printf("fydetab: audio: PD_AUDIO(38) already on (pwr %08x req %08x ack %08x idle %08x repair %08x mem %08x)\n",
           pmu(kPmuPwr), pmu(kPmuReq), pmu(kPmuAck), pmu(kPmuIdle), pmu(kPmuRepair), pmu(kPmuMem));
    return true;
  }
  printf("fydetab: audio: PD_AUDIO(38) off (pwr %08x repair %08x idle %08x ack %08x), powering on\n",
         pmu(kPmuPwr), pmu(kPmuRepair), pmu(kPmuIdle), pmu(kPmuAck));
  wr(gPmu, kPmuPwr, kPdPwrBit << 16);  // bit 4 = 0: power on
  dsb();
  if (!waitUs(10000, [] { return (pmu(kPmuRepair) & kPdOnBit) != 0; })) {
    printf("fydetab: audio: PD_AUDIO(38) failed to power on (repair %08x)\n", pmu(kPmuRepair));
    return false;
  }
  wr(gPmu, kPmuReq, kPdReqBit << 16);  // withdraw idle request
  dsb();
  if (!waitUs(10000, [] { return (pmu(kPmuAck) & kPdAckBit) == 0 && (pmu(kPmuIdle) & kPdIdleBit) == 0; })) {
    printf("fydetab: audio: PD_AUDIO(38) stayed idle (ack %08x idle %08x)\n", pmu(kPmuAck), pmu(kPmuIdle));
    return false;
  }
  printf("fydetab: audio: PD_AUDIO(38) powered on (pwr %08x repair %08x ack %08x idle %08x)\n",
         pmu(kPmuPwr), pmu(kPmuRepair), pmu(kPmuAck), pmu(kPmuIdle));
  return true;
}

bool startMclk() {
  const uint32_t mclk = 12288000;
  const uint64_t gpll = pllHz(kGpllCon);
  if (!gpll) {
    printf("fydetab: audio: GPLL is off\n");
    return false;
  }
  uint32_t div = static_cast<uint32_t>(gpll / (20ull * mclk));
  if (div < 1) div = 1;
  if (div > 32) div = 32;
  const uint64_t src = gpll / div;
  const uint64_t g = gcd(mclk, src);
  uint64_t n = mclk / g, m = src / g;
  while (m > 0xffff || n > 0xffff) {
    n >>= 1;
    m >>= 1;
  }
  const uint32_t gate = rd(gCru, kGate7);
  printf("fydetab: audio: GPLL %llu Hz, /%u = %llu Hz, frac %llu/%llu -> %llu Hz; CLKGATE_CON(7) was %08x\n",
         static_cast<unsigned long long>(gpll), div, static_cast<unsigned long long>(src),
         static_cast<unsigned long long>(n), static_cast<unsigned long long>(m),
         static_cast<unsigned long long>(src * n / m), gate);
  maskWrite(gCru, kSel24, (1u << 9) | (0x1fu << 4), ((div - 1) << 4));
  wr(gCru, kSel25, static_cast<uint32_t>((n << 16) | m));
  dsb();
  maskWrite(gCru, kSel26, 3, 1);       // fractional divider
  maskWrite(gCru, kSel28, 3u << 2, 0);  // MCLK out = tx clock
  maskWrite(gCru, kGate7, 0x00f3, 0);   // ungate audio root + i2s0 tx/frac/mclk
  const uint32_t grf = rd(gGrf, kGrfMclkOut);
  maskWrite(gGrf, kGrfMclkOut, 1, 0);   // enable MCLK output to pin
  printf("fydetab: audio: CRU sel24 %08x sel25 %08x sel26 %08x sel28 %08x gate7 %08x; SYS_GRF 318 %08x -> %08x\n",
         rd(gCru, kSel24), rd(gCru, kSel25), rd(gCru, kSel26), rd(gCru, kSel28), rd(gCru, kGate7), grf, rd(gGrf, kGrfMclkOut));
  return true;
}

void i2sPins() {
  // Identical to rk3588-base-pinctrl.dtsi i2s0_* pins; also ensure GPIO1_C0 (hp-det) is GPIO func 0.
  iocSet(0x30, 0xff0f, 0x1100, "GPIO1C_L: C0=GPIO(hp-det) C2=I2S0_MCLK C3=I2S0_SCLK");
  iocSet(0x34, 0xf0f0, 0x1010, "GPIO1C_H: C5=I2S0_LRCK C7=I2S0_SDO0");
  iocSet(0x3c, 0x000f, 0x0002, "GPIO1D_H: D4=I2S0_SDI0");
  // Fydetab Duo amplifier enables: GPIO4_A4 = hp-con, GPIO4_A5 = spk-con (BUS_IOC 0x84 = GPIO4A_IOMUX_SEL_H)
  iocSet(0x84, 0x00ff, 0x0000, "GPIO4A_H: A4=GPIO(hp-con) A5=GPIO(spk-con)");
}

void dumpI2s(const char *when) {
  printf("fydetab: audio: I2S0 %s: TXCR %08x RXCR %08x CKR %08x CLKDIV %08x DMACR %08x INTCR %08x INTSR %08x XFER %08x TXFIFO %08x RXFIFO %08x\n",
         when, rd(gI2s, kIsTxcr), rd(gI2s, kIsRxcr), rd(gI2s, kIsCkr), rd(gI2s, kIsClkdiv), rd(gI2s, kIsDmacr),
         rd(gI2s, kIsIntcr), rd(gI2s, kIsIntsr), rd(gI2s, kIsXfer), rd(gI2s, kIsTxFifo), rd(gI2s, kIsRxFifo));
}

void i2sSetup() {
  wr(gI2s, kIsXfer, 0);
  wr(gI2s, kIsClr, 3);
  for (unsigned i = 0; i < 1000 && (rd(gI2s, kIsClr) & 3); ++i) IODelay(1);
  const uint32_t fields = 0x1fu | (3u << 15) | (1u << 14) | (1u << 12) | (1u << 11) | (3u << 9) | (3u << 7) | (3u << 5);
  wr(gI2s, kIsTxcr, (rd(gI2s, kIsTxcr) & ~fields) | 15u);
  wr(gI2s, kIsRxcr, (rd(gI2s, kIsRxcr) & ~fields) | 15u);
  const uint32_t ckr = (rd(gI2s, kIsCkr) & ~((3u << 28) | (1u << 27) | (7u << 24) | 0xffffu)) | (1u << 28) | (63u << 8) | 63u;
  wr(gI2s, kIsCkr, ckr);
  wr(gI2s, kIsClkdiv, (rd(gI2s, kIsClkdiv) & ~0xffffu) | (3u << 8) | 3u);
  wr(gI2s, kIsDmacr, 0);
  wr(gI2s, kIsIntcr, (1u << 2) | (1u << 18));
  dsb();
}

int sineSample(uint32_t k) {
  static const int16_t q[13] = {0, 1069, 2120, 3135, 4096, 4987, 5793, 6499, 7094, 7568, 7913, 8122, 8192};
  k %= 48;
  const uint32_t a = k % 24;
  const int v = q[a <= 12 ? a : 24 - a];
  return k < 24 ? v : -v;
}

struct RxStats {
  uint32_t words = 0;
  int32_t min[2] = {32767, 32767}, max[2] = {-32768, -32768};
  int64_t sum[2] = {0, 0}, sumsq[2] = {0, 0};
  void add(uint32_t w) {
    ++words;
    for (int i = 0; i < 2; ++i) {
      const int32_t v = static_cast<int16_t>(i ? (w >> 16) : (w & 0xffff));
      if (v < min[i]) min[i] = v;
      if (v > max[i]) max[i] = v;
      sum[i] += v;
      sumsq[i] += static_cast<int64_t>(v) * v;
    }
  }
};

uint32_t isqrt(uint64_t v) {
  uint64_t r = 0, bit = 1ull << 62;
  while (bit > v) bit >>= 2;
  while (bit) {
    if (v >= r + bit) {
      v -= r + bit;
      r = (r >> 1) + bit;
    } else {
      r >>= 1;
    }
    bit >>= 2;
  }
  return static_cast<uint32_t>(r);
}

// Fydetab Duo board GPIOs (from rk3588s-fydetab_duo.dts):
//   hp-con-gpio  = GPIO4_A4 (bank 4 pin 4, active-high)
//   spk-con-gpio = GPIO4_A5 (bank 4 pin 5, active-high)  [NOTE: GPIO4_A2 is main 5V rail vcc_5v0 — NEVER touch!]
//   hp-det-gpio  = GPIO1_C0 (bank 1 pin 16, active-low: 0 = plugged in, 1 = speaker)
constexpr uint64_t kGpio1Phys = 0xfec20000ULL, kGpio4Phys = 0xfec50000ULL;
volatile uint32_t *gGpio1, *gGpio4;
constexpr unsigned kHpCon = 4, kSpkCon = 5, kHpDet = 16;

void gpioOut(volatile uint32_t *bank, unsigned pin, bool high) {
  const uint32_t half = pin >= 16 ? 4 : 0, bit = pin & 15;
  wr(bank, 0x00 + half, (1u << (bit + 16)) | (high ? 1u << bit : 0u));
  wr(bank, 0x08 + half, (1u << (bit + 16)) | (1u << bit));
  dsb();
}

void gpioSetInput(volatile uint32_t *bank, unsigned pin) {
  const uint32_t half = pin >= 16 ? 4 : 0, bit = pin & 15;
  wr(bank, 0x08 + half, 1u << (bit + 16));  // DDR bit = 0 (input)
  dsb();
}

bool gpioIn(volatile uint32_t *bank, unsigned pin) { return (rd(bank, 0x70) >> pin) & 1; }

bool gpioOpen() {
  if (gGpio1 && gGpio4) return true;
  const uint32_t g16 = rd(gCru, 0x840), g17 = rd(gCru, 0x844);
  printf("fydetab: audio: CLKGATE_CON(16) %08x CLKGATE_CON(17) %08x (pclk_gpio1 %s, pclk_gpio4 %s)\n",
         g16, g17, (g16 >> 14) & 1 ? "GATED" : "on", (g17 >> 4) & 1 ? "GATED" : "on");
  if ((g16 >> 14) & 1) wr(gCru, 0x840, 1u << (14 + 16));
  if ((g17 >> 4) & 1) wr(gCru, 0x844, 1u << (4 + 16));
  gGpio1 = reinterpret_cast<volatile uint32_t *>(ml_io_map(kGpio1Phys, 0x100));
  gGpio4 = reinterpret_cast<volatile uint32_t *>(ml_io_map(kGpio4Phys, 0x100));
  if (gGpio1) gpioSetInput(gGpio1, kHpDet);
  return gGpio1 && gGpio4;
}

// 0: auto via GPIO1_C0 hp-det, 1: headphone only, 2: speaker only, 3: both
unsigned gOutSelect = 0, gOutVolume = 28;

struct Route { bool headphone, speaker; };

Route computeRoute(bool log) {
  Route r{false, true};
  if (gOutSelect == 0) {
    const uint32_t raw = gpioIn(gGpio1, kHpDet) ? 1u : 0u;
    const bool plugged = (raw == 0u);  // GPIO_ACTIVE_LOW
    r.headphone = plugged;
    r.speaker = !plugged;
    if (log) {
      printf("fydetab: audio: hp-det GPIO1_C0=%u -> %s\n", raw, plugged ? "headphone (GPIO4_A4)" : "speaker (GPIO4_A5)");
    }
  } else {
    r.headphone = (gOutSelect & 1) != 0;
    r.speaker = (gOutSelect & 2) != 0;
    if (log) {
      printf("fydetab: audio: forced out=%u -> hp=%u spk=%u\n", gOutSelect, r.headphone ? 1u : 0u, r.speaker ? 1u : 0u);
    }
  }
  return r;
}

void ampsSet(const Route &r, bool on) {
  gpioOut(gGpio4, kHpCon, on && r.headphone);
  gpioOut(gGpio4, kSpkCon, on && r.speaker);
}

void ampsMuteBoot() {
  // Mux GPIO4_A4 (hp-con) & GPIO4_A5 (spk-con) to GPIO and drive both LOW immediately at boot so the
  // Class-D speaker amp never floats/hums while ES8323 outputs are high-Z before first playback.
  // SAFETY: only bits [7:0] (A4/A5) of BUS_IOC 0x84 and pins 4/5 of GPIO4; NEVER touch GPIO4_A2 (vcc_5v0).
  iocSet(0x84, 0x00ff, 0x0000, "GPIO4A_H: A4=GPIO(hp-con) A5=GPIO(spk-con)");
  if (!gpioOpen()) return;
  const uint32_t drBefore = rd(gGpio4, 0x00);
  const uint32_t ddrBefore = rd(gGpio4, 0x08);
  gpioOut(gGpio4, kHpCon, false);
  gpioOut(gGpio4, kSpkCon, false);
  printf("fydetab: audio: amps muted at boot (GPIO4_A4/A5 -> LOW, was dr=%08x ddr=%08x)\n", drBefore, ddrBefore);
}

// ES8323 playback & capture activation (matches es8323.c bias + CHIPLOPOW clear + Evb10Audio mixer/format sequence)
void codecActive() {
  const uint8_t c1 = gRegs[0x00];
  codecWrite(0x19, 0x06);                                         // keep DAC soft-muted during power-up
  for (uint8_t r = 0x2e; r <= 0x31; ++r) codecWrite(r, 0x00);     // analog outputs off during VMID ramp
  codecWrite(0x00, static_cast<uint8_t>((c1 & ~3u) | 3u | 4u));  // VMID 5k, reference on
  IOSleep(100);
  codecWrite(0x01, 0x50);                                         // overcurrent protection, analog on
  codecWrite(0x00, static_cast<uint8_t>((c1 & ~3u) | 1u | 4u));  // VMID 2 x 50k
  codecWrite(0x05, 0x00);                                         // CHIPLOPOW1 off (all blocks powered)
  codecWrite(0x06, 0x00);                                         // CHIPLOPOW2 off
  codecWrite(0x02, 0x00);                                         // CHIPPOWER digital + clocks on
  codecWrite(0x03, 0x00);                                         // ADCPOWER ADC + micbias on
  codecWrite(0x04, 0x3c);                                         // DACPOWER both DACs + LOUT1/ROUT1/LOUT2/ROUT2 on
  codecWrite(0x08, 0x00);                                         // slave mode
  codecWrite(0x0c, 0x0c);                                         // ADC: I2S 16-bit
  codecWrite(0x0d, 0x02);                                         // ADC: MCLK = 256 fs
  codecWrite(0x17, 0x18);                                         // DAC: I2S 16-bit
  codecWrite(0x18, 0x02);                                         // DAC: MCLK = 256 fs
  codecWrite(0x2b, 0x80);                                         // DAC & ADC share LRCK
  codecWrite(0x1a, 0x00);                                         // DAC L digital volume 0 dB
  codecWrite(0x1b, 0x00);                                         // DAC R digital volume 0 dB
  // Mixers: LD2LO + RD2RO only (no analog bypass)
  codecWrite(0x26, 0x00);
  codecWrite(0x27, 0x80);
  codecWrite(0x28, 0x00);
  codecWrite(0x29, 0x00);
  codecWrite(0x2a, 0x80);
  for (uint8_t r = 0x2e; r <= 0x31; ++r) codecWrite(r, static_cast<uint8_t>(gOutVolume));
  codecWrite(0x19, 0x02);                                         // DAC unmute
  // Capture: LINPUT1/2 Main Mic, RINPUT1/2 Headset Mic
  codecWrite(0x09, 0x88);
  codecWrite(0x0a, 0xf8);
  codecWrite(0x0b, 0x82);
  codecWrite(0x0e, 0x30);
  codecWrite(0x0f, 0x20);
  codecWrite(0x10, 0x00);
  codecWrite(0x11, 0x00);
  IOSleep(10);
}

void codecIdle() {
  // Always explicitly mute and power down ES8323 DAC/ADC/outputs (do not trust warm-reboot gRegs[]).
  codecWrite(0x19, 0x06);                                         // DAC soft-mute
  for (uint8_t r = 0x2e; r <= 0x31; ++r) codecWrite(r, 0x00);     // LOUT1/ROUT1/LOUT2/ROUT2 volume 0
  codecWrite(0x04, 0xc0);                                         // DAC & LOUT1/ROUT1/LOUT2/ROUT2 powered down
  codecWrite(0x03, 0xfc);                                         // ADC powered down
  codecWrite(0x02, 0xc3);                                         // digital core/clocks off
  codecWrite(0x01, 0x5c);
  codecWrite(0x00, 0x06);
}

void tone(unsigned ms) {
  codecActive();
  const bool gpio = gpioOpen();
  Route route{false, false};
  if (gpio) {
    route = computeRoute(true);
    IOSleep(30);
    ampsSet(route, true);
    printf("fydetab: audio: amps on: hp(GPIO4_A4)=%u spk(GPIO4_A5)=%u\n", route.headphone ? 1u : 0u, route.speaker ? 1u : 0u);
  } else {
    printf("fydetab: audio: cannot map GPIO banks\n");
  }
  i2sSetup();
  dumpI2s("set up");

  uint32_t phase = 0, pushed = 0;
  RxStats rx;
  auto word = [&phase]() {
    const uint32_t s = static_cast<uint32_t>(sineSample(phase++)) & 0xffff;
    return (s << 16) | s;
  };
  for (unsigned i = 0; i < 24; ++i) wr(gI2s, kIsTxdr, word());
  pushed = 24;
  const uint64_t began = nowUs();
  wr(gI2s, kIsXfer, 3);
  dsb();
  bool stalled = false;
  uint32_t maxLevel = 0;
  for (;;) {
    const uint64_t now = nowUs();
    if (now - began > static_cast<uint64_t>(ms) * 1000) break;
    uint32_t level = rd(gI2s, kIsTxFifo) & 0x3f;
    while (level < 28) {
      wr(gI2s, kIsTxdr, word());
      ++pushed;
      ++level;
    }
    if (level > maxLevel) maxLevel = level;
    for (uint32_t r = rd(gI2s, kIsRxFifo) & 0x3f; r; --r) rx.add(rd(gI2s, kIsRxdr));
    if (now - began > 200000 && pushed < 200) {
      stalled = true;
      break;
    }
    IODelay(30);
  }
  const uint64_t took = nowUs() - began;
  const uint32_t intsr = rd(gI2s, kIsIntsr);
  wr(gI2s, kIsXfer, 0);
  dsb();
  dumpI2s("after");
  if (gpio) ampsSet(route, false);
  codecIdle();

  printf("fydetab: audio: transmit: %u words in %llu us = %llu words/s%s (INTSR %08x, max FIFO %u)\n", pushed,
         static_cast<unsigned long long>(took), took ? static_cast<unsigned long long>(pushed * 1000000ull / took) : 0ull,
         stalled ? ", FIFO stalled" : "", intsr, maxLevel);
  printf("fydetab: audio: receive: %u words, %llu words/s\n", rx.words,
         took ? static_cast<unsigned long long>(rx.words * 1000000ull / took) : 0ull);
  if (rx.words) {
    for (int i = 0; i < 2; ++i) {
      const int64_t mean = rx.sum[i] / rx.words;
      const int64_t var = rx.sumsq[i] / rx.words - mean * mean;
      printf("fydetab: audio: receive %s half: min %d max %d mean %lld rms %u\n", i ? "high" : "low", rx.min[i], rx.max[i],
             static_cast<long long>(mean), isqrt(var > 0 ? static_cast<uint64_t>(var) : 0));
    }
  }
}

// ---------------------------------------------------------------------------------------------------------------- Checkpoint 3: IOService

IOReturn audioRequest(uint32_t selector);
IOMemoryDescriptor *audioMemory(uint32_t type);
void audioServe();
bool gPdmEnabled;  // Immutable after registration. The control page is writable by the HAL.

}  // namespace

// Published under class name "Evb10Audio" so hal/Evb10AudioPlugIn.c & evb10-userland-mounts.patch connect without changes.
class Evb10Audio : public IOService {
  OSDeclareDefaultStructors(Evb10Audio)
 public:
  using IOService::newUserClient;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
};
OSDefineMetaClassAndStructors(Evb10Audio, IOService)

class Evb10AudioClient : public IOUserClient {
  OSDeclareDefaultStructors(Evb10AudioClient)
  char ownerName[17] = {};

 public:
  using IOUserClient::initWithTask;
  using IOUserClient::clientMemoryForType;
  bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override;
  IOReturn clientClose() override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
};
OSDefineMetaClassAndStructors(Evb10AudioClient, IOUserClient)

extern "C" void proc_selfname(char *buf, int size);

static bool canAccessAudio(task_t task) {
  if (!gPdmEnabled) return true;
  if (!task || task != current_task() || !task_get_platform_binary(task)) return false;
  char name[17] = {};
  proc_selfname(name, sizeof name);
  return !strcmp(name, "audiomxd") || !strcmp(name, "mediaserverd");
}

IOReturn Evb10Audio::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
  if (!handler) return kIOReturnBadArgument;
  if (!canAccessAudio(owningTask)) return kIOReturnNotPrivileged;
  Evb10AudioClient *client = OSTypeAlloc(Evb10AudioClient);
  if (!client) return kIOReturnNoMemory;
  bool attached = false;
  if (!client->initWithTask(owningTask, securityID, type) || !(attached = client->attach(this)) || !client->start(this)) {
    if (attached) client->detach(this);
    client->release();
    return kIOReturnError;
  }
  *handler = client;
  return kIOReturnSuccess;
}

bool Evb10AudioClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type) {
  if (!IOUserClient::initWithTask(owningTask, securityToken, type)) return false;
  proc_selfname(ownerName, sizeof ownerName);
  printf("fydetab: audio: %s opens the service\n", ownerName);
  return true;
}

IOReturn Evb10AudioClient::clientClose() {
  audioRequest(Evb10AudioStopOutput);
  audioRequest(Evb10AudioStopInput);
  printf("fydetab: audio: %s closes the service\n", ownerName);
  if (!isInactive()) (void)terminate();
  return kIOReturnSuccess;
}

IOReturn Evb10AudioClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
  if (!options || !memory) return kIOReturnBadArgument;
  if (!canAccessAudio(current_task())) return kIOReturnNotPrivileged;
  IOMemoryDescriptor *m = audioMemory(type);
  if (!m) return kIOReturnBadArgument;
  *options = 0;
  *memory = m;
  return kIOReturnSuccess;
}

IOReturn Evb10AudioClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *) {
  if (!canAccessAudio(current_task())) return kIOReturnNotPrivileged;
  if (selector > Evb10AudioStopInput || !arguments || arguments->scalarInputCount || arguments->structureInputSize) return kIOReturnBadArgument;
  return audioRequest(selector);
}

namespace {

// Only the audio worker and StopInput touch PDM1. Both serialize with
// gE.lock, so a stop cannot race a drain, re-enable the clock or republish
// old frames after clearing the ring. Mapping does not change any registers.
struct PdmIo {
  volatile uint32_t *pdm = nullptr, *pull = nullptr;
  uint32_t savedMux = 0, savedPull = 0, savedClock = 0, savedGates = 0;

  bool map() {
    if (pllHz(kGpllCon) != FydetabPdm::kGpll) return false;
    pull = reinterpret_cast<volatile uint32_t *>(ml_io_map(FydetabPdm::kPullBase, 0x1000));
    pdm = reinterpret_cast<volatile uint32_t *>(ml_io_map(FydetabPdm::kBase, 0x1000));
    return pdm && pull;
  }

  bool enable() {
    using namespace FydetabPdm;
    if (!pdm || !pull || pllHz(kGpllCon) != kGpll) return false;
    savedMux = rd(gIoc, kMux1B);
    if (!pinsAvailable(savedMux) || (rd(gCru, kReset9) & kGates)) return false;
    savedPull = rd(pull, kPull1B);
    savedClock = rd(gCru, kSel36);
    savedGates = rd(gCru, kGates9);
    maskWrite(gCru, kGates9, kGates, kGates);
    maskWrite(gCru, kSel36, kClockMask, (kDiv - 1) << 2);
    maskWrite(gCru, kGates9, kGates, 0);
    if ((rd(gCru, kGates9) & kGates) || (rd(gCru, kSel36) & kClockMask) != ((kDiv - 1) << 2)) {
      disable(true);
      return false;
    }
    return true;
  }

  bool connect() {
    using namespace FydetabPdm;
    maskWrite(pull, kPull1B, kPullMask, 0);
    maskWrite(gIoc, kMux1B, kMuxMask, kMuxValue);
    return (rd(gIoc, kMux1B) & kMuxMask) == kMuxValue && !(rd(pull, kPull1B) & kPullMask);
  }

  void disable(bool restoreGates) {
    using namespace FydetabPdm;
    maskWrite(gCru, kGates9, kGates, kGates);
    maskWrite(gIoc, kMux1B, kMuxMask, savedMux);
    maskWrite(pull, kPull1B, kPullMask, savedPull);
    maskWrite(gCru, kSel36, kClockMask, savedClock);
    if (restoreGates) maskWrite(gCru, kGates9, kGates, savedGates);
  }

  uint32_t read(uint32_t off) { return rd(pdm, off); }
  void write(uint32_t off, uint32_t value) {
    wr(pdm, off, value);
    dsb();
  }
  void delay() { IODelay(1); }
} gPdmIo;

struct Engine {
  IOBufferMemoryDescriptor *control = nullptr, *outRing = nullptr, *inRing = nullptr;
  Evb10AudioControl *ctl = nullptr;
  int16_t *out = nullptr, *in = nullptr;
  IOLock *lock = nullptr;
  volatile uint32_t want = 0;
  volatile uint32_t hardware = 0;
  volatile uint32_t serving = 0;
  uint64_t n = 0, nIn = 0;
  uint64_t inputTimeout = 0;
  FydetabPdm::Capture pdm;
  const Evb10PdmStats *pluginStats = nullptr;
  bool tracePdm = false;
  Route route{false, false};
  unsigned lingerMs = 3000;
  uint32_t ticks = 0, underruns = 0, overruns = 0, skippedEvents = 0, level[4] = {0, 0, 0, 0};
  uint32_t gapBucket[6] = {0, 0, 0, 0, 0, 0};
  uint64_t pushed = 0, drained = 0;
  IOService *service = nullptr;
} gE;

constexpr uint32_t kFifoFrames = 28;
constexpr uint32_t kFifoDepth = 32;

uint64_t nowMs() {
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

uint64_t divQ32(uint64_t num, uint64_t den) {
  uint64_t whole = num / den, rest = num % den, fraction = 0;
  for (int i = 0; i < 32; ++i) {
    rest <<= 1;
    fraction <<= 1;
    if (rest >= den) {
      rest -= den;
      fraction |= 1;
    }
  }
  return (whole << 32) | fraction;
}

uint64_t framesAt(uint64_t host) {
  const uint64_t anchor = gE.ctl->anchor_host;
  return host > anchor ? divQ32(host - anchor, gE.ctl->ticks_per_frame_q32) : 0;
}

bool setupShared() {
  const IOOptionBits shared = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
  const size_t outBytes = static_cast<size_t>(EVB10_AUDIO_RING_FRAMES) * EVB10_AUDIO_OUT_CHANNELS * 2;
  const size_t inBytes = static_cast<size_t>(EVB10_AUDIO_RING_FRAMES) * EVB10_AUDIO_IN_CHANNELS * 2;
  gE.control = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096, 4096);
  gE.outRing = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, outBytes, 4096);
  gE.inRing = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, inBytes, 4096);
  if (!gE.control || !gE.outRing || !gE.inRing) return false;
  gE.ctl = static_cast<Evb10AudioControl *>(gE.control->getBytesNoCopy());
  gE.out = static_cast<int16_t *>(gE.outRing->getBytesNoCopy());
  gE.in = static_cast<int16_t *>(gE.inRing->getBytesNoCopy());
  memset(gE.ctl, 0, 4096);
  memset(gE.out, 0, outBytes);
  memset(gE.in, 0, inBytes);
  mach_timebase_info_data_t tb;
  clock_timebase_info(&tb);
  Evb10AudioControl *c = gE.ctl;
  char pdm[8] = {};
  gPdmEnabled = !(PE_parse_boot_arg_str("fydetab-pdm", pdm, sizeof pdm) && pdm[0] == '0' && !pdm[1]);
  gE.tracePdm = pdm[0] == '1' && !pdm[1];
  if (gPdmEnabled) {
    char gain[8] = {};
    gE.pdm.gain16 = !(PE_parse_boot_arg_str("fydetab-mic-gain", gain, sizeof gain) && !strcmp(gain, "1"));
    gE.pdm.settleMuteFrames = FydetabPdm::kDefaultSettleMuteFrames;
    gE.pdm.settleRampFrames = FydetabPdm::kDefaultSettleRampFrames;
    c->pdm_enabled = 1;
    c->input_read_host = EVB10_AUDIO_READ_DISABLED;
    gE.inputTimeout = 100000000ull * tb.denom / tb.numer;
    if (!gPdmIo.map()) printf("fydetab: audio: PDM1 unavailable, input stays silent\n");
    else printf("fydetab: audio: PDM1 capture enabled (gain=%ux, settle=%u+%u frames)\n",
                gE.pdm.gain16 ? 16u : 1u, gE.pdm.settleMuteFrames, gE.pdm.settleRampFrames);
  }
  c->rate = EVB10_AUDIO_RATE;
  c->out_channels = EVB10_AUDIO_OUT_CHANNELS;
  c->in_channels = EVB10_AUDIO_IN_CHANNELS;
  c->period_frames = EVB10_AUDIO_PERIOD_FRAMES;
  c->ring_frames = EVB10_AUDIO_RING_FRAMES;
  c->lead_frames = 64;
  c->fifo_frames = kFifoFrames;
  c->ticks_per_frame_q32 = divQ32(1000000000ULL * tb.denom, static_cast<uint64_t>(EVB10_AUDIO_RATE) * tb.numer);
  c->anchor_host = mach_absolute_time();
  c->version = EVB10_AUDIO_VERSION;
  printf("fydetab: audio: timebase %u/%u, %llu.%03llu ticks/frame, rings %u frames (%zu + %zu B)\n", tb.numer, tb.denom,
         static_cast<unsigned long long>(c->ticks_per_frame_q32 >> 32),
         static_cast<unsigned long long>(((c->ticks_per_frame_q32 & 0xffffffffULL) * 1000) >> 32),
         EVB10_AUDIO_RING_FRAMES, outBytes, inBytes);
  gE.pluginStats = FydetabPdm::publishStats(c, gE.control->getLength(), gPdmEnabled);
  __atomic_store_n(&c->magic, EVB10_AUDIO_MAGIC, __ATOMIC_RELEASE);
  return true;
}

void resetStats() {
  gE.ticks = gE.underruns = gE.overruns = gE.skippedEvents = 0;
  for (auto &v : gE.level) v = 0;
  for (auto &v : gE.gapBucket) v = 0;
  gE.pushed = gE.drained = 0;
  gE.ctl->out_late = 0;
  gE.ctl->in_late = 0;
  gE.ctl->out_skipped_frames = 0;
  gE.ctl->out_peak = 0;
  gE.ctl->in_peak = 0;
  gE.ctl->wakeups = 0;
  gE.ctl->max_gap_us = 0;
}

bool hardwareStart() {
  IOLockLock(gE.lock);
  resetStats();
  IOLockUnlock(gE.lock);
  // Keep both amps off while ES8323 VMID/DAC stabilizes so no click/hum reaches the speakers.
  gpioOut(gGpio4, kHpCon, false);
  gpioOut(gGpio4, kSpkCon, false);
  codecActive();
  IOLockLock(gE.lock);
  gE.route = computeRoute(true);
  const Route route = gE.route;
  IOLockUnlock(gE.lock);
  IOSleep(30);
  i2sSetup();
  memset(gE.in, 0, static_cast<size_t>(EVB10_AUDIO_RING_FRAMES) * EVB10_AUDIO_IN_CHANNELS * 2);
  for (unsigned i = 0; i < 24; ++i) wr(gI2s, kIsTxdr, 0);
  const uint64_t t0 = mach_absolute_time();
  wr(gI2s, kIsXfer, gPdmEnabled ? 1u : 3u);  // TX only when PDM1 owns capture
  dsb();
  // Enable amp only once I2S0 clocks and zero PCM frames are already streaming.
  ampsSet(route, true);
  printf("fydetab: audio: hardware on: hp(GPIO4_A4)=%s spk(GPIO4_A5)=%s vol=%u\n",
         route.headphone ? "on" : "off", route.speaker ? "on" : "off", gOutVolume);
  gE.n = framesAt(t0) + 24;
  gE.nIn = gPdmEnabled ? 0 : framesAt(t0);
  gE.ctl->out_frames = gE.n;
  gE.ctl->in_frames = gE.nIn;
  __atomic_store_n(&gE.ctl->in_written, gE.nIn, __ATOMIC_RELEASE);
  return true;
}

void reportRun(const char *what) {
  Evb10AudioControl *c = gE.ctl;
  FydetabPdm::Counters pdm;
  FydetabPdm::Activity intervals[FydetabPdm::Capture::kTails + 1];
  unsigned count = 0, dropped = 0;
  bool active = false;
  // StopInput may run on a client thread. Snapshot the boot totals and
  // this run's RX figures together, releasing the lock before logging.
  if (gPdmEnabled) {
    IOLockLock(gE.lock);
    pdm = gE.pdm.totals;
    while (count <= FydetabPdm::Capture::kTails && gE.pdm.take(intervals[count])) ++count;
    dropped = gE.pdm.dropped;
    active = gE.pdm.active;
  }
  const uint64_t drained = gE.drained;
  const uint32_t overruns = gE.overruns;
  if (gPdmEnabled) IOLockUnlock(gE.lock);
  printf("fydetab: audio: %s: %u ticks, max gap %u us, gaps <300/<600/<1k/<2k/<5k/>5k us: %u %u %u %u %u %u\n",
         what, gE.ticks, c->max_gap_us, gE.gapBucket[0], gE.gapBucket[1], gE.gapBucket[2], gE.gapBucket[3], gE.gapBucket[4], gE.gapBucket[5]);
  printf("fydetab: audio: %s: tx %llu rx %llu frames; underrun %u overrun %u dry %u (skip %u); fifo %u..%u; peak out %u in %u\n",
         what, static_cast<unsigned long long>(gE.pushed), static_cast<unsigned long long>(drained), gE.underruns, overruns,
         gE.skippedEvents, c->out_skipped_frames, gE.level[0], gE.level[1], c->out_peak, c->in_peak);
  if (gPdmEnabled) {
    printf("fydetab: audio: PDM1 %s: reads_seen=%llu starts=%llu stops=%llu frames=%llu failures=%llu active=%u\n",
           what, static_cast<unsigned long long>(pdm.readsSeen), static_cast<unsigned long long>(pdm.starts),
           static_cast<unsigned long long>(pdm.stops), static_cast<unsigned long long>(pdm.frames),
           static_cast<unsigned long long>(pdm.failures), active ? 1u : 0u);
    for (unsigned i = 0; i < count; ++i) {
      const auto &a = intervals[i];
      printf("fydetab: audio: PDM1 activity: session=%llu tail=%u frames=%llu comparisons=%llu nonzero=%u "
             "changes=%llu/%llu/%llu mean_abs_delta_bin=%u/%u/%u dropped=%u\n",
             static_cast<unsigned long long>(a.session), a.tail ? 1u : 0u,
             static_cast<unsigned long long>(a.frames), static_cast<unsigned long long>(a.comparisons),
             a.nonzero, static_cast<unsigned long long>(a.changes[0]), static_cast<unsigned long long>(a.changes[1]),
             static_cast<unsigned long long>(a.changes[2]), a.bin(0), a.bin(1), a.bin(2), dropped);
      if (a.frames >= FydetabPdm::Activity::kBlock) {
        printf("fydetab: audio: PDM1 level: session=%llu tail=%u gain=%u rms_s16=%u/%u/%u/%u "
               "blocks128=%llu above005=%llu/%llu limited=%llu\n",
               static_cast<unsigned long long>(a.session), a.tail ? 1u : 0u, gE.pdm.gain16 ? 16u : 1u,
               a.rms(0), a.rms(1), a.rms(2), a.rms(3), static_cast<unsigned long long>(a.blocks),
               static_cast<unsigned long long>(a.rawAbove), static_cast<unsigned long long>(a.outAbove),
               static_cast<unsigned long long>(a.limited));
      }
    }
  }
}

void hardwareStop() {
  IOLockLock(gE.lock);
  if (gPdmEnabled) gE.pdm.stop(gPdmIo, gE.ctl, gE.in);
  const Route route = gE.route;
  IOLockUnlock(gE.lock);
  ampsSet(route, false);
  // Ensure both amplifier GPIOs are off on stop regardless of any hot-plug transition
  gpioOut(gGpio4, kHpCon, false);
  gpioOut(gGpio4, kSpkCon, false);
  codecWrite(0x19, 0x06);
  for (uint8_t r = 0x2e; r <= 0x31; ++r) codecWrite(r, 0x00);
  IOSleep(40);
  wr(gI2s, kIsXfer, 0);
  dsb();
  reportRun("hardware off");
  codecIdle();
}

void reportDiag() {
  static uint32_t seenProps, seenTrace, seenLoads, seenSets;
  const Evb10AudioDiag *d = reinterpret_cast<const Evb10AudioDiag *>(reinterpret_cast<const uint8_t *>(gE.ctl) + EVB10_AUDIO_DIAG_OFFSET);
  const Evb10AudioTrace *t = reinterpret_cast<const Evb10AudioTrace *>(reinterpret_cast<const uint8_t *>(gE.ctl) + EVB10_AUDIO_TRACE_OFFSET);
  if (d->loads != seenLoads) {
    seenLoads = d->loads;
    printf("fydetab: audio: audiomxd loaded Evb10Audio.driver (%u time(s))\n", seenLoads);
  }
  for (; seenProps < d->count && seenProps < EVB10_AUDIO_DIAG_SLOTS; ++seenProps) {
    const uint32_t v = d->selector[seenProps], w = d->where[seenProps];
    printf("fydetab: audio: [props] unanswered '%c%c%c%c' obj %u scope '%c'\n",
           static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v),
           w >> 24, static_cast<char>(w & 0xff));
  }
  for (; seenTrace < t->count && seenTrace < EVB10_AUDIO_TRACE_SLOTS; ++seenTrace) {
    const uint32_t v = t->entry[seenTrace][0], w = t->entry[seenTrace][1];
    printf("fydetab: audio: [trace %u] '%c%c%c%c' (%08x) obj %u scope '%c' kind %u%s\n", seenTrace,
           static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v), v,
           w >> 24, static_cast<char>((w >> 16) & 0xff), w & 1 ? 1u : (w & 4) ? 4u : (w & 8) ? 8u : 0u,
           (w & 2) ? ", failed" : "");
  }
  if (d->volume_sets != seenSets) {
    seenSets = d->volume_sets;
    printf("fydetab: audio: volume -> %u/1000 (%u sets)\n", d->volume_milli, seenSets);
  }
}

// Live headphone jack hot-plug polling (2-sample debounce at 200 ms) while hardware is active.
void pollJackHotplug() {
  if (gOutSelect != 0 || !__atomic_load_n(&gE.hardware, __ATOMIC_ACQUIRE) || !gGpio1 || !gGpio4) return;
  static int pendingPlugged = -1;
  static unsigned pendingCount = 0;
  const bool plugged = !gpioIn(gGpio1, kHpDet);
  IOLockLock(gE.lock);
  const bool curPlugged = gE.route.headphone;
  if (plugged == curPlugged) {
    pendingPlugged = -1;
    pendingCount = 0;
    IOLockUnlock(gE.lock);
    return;
  }
  if (pendingPlugged == (plugged ? 1 : 0)) {
    if (++pendingCount >= 2) {
      gE.route.headphone = plugged;
      gE.route.speaker = !plugged;
      const Route r = gE.route;
      pendingPlugged = -1;
      pendingCount = 0;
      IOLockUnlock(gE.lock);
      if (__atomic_load_n(&gE.hardware, __ATOMIC_ACQUIRE)) {
        ampsSet(r, true);
        printf("fydetab: audio: jack hot-plug -> %s\n", r.headphone ? "headphone (GPIO4_A4)" : "speaker (GPIO4_A5)");
      }
      return;
    }
  } else {
    pendingPlugged = plugged ? 1 : 0;
    pendingCount = 1;
  }
  IOLockUnlock(gE.lock);
}

void tick(uint64_t &last) {
  Evb10AudioControl *c = gE.ctl;
  const uint64_t now = mach_absolute_time();
  const uint64_t wire = framesAt(now);
  if (last) {
    uint64_t ns;
    absolutetime_to_nanoseconds(now - last, &ns);
    const uint32_t us = static_cast<uint32_t>(ns / 1000);
    if (us > c->max_gap_us) c->max_gap_us = us;
    ++gE.gapBucket[us < 300 ? 0 : us < 600 ? 1 : us < 1000 ? 2 : us < 2000 ? 3 : us < 5000 ? 4 : 5];
  }
  last = now;
  ++gE.ticks;
  c->wakeups = gE.ticks;

  const uint32_t sr = rd(gI2s, kIsIntsr);
  if (sr & (1u << 1)) {
    ++gE.underruns;
    c->out_late = c->out_late + 1;
    wr(gI2s, kIsIntcr, 1u << 2);
  }
  if (!gPdmEnabled && (sr & (1u << 17))) {
    ++gE.overruns;
    c->in_late = c->in_late + 1;
    wr(gI2s, kIsIntcr, 1u << 18);
  }

  uint32_t fill = rd(gI2s, kIsTxFifo) & 0x3f;
  if (gE.ticks > 4) {
    if (fill < gE.level[0] || !gE.level[0]) gE.level[0] = fill;
    if (fill > gE.level[1]) gE.level[1] = fill;
  }
  const uint64_t earliest = wire + fill;
  if (gE.n + 2 < earliest) {
    const uint64_t skip = earliest - gE.n;
    const uint64_t clear = skip < EVB10_AUDIO_RING_FRAMES ? skip : EVB10_AUDIO_RING_FRAMES;
    for (uint64_t i = 0; i < clear; ++i) {
      int16_t *f = gE.out + 2 * ((gE.n + i) % EVB10_AUDIO_RING_FRAMES);
      f[0] = f[1] = 0;
    }
    gE.n = earliest;
    ++gE.skippedEvents;
    c->out_skipped_frames += static_cast<uint32_t>(skip);
  }
  const uint64_t target = wire + kFifoFrames;
  uint32_t peak = 0;
  while (gE.n < target && fill < kFifoDepth) {
    int16_t *f = gE.out + 2 * (gE.n % EVB10_AUDIO_RING_FRAMES);
    const int32_t l = f[0], r = f[1];
    f[0] = f[1] = 0;
    const uint32_t al = static_cast<uint32_t>(l < 0 ? -l : l), ar = static_cast<uint32_t>(r < 0 ? -r : r);
    if (al > peak) peak = al;
    if (ar > peak) peak = ar;
    wr(gI2s, kIsTxdr, (static_cast<uint32_t>(static_cast<uint16_t>(r)) << 16) | static_cast<uint16_t>(l));
    ++gE.n;
    ++fill;
    ++gE.pushed;
  }
  if (peak > c->out_peak) c->out_peak = peak;
  c->out_frames = gE.n;

  if (gPdmEnabled) {
    IOLockLock(gE.lock);
    // Read the timestamp before sampling the clock: a concurrent HAL
    // callback can be newer than 'now' at the beginning of this tick.
    const uint64_t readAt = __atomic_load_n(&c->input_read_host, __ATOMIC_ACQUIRE);
    const uint64_t demand = FydetabPdm::requestedRead(gE.want, readAt, mach_absolute_time(), gE.inputTimeout);
    gE.drained += gE.pdm.poll(gPdmIo, c, gE.in, demand, wire);
    gE.overruns = c->in_late;
    IOLockUnlock(gE.lock);
    return;
  }

  uint32_t inPeak = 0;
  for (uint32_t r = rd(gI2s, kIsRxFifo) & 0x3f; r; --r) {
    const uint32_t w = rd(gI2s, kIsRxdr);
    const int32_t l = static_cast<int16_t>(w & 0xffff), rr = static_cast<int16_t>(w >> 16);
    const int32_t m = (l + rr) / 2;
    gE.in[gE.nIn % EVB10_AUDIO_RING_FRAMES] = static_cast<int16_t>(m);
    const uint32_t am = static_cast<uint32_t>(m < 0 ? -m : m);
    if (am > inPeak) inPeak = am;
    ++gE.nIn;
    ++gE.drained;
  }
  if (inPeak > c->in_peak) c->in_peak = inPeak;
  c->in_frames = gE.nIn;
  __atomic_store_n(&c->in_written, gE.nIn, __ATOMIC_RELEASE);
}

void engineLoop() {
  for (;;) {
    IOLockLock(gE.lock);
    while (!gE.want) IOLockSleep(gE.lock, const_cast<uint32_t *>(&gE.want), THREAD_UNINT);
    IOLockUnlock(gE.lock);
    if (!hardwareStart()) {
      printf("fydetab: audio: hardwareStart failed\n");
      IOSleep(1000);
      continue;
    }
    __atomic_store_n(&gE.hardware, 1u, __ATOMIC_RELEASE);
    __atomic_or_fetch(&gE.ctl->state, static_cast<uint32_t>(Evb10AudioHardwareOn), __ATOMIC_ACQ_REL);
    uint64_t last = 0, lingerUntil = 0;
    for (;;) {
      tick(last);
      const uint32_t want = __atomic_load_n(&gE.want, __ATOMIC_ACQUIRE);
      if (want) {
        lingerUntil = 0;
      } else if (!lingerUntil) {
        lingerUntil = nowMs() + gE.lingerMs;
      } else if (nowMs() >= lingerUntil) {
        break;
      }
      delay_for_interval_with_leeway(200, 0, 1000);
    }
    __atomic_store_n(&gE.hardware, 0u, __ATOMIC_RELEASE);
    __atomic_and_fetch(&gE.ctl->state, ~static_cast<uint32_t>(Evb10AudioHardwareOn), __ATOMIC_ACQ_REL);
    hardwareStop();
  }
}

void reportPlugin() {
  static uint32_t seenWrites;
  const Evb10AudioDiag *d = reinterpret_cast<const Evb10AudioDiag *>(reinterpret_cast<const uint8_t *>(gE.ctl) + EVB10_AUDIO_DIAG_OFFSET);
  if (d->writes == seenWrites) return;
  seenWrites = d->writes;
  printf("fydetab: audio: plug-in: %u writes (%u frames/io, %u total); ahead %d..%d behind %d..%d; mix peak %u; in_miss %u; intv %u %u %u %u %u %u\n",
         d->writes, d->io_frames, d->frames_total, d->ahead_min, d->ahead_max, d->behind_min, d->behind_max, d->mix_peak, d->in_misses,
         d->interval[0], d->interval[1], d->interval[2], d->interval[3], d->interval[4], d->interval[5]);
  printf("fydetab: audio: plug-in: overlaps %u (max %u) gaps %u (%u frames); IO pri %d (base %d min %d) tc %d (per %u); host_clk %u (%d)\n",
         d->overlaps, d->overlap_max, d->gaps, d->gap_frames, d->io_pri, d->io_base, d->io_pri_min, d->io_tc, d->io_period,
         d->host_clock, d->host_clock_result);
}

void reporterMain(void *, wait_result_t) {
  FydetabPdm::PluginTotals totals{};
  unsigned idleReports = 0;
  uint64_t lastReport = nowMs();
  for (;;) {
    IOSleep(200);
    reportDiag();
    pollJackHotplug();
    const uint64_t ms = nowMs();
    if (ms - lastReport >= 5000) {
      lastReport = ms;
      if (__atomic_load_n(&gE.hardware, __ATOMIC_ACQUIRE)) reportRun("running");
      reportPlugin();
      // Distinguish a ready but idle HAL from missing diagnostics, including
      // intervals when playback and the PDM clock are both off.
      if (totals.update(gE.pluginStats, gE.tracePdm && ++idleReports >= 3)) {
        idleReports = 0;
        printf("fydetab: audio: PDM1 HAL totals: before=%llu hit=%llu after=%llu invalid=%llu nonzero=%llu\n",
               static_cast<unsigned long long>(totals.before), static_cast<unsigned long long>(totals.hit),
               static_cast<unsigned long long>(totals.after), static_cast<unsigned long long>(totals.invalid),
               static_cast<unsigned long long>(totals.nonzero));
      }
    }
  }
}

IOMemoryDescriptor *audioMemory(uint32_t type) {
  if (!__atomic_load_n(&gE.serving, __ATOMIC_ACQUIRE)) return nullptr;
  IOMemoryDescriptor *m = type == Evb10AudioMemoryControl ? gE.control
                        : type == Evb10AudioMemoryOutput ? gE.outRing
                        : type == Evb10AudioMemoryInput ? gE.inRing : nullptr;
  if (m) m->retain();
  return m;
}

IOReturn audioRequest(uint32_t selector) {
  if (!__atomic_load_n(&gE.serving, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
  IOLockLock(gE.lock);
  switch (selector) {
    case Evb10AudioStartOutput: gE.want |= Evb10AudioOutputRunning; break;
    case Evb10AudioStopOutput: gE.want &= ~static_cast<uint32_t>(Evb10AudioOutputRunning); break;
    case Evb10AudioStartInput: gE.want |= Evb10AudioInputRunning; break;
    case Evb10AudioStopInput:
      gE.want &= ~static_cast<uint32_t>(Evb10AudioInputRunning);
      if (gPdmEnabled) {
        __atomic_store_n(&gE.ctl->input_read_host, EVB10_AUDIO_READ_DISABLED, __ATOMIC_RELEASE);
        gE.pdm.stop(gPdmIo, gE.ctl, gE.in);
      }
      break;
    default: IOLockUnlock(gE.lock); return kIOReturnBadArgument;
  }
  const uint32_t want = gE.want;
  gE.ctl->state = (gE.ctl->state & Evb10AudioHardwareOn) | want;
  IOLockWakeup(gE.lock, const_cast<uint32_t *>(&gE.want), false);
  IOLockUnlock(gE.lock);
  static unsigned logged;
  if (logged++ < 64) {
    const char *label = selector == 0 ? "start out"
                      : selector == 1 ? "stop out"
                      : selector == 2 ? (gPdmEnabled ? "start in (pdm armed)" : "start in")
                      : "stop in";
    printf("fydetab: audio: request %u (%s), want=%#x\n", selector, label, want);
  }
  if (selector == Evb10AudioStartOutput || selector == Evb10AudioStartInput) {
    for (unsigned i = 0; i < 400 && !__atomic_load_n(&gE.hardware, __ATOMIC_ACQUIRE); ++i) IOSleep(5);
    if (!__atomic_load_n(&gE.hardware, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
  }
  return kIOReturnSuccess;
}

void selftestMain(void *, wait_result_t) {
  unsigned secs = 0;
  PE_parse_boot_argn("evb10-audio-selftest", &secs, sizeof secs);
  if (secs < 1 || secs > 120) secs = 5;
  IOSleep(2000);
  Evb10AudioControl *c = gE.ctl;
  printf("fydetab: audio: self-test: %u s 480 Hz triangle (amp 8000)\n", secs);
  if (audioRequest(Evb10AudioStartOutput) != kIOReturnSuccess) {
    printf("fydetab: audio: self-test: output did not start\n");
    thread_terminate(current_thread());
    return;
  }
  if (!gPdmEnabled) audioRequest(Evb10AudioStartInput);
  uint64_t w = framesAt(mach_absolute_time()) + 2400;
  const uint64_t end = nowMs() + static_cast<uint64_t>(secs) * 1000;
  while (nowMs() < end) {
    const uint64_t target = framesAt(mach_absolute_time()) + 2400 + 480;
    for (; w < target; ++w) {
      const int32_t phase = static_cast<int32_t>(w % 100);
      const int32_t v = phase < 50 ? -8000 + 320 * phase : 8000 - 320 * (phase - 50);
      int16_t *f = gE.out + 2 * (w % EVB10_AUDIO_RING_FRAMES);
      for (int ch = 0; ch < 2; ++ch) {
        const int32_t sum = f[ch] + v;
        f[ch] = static_cast<int16_t>(sum > 32767 ? 32767 : sum < -32768 ? -32768 : sum);
      }
    }
    c->out_written = w;
    c->out_written_host = mach_absolute_time();
    IOSleep(10);
  }
  audioRequest(Evb10AudioStopOutput);
  if (!gPdmEnabled) audioRequest(Evb10AudioStopInput);
  printf("fydetab: audio: self-test done: %llu frames written\n", static_cast<unsigned long long>(w));
  thread_terminate(current_thread());
}

void audioServe() {
  unsigned linger = 3000;
  if (PE_parse_boot_argn("evb10-audio-linger", &linger, sizeof linger) && linger > 600000) linger = 3000;
  gE.lingerMs = linger;
  if (!gpioOpen()) {
    printf("fydetab: audio: cannot map GPIO banks: no service\n");
    return;
  }
  gE.lock = IOLockAlloc();
  if (!gE.lock || !setupShared()) {
    printf("fydetab: audio: no memory for rings: no service\n");
    return;
  }
  gE.service = OSTypeAlloc(Evb10Audio);
  if (!gE.service || !gE.service->init() || !gE.service->attach(IOService::getResourceService()) ||
      !gE.service->start(IOService::getResourceService())) {
    printf("fydetab: audio: failed to publish IOService\n");
    return;
  }
  char grant[128] = "audiomxd,mediaserverd";
  if (!gPdmEnabled) PE_parse_boot_argn("evb10-audio-grant", grant, sizeof grant);
  gE.service->setProperty("NativeSandboxGrantProcess", grant);
  __atomic_store_n(&gE.serving, 1u, __ATOMIC_RELEASE);
  gE.service->registerService();
  printf("fydetab: audio: service \"%s\" registered (grant=%s, out=%s, vol=%u, linger=%u ms, hp=GPIO4_A4 spk=GPIO4_A5 det=GPIO1_C0)\n",
         EVB10_AUDIO_CLASS, grant,
         gOutSelect == 0 ? "auto" : gOutSelect == 1 ? "headphone" : gOutSelect == 2 ? "speaker" : "both",
         gOutVolume, gE.lingerMs);
  thread_t reporter = nullptr;
  if (kernel_thread_start(reporterMain, nullptr, &reporter) == KERN_SUCCESS) thread_deallocate(reporter);
  unsigned selftest = 0;
  if (PE_parse_boot_argn("evb10-audio-selftest", &selftest, sizeof selftest) && selftest) {
    thread_t t = nullptr;
    if (kernel_thread_start(selftestMain, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
  }
  engineLoop();
}

void run(unsigned level) {
  gI2c = reinterpret_cast<volatile uint32_t *>(ml_io_map(kI2c7, 0x1000));
  gIoc = reinterpret_cast<volatile uint32_t *>(ml_io_map(kBusIoc, 0x1000));
  gCru = reinterpret_cast<volatile uint32_t *>(ml_io_map(kCru, 0x1000));
  if (!gI2c || !gIoc || !gCru) {
    printf("fydetab: audio: cannot map I2C7/IOC/CRU\n");
    return;
  }
  // Silence speaker & headphone amplifiers immediately on boot before probing I2C/MCLK.
  ampsMuteBoot();
  unsigned addr = 0;
  if (PE_parse_boot_argn("evb10-audio-addr", &addr, sizeof addr) && addr >= 0x08 && addr < 0x78) gAddr = static_cast<uint8_t>(addr);
  const uint32_t version = (rd(gI2c, kCon) >> 16) & 0x1ff;
  const uint32_t rate = clockRate();
  i2cPins();
  gBus.disable();
  unsigned khz = 100;
  if (PE_parse_boot_argn("evb10-audio-khz", &khz, sizeof khz) && (khz < 100 || khz > 400)) khz = 100;
  printf("fydetab: audio: I2C7 v%u, clk %u Hz, SCL %u kHz, ", version, rate, khz);
  if (!gBus.setSpeed(khz * 1000, rate)) {
    printf("cannot set %u kHz\n", khz);
    return;
  }
  printf("CLKDIV %08x\n", rd(gI2c, kClkDiv));

  unsigned found = 0;
  char line[160];
  unsigned at = 0;
  for (unsigned a = 0x08; a < 0x78; ++a) {
    if (gBus.probe(static_cast<uint8_t>(a))) {
      if (at + 6 < sizeof line) at += static_cast<unsigned>(snprintf(line + at, sizeof line - at, " 0x%02x", a));
      ++found;
    }
  }
  printf("fydetab: audio: I2C7 scan: %u device(s):%s\n", found, found ? line : " none");
  if (!gBus.probe(gAddr)) {
    printf("fydetab: audio: ES8323 not responding at 0x%02x\n", gAddr);
    return;
  }
  printf("fydetab: audio: ES8323 @ 0x%02x online\n", gAddr);
  dumpRegisters();
  writeCheck();
  codecIdle();
  if (level < 2) return;

  gPmu = reinterpret_cast<volatile uint32_t *>(ml_io_map(kPmuPhys, 0x400));
  gGrf = reinterpret_cast<volatile uint32_t *>(ml_io_map(kGrfPhys, 0x1000));
  if (!gPmu || !gGrf) {
    printf("fydetab: audio: cannot map PMU/GRF\n");
    return;
  }
  if (!ensureAudioDomainOn()) {
    printf("fydetab: audio: PD_AUDIO unavailable, stopping before I2S0\n");
    return;
  }
  if (!startMclk()) return;
  i2sPins();
  gI2s = reinterpret_cast<volatile uint32_t *>(ml_io_map(kI2s0Phys, 0x1000));
  if (!gI2s) {
    printf("fydetab: audio: cannot map I2S0\n");
    return;
  }
  dumpI2s("found");
  unsigned out = 0, volume = 28;
  if (PE_parse_boot_argn("evb10-audio-out", &out, sizeof out) && out <= 3) gOutSelect = out;
  if (PE_parse_boot_argn("evb10-audio-vol", &volume, sizeof volume) && volume <= 33) gOutVolume = volume;
  if (level >= 4) {
    audioServe();
    return;
  }
  unsigned ms = 2000;
  if (PE_parse_boot_argn("evb10-audio-ms", &ms, sizeof ms) && (ms < 100 || ms > 10000)) ms = 2000;
  tone(ms);
}

unsigned gLevel;

void workerMain(void *, wait_result_t) {
  run(gLevel);
  thread_terminate(current_thread());
}

}  // namespace

// Default ON (level 4) so board.toml needs zero extra cmdline bytes; override with evb10-audio=0|1|2|4.
extern "C" void fydetab_audio_start(void) {
  static bool started;
  if (started) return;
  unsigned on = 4;
  (void)PE_parse_boot_argn("evb10-audio", &on, sizeof on);
  if (on == 0 || on > 4) {
    printf("fydetab: audio: disabled (evb10-audio=%u)\n", on);
    return;
  }
  started = true;
  gLevel = on;
  thread_t t = nullptr;
  printf("fydetab: audio: starting ES8323/I2S0 service (level %u)\n", on);
  const kern_return_t r = on >= 4 ? kernel_thread_start_priority(workerMain, nullptr, 95, &t) : kernel_thread_start(workerMain, nullptr, &t);
  if (r == KERN_SUCCESS) {
    thread_set_thread_name(t, "fydetab-audio");
    thread_deallocate(t);
  } else {
    printf("fydetab: audio: failed to start worker thread\n");
  }
}
