// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// FydetabWifi: Ampak AP6275P (Broadcom BCM43752A2, chip 0xaae8 rev 2, PCI 14e4:449d)
// PCIe 2.0 x1 (RK3588S pcie2x1l2, segment 4) FullMAC MsgBuf driver for Fydetab Duo iPadOS.
//
// Pipeline:
//   1. Map PCIe segment 4 APB/DBI/CFG0 + endpoint BAR0 (32 KiB) & BAR2 (TCM/RAM, 4-8 MiB).
//   2. Scan AXI/DMP EROM from ChipCommon + 0xfc to locate ChipCommon, PCIe2, ARM CR4, 802.11 cores.
//   3. Put ARM CR4 + D11 cores passive, compute TCM RAM size from CR4 bank registers (rambase 0x170000).
//   4. Download fw_bcm43752a2_pcie_ag.bin + stripped nvram_AP6275P.txt into BAR2 TCM, verify readback,
//      write reset vector at TCM+0, release CR4, poll shared_info pointer at end of RAM, dump FW console.
//   5. Allocate one 1 MiB contiguous cache-line-isolated DMA pool (< 2^40, non-coherent dc civac),
//      program MsgBuf v5/v6/v7 common rings & host DMA indices, assert HOSTRDY, post RX/Event/IOCTL buffers.
//   6. Run Broadcom WLC init (ver, cur_etheraddr, CLM blob upload, mpc=0, allmulti=1, event_msgs, WLC_UP),
//      initial RF scan, and register en0 / IO80211 / wifid via WifiNet.cpp (nw_abi.h).
//
// Boot-args:
//   fydetab-wifi=0..5  (default 5: full en0 + Settings Wi-Fi pane; 0=off, 1=probe, 2=fw, 3=scan, 5=net)
//   fydetab-wifi-join=0|1 (default 1: use optional local .cache/firmware/join.txt if embedded)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "nw_abi.h"
#include "WifiLqm.h"
#include "wifi_fw.inc"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" void fydetab_wifi_net_static_init(void) __asm__("__GLOBAL__sub_I_WifiNet.cpp");
extern "C" void fydetab_wifi_net_start(const uint8_t mac[6]);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
extern "C" void thread_set_thread_name(thread_t thread, const char *name);
extern "C" void thread_deallocate(thread_t thread);
extern "C" kern_return_t thread_terminate(thread_t thread);
extern "C" thread_t current_thread(void);

namespace {

// ---- RK3588S PCIe segment 4 (pcie2x1l2) fixed apertures from edk2-rk3588 Rk3588Pcie.h ----
constexpr uint64_t kPcieApb = 0xfe190000ull;
constexpr uint64_t kPcieDbi = 0xa41000000ull;
constexpr uint64_t kPcieCfg0 = 0xa36500000ull;
constexpr uint32_t kApbLtssm = 0x300;
constexpr uint32_t kDbiLinkStatus = 0x80;
constexpr uint32_t kPciCommand = 0x04;
constexpr uint32_t kPciBar0 = 0x10;
constexpr uint32_t kPciBar1 = 0x14;
constexpr uint32_t kPciBar2 = 0x18;
constexpr uint32_t kPciBar3 = 0x1c;
constexpr uint32_t kPciCmdMemory = 1u << 1;
constexpr uint32_t kPciCmdMaster = 1u << 2;
constexpr uint32_t kBar0Window = 0x80;
constexpr uint32_t kBar1Window = 0x84;
constexpr uint32_t kPciRegSubsysCtl = 0x88;
constexpr uint32_t kPciRegSbMbx = 0x98;
constexpr uint32_t kPciRegDevCap = 0xb0;
constexpr uint32_t kPciRegDevCtl = 0xb4;
constexpr uint32_t kPciRegLinkCtl = 0xbc;
constexpr uint32_t kPciFlrCapBit = 1u << 28;
constexpr uint32_t kPciFlrInitBit = 1u << 15;
constexpr uint32_t kPciSsResetStatusBit = 1u << 13;
constexpr uint32_t kChipCommon = 0x18000000u;
constexpr uint32_t kExpectId = 0x449d14e4u;

constexpr uint64_t kMem32Bus = 0xf0000000ull;
constexpr uint64_t kMem32Size = 0x08000000ull;
constexpr uint64_t kMem32Cpu = 0xa38000000ull;
constexpr uint64_t kMem64Cpu = 0xa00000000ull;
constexpr uint64_t kMem64Size = 0x30000000ull;

// ---- Broadcom AXI/DMP core IDs & wrapper registers (brcmfmac/chip.c) ----
constexpr uint16_t kCoreChipCommon = 0x800;
constexpr uint16_t kCore80211 = 0x812;
constexpr uint16_t kCorePmu = 0x827;
constexpr uint16_t kCorePcie2 = 0x83c;
constexpr uint16_t kCoreArmCr4 = 0x83e;
constexpr uint16_t kCoreGci = 0x840;
constexpr uint16_t kCoreArmCa7 = 0x847;
constexpr uint16_t kCoreSysMem = 0x849;

constexpr uint32_t kBcmaIoctl = 0x408;
constexpr uint32_t kBcmaIoctlClk = 0x0001;
constexpr uint32_t kBcmaIoctlFgc = 0x0002;
constexpr uint32_t kBcmaResetCtl = 0x800;
constexpr uint32_t kBcmaResetStatus = 0x804;
constexpr uint32_t kBcmaResetBit = 0x0001;
constexpr uint32_t kArmCr4CpuHalt = 0x0020;
constexpr uint32_t kD11PhyClkEn = 0x0004;

constexpr uint32_t kArmCr4CoreCtl = 0x00;
constexpr uint32_t kArmCr4Cap = 0x04;
constexpr uint32_t kArmCr4Status = 0x08;
constexpr uint32_t kArmCr4CycleCnt = 0x28;
constexpr uint32_t kArmCr4BankIdx = 0x40;
constexpr uint32_t kArmCr4BankInfo = 0x44;
constexpr uint32_t kArmCr4MpuCtl = 0x90;
constexpr uint32_t kArmCr4ClkCtlSt = 0x1e0;
constexpr uint32_t kArmCr4CapMpuMask = 1u << 25;

// ---- PCIe2 core registers & shared RAM offsets (brcmfmac/pcie.c + bcmpcie.h) ----
struct PcieRegInfo {
  uint32_t intmask, mailboxint, mailboxmask, h2dMb0, h2dMb1, intD2hDb, intFn0;
};
constexpr PcieRegInfo kRegInfoDefault = {0x24, 0x48, 0x4c, 0x140, 0x144, 0x00ff0000u, 0x0300u};
constexpr PcieRegInfo kRegInfo64 = {0xc14, 0xc30, 0xc34, 0xa20, 0xa24, 0x0000ffffu, 0u};

constexpr uint32_t kPcie2ConfigAddr = 0x120;
constexpr uint32_t kPcie2ConfigData = 0x124;

constexpr uint32_t kSharedVerMask = 0x000000ffu;
constexpr uint32_t kSharedDmaIndex = 0x00010000u;
constexpr uint32_t kSharedDma2BIdx = 0x00100000u;
constexpr uint32_t kSharedHostRdyDb1 = 0x10000000u;

constexpr uint32_t kHostCapEnableHostRdy = 0x00000400u;
constexpr uint32_t kHostCapNoOobDw = 0x00001000u;
constexpr uint32_t kHostCapUrFwNoTrap = 0x00800000u;

constexpr uint32_t kD2hDevDsEnterReq = 0x00000002u;
constexpr uint32_t kD2hDevFwHalt = 0x10000000u;
constexpr uint32_t kH2dHostDsAck = 0x00000002u;

// ---- MsgBuf message types & packed wire structures (brcmfmac/msgbuf.c + msgbuf.h) ----
enum : uint8_t {
  kMsgGenStatus = 0x01,
  kMsgRingStatus = 0x02,
  kMsgFlowRingCreate = 0x03,
  kMsgFlowRingCreateCmplt = 0x04,
  kMsgFlowRingDelete = 0x05,
  kMsgFlowRingDeleteCmplt = 0x06,
  kMsgFlowRingFlushCmplt = 0x08,
  kMsgIoctlPtrReq = 0x09,
  kMsgIoctlPtrReqAck = 0x0a,
  kMsgIoctlRespBufPost = 0x0b,
  kMsgIoctlCmplt = 0x0c,
  kMsgEventBufPost = 0x0d,
  kMsgWlEvent = 0x0e,
  kMsgTxPost = 0x0f,
  kMsgTxStatus = 0x10,
  kMsgRxBufPost = 0x11,
  kMsgRxCmplt = 0x12,
};

struct __attribute__((packed)) MsgBufAddr {
  uint32_t low;
  uint32_t high;
};

struct __attribute__((packed)) MsgCommonHdr {
  uint8_t msgtype;
  uint8_t ifidx;
  uint8_t flags;
  uint8_t rsvd0;
  uint32_t request_id;
};

struct __attribute__((packed)) MsgComplHdr {
  uint16_t status;
  uint16_t flow_ring_id;
};

struct __attribute__((packed)) MsgIoctlReq {
  MsgCommonHdr msg;
  uint32_t cmd;
  uint16_t trans_id;
  uint16_t input_buf_len;
  uint16_t output_buf_len;
  uint16_t rsvd0[3];
  MsgBufAddr req_buf_addr;
  uint32_t rsvd1[2];
};

struct __attribute__((packed)) MsgRxCtrlBufPost {
  MsgCommonHdr msg;
  uint16_t host_buf_len;
  uint16_t rsvd0[3];
  MsgBufAddr host_buf_addr;
  uint32_t rsvd1[4];
};

struct __attribute__((packed)) MsgRxDataBufPost {
  MsgCommonHdr msg;
  uint16_t metadata_buf_len;
  uint16_t data_buf_len;
  uint32_t rsvd0;
  MsgBufAddr metadata_buf_addr;
  MsgBufAddr data_buf_addr;
};

struct __attribute__((packed)) MsgIoctlResp {
  MsgCommonHdr msg;
  MsgComplHdr compl_hdr;
  uint16_t resp_len;
  uint16_t trans_id;
  uint32_t cmd;
  uint32_t rsvd0;
};

struct __attribute__((packed)) MsgRxEvent {
  MsgCommonHdr msg;
  MsgComplHdr compl_hdr;
  uint16_t event_data_len;
  uint16_t seqnum;
  uint16_t rsvd0[4];
};

struct __attribute__((packed)) MsgTxStatus {
  MsgCommonHdr msg;
  MsgComplHdr compl_hdr;
  uint16_t metadata_len;
  uint16_t tx_status;
};

struct __attribute__((packed)) MsgRxComplete {
  MsgCommonHdr msg;
  MsgComplHdr compl_hdr;
  uint16_t metadata_len;
  uint16_t data_len;
  uint16_t data_offset;
  uint16_t flags;
  uint32_t rx_status_0;
  uint32_t rx_status_1;
  uint32_t rsvd0;
};

struct __attribute__((packed)) MsgTxPost {
  MsgCommonHdr msg;
  uint8_t txhdr[14];
  uint8_t flags;
  uint8_t seg_cnt;
  MsgBufAddr metadata_buf_addr;
  MsgBufAddr data_buf_addr;
  uint16_t metadata_buf_len;
  uint16_t data_len;
  uint32_t rsvd0;
};

struct __attribute__((packed)) MsgFlowRingCreate {
  MsgCommonHdr msg;
  uint8_t da[6];
  uint8_t sa[6];
  uint8_t tid;
  uint8_t if_flags;
  uint16_t flow_ring_id;
  uint8_t tc;
  uint8_t priority;
  uint16_t int_vector;
  uint16_t max_items;
  uint16_t len_item;
  MsgBufAddr flow_ring_addr;
};

struct __attribute__((packed)) MsgFlowRingDelete {
  MsgCommonHdr msg;
  uint16_t flow_ring_id;
  uint16_t reason;
  uint32_t rsvd0[7];
};

struct __attribute__((packed)) MsgFlowRingResp {
  MsgCommonHdr msg;
  MsgComplHdr compl_hdr;
  uint32_t rsvd0[3];
};

struct __attribute__((packed)) DhiRingInfo {
  uint32_t ringmem;
  uint32_t h2d_w_idx_ptr;
  uint32_t h2d_r_idx_ptr;
  uint32_t d2h_w_idx_ptr;
  uint32_t d2h_r_idx_ptr;
  MsgBufAddr h2d_w_idx_hostaddr;
  MsgBufAddr h2d_r_idx_hostaddr;
  MsgBufAddr d2h_w_idx_hostaddr;
  MsgBufAddr d2h_r_idx_hostaddr;
  uint16_t max_flowrings;
  uint16_t max_submissionrings;
  uint16_t max_completionrings;
};

static_assert(sizeof(MsgCommonHdr) == 8, "MsgCommonHdr");
static_assert(sizeof(MsgIoctlReq) == 40, "MsgIoctlReq");
static_assert(sizeof(MsgRxCtrlBufPost) == 40, "MsgRxCtrlBufPost");
static_assert(sizeof(MsgRxDataBufPost) == 32, "MsgRxDataBufPost");
static_assert(sizeof(MsgIoctlResp) == 24, "MsgIoctlResp");
static_assert(sizeof(MsgRxEvent) == 24, "MsgRxEvent");
static_assert(sizeof(MsgTxStatus) == 16, "MsgTxStatus");
static_assert(sizeof(MsgRxComplete) == 32, "MsgRxComplete");
static_assert(sizeof(MsgTxPost) == 48, "MsgTxPost");
static_assert(sizeof(MsgFlowRingCreate) == 40, "MsgFlowRingCreate");
static_assert(sizeof(MsgFlowRingDelete) == 40, "MsgFlowRingDelete");
static_assert(sizeof(MsgFlowRingResp) == 24, "MsgFlowRingResp");
static_assert(sizeof(DhiRingInfo) == 58, "DhiRingInfo");

// ---- Little/Big endian helpers ----
inline uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (uint16_t(p[1]) << 8)); }
inline uint32_t le32(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint16_t be16(const uint8_t *p) { return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]); }
inline uint32_t be32(const uint8_t *p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline void put16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
inline void put32(uint8_t *p, uint32_t v) {
  p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = v >> 24;
}

uint64_t nowUs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}
uint64_t nowMs() { return nowUs() / 1000; }

void delayUs(uint32_t us) {
  if (us >= 1000) { IOSleep((us + 999) / 1000); return; }
  const uint64_t until = nowUs() + us;
  while (nowUs() < until) {}
}

// RK3588 PCIe DMA is non-coherent; clean+invalidate (dc civac) keeps host & dongle views consistent.
void dmaFlush(const void *virt, size_t bytes) {
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
  const uintptr_t end = reinterpret_cast<uintptr_t>(virt) + bytes;
  __asm__ volatile("dsb sy" ::: "memory");
  for (uintptr_t addr = reinterpret_cast<uintptr_t>(virt) & ~(line - 1); addr < end; addr += line)
    __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

volatile uint32_t *mapRegs(uint64_t physical, size_t bytes, const char *what) {
  vm_offset_t virt = ml_io_map(static_cast<vm_offset_t>(physical), bytes);
  if (!virt) printf("fydetab-wifi: cannot map %s at %#llx (%zu B)\n", what, (unsigned long long)physical, bytes);
  return reinterpret_cast<volatile uint32_t *>(virt);
}

inline uint32_t rd32(volatile uint32_t *base, uint32_t offset) { return base[offset / 4]; }
inline void wr32(volatile uint32_t *base, uint32_t offset, uint32_t value) {
  base[offset / 4] = value;
  __asm__ volatile("dsb sy" ::: "memory");
}

bool barToCpu(uint64_t bus, uint64_t bytes, uint64_t *cpu) {
  if (!bus || !bytes || bus + bytes < bus) return false;
  if (bus >= kMem32Bus && bus + bytes <= kMem32Bus + kMem32Size) {
    *cpu = bus - kMem32Bus + kMem32Cpu;
    return true;
  }
  if (bus >= kMem64Cpu && bus + bytes <= kMem64Cpu + kMem64Size) {
    *cpu = bus;
    return true;
  }
  return false;
}

// ---- Hardware state ----
volatile uint32_t *gApb, *gDbi, *gCfg, *gBar0;
volatile uint8_t *gBar2;
uint64_t gBar2Size;
uint32_t gCurBar0Win = 0xffffffffu;

struct Core {
  uint16_t id;
  uint8_t rev;
  uint32_t base;
  uint32_t wrap[3];
  uint8_t wrapCount;
};
Core gCores[24];
unsigned gCoreCount;
uint16_t gChipId;
uint8_t gChipRev;
uint32_t gRamBase, gRamSize;
const PcieRegInfo *gReg = &kRegInfoDefault;
Core *gCoreCc, *gCorePcie2, *gCoreArm;

// ---- Device-nGnRnE safe TCM (BAR2) accessors ----
uint8_t tcmRead8(uint32_t off) { return gBar2[off]; }
uint16_t tcmRead16(uint32_t off) {
  return *reinterpret_cast<volatile uint16_t *>(gBar2 + off);
}
uint32_t tcmRead32(uint32_t off) {
  return *reinterpret_cast<volatile uint32_t *>(gBar2 + off);
}
void tcmWrite16(uint32_t off, uint16_t v) {
  *reinterpret_cast<volatile uint16_t *>(gBar2 + off) = v;
  __asm__ volatile("dsb sy" ::: "memory");
}
void tcmWrite32(uint32_t off, uint32_t v) {
  *reinterpret_cast<volatile uint32_t *>(gBar2 + off) = v;
  __asm__ volatile("dsb sy" ::: "memory");
}
void tcmWriteBytes(uint32_t off, const void *src, uint32_t len) {
  const uint8_t *s = static_cast<const uint8_t *>(src);
  while (len && (off & 3u)) {
    gBar2[off++] = *s++;
    len--;
  }
  while (len >= 4u) {
    uint32_t w;
    memcpy(&w, s, 4);
    *reinterpret_cast<volatile uint32_t *>(gBar2 + off) = w;
    off += 4;
    s += 4;
    len -= 4;
  }
  while (len) {
    gBar2[off++] = *s++;
    len--;
  }
  __asm__ volatile("dsb sy" ::: "memory");
}
void tcmReadBytes(uint32_t off, void *dst, uint32_t len) {
  uint8_t *d = static_cast<uint8_t *>(dst);
  while (len && (off & 3u)) {
    *d++ = gBar2[off++];
    len--;
  }
  while (len >= 4u) {
    const uint32_t w = *reinterpret_cast<volatile uint32_t *>(gBar2 + off);
    memcpy(d, &w, 4);
    off += 4;
    d += 4;
    len -= 4;
  }
  while (len) {
    *d++ = gBar2[off++];
    len--;
  }
}

// ---- Backplane BAR0 window access ----
uint32_t bpPrep(uint32_t addr) {
  const uint32_t win = addr & ~0xfffu;
  if (win != gCurBar0Win) {
    wr32(gCfg, kBar0Window, win);
    if (rd32(gCfg, kBar0Window) != win) {
      wr32(gCfg, kBar0Window, win);
      (void)rd32(gCfg, kBar0Window);
    }
    gCurBar0Win = win;
  }
  return addr & 0xfffu;
}
uint32_t bpRead32(uint32_t addr) { return rd32(gBar0, bpPrep(addr)); }
void bpWrite32(uint32_t addr, uint32_t v) { wr32(gBar0, bpPrep(addr), v); }

void selectCore(const Core *c) {
  if (!c) return;
  (void)bpPrep(c->base);
}

// ---- AXI/DMP EROM scan (brcmfmac/chip.c) ----
uint32_t dmpGetDesc(uint32_t *erom, uint8_t *type) {
  const uint32_t val = bpRead32(*erom);
  *erom += 4;
  if (type) {
    uint8_t t = static_cast<uint8_t>(val & 0x0fu);
    if ((t & ~0x08u) == 0x05u) t = 0x05u;
    *type = t;
  }
  return val;
}

bool dmpGetRegAddr(uint32_t *erom, uint8_t nmw, uint32_t *regbase, uint32_t wraps[3], uint8_t *wrapCount) {
  *regbase = 0;
  wraps[0] = wraps[1] = wraps[2] = 0;
  *wrapCount = 0;
  const uint8_t wraptype = nmw > 0 ? 3u : 2u;  // MWRAP if master wrappers exist, else SWRAP
  uint8_t desc = 0;
  for (unsigned guard = 0; guard < 64; ++guard) {
    const uint32_t val = dmpGetDesc(erom, &desc);
    if (desc == 0x0fu || desc == 0x01u) {
      *erom -= 4;
      break;
    }
    if (desc != 0x05u) continue;
    if (val & 0x08u) (void)dmpGetDesc(erom, nullptr);
    const uint8_t sztype = static_cast<uint8_t>((val >> 4) & 3u);
    if (sztype == 3u) {
      const uint32_t szdesc = dmpGetDesc(erom, nullptr);
      if (szdesc & 0x08u) (void)dmpGetDesc(erom, nullptr);
    }
    if (sztype != 0u && sztype != 1u) continue;  // 4K or 8K
    const uint8_t stype = static_cast<uint8_t>((val >> 6) & 3u);
    const uint32_t addr = val & 0xfffff000u;
    if (*regbase == 0 && stype == 0u) *regbase = addr;
    if (stype == wraptype && *wrapCount < 3) wraps[(*wrapCount)++] = addr;
  }
  return *regbase != 0;
}

bool scanErom() {
  gCoreCount = 0;
  uint32_t erom = bpRead32(kChipCommon + 0xfc);
  uint8_t desc = 0;
  for (unsigned guard = 0; guard < 512 && desc != 0x0fu; ++guard) {
    uint32_t val = dmpGetDesc(&erom, &desc);
    if (!(val & 1u) || desc == 0u) continue;
    if (desc != 0x01u) continue;
    const uint16_t id = static_cast<uint16_t>((val >> 8) & 0xfffu);
    val = dmpGetDesc(&erom, &desc);
    if ((val & 0x0fu) != 0x01u) return false;
    const uint8_t nmw = static_cast<uint8_t>((val >> 14) & 0x1fu);
    const uint8_t nsw = static_cast<uint8_t>((val >> 19) & 0x1fu);
    const uint8_t rev = static_cast<uint8_t>((val >> 24) & 0xffu);
    if (nmw + nsw == 0 && id != kCorePmu && id != kCoreGci) continue;
    uint32_t base = 0, wraps[3] = {};
    uint8_t wc = 0;
    if (!dmpGetRegAddr(&erom, nmw, &base, wraps, &wc)) continue;
    if (gCoreCount < sizeof(gCores) / sizeof(gCores[0])) {
      Core &c = gCores[gCoreCount++];
      c.id = id;
      c.rev = rev;
      c.base = base;
      c.wrap[0] = wraps[0];
      c.wrap[1] = wraps[1];
      c.wrap[2] = wraps[2];
      c.wrapCount = wc;
    }
  }
  return gCoreCount > 0;
}

Core *findCore(uint16_t id, unsigned index = 0) {
  for (unsigned i = 0; i < gCoreCount; ++i) {
    if (gCores[i].id == id) {
      if (index == 0) return &gCores[i];
      --index;
    }
  }
  return nullptr;
}

void waitResetStatusClear(uint32_t wrap, uint32_t maxUs = 300) {
  for (uint32_t i = 0; i < maxUs; ++i) {
    if (bpRead32(wrap + kBcmaResetStatus) == 0) return;
    delayUs(1);
  }
}

void aiWrapDisable(uint32_t wrap, uint32_t bits) {
  if (!wrap) return;
  if ((bpRead32(wrap + kBcmaResetCtl) & kBcmaResetBit) == 0) {
    waitResetStatusClear(wrap, 10000);
    bpWrite32(wrap + kBcmaResetCtl, kBcmaResetBit);
    (void)bpRead32(wrap + kBcmaResetCtl);
    delayUs(1);
  }
  bpWrite32(wrap + kBcmaIoctl, bits);
  (void)bpRead32(wrap + kBcmaIoctl);
  delayUs(10);
}

void aiWrapReset(uint32_t wrap, uint32_t bits, uint32_t resetbits) {
  if (!wrap) return;
  waitResetStatusClear(wrap, 300);
  bpWrite32(wrap + kBcmaResetCtl, kBcmaResetBit);
  delayUs(10);
  waitResetStatusClear(wrap, 300);
  bpWrite32(wrap + kBcmaIoctl, bits | resetbits | kBcmaIoctlFgc | kBcmaIoctlClk);
  (void)bpRead32(wrap + kBcmaIoctl);
  waitResetStatusClear(wrap, 300);
  for (unsigned i = 0; i < 50; ++i) {
    if (bpRead32(wrap + kBcmaResetCtl) == 0) break;
    waitResetStatusClear(wrap, 300);
    bpWrite32(wrap + kBcmaResetCtl, 0);
    waitResetStatusClear(wrap, 300);
    delayUs(10);
  }
  bpWrite32(wrap + kBcmaIoctl, bits | kBcmaIoctlClk);
  (void)bpRead32(wrap + kBcmaIoctl);
  delayUs(1);
}

void aiCoreDisable(const Core *c, uint32_t bits) {
  if (!c) return;
  for (int i = static_cast<int>(c->wrapCount) - 1; i >= 0; --i) aiWrapDisable(c->wrap[i], bits);
}

void aiCoreReset(const Core *c, uint32_t bits, uint32_t resetbits) {
  if (!c) return;
  for (int i = static_cast<int>(c->wrapCount) - 1; i >= 0; --i) aiWrapReset(c->wrap[i], bits, resetbits);
}

void chipSetPassive() {
  if (gCoreArm) {
    aiCoreReset(gCoreArm, kArmCr4CpuHalt, kArmCr4CpuHalt);
  }
  for (unsigned i = 0;; ++i) {
    Core *d11 = findCore(kCore80211, i);
    if (!d11) break;
    aiCoreDisable(d11, kD11PhyClkEn);
  }
}

uint32_t computeCr4RamSize(const Core *cr4) {
  const uint32_t cap = bpRead32(cr4->base + kArmCr4Cap);
  const uint32_t nab = cap & 0x0fu;
  const uint32_t nbb = (cap >> 4) & 0x0fu;
  const uint32_t totb = nab + nbb;
  uint32_t total = 0;
  for (uint32_t idx = 0; idx < totb; ++idx) {
    bpWrite32(cr4->base + kArmCr4BankIdx, idx);
    const uint32_t info = bpRead32(cr4->base + kArmCr4BankInfo);
    uint32_t mult = 8192u;
    if (info & 0x200u) mult >>= 3;
    total += ((info & 0x7fu) + 1u) * mult;
  }
  return total;
}

uint32_t computeSysMemSize(const Core *sm) {
  const uint32_t ci = bpRead32(sm->base + 0x00);
  const uint32_t nb = (ci & 0xf0u) >> 4;
  uint32_t total = 0;
  for (uint32_t idx = 0; idx < nb; ++idx) {
    bpWrite32(sm->base + 0x10, idx);
    const uint32_t bi = bpRead32(sm->base + 0x40);
    total += ((bi & 0x7fu) + 1u) * 8192u;
  }
  return total;
}

uint32_t chipRamBase(uint16_t chip, uint8_t rev) {
  switch (chip) {
    case 0xaae8:  // BCM43752
    case 0xaae7:  // BCM43751
    case 0x4362:
    case 0x4377:
      return 0x170000u;
    case 0x4359:
    case 0x4355:
      return rev < 9 ? 0x180000u : 0x160000u;
    case 0x4364:
    case 0x4373:
      return 0x160000u;
    default:
      return 0x170000u;
  }
}

// ---- Firmware shared info & dongle console ----
struct SharedInfo {
  uint32_t tcmAddr;
  uint32_t flags, flags2;
  uint8_t version;
  uint16_t maxRxBufPost;
  uint32_t rxDataOffset;
  uint32_t h2dMbDataAddr, d2hMbDataAddr;
  uint32_t ringInfoAddr;
  uint32_t consBase, consBuf, consSize, consReadIdx;
  uint8_t dmaIdxSz;  // 0 = TCM indices, 2 = 16-bit host DMA indices, 4 = 32-bit host DMA indices
  uint16_t maxFlowRings, maxSubRings, maxCplRings;
} gSh;

void dumpFwConsole(const char *tag) {
  if (!gSh.consBase || !gSh.consBuf || !gSh.consSize || gSh.consSize > 65536u) return;
  const uint32_t widx = tcmRead32(gSh.consBase + 16);
  if (widx >= gSh.consSize || widx == gSh.consReadIdx) return;
  char line[140];
  unsigned pos = 0, lines = 0;
  uint32_t guard = 0;
  while (gSh.consReadIdx != widx && guard++ < gSh.consSize) {
    const char ch = static_cast<char>(tcmRead8(gSh.consBuf + gSh.consReadIdx));
    gSh.consReadIdx = (gSh.consReadIdx + 1u) % gSh.consSize;
    if (ch == '\r' || ch == 0) continue;
    if (ch == '\n' || pos >= sizeof(line) - 2) {
      if (ch != '\n') line[pos++] = ch;
      line[pos] = 0;
      if (pos > 0 && lines++ < 48) printf("fydetab-wifi: fw[%s]: %s\n", tag, line);
      pos = 0;
    } else {
      line[pos++] = ch;
    }
  }
  if (pos > 0 && lines < 48) {
    line[pos] = 0;
    printf("fydetab-wifi: fw[%s]: %s\n", tag, line);
  }
}

// ---- Single contiguous DMA pool (cache-line isolated) ----
constexpr size_t kDmaPoolBytes = 1024u * 1024u;  // 1 MiB contiguous < 2^40
IOBufferMemoryDescriptor *gDmaMem;
uint8_t *gDmaVirt;
uint64_t gDmaPhys;
size_t gDmaUsed;

bool allocDmaPool() {
  gDmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous,
      kDmaPoolBytes, 0x000000fffffff000ull);
  if (!gDmaMem) { printf("fydetab-wifi: dma pool alloc failed\n"); return false; }
  if (gDmaMem->prepare() != kIOReturnSuccess) {
    printf("fydetab-wifi: dma pool prepare failed\n");
    gDmaMem->release();
    gDmaMem = nullptr;
    return false;
  }
  IOByteCount len = 0;
  gDmaPhys = gDmaMem->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
  gDmaVirt = static_cast<uint8_t *>(gDmaMem->getBytesNoCopy());
  if (!gDmaVirt || !gDmaPhys || len < kDmaPoolBytes || gDmaPhys + kDmaPoolBytes > (1ull << 40) || (gDmaPhys & 0xfffu)) {
    printf("fydetab-wifi: dma pool unusable (phys=%#llx len=%llu)\n", (unsigned long long)gDmaPhys, (unsigned long long)len);
    (void)gDmaMem->complete();
    gDmaMem->release();
    gDmaMem = nullptr;
    return false;
  }
  memset(gDmaVirt, 0, kDmaPoolBytes);
  dmaFlush(gDmaVirt, kDmaPoolBytes);
  gDmaUsed = 0;
  return true;
}

uint8_t *dmaCarve(size_t bytes, uint64_t *physOut, size_t align = 64) {
  const size_t off = (gDmaUsed + align - 1) & ~(align - 1);
  if (off + bytes > kDmaPoolBytes) return nullptr;
  gDmaUsed = off + bytes;
  if (physOut) *physOut = gDmaPhys + off;
  return gDmaVirt + off;
}

// ---- MsgBuf rings & buffer pools ----
constexpr unsigned kRingCtrlSubDepth = 64;
constexpr unsigned kRingRxPostDepth = 256;
constexpr unsigned kRingCtrlCplDepth = 64;
constexpr unsigned kRingTxCplDepth = 256;
constexpr unsigned kRingRxCplDepth = 256;
constexpr unsigned kFlowRingDepth = 128;

constexpr unsigned kNumIoctlRespBufs = 8;
constexpr unsigned kNumEventBufs = 16;
constexpr unsigned kNumRxDataBufs = 192;
constexpr unsigned kNumTxDataBufs = 128;

constexpr unsigned kIoctlBufSize = 8192;
constexpr unsigned kEventBufSize = 2048;
constexpr unsigned kPktBufSize = 2048;

// Pktid layout for RX pools (1-based, never 0):
//   [1 .. 8]      : IOCTL response buffers
//   [9 .. 24]     : Event buffers
//   [25 .. 216]   : RX data buffers
constexpr uint32_t kPktIdIoctlBase = 1;
constexpr uint32_t kPktIdEventBase = kPktIdIoctlBase + kNumIoctlRespBufs;
constexpr uint32_t kPktIdRxBase = kPktIdEventBase + kNumEventBufs;

struct MsgRing {
  uint8_t *buf;
  uint64_t phys;
  uint16_t depth;
  uint16_t itemLen;
  uint16_t rPtr;
  uint16_t wPtr;
  // Index storage: either host DMA pointers (when gSh.dmaIdxSz != 0) or TCM offsets (when == 0)
  uint8_t *hostWPtr;
  uint8_t *hostRPtr;
  uint32_t tcmWOff;
  uint32_t tcmROff;
};

MsgRing gRings[5];     // 0=H2D ctrl, 1=H2D rxpost, 2=D2H ctrl, 3=D2H txcpl, 4=D2H rxcpl
MsgRing gTxFlowRing;   // H2D flowring 0 (ring_id = 2)

uint8_t *gScratchVirt, *gRingUpdVirt;
uint64_t gScratchPhys, gRingUpdPhys;
uint8_t *gIdxH2dW, *gIdxH2dR, *gIdxD2hW, *gIdxD2hR;
uint64_t gIdxH2dWPhys, gIdxH2dRPhys, gIdxD2hWPhys, gIdxD2hRPhys;

uint8_t *gIoctlReqVirt;
uint64_t gIoctlReqPhys;
uint8_t *gIoctlRespVirt[kNumIoctlRespBufs];
uint64_t gIoctlRespPhys[kNumIoctlRespBufs];
uint8_t *gEventVirt[kNumEventBufs];
uint64_t gEventPhys[kNumEventBufs];
uint8_t *gRxVirt[kNumRxDataBufs];
uint64_t gRxPhys[kNumRxDataBufs];
uint8_t *gTxVirt[kNumTxDataBufs];
uint64_t gTxPhys[kNumTxDataBufs];
bool gTxInUse[kNumTxDataBufs];
unsigned gTxFreeCursor;

uint16_t readRingIdx(const uint8_t *hostPtr, uint32_t tcmOff) {
  if (gSh.dmaIdxSz != 0) {
    dmaFlush(hostPtr, gSh.dmaIdxSz);
    if (gSh.dmaIdxSz == 2) return le16(hostPtr);
    return static_cast<uint16_t>(le32(hostPtr));
  }
  return tcmRead16(tcmOff);
}

void writeRingIdx(uint8_t *hostPtr, uint32_t tcmOff, uint16_t val) {
  if (gSh.dmaIdxSz != 0) {
    if (gSh.dmaIdxSz == 2) put16(hostPtr, val);
    else put32(hostPtr, val);
    dmaFlush(hostPtr, gSh.dmaIdxSz);
  } else {
    tcmWrite16(tcmOff, val);
  }
}

void ringDoorbell() {
  wr32(gBar0, gReg->h2dMb0, 1u);
}

uint16_t ringAvailWrite(MsgRing &r) {
  uint16_t avail = (r.rPtr <= r.wPtr) ? static_cast<uint16_t>(r.depth - r.wPtr + r.rPtr) : static_cast<uint16_t>(r.rPtr - r.wPtr);
  if (avail <= 1) {
    r.rPtr = readRingIdx(r.hostRPtr, r.tcmROff);
    avail = (r.rPtr <= r.wPtr) ? static_cast<uint16_t>(r.depth - r.wPtr + r.rPtr) : static_cast<uint16_t>(r.rPtr - r.wPtr);
  }
  return avail > 1 ? static_cast<uint16_t>(avail - 1) : 0;
}

uint8_t *ringReserveWrite(MsgRing &r) {
  if (!ringAvailWrite(r)) return nullptr;
  uint8_t *slot = r.buf + static_cast<size_t>(r.wPtr) * r.itemLen;
  r.wPtr = static_cast<uint16_t>((r.wPtr + 1u) % r.depth);
  return slot;
}

void ringCommitWrite(MsgRing &r, const void *slot, unsigned count = 1) {
  dmaFlush(slot, static_cast<size_t>(r.itemLen) * count);
  writeRingIdx(r.hostWPtr, r.tcmWOff, r.wPtr);
  ringDoorbell();
}

void sendMbData(uint32_t data) {
  if (!gSh.h2dMbDataAddr) return;
  for (unsigned i = 0; i < 100; ++i) {
    if (tcmRead32(gSh.h2dMbDataAddr) == 0) break;
    IOSleep(10);
  }
  tcmWrite32(gSh.h2dMbDataAddr, data);
  wr32(gCfg, kPciRegSbMbx, 1u);
  if (gCorePcie2 && gCorePcie2->rev <= 13) wr32(gCfg, kPciRegSbMbx, 1u);
}

void handleMbData() {
  if (!gSh.d2hMbDataAddr) return;
  const uint32_t v = tcmRead32(gSh.d2hMbDataAddr);
  if (!v) return;
  tcmWrite32(gSh.d2hMbDataAddr, 0);
  if (v & kD2hDevDsEnterReq) sendMbData(kH2dHostDsAck);
  if (v & kD2hDevFwHalt) {
    printf("fydetab-wifi: FW HALT mailbox (%#x)\n", v);
    dumpFwConsole("halt");
  }
}

bool postIoctlRespBuf(unsigned idx) {
  uint8_t *slot = ringReserveWrite(gRings[0]);
  if (!slot) return false;
  memset(slot, 0, gRings[0].itemLen);
  dmaFlush(gIoctlRespVirt[idx], kIoctlBufSize);
  auto *p = reinterpret_cast<MsgRxCtrlBufPost *>(slot);
  p->msg.msgtype = kMsgIoctlRespBufPost;
  p->msg.request_id = kPktIdIoctlBase + idx;
  p->host_buf_len = static_cast<uint16_t>(kIoctlBufSize);
  p->host_buf_addr.low = static_cast<uint32_t>(gIoctlRespPhys[idx] & 0xffffffffu);
  p->host_buf_addr.high = static_cast<uint32_t>(gIoctlRespPhys[idx] >> 32);
  ringCommitWrite(gRings[0], slot);
  return true;
}

bool postEventBuf(unsigned idx) {
  uint8_t *slot = ringReserveWrite(gRings[0]);
  if (!slot) return false;
  memset(slot, 0, gRings[0].itemLen);
  dmaFlush(gEventVirt[idx], kEventBufSize);
  auto *p = reinterpret_cast<MsgRxCtrlBufPost *>(slot);
  p->msg.msgtype = kMsgEventBufPost;
  p->msg.request_id = kPktIdEventBase + idx;
  p->host_buf_len = static_cast<uint16_t>(kEventBufSize);
  p->host_buf_addr.low = static_cast<uint32_t>(gEventPhys[idx] & 0xffffffffu);
  p->host_buf_addr.high = static_cast<uint32_t>(gEventPhys[idx] >> 32);
  ringCommitWrite(gRings[0], slot);
  return true;
}

bool postRxDataBuf(unsigned idx, bool ringBellNow = true) {
  uint8_t *slot = ringReserveWrite(gRings[1]);
  if (!slot) return false;
  memset(slot, 0, gRings[1].itemLen);
  dmaFlush(gRxVirt[idx], kPktBufSize);
  auto *p = reinterpret_cast<MsgRxDataBufPost *>(slot);
  p->msg.msgtype = kMsgRxBufPost;
  p->msg.request_id = kPktIdRxBase + idx;
  p->data_buf_len = static_cast<uint16_t>(kPktBufSize);
  p->data_buf_addr.low = static_cast<uint32_t>(gRxPhys[idx] & 0xffffffffu);
  p->data_buf_addr.high = static_cast<uint32_t>(gRxPhys[idx] >> 32);
  dmaFlush(slot, gRings[1].itemLen);
  if (ringBellNow) {
    writeRingIdx(gRings[1].hostWPtr, gRings[1].tcmWOff, gRings[1].wPtr);
    ringDoorbell();
  }
  return true;
}

// ---- Forward declarations for WLC / station handlers ----
void handleEvent(const uint8_t *eth, unsigned length);
void onData(const uint8_t *eth, unsigned length);

// ---- MsgBuf control & flowring state ----
uint16_t gTransId;
bool gIoctlDone;
int16_t gIoctlStatus;
uint16_t gIoctlRespLen;
uint32_t gIoctlRespPktId;
uint16_t gIoctlRespTransId;

enum FlowState { kFlowClosed = 0, kFlowCreating = 1, kFlowOpen = 2 };
FlowState gFlowState = kFlowClosed;
uint64_t gFlowReqMs;

uint32_t gStatEvents, gStatRxData, gStatTxPost, gStatTxCmplt, gStatIoctls, gStatRingErr;

void processMsg(const uint8_t *buf) {
  const auto *hdr = reinterpret_cast<const MsgCommonHdr *>(buf);
  switch (hdr->msgtype) {
    case kMsgIoctlPtrReqAck:
      break;
    case kMsgIoctlCmplt: {
      const auto *resp = reinterpret_cast<const MsgIoctlResp *>(buf);
      gIoctlStatus = static_cast<int16_t>(resp->compl_hdr.status);
      gIoctlRespLen = resp->resp_len;
      gIoctlRespPktId = resp->msg.request_id;
      gIoctlRespTransId = resp->trans_id;
      gIoctlDone = true;
      break;
    }
    case kMsgWlEvent: {
      const auto *ev = reinterpret_cast<const MsgRxEvent *>(buf);
      const uint32_t pid = ev->msg.request_id;
      const uint16_t len = ev->event_data_len;
      if (pid >= kPktIdEventBase && pid < kPktIdEventBase + kNumEventBufs) {
        const unsigned idx = pid - kPktIdEventBase;
        dmaFlush(gEventVirt[idx], kEventBufSize);
        const uint32_t off = gSh.rxDataOffset;
        if (off < kEventBufSize && len > 0) {
          const unsigned avail = len <= (kEventBufSize - off) ? len : (kEventBufSize - off);
          gStatEvents++;
          handleEvent(gEventVirt[idx] + off, avail);
        }
        (void)postEventBuf(idx);
      }
      break;
    }
    case kMsgRxCmplt: {
      const auto *rx = reinterpret_cast<const MsgRxComplete *>(buf);
      const uint32_t pid = rx->msg.request_id;
      if (pid >= kPktIdRxBase && pid < kPktIdRxBase + kNumRxDataBufs) {
        const unsigned idx = pid - kPktIdRxBase;
        dmaFlush(gRxVirt[idx], kPktBufSize);
        const uint16_t off = rx->data_offset ? rx->data_offset : static_cast<uint16_t>(gSh.rxDataOffset);
        const uint16_t len = rx->data_len;
        if ((rx->flags & 0x07u) != 0x02u && off < kPktBufSize && len >= 14 && off + len <= kPktBufSize) {
          gStatRxData++;
          onData(gRxVirt[idx] + off, len);
        }
        (void)postRxDataBuf(idx, true);
      }
      break;
    }
    case kMsgTxStatus: {
      const auto *tx = reinterpret_cast<const MsgTxStatus *>(buf);
      const uint32_t pid = tx->msg.request_id;
      if (pid >= 1 && pid <= kNumTxDataBufs) {
        gTxInUse[pid - 1] = false;
        gStatTxCmplt++;
      }
      break;
    }
    case kMsgFlowRingCreateCmplt: {
      const auto *fr = reinterpret_cast<const MsgFlowRingResp *>(buf);
      if (fr->compl_hdr.status == 0) {
        gFlowState = kFlowOpen;
        printf("fydetab-wifi: TX flowring %u open\n", fr->compl_hdr.flow_ring_id);
      } else {
        gFlowState = kFlowClosed;
        printf("fydetab-wifi: TX flowring %u create failed (status=%u)\n", fr->compl_hdr.flow_ring_id, fr->compl_hdr.status);
      }
      break;
    }
    case kMsgFlowRingDeleteCmplt:
      gFlowState = kFlowClosed;
      break;
    case kMsgGenStatus:
    case kMsgRingStatus: {
      const auto *st = reinterpret_cast<const MsgFlowRingResp *>(buf);
      if (st->compl_hdr.status != 0 && gStatRingErr++ < 16)
        printf("fydetab-wifi: msgtype %#x ring %u status %d\n", hdr->msgtype, st->compl_hdr.flow_ring_id,
               static_cast<int16_t>(st->compl_hdr.status));
      break;
    }
    default:
      break;
  }
}

bool drainD2hRing(MsgRing &r) {
  bool any = false;
  for (unsigned pass = 0; pass < 2; ++pass) {
    r.wPtr = readRingIdx(r.hostWPtr, r.tcmWOff);
    if (r.wPtr >= r.depth) return any;
    uint16_t count = (r.wPtr >= r.rPtr) ? static_cast<uint16_t>(r.wPtr - r.rPtr) : static_cast<uint16_t>(r.depth - r.rPtr);
    if (!count) break;
    any = true;
    uint8_t *ptr = r.buf + static_cast<size_t>(r.rPtr) * r.itemLen;
    dmaFlush(ptr, static_cast<size_t>(count) * r.itemLen);
    for (uint16_t i = 0; i < count; ++i) {
      processMsg(ptr + static_cast<size_t>(i) * r.itemLen);
    }
    r.rPtr = static_cast<uint16_t>((r.rPtr + count) % r.depth);
    writeRingIdx(r.hostRPtr, r.tcmROff, r.rPtr);
    if (r.rPtr != 0) break;
  }
  return any;
}

bool service() {
  bool any = false;
  const uint32_t mbint = rd32(gBar0, gReg->mailboxint);
  if (mbint && mbint != 0xffffffffu) {
    wr32(gBar0, gReg->mailboxint, mbint);
    if (gReg->intFn0 && (mbint & gReg->intFn0)) handleMbData();
  }
  any |= drainD2hRing(gRings[4]);  // RX complete
  any |= drainD2hRing(gRings[3]);  // TX complete
  any |= drainD2hRing(gRings[2]);  // Control complete
  return any;
}

void idle(unsigned &spins) {
  if (++spins < 16) delayUs(100);
  else IOSleep(2);
}

// ---- MsgBuf IOCTL / IOVAR interface ----
constexpr int kErrTimeout = -1001, kErrSend = -1002, kErrSize = -1003;
constexpr uint32_t kCmdUp = 2, kCmdSetInfra = 20, kCmdGetBssid = 23, kCmdSetSsid = 26, kCmdDisassoc = 52;
constexpr uint32_t kCmdSetScanChannelTime = 185, kCmdSetScanUnassocTime = 187, kCmdSetAp = 118, kCmdGetRssi = 127, kCmdGetBssInfo = 136;
constexpr uint32_t kCmdGetVar = 262, kCmdSetVar = 263, kCmdSetWsecPmk = 268;
uint8_t gVar[2048];

int dcmd(uint32_t cmd, bool set, const uint8_t *in, unsigned inLen, uint8_t *out, unsigned outLen, unsigned timeoutMs = 3000) {
  (void)set;
  unsigned len = inLen > outLen ? inLen : outLen;
  if (len == 0) len = 4;
  if (len > kIoctlBufSize) return kErrSize;

  memset(gIoctlReqVirt, 0, len);
  if (in && inLen) memcpy(gIoctlReqVirt, in, inLen);
  dmaFlush(gIoctlReqVirt, len);

  uint8_t *slot = ringReserveWrite(gRings[0]);
  if (!slot) return kErrSend;
  memset(slot, 0, gRings[0].itemLen);
  const uint16_t tid = ++gTransId;
  auto *req = reinterpret_cast<MsgIoctlReq *>(slot);
  req->msg.msgtype = kMsgIoctlPtrReq;
  req->msg.ifidx = 0;
  req->msg.flags = 0;
  req->msg.request_id = 0xfffeu;
  req->cmd = cmd;
  req->trans_id = tid;
  req->input_buf_len = static_cast<uint16_t>(len);
  req->output_buf_len = static_cast<uint16_t>(len);
  req->req_buf_addr.low = static_cast<uint32_t>(gIoctlReqPhys & 0xffffffffu);
  req->req_buf_addr.high = static_cast<uint32_t>(gIoctlReqPhys >> 32);

  gIoctlDone = false;
  gStatIoctls++;
  ringCommitWrite(gRings[0], slot);

  const uint64_t began = nowUs();
  unsigned spins = 0;
  for (;;) {
    if (gIoctlDone) {
      gIoctlDone = false;
      const uint32_t pid = gIoctlRespPktId;
      const uint16_t rlen = gIoctlRespLen;
      const int16_t st = gIoctlStatus;
      const uint16_t rtid = gIoctlRespTransId;
      if (pid >= kPktIdIoctlBase && pid < kPktIdIoctlBase + kNumIoctlRespBufs) {
        const unsigned idx = pid - kPktIdIoctlBase;
        if (rtid == tid && out && outLen && rlen) {
          dmaFlush(gIoctlRespVirt[idx], rlen <= kIoctlBufSize ? rlen : kIoctlBufSize);
          const unsigned copy = rlen < outLen ? rlen : outLen;
          memcpy(out, gIoctlRespVirt[idx], copy);
        }
        (void)postIoctlRespBuf(idx);
      }
      if (rtid == tid) return st;
    }
    if (nowUs() - began > timeoutMs * 1000ull) return kErrTimeout;
    if (!service()) idle(spins);
  }
}

int iovarGet(const char *name, uint8_t *out, unsigned outLen) {
  const unsigned nl = static_cast<unsigned>(strlen(name)) + 1;
  if (nl + outLen > sizeof(gVar)) return kErrSize;
  memset(gVar, 0, nl + outLen);
  memcpy(gVar, name, nl);
  return dcmd(kCmdGetVar, false, gVar, nl + outLen, out, outLen);
}

int iovarSet(const char *name, const void *data, unsigned len) {
  const unsigned nl = static_cast<unsigned>(strlen(name)) + 1;
  if (nl + len > sizeof(gVar)) return kErrSize;
  memcpy(gVar, name, nl);
  if (len) memcpy(gVar + nl, data, len);
  return dcmd(kCmdSetVar, true, gVar, nl + len, nullptr, 0);
}

int iovarSetInt(const char *name, uint32_t value) {
  uint8_t v[4];
  put32(v, value);
  return iovarSet(name, v, 4);
}

int bsscfgSet(const char *name, const void *data, unsigned len) {
  char full[48];
  snprintf(full, sizeof(full), "bsscfg:%s", name);
  uint8_t tmp[300];
  if (len + 4 > sizeof(tmp)) return kErrSize;
  put32(tmp, 0);
  if (len) memcpy(tmp + 4, data, len);
  return iovarSet(full, tmp, len + 4);
}

int bsscfgSetInt(const char *name, uint32_t value) {
  uint8_t v[4];
  put32(v, value);
  return bsscfgSet(name, v, 4);
}

int cmdSetInt(uint32_t cmd, uint32_t value) {
  uint8_t v[4];
  put32(v, value);
  return dcmd(cmd, true, v, 4, nullptr, 0);
}

// ---- CLM regulatory blob upload (brcmfmac/common.c: brcmf_c_download_blob) ----
void uploadClmBlob() {
  if (!kWifiClmSize) return;
  constexpr unsigned kMaxChunk = 1400;
  uint8_t buf[12 + kMaxChunk];
  uint16_t dlFlag = 0x0002u;  // DL_BEGIN
  unsigned off = 0;
  int rc = 0;
  while (off < kWifiClmSize && rc == 0) {
    unsigned chunk = kWifiClmSize - off;
    if (chunk > kMaxChunk) chunk = kMaxChunk;
    else dlFlag |= 0x0004u;  // DL_END
    put16(buf + 0, static_cast<uint16_t>(dlFlag | (1u << 12)));  // DLOAD_HANDLER_VER = 1
    put16(buf + 2, 2u);                                          // DL_TYPE_CLM = 2
    put32(buf + 4, chunk);
    put32(buf + 8, 0u);
    memcpy(buf + 12, kWifiClm + off, chunk);
    rc = iovarSet("clmload", buf, 12 + chunk);
    dlFlag &= static_cast<uint16_t>(~0x0002u);
    off += chunk;
  }
  uint8_t st[4] = {};
  const int stRc = iovarGet("clmload_status", st, 4);
  printf("fydetab-wifi: CLM upload (%u B) rc=%d status=%u (stRc=%d)\n", kWifiClmSize, rc, le32(st), stRc);
}

// ---- BSS list, WLC events, scan & station state (matches Evb10Wifi / WifiNet nw_abi.h) ----
struct BssInfoLe {
  uint32_t version, length;
  uint8_t bssid[6];
  uint16_t beaconPeriod, capability;
  uint8_t ssidLen, ssid[32];
  struct { uint32_t count; uint8_t rates[16]; } rateset;
  uint16_t chanspec, atimWindow;
  uint8_t dtimPeriod;
  int16_t rssi;
  int8_t phyNoise;
  uint8_t nCap;
  uint32_t nbssCap;
  uint8_t ctlCh;
  uint32_t reserved32;
  uint8_t flags, reserved[3], basicMcs[16];
  uint16_t ieOffset;
  uint32_t ieLength;
  int16_t snr;
};
static_assert(__builtin_offsetof(BssInfoLe, ssidLen) == 18 && __builtin_offsetof(BssInfoLe, chanspec) == 72 &&
              __builtin_offsetof(BssInfoLe, rssi) == 78 && __builtin_offsetof(BssInfoLe, ctlCh) == 88 &&
              __builtin_offsetof(BssInfoLe, ieOffset) == 116 && __builtin_offsetof(BssInfoLe, ieLength) == 120, "BssInfoLe layout");

constexpr unsigned kMaxBss = 64;
struct Bss {
  nw_bss_info info;
  uint64_t seenMs;
};
Bss gBss[kMaxBss];
unsigned gBssCount;
IOLock *gLock;

void addBss(const uint8_t *rec, unsigned avail) {
  if (avail < sizeof(BssInfoLe)) return;
  BssInfoLe b;
  memcpy(&b, rec, sizeof(b));
  if (b.length > avail || b.ssidLen > 32) return;
  nw_bss_info n;
  memset(&n, 0, sizeof(n));
  memcpy(n.bssid, b.bssid, 6);
  n.ssid_len = b.ssidLen;
  memcpy(n.ssid, b.ssid, b.ssidLen);
  const unsigned channel = b.ctlCh ? b.ctlCh : (b.chanspec & 0xffu);
  const bool fiveGhz = (b.chanspec & 0xc000u) == 0xc000u;
  n.freq_mhz = fiveGhz ? 5000 + 5 * channel : (channel == 14 ? 2484 : 2407 + 5 * channel);
  n.signal_dbm = static_cast<int8_t>(b.rssi);
  n.caps = b.capability;
  n.beacon_int = b.beaconPeriod;
  if (b.ieOffset >= sizeof(b) && b.ieOffset <= b.length) {
    unsigned ie = b.length - b.ieOffset;
    if (ie > b.ieLength) ie = b.ieLength;
    if (ie > sizeof(n.ie)) ie = sizeof(n.ie);
    memcpy(n.ie, rec + b.ieOffset, ie);
    n.ie_len = static_cast<uint16_t>(ie);
  }
  IOLockLock(gLock);
  unsigned at = gBssCount;
  for (unsigned i = 0; i < gBssCount; ++i)
    if (!memcmp(gBss[i].info.bssid, n.bssid, 6)) { at = i; break; }
  if (at == gBssCount) {
    if (gBssCount < kMaxBss) {
      ++gBssCount;
    } else {
      at = 0;
      for (unsigned i = 1; i < gBssCount; ++i)
        if (gBss[i].info.signal_dbm < gBss[at].info.signal_dbm) at = i;
    }
  }
  gBss[at].info = n;
  gBss[at].seenMs = nowMs();
  IOLockUnlock(gLock);
}

enum : uint32_t {
  kEvSetSsid = 0, kEvJoin = 1, kEvAuth = 3, kEvDeauth = 5, kEvDeauthInd = 6, kEvAssoc = 7, kEvDisassoc = 11, kEvDisassocInd = 12,
  kEvLink = 16, kEvRoam = 19, kEvPskSup = 46, kEvIf = 54, kEvEscanResult = 69,
};
constexpr uint32_t kEvStatusPartial = 8;

struct Event {
  uint32_t type, status, reason, flags, authType, dataLen;
  uint8_t addr[6];
  uint8_t ifidx;
  const uint8_t *data;
};

void onConnEvent(const Event &e);
volatile bool gScanActive, gScanFinished;
unsigned gScanResults;
bool gLinkUp;
unsigned gLinkGeneration;  // worker only, including callbacks pumped by dcmd
bool gScanV2;
uint8_t gMac[6];

void onEscanResult(const Event &e) {
  if (e.status == kEvStatusPartial) {
    if (e.dataLen < 12 || le16(e.data + 8) != 0x1234) return;
    const unsigned count = le16(e.data + 10);
    const uint8_t *rec = e.data + 12;
    unsigned left = e.dataLen - 12;
    for (unsigned i = 0; i < count && left >= 8; ++i) {
      const unsigned length = le32(rec + 4);
      if (length > left || length < sizeof(BssInfoLe)) break;
      addBss(rec, length);
      gScanResults++;
      rec += length;
      left -= length;
    }
  } else {
    gScanActive = false;
    gScanFinished = true;
  }
}

void handleEvent(const uint8_t *eth, unsigned length) {
  if (length < 14 + 10 + 48) return;
  const uint8_t *m = eth + 24;
  Event e;
  e.flags = be16(m + 2);
  e.type = be32(m + 4);
  e.status = be32(m + 8);
  e.reason = be32(m + 12);
  e.authType = be32(m + 16);
  e.dataLen = be32(m + 20);
  memcpy(e.addr, m + 24, 6);
  e.ifidx = m[46];
  e.data = eth + 72;
  if (e.dataLen > length - 72) e.dataLen = length - 72;
  if (e.type == kEvEscanResult) {
    onEscanResult(e);
    return;
  }
  static unsigned shown;
  if (shown++ < 64)
    printf("fydetab-wifi: event %u st=%u rsn=%u flg=%x auth=%u len=%u %02x:%02x:%02x:%02x:%02x:%02x\n",
           e.type, e.status, e.reason, e.flags, e.authType, e.dataLen,
           e.addr[0], e.addr[1], e.addr[2], e.addr[3], e.addr[4], e.addr[5]);
  onConnEvent(e);
}

int runEscan(const uint8_t *ssid, unsigned ssidLen) {
  uint8_t p[8 + 72 + 36];
  memset(p, 0, sizeof(p));
  unsigned fixed = 0;
  put32(p, gScanV2 ? 2u : 1u);
  put16(p + 4, 1u);       // WL_ESCAN_ACTION_START
  put16(p + 6, 0x1234u);  // sync_id
  if (gScanV2) {
    fixed = 72;
    put16(p + 8, 2u);
    put16(p + 10, static_cast<uint16_t>(fixed + 36));
    put32(p + 12, 0u);
    memset(p + 48, 0xff, 6);
    p[54] = 2;
    put32(p + 56, 0u);
    put32(p + 60, 0xffffffffu);
    put32(p + 64, 0xffffffffu);
    put32(p + 68, 0xffffffffu);
    put32(p + 72, 0xffffffffu);
    put32(p + 76, 1u << 16);
  } else {
    fixed = 64;
    memset(p + 44, 0xff, 6);
    p[50] = 2;
    p[51] = 0;
    put32(p + 52, 0xffffffffu);
    put32(p + 56, 0xffffffffu);
    put32(p + 60, 0xffffffffu);
    put32(p + 64, 0xffffffffu);
    put32(p + 68, 1u << 16);
  }
  const unsigned at = 8 + fixed;
  if (ssidLen > 32) ssidLen = 32;
  put32(p + at, ssidLen);
  if (ssidLen) memcpy(p + at + 4, ssid, ssidLen);
  return iovarSet("escan", p, at + 36);
}

// ---- Station queues & state ----
constexpr unsigned kTxSlots = 128, kTxSlotBytes = 1600;
struct TxSlot {
  uint16_t length;
  uint8_t data[kTxSlotBytes];
};
TxSlot gTxQ[kTxSlots];
unsigned gTxIn, gTxOut;
uint32_t gTxQueued, gTxDropped, gTxSent, gTxFailed, gRxDelivered, gRxDropped;

nw_wifi_events gEv;
nw_wifi_status gSt;

bool gReqScan, gReqConnect, gReqDisconnect;
uint8_t gReqSsid[32];
unsigned gReqSsidLen;
uint8_t gReqBssid[6];
bool gReqHasBssid;
char gReqPass[65];
unsigned gReqPassLen;

unsigned gLevel = 5;
bool gUserControl, gConnecting, gPskJoin, gRefresh, gDisassoc, gReady;
bool gPendingConnectDone;
int gPendingConnectResult;
uint64_t gConnectBegan, gScanBegan;
constexpr uint64_t kConnectTimeoutMs = 25000;
uint8_t gBssInfoBuf[2048];

bool isZeroMac(const uint8_t m[6]) {
  return (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) == 0;
}

uint16_t chanspecToPrimaryFreq(uint16_t spec) {
  unsigned ch = spec & 0xffu;
  const unsigned bw = spec & 0x3800u;
  const unsigned sb = (spec >> 8) & 0x7u;
  if (bw == 0x1800u && ch >= 2) {          // 40 MHz
    ch = ch - 2u + 4u * (sb & 1u);
  } else if (bw == 0x2000u && ch >= 6) {   // 80 MHz
    ch = ch - 6u + 4u * (sb & 3u);
  } else if (bw == 0x2800u && ch >= 14) {  // 160 MHz
    ch = ch - 14u + 4u * (sb & 7u);
  }
  const bool fiveGhz = (spec & 0xc000u) == 0xc000u;
  return static_cast<uint16_t>(fiveGhz ? (5000u + 5u * ch) : (ch == 14u ? 2484u : 2407u + 5u * ch));
}

void setState(uint32_t state) {
  IOLockLock(gLock);
  gSt.state = state;
  IOLockUnlock(gLock);
}

void deleteTxFlowRing() {
  if (gFlowState == kFlowClosed) return;
  uint8_t *slot = ringReserveWrite(gRings[0]);
  if (slot) {
    memset(slot, 0, gRings[0].itemLen);
    auto *del = reinterpret_cast<MsgFlowRingDelete *>(slot);
    del->msg.msgtype = kMsgFlowRingDelete;
    del->msg.ifidx = 0;
    del->flow_ring_id = 2;  // BRCMF_H2D_MSGRING_FLOWRING_IDSTART
    del->reason = 0;
    ringCommitWrite(gRings[0], slot);
  }
  gFlowState = kFlowClosed;
  for (unsigned i = 0; i < kNumTxDataBufs; ++i) gTxInUse[i] = false;
}

void createTxFlowRing(const uint8_t da[6]) {
  if (gFlowState != kFlowClosed) return;
  memset(gTxFlowRing.buf, 0, static_cast<size_t>(gTxFlowRing.depth) * gTxFlowRing.itemLen);
  dmaFlush(gTxFlowRing.buf, static_cast<size_t>(gTxFlowRing.depth) * gTxFlowRing.itemLen);
  gTxFlowRing.rPtr = 0;
  gTxFlowRing.wPtr = 0;
  writeRingIdx(gTxFlowRing.hostRPtr, gTxFlowRing.tcmROff, 0);
  writeRingIdx(gTxFlowRing.hostWPtr, gTxFlowRing.tcmWOff, 0);

  uint8_t *slot = ringReserveWrite(gRings[0]);
  if (!slot) return;
  memset(slot, 0, gRings[0].itemLen);
  auto *cr = reinterpret_cast<MsgFlowRingCreate *>(slot);
  cr->msg.msgtype = kMsgFlowRingCreate;
  cr->msg.ifidx = 0;
  memcpy(cr->da, da, 6);
  memcpy(cr->sa, gMac, 6);
  cr->tid = 0;
  cr->if_flags = 0;
  cr->flow_ring_id = 2;
  cr->tc = 0;
  cr->priority = 0;
  cr->int_vector = 0;
  cr->max_items = gTxFlowRing.depth;
  cr->len_item = gTxFlowRing.itemLen;
  cr->flow_ring_addr.low = static_cast<uint32_t>(gTxFlowRing.phys & 0xffffffffu);
  cr->flow_ring_addr.high = static_cast<uint32_t>(gTxFlowRing.phys >> 32);
  gFlowState = kFlowCreating;
  gFlowReqMs = nowMs();
  ringCommitWrite(gRings[0], slot);
}

void finishConnect(int result) {
  if (!gConnecting) return;
  gConnecting = false;
  // Defer connect_done notification to handleRequests() so refreshStatus() populates BSSID, primary
  // channel, non-zero RSSI, and WLC_GET_BSS_INFO IEs into gBss[] BEFORE wifid/Settings receive events.
  gPendingConnectResult = result;
  gPendingConnectDone = true;
}

void linkLost(int reason) {
  IOLockLock(gLock);
  const bool wasUp = gSt.state == NW_STA_UP;
  if (wasUp) gSt.state = NW_STA_IDLE;
  IOLockUnlock(gLock);
  deleteTxFlowRing();
  if (!wasUp) return;
  printf("fydetab-wifi: link lost (reason %d)\n", reason);
  if (gEv.link_lost) gEv.link_lost(reason);
}

void noteBssid(const uint8_t addr[6]) {
  if (isZeroMac(addr)) return;
  IOLockLock(gLock);
  memcpy(gSt.bssid, addr, 6);
  IOLockUnlock(gLock);
}

void onConnEvent(const Event &e) {
  // Ignore an in-flight RSSI response across any association boundary.
  // Failed roam attempts leave the current connection intact.
  if (e.type == kEvLink || e.type == kEvJoin || e.type == kEvSetSsid ||
      e.type == kEvAssoc || (e.type == kEvRoam && e.status == 0)) {
    ++gLinkGeneration;
  }
  switch (e.type) {
    case kEvAuth:
    case kEvAssoc:
      if (!gConnecting) break;
      if (e.status == 0) {
        noteBssid(e.addr);
        setState(NW_STA_ASSOC);
      } else {
        finishConnect(e.status == 2 ? NW_RES_TIMEOUT : NW_RES_REJECTED);
      }
      break;
    case kEvJoin:
      if (e.status == 0) noteBssid(e.addr);
      break;
    case kEvSetSsid:
      if (e.status == 0) noteBssid(e.addr);
      if (gConnecting) {
        if (e.status != 0) finishConnect(e.status == 3 ? NW_RES_NOT_FOUND : e.status == 2 ? NW_RES_TIMEOUT : NW_RES_FAILED);
        else if (gPskJoin) setState(NW_STA_KEYS);
        else finishConnect(NW_RES_OK);
      } else if (e.status == 0) {
        // Firmware may emit WLC_E_SET_SSID after WLC_E_PSK_SUP; refresh RSSI & BSS info once it settles.
        gRefresh = true;
      }
      break;
    case kEvPskSup:
      if (e.status == 6) finishConnect(NW_RES_OK);
      else if (e.status == 7) finishConnect(NW_RES_BAD_KEY);
      break;
    case kEvLink:
      gLinkUp = (e.flags & 1u) != 0;
      if (gLinkUp) noteBssid(e.addr);
      else linkLost(static_cast<int>(e.reason));
      break;
    case kEvDeauth:
    case kEvDeauthInd:
    case kEvDisassoc:
    case kEvDisassocInd:
      linkLost(static_cast<int>(e.reason));
      break;
    default:
      break;
  }
}

bool queueFrame(const uint8_t *frame, unsigned length) {
  if (length < 14 || length > kTxSlotBytes) return false;
  IOLockLock(gLock);
  const bool full = gTxIn - gTxOut >= kTxSlots;
  if (!full) {
    TxSlot &s = gTxQ[gTxIn % kTxSlots];
    s.length = static_cast<uint16_t>(length);
    memcpy(s.data, frame, length);
    gTxIn++;
    gTxQueued++;
  } else {
    gTxDropped++;
  }
  IOLockUnlock(gLock);
  return !full;
}

int allocTxSlot() {
  for (unsigned i = 0; i < kNumTxDataBufs; ++i) {
    const unsigned idx = (gTxFreeCursor + i) % kNumTxDataBufs;
    if (!gTxInUse[idx]) {
      gTxInUse[idx] = true;
      gTxFreeCursor = (idx + 1u) % kNumTxDataBufs;
      return static_cast<int>(idx);
    }
  }
  return -1;
}

bool txPump() {
  IOLockLock(gLock);
  const bool have = gTxIn != gTxOut;
  const bool up = gSt.state == NW_STA_UP;
  uint8_t bssid[6];
  memcpy(bssid, gSt.bssid, 6);
  IOLockUnlock(gLock);
  if (!have || !up) return false;

  if (gFlowState == kFlowClosed) {
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const bool hasBssid = (bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] | bssid[5]) != 0;
    createTxFlowRing(hasBssid ? bssid : bcast);
    return true;
  }
  if (gFlowState == kFlowCreating) {
    if (nowMs() - gFlowReqMs > 3000) {
      printf("fydetab-wifi: flowring create timed out, retrying\n");
      gFlowState = kFlowClosed;
    }
    return false;
  }

  bool any = false;
  for (unsigned n = 0; n < 16; ++n) {
    if (!ringAvailWrite(gTxFlowRing)) break;
    const int tidx = allocTxSlot();
    if (tidx < 0) break;
    uint8_t frame[kTxSlotBytes];
    unsigned length = 0;
    IOLockLock(gLock);
    if (gTxIn != gTxOut) {
      const TxSlot &s = gTxQ[gTxOut % kTxSlots];
      length = s.length;
      memcpy(frame, s.data, length);
      gTxOut++;
    }
    IOLockUnlock(gLock);
    if (length < 14) {
      gTxInUse[tidx] = false;
      break;
    }
    const unsigned payLen = length - 14;
    if (payLen > kPktBufSize) {
      gTxInUse[tidx] = false;
      gTxFailed++;
      continue;
    }
    if (payLen) memcpy(gTxVirt[tidx], frame + 14, payLen);
    dmaFlush(gTxVirt[tidx], payLen ? payLen : 64);

    uint8_t *slot = ringReserveWrite(gTxFlowRing);
    if (!slot) {
      gTxInUse[tidx] = false;
      gTxFailed++;
      break;
    }
    memset(slot, 0, gTxFlowRing.itemLen);
    auto *tx = reinterpret_cast<MsgTxPost *>(slot);
    tx->msg.msgtype = kMsgTxPost;
    tx->msg.ifidx = 0;
    tx->msg.request_id = static_cast<uint32_t>(tidx + 1);
    memcpy(tx->txhdr, frame, 14);
    tx->flags = 0x01;  // BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_3
    tx->seg_cnt = 1;
    tx->data_buf_addr.low = static_cast<uint32_t>(gTxPhys[tidx] & 0xffffffffu);
    tx->data_buf_addr.high = static_cast<uint32_t>(gTxPhys[tidx] >> 32);
    tx->data_len = static_cast<uint16_t>(payLen);
    ringCommitWrite(gTxFlowRing, slot);
    gTxSent++;
    gStatTxPost++;
    any = true;
  }
  return any;
}

void onData(const uint8_t *eth, unsigned length) {
  IOLockLock(gLock);
  const bool up = gSt.state == NW_STA_UP;
  IOLockUnlock(gLock);
  if (up && gEv.rx) {
    gRxDelivered++;
    gEv.rx(eth, length);
  } else {
    gRxDropped++;
  }
}

void doConnect(const uint8_t *ssid, unsigned ssidLen, const uint8_t *bssid, bool hasBssid, const char *pass, unsigned passLen) {
  deleteTxFlowRing();
  const bool psk = passLen != 0;
  int r = cmdSetInt(kCmdSetInfra, 1);
  if (!r) r = bsscfgSetInt("wpa_auth", psk ? 0x80u : 0u);
  if (!r) r = bsscfgSetInt("auth", 0u);
  if (!r) r = bsscfgSetInt("wsec", psk ? 4u : 0u);
  if (!r) r = iovarSetInt("sup_wpa", psk ? 1u : 0u);
  if (r) {
    printf("fydetab-wifi: join setup failed (%d)\n", r);
    finishConnect(NW_RES_FAILED);
    return;
  }
  if (psk) {
    uint8_t k[4 + 128];
    memset(k, 0, sizeof(k));
    put16(k, static_cast<uint16_t>(passLen));
    put16(k + 2, 1u);  // BRCMF_WSEC_PASSPHRASE
    memcpy(k + 4, pass, passLen);
    r = dcmd(kCmdSetWsecPmk, true, k, sizeof(k), nullptr, 0);
    if (r) {
      printf("fydetab-wifi: WLC_SET_WSEC_PMK failed (%d)\n", r);
      finishConnect(NW_RES_FAILED);
      return;
    }
  }
  uint8_t j[68];
  memset(j, 0, sizeof(j));
  put32(j, ssidLen);
  memcpy(j + 4, ssid, ssidLen);
  j[36] = 0xff;
  put32(j + 40, 0xffffffffu);
  put32(j + 44, 0xffffffffu);
  put32(j + 48, 0xffffffffu);
  put32(j + 52, 0xffffffffu);
  if (hasBssid) memcpy(j + 56, bssid, 6);
  else memset(j + 56, 0xff, 6);
  gPskJoin = psk;
  gConnecting = true;
  gConnectBegan = nowMs();
  IOLockLock(gLock);
  gSt.state = NW_STA_AUTH;
  gSt.result = 0;
  gSt.ssid_len = static_cast<uint8_t>(ssidLen);
  memset(gSt.ssid, 0, sizeof(gSt.ssid));
  memcpy(gSt.ssid, ssid, ssidLen);
  IOLockUnlock(gLock);
  r = bsscfgSet("join", j, sizeof(j));
  if (r) {
    printf("fydetab-wifi: bsscfg:join failed (%d), falling back to WLC_SET_SSID\n", r);
    r = dcmd(kCmdSetSsid, true, j, 36, nullptr, 0);
  }
  if (r) {
    printf("fydetab-wifi: join failed (%d)\n", r);
    finishConnect(NW_RES_FAILED);
    return;
  }
  printf("fydetab-wifi: joining \"%.*s\" (%s)\n", ssidLen, reinterpret_cast<const char *>(ssid), psk ? "WPA2-PSK" : "open");
}

void refreshStatus(bool log) {
  uint8_t bssid[6] = {}, zero[12] = {}, rssiBuf[12] = {}, cs[4] = {};
  const int a = dcmd(kCmdGetBssid, false, zero, 6, bssid, 6);
  int32_t rssiVal = 0;
  for (unsigned tries = 0; tries < 6; ++tries) {
    memset(rssiBuf, 0, sizeof(rssiBuf));
    const int b = dcmd(kCmdGetRssi, false, zero, 12, rssiBuf, 12);
    if (!b) {
      rssiVal = static_cast<int32_t>(le32(rssiBuf));
      if (rssiVal < 0 && rssiVal >= -120) break;
    }
    if (tries + 1 < 6) {
      IOSleep(25);
      (void)service();
    }
  }
  const int c = iovarGet("chanspec", cs, 4);

  // Query live BSS info (including real AP IEs & primary ctlCh) and upsert into gBss[] so
  // Apple80211 kCurrentNetwork always finds the exact connected AP with full RSN/SSID IEs.
  uint16_t bssFreq = 0;
  int8_t bssRssi = 0;
  memset(gBssInfoBuf, 0, sizeof(gBssInfoBuf));
  put32(gBssInfoBuf, static_cast<uint32_t>(sizeof(gBssInfoBuf)));
  if (dcmd(kCmdGetBssInfo, false, gBssInfoBuf, sizeof(gBssInfoBuf), gBssInfoBuf, sizeof(gBssInfoBuf)) == 0) {
    BssInfoLe bi;
    memcpy(&bi, gBssInfoBuf + 4, sizeof(bi));
    if (bi.length >= sizeof(BssInfoLe) && bi.length <= sizeof(gBssInfoBuf) - 4 && !isZeroMac(bi.bssid)) {
      addBss(gBssInfoBuf + 4, sizeof(gBssInfoBuf) - 4);
      if (bi.ctlCh) {
        const bool five = (bi.chanspec & 0xc000u) == 0xc000u;
        bssFreq = static_cast<uint16_t>(five ? (5000u + 5u * bi.ctlCh) : (bi.ctlCh == 14u ? 2484u : 2407u + 5u * bi.ctlCh));
      } else if (bi.chanspec) {
        bssFreq = chanspecToPrimaryFreq(bi.chanspec);
      }
      if (bi.rssi < 0 && bi.rssi >= -120) bssRssi = static_cast<int8_t>(bi.rssi);
    }
  }

  IOLockLock(gLock);
  if (!a && !isZeroMac(bssid)) memcpy(gSt.bssid, bssid, 6);
  if (bssFreq) {
    gSt.freq_mhz = bssFreq;
  } else if (!c) {
    gSt.freq_mhz = chanspecToPrimaryFreq(static_cast<uint16_t>(le32(cs)));
  }
  if (rssiVal < 0 && rssiVal >= -120) {
    gSt.signal_dbm = static_cast<int8_t>(rssiVal);
  } else if (bssRssi < 0) {
    gSt.signal_dbm = bssRssi;
  } else if (gSt.signal_dbm >= 0) {
    int8_t fallback = -60;
    for (unsigned i = 0; i < gBssCount; ++i) {
      if (!memcmp(gBss[i].info.bssid, gSt.bssid, 6) && gBss[i].info.signal_dbm < 0) {
        fallback = gBss[i].info.signal_dbm;
        break;
      }
    }
    if (fallback == -60 && gSt.ssid_len) {
      for (unsigned i = 0; i < gBssCount; ++i) {
        if (gBss[i].info.ssid_len == gSt.ssid_len && !memcmp(gBss[i].info.ssid, gSt.ssid, gSt.ssid_len) &&
            gBss[i].info.signal_dbm < 0) {
          fallback = gBss[i].info.signal_dbm;
          break;
        }
      }
    }
    gSt.signal_dbm = fallback;
  }
  const nw_wifi_status snap = gSt;
  IOLockUnlock(gLock);
  if (log) {
    printf("fydetab-wifi: connected %02x:%02x:%02x:%02x:%02x:%02x on %u MHz, %d dBm\n",
           snap.bssid[0], snap.bssid[1], snap.bssid[2], snap.bssid[3], snap.bssid[4], snap.bssid[5],
           snap.freq_mhz, snap.signal_dbm);
  }
}

fydetab_wifi::RssiLink rssiLinkLocked() {
  return {gReady && gLinkUp && gSt.state == NW_STA_UP && !isZeroMac(gSt.bssid) &&
          !gConnecting && !gReqConnect && !gReqDisconnect && !gDisassoc &&
          !gPendingConnectDone && !gRefresh, gLinkGeneration};
}

void refreshRssi() {
  IOLockLock(gLock);
  const auto before = rssiLinkLocked();
  IOLockUnlock(gLock);
  if (!before.active) return;
  uint8_t zero[12] = {}, rssiBuf[12] = {};
  const int status = dcmd(kCmdGetRssi, false, zero, 12, rssiBuf, 12);
  const int32_t v = static_cast<int32_t>(le32(rssiBuf));
  IOLockLock(gLock);
  const bool publish = before.accepts(rssiLinkLocked(), status, v);
  if (publish) gSt.signal_dbm = static_cast<int8_t>(v);
  IOLockUnlock(gLock);
  // Never invoke KEV callbacks under gLock. Late subscribers also need a
  // sample when the signal has remained stable since association.
  if (publish && gEv.rssi_changed) gEv.rssi_changed(v);
}

bool handleRequests() {
  uint8_t ssid[32], bssid[6];
  char pass[65];
  unsigned ssidLen = 0, passLen = 0;
  bool scan, connect, disconnect, hasBssid = false;
  IOLockLock(gLock);
  scan = gReqScan;
  connect = gReqConnect;
  disconnect = gReqDisconnect;
  gReqScan = gReqConnect = gReqDisconnect = false;
  if (scan || connect) {
    ssidLen = gReqSsidLen;
    memcpy(ssid, gReqSsid, sizeof(ssid));
    memcpy(bssid, gReqBssid, 6);
    hasBssid = gReqHasBssid;
    passLen = gReqPassLen;
    memcpy(pass, gReqPass, sizeof(pass));
  }
  IOLockUnlock(gLock);

  bool any = false;
  if (disconnect || gDisassoc) {
    gDisassoc = false;
    deleteTxFlowRing();
    const int r = dcmd(kCmdDisassoc, true, nullptr, 0, nullptr, 0);
    if (disconnect) {
      gConnecting = false;
      gPendingConnectDone = false;
      setState(NW_STA_IDLE);
    }
    printf("fydetab-wifi: disassociate %d\n", r);
    any = true;
  }
  if (connect) {
    gPendingConnectDone = false;
    doConnect(ssid, ssidLen, bssid, hasBssid, pass, passLen);
    any = true;
  } else if (scan && !gScanActive) {
    gScanFinished = false;
    gScanResults = 0;
    const int r = runEscan(ssidLen ? ssid : nullptr, ssidLen);
    if (r) {
      printf("fydetab-wifi: scan request failed (%d)\n", r);
      if (gEv.scan_done) gEv.scan_done();
    } else {
      gScanActive = true;
      gScanBegan = nowMs();
    }
    any = true;
  }
  if (gPendingConnectDone) {
    const int res = gPendingConnectResult;
    gPendingConnectDone = false;
    if (res == NW_RES_OK) {
      refreshStatus(true);
      IOLockLock(gLock);
      gSt.result = NW_RES_OK;
      gSt.state = NW_STA_UP;
      IOLockUnlock(gLock);
    } else {
      IOLockLock(gLock);
      gSt.result = res;
      gSt.state = NW_STA_IDLE;
      IOLockUnlock(gLock);
      gDisassoc = true;
    }
    printf("fydetab-wifi: join %s (result %d)\n", res == NW_RES_OK ? "succeeded" : "failed", res);
    if (gEv.connect_done) gEv.connect_done(res);
    any = true;
  }
  if (gRefresh) {
    gRefresh = false;
    refreshStatus(true);
    any = true;
  }
  return any;
}

bool timers() {
  const uint64_t now = nowMs();
  if (gConnecting && now - gConnectBegan > kConnectTimeoutMs) {
    dumpFwConsole("join-tmo");
    finishConnect(NW_RES_TIMEOUT);
  }
  if (gScanActive && now - gScanBegan > 15000) {
    gScanActive = false;
    gScanFinished = true;
  }
  if (gScanFinished) {
    gScanFinished = false;
    gScanActive = false;
    if (gEv.scan_done) gEv.scan_done();
  }
  return false;
}

void scanOnce(const char *what) {
  IOLockLock(gLock);
  gBssCount = 0;
  IOLockUnlock(gLock);
  gScanResults = 0;
  gScanFinished = false;
  const int r = runEscan(nullptr, 0);
  if (r) {
    printf("fydetab-wifi: %s failed (%d)\n", what, r);
    return;
  }
  gScanActive = true;
  const uint64_t began = nowUs();
  unsigned spins = 0;
  while (!gScanFinished && nowUs() - began < 12000000ull) {
    if (!service()) idle(spins);
  }
  gScanActive = false;
  gScanFinished = false;
  printf("fydetab-wifi: %s %s in %llu ms (%u records, %u APs)\n", what,
         gBssCount ? "ok" : "empty", static_cast<unsigned long long>((nowUs() - began) / 1000), gScanResults, gBssCount);
  for (unsigned i = 0; i < gBssCount && i < 24; ++i) {
    const nw_bss_info &b = gBss[i].info;
    printf("fydetab-wifi:   %02x:%02x:%02x:%02x:%02x:%02x %u MHz %d dBm \"%.*s\"\n",
           b.bssid[0], b.bssid[1], b.bssid[2], b.bssid[3], b.bssid[4], b.bssid[5],
           b.freq_mhz, b.signal_dbm, b.ssid_len, reinterpret_cast<const char *>(b.ssid));
  }
}

bool joinFile(uint8_t *ssid, unsigned *ssidLen, char *pass, unsigned *passLen) {
  if (!kWifiJoinSize) return false;
  unsigned i = 0, n = 0;
  while (i < kWifiJoinSize && kWifiJoin[i] != '\n' && kWifiJoin[i] != '\r' && n < 32) ssid[n++] = kWifiJoin[i++];
  while (i < kWifiJoinSize && (kWifiJoin[i] == '\n' || kWifiJoin[i] == '\r')) i++;
  *ssidLen = n;
  n = 0;
  while (i < kWifiJoinSize && kWifiJoin[i] != '\n' && kWifiJoin[i] != '\r' && n < 64) pass[n++] = static_cast<char>(kWifiJoin[i++]);
  pass[n] = 0;
  *passLen = n;
  return *ssidLen != 0;
}

void performPcieFlr() {
  const uint32_t devCap = rd32(gCfg, kPciRegDevCap);
  if (!(devCap & kPciFlrCapBit)) {
    printf("fydetab-wifi: FLR not advertised (devCap=%#x)\n", devCap);
    return;
  }
  uint32_t hdr[16];
  for (unsigned i = 0; i < 16; ++i) hdr[i] = rd32(gCfg, i * 4u);
  const uint32_t pmCsr = rd32(gCfg, 0x4cu);
  const uint32_t devCtl = rd32(gCfg, kPciRegDevCtl);
  const uint32_t lnkCtl = rd32(gCfg, kPciRegLinkCtl);
  const uint32_t bar0Win = rd32(gCfg, kBar0Window);
  const uint32_t bar1Win = rd32(gCfg, kBar1Window);
  const uint32_t subsysBefore = rd32(gCfg, kPciRegSubsysCtl);
  const bool alreadyInFlr = (subsysBefore & kPciSsResetStatusBit) != 0;

  if (!alreadyInFlr) {
    wr32(gCfg, kPciRegDevCtl, devCtl | kPciFlrInitBit);
    IOSleep(80);
  }
  wr32(gCfg, kPciRegDevCtl, rd32(gCfg, kPciRegDevCtl) & ~kPciFlrInitBit);

  uint32_t subsys = 0;
  for (unsigned i = 0; i < 200; ++i) {
    subsys = rd32(gCfg, kPciRegSubsysCtl);
    if (!(subsys & kPciSsResetStatusBit)) break;
    delayUs(50);
  }

  for (unsigned i = 1; i < 16; ++i) wr32(gCfg, i * 4u, hdr[i]);
  wr32(gCfg, 0x4cu, pmCsr);
  wr32(gCfg, kPciRegDevCtl, devCtl & ~kPciFlrInitBit);
  wr32(gCfg, kPciRegLinkCtl, (lnkCtl & ~3u) | (1u << 8));  // ASPM off, ClockPM/CLKREQ# on
  wr32(gCfg, kBar0Window, bar0Win);
  wr32(gCfg, kBar1Window, 0u);
  gCurBar0Win = 0xffffffffu;

  printf("fydetab-wifi: FLR done (already=%d subsys=%#x->%#x bar1Win=%#x->%#x)\n",
         alreadyInFlr ? 1 : 0, subsysBefore, subsys, bar1Win, rd32(gCfg, kBar1Window));
}

// ---- Bring-up stages ----
bool probePcieAndCores() {
  gApb = mapRegs(kPcieApb, 0x1000, "PCIe client");
  gDbi = mapRegs(kPcieDbi, 0x1000, "root port");
  gCfg = mapRegs(kPcieCfg0, 0x1000, "endpoint config");
  if (!gApb || !gDbi || !gCfg) return false;

  const uint32_t ltssm = rd32(gApb, kApbLtssm);
  const uint32_t link = rd32(gDbi, kDbiLinkStatus);
  printf("fydetab-wifi: LTSSM %#x (%s), link status %#x Gen%u x%u\n",
         ltssm, (ltssm & 0x1fu) == 0x11u ? "L0" : "down",
         link, (link >> 16) & 15u, (link >> 20) & 63u);

  const uint32_t id = rd32(gCfg, 0);
  if (id != kExpectId) {
    printf("fydetab-wifi: unexpected PCI id %#x (want %#x)\n", id, kExpectId);
    return false;
  }

  // Enable memory space + bus master on endpoint and root port; disable ASPM L0s/L1.
  const uint32_t cmd = rd32(gCfg, kPciCommand) & 0xffffu;
  wr32(gCfg, kPciCommand, cmd | kPciCmdMemory | kPciCmdMaster);
  const uint32_t rcmd = rd32(gDbi, kPciCommand) & 0xffffu;
  if ((rcmd & (kPciCmdMemory | kPciCmdMaster)) != (kPciCmdMemory | kPciCmdMaster))
    wr32(gDbi, kPciCommand, rcmd | kPciCmdMemory | kPciCmdMaster);
  const uint32_t lsc = rd32(gCfg, kPciRegLinkCtl);
  wr32(gCfg, kPciRegLinkCtl, (lsc & ~3u) | (1u << 8));

  // Perform PCIe FLR (matches bcmdhd dhdpcie_dongle_reset) to guarantee clean chip state after warm reboot.
  performPcieFlr();
  wr32(gCfg, kBar1Window, 0u);

  // Map BAR0 (32 KiB)
  const uint32_t b0Lo = rd32(gCfg, kPciBar0), b0Hi = rd32(gCfg, kPciBar1);
  if (b0Lo & 1u) { printf("fydetab-wifi: BAR0 is I/O\n"); return false; }
  const bool b0Wide = ((b0Lo >> 1) & 3u) == 2u;
  const uint64_t b0Bus = (b0Lo & ~0xfull) | (b0Wide ? (uint64_t(b0Hi) << 32) : 0ull);
  uint64_t b0Cpu = 0;
  if (!barToCpu(b0Bus, 0x8000, &b0Cpu)) {
    printf("fydetab-wifi: BAR0 %#llx outside windows\n", (unsigned long long)b0Bus);
    return false;
  }
  gBar0 = mapRegs(b0Cpu, 0x8000, "BAR0");
  if (!gBar0) return false;

  // Size & map BAR2 (TCM/RAM)
  const uint32_t b2Lo = rd32(gCfg, kPciBar2), b2Hi = rd32(gCfg, kPciBar3);
  if (b2Lo & 1u) { printf("fydetab-wifi: BAR2 is I/O\n"); return false; }
  const bool b2Wide = ((b2Lo >> 1) & 3u) == 2u;
  const uint64_t b2Bus = (b2Lo & ~0xfull) | (b2Wide ? (uint64_t(b2Hi) << 32) : 0ull);

  const uint32_t curCmd = rd32(gCfg, kPciCommand);
  wr32(gCfg, kPciCommand, curCmd & ~kPciCmdMemory);
  wr32(gCfg, kPciBar2, 0xffffffffu);
  if (b2Wide) wr32(gCfg, kPciBar3, 0xffffffffu);
  const uint32_t szLo = rd32(gCfg, kPciBar2);
  const uint32_t szHi = b2Wide ? rd32(gCfg, kPciBar3) : 0xffffffffu;
  wr32(gCfg, kPciBar2, b2Lo);
  if (b2Wide) wr32(gCfg, kPciBar3, b2Hi);
  wr32(gCfg, kPciCommand, curCmd | kPciCmdMemory | kPciCmdMaster);

  const uint64_t mask = (uint64_t(szHi) << 32) | (szLo & ~0xfull);
  uint64_t bar2Size = mask ? (~mask + 1ull) : 0x400000ull;
  if (bar2Size < 0x400000ull || bar2Size > 0x4000000ull) bar2Size = 0x400000ull;
  const uint64_t mapBytes = bar2Size > 0x800000ull ? 0x800000ull : bar2Size;
  uint64_t b2Cpu = 0;
  if (!barToCpu(b2Bus, mapBytes, &b2Cpu)) {
    printf("fydetab-wifi: BAR2 %#llx (%#llx B) outside windows\n", (unsigned long long)b2Bus, (unsigned long long)mapBytes);
    return false;
  }
  gBar2 = reinterpret_cast<volatile uint8_t *>(mapRegs(b2Cpu, static_cast<size_t>(mapBytes), "BAR2"));
  if (!gBar2) return false;
  gBar2Size = mapBytes;

  const uint32_t chip = bpRead32(kChipCommon);
  gChipId = static_cast<uint16_t>(chip & 0xffffu);
  gChipRev = static_cast<uint8_t>((chip >> 16) & 0xfu);
  printf("fydetab-wifi: BAR0=%#llx->%#llx BAR2=%#llx->%#llx (%llu MiB) chipid=%#x (id=%#x rev=%u)\n",
         (unsigned long long)b0Bus, (unsigned long long)b0Cpu,
         (unsigned long long)b2Bus, (unsigned long long)b2Cpu,
         (unsigned long long)(bar2Size >> 20), chip, gChipId, gChipRev);

  if (!scanErom()) {
    printf("fydetab-wifi: EROM scan failed\n");
    return false;
  }
  gCoreCc = findCore(kCoreChipCommon);
  gCorePcie2 = findCore(kCorePcie2);
  gCoreArm = findCore(kCoreArmCr4);
  if (!gCoreArm) gCoreArm = findCore(kCoreArmCa7);

  char coreLine[180];
  int pos = snprintf(coreLine, sizeof(coreLine), "fydetab-wifi: cores(%u):", gCoreCount);
  for (unsigned i = 0; i < gCoreCount && pos < static_cast<int>(sizeof(coreLine)) - 20; ++i)
    pos += snprintf(coreLine + pos, sizeof(coreLine) - pos, " %x/r%u", gCores[i].id, gCores[i].rev);
  printf("%s\n", coreLine);

  if (!gCoreCc || !gCorePcie2 || !gCoreArm) {
    printf("fydetab-wifi: missing essential cores (cc=%p pcie2=%p arm=%p)\n", gCoreCc, gCorePcie2, gCoreArm);
    return false;
  }
  gReg = (gCorePcie2->rev >= 64) ? &kRegInfo64 : &kRegInfoDefault;

  // Sync BAR1/BAR2 config register via PCIe2 core config indirect access (dhd_pcie.c:2338, all revs)
  selectCore(gCorePcie2);
  wr32(gBar0, kPcie2ConfigAddr, 0x4e0u);
  const uint32_t cfg4e0 = rd32(gBar0, kPcie2ConfigData);
  wr32(gBar0, kPcie2ConfigData, cfg4e0);

  // Ensure BAR1_WIN (BAR2 backplane window) maps address 0x00000000
  wr32(gCfg, kBar1Window, 0u);

  chipSetPassive();

  // Disable CR4 bus MPU if supported (dhdpcie_bus_mpu_disable)
  if (gCoreArm->id == kCoreArmCr4 && (bpRead32(gCoreArm->base + kArmCr4Cap) & kArmCr4CapMpuMask)) {
    bpWrite32(gCoreArm->base + kArmCr4MpuCtl, 0u);
  }

  selectCore(gCorePcie2);
  const uint32_t pending = rd32(gBar0, gReg->mailboxint);
  if (pending != 0xffffffffu && pending != 0) wr32(gBar0, gReg->mailboxint, pending);

  gRamBase = chipRamBase(gChipId, gChipRev);
  if (gCoreArm->id == kCoreArmCr4) {
    gRamSize = computeCr4RamSize(gCoreArm);
  } else if (Core *sm = findCore(kCoreSysMem)) {
    gRamSize = computeSysMemSize(sm);
  }
  if (kWifiFirmwareSize >= 0x74 && le32(kWifiFirmware + 0x6c) == 0x534d4152u) {
    const uint32_t adj = le32(kWifiFirmware + 0x70);
    printf("fydetab-wifi: FW SMAR ramsize override %#x -> %#x\n", gRamSize, adj);
    gRamSize = adj;
  }
  printf("fydetab-wifi: PCIe2 rev=%u (%s), ARM=%#x base=%#x wraps(%u)=%#x/%#x/%#x, RAM base=%#x size=%#x (%u KiB)\n",
         gCorePcie2->rev, gCorePcie2->rev >= 64 ? "64-bit-regs" : "legacy-regs",
         gCoreArm->id, gCoreArm->base, gCoreArm->wrapCount,
         gCoreArm->wrap[0], gCoreArm->wrap[1], gCoreArm->wrap[2],
         gRamBase, gRamSize, gRamSize >> 10);
  return gRamSize > 0 && (uint64_t(gRamBase) + gRamSize) <= gBar2Size;
}

bool downloadAndBootFirmware() {
  if (!kWifiFirmwareSize || !kWifiNvramSize) {
    printf("fydetab-wifi: firmware (%u B) or nvram (%u B) not embedded\n", kWifiFirmwareSize, kWifiNvramSize);
    return false;
  }
  if (kWifiFirmwareSize + kWifiNvramSize + 512u > gRamSize) {
    printf("fydetab-wifi: firmware (%u) + nvram (%u) exceeds RAM (%u)\n", kWifiFirmwareSize, kWifiNvramSize, gRamSize);
    return false;
  }

  wr32(gCfg, kBar1Window, 0u);
  const uint64_t t0 = nowUs();
  tcmWriteBytes(gRamBase, kWifiFirmware, kWifiFirmwareSize);
  const uint64_t t1 = nowUs();

  // Verify firmware readback (full word sum + head/tail words)
  uint32_t expXor = 0, gotXor = 0, badOff = 0xffffffffu;
  const uint32_t nWords = kWifiFirmwareSize / 4u;
  for (uint32_t i = 0; i < nWords; ++i) {
    const uint32_t wExp = le32(kWifiFirmware + i * 4u);
    const uint32_t wGot = tcmRead32(gRamBase + i * 4u);
    expXor ^= wExp;
    gotXor ^= wGot;
    if (wExp != wGot && badOff == 0xffffffffu) badOff = i * 4u;
  }
  if (badOff != 0xffffffffu || expXor != gotXor) {
    printf("fydetab-wifi: FW verify MISMATCH at +%#x (exp=%#x got=%#x xor=%#x/%#x)\n",
           badOff, badOff != 0xffffffffu ? le32(kWifiFirmware + badOff) : 0u,
           badOff != 0xffffffffu ? tcmRead32(gRamBase + badOff) : 0u, expXor, gotXor);
    return false;
  }

  tcmWrite32(gRamBase + gRamSize - 4u, 0u);
  const uint32_t nvAddr = gRamBase + gRamSize - kWifiNvramSize;
  tcmWriteBytes(nvAddr, kWifiNvram, kWifiNvramSize);

  // Write 256-byte RNG rTLV right below NVRAM (matches bcmdhd dhdpcie_wrt_rnd + firmware 0x210c58)
  uint8_t rng[256];
  uint64_t seed = mach_absolute_time() ^ 0x9e3779b97f4a7c15ull;
  for (unsigned i = 0; i < sizeof(rng); i += 8) {
    seed ^= seed >> 12;
    seed ^= seed << 25;
    seed ^= seed >> 27;
    const uint64_t v = seed * 0x2545f4914f6cdd1dull;
    memcpy(rng + i, &v, 8);
  }
  const uint32_t rngAddr = nvAddr - 8u - sizeof(rng);
  tcmWriteBytes(rngAddr, rng, sizeof(rng));
  tcmWrite32(nvAddr - 8u, sizeof(rng));  // no upper checksum for RNG rTLV (dhd_pcie.c:10917)
  tcmWrite32(nvAddr - 4u, 0xfeedc0deu);

  const uint32_t sharedWritten = tcmRead32(gRamBase + gRamSize - 4u);
  const uint32_t resetIntr = le32(kWifiFirmware);
  const uint32_t vec0Before = tcmRead32(0u);
  tcmWrite32(0u, resetIntr);
  const uint32_t vec0After = tcmRead32(0u);

  printf("fydetab-wifi: downloaded FW %u B (%llu ms, xor=%#x ok) + NVRAM %u B @%#x (token=%#x), vec0=%#x->%#x (want %#x)\n",
         kWifiFirmwareSize, static_cast<unsigned long long>((t1 - t0) / 1000), expXor,
         kWifiNvramSize, nvAddr, sharedWritten, vec0Before, vec0After, resetIntr);
  if (vec0After != resetIntr) {
    printf("fydetab-wifi: WARNING vec0 write did not stick!\n");
  }

  // Release ARM CR4/CA7 from reset & halt (matches bcmdhd dhdpcie_bus_download_state(FALSE): si_core_reset(sih, 0, 0))
  aiCoreReset(gCoreArm, 0u, 0u);
  selectCore(gCorePcie2);

  uint32_t sharedAddr = sharedWritten;
  const uint64_t waitStart = nowUs();
  for (unsigned tries = 0; tries < 250; ++tries) {
    IOSleep(20);
    sharedAddr = tcmRead32(gRamBase + gRamSize - 4u);
    if (sharedAddr != sharedWritten) break;
  }
  const uint64_t bootMs = (nowUs() - waitStart) / 1000;
  if (sharedAddr == sharedWritten || sharedAddr < gRamBase || sharedAddr + 96u > gRamBase + gRamSize) {
    const uint32_t cyc0 = bpRead32(gCoreArm->base + kArmCr4CycleCnt);
    IOSleep(10);
    const uint32_t cyc1 = bpRead32(gCoreArm->base + kArmCr4CycleCnt);
    printf("fydetab-wifi: FW boot failed after %llu ms (shared=%#x written=%#x bar1win=%#x)\n",
           static_cast<unsigned long long>(bootMs), sharedAddr, sharedWritten, rd32(gCfg, kBar1Window));
    printf("fydetab-wifi: CR4 ctl=%#x cap=%#x st=%#x mpu=%#x clk=%#x cyc=%u->%u (d=%u)\n",
           bpRead32(gCoreArm->base + kArmCr4CoreCtl), bpRead32(gCoreArm->base + kArmCr4Cap),
           bpRead32(gCoreArm->base + kArmCr4Status), bpRead32(gCoreArm->base + kArmCr4MpuCtl),
           bpRead32(gCoreArm->base + kArmCr4ClkCtlSt), cyc0, cyc1, cyc1 - cyc0);
    for (unsigned i = 0; i < gCoreArm->wrapCount; ++i) {
      printf("fydetab-wifi: CR4 wrap[%u]@%#x ioctl=%#x rst=%#x rstst=%#x\n",
             i, gCoreArm->wrap[i], bpRead32(gCoreArm->wrap[i] + kBcmaIoctl),
             bpRead32(gCoreArm->wrap[i] + kBcmaResetCtl), bpRead32(gCoreArm->wrap[i] + kBcmaResetStatus));
    }
    printf("fydetab-wifi: TCM[0]=%#x/%#x [209420]=%#x/%#x/%#x [209494]=%#x/%#x/%#x\n",
           tcmRead32(0u), tcmRead32(4u),
           tcmRead32(0x209420u), tcmRead32(0x209424u), tcmRead32(0x209428u),
           tcmRead32(0x209494u), tcmRead32(0x209498u), tcmRead32(0x20949cu));
    return false;
  }

  memset(&gSh, 0, sizeof(gSh));
  gSh.tcmAddr = sharedAddr;
  gSh.flags = tcmRead32(sharedAddr + 0);
  gSh.version = static_cast<uint8_t>(gSh.flags & kSharedVerMask);
  gSh.consBase = tcmRead32(sharedAddr + 20);
  gSh.maxRxBufPost = tcmRead16(sharedAddr + 34);
  if (!gSh.maxRxBufPost) gSh.maxRxBufPost = 255;
  gSh.rxDataOffset = tcmRead32(sharedAddr + 36);
  gSh.h2dMbDataAddr = tcmRead32(sharedAddr + 40);
  gSh.d2hMbDataAddr = tcmRead32(sharedAddr + 44);
  gSh.ringInfoAddr = tcmRead32(sharedAddr + 48);
  gSh.flags2 = (gSh.version >= 6) ? tcmRead32(sharedAddr + 80) : 0;
  if (gSh.flags & kSharedDmaIndex) {
    gSh.dmaIdxSz = (gSh.flags & kSharedDma2BIdx) ? 2 : 4;
  }

  if (gSh.consBase >= gRamBase && gSh.consBase + 20 <= gRamBase + gRamSize) {
    gSh.consBuf = tcmRead32(gSh.consBase + 8);
    gSh.consSize = tcmRead32(gSh.consBase + 12);
    gSh.consReadIdx = 0;
  }
  printf("fydetab-wifi: FW booted in %llu ms! shared=%#x ver=%u flags=%#x flags2=%#x dmaIdx=%u maxRx=%u rxOff=%u ringInfo=%#x\n",
         static_cast<unsigned long long>(bootMs), sharedAddr, gSh.version, gSh.flags, gSh.flags2,
         gSh.dmaIdxSz, gSh.maxRxBufPost, gSh.rxDataOffset, gSh.ringInfoAddr);
  dumpFwConsole("boot");
  return gSh.version >= 5 && gSh.version <= 9 && gSh.ringInfoAddr >= gRamBase && gSh.ringInfoAddr + sizeof(DhiRingInfo) <= gRamBase + gRamSize;
}

bool initMsgBufRings() {
  if (!allocDmaPool()) return false;

  DhiRingInfo ri;
  tcmReadBytes(gSh.ringInfoAddr, &ri, sizeof(ri));
  if (gSh.version >= 6) {
    gSh.maxSubRings = ri.max_submissionrings;
    gSh.maxFlowRings = ri.max_flowrings;
    gSh.maxCplRings = ri.max_completionrings;
  } else {
    gSh.maxSubRings = ri.max_flowrings;
    gSh.maxFlowRings = gSh.maxSubRings > 2 ? static_cast<uint16_t>(gSh.maxSubRings - 2) : 0;
    gSh.maxCplRings = 3;
  }
  printf("fydetab-wifi: ringinfo mem=%#x sub=%u flow=%u cpl=%u (tcm idx h2dw=%#x h2dr=%#x d2hw=%#x d2hr=%#x)\n",
         ri.ringmem, gSh.maxSubRings, gSh.maxFlowRings, gSh.maxCplRings,
         ri.h2d_w_idx_ptr, ri.h2d_r_idx_ptr, ri.d2h_w_idx_ptr, ri.d2h_r_idx_ptr);
  if (gSh.maxSubRings < 3 || gSh.maxCplRings < 3 || gSh.maxFlowRings == 0 || gSh.maxFlowRings > 512) {
    printf("fydetab-wifi: invalid ring counts\n");
    return false;
  }

  gScratchVirt = dmaCarve(64, &gScratchPhys, 64);
  gRingUpdVirt = dmaCarve(1024, &gRingUpdPhys, 64);
  if (!gScratchVirt || !gRingUpdVirt) return false;

  if (gSh.dmaIdxSz != 0) {
    const size_t subBytes = ((static_cast<size_t>(gSh.maxSubRings) * gSh.dmaIdxSz) + 63u) & ~63ull;
    const size_t cplBytes = ((static_cast<size_t>(gSh.maxCplRings) * gSh.dmaIdxSz) + 63u) & ~63ull;
    gIdxH2dW = dmaCarve(subBytes, &gIdxH2dWPhys, 64);
    gIdxH2dR = dmaCarve(subBytes, &gIdxH2dRPhys, 64);
    gIdxD2hW = dmaCarve(cplBytes, &gIdxD2hWPhys, 64);
    gIdxD2hR = dmaCarve(cplBytes, &gIdxD2hRPhys, 64);
    if (!gIdxH2dW || !gIdxH2dR || !gIdxD2hW || !gIdxD2hR) return false;

    ri.h2d_w_idx_hostaddr = {static_cast<uint32_t>(gIdxH2dWPhys & 0xffffffffu), static_cast<uint32_t>(gIdxH2dWPhys >> 32)};
    ri.h2d_r_idx_hostaddr = {static_cast<uint32_t>(gIdxH2dRPhys & 0xffffffffu), static_cast<uint32_t>(gIdxH2dRPhys >> 32)};
    ri.d2h_w_idx_hostaddr = {static_cast<uint32_t>(gIdxD2hWPhys & 0xffffffffu), static_cast<uint32_t>(gIdxD2hWPhys >> 32)};
    ri.d2h_r_idx_hostaddr = {static_cast<uint32_t>(gIdxD2hRPhys & 0xffffffffu), static_cast<uint32_t>(gIdxD2hRPhys >> 32)};
    tcmWriteBytes(gSh.ringInfoAddr + 20u, &ri.h2d_w_idx_hostaddr, 32u);
  }

  const uint16_t depths[5] = {kRingCtrlSubDepth, kRingRxPostDepth, kRingCtrlCplDepth, kRingTxCplDepth, kRingRxCplDepth};
  const uint16_t items[5] = {
    40u, 32u, 24u,
    static_cast<uint16_t>(gSh.version >= 7 ? 24u : 16u),
    static_cast<uint16_t>(gSh.version >= 7 ? 40u : 32u),
  };
  const uint32_t idxStep = gSh.dmaIdxSz ? gSh.dmaIdxSz : 4u;

  for (unsigned i = 0; i < 5; ++i) {
    MsgRing &r = gRings[i];
    memset(&r, 0, sizeof(r));
    r.depth = depths[i];
    r.itemLen = items[i];
    r.buf = dmaCarve(static_cast<size_t>(r.depth) * r.itemLen, &r.phys, 64);
    if (!r.buf) return false;

    const uint32_t memOff = ri.ringmem + i * 16u;
    tcmWrite16(memOff + 4, r.depth);
    tcmWrite16(memOff + 6, r.itemLen);
    tcmWrite32(memOff + 8, static_cast<uint32_t>(r.phys & 0xffffffffu));
    tcmWrite32(memOff + 12, static_cast<uint32_t>(r.phys >> 32));

    if (i < 2) {
      r.hostWPtr = gIdxH2dW ? (gIdxH2dW + i * idxStep) : nullptr;
      r.hostRPtr = gIdxH2dR ? (gIdxH2dR + i * idxStep) : nullptr;
      r.tcmWOff = ri.h2d_w_idx_ptr + i * idxStep;
      r.tcmROff = ri.h2d_r_idx_ptr + i * idxStep;
    } else {
      const unsigned ci = i - 2;
      r.hostWPtr = gIdxD2hW ? (gIdxD2hW + ci * idxStep) : nullptr;
      r.hostRPtr = gIdxD2hR ? (gIdxD2hR + ci * idxStep) : nullptr;
      r.tcmWOff = ri.d2h_w_idx_ptr + ci * idxStep;
      r.tcmROff = ri.d2h_r_idx_ptr + ci * idxStep;
    }
    writeRingIdx(r.hostWPtr, r.tcmWOff, 0);
    writeRingIdx(r.hostRPtr, r.tcmROff, 0);
  }

  // Flowring 0 (H2D index 2)
  memset(&gTxFlowRing, 0, sizeof(gTxFlowRing));
  gTxFlowRing.depth = kFlowRingDepth;
  gTxFlowRing.itemLen = 48u;
  gTxFlowRing.buf = dmaCarve(static_cast<size_t>(gTxFlowRing.depth) * gTxFlowRing.itemLen, &gTxFlowRing.phys, 64);
  if (!gTxFlowRing.buf) return false;
  gTxFlowRing.hostWPtr = gIdxH2dW ? (gIdxH2dW + 2u * idxStep) : nullptr;
  gTxFlowRing.hostRPtr = gIdxH2dR ? (gIdxH2dR + 2u * idxStep) : nullptr;
  gTxFlowRing.tcmWOff = ri.h2d_w_idx_ptr + 2u * idxStep;
  gTxFlowRing.tcmROff = ri.h2d_r_idx_ptr + 2u * idxStep;

  // IOCTL, Event, RX & TX DMA buffers
  gIoctlReqVirt = dmaCarve(kIoctlBufSize, &gIoctlReqPhys, 64);
  if (!gIoctlReqVirt) return false;
  for (unsigned i = 0; i < kNumIoctlRespBufs; ++i) {
    gIoctlRespVirt[i] = dmaCarve(kIoctlBufSize, &gIoctlRespPhys[i], 64);
    if (!gIoctlRespVirt[i]) return false;
  }
  for (unsigned i = 0; i < kNumEventBufs; ++i) {
    gEventVirt[i] = dmaCarve(kEventBufSize, &gEventPhys[i], 64);
    if (!gEventVirt[i]) return false;
  }
  for (unsigned i = 0; i < kNumRxDataBufs; ++i) {
    gRxVirt[i] = dmaCarve(kPktBufSize, &gRxPhys[i], 64);
    if (!gRxVirt[i]) return false;
  }
  for (unsigned i = 0; i < kNumTxDataBufs; ++i) {
    gTxVirt[i] = dmaCarve(kPktBufSize, &gTxPhys[i], 64);
    if (!gTxVirt[i]) return false;
  }

  // Program scratch buffer & version-specific shared fields
  tcmWrite32(gSh.tcmAddr + 52, 8u);
  tcmWrite32(gSh.tcmAddr + 56, static_cast<uint32_t>(gScratchPhys & 0xffffffffu));
  tcmWrite32(gSh.tcmAddr + 60, static_cast<uint32_t>(gScratchPhys >> 32));
  if (gSh.version < 6) {
    tcmWrite32(gSh.tcmAddr + 64, 1024u);
    tcmWrite32(gSh.tcmAddr + 68, static_cast<uint32_t>(gRingUpdPhys & 0xffffffffu));
    tcmWrite32(gSh.tcmAddr + 72, static_cast<uint32_t>(gRingUpdPhys >> 32));
  } else {
    uint32_t hostCap = (gSh.version < 7 ? gSh.version : 7u) | kHostCapNoOobDw | kHostCapUrFwNoTrap;
    if (gSh.flags & kSharedHostRdyDb1) hostCap |= kHostCapEnableHostRdy;
    tcmWrite32(gSh.tcmAddr + 84, hostCap);
    printf("fydetab-wifi: wrote host_cap=%#x\n", hostCap);
  }

  dmaFlush(gDmaVirt, gDmaUsed);

  // Lock BAR0_WINDOW permanently on PCIe2 core for all doorbell / mailbox operations
  selectCore(gCorePcie2);
  wr32(gBar0, gReg->mailboxmask, 0u);  // polled mode: no PCIe MSI needed

  // Signal HOSTRDY before posting buffers (matches brcmf_pcie_preinit / dhd_prot_init)
  if (gSh.flags & kSharedHostRdyDb1) {
    wr32(gBar0, gReg->h2dMb1, 1u);
    IOSleep(5);
  }

  // Post initial IOCTL response, Event, and RX data buffers
  for (unsigned i = 0; i < kNumIoctlRespBufs; ++i) (void)postIoctlRespBuf(i);
  for (unsigned i = 0; i < kNumEventBufs; ++i) (void)postEventBuf(i);
  const unsigned rxToPost = gSh.maxRxBufPost < kNumRxDataBufs ? gSh.maxRxBufPost : kNumRxDataBufs;
  for (unsigned i = 0; i < rxToPost; ++i) (void)postRxDataBuf(i, false);
  writeRingIdx(gRings[1].hostWPtr, gRings[1].tcmWOff, gRings[1].wPtr);
  ringDoorbell();

  printf("fydetab-wifi: MsgBuf ready (dma=%zu/%zu KiB at phys=%#llx, rxpost=%u)\n",
         gDmaUsed >> 10, kDmaPoolBytes >> 10, (unsigned long long)gDmaPhys, rxToPost);
  return true;
}

bool dongleInit() {
  uint8_t buf[260];
  memset(buf, 0, sizeof(buf));
  int r = iovarGet("ver", buf, 256);
  if (r) {
    printf("fydetab-wifi: 'ver' ioctl failed (%d; d2h ctrl w=%u r=%u)\n",
           r, readRingIdx(gRings[2].hostWPtr, gRings[2].tcmWOff), gRings[2].rPtr);
    dumpFwConsole("ver-fail");
    return false;
  }
  buf[255] = 0;
  for (unsigned i = 0; buf[i]; ++i) if (buf[i] == '\n') buf[i] = ' ';
  printf("fydetab-wifi: firmware: %s\n", buf);

  r = iovarGet("cur_etheraddr", gMac, 6);
  printf("fydetab-wifi: MAC %02x:%02x:%02x:%02x:%02x:%02x (rc=%d)\n",
         gMac[0], gMac[1], gMac[2], gMac[3], gMac[4], gMac[5], r);

  uploadClmBlob();

  memset(buf, 0, sizeof(buf));
  if (!iovarGet("clmver", buf, 128)) {
    buf[127] = 0;
    for (unsigned i = 0; buf[i]; ++i) if (buf[i] == '\n') buf[i] = ' ';
    printf("fydetab-wifi: CLM: %s\n", buf);
  }

  uint8_t sv[4] = {};
  gScanV2 = (iovarGet("scan_ver", sv, 4) == 0);
  printf("fydetab-wifi: scan_ver=%u\n", gScanV2 ? 2u : 1u);

  (void)iovarSetInt("mpc", 0);
  (void)iovarSetInt("allmulti", 1);

  uint8_t mask[18] = {};
  (void)iovarGet("event_msgs", mask, sizeof(mask));
  static const uint8_t wanted[] = {kEvSetSsid, kEvJoin, kEvAuth, kEvDeauth, kEvDeauthInd, kEvAssoc,
                                   kEvDisassoc, kEvDisassocInd, kEvLink, kEvRoam, kEvPskSup, kEvIf, kEvEscanResult};
  for (uint8_t code : wanted) mask[code / 8] |= static_cast<uint8_t>(1u << (code % 8));
  (void)iovarSet("event_msgs", mask, sizeof(mask));

  (void)cmdSetInt(kCmdSetScanChannelTime, 40);
  (void)cmdSetInt(kCmdSetScanUnassocTime, 40);
  const int infraRc = cmdSetInt(kCmdSetInfra, 1);
  const int apRc = cmdSetInt(kCmdSetAp, 0);
  const int upRc = dcmd(kCmdUp, true, nullptr, 0, nullptr, 0);
  printf("fydetab-wifi: infra=%d ap=%d WLC_UP=%d\n", infraRc, apRc, upRc);
  dumpFwConsole("up");
  return upRc == 0;
}

void startNet() {
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) {
    printf("fydetab-wifi: preModLoad failed\n");
    return;
  }
  fydetab_wifi_net_static_init();
  const int r = OSMetaClass::postModLoad(handle);
  if (r) {
    printf("fydetab-wifi: postModLoad failed (%d)\n", r);
    return;
  }
  fydetab_wifi_net_start(gMac);
}

void stationMain() {
  if (!dongleInit()) return;
  gReady = true;
  setState(NW_STA_IDLE);
  IOLockLock(gLock);
  memcpy(gSt.mac, gMac, 6);
  IOLockUnlock(gLock);

  // Initial scan verifies 2.4/5 GHz RF immediately in FYDELOG2 and pre-warms BSS cache for wifid.
  scanOnce("boot scan");
  if (gLevel == 3) return;

  uint8_t ssid[32];
  char pass[65];
  unsigned ssidLen = 0, passLen = 0;
  unsigned useFile = 1;
  PE_parse_boot_argn("fydetab-wifi-join", &useFile, sizeof(useFile));
  const bool haveJoin = (gLevel >= 4) && (useFile == 1) && joinFile(ssid, &ssidLen, pass, &passLen);

  if (gLevel >= 5) startNet();

  uint64_t lastAlive = nowMs(), lastTry = 0, lastRssi = nowMs();
  unsigned tries = 0, spins = 0;
  for (;;) {
    bool busy = service();
    busy |= txPump();
    busy |= handleRequests();
    busy |= timers();

    const uint64_t now = nowMs();
    if (now - lastRssi > 15000 && !gConnecting) {
      refreshRssi();
      lastRssi = nowMs();
    }
    if (haveJoin && !gUserControl && now - lastTry > 30000 && !gConnecting) {
      IOLockLock(gLock);
      const bool up = gSt.state == NW_STA_UP;
      IOLockUnlock(gLock);
      if (!up && tries < 6) {
        lastTry = now;
        tries++;
        doConnect(ssid, ssidLen, nullptr, false, pass, passLen);
      }
    }
    if (busy) spins = 0;
    else idle(spins);

    if (now - lastAlive > 60000) {
      lastAlive = now;
      printf("fydetab-wifi: alive: link=%s flow=%u ioctl=%u ev=%u rx=%u/%u tx=%u/%u/%u\n",
             gLinkUp ? "up" : "down", static_cast<unsigned>(gFlowState),
             gStatIoctls, gStatEvents, gStatRxData, gRxDelivered,
             gStatTxPost, gStatTxCmplt, gTxFailed);
    }
  }
}

void workerMain(void *, wait_result_t) {
  if (!probePcieAndCores() || gLevel < 2) {
    thread_terminate(current_thread());
    return;
  }
  if (!downloadAndBootFirmware() || gLevel < 3) {
    thread_terminate(current_thread());
    return;
  }
  if (initMsgBufRings()) stationMain();
  thread_terminate(current_thread());
}

bool gStarted;

}  // namespace

// ---- nw_abi.h station interface for WifiNet.cpp ----
extern "C" {

void nw_wifi_set_events(const struct nw_wifi_events *ev) {
  if (ev) gEv = *ev;
  else memset(&gEv, 0, sizeof(gEv));
}

int nw_wifi_scan(const uint8_t *ssid, size_t len) {
  if (!gReady || !gLock || len > 32) return -1;
  IOLockLock(gLock);
  gReqSsidLen = ssid ? static_cast<unsigned>(len) : 0;
  memset(gReqSsid, 0, sizeof(gReqSsid));
  if (ssid && len) memcpy(gReqSsid, ssid, len);
  gReqScan = true;
  IOLockUnlock(gLock);
  return 0;
}

int nw_wifi_bss_count(void) {
  if (!gLock) return 0;
  IOLockLock(gLock);
  const int n = static_cast<int>(gBssCount);
  IOLockUnlock(gLock);
  return n;
}

int nw_wifi_bss_get(int i, struct nw_bss_info *out) {
  if (!gLock || !out || i < 0) return -1;
  int r = -1;
  IOLockLock(gLock);
  if (static_cast<unsigned>(i) < gBssCount) {
    *out = gBss[i].info;
    const uint64_t age = nowMs() - gBss[i].seenMs;
    out->age_ms = age > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(age);
    r = 0;
  }
  IOLockUnlock(gLock);
  return r;
}

int nw_wifi_connect(const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass, size_t plen) {
  if (!gReady || !gLock || !ssid || len == 0 || len > 32 || plen > 64 || (pass && plen && plen < 8)) return -1;
  IOLockLock(gLock);
  gUserControl = true;
  gReqSsidLen = static_cast<unsigned>(len);
  memset(gReqSsid, 0, sizeof(gReqSsid));
  memcpy(gReqSsid, ssid, len);
  gReqHasBssid = bssid != nullptr;
  if (bssid) memcpy(gReqBssid, bssid, 6);
  gReqPassLen = pass ? static_cast<unsigned>(plen) : 0;
  memset(gReqPass, 0, sizeof(gReqPass));
  if (pass && plen) memcpy(gReqPass, pass, plen);
  gReqConnect = true;
  IOLockUnlock(gLock);
  return 0;
}

void nw_wifi_disconnect(void) {
  if (!gLock) return;
  IOLockLock(gLock);
  gUserControl = true;
  gReqDisconnect = true;
  IOLockUnlock(gLock);
}

int nw_wifi_tx(const uint8_t *eth, size_t len) {
  if (!gReady || !gLock || !eth || len < 14 || len > kTxSlotBytes) return -1;
  return queueFrame(eth, static_cast<unsigned>(len)) ? 0 : -2;
}

void nw_wifi_status_get(struct nw_wifi_status *st) {
  if (!st) return;
  memset(st, 0, sizeof(*st));
  if (!gLock) return;
  IOLockLock(gLock);
  *st = gSt;
  IOLockUnlock(gLock);
  if (!gReady) st->state = NW_STA_OFF;
  else if (st->state == NW_STA_IDLE && gScanActive) st->state = NW_STA_SCANNING;
}

void nw_wifi_tx_reasons(char *text, int size) {
  if (!text || size <= 0) return;
  snprintf(text, static_cast<size_t>(size), "queued %u sent %u cpl %u fail %u drop %u, rx %u/%u",
           gTxQueued, gTxSent, gStatTxCmplt, gTxFailed, gTxDropped, gRxDelivered, gRxDropped);
}

void fydetab_wifi_start(void) {
  if (gStarted) return;
  gStarted = true;
  unsigned level = 5;
  PE_parse_boot_argn("fydetab-wifi", &level, sizeof(level));
  if (level == 0) {
    printf("fydetab-wifi: disabled by fydetab-wifi=0\n");
    return;
  }
  gLevel = level;
  gLock = IOLockAlloc();
  thread_t t = nullptr;
  if (kernel_thread_start(workerMain, nullptr, &t) == KERN_SUCCESS && t) {
    thread_set_thread_name(t, "fydetab-wifi");
    thread_deallocate(t);
  } else {
    printf("fydetab-wifi: failed to start worker thread\n");
  }
}

}  // extern "C"
