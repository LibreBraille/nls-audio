"""Exercise the real ALSA worker across FD, streaming, and cancellation boundaries."""
import array
import os
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

BASE = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('NLS_AUDIO_BUILD_OUTPUT', BASE / 'dist'))


def alsa_headers():
    """Public ALSA headers: NLS_AUDIO_ALSA_HEADERS, or the system's."""
    path = Path(os.environ.get('NLS_AUDIO_ALSA_HEADERS', '/usr/include'))
    return path if (path / 'alsa/asoundlib.h').exists() else None


@unittest.skipUnless(alsa_headers(), 'ALSA headers not found; set NLS_AUDIO_ALSA_HEADERS')
class AlsaRuntimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='nls-alsa-runtime-')
        cls.addClassCleanup(cls.work.cleanup)
        cls.binary = Path(cls.work.name) / 'alsa'
        if (BASE / 'alsa.c').exists():
            headers = alsa_headers()
            subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-pthread', '-I' + str(headers), str(BASE / 'alsa.c'),
                            str(BASE / 'tests/alsa_api_fixture.c'), '-Wl,--wrap=pthread_create',
                            '-o', str(cls.binary)], check=True)

    def setUp(self):
        self.assertTrue(self.binary.exists(), 'persistent ALSA helper has not been implemented')
        self.directory = tempfile.TemporaryDirectory(prefix='nls-alsa-case-')
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.channel, remote = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.addCleanup(self.channel.close)
        self.env = dict(os.environ, NLS_ALSA_TEST_ROOT=str(self.root))
        self.remote = remote
        self.process = None
        self.addCleanup(self.stop)

    def start(self, **extra):
        self.env.update(extra)
        # Passing the socket number explicitly keeps this portable across test runners.
        self.process = subprocess.Popen([str(self.binary), str(self.remote.fileno())],
                                        pass_fds=(self.remote.fileno(),), env=self.env,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.remote.close()
        self.channel.settimeout(3)
        self.assertEqual(self.channel.recv(1), b'R')

    def stop(self):
        self.remote.close()
        if self.process and self.process.poll() is None:
            self.process.terminate()
            self.process.communicate(timeout=3)

    def events(self):
        path = self.root / 'events'
        return path.read_text().splitlines() if path.exists() else []

    def wait_for(self, predicate):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if predicate(): return
            time.sleep(.005)
        self.fail('ALSA worker did not reach expected state: ' + repr(self.events()))

    def request(self):
        source, writer = os.pipe()
        control, remote = socket.socketpair()
        self.channel.sendmsg([struct.pack('<II', 0x3150504e, 1)],
                             [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                               array.array('i', [source, remote.fileno()]))])
        os.close(source); remote.close()
        control.settimeout(3)
        self.addCleanup(control.close)
        return writer, control

    @staticmethod
    def header(rate=11025, channels=1, size=0x7ffff000):
        return (b'RIFF' + struct.pack('<I', 0x7ffff024) + b'WAVEfmt ' +
                struct.pack('<IHHIIHH', 16, 1, channels, rate, rate*channels*2, channels*2, 16) +
                b'data' + struct.pack('<I', size))

    def play(self, body, rate=11025, channels=1):
        writer, control = self.request()
        os.write(writer, self.header(rate, channels, len(body)))
        for offset in range(0, len(body), 4096):
            os.write(writer, body[offset:offset+4096])
        os.close(writer)
        self.assertEqual(control.recv(1), b'D')

    def test_reuses_handle_for_same_format_and_drains_every_complete_tail(self):
        self.start()
        body = bytes(range(256)) * 11
        for _ in range(3): self.play(body)
        self.assertEqual(self.events().count('OPEN nls_headphones'), 1)
        self.assertEqual(sum(x.startswith('FORMAT ') for x in self.events()), 1)
        self.assertEqual(self.events().count('DRAIN'), 3)
        self.assertEqual((self.root / 'pcm').read_bytes(), body * 3)

    def test_format_change_reconfigures_without_reopening_stock_plug(self):
        self.start()
        for rate, channels in [(11025, 1), (44100, 2), (11025, 1)]:
            self.play(bytes(200), rate, channels)
        self.assertEqual(self.events().count('OPEN nls_headphones'), 1)
        self.assertEqual([x for x in self.events() if x.startswith('FORMAT ')],
                         ['FORMAT 11025 1', 'FORMAT 44100 2', 'FORMAT 11025 1'])

    def test_partial_streaming_header_and_short_writes_preserve_all_pcm(self):
        self.start(NLS_ALSA_TEST_SHORT_WRITE='1')
        writer, control = self.request()
        for byte in self.header(): os.write(writer, bytes([byte]))
        body = bytes(range(256)) * 1000
        for offset in range(0, len(body), 4093): os.write(writer, body[offset:offset+4093])
        os.close(writer)
        self.assertEqual(control.recv(1), b'D')
        self.assertEqual((self.root / 'pcm').read_bytes(), body)

    def test_underrun_recovery_retries_unconsumed_frames(self):
        self.start(NLS_ALSA_TEST_XRUN='1')
        self.play(bytes(range(256)) * 11)
        self.assertIn('XRUN', self.events())
        self.assertEqual((self.root / 'pcm').read_bytes(), bytes(range(256)) * 11)

    def test_control_eof_interrupts_rate_plugin_drain_before_replacement(self):
        self.start(NLS_ALSA_TEST_STALL_DRAIN='1')
        writer, control = self.request()
        os.write(writer, self.header(size=200) + bytes(200)); os.close(writer)
        self.wait_for(lambda: 'DRAIN_WAIT' in self.events())
        (self.root / 'release-drain').touch()
        control.close()
        self.play(b'\x63\0' * 100)
        events = self.events()
        self.assertIn('DRAIN_INTERRUPTED', events)
        self.assertLess(events.index('DROP'), events.index('DRAIN'))

    def test_replacement_cancels_backpressure_and_resets_before_new_pcm(self):
        self.start(NLS_ALSA_TEST_BACKPRESSURE='1')
        writer, control = self.request()
        os.write(writer, self.header() + bytes(1000))
        self.wait_for(lambda: 'WRITE_WAIT' in self.events())
        (self.root / 'release-write').touch()
        self.play(b'\x63\0' * 100)
        os.close(writer)
        self.assertEqual(control.recv(1), b'')
        self.assertIn('DROP', self.events())

    def test_blocked_native_write_is_interrupted_on_cancellation(self):
        self.start(NLS_ALSA_TEST_STALL_WRITE='1')
        writer, control = self.request()
        os.write(writer, self.header() + bytes(1000))
        self.wait_for(lambda: 'WRITE_BLOCKED' in self.events())
        control.close(); os.close(writer)
        self.play(b'\x63\0' * 100)
        self.assertIn('DROP', self.events())

    def test_latest_pending_request_waits_for_reset_and_replaces_intermediate_job(self):
        self.start(NLS_ALSA_TEST_STALL_DRAIN='1', NLS_ALSA_TEST_SLOW_CANCEL='1')
        first, first_control = self.request()
        os.write(first, self.header(size=200) + bytes(200)); os.close(first)
        self.wait_for(lambda: 'DRAIN_WAIT' in self.events())
        middle, middle_control = self.request()
        last, last_control = self.request()
        os.write(middle, self.header(size=200) + b'\x22\0' * 100)
        os.close(middle)
        os.write(last, self.header(size=200) + b'\x63\0' * 100); os.close(last)
        self.assertEqual(middle_control.recv(1), b'')
        self.assertEqual((self.root / 'pcm').read_bytes(), bytes(200))
        (self.root / 'release-reset').touch()
        self.assertEqual(last_control.recv(1), b'D')
        self.assertEqual(first_control.recv(1), b'')
        self.assertEqual((self.root / 'pcm').read_bytes(), bytes(200) + b'\x63\0' * 100)

    def test_uninterruptible_alsa_drain_exits_within_bounded_reset_deadline(self):
        self.start(NLS_ALSA_TEST_STALL_DRAIN='1', NLS_ALSA_TEST_IGNORE_INTERRUPT='1')
        writer, control = self.request()
        os.write(writer, self.header(size=200) + bytes(200)); os.close(writer)
        self.wait_for(lambda: 'DRAIN_WAIT' in self.events())
        control.close()
        self.process.communicate(timeout=3)
        self.assertEqual(self.process.returncode, 1)

    def test_cancelled_pending_request_is_discarded_before_pcm_reset_completes(self):
        self.start(NLS_ALSA_TEST_STALL_DRAIN='1', NLS_ALSA_TEST_SLOW_CANCEL='1')
        writer, control = self.request()
        os.write(writer, self.header(size=200) + bytes(200)); os.close(writer)
        self.wait_for(lambda: 'DRAIN_WAIT' in self.events())
        pending, pending_control = self.request()
        pending_control.close(); os.close(pending)
        (self.root / 'release-reset').touch()
        self.wait_for(lambda: 'DROP' in self.events())
        self.assertEqual(control.recv(1), b'')
        self.play(b'\x63\0' * 100)
        self.assertEqual((self.root / 'pcm').read_bytes(), bytes(200) + b'\x63\0' * 100)

    def test_request_with_control_already_closed_is_discarded_before_child_runs(self):
        self.start(NLS_ALSA_TEST_CHILD_FIRST='1')
        os.kill(self.process.pid, signal.SIGSTOP)
        os.waitpid(self.process.pid, os.WUNTRACED)
        writer, control = self.request()
        os.write(writer, self.header(size=200) + bytes(200)); os.close(writer)
        control.close()
        os.kill(self.process.pid, signal.SIGCONT)
        self.play(b'\x63\0' * 100)
        self.assertEqual((self.root / 'pcm').read_bytes(), b'\x63\0' * 100)
        self.assertEqual(self.events().count('DRAIN'), 1)

    def test_cancellation_during_incomplete_header_and_parent_eof_exit_cleanly(self):
        self.start()
        writer, control = self.request(); os.write(writer, b'RIF')
        control.close(); os.close(writer)
        self.play(bytes(200))
        self.channel.close()
        self.process.communicate(timeout=3)
        self.assertEqual(self.process.returncode, 0)

    def test_truncated_and_oversized_headers_are_rejected_without_done(self):
        self.start()
        for payload in [b'bad WAV', self.header(size=200) + bytes(100),
                        self.header() + bytes(3),
                        b'RIFF' + bytes(4) + b'WAVEJUNK' + struct.pack('<I', 65536)]:
            writer, control = self.request(); os.write(writer, payload); os.close(writer)
            self.assertEqual(control.recv(1), b'')
        self.play(bytes(200))

    def test_valid_stream_longer_than_ten_minutes_has_no_duration_cutoff(self):
        self.start()
        self.play(bytes(8000 * 2 * 601), rate=8000)
        self.assertEqual((self.root / 'pcm').stat().st_size, 8000 * 2 * 601)

    @unittest.skipUnless((BUILD / 'nls-audio-alsa').exists(), 'no ARM build in NLS_AUDIO_BUILD_OUTPUT')
    def test_arm_helper_uses_stock_alsa_and_glibc_abi(self):
        result = subprocess.run(['arm-linux-gnueabihf-readelf', '-d', '-V',
                                 str(BUILD / 'nls-audio-alsa')],
                                capture_output=True, text=True, check=True)
        self.assertEqual(set(re.findall(r'Shared library: \[([^]]+)\]', result.stdout)),
                         {'libasound.so.2', 'libpthread.so.0', 'libc.so.6'})
        self.assertNotRegex(result.stdout, r'RPATH|RUNPATH|GLIBC_PRIVATE|__isoc23')
        for major, minor in re.findall(r'GLIBC_(\d+)\.(\d+)', result.stdout):
            self.assertLessEqual((int(major), int(minor)), (2, 26))


if __name__ == '__main__': unittest.main()
