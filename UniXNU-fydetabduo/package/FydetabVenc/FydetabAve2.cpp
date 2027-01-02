// SPDX-License-Identifier: BSD-2-Clause-Patent
// ABI and IOSurface layout: UniXNU-rk3588-common (Ken-u), 21H461 only.
// VideoToolbox owns the callback and request ring. RKVENC0 owns only
// its dedicated DMA window. No IOSurface address is programmed into it.
#include "Ave2Input.h"
#include "Ave2Sample.h"

#ifdef FYDETAB_AVE2_HOST
#include "tests/Ave2Host.h"
#else
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <sys/proc.h>
#include "Rk3588Venc.h"
extern "C" void flush_dcache64(unsigned long long addr, unsigned count, int phys);
namespace {
#include "Ave2Surface.inc"
}
#endif

namespace {
using namespace fydetab_ave2;

constexpr uint32_t kInFlight = 4;
constexpr uint32_t kBuffers = 2 * kInFlight;
constexpr uint32_t kSettingsLength = 0x416a8;
unsigned gSession, gActive;

bool codecHost(task_t task) {
  if (!task || task != current_task() || !task_get_platform_binary(task)) return false;
  // mediaserverd, videocodecd, replayd, mediaplaybackd and avconferenced from iPad_Pro_HFR 21H461.
  constexpr unsigned char allowed[][16] = {
    {0x1f,0x39,0x99,0x03,0x11,0xfd,0x33,0xf5,0x95,0xe4,0xeb,0x57,0xce,0xeb,0xbf,0x22},
    {0xb4,0x6f,0x28,0x13,0x95,0x25,0x39,0x8f,0xa6,0x3a,0xda,0x96,0xcf,0xdf,0xaf,0x14},
    {0x25,0x2b,0x85,0x1f,0x22,0x4c,0x39,0xf6,0x9d,0x28,0xd1,0x77,0x08,0xd0,0x06,0xd2},
    {0x4c,0x27,0x6e,0x36,0xff,0x87,0x3a,0x11,0xaf,0x4b,0xab,0xfa,0xe6,0xb2,0xb9,0x48},
    {0xe7,0xf3,0xa2,0xf2,0x2c,0x86,0x30,0x4e,0x94,0xaf,0x24,0xdd,0x64,0xbc,0x9b,0x5e},
  };
  unsigned char uuid[16] = {};
  proc_getexecutableuuid(current_proc(), uuid, sizeof(uuid));
  for (const auto &id : allowed)
    if (!memcmp(id, uuid, sizeof(id))) return true;
  return false;
}

struct Buffer {
  OSObject *surface = nullptr;
  uint32_t id = 0;
  bool create(task_t task, uint32_t size) {
    surface = createDataSurface(task, size, &id);
    return surface && id;
  }
  void clear() {
    if (surface) surface->release();
    surface = nullptr;
    id = 0;
  }
};

struct TempMap : SurfaceMap {
  ~TempMap() { release(); }
};

struct Rates {
  uint32_t bitrate = 0, interval = 0, fps = 0;

  void update(const uint8_t *head) {
    const uint32_t rate = field<uint32_t>(head, 0x1b0);
    const uint32_t gap = field<uint32_t>(head, 0x1c4);
    const uint32_t speed = field<uint32_t>(head, 0x1dc);
    if (rate >= 1000 && rate <= 200000000) bitrate = rate;
    if (gap >= 1 && gap <= 36000) interval = gap;
    if (speed >= 1 && speed <= 60) fps = speed;
  }
};

// Read the validated IOSurface while the request is still held. The DMA
// source is write-combined and must not be read back. Keep one 16x16 grid
// of Y/UV samples in the session only, never in the log.
struct Activity {
  uint8_t previous[16][16] = {};
  uint8_t prevU[16][16] = {}, prevV[16][16] = {};
  uint32_t changed = 0, major = 0, idr = 0, uvChanged = 0, uvNonzero = 0;
  uint64_t bytes = 0;

  void record(const Input &input, const Rk3588VencCoreResult &packet) {
    unsigned different = 0, large = 0, uvDiff = 0, uvNonZeroPts = 0;
    const uint64_t uvH = input.height / 2, uvW = input.width / 2;
    for (unsigned row = 0; row < 16; ++row) {
      const auto y = (2 * row + 1) * input.height / 32;
      const auto *line = input.data + input.luma.offset + y * input.luma.stride;
      const auto uy = (2 * row + 1) * uvH / 32;
      const auto *uvLine = input.data + input.chroma.offset + uy * input.chroma.stride;
      for (unsigned col = 0; col < 16; ++col) {
        const auto value = line[(2 * col + 1) * input.width / 32];
        const int delta = value - previous[row][col];
        different += delta != 0;
        large += delta >= 8 || delta <= -8;
        previous[row][col] = value;

        const auto ux = (2 * col + 1) * uvW / 32;
        const uint8_t u = uvLine[2 * ux];
        const uint8_t v = uvLine[2 * ux + 1];
        uvNonZeroPts += (u != 0 || v != 0);
        uvDiff += (u != prevU[row][col] || v != prevV[row][col]);
        prevU[row][col] = u;
        prevV[row][col] = v;
      }
    }
    if (bytes) {  // The first nonempty packet establishes the baseline.
      changed += different != 0;
      major += large >= 16;
      uvChanged += uvDiff != 0;
    }
    uvNonzero += uvNonZeroPts != 0;
    idr += packet.isIdr != 0;
    bytes += packet.length;
  }
};

// Allocate output surfaces only for the active encoder. The plug-in indexes
// each set separately, with room for 30 IDs per set.
struct Session {
  Buffer buffers[3][kBuffers], header;
  Rk3588VencCoreStream *core = nullptr;
  Rk3588VencCoreSource source = {};
  uint32_t width = 0, height = 0;
  SampleWriter writer = {};
  Activity activity;
  uint32_t count = 0;
  bool started = false;

  void stop() {
    if (!started) return;
    if (core) rk3588_venc_core_close(core);
    core = nullptr;
    source = {};
    writer = {};
    for (auto &set : buffers) for (auto &b : set) b.clear();
    header.clear();
    printf("fydetab-venc: stopped frames=%u y_changed=%u y_major=%u idr=%u bytes=%llu uv_changed=%u uv_nonzero=%u\n",
           count, activity.changed, activity.major, activity.idr,
           static_cast<unsigned long long>(activity.bytes),
           activity.uvChanged, activity.uvNonzero);
    activity = {};
    count = 0;
    started = false;
    __atomic_store_n(&gActive, 0u, __ATOMIC_RELEASE);
  }

  IOReturn start(task_t owner, uint8_t *record) {
    if (!rk3588_venc_ready()) return kIOReturnNotReady;
    if (started || __atomic_exchange_n(&gActive, 1u, __ATOMIC_ACQ_REL)) return kIOReturnBusy;
    started = true;
    // A native 1600 x 2560 NV12 packet buffer is 6,144,000 bytes.
    constexpr uint32_t sizes[] = {0x600000, 0x30000, 0x100000};
    constexpr size_t offsets[] = {0x174, 0x1ec, 0x264};
    bool ok = header.create(owner, 4096);
    for (unsigned k = 0; k < 3 && ok; ++k)
      for (unsigned s = 0; s < kBuffers && ok; ++s)
        ok = buffers[k][s].create(owner, sizes[k]);
    if (!ok) {
      stop();
      return kIOReturnNoMemory;
    }
    memcpy(record + 0x170, &header.id, 4);
    for (unsigned k = 0; k < 3; ++k)
      for (unsigned s = 0; s < kBuffers; ++s)
        memcpy(record + offsets[k] + 4 * s, &buffers[k][s].id, 4);
    return kIOReturnSuccess;
  }

  IOReturn frame(uint8_t *record, bool hevc, const Rates &rates) {
    if (!started || !rk3588_venc_ready()) return kIOReturnNotReady;
    TempMap pixels;
    if (!pixels.open(field<uint32_t>(record, 0x134))) return kIOReturnBadArgument;
    if (pixels.planes != 2 || (pixels.format != 0x34323076 && pixels.format != 0x34323066)) {
      printf("fydetab-venc: unsupported format=%#x planes=%u\n", pixels.format, pixels.planes);
      return kIOReturnUnsupported;
    }
    const auto &y = pixels.plane[0], &uv = pixels.plane[1];
    const Input input{pixels.kva, pixels.length, pixels.width, pixels.height,
                      {y.offset, y.stride, y.height}, {uv.offset, uv.stride, uv.height}};
    if (!input.valid()) return kIOReturnBadArgument;
#ifndef FYDETAB_AVE2_HOST
    // Ensure the kernel's cacheable IOSurface VA sees userspace/GPU writebacks
    // (especially CbCr written by backboardd's rgb_to_420f pass) before copyNV12.
    auto flushPlane = [&](const Plane &p, uint64_t rows) {
      const uint64_t span = (rows - 1) * p.stride + input.width;
      if (span && span <= UINT32_MAX) {
        flush_dcache64(reinterpret_cast<unsigned long long>(pixels.kva + p.offset),
                       static_cast<unsigned>(span), 0);
      }
    };
    flushPlane(input.luma, input.height);
    flushPlane(input.chroma, input.height / 2);
#endif
    if (!core) {
      width = static_cast<uint32_t>(input.width);
      height = static_cast<uint32_t>(input.height);
      const Rk3588VencCoreSettings settings{width, height, rates.bitrate, rates.fps,
                                            rates.fps ? 1u : 0u, rates.interval, hevc ? 1u : 0u};
      core = rk3588_venc_core_open(&settings, &source);
      if (!core) return kIOReturnNoResources;
    }
    if (width != input.width || height != input.height ||
        !copyNV12(input, source.y, source.uv, source.yStride, source.vStride))
      return kIOReturnBadArgument;

    // The output slot is independent of both the request sequence and the
    // call counter. Give the receiver twice the advertised in-flight depth.
    const uint32_t slot = count % kBuffers;
    TempMap out, params, headers;
    if (!out.open(buffers[0][slot].id) || !params.open(buffers[1][slot].id) ||
        !headers.open(header.id)) return kIOReturnNoMemory;
    Rk3588VencCoreResult result{};
    // 21H461 AVE_GetPerFrameData writes kVTEncodeFrameOptionKey_ForceKeyFrame (1 or 2)
    // to AVEPerFrameData+0x0, copied by DriverEncodeFrame to record+0x928.
    const uint32_t forceKey = field<uint32_t>(record, 0x928);
    const int forceIdr = (forceKey == 1 || forceKey == 2) ? 1 : 0;
    if (!rk3588_venc_core_encode(core, count, forceIdr, &result)) return kIOReturnError;
    if (!result.length || result.length > source.yStride * source.vStride * 3 / 2 ||
        !writer.write(hevc, result.data, result.length, out.kva, out.length, params.kva,
                      params.length, headers.kva, headers.length, record, kRecord))
      return kIOReturnOverrun;
    memcpy(record + kSlotWord, &slot, sizeof(slot));
    activity.record(input, result);
    ++count;
    if (count <= 3 || count % 120 == 0)
      printf("fydetab-venc: frame=%u size=%ux%u bytes=%u idr=%d us=%u\n",
             count, width, height, result.length, result.isIdr, result.totalUs);
    return kIOReturnSuccess;
  }
};
}  // namespace

class AppleAVE2Driver : public IOService {
  OSDeclareDefaultStructors(AppleAVE2Driver)
 public:
  using IOService::newUserClient;
  IOReturn newUserClient(task_t task, void *token, UInt32 type, IOUserClient **handler) override;
};
OSDefineMetaClassAndStructors(AppleAVE2Driver, IOService)

class AppleAVE2UserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleAVE2UserClient)
  IOLock *lock = nullptr;
  task_t owner = nullptr;
  bool closed = false, hasCallback = false, hevc = false;
  io_user_reference_t callback[8] = {};
  SurfaceMap ring;
  uint32_t completed[kSlots] = {};
  bool seen[kSlots] = {};
  Rates rates;
  Session session;
  unsigned errors = 0;

  void clear();
  IOReturn process(uint32_t selector, IOExternalMethodArguments *args);
  IOReturn request(uint32_t selector, IOExternalMethodArguments *args);

 public:
  using IOUserClient::initWithTask;
  bool initWithTask(task_t task, void *token, UInt32 type) override;
  IOReturn clientClose() override;
  void free() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                          IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(AppleAVE2UserClient, IOUserClient)

IOReturn AppleAVE2Driver::newUserClient(task_t task, void *token, UInt32 type, IOUserClient **handler) {
  if (!handler) return kIOReturnBadArgument;
  *handler = nullptr;
  static unsigned openLogged = 0;
  const bool allowed = codecHost(task);
  if (!allowed) {
    if (openLogged < 16) {
      ++openLogged;
      char pname[17] = {};
      unsigned char uuid[16] = {};
      proc_selfname(pname, sizeof(pname));
      proc_getexecutableuuid(current_proc(), uuid, sizeof(uuid));
      printf("fydetab-venc: newUserClient rejected proc=%s pid=%d type=%u plat=%u uuid=%02x%02x%02x%02x\n",
             pname, proc_selfpid(), static_cast<unsigned>(type),
             (task && task_get_platform_binary(task)) ? 1u : 0u,
             uuid[0], uuid[1], uuid[2], uuid[3]);
    }
    return kIOReturnNotPrivileged;
  }
  auto *client = OSTypeAlloc(AppleAVE2UserClient);
  if (!client) return kIOReturnNoMemory;
  bool attached = false;
  if (!client->initWithTask(task, token, type) || !(attached = client->attach(this)) ||
      !client->start(this)) {
    if (attached) client->detach(this);
    client->release();
    return kIOReturnError;
  }
  if (openLogged < 16) {
    ++openLogged;
    char pname[17] = {};
    proc_selfname(pname, sizeof(pname));
    printf("fydetab-venc: newUserClient opened proc=%s pid=%d type=%u\n",
           pname, proc_selfpid(), static_cast<unsigned>(type));
  }
  *handler = client;
  return kIOReturnSuccess;
}

bool AppleAVE2UserClient::initWithTask(task_t task, void *token, UInt32 type) {
  if (!IOUserClient::initWithTask(task, token, type)) return false;
  owner = task;
  lock = IOLockAlloc();
  return lock != nullptr;
}

void AppleAVE2UserClient::clear() {
  session.stop();
  ring.release();
  if (hasCallback) releaseAsyncReference64(callback);
  hasCallback = false;
  rates = {};
  memset(seen, 0, sizeof(seen));
}

IOReturn AppleAVE2UserClient::clientClose() {
  IOLockLock(lock);
  const bool wasClosed = closed;
  if (!closed) {
    closed = true;
    clear();
  }
  IOLockUnlock(lock);
  if (!wasClosed) terminate();
  return kIOReturnSuccess;
}

void AppleAVE2UserClient::free() {
  if (lock) {
    clear();
    IOLockFree(lock);
    lock = nullptr;
  }
  IOUserClient::free();
}

IOReturn AppleAVE2UserClient::request(uint32_t selector, IOExternalMethodArguments *args) {
  if (!ring.valid() || !hasCallback) return kIOReturnNotReady;
  uint32_t seq = 0;
  Request req{};
  if (selector == 3 || selector == 4) {
    auto *descriptor = args->structureInputDescriptor;
    uint8_t head[0x200];
    if (!descriptor || descriptor->getLength() != kSettingsLength ||
        descriptor->prepare(kIODirectionOut) != kIOReturnSuccess) return kIOReturnBadArgument;
    const auto got = descriptor->readBytes(0, head, sizeof(head));
    descriptor->complete(kIODirectionOut);
    if (got != sizeof(head)) return kIOReturnBadArgument;
    if (selector == 4) {
      seq = field<uint32_t>(head, 0x94);
    } else {
      // H264H9 and H9 write zero at +0x94 on Prepare, even after reuse.
      // Accept only one unacknowledged request of the right kind.
      bool found = false;
      for (unsigned i = 0; i < kSlots; ++i) {
        uint32_t n = field<uint32_t>(ring.kva + i * kRecord, 4);
        if (n % kSlots != i || (seen[i] && completed[i] == n) ||
            !findRequest(ring.kva, ring.length, n, selector, req)) continue;
        if (found) return kIOReturnBadArgument;
        seq = n;
        found = true;
      }
      if (!found) return kIOReturnBadArgument;
    }
    if (!findRequest(ring.kva, ring.length, seq, selector, req)) return kIOReturnBadArgument;
    if (seen[seq % kSlots] && completed[seq % kSlots] == seq) return kIOReturnBadArgument;
    rates.update(head);
  } else {
    if (!args->structureInput || args->structureInputSize != (selector == 7 ? 32u : 24u))
      return kIOReturnBadArgument;
    seq = field<uint32_t>(args->structureInput, 0x14);
    if (!findRequest(ring.kva, ring.length, seq, selector, req)) return kIOReturnBadArgument;
    if (seen[seq % kSlots] && completed[seq % kSlots] == seq) return kIOReturnBadArgument;
  }
  IOReturn result = kIOReturnSuccess;
  if (selector == 4) {
    result = session.start(owner, req.record);
  } else if (selector == 7) {
    result = session.frame(req.record, hevc, rates);
    // A failed packet breaks the reference chain. The next Start must make
    // a new stream with a fresh parameter cache and an IDR picture.
    if (result != kIOReturnSuccess) session.stop();
  } else if (selector == 5) {
    session.stop();
  }
  // Complete and ResetMultipass have no queued work in this synchronous,
  // single-pass encoder. Acknowledge each valid record exactly once.
  if (result != kIOReturnSuccess) return result;
  seen[seq % kSlots] = true;
  completed[seq % kSlots] = seq;
  io_user_reference_t message[3] = {seq, 0, 0};
  __atomic_thread_fence(__ATOMIC_RELEASE);
  result = sendAsyncResult64(callback, kIOReturnSuccess, message, 3);
  if (result != kIOReturnSuccess) session.stop();
  return result;
}

IOReturn AppleAVE2UserClient::process(uint32_t selector, IOExternalMethodArguments *args) {
  if (closed) return kIOReturnNotOpen;
  if (selector > 8) return kIOReturnUnsupported;
  if (args->scalarInputCount || args->scalarOutputCount || args->structureOutputDescriptor ||
      (selector != 2 && args->asyncWakePort)) return kIOReturnBadArgument;
  // Start requires the queue depth. Other methods after Open may request a
  // four-byte status. Validate capacity before subscribing or accepting work.
  if (selector && (selector == 4 || args->structureOutputSize) &&
      (!args->structureOutput || args->structureOutputSize < sizeof(uint32_t)))
    return kIOReturnBadArgument;
  if (selector == 0) {
    if (ring.valid()) return kIOReturnBusy;
    if (!args->structureInput || args->structureInputSize != 1032 ||
        !args->structureOutput || args->structureOutputSize < 8) return kIOReturnBadArgument;
    const uint32_t codec = field<uint32_t>(args->structureInput, 0x10);
    const uint32_t id = field<uint32_t>(args->structureInput, 0x14);
    if (codec > 1) return kIOReturnUnsupported;
    if (!ring.open(id) || ring.length < kRingSize || !ring.object ||
        field<task_t>(ring.object, 0x170) != owner) {
      ring.release();
      return kIOReturnBadArgument;
    }
    hevc = codec == 1;
    const uint32_t reply[2] = {9, __atomic_add_fetch(&gSession, 1u, __ATOMIC_RELAXED)};
    memcpy(args->structureOutput, reply, sizeof(reply));
    args->structureOutputSize = sizeof(reply);
    printf("fydetab-venc: open session=%u codec=%s\n", reply[1], hevc ? "HEVC" : "AVC");
    return kIOReturnSuccess;
  }
  if (selector == 1) {
    clear();
    return kIOReturnSuccess;
  }
  if (selector == 2) {
    if (!ring.valid() || !args->asyncWakePort || !args->structureInput ||
        args->structureInputSize != 40) return kIOReturnBadArgument;
    const uint64_t function = field<uint64_t>(args->structureInput, 24);
    const uint64_t context = field<uint64_t>(args->structureInput, 32);
    if (!function) return kIOReturnBadArgument;
    if (hasCallback) releaseAsyncReference64(callback);
    memset(callback, 0, sizeof(callback));
    setAsyncReference64(callback, args->asyncWakePort, function, context, owner);
    hasCallback = true;
    return kIOReturnSuccess;
  }
  return request(selector, args);
}

IOReturn AppleAVE2UserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *) {
  if (!args) return kIOReturnBadArgument;
  if (!codecHost(owner)) return kIOReturnNotPrivileged;
  IOLockLock(lock);
  const IOReturn result = process(selector, args);
  if (result == kIOReturnSuccess && selector && args->structureOutputSize) {
    const uint32_t reply = selector == 4 ? kInFlight : 0;
    memcpy(args->structureOutput, &reply, sizeof(reply));
    args->structureOutputSize = sizeof(reply);
  }
  if ((result != kIOReturnSuccess && ++errors <= 8) ||
      (result == kIOReturnSuccess && selector != 7))
    printf("fydetab-venc: selector=%u status=%#x\n", selector, static_cast<unsigned>(result));
  IOLockUnlock(lock);
  return result;
}

extern "C" void rk3588_venc_ave2_serve(void) {
#ifndef FYDETAB_AVE2_HOST
  // Resolve the single IOSurface root before publishing to concurrent clients.
  if (!surfaceRoot()) {
    printf("fydetab-venc: no surface root\n");
    return;
  }
#endif
  IOService *provider = IOService::getResourceService();
  auto *service = OSTypeAlloc(AppleAVE2Driver);
  bool attached = false;
  if (!provider || !service || !service->init() || !(attached = service->attach(provider)) ||
      !service->start(provider)) {
    if (attached) service->detach(provider);
    if (service) service->release();
    printf("fydetab-venc: cannot register AVE2\n");
    return;
  }
  service->setProperty("NativeSandboxGrantProcess", "videocodecd,mediaserverd,replayd,mediaplaybackd,avconferenced");
  service->registerService();
  printf("fydetab-venc: AVE2 ready\n");
  service->release();
}
