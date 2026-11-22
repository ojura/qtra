"""The agent's object registry finds and lists objects parented to the
application object as well as those under its root, the main window, and
leaves out the agent's own subtree.

The discrete-event controller's endpoint (agent_snippet_des.so) creates the
controller's port, qtraDes, as a child of the application object; a private
host runs it, and object.describe by name and object.list then reach the port
and its engine, while the agent and its server stay out of the list.
"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, Host  # noqa: E402


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class ApplicationChildren(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)

    def test_an_object_under_the_application_object_is_found_and_listed(self) -> None:
        module = self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_des.so"))["moduleId"]
        self.host.run(module, {})
        port = self.host.ok("object.describe", objectName="qtraDes")
        self.assertEqual(port["objectName"], "qtraDes")
        names = [entry["objectName"] for entry in self.host.ok("object.list")]
        self.assertIn("qtraDes", names)
        self.assertIn("qtraDesEngine", names)
        self.assertNotIn("runtimeAgent", names)
        self.assertEqual(self.host.ok("object.describe", objectName="qtraDesEngine")["objectName"], "qtraDesEngine")

    def test_a_null_value_clears_a_dynamic_property(self) -> None:
        name = "qtraTestMark"
        set_answer = self.host.ok("object.set", objectName="cubeView", property=name, value="here")
        self.assertEqual(set_answer["dynamicProperties"].get(name), "here")
        cleared = self.host.ok("object.set", objectName="cubeView", property=name, value=None)
        self.assertNotIn(name, cleared["dynamicProperties"])
        self.assertNotIn(name, self.host.ok("object.describe", objectName="cubeView")["dynamicProperties"])


if __name__ == "__main__":
    unittest.main()
