// SPDX-License-Identifier: BSD-2-Clause-Patent
// Simulate the RK3588S power domains, DMA reservation and MMIO for VencPlatform.cpp.

#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cassert>
#include <cstring>
#include <string>
#include "DmaWindow.h"
#include "Rk3588Venc.h"
#include "core/VencCore.h"
#include "VencTrace.h"
using vm_size_t = size_t;
using vm_offset_t = uintptr_t;
using DTEntry = void *;
using thread_t = void *;
using wait_result_t = int;
using IOLock = int;
static IOLock lock;
IOLock *IOLockAlloc() { return &lock; }
void IOLockFree(IOLock *) {}
void IOLockLock(IOLock *p) {
  assert(p == &lock && !lock);
  lock = 1;
}
void IOLockUnlock(IOLock *p) {
  assert(p == &lock && lock);
  lock = 0;
}
static std::string state;
static uint64_t ranges[16] = {0x40000000, 0xa6180000},
                kept[4] = {0x62000000, 0x200000, 0x6a000000, 48 << 20};
constexpr int kSuccess = 1;
int SecureDTLookupEntry(void *, const char *p, DTEntry *d) {
  assert(!strcmp(p, "/chosen"));
  *d = ranges;
  return state == "nochosen" ? -1 : 1;
}
int SecureDTGetProperty(DTEntry, const char *k, const void **t, unsigned *n) {
  if (!strcmp(k, "darwinboot-loader-inputs"))
    return state == "loader" ? 1 : -1;
  if (!strcmp(k, "darwinboot-memory-outside")) {
    *t = ranges;
    *n = sizeof(ranges);
    return state == "notable" ? -1 : 1;
  }
  if (!strcmp(k, "darwinboot-memory-outside-kept")) {
    *t = kept;
    *n = sizeof(kept);
    return state == "nokept" ? -1 : 1;
  }
  return -1;
}
bool PE_parse_boot_arg_str(const char *k, char *a, size_t) {
  if (!strcmp(k, "outside-unused-pil"))
    return state == "pil";
  if (!strcmp(k, "fydetab-venc")) {
    strcpy(a, state == "off" ? "0" : "1");
    return true;
  }
  if (state == k)
    return false;
  strcpy(a, "0");
  return true;
}
static unsigned threads, maps, unmaps, reads, writes, resets, served, starts;
static uint64_t elapsed;
static volatile uint32_t *gPmu, *gCru;
static volatile uint8_t *gVenc;
static uint8_t *gDma, dummy;
static bool running;
constexpr unsigned kSoftEnc = 0xabc, kGateEnc = 0x8bc, kSoftEncAll = 0x7c, kGateEncAll = 0x73,
                   kMmuOff = 0xf000;
constexpr unsigned kRegId = 0, kRegStart = venc::kRegStartOff, kRegClear = venc::kRegClear,
                   kRegIntSta = venc::kRegIntSta;
constexpr unsigned kPmuReq = 1, kPmuAck = 2, kPmuIdle = 3;
constexpr unsigned kPmuPhys = 1, kCruPhys = 2, kVencPhys = 3, kVencMapSize = 65536, VM_WIMG_IO = 9,
                   KERN_SUCCESS = 0;
struct Domain {
  unsigned req;
};
constexpr Domain kVenc0{16}, kVcodec{0};
bool domainIsOn(Domain) { return state != "power"; }
bool domainMemOn(Domain) { return state != "memory"; }
uint32_t pmu(unsigned off) { return off == kPmuAck && state == "idle" ? 16 : 0; }
uint32_t cru(unsigned off) { return state == "gate" && off == kGateEnc ? 1 : 0; }
void lookPower() {}
bool powerUp() { return true; }

uint32_t vencRead(unsigned off) {
  ++reads;
  if (off == kRegId)
    return state == "id" ? 0 : 0x50603312;
  if (off == kMmuOff + 4)
    return state == "mmu0" ? 0x19 : 0x18;
  if (off == kMmuOff + 0x44)
    return state == "mmu1" ? 0x19 : 0x18;
  if (off == kRegStart && state == "busy")
    return 0x100;
  if (off != kRegIntSta)
    return 0;
  if (state == "stale" || (state == "preflight" && served))
    return 1;
  if (!running || state == "timeout")
    return 0;
  if (state == "overflow")
    return venc::kStaEncDone | venc::kStaBsOverflow;
  if (state == "link")
    return 1u << 9;
  if (state == "bus")
    return venc::kStaRbusErr;
  return venc::kStaEncDone;
}
void vencWrite(unsigned off, uint32_t value) {
  ++writes;
  if (running) {
    assert(off == venc::kRegIntClr && value == vencRead(kRegIntSta));
    running = false;
  } else if (off == kRegStart) {
    assert(value == 0x100 && writes > 3);
    ++starts;
    running = true;
  }
}
void IODelay(unsigned t) { elapsed += t; }
uint64_t nowUs() { return elapsed; }
bool softReset() { return false; }
void resetLines() {
  ++resets;
  running = false;
}
uint8_t *mapWindow(uint64_t base, uint32_t bytes) {
  assert(base == fydetab_venc::kBase && bytes == fydetab_venc::kBytes);
  return state == "nomap" ? nullptr : &dummy;
}
extern "C" void rk3588_venc_ave2_serve() { ++served; }
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t, uint32_t) {
  ++maps;
  return state == "mapfail" && phys == kCruPhys ? 0 : reinterpret_cast<uintptr_t>(&dummy);
}
extern "C" void ml_io_unmap(vm_offset_t base, vm_size_t) {
  assert(base);
  ++unmaps;
}
void thread_terminate(thread_t) {}
thread_t current_thread() { return nullptr; }
void thread_deallocate(thread_t) {}
int kernel_thread_start(void (*f)(void *, wait_result_t), void *, thread_t *t) {
  ++threads;
  f(nullptr, 0);
  *t = &dummy;
  return 0;
}

#include "PlatformUnderTest.inc"

#ifndef FYDETAB_MPP_HOST
int main(int argc, char **argv) {
  assert(argc == 2);
  state = argv[1];
  if (state == "hole")
    ranges[1] = fydetab_venc::kLimit - ranges[0] - 4096;
  rk3588_venc_start();
  rk3588_venc_start();
  if (state == "off" || state == "hole" || state == "nochosen" || state == "loader" ||
      state == "notable" || state == "nokept" || state == "outside-bs" ||
      state == "outside-splash-tail" || state == "pil") {
    assert(!threads && !maps && !reads && !writes && !served && !rk3588_venc_ready());
    return 0;
  }
  assert(threads == 1 && maps == 3);
  if (state == "mapfail" || state == "idle" || state == "power" || state == "memory" ||
      state == "gate") {
    assert(!reads && !writes && !resets && !served && !rk3588_venc_ready());
    assert(unmaps == (state == "mapfail" ? 2u : 3u));
    return 0;
  }
  if (state == "id" || state == "mmu0" || state == "mmu1" || state == "busy" || state == "stale" ||
      state == "nomap") {
    assert(reads && !writes && !served && unmaps == 3 && !rk3588_venc_ready());
    assert(resets == (state == "nomap" ? 1u : 0u));
    return 0;
  }
  assert(served == 1 && rk3588_venc_ready() && resets == 1);
  assert(rk3588_venc_window_claim() && !rk3588_venc_window_claim());
  VencRun runs[] = {{0, 24}, {160, 24}};
  uint32_t regs[VENC_REG_COUNT] = {}, st = 0;
  regs[4] = 0x100;
  assert(rk3588_venc_core_run(nullptr, regs, runs, 2, &st) < 0 && !writes);
  regs[160] = fydetab_venc::kBase;
  regs[161] = regs[160] + 4096;
  regs[172] = fydetab_venc::kLimit;
  regs[173] = regs[174] = regs[175] = regs[172] - 4096;
  // None of these malformed submissions may reach the block.
  assert(rk3588_venc_core_run(nullptr, regs, runs, 1, &st) < 0 && !writes);
  assert(rk3588_venc_core_run(nullptr, regs, runs + 1, 1, &st) < 0 && !writes);
  VencRun invalid[] = {{0, 24}, {160, 24}, {VENC_REG_COUNT - 1, 2}};
  assert(rk3588_venc_core_run(nullptr, regs, invalid, 3, &st) < 0 && !writes);
  int rc = rk3588_venc_core_run(nullptr, regs, runs, 2, &st);
  assert(!running && starts == (state == "preflight" ? 0u : 1u));
  rk3588_venc_window_release();
  if (state == "ok") {
    assert(rc == 0 && st == venc::kStaEncDone && rk3588_venc_ready() && rk3588_venc_window_claim() &&
           resets == 1);
    assert(rk3588_venc_core_run(nullptr, regs, runs, 2, &st) == 0 && starts == 2);
    rk3588_venc_window_release();
    return 0;
  }
  assert(rc < 0 && !rk3588_venc_ready() && !rk3588_venc_window_claim());
  if (state == "preflight")
    assert(!writes && resets == 1);
  else
    assert(writes && resets == 2);
  if (state == "timeout")
    assert(!st && elapsed >= 500000 && elapsed < 500100);
  uint8_t *p = &dummy;
  uint64_t bus;
  uint32_t size;
  rk3588_venc_core_window(&p, &bus, &size);
  assert(!p);
  unsigned n = writes;
  assert(rk3588_venc_core_run(nullptr, regs, runs, 2, &st) < 0 && writes == n);
}
#endif
