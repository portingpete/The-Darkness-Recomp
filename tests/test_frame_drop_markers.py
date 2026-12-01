from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from analyze_frame_drops import LogData, analyze, marker_report


def frame(end, interval, *, world=True, target=60, presses=0):
    return dict(t_ms=end, interval_ms=interval, world=world, target_fps=target, markers=presses)


class FrameDropMarkers(unittest.TestCase):
    def test_sustained_drop_uses_each_frames_budget_and_keeps_menu_separate(self):
        rows = [frame(999, 200), frame(1000, 33), frame(1100, 33), frame(1200, 33, target=30),
                frame(3600, 450, world=False), frame(3999, 17), frame(4001, 90, presses=1)]
        report = "\n".join(marker_report(rows, [4000]))
        self.assertIn("World frames 2/4 slow frames, median 33.0 ms", report)
        self.assertIn("worst 33.0 ms", report)
        self.assertIn("Other frames 1/1 slow frames", report)
        self.assertNotIn("90.0 ms", report)
        self.assertNotIn("CSV frame end", report)

    def test_unlimited_uses_the_recorders_60_hz_reference(self):
        rows = [frame(i * 33.333, 33.333, target=0) for i in range(1, 61)]
        rows[-1]["markers"] = 1
        report = analyze({}, rows, LogData(), top=0)
        self.assertIn("Slow frames: 60 of 60", report)
        self.assertIn("World frames 60/60 slow frames", report)

        # Shifting the most common cap to 30 must not change the uncapped count.
        capped = [frame(-i * 33.333, 33.333, target=30) for i in range(61, 0, -1)]
        mixed_report = analyze({}, capped + rows, LogData(), top=0)
        self.assertIn("Slow frames: 60 of 121", mixed_report)

    def test_missing_log_records_use_the_marked_frame_only_once(self):
        rows = [frame(100, 16), frame(120, 20, presses=2), frame(140, 20, presses=1)]
        partial = "\n".join(marker_report(rows, [109]))
        self.assertIn("0.109 s (keypress)", partial)
        self.assertIn("0.120 s (1 press", partial)
        self.assertIn("0.140 s (1 press", partial)
        csv_only = "\n".join(marker_report(rows, []))
        self.assertIn("0.120 s (2 press", csv_only)
        self.assertEqual(csv_only.count("CSV frame end"), 2)

    def test_log_press_outside_recorded_frames_and_unmarked_capture(self):
        rows = [frame(6000, 16)]
        self.assertIn("    No frames recorded in this window.", marker_report(rows, [1000]))
        self.assertEqual(marker_report(rows, []), [])


if __name__ == "__main__":
    unittest.main()
