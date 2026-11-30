"""The scene's status reports where the GPU's time goes in the cube's frames
(src/gpu_timeline.h, sceneDepth.gpu): the cube's paint marks the render
queue, the cube and the frameRendered receivers, and the scene marks its
record, raster, geometry and composite phases in between. Read here through
tests/scene_provider_probe.cpp on a private host. The probe's provider records
no actors, so the scene does not rasterize, and the steps of the raster (the
clear of the page, the drawing of the actors, the resolve into the atlas) are
not among the phases."""

from __future__ import annotations

import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, Host  # noqa: E402

PROBE = BUILD / "test_scene_provider_probe.so"
PHASES = {"render queue", "cube", "frameRendered receivers", "scene prepare and record", "scene raster",
          "scene background and opaque geometry", "scene composite"}


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class GpuTimeline(unittest.TestCase):
    def setUp(self) -> None:
        if not PROBE.exists():
            raise AssertionError(f"this build did not produce {PROBE}")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        self.module = self.host.ok("snippet.load", path=str(PROBE))["moduleId"]

    def ran(self, request: dict) -> dict:
        started = self.host.ok("snippet.run", moduleId=self.module, executor="gui", request=request)
        data = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(data.get("outcome"), "completed", data)
        return data["result"]

    def test_the_scene_reports_the_gpu_time_of_each_phase_of_the_cubes_frames(self) -> None:
        self.assertTrue(self.ran({"action": "start"})["started"])
        deadline = time.monotonic() + 15
        cube: dict = {}
        while time.monotonic() < deadline:
            cube = (self.ran({})["scene"]["gpu"] or {}).get("cube") or {}
            if cube.get("framesMeasured", 0) >= 8 and PHASES <= set(cube.get("phasesMs", {})):
                break
            time.sleep(.1)
        self.assertGreaterEqual(cube.get("framesMeasured", 0), 8, f"the timeline measured too few frames: {cube}")
        phases = cube["phasesMs"]
        self.assertLessEqual(PHASES, set(phases), phases)
        self.assertTrue(all(ms >= 0 for ms in phases.values()), phases)
        # Every interval of a marked frame belongs to a phase, so the phases
        # add up to the marked frame.
        self.assertAlmostEqual(sum(phases.values()), cube["markedFrameMs"], delta=max(.05, .05 * cube["markedFrameMs"]))
        self.assertGreater(cube["markedFrameMs"], 0, cube)
        self.assertIn("processBusyMsPerFrame", cube)


if __name__ == "__main__":
    unittest.main()
