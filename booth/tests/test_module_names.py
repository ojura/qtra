"""No module of booth/service has the name of a test module here.

The stage tests put booth/service at the front of the import path
(test_stage.py), so a module there with the name of a test module in this
folder is imported in its place when discovery reaches it, and discovery
then stops for the whole suite.
"""

from __future__ import annotations

import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SERVICE = HERE.parent / "service"


class ModuleNames(unittest.TestCase):
    def test_no_service_module_shadows_a_stage_test(self) -> None:
        tests = {path.stem for path in HERE.glob("*.py")}
        service = {path.stem for path in SERVICE.glob("*.py")}
        self.assertEqual(sorted(tests & service), [])


if __name__ == "__main__":
    unittest.main()
