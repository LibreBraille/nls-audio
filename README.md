# nls-audio

Headset audio and volume buttons for the NLS eReader, built by the Openbread
recipe `packages/nls-audio`.

- `listen.c`: the audio worker. It plays audio through PulseAudio (`pulse.c`)
  or ALSA (`alsa.c`) child processes and reads the volume keys.
- `capture.cpp`: the adapter loaded into the reader's apps. Built with
  `-DNLS_AUDIO_ONLY` it is the volume key adapter of this package. Built
  without it, it is the speech capture adapter of `nls-speech`.
- `control.c`, `preferences.h`: the persistent preference helper
  (`nls-audio-control`), also installed by `enhanced-speech-settings`.
- `headphones.h`: jack detection used by the worker and the adapter.
- `nls-audio`, `pulse-config`, `play`, `boot-hook`, `alsa.conf`: service
  script and helpers.
- `firmware*.sha256`: the firmware files the package supports.
- `feedback.py`: writes the volume sounds.

The speech packages are in the `bread-speech` repository. They build from
`capture.cpp`, `control.c`, `headphones.h` and `preferences.h` here and read the
`firmware.sha256` pins.

## Build

Cross-built for the reader's glibc 2.26 with pinned Debian 9 armhf libraries
and the matching `-dev` headers. With `arm-linux-gnueabihf-gcc/g++` installed:

    NLS_AUDIO_TARGET_LIBS=DIR          libstdc++.so.6 libdl.so.2 libc.so.6 libgcc_s.so.1 libpthread.so.0
    NLS_AUDIO_PULSE_LIBS=DIR           libpulse.so.0
    NLS_AUDIO_ALSA_LIBS=DIR            libasound.so.2
    NLS_AUDIO_PULSE_HEADERS=DIR        contains pulse/pulseaudio.h
    NLS_AUDIO_ALSA_HEADERS=DIR         contains alsa/asoundlib.h
    NLS_AUDIO_BUILD_OUTPUT=DIR         default dist

    sh build.sh

`python3 feedback.py DIR` writes `boundary.wav` and `step.wav`. The script
`nls-audio` contains `@VERSION@`, which the recipe replaces with the adapter
version (0.6-4).

## Test

With Python 3, `gcc` and `g++` on the host:

    python3 -m unittest discover -s tests

Optional environment: `NLS_AUDIO_PULSE_HEADERS`, `NLS_AUDIO_ALSA_HEADERS`
(the system's are used if present), `NLS_AUDIO_BUILD_OUTPUT` (an ARM build, for
the library version checks), `NLS_AUDIO_TEST_ARM=1` (run `test_capture.py`
under `qemu-arm`). Tests that need audio and speech together are in
`bread-speech/integration`.

## License

MIT, see LICENSE.
