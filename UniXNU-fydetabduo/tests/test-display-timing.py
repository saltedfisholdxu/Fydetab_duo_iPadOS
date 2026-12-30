"""Host checks for the two display clocks and packed Metal timeline."""
import runpy
import unittest
from pathlib import Path

timing = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/analyze-display-timing.py'))


class TimingTest(unittest.TestCase):
    def test_clock_and_shutdown(self):
        event = '[System Event] [7036978698] [INFO] System shutdown initiated by: SpringBoard[27]'
        self.assertIsNone(timing['shutdown_us'](event))
        self.assertEqual(timing['shutdown_us']('host_clk 24000000 (0)\n' + event), 293207445)

    def test_keep_only_whole_gaps_and_stop_after_loss(self):
        log = """opi5: display gaps t+265s S first=100000 from=1: 100 150
opi5: display gaps t+265s W first=110000 from=1: 666
opi5: display gaps t+265s S first=100000 from=3: 333
opi5: display gaps t+265s S first=100000 from=5: 11
opi5: display gaps t+270s S first=167000 from=1: 33 150"""
        self.assertEqual(timing['gaps'](log, 110000, 180000),
                         {'W': [66600], 'S': [15000, 33300, 3300]})

    def test_short_and_incomplete_timeline(self):
        log = """mali: user: tl sync 123000
mali: user: tl 1230 42 32 612 655 6.42.8040 6.14.25.-1.1;1231 0 -1 0 11 1.2.3 1.2.3.4.5;1232 0 4
mali: user: tl 1300 10 2 3 8 1.0.1 0.0.1.0.-1"""
        self.assertEqual(list(timing['timeline'](log, 123000, 130000)),
                         [(3200, 61200, 65500, 600, 1400)])
