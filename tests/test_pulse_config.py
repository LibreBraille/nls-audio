"""Exercise the RAM Pulse configuration binding without changing host mounts."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

BASE = Path(__file__).resolve().parents[1]
PIN = 'd86747bf9ef1bfae8676e8c26237d1dc4f276124bbb7dce04b59b63e031d5234'
STOCK = (b'# synthetic stock fixture\n'
         b'load-module module-alsa-card device_id=0 use_ucm=true fragment_size=16384\n'
         b'load-module module-native-protocol-unix socket=/tmp/pulse-socket\n')
GENERATED = (b'# synthetic stock fixture\n'
             b'load-module module-alsa-card device_id=0 use_ucm=true fragments=4 fragment_size=2048\n'
             b'load-module module-native-protocol-unix socket=/tmp/pulse-socket\n')


class PulseConfigTests(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix='nls-pulse-')
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name)
        for name in ('etc/pulse', 'proc/self', 'usr/bin', 'run/nls-audio', 'opt/lib/nls-audio'):
            (self.root / name).mkdir(parents=True)
        (self.root / 'etc/sw-versions').write_text('NLS_eReader 3.1.0_build4432\n')
        self.target = self.root / 'etc/pulse/default.pa'
        self.target.write_bytes(STOCK)
        self.state = self.root / 'run/nls-audio/pulse'
        self.mountinfo = self.root / 'proc/self/mountinfo'
        self.mountinfo.write_text('')
        self.helper = self.root / 'opt/lib/nls-audio/pulse-config'
        # Firmware fixtures use their digest; production retains the measured pin.
        self.helper.write_bytes((BASE / 'pulse-config').read_bytes().replace(
            PIN.encode(), hashlib.sha256(STOCK).hexdigest().encode()))
        self.env = dict(os.environ, NLS_AUDIO_ROOT=str(self.root),
                        PATH=str(self.root / 'usr/bin') + ':' + os.environ['PATH'])
        # Bind mounts expose the source inode. Model exactly that property with
        # hard links, preserving the covered file separately until unmount.
        operations = '''#!/usr/bin/env python3
import os, pathlib, sys
r = pathlib.Path(os.environ['NLS_AUDIO_ROOT'])
target = r / 'etc/pulse/default.pa'
table = r / 'proc/self/mountinfo'
op = pathlib.Path(sys.argv[0]).name
with (r / 'mount-calls').open('a') as log: log.write(op + '\\n')
if (r / ('fail-' + op)).exists(): sys.exit(7)
if op == 'mount':
    assert sys.argv[1] == '--bind' and pathlib.Path(sys.argv[3]) == target
    target.rename(r / 'covered')
    os.link(sys.argv[2], target)
    table.write_text('1 0 0:1 / ' + str(target) + ' rw - tmpfs tmpfs rw\\n')
else:
    assert pathlib.Path(sys.argv[1]) == target
    target.unlink()
    (r / 'covered').rename(target)
    table.write_text('')
'''
        for name in ('mount', 'umount'):
            path = self.root / 'usr/bin' / name
            path.write_text(operations)
            path.chmod(0o755)

    def invoke(self, command, success=True):
        result = subprocess.run(['sh', str(self.helper), command], env=self.env,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode == 0, success, result.stderr)
        return result

    def calls(self):
        path = self.root / 'mount-calls'
        return path.read_text().splitlines() if path.exists() else []

    def test_start_binds_only_changed_card_line_and_stop_restores_original_inode(self):
        original = self.target.stat().st_ino
        self.invoke('start')
        self.assertEqual(self.target.read_bytes(), GENERATED)
        self.assertTrue(self.target.samefile(self.state / 'default.pa'))
        self.assertEqual((self.state / 'stock/default.pa').read_bytes(), STOCK)
        self.invoke('check')
        self.invoke('start')
        self.assertEqual(self.calls(), ['mount'])
        self.invoke('stop')
        self.assertEqual(self.target.read_bytes(), STOCK)
        self.assertEqual(self.target.stat().st_ino, original)
        self.assertFalse((self.state / 'mounted').exists())
        self.assertEqual(self.calls(), ['mount', 'umount'])

    def test_unknown_stock_is_rejected_without_writes_or_mount(self):
        self.target.write_bytes(STOCK + b'# vendor update\n')
        self.invoke('check', False)
        self.invoke('start', False)
        self.assertEqual(self.target.read_bytes(), STOCK + b'# vendor update\n')
        self.assertEqual(self.calls(), [])

    def test_bound_check_rejects_changed_stock_snapshot_and_changed_generated_config(self):
        self.invoke('start')
        snapshot = self.state / 'stock/default.pa'
        snapshot.write_bytes(STOCK + b'# changed snapshot\n')
        self.invoke('check', False)
        snapshot.write_bytes(STOCK)
        self.target.write_bytes(GENERATED + b'# changed config\n')
        self.invoke('check', False)
        # Inode identity still permits restoring the covered original.
        self.invoke('stop')
        self.assertEqual(self.target.read_bytes(), STOCK)

    def test_mount_failure_cleans_intent_and_leaves_stock_visible(self):
        (self.root / 'fail-mount').touch()
        self.invoke('start', False)
        self.assertEqual(self.target.read_bytes(), STOCK)
        self.assertFalse((self.state / 'mounted').exists())
        self.assertEqual(self.calls(), ['mount'])

    def test_unmount_failure_retains_tracking_for_retry(self):
        self.invoke('start')
        (self.root / 'fail-umount').touch()
        self.invoke('stop', False)
        self.assertTrue((self.state / 'mounted').exists())
        self.assertEqual(self.target.read_bytes(), GENERATED)
        (self.root / 'fail-umount').unlink()
        self.invoke('stop')
        self.assertEqual(self.target.read_bytes(), STOCK)

    def test_foreign_same_content_mount_is_never_unmounted(self):
        self.invoke('start')
        self.target.unlink()
        self.target.write_bytes(GENERATED)
        self.invoke('check', False)
        self.invoke('stop', False)
        self.assertEqual(self.calls(), ['mount'])
        self.assertTrue((self.state / 'mounted').exists())

    def test_foreign_mount_with_stock_contents_is_rejected_before_start(self):
        self.mountinfo.write_text('1 0 0:1 / ' + str(self.target) + ' rw - tmpfs tmpfs rw\n')
        self.invoke('check', False)
        self.invoke('start', False)
        self.assertEqual(self.calls(), [])

    def test_interrupted_mount_intent_is_safe_to_clear(self):
        (self.state / 'stock').mkdir(parents=True)
        (self.state / 'stock/default.pa').write_bytes(STOCK)
        (self.state / 'mounted').touch()
        self.invoke('stop')
        self.assertFalse((self.state / 'mounted').exists())
        self.assertEqual(self.calls(), [])

    def test_stop_reports_underlying_file_change_without_overwriting_it(self):
        self.invoke('start')
        (self.root / 'covered').write_bytes(b'changed underlying config\n')
        self.invoke('stop', False)
        self.assertEqual(self.target.read_bytes(), b'changed underlying config\n')
        self.assertEqual(self.calls(), ['mount', 'umount'])

    def test_active_operation_lock_refuses_concurrent_start(self):
        (self.state / 'lock').mkdir(parents=True)
        (self.state / 'lock/pid').write_text(str(os.getpid()) + '\n')
        self.invoke('start', False)
        self.assertEqual(self.calls(), [])
        self.assertEqual(self.target.read_bytes(), STOCK)

    def test_symlink_state_paths_are_rejected_without_touching_destination(self):
        for relative in ('', 'stock', 'default.pa', 'mounted', 'lock', 'stock/default.pa', 'default.pa.new'):
            with self.subTest(path=relative), tempfile.TemporaryDirectory() as outside:
                path = self.state / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.symlink_to(outside, target_is_directory=True)
                try:
                    self.invoke('start', False)
                    self.assertEqual(list(Path(outside).iterdir()), [])
                    self.assertEqual(self.calls(), [])
                finally:
                    path.unlink()

    def test_symlink_target_is_rejected(self):
        self.target.rename(self.root / 'other.pa')
        self.target.symlink_to(self.root / 'other.pa')
        self.invoke('start', False)
        self.assertEqual(self.calls(), [])

    def test_missing_mount_table_is_rejected(self):
        self.mountinfo.unlink()
        self.invoke('start', False)
        self.assertEqual(self.calls(), [])

    def test_nls_30_bypasses_pulse_without_reading_or_creating_pulse_state(self):
        (self.root / 'etc/sw-versions').write_text('NLS_eReader 3.0.1_build3486\n')
        self.target.unlink()
        self.mountinfo.unlink()
        for command in ('check', 'start', 'stop'):
            self.invoke(command)
        self.assertFalse(self.state.exists())
        self.assertEqual(self.calls(), [])


if __name__ == '__main__':
    unittest.main()
