import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

FIXTURE = r'''
#include <cerrno>
extern "C" bool has_audio(const void *) asm("_ZNK12Capabilities8hasAudioEv");
extern "C" bool has_audio(const void *) { errno = 0; return false; }
#ifdef AUDIO_CLIENT
extern "C" bool active(void *) asm("_ZN14libaudioclient20DBusAudioServerProxy15hasActiveOutputEv");
extern "C" bool active(void *) { return false; }
#endif
'''

DRIVER = r'''
#include <cerrno>
#include <cstdio>
extern "C" bool has_audio(const void *) asm("_ZNK12Capabilities8hasAudioEv");
int main() {
    errno = 42;
    const bool audio = has_audio(nullptr);
    std::printf("%d %d\n", audio ? 1 : 0, errno);
    return 0;
}
'''


class CapabilitiesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.temporary.name)
        (cls.dir / 'firmware.cpp').write_text(FIXTURE)
        (cls.dir / 'driver.cpp').write_text(DRIVER)
        for name, flags in (('client', ['-DAUDIO_CLIENT']), ('stock', [])):
            library = cls.dir / name
            library.mkdir()
            subprocess.run(['g++', '-std=c++17', '-shared', '-fPIC', *flags, str(cls.dir / 'firmware.cpp'),
                            '-o', str(library / 'libfixture.so')], check=True)
        subprocess.run(['g++', '-std=c++17', str(cls.dir / 'driver.cpp'), '-L' + str(cls.dir / 'stock'),
                        '-lfixture', '-o', str(cls.dir / 'driver')], check=True)
        cls.adapter = cls.dir / 'adapter.so'
        subprocess.run(['g++', '-std=c++17', '-shared', '-fPIC', '-DNLS_AUDIO_ONLY', '-fno-rtti',
                        str(ROOT / 'capture.cpp'), '-ldl', '-o', str(cls.adapter)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def has_audio(self, library):
        environment = dict(os.environ, LD_LIBRARY_PATH=str(self.dir / library), LD_PRELOAD=str(self.adapter))
        result = subprocess.run([str(self.dir / 'driver')], env=environment, capture_output=True, text=True, check=True)
        return result.stdout.split()

    def test_firmware_with_an_audio_client_reports_audio(self):
        self.assertEqual(self.has_audio('client'), ['1', '42'])

    def test_firmware_without_an_audio_client_keeps_the_stock_answer(self):
        self.assertEqual(self.has_audio('stock'), ['0', '0'])


if __name__ == '__main__':
    unittest.main()
