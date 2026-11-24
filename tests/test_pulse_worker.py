"""Run the real worker with a private FD peer; no host audio or mounts are used."""
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest

BASE = Path(__file__).resolve().parents[1]


class PulseWorkerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix='nls-pulse-worker-build-')
        cls.addClassCleanup(cls.build.cleanup)
        cls.worker = Path(cls.build.name) / 'worker'
        cls.peer = Path(cls.build.name) / 'peer'
        for source, output in [(BASE / 'listen.c', cls.worker),
                               (BASE / 'tests/mock_pulse_child.c', cls.peer)]:
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                            str(source), '-o', str(output)], check=True)

    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix='nls-pulse-worker-')
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        for name in ('etc', 'opt/etc', 'opt/lib/nls-audio', 'tmp', 'run'):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        (self.root / 'etc/sw-versions').write_text('NLS_eReader 3.1.0_build4432\n')
        (self.root / 'opt/etc/nls-audio.conf').write_text(
            'enabled=1\nrate=263\nvolume=32\nkeyboard_echo=1\n')
        self.child = self.root / 'opt/lib/nls-audio/pulse'
        shutil.copyfile(self.peer, self.child); self.child.chmod(0o755)
        self.fallback = self.root / 'opt/lib/nls-audio/play'
        self.fallback.write_text('#!/bin/sh\necho fallback >> "$NLS_AUDIO_ROOT/fallback"\ncat >/dev/null\n')
        self.fallback.chmod(0o755)
        backend = self.root / 'backend'
        backend.write_text('#!/usr/bin/python3\nimport sys,struct\n'
                           'sys.stdin.buffer.read()\n'
                           'sys.stdout.buffer.write(b"RIFF"+struct.pack("<I",0x7ffff024)+'
                           'b"WAVEfmt "+struct.pack("<IHHIIHH",16,1,1,11025,22050,2,16)+'
                           'b"data"+struct.pack("<I",0x7ffff000)+b"\\x7b\\0"*1000)\n')
        backend.chmod(0o755)
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server.bind(str(self.root / 'tmp/pulse-socket'))
        self.addCleanup(self.server.close)
        fifo = self.root / 'keys'; os.mkfifo(fifo)
        held = os.open(fifo, os.O_RDWR | os.O_NONBLOCK); self.addCleanup(os.close, held)
        self.env = dict(os.environ, NLS_AUDIO_ROOT=str(self.root),
                        NLS_AUDIO_APLAY=str(self.fallback), NLS_AUDIO_SYNTHESIZER=str(backend),
                        NLS_AUDIO_INPUT=str(fifo))
        self.env.pop('NLS_AUDIO_PULSE_CHILD', None)
        self.env.pop('NLS_AUDIO_INITIAL_VOLUME', None)
        self.process = None
        self.addCleanup(self.stop)

    def wait_for(self, predicate):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if predicate(): return
            time.sleep(.01)
        self.fail('worker did not reach the expected state: ' + repr(self.events()))

    def events(self):
        path = self.root / 'pulse-events'
        return path.read_text().splitlines() if path.exists() else []

    def start(self):
        self.process = subprocess.Popen([str(self.worker), '--speak', str(self.root / 'capture.sock')],
                                        env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.wait_for(lambda: (self.root / 'capture.sock').exists())

    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.terminate()
            self.process.communicate(timeout=3)

    def say(self, text='test'):
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sender:
            sender.sendto(b'NLA1' + bytes([1, 0, 0, 0]) + struct.pack('<I', os.getpid()) + text.encode(),
                          str(self.root / 'capture.sock'))

    def test_default_player_reuses_one_child_and_shutdown_closes_its_channel(self):
        self.start()
        for index in range(3):
            self.say(str(index))
            self.wait_for(lambda: sum(x.startswith('JOB ') for x in self.events()) == index + 1)
        self.assertEqual(sum(x.startswith('START ') for x in self.events()), 1)
        self.assertFalse((self.root / 'fallback').exists())
        self.stop()
        self.assertEqual(self.process.returncode, 0)
        self.assertEqual(self.events()[-1], 'EOF')

    def test_child_crash_is_reaped_and_next_utterance_starts_a_replacement(self):
        self.start(); self.say()
        self.wait_for(lambda: any(x.startswith('JOB ') for x in self.events()))
        pid = int(self.events()[0].split()[1]); os.kill(pid, signal.SIGKILL)
        time.sleep(.05)
        self.say('next')
        self.wait_for(lambda: sum(x.startswith('JOB ') for x in self.events()) == 2)
        self.assertEqual(sum(x.startswith('START ') for x in self.events()), 2)

    def test_missing_child_falls_back_before_accepting_audio(self):
        self.child.unlink(); self.start(); self.say()
        self.wait_for(lambda: (self.root / 'fallback').exists())

    def test_child_failure_before_ready_falls_back_before_accepting_audio(self):
        self.env['NLS_PULSE_TEST_READY_FAIL'] = '1'; self.start(); self.say()
        self.wait_for(lambda: (self.root / 'fallback').exists())
        self.assertFalse(any(x.startswith('JOB ') for x in self.events()))

    def test_readiness_wait_has_a_timeout_and_then_falls_back(self):
        self.env['NLS_PULSE_TEST_READY_STALL'] = '1'; self.start(); self.say()
        self.wait_for(lambda: (self.root / 'fallback').exists())
        self.assertFalse(any(x.startswith('JOB ') for x in self.events()))

    def test_failure_after_acceptance_does_not_replay_audio(self):
        self.env['NLS_PULSE_TEST_CRASH_AFTER_ACCEPT'] = '1'; self.start(); self.say()
        self.wait_for(lambda: 'ACCEPT' in self.events())
        time.sleep(.05)
        self.assertFalse((self.root / 'fallback').exists())

    def test_custom_player_bypasses_the_pulse_child(self):
        custom = self.root / 'custom-player'; shutil.copyfile(self.fallback, custom); custom.chmod(0o755)
        self.env['NLS_AUDIO_APLAY'] = str(custom); self.start(); self.say()
        self.wait_for(lambda: (self.root / 'fallback').exists())
        self.assertEqual(self.events(), [])

    def test_nls_30_ignores_even_a_present_pulse_socket(self):
        (self.root / 'etc/sw-versions').write_text('NLS_eReader 3.0.1_build3486\n')
        self.start(); self.say(); self.wait_for(lambda: (self.root / 'fallback').exists())
        self.assertEqual(self.events(), [])

    def test_nls_30_reuses_an_alsa_child_without_a_pulse_socket(self):
        (self.root / 'etc/sw-versions').write_text('NLS_eReader 3.0.1_build3486\n')
        self.server.close()
        (self.root / 'tmp/pulse-socket').unlink()
        alsa = self.root / 'opt/lib/nls-audio/alsa'
        shutil.copyfile(self.peer, alsa); alsa.chmod(0o755)
        self.start()
        for index in range(3):
            self.say(str(index))
            self.wait_for(lambda: sum(x.startswith('JOB ') for x in self.events()) == index + 1)
        self.assertEqual(sum(x.startswith('START ') for x in self.events()), 1)
        self.assertFalse((self.root / 'fallback').exists())

    def test_nls_30_custom_player_bypasses_both_helpers(self):
        (self.root / 'etc/sw-versions').write_text('NLS_eReader 3.0.1_build3486\n')
        alsa = self.root / 'opt/lib/nls-audio/alsa'
        shutil.copyfile(self.peer, alsa); alsa.chmod(0o755)
        custom = self.root / 'custom-player'
        shutil.copyfile(self.fallback, custom); custom.chmod(0o755)
        self.env['NLS_AUDIO_APLAY'] = str(custom)
        self.start(); self.say()
        self.wait_for(lambda: (self.root / 'fallback').exists())
        self.assertEqual(self.events(), [])


if __name__ == '__main__':
    unittest.main()
