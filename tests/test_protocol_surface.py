"""The command set is written down once, and dispatch looks commands up only in
that table.

The commands are registered in two places, and each place holds a different
set: registerCoreCommands() in the agent holds the commands answered by the
agent itself, and registerCubeProtocol() holds the commands added by this
application. Both end up in one table, so one dispatch and one help serve both
sets, and the checks below read both registrations.

A second list of the commands would have to be kept in step with the table by
hand, and the two kinds of drift fail differently: a command missing from the
list still works, but a client that browses the list does not find it, and a
name left in the list after its handler is gone is answered with
unknown_command.

The static checks look at the structure of the sources. The live checks run a
real build and check that the two refusals still happen and still report what
they refused. The static checks do not cover this runtime behavior.
"""

from __future__ import annotations

import json
import os
import re
import tempfile
import unittest
from pathlib import Path

from test_patch_activation import (BINARY, BUILD, CAN_DRAW, DISPLAY_FOR_TESTS, Agent,
                                   requireArtifacts)
from private_display import host_for_tests

ROOT = Path(__file__).resolve().parents[1]
CORE_SOURCE = ROOT / "src" / "agent" / "runtime_agent.cpp"
CORE_HEADER = ROOT / "src" / "agent" / "runtime_agent.h"
APPLICATION_SOURCE = ROOT / "src" / "cube_protocol.cpp"

# Both files register through a local add(), so one pattern matches the
# registrations in either file.
REGISTRATION = re.compile(r'add\("([a-z][a-zA-Z.]*)", \{([^}]*)\},\s+')
CORE_HANDLER = re.compile(r'add\("([a-z][a-zA-Z.]*)", \{[^}]*\}, &RuntimeAgent::(handle[A-Za-z]+)\)')
COMMAND_COMPARISON = re.compile(r'command == QStringLiteral\("([a-z][a-zA-Z.]*)"\)')


def names(source: str) -> list[str]:
    return [name for name, _parameters in REGISTRATION.findall(source)]


class ProtocolSurfaceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.core = CORE_SOURCE.read_text(encoding="utf-8")
        self.core_header = CORE_HEADER.read_text(encoding="utf-8")
        self.application = APPLICATION_SOURCE.read_text(encoding="utf-8")

    def test_the_core_table_is_populated(self) -> None:
        found = names(self.core)
        self.assertGreaterEqual(len(found), 25, "the pattern no longer matches, or the core table shrank")
        self.assertEqual(sorted(found), sorted(set(found)), "a command is registered twice")

    def test_the_application_registers_its_own(self) -> None:
        found = names(self.application)
        self.assertGreater(len(found), 5, "the pattern no longer matches, or the cube's commands shrank")
        self.assertEqual(sorted(found), sorted(set(found)), "a command is registered twice")

    def test_no_name_is_claimed_by_both(self) -> None:
        """When the application registers a name that is already in the core's
        table, the registration is refused at startup, and main.cpp stops the
        host with qFatal."""
        both = set(names(self.core)) & set(names(self.application))
        self.assertEqual(both, set(), f"registered in the core and by the application: {both}")

    def test_the_core_does_not_name_the_application(self) -> None:
        """The agent's sources do not mention this demo's adapters or build
        fields, so a second application built on the agent does not contain
        them."""
        forbidden = ("cube", "MainWindow", "ModuleManager", "DEMO_")
        for where, source in (("runtime_agent.cpp", self.core), ("runtime_agent.h", self.core_header)):
            with self.subTest(file=where):
                named = [
                    f"{where}:{number}: {line.strip()}"
                    for number, line in enumerate(source.splitlines(), start=1)
                    if any(token.lower() in line.lower() for token in forbidden)
                ]
                self.assertEqual(named, [], "the agent mentions this demo or its adapter")

    def test_the_patch_path_does_not_name_the_application(self) -> None:
        """patch_bind reaches any host function, so the code on its path does
        not mention the cube or any other application."""
        forbidden = ("cube", "MainWindow", "ModuleManager", "DEMO_")
        for name in ("patch_service.h", "patch_service.cpp", "spin_drain.h", "spin_drain.cpp",
                     "patch_manager.h", "patch_manager.cpp", "patch_registry.h",
                     "patch_registry.cpp", "coverage_manifest.h", "coverage_manifest.cpp",
                     "inline_patch_module.cpp", "../../tools/inline_set.py",
                     "../../tools/inline_patch.py"):
            source = (ROOT / "src" / "agent" / name).read_text(encoding="utf-8")
            with self.subTest(file=name):
                named = [f"{name}:{number}: {line.strip()}"
                         for number, line in enumerate(source.splitlines(), start=1)
                         if any(token.lower() in line.lower() for token in forbidden)]
                self.assertEqual(named, [], "the general patch path mentions an application")

    def test_patch_commands_belong_to_the_application(self) -> None:
        core = set(names(self.core))
        application = set(names(self.application))
        expected = {"patch.load", "patch.activate", "patch.rollback", "patch.status"}
        self.assertEqual(core & expected, set(), "the core still owns application patch policy")
        self.assertEqual(expected - application, set(), "the application lost a patch command")

    def test_nothing_dispatches_on_a_command_name_outside_the_table(self) -> None:
        """A command compared by name outside the table would be a second copy
        of the command set.

        The command would work, but help would not list it. With every command
        in the table, help lists every command that dispatch answers.
        """
        for where, source in (("core", self.core), ("application", self.application)):
            with self.subTest(file=where):
                stray = COMMAND_COMPARISON.findall(source)
                self.assertEqual(stray, [], f"command names compared outside the table: {stray}")

    def test_help_derives_from_the_table(self) -> None:
        start = self.core.index("QJsonArray RuntimeAgent::commandList() const")
        body = self.core[start:self.core.index("\n}\n", start)]
        self.assertIn("m_commands", body, "commandList no longer reads the table")
        self.assertNotIn(
            "QStringLiteral(", body,
            "commandList lists a command directly, outside the table",
        )

    def test_every_core_handler_named_in_the_table_is_defined(self) -> None:
        for name, handler in CORE_HANDLER.findall(self.core):
            with self.subTest(command=name):
                self.assertIn(f"void RuntimeAgent::{handler}(", self.core)


class LiveDispatch(unittest.TestCase):
    """These tests check the refusals against a running build.

    An application's commands go into the same table as the core's, so they get
    the same dispatch and the same two refusals. That is a claim about run
    time: the source only shows where the entries come from.
    """

    agent: Agent

    @classmethod
    def setUpClass(cls) -> None:
        # These tests need a display, so they are skipped on a machine where
        # the test cannot get one. A build without a binary is broken, so
        # requireArtifacts() fails it: a skip there would report success for a
        # run that did not start any application.
        if not CAN_DRAW:
            raise unittest.SkipTest("this machine does not provide a display")
        requireArtifacts()
        # The class starts a display of its own, as the other live tests do,
        # because using whatever display is around would put a window on
        # somebody's screen.
        if os.environ.get("RUNTIME_AGENT_TEST_DISPLAY") != "host" and DISPLAY_FOR_TESTS.number is None:
            if DISPLAY_FOR_TESTS.start() is None:
                raise unittest.SkipTest(
                    "a private display could not be started, and using the one this shell "
                    "has must be asked for with RUNTIME_AGENT_TEST_DISPLAY=host"
                )
            cls.addClassCleanup(DISPLAY_FOR_TESTS.stop)

        print(f"running {host_for_tests(BINARY)}, a copy of {BINARY.resolve()}", flush=True)
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.agent = Agent(Path(directory.name) / "agent.sock")
        cls.addClassCleanup(cls.agent.close)

    def test_an_unknown_command_is_refused(self) -> None:
        answer = self.agent.call("cube.levitate")
        self.assertFalse(answer["ok"])
        self.assertEqual(answer["error"]["code"], "unknown_command")

    def test_a_parameter_the_command_does_not_read_is_refused(self) -> None:
        """The refusal also lists the command's parameters, so a caller finds a
        typo after one round trip."""
        answer = self.agent.call("cube.speed", degreesPerSekond=30)
        self.assertFalse(answer["ok"])
        self.assertEqual(answer["error"]["code"], "unknown_parameter")
        self.assertIn("degreesPerSekond", answer["error"]["message"])
        self.assertIn("it reads degreesPerSecond", answer["error"]["message"])

    def test_help_lists_the_core_and_the_application_together(self) -> None:
        listed = self.agent.ok("help")
        self.assertIn("object.list", listed, "a command the agent answers itself is missing")
        self.assertIn("cube.state", listed, "a command the application registered is missing")

    def test_help_lists_snippet_replace_and_a_request_reaches_its_handler(self) -> None:
        """snippet.replace is registered with the core commands, so help lists
        it from the host's start, and a request reaches replaceSnippets: an
        empty list of pairs is refused with that function's own reason."""
        listed = self.agent.ok("help")
        self.assertIn("snippet.replace", listed, "help does not list snippet.replace")
        answer = self.agent.ok("snippet.replace", pairs=[])
        self.assertFalse(answer["ready"])
        self.assertIn("nonempty outgoing/incoming ID pairs", answer["reason"])

    def test_a_non_string_event_prefix_is_refused(self) -> None:
        """A prefix that is not a string, or an empty prefix, is refused.

        Coerced to a string, such a prefix would be the empty string, and every
        event name starts with the empty string, so a subscription meant to be
        narrow would receive every event.
        """
        for prefixes in ([42], [None], [{}], [""]):
            with self.subTest(prefixes=prefixes):
                answer = self.agent.call("event.subscribe", prefixes=prefixes)
                self.assertFalse(answer["ok"], f"{prefixes!r} was accepted")
                self.assertIn("prefix", answer["error"]["message"].lower())

    def test_event_history_refuses_the_same_prefixes(self) -> None:
        """event.history, the other command that reads prefixes, follows the
        same rule."""
        answer = self.agent.call("event.history", prefixes=[7], limit=4)
        self.assertFalse(answer["ok"])
        self.assertIn("prefix", answer["error"]["message"].lower())

    def test_snippet_run_refuses_a_selector_it_never_reads(self) -> None:
        """snippet.run refuses objectName and id, because it does not read
        them.

        If the command accepted a parameter and then ignored it, the caller
        would believe that the parameter had selected something. The refusal
        tells the caller that it did not.
        """
        answer = self.agent.call("snippet.run", moduleId="1", executor="gui",
                                 request={}, objectName="mainWindow")
        self.assertFalse(answer["ok"])
        self.assertEqual(answer["error"]["code"], "unknown_parameter")

    def _run_probe(self, request: object) -> dict:
        """Run the probe snippet and return the probe's report."""
        probe = BUILD / "agent_snippet_protocol_probe.so"
        if not probe.exists():
            self.fail(f"this build did not produce {probe}")
        module = self.agent.ok("snippet.load", path=str(probe))["moduleId"]
        started = self.agent.ok("snippet.run", moduleId=module, executor="gui",
                                request=request)
        finished = self.agent.connection.wait_for_operation(
            started["operationId"], timeout=20)
        data = finished.get("data") or {}
        self.assertEqual(data.get("outcome"), "completed",
                         f"the probe did not complete: {finished}")
        return json.loads(data["result"]) if isinstance(data.get("result"), str) \
            else data.get("result", {})

    def test_a_scalar_request_reaches_the_module_as_itself(self) -> None:
        """A scalar request such as 42 reaches the module as that scalar, not
        as {}.

        If the scalar arrived as an empty object, a module could not tell a
        caller that passed a number from a caller that did not pass a request.
        """
        seen = self._run_probe(42)
        self.assertEqual(seen["sawRequest"], "42",
                         "the module saw something other than the scalar it was sent")

    def test_unbind_answers_with_the_documented_code(self) -> None:
        """patch unbind answers an id that was never handed out, and the id
        zero, with the documented code RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE
        (-1)."""
        seen = self._run_probe({})
        self.assertEqual(seen["unbindUnknownId"], -1,
                         "an id that was never handed out should be NOT_LIVE")
        self.assertEqual(seen["unbindZeroId"], -1,
                         "and so should zero")

    def test_a_snippet_log_says_which_module_it_came_from(self) -> None:
        """A snippet.log event contains the id and the name of the module that
        logged it, along with the text."""
        self._run_probe({})
        history = self.agent.ok("event.history", prefixes=["snippet.log"], limit=32)
        entries = history if isinstance(history, list) else history.get("events", [])
        mine = [e for e in entries
                if "protocol probe reporting" in json.dumps(e.get("data", {}))]
        self.assertTrue(mine, "the probe's log did not reach the event history")
        data = mine[-1].get("data", {})
        self.assertIn("moduleId", data)
        self.assertIn("moduleName", data)

    def test_a_command_the_application_registered_answers(self) -> None:
        """A command listed by help may still be unreachable, so the test calls
        one and reads the answer."""
        state = self.agent.ok("cube.state")
        self.assertIn("angleDegrees", state)
        self.assertIn("frameIndex", state)


if __name__ == "__main__":
    unittest.main()
