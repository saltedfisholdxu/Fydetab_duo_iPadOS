"""Exercise fydetab-mediaparser-trace.patch CPU-burn stack sampler under ASan/UBSan."""
from pathlib import Path
import subprocess
import tempfile
import unittest

PATCHES = Path(__file__).resolve().parents[1] / "patches/xnu"
PATCH = PATCHES / "fydetab-mediaparser-trace.patch"


class MediaparserTrace(unittest.TestCase):
    def test_wiring(self):
        series = (PATCHES / "series").read_text().splitlines()
        self.assertEqual(series.count(PATCH.name), 1)
        self.assertLess(series.index("fydetab-photo-import.patch"), series.index(PATCH.name))
        text = PATCH.read_text()
        self.assertIn("fydetab_cpu_burn_stack(task, thread, procname, pid);", text)
        self.assertIn("fydetab_cpu_burn_stack(warn_task, current_thread(),", text)
        self.assertIn("fydetab_capture_stack(p, SIGKILL);", text)
        for name in ("mediaparserd", "assetsd", "photolibraryd", "MobileSlideShow",
                     "PhotosPicker", "PhotosFileProvid", "VideoConversionS", "ImageConversionS"):
            self.assertIn(f'strcmp(pname, "{name}") == 0', text)

    def test_cpu_burn_sampler_privacy_and_bounds(self):
        text = PATCH.read_text()
        block = text.split("+/* FYDE_CPUBURN_BEGIN */", 1)[1].split("+/* FYDE_CPUBURN_END */", 1)[0]
        helper = "\n".join(line[1:] for line in block.splitlines() if line.startswith("+"))
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "cpuburn"
            subprocess.run(
                ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-x", "c", "-", "-o", str(exe)],
                input=PREAMBLE + helper + MAIN,
                text=True,
                check=True,
            )
            lines = subprocess.check_output([str(exe)], text=True).splitlines()
        for line in lines:
            self.assertNotIn("deadbeef", line)
            self.assertLessEqual(len(line), 200)
        self.assertEqual(lines[:4], [
            "fydetab: cpu-burn mediaparserd pid=299 tid=4355 pc=0x193a00040 lr=0x193a00080",
            "fydetab: cpu-burn pid=299 base=0x180000000 slide=0x1c440000",
            "fydetab: cpu-burn pid=299 up=0 0x193a00100 0x193a00104",
            "fydetab: cpu-burn pid=299 depth=2 stop=end",
        ])
        # Rate limit caps total dumps at 8 regardless of repeated calls.
        self.assertEqual(sum(1 for l in lines if " depth=" in l or " unavailable=" in l), 8)


PREAMBLE = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int kern_return_t;
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#define MACH_VM_MAX_ADDRESS 0xfc0000000ULL
typedef uint64_t vm_map_offset_t;
typedef void *vm_map_t;
struct task_s { vm_map_t map; };
struct thread_s { uint64_t thread_id; };
typedef struct task_s *task_t;
typedef struct thread_s *thread_t;
#define TASK_NULL NULL
#define THREAD_NULL NULL

volatile int evb10_trace_exits = 0;
static int g_mode = 0;
static unsigned g_reads = 0;

static int evb10_user_context(thread_t thread, uint64_t out[20]) {
    (void)thread;
    if (g_mode == 1) return -1;
    for (int i = 0; i < 20; i++) out[i] = 0xdeadbeefdeadbeefULL;
    out[0] = 0x193a00040ULL;
    out[1] = 0x193a00080ULL;
    out[2] = 0x160000000ULL;
    out[3] = (g_mode == 2) ? (out[2] + 1) : (out[2] + 16);
    return 0;
}

static int evb10_shared_region(task_t task, uint64_t out[3]) {
    (void)task;
    if (g_mode == 3) return -1;
    out[0] = 0x180000000ULL;
    out[1] = 0xdeadbeefULL;
    out[2] = 0x1c440000ULL;
    return 0;
}

static kern_return_t vm_map_read_user(vm_map_t map, vm_map_offset_t addr, void *dst, size_t n) {
    (void)map;
    assert(n == 16 && addr == 0x160000010ULL + 16 * g_reads);
    uint64_t *f = (uint64_t *)dst;
    f[0] = (g_reads == 1) ? 0 : addr + 16;
    f[1] = 0x193a00100ULL + 4 * g_reads;
    g_reads++;
    return KERN_SUCCESS;
}
"""

MAIN = r"""
int main(void) {
    struct task_s task = { (vm_map_t)1 };
    struct thread_s thr = { 4355 };
    /* Suppressed when evb10_trace_exits != 2 or unrelated process. */
    evb10_trace_exits = 0;
    fydetab_cpu_burn_stack(&task, &thr, "mediaparserd", 299);
    evb10_trace_exits = 1;
    fydetab_cpu_burn_stack(&task, &thr, "mediaparserd", 299);
    evb10_trace_exits = 2;
    fydetab_cpu_burn_stack(&task, &thr, "SpringBoard", 50);

    /* Normal capture */
    g_mode = 0; g_reads = 0;
    fydetab_cpu_burn_stack(&task, &thr, "mediaparserd", 299);
    /* No-registers, misaligned-fp, no-cache, then hammer past rate limit of 8 */
    g_mode = 1; fydetab_cpu_burn_stack(&task, &thr, "mediaplaybackd", 300);
    g_mode = 2; fydetab_cpu_burn_stack(&task, &thr, "replayd", 301);
    g_mode = 3; g_reads = 0; fydetab_cpu_burn_stack(&task, &thr, "assetsd", 302);
    g_mode = 0;
    for (int i = 0; i < 10; i++) {
        g_reads = 0;
        fydetab_cpu_burn_stack(&task, &thr, "mediaparserd", 299);
    }
    return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
