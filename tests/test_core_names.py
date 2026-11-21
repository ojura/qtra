"""qtra's core names no application.

The core is the agent runtime (src/agent, include/agent) and the tools that
work with any application (AGENTS.md, "Improve qtra core where it falls
short"). The cube demo and the party (the DJ booth) are applications; core code reaches them
through data an application supplies, such as a manifest. This test fails when
a core file names either, so a change that adds a name is caught where it is
made.

KNOWN lists the core files that still name an application, with what removing
the name takes. Each entry fails the test once the file is clean, so the list
only shrinks.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NAMES = re.compile(r"cube|Cube|CUBE|party|Party|LARICS|booth|Booth|\bstage\b|\bdance\b")
CORE = ["tools/agentctl.py", "tools/compile_snippet.py", "tools/private_display.py", "tools/read_build_id.py",
        "tools/analyze_coverage.py", "tools/pyattach.py", "tools/pyhandover.py",
        "include/agent/**/*", "src/agent/**/*.h", "src/agent/**/*.cpp"]

KNOWN = {
    "tools/agentctl.py": "the default socket repeats the cube application's default (src/main.cpp); a neutral "
                         "default moves into src/agent, a host change that lands with the reworked build-id check",
    "tools/compile_snippet.py": "the default host binary is the cube's; it moves to the build tree or a manifest",
    "tools/analyze_coverage.py": "the target and source defaults are the cube's step function",
    "include/agent/agent_abi.h": "an example names a cube field; the host compiles this header, so the edit "
                                 "lands with the reworked build-id check",
    "src/agent/module_registry.h": "a comment names cubes; a host source, so the edit lands with that check",
    "src/agent/module_manager.h": "function patching is written against the cube's step function",
    "src/agent/module_manager.cpp": "function patching is written against the cube's step function",
}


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
                    self.assertTrue(hits, f"{relative} names no application any more; remove it from KNOWN")
                else:
                    self.assertEqual(hits, [], f"{relative} names an application")


if __name__ == "__main__":
    unittest.main()
