"""Put new code into a running Python process without restarting it.

A service built on Server runs its code in generations. A reload checks that
the new code can take the current state over, then the running generation
stops accepting, lets running requests finish, writes its in-memory state to a
private file and executes the new code in the same process. The PID and the
listening socket stay; connections that arrive meanwhile wait in the socket's
queue. The next generation reads the state back.

The service supplies the policy, everything that knows what it is:
- state(): its in-memory state as plain data (Python's literals, deque,
  defaultdict, OrderedDict), so values keep their types; monotonic times stay
  valid because the next generation runs in the same process on the same boot;
- busy(): reasons a reload has to wait, such as work that holds resources only
  this process image can release;
- quiesce() and resume(): stopping and restarting its background work;
- release(): closing what the next generation opens again;
- argv(handover_file, listen_fd): the command line of the next generation,
  which passes both on to Server(listen_fd=...) and decode();
- a --check-handover FILE mode in the new script, which builds the service
  from the state in a scratch location and prints a JSON report on success.

A process that serves something other than HTTP takes the same two steps
itself: preflight() checks the new code on its state, and execute() makes the
process the next generation, keeping the file descriptors it names open, such
as a listening socket and a lock. `name` keeps the files of two processes
that share a folder apart.
"""
from __future__ import annotations

import io
import json
import os
from pathlib import Path
import pickle
import socket
import subprocess
import sys
import threading
import time
from http.server import ThreadingHTTPServer

VERSION = 1
ALLOWED_GLOBALS = {('collections', 'deque'), ('collections', 'defaultdict'), ('collections', 'OrderedDict')}


class _PlainUnpickler(pickle.Unpickler):
    def find_class(self, module, name):
        if (module, name) in ALLOWED_GLOBALS:
            return super().find_class(module, name)
        raise pickle.UnpicklingError(f'A handover carries only plain data, not {module}.{name}.')


def decode(data):
    state = _PlainUnpickler(io.BytesIO(data)).load()
    if not isinstance(state, dict) or state.get('version') not in (1,):
        raise ValueError('This handover has an unknown format.')
    return state


def encode(state):
    """Encode `state`, checking that the next generation can read it back.
    A generation that changes the format raises VERSION and reads the
    versions before it."""
    try:
        data = pickle.dumps({**state, 'version': VERSION}, protocol=pickle.HIGHEST_PROTOCOL)
        decode(data)
    except (TypeError, AttributeError, pickle.PickleError) as error:
        raise ValueError(f'The state holds a value a handover cannot carry: {error}') from error
    return data


def write_private(filename, data):
    """Write `data` to `filename`, readable only by this user, through a
    temporary file beside it that a failure removes."""
    filename = Path(filename)
    temporary = filename.with_name(filename.name + '.tmp')
    try:
        descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, 'wb') as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, filename)
    except BaseException:
        temporary.unlink(missing_ok=True)
        raise


def read_once(filename):
    """The state a previous generation left, deleting its file."""
    filename = Path(filename)
    try:
        return decode(filename.read_bytes())
    finally:
        filename.unlink(missing_ok=True)


def interpreter_flags():
    """The options this interpreter was started with, such as -u."""
    try:
        return sys.orig_argv[1:sys.orig_argv.index(sys.argv[0])]
    except ValueError:
        return ['-u']


def preflight(script, state, folder, name='service'):
    """Run the new code once on `state`, in its own process, before this
    process commits to it."""
    path = Path(folder) / f'{name}-handover.check'
    try:
        write_private(path, encode(state))
        run = subprocess.run([sys.executable, *interpreter_flags(), str(script), '--check-handover', str(path)],
                             capture_output=True, text=True, timeout=120)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        return {'ok': False, 'error': f'{type(error).__name__}: {error}'}
    finally:
        path.unlink(missing_ok=True)
    if run.returncode:
        return {'ok': False, 'error': (run.stderr.strip() or run.stdout.strip())[-1500:]}
    try:
        return {'ok': True, 'report': json.loads(run.stdout.strip().splitlines()[-1])}
    except (ValueError, IndexError):
        return {'ok': False, 'error': 'The check printed no report: ' + run.stdout[-500:]}


class Kept(ValueError):
    """The handover stopped before this generation released anything, so the
    generation goes on as it was once it resumes its work. A ValueError, which
    callers that only check the state's encoding already catch."""


class Undone(Exception):
    """The handover failed after this generation began to release its
    resources, so the process rebuilds from `state`."""
    def __init__(self, error, state):
        super().__init__(str(error))
        self.state = state


def execute(script, state, *, argv, keep, release, folder, name='service'):
    """Make this process the next generation: write `state` to a private file
    in `folder`, call release() for what the next generation opens again, and
    execute `script` with the arguments argv(handover_file), keeping the file
    descriptors in `keep` open for it. It returns only by raising, and every
    failure takes one of two ways: Kept when it came before release(), such as
    a state that cannot be carried or a write of its file that failed, with
    the file removed; Undone when it came in release() or after it, up to the
    exec, with what the process rebuilds from."""
    path = Path(folder) / f'{name}-handover.pickle'
    step = 'Encoding the state'
    try:
        data = encode(state)
        step = f'Writing the state to {path}'
        write_private(path, data)
        step = "Making the next generation's command line"
        command = [sys.executable, *interpreter_flags(), str(script), *argv(path)]
    except Exception as error:
        path.unlink(missing_ok=True)
        if step == 'Encoding the state' and isinstance(error, ValueError):
            raise Kept(str(error)) from error
        raise Kept(f'{step} failed: {type(error).__name__}: {error}') from error
    # From here the process becomes the next generation, or rebuilds from the
    # state when a step fails, since release() may have closed part of what it
    # runs on.
    try:
        release()
        print(f'Generation {state.get("generation")} hands over to {script}', flush=True)
        sys.stderr.flush()
        for descriptor in keep:
            os.set_inheritable(descriptor, True)
        os.execv(sys.executable, command)
    except Exception as error:
        for descriptor in keep:
            try:
                os.set_inheritable(descriptor, False)
            except OSError:
                pass
        path.unlink(missing_ok=True)
        raise Undone(f'{type(error).__name__}: {error}', decode(data)) from error


class Server(ThreadingHTTPServer):
    """An HTTP server whose process can change code. It counts running
    requests, takes over a listening socket from the previous generation, and
    carries out an accepted reload when its serving loop ends (run())."""
    daemon_threads = True
    request_queue_size = 128

    def __init__(self, address, handler, *, listen_fd=None, state=None):
        super().__init__(address, handler, bind_and_activate=listen_fd is None)
        if listen_fd is not None:
            self.socket.close()
            self.socket = socket.socket(fileno=listen_fd)
            os.set_inheritable(listen_fd, False)
            self.server_address = self.socket.getsockname()
            self.server_name, self.server_port = self.server_address[:2]
            self.socket.listen(self.request_queue_size)
        self.running = 0
        self.idle = threading.Condition()
        self.reload_lock = threading.Lock()
        self.reload = None
        self.reload_attempt = 0
        self.reload_error = None
        self.generation = state.get('generation', 0) + 1 if state else 1
        self.started_at = int(time.time() * 1000)

    def process_request(self, request, client_address):
        with self.idle:
            self.running += 1
        try:
            super().process_request(request, client_address)
        except BaseException:
            self._finished()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._finished()

    def _finished(self):
        with self.idle:
            self.running -= 1
            self.idle.notify_all()

    def wait_idle(self, seconds):
        with self.idle:
            return self.idle.wait_for(lambda: self.running == 0, seconds)

    def status(self):
        return {'pid': os.getpid(), 'generation': self.generation, 'startedAt': self.started_at,
                'reloadAttempt': self.reload_attempt, 'reloadError': self.reload_error}

    def request_reload(self, script, *, busy, state, folder):
        """Accept a reload into `script` once the new code has taken over a copy
        of `state()` in a separate process. Returns a JSON body and an HTTP
        status; after 202 the caller ends the serving loop with shutdown()."""
        script = Path(script).resolve()
        if not script.is_file():
            raise ValueError(f'There is no script at {script}.')
        with self.reload_lock:
            if self.reload is not None:
                return {'error': 'A reload is already running.'}, 409
            reasons = list(busy())
            if reasons:
                return {'error': 'The service has work in progress (' + '; '.join(reasons) + '). '
                                 'Reload after it finishes.', 'busy': reasons}, 409
            check = preflight(script, {'generation': self.generation, **state()}, folder)
            if not check['ok']:
                return {'error': 'The new code cannot take over this service: ' + check['error']}, 409
            self.reload_attempt += 1
            self.reload = script
            return {'reloading': True, 'generation': self.generation, 'attempt': self.reload_attempt,
                    'script': str(script), 'check': check['report']}, 202

    def run(self, *, quiesce, resume, busy, state, release, argv, folder, rebuild):
        """Serve until interrupted or shut down without a reload, carrying out
        accepted reloads. On a reload that does not happen the service goes on
        with its code, whatever failed between the preflight and the exec:
        resume() when nothing was released yet, rebuild(state) when release()
        had begun. Either way the failure goes into status() as reloadError
        and onto standard output."""
        while True:
            self.serve_forever(poll_interval=.5)
            if self.reload is None:
                return
            script, self.reload = self.reload, None
            try:
                error = self._hand_over(script, quiesce, busy, state, release, argv, folder)
            except Undone as undone:
                error = f'The handover failed after release() began, so the service was rebuilt from its state: {undone}'
                rebuild(undone.state)
            else:
                resume()
            self.reload_error = {'attempt': self.reload_attempt, 'error': error}
            try:
                print(f'Reload {self.reload_attempt} did not happen: {error}', flush=True)
            except OSError:
                pass

    def _hand_over(self, script, quiesce, busy, state, release, argv, folder):
        """The handover after the preflight: its failure as text, for which
        the caller resumes this generation, or Undone, for which it rebuilds."""
        try:
            error = quiesce()
            if error:
                return error
            if not self.wait_idle(40):
                return 'Requests were still running after 40 s.'
            reasons = list(busy())
            if reasons:
                return 'The service has work in progress (' + '; '.join(reasons) + ').'
            snapshot = {'generation': self.generation, **state()}
        except Exception as error:
            return f'The handover stopped before the state was written: {type(error).__name__}: {error}'
        try:
            execute(script, snapshot, argv=lambda path: argv(path, self.fileno()),
                    keep=[self.fileno()], release=release, folder=folder)
        except Kept as error:
            return str(error)
