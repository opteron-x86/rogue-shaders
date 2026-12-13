"""Check room changes without launching Skyrim or moving a live character."""

import argparse
import unittest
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
