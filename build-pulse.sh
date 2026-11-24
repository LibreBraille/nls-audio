#!/bin/sh
# Build the worker and both playback children against the target libraries.
# Environment:
#   NLS_AUDIO_TARGET_LIBS     directory with libc.so.6
#   NLS_AUDIO_PULSE_LIBS      directory with libpulse.so.0
#   NLS_AUDIO_PULSE_HEADERS   include directory that contains pulse/pulseaudio.h
#   NLS_AUDIO_ALSA_LIBS, NLS_AUDIO_ALSA_HEADERS   see build-alsa.sh
#   NLS_AUDIO_BUILD_OUTPUT    output directory (default dist)
set -eu
cd "$(dirname "$0")"
libraries=${NLS_AUDIO_TARGET_LIBS:?set NLS_AUDIO_TARGET_LIBS to the target library directory}
pulse_libraries=${NLS_AUDIO_PULSE_LIBS:?set NLS_AUDIO_PULSE_LIBS to the directory with libpulse.so.0}
headers=${NLS_AUDIO_PULSE_HEADERS:?set NLS_AUDIO_PULSE_HEADERS to the directory with pulse/pulseaudio.h}
output=${NLS_AUDIO_BUILD_OUTPUT:-dist}
mkdir -p "$output"
[ -f "$headers/pulse/pulseaudio.h" ] || { echo 'Missing public Pulse headers' >&2; exit 1; }
arm-linux-gnueabihf-gcc -std=gnu11 -O2 -static -Wall -Wextra -Werror \
    -mcpu=cortex-a5 -mfpu=vfpv3-d16 -mfloat-abi=hard \
    listen.c -o "$output/nls-audio-listen"
# -idirafter keeps the header directory's other files behind the ARM compiler's libc headers.
arm-linux-gnueabihf-gcc -std=gnu11 -O2 -Wall -Wextra -Werror \
    -Wno-misleading-indentation -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=32 \
    -mcpu=cortex-a5 -mfpu=vfpv3-d16 -mfloat-abi=hard -fno-tree-vectorize \
    -idirafter "$headers" -nodefaultlibs pulse.c \
    "$pulse_libraries/libpulse.so.0" "$libraries/libc.so.6" \
    -lgcc -Wl,--allow-shlib-undefined -o "$output/nls-audio-pulse"
sh ./build-alsa.sh
