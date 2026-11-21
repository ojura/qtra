"""The general patch_bind delivered into a host built before it, without a restart.

A host built before PatchService answers patch_bind through its cube adapter,
which refuses every target but the step function. agent_patch_bind_bridge.so
redirects that adapter's bind and release to the general path compiled into
the bridge (src/agent/patch_bind_bridge.cpp). This drives such a host, named by
RUNTIME_AGENT_UNMODIFIED_HOST, and is skipped when none is named:

  1. the tracer's patch_bind of an agent function is refused, as the old host
     refuses it;
  2. the bridge loads and redirects the host's bind and release;
  3. the same patch_bind succeeds, the printf appears, patch_unbind removes it;
  4. the host's own path for the step function still answers;
  5. releasing the bridge restores the host's refusal.

When the bridge was built with that host's record (RUNTIME_AGENT_BRIDGE_HOST_BUILD_DIR
or RUNTIME_AGENT_BRIDGE_HOST_RECORD_OF), it also installs the module check and
reports each module's admission in module.list, which the admission tests
check: a module recorded by its interface, one accepted by named headers, one
passed to the host's own stamp check, and the entries as the old host writes
them once the bridge is released.

The succession tests install the bridge on top of earlier ones and a later one
on top of it: RUNTIME_AGENT_PREDECESSOR_BRIDGE names a bridge of the generation
before the module check (d889348), RUNTIME_AGENT_CHECKING_PREDECESSOR_BRIDGE
one of the generation with the check and a fixed range of binding ids
(c3af3c4), built with the host's record. Each is copied into the test's
directory before it is loaded.

The tracer is stamped with the old host's build id, because that host refuses a
module stamped with any other.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

from agentctl import ProtocolError  # noqa: E402
import module_interface  # noqa: E402

UNMODIFIED = os.environ.get("RUNTIME_AGENT_UNMODIFIED_HOST")
# A bridge of an earlier generation, installed first in the successor test.
PREDECESSOR = os.environ.get("RUNTIME_AGENT_PREDECESSOR_BRIDGE")
# A bridge of the generation that installed the module check with a fixed
# range of binding ids, built with the unmodified host's record.
CHECKING_PREDECESSOR = os.environ.get("RUNTIME_AGENT_CHECKING_PREDECESSOR_BRIDGE")
BRIDGE = BUILD / "agent_patch_bind_bridge.so"
WOBBLE = BUILD / "cube_patch_wobble.so"
DESCRIBE = "_ZN13runtime_agent14ModuleRegistry8describeERKNS0_12LoadedModuleE"
ADMISSION = ("admittedBy", "interfaceHeadersCompared", "acceptedHeaders")
RANGE = 1 << 48


def setUpModule() -> None:
    if not UNMODIFIED:
        raise unittest.SkipTest("RUNTIME_AGENT_UNMODIFIED_HOST names no host built before "
                                "the general patch_bind")
    fixture.setUpModule()


def tearDownModule() -> None:
    if UNMODIFIED:
        fixture.tearDownModule()


def without_admission(entry: dict) -> dict:
    return {key: value for key, value in entry.items() if key not in ADMISSION}


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class BridgeIntoAnOlderHost(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        tracer = self.directory / "tracer-for-this-host.so"
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
             str(ROOT / "tests" / "patch_tracer_module.cpp"),
             "--compile-db", str(BUILD / "compile_commands.json"),
             "--context", "test_patch_tracer.dir/tests/patch_tracer_module.cpp.o",
             "--output", str(tracer), "--host-binary", UNMODIFIED],
            check=True, stdout=subprocess.DEVNULL)
        self.tracer_file = tracer
        self.copy_of_tracer = self.directory / "another-module-for-this-host.so"
        self.copy_of_tracer.write_bytes(tracer.read_bytes())
        self.host = Host(self.directory, Path(UNMODIFIED))
        self.addCleanup(self.host.close)
        self.tracer = self.host.ok("snippet.load", path=str(tracer))["moduleId"]

    def bind(self) -> dict:
        return self.host.run(self.tracer, {"action": "bind", "oneByOne": True,
                                           "acceptIncomplete": True})

    def activate_step_patch(self) -> dict:
        """The host's own path for its one target, as a reply to compare."""
        wobble = self.host.ok("patch.load", path=str(WOBBLE))["moduleId"]
        reply = self.host.client.exchange("patch.activate",
                                          {"moduleId": wobble, "acceptIncompleteCoverage": True})
        if reply.get("ok"):
            self.host.ok("patch.rollback")
            return {"ok": True}
        return {"ok": False, "error": reply["error"]["message"]}

    def copy(self, source: str | Path, name: str) -> Path:
        """A copy in the test's directory, so the host maps the copy and two
        copies of one file load as two modules."""
        copied = self.directory / name
        shutil.copyfile(source, copied)
        return copied

    def recorded(self, name: str) -> Path:
        """Another copy of the tracer, with its interface record."""
        return self.copy(self.tracer_file, name)

    def listed(self) -> dict[str, dict]:
        return {entry["id"]: entry for entry in self.host.ok("module.list")}

    def release(self, module: str) -> dict:
        """snippet.release, waited for: the host answers the request before
        the release has run."""
        started = self.host.ok("snippet.release", moduleId=module, executor="gui", request={})
        finished = self.host.client.wait_for_operation(started["operationId"], timeout=20)
        self.assertEqual(finished["data"].get("outcome"), "completed", finished)
        return finished["data"].get("result") or {}

    def install(self, path: Path) -> tuple[str, dict]:
        module = self.host.ok("snippet.load", path=str(path))["moduleId"]
        return module, self.host.run(module, {})

    def test_the_bridge_makes_any_function_a_target(self) -> None:
        own_path_before = self.activate_step_patch()
        refused = self.bind()
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("one target so far",
                      self.host.ok("event.history", prefixes=["patch.bindRefused"])[-1]
                      ["data"]["error"])

        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        installed = self.host.run(bridge, {})
        self.assertTrue(installed["redirected"], installed)
        for entry in installed["entries"]:
            self.assertEqual(entry["installedUnder"]["provider"], "spin-and-drain", entry)
        # No bridge was installed before it, so it takes the second range.
        self.assertEqual(installed["firstBindingId"], str(RANGE), installed)

        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.assertTrue(all(RANGE <= int(i) < 2 * RANGE for i in bound["bindingIds"]), bound)
        self.host.run(self.tracer, {"action": "status"})
        # Any module this host accepts gets numbered; a copy of the tracer is one.
        self.host.ok("snippet.load", path=str(self.copy_of_tracer))
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and len(self.host.traced_lines()) < 2:
            time.sleep(0.05)
        lines = self.host.traced_lines()
        self.assertTrue(any("parseUnsignedInteger" in line for line in lines), lines)
        self.assertTrue(any("nextId" in line for line in lines), lines)

        released = self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})
        self.assertEqual(released["code"], 0, released)
        count = len(self.host.traced_lines())
        self.host.run(self.tracer, {"action": "status"})
        time.sleep(0.3)
        self.assertEqual(len(self.host.traced_lines()), count)

        # The host's own target still goes through the host's own path, which
        # answers as it did before the bridge.
        self.assertEqual(self.activate_step_patch(), own_path_before)

        self.release(bridge)
        again = self.bind()
        self.assertEqual(again["code"], -1, again)

    def test_module_list_reports_how_each_module_was_let_in(self) -> None:
        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        before = self.listed()
        self.assertFalse(any("admittedBy" in entry for entry in before.values()), before)
        installed = self.host.run(bridge, {})
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        self.assertTrue(installed["moduleListAdmission"], installed)
        self.assertNotIn("moduleListAdmissionRefused", installed)
        self.assertEqual(installed["withoutVerdict"], [])
        describe = next(e for e in installed["entries"] if e["symbol"] == DESCRIBE)
        self.assertEqual((describe["state"], describe["installedUnder"]["provider"]),
                         ("replacement", "spin-and-drain"), describe)
        self.assertIn("heldMicroseconds", describe["write"])

        # Loaded before the bridge: the host's own check let them in, the
        # tracer by its build-id stamp, the bridge without a comparison.
        listed = self.listed()
        self.assertEqual([listed[self.tracer][k] for k in ADMISSION], ["stamp", 0, []])
        self.assertEqual([listed[bridge][k] for k in ADMISSION], ["unchecked", 0, []])
        for module, entry in before.items():
            if module != bridge:
                self.assertEqual(without_admission(listed[module]), entry)

        # Loaded through the bridge's check, by its record.
        by_interface = self.host.ok("snippet.load", path=str(self.recorded("by-interface.so")))["moduleId"]
        entry = self.listed()[by_interface]
        self.assertEqual((entry["admittedBy"], entry["acceptedHeaders"]), ("interface", []), entry)
        self.assertGreater(entry["interfaceHeadersCompared"], 0, entry)

        # Accepted by a named header: one header's digest in the record is
        # changed, so that header differs from the host's record, which the
        # bridge publishes in the stash.
        stashed = self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)
        self.assertEqual(stashed["moduleId"], bridge)
        own = json.loads(base64.b64decode(stashed["base64"]))
        differing = self.recorded("by-accepted-header.so")
        record = module_interface.read(differing)
        header = next(name for name, item in sorted(record["headers"].items())
                      if item.get("compared") is not False and name in own["headers"]
                      and own["headers"][name].get("compared") is not False)
        record["headers"][header]["digest"] = "0" * len(record["headers"][header]["digest"])
        module_interface.embed(differing, record)
        with self.assertRaises(ProtocolError):
            self.host.ok("snippet.load", path=str(differing))
        refusal = self.host.run(bridge, {"action": "status"})["admissions"][-1]
        self.assertEqual((refusal["admittedBy"], refusal["differing"]), ("refused", [header]), refusal)
        self.host.run(bridge, {"action": "accept", "path": str(differing), "headers": [header]})
        accepted = self.host.ok("snippet.load", path=str(differing))["moduleId"]
        expected = module_interface.admits(record, own, [header])
        entry = self.listed()[accepted]
        self.assertEqual([entry[k] for k in ADMISSION],
                         ["accepted", expected["compared"], [header]], entry)

        # Without a record: passed to the host's own check, which compares the
        # build-id stamp.
        stripped = self.recorded("by-stamp.so")
        subprocess.run(["objcopy", "--remove-section", module_interface.SECTION, str(stripped)],
                       check=True)
        self.assertIsNone(module_interface.read(stripped))
        passed = self.host.run(bridge, {"action": "status"})["passedToHostCheck"]
        by_stamp = self.host.ok("snippet.load", path=str(stripped))["moduleId"]
        self.assertEqual(self.host.run(bridge, {"action": "status"})["passedToHostCheck"], passed + 1)
        self.assertEqual([self.listed()[by_stamp][k] for k in ADMISSION], ["stamp", 0, []])

        # Released, the entries are as the old host writes them.
        reported = self.listed()
        self.release(bridge)
        after = self.listed()
        self.assertFalse(any("admittedBy" in entry for entry in after.values()), after)
        for module, entry in reported.items():
            if module != bridge:
                self.assertEqual(after[module], without_admission(entry))
        with self.assertRaises(ProtocolError):
            self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)

    def test_a_later_bridge_takes_over_from_this_one(self) -> None:
        first, installed = self.install(self.copy(BRIDGE, "first-bridge.so"))
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        through_first = self.host.ok("snippet.load", path=str(self.recorded("through-first.so")))["moduleId"]
        reported = self.listed()
        self.assertEqual(reported[through_first]["admittedBy"], "interface")

        later, taken = self.install(self.copy(BRIDGE, "later-bridge.so"))
        for flag in ("tookOverBind", "tookOverRelease", "tookOverOpen", "tookOverDescribe",
                     "stillSelected", "moduleCheck", "moduleListAdmission"):
            self.assertTrue(taken[flag], (flag, taken))
        self.assertEqual(taken["firstBindingId"], str(2 * RANGE), taken)
        self.assertEqual(taken["bridgeBelow"]["moduleId"], first, taken)
        self.assertEqual(taken["bridgeBelow"]["firstBindingId"], str(RANGE), taken)
        # No code was written for any of the four: each is the earlier
        # bridge's gateway, taken over by one store.
        self.assertEqual(taken["entries"], [], taken)

        # The earlier bridge's verdicts stay in module.list, and the later
        # bridge adds its own.
        listed = self.listed()
        for module, entry in reported.items():
            self.assertEqual([listed[module][k] for k in ADMISSION], [entry[k] for k in ADMISSION])
        self.assertEqual(listed[later]["admittedBy"], "unchecked")
        through_later = self.host.ok("snippet.load", path=str(self.recorded("through-later.so")))["moduleId"]
        self.assertEqual(self.listed()[through_later]["admittedBy"], "interface")
        self.assertEqual(self.host.run(later, {"action": "status"})["admittedByInterface"], 1)
        self.assertEqual(self.host.run(first, {"action": "status"})["admittedByInterface"], 1)

        # Ids from the later bridge's range, released through it.
        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.assertTrue(all(2 * RANGE <= int(i) < 3 * RANGE for i in bound["bindingIds"]), bound)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)
        self.host.run(later, {"action": "release", "entry": fixture.PARSE, "removeGateways": True})
        self.host.run(later, {"action": "release", "entry": fixture.NEXT_ID, "removeGateways": True})

        # Released, the earlier bridge's redirects are selected again and its
        # verdicts are what module.list reports; the module the later one let
        # in is reported as the host writes it.
        self.release(later)
        back = self.host.run(first, {"action": "status"})
        self.assertTrue(back["moduleCheck"] and back["moduleListAdmission"], back)
        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.assertTrue(all(RANGE <= int(i) < 2 * RANGE for i in bound["bindingIds"]), bound)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)
        listed = self.listed()
        for module, entry in reported.items():
            self.assertEqual([listed[module][k] for k in ADMISSION], [entry[k] for k in ADMISSION])
        self.assertNotIn("admittedBy", listed[through_later])
        again = self.host.ok("snippet.load", path=str(self.recorded("through-first-again.so")))["moduleId"]
        self.assertEqual(self.listed()[again]["admittedBy"], "interface")
        self.assertEqual(self.host.run(first, {"action": "status"})["admittedByInterface"], 2)

    @unittest.skipUnless(PREDECESSOR and CHECKING_PREDECESSOR,
                         "RUNTIME_AGENT_PREDECESSOR_BRIDGE and RUNTIME_AGENT_CHECKING_PREDECESSOR_BRIDGE "
                         "name no earlier bridges")
    def test_on_top_of_a_checking_bridge_on_top_of_an_earlier_one(self) -> None:
        earliest, installed = self.install(self.copy(PREDECESSOR, "earliest-bridge.so"))
        self.assertTrue(installed["redirected"], installed)
        checking, installed = self.install(self.copy(CHECKING_PREDECESSOR, "checking-bridge.so"))
        if not installed.get("moduleCheck"):
            self.skipTest(f"the checking bridge was built without this host's record: {installed}")
        below_first = int(installed["firstBindingId"])
        through_checking = self.host.ok("snippet.load", path=str(self.recorded("through-checking.so")))["moduleId"]
        admitted_below = self.host.run(checking, {"action": "status"})
        compared_below = admitted_below["admissions"][-1]["interfaceHeadersCompared"]
        before = self.listed()
        self.assertFalse(any("admittedBy" in entry for entry in before.values()), before)
        earliest_status = self.host.run(earliest, {"action": "status"})

        bridge, taken = self.install(self.copy(BRIDGE, "this-bridge.so"))
        for flag in ("tookOverBind", "tookOverRelease", "tookOverOpen", "stillSelected",
                     "moduleCheck", "moduleListAdmission"):
            self.assertTrue(taken[flag], (flag, taken))
        # The checking bridge did not redirect describe, so this bridge does.
        self.assertFalse(taken["tookOverDescribe"], taken)
        self.assertEqual([e["symbol"] for e in taken["entries"]], [DESCRIBE], taken)
        self.assertEqual(taken["firstBindingId"], str(below_first + RANGE), taken)
        self.assertEqual(taken["bridgeBelow"]["moduleId"], checking, taken)
        self.assertEqual(taken["inheritedVerdicts"], 1, taken)
        self.assertEqual(taken["withoutVerdict"], [], taken)

        listed = self.listed()
        self.assertEqual([listed[through_checking][k] for k in ADMISSION],
                         ["interface", compared_below, []])
        self.assertEqual(listed[self.tracer]["admittedBy"], "stamp")
        for module in (earliest, checking, bridge):
            self.assertEqual(listed[module]["admittedBy"], "unchecked", module)
        for module, entry in before.items():
            if module not in (earliest, checking):
                self.assertEqual(without_admission(listed[module]), entry)

        # The checking bridge passed this bridge's own load to the host's
        # check, and decides nothing by record from now on.
        after_below = self.host.run(checking, {"action": "status"})
        self.assertEqual(after_below["passedToHostCheck"], admitted_below["passedToHostCheck"] + 1)
        through_this = self.host.ok("snippet.load", path=str(self.recorded("through-this.so")))["moduleId"]
        self.assertEqual(self.listed()[through_this]["admittedBy"], "interface")
        self.assertEqual(self.host.run(checking, {"action": "status"})["admittedByInterface"],
                         admitted_below["admittedByInterface"])
        self.assertEqual(self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)["moduleId"],
                         bridge)

        # A binding through this bridge comes from its range and is released
        # through it, past the two below.
        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.assertTrue(all(below_first + RANGE <= int(i) < below_first + 2 * RANGE
                            for i in bound["bindingIds"]), bound)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)
        self.host.run(bridge, {"action": "release", "entry": fixture.PARSE, "removeGateways": True})
        self.host.run(bridge, {"action": "release", "entry": fixture.NEXT_ID, "removeGateways": True})

        # Released: module.list as the old host writes it, the checking
        # bridge decides again and publishes its record when its install
        # action runs, and the earliest bridge answers as before.
        reported = self.listed()
        self.release(bridge)
        after = self.listed()
        for module, entry in reported.items():
            if module != bridge:
                self.assertEqual(after[module], without_admission(entry))
        below = self.host.run(checking, {})
        self.assertTrue(below["stillSelected"] and below["moduleCheck"], below)
        self.assertEqual(self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)["moduleId"],
                         checking)
        self.host.ok("snippet.load", path=str(self.recorded("through-checking-again.so")))
        self.assertEqual(self.host.run(checking, {"action": "status"})["admittedByInterface"],
                         admitted_below["admittedByInterface"] + 1)
        self.assertEqual(self.host.run(earliest, {"action": "status"})["redirected"],
                         earliest_status["redirected"])

    @unittest.skipUnless(PREDECESSOR, "RUNTIME_AGENT_PREDECESSOR_BRIDGE names no earlier bridge")
    def test_a_successor_takes_over_from_an_installed_bridge(self) -> None:
        earlier = self.host.ok("snippet.load", path=str(self.copy(PREDECESSOR, "earlier-bridge.so")))["moduleId"]
        self.assertTrue(self.host.run(earlier, {})["redirected"])
        before = self.bind()
        self.assertEqual(before["code"], 0, before)
        self.assertTrue(all(RANGE <= int(i) < 2 * RANGE for i in before["bindingIds"]), before)

        successor = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        installed = self.host.run(successor, {})
        self.assertTrue(installed["tookOverBind"] and installed["tookOverRelease"], installed)
        self.assertTrue(installed["stillSelected"])
        # The earlier bridge reports no range; its live bindings are in the
        # second, so this one takes the third.
        self.assertEqual(installed["firstBindingId"], str(2 * RANGE), installed)
        self.assertEqual(installed["bridgeBelow"]["moduleId"], earlier, installed)

        # A binding made through the earlier bridge is released through it.
        released = self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})
        self.assertEqual(released["code"], 0, released)
        # Entries the earlier bridge redirected stay its own.
        again = self.bind()
        self.assertEqual(again["code"], 0, again)
        self.assertTrue(all(RANGE <= int(i) < 2 * RANGE for i in again["bindingIds"]), again)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)

        # A function nobody redirected yet goes to the successor.
        logged = self.host.run(self.tracer, {"action": "bindLog"})
        self.assertEqual(logged["code"], 0, logged)
        self.assertTrue(2 * RANGE <= int(logged["logBinding"]) < 3 * RANGE, logged)
        counted = self.host.run(self.tracer, {"action": "log"})["logCalls"]
        self.assertGreater(counted, 0)

        # The operator releases it without the tracer's help.
        let_go = self.host.run(successor, {"action": "release",
                                           "bindingIds": [logged["logBinding"]],
                                           "removeGateways": True})
        self.assertEqual(let_go["released"], [logged["logBinding"]])
        self.assertEqual(self.host.run(self.tracer, {"action": "log"})["logCalls"], counted)

        # The module check, when the bridge was built with this host's record.
        if installed.get("moduleCheck"):
            self.assertTrue(installed["moduleListAdmission"], installed)
            checked = self.directory / "checked-copy.so"
            checked.write_bytes(self.copy_of_tracer.read_bytes())
            loaded = self.host.ok("snippet.load", path=str(checked))["moduleId"]
            self.assertGreaterEqual(
                self.host.run(successor, {"action": "status"})["admittedByInterface"], 1)
            listed = self.listed()
            self.assertEqual(listed[loaded]["admittedBy"], "interface")
            self.assertEqual(listed[self.tracer]["admittedBy"], "stamp")
            self.assertEqual(listed[earlier]["admittedBy"], "unchecked")

        # Releasing the successor hands the redirects back to the earlier bridge.
        self.release(successor)
        third = self.bind()
        self.assertEqual(third["code"], 0, third)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)
        self.assertFalse(any("admittedBy" in entry for entry in self.listed().values()))


if __name__ == "__main__":
    unittest.main()
