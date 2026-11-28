"""The host and agentctl use the same default socket.

RuntimeAgent::defaultSocketName (src/agent/runtime_agent.cpp) returns the
socket path where a host listens when its application does not choose one, and
agentctl connects to default_socket_path() when its command line does not
include --socket. Both read QT_RUNTIME_AGENT_SOCKET first. This test reads the
file name built by the C++ function and requires agentctl to build the same
file name in the same folder.
"""

from __future__ import annotations

import os
import re
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import agentctl  # noqa: E402


def host_file_name() -> str:
    source = (ROOT / "src/agent/runtime_agent.cpp").read_text()
    body = source[source.index("QString RuntimeAgent::defaultSocketName()"):]
    body = body[:body.index("\n}\n")]
    match = re.search(r'QStringLiteral\("([^"]*)"\)\.arg\(static_cast<qulonglong>\(::getuid\(\)\)\)', body)
    if match is None:
        raise AssertionError("RuntimeAgent::defaultSocketName no longer builds its name from the uid")
    return match.group(1).replace("%1", str(os.getuid()))


class DefaultSocket(unittest.TestCase):
    def test_agentctl_connects_where_a_host_listens_by_default(self) -> None:
        environment = {k: v for k, v in os.environ.items() if k not in ("QT_RUNTIME_AGENT_SOCKET", "TMPDIR")}
        with mock.patch.dict(os.environ, environment, clear=True):
            self.assertEqual(agentctl.default_socket_path(), f"/tmp/{host_file_name()}")
        with mock.patch.dict(os.environ, {**environment, "TMPDIR": "/var/tmp/x"}, clear=True):
            self.assertEqual(agentctl.default_socket_path(), f"/var/tmp/x/{host_file_name()}")

    def test_the_environment_names_the_socket_on_both_sides(self) -> None:
        with mock.patch.dict(os.environ, {"QT_RUNTIME_AGENT_SOCKET": "/run/x/agent.sock"}):
            self.assertEqual(agentctl.default_socket_path(), "/run/x/agent.sock")
        source = (ROOT / "src/agent/runtime_agent.cpp").read_text()
        self.assertIn('qEnvironmentVariable("QT_RUNTIME_AGENT_SOCKET")', source)


if __name__ == "__main__":
    unittest.main()
