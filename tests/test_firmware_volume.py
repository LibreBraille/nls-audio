"""3.1: the firmware's audio server owns the volume; the adapter says its steps."""
import os
import socket
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from jack_fixture import jack_environment

ROOT = Path(__file__).resolve().parents[1]

# A stand-in for the firmware: BaseApp's key handler and, with AUDIO_CLIENT, 3.1's audio client.
# The server keeps a level from 1 to 20 and answers each call in order.
FIXTURE = r'''
#include <cstdint>
#include <cstdio>
struct KeyEvent { unsigned value; bool character; int state; };
extern "C" unsigned key_value(const void *) asm("_ZNK19KeyCombinationEvent7toValueEv");
extern "C" unsigned key_value(const void *event) { return static_cast<const KeyEvent *>(event)->value; }
extern "C" bool is_character(const void *) asm("_ZNK19KeyCombinationEvent6isCharEv");
extern "C" bool is_character(const void *event) { return static_cast<const KeyEvent *>(event)->character; }
extern "C" bool base_key(void *, const void *) asm("_ZN7BaseApp20handleKeyCombinationERK19KeyCombinationEvent");
extern "C" bool base_key(void *, const void *) { std::puts("firmware key"); return true; }
extern "C" bool key_from_firmware(unsigned value) {
    KeyEvent event{value, false, -1};
    return base_key(nullptr, &event);
}
#ifdef AUDIO_CLIENT
struct Server { std::int32_t level; bool active; unsigned calls; };
extern "C" bool active(void *) asm("_ZN14libaudioclient20DBusAudioServerProxy15hasActiveOutputEv");
extern "C" bool active(void *proxy) { return static_cast<Server *>(proxy)->active; }
extern "C" std::int32_t level(void *, int) asm("_ZN14libaudioclient20DBusAudioServerProxy15getAudioControlENS_12AudioControlE");
extern "C" std::int32_t level(void *proxy, int control) { return control == 0 ? static_cast<Server *>(proxy)->level : -1; }
extern "C" void apply(void *, int, int, const bool &, const std::int32_t &, const bool &)
    asm("_ZN14libaudioclient20DBusAudioServerProxy16applyAudioActionENS_12AudioControlENS_11AudioActionERKbRKiS4_");
extern "C" void apply(void *proxy, int control, int action, const bool &, const std::int32_t &, const bool &) {
    auto &server = *static_cast<Server *>(proxy);
    ++server.calls;
    if (control != 0) return;
    if (action == 0 && server.level < 20) ++server.level;
    if (action == 1 && server.level > 1) --server.level;
}
// What AudioCtrlsManager does for a volume key: one action on the volume (control 0).
extern "C" int action_from_firmware(int control, int action, bool silent, std::int32_t level, bool output) {
    Server server{level, output, 0};
    const bool other = false;
    const std::int32_t value = 0;
    apply(&server, control, action, silent, value, other);
    std::printf("level %d calls %u\n", server.level, server.calls);
    return 0;
}
#endif
'''

DRIVER = r'''
#include <cstdlib>
#include <string>
extern "C" bool key_from_firmware(unsigned);
#ifdef AUDIO_CLIENT
extern "C" int action_from_firmware(int, int, bool, int, bool);
#endif
int main(int argc, char **argv) {
    const std::string what(argv[1]);
    if (what == "key-volume-up") return key_from_firmware(115) ? 10 : 0;
#ifdef AUDIO_CLIENT
    if (what == "action")
        return action_from_firmware(std::atoi(argv[2]), std::atoi(argv[3]), argv[4][0] == '1',
                                    std::atoi(argv[5]), argv[6][0] == '1');
#endif
    return 2;
}
'''


class FirmwareVolumeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory(prefix='nls-audio-volume-')
        cls.addClassCleanup(cls.work.cleanup)
        cls.dir = Path(cls.work.name)
        (cls.dir / 'firmware.cpp').write_text(FIXTURE)
        (cls.dir / 'driver.cpp').write_text(DRIVER)
        for name, flags in (('client', ['-DAUDIO_CLIENT']), ('stock', [])):
            library = cls.dir / name
            library.mkdir()
            subprocess.run(['g++', '-std=c++17', '-shared', '-fPIC', *flags, str(cls.dir / 'firmware.cpp'),
                            '-o', str(library / 'libfixture.so')], check=True)
            subprocess.run(['g++', '-std=c++17', *flags, str(cls.dir / 'driver.cpp'), '-L' + str(library),
                            '-lfixture', '-o', str(library / 'driver')], check=True)
        cls.adapter = cls.dir / 'adapter.so'
        subprocess.run(['g++', '-std=c++17', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-DNLS_AUDIO_ONLY', '-fno-rtti', str(ROOT / 'capture.cpp'), '-ldl', '-o', str(cls.adapter)],
                       check=True)

    def setUp(self):
        self.path = self.dir / 'capture.sock'
        self.path.unlink(missing_ok=True)
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(self.listener.close)
        self.listener.bind(str(self.path))
        self.listener.settimeout(0.3)
        self.jack, self.jack_env = jack_environment(self.dir)

    def run_driver(self, library, *args, expected=0):
        environment = dict(os.environ, **self.jack_env, LD_LIBRARY_PATH=str(self.dir / library),
                           NLS_AUDIO_CAPTURE_SOCKET=str(self.path))
        environment['LD_PRELOAD'] = str(self.adapter) + ':' + self.jack_env['LD_PRELOAD']
        result = subprocess.run([str(self.dir / library / 'driver'), *args], env=environment,
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, expected, result.stderr)
        return result.stdout

    def receive(self):
        packet = self.listener.recv(8192)
        magic, kind, flags = struct.unpack('<4sBB', packet[:6])
        self.assertEqual(magic, b'NLA1')
        return kind, flags, packet[12:].decode()

    def assert_silent(self):
        with self.assertRaises(socket.timeout):
            self.listener.recv(8192)

    def action(self, control, action, level, silent=False, output=True):
        return self.run_driver('client', 'action', str(control), str(action), '1' if silent else '0',
                               str(level), '1' if output else '0')

    def test_31_leaves_the_volume_keys_to_the_firmware_even_with_headphones(self):
        self.assertIn('firmware key', self.run_driver('client', 'key-volume-up', expected=10))
        self.assert_silent()

    def test_301_worker_still_takes_the_volume_keys_with_headphones(self):
        self.assertNotIn('firmware key', self.run_driver('stock', 'key-volume-up', expected=10))
        self.assertEqual(self.receive(), (10, 0, 'volume'))

    def test_volume_steps_are_said_after_the_server_applies_them(self):
        self.assertIn('level 9 calls 1', self.action(0, 0, 8))
        self.assertEqual(self.receive(), (10, 0, 'up'))
        self.assertIn('level 7 calls 1', self.action(0, 1, 8))
        self.assertEqual(self.receive(), (10, 0, 'down'))

    def test_a_step_past_either_end_is_the_boundary(self):
        self.assertIn('level 20 calls 1', self.action(0, 0, 20))
        self.assertEqual(self.receive(), (10, 0, 'top'))
        self.assertIn('level 1 calls 1', self.action(0, 1, 1))
        self.assertEqual(self.receive(), (10, 0, 'bottom'))

    def test_silent_steps_other_controls_and_no_output_say_nothing(self):
        self.assertIn('level 9 calls 1', self.action(0, 0, 8, silent=True))
        self.assertIn('level 8 calls 1', self.action(3, 0, 8))
        self.assertIn('level 9 calls 1', self.action(0, 0, 8, output=False))
        self.assert_silent()

    def test_absent_worker_does_not_stop_the_step(self):
        self.path.unlink()
        self.assertIn('level 9 calls 1', self.action(0, 0, 8))


if __name__ == '__main__':
    unittest.main()
