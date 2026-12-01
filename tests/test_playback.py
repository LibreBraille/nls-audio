"""Keep speech on the stock audio server while it manages the sound card."""
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import unittest

BASE = Path(__file__).resolve().parents[1]


class PlaybackTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix='nls-playback-')
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        (self.root / 'usr/bin').mkdir(parents=True)
        (self.root / 'tmp').mkdir()
        self.env = dict(os.environ, NLS_AUDIO_ROOT=str(self.root))
        for name in ('aplay', 'paplay'):
            player = self.root / 'usr/bin' / name
            player.write_text('#!/usr/bin/env python3\nimport json,sys\n'
                              'print(json.dumps([sys.argv[0],sys.argv[1:],'
                              'sys.stdin.buffer.read().hex()]))\n')
            player.chmod(0o755)

    def pulse_socket(self):
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(server.close)
        server.bind(str(self.root / 'tmp/pulse-socket'))

    def play(self, *args):
        result = subprocess.run(['sh', str(BASE / 'play'), '-q', '-D',
                                 'nls_headphones', *args], input=b'wave bytes',
                                env=self.env, capture_output=True, check=True)
        return json.loads(result.stdout)

    def test_stream_uses_pulse_default_sink_when_it_manages_the_card(self):
        self.pulse_socket()
        executable, args, data = self.play()
        self.assertEqual(Path(executable).name, 'paplay')
        self.assertIn('--server=unix:' + str(self.root / 'tmp/pulse-socket'), args)
        self.assertFalse([arg for arg in args if arg.startswith('--device')])
        self.assertIn('--latency-msec=20', args)
        self.assertEqual(data, b'wave bytes'.hex())

    def test_feedback_file_uses_the_same_shared_device(self):
        self.pulse_socket()
        executable, args, _ = self.play('/opt/lib/nls-audio/step.wav')
        self.assertEqual(Path(executable).name, 'paplay')
        self.assertEqual(args[-1], '/opt/lib/nls-audio/step.wav')

    def test_without_a_server_direct_alsa_is_available(self):
        executable, args, data = self.play()
        self.assertEqual(Path(executable).name, 'aplay')
        self.assertEqual(args, ['-q', '-D', 'nls_headphones'])
        self.assertEqual(data, b'wave bytes'.hex())

    def test_without_paplay_direct_alsa_is_available(self):
        self.pulse_socket()
        (self.root / 'usr/bin/paplay').unlink()
        self.assertEqual(Path(self.play()[0]).name, 'aplay')

    def test_pulse_failure_does_not_replay_partly_consumed_audio(self):
        self.pulse_socket()
        (self.root / 'usr/bin/paplay').write_text('#!/bin/sh\ncat >/dev/null\nexit 7\n')
        result = subprocess.run(['sh', str(BASE / 'play'), '-q', '-D', 'nls_headphones'],
                                input=b'wave bytes', env=self.env, capture_output=True)
        self.assertEqual(result.returncode, 7)
        self.assertEqual(result.stdout, b'')


if __name__ == '__main__':
    unittest.main()
