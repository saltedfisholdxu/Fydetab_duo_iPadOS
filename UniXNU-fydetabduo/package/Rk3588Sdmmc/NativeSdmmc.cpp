// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// NativeSdmmc: the removable microSD controller of the Fyde Innovations Fydetab Duo
// (Rockchip RK3588S, Synopsys DW-MSHC v2.70a at 0xFE2C0000) as an IOKit service,
// plus NativeSdmmcBlock subclassing the original IOBlockStorageDevice.
//
// Derived from Ken-u/Rk3588Emmc (NativeEmmc.cpp) and UniXNU-orangepi5 (NativeNvme.cpp).
// Keeps the native_emmc_* C ABI symbols so the shared RK3588 SoC patch (rk3588-root-trust)
// and board userland mount patch (evb10-userland-mounts) work unchanged.
//
// Boot-args:
//   sdmmc=0..4          0 off; 1 probe GPT; 2 whole card; 3 userdata; 4 SHNGROOT OS+SystemOS
//   sdmmc-hs=0|1        try CMD6 High-Speed 50 MHz (default 1; 0 keeps 25 MHz Default Speed)
//   sdmmc-cclk=MHz      SCMI_CCLK_SD source clock in MHz (default 100 -> 50 MHz bus after RK /2; 0 keeps UEFI)
//   sdmmc-multi=0|1     multi-block CMD18/CMD25 after probe agreement (default 1)
//   sdmmc-probe=N       blocks to double-read during probe (default 1024, 0 skips)
//   sdmmc-root-trust=1  owner-vouched root/SystemOS trust
//   sdmmc-boot-manifest=0|1  publish /chosen/boot-manifest-hash (default 1)
//   sdmmc-root-lba=N    override manifest LBA (default userdataFirst)
//   sdmmc-data-size=N   grow Data RAM disk to N MiB
//   sdmmc-data-ram=0|1  publish payload RAMDisk as writable Data block device (default 1)
//   sdmmc-data-persist=0|1  store Data APFS container at end of userdata (default 0)
//   sdmmc-data-reset=1  reformat persistent Data window
//   sdmmc-data-wait=N   seconds to wait for Data IOMedia (default 30)
//   wdt-kick=N          feed DW watchdog at 0xFEAF0000 for N seconds
//   pmgr-nub=0|1        publish provider-less ApplePMGRNub for AMFI (default 1)
#include <IOKit/IOBSD.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/pexpert.h>

#include "Gpt.h"
#include "PackedSeed.h"
#include "RootManifest.h"
#include "SdmmcHost.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" vm_offset_t ml_static_ptovirt(vm_offset_t paddr);
extern "C" unsigned long gPhysBase, gPhysSize;
extern "C" void fydetab_usb_start(void) __attribute__((weak_import));
extern "C" void fydetab_rtc_early_init(void) __attribute__((weak_import));
extern "C" char fydetab_klog_buf[] __attribute__((weak_import));
extern "C" volatile uint64_t fydetab_klog_head __attribute__((weak_import));
extern "C" const uint32_t fydetab_klog_size __attribute__((weak_import));

static_assert(sizeof(IOService) == 0x88, "IOService layout differs from the original kernelcache");
static_assert(sizeof(IOBlockStorageDevice) == 0x90, "IOBlockStorageDevice layout differs from the original kernelcache");

extern "C" {
volatile uint32_t native_emmc_ready = 0;
volatile uint64_t native_emmc_userdata_first = 0;
volatile uint64_t native_emmc_userdata_last = 0;
volatile uint32_t native_emmc_blocks_published = 0;
volatile uint64_t native_emmc_block_requests = 0;
volatile uint64_t native_emmc_block_failures = 0;
volatile uint64_t native_emmc_read_calls = 0;
volatile uint64_t native_emmc_read_blocks = 0;
volatile uint64_t native_emmc_read_us = 0;
volatile uint32_t native_emmc_multi_block = 0;
volatile uint32_t native_emmc_dma = 0;
volatile uint64_t native_emmc_dma_blocks = 0;
volatile int32_t native_emmc_root_status = -1;
volatile uint32_t native_emmc_root_windows = 0;
volatile uint32_t native_emmc_data_ready = 0;
volatile uint64_t native_emmc_ram_requests = 0;
volatile uint64_t native_emmc_ram_writes = 0;
volatile uint64_t native_emmc_ram_failures = 0;
volatile uint32_t native_emmc_data_persistent = 0;
volatile uint32_t native_emmc_data_seeded = 0;
volatile uint64_t native_emmc_write_calls = 0;
volatile uint64_t native_emmc_write_blocks = 0;
volatile uint64_t native_emmc_write_us = 0;
volatile uint64_t native_emmc_write_failures = 0;
volatile uint64_t native_emmc_flush_calls = 0;

// Weak hooks expected by evb10-userland-mounts.patch when Mali is not linked yet.
__attribute__((weak)) int mali_gpu_addon(const uint8_t **data, uint64_t *bytes) {
  if (data) *data = nullptr;
  if (bytes) *bytes = 0;
  return 0;
}

__attribute__((weak)) int mali_test_file(unsigned index, const char **name, const uint8_t **data, size_t *size, size_t *rawSize) {
  (void)index;
  if (name) *name = nullptr;
  if (data) *data = nullptr;
  if (size) *size = 0;
  if (rawSize) *rawSize = 0;
  return -1;
}

// Weak null defaults for ArmCpu PSCI-idle / sleep / display hooks when static-linked without display/sleep drivers.
__attribute__((weak)) void (*arm64_platform_sleep_hook)(boolean_t) = nullptr;
__attribute__((weak)) boolean_t (*arm64_platform_idle_enter_hook)(cpu_id_t, boolean_t, boolean_t (*)(void)) = nullptr;
__attribute__((weak)) void (*arm64_platform_idle_resume_hook)(cpu_id_t) = nullptr;
__attribute__((weak)) volatile uint32_t native_legacy_panel_off = 0;
__attribute__((weak)) volatile uint32_t native_external_display_active = 0;
__attribute__((weak)) volatile uint32_t sheng_system_sleeping = 0;
__attribute__((weak)) bool sheng_sched_has_active_gpu_render(void) { return false; }
}

namespace {

constexpr uint32_t kChunkBlocks = sdmmc::kMaxRunBlocks;  // 256 KiB bounce buffer (matches 64 x 4 KiB IDMAC)
constexpr uint32_t kChunkBytes = kChunkBlocks * sdmmc::kBlockBytes;
constexpr unsigned kRequestLogLines = 4;

// Free lower-bank 32-bit DRAM (FydetabUsb uses 0x62000000..0x6201FFFF; UEFI free lower bank is 0x40000000..0xE6189000).
constexpr uint32_t kSdmmcDmaPhys = 0x62100000u;
constexpr uint32_t kSdmmcDmaDescBytes = 0x1000u;           // 4 KiB = up to 256 descriptors (we use 64)
constexpr uint32_t kSdmmcDmaDataBytes = 256u * 1024u;      // 256 KiB = 512 blocks
constexpr uint32_t kSdmmcDmaTotalBytes = kSdmmcDmaDescBytes + kSdmmcDmaDataBytes;

constexpr uint64_t kSysGrfSocCon6Phys = 0xfd58c318ull;
constexpr uint64_t kGpio4Phys = 0xfec50000ull;

uint32_t mmioRead32(void *base, uint32_t offset) {
  return *reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(base) + offset);
}

void mmioWrite32(void *base, uint32_t offset, uint32_t value) {
  *reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(base) + offset) = value;
  __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t nowUs() {
  uint64_t nanoseconds = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
  return nanoseconds / 1000;
}

void delayUs(uint32_t microseconds) {
  if (microseconds >= 1000) {
    IOSleep((microseconds + 999) / 1000);
    return;
  }
  const uint64_t until = nowUs() + microseconds;
  while (nowUs() < until) {
  }
}

const sdmmc::Platform kPlatform = {mmioRead32, mmioWrite32, nowUs, delayUs, IOLog};

uint32_t bootArg(const char *name, uint32_t fallback) {
  uint32_t value = fallback;
  if (!PE_parse_boot_argn(name, &value, sizeof(value))) return fallback;
  return value;
}

uint64_t bootArg64(const char *name, uint64_t fallback) {
  uint64_t value = fallback;
  if (!PE_parse_boot_argn(name, &value, sizeof(value))) return fallback;
  return value;
}

void sha256(const uint8_t *data, size_t length, uint8_t out[32]) {
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, data, length);
  SHA256_Final(out, &context);
}

void hexLine(const char *label, uint64_t lba, const uint8_t *bytes, unsigned count) {
  static const char digits[] = "0123456789abcdef";
  char text[3 * 32 + 1];
  unsigned at = 0;
  for (unsigned i = 0; i < count && i < 32; ++i) {
    text[at++] = digits[bytes[i] >> 4];
    text[at++] = digits[bytes[i] & 15];
    text[at++] = ' ';
  }
  text[at] = 0;
  IOLog("NativeSdmmc: %s lba %llu: %s\n", label, static_cast<unsigned long long>(lba), text);
}

unsigned long long ull(uint64_t value) { return static_cast<unsigned long long>(value); }

// Ensure JTAG-over-SDMMC mux is disabled and SDMMC_PWREN (GPIO4_B4) is asserted high.
void ensureSdmmcPins() {
  if (vm_offset_t grf = ml_io_map(static_cast<vm_offset_t>(kSysGrfSocCon6Phys & ~0xfffull), 0x1000)) {
    volatile uint32_t *con6 = reinterpret_cast<volatile uint32_t *>(grf + (kSysGrfSocCon6Phys & 0xfff));
    *con6 = 0x40000000u;  // clear force_jtag
    __asm__ volatile("dsb sy" ::: "memory");
  }
  if (vm_offset_t gpio4 = ml_io_map(static_cast<vm_offset_t>(kGpio4Phys), 0x100)) {
    // GPIO4_PB4 = pin 12 -> bit 12 in SWPORT_DR_L (+0x00) and SWPORT_DDR_L (+0x08).
    volatile uint32_t *drL = reinterpret_cast<volatile uint32_t *>(gpio4 + 0x00);
    volatile uint32_t *ddrL = reinterpret_cast<volatile uint32_t *>(gpio4 + 0x08);
    *drL = (1u << (12 + 16)) | (1u << 12);
    *ddrL = (1u << (12 + 16)) | (1u << 12);
    __asm__ volatile("dsb sy" ::: "memory");
  }
}

// Rockchip RK3588 TF-A SCMI-over-SMC clock control for SCMI_CCLK_SD (clock ID 9).
// Rockchip DW-MSHC has a fixed hardware /2 internal phase divider (CRU_SD_CLKGEN_DIV = 2):
// UEFI RkSdmmcDxe sets CCLK_SD to 52 MHz, leaving the SD bus at 26 MHz (~12 MiB/s).
// Raising CCLK_SD to 100 MHz supplies true 50 MHz High-Speed (~22-24 MiB/s).
constexpr uint64_t kScmiShmemPhys = 0x10f000ull;
constexpr uint64_t kScmiSmcFn = 0x82000010ull;
constexpr uint32_t kScmiCclkSd = 9u;
constexpr uint8_t kScmiProtoClock = 0x14u;
constexpr uint8_t kScmiClockRateSet = 0x5u;
constexpr uint8_t kScmiClockRateGet = 0x6u;

uint64_t scmiSmcCall(uint64_t fn) {
  register uint64_t x0 __asm__("x0") = fn;
  register uint64_t x1 __asm__("x1") = 0;
  register uint64_t x2 __asm__("x2") = 0;
  register uint64_t x3 __asm__("x3") = 0;
  __asm__ volatile("dsb sy\n\tsmc #0"
                   : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                   :
                   : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
  return x0;
}

int scmiClockCall(uint8_t msg, const uint32_t *tx, unsigned txWords, uint32_t *rx, unsigned rxCap) {
  static volatile uint32_t *shmem = nullptr;
  static uint32_t token = 0;
  if (!shmem) shmem = reinterpret_cast<volatile uint32_t *>(ml_io_map(static_cast<vm_offset_t>(kScmiShmemPhys), 0x100));
  if (!shmem) return -1;
  auto waitFree = [&]() {
    for (unsigned i = 0; i < 100000; ++i) {
      if (shmem[0x04 / 4] & 1u) return true;
      IODelay(1);
    }
    return false;
  };
  if (!waitFree()) return -2;
  const uint32_t tok = (++token) & 0x3ffu;
  shmem[0x04 / 4] = shmem[0x04 / 4] & ~1u;
  shmem[0x10 / 4] = 0u;
  shmem[0x14 / 4] = 4u + 4u * txWords;
  shmem[0x18 / 4] = static_cast<uint32_t>(msg) | (static_cast<uint32_t>(kScmiProtoClock) << 10) | (tok << 18);
  for (unsigned i = 0; i < txWords; ++i) shmem[(0x1c / 4) + i] = tx[i];
  if (static_cast<int32_t>(scmiSmcCall(kScmiSmcFn)) == -1) return -3;
  if (!waitFree()) return -4;
  const uint32_t len = shmem[0x14 / 4];
  const uint32_t hdr = shmem[0x18 / 4];
  if (((hdr >> 18) & 0x3ffu) != tok || len < 8u || len > 0xecu || (shmem[0x04 / 4] & 2u)) return -5;
  const int32_t status = static_cast<int32_t>(shmem[0x1c / 4]);
  if (status != 0) return status < 0 ? -100 - (-status) : -100 - status;
  const unsigned words = (len - 4u) / 4u;
  for (unsigned i = 1; i < words && rx && (i - 1) < rxCap; ++i) rx[i - 1] = shmem[(0x1c / 4) + i];
  return 0;
}

bool scmiSdClockGet(uint64_t &hz) {
  const uint32_t tx[1] = {kScmiCclkSd};
  uint32_t rx[2] = {};
  if (scmiClockCall(kScmiClockRateGet, tx, 1, rx, 2) != 0) return false;
  hz = static_cast<uint64_t>(rx[0]) | (static_cast<uint64_t>(rx[1]) << 32);
  return hz > 0;
}

int scmiSdClockSet(uint64_t hz) {
  const uint32_t tx[4] = {0u, kScmiCclkSd, static_cast<uint32_t>(hz), static_cast<uint32_t>(hz >> 32)};
  return scmiClockCall(kScmiClockRateSet, tx, 4, nullptr, 0);
}

}  // namespace

class NativeSdmmcBlock;

class NativeSdmmc : public IOService {
  OSDeclareDefaultStructors(NativeSdmmc)

  IOMemoryMap *mapping = nullptr;
  IOLock *gate = nullptr;
  sdmmc::Host host;
  uint64_t diskBlocks = 0;
  uint64_t userdataFirst = 0, userdataLast = 0;
  uint64_t logFirst = 0, logLast = 0;
  uint64_t rootLba = 0;
  sdmmc::RootManifest root = {};
  sdmmc::RootPlan rootPlan = {};
  bool rootReady = false;

  bool scanGpt();
  bool probeUserdata();
  bool findRoot();
  bool persistentData();
  bool formatData(uint64_t windowFirst, uint64_t dataBlocks, const uint8_t *seed, uint64_t seedBytes,
                  const sdmmc::SeedInfo &seedInfo, uint32_t seedCrc, uint32_t generation);
  static void dataPublisher(void *self, wait_result_t);
  static void klogFlusher(void *self, wait_result_t);
  void runKlogFlusher();
  NativeSdmmcBlock *publishWindow(const char *label, uint64_t first, uint64_t blocks, unsigned role = 0, bool writable = false);
  void publishRoot();
  static void rootPublisher(void *self, wait_result_t);

 public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  void flushKlogNow(bool shuttingDown);

  IOReturn readBlocks(uint64_t lba, uint32_t count, void *out) {
    if (!gate) return kIOReturnNotReady;
    IOLockLock(gate);
    int result = host.readBlocks(lba, count, out);
    native_emmc_read_calls = native_emmc_read_calls + 1;
    native_emmc_read_blocks = host.stats.blocks;
    native_emmc_read_us = host.stats.readUs;
    native_emmc_dma_blocks = host.stats.dmaBlocks;
    IOLockUnlock(gate);
    if (result == sdmmc::kOk) return kIOReturnSuccess;
    return (result == sdmmc::kErrCmdTimeout || result == sdmmc::kErrDataTimeout) ? kIOReturnTimeout : kIOReturnIOError;
  }

  IOReturn writeBlocks(uint64_t lba, uint32_t count, const void *in, bool tryLockOnly = false) {
    if (!gate) return kIOReturnNotReady;
    if (tryLockOnly) {
      bool locked = false;
      for (unsigned i = 0; i < 200; ++i) {
        if (IOLockTryLock(gate)) { locked = true; break; }
        IODelay(1000);
      }
      if (!locked) return kIOReturnBusy;
    } else {
      IOLockLock(gate);
    }
    const int result = host.writeBlocks(lba, count, in);
    native_emmc_write_calls = native_emmc_write_calls + 1;
    native_emmc_write_blocks = host.stats.writeBlocks;
    native_emmc_write_us = host.stats.writeUs;
    if (result != sdmmc::kOk) native_emmc_write_failures = native_emmc_write_failures + 1;
    IOLockUnlock(gate);
    if (result == sdmmc::kOk) return kIOReturnSuccess;
    return (result == sdmmc::kErrCmdTimeout || result == sdmmc::kErrDataTimeout) ? kIOReturnTimeout : kIOReturnIOError;
  }

  IOReturn flush(bool tryLockOnly = false) {
    if (!gate) return kIOReturnNotReady;
    if (tryLockOnly) {
      bool locked = false;
      for (unsigned i = 0; i < 200; ++i) {
        if (IOLockTryLock(gate)) { locked = true; break; }
        IODelay(1000);
      }
      if (!locked) return kIOReturnBusy;
    } else {
      IOLockLock(gate);
    }
    const int result = host.flushCache();
    native_emmc_flush_calls = native_emmc_flush_calls + 1;
    IOLockUnlock(gate);
    if (result == sdmmc::kOk) return kIOReturnSuccess;
    return kIOReturnIOError;
  }

  bool enableWrites(uint64_t first, uint64_t last) {
    if (!gate) return false;
    IOLockLock(gate);
    const bool ok = host.setWriteRange(first, last);
    if (!ok) host.clearWriteRange();
    IOLockUnlock(gate);
    return ok;
  }

  void disableWrites() {
    if (!gate) return;
    IOLockLock(gate);
    host.clearWriteRange();
    IOLockUnlock(gate);
  }
};

OSDefineMetaClassAndStructors(NativeSdmmc, IOService)

class NativeSdmmcBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeSdmmcBlock)

  NativeSdmmc *owner = nullptr;
  uint64_t first = 0;
  uint64_t blocks = 0;
  char label[32] = {};
  uint8_t *bounce = nullptr;
  IOLock *lock = nullptr;
  uint8_t *ram = nullptr;
  bool online = false;
  bool writable = false;

 public:
  bool configure(NativeSdmmc *controller, const char *name, uint64_t firstBlock, uint64_t blockCount, bool canWrite = false);
  bool configureRam(const char *name, uint8_t *memory, uint64_t bytes);
  const char *windowLabel() const { return label; }
  bool start(IOService *provider) override;
  void free() override;
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("UniXNU"); }
  char *getProductString() override { return label; }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override {
    return const_cast<char *>(ram ? "RAM disk, volatile" : writable ? "RK3588 SDMMC, PIO writes" : "RK3588 SDMMC, read-only");
  }
  IOReturn reportBlockSize(UInt64 *value) override { *value = sdmmc::kBlockBytes; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = online;
    if (changed) *changed = false;
    return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = !(ram || writable); return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override {
    if (!online) return kIOReturnNotReady;
    return writable && owner ? owner->flush() : kIOReturnSuccess;
  }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};

OSDefineMetaClassAndStructors(NativeSdmmcBlock, IOBlockStorageDevice)

bool NativeSdmmcBlock::configure(NativeSdmmc *controller, const char *name, uint64_t firstBlock, uint64_t blockCount, bool canWrite) {
  if (!controller || !name || !blockCount || firstBlock > UINT64_MAX - blockCount ||
      blockCount > UINT64_MAX / sdmmc::kBlockBytes) return false;
  owner = controller;
  first = firstBlock;
  blocks = blockCount;
  writable = canWrite;
  strlcpy(label, name, sizeof(label));
  bounce = static_cast<uint8_t *>(IOMallocData(kChunkBytes));
  lock = IOLockAlloc();
  return bounce && lock;
}

bool NativeSdmmcBlock::configureRam(const char *name, uint8_t *memory, uint64_t bytes) {
  if (!name || !memory || !bytes || (bytes % sdmmc::kBlockBytes)) return false;
  owner = nullptr;
  first = 0;
  blocks = bytes / sdmmc::kBlockBytes;
  strlcpy(label, name, sizeof(label));
  ram = memory;
  return true;
}

bool NativeSdmmcBlock::start(IOService *provider) {
  if (!(ram || (bounce && lock)) || !IOBlockStorageDevice::start(provider)) return false;
  online = true;
  registerService();
  return true;
}

IOReturn NativeSdmmcBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                            IOStorageAttributes *attributes, IOStorageCompletion *completion) {
  if (!buffer || !completion || !completion->action || !count || block >= blocks || count > blocks - block ||
      count > UINT64_MAX / sdmmc::kBlockBytes || buffer->getLength() < count * sdmmc::kBlockBytes) {
    return kIOReturnBadArgument;
  }
  if (ram) {
    const IODirection direction = buffer->getDirection();
    if (direction != kIODirectionIn && direction != kIODirectionOut) return kIOReturnBadArgument;
    if (!online) return kIOReturnNotReady;
    const uint64_t bytes = count * sdmmc::kBlockBytes;
    const bool write = direction == kIODirectionOut;
    uint8_t *at = ram + block * sdmmc::kBlockBytes;
    uint64_t done = write ? buffer->readBytes(0, at, bytes) : buffer->writeBytes(0, at, bytes);
    IOReturn result = done == bytes ? kIOReturnSuccess : kIOReturnIOError;
    uint64_t serial = __atomic_fetch_add(&native_emmc_ram_requests, 1, __ATOMIC_RELAXED);
    if (write) __atomic_fetch_add(&native_emmc_ram_writes, 1, __ATOMIC_RELAXED);
    if (result != kIOReturnSuccess) __atomic_fetch_add(&native_emmc_ram_failures, 1, __ATOMIC_RELAXED);
    if (serial < 16 || result != kIOReturnSuccess) {
      IOLog("NativeSdmmcBlock[%s]: ram %s #%llu lba %llu count %llu: %llu bytes, 0x%x\n", label, write ? "write" : "read",
            ull(serial), ull(block), ull(count), ull(done), static_cast<unsigned>(result));
    }
    completion->action(completion->target, completion->parameter, result, done);
    return kIOReturnSuccess;
  }
  const IODirection cardDirection = buffer->getDirection();
  const bool write = cardDirection == kIODirectionOut;
  if (cardDirection != kIODirectionIn && !(writable && write)) return kIOReturnNotWritable;
  if (!online) return kIOReturnNotReady;

  uint64_t serial = __atomic_fetch_add(&native_emmc_block_requests, 1, __ATOMIC_RELAXED);
  if (serial < kRequestLogLines) {
    IOLog("NativeSdmmcBlock[%s]: %s #%llu lba %llu count %llu\n", label, write ? "write" : "read", ull(serial), ull(block), ull(count));
  }
  const uint64_t total = count * sdmmc::kBlockBytes;
  uint64_t done = 0;
  IOReturn result = kIOReturnSuccess;
  IOLockLock(lock);
  while (done < total) {
    uint32_t chunk = static_cast<uint32_t>(total - done > kChunkBytes ? kChunkBlocks : (total - done) / sdmmc::kBlockBytes);
    const uint64_t at = first + block + done / sdmmc::kBlockBytes;
    if (write) {
      if (buffer->readBytes(done, bounce, chunk * sdmmc::kBlockBytes) != chunk * sdmmc::kBlockBytes) {
        result = kIOReturnIOError;
        break;
      }
      result = owner->writeBlocks(at, chunk, bounce);
      if (result != kIOReturnSuccess) break;
    } else {
      result = owner->readBlocks(at, chunk, bounce);
      if (result != kIOReturnSuccess) break;
      if (buffer->writeBytes(done, bounce, chunk * sdmmc::kBlockBytes) != chunk * sdmmc::kBlockBytes) {
        result = kIOReturnIOError;
        break;
      }
    }
    done += chunk * sdmmc::kBlockBytes;
  }
  if (write && result == kIOReturnSuccess && attributes && (attributes->options & kIOStorageOptionForceUnitAccess)) {
    result = owner->flush();
  }
  IOLockUnlock(lock);
  if (result != kIOReturnSuccess) {
    uint64_t failures = __atomic_fetch_add(&native_emmc_block_failures, 1, __ATOMIC_RELAXED);
    if (failures < 16) {
      IOLog("NativeSdmmcBlock[%s]: %s lba %llu count %llu failed after %llu bytes: 0x%x\n", label, write ? "write" : "read",
            ull(block), ull(count), ull(done), static_cast<unsigned>(result));
    }
  }
  completion->action(completion->target, completion->parameter, result, done);
  return kIOReturnSuccess;
}

void NativeSdmmcBlock::free() {
  if (bounce) { IOFreeData(bounce, kChunkBytes); bounce = nullptr; }
  if (lock) { IOLockFree(lock); lock = nullptr; }
  IOBlockStorageDevice::free();
}

namespace {

void logMedia(const char *prefix, IOService *media) {
  auto text = [media](const char *key) -> const char * {
    OSString *value = OSDynamicCast(OSString, media->getProperty(key));
    return value ? value->getCStringNoCopy() : "-";
  };
  OSNumber *size = OSDynamicCast(OSNumber, media->getProperty("Size"));
  OSBoolean *whole = OSDynamicCast(OSBoolean, media->getProperty("Whole"));
  OSBoolean *writable = OSDynamicCast(OSBoolean, media->getProperty("Writable"));
  IOLog("%s: media %s: content %s, %llu bytes, %s%s uuid %s\n", prefix, text(kIOBSDNameKey), text("Content"),
        size ? ull(size->unsigned64BitValue()) : 0ull, whole && whole->isTrue() ? "whole" : "slice",
        writable && writable->isTrue() ? ", writable" : ", read-only", text("UUID"));
  if (media->getProperty("FullName") || media->getProperty("Sealed") || media->getProperty("Status")) {
    IOLog("%s:   volume \"%s\" status %s sealed %s\n", prefix, text("FullName"), text("Status"), text("Sealed"));
  }
}

unsigned mediaBelow(IORegistryEntry *window, bool log) {
  IORegistryIterator *iterator = IORegistryIterator::iterateOver(window, gIOServicePlane, kIORegistryIterateRecursively);
  if (!iterator) return 0;
  unsigned count = 0;
  for (unsigned visited = 0; visited < 512; ++visited) {
    IORegistryEntry *entry = iterator->getNextObject();
    if (!entry) break;
    IOService *media = entry->metaCast("IOMedia") ? OSDynamicCast(IOService, entry) : nullptr;
    if (!media) continue;
    ++count;
    if (log) logMedia("NativeSdmmc", media);
  }
  iterator->release();
  return count;
}

unsigned settleMedia(IOService *window, unsigned seconds) {
  window->waitQuiet(static_cast<uint64_t>(seconds) * 1000000000ull);
  unsigned previous = ~0u, stable = 0, count = 0;
  for (unsigned tick = 0; tick < seconds * 10 && stable < 15; ++tick) {
    count = mediaBelow(window, false);
    stable = count && count == previous ? stable + 1 : 0;
    previous = count;
    IOSleep(100);
  }
  return count;
}

void mediaReport(void *, wait_result_t) {
  unsigned previous = ~0u, stable = 0, count = 0;
  for (unsigned tick = 0; tick < 200 && stable < 15; ++tick) {
    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    count = 0;
    while (iterator && iterator->getNextObject()) ++count;
    if (iterator) iterator->release();
    if (matching) matching->release();
    stable = count && count == previous ? stable + 1 : 0;
    previous = count;
    IOSleep(100);
  }
  IOLog("NativeSdmmc: media report: %u IOMedia, %llu block requests, %llu failures\n", count,
        ull(native_emmc_block_requests), ull(native_emmc_block_failures));
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
  for (unsigned shown = 0; iterator && shown < 64; ++shown) {
    IOService *media = OSDynamicCast(IOService, iterator->getNextObject());
    if (!media) break;
    logMedia("NativeSdmmc", media);
  }
  if (iterator) iterator->release();
  if (matching) matching->release();
}

NativeSdmmcBlock *gOsWindow = nullptr;
NativeSdmmcBlock *gSystemOsWindow = nullptr;
NativeSdmmcBlock *gDataWindow = nullptr;

bool mediaByDevice(IORegistryEntry *window, uint32_t major, uint32_t minor, char (&name)[32], bool &writable) {
  IORegistryIterator *iterator = IORegistryIterator::iterateOver(window, gIOServicePlane, kIORegistryIterateRecursively);
  if (!iterator) return false;
  bool found = false;
  for (unsigned visited = 0; visited < 512 && !found; ++visited) {
    IORegistryEntry *entry = iterator->getNextObject();
    if (!entry) break;
    if (!entry->metaCast("IOMedia")) continue;
    OSNumber *entryMajor = OSDynamicCast(OSNumber, entry->getProperty(kIOBSDMajorKey));
    OSNumber *entryMinor = OSDynamicCast(OSNumber, entry->getProperty(kIOBSDMinorKey));
    if (!entryMajor || !entryMinor || entryMajor->unsigned32BitValue() != major || entryMinor->unsigned32BitValue() != minor) continue;
    OSString *bsdName = OSDynamicCast(OSString, entry->getProperty(kIOBSDNameKey));
    OSBoolean *flag = OSDynamicCast(OSBoolean, entry->getProperty("Writable"));
    strlcpy(name, bsdName ? bsdName->getCStringNoCopy() : "-", sizeof(name));
    writable = !flag || flag->isTrue();
    found = true;
  }
  iterator->release();
  return found;
}

bool sameUuid(const char *a, const char *b) {
  if (!a || !b) return false;
  for (;; ++a, ++b) {
    char x = *a, y = *b;
    if (x >= 'a' && x <= 'z') x = static_cast<char>(x - 'a' + 'A');
    if (y >= 'a' && y <= 'z') y = static_cast<char>(y - 'a' + 'A');
    if (x != y) return false;
    if (!x) return true;
  }
}

bool mediaByUuid(IORegistryEntry *window, const char *uuid, uint32_t &major, uint32_t &minor, char (&name)[32], bool &writable) {
  IORegistryIterator *iterator = IORegistryIterator::iterateOver(window, gIOServicePlane, kIORegistryIterateRecursively);
  if (!iterator) return false;
  bool found = false;
  for (unsigned visited = 0; visited < 512 && !found; ++visited) {
    IORegistryEntry *entry = iterator->getNextObject();
    if (!entry) break;
    if (!entry->metaCast("IOMedia")) continue;
    OSString *entryUuid = OSDynamicCast(OSString, entry->getProperty("UUID"));
    OSNumber *entryMajor = OSDynamicCast(OSNumber, entry->getProperty(kIOBSDMajorKey));
    OSNumber *entryMinor = OSDynamicCast(OSNumber, entry->getProperty(kIOBSDMinorKey));
    OSString *bsdName = OSDynamicCast(OSString, entry->getProperty(kIOBSDNameKey));
    if (!entryUuid || !sameUuid(entryUuid->getCStringNoCopy(), uuid) || !entryMajor || !entryMinor || !bsdName) continue;
    OSBoolean *flag = OSDynamicCast(OSBoolean, entry->getProperty("Writable"));
    major = entryMajor->unsigned32BitValue();
    minor = entryMinor->unsigned32BitValue();
    strlcpy(name, bsdName->getCStringNoCopy(), sizeof(name));
    writable = !flag || flag->isTrue();
    found = true;
  }
  iterator->release();
  return found;
}

// RK3588 DW Watchdog at 0xFEAF0000
constexpr uint64_t kWdtPhys = 0xFEAF0000ull;
constexpr uint32_t kWdtCr = 0x00;
constexpr uint32_t kWdtTorr = 0x04;
constexpr uint32_t kWdtCcvr = 0x08;
constexpr uint32_t kWdtCrr = 0x0C;
constexpr uint32_t kWdtStat = 0x10;
constexpr uint32_t kWdtRestart = 0x76;
constexpr uint32_t kWdtFeedMs = 5000;

void wdtKicker(void *argument, wait_result_t) {
  const uint32_t seconds = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(argument));
  vm_offset_t base = ml_io_map(static_cast<vm_offset_t>(kWdtPhys), 0x1000);
  if (!base) {
    IOLog("NativeSdmmc: wdt-kick: cannot map watchdog at 0x%llx\n", ull(kWdtPhys));
    return;
  }
  volatile uint32_t *regs = reinterpret_cast<volatile uint32_t *>(base);
  IOLog("NativeSdmmc: wdt-kick: feeding every %u ms for %u s (CR 0x%x TORR 0x%x CCVR 0x%08x STAT 0x%x)\n",
        kWdtFeedMs, seconds, regs[kWdtCr / 4], regs[kWdtTorr / 4], regs[kWdtCcvr / 4], regs[kWdtStat / 4]);
  const uint64_t end = nowUs() + static_cast<uint64_t>(seconds) * 1000000ull;
  for (uint32_t feed = 1; nowUs() < end; ++feed) {
    const uint32_t before = regs[kWdtCcvr / 4];
    regs[kWdtCrr / 4] = kWdtRestart;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t after = regs[kWdtCcvr / 4];
    if (feed <= 2 || feed % 24 == 0) {
      IOLog("NativeSdmmc: wdt-kick: feed %u: 0x%08x -> 0x%08x\n", feed, before, after);
    }
    IOSleep(kWdtFeedMs);
  }
  IOLog("NativeSdmmc: wdt-kick: %u s elapsed\n", seconds);
}

// Provider-less ApplePMGRNub to satisfy AMFI on non-Apple SoC.
constexpr unsigned kPmgrNubClassSize = 0x740;
constexpr unsigned kPmgrNubProviderOffset = 0x88;

void pmgrNubPublisher(void *, wait_result_t) {
  kern_return_t loaded = OSKextLoadKextWithIdentifier("com.apple.driver.ApplePMGR");
  const OSMetaClass *meta = nullptr;
  for (unsigned tries = 0; tries < 100 && !meta; ++tries) {
    const OSSymbol *name = OSSymbol::withCString("ApplePMGRNub");
    meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    if (!meta) IOSleep(100);
  }
  if (!meta) {
    IOLog("NativeSdmmc: pmgr-nub: no ApplePMGRNub (load 0x%x)\n", loaded);
    return;
  }
  if (meta->getClassSize() != kPmgrNubClassSize) {
    IOLog("NativeSdmmc: pmgr-nub: ApplePMGRNub size 0x%x != 0x%x\n", meta->getClassSize(), kPmgrNubClassSize);
    return;
  }
  OSObject *object = meta->alloc();
  IOService *nub = OSDynamicCast(IOService, object);
  IOService *platform = IOService::getPlatform();
  if (!nub || !platform || !nub->init(static_cast<OSDictionary *>(nullptr)) || !nub->attach(platform)) {
    if (object) object->release();
    return;
  }
  uintptr_t provider = 0;
  memcpy(&provider, reinterpret_cast<const char *>(nub) + kPmgrNubProviderOffset, sizeof(provider));
  if (provider) {
    nub->detach(platform);
    nub->release();
    return;
  }
  nub->registerService(kIOServiceSynchronous);
  IOLog("NativeSdmmc: pmgr-nub: published provider-less ApplePMGRNub\n");
}

bool originalStorageClassMatches() {
  const OSMetaClass *base = &IOBlockStorageDevice::gMetaClass;
  const OSMetaClass *service = &IOService::gMetaClass;
  unsigned baseSize = base->getClassSize(), serviceSize = service->getClassSize();
  bool linked = base->getSuperClass() == service;
  IOLog("NativeSdmmc: IOBlockStorageDevice size 0x%x (expect 0x%x), IOService 0x%x (expect 0x%x), parent %s\n",
        baseSize, static_cast<unsigned>(sizeof(IOBlockStorageDevice)), serviceSize, static_cast<unsigned>(sizeof(IOService)),
        linked ? "ok" : "WRONG");
  return baseSize == sizeof(IOBlockStorageDevice) && serviceSize == sizeof(IOService) && linked;
}

}  // namespace

NativeSdmmcBlock *NativeSdmmc::publishWindow(const char *label, uint64_t first, uint64_t blocks, unsigned role, bool writable) {
  if (!originalStorageClassMatches()) return nullptr;
  NativeSdmmcBlock *device = OSTypeAlloc(NativeSdmmcBlock);
  if (!device || !device->init(static_cast<OSDictionary *>(nullptr)) || !device->configure(this, label, first, blocks, writable) ||
      !device->attach(this)) {
    if (device) device->release();
    return nullptr;
  }
  NativeSdmmcBlock **slot = role == 1 ? &gOsWindow : role == 2 ? &gSystemOsWindow : role == 3 ? &gDataWindow : nullptr;
  if (slot) __atomic_store_n(slot, device, __ATOMIC_RELEASE);
  if (!device->start(this)) {
    if (slot) __atomic_store_n(slot, static_cast<NativeSdmmcBlock *>(nullptr), __ATOMIC_RELEASE);
    device->detach(this);
    device->release();
    return nullptr;
  }
  __atomic_fetch_add(&native_emmc_blocks_published, 1, __ATOMIC_RELAXED);
  IOLog("NativeSdmmc: published %s: lba %llu + %llu blocks (%llu MiB), %s\n", device->windowLabel(), ull(first), ull(blocks),
        ull(blocks >> 11), writable ? "WRITABLE" : "read-only");
  return device;
}

static NativeSdmmcBlock *publishRamDisk(IOService *provider, const char *label, uint8_t *memory, uint64_t bytes) {
  if (!originalStorageClassMatches()) return nullptr;
  NativeSdmmcBlock *device = OSTypeAlloc(NativeSdmmcBlock);
  if (!device || !device->init(static_cast<OSDictionary *>(nullptr)) || !device->configureRam(label, memory, bytes) ||
      !device->attach(provider)) {
    if (device) device->release();
    return nullptr;
  }
  __atomic_store_n(&gDataWindow, device, __ATOMIC_RELEASE);
  if (!device->start(provider)) {
    __atomic_store_n(&gDataWindow, static_cast<NativeSdmmcBlock *>(nullptr), __ATOMIC_RELEASE);
    device->detach(provider);
    device->release();
    return nullptr;
  }
  __atomic_fetch_add(&native_emmc_blocks_published, 1, __ATOMIC_RELAXED);
  native_emmc_data_ready = 1;
  IOLog("NativeSdmmc: published %s: RAM %p + %llu bytes (%llu MiB), writable\n", device->windowLabel(),
        static_cast<void *>(memory), ull(bytes), ull(bytes >> 20));
  return device;
}

static uint8_t *dataDiskRange(uint64_t &bytes, bool &packed) {
  bytes = 0;
  packed = false;
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) {
    IOLog("NativeSdmmc: data-ram: no /chosen/memory-map\n");
    return nullptr;
  }
  OSData *range = OSDynamicCast(OSData, map->getProperty("PackedRAMDisk"));
  if (range) {
    packed = true;
  } else {
    range = OSDynamicCast(OSData, map->getProperty("RAMDisk"));
  }
  uint64_t physical = 0, size = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&size, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  if (!size) {
    IOLog("NativeSdmmc: data-ram: no RAMDisk/PackedRAMDisk in payload\n");
    return nullptr;
  }
  const bool badSize = packed ? (size < 32 || size > sdmmc::kSeedMaxPackedInput) : (size > 0x80000000ull || (size & 4095));
  if (badSize || (physical & 4095) || physical < gPhysBase || size > gPhysSize ||
      physical - gPhysBase > gPhysSize - size) {
    IOLog("NativeSdmmc: data-ram: %s %#llx + %#llx outside kernel RAM (%#lx + %#lx)\n",
          packed ? "PackedRAMDisk" : "RAMDisk", ull(physical), ull(size), gPhysBase, gPhysSize);
    return nullptr;
  }
  uint8_t *memory = reinterpret_cast<uint8_t *>(ml_static_ptovirt(static_cast<vm_offset_t>(physical)));
  if (!memory) return nullptr;
  bytes = size;
  if (packed || sdmmc::isPackedSeed(memory, size)) {
    packed = true;
    IOLog("NativeSdmmc: data-ram: PackedRAMDisk phys %#llx (%llu B, %llu KiB) magic=%c%c%c%c%c%c%c%c\n",
          ull(physical), ull(size), ull(size >> 10),
          memory[0], memory[1], memory[2], memory[3], memory[4], memory[5], memory[6], memory[7]);
  } else {
    IOLog("NativeSdmmc: data-ram: RAMDisk phys %#llx (%llu MiB) NXSB=%02x%02x%02x%02x\n",
          ull(physical), ull(size >> 20), memory[32], memory[33], memory[34], memory[35]);
  }
  return memory;
}

static uint8_t *growDataDisk(uint8_t *seed, uint64_t &bytes) {
  const uint64_t wanted = static_cast<uint64_t>(bootArg("sdmmc-data-size", 0)) << 20;
  if (!wanted || wanted == bytes) return seed;
  if (wanted < bytes || wanted > (4ull << 30)) return seed;
  IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, wanted, page_size);
  uint8_t *grown = memory ? static_cast<uint8_t *>(memory->getBytesNoCopy()) : nullptr;
  if (!grown) {
    if (memory) memory->release();
    return seed;
  }
  memcpy(grown, seed, bytes);
  bzero(grown + bytes, wanted - bytes);
  IOLog("NativeSdmmc: data-ram: grown to %llu MiB (seed %llu MiB)\n", ull(wanted >> 20), ull(bytes >> 20));
  bytes = wanted;
  return grown;
}

static void dataDiskPublisher(void *, wait_result_t) {
  uint64_t bytes = 0;
  bool packed = false;
  uint8_t *memory = dataDiskRange(bytes, packed);
  if (!memory) return;
  if (packed) {
    IOLog("NativeSdmmc: data-ram: packed DBRDISK1 seed requires sdmmc-data-persist=1; RAM disk skipped\n");
    return;
  }
  memory = growDataDisk(memory, bytes);
  IOService *platform = IOService::getPlatform();
  if (!platform) return;
  NativeSdmmcBlock *device = publishRamDisk(platform, "Data", memory, bytes);
  if (!device) return;
  unsigned media = settleMedia(device, 20);
  IOLog("NativeSdmmc: Data RAM settled with %u IOMedia\n", media);
  mediaBelow(device, true);
}

namespace {

constexpr uint32_t kDataHeaderBlocks = 2048;
constexpr uint64_t kDataMarginBlocks = 131072;
constexpr uint64_t kDataMaxBytes = 64ull << 30;
constexpr uint32_t kDataVersion = 1;
constexpr uint32_t kDataFormatting = 1, kDataReady = 2;
constexpr char kDataMagic[8] = {'F', 'Y', 'D', 'E', 'D', 'A', 'T', '1'};

struct DataHeader {
  uint32_t version = 0, state = 0;
  uint64_t dataBlocks = 0, seedBytes = 0;
  uint32_t seedCrc = 0, generation = 0;
};

void encodeDataHeader(uint8_t (&block)[sdmmc::kBlockBytes], const DataHeader &header) {
  bzero(block, sizeof(block));
  memcpy(block, kDataMagic, 8);
  memcpy(block + 8, &header.version, 4);
  memcpy(block + 12, &header.state, 4);
  memcpy(block + 16, &header.dataBlocks, 8);
  memcpy(block + 24, &header.seedBytes, 8);
  memcpy(block + 32, &header.seedCrc, 4);
  memcpy(block + 36, &header.generation, 4);
  const uint32_t crc = sdmmc::crc32(block, 508);
  memcpy(block + 508, &crc, 4);
}

bool decodeDataHeader(const uint8_t (&block)[sdmmc::kBlockBytes], DataHeader &header) {
  if (memcmp(block, kDataMagic, 8)) return false;
  uint32_t crc = 0;
  memcpy(&crc, block + 508, 4);
  if (crc != sdmmc::crc32(block, 508)) return false;
  memcpy(&header.version, block + 8, 4);
  memcpy(&header.state, block + 12, 4);
  memcpy(&header.dataBlocks, block + 16, 8);
  memcpy(&header.seedBytes, block + 24, 8);
  memcpy(&header.seedCrc, block + 32, 4);
  memcpy(&header.generation, block + 36, 4);
  return true;
}

}  // namespace

bool NativeSdmmc::formatData(uint64_t windowFirst, uint64_t dataBlocks, const uint8_t *seed, uint64_t seedBytes,
                             const sdmmc::SeedInfo &seedInfo, uint32_t seedCrc, uint32_t generation) {
  const uint64_t begin = nowUs();
  const uint64_t dataFirst = windowFirst + kDataHeaderBlocks;
  alignas(8) uint8_t block[sdmmc::kBlockBytes];
  uint8_t *buffer = static_cast<uint8_t *>(IOMallocData(kChunkBytes));
  if (!buffer) return false;
  bool ok = true;
  DataHeader header;
  header.version = kDataVersion;
  header.state = kDataFormatting;
  header.dataBlocks = dataBlocks;
  header.seedBytes = seedBytes;
  header.seedCrc = seedCrc;
  header.generation = generation;
  encodeDataHeader(block, header);
  if (writeBlocks(windowFirst, 1, block) != kIOReturnSuccess || flush() != kIOReturnSuccess) ok = false;

  const uint64_t zeroBlocks = seedInfo.zeroEndBytes / sdmmc::kBlockBytes;
  bzero(buffer, kChunkBytes);
  for (uint64_t at = 0; ok && at < zeroBlocks; at += kChunkBlocks) {
    const uint32_t count = static_cast<uint32_t>(zeroBlocks - at < kChunkBlocks ? zeroBlocks - at : kChunkBlocks);
    if (writeBlocks(dataFirst + at, count, buffer) != kIOReturnSuccess) ok = false;
  }
  const uint64_t zeroed = nowUs();

  uint32_t expectedPayloadCrc = 0;
  uint64_t writtenPayloadBytes = 0;
  if (ok) {
    ok = sdmmc::forEachSeedExtent(seed, seedInfo, [&](uint64_t off, const uint8_t *data, uint64_t len) -> bool {
      for (uint64_t at = 0; at < len; at += kChunkBytes) {
        const uint64_t bytes = (len - at < kChunkBytes) ? (len - at) : kChunkBytes;
        memcpy(buffer, data + at, static_cast<size_t>(bytes));
        if (writeBlocks(dataFirst + (off + at) / sdmmc::kBlockBytes,
                        static_cast<uint32_t>(bytes / sdmmc::kBlockBytes), buffer) != kIOReturnSuccess) {
          return false;
        }
        expectedPayloadCrc = sdmmc::crc32(buffer, static_cast<size_t>(bytes), expectedPayloadCrc);
        writtenPayloadBytes += bytes;
      }
      return true;
    });
  }
  if (ok && flush() != kIOReturnSuccess) ok = false;
  if (ok) {
    uint32_t readbackCrc = 0;
    ok = sdmmc::forEachSeedExtent(seed, seedInfo, [&](uint64_t off, const uint8_t *, uint64_t len) -> bool {
      for (uint64_t at = 0; at < len; at += kChunkBytes) {
        const uint64_t bytes = (len - at < kChunkBytes) ? (len - at) : kChunkBytes;
        if (readBlocks(dataFirst + (off + at) / sdmmc::kBlockBytes,
                       static_cast<uint32_t>(bytes / sdmmc::kBlockBytes), buffer) != kIOReturnSuccess) {
          return false;
        }
        readbackCrc = sdmmc::crc32(buffer, static_cast<size_t>(bytes), readbackCrc);
      }
      return true;
    });
    if (ok && readbackCrc != expectedPayloadCrc) {
      IOLog("NativeSdmmc: data: readback crc mismatch 0x%08x != 0x%08x\n", readbackCrc, expectedPayloadCrc);
      ok = false;
    }
  }
  if (ok) {
    header.state = kDataReady;
    encodeDataHeader(block, header);
    if (writeBlocks(windowFirst, 1, block) != kIOReturnSuccess || flush() != kIOReturnSuccess) ok = false;
  }
  IOFreeData(buffer, kChunkBytes);
  IOLog("NativeSdmmc: data: format at lba %llu (zero %llu MiB in %llu ms, %s %llu ext / %llu KiB, total %llu ms): %s\n",
        ull(windowFirst), ull(zeroBlocks >> 11), ull((zeroed - begin) / 1000),
        seedInfo.packed ? "DBRDISK1" : "raw", ull(seedInfo.extentCount), ull(writtenPayloadBytes >> 10),
        ull((nowUs() - begin) / 1000), ok ? "ready" : "FAILED");
  return ok;
}

bool NativeSdmmc::persistentData() {
  uint64_t seedBytes = 0;
  bool packed = false;
  uint8_t *seed = dataDiskRange(seedBytes, packed);
  if (!seed || !rootReady || !userdataLast) return false;

  sdmmc::SeedInfo seedInfo;
  if (!sdmmc::parseSeed(seed, seedBytes, kDataMaxBytes, seedInfo)) {
    IOLog("NativeSdmmc: data: invalid %s seed (%llu B, max container %llu MiB)\n",
          packed ? "DBRDISK1" : "raw", ull(seedBytes), ull(kDataMaxBytes >> 20));
    return false;
  }
  const uint64_t containerBytes = seedInfo.containerBytes;
  const uint64_t dataBlocks = containerBytes / sdmmc::kBlockBytes;
  const uint64_t total = kDataHeaderBlocks + dataBlocks;
  const uint64_t userdataBlocks = userdataLast - userdataFirst + 1;
  if (total > userdataBlocks) {
    IOLog("NativeSdmmc: data: %llu MiB exceeds userdata (%llu MiB)\n", ull(total >> 11), ull(userdataBlocks >> 11));
    return false;
  }
  const uint64_t windowFirst = userdataLast + 1 - total;
  const uint64_t rootEnd = rootLba + (root.imageBytes + sdmmc::kBlockBytes - 1) / sdmmc::kBlockBytes;
  if (windowFirst < rootEnd + kDataMarginBlocks) {
    IOLog("NativeSdmmc: data: windowFirst %llu too close to rootEnd %llu\n", ull(windowFirst), ull(rootEnd));
    return false;
  }
  IOLog("NativeSdmmc: data: window lba %llu..%llu (%llu MiB: 1 MiB hdr + %llu MiB %s APFS, zero %llu MiB), rootEnd %llu\n",
        ull(windowFirst), ull(userdataLast), ull(total >> 11), ull(containerBytes >> 20),
        seedInfo.packed ? "DBRDISK1" : "raw", ull(seedInfo.zeroEndBytes >> 20), ull(rootEnd));

  const uint32_t seedCrc = sdmmc::crc32(seed, static_cast<size_t>(seedBytes));
  alignas(8) uint8_t block[sdmmc::kBlockBytes];
  DataHeader header;
  const bool haveHeader = readBlocks(windowFirst, 1, block) == kIOReturnSuccess && decodeDataHeader(block, header);
  const bool reset = bootArg("sdmmc-data-reset", 0) != 0;
  const bool keep = haveHeader && !reset && header.version == kDataVersion && header.state == kDataReady && header.dataBlocks == dataBlocks;

  const uint64_t writeUpper = (logLast > userdataLast) ? logLast : userdataLast;
  if (!enableWrites(windowFirst, writeUpper)) return false;
  if (keep) {
    native_emmc_data_seeded = 1;
  } else if (!formatData(windowFirst, dataBlocks, seed, seedBytes, seedInfo, seedCrc, haveHeader ? header.generation + 1 : 1)) {
    if (logLast > logFirst) (void)enableWrites(logFirst, logLast);
    else disableWrites();
    return false;
  }
  native_emmc_data_persistent = 1;
  NativeSdmmcBlock *device = publishWindow("Data", windowFirst + kDataHeaderBlocks, dataBlocks, 3, true);
  if (!device) {
    native_emmc_data_persistent = 0;
    native_emmc_data_seeded = 0;
    if (logLast > logFirst) (void)enableWrites(logFirst, logLast);
    else disableWrites();
    return false;
  }
  native_emmc_data_ready = 1;
  unsigned media = settleMedia(device, 20);
  IOLog("NativeSdmmc: persistent Data settled with %u IOMedia\n", media);
  mediaBelow(device, true);
  return true;
}

void NativeSdmmc::dataPublisher(void *self, wait_result_t) {
  NativeSdmmc *controller = static_cast<NativeSdmmc *>(self);
  if (!controller->persistentData()) {
    IOLog("NativeSdmmc: persistent Data unavailable, falling back to RAM disk\n");
    if (bootArg("sdmmc-data-ram", 1)) dataDiskPublisher(nullptr, 0);
  }
  // Publish SystemOS and OS after persistent Data settles on disk0 so MobileGestalt
  // TotalDiskCapacity (BSD Unit 0) reflects the full persistent Data volume instead of SystemOS.
  controller->publishRoot();
  controller->release();
}

static bool publishBootManifestHash(const sdmmc::RootManifest &manifest) {
  static const char domain[] = "SdmmcRootImage.OwnerBootSet.v1";
  const sdmmc::RootWindow *os = nullptr, *system = nullptr;
  for (unsigned i = 0; i < manifest.count; ++i) {
    if (sdmmc::sameName(manifest.window[i].name, "OS")) os = &manifest.window[i];
    if (sdmmc::sameName(manifest.window[i].name, "SystemOS")) system = &manifest.window[i];
  }
  if (!os || !system) return false;
  const uint8_t osRole = 1, systemRole = 2;
  uint8_t digest[SHA384_DIGEST_LENGTH];
  SHA384_CTX context;
  SHA384_Init(&context);
  SHA384_Update(&context, domain, sizeof(domain));
  SHA384_Update(&context, &osRole, sizeof(osRole));
  SHA384_Update(&context, os->sha256, sizeof(os->sha256));
  SHA384_Update(&context, &systemRole, sizeof(systemRole));
  SHA384_Update(&context, system->sha256, sizeof(system->sha256));
  SHA384_Final(digest, &context);

  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen) return false;
  bool published = false;
  if (!chosen->getProperty("boot-manifest-hash") && !chosen->getProperty("owner-boot-manifest-domain")) {
    OSData *value = OSData::withBytes(digest, sizeof(digest));
    OSData *tag = OSData::withBytes(domain, sizeof(domain));
    published = value && tag && chosen->setProperty("owner-boot-manifest-domain", tag) && chosen->setProperty("boot-manifest-hash", value);
    OSSafeReleaseNULL(tag);
    OSSafeReleaseNULL(value);
  }
  chosen->release();
  if (published) IOLog("NativeSdmmc: boot-manifest-hash published in /chosen\n");
  return published;
}

bool NativeSdmmc::findRoot() {
  rootLba = bootArg64("sdmmc-root-lba", userdataFirst);
  if (!userdataLast || rootLba < userdataFirst || rootLba > userdataLast) return false;
  uint8_t *page = static_cast<uint8_t *>(IOMallocData(sdmmc::kRootManifestBytes));
  if (!page) return false;
  bool usable = false;
  if (host.readBlocks(rootLba, sdmmc::kRootManifestBytes / sdmmc::kBlockBytes, page) != sdmmc::kOk) {
    IOLog("NativeSdmmc: cannot read root manifest at lba %llu\n", ull(rootLba));
  } else {
    const uint64_t partitionBytes = (userdataLast - rootLba + 1) * sdmmc::kBlockBytes;
    int status = sdmmc::parseRootManifest(page, partitionBytes, sha256, root);
    native_emmc_root_status = status;
    if (status != sdmmc::kRootOk) {
      IOLog("NativeSdmmc: lba %llu has no valid root image: %s\n", ull(rootLba), sdmmc::rootStatusName(status));
    } else {
      IOLog("NativeSdmmc: SHNGROOT at lba %llu: %u windows (%llu MiB)\n", ull(rootLba), root.count, ull(root.imageBytes >> 20));
      for (unsigned i = 0; i < root.count; ++i) {
        IOLog("NativeSdmmc:   window \"%s\" off 0x%llx size %llu MiB\n", root.window[i].name,
              ull(root.window[i].offset), ull(root.window[i].size >> 20));
      }
      usable = sdmmc::buildRootPlan(root, rootPlan);
      if (usable && bootArg("sdmmc-boot-manifest", 1)) publishBootManifestHash(root);
    }
  }
  IOFreeData(page, sdmmc::kRootManifestBytes);
  return usable;
}

void NativeSdmmc::publishRoot() {
  for (unsigned position = 0; position < rootPlan.count; ++position) {
    const sdmmc::RootWindow &window = root.window[rootPlan.order[position]];
    NativeSdmmcBlock *device = publishWindow(window.name, rootLba + window.offset / sdmmc::kBlockBytes,
                                             window.size / sdmmc::kBlockBytes,
                                             sdmmc::sameName(window.name, "OS") ? 1u : sdmmc::sameName(window.name, "SystemOS") ? 2u : 0u);
    if (!device) return;
    __atomic_fetch_add(&native_emmc_root_windows, 1, __ATOMIC_RELAXED);
    unsigned media = settleMedia(device, 20);
    IOLog("NativeSdmmc: %s settled with %u IOMedia\n", window.name, media);
    mediaBelow(device, true);
  }
  IOLog("NativeSdmmc: all %u root windows published\n", rootPlan.count);
}

void NativeSdmmc::rootPublisher(void *self, wait_result_t) {
  NativeSdmmc *controller = static_cast<NativeSdmmc *>(self);
  controller->publishRoot();
  controller->release();
}

// ---- Kernel C ABI hooks (kept with native_emmc_* names for rk3588-root-trust + evb10-userland-mounts) ----
extern "C" int native_emmc_root_trusted(int32_t dev) {
  const uint32_t major = (static_cast<uint32_t>(dev) >> 24) & 0xff, minor = static_cast<uint32_t>(dev) & 0xffffff;
  NativeSdmmcBlock *window = __atomic_load_n(&gOsWindow, __ATOMIC_ACQUIRE);
  if (!window) return 0;
  char name[32] = {};
  bool writable = true;
  if (!mediaByDevice(window, major, minor, name, writable) || writable) return 0;
  if (!bootArg("sdmmc-root-trust", 0) && !bootArg("emmc-root-trust", 0)) return 0;
  IOLog("NativeSdmmc: root %u,%u (%s) accepted (sdmmc-root-trust=1)\n", major, minor, name);
  return 1;
}

extern "C" int native_emmc_volume_device(const char *uuid, int32_t *dev, char *path, size_t pathSize) {
  NativeSdmmcBlock *window = __atomic_load_n(&gSystemOsWindow, __ATOMIC_ACQUIRE);
  if (!window || !uuid || !dev || !path || pathSize < 16) return 0;
  if (!bootArg("sdmmc-root-trust", 0) && !bootArg("emmc-root-trust", 0)) return 0;
  uint32_t major = 0, minor = 0;
  char name[32] = {};
  bool writable = true;
  if (!mediaByUuid(window, uuid, major, minor, name, writable) || writable) return 0;
  *dev = static_cast<int32_t>((major << 24) | (minor & 0xffffff));
  snprintf(path, pathSize, "/dev/%s", name);
  IOLog("NativeSdmmc: SystemOS %s -> %s (%u,%u)\n", uuid, path, major, minor);
  return 1;
}

extern "C" int native_emmc_cache_trusted(int32_t dev) {
  const uint32_t major = (static_cast<uint32_t>(dev) >> 24) & 0xff, minor = static_cast<uint32_t>(dev) & 0xffffff;
  NativeSdmmcBlock *window = __atomic_load_n(&gSystemOsWindow, __ATOMIC_ACQUIRE);
  if (!window || (!bootArg("sdmmc-root-trust", 0) && !bootArg("emmc-root-trust", 0))) return 0;
  char name[32] = {};
  bool writable = true;
  if (!mediaByDevice(window, major, minor, name, writable) || writable) return 0;
  return 1;
}

extern "C" int native_emmc_data_device(const char *uuid, int32_t *dev, char *path, size_t pathSize) {
  if (!uuid || !dev || !path || pathSize < 16) return 0;
  const uint32_t seconds = bootArg("sdmmc-data-wait", 60);
  uint32_t major = 0, minor = 0;
  char name[32] = {};
  bool writable = false, found = false;
  NativeSdmmcBlock *window = nullptr;
  for (uint32_t tick = 0; tick <= seconds * 10; ++tick) {
    window = __atomic_load_n(&gDataWindow, __ATOMIC_ACQUIRE);
    if (window && mediaByUuid(window, uuid, major, minor, name, writable)) {
      found = true;
      break;
    }
    if (tick < seconds * 10) IOSleep(100);
  }
  if (!window || !found || !writable) return 0;
  *dev = static_cast<int32_t>((major << 24) | (minor & 0xffffff));
  snprintf(path, pathSize, "/dev/%s", name);
  IOLog("NativeSdmmc: Data %s -> %s (%u,%u), writable\n", uuid, path, major, minor);
  return 1;
}

bool NativeSdmmc::scanGpt() {
  uint8_t *scratch = static_cast<uint8_t *>(IOMallocData(sdmmc::kGptScratchBytes));
  sdmmc::GptEntry *entries = static_cast<sdmmc::GptEntry *>(IOMallocData(sizeof(sdmmc::GptEntry) * sdmmc::kGptMaxEntries));
  if (!scratch || !entries) {
    if (scratch) IOFreeData(scratch, sdmmc::kGptScratchBytes);
    if (entries) IOFreeData(entries, sizeof(sdmmc::GptEntry) * sdmmc::kGptMaxEntries);
    return false;
  }
  sdmmc::GptInfo info;
  int status = sdmmc::readGpt(
      [this](uint64_t lba, uint32_t count, void *out) { return host.readBlocks(lba, count, out) == sdmmc::kOk; },
      scratch, info, entries, sdmmc::kGptMaxEntries);
  if (status == sdmmc::kGptOk) {
    char guid[37];
    sdmmc::formatGuid(info.diskGuid, guid);
    diskBlocks = info.altLba + 1;
    IOLog("NativeSdmmc: GPT disk %s: %llu blocks (%llu MiB), hdr=%s ent=%s\n", guid, ull(diskBlocks), ull(diskBlocks >> 11),
          info.headerCrcOk ? "ok" : "BAD", info.entriesCrcOk ? "ok" : "BAD");
    for (uint32_t i = 0; i < info.used; ++i) {
      const sdmmc::GptEntry &entry = entries[i];
      IOLog("NativeSdmmc:   gpt[%u] \"%s\" lba %llu-%llu (%llu MiB)\n", entry.slot, entry.name, ull(entry.first),
            ull(entry.last), ull(entry.last >= entry.first ? (entry.last - entry.first + 1) >> 11 : 0));
      if (sdmmc::sameName(entry.name, "userdata") && entry.last >= entry.first) {
        userdataFirst = entry.first;
        userdataLast = entry.last;
      } else if (sdmmc::sameName(entry.name, "fydelog") && entry.last >= entry.first) {
        logFirst = entry.first;
        logLast = entry.last;
      }
    }
  } else {
    IOLog("NativeSdmmc: no usable GPT (status %d)\n", status);
  }
  IOFreeData(scratch, sdmmc::kGptScratchBytes);
  IOFreeData(entries, sizeof(sdmmc::GptEntry) * sdmmc::kGptMaxEntries);
  return status == sdmmc::kGptOk;
}

bool NativeSdmmc::probeUserdata() {
  if (!userdataLast) {
    IOLog("NativeSdmmc: no \"userdata\" partition\n");
    return false;
  }
  native_emmc_userdata_first = userdataFirst;
  native_emmc_userdata_last = userdataLast;
  alignas(8) uint8_t block[sdmmc::kBlockBytes];
  if (host.readBlocks(userdataFirst, 1, block) != sdmmc::kOk) return false;
  hexLine("userdata head", userdataFirst, block, 16);

  uint32_t want = bootArg("sdmmc-probe", 128);
  if (!want) {
    const bool multi = bootArg("sdmmc-multi", 1) != 0;
    const bool wantDma = bootArg("sdmmc-dma", 1) != 0;
    host.setMultiBlock(multi);
    native_emmc_multi_block = multi ? 1 : 0;
    host.setDma(wantDma);
    native_emmc_dma = host.dmaEnabled() ? 1 : 0;
    return true;
  }
  const uint32_t chunk = sdmmc::kMaxRunBlocks;
  uint8_t *buffer = static_cast<uint8_t *>(IOMallocData(chunk * sdmmc::kBlockBytes));
  if (!buffer) return false;
  auto pass = [&](uint64_t at, uint32_t &crc, uint64_t &elapsed) {
    crc = 0;
    uint64_t begin = nowUs();
    for (uint32_t done = 0; done < want; done += chunk) {
      uint32_t n = want - done < chunk ? want - done : chunk;
      if (host.readBlocks(at + done, n, buffer) != sdmmc::kOk) return false;
      crc = sdmmc::crc32(buffer, n * sdmmc::kBlockBytes, crc);
    }
    elapsed = nowUs() - begin;
    return true;
  };
  auto rate = [&](uint64_t us) {
    return us ? ull(static_cast<uint64_t>(want) * sdmmc::kBlockBytes * 1000000ull / 1024 / us) : 0ull;
  };
  uint32_t crcA = 0, crcB = 0, crcC = 0, crcD = 0;
  uint64_t usA = 0, usB = 0, usC = 0, usD = 0;
  bool probeOk = false;
  host.setDma(false);
  host.setMultiBlock(false);
  if (pass(userdataFirst, crcA, usA) && pass(userdataFirst, crcB, usB)) {
    probeOk = (crcA == crcB);
    IOLog("NativeSdmmc: probe %u blocks 1-by-1: crc 0x%08x/0x%08x (%s) %llu KiB/s\n", want, crcA, crcB,
          probeOk ? "ok" : "MISMATCH", rate(usA));
    if (probeOk && bootArg("sdmmc-multi", 1)) {
      host.setMultiBlock(true);
      bool ranOk = pass(userdataFirst, crcC, usC);
      bool keep = ranOk && crcC == crcA && host.runFailures() == 0;
      IOLog("NativeSdmmc: probe %u blocks multi(%u): %s crc 0x%08x (%s) %llu KiB/s\n", want, chunk,
            ranOk ? "ok" : "FAIL", crcC, crcC == crcA ? "match" : "MISMATCH", rate(usC));
      host.setMultiBlock(keep);
      native_emmc_multi_block = keep ? 1 : 0;
      if (keep && bootArg("sdmmc-dma", 1)) {
        host.setDma(true);
        if (host.dmaEnabled()) {
          bool dmaOk = pass(userdataFirst, crcD, usD);
          bool keepDma = dmaOk && crcD == crcA && host.dmaFailures() == 0;
          IOLog("NativeSdmmc: probe %u blocks dma(%u): %s crc 0x%08x (%s) %llu KiB/s\n", want, chunk,
                dmaOk ? "ok" : "FAIL", crcD, crcD == crcA ? "match" : "MISMATCH", rate(usD));
          host.setDma(keepDma);
          native_emmc_dma = keepDma ? 1 : 0;
        }
      }
    }
  }
  IOFreeData(buffer, chunk * sdmmc::kBlockBytes);
  return probeOk;
}

static void startDataRamThread() {
  if (!bootArg("sdmmc-data-ram", 1)) return;
  thread_t thread = nullptr;
  if (kernel_thread_start(dataDiskPublisher, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

namespace {

constexpr char kLogSuperMagic[8] = {'F', 'Y', 'D', 'E', 'L', 'O', 'G', '2'};
constexpr char kLogSlotMagic[8] = {'F', 'Y', 'D', 'E', 'S', 'L', 'T', '1'};
constexpr uint32_t kLogSuperBlocks = 8;      // 4 KiB header area at start of fydelog partition
constexpr uint32_t kLogSlotBlocks = 8192;    // 4 MiB per boot session (512 MiB holds 127 sessions)
constexpr uint32_t kLogFlushChunk = 64u * 1024u;

struct LogSuper {
  uint32_t version = 2;
  uint32_t slotBlocks = kLogSlotBlocks;
  uint32_t maxSlots = 0;
  uint32_t bootSeq = 0;
  uint32_t currentSlot = 0;
};

void encodeLogSuper(uint8_t (&blk)[sdmmc::kBlockBytes], const LogSuper &s) {
  bzero(blk, sizeof(blk));
  memcpy(blk, kLogSuperMagic, 8);
  memcpy(blk + 8, &s.version, 4);
  memcpy(blk + 12, &s.slotBlocks, 4);
  memcpy(blk + 16, &s.maxSlots, 4);
  memcpy(blk + 20, &s.bootSeq, 4);
  memcpy(blk + 24, &s.currentSlot, 4);
  const uint32_t crc = sdmmc::crc32(blk, 508);
  memcpy(blk + 508, &crc, 4);
}

bool decodeLogSuper(const uint8_t (&blk)[sdmmc::kBlockBytes], LogSuper &s) {
  if (memcmp(blk, kLogSuperMagic, 8) != 0) return false;
  uint32_t crc = 0;
  memcpy(&crc, blk + 508, 4);
  if (crc != sdmmc::crc32(blk, 508)) return false;
  memcpy(&s.version, blk + 8, 4);
  memcpy(&s.slotBlocks, blk + 12, 4);
  memcpy(&s.maxSlots, blk + 16, 4);
  memcpy(&s.bootSeq, blk + 20, 4);
  memcpy(&s.currentSlot, blk + 24, 4);
  return s.version == 2 && s.slotBlocks == kLogSlotBlocks && s.maxSlots > 0;
}

void encodeLogSlotHdr(uint8_t (&blk)[sdmmc::kBlockBytes], uint32_t bootSeq, uint64_t bytesWritten, uint64_t uptimeSec,
                      uint64_t rtcEpoch) {
  bzero(blk, sizeof(blk));
  memcpy(blk, kLogSlotMagic, 8);
  memcpy(blk + 8, &bootSeq, 4);
  const uint32_t flags = 1u;
  memcpy(blk + 12, &flags, 4);
  memcpy(blk + 16, &bytesWritten, 8);
  memcpy(blk + 24, &uptimeSec, 8);
  memcpy(blk + 32, &rtcEpoch, 8);
  const uint32_t crc = sdmmc::crc32(blk, 508);
  memcpy(blk + 508, &crc, 4);
}

}  // namespace

static NativeSdmmc *volatile gKlogController = nullptr;
static volatile int gKlogInFlush = 0;
static uint64_t gKlogSlotLba = 0;
static uint64_t gKlogMaxPayload = 0;
static uint64_t gKlogFlushed = 0;
static uint32_t gKlogRingSize = 0;
static uint32_t gKlogBootSeq = 0;
static uint8_t *gKlogScratch = nullptr;

void NativeSdmmc::flushKlogNow(bool shuttingDown) {
  if (!gKlogScratch || !gKlogRingSize || !gKlogSlotLba) return;
  if (shuttingDown) {
    for (unsigned wait = 0; wait < 200; ++wait) {
      if (__atomic_exchange_n(&gKlogInFlush, 1, __ATOMIC_ACQ_REL) == 0) goto acquired;
      IODelay(1000);
    }
    return;
  }
  if (__atomic_exchange_n(&gKlogInFlush, 1, __ATOMIC_ACQ_REL) != 0) return;

acquired:
  uint64_t head = __atomic_load_n(&fydetab_klog_head, __ATOMIC_ACQUIRE);
  if (head > gKlogMaxPayload) head = gKlogMaxPayload;
  if (head > gKlogFlushed) {
    // Write starting at the sector boundary of `gKlogFlushed` so partial last sectors stay cleanly contiguous.
    uint64_t startByte = gKlogFlushed & ~static_cast<uint64_t>(sdmmc::kBlockBytes - 1u);
    const uint64_t oldestAvail = (head > gKlogRingSize) ? (head - gKlogRingSize) : 0;
    if (startByte < oldestAvail) {
      startByte = (oldestAvail + sdmmc::kBlockBytes - 1u) & ~static_cast<uint64_t>(sdmmc::kBlockBytes - 1u);
    }
    bool writeOk = true;
    for (uint64_t pos = startByte; pos < head && writeOk; pos += kLogFlushChunk) {
      const uint64_t rawBytes = (head - pos > kLogFlushChunk) ? kLogFlushChunk : (head - pos);
      const uint32_t sectors = static_cast<uint32_t>((rawBytes + sdmmc::kBlockBytes - 1u) / sdmmc::kBlockBytes);
      const uint32_t paddedBytes = sectors * sdmmc::kBlockBytes;
      for (uint64_t i = 0; i < rawBytes; ++i) {
        gKlogScratch[i] = static_cast<uint8_t>(fydetab_klog_buf[(pos + i) & (gKlogRingSize - 1u)]);
      }
      if (paddedBytes > rawBytes) bzero(gKlogScratch + rawBytes, paddedBytes - rawBytes);
      if (writeBlocks(gKlogSlotLba + 1u + (pos / sdmmc::kBlockBytes), sectors, gKlogScratch, shuttingDown) !=
          kIOReturnSuccess) {
        writeOk = false;
      }
    }
    if (writeOk) {
      gKlogFlushed = head;
      alignas(8) uint8_t hdrBlk[sdmmc::kBlockBytes];
      clock_sec_t calSec = 0;
      clock_usec_t calUsec = 0;
      clock_get_calendar_microtime(&calSec, &calUsec);
      encodeLogSlotHdr(hdrBlk, gKlogBootSeq, gKlogFlushed, nowUs() / 1000000ull, static_cast<uint64_t>(calSec));
      (void)writeBlocks(gKlogSlotLba, 1, hdrBlk, shuttingDown);
      (void)flush(shuttingDown);
    }
  }
  __atomic_store_n(&gKlogInFlush, 0, __ATOMIC_RELEASE);
}

extern "C" void fydetab_klog_flush_now(void) {
  NativeSdmmc *controller = gKlogController;
  if (controller) controller->flushKlogNow(true);
}

void NativeSdmmc::runKlogFlusher() {
  if (!&fydetab_klog_buf || !&fydetab_klog_head || !&fydetab_klog_size) return;
  const uint32_t ringSize = fydetab_klog_size;
  if (!ringSize || (ringSize & (ringSize - 1u)) != 0) return;
  const uint64_t totalBlocks = logLast - logFirst + 1;
  if (totalBlocks < kLogSuperBlocks + kLogSlotBlocks) return;
  const uint32_t maxSlots = static_cast<uint32_t>((totalBlocks - kLogSuperBlocks) / kLogSlotBlocks);
  if (!maxSlots) return;

  alignas(8) uint8_t blk[sdmmc::kBlockBytes];
  LogSuper super;
  if (readBlocks(logFirst, 1, blk) == kIOReturnSuccess && decodeLogSuper(blk, super)) {
    super.bootSeq += 1u;
  } else {
    super.bootSeq = 1u;
  }
  super.version = 2u;
  super.slotBlocks = kLogSlotBlocks;
  super.maxSlots = maxSlots;
  super.currentSlot = (super.bootSeq - 1u) % maxSlots;
  const uint64_t slotLba = logFirst + kLogSuperBlocks + static_cast<uint64_t>(super.currentSlot) * kLogSlotBlocks;
  const uint64_t maxPayload = static_cast<uint64_t>(kLogSlotBlocks - 1u) * sdmmc::kBlockBytes;

  encodeLogSuper(blk, super);
  if (writeBlocks(logFirst, 1, blk) != kIOReturnSuccess) {
    IOLog("NativeSdmmc: fydelog: failed to write superblock at lba %llu\n", ull(logFirst));
    return;
  }
  encodeLogSlotHdr(blk, super.bootSeq, 0, 0, 0);
  (void)writeBlocks(slotLba, 1, blk);
  (void)flush();

  IOLog("NativeSdmmc: fydelog: %llu MiB raw log partition online (boot #%u -> slot %u/%u at lba %llu)\n",
        ull(totalBlocks >> 11), super.bootSeq, super.currentSlot, maxSlots, ull(slotLba));

  uint8_t *scratch = static_cast<uint8_t *>(IOMallocData(kLogFlushChunk));
  if (!scratch) return;
  gKlogSlotLba = slotLba;
  gKlogMaxPayload = maxPayload;
  gKlogFlushed = 0;
  gKlogRingSize = ringSize;
  gKlogBootSeq = super.bootSeq;
  gKlogScratch = scratch;
  __asm__ volatile("dmb ish" ::: "memory");
  gKlogController = this;

  for (;;) {
    flushKlogNow(false);
    IOSleep(2000);
  }
}

void NativeSdmmc::klogFlusher(void *self, wait_result_t) {
  NativeSdmmc *controller = static_cast<NativeSdmmc *>(self);
  controller->runKlogFlusher();
  controller->release();
}

bool NativeSdmmc::start(IOService *provider) {
  if (!IOService::start(provider)) return false;

  if (uint32_t kick = bootArg("wdt-kick", 0)) {
    thread_t thread = nullptr;
    if (kernel_thread_start(wdtKicker, reinterpret_cast<void *>(static_cast<uintptr_t>(kick)), &thread) == KERN_SUCCESS)
      thread_deallocate(thread);
  }
  if (bootArg("pmgr-nub", 1)) {
    thread_t thread = nullptr;
    if (kernel_thread_start(pmgrNubPublisher, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  }
  // Register HYM8563 hardware RTC early so wall-clock time is real before APFS/SpringBoard start.
  if (&fydetab_rtc_early_init) fydetab_rtc_early_init();
  // Start magnetic folio keyboard/touchpad OHCI+Hub driver early (works in Phase 2 console & Phase 3 GUI).
  if (&fydetab_usb_start) fydetab_usb_start();

  const uint32_t mode = bootArg("sdmmc", 1);
  const bool persist = mode == 4 && bootArg("sdmmc-data-persist", 0) != 0;
  struct DataFallback {
    bool armed;
    ~DataFallback() {
      if (armed) startDataRamThread();
    }
  } dataFallback = {persist};
  if (!persist) startDataRamThread();
  if (mode == 0) {
    IOLog("NativeSdmmc: disabled by sdmmc=0\n");
    return false;
  }

  mapping = provider->mapDeviceMemoryWithIndex(0, kIOMapAnywhere | kIOMapInhibitCache);
  if (!mapping || mapping->getLength() < 0x1000) {
    IOLog("NativeSdmmc: cannot map DW-MSHC registers\n");
    return false;
  }
  IOLog("NativeSdmmc: %s regs phys 0x%llx len 0x%llx\n", provider->getName(),
        ull(mapping->getPhysicalAddress()), ull(mapping->getLength()));

  ensureSdmmcPins();
  uint64_t cclkBefore = 0, cclkAfter = 0;
  const bool gotBefore = scmiSdClockGet(cclkBefore);
  const uint32_t wantCclkMhz = bootArg("sdmmc-cclk", 100);
  bool gotAfter = false;
  if (wantCclkMhz >= 24 && wantCclkMhz <= 200) {
    const int setRc = scmiSdClockSet(static_cast<uint64_t>(wantCclkMhz) * 1000000ull);
    gotAfter = scmiSdClockGet(cclkAfter);
    IOLog("NativeSdmmc: SCMI CCLK_SD: %llu -> %llu Hz (req %u MHz, rc=%d, bus=%u kHz)\n",
          ull(cclkBefore), ull(cclkAfter), wantCclkMhz, setRc,
          static_cast<unsigned>((gotAfter ? cclkAfter : cclkBefore) / 2000ull));
  } else if (gotBefore) {
    IOLog("NativeSdmmc: SCMI CCLK_SD kept at %llu Hz (bus=%u kHz)\n",
          ull(cclkBefore), static_cast<unsigned>(cclkBefore / 2000ull));
  }
  // Account for Rockchip's fixed hardware /2 divider (CRU_SD_CLKGEN_DIV = 2): bus_hz = cclk / 2.
  const uint64_t activeCclk = (gotAfter && cclkAfter >= 10000000ull) ? cclkAfter
                             : (gotBefore && cclkBefore >= 10000000ull) ? cclkBefore : 52000000ull;
  const uint32_t baseBusClkKhz = static_cast<uint32_t>(activeCclk / 2000ull);

  host.attach(&kPlatform, reinterpret_cast<void *>(static_cast<uintptr_t>(mapping->getVirtualAddress())), baseBusClkKhz);
  if (bootArg("sdmmc-dma", 1)) {
    if (vm_offset_t dmaVirt = ml_io_map_wcomb(static_cast<vm_offset_t>(kSdmmcDmaPhys), kSdmmcDmaTotalBytes)) {
      sdmmc::DmaPool pool;
      pool.descPhys = kSdmmcDmaPhys;
      pool.descVirt = reinterpret_cast<sdmmc::IdmacDesc *>(dmaVirt);
      pool.maxDescs = 64;
      pool.dataPhys = kSdmmcDmaPhys + kSdmmcDmaDescBytes;
      pool.dataVirt = reinterpret_cast<uint8_t *>(dmaVirt + kSdmmcDmaDescBytes);
      pool.maxBytes = kSdmmcDmaDataBytes;
      host.attachDma(pool);
      IOLog("NativeSdmmc: 32-bit IDMAC bounce pool phys 0x%08x (%u KiB)\n", kSdmmcDmaPhys, kSdmmcDmaDataBytes >> 10);
    }
  }
  gate = IOLockAlloc();
  if (!gate) return false;

  host.dump("firmware state");
  const bool wantHs = bootArg("sdmmc-hs", 1) != 0;
  int result = host.identify(wantHs);
  bool gpt = false;
  bool probeOk = false;

  IOLockLock(gate);
  if (result == sdmmc::kOk) {
    gpt = scanGpt();
    if (gpt) probeOk = probeUserdata();
  }
  // Safe automatic fallback: if 50 MHz High-Speed fails identify/GPT/CRC on any card, drop cleanly to 25 MHz DS.
  if ((result != sdmmc::kOk || !gpt || !probeOk) && wantHs && baseBusClkKhz > 30000u) {
    IOLog("NativeSdmmc: 50 MHz verify failed (id=%d gpt=%u probe=%u), falling back to 25 MHz DS\n",
          result, gpt ? 1u : 0u, probeOk ? 1u : 0u);
    host.setDma(false);
    host.setMultiBlock(false);
    result = host.identify(false);
    gpt = (result == sdmmc::kOk) && scanGpt();
    probeOk = gpt && probeUserdata();
  }
  rootReady = false;
  if (result == sdmmc::kOk && gpt && mode == 4) rootReady = findRoot();
  IOLockUnlock(gate);

  if (result != sdmmc::kOk) {
    IOLog("NativeSdmmc: microSD init failed (%s)\n", sdmmc::resultName(result));
    host.dump("after failed identify");
    return false;
  }

  IOLog("NativeSdmmc: %llu blocks read, %llu cmds, %llu retries, %llu failures\n",
        ull(host.stats.blocks), ull(host.stats.commands), ull(host.stats.retries), ull(host.stats.failures));
  if (!gpt) return false;
  native_emmc_ready = 1;
  registerService();

  if (logLast > logFirst + kLogSuperBlocks + kLogSlotBlocks && bootArg("fydetab-klog", 1) && &fydetab_klog_buf) {
    if (enableWrites(logFirst, logLast)) {
      thread_t logThread = nullptr;
      retain();
      if (kernel_thread_start(klogFlusher, this, &logThread) == KERN_SUCCESS) {
        thread_deallocate(logThread);
      } else {
        release();
      }
    }
  }

  bool published = false;
  if (mode == 2) {
    published = publishWindow("SDMMC", 0, diskBlocks) != nullptr;
  } else if (mode == 3) {
    published = userdataLast ? publishWindow("userdata", userdataFirst, userdataLast - userdataFirst + 1) != nullptr : false;
  } else if (mode == 4 && rootReady) {
    if (persist) {
      thread_t dataThread = nullptr;
      retain();
      if (kernel_thread_start(dataPublisher, this, &dataThread) == KERN_SUCCESS) {
        thread_deallocate(dataThread);
        dataFallback.armed = false;
      } else {
        release();
      }
    } else {
      thread_t thread = nullptr;
      retain();
      if (kernel_thread_start(rootPublisher, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
      } else {
        release();
      }
    }
  }
  if (published) {
    thread_t thread = nullptr;
    if (kernel_thread_start(mediaReport, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  }
  return true;
}

void NativeSdmmc::stop(IOService *provider) { IOService::stop(provider); }

void NativeSdmmc::free() {
  if (mapping) { mapping->release(); mapping = nullptr; }
  if (gate) { IOLockFree(gate); gate = nullptr; }
  IOService::free();
}
