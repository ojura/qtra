#!/usr/bin/env python3
"""Switch between the qtra window and the native Spotify windows without
touching music playback.

The helper's code is replaced in place, as the request service's is
(tools/pyhandover.py): `reload` hands the running helper over to the code in
this checkout on the same PID and keeps its lock and its control socket, so
the stage's Ctrl+Tab requests wait in the socket's queue and do not fail. The
helper's Ctrl+Tab and F11 grabs belong to its X connection, so the next
generation grabs the keys on the Spotify windows again on its first refresh.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import time

import deps
from state_dir import DEFAULT_DATA
from stage_host import host_name

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools'))
deps.use()
from agentctl import AgentClient
import file_lock
import pyhandover

# The helper gives its handover files in the data folder this name, so they
# do not collide with the request service's handover files in that folder.
HANDOVER = 'window-toggle'


class Desktop:
    def __init__(self, agent_socket):
        from Xlib import X, Xatom, XK, display, error, protocol
        self.X, self.Xatom, self.error, self.protocol = X, Xatom, error, protocol
        self.display = display.Display()
        self.root = self.display.screen().root
        self.agent_socket = str(agent_socket)
        self.bound = {}
        self.fullscreen_bound = {}
        self.last_error = ''
        # readiness records whether the last refresh found the host ready, the
        # reason when it did not, and how long the host took to answer (the
        # status field "readiness").
        self.readiness = {'ready': False, 'reason': 'not asked yet', 'seconds': 0.0}
        self.tab = self.display.keysym_to_keycode(XK.string_to_keysym('Tab'))
        self.f11 = self.display.keysym_to_keycode(XK.string_to_keysym('F11'))
        numlock = self.display.keysym_to_keycode(XK.string_to_keysym('Num_Lock'))
        num_mask = next((1 << index for index, keys in enumerate(self.display.get_modifier_mapping()) if numlock in keys), 0)
        self.modifiers = sorted({0, X.LockMask, num_mask, X.LockMask | num_mask})

    def atom(self, name):
        return self.display.intern_atom(name)

    def property(self, window, name):
        value = window.get_full_property(self.atom(name), self.X.AnyPropertyType)
        return [] if value is None else list(value.value)

    def spotify_windows(self):
        identifiers = self.property(self.root, '_NET_CLIENT_LIST')
        if not identifiers:
            identifiers = [window.id for window in self.root.query_tree().children]
        result = {}
        for identifier in identifiers:
            window = self.display.create_resource_object('window', int(identifier))
            try:
                if 'spotify' not in tuple(value.casefold() for value in window.get_wm_class() or ()):
                    continue
                pid = self.property(window, '_NET_WM_PID')
                if not pid or (Path('/proc') / str(pid[0])).stat().st_uid != os.getuid():
                    continue
                if not self.property(window, 'WM_STATE'):
                    continue
                result[window.id] = window
            except (self.error.XError, OSError):
                continue
        return result

    # HOST_ANSWER_SECONDS is how long a refresh waits for the host. The host
    # answers on its GUI thread between frames: the party's live host within
    # about 70 ms, and a software-rendered test host within a frame of up to
    # about 0.9 s at a load average of 10, so a wait of half a second is too
    # short.
    HOST_ANSWER_SECONDS = 2

    def refresh(self):
        started = time.monotonic()
        reason = ''
        try:
            with AgentClient(self.agent_socket, timeout=self.HOST_ANSWER_SECONDS) as client:
                hello = client.request('hello', {})
                if hello.get('name') != host_name() or hello.get('uid') != os.getuid():
                    reason = f"the host on the socket is {hello.get('name')!r} of uid {hello.get('uid')}"
                elif not client.request('object.get', {'objectName': 'partyReturnAction', 'property': 'enabled'}):
                    reason = 'the stage has not enabled its return action'
        except (OSError, RuntimeError) as problem:
            reason = f'the host did not answer: {type(problem).__name__}: {problem}'
        ready = not reason
        self.readiness = {'ready': ready, 'reason': reason, 'seconds': round(time.monotonic() - started, 3)}
        windows = self.spotify_windows() if ready else {}
        binding_errors, installed = [], False
        # Each shortcut keeps its own grabs, so a conflict on F11 leaves the
        # working Ctrl+Tab return to qtra in place.
        for key, label, bindings, modifiers in self.shortcuts():
            for identifier, window in list(bindings.items()):
                if identifier not in windows:
                    for modifier in modifiers:
                        window.ungrab_key(key, modifier, onerror=lambda *_: None)
                    del bindings[identifier]
            for identifier, window in windows.items():
                if identifier in bindings:
                    continue
                errors = []
                for modifier in modifiers:
                    window.grab_key(key, modifier, False, self.X.GrabModeAsync, self.X.GrabModeAsync,
                                    onerror=lambda problem, *_: errors.append(problem))
                self.display.sync()
                if errors:
                    for modifier in modifiers:
                        window.ungrab_key(key, modifier, onerror=lambda *_: None)
                    binding_errors.append(f'{label} is already bound in the Spotify window.')
                else:
                    bindings[identifier] = window
                    installed = True
        if binding_errors:
            self.last_error = ' '.join(binding_errors)
        elif installed:
            self.last_error = ''
        self.display.flush()
        return windows

    def shortcuts(self):
        # Ctrl+Tab returns to qtra, so Spotify keeps plain Tab. Each key is
        # grabbed with every Caps/Num Lock combination.
        control = [self.X.ControlMask | modifier for modifier in self.modifiers]
        return ((self.tab, 'Ctrl+Tab', self.bound, control), (self.f11, 'F11', self.fullscreen_bound, self.modifiers))

    def native(self, method, name='mainWindow'):
        with AgentClient(self.agent_socket, timeout=4) as client:
            return client.request('object.invoke', {'objectName': name, 'method': method})

    def native_property(self, name):
        with AgentClient(self.agent_socket, timeout=4) as client:
            return client.request('object.get', {'objectName': 'mainWindow', 'property': name})

    def message(self, window, name, values):
        event = self.protocol.event.ClientMessage(window=window, client_type=self.atom(name), data=(32, values))
        self.root.send_event(event, event_mask=self.X.SubstructureRedirectMask | self.X.SubstructureNotifyMask)
        self.display.flush()

    def to_spotify(self):
        windows = self.refresh()
        if not windows:
            raise RuntimeError('Spotify nije otvoren.')
        active = self.property(self.root, '_NET_ACTIVE_WINDOW')
        window = windows.get(active[0]) if active else None
        if window is None:
            window = max(windows.values(), key=lambda item: item.get_geometry().width * item.get_geometry().height)
        if window.id not in self.bound:
            raise RuntimeError(self.last_error or 'Spotify Ctrl+Tab binding is unavailable.')
        fullscreen = self.atom('_NET_WM_STATE_FULLSCREEN')
        self.message(window, '_NET_WM_STATE', [1, fullscreen, 0, 2, 0])
        deadline = time.monotonic() + 2
        while fullscreen not in self.property(window, '_NET_WM_STATE'):
            if time.monotonic() >= deadline:
                raise RuntimeError('Spotify nije prešao preko cijelog zaslona.')
            time.sleep(.03)
        self.native('hide')
        try:
            window.map()
            window.configure(stack_mode=self.X.Above)
            self.message(window, '_NET_ACTIVE_WINDOW', [2, self.X.CurrentTime, 0, 0, 0])
            window.set_input_focus(self.X.RevertToParent, self.X.CurrentTime)
            self.display.sync()
            deadline = time.monotonic() + 2
            while not self.focus_is(window):
                if time.monotonic() >= deadline:
                    raise RuntimeError('Spotify nije preuzeo tipkovnicu.')
                time.sleep(.03)
            return {'shown': 'spotify', 'window': window.id, 'fullscreen': True}
        except BaseException:
            self.to_qtra()
            raise

    def focus_is(self, window):
        focused = self.display.get_input_focus().focus
        for unused in range(12):
            if not hasattr(focused, 'id'):
                return False
            if focused.id == window.id:
                return True
            if focused.id == self.root.id:
                return False
            focused = focused.query_tree().parent
        return False

    def to_qtra(self):
        self.display.ungrab_keyboard(self.X.CurrentTime)
        self.display.sync()
        self.native('trigger', 'partyReturnAction')
        deadline = time.monotonic() + 2
        while not self.qtra_has_focus():
            if time.monotonic() >= deadline:
                raise RuntimeError('Qtra je vidljiva, ali nije preuzela tipkovnicu.')
            time.sleep(.03)
        return {'shown': 'qtra', 'fullscreen': bool(self.native_property('fullScreen'))}

    def qtra_has_focus(self):
        with AgentClient(self.agent_socket, timeout=4) as client:
            if client.request('object.get', {'objectName': 'mainWindow', 'property': 'isActiveWindow'}):
                return True
            pid = client.request('hello', {})['pid']
        # The X11 input focus decides while Qt's activation notification is
        # still queued. A native Wayland window does not have a matching X11
        # ancestor, so the walk up the window tree returns False for it.
        focused = self.display.get_input_focus().focus
        for unused in range(12):
            if not hasattr(focused, 'id') or focused.id == self.root.id:
                return False
            if self.property(focused, '_NET_WM_PID') == [pid]:
                return True
            focused = focused.query_tree().parent
        return False

    def key(self, event):
        if (event.type == self.X.KeyPress and event.detail == self.tab and event.state & self.X.ControlMask
                and event.window.id in self.bound):
            self.to_qtra()
            self.last_error = ''
        elif event.type == self.X.KeyPress and event.detail == self.f11 and event.window.id in self.fullscreen_bound:
            window = self.fullscreen_bound[event.window.id]
            if self.focus_is(window):
                self.toggle_fullscreen(window)
                self.last_error = ''

    def toggle_fullscreen(self, window):
        fullscreen = self.atom('_NET_WM_STATE_FULLSCREEN')
        before = fullscreen in self.property(window, '_NET_WM_STATE')
        self.message(window, '_NET_WM_STATE', [2, fullscreen, 0, 2, 0])
        deadline = time.monotonic() + 2
        while (fullscreen in self.property(window, '_NET_WM_STATE')) == before:
            if time.monotonic() >= deadline:
                raise RuntimeError('Spotify nije promijenio prikaz preko cijelog zaslona.')
            time.sleep(.03)
        return {'shown': 'spotify', 'window': window.id, 'fullscreen': not before}

    def close(self):
        for key, unused_label, bindings, modifiers in self.shortcuts():
            for window in bindings.values():
                for modifier in modifiers:
                    window.ungrab_key(key, modifier, onerror=lambda *_: None)
        self.display.sync()
        self.display.close()


def request(data, action, **fields):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(8)
        client.connect(str(data / 'window-toggle.sock'))
        client.sendall((json.dumps({'action': action, **fields}) + '\n').encode())
        response = b''
        while b'\n' not in response:
            chunk = client.recv(8192)
            if not chunk:
                raise RuntimeError('Window switcher closed its connection.')
            response += chunk
        result = json.loads(response)
        if not result.get('ok'):
            raise RuntimeError(result.get('error', 'Window switch failed.'))
        return result


def start(data, agent_socket):
    def checked(result):
        if result.get('agentSocket') != str(agent_socket):
            raise RuntimeError('This window switcher belongs to a different qtra socket.')
        return result
    try:
        previous = request(data, 'status')
    except (OSError, ValueError, RuntimeError):
        previous = None
    if previous is not None:
        return checked(previous)
    data.mkdir(parents=True, exist_ok=True)
    with (data / 'window-toggle.log').open('ab') as log:
        child = subprocess.Popen([sys.executable, str(Path(__file__).resolve()), 'serve', '--data', str(data),
                                  '--socket', str(agent_socket)], stdout=log, stderr=log, start_new_session=True)
    deadline = time.monotonic() + 5
    while True:
        try:
            result = request(data, 'status')
        except (OSError, ValueError, RuntimeError):
            if child.poll() not in (None, 0) or time.monotonic() >= deadline:
                if child.poll() is None:
                    child.terminate()
                    try:
                        child.wait(2)
                    except subprocess.TimeoutExpired:
                        child.kill(); child.wait()
                raise RuntimeError(f'Window switcher did not start; inspect {data / "window-toggle.log"}.')
            time.sleep(.05)
        else:
            return checked(result)


def serve_argv(data, agent_socket, handover, listen_fd, lock_fd):
    """Return the command line of a generation that takes over from a previous
    one."""
    return ['serve', '--data', str(data), '--socket', str(agent_socket), '--handover', str(handover),
            '--listen-fd', str(listen_fd), '--lock-fd', str(lock_fd)]


def serve(data, agent_socket, state=None, listen_fd=None, lock_fd=None):
    """Serve the control socket. A generation that takes over receives the
    previous generation's state, its listening socket and its lock, and the
    lock stays held through the handover."""
    data.mkdir(parents=True, exist_ok=True)
    with file_lock.attempt(data / 'window-toggle.lock', inherited=lock_fd) as lock:
        if not lock.acquired:
            return
        os.set_inheritable(lock.descriptor, False)
        desktop = Desktop(agent_socket)
        generation = state['generation'] + 1 if state else 1
        desktop.last_error = state.get('lastError', '') if state else ''
        started_at = int(time.time() * 1000)
        reload_attempt, reload_error, reloading = 0, None, None
        control_path = data / 'window-toggle.sock'
        running = True
        def stop(*unused):
            nonlocal running
            running = False
        signal.signal(signal.SIGTERM, stop)
        signal.signal(signal.SIGINT, stop)
        def handover_state():
            # The key grabs belong to this generation's X connection, so they
            # are not handed over; the next generation makes them again.
            return {'generation': generation, 'agentSocket': str(agent_socket), 'lastError': desktop.last_error}
        if listen_fd is None:
            control_path.unlink(missing_ok=True)
            control = socket.socket(socket.AF_UNIX)
        else:
            control = socket.socket(fileno=listen_fd)
            os.set_inheritable(listen_fd, False)
        try:
            with control:
                if listen_fd is None:
                    control.bind(str(control_path)); control_path.chmod(0o600); control.listen(4)
                (data / 'window-toggle.pid').write_text(str(os.getpid()) + '\n')
                if state:
                    print(f'Generation {generation} took over', flush=True)
                next_refresh = 0
                while running:
                    if reloading is not None:
                        script, reloading = reloading, None
                        try:
                            pyhandover.execute(script, handover_state(), name=HANDOVER, folder=data, release=desktop.close,
                                               keep=[control.fileno(), lock.descriptor],
                                               argv=lambda path: serve_argv(data, agent_socket, path, control.fileno(), lock.descriptor))
                        except ValueError as error:
                            reload_error = {'attempt': reload_attempt, 'error': str(error)}
                        except pyhandover.Undone as undone:
                            reload_error = {'attempt': reload_attempt, 'error': f'The new code could not be executed: {undone}'}
                            desktop = Desktop(agent_socket)
                            desktop.last_error = undone.state.get('lastError', '')
                            next_refresh = 0
                        print(f'Reload {reload_attempt} did not happen: {reload_error["error"]}', flush=True)
                    if time.monotonic() >= next_refresh:
                        desktop.refresh(); next_refresh = time.monotonic() + 1
                    while desktop.display.pending_events():
                        try:
                            desktop.key(desktop.display.next_event())
                        except (OSError, RuntimeError, desktop.error.XError) as error:
                            desktop.last_error = str(error)
                    ready, _, _ = select.select([control, desktop.display.fileno()], [], [], .25)
                    if control not in ready:
                        continue
                    connection, _ = control.accept()
                    with connection:
                        connection.settimeout(2)
                        try:
                            payload = b''
                            while b'\n' not in payload and len(payload) < 8192:
                                chunk = connection.recv(8192 - len(payload))
                                if not chunk:
                                    raise ValueError('Incomplete window action.')
                                payload += chunk
                            body = json.loads(payload)
                            action = body.get('action')
                            if action == 'spotify':
                                result = desktop.to_spotify()
                                desktop.last_error = ''
                            elif action == 'qtra':
                                result = desktop.to_qtra()
                                desktop.last_error = ''
                            elif action in ('status', 'stop'):
                                result = {'pid': os.getpid(), 'agentSocket': str(agent_socket),
                                          'windows': sorted(desktop.bound), 'fullscreenWindows': sorted(desktop.fullscreen_bound),
                                          'readiness': desktop.readiness,
                                          'error': desktop.last_error, 'generation': generation, 'startedAt': started_at,
                                          'reloadAttempt': reload_attempt, 'reloadError': reload_error}
                                if action == 'stop':
                                    running = False
                            elif action == 'reload':
                                # The new code first takes over a copy of the state in a
                                # separate process (preflight), and the reply is sent
                                # before the exec.
                                script = Path(body.get('script') or __file__).resolve()
                                check = (pyhandover.preflight(script, handover_state(), data, name=HANDOVER) if script.is_file()
                                         else {'ok': False, 'error': f'There is no script at {script}.'})
                                if not check['ok']:
                                    raise RuntimeError('The new code cannot take over the window switcher: ' + check['error'])
                                reload_attempt += 1
                                reloading = script
                                result = {'reloading': True, 'generation': generation, 'attempt': reload_attempt,
                                          'script': str(script), 'check': check['report']}
                            else:
                                raise ValueError('Unknown window action.')
                            connection.sendall((json.dumps({'ok': True, **result}) + '\n').encode())
                        except (OSError, ValueError, RuntimeError, desktop.error.XError) as error:
                            desktop.last_error = str(error)
                            try:
                                connection.sendall((json.dumps({'ok': False, 'error': str(error)}) + '\n').encode())
                            except OSError:
                                pass
        finally:
            try:
                desktop.close()
            finally:
                control_path.unlink(missing_ok=True)
                (data / 'window-toggle.pid').unlink(missing_ok=True)


def check_handover(path):
    """Check, in the new code before a reload, that it can read the state,
    open the display and read the stage host's name. The check does not grab
    a key."""
    state = pyhandover.decode(Path(path).read_bytes())
    for key, kind in (('generation', int), ('agentSocket', str), ('lastError', str)):
        if not isinstance(state.get(key), kind):
            raise ValueError(f'The handed-over state has no {key}.')
    Desktop(state['agentSocket']).close()
    print(json.dumps({'ok': True, 'generation': state['generation'] + 1, 'hostName': host_name()}))


def reload(data, script=None):
    """Hand the running helper over to `script`, this file by default, and
    wait for the next generation to answer."""
    accepted = request(data, 'reload', **({'script': str(script)} if script else {}))
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        try:
            status = request(data, 'status')
        except (OSError, ValueError, RuntimeError):
            time.sleep(.1)
            continue
        if status.get('generation', 0) > accepted['generation']:
            return {'pid': status['pid'], 'generation': status['generation'], 'previousGeneration': accepted['generation'],
                    'windows': status['windows'], 'fullscreenWindows': status['fullscreenWindows']}
        failure = status.get('reloadError') or {}
        if status.get('generation') == accepted['generation'] and failure.get('attempt') == accepted['attempt']:
            raise RuntimeError('The window switcher kept running its current code: ' + failure.get('error', ''))
        time.sleep(.1)
    raise RuntimeError(f'The window switcher did not report the reload within 30 s. Read {data / "window-toggle.log"}.')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('action', nargs='?', choices=('start', 'serve', 'status', 'stop', 'spotify', 'qtra', 'reload'))
    parser.add_argument('--data', type=Path, default=DEFAULT_DATA)
    parser.add_argument('--socket', type=Path, default=Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}')) / 'larics-dj-qtra.sock')
    parser.add_argument('--script', type=Path, help='reload: the code to hand over to, this file by default')
    parser.add_argument('--handover', type=Path, help=argparse.SUPPRESS)
    parser.add_argument('--listen-fd', type=int, help=argparse.SUPPRESS)
    parser.add_argument('--lock-fd', type=int, help=argparse.SUPPRESS)
    parser.add_argument('--check-handover', type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.check_handover:
        check_handover(args.check_handover)
        return
    if args.action is None:
        parser.error('an action is required')
    data = args.data.expanduser().resolve()
    if args.action == 'serve':
        state = None
        if args.handover:
            try:
                state = pyhandover.read_once(args.handover)
            except Exception as error:
                print(f"The previous generation's state could not be read: {type(error).__name__}: {error}", flush=True)
        serve(data, args.socket, state, args.listen_fd, args.lock_fd)
        return
    if args.action == 'reload':
        print(json.dumps(reload(data, args.script), ensure_ascii=False))
        return
    if args.action in ('start', 'spotify', 'qtra'):
        result = start(data, args.socket)
        if args.action != 'start':
            result = request(data, args.action)
    else:
        result = request(data, args.action)
    print(json.dumps(result, ensure_ascii=False))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError, ImportError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1)
