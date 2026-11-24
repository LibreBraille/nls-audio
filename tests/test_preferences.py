"""Persistent settings contract, exercised through the installed native helper."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

BASE = Path(__file__).resolve().parents[1]


class PreferencesTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix='nls-prefs-')
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        self.helper = self.root / 'control'
        self.assertTrue((BASE / 'control.c').exists(), 'Persistent preference helper is missing')
        subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        str(BASE / 'control.c'), '-o', str(self.helper)], check=True)
        self.env = dict(os.environ, NLS_AUDIO_ROOT=str(self.root))
        self.config = self.root / 'opt/etc/nls-audio.conf'

    def run_control(self, *args, check=True):
        return subprocess.run([str(self.helper), *map(str, args)], env=self.env,
                              text=True, capture_output=True, check=check)

    def get(self, key):
        return self.run_control('get', key).stdout

    def test_defaults_and_decimal_contract(self):
        for key, expected in [('enabled', 1), ('rate', 145), ('volume', 32), ('keyboard_echo', 1)]:
            self.assertEqual(self.get(key), str(expected) + '\n')
        self.run_control('set', 'rate', '200')
        self.assertEqual(self.get('rate'), '200\n')
        self.assertEqual((self.root / 'run/nls-speech/rate').read_text(), '200\n')

    def test_invalid_input_does_not_change_committed_settings(self):
        self.run_control('set', 'volume', 40)
        original = self.config.read_bytes()
        for key, value in [('enabled', 2), ('rate', 79), ('rate', 451),
                           ('volume', 58), ('keyboard_echo', -1), ('unknown', 1),
                           ('rate', '200;touch bad'), ('rate', ' 200'), ('rate', '+200'),
                           ('rate', '9999999999999999999999999')]:
            self.assertNotEqual(self.run_control('set', key, value, check=False).returncode, 0)
            self.assertEqual(self.config.read_bytes(), original)

    def test_concurrent_changes_preserve_other_keys_and_unknown_configuration(self):
        self.config.parent.mkdir(parents=True)
        self.config.write_text('# local settings\nfuture_setting=keep me\n')
        processes = [subprocess.Popen([str(self.helper), 'adjust', 'rate' if i % 2 else 'volume', '1'],
                                      env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                     for i in range(40)]
        for process in processes:
            out, err = process.communicate(timeout=10)
            self.assertEqual(process.returncode, 0, err)
        self.assertEqual(self.get('rate'), '165\n')
        self.assertEqual(self.get('volume'), '52\n')
        self.assertIn('future_setting=keep me\n', self.config.read_text())
        self.assertIn('# local settings\n', self.config.read_text())

    def test_import_uses_legacy_values_once_and_never_resets_user_preferences(self):
        rate = self.root / 'run/nls-speech/rate'
        rate.parent.mkdir(parents=True)
        rate.write_text('235\n')
        self.run_control('import', 'enabled', 0, 'volume', 47)
        self.assertEqual(self.get('enabled'), '0\n')
        self.assertEqual(self.get('rate'), '235\n')
        self.assertEqual(self.get('volume'), '47\n')
        self.run_control('set', 'rate', 190)
        self.run_control('import', 'enabled', 1, 'volume', 32)
        self.assertEqual(self.get('enabled'), '0\n')
        self.assertEqual(self.get('rate'), '190\n')
        self.assertEqual(self.get('volume'), '47\n')

    def test_failed_commit_reports_failure_and_leaves_original_config(self):
        self.run_control('set', 'volume', 39)
        original = self.config.read_bytes()
        # A directory at the target cannot be replaced by rename.
        self.config.unlink()
        self.config.mkdir()
        self.assertNotEqual(self.run_control('set', 'volume', 42, check=False).returncode, 0)
        self.assertTrue(self.config.is_dir())
        self.assertFalse(any(self.config.parent.glob('nls-audio.conf.tmp.*')))
