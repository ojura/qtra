"""The sample snippets follow the module conventions: snippets/inspect_cube.cpp
and snippets/install_observer.cpp declare gui, snippets/render_probe.cpp
declares render, each answers {"describe": true} before anything else, and the
observer, which connects something that stays, writes its installed entry and
disconnects on release. A host built from this tree runs each where it
declares, and agentctl's run_generation, which tools/smoke_test.py uses, finds
the executor without being told."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

sys.path.insert(0, str(ROOT / "tools"))
from agentctl import ProtocolError, run_generation  # noqa: E402

SNIPPETS = {
    "agent_snippet_inspect.so": "gui",
    "agent_snippet_observer.so": "gui",
    "agent_snippet_render_probe.so": "render",
}


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class SampleSnippets(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)

    def listed(self, module: str) -> dict:
        return next(m for m in self.host.ok("module.list") if str(m["id"]) == module)

    def test_each_declares_its_executor_and_answers_describe(self) -> None:
        for file, executor in SNIPPETS.items():
            with self.subTest(file=file):
                module = self.host.ok("snippet.load", path=str(BUILD / file))["moduleId"]
                listed = self.listed(module)
                self.assertEqual(listed["declaredExecutor"], executor, listed)
                # Answered before anything else, so the render probe answers
                # it without a current context too, under its own executor.
                started = self.host.ok("snippet.run", moduleId=module, request={"describe": True})
                self.assertEqual(started["executor"], executor, started)
                finished = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
                self.assertEqual(finished["result"], {"name": listed["name"], "executor": executor,
                                                      "installed": False}, finished)

    def test_run_generation_finds_the_executor_of_each(self) -> None:
        for file, executor in SNIPPETS.items():
            with self.subTest(file=file):
                module = self.host.ok("snippet.load", path=str(BUILD / file))["moduleId"]
                ran = run_generation(self.host.client, module, None, None, None, {}, 20)
                self.assertEqual(ran["executor"], {"executor": executor, "source": "descriptor"}, ran)
                self.assertEqual(ran["finished"]["data"]["outcome"], "completed", ran)

    def test_the_observer_writes_its_installed_entry_and_its_release_disconnects(self) -> None:
        module = self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_observer.so"))["moduleId"]
        name = self.listed(module)["name"]
        installed = self.host.run(module, {})
        self.assertTrue(installed["installed"] and installed["connectionValid"], installed)
        self.assertEqual(str(self.host.ok("stash.get", key=f"{name}/installed")["moduleId"]), module)
        self.assertTrue(self.host.run(module, {"describe": True})["installed"])

        started = self.host.ok("snippet.release", moduleId=module)
        released = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual((released["outcome"], released["result"]), ("completed", {"installed": False}), released)
        with self.assertRaises(ProtocolError):
            self.host.ok("stash.get", key=f"{name}/installed")
        self.assertFalse(self.host.run(module, {"describe": True})["installed"])

        # Run again after its release, it connects again and writes the entry
        # again.
        self.assertTrue(self.host.run(module, {})["installed"])
        self.assertEqual(str(self.host.ok("stash.get", key=f"{name}/installed")["moduleId"]), module)


if __name__ == "__main__":
    unittest.main()
