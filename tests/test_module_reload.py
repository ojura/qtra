"""agentctl brings a manifest's modules up in a host, and reloads them with
their state.

The modules here are small "keepers" built in the test from one source: each
holds one value, hands it over through the host's stash
(include/agent/module_handover.h) and declares its executor. A keeper built
with KEEPER_NO_CONVENTIONS does not do any of that, as most sample snippets do
not, and KEEPER_NO_EXECUTOR leaves only the executor out. KEEPER_BUILD numbers
a build in the keeper's answer, so a test can build changed code. KEEPER_KEEP
declares the parts of the keeper that must survive a change (QTRA_KEEP): its
value and the cube's view object. A keeper built with KEEPER_SHARED joins an
object shared with the other keepers (include/agent/shared_object.h), and the
object's class is in the test's counter.h. `agentctl up` starts a host of the
test's own on a private display, with freed memory poisoned so that a release
that touches a destroyed object crashes the host in the test that releases it.
"""

from __future__ import annotations

import base64
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from agentctl import AgentClient, ProtocolError  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests  # noqa: E402

from compile_snippet import preset_tree  # noqa: E402
import module_interface  # noqa: E402
BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))

KEEPER = r"""#include "agent/agent_abi.h"
#include "agent/module_handover.h"
#include <QJsonObject>
#ifdef KEEPER_SHARED
#include "counter.h"
#include <QCoreApplication>
#endif
namespace {
QString value; bool installed = false, cameUp = false;
#ifdef KEEPER_SHARED
// Lives exactly as long as this generation's join.
QObject* joinKeeper = nullptr;
#endif
module_handover::Keeper keeper;
QJsonObject handover() { return {{"value", value}, {"installed", installed}}; }
#ifdef KEEPER_NO_CONVENTIONS
#define KEEPER_NO_EXECUTOR
constexpr bool conventions = false;
#else
constexpr bool conventions = true;
#endif
#ifdef KEEPER_NO_EXECUTOR
constexpr const char* declared = nullptr;
#else
constexpr const char* declared = KEEPER_EXECUTOR;
#endif
#ifndef KEEPER_BUILD
#define KEEPER_BUILD 1
#endif
void release(const RuntimeAgentHost* host)
{
    if (!installed) { host->complete_json(host->invocation_context, "{\"removed\":false}"); return; }
    if (conventions) keeper.writeLast(handover());
    installed = false; cameUp = false;
#ifdef KEEPER_SHARED
    delete joinKeeper; joinKeeper = nullptr;
#endif
    if (conventions) module_handover::markReleased(host, KEEPER_NAME);
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}
void run(const RuntimeAgentHost* host)
{
    QJsonObject request = module_handover::request(host);
    if (conventions) keeper.attach(host, KEEPER_NAME);
    if (request.value("handover").toBool()) { module_handover::complete(host, handover()); return; }
    if (request.value("fail").toBool()) { host->fail(host->invocation_context, "asked to fail"); return; }
    const bool comingUp = !cameUp;
    if (conventions && comingUp) request = module_handover::withHandover(module_handover::handed(host, KEEPER_NAME), request);
    if (request.contains("value")) value = request.value("value").toString();
    installed = true;
#ifdef KEEPER_SHARED
    if (!joinKeeper) {
        joinKeeper = new QObject;
        Counter::acquire(QCoreApplication::instance(), joinKeeper);
    }
#endif
    if (conventions) module_handover::markInstalled(host, KEEPER_NAME);
    cameUp = true;
    if (conventions) keeper.write(handover());
    module_handover::complete(host, {{"value", value}, {"build", KEEPER_BUILD}});
}
#ifdef KEEPER_KEEP
// What a change keeps of a keeper: its value, and the cube's view object.
QTRA_KEEP(R"({"objects": ["cubeView"], "requests": [{"request": {"handover": true}, "fields": {"value": "equal"}}]})");
#endif
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), KEEPER_NAME, &run, &release,
                                     declared};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""


# The class shared by the keepers built with KEEPER_SHARED. Its object is a
# child of the application object.
COUNTER = r"""#pragma once
#include "agent/shared_object.h"
class Counter final : public QObject {
    QTRA_SHARED_OBJECT("keeperCounter");
public:
    explicit Counter(QObject* host) : QObject(host) {}
    // Counts the joins and, as the scene and the booth's registries do
    // (include/demo/registries.h), deletes itself when the last one ends, so a
    // counter of an older identity goes with the last keeper of that identity.
    static Counter* acquire(QObject* host, QObject* keeper)
    {
        Counter* counter = qtra::join<Counter>(host, keeper, [host](const QList<QObject*>&) { return new Counter(host); });
        ++counter->joins;
        QObject::connect(keeper, &QObject::destroyed, counter, [counter] { if (--counter->joins == 0) delete counter; });
        return counter;
    }
    int joins = 0;
};
"""


def private_environment(display: OwnDisplay, folder: Path) -> dict:
    environment = child_environment(display)
    environment["XDG_CONFIG_HOME"] = str(folder / "config")
    return environment


def agentctl(environment: dict, socket: Path, *args: str) -> tuple[int, dict]:
    done = subprocess.run([sys.executable, str(ROOT / "tools/agentctl.py"), "--socket", str(socket), "--timeout", "30",
                           "--compact", *args], env=environment, capture_output=True, text=True, timeout=200)
    try:
        return done.returncode, json.loads(done.stdout)
    except ValueError:
        return done.returncode, {"stdout": done.stdout, "stderr": done.stderr}


@unittest.skipUnless(can_draw(), "a private display is required")
class ModuleReload(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="qtra-reload-")
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.build = self.folder / "build"
        self.build.mkdir()
        # The build folder's host is the test process's copy of the build's
        # host, so a relink of the build's file during the run does not change
        # the hosts started here by agentctl up.
        (self.build / "qt_runtime_cube").symlink_to(host_for_tests(BUILD / "qt_runtime_cube"))
        (self.folder / "keeper.cpp").write_text(KEEPER)
        self.display = OwnDisplay()
        self.assertIsNotNone(self.display.start())
        self.addCleanup(self.display.stop)
        self.environment = private_environment(self.display, self.folder)
        self.socket = self.folder / "agent.sock"
        self.pids: set[int] = set()
        self.addCleanup(self.stop_hosts)
        # How each keeper file was built, and the number of the last build.
        self.builds: dict[str, tuple[str, str, tuple[str, ...]]] = {}
        self.build_number = 1

    def build_keeper(self, file: str, name: str, executor: str = "gui", *extra: str) -> Path:
        self.builds[file] = (name, executor, extra)
        output = self.build / file
        compiled = subprocess.run(
            [sys.executable, str(ROOT / "tools/agentctl.py"), "--compact", "compile", "--compile-db", str(BUILD / "compile_commands.json"),
             "--context", "snippets/inspect_cube.cpp", str(self.folder / "keeper.cpp"),
             "--output", str(output), f'--extra=-DKEEPER_NAME="{name}"',
             f'--extra=-DKEEPER_EXECUTOR="{executor}"', *(f"--extra={token}" for token in extra)],
            capture_output=True, text=True, timeout=200)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        return output

    def stop_hosts(self) -> None:
        for pid in self.pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

    def up(self, manifest: dict, *variables: str, code: int = 0, stash: Path | None = None) -> dict:
        path = self.folder / "manifest.json"
        path.write_text(json.dumps(manifest))
        status, report = agentctl(self.environment, self.socket, "up", str(path), "--build-dir", str(self.build),
                                  "--log", str(self.folder / "host.log"), *(f"--var={v}" for v in variables),
                                  *(("--stash-file", str(stash)) if stash else ()))
        self.assertEqual(status, code, report)
        self.pids.add(report["pid"])
        return report

    def client(self) -> AgentClient:
        client = AgentClient(str(self.socket), timeout=20)
        client.connect()
        self.addCleanup(client.close)
        return client

    def run_module(self, client: AgentClient, module: str, executor: str = "gui", **request) -> dict:
        operation = client.request("snippet.run", {"moduleId": module, "executor": executor, "request": request})
        result = client.wait_for_operation(operation["operationId"], timeout=20)["data"]
        self.assertEqual(result["outcome"], "completed", result)
        return result["result"]

    def change(self, *files: str) -> None:
        """Build each keeper file again with changed code, so its answer
        reports another build number (KEEPER_BUILD)."""
        self.build_number += 1
        for file in files:
            name, executor, extra = self.builds[file]
            extra = tuple(token for token in extra if not token.startswith("-DKEEPER_BUILD="))
            self.build_keeper(file, name, executor, *extra, f"-DKEEPER_BUILD={self.build_number}")

    def keepers(self) -> dict:
        for file, name, executor in (("a.so", "keeper a", "gui"), ("b.so", "keeper b", "render"), ("c.so", "keeper c", "gui")):
            self.build_keeper(file, name, executor)
        return {"host": "qt_runtime_cube",
                "modules": [{"path": "a.so", "request": {"value": {"$var": "a"}}},
                            {"path": "b.so", "request": {"value": "from the manifest"}},
                            {"path": "c.so", "request": {"value": {"$var": "unset"}}}]}

    def test_up_plans_on_a_host_without_an_interface_record_and_reports_its_refusal(self) -> None:
        # When the host binary does not contain an interface record, agentctl
        # does not find a record to check against, and that answer must not
        # stop up's plan. agentctl, run as a script, registers itself under its
        # module name, so the module that reads the record catches agentctl's
        # ProtocolError (tests/test_tool_modules.py). The host itself then
        # refuses a module because it cannot compare the module's interface,
        # and up reports that refusal. The host here is a copy of the built one
        # with its record taken out, like a host built where CMake did not find
        # Python.
        host = self.build / "qt_runtime_cube"
        host.unlink()
        subprocess.run(["objcopy", "--remove-section", module_interface.SECTION,
                        str(host_for_tests(BUILD / "qt_runtime_cube")), str(host)], check=True)
        self.build_keeper("a.so", "keeper a")
        manifest = {"host": "qt_runtime_cube", "modules": [{"path": "a.so", "request": {"value": "here"}}]}
        self.up({"host": "qt_runtime_cube", "modules": []})
        (self.folder / "manifest.json").write_text(json.dumps(manifest))
        status, plan = agentctl(self.environment, self.socket, "up", "--plan", str(self.folder / "manifest.json"),
                                "--build-dir", str(self.build))
        self.assertEqual(status, 0, plan)
        self.assertTrue(plan["plan"])
        self.assertIsNone(plan["hostRecord"]["from"], plan)
        self.assertEqual([m["action"] for m in plan["modules"]], ["would load"])
        status, refused = agentctl(self.environment, self.socket, "up", str(self.folder / "manifest.json"),
                                   "--build-dir", str(self.build))
        self.assertNotEqual(status, 0, refused)
        # The refusal came after up read the host, so its answer holds the
        # error together with the checks of the host after the refusal, and
        # those checks show that the host did not change.
        self.assertIn("does not contain an interface record", refused["error"], refused)
        self.assertTrue(refused["checks"]["passed"], refused["checks"])

    def test_up_loads_reuses_replaces_and_recovers_after_a_crash(self) -> None:
        manifest = self.keepers()
        first = self.up(manifest, "a=first")
        self.assertTrue(first["started"])
        self.assertEqual([m["action"] for m in first["modules"]], ["loaded"] * 3)
        client = self.client()
        modules = {str(m["id"]): m for m in client.request("module.list", {})}
        ids = {m["path"]: m["id"] for m in first["modules"]}
        for module in first["modules"]:
            with self.subTest(module=module["path"]):
                record = modules[module["id"]]
                self.assertEqual(Path(record["path"]).parent, self.build / "runtime-snippets")
                self.assertEqual(record["lastExecutor"], {"a.so": "gui", "b.so": "render", "c.so": "gui"}[module["path"]])
                self.assertEqual(module["executor"]["source"], "descriptor")
                name = record["name"]
                self.assertEqual(client.request("stash.get", {"key": f"{name}/installed"})["moduleId"], module["id"])
        self.assertEqual([m["result"]["value"] for m in first["modules"]], ["first", "from the manifest", ""])

        second = self.up(manifest)
        self.assertFalse(second["started"])
        self.assertEqual([(m["action"], m["id"]) for m in second["modules"]],
                         [("reused", ids["a.so"]), ("reused", ids["b.so"]), ("reused", ids["c.so"])])

        self.run_module(client, ids["b.so"], "render", value="changed live")
        self.change("b.so")
        third = self.up(manifest, "a=ignored, a has a predecessor")
        actions = {m["path"]: m for m in third["modules"]}
        self.assertEqual(actions["b.so"]["action"], "replaced")
        self.assertEqual(actions["b.so"]["current"], ids["b.so"])
        self.assertEqual(actions["b.so"]["result"]["value"], "changed live")
        self.assertEqual((actions["a.so"]["action"], actions["c.so"]["action"]), ("reused", "reused"))

        self.change("a.so", "b.so", "c.so")
        fourth = self.up(manifest, "a=ignored")
        self.assertEqual([m["action"] for m in fourth["modules"]], ["replaced"] * 3)
        self.assertEqual([m["result"]["value"] for m in fourth["modules"]], ["first", "changed live", ""])

        # A crash takes the stash with the host; the manifest's requests
        # bring the modules back.
        os.kill(fourth["pid"], signal.SIGKILL)
        time.sleep(.5)
        recovered = self.up(manifest, "a=after the crash")
        self.assertTrue(recovered["started"])
        self.assertNotEqual(recovered["pid"], fourth["pid"])
        self.assertEqual([m["action"] for m in recovered["modules"]], ["loaded"] * 3)
        self.assertEqual([m["result"]["value"] for m in recovered["modules"]], ["after the crash", "from the manifest", ""])

    def test_up_keeps_a_rebuild_of_the_same_code_and_replaces_changed_code(self) -> None:
        # A module built again from unchanged code after a commit differs from
        # the installed generation's file in its record's revision, and after
        # an edit that moved only line numbers it also differs in its build ID
        # and debug information. up keeps the installed generation and reports
        # how the files differ, and a build of changed code replaces it.
        manifest = {"host": "qt_runtime_cube", "modules": [{"path": "a.so", "request": {"value": "kept"}}]}
        self.build_keeper("a.so", "keeper a")
        first = self.up(manifest)
        installed = first["modules"][0]["id"]
        source = self.folder / "keeper.cpp"
        source.write_text("\n" + KEEPER)
        self.build_keeper("a.so", "keeper a")
        record = module_interface.read(self.build / "a.so")
        module_interface.embed(self.build / "a.so", {**record, "revision": {"commit": "1" * 40, "differsFromCommit": []}})

        status, plan = agentctl(self.environment, self.socket, "up", "--plan", str(self.folder / "manifest.json"),
                                "--build-dir", str(self.build))
        self.assertEqual(status, 0, plan)
        (entry,) = plan["modules"]
        self.assertEqual(entry["action"], "would reuse", entry)
        self.assertIn("revision", entry["sameCodeDespite"])
        self.assertIn("build ID", entry["sameCodeDespite"])
        self.assertNotIn("codeDiffers", entry)
        kept = self.up(manifest)
        self.assertEqual([(m["action"], m["id"]) for m in kept["modules"]], [("reused", installed)])
        self.assertIn("revision", kept["modules"][0]["sameCodeDespite"])

        self.change("a.so")
        status, plan = agentctl(self.environment, self.socket, "up", "--plan", str(self.folder / "manifest.json"),
                                "--build-dir", str(self.build))
        (entry,) = plan["modules"]
        self.assertEqual(entry["action"], "would replace", entry)
        self.assertIn("mapped section .text", entry["codeDiffers"])
        replaced = self.up(manifest)
        (module,) = replaced["modules"]
        self.assertEqual((module["action"], module["current"]), ("replaced", installed))
        self.assertEqual(module["result"], {"value": "kept", "build": self.build_number})

    def test_a_reload_of_several_modules_hands_all_over_before_any_new_one_runs(self) -> None:
        manifest = self.keepers()
        ids = {m["path"]: m["id"] for m in self.up(manifest, "a=one")["modules"]}
        client = self.client()
        self.run_module(client, ids["c.so"], value="three")
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"), str(self.build / "c.so"))
        self.assertEqual(code, 0, report)
        first, second = report["reloads"]
        self.assertEqual((first["supersedes"], second["supersedes"]), (ids["a.so"], ids["c.so"]))
        self.assertEqual([r["finished"]["data"]["result"]["value"] for r in report["reloads"]], ["one", "three"])
        # c was handed over before a: its release came first.
        released = {r["handover"]["moduleId"]: int(r["handover"]["started"]["operationId"]) for r in report["reloads"]}
        self.assertLess(released[ids["c.so"]], released[ids["a.so"]])

    def test_reload_and_up_report_the_handover_each_new_generation_reads(self) -> None:
        # Each result's handedOver is the stash entry written by
        # module_handover.h, read just before the new generation ran. It is
        # null for a first load and the outgoing generation's record for a
        # replacement.
        manifest = self.keepers()
        first = self.up(manifest, "a=one")
        self.assertEqual([m["handedOver"] for m in first["modules"]], [None, None, None])
        ids = {m["path"]: m["id"] for m in first["modules"]}
        client = self.client()
        self.run_module(client, ids["c.so"], value="three")
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"), str(self.build / "c.so"))
        self.assertEqual(code, 0, report)
        for result, path, key, value in zip(report["reloads"], ("a.so", "c.so"), ("keeper a/handover", "keeper c/handover"),
                                            ("one", "three")):
            with self.subTest(path=path):
                handed = result["handedOver"]
                self.assertEqual((handed["key"], handed["writer"], handed["record"]["value"]), (key, ids[path], value))
                self.assertEqual(handed["size"], len(json.dumps(handed["record"], separators=(",", ":"))))
                self.assertEqual(result["finished"]["data"]["result"]["value"], value)
        self.change("b.so")
        replaced = next(m for m in self.up(manifest)["modules"] if m["path"] == "b.so")
        self.assertEqual(replaced["action"], "replaced")
        self.assertEqual((replaced["handedOver"]["writer"], replaced["handedOver"]["record"]["value"]),
                         (ids["b.so"], "from the manifest"))

    def test_a_new_generation_that_fails_leaves_the_state_for_the_previous_one(self) -> None:
        ids = {m["path"]: m["id"] for m in self.up(self.keepers(), "a=kept")["modules"]}
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"), "--request", '{"fail": true}')
        self.assertEqual(code, 1, report)
        self.assertFalse(report["installed"])
        client = self.client()
        self.assertEqual(client.request("stash.get", {"key": "keeper a/handover"})["moduleId"], ids["a.so"])
        # The previous generation runs again and takes its state back.
        self.assertEqual(self.run_module(client, ids["a.so"])["value"], "kept")
        self.assertEqual(client.request("stash.get", {"key": "keeper a/installed"})["moduleId"], ids["a.so"])

    def test_the_installed_generation_is_the_one_the_host_reports_not_the_newest(self) -> None:
        manifest = self.keepers()
        ids = {m["path"]: m["id"] for m in self.up(manifest, "a=one")["modules"]}
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"))
        self.assertEqual(code, 0, report)
        new = str(report["loaded"]["moduleId"])
        # A generation loaded and never run is newer, and not current.
        client = self.client()
        stray_path = self.build / "runtime-snippets" / "a-000000000000.so"
        shutil.copy2(self.build / "a.so", stray_path)
        stray = str(client.request("snippet.load", {"path": str(stray_path)})["moduleId"])
        again = self.up(manifest)
        entry = next(m for m in again["modules"] if m["path"] == "a.so")
        self.assertEqual((entry["action"], entry["id"], entry["currentFrom"]), ("reused", new, "installed entry"))
        self.assertNotEqual(stray, new)
        self.assertNotEqual(ids["a.so"], new)
        # A request by name reaches the installed generation.
        code, by_name = agentctl(self.environment, self.socket, "run", "--name", "keeper a", "--request", '{"value": "by name"}')
        self.assertEqual(code, 0, by_name)
        self.assertEqual((by_name["moduleId"], by_name["found"]), (new, "installed entry"))
        self.assertEqual(by_name["finished"]["data"]["result"]["value"], "by name")

    def test_the_host_keeps_a_module_to_the_executor_its_descriptor_declares(self) -> None:
        self.build_keeper("declared.so", "declared keeper", "render")
        self.up({"host": "qt_runtime_cube", "modules": []})
        client = self.client()
        loaded = str(client.request("snippet.load", {"path": str(self.build / "declared.so")})["moduleId"])
        listed = {str(m["id"]): m for m in client.request("module.list", {})}[loaded]
        self.assertEqual(listed["declaredExecutor"], "render")
        with self.assertRaises(ProtocolError) as refused:
            client.request("snippet.run", {"moduleId": loaded, "executor": "gui", "request": {"value": "v"}})
        self.assertEqual(refused.exception.code, "wrong_executor")
        self.assertIn("render", str(refused.exception))
        started = client.request("snippet.run", {"moduleId": loaded, "request": {"value": "v"}})
        self.assertEqual(started["executor"], "render")
        self.assertEqual(client.wait_for_operation(started["operationId"], timeout=20)["data"]["outcome"], "completed")
        with self.assertRaises(ProtocolError) as refused:
            client.request("snippet.release", {"moduleId": loaded, "executor": "gui"})
        self.assertEqual(refused.exception.code, "wrong_executor")
        released = client.request("snippet.release", {"moduleId": loaded})
        self.assertEqual(released["executor"], "render")
        # A module that does not declare an executor runs on the executor given
        # in the request.
        self.build_keeper("undeclared.so", "undeclared keeper", "gui", "-DKEEPER_NO_EXECUTOR")
        other = str(client.request("snippet.load", {"path": str(self.build / "undeclared.so")})["moduleId"])
        self.assertIsNone({str(m["id"]): m for m in client.request("module.list", {})}[other]["declaredExecutor"])
        self.run_module(client, other, "gui", value="w")

    def test_a_module_that_does_not_declare_its_executor_runs_where_its_predecessor_ran(self) -> None:
        self.build_keeper("old.so", "old keeper", "render", "-DKEEPER_NO_EXECUTOR")
        report = self.up({"host": "qt_runtime_cube", "modules": []})
        client = self.client()
        loaded = str(client.request("snippet.load", {"path": str(self.build / "old.so")})["moduleId"])
        self.run_module(client, loaded, "render", value="v")
        code, reload = agentctl(self.environment, self.socket, "reload", str(self.build / "old.so"))
        self.assertEqual(code, 0, reload)
        self.assertEqual(reload["executor"]["source"], "recorded")
        self.assertEqual(reload["executor"]["executor"], "render")
        modules = {str(m["id"]): m for m in client.request("module.list", {})}
        self.assertEqual(modules[str(reload["loaded"]["moduleId"])]["lastExecutor"], "render")
        # Without a predecessor or a declaration, the request does not specify
        # an executor, the host decides, and the answer reports the host's
        # choice.
        self.build_keeper("lone.so", "lone keeper", "render", "-DKEEPER_NO_EXECUTOR")
        code, lone = agentctl(self.environment, self.socket, "reload", str(self.build / "lone.so"))
        self.assertEqual(code, 0, lone)
        self.assertEqual((lone["executor"]["source"], lone["executor"]["executor"]), ("host", "gui"))
        self.assertTrue(report["started"])

    def test_the_handover_entry_is_kept_current_by_the_installed_generation(self) -> None:
        ids = {m["path"]: m["id"] for m in self.up(self.keepers(), "a=first")["modules"]}
        client = self.client()

        def entry() -> tuple[str, dict]:
            got = client.request("stash.get", {"key": "keeper a/handover"})
            return str(got["moduleId"]), json.loads(base64.b64decode(got["base64"]))

        self.assertEqual(entry(), (ids["a.so"], {"value": "first", "installed": True}))
        self.run_module(client, ids["a.so"], value="changed")
        self.assertEqual(entry(), (ids["a.so"], {"value": "changed", "installed": True}))
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"))
        self.assertEqual(code, 0, report)
        new = str(report["loaded"]["moduleId"])
        # The new generation came up from the entry and keeps the entry.
        self.assertEqual(entry(), (new, {"value": "changed", "installed": True}))
        self.run_module(client, new, value="newer")
        self.assertEqual(entry(), (new, {"value": "newer", "installed": True}))

    def test_handed_over_state_survives_a_crash_of_the_host(self) -> None:
        # The keepers' handover entries are persisted
        # (module_handover::Keeper), and the host writes the stash file at most
        # every RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS, 250 ms: a change made
        # within that interval before a crash can be lost, and an older change
        # survives.
        manifest = self.keepers()
        stash = self.folder / "stash.json"
        first = self.up(manifest, "a=first", stash=stash)
        self.assertEqual((first["stash"]["restored"], first["stash"]["unreadable"]), ([], []))
        ids = {m["path"]: m["id"] for m in first["modules"]}
        client = self.client()
        self.run_module(client, ids["c.so"], value="kept")
        time.sleep(0.6)
        self.assertIn("keeper c/handover", [entry["key"] for entry in json.loads(stash.read_text())["entries"]])
        os.kill(first["pid"], signal.SIGKILL)
        time.sleep(.5)
        recovered = self.up(manifest, "a=after the crash", stash=stash)
        self.assertTrue(recovered["started"])
        self.assertIn("keeper c/handover", recovered["stash"]["restored"])
        self.assertEqual(recovered["stash"]["unreadable"], [])
        # c's manifest request does not give a value, so c comes up from the
        # restored handover. a's request gives one, and a request's own fields
        # take precedence over the handover.
        values = {m["path"]: m["result"]["value"] for m in recovered["modules"]}
        self.assertEqual((values["a.so"], values["c.so"]), ("after the crash", "kept"))

    def test_an_unreadable_stash_entry_is_reported_by_name_and_the_others_are_restored(self) -> None:
        manifest = self.keepers()
        stash = self.folder / "stash.json"
        good = base64.b64encode(json.dumps({"value": "from the file", "installed": True}).encode()).decode()
        stash.write_text(json.dumps({"entries": [
            {"key": "keeper c/handover", "moduleName": "keeper c", "base64": good},
            {"key": "keeper b/handover", "moduleName": "keeper b", "base64": "not base64!"}]}))
        report = self.up(manifest, "a=one", stash=stash)
        self.assertEqual((report["stash"]["restored"], report["stash"]["unreadable"]),
                         (["keeper c/handover"], ["keeper b/handover"]))
        self.assertEqual({m["path"]: m["result"]["value"] for m in report["modules"]}["c.so"], "from the file")
        client = self.client()
        self.assertEqual(client.request("hello", {})["stash"]["unreadable"], ["keeper b/handover"])
        self.assertEqual(client.request("stash.list", {})["unreadable"], ["keeper b/handover"])
        self.assertIn("keeper b/handover", (self.folder / "host.log").read_text())

    def test_a_module_without_the_conventions_stays_installed_until_its_successor_loads(self) -> None:
        # A module without the conventions does not declare an executor, write
        # an installed entry or hand anything over, like most sample snippets.
        self.build_keeper("plain.so", "plain keeper", "render", "-DKEEPER_NO_CONVENTIONS")
        manifest = {"host": "qt_runtime_cube", "modules": [{"path": "plain.so", "request": {"value": "from the manifest"}}]}
        self.up({"host": "qt_runtime_cube", "modules": []})
        client = self.client()
        copies = self.build / "runtime-snippets"
        copies.mkdir(exist_ok=True)

        def load_copy(suffix: str) -> str:
            copy = copies / f"plain-{suffix}.so"
            shutil.copy2(self.build / "plain.so", copy)
            return str(client.request("snippet.load", {"path": str(copy)})["moduleId"])

        installed = load_copy("000000000001")
        self.run_module(client, installed, "render", value="live")
        # A newer copy, loaded and never run, like the copy left by a reload
        # that stopped.
        unrun = load_copy("000000000002")
        self.assertGreater(int(unrun), int(installed))

        # The successor is not a shared object, so the host refuses to load it.
        (self.build / "plain.so").write_bytes(b"not a shared object")
        entry = self.up(manifest, code=1)["modules"][0]
        self.assertEqual((entry["action"], entry["current"], entry["installed"]), ("replaced", installed, False))
        self.assertIn("run completed", entry["currentFrom"])
        self.assertIn("did not load", entry["note"])
        self.assertNotIn("handover", entry)
        self.assertEqual(self.run_module(client, installed, "render", handover=True), {"value": "live", "installed": True})

        # Built again with changed code, the module replaces the installed
        # generation under the executor recorded for that generation. It runs
        # with the manifest's request, because the installed generation did not
        # hand anything over.
        self.change("plain.so")
        entry = self.up(manifest)["modules"][0]
        self.assertEqual((entry["action"], entry["current"], entry["installed"]), ("replaced", installed, True))
        self.assertEqual((entry["executor"]["executor"], entry["executor"]["source"]), ("render", "recorded"))
        self.assertEqual((entry["handover"]["moduleId"], entry["handover"]["outcome"]), (installed, "released"))
        self.assertEqual(self.run_module(client, installed, "render", handover=True), {"value": "live", "installed": False})
        self.assertEqual(self.run_module(client, entry["id"], "render", handover=True),
                         {"value": "from the manifest", "installed": True})

    def shared_keepers(self) -> dict:
        (self.folder / "counter.h").write_text(COUNTER)
        self.build_keeper("a.so", "keeper a", "gui", "-DKEEPER_SHARED")
        self.build_keeper("b.so", "keeper b", "gui", "-DKEEPER_SHARED")
        return {"host": "qt_runtime_cube", "modules": [{"path": "a.so", "request": {"value": "a"}},
                                                       {"path": "b.so", "request": {"value": "b"}}]}

    def shares(self, client: AgentClient) -> dict:
        return {str(m["id"]): m.get("shares") for m in client.request("module.list", {})}

    def test_a_change_to_a_shared_class_reloads_every_module_that_joins_it(self) -> None:
        ids = {m["path"]: m["id"] for m in self.up(self.shared_keepers())["modules"]}
        client = self.client()
        listed = self.shares(client)
        identity = listed[ids["a.so"]][0]["identity"]
        self.assertEqual(listed[ids["a.so"]], [{"object": "keeperCounter", "identity": identity, "split": False}])
        self.assertEqual(listed[ids["b.so"]], listed[ids["a.so"]])

        # The class changes and only a is rebuilt: the reload rebuilds b from
        # its own record and brings both up together, each from its handover.
        counter = self.folder / "counter.h"
        counter.write_text(COUNTER.replace("int joins = 0;", "int joins = 0;\n    int extra = 0;"))
        self.build_keeper("a.so", "keeper a", "gui", "-DKEEPER_SHARED")
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"))
        self.assertEqual(code, 0, report)
        # The counter of the old code went with its last joiner, so the
        # reload's checks find one identity in the index (tools/host_state.py).
        self.assertTrue(report["checks"]["passed"], report["checks"])
        shared = next(c for c in report["checks"]["results"] if c["check"] == "shared.index")
        self.assertEqual(list(shared["objects"]["keeperCounter"]), [report["sharedObjects"]["objects"]["keeperCounter"]])
        reloads = report["reloads"]
        self.assertEqual([r["supersedes"] for r in reloads], [ids["a.so"], ids["b.so"]])
        self.assertEqual([bool(r.get("sharedObject")) for r in reloads], [False, True])
        self.assertEqual([r["finished"]["data"]["result"]["value"] for r in reloads], ["a", "b"])
        changed = report["sharedObjects"]["objects"]["keeperCounter"]
        self.assertNotEqual(changed, identity)
        listed = self.shares(client)
        for reload in reloads:
            self.assertEqual(listed[str(reload["loaded"]["moduleId"])],
                             [{"object": "keeperCounter", "identity": changed, "split": False}])
        # The released generations' keepers went with their release.
        self.assertIsNone(listed[ids["a.so"]])
        self.assertIsNone(listed[ids["b.so"]])

    def test_a_split_is_listed_and_a_reload_keeps_one_only_when_allowed(self) -> None:
        manifest = self.shared_keepers()
        manifest["modules"] = manifest["modules"][:1]
        ids = {m["path"]: m["id"] for m in self.up(manifest)["modules"]}
        client = self.client()
        variant = self.build_keeper("c.so", "keeper c", "gui", "-DKEEPER_SHARED",
                                    "-DQTRA_SHARED_IDENTITY_VARIANT=other")
        copies = self.build / "runtime-snippets"
        copies.mkdir(exist_ok=True)
        shutil.copy2(variant, copies / "c-000000000001.so")
        c = str(client.request("snippet.load", {"path": str(copies / "c-000000000001.so")})["moduleId"])
        self.run_module(client, c, value="c")
        listed = self.shares(client)
        self.assertEqual([s["split"] for s in listed[ids["a.so"]] + listed[c]], [True, True])
        self.assertNotEqual(listed[ids["a.so"]][0]["identity"], listed[c][0]["identity"])

        # Reloading c rebuilds a, but a stays at its own identity, so the split
        # remains, and the reload is refused with every generation as it was.
        code, report = agentctl(self.environment, self.socket, "reload", str(variant))
        self.assertEqual(code, 1, report)
        self.assertIn("still joined at two identities", report["sharedObjects"]["refused"])
        self.assertEqual(self.run_module(client, c, handover=True), {"value": "c", "installed": True})
        code, report = agentctl(self.environment, self.socket, "reload", str(variant), "--allow-layout-split")
        self.assertEqual(code, 0, report)
        self.assertEqual([r["supersedes"] for r in report["reloads"]], [ids["a.so"], c])
        self.assertTrue(all(s["split"] for module in self.shares(client).values() for s in module or []))

    # The checks of the host before and after a change (tools/host_state.py).
    # reload and up read the host before their first write and after their
    # last, and the "checks" field of their report compares the two readings
    # against the parts of its state that each installed generation declares
    # must survive a change. Keepers built with KEEPER_KEEP declare their
    # value, and they answer {"handover": true} with that value without
    # changing anything.

    def kept(self, *files: str) -> dict:
        """Return the keepers' manifest, with `files` built to declare the
        state that must survive a change."""
        manifest = self.keepers()
        for file in files:
            name, executor, extra = self.builds[file]
            self.build_keeper(file, name, executor, *extra, "-DKEEPER_KEEP")
        return manifest

    @staticmethod
    def results(report: dict) -> dict:
        return {result["check"]: result for result in report["checks"]["results"]}

    def test_a_reload_checks_that_the_others_stayed_and_its_successor_came_up(self) -> None:
        manifest = self.kept("a.so", "b.so")
        loaded = self.up(manifest, "a=one")
        found = self.results(loaded)
        self.assertTrue(loaded["checks"]["passed"], loaded["checks"])
        self.assertEqual({found[f"successor:keeper {k}"]["outcome"] for k in "abc"}, {"passed"})
        self.assertEqual(found["keeper a#value"]["outcome"], "not compared", found["keeper a#value"])
        ids = {m["path"]: m["id"] for m in loaded["modules"]}

        self.change("a.so")
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"))
        self.assertEqual(code, 0, report)
        self.assertTrue(report["checks"]["passed"], report["checks"])
        found = self.results(report)
        for name in ("host", "stayed", "successor:keeper a", "patch.entries", "shared.index"):
            self.assertEqual(found[name]["outcome"], "passed", found[name])
        # The comparison covered exactly the modules that were not replaced: b
        # and c.
        self.assertEqual(found["stayed"]["compared"], 2)
        self.assertEqual((found["successor:keeper a"]["module"], found["successor:keeper a"]["replaces"]),
                         (str(report["loaded"]["moduleId"]), [ids["a.so"]]))
        self.assertEqual((found["keeper a#value"]["outcome"], found["keeper a#value"]["value"]), ("passed", "one"))
        self.assertEqual((found["keeper b#value"]["outcome"], found["keeper b#value"]["value"]),
                         ("passed", "from the manifest"))
        # Each reading sent each declaring generation its own request.
        self.assertEqual([(r["module"], r["moduleId"], r["request"]) for r in report["checks"]["requests"]["before"]],
                         [("keeper a", ids["a.so"], {"handover": True}), ("keeper b", ids["b.so"], {"handover": True})])
        self.assertEqual([r["moduleId"] for r in report["checks"]["requests"]["after"]],
                         [str(report["loaded"]["moduleId"]), ids["b.so"]])
        self.assertEqual(found["object:cubeView"]["outcome"], "passed", found["object:cubeView"])
        self.assertNotIn("rollback", report["checks"])

        # up replaces through the same reload and reports the same checks.
        self.change("b.so")
        replaced = self.up(manifest)
        self.assertTrue(replaced["checks"]["passed"], replaced["checks"])
        found = self.results(replaced)
        self.assertEqual(found["successor:keeper b"]["outcome"], "passed")
        self.assertEqual(found["stayed"]["compared"], 3)

    def test_a_kept_field_that_changes_fails_with_both_values(self) -> None:
        manifest = self.kept("a.so")
        ids = {m["path"]: m["id"] for m in self.up(manifest, "a=one")["modules"]}
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"),
                                "--request", '{"value": "two"}')
        self.assertEqual(code, 1, report)
        self.assertTrue(report["installed"], report)
        self.assertFalse(report["checks"]["passed"])
        found = self.results(report)
        self.assertEqual(found["keeper a#value"]["outcome"], "failed")
        self.assertEqual(found["keeper a#value"]["differences"], [{"field": "value", "before": "one", "after": "two"}])
        self.assertEqual(found["stayed"]["outcome"], "passed")
        # A rollback starts from the replaced generation, that generation's
        # file, and the handover used by the new generation when it came up.
        rollback, = report["checks"]["rollback"]
        self.assertEqual((rollback["outgoing"], rollback["incoming"]), (ids["a.so"], str(report["loaded"]["moduleId"])))
        self.assertEqual(rollback["file"], next(m["path"] for m in self.client().request("module.list", {})
                                                if str(m["id"]) == ids["a.so"]))
        self.assertEqual((rollback["handover"]["key"], rollback["handover"]["record"]["value"]), ("keeper a/handover", "one"))

    def test_an_expected_change_passes_and_one_that_did_not_happen_fails(self) -> None:
        manifest = self.kept("a.so", "b.so")
        self.up(manifest, "a=one")
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"),
                                "--request", '{"value": "two"}', "--expect-change", "keeper a#value")
        self.assertEqual(code, 0, report)
        found = self.results(report)
        self.assertEqual((found["keeper a#value"]["outcome"], found["keeper a#value"]["expectChange"]),
                         ("changed as planned", True))
        code, report = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"),
                                "--expect-change", "keeper b#value")
        self.assertEqual(code, 1, report)
        found = self.results(report)
        self.assertEqual(found["keeper b#value"]["outcome"], "failed")
        self.assertIn("unchanged", found["keeper b#value"]["note"])
        self.assertEqual(found["keeper a#value"]["outcome"], "passed")
        # A check that does not exist for the change is refused before anything
        # is loaded.
        before = len(self.client().request("module.list", {}))
        code, refused = agentctl(self.environment, self.socket, "reload", str(self.build / "a.so"),
                                 "--expect-change", "keeper z#other")
        self.assertEqual(code, 2, refused)
        self.assertIn("no such check", refused["stderr"])
        self.assertEqual(len(self.client().request("module.list", {})), before)

    def test_another_modules_binding_that_changes_during_a_reload_fails(self) -> None:
        import host_state
        from agentctl import reload_modules
        self.up(self.keepers(), "a=one")
        client = self.client()
        probe = self.build / "runtime-snippets" / "agent_snippet_bind_probe-000000000001.so"
        probe.parent.mkdir(exist_ok=True)
        shutil.copy2(BUILD / "agent_snippet_bind_probe.so", probe)
        binder = str(client.request("snippet.load", {"path": str(probe)})["moduleId"])
        self.run_module(client, binder)
        watch = host_state.Watch(client, timeout=20)
        watch.before()
        # Between the two readings, a module outside the reload lets go of its
        # binding.
        self.assertEqual(self.run_module(client, binder, release=True), {"released": True})
        code, results, _shared = reload_modules(client, [self.build / "a.so"], timeout=20, watch=watch)
        self.assertEqual(code, 0, results)
        checks = watch.after(host_state.changes_from(results))
        self.assertFalse(checks["passed"])
        found = self.results({"checks": checks})
        self.assertEqual(found["patch.entries"]["outcome"], "failed")
        self.assertTrue(any(d.get("field") == "bindings" and d["before"][0]["owner"] == binder
                            for d in found["patch.entries"]["differences"]), found["patch.entries"])
        self.assertEqual(found["stayed"]["outcome"], "passed", found["stayed"])

    def test_the_plan_lists_the_checks(self) -> None:
        manifest = self.kept("a.so")
        path = self.folder / "manifest.json"
        path.write_text(json.dumps(manifest))
        for started in (False, True):
            if started:
                self.up(manifest, "a=one")
                self.change("a.so")
            status, plan = agentctl(self.environment, self.socket, "up", "--plan", str(path),
                                    "--build-dir", str(self.build), "--expect-change", "object:cubeView")
            with self.subTest(hostRunning=started):
                self.assertEqual(status, 0, plan)
                checks = {c["check"]: c for c in plan["checks"]["checks"]}
                # A module that is not loaded yet is identified by its file,
                # and a module replaced by the plan by the name of its
                # installed generation.
                label = "keeper a" if started else str(self.build / "a.so")
                self.assertEqual(list(checks), ["host", "stayed", "successor:<name>", "patch.entries", "shared.index",
                                                "object:cubeView", f"{label}#value"])
                self.assertTrue(checks["object:cubeView"]["expectChange"])
                self.assertEqual(plan["checks"]["requests"], [{"module": label, "request": {"handover": True}}])


if __name__ == "__main__":
    unittest.main()
