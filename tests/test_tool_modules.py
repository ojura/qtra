"""A tool that runs as a script and that other code imports is one module either way.

Run as a script, a file is the module __main__. A module that imports it by its
name would load a second copy, whose classes are not the script's: an `except`
for the copy's ProtocolError does not catch the ProtocolError the script's own
client raises. So each tool in tools/ that can run as a script and that another
file imports registers itself under its name (sys.modules) before it imports
anything of the project's own. `agentctl up` against a host without an interface
record or a bridge, in tests/test_module_reload.py, is the case that failed
without it.
"""
from __future__ import annotations

import ast
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"


def imported_names() -> set[str]:
    """The top-level module names that the project's Python files import."""
    names: set[str] = set()
    for path in [*TOOLS.glob("*.py"), *ROOT.glob("tests/*.py"), *ROOT.glob("booth/**/*.py")]:
        for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"), str(path))):
            if isinstance(node, ast.Import):
                names |= {alias.name.split(".")[0] for alias in node.names}
            elif isinstance(node, ast.ImportFrom) and node.module and node.level == 0:
                names.add(node.module.split(".")[0])
    return names


class ToolModules(unittest.TestCase):
    def test_a_script_that_is_imported_registers_itself_before_its_project_imports(self) -> None:
        imported = imported_names()
        tools = {path.stem for path in TOOLS.glob("*.py")}
        checked = []
        for path in sorted(TOOLS.glob("*.py")):
            text = path.read_text(encoding="utf-8")
            if path.stem not in imported or not re.search(r"__name__ == ['\"]__main__['\"]", text):
                continue
            checked.append(path.stem)
            with self.subTest(tool=path.stem):
                registration = re.search(
                    rf"sys\.modules\.setdefault\(['\"]{re.escape(path.stem)}['\"], sys\.modules\[__name__\]\)", text)
                self.assertIsNotNone(registration, f"tools/{path.name} runs as a script and is imported, "
                                                   "but does not register itself under its name")
                line = text.count("\n", 0, registration.start()) + 1
                for node in ast.parse(text).body:
                    module = (node.names[0].name if isinstance(node, ast.Import)
                              else node.module if isinstance(node, ast.ImportFrom) else None)
                    if module and module.split(".")[0] in tools:
                        self.assertLess(line, node.lineno, f"tools/{path.name} imports {module} before it registers itself")
        self.assertIn("agentctl", checked)


if __name__ == "__main__":
    unittest.main()
