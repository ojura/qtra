"""These tests put a printf and a counter into functions of the running host
that are not part of the cube's code, and take them out again.

The module tests/patch_tracer_module.cpp binds replacements for two of the
agent's own functions through patch_bind_set. RuntimeAgent::parseUnsignedInteger
parses the module id of every snippet.run, and ModuleRegistry::nextId returns
the id for each module that is loaded. Each replacement prints a line, counts
its call, and calls the original. The test watches the lines appear on the
host's standard error, checks that the functions still behave as before while
they are traced, releases the set, and checks that the lines stop and that the
functions still behave as before.

The host draws with OpenGL on a private display, so dozens of Mesa threads are
running with every signal blocked. The entry writes go through spin-and-drain
because it does not need to deliver a signal to those threads.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from agentctl import AgentClient, ProtocolError
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests

from compile_snippet import preset_tree  # noqa: E402
BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
BINARY = BUILD / "qt_runtime_cube"
TRACER = BUILD / "test_patch_tracer.so"
LOCAL_TARGET = BUILD / "test_local_target.so"
OTHER_MODULE = BUILD / "agent_snippet_protocol_probe.so"
# A host whose main program defines a local function, host_twin, in two of its
# translation units: tests/inline_fixture_host.cpp and tests/host_twin.cpp. The
# fixture defines both, so the test does not depend on whether the core's own
# sources happen to contain two local helpers with the same name.
FIXTURE_HOST = BUILD / "inline_fixture_host"
HOST_TWIN = "_ZN12_GLOBAL__N_19host_twinEi"

CAN_DRAW = can_draw()
DISPLAY = OwnDisplay()


def setUpModule() -> None:
    if os.environ.get("RUNTIME_AGENT_TEST_DISPLAY") == "host":
        return
    if DISPLAY.start() is None:
        raise unittest.SkipTest("no display of our own could be started")


def tearDownModule() -> None:
    DISPLAY.stop()


class Host:
    """Starts the host on a private socket and writes its standard error to a
    file."""

    def __init__(self, directory: Path, binary: Path = BINARY) -> None:
        missing = [str(p) for p in (binary, TRACER, OTHER_MODULE) if not p.exists()]
        if missing:
            raise AssertionError("this build did not produce " + ", ".join(missing))
        self.socket = directory / "agent.sock"
        self.log = directory / "host.log"
        environment = child_environment(DISPLAY)
        # glibc fills freed memory with a pattern, so a teardown that touches
        # freed memory fails in this test.
        environment["GLIBC_TUNABLES"] = "glibc.malloc.tcache_count=0:glibc.malloc.perturb=165"
        self._log = open(self.log, "w")
        # The host runs from a copy of the binary taken once per test process,
        # so every host of that binary started by this process runs the same
        # copy, even when the build relinks the file during the run.
        self.process = subprocess.Popen([str(host_for_tests(binary)), "--agent-socket", str(self.socket)],
                                        env=environment, stdout=self._log, stderr=self._log)
        deadline = time.monotonic() + 20
        while True:
            if self.process.poll() is not None:
                raise RuntimeError("the host exited before it accepted a connection")
            client = AgentClient(str(self.socket), timeout=20)
            try:
                client.connect()
                break
            except OSError:
                client.close()
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        self.client = client
        self.client.subscribe(["operation.", "patch."])

    def ok(self, command: str, **params: object) -> object:
        return self.client.request(command, params)

    def run(self, module: str, request: dict) -> dict:
        started = self.ok("snippet.run", moduleId=module, executor="gui", request=request)
        finished = self.client.wait_for_operation(started["operationId"], timeout=20)
        data = finished["data"]
        if data.get("outcome") != "completed":
            raise AssertionError(f"the module failed: {data}")
        return data["result"]

    def traced_lines(self) -> list[str]:
        self._log.flush()
        return [line for line in self.log.read_text(errors="replace").splitlines()
                if line.startswith("[patch tracer]")]

    def entry(self, symbol: str) -> dict:
        for item in self.ok("patch.entries"):
            if item["symbol"] == symbol:
                return item
        return {}

    def close(self) -> None:
        self.client.close()
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(10)
        self._log.close()


def tracer_targets(host: Host, tracer: str) -> tuple[str, str]:
    """Returns the symbols of the two functions traced by the tracer's "bind"
    action (parseUnsignedInteger and ModuleRegistry::nextId), as the tracer
    reports them in its status answer."""
    targets = host.run(tracer, {"action": "status"})["targets"]
    return targets["parse"], targets["nextId"]


@unittest.skipUnless(CAN_DRAW, "no display can be had on this machine")
class PatchAnyFunction(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        self.tracer = self.host.ok("snippet.load", path=str(TRACER))["moduleId"]
        self.parse, self.next_id = tracer_targets(self.host, self.tracer)

    def wait_for_lines(self, more_than: int, pattern: str) -> list[str]:
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            lines = [line for line in self.host.traced_lines() if pattern in line]
            if len(lines) > more_than:
                return lines
            time.sleep(0.05)
        return [line for line in self.host.traced_lines() if pattern in line]

    def test_a_printf_goes_in_and_comes_out(self) -> None:
        before = self.host.run(self.tracer, {"action": "status"})
        self.assertEqual(before["parseCalls"], 0)
        self.assertEqual(self.host.traced_lines(), [])

        bound = self.host.run(self.tracer, {"action": "bind"})
        self.assertEqual(bound["code"], 0, bound)
        self.assertEqual(len(bound["bindingIds"]), 2)

        for symbol in (self.parse, self.next_id):
            entry = self.host.entry(symbol)
            self.assertEqual(entry["state"], "replacement", entry)
            self.assertEqual(entry["installedUnder"]["provider"], "spin-and-drain")
            self.assertEqual(entry["installedUnder"]["basis"], "drained")
            # The build analysed every function, and these two were not inlined.
            self.assertEqual(entry["coverage"]["coverage"], "complete", entry["coverage"])

        # snippet.run parses its module id, and loading a module takes the
        # module's id from nextId.
        traced = self.host.run(self.tracer, {"action": "status"})
        self.assertGreater(traced["parseCalls"], 0)
        self.host.ok("snippet.load", path=str(OTHER_MODULE))
        parsed = self.wait_for_lines(0, "parseUnsignedInteger")
        numbered = self.wait_for_lines(0, "ModuleRegistry::nextId")
        self.assertTrue(parsed, self.host.traced_lines())
        self.assertTrue(numbered, self.host.traced_lines())

        # While it is traced, the parser still works: snippet.run refuses a bad
        # id, and the status request above ran with a good one.
        with self.assertRaises(ProtocolError):
            self.host.ok("snippet.run", moduleId="not a number", executor="gui", request={})
        self.assertTrue(self.wait_for_lines(len(parsed), "-> refused"))

        released = self.host.run(self.tracer, {"action": "unbind"})
        self.assertEqual(released["code"], 0, released)
        for symbol in (self.parse, self.next_id):
            entry = self.host.entry(symbol)
            self.assertEqual(entry["state"], "original", entry)
            self.assertEqual(entry["liveBindings"], 0)

        lines = len(self.host.traced_lines())
        after = self.host.run(self.tracer, {"action": "status"})
        again = self.host.run(self.tracer, {"action": "status"})
        self.assertEqual(after["parseCalls"], again["parseCalls"])
        with self.assertRaises(ProtocolError):
            self.host.ok("snippet.run", moduleId="not a number", executor="gui", request={})
        loaded = self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_bind_probe.so"))
        self.assertTrue(loaded["moduleId"].isdigit())
        time.sleep(0.3)
        self.assertEqual(len(self.host.traced_lines()), lines,
                         "a released replacement still printed")

    def test_an_operator_releases_bindings_their_module_keeps(self) -> None:
        """An operator's patch.release takes out a module's bindings, by binding
        id and by entry, without a call from the module."""
        bound = self.host.run(self.tracer, {"action": "bind"})
        self.assertEqual(bound["code"], 0, bound)
        listed = self.host.entry(self.parse)
        self.assertEqual([b["id"] for b in listed["bindings"]], [bound["bindingIds"][0]])

        released = self.host.ok("patch.release", bindingIds=bound["bindingIds"])
        self.assertEqual(sorted(released["released"]), sorted(bound["bindingIds"]))
        for symbol in (self.parse, self.next_id):
            self.assertEqual(self.host.entry(symbol)["state"], "original")
        counted = self.host.run(self.tracer, {"action": "status"})["parseCalls"]
        self.assertEqual(self.host.run(self.tracer, {"action": "status"})["parseCalls"], counted)

        # patch.release checks every member first, so a release of a list with
        # one id that is not live leaves every binding in place.
        again = self.host.run(self.tracer, {"action": "bind"})
        with self.assertRaises(ProtocolError):
            self.host.ok("patch.release", bindingIds=[again["bindingIds"][0], "999999"])
        self.assertEqual(self.host.entry(self.parse)["state"], "replacement")

        # A release by entry with removeGateways also takes the gateway out:
        # the function's original bytes are back, and it behaves as before.
        self.host.ok("patch.release", entry=self.parse, removeGateways=True)
        self.assertEqual(self.host.entry(self.parse), {})
        with self.assertRaises(ProtocolError):
            self.host.ok("snippet.run", moduleId="not a number", executor="gui", request={})
        self.host.run(self.tracer, {"action": "status"})
        self.assertEqual(self.host.ok("event.history", prefixes=["patch.released"])[-1]["event"],
                         "patch.released")

    def test_a_set_with_a_refused_member_binds_nothing(self) -> None:
        refused = self.host.run(self.tracer, {"action": "bind", "withRefused": True})
        self.assertEqual(refused["code"], -3, refused)
        self.assertEqual(refused["failedIndex"], 2)
        events = self.host.ok("event.history", prefixes=["patch.bindRefused"])
        self.assertIn("one byte long", events[-1]["data"]["error"])

        for symbol in (self.parse, self.next_id):
            entry = self.host.entry(symbol)
            # An earlier member of the set may have a gateway installed, and
            # that gateway selects the original.
            self.assertNotEqual(entry.get("state"), "replacement", entry)
        self.host.run(self.tracer, {"action": "status"})
        self.host.ok("snippet.load", path=str(OTHER_MODULE))
        time.sleep(0.3)
        self.assertEqual(self.host.traced_lines(), [])


@unittest.skipUnless(CAN_DRAW, "no display can be had on this machine")
class LocalFunctions(unittest.TestCase):
    """The tests find static functions of a loaded module in its .symtab by
    name and offset, bind them, count their calls and release them. These
    functions are not in the module's dynamic symbol table."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.host = Host(self.directory)
        self.addCleanup(self.host.close)
        self.tracer = self.host.ok("snippet.load", path=str(TRACER))["moduleId"]
        self.target = self.host.ok("snippet.load", path=str(LOCAL_TARGET))["moduleId"]

    def count(self, slot: int, symbol: str, **where: object) -> dict:
        return self.host.run(self.tracer, {"action": "count", "slot": slot, "symbol": symbol,
                                           "object": str(LOCAL_TARGET), "acceptIncomplete": True, **where})

    def calls(self, slot: int) -> int:
        return int(self.host.run(self.tracer, {"action": "status"})["slots"][slot]["calls"])

    def test_a_static_function_of_a_module_is_bound_counted_and_released(self) -> None:
        checked = self.host.ok("patch.check", symbols=[{"symbol": "local_hidden_step",
                                                        "object": str(LOCAL_TARGET)}])[0]
        self.assertEqual((checked["code"], checked["symbolTable"]), (0, ".symtab"), checked)
        self.assertEqual(checked["object"], str(LOCAL_TARGET.resolve()), checked)
        self.assertIn(checked["symbolsReadBy"], ("map_files", "path"), checked)

        own_bytes = self.host.run(self.tracer, {"action": "bytes", "symbol": "local_hidden_step",
                                                "object": str(LOCAL_TARGET), "count": 16})["bytes"]
        bound = self.count(0, "local_hidden_step")
        self.assertEqual(bound["code"], 0, bound)
        gateway = self.host.run(self.tracer, {"action": "bytes", "symbol": "local_hidden_step",
                                              "object": str(LOCAL_TARGET), "count": 2})["bytes"]
        self.assertEqual(gateway, "ff25", "the entry begins with the relocated gateway's jump")
        self.assertEqual(bound["slots"][0]["symbolTable"], ".symtab", bound)
        entry = self.host.entry("local_hidden_step")
        self.assertEqual((entry["state"], entry["symbolTable"]), ("replacement", ".symtab"), entry)
        self.assertEqual(entry["installedUnder"]["provider"], "spin-and-drain", entry)
        # The module does not have a coverage manifest for its build id, so the
        # coverage reason contains the build id.
        self.assertIn(entry["objectBuildId"], entry["coverage"]["reason"], entry["coverage"])

        steps = sum((x * 37 + 11) // 5 * 3 + 1 for x in range(4))
        answered = self.host.run(self.target, {"calls": 4})
        self.assertEqual(answered["steps"], steps, answered)
        self.assertEqual(self.calls(0), 4)

        released = self.host.ok("patch.release", entry="local_hidden_step", object=str(LOCAL_TARGET),
                                removeGateways=True)
        self.assertEqual(released["released"], [bound["slots"][0]["bindingId"]], released)
        self.assertEqual(self.host.entry("local_hidden_step"), {})
        self.assertEqual(self.host.run(self.tracer, {"action": "bytes", "symbol": "local_hidden_step",
                                                     "object": str(LOCAL_TARGET), "count": 16})["bytes"],
                         own_bytes, "removeGateways put the function's own bytes back")
        self.assertEqual(self.host.run(self.target, {"calls": 4})["steps"], steps)
        self.assertEqual(self.calls(0), 4, "a released replacement still counted")

    def test_a_local_name_two_units_use_is_bound_by_its_offset(self) -> None:
        refused = self.count(1, "local_twin")
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("2 functions are called local_twin", refused["error"])
        offsets = re.findall(r"local_twin at offset (0x[0-9a-f]+)", refused["error"])
        self.assertEqual(len(offsets), 2, refused["error"])

        # For 1, one of the two local_twin functions returns 104 and the other
        # 204. Bind each in turn and check that only the calls in its own
        # translation unit are counted.
        answered = {}
        for offset in offsets:
            bound = self.count(1, "local_twin", offset=offset)
            self.assertEqual(bound["code"], 0, bound)
            self.assertEqual(bound["slots"][1]["offset"], offset, bound)
            ran = self.host.run(self.target, {"calls": 0})
            self.assertEqual((ran["twin"], ran["secondTwin"]), (104, 204), ran)
            answered[offset] = self.calls(1)
            self.assertEqual(self.host.run(self.tracer, {"action": "uncount", "slot": 1})["code"], 0)
            self.host.ok("patch.release", entry="local_twin", object=str(LOCAL_TARGET), offset=offset,
                         removeGateways=True)
        self.assertEqual(sorted(answered.values()), [1, 1], answered)

    def test_an_address_inside_a_function_is_refused(self) -> None:
        checked = self.host.ok("patch.check", symbols=[{"symbol": "local_hidden_step",
                                                        "object": str(LOCAL_TARGET)}])[0]
        middle = hex(int(checked["entry"], 16) + 1)
        refused = self.host.run(self.tracer, {"action": "count", "slot": 0, "symbol": middle})
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("inside 'local_hidden_step'", refused["error"])
        self.assertIn("0x1 bytes past its entry", refused["error"])
        self.assertEqual(self.host.entry("local_hidden_step"), {})

    def test_a_stripped_module_is_refused_with_the_reason(self) -> None:
        stripped = self.directory / "stripped-local-target.so"
        shutil.copyfile(LOCAL_TARGET, stripped)
        subprocess.run(["objcopy", "--strip-all", str(stripped)], check=True)
        # Stripping also removed the interface record, so the host loads the
        # module only with acceptUnchecked, without comparing interfaces.
        self.host.ok("snippet.load", path=str(stripped), acceptUnchecked=True)
        refused = self.host.run(self.tracer, {"action": "count", "slot": 0, "symbol": "local_hidden_step",
                                              "object": str(stripped)})
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("has no .symtab", refused["error"])
        self.assertIn("without stripping", refused["error"])
        checked = self.host.ok("patch.check", symbols=[{"symbol": "local_hidden_step",
                                                        "object": str(stripped)}])[0]
        self.assertIn("has no .symtab", checked["error"], checked)

    def test_a_stripped_module_uses_only_a_matching_separate_symbol_table(self) -> None:
        stripped = self.directory / "with-debuglink.so"
        companion = stripped.with_suffix(".debug")
        subprocess.run(["objcopy", "--only-keep-debug", str(LOCAL_TARGET), str(companion)], check=True)
        subprocess.run(["objcopy", "--strip-all", f"--add-gnu-debuglink={companion}",
                        str(LOCAL_TARGET), str(stripped)], check=True)
        good = companion.read_bytes()
        companion.unlink()
        self.host.ok("snippet.load", path=str(stripped), acceptUnchecked=True)

        def check(name: str, path: Path = stripped, **request: str) -> dict:
            return self.host.ok("patch.check", symbols=[{"symbol": name, "object": str(path), **request}])[0]

        original = check("local_hidden_step", LOCAL_TARGET)
        build_id = original["objectBuildId"]
        missing = check("local_hidden_step")["error"]
        self.assertIn(f"/usr/lib/debug/.build-id/{build_id[:2]}/{build_id[2:]}.debug", missing)
        self.assertIn(str(companion), missing)
        self.assertIn(str(self.directory / ".debug" / companion.name), missing)

        subprocess.run(["objcopy", "--only-keep-debug", str(OTHER_MODULE), str(companion)], check=True)
        self.assertIn(f"{companion}: build ID mismatch", check("local_hidden_step")["error"])
        companion.write_bytes(good + b"x")
        self.assertIn(f"{companion}: GNU debuglink CRC mismatch", check("local_hidden_step")["error"])

        # A companion file that sits beside the module and fails the CRC check
        # does not stop the host from using the valid copy in .debug/.
        valid = self.directory / ".debug" / companion.name
        valid.parent.mkdir()
        valid.write_bytes(good)
        checked = check("local_hidden_step")
        self.assertEqual(checked["code"], 0, checked)
        self.assertEqual(checked["symbolTable"], ".symtab", checked)
        self.assertEqual(checked["symbolsReadBy"], f"debuglink debug file {valid}", checked)
        self.assertEqual(checked["object"], str(stripped), checked)
        self.assertEqual(checked["objectBuildId"], build_id, checked)
        self.assertEqual(checked["offset"], original["offset"], checked)
        self.assertNotEqual(checked["entry"], original["entry"], checked)
        resolved = self.host.ok("symbol.resolve", name="local_hidden_step", object=str(stripped))
        self.assertEqual(resolved["address"], checked["entry"])

        # The companion's symbol table contains both local functions called
        # local_twin.
        ambiguity = check("local_twin")["error"]
        self.assertIn("2 functions are called local_twin", ambiguity)
        offsets = re.findall(r"local_twin at offset (0x[0-9a-f]+)", ambiguity)
        self.assertEqual(len(set(offsets)), 2, ambiguity)
        for offset in offsets:
            chosen = check("local_twin", offset=offset)
            self.assertEqual(chosen["code"], 0, chosen)
            self.assertEqual(chosen["offset"], offset, chosen)
            self.assertEqual(int(chosen["entry"], 16) - int(offset, 16),
                             int(checked["entry"], 16) - int(checked["offset"], 16))

    def test_every_reader_names_a_function_by_one_rule(self) -> None:
        """patch.check, symbol.resolve, patch.release and the tracer all read a
        request's {symbol, object, offset} with parseFunctionRequest
        (src/agent/elf_object.h). So each of them accepts an address inside the
        object as "object", and each refuses an offset that is not a number with
        the same message."""
        resolved = self.host.ok("symbol.resolve", name="local_hidden_step", object=str(LOCAL_TARGET))
        inside = resolved["address"]
        checked = self.host.ok("patch.check", symbols=[{"symbol": "local_hidden_step", "object": inside}])[0]
        self.assertEqual((checked["code"], checked["entry"]), (0, inside), checked)
        # patch.check reports the build's coverage decision next to the
        # planner's result.
        self.assertIn("reason", checked["coverage"], checked)

        bound = self.count(0, "local_hidden_step", object=inside)
        self.assertEqual((bound["code"], bound["slots"][0]["entry"]), (0, inside), bound)
        self.assertEqual(self.host.run(self.tracer, {"action": "uncount", "slot": 0})["code"], 0)

        # Each reader refuses an offset that is not a number before it looks the
        # name up. Every request below uses local_twin, defined twice in the
        # module, so a reader that looked the name up first would answer with
        # the error about two functions with that name.
        words = "offset 0xzz is not a number"
        refused = self.host.ok("patch.check", symbols=[{"symbol": "local_twin", "offset": "0xzz"}])[0]
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn(words, refused["error"])
        with self.assertRaises(ProtocolError) as resolve:
            self.host.ok("symbol.resolve", name="local_twin", offset="0xzz")
        self.assertIn(words, str(resolve.exception))
        with self.assertRaises(ProtocolError) as release:
            self.host.ok("patch.release", entry="local_twin", offset="0xzz")
        self.assertIn(words, str(release.exception))
        counted = self.count(1, "local_twin", offset="0xzz")
        self.assertEqual(counted["code"], -1, counted)
        self.assertIn(words, counted["error"])


@unittest.skipUnless(CAN_DRAW, "no display can be had on this machine")
class TrapAndSlotBindings(unittest.TestCase):
    """In these tests, a module calls patch_bind_trap and patch_bind_slot. The
    tracer binds its counting thunks at the local target's assembly functions
    and at a slot of the local target's own global offset table
    (tests/local_target_module.cpp). Each assembly function opens with a
    one-byte push, so the jump redirect refuses it."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        self.tracer = self.host.ok("snippet.load", path=str(TRACER))["moduleId"]
        self.target = self.host.ok("snippet.load", path=str(LOCAL_TARGET))["moduleId"]

    def trap(self, slot: int, symbol: str, **fields: object) -> dict:
        return self.host.run(self.tracer, {"action": "trap", "slot": slot, "symbol": symbol,
                                           "object": str(LOCAL_TARGET), "acceptIncomplete": True,
                                           **fields})

    def refusal(self) -> str:
        return self.host.ok("event.history", prefixes=["patch.bindRefused"])[-1]["data"]["reason"]

    def bytes_of(self, symbol: str, count: int = 8) -> str:
        return self.host.run(self.tracer, {"action": "bytes", "symbol": symbol,
                                           "object": str(LOCAL_TARGET), "count": count})["bytes"]

    def calls(self, slot: int) -> int:
        return int(self.host.run(self.tracer, {"action": "status"})["slots"][slot]["calls"])

    def release_trap(self, slot: int, symbol: str) -> None:
        self.assertEqual(self.host.run(self.tracer, {"action": "uncount", "slot": slot})["code"], 0)
        self.host.ok("patch.release", entry=symbol, object=str(LOCAL_TARGET), removeGateways=True)

    def test_a_trap_bind_waits_for_the_statement_while_a_thread_blocks_sigtrap(self) -> None:
        blocker = self.host.run(self.target, {"blocker": "start"})["blockerTid"]
        self.addCleanup(self.host.run, self.target, {"blocker": "stop"})
        own = self.bytes_of("local_trap_one_byte")

        refused = self.trap(0, "local_trap_one_byte")
        self.assertEqual(refused["code"], -1, refused)
        reason = self.refusal()
        self.assertIn(f"{blocker} (sigtrap-block)", reason)
        self.assertIn("RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD", reason)
        self.assertEqual(self.bytes_of("local_trap_one_byte"), own, "a refused bind wrote nothing")

        bound = self.trap(0, "local_trap_one_byte", enteredOnlyOnBindingThread=True)
        self.assertEqual(bound["code"], 0, bound)
        # The caller's statement (enteredOnlyOnBindingThread) is about the
        # thread that ran the bind. That is the agent's thread, and unlike the
        # blocker, it does not block SIGTRAP.
        self.assertEqual({key: bound["thread"][key] for key in ("executor", "onTheAgentsThread", "blocksSigtrap")},
                         {"executor": "gui", "onTheAgentsThread": True, "blocksSigtrap": False}, bound)
        self.assertNotEqual(bound["thread"]["threadId"], str(blocker))
        self.assertEqual(self.host.run(self.tracer, {"action": "status"})["thread"]["threadId"],
                         bound["thread"]["threadId"])
        self.assertEqual(self.bytes_of("local_trap_one_byte", 1), "cc")
        entry = self.host.entry("local_trap_one_byte")
        self.assertEqual((entry["kind"], entry["state"]), ("trap", "replacement"), entry)
        self.assertEqual(entry["installedOn"]["basis"], "the caller's statement", entry)
        self.assertIn(blocker, [thread["tid"] for thread in entry["installedOn"]["threadsBlockingSigtrap"]])
        self.assertEqual(entry["sigtrapAction"], "gateways", entry)
        self.assertNotIn("callOutcome", entry)

        # The target's run function calls local_trap_one_byte on the thread
        # that made the bind.
        answered = self.host.run(self.target, {"oneByteCalls": 3})
        self.assertEqual(answered["oneByte"], sum(x + 5 for x in range(3)))
        self.assertEqual(self.calls(0), 3)
        self.assertEqual(self.host.entry("local_trap_one_byte")["trapsTaken"], 3)

        self.release_trap(0, "local_trap_one_byte")
        self.assertEqual(self.host.entry("local_trap_one_byte"), {})
        self.assertEqual(self.bytes_of("local_trap_one_byte"), own, "the byte is back")
        self.assertEqual(self.host.run(self.target, {"oneByteCalls": 3})["oneByte"], 18)
        self.assertEqual(self.calls(0), 3, "a released trap still counted")

    def test_each_trap_site_counts_its_own_traps(self) -> None:
        for slot, symbol in ((0, "local_trap_one_byte"), (1, "local_trap_indirect")):
            bound = self.trap(slot, symbol, enteredOnlyOnBindingThread=True, acceptIndirectJumps=True)
            self.assertEqual(bound["code"], 0, bound)
        before = self.host.ok("hello")["trapGateways"]
        self.host.run(self.target, {"oneByteCalls": 3, "indirectCalls": 1})
        self.assertEqual(self.host.entry("local_trap_one_byte")["trapsTaken"], 3)
        self.assertEqual(self.host.entry("local_trap_indirect")["trapsTaken"], 1)
        after = self.host.ok("hello")["trapGateways"]
        self.assertEqual(after["trapsTaken"], before["trapsTaken"] + 4, (before, after))
        self.assertEqual((after["sites"], after["handlerInstalled"], after["sigtrapAction"]),
                         (before["sites"], True, "gateways"), after)
        for slot, symbol in ((0, "local_trap_one_byte"), (1, "local_trap_indirect")):
            self.release_trap(slot, symbol)

    def test_a_body_that_jumps_back_to_the_first_instruction_is_refused(self) -> None:
        own = self.bytes_of("local_trap_loop")
        refused = self.trap(0, "local_trap_loop", enteredOnlyOnBindingThread=True)
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("jumps back to the first instruction", self.refusal())
        self.assertEqual(self.bytes_of("local_trap_loop"), own)
        self.assertEqual(self.host.entry("local_trap_loop"), {})

    def test_an_indirect_jump_in_the_body_needs_the_callers_acceptance(self) -> None:
        own = self.bytes_of("local_trap_indirect")
        refused = self.trap(1, "local_trap_indirect", enteredOnlyOnBindingThread=True)
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS", self.refusal())
        self.assertEqual(self.bytes_of("local_trap_indirect"), own)

        bound = self.trap(1, "local_trap_indirect", enteredOnlyOnBindingThread=True,
                          acceptIndirectJumps=True)
        self.assertEqual(bound["code"], 0, bound)
        entry = self.host.entry("local_trap_indirect")
        self.assertEqual(entry["installedOn"]["indirectJumpsAccepted"], 1, entry)
        self.assertEqual(self.host.run(self.target, {"indirectCalls": 2})["indirect"], 3 + 4)
        self.assertEqual(self.calls(1), 2)
        self.release_trap(1, "local_trap_indirect")
        self.assertEqual(self.bytes_of("local_trap_indirect"), own)

    def test_a_slot_of_the_targets_own_table_counts_only_its_calls(self) -> None:
        symbol = "_ZNK13QJsonDocument6toJsonENS_10JsonFormatE"
        bound = self.host.run(self.tracer, {"action": "slot", "slot": 0, "caller": LOCAL_TARGET.name,
                                            "symbol": symbol})
        self.assertEqual(bound["code"], 0, bound)
        listed = [item for item in self.host.ok("patch.entries")
                  if item.get("kind") == "slot" and item["symbol"] == symbol]
        self.assertEqual(len(listed), 1, listed)
        self.assertNotEqual(listed[0]["selected"], listed[0]["original"], listed[0])
        self.assertEqual(listed[0]["selectedBinding"], bound["slots"][0]["bindingId"], listed[0])
        # The binding's original is the function, and its previous is the
        # displaced destination. While this is the only binding on the slot,
        # previous is the function too.
        self.assertEqual(bound["slots"][0]["original"], listed[0]["original"], bound)
        self.assertEqual(bound["slots"][0]["previous"], listed[0]["original"], bound)

        # Every run of the target calls toJson once through that slot. The
        # tracer serializes its own answers with toJson through its own table,
        # so those calls are not counted.
        for _ in range(3):
            self.host.run(self.target, {"calls": 0})
        self.assertEqual(self.calls(0), 3)

        self.assertEqual(self.host.run(self.tracer, {"action": "uncount", "slot": 0})["code"], 0)
        self.assertEqual([item for item in self.host.ok("patch.entries")
                          if item.get("kind") == "slot" and item["symbol"] == symbol
                          and item["liveBindings"] > 0], [])
        self.host.run(self.target, {"calls": 0})
        self.assertEqual(self.calls(0), 3, "a released slot still counted")

    def test_atomic_mixed_release_refuses_but_checked_release_succeeds(self) -> None:
        symbol = "_ZNK13QJsonDocument6toJsonENS_10JsonFormatE"
        slot = self.host.run(self.tracer, {"action": "slot", "slot": 0, "caller": LOCAL_TARGET.name,
                                           "symbol": symbol})
        trap = self.trap(1, "local_trap_indirect", enteredOnlyOnBindingThread=True, acceptIndirectJumps=True)
        self.assertEqual((slot["code"], trap["code"]), (0, 0))
        binding_ids = [slot["slots"][0]["bindingId"], trap["slots"][1]["bindingId"]]
        before = self.host.ok("patch.entries")
        with self.assertRaisesRegex(ProtocolError, "raw GOT slot"):
            self.host.ok("patch.release", bindingIds=binding_ids, atomic=True)
        self.assertEqual(self.host.ok("patch.entries"), before)
        self.assertEqual(self.host.ok("patch.release", bindingIds=binding_ids)["released"], binding_ids)
        self.host.run(self.target, {"indirectCalls": 2})
        self.assertEqual((self.calls(0), self.calls(1)), (0, 0))

    def test_a_host_callback_is_reached_through_the_word_that_holds_its_address(self) -> None:
        """The host copies each callback's address from a word of its own global
        offset table into every invocation's struct (runSnippet). Redirecting
        that word, "&name" in the main executable, is a single store to a data
        word, and it reaches the callback for every invocation that starts
        afterwards."""
        symbol = self.host.run(self.tracer, {"action": "status"})["targets"]["clock"]
        bound = self.host.run(self.tracer, {"action": "slot", "slot": 0, "caller": "",
                                            "symbol": "&" + symbol})
        self.assertEqual(bound["code"], 0, bound)
        listed = [item for item in self.host.ok("patch.entries")
                  if item.get("kind") == "slot" and item["symbol"] == symbol]
        self.assertEqual(len(listed), 1, listed)
        self.assertEqual(listed[0]["callKind"], "a word holding the function's address", listed[0])
        self.assertNotEqual(listed[0]["selected"], listed[0]["original"], listed[0])

        self.host.run(self.target, {"clockCalls": 3})
        self.assertEqual(self.calls(0), 3)
        self.assertEqual(self.host.run(self.tracer, {"action": "uncount", "slot": 0})["code"], 0)
        self.host.run(self.target, {"clockCalls": 3})
        self.assertEqual(self.calls(0), 3, "a released word still reached the tracer")


@unittest.skipUnless(CAN_DRAW, "no display can be had on this machine")
class MainProgramLocalNames(unittest.TestCase):
    """These tests read the main program's own .symtab in the fixture host. The
    fixture host defines host_twin in two translation units, so that local name
    is ambiguous in its .symtab."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name), FIXTURE_HOST)
        self.addCleanup(self.host.close)

    def test_a_local_name_the_main_program_has_twice_is_named_by_offset(self) -> None:
        name = HOST_TWIN
        refused = self.host.ok("patch.check", symbols=[name])[0]
        self.assertEqual(refused["code"], -1, refused)
        offsets = re.findall(r"at offset (0x[0-9a-f]+)", refused["error"])
        self.assertEqual(len(offsets), 2, refused["error"])
        for offset in offsets:
            checked = self.host.ok("patch.check", symbols=[{"symbol": name, "offset": offset}])[0]
            self.assertEqual((checked["symbol"], checked["symbolTable"], checked["offset"]),
                             (name, ".symtab", offset), checked)
            self.assertIn(checked["symbolsReadBy"], ("map_files", "exe"), checked)
            resolved = self.host.ok("symbol.resolve", name=name, offset=offset)
            self.assertEqual(resolved["address"], checked["entry"], resolved)


    def test_a_stripped_main_program_uses_the_mapped_file_after_its_path_is_replaced(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        folder = Path(directory.name)
        stripped = folder / "stripped-host"
        companion = folder / "stripped-host.debug"
        subprocess.run(["objcopy", "--only-keep-debug", str(FIXTURE_HOST), str(companion)], check=True)
        subprocess.run(["objcopy", "--strip-all", "--keep-section=.qtra_interface",
                        f"--add-gnu-debuglink={companion}", str(FIXTURE_HOST), str(stripped)], check=True)
        snapshot = host_for_tests(stripped)
        debug_file = snapshot.with_name(companion.name)
        shutil.copyfile(companion, debug_file)
        host = Host(folder, stripped)
        self.addCleanup(host.close)

        replacement = snapshot.with_name("replacement")
        shutil.copyfile(BINARY, replacement)
        replacement.replace(snapshot)

        original = self.host.ok("patch.check", symbols=[HOST_TWIN])[0]
        offsets = re.findall(r"at offset (0x[0-9a-f]+)", original["error"])
        self.assertEqual(len(offsets), 2, original)
        for offset in offsets:
            request = {"symbol": HOST_TWIN, "offset": offset}
            expected = self.host.ok("patch.check", symbols=[request])[0]
            found = host.ok("patch.check", symbols=[request])[0]
            self.assertEqual(found["object"], f"{snapshot} (deleted)", found)
            self.assertEqual(found["objectBuildId"], expected["objectBuildId"], found)
            self.assertEqual((found["symbolTable"], found["offset"]), (".symtab", offset), found)
            self.assertEqual(found["symbolsReadBy"], f"debuglink debug file {debug_file}", found)
            resolved = host.ok("symbol.resolve", name=HOST_TWIN, offset=offset)
            self.assertEqual(resolved["address"], found["entry"], found)


if __name__ == "__main__":
    unittest.main()
