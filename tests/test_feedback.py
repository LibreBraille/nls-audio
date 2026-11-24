"""The volume feedback sounds."""
from pathlib import Path
import io
import struct
import sys
import unittest
import wave

BASE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BASE))
import feedback


class FeedbackTests(unittest.TestCase):
    def test_step_blip_is_distinct_and_shorter_than_limit_beep(self):
        step = feedback.step()
        boundary = feedback.boundary()
        with wave.open(io.BytesIO(step)) as short, wave.open(io.BytesIO(boundary)) as long:
            self.assertEqual((short.getnchannels(), short.getsampwidth(), short.getframerate()), (2, 2, 44100))
            frames = list(struct.iter_unpack('<hh', short.readframes(short.getnframes())))
            active = [i for i, sample in enumerate(frames) if sample != (0, 0)]
            self.assertLess(active[-1] - active[0] + 1, long.getnframes() / 2)
        self.assertNotEqual(step, boundary)

    def test_step_tone_keeps_padding_and_level_that_were_audible_on_reader(self):
        with wave.open(io.BytesIO(feedback.step())) as sound:
            frames = list(struct.iter_unpack('<hh', sound.readframes(sound.getnframes())))
        active = [i for i, sample in enumerate(frames) if sample != (0, 0)]
        # The measured hardware period is 2048 frames. Preserve startup and
        # drain silence around the short pulse, as tested on the headphones.
        self.assertGreaterEqual(active[0], 2048)
        self.assertGreaterEqual(len(frames) - 1 - active[-1], 2048)
        self.assertGreaterEqual(max(abs(sample[0]) for sample in frames), 4096)


if __name__ == '__main__':
    unittest.main()
