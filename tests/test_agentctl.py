from __future__ import annotations

import json
import os
import socket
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
    run_generation,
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

    Running agentctl straight after starting the application is the ordinary
    way to use the two, and before this the first command failed with a bare
    "[Errno 2] No such file or directory" because the socket was not bound
    yet.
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
            self.assertIn(f"no agent is listening at {path}", errors.getvalue())
            self.assertGreaterEqual(elapsed, 0.3)
            self.assertLess(elapsed, 3.0)

    def test_a_stale_socket_file_is_waited_on_too(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "agent.sock"
            # Bound and never listened on: the file exists and connecting to
            # it is refused, as with one left by a process that was killed.
            stale = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            stale.bind(os.fspath(path))
            try:
                errors = StringIO()
                with redirect_stderr(errors):
                    status = main(["--socket", os.fspath(path), "--wait", "0.3", "call", "hello"])
            finally:
                stale.close()
            self.assertEqual(status, 2)
            self.assertIn("no agent is listening", errors.getvalue())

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

        The event arrives on the same socket as the response. Discarding it left
        a later wait_for_operation waiting for something that had already
        happened, which times out and reads as the application hanging.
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
        """Draining must not consume what it passes over.

        Two operations can finish while one command is in flight. Waiting for
        the second must leave the first's completion available, or the fix for
        the dropped-event bug simply moves the drop somewhere else.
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
        """The socket loop must retain what it reads past, not only the drain.

        Both completions arrive after the wait has started, so they come off the
        socket, not out of the deferred queue. Waiting for the second
        must leave the first available.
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
    """How reload classifies what the outgoing generation did.

    The distinction these cover is the whole reason reload asks a module to
    release instead of sending it a payload and hoping: a module that cannot
    have installed anything must not read as a failure, because a handover with
    nothing to do would then stop the reload and leave a module resident on
    every retry.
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
        # A module loaded but never run cannot hold an install, so there is
        # nothing for a handover to undo. Reporting this as a failure wedged
        # every later reload, because the generation matched by name stayed the
        # newest one forever.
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
        """no_recorded_executor now means the module was never run at all.

        The agent resolves the executor from the last successful run, then from
        the last attempt, and only answers this when there was neither. A module
        that has never run cannot have installed anything, so there is nothing
        for a handover to undo and nothing to send a payload about. The case
        that used to hide here, installed and then failed, resolves to the
        executor that attempt used, and never reaches the client.
        """
        sent: list[Any] = []

        class Client:
            def request(self, command: str, params: Any = None, on_event: Any = None) -> Any:
                sent.append((command, (params or {}).get("executor")))
                raise ProtocolError("no_recorded_executor: never run", "no_recorded_executor")

            def wait_for_operation(self, *args: Any, **kwargs: Any) -> Any:
                raise AssertionError("nothing should be awaited")

        result = hand_over(Client(), {"id": "1"}, None, None, '{"restore": true}', 1.0)
        self.assertEqual(result["outcome"], "never-ran")
        self.assertEqual(sent, [("snippet.release", None)])



class ScriptedClient:
    """Answers module.list, stash.get and snippet.run from tables; a run's
    answer is looked up by module and request and given the executor it ran
    under. runs records each snippet.run as sent, with None for an executor the
    request left out; the fake host then decides as `keeps` says (a host that
    keeps a module to its declared executor), and otherwise runs it under gui,
    its own choice, and its answer names the executor it chose."""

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
            raise ProtocolError("no stash entry under that key", "stash_key_not_found")
        if command == "snippet.run":
            self.runs.append((params["moduleId"], params.get("executor"), params["request"]))
            ran_under = params.get("executor") or self.keeps.get(params["moduleId"], "gui")
            self.ran_under.append(ran_under)
            return {"operationId": str(len(self.runs)), "executor": ran_under, "moduleId": params["moduleId"]}
        raise AssertionError(command)

    def wait_for_operation(self, operation_id: str, timeout: float = 0, on_event: Any = None) -> dict:
        module, _sent, request = self.runs[int(operation_id) - 1]
        return {"data": self.answers[module](self.ran_under[int(operation_id) - 1], request)}


def describes(executor: str | None):
    """A module that answers describe with `executor` and completes any other run."""
    def answer(ran_under: str, request: dict) -> dict:
        if request.get("describe"):
            return {"outcome": "completed", "result": {"name": "m", "executor": executor, "installed": False}}
        return {"outcome": "completed", "result": {"ranUnder": ran_under}}
    return answer


def ignores_describe(ran_under: str, request: dict) -> dict:
    return {"outcome": "completed", "result": {"ranUnder": ran_under}}


class CurrentGenerationTests(unittest.TestCase):
    def test_the_writer_of_the_installed_entry_is_current_and_the_newest_that_ran_stands_in_without_one(self) -> None:
        modules = [{"id": i, "name": n, "kind": "snippet", "hadSuccessfulRun": True}
                   for i, n in (("3", "m"), ("7", "m"), ("9", "other"))]
        modules.append({"id": "11", "name": "m", "kind": "snippet", "hadSuccessfulRun": False, "hadAttemptedRun": False})
        client = ScriptedClient(modules, stash={"m/installed": "3"})
        self.assertEqual(current_generation(client, "m"), (modules[0], "installed entry"))
        # 11 is newer, and was loaded and never run, so it installed nothing.
        current, found = current_generation(ScriptedClient(modules), "m")
        self.assertEqual(current, modules[1])
        self.assertIn("newest", found)
        self.assertEqual(current_generation(ScriptedClient(modules), "absent"), (None, "none loaded"))
        unrun = [m for m in modules if m["id"] == "11"]
        self.assertEqual(current_generation(ScriptedClient(unrun), "m"), (None, "none of that name has run"))


class PersistStashTests(unittest.TestCase):
    def test_a_host_without_stash_persist_keeps_its_stash_in_memory_and_up_goes_on(self) -> None:
        class OlderHost:
            def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
                raise ProtocolError("unknown command", "unknown_command")

        answer = persist_stash(OlderHost(), Path("/tmp/stash.json"), restore=True)
        self.assertEqual((answer["persisted"], answer["path"]), (False, "/tmp/stash.json"))

    def test_another_refusal_stops_up(self) -> None:
        class Refusing:
            def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
                raise ProtocolError("path must be an absolute file path", "invalid_parameter")

        with self.assertRaises(ProtocolError):
            persist_stash(Refusing(), Path("/tmp/stash.json"), restore=False)


class RunGenerationTests(unittest.TestCase):
    """Where a newly loaded generation runs when --executor is not given.

    Which host the fake answers for decides the source: a host built with the
    descriptor's executor field reports it in module.list (declaredExecutor),
    and agentctl takes it from there ("descriptor"); a host built before the
    field (the 1b010c0c host) lists the module without that key, and agentctl
    asks the module {"describe": true} ("describe")."""

    # module.list entries of module 12 as each host writes them.
    BEFORE_THE_FIELD = {"id": "12", "name": "m", "kind": "snippet"}

    def test_on_a_host_before_the_field_a_module_runs_under_the_executor_it_describes(self) -> None:
        # The live crash: a reloaded stage ran under render inside the cube's
        # paint. It declares gui, whatever the outgoing generation recorded.
        for declared in ("gui", "render"):
            with self.subTest(declared=declared):
                client = ScriptedClient([self.BEFORE_THE_FIELD], answers={"12": describes(declared)})
                ran = run_generation(client, "12", {"id": "9", "hadSuccessfulRun": True, "lastExecutor": "render"},
                                     None, None, {"stateFile": "s"}, 5)
                self.assertEqual(ran["executor"], {"executor": declared, "source": "describe"})
                self.assertEqual(client.runs[-1], ("12", declared, {"stateFile": "s"}))

    def test_on_a_host_with_the_field_the_declared_executor_skips_the_question(self) -> None:
        for declared in ("gui", "render"):
            with self.subTest(declared=declared):
                modules = [{**self.BEFORE_THE_FIELD, "declaredExecutor": declared}]
                # The module would answer describe otherwise; it is not asked.
                other = "render" if declared == "gui" else "gui"
                client = ScriptedClient(modules, answers={"12": describes(other)})
                ran = run_generation(client, "12", {"id": "9", "hadSuccessfulRun": True, "lastExecutor": other},
                                     None, None, {"x": 1}, 5)
                self.assertEqual(ran["executor"], {"executor": declared, "source": "descriptor"})
                self.assertEqual(client.runs, [("12", declared, {"x": 1})])

    def test_an_explicit_executor_skips_the_question(self) -> None:
        client = ScriptedClient([], answers={"12": describes("gui")})
        ran = run_generation(client, "12", None, "render", None, {}, 5)
        self.assertEqual(ran["executor"], {"executor": "render", "source": "request"})
        self.assertEqual(client.runs, [("12", "render", {})])

    # A module that declares no executor, as each host lists it.
    DECLARING_NONE = {"before the field": BEFORE_THE_FIELD,
                      "with the field": {**BEFORE_THE_FIELD, "declaredExecutor": None}}

    def test_a_module_that_answers_describe_and_declares_none_runs_where_its_predecessor_ran(self) -> None:
        # It answers {"executor": null}: an answer, not a module without describe.
        for host, entry in self.DECLARING_NONE.items():
            with self.subTest(host=host):
                client = ScriptedClient([entry], answers={"12": describes(None)})
                ran = run_generation(client, "12", {"id": "9", "hadSuccessfulRun": True, "lastExecutor": "render"},
                                     None, None, {"x": 1}, 5)
                self.assertEqual((ran["executor"]["executor"], ran["executor"]["source"]), ("render", "recorded"))
                self.assertIn("declares no executor", ran["executor"]["note"])
                self.assertEqual(client.runs, [("12", "render", {"describe": True}), ("12", "render", {"x": 1})])

    def test_without_a_predecessor_the_request_names_no_executor_and_the_host_decides(self) -> None:
        for host, entry in self.DECLARING_NONE.items():
            with self.subTest(host=host):
                client = ScriptedClient([entry], answers={"12": describes(None)}, keeps={"12": "render"})
                ran = run_generation(client, "12", None, None, None, {"x": 1}, 5)
                # The executor reported is the one the host started it under.
                self.assertEqual((ran["executor"]["executor"], ran["executor"]["source"]), ("render", "host"))
                self.assertEqual(client.runs, [("12", None, {"describe": True}), ("12", None, {"x": 1})])

    def test_with_nothing_recorded_the_describe_question_names_no_executor(self) -> None:
        # A host that keeps a module to its declared executor without listing it
        # (the older host with the executor check): the question goes with no
        # executor, the host runs it under render, and the module's answer
        # names the executor of the run.
        client = ScriptedClient([self.BEFORE_THE_FIELD], answers={"12": describes("render")}, keeps={"12": "render"})
        ran = run_generation(client, "12", None, None, None, {"stateFile": "s"}, 5)
        self.assertEqual(ran["executor"], {"executor": "render", "source": "describe"})
        self.assertEqual(client.runs, [("12", None, {"describe": True}), ("12", "render", {"stateFile": "s"})])

    def test_a_module_without_describe_runs_where_the_outgoing_generation_ran(self) -> None:
        for host, entry in self.DECLARING_NONE.items():
            with self.subTest(host=host):
                client = ScriptedClient([entry], answers={"12": ignores_describe})
                outgoing = {"id": "9", "hadSuccessfulRun": False, "hadAttemptedRun": True,
                            "lastAttemptedExecutor": "render"}
                ran = run_generation(client, "12", outgoing, None, None, {"x": 1}, 5)
                self.assertEqual(ran["executor"]["source"], "recorded")
                self.assertEqual(client.runs, [("12", "render", {"describe": True}), ("12", "render", {"x": 1})])

    def test_without_a_declaration_or_a_record_the_caller_has_to_name_the_executor(self) -> None:
        for host, entry in self.DECLARING_NONE.items():
            with self.subTest(host=host):
                client = ScriptedClient([entry], answers={"12": ignores_describe})
                with self.assertRaisesRegex(ValueError, "--executor") as refused:
                    run_generation(client, "12", None, None, None, {}, 5)
                # It says where the host ran the question, which named none.
                self.assertIn("the host ran it under gui", str(refused.exception))
                self.assertEqual(client.runs, [("12", None, {"describe": True})])


class ReloadOrderTests(unittest.TestCase):
    """reload_modules loads every new object first, then hands the outgoing
    generations over in reverse order of its sources, and runs the new ones in
    the order given. A caller relies on it: a module that others depend on,
    listed first, is released after them and comes up before them, as
    `reload <stage> <dance>` releases the old dance before the old stage."""

    class Host:
        """Lists two installed generations, stage 4 and dance 5, that declare
        gui, loads each new object as the next id, and records the order of
        every load, release and run."""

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
                raise ProtocolError("no stash entry under that key", "stash_key_not_found")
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
            code, results = reload_modules(host, sources, replace=["4", "5"], timeout=1.0)
        self.assertEqual(code, 0, results)
        self.assertEqual(host.sent, [("load", "6"), ("load", "7"), ("release", "5"), ("release", "4"),
                                     ("run", "6"), ("run", "7")])
        self.assertEqual([r["supersedes"] for r in results], ["4", "5"])


class ManifestTests(unittest.TestCase):
    def test_variables_fill_a_request_and_unset_ones_leave_their_field_out(self) -> None:
        request = {"stateFile": {"$var": "stateFile"}, "fullscreen": {"$var": "fullscreen"},
                   "panel": {"$var": "panel", "default": False}, "nested": {"socket": {"$var": "socket"}},
                   "list": [{"$var": "missing"}, 1]}
        self.assertEqual(substitute(request, {"stateFile": "/s.json", "socket": "/a.sock"}),
                         {"stateFile": "/s.json", "panel": False, "nested": {"socket": "/a.sock"}, "list": [1]})


class UpAdmissionTests(unittest.TestCase):
    """agentctl up asks tools/module_interface.py whether the host would admit
    each module file, and loads nothing when one would be refused. The host
    here is one built before records existed, whose record the patch_bind
    bridge keeps in its stash."""

    HOST = {"headers": {"source:src/w.h": {"digest": "a", "as": ["include:w.h"]}}, "layout": "L"}

    class Host:
        def __init__(self, record: dict) -> None:
            self.record, self.loads = record, []

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            if command == "hello":
                return {"pid": os.getpid(), "uid": os.getuid(), "buildId": "b"}
            if command == "stash.get":
                import base64
                return {"key": params["key"], "moduleId": "16",
                        "base64": base64.b64encode(json.dumps(self.record).encode()).decode()}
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
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            self.module(folder, "agrees.so", "a")
            self.module(folder, "differs.so", "b")
            manifest = {"modules": [{"path": "agrees.so"}, {"path": "differs.so"}]}
            code, report = bring_up(host, manifest, folder, {})
        self.assertEqual(code, 1)
        self.assertEqual(host.loads, [])
        self.assertEqual(report["hostRecord"]["from"], "stash")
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
                return super().request(command, params, on_event)

            def wait_for_operation(self, operation_id: str, *, timeout: float | None = None,
                                   on_event: Any = None) -> dict:
                return {"data": {"outcome": "completed", "result": {}}}

        host = Admitting({**self.HOST, "digest": module_interface.DIGEST_METHOD})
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
    """Where agentctl sends the headers a load accepts on a host built before
    records existed: to the generation of the patch-service module whose check
    decides loads now, asked from the newest down."""

    # Statuses as the generations report them: 16 is built before the check,
    # 34 from c3af3c4 (no `selected.open`), 49 and later from 27946cd on.
    D889348 = {"redirected": True}

    @staticmethod
    def c3af3c4(selected: bool) -> dict:
        return {"redirected": True, "stillSelected": selected, "moduleCheck": True}

    @staticmethod
    def later(ours: bool) -> dict:
        return {"redirected": True, "moduleCheck": True,
                "selected": {word: {"module": "49" if ours else "60", "ours": ours}
                             for word in ("bindReplacement", "releaseBinding", "open")}}

    class Host:
        def __init__(self, statuses: dict[str, dict]) -> None:
            import module_interface
            self.statuses, self.runs, self.loads, self.operations = statuses, [], [], {}
            self.executors: list[tuple[str, str | None]] = []
            self.modules = [{"id": module, "kind": "snippet", "name": module_interface.BRIDGE_NAME}
                            for module in statuses] + [{"id": "50", "kind": "snippet", "name": "stage"}]

        def request(self, command: str, params: dict | None = None, on_event: Any = None) -> Any:
            import base64
            if command == "hello":
                return {"pid": os.getpid(), "uid": os.getuid(), "buildId": "b"}
            if command == "stash.get":
                # The record entry names the last generation that wrote it,
                # which need not be the one that decides.
                return {"key": params["key"], "moduleId": "49",
                        "base64": base64.b64encode(json.dumps({"headers": {}}).encode()).decode()}
            if command == "module.list":
                return self.modules
            if command == "snippet.run":
                self.runs.append((params["moduleId"], params["request"].get("action")))
                self.executors.append((params["moduleId"], params.get("executor")))
                operation = str(len(self.runs))
                result = (self.statuses[params["moduleId"]] if params["request"].get("action") == "status"
                          else {"accepted": params["request"]["headers"]})
                self.operations[operation] = {"data": {"outcome": "completed", "result": result}}
                return {"operationId": operation}
            if command == "snippet.load":
                self.loads.append(params)
                return {"moduleId": "61"}
            raise AssertionError(command)

        def wait_for_operation(self, operation_id: str, *, timeout: float | None = None,
                               on_event: Any = None) -> dict:
            return self.operations[operation_id]

    def load(self, host: "AcceptRoute.Host") -> dict:
        from agentctl import load_module
        with tempfile.NamedTemporaryFile(suffix=".so") as module:
            return load_module(host, Path(module.name), ["source:src/w.h"])

    def test_each_generation_runs_under_the_executor_it_declares_or_gui(self) -> None:
        # Generations built before the patch-service module declared its
        # executor, on a host whose module.list reports no declaration, run
        # under PATCH_SERVICE_EXECUTOR; one whose declaration module.list
        # reports runs under that one, which the fake gives as render to tell
        # the two sources apart.
        host = self.Host({"16": self.D889348, "34": self.c3af3c4(False), "49": self.later(True)})
        self.load(host)
        self.assertEqual(host.executors, [("49", "gui"), ("49", "gui")])
        declaring = self.Host({"34": self.c3af3c4(False), "49": self.later(True)})
        next(m for m in declaring.modules if m["id"] == "49")["declaredExecutor"] = "render"
        self.load(declaring)
        self.assertEqual(declaring.executors, [("49", "render"), ("49", "render")])

    def test_the_newest_generation_that_decides_takes_the_accept(self) -> None:
        host = self.Host({"16": self.D889348, "34": self.c3af3c4(False), "49": self.later(True)})
        self.load(host)
        self.assertEqual(host.runs, [("49", "status"), ("49", "accept")])
        self.assertNotIn("acceptHeaders", host.loads[0])

    def test_with_the_newest_released_the_check_below_takes_it(self) -> None:
        # 49 released: its word no longer selects its function, and 34's
        # check decides loads again, although 49 wrote the record entry.
        host = self.Host({"16": self.D889348, "34": self.c3af3c4(True), "49": self.later(False)})
        self.load(host)
        self.assertEqual(host.runs, [("49", "status"), ("34", "status"), ("34", "accept")])

    def test_without_a_deciding_generation_nothing_is_loaded(self) -> None:
        host = self.Host({"16": self.D889348, "34": self.c3af3c4(False), "49": self.later(False)})
        with self.assertRaises(ProtocolError) as refused:
            self.load(host)
        self.assertEqual(host.loads, [])
        self.assertEqual([run for run in host.runs if run[1] == "accept"], [])
        for module in ("16", "34", "49"):
            self.assertIn(f'"id": "{module}"', str(refused.exception))


class AdmissionReport(unittest.TestCase):
    """How agentctl reports a new generation's admission: from module.list,
    the one source, and as not reported when module.list does not say."""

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

    def test_a_host_with_the_check_reports_it_in_module_list(self):
        from agentctl import admission_of
        host = self.Host([{"id": "7", "kind": "snippet", "path": "/m.so", "admittedBy": "interface",
                           "interfaceHeadersCompared": 650, "acceptedHeaders": []}])
        self.assertEqual(admission_of(host, "7"), {"by": "interface", "compared": 650, "accepted": [], "from": "module.list"})
        self.assertEqual(host.commands, ["module.list"])

    def test_an_entry_without_the_fields_is_answered_as_not_reported(self):
        from agentctl import ADMISSION_NOT_REPORTED, admission_of
        import module_interface
        bridge = module_interface.BRIDGE_NAME
        modules = [{"id": "16", "kind": "snippet", "name": bridge, "stamped": False},
                   {"id": "34", "kind": "snippet", "name": bridge, "stamped": False},
                   {"id": "49", "kind": "snippet", "name": bridge, "stamped": False},
                   {"id": "50", "kind": "snippet", "path": "/s.so", "stamped": True},
                   {"id": "51", "kind": "snippet", "path": "/d.so", "stamped": False}]
        host = self.Host(modules)
        for module in ("50", "51"):
            answer = admission_of(host, module)
            self.assertEqual(answer, {"by": None, "from": "module.list", "note": ADMISSION_NOT_REPORTED})
            self.assertNotIn("stamp", json.dumps(answer["by"]))
        # Only module.list was asked: no bridge's status, no stash.
        self.assertEqual(set(host.commands), {"module.list"})
        self.assertIsNone(admission_of(host, "99"))


if __name__ == "__main__":
    unittest.main()
