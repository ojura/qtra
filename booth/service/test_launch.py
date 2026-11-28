"""Tests of the launcher's check that a recorded process is its own service,
and of its cleanup, without real processes or network."""
from __future__ import annotations

from contextlib import ExitStack
import itertools
import json
from pathlib import Path
import signal
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import launch


class LaunchTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='larics-launch-test-')
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.data = self.root / 'party'
        self.data.mkdir()
        self.proc = self.root / 'proc'
        self.process = self.proc / '12345'
        self.process.mkdir(parents=True)
        (self.process / 'cwd').symlink_to(launch.REPO, target_is_directory=True)
        original_path = Path
        paths = patch.object(launch, 'Path', side_effect=lambda value: self.proc if value == '/proc' else original_path(value))
        paths.start()
        self.addCleanup(paths.stop)

    def test_failed_stage_start_reports_every_module_without_publishing_or_starting_switcher(self):
        record = self.data / 'qtra-host.json'
        record.write_text('{"pid": 12, "socket": "previous.sock"}\n')
        failed = {'pid': 34, 'socket': 'candidate.sock', 'modules': [
            {'path': 'audio.so', 'installed': False, 'error': 'audio device refused'},
            {'path': 'stage.so', 'installed': True, 'id': '9'},
        ]}
        args = SimpleNamespace(port=8787, fullscreen=False, panel=False, release_first=False, build_dir=None)
        with patch.object(launch.subprocess, 'run', return_value=subprocess.CompletedProcess(
                [], 1, json.dumps(failed), '')) as run:
            with self.assertRaises(RuntimeError) as raised:
                launch.start_stage(self.data, args)
        report = json.loads(str(raised.exception).partition('needs attention: ')[2])
        self.assertEqual(report['exitCode'], 1)
        self.assertEqual(report['modules'], failed['modules'])
        self.assertEqual(json.loads(record.read_text())['pid'], 12)
        run.assert_called_once()

    def test_successful_stage_start_publishes_candidate_and_starts_switcher(self):
        good = {'pid': 34, 'socket': 'candidate.sock', 'modules': [{'path': 'stage.so', 'installed': True}]}
        args = SimpleNamespace(port=8787, fullscreen=False, panel=False, release_first=False, build_dir=None)
        with patch.object(launch.subprocess, 'run', side_effect=[
                subprocess.CompletedProcess([], 0, json.dumps(good), ''),
                subprocess.CompletedProcess([], 0, '{"ok": true}', ''),
        ]) as run:
            answer = launch.start_stage(self.data, args)
        self.assertEqual(json.loads((self.data / 'qtra-host.json').read_text()), {'pid': 34, 'socket': 'candidate.sock', 'buildDir': str(launch.default_build_dir())})
        self.assertEqual(answer['windowToggle'], {'ok': True})
        self.assertEqual(run.call_count, 2)
        self.assertEqual(Path(run.call_args_list[1].args[0][1]).name, 'window_toggle.py')
        command = run.call_args_list[0].args[0]
        self.assertEqual(command[command.index('--build-dir') + 1], str(launch.default_build_dir()))

    def test_stage_start_passes_each_explicit_build_to_the_existing_up_command(self):
        for label, pid in (("candidate", 34), ("fallback", 35)):
            with self.subTest(build=label):
                build = self.root / label
                args = SimpleNamespace(port=8787, fullscreen=False, panel=False, release_first=False, build_dir=build)
                result = {'pid': pid, 'socket': f'{label}.sock', 'modules': [{'path': 'stage.so', 'installed': True}]}
                with patch.object(launch.subprocess, 'run', side_effect=[
                        subprocess.CompletedProcess([], 0, json.dumps(result), ''),
                        subprocess.CompletedProcess([], 0, '{}', ''),
                ]) as run:
                    launch.start_stage(self.data, args)
                command = run.call_args_list[0].args[0]
                self.assertEqual(command[command.index('up') + 1], str(launch.MANIFEST))
                self.assertEqual(command[command.index('--build-dir') + 1], str(build))
                self.assertEqual(json.loads((self.data / 'qtra-host.json').read_text()),
                                 {'pid': pid, 'socket': f'{label}.sock', 'buildDir': str(build)})

    def test_release_first_reaches_the_up_command_only_when_asked_for(self):
        for release_first in (False, True):
            with self.subTest(release_first=release_first):
                args = SimpleNamespace(port=8787, fullscreen=False, panel=False, release_first=release_first,
                                       build_dir=None)
                good = {'pid': 34, 'socket': 'candidate.sock', 'modules': [{'path': 'stage.so', 'installed': True}]}
                with patch.object(launch.subprocess, 'run', side_effect=[
                        subprocess.CompletedProcess([], 0, json.dumps(good), ''),
                        subprocess.CompletedProcess([], 0, '{}', ''),
                ]) as run:
                    launch.start_stage(self.data, args)
                command = run.call_args_list[0].args[0]
                self.assertEqual('--release-first' in command, release_first)
                if release_first:
                    self.assertGreater(command.index('--release-first'), command.index('up'))

    def test_a_coordinated_refusal_reports_the_mode_and_how_to_release_first(self):
        # agentctl up keeps the running modules when a changed stage cannot be
        # replaced without releasing it, and says so in each module's mode.
        refused = {'pid': 34, 'socket': 'party.sock', 'modules': [
            {'path': 'agent_snippet_party_stage.so', 'action': 'replaced', 'id': '9', 'installed': False,
             'mode': 'coordinated-refused',
             'note': 'candidate 9 remains loaded but was not installed; Use --release-first for a full reinstall'},
            {'path': 'agent_snippet_party_dance.so', 'action': 'reused', 'id': '7'},
        ]}
        args = SimpleNamespace(port=8787, fullscreen=False, panel=False, release_first=False, build_dir=None)
        with patch.object(launch.subprocess, 'run', return_value=subprocess.CompletedProcess(
                [], 1, json.dumps(refused), '')):
            with self.assertRaises(RuntimeError) as raised:
                launch.start_stage(self.data, args)
        report = json.loads(str(raised.exception).partition('needs attention: ')[2])
        self.assertEqual(report['modules'][0]['mode'], 'coordinated-refused')
        self.assertIn('launch.py start --release-first', report['retry'])
        self.assertFalse((self.data / 'qtra-host.json').exists())

    def test_the_command_line_option_reaches_the_stage_start(self):
        (self.data / 'state.json').write_text('{"requestUrl": "http://127.0.0.1:8787/"}')
        for option, expected in ((), False), (('--release-first',), True):
            with self.subTest(option=option), ExitStack() as context:
                arguments = ['launch.py', 'start', '--data', str(self.data), *option]
                context.enter_context(patch.object(launch.sys, 'argv', arguments))
                context.enter_context(patch.object(launch, 'owned_server', return_value=12345))
                context.enter_context(patch.object(launch, 'answering', return_value={'ok': True}))
                context.enter_context(patch.object(launch, 'health', return_value={'ok': True}))
                context.enter_context(patch('builtins.print'))
                start = context.enter_context(patch.object(launch, 'start_stage', return_value={}))
                launch.main()
                self.assertEqual(start.call_args.args[1].release_first, expected)

    def test_recovery_reuses_last_successful_build_even_after_the_host_is_gone(self):
        first = self.root / 'first'
        fallback = self.root / 'fallback'
        launch.publish_stage(self.data, {'pid': 100, 'socket': 'old.sock'}, first)
        self.assertEqual(launch.stage_build_dir(self.data), first)
        self.assertEqual(launch.stage_build_dir(self.data, fallback), fallback)
        args = SimpleNamespace(port=8787, fullscreen=False, panel=False, release_first=False, build_dir=fallback)
        failed = {'pid': 102, 'socket': 'candidate.sock', 'modules': []}
        with patch.object(launch.subprocess, 'run', return_value=subprocess.CompletedProcess(
                [], 1, json.dumps(failed), '')):
            with self.assertRaises(RuntimeError):
                launch.start_stage(self.data, args)
        self.assertEqual(launch.stage_build_dir(self.data), first)
        args.build_dir = None
        installed = {'pid': 103, 'socket': 'recovered.sock', 'modules': []}
        with patch.object(launch.subprocess, 'run', side_effect=[
                subprocess.CompletedProcess([], 0, json.dumps(installed), ''),
                subprocess.CompletedProcess([], 0, '{}', ''),
        ]) as run:
            launch.start_stage(self.data, args)
        command = run.call_args_list[0].args[0]
        self.assertEqual(command[command.index('--build-dir') + 1], str(first))
        self.assertEqual(json.loads((self.data / 'qtra-host.json').read_text()),
                         {'pid': 103, 'socket': 'recovered.sock', 'buildDir': str(first)})

    def record_process(self, data, port, script=None):
        command = ['python3', str(script or launch.ROOT / 'server.py'), '--data', str(data), '--port', str(port)]
        (self.process / 'cmdline').write_bytes(b'\0'.join(part.encode() for part in command) + b'\0')
        (self.data / 'server.pid').write_text('12345')

    def test_the_service_is_recognised_however_its_script_was_named(self):
        link = self.root / 'linked-service'
        link.symlink_to(launch.ROOT, target_is_directory=True)
        relative = (launch.ROOT / 'server.py').relative_to(launch.REPO)
        for script in (launch.ROOT / 'server.py', relative, link / 'server.py'):
            with self.subTest(script=str(script)):
                self.record_process(self.data, 8787, script)
                self.assertEqual(launch.owned_server(self.data, 8787), 12345)

    def test_start_waits_for_the_service_while_it_reloads_its_code(self):
        # A reload keeps the PID and queues connections, so /health answers
        # only after the next generation accepts them.
        with patch.object(launch, 'health', side_effect=[None, None, {'ok': True}]), \
             patch.object(launch.time, 'monotonic', side_effect=itertools.count()), \
             patch.object(launch.time, 'sleep') as sleep:
            self.assertEqual(launch.answering(8787, 12345), {'ok': True})
        self.assertEqual(sleep.call_count, 2)

    def test_a_service_whose_process_is_gone_is_not_waited_for(self):
        with patch.object(launch, 'health', return_value=None) as health, \
             patch.object(launch.time, 'sleep') as sleep:
            self.assertIsNone(launch.answering(8787, 54321))
        self.assertEqual(health.call_count, 1)
        sleep.assert_not_called()

    def test_another_server_script_is_not_the_service(self):
        other = self.root / 'server.py'
        other.write_text('')
        self.record_process(self.data, 8787, other)
        with patch.object(launch.os, 'kill') as kill:
            with self.assertRaisesRegex(RuntimeError, 'another command'):
                launch.stop_server(self.data, 8787)
        kill.assert_not_called()

    def test_stop_rejects_a_pid_using_another_data_directory(self):
        self.record_process(self.root / 'another-party', 8787)
        with patch.object(launch.os, 'kill') as kill:
            with self.assertRaisesRegex(RuntimeError, 'different state directory'):
                launch.stop_server(self.data, 8787)
        kill.assert_not_called()
        self.assertEqual((self.data / 'server.pid').read_text(), '12345')

    def test_start_rejects_a_recorded_server_on_another_port(self):
        self.record_process(self.data, 8787)
        arguments = ['launch.py', 'start', '--service-only', '--data', str(self.data), '--port', '8788']
        with patch.object(launch.sys, 'argv', arguments), \
             patch.object(launch.subprocess, 'Popen') as spawn, \
             patch.object(launch.os, 'kill') as kill, \
             patch.object(launch, 'health') as health:
            with self.assertRaisesRegex(RuntimeError, 'port 8787.*restart'):
                launch.main()
        spawn.assert_not_called()
        kill.assert_not_called()
        health.assert_not_called()

    def test_failed_start_cleans_only_the_spawned_child_and_matching_pid(self):
        for escalation in (False, True):
            with self.subTest(escalation=escalation), ExitStack() as context:
                child = Mock()
                child.pid = 34567
                child.poll.return_value = None
                if escalation:
                    child.wait.side_effect = [subprocess.TimeoutExpired('fixture', 10),
                                              subprocess.TimeoutExpired('fixture', 5), 0]
                else:
                    child.wait.return_value = 0
                clock = Mock()
                clock.monotonic.side_effect = [0, 11]
                arguments = ['launch.py', 'start', '--service-only', '--data', str(self.data)]
                context.enter_context(patch.object(launch.sys, 'argv', arguments))
                context.enter_context(patch.object(launch, 'owned_server', return_value=None))
                context.enter_context(patch.object(launch, 'health', return_value=None))
                context.enter_context(patch.object(launch, 'time', clock))
                context.enter_context(patch.object(launch.subprocess, 'Popen', return_value=child))
                stage = context.enter_context(patch.object(launch.subprocess, 'run'))
                kill = context.enter_context(patch.object(launch.os, 'kill'))
                with self.assertRaisesRegex(RuntimeError, 'did not start'):
                    launch.main()
                child.send_signal.assert_called_once_with(signal.SIGINT)
                self.assertFalse((self.data / 'server.pid').exists())
                kill.assert_not_called()
                stage.assert_not_called()
                if escalation:
                    child.terminate.assert_called_once_with()
                    child.kill.assert_called_once_with()
                else:
                    child.terminate.assert_not_called()
                    child.kill.assert_not_called()


if __name__ == '__main__':
    unittest.main()
