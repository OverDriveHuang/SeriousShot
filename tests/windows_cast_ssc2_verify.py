"""In-memory vectors for per-viewer SSC2 receipts. No socket, device or window."""
import asyncio
import hashlib
import threading
import struct
import unittest
from unittest.mock import AsyncMock, patch

import windows_cast_ssc2 as relay
from windows_cast_ssc2 import FeedbackTrace, LocalSource, Timeline


def picture(*types):
    return b''.join(bytes((0, 0, 1, t * 2, 1, 128)) for t in types)


def plan(revision, gen=2, **changes):
    return dict(dict(op='video_plan', revision=revision, generation=gen, target_bps=6_666_000,
                     peak_bps=6_666_000, fps=60, suspended=False, probe=False,
                     request_idr=True, rebuild=False), **changes)


def frame(pts, marker, gen=2, key=True):
    return (struct.pack('>c3Q', b'i' if key else b'v', pts, gen, marker)
            + (picture(32, 33, 34, 19) if key else picture(1)))


def pcm(pts, floor, gen=2, rev=1):
    return struct.pack('>cQc3Q', b'a', floor, b'A', pts, gen, rev) + b'abcd' * 480


class LocalRecords(unittest.TestCase):
    def setUp(self):
        self.source = LocalSource()
        self.source.plan(plan(2))
        self.source.control(dict(op='audio_state', revision=1, through=0, pts=0, enabled=True))

    def rejected(self, *packets):
        for packet in packets:
            with self.assertRaises(ValueError):
                self.source.measure(packet)

    def test_plan_before_join(self):
        from types import SimpleNamespace
        audience = relay.Audience(SimpleNamespace(dynamic=True, peer='synthetic'))
        audience.events.append((1, 'request'))
        first = audience.plan_receipt(plan(2))
        audience.events.extend([(1, 'joined'), (2, 'request')])
        second = audience.plan_receipt(plan(3, request_idr=False))
        audience.events.append((2, 'joined'))
        probe = audience.plan_receipt(plan(4, gen=3, suspended=True, probe=True))
        self.assertEqual(first, (2, 2, 6_666_000, 60, True, False, False, 1))
        self.assertEqual(second, (3, 2, 6_666_000, 60, False, False, False, 3))
        self.assertEqual(probe, (4, 3, 6_666_000, 60, True, True, True, 4))
        for row in (first, second, probe):
            self.assertTrue(all(type(flag) is bool for flag in row[4:7]))

    def test_distinct_headers_and_endianness(self):
        raw = frame(0, 2)
        self.rejected(raw[:25], raw[0:1].upper() + raw[1:], frame(0, 0), frame(0, 3),
                      frame(0, 2, 3), frame(0, 2, key=False), pcm(0, 0))
        expected = struct.pack('>c3Q', b'I', 0, 2, 0) + raw[25:]
        self.assertEqual(self.source.measure(raw), (expected, 2))
        block = pcm(12000, 9999)
        self.assertEqual(self.source.measure(block), (block[9:], 9999))
        self.rejected(expected, block[9:], block[:9] + block, block[:34], block[:-1],
                      block + bytes(1924), pcm(12000, 12001), pcm(12000, 0, 3),
                      pcm(12000, 0, rev=0), pcm(12000, 0, rev=2),
                      b'a' + struct.pack('<Q', 9999) + block[9:])
        self.source.control(dict(op='revoke', through=1))
        self.rejected(block)
        receiver = Timeline()
        receiver.change(dict(op='approved', generation=2, revision=1, enabled=True, pts=0, suspended=False))
        for local in (raw, b'I' + raw[1:], block):
            with self.assertRaises(ValueError):
                receiver.add(local)
        receiver.add(expected)
        receiver.add(block[9:])
        self.assertEqual(receiver.report()['bytes'], len(raw) + len(block) - 9)

    def test_authorized_high_water(self):
        self.source.measure(frame(0, 2))
        self.source.plan(plan(3, request_idr=False))
        self.rejected(frame(1000, 3))
        self.source.plan(plan(4))
        self.source.measure(frame(1000, 2, key=False))
        self.rejected(frame(2000, 4, key=False))
        self.source.measure(frame(2000, 4))
        self.rejected(frame(3000, 2))
        self.source.plan(plan(5, 3, suspended=True, probe=True, rebuild=True))
        self.rejected(frame(3000, 5, 3))
        self.source.plan(plan(6, 4))
        self.source.measure(frame(3000, 6, 4))
        self.rejected(frame(4000, 4), frame(4000, 4, 4), pcm(4000, 3000))
        for bad in (plan(6, 4), plan(7, 3), plan(7, 5, request_idr=False),
                    plan(7, 4, peak_bps=6_666_664), plan(7, 4, target_bps=0)):
            with self.assertRaises(ValueError):
                self.source.plan(bad)

    def test_applied_must_match_exactly(self):
        proof = dict(plan(2), op='video_applied', status='applied', first_pts_us=0)
        for bad in (dict(proof, revision=3), dict(proof, generation=3), dict(proof, fps=30),
                    dict(proof, peak_bps=0), dict(proof, target_bps=6_666_664)):
            with self.assertRaises(ValueError):
                self.source.control(bad)
        self.assertFalse(self.source.applied)
        self.source.control(proof)
        self.source.control(proof)
        with self.assertRaises(ValueError):
            self.source.control(dict(proof, first_pts_us=10))


class ClockLoop(asyncio.BaseEventLoop):
    """Use the wall clock without Proactor's loopback wakeup sockets."""
    def __init__(self):
        super().__init__()
        self.event = threading.Event()
        self._selector = self

    def select(self, timeout):
        self.event.wait(min(timeout, 5) if timeout is not None else 5)
        self.event.clear()
        return []

    def _process_events(self, events):
        pass

    def _write_to_self(self):
        self.event.set()


def run_offline(coro):
    loop = ClockLoop()
    try:
        return loop.run_until_complete(asyncio.wait_for(coro, 9))
    finally:
        loop.run_until_complete(loop.shutdown_asyncgens())
        loop.close()


class LateViewer(unittest.TestCase):
    def test_waits_for_applied_and_new_capture_and_skips_crossing_audio(self):
        for early in (False, True):
            with self.subTest(idr_before_proof=early):
                run_offline(self.check_order(early))

    async def check_order(self, early):
        start = 3_600_000
        proof = dict(plan(4, 3), op='video_applied', status='applied', first_pts_us=start - 50_000)
        stream = [
            dict(op='audio_state', revision=1, through=0, pts=0, enabled=True),
            dict(proof, revision=2, generation=2, status='suspended', first_pts_us=-1,
                 target_bps=0, peak_bps=0, fps=0),
            frame(0, 3, 3), frame(3_500_000, 3, 3),
            *([frame(start - 50_000, 4, 3), proof] if early else [proof, frame(start - 40_000, 3, 3)]),
            frame(start, 4, 3),
            pcm(start, start - 1, 3), pcm(start + 10000, start, 3), dict(op='complete')]
        with patch.object(relay, 'send', new_callable=AsyncMock) as sent, \
                patch.object(relay, 'seal_source', new_callable=AsyncMock), \
                patch.object(relay, 'read', AsyncMock(side_effect=stream)):
            result = [item async for item in relay.offline(None, {}, 'B', {}, {'plan': plan(1, 1)})]
        plans = [call.args[1] for call in sent.await_args_list if call.args[1]['op'] == 'video_plan']
        self.assertEqual([(p['revision'], p['generation']) for p in plans], [(2, 2), (3, 3), (4, 3)])
        self.assertEqual(result[0]['op'], 'approved')
        self.assertEqual(result[1:-1], [struct.pack('>c3Q', b'I', start, 1, 0) + picture(32, 33, 34, 19),
                                        pcm(start + 10000, start, 1)[9:]])
        self.assertEqual(result[-1]['op'], 'end')


def run(epoch, revision, dynamic=True):
    timeline = Timeline(dynamic)
    timeline.change(dict(op='approved', generation=epoch, revision=revision, enabled=True,
                         suspended=False, pts=0))
    records = [(b'I', 900000, picture(32, 33, 34, 19)), (b'V', 966666, picture(1)),
               (b'A', 995000, b'xyz!' * 480), (b'A', 1005000, b'abcd' * 240),
               (b'A', 1010000, b'1234' * 240), (b'V', 2000000, picture(1))]
    for kind, pts, body in records:
        timeline.add(struct.pack('>c3Q', kind, pts, epoch, revision if kind == b'A' else 0) + body)
    return timeline, records


class Receipts(unittest.TestCase):
    def test_meter_seconds_and_empty_pulls(self):
        row = dict(s=179, frames=2400, peak=4096, quiet=0, quiet_peak=0, windows=1,
                   hz440=2048, hz880=2048)
        out = dict(row, samples=2880, copied=2400)
        empty = dict(out, s=180, frames=0, peak=0, windows=0, hz440=0, hz880=0, copied=0)
        relay.meter_rows([row], 180, played=False)
        relay.meter_rows([out, empty, dict(empty, s=181)], 180, played=True)
        for bad in ([dict(row, s=180)], [out], [dict(row, frames=48001)]):
            with self.assertRaises(ValueError):
                relay.meter_rows(bad, 180, played=False)
        for bad in ([out, out], [row], [dict(out, samples=True)], [dict(out, s=-1)],
                    [dict(empty, s=182)], [dict(empty, copied=1)], [dict(empty, samples=0)],
                    [dict(empty, peak=1)], [dict(empty, windows=1)], [dict(out, copied=2881)],
                    [dict(out, copied=2399)], [dict(out, samples=2879)],
                    [dict(out, extra=0)], [dict(out, windows=2)], [dict(out, samples=2**53)]):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                relay.meter_rows(bad, 180, played=True)

    def test_first_eligible_pcm_and_callback_split(self):
        track = Timeline(True)
        track.change(dict(op='approved', generation=1, revision=1, enabled=True,
                          pts=0, suspended=False))
        track.add(relay.HEADER.pack(b'I', 0, 1, 0) + picture(32, 33, 34, 19))
        track.add(relay.HEADER.pack(b'V', 10_000_000, 1, 0) + picture(1))
        # The first packet straddles 10 s but starts while locally muted.
        # Even in a single continuous span, only the next packet may unmute.
        track.add(pcm(9_995_000, 0, 1)[9:])
        self.assertEqual(track.first_unmute_pcm, -1)
        with self.assertRaises(ValueError):
            track.add(pcm(10_005_000, 0, 1, 2)[9:])
        self.assertEqual(track.first_unmute_pcm, -1)
        track.add(pcm(10_005_000, 0, 1)[9:])
        track.add(pcm(10_015_000, 0, 1)[9:])
        self.assertEqual(len(track.audio_spans), 1)
        actual = dict(unmute_at=10_005_000, copied=390,
                      input=[dict(s=9, frames=240), dict(s=10, frames=1200)],
                      played=[dict(s=10, frames=120, samples=480, copied=390),
                              dict(s=11, frames=360, samples=0, copied=0),
                              dict(s=16, frames=0, samples=480, copied=0)])
        relay.verify_audio_buckets(actual, 'A', track, 16)
        relay.verify_audio_buckets(dict(actual, unmute_at=-1), 'B', track, 16)
        for changes in (dict(unmute_at=-1), dict(unmute_at=10_000_000), dict(unmute_at=10_015_000),
                        dict(copied=480), dict(input=[dict(s=10, frames=1440)]),
                        dict(played=[dict(s=10, frames=389, samples=480, copied=390)]),
                        dict(played=[dict(s=10, frames=481, samples=480, copied=390)])):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                relay.verify_audio_buckets(dict(actual, **changes), 'A', track, 16)
        with self.assertRaises(ValueError):
            relay.verify_audio_buckets(actual, 'A', track, 10)

    def test_timeout_b_only_waives_incomplete_sixth_second(self):
        both = [dict(s=i, windows=1, quiet_peak=0, hz440=2100, hz880=2100) for i in (9, 10, 11, 12)]
        b = dict(unequal_input=0, unequal_output=0, muted_copies=0, copied=480, selected=1,
                 decoded=1, mute_at=-1, unmute_at=-1, muted_input=0, first_pts_us=6_700_000,
                 input=both, played=both)
        for lane in ('input', 'played'):
            def check(rows):
                return relay.audio_contract(dict(b, **{lane: rows}), 'B', timeout_pair=True)
            six = dict(s=6, windows=1, quiet_peak=0, hz440=2100, hz880=0)
            self.assertTrue(check([six, *both]))
            self.assertTrue(check([dict(six, windows=0, hz440=0), *both]))
            self.assertFalse(check(both[1:]))
            with self.assertRaises(ValueError):
                check([dict(six, hz880=2100), *both])
            with self.assertRaises(ValueError):
                check([dict(both[0], hz880=0), *both[1:]])
        self.assertFalse(relay.audio_contract(b, 'B'))

    def test_independent_epochs(self):
        source, records = run(5, 9)
        viewer, _ = run(1, 2)
        fixed, _ = run(5, 9, False)
        for name in ('video', 'audio'):
            key = name + '_seconds_sha256'
            raw = name + '_sha256'
            self.assertNotIn(key, fixed.report())
            self.assertEqual(fixed.report()[raw], source.report()[raw])
            self.assertNotEqual(viewer.report()[raw], source.report()[raw])
            expected = {}
            for kind, pts, body in records:
                if (kind == b'A') == (name == 'audio'):
                    # A packet straddling a second belongs entirely to its start.
                    n = str(pts // 1000000)
                    expected[n] = expected.get(n, b'') + kind + pts.to_bytes(8, 'big') + body
            digest = {s: hashlib.sha256(buf).hexdigest() for s, buf in expected.items()}
            self.assertEqual(source.report()[key], digest)
            self.assertEqual(viewer.report()[key], digest)
        self.assertEqual(set(source.report()['video_seconds_sha256']), {'0', '2'})
        self.assertEqual(source.report()['audio_frames'], 960)
        self.assertEqual(len(source.report()['audio_spans']), 1)

    def test_stale_or_overlapping_samples(self):
        timeline, _ = run(5, 9)
        for pts, gen, rev in [(1012500, 5, 9), (1015000, 4, 9), (1015000, 5, 8)]:
            with self.assertRaises(ValueError):
                timeline.add(struct.pack('>c3Q', b'A', pts, gen, rev) + b'abcd')

    def test_startup_forwards_progress_before_first_selection(self):
        timeline = Timeline(dynamic=True)
        timeline.change(dict(op='approved', generation=1, revision=0, enabled=False,
                             suspended=False, pts=0))
        trace = FeedbackTrace(60)
        empty = dict(op='playback', generation=1, received_pts_us=-1, decoded_pts_us=-1,
                     selected_pts_us=-1, pending=0, resyncs=0)
        self.assertEqual(trace.add(empty, timeline, 1.0), 1)
        self.assertIs(trace.fresh, False)
        timeline.add(struct.pack('>c3Q', b'I', 0, 1, 0) + picture(32, 33, 34, 19))
        # Receiving or decoding does not establish playout. PTS zero is a
        # genuine selected picture, distinct from the missing sentinel -1.
        for seq, decoded, selected in ((2, -1, -1), (3, 0, -1), (4, 0, 0)):
            msg = dict(empty, received_pts_us=0, decoded_pts_us=decoded, selected_pts_us=selected)
            self.assertEqual(trace.add(msg, timeline, 1.0 + (seq - 1) * .25), seq)
            self.assertEqual(trace.rows[-1][2:5], [0, decoded, selected])
            self.assertIs(trace.fresh, selected == 0)

    def test_pause_and_resume_require_a_new_selection(self):
        timeline, _ = run(5, 9)
        trace = FeedbackTrace(30)
        active = dict(op='playback', generation=5, received_pts_us=2000000, decoded_pts_us=2000000,
                      selected_pts_us=2000000, pending=0, resyncs=0)
        self.assertEqual(trace.add(active, timeline, 1.0), 1)
        self.assertIs(trace.fresh, True)
        timeline.change(dict(op='paused', generation=6))
        empty = dict(active, generation=6, received_pts_us=-1, decoded_pts_us=-1, selected_pts_us=-1)
        self.assertEqual(trace.add(empty, timeline, 1.25), 2)
        self.assertIs(trace.fresh, True)
        timeline.change(dict(op='resumed', generation=7, revision=9, pts=0, enabled=True))
        self.assertEqual(trace.add(dict(empty, generation=7), timeline, 1.5), 3)
        self.assertIs(trace.fresh, False)
        timeline.add(struct.pack('>c3Q', b'I', 3000000, 7, 0) + picture(32, 33, 34, 20))
        decoded = dict(empty, generation=7, received_pts_us=3000000, decoded_pts_us=3000000)
        self.assertEqual(trace.add(decoded, timeline, 1.75), 4)
        self.assertIs(trace.fresh, False)
        timeline.add(struct.pack('>c3Q', b'V', 3033333, 7, 0) + picture(1))
        selected = dict(active, generation=7, received_pts_us=3033333, decoded_pts_us=3033333,
                        selected_pts_us=3033333)
        self.assertEqual(trace.add(selected, timeline, 2.0), 5)
        self.assertIs(trace.fresh, True)
        # An actual IDR from the same generation is in bounds, but the
        # selection cursor must not move backwards to it.
        with self.assertRaises(ValueError):
            trace.add(dict(selected, selected_pts_us=3000000), timeline, 2.25)
        self.assertEqual(len(trace.rows), 5)

    def test_measurement_and_reset(self):
        timeline, _ = run(5, 9)
        trace = FeedbackTrace(60)
        msg = dict(op='playback', generation=5, received_pts_us=2000000, decoded_pts_us=966666,
                   selected_pts_us=900000, pending=1, resyncs=1)
        self.assertEqual(trace.add(msg, timeline, 1.0), 1)
        self.assertEqual(trace.rows[-1][-1], 1)
        for changes in (dict(decoded_pts_us=900000), dict(resyncs=0), dict(selected_pts_us=899999)):
            # Each malformed report terminates its own test session.
            bad = FeedbackTrace(60)
            bad.add(msg, timeline, 1.0)
            with self.assertRaises(ValueError):
                bad.add(dict(msg, **changes), timeline, 1.25)
        timeline.change(dict(op='paused', generation=6))
        paused = dict(msg, generation=6, received_pts_us=-1, decoded_pts_us=-1,
                      selected_pts_us=-1, pending=0, resyncs=0)
        self.assertEqual(trace.add(paused, timeline, 1.5), 2)
        self.assertEqual(trace.rows[-1][-1], 0)


if __name__ == '__main__':
    unittest.main()
