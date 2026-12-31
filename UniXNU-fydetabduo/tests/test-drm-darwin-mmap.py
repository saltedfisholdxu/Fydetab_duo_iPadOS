"""Verify drm_darwin.c per-BO mmap refcounting and concurrency under ASan/UBSan and TSan."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

WS = Path(__file__).resolve().parents[2]
DRM_SRC = WS / "refs/Ken-u-MaliMetal/darwin-drm"
PATCHES = WS / "UniXNU-fydetabduo/patches/malimetal"
MALI_INC = WS / "UniXNU-fydetabduo/package/Mali"
MESA_INC = Path("/Volumes/UnixnuWork/malimetal/src/mesa/include")


@unittest.skipUnless(sys.platform == "darwin", "requires Darwin host compiler and mach/pthread headers")
class DrmDarwinMmap(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not (DRM_SRC / "drm_darwin.c").is_file():
            raise unittest.SkipTest("refs/Ken-u-MaliMetal/darwin-drm not present")
        if not (MALI_INC / "mali_uapi.h").is_file():
            raise unittest.SkipTest("package/Mali/mali_uapi.h not present")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.stage = Path(cls.tmp.name) / "darwin-drm"
        shutil.copytree(DRM_SRC, cls.stage)
        for name in (
            "0006-darwin-drm-virtual-fd-and-sysinfo-fallback.patch",
            "0011-darwin-drm-refcount-bo-mmap.patch",
        ):
            subprocess.run(
                ["patch", "-d", str(cls.stage), "-p1", "-s"],
                input=(PATCHES / name).read_text(),
                text=True,
                check=True,
            )
        cls.harness = Path(cls.tmp.name) / "harness.c"
        cls.harness.write_text(HARNESS)

    def _run_with_sanitizer(self, san_flags, tag):
        exe = Path(self.tmp.name) / f"drm_mmap_{tag}"
        inc_flags = [
            f"-I{self.stage / 'include'}",
            f"-I{MALI_INC}",
        ]
        if MESA_INC.is_dir():
            inc_flags.append(f"-I{MESA_INC}")
        cmd = [
            "cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-function", "-pthread",
            *san_flags, "-fno-sanitize-recover=all",
            *inc_flags,
            str(self.harness),
            "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        out = subprocess.check_output([str(exe)], text=True, timeout=60)
        self.assertIn("DRM_DARWIN_MMAP_OK", out)

    def test_refcount_and_races_asan_ubsan(self):
        self._run_with_sanitizer(["-fsanitize=address,undefined"], "asan")

    def test_refcount_and_races_tsan(self):
        self._run_with_sanitizer(["-fsanitize=thread"], "tsan")


HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

/* Intercept IOKit entry points inside drm_darwin.c with a strict XNU model:
 * IOConnectMapMemory64 without kIOMapUnique returns one un-refcounted VA per BO;
 * IOConnectUnmapMemory64 immediately mprotect(PROT_NONE)s the VA so any live
 * thread reading/writing it faults immediately. */
#define IOServiceGetMatchingService fake_IOServiceGetMatchingService
#define IOServiceMatching           fake_IOServiceMatching
#define IOServiceOpen               fake_IOServiceOpen
#define IOObjectRelease             fake_IOObjectRelease
#define IOConnectCallStructMethod   fake_IOConnectCallStructMethod
#define IOConnectMapMemory64        fake_IOConnectMapMemory64
#define IOConnectUnmapMemory64      fake_IOConnectUnmapMemory64

static io_service_t fake_IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
static CFMutableDictionaryRef fake_IOServiceMatching(const char *name);
static kern_return_t fake_IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
static kern_return_t fake_IOObjectRelease(io_object_t object);
static kern_return_t fake_IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
                                                    size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
static kern_return_t fake_IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
                                               mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options);
static kern_return_t fake_IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
                                                 mach_vm_address_t atAddress);

#include "darwin-drm/drm_darwin.c"

#undef IOServiceGetMatchingService
#undef IOServiceMatching
#undef IOServiceOpen
#undef IOObjectRelease
#undef IOConnectCallStructMethod
#undef IOConnectMapMemory64
#undef IOConnectUnmapMemory64

#define FAKE_BO_MAX 32
#define FAKE_BO_SIZE 16384

struct fake_bo {
   void *va;
   size_t size;
   int mapped;
   int destroyed;
   int map_calls;
   int unmap_calls;
   int fail_next_map;
   size_t reported_size;
};

static pthread_mutex_t fk_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fk_cond = PTHREAD_COND_INITIALIZER;
static struct fake_bo fk_bos[FAKE_BO_MAX];

/* Controls for deterministic ABA / stall tests. */
static uint32_t fk_stall_unmap_handle = 0;
static int fk_unmap_entered = 0;
static int fk_unmap_release = 0;
static uint32_t fk_recycle_from_handle = 0;
static uint32_t fk_recycle_to_handle = 0;
static int fk_destroy_while_unmapping = 0;

static void fake_bo_init(uint32_t h, size_t sz)
{
   void *p = mmap(NULL, sz, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
   assert(p != MAP_FAILED);
   fk_bos[h] = (struct fake_bo){ .va = p, .size = sz, .reported_size = sz };
}

static io_service_t fake_IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching)
{
   (void)mainPort; (void)matching;
   return 1;
}

static CFMutableDictionaryRef fake_IOServiceMatching(const char *name)
{
   (void)name;
   return NULL;
}

static kern_return_t fake_IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect)
{
   (void)service; (void)owningTask; (void)type;
   *connect = 1;
   return KERN_SUCCESS;
}

static kern_return_t fake_IOObjectRelease(io_object_t object)
{
   (void)object;
   return KERN_SUCCESS;
}

static kern_return_t fake_IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
                                                    size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt)
{
   (void)connection; (void)inputStructCnt;
   if (selector == MALI_DEV_QUERY) {
      if (outputStruct && outputStructCnt && *outputStructCnt >= sizeof(struct mali_dev_info))
         memset(outputStruct, 0, sizeof(struct mali_dev_info));
      return KERN_SUCCESS;
   }
   if (selector == MALI_BO_CREATE_HOST) {
      const struct mali_bo_create_host_in *in = inputStruct;
      struct mali_bo_create_out *out = outputStruct;
      (void)in;
      out->handle = 15;
      return KERN_SUCCESS;
   }
   if (selector == MALI_BO_DESTROY) {
      const struct mali_bo_destroy_in *in = inputStruct;
      pthread_mutex_lock(&fk_lock);
      if (in->handle < FAKE_BO_MAX) {
         if (fk_stall_unmap_handle == in->handle && fk_unmap_entered && !fk_unmap_release)
            fk_destroy_while_unmapping = 1;
         fk_bos[in->handle].destroyed++;
      }
      pthread_mutex_unlock(&fk_lock);
      return KERN_SUCCESS;
   }
   return KERN_SUCCESS;
}

static kern_return_t fake_IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
                                               mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options)
{
   (void)connect; (void)intoTask; (void)options;
   assert(memoryType > 0 && memoryType < FAKE_BO_MAX);
   pthread_mutex_lock(&fk_lock);
   struct fake_bo *bo = &fk_bos[memoryType];
   bo->map_calls++;
   if (bo->fail_next_map) {
      bo->fail_next_map = 0;
      pthread_mutex_unlock(&fk_lock);
      return kIOReturnNoMemory;
   }
   if (fk_recycle_to_handle == memoryType && fk_recycle_from_handle) {
      /* Simulate XNU handing the exact VA just unmapped from fk_recycle_from_handle to memoryType. */
      bo->va = fk_bos[fk_recycle_from_handle].va;
   }
   assert(mprotect(bo->va, bo->size, PROT_READ | PROT_WRITE) == 0);
   bo->mapped = 1;
   *atAddress = (mach_vm_address_t)(uintptr_t)bo->va;
   *ofSize = bo->reported_size;
   pthread_mutex_unlock(&fk_lock);
   return KERN_SUCCESS;
}

static kern_return_t fake_IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
                                                 mach_vm_address_t atAddress)
{
   (void)connect; (void)fromTask;
   assert(memoryType > 0 && memoryType < FAKE_BO_MAX);
   pthread_mutex_lock(&fk_lock);
   struct fake_bo *bo = &fk_bos[memoryType];
   assert((uintptr_t)bo->va == (uintptr_t)atAddress);
   assert(bo->mapped == 1);
   bo->unmap_calls++;
   bo->mapped = 0;
   assert(mprotect(bo->va, bo->size, PROT_NONE) == 0);
   if (fk_stall_unmap_handle == memoryType) {
      fk_unmap_entered = 1;
      pthread_cond_broadcast(&fk_cond);
      while (!fk_unmap_release)
         pthread_cond_wait(&fk_cond, &fk_lock);
      fk_stall_unmap_handle = 0;
   }
   pthread_mutex_unlock(&fk_lock);
   return KERN_SUCCESS;
}

struct stress_arg {
   int fd;
   int tid;
};

static void *stress_worker(void *arg)
{
   struct stress_arg *a = arg;
   for (int iter = 0; iter < 300; iter++) {
      uint32_t h = (uint32_t)(1 + ((iter + a->tid) % 4));
      void *p = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, (off_t)h << 12);
      assert(p != MAP_FAILED);
      volatile uint8_t *bytes = (volatile uint8_t *)p;
      /* Touch distinct byte owned by this thread to prove mapping stays live without data race. */
      bytes[a->tid * 64] = (uint8_t)(iter & 0xff);
      assert(bytes[a->tid * 64] == (uint8_t)(iter & 0xff));
      /* Nested map on same handle in same thread */
      if ((iter & 3) == 0) {
         void *p2 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, (off_t)h << 12);
         assert(p2 == p);
         assert(drm_darwin_munmap(p2, FAKE_BO_SIZE) == 0);
         /* Mapping MUST still be live after first munmap! */
         bytes[a->tid * 64 + 1] = 0x5a;
         assert(bytes[a->tid * 64 + 1] == 0x5a);
      }
      assert(drm_darwin_munmap(p, FAKE_BO_SIZE) == 0);
   }
   return NULL;
}

struct unmap_arg { void *addr; };
static void *unmap_thread(void *arg)
{
   struct unmap_arg *u = arg;
   assert(drm_darwin_munmap(u->addr, FAKE_BO_SIZE) == 0);
   return NULL;
}

struct close_arg { int fd; uint32_t handle; };
static void *close_thread(void *arg)
{
   struct close_arg *c = arg;
   assert(drmCloseBufferHandle(c->fd, c->handle) == 0);
   return NULL;
}

int main(void)
{
   int fd = drm_darwin_open_render();
   assert(fd == DRM_DARWIN_RENDER_FD);

   for (uint32_t h = 1; h <= 10; h++)
      fake_bo_init(h, FAKE_BO_SIZE);

   /* 1. Nested refcount: 3 maps -> 1 kernel map; 2 unmaps -> stays live; 3rd unmap -> 1 kernel unmap. */
   void *p1 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 1LL << 12);
   void *p2 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 1LL << 12);
   void *p3 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 1LL << 12);
   assert(p1 != MAP_FAILED && p1 == p2 && p2 == p3);
   assert(fk_bos[1].map_calls == 1 && fk_bos[1].unmap_calls == 0);
   assert(drm_darwin_munmap(p1, FAKE_BO_SIZE) == 0);
   ((volatile uint8_t *)p2)[0] = 0xAB;
   assert(drm_darwin_munmap(p2, FAKE_BO_SIZE) == 0);
   assert(((volatile uint8_t *)p3)[0] == 0xAB);
   assert(fk_bos[1].unmap_calls == 0);
   assert(drm_darwin_munmap(p3, FAKE_BO_SIZE) == 0);
   assert(fk_bos[1].unmap_calls == 1 && fk_bos[1].mapped == 0);

   /* 2. Failure & undersized-BO cleanup leaves no stale slot. */
   fk_bos[5].fail_next_map = 1;
   assert(drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 5LL << 12) == MAP_FAILED);
   fk_bos[5].reported_size = 4096;
   assert(drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 5LL << 12) == MAP_FAILED);
   assert(fk_bos[5].mapped == 0);
   fk_bos[5].reported_size = FAKE_BO_SIZE;
   void *p5 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 5LL << 12);
   assert(p5 != MAP_FAILED);
   assert(drm_darwin_munmap(p5, FAKE_BO_SIZE) == 0);

   /* 3. Host BO refcounting never invokes IOConnectUnmapMemory64. */
   uint8_t host_buf[4096] = {0};
   uint32_t host_h = 0;
   assert(drm_darwin_bo_create_host(fd, host_buf, sizeof(host_buf), &host_h) == 0);
   void *hb1 = drm_darwin_mmap(NULL, sizeof(host_buf), PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)host_h << 12);
   void *hb2 = drm_darwin_mmap(NULL, sizeof(host_buf), PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)host_h << 12);
   assert(hb1 == host_buf && hb2 == host_buf);
   assert(drm_darwin_munmap(hb1, sizeof(host_buf)) == 0);
   assert(drm_darwin_munmap(hb2, sizeof(host_buf)) == 0);
   assert(drmCloseBufferHandle(fd, host_h) == 0);

   /* 4. Multi-threaded stress on shared BOs (8 threads x 300 iters). */
   pthread_t workers[8];
   struct stress_arg sargs[8];
   for (int t = 0; t < 8; t++) {
      sargs[t] = (struct stress_arg){ fd, t };
      assert(pthread_create(&workers[t], NULL, stress_worker, &sargs[t]) == 0);
   }
   for (int t = 0; t < 8; t++)
      assert(pthread_join(workers[t], NULL) == 0);
   for (uint32_t h = 1; h <= 4; h++)
      assert(fk_bos[h].mapped == 0 && fk_bos[h].map_calls == fk_bos[h].unmap_calls);

   /* 5. VA-recycling ABA race: handle 6 stalls mid-unmap after XNU released its VA;
    *    handle 7 maps the exact recycled VA, writes, and unmaps BEFORE handle 6 finishes unmap! */
   void *p6 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 6LL << 12);
   assert(p6 != MAP_FAILED);
   pthread_mutex_lock(&fk_lock);
   fk_stall_unmap_handle = 6;
   fk_unmap_entered = 0;
   fk_unmap_release = 0;
   fk_recycle_from_handle = 6;
   fk_recycle_to_handle = 7;
   pthread_mutex_unlock(&fk_lock);

   pthread_t tu, tc;
   struct unmap_arg uarg = { p6 };
   assert(pthread_create(&tu, NULL, unmap_thread, &uarg) == 0);

   pthread_mutex_lock(&fk_lock);
   while (!fk_unmap_entered)
      pthread_cond_wait(&fk_cond, &fk_lock);
   pthread_mutex_unlock(&fk_lock);

   /* Launch drmCloseBufferHandle(6) while handle 6's unmap is stalled: must wait! */
   struct close_arg carg = { fd, 6 };
   assert(pthread_create(&tc, NULL, close_thread, &carg) == 0);

   /* Map handle 7 -> gets exact same VA p6 while handle 6's slot is busy=1! */
   void *p7 = drm_darwin_mmap(NULL, FAKE_BO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 7LL << 12);
   assert(p7 == p6);
   ((volatile uint8_t *)p7)[0] = 0x77;
   assert(((volatile uint8_t *)p7)[0] == 0x77);
   /* Unmap p7 MUST match handle 7's live slot, NOT handle 6's busy dying slot! */
   assert(drm_darwin_munmap(p7, FAKE_BO_SIZE) == 0);
   assert(fk_bos[7].mapped == 0 && fk_bos[7].unmap_calls == 1);

   /* Release handle 6's stalled unmap and verify drmCloseBufferHandle waited cleanly. */
   pthread_mutex_lock(&fk_lock);
   fk_recycle_from_handle = 0;
   fk_recycle_to_handle = 0;
   fk_unmap_release = 1;
   pthread_cond_broadcast(&fk_cond);
   pthread_mutex_unlock(&fk_lock);

   assert(pthread_join(tu, NULL) == 0);
   assert(pthread_join(tc, NULL) == 0);
   assert(fk_destroy_while_unmapping == 0);
   assert(fk_bos[6].destroyed == 1 && fk_bos[6].mapped == 0);

   /* No slots leaked. */
   pthread_mutex_lock(&g_lock);
   assert(g_nmappings == 0);
   pthread_mutex_unlock(&g_lock);

   puts("DRM_DARWIN_MMAP_OK");
   return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
