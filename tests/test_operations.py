"""The host keeps one record of the snippet operations that have started and
not finished (RuntimeAgent::m_operationsInProgress) and reports it in hello,
and a module can read the record through the host's header
(agent/runtime_agent.h).

In a private host built from this tree, a module built by this test answers its
run and its release with the record as the host holds it while the module runs.
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

PROBE = r"""#include "agent/agent_abi.h"
#include "agent/runtime_agent.h"
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
namespace {
// The operations in progress, from the record itself and from hello.
void answer(const RuntimeAgentHost* host)
{
    const QList<RuntimeAgent*> agents =
        QCoreApplication::instance()->findChildren<RuntimeAgent*>(Qt::FindDirectChildrenOnly);
    QJsonArray ids;
    QJsonValue reported;
    if (agents.size() == 1) {
        for (const auto& [operationId, operation] : agents.front()->m_operationsInProgress) {
            ids.append(QString::number(operationId));
        }
        reported = agents.front()->hello().value(QStringLiteral("operationsInProgress"));
    }
    const QByteArray json = QJsonDocument(QJsonObject{{"record", ids}, {"hello", reported}})
                                .toJson(QJsonDocument::Compact);
    host->complete_json(host->invocation_context, json.constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "operations probe", &answer,
                                     &answer, "gui"};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class OperationsInProgress(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        folder = Path(directory.name)
        (folder / "probe.cpp").write_text(PROBE)
        self.probe = folder / "probe.so"
        built = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
                                "--compile-db", str(BUILD / "compile_commands.json"), "--context",
                                "snippets/inspect_cube.cpp", str(folder / "probe.cpp"), "--output",
                                str(self.probe)], capture_output=True, text=True, timeout=240)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        self.host = Host(folder)
        self.addCleanup(self.host.close)

    def operation(self, command: str, module: str) -> tuple[dict, dict]:
        started = self.host.ok(command, moduleId=module, executor="gui", request={})
        finished = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(finished["outcome"], "completed", finished)
        return started, finished["result"]

    def test_an_operation_is_in_progress_from_its_start_to_its_finish(self) -> None:
        self.assertEqual(self.host.ok("hello")["operationsInProgress"], [])
        module = str(self.host.ok("snippet.load", path=str(self.probe))["moduleId"])
        for command, entry in (("snippet.run", "run"), ("snippet.release", "release")):
            with self.subTest(command=command):
                started, seen = self.operation(command, module)
                operation = started["operationId"]
                # While the module ran, its own operation was in the record and in hello.
                self.assertEqual(seen["record"], [operation], seen)
                (reported,) = seen["hello"]
                self.assertEqual({k: reported[k] for k in ("operationId", "moduleId", "name", "entry", "executor")},
                                 {"operationId": operation, "moduleId": module, "name": "operations probe",
                                  "entry": entry, "executor": "gui"}, reported)
                self.assertIsNone(reported["target"])
                self.assertGreaterEqual(reported["runningMs"], 0)
                # After the operation has finished, hello reports an empty list
                # of operations in progress.
                self.assertEqual(self.host.ok("hello")["operationsInProgress"], [])


if __name__ == "__main__":
    unittest.main()
