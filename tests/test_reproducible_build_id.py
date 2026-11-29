"""Relocating a qtra checkout and its release build preserves the GNU build ID."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import compile_snippet
import module_interface
from read_build_id import read_build_id


class ReproducibleBuildId(unittest.TestCase):
    def test_orbit_with_full_dwarf_from_different_source_and_build_directories(self):
        # The orbit module embeds __FILE__ in its Scene join record. The
        # compiler also emits DWARF for sources in both the checkout and
        # Qt's generated source directory. Both paths change between builds.
        target = "agent_snippet_orbit_sphere"
        options = compile_snippet.build_settings(ROOT).options
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            original, copy = base / "source", base / "relocated-checkout"
            # Build two copies of the same working sources. Neither build uses
            # the configured checkout's Git data or writes to its build tree.
            files = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT)
            for raw in files.split(b"\0"):
                if raw:
                    name = Path(os.fsdecode(raw))
                    if (ROOT / name).is_file():
                        (original / name).parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(ROOT / name, original / name)
            shutil.copytree(original, copy)

            results = []
            for source, build in ((original, base / "external-output"), (copy, copy / "build" / "release")):
                subprocess.run(["cmake", "--preset", "release", "-B", str(build), *options,
                                "-DPATCH_READY=OFF", "-DCMAKE_CXX_FLAGS=-g"],
                               cwd=source, stdout=subprocess.DEVNULL, check=True)
                subprocess.run(["cmake", "--build", str(build), "--target", target, "--parallel", "2"],
                               check=True)
                module = build / f"{target}.so"
                shares = module_interface.read(module)["shares"]
                scene, = [s for s in shares if s["object"] == "sceneDepth"]
                self.assertEqual(scene["header"], "source:include/demo/scene.h")
                join, = [j for j in module_interface.join_records(module.read_bytes())
                         if j["object"] == "sceneDepth"]
                self.assertEqual(join["identity"].decode(), scene["identity"])
                results.append((read_build_id(module), scene["identity"]))

            # The post-link interface record also describes the actual build
            # directory; the comparison here is of the linker's ID and the
            # identity used to join the Scene, not of the whole .so file.
            self.assertEqual(results[0], results[1])


if __name__ == "__main__":
    unittest.main()
