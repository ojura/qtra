"""A module adds a protocol command or puts a layer on a command of the host,
and help with {"detail": true} lists each layer with its owner (command_install
in agent_abi.h).

In a private host built from this tree, a module built by this test adds
layer.echo, puts a layer on hello that hands each request on to the host's own
handler, and removes both again.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402
from agentctl import ProtocolError  # noqa: E402

LAYERS = r"""#include "agent/agent_abi.h"
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdint>
#include <string>
namespace {
std::uint64_t echoLayer = 0;
std::uint64_t helloLayer = 0;
int helloSeen = 0;
const RuntimeAgentHost* installedBy = nullptr;
void echo(void*, void* request, const char* parameters)
{
    const QJsonObject asked = QJsonDocument::fromJson(QByteArray(parameters)).object();
    const QByteArray answer = QJsonDocument(QJsonObject{{"echo", asked.value("text")}}).toJson(QJsonDocument::Compact);
    installedBy->command_answer(request, answer.constData(), nullptr, nullptr);
}
void hello(void*, void* request, const char*)
{
    ++helloSeen;
    installedBy->command_continue(request, nullptr);
}
void run(const RuntimeAgentHost* host)
{
    static RuntimeAgentHost kept{};
    kept = *host;
    kept.invocation_context = nullptr;
    installedBy = &kept;
    const QJsonObject request = QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    QJsonObject result;
    if (request.value("action").toString() == "remove") {
        result.insert("echo", host->command_remove(host->agent_context, echoLayer));
        result.insert("hello", host->command_remove(host->agent_context, helloLayer));
    } else if (request.value("action").toString() == "seen") {
        result.insert("helloSeen", helloSeen);
    } else {
        result.insert("echo", host->command_install(host->agent_context, "layer.echo", "[\"text\"]", &echo, nullptr, &echoLayer));
        result.insert("hello", host->command_install(host->agent_context, "hello", nullptr, &hello, nullptr, &helloLayer));
        result.insert("unnamed", host->command_install(host->agent_context, "layer.none", nullptr, &echo, nullptr, &echoLayer + 0));
    }
    const QByteArray json = QJsonDocument(result).toJson(QJsonDocument::Compact);
    host->complete_json(host->invocation_context, json.constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "command layers", &run, nullptr,
                                     "gui"};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class CommandLayers(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        folder = Path(directory.name)
        (folder / "layers.cpp").write_text(LAYERS)
        self.module_file = folder / "layers.so"
        built = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
                                "--compile-db", str(BUILD / "compile_commands.json"), "--context",
                                "snippets/inspect_cube.cpp", str(folder / "layers.cpp"), "--output",
                                str(self.module_file)], capture_output=True, text=True, timeout=240)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        self.host = Host(folder)
        self.addCleanup(self.host.close)

    def detail(self, name: str) -> dict:
        return next((c for c in self.host.ok("help", detail=True) if c["name"] == name), {})

    def test_a_module_adds_a_command_and_layers_one_the_host_has(self) -> None:
        module = self.host.ok("snippet.load", path=str(self.module_file))["moduleId"]
        installed = self.host.run(module, {})
        # command_install refuses a new command without the list of its
        # parameters, so layer.none gets -4.
        self.assertEqual((installed["echo"], installed["hello"], installed["unnamed"]), (0, 0, -4), installed)

        self.assertIn("layer.echo", self.host.ok("help"))
        echo = self.detail("layer.echo")
        self.assertEqual((echo["host"], echo["parameters"]), (False, ["text"]), echo)
        self.assertEqual([(layer["moduleId"], layer["module"], layer["adds"]) for layer in echo["layers"]],
                         [(module, "command layers", True)], echo)
        self.assertEqual(self.host.ok("layer.echo", text="through a module"), {"echo": "through a module"})
        with self.assertRaises(ProtocolError):
            self.host.ok("layer.echo", other="refused")

        # The layer on hello hands each request on, and the host answers.
        hello = self.detail("hello")
        self.assertTrue(hello["host"], hello)
        self.assertEqual([layer["module"] for layer in hello["layers"]], ["command layers"], hello)
        self.assertIn("pid", self.host.ok("hello"))
        self.assertGreaterEqual(self.host.run(module, {"action": "seen"})["helloSeen"], 1)

        removed = self.host.run(module, {"action": "remove"})
        self.assertEqual((removed["echo"], removed["hello"]), (0, 0), removed)
        self.assertNotIn("layer.echo", self.host.ok("help"))
        self.assertEqual(self.detail("hello")["layers"], [])
        with self.assertRaises(ProtocolError):
            self.host.ok("layer.echo", text="gone")


if __name__ == "__main__":
    unittest.main()
