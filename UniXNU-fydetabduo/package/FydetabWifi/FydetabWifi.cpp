// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// AP6275P (BCM43752, PCI 14e4:449d) on RK3588S PCIe 2.0 x1 lane 2.
// edk2-rk3588 enumerates segment 4 (PCIE20L2). The apertures below are
// PCIE_*_BASE(4) from Rk3588Pcie.h, the same ones NativeNvme uses on the
// Orange Pi 5. This file only checks the link and reads the chip id through
// the BAR0 window (brcmfmac pcie.c: config dword 0x80, then BAR0).
// Firmware download is a later step: fw_bcm43752a2_pcie_ag.bin stays out of git.
#include <IOKit/IOLib.h>
#include <stdint.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

namespace {

constexpr uint64_t kPcieApb = 0xfe190000ull;
constexpr uint64_t kPcieDbi = 0xa41000000ull;
constexpr uint64_t kPcieCfg0 = 0xa36500000ull;
constexpr uint32_t kApbLtssm = 0x300;
constexpr uint32_t kDbiLinkStatus = 0x80;
constexpr uint32_t kPciCommand = 0x04;
constexpr uint32_t kPciBar0 = 0x10;
constexpr uint32_t kPciBar1 = 0x14;
constexpr uint32_t kPciCmdMemory = 1u << 1;
constexpr uint32_t kPciCmdMaster = 1u << 2;
constexpr uint32_t kBar0Window = 0x80;
constexpr uint32_t kChipCommon = 0x18000000u;
constexpr uint32_t kExpectId = 0x449d14e4u;

constexpr uint64_t kMem32Bus = 0xf0000000ull;
constexpr uint64_t kMem32Size = 0x08000000ull;
constexpr uint64_t kMem32Cpu = 0xa38000000ull;
constexpr uint64_t kMem64Cpu = 0xa00000000ull;
constexpr uint64_t kMem64Size = 0x30000000ull;

volatile uint32_t *mapRegs(uint64_t physical, size_t bytes, const char *what) {
  vm_offset_t virt = ml_io_map(static_cast<vm_offset_t>(physical), bytes);
  if (!virt) printf("fydetab-wifi: cannot map %s at %#llx\n", what, (unsigned long long)physical);
  return reinterpret_cast<volatile uint32_t *>(virt);
}

uint32_t rd(volatile uint32_t *base, uint32_t offset) { return base[offset / 4]; }

void wr(volatile uint32_t *base, uint32_t offset, uint32_t value) {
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

}  // namespace

extern "C" void fydetab_wifi_start(void) {
  volatile uint32_t *apb = mapRegs(kPcieApb, 0x1000, "PCIe client");
  volatile uint32_t *dbi = mapRegs(kPcieDbi, 0x1000, "root port");
  volatile uint32_t *cfg = mapRegs(kPcieCfg0, 0x1000, "endpoint config");
  if (!apb || !dbi || !cfg) return;

  const uint32_t ltssm = rd(apb, kApbLtssm);
  const uint32_t link = rd(dbi, kDbiLinkStatus);
  printf("fydetab-wifi: LTSSM %#x (%s), link status %#x Gen%u x%u\n",
         ltssm, (ltssm & 0x1f) == 0x11 ? "L0" : "down",
         link, (link >> 16) & 15, (link >> 20) & 63);

  const uint32_t id = rd(cfg, 0);
  if (id == 0xffffffffu || id == 0) {
    printf("fydetab-wifi: no endpoint at config %#llx (id %#x)\n",
           (unsigned long long)kPcieCfg0, id);
    return;
  }
  printf("fydetab-wifi: vendor %#x device %#x class %#x rev %#x\n",
         id & 0xffff, id >> 16, rd(cfg, 0x08) >> 8, rd(cfg, 0x08) & 0xff);
  if (id != kExpectId) {
    printf("fydetab-wifi: expected BCM43752 14e4:449d\n");
    return;
  }

  const uint32_t command = rd(cfg, kPciCommand) & 0xffff;
  wr(cfg, kPciCommand, command | kPciCmdMemory | kPciCmdMaster);
  const uint32_t root = rd(dbi, kPciCommand) & 0xffff;
  if ((root & (kPciCmdMemory | kPciCmdMaster)) != (kPciCmdMemory | kPciCmdMaster))
    wr(dbi, kPciCommand, root | kPciCmdMemory | kPciCmdMaster);

  const uint32_t low = rd(cfg, kPciBar0);
  const uint32_t high = rd(cfg, kPciBar1);
  if (low & 1u) {
    printf("fydetab-wifi: BAR0 is I/O (%#x)\n", low);
    return;
  }
  const bool wide = ((low >> 1) & 3) == 2;
  const uint64_t bus = (low & ~0xfull) | (wide ? (uint64_t)high << 32 : 0);
  uint64_t cpu = 0;
  if (!barToCpu(bus, 0x1000, &cpu)) {
    printf("fydetab-wifi: BAR0 %#llx is outside the firmware windows\n", (unsigned long long)bus);
    return;
  }
  volatile uint32_t *bar0 = mapRegs(cpu, 0x1000, "BAR0");
  if (!bar0) return;

  wr(cfg, kBar0Window, kChipCommon);
  const uint32_t window = rd(cfg, kBar0Window);
  const uint32_t chip = rd(bar0, 0);
  printf("fydetab-wifi: BAR0 bus %#llx cpu %#llx window %#x chipid %#x (id %#x rev %u)\n",
         (unsigned long long)bus, (unsigned long long)cpu, window, chip,
         chip & 0xffff, (chip >> 16) & 0xf);
  printf("fydetab-wifi: endpoint is up; firmware is not loaded yet\n");
}
