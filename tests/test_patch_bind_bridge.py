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
writes each module's admission into the host's stash (src/agent/module_admission.h),
which the admission tests check: a module recorded by its interface, one
accepted by named headers, one passed to the host's own stamp check, the
modules loaded before the bridge, and module.list left as the old host writes
it. The admission report (src/agent/modules/admission_report.cpp) then adds
the fields to module.list through patch_bind. The check action gives the
planner's answer without writing.

The succession tests install the bridge on top of earlier ones and a later one
on top of it: RUNTIME_AGENT_PREDECESSOR_BRIDGE names a bridge of the generation
before the module check (d889348), RUNTIME_AGENT_CHECKING_PREDECESSOR_BRIDGE
one of the generation with the check and a fixed range of binding ids
(c3af3c4), built with the host's record, and
RUNTIME_AGENT_PATHLESS_PREDECESSOR_BRIDGE one of the generation whose admission
entries record no path (7c20411), built with the host's record. Each is copied
into the test's directory before it is loaded.

The tracer is stamped with the old host's build id, because that host refuses a
module stamped with any other.
"""

from __future__ import annotations

import base64
import json
import os
import re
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
# A bridge of a generation whose admission entries record no path (built from
# 7c20411 with the unmodified host's record, as build/live-patch-service holds
# it), installed first in the test of completing such entries.
PATHLESS_PREDECESSOR = os.environ.get("RUNTIME_AGENT_PATHLESS_PREDECESSOR_BRIDGE")
BRIDGE = BUILD / "agent_patch_bind_bridge.so"
REPORT = BUILD / "agent_snippet_admission_report.so"
WOBBLE = BUILD / "cube_patch_wobble.so"
DESCRIBE = fixture.DESCRIBE
# The function the module check redirects, as the core names it for the
# patch-service module.
OPEN = module_interface.core_constant("src/agent/host_symbols.h", "registryOpen",
                                      "for the function the module check redirects")
# A local name the 1b010c0c host's .symtab holds in more than one of its
# translation units: the anonymous-namespace pointerString of the core's
# sources at 7141818. That binary never changes, so the example holds for it
# whatever the core's source names now (master writes addresses through
# src/agent/address_text.h, and no longer has this name twice).
POINTER_STRING = "_ZN12_GLOBAL__N_113pointerStringEPKv"
ADMISSION = ("admittedBy", "interfaceHeadersCompared", "acceptedHeaders")
WORDS = ("bindReplacement", "releaseBinding", "open")
RANGE = 1 << 48
BRIDGE_NAME = module_interface.BRIDGE_NAME


def setUpModule() -> None:
    if not UNMODIFIED:
        raise unittest.SkipTest("RUNTIME_AGENT_UNMODIFIED_HOST names no host built before "
                                "the general patch_bind")
    fixture.setUpModule()


def tearDownModule() -> None:
    if UNMODIFIED:
        fixture.tearDownModule()




# Reports which of the newer module-ABI calls host_extensions.h finds.
EXTENSIONS_PROBE = r"""#include "agent/agent_abi.h"
#include "agent/host_extensions.h"
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
namespace {
void run(const RuntimeAgentHost* host)
{
    const QJsonObject found{{"patchBindSet", host_extensions::patchBindSet(host) != nullptr},
                            {"patchUnbindSet", host_extensions::patchUnbindSet(host) != nullptr},
                            {"patchBindSlot", host_extensions::patchBindSlot(host) != nullptr},
                            {"patchBindTrap", host_extensions::patchBindTrap(host) != nullptr}};
    const QByteArray json = QJsonDocument(found).toJson(QJsonDocument::Compact);
    host->complete_json(host->invocation_context, json.constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "extensions probe", &run,
                                     nullptr, "gui"};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""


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
        self.parse, self.next_id = fixture.tracer_targets(self.host, self.tracer)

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

    def release(self, module: str, outcome: str = "completed") -> dict:
        """snippet.release, waited for: the host answers the request before
        the release has run."""
        started = self.host.ok("snippet.release", moduleId=module, executor="gui", request={})
        finished = self.host.client.wait_for_operation(started["operationId"], timeout=20)
        self.assertEqual(finished["data"].get("outcome"), outcome, finished)
        return finished["data"]

    def admission(self, handle: str) -> list | None:
        """The three fields of a module's admission entry in the stash, or None."""
        try:
            entry = self.host.ok("stash.get", key=f"{BRIDGE_NAME}/admission/{handle}")
        except ProtocolError:
            return None
        written = json.loads(base64.b64decode(entry["base64"]))
        return [written[key] for key in ADMISSION]

    def decided_for(self, handle: str) -> str | None:
        """The path a module's admission entry was decided for, or None when
        the entry records none or there is no entry."""
        try:
            entry = self.host.ok("stash.get", key=f"{BRIDGE_NAME}/admission/{handle}")
        except ProtocolError:
            return None
        return json.loads(base64.b64decode(entry["base64"])).get("path")

    def admissions(self) -> dict[str, list | None]:
        return {module: self.admission(entry["handle"]) for module, entry in self.listed().items()}

    def all_ours(self, status: dict) -> bool:
        return all(status["selected"][word].get("ours") for word in WORDS)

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

    def test_the_check_writes_each_modules_admission_into_the_stash(self) -> None:
        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        before = self.listed()
        installed = self.host.run(bridge, {})
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        self.assertTrue(self.all_ours(installed), installed["selected"])
        self.assertEqual(installed["withoutAdmission"], [])
        opened = next(e for e in installed["entries"]
                      if e["symbol"] == OPEN)
        self.assertEqual(opened["installedUnder"]["provider"], "spin-and-drain", opened)

        # Loaded before the bridge: the host's own check let them in, the
        # tracer by its build-id stamp, the bridge without a comparison. Each
        # entry records the file it was decided for.
        self.assertEqual(self.admission(before[self.tracer]["handle"]), ["stamp", 0, []])
        self.assertEqual(self.admission(before[bridge]["handle"]), ["unchecked", 0, []])
        for module in (self.tracer, bridge):
            self.assertEqual(self.decided_for(before[module]["handle"]), before[module]["path"], module)

        # Loaded through the bridge's check, by its record.
        by_interface = self.host.ok("snippet.load", path=str(self.recorded("by-interface.so")))["moduleId"]
        by, compared, accepted = self.admission(self.listed()[by_interface]["handle"])
        self.assertEqual((by, accepted), ("interface", []))
        self.assertGreater(compared, 0)
        self.assertEqual(self.decided_for(self.listed()[by_interface]["handle"]),
                         self.listed()[by_interface]["path"])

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
        refused_before = self.host.run(bridge, {"action": "status"})["refusedByInterface"]
        with self.assertRaises(ProtocolError):
            self.host.ok("snippet.load", path=str(differing))
        self.assertEqual(self.host.run(bridge, {"action": "status"})["refusedByInterface"], refused_before + 1)
        self.host.run(bridge, {"action": "accept", "path": str(differing), "headers": [header]})
        accepted_id = self.host.ok("snippet.load", path=str(differing))["moduleId"]
        expected = module_interface.admits(record, own, [header])
        self.assertEqual(self.admission(self.listed()[accepted_id]["handle"]),
                         ["accepted", expected["compared"], [header]])

        # Without a record: passed to the host's own check, which compares the
        # build-id stamp.
        stripped = self.recorded("by-stamp.so")
        subprocess.run(["objcopy", "--remove-section", module_interface.SECTION, str(stripped)],
                       check=True)
        self.assertIsNone(module_interface.read(stripped))
        passed = self.host.run(bridge, {"action": "status"})["passedToHostCheck"]
        by_stamp = self.host.ok("snippet.load", path=str(stripped))["moduleId"]
        self.assertEqual(self.host.run(bridge, {"action": "status"})["passedToHostCheck"], passed + 1)
        self.assertEqual(self.admission(self.listed()[by_stamp]["handle"]), ["stamp", 0, []])

        # module.list stays as the old host writes it; the admission-report
        # module is what adds the fields.
        listed = self.listed()
        self.assertFalse(any("admittedBy" in entry for entry in listed.values()), listed)
        for module, entry in before.items():
            if module != bridge:
                self.assertEqual(listed[module], entry)

        # Released, the entries stay: they are true of the loaded modules.
        self.release(bridge)
        self.assertEqual(self.admission(listed[by_interface]["handle"])[0], "interface")
        with self.assertRaises(ProtocolError):
            self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)

    def test_the_admission_report_puts_the_verdicts_into_module_list(self) -> None:
        bridge, installed = self.install(BRIDGE)
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        by_interface = self.host.ok("snippet.load", path=str(self.recorded("by-interface.so")))["moduleId"]
        report = self.host.ok("snippet.load", path=str(self.copy(REPORT, "admission-report.so")))["moduleId"]
        before = self.listed()
        stored = self.admissions()
        self.assertTrue(all(stored.values()), stored)
        self.assertFalse(any("admittedBy" in entry for entry in before.values()), before)

        # Build 1b010c0c recorded no coverage, so the bind needs the operator's
        # acceptance, which the module asks for by name.
        started = self.host.ok("snippet.run", moduleId=report, executor="gui", request={})
        refused = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(refused["outcome"], "failed", refused)
        self.assertIn("acceptIncompleteCoverage", json.dumps(refused))
        answered = self.host.run(report, {"acceptIncompleteCoverage": True})
        self.assertTrue(answered["installed"], answered)
        describe = next(e for e in self.host.run(bridge, {"action": "status"})["entries"]
                        if e["symbol"] == DESCRIBE)
        self.assertEqual((describe["state"], describe["installedUnder"]["provider"]),
                         ("replacement", "spin-and-drain"), describe)

        # Every entry as the host writes it, and the three fields from the
        # stash; the report module itself was admitted by its record.
        listed = self.listed()
        for module, entry in listed.items():
            self.assertEqual([entry.get(key) for key in ADMISSION], self.admission(entry["handle"]), module)
            if module in before and module not in (report, bridge):
                self.assertEqual({k: v for k, v in entry.items() if k not in ADMISSION}, before[module])
        self.assertEqual(listed[report]["admittedBy"], "interface")
        self.assertEqual(listed[by_interface]["admittedBy"], "interface")
        self.assertEqual(listed[self.tracer]["admittedBy"], "stamp")
        counted = self.host.run(report, {"action": "status"})
        self.assertGreaterEqual(counted["entriesWithVerdict"], len(listed), counted)

        # agentctl's admission answer now comes from module.list.
        import agentctl
        answer = agentctl.admission_of(self.host.client, by_interface)
        self.assertEqual((answer["by"], answer["from"]), ("interface", "module.list"), answer)

        # Released, module.list is as the host writes it again, and the patch
        # service puts describe's own bytes back.
        self.release(report)
        self.assertFalse(any("admittedBy" in entry for entry in self.listed().values()))
        self.host.run(bridge, {"action": "release", "entry": DESCRIBE, "removeGateways": True})
        self.assertFalse(any(e["symbol"] == DESCRIBE
                             for e in self.host.run(bridge, {"action": "status"})["entries"]))

    def test_the_report_uses_an_entry_only_for_the_file_it_was_decided_for(self) -> None:
        bridge, installed = self.install(BRIDGE)
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        by_interface = self.host.ok("snippet.load", path=str(self.recorded("by-interface.so")))["moduleId"]
        report = self.host.ok("snippet.load", path=str(self.copy(REPORT, "admission-report.so")))["moduleId"]
        self.assertTrue(self.host.run(report, {"acceptIncompleteCoverage": True})["installed"])
        status = self.host.run(report, {"action": "status"})
        self.assertEqual(status["withoutVerdict"], [], status)
        self.assertEqual(status["verdictsWrittenByAnother"], [], status)
        # status reads module.list itself, and does not count what it read.
        again = self.host.run(report, {"action": "status"})
        self.assertEqual((again["entriesWithVerdict"], again["entriesWithoutVerdict"]),
                         (status["entriesWithVerdict"], status["entriesWithoutVerdict"]))

        # An entry decided for another file, as one stays when the loader gives
        # a closed module's handle to another file. The protocol's stash.drop
        # takes the bridge's entry out, and the tracer writes the other one.
        entry = self.listed()[by_interface]
        key = f"{BRIDGE_NAME}/admission/{entry['handle']}"
        self.host.ok("stash.drop", key=key)
        elsewhere = {"admittedBy": "interface", "interfaceHeadersCompared": 1, "acceptedHeaders": [],
                     "path": "/elsewhere/other.so"}
        written = self.host.run(self.tracer, {"action": "stashPut", "key": key,
                                              "base64": base64.b64encode(json.dumps(elsewhere).encode()).decode()})
        self.assertEqual(written["code"], 0, written)
        self.assertNotIn("admittedBy", self.listed()[by_interface])
        without = {m["id"]: m for m in self.host.run(report, {"action": "status"})["withoutVerdict"]}
        self.assertEqual(set(without), {by_interface}, without)
        self.assertEqual((without[by_interface]["handle"], without[by_interface]["path"]),
                         (entry["handle"], entry["path"]))
        self.assertIn("decided for /elsewhere/other.so", without[by_interface]["reason"])
        # The stash says who wrote it, and the reason names that module.
        self.assertIn(f"written by module {self.tracer} (patch tracer)", without[by_interface]["reason"])
        import agentctl
        self.assertIsNone(agentctl.admission_of(self.host.client, by_interface)["by"])

        # An entry without the file it was decided for, as generations before
        # 0f2686d wrote them, is not used either.
        self.host.ok("stash.drop", key=key)
        pathless = {key: value for key, value in elsewhere.items() if key != "path"}
        written = self.host.run(self.tracer, {"action": "stashPut", "key": key,
                                              "base64": base64.b64encode(json.dumps(pathless).encode()).decode()})
        self.assertEqual(written["code"], 0, written)
        self.assertNotIn("admittedBy", self.listed()[by_interface])
        without = {m["id"]: m for m in self.host.run(report, {"action": "status"})["withoutVerdict"]}
        self.assertEqual(set(without), {by_interface}, without)
        self.assertIn("written without the file it was decided for", without[by_interface]["reason"])

        # An entry another module wrote for the module's own file is used, and
        # status lists the module with that writer.
        self.host.ok("stash.drop", key=key)
        own_file = {**elsewhere, "path": entry["path"]}
        written = self.host.run(self.tracer, {"action": "stashPut", "key": key,
                                              "base64": base64.b64encode(json.dumps(own_file).encode()).decode()})
        self.assertEqual(written["code"], 0, written)
        self.assertEqual(self.listed()[by_interface]["admittedBy"], "interface")
        status = self.host.run(report, {"action": "status"})
        self.assertEqual(status["withoutVerdict"], [], status)
        self.assertEqual(status["verdictsWrittenByAnother"],
                         [{"id": by_interface, "handle": entry["handle"], "path": entry["path"],
                           "writerId": self.tracer, "writerName": "patch tracer"}], status)

        # Without an entry, the module is listed with that reason.
        self.host.ok("stash.drop", key=key)
        without = {m["id"]: m for m in self.host.run(report, {"action": "status"})["withoutVerdict"]}
        self.assertEqual(set(without), {by_interface}, without)
        self.assertIn("no admission entry for handle", without[by_interface]["reason"])

        # Released, module.list holds no fields, and status says why for each
        # module.
        self.release(report)
        without = {m["id"]: m for m in self.host.run(report, {"action": "status"})["withoutVerdict"]}
        self.assertEqual(set(without), set(self.listed()), without)
        self.assertIn("not installed", without[self.tracer]["reason"])

    def test_a_write_the_stash_refuses_is_listed_in_the_checks_status(self) -> None:
        first, installed = self.install(self.copy(BRIDGE, "first-bridge.so"))
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        self.assertEqual(installed["stashRefused"], [], installed)
        # The tracer's entry, written by the check at its install, is replaced
        # by one the tracer writes itself, decided for another file: the host
        # then lets only the tracer overwrite it.
        tracer = self.listed()[self.tracer]
        key = f"{BRIDGE_NAME}/admission/{tracer['handle']}"
        self.host.ok("stash.drop", key=key)
        elsewhere = {"admittedBy": "stamp", "interfaceHeadersCompared": 0, "acceptedHeaders": [],
                     "path": "/elsewhere/tracer.so"}
        written = self.host.run(self.tracer, {"action": "stashPut", "key": key,
                                              "base64": base64.b64encode(json.dumps(elsewhere).encode()).decode()})
        self.assertEqual(written["code"], 0, written)

        # A later generation's install decides that entry again, as one for
        # another file, and the stash refuses its write.
        later, taken = self.install(self.copy(BRIDGE, "later-bridge.so"))
        self.assertTrue(taken["tookOverOpen"], taken)
        self.assertEqual(taken["stashRefused"],
                         [{"handle": tracer["handle"], "path": tracer["path"], "code": -2,
                           "moduleId": self.tracer}], taken)
        self.assertEqual(json.loads(base64.b64decode(self.host.ok("stash.get", key=key)["base64"]))["path"],
                         "/elsewhere/tracer.so")
        self.assertEqual(self.host.run(later, {"action": "status"})["stashRefused"], taken["stashRefused"])

    @unittest.skipUnless(PATHLESS_PREDECESSOR, "RUNTIME_AGENT_PATHLESS_PREDECESSOR_BRIDGE names no bridge "
                                               "whose admission entries record no path")
    def test_a_later_generation_completes_entries_written_without_a_path(self) -> None:
        first, installed = self.install(self.copy(PATHLESS_PREDECESSOR, "pathless-bridge.so"))
        if not installed.get("moduleCheck"):
            self.skipTest(f"the earlier bridge was built without this host's record: {installed}")
        self.host.ok("snippet.load", path=str(self.recorded("through-pathless.so")))
        later = self.host.ok("snippet.load", path=str(self.copy(BRIDGE, "completing-bridge.so")))["moduleId"]
        listed = self.listed()
        verdicts = {module: self.admission(entry["handle"]) for module, entry in listed.items()}
        self.assertTrue(all(verdicts.values()), verdicts)
        self.assertTrue(all(self.decided_for(entry["handle"]) is None for entry in listed.values()))

        taken = self.host.run(later, {})
        self.assertTrue(taken["tookOverOpen"], taken)
        self.assertEqual(taken["bridgeBelow"]["moduleId"], first, taken)
        # Every entry the earlier generation wrote, its own and the later
        # one's included, now names the file it was decided for, with the
        # same verdict.
        self.assertEqual(taken["admissionsCompleted"], len(listed), taken)
        self.assertEqual(taken["withoutAdmission"], [], taken)
        for module, entry in listed.items():
            self.assertEqual(self.decided_for(entry["handle"]), entry["path"], module)
            self.assertEqual(self.admission(entry["handle"]), verdicts[module], module)

    def test_the_module_answers_describe_and_refuses_an_unknown_request(self) -> None:
        """The module conventions: describe is answered before anything else and
        installs nothing; a request that names an unknown action, or none and is
        not empty, is refused with the list of actions, where it used to run as
        an install."""
        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        self.assertEqual(self.host.run(bridge, {"describe": True}),
                         {"name": BRIDGE_NAME, "executor": "gui", "installed": False})
        status = self.host.run(bridge, {"action": "status"})
        self.assertEqual((status["redirected"], status["moduleCheck"]), (False, False), status)
        for request in ({"action": "nonesuch"}, {"symbols": []}):
            with self.subTest(request=request):
                started = self.host.ok("snippet.run", moduleId=bridge, executor="gui", request=request)
                refused = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
                self.assertEqual(refused["outcome"], "failed", refused)
                self.assertIn("install | status | check | release | accept", json.dumps(refused))
        self.assertFalse(self.host.run(bridge, {"action": "status"})["redirected"])
        # The install requests are as before, and describe then says installed.
        self.assertTrue(self.host.run(bridge, {"action": "install"})["redirected"])
        self.assertTrue(self.host.run(bridge, {"describe": True})["installed"])
        self.assertTrue(self.host.run(bridge, {})["redirected"])

    def test_the_module_offers_the_newer_calls_to_modules_of_this_host(self) -> None:
        """host_extensions.h: a module of a host built before patch_bind_set,
        patch_unbind_set, patch_bind_slot and patch_bind_trap gets them from the
        table the installed patch-service module publishes in the stash, and
        null again once that generation is released."""
        probe_source = self.directory / "extensions_probe.cpp"
        probe_source.write_text(EXTENSIONS_PROBE)
        probe_file = self.directory / "extensions_probe.so"
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
             str(probe_source), "--compile-db", str(BUILD / "compile_commands.json"),
             "--context", "snippets/inspect_cube.cpp", "--output", str(probe_file),
             "--host-binary", UNMODIFIED],
            check=True, stdout=subprocess.DEVNULL)
        probe = self.host.ok("snippet.load", path=str(probe_file))["moduleId"]
        none = {"patchBindSet": False, "patchUnbindSet": False, "patchBindSlot": False,
                "patchBindTrap": False}
        self.assertEqual(self.host.run(probe, {}), none)
        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        self.assertTrue(self.host.run(bridge, {"action": "install"})["redirected"])
        self.assertEqual(self.host.run(probe, {}), {name: True for name in none})
        self.release(bridge)
        self.assertEqual(self.host.run(probe, {}), none)

    def test_the_check_action_plans_without_writing(self) -> None:
        bridge, installed = self.install(BRIDGE)
        self.assertTrue(installed["redirected"], installed)
        entries = installed["entries"]
        refused = self.host.run(bridge, {"action": "check", "symbols": [POINTER_STRING]})["symbols"][0]
        self.assertEqual(refused["code"], -1, refused)
        offsets = re.findall(r"at offset (0x[0-9a-f]+)", refused["error"])
        self.assertGreaterEqual(len(offsets), 2, refused)
        answers = self.host.run(bridge, {"action": "check", "symbols": [
            DESCRIBE, {"symbol": POINTER_STRING, "offset": offsets[0]}, "_Z9nonesuchv"]})["symbols"]
        self.assertEqual((answers[0]["code"], answers[0]["redirect"], answers[0]["write"],
                          answers[0]["symbolTable"]),
                         (0, "relocated prologue", "spin-and-drain", ".dynsym"), answers[0])
        self.assertEqual((answers[1]["symbolTable"], answers[1]["offset"]), (".symtab", offsets[0]), answers[1])
        self.assertIn("symbolsReadBy", answers[1])
        self.assertIn("reason", answers[1]["coverage"])
        self.assertEqual(answers[2]["code"], -1, answers[2])
        self.assertIn("naming that module as the object", answers[2]["error"])
        self.assertEqual(self.host.run(bridge, {"action": "status"})["entries"], entries)

    def test_a_later_bridge_takes_over_from_this_one(self) -> None:
        first, installed = self.install(self.copy(BRIDGE, "first-bridge.so"))
        if not installed.get("moduleCheck"):
            self.skipTest(f"the bridge was built without this host's record: {installed}")
        through_first = self.host.ok("snippet.load", path=str(self.recorded("through-first.so")))["moduleId"]
        self.assertEqual(self.admission(self.listed()[through_first]["handle"])[0], "interface")

        later, taken = self.install(self.copy(BRIDGE, "later-bridge.so"))
        for flag in ("tookOverBind", "tookOverRelease", "tookOverOpen", "moduleCheck"):
            self.assertTrue(taken[flag], (flag, taken))
        self.assertTrue(self.all_ours(taken), taken["selected"])
        self.assertEqual(taken["firstBindingId"], str(2 * RANGE), taken)
        self.assertEqual(taken["bridgeBelow"]["moduleId"], first, taken)
        self.assertEqual(taken["bridgeBelow"]["firstBindingId"], str(RANGE), taken)
        # No code was written for any of the three: each is the earlier
        # bridge's gateway, taken over by one store.
        self.assertEqual(taken["entries"], [], taken)
        below = self.host.run(first, {"action": "status"})["selected"]
        for word in WORDS:
            self.assertEqual((below[word]["ours"], below[word]["module"]), (False, later), below)

        # The earlier bridge's check passed the later one to the host's.
        self.assertEqual(self.admission(self.listed()[later]["handle"]), ["unchecked", 0, []])
        through_later = self.host.ok("snippet.load", path=str(self.recorded("through-later.so")))["moduleId"]
        self.assertEqual(self.admission(self.listed()[through_later]["handle"])[0], "interface")
        self.assertEqual(self.host.run(later, {"action": "status"})["admittedByInterface"], 1)
        self.assertEqual(self.host.run(first, {"action": "status"})["admittedByInterface"], 1)

        # The earlier one refuses to be released while the later one's
        # functions are selected over its own.
        refused = self.release(first, outcome="failed")
        self.assertIn("release that module first", json.dumps(refused))

        # Ids from the later bridge's range, released through it.
        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.assertTrue(all(2 * RANGE <= int(i) < 3 * RANGE for i in bound["bindingIds"]), bound)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)
        self.host.run(later, {"action": "release", "entry": self.parse, "removeGateways": True})
        self.host.run(later, {"action": "release", "entry": self.next_id, "removeGateways": True})

        # Released, the earlier bridge's functions are selected again and it
        # decides loads with the record, which stays; every admission entry
        # stays.
        self.release(later)
        self.assertEqual(self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)["moduleId"], later)
        back = self.host.run(first, {"action": "status"})
        self.assertTrue(self.all_ours(back) and back["moduleCheck"], back["selected"])
        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.assertTrue(all(RANGE <= int(i) < 2 * RANGE for i in bound["bindingIds"]), bound)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)
        self.assertEqual(self.admission(self.listed()[through_later]["handle"])[0], "interface")
        again = self.host.ok("snippet.load", path=str(self.recorded("through-first-again.so")))["moduleId"]
        self.assertEqual(self.admission(self.listed()[again]["handle"])[0], "interface")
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
        before = self.listed()
        earliest_status = self.host.run(earliest, {"action": "status"})

        bridge, taken = self.install(self.copy(BRIDGE, "this-bridge.so"))
        for flag in ("tookOverBind", "tookOverRelease", "tookOverOpen", "moduleCheck"):
            self.assertTrue(taken[flag], (flag, taken))
        self.assertTrue(self.all_ours(taken), taken["selected"])
        # Three stores, no code write.
        self.assertEqual(taken["entries"], [], taken)
        self.assertEqual(taken["firstBindingId"], str(below_first + RANGE), taken)
        self.assertEqual(taken["bridgeBelow"]["moduleId"], checking, taken)
        # The checking bridge keeps its verdicts in its memory, not in the
        # stash, so the module it admitted by its record gets no entry, and the
        # install lists it.
        self.assertEqual(taken["withoutAdmission"], [through_checking], taken)

        # The host's verdict for every module the checking bridge did not decide.
        listed = self.listed()
        self.assertIsNone(self.admission(listed[through_checking]["handle"]))
        self.assertEqual(self.admission(listed[self.tracer]["handle"])[0], "stamp")
        for module in (earliest, checking, bridge):
            self.assertEqual(self.admission(listed[module]["handle"]), ["unchecked", 0, []], module)
        entries = self.admissions()
        self.assertTrue(all(entry for module, entry in entries.items() if module != through_checking), entries)
        for module, entry in before.items():
            if module not in (earliest, checking):
                self.assertEqual(listed[module], entry)

        # The checking bridge passed this bridge's own load to the host's
        # check, and decides nothing by record from now on.
        after_below = self.host.run(checking, {"action": "status"})
        self.assertEqual(after_below["passedToHostCheck"], admitted_below["passedToHostCheck"] + 1)
        through_this = self.host.ok("snippet.load", path=str(self.recorded("through-this.so")))["moduleId"]
        self.assertEqual(self.admission(self.listed()[through_this]["handle"])[0], "interface")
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
        self.host.run(bridge, {"action": "release", "entry": self.parse, "removeGateways": True})
        self.host.run(bridge, {"action": "release", "entry": self.next_id, "removeGateways": True})

        # Released: the checking bridge decides again, the host's record stays
        # in the stash as it was, and the earliest bridge answers as before.
        record = self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)
        self.release(bridge)
        below = self.host.run(checking, {"action": "status"})
        self.assertTrue(below["stillSelected"] and below["moduleCheck"], below)
        kept = self.host.ok("stash.get", key=module_interface.BRIDGE_RECORD_KEY)
        self.assertEqual((kept["moduleId"], kept["base64"]), (bridge, record["base64"]))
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
        self.assertTrue(installed["selected"]["bindReplacement"]["ours"]
                        and installed["selected"]["releaseBinding"]["ours"], installed["selected"])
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
            checked = self.directory / "checked-copy.so"
            checked.write_bytes(self.copy_of_tracer.read_bytes())
            loaded = self.host.ok("snippet.load", path=str(checked))["moduleId"]
            self.assertGreaterEqual(
                self.host.run(successor, {"action": "status"})["admittedByInterface"], 1)
            listed = self.listed()
            self.assertEqual(self.admission(listed[loaded]["handle"])[0], "interface")
            self.assertEqual(self.admission(listed[self.tracer]["handle"])[0], "stamp")
            self.assertEqual(self.admission(listed[earlier]["handle"])[0], "unchecked")

        # Releasing the successor hands the redirects back to the earlier bridge.
        self.release(successor)
        third = self.bind()
        self.assertEqual(third["code"], 0, third)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)


if __name__ == "__main__":
    unittest.main()
