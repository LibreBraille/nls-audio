"""Write the volume feedback sounds.

usage: python3 feedback.py OUTPUT_DIRECTORY

boundary.wav is the volume limit beep. step.wav is the short blip for one
volume step, with silence around it for the audio device's start and drain.
"""
from pathlib import Path
import io
import math
import struct
import sys
import wave


def feedback_sound(frames, frequency, *, gain=1, lead_frames=0, tail_frames=0):
    output = io.BytesIO()
    samples = bytearray(lead_frames * 4)
    for frame in range(frames):
        fade = min(1.0, frame / 220, (frames - 1 - frame) / 220)
        sample = gain * round(768 * fade * math.sin(2 * math.pi * frequency * frame / 44100))
        samples.extend(struct.pack('<hh', sample, sample))
    samples.extend(bytes(tail_frames * 4))
    with wave.open(output, 'wb') as sound:
        sound.setparams((2, 2, 44100, 0, 'NONE', 'not compressed'))
        sound.writeframes(samples)
    return output.getvalue()


def boundary():
    return feedback_sound(3528, 880)


def step():
    return feedback_sound(882, 1200, gain=8, lead_frames=2646, tail_frames=2205)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    output = Path(sys.argv[1])
    output.mkdir(parents=True, exist_ok=True)
    (output / 'boundary.wav').write_bytes(boundary())
    (output / 'step.wav').write_bytes(step())
