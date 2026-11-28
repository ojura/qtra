"""The agent's object registry finds and lists the objects whose parent is the
application object as well as the objects under its root, the main window, and
it leaves out the agent's own subtree.

The discrete-event controller's endpoint (agent_snippet_des.so) creates the
controller's port, qtraDes, as a child of the application object. After a
private host runs the endpoint, object.describe finds the port and its engine
by name and object.list lists them, and the list leaves out the agent and its
server. A client on the socket sets the attributes of an element declared by
that client.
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


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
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

    def test_a_client_on_the_socket_sets_the_attributes_of_its_own_element(self) -> None:
        # Only an element's owner may set its attributes
        # (include/agent/discrete_events.h). The endpoint passes the client as
        # the owner of its registrations on every call, so the client that
        # declared an element can set its attributes, and the engine refuses
        # the same call from another client.
        module = self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_des.so"))["moduleId"]

        def call(verb: str, client: str, **arguments: object) -> dict:
            return self.host.run(module, {"verb": verb, "arguments": arguments, "as": client})

        self.assertNotIn("error", call("declare", "lights", kind="resource", key="spot", label="spot", attrs={"level": 0}))
        self.assertEqual(call("attrs", "lights", key="spot", attrs={"level": 7}), {})
        refused = call("attrs", "sound", key="spot", attrs={"level": 1})
        self.assertEqual(refused, {"error": "An attribute update needs an owner."})
        self.assertNotIn("sound", self.host.run(module, {})["clients"], "a refused call made the client an owner")
        spot = next(r for r in call("model", "lights")["resources"] if r["key"] == "spot")
        self.assertEqual(spot["attrs"], {"level": 7})
        call("forget", "lights")

    def test_a_null_value_clears_a_dynamic_property(self) -> None:
        name = "qtraTestMark"
        set_answer = self.host.ok("object.set", objectName="cubeView", property=name, value="here")
        self.assertEqual(set_answer["dynamicProperties"].get(name), "here")
        cleared = self.host.ok("object.set", objectName="cubeView", property=name, value=None)
        self.assertNotIn(name, cleared["dynamicProperties"])
        self.assertNotIn(name, self.host.ok("object.describe", objectName="cubeView")["dynamicProperties"])


if __name__ == "__main__":
    unittest.main()
