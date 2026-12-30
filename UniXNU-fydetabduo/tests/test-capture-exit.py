"""Exercise the filtered XNU exit path in the same order as the board patches."""
from pathlib import Path
import signal
import subprocess
import tempfile
import unittest


PATCHES = Path(__file__).resolve().parents[1] / "patches/xnu"


def patched_source(directory):
    # The upstream board patch supplies the entire section of kern_exec.c
    # being edited. Replay both overlapping patches without an XNU checkout.
    source = directory / "bsd/kern/kern_exec.c"
    source.parent.mkdir(parents=True)
    lines = (PATCHES / "evb10-userland-mounts.patch").read_text().splitlines()
    base = "".join(line[1:] + "\n" for line in lines
                   if line.startswith("+") and not line.startswith("+++"))
    source.write_text(base)
    series = (PATCHES / "series").read_text().splitlines()
    order = ["fydetab-capture-exit.patch", "fydetab-bt-bootstrap.patch"]
    if [name for name in series if name in order] != order:
        raise AssertionError("capture and BT patches must appear once in order")

    def apply(name, *flags):
        subprocess.run(["git", "apply", *flags, str(PATCHES / name)],
                       cwd=directory, check=True)

    for name in order:
        apply(name)
    patched = source.read_text()
    for name in reversed(order):
        apply(name, "--reverse")
    if source.read_text() != base:
        raise AssertionError("reverse apply changed the original source")
    for name in order:
        apply(name)
    if source.read_text() != patched:
        raise AssertionError("reapplying changed the source")
    return patched


class CaptureExit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        root = Path(tmp.name)
        src = patched_source(root)
        # Keep the actual full-mode dispatch and its precedence over the
        # filtered boot option. Only the existing full-mode dump is stubbed.
        begin = src.index("static void\nevb10_crash_site(")
        trace = src.index("/* Called from exit_with_reason()")
        bt = src.index("static int fyde_bt_enabled(void)\n{")
        setup = src.index("\tchar mic_arg[8]")
        code = (PREAMBLE + src[src.index("extern int evb10_shared_region(",
                                       src.index("extern int evb10_user_context(")):begin]
                + src[trace:src.index("\n}\n", trace) + 3]
                + src[bt:src.index("\n}\n", bt) + 3]
                + "static void setup(void) {\nint ps_arg = 0;\n"
                + src[setup:src.index('\tif (PE_parse_boot_argn("emmc-systemos-union"', setup)]
                + "}\n" + MAIN)
        cls.binary = root / "filter"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-x", "c", "-", "-o", cls.binary], input=code, text=True, check=True)

    def trace(self, case="normal", name="backboardd", sig=signal.SIGABRT):
        lines = subprocess.check_output([self.binary, case, name, str(int(sig))],
                                        cwd=self.binary.parent, text=True, timeout=10).splitlines()
        for line in lines:
            self.assertLessEqual(len(line), 200)
            self.assertNotIn("deadbeef", line)
        return lines

    def test_filter_and_precedence(self):
        for name in ("backboardd", "SpringBoard", "replayd", "audiomxd",
                     "mediaserverd", "VTEncoderXPCService", "mediaplaybackd", "tccd"):
            lines = self.trace(name=name)
            self.assertEqual(lines[0], f"fydetab: capture-exit {name} pid=609 signal=6 "
                                       "code=0 reason=2/0x3100000001 desc=abort-test")
            self.assertEqual(len(lines), 5)
            self.assertTrue(all(line.startswith("fydetab: capture-stack pid=609 ")
                                for line in lines[1:]))
        for name in ("backboardd-extra", "Other", "bluetoothd", "BlueTool"):
            self.assertEqual(self.trace(name=name), [])
        for name in ("bluetoothd", "BlueTool"):
            self.assertEqual(self.trace("bt", name),
                             [f"fydetab-bt: exit {name} pid=609 signal=6 code=0"])
        self.assertEqual(self.trace("off"), [])
        full = self.trace("full")
        self.assertEqual(len(full), 2)
        self.assertTrue(full[0].startswith("evb10: exit pid 609 "))
        self.assertEqual(full[1], "original crash-site backboardd sig=6")

    def test_signal_and_description(self):
        for sig in (signal.SIGILL, signal.SIGTRAP, signal.SIGABRT, signal.SIGFPE,
                    signal.SIGBUS, signal.SIGSEGV, signal.SIGSYS):
            self.assertIn(f"signal={int(sig)} pc=0x180000080 lr=0x180000084",
                          self.trace(sig=sig)[1])
        self.assertEqual(self.trace("exit"), [
            "fydetab: capture-exit backboardd pid=609 signal=0 code=3 reason=0/0x0"])
        self.assertEqual(len(self.trace(sig=signal.SIGKILL)), 1)
        self.assertEqual(self.trace("long", "VTEncoderXPCService")[0].split(" desc=")[1],
                         "A" * 80)
        self.assertTrue(self.trace("multiline")[0].endswith(" desc=first"))

    def test_frames_and_slide(self):
        lines = self.trace()
        self.assertIn("base=0x180000000 slide=0x1c440000", lines[2])
        self.assertEqual(lines[3], "fydetab: capture-stack pid=609 up=0 0x180000100 0x180000104")
        self.assertTrue(lines[-1].endswith("depth=2 stop=end"))
        deep = self.trace("deep")
        frames = [word for line in deep if " up=" in line for word in line.split()[4:]]
        self.assertEqual(frames, [hex(0x180000100 + 4 * i) for i in range(20)])
        self.assertTrue(deep[-1].endswith("depth=20 stop=limit"))
        self.assertTrue(self.trace("exact")[-1].endswith("depth=20 stop=end"))
        self.assertIn("pc=0x0 lr=0x0", self.trace("bad-site")[1])
        self.assertIn("slide=0x0", self.trace("zero-slide")[2])
        no_cache = self.trace("no-cache")
        self.assertIn("cache=unavailable", no_cache[2])
        self.assertEqual(no_cache[3:], lines[3:])

    def test_missing_or_bad_frames(self):
        for case in ("not-current", "no-registers"):
            self.assertEqual(self.trace(case)[1:],
                             [f"fydetab: capture-stack pid=609 unavailable={case}"])
        for case in ("high-fp", "far-fp", "low-sp"):
            self.assertTrue(self.trace(case)[-1].endswith("depth=0 stop=fp-range"))
        for case, count in (("no-fp", 0), ("misaligned-fp", 0), ("fp-range", 0),
                            ("unreadable", 1), ("nonascending", 1), ("invalid-lr", 1)):
            with self.subTest(case=case):
                lines = self.trace(case)
                self.assertTrue(lines[-1].endswith(f"depth={count} stop={case}"))
                self.assertEqual(len(lines), 4 + bool(count))


PREAMBLE = r"""
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
struct cause { unsigned osr_namespace; unsigned long long osr_code; char *desc; };
typedef struct cause *os_reason_t;
struct proc { const char *p_name; int pid; os_reason_t p_exit_reason; };
typedef struct proc *proc_t, *task_t;
typedef uint64_t user_addr_t;
typedef void *thread_t;
#define MACH_VM_MAX_ADDRESS 0xfc0000000ull
#define OS_REASON_NULL NULL
#define THREAD_NULL NULL
#define KERN_SUCCESS 0
static int evb10_trace_exits;
static proc_t self;
static unsigned copies;
static const char *scenario, *arg;
static int is(const char *s) { return !strcmp(scenario, s); }
static int PE_parse_boot_arg_str(const char *key, char *out, size_t n) {
    if (!strcmp(key, "fydetab-bt")) return snprintf(out, n, "%s", is("bt") ? "2" : "1") > 0;
    assert(!strcmp(key, "fydetab-pdm"));
    return arg && snprintf(out, n, "%s", arg) > 0;
}
static int PE_parse_boot_argn(const char *key, int *out, size_t n) {
    assert(!strcmp(key, "evb10-ps") && n == sizeof(*out));
    *out = is("full") ? 15 : 0;
    return *out != 0;
}
static void evb10_ps_thread(void) {}
static int kernel_thread_start(void (*fn)(void), void *val, thread_t *thread) {
    assert(fn == evb10_ps_thread && (uintptr_t)val == 15 && thread);
    return KERN_SUCCESS;
}
static void thread_deallocate(thread_t thread) { (void)thread; }
static int proc_getpid(proc_t p) { return p->pid; }
static int proc_ppid(proc_t p) { (void)p; return 1; }
static char *exit_reason_get_string_desc(os_reason_t c) { return c ? c->desc : NULL; }
proc_t current_proc(void) { return self; }
thread_t current_thread(void) { return self; }
task_t proc_task(proc_t p) { assert(p == self && p); return p; }
static void evb10_crash_site(proc_t p, int sig) {
    printf("original crash-site %s sig=%d\n", p->p_name, sig);
}
int evb10_user_context(thread_t thread, uint64_t out[20]) {
    assert(thread && !is("not-current") && !is("full"));
    if (is("no-registers")) return -1;
    for (int i=0; i<20; ++i) out[i] = 0xdeadbeefdeadbeefull;
    out[0] = 0x180000080ull; out[1] = 0x180000084ull; out[2] = 0x160000000ull;
    out[3] = is("no-fp") ? 0 : is("misaligned-fp") ? out[2]+1 :
             is("fp-range") ? out[2]-16 : out[2]+16;
    out[10] = 0x180090000ull; /* readable-looking x19 must never be inspected */
    if (is("bad-site")) { out[0] = 0xdeadbeef; out[1] = 0x180000001ull; }
    if (is("far-fp")) out[3] = out[2] + 8 * 1024 * 1024;
    if (is("high-fp")) { out[2] = MACH_VM_MAX_ADDRESS-32; out[3] = out[2]+24; }
    if (is("low-sp")) { out[2] = 16; out[3] = 32; }
    return 0;
}
int evb10_shared_region(task_t task, uint64_t out[3]) {
    assert(task && task == self);
    if (is("no-cache")) return -1;
    out[0] = 0x180000000ull; out[1] = 0xdeadbeef;
    out[2] = is("zero-slide") ? 0 : 0x1c440000ull;
    return 0;
}
int copyin(user_addr_t fp, void *out, size_t n) {
    assert(self && n == 16 && copies < 20 && fp == 0x160000010ull + 16 * copies);
    if (is("unreadable") && copies == 1) return -1;
    uint64_t *frame = out;
    frame[0] = fp + 16;
    if (is("nonascending")) frame[0] = fp;
    if (!is("deep") && copies == (is("exact") ? 19u : 1u)) frame[0] = 0;
    frame[1] = (is("invalid-lr") && copies) ? 0xdeadbeefdeadbeefull : 0x180000100ull + 4 * copies;
    copies++;
    return 0;
}
"""

MAIN = r"""
int main(int argc, char **argv) {
    assert(argc == 4);
    scenario = argv[1];
    if (!is("full")) {
        const char *off[] = {NULL, "", "0", "01", "10", "1x"};
        for (unsigned i=0; i<sizeof(off)/sizeof(*off); ++i) {
            arg = off[i]; setup(); assert(!evb10_trace_exits);
        }
    }
    arg = is("off") ? NULL : "1";
    setup();
    assert(evb10_trace_exits == (is("off") ? 0 : is("full") ? 1 : 2));
    struct cause why = {2, 0x3100000001ull, "abort-test"};
    char long_desc[201];
    if (is("long")) {
        memset(long_desc, 'A', sizeof(long_desc)-1);
        long_desc[sizeof(long_desc)-1] = 0;
        why = (struct cause){UINT32_MAX, UINT64_MAX, long_desc};
    }
    if (is("multiline")) why.desc = "first\nsecond";
    struct proc p = {argv[2], is("long") ? 2147483647 : 609, is("exit") ? NULL : &why};
    self = is("not-current") ? NULL : &p;
    evb10_exit_trace(&p, is("exit") ? 3 << 8 : atoi(argv[3]));
    return 0;
}
"""
