"""Each header shared by the stage's modules compiles on its own.

A header that uses a Qt type only because an earlier include brought it in
compiles in one module and breaks in the next one that includes it first, or
compiles with an incomplete type that GCC only warns about. This test compiles
every header of booth/stage and include/demo as the only include of a
translation unit, with the flags given to the stage by the build (from the
build's compilation database, through the build oracle), and fails on any
error and on any use of an incomplete type.
"""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from compile_snippet import derive_unit_command, load_database, preset_tree, select_entry
from test_stage import STAGE_CONTEXT  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
HEADERS = sorted([*(ROOT / "booth" / "stage").glob("*.h"), *(ROOT / "include" / "demo").glob("*.h")])


class SharedHeadersTest(unittest.TestCase):
    def test_every_shared_header_compiles_alone(self):
        database = BUILD / "compile_commands.json"
        if not database.exists():
            self.skipTest(f"{database} does not exist; configure the build first")
        entry = select_entry(load_database(database), STAGE_CONTEXT)
        self.assertTrue(HEADERS, "did not find headers to check")
        with tempfile.TemporaryDirectory() as folder:
            for header in HEADERS:
                with self.subTest(header=str(header.relative_to(ROOT))):
                    unit = Path(folder) / f"{header.stem}_alone.cpp"
                    unit.write_text(f'#include "{header}"\n')
                    command = derive_unit_command(entry, "compile", Path(folder) / f"{header.stem}.o", source=unit,
                                                  extra=["-fsyntax-only"])
                    result = subprocess.run(command, cwd=entry.directory, capture_output=True, text=True)
                    problems = [line for line in result.stderr.splitlines() if "error" in line or "incomplete type" in line]
                    self.assertEqual((result.returncode, problems), (0, []), result.stderr)


if __name__ == "__main__":
    unittest.main()
