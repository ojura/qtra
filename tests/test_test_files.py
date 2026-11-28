"""unittest runs every test in the repository's Python test files.

unittest runs the methods of TestCase subclasses whose names start with test.
It does not run a test_* function anywhere else, so such a function does not
fail when the code under test breaks. A function under the
`if __name__ == "__main__"` block is not even defined when ctest's
`unittest discover` imports the file, and the code after unittest.main() does
not run when the file runs as a script. This test parses every tracked
test_*.py file of the repository and fails, with the file and line, when a
test_* function is not a method of a TestCase subclass, when anything follows
the `if __name__ == "__main__"` block, or when anything follows the
unittest.main() call inside that block.
"""
from __future__ import annotations

import ast
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
TEST_CASES = {"TestCase", "IsolatedAsyncioTestCase"}


def tracked_test_files(root: Path = ROOT) -> list[Path]:
    """Return the tracked Python test files, wherever they are in the
    repository."""
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], capture_output=True, check=True).stdout
    return sorted(root / name for name in listed.decode().split("\0")
                  if name.endswith(".py") and Path(name).name.startswith("test_") and (root / name).is_file())


class Module:
    """A parsed file, with its classes and the names bound by its imports."""

    def __init__(self, path: Path, source: str):
        self.path, self.tree = path, ast.parse(source, str(path))
        self.classes = {node.name: node for node in self.tree.body if isinstance(node, ast.ClassDef)}
        self.modules: dict[str, str] = {}   # local name -> module name
        self.names: dict[str, tuple[str, str]] = {}   # local name -> (module name, name in it)
        for node in ast.walk(self.tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    self.modules[alias.asname or alias.name] = alias.name
            elif isinstance(node, ast.ImportFrom) and node.module:
                for alias in node.names:
                    self.names[alias.asname or alias.name] = (node.module, alias.name)


def is_main_guard(node: ast.stmt) -> bool:
    test = node.test if isinstance(node, ast.If) else None
    return (isinstance(test, ast.Compare) and isinstance(test.left, ast.Name) and test.left.id == "__name__"
            and len(test.comparators) == 1 and isinstance(test.comparators[0], ast.Constant)
            and test.comparators[0].value == "__main__")


def is_unittest_main(node: ast.stmt) -> bool:
    call = node.value if isinstance(node, ast.Expr) else None
    return (isinstance(call, ast.Call) and isinstance(call.func, ast.Attribute) and call.func.attr == "main"
            and isinstance(call.func.value, ast.Name) and call.func.value.id == "unittest")


def problems(sources: dict[Path, str], root: Path = ROOT) -> list[str]:
    """Return one line, "file:line: reason", for each place that keeps a test
    from running."""
    modules = {path: Module(path, source) for path, source in sources.items()}
    by_name = {path.stem: module for path, module in modules.items()}

    def is_test_case(module: Module, node: ast.ClassDef, seen: frozenset = frozenset()) -> bool:
        if (module.path, node.name) in seen:
            return False
        seen = seen | {(module.path, node.name)}
        for base in node.bases:
            if isinstance(base, ast.Attribute) and isinstance(base.value, ast.Name):
                if base.value.id == "unittest" and base.attr in TEST_CASES:
                    return True
                other = by_name.get(module.modules.get(base.value.id, ""))
                if other and base.attr in other.classes and is_test_case(other, other.classes[base.attr], seen):
                    return True
            elif isinstance(base, ast.Name):
                if base.id in module.classes:
                    if is_test_case(module, module.classes[base.id], seen):
                        return True
                elif base.id in module.names:
                    source, name = module.names[base.id]
                    if source == "unittest" and name in TEST_CASES:
                        return True
                    other = by_name.get(source)
                    if other and name in other.classes and is_test_case(other, other.classes[name], seen):
                        return True
        return False

    found = []
    for path, module in modules.items():
        where = path.relative_to(root) if path.is_relative_to(root) else path
        parents: dict[ast.AST, ast.AST] = {}
        for node in ast.walk(module.tree):
            for child in ast.iter_child_nodes(node):
                parents[child] = node
        for node in ast.walk(module.tree):
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name.startswith("test_"):
                parent = parents.get(node)
                if not (isinstance(parent, ast.ClassDef) and is_test_case(module, parent)):
                    inside = (f"class {parent.name}, which is not a unittest.TestCase subclass"
                              if isinstance(parent, ast.ClassDef) else
                              "the `if __name__ == \"__main__\"` block" if is_main_guard(parent) else
                              f"{type(parent).__name__} at line {getattr(parent, 'lineno', 0)}")
                    found.append(f"{where}:{node.lineno}: {node.name} is in {inside}, so unittest never runs it")
        body = module.tree.body
        for index, node in enumerate(body):
            if not is_main_guard(node):
                continue
            for after in body[index + 1:]:
                found.append(f"{where}:{after.lineno}: follows the `if __name__ == \"__main__\"` block at line {node.lineno}")
            calls = [i for i, statement in enumerate(node.body) if is_unittest_main(statement)]
            for after in node.body[calls[0] + 1:] if calls else []:
                found.append(f"{where}:{after.lineno}: follows unittest.main() at line {node.body[calls[0]].lineno}")
    return found


class TestFilesTest(unittest.TestCase):
    def test_every_test_function_is_a_test_case_method_and_the_main_block_ends_the_file(self):
        files = tracked_test_files()
        self.assertIn(Path(__file__).resolve(), files)
        found = problems({path: path.read_text(encoding="utf-8") for path in files})
        self.assertEqual(found, [], "\n" + "\n".join(found))


if __name__ == "__main__":
    unittest.main()
