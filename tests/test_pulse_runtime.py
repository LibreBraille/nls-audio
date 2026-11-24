"""Drive the real parser and playback transitions across asynchronous API boundaries."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile
import unittest

BASE = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('NLS_AUDIO_BUILD_OUTPUT', BASE / 'dist'))


def pulse_headers():
    """Public Pulse headers: NLS_AUDIO_PULSE_HEADERS, or the system's."""
    path = Path(os.environ.get('NLS_AUDIO_PULSE_HEADERS', '/usr/include'))
    return path if (path / 'pulse/pulseaudio.h').exists() else None


@unittest.skipUnless(pulse_headers(), 'Pulse headers not found; set NLS_AUDIO_PULSE_HEADERS')
class PulseRuntimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='nls-pulse-runtime-')
        cls.addClassCleanup(cls.work.cleanup)
        directory = Path(cls.work.name)
        headers = pulse_headers()
        cls.fixture = directory / 'pulse-core'
        subprocess.run(['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-Wno-misleading-indentation', '-ffunction-sections', '-fdata-sections',
                        '-I' + str(headers), str(BASE / 'tests/pulse_core_fixture.c'),
                        '-Wl,--gc-sections', '-o', str(cls.fixture)], check=True)

    def check_case(self, name):
        result = subprocess.run([str(self.fixture), name], capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS', result.stdout)

    def test_partial_streaming_wav_preserves_all_pcm_and_removes_eof_watcher_before_drain(self):
        self.check_case('streamed')

    def test_format_changes_recreate_the_stream(self):
        self.check_case('formats')

    def test_same_format_reuses_the_stream(self):
        self.check_case('reuse')

    def test_cancellation_flushes_old_audio_and_keeps_only_latest_pending_request(self):
        self.check_case('cancel-replace')

    def test_old_drain_callback_cannot_complete_the_replacement_job(self):
        self.check_case('cancel-drain')

    def test_live_producer_malformed_wav_is_rejected(self):
        self.check_case('malformed')

    def test_control_eof_cancels_an_incomplete_wav_header(self):
        self.check_case('partial-cancel')

    def test_finite_wav_with_missing_pcm_is_rejected(self):
        self.check_case('truncated-data')

    def test_streaming_wav_with_incomplete_final_frame_is_rejected(self):
        self.check_case('partial-frame')

    def test_header_scan_cannot_exceed_64_kib(self):
        self.check_case('oversized-header')

    def test_full_ring_removes_input_watcher_and_resumes_without_losing_pcm(self):
        self.check_case('backpressure')

    def test_valid_stream_can_continue_beyond_ten_minutes(self):
        self.check_case('long-stream')

    def test_worker_channel_eof_stops_the_child(self):
        self.check_case('parent-eof')

    @unittest.skipUnless((BUILD / 'nls-audio-pulse').exists(), 'no ARM build in NLS_AUDIO_BUILD_OUTPUT')
    def test_built_arm_helper_uses_only_the_stock_pulse_and_glibc_abi(self):
        result = subprocess.run(['arm-linux-gnueabihf-readelf', '-d', '-V',
                                 str(BUILD / 'nls-audio-pulse')],
                                capture_output=True, text=True, check=True)
        self.assertEqual(set(re.findall(r'Shared library: \[([^]]+)\]', result.stdout)),
                         {'libpulse.so.0', 'libc.so.6'})
        self.assertNotRegex(result.stdout, r'RPATH|RUNPATH|GLIBC_PRIVATE|__isoc23')
        for major, minor in re.findall(r'GLIBC_(\d+)\.(\d+)', result.stdout):
            self.assertLessEqual((int(major), int(minor)), (2, 26))


if __name__ == '__main__':
    unittest.main()
