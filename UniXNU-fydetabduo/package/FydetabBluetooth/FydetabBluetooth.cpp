// SPDX-License-Identifier: BSD-2-Clause-Patent
// AP6275P Bluetooth. Mode 1 is a one-shot ROM probe. Mode 2 owns UART9
// for the native 21H461 H4 stack and never runs a competing host stack.
#include "BcmAddress.h"
#include "H4Pump.h"
#include "UartSkywalk.h"
#include "../FydetabWifi/nw_abi.h"
#include "bluetooth_fw.inc"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <sys/errno.h>
#include "Uart9Probe.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, uint32_t);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);
extern "C" kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern "C" void thread_deallocate(thread_t);
extern "C" kern_return_t thread_terminate(thread_t);
extern "C" thread_t current_thread(void);

namespace {
using namespace fydetab_bt;

struct BoardIo {
  static constexpr vm_size_t kWindow = 0x4000; // XNU 16 KiB pages, aligned bases.
  vm_offset_t bases[BankCount];

  uint32_t read(Bank bank, unsigned offset) {
    return *reinterpret_cast<volatile uint32_t *>(bases[bank] + offset);
  }
  void write(Bank bank, unsigned offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(bases[bank] + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
  }
  uint64_t nowUs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
  }
  void sleepMs(unsigned ms) { IOSleep(ms); }
  void delayUs(unsigned us) { IODelay(us); }
};

using Port = Uart9Probe<BoardIo>;
constexpr uint32_t kLineSpeed = 1500000;
bool resident;

struct Pipe {
  uint32_t take(uint32_t session, uint8_t *out, uint32_t size) {
    return fydetab_sk_tx(session, out, size);
  }
  uint32_t push(uint32_t session, const uint8_t *bytes, uint32_t size) {
    return fydetab_sk_rx(session, bytes, size);
  }
};

} // namespace

class FydetabBluetooth : public IOService {
  OSDeclareDefaultStructors(FydetabBluetooth)
};
OSDefineMetaClassAndStructors(FydetabBluetooth, IOService)

namespace {
bool readWifi(uint8_t *wifi) {
  // The Wi-Fi driver has its factory address before it starts scanning.
  // Waiting for en0 here would couple Bluetooth boot to the scan duration.
  nw_wifi_status st{};
  nw_wifi_status_get(&st);
  if (usableAddress(st.mac) && !(st.mac[0] & 2u)) {
    memcpy(wifi, st.mac, 6);
    return true;
  }
  auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen) return false;
  OSObject *object = chosen->copyProperty("mac-address-wifi0");
  auto *mac = OSDynamicCast(OSData, object);
  const auto *bytes = mac && mac->getLength() == 6 ?
                      static_cast<const uint8_t *>(mac->getBytesNoCopy()) : nullptr;
  bool ok = usableAddress(bytes) && !(bytes[0] & 2u);
  if (ok) memcpy(wifi, bytes, 6);
  OSSafeReleaseNULL(object);
  chosen->release();
  return ok;
}

bool publish(const Report &report) {
  IOService *platform = IOService::getPlatform();
  auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  auto *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
  auto *service = OSTypeAlloc(FydetabBluetooth);
  uint8_t mac[6];
  for (unsigned i = 0; i < 6; ++i) mac[i] = report.bdAddr[5 - i];
  uint32_t h4 = 1, baud = kLineSpeed;
  bool attached = platform && chosen && node && service && service->init() && service->attach(platform);
  bool ok = false;
  if (attached) {
    service->setName("bluetooth");
    ok = service->setProperty("transport-encoding", &h4, sizeof(h4)) &&
         service->setProperty("transport-speed", &baud, sizeof(baud)) &&
         service->setProperty("local-mac-address", mac, sizeof(mac)) &&
         node->setProperty("local-mac-address", mac, sizeof(mac)) &&
         chosen->setProperty("mac-address-bluetooth0", mac, sizeof(mac)) &&
         service->start(platform);
    if (ok) service->registerService(kIOServiceSynchronous);
    else service->detach(platform);
  }
  OSSafeReleaseNULL(service);
  OSSafeReleaseNULL(node);
  OSSafeReleaseNULL(chosen);
  return ok;
}

const char *bootController(Port &uart, Report &report) {
  uint64_t last = uart.nowUs();
  auto stage = [&](const char *name, const char *failure) {
    const uint64_t now = uart.nowUs();
    if (!failure) fydetab_sk_progress();
    printf("fydetab-bt: init stage=%s ms=%u status=%s\n", name,
           static_cast<unsigned>((now - last) / 1000), failure ? failure : "ok");
    last = now;
  };
  const char *err = uart.open();
  stage("rom", err);
  if (err) return err;
  printf("fydetab-bt: ROM manufacturer=%#x sub=%#x rev=%#x reset=%u tx=%u rx=%u off_ms=%u\n",
         report.version.manufacturer, report.version.subversion, report.version.revision,
         uart.resetAttempts, uart.txBytes, uart.rxBytes, uart.offMs);
  PatchProgress progress{};
  err = downloadBcmPatch(uart, report, kBcmPatch, kBcmPatchSize, progress, fydetab_sk_progress);
  stage("patch", err);
  printf("fydetab-bt: patch records=%u ROM=%#x current=%#x status=%s\n",
         progress.records, progress.rom.revision, report.version.revision, err ? err : "ok");
  if (err) return err;
  err = setBcmLineSpeed(uart, report);
  stage("baud", err);
  if (err) return err;
  uint8_t wifi[6] = {};
  // Use a bounded wait if Wi-Fi is still loading its firmware.
  bool haveWifi = readWifi(wifi);
  for (unsigned i = 0; !haveWifi && i < 100; ++i) {
    uart.sleepMs(20);
    haveWifi = readWifi(wifi);
  }
  stage("wifi", haveWifi ? nullptr : "unavailable");
  err = prepareAddress(uart, report, haveWifi ? wifi : nullptr);
  stage("address", err);
  return err;
}

void logStream(const H4Pump &link, uint64_t nowUs) {
  const auto &c = link.counts;
  printf("fydetab-bt: sk session=%u tx=%u rx=%u events=%u discovery=%u links=%u auth=%u ssp=%u failures=%u op=%#x status=%#x lostSync=%u\n",
         link.session, link.txCount, link.rxCount, c.events, c.discovery, c.connections,
         c.auth, c.paired, c.errors, c.lastFailedOpcode, c.lastStatus, c.unknownType ? 1u : 0u);
  if (c.inqCmd || c.inqRes || c.inqDone || c.rnrCmd || c.rnrOk || c.rnrFail ||
      c.leScanCmd || c.leAdv || c.connCmd || c.errors) {
    char ops[128] = "none";
    int at = 0;
    for (const auto &slot : c.failOps) {
      if (!slot.count || at >= static_cast<int>(sizeof(ops)) - 22) break;
      at += snprintf(ops + at, sizeof(ops) - at, "%s%#x:%#x*%u",
                     at ? "," : "", slot.opcode, slot.status, slot.count);
    }
    printf("fydetab-bt: disc session=%u inqCmd=%u inqRes=%u eir=%u inqDone=%u rnr=%u/%u/%u leScanCmd=%u leAdv=%u connCmd=%u maxRx=%u failOps=%s\n",
           link.session, c.inqCmd, c.inqRes, c.eir, c.inqDone, c.rnrCmd, c.rnrOk, c.rnrFail,
           c.leScanCmd, c.leAdv, c.connCmd, link.maxRxBurst, ops);
  }
  if (c.inqCmd || c.inqAccepted || c.inqRejected || c.inqCancel || c.inqDone || c.txUnknown) {
    printf("fydetab-bt: inquiry session=%u sent=%u accepted=%u rejected=%u cancel=%u cancelOK=%u cancelFail=%u "
           "done=%u doneFail=%u reqMs=%u maxResp=%u leOn=%u leOff=%u leDup=%u txLost=%u upMs=%llu\n",
           link.session, c.inqCmd, c.inqAccepted, c.inqRejected, c.inqCancel, c.inqCancelOK, c.inqCancelFail,
           c.inqDone, c.inqDoneFail, c.inqRequestMs, c.inqMaxResponses, c.leOn, c.leOff, c.leDup,
           c.txUnknown ? 1u : 0u, static_cast<unsigned long long>(nowUs / 1000));
  }
  if (c.encrypted || c.linkErrors)
    printf("fydetab-bt: link session=%u encrypted=%u failures=%u event=%#x status=%#x\n",
           link.session, c.encrypted, c.linkErrors, c.lastLinkEvent, c.lastLinkStatus);
}

const char *serve(Port &uart, Report &report) {
  if (const char *err = bootController(uart, report)) return err;
  int error = fydetab_sk_register(kLineSpeed);
  if (error) {
    printf("fydetab-bt: ctl_register error=%d\n", error);
    return "sk-register";
  }
  if (!publish(report)) return "sk-registry";
  char firmware[64];
  snprintf(firmware, sizeof(firmware), "BCM4362A2 rev=%x sub=%x",
           report.version.revision, report.version.subversion);
  fydetab_sk_result(0, firmware);
  printf("fydetab-bt: UART9 H4 ready speed=%u address=verified %s\n", kLineSpeed, firmware);

  Pipe pipe;
  H4Pump link{};
  uint64_t nextLog = uart.nowUs() + 5000000;
  for (;;) {
    uint32_t session = fydetab_sk_session();
    if (link.session != session) {
      if (link.session) {
        logStream(link, uart.nowUs());
        // A truncated command or pending ACL bytes must not be delivered to
        // a different connection. Hold new connects/BlueTool until the
        // controller finishes resetting and reloading PatchRAM.
        fydetab_sk_resetting();
        const char *resetErr = nullptr;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
          resetErr = uart.close();
          if (!resetErr) resetErr = bootController(uart, report);
          if (!resetErr) break;
          printf("fydetab-bt: reinit attempt=%u failed=%s\n", attempt + 1, resetErr);
          IOSleep(200);
        }
        if (resetErr) return resetErr;
        snprintf(firmware, sizeof(firmware), "BCM4362A2 rev=%x sub=%x",
                 report.version.revision, report.version.subversion);
        fydetab_sk_result(0, firmware);
        session = fydetab_sk_session();
      }
      printf("fydetab-bt: channel generation=%u\n", session);
      nextLog = uart.nowUs() + 5000000;
    }
    if (const char *err = link.drain(uart, pipe, session, uart.io)) return err;
    uint64_t now = uart.nowUs();
    if (link.inquiryChanged() || now >= nextLog) {
      logStream(link, now);
      nextLog = now + (session ? 10000000 : 60000000);
    }
    IOSleep(session ? 1 : 20);
  }
}

void worker(void *, wait_result_t) {
  if (!resident) IOSleep(5000);
  BoardIo io{};
  Report report{};
  Port uart{io, report};
  unsigned mapped = 0;
  for (; mapped < BankCount; ++mapped) {
    io.bases[mapped] = ml_io_map_unmappable(kBase[mapped], BoardIo::kWindow, VM_WIMG_IO);
    if (!io.bases[mapped]) break;
  }
  const char *error = "map-failed";
  if (mapped == BankCount) {
    error = resident ? serve(uart, report) : uart.run();
    if (const char *cleanup = uart.close()) error = cleanup;
  }
  if (resident) fydetab_sk_result(EIO, nullptr);
  while (mapped) ml_io_unmap(io.bases[--mapped], BoardIo::kWindow);
  if (error) {
    printf("fydetab-bt: %s opcode=%#x status=%#x lsr=%#x msr=%#x live_msr=%d reset=%u tx=%u rx=%u off_ms=%u init=%#x/%#x/%#x\n",
           error, report.opcode, report.status, report.lineStatus, report.modemStatus, uart.liveMsr,
           uart.resetAttempts, uart.txBytes, uart.rxBytes, uart.offMs, report.initDr, report.initDdr, report.initExt);
  } else {
    printf("fydetab-bt: probe manufacturer=%#x sub=%#x rev=%#x addressRead=%u\n",
           report.version.manufacturer, report.version.subversion, report.version.revision,
           report.hasBdAddr ? 1u : 0u);
  }
  thread_terminate(current_thread());
}
} // namespace

extern "C" void fydetab_bluetooth_start(void) {
  char option[8] = {};
  if (!PE_parse_boot_arg_str("fydetab-bt", option, sizeof(option)) ||
      (option[0] != '1' && option[0] != '2') || option[1]) return;
  static unsigned started;
  if (__atomic_exchange_n(&started, 1u, __ATOMIC_RELAXED)) return;
  resident = option[0] == '2';
  if (resident) fydetab_sk_begin();
  thread_t thread = nullptr;
  if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS && thread) {
    thread_deallocate(thread);
  } else {
    if (resident) fydetab_sk_result(EIO, nullptr);
    printf("fydetab-bt: worker-start-failed\n");
  }
}
