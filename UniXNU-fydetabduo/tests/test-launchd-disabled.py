#!/usr/bin/env python3
"""Host regression test for fydetab-disable-fairplayd.patch XML disabled.plist logic."""
import pathlib
import subprocess
import tempfile
import unittest

DEVICE = pathlib.Path(__file__).resolve().parents[1]
PATCH = DEVICE / "patches/xnu/fydetab-disable-fairplayd.patch"
SERIES = DEVICE / "patches/xnu/series"


class FydetabLaunchdDisabledTest(unittest.TestCase):
    def test_patch_registered_in_series(self):
        entries = [
            line.strip()
            for line in SERIES.read_text().splitlines()
            if line.strip() and not line.strip().startswith("#")
        ]
        self.assertIn("fydetab-disable-fairplayd.patch", entries)
        self.assertTrue(PATCH.is_file(), f"missing patch: {PATCH}")

    def test_plist_ensure_disabled_key_host_asan_ubsan(self):
        added = "\n".join(
            line[1:]
            for line in PATCH.read_text().splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        start = added.index("static const char *\nfydetab_mem_find_first(")
        end = added.index("/*\n * On non-Apple hardware,", start)
        fn_src = added[start:end]

        driver = (
            '#include <assert.h>\n'
            '#include <stdbool.h>\n'
            '#include <stdio.h>\n'
            '#include <stdlib.h>\n'
            '#include <string.h>\n\n'
            '#define EVB10_PL_HEAD "<?xml version=\\"1.0\\" encoding=\\"UTF-8\\"?>\\n" \\\n'
            '\t"<!DOCTYPE plist PUBLIC \\"-//Apple//DTD PLIST 1.0//EN\\" '
            '\\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\\">\\n" \\\n'
            '\t"<plist version=\\"1.0\\">\\n<dict>\\n"\n'
            '#define EVB10_PL_TAIL "</dict>\\n</plist>\\n"\n'
            '#define EVB10_PL_TRUE(k) "\\t<key>" k "</key>\\n\\t<true/>\\n"\n\n'
            + fn_src
            + r'''
static void check_plist(const char *path, const char *xml, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(xml, 1, len, f) == len);
    fclose(f);
#ifdef __APPLE__
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "plutil -lint '%s' >/dev/null", path);
    assert(system(cmd) == 0);
#endif
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *tmp_plist = argv[1];
    char out[4096];
    size_t out_len = 0, out2_len = 0;
    const char *mode = NULL;

    /* 1. Missing file -> created + idempotent on re-run */
    int rc = fydetab_plist_ensure_disabled_key(NULL, 0, out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "created") == 0);
    check_plist(tmp_plist, out, out_len);
    rc = fydetab_plist_ensure_disabled_key(out, out_len, out, sizeof(out), &out2_len, &mode);
    assert(rc == 0 && strcmp(mode, "already") == 0);

    /* 2. Empty file -> replaced-empty */
    rc = fydetab_plist_ensure_disabled_key("", 0, out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "replaced-empty") == 0);
    check_plist(tmp_plist, out, out_len);

    /* 3. Existing XML with another key -> spliced-dict, preserving existing keys */
    const char *other =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n<dict>\n\t<key>com.apple.other</key>\n\t<false/>\n</dict>\n</plist>\n";
    rc = fydetab_plist_ensure_disabled_key(other, strlen(other), out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "spliced-dict") == 0);
    assert(fydetab_mem_find_first(out, out_len, "<key>com.apple.other</key>") != NULL);
    assert(fydetab_mem_find_first(out, out_len, "<key>com.apple.fairplayd.A2</key>") != NULL);
    check_plist(tmp_plist, out, out_len);
    rc = fydetab_plist_ensure_disabled_key(out, out_len, out, sizeof(out), &out2_len, &mode);
    assert(rc == 0 && strcmp(mode, "already") == 0);

    /* 4. Self-closing <dict/> and <dict /> -> expanded-empty-dict */
    const char *ed1 = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">\n<dict/>\n</plist>\n";
    rc = fydetab_plist_ensure_disabled_key(ed1, strlen(ed1), out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "expanded-empty-dict") == 0);
    check_plist(tmp_plist, out, out_len);
    rc = fydetab_plist_ensure_disabled_key(out, out_len, out, sizeof(out), &out2_len, &mode);
    assert(rc == 0 && strcmp(mode, "already") == 0);

    const char *ed2 = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict /></plist>\n";
    rc = fydetab_plist_ensure_disabled_key(ed2, strlen(ed2), out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "expanded-empty-dict") == 0);
    check_plist(tmp_plist, out, out_len);

    /* 5. Existing key set to <false/> -> flipped-false */
    const char *fls = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                      "<plist version=\"1.0\"><dict><key>com.apple.fairplayd.A2</key>\n\t<false/></dict></plist>\n";
    rc = fydetab_plist_ensure_disabled_key(fls, strlen(fls), out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "flipped-false") == 0);
    check_plist(tmp_plist, out, out_len);
    rc = fydetab_plist_ensure_disabled_key(out, out_len, out, sizeof(out), &out2_len, &mode);
    assert(rc == 0 && strcmp(mode, "already") == 0);

    /* 6. Non-XML binary plist -> replaced-nonxml */
    const char bpl[] = "bplist00\x00\x01\x02\x03";
    rc = fydetab_plist_ensure_disabled_key(bpl, sizeof(bpl) - 1, out, sizeof(out), &out_len, &mode);
    assert(rc == 1 && strcmp(mode, "replaced-nonxml") == 0);
    check_plist(tmp_plist, out, out_len);

    /* 7. Small buffer guard -> -1 without write overflow */
    rc = fydetab_plist_ensure_disabled_key(NULL, 0, out, 16, &out_len, &mode);
    assert(rc == -1);

    puts("PASS: fydetab_plist_ensure_disabled_key");
    return 0;
}
'''
        )

        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "test_fp.c"
            exe = pathlib.Path(td) / "test_fp"
            tmp_plist = pathlib.Path(td) / "disabled.plist"
            src.write_text(driver)
            build = subprocess.run(
                [
                    "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", str(src), "-o", str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(build.returncode, 0, f"compile failed:\n{build.stderr}")
            run = subprocess.run([str(exe), str(tmp_plist)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"run failed:\n{run.stderr}")
            self.assertIn("PASS: fydetab_plist_ensure_disabled_key", run.stdout)


if __name__ == "__main__":
    unittest.main()
