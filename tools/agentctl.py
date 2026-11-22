#!/usr/bin/env python3
"""CLI client for the Qt runtime-agent JSON-lines Unix socket."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import select
import shutil
import socket
import stat
import subprocess
import sys
import time
from collections import deque
from pathlib import Path
from typing import Any, Callable, Deque, Mapping

# Run as a script, this file is also the module agentctl, so a module that
# imports agentctl gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("agentctl", sys.modules[__name__])

EXECUTORS = ("gui", "object", "render")

JsonObject = dict[str, Any]
EventHandler = Callable[[JsonObject], None]


class ProtocolError(RuntimeError):
    """The agent returned an error response or malformed protocol data.

    The agent's error code is kept as an attribute, not just folded into the
    message, because callers have to act differently on some of them: a module
    declaring no release is an answer to work with, while a release that ran and
    failed is a reason to stop.
    """

    def __init__(self, message: str, code: str | None = None) -> None:
        super().__init__(message)
        self.code = code


class AgentClient:
    def __init__(self, socket_path: str, timeout: float = 10.0) -> None:
        self.socket_path = socket_path
        self.timeout = timeout
        self._socket: socket.socket | None = None
        self._buffer = bytearray()
        # How far the buffer has been searched for a newline, so a long message
        # arriving in many chunks is searched once and not again per chunk.
        self._searched = 0
        self._messages: Deque[JsonObject] = deque()
        # Events seen while waiting for a command response, kept for a later
        # wait_for_operation: an operation.finished can arrive during an
        # unrelated request. Every one is kept. A dropped completion would show
        # up as a wait that times out, which is a hang, and the client could not
        # say which event it lost. What limits the buffer is the client's
        # lifetime; a client that lives long and wants fewer events asks the host
        # for fewer with event.subscribe.
        self._deferred_events: Deque[JsonObject] = deque()
        self._next_id = 1
        # Requests whose exchange ended without their answer: one that timed
        # out, or was interrupted, or failed on an answer to no request. The
        # host still answers each, later, and that answer belongs to no request
        # the client waits for; it is dropped when it arrives, instead of
        # answering the request then waiting and every one after it.
        self._abandoned: set[int] = set()
        # The late answers dropped so far, for a caller that wants to see them.
        self.late_answers: list[JsonObject] = []

    def __enter__(self) -> "AgentClient":
        self.connect()
        return self

    def __exit__(self, exc_type: object, exc: object, traceback: object) -> None:
        self.close()

    def connect(self) -> None:
        if self._socket is not None:
            return
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        # Every failure below closes the socket, which is why this is one block
        # rather than a close beside each raise. Two of these paths had none:
        # connect() reports a socket that is not there yet as FileNotFoundError
        # and not BlockingIOError, and passing the deadline raises out of
        # _remaining. A caller that retries until the application comes up takes
        # the first one every time around, and leaks a descriptor each time.
        try:
            sock.setblocking(False)
            try:
                sock.connect(self.socket_path)
            except BlockingIOError:
                pass
            deadline = time.monotonic() + self.timeout
            while True:
                _, writable, exceptional = select.select(
                    [], [sock], [sock], self._remaining(deadline))
                if exceptional:
                    raise ConnectionError(f"could not connect to {self.socket_path}")
                if writable:
                    error = sock.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
                    if error:
                        raise OSError(error, os.strerror(error), self.socket_path)
                    break
        except BaseException:
            sock.close()
            raise
        self._socket = sock

    def close(self) -> None:
        if self._socket is not None:
            self._socket.close()
            self._socket = None

    def exchange(
        self,
        command: str,
        params: Mapping[str, Any] | None = None,
        *,
        timeout: float | None = None,
        on_event: EventHandler | None = None,
    ) -> JsonObject:
        """The whole reply, a refusal included.

        For callers whose subject is the refusal: which code came back and what
        the message said. request() below is the same exchange for callers that
        want the result and would rather a refusal raised.
        """
        request_id = self._next_id
        self._next_id += 1
        try:
            self.send({"id": request_id, "command": command, "params": dict(params or {})})
            deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
            while True:
                message = self.receive(deadline=deadline)
                if "event" in message:
                    if on_event is not None:
                        on_event(message)
                    self._deferred_events.append(message)
                    continue
                if message.get("id") == request_id:
                    return message
                if self.dropped_late(message):
                    continue
                # An answer to no request this client sent or still waits for
                # is the host's fault, and fails this request alone.
                raise ProtocolError(
                    f"unexpected response id {message.get('id')!r}; expected {request_id!r}",
                    "unexpected_response",
                )
        except BaseException:
            self._abandoned.add(request_id)
            raise

    def dropped_late(self, message: Mapping[str, Any]) -> bool:
        """Whether `message` is the late answer of a request this client gave
        up on, which it then drops."""
        answered = message.get("id")
        if not isinstance(answered, int) or answered not in self._abandoned:
            return False
        self._abandoned.discard(answered)
        self.late_answers.append(dict(message))
        return True

    def request(
        self,
        command: str,
        params: Mapping[str, Any] | None = None,
        *,
        timeout: float | None = None,
        on_event: EventHandler | None = None,
    ) -> Any:
        message = self.exchange(command, params, timeout=timeout, on_event=on_event)
        if not message.get("ok", False):
            error = message.get("error") or {}
            code = error.get("code", "agent_error")
            text = error.get("message", "agent command failed")
            raise ProtocolError(f"{code}: {text}", code)
        return message.get("result")

    def subscribe(
        self,
        prefixes: list[str] | None = None,
        *,
        all_events: bool = False,
        on_event: EventHandler | None = None,
    ) -> Any:
        return self.request(
            "event.subscribe",
            {"all": all_events, "prefixes": prefixes or []},
            on_event=on_event,
        )

    def wait_for_operation(
        self,
        operation_id: str | int,
        *,
        timeout: float | None = None,
        on_event: EventHandler | None = None,
    ) -> JsonObject:
        wanted = str(operation_id)
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)

        # Anything already seen while awaiting an earlier response. These are not
        # passed to on_event: a caller that had a handler in that request has
        # seen them once already, and one that did not has no handler to miss.
        for index, message in enumerate(self._deferred_events):
            if message.get("event") != "operation.finished":
                continue
            data = message.get("data") or {}
            if str(data.get("operationId")) == wanted:
                del self._deferred_events[index]
                return message

        while True:
            message = self.receive(deadline=deadline)
            if "event" not in message:
                # A late answer of a request given up on; no request waits.
                self.dropped_late(message)
                continue
            if on_event is not None:
                on_event(message)
            if message.get("event") != "operation.finished":
                continue
            data = message.get("data") or {}
            if str(data.get("operationId")) == wanted:
                return message
            # Another operation's completion, read off the socket while waiting
            # for this one. Retained for the same reason request() retains: a
            # later wait for it would otherwise sit until its timeout for
            # something that has already happened.
            self._deferred_events.append(message)

    def send(self, message: Mapping[str, Any]) -> None:
        if self._socket is None:
            self.connect()
        assert self._socket is not None
        payload = json.dumps(message, separators=(",", ":"), ensure_ascii=False).encode("utf-8") + b"\n"
        view = memoryview(payload)
        deadline = time.monotonic() + self.timeout
        while view:
            _, writable, _ = select.select([], [self._socket], [], self._remaining(deadline))
            if not writable:
                raise TimeoutError("timed out writing to runtime agent")
            sent = self._socket.send(view)
            if sent == 0:
                raise ConnectionError("runtime agent closed the socket while writing")
            view = view[sent:]

    def receive(self, *, deadline: float | None = None) -> JsonObject:
        if self._messages:
            return self._messages.popleft()
        if self._socket is None:
            self.connect()
        assert self._socket is not None
        if deadline is None:
            deadline = time.monotonic() + self.timeout

        while True:
            self._extract_messages()
            if self._messages:
                return self._messages.popleft()
            readable, _, _ = select.select([self._socket], [], [], self._remaining(deadline))
            if not readable:
                raise TimeoutError("timed out waiting for runtime-agent data")
            chunk = self._socket.recv(64 * 1024)
            if not chunk:
                raise ConnectionError("runtime agent closed the socket")
            # A message is a line of JSON, of any length; a peer that never ends
            # its line is bounded by the deadline above.
            self._buffer.extend(chunk)

    def _extract_messages(self) -> None:
        while True:
            newline = self._buffer.find(b"\n", self._searched)
            if newline < 0:
                self._searched = len(self._buffer)
                return
            raw = bytes(self._buffer[:newline]).strip()
            del self._buffer[: newline + 1]
            self._searched = 0
            if not raw:
                continue
            try:
                value = json.loads(raw)
            except json.JSONDecodeError as exc:
                raise ProtocolError(f"invalid JSON from agent: {exc}: {raw[:200]!r}") from exc
            if not isinstance(value, dict):
                raise ProtocolError(f"agent message is not an object: {value!r}")
            self._messages.append(value)

    @staticmethod
    def _remaining(deadline: float) -> float:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("runtime-agent operation timed out")
        return remaining


def default_socket_path() -> str:
    """The socket a host listens on when its application names none, as
    RuntimeAgent::defaultSocketName (src/agent/runtime_agent.cpp) gives it:
    QT_RUNTIME_AGENT_SOCKET when set, else qtra-agent-<uid>.sock in the
    temporary folder, which Qt reads from TMPDIR."""
    configured = os.environ.get("QT_RUNTIME_AGENT_SOCKET")
    if configured:
        return configured
    return str(Path(os.environ.get("TMPDIR") or "/tmp") / f"qtra-agent-{os.getuid()}.sock")


def parse_json(text: str | None, path: str | None = None) -> Any:
    if text is not None and path is not None:
        raise ValueError("use either inline JSON or a JSON file, not both")
    if path is not None:
        text = Path(path).read_text(encoding="utf-8")
    if text is None:
        return {}
    try:
        return json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValueError(f"invalid JSON: {exc}") from exc


def print_json(value: Any, compact: bool = False, stream: Any | None = None) -> None:
    if stream is None:
        stream = sys.stdout
    if compact:
        print(json.dumps(value, separators=(",", ":"), ensure_ascii=False), file=stream)
    else:
        print(json.dumps(value, indent=2, sort_keys=True, ensure_ascii=False), file=stream)


def fresh_object_path(source: Path) -> Path:
    """A path for `source`'s bytes that no dlopen() in the process has seen.

    dlopen() keys loaded objects by pathname, so asking for one that is already
    loaded returns the resident handle and the old code with it, whatever the
    file on disk now contains. Copying under a name nothing has requested is
    what makes a rebuilt object actually take effect.
    """
    digest = hashlib.sha256(source.read_bytes() + str(time.time_ns()).encode("ascii"))
    directory = source.parent / "runtime-snippets"
    directory.mkdir(parents=True, exist_ok=True)
    return directory / f"{source.stem}-{digest.hexdigest()[:12]}{source.suffix}"


SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".c++")


def default_build_dir() -> Path:
    """The tree the `release` preset writes in the checkout this tool belongs
    to (compile_snippet.preset_tree): the host's tree for the commands that
    start or patch the host this checkout built."""
    from compile_snippet import preset_tree

    return preset_tree(Path(__file__).resolve().parents[1])


def source_tree(args: argparse.Namespace, source: Path) -> Path:
    """The build tree a source is built with: the one named, or the one the
    `release` preset writes in the checkout the source belongs to
    (compile_snippet.tree_for). A source
    outside any checkout takes its context's tree, which is named in this
    checkout's tree when no tree is given."""
    from compile_snippet import tree_for

    if getattr(args, "compile_db", None):
        return Path(args.compile_db).expanduser().resolve().parent
    if getattr(args, "build_dir", None):
        return Path(args.build_dir).expanduser().resolve()
    return tree_for(source.expanduser().resolve(), getattr(args, "context", None), default_build_dir())


def compile_source(args: argparse.Namespace, source: Path, output: Path | None = None) -> JsonObject:
    """agentctl compile: the build oracle (compile_snippet.compile_module) with
    the compile database and link records of the source's build tree."""
    from compile_snippet import compile_module

    build = source_tree(args, source)
    database = Path(args.compile_db).expanduser() if args.compile_db else build / "compile_commands.json"
    host_binary = getattr(args, "host_binary", None)
    return compile_module(source, database, context=args.context, output=output, optimization=args.optimization,
                          extra=args.extra, host_binary=Path(host_binary).expanduser() if host_binary else None,
                          interface=not getattr(args, "no_record", False), host=getattr(args, "host", None),
                          respect_access_control=getattr(args, "respect_access_control", False),
                          dry_run=getattr(args, "dry_run", False), configure=not getattr(args, "no_configure", False))


def deliver_command(client: AgentClient, args: argparse.Namespace) -> tuple[int, JsonObject]:
    """agentctl patch --deliver (tools/deliver_units.py)."""
    import deliver_units
    import inline_patch

    client.subscribe(["operation."])
    build = Path(args.build_dir or default_build_dir()).expanduser().resolve()
    workdir = (Path(args.workdir).expanduser().resolve() if args.workdir
               else build / "runtime-snippets" / f"deliver-{os.getpid()}-{int(time.time())}")
    adapters = dict(item.split("=", 1) for item in args.adapter)
    try:
        delivery = deliver_units.plan_delivery(
            client, units=args.deliver, build_dir=build, workdir=workdir, functions=args.function,
            adapters=adapters, adapter_sources=[Path(s).expanduser().resolve() for s in args.adapter_source],
            precondition=args.precondition, at_bind=args.at_bind, dry_run=args.dry_run and not args.build_only)
    except inline_patch.PatchRefused as refused:
        result = {"refused": refused.reasons}
        if history := getattr(refused, "earlier_deliveries", []):
            result["earlierDeliveries"] = history
        if supersession := getattr(refused, "supersession", None):
            result["supersession"] = supersession
        return 1, result
    if args.dry_run or args.build_only or delivery.module is None:
        return 0, delivery.to_json()
    # The same readings and checks as a reload's (tools/host_state.py): the
    # delivery's module is loaded, its bindings are added to entries, and
    # everything else stays.
    import host_state
    watch = host_state.Watch(client, expect=args.expect_change, timeout=args.timeout)
    watch.prepare([])
    watch.before()
    try:
        module_id, bound = deliver_units.load_and_bind(client, delivery)
    except (ProtocolError, TimeoutError, ValueError) as exc:
        print(f"agentctl: {exc}", file=sys.stderr)
        return 2, {"error": str(exc), "checks": checks_after_error(watch, exc)}
    name = next((m.get("name") for m in loaded_snippet_modules(client) if str(m.get("id")) == module_id), None)
    checks = watch.after([{"new": module_id, "old": None, "name": name, "replaced": False, "mode": "deliver",
                           "installed": bool(bound.get("bound")), "handedOver": None, "note": None}])
    code = 0 if bound.get("bound") and checks["passed"] else 1
    return code, {"moduleId": module_id, "bound": bound, "delivery": delivery.to_json(), "checks": checks}


def inline_patch_command(client: AgentClient, args: argparse.Namespace) -> tuple[int, JsonObject]:
    """agentctl patch --inline and --inline-survey (tools/inline_patch.py,
    tools/inline_set.py)."""
    import inline_patch
    import inline_set

    client.subscribe(["operation."])
    if args.inline_survey:
        image, graph, manifest, _hello = inline_set.host_evidence(client)
        return 0, inline_set.survey(image, graph, manifest, client)
    if not args.path:
        raise ValueError("name the function to change, by its symbol")
    if args.dry_run:
        image, graph, _manifest, _hello = inline_set.host_evidence(client)
        found = inline_set.compute_set(image, graph, args.path)
        found.refusals.extend(inline_set.entry_refusals(client, found.members))
        return (0 if found.ok else 1), found.to_json()
    if args.printf is not None:
        change = inline_patch.Change("printf", args.printf, tuple(args.arg))
    elif args.timer:
        change = inline_patch.Change("timer")
    elif args.counter:
        change = inline_patch.Change("counter")
    else:
        raise ValueError("name the change: --printf FORMAT, --counter or --timer")
    build = Path(args.build_dir or default_build_dir()).expanduser().resolve()
    workdir = (Path(args.workdir).expanduser().resolve() if args.workdir
               else build / "runtime-snippets" / f"inline-{os.getpid()}-{int(time.time())}")
    try:
        plan = inline_patch.build_patch(client, target=args.path, change=change, workdir=workdir,
                                        build_dir=build)
    except inline_patch.PatchRefused as refused:
        return 1, {"refused": refused.reasons}
    module_id, bound = inline_patch.bind(client, plan)
    return (0 if bound.get("bound") else 1), {"moduleId": module_id, "bound": bound,
                                              "plan": plan.to_json()}


def module_from(args: argparse.Namespace, path: str) -> tuple[Path, bool]:
    """The shared object `path` names, and whether it was compiled here. A
    source is compiled first: one a module target builds goes to that target's
    output; any other needs --context and goes to a fresh path beside the
    build's copies."""
    candidate = Path(path).expanduser()
    if candidate.suffix not in SOURCE_SUFFIXES:
        return candidate.resolve(), False
    output = None
    if args.context:
        copies = source_tree(args, candidate) / "runtime-snippets"
        copies.mkdir(parents=True, exist_ok=True)
        token = hashlib.sha256(f"{candidate.resolve()}{time.time_ns()}".encode()).hexdigest()[:12]
        output = copies / f"{candidate.stem}-{token}.so"
    built = compile_source(args, candidate, output)
    print(f"agentctl: compiled {candidate} to {built['output']}", file=sys.stderr)
    return Path(built["output"]), True


def load_module(client: "AgentClient", path: Path, accept: list[str] | None = None, *,
                on_event: EventHandler | None = None) -> JsonObject:
    """snippet.load of `path`, accepting the difference of the headers in
    `accept` (tools/module_interface.py), which the host's own module check
    reads from the request."""
    params: JsonObject = {"path": str(path)}
    if accept:
        params["acceptHeaders"] = list(accept)
    return client.request("snippet.load", params, on_event=on_event)


def loaded_snippet_modules(client: "AgentClient") -> list[JsonObject]:
    modules = client.request("module.list")
    if not isinstance(modules, list):
        return []
    return [m for m in modules if isinstance(m, dict) and m.get("kind") == "snippet"]


def admission_of(client: "AgentClient", module_id: str) -> JsonObject | None:
    """How the host let a loaded module in, as module.list reports it, the one
    source: by its interface record ("interface", or "accepted" with the headers
    accepted by hand) or "unchecked" when loaded without a comparison; with the
    number of headers compared. None when no such module is loaded."""
    module = next((m for m in loaded_snippet_modules(client) if str(m.get("id")) == str(module_id)), None)
    if module is None:
        return None
    return {"by": module.get("admittedBy"), "compared": module.get("interfaceHeadersCompared"),
            "accepted": module.get("acceptedHeaders", []), "from": "module.list"}


def run_snippet(
    client: "AgentClient",
    module_id: str,
    executor: str | None,
    request: Any,
    target: JsonObject | None,
    timeout: float,
    on_event: EventHandler | None = None,
) -> JsonObject:
    """snippet.run, waited for. An executor of None leaves the key out, and the
    host decides where the request runs: the executor its answer names
    ("started"). The keys are sent in the order moduleId, executor, request,
    target."""
    params: JsonObject = {"moduleId": module_id}
    if executor is not None:
        params["executor"] = executor
    params["request"] = request
    if target:
        params["target"] = target
    started = client.request("snippet.run", params, on_event=on_event)
    finished = client.wait_for_operation(
        started["operationId"], timeout=timeout, on_event=on_event
    )
    return {"started": started, "finished": finished}


def release_snippet(
    client: "AgentClient",
    module_id: str,
    executor: str | None,
    target: JsonObject | None,
    timeout: float,
    on_event: EventHandler | None = None,
) -> tuple[str, JsonObject]:
    """Ask a module to undo what it installed, through its declared entry point.

    Returns the outcome as one of "released", "declared-none" or "failed", so a
    caller can act on the difference. Sending a payload and reading "completed"
    off it cannot make that distinction: a module that ignores the payload
    reports success having done nothing.

    Executor and target are left out unless the caller insists on them, because
    the agent knows how the module was last run successfully and that is where
    its release belongs.
    """
    params: JsonObject = {"moduleId": module_id}
    if executor:
        params["executor"] = executor
    if target:
        params["target"] = target
    # Only a release that ran and went wrong is a failure. A module that
    # declares none, or that has never run and so cannot have installed
    # anything, is answering the question, and treating either as a failure
    # would stop a handover that had nothing to do in the first place.
    not_a_failure = {
        "no_release_declared": "declared-none",
        # The agent answers this only when the module has never been run at
        # all, so it cannot have installed anything and there is nothing for a
        # handover to undo. A run that installed and then failed resolves to
        # the executor that attempt used.
        "no_recorded_executor": "never-ran",
    }
    try:
        started = client.request("snippet.release", params, on_event=on_event)
    except ProtocolError as exc:
        return not_a_failure.get(exc.code or "", "failed"), {"reason": str(exc)}

    finished = client.wait_for_operation(
        started["operationId"], timeout=timeout, on_event=on_event
    )
    data = finished.get("data") or {}
    detail: JsonObject = {"started": started, "finished": finished}
    if data.get("outcome") != "completed":
        return "failed", detail
    return "released", detail


def hand_over(
    client: "AgentClient",
    outgoing: JsonObject,
    executor: str | None,
    target: JsonObject | None,
    handover_request: str | None,
    timeout: float,
    on_event: EventHandler | None = None,
) -> JsonObject:
    """Get the outgoing generation to let go before the new one installs.

    The declared release is tried first because it is the only route that can
    report whether anything happened. A module declaring none falls back to a
    request payload if the caller supplied one, which is an application's own
    convention, not a property of the mechanism, and is reported under a
    different outcome so the two are never confused.
    """
    outcome, detail = release_snippet(
        client, outgoing["id"], executor, target, timeout, on_event
    )

    if outcome != "declared-none" or handover_request is None:
        return {"moduleId": outgoing["id"], "route": "release", "outcome": outcome, **detail}

    ran = run_snippet(
        client,
        outgoing["id"],
        executor or recorded_executor(outgoing),
        parse_json(handover_request),
        target,
        timeout,
        on_event,
    )
    data = (ran.get("finished") or {}).get("data") or {}
    return {
        "moduleId": outgoing["id"],
        "route": "handover-request",
        "outcome": "payload-sent" if data.get("outcome") == "completed" else "failed",
        "note": "this module declares no release; the payload's effect is unverifiable",
        **ran,
    }


def recorded_executor(module: JsonObject | None) -> str | None:
    """The executor the agent recorded for a module: its last successful run,
    or else its last attempted one, as snippet.release resolves it."""
    if module is None:
        return None
    if module.get("hadSuccessfulRun") and module.get("lastExecutor"):
        return module["lastExecutor"]
    if module.get("hadAttemptedRun") and module.get("lastAttemptedExecutor"):
        return module["lastAttemptedExecutor"]
    return None


def stash_entry(client: "AgentClient", key: str) -> JsonObject | None:
    try:
        return client.request("stash.get", {"key": key})
    except ProtocolError as exc:
        if exc.code == "stash_key_not_found":
            return None
        raise


def handed_over(client: "AgentClient", name: str) -> JsonObject | None:
    """What a new generation of the module whose descriptor is `name` reads
    as its predecessor's state: the stash entry "<name>/handover" that
    include/agent/module_handover.h writes and reads. Returns its key, the id
    of the module that wrote it, its size and its record (the JSON object, or
    the text when it is not JSON), or None when there is no entry."""
    key = f"{name}/handover"
    entry = stash_entry(client, key)
    if entry is None:
        return None
    raw = base64.b64decode(entry.get("base64") or "")
    handed: JsonObject = {"key": key, "writer": str(entry.get("moduleId", "")), "size": len(raw)}
    try:
        handed["record"] = json.loads(raw)
    except ValueError:
        handed["text"] = raw.decode("utf-8", "replace")
    return handed


def current_generation(client: "AgentClient", name: str,
                       modules: list[JsonObject] | None = None) -> tuple[JsonObject | None, str]:
    """The installed generation of the snippet whose descriptor is `name`, and
    how it was found.

    A module records its installed generation in the host's stash under
    "<name>/installed" (include/agent/module_handover.h), and the host stamps the
    entry with the writer's module id, so the writer is the current generation
    and every other generation of that name is superseded. A module that does
    not follow that convention, as most sample snippets do not, writes no
    entry; then the newest generation of that name whose run completed stands
    in for it, and the second value says so. A generation that never ran
    installed nothing, as the host says when asked to release one, so a copy
    loaded and left unrun, such as one a reload loaded before it stopped, never
    stands in; nor does one whose run failed, so that `up` replaces it again
    instead of reusing it as if it were installed.
    """
    modules = loaded_snippet_modules(client) if modules is None else modules
    entry = stash_entry(client, f"{name}/installed")
    if entry is not None:
        writer = next((m for m in modules if str(m.get("id")) == str(entry.get("moduleId"))), None)
        if writer is not None and writer.get("name") == name:
            return writer, "installed entry"
    candidates = [m for m in modules if m.get("name") == name and str(m.get("id", "")).isdigit()]
    if not candidates:
        return None, "none loaded"
    ran = [m for m in candidates if m.get("hadSuccessfulRun")]
    if not ran:
        return None, "none of that name has completed a run"
    return (max(ran, key=lambda m: int(m["id"])),
            "newest of that name whose run completed: no generation has written an installed entry")


def run_generation(client: "AgentClient", module_id: str, outgoing: JsonObject | None, explicit: str | None,
                   target: JsonObject | None, request: Any, timeout: float,
                   on_event: EventHandler | None = None) -> JsonObject:
    """Runs a newly loaded generation under the executor it needs.

    That is the executor the caller names, else the one its descriptor
    declares, which the host reports in module.list as declaredExecutor (and
    then refuses any other), else the one the agent recorded for the
    generation it replaces. When none of the three names one, the request names
    no executor and the host decides; the result then reports the executor the
    host started it under ("host"). The result's "executor" says which source
    gave it.
    """
    declared = next((m.get("declaredExecutor") for m in loaded_snippet_modules(client)
                     if str(m.get("id")) == str(module_id)), None)
    recorded = recorded_executor(outgoing)
    if explicit:
        executor: JsonObject = {"executor": explicit, "source": "request"}
    elif declared in EXECUTORS:
        executor = {"executor": declared, "source": "descriptor"}
    elif recorded == "object" and target is None:
        raise ValueError("the module declares no executor, the generation it replaces ran under the object "
                         "executor, and module.list does not report the object it ran on; pass --target-name or "
                         "--target-id")
    elif recorded is not None:
        executor = {"executor": recorded, "source": "recorded",
                    "note": "the module declares no executor, so it runs under the executor recorded for the "
                            "generation it replaces"}
    else:
        executor = {"executor": None, "source": "host",
                    "note": "the module declares no executor and the generation it replaces has no recorded run, "
                            "so the request named no executor and the host decided; executor is the one the host "
                            "started it under"}
    if executor["executor"] == "object" and target is None:
        raise ValueError("this module runs under the object executor; pass --target-name or --target-id")
    ran = run_snippet(client, module_id, executor["executor"], request,
                      target if executor["executor"] == "object" else None, timeout, on_event)
    if executor["source"] == "host":
        executor["executor"] = (ran.get("started") or {}).get("executor")
    return {"executor": executor, **ran}


def reload_modules(client: "AgentClient", sources: list[Path], *, replace: list[str | None] | None = None,
                   executor: str | None = None, target: JsonObject | None = None, request: Any = None,
                   fallback_requests: list[Any] | None = None, defaults: list[Any] | None = None,
                   handover_request: str | None = None,
                   force: bool = False, release_first: bool = False, timeout: float = 10.0, accept: list[str] | None = None,
                   allow_split: bool = False, shared: JsonObject | None = None, rebuild: Rebuild | None = None,
                   watch: Any = None,
                   on_event: EventHandler | None = None) -> tuple[int, list[JsonObject], JsonObject]:
    """Replaces the installed generation of each module with a fresh copy of
    its rebuilt object, and returns an exit code and one result per module.

    Every new object is loaded first, then every outgoing generation is
    handed over, in reverse order of `sources`, and the new generations then
    run in order, so a change that spans modules is never half installed
    beside the old generations. The order is part of what a caller can rely
    on: a module that others depend on goes first in `sources`, so its
    outgoing generation is released after theirs, while they still hold what
    it gives them, and its new generation runs before theirs. Each
    module takes its state from what its predecessor handed over through the
    stash. `fallback_requests` holds the request a new generation gets when its
    predecessor handed nothing over, as a generation with no predecessor does.
    `defaults` holds, per module, configuration it gets either way: when the
    predecessor handed its configuration over, each default field the handover
    and the request lack is added to the request, so a field a manifest gained
    since that generation came up reaches the new one, while what the handover
    holds stays as it was.
    Each result's `handedOver` is that entry as read just before the new
    generation ran (handed_over), or None when there was none.

    `replace` names the generation each source replaces, or None for one that
    replaces the installed generation of its descriptor's name. Once the new
    objects are loaded, and so the generations they replace are known, and
    before any generation is handed over, shared_closure adds every module that
    stays in the host and shares an object with them at another identity,
    rebuilt, unless the caller passes the closure it planned (`shared`); after a
    refusal there no generation is handed over or run. The third value is that
    closure.

    `watch` (host_state.Watch) reads the host just before the first object is
    loaded, the first write of a reload and of a bring-up that replaces
    modules; its owner reads it again after its last write and compares.
    """
    sources = [Path(source).resolve() for source in sources]
    for source in sources:
        if not source.is_file():
            raise ValueError(f"not a regular file: {source}")
    if replace and len(replace) != len(sources):
        raise ValueError("give --replace once for every module, or not at all")
    replace = list(replace) if replace else [None] * len(sources)
    fallback_requests = fallback_requests or [None] * len(sources)
    defaults = defaults or [None] * len(sources)
    client.subscribe(["operation."], on_event=on_event)
    entries: list[JsonObject] = [
        {"source": source, "result": {"source": str(source)}, "replaceId": wanted, "fallback": fallback,
         "defaults": default, "request": request}
        for source, wanted, fallback, default in zip(sources, replace, fallback_requests, defaults)]

    def load(entry: JsonObject) -> None:
        fresh = fresh_object_path(entry["source"])
        shutil.copy2(entry["source"], fresh)
        entry["loaded"] = load_module(client, fresh, accept, on_event=on_event)
        entry["result"].update(copiedTo=str(fresh), loaded=entry["loaded"])

    def outgoing_by_id(batch: list[JsonObject]) -> None:
        modules = loaded_snippet_modules(client)
        for entry in batch:
            if entry["replaceId"] is None:
                continue
            entry["outgoing"] = next((m for m in modules if str(m.get("id")) == str(entry["replaceId"])), None)
            if entry["outgoing"] is None:
                raise ValueError(f"no loaded snippet module with id {entry['replaceId']}")

    def load_all(batch: list[JsonObject]) -> str | None:
        # Every new object is loaded before any outgoing generation is handed
        # over, so an object the host refuses, built for another host or missing
        # a symbol, leaves every outgoing generation installed. Without explicit
        # ids the new objects' descriptor names also identify the generations
        # they replace. A new generation that is loaded and never run installed
        # nothing, and current_generation passes over it.
        for entry in batch:
            try:
                load(entry)
            except ProtocolError as exc:
                return f"{entry['source'].name} did not load ({exc})"
            if entry["replaceId"] is None:
                others = [m for m in loaded_snippet_modules(client)
                          if str(m.get("id")) != str(entry["loaded"]["moduleId"])]
                entry["outgoing"], entry["result"]["outgoingFrom"] = current_generation(
                    client, entry["loaded"].get("name", ""), others)
        return None

    def stop(batch: list[JsonObject], note: str, mode: str | None = None) -> tuple[int, list[JsonObject], JsonObject]:
        for each in batch:
            each["result"]["installed"] = False
            candidate = each.get("loaded", {}).get("moduleId")
            each["result"]["note"] = (f"candidate {candidate} remains loaded but was not installed; {note}"
                                     if candidate is not None else note)
            if mode:
                each["result"]["mode"] = mode
        return 1, [each["result"] for each in batch], shared or {}

    outgoing_by_id(entries)
    if watch is not None:
        watch.before()
    failed = load_all(entries)
    if failed:
        return stop(entries, f"{failed}, so no generation was handed over or run")
    # The generations the new ones replace are known now, so the modules that
    # stay are too: every one of them that shares an object with the new ones
    # at another identity is rebuilt and joins the reload.
    if shared is None:
        shared = shared_closure(client, sources, [str(e["outgoing"]["id"]) if e.get("outgoing") else None
                                                  for e in entries],
                                allow_split=allow_split, rebuild=rebuild)
    if shared.get("refused"):
        return stop(entries, f"the new files were loaded and none was run, and no generation was handed over: "
                             f"{shared['refused']}")
    # A module added for a shared object comes up from what its predecessor
    # hands over; the caller's request was written for the caller's own modules.
    added = [{"source": Path(extra["source"]).resolve(),
              "result": {"source": str(Path(extra["source"]).resolve()), "sharedObject": extra["reasons"],
                         "checkout": extra["checkout"]},
              "replaceId": extra["replace"], "fallback": None, "defaults": None, "request": None}
             for extra in shared.get("added", []) if extra.get("source")]
    outgoing_by_id(added)
    failed = load_all(added)
    if failed:
        return stop(entries + added, f"{failed}, so no generation was handed over or run")
    for entry in entries + added:
        entry["orderId"] = entry["outgoing"]["id"] if entry.get("outgoing") else None
    entries = ordered_with(entries, added)
    for entry in entries:
        entry["result"]["supersedes"] = entry["outgoing"]["id"] if entry.get("outgoing") else None
        entry["result"]["admission"] = admission_of(client, str(entry["loaded"]["moduleId"]))

    # Admission and the shared-object planner have fixed the exact IDs. A
    # drawing generation can keep its predecessor's runtime and change the
    # callbacks together; it must not discard explicit installation requests.
    # Older hosts load the descriptor prefix but do not report its suffix.
    # The file's interface record still identifies an opt-in module. Do not
    # silently tear it down because this host lacks the publication command.
    if not release_first:
        for e in entries:
            if e.get("outgoing") and "retainedRuntime" not in e["loaded"]:
                import module_interface
                if "retainedRuntime" in (module_interface.read(e["source"]) or {}):
                    return stop(entries, "the host did not report the module's replacement capability; "
                                         "deliver snippet.replace or pass --release-first", "coordinated-refused")
    adopting = any(e["loaded"].get("retainedRuntime") is not None or
                   (e.get("outgoing") or {}).get("retainedRuntime") is not None for e in entries)
    if adopting and any(e.get("outgoing") for e in entries) and not release_first:
        def refused(reason: str):
            return stop(entries, f"{reason}; the running set was kept. Use --release-first for a full reinstall",
                        "coordinated-refused")

        if executor is not None or target is not None or handover_request is not None or request not in (None, {}):
            return refused("coordinated replacement retains the current configuration and target")
        pairs = []
        for e in entries:
            old, new = e.get("outgoing") or {}, e["loaded"]
            if not old.get("retainedRuntime") or old["retainedRuntime"] != new.get("retainedRuntime"):
                return refused(f"{new.get('name')}: the pair does not retain the same compiled runtime")
            handed = handed_over(client, old["name"])
            record = (handed or {}).get("record") or {}
            if any(k not in record for k in (e.get("defaults") or {})) or (not handed and e.get("fallback")):
                return refused(f"{old['name']}: the requested configuration includes new defaults")
            e["result"]["handedOver"] = handed
            pairs.append({"outgoing": str(old["id"]), "incoming": str(new["moduleId"])})
        answer = client.request("snippet.replace", {"pairs": pairs, "apply": True}, on_event=on_event)
        if not answer.get("applied"):
            return refused(answer.get("reason", "the host refused publication"))
        unconfirmed = set(answer.get("unconfirmed", ()))
        for e in entries:
            confirmed = str(e["loaded"]["moduleId"]) not in unconfirmed
            e["result"].update(installed=confirmed, mode="coordinated", handover={"outcome": "retained"})
            if not confirmed:
                e["result"]["note"] = "selection ran but its installed mark was not confirmed; inspect the active set"
        return int(bool(unconfirmed)), [e["result"] for e in entries], shared

    for e in entries:
        e["result"]["mode"] = "release-first" if e.get("outgoing") else "install"
    for entry in reversed(entries):
        if entry["outgoing"] is None:
            continue
        entry["result"]["handover"] = hand_over(client, entry["outgoing"], executor, target,
                                                handover_request, timeout, on_event)
        if entry["result"]["handover"]["outcome"] == "failed" and not force:
            # A module is never unloaded. What is still avoidable is running
            # a new generation on top of state the old one still holds.
            for each in entries:
                each["result"]["installed"] = False
                each["result"]["note"] = (f"module {entry['outgoing']['id']} did not release, so no new "
                                          "generation was run; pass --force to run them anyway")
            return 1, [each["result"] for each in entries], shared

    code = 0
    for entry in entries:
        fallback = entry["fallback"]
        run_request = entry["request"] if entry["request"] is not None else {}
        name = entry["loaded"].get("name", "")
        # Read once, just before the new generation runs: the report shows
        # what it came up from, and the fallback applies when it is absent.
        entry["result"]["handedOver"] = handed = handed_over(client, name)
        if fallback is not None and handed is None:
            run_request = {**fallback, **(run_request or {})}
            entry["result"]["request"] = "the predecessor handed nothing over, so the fallback request applies"
        elif handed is not None and entry["defaults"]:
            record = handed.get("record") if isinstance(handed.get("record"), dict) else {}
            lacking = {key: value for key, value in entry["defaults"].items()
                       if key not in record and key not in (run_request or {})}
            if lacking:
                run_request = {**lacking, **(run_request or {})}
                entry["result"]["defaultsAdded"] = sorted(lacking)
        try:
            ran = run_generation(client, str(entry["loaded"]["moduleId"]), entry["outgoing"], executor, target,
                                 run_request, timeout, on_event)
        except ValueError as exc:
            entry["result"].update(installed=False, note=str(exc))
            code = 1
            continue
        entry["result"].update(ran)
        outcome = ((ran.get("finished") or {}).get("data") or {}).get("outcome")
        entry["result"]["installed"] = outcome == "completed"
        if not entry["result"]["installed"]:
            # The handover entry stays in the stash, so running the previous
            # generation again takes its state back.
            entry["result"]["note"] = ("the new generation was loaded but its run did not complete, so it may "
                                       "have installed nothing; the handed-over state is still in the stash")
            code = 1
    return code, [entry["result"] for entry in entries], shared


def code_comparison(plan: JsonObject) -> JsonObject:
    """What up's report says about the comparison of an installed generation's
    file with the build output: a module kept although its file differs says
    in what (sameCodeDespite), and one replaced for its code says what made the
    code differ (codeDiffers)."""
    compared = plan.get("compared")
    if not compared or compared.get("identical"):
        return {}
    if plan["action"] == "reuse":
        return {"sameCodeDespite": compared["differs"]}
    found: JsonObject = {"codeDiffers": compared["deciding"]}
    if compared.get("note"):
        found["comparison"] = compared["note"]
    return found


def generations_of(source: Path, modules: list[JsonObject]) -> list[JsonObject]:
    """The generations loaded from `source` itself or from a fresh copy of it
    (fresh_object_path)."""
    copies = source.parent / "runtime-snippets"
    found = []
    for module in modules:
        path = Path(module.get("path") or "")
        if path == source or (path.parent == copies and path.suffix == source.suffix
                              and path.stem.rsplit("-", 1)[0] == source.stem):
            found.append(module)
    return found


# Objects that several modules share (include/agent/shared_object.h). Every
# module joins such an object at the identity of the code it compiled it from,
# so a change to the class changes the identity of every module that joins it,
# and the modules that stay in the host would keep the object of the old code.
# A reload therefore takes every joiner of a changed object along, and every
# installed module whose interface record lists the object, which joins it
# when it acquires it later, as a module switched off does when it is switched
# on: shared_closure plans the set before anything is loaded, rebuilding each
# such module that stays from its interface record's sources in the checkout
# the reload's own files were built from, and reload_modules and bring_up both
# run it.

def shared_index(client: "AgentClient") -> list[JsonObject]:
    """The host's index of shared objects and their joins
    (module_interface.index_joins), read with object.tree on the index alone.
    Empty when the host holds no index: no module in it has joined a shared
    object."""
    import module_interface
    names = module_interface.index_names()
    try:
        tree = client.request("object.tree", {"objectName": names["sharedIndexName"], "maxDepth": 2})
    except ProtocolError as exc:
        if exc.code == "object_not_found":
            return []
        raise
    return module_interface.index_joins(tree or {}, names)


def record_of(module: JsonObject) -> JsonObject | None:
    """The interface record of a loaded module, read from the file it was
    loaded from (a fresh copy keeps its bytes), or None when the file is gone
    or holds no record."""
    import module_interface
    try:
        return module_interface.read(Path(module.get("path") or ""))
    except (OSError, ValueError, RuntimeError):
        return None


def rebuild_joiner(client: "AgentClient", module: JsonObject, record: JsonObject, checkout: Path,
                   build_dir: Path) -> Path:
    """Builds a module that stays in the host again, from its record's
    translation unit, a unit of the source tree as `checkout` has it, against
    the host's interface (compile --host on the client's socket), and returns
    the file. A module target's unit goes to that target's output. A module the
    build oracle built with a context goes to a fresh path beside the build's
    copies, with that context and the oracle options its record lists."""
    from compile_snippet import compile_module

    def where(name: str) -> Path:
        return checkout / name.partition(":")[2] if name.startswith("source:") else Path(name)

    units = [name for name in record.get("sources", []) if not name.startswith(("build:", "include:"))]
    if not units:
        raise ValueError(f"the interface record of module {module.get('id')} ({module.get('name')}) lists no "
                         "translation unit outside the build tree, so agentctl has no unit to rebuild it from")
    source = where(units[0])
    options = record.get("oracleOptions") or {}
    context = record.get("context")
    output = None
    if context:
        copies = build_dir / "runtime-snippets"
        copies.mkdir(parents=True, exist_ok=True)
        output = copies / f"{source.stem}-{hashlib.sha256(f'{source}{time.time_ns()}'.encode()).hexdigest()[:12]}.so"
        context = str(where(context))
    built = compile_module(source, build_dir / "compile_commands.json", context=context, output=output,
                           optimization=options.get("optimization"), extra=options.get("extra") or (),
                           respect_access_control=bool(options.get("respectAccessControl")),
                           host=client.socket_path)
    return Path(built["output"])


Rebuild = Callable[["AgentClient", JsonObject, JsonObject, Path, Path], Path]


def shown_shared(shared: JsonObject) -> bool:
    """Whether a shared_closure answer goes into the report of a reload or a
    bring-up: when it found shared objects, a fault, a module without a record
    or one whose record could not be read, or refused."""
    return any(shared.get(part) for part in ("objects", "faults", "unrecorded", "unread", "refused"))


def shared_closure(client: "AgentClient", files: list[Path], replaced: list[str | None], *,
                   allow_split: bool = False, plan_only: bool = False,
                   rebuild: Rebuild | None = None) -> JsonObject:
    """The modules that must change together with `files` because they share
    an object with them, rebuilt and ready to load, or a refusal.

    `replaced` holds, per file, the id of the generation it replaces, or None
    for a module with no installed generation. The objects
    the files join, at the identities their records list, are the target. An
    installed module that stays in the host joins in the same step when the
    host's index shows it joined to a target object at another identity, or
    when its interface record's shares list a target object at another
    identity: such a module has not acquired the object yet, as one switched
    off, and joins it at that identity when it does. Each is rebuilt
    (`rebuild`, by default
    rebuild_joiner) in the checkout the files' build tree was configured for,
    and the objects it joins in turn join the target, until the set is closed.

    The answer holds "objects" (the target identities), "added" (per rebuilt
    module: the generation it replaces, the file, the checkout and the reasons),
    "faults" (joins held by a generation that is not the installed one of its
    name, or by a file that is not a loaded module: such a join is reported,
    not rebuilt), "unrecorded" (joins whose module was built without the
    record step), "unread" (installed modules that stay and whose file holds no
    interface record that could be read, so only the joins they have made
    count) and "splits" (module_interface.shared_splits over the set and the
    modules that stay, by their joins and their records' shares). It holds "refused" with the reason, and the caller
    hands over and runs nothing, when the files disagree on an object's
    identity, come from build trees whose headers differ, when a joiner has no
    record or does not rebuild, or when a split remains and `allow_split` is
    false. With `plan_only` nothing is built, and "added" lists the modules that
    would be rebuilt in the first round."""
    import compile_snippet
    import module_interface
    rebuild = rebuild or rebuild_joiner
    records = [module_interface.read(Path(f)) if Path(f).is_file() else None for f in files]
    report: JsonObject = {"objects": {}, "added": [], "faults": [], "unrecorded": [], "unread": [], "splits": []}
    shares = [(str(f), (r or {}).get("shares") or []) for f, r in zip(files, records)]
    if not any(each for _label, each in shares):
        return report
    splits = module_interface.shared_splits(shares)
    if splits and not allow_split:
        report["splits"] = splits
        report["refused"] = ("the files of this reload were built from different code of a shared object they "
                             "join: " + "; ".join(f"{s['object']} at {', '.join(s['identities'])}" for s in splits))
        return report
    built = [(f, r) for f, r in zip(files, records) if r and r.get("buildDir")]
    if not built:
        report["refused"] = "the files that share objects do not record the build tree they were built in"
        return report
    for other_file, other in built[1:]:
        if other["buildDir"] != built[0][1]["buildDir"]:
            differ = module_interface.header_differences(built[0][1], other)
            if differ:
                report["refused"] = (f"{built[0][0]} and {other_file} come from build trees whose headers differ "
                                     f"({', '.join(differ[:8])}), so a rebuild of the modules that stay would "
                                     "match only one of them")
                return report
    build_dir = Path(built[0][1]["buildDir"])
    checkout = compile_snippet.configured_for(build_dir) or compile_snippet.checkout_of(build_dir)
    if checkout is None:
        report["refused"] = (f"{build_dir} has no CMake cache and is not in a git checkout, so agentctl does not "
                             "know which source tree to rebuild the joiners in")
        return report
    report["checkout"] = str(checkout)
    report["buildDir"] = str(build_dir)

    target: dict[str, JsonObject] = {}
    for label, each in shares:
        for share in each:
            target.setdefault(share["object"], {**share, "from": label})
    modules = loaded_snippet_modules(client)
    current: dict[str, JsonObject] = {}
    for name in sorted({str(m.get("name")) for m in modules if m.get("name")}):
        generation, _found = current_generation(client, name, modules)
        if generation is not None:
            current[str(generation["id"])] = generation
    current_records = {module_id: record_of(module) for module_id, module in current.items()}
    leaving = {str(r) for r in replaced if r is not None}
    staying = {module_id: module for module_id, module in current.items() if module_id not in leaving}
    by_path = {str(Path(m.get("path") or "")): m for m in modules}
    for module in current.values():
        if module.get("runtimePath"):
            by_path[str(Path(module["runtimePath"]))] = module
    joins: dict[str, list[JsonObject]] = {}
    for entry in shared_index(client):
        if entry["unrecorded"]:
            report["unrecorded"].append({"object": entry["object"], "joiners": entry["joiners"],
                                         "problem": "built without the step that writes the interface record"})
        for path in entry["joiners"]:
            module = by_path.get(path)
            if module is None:
                report["faults"].append({"object": entry["object"], "identity": entry["identity"], "path": path,
                                         "problem": "the join's file is not a loaded module's"})
            elif str(module["id"]) not in current:
                report["faults"].append({"object": entry["object"], "identity": entry["identity"], "path": path,
                                         "module": str(module["id"]), "name": module.get("name"),
                                         "problem": "this generation is not the installed one of its name and "
                                                    "still holds its join: its keeper outlived its release"})
            else:
                joins.setdefault(str(module["id"]), []).append(entry)

    # What each module that stays joins, or will join: its joins in the index,
    # and the shares its interface record lists, at which it joins once it
    # acquires the object, as a module switched off does when it is switched on.
    held: dict[str, list[JsonObject]] = {}
    for module_id in staying:
        entries = [{"object": e["object"], "identity": e["identity"], "joined": True} for e in joins.get(module_id, [])]
        record = current_records.get(module_id)
        if record is None:
            report["unread"].append({"module": module_id, "name": staying[module_id].get("name"),
                                     "path": staying[module_id].get("path"),
                                     "problem": "its file holds no interface record that could be read, so only "
                                                "the joins it has made count"})
        for share in (record or {}).get("shares") or []:
            if not any(e["object"] == share["object"] and e["identity"] == share["identity"] for e in entries):
                entries.append({"object": share["object"], "identity": share["identity"], "joined": False})
        held[module_id] = entries

    rebuilt: set[str] = set()
    while True:
        needed = []
        for module_id, module in staying.items():
            if module_id in rebuilt:
                continue
            reasons = [(f"joins {e['object']} at {e['identity']}" if e["joined"] else
                        f"has not joined {e['object']} yet, and its interface record lists it at {e['identity']}")
                       + f", and the reload brings it at {target[e['object']]['identity']}"
                       for e in held[module_id]
                       if e["object"] in target and e["identity"] != target[e["object"]]["identity"]]
            record = current_records.get(module_id)
            if reasons:
                needed.append((module_id, module, record, reasons))
        if not needed:
            break
        for module_id, module, record, reasons in needed:
            rebuilt.add(module_id)
            added: JsonObject = {"replace": module_id, "name": module.get("name"), "reasons": reasons,
                                 "checkout": str(checkout)}
            report["added"].append(added)
            if plan_only:
                added["action"] = "would rebuild"
                continue
            if record is None:
                report["refused"] = (f"module {module_id} ({module.get('name')}) must change with this reload, and "
                                     f"its file {module.get('path')} holds no interface record to rebuild it from")
                return report
            try:
                output = rebuild(client, module, record, checkout, build_dir)
            except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
                report["refused"] = f"module {module_id} ({module.get('name')}) did not rebuild: {exc}"
                return report
            added.update(action="rebuilt", source=str(output))
            rebuilt_shares = (module_interface.read(output) or {}).get("shares") or []
            shares.append((str(output), rebuilt_shares))
            for share in rebuilt_shares:
                target.setdefault(share["object"], {**share, "from": str(output)})
    report["objects"] = {name: share["identity"] for name, share in sorted(target.items())}
    staying_shares = [(f"module {module_id}", [{"object": e["object"], "identity": e["identity"]}
                                                for e in held[module_id] if e["object"] in target])
                      for module_id in staying if module_id not in rebuilt]
    report["splits"] = module_interface.shared_splits(shares + staying_shares)
    if report["splits"] and not allow_split:
        report["refused"] = ("after the joiners were rebuilt, an object is still joined at two identities: "
                             + "; ".join(f"{s['object']}: " + ", ".join(f"{i} by {', '.join(by)}"
                                                                       for i, by in s["identities"].items())
                                         for s in report["splits"])
                             + "; pass --allow-layout-split to load them anyway")
    return report


def ordered_with(entries: list[JsonObject], added: list[JsonObject]) -> list[JsonObject]:
    """`entries` with the modules a shared object added, each placed before the
    first entry whose outgoing generation was loaded after the one it replaces
    ("orderId"), so the set comes up in the order the host first brought those
    modules up, and the caller's own entries keep their order."""
    def loaded_at(entry: JsonObject) -> int | None:
        value = str(entry.get("orderId") or "")
        return int(value) if value.isdigit() else None

    result = list(entries)
    for extra in sorted(added, key=lambda each: loaded_at(each) or 0):
        mine = loaded_at(extra)
        position = next((i for i, entry in enumerate(result)
                         if mine is not None and loaded_at(entry) is not None and loaded_at(entry) > mine),
                        len(result))
        result.insert(position, extra)
    return result


_UNSET = object()


def substitute(value: Any, variables: Mapping[str, Any]) -> Any:
    """A manifest value with every {"$var": NAME} replaced by that variable's
    value, or by its "default" when the variable is not set. A field whose
    variable is not set and has no default is left out of its object."""
    if isinstance(value, dict):
        if "$var" in value:
            name = value["$var"]
            return variables[name] if name in variables else value.get("default", _UNSET)
        result = {}
        for key, item in value.items():
            item = substitute(item, variables)
            if item is not _UNSET:
                result[key] = item
        return result
    if isinstance(value, list):
        return [item for item in (substitute(item, variables) for item in value) if item is not _UNSET]
    return value


def bring_up(client: "AgentClient", manifest: JsonObject, build: Path, variables: Mapping[str, Any], *,
             reload: bool = True, force: bool = False, release_first: bool = False, timeout: float = 30.0, plan_only: bool = False,
             allow_split: bool = False, rebuild: Rebuild | None = None, watch: Any = None,
             on_event: EventHandler | None = None) -> tuple[int, JsonObject]:
    """Brings a manifest's modules up in the host.

    A module with no installed generation is loaded from a fresh copy and run
    with the manifest's defaults and request, the request's fields over the
    defaults'. A module whose installed generation runs other code than the
    build output (module_interface.same_code) is replaced through
    reload_modules, all such modules in one call, and comes up with what its
    predecessor handed over, plus each default field the handover lacks. The
    rest are left as they are, also when their files differ only in where they
    came from (the record's provenance, the build ID, debug information),
    which the report says under sameCodeDespite; a replaced module's entry says
    what made its code differ under codeDiffers. The file a generation was
    loaded from is the record of what it holds: a fresh copy keeps those bytes,
    while the build output's own path holds whatever was built last, so a
    generation loaded from it counts as changed.

    The modules it loads or replaces bring the shared objects they join at
    their identities, and shared_closure adds every module that stays and joins
    one of them at another identity: a module of the manifest is replaced with
    its rebuilt output, any other is added to the reload. The plan reports them,
    and a refusal there loads nothing.

    With `watch` (host_state.Watch), the host is read before the first write
    and after the last, and the report's "checks" compares the two; a failed
    check makes the exit code 1. The plan lists the checks instead.
    """
    import module_interface
    modules = loaded_snippet_modules(client)
    report: JsonObject = {"modules": []}
    plans = []
    host_record, host_found = module_interface.host_record(client=client)
    for spec in manifest.get("modules", []):
        source = (build / spec["path"]).resolve()
        if not source.is_file():
            raise ValueError(f"build the module first: {source}")
        # A module's defaults are configuration it gets at every bring-up; its
        # request is what a generation with no predecessor starts from.
        defaults = substitute(spec.get("defaults", {}), variables)
        request = {**defaults, **substitute(spec.get("request", {}), variables)}
        generations = generations_of(source, modules)
        current, found = (None, "none loaded")
        if generations:
            name = max(generations, key=lambda m: int(m["id"])).get("name", "")
            current, found = current_generation(client, name, modules)
        # An installed generation is kept when the build output runs the same
        # code (module_interface.same_code): a relink after a commit, or a
        # unit compiled again after an edit that changed no code, differs
        # only in the record's provenance, the build ID and debug information.
        compared = None
        if current is None:
            action = "load"
        elif not reload:
            action = "reuse"
        elif Path(current.get("path") or "").resolve() == source:
            action = "replace"
        else:
            try:
                compared = module_interface.same_code(Path(current["path"]), source)
                action = "reuse" if compared["same"] else "replace"
            except (OSError, ValueError) as error:
                compared = {"same": False, "identical": False, "differs": [], "deciding": [],
                            "note": f"the installed generation's file could not be compared: {error}"}
                action = "replace"
        plan = {"spec": spec, "source": source, "request": request, "defaults": defaults, "current": current,
                "found": found, "action": action, "compared": compared}
        if action != "reuse":
            plan["predicted"] = module_interface.admits(module_interface.read(source), host_record)
        plans.append(plan)

    changing = [plan for plan in plans if plan["action"] != "reuse"]
    shared = shared_closure(client, [plan["source"] for plan in changing],
                            [str(plan["current"]["id"]) if plan["action"] == "replace" else None for plan in changing],
                            allow_split=allow_split, plan_only=plan_only or not reload, rebuild=rebuild)
    if shown_shared(shared):
        report["sharedObjects"] = shared
    if not reload and shared.get("added") and not shared.get("refused"):
        kept = ", ".join(f"{extra['replace']} ({extra['name']})" for extra in shared["added"])
        if allow_split:
            shared = {**shared, "added": [], "kept": kept}
        else:
            shared["refused"] = (f"--no-reload keeps modules {kept}, which join a shared object at another identity "
                                 "than the modules being loaded; pass --allow-layout-split to load them anyway")
    if shared.get("refused"):
        report["note"] = f"nothing was loaded: {shared['refused']}"
        return 1, report
    others = []
    for extra in shared.get("added", []):
        plan = next((p for p in plans if p["action"] == "reuse" and p["current"] is not None
                     and str(p["current"]["id"]) == str(extra["replace"])), None)
        if plan is None:
            others.append(extra)
            continue
        plan.update(action="replace", sharedObject=extra["reasons"])
        if extra.get("source"):
            plan["source"] = Path(extra["source"])
            plan["predicted"] = module_interface.admits(module_interface.read(plan["source"]), host_record)
    shared = {**shared, "added": others}

    # Every module the host would refuse is reported before anything is
    # loaded, so a refusal leaves every installed generation as it was. A
    # verdict the records do not settle is left to the host's own check.
    refused = [plan for plan in plans if (plan.get("predicted") or {}).get("admitted") is False]
    # What the files this would load declare a change keeps of them, before
    # anything is written (host_state.Watch.prepare).
    if watch is not None:
        watch.prepare([{"name": (plan["current"] or {}).get("name"), "file": plan["source"]}
                       for plan in plans if plan["action"] != "reuse"]
                      + [{"name": extra.get("name"), "file": extra["source"]}
                         for extra in shared.get("added", []) if extra.get("source")])
    if plan_only:
        # What this call would do, from the same decisions, without acting.
        report["plan"] = True
        report["hostRecord"] = host_found
        for plan in plans:
            entry = {"path": plan["spec"]["path"],
                     "action": {"load": "would load", "replace": "would replace", "reuse": "would reuse"}[plan["action"]]}
            if plan["current"] is not None:
                entry["current"] = str(plan["current"]["id"])
                entry["currentFrom"] = plan["found"]
            entry.update(code_comparison(plan))
            if plan.get("predicted"):
                entry["predictedAdmission"] = plan["predicted"]
            if plan.get("sharedObject"):
                entry["sharedObject"] = plan["sharedObject"]
            if plan["action"] == "load":
                entry["request"] = plan["request"]
            report["modules"].append(entry)
        if refused:
            report["note"] = f"the host would refuse {', '.join(p['spec']['path'] for p in refused)}"
        if watch is not None:
            report["checks"] = watch.plan()
        return (1 if refused else 0), report
    if refused:
        report["hostRecord"] = host_found
        for plan in plans:
            entry = {"path": plan["spec"]["path"], "action": "none"}
            if plan.get("predicted"):
                entry["predictedAdmission"] = plan["predicted"]
            if plan["current"] is not None:
                entry["current"] = str(plan["current"]["id"])
            report["modules"].append(entry)
        report["note"] = (f"the host would refuse {', '.join(p['spec']['path'] for p in refused)}, so nothing was "
                          "loaded; build them against the host's interface (agentctl.py compile <source> --host <pid>) "
                          "or from the headers it was built from")
        return 1, report

    code = 0
    hold_new_loads = False
    changed: list[JsonObject] = []
    replacing = [plan for plan in plans if plan["action"] == "replace"]
    if replacing or shared["added"]:
        code, results, _shared = reload_modules(client, [plan["source"] for plan in replacing],
                                                replace=[str(plan["current"]["id"]) for plan in replacing],
                                                fallback_requests=[plan["request"] for plan in replacing],
                                                defaults=[plan["defaults"] for plan in replacing],
                                                force=force, release_first=release_first, timeout=timeout, shared=shared,
                                                watch=watch, on_event=on_event)
        changed += results
        hold_new_loads = bool(code and any(r.get("mode") in ("coordinated", "coordinated-refused") for r in results))
        for plan in replacing:
            plan["result"] = next(r for r in results if r["source"] == str(Path(plan["source"]).resolve()))
        report["addedForSharedObjects"] = [r for r in results if r.get("sharedObject")]
    for plan in plans:
        if plan["action"] != "load":
            continue
        if hold_new_loads:
            plan["result"] = {"installed": False, "note": "not loaded because coordinated replacement did not complete"}
            continue
        fresh = fresh_object_path(plan["source"])
        shutil.copy2(plan["source"], fresh)
        if watch is not None:
            watch.before()
        loaded = client.request("snippet.load", {"path": str(fresh)}, on_event=on_event)
        # A host that up started restores the persisted stash first, so a
        # module loaded after a crash may come up from a handover too.
        handed = handed_over(client, loaded.get("name", ""))
        try:
            ran = run_generation(client, str(loaded["moduleId"]), None, None, None, plan["request"], timeout, on_event)
        except ValueError as exc:
            ran = {"note": str(exc)}
        outcome = ((ran.get("finished") or {}).get("data") or {}).get("outcome")
        plan["result"] = {"loaded": loaded, "copiedTo": str(fresh), **ran, "installed": outcome == "completed",
                          "admission": admission_of(client, str(loaded["moduleId"])), "handedOver": handed}
        changed.append(plan["result"])
        if outcome != "completed":
            code = 1
    for plan in plans:
        entry: JsonObject = {"path": plan["spec"]["path"],
                             "action": {"load": "loaded", "replace": "replaced", "reuse": "reused"}[plan["action"]]}
        if plan.get("predicted"):
            entry["predictedAdmission"] = {key: plan["predicted"][key]
                                           for key in ("admitted", "by", "compared", "reason")}
        if plan.get("sharedObject"):
            entry["sharedObject"] = plan["sharedObject"]
        if plan["current"] is not None:
            entry["current"] = str(plan["current"]["id"])
            entry["currentFrom"] = plan["found"]
        entry.update(code_comparison(plan))
        result = plan.get("result") or {}
        if plan["action"] == "load" and hold_new_loads:
            entry.update(action="not loaded", installed=False, note=result["note"])
        elif plan["action"] != "reuse":
            entry["id"] = str((result.get("loaded") or {}).get("moduleId", ""))
            entry["installed"] = result.get("installed", False)
            for key in ("mode", "executor", "handover", "handedOver", "defaultsAdded", "request", "note", "admission"):
                if key in result:
                    entry[key] = result[key]
            data = (result.get("finished") or {}).get("data") or {}
            if "result" in data:
                entry["result"] = data["result"]
            elif data.get("error"):
                entry["error"] = data["error"]
        else:
            entry["id"] = entry["current"]
        report["modules"].append(entry)
    if watch is not None and watch.taken:
        import host_state
        report["checks"] = watch.after(host_state.changes_from(changed))
        if not report["checks"]["passed"]:
            code = code or 1
    return code, report


def persist_stash(client: "AgentClient", path: Path, *, restore: bool) -> JsonObject:
    """Names the host's stash file (stash.persist). A host up has just started
    takes the persisted entries the file holds back first, so its modules come
    up with their handovers after a crash; a host that was running keeps its
    own entries and writes them there. The answer names the entries that were
    restored and those that could not be read."""
    return client.request("stash.persist", {"path": str(path), "restore": restore})


def attach_host(socket_path: Path, timeout: float = 20.0) -> "AgentClient | None":
    """A client of the host listening on `socket_path`, or None when nothing listens there."""
    if socket_path.exists():
        info = socket_path.stat()
        if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid():
            raise ValueError(f"not a socket owned by this user: {socket_path}")
    client = AgentClient(str(socket_path), timeout)
    try:
        client.connect()
    except (FileNotFoundError, ConnectionRefusedError):
        client.close()
        return None
    return client


def verify_host(client: "AgentClient", name: str | None = None) -> JsonObject:
    """The host's hello, after checking that it runs as this user and, when
    `name` is given, that it is that application."""
    hello = client.request("hello", {})
    if hello.get("uid") != os.getuid() or (name is not None and hello.get("name") != name):
        raise ValueError(f"the socket does not identify this user's {name or 'agent'} host")
    return hello


def host_process(binary: Path, socket_path: Path) -> int | None:
    """A same-user process running `binary` with this --agent-socket, if any."""
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if entry.stat().st_uid != os.getuid():
                continue
            args = (entry / "cmdline").read_bytes().split(b"\0")
            if not args or os.fsdecode(args[0]) != str(binary):
                continue
            index = args.index(b"--agent-socket")
            if os.fsdecode(args[index + 1]) == str(socket_path):
                return int(entry.name)
        except (OSError, ValueError, IndexError):
            continue
    return None


def checks_after_error(watch: Any, error: BaseException) -> JsonObject:
    """The checks of a change that stopped with an error after it had read
    the host (host_state.Watch): what the host holds now, compared with that
    reading, without the change's report of what it loaded."""
    try:
        return watch.after([], unreported=f"the change stopped with an error and did not report what it loaded: "
                                          f"{error}")
    except (ConnectionError, OSError, ProtocolError, TimeoutError) as reading:
        return {"passed": False, "note": f"the host could not be read after the error: {reading}"}


def stopped_with_checks(watch: Any, error: BaseException, compact: bool) -> bool:
    """Prints the error of a change that stopped after reading the host,
    with its checks (checks_after_error), and says whether it did. A change
    that stopped before reading the host wrote nothing, and its error goes out
    as any other."""
    if not watch.taken:
        return False
    print_json({"error": str(error), "checks": checks_after_error(watch, error)}, compact)
    print(f"agentctl: {error}", file=sys.stderr)
    return True


def host_up(args: argparse.Namespace) -> int:
    """agentctl up: attach to the host on the socket, or start one, and bring
    the manifest's modules up in it. Run again after a crash, it starts a new
    host and brings the same modules up with the manifest's requests.

    The host runs as a live host (cpu_weight.live_host_command,
    cpu_weight.place_live_host): in a scope of its own with a high CPU weight,
    on the cores kept for live hosts, each thread with a short slice. A host it
    starts starts there, and a host it attaches to is moved there. A caller
    that runs as background work, such as a test, leaves its host as it is.
    The report's "cpu" says where the host runs."""
    import cpu_weight
    import file_lock
    import host_state

    manifest_path = Path(args.manifest).expanduser().resolve()
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    build = Path(args.build_dir or default_build_dir()).expanduser().resolve()
    socket_path = Path(args.socket).expanduser().absolute()
    if not manifest.get("host"):
        raise ValueError("the manifest names no host binary")
    binary = build / manifest["host"]
    variables: dict[str, Any] = {"socket": str(socket_path), "buildDir": str(build)}
    for item in args.var:
        name, separator, text = item.partition("=")
        if not separator:
            raise ValueError(f"--var takes NAME=VALUE: {item}")
        try:
            variables[name] = json.loads(text)
        except ValueError:
            variables[name] = text
    socket_path.parent.mkdir(parents=True, exist_ok=True)
    process = None
    # Starting a host and bringing its modules up belong to one invocation
    # when two arrive together.
    with file_lock.exclusive(Path(f"{socket_path}.launch.lock")):
        client = attach_host(socket_path)
        if client is None and args.plan:
            watch = host_state.Watch(None, expect=args.expect_change, allow_split=args.allow_layout_split)
            watch.prepare([{"name": None, "file": build / spec["path"]} for spec in manifest.get("modules", [])])
            print_json({"plan": True, "socket": str(socket_path), "started": False,
                        "note": "no host listens on the socket; up would start one and load every module with its request",
                        "checks": watch.plan()},
                       args.compact)
            return 0
        try:
            if client is None:
                existing = host_process(binary, socket_path)
                if existing is None:
                    if not binary.is_file():
                        raise ValueError(f"build the host first: {binary}")
                    log = open(args.log, "ab") if args.log else subprocess.DEVNULL
                    try:
                        process = subprocess.Popen(
                            cpu_weight.live_host_command([str(binary), "--agent-socket", str(socket_path)]),
                            cwd=str(build), stdout=log, stderr=log, start_new_session=True)
                    finally:
                        if args.log:
                            log.close()
                    if args.pid_file:
                        Path(args.pid_file).write_text(f"{process.pid}\n")
                deadline = time.monotonic() + args.wait
                while client is None:
                    if process is not None and process.poll() is not None:
                        raise ValueError(f"the host exited during startup{'; read ' + args.log if args.log else ''}")
                    if time.monotonic() >= deadline:
                        raise ValueError(f"the host is running but its socket is unavailable: {socket_path}")
                    time.sleep(.1)
                    client = attach_host(socket_path)
            hello = verify_host(client, manifest.get("name"))
            # A host this call started is in its scope on its cores already, and
            # its threads get their slice here; one it attached to is moved there
            # too, unless only a plan was asked for.
            cpu = (cpu_weight.placement(int(hello["pid"])) if args.plan
                   else cpu_weight.place_live_host(int(hello["pid"])))
            stash = None
            if args.stash_file and not args.plan:
                stash = persist_stash(client, Path(args.stash_file).expanduser().resolve(), restore=process is not None)
            watch = host_state.Watch(client, expect=args.expect_change, allow_split=args.allow_layout_split,
                                     timeout=args.timeout)
            try:
                code, report = bring_up(client, manifest, build, variables, reload=not args.no_reload,
                                        force=args.force, release_first=args.release_first, timeout=args.timeout,
                                        plan_only=args.plan, allow_split=args.allow_layout_split, watch=watch)
            except (ProtocolError, TimeoutError, ValueError) as exc:
                # A host this call started is ended after an error, as before;
                # one it attached to keeps running, and the checks say what it
                # holds now.
                if process is not None or not stopped_with_checks(watch, exc, args.compact):
                    raise
                return 2
            if stash is not None:
                report["stash"] = stash
        except BaseException:
            if process is not None and process.poll() is None:
                process.terminate()
            raise
        finally:
            if client is not None:
                client.close()
    print_json({"pid": hello["pid"], "socket": str(socket_path), "started": process is not None, "cpu": cpu,
                **report}, args.compact)
    return code


def finished_in_history(client: "AgentClient", operation_id: str | int, on_event: EventHandler | None = None,
                        page: int = 1024) -> JsonObject | None:
    """The operation.finished event of an operation that the host's event
    history retains, or None. The history answers oldest first, page by page
    after a sequence number, so every page is read: an operation that finished
    before the caller subscribed is found however many others came before."""
    after = 0
    while True:
        events = client.request("event.history",
                                {"prefixes": ["operation.finished"], "afterSequence": after, "limit": page},
                                on_event=on_event)
        for message in events:
            if isinstance(message, dict) and is_finished_operation(message, operation_id):
                return message
        if len(events) < page:
            return None
        after = int(events[-1].get("sequence", after))


def is_finished_operation(message: Mapping[str, Any], operation_id: str | int) -> bool:
    if message.get("event") != "operation.finished":
        return False
    data = message.get("data") or {}
    return isinstance(data, Mapping) and str(data.get("operationId")) == str(operation_id)


def connect_when_listening(socket_path: str, timeout: float, wait: float) -> AgentClient:
    """A connected client, waiting up to `wait` seconds for the agent to listen.

    Starting the application and running agentctl straight after it is the
    ordinary way to use the two, and the application takes a moment to bind
    its socket. Until it does, connecting fails because the socket is not
    there, or is refused when a socket file left by a process that was killed
    is still in place. Both are retried until the wait runs out; any other
    failure is reported at once, because waiting would not change it.

    The retrying is here and not in AgentClient, which connects once: a caller
    that launched the application itself also knows when it has died, and
    waits on that instead.
    """
    started = time.monotonic()
    deadline = started + max(wait, 0.0)
    announced = False
    while True:
        client = AgentClient(socket_path, timeout)
        try:
            client.connect()
            return client
        except (FileNotFoundError, ConnectionRefusedError) as exc:
            client.close()
            now = time.monotonic()
            if now >= deadline:
                waited = f" after waiting {wait:g} s" if wait > 0 else ""
                raise ConnectionError(
                    f"no agent is listening at {socket_path}{waited}; start the application, "
                    "or give the path it prints with --socket"
                ) from exc
            if not announced and now - started >= 1.0:
                print(f"agentctl: waiting for the agent to listen at {socket_path}", file=sys.stderr)
                announced = True
            time.sleep(min(0.1, deadline - now))


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", default=default_socket_path(), help="agent Unix socket path")
    parser.add_argument("--timeout", type=float, default=10.0, help="timeout in seconds")
    parser.add_argument(
        "--wait",
        type=float,
        default=10.0,
        help="seconds to wait for an application that is still starting to listen; 0 fails at once",
    )
    parser.add_argument("--compact", action="store_true", help="emit compact JSON")
    parser.add_argument(
        "--show-events", action="store_true", help="print events seen while awaiting responses"
    )
    subparsers = parser.add_subparsers(dest="subcommand", required=True)

    call = subparsers.add_parser("call", help="invoke one protocol command")
    call.add_argument("command")
    call.add_argument("--params", help="inline JSON object")
    call.add_argument("--params-file", help="path to JSON object")

    events = subparsers.add_parser("events", help="subscribe and stream events")
    events.add_argument("--prefix", action="append", default=[], help="event-name prefix")
    events.add_argument("--all", action="store_true", help="subscribe to all events")
    events.add_argument("--count", type=int, default=0, help="stop after N events (0 = unlimited)")
    events.add_argument("--seconds", type=float, default=0.0, help="stop after this duration")

    history = subparsers.add_parser("history", help="read retained events without subscribing")
    history.add_argument("--after", default="0", help="return sequences greater than this value")
    history.add_argument("--limit", type=int, default=256, help="maximum retained events")
    history.add_argument("--prefix", action="append", default=[], help="event-name prefix")

    wait = subparsers.add_parser("wait", help="wait for operation.finished")
    wait.add_argument("operation_id")

    def build_options(command: argparse.ArgumentParser) -> None:
        command.add_argument("--build-dir", default=None,
                             help="the build whose compile database and module link records a source is built "
                                  "with; defaults to the tree the release preset in CMakePresets.json writes in "
                                  "the checkout the source belongs to, which the oracle configures with that "
                                  "preset when it does not exist. A tree "
                                  "configured for another checkout is refused")
        command.add_argument("--compile-db", help="defaults to compile_commands.json in --build-dir")
        command.add_argument("--context", help="the compilation whose flags a source takes; defaults to the "
                                               "source's own, which a module target of the build compiles")
        command.add_argument("--optimization", choices=("O0", "Og", "O1", "O2", "O3", "Os", "Oz"), default=None,
                             help="defaults to the context's own level")
        command.add_argument("--extra", action="append", default=[], help="an extra compiler or linker token")

    compile_cmd = subparsers.add_parser(
        "compile", help="build a module from its source with the build's own flags (the build oracle)",
        description="Compiles SOURCE with the command the build tree of SOURCE's checkout recorded for its "
                    "context, links it with the libraries the build's link record names, writes its interface "
                    "record, and renames it onto the module target's output. A source no module target builds needs "
                    "--context and --output. A tree configured for another checkout is refused. It needs no host.")
    compile_cmd.add_argument("source")
    build_options(compile_cmd)
    compile_cmd.add_argument("--output", help="defaults to the output of the module target that builds SOURCE")
    compile_cmd.add_argument("--host-binary", help="a host executable that configuring the build tree again "
                                                   "must leave unchanged, besides the ones the link records name")
    compile_cmd.add_argument("--host",
                             help="build against the interface of this host, a running host's PID or socket or "
                                  "an executable: the project headers it was built from, fetched from git by the "
                                  "blob ids of its interface record, come first on the search path, and the "
                                  "module's record is checked against the host's")
    compile_cmd.add_argument("--no-configure", action="store_true",
                             help="refuse, naming the input, when a CMake input is newer than the compile database, "
                                  "instead of configuring the build again first (which builds nothing)")
    compile_cmd.add_argument("--no-record", action="store_true",
                             help="do not write the interface record; a host that checks records then loads the "
                                  "module only when asked to take it unchecked")
    compile_cmd.add_argument("--respect-access-control", action="store_true",
                             help="do not add GCC -fno-access-control")
    compile_cmd.add_argument("--dry-run", action="store_true", help="print the command without running it")

    patch = subparsers.add_parser(
        "patch", help="load a patch module, or build it from a source, and activate its replacement; "
                      "or, with --inline, put a printf, a counter or a timer into a host function "
                      "the compiler may have inlined",
        description="With --inline, PATH is a function of the host on --socket, by its symbol. The "
                    "change goes into its body, every function holding a copy of it is rebuilt from the "
                    "host's own translation units through the build oracle, and the set is bound as one "
                    "(tools/inline_patch.py). The answer names the module; agentctl run --id <module> "
                    "--request '{\"action\": \"unbind\"}' takes the change out, and "
                    "'{\"action\": \"status\"}' reads the counts.")
    patch.add_argument("path", nargs="?")
    build_options(patch)
    patch.add_argument("--inline", action="store_true",
                       help="PATH is a host function to change as the set of functions holding it")
    patch.add_argument("--printf", metavar="FORMAT",
                       help="with --inline: print FORMAT, a printf format, at the function's entry")
    patch.add_argument("--arg", action="append", default=[], metavar="EXPR",
                       help="with --printf: a C++ expression in the function's scope, such as a parameter")
    patch.add_argument("--counter", action="store_true", help="with --inline: count the calls")
    patch.add_argument("--timer", action="store_true", help="with --inline: time each call")
    patch.add_argument("--dry-run", action="store_true",
                       help="with --inline or --deliver: print the set, with the core's answer for each entry, "
                            "and build nothing (a delivery's dry run compiles in --workdir to decide its plan)")
    patch.add_argument("--workdir", help="with --inline or --deliver: where the rebuilt units and the module go")
    patch.add_argument("--deliver", action="append", default=[], metavar="UNIT",
                       help="bring this translation unit of the host (a path in the tree, such as "
                            "src/agent/trap_gateway.cpp) to the tree's version, with the others given, as "
                            "one set bound in the host (tools/deliver_units.py)")
    patch.add_argument("--function", action="append", default=[], metavar="SYMBOL",
                       help="with --deliver: deliver only these of the functions that differ, by symbol, or "
                            "@UNIT for every one of that unit; the others are listed as left at the host's "
                            "version")
    patch.add_argument("--adapter", action="append", default=[], metavar="BASE=FUNCTION",
                       help="with --deliver: bind the base's function BASE, which the tree no longer has, to "
                            "FUNCTION of an --adapter-source, of the base's signature")
    patch.add_argument("--adapter-source", action="append", default=[], metavar="FILE",
                       help="with --deliver: a source of the delivery's inputs: adapters, a precondition")
    patch.add_argument("--precondition", metavar="FUNCTION",
                       help="with --deliver: an extern \"C\" const char* FUNCTION() of an --adapter-source, "
                            "null when the host is in the state the delivery starts from")
    patch.add_argument("--at-bind", metavar="FUNCTION",
                       help="with --deliver: an extern \"C\" const char* FUNCTION(const RuntimeAgentHost*) of an "
                            "--adapter-source, run once after the set and its words are bound, which does again "
                            "for the tree's version what a function that ran only at start did; null when done")
    patch.add_argument("--build-only", action="store_true",
                       help="with --deliver: plan the delivery, build its module into --workdir and print the "
                            "plan with the module's path. The module is not loaded, so a procedure can load and "
                            "bind it as separate steps (snippet.load, then the module's bind request)")
    patch.add_argument("--inline-survey", action="store_true",
                       help="for every function the host's coverage manifest marks as inlined, whether its "
                            "set can be patched, and what blocks it")
    # One way to replace a function: rewrite its entry. The application holds
    # no pointer to swap.
    patch.add_argument(
        "--accept-incomplete",
        action="store_true",
        help="activate even where the build could not show the replacement reaches "
        "every call, taking a replacement some callers may not run",
    )

    snippet = subparsers.add_parser("snippet", help="load a snippet, or build it from a source, run it, and optionally await it")
    snippet.add_argument("path")
    build_options(snippet)
    snippet.add_argument("--executor", choices=EXECUTORS, default=None,
                         help="where the request runs; without it the request names none and the host "
                              "decides, as its answer (started) reports")
    target = snippet.add_mutually_exclusive_group()
    target.add_argument("--target-name")
    target.add_argument("--target-id")
    snippet.add_argument("--request", help="inline JSON request")
    snippet.add_argument("--request-file", help="path to JSON request")
    snippet.add_argument("--no-wait", action="store_true")

    run_cmd = subparsers.add_parser(
        "run", help="run a request on a loaded snippet, found by its descriptor name or its id",
        description="--name runs the snippet's installed generation, which the host reports through the "
                    "installed entry in its stash, under the executor the module declares.")
    which = run_cmd.add_mutually_exclusive_group(required=True)
    which.add_argument("--name", help="the snippet's descriptor name")
    which.add_argument("--id", help="a module id")
    run_cmd.add_argument("--executor", choices=EXECUTORS, default=None)
    run_target = run_cmd.add_mutually_exclusive_group()
    run_target.add_argument("--target-name")
    run_target.add_argument("--target-id")
    run_cmd.add_argument("--request", help="inline JSON request")
    run_cmd.add_argument("--request-file", help="path to JSON request")

    reload_cmd = subparsers.add_parser(
        "reload",
        help="replace a loaded snippet with a rebuilt object of the same name",
        description="Take the installed generation off, then load the rebuilt object "
                    "under a path dlopen() has not seen, so the new code takes effect "
                    "in the running process. It reads the host before its first write and after "
                    "its last, and its report's checks compare the two (tools/host_state.py); a "
                    "failed check makes the exit code 1.",
    )
    reload_cmd.add_argument("paths", nargs="+", metavar="path",
                            help="the rebuilt shared objects, or sources to build first; every outgoing generation "
                                 "is handed over first, in reverse order, then the new ones run in order. Callers "
                                 "rely on that order: list a module others depend on first, and its outgoing "
                                 "generation is released last and its new one runs first")
    build_options(reload_cmd)
    # No default, so that leaving it out can mean something. Left out, both the
    # handover and the new generation's run use the executor the agent
    # recorded for the outgoing module, which is where its install actually
    # ran (resolve_run_executor). Naming one here overrides both.
    reload_cmd.add_argument("--executor", choices=EXECUTORS, default=None)
    reload_target = reload_cmd.add_mutually_exclusive_group()
    reload_target.add_argument("--target-name")
    reload_target.add_argument("--target-id")
    reload_cmd.add_argument("--request", help="inline JSON request for the new generation")
    reload_cmd.add_argument("--request-file", help="path to JSON request")
    reload_cmd.add_argument(
        "--replace", action="append", default=[],
        help="module id to hand over from, once per path in order, instead of the current generation "
             "of each snippet's name"
    )
    # Only for modules that declare no release. What such a module has to be
    # told in order to let go is its own business; nothing in the ABI or the
    # protocol defines it, and the scene snippets here happen to use
    # {"restore": true}. A module that declares a release needs none of this.
    reload_cmd.add_argument(
        "--handover-request",
        help="fallback request for an outgoing generation that declares no release; "
             "its effect cannot be verified",
    )
    reload_cmd.add_argument(
        "--force",
        action="store_true",
        help="run the new generation even if the outgoing one failed to release",
    )
    for command in (snippet, reload_cmd):
        command.add_argument(
            "--accept-header", action="append", default=[], metavar="HEADER",
            help="accept a difference in this host header, as the host's refusal names it, where it is "
                 "judged harmless (snippet.load acceptHeaders); layout options are never accepted")
    up = subparsers.add_parser(
        "up",
        help="attach to the host on --socket, or start one, and bring a manifest's modules up in it",
        description="Loads each module of the manifest that has no installed generation, replaces "
                    "through reload each whose installed generation runs other code than its build "
                    "output, and leaves the rest, also a module whose file differs only in where it "
                    "came from (sameCodeDespite in the report). After a crash it starts a new host and "
                    "brings the same modules up again. It reads the host before its first write and after its "
                    "last, and its report's checks compare the two (tools/host_state.py), with what each "
                    "module declares a change keeps of it; a failed check makes the exit code 1. The host runs as a "
                    "live host, in a scope of its own with a high CPU weight on the cores kept for live hosts, "
                    "unless the caller runs as background work, as a test does (tools/cpu_weight.py); the "
                    "report's cpu says where.",
    )
    up.add_argument("manifest", help='JSON: {"host": <binary>, "name": <hello name>, "modules": [{"path", "request"}]}')
    up.add_argument("--build-dir", default=None,
                    help="where the host and the manifest's module paths are; defaults to the tree the "
                         "release preset writes in this checkout")
    up.add_argument("--var", action="append", default=[], metavar="NAME=VALUE",
                    help='a value for {"$var": NAME} in the manifest\'s requests, JSON or else a string')
    up.add_argument("--no-reload", action="store_true",
                    help="reuse every installed generation, whatever the build output holds")
    up.add_argument("--force", action="store_true",
                    help="run new generations even if an outgoing one failed to release")
    up.add_argument("--plan", action="store_true",
                    help="print what up would do with each module (load, replace or reuse, and the admission verdict) "
                         "and do nothing; with no host listening, say that one would be started")
    up.add_argument("--log", help="the started host's output file")
    up.add_argument("--pid-file", help="where to write the started host's PID")
    up.add_argument("--stash-file",
                    help="the file the host keeps persisted stash entries in, such as the modules' handovers; a "
                         "host up starts takes them back from it, so its modules come up as they were before a crash")

    for command in (reload_cmd, up, patch):
        command.add_argument(
            "--expect-change", action="append", default=[], metavar="CHECK",
            help="a check of the host before and after the change (tools/host_state.py) that the change is planned "
                 "to alter, such as object:<name> for an object an engine takeover replaces; it then passes when the "
                 "value changed and fails when it did not")
    for command in (reload_cmd, up):
        command.add_argument("--release-first", action="store_true",
                             help="tear down the outgoing modules and reinstall, even when replacing drawing code")
        command.add_argument(
            "--allow-layout-split", action="store_true",
            help="load the modules even when, after every joiner that stays was rebuilt, a shared object would "
                 "still be joined at two identities (include/agent/shared_object.h); each identity then has its "
                 "own object")

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    def show_event(message: JsonObject) -> None:
        if args.show_events:
            print_json(message, args.compact, stream=sys.stderr)

    try:
        if args.subcommand == "up":
            return host_up(args)
        if args.subcommand == "compile":
            output = Path(args.output).expanduser() if args.output else None
            print_json(compile_source(args, Path(args.source), output), args.compact)
            return 0
        with connect_when_listening(args.socket, args.timeout, args.wait) as client:
            if args.subcommand == "call":
                params = parse_json(args.params, args.params_file)
                if not isinstance(params, dict):
                    raise ValueError("command params must be a JSON object")
                print_json(
                    client.request(args.command, params, on_event=show_event), args.compact
                )
                return 0

            if args.subcommand == "events":
                client.subscribe(args.prefix, all_events=args.all, on_event=show_event)
                started = time.monotonic()
                stop_at = started + args.seconds if args.seconds > 0 else None
                seen = 0
                while True:
                    if stop_at is not None and time.monotonic() >= stop_at:
                        return 0
                    deadline = (
                        min(stop_at, time.monotonic() + args.timeout)
                        if stop_at is not None
                        else time.monotonic() + args.timeout
                    )
                    try:
                        message = client.receive(deadline=deadline)
                    except TimeoutError:
                        # Event streaming may legitimately be quiet. A finite
                        # --seconds window ends successfully; an unbounded stream
                        # simply starts another receive interval.
                        if stop_at is not None and time.monotonic() >= stop_at:
                            return 0
                        continue
                    if "event" not in message:
                        continue
                    print_json(message, args.compact)
                    seen += 1
                    if args.count > 0 and seen >= args.count:
                        return 0

            if args.subcommand == "history":
                print_json(
                    client.request(
                        "event.history",
                        {
                            "afterSequence": args.after,
                            "limit": args.limit,
                            "prefixes": args.prefix,
                        },
                        on_event=show_event,
                    ),
                    args.compact,
                )
                return 0

            if args.subcommand == "wait":
                terminal_events: list[JsonObject] = []

                def capture_operation(message: JsonObject) -> None:
                    show_event(message)
                    if is_finished_operation(message, args.operation_id):
                        terminal_events.append(message)

                client.subscribe(["operation."], on_event=capture_operation)
                found = finished_in_history(client, args.operation_id, on_event=capture_operation)
                if found is not None:
                    terminal_events.append(found)
                result = terminal_events[-1] if terminal_events else client.wait_for_operation(
                    args.operation_id,
                    timeout=args.timeout,
                    on_event=capture_operation,
                )
                print_json(result, args.compact)
                return 0

            if args.subcommand == "patch" and args.deliver:
                code, answer = deliver_command(client, args)
                print_json(answer, args.compact)
                return code

            if args.subcommand == "patch" and (args.inline or args.inline_survey):
                code, answer = inline_patch_command(client, args)
                print_json(answer, args.compact)
                return code

            if args.subcommand == "patch":
                if not args.path:
                    raise ValueError("name the patch module or its source")
                path, compiled = module_from(args, args.path)
                if compiled:
                    # The build output's path may be loaded already; dlopen()
                    # would hand back that object (fresh_object_path).
                    fresh = fresh_object_path(path)
                    shutil.copy2(path, fresh)
                    path = fresh
                loaded = client.request(
                    "patch.load", {"path": str(path)}, on_event=show_event
                )
                activated = client.request(
                    "patch.activate",
                    {
                        "moduleId": loaded["moduleId"],
                        "acceptIncompleteCoverage": args.accept_incomplete,
                    },
                    on_event=show_event,
                )
                print_json({"loaded": loaded, "activated": activated}, args.compact)
                return 0

            if args.subcommand == "snippet":
                request = parse_json(args.request, args.request_file)
                path, compiled = module_from(args, args.path)
                if compiled:
                    fresh = fresh_object_path(path)
                    shutil.copy2(path, fresh)
                    path = fresh
                resolved = str(path)
                # Loading a path that is already loaded succeeds and returns the
                # module id it already has, because dlopen() hands back the
                # resident object and the registry its existing record, so a
                # rebuilt file at that path runs its old code with nothing
                # reporting a problem. Say so, instead of letting it look like
                # a rebuild that did not take.
                if any(m.get("path") == resolved for m in loaded_snippet_modules(client)):
                    print(
                        f"agentctl: {resolved} is already loaded; dlopen() will return the "
                        f"resident copy and any rebuild of this file will not take effect. "
                        f"Use 'agentctl.py reload' to load it as a new generation.",
                        file=sys.stderr,
                    )
                loaded = load_module(client, Path(resolved), args.accept_header, on_event=show_event)
                params: JsonObject = {"moduleId": loaded["moduleId"]}
                if args.executor is not None:
                    params["executor"] = args.executor
                params["request"] = request
                if args.executor == "object":
                    if args.target_name:
                        params["target"] = {"objectName": args.target_name}
                    elif args.target_id:
                        params["target"] = {"id": args.target_id}
                    else:
                        raise ValueError("object executor requires --target-name or --target-id")
                client.subscribe(["operation."], on_event=show_event)
                started = client.request("snippet.run", params, on_event=show_event)
                result: JsonObject = {"loaded": loaded, "started": started}
                if not args.no_wait:
                    result["finished"] = client.wait_for_operation(
                        started["operationId"], timeout=args.timeout, on_event=show_event
                    )
                print_json(result, args.compact)
                return 0

            if args.subcommand == "run":
                modules = loaded_snippet_modules(client)
                if args.id:
                    module = next((m for m in modules if str(m.get("id")) == str(args.id)), None)
                    found = "id"
                else:
                    module, found = current_generation(client, args.name, modules)
                if module is None:
                    raise ValueError(f"no loaded snippet module {args.id or args.name!r}")
                target = ({"objectName": args.target_name} if args.target_name
                          else {"id": args.target_id} if args.target_id else None)
                client.subscribe(["operation."], on_event=show_event)
                ran = run_generation(client, str(module["id"]), module, args.executor, target,
                                     parse_json(args.request, args.request_file), args.timeout, show_event)
                print_json({"moduleId": str(module["id"]), "found": found, **ran}, args.compact)
                return 0 if ((ran.get("finished") or {}).get("data") or {}).get("outcome") == "completed" else 1

            if args.subcommand == "reload":
                if len(args.paths) > 1 and (args.request or args.request_file):
                    raise ValueError("--request applies to one module; with several, each comes up "
                                     "with what its predecessor handed over")
                target: JsonObject | None = None
                if args.target_name:
                    target = {"objectName": args.target_name}
                elif args.target_id:
                    target = {"id": args.target_id}
                if args.executor == "object" and target is None:
                    raise ValueError("object executor requires --target-name or --target-id")
                import host_state
                watch = host_state.Watch(client, expect=args.expect_change,
                                         allow_split=args.allow_layout_split, timeout=args.timeout)
                files = [module_from(args, path)[0] for path in args.paths]
                watch.prepare([{"name": None, "file": file} for file in files])
                try:
                    code, results, shared = reload_modules(
                        client, files, replace=args.replace or None,
                        executor=args.executor, target=target, request=parse_json(args.request, args.request_file),
                        handover_request=args.handover_request, force=args.force, release_first=args.release_first,
                        timeout=args.timeout, accept=args.accept_header, allow_split=args.allow_layout_split,
                        watch=watch, on_event=show_event)
                except (ProtocolError, TimeoutError, ValueError) as exc:
                    if not stopped_with_checks(watch, exc, args.compact):
                        raise
                    return 2
                report: JsonObject = (results[0] if len(results) == 1 else
                                      {"reloads": results, "installed": all(r.get("installed") for r in results)})
                if shown_shared(shared):
                    report = {**report, "sharedObjects": shared}
                if watch.taken:
                    report = {**report, "checks": watch.after(host_state.changes_from(results))}
                    if not report["checks"]["passed"]:
                        code = code or 1
                print_json(report, args.compact)
                return code

    except (ConnectionError, OSError, ProtocolError, TimeoutError, ValueError) as exc:
        print(f"agentctl: {exc}", file=sys.stderr)
        return 2

    parser.error("unhandled subcommand")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
