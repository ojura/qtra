"""The host keeps every published event for the life of the process, and
event.history returns any range of them, selected by sequence number.

In a private host built from this tree, a module built by this test publishes a
burst of events that is longer than the default limit of one event.history
answer (256 events).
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

EMITTER = r"""#include "agent/agent_abi.h"
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <string>
namespace {
void run(const RuntimeAgentHost* host)
{
    const QJsonObject request = QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    const int count = request.value("count").toInt();
    for (int index = 0; index < count; ++index) {
        const std::string data = "{\"index\":" + std::to_string(index) + "}";
        host->emit_event_json(host->agent_context, "test.burst", data.c_str());
    }
    host->complete_json(host->invocation_context, "{}");
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "event burst", &run, nullptr,
                                     "gui"};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""

BURST = 3000


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class EventHistory(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        folder = Path(directory.name)
        (folder / "emitter.cpp").write_text(EMITTER)
        self.emitter = folder / "emitter.so"
        built = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
                                "--compile-db", str(BUILD / "compile_commands.json"), "--context",
                                "snippets/inspect_cube.cpp", str(folder / "emitter.cpp"), "--output",
                                str(self.emitter)], capture_output=True, text=True, timeout=240)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        self.host = Host(folder)
        self.addCleanup(self.host.close)

    def test_every_event_since_the_start_is_kept_and_read_in_pages(self) -> None:
        module = self.host.ok("snippet.load", path=str(self.emitter))["moduleId"]
        self.host.run(module, {"count": BURST})
        everything = self.host.ok("event.history", afterSequence="0", limit=10 * BURST)
        # The first event published by the host is still in the history, and
        # the sequence numbers rise. A missing number belongs to an
        # agent.connected event: the host sends that event only to the
        # connecting client and does not keep it in the history.
        sequences = [int(e["sequence"]) for e in everything]
        self.assertEqual(sequences[0], 1)
        self.assertEqual(sequences, sorted(set(sequences)))
        burst = [e for e in everything if e["event"] == "test.burst"]
        self.assertEqual([e["data"]["index"] for e in burst], list(range(BURST)))

        # Without a limit, an answer holds 256 events, starting with the oldest
        # event that matches. afterSequence continues the reading after any
        # event.
        page = self.host.ok("event.history", prefixes=["test.burst"])
        self.assertEqual(len(page), 256)
        self.assertEqual(page[0]["data"]["index"], 0)
        later = self.host.ok("event.history", afterSequence=page[-1]["sequence"], prefixes=["test.burst"],
                             limit=5)
        self.assertEqual([e["data"]["index"] for e in later], [256, 257, 258, 259, 260])
        # The hello reply reports the size of the history, beside the host's
        # other facts.
        history = self.host.ok("hello")["eventHistory"]
        self.assertEqual((history["events"], history["firstSequence"]), (len(everything), "1"), history)
        self.assertGreaterEqual(int(history["lastSequence"]), int(everything[-1]["sequence"]))
        lines = sum(len(json.dumps(e, separators=(",", ":"), sort_keys=True, ensure_ascii=False).encode()) + 1
                    for e in everything)
        self.assertEqual(history["bytes"], lines, history)
        last = int(everything[-1]["sequence"])
        self.assertEqual(self.host.ok("event.history", afterSequence=str(last)), [])
        self.assertEqual(self.host.ok("event.history", afterSequence=str(last + 1000)), [])


if __name__ == "__main__":
    unittest.main()
