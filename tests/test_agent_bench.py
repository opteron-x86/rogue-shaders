"""Check scene changes and weather contact sheets without launching Skyrim or moving a live character."""

import argparse
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, call, patch

from tools import rogue_agent_bench as bench


def room(frame, name="WhiterunDragonsreach", loading=False):
    return {
        "location": {"cell": {"editorId": name}},
        "frame_count": frame,
        "loading": loading,
    }


@patch.object(bench.time, "sleep", lambda _: None)
class CaptureSceneTests(unittest.TestCase):
    def setUp(self):
        self.client = Mock(spec=bench.RogueClient)

    def test_request_once_then_apply_pose_after_arrival(self):
        cell = "whiterundragonsreach"
        travel = {"applied": True, "cellCommand": cell}
        pose = {"position": [-384, 1595, -78], "angleDeg": [10, 0, 180]}
        polls = [
            room(101, "WhiterunTempleofKynareth"), {"location": {"cell": None}},
            room(104), room(105, loading=True), room(106), room(106), room(109),
        ]
        self.client.call_tool.side_effect = [travel, *polls, {"teleport": pose, "scene": room(111)}]
        args = argparse.Namespace(cell=cell, hour=0, timescale=0, pos=pose["position"],
                                  angle_deg=pose["angleDeg"], fov=90, weather="SkyrimClear")
        result = bench._apply_optional_scene_args(self.client, args)
        self.assertEqual(self.client.call_tool.call_args_list, [
            call("rogue.scene", {"action": "teleport", "cell": cell}),
            *[call("rogue.scene", {"action": "get"}) for _ in polls],
            call("rogue.scene", {"action": "set", "gameHour": 0, "timeScale": 0,
                                 "weather": "SkyrimClear", "override": True, "fov": 90, **pose}),
        ])
        self.assertEqual(result["teleport"], {**travel, **pose})
        self.assertEqual(result["scene"], room(111))

    def test_cell_only_reports_final_frame_without_empty_set(self):
        self.client.call_tool.side_effect = [{"applied": True}, room(2), room(3)]
        args = argparse.Namespace(cell="WhiterunDragonsreach")
        self.assertEqual(bench._apply_optional_scene_args(self.client, args)["scene"], room(3))
        self.assertEqual(self.client.call_tool.call_count, 3)

    def test_no_travel_for_local_capture(self):
        self.assertIsNone(bench._apply_optional_scene_args(self.client, argparse.Namespace()))
        self.client.call_tool.assert_not_called()
        self.client.call_tool.return_value = {"scene": room(1)}
        bench._apply_optional_scene_args(self.client, argparse.Namespace(pos=(1, 2, 3)))
        self.client.call_tool.assert_called_once_with("rogue.scene", {"action": "set", "position": [1, 2, 3]})

    def test_no_camera_update_after_failed_travel(self):
        self.client.call_tool.return_value = {"error": "Could not center on cell"}
        with self.assertRaisesRegex(bench.RogueClientError, "MissingRoom"):
            bench._apply_capture_scene(self.client, {"cell": "MissingRoom", "fov": 90})
        self.assertEqual(self.client.call_tool.call_count, 1)

    def test_timeout_does_not_repeat_travel(self):
        self.client.call_tool.side_effect = [{"applied": True}, room(4), room(4)]
        with patch.object(bench.time, "monotonic", side_effect=[0, 0.1, 0.5, 1.1]):
            with self.assertRaisesRegex(bench.RogueClientError, "Timed out"):
                bench._load_capture_cell(self.client, "WhiterunDragonsreach", timeout=1.0)
        self.assertEqual(self.client.call_tool.call_count, 3)

    def test_abort_on_scene_error(self):
        self.client.call_tool.side_effect = [{"applied": True}, {"error": "not available"}]
        with self.assertRaisesRegex(bench.RogueClientError, "not available"):
            bench._apply_capture_scene(self.client, {"cell": "WhiterunDragonsreach", "gameHour": 6})
        self.client.call_tool.return_value = {"camera": {"error": "invalid fov"}}
        self.client.call_tool.side_effect = None
        with self.assertRaisesRegex(bench.RogueClientError, "invalid fov"):
            bench._apply_capture_scene(self.client, {"fov": 777})


@patch.object(bench, "collect_profiler_snapshot", return_value={})
@patch("sys.stdout", new_callable=io.StringIO)
class BufferDirectoryTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.out = self.root / "reports" / "trial..1"
        self.client = Mock(spec=bench.RogueClient)
        self.client.base_url = "http://localhost"
        self.client.call_tool.return_value = {}

    def requests(self):
        return [c.args[1] for c in self.client.call_tool.call_args_list if c.args[0] == "rogue.buffers"]

    def test_capture_uses_safe_folder_and_returned_manifest_location(self, *_):
        args = bench.build_parser().parse_args(["capture", "--output-dir", r"C:\tmp\test run", "--prefix", "../frame"])
        self.client.call_tool.side_effect = [{"outputDir": str(self.root)}, {}]
        self.assertEqual(bench.cmd_capture(self.client, args), 0)
        request, = self.requests()
        self.assertEqual(request["outputDir"], "test_run")
        self.assertEqual(request["prefix"], "frame")
        self.assertTrue((self.root / "frame_manifest.json").is_file())

    def test_ab_reads_returned_png_paths_and_writes_local_report(self, *_):
        args = bench.build_parser().parse_args(["ab-diff", "--feature", "SkySync", "--output-dir", str(self.out)])
        png = self.root / "capture.png"
        bench.save_png_rgb(png, 16, 16, bytes(16 * 16 * 3))
        capture = {"outputDir": str(self.root), "buffers": {"hdr": {"png": str(png)}}}
        self.client.call_tool.side_effect = [{}, [], capture, capture]
        self.assertEqual(bench.cmd_ab_diff(self.client, args), 0)
        self.assertEqual([req["outputDir"] for req in self.requests()], ["trial_1", "trial_1"])
        report = json.loads((self.out / "ab_report.json").read_text())
        self.assertEqual(report["outputDir"], str(self.out))
        self.assertTrue(report["buffers"]["hdr"]["identical"])
        self.assertTrue((self.out / "diff_hdr.png").is_file())

    def test_benchmark_keeps_scene_names_in_local_reports(self, *_):
        scenes = self.root / "scenes.json"
        names = ["noon_clear", r"..\..\rain/storm", "C:/sun", "..", "CON", "Rain Storm"]
        scenes.write_text(json.dumps([{"name": name} for name in names]))
        args = bench.build_parser().parse_args(["benchmark", "--scenes", str(scenes), "--output-dir", str(self.out)])
        self.assertEqual(bench.cmd_benchmark(self.client, args), 0)
        self.assertEqual([req["outputDir"] for req in self.requests()],
                         ["trial_1/noon_clear", "trial_1/rain_storm", "trial_1/C_sun", "trial_1/capture",
                          "trial_1/_CON", "trial_1/Rain_Storm_2"])
        report = json.loads((self.out / "benchmark_summary.json").read_text())
        self.assertEqual(report["outputDir"], str(self.out))
        self.assertEqual([scene["name"] for scene in report["scenes"]], names)


class WeatherMatrixTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.out = Path(temp.name)
        self.argv = ["weather-matrix", "--dry-run", "--out", temp.name, "--settle-seconds", "0"]

    def test_clock_requires_three_advancing_matches_across_midnight(self):
        client = Mock()
        readings = [(1, 0.01), (2, 1), (3, 0.01), (3, 0.01), (5, 0.02), (6, 0.01)]
        client.call_tool.side_effect = [
            {"time": {"gameHour": 23.98}, "weather": {"currentGameHour": sky}, "frame_count": frame}
            for frame, sky in readings
        ]
        with patch.object(bench.time, "sleep"):
            sample = bench._matrix_clock(client)
        self.assertIs(sample["clock_synced"], True)
        self.assertEqual(sample["frame_count"], 6)
        self.assertEqual(client.call_tool.call_args_list, [call("rogue.scene", {"action": "get"})] * len(readings))

    def test_unavailable_clock_keeps_partial_diagnostics(self):
        client = Mock()
        client.call_tool.return_value = {"time": {"gameHour": 7.5}, "weather": None, "frame_count": 12}
        sample = bench._matrix_clock(client)
        self.assertIs(sample["clock_synced"], False)
        self.assertIsNone(sample["sky_hour"])
        self.assertEqual(sample["game_hour"], 7.5)
        client.call_tool.assert_called_once_with("rogue.scene", {"action": "get"})

    def test_clock_ignores_malformed_sections(self):
        client = Mock()
        client.call_tool.return_value = {"time": "bad", "weather": [1], "meter": 123}
        sample = bench._matrix_clock(client)
        self.assertIs(sample["clock_synced"], False)
        self.assertIsNone(sample["meter_luminance"])

    def test_clock_normalizes_nonfinite_diagnostics(self):
        client = Mock()
        client.call_tool.return_value = {
            "time": {"gameHour": float("nan"), "timeScale": float("inf")},
            "weather": {"currentGameHour": float("inf"), "transitionPct": float("-inf")},
            "meter": {"luminance": float("nan")}, "frame_count": 1,
        }
        sample = bench._matrix_clock(client)
        self.assertIs(sample["clock_synced"], False)
        for key in ("game_hour", "time_scale", "sky_hour", "transition_pct", "meter_luminance"):
            self.assertIsNone(sample[key])
        json.dumps(sample, allow_nan=False)

    def test_clock_clamps_and_restores_request_timeout(self):
        wrapped = bench.RogueClientError("timeout")
        wrapped.__cause__ = bench.urllib.error.URLError(TimeoutError())
        for error in (TimeoutError(), wrapped):
            client = Mock(timeout=12)

            def read_scene(*args):
                if client.call_tool.call_count == 1:
                    self.assertEqual(client.timeout, 8)
                    return {"time": {"gameHour": 8}, "weather": {"currentGameHour": 7}, "frame_count": 4}
                self.assertAlmostEqual(client.timeout, 0.01)
                raise error

            client.call_tool.side_effect = read_scene
            with patch.object(bench.time, "sleep") as sleep, patch.object(
                bench.time, "monotonic", side_effect=[0, 0, 7.97, 7.99]
            ):
                sample = bench._matrix_clock(client)
            sleep.assert_called_once()
            self.assertAlmostEqual(sleep.call_args.args[0], 0.03)
            self.assertEqual(client.timeout, 12)
            self.assertIs(sample["clock_synced"], False)
            self.assertEqual(sample["frame_count"], 4)

    def test_clock_timeout_keeps_last_sample_and_captures(self):
        client = Mock()
        scene = {"time": {"gameHour": 12, "timeScale": 0}, "weather": {"currentGameHour": 9, "transitionPct": 0.8}}
        client.call_tool.side_effect = [{"scene": {}}, dict(scene, frame_count=4),
                                        dict(scene, frame_count=5, meter={"luminance": 0.12})]
        args = bench.build_parser().parse_args(self.argv + ["--hours", "12", "--no-restore"])
        args.dry_run = False
        matrix = {"families": {"Clear": "SkyrimClear"}, "cells": []}
        with patch.object(bench.time, "sleep"), patch.object(bench.time, "monotonic", side_effect=[0, 0, 0, 1, 2, 8, 9]), \
                patch.object(bench, "_capture_matrix_png") as capture:
            bench._capture_matrix(client, args, self.out, matrix)
        capture.assert_called_once()
        cell, = json.loads((self.out / "matrix.json").read_text())["cells"]
        self.assertIs(cell["clock_synced"], False)
        self.assertEqual((cell["game_hour"], cell["time_scale"], cell["sky_hour"], cell["transition_pct"],
                          cell["meter_luminance"], cell["frame_count"]), (12, 0, 9, 0.8, 0.12, 5))

    def test_hours(self):
        defaults = bench.build_parser().parse_args(self.argv).hours
        self.assertEqual((defaults["Dawn"], defaults["Sunrise"]), (7.5, 8.0))
        args = bench.build_parser().parse_args(self.argv + ["--hours", "Dawn=5.5,12.0, Midnight=0"])
        self.assertEqual(args.hours, {"Dawn": 5.5, "12": 12, "Midnight": 0})
        for value in ("", "12,", "=1", "Day=", "Day=noon", "-1", "24", "nan", "inf", "Day=1,day=2"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                bench._parse_hours(value)

    def test_builtin_weather_samples_and_filter(self):
        families = bench._load_weather_families(None, None)
        self.assertEqual(len(families), 11)
        self.assertEqual(bench._load_weather_families(None, "Clear, Rain,Ash storm"), {
            "Clear": "0x10A230~Skyrim.esm", "Rain": "0x10A231~Skyrim.esm", "Ash storm": "0x32336~Dragonborn.esm",
        })
        self.assertEqual(bench._weather_spec(families["Ash storm"]), "0x04032336")
        with self.assertRaisesRegex(ValueError, "Unknown family"):
            bench._load_weather_families(None, "Imaginary")

    def test_dry_run_profile_and_restore(self):
        original = bench.RogueClient.call_tool
        with patch.object(bench.RogueClient, "call_tool", autospec=True, side_effect=original) as tools:
            self.assertEqual(bench.main(self.argv + [
                "--families", "Clear,Rain", "--hours", "Day=12,Night=1", "--profile-frames", "2",
                "--label", "film", "--tile-width", "160",
            ]), 0)
        self.assertEqual([c.args[1:] for c in tools.call_args_list[-2:]], [
            ("rogue.scene", {"action": "set", "release": True}),
            ("rogue.scene", {"action": "set", "gameHour": 9.5, "weather": "0x0000081A", "override": False}),
        ])
        matrix = json.loads((self.out / "matrix.json").read_text())
        self.assertEqual(matrix["label"], "film")
        self.assertTrue(matrix["timestamp"])
        gallery = (self.out / "index.html").read_text()
        self.assertEqual(gallery.count("7.50 ms GPU"), 4)
        self.assertEqual([cell["image"] for cell in matrix["cells"]], [
            "frames/clear__day.png", "frames/clear__night.png", "frames/rain__day.png", "frames/rain__night.png",
        ])
        for cell in matrix["cells"]:
            self.assertNotIn("error", cell)
            self.assertIs(cell["clock_synced"], True)
            self.assertEqual(cell["game_hour"], cell["hour"])
            self.assertEqual(cell["sky_hour"], cell["hour"])
            self.assertEqual(cell["framesSampled"], 2)
            self.assertEqual((cell["gpu_ms"], cell["cpu_ms"], cell["fps"]), (7.5, 3, 100))
            self.assertGreaterEqual(cell["elapsed_s"], 0)
            self.assertIn(f'href="{cell["image"]}"', gallery)
            self.assertEqual(bench._read_png_stdlib(self.out / cell["image"]).width, 16)
        sheet = self.out / "contact_sheet.png"
        try:
            from PIL import Image
        except ImportError:
            self.assertFalse(sheet.exists())
        else:
            with Image.open(sheet) as image:
                self.assertGreater(image.width, 320)
                image.verify()

    def test_one_bad_capture_without_restore_or_pillow(self):
        original = bench.RogueClient.call_tool
        requests = []

        stale = self.out / "frames/clear__6.png"
        stale.parent.mkdir()
        stale.touch()
        (self.out / "contact_sheet.png").touch()

        def fail_first(client, name, arguments):
            requests.append((name, arguments))
            if name == "communityshaders.capture" and requests.count((name, arguments)) == 1:
                return {"error": "busy <retry>"}
            return original(client, name, arguments)

        with patch.object(bench.RogueClient, "call_tool", fail_first), patch.dict(sys.modules, {"PIL": None}):
            self.assertEqual(bench.main(self.argv + ["--families", "Clear", "--hours", "6,12", "--no-restore"]), 0)
        self.assertEqual([args["action"] for name, args in requests if name == "rogue.scene"],
                         ["set", "get", "get", "get"] * 2)
        first, second = json.loads((self.out / "matrix.json").read_text())["cells"]
        self.assertIn("busy", first["error"])
        self.assertNotIn("image", first)
        self.assertFalse(stale.exists())
        self.assertNotIn("error", second)
        self.assertTrue((self.out / second["image"]).is_file())
        self.assertFalse((self.out / "contact_sheet.png").exists())
        gallery = (self.out / "index.html").read_text()
        self.assertIn("busy &lt;retry&gt;", gallery)
        self.assertIn(second["image"], gallery)

    def test_custom_manifest_html_escaping(self):
        manifest = self.out / "Families.json"
        forms = {"0x81A~Skyrim.esm": None, "0x10A230~Skyrim.esm": None}
        manifest.write_text(json.dumps({"families": {"<Clear> & rain": {"forms": forms}}}))
        self.assertEqual(bench.main(self.argv + [
            "--manifest", str(manifest), "--hours", "<Day>=12", "--label", 'Sun & "sky" <script>',
        ]), 0)
        self.assertEqual(json.loads((self.out / "matrix.json").read_text())["cells"][0]["weather"], "0x0000081A")
        gallery = (self.out / "index.html").read_text()
        self.assertIn("Sun &amp; &quot;sky&quot; &lt;script&gt;", gallery)
        self.assertIn("&lt;Clear&gt; &amp; rain", gallery)
        self.assertIn("&lt;Day&gt;", gallery)
        self.assertNotIn("<script>", gallery)

    def test_unknown_load_index_does_not_block_other_families(self):
        manifest = self.out / "Families.json"
        manifest.write_text(json.dumps({"families": {
            "Custom": {"forms": {"0x123~Custom.esp": None}},
            "Clear": {"forms": {"0x123~Custom.esp": None, "SkyrimClear": None, "Other": None}},
        }}))
        self.assertEqual(bench.main(self.argv + ["--manifest", str(manifest), "--hours", "12"]), 0)
        first, second = json.loads((self.out / "matrix.json").read_text())["cells"]
        self.assertIn("Custom.esp", first["error"])
        self.assertEqual(second["weather"], "SkyrimClear")
        self.assertTrue((self.out / second["image"]).is_file())

    def test_existing_override_and_midnight_restored_after_failure(self):
        client = Mock(spec=bench.RogueClient)
        client.call_tool.side_effect = [
            {"time": {"gameHour": 0}, "weather": {
                "current": {"formId": "0x0000081A"}, "override": {"formId": "0x000C8220"},
            }},
            {"weather": {"error": "weather unavailable"}},
            {"scene": {}},
        ]
        args = bench.build_parser().parse_args(self.argv + ["--hours", "12"])
        matrix = {"families": {"Clear": "SkyrimClear"}, "cells": []}
        bench._capture_matrix(client, args, self.out, matrix)
        self.assertIn("weather unavailable", matrix["cells"][0]["error"])
        client.call_tool.assert_called_with("rogue.scene", {
            "action": "set", "gameHour": 0, "weather": "0x000C8220", "override": True,
        })

    def test_mo2_runtime_needs_game_directory_or_explicit_screenshots(self):
        runtime = self.out / "overwrite/SKSE/Plugins/RogueShaders/remote_runtime.json"
        runtime.parent.mkdir(parents=True)
        runtime.write_text('{"port": 17842}')
        argv = ["--runtime-json", str(runtime), "weather-matrix", "--out", str(self.out),
                "--families", "Clear", "--hours", "12", "--settle-seconds", "0", "--no-restore"]
        with patch.object(Path, "cwd", return_value=self.out), patch.object(bench, "RogueClient") as client:
            for flags in ([], ["--screenshot-dir", str(runtime)]):
                with patch.object(sys, "stderr", new_callable=io.StringIO) as stderr:
                    self.assertEqual(bench.main(argv + flags), 2)
                    self.assertIn("--screenshot-dir", stderr.getvalue())
                client.return_value.call_tool.assert_not_called()
            with patch.object(bench, "_capture_matrix", side_effect=KeyboardInterrupt) as capture:
                with self.assertRaises(KeyboardInterrupt):
                    bench.main(argv + ["--screenshot-dir", str(runtime.parent)])
                self.assertEqual(capture.call_args.args[2], runtime.parent)
                client.return_value.call_tool.assert_not_called()

    @patch.object(sys, "platform", "linux")
    def test_windows_screenshot_path_requires_host_override(self):
        (self.out / "SkyrimSE.exe").touch()
        client = Mock()
        for path in (r"C:\Games\Shots", "D:/Shots", r"\\server\share\Shots"):
            client.call_tool.return_value = {"ScreenshotPath": path}
            with self.assertRaisesRegex(ValueError, "--screenshot-dir"):
                bench._matrix_screenshot_dir(client, self.out, None)
        client.call_tool.return_value = {"ScreenshotPath": r"Shots\PNG"}
        self.assertEqual(bench._matrix_screenshot_dir(client, self.out, None), self.out / "Shots/PNG")

    def test_late_screenshot_ignored_to_millisecond_precision(self):
        client = Mock(timeout=1)
        target = self.out / "result.png"
        old = self.out / "CS_2026-01-01_12-00-00_123.png"
        new = self.out / "CS_2026-01-01_12-00-00_124.png"

        def queue(*args):
            bench.save_png_rgb(old, 1, 1, b"old")
            return {"queued": True}

        client.call_tool.side_effect = queue
        with patch.object(bench, "datetime") as clock, patch.object(bench.time, "sleep") as sleep:
            clock.now.return_value.strftime.return_value = "CS_2026-01-01_12-00-00_124999"
            sleep.side_effect = lambda _: bench.save_png_rgb(new, 1, 1, b"new")
            bench._capture_matrix_png(client, self.out, target)
        self.assertEqual(target.read_bytes(), new.read_bytes())

    def test_snapshot_failure_and_empty_profile(self):
        with patch.object(bench, "_matrix_restore_params", side_effect=bench.RogueClientError("no snapshot")), \
                patch.object(bench, "collect_pass_timings_over_frames", return_value={"framesSampled": 1, "passes": []}), \
                patch.object(sys, "stderr", new_callable=io.StringIO) as stderr:
            self.assertEqual(bench.main(self.argv + ["--families", "Clear", "--hours", "12", "--profile-frames", "3"]), 0)
            self.assertIn("without scene restore", stderr.getvalue())
        cell, = json.loads((self.out / "matrix.json").read_text())["cells"]
        self.assertEqual(cell["framesSampled"], 1)
        self.assertFalse({"gpu_ms", "cpu_ms", "fps"}.intersection(cell))
        self.assertTrue((self.out / cell["image"]).exists())

    def test_interruption_preserves_cells_and_restores_after_release_failure(self):
        client = Mock()
        report = self.out / "matrix.json"
        scene = {"time": {"gameHour": 0}, "weather": {"current": {"editorId": "SkyrimClear"}}}
        client.call_tool.side_effect = [scene, {"error": "first failed"}, KeyboardInterrupt,
                                        {"error": "release failed"}, {"scene": {}}]
        args = bench.build_parser().parse_args(self.argv + ["--hours", "12,13"])
        matrix = {"families": {"Clear": "SkyrimClear"}, "cells": []}
        with patch.object(bench, "_write_matrix_json", wraps=bench._write_matrix_json) as write:
            with self.assertRaises(KeyboardInterrupt):
                bench._capture_matrix(client, args, self.out, matrix)
            self.assertEqual(write.call_count, 2)
        saved = json.loads(report.read_text())
        self.assertEqual(len(saved["cells"]), 1)
        self.assertIn("release failed", saved["restore_error"])
        client.call_tool.assert_called_with("rogue.scene", {
            "action": "set", "gameHour": 0, "weather": "SkyrimClear", "override": False,
        })

    def test_dry_run_rejects_unconverted_spid(self):
        with patch.object(bench, "_weather_spec", return_value="0x81A~Skyrim.esm"):
            self.assertEqual(bench.main(self.argv + ["--families", "Clear", "--hours", "12"]), 1)
        cell, = json.loads((self.out / "matrix.json").read_text())["cells"]
        self.assertIn("FormID or EditorID", cell["error"])
