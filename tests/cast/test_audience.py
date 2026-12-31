"""Toolbar chart timestamps only. No viewer, native decoder or sockets."""
import hashlib
import unittest

from audience import BlockClock
import synthetic as chart
from fixture import worker as w


class Audience(unittest.TestCase):
    def test_two_real_blocks_preserve_sender_digests(self):
        for offset in (0, 4_000_000):
            clock = BlockClock(offset)
            compact = chart.Receipt(chart.MEDIA, False)
            image, sound = hashlib.sha256(), hashlib.sha256()
            for block in (0, 4_000_000):
                for tick in range(600):
                    pts = offset+block+tick*1_000_000//300
                    if tick % 5 == 0:
                        raw = w.MEDIA.pack(b'I' if tick%150 == 0 else b'V', pts)+b'video'
                        image.update(raw)
                        compact.add(clock.add(raw))
                    if tick % 3 == 0:
                        pulse = chart.PULSE if tick%150 == 0 else chart.SILENCE
                        raw = w.MEDIA.pack(b'A', pts)+pulse
                        sound.update(raw)
                        compact.add(clock.add(raw))
            summary = compact.finish()
            self.assertEqual((summary['video'], summary['audio']), (240,400))
            for received, expected, field in ((clock.image, image, 'video_sha256'),
                                              (clock.sound, sound, 'audio_sha256')):
                self.assertEqual(received.digest(), expected.digest())
                self.assertNotEqual(received.hexdigest(), summary[field])
            with self.assertRaises(ValueError):
                clock.add(w.MEDIA.pack(b'I', offset+8_000_000)+b'video')

    def test_reject_contiguous_old_timeline_wrong_marker_and_drift(self):
        for offset in (0,4_000_000):
            clock = BlockClock(offset)
            clock.audio, clock.video = 200, 120
            start = offset+4_000_000
            for delta in (-4_000_000,-2_000_000,-1,1,16666):
                with self.assertRaises(ValueError):
                    clock.add(w.MEDIA.pack(b'I', start+delta)+b'video')
                with self.assertRaises(ValueError):
                    clock.add(w.MEDIA.pack(b'A', start+delta)+chart.PULSE)
            with self.assertRaises(ValueError):
                clock.add(w.MEDIA.pack(b'V', start)+b'video')
            with self.assertRaises(ValueError):
                clock.add(w.MEDIA.pack(b'A', start)+chart.SILENCE)
            self.assertEqual((clock.audio,clock.video), (200,120))
