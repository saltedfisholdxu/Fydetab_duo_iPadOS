"""Check the Photos logger against the ten-word NativeMetalObjects ABI."""
from pathlib import Path
import subprocess
import tempfile
import unittest


BUILDER = Path(__file__).resolve().parents[1] / "scripts/malimetal/build-plugin-and-esp.sh"


class PhotosMetalStats(unittest.TestCase):
    def test_generated_pipeline_report(self):
        script = BUILDER.read_text()
        self.assertIn("src = src.replace(old_mem, new_mem, 1)", script)
        body = script.split("new_mem = '''", 1)[1].split("'''", 1)[0]
        report = body[body.index("uint64_t work["):body.rindex("}")]
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "stats"
            subprocess.run([
                "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-x", "c++", "-", "-o", exe,
            ], input=HARNESS + report + "\n}", text=True, check=True)
            lines = subprocess.check_output([exe], text=True).splitlines()
        self.assertEqual(lines, [
            "capacity=10",
            "status: vkpipe n=8 failed=2 total=46ms max=17ms, msg info 3 warn 4, hit 31 miss 6",
        ])


HARNESS = r"""
#include <cstdint>
#include <cstdio>

template <size_t N>
bool native_bridge_metal_work_stats(uint64_t (&out)[N]) {
    // count, total/longest/waited us, failures, info, warnings, hits, misses, writes.
    constexpr uint64_t stats[10] = {8, 46700, 17900, 7000, 2, 3, 4, 31, 6, 5};
    printf("capacity=%zu\n", N);
    for (size_t i = 0; i < N && i < 10; ++i) out[i] = stats[i];
    return true;
}

#define mlog printf
int main() {
"""


if __name__ == "__main__":
    unittest.main()
