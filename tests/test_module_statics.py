"""A module loaded by the agent exports only its entry point and keeps its own
statics.

A function-local static of an inline function has vague linkage: every module
that compiles the function defines it. Exported with default visibility, GCC
marks such data STB_GNU_UNIQUE, and the dynamic linker then gives every module
that defines it the copy of the first module loaded, even when each is opened
with RTLD_LOCAL, so a newer generation of a module would read and write an older
generation's statics. The agent's modules are compiled with hidden visibility
and linked with include/agent/agent_module.map (limit_module_exports in
CMakeLists.txt, and agentctl compile for a context built that way), so
they export only the agent's entry point, runtime_agent_snippet_init, and every
other symbol is their own.

The live tests load two generations of one small module that differ only in
the value of such a static into a host on a private display, once built the way
the agent's modules are and once with default visibility.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from agentctl import AgentClient  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests  # noqa: E402

from compile_snippet import preset_tree  # noqa: E402
BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
BINARY = BUILD / "qt_runtime_cube"
ENTRY_POINTS = {"runtime_agent_snippet_init"}

# The static's value is the generation's name, set when the module is compiled.
SOURCE = r"""#include "agent/agent_abi.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

inline const char*& generationName()
{
    static const char* name = MODULE_GENERATION;
    return name;
}

namespace {
void run(const RuntimeAgentHost* host)
{
    const QJsonObject result{{"generation", QString::fromUtf8(generationName())},
                             {"address", QString::number(quintptr(&generationName()), 16)}};
    host->complete_json(host->invocation_context, QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "module statics probe", &run};
}

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""

STATIC_SYMBOL = "generationName()::name"


def exported(module: Path) -> dict[str, str]:
    """Return the module's defined dynamic symbols, demangled, with nm's
    binding letter."""
    listed = subprocess.run(["nm", "-D", "-C", "--defined-only", str(module)], capture_output=True, text=True,
                            check=True).stdout
    return {line.split(" ", 2)[2]: line.split(" ", 2)[1] for line in listed.splitlines() if line.count(" ") >= 2}


class BuiltModules(unittest.TestCase):
    def test_every_agent_module_exports_only_the_entry_points(self) -> None:
        modules = sorted(BUILD.glob("agent_snippet_*.so")) + sorted(
            path for path in (BUILD / "test_party_dance_layout_shift.so", BUILD / "recorded_module.so") if path.exists())
        self.assertIn(BUILD / "agent_snippet_party_stage.so", modules, f"build the party modules first in {BUILD}")
        for module in modules:
            with self.subTest(module=module.name):
                symbols = exported(module)
                self.assertIn("runtime_agent_snippet_init", symbols)
                self.assertLessEqual(set(symbols), ENTRY_POINTS, sorted(set(symbols) - ENTRY_POINTS)[:20])


class ModuleStatics(unittest.TestCase):
    display = OwnDisplay()

    @classmethod
    def setUpClass(cls) -> None:
        if not can_draw():
            raise unittest.SkipTest("a private display is required")
        if not BINARY.exists():
            raise AssertionError(f"build the host first: {BINARY}")
        if cls.display.start() is None:
            raise unittest.SkipTest("no display of our own could be started")
        cls.addClassCleanup(cls.display.stop)

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="qtra-module-statics-")
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        (self.folder / "generation.cpp").write_text(SOURCE)
        self.process = subprocess.Popen([str(host_for_tests(BINARY)), "--agent-socket", str(self.folder / "agent.sock")],
                                        env=child_environment(self.display), stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL)
        self.addCleanup(self.stop)
        self.client = self.connect()

    def connect(self) -> AgentClient:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            self.assertIsNone(self.process.poll(), "the host exited before it accepted a connection")
            client = AgentClient(str(self.folder / "agent.sock"), timeout=20)
            try:
                client.connect()
            except OSError:
                client.close()
                time.sleep(.05)
                continue
            self.addCleanup(client.close)
            return client
        self.fail("the host never accepted a connection")

    def stop(self) -> None:
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(10)

    def build(self, generation: str, *extra: str) -> Path:
        """Compiles the module in the context of an agent module, with the
        static set to `generation`, and returns its path."""
        output = self.folder / f"generation_{generation}{'_default' if extra else ''}.so"
        compiled = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile", "--compile-db", str(BUILD / "compile_commands.json"),
             "--context", "snippets/inspect_cube.cpp", str(self.folder / "generation.cpp"),
             "--output", str(output), f'--extra=-DMODULE_GENERATION="{generation}"',
             *(f"--extra={token}" for token in extra)],
            capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        return output

    def run_module(self, path: Path) -> dict:
        module = self.client.request("snippet.load", {"path": str(path)})["moduleId"]
        operation = self.client.request("snippet.run", {"moduleId": module, "executor": "gui", "request": {}})
        result = self.client.wait_for_operation(operation["operationId"], timeout=10)["data"]
        self.assertEqual(result["outcome"], "completed", result)
        return result["result"]

    def test_each_generation_keeps_its_own_function_local_static(self) -> None:
        first, second = self.build("first"), self.build("second")
        self.assertLessEqual(set(exported(first)), ENTRY_POINTS)
        older = self.run_module(first)
        newer = self.run_module(second)
        self.assertEqual(older["generation"], "first")
        self.assertEqual(newer["generation"], "second")
        self.assertNotEqual(older["address"], newer["address"])
        self.assertEqual(self.run_module(first)["generation"], "first")

    def test_a_static_exported_with_default_visibility_is_the_first_generations(self) -> None:
        # The agent's build prevents this case: exported with default
        # visibility, the static is unique, and the second generation reads the
        # first generation's value.
        first, second = (self.build(name, "-fvisibility=default") for name in ("first", "second"))
        self.assertEqual(exported(first).get(STATIC_SYMBOL), "u")
        older = self.run_module(first)
        newer = self.run_module(second)
        self.assertEqual(older["generation"], "first")
        self.assertEqual(newer["generation"], "first")
        self.assertEqual(older["address"], newer["address"])


if __name__ == "__main__":
    unittest.main()
