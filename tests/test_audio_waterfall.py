"""The audio waterfall's background and cells are drawn by one quad whose
shader reads the history from a texture (snippets/audio_waterfall.h). The
probe tests/waterfall_probe_module.cpp draws a synthetic history both ways in
multisampled framebuffers like the cube's, over the cube's clear colour: as
that quad, through the module's own drawing function, and as the blended
rectangles the module drew before. This test checks on a private host that
the two images agree, and that the comparison reports a waterfall drawn with
the wrong drift.

Two differences are accepted:

- Up to 2 in a channel anywhere, from rounding. The shader adds the
  background and a cell in one write, where the rectangles wrote them one
  after the other. At a cell's edge it gives every sample of a pixel the
  pixel's average, where the rectangles gave each covered sample the cell's
  colour. Each write is rounded to 8 bits per channel, and so is the resolve
  of the samples.
- More in the pixel columns and rows that have a sample within 1/64 pixel of
  a cell's edge. The rasterizer snaps a rectangle's corners to its subpixel
  grid, while the shader computes the edge in floating point, so the two can
  put such a sample on different sides of the edge, and the pixel then
  differs by that sample's share of the cell's colour.

Over the cube's clear colour the waterfall's sums stay below 1 in every
channel. Over a background bright enough to saturate a channel, the pixels at
a cell's edge would differ more, because the rectangles clamp each covered
sample before the samples are averaged."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, Host  # noqa: E402

PROBE = BUILD / "test_waterfall_probe.so"


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class AudioWaterfall(unittest.TestCase):
    def setUp(self) -> None:
        if not PROBE.exists():
            raise AssertionError(f"this build did not produce {PROBE}")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        self.module = self.host.ok("snippet.load", path=str(PROBE))["moduleId"]

    def compared(self, request: dict) -> dict:
        started = self.host.ok("snippet.run", moduleId=self.module, executor="render", request=request)
        data = self.host.client.wait_for_operation(started["operationId"], timeout=30)["data"]
        self.assertEqual(data.get("outcome"), "completed", data)
        return data["result"]

    def test_the_shader_draws_the_rectangles_pixels(self) -> None:
        for request in ({}, {"drift": 0.0}, {"drift": 0.99}, {"rows": 40, "drift": 0.5}):
            with self.subTest(request=request):
                result = self.compared(request)
                self.assertGreaterEqual(result["samples"], 1, result)
                self.assertGreater(result["changed"], result["pixels"] // 5, f"the rectangles drew too little: {result}")
                self.assertEqual(result["beyondTwoAwayFromEdges"], 0, result)
                # The edges near a sample are a few lines of the picture.
                self.assertLess(result["edgeColumns"] + result["edgeRows"], (result["width"] + result["height"]) // 10, result)

    def test_a_waterfall_drawn_with_the_wrong_drift_is_reported(self) -> None:
        result = self.compared({"drift": 0.37, "shaderDrift": 0.87})
        self.assertGreater(result["beyondTwoAwayFromEdges"], result["pixels"] // 50, result)


if __name__ == "__main__":
    unittest.main()
