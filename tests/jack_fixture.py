"""A controllable evdev switch at the ioctl boundary, shared by host tests."""
from pathlib import Path
import os
import subprocess


def jack_environment(directory):
    directory = Path(directory)
    state = directory / 'jack-state'
    state.write_text('1')
    source = directory / 'jack.c'
    source.write_text(r'''
#include <stdarg.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
int ioctl(int fd, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    void *output = va_arg(args, void *);
    va_end(args);
    if (request == EVIOCGSW((SW_MAX + 8) / 8)) {
        char state;
        if (pread(fd, &state, 1, 0) != 1 || state == '?') { errno = EIO; return -1; }
        memset(output, 0, (SW_MAX + 8) / 8);
        if (state == '1') ((unsigned char *)output)[SW_HEADPHONE_INSERT / 8] |= 1 << (SW_HEADPHONE_INSERT % 8);
        return 0;
    }
    errno = ENOTTY;
    return -1;
}
''')
    library = directory / 'jack.so'
    subprocess.run(['gcc', '-shared', '-fPIC', str(source), '-o', str(library)], check=True)
    return state, {'LD_PRELOAD': str(library), 'NLS_AUDIO_JACK_DEVICE': str(state)}
