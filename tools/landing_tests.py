#!/usr/bin/env python3
"""Choose and run the tests that a change must pass before it lands.

Each test registered with ctest states in its LABELS the files whose change
it checks. A label "covers:<pattern>" matches paths of the checkout: "*" and
"?" match within one path component, "**" matches across components, and a
leading "**/" also matches no directory at all. The label "always" makes a
test run for every change.

For a change, the tool runs:
- every test labelled "always";
- every test that covers one of the changed paths;
- every test whose labels do not say which changes it checks;
- every test, when a changed path is outside every test's coverage, so a path
  missing from the labels makes the run longer and the change is still
  checked.

The rule is kept in the labels beside each test's registration, so a new test
states its own coverage, and this tool reads the labels from ctest instead of
keeping a list of its own.

The changed paths are the difference between the base (by default the merge
base of HEAD and master) and the working tree, untracked files included. The
tool configures the checkout's tree when it has not been configured yet,
builds it, because ctest runs the tree's binaries, and runs the build and the
selected tests as background work (cpu_weight). It exits with ctest's status.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import json
from pathlib import Path
import re
import subprocess
import sys
from typing import Sequence

# A script imported by other code registers itself first, so the importer
# gets this module and its classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("landing_tests", sys.modules[__name__])

sys.path.insert(0, str(Path(__file__).resolve().parent))
from compile_snippet import configure_tree, preset_tree  # noqa: E402
from cpu_weight import run_in_background  # noqa: E402

ALWAYS = "always"
COVERS = "covers:"
CHECKOUT = Path(__file__).resolve().parents[1]


@dataclass(frozen=True)
class Test:
    name: str
    labels: tuple[str, ...] = ()

    @property
    def patterns(self) -> tuple[str, ...]:
        return tuple(label[len(COVERS):] for label in self.labels if label.startswith(COVERS))

    @property
    def states_coverage(self) -> bool:
        return ALWAYS in self.labels or bool(self.patterns)


def pattern_regex(pattern: str) -> re.Pattern[str]:
    """Return the regular expression of a coverage pattern (see the module
    docstring)."""
    out, i = [], 0
    while i < len(pattern):
        if pattern.startswith("**/", i):
            out.append("(?:.*/)?")
            i += 3
        elif pattern.startswith("**", i):
            out.append(".*")
            i += 2
        elif pattern[i] == "*":
            out.append("[^/]*")
            i += 1
        elif pattern[i] == "?":
            out.append("[^/]")
            i += 1
        else:
            out.append(re.escape(pattern[i]))
            i += 1
    return re.compile("".join(out) + r"\Z")


def covers(test: Test, path: str) -> bool:
    return any(pattern_regex(pattern).match(path) for pattern in test.patterns)


@dataclass
class Selection:
    """The tests to run, each with the reasons for running it, and the
    changed paths outside every test's coverage."""
    tests: list[str] = field(default_factory=list)
    reasons: dict[str, list[str]] = field(default_factory=dict)
    uncovered: list[str] = field(default_factory=list)


def select(tests: Sequence[Test], changed: Sequence[str]) -> Selection:
    """Apply the rule of the module docstring to the registered tests and the
    changed paths."""
    reasons: dict[str, list[str]] = {}
    covered: set[str] = set()
    for test in tests:
        why = []
        if ALWAYS in test.labels:
            why.append("it runs for every change")
        if not test.states_coverage:
            why.append("it does not state which changes it checks")
        for path in changed:
            if covers(test, path):
                why.append(f"it covers {path}")
                covered.add(path)
        if why:
            reasons[test.name] = why
    uncovered = [path for path in changed if path not in covered]
    if uncovered:
        for test in tests:
            reasons.setdefault(test.name, []).append("a changed path is outside every test's coverage")
    return Selection([test.name for test in tests if test.name in reasons], reasons, uncovered)


def ensure_configured(build: Path, checkout: Path) -> dict | None:
    """Configure the checkout's preset tree when it has not been configured
    yet, as a new worktree's tree is, through the build oracle's
    configure_tree, which takes the settings that built the host. Return the
    oracle's report, or None for a tree that is already configured. A tree
    given with --build-dir must already be configured, and configure_tree
    says so for it."""
    if (build / "CMakeCache.txt").is_file():
        return None
    return configure_tree(build, checkout)


def registered_tests(build: Path) -> list[Test]:
    """Return the tests that ctest registers in `build`, with their labels."""
    done = subprocess.run(["ctest", "--test-dir", str(build), "--show-only=json-v1"],
                          capture_output=True, text=True, check=True)
    tests = []
    for test in json.loads(done.stdout).get("tests", []):
        labels = next((p.get("value", []) for p in test.get("properties", []) if p.get("name") == "LABELS"), [])
        tests.append(Test(test["name"], tuple(labels)))
    return tests


def git(checkout: Path, *arguments: str) -> str:
    return subprocess.run(["git", "-C", str(checkout), *arguments], capture_output=True, text=True,
                          check=True).stdout


def changed_paths(checkout: Path, base: str) -> list[str]:
    """Return the paths that differ between `base` and the working tree,
    untracked files included."""
    listed = git(checkout, "diff", "--name-only", base).splitlines()
    listed += git(checkout, "ls-files", "--others", "--exclude-standard").splitlines()
    return sorted({path for path in listed if path})


def tracked_paths(checkout: Path) -> list[str]:
    return sorted(path for path in git(checkout, "ls-files").splitlines() if path)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build-dir", type=Path, default=None,
                        help="the build tree to build and test (default: this checkout's release preset tree)")
    parser.add_argument("--base", default=None, help="the commit the change starts from (default: the merge base "
                        "of HEAD and master)")
    parser.add_argument("--list", action="store_true", help="print the selection without building or testing")
    parser.add_argument("--uncovered", action="store_true",
                        help="print the tracked paths outside every test's coverage, and stop")
    args = parser.parse_args(argv)
    build = (args.build_dir or preset_tree(CHECKOUT)).resolve()
    configured = ensure_configured(build, CHECKOUT)
    if configured is not None:
        print(f"configured {build} with the {configured['preset']!r} preset")
    if not args.list and not args.uncovered:
        run_in_background(["cmake", "--build", str(build)], check=True)
    tests = registered_tests(build)
    if args.uncovered:
        for path in select(tests, tracked_paths(CHECKOUT)).uncovered:
            print(path)
        return 0
    base = args.base or git(CHECKOUT, "merge-base", "HEAD", "master").strip()
    changed = changed_paths(CHECKOUT, base)
    selection = select(tests, changed)
    print(f"{len(changed)} changed path(s) since {base[:12]}; {len(selection.tests)} of {len(tests)} test(s) selected")
    for path in selection.uncovered:
        print(f"  outside every test's coverage: {path}")
    for name in selection.tests:
        print(f"  {name}: {'; '.join(selection.reasons[name][:3])}"
              + (f" (+{len(selection.reasons[name]) - 3} more)" if len(selection.reasons[name]) > 3 else ""))
    if args.list or not selection.tests:
        return 0
    expression = "^(" + "|".join(re.escape(name) for name in selection.tests) + ")$"
    return run_in_background(["ctest", "--test-dir", str(build), "--output-on-failure", "-R", expression]).returncode


if __name__ == "__main__":
    sys.exit(main())
