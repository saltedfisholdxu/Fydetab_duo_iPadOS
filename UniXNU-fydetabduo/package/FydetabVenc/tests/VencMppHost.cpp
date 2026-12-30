// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the pinned MPP generator with the board's settings, DMA checks
// and sample writer. The device and slice bodies are simulated. No MMIO.
#include "Ave2Input.h"
#include "Ave2Sample.h"
#include "DmaWindow.h"
#include "Rk3588Venc.h"
#include "core/VencCore.h"
#include "core/VencPlatform.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
void *vec_calloc(size_t size) { return calloc(1, size); }
void vec_free(void *p, size_t) { free(p); }
void vec_log(int level, const char *msg) { fprintf(stderr, "MPP %d %s\n", level, msg); }
int64_t vec_time_us() {
  static int64_t ticks;
  return ++ticks;
}
}

namespace {
using namespace fydetab_venc;
using Bytes = std::vector<uint8_t>;

struct Device {
  Bytes dma = Bytes(kBytes);
  uint32_t produced = 0;
  bool hevc = false;

  static int run(void *ctx, const uint32_t *regs, const VencRun *runs, unsigned n, uint32_t *status) {
    auto &device = *static_cast<Device *>(ctx);
    // VencPlatformHost supplies the bus, clocks and registers for the actual
    // submission routine. A rejected address or missing range must fail here.
    int rc = rk3588_venc_core_run(nullptr, regs, runs, n, status);
    if (rc) return rc;
    const uint32_t start = regs[175], bottom = regs[173], top = regs[172];
    assert(bottom <= start && start < top && top <= kLimit);
    // On keyframes MPP has already written its parameter sets. Provide
    // only a minimal slice header so SampleWriter sees a complete entry.
    const bool key = start != bottom;
    static const uint8_t avc[][9] = {{0,0,0,1,0x41,0xe0,0x42,0x80,0x80},
                                     {0,0,0,1,0x65,0x88,0x84,0x05,0x80}};
    static const uint8_t h265[][9] = {{0,0,0,1,0x02,1,0xd0,0xa6,0x80},
                                      {0,0,0,1,0x28,1,0xaf,0x78,0x80}};
    device.produced = sizeof(avc[0]);
    assert(device.produced <= top - start);
    memcpy(device.dma.data() + (start - kBase), device.hevc ? h265[key] : avc[key], device.produced);
    return 0;
  }

  static void readRegs(void *ctx, uint32_t offset, uint32_t *dst, unsigned words) {
    memset(dst, 0, words * sizeof(*dst));
    if (offset == 0x4000 && words) dst[0] = static_cast<Device *>(ctx)->produced;
  }
};

struct Mode {
  uint32_t w, h, level30, level60;
};

void check(Device &device, Mode mode, uint32_t fps, uint32_t codec) {
  assert(rk3588_venc_window_claim());
  device.hevc = codec != 0;
  VencHw hw{&device, device.dma.data(), kBase, kBytes, Device::run, Device::readRegs};
  struct {
    Rk3588VencCoreSettings settings;
    uint32_t yStride, vStride;
  } stream{{mode.w, mode.h, 8000000, fps, 1, 12, codec}, (mode.w + 15) & ~15u, (mode.h + 15) & ~15u};
  auto *s = &stream;
#include "Settings.inc"
  VencCore *core = nullptr;
  assert(venc_core_create(&core, &hw, &params) == 0 && core);
  uint32_t capacity = 0;
  auto *y = venc_core_source(core, &capacity);
  const uint32_t plane = params.hstride * params.vstride;
  assert(y && capacity >= plane + plane / 2);
  memset(y, 16, plane);
  memset(y + plane, 128, plane / 2);
  fydetab_ave2::SampleWriter writer{};
  Bytes out(0x600000), descriptor(0x30000), header(4096), record(fydetab_ave2::kRecord);
  constexpr unsigned frames = 40;
  for (unsigned i = 0; i < frames; ++i) {
    VencPacket packet{};
    assert(venc_core_encode(core, i, 0, &packet) == 0 && packet.data && packet.length);
    if (!device.hevc && !i) {
      assert(packet.length >= 8 && (packet.data[4] & 31) == 7);
      assert(packet.data[7] == (fps == 30 ? mode.level30 : mode.level60));
    }
    assert(writer.write(device.hevc, packet.data, packet.length, out.data(), out.size(),
                        descriptor.data(), descriptor.size(), header.data(), header.size(),
                        record.data(), record.size()));
  }
  VencStats stats{};
  venc_core_stats(core, &stats);
  assert(stats.jobs == frames && !stats.jobErrors && stats.windowPeakBytes <= kBytes);
  venc_core_destroy(core);
  rk3588_venc_window_release();
}
}  // namespace

int main() {
  rk3588_venc_start();
  assert(rk3588_venc_ready());
  Device device;
  const Mode modes[] = {{1600,2560,50,51}, {2560,1600,50,51}, {1920,1080,40,42}, {1080,1920,40,42},
                        {1080,1728,40,42}, {1200,1920,50,50}, {1280,720,40,40}, {720,1152,40,40}};
  for (uint32_t codec : {0u, 1u})
    for (auto mode : modes)
      for (uint32_t fps : {30u, 60u}) check(device, mode, fps, codec);
  puts("MPP board settings, DMA and sample descriptors passed (32 modes, 1280 simulated jobs)");
}
