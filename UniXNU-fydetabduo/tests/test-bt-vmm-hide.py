"""Host unit test for fydetab-bt-vmm-hide.patch (per-process kern.hv_vmm_present filtering)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

DEVICE = Path(__file__).resolve().parents[1]
PATCH = DEVICE / "patches/xnu/fydetab-bt-vmm-hide.patch"
SERIES = DEVICE / "patches/xnu/series"


def extract_added_code(patch_text: str) -> str:
    added = []
    in_body = False
    for line in patch_text.splitlines():
        if line.startswith("@@ "):
            in_body = True
            continue
        if not in_body:
            continue
        if line.startswith("+") and not line.startswith("+++"):
            added.append(line[1:])
    # Keep helper functions and the sysctl_vmm_present filter body.
    return "\n".join(added)


class BtVmmHide(unittest.TestCase):
    def test_patch_listed_in_series(self):
        lines = [l.strip() for l in SERIES.read_text().splitlines() if l.strip() and not l.strip().startswith("#")]
        self.assertIn("fydetab-bt-vmm-hide.patch", lines)

    def test_filter_behavior_asan(self):
        text = PATCH.read_text()
        self.assertIn("fydetab_vmm_present_hidden_in_list", text)
        self.assertIn("fydetab_bt_resident_enabled", text)
        self.assertIn("fydetab-bt: vmm-present hidden for %s pid=%d hits=%u", text)

        # Extract the exact added helper functions and body from the patch.
        helpers = []
        body = []
        mode = None
        for line in text.splitlines():
            if line.startswith("+static bool"):
                mode = "helpers"
            elif line.startswith("+	if (vmm_present != 0"):
                mode = "body"
            if mode == "helpers":
                if line.startswith("+") and not line.startswith("+++"):
                    helpers.append(line[1:])
                elif not line.startswith("+"):
                    mode = None
            elif mode == "body":
                if line.startswith("+") and not line.startswith("+++"):
                    body.append(line[1:])
                elif not line.startswith("+"):
                    mode = None

        self.assertTrue(helpers and body, "Failed to extract patch C code")
        # Reset static caches per test case by wrapping in a function template per scenario.
        src = HARNESS.replace("/*HELPERS*/", "\n".join(helpers)).replace("/*BODY*/", "\n".join(body))
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "test_vmm_hide"
            subprocess.run(
                ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-x", "c", "-", "-o", str(exe)],
                input=src, text=True, check=True,
            )
            for case in ("bt2", "bt0", "bt1", "vmm_hide_list", "vmm_hide_zero"):
                subprocess.run([str(exe), case], check=True, timeout=10)


HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct mock_proc { const char *name; int pid; };
typedef struct mock_proc *proc_t;
struct sysctl_req { proc_t p; };

static const char *g_bt_arg = NULL;
static const char *g_hide_arg = NULL;
static unsigned g_logs = 0;

static const char *proc_best_name(proc_t p) { return p ? p->name : NULL; }
static int proc_pid(proc_t p) { return p ? p->pid : -1; }
static bool PE_parse_boot_arg_str(const char *key, char *buf, size_t size) {
    const char *val = NULL;
    if (strcmp(key, "fydetab-bt") == 0) val = g_bt_arg;
    else if (strcmp(key, "vmm-hide") == 0) val = g_hide_arg;
    if (!val) return false;
    snprintf(buf, size, "%s", val);
    return true;
}
static volatile uint32_t fydetab_vmm_hide_hits = 0;
static int mock_printf(const char *fmt, ...) { (void)fmt; ++g_logs; return 0; }
#define printf mock_printf

/*HELPERS*/

static int eval_vmm(int initial, const char *pname, int pid) {
    struct mock_proc proc = { .name = pname, .pid = pid };
    struct sysctl_req r = { .p = pname ? &proc : NULL };
    struct sysctl_req *req = &r;
    int vmm_present = !!initial;
/*BODY*/
    return vmm_present;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    if (strcmp(argv[1], "bt2") == 0) {
        g_bt_arg = "2";
        assert(eval_vmm(1, "bluetoothd", 81) == 0);
        assert(eval_vmm(1, "watchdogd", 31) == 1);
        assert(eval_vmm(1, "backboardd", 58) == 1);
        assert(eval_vmm(1, "audiomxd", 97) == 1);
        assert(eval_vmm(1, "bluetoothd2", 99) == 1);
        assert(eval_vmm(1, "bluetooth", 100) == 1);
        assert(eval_vmm(0, "bluetoothd", 81) == 0);
        assert(eval_vmm(1, NULL, 0) == 1);
        /* Verify log rate limiting caps at 4 lines even with 10 queries. */
        for (int i = 0; i < 10; ++i) assert(eval_vmm(1, "bluetoothd", 81) == 0);
        assert(fydetab_vmm_hide_hits == 11 && g_logs == 4);
    } else if (strcmp(argv[1], "bt0") == 0) {
        g_bt_arg = NULL;
        assert(eval_vmm(1, "bluetoothd", 81) == 1);
        assert(eval_vmm(1, "watchdogd", 31) == 1);
        assert(fydetab_vmm_hide_hits == 0 && g_logs == 0);
    } else if (strcmp(argv[1], "bt1") == 0) {
        g_bt_arg = "1";
        assert(eval_vmm(1, "bluetoothd", 81) == 1);
        assert(fydetab_vmm_hide_hits == 0);
    } else if (strcmp(argv[1], "vmm_hide_list") == 0) {
        g_bt_arg = NULL;
        g_hide_arg = "foo,bluetoothd,bar";
        assert(eval_vmm(1, "foo", 1) == 0);
        assert(eval_vmm(1, "bluetoothd", 2) == 0);
        assert(eval_vmm(1, "bar", 3) == 0);
        assert(eval_vmm(1, "watchdogd", 4) == 1);
        assert(eval_vmm(1, "fo", 5) == 1);
        assert(fydetab_vmm_hide_hits == 3);
    } else if (strcmp(argv[1], "vmm_hide_zero") == 0) {
        g_bt_arg = NULL;
        g_hide_arg = "none";
        assert(eval_vmm(1, "none", 1) == 1);
        assert(eval_vmm(1, "bluetoothd", 2) == 1);
        assert(fydetab_vmm_hide_hits == 0);
    } else {
        return 2;
    }
    return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
