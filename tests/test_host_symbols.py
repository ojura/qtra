"""The mangled names in src/agent/host_symbols.h name functions the host they
are for exports: the host built before the general patch_bind
(RUNTIME_AGENT_UNMODIFIED_HOST) has every one in its dynamic symbol table. No
host runs; the binary's table is read."""

from __future__ import annotations

import os
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import module_interface  # noqa: E402

UNMODIFIED = os.environ.get("RUNTIME_AGENT_UNMODIFIED_HOST")
HEADER = ROOT / "src" / "agent" / "host_symbols.h"


def exported(binary: Path) -> set[str]:
    listed = subprocess.run(["nm", "-D", "--defined-only", str(binary)], capture_output=True, text=True,
                            check=True).stdout
    return {line.split()[-1] for line in listed.splitlines() if line.strip()}


class HostSymbols(unittest.TestCase):
    def test_the_header_defines_names_the_tools_can_read(self) -> None:
        self.assertGreaterEqual(len(module_interface.header_constants(HEADER)), 8)

    @unittest.skipUnless(UNMODIFIED, "RUNTIME_AGENT_UNMODIFIED_HOST names no host built before the general patch_bind")
    def test_the_older_host_exports_every_name(self) -> None:
        symbols = exported(Path(UNMODIFIED))
        missing = {key: name for key, name in module_interface.header_constants(HEADER).items()
                   if name not in symbols}
        self.assertEqual(missing, {})


if __name__ == "__main__":
    unittest.main()
