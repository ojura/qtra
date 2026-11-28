#!/usr/bin/env python3
"""Run an end-to-end GUI smoke test of the built cube demo (qt_runtime_cube)."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agentctl import AgentClient, run_generation  # noqa: E402
from compile_snippet import preset_tree  # noqa: E402
from private_display import OwnDisplay, child_environment, host_for_tests  # noqa: E402


def completed(finished: dict[str, Any], what: str) -> dict[str, Any]:
    """Return the finished event if its outcome is "completed", and raise
    RuntimeError otherwise.

    wait_for_operation returns as soon as an operation finishes, whatever the
    outcome. A smoke run that only waited would therefore pass when a snippet
    refuses, fails to compile against the host, or throws: the event arrives,
    the transcript records it, and the test exits with status 0.
    """
    outcome = (finished.get("data") or {}).get("outcome")
    if outcome != "completed":
        raise RuntimeError(f"{what} finished as {outcome!r} rather than 'completed': "
                           f"{json.dumps(finished, sort_keys=True)}")
    return finished


def wait_for_socket(path: Path, process: subprocess.Popen[Any], timeout: float) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"application exited early with status {process.returncode}")
        if path.exists():
            try:
                with AgentClient(os.fspath(path), timeout=0.5) as client:
                    client.request("hello", timeout=0.5)
                return
            except (ConnectionError, OSError, TimeoutError):
                pass
        time.sleep(0.05)
    raise TimeoutError(f"runtime-agent socket did not appear: {path}")


def module_id(result: dict[str, Any]) -> str:
    value = result.get("moduleId")
    if value is None:
        raise RuntimeError(f"module load response lacks moduleId: {result}")
    return str(value)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    root = Path(__file__).resolve().parent.parent
    parser.add_argument("--build-dir", type=Path, default=preset_tree(root),
                        help="defaults to the tree the release preset writes in this checkout")
    parser.add_argument("--timeout", type=float, default=20.0)
    parser.add_argument("--keep-runtime", action="store_true")
    args = parser.parse_args(argv)

    build_dir = args.build_dir.resolve()
    app = build_dir / "qt_runtime_cube"
    required = {
        "app": app,
        "patch": build_dir / "cube_patch_wobble.so",
        "inspect": build_dir / "agent_snippet_inspect.so",
        "observer": build_dir / "agent_snippet_observer.so",
        "render": build_dir / "agent_snippet_render_probe.so",
    }
    missing = [str(path) for path in required.values() if not path.is_file()]
    if missing:
        print("missing built artifacts:\n  " + "\n  ".join(missing), file=sys.stderr)
        return 2

    runtime = Path(tempfile.mkdtemp(prefix="qt-runtime-agent-smoke-"))
    socket_path = runtime / "agent.sock"
    capture_path = runtime / "cube.png"
    log_path = runtime / "app.log"

    # The test starts an X display of its own by default, so a validation run
    # does not put a window on the screen of someone who is working. Set
    # RUNTIME_AGENT_TEST_DISPLAY=host to watch the run on the display of the
    # current shell.
    #
    # Starting the X server, opening the log and launching the application all
    # happen inside the try block, so the finally clause below stops the private
    # X server when any of these steps fails.
    display = OwnDisplay()
    log: Any = None
    process: subprocess.Popen[Any] | None = None
    transcript: dict[str, Any] = {}
    try:
        display.start()
        try:
            environment = child_environment(display)
        except RuntimeError as why:
            print(str(why), file=sys.stderr)
            return 2

        log = log_path.open("wb")
        # The application gets a process group of its own, so the shutdown
        # below signals the application and every process it started, not only
        # the process launched here.
        process = subprocess.Popen(
            [str(host_for_tests(app)), "--agent-socket", str(socket_path)],
            env=environment, stdout=log, stderr=subprocess.STDOUT,
            start_new_session=True)

        wait_for_socket(socket_path, process, args.timeout)
        with AgentClient(str(socket_path), timeout=args.timeout) as client:
            client.subscribe(all_events=True)
            transcript["hello"] = client.request("hello")
            transcript["initialState"] = client.request("cube.state")
            transcript["tree"] = client.request("object.tree", {"maxDepth": 2})

            loaded_patch = client.request("patch.load", {"path": str(required["patch"])})
            # patch.activate replaces cube_step_builtin by rewriting the
            # function's entry. The application calls the function directly and
            # does not keep a pointer to it that could be swapped instead.
            transcript["entryPatch"] = client.request(
                "patch.activate", {"moduleId": module_id(loaded_patch)}
            )
            transcript["entryRollback"] = client.request("patch.rollback")

            # Each snippet runs under the executor declared in its descriptor.
            # run_generation reads it from declaredExecutor in module.list, as
            # agentctl does for every module.
            for part, request in (("inspect", {"nudgeAngle": 7.5, "setSpeed": 110.0}),
                                  ("observer", {}), ("render", {})):
                name, key = f"the {part} snippet", f"{part}Snippet"
                loaded = client.request("snippet.load", {"path": str(required[part])})
                ran = run_generation(client, module_id(loaded), None, None, None, request, args.timeout)
                transcript[key] = completed(ran.get("finished") or {}, name)
                transcript[key + "Executor"] = ran["executor"]

            transcript["capture"] = client.request(
                "cube.capture", {"path": str(capture_path)}
            )
            if capture_path.read_bytes()[:8] != b"\x89PNG\r\n\x1a\n":
                raise RuntimeError("framebuffer capture is not a PNG")
            transcript["finalState"] = client.request("cube.state")
            transcript["eventHistory"] = client.request(
                "event.history",
                {"prefixes": ["operation.finished"], "limit": 32},
            )
            client.request("process.quit")

        process.wait(timeout=args.timeout)
        transcript["processExit"] = process.returncode
        transcript["runtimeDirectory"] = str(runtime)
        print(json.dumps(transcript, indent=2, sort_keys=True))
        return 0 if process.returncode == 0 else 1
    except BaseException as exc:
        print(f"smoke test failed: {exc}", file=sys.stderr)
        return 1
    finally:
        if process is not None and process.poll() is None:
            try:
                os.killpg(os.getpgid(process.pid), signal.SIGTERM)
            except (ProcessLookupError, PermissionError):
                process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(os.getpgid(process.pid), signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    process.kill()
                process.wait()
        # The display stops after the application, so the application does not
        # draw into a server that has exited. The stop is unconditional because
        # this test started the server, and every server left behind would keep
        # running after the test.
        display.stop()
        if log is not None:
            log.close()
        if not args.keep_runtime and process is not None and process.returncode == 0:
            shutil.rmtree(runtime, ignore_errors=True)
        else:
            print(f"runtime artifacts: {runtime}", file=sys.stderr)


if __name__ == "__main__":
    raise SystemExit(main())
