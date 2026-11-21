"""Real Ctrl+Tab grabs and native draft restoration on an isolated X display."""
from __future__ import annotations

import os
import contextlib
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

import test_stage as stage_test

sys.path.insert(0, str(stage_test.ROOT / 'booth' / 'service'))
import deps
deps.use()
from Xlib import X, Xatom, XK, display, error, protocol
import window_toggle


class WindowManager:
    """Honor the two EWMH messages used by the real helper on private Xvfb."""
    def __init__(self, name):
        self.display = display.Display(name)
        self.root = self.display.screen().root
        self.stopped = threading.Event()
        self.root.change_attributes(event_mask=X.SubstructureNotifyMask | X.SubstructureRedirectMask)
        self.support = self.root.create_window(0, 0, 1, 1, 0, X.CopyFromParent)
        self.support.set_wm_name('Private qtra window manager')
        self.support.change_property(self.display.intern_atom('_NET_WM_NAME'), self.display.intern_atom('UTF8_STRING'),
                                     8, b'Private qtra window manager')
        check = self.display.intern_atom('_NET_SUPPORTING_WM_CHECK')
        self.root.change_property(check, Xatom.WINDOW, 32, [self.support.id])
        self.support.change_property(check, Xatom.WINDOW, 32, [self.support.id])
        self.root.change_property(self.display.intern_atom('_NET_SUPPORTED'), Xatom.ATOM, 32,
                                  [self.display.intern_atom(name) for name in ('_NET_WM_STATE', '_NET_WM_STATE_FULLSCREEN', '_NET_ACTIVE_WINDOW')])
        self.display.sync()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while not self.stopped.is_set():
            if not self.display.pending_events():
                select.select([self.display.fileno()], [], [], .05)
                continue
            event = self.display.next_event()
            if event.type == X.MapRequest:
                event.window.map(); self.display.flush()
                continue
            if event.type == X.ConfigureRequest:
                fields = ((X.CWX, 'x'), (X.CWY, 'y'), (X.CWWidth, 'width'), (X.CWHeight, 'height'),
                          (X.CWBorderWidth, 'border_width'), (X.CWSibling, 'sibling'), (X.CWStackMode, 'stack_mode'))
                event.window.configure(**{name: getattr(event, name) for mask, name in fields if event.value_mask & mask})
                self.display.flush()
                continue
            if event.type != X.ClientMessage:
                continue
            try:
                name = self.display.get_atom_name(event.client_type)
                if name == '_NET_WM_STATE':
                    action, first, second, *_ = event.data[1]
                    prop = event.window.get_full_property(event.client_type, Xatom.ATOM)
                    states = set(prop.value if prop is not None else [])
                    for atom in (first, second):
                        if not atom:
                            continue
                        if action == 1 or (action == 2 and atom not in states):
                            states.add(atom)
                        else:
                            states.discard(atom)
                    event.window.change_property(event.client_type, Xatom.ATOM, 32, sorted(states))
                elif name == '_NET_ACTIVE_WINDOW':
                    event.window.map()
                    event.window.configure(stack_mode=X.Above)
                    event.window.set_input_focus(X.RevertToParent, X.CurrentTime)
                    take_focus = self.display.intern_atom('WM_TAKE_FOCUS')
                    if take_focus in event.window.get_wm_protocols():
                        event.window.send_event(protocol.event.ClientMessage(window=event.window,
                            client_type=self.display.intern_atom('WM_PROTOCOLS'),
                            data=(32, [take_focus, event.data[1][1], 0, 0, 0])))
                    self.root.change_property(event.client_type, Xatom.WINDOW, 32, [event.window.id])
                self.display.sync()
            except error.XError:
                pass

    def close(self):
        self.stopped.set(); self.thread.join(2)
        self.display.close()


# The helper's code from before it could reload (tools/party_dj/window_toggle.py),
# as the live helper that `adopt` moves onto the current code runs it.
BEFORE_RELOAD = 'd214982'


@unittest.skipUnless(stage_test.can_draw(), 'a private display is required')
class WindowToggle(unittest.TestCase):
    def setUp(self):
        self.assertNotEqual(os.environ.get('RUNTIME_AGENT_TEST_DISPLAY'), 'host',
                            'window shortcut fixtures require an owned private display')
        inherited_display = os.environ.get('DISPLAY')
        self.native = stage_test.PartyStage()
        self.addCleanup(self.native.doCleanups)
        class PreparedDisplay(stage_test.OwnDisplay):
            def start(self):
                return self.number or super().start()
        prepared = PreparedDisplay()
        self.assertIsNotNone(prepared.start())
        self.native.addCleanup(prepared.stop)
        self.assertIsNotNone(prepared.server, 'the display must belong to this fixture')
        self.assertIsNone(prepared.server.poll(), 'the owned display exited')
        self.assertNotEqual(prepared.number, inherited_display, 'the fixture must not use the inherited desktop')
        self.manager = WindowManager(prepared.number)
        self.addCleanup(self.manager.close)
        with patch.object(stage_test, 'OwnDisplay', return_value=prepared):
            self.native.setUp()
        self.assertEqual(self.native.environment['DISPLAY'], prepared.number)
        self.assertEqual(self.native.environment['QT_QPA_PLATFORM'], 'xcb')
        self.assertNotIn('WAYLAND_DISPLAY', self.native.environment)
        self.assertNotEqual(self.native.server.server_port, 8787)
        self.assertEqual(self.native.client.request('hello', {})['pid'], self.native.process.pid)
        self.x = display.Display(self.native.environment['DISPLAY'])
        self.addCleanup(self.x.close)
        self.root = self.x.screen().root
        self.windows = []
        self.spotify = self.window('Spotify')
        self.other = self.window('Unrelated test editor')
        self.data = self.native.folder / 'window-toggle'
        self.data.mkdir()
        self.socket = self.native.folder / 'agent.sock'
        self.log = (self.data / 'test.log').open('w+')
        self.addCleanup(self.log.close)
        script = stage_test.ROOT / 'booth/service/window_toggle.py'
        self.process = subprocess.Popen([sys.executable, str(script), 'serve', '--data', str(self.data), '--socket', str(self.socket)],
                                        env=self.native.environment, stdout=self.log, stderr=self.log)
        self.addCleanup(self.stop)
        config = {'program': sys.executable, 'script': str(script), 'socket': str(self.socket), 'data': str(self.data)}
        self.native.run_stage(stateFile=str(self.native.state_file), windowToggle=config, fullscreen=True)
        self.eventually(lambda: self.status().get('windows') == [self.spotify.id], 'the Spotify-only grab did not appear')

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(3)
            except subprocess.TimeoutExpired:
                self.process.kill(); self.process.wait()

    def window(self, title):
        window = self.root.create_window(10, 10, 700, 500, 0, X.CopyFromParent,
                                         event_mask=X.KeyPressMask | X.KeyReleaseMask)
        window.set_wm_name(title)
        window.set_wm_class(title.lower(), title)
        window.change_property(self.x.intern_atom('_NET_WM_PID'), Xatom.CARDINAL, 32, [os.getpid()])
        window.change_property(self.x.intern_atom('WM_STATE'), self.x.intern_atom('WM_STATE'), 32, [1, 0])
        window.map(); self.windows.append(window)
        self.root.change_property(self.x.intern_atom('_NET_CLIENT_LIST'), Xatom.WINDOW, 32, [item.id for item in self.windows])
        self.x.sync()
        return window

    def status(self):
        try:
            return window_toggle.request(self.data, 'status')
        except (OSError, ValueError, RuntimeError):
            return {}

    def eventually(self, check, message, seconds=6):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                self.log.seek(0)
                self.fail('helper exited: ' + self.log.read())
            if check():
                return
            time.sleep(.04)
        self.fail(message + ': ' + str(self.status()))

    def native_property(self, name, object_name='mainWindow'):
        return self.native.client.request('object.get', {'objectName': object_name, 'property': name})

    def native_focused(self):
        focused = self.x.get_input_focus().focus
        for unused in range(12):
            if not hasattr(focused, 'id') or focused.id == self.root.id:
                return False
            prop = focused.get_full_property(self.x.intern_atom('_NET_WM_PID'), Xatom.CARDINAL)
            if prop is not None and list(prop.value) == [self.native.process.pid]:
                return True
            focused = focused.query_tree().parent
        return False

    def key(self, window, key):
        subprocess.run(['xdotool', 'windowfocus', str(window.id), 'key', '--clearmodifiers', key],
                       env=self.native.environment, check=True)

    def received_tab(self, window):
        return self.received_key(window, 'Tab')

    def received_key(self, window, key):
        received = False
        while self.x.pending_events():
            event = self.x.next_event()
            received |= event.type == X.KeyPress and event.window.id == window.id and event.detail == self.x.keysym_to_keycode(XK.string_to_keysym(key))
        return received

    def is_fullscreen(self, window):
        value = window.get_full_property(self.x.intern_atom('_NET_WM_STATE'), Xatom.ATOM)
        return value is not None and self.x.intern_atom('_NET_WM_STATE_FULLSCREEN') in value.value

    def round_trip(self, label):
        self.native.key('ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') is False, f'{label}: Ctrl+Tab did not switch to Spotify')
        self.key(self.spotify, 'ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') and self.native_focused(), f'{label}: Ctrl+Tab did not return to qtra')

    def test_a_reload_keeps_the_helper_its_lock_and_its_shortcuts(self):
        script = stage_test.ROOT / 'booth/service/window_toggle.py'
        before = self.status()
        self.assertEqual((before['pid'], before['generation'], before['reloadError']), (self.process.pid, 1, None))
        result = window_toggle.reload(self.data)
        self.assertEqual((result['pid'], result['generation'], result['previousGeneration']), (self.process.pid, 2, 1))
        self.assertIsNone(self.process.poll())
        # The grabs left with the old X connection; the next generation makes them again.
        self.eventually(lambda: self.status().get('windows') == [self.spotify.id], 'the next generation did not grab Ctrl+Tab')
        self.eventually(lambda: self.status().get('fullscreenWindows') == [self.spotify.id], 'the next generation did not grab F11')
        for leftover in ('window-toggle-handover.pickle', 'window-toggle-handover.check'):
            self.assertFalse((self.data / leftover).exists(), leftover)
        # The lock stayed with the process, so a second helper leaves at once.
        second = subprocess.run([sys.executable, str(script), 'serve', '--data', str(self.data), '--socket', str(self.socket)],
                                env=self.native.environment, capture_output=True, text=True, timeout=10)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertEqual(self.status()['pid'], self.process.pid)
        self.round_trip('after the reload')
        # Code that cannot take the state over is refused, and the helper keeps its own.
        broken = self.native.folder / 'broken_toggle.py'
        broken.write_text('raise SystemExit("refuses on purpose")\n')
        with self.assertRaisesRegex(RuntimeError, 'cannot take over the window switcher: refuses on purpose'):
            window_toggle.reload(self.data, broken)
        self.assertEqual((self.status()['generation'], self.status()['pid']), (2, self.process.pid))
        self.assertEqual(window_toggle.reload(self.data)['generation'], 3)
        self.round_trip('after the second reload')

    @unittest.skipUnless(shutil.which('gdb'), 'gdb is required')
    def test_a_helper_from_before_the_reload_code_is_adopted_in_place(self):
        old = subprocess.run(['git', '-C', str(stage_test.ROOT), 'show', f'{BEFORE_RELOAD}:tools/party_dj/window_toggle.py'],
                             capture_output=True, text=True)
        if old.returncode:
            self.skipTest(f'the helper of {BEFORE_RELOAD} is not in this clone: {old.stderr.strip()}')
        window_toggle.request(self.data, 'stop')
        self.process.wait(5)
        # The old helper in a tree laid out as it was then: tools/party_dj beside
        # the tools it imports, and build/party-deps.
        tree = self.native.folder / 'before-reload'
        tools = tree / 'tools'
        (tools / 'party_dj').mkdir(parents=True)
        for item in (stage_test.ROOT / 'tools').glob('*.py'):
            (tools / item.name).symlink_to(item)
        (tools / 'party_dj' / 'window_toggle.py').write_text(old.stdout)
        (tree / 'build').mkdir()
        (tree / 'build' / 'party-deps').symlink_to(deps.python_folder())
        # ptracer_any lets this test's gdb attach, as --via does for the live helper.
        self.process = subprocess.Popen([sys.executable, str(stage_test.ROOT / 'tools/ptracer_any.py'), sys.executable,
                                         str(tools / 'party_dj' / 'window_toggle.py'), 'serve', '--data', str(self.data),
                                         '--socket', str(self.socket)], env=self.native.environment, stdout=self.log, stderr=self.log)
        self.eventually(lambda: self.status().get('pid') == self.process.pid and self.status().get('windows') == [self.spotify.id],
                        'the helper from before the reload code did not grab Ctrl+Tab')
        self.assertNotIn('generation', self.status())
        result = window_toggle.adopt(self.data, self.process.pid)
        self.assertEqual((result['pid'], result['generation']), (self.process.pid, 2))
        command = Path(f'/proc/{self.process.pid}/cmdline').read_bytes().split(b'\0')
        self.assertIn(str(stage_test.ROOT / 'booth/service/window_toggle.py').encode(), command)
        self.eventually(lambda: self.status().get('windows') == [self.spotify.id], 'the adopted helper did not grab Ctrl+Tab')
        self.round_trip('after the adoption')
        # From there it reloads like any generation.
        self.assertEqual(window_toggle.reload(self.data)['generation'], 3)
        self.round_trip('after a reload of the adopted helper')

    def test_f11_toggles_only_spotify_and_releases_with_its_owner(self):
        draft = {'text': 'Private F11 fixture only.', 'cursor': 8, 'anchor': 2}
        self.native.run_stage(composerDraft=draft)
        saved = self.native.run_stage(getComposerDraft=True)['composerDraft']
        self.eventually(lambda: self.status().get('fullscreenWindows') == [self.spotify.id], 'Spotify F11 was not bound')
        self.native.key('ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') is False, 'Ctrl+Tab did not switch to Spotify')
        self.assertTrue(self.is_fullscreen(self.spotify))
        self.key(self.spotify, 'F11')
        self.eventually(lambda: not self.is_fullscreen(self.spotify), 'F11 did not leave Spotify fullscreen')
        self.assertFalse(self.native_property('visible'))
        self.assertEqual(self.x.get_input_focus().focus.id, self.spotify.id)
        self.key(self.spotify, 'F11')
        self.eventually(lambda: self.is_fullscreen(self.spotify), 'F11 did not restore Spotify fullscreen')
        self.key(self.spotify, 'shift+F11')
        self.eventually(lambda: self.received_key(self.spotify, 'F11'), 'modified F11 was captured')
        self.assertTrue(self.is_fullscreen(self.spotify))
        self.key(self.other, 'F11')
        self.eventually(lambda: self.received_key(self.other, 'F11'), 'an unrelated app lost F11')
        self.assertTrue(self.is_fullscreen(self.spotify))
        self.assertFalse(self.is_fullscreen(self.other))

        missing = self.socket.with_suffix('.away')
        self.socket.rename(missing)
        try:
            self.eventually(lambda: self.status().get('fullscreenWindows') == [], 'missing qtra retained F11')
            self.key(self.spotify, 'F11')
            self.eventually(lambda: self.received_key(self.spotify, 'F11'), 'ownerless F11 was swallowed')
            self.assertTrue(self.is_fullscreen(self.spotify))
        finally:
            missing.rename(self.socket)
        self.eventually(lambda: self.status().get('fullscreenWindows') == [self.spotify.id], 'F11 did not recover with qtra')
        self.key(self.spotify, 'ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') and self.native_focused(), 'Ctrl+Tab changed after F11')
        self.assertEqual(self.native.run_stage(getComposerDraft=True)['composerDraft'], saved)
        self.assertFalse(self.native.server.posts)
        self.assertFalse(self.native.server.requests)
        window_toggle.request(self.data, 'stop')
        self.process.wait(3)
        self.key(self.spotify, 'F11')
        self.native.eventually(lambda: self.received_key(self.spotify, 'F11'), 'stopping the helper retained F11')

    def test_ctrl_tab_round_trip_scope_relaunch_and_release(self):
        draft = {'text': 'Ne šalji ovu poruku.\nSamo promijeni prikaz.', 'cursor': 12, 'anchor': 5}
        self.native.run_stage(composerDraft=draft)
        saved = self.native.run_stage(getComposerDraft=True)['composerDraft']
        self.native.key('ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') is False, 'native Ctrl+Tab did not switch away')
        self.assertIn(self.x.intern_atom('_NET_WM_STATE_FULLSCREEN'),
                      self.spotify.get_full_property(self.x.intern_atom('_NET_WM_STATE'), Xatom.ATOM).value)
        self.key(self.spotify, 'ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') and self.native_focused(), 'Spotify Ctrl+Tab did not return focus to qtra')
        self.assertTrue(self.native_property('fullScreen'))
        self.assertEqual(self.native.run_stage(getComposerDraft=True)['composerDraft'], saved)
        subprocess.run(['xdotool', 'type', '--clearmodifiers', '--delay', '0', 'X'], env=self.native.environment, check=True)
        self.eventually(lambda: self.native.composer_text() == saved['text'][:5] + 'X' + saved['text'][12:],
                        'real typing did not reach the restored composer')
        self.native.run_stage(composerDraft=saved)
        self.assertFalse(self.native.server.posts)
        self.assertFalse(self.native.server.requests)

        for key in ('Tab', 'ctrl+Tab'):
            self.key(self.other, key)
            self.eventually(lambda: self.received_tab(self.other), f'an unrelated application lost {key}')
            self.assertEqual(self.x.get_input_focus().focus.id, self.other.id)
        # Only Ctrl+Tab is grabbed, so Spotify keeps plain and Shift+Tab.
        for key in ('Tab', 'shift+Tab'):
            self.key(self.spotify, key)
            self.eventually(lambda: self.received_tab(self.spotify), f'{key} was captured in Spotify')
            self.assertEqual(self.x.get_input_focus().focus.id, self.spotify.id)
            self.assertFalse(self.native_focused(), f'{key} returned to qtra')
        self.key(self.spotify, 'ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') and self.native_focused(), 'Spotify Ctrl+Tab did not return again')

        missing = self.socket.with_suffix('.away')
        self.socket.rename(missing)
        try:
            self.eventually(lambda: self.status().get('windows') == [], 'an unavailable qtra owner retained Ctrl+Tab')
            self.key(self.spotify, 'ctrl+Tab')
            self.eventually(lambda: self.received_tab(self.spotify), 'Ctrl+Tab was swallowed while qtra was unavailable')
        finally:
            missing.rename(self.socket)
        self.eventually(lambda: self.status().get('windows') == [self.spotify.id], 'the qtra owner recovery did not rebind Ctrl+Tab')
        self.native.run_stage(restore=True)
        self.eventually(lambda: self.status().get('windows') == [], 'releasing the native return action retained Ctrl+Tab')
        self.native.run_stage(stateFile=str(self.native.state_file), composerDraft=saved, fullscreen=True)
        self.eventually(lambda: self.status().get('windows') == [self.spotify.id], 'reloading the native stage did not restore the binding')
        # A reloaded stage is a new desk with its own composerId; its draft content must survive.
        kept = {key: saved[key] for key in ('text', 'cursor', 'anchor', 'query', 'queryCursor', 'queryAnchor', 'selectedTrack')}

        old = self.spotify.id
        self.windows.remove(self.spotify); self.spotify.destroy(); self.x.sync()
        self.root.change_property(self.x.intern_atom('_NET_CLIENT_LIST'), Xatom.WINDOW, 32, [item.id for item in self.windows]); self.x.sync()
        self.eventually(lambda: old not in self.status().get('windows', []), 'the destroyed Spotify grab remained')
        self.native.key('ctrl+Tab')
        self.eventually(lambda: bool(self.native.run_stage()['windowToggleError']), 'missing Spotify did not report an error')
        self.assertTrue(self.native_property('visible'))
        self.assertEqual(self.native.editor_draft(), kept)
        self.spotify = self.window('Spotify')
        self.eventually(lambda: self.status().get('windows') == [self.spotify.id], 'a relaunched Spotify window was not discovered')
        self.native.key('ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') is False, 'Ctrl+Tab did not reach the replacement Spotify window')
        self.key(self.spotify, 'ctrl+Tab')
        self.eventually(lambda: self.native_property('visible') and self.native_focused(), 'return from replacement Spotify failed')
        self.assertEqual(self.native.editor_draft(), kept)
        subprocess.run(['xdotool', 'key', '--clearmodifiers', 'ctrl+Tab'], env=self.native.environment, check=True)
        self.eventually(lambda: self.native_property('visible') is False, 'Ctrl+Tab after returning required another focus action')
        subprocess.run(['xdotool', 'key', '--clearmodifiers', 'ctrl+Tab'], env=self.native.environment, check=True)
        self.eventually(lambda: self.native_property('visible') and self.native_focused(), 'the second focus-preserving round trip failed')
        self.assertEqual(window_toggle.start(self.data, self.socket)['pid'], self.process.pid, 'start spawned a duplicate helper')
        window_toggle.request(self.data, 'stop')
        self.process.wait(3)
        self.key(self.spotify, 'ctrl+Tab')
        deadline = time.monotonic() + 2
        while not self.received_tab(self.spotify):
            if time.monotonic() >= deadline:
                self.fail('stopping the helper did not release Ctrl+Tab')
            time.sleep(.03)
        self.assertFalse((self.data / 'window-toggle.sock').exists())


class WindowToggleKeys(unittest.TestCase):
    """Pure key/grab fixtures; Desktop.__init__ and all native connections stay unused."""
    def make_desktop(self):
        desktop = window_toggle.Desktop.__new__(window_toggle.Desktop)
        desktop.X = SimpleNamespace(KeyPress=2, GrabModeAsync=1, ControlMask=4)
        desktop.display = Mock()
        desktop.agent_socket = '/private-fixture-only.sock'
        desktop.tab, desktop.f11 = 23, 95
        desktop.modifiers = [0, 2, 16, 18]
        desktop.bound, desktop.fullscreen_bound = {}, {}
        desktop.last_error = ''
        desktop.native = Mock(side_effect=AssertionError('F11 must not invoke a native action'))
        desktop.to_qtra = Mock()
        return desktop

    def ready_client(self):
        client = Mock()
        client.request.side_effect = lambda method, body: (
            {'name': window_toggle.host_name(), 'uid': os.getuid()} if method == 'hello' else True)
        return client

    def test_f11_conflict_does_not_remove_ctrl_tab_and_can_recover_independently(self):
        desktop, window = self.make_desktop(), Mock(id=17)
        desktop.spotify_windows = Mock(return_value={17: window})
        conflict = [True]
        def grab(key, modifier, *unused, onerror):
            if key == desktop.f11 and conflict[0]:
                onerror('owned by another client')
        window.grab_key.side_effect = grab
        with patch.object(window_toggle, 'AgentClient', return_value=contextlib.nullcontext(self.ready_client())):
            desktop.refresh()
            self.assertEqual(desktop.bound, {17: window})
            self.assertEqual(desktop.fullscreen_bound, {})
            self.assertIn('F11', desktop.last_error)
            self.assertEqual({call.args[0] for call in window.ungrab_key.call_args_list}, {desktop.f11})
            conflict[0] = False
            desktop.refresh()
        self.assertEqual(desktop.fullscreen_bound, {17: window})
        self.assertEqual(desktop.last_error, '')
        tab_calls = [call for call in window.grab_key.call_args_list if call.args[0] == desktop.tab]
        self.assertEqual([call.args[1] for call in tab_calls], [4 | modifier for modifier in desktop.modifiers])
        self.assertTrue(all(call.args[1] in desktop.modifiers for call in window.grab_key.call_args_list
                            if call.args[0] == desktop.f11))

    def test_f11_changes_only_the_focused_bound_window_and_keeps_ctrl_tab_dispatch(self):
        desktop, window = self.make_desktop(), Mock(id=17)
        desktop.bound = desktop.fullscreen_bound = {17: window}
        desktop.focus_is = Mock(return_value=True)
        desktop.atom = Mock(return_value=99)
        states = set()
        desktop.property = Mock(side_effect=lambda *unused: list(states))
        def message(target, name, values):
            self.assertIs(target, window)
            self.assertEqual((name, values), ('_NET_WM_STATE', [2, 99, 0, 2, 0]))
            states.symmetric_difference_update({99})
        desktop.message = Mock(side_effect=message)
        event = SimpleNamespace(type=2, detail=desktop.f11, window=window)
        desktop.key(event)
        self.assertEqual(states, {99})
        desktop.key(event)
        self.assertEqual(states, set())
        self.assertEqual(desktop.message.call_count, 2)
        desktop.key(SimpleNamespace(type=3, detail=desktop.f11, window=window))
        desktop.key(SimpleNamespace(type=2, detail=desktop.f11, window=Mock(id=18)))
        desktop.focus_is.return_value = False
        desktop.key(event)
        self.assertEqual(desktop.message.call_count, 2)
        desktop.key(SimpleNamespace(type=2, detail=desktop.tab, state=0, window=window))
        desktop.to_qtra.assert_not_called()
        desktop.key(SimpleNamespace(type=2, detail=desktop.tab, state=4 | 16, window=window))
        desktop.to_qtra.assert_called_once_with()
        desktop.native.assert_not_called()

    def test_owner_or_window_loss_releases_both_shortcuts(self):
        for owner_present in (False, True):
            with self.subTest(owner_present=owner_present):
                desktop, window = self.make_desktop(), Mock(id=17)
                desktop.bound, desktop.fullscreen_bound = {17: window}, {17: window}
                desktop.spotify_windows = Mock(return_value={})
                client = self.ready_client()
                if not owner_present:
                    client.request.side_effect = OSError('Owner unavailable')
                with patch.object(window_toggle, 'AgentClient', return_value=contextlib.nullcontext(client)):
                    desktop.refresh()
                self.assertEqual(desktop.bound, {})
                self.assertEqual(desktop.fullscreen_bound, {})
                self.assertEqual({(call.args[0], call.args[1]) for call in window.ungrab_key.call_args_list},
                                 {(desktop.tab, 4 | modifier) for modifier in desktop.modifiers}
                                 | {(desktop.f11, modifier) for modifier in desktop.modifiers})
                if not owner_present:
                    desktop.spotify_windows.assert_not_called()

    def test_close_releases_both_shortcuts_without_native_actions(self):
        desktop, window = self.make_desktop(), Mock(id=17)
        desktop.bound, desktop.fullscreen_bound = {17: window}, {17: window}
        desktop.close()
        self.assertEqual({(call.args[0], call.args[1]) for call in window.ungrab_key.call_args_list},
                         {(desktop.tab, 4 | modifier) for modifier in desktop.modifiers}
                         | {(desktop.f11, modifier) for modifier in desktop.modifiers})
        desktop.display.close.assert_called_once_with()
        desktop.native.assert_not_called()

    def test_refused_fullscreen_is_reported_after_one_message(self):
        desktop, window = self.make_desktop(), Mock(id=17)
        desktop.atom = Mock(return_value=99)
        desktop.property = Mock(return_value=[])
        desktop.message = Mock()
        with patch.object(window_toggle.time, 'monotonic', side_effect=[0, 3]):
            with self.assertRaisesRegex(RuntimeError, 'Spotify'):
                desktop.toggle_fullscreen(window)
        desktop.message.assert_called_once_with(window, '_NET_WM_STATE', [2, 99, 0, 2, 0])
        desktop.native.assert_not_called()


class WindowToggleOwnership(unittest.TestCase):
    def test_post_spawn_status_rejects_a_different_owner(self):
        with tempfile.TemporaryDirectory(prefix='qtra-toggle-owner-') as directory:
            data = Path(directory)
            child = Mock()
            with patch.object(window_toggle, 'request', side_effect=[ConnectionRefusedError(), {'ok': True, 'agentSocket': '/other.sock'}]), \
                 patch.object(window_toggle.subprocess, 'Popen', return_value=child):
                with self.assertRaisesRegex(RuntimeError, 'different qtra socket'):
                    window_toggle.start(data, Path('/expected.sock'))

    def test_same_owner_starter_waits_for_the_lock_winner(self):
        with tempfile.TemporaryDirectory(prefix='qtra-toggle-owner-') as directory:
            data = Path(directory)
            child = Mock()
            child.poll.return_value = 0
            ready = {'ok': True, 'agentSocket': '/expected.sock', 'pid': 123}
            with patch.object(window_toggle, 'request', side_effect=[ConnectionRefusedError(), ConnectionRefusedError(), ready]), \
                 patch.object(window_toggle.subprocess, 'Popen', return_value=child):
                self.assertEqual(window_toggle.start(data, Path('/expected.sock')), ready)


if __name__ == '__main__':
    unittest.main()
