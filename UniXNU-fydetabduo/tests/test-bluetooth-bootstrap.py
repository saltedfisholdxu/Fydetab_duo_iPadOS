"""Test bootstrap compiler routing and 21H461 replies without a device."""
from pathlib import Path
import platform
import runpy
import shlex
import subprocess
import tempfile
import unittest
from unittest.mock import patch


HAL = Path(__file__).resolve().parents[1] / "hal"
BUILDER = HAL.parent / "scripts/build-bluetooth-bootstrap.py"


class BootstrapCompiler(unittest.TestCase):
    args = [Path("tools dir/clang-20"), "-o", Path("test's output/BlueTool")]

    def test_linux_runs_cross_compiler_directly(self):
        command = runpy.run_path(str(BUILDER))["compiler_command"]
        with patch("sys.platform", "linux"):
            self.assertEqual(command(self.args), self.args)

    def test_darwin_quotes_paths_for_build_vm(self):
        command = runpy.run_path(str(BUILDER))["compiler_command"]
        with patch("sys.platform", "darwin"):
            *prefix, script = command(self.args)
        self.assertEqual(prefix, ["orb", "-m", "unixnu-build", "bash", "-lc"])
        self.assertEqual(shlex.split(script), list(map(str, self.args)))


@unittest.skipUnless(platform.system() == "Darwin", "requires Darwin libxpc")
class BluetoothBootstrap(unittest.TestCase):
    def test_script_replies(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "bootstrap-test"
            subprocess.run(["cc", "-std=gnu11", "-fblocks", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", HAL, "-x", "c", "-", "-o", exe],
                           input=HARNESS, text=True, check=True)
            subprocess.run([exe], timeout=10, check=True)


HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
#include <xpc/xpc.h>

static int status, readError, shortRead, badFirmware;
static unsigned bootReads, firmwareReads;

static int mock_sysctl(const char *name, void *buf, size_t *size, void *newp, size_t length) {
    assert(buf && size && !newp && length == 0);
    if (!strcmp(name, "kern.fydetab_bt_boot")) {
        ++bootReads;
        assert(*size == sizeof(status));
        if (readError) { errno = readError; return -1; }
        memcpy(buf, &status, sizeof(status));
        if (shortRead) --*size;
        return 0;
    }
    assert(!strcmp(name, "kern.fydetab_bt_firmware"));
    ++firmwareReads;
    const char version[] = "test-4362";
    assert(*size >= sizeof(version));
    memcpy(buf, version, sizeof(version));
    switch (badFirmware) {
        case 1: errno = ENOENT; return -1;
        case 2: *size = 0; break;
        case 3: ++*size; break;
        case 4: *size = sizeof(version) - 1; break;
        default: *size = sizeof(version);
    }
    return 0;
}

#define sysctlbyname mock_sysctl
#define main unused_listener_main
#include "FydetabBluetoothBootstrap.c"
#undef main

static void check(xpc_object_t message, int error, unsigned expectedReads) {
    xpc_object_t reply = xpc_dictionary_create(NULL, NULL, 0);
    bootReads = firmwareReads = 0;
    assert(fill_reply(message, reply) == error);
    assert(bootReads == expectedReads && firmwareReads == (unsigned)!error);
    assert(xpc_get_type(xpc_dictionary_get_value(reply, "result")) == XPC_TYPE_INT64);
    assert(xpc_dictionary_get_int64(reply, "result") == (error ? 1 : 0));
    assert(xpc_get_type(xpc_dictionary_get_value(reply, "manufacturer")) == XPC_TYPE_INT64);
    assert(xpc_dictionary_get_int64(reply, "manufacturer") == 0);
    const char *firmware = xpc_dictionary_get_string(reply, "firmware");
    assert(firmware && !strcmp(firmware, error || badFirmware ? "" : "test-4362"));
    const char *id = xpc_dictionary_get_string(message, "kMsgId");
    if (id && !strcmp(id, "RunCommand"))
        assert(xpc_dictionary_get_string(reply, "output") && error);
    else
        assert(xpc_dictionary_get_count(reply) == 3);
    xpc_release(reply);
}

int main(void) {
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
    check(message, ENOTSUP, 0);
    xpc_dictionary_set_int64(message, "kMsgId", 1);
    check(message, ENOTSUP, 0);
    xpc_dictionary_set_string(message, "kMsgId", "RunBuiltinScript");
    check(message, EINVAL, 0);
    xpc_dictionary_set_string(message, "kMsgArgs", "boot");
    check(message, EINVAL, 0);
    xpc_dictionary_set_value(message, "kMsgArgs", args);
    check(message, EINVAL, 0);
    xpc_dictionary_set_int64(args, "script", 1);
    check(message, EINVAL, 0);
    xpc_dictionary_set_string(args, "script", "boot-extra");
    check(message, EINVAL, 0);

    const char *scripts[] = {"boot", "init", "deepsleep"};
    for (unsigned i = 0; i < 3; ++i) {
        xpc_dictionary_set_string(args, "script", scripts[i]);
        status = -1; check(message, EINPROGRESS, 1);
        status = -2; check(message, EIO, 1);
        status = ETIMEDOUT; check(message, ETIMEDOUT, 1);
        status = 13; check(message, 13, 1);
        status = 0; check(message, 0, 1);
        readError = EPERM; check(message, EPERM, 1);
        readError = ENOENT; check(message, ENOENT, 1);
        readError = 0; shortRead = 1; check(message, EIO, 1);
        shortRead = 0;
        xpc_dictionary_set_string(args, "btaddress", "ignored");
        for (badFirmware = 1; badFirmware <= 4; ++badFirmware)
            check(message, 0, 1);
        badFirmware = 0; check(message, 0, 1);
    }
    xpc_dictionary_set_string(message, "kMsgId", "RunCommand");
    xpc_dictionary_set_string(args, "command", "unsupported");
    check(message, ENOTSUP, 0);
    xpc_dictionary_set_string(message, "kMsgId", "RunExternalScript");
    check(message, ENOTSUP, 0);
    xpc_release(args);
    xpc_release(message);
    return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
