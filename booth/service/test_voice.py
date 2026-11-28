"""Tests of the Croatian voice with real processes: a fake edge_tts package in
a private dependency folder, real ffmpeg and, for the fallback, espeak-ng. The
fake package answers like Microsoft's service or fails like the network does,
so the tests do not send data off the machine."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch
import wave

from speech import ESPEAK_VOICE, NEURAL_VOICE, CroatianVoice

STAND_IN = r'''
import argparse, json, math, os, struct, sys, wave
parser = argparse.ArgumentParser()
parser.add_argument('--voice')
parser.add_argument('--file')
parser.add_argument('--write-media')
args = parser.parse_args()
text = sys.stdin.read() if args.file == '-' else open(args.file).read()
with open(os.environ['STAND_IN_RECORD'], 'a') as record:
    record.write(json.dumps({'voice': args.voice, 'text': text}) + '\n')
if os.environ.get('STAND_IN_FAILS'):
    print('aiohttp.client_exceptions.ClientConnectorError: Cannot connect to host speech.platform.bing.com:443',
          file=sys.stderr)
    sys.exit(1)
seconds = float(os.environ.get('STAND_IN_SECONDS_PER_WORD', '.3')) * len(text.split())
rate = 24000
with wave.open(args.write_media, 'wb') as media:
    media.setnchannels(1)
    media.setsampwidth(2)
    media.setframerate(rate)
    media.writeframes(b''.join(struct.pack('<h', int(8000 * math.sin(2 * math.pi * 220 * i / rate)))
                               for i in range(int(seconds * rate))))
'''


@unittest.skipUnless(shutil.which('ffmpeg'), 'the voice needs ffmpeg')
class CroatianVoiceProcesses(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='booth-voice-test-')
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        package = self.root / 'deps' / 'edge_tts'
        package.mkdir(parents=True)
        (package / '__init__.py').write_text('')
        (package / '__main__.py').write_text(STAND_IN)
        self.record = self.root / 'record.jsonl'
        environment = patch.dict(os.environ, {'BOOTH_VOICE_DEPS': str(self.root / 'deps'),
                                              'STAND_IN_RECORD': str(self.record)})
        environment.start()
        self.addCleanup(environment.stop)
        self.voice = CroatianVoice(self.root / 'speech')

    def requests(self):
        return [json.loads(line) for line in self.record.read_text().splitlines()]

    def check_wave(self, prepared):
        with wave.open(str(prepared.path)) as audio:
            self.assertEqual((audio.getframerate(), audio.getnchannels(), audio.getsampwidth()), (48000, 1, 2))
            self.assertAlmostEqual(audio.getnframes() / 48000, prepared.seconds, places=3)
        self.assertTrue(0 < prepared.seconds <= 12)

    def test_the_neural_voice_speaks_a_line(self):
        self.assertEqual(self.voice.voices[0], NEURAL_VOICE)
        prepared = self.voice.prepare('Antonio, ovaj refren je za tebe.')
        self.addCleanup(prepared.close)
        self.assertEqual((prepared.voice, prepared.fallback), (NEURAL_VOICE, None))
        self.check_wave(prepared)
        self.assertEqual(self.requests(), [{'voice': NEURAL_VOICE, 'text': 'Antonio, ovaj refren je za tebe.'}])

    def test_a_line_too_long_for_twelve_seconds_is_shortened_and_spoken_again(self):
        os.environ['STAND_IN_SECONDS_PER_WORD'] = '1.5'
        text = 'Ovo je jedna vrlo duga posveta koja ne stane u kratki predah.'
        prepared = self.voice.prepare(text)
        self.addCleanup(prepared.close)
        self.assertEqual(prepared.voice, NEURAL_VOICE)
        self.check_wave(prepared)
        spoken = [request['text'] for request in self.requests()]
        self.assertGreater(len(spoken), 1)
        self.assertEqual(spoken[0], text)
        self.assertLessEqual(len(spoken[-1].split()) * 1.5, 11.5)

    def test_espeak_speaks_when_the_service_cannot_be_reached(self):
        if not self.voice.command:
            self.skipTest('espeak-ng is not installed')
        os.environ['STAND_IN_FAILS'] = '1'
        prepared = self.voice.prepare('Antonio, ovaj refren je za tebe.')
        self.addCleanup(prepared.close)
        self.assertEqual(prepared.voice, ESPEAK_VOICE)
        self.assertIn('Cannot connect to host', prepared.fallback)
        self.check_wave(prepared)
        self.assertEqual(len(self.requests()), 1)

    def test_edge_tts_imports_only_from_the_voice_folder(self):
        # The fake edge_tts writes the PYTHONPATH of its process to the file in
        # STAND_IN_RECORD.
        (self.root / 'deps' / 'edge_tts' / '__main__.py').write_text(
            'import json, os, sys\n'
            'open(os.environ["STAND_IN_RECORD"], "w").write(json.dumps(os.environ.get("PYTHONPATH")))\n'
            'sys.exit(1)\n')
        os.environ['PYTHONPATH'] = os.pathsep.join(['/service/packages', os.environ.get('PYTHONPATH', '')])
        try:
            self.voice.prepare('Antonio, ovaj refren je za tebe.').close()
        except Exception:
            pass
        self.assertEqual(json.loads(self.record.read_text()), str(self.root / 'deps'))

    def test_without_edge_tts_espeak_speaks_and_says_so(self):
        if not self.voice.command:
            self.skipTest('espeak-ng is not installed')
        shutil.rmtree(self.root / 'deps' / 'edge_tts')
        voice = CroatianVoice(self.root / 'speech')
        self.assertEqual(voice.voices, (ESPEAK_VOICE, None))
        prepared = voice.prepare('Antonio, ovaj refren je za tebe.')
        self.addCleanup(prepared.close)
        self.assertEqual(prepared.voice, ESPEAK_VOICE)
        self.assertIn('not installed', prepared.fallback)
        self.assertFalse(self.record.exists())


if __name__ == '__main__':
    unittest.main()
