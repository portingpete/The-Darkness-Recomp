"""Check measured renderer attribution in current and older frame timelines."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import analyze_frame_drops as analyzer


class FrameDropAnalyzer(unittest.TestCase):
    def row(self, **values):
        return dict({"frame": 2, "t_ms": 1000, "target_fps": 60, "world": 1, "interval_ms": 100,
                     "render_ms": 100, "display_cpu_ms": 99, "gpu_ms": -1,
                     "gpu_idle_before_ms": -1, "new_vs": 1, "vs_compiles": 1}, **values)

    def verdict(self, **values):
        return analyzer.classify(self.row(**values), 1000 / 60)

    def test_small_compile_does_not_explain_long_hitch(self):
        row = self.row(interval_ms=920, render_ms=920, display_cpu_ms=7,
                       vs_create_ms=2, vs_compile_ms=1)
        result = analyzer.analyze({}, [row], analyzer.LogData(), 1)
        self.assertIn("render: thread stalled", result)
        self.assertIn("1 compiled in 1.0 ms", result)
        self.assertNotIn("render: shader compile", result)

    def test_shader_creation_contains_compile_time(self):
        self.assertEqual(self.verdict(vs_create_ms=67, vs_compile_ms=53).cause, "render: shader compile")
        self.assertEqual(self.verdict(vs_create_ms=95, vs_compile_ms=44).cause, "render: shader creation")
        self.assertEqual(self.verdict(vs_create_ms=55, vs_compile_ms=0, vs_compiles=0).cause,
                         "render: shader creation")
        self.assertEqual(self.verdict(vs_create_ms=38, vs_compile_ms=37).cause, "render: submission CPU")

    def test_larger_cost_wins(self):
        result = self.verdict(vs_create_ms=45, vs_compile_ms=43, geometry_ms=51)
        self.assertEqual(result.cause, "render: resource uploads")
        result = self.verdict(vs_create_ms=56, vs_compile_ms=54, geometry_ms=44)
        self.assertEqual(result.cause, "render: shader compile")

    def test_only_demand_image_uploads_count_towards_render(self):
        split = dict(image_uploads=10, image_kib=8192, image_ms=97, tail_ms=65,
                     preload_ms=60, preload_uploads=6, preload_kib=7168)
        self.assertEqual(self.verdict(**split).cause, "render: submission CPU")
        result = self.verdict(**split, transient_ms=8)
        self.assertEqual(result.cause, "render: resource uploads")
        self.assertIn("images 4/1024 KiB 37.0 ms", result.detail)
        self.assertIn("45.0 of 100.0", result.detail)

    def test_tail_uses_measured_preloads(self):
        tail = dict(tail_ms=70, render_ms=25, image_uploads=5, image_ms=53)
        self.assertEqual(self.verdict(**tail).cause, "host: post-present work")
        self.assertEqual(self.verdict(**tail, preload_ms=0.5, preload_uploads=1).cause,
                         "host: post-present work")
        self.assertEqual(self.verdict(**tail, preload_ms=0, report=1).cause, "host: 5 s report")
        result = self.verdict(**tail, preload_ms=46, preload_uploads=3, report=1)
        self.assertEqual(result.cause, "host: texture preload")
        self.assertIn("3 preloads took 46.0 of 70.0 ms", result.detail)

    def test_legacy_images_use_lower_bound(self):
        self.assertEqual(self.verdict(image_ms=70, tail_ms=50).cause, "render: submission CPU")
        result = self.verdict(image_ms=70, tail_ms=10)
        self.assertEqual(result.cause, "render: resource uploads")
        self.assertIn(">=60.0 ms", result.detail)

    def test_missing_clocks_do_not_imply_zero_work_or_a_gpu_bottleneck(self):
        row = self.row(engine_wall_ms=60)
        for key in ("gpu_ms", "gpu_idle_before_ms", "display_cpu_ms"):
            del row[key]
        report = analyzer.analyze({}, [row], analyzer.LogData(), 1)
        self.assertIn("render: cause unknown", report)
        self.assertIn("gpu unavailable", report)
        self.assertNotIn("GPU span per frame", report)
        self.assertNotIn("CPU 0.00 ms", report)
        self.assertNotIn("thread stalled", report)
        row["gpu_ms"] = 80
        self.assertNotIn("gpu-bound", analyzer.analyze({}, [row], analyzer.LogData(), 1))
        row["gpu_idle_before_ms"] = 0
        self.assertEqual(analyzer.classify(row, 1000 / 60).cause, "gpu-bound")

    def test_absent_gpu_duration_during_present(self):
        verdict = self.verdict(render_ms=1, present_ms=99, gpu_ms=-1)
        self.assertIn("GPU timing unavailable", verdict.detail)
        self.assertNotIn("-1.0 ms", verdict.detail)

    def test_menu_only_capture_does_not_claim_gameplay(self):
        row = self.row(world=0, interval_ms=16, render_ms=5)
        report = analyzer.analyze({}, [row], analyzer.LogData(), 1)
        self.assertIn("all frames, no gameplay marked", report)
        self.assertNotIn("No gameplay frame exceeded", report)

    def test_count_demand_and_preload_once_per_gameplay_interval(self):
        rows = [self.row(frame=1, world=0, image_uploads=97, preload_uploads=90),
                self.row(frame=2, image_uploads=10, preload_uploads=7),
                self.row(frame=3, image_uploads=0, preload_uploads=0),
                self.row(frame=4, image_uploads=5, preload_uploads=2)]
        report = analyzer.analyze({}, rows, analyzer.LogData(), 1)
        self.assertIn("Image uploads in 2 of 3 frames, 15 total (6 on demand, 9 preloaded).", report)
        for legacy in (None, 20):
            if legacy is None:
                del rows[1]["preload_uploads"]
            else:
                rows[1]["preload_uploads"] = legacy
            report = analyzer.analyze({}, rows, analyzer.LogData(), 1)
            self.assertIn("15 total (preload split unavailable)", report)
            self.assertNotIn("6 on demand", report)

    def test_legacy_csv_and_new_columns(self):
        header = "frame,t_ms,world,target_fps,interval_ms,render_ms,display_cpu_ms,new_vs,vs_compiles,stall_serial"
        body = "5,1000,1,60,95,91,81,2,1,9007199254740993"
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "frames.csv"
            for new in (False, True):
                suffix = ",preload_uploads,preload_kib,preload_ms,vs_create_ms,vs_compile_ms" if new else ""
                data = ",2,1.5,0.5,73.5,51.0" if new else ""
                path.write_text(f"{header}{suffix}\n{body}{data}\n6,1,60", encoding="utf-8")
                meta, rows = analyzer.read_timeline(path)
                self.assertEqual(len(rows), 1)
                self.assertEqual(rows[0]["stall_serial"], 9007199254740993)
                report = analyzer.analyze(meta, rows, analyzer.LogData(), 1)
                if new:
                    self.assertIsInstance(rows[0]["preload_uploads"], int)
                    self.assertIn("render: shader compile", report)
                else:
                    self.assertIn("duration unavailable", report)
                    self.assertNotIn("render: shader compile", report)


class SteadyPresentation(unittest.TestCase):
    @staticmethod
    def sequence(length=7, fps=60):
        period = 1000 / fps
        return [dict(frame=i + 1, engine_frame=i + 20, t_ms=200 + i * period,
                     interval_ms=period, engine_wall_ms=period, target_fps=fps,
                     engine_boundary_ms=200 + (i - 1) * period, engine_latency_ms=period,
                     world=1, vsync=0, present_not_ok=0, engine_parts=4) for i in range(length)]

    @staticmethod
    def advance(rows, gap):
        # Publish one frame early. Its successor is back on schedule.
        rows[5]["engine_latency_ms"] += gap
        rows[5]["engine_boundary_ms"] -= gap
        rows[5]["engine_wall_ms"] -= gap
        rows[5]["engine_parts"] = 1
        rows[6]["engine_wall_ms"] += gap

    def test_steady_display_can_hide_early_and_late_engine_frames(self):
        rows = self.sequence()
        self.advance(rows, 15)
        text = analyzer.analyze({}, rows, analyzer.LogData(), 2)
        self.assertIn("No gameplay frame exceeded", text)
        self.assertIn("The engine ran ahead in 1 and fell behind in 1.", text)
        self.assertIn("1.67 ms between engine frames", text)
        self.assertIn("+15.00 ms (4 to 1 batches)", text)
        self.assertIn("-15.00 ms (1 to 4 batches)", text)
        self.assertIn("compare Buffered and Paced", text)

    def test_examples_respect_top(self):
        rows = self.sequence()
        self.advance(rows, 12)
        for n in (0, 1, 2):
            text = analyzer.analyze({}, rows, analyzer.LogData(), n)
            self.assertEqual(text.count("Delay to Present changed"), n)
            self.assertIn("Of 2 intervals", text)

    def test_filter_uses_the_selected_cap(self):
        for fps, expected in ((30, False), (60, False), (90, True), (120, True)):
            rows = self.sequence(fps=fps)
            self.advance(rows, 7)
            for r in rows:
                r["vsync"] = 1
            text = analyzer.analyze({}, rows, analyzer.LogData(), 2)
            self.assertIn("Of 2 intervals near the frame cap", text)
            self.assertEqual("compare Buffered and Paced" in text, expected)

    def test_no_inference_across_discontinuities(self):
        for key, changed in (("world", 0), ("present_not_ok", 1), ("engine_parts", 0),
                             ("engine_frame", 3), ("target_fps", 0), ("target_fps", 90),
                             ("vsync", 1), ("frame", 100), ("interval_ms", 22),
                             ("engine_latency_ms", -1), ("engine_wall_ms", -1),
                             ("engine_wall_ms", 31), ("engine_boundary_ms", float("nan")),
                             ("engine_latency_ms", float("inf")), ("engine_boundary_ms", 31)):
            with self.subTest(key=key, changed=changed):
                rows = self.sequence()
                self.advance(rows, 10)
                rows[3][key] = changed
                self.assertNotIn("ENGINE TIMING", analyzer.analyze({}, rows, analyzer.LogData(), 5))

    def test_unavailable_measurements_and_unlimited_cap(self):
        for key in ("engine_wall_ms", "engine_boundary_ms", "engine_latency_ms", "engine_parts",
                    "target_fps", "vsync", "present_not_ok", "engine_frame"):
            rows = self.sequence()
            for row in rows:
                del row[key]
            self.assertNotIn("ENGINE TIMING", analyzer.analyze({}, rows, analyzer.LogData(), 5))
        rows = self.sequence()
        for row in rows:
            row["target_fps"] = 0
        self.assertNotIn("ENGINE TIMING", analyzer.analyze({}, rows, analyzer.LogData(), 5))

    def test_first_eligible_window_and_exact_half(self):
        rows = self.sequence(fps=50)
        self.advance(rows, 10)
        text = analyzer.analyze({}, rows[:6], analyzer.LogData(), 1)
        self.assertIn("Of 1 interval near the frame cap, 0 showed", text)
        rows = self.sequence(fps=50)
        self.advance(rows, 10.1)
        rows[4]["engine_parts"] = 1
        text = analyzer.analyze({}, rows[:6], analyzer.LogData(), 1)
        self.assertIn("Of 1 interval near the frame cap, 1 showed", text)
        self.assertIn("both frames used 1 batch", text)
        self.assertNotIn("ENGINE TIMING", analyzer.analyze({}, rows[:5], analyzer.LogData(), 1))

    def test_final_batches_ready_at_uneven_intervals_can_publish_evenly(self):
        rows = self.sequence(fps=50)
        for r in rows:
            r["engine_ready_ms"] = r["engine_boundary_ms"] - 1
        rows[5]["engine_ready_ms"] -= 12
        text = analyzer.analyze({"frame_queue": "paced"}, rows, analyzer.LogData(), 1)
        self.assertIn("Frame queue set to Paced", text)
        self.assertIn("The engine ran ahead in 0 and fell behind in 0.", text)
        self.assertIn("Before final publication, 2 of 2", text)
        self.assertIn("Frame 6 had 8.00 ms between final batches", text)
        self.assertIn("took 13.00 ms to publish", text)
        self.assertNotIn("Frame 7 had", text)
        self.assertIn("compare Buffered and Paced", text)

    def test_ready_intervals_use_their_own_clock_and_ignore_missing_values(self):
        rows = self.sequence(fps=50)
        for r in rows:
            r["engine_ready_ms"] = r["engine_boundary_ms"] - 1
        rows[5]["engine_ready_ms"] -= 10
        text = analyzer.analyze({"frame_queue": "buffered"}, rows, analyzer.LogData(), 3)
        self.assertIn("Frame queue set to Buffered", text)
        self.assertIn("Before final publication, 0 of 2", text)
        self.assertNotIn("compare Buffered and Paced", text)
        for value in (-1, float("nan"), float("inf"), rows[4]["engine_boundary_ms"] - 1,
                      rows[5]["engine_boundary_ms"] + 1):
            with self.subTest(value=value):
                rows[5]["engine_ready_ms"] = value
                lines = analyzer.cadence_report(rows, 3)
                self.assertNotIn("Before final publication", " ".join(lines))
        del rows[5]["engine_ready_ms"]
        text = analyzer.analyze({}, rows, analyzer.LogData(), 3)
        self.assertNotIn("Before final publication", text)
        self.assertNotIn("Frame queue set to", text)

    def test_steady_publication_despite_changing_parts(self):
        rows = self.sequence()
        rows[5]["engine_parts"] = 1
        text = analyzer.analyze({}, rows, analyzer.LogData(), 2)
        self.assertIn("The engine ran ahead in 0 and fell behind in 0.", text)
        self.assertNotIn("compare Buffered and Paced", text)


class HitchLog(unittest.TestCase):
    gap = ("[FrameOutlier] elapsedMs=181280 serial=10624 intervalMs=920.484 pumpSum=0.1 takeSum=0.1 "
           "renderSum=919.369 postSum=0 pacerSum=0 presentSum=0.091 tailSum=0.8\n")
    work = ("[FrameRenderWork] serial=10624 imageMs=4 preloadMs=1 geometryMs=2 transientMs=3 "
            "surfaceMs=5 decodeMs=6 vsCreateMs=907 vsCompileMs=889\n")

    def report(self, log, top=10):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "runtime.log"
            path.write_text(log, encoding="utf-8")
            return analyzer.hitch_report(path, top)

    def test_join_and_bound(self):
        earlier = self.gap.replace("920.484", "940.0").replace("10624", "42")
        report = self.report(earlier + self.gap + "interleaved line\n" + self.work)
        self.assertIn("2 logged frame outliers", report)
        self.assertIn("frame 10624 at 181.280 s, 920.484 ms, largest stage render 919.369 ms", report)
        self.assertEqual(report.count("Render work unavailable"), 1)
        self.assertIn("Demand images 3.000, post-Present preloads 1.000", report)
        self.assertIn("creation 907.000 including compilation 889.000", report)
        self.assertNotIn("frame 10624", self.report(self.gap + self.work + earlier, top=1))

    def test_no_join_across_sessions_or_bad_serial(self):
        for suffix in (self.work.replace("10624", "80"), self.work.split("vsCompileMs")[0],
                       "[FrameHitchTrace] enabled=1\n" + self.work):
            report = self.report(self.gap + suffix)
            self.assertIn("Render work unavailable", report)
            self.assertNotIn("Vertex shader", report)
        self.assertEqual(self.report(self.work + "[FrameOutlier] serial=6"), "")


if __name__ == "__main__":
    unittest.main()
