// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only substitutes for the IOKit and RK3588 encoder boundaries. The
// request parser, session lifecycle and sample writer are the driver's own.
#pragma once

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using UInt32 = uint32_t;
using io_user_reference_t = uint64_t;
using mach_vm_address_t = uint64_t;
using OSAsyncReference64 = io_user_reference_t[8];
using IOReturn = int;
enum : IOReturn {
  kIOReturnSuccess, kIOReturnError, kIOReturnBadArgument, kIOReturnUnsupported,
  kIOReturnNoMemory, kIOReturnOverrun, kIOReturnNotPrivileged,
  kIOReturnNotReady, kIOReturnBusy, kIOReturnNoResources, kIOReturnNotOpen
};

namespace ave_host {
using Bytes = std::vector<uint8_t>;
struct Task {
  bool platform = true;
  uint8_t uuid[16] = {0x1f,0x39,0x99,0x03,0x11,0xfd,0x33,0xf5,
                      0x95,0xe4,0xeb,0x57,0xce,0xeb,0xbf,0x22};
};
struct Completion {
  uint64_t callback, context;
  IOReturn result;
  uint64_t args[3];
};
inline Task owner, other;
inline Task *caller = &owner;
inline std::vector<Completion> sent;
inline int objects, locks, callbacks, cores;
inline int failAllocationAt = -1;
inline bool ready = true, failEncode, failSend, malformed;
inline std::map<std::string, std::string> publishedProperties;
inline bool publishedRegistered;
}  // namespace ave_host

using task_t = ave_host::Task *;
using proc_t = task_t;
inline task_t current_task() { return ave_host::caller; }
inline proc_t current_proc() { return current_task(); }
inline bool task_get_platform_binary(task_t task) { return task && task->platform; }
inline void proc_getexecutableuuid(proc_t p, unsigned char *b, unsigned long n) {
  assert(n == sizeof(p->uuid));
  memcpy(b, p->uuid, n);
}
inline void proc_selfname(char *buf, int size) {
  if (size > 0) snprintf(buf, static_cast<size_t>(size), "host-test");
}
inline int proc_selfpid() { return 42; }

struct IOLock { bool held = false; };
inline IOLock *IOLockAlloc() { ++ave_host::locks; return new IOLock; }
inline void IOLockLock(IOLock *l) { assert(l && !l->held); l->held = true; }
inline void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
inline void IOLockFree(IOLock *l) { assert(!l->held); --ave_host::locks; delete l; }

#define OSDeclareDefaultStructors(T)
#define OSDefineMetaClassAndStructors(T, Base)
#define OSTypeAlloc(T) new T
struct OSObject {
  int refs = 1;
  OSObject() { ++ave_host::objects; }
  virtual ~OSObject() { --ave_host::objects; }
  virtual void free() {}
  void retain() { assert(refs > 0); ++refs; }
  void release() {
    assert(refs > 0);
    if (!--refs) { free(); delete this; }
  }
};
struct IOMemoryDescriptor {
  ave_host::Bytes bytes;
  bool wired = false, failPrepare = false;
  uint64_t getLength() const { return bytes.size(); }
  IOReturn prepare(unsigned) {
    assert(!wired);
    if (failPrepare) return kIOReturnError;
    wired = true;
    return kIOReturnSuccess;
  }
  IOReturn complete(unsigned) {
    assert(wired);
    wired = false;
    return kIOReturnSuccess;
  }
  uint64_t readBytes(uint64_t offset, void *out, uint64_t size) {
    assert(wired && offset <= bytes.size() && size <= bytes.size() - offset);
    memcpy(out, bytes.data() + offset, size);
    return size;
  }
};
constexpr unsigned kIODirectionOut = 1;
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
  uint32_t asyncWakePort;
  uint32_t scalarInputCount, scalarOutputCount;
  const void *structureInput;
  uint32_t structureInputSize;
  IOMemoryDescriptor *structureInputDescriptor;
  void *structureOutput;
  uint32_t structureOutputSize;
  IOMemoryDescriptor *structureOutputDescriptor;
};
struct IOUserClient;
struct IOService : OSObject {
  std::map<std::string, std::string> properties;
  bool init() { return true; }
  bool attach(IOService *s) { return s; }
  bool start(IOService *s) { return s; }
  void detach(IOService *) {}
  void terminate() {}
  bool setProperty(const char *key, const char *value) {
    properties[key] = value;
    return true;
  }
  static IOService *getResourceService() { static IOService resource; return &resource; }
  void registerService() {
    ave_host::publishedProperties = properties;
    ave_host::publishedRegistered = true;
  }
  virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) { return kIOReturnUnsupported; }
};
struct IOUserClient : IOService {
  virtual bool initWithTask(task_t task, void *, UInt32) { return task != nullptr; }
  virtual IOReturn clientClose() = 0;
  virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *,
                                  OSObject *, void *) = 0;
  static void setAsyncReference64(OSAsyncReference64 ref, uint32_t port,
                                  mach_vm_address_t fn, io_user_reference_t ctx, task_t task) {
    assert(port && task == current_task());
    ++ave_host::callbacks;
    ref[0] = port;
    ref[1] = fn;
    ref[2] = ctx;
  }
  static IOReturn releaseAsyncReference64(OSAsyncReference64 ref) {
    assert(ref[0] && ave_host::callbacks > 0);
    --ave_host::callbacks;
    return kIOReturnSuccess;
  }
  static IOReturn sendAsyncResult64(OSAsyncReference64 ref, IOReturn result,
                                     io_user_reference_t args[], UInt32 count) {
    assert(ref[0] && ave_host::callbacks && count == 3);
    if (ave_host::failSend) return kIOReturnError;
    ave_host::sent.push_back({ref[1], ref[2], result, {args[0], args[1], args[2]}});
    return kIOReturnSuccess;
  }
};

namespace ave_host {
// The surface table is a weak index. Only the creator and each open mapping
// hold a reference, so lost mappings show up in the lifetime assertions.
struct Surface;
inline std::map<uint32_t, Surface *> surfaces;
struct Surface : OSObject {
  uint8_t reserved[0x170 - sizeof(OSObject)] = {};
  task_t task;
  uint32_t id, format = 0, planes = 0;
  uint64_t width = 0, height = 0;
  Bytes bytes;
  explicit Surface(size_t size, task_t task = current_task()) : task(task), bytes(size) {
    assert(reinterpret_cast<uintptr_t>(&this->task) - reinterpret_cast<uintptr_t>(this) == 0x170);
    static uint32_t next;
    id = ++next;
    surfaces.emplace(id, this);
  }
  ~Surface() override { surfaces.erase(id); }
};
}  // namespace ave_host

constexpr size_t kSlotWord = 0x3a8;
template <typename T> T field(const void *base, size_t offset) {
  T value;
  memcpy(&value, static_cast<const uint8_t *>(base) + offset, sizeof(value));
  return value;
}

inline OSObject *createDataSurface(task_t task, uint64_t size, uint32_t *id) {
  assert(task == current_task() && size && size <= (16u << 20));
  *id = 0;
  if (ave_host::failAllocationAt == 0) return nullptr;
  if (ave_host::failAllocationAt > 0) --ave_host::failAllocationAt;
  auto *s = new ave_host::Surface(size, task);
  *id = s->id;
  return s;
}
struct SurfaceMap {
  OSObject *object = nullptr;
  uint8_t *kva = nullptr;
  uint64_t length = 0, width = 0, height = 0;
  uint32_t id = 0, format = 0, planes = 0;
  struct Plane { uint64_t stride, offset, height; } plane[2] = {};
  bool valid() const { return kva; }
  void release() {
    if (object) object->release();
    *this = {};
  }
  bool open(uint32_t key) {
    assert(!object);
    auto it = ave_host::surfaces.find(key);
    if (it == ave_host::surfaces.end()) return false;
    auto *s = it->second;
    s->retain();
    object = s;
    id = key;
    kva = s->bytes.data();
    length = s->bytes.size();
    width = s->width;
    height = s->height;
    format = s->format;
    planes = s->planes;
    plane[0] = {width, 0, height};
    plane[1] = {width, width * height, height / 2};
    return true;
  }
};

struct Rk3588VencCoreSettings { uint32_t width, height, bitrate, fpsNum, fpsDen, gop, hevc; };
inline int rk3588_venc_ready() { return ave_host::ready; }
struct Rk3588VencCoreSource { uint8_t *y, *uv; uint32_t yStride, vStride; };
struct Rk3588VencCoreResult {
  const uint8_t *data;
  uint32_t length;
  int isIdr, qp;
  uint32_t totalUs, blockUs;
};
struct Rk3588VencCoreStream {
  Rk3588VencCoreSettings settings;
  uint8_t y[32 * 32], uv[32 * 16];
};
inline Rk3588VencCoreStream *rk3588_venc_core_open(const Rk3588VencCoreSettings *settings,
                                                  Rk3588VencCoreSource *source) {
  assert(settings->width == 32 && settings->height == 32);
  assert(!ave_host::cores);
  ++ave_host::cores;
  auto *core = new Rk3588VencCoreStream{};
  core->settings = *settings;
  *source = {core->y, core->uv, 32, 32};
  return core;
}
inline void rk3588_venc_core_close(Rk3588VencCoreStream *s) {
  assert(ave_host::cores == 1 && s);
  --ave_host::cores;
  delete s;
}
int rk3588_venc_core_encode(Rk3588VencCoreStream *, int64_t, int, Rk3588VencCoreResult *);
