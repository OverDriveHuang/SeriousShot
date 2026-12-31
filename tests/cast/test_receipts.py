"""Offline adapter, chart receipt and playback contract checks. No sockets."""
import importlib.util
import json
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import fixture
import hold_receipts as adapter
import seal
from test_hold_receipts import packet

with patch.object(sys, 'path', [str(Path(__file__).resolve().parents[1]), *sys.path]):
    import windows_cast_ssc2 as windows


class ChartReceipts(unittest.TestCase):
    def line(self, obj):
        # Deliberately non-operational synthetic components. Never open a peer.
        text = fixture.worker.Invite('10.0.0.2', 10000, 10001, fixture.MEDIA,
                                    'a'*32, 'b'*64, 'c'*64).text()
        return json.loads(seal.receipt_line(json.dumps(obj), text))

    def test_fixed_windows_and_mac_offline(self):
        track = dict(video=360, audio=600, keys=6, video_sha256='d'*64, audio_sha256='e'*64)
        native = dict(track, decoded=360, elapsed_ms=5994.5,
                      last_output_ms=5985, last_output_lag_ms=-3.5)
        host = dict(media=fixture.MEDIA, protocol='offline', **track, ssc2=track,
                    applied=[dict(op='video_applied', status='applied', revision=2,
                                  generation=2, first_pts_us=0, target_bps=4000000,
                                  peak_bps=4000000, fps=30)], plans=[[2,2,4000000,30]],
                    gate_closed=True, worker_exit=0, protocols=['tcp','quic'],
                    audience=[[1,'request'],[1,'joined'],[1,'left']])
        guest = dict(track, native=native, queued_peak=100, protocol='quic',
                     finish_after_input_ms=2.5, media_span_ms=6000, max_lag_ms=1,
                     initialized_ms=150.5, dial_ms=3.6, delayed_ready_ms=2100)
        self.assertEqual(self.line(guest), guest)
        self.assertEqual(self.line(dict(sender=host, A=guest, B=guest))['sender'], host)

    def test_numeric_bounds_and_secret_rejection(self):
        for field in ('last_output_lag_ms', 'last_output_ms', 'delayed_ready_ms', 'elapsed_ms'):
            for value in (True, None, '0', {}, [], float('nan'), float('inf'), -float('inf'),
                          2**53, -2**53, 10**1000):
                with self.assertRaises(ValueError):
                    self.line({'native': {field: value}})
            if field != 'last_output_lag_ms':
                with self.assertRaises(ValueError):
                    self.line({field: -.1})
        for obj in (dict(sender='host'), dict(sender=[{}]), dict(sender=dict(ip='10.0.0.2')),
                    dict(sender=dict(secret='x')), dict(video_sha256='c'*64),
                    dict(video='untrusted'), dict(native=dict(decoded='x')),
                    dict(audio_seconds_sha256={'0':'b'*64}),
                    dict(ssc2=dict(per_second_video_count_bytes_audio_count_bytes={'0':[1,2,3,'x']}))):
            with self.assertRaises(ValueError):
                self.line(obj)
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            seal.receipt_line('{"native":{"video":1,"video":2}}', '')

    def test_early_scheduled_observation_limits(self):
        for key, upper in (('late_observation_frames', 180 * 48000), ('max_observation_lag_us', 8000)):
            for valid in (0,upper):
                self.line({'native': {key: valid}})
            for bad in (upper + 1, -1, True, 1.5, 'invalid', {}, []):
                with self.assertRaises(ValueError):
                    self.line({'native': {key: bad}})

    def test_feedback_shape(self):
        normal = [250, 1, 300000, 200000, 50000, 2, 0, 0]
        paused = [500, 2, -1, -1, -1, 0, 0, 0]
        self.line({seal.FEEDBACK: [normal, paused]})
        for pos, bad in ((0,-1), (1,0), (2,1000), (3,300001), (4,-2),
                         (5,4097), (6,2**31), (7,2), (7,True)):
            wrong = list(normal)
            wrong[pos] = bad
            with self.assertRaises(ValueError):
                self.line({seal.FEEDBACK: [wrong]})

    def test_windows_native_report_and_playback_trace(self):
        # Invoke W's actual pure Python readers on synthetic SSC2 data. These
        # assertions do not depend on a Windows package, driver or decoder.
        track = windows.Timeline(dynamic=True)
        trace = windows.FeedbackTrace(30)
        def feedback(pts, selected, now):
            item = dict(op='playback', generation=track.generation, received_pts_us=pts,
                        decoded_pts_us=pts, selected_pts_us=selected, pending=0, resyncs=0)
            return trace.add(item, track, now)

        track.change(dict(op='approved', generation=1, revision=2, enabled=True,
                          pts=3_000_000, suspended=False))
        self.assertEqual(feedback(-1, -1, 1), 1)
        self.assertFalse(trace.fresh)
        for kind in (b'I', b'A'):
            local = fixture.encode_packet(packet(kind, 3_500_000), 1, 2, capture=3)
            track.add(fixture.worker.local_media(local)[0])
        feedback(3_500_000, -1, 1.25)
        self.assertFalse(trace.fresh)
        feedback(3_500_000, 3_500_000, 1.5)
        self.assertTrue(trace.fresh)
        track.change(dict(op='paused', generation=2))
        feedback(-1, -1, 2)
        self.assertTrue(trace.fresh)
        self.assertFalse(trace.check.status(3.1, 30, suspended=True)[0])
        track.change(dict(op='resumed', generation=3, revision=5, enabled=True, pts=9_000_000))
        feedback(-1, -1, 15)
        self.assertFalse(trace.fresh)
        for kind in (b'I', b'A'):
            local = fixture.encode_packet(packet(kind, 30_000_000), 3, 5, capture=5)
            track.add(fixture.worker.local_media(local)[0])
        feedback(30_000_000, 30_000_000, 15.25)
        self.assertTrue(trace.fresh)
        report = track.report()
        names = ('drained stale_outputs first_pts_us last_pts_us decoded_pts_us selected_pts_us '
                 'audio_pts_us peak_pending late mix_events pauses resumes muted_input muted_copies '
                 'starts unequal_input unequal_output resyncs stale_group slow_frames stall_ms stall_at_us '
                 'slow_idr_us slow_selected_us stall_idr_us stall_selected_us slow_next_us stall_next_us '
                 'max_gap_ms last_late_ms slow_zero_ms stall_zero_ms').split()
        native = {key: 0 for key in names}
        rows = [dict(s=s, frames=48000, quiet=4800, windows=4, peak=1000, quiet_peak=0,
                     hz440=1000, hz880=0 if s == 6 else 1000) for s in (6,9,10,11,12)]
        native.update(op='receipt', listener='B', generation=3, first_pts_us=3_500_000, decoded=2,
                      selected=2, copied=960, mute_at=-1, unmute_at=-1, input=rows,
                      played=[dict(row, copied=row['frames'], samples=row['frames']) for row in rows])
        for field in ('video','keys','audio','audio_frames','video_sha256','audio_sha256'):
            native[field] = report[field]
        accepted = windows.receipt(native, 'B', report)
        result = dict(listener='B', media=fixture.MEDIA, protocol='tcp', ssc2=report, native=accepted,
                      feedback=len(trace.rows), initialized_ms=120.1, dial_ms=2.5, worker_exit=0)
        result[seal.FEEDBACK] = trace.rows
        relayed = self.line(dict(B=result))
        self.assertEqual(relayed['B'][seal.FEEDBACK], trace.rows)
        self.assertEqual(relayed['B']['ssc2']['video_seconds_sha256'], report['video_seconds_sha256'])


class RecoveryWindow(unittest.TestCase):
    def test_one_missing_peer_does_not_own_another_peers_receipt(self):
        from test_budget import admitted, sample, train
        # A stays live. B and C probe together but C never returns a tail.
        for span in (.90, .95, .98, 1.00, 1.49):
            budget = admitted(3)
            for i in range(1, 5):
                sample(budget, i/4, 24_000_000, decode=(1,2))
            self.assertEqual(set(budget.paused), {1,2})
            for start in (2, 4):
                attempt, replies = train(budget, start, 100_000_000, missing=(2,))
                # Only a qualified first-round candidate can enter the paired second.
                self.assertEqual(set(attempt.keys), {1} if start == 4 and span < 1 else {1,2})
                self.assertEqual(set(replies), {1})
                now = start+span
                for i in range(501):
                    budget.receipts.add(now-(500-i)*.002, 256, True)
                result = budget.finish_probe(now, attempt, replies)
                self.assertEqual(result, start == 4 and span < 1)
                self.assertIn(2, budget.paused)
                self.assertNotIn(2, budget.probes)
            self.assertEqual(1 in budget.paused, span >= 1)


class Adapter(unittest.TestCase):
    def test_verified_viewer_only(self):
        with self.assertRaises(ValueError):
            adapter.install(SimpleNamespace(__file__=__file__))
        worker = self.module()
        with patch.dict(sys.modules, {'network_worker':worker}):
            self.assertIs(adapter._load(), worker)
        before = (worker.Viewer.progress, worker.Viewer.heartbeat, worker.Viewer.probe,
                  worker.Viewer.connect, worker.Viewer.apply, worker.Viewer.post)
        adapter.install(worker)
        with self.assertRaises(ValueError):
            worker.Host({})
        with self.assertRaises(ValueError):
            adapter.install(worker)
        self.assertEqual(before, (worker.Viewer.progress, worker.Viewer.heartbeat, worker.Viewer.probe,
                                  worker.Viewer.connect, worker.Viewer.apply, worker.Viewer.post))

    def module(self):
        spec = importlib.util.spec_from_file_location('network_worker', fixture.worker.__file__)
        worker = importlib.util.module_from_spec(spec)
        with patch.dict(sys.modules, {spec.name:worker}):
            spec.loader.exec_module(worker)
        return worker

    def test_one_deadline_per_viewer_and_real_flush(self):
        worker = self.module()
        adapter.install(worker)
        now = 0.
        def call_at(deadline, cb):
            handle = SimpleNamespace(deadline=deadline, callback=cb, canceled=False)
            handle.cancel = lambda: setattr(handle, 'canceled', True)
            return handle
        loop = SimpleNamespace(time=lambda:now, call_at=call_at)
        def peer():
            viewer = object.__new__(worker.Viewer)
            viewer.dynamic = viewer.approved = True
            viewer.received = {worker.AUDIO:0,worker.VIDEO:0}
            viewer.reported, viewer.receipts, viewer.delayed = 0, {}, None
            viewer.last_video = adapter.TRIGGER_US-1
            viewer.acks = []
            viewer.post = lambda op, **data: viewer.acks.append((op,data))
            return viewer
        a, b = peer(), peer()
        with patch.object(adapter.asyncio, 'get_running_loop', return_value=loop):
            a.acknowledge(worker.VIDEO, 1, 4096)
            self.assertEqual(len(a.acks), 1)
            a.last_video = adapter.TRIGGER_US
            a.acknowledge(worker.VIDEO, 1, 4096)
            self.assertEqual(a.delayed.deadline, 15)
            now = 1.
            b.last_video = adapter.TRIGGER_US+1
            b.acknowledge(worker.VIDEO, 1, 4096)
            self.assertEqual(b.delayed.deadline, 16)
            first = a.delayed
            a.acknowledge(worker.AUDIO, 1, 385)
            a.acknowledge(worker.VIDEO, 1, 4096)
            self.assertTrue(first.canceled)
            self.assertEqual(a.delayed.deadline, 15)
            now = 15.
            a.delayed.callback()
            self.assertEqual([d['bytes'] for _,d in a.acks], [4096,12288,385])
            self.assertFalse(a.receipts or b.acks)
            self.assertIsNone(a.delayed)
            a.acknowledge(worker.VIDEO, 3, 4096)
            self.assertEqual(a.acks[-1][1],dict(generation=3, lane=worker.VIDEO, bytes=16384))
            now = 16.
            b.delayed.callback()
            self.assertEqual(len(b.acks), 1)


def replay(reference, floor, mode):
    """Deterministic scheduling comparison. Modify an in-memory instance only."""
    w = fixture.worker
    b = w.Budget(reference, floor, reference > 4_000_000, 30)
    for key in (0,1):
        b.request(0, key)
        ticket = b.allow(0, key)
        w.require(b.confirm(0, key, ticket) and b.joined(0, key, ticket))
    b.sound(0, True)
    for at in (13.25, 13.5):
        b.tick(at, .25, {key:w.Sample(0, .20, True, False, 500000, .001)
                         for key in (0,1)}, 0)
    w.require(b.frozen)
    increases = []
    for t in range(28, 63, 2):
        # Both drained. Only A has a recent low-backlog RTT at t=28.
        train = b.begin_probe(t, [0] if t == 28 else [0,1])
        replies = {key:w.Reply(train.token, t+.0007, t+.0015, .0005, key,
                              b.stream[key], True, not (mode=='slow' and key==1))
                   for key in train.keys}
        if not b.frozen:
            for i in range(500):
                b.receipts.add(t+.01-(499-i)*.002, 400, True)
        previous = set(b.probes)
        ok = b.finish_probe(t+.01, train, replies)
        if t == 28:
            w.require(not ok)
            continue
        if t == 30:
            w.require(ok and not b.frozen and set(b.paused) == {1})
        if not b.paused:
            return dict(resumed_s=t, increases=increases)
        if mode != 'baseline' and any(key not in previous and shared >= b.target+b.audio
                                      for key, (_,_,shared) in b.probes.items()):
            # Hypothetical postponement of optional upward steps, never a
            # new receipt or a waiver of either round of the real proof.
            b.retry_after = max(b.retry_after, train.at+3.5)
        for step in range(8):
            at = t+.02+step*.25
            if at < 30.26:
                continue
            if mode == 'pressure' and t == 32:
                b.tick(at, .25, {0:w.Sample(0, .20, True, False, 500000, .001)}, 0)
                if step == 1:
                    w.require(b.frozen)
                    return dict(paused_s=at, increases=increases)
            else:
                prior = b.target
                b.tick(at, .25, {0:w.Sample(44000, .001, True, False, 0, .0005)}, 0)
                b.promote(at)
                if b.target != prior:
                    increases.append(b.target)
    return dict(resumed_s=None, increases=increases)


if __name__ == '__main__':
    if sys.argv[1:] == ['--probe-replay']:
        for ref, floor in ((4_000_000,1_000_000), (16_000_000,2_500_000)):
            for mode in ('baseline', 'delay', 'slow', 'pressure'):
                print(json.dumps(dict(reference_bps=ref, mode=mode, **replay(ref, floor, mode))))
    else:
        unittest.main(verbosity=2)
