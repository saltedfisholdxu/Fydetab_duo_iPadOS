// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Ave2Host.h"
#include <cstdarg>

static std::string driverLog;
static void __attribute__((format(printf, 1, 2))) logLine(const char *fmt, ...) {
  char line[256];
  va_list args;
  va_start(args, fmt);
  const int n = vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  assert(n >= 0 && static_cast<size_t>(n) < sizeof(line));
  driverLog += line;
  fputs(line, stdout);
}

#define FYDETAB_AVE2_HOST 1
#define printf logLine
#include "../FydetabAve2.cpp"
#undef printf

using namespace ave_host;
using namespace fydetab_ave2;

// Complete access units for a 32 x 32 black picture encoded by libx264/x265.
// These are the only part of a successful encode substituted for RKVENC0.
static const Bytes avc = {
  0,0,0,1,0x67,0x64,0,10,0xac,0xb2,0x12,0xd8,8,0x80,0,0,3,0,0x80,0,0,3,2,7,0x89,0x13,0x24,
  0,0,0,1,0x68,0xeb,0xc3,0xcb,0x22,0xc0,
  0,0,0,1,0x65,0x88,0x84,5,0x3f,0xfe,0xf7,0xc7,0x4f,0xc0,0xa6,0xea,0xdc,0x22,0xcb,0x9c,0x49,0,0x7f,0xe1
};
static const Bytes hevc = {
  0,0,0,1,0x40,1,12,1,0xff,0xff,1,0x60,0,0,3,0,0x90,0,0,3,0,0,3,0,0x1e,0x92,0x80,0x90,
  0,0,0,1,0x42,1,1,1,0x60,0,0,3,0,0x90,0,0,3,0,0,3,0,0x1e,0xa0,0x42,8,0x59,0x64,0xab,0x93,0x2b,
  0xc0,0x5a,2,0,0,3,0,2,0,0,3,0,4,0x10,
  0,0,0,1,0x44,1,0xc1,0x73,0xd0,0x89,
  0,0,0,1,0x28,1,0xaf,0x78,0xf8,0x5e,0x75,0xff,0xfe,0x51,0xa9,0xc0
};

static const Bytes pred = {0,0,0,1,0x41,0x9a,0x3b,0x10,0x4b,0xff,0xfe,0xb5,0xc0};
static const Bytes *expectedInput = nullptr;

static int lastForceIdr = -1;

int rk3588_venc_core_encode(Rk3588VencCoreStream *core, int64_t pts, int forceIdr, Rk3588VencCoreResult *result) {
  const auto &s = core->settings;
  assert(s.bitrate == 2000000 && s.fpsNum == 25 && s.fpsDen == 1 && s.gop == 12);
  lastForceIdr = forceIdr;
  if (expectedInput) {
    assert(!memcmp(core->y, expectedInput->data(), sizeof(core->y)));
    assert(!memcmp(core->uv, expectedInput->data() + sizeof(core->y), sizeof(core->uv)));
  } else {
    for (auto y : core->y) assert(y == 16);
    for (auto uv : core->uv) assert(uv == 128);
  }
  if (failEncode) return 0;
  const bool predicted = expectedInput && pts != 0 && !forceIdr;
  const auto &payload = predicted ? pred : s.hevc ? hevc : avc;
  *result = {payload.data(), malformed ? 5u : static_cast<uint32_t>(payload.size()), !predicted, 28, 23, 16};
  return 1;
}

static void put(uint8_t *p, size_t offset, uint32_t word) { memcpy(p + offset, &word, 4); }
static uint32_t get(const uint8_t *p, size_t offset) { return field<uint32_t>(p, offset); }

struct Connection {
  AppleAVE2Driver driver;
  IOUserClient *client = nullptr;
  Surface ring{kRingSize}, pixels{32 * 48};
  uint32_t output[2] = {};
  IOMemoryDescriptor settings;

  Connection() {
    assert(driver.newUserClient(&owner, nullptr, 0, &client) == kIOReturnSuccess && client);
    settings.bytes.resize(0x416a8);
    auto *p = settings.bytes.data();
    put(p, 0x14, 0x48415645);  // The Prepare/Start name occupies +0x14, not the sequence.
    put(p, 0x1b0, 2000000);
    put(p, 0x1c4, 12);
    put(p, 0x1dc, 25);
    pixels.format = 0x34323076;
    pixels.planes = 2;
    pixels.width = pixels.height = 32;
    memset(pixels.bytes.data(), 16, 1024);
    memset(pixels.bytes.data() + 1024, 128, 512);
  }
  ~Connection() {
    client->release();  // free() must also handle a missing clientClose().
    assert(ring.refs == 1 && pixels.refs == 1 && !settings.wired);
  }
  IOReturn call(uint32_t sel, IOExternalMethodArguments &args) {
    return client->externalMethod(sel, &args, nullptr, nullptr, nullptr);
  }
  IOReturn open(uint32_t codec, uint32_t id, uint32_t size = 1032) {
    uint8_t in[1032] = {};
    put(in, 0x10, codec);
    put(in, 0x14, id);
    IOExternalMethodArguments a{};
    a.structureInput = in;
    a.structureInputSize = size;
    a.structureOutput = output;
    a.structureOutputSize = 8;
    const auto status = call(0, a);
    if (status == kIOReturnSuccess) assert(a.structureOutputSize == 8 && output[0] == 9 && output[1]);
    return status;
  }
  IOReturn subscribe(uint64_t fn = 0xaabb, uint32_t size = 40, uint32_t capacity = 4) {
    const uint64_t in[] = {0, 0, 0, fn, 0xccdd};
    IOExternalMethodArguments a{};
    a.structureInput = in;
    a.structureInputSize = size;
    a.asyncWakePort = 7;
    output[0] = output[1] = UINT32_MAX;
    a.structureOutput = capacity ? output : nullptr;
    a.structureOutputSize = capacity;
    const auto status = call(2, a);
    if (status == kIOReturnSuccess && capacity)
      assert(a.structureOutputSize == 4 && !output[0] && output[1] == UINT32_MAX);
    return status;
  }
  void begin(bool h265 = false) {
    assert(open(h265, ring.id) == kIOReturnSuccess);
    assert(subscribe() == kIOReturnSuccess);
  }
  uint8_t *prepare(uint32_t sel, uint32_t seq) {
    constexpr uint32_t kinds[] = {0x4568, 0x4567, 0x456b, 0x456a, 0x4569, 0x456c};
    assert(sel >= 3 && sel <= 8);
    auto *p = ring.bytes.data() + (seq % 32) * 0x10630;
    memset(p, 0, 0x10630);
    p[0] = 1;
    put(p, 4, seq);
    put(p, 0xc0, kinds[sel - 3]);
    put(p, 0x134, pixels.id);
    return p;
  }
  void request(uint32_t sel, uint32_t seq, IOReturn expected = kIOReturnSuccess) {
    IOExternalMethodArguments a{};
    uint8_t in[32] = {};
    if (sel == 3 || sel == 4) {
      put(settings.bytes.data(), 0x94, sel == 3 ? 0 : seq);
      a.structureInputDescriptor = &settings;
    } else {
      put(in, 0x14, seq);
      a.structureInput = in;
      a.structureInputSize = sel == 7 ? 32 : 24;
    }
    output[0] = output[1] = UINT32_MAX;
    a.structureOutput = output;
    a.structureOutputSize = sel == 3 ? sizeof(output) : 4;
    const auto before = sent.size();
    assert(call(sel, a) == expected && !settings.wired);
    if (expected != kIOReturnSuccess) {
      assert(sent.size() == before);
      return;
    }
    assert(a.structureOutputSize == 4 && output[0] == (sel == 4 ? 4u : 0u));
    assert(output[1] == UINT32_MAX);
    assert(sent.size() == before + 1);
    const auto &msg = sent.back();
    assert(msg.callback == 0xaabb && msg.context == 0xccdd && msg.result == kIOReturnSuccess);
    assert(msg.args[0] == seq && msg.args[1] == 0 && msg.args[2] == 0);
  }
};

static void ownership() {
  AppleAVE2Driver d;
  IOUserClient *c = nullptr;
  auto denied = [&](task_t task) {
    assert(d.newUserClient(task, nullptr, 0, &c) == kIOReturnNotPrivileged && !c);
  };
  denied(nullptr);
  denied(&other);
  owner.platform = false;
  denied(&owner);
  owner.platform = true;
  owner.uuid[15] ^= 1;
  denied(&owner);
  owner.uuid[15] ^= 1;
  // 21H461 mediaplaybackd (AVAssetWriter for ReplayKit screen recording) & avconferenced.
  const uint8_t extraAllowed[][16] = {
    {0x4c,0x27,0x6e,0x36,0xff,0x87,0x3a,0x11,0xaf,0x4b,0xab,0xfa,0xe6,0xb2,0xb9,0x48},
    {0xe7,0xf3,0xa2,0xf2,0x2c,0x86,0x30,0x4e,0x94,0xaf,0x24,0xdd,0x64,0xbc,0x9b,0x5e},
  };
  const auto savedUuid = owner;
  for (const auto &id : extraAllowed) {
    memcpy(owner.uuid, id, sizeof(id));
    IOUserClient *extra = nullptr;
    assert(d.newUserClient(&owner, nullptr, 1, &extra) == kIOReturnSuccess && extra);
    assert(extra->clientClose() == kIOReturnSuccess);
    extra->release();
    owner.uuid[0] ^= 0x80;
    denied(&owner);
  }
  owner = savedUuid;
  Connection x;
  Surface small(kRingSize - 1), foreign(kRingSize, &other);
  assert(x.open(0, small.id) == kIOReturnBadArgument && small.refs == 1);
  assert(x.open(0, foreign.id) == kIOReturnBadArgument && foreign.refs == 1);
  assert(x.open(0, x.ring.id, 1031) == kIOReturnBadArgument);
  assert(x.open(2, x.ring.id) == kIOReturnUnsupported);
  assert(x.subscribe() == kIOReturnBadArgument);
  assert(x.open(0, x.ring.id) == kIOReturnSuccess);
  assert(x.open(0, x.ring.id) == kIOReturnBusy);
  assert(x.subscribe(0) == kIOReturnBadArgument);
  assert(x.subscribe(123, 39) == kIOReturnBadArgument);
  assert(x.subscribe(123, 40, 3) == kIOReturnBadArgument && !callbacks);
  x.request(4, 1, kIOReturnNotReady);
  assert(x.subscribe(123, 40, 0) == kIOReturnSuccess);
  assert(x.subscribe(0xaabb, 40, 8) == kIOReturnSuccess && callbacks == 1);
  IOExternalMethodArguments a{};
  caller = &other;
  assert(x.call(1, a) == kIOReturnNotPrivileged && callbacks == 1);
  caller = &owner;
  x.prepare(8, 42);
  x.request(8, 42);
  assert(x.client->clientClose() == kIOReturnSuccess && !callbacks);
  assert(x.client->clientClose() == kIOReturnSuccess);
  assert(x.call(1, a) == kIOReturnNotOpen);
}

static void records() {
  Connection x;
  x.begin();
  auto *a = x.prepare(3, 23);
  x.prepare(3, 24);
  x.request(3, 24, kIOReturnBadArgument);  // Two indistinguishable Prepare requests.
  a[0] = 0;
  x.settings.failPrepare = true;
  x.request(3, 24, kIOReturnBadArgument);
  x.settings.failPrepare = false;
  x.settings.bytes.pop_back();
  x.request(3, 24, kIOReturnBadArgument);
  x.settings.bytes.push_back(0);
  x.request(3, 24);
  x.request(3, 24, kIOReturnBadArgument);
  x.prepare(6, 33);
  x.request(6, 1, kIOReturnBadArgument);  // stale request at same ring index
  x.request(8, 33, kIOReturnBadArgument);
  uint8_t in[32] = {};
  put(in, 0x14, 33);
  IOExternalMethodArguments args{};
  args.structureInput = in;
  args.structureInputSize = 32;  // Frame size on a non-Frame method.
  assert(x.call(6, args) == kIOReturnBadArgument);
  x.request(6, 33);
  x.request(6, 33, kIOReturnBadArgument);
  x.prepare(4, 34);
  args = {};
  args.structureInputDescriptor = &x.settings;
  put(x.settings.bytes.data(), 0x94, 34);
  assert(x.call(4, args) == kIOReturnBadArgument && !gActive);
  args.structureOutputSize = 4;
  assert(x.call(4, args) == kIOReturnBadArgument && !gActive);
  ready = false;
  x.request(4, 34, kIOReturnNotReady);
  ready = true;
  failAllocationAt = 4;
  x.request(4, 34, kIOReturnNoMemory);
  failAllocationAt = -1;
  assert(!gActive && surfaces.size() == 2);
}

static void stream(bool h265) {
  Connection x;
  x.begin(h265);
  x.prepare(3, 0);
  x.request(3, 0);
  auto *start = x.prepare(4, 1);
  x.request(4, 1);
  const auto &headers = surfaces.at(get(start, 0x170))->bytes;
  uint32_t ids[2][8];
  for (unsigned i = 0; i < 8; ++i) {
    ids[0][i] = get(start, 0x174 + 4 * i);
    ids[1][i] = get(start, 0x1ec + 4 * i);
    assert(surfaces.count(get(start, 0x264 + 4 * i)) == 1);
  }
  {
    Connection second;
    second.begin();
    second.prepare(4, 1);
    second.request(4, 1, kIOReturnBusy);
  }
  x.pixels.format = h265 ? 0x34323066 : 0x34323076;
  const auto &packet = h265 ? hevc : avc;
  for (uint32_t i = 0; i < 35; ++i) {
    auto *p = x.prepare(7, i + 2);
    if (i == 0) {
      uint8_t in[24] = {};
      put(in, 0x14, 2);
      IOExternalMethodArguments args{};
      args.structureInput = in;
      args.structureInputSize = sizeof(in);
      assert(x.call(7, args) == kIOReturnBadArgument);
    }
    x.request(7, i + 2);
    const auto slot = get(p, 0x3a8);
    assert(slot == i % 8);
    const auto &out = surfaces.at(ids[0][slot])->bytes;
    const auto &params = surfaces.at(ids[1][slot])->bytes;
    const auto bits = get(p, 0x5528), slice = get(params.data(), 0x180);
    assert(bits && !(bits % 8) && bits == get(params.data(), 0x98));
    assert(get(params.data(), 0xf0) == 0 && get(params.data(), 0x180 + 0x220) == 0 &&
           bits / 8 + slice == packet.size());
    assert(!memcmp(headers.data(), packet.data(), bits / 8));
    assert(!memcmp(out.data(), packet.data() + bits / 8, slice));
    if (!i) x.request(7, 2, kIOReturnBadArgument);
  }
  x.prepare(6, 37);
  x.request(6, 37);
  x.prepare(5, 38);
  x.request(5, 38);
  assert(!cores && !gActive && surfaces.size() == 2);
  IOExternalMethodArguments a{};
  a.structureOutput = x.output;
  a.structureOutputSize = sizeof(x.output);
  x.output[0] = UINT32_MAX;
  assert(x.call(1, a) == kIOReturnSuccess && !callbacks && x.ring.refs == 1);
  assert(a.structureOutputSize == 4 && x.output[0] == 0 && x.output[1] == UINT32_MAX);
  x.begin(!h265);
  x.prepare(3, 0);
  x.request(3, 0);
}

static void activity() {
  Connection x;
  x.begin();
  auto &pixels = x.pixels.bytes;
  expectedInput = &pixels;
  uint32_t seq = 0;
  auto request = [&](uint32_t sel, IOReturn status = kIOReturnSuccess) {
    x.prepare(sel, seq);
    x.request(sel, seq++, status);
  };
  request(4);
  request(7);                      // first frame establishes the baseline
  pixels[1024] ^= 64;              // chroma only
  request(7);
  memset(pixels.data(), 23, 1024); // all samples changed by just 7
  request(7);
  memset(pixels.data(), 15, 64);   // 16 points decreased by 8
  request(7);
  request(7);                      // unchanged from previous frame
  pixels[31 * 32 + 31] = 255;      // one point at the opposite corner
  request(7);
  memset(pixels.data(), 255, 1024);
  malformed = true;                // reject this packet, then auto-stop
  driverLog.clear();
  request(7, kIOReturnOverrun);
  malformed = false;
  assert(driverLog.find("fydetab-venc: stopped frames=6 y_changed=3 y_major=1 idr=1 bytes=" +
                        std::to_string(avc.size() + 5 * pred.size()) +
                        " uv_changed=1 uv_nonzero=6\n") != std::string::npos);
  memset(pixels.data() + 1024, 0, 512);  // all-zero chroma (green-screen regression probe)
  request(4);
  request(7);
  // Per-frame ForceKeyFrame at record+0x928 (1 or 2 -> forceIdr=1; other values -> 0).
  auto *fk1 = x.prepare(7, seq);
  put(fk1, 0x928, 1);
  x.request(7, seq++);
  assert(lastForceIdr == 1 && get(fk1, 0x5b34) == 3);
  auto *fk3 = x.prepare(7, seq);
  put(fk3, 0x928, 3);
  x.request(7, seq++);
  assert(lastForceIdr == 0 && get(fk3, 0x5b34) == 1);
  driverLog.clear();
  request(5);
  assert(driverLog.find("fydetab-venc: stopped frames=3 y_changed=0 y_major=0 idr=2 bytes=" +
                        std::to_string(2 * avc.size() + pred.size()) +
                        " uv_changed=0 uv_nonzero=0\n") != std::string::npos);
  memset(pixels.data() + 1024, 128, 512);
  expectedInput = nullptr;
}

static void failures() {
  Connection x;
  x.begin();
  uint32_t seq = 0;
  auto fail = [&](IOReturn status) {
    x.prepare(4, seq);
    x.request(4, seq++);
    x.prepare(7, seq);
    x.request(7, seq++, status);
    assert(!gActive && !cores && surfaces.size() == 2 && x.pixels.refs == 1);
  };
  x.pixels.bytes.pop_back();
  fail(kIOReturnBadArgument);
  x.pixels.bytes.push_back(128);
  x.pixels.format = 0;
  fail(kIOReturnUnsupported);
  x.pixels.format = 0x34323076;
  failEncode = true;
  fail(kIOReturnError);
  failEncode = false;
  malformed = true;
  fail(kIOReturnOverrun);
  malformed = false;
  x.prepare(4, seq);
  x.request(4, seq++);
  failSend = true;
  x.prepare(7, seq);
  x.request(7, seq, kIOReturnError);
  assert(!gActive && !cores && surfaces.size() == 2);
  failSend = false;
  // Simulate disconnection before Stop/Close. The client destructor must
  // release the running core, all output buffers, the callback and ring.
  x.prepare(4, ++seq);
  x.request(4, seq);
  x.prepare(7, ++seq);
  x.request(7, seq);
  assert(gActive && cores == 1);
}

static void publish() {
  publishedProperties.clear();
  publishedRegistered = false;
  rk3588_venc_ave2_serve();
  assert(publishedRegistered);
  auto it = publishedProperties.find("NativeSandboxGrantProcess");
  assert(it != publishedProperties.end() &&
         it->second == "videocodecd,mediaserverd,replayd,mediaplaybackd,avconferenced");
}

int main() {
  publish();
  ownership();
  records();
  stream(false);
  stream(true);
  activity();
  failures();
  assert(surfaces.empty() && objects == 1 && !locks && !callbacks && !cores && !gActive);
  puts("AVE2 service: publish grant, ownership, request ABI, AVC/HEVC, callbacks and cleanup passed");
}
