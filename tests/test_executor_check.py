"""The declared-executor check (src/agent/modules/executor_check.cpp) in a host
built before the descriptor's executor field.

These cases drive private hosts started from RUNTIME_AGENT_UNMODIFIED_HOST,
the file of such a host, and are skipped when none is named. The check is
built against that host's interface (agentctl compile --host), whose record a
patch-service module publishes in a host started once for the build; the
hosts the cases run in have no patch-service module, except the one case that
shows the two do not interfere. The modules it keeps to a declaration are the
keepers of tests/test_module_reload.py, stamped with that host's build id.

  - installed, the check wraps the host's snippet.run and snippet.release
    handlers: a module declaring render runs and is released there when the
    request names no executor, and a request naming gui is refused with
    wrong_executor, in the words of src/agent/declared_executor.h, and kept in
    the check's status, which answers every refusal in pages;
  - a module declaring no executor is run wherever the request says;
  - released, the check puts both handlers back, and the host runs a module
    wherever the request says again;
  - a second generation through agentctl reload takes over, with the counts;
  - a generation that another has wrapped since refuses to be released first;
  - in a host built from this tree, which keeps to declarations itself, the
    check installs nothing.
"""

from __future__ import annotations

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
from test_module_reload import KEEPER  # noqa: E402

from agentctl import AgentClient, ProtocolError  # noqa: E402

UNMODIFIED = os.environ.get("RUNTIME_AGENT_UNMODIFIED_HOST")
CHECK_SOURCE = ROOT / "src" / "agent" / "modules" / "executor_check.cpp"
RESTORE_SOURCE = ROOT / "src" / "agent" / "modules" / "command_restore.cpp"
BRIDGE = BUILD / "agent_patch_bind_bridge.so"
RUN_REFUSAL = ("this module declares the render executor in its descriptor, so it runs only there; run it "
               "with executor render, or leave the executor out")
# Closes the modal dialog in front, from inside its event loop.
CLOSER = r"""#include "agent/agent_abi.h"
#include <QApplication>
#include <QWidget>
namespace {
void run(const RuntimeAgentHost* host)
{
    QWidget* modal = QApplication::activeModalWidget();
    if (modal != nullptr) {
        modal->close();
    }
    host->complete_json(host->invocation_context, modal != nullptr ? "{\"closed\":true}" : "{\"closed\":false}");
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "modal closer", &run, nullptr,
                                     "gui"};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""
RELEASE_REFUSAL = ("this module declares the render executor in its descriptor, so it releases only there; "
                   "leave the executor out")


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def agentctl(*args: str) -> dict:
    done = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", *args],
                          capture_output=True, text=True, timeout=240)
    if done.returncode != 0:
        raise AssertionError(done.stdout + done.stderr)
    return json.loads(done.stdout) if done.stdout.strip() else {}


class Checked(unittest.TestCase):
    """Helpers shared by the old host's and this tree's host's cases."""

    host: Host

    def start(self, request: dict | None = None, executor: str | None = None, module: str = "") -> dict:
        params: dict = {"moduleId": module, "request": request or {}}
        if executor is not None:
            params["executor"] = executor
        started = self.host.ok("snippet.run", **params)
        finished = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(finished["outcome"], "completed", finished)
        return {"started": started, "result": finished.get("result")}

    def release(self, module: str, executor: str | None = None, outcome: str = "completed") -> dict:
        params: dict = {"moduleId": module}
        if executor is not None:
            params["executor"] = executor
        started = self.host.ok("snippet.release", **params)
        finished = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(finished["outcome"], outcome, finished)
        return {"started": started, "data": finished}

    def refused(self, command: str, **params: object) -> ProtocolError:
        with self.assertRaises(ProtocolError) as refused:
            self.host.ok(command, **params)
        self.assertEqual(refused.exception.code, "wrong_executor", refused.exception)
        return refused.exception


@unittest.skipUnless(UNMODIFIED, "RUNTIME_AGENT_UNMODIFIED_HOST names no host built before the executor field")
@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class OlderHost(Checked):
    @classmethod
    def setUpClass(cls) -> None:
        cls.scratch = tempfile.TemporaryDirectory(prefix="qtra-executor-check-")
        cls.folder = Path(cls.scratch.name)
        (cls.folder / "keeper.cpp").write_text(KEEPER)
        cls.check = cls.folder / "executor-check.so"
        cls.restore = cls.folder / "command-restore.so"
        build_host = cls.folder / "build-host"
        build_host.mkdir()
        host = Host(build_host, Path(UNMODIFIED))
        try:
            # The patch-service module publishes the host's record, which the
            # check is built against.
            bridge = build_host / "bridge.so"
            shutil.copyfile(BRIDGE, bridge)
            module = host.ok("snippet.load", path=str(bridge))["moduleId"]
            if not host.run(module, {}).get("moduleCheck"):
                raise unittest.SkipTest("the patch-service module was built without this host's record")
            agentctl("compile", str(CHECK_SOURCE), "--host", str(host.socket), "--output", str(cls.check))
            agentctl("compile", str(RESTORE_SOURCE), "--host", str(host.socket), "--output", str(cls.restore))
        finally:
            host.close()
        (cls.folder / "closer.cpp").write_text(CLOSER)
        cls.closer = cls.folder / "closer.so"
        agentctl("compile", "--compile-db", str(BUILD / "compile_commands.json"), "--context",
                 "snippets/inspect_cube.cpp", str(cls.folder / "closer.cpp"), "--output", str(cls.closer),
                 "--host-binary", UNMODIFIED)
        cls.keepers = {}
        for file, name, extra in (("render.so", "render keeper", ["--extra=-DKEEPER_EXECUTOR=\"render\""]),
                                  ("undeclared.so", "undeclared keeper",
                                   ["--extra=-DKEEPER_EXECUTOR=\"gui\"", "--extra=-DKEEPER_NO_DESCRIBE"])):
            output = cls.folder / file
            agentctl("compile", "--compile-db", str(BUILD / "compile_commands.json"), "--context",
                     "snippets/inspect_cube.cpp", str(cls.folder / "keeper.cpp"), "--output", str(output),
                     f'--extra=-DKEEPER_NAME="{name}"', *extra, "--host-binary", UNMODIFIED)
            cls.keepers[file] = output

    @classmethod
    def tearDownClass(cls) -> None:
        cls.scratch.cleanup()

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.host = Host(self.directory, Path(UNMODIFIED))
        self.addCleanup(self.host.close)

    def load(self, path: Path, name: str) -> str:
        copy = self.directory / name
        shutil.copyfile(path, copy)
        return str(self.host.ok("snippet.load", path=str(copy))["moduleId"])

    def install(self, name: str = "check.so") -> str:
        check = self.load(self.check, name)
        installed = self.start({}, module=check)["result"]
        self.assertTrue(installed["installed"], installed)
        self.assertFalse(installed["hostKeepsItself"], installed)
        # Run from the event loop, with no handler on the stack around it.
        self.assertEqual(installed["dispatchDepth"], 0, installed)
        return check

    def status(self, check: str) -> dict:
        return self.start({"action": "status"}, module=check)["result"]

    def keep_to_the_declaration(self, check: str) -> None:
        render = self.load(self.keepers["render.so"], "render.so")
        # Named another executor: refused, and nothing ran.
        refused = self.refused("snippet.run", moduleId=render, executor="gui", request={"value": "v"})
        self.assertIn(RUN_REFUSAL, str(refused))
        # Named the declared one, or none: run there.
        self.assertEqual(self.start({"value": "named"}, "render", render)["result"]["value"], "named")
        unnamed = self.start({"value": "unnamed"}, None, render)
        self.assertEqual((unnamed["started"]["executor"], unnamed["result"]["value"]), ("render", "unnamed"))
        # The same for release.
        refused = self.refused("snippet.release", moduleId=render, executor="gui")
        self.assertIn(RELEASE_REFUSAL, str(refused))
        self.assertEqual(self.release(render)["started"]["executor"], "render")
        self.start({"value": "again"}, None, render)
        self.assertEqual(self.release(render, "render")["started"]["executor"], "render")

        status = self.status(check)
        self.assertEqual(status["refusedTotal"], 2, status)
        self.assertEqual([(r["moduleId"], r["verb"], r["asked"], r["declared"]) for r in status["refusals"]],
                         [(render, "snippet.run", "gui", "render"), (render, "snippet.release", "gui", "render")])
        self.assertTrue(all(r["at"] for r in status["refusals"]))
        # Five of the keeper's requests, and the status request itself.
        self.assertEqual(status["keptToDeclared"], 5 + 1, status)

        # A module that declares none runs wherever the request says.
        undeclared = self.load(self.keepers["undeclared.so"], "undeclared.so")
        self.assertEqual(self.start({"value": "g"}, "gui", undeclared)["started"]["executor"], "gui")
        self.assertEqual(self.start({"value": "r"}, "render", undeclared)["started"]["executor"], "render")

    def test_the_check_keeps_modules_to_their_declared_executor_and_its_release_restores_the_host(self) -> None:
        before = self.host.ok("help")
        check = self.install()
        self.keep_to_the_declaration(check)

        released = self.release(check)["data"]["result"]
        self.assertFalse(released["installed"], released)
        self.assertEqual(self.host.ok("help"), before)
        # The host runs a module wherever the request says again.
        render = self.load(self.keepers["render.so"], "render-after.so")
        self.assertEqual(self.start({"value": "v"}, "gui", render)["started"]["executor"], "gui")
        self.assertEqual(self.release(render, "gui")["started"]["executor"], "gui")
        # The installed mark is gone, and the counts were handed over.
        with self.assertRaises(ProtocolError):
            self.host.ok("stash.get", key="declared executor check/installed")
        handed = json.loads(__import__("base64").b64decode(
            self.host.ok("stash.get", key="declared executor check/handover")["base64"]))
        self.assertEqual([r["verb"] for r in handed["refusals"]], ["snippet.run", "snippet.release"], handed)

    def test_every_refusal_is_kept_and_read_in_pages(self) -> None:
        check = self.install()
        render = self.load(self.keepers["render.so"], "render.so")
        for _ in range(40):
            self.refused("snippet.run", moduleId=render, executor="gui", request={})
        newest = self.status(check)
        self.assertEqual((newest["refusedTotal"], newest["refusalsFrom"], len(newest["refusals"])), (40, 8, 32))
        first = self.start({"action": "status", "from": 0, "count": 5}, module=check)["result"]
        self.assertEqual((first["refusalsFrom"], len(first["refusals"])), (0, 5))
        self.assertEqual(first["refusals"][0]["at"] <= newest["refusals"][-1]["at"], True)
        rest = self.start({"action": "status", "from": 35, "count": 100}, module=check)["result"]
        self.assertEqual((rest["refusalsFrom"], len(rest["refusals"])), (35, 5))

    def test_the_install_waits_for_a_handler_in_a_nested_event_loop(self) -> None:
        check = self.load(self.check, "check.so")
        render = self.load(self.keepers["render.so"], "render.so")
        closer = self.load(self.closer, "closer.so")
        help_before = self.host.ok("help")
        # Another client triggers the About action, whose handler waits in the
        # modal dialog's event loop; its answer comes when the dialog closes.
        other = AgentClient(str(self.host.socket), timeout=20)
        other.connect()
        self.addCleanup(other.close)
        other.send({"id": "about", "command": "action.trigger", "params": {"objectName": "actionAbout"}})
        deadline = time.monotonic() + 10
        while self.status(check)["dispatchDepth"] == 0:
            self.assertLess(time.monotonic(), deadline, "the About dialog did not open")
            time.sleep(0.05)
        self.assertEqual(self.status(check)["dispatchDepth"], 1)

        started = self.host.ok("snippet.run", moduleId=check, request={})
        refused = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(refused["outcome"], "failed", refused)
        self.assertIn("dispatch depth 1", refused["error"])
        self.assertFalse(self.status(check)["installed"])
        self.assertEqual(self.host.ok("help"), help_before)
        # Nothing was wrapped: the host runs the module where the request says.
        self.assertEqual(self.start({"value": "v"}, "gui", render)["started"]["executor"], "gui")

        # Closed, the dialog's handler returns, and the install goes through.
        self.assertTrue(self.start({}, module=closer)["result"]["closed"])
        # Its client receives events too; the answer is the message with its id.
        while (answer := other.receive()).get("id") != "about":
            pass
        self.assertTrue(answer["ok"], answer)
        self.assertTrue(self.start({}, module=check)["result"]["installed"])
        self.refused("snippet.run", moduleId=render, executor="gui", request={})

    def test_loading_the_restore_module_puts_the_hosts_handlers_back(self) -> None:
        help_before = self.host.ok("help")
        check = self.install()
        render = self.load(self.keepers["render.so"], "render.so")
        self.refused("snippet.run", moduleId=render, executor="gui", request={})
        # Loaded, not run: its load alone puts both handlers back.
        restore = self.load(self.restore, "restore.so")
        self.assertEqual(self.start({"value": "v"}, "gui", render)["started"]["executor"], "gui")
        self.assertEqual(self.release(render, "gui")["started"]["executor"], "gui")
        self.assertEqual(self.host.ok("help"), help_before)
        answer = self.start({}, module=restore)["result"]
        self.assertEqual([(c["command"], c["restored"], c["heldTheHostsOwn"]) for c in answer["commands"]],
                         [("snippet.run", True, False), ("snippet.release", True, False)], answer)
        # The check still counts itself installed, sees the host's own handlers,
        # and its release only marks it released.
        status = self.status(check)
        self.assertTrue(status["installed"], status)
        self.assertEqual(status["entries"], {"snippet.run": "the host's own handler",
                                             "snippet.release": "the host's own handler"})
        self.assertFalse(self.release(check)["data"]["result"]["installed"])
        self.assertEqual(self.start({"value": "w"}, "gui", render)["started"]["executor"], "gui")
        self.assertEqual(self.host.ok("help"), help_before)

    def test_with_a_patch_service_module_installed_first(self) -> None:
        bridge = self.load(BRIDGE, "bridge.so")
        self.assertTrue(self.host.run(bridge, {})["redirected"])
        check = self.install()
        self.keep_to_the_declaration(check)
        self.release(check)

    def test_a_second_generation_through_reload_takes_over(self) -> None:
        first = self.install()
        render = self.load(self.keepers["render.so"], "render.so")
        self.refused("snippet.run", moduleId=render, executor="gui", request={})
        second_file = self.directory / "check-2.so"
        shutil.copyfile(self.check, second_file)
        report = agentctl("--socket", str(self.host.socket), "reload", str(second_file))
        second = str(report["loaded"]["moduleId"])
        self.assertEqual(report["supersedes"], first, report)
        self.assertEqual(self.host.ok("stash.get", key="declared executor check/installed")["moduleId"], second)
        self.assertFalse(self.status(first)["installed"])
        status = self.status(second)
        self.assertTrue(status["installed"], status)
        self.assertEqual(status["refusedTotal"], 1, status)
        self.refused("snippet.run", moduleId=render, executor="gui", request={})
        self.assertEqual(self.status(second)["refusedTotal"], 2)

    def test_a_generation_wrapped_by_a_later_one_is_released_after_it(self) -> None:
        first = self.install("first.so")
        second = self.install("second.so")
        refused = self.release(first, outcome="failed")["data"]
        self.assertIn("released first", refused["error"], refused)
        render = self.load(self.keepers["render.so"], "render.so")
        self.refused("snippet.run", moduleId=render, executor="gui", request={})
        self.release(second)
        self.release(first)
        self.assertEqual(self.start({"value": "v"}, "gui", render)["started"]["executor"], "gui")


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class HostThatKeepsItself(Checked):
    def test_nothing_is_installed(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        check = str(self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_executor_check.so"))["moduleId"])
        answer = self.start({}, module=check)["result"]
        self.assertEqual((answer["installed"], answer["hostKeepsItself"]), (False, True), answer)
        self.assertIn("keeps to declared executors itself", answer["note"])
        self.release(check)

    def test_the_restore_module_puts_back_handlers_nobody_wrapped(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        help_before = self.host.ok("help")
        restore = str(self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_command_restore.so"))["moduleId"])
        answer = self.start({}, module=restore)["result"]
        self.assertEqual([(c["command"], c["restored"], c["heldTheHostsOwn"]) for c in answer["commands"]],
                         [("snippet.run", True, True), ("snippet.release", True, True)], answer)
        self.assertEqual(self.host.ok("help"), help_before)


if __name__ == "__main__":
    unittest.main()
