// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// SdmmcHost.h -- polled Synopsys DesignWare MSHC v2.70a host core for Rockchip RK3588 SDMMC (0xFE2C0000).
// Pure C++, no kernel dependency: tests/test-sdmmc-host.cpp exercises this exact header against a mock DW-MSHC.
//
// Follows the verified RK3588 SDMMC hardware register contract from edk2-rk3588 DwMmcHcDxe / RkSdmmcDxe:
//   - Base clock supplied by firmware via SCMI_CCLK_SD = 52 MHz (52000 kHz).
//   - 3.3V operation only (no 1.8V UHS-I switching, matching Fydetab Duo schematic / Dsdt.asl).
//   - Polled PIO through DW_MMC_FIFO_START (0x200), avoiding 32-bit IDMAC limits when XNU RAM sits above 4 GiB.
//   - BIT_CMD_USE_HOLD_REG (bit 29) set on every command; BIT_CMD_SEND_AUTO_STOP (bit 12) ONLY on multi-block.
//   - Strict write-range safety gate: writes are refused unless explicitly opened for one verified range.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace sdmmc {

constexpr uint32_t kBlockBytes = 512;
constexpr uint32_t kMaxRunBlocks = 512;  // 256 KiB per multi-block command (fits 64 x 4 KiB IDMAC descriptors)

// ---- Synopsys DW-MSHC register offsets (verified against edk2-rk3588 DwMmcHci.h) ----
constexpr uint32_t kRegCtrl       = 0x000;
constexpr uint32_t kRegPwren      = 0x004;
constexpr uint32_t kRegClkdiv     = 0x008;
constexpr uint32_t kRegClksrc     = 0x00c;
constexpr uint32_t kRegClkena     = 0x010;
constexpr uint32_t kRegTmout      = 0x014;
constexpr uint32_t kRegCtype      = 0x018;
constexpr uint32_t kRegBlksiz     = 0x01c;
constexpr uint32_t kRegBytcnt     = 0x020;
constexpr uint32_t kRegIntmask    = 0x024;
constexpr uint32_t kRegCmdarg     = 0x028;
constexpr uint32_t kRegCmd        = 0x02c;
constexpr uint32_t kRegResp0      = 0x030;
constexpr uint32_t kRegResp1      = 0x034;
constexpr uint32_t kRegResp2      = 0x038;
constexpr uint32_t kRegResp3      = 0x03c;
constexpr uint32_t kRegRintsts    = 0x044;
constexpr uint32_t kRegStatus     = 0x048;
constexpr uint32_t kRegFifoth     = 0x04c;
constexpr uint32_t kRegCdetect    = 0x050;
constexpr uint32_t kRegDebnce     = 0x064;
constexpr uint32_t kRegUsrid      = 0x068;
constexpr uint32_t kRegVerid      = 0x06c;
constexpr uint32_t kRegHcon       = 0x070;
constexpr uint32_t kRegUhsreg     = 0x074;
constexpr uint32_t kRegBmod       = 0x080;
constexpr uint32_t kRegPldmnd     = 0x084;
constexpr uint32_t kRegDbaddr     = 0x088;
constexpr uint32_t kRegIdsts      = 0x08c;
constexpr uint32_t kRegIdinten    = 0x090;
constexpr uint32_t kRegDscaddr    = 0x094;
constexpr uint32_t kRegBufaddr    = 0x098;
constexpr uint32_t kRegCardthrctl = 0x100;
constexpr uint32_t kRegFifo       = 0x200;

// ---- CTRL bits ----
constexpr uint32_t kCtrlReset     = 1u << 0;
constexpr uint32_t kCtrlFifoReset = 1u << 1;
constexpr uint32_t kCtrlDmaReset  = 1u << 2;
constexpr uint32_t kCtrlIntEn     = 1u << 4;
constexpr uint32_t kCtrlDmaEn     = 1u << 5;
constexpr uint32_t kCtrlIdmacEn   = 1u << 25;
constexpr uint32_t kCtrlResetAll  = kCtrlReset | kCtrlFifoReset | kCtrlDmaReset;

// ---- BMOD / IDMAC bits ----
constexpr uint32_t kBmodSwr       = 1u << 0;
constexpr uint32_t kBmodFb        = 1u << 1;
constexpr uint32_t kBmodDe        = 1u << 7;
constexpr uint32_t kIdstsTi       = 1u << 0;
constexpr uint32_t kIdstsRi       = 1u << 1;
constexpr uint32_t kIdstsFbe      = 1u << 2;
constexpr uint32_t kIdstsDu       = 1u << 4;
constexpr uint32_t kIdstsCes      = 1u << 5;
constexpr uint32_t kIdstsErr      = kIdstsFbe | kIdstsDu | kIdstsCes;
constexpr uint32_t kIdstsClearAll = 0x337u;

constexpr uint32_t kIdmacDic      = 1u << 1;
constexpr uint32_t kIdmacLd       = 1u << 2;
constexpr uint32_t kIdmacFs       = 1u << 3;
constexpr uint32_t kIdmacCh       = 1u << 4;
constexpr uint32_t kIdmacOwn      = 1u << 31;

struct IdmacDesc {
  uint32_t des0;
  uint32_t des1;
  uint32_t des2;
  uint32_t des3;
};

struct DmaPool {
  uint32_t descPhys = 0;
  IdmacDesc *descVirt = nullptr;
  uint32_t maxDescs = 0;
  uint32_t dataPhys = 0;
  uint8_t *dataVirt = nullptr;
  uint32_t maxBytes = 0;
};

// ---- CTYPE bits ----
constexpr uint32_t kCtype1Bit = 0u;
constexpr uint32_t kCtype4Bit = 1u << 0;

// ---- CMD register bits ----
constexpr uint32_t kCmdRespExpect   = 1u << 6;
constexpr uint32_t kCmdLongResp     = 1u << 7;
constexpr uint32_t kCmdCheckCrc     = 1u << 8;
constexpr uint32_t kCmdDataExpected = 1u << 9;
constexpr uint32_t kCmdWrite        = 1u << 10;
constexpr uint32_t kCmdAutoStop     = 1u << 12;
constexpr uint32_t kCmdWaitPrvData  = 1u << 13;
constexpr uint32_t kCmdStopAbort    = 1u << 14;
constexpr uint32_t kCmdSendInit     = 1u << 15;
constexpr uint32_t kCmdUpdateClk    = 1u << 21;
constexpr uint32_t kCmdUseHoldReg   = 1u << 29;
constexpr uint32_t kCmdStart        = 1u << 31;

// ---- RINTSTS bits ----
constexpr uint32_t kIntRe      = 1u << 1;
constexpr uint32_t kIntCmdDone = 1u << 2;
constexpr uint32_t kIntDto     = 1u << 3;
constexpr uint32_t kIntTxdr    = 1u << 4;
constexpr uint32_t kIntRxdr    = 1u << 5;
constexpr uint32_t kIntRcrc    = 1u << 6;
constexpr uint32_t kIntDcrc    = 1u << 7;
constexpr uint32_t kIntRto     = 1u << 8;
constexpr uint32_t kIntDrt     = 1u << 9;
constexpr uint32_t kIntHto     = 1u << 10;
constexpr uint32_t kIntFrun    = 1u << 11;
constexpr uint32_t kIntHle     = 1u << 12;
constexpr uint32_t kIntSbe     = 1u << 13;
constexpr uint32_t kIntAcd     = 1u << 14;
constexpr uint32_t kIntEbe     = 1u << 15;

constexpr uint32_t kIntCmdErr  = kIntRe | kIntRcrc | kIntRto | kIntHle;
constexpr uint32_t kIntDataErr = kIntDcrc | kIntDrt | kIntHto | kIntFrun | kIntHle | kIntSbe | kIntEbe;

// ---- STATUS bits ----
constexpr uint32_t kStsFifoEmpty = 1u << 2;
constexpr uint32_t kStsFifoFull  = 1u << 3;
constexpr uint32_t kStsDataBusy  = 1u << 9;
inline uint32_t stsFifoCount(uint32_t sts) { return (sts >> 17) & 0x1fffu; }

// ---- CARDTHRCTL bits ----
constexpr uint32_t kCardRdThrEn = 1u << 0;
inline uint32_t cardRdThr(uint32_t bytes) { return ((bytes & 0xfffu) << 16) | kCardRdThrEn; }

enum Result : int {
  kOk = 0,
  kErrNoHost = -1,
  kErrResetTimeout = -2,
  kErrClockUpdate = -3,
  kErrCmdTimeout = -4,
  kErrCmdError = -5,
  kErrDataTimeout = -6,
  kErrDataError = -7,
  kErrCardBusy = -8,
  kErrCardInit = -9,
  kErrBadArg = -10,
  kErrWriteDenied = -11,
};

inline const char *resultName(int r) {
  switch (r) {
    case kOk: return "ok";
    case kErrNoHost: return "host not attached";
    case kErrResetTimeout: return "controller reset timeout";
    case kErrClockUpdate: return "clock update failed";
    case kErrCmdTimeout: return "command timeout";
    case kErrCmdError: return "command error";
    case kErrDataTimeout: return "data transfer timeout";
    case kErrDataError: return "data transfer error";
    case kErrCardBusy: return "card busy timeout";
    case kErrCardInit: return "SD card init failed";
    case kErrBadArg: return "invalid argument";
    case kErrWriteDenied: return "write outside allowed range";
    default: return "unknown";
  }
}

// IEEE 802.3 CRC-32 (used by Gpt.h and NativeSdmmc.cpp).
inline uint32_t crc32(const void *data, size_t bytes, uint32_t seed = 0) {
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint32_t crc = ~seed;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= p[i];
    for (unsigned bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

struct Platform {
  uint32_t (*read32)(void *base, uint32_t offset);
  void (*write32)(void *base, uint32_t offset, uint32_t value);
  uint64_t (*nowUs)();
  void (*delayUs)(uint32_t us);
  void (*log)(const char *fmt, ...);
};

struct Stats {
  uint64_t blocks = 0;
  uint64_t commands = 0;
  uint64_t retries = 0;
  uint64_t recoveries = 0;
  uint64_t failures = 0;
  uint64_t hostResets = 0;
  uint64_t readUs = 0;
  uint64_t writeBlocks = 0;
  uint64_t writeUs = 0;
  uint64_t dmaBlocks = 0;
  uint32_t runFailures = 0;
  uint32_t dmaFailures = 0;
};

struct CardInfo {
  uint32_t verid = 0;
  uint32_t ocr = 0;
  uint32_t cid[4] = {};
  uint32_t csd[4] = {};
  uint16_t rca = 0;
  bool sdhc = false;          // true = block-addressed (CCS=1), false = byte-addressed
  bool highSpeed = false;     // true = switched to 50 MHz via CMD6
  uint32_t clockKhz = 0;
  uint32_t busWidth = 1;
  uint64_t capacityBlocks = 0;
};

class Host {
 public:
  Stats stats;
  CardInfo card;

  void attach(const Platform *platform, void *regs, uint32_t baseClkKhz = 52000) {
    plat_ = platform;
    regs_ = regs;
    baseClkKhz_ = baseClkKhz ? baseClkKhz : 52000;
    ready_ = false;
    multiBlock_ = false;
    dmaEnabled_ = false;
    dmaPool_ = DmaPool{};
    writeEnabled_ = false;
    writeFirst_ = 0;
    writeLast_ = 0;
    fifoDepth_ = 256;
    stats = Stats{};
    card = CardInfo{};
  }

  void attachDma(const DmaPool &pool) { dmaPool_ = pool; }
  void setDma(bool enable) {
    dmaEnabled_ = enable && dmaPool_.descVirt != nullptr && dmaPool_.dataVirt != nullptr &&
                  dmaPool_.maxDescs > 0 && dmaPool_.maxBytes >= kBlockBytes;
  }
  bool dmaEnabled() const { return dmaEnabled_; }
  uint32_t dmaFailures() const { return stats.dmaFailures; }
  void setMultiBlock(bool enable) { multiBlock_ = enable; }
  bool multiBlock() const { return multiBlock_; }
  uint32_t runFailures() const { return stats.runFailures; }

  bool setWriteRange(uint64_t first, uint64_t last) {
    if (!ready_ || first > last) return false;
    writeFirst_ = first;
    writeLast_ = last;
    writeEnabled_ = true;
    return true;
  }

  void clearWriteRange() {
    writeEnabled_ = false;
    writeFirst_ = 0;
    writeLast_ = 0;
  }

  void dump(const char *when) {
    if (!plat_ || !regs_ || !plat_->log) return;
    plat_->log("NativeSdmmc: [%s] VERID=0x%08x CTRL=0x%08x PWREN=0x%x CLKDIV=0x%x CLKENA=0x%x CTYPE=0x%x "
               "RINTSTS=0x%08x STATUS=0x%08x FIFOTH=0x%08x BMOD=0x%x CARDTHR=0x%08x\n",
               when, rd(kRegVerid), rd(kRegCtrl), rd(kRegPwren), rd(kRegClkdiv), rd(kRegClkena), rd(kRegCtype),
               rd(kRegRintsts), rd(kRegStatus), rd(kRegFifoth), rd(kRegBmod), rd(kRegCardthrctl));
  }

  // Full deterministic 3.3V SD card bring-up (400 kHz -> 26 MHz -> optional 52 MHz High-Speed, 4-bit).
  int identify(bool wantHighSpeed = true) {
    if (!plat_ || !regs_) return kErrNoHost;
    ready_ = false;
    card = CardInfo{};
    card.verid = rd(kRegVerid);

    // 1. Reset controller, FIFO and IDMAC; disable interrupts and IDMAC.
    wr(kRegPwren, 1u);
    int r = waitReset(kCtrlResetAll);
    if (r != kOk) return r;
    stats.hostResets++;
    wr(kRegBmod, kBmodSwr);
    wr(kRegCtrl, 0u);  // polled PIO: INT_EN=0, IDMAC_EN=0
    wr(kRegIntmask, 0u);
    wr(kRegRintsts, 0xffffffffu);
    wr(kRegIdinten, 0u);
    wr(kRegIdsts, 0xffffffffu);

    // Configure FIFO threshold for 8-word bursts (MSIZE=2, RX_WMark=7, TX_WMark=64).
    // Note: CTRL_RESET does not clear FIFOTH (UEFI leaves 0x007f0080 on RK3588's 256-word FIFO).
    uint32_t fifoth = rd(kRegFifoth);
    uint32_t rxWmark = (fifoth >> 16) & 0xfffu;
    fifoDepth_ = (rxWmark == 127u) ? 256u : ((rxWmark >= 15u && rxWmark <= 1024u) ? (rxWmark + 1u) : 256u);
    const uint32_t txMark = (fifoDepth_ >= 128u) ? 64u : (fifoDepth_ / 2u);
    wr(kRegFifoth, (2u << 28) | (7u << 16) | txMark);

    wr(kRegTmout, 0xffffffffu);
    wr(kRegDebnce, 0x00ffffffu);
    wr(kRegCtype, kCtype1Bit);
    wr(kRegUhsreg, 0u);
    wr(kRegCardthrctl, 0u);

    // 2. Supply 400 kHz identification clock.
    r = setClockKhz(400);
    if (r != kOk) return r;
    plat_->delayUs(2000);

    // 3. CMD0: GO_IDLE_STATE (with 80 init clocks).
    uint32_t resp[4] = {};
    r = sendCmd(0, 0, kCmdSendInit, resp);
    if (r != kOk) return r;
    plat_->delayUs(2000);

    // 4. CMD8: SEND_IF_COND (2.7-3.6V, check pattern 0xAA).
    bool v2 = false;
    r = sendCmd(8, 0x000001aau, kCmdRespExpect | kCmdCheckCrc, resp);
    if (r == kOk && (resp[0] & 0xfffu) == 0x1aau) {
      v2 = true;
    }

    // 5. CMD55 + ACMD41: SD_SEND_OP_COND (3.3V only, HCS=1 if v2, S18R=0).
    const uint32_t acmd41Arg = (v2 ? (1u << 30) : 0u) | 0x00ff8000u;
    const uint64_t deadline = plat_->nowUs() + 1500000ull;
    bool powered = false;
    while (plat_->nowUs() < deadline) {
      r = sendCmd(55, 0, kCmdRespExpect | kCmdCheckCrc, resp);
      if (r != kOk) {
        plat_->delayUs(5000);
        continue;
      }
      r = sendCmd(41, acmd41Arg, kCmdRespExpect, resp);  // R3: no CRC check
      if (r != kOk) {
        plat_->delayUs(5000);
        continue;
      }
      if (resp[0] & (1u << 31)) {
        card.ocr = resp[0];
        card.sdhc = (resp[0] & (1u << 30)) != 0;
        powered = true;
        break;
      }
      plat_->delayUs(5000);
    }
    if (!powered) return kErrCardInit;

    // 6. CMD2: ALL_SEND_CID (R2, 128-bit).
    r = sendCmd(2, 0, kCmdRespExpect | kCmdLongResp | kCmdCheckCrc, card.cid);
    if (r != kOk) return r;

    // 7. CMD3: SEND_RELATIVE_ADDR (R6 -> RCA in bits 31:16).
    r = sendCmd(3, 0, kCmdRespExpect | kCmdCheckCrc, resp);
    if (r != kOk) return r;
    card.rca = static_cast<uint16_t>((resp[0] >> 16) & 0xffffu);
    if (!card.rca) return kErrCardInit;

    // 8. CMD9: SEND_CSD (R2, 128-bit) -> decode card capacity.
    r = sendCmd(9, static_cast<uint32_t>(card.rca) << 16, kCmdRespExpect | kCmdLongResp | kCmdCheckCrc, card.csd);
    if (r != kOk) return r;
    decodeCsd();

    // 9. CMD7: SELECT_CARD -> enter TRAN state.
    r = sendCmd(7, static_cast<uint32_t>(card.rca) << 16, kCmdRespExpect | kCmdCheckCrc, resp);
    if (r != kOk) return r;
    r = waitCardNotBusy(500000);
    if (r != kOk) return r;

    // Standard-capacity SD needs explicit 512-byte block length.
    if (!card.sdhc) {
      r = sendCmd(16, kBlockBytes, kCmdRespExpect | kCmdCheckCrc, resp);
      if (r != kOk) return r;
    }

    // 10. CMD55 + ACMD6(2): switch to 4-bit bus width.
    r = sendCmd(55, static_cast<uint32_t>(card.rca) << 16, kCmdRespExpect | kCmdCheckCrc, resp);
    if (r == kOk) {
      r = sendCmd(6, 2u, kCmdRespExpect | kCmdCheckCrc, resp);
    }
    if (r == kOk) {
      wr(kRegCtype, kCtype4Bit);
      card.busWidth = 4;
    } else {
      wr(kRegCtype, kCtype1Bit);
      card.busWidth = 1;
    }

    // 11. Raise clock to 26 MHz (Default Speed, safe margin with baseClk = 52 MHz).
    r = setClockKhz(26000);
    if (r != kOk) return r;
    wr(kRegCardthrctl, cardRdThr(kBlockBytes));

    // 12. Optional CMD6 High-Speed switch (50 MHz). Falls back seamlessly to 26 MHz if refused.
    if (wantHighSpeed && card.busWidth == 4) {
      alignas(4) uint8_t sw[64] = {};
      if (pioRead(6, 0x80fffff1u, 64, 64, sw, false) == kOk && (sw[16] & 0x0fu) == 1u) {
        plat_->delayUs(1000);
        if (setClockKhz(52000) == kOk) {
          card.highSpeed = true;
        }
      }
    }

    ready_ = true;
    if (plat_->log) {
      plat_->log("NativeSdmmc: SD%s card ready: RCA=0x%04x, %llu blocks (%llu MiB), %u-bit, %u kHz%s, FIFO %u words\n",
                 card.sdhc ? "HC/XC" : "SC", card.rca, static_cast<unsigned long long>(card.capacityBlocks),
                 static_cast<unsigned long long>(card.capacityBlocks >> 11), card.busWidth, card.clockKhz,
                 card.highSpeed ? " (HS)" : " (DS)", fifoDepth_);
    }
    return kOk;
  }

  int readBlocks(uint64_t lba, uint32_t count, void *out) {
    if (!ready_ || !out || !count) return kErrBadArg;
    if (card.capacityBlocks && (lba >= card.capacityBlocks || count > card.capacityBlocks - lba)) return kErrBadArg;
    const uint64_t begin = plat_->nowUs();
    uint8_t *dst = static_cast<uint8_t *>(out);
    uint32_t done = 0;
    while (done < count) {
      uint32_t chunk = multiBlock_ ? (count - done) : 1u;
      if (chunk > kMaxRunBlocks) chunk = kMaxRunBlocks;
      const uint64_t at = lba + done;
      int r = readChunkWithRetry(at, chunk, dst + static_cast<size_t>(done) * kBlockBytes);
      if (r != kOk) {
        stats.failures++;
        if (chunk > 1) stats.runFailures++;
        return r;
      }
      done += chunk;
      stats.blocks += chunk;
    }
    stats.readUs += plat_->nowUs() - begin;
    return kOk;
  }

  int writeBlocks(uint64_t lba, uint32_t count, const void *in) {
    if (!ready_ || !in || !count) return kErrBadArg;
    if (!writeEnabled_ || lba < writeFirst_ || count > writeLast_ - lba + 1 || lba > writeLast_) {
      return kErrWriteDenied;
    }
    if (card.capacityBlocks && (lba >= card.capacityBlocks || count > card.capacityBlocks - lba)) return kErrBadArg;
    const uint64_t begin = plat_->nowUs();
    const uint8_t *src = static_cast<const uint8_t *>(in);
    uint32_t done = 0;
    while (done < count) {
      uint32_t chunk = multiBlock_ ? (count - done) : 1u;
      if (chunk > kMaxRunBlocks) chunk = kMaxRunBlocks;
      const uint64_t at = lba + done;
      int r = writeChunkWithRetry(at, chunk, src + static_cast<size_t>(done) * kBlockBytes);
      if (r != kOk) {
        stats.failures++;
        return r;
      }
      done += chunk;
      stats.writeBlocks += chunk;
    }
    stats.writeUs += plat_->nowUs() - begin;
    return kOk;
  }

  int flushCache() {
    if (!ready_) return kErrNoHost;
    int r = waitCardNotBusy(1000000);
    if (r != kOk) return r;
    return waitCardTran(1000000);
  }

 private:
  const Platform *plat_ = nullptr;
  void *regs_ = nullptr;
  uint32_t baseClkKhz_ = 52000;
  uint32_t fifoDepth_ = 256;
  bool ready_ = false;
  bool multiBlock_ = false;
  bool dmaEnabled_ = false;
  DmaPool dmaPool_ = {};
  bool writeEnabled_ = false;
  uint64_t writeFirst_ = 0;
  uint64_t writeLast_ = 0;

  uint32_t rd(uint32_t off) const { return plat_->read32(regs_, off); }
  void wr(uint32_t off, uint32_t v) const { plat_->write32(regs_, off, v); }

  uint32_t blockArg(uint64_t lba) const {
    return card.sdhc ? static_cast<uint32_t>(lba) : static_cast<uint32_t>(lba * kBlockBytes);
  }

  int waitReset(uint32_t mask) {
    wr(kRegCtrl, (rd(kRegCtrl) & ~kCtrlResetAll) | mask);
    const uint64_t deadline = plat_->nowUs() + 100000ull;
    while (plat_->nowUs() < deadline) {
      if ((rd(kRegCtrl) & mask) == 0) return kOk;
      plat_->delayUs(5);
    }
    return kErrResetTimeout;
  }

  int waitCardNotBusy(uint32_t timeoutUs) {
    const uint64_t deadline = plat_->nowUs() + timeoutUs;
    while (plat_->nowUs() < deadline) {
      if (!(rd(kRegStatus) & kStsDataBusy)) return kOk;
      plat_->delayUs(10);
    }
    return kErrCardBusy;
  }

  int updateClock() {
    wr(kRegRintsts, kIntHle);
    wr(kRegCmd, kCmdStart | kCmdUpdateClk | kCmdWaitPrvData);
    const uint64_t deadline = plat_->nowUs() + 100000ull;
    while (plat_->nowUs() < deadline) {
      if (!(rd(kRegCmd) & kCmdStart)) return kOk;
      if (rd(kRegRintsts) & kIntHle) {
        wr(kRegRintsts, kIntHle);
        return kErrClockUpdate;
      }
      plat_->delayUs(5);
    }
    return kErrClockUpdate;
  }

  int setClockKhz(uint32_t targetKhz) {
    if (!targetKhz) return kErrBadArg;
    int r = waitCardNotBusy(500000);
    if (r != kOk) return r;

    uint32_t div = 0;
    if (targetKhz < baseClkKhz_) {
      div = (baseClkKhz_ + (2u * targetKhz) - 1u) / (2u * targetKhz);
      if (div > 255u) div = 255u;
    }

    wr(kRegClkena, 0u);
    r = updateClock();
    if (r != kOk) return r;

    wr(kRegClksrc, 0u);
    wr(kRegClkdiv, div);
    r = updateClock();
    if (r != kOk) return r;

    wr(kRegClkena, 1u);
    r = updateClock();
    if (r != kOk) return r;

    card.clockKhz = div ? (baseClkKhz_ / (2u * div)) : baseClkKhz_;
    return kOk;
  }

  int sendCmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t resp[4]) {
    if (!(flags & kCmdStopAbort)) {
      int r = waitCardNotBusy(500000);
      if (r != kOk) return r;
    }
    wr(kRegRintsts, 0xffffffffu);
    wr(kRegCmdarg, arg);
    const uint32_t cmd = (idx & 0x3fu) | flags | kCmdUseHoldReg | kCmdStart;
    wr(kRegCmd, cmd);
    stats.commands++;

    const uint64_t deadline = plat_->nowUs() + 200000ull;
    uint32_t sts = 0;
    while (true) {
      sts = rd(kRegRintsts);
      if (sts & kIntCmdDone) break;
      if (sts & kIntCmdErr) {
        wr(kRegRintsts, sts);
        return (sts & kIntRto) ? kErrCmdTimeout : kErrCmdError;
      }
      if (plat_->nowUs() >= deadline) return kErrCmdTimeout;
      plat_->delayUs(2);
    }
    wr(kRegRintsts, kIntCmdDone);
    if (sts & kIntCmdErr) {
      wr(kRegRintsts, sts & kIntCmdErr);
      return (sts & kIntRto) ? kErrCmdTimeout : kErrCmdError;
    }
    if (resp) {
      resp[0] = rd(kRegResp0);
      if (flags & kCmdLongResp) {
        resp[1] = rd(kRegResp1);
        resp[2] = rd(kRegResp2);
        resp[3] = rd(kRegResp3);
      }
    }
    return kOk;
  }

  void decodeCsd() {
    // DW-MSHC raw 128-bit R2 response: csd[3]=bits[127:96], csd[2]=bits[95:64], csd[1]=bits[63:32], csd[0]=bits[31:0].
    const uint32_t structure = (card.csd[3] >> 30) & 3u;
    if (structure == 1) {
      // CSD Version 2.0 (SDHC/SDXC): C_SIZE is bits [69:48].
      const uint64_t cSize = (static_cast<uint64_t>(card.csd[2] & 0x3fu) << 16) | ((card.csd[1] >> 16) & 0xffffu);
      card.capacityBlocks = (cSize + 1ull) * 1024ull;
    } else if (structure == 0) {
      // CSD Version 1.0 (SDSC).
      const uint32_t readBlLen = (card.csd[2] >> 16) & 0xfu;
      const uint32_t cSize = ((card.csd[2] & 0x3ffu) << 2) | ((card.csd[1] >> 30) & 0x3u);
      const uint32_t cSizeMult = (card.csd[1] >> 15) & 0x7u;
      const uint64_t bytes = (static_cast<uint64_t>(cSize) + 1ull) << (cSizeMult + 2u + readBlLen);
      card.capacityBlocks = bytes / kBlockBytes;
    }
  }

  int waitCardTran(uint32_t timeoutUs) {
    const uint64_t deadline = plat_->nowUs() + timeoutUs;
    uint32_t resp[4] = {};
    while (plat_->nowUs() < deadline) {
      int r = sendCmd(13, static_cast<uint32_t>(card.rca) << 16, kCmdRespExpect | kCmdCheckCrc, resp);
      if (r == kOk) {
        const uint32_t state = (resp[0] >> 9) & 0xfu;
        const bool readyForData = (resp[0] & (1u << 8)) != 0;
        if (readyForData && state == 4u) return kOk;
      }
      plat_->delayUs(100);
    }
    return kErrCardBusy;
  }

  void recoverAfterError() {
    stats.recoveries++;
    uint32_t resp[4] = {};
    (void)sendCmd(12, 0, kCmdRespExpect | kCmdCheckCrc | kCmdStopAbort, resp);
    (void)waitReset(kCtrlFifoReset);
    wr(kRegRintsts, 0xffffffffu);
    (void)waitCardNotBusy(200000);
  }

  int pioRead(uint32_t cmdIdx, uint32_t arg, uint32_t blkSize, uint32_t totalBytes, uint8_t *dst, bool autoStop) {
    int r = waitCardNotBusy(500000);
    if (r != kOk) return r;
    r = waitReset(kCtrlFifoReset);
    if (r != kOk) return r;

    wr(kRegRintsts, 0xffffffffu);
    wr(kRegBlksiz, blkSize);
    wr(kRegBytcnt, totalBytes);
    wr(kRegCmdarg, arg);

    uint32_t cmd = (cmdIdx & 0x3fu) | kCmdRespExpect | kCmdCheckCrc | kCmdDataExpected |
                   kCmdWaitPrvData | kCmdUseHoldReg | kCmdStart;
    if (autoStop) cmd |= kCmdAutoStop;
    wr(kRegCmd, cmd);
    stats.commands++;

    uint32_t readBytes = 0;
    bool cmdDone = false;
    uint32_t idleSpins = 0;
    const uint64_t deadline = plat_->nowUs() + 2000000ull;

    while (true) {
      // Drain RX FIFO first in a tight loop to avoid overrun at 52 MHz.
      uint32_t words = stsFifoCount(rd(kRegStatus));
      if (words > 0) {
        idleSpins = 0;
        while (words > 0 && readBytes < totalBytes) {
          const uint32_t w = rd(kRegFifo);
          const uint32_t remain = totalBytes - readBytes;
          if (remain >= 4) {
            dst[readBytes + 0] = static_cast<uint8_t>(w);
            dst[readBytes + 1] = static_cast<uint8_t>(w >> 8);
            dst[readBytes + 2] = static_cast<uint8_t>(w >> 16);
            dst[readBytes + 3] = static_cast<uint8_t>(w >> 24);
            readBytes += 4;
          } else {
            for (uint32_t b = 0; b < remain; ++b) dst[readBytes + b] = static_cast<uint8_t>(w >> (8 * b));
            readBytes += remain;
          }
          words--;
        }
      }

      const uint32_t rint = rd(kRegRintsts);
      if (rint & kIntCmdDone) cmdDone = true;
      if (rint & (kIntCmdErr | kIntDataErr)) {
        wr(kRegRintsts, rint);
        return (rint & (kIntRto | kIntDrt)) ? kErrDataTimeout : kErrDataError;
      }
      if (rint & kIntRxdr) wr(kRegRintsts, kIntRxdr);

      const bool dto = (rint & kIntDto) != 0;
      const bool acdOk = !autoStop || ((rint & kIntAcd) != 0);
      if (readBytes >= totalBytes && cmdDone && dto && acdOk) {
        wr(kRegRintsts, 0xffffffffu);
        return kOk;
      }

      if ((++idleSpins & 0x3fu) == 0 && plat_->nowUs() >= deadline) return kErrDataTimeout;
    }
  }

  int pioWrite(uint32_t cmdIdx, uint32_t arg, uint32_t blkSize, uint32_t totalBytes, const uint8_t *src, bool autoStop) {
    int r = waitCardNotBusy(500000);
    if (r != kOk) return r;
    r = waitReset(kCtrlFifoReset);
    if (r != kOk) return r;

    wr(kRegRintsts, 0xffffffffu);
    wr(kRegBlksiz, blkSize);
    wr(kRegBytcnt, totalBytes);
    wr(kRegCmdarg, arg);

    uint32_t cmd = (cmdIdx & 0x3fu) | kCmdRespExpect | kCmdCheckCrc | kCmdDataExpected |
                   kCmdWrite | kCmdWaitPrvData | kCmdUseHoldReg | kCmdStart;
    if (autoStop) cmd |= kCmdAutoStop;
    wr(kRegCmd, cmd);
    stats.commands++;

    uint32_t writtenBytes = 0;
    bool cmdDone = false;
    const uint64_t deadline = plat_->nowUs() + 3000000ull;

    while (true) {
      const uint32_t rint = rd(kRegRintsts);
      if (rint & kIntCmdDone) cmdDone = true;
      if (rint & (kIntCmdErr | kIntDataErr)) {
        wr(kRegRintsts, rint);
        return (rint & (kIntRto | kIntDrt)) ? kErrDataTimeout : kErrDataError;
      }

      while (writtenBytes < totalBytes && !(rd(kRegStatus) & kStsFifoFull)) {
        uint32_t w = 0;
        const uint32_t remain = totalBytes - writtenBytes;
        if (remain >= 4) {
          w = static_cast<uint32_t>(src[writtenBytes + 0]) |
              (static_cast<uint32_t>(src[writtenBytes + 1]) << 8) |
              (static_cast<uint32_t>(src[writtenBytes + 2]) << 16) |
              (static_cast<uint32_t>(src[writtenBytes + 3]) << 24);
          writtenBytes += 4;
        } else {
          for (uint32_t b = 0; b < remain; ++b) w |= static_cast<uint32_t>(src[writtenBytes + b]) << (8 * b);
          writtenBytes += remain;
        }
        wr(kRegFifo, w);
      }
      if (rint & kIntTxdr) wr(kRegRintsts, kIntTxdr);

      const bool dto = (rint & kIntDto) != 0;
      const bool acdOk = !autoStop || ((rint & kIntAcd) != 0);
      if (writtenBytes >= totalBytes && cmdDone && dto && acdOk) {
        wr(kRegRintsts, 0xffffffffu);
        break;
      }

      if (plat_->nowUs() >= deadline) return kErrDataTimeout;
    }

    r = waitCardNotBusy(1000000);
    if (r != kOk) return r;
    return waitCardTran(1000000);
  }

  bool canUseDma(uint32_t totalBytes) const {
    if (!dmaEnabled_ || !totalBytes || totalBytes > dmaPool_.maxBytes) return false;
    const uint32_t needDescs = (totalBytes + 4095u) / 4096u;
    return needDescs > 0 && needDescs <= dmaPool_.maxDescs;
  }

  void stopIdmac() {
    wr(kRegCtrl, kCtrlFifoReset | kCtrlDmaReset);
    (void)waitReset(kCtrlFifoReset | kCtrlDmaReset);
    wr(kRegBmod, kBmodSwr);
    for (uint32_t spin = 0; spin < 1000 && (rd(kRegBmod) & kBmodSwr); ++spin) plat_->delayUs(1);
    wr(kRegBmod, 0u);
    wr(kRegCtrl, 0u);
    wr(kRegIdsts, kIdstsClearAll);
    wr(kRegRintsts, 0xffffffffu);
  }

  void fillIdmacDescs(uint32_t totalBytes) {
    const uint32_t n = (totalBytes + 4095u) / 4096u;
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t off = i * 4096u;
      const uint32_t len = (totalBytes - off > 4096u) ? 4096u : (totalBytes - off);
      const bool first = (i == 0);
      const bool last = (i + 1u == n);
      uint32_t des0 = kIdmacOwn;
      if (first) des0 |= kIdmacFs;
      if (last) {
        des0 |= kIdmacLd;  // last descriptor: no CH, no DIC -> asserts IDSTS_RI on completion
      } else {
        des0 |= kIdmacCh | kIdmacDic;
      }
      volatile IdmacDesc *d = &dmaPool_.descVirt[i];
      d->des1 = len & 0x1fffu;
      d->des2 = dmaPool_.dataPhys + off;
      d->des3 = last ? 0u : (dmaPool_.descPhys + (i + 1u) * static_cast<uint32_t>(sizeof(IdmacDesc)));
      d->des0 = des0;
    }
  }

  int dmaRead(uint32_t cmdIdx, uint32_t arg, uint32_t blkSize, uint32_t totalBytes, uint8_t *dst, bool autoStop) {
    int r = waitCardNotBusy(500000);
    if (r != kOk) return r;
    r = waitReset(kCtrlFifoReset | kCtrlDmaReset);
    if (r != kOk) return r;

    fillIdmacDescs(totalBytes);
    wr(kRegBmod, kBmodSwr);
    for (uint32_t spin = 0; spin < 1000 && (rd(kRegBmod) & kBmodSwr); ++spin) plat_->delayUs(1);
    wr(kRegIdsts, kIdstsClearAll);
    // Critical DW-MSHC contract (matches edk2-rk3588 DwMmcHci.c:134): IDINTEN gates IDSTS status latching.
    // Global CTRL.INT_EN stays 0 so no CPU IRQ is raised in polled mode.
    wr(kRegIdinten, kIdstsClearAll);
    wr(kRegDbaddr, dmaPool_.descPhys);
    wr(kRegCtrl, kCtrlIdmacEn);
    wr(kRegBmod, kBmodFb | kBmodDe);

    wr(kRegRintsts, 0xffffffffu);
    wr(kRegBlksiz, blkSize);
    wr(kRegBytcnt, totalBytes);
    wr(kRegCmdarg, arg);

    uint32_t cmd = (cmdIdx & 0x3fu) | kCmdRespExpect | kCmdCheckCrc | kCmdDataExpected |
                   kCmdWaitPrvData | kCmdUseHoldReg | kCmdStart;
    if (autoStop) cmd |= kCmdAutoStop;
    wr(kRegCmd, cmd);
    wr(kRegPldmnd, 1u);
    stats.commands++;

    bool cmdDone = false;
    uint32_t idleSpins = 0;
    const uint64_t deadline = plat_->nowUs() + 2000000ull;
    while (true) {
      const uint32_t rint = rd(kRegRintsts);
      const uint32_t idsts = rd(kRegIdsts);
      if (rint & kIntCmdDone) cmdDone = true;
      if ((rint & (kIntCmdErr | kIntDataErr)) || (idsts & kIdstsErr)) {
        if (plat_->log && stats.dmaFailures < 4) {
          plat_->log("NativeSdmmc: dma err rint=0x%08x idsts=0x%08x sts=0x%08x dsc=0x%08x buf=0x%08x ctrl=0x%08x bmod=0x%x\n",
                     rint, idsts, rd(kRegStatus), rd(kRegDscaddr), rd(kRegBufaddr), rd(kRegCtrl), rd(kRegBmod));
        }
        stopIdmac();
        return (rint & (kIntRto | kIntDrt)) ? kErrDataTimeout : kErrDataError;
      }
      const bool dto = (rint & kIntDto) != 0;
      const bool acdOk = !autoStop || ((rint & kIntAcd) != 0);
      const bool dmaDone = (idsts & kIdstsRi) != 0;
      if (cmdDone && dto && acdOk && dmaDone) {
        stopIdmac();
        // Fast copy out from non-cacheable 32-bit DMA bounce pool into caller buffer.
        __builtin_memcpy(dst, dmaPool_.dataVirt, totalBytes);
        return kOk;
      }
      if ((++idleSpins & 0x3fu) == 0 && plat_->nowUs() >= deadline) {
        if (plat_->log && stats.dmaFailures < 4) {
          plat_->log("NativeSdmmc: dma timeout rint=0x%08x idsts=0x%08x sts=0x%08x dsc=0x%08x buf=0x%08x ctrl=0x%08x bmod=0x%x\n",
                     rint, idsts, rd(kRegStatus), rd(kRegDscaddr), rd(kRegBufaddr), rd(kRegCtrl), rd(kRegBmod));
        }
        stopIdmac();
        return kErrDataTimeout;
      }
    }
  }

  int readChunkWithRetry(uint64_t lba, uint32_t blocks, uint8_t *dst) {
    const bool multi = blocks > 1;
    const uint32_t cmd = multi ? 18u : 17u;
    const uint32_t totalBytes = blocks * kBlockBytes;
    if (canUseDma(totalBytes)) {
      int r = dmaRead(cmd, blockArg(lba), kBlockBytes, totalBytes, dst, multi);
      if (r == kOk) {
        stats.dmaBlocks += blocks;
        return kOk;
      }
      stats.dmaFailures++;
      stats.retries++;
      recoverAfterError();
    }
    int r = pioRead(cmd, blockArg(lba), kBlockBytes, totalBytes, dst, multi);
    if (r == kOk) return kOk;
    stats.retries++;
    recoverAfterError();
    return pioRead(cmd, blockArg(lba), kBlockBytes, totalBytes, dst, multi);
  }

  int writeChunkWithRetry(uint64_t lba, uint32_t blocks, const uint8_t *src) {
    const bool multi = blocks > 1;
    const uint32_t cmd = multi ? 25u : 24u;
    int r = pioWrite(cmd, blockArg(lba), kBlockBytes, blocks * kBlockBytes, src, multi);
    if (r == kOk) return kOk;
    stats.retries++;
    recoverAfterError();
    return pioWrite(cmd, blockArg(lba), kBlockBytes, blocks * kBlockBytes, src, multi);
  }
};

}  // namespace sdmmc
