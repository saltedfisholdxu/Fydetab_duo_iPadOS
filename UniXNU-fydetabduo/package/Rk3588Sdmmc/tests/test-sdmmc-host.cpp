// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for SdmmcHost.h + Gpt.h + RootManifest.h against a synthetic DW-MSHC register model.
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../Gpt.h"
#include "../PackedSeed.h"
#include "../RootManifest.h"
#include "../SdmmcHost.h"

namespace {

struct MockDwMshc {
  uint32_t regs[0x200 / 4] = {};
  uint64_t timeUs = 1000;
  uint32_t cardBlocks = 65536;  // 32 MiB synthetic SDHC card
  std::vector<uint8_t> disk;
  std::vector<uint32_t> rxFifo;
  size_t rxPos = 0;
  uint32_t txTotal = 0;
  uint32_t txWritten = 0;
  uint64_t txLba = 0;
  bool txAutoStop = false;
  bool appCmd = false;
  uint16_t rca = 0xaaaa;
  uint32_t busWidth = 1;
  bool highSpeed = false;

  // Synthetic 32-bit IDMAC address space mapped onto host arrays
  uint32_t dmaDescBasePhys = 0x62100000u;
  sdmmc::IdmacDesc *dmaDescs = nullptr;
  uint32_t dmaDescCap = 0;
  uint32_t dmaDataBasePhys = 0x62101000u;
  uint8_t *dmaData = nullptr;
  uint32_t dmaDataCap = 0;
  bool injectDmaFbe = false;
  uint32_t dmaTransfers = 0;

  MockDwMshc() : disk(static_cast<size_t>(cardBlocks) * sdmmc::kBlockBytes, 0) {
    regs[sdmmc::kRegVerid / 4] = 0x5342270au;
    regs[sdmmc::kRegFifoth / 4] = (255u << 16) | 128u;
    for (uint32_t b = 0; b < 64; ++b) {
      for (uint32_t i = 0; i < 512; ++i) {
        disk[b * 512 + i] = static_cast<uint8_t>((b * 37 + i) & 0xff);
      }
    }
  }

  uint32_t read32(uint32_t off) {
    if (off == sdmmc::kRegFifo) {
      assert(rxPos < rxFifo.size());
      uint32_t w = rxFifo[rxPos++];
      return w;
    }
    if (off == sdmmc::kRegStatus) {
      uint32_t words = (rxPos < rxFifo.size()) ? static_cast<uint32_t>(rxFifo.size() - rxPos) : 0u;
      uint32_t sts = (words & 0x1fffu) << 17;
      if (words == 0) sts |= sdmmc::kStsFifoEmpty;
      return sts;
    }
    return regs[off / 4];
  }

  void write32(uint32_t off, uint32_t val) {
    if (off == sdmmc::kRegFifo) {
      assert(txWritten < txTotal);
      size_t bytePos = static_cast<size_t>(txLba) * 512 + txWritten;
      disk[bytePos + 0] = static_cast<uint8_t>(val);
      disk[bytePos + 1] = static_cast<uint8_t>(val >> 8);
      disk[bytePos + 2] = static_cast<uint8_t>(val >> 16);
      disk[bytePos + 3] = static_cast<uint8_t>(val >> 24);
      txWritten += 4;
      if (txWritten >= txTotal) {
        regs[sdmmc::kRegRintsts / 4] |= sdmmc::kIntDto | (txAutoStop ? sdmmc::kIntAcd : 0u);
      }
      return;
    }
    if (off == sdmmc::kRegRintsts) {
      regs[off / 4] &= ~val;
      return;
    }
    if (off == sdmmc::kRegIdsts) {
      regs[off / 4] &= ~val;
      return;
    }
    if (off == sdmmc::kRegBmod) {
      // SWR self-clears immediately
      regs[off / 4] = val & ~sdmmc::kBmodSwr;
      return;
    }
    if (off == sdmmc::kRegCtrl) {
      // Self-clearing reset bits
      regs[off / 4] = val & ~sdmmc::kCtrlResetAll;
      if (val & sdmmc::kCtrlFifoReset) {
        rxFifo.clear();
        rxPos = 0;
      }
      return;
    }
    regs[off / 4] = val;
    if (off == sdmmc::kRegCmd && (val & sdmmc::kCmdStart)) {
      execCmd(val);
    }
  }

  void execCmd(uint32_t cmd) {
    regs[sdmmc::kRegCmd / 4] = cmd & ~sdmmc::kCmdStart;
    if (cmd & sdmmc::kCmdUpdateClk) return;
    assert((cmd & sdmmc::kCmdUseHoldReg) != 0);
    const uint32_t idx = cmd & 0x3fu;
    const uint32_t arg = regs[sdmmc::kRegCmdarg / 4];
    regs[sdmmc::kRegResp0 / 4] = 0x900;  // READY_FOR_DATA | TRAN
    regs[sdmmc::kRegRintsts / 4] |= sdmmc::kIntCmdDone;

    if (appCmd) {
      appCmd = false;
      if (idx == 41) {
        regs[sdmmc::kRegResp0 / 4] = 0xc0ff8000u;  // ready + CCS=1 (SDHC)
        return;
      }
      if (idx == 6) {
        busWidth = (arg == 2) ? 4 : 1;
        return;
      }
    }
    switch (idx) {
      case 0: break;
      case 8: regs[sdmmc::kRegResp0 / 4] = arg; break;
      case 55: appCmd = true; break;
      case 2:
        regs[sdmmc::kRegResp0 / 4] = 0x11223344u;
        regs[sdmmc::kRegResp1 / 4] = 0x55667788u;
        regs[sdmmc::kRegResp2 / 4] = 0x99aabbcdu;
        regs[sdmmc::kRegResp3 / 4] = 0x1b534d00u;
        break;
      case 3:
        regs[sdmmc::kRegResp0 / 4] = static_cast<uint32_t>(rca) << 16;
        break;
      case 9: {
        // CSD v2.0: C_SIZE = (cardBlocks / 1024) - 1 = 63
        const uint32_t cSize = (cardBlocks / 1024u) - 1u;
        regs[sdmmc::kRegResp3 / 4] = 1u << 30;
        regs[sdmmc::kRegResp2 / 4] = (cSize >> 16) & 0x3fu;
        regs[sdmmc::kRegResp1 / 4] = (cSize & 0xffffu) << 16;
        regs[sdmmc::kRegResp0 / 4] = 0;
        break;
      }
      case 6: {
        // CMD6 SWITCH_FUNC -> 64-byte status indicating group 1 switched to High-Speed (1)
        highSpeed = true;
        rxFifo.assign(16, 0);
        uint8_t sw[64] = {};
        sw[16] = 0x01;
        for (int i = 0; i < 16; ++i) {
          rxFifo[i] = sw[4 * i] | (sw[4 * i + 1] << 8) | (sw[4 * i + 2] << 16) | (sw[4 * i + 3] << 24);
        }
        rxPos = 0;
        regs[sdmmc::kRegRintsts / 4] |= sdmmc::kIntRxdr | sdmmc::kIntDto;
        break;
      }
      case 17:
      case 18: {
        const uint32_t bytes = regs[sdmmc::kRegBytcnt / 4];
        const bool autoStop = (cmd & sdmmc::kCmdAutoStop) != 0;
        assert(autoStop == (idx == 18));
        const bool idmac = (regs[sdmmc::kRegCtrl / 4] & sdmmc::kCtrlIdmacEn) != 0 &&
                           (regs[sdmmc::kRegBmod / 4] & sdmmc::kBmodDe) != 0;
        if (idmac) {
          if (injectDmaFbe) {
            injectDmaFbe = false;
            regs[sdmmc::kRegIdsts / 4] |= sdmmc::kIdstsFbe;
            break;
          }
          assert(dmaDescs != nullptr && dmaData != nullptr);
          uint32_t curPhys = regs[sdmmc::kRegDbaddr / 4];
          uint32_t copied = 0;
          uint32_t steps = 0;
          while (curPhys != 0 && steps < dmaDescCap) {
            assert(curPhys >= dmaDescBasePhys);
            const uint32_t idxDesc = (curPhys - dmaDescBasePhys) / static_cast<uint32_t>(sizeof(sdmmc::IdmacDesc));
            assert(idxDesc < dmaDescCap);
            sdmmc::IdmacDesc &d = dmaDescs[idxDesc];
            assert((d.des0 & sdmmc::kIdmacOwn) != 0);
            if (steps == 0) assert((d.des0 & sdmmc::kIdmacFs) != 0);
            const uint32_t len = d.des1 & 0x1fffu;
            assert(d.des2 >= dmaDataBasePhys && (d.des2 - dmaDataBasePhys) + len <= dmaDataCap);
            memcpy(dmaData + (d.des2 - dmaDataBasePhys),
                   disk.data() + static_cast<size_t>(arg) * 512 + copied, len);
            d.des0 &= ~sdmmc::kIdmacOwn;
            copied += len;
            steps++;
            if (d.des0 & sdmmc::kIdmacLd) {
              assert((d.des0 & sdmmc::kIdmacCh) == 0);
              assert((d.des0 & sdmmc::kIdmacDic) == 0);
              assert(d.des3 == 0);
              break;
            }
            assert((d.des0 & sdmmc::kIdmacCh) != 0);
            curPhys = d.des3;
          }
          assert(copied == bytes);
          dmaTransfers++;
          // Real DW-MSHC only latches IDSTS.RI when IDINTEN enables RI.
          if (regs[sdmmc::kRegIdinten / 4] & sdmmc::kIdstsRi) {
            regs[sdmmc::kRegIdsts / 4] |= sdmmc::kIdstsRi;
          }
          regs[sdmmc::kRegRintsts / 4] |= sdmmc::kIntDto | (autoStop ? sdmmc::kIntAcd : 0u);
          break;
        }
        rxFifo.resize(bytes / 4);
        for (uint32_t i = 0; i < bytes / 4; ++i) {
          const size_t off = static_cast<size_t>(arg) * 512 + i * 4;
          rxFifo[i] = disk[off] | (disk[off + 1] << 8) | (disk[off + 2] << 16) | (disk[off + 3] << 24);
        }
        rxPos = 0;
        regs[sdmmc::kRegRintsts / 4] |= sdmmc::kIntRxdr | sdmmc::kIntDto | (autoStop ? sdmmc::kIntAcd : 0u);
        break;
      }
      case 24:
      case 25: {
        txTotal = regs[sdmmc::kRegBytcnt / 4];
        txWritten = 0;
        txLba = arg;
        txAutoStop = (cmd & sdmmc::kCmdAutoStop) != 0;
        assert(txAutoStop == (idx == 25));
        regs[sdmmc::kRegRintsts / 4] |= sdmmc::kIntTxdr;
        break;
      }
      default: break;
    }
  }
};

MockDwMshc *gMock = nullptr;
uint32_t mockRd(void *, uint32_t off) { return gMock->read32(off); }
void mockWr(void *, uint32_t off, uint32_t v) { gMock->write32(off, v); }
uint64_t mockNow() { return gMock->timeUs += 5; }
void mockDelay(uint32_t us) { gMock->timeUs += us; }
void mockLog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
}

const sdmmc::Platform kMockPlat = {mockRd, mockWr, mockNow, mockDelay, mockLog};

}  // namespace

int main() {
  MockDwMshc mock;
  gMock = &mock;
  sdmmc::Host host;
  host.attach(&kMockPlat, &mock, 52000);
  assert(host.identify(true) == sdmmc::kOk);
  assert(host.card.sdhc);
  assert(host.card.rca == 0xaaaa);
  assert(host.card.busWidth == 4);
  assert(host.card.highSpeed);
  assert(host.card.clockKhz == 52000);
  assert(host.card.capacityBlocks == 65536);

  // Single-block and multi-block PIO read equality
  uint8_t bufA[512 * 24] = {}, bufB[512 * 24] = {}, bufDma[512 * 24] = {};
  host.setMultiBlock(false);
  assert(host.readBlocks(4, 24, bufA) == sdmmc::kOk);
  host.setMultiBlock(true);
  assert(host.readBlocks(4, 24, bufB) == sdmmc::kOk);
  assert(memcmp(bufA, bufB, sizeof(bufA)) == 0);
  assert(bufA[0] == static_cast<uint8_t>((4 * 37) & 0xff));

  // 32-bit IDMAC multi-descriptor (3 x 4 KiB = 24 blocks) DMA read + CRC equality + automatic PIO fallback on FBE
  std::vector<sdmmc::IdmacDesc> descPool(64);
  std::vector<uint8_t> dataPool(256 * 1024, 0);
  mock.dmaDescs = descPool.data();
  mock.dmaDescCap = static_cast<uint32_t>(descPool.size());
  mock.dmaData = dataPool.data();
  mock.dmaDataCap = static_cast<uint32_t>(dataPool.size());

  sdmmc::DmaPool pool;
  pool.descPhys = mock.dmaDescBasePhys;
  pool.descVirt = descPool.data();
  pool.maxDescs = static_cast<uint32_t>(descPool.size());
  pool.dataPhys = mock.dmaDataBasePhys;
  pool.dataVirt = dataPool.data();
  pool.maxBytes = static_cast<uint32_t>(dataPool.size());
  host.attachDma(pool);
  host.setDma(true);
  assert(host.dmaEnabled());

  assert(host.readBlocks(4, 24, bufDma) == sdmmc::kOk);
  assert(memcmp(bufA, bufDma, sizeof(bufA)) == 0);
  assert(mock.dmaTransfers == 1);
  assert(host.stats.dmaBlocks == 24);
  assert(host.dmaFailures() == 0);

  // Inject an IDMAC fatal bus error -> verify seamless fallback to PIO with intact data!
  memset(bufDma, 0, sizeof(bufDma));
  mock.injectDmaFbe = true;
  assert(host.readBlocks(4, 24, bufDma) == sdmmc::kOk);
  assert(memcmp(bufA, bufDma, sizeof(bufA)) == 0);
  assert(host.dmaFailures() == 1);
  host.setDma(false);

  // Write safety gate must refuse writes by default and outside allowed window
  uint8_t pattern[512 * 2];
  memset(pattern, 0x5a, sizeof(pattern));
  assert(host.writeBlocks(100, 1, pattern) == sdmmc::kErrWriteDenied);
  assert(host.setWriteRange(200, 209));
  assert(host.writeBlocks(199, 1, pattern) == sdmmc::kErrWriteDenied);
  assert(host.writeBlocks(209, 2, pattern) == sdmmc::kErrWriteDenied);
  assert(host.writeBlocks(200, 2, pattern) == sdmmc::kOk);
  assert(host.flushCache() == sdmmc::kOk);

  uint8_t readback[512 * 2] = {};
  assert(host.readBlocks(200, 2, readback) == sdmmc::kOk);
  assert(memcmp(pattern, readback, sizeof(pattern)) == 0);
  host.clearWriteRange();
  assert(host.writeBlocks(200, 1, pattern) == sdmmc::kErrWriteDenied);

  // PackedSeed (DBRDISK1 32 GiB + legacy raw 2 GiB + rejection cases)
  {
    auto put32 = [](std::vector<uint8_t> &v, size_t off, uint32_t x) { memcpy(&v[off], &x, 4); };
    auto put64 = [](std::vector<uint8_t> &v, size_t off, uint64_t x) { memcpy(&v[off], &x, 8); };

    // 1. Valid 32 GiB DBRDISK1 with 2 extents: offset 0 (4 KiB NXSB) and offset 84 MiB (4 KiB)
    constexpr uint64_t k32G = 32ull << 30;
    constexpr uint64_t kExt1Off = 84ull << 20;
    std::vector<uint8_t> dbr(32 + 2 * 16 + 2 * 4096, 0);
    memcpy(&dbr[0], "DBRDISK1", 8);
    put32(dbr, 8, 1);
    put32(dbr, 12, 4096);
    put64(dbr, 16, k32G);
    put64(dbr, 24, 2);
    put64(dbr, 32, 0);
    put64(dbr, 40, 4096);
    put64(dbr, 48, kExt1Off);
    put64(dbr, 56, 4096);
    // Block 0 NXSB: 4096-byte blocks, 8388608 blocks = 32 GiB, xp_desc ending at 83.95 MiB
    const size_t b0 = 64;
    memcpy(&dbr[b0 + 32], "NXSB", 4);
    put32(dbr, b0 + 36, 4096);
    put64(dbr, b0 + 40, k32G / 4096);
    put32(dbr, b0 + 104, 188);
    put32(dbr, b0 + 108, 18448);
    put64(dbr, b0 + 112, 21304);
    put64(dbr, b0 + 120, 2079);
    dbr[b0 + 4096 + 7] = 0x5c;

    sdmmc::SeedInfo info;
    assert(sdmmc::parseSeed(dbr.data(), dbr.size(), 64ull << 30, info));
    assert(info.packed);
    assert(info.apfsBlock == 4096);
    assert(info.apfsCount == (k32G / 4096));
    assert(info.containerBytes == k32G);
    assert(info.extentCount == 2);
    assert(info.maxExtentEnd == kExt1Off + 4096);
    assert(info.zeroEndBytes == kExt1Off + 4096 + (16ull << 20));
    unsigned seenExt = 0;
    uint8_t marker = 0;
    assert(sdmmc::forEachSeedExtent(dbr.data(), info, [&](uint64_t off, const uint8_t *data, uint64_t len) {
      if (seenExt == 0) { assert(off == 0 && len == 4096); }
      if (seenExt == 1) { assert(off == kExt1Off && len == 4096); marker = data[7]; }
      seenExt++;
      return true;
    }));
    assert(seenExt == 2 && marker == 0x5c);

    // Must reject when maxContainerBytes < 32 GiB (e.g. old 8 GiB cap)
    assert(!sdmmc::parseSeed(dbr.data(), dbr.size(), 8ull << 30, info));

    // Must reject mismatched container vs logical size
    auto badSize = dbr;
    put64(badSize, b0 + 40, (2ull << 30) / 4096);
    assert(!sdmmc::parseSeed(badSize.data(), badSize.size(), 64ull << 30, info));

    // Must reject overlapping / unsorted extents
    auto badOrder = dbr;
    put64(badOrder, 48, 0);
    assert(!sdmmc::parseSeed(badOrder.data(), badOrder.size(), 64ull << 30, info));

    // Must reject trailing bytes
    auto badTrail = dbr;
    badTrail.push_back(0);
    assert(!sdmmc::parseSeed(badTrail.data(), badTrail.size(), 64ull << 30, info));

    // 2. Legacy raw 2 GiB NXSB seed still accepted
    std::vector<uint8_t> raw2g(2 * 4096, 0);
    memcpy(&raw2g[32], "NXSB", 4);
    put32(raw2g, 36, 4096);
    put64(raw2g, 40, (2ull << 30) / 4096);
    assert(sdmmc::parseSeed(raw2g.data(), raw2g.size(), 64ull << 30, info));
    assert(!info.packed && info.containerBytes == (2ull << 30) && info.zeroEndBytes == (64ull << 20));
  }

  printf("PASS: test-sdmmc-host (init, CSD v2, 4-bit HS, PIO, 32-bit IDMAC DMA + FBE fallback, write gate, PackedSeed 32G)\n");
  return 0;
}
