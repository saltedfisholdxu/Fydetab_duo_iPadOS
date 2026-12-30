// SPDX-License-Identifier: BSD-2-Clause-Patent
// RK3588S RKVENC0. Reuses the clock/domain and register definitions of
// UniXNU-rk3588-common (Ken-u). No replay jobs or firmware-owned queues.
#include "VencSoc.inc"
#include "DmaWindow.h"
#include <pexpert/device_tree.h>
#include <vm/memory_types.h>

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

extern "C" const Rk3588VencConfig rk3588_venc_config = {fydetab_venc::kBase, fydetab_venc::kBytes};

namespace {
constexpr uint32_t kVepu580 = 0x50603312u;
constexpr uint32_t kFailed = venc::kStaErrorMask | venc::kStaBsOverflow | (1u << 9); // link error
constexpr vm_size_t kPage = 0x4000;
IOLock *gStreamLock;
bool gClaimed;
unsigned gReady;
unsigned gStarted;

bool dmaAvailable() {
  // Only conventional pages outside the owned XNU bank qualify. Never
  // reclaim firmware buffers, boot services or the splash reservation.
  char arg[8] = {};
  auto disabled = [&](const char *key) {
    return PE_parse_boot_arg_str(key, arg, sizeof(arg)) && arg[0] == '0' && !arg[1];
  };
  DTEntry chosen = nullptr;
  if (!disabled("outside-bs") || !disabled("outside-splash-tail") ||
      PE_parse_boot_arg_str("outside-unused-pil", arg, sizeof(arg)) ||
      SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess) return false;
  const void *table = nullptr;
  unsigned size = 0;
  if (SecureDTGetProperty(chosen, "darwinboot-loader-inputs", &table, &size) == kSuccess)
    return false;  // This profile does not release the payload disk.
  auto covers = [&](const char *key) {
    return SecureDTGetProperty(chosen, key, &table, &size) == kSuccess &&
           fydetab_venc::coversWindow(table, size);
  };
  return covers("darwinboot-memory-outside") && covers("darwinboot-memory-outside-kept");
}

bool busReady() {
  // domainOn() can return early if firmware left VENC0 powered but idle.
  // Only touch the encoder's MMIO after checking the always-on PMU and CRU.
  return domainIsOn(kVcodec) && domainIsOn(kVenc0) && domainMemOn(kVenc0) &&
         !((pmu(kPmuReq) | pmu(kPmuAck) | pmu(kPmuIdle)) & kVenc0.req) &&
         !(cru(kSoftEnc) & kSoftEncAll) && !(cru(kGateEnc) & kGateEncAll);
}

bool accessible() {
  if (!busReady()) {
    printf("fydetab-venc: bus unavailable\n");
    return false;
  }
  const uint32_t id = vencRead(kRegId);
  if (id != kVepu580) {
    printf("fydetab-venc: unsupported id=%#x\n", id);
    return false;
  }
  for (unsigned i = 0; i < 2; ++i) {
    const unsigned base = kMmuOff + 0x40 * i;
    const uint32_t status = vencRead(base + 4);
    if (!fydetab_venc::mmuIdle(vencRead(base), status, vencRead(base + 0x14), vencRead(base + 0x20))) {
      printf("fydetab-venc: mmu%u not idle status=%#x\n", i, status);
      return false;
    }
  }
  return true;
}

bool resetBlock() {
  // The idle VEPU580 may never raise SCLR_DONE. Follow the Rockchip
  // fallback, restricted to the three RKVENC0 reset lines.
  if (!softReset()) resetLines();
  return accessible() && !vencRead(kRegStart) && !vencRead(kRegClear) && !vencRead(kRegIntSta);
}

void initEncoder() {
  lookPower();
  if (!powerUp() || !accessible()) return;
  if (vencRead(kRegStart) || vencRead(kRegClear) || vencRead(kRegIntSta) || !resetBlock()) {
    printf("fydetab-venc: encoder busy or reset failed\n");
    return;
  }
  gStreamLock = IOLockAlloc();
  if (!gStreamLock) return;
  gDma = mapWindow(rk3588_venc_config.dma_phys, rk3588_venc_config.dma_bytes);
  if (!gDma) {
    IOLockFree(gStreamLock);
    gStreamLock = nullptr;
    printf("fydetab-venc: cannot map DMA window\n");
    return;
  }
  __atomic_store_n(&gReady, 1u, __ATOMIC_RELEASE);
  rk3588_venc_ave2_serve();
}

void worker(void *, wait_result_t) {
  const vm_offset_t pmuBase = ml_io_map_unmappable(kPmuPhys, kPage, VM_WIMG_IO);
  const vm_offset_t cruBase = ml_io_map_unmappable(kCruPhys, kPage, VM_WIMG_IO);
  const vm_offset_t encBase = ml_io_map_unmappable(kVencPhys, kVencMapSize, VM_WIMG_IO);
  if (pmuBase && cruBase && encBase) {
    gPmu = reinterpret_cast<volatile uint32_t *>(pmuBase);
    gCru = reinterpret_cast<volatile uint32_t *>(cruBase);
    gVenc = reinterpret_cast<volatile uint8_t *>(encBase);
    initEncoder();
  }
  if (!gDma) {
    if (encBase) ml_io_unmap(encBase, kVencMapSize);
    if (cruBase) ml_io_unmap(cruBase, kPage);
    if (pmuBase) ml_io_unmap(pmuBase, kPage);
    printf("fydetab-venc: startup failed\n");
  }
  thread_terminate(current_thread());
}
}  // namespace

extern "C" void rk3588_venc_start(void) {
  char arg[8] = {};
  if (!PE_parse_boot_arg_str("fydetab-venc", arg, sizeof(arg)) ||
      arg[0] != '1' || arg[1] || __atomic_exchange_n(&gStarted, 1u, __ATOMIC_RELAXED)) return;
  if (!dmaAvailable()) {
    printf("fydetab-venc: DMA window unverified, disabled\n");
    return;
  }
  printf("fydetab-venc: EFI DMA verified base=%#x bytes=%u\n", fydetab_venc::kBase, fydetab_venc::kBytes);
  thread_t thread = nullptr;
  if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS && thread)
    thread_deallocate(thread);
  else
    printf("fydetab-venc: worker failed\n");
}

extern "C" int rk3588_venc_ready(void) {
  return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0;
}

extern "C" int rk3588_venc_window_claim(void) {
  if (!rk3588_venc_ready()) return 0;
  IOLockLock(gStreamLock);
  const bool ok = !gClaimed && rk3588_venc_ready();
  if (ok) gClaimed = true;
  IOLockUnlock(gStreamLock);
  return ok;
}

extern "C" void rk3588_venc_window_release(void) {
  IOLockLock(gStreamLock);
  gClaimed = false;
  IOLockUnlock(gStreamLock);
}

extern "C" void rk3588_venc_core_window(uint8_t **virt, uint64_t *bus, uint32_t *bytes) {
  *virt = rk3588_venc_ready() ? gDma : nullptr;
  *bus = rk3588_venc_config.dma_phys;
  *bytes = rk3588_venc_config.dma_bytes;
}

// Only the in-kernel MPP core constructs register ranges. Never accept
// register addresses, DMA offsets or bitstream lengths from the client.
extern "C" int rk3588_venc_core_run(void *, const uint32_t *regs, const VencRun *runs,
                                     unsigned nRuns, uint32_t *status) {
  if (!rk3588_venc_ready() || !regs || !runs || !nRuns || !status) return -1;
  *status = 0;
  bool startPresent = false, addressesPresent = false;
  for (unsigned r = 0; r < nRuns; ++r) {
    const unsigned first = runs[r].first, end = first + runs[r].count;
    if (end > VENC_REG_COUNT) return -1;
    if (first <= venc::kRegStart && end > venc::kRegStart) startPresent = true;
    if (first <= 160 && end >= 184) addressesPresent = true;
  }
  if (!startPresent || regs[venc::kRegStart] != 0x100u || !addressesPresent ||
      !fydetab_venc::validAddresses(regs)) return -1;
  if (!accessible() || vencRead(kRegIntSta)) {
    __atomic_store_n(&gReady, 0u, __ATOMIC_RELEASE);
    printf("fydetab-venc: preflight failed, disabled\n");
    return -1;
  }
  __asm__ volatile("dsb sy" ::: "memory");
  vencWrite(venc::kRegClear, 2);
  IODelay(5);
  vencWrite(venc::kRegClear, 0);
  vencWrite(venc::kRegHwCounter, 2);
  for (unsigned r = 0; r < nRuns; ++r) {
    for (unsigned j = 0; j < runs[r].count; ++j) {
      const unsigned i = runs[r].first + j;
      if (i != venc::kRegStart) vencWrite(i * 4, regs[i]);
    }
  }
  const uint64_t start = nowUs();
  vencWrite(venc::kRegStartOff, regs[venc::kRegStart]);
  uint32_t st;
  do {
    st = vencRead(venc::kRegIntSta);
    if (st & (venc::kStaEncDone | kFailed)) break;
    if (nowUs() - start >= 500000) break;
    IODelay(20);
  } while (true);
  *status = st;
  if (st) vencWrite(venc::kRegIntClr, st);
  __asm__ volatile("dsb sy" ::: "memory");
  if ((st & venc::kStaEncDone) && !(st & kFailed)) return 0;
  // No later stream can claim the window, even if reset appears to work.
  __atomic_store_n(&gReady, 0u, __ATOMIC_RELEASE);
  const bool reset = busReady() && resetBlock();
  printf("fydetab-venc: job failed status=%#x reset=%u disabled\n", st, reset ? 1u : 0u);
  return -1;
}

extern "C" void rk3588_venc_core_read_regs(void *, uint32_t offset, uint32_t *dst, unsigned words) {
  if (!rk3588_venc_ready() || !dst || (offset & 3) || offset > kMmuOff ||
      words > (kMmuOff - offset) / 4) return;
  for (unsigned i = 0; i < words; ++i) dst[i] = vencRead(offset + i * 4);
}
