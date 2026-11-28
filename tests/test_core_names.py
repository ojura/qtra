"""qtra's core code does not mention any application.

The core is the agent runtime (src/agent, include/agent) and the tools that
work with any application (AGENTS.md, "Improve qtra core where it falls
short"). The cube demo and the party (the DJ booth) are applications, and core
code reaches them through data supplied by an application, such as a manifest.
This test fails when a core file mentions either of them, so it fails on the
change that adds a mention.

KNOWN lists the core files that still mention an application, each with a
description of the work needed to remove the mention. An entry makes the test
fail once its file does not mention any application, so the change that cleans
a file also has to remove its entry.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NAMES = re.compile(r"cube|Cube|CUBE|party|Party|LARICS|booth|Booth|\bstage\b|\bdance\b")
CORE = ["tools/agentctl.py", "tools/compile_snippet.py", "tools/private_display.py", "tools/read_build_id.py",
        "tools/analyze_coverage.py", "tools/pyattach.py", "tools/pyhandover.py", "tools/module_interface.py",
        "tools/deliver_units.py", "tools/inline_patch.py", "tools/inline_set.py", "tools/file_lock.py",
        "tools/host_state.py", "tools/cpu_weight.py",
        "include/agent/**/*", "src/agent/**/*.h", "src/agent/**/*.cpp"]

KNOWN: dict[str, str] = {}


def core_files() -> list[Path]:
    return sorted({path for pattern in CORE for path in ROOT.glob(pattern) if path.is_file()})


class CoreNames(unittest.TestCase):
    def test_core_files_name_no_application(self) -> None:
        for path in core_files():
            relative = str(path.relative_to(ROOT))
            hits = [f"{n}: {line.strip()}" for n, line in enumerate(path.read_text(errors="replace").splitlines(), 1)
                    if NAMES.search(line)]
            with self.subTest(path=relative):
                if relative in KNOWN:
                    self.assertTrue(hits, f"{relative} does not mention an application now; remove it from KNOWN")
                else:
                    self.assertEqual(hits, [], f"{relative} mentions an application")


if __name__ == "__main__":
    unittest.main()
