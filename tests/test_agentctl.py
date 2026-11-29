from __future__ import annotations

import base64
import json
import os
import socket
import subprocess
import tempfile
import threading
import time
import unittest
import sys
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS_DIR))

from agentctl import (
    AgentClient,
    ProtocolError,
    bring_up,
    current_generation,
    hand_over,
    main,
    persist_stash,
    release_snippet,
    reload_modules,
    ordered_with,
    run_generation,
    shared_closure,
    substitute,
)


class FakeAgent:
    def __init__(self, path: Path, handler: Any) -> None:
        self.path = path
        self.handler = handler
        self.error: BaseException | None = None
        self.ready = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def __enter__(self) -> "FakeAgent":
        self.thread.start()
        if not self.ready.wait(2):
            raise RuntimeError("fake agent did not start")
        return self

    def __exit__(self, exc_type: object, exc: object, traceback: object) -> None:
        self.thread.join(2)
        if self.error is not None:
            raise self.error

    @staticmethod
    def send(connection: socket.socket, value: dict[str, Any]) -> None:
        connection.sendall(json.dumps(value).encode("utf-8") + b"\n")

    @staticmethod
    def receive(connection: socket.socket) -> dict[str, Any]:
        data = bytearray()
        while b"\n" not in data:
            chunk = connection.recv(4096)
            if not chunk:
                raise ConnectionError("client disconnected")
            data.extend(chunk)
        return json.loads(bytes(data.split(b"\n", 1)[0]))

    def _run(self) -> None:
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            server.bind(os.fspath(self.path))
            server.listen(1)
            self.ready.set()
            connection, _ = server.accept()
            with connection:
                self.send(connection, {"event": "agent.connected", "data": {}})
                self.handler(self, connection)
        except BaseException as exc:  # propagate test-server failures
            self.error = exc
            self.ready.set()
        finally:
            server.close()


class HistoryForWait(unittest.TestCase):
    """wait finds an operation that finished before it subscribed, on any page
    of the history. The history answers with the oldest events first."""

    class Client:
        def __init__(self, events: list[dict[str, Any]]) -> None:
            self.events = events
            self.asked: list[dict[str, Any]] = []

        def request(self, command: str, params: dict[str, Any], on_event: Any = None) -> list[dict[str, Any]]:
            self.asked.append(params)
            after = params["afterSequence"]
            return [e for e in self.events if int(e["sequence"]) > after][:params["limit"]]

    @staticmethod
    def finished(sequence: int, operation: int) -> dict[str, Any]:
        return {"event": "operation.finished", "sequence": str(sequence),
                "data": {"operationId": str(operation), "outcome": "completed"}}

    def test_an_operation_on_a_later_page_is_found(self) -> None:
        from agentctl import finished_in_history
        events = [self.finished(sequence, 1000 + sequence) for sequence in range(1, 2501)]
        client = self.Client(events)
        found = finished_in_history(client, 1000 + 2400, page=1024)
        self.assertEqual(found["sequence"], "2400")
        self.assertEqual([p["afterSequence"] for p in client.asked], [0, 1024, 2048])

    def test_an_operation_the_history_lacks_is_none_after_the_last_page(self) -> None:
        from agentctl import finished_in_history
        client = self.Client([self.finished(sequence, sequence) for sequence in range(1, 11)])
        self.assertIsNone(finished_in_history(client, 99, page=4))
        self.assertEqual([p["afterSequence"] for p in client.asked], [0, 4, 8])


class AgentClientTests(unittest.TestCase):
    def test_request_ignores_intermediate_event(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                agent.send(connection, {"event": "cube.frame", "data": {"frameIndex": "60"}})
                agent.send(
                    connection,
                    {"id": request["id"], "ok": True, "result": {"running": True}},
                )

            seen: list[str] = []
            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=2) as client:
                    result = client.request(
                        "cube.state", on_event=lambda event: seen.append(event["event"])
                    )
            self.assertEqual(result, {"running": True})
            self.assertEqual(seen, ["agent.connected", "cube.frame"])

    def test_a_response_of_any_size_is_read_whole(self) -> None:
        large = "x" * (5 * 1024 * 1024)
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                agent.send(connection, {"id": request["id"], "ok": True, "result": {"text": large}})

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=10) as client:
                    result = client.request("event.history")
            self.assertEqual(len(result["text"]), len(large))

    def test_a_completion_seen_before_many_other_events_is_still_found(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                agent.send(connection, {"event": "operation.finished",
                                        "data": {"operationId": "7", "outcome": "completed"}})
                for frame in range(3000):
                    agent.send(connection, {"event": "cube.frame", "data": {"frameIndex": str(frame)}})
                agent.send(connection, {"id": request["id"], "ok": True, "result": {}})

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=10) as client:
                    client.request("hello")
                    finished = client.wait_for_operation("7", timeout=1)
            self.assertEqual(finished["data"]["outcome"], "completed")

    def test_a_line_that_never_ends_is_bounded_by_the_timeout(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"
            stop = threading.Event()

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                agent.receive(connection)
                while not stop.is_set():
                    try:
                        connection.sendall(b"x" * 65536)
                    except OSError:
                        return

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=1) as client:
                    started = time.monotonic()
                    with self.assertRaises(TimeoutError):
                        client.request("event.history")
                    self.assertLess(time.monotonic() - started, 5)
                stop.set()

    def test_the_late_answer_of_a_request_given_up_on_does_not_answer_the_next(self) -> None:
        # The host answers the first request after the client has stopped
        # waiting for it. The next request and every later one each get their
        # own answer, not the answer of the request before.
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"
            slow_sent = threading.Event()

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                slow = agent.receive(connection)
                second = agent.receive(connection)
                agent.send(connection, {"id": slow["id"], "ok": True, "result": {"answers": "slow"}})
                slow_sent.set()
                agent.send(connection, {"id": second["id"], "ok": True, "result": {"answers": "second"}})
                third = agent.receive(connection)
                agent.send(connection, {"id": third["id"], "ok": True, "result": {"answers": "third"}})

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=0.3) as client:
                    with self.assertRaises(TimeoutError):
                        client.request("module.list")
                    client.timeout = 5
                    self.assertEqual(client.request("hello"), {"answers": "second"})
                    self.assertEqual(client.request("hello"), {"answers": "third"})
                    self.assertTrue(slow_sent.is_set())
                    self.assertEqual([late["result"] for late in client.late_answers], [{"answers": "slow"}])

    def test_an_answer_to_no_request_fails_that_request_alone(self) -> None:
        # An answer whose id was never sent by the client, or was already
        # taken, is the host's fault. The waiting request fails with its own
        # error code, and its real answer, when it arrives, is not taken as the
        # answer to the next request.
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                first = agent.receive(connection)
                agent.send(connection, {"id": 999, "ok": True, "result": {"answers": "nothing sent"}})
                agent.send(connection, {"id": first["id"], "ok": True, "result": {"answers": "first"}})
                second = agent.receive(connection)
                agent.send(connection, {"id": second["id"], "ok": True, "result": {"answers": "second"}})

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=5) as client:
                    with self.assertRaises(ProtocolError) as refused:
                        client.request("hello")
                    self.assertEqual(refused.exception.code, "unexpected_response")
                    self.assertIn("999", str(refused.exception))
                    self.assertEqual(client.request("hello"), {"answers": "second"})

    def test_agent_error_becomes_protocol_error(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                agent.send(
                    connection,
                    {
                        "id": request["id"],
                        "ok": False,
                        "error": {"code": "bad", "message": "broken"},
                    },
                )

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=2) as client:
                    with self.assertRaisesRegex(ProtocolError, "bad: broken"):
                        client.request("bad.command")

    def test_wait_for_operation(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                agent.send(
                    connection,
                    {
                        "event": "operation.finished",
                        "data": {"operationId": "42", "outcome": "completed"},
                    },
                )

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=2) as client:
                    result = client.wait_for_operation("42", timeout=2)
            self.assertEqual(result["data"]["outcome"], "completed")

    def test_history_subcommand(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                self.assertEqual(request["command"], "event.history")
                self.assertEqual(request["params"]["afterSequence"], "12")
                self.assertEqual(request["params"]["prefixes"], ["operation."])
                agent.send(
                    connection,
                    {
                        "id": request["id"],
                        "ok": True,
                        "result": [{"event": "operation.finished", "sequence": "13"}],
                    },
                )

            output = StringIO()
            with FakeAgent(path, handler), redirect_stdout(output):
                status = main(
                    [
                        "--socket",
                        os.fspath(path),
                        "history",
                        "--after",
                        "12",
                        "--prefix",
                        "operation.",
                    ]
                )
            self.assertEqual(status, 0)
            self.assertEqual(json.loads(output.getvalue())[0]["sequence"], "13")

    def test_quiet_timed_event_stream_finishes_successfully(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                self.assertEqual(request["command"], "event.subscribe")
                agent.send(connection, {"id": request["id"], "ok": True, "result": {}})
                time.sleep(0.2)

            output = StringIO()
            with FakeAgent(path, handler), redirect_stdout(output):
                status = main(
                    [
                        "--socket",
                        os.fspath(path),
                        "--timeout",
                        "0.03",
                        "events",
                        "--seconds",
                        "0.08",
                    ]
                )
            self.assertEqual(status, 0)
            self.assertEqual(output.getvalue(), "")

    def test_wait_subcommand_replays_finished_operation(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                subscribe = agent.receive(connection)
                self.assertEqual(subscribe["command"], "event.subscribe")
                agent.send(
                    connection,
                    {"id": subscribe["id"], "ok": True, "result": {}},
                )
                history = agent.receive(connection)
                self.assertEqual(history["command"], "event.history")
                agent.send(
                    connection,
                    {
                        "id": history["id"],
                        "ok": True,
                        "result": [
                            {
                                "event": "operation.finished",
                                "sequence": "99",
                                "data": {"operationId": "42", "outcome": "completed"},
                            }
                        ],
                    },
                )

            output = StringIO()
            with FakeAgent(path, handler), redirect_stdout(output):
                status = main(
                    ["--socket", os.fspath(path), "wait", "42"]
                )
            self.assertEqual(status, 0)
            self.assertEqual(json.loads(output.getvalue())["sequence"], "99")


class WaitingForTheAgentTests(unittest.TestCase):
    """The command line waits for an application that is still starting.

    Running agentctl right after starting the application is the ordinary way
    to use the two. The application binds its socket a moment after it starts,
    so without the wait the first command would fail with a bare "[Errno 2] No
    such file or directory".
    """

    def test_waits_for_an_agent_that_starts_listening_late(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                agent.send(connection, {"id": request["id"], "ok": True, "result": {"name": "late"}})

            agent = FakeAgent(path, handler)
            starter = threading.Timer(0.5, agent.thread.start)
            starter.start()
            output = StringIO()
            with redirect_stdout(output):
                status = main(["--socket", os.fspath(path), "--wait", "5", "call", "hello"])
            starter.join()
            agent.thread.join(2)
            if agent.error is not None:
                raise agent.error
            self.assertEqual(status, 0)
            self.assertEqual(json.loads(output.getvalue()), {"name": "late"})

    def test_gives_up_naming_the_socket(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"
            errors = StringIO()
            started = time.monotonic()
            with redirect_stderr(errors):
                status = main(["--socket", os.fspath(path), "--wait", "0.3", "call", "hello"])
            elapsed = time.monotonic() - started
            self.assertEqual(status, 2)
            self.assertIn(f"there is no agent listening at {path}", errors.getvalue())
            self.assertGreaterEqual(elapsed, 0.3)
            self.assertLess(elapsed, 3.0)

    def test_a_stale_socket_file_is_waited_on_too(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"
            # The socket is bound but never listened on, so the file exists and
            # a connection to it is refused, as with a socket file left by a
            # process that was killed.
            stale = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            stale.bind(os.fspath(path))
            try:
                errors = StringIO()
                with redirect_stderr(errors):
                    status = main(["--socket", os.fspath(path), "--wait", "0.3", "call", "hello"])
            finally:
                stale.close()
            self.assertEqual(status, 2)
            self.assertIn("there is no agent listening", errors.getvalue())

    def test_no_wait_fails_at_once(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"
            started = time.monotonic()
            with redirect_stderr(StringIO()):
                status = main(["--socket", os.fspath(path), "--wait", "0", "call", "hello"])
            self.assertEqual(status, 2)
            self.assertLess(time.monotonic() - started, 0.5)



class DeferredEventTests(unittest.TestCase):
    def test_operation_finished_during_another_request_is_not_lost(self) -> None:
        """An operation can finish while an unrelated command is in flight.

        The event arrives on the same socket as the response, and the client
        keeps it for later. If the client discarded it, a later
        wait_for_operation would wait for an operation that had already
        finished, time out, and make the application look hung.
        """
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                # The completion arrives before the reply to the command that
                # happened to be in flight.
                agent.send(
                    connection,
                    {
                        "event": "operation.finished",
                        "data": {"operationId": "77", "outcome": "completed"},
                    },
                )
                agent.send(connection, {"id": request["id"], "ok": True, "result": {}})

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=2) as client:
                    client.request("cube.state")
                    finished = client.wait_for_operation("77", timeout=2)
            self.assertEqual(finished["data"]["outcome"], "completed")

    def test_waiting_for_one_operation_keeps_the_others(self) -> None:
        """Draining the deferred events keeps every event that does not match.

        Two operations can finish while one command is in flight. Waiting for
        the second must leave the first's completion available, so a later wait
        for the first still finds it.
        """
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                for operation in ("10", "11"):
                    agent.send(
                        connection,
                        {
                            "event": "operation.finished",
                            "data": {"operationId": operation, "outcome": "completed"},
                        },
                    )
                agent.send(connection, {"id": request["id"], "ok": True, "result": {}})
                time.sleep(1.0)

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=2) as client:
                    client.request("cube.state")
                    second = client.wait_for_operation("11", timeout=1)
                    first = client.wait_for_operation("10", timeout=1)
            self.assertEqual(second["data"]["operationId"], "11")
            self.assertEqual(first["data"]["operationId"], "10")

    def test_a_wait_does_not_consume_another_operations_completion(self) -> None:
        """The socket loop keeps every event that does not match, as the drain
        does.

        Both completions arrive after the wait has started, so they come off
        the socket, not out of the deferred queue. Waiting for the second must
        leave the first available.
        """
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                for operation in ("20", "21"):
                    agent.send(
                        connection,
                        {
                            "event": "operation.finished",
                            "data": {"operationId": operation, "outcome": "completed"},
                        },
                    )
                time.sleep(1.0)

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=2) as client:
                    second = client.wait_for_operation("21", timeout=1)
                    first = client.wait_for_operation("20", timeout=1)
            self.assertEqual(second["data"]["operationId"], "21")
            self.assertEqual(first["data"]["operationId"], "20")

    def test_unrelated_deferred_events_do_not_satisfy_a_wait(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"

            def handler(agent: FakeAgent, connection: socket.socket) -> None:
                request = agent.receive(connection)
                agent.send(
                    connection,
                    {
                        "event": "operation.finished",
                        "data": {"operationId": "1", "outcome": "completed"},
                    },
                )
                agent.send(connection, {"id": request["id"], "ok": True, "result": {}})
                # Hold the connection open so the wait below reaches its
                # timeout instead of an end of stream.
                time.sleep(1.0)

            with FakeAgent(path, handler):
                with AgentClient(os.fspath(path), timeout=1) as client:
                    client.request("cube.state")
                    with self.assertRaises(TimeoutError):
                        client.wait_for_operation("99", timeout=0.3)

class HandoverTests(unittest.TestCase):
    """reload classifies the outcome of the outgoing generation's release.

    reload asks a module to release, and sends a payload only when the module
    does not declare a release, because the answer to the release tells these
    outcomes apart. A module that has not installed anything is not a failure:
    if it were, a handover that does not have anything to do would stop the
    reload and leave the old module resident on every retry.
    """

    def _client_raising(self, code: str) -> Any:
        class Client:
            def request(self, command: str, params: Any = None, on_event: Any = None) -> Any:
                raise ProtocolError(f"{code}: refused", code)

            def wait_for_operation(self, *args: Any, **kwargs: Any) -> Any:
                raise AssertionError("should not wait after a refused release")

        return Client()

    def test_declared_none_is_not_a_failure(self) -> None:
        outcome, _ = release_snippet(
            self._client_raising("no_release_declared"), "1", None, None, 1.0
        )
        self.assertEqual(outcome, "declared-none")

    def test_module_that_never_ran_is_not_a_failure(self) -> None:
        # A module that was loaded and never run has not installed anything, so
        # a handover does not have anything to undo. Reporting this as a
        # failure would stop every later reload, because the generation matched
        # by name would stay the newest one.
        outcome, _ = release_snippet(
            self._client_raising("no_recorded_executor"), "1", None, None, 1.0
        )
        self.assertEqual(outcome, "never-ran")

    def test_other_agent_errors_are_failures(self) -> None:
        outcome, _ = release_snippet(
            self._client_raising("recorded_target_gone"), "1", None, None, 1.0
        )
        self.assertEqual(outcome, "failed")

    def test_release_that_ran_and_failed_is_a_failure(self) -> None:
        class Client:
            def request(self, command: str, params: Any = None, on_event: Any = None) -> Any:
                return {"operationId": "7"}

            def wait_for_operation(self, *args: Any, **kwargs: Any) -> Any:
                return {"data": {"operationId": "7", "outcome": "failed"}}

        outcome, detail = release_snippet(Client(), "1", None, None, 1.0)
        self.assertEqual(outcome, "failed")
        self.assertIn("finished", detail)

    def test_declared_none_falls_back_to_the_payload(self) -> None:
        sent: list[str] = []

        class Client:
            def request(self, command: str, params: Any = None, on_event: Any = None) -> Any:
                sent.append(command)
                if command == "snippet.release":
                    raise ProtocolError("no_release_declared: none", "no_release_declared")
                return {"operationId": "9"}

            def wait_for_operation(self, *args: Any, **kwargs: Any) -> Any:
                return {"data": {"operationId": "9", "outcome": "completed"}}

        result = hand_over(Client(), {"id": "1"}, None, None, '{"restore": true}', 1.0)
        self.assertEqual(result["outcome"], "payload-sent")
        self.assertEqual(result["route"], "handover-request")
        self.assertEqual(sent, ["snippet.release", "snippet.run"])

    def test_never_attempted_is_not_a_failure_and_sends_no_payload(self) -> None:
        """no_recorded_executor means that the module was never run.

        The agent takes the executor from the last successful run, then from
        the last attempt, and answers no_recorded_executor only when there was
        neither. A module that has never run has not installed anything, so a
        handover does not have anything to undo, and reload does not send a
        payload. A module that installed something and then failed resolves to
        the executor of that attempt, so the client does not see
        no_recorded_executor for it.
        """
        sent: list[Any] = []

        class Client:
            def request(self, command: str, params: Any = None, on_event: Any = None) -> Any:
                sent.append((command, (params or {}).get("executor")))
                raise ProtocolError("no_recorded_executor: never run", "no_recorded_executor")

            def wait_for_operation(self, *args: Any, **kwargs: Any) -> Any:
                raise AssertionError("the client should not wait")

        result = hand_over(Client(), {"id": "1"}, None, None, '{"restore": true}', 1.0)
        self.assertEqual(result["outcome"], "never-ran")
        self.assertEqual(sent, [("snippet.release", None)])



class ScriptedClient:
    """A fake host that answers module.list, stash.get and snippet.run from
    tables. The answer to a run is looked up by module and request, and it
    receives the executor used for the run. runs records each snippet.run as
    sent, with None when the request does not include an executor. The fake
    host then runs the module under the executor given for it in `keeps`, or
    else under gui, and its answer reports the chosen executor."""

    def __init__(self, modules: list[dict], stash: dict | None = None, answers: dict | None = None,
                 keeps: dict | None = None) -> None:
        self.modules, self.stash, self.answers, self.runs = modules, stash or {}, answers or {}, []
        self.keeps, self.ran_under = keeps or {}, []

    def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
        if command == "module.list":
            return self.modules
        if command == "stash.get":
            if params["key"] in self.stash:
                return {"key": params["key"], "moduleId": self.stash[params["key"]]}
            raise ProtocolError("there is no stash entry under that key", "stash_key_not_found")
        if command == "snippet.run":
            self.runs.append((params["moduleId"], params.get("executor"), params["request"]))
            ran_under = params.get("executor") or self.keeps.get(params["moduleId"], "gui")
            self.ran_under.append(ran_under)
            return {"operationId": str(len(self.runs)), "executor": ran_under, "moduleId": params["moduleId"]}
        raise AssertionError(command)

    def wait_for_operation(self, operation_id: str, timeout: float = 0, on_event: Any = None) -> dict:
        module, _sent, request = self.runs[int(operation_id) - 1]
        return {"data": self.answers[module](self.ran_under[int(operation_id) - 1], request)}


def completes(ran_under: str, request: dict) -> dict:
    """Answer as a module that completes every run and reports its executor."""
    return {"outcome": "completed", "result": {"ranUnder": ran_under}}


class CurrentGenerationTests(unittest.TestCase):
    def test_the_writer_of_the_installed_entry_is_current_and_the_newest_that_ran_stands_in_without_one(self) -> None:
        modules = [{"id": i, "name": n, "kind": "snippet", "hadSuccessfulRun": True}
                   for i, n in (("3", "m"), ("7", "m"), ("9", "other"))]
        modules.append({"id": "11", "name": "m", "kind": "snippet", "hadSuccessfulRun": False, "hadAttemptedRun": False})
        client = ScriptedClient(modules, stash={"m/installed": "3"})
        self.assertEqual(current_generation(client, "m"), (modules[0], "installed entry"))
        # Module 11 is newer, but it was loaded and never run, so it has not
        # installed anything.
        current, found = current_generation(ScriptedClient(modules), "m")
        self.assertEqual(current, modules[1])
        self.assertIn("newest", found)
        self.assertEqual(current_generation(ScriptedClient(modules), "absent"), (None, "none loaded"))
        unrun = [m for m in modules if m["id"] == "11"]
        self.assertEqual(current_generation(ScriptedClient(unrun), "m"), (None, "the modules of that name have not completed a run"))

    def test_a_newer_generation_whose_run_failed_does_not_stand_in(self) -> None:
        modules = [{"id": "7", "name": "m", "kind": "snippet", "hadSuccessfulRun": True},
                   {"id": "12", "name": "m", "kind": "snippet", "hadSuccessfulRun": False, "hadAttemptedRun": True}]
        current, found = current_generation(ScriptedClient(modules), "m")
        self.assertEqual(current, modules[0])
        self.assertIn("completed", found)
        self.assertEqual(current_generation(ScriptedClient(modules[1:]), "m"),
                         (None, "the modules of that name have not completed a run"))


class PersistStashTests(unittest.TestCase):
    def test_a_refusal_stops_up(self) -> None:
        class Refusing:
            def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
                raise ProtocolError("path must be an absolute file path", "invalid_parameter")

        with self.assertRaises(ProtocolError):
            persist_stash(Refusing(), Path("/tmp/stash.json"), restore=False)


class RunGenerationTests(unittest.TestCase):
    """When --executor is not given, a newly loaded generation runs under the
    executor declared in its descriptor ("descriptor"), and module.list reports
    that executor as declaredExecutor. A module that does not declare an
    executor (declaredExecutor null) runs under the executor recorded for the
    replaced generation ("recorded"). Without such a record, the request does
    not specify an executor, and the host decides ("host"). The module is run
    once, with the caller's request."""

    # The module.list entry of module 12.
    LISTED = {"id": "12", "name": "m", "kind": "snippet"}

    def test_the_declared_executor_comes_from_module_list(self) -> None:
        for declared in ("gui", "render"):
            with self.subTest(declared=declared):
                other = "render" if declared == "gui" else "gui"
                client = ScriptedClient([{**self.LISTED, "declaredExecutor": declared}], answers={"12": completes})
                ran = run_generation(client, "12", {"id": "9", "hadSuccessfulRun": True, "lastExecutor": other},
                                     None, None, {"x": 1}, 5)
                self.assertEqual(ran["executor"], {"executor": declared, "source": "descriptor"})
                self.assertEqual(client.runs, [("12", declared, {"x": 1})])

    def test_an_explicit_executor_comes_first(self) -> None:
        client = ScriptedClient([{**self.LISTED, "declaredExecutor": "gui"}], answers={"12": completes})
        ran = run_generation(client, "12", None, "render", None, {}, 5)
        self.assertEqual(ran["executor"], {"executor": "render", "source": "request"})
        self.assertEqual(client.runs, [("12", "render", {})])

    DECLARING_NONE = {**LISTED, "declaredExecutor": None}

    def test_a_module_that_declares_none_runs_where_its_predecessor_ran(self) -> None:
        for outgoing in ({"id": "9", "hadSuccessfulRun": True, "lastExecutor": "render"},
                         {"id": "9", "hadSuccessfulRun": False, "hadAttemptedRun": True,
                          "lastAttemptedExecutor": "render"}):
            with self.subTest(outgoing=outgoing):
                client = ScriptedClient([self.DECLARING_NONE], answers={"12": completes})
                ran = run_generation(client, "12", outgoing, None, None, {"x": 1}, 5)
                self.assertEqual((ran["executor"]["executor"], ran["executor"]["source"]), ("render", "recorded"))
                self.assertIn("does not declare an executor", ran["executor"]["note"])
                self.assertEqual(client.runs, [("12", "render", {"x": 1})])

    def test_without_a_declaration_or_a_record_the_host_decides(self) -> None:
        client = ScriptedClient([self.DECLARING_NONE], answers={"12": completes}, keeps={"12": "render"})
        ran = run_generation(client, "12", None, None, None, {"x": 1}, 5)
        # The result reports the executor chosen by the host.
        self.assertEqual((ran["executor"]["executor"], ran["executor"]["source"]), ("render", "host"))
        self.assertEqual(client.runs, [("12", None, {"x": 1})])

    def test_a_predecessor_under_the_object_executor_needs_its_target(self) -> None:
        client = ScriptedClient([self.DECLARING_NONE], answers={"12": completes})
        with self.assertRaisesRegex(ValueError, "--target-name or --target-id"):
            run_generation(client, "12", {"id": "9", "hadSuccessfulRun": True, "lastExecutor": "object"},
                           None, None, {}, 5)
        self.assertEqual(client.runs, [])


class ReloadOrderTests(unittest.TestCase):
    """reload_modules loads every new object first, then hands the outgoing
    generations over in the reverse order of its sources, and runs the new ones
    in the given order. Callers rely on this order: a module required by the
    others is listed first, so it is released after them and comes up before
    them. `reload <stage> <dance>` therefore releases the old dance before the
    old stage."""

    class Host:
        """A fake host that lists two installed generations, stage 4 and dance
        5, that declare gui. It loads each new object as the next id and
        records the order of every load, release and run."""

        def __init__(self) -> None:
            self.modules = [{"id": i, "kind": "snippet", "name": n, "path": f"/old/{n}.so", "declaredExecutor": "gui",
                             "hadSuccessfulRun": True, "lastExecutor": "gui"} for i, n in (("4", "stage"), ("5", "dance"))]
            self.sent: list[tuple[str, str]] = []

        def subscribe(self, prefixes: list[str], on_event: Any = None) -> None:
            pass

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            params = params or {}
            if command == "module.list":
                return self.modules
            if command == "snippet.load":
                name = Path(params["path"]).stem.rsplit("-", 1)[0]
                module = {"id": str(4 + len(self.modules)), "kind": "snippet", "name": name, "path": params["path"],
                          "declaredExecutor": "gui"}
                self.modules.append(module)
                self.sent.append(("load", module["id"]))
                return {"moduleId": module["id"], "name": name}
            if command == "stash.get":
                raise ProtocolError("there is no stash entry under that key", "stash_key_not_found")
            if command in ("snippet.release", "snippet.run"):
                self.sent.append((command.split(".")[1], str(params["moduleId"])))
                return {"operationId": str(len(self.sent)), "executor": params.get("executor", "gui")}
            raise AssertionError(command)

        def wait_for_operation(self, operation_id: str, timeout: float = 0, on_event: Any = None) -> dict:
            return {"data": {"operationId": operation_id, "outcome": "completed", "result": {}}}

    def test_outgoing_generations_go_in_reverse_order_and_new_ones_run_in_order(self) -> None:
        host = self.Host()
        with tempfile.TemporaryDirectory() as directory:
            sources = [Path(directory) / f"{name}.so" for name in ("stage", "dance")]
            for source in sources:
                source.write_bytes(b"\x7fELF")
            code, results, _shared = reload_modules(host, sources, replace=["4", "5"], timeout=1.0)
        self.assertEqual(code, 0, results)
        self.assertEqual(host.sent, [("load", "6"), ("load", "7"), ("release", "5"), ("release", "4"),
                                     ("run", "6"), ("run", "7")])
        self.assertEqual([r["supersedes"] for r in results], ["4", "5"])



class PreReplacementProtocolTests(unittest.TestCase):
    """The old reader admits real ELF records but does not expose the descriptor suffix."""

    class Host(ReloadOrderTests.Host):
        def __init__(self, directory, record):
            super().__init__()
            self.calls = []
            self.installed = {"audio": "4", "stage": "5"}
            self.record = record
            for module, name in zip(self.modules, self.installed):
                module.update(name=name, path=str(directory / "runtime-snippets" / f"{name}-old.so"))

        def request(self, command, params=None, on_event=None):
            import module_interface
            self.calls.append(command)
            params = params or {}
            if command == "stash.get":
                name, _, suffix = params["key"].rpartition("/")
                if suffix == "installed" and name in self.installed:
                    return {"moduleId": self.installed[name], "base64": ""}
            if command == "snippet.load":
                admission = module_interface.admits(module_interface.read(Path(params["path"])), self.record)
                assert admission["admitted"], admission
            if command in ("snippet.run", "snippet.release"):
                module = next(m for m in self.modules if m["id"] == params["moduleId"])
                if command == "snippet.release":
                    self.installed.pop(module["name"], None)
                else:
                    self.installed[module["name"]] = module["id"]
            # The reader rejects unknown commands, just as the old host does.
            return super().request(command, params, on_event)

    def exercise(self, directory, tool, opt_in, release_first):
        import module_interface
        import shutil
        from unittest.mock import patch
        record = {"headers": {}, "toolchain": {"compiler": "GCC", "version": "test", "cxxAbi": "1018", "layoutFlags": []},
                  "digest": module_interface.DIGEST_METHOD, "shares": []}
        host = self.Host(directory, record)
        initial = dict(host.installed)
        def elf(path, fields):
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(shutil.which("true"), path)
            module_interface.embed(path, {**record, **fields})
            return path
        for m in host.modules:
            elf(Path(m["path"]), {"buildOption": "old"})
        files = [elf(directory / (name + ".so"), {"retainedRuntime": "a" * 64} if opt_in else {})
                 for name in initial]
        refused = opt_in and not release_first
        if tool == "reload":
            code, rows, _ = reload_modules(host, files, replace=list(initial.values()), release_first=release_first)
            ids = [r["loaded"]["moduleId"] for r in rows]
        else:
            # The candidate records differ from the installed files, so up must
            # replace the installed modules and not reuse them. A fresh entry
            # exercises up's load loop.
            specs = [{"path": f.name} for f in files]
            if refused:
                specs.append({"path": elf(directory / "fresh.so", {}).name})
            with patch.object(module_interface, "host_record", return_value=(record, {})):
                code, report = bring_up(host, {"modules": specs}, directory, {}, release_first=release_first)
            rows = report["modules"][:2]
            ids = [r["id"] for r in rows]
            if refused:
                fresh = report["modules"][2]
                self.assertEqual((fresh["action"], fresh["installed"]), ("not loaded", False))
                self.assertNotIn("id", fresh)
        self.assertEqual(ids, ["6", "7"])
        self.assertNotIn("help", host.calls)
        self.assertNotIn("snippet.replace", host.calls)
        loads = [("load", "6"), ("load", "7")]
        if refused:
            self.assertEqual(code, 1)
            self.assertEqual(host.sent, loads)
            self.assertEqual(host.installed, initial)
            for mid, row in zip(ids, rows):
                self.assertFalse(row["installed"])
                self.assertIn(f"candidate {mid} remains loaded but was not installed", row["note"])
                self.assertIn("--release-first", row["note"])
        else:
            self.assertEqual(code, 0)
            self.assertEqual(host.sent, loads + [("release", "5"), ("release", "4"), ("run", "6"), ("run", "7")])
            self.assertEqual(host.installed, {"audio": "6", "stage": "7"})
            self.assertTrue(all(row["installed"] for row in rows))

    def test_new_client_with_old_host(self):
        for tool in ("reload", "up"):
            for opt_in, release_first in ((True, False), (True, True), (False, False)):
                with self.subTest(tool=tool, opt_in=opt_in, release_first=release_first), tempfile.TemporaryDirectory() as d:
                    self.exercise(Path(d), tool, opt_in, release_first)


class ManifestDefaultsTests(unittest.TestCase):
    """A manifest's defaults reach a replaced module when its predecessor's
    handover lacks them, and they leave the values in the handover as they
    were. A module whose predecessor did not hand anything over gets the
    defaults and the request."""

    class Host(ReloadOrderTests.Host):
        def __init__(self, handovers: dict[str, dict]) -> None:
            super().__init__()
            self.handovers = handovers
            self.requests: dict[str, Any] = {}

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            params = params or {}
            if command == "stash.get":
                name = params["key"].removesuffix("/handover")
                if params["key"].endswith("/handover") and name in self.handovers:
                    raw = json.dumps(self.handovers[name]).encode()
                    return {"key": params["key"], "base64": base64.b64encode(raw).decode(), "moduleId": "4"}
                raise ProtocolError("there is no stash entry under that key", "stash_key_not_found")
            if command == "snippet.run":
                self.requests[str(params["moduleId"])] = params.get("request")
            return super().request(command, params, on_event)

    def reload(self, host: "ManifestDefaultsTests.Host") -> list[dict]:
        with tempfile.TemporaryDirectory() as directory:
            sources = [Path(directory) / f"{name}.so" for name in ("stage", "dance")]
            for source in sources:
                source.write_bytes(b"\x7fELF")
            defaults = [{"stateFile": "/new/state.json", "styleKey": "scene.style"}, {"agentSocket": "/run/a.sock"}]
            fallbacks = [{**defaults[0], "fullscreen": True}, dict(defaults[1])]
            code, results, _shared = reload_modules(host, sources, replace=["4", "5"], fallback_requests=fallbacks,
                                                    defaults=defaults, timeout=1.0)
        self.assertEqual(code, 0, results)
        return results

    def test_a_default_the_handover_lacks_is_added_and_one_it_holds_is_kept(self) -> None:
        host = self.Host({"stage": {"stateFile": "/old/state.json", "panel": "chat"}})
        results = self.reload(host)
        self.assertEqual(host.requests["6"], {"styleKey": "scene.style"})
        self.assertEqual(results[0]["defaultsAdded"], ["styleKey"])

    def test_a_module_whose_predecessor_handed_nothing_over_gets_defaults_and_request(self) -> None:
        host = self.Host({"stage": {"stateFile": "/old/state.json"}})
        self.reload(host)
        self.assertEqual(host.requests["7"], {"agentSocket": "/run/a.sock"})


SCENE_HEADER = "source:include/demo/scene.h"


class SharedClosureTests(unittest.TestCase):
    """reload and up run shared_closure before anything is loaded. A module
    that stays in the host and joins an object of the reload at another
    identity is rebuilt and reloaded with the rest. A join still held by a
    released generation is a fault and is left alone. Files or rebuilt modules
    that disagree on an identity are refused unless a split is allowed. The
    host is a fake that answers module.list, stash.get and object.tree on the
    index, and the module files are copies of an executable with a record
    embedded, as in a real module."""

    def setUp(self) -> None:
        import module_interface
        self.module_interface = module_interface
        folder = tempfile.TemporaryDirectory(prefix="qtra-shared-closure-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.tree = self.root / "tree"
        self.build = self.root / "build"
        self.tree.mkdir()
        self.build.mkdir()
        (self.build / "CMakeCache.txt").write_text(f"CMAKE_HOME_DIRECTORY:INTERNAL={self.tree}\n")
        self.names = module_interface.index_names()
        self.rebuilt: list[str] = []

    def elf(self, name: str, record: dict) -> Path:
        import shutil
        path = self.root / name
        shutil.copyfile(shutil.which("true"), path)
        path.chmod(0o755)
        self.module_interface.embed(path, record)
        return path

    def record(self, unit: str, shares: list[dict], headers: tuple[str, ...] = ()) -> dict:
        return {"headers": {name: {"digest": "d"} for name in headers}, "toolchain": {"compiler": "GCC", "version": "test", "cxxAbi": "1018", "layoutFlags": []},
                "digest": self.module_interface.DIGEST_METHOD, "sources": [f"source:{unit}"],
                "buildDir": str(self.build), "shares": shares}

    @staticmethod
    def scene(identity: str) -> list[dict]:
        return [{"object": "sceneDepth", "header": SCENE_HEADER, "identity": identity}]

    class Host:
        def __init__(self, modules: list[dict], installed: dict[str, str], index: list[tuple[str, str, list[str]]],
                     names: dict[str, str]) -> None:
            self.modules = modules
            self.installed = installed
            self.index = index
            self.names = names
            self.socket_path = "/fake.sock"

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            params = params or {}
            if command == "module.list":
                return self.modules
            if command == "stash.get":
                name, _slash, what = params["key"].rpartition("/")
                if what == "installed" and name in self.installed:
                    return {"moduleId": self.installed[name], "base64": ""}
                raise ProtocolError("there is no stash entry under that key", "stash_key_not_found")
            if command == "object.tree":
                if params.get("objectName") != self.names["sharedIndexName"] or not self.index:
                    raise ProtocolError("there is no QObject named that", "object_not_found")
                return {"objectName": self.names["sharedIndexName"], "children": [
                    {"objectName": f"{self.names['sharedEntryPrefix']}{identity} {name}",
                     "children": [{"objectName": self.names["joinerPrefix"] + path} for path in joiners]}
                    for name, identity, joiners in self.index]}
            raise AssertionError(command)

    def module(self, module_id: str, name: str, unit: str, shares: list[dict],
               headers: tuple[str, ...] = ()) -> dict:
        path = self.elf(f"{name}-{module_id}.so", self.record(unit, shares, headers))
        return {"id": module_id, "kind": "snippet", "name": name, "path": str(path), "hadSuccessfulRun": True}

    def rebuild_to(self, identity: str):
        def rebuild(client: Any, module: dict, record: dict, checkout: Path, build_dir: Path) -> Path:
            self.assertEqual((checkout, build_dir), (self.tree, self.build))
            self.rebuilt.append(module["id"])
            unit = record["sources"][0].partition(":")[2]
            return self.elf(f"rebuilt-{module['id']}.so", self.record(unit, self.scene(identity), (SCENE_HEADER,)))
        return rebuild

    def test_joiners_that_stay_at_another_identity_are_rebuilt(self) -> None:
        audio = self.module("1", "audio", "snippets/audio_pulse.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        stage = self.module("4", "stage", "booth/stage/stage.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        dance = self.module("5", "dance", "booth/stage/dance.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        other = self.module("6", "clock", "snippets/clock.cpp", [])
        host = self.Host([audio, stage, dance, other], {"audio": "1", "stage": "4", "dance": "5", "clock": "6"},
                         [("sceneDepth", "a" * 16, [audio["path"], stage["path"], dance["path"]])], self.names)
        new_stage = self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        shared = shared_closure(host, [new_stage], ["4"], rebuild=self.rebuild_to("b" * 16))
        self.assertNotIn("refused", shared)
        self.assertEqual(sorted(self.rebuilt), ["1", "5"])
        self.assertEqual([(a["replace"], a["action"]) for a in shared["added"]], [("1", "rebuilt"), ("5", "rebuilt")])
        self.assertTrue(all("joins sceneDepth at " + "a" * 16 in a["reasons"][0] for a in shared["added"]))
        self.assertEqual(shared["objects"], {"sceneDepth": "b" * 16})
        self.assertEqual(shared["checkout"], str(self.tree))
        self.assertEqual(shared["splits"], [])
        # The set comes up in the order of each module's first load into the
        # host.
        ordered = ordered_with([{"name": "stage", "orderId": "4"}],
                               [{"name": n, "orderId": a["replace"]} for n, a in zip(("audio", "dance"), shared["added"])])
        self.assertEqual([e["name"] for e in ordered], ["audio", "stage", "dance"])

    def test_a_plan_names_the_joiners_and_builds_nothing(self) -> None:
        stage = self.module("4", "stage", "booth/stage/stage.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        dance = self.module("5", "dance", "booth/stage/dance.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        host = self.Host([stage, dance], {"stage": "4", "dance": "5"},
                         [("sceneDepth", "a" * 16, [stage["path"], dance["path"]])], self.names)
        new_stage = self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        shared = shared_closure(host, [new_stage], ["4"], plan_only=True, rebuild=self.rebuild_to("b" * 16))
        self.assertEqual(self.rebuilt, [])
        self.assertEqual([(a["replace"], a["action"]) for a in shared["added"]], [("5", "would rebuild")])

    def test_an_installed_module_that_has_not_joined_yet_is_rebuilt_by_its_record(self) -> None:
        # The orbit is installed and switched off, so it has not acquired the
        # scene, and the index holds only the stage's join. The orbit's
        # interface record lists the scene at the identity used for its join
        # once it is switched on.
        stage = self.module("4", "stage", "booth/stage/stage.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        orbit = self.module("2", "orbit", "snippets/orbit_sphere.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        host = self.Host([orbit, stage], {"orbit": "2", "stage": "4"},
                         [("sceneDepth", "a" * 16, [stage["path"]])], self.names)
        new_stage = self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        planned = shared_closure(host, [new_stage], ["4"], plan_only=True, rebuild=self.rebuild_to("b" * 16))
        self.assertEqual([(a["replace"], a["action"]) for a in planned["added"]], [("2", "would rebuild")])
        self.assertIn("has not joined sceneDepth yet, and its interface record lists it at " + "a" * 16,
                      planned["added"][0]["reasons"][0])
        shared = shared_closure(host, [new_stage], ["4"], rebuild=self.rebuild_to("b" * 16))
        self.assertNotIn("refused", shared)
        self.assertEqual(self.rebuilt, ["2"])
        self.assertEqual(shared["splits"], [])
        self.assertEqual(shared["unread"], [])
        # An orbit that is installed at the reload's identity stays as it is.
        self.rebuilt.clear()
        current = self.module("3", "orbit", "snippets/orbit_sphere.cpp", self.scene("b" * 16), (SCENE_HEADER,))
        host = self.Host([current, stage], {"orbit": "3", "stage": "4"},
                         [("sceneDepth", "a" * 16, [stage["path"]])], self.names)
        shared = shared_closure(host, [new_stage], ["4"], rebuild=self.rebuild_to("b" * 16))
        self.assertEqual((shared["added"], self.rebuilt, shared["splits"]), ([], [], []))

    def test_a_module_whose_record_cannot_be_read_is_reported(self) -> None:
        stage = self.module("4", "stage", "booth/stage/stage.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        orbit = self.module("2", "orbit", "snippets/orbit_sphere.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        Path(orbit["path"]).unlink()
        host = self.Host([orbit, stage], {"orbit": "2", "stage": "4"},
                         [("sceneDepth", "a" * 16, [stage["path"]])], self.names)
        new_stage = self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        shared = shared_closure(host, [new_stage], ["4"], plan_only=True)
        self.assertEqual(shared["added"], [])
        self.assertEqual([(u["module"], u["name"]) for u in shared["unread"]], [("2", "orbit")])

    def test_a_join_a_released_generation_still_holds_is_a_fault(self) -> None:
        old = self.module("2", "stage", "booth/stage/stage.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        stage = self.module("4", "stage", "booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,))
        dance = self.module("5", "dance", "booth/stage/dance.cpp", self.scene("b" * 16), (SCENE_HEADER,))
        host = self.Host([old, stage, dance], {"stage": "4", "dance": "5"},
                         [("sceneDepth", "a" * 16, [old["path"]]),
                          ("sceneDepth", "b" * 16, [stage["path"], dance["path"]])], self.names)
        new_dance = self.elf("dance.so", self.record("booth/stage/dance.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        shared = shared_closure(host, [new_dance], ["5"], rebuild=self.rebuild_to("b" * 16))
        self.assertNotIn("refused", shared)
        self.assertEqual(self.rebuilt, [])
        self.assertEqual([(f["module"], f["identity"]) for f in shared["faults"]], [("2", "a" * 16)])
        self.assertIn("keeper outlived its release", shared["faults"][0]["problem"])

    def test_files_that_disagree_on_an_identity_are_refused_unless_a_split_is_allowed(self) -> None:
        host = self.Host([], {}, [], self.names)
        files = [self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("a" * 16), (SCENE_HEADER,))),
                 self.elf("dance.so", self.record("booth/stage/dance.cpp", self.scene("b" * 16), (SCENE_HEADER,)))]
        refused = shared_closure(host, files, [None, None])
        self.assertIn("built from different code of a shared object", refused["refused"])
        self.assertEqual(refused["splits"][0]["object"], "sceneDepth")
        allowed = shared_closure(host, files, [None, None], allow_split=True)
        self.assertNotIn("refused", allowed)
        self.assertEqual(len(allowed["splits"]), 1)

    def test_a_split_that_remains_after_the_rebuild_is_refused(self) -> None:
        dance = self.module("5", "dance", "booth/stage/dance.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        host = self.Host([dance], {"dance": "5"}, [("sceneDepth", "a" * 16, [dance["path"]])], self.names)
        new_stage = self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        refused = shared_closure(host, [new_stage], [None], rebuild=self.rebuild_to("c" * 16))
        self.assertEqual(self.rebuilt, ["5"])
        self.assertIn("still joined at two identities", refused["refused"])
        allowed = shared_closure(host, [new_stage], [None], allow_split=True, rebuild=self.rebuild_to("c" * 16))
        self.assertNotIn("refused", allowed)

    def test_a_reload_refused_for_a_shared_object_hands_over_and_runs_nothing(self) -> None:
        dance = self.module("5", "dance", "booth/stage/dance.cpp", self.scene("a" * 16), (SCENE_HEADER,))
        host = self.Host([dance], {"dance": "5"}, [("sceneDepth", "a" * 16, [dance["path"]])], self.names)
        new_stage = self.elf("stage.so", self.record("booth/stage/stage.cpp", self.scene("b" * 16), (SCENE_HEADER,)))
        host.subscribe = lambda prefixes, on_event=None: None
        answer = host.request

        def request(command: str, params: dict | None = None, on_event: Any = None) -> Any:
            # A load registers the module without running it. A release or a
            # run would reach the fake's AssertionError.
            if command == "snippet.load":
                host.modules.append({"id": "9", "kind": "snippet", "name": "stage", "path": params["path"]})
                return {"moduleId": "9", "name": "stage"}
            return answer(command, params, on_event)

        host.request = request
        code, results, shared = reload_modules(host, [new_stage], rebuild=self.rebuild_to("c" * 16))
        self.assertEqual(code, 1)
        self.assertIn("the reload stopped before any run or handover", results[0]["note"])
        self.assertFalse(results[0]["installed"])
        self.assertIn("still joined at two identities", shared["refused"])


class ManifestTests(unittest.TestCase):
    def test_variables_fill_a_request_and_unset_ones_leave_their_field_out(self) -> None:
        request = {"stateFile": {"$var": "stateFile"}, "fullscreen": {"$var": "fullscreen"},
                   "panel": {"$var": "panel", "default": False}, "nested": {"socket": {"$var": "socket"}},
                   "list": [{"$var": "missing"}, 1]}
        self.assertEqual(substitute(request, {"stateFile": "/s.json", "socket": "/a.sock"}),
                         {"stateFile": "/s.json", "panel": False, "nested": {"socket": "/a.sock"}, "list": [1]})


class UpAdmissionTests(unittest.TestCase):
    """agentctl up asks tools/module_interface.py whether the host would admit
    each module file, and it does not load any module when one would be
    refused. As for a real host, the host's record is read from the executable
    of its process: a copy of sleep with the record embedded, running for the
    length of a test."""

    HOST = {"headers": {"source:src/w.h": {"digest": "a", "as": ["include:w.h"]}},
            "toolchain": {"compiler": "GCC", "version": "test", "cxxAbi": "1018", "layoutFlags": []}}

    class Host:
        def __init__(self, record: dict) -> None:
            import module_interface
            import shutil
            self.loads: list[dict] = []
            self.folder = tempfile.TemporaryDirectory()
            executable = Path(self.folder.name) / "host"
            shutil.copyfile(shutil.which("sleep"), executable)
            executable.chmod(0o755)
            module_interface.embed(executable, record)
            self.process = subprocess.Popen([str(executable), "60"])

        def close(self) -> None:
            self.process.kill()
            self.process.wait()
            self.folder.cleanup()

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            if command == "hello":
                return {"pid": self.process.pid, "uid": os.getuid(), "buildId": "b"}
            if command == "module.list":
                return []
            if command == "snippet.load":
                self.loads.append(params)
                raise ProtocolError("refused", "load_failed")
            raise AssertionError(command)

    def module(self, folder: Path, name: str, digest: str) -> None:
        import module_interface
        import shutil
        shutil.copyfile("/bin/true", folder / name)
        module_interface.embed(folder / name, {**self.HOST, "headers": {"source:src/w.h": {"digest": digest}},
                                               "digest": module_interface.DIGEST_METHOD})

    def test_a_module_the_host_would_refuse_stops_the_bring_up_before_anything_loads(self) -> None:
        import module_interface
        host = self.Host({**self.HOST, "digest": module_interface.DIGEST_METHOD})
        self.addCleanup(host.close)
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            self.module(folder, "agrees.so", "a")
            self.module(folder, "differs.so", "b")
            manifest = {"modules": [{"path": "agrees.so"}, {"path": "differs.so"}]}
            code, report = bring_up(host, manifest, folder, {})
        self.assertEqual(code, 1)
        self.assertEqual(host.loads, [])
        self.assertEqual(report["hostRecord"]["from"], f"/proc/{host.process.pid}/exe")
        verdicts = {m["path"]: m["predictedAdmission"] for m in report["modules"]}
        self.assertFalse(any("admission" in m for m in report["modules"]), report)
        self.assertTrue(verdicts["agrees.so"]["admitted"])
        self.assertFalse(verdicts["differs.so"]["admitted"])
        self.assertIn("source:src/w.h", verdicts["differs.so"]["reason"])
        self.assertIn("differs.so", report["note"])

    def test_a_loaded_module_reports_the_prediction_and_the_hosts_answer_apart(self) -> None:
        import module_interface

        class Admitting(self.Host):
            """Loads the module, runs it, and lists it as admitted by its
            interface with one header compared."""

            def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
                if command == "snippet.load":
                    self.loads.append(params)
                    return {"moduleId": "7"}
                if command == "module.list":
                    return [{"id": "7", "kind": "snippet", "name": "w", "path": self.loads[-1]["path"],
                             "declaredExecutor": "gui", "admittedBy": "interface",
                             "interfaceHeadersCompared": 1, "acceptedHeaders": []}] if self.loads else []
                if command == "snippet.run":
                    return {"operationId": "1"}
                if command == "stash.get":
                    # up reads the stash entry that would give a newly loaded
                    # module its starting state, and this fake host does not
                    # have one.
                    raise ProtocolError("there is no stash entry under that key", "stash_key_not_found")
                return super().request(command, params, on_event)

            def wait_for_operation(self, operation_id: str, *, timeout: float | None = None,
                                   on_event: Any = None) -> dict:
                return {"data": {"outcome": "completed", "result": {}}}

        host = Admitting({**self.HOST, "digest": module_interface.DIGEST_METHOD})
        self.addCleanup(host.close)
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            self.module(folder, "agrees.so", "a")
            code, report = bring_up(host, {"modules": [{"path": "agrees.so"}]}, folder, {})
        self.assertEqual(code, 0, report)
        (entry,) = report["modules"]
        self.assertEqual(entry["action"], "loaded")
        self.assertEqual((entry["predictedAdmission"]["admitted"], entry["predictedAdmission"]["by"]),
                         (True, "interface"), entry)
        self.assertEqual(entry["admission"], {"by": "interface", "compared": 1, "accepted": [],
                                              "from": "module.list"})


class AcceptRoute(unittest.TestCase):
    """The headers accepted for a load go to the host's own module check in the
    snippet.load request, and agentctl does not send them in any other request.
    """

    class Host:
        def __init__(self) -> None:
            self.commands: list[tuple[str, dict | None]] = []

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            self.commands.append((command, params))
            if command == "snippet.load":
                return {"moduleId": "61"}
            raise AssertionError(command)

    def test_the_accepted_headers_go_in_the_load_request(self) -> None:
        from agentctl import load_module
        host = self.Host()
        with tempfile.NamedTemporaryFile(suffix=".so") as module:
            load_module(host, Path(module.name), ["source:src/w.h"])
            self.assertEqual(host.commands, [("snippet.load", {"path": module.name,
                                                                "acceptHeaders": ["source:src/w.h"]})])

    def test_without_accepted_headers_the_request_names_none(self) -> None:
        from agentctl import load_module
        host = self.Host()
        with tempfile.NamedTemporaryFile(suffix=".so") as module:
            load_module(host, Path(module.name))
            self.assertEqual(host.commands, [("snippet.load", {"path": module.name})])


class AdmissionFromModuleList(unittest.TestCase):
    """agentctl reads a new generation's admission only from module.list."""

    class Host:
        def __init__(self, modules):
            self.modules, self.commands = modules, []

        def request(self, command, params=None, on_event=None):
            self.commands.append(command)
            if command == "module.list":
                return self.modules
            raise AssertionError(f"admission_of asked the host for {command}")

        def wait_for_operation(self, operation_id, *, timeout=None, on_event=None):
            raise AssertionError("admission_of waited for an operation")

    def test_module_list_reports_it(self):
        from agentctl import admission_of
        host = self.Host([{"id": "7", "kind": "snippet", "path": "/m.so", "admittedBy": "interface",
                           "interfaceHeadersCompared": 650, "acceptedHeaders": []}])
        self.assertEqual(admission_of(host, "7"), {"by": "interface", "compared": 650, "accepted": [], "from": "module.list"})
        self.assertEqual(host.commands, ["module.list"])
        self.assertIsNone(admission_of(host, "99"))


if __name__ == "__main__":
    unittest.main()
