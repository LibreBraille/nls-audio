#!/bin/sh
# Cross-build the audio adapter and helpers.
#
#   sh build.sh
#
# Environment:
#   NLS_AUDIO_TARGET_LIBS     directory with libstdc++.so.6, libdl.so.2, libc.so.6,
#                             libgcc_s.so.1 and libpthread.so.0
#   NLS_AUDIO_PULSE_LIBS, NLS_AUDIO_PULSE_HEADERS, NLS_AUDIO_ALSA_LIBS,
#   NLS_AUDIO_ALSA_HEADERS    see build-pulse.sh and build-alsa.sh
#   NLS_AUDIO_BUILD_OUTPUT    output directory (default dist)
#
# Output: nls-audio-keys.so (the volume key adapter, capture.cpp built with
# -DNLS_AUDIO_ONLY), nls-audio-control, nls-audio-listen, nls-audio-pulse and
# nls-audio-alsa.
set -eu
cd "$(dirname "$0")"
libraries=${NLS_AUDIO_TARGET_LIBS:?set NLS_AUDIO_TARGET_LIBS to the target library directory}
output=${NLS_AUDIO_BUILD_OUTPUT:-dist}
mkdir -p "$output"
arm-linux-gnueabihf-g++ -DNLS_AUDIO_ONLY -std=c++17 -O2 -shared -fPIC -fno-rtti \
    -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=32 \
    -Wall -Wextra -Werror -mcpu=cortex-a5 -mfpu=vfpv3-d16 -mfloat-abi=hard \
    -fno-tree-vectorize -nodefaultlibs -Wl,-z,defs capture.cpp \
    "$libraries/libstdc++.so.6" "$libraries/libdl.so.2" \
    "$libraries/libc.so.6" "$libraries/libgcc_s.so.1" -lgcc \
    -o "$output/nls-audio-keys.so"
arm-linux-gnueabihf-gcc -std=gnu11 -O2 -static -Wall -Wextra -Werror \
    -mcpu=cortex-a5 -mfpu=vfpv3-d16 -mfloat-abi=hard \
    control.c -o "$output/nls-audio-control"
sh ./build-pulse.sh
