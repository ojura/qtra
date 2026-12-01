"""tools/landing_tests.py chooses the tests that a change runs before it lands
from the coverage stated in each ctest test's labels."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import landing_tests  # noqa: E402
from landing_tests import Test, select  # noqa: E402
from compile_snippet import preset_tree  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))


class Patterns(unittest.TestCase):
    def test_a_star_stays_in_one_directory_and_two_stars_cross_directories(self) -> None:
        test = Test("t", ("covers:booth/*.py", "covers:src/**", "covers:**/*.md"))
        self.assertTrue(landing_tests.covers(test, "booth/dj.py"))
        self.assertFalse(landing_tests.covers(test, "booth/service/server.py"))
        self.assertTrue(landing_tests.covers(test, "src/agent/runtime_agent.cpp"))
        self.assertTrue(landing_tests.covers(test, "README.md"))
        self.assertTrue(landing_tests.covers(test, "booth/docs/stage.md"))
        self.assertFalse(landing_tests.covers(test, "srcx/a.cpp"))
        self.assertFalse(landing_tests.covers(test, "tools/agentctl.py"))


class Selection(unittest.TestCase):
    TESTS = [Test("source", ("always", "covers:**/*.md")), Test("tools", ("covers:tools/**",)),
             Test("native", ("covers:src/**",))]

    def test_a_change_runs_the_tests_that_cover_it_and_the_ones_for_every_change(self) -> None:
        selection = select(self.TESTS, ["tools/agentctl.py"])
        self.assertEqual(selection.tests, ["source", "tools"])
        self.assertEqual(selection.uncovered, [])
        self.assertIn("it covers tools/agentctl.py", selection.reasons["tools"])

    def test_a_documentation_change_runs_only_the_source_checks(self) -> None:
        self.assertEqual(select(self.TESTS, ["docs/protocol.md"]).tests, ["source"])

    def test_a_path_outside_every_tests_coverage_runs_every_test(self) -> None:
        selection = select(self.TESTS, ["tools/agentctl.py", ".github/workflows/validate.yml"])
        self.assertEqual(selection.tests, ["source", "tools", "native"])
        self.assertEqual(selection.uncovered, [".github/workflows/validate.yml"])

    def test_a_test_without_stated_coverage_runs_for_every_change(self) -> None:
        selection = select([*self.TESTS, Test("unlabelled")], ["src/agent/a.cpp"])
        self.assertEqual(selection.tests, ["source", "native", "unlabelled"])


class Configuring(unittest.TestCase):
    """A new worktree's tree is configured before the tool builds it or reads
    its tests, and a configured tree is left as it is."""

    def test_an_unconfigured_tree_is_configured_once_with_the_oracle(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            tree = Path(directory)
            with patch.object(landing_tests, "configure_tree",
                              return_value={"preset": "release", "tree": str(tree)}) as configure:
                self.assertEqual(landing_tests.ensure_configured(tree, ROOT)["preset"], "release")
                configure.assert_called_once_with(tree, ROOT)
                (tree / "CMakeCache.txt").write_text("")
                self.assertIsNone(landing_tests.ensure_configured(tree, ROOT))
                configure.assert_called_once()


class TheBuildsLabels(unittest.TestCase):
    """The labels registered by this build cover every tracked source file,
    so a change to code selects the tests for that code."""

    def test_every_tracked_code_file_is_covered_by_a_test(self) -> None:
        if not (BUILD / "CTestTestfile.cmake").is_file():
            self.skipTest(f"{BUILD} is not configured; configure the release preset")
        tests = landing_tests.registered_tests(BUILD)
        self.assertIn("source-checks", [t.name for t in tests])
        tracked = subprocess.run(["git", "-C", str(ROOT), "ls-files"], capture_output=True, text=True,
                                 check=True).stdout.splitlines()
        code = [path for path in tracked
                if path.endswith((".cpp", ".h", ".py", ".js", ".in", ".map", ".json", ".txt"))]
        self.assertEqual(select(tests, code).uncovered, [])


if __name__ == "__main__":
    unittest.main()
