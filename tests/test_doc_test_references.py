"""Every test selected or cited in the repository's Markdown files exists.

A guide lists commands such as
`python3 -m unittest discover -s DIR -p PATTERN -k FILTER` and cites test
methods by name. When a test is renamed, the filter that selected it matches
zero tests, the command then runs zero tests, and the guide's text stays the
same. This test reads every tracked Markdown file and fails, giving the
file and line, when:

- a documented `unittest discover` command has a start directory or a pattern
  that does not match any tracked test file, or a `-k` filter that does not
  match any test in the files discovered by the command;
- a word in backticks that starts with `test_` is neither a Python function,
  method or class, nor a CMake target, function or macro, nor a quoted string
  in a source file (such as an event's name).

The test files are parsed, not imported, so the check runs without a build
and without a display. A `-k` filter is matched as unittest matches it: against the test's
full name, `module.Class.method`, as a substring, or with fnmatch when it
contains `*`.
"""
from __future__ import annotations

import ast
from dataclasses import dataclass, field
import fnmatch
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FENCE = re.compile(r"^\s*(```|~~~)")
CODE_SPAN = re.compile(r"`([^`]+)`")
CITED = re.compile(r"^test_\w+$")
CMAKE_NAME = re.compile(r"\b(?:add_(?:library|executable|custom_target)|function|macro)\(\s*(\w+)")
SHELL_OPERATORS = {"|", "||", "&&", ";", "&", ">", ">>", "<", "2>&1"}
# VALUE_OPTIONS holds the options of `python3 -m unittest discover` that take a
# value.
VALUE_OPTIONS = {"-s": "start", "--start-directory": "start", "-p": "pattern", "--pattern": "pattern",
                 "-t": "top", "--top-level-directory": "top", "-k": "filter", "--durations": None}
SOURCE_SUFFIXES = {".py", ".cpp", ".h", ".hpp", ".js", ".html", ".json"}


def tracked(root: Path) -> list[Path]:
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], capture_output=True, check=True).stdout
    return [root / name for name in listed.decode().split("\0") if name and (root / name).is_file()]


@dataclass
class Command:
    """A documented `unittest discover` command and the place where it starts."""
    where: str
    start: str = "."
    pattern: str = "test*.py"
    top: str | None = None
    filters: list[str] = field(default_factory=list)


def code_texts(text: str) -> list[tuple[int, str]]:
    """Return the code of a Markdown text, each piece with the number of the line
    where it starts: every logical line of a fenced block (a line that ends with
    a backslash continues on the next), and every code span of a paragraph,
    including a span that runs over a line break."""
    pieces: list[tuple[int, str]] = []
    fenced = False
    pending: tuple[int, str] | None = None
    paragraph: list[tuple[int, str]] = []

    def close_paragraph() -> None:
        if not paragraph:
            return
        joined, starts, offset = "", [], 0
        for number, line in paragraph:
            starts.append((offset, number))
            joined += line + " "
            offset = len(joined)
        for match in CODE_SPAN.finditer(joined):
            number = max(n for start, n in starts if start <= match.start())
            pieces.append((number, match.group(1)))
        paragraph.clear()

    for number, line in enumerate(text.splitlines(), 1):
        if FENCE.match(line):
            close_paragraph()
            fenced = not fenced
            continue
        if fenced:
            first, so_far = pending if pending else (number, "")
            if line.rstrip().endswith("\\"):
                pending = (first, so_far + line.rstrip()[:-1] + " ")
            else:
                pending = None
                pieces.append((first, so_far + line))
        elif line.strip():
            paragraph.append((number, line))
        else:
            close_paragraph()
    close_paragraph()
    return pieces


def documented_commands(markdown: dict[Path, str], root: Path) -> tuple[list[Command], list[str]]:
    """Return the `unittest discover` commands in the Markdown files, and the places
    where a command that mentions `unittest discover` cannot be split into
    words."""
    commands, problems = [], []
    for path, text in sorted(markdown.items()):
        relative = path.relative_to(root)
        for number, code in code_texts(text):
            if "unittest discover" not in " ".join(code.split()):
                continue
            where = f"{relative}:{number}"
            try:
                words = shlex.split(code)
            except ValueError as error:
                problems.append(f"{where}: the command cannot be split into words ({error}): {code}")
                continue
            for index in range(len(words) - 2):
                if words[index:index + 3] != ["-m", "unittest", "discover"]:
                    continue
                command, positional, rest = Command(where), [], iter(words[index + 3:])
                for word in rest:
                    if word in SHELL_OPERATORS:
                        break
                    if word in VALUE_OPTIONS:
                        value, kind = next(rest, ""), VALUE_OPTIONS[word]
                        if kind == "filter":
                            command.filters.append(value)
                        elif kind:
                            setattr(command, kind, value)
                    elif not word.startswith("-"):
                        positional.append(word)
                for kind, value in zip(("start", "pattern", "top"), positional):
                    setattr(command, kind, value)
                commands.append(command)
    return commands, problems


def discovered_files(command: Command, files: set[Path], root: Path) -> list[Path]:
    """Return the tracked files loaded by `unittest discover` for the command:
    those in its start directory whose name matches its pattern, and those in
    packages below it (directories with an __init__.py)."""
    start = (root / command.start).resolve()
    found = []
    for path in files:
        if path.suffix != ".py" or not path.is_relative_to(start):
            continue
        if not fnmatch.fnmatch(path.name, command.pattern):
            continue
        parents = path.relative_to(start).parents
        if all((start / parent / "__init__.py") in files for parent in list(parents)[:-1]):
            found.append(path)
    return sorted(found)


def full_test_names(path: Path, source: str, top: Path) -> list[str]:
    """Return the full names of the tests in a file, `module.Class.method`, for each
    method whose name starts with "test" in a class of the file, inherited
    methods of classes in the same file included."""
    tree = ast.parse(source, str(path))
    classes = {node.name: node for node in tree.body if isinstance(node, ast.ClassDef)}

    def methods(node: ast.ClassDef, seen: frozenset = frozenset()) -> set[str]:
        own = {item.name for item in node.body
               if isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef)) and item.name.startswith("test")}
        for base in node.bases:
            if isinstance(base, ast.Name) and base.id in classes and base.id not in seen:
                own |= methods(classes[base.id], seen | {node.name})
        return own

    module = ".".join(path.relative_to(top).with_suffix("").parts)
    return sorted(f"{module}.{name}.{method}" for name, node in classes.items() for method in methods(node))


def selects(pattern: str, name: str) -> bool:
    """Return whether `-k pattern` selects the test with this full name, by
    unittest's rule."""
    return fnmatch.fnmatchcase(name, pattern if "*" in pattern else f"*{pattern}*")


def selection_problems(commands: list[Command], files: set[Path], read, root: Path) -> list[str]:
    problems = []
    for command in commands:
        start = (root / command.start).resolve()
        if not start.is_dir():
            problems.append(f"{command.where}: the start directory {command.start} does not exist")
            continue
        discovered = discovered_files(command, files, root)
        if not discovered:
            problems.append(f"{command.where}: the pattern {command.pattern} does not match any tracked file in "
                            f"{command.start}")
            continue
        top = (root / command.top).resolve() if command.top else start
        names = [name for path in discovered for name in full_test_names(path, read(path), top)]
        where = ", ".join(str(path.relative_to(root)) for path in discovered)
        for pattern in command.filters:
            if not any(selects(pattern, name) for name in names):
                problems.append(f"{command.where}: -k {pattern} does not match any test in {where}")
    return problems


def defined_names(files: set[Path], read) -> set[str]:
    """Return the possible targets of a cited `test_` word: every Python function,
    method and class, every CMake target, function and macro, and every `test_`
    word quoted in a source file."""
    names: set[str] = set()
    for path in files:
        if path.suffix == ".py":
            source = read(path)
            for node in ast.walk(ast.parse(source, str(path))):
                if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                    names.add(node.name)
            names.update(re.findall(r"['\"](test_\w+)['\"]", source))
        elif path.name == "CMakeLists.txt" or path.suffix == ".cmake":
            names.update(CMAKE_NAME.findall(read(path)))
        elif path.suffix in SOURCE_SUFFIXES:
            names.update(re.findall(r"['\"](test_\w+)['\"]", read(path)))
    return names


def citation_problems(markdown: dict[Path, str], names: set[str], root: Path) -> list[str]:
    problems = []
    for path, text in sorted(markdown.items()):
        for number, code in code_texts(text):
            word = code.strip()
            if CITED.match(word) and word not in names:
                problems.append(f"{path.relative_to(root)}:{number}: `{word}` is not a test, a function, a CMake "
                                "target, function or macro, or a quoted name in any tracked file")
    return problems


def check(root: Path, files: list[Path]) -> tuple[list[str], int, int]:
    """Return the problems in the repository at `root`, with the numbers of
    checked commands and checked `test_` citations."""
    contents: dict[Path, str] = {}

    def read(path: Path) -> str:
        if path not in contents:
            contents[path] = path.read_text(encoding="utf-8", errors="replace")
        return contents[path]

    markdown = {path: read(path) for path in files if path.suffix == ".md"}
    commands, problems = documented_commands(markdown, root)
    problems += selection_problems(commands, set(files), read, root)
    cited = sum(1 for text in markdown.values() for _, code in code_texts(text) if CITED.match(code.strip()))
    problems += citation_problems(markdown, defined_names(set(files), read), root)
    return problems, len(commands), cited


class DocTestReferences(unittest.TestCase):
    def test_every_documented_test_selection_and_cited_test_exists(self):
        problems, commands, cited = check(ROOT, tracked(ROOT))
        self.assertGreater(commands, 0, "the scan found zero unittest commands; the filter check needs at least one")
        self.assertGreater(cited, 0, "the scan found zero tests cited by name; the citation check needs at least one")
        self.assertEqual(problems, [], "\n" + "\n".join(problems))

    def test_a_renamed_test_makes_its_filter_and_its_citation_fail(self):
        # The test builds a small repository: one test file, and a guide with a
        # command whose filters select the class, a method and a wildcard
        # pattern, plus one filter and one citation of a test that does not
        # exist.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            (root / "checks").mkdir()
            (root / "checks" / "test_sample.py").write_text(
                "import unittest\n"
                "class Base:\n    def test_inherited(self): pass\n"
                "class Sample(Base, unittest.TestCase):\n    def test_kept_name(self): pass\n")
            (root / "CMakeLists.txt").write_text("add_library(test_build_target MODULE x.cpp)\n"
                                                "function(test_cmake_helper name)\nendfunction()\n")
            (root / "guide.md").write_text(
                "Run the tests:\n\n```sh\n"
                "python3 -m unittest discover -s checks -p test_sample.py \\\n"
                "  -k Sample -k kept_name -k 'test_sample.*.test_inh*' -k old_name -v\n"
                "```\n\n"
                "The test `test_kept_name` stays, the target `test_build_target` builds,\n"
                "the CMake function `test_cmake_helper` labels a test, and\n"
                "`test_renamed_away` was renamed. `python3 -m unittest discover -s missing`\n"
                "starts in a directory that does not exist.\n")
            files = [root / "checks" / "test_sample.py", root / "CMakeLists.txt", root / "guide.md"]
            problems, commands, cited = check(root, files)
        self.assertEqual(commands, 2)
        self.assertEqual(cited, 4)
        self.assertEqual(problems, [
            "guide.md:4: -k old_name does not match any test in checks/test_sample.py",
            "guide.md:10: the start directory missing does not exist",
            "guide.md:10: `test_renamed_away` is not a test, a function, a CMake target, function or macro, or "
            "a quoted name in any tracked file",
        ])


if __name__ == "__main__":
    unittest.main()
