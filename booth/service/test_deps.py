"""Test where the booth's dependencies are found, from a main checkout and from
a worktree."""
from __future__ import annotations

import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import deps


class DependencyLocation(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='booth-deps-test-')
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.main = self.root / 'clone'
        (self.main / '.git' / 'worktrees' / 'side').mkdir(parents=True)
        self.side = self.root / 'side'
        self.side.mkdir()
        self.gitdir = self.main / '.git' / 'worktrees' / 'side'
        (self.side / '.git').write_text(f'gitdir: {self.gitdir}\n')
        (self.gitdir / 'commondir').write_text('../..\n')
        environment = patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        os.environ.pop('BOOTH_PYTHON_DEPS', None)

    def test_a_main_checkout_and_its_worktrees_share_one_folder(self):
        self.assertEqual(deps.main_checkout(self.main), self.main)
        self.assertEqual(deps.main_checkout(self.side), self.main.resolve())
        (self.gitdir / 'commondir').write_text(str(self.main / '.git'))
        self.assertEqual(deps.main_checkout(self.side), self.main.resolve())
        with patch.object(deps, 'REPO', self.side):
            self.assertEqual(deps.python_folder(), self.main.resolve() / 'build' / 'party-deps')
            self.assertEqual(deps.audio_tool('espeak-ng'),
                             self.main.resolve() / 'build' / 'party-audio-deps' / 'usr' / 'bin' / 'espeak-ng')

    def test_a_checkout_git_files_do_not_describe_is_its_own_main_checkout(self):
        plain = self.root / 'plain'
        plain.mkdir()
        self.assertEqual(deps.main_checkout(plain), plain)
        (self.gitdir / 'commondir').unlink()
        self.assertEqual(deps.main_checkout(self.side), self.side)
        (self.side / '.git').write_text('not a git file')
        self.assertEqual(deps.main_checkout(self.side), self.side)

    def test_finding_the_folder_runs_no_process(self):
        with patch('subprocess.run') as run, patch('subprocess.Popen') as popen, patch.object(deps, 'REPO', self.side):
            deps.python_folder()
            deps.audio_tool('espeak-ng')
        run.assert_not_called()
        popen.assert_not_called()

    def test_a_named_folder_takes_precedence(self):
        os.environ['BOOTH_PYTHON_DEPS'] = str(self.root / 'elsewhere')
        self.assertEqual(deps.python_folder(), self.root / 'elsewhere')

    def test_the_voice_folder_is_its_own_and_alone_on_the_edge_tts_path(self):
        os.environ.pop('BOOTH_VOICE_DEPS', None)
        with patch.object(deps, 'REPO', self.side):
            self.assertEqual(deps.voice_folder(), self.main.resolve() / 'build' / 'party-voice-deps')
        os.environ['BOOTH_VOICE_DEPS'] = voice = str(self.root / 'voice')
        os.environ['BOOTH_PYTHON_DEPS'] = str(self.root / 'packages')
        env = deps.voice_environment({'PYTHONPATH': str(self.root / 'packages'), 'KEEP': '1'})
        self.assertEqual((env['PYTHONPATH'], env['KEEP']), (voice, '1'))
        (self.root / 'voice' / 'edge_tts').mkdir(parents=True)
        (self.root / 'voice' / 'edge_tts' / '__init__.py').write_text('')
        self.assertTrue(deps.has_package('edge_tts', deps.voice_folder()))
        self.assertFalse(deps.has_package('edge_tts'))

    def test_a_child_environment_starts_its_import_path_with_the_folder_once(self):
        os.environ['BOOTH_PYTHON_DEPS'] = folder = str(self.root / 'packages')
        env = deps.environment({'PYTHONPATH': os.pathsep.join(['/other', folder]), 'KEEP': '1'})
        self.assertEqual(env['PYTHONPATH'], os.pathsep.join([folder, '/other']))
        self.assertEqual(env['KEEP'], '1')
        self.assertEqual(deps.environment({})['PYTHONPATH'], folder)


if __name__ == '__main__':
    unittest.main()
