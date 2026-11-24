#!/bin/sh
# Link the persistent ALSA helper against the target libraries.
# Environment:
#   NLS_AUDIO_TARGET_LIBS     directory with libc.so.6 and libpthread.so.0
#   NLS_AUDIO_ALSA_LIBS       directory with libasound.so.2
#   NLS_AUDIO_ALSA_HEADERS    include directory that contains alsa/asoundlib.h
#   NLS_AUDIO_BUILD_OUTPUT    output directory (default dist)
set -eu
cd "$(dirname "$0")"
libraries=${NLS_AUDIO_TARGET_LIBS:?set NLS_AUDIO_TARGET_LIBS to the target library directory}
alsa_libraries=${NLS_AUDIO_ALSA_LIBS:?set NLS_AUDIO_ALSA_LIBS to the directory with libasound.so.2}
headers=${NLS_AUDIO_ALSA_HEADERS:?set NLS_AUDIO_ALSA_HEADERS to the directory with alsa/asoundlib.h}
output=${NLS_AUDIO_BUILD_OUTPUT:-dist}
mkdir -p "$output"
[ -f "$headers/alsa/asoundlib.h" ] || { echo 'Missing public ALSA headers' >&2; exit 1; }
arm-linux-gnueabihf-gcc -std=gnu11 -O2 -Wall -Wextra -Werror \
    -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=32 \
    -mcpu=cortex-a5 -mfpu=vfpv3-d16 -mfloat-abi=hard -fno-tree-vectorize \
    -idirafter "$headers" -nodefaultlibs alsa.c \
    "$alsa_libraries/libasound.so.2" "$libraries/libpthread.so.0" \
    "$libraries/libc.so.6" -lgcc -Wl,--allow-shlib-undefined \
    -o "$output/nls-audio-alsa"
