// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// FydetabUsb: Polled OHCI + Full-Speed Hub (GL852G 05e3:0610) + HID keyboard/touchpad driver
// for Fyde Innovations Fydetab Duo (RK3588S).
//
// Hardware topology (verified on live Fydetab Duo):
//   POGO_EN_SOC = GPIO0_D0 (0xFD8A0000, SWPORT_DR_H / SWPORT_DDR_H bit 8)
//   USB20_HOST1 = ehci1@fc880000 / ohci1@fc8c0000
//     -> Port 1: Genesys Logic GL852G 2-port Hub (05e3:0610)
//        -> Hub Port 1: SiGma Micro USB Keyboard + Touchpad (1c4f:007c, Low-Speed 1.5 Mbps)
//           If0: Boot Keyboard (8-byte report)
//           If1: System/Consumer/Touchpad Mouse (parsed from HID Report Descriptor)
//        -> Hub Port 2: Sunplus UVC Camera (1bcf:28c4, ignored)
//
// Why OHCI works cleanly with GL852G + Low-Speed 1c4f:007c:
//   uefi-fydetabduo may leave ehci1 running with CONFIGFLAG=1. We explicitly halt & reset EHCI
//   and clear CONFIGFLAG=0 so all root ports belong to companion OHCI (0xfc8c0000). On a Full-Speed
//   root port, GL852G enumerates as a standard USB 1.1 Full-Speed Hub (no TT required), and OHCI
//   hardware automatically emits PRE preambles for downstream Low-Speed endpoints (ED bit 13 S=1).
//
// Publishes reports into the native_usb_* mailbox consumed by NativeHidInput, and optionally echoes
// live folio keystrokes onto the kernel console / vc_mirror when boot-arg fydetab-usb-echo=1 is set.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

#include "MouseReport.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);

extern "C" {
volatile uint32_t native_usb_hid_reports = 0;
volatile uint32_t native_usb_kbd_seq = 0;
volatile uint8_t native_usb_kbd[8] = {};
volatile uint32_t native_usb_mouse_seq = 0;
volatile uint8_t native_usb_mouse[4] = {};
volatile int32_t native_usb_mouse_dx = 0;
volatile int32_t native_usb_mouse_dy = 0;
volatile int32_t native_usb_mouse_wheel = 0;
volatile uint32_t native_usb_mouse_wheel_total = 0;
volatile uint32_t native_usb_mouse_report_protocol = 0;
volatile uint32_t native_usb_consumer_seq = 0;
volatile uint8_t native_usb_consumer_bits = 0;
volatile uint32_t native_usb_mouse_head = 0;
volatile uint32_t native_usb_mouse_tail = 0;
volatile uint32_t native_usb_mouse_ring[fydetabusb::kMouseRingCap] = {};
volatile uint32_t native_usb_mouse_drops = 0;
}

namespace {

using fydetabusb::MouseLayout;
using fydetabusb::clamp8;
using fydetabusb::decodeIf1Consumer;
using fydetabusb::fieldValue;
using fydetabusb::mouseRingPush;
using fydetabusb::parseMouseLayout;

constexpr uint64_t kOhci0Phys = 0xfc840000ull;
constexpr uint64_t kOhci1Phys = 0xfc8c0000ull;
constexpr uint64_t kEhci0Phys = 0xfc800000ull;
constexpr uint64_t kEhci1Phys = 0xfc880000ull;
constexpr uint64_t kGpio0Phys = 0xfd8a0000ull;  // POGO_EN_SOC = GPIO0_D0

// ---- OHCI registers ----
constexpr uint32_t kRegCtl = 0x04, kRegCmd = 0x08, kRegIntSt = 0x0c, kRegIntDis = 0x14, kRegHcca = 0x18;
constexpr uint32_t kRegCtlHead = 0x20, kRegBulkHead = 0x28, kRegFmInt = 0x34, kRegPerStart = 0x40, kRegLsThr = 0x44;
constexpr uint32_t kRegRhA = 0x48, kRegRhSt = 0x50, kRegRhPort = 0x54;

constexpr uint32_t kCmdHcr = 1u << 0, kCmdClf = 1u << 1;
constexpr uint32_t kCtlCbsr = 3u << 0, kCtlPle = 1u << 2, kCtlCle = 1u << 4, kCtlHcfsShift = 6, kHcfsOperational = 2;
constexpr uint32_t kRhStLpsc = 1u << 16;
constexpr uint32_t kPortCcs = 1u << 0, kPortPes = 1u << 1, kPortPrs = 1u << 4, kPortPps = 1u << 8, kPortLsda = 1u << 9;
constexpr uint32_t kPortPrsc = 1u << 20;

constexpr uint32_t kEdSkip = 1u << 14, kEdHalt = 1u;
constexpr uint32_t kTdCcNew = 0xfu << 28, kTdDi = 7u << 21, kTdR = 1u << 18;
constexpr uint32_t kTdSetup = 0u << 19, kTdOut = 1u << 19, kTdIn = 2u << 19;
constexpr uint32_t kTdData0 = 2u << 24, kTdData1 = 3u << 24;

constexpr uint8_t kUsbReqGetStatus = 0, kUsbReqClearFeature = 1, kUsbReqSetFeature = 3;
constexpr uint8_t kUsbReqSetAddress = 5, kUsbReqGetDescriptor = 6, kUsbReqSetConfiguration = 9;
constexpr uint8_t kHidReqSetIdle = 0x0a, kHidReqSetProtocol = 0x0b;

// Hub port features (USB 2.0 Table 11-17)
constexpr uint16_t kHubPortReset = 4, kHubPortPower = 8;
constexpr uint16_t kHubCPortConn = 16, kHubCPortEnable = 17, kHubCPortSusp = 18, kHubCPortOc = 19, kHubCPortReset = 20;

// ---- 32-bit DMA pool (8 KiB per host) ----
constexpr uint32_t kPoolBytes = 0x2000;
constexpr uint32_t kOffHcca = 0x000;
constexpr uint32_t kOffCtrlEd = 0x100;
constexpr uint32_t kOffHidEd = 0x110;   // + 0x10 * hid (0 keyboard, 1 mouse/touchpad)
constexpr uint32_t kOffCtrlTd = 0x200;  // setup, data, status, dummy
constexpr uint32_t kOffHidTd = 0x240;   // + 0x30 * hid: 3-TD ring
constexpr uint32_t kOffSetup = 0x300;
constexpr uint32_t kOffData = 0x340;    // up to 512 bytes (0x340..0x540)
constexpr uint32_t kOffHidBuf = 0x600;  // + 0x30 * hid: three 16-byte buffers
constexpr uint32_t kDataMax = 512;

struct OhciEd {
  uint32_t flags, tailP, headP, nextEd;
};
struct OhciTd {
  uint32_t flags, cbp, nextTd, be;
};

struct HidDev {
  bool inUse = false;
  bool isMouse = false;
  bool isBootMouse = false;
  bool low = false;
  uint8_t devAddr = 0;
  uint8_t iface = 0, ep = 0, maxPacket = 8;
  uint16_t reportDescLen = 0;
  MouseLayout layout;
  unsigned cur = 0;
};

struct DmaPool {
  uint8_t *virt = nullptr;
  uint32_t bus = 0;
  IOMemoryDescriptor *mem = nullptr;
};

struct Host {
  volatile uint32_t *regs = nullptr;
  const char *name = nullptr;
  uint64_t ehciPhys = 0;
  DmaPool dma;
  bool started = false, enumerated = false;
  bool isHub = false;
  uint8_t hubAddr = 0, hubMps0 = 8, hubPorts = 0;
  uint8_t folioHubPort = 0;  // hub port holding active HID device (1..hubPorts), 0 if direct
  uint8_t nextHubAddr = 2;
  unsigned ports = 0;
  uint64_t lastTry = 0, lastHubCheck = 0;
  unsigned failures = 0, tries = 0, hubPortFailures = 0;
  HidDev hid[2];
};

Host gHost0, gHost1;
unsigned gMode = 0;
bool gEchoKeys = false;
uint8_t gLastKbd[8] = {};
uint32_t gPollFrames = 0, gPollReports = 0, gPollErrors = 0;

uint32_t rd(volatile uint32_t *p) { return *p; }
void wr(volatile uint32_t *p, uint32_t v) { *p = v; }
uint32_t rdr(Host *h, uint32_t off) { return h->regs[off / 4]; }
void wrr(Host *h, uint32_t off, uint32_t v) {
  h->regs[off / 4] = v;
  __asm__ volatile("dsb sy" ::: "memory");
}

void dmaFlush(volatile void *virt, size_t bytes) {
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
  const uintptr_t end = reinterpret_cast<uintptr_t>(virt) + bytes;
  __asm__ volatile("dsb sy" ::: "memory");
  for (uintptr_t address = reinterpret_cast<uintptr_t>(virt) & ~(line - 1); address < end; address += line)
    __asm__ volatile("dc civac, %0" ::"r"(address) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t bootArg(const char *name, uint32_t fallback) {
  uint32_t value = fallback;
  if (!PE_parse_boot_argn(name, &value, sizeof(value))) return fallback;
  return value;
}

uint64_t nowUs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

void delayUs(uint32_t us) {
  if (us >= 1000) {
    IOSleep((us + 999) / 1000);
    return;
  }
  const uint64_t until = nowUs() + us;
  while (nowUs() < until) {
  }
}

void bumpSeq(volatile uint32_t *seq) {
  __atomic_fetch_add(seq, 1, __ATOMIC_SEQ_CST);
  __asm__ volatile("dmb sy" ::: "memory");
}

void mmioWrite32(uint64_t phys, uint32_t value) {
  vm_offset_t mapped = ml_io_map(static_cast<vm_offset_t>(phys & ~0xfffull), 0x1000);
  if (!mapped) return;
  wr(reinterpret_cast<volatile uint32_t *>(mapped + (phys & 0xfff)), value);
  __asm__ volatile("dsb sy" ::: "memory");
}

volatile OhciEd *edAt(Host *h, uint32_t off) { return reinterpret_cast<volatile OhciEd *>(h->dma.virt + off); }
volatile OhciTd *tdAt(Host *h, uint32_t off) { return reinterpret_cast<volatile OhciTd *>(h->dma.virt + off); }
volatile uint8_t *bufAt(Host *h, uint32_t off) { return h->dma.virt + off; }
uint32_t busAt(Host *h, uint32_t off) { return h->dma.bus + off; }

uint32_t edFlags(uint8_t addr, uint8_t ep, uint32_t dir, bool low, uint16_t mps) {
  return (addr & 0x7fu) | ((ep & 0xfu) << 7) | (dir << 11) | (low ? (1u << 13) : 0) | (static_cast<uint32_t>(mps & 0x7ff) << 16);
}

// ---- Platform USB2 PHY + Fydetab Duo POGO_EN_SOC (GPIO0_D0) ----
void phyResume() {
  mmioWrite32(0xfd5d0008, 0x20000000);
  mmioWrite32(0xfd5d4008, 0x20000000);
  mmioWrite32(0xfd5d8008, 0x20000000);
  mmioWrite32(0xfd5dc008, 0x20000000);
  mmioWrite32(0xfd7f0a10, 0x07000700);
  mmioWrite32(0xfd7f0a10, 0x07000000);
}

void pogoPowerEnable() {
  vm_offset_t gpio0 = ml_io_map(static_cast<vm_offset_t>(kGpio0Phys), 0x100);
  if (!gpio0) {
    printf("fydetab-usb: GPIO0 map failed\n");
    return;
  }
  // GPIO0_PD0 = pin 24 -> bit 8 in SWPORT_DR_H (+0x04) and SWPORT_DDR_H (+0x0C), write-enable bit 24.
  volatile uint32_t *drH = reinterpret_cast<volatile uint32_t *>(gpio0 + 0x04);
  volatile uint32_t *ddrH = reinterpret_cast<volatile uint32_t *>(gpio0 + 0x0c);
  wr(drH, (1u << 24) | (1u << 8));
  wr(ddrH, (1u << 24) | (1u << 8));
  __asm__ volatile("dsb sy" ::: "memory");
  printf("fydetab-usb: POGO_EN_SOC GPIO0_D0 high (dr_h %#x ddr_h %#x)\n", rd(drH) & 0xffff, rd(ddrH) & 0xffff);
}

// Halt & reset EHCI and clear CONFIGFLAG=0 so companion OHCI owns all root ports (even if UEFI ran EhciDxe).
void releaseEhciToOhci(Host *h) {
  vm_offset_t virt = ml_io_map(static_cast<vm_offset_t>(h->ehciPhys), 0x1000);
  if (!virt) return;
  volatile uint8_t *cap = reinterpret_cast<volatile uint8_t *>(virt);
  const uint8_t capLen = cap[0];
  if (capLen < 0x10 || capLen > 0x80) return;
  volatile uint32_t *op = reinterpret_cast<volatile uint32_t *>(virt + capLen);
  const uint32_t hcs = rd(reinterpret_cast<volatile uint32_t *>(virt + 4));
  const uint32_t cmdBefore = rd(op + 0), cfBefore = rd(op + 0x10);

  if (gMode >= 2) {
    // 1. Stop EHCI schedule & clear RS bit.
    if (cmdBefore & 1u) {
      wr(op + 0, cmdBefore & ~0x31u);
      __asm__ volatile("dsb sy" ::: "memory");
      for (unsigned i = 0; i < 50; ++i) {
        if (rd(op + 1) & (1u << 12)) break;  // USBSTS.HCHalted
        delayUs(1000);
      }
    }
    // 2. Host Controller Reset (HCRESET) -> clears CONFIGFLAG to 0 automatically.
    wr(op + 0, 1u << 1);
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 50; ++i) {
      if (!(rd(op + 0) & (1u << 1))) break;
      delayUs(1000);
    }
    wr(op + 0x10, 0u);  // CONFIGFLAG = 0: route all ports to companion OHCI
    __asm__ volatile("dsb sy" ::: "memory");
    // Power port if PPC is set, preserving PortOwner (bit 13 = companion OHCI).
    for (unsigned p = 0; p < (hcs & 0xf) && p < 4; ++p) {
      volatile uint32_t *portsc = op + 0x11 + p;
      uint32_t v = rd(portsc);
      if (hcs & (1u << 4)) wr(portsc, (v & ~0x2au) | (1u << 12) | (1u << 13));
    }
    delayUs(20000);
  }
  printf("fydetab-usb: ehci%c released to ohci (cmd %#x->%#x cf %#x->%#x p0=%#x)\n",
         h->name[4], cmdBefore, rd(op + 0), cfBefore, rd(op + 0x10), rd(op + 0x11));
}

bool dmaAlloc(Host *h) {
  const uint64_t bouncePhys = 0x62000000ull + (h == &gHost1 ? 0x10000ull : 0);
  IOMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous,
      kPoolBytes, 0x00000000fffff000ULL);
  bool bounce = false;
  if (!mem) {
    mem = IOMemoryDescriptor::withPhysicalAddress(bouncePhys, kPoolBytes, kIODirectionInOut);
    bounce = mem != nullptr;
  }
  if (!mem) return false;
  if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
    mem->release();
    return false;
  }
  IOByteCount length = 0;
  const uint64_t bus = mem->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
  uint8_t *virt = nullptr;
  if (IOBufferMemoryDescriptor *buf = OSDynamicCast(IOBufferMemoryDescriptor, mem)) {
    virt = static_cast<uint8_t *>(buf->getBytesNoCopy());
  } else if (bus) {
    virt = reinterpret_cast<uint8_t *>(ml_io_map_wcomb(static_cast<vm_offset_t>(bus), kPoolBytes));
  }
  if (!virt || !bus || length < kPoolBytes || (bus & 0xff) || bus + kPoolBytes > (1ull << 32)) {
    mem->complete();
    mem->release();
    return false;
  }
  bzero(virt, kPoolBytes);
  dmaFlush(virt, kPoolBytes);
  h->dma.virt = virt;
  h->dma.bus = static_cast<uint32_t>(bus);
  h->dma.mem = mem;
  printf("fydetab-usb: %s dma pool bus %#llx (%s)\n", h->name, static_cast<unsigned long long>(bus), bounce ? "lower-bank bounce" : "kernel");
  return true;
}

bool mapHost(Host *h, uint64_t phys, uint64_t ehci, const char *name) {
  vm_offset_t virt = ml_io_map(static_cast<vm_offset_t>(phys), 0x1000);
  if (!virt) return false;
  h->regs = reinterpret_cast<volatile uint32_t *>(virt);
  h->name = name;
  h->ehciPhys = ehci;
  return true;
}

unsigned rhPorts(Host *h) {
  unsigned n = rdr(h, kRegRhA) & 0xff;
  return n > 15 ? 15 : n;
}

uint32_t portStatus(Host *h, unsigned port) { return rdr(h, kRegRhPort + 4 * port); }

void rhPower(Host *h) {
  const uint32_t a = rdr(h, kRegRhA);
  wrr(h, kRegRhSt, kRhStLpsc);
  for (unsigned p = 0; p < h->ports; ++p) wrr(h, kRegRhPort + 4 * p, kPortPps);
  delayUs(((a >> 24) & 0xff) * 2000 + 20000);
}

bool startController(Host *h) {
  const uint32_t fm = rdr(h, kRegFmInt);
  wrr(h, kRegCmd, kCmdHcr);
  bool done = false;
  for (unsigned i = 0; i < 100; ++i) {
    delayUs(100);
    if (!(rdr(h, kRegCmd) & kCmdHcr)) {
      done = true;
      break;
    }
  }
  if (!done) {
    printf("fydetab-usb: %s HCR reset failed\n", h->name);
    return false;
  }
  bzero(h->dma.virt, kPoolBytes);
  volatile OhciEd *ed = edAt(h, kOffCtrlEd);
  const uint32_t dummy = busAt(h, kOffCtrlTd + 0x30);
  ed->flags = kEdSkip;
  ed->tailP = dummy;
  ed->headP = dummy;
  ed->nextEd = 0;
  dmaFlush(h->dma.virt, kPoolBytes);
  wrr(h, kRegHcca, busAt(h, kOffHcca));
  wrr(h, kRegCtlHead, busAt(h, kOffCtrlEd));
  wrr(h, kRegBulkHead, 0);
  wrr(h, kRegIntDis, 0xffffffffu);
  wrr(h, kRegIntSt, 0xffffffffu);
  uint32_t fi = fm & 0x3fff;
  if (fi < 0x2000) fi = 0x2edf;
  const uint32_t fit = (rdr(h, kRegFmInt) & 0x80000000u) ^ 0x80000000u;
  wrr(h, kRegFmInt, fit | ((((fi - 210) * 6 / 7) & 0x7fffu) << 16) | fi);
  wrr(h, kRegPerStart, fi * 9 / 10);
  wrr(h, kRegLsThr, 0x628);
  wrr(h, kRegCtl, kCtlCbsr | kCtlPle | kCtlCle | (kHcfsOperational << kCtlHcfsShift));
  if (((rdr(h, kRegCtl) >> kCtlHcfsShift) & 3) != kHcfsOperational) return false;
  h->ports = rhPorts(h);
  rhPower(h);
  h->started = true;
  printf("fydetab-usb: %s operational (%u port(s), p0=%#x)\n", h->name, h->ports, portStatus(h, 0));
  return true;
}

bool rhResetPort(Host *h, unsigned port) {
  wrr(h, kRegRhPort + 4 * port, kPortPrs);
  uint32_t ps = 0;
  for (unsigned i = 0; i < 40; ++i) {
    delayUs(5000);
    ps = portStatus(h, port);
    if (ps & kPortPrsc) break;
  }
  wrr(h, kRegRhPort + 4 * port, kPortPrsc);
  delayUs(20000);
  ps = portStatus(h, port);
  if (!(ps & kPortPes)) {
    wrr(h, kRegRhPort + 4 * port, kPortPes);
    delayUs(10000);
    ps = portStatus(h, port);
  }
  return (ps & kPortPes) != 0;
}

// Explicit-target control transfer so we can address Hub (addr 1, FS) and child devices (addr 2+, LS/FS) cleanly.
bool ctrlTransferTo(Host *h, uint8_t devAddr, bool low, uint8_t mps0,
                    uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                    void *data, uint16_t length) {
  if (length > kDataMax) return false;
  const bool in = (bmRequestType & 0x80) != 0;
  volatile OhciEd *ed = edAt(h, kOffCtrlEd);
  volatile OhciTd *setup = tdAt(h, kOffCtrlTd), *dat = tdAt(h, kOffCtrlTd + 0x10),
                  *status = tdAt(h, kOffCtrlTd + 0x20), *dummy = tdAt(h, kOffCtrlTd + 0x30);
  const uint32_t setupBus = busAt(h, kOffCtrlTd), dataBus = busAt(h, kOffCtrlTd + 0x10),
                 statusBus = busAt(h, kOffCtrlTd + 0x20), dummyBus = busAt(h, kOffCtrlTd + 0x30);
  const uint32_t pktBus = busAt(h, kOffSetup), bufBus = busAt(h, kOffData);
  const uint32_t edf = edFlags(devAddr, 0, 0, low, mps0 ? mps0 : 8);

  ed->flags = edf | kEdSkip;
  dmaFlush(ed, sizeof(OhciEd));
  delayUs(3000);

  volatile uint8_t *pkt = bufAt(h, kOffSetup);
  pkt[0] = bmRequestType;
  pkt[1] = bRequest;
  pkt[2] = static_cast<uint8_t>(wValue);
  pkt[3] = static_cast<uint8_t>(wValue >> 8);
  pkt[4] = static_cast<uint8_t>(wIndex);
  pkt[5] = static_cast<uint8_t>(wIndex >> 8);
  pkt[6] = static_cast<uint8_t>(length);
  pkt[7] = static_cast<uint8_t>(length >> 8);

  setup->cbp = pktBus;
  setup->be = pktBus + 7;
  setup->nextTd = length ? dataBus : statusBus;
  setup->flags = kTdCcNew | kTdDi | kTdSetup | kTdData0;
  if (length) {
    volatile uint8_t *buf = bufAt(h, kOffData);
    if (!in)
      for (unsigned i = 0; i < length; ++i) buf[i] = static_cast<uint8_t *>(data)[i];
    else
      for (unsigned i = 0; i < length; ++i) buf[i] = 0;
    dat->cbp = bufBus;
    dat->be = bufBus + length - 1;
    dat->nextTd = statusBus;
    dat->flags = kTdCcNew | kTdDi | kTdData1 | (in ? (kTdIn | kTdR) : kTdOut);
  }
  status->cbp = 0;
  status->be = 0;
  status->nextTd = dummyBus;
  status->flags = kTdCcNew | kTdDi | kTdData1 | (in && length ? kTdOut : kTdIn);
  dummy->flags = 0;
  dummy->cbp = 0;
  dummy->be = 0;
  dummy->nextTd = 0;
  dmaFlush(h->dma.virt + kOffCtrlTd, 0x40);
  dmaFlush(h->dma.virt + kOffSetup, 0x260);

  ed->tailP = dummyBus;
  ed->headP = setupBus;
  ed->nextEd = 0;
  dmaFlush(ed, sizeof(OhciEd));
  ed->flags = edf;
  dmaFlush(ed, sizeof(OhciEd));
  wrr(h, kRegCmd, kCmdClf);

  bool done = false, halted = false;
  for (unsigned i = 0; i < 500; ++i) {
    delayUs(1000);
    dmaFlush(h->dma.virt + kOffCtrlTd, 0x40);
    dmaFlush(ed, sizeof(OhciEd));
    if ((status->flags >> 28) != 0xf) {
      done = true;
      break;
    }
    if (ed->headP & kEdHalt) {
      halted = true;
      break;
    }
  }
  const uint32_t ccSetup = setup->flags >> 28, ccData = length ? dat->flags >> 28 : 0, ccStatus = status->flags >> 28;
  wrr(h, kRegIntSt, rdr(h, kRegIntSt));
  // CC=0 (NoError) or CC=9 (DataUnderrun on short IN with R=1) are acceptable on data stage.
  const bool dataOk = !length || ccData == 0 || (in && ccData == 9);
  if (!done || ccSetup || !dataOk || ccStatus) {
    if (h->failures++ < 12)
      printf("fydetab-usb: %s addr %u ctl %#x/%#x failed (%s): cc %#x/%#x/%#x\n",
             h->name, devAddr, bmRequestType, bRequest, halted ? "halt" : done ? "cc" : "timeout", ccSetup, ccData, ccStatus);
    return false;
  }
  if (in && length) {
    dmaFlush(bufAt(h, kOffData), length);
    volatile uint8_t *buf = bufAt(h, kOffData);
    for (unsigned i = 0; i < length; ++i) static_cast<uint8_t *>(data)[i] = buf[i];
  }
  return true;
}

// ---- HID interrupt scheduling ----
void armTd(Host *h, unsigned hid, unsigned idx, unsigned next) {
  HidDev *d = &h->hid[hid];
  volatile OhciTd *t = tdAt(h, kOffHidTd + 0x30 * hid + 0x10 * idx);
  const uint32_t buf = busAt(h, kOffHidBuf + 0x30 * hid + 0x10 * idx);
  for (unsigned i = 0; i < 16; ++i) bufAt(h, kOffHidBuf + 0x30 * hid + 0x10 * idx)[i] = 0;
  t->cbp = buf;
  t->be = buf + d->maxPacket - 1;
  t->nextTd = busAt(h, kOffHidTd + 0x30 * hid + 0x10 * next);
  t->flags = kTdCcNew | kTdDi | kTdR | kTdIn;
  dmaFlush(t, sizeof(OhciTd));
  dmaFlush(bufAt(h, kOffHidBuf + 0x30 * hid + 0x10 * idx), 16);
}

void scheduleHid(Host *h, unsigned hid) {
  HidDev *d = &h->hid[hid];
  volatile OhciEd *ed = edAt(h, kOffHidEd + 0x10 * hid);
  const uint32_t flags = edFlags(d->devAddr, d->ep, 2, d->low, d->maxPacket);
  ed->flags = flags | kEdSkip;
  ed->tailP = busAt(h, kOffHidTd + 0x30 * hid + 0x10);
  ed->headP = busAt(h, kOffHidTd + 0x30 * hid);
  ed->nextEd = 0;
  d->cur = 0;
  armTd(h, hid, 0, 1);
  dmaFlush(ed, sizeof(OhciEd));
  ed->flags = flags;
  dmaFlush(ed, sizeof(OhciEd));
  d->inUse = true;
}

void linkPeriodic(Host *h) {
  volatile uint32_t *table = reinterpret_cast<volatile uint32_t *>(h->dma.virt + kOffHcca);
  // Schedule Low-Speed HID endpoints at 8 ms intervals (matching USB HID bInterval=10ms) and stagger
  // keyboard vs mouse onto disjoint frames (0,8,16,24 vs 4,12,20,28) so GL852G never sees 1 kHz
  // Low-Speed saturation or EOF2 babble (which makes a USB 2.0 hub disable the port: st=0x301).
  edAt(h, kOffHidEd)->nextEd = 0;
  edAt(h, kOffHidEd + 0x10)->nextEd = 0;
  dmaFlush(h->dma.virt + kOffHidEd, 0x20);
  const uint32_t kbdEd = h->hid[0].inUse ? busAt(h, kOffHidEd) : 0;
  const uint32_t mouseEd = h->hid[1].inUse ? busAt(h, kOffHidEd + 0x10) : 0;
  for (unsigned i = 0; i < 32; ++i) {
    if ((i & 7) == 0) table[i] = kbdEd;
    else if ((i & 7) == 4) table[i] = mouseEd;
    else table[i] = 0;
  }
  dmaFlush(table, 128);
}

// Human-readable USB HID usage decoder for Phase 2 vc_mirror verification.
const char *hidKeyName(uint8_t usage, bool shift) {
  static char single[2] = {};
  if (usage >= 0x04 && usage <= 0x1d) {
    single[0] = static_cast<char>((shift ? 'A' : 'a') + (usage - 0x04));
    return single;
  }
  if (usage >= 0x1e && usage <= 0x27) {
    static const char kNum[] = "1234567890";
    static const char kShf[] = "!@#$%^&*()";
    single[0] = (shift ? kShf : kNum)[usage - 0x1e];
    return single;
  }
  switch (usage) {
    case 0x28: return "Enter";
    case 0x29: return "Esc";
    case 0x2a: return "Bksp";
    case 0x2b: return "Tab";
    case 0x2c: return "Space";
    case 0x2d: return shift ? "_" : "-";
    case 0x2e: return shift ? "+" : "=";
    case 0x4f: return "Right";
    case 0x50: return "Left";
    case 0x51: return "Down";
    case 0x52: return "Up";
    default: return nullptr;
  }
}

void echoKeyboardReport(const uint8_t *data) {
  if (!gEchoKeys) return;
  const bool shift = (data[0] & 0x22) != 0;
  for (unsigned i = 2; i < 8; ++i) {
    const uint8_t key = data[i];
    if (!key) continue;
    bool wasDown = false;
    for (unsigned j = 2; j < 8; ++j)
      if (gLastKbd[j] == key) wasDown = true;
    if (!wasDown) {
      const char *name = hidKeyName(key, shift);
      if (name) printf("fydetab-usb: key [%s] (usage %#x mod %#x)\n", name, key, data[0]);
      else printf("fydetab-usb: key usage %#x mod %#x\n", key, data[0]);
    }
  }
  for (unsigned i = 0; i < 8; ++i) gLastKbd[i] = data[i];
}

void publishReport(HidDev *d, const uint8_t *data) {
  static uint8_t sLastMouseButtons = 0;
  static unsigned sMouseBtnLogs = 0;
  if (d->isMouse && d->layout.valid) {
    const MouseLayout &l = d->layout;
    const unsigned skip = l.hasId ? 1 : 0;
    if (l.hasId && data[0] != l.reportId) {
      // Composite HID If1 on 1c4f:007c also carries System Control (rid=1) and Consumer Control (rid=2,
      // 24-bit bitmap) for top-row folio keys (home, power/lock, volume up/down).
      static unsigned consumerLog = 0;
      const uint8_t rid = data[0];
      const uint8_t bits = decodeIf1Consumer(rid, data, d->maxPacket);
      if (consumerLog++ < 24) {
        printf("fydetab-usb: if1 consumer rid=%u bits=%#x raw=%02x %02x %02x %02x\n",
               rid, bits, data[0], data[1], data[2], data[3]);
      }
      native_usb_consumer_bits = bits;
      bumpSeq(&native_usb_consumer_seq);
      bumpSeq(&native_usb_hid_reports);
      return;
    }
    const unsigned length = (d->maxPacket > skip ? d->maxPacket - skip : 0);
    const int32_t buttons = fieldValue(data + skip, length, l.buttons), dx = fieldValue(data + skip, length, l.x),
                  dy = fieldValue(data + skip, length, l.y), wheel = fieldValue(data + skip, length, l.wheel);
    const uint8_t btn = static_cast<uint8_t>(buttons & 7);
    const int8_t dx8 = clamp8(dx), dy8 = clamp8(dy), wh8 = clamp8(wheel);
    const bool btnEdge = (btn != sLastMouseButtons);
    if (btnEdge) {
      if (sMouseBtnLogs++ < 24) {
        printf("fydetab-usb: mouse btn %#x->%#x raw=%02x %02x %02x %02x %02x %02x\n",
               sLastMouseButtons, btn, data[0], data[1], data[2], data[3], data[4], data[5]);
      }
      sLastMouseButtons = btn;
    }
    if (!mouseRingPush(native_usb_mouse_ring, &native_usb_mouse_head, &native_usb_mouse_tail,
                       btn, dx8, dy8, wh8, btnEdge)) {
      __atomic_fetch_add(&native_usb_mouse_drops, 1u, __ATOMIC_RELAXED);
    }
    native_usb_mouse[0] = btn;
    native_usb_mouse[1] = static_cast<uint8_t>(dx8);
    native_usb_mouse[2] = static_cast<uint8_t>(dy8);
    native_usb_mouse[3] = static_cast<uint8_t>(wh8);
    __atomic_fetch_add(&native_usb_mouse_dx, dx, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_usb_mouse_dy, dy, __ATOMIC_RELAXED);
    if (wheel) {
      __atomic_fetch_add(&native_usb_mouse_wheel, wheel, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_usb_mouse_wheel_total, static_cast<uint32_t>(wheel < 0 ? -wheel : wheel), __ATOMIC_RELAXED);
    }
    bumpSeq(&native_usb_mouse_seq);
  } else if (d->isMouse) {
    const uint8_t btn = (d->maxPacket > 0) ? static_cast<uint8_t>(data[0] & 7) : 0;
    const int8_t dx8 = (d->maxPacket > 1) ? static_cast<int8_t>(data[1]) : 0;
    const int8_t dy8 = (d->maxPacket > 2) ? static_cast<int8_t>(data[2]) : 0;
    const int8_t wh8 = (d->maxPacket > 3) ? static_cast<int8_t>(data[3]) : 0;
    const bool btnEdge = (btn != sLastMouseButtons);
    if (btnEdge) {
      if (sMouseBtnLogs++ < 24) {
        printf("fydetab-usb: boot-mouse btn %#x->%#x raw=%02x %02x %02x %02x\n",
               sLastMouseButtons, btn, data[0], data[1], data[2], data[3]);
      }
      sLastMouseButtons = btn;
    }
    if (!mouseRingPush(native_usb_mouse_ring, &native_usb_mouse_head, &native_usb_mouse_tail,
                       btn, dx8, dy8, wh8, btnEdge)) {
      __atomic_fetch_add(&native_usb_mouse_drops, 1u, __ATOMIC_RELAXED);
    }
    for (unsigned i = 0; i < 4; ++i) native_usb_mouse[i] = i < d->maxPacket ? data[i] : 0;
    if (d->maxPacket > 2) {
      __atomic_fetch_add(&native_usb_mouse_dx, static_cast<int32_t>(dx8), __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_usb_mouse_dy, static_cast<int32_t>(dy8), __ATOMIC_RELAXED);
      if (d->maxPacket > 3 && wh8) {
        __atomic_fetch_add(&native_usb_mouse_wheel, static_cast<int32_t>(wh8), __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_usb_mouse_wheel_total,
                           static_cast<uint32_t>(wh8 < 0 ? -static_cast<int32_t>(wh8) : static_cast<int32_t>(wh8)),
                           __ATOMIC_RELAXED);
      }
    }
    bumpSeq(&native_usb_mouse_seq);
  } else {
    for (unsigned i = 0; i < 8; ++i) native_usb_kbd[i] = data[i];
    echoKeyboardReport(data);
    bumpSeq(&native_usb_kbd_seq);
  }
  bumpSeq(&native_usb_hid_reports);
}

void serviceHid(Host *h, unsigned hid) {
  HidDev *d = &h->hid[hid];
  if (!d->inUse) return;
  volatile OhciTd *t = tdAt(h, kOffHidTd + 0x30 * hid + 0x10 * d->cur);
  dmaFlush(t, sizeof(OhciTd));
  const uint32_t cc = t->flags >> 28;
  if (cc == 0xf) return;
  const unsigned nxt = (d->cur + 1) % 3, nn = (d->cur + 2) % 3;
  volatile OhciEd *ed = edAt(h, kOffHidEd + 0x10 * hid);
  const bool ok = (cc == 0 || cc == 9);  // NoError or short packet (DataUnderrun with R=1)
  if (ok) {
    uint8_t report[16];
    volatile uint8_t *buf = bufAt(h, kOffHidBuf + 0x30 * hid + 0x10 * d->cur);
    dmaFlush(buf, 16);
    for (unsigned i = 0; i < 16; ++i) report[i] = buf[i];
    publishReport(d, report);
    ++gPollReports;
  } else {
    if (gPollErrors++ < 12) printf("fydetab-usb: %s hid %u error cc=%#x\n", h->name, hid, cc);
  }
  // Always prepare the next TD BEFORE exposing it to OHCI (and preserve ED toggleCarry bit 1 on error recovery).
  armTd(h, hid, nxt, nn);
  if (!ok) {
    dmaFlush(ed, sizeof(OhciEd));
    const uint32_t carry = ed->headP & 2u;
    ed->headP = busAt(h, kOffHidTd + 0x30 * hid + 0x10 * nxt) | carry;
  }
  ed->tailP = busAt(h, kOffHidTd + 0x30 * hid + 0x10 * nn);
  dmaFlush(ed, sizeof(OhciEd));
  d->cur = nxt;
}

// Parse HID interfaces from a USB configuration descriptor.
// Keyboard: Class 3, SubClass 1, Protocol 1 (boot keyboard).
// Mouse/touchpad: Class 3, SubClass 1, Protocol 2 (boot mouse) OR a non-keyboard HID interface
// (e.g., 1c4f:007c If1 which carries System/Consumer/Mouse with Report ID 3).
bool parseHidInterfaces(const uint8_t *cfg, unsigned total, HidDev *kbdOut, bool *haveKbd, HidDev *mouseOut, bool *haveMouse) {
  *haveKbd = false;
  *haveMouse = false;
  unsigned off = 0;
  bool inHid = false;
  uint8_t iface = 0, sub = 0, proto = 0;
  uint16_t reportDescLen = 0;
  while (off + 2 <= total) {
    const uint8_t len = cfg[off];
    if (!len || off + len > total) break;
    const uint8_t type = cfg[off + 1];
    if (type == 4 && len >= 9) {
      inHid = (cfg[off + 5] == 3 && cfg[off + 3] == 0);  // HID class, alt setting 0
      iface = cfg[off + 2];
      sub = cfg[off + 6];
      proto = cfg[off + 7];
      reportDescLen = 0;
    } else if (type == 0x21 && inHid && len >= 9 && cfg[off + 6] == 0x22) {
      reportDescLen = static_cast<uint16_t>(cfg[off + 7] | (cfg[off + 8] << 8));
    } else if (type == 5 && inHid && len >= 7 && (cfg[off + 2] & 0x80) && (cfg[off + 3] & 3) == 3) {
      const uint8_t ep = cfg[off + 2] & 0x0f;
      uint8_t mps = static_cast<uint8_t>((cfg[off + 4] | (cfg[off + 5] << 8)) & 0x7ff);
      if (mps > 16) mps = 16;
      if (sub == 1 && proto == 1 && !*haveKbd) {
        *kbdOut = HidDev{};
        kbdOut->isMouse = false;
        kbdOut->iface = iface;
        kbdOut->ep = ep;
        kbdOut->maxPacket = mps ? mps : 8;
        kbdOut->reportDescLen = reportDescLen;
        *haveKbd = true;
      } else if (!*haveMouse && ((sub == 1 && proto == 2) || (sub == 0 && proto == 0))) {
        *mouseOut = HidDev{};
        mouseOut->isMouse = true;
        mouseOut->isBootMouse = (sub == 1 && proto == 2);
        mouseOut->iface = iface;
        mouseOut->ep = ep;
        mouseOut->maxPacket = mps ? mps : 8;
        mouseOut->reportDescLen = reportDescLen;
        *haveMouse = true;
      }
      inHid = false;
    }
    off += len;
  }
  return *haveKbd || *haveMouse;
}

void teardownHidOnly(Host *h) {
  for (unsigned i = 0; i < 2; ++i) {
    if (h->hid[i].inUse) edAt(h, kOffHidEd + 0x10 * i)->flags = edAt(h, kOffHidEd + 0x10 * i)->flags | kEdSkip;
    h->hid[i].inUse = false;
  }
  volatile uint32_t *table = reinterpret_cast<volatile uint32_t *>(h->dma.virt + kOffHcca);
  for (unsigned i = 0; i < 32; ++i) table[i] = 0;
  dmaFlush(h->dma.virt, kOffCtrlEd);
  dmaFlush(h->dma.virt + kOffHidEd, 0x20);
  delayUs(3000);
  h->folioHubPort = 0;
}

void teardown(Host *h) {
  teardownHidOnly(h);
  h->enumerated = false;
  h->isHub = false;
  h->hubAddr = 0;
  h->hubPorts = 0;
  h->hubPortFailures = 0;
  printf("fydetab-usb: %s detached\n", h->name);
}

bool bindHidDevice(Host *h, uint8_t devAddr, bool low, uint8_t mps0) {
  uint8_t cfg[kDataMax] = {};
  if (!ctrlTransferTo(h, devAddr, low, mps0, 0x80, kUsbReqGetDescriptor, 0x0200, 0, cfg, 9)) return false;
  unsigned total = cfg[2] | (cfg[3] << 8);
  if (total > kDataMax) total = kDataMax;
  if (total > 9 && !ctrlTransferTo(h, devAddr, low, mps0, 0x80, kUsbReqGetDescriptor, 0x0200, 0, cfg, static_cast<uint16_t>(total)))
    return false;

  HidDev kbd, mouse;
  bool haveKbd = false, haveMouse = false;
  if (!parseHidInterfaces(cfg, total, &kbd, &haveKbd, &mouse, &haveMouse)) return false;

  printf("fydetab-usb: %s addr %u: cfg %uB kbd=%d(if%u/ep%u) mouse=%d(if%u/ep%u/rdesc=%u)\n",
         h->name, devAddr, total, haveKbd, kbd.iface, kbd.ep, haveMouse, mouse.iface, mouse.ep, mouse.reportDescLen);
  if (gMode < 4) return true;

  if (!ctrlTransferTo(h, devAddr, low, mps0, 0x00, kUsbReqSetConfiguration, cfg[5], 0, nullptr, 0)) return false;
  if (haveKbd) {
    kbd.devAddr = devAddr;
    kbd.low = low;
    ctrlTransferTo(h, devAddr, low, mps0, 0x21, kHidReqSetProtocol, 0, kbd.iface, nullptr, 0);
    ctrlTransferTo(h, devAddr, low, mps0, 0x21, kHidReqSetIdle, 0, kbd.iface, nullptr, 0);
  }
  if (haveMouse) {
    mouse.devAddr = devAddr;
    mouse.low = low;
    bool report = false;
    if (mouse.reportDescLen) {
      uint8_t desc[kDataMax] = {};
      const unsigned want = mouse.reportDescLen > kDataMax ? kDataMax : mouse.reportDescLen;
      if (ctrlTransferTo(h, devAddr, low, mps0, 0x81, kUsbReqGetDescriptor, 0x2200, mouse.iface, desc, static_cast<uint16_t>(want))) {
        MouseLayout layout;
        if (parseMouseLayout(desc, want, &layout) && layout.length <= mouse.maxPacket) {
          mouse.layout = layout;
          report = true;
          printf("fydetab-usb: %s addr %u: mouse report id=%d len=%u x@%d/%u y@%d/%u\n",
                 h->name, devAddr, layout.hasId ? layout.reportId : -1, layout.length,
                 layout.x.bit, layout.x.size, layout.y.bit, layout.y.size);
        }
      }
    }
    // Only bind a generic (non-boot) HID interface if its report descriptor actually contains X/Y pointer fields.
    if (!report && !mouse.isBootMouse) {
      haveMouse = false;
    } else {
      ctrlTransferTo(h, devAddr, low, mps0, 0x21, kHidReqSetProtocol, report ? 1 : 0, mouse.iface, nullptr, 0);
      ctrlTransferTo(h, devAddr, low, mps0, 0x21, kHidReqSetIdle, 0, mouse.iface, nullptr, 0);
      native_usb_mouse_report_protocol = report ? 1 : 0;
    }
  }
  if (gMode < 5) return true;
  if (haveKbd) {
    h->hid[0] = kbd;
    scheduleHid(h, 0);
  }
  if (haveMouse) {
    h->hid[1] = mouse;
    scheduleHid(h, 1);
  }
  linkPeriodic(h);
  printf("fydetab-usb: %s addr %u: HID polling active (kbd=%d mouse=%d)\n", h->name, devAddr, haveKbd, haveMouse);
  return true;
}

bool hubPortStatus(Host *h, unsigned port, uint16_t *status, uint16_t *change) {
  uint8_t b[4] = {};
  if (!ctrlTransferTo(h, h->hubAddr, false, h->hubMps0, 0xa3, kUsbReqGetStatus, 0, static_cast<uint16_t>(port), b, 4)) return false;
  *status = static_cast<uint16_t>(b[0] | (b[1] << 8));
  *change = static_cast<uint16_t>(b[2] | (b[3] << 8));
  return true;
}

void clearHubPortChanges(Host *h, unsigned p, uint16_t ch) {
  static const uint16_t kChFeat[5] = {kHubCPortConn, kHubCPortEnable, kHubCPortSusp, kHubCPortOc, kHubCPortReset};
  for (unsigned b = 0; b < 5; ++b)
    if (ch & (1u << b)) ctrlTransferTo(h, h->hubAddr, false, h->hubMps0, 0x23, kUsbReqClearFeature, kChFeat[b], static_cast<uint16_t>(p), nullptr, 0);
}

// Scan hub ports without resetting the hub itself. Keeps GL852G powered and stable so low-speed 1c4f:007c
// is never power-cycled every 2s, and stops scanning once HID is bound (avoids disturbing port 1 by resetting camera port 2).
bool scanHubPorts(Host *h) {
  for (unsigned p = 1; p <= h->hubPorts; ++p) {
    uint16_t st = 0, ch = 0;
    if (!hubPortStatus(h, p, &st, &ch)) continue;
    clearHubPortChanges(h, p, ch);
    if (!(st & 1)) continue;  // not connected

    // Retry PORT_RESET up to 3 times with generous recovery (1c4f:007c low-speed MCU can need >100 ms).
    bool portEnabled = false;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
      delayUs(attempt == 0 ? 150000 : 250000);
      if (!ctrlTransferTo(h, h->hubAddr, false, h->hubMps0, 0x23, kUsbReqSetFeature, kHubPortReset, static_cast<uint16_t>(p), nullptr, 0))
        continue;
      bool rstDone = false;
      for (unsigned i = 0; i < 40; ++i) {
        delayUs(10000);
        if (!hubPortStatus(h, p, &st, &ch)) break;
        if ((ch & (1u << 4)) || !(st & (1u << 4))) {
          rstDone = true;
          break;
        }
      }
      clearHubPortChanges(h, p, ch | (1u << 4));
      delayUs(50000);  // generous USB 2.0 reset recovery for low-speed keyboard
      if (rstDone && hubPortStatus(h, p, &st, &ch)) {
        clearHubPortChanges(h, p, ch);
        if ((st & 3) == 3) {
          portEnabled = true;
          break;
        }
      }
    }
    if (!portEnabled) {
      if (h->hubPortFailures++ < 5)
        printf("fydetab-usb: %s hub port %u reset failed (st=%#x ch=%#x)\n", h->name, p, st, ch);
      continue;
    }

    const bool childLow = (st & 0x0200) != 0;
    uint8_t d8[8] = {};
    if (!ctrlTransferTo(h, 0, childLow, 8, 0x80, kUsbReqGetDescriptor, 0x0100, 0, d8, 8)) continue;
    const uint8_t childMps0 = d8[7] ? d8[7] : 8;
    uint8_t childAddr = h->nextHubAddr++;
    if (h->nextHubAddr > 120) h->nextHubAddr = 2;
    if (!ctrlTransferTo(h, 0, childLow, childMps0, 0x00, kUsbReqSetAddress, childAddr, 0, nullptr, 0)) continue;
    delayUs(20000);
    uint8_t dev[18] = {};
    if (!ctrlTransferTo(h, childAddr, childLow, childMps0, 0x80, kUsbReqGetDescriptor, 0x0100, 0, dev, 18)) continue;
    const uint16_t vid = static_cast<uint16_t>(dev[8] | (dev[9] << 8));
    const uint16_t pid = static_cast<uint16_t>(dev[10] | (dev[11] << 8));
    printf("fydetab-usb: %s hub port %u (%s): %04x:%04x cls=%u mps0=%u addr=%u\n",
           h->name, p, childLow ? "low" : "full", vid, pid, dev[4], childMps0, childAddr);
    if (gMode >= 3 && bindHidDevice(h, childAddr, childLow, childMps0)) {
      h->folioHubPort = static_cast<uint8_t>(p);
      h->hubPortFailures = 0;
      // Clear any residual hub change bits left from enumeration so pollHost does not false-trigger detach.
      if (hubPortStatus(h, p, &st, &ch)) clearHubPortChanges(h, p, ch);
      return true;  // Done: do not disturb folio port by resetting unrelated ports (e.g. camera on port 2).
    }
  }
  return false;
}

bool enumerateHub(Host *h, uint8_t hubAddr, uint8_t hubMps0) {
  uint8_t cfg[64] = {};
  if (!ctrlTransferTo(h, hubAddr, false, hubMps0, 0x80, kUsbReqGetDescriptor, 0x0200, 0, cfg, 9)) return false;
  if (!ctrlTransferTo(h, hubAddr, false, hubMps0, 0x00, kUsbReqSetConfiguration, cfg[5], 0, nullptr, 0)) return false;

  uint8_t hdesc[16] = {};
  if (!ctrlTransferTo(h, hubAddr, false, hubMps0, 0xa0, kUsbReqGetDescriptor, 0x2900, 0, hdesc, 9)) return false;
  unsigned nPorts = hdesc[2];
  if (!nPorts) return false;
  if (nPorts > 8) nPorts = 8;
  const unsigned pwrGoodMs = hdesc[5] * 2u;

  h->isHub = true;
  h->hubAddr = hubAddr;
  h->hubMps0 = hubMps0;
  h->hubPorts = static_cast<uint8_t>(nPorts);
  h->nextHubAddr = hubAddr + 1;
  printf("fydetab-usb: %s hub addr %u: %u ports, pwrGood %u ms\n", h->name, hubAddr, nPorts, pwrGoodMs);

  for (unsigned p = 1; p <= nPorts; ++p)
    ctrlTransferTo(h, hubAddr, false, hubMps0, 0x23, kUsbReqSetFeature, kHubPortPower, static_cast<uint16_t>(p), nullptr, 0);
  delayUs((pwrGoodMs + 250) * 1000);  // give folio keyboard MCU time to boot after port power

  (void)scanHubPorts(h);
  return true;  // Keep hub alive permanently; pollHost rescans hub ports without resetting the hub!
}

bool enumerateRoot(Host *h, unsigned port) {
  delayUs(150000);
  if (!(portStatus(h, port) & kPortCcs)) return false;
  const bool rootLow = (portStatus(h, port) & kPortLsda) != 0;
  if (!rhResetPort(h, port)) {
    printf("fydetab-usb: %s port %u reset failed (ps=%#x)\n", h->name, port, portStatus(h, port));
    return false;
  }
  uint8_t d8[8] = {};
  if (!ctrlTransferTo(h, 0, rootLow, 8, 0x80, kUsbReqGetDescriptor, 0x0100, 0, d8, 8)) return false;
  const uint8_t mps0 = d8[7] ? d8[7] : 8;
  if (!ctrlTransferTo(h, 0, rootLow, mps0, 0x00, kUsbReqSetAddress, 1, 0, nullptr, 0)) return false;
  delayUs(10000);
  uint8_t dev[18] = {};
  if (!ctrlTransferTo(h, 1, rootLow, mps0, 0x80, kUsbReqGetDescriptor, 0x0100, 0, dev, 18)) return false;
  const uint16_t vid = static_cast<uint16_t>(dev[8] | (dev[9] << 8));
  const uint16_t pid = static_cast<uint16_t>(dev[10] | (dev[11] << 8));
  printf("fydetab-usb: %s root (%s): %04x:%04x cls=%u mps0=%u\n",
         h->name, rootLow ? "low" : "full", vid, pid, dev[4], mps0);

  if (dev[4] == 9) {
    if (!enumerateHub(h, 1, mps0)) return false;
    h->enumerated = true;
    h->lastHubCheck = nowUs();
    return true;
  }
  if (gMode < 3) {
    h->enumerated = true;
    return true;
  }
  if (!bindHidDevice(h, 1, rootLow, mps0)) return false;
  h->enumerated = true;
  return true;
}

void pollHost(Host *h) {
  if (!h->started || !h->ports) return;
  const uint32_t ps = portStatus(h, 0);
  if (h->enumerated) {
    if (!(ps & kPortCcs)) {
      teardown(h);
      return;
    }
    serviceHid(h, 0);
    serviceHid(h, 1);
    // Keep GL852G hub alive; check folio port health or scan for newly attached folio without resetting the hub.
    if (h->isHub) {
      const uint64_t now = nowUs();
      if (h->folioHubPort) {
        if (now - h->lastHubCheck >= 2000000) {
          h->lastHubCheck = now;
          uint16_t st = 0, ch = 0;
          if (!hubPortStatus(h, h->folioHubPort, &st, &ch) || (st & 3) != 3) {
            printf("fydetab-usb: %s hub port %u detached (st=%#x ch=%#x), rescanning port\n",
                   h->name, h->folioHubPort, st, ch);
            teardownHidOnly(h);
          } else if (ch) {
            clearHubPortChanges(h, h->folioHubPort, ch);
          }
        }
      } else if (now - h->lastHubCheck >= 3000000) {
        h->lastHubCheck = now;
        (void)scanHubPorts(h);
      }
    }
    return;
  }
  if (!(ps & kPortCcs)) {
    h->failures = 0;
    h->tries = 0;
    h->lastTry = 0;
    return;
  }
  const uint64_t now = nowUs();
  if (h->lastTry && now - h->lastTry < 2000000) return;
  h->lastTry = now;
  if (!enumerateRoot(h, 0) && h->tries++ < 4)
    printf("fydetab-usb: %s enumeration retry %u\n", h->name, h->tries);
}

void usbThread(void *, wait_result_t) {
  phyResume();
  pogoPowerEnable();
  delayUs(50000);
  // Probe ohci1 first (GL852G Hub + magnetic folio keyboard), plus ohci0.
  Host *hosts[2] = {&gHost1, &gHost0};
  if (!mapHost(&gHost1, kOhci1Phys, kEhci1Phys, "ohci1") || !mapHost(&gHost0, kOhci0Phys, kEhci0Phys, "ohci0")) {
    printf("fydetab-usb: cannot map OHCI registers\n");
    return;
  }
  for (Host *h : hosts) {
    releaseEhciToOhci(h);
    if (!dmaAlloc(h)) continue;
    if (gMode >= 2) startController(h);
  }
  if (gMode < 3) return;
  printf("fydetab-usb: polling OHCI hosts (mode=%u echo=%d)\n", gMode, gEchoKeys ? 1 : 0);
  uint64_t last = nowUs();
  while (true) {
    for (Host *h : hosts) pollHost(h);
    ++gPollFrames;
    delayUs(1000);
    const uint64_t now = nowUs();
    if (now - last > 30000000) {
      if (gHost1.enumerated || gHost0.enumerated)
        printf("fydetab-usb: alive reports=%u errors=%u kbd_seq=%u mouse_seq=%u\n",
               gPollReports, gPollErrors, native_usb_kbd_seq, native_usb_mouse_seq);
      gPollFrames = gPollReports = 0;
      last = now;
    }
  }
}

}  // namespace

extern "C" void fydetab_usb_start(void) {
  static bool started = false;
  if (started) return;
  gMode = bootArg("fydetab-usb", 5);
  gEchoKeys = bootArg("fydetab-usb-echo", 0) != 0;
  if (!gMode) return;
  started = true;
  thread_t thread = nullptr;
  if (kernel_thread_start(usbThread, nullptr, &thread) == KERN_SUCCESS && thread) thread_deallocate(thread);
}
