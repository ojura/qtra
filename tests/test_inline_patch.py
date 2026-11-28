"""Tests for putting a printf, a counter or a timer into an inlined function
of a running host, on the path of every caller, and taking it out again
(tools/inline_set.py, tools/inline_patch.py), and for delivering a unit's
functions as a set (tools/deliver_units.py).

The patches go into two hosts. inline_fixture_host contains
tests/inline_fixture.cpp, built with the flags of every host unit. In that
file scaled() is inlined into alpha, beta and the local function helper
(always_inline makes that certain), and gamma calls helper. The cube's host
contains QArrayDataPointer<QString>::detachAndGrow, and its build records
copies of it inlined into RuntimeAgent::executorChoices,
RuntimeAgent::parseEventPrefixes and runtime_agent::readCoverageManifest. The
host also has an out-of-line copy of detachAndGrow.

The tests that patch a host read the answer of every caller before the
change, while the change is bound and after it is released, and the lines
printed by the change. Each line contains the symbol of the function whose
copy ran. The fixture's callers also show that the rebuilt code works on the
host's own state: a global, a file-local static, a function-local static, the
counter of another function and a vtable.

The tests check these refusals: a local holder whose address is taken; an
entry whose first instruction is one byte long (the core refuses it:
build_patch asks with patch.check before building, and binding refuses the
entry again); a file-local thread_local; a function that is neither in the
build's inline graph nor in the binary; a unit whose source differs from the
source of the host's build (reproduction_difference); and a module built for
one process and loaded into another.

RetiredDelivery and MixedDeliveryRelease test deliveries on the fixture's
host. RetiredDelivery runs agentctl patch --deliver: it checks that a retired
object's bytes are compared with their initial image before binding, and that
an entry is delivered together with a function reached only through an address
word. MixedDeliveryRelease binds and releases a module whose set contains both
an entry and an address word. When QTRA_TEST_PRE_REPORT_HOST is set to a host
built without patch_unbind_set_report, it also checks that the module refuses
to bind in that host.

Each host is started with agentctl up, in the environment returned by
child_environment, and one test runs agentctl patch --inline as a separate
process, the way an agent runs it.
"""

from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from agentctl import AgentClient, ProtocolError  # noqa: E402
from compile_snippet import derive_unit_command, load_database, preset_tree  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests  # noqa: E402
import inline_patch  # noqa: E402
from inline_patch import Change, PatchRefused  # noqa: E402
from inline_set import compute_set, host_evidence  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
FIXTURE_HOST = BUILD / "inline_fixture_host"
CUBE_HOST = BUILD / "qt_runtime_cube"
CALLER = BUILD / "test_inline_patch_caller.so"
UNDECLARED = BUILD / "test_drawing_probe.so"

SCALED = "_ZN14inline_fixture6scaledEi"
DOUBLED = "_ZN14inline_fixture7doubledEi"
TRIPLED = "_ZN14inline_fixture7tripledEi"
QUADRUPLED = "_ZN14inline_fixture10quadrupledEi"
ALPHA = "_ZN14inline_fixture5alphaEi"
BETA = "_ZN14inline_fixture4betaEiPPKv"
GAMMA = "_ZN14inline_fixture5gammaEi"
HELPER = "_ZN14inline_fixture12_GLOBAL__N_16helperEi"
VIA_POINTER = "_ZN14inline_fixture12_GLOBAL__N_110viaPointerEi"
ONE_BYTE = "_ZN14inline_fixture7oneByteEi"
THREAD_LOCAL = "_ZN14inline_fixture11threadLocalEi"

DETACH_AND_GROW = ("_ZN17QArrayDataPointerI7QStringE13detachAndGrowEN10QArrayData"
                   "14GrowthPositionExPPKS0_PS1_")
EXECUTOR_CHOICES = "_ZNK12RuntimeAgent15executorChoicesEv"
PARSE_PREFIXES = "_ZN12RuntimeAgent18parseEventPrefixesERK10QJsonValueR5QListI7QStringERS4_"

DISPLAY = OwnDisplay()


def setUpModule() -> None:
    missing = [str(p) for p in (FIXTURE_HOST,) if not p.exists()]
    if missing:
        raise unittest.SkipTest("this build did not produce " + ", ".join(missing))
    # The fixture's host gets a private display although it does not draw, so
    # every host in this file starts in the environment returned by
    # child_environment(DISPLAY), with freed memory filled with a pattern.
    if os.environ.get("RUNTIME_AGENT_TEST_DISPLAY") != "host" and DISPLAY.start() is None:
        raise unittest.SkipTest("a private display could not be started")


def tearDownModule() -> None:
    DISPLAY.stop()


class Host:
    """A host started with agentctl up, with a socket of its own and its
    output written to a file."""

    def __init__(self, binary: Path, name: str, directory: Path) -> None:
        # host_for_tests copies the binary once per test process, so a relink
        # of the build's file during the run does not change the hosts started
        # by the run.
        binary = host_for_tests(binary)
        self.socket = directory / "agent.sock"
        self.log = directory / "host.log"
        pid_file = directory / "host.pid"
        manifest = directory / "host.json"
        manifest.write_text(json.dumps({"host": binary.name, "name": name, "modules": []}))
        subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"),
                        "--socket", str(self.socket), "--wait", "30",
                        "up", str(manifest), "--build-dir", str(binary.parent),
                        "--log", str(self.log), "--pid-file", str(pid_file)],
                       env=child_environment(DISPLAY), check=True, capture_output=True,
                       timeout=120)
        self.pid = int(pid_file.read_text())
        self.client = AgentClient(str(self.socket), timeout=60)
        self.client.connect()
        self.client.subscribe(["operation.", "patch."])

    def output(self) -> str:
        return self.log.read_text(errors="replace")

    def lines(self) -> list[str]:
        return [line for line in self.output().splitlines()
                if line.startswith("[inline patch]")]

    def close(self) -> None:
        self.client.close()
        try:
            os.kill(self.pid, signal.SIGTERM)
        except ProcessLookupError:
            return
        deadline = time.monotonic() + 10
        while Path(f"/proc/{self.pid}").exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        if Path(f"/proc/{self.pid}").exists():
            os.kill(self.pid, signal.SIGKILL)

    def entry(self, symbol: str) -> dict:
        for item in self.client.request("patch.entries"):
            if item["symbol"] == symbol:
                return item
        return {}


def fixture_expectations(answer: dict, x: int) -> dict:
    """The return values of the fixture's functions for x, computed from the
    state reported by the fixture's own code in the same answer."""
    calls, file_calls = answer["calls"], answer["fileCalls"]
    return {
        "alpha": 3 * x + 1 + 1000 * calls,
        "beta": 3 * x + 1 + x * x + x + 100,
        "gamma": (3 * x + 1) * 5 + file_calls + 7,
        "delta": 2 * x + 1,
        "oneByte": 4 * x + 100,
        "threadLocal": 4 * x + calls,
        "otherCalls": 2 * calls,
        "betaVtable": answer["squareVtable"],
    }


class TheSet(unittest.TestCase):
    """These tests compute the set from the inline graph recorded by the
    host's build. host_evidence finds the graph beside the coverage manifest,
    at the path reported by the host in its hello answer."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.directory = tempfile.TemporaryDirectory()
        cls.host = Host(FIXTURE_HOST, "inline-fixture-host", Path(cls.directory.name))
        cls.image, cls.graph, _manifest, _hello = host_evidence(cls.host.client)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.host.close()
        cls.directory.cleanup()

    def test_the_graph_records_every_copy(self) -> None:
        record = self.graph["functions"][SCALED]
        holders = {into for into, kind, _ in record["copies"] if kind == "inlining to"}
        self.assertEqual(holders, {ALPHA, BETA, HELPER})
        self.assertTrue(record["removed"], "always_inline left an out-of-line body")
        self.assertEqual(record["at"][0], str(ROOT / "tests" / "inline_fixture.cpp"))

    def test_holders_and_the_callers_of_a_local_holder(self) -> None:
        found = compute_set(self.image, self.graph, SCALED)
        self.assertTrue(found.ok, found.to_json())
        roles = {m.name: m.role for m in found.members}
        self.assertEqual(roles, {ALPHA: "entry", BETA: "entry", GAMMA: "entry",
                                 HELPER: "rebuilt"})
        self.assertIn(SCALED, found.dropped)
        reasons = {m.name: m.reason for m in found.members}
        self.assertIn(HELPER, reasons[GAMMA])

    def test_a_local_holder_reached_through_a_pointer_refuses_the_set(self) -> None:
        found = compute_set(self.image, self.graph, DOUBLED)
        self.assertFalse(found.ok)
        refusal = found.refusals[0]
        self.assertEqual(refusal.name, VIA_POINTER)
        self.assertIn("address is taken", refusal.reason)
        self.assertIn(".symtab", refusal.remedy)
        self.assertIn("-fipa-ra", refusal.remedy)

    def test_the_build_context_reproduces_the_host_code_and_notices_a_change(self) -> None:
        entries = load_database(BUILD / "compile_commands.json")
        unit = next(e for e in entries if e.file.name == "inline_fixture.cpp"
                    and e.output and "inline_fixture_host.dir" in e.output)
        with tempfile.TemporaryDirectory() as raw:
            directory = Path(raw)
            changed = directory / "inline_fixture.cpp"
            changed.write_text(unit.file.read_text().replace("x * 3 + 1;", "x * 3 + 2;"))
            for source, differs in ((unit.file, False), (changed, True)):
                built = directory / f"{source.parent.name}.o"
                command = derive_unit_command(
                    unit, "compile", built, source=source,
                    extra=["-ffunction-sections", "-fdata-sections", "-g0",
                           f"-I{unit.file.parent}"])
                subprocess.run(command, cwd=unit.directory, check=True)
                difference = inline_patch.reproduction_difference(
                    self.image, self.image.function(ALPHA), built)
                with self.subTest(source=str(source)):
                    if differs:
                        self.assertIsNotNone(difference)
                        self.assertIn("0x2(%rdi,%rdi,2)", difference)
                    else:
                        self.assertIsNone(difference)

    def test_a_function_no_build_recorded_refuses_the_set(self) -> None:
        found = compute_set(self.image, self.graph, "_Z9nonesuchv")
        self.assertFalse(found.ok)
        self.assertIn("refers to this function", found.refusals[0].reason)


class FixturePatch(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.host = Host(FIXTURE_HOST, "inline-fixture-host", self.directory)
        self.addCleanup(self.host.close)

    def call(self, x: int) -> dict:
        answer = self.host.client.request("fixture.call", {"x": x})
        expected = fixture_expectations(answer, x)
        for key, value in expected.items():
            self.assertEqual(answer[key], value, f"{key} for {x}: {answer}")
        return answer

    def build(self, change: Change, target: str = SCALED, ask: bool = True) -> inline_patch.Plan:
        return inline_patch.build_patch(self.host.client, target=target, change=change,
                                        workdir=self.directory / "patch", build_dir=BUILD,
                                        check_entries=ask)

    def test_the_core_answers_what_binding_would_do(self) -> None:
        answers = {a["symbol"]: a for a in self.host.client.request(
            "patch.check", {"symbols": [ALPHA, ONE_BYTE, "_Z9nonesuchv"]})}
        self.assertEqual(answers[ALPHA]["code"], 0, answers[ALPHA])
        self.assertEqual(answers[ALPHA]["redirect"], "relocated prologue")
        self.assertEqual(answers[ALPHA]["write"], "spin-and-drain")
        self.assertEqual(answers[ONE_BYTE]["code"], -3, answers[ONE_BYTE])
        self.assertIn("one byte long", answers[ONE_BYTE]["error"])
        self.assertIn("have a function called _Z9nonesuchv", answers["_Z9nonesuchv"]["error"])
        self.assertEqual(self.host.client.request("patch.entries"), [],
                         "checking wrote an entry")

    def test_a_printf_reaches_every_copy_and_comes_out(self) -> None:
        before = self.call(2)
        plan = self.build(Change("printf", "scaled(%d)", ("x",)))

        bound_to = {b.symbol: (b.kind, b.to) for b in plan.bindings}
        self.assertEqual(bound_to["_ZN14inline_fixture7g_callsE"], ("global", "host"))
        self.assertEqual(bound_to["_ZN14inline_fixture12_GLOBAL__N_112s_file_callsE"],
                         ("file-local static", "host"))
        self.assertEqual(bound_to["_ZZN14inline_fixture5alphaEiE5calls"],
                         ("function-local static", "host"))
        self.assertEqual(bound_to["_ZTVN14inline_fixture6SquareE"], ("vtable", "host"))
        self.assertEqual(bound_to["_ZN14inline_fixture5otherEi"], ("function", "host"))
        self.assertEqual(bound_to[HELPER], ("member", "module"))
        self.assertEqual(bound_to["__stack_chk_fail"], ("library", "loader"))
        self.assertEqual(self.host.lines(), [])

        module_id, bound = inline_patch.bind(self.host.client, plan)
        self.assertTrue(bound["bound"], bound)
        self.assertEqual(len(bound["bindingIds"]), 3)
        # The module follows the module conventions
        # (include/agent/module_handover.h): its descriptor declares the gui
        # executor, and the generation whose set is bound writes the installed
        # entry into the stash.
        listed = next(m for m in self.host.client.request("module.list", {}) if str(m["id"]) == module_id)
        self.assertEqual(listed["declaredExecutor"], "gui", listed)
        installed_key = f"{listed['name']}/installed"
        self.assertEqual(str(self.host.client.request("stash.get", {"key": installed_key})["moduleId"]),
                         module_id)
        for symbol in (ALPHA, BETA, GAMMA):
            self.assertEqual(self.host.entry(symbol)["state"], "replacement", symbol)

        during = self.call(3)
        self.assertEqual(during["calls"], before["calls"] + 1,
                         "the rebuilt alpha counted in a static of its own")
        self.assertEqual(during["fileCalls"], before["fileCalls"] + 1)
        self.assertEqual(during["betaVtable"], before["squareVtable"])
        lines = self.host.lines()
        for holder in (ALPHA, BETA, HELPER):
            self.assertIn(f"[inline patch] scaled(3) (in {holder})", lines)
        self.assertEqual(len(lines), 3, lines)
        counted = inline_patch.status(self.host.client, module_id)["probes"][0]["byFunction"]
        self.assertEqual(counted, {ALPHA: 1, BETA: 1, HELPER: 1})

        released = inline_patch.unbind(self.host.client, module_id)
        self.assertEqual(released["code"], 0, released)
        self.assertFalse(released["bound"])
        with self.assertRaises(ProtocolError):
            self.host.client.request("stash.get", {"key": installed_key})
        for symbol in (ALPHA, BETA, GAMMA):
            self.assertEqual(self.host.entry(symbol)["state"], "original", symbol)
        after = self.call(4)
        self.assertEqual(after["calls"], during["calls"] + 1)
        self.assertEqual(len(self.host.lines()), 3, "a released set still printed")

    def agentctl(self, *arguments: str) -> tuple[int, dict]:
        result = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"),
                                 "--socket", str(self.host.socket), "--timeout", "60",
                                 *arguments], capture_output=True, text=True, timeout=240)
        return result.returncode, json.loads(result.stdout or "{}")

    def test_agentctl_patches_an_inlined_function_and_run_takes_it_out(self) -> None:
        code, answer = self.agentctl("patch", "--inline", SCALED, "--dry-run")
        self.assertEqual(code, 0, answer)
        self.assertEqual({m["name"] for m in answer["members"]}, {ALPHA, BETA, GAMMA, HELPER})
        code, answer = self.agentctl("patch", "--inline", SCALED, "--printf", "scaled(%d)",
                                     "--arg", "x", "--build-dir", str(BUILD),
                                     "--workdir", str(self.directory / "agentctl"))
        self.assertEqual(code, 0, answer)
        self.assertTrue(answer["bound"]["bound"], answer)
        self.call(8)
        self.assertEqual(len(self.host.lines()), 3, self.host.lines())
        code, released = self.agentctl("run", "--id", answer["moduleId"],
                                       "--request", '{"action": "unbind"}')
        self.assertEqual(code, 0, released)
        self.call(9)
        self.assertEqual(len(self.host.lines()), 3, "a released set still printed")
        code, refused = self.agentctl("patch", "--inline", TRIPLED, "--printf", "tripled",
                                      "--build-dir", str(BUILD))
        self.assertEqual(code, 1, refused)
        self.assertEqual([r["name"] for r in refused["refused"]], [ONE_BYTE])

    def test_a_counter_and_a_timer(self) -> None:
        for kind in ("counter", "timer"):
            with self.subTest(kind=kind):
                plan = inline_patch.build_patch(self.host.client, target=SCALED,
                                                change=Change(kind),
                                                workdir=self.directory / kind, build_dir=BUILD)
                module_id, bound = inline_patch.bind(self.host.client, plan)
                self.assertTrue(bound["bound"], bound)
                self.call(5)
                self.call(6)
                probe = inline_patch.status(self.host.client, module_id)["probes"][0]
                self.assertEqual(probe["byFunction"], {ALPHA: 2, BETA: 2, HELPER: 2}, probe)
                if kind == "timer":
                    self.assertGreater(probe["totalNs"], 0)
                    self.assertGreaterEqual(probe["totalNs"], probe["maxNs"])
                self.assertEqual(inline_patch.unbind(self.host.client, module_id)["code"], 0)
                self.call(7)
                again = inline_patch.status(self.host.client, module_id)["probes"][0]
                self.assertEqual(again["calls"], 6, "a released set still counted")
        self.assertEqual(self.host.lines(), [])

    def test_a_file_local_thread_local_refuses_the_build(self) -> None:
        with self.assertRaises(PatchRefused) as refused:
            self.build(Change("printf", "quadrupled"), target=QUADRUPLED)
        names = [reason["name"] for reason in refused.exception.reasons]
        self.assertEqual(names, ["_ZN14inline_fixture12_GLOBAL__N_17t_callsE"])
        self.assertIn("thread_local", refused.exception.reasons[0]["reason"])
        self.assertIn("thread pointer", refused.exception.reasons[0]["remedy"])

    def test_an_entry_the_core_refuses_refuses_the_set_before_building(self) -> None:
        with self.assertRaises(PatchRefused) as refused:
            self.build(Change("printf", "tripled"), target=TRIPLED)
        self.assertEqual([r["name"] for r in refused.exception.reasons], [ONE_BYTE])
        self.assertIn("one byte long", refused.exception.reasons[0]["reason"])
        # The refusal says what would supply the write: writing at a request
        # boundary when every caller of the target runs on the patching
        # thread, or stopping the threads when every thread of the process
        # accepts the stop signal.
        self.assertIn("request boundary", refused.exception.reasons[0]["reason"])
        self.assertFalse((self.directory / "patch").exists(), "it built before refusing")

    def test_an_entry_the_core_refuses_binds_nothing(self) -> None:
        plan = self.build(Change("printf", "tripled"), target=TRIPLED, ask=False)
        module_id, bound = inline_patch.bind(self.host.client, plan)
        self.assertFalse(bound["bound"], bound)
        self.assertEqual(bound["failedMember"], ONE_BYTE)
        self.assertEqual(bound["code"], -3)
        events = self.host.client.request("event.history", {"prefixes": ["patch.bindRefused"]})
        self.assertIn("one byte long", events[-1]["data"]["error"])
        self.assertNotEqual(self.host.entry(ONE_BYTE).get("state"), "replacement")
        self.call(2)
        self.assertEqual(self.host.lines(), [])

    def test_a_module_built_for_another_process_does_not_bind(self) -> None:
        plan = self.build(Change("printf", "scaled(%d)", ("x",)))
        self.host.close()
        other_directory = self.directory / "other"
        other_directory.mkdir()
        other = Host(FIXTURE_HOST, "inline-fixture-host", other_directory)
        self.addCleanup(other.close)
        loaded = other.client.request("snippet.load", {"path": str(plan.module)})
        started = other.client.request("snippet.run", {"moduleId": loaded["moduleId"],
                                                       "executor": "gui",
                                                       "request": {"action": "bind"}})
        finished = other.client.wait_for_operation(started["operationId"], timeout=30)
        data = finished["data"]
        self.assertNotEqual(data.get("outcome"), "completed", data)
        self.assertRegex(json.dumps(data), "built for another process|was linked for")
        for symbol in (ALPHA, BETA, GAMMA):
            self.assertEqual(other.entry(symbol), {}, "a refused module wrote an entry")
        answer = other.client.request("fixture.call", {"x": 2})
        self.assertEqual(answer["alpha"], 3 * 2 + 1 + 1000)
        self.assertEqual(other.lines(), [])


class RetiredDelivery(unittest.TestCase):
    def test_default_delivery_checks_the_retired_file_image_before_binding(self) -> None:
        import shutil
        from unittest import mock
        from compile_snippet import configure_tree
        from module_interface import trees

        source = dict(trees(BUILD))["source"]
        with tempfile.TemporaryDirectory(prefix="qtra-retired-delivery-") as scratch:
            folder = Path(scratch)
            later = folder / "tree"
            subprocess.run(["git", "-C", str(ROOT), "worktree", "add", "--quiet", "--detach", str(later), "HEAD"],
                           check=True)
            try:
                # Copy the tools and the module sources compiled by the
                # delivery from the checkout into the worktree, so the delivery
                # runs the code under test even when the checkout has
                # uncommitted edits, in deliver_units.py or in a tool it
                # imports. The delivery reads the base version of the unit, the
                # source of the host's build, from the blob listed in the
                # host's interface record, so the worktree needs only the
                # tree's version of the unit.
                tools = subprocess.run(["git", "-C", str(ROOT), "ls-files", "tools"], capture_output=True,
                                       text=True, check=True).stdout.split()
                for relative in (*tools, "src/agent/inline_patch_module.cpp",
                                 "src/agent/elf_object.cpp", "src/agent/elf_object.h"):
                    shutil.copyfile(ROOT / relative, later / relative)
                relative = "tests/inline_fixture.cpp"
                original = (source / relative).read_text()
                first = original.index("#include <cstdlib>")
                last = original.index("namespace inline_fixture {")
                (later / relative).write_text(original[:first] +
                    'extern "C" __attribute__((noipa)) int qtraRetiredRead() { return 17; }\n' + original[last:])
                build = preset_tree(later)
                build.mkdir(parents=True)
                configure_tree(build, later)
                for condition in ("original", "changed", "unverified"):
                    with self.subTest(condition=condition):
                        case = folder / condition
                        case.mkdir()
                        with mock.patch.dict(os.environ):
                            os.environ.pop("QTRA_TEST_CHANGE_RETIRED_BYTE", None)
                            if condition == "changed":
                                os.environ["QTRA_TEST_CHANGE_RETIRED_BYTE"] = "1"
                            host = Host(FIXTURE_HOST, "inline-fixture-host", case)
                        try:
                            self.check_delivery(later, build, case, host, relative, condition)
                        finally:
                            host.close()
            finally:
                subprocess.run(["git", "-C", str(ROOT), "worktree", "remove", "--force", str(later)], check=True)

    def test_planner_delivers_an_entry_and_a_word_only_function(self):
        from compile_snippet import configure_tree
        from module_interface import trees

        source = dict(trees(BUILD))["source"]
        with tempfile.TemporaryDirectory(prefix="qtra-planned-word-") as scratch:
            case = Path(scratch)
            later = case / "tree"
            subprocess.run(["git", "-C", str(ROOT), "worktree", "add", "--quiet", "--detach", str(later), "HEAD"],
                           check=True)
            try:
                relative = "tests/inline_fixture.cpp"
                original = (source / relative).read_text()
                (later / relative).write_text(original.replace("result = x + 17", "result = x + 71")
                                                    .replace("return scaled(x) + calls * 1000;", "return 91;"))
                build = preset_tree(later)
                build.mkdir(parents=True)
                configure_tree(build, later)
                host = Host(FIXTURE_HOST, "inline-fixture-host", case)
                try:
                    target = "qtraWordOnly"
                    cmd = [sys.executable, str(later / "tools" / "agentctl.py"), "--socket", str(host.socket),
                           "--wait", "60", "patch", "--deliver", relative, "--function", target, "--function", ALPHA,
                           "--build-only", "--build-dir", str(build), "--workdir", str(case / "delivery")]
                    done = subprocess.run(cmd, capture_output=True, text=True, timeout=150)
                    self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                    plan = json.loads(done.stdout)
                    roles = {m["name"]: m["role"] for m in plan["members"]}
                    self.assertEqual(roles[target], "word", plan)
                    self.assertEqual(roles[ALPHA], "entry", plan)
                    operand, = plan["words"]
                    self.assertEqual(operand["member"], target)
                    self.assertEqual(operand["functionSymbol"], target)
                    self.assertNotEqual(operand["functionOffset"], operand["offset"])
                    client = host.client
                    loaded = client.request("snippet.load", {"path": plan["module"],
                                                             "acceptHeaders": plan["acceptHeaders"]})
                    module = str(loaded["moduleId"])
                    original_status = inline_patch.status(client, module)
                    self.assertEqual(original_status["words"][0]["word"], f"&{target}@{operand['offset']}")
                    self.assertEqual(client.request("fixture.call", {"x": 2})["wordOnly"], 19)
                    bound = inline_patch.run_module(client, module, {"action": "bind"})
                    self.assertTrue(bound["bound"], bound)
                    self.assertTrue(bound["words"][0]["holdsTheReplacement"], bound)
                    called = client.request("fixture.call", {"x": 2})
                    self.assertEqual((called["alpha"], called["wordOnly"]), (91, 73))
                    restored = inline_patch.unbind(client, module)
                    self.assertFalse(restored["bound"], restored)
                    self.assertEqual(restored["words"], original_status["words"])
                    self.assertEqual(client.request("fixture.call", {"x": 2})["wordOnly"], 19)

                    (later / relative).write_text(original.replace("return doubled(x) + 1;",
                                                                    "return doubled(x) + 9;"))
                    # viaPointer is reached only through its address, like
                    # qtraWordOnly, but it is a local function. With its
                    # default options, compute_set refuses a local function
                    # whose address is taken, and the delivery computes its
                    # set in step 3, before it plans address words in step 4.
                    local = [sys.executable, str(later / "tools" / "agentctl.py"), "--socket", str(host.socket),
                             "--wait", "60", "patch", "--deliver", relative, "--function", VIA_POINTER,
                             "--dry-run", "--build-dir", str(build), "--workdir", str(case / "local")]
                    refused = subprocess.run(local, capture_output=True, text=True, timeout=150)
                    self.assertNotEqual(refused.returncode, 0, refused.stdout)
                    self.assertIn("its address is taken", refused.stdout + refused.stderr)
                finally:
                    host.close()
            finally:
                subprocess.run(["git", "-C", str(ROOT), "worktree", "remove", "--force", str(later)], check=True)

    def check_delivery(self, later, build, case, host, unit, condition):
        cmd = [sys.executable, str(later / "tools" / "agentctl.py"), "--socket", str(host.socket), "--wait", "60",
               "patch", "--deliver", unit, "--function", "qtraRetiredRead", "--build-only", "--build-dir", str(build),
               "--workdir", str(case / "delivery")]
        done = subprocess.run(cmd, capture_output=True, text=True, timeout=150)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        plan = json.loads(done.stdout)
        self.assertEqual([(item["name"], item["fileBytes"]) for item in plan["retired"]],
                         [("qtraRetiredByte", "07")])
        path = Path(plan["module"])
        if condition == "unverified":
            # Change the module's planned initial bytes, the hex text "07" in
            # its .rodata, to "06". The executable file and the live byte
            # still hold 7.
            import elf_file

            data = path.read_bytes()
            readonly = next(section for section in elf_file.sections(data) if section.name == ".rodata")
            first, last = readonly.offset, readonly.offset + readonly.size
            image = data[first:last]
            self.assertEqual(image.count(b"07\0"), 1)
            path.write_bytes(data[:first] + image.replace(b"07\0", b"06\0", 1) + data[last:])
        module = host.client.request("snippet.load", {"path": str(path), "acceptHeaders": plan["acceptHeaders"]})
        module_id = str(module["moduleId"])
        retired = inline_patch.status(host.client, module_id)["retired"][0]
        self.assertIs(retired["equalsInitialBytes"], condition == "original")
        if condition != "original":
            expected = {"changed": "live bytes differ", "unverified": "backing file bytes differ"}[condition]
            before = host.client.request("patch.entries")
            self.assertIn(expected, retired["imageProblem"])
            with self.assertRaisesRegex(RuntimeError, "qtraRetiredByte: " + expected):
                inline_patch.run_module(host.client, module_id, {"action": "bind"})
            self.assertEqual(host.client.request("patch.entries"), before)
        else:
            answer = inline_patch.run_module(host.client, module_id, {"action": "bind"})
            self.assertTrue(answer["bound"], answer)
            inline_patch.unbind(host.client, module_id)


class MixedDeliveryRelease(unittest.TestCase):
    """Bind and release a delivery module whose set holds both an entry and an
    address word. load_mixed compiles the module source shared by deliveries
    (inline_patch.MODULE_SOURCE) with a table written by the test: alpha as the
    entry member, with a replacement that returns 61, and the words relocated
    by the loader to a local function, with a replacement that returns 62."""

    def load_mixed(self, binary, case, *, refused_word=False, member_name=VIA_POINTER,
                   member_file="inline_fixture.cpp", wrong_object=False):
        from compile_snippet import compile_module
        from deliver_units import planned_address_words, word_table_rows
        from inline_set import HostImage

        host = Host(binary, "inline-fixture-host", case)
        self.addCleanup(host.close)
        exe = Path(f"/proc/{host.pid}/exe")
        image = HostImage(exe)
        entry = image.lookup(ALPHA)[0]
        candidates = [sym for sym in image.lookup(member_name) if sym.kind == "FUNC"]
        member, = [sym for sym in candidates if sym.file == member_file]
        self.assertEqual(len(candidates), 2 if member_name != VIA_POINTER else 1)
        base, module_base = inline_patch.choose_module_base(host.pid)
        operand, = planned_address_words(image, member)
        self.assertEqual(int(operand["functionOffset"], 16), member.address)
        self.assertNotIn("functionSymbol", operand)
        self.assertNotEqual(operand["functionOffset"], operand["offset"])
        words = [dict(operand, caller="mixed.so")] if wrong_object else [operand]
        if refused_word:
            # Add the word eight bytes after the real one. The module's status
            # reads both words, but the loader relocated only the real word to
            # the selected function, so binding the added word fails.
            words.append(dict(operand, offset=f"{int(operand['offset'], 16) + 8:#x}"))
        rows = " ".join(word_table_rows(words, {member.name: "testWord"}, base))
        table = case / "mixed.h"
        table.write_text(f'''#define QTRA_INLINE_TARGET "mixed release test"
#define QTRA_INLINE_MODULE_BASE {module_base:#x}ULL
#define QTRA_INLINE_RANGE_COUNT 1
#define QTRA_INLINE_MEMBERS(X) X("{ALPHA}", {base + entry.address:#x}ULL, true, testEntry)
#define QTRA_DELIVERY_WORDS(X) {rows}
asm(R"(
.text
.hidden testEntry
.type testEntry,@function
testEntry:
    endbr64
    mov $61, %eax
    ret
.LentryEnd:
.hidden testWord
.type testWord,@function
testWord:
    endbr64
    mov $62, %eax
    ret
.pushsection qtra_ranges,"aw",@progbits
.quad testEntry, .LentryEnd, 0
.popsection
)");
''')
        module = case / "mixed.so"
        database = BUILD / "compile_commands.json"
        context = next(e for e in load_database(database) if e.file.name == "inline_fixture.cpp"
                       and e.output and "inline_fixture_host.dir" in e.output)
        compile_module(inline_patch.MODULE_SOURCE, database, context=str(context.output), output=module,
                       host_binary=exe, respect_access_control=True,
                       extra=["-include", str(table), "-fvisibility=hidden",
                              f"-Wl,-Ttext-segment={module_base:#x}", "-Wl,-z,max-page-size=4096"])
        loaded = host.client.request("snippet.load", {"path": str(module)})
        return host.client, str(loaded["moduleId"])

    def test_release_restores_both_and_refusal_preserves_the_word(self):
        directory = tempfile.TemporaryDirectory(prefix="qtra-mixed-release-")
        self.addCleanup(directory.cleanup)
        client, module = self.load_mixed(FIXTURE_HOST, Path(directory.name))
        initial = inline_patch.status(client, module)
        self.assertTrue(initial["mixedReleaseSupported"], initial)
        self.assertTrue(initial["words"][0]["holdsTheFunction"], initial)
        bound = inline_patch.run_module(client, module, {"action": "bind"})
        self.assertTrue(bound["bound"], bound)
        self.assertTrue(bound["words"][0]["holdsTheReplacement"], bound)
        called = client.request("fixture.call", {"x": 2})
        self.assertEqual((called["alpha"], called["delta"]), (61, 62))
        restored = inline_patch.unbind(client, module)
        self.assertEqual(restored["code"], 0, restored)
        self.assertFalse(restored["bound"], restored)
        self.assertEqual(restored["bindingIds"], [])
        self.assertEqual(restored["words"], initial["words"])
        called = client.request("fixture.call", {"x": 2})
        self.assertNotEqual(called["alpha"], 61)
        self.assertEqual(called["delta"], 5)

        bound = inline_patch.run_module(client, module, {"action": "bind"})
        entry_id = bound["bindingIds"][0]
        word_id = bound["words"][0]["bindingId"]
        client.request("patch.release", {"bindingIds": [entry_id]})
        entries = client.request("patch.entries")
        refused = inline_patch.unbind(client, module)
        self.assertLess(refused["code"], 0, refused)
        self.assertIn(f"binding {entry_id} is not live", refused["error"])
        self.assertEqual(refused["bindingIds"], bound["bindingIds"])
        self.assertEqual(refused["words"], bound["words"])
        self.assertEqual(client.request("patch.entries"), entries)
        self.assertEqual(client.request("fixture.call", {"x": 2})["delta"], 62)
        from agentctl import release_snippet

        outcome, detail = release_snippet(client, module, None, None, 30)
        self.assertEqual(outcome, "failed", detail)
        self.assertIn(refused["error"], str(detail))
        self.assertEqual(client.request("patch.entries"), entries)
        client.request("patch.release", {"bindingIds": [word_id]})

    def test_failed_word_bind_releases_the_entry_and_first_word(self):
        directory = tempfile.TemporaryDirectory(prefix="qtra-mixed-rollback-")
        self.addCleanup(directory.cleanup)
        client, module = self.load_mixed(FIXTURE_HOST, Path(directory.name), refused_word=True)
        initial = inline_patch.status(client, module)
        refused = inline_patch.run_module(client, module, {"action": "bind"})
        self.assertLess(refused["code"], 0, refused)
        self.assertEqual(refused["failedWord"], initial["words"][1]["word"])
        self.assertNotIn("rollbackCode", refused)
        self.assertFalse(refused["bound"], refused)
        self.assertEqual(refused["bindingIds"], [])
        self.assertEqual(refused["words"], initial["words"])
        called = client.request("fixture.call", {"x": 2})
        self.assertNotEqual(called["alpha"], 61)
        self.assertEqual(called["delta"], 5)

    def test_planned_local_operands_distinguish_same_named_functions_and_objects(self):
        name = "_ZN12_GLOBAL__N_19host_twinEi"
        for wrong_object in (False, True):
            with self.subTest(wrong_object=wrong_object):
                directory = tempfile.TemporaryDirectory(prefix="qtra-local-word-")
                self.addCleanup(directory.cleanup)
                client, module = self.load_mixed(FIXTURE_HOST, Path(directory.name), member_name=name,
                                                 member_file="inline_fixture_host.cpp", wrong_object=wrong_object)
                original = inline_patch.status(client, module)
                word, = original["words"]
                self.assertTrue(word["holdsTheFunction"], word)
                self.assertEqual(word["member"], name)
                self.assertRegex(word["word"], r"^&0x[0-9a-f]+@0x[0-9a-f]+$")
                called = client.request("fixture.call", {"x": 2})
                self.assertEqual((called["twin"], called["otherTwin"]), (11, 8))
                bound = inline_patch.run_module(client, module, {"action": "bind"})
                if wrong_object:
                    self.assertLess(bound["code"], 0, bound)
                    self.assertEqual(bound["failedWord"], word["word"])
                    self.assertFalse(bound["bound"], bound)
                    self.assertEqual(bound["words"], original["words"])
                else:
                    self.assertTrue(bound["bound"], bound)
                    called = client.request("fixture.call", {"x": 2})
                    self.assertEqual((called["twin"], called["otherTwin"]), (62, 8))
                    self.assertEqual(inline_patch.unbind(client, module)["words"], original["words"])
                called = client.request("fixture.call", {"x": 2})
                self.assertEqual((called["twin"], called["otherTwin"]), (11, 8))

    @unittest.skipUnless(os.environ.get("QTRA_TEST_PRE_REPORT_HOST"), "set a privately built host without release reports")
    def test_older_host_refuses_before_binding(self):
        directory = tempfile.TemporaryDirectory(prefix="qtra-old-mixed-release-")
        self.addCleanup(directory.cleanup)
        client, module = self.load_mixed(Path(os.environ["QTRA_TEST_PRE_REPORT_HOST"]), Path(directory.name))
        before = client.request("patch.entries")
        self.assertFalse(inline_patch.status(client, module)["mixedReleaseSupported"])
        with self.assertRaisesRegex(RuntimeError, "needs a host with checked mixed release"):
            inline_patch.run_module(client, module, {"action": "bind"})
        self.assertEqual(client.request("patch.entries"), before)
        self.assertTrue(inline_patch.status(client, module)["words"][0]["holdsTheFunction"])


@unittest.skipUnless(CUBE_HOST.exists() and CALLER.exists() and UNDECLARED.exists(), "this build does not have a cube host")
@unittest.skipUnless(can_draw(), "this machine does not provide a display")
class RunningHostPatch(unittest.TestCase):
    """Put a printf on every path into
    QArrayDataPointer<QString>::detachAndGrow, a Qt function inlined by the
    optimizer into functions of the cube's host without always_inline."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.host = Host(CUBE_HOST, "qt-runtime-cube", self.directory)
        self.addCleanup(self.host.close)
        self.caller = str(self.host.client.request("snippet.load",
                                                   {"path": str(CALLER)})["moduleId"])
        # For a module that declares an executor, the host refuses a request
        # for another executor before it looks the requested one up.
        # executor_path therefore uses a module that does not declare one: the
        # drawing probe, loaded and never run.
        self.undeclared = str(self.host.client.request("snippet.load",
                                                       {"path": str(UNDECLARED)})["moduleId"])
        build_id = self.host.client.request("hello")["buildId"]
        self.manifest = self.directory / "unknown.json"
        self.manifest.write_text(json.dumps({"buildId": build_id, "targets": {
            "example": {"target": "example", "coverage": "unknown",
                        "unknown": ["first modality", "second modality"]}}}))
        self.read_request = {"manifest": str(self.manifest), "buildId": build_id,
                             "target": "example"}

    def executor_path(self) -> str:
        """Send snippet.run with an executor that does not exist, for a module
        that does not declare an executor, and return the refusal. The refusal
        lists the executors, and RuntimeAgent::executorChoices builds that
        list."""
        with self.assertRaises(ProtocolError) as refused:
            self.host.client.request("snippet.run", {"moduleId": self.undeclared,
                                                     "executor": "nowhere", "request": {}})
        self.assertIn("executor must be one of", str(refused.exception))
        return str(refused.exception)

    def prefix_path(self) -> int:
        """Send event.history with two prefixes and return the number of
        events. RuntimeAgent::parseEventPrefixes reads the prefixes into a
        list."""
        return len(self.host.client.request("event.history",
                                            {"prefixes": ["patch.", "operation."]}))

    def manifest_path(self) -> str:
        """Call readCoverageManifest through the caller module, on a record
        with unanswered modalities, and return the reason.
        readCoverageManifest collects the modalities into a list."""
        return inline_patch.run_module(self.host.client, self.caller, self.read_request)["reason"]

    def new_lines(self, path) -> tuple[object, list[str]]:
        count = len(self.host.lines())
        answer = path()
        return answer, self.host.lines()[count:]

    def test_a_printf_in_an_inlined_qt_function(self) -> None:
        executors = self.executor_path()
        self.assertIn("gui", executors)
        first = inline_patch.run_module(self.host.client, self.caller, self.read_request)
        reason = first["reason"]
        # The caller module reports the mangled symbol of readCoverageManifest.
        read_manifest = first["function"]
        self.assertIn("first modality, second modality", reason)
        self.prefix_path()

        plan = inline_patch.build_patch(
            self.host.client, target=DETACH_AND_GROW,
            change=Change("printf", "detachAndGrow n=%lld", ("(long long)n",)),
            workdir=self.directory / "patch", build_dir=BUILD)
        roles = {m.name: m.role for m in plan.found.members}
        for member in (DETACH_AND_GROW, EXECUTOR_CHOICES, PARSE_PREFIXES, read_manifest):
            self.assertEqual(roles.get(member), "entry", roles)
        module_id, bound = inline_patch.bind(self.host.client, plan)
        self.assertTrue(bound["bound"], bound)

        # Each path prints, either from the rebuilt function on it or from the
        # module's own copy of detachAndGrow. The rebuilt functions call that
        # copy at the call sites where the compiler did not inline
        # detachAndGrow.
        own_copy = f"(in {DETACH_AND_GROW})"
        answer, lines = self.new_lines(self.executor_path)
        self.assertEqual(answer, executors)
        self.assertTrue(lines, "executorChoices did not print any output")
        self.assertTrue(all(line.endswith((f"(in {EXECUTOR_CHOICES})", own_copy))
                            for line in lines), lines)
        # A list calls detachAndGrow only when it is out of room, so the number
        # of lines depends on how much room Qt adds each time the list grows,
        # and the test expects at least one line.
        answer, lines = self.new_lines(self.prefix_path)
        self.assertTrue(lines, "parseEventPrefixes did not print any output")
        self.assertTrue(all(line.endswith((f"(in {PARSE_PREFIXES})", own_copy)) for line in lines), lines)
        answer, lines = self.new_lines(self.manifest_path)
        self.assertEqual(answer, reason)
        self.assertTrue(lines, "readCoverageManifest did not print any output")
        self.assertTrue(all(line.endswith((f"(in {read_manifest})", own_copy)) for line in lines), lines)

        released = inline_patch.unbind(self.host.client, module_id)
        self.assertEqual(released["code"], 0, released)
        for path, expected in ((self.executor_path, executors), (self.prefix_path, None),
                               (self.manifest_path, reason)):
            answer, lines = self.new_lines(path)
            if expected is not None:
                self.assertEqual(answer, expected)
            self.assertEqual(lines, [], "a released set still printed")
        for member in (DETACH_AND_GROW, EXECUTOR_CHOICES, PARSE_PREFIXES, read_manifest):
            self.assertEqual(self.host.entry(member)["state"], "original", member)


if __name__ == "__main__":
    unittest.main()
