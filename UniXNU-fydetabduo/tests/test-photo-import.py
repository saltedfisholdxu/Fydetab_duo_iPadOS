"""Exercise the actual filtered XNU photo telemetry with host sanitizers."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

PATCHES = Path(__file__).resolve().parents[1] / "patches/xnu"
PATCH = PATCHES / "fydetab-photo-import.patch"


class PhotoImport(unittest.TestCase):
    def test_wiring(self):
        series = (PATCHES / "series").read_text().splitlines()
        self.assertEqual(series.count(PATCH.name), 1)
        self.assertLess(series.index("fydetab-bt-bootstrap.patch"), series.index(PATCH.name))
        patch = PATCH.read_text()
        self.assertIn("fydetab_photo_lifecycle(p, -1, 0);", patch)
        self.assertIn("fydetab_photo_lifecycle(p, WTERMSIG(rv), WEXITSTATUS(rv));", patch)
        for op in ("OPEN", "RENAME", "LINK", "UNLINK", "CLONE"):
            self.assertIn("fyde_photo_result(FY_" + op + ",", patch)
        self.assertIn("error = nameiat(&nd, fd2);\n \tif (error != 0) {\n+\t\tphoto_target_missed = !photo_kind;", patch)
        self.assertIn("vnode_put(vp);\n+\tif (photo_target_missed) {\n+\t\tphoto_kind = fyde_photo_miss(link, segflg);", patch)
        self.assertIn("if ((error = nameiat(&fromnd, uap->src_dirfd))) {\n+\t\tfyde_photo_result(FY_CLONE, fyde_photo_miss(uap->src, UIO_USERSPACE), error);", patch)
        added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+"))
        self.assertIn("fyde_playback_kill(p, reason);", added)
        self.assertIn("fyde_photo_result(photo_op, photo_kind, 0);", added)
        self.assertEqual(added.count("printf("), 4)
        self.assertNotIn("return error", added)
        self.assertNotIn("copyout(", added)

    @unittest.skipUnless(sys.platform == "darwin", "requires the Darwin kcdata iterators")
    def test_signal_context(self):
        block = PATCH.read_text().split("+/* FYDE_KILL_BEGIN */", 1)[1].split("+/* FYDE_KILL_END */", 1)[0]
        helper = "\n".join(line[1:] for line in block.splitlines() if line.startswith("+"))
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "signal"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c", "-", "-o", exe], text=True, check=True,
                           input=SIGNAL_TEST.replace("/* insert */", helper))
            lines = subprocess.check_output([exe], text=True).splitlines()
        self.assertEqual(lines, ["fydetab: playback-kill pid=55 sender=1 role=launchd",
                                 "fydetab: playback-kill pid=55 sender=1 role=other",
                                 "fydetab: playback-kill pid=55 sender=0 role=kernel_task"])

    def test_privacy_scope_and_limits(self):
        text = PATCH.read_text()
        block = text.split("+/* FYDE_PHOTO_BEGIN */", 1)[1].split("+/* FYDE_PHOTO_END */", 1)[0]
        helpers = "\n".join(line[1:] for line in block.splitlines() if line.startswith("+"))
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "photo"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c", "-", "-o", exe], text=True, check=True,
                           input=PREAMBLE + helpers + MAIN)
            lines = subprocess.check_output([exe], text=True).splitlines()
        self.assertEqual(lines[:9], [
            "fydetab: photo proc=replay pid=21 op=exec kind=none err=0",
            "fydetab: photo proc=writer pid=21 op=open kind=movie err=0",
            "fydetab: photo proc=assets pid=21 op=rename kind=movie err=13",
            "fydetab: photo proc=library pid=21 op=link kind=db err=0",
            "fydetab: photo proc=viewer pid=21 op=clone kind=movie err=0",
            "fydetab: photo proc=assets pid=21 op=unlink kind=db err=2",
            "fydetab: photo proc=assets pid=21 op=link kind=movie err=13",
            "fydetab: photo proc=assets pid=21 op=clone kind=movie err=2",
            "fydetab: photo proc=assets pid=21 op=exit kind=none err=0 signal=6 code=0"])
        self.assertEqual(lines[9:17], [
            "fydetab: photo proc=viewer pid=21 op=read-open kind=movie err=0"] * 8)
        self.assertEqual(lines[17:-1], [
            "fydetab: photo proc=assets pid=21 op=open kind=db err=0"] * 8)
        self.assertEqual(lines[-1], "fydetab: photo proc=assets pid=21 op=open kind=db err=28")


PREAMBLE = r"""
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
// Darwin-only open flags for hosts with a different fcntl.h.
#ifndef O_EVTONLY
#define O_EVTONLY 0x00008000
#endif
#ifndef O_EXEC
#define O_EXEC 0x40000000
#endif
typedef struct proc {const char *p_name;} *proc_t;
static struct proc current;
static int proc_getpid(proc_t p) {assert(p == &current); return 21;}
static proc_t current_proc(void) {return &current;}
volatile int evb10_trace_exits;
#define os_atomic_inc_orig(p, order) __atomic_fetch_add(p, 1, __ATOMIC_RELAXED)
#define os_atomic_load(p, order) __atomic_load_n(p, __ATOMIC_RELAXED)
struct componentname {const char *cn_nameptr; int cn_namelen;};
typedef const char *vnode_t;
#define user_addr_t const char *
enum uio_seg { UIO_USERSPACE, UIO_SYSSPACE };
#define UIO_SEG_IS_USER_SPACE(seg) ((seg) == UIO_USERSPACE)
static int copyinstr(user_addr_t s, char *out, size_t limit, size_t *used) {
    if (!s || strlen(s) >= limit) return 1;
    *used = strlen(s) + 1;
    memcpy(out, s, *used);
    return 0;
}
static const char *vnode_getname(vnode_t v) {return v;}
static void vnode_putname(const char *name) {assert(name);}
"""

MAIN = r"""
int main(void) {
    const char raw[] = {'X','.','M','o','V'};
    struct componentname cn = {raw, sizeof(raw)};
    current.p_name = "replayd";
    for (int mode = 0; mode < 2; ++mode) {
        evb10_trace_exits = mode;
        fydetab_photo_lifecycle(&current, -1, 0);
        fyde_photo_result(FY_OPEN, FY_MOVIE, 0);
        assert(!fyde_photo_miss("hidden.mp4", UIO_USERSPACE));
        assert(!fyde_photo_open("hidden.mov", O_CREAT));
        assert(!fyde_photo_component(&cn));
    }
    evb10_trace_exits = 2;
    current.p_name = "replayd.other";
    fydetab_photo_lifecycle(&current, -1, 0);
    fyde_photo_result(FY_LINK, FY_MOVIE, 0);
    assert(!fyde_photo_miss("private.mov", UIO_USERSPACE));
    current.p_name = "replayd";
    fydetab_photo_lifecycle(&current, -1, 0);
    assert(!fyde_photo_miss("private.mov", UIO_SYSSPACE));
    assert(!fyde_photo_miss(NULL, UIO_USERSPACE));
    assert(fyde_photo_miss("/private/Movies/file.mov", UIO_USERSPACE) == FY_MOVIE);
    char too_long[390];
    memset(too_long, 'x', sizeof(too_long));
    memcpy(too_long + sizeof(too_long) - 5, ".mov", 5);
    assert(!fyde_photo_miss(too_long, UIO_USERSPACE));
    const struct componentname invalid = { raw, -1 };
    assert(!fyde_photo_component(&invalid));
    assert(!fyde_photo_basename(NULL, 0));
    assert(!fyde_photo_basename("x.mov.jpg", 9));
    assert(!fyde_photo_basename("OtherPhotos.sqlite", 18));
    assert(!fyde_photo_basename(".mov", 4));
    assert(fyde_photo_basename("Photos.sqlite-shm", 17) == FY_DB);
    assert(fyde_photo_basename("PHOTOS.SQLITE-WAL", 17) == FY_DB);
    assert(fyde_photo_basename("Photos.sqlite", 13) == FY_DB);
    assert(fyde_photo_component(&cn) == FY_MOVIE);
    current.p_name = "mediaplaybackd";
    assert(fyde_photo_open("private.mp4", O_RDONLY) == FY_MOVIE);
    assert(!fyde_photo_open("private.mp4", O_EVTONLY));
    assert(!fyde_photo_open("private.mp4", O_EXEC));
    assert(!fyde_photo_open("Photos.sqlite", O_RDONLY));
    assert(!fyde_photo_open(NULL, O_CREAT));
    fyde_photo_result(FY_OPEN, fyde_photo_open("private.mp4", O_RDWR), 0);
    current.p_name = "assetsd";
    fyde_photo_result(FY_RENAME, fyde_photo_component(&cn), 13);
    current.p_name = "photolibraryd";
    fyde_photo_result(FY_LINK, FY_DB, 0);
    current.p_name = "MobileSlideShow";
    fyde_photo_result(FY_CLONE, fyde_photo_basename("x.M4V", 5), 0);
    current.p_name = "assetsd";
    fyde_photo_result(FY_UNLINK, FY_DB, 2);
    fyde_photo_result(FY_LINK, fyde_photo_miss("/redacted/target.MOV", UIO_USERSPACE), 13);
    fyde_photo_result(FY_CLONE, fyde_photo_miss("/redacted/source.mp4", UIO_USERSPACE), 2);
    fydetab_photo_lifecycle(&current, 6, 0);
    current.p_name = "MobileSlideShow";
    for (int i = 0; i < 12; ++i)
        fyde_photo_result(FY_READ_OPEN, fyde_photo_open("private.MOV", O_RDONLY), 0);
    current.p_name = "assetsd";
    for (int i = 0; i < 10000; ++i) fyde_photo_result(FY_OPEN, FY_DB, 0);
    fyde_photo_result(FY_OPEN, FY_DB, 28);
}
"""

SIGNAL_TEST = r"""
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <kern/kcdata.h>
#define OS_REASON_SIGNAL 2
#define OS_REASON_FLAG_FROM_USERSPACE 4
#define OS_REASON_BUFFER_MAX_SIZE 5120
#define OS_REASON_NULL NULL
typedef struct reason {
    unsigned osr_namespace, osr_code, osr_flags, osr_bufsize;
    void *osr_kcd_buf;
} *os_reason_t;
typedef struct proc {char p_name[33];} *proc_t;
static int proc_getpid(proc_t p) { (void)p; return 55; }
/* insert */
int main(void) {
    struct proc p = {"mediaplaybackd"};
    // 16-byte alignment, padded PID and process name, then spare capacity.
    uint64_t buf[20] = {KCDATA_BUFFER_BEGIN_OS_REASON, 0,
        KCDATA_TYPE_PID | (16ull << 32), 12, 1, 0,
        KCDATA_TYPE_PROCNAME | (48ull << 32), 15, 0, 0, 0, 0, 0, 0,
        KCDATA_TYPE_BUFFER_END, 0};
    struct reason r = {OS_REASON_SIGNAL, SIGKILL, 0, sizeof(buf), buf};
    char *name = (char *)&buf[8];
    strcpy(name, "launchd");
    fyde_playback_kill(&p, NULL);
    r.osr_flags = OS_REASON_FLAG_FROM_USERSPACE; fyde_playback_kill(&p, &r);
    r.osr_flags = 0; r.osr_namespace = 1; fyde_playback_kill(&p, &r);
    r.osr_namespace = OS_REASON_SIGNAL; r.osr_code = 7; fyde_playback_kill(&p, &r);
    r.osr_code = SIGKILL;
    for (unsigned n = 0; n < 128; ++n) {
        r.osr_bufsize = n; fyde_playback_kill(&p, &r);
    }
    r.osr_bufsize = sizeof(buf);
    buf[3] = 13; fyde_playback_kill(&p, &r); buf[3] = 12;
    buf[7] = 14; fyde_playback_kill(&p, &r); buf[7] = 15;
    fyde_playback_kill(&p, &r);
    strcpy(name, "launchd-private"); fyde_playback_kill(&p, &r);
    memset(name, 'a', 33); fyde_playback_kill(&p, &r);
    buf[4] = 0; strcpy(name, "kernel_task"); fyde_playback_kill(&p, &r);
}
"""

if __name__ == "__main__":
    unittest.main()
