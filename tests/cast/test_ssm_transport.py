"""Sunshine video and Opus tests; set HDRSHOT_SSM_TEST_LIBRARY to enable native/loopback tests."""

import asyncio
from contextlib import AsyncExitStack, contextmanager
import ctypes
import os
from pathlib import Path
import secrets
import socket
import struct
import sys
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, call, patch

import fixture
from fixture import worker
import ssm_transport as ssm
from opus_cases import OpusCases, ProfileCases, opus_record, tone, reference

LIBRARY = os.environ.get('HDRSHOT_SSM_TEST_LIBRARY')
LOCAL = dict(ip=fixture.LOOP, prefix=8)
KEY = bytes(range(16))
PARAMETERS = b''.join(b'\0\0\0\1' + bytes((v, 1, 0x80)) for v in (64, 66, 68))
IDR = b'\0\0\1\x46\x01\x50' + PARAMETERS + b'\0\0\1\x4e\x01\x90\0\0\1\x26\x01\x80'
DELTA = b'\0\0\1\x02\x01\x80'
PCM = b'\0' * 1920
CAPTURE_HEADER = struct.Struct('<4sIIIIQQQQ')


def cipher_shard(serial, frame):
    shard = bytearray(ssm.SHARD)
    ssm.SEQ.pack_into(shard, 2, serial & 0xffff)
    ssm.FRAME.pack_into(shard, 20, frame)
    return shard


def media(kind, pts, payload):
    return worker.MEDIA.pack(kind, pts) + payload


class Wire(unittest.TestCase):
    def test_authentication_then_bounded_replay(self):
        sender, receiver = ssm.VideoCipher(KEY), ssm.VideoCipher(KEY)

        def encrypted(serial, frame=1):
            return sender.seal(bytes(cipher_shard(serial, frame)), serial, frame)

        zero = encrypted(0)
        corrupted = encrypted(4001)
        self.assertIsNone(receiver.open(corrupted[:-1] + bytes((corrupted[-1] ^ 1,))))
        self.assertIsNone(receiver.open(zero[:12] + ssm.FRAME.pack(2) + zero[16:]))
        self.assertIsNone(receiver.open(zero + b'0'))
        self.assertIsNone(ssm.VideoCipher(bytes(reversed(KEY))).open(zero))
        self.assertEqual(receiver.open(zero), cipher_shard(0, 1))
        self.assertEqual(receiver.open(encrypted(2)), cipher_shard(2, 1))
        self.assertEqual(receiver.open(encrypted(1)), cipher_shard(1, 1))
        self.assertIsNone(receiver.open(encrypted(1)))
        rollover = 65536
        self.assertEqual(receiver.open(encrypted(rollover, 2)), cipher_shard(rollover, 2))
        self.assertIsNone(receiver.open(zero))

    def test_ack_only_credits_matched_current_complete_units(self):
        progress = []
        host = SimpleNamespace(video=ssm, invite=SimpleNamespace(room='0' * 32),
                               plan=dict(generation=9), members={}, stopping=False,
                               changed=asyncio.Event(), check_stop=lambda: False,
                               receipt=lambda now, size: progress.append(size))
        member = worker.Member(host, SimpleNamespace(inputs={0: None}))
        host.members[member.ticket] = member
        host.budget = SimpleNamespace(frozen=False, active={member.ticket}, paused={},
                                      stream={member.ticket: 2})
        member.active, member.generation = True, 2
        seat = worker.Admission(member.ticket, 9, 2, 4, 0, 1, 1, True)
        member.admission = seat
        now = worker.NOW()
        member.video_receipts.update({
            1: worker.VideoReceipt(now, 9, 300, 2080, True),
            2: worker.VideoReceipt(now, 9, 50, 2080, False),
            3: worker.VideoReceipt(now, 9, 400, 2080, True),
        })

        def ack(frame, size, generation=2):
            member.accept_video_ack(dict(op='video_ack', generation=generation, frame=frame,
                                         bytes=size, **member.binding), now)

        ack(1, 300, generation=1)
        ack(1, 301)
        ack(8, 400)
        self.assertEqual(member.video_net, 0)
        ack(2, 50)
        self.assertIn(1, member.video_receipts)
        self.assertEqual(member.video_net, 50)
        ack(2, 50)
        ack(3, 400)
        ack(1, 300)
        self.assertEqual((member.video_net, member.video_wire), (450, 4160))
        self.assertEqual(progress, [2080, 2080])
        packet = worker.SSC2.pack(b'V', 500, 9, 0) + DELTA
        outgoing = worker.Outgoing(now, packet, 9, 2, worker.VIDEO, 4, 500, 0, seat, 4,
                                   udp_bytes=1040)
        member.queue.append(outgoing)
        member.start = 1
        member.video_path = SimpleNamespace(can_ack=lambda: False)
        ack(4, len(DELTA))
        self.assertFalse(outgoing.early_ack)
        member.video_path.can_ack = lambda: True
        ack(4, len(DELTA), generation=1)
        ack(5, len(DELTA))
        ack(4, len(DELTA) + 1)
        self.assertFalse(outgoing.early_ack)

        def report(pts, generation=2):
            return member.accept_playback(dict(
                op='playback', seq=1, generation=generation, received_pts_us=pts,
                decoded_pts_us=-1, selected_pts_us=-1, pending=1, resyncs=0,
                **member.binding), now)

        with self.assertRaises(ValueError):
            report(500)
        ack(4, len(DELTA))
        self.assertTrue(outgoing.early_ack)
        self.assertFalse(report(500, generation=1))
        with self.assertRaises(ValueError):
            report(501)
        self.assertTrue(report(500))
        self.assertEqual(member.video_net, 450)
        self.assertEqual(member.video_pts, -1)

    def test_close_prevents_a_prepared_datagram(self):
        class Socket:
            def sendto(self, *args):
                raise AssertionError('closed generation submitted a datagram')

            def getsockname(self):
                return fixture.LOOP, 55001

            def close(self):
                pass

        path = ssm.SendPath(None, Socket(), fixture.LOOP, 0)
        path.endpoint = (fixture.LOOP, 55002)
        path.shards = bytes(cipher_shard(0, 1))
        self.assertFalse(path.send_one(1, lambda: False))
        self.assertEqual(path.serial, 0)
        self.assertIsNotNone(path.pending)
        path.close()
        self.assertIsNone(path.pending)
        self.assertIsNone(path.cipher)


class HostTrace(unittest.TestCase):
    """Production host IPC and sender, with an in-memory clock, links and datagrams."""
    FIELDS = set('sec span_ms missing udp source_seen source_ok source_bytes source_idr '
                 'source_pts_us queued cleared partial refused saturated queue_peak wait_us '
                 'gate_denied blocked shards wire_bytes sent sent_bytes sent_idr sent_pts_us '
                 'acked ack_bytes active paused generation revision fps target_bps changes '
                 'admissions switches transitions routes pressure slow late adjustments reason'.split())

    def setUp(self):
        self.ms = 250
        self.serial = 0
        self.enterContext(patch.object(worker, 'NOW', lambda: 10 + self.ms / 1000))
        self.clock = self.enterContext(patch.object(worker, 'time'))
        self.clock.time_ns.side_effect = lambda: (100000 + self.ms) * 1000000
        self.clock.monotonic_ns.side_effect = lambda: self.ms * 1000000
        self.enterContext(patch.object(worker.Member, 'open_video'))
        self.output = self.enterContext(patch.object(worker, 'output'))
        self.gate = fixture.Gate()
        self.addCleanup(self.gate.close)
        self.options = dict(fixture.host_options(fixture.MEDIA, self.gate), ip='192.0.2.1', prefix=24)

    def start(self, video=None):
        self.host = worker.Host(self.options, video=video)
        self.addCleanup(self.host.gate.close)
        self.host.invite = SimpleNamespace(room='0' * 32)

    def join(self):
        link = SimpleNamespace(inputs={0: None}, pending=lambda: 0, submit=Mock())
        member = worker.Member(self.host, link)
        key, b, now = member.ticket, self.host.budget, worker.NOW()
        self.host.members[key] = member
        b.request(now, key)
        seq = b.allow(now, key)
        self.assertTrue(b.confirm(now, key, seq))
        self.assertTrue(b.joined(now, key, seq))
        member.active, member.generation = True, 1
        self.host.reconcile(joining=member)
        if self.host.video:
            sock = Mock()
            sock.getsockname.return_value = fixture.LOOP, 55001
            sock.sendto.return_value = ssm.UDP_BYTES
            path = member.video_path = ssm.SendPath(ssm.Native(LIBRARY), sock, fixture.LOOP, now)
            path.endpoint = fixture.LOOP, 55002
            self.addCleanup(path.close)
        return member

    def poll(self, epoch=1):
        self.serial += 1
        keys = dict(session=self.host.session, serial=self.serial, epoch=epoch)
        before = self.output.call_count
        self.assertTrue(self.host.command(worker.control('trace', **keys)))
        self.assertEqual(self.output.call_count, before + 1)
        payload = self.output.call_args.args[0]
        self.assertLess(len(payload), 4096)
        item = worker.unpack(payload)
        row = item.pop('sample')
        self.assertEqual(item, dict(op='trace', **keys))
        if row:
            self.assertEqual(set(row), self.FIELDS)
            self.assertTrue(all(type(x) is int and 0 <= x < 2**53 for x in row.values()))
        return row

    def push(self, pts, size=1600, generation=None, marker=None):
        plan = self.host.plan
        packet = worker.SSC2.pack(b'i', pts, generation or plan['generation'],
                                  marker or plan['revision']) + IDR.ljust(size, b'\xa5')
        self.assertTrue(self.host.command(packet))

    def ack(self, member, frame=1, size=1600, generation=1):
        member.accept_video_ack(dict(op='video_ack', generation=generation, frame=frame,
                                     bytes=size, **member.binding), worker.NOW())

    def test_local_only_lifecycle_idle_gap_and_rollover(self):
        self.start()
        peer = self.join()
        self.push(1)
        self.assertIsNone(self.host.trace)
        self.clock.time_ns.assert_not_called()
        self.clock.monotonic_ns.assert_not_called()
        self.assertEqual(self.poll(), {})
        session = self.host.session
        before = self.output.call_count
        for item in (dict(serial=1, epoch=0), dict(serial=2, epoch=2),
                     dict(serial=True, epoch=1), dict(serial=2, epoch=True),
                     dict(serial=2, epoch=2**53), dict(serial=2, epoch=1, extra='ignored'),
                     dict(serial=2, epoch=0, session='wrong'), dict(serial=2)):
            data = worker.control('trace', **dict({'session': session}, **item))
            self.assertTrue(self.host.command(data))
        self.assertEqual(self.output.call_count, before)
        self.assertEqual((self.host.serial, self.host.trace_serial), (0, 1))
        self.ms = 999
        self.assertEqual(self.poll(), {})
        self.ms = 1000
        self.assertTrue(peer.write_media())
        row = self.poll()
        self.assertEqual((row['sec'], row['span_ms'], row['active'], row['queue_peak'],
                          row['source_ok'], row['sent']), (100, 750, 1, 1, 0, 0))
        self.ms = 3000
        row = self.poll()
        self.assertEqual((row['sec'], row['span_ms'], row['missing'], row['udp'], row['sent'],
                          row['sent_pts_us'], row['wait_us']), (101, 1000, 0, 0, 1, 1, 750000))
        row = self.poll()
        self.assertEqual((row['sec'], row['fps'], row['queue_peak'], row['sent']), (102, 60, 0, 0))
        self.assertEqual(self.poll(), {})
        self.clock.time_ns.assert_called_once()
        self.ms = 10000000
        retained = [self.poll() for _ in range(8)]
        self.assertEqual([r['sec'] for r in retained], list(range(10092, 10100)))
        self.assertEqual([r['missing'] for r in retained], [9989] + [0] * 7)
        self.assertEqual(self.poll(), {})
        self.assertEqual(self.poll(0), {})
        self.assertIsNone(self.host.budget.trace)
        self.host.command(worker.control('trace', serial=90, epoch=1, session=session))
        self.assertIsNone(self.host.trace)
        self.assertEqual(self.poll(3), {})
        self.host.stopping = True
        self.ms += 2000
        self.assertEqual(self.poll(3), {})

    def test_corrupt_local_controls_cannot_be_classified_as_diagnostics(self):
        self.start()
        self.poll()
        for data in (b'{"op":"trace","epoch":0,"epoch":1}', b'{"epoch":1,"op":"trace",',
                     b'{"op":"trace","session":"' + b'a' * 4096 + b'"}',
                     b'{"op":"stop","op":"stop"}', b'{"op":"trace","op":"stop"}',
                     b'{"op":"stop","op":"trace"}', b'{"op":"trace","session":"\xff"}'):
            with self.subTest(data=data[:48]), self.assertRaises(ValueError):
                self.host.command(data)
        self.assertEqual(self.output.call_count, 1)
        self.assertEqual(self.host.trace_serial, 1)

    def test_diagnostic_failures_do_not_change_sender_or_invent_empty_seconds(self):
        self.start()
        peer = self.join()
        self.poll()
        self.push(11)
        with patch.object(self.clock, 'monotonic_ns', side_effect=OSError()):
            self.assertTrue(peer.write_media())
        self.ms = 1000
        self.assertEqual(self.poll(), {})
        self.push(12)
        self.assertTrue(peer.write_media())
        self.ms = 2000
        self.output.side_effect = BrokenPipeError()
        self.assertTrue(self.host.command(worker.control(
            'trace', serial=3, epoch=1, session=self.host.session)))
        self.serial = 3
        self.output.side_effect = None
        row = self.poll()
        self.assertEqual((row['sec'], row['missing'], row['sent'], row['sent_pts_us']),
                         (101, 1, 1, 12))
        self.assertEqual(peer.link.submit.call_count, 2)
        self.assertTrue(peer.active)
        self.assertFalse(self.host.stopping)

    def test_legacy_fragments_and_one_pressure_vote_per_report(self):
        self.start()
        self.poll()
        peer = self.join()
        self.push(10, 20000)
        self.assertTrue(peer.write_media())
        self.ms = 1000
        row = self.poll()
        self.assertEqual((row['udp'], row['sent'], row['shards'], row['wire_bytes']),
                         (0, 0, 1, worker.WIRE))
        self.assertTrue(peer.write_media())
        peer.accept_playback(dict(op='playback', **peer.binding, generation=1, seq=1,
                                  received_pts_us=10, decoded_pts_us=-1, selected_pts_us=-1,
                                  pending=99, resyncs=0), worker.NOW())
        self.host.sample(worker.NOW())
        self.ms += 250
        self.host.sample(worker.NOW())
        self.assertTrue(peer.suspended)
        self.ms = 2000
        row = self.poll()
        self.assertEqual((row['sent'], row['sent_bytes'], row['acked'], row['shards']),
                         (1, 20000, 0, 1))
        self.assertEqual((row['slow'], row['late'], row['pressure'], row['adjustments'],
                          row['reason'], row['paused'], row['transitions']), (2, 1, 1, 1, 6, 1, 1))
        self.assertEqual((row['fps'], row['target_bps'], row['active']), (0, 0, 1))

    def test_fresh_encoder_failures_only_count_effective_adjustments(self):
        self.start()
        self.join()
        self.poll()

        def failed():
            plan = self.host.plan
            report = worker.control('video_applied', session=self.host.session,
                                    status='encoder_failed', first_pts_us=-1,
                                    **{k: plan[k] for k in ('revision', 'generation',
                                                             'target_bps', 'peak_bps', 'fps')})
            self.assertTrue(self.host.command(report))
            self.assertTrue(self.host.command(report))  # Now a stale revision.

        failed()
        failed()
        self.ms = 1000
        row = self.poll()
        self.assertEqual((row['adjustments'], row['reason'], row['fps'], row['changes'],
                          row['switches'], row['pressure']), (2, 4, 15, 2, 2, 0))
        failed()
        self.ms = 2000
        row = self.poll()
        self.assertEqual((row['adjustments'], row['reason'], row['fps'], row['paused']),
                         (1, 5, 0, 1))
        self.ms += 1000
        row = self.poll()
        self.assertEqual((row['adjustments'], row['reason'], row['fps'], row['paused']),
                         (0, 0, 0, 1))

    def test_direct_epoch_change_discards_old_buckets_and_late_requests(self):
        self.start()
        peer = self.join()
        self.poll()
        self.push(7)
        self.assertTrue(peer.write_media())
        self.ms = 1250
        self.assertEqual(self.poll(3), {})
        before = self.output.call_count
        for serial, epoch in ((1, 0), (2, 5), (3, 1)):
            self.host.command(worker.control('trace', serial=serial, epoch=epoch,
                                             session=self.host.session))
        self.assertEqual(self.output.call_count, before)
        self.ms = 2000
        row = self.poll(3)
        self.assertEqual((row['sec'], row['span_ms'], row['active'], row['sent'],
                          row['source_seen'], row['source_pts_us']), (101, 750, 1, 0, 0, 0))

    @unittest.skipUnless(LIBRARY, 'native packetizer and Opus')
    def test_revalidated_still_does_not_relabel_inflight_media_or_audio(self):
        self.enterContext(patch.object(ssm, 'native', ssm.Native(LIBRARY), create=True))
        # Same local units and times as moonlight_static_approval in the Qt
        # queue test. The worker sees the frozen output marker, never a pixel age.
        image = PARAMETERS + b'\0\0\0\1\x26\1\x80'

        def video(pts, marker, key=True):
            unit = media(b'I', pts, image) if key else media(b'V', pts, b'\0' + DELTA)
            return fixture.encode_packet(unit, 2, 0, capture=marker)

        def deliver(record, *viewers):
            self.assertTrue(self.host.command(record))
            self.assertEqual({p for p in self.host.members.values() if p.queue}, set(viewers))
            for peer in viewers:
                self.assertTrue(peer.write_media())
                self.assertFalse(peer.queue)
                self.assertTrue(peer.admission.committed)

        def sound(pts, floor, *viewers):
            record = fixture.encode_packet(media(b'A', pts, PCM), 2, 1, floor=floor)
            self.assertTrue(self.host.command(record))
            self.host.opus.finish()
            self.assertEqual({p for p in self.host.members.values() if p.queue}, set(viewers))
            for peer in viewers:
                self.assertEqual([(p.pts, p.evidence) for p in peer.queue],
                                 [(pts, floor), (pts + 7500, floor)])
                self.assertTrue(peer.write_media())
                self.assertTrue(peer.write_media())
                self.assertFalse(peer.queue)

        for delay in (100000, 200000):
            with self.subTest(delay_us=delay):
                self.gate.byte[0] = 0
                self.start(ssm)
                self.addCleanup(self.host.opus.clear)
                self.assertTrue(self.host.command(worker.control(
                    'audio_state', session=self.host.session, revision=1, through=0, pts=0, enabled=True)))
                self.gate.byte[0] = 1
                self.assertFalse(self.host.check_stop())

                source = 500000
                first = source + delay + 1
                a = self.join()
                deliver(video(source, 2), a)
                self.ms += delay // 1000
                b = self.join()
                self.assertEqual((b.admission.source, b.admission.marker), (2, 3))
                self.assertFalse(self.host.plan['request_idr'])
                deliver(video(first - 1, 2), a)  # Older A-only IDR returns after B's approval.
                self.assertIsNone(b.admission.minimum)
                inflight = video(first, 3)
                c = self.join()
                self.assertEqual((c.admission.source, c.admission.marker), (2, 4))
                deliver(inflight, a, b)
                self.assertEqual((b.admission.minimum, b.admission.start), (first, first))
                self.assertIsNone(c.admission.minimum)
                sound(first + 10000, first - 1, a)
                sound(first + 20000, first, a, b)

                deliver(video(first + 33333, 4, False), a, b)
                endpoint, c.video_path.endpoint = c.video_path.endpoint, None
                deliver(video(first + 66667, 4), a, b)
                c.video_path.endpoint = endpoint
                deliver(video(first + 100000, 4, False), a, b)
                self.assertIsNone(c.admission.start)
                deliver(video(first + 133333, 4), a, b, c)

                # Revoking B discards its queued image. A second ticket must
                # wait for another eligible IDR, even if the old path was open.
                self.assertTrue(self.host.command(video(first + 166667, 4, False)))
                self.assertTrue(b.queue)
                self.assertTrue(self.host.command(worker.control('remove', id=b.ticket)))
                self.assertFalse(b.queue or b.write_media())
                self.assertTrue(a.write_media() and c.write_media())
                again = self.join()
                self.assertNotEqual(again.ticket, b.ticket)
                self.assertEqual((again.admission.source, again.admission.marker), (2, 5))
                deliver(video(first + 200000, 4), a, c)
                deliver(video(first + 233333, 5, False), a, c)
                deliver(video(first + 266667, 5), a, c, again)
                self.gate.byte[0] = 2
                deliver(video(first + 300000, 5))
                self.assertTrue(self.host.stopping)

    @unittest.skipUnless(LIBRARY, 'native packetizer')
    def test_two_viewers_partial_parity_and_single_credit(self):
        self.start(ssm)
        self.poll()
        a, b = self.join(), self.join()
        self.push(11, generation=1)
        self.push(11, marker=1)
        self.push(11)
        self.push(11)
        self.assertEqual((a.video_queued, b.video_queued), (1, 1))
        a.video_path.socket.sendto.side_effect = [ssm.UDP_BYTES] * 2 + [BlockingIOError(), ssm.UDP_BYTES]
        self.ack(a)  # No shard sent.
        self.assertTrue(a.write_media())
        self.assertEqual((a.video_path.count, a.video_path.next_shard), (3, 2))
        self.assertFalse(a.queue[0].early_ack)
        self.ack(a)
        self.ack(a)
        self.assertTrue(a.queue[0].early_ack)
        self.assertTrue(b.write_media())
        self.ack(b, size=1599)
        self.ack(b)
        self.ack(b)
        self.ms = 1000
        row = self.poll()
        self.assertEqual((row['source_seen'], row['source_ok'], row['source_bytes'],
                          row['source_idr'], row['source_pts_us']), (4, 1, 1600, 1, 11))
        self.assertEqual((row['udp'], row['active'], row['admissions'], row['changes'],
                          row['switches'], row['adjustments']), (1, 2, 2, 2, 1, 0))
        self.assertEqual((row['queued'], row['queue_peak'], row['shards'], row['wire_bytes'],
                          row['sent'], row['sent_bytes'], row['acked'], row['blocked'],
                          row['gate_denied']), (2, 1, 5, 5 * ssm.UDP_BYTES, 1, 1600, 1, 1, 0))
        self.assertTrue(a.write_media())
        self.ack(a)
        self.ms = 2000
        row = self.poll()
        self.assertEqual((row['shards'], row['wire_bytes'], row['sent'], row['sent_idr'],
                          row['acked'], row['ack_bytes'], row['sent_pts_us'], row['wait_us']),
                         (1, ssm.UDP_BYTES, 1, 1, 1, 1600, 11, 750000))

    @unittest.skipUnless(LIBRARY, 'native packetizer')
    def test_epoch_fences_early_and_late_receipts_without_affecting_budget(self):
        self.start(ssm)
        self.poll()
        peer = self.join()
        self.push(1)
        self.assertTrue(peer.write_media())
        self.push(2)
        peer.video_path.socket.sendto.side_effect = [ssm.UDP_BYTES] * 2 + [BlockingIOError(), ssm.UDP_BYTES]
        self.assertTrue(peer.write_media())
        self.ack(peer, 2)
        self.assertEqual(self.poll(0), {})
        self.assertEqual(self.poll(3), {})
        self.ack(peer)
        self.ack(peer, 2)
        self.assertTrue(peer.write_media())
        self.assertEqual(peer.video_net, 3200)
        self.ms = 1000
        row = self.poll(3)
        self.assertEqual((row['source_seen'], row['queued'], row['shards'], row['sent'],
                          row['acked'], row['ack_bytes']), (0, 0, 1, 1, 0, 0))

    @unittest.skipUnless(LIBRARY, 'native packetizer')
    def test_final_gate_is_not_blocking_and_partial_clear_is_not_sent(self):
        self.start(ssm)
        peer = self.join()
        self.poll()
        self.push(1)
        submit = peer.video_path.socket.sendto
        # Parent stop, pre-stage and the three existing per-shard checks.
        with patch.object(self.host, 'read_gate', side_effect=[0, 0, 0, 0, 2]) as gate:
            self.assertTrue(peer.write_media())
            self.assertEqual((gate.call_count, submit.call_count), (5, 2))
        self.ack(peer)
        self.host.reconcile(refresh=True)
        self.ack(peer)
        self.assertFalse(peer.queue)
        self.ms = 1000
        row = self.poll()
        self.assertEqual((row['gate_denied'], row['blocked'], row['cleared'], row['partial'],
                          row['shards'], row['sent'], row['acked']), (1, 0, 1, 1, 2, 0, 0))
        self.assertEqual((row['transitions'], row['switches'], row['generation']), (1, 1, 3))

    @unittest.skipUnless(LIBRARY, 'native packetizer')
    def test_saturation_and_hard_handoff_failure_are_local_to_one_copy(self):
        self.start(ssm)
        a, b = self.join(), self.join()
        self.poll()
        for i in range(1, 8):
            self.push(i)
            self.assertTrue(b.write_media())
        self.assertFalse(a.queue)
        self.assertEqual((a.generation, b.generation), (2, 1))
        self.push(8)  # A has no confirmed endpoint after its local reset.
        self.assertTrue(a.write_control())
        b.video_path.socket.sendto.side_effect = [ssm.UDP_BYTES, ssm.UDP_BYTES, OSError()]
        self.host.dispatch(worker.NOW())
        self.assertTrue(b.closed.is_set())
        self.assertFalse(a.closed.is_set())
        self.ms = 1000
        row = self.poll()
        self.assertEqual((row['source_ok'], row['queued'], row['refused'], row['saturated'],
                          row['queue_peak'], row['cleared'], row['partial']), (8, 14, 2, 1, 6, 7, 1))
        self.assertEqual((row['active'], row['transitions'], row['switches'], row['sent'],
                          row['shards'], row['blocked'], row['gate_denied']), (1, 1, 0, 7, 23, 0, 0))

    @unittest.skipUnless(LIBRARY, 'native packetizer')
    def test_final_shard_crosses_boundary_inside_one_dispatch(self):
        self.start(ssm)
        peer = self.join()
        self.poll()
        self.push(13)
        self.ms = 999
        attempts = []

        def send(packet, target):
            attempts.append(len(packet))
            if len(attempts) == 3:
                self.ms = 1000
            return len(packet)

        peer.video_path.socket.sendto.side_effect = send
        self.assertTrue(peer.write_media())
        self.assertEqual(attempts, [ssm.UDP_BYTES] * 3)
        before = self.poll()
        self.ms = 2000
        after = self.poll()
        self.assertEqual((before['shards'], before['sent'], before['sent_bytes']), (2, 0, 0))
        self.assertEqual((after['shards'], after['sent'], after['sent_bytes']), (1, 1, 1600))


class ViewerFixture:
    def viewer(self, transport='tcp', video=ssm, version=2, *, index=None):
        packets, events = [], []
        pipe = SimpleNamespace(put=packets.append, emit=lambda op, **_: events.append(op),
                               seal=lambda: None)
        invite = worker.Invite('192.0.2.2', 55001, 55002, fixture.MEDIA,
                               '0' * 32, '1' * 64, '2' * 64, version)
        options = dict(ip='192.0.2.3', prefix=24, version=version, session='3' * 32,
                       name='Synthetic viewer', invite=invite.text())
        if index is not None:
            options['index'] = index
        with patch.object(worker, 'ViewerPipe', return_value=pipe):
            viewer = worker.Viewer(options, video=video)
        viewer.approved, viewer.suspended = True, False
        viewer.link = SimpleNamespace(kind=transport)
        viewer.generation = 2
        viewer.mix = dict(revision=1, enabled=True, pts=500000)
        viewer.binding = dict(room='0' * 32, id='1' * 32)
        viewer.packets, viewer.acks, viewer.events = packets, [], events
        viewer.acknowledge = lambda *args: viewer.acks.append(args)
        self.addCleanup(viewer.close_video)
        return viewer

    async def accept(self, viewer, wire):
        await viewer.accept_packet(wire, 0 if viewer.link.kind == 'tcp' else worker.AUDIO)

    def picture(self, viewer, pts, generation=2):
        viewer.media(worker.SSC2.pack(b'I', pts, generation, 0) + IDR, worker.VIDEO)

    def state(self, viewer, op, generation, **fields):
        viewer.state(dict(op=op, generation=generation, **viewer.binding, **fields))

    def timestamps(self, viewer):
        return [worker.SSC2.unpack_from(packet)[:2] for packet in viewer.packets]


class VideoRoutes(ViewerFixture, unittest.IsolatedAsyncioTestCase):
    """Approved video only. Neither the route probes nor the media socket use the network."""

    local, other = '192.0.2.3', '198.51.100.3'
    peer = ('192.0.2.2', 55003)

    async def asyncSetUp(self):
        self.bound = Mock()
        self.bound.getsockname.return_value = (self.local, 55004)
        self.bound.sendto.side_effect = lambda data, addr: len(data)
        self.sources, self.lookups = [], []
        self.enterContext(patch.object(worker, 'sys', SimpleNamespace(platform='darwin')))
        self.enterContext(patch.object(worker, 'socket', SimpleNamespace(
            socket=self.probe, AF_INET=socket.AF_INET, SOCK_DGRAM=socket.SOCK_DGRAM,
            IPPROTO_IP=socket.IPPROTO_IP)))
        self.bind = self.enterContext(patch.object(worker, 'udp_socket', return_value=self.bound))
        self.now = asyncio.get_running_loop().time()
        self.loop = SimpleNamespace(time=lambda: self.now)
        # Keep the media and loop epochs distinct, including during path retries.
        self.enterContext(patch.object(worker, 'NOW', lambda: self.now + 86400.))
        self.enterContext(patch.object(worker, '_video_path_time', self.loop.time))
        self.enterContext(patch.object(ssm, 'asyncio', SimpleNamespace(
            get_running_loop=lambda: self.loop, timeout_at=asyncio.timeout_at, sleep=asyncio.sleep)))
        self.enterContext(patch.object(ssm, 'native', None, create=True))
        self.enterContext(patch.object(ssm, 'Reassembly'))

    @contextmanager
    def probe(self, family, kind):
        self.assertEqual((family, kind), (socket.AF_INET, socket.SOCK_DGRAM))
        option = Mock()

        def connect(addr):
            self.lookups.append((addr, option.call_args))
            if isinstance(self.sources[0], OSError):
                raise self.sources.pop(0)

        # A fresh, unbound probe cannot bind or send. Record its scope at connect.
        yield SimpleNamespace(setsockopt=option, connect=connect,
                              getsockname=lambda: (self.sources.pop(0), 54000))

    def test_scoped_source_required_on_every_retry_per_socket(self):
        index = 0x01020304
        for platform, opt, value in (('darwin', 25, index.to_bytes(4, sys.byteorder)),
                                     ('win32', 31, b'\x01\x02\x03\x04')):
            with self.subTest(platform=platform):
                worker.sys.platform = platform
                interface = worker.Interface(self.local, 24, index)
                self.sources = [self.other, self.other, self.local, self.other, self.local, self.local]
                self.lookups.clear()
                self.bound.reset_mock()
                with self.assertRaises(ValueError):  # initial dial cannot force an interface
                    interface.check_route(*self.peer)
                route = interface.video_route(self.bound)
                route(*self.peer)
                with self.assertRaises(ValueError):
                    route(*self.peer)
                route(*self.peer)
                fresh = Mock()
                fresh.getsockname.return_value = (self.local, 55005)
                interface.video_route(fresh)(*self.peer)
                scope = call(socket.IPPROTO_IP, opt, value)
                self.assertEqual(self.lookups, [(self.peer, s) for s in
                                               (None, None, scope, scope, scope, None)])
                self.assertEqual(self.bound.setsockopt.call_args_list, [scope])
                fresh.setsockopt.assert_not_called()

    def test_invalid_or_unavailable_scope_never_sends(self):
        for index in (-1, True, 1.0, '1', 2**31):
            with self.assertRaises(ValueError):
                worker.Interface(self.local, 24, index)
        route = worker.Interface(self.local, 24, 7).video_route(self.bound)
        for addr in ((self.local, 1234), ('192.0.2.255', 1234), (self.peer[0], 0)):
            with self.assertRaises(ValueError):
                route(*addr)
        self.bound.getsockname.return_value = (self.other, 55004)
        with self.assertRaises(ValueError):
            route(*self.peer)
        self.assertFalse(self.lookups)
        self.bound.getsockname.return_value = (self.local, 55004)
        for platform, sources in (('linux', [self.other]), ('darwin', [self.other, self.other]),
                                  ('win32', [self.other, OSError()]), ('darwin', [OSError()])):
            worker.sys.platform = platform
            self.sources = sources
            self.assertFalse(ssm.probe_route(route, self.peer))
            self.assertFalse(self.sources)
        self.bound.setsockopt.assert_not_called()
        self.bound.sendto.assert_not_called()

    def host_path(self, index=0):
        host = SimpleNamespace(interface=worker.Interface(self.local, 24, index),
                               invite=SimpleNamespace(room='0'*32), video=ssm,
                               plan=dict(generation=1), members_changed=False, stopping=False,
                               changed=asyncio.Event(), opus=None,
                               check_stop=lambda: False, track=asyncio.create_task)
        member = worker.Member(host, SimpleNamespace(inputs=[None], peer=(self.peer[0], 55001)))
        host.members = {member.ticket: member}
        host.budget = SimpleNamespace(frozen=False, active={member.ticket}, paused={},
                                      stream={member.ticket: 2}, leave=Mock())
        member.active, member.generation = True, 2
        member.admission = worker.Admission(member.ticket, 1, 2, 1, -1, 0)
        member.notify = Mock()
        self.addCleanup(member.close_video)
        member.open_video()
        self.assertEqual(member.video_path.deadline, self.loop.time() + ssm.PROBE_TIMEOUT)
        self.assertEqual(member.video_deadline, worker.NOW() + worker.FIRST_PICTURE)
        return member

    async def test_host_valid_token_retries_without_retargeting(self):
        member = self.host_path()
        path = member.video_path
        token = b'P' + path.token
        wrong_token = token[:-1] + bytes([token[-1] ^ 1])
        wrong_port = (self.peer[0], self.peer[1]+1)
        attempts = iter(((0, token, (self.other, 55003)), (0, wrong_token, self.peer),
                         (0, token, (self.peer[0], 0)), (0, token, self.peer),
                         (.1, token, self.peer), (.25, token, self.peer),
                         (.5, token, wrong_port), (3., token, self.peer)))
        self.sources = [self.other, self.local]

        async def receive(*_):
            attempt = next(attempts, None)
            if attempt is None:
                raise TimeoutError()
            offset, data, addr = attempt
            self.now = path.deadline - 3. + offset
            return data, addr

        self.loop.sock_recvfrom = receive
        await member.video_task
        self.bind.assert_called_once_with(self.local)
        self.assertEqual(self.lookups, [(self.peer, None)] * 2)
        self.assertEqual(path.candidate, self.peer)
        self.bound.sendto.assert_called_once_with(b'C' + path.challenge, self.peer)
        self.bound.setsockopt.assert_not_called()
        self.assertIsNone(path.endpoint)
        self.assertFalse(path.confirm(path.challenge[:-1], path.deadline - .1))
        self.assertFalse(path.confirm(path.challenge, path.deadline))
        self.assertTrue(path.confirm(path.challenge, path.deadline - .1))
        self.assertEqual(path.endpoint, self.peer)

    async def test_host_scoped_retries_recheck_real_socket_egress(self):
        worker.sys.platform = 'win32'
        member = self.host_path(9)
        path = member.video_path
        self.sources = [self.other, self.other, self.other, self.local, self.other, self.local]
        attempts = iter((0, .25, .5, .75, 3.))
        sent = []
        start = path.deadline - 3.

        async def receive(*_):
            self.now = start + next(attempts)
            return b'P' + path.token, self.peer

        def send(data, addr):
            sent.append((self.now-start, self.bound.setsockopt.call_args, data, addr))
            return len(data)

        self.loop.sock_recvfrom = receive
        self.bound.sendto.side_effect = send
        await member.video_task
        scope = call(socket.IPPROTO_IP, 31, b'\0\0\0\x09')
        self.assertEqual(self.lookups, [(self.peer, s) for s in
                                       (None, scope, None, scope, scope, scope)])
        self.assertEqual(self.bound.setsockopt.call_args_list, [scope])
        self.assertEqual(sent, [(t, scope, b'C' + path.challenge, self.peer) for t in (.25, .75)])
        self.assertIsNone(path.endpoint)

    async def test_delayed_confirmation_after_bad_route_gets_one_recheck_on_locked_port(self):
        for restored in (False, True):
            with self.subTest(restored=restored):
                self.bound.reset_mock()
                self.lookups.clear()
                member = self.host_path(12)
                path = member.video_path
                self.sources = [self.other, self.local, self.other,
                                self.local if restored else self.other]
                attempts = iter((self.peer, self.peer, (self.peer[0], 56000)))
                self.now = path.deadline - 3.

                async def receive(*_):
                    addr = next(attempts, None)
                    if not addr:
                        raise TimeoutError()
                    self.now += .25
                    return b'P' + path.token, addr

                self.loop.sock_recvfrom = receive
                await member.video_task
                challenge = path.challenge
                self.assertFalse(path.confirm(challenge[:-1], self.now))
                self.assertEqual(len(self.lookups), 3)
                self.assertEqual(path.candidate, self.peer)
                self.assertEqual(path.confirm(challenge, self.now), restored)
                self.assertEqual(path.confirm(challenge, self.now), restored)
                self.assertEqual(path.endpoint, self.peer if restored else None)
                scope = call(socket.IPPROTO_IP, 25, struct.pack('=I', 12))
                self.assertEqual(self.lookups, [(self.peer, s) for s in (None, scope, scope, scope)])
                if not restored:
                    self.sources = [self.local]
                    self.now += .25
                    member.check_video_path(worker.NOW())
                    self.assertEqual(path.endpoint, self.peer)
                    self.assertEqual(self.lookups[-1], (self.peer, scope))
                self.bound.sendto.assert_called_once_with(b'C' + challenge, self.peer)

    async def interrupted_path(self):
        self.bound.reset_mock()
        self.lookups.clear()
        member = self.host_path(12)
        path = member.video_path
        self.sources = [self.other, self.local, self.other]
        offsets = iter((0., .25))
        waiting = asyncio.Event()

        async def receive(*_):
            offset = next(offsets, None)
            if offset is None:
                waiting.set()
                await asyncio.Future()  # A confirmed viewer sends no more probes.
            self.now = path.deadline - 3. + offset
            return b'P' + path.token, self.peer

        self.loop.sock_recvfrom = receive
        self.addAsyncCleanup(worker.cancel, member.video_task)
        await asyncio.wait_for(waiting.wait(), 1.)
        self.assertEqual(path.candidate, self.peer)
        self.assertIsNone(path.endpoint)
        self.bound.sendto.assert_called_once_with(b'C' + path.challenge, self.peer)
        self.now += .01
        ready = dict(op='video_ready', **member.binding, generation=member.generation,
                     challenge=path.challenge.hex())
        return member, path, ready

    async def test_delayed_video_ready_recovers_without_another_packet_or_application(self):
        for failures in ([], [self.other, OSError()]):
            with self.subTest(failures=len(failures)):
                member, path, ready = await self.interrupted_path()
                task, start = member.video_task, path.deadline - 3.
                self.sources = [*failures, self.local]
                member.video_ready(ready, worker.NOW())
                self.assertFalse(member.permits(member.admission, b'I', 0, 1, 0, 1))
                for i in range(len(failures) + 1):
                    self.now = start + .5 + .25*i - .001
                    member.check_video_path(worker.NOW())
                    self.assertEqual(len(self.lookups), 3+i)
                    self.assertIsNone(path.endpoint)
                    self.assertFalse(member.host.changed.is_set())
                    self.now = start + .5 + .25*i
                    member.check_video_path(worker.NOW())
                await asyncio.sleep(0)
                self.assertTrue(task.cancelled())
                self.assertIsNone(member.video_task)
                self.assertTrue(member.host.changed.is_set())
                self.assertEqual(path.endpoint, self.peer)
                self.assertTrue(member.permits(member.admission, b'I', 0, 1, 0, 1))
                self.assertEqual(path.deadline, start + 3.)
                scope = call(socket.IPPROTO_IP, 25, struct.pack('=I', 12))
                self.assertEqual(self.lookups, [(self.peer, None)] +
                                 [(self.peer, scope)] * (3 + len(failures)))
                self.bound.sendto.assert_called_once()
                member.notify.assert_called_once()
                member.close_video()

    async def test_pending_confirmation_requires_proof_live_generation_and_open_gate(self):
        for case in ('wrong_challenge', 'old_reply', 'revoked', 'new_generation',
                     'stopped', 'gate', 'gate_during_lookup'):
            with self.subTest(case=case):
                member, path, ready = await self.interrupted_path()
                if case == 'wrong_challenge':
                    ready['challenge'] = bytes(b ^ 1 for b in path.challenge).hex()
                if case == 'old_reply':
                    ready['generation'] -= 1
                member.video_ready(ready, worker.NOW())
                if case == 'revoked':
                    member.host.budget.active.clear()
                if case == 'new_generation':
                    member.generation += 1
                if case == 'stopped':
                    member.stop('stopped')
                if case == 'gate':
                    member.host.check_stop = lambda: True
                if case == 'gate_during_lookup':
                    member.host.check_stop = Mock(side_effect=[False, True])
                self.sources = [self.local]
                self.now = path.deadline - 2.5
                member.check_video_path(worker.NOW())
                self.assertIsNone(path.endpoint)
                self.assertEqual(len(self.lookups), 4 if case == 'gate_during_lookup' else 3)
                self.bound.sendto.assert_called_once()
                member.close_video()
                self.assertFalse(path.retry_confirmation(self.now))

    async def test_local_rechecks_cannot_extend_or_cross_original_deadline(self):
        for crosses in (False, True):
            with self.subTest(crosses=crosses):
                member, path, ready = await self.interrupted_path()
                member.video_ready(ready, worker.NOW())
                deadline = path.deadline
                self.now = deadline - .01
                if crosses:
                    def slow_lookup(*_):
                        self.now = deadline
                        return True
                    with patch.object(ssm, 'probe_route', side_effect=slow_lookup):
                        member.check_video_path(worker.NOW())
                else:
                    self.sources = [self.other]
                    member.check_video_path(worker.NOW())
                self.assertIsNone(path.endpoint)
                self.sources = [self.local]
                self.now = deadline
                member.check_video_path(worker.NOW())
                self.assertEqual(member.reason, 'timeout')
                self.assertIsNone(member.video_path)
                self.assertIsNone(path.endpoint)
                self.assertEqual(self.sources, [self.local])
                self.bound.close.assert_called_once_with()
                self.bound.sendto.assert_called_once()

    def install(self, viewer):
        viewer.link.local, viewer.link.peer = (self.local, 55004), (self.peer[0], 55001)
        viewer.link.close, viewer.post = Mock(), Mock()
        viewer.install_video(dict(op='video_path', generation=2, port=self.peer[1],
                                  key='0'*32, token=KEY.hex(), **viewer.binding))
        return viewer.video_task

    async def test_viewer_checks_scope_and_challenge_port_after_approval(self):
        viewer = self.viewer(index=9)
        viewer.approved = False
        with self.assertRaises(ValueError):
            self.install(viewer)
        self.bind.assert_not_called()
        viewer.approved = True
        self.sources = [self.other, self.local, self.other, self.local]
        self.bound.setsockopt.side_effect = [OSError(), None]
        challenge = bytes(reversed(KEY))
        responses = iter(((.25, KEY, self.peer), (0, KEY, (self.peer[0], 55001)),
                          (0, challenge, self.peer)))

        async def receive(*_):
            answer = next(responses, None)
            if answer is None:
                raise OSError()
            elapsed, data, addr = answer
            self.now += elapsed
            return b'C' + data, addr

        self.loop.sock_recvfrom = receive
        await self.install(viewer)
        self.bind.assert_called_once_with(self.local)
        scope = call(socket.IPPROTO_IP, 25, struct.pack('=I', 9))
        self.assertEqual(self.lookups, [(self.peer, s) for s in (None, scope, None, scope)])
        self.assertEqual(self.bound.setsockopt.call_args_list, [scope, scope])
        self.bound.sendto.assert_called_once_with(b'P' + KEY, self.peer)
        viewer.post.assert_called_once_with('video_ready', generation=2, challenge=challenge.hex())

    async def test_no_index_persistent_mismatch_expires_without_probing_peer(self):
        viewer = self.viewer()
        self.sources = [self.other]*12
        start = self.now

        async def receive(*_):
            self.now += .25
            raise TimeoutError()

        self.loop.sock_recvfrom = receive
        await self.install(viewer)
        self.assertEqual(self.now-start, 3.)
        self.assertEqual(self.lookups, [(self.peer, None)]*12)
        self.bound.sendto.assert_not_called()
        viewer.post.assert_not_called()
        viewer.link.close.assert_called_once_with()
        self.bound.close.assert_called_once_with()


class Profile(ProfileCases, ViewerFixture, unittest.IsolatedAsyncioTestCase):
    """Wire negotiation and legacy compatibility run even without the native library."""


@unittest.skipUnless(LIBRARY, 'set HDRSHOT_SSM_TEST_LIBRARY to run native Opus')
class Opus(OpusCases, ViewerFixture, unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.native = ssm.Native(LIBRARY)
        self.enterContext(patch.object(ssm, 'native', self.native, create=True))


class Preroll(ViewerFixture, unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        # Keep the no-library control/teardown tests runnable. The packaged
        # suite always uses the real codec, including these same races.
        native = ssm.Native(LIBRARY) if LIBRARY else None
        self.enterContext(patch.object(ssm, 'native', native, create=True))
        if native:
            encoder = ssm.Encoder(native)
            try:
                self.silence = encoder.encode(PCM)
            finally:
                encoder.close()
        else:
            self.silence = bytes(120)
            self.enterContext(patch.object(ssm, 'Decoder', return_value=SimpleNamespace(
                delay=120, decode=lambda packet: PCM, close=lambda: None)))

    async def audio(self, viewer, pts, generation=2, revision=1, **fields):
        await self.accept(viewer, opus_record(pts, self.silence, generation, revision, **fields))

    async def test_pcm_is_released_after_its_idr_or_discarded_at_new_floor(self):
        for transport in ('tcp', 'quic'):
            with self.subTest(transport=transport):
                viewer = self.viewer(transport)
                await self.audio(viewer, 510000, generation=1)
                await self.audio(viewer, 490000)
                await self.audio(viewer, 510000)
                await self.audio(viewer, 530000)
                self.assertFalse(viewer.packets)
                self.assertEqual(len(viewer.acks), 4)
                self.picture(viewer, 520000)
                self.assertEqual(self.timestamps(viewer), [(b'I', 520000), (b'A', 530000)])

    async def test_revoke_pause_resume_and_close_clear_waiting_pcm(self):
        for transport in ('tcp', 'quic'):
            with self.subTest(transport=transport):
                viewer = self.viewer(transport)
                await self.audio(viewer, 510000)
                self.state(viewer, 'audio', 2, revision=2, pts=500000, enabled=False)
                self.assertFalse(viewer.preroll.pending)
                await self.audio(viewer, 520000)
                self.state(viewer, 'audio', 2, revision=3, pts=500000, enabled=True)
                await self.audio(viewer, 530000, revision=3)
                self.state(viewer, 'paused', 3, reason='bandwidth')
                self.assertFalse(viewer.preroll.pending)
                await self.audio(viewer, 540000, generation=3, revision=3)
                self.picture(viewer, 500000, generation=3)
                self.state(viewer, 'resumed', 4, revision=3, pts=500000, enabled=True)
                await self.audio(viewer, 550000, generation=4, revision=3)
                self.assertTrue(viewer.preroll.pending)
                viewer.close_video()
                self.assertIsNone(viewer.preroll.timer)
                self.assertEqual(viewer.events, ['audio', 'audio', 'paused', 'resumed'])
                self.assertEqual(len(viewer.acks), 5)
                self.assertFalse(viewer.packets)

    async def test_deadline_and_capacity_do_not_delay_reliable_receipts(self):
        viewer = self.viewer()
        with patch.object(worker, 'PCM_PREROLL', .02):
            await self.audio(viewer, 510000)
            await asyncio.sleep(.06)
        self.assertFalse(viewer.preroll.pending)
        self.assertIsNone(viewer.preroll.timer)
        # Thirty reliable packets. Charged bytes are compressed, the
        # 250 ms queue still holds at most 12,000 decoded stereo frames.
        await self.audio(viewer, 520000, flags=1)
        for i in range(29):
            await self.audio(viewer, 527500 + i * 10000, flags=0, skip=0, valid=480)
        self.assertEqual(viewer.preroll.size, worker.PCM_PREROLL_BYTES)
        self.assertEqual(len(viewer.preroll.pending), 25)
        self.assertEqual(viewer.acks, [(worker.AUDIO, 2, 154)] * 31)
        self.picture(viewer, 500000)
        self.assertEqual(self.timestamps(viewer), [(b'I', 500000)] + [
            (b'A', 527500 + i * 10000) for i in range(4, 29)])

        # Retain the original maximum-sized PCM queue boundary separately.
        full = self.viewer()
        for i in range(30):
            full.media(worker.SSC2.pack(b'A', 520000 + i * 20000, 2, 1) + PCM * 2, worker.AUDIO)
        self.assertLessEqual(full.preroll.size, worker.PCM_PREROLL_BYTES)
        self.assertEqual(len(full.preroll.pending), 12)
        self.picture(full, 500000)
        self.assertEqual(self.timestamps(full), [(b'I', 500000)] + [
            (b'A', 520000 + i * 20000) for i in range(18, 30)])

        fragmented = self.viewer()
        for i in range(80):
            await self.audio(fragmented, 510000 + i * 1000000 // 48000, valid=1)
        self.assertEqual(len(fragmented.preroll.pending), worker.PCM_PREROLL_ITEMS)
        self.assertEqual(len(fragmented.acks), 80)


    async def terminating_viewer(self, transport):
        viewer = self.viewer(transport)
        viewer.link.inputs = {0: asyncio.StreamReader()}
        if transport == 'quic':
            viewer.link.inputs.update({lane: asyncio.StreamReader() for lane in (worker.AUDIO, worker.VIDEO)})
        viewer.link.close = lambda: None
        viewer.link.send = AsyncMock()
        viewer.interface.check_route = lambda *_: None
        viewer.link.local = ('192.0.2.3', 55001)
        viewer.link.peer = ('192.0.2.2', 55002)
        viewer.post = lambda op, **_: viewer.acks.append(op)
        source = {}
        installed = asyncio.Event()

        async def run(confirm, submit):
            source.update(confirm=confirm, submit=submit)
            installed.set()
            await asyncio.Future()

        close = asyncio.Event()
        path = SimpleNamespace(run=run, close=close.set)
        with patch.object(worker, 'udp_socket'), patch.object(ssm, 'native', None, create=True), \
                patch.object(ssm, 'ReceivePath', return_value=path):
            viewer.install_video(dict(op='video_path', generation=2, port=55002,
                                      key='0' * 32, token='1' * 32, **viewer.binding))
        await asyncio.wait_for(installed.wait(), 1)
        self.addAsyncCleanup(worker.cancel, viewer.video_task)
        return viewer, source, close

    async def test_removed_seals_udp_pcm_and_feedback_before_bye(self):
        for transport in ('tcp', 'quic'):
            with self.subTest(transport=transport):
                viewer, source, close = await self.terminating_viewer(transport)
                await self.audio(viewer, 520000)
                self.assertTrue(viewer.preroll.pending)
                pending = asyncio.create_task(self.audio(viewer, 540000, revision=2)) if transport == 'quic' else None
                if pending:
                    self.addAsyncCleanup(worker.cancel, pending)
                    await asyncio.sleep(0)
                    self.assertFalse(pending.done())
                # Keep one already scheduled receipt callback to model a timer
                # which woke just before the termination gate was closed.
                worker.Viewer.acknowledge(viewer, worker.AUDIO, 2, 10)
                delayed = viewer.delayed
                viewer.acks.clear()

                async def bye(data):
                    self.assertEqual(worker.unpack(data), dict(op='bye'))
                    self.assertTrue(close.is_set())
                    source['confirm'](bytes(16))
                    source['submit'](IDR, True, 1, 500000)
                    await self.audio(viewer, 530000)
                    if pending:
                        await asyncio.wait_for(pending, 1)
                    viewer.flush()
                    await asyncio.sleep(0)

                viewer.link.send = bye
                reader = viewer.link.inputs[0]
                reader.feed_data(worker.frame(worker.control('end', reason='removed', **viewer.binding)))
                self.assertEqual(await asyncio.wait_for(viewer.watch(), 1), 'removed')
                self.assertTrue(delayed.cancelled())
                self.assertFalse(viewer.preroll.pending or viewer.receipts)
                self.assertIsNone(viewer.preroll.timer)
                self.assertFalse(viewer.packets or viewer.acks)

    async def test_first_terminal_event_wins_stop_remove_race(self):
        for transport in ('tcp', 'quic'):
            for remote_first in (True, False):
                with self.subTest(transport=transport, remote_first=remote_first):
                    viewer, source, close = await self.terminating_viewer(transport)
                    viewer.connect = AsyncMock(return_value=viewer.link)
                    viewer.apply = AsyncMock()
                    inbox = asyncio.Queue()
                    removed = worker.frame(worker.control('end', reason='removed', **viewer.binding))
                    bye, wait = asyncio.Event(), asyncio.Event()

                    async def send(data):
                        self.assertEqual(worker.unpack(data), dict(op='bye'))
                        bye.set()
                        await wait.wait()

                    viewer.link.send = send
                    session = asyncio.create_task(viewer.listen(inbox))
                    self.addAsyncCleanup(worker.cancel, session)
                    if remote_first:
                        viewer.link.inputs[0].feed_data(removed)
                        await asyncio.wait_for(bye.wait(), 1)
                        inbox.put_nowait(worker.control('stop'))
                    else:
                        inbox.put_nowait(worker.control('stop'))
                        await asyncio.wait_for(close.wait(), 1)
                        viewer.link.inputs[0].feed_data(removed)
                    source['submit'](IDR, True, 1, 500000)
                    await self.audio(viewer, 530000)
                    wait.set()
                    self.assertEqual(await asyncio.wait_for(session, 1), 'removed' if remote_first else 'stopped')
                    self.assertFalse(viewer.packets or viewer.acks)
                    self.assertEqual(bye.is_set(), remote_first)

    async def test_late_parent_progress_does_not_interrupt_terminal_cleanup(self):
        for terminal in ('removed', 'control-eof'):
            with self.subTest(terminal=terminal):
                viewer, _, _ = await self.terminating_viewer('tcp')
                draining, release = asyncio.Event(), asyncio.Event()
                byes = []

                async def drain():
                    draining.set()
                    await release.wait()

                async def send(data):
                    byes.append(worker.unpack(data))
                    await drain()

                async def connect(stack):
                    if terminal == 'control-eof':
                        stack.push_async_callback(drain)
                    return viewer.link

                viewer.connect = connect
                viewer.apply = AsyncMock()
                viewer.link.send = send
                inbox = asyncio.Queue()
                session = asyncio.create_task(viewer.listen(inbox))
                self.addAsyncCleanup(worker.cancel, session)
                reader = viewer.link.inputs[0]
                if terminal == 'removed':
                    reader.feed_data(worker.frame(worker.control('end', reason=terminal, **viewer.binding)))
                else:
                    reader.feed_eof()
                await asyncio.wait_for(draining.wait(), 1)
                inbox.put_nowait(worker.control('playback', session=viewer.session, seq=1, generation=2,
                                                received_pts_us=-1, decoded_pts_us=-1, selected_pts_us=-1,
                                                pending=0, resyncs=0))
                try:
                    done, _ = await asyncio.wait((session,), timeout=.03)
                    self.assertFalse(done)
                finally:
                    release.set()
                self.assertEqual(await asyncio.wait_for(session, 1),
                                 'removed' if terminal == 'removed' else 'lost')
                self.assertEqual(byes, [dict(op='bye')] if terminal == 'removed' else [])
                self.assertFalse(viewer.packets or viewer.acks)

    async def test_eof_and_invalid_control_seal_waiting_receivers(self):
        for terminal in ('parent-eof', 'control-eof', 'invalid-control'):
            with self.subTest(terminal=terminal):
                viewer, source, close = await self.terminating_viewer('quic')
                viewer.connect = AsyncMock(return_value=viewer.link)
                viewer.apply = AsyncMock()
                inbox = asyncio.Queue()
                session = asyncio.create_task(viewer.listen(inbox))
                self.addAsyncCleanup(worker.cancel, session)
                await self.audio(viewer, 520000)
                self.assertEqual(len(viewer.acks), 1)
                viewer.acks.clear()
                if terminal == 'parent-eof':
                    inbox.put_nowait(None)
                elif terminal == 'control-eof':
                    viewer.link.inputs[0].feed_eof()
                else:
                    # A terminal from a different binding is a protocol error.
                    invalid = worker.control('end', reason='removed', **(viewer.binding | dict(id='2' * 32)))
                    viewer.link.inputs[0].feed_data(worker.frame(invalid))
                await asyncio.wait_for(close.wait(), 1)
                source['submit'](IDR, True, 1, 500000)
                self.assertEqual(await asyncio.wait_for(session, 1), 'lost')
                viewer.link.send.assert_not_called()
                self.assertFalse(viewer.packets or viewer.acks or viewer.preroll.pending)


class Pipe(unittest.TestCase):
    def test_seal_drops_waiting_media_preserves_order_and_end(self):
        entered, release = threading.Event(), threading.Event()
        written = []
        in_flight = worker.SSC2.pack(b'I', 500000, 2, 0) + IDR

        def write(data):
            if data == in_flight:
                entered.set()
                if not release.wait(2):
                    raise AssertionError('test did not release the in-flight write')
            written.append(data)

        with patch.object(worker, 'output', write):
            pipe = worker.ViewerPipe()
            try:
                pipe.put(in_flight)
                self.assertTrue(entered.wait(1))
                pipe.put(worker.SSC2.pack(b'A', 510000, 2, 1) + PCM)
                pipe.emit('audio', enabled=False)
                pipe.put(worker.SSC2.pack(b'V', 520000, 2, 0) + DELTA)
                pipe.seal()
                with self.assertRaises(BrokenPipeError):
                    pipe.put(in_flight)
            finally:
                release.set()
                pipe.finish('removed')
        self.assertEqual(written, [in_flight, worker.control('audio', enabled=False),
                                   worker.control('end', reason='removed')])


@unittest.skipUnless(LIBRARY, 'set HDRSHOT_SSM_TEST_LIBRARY to run the native ABI')
class Native(unittest.TestCase):
    def test_maximum_with_fec_and_exact_rtp_wrap(self):
        native = ssm.Native(LIBRARY)
        shards = ctypes.create_string_buffer(ssm.MAX_SHARDS * ssm.SHARD)
        pts = ((1 << 32) * 100 + 8) // 9 + 51
        sequence = 65530
        for size in (len(IDR), 968, 969, 250000, ssm.MAX_AU):
            with self.subTest(size=size):
                au = IDR + b'\xa5' * (size - len(IDR))
                count = native.packetize(shards, au, 0, True, pts, 1, sequence)
                rx = ssm.Reassembly(native, 10)
                self.addCleanup(rx.close)
                output = []
                for i in range(count):
                    shard = shards[i * ssm.SHARD:(i + 1) * ssm.SHARD]
                    if i == 0 and count > 2:
                        continue  # A systematic shard is missing.
                    output.extend(rx.feed(shard))
                self.assertEqual(output, [(au, True, 1, pts)])
                rx.close()
        with self.assertRaises(ValueError):
            native.packetize(shards, IDR + b'\xa5' * ssm.MAX_AU, 0, True, pts, 1, sequence)

    def test_idr_only_source_and_limited_loss_keep_the_same_viewer_generation(self):
        class Socket:
            def getsockname(self):
                return fixture.LOOP, 55001

            def sendto(self, packet, endpoint):
                return len(packet)

            def close(self):
                pass

        native = ssm.Native(LIBRARY)
        gate = fixture.Gate()
        self.addCleanup(gate.close)
        cases = ('static', 'first-gop-loss', 'one-delta-per-gop',
                 'delayed-feedback', 'first-gop-tail-lost')
        for scenario in cases:
            with self.subTest(scenario=scenario):
                clock = 10.
                opts = fixture.host_options(fixture.MEDIA, gate)
                host = worker.Host(dict(**opts, ip='192.0.2.1', prefix=24), video=ssm)
                self.addCleanup(host.gate.close)
                host.invite = SimpleNamespace(room='0' * 32)
                member = worker.Member(host, SimpleNamespace(inputs={0: None}, pending=lambda: 0))
                host.members[member.ticket] = member
                host.budget.active.add(member.ticket)
                host.budget.stream[member.ticket] = member.generation = 1
                member.active = True
                member.admission = worker.Admission(member.ticket, 1, 1, 1, -1, 0)
                member.video_path = ssm.SendPath(native, Socket(), fixture.LOOP, clock)
                member.video_path.endpoint = (fixture.LOOP, 55002)
                member.video_deadline = clock + worker.FIRST_PICTURE
                self.addCleanup(member.close_video)

                def receive(frame, size):
                    member.accept_video_ack(dict(op='video_ack', generation=1, frame=frame,
                                                 bytes=size, **member.binding), clock)

                receipts = {}
                with patch.object(worker, 'NOW', lambda: clock), patch.object(host, 'resync') as resync:
                    for i in range(360):
                        clock = 10. + i / 60
                        if scenario == 'first-gop-tail-lost' and i == 209:
                            clock += .005  # The second GOP matures before the 1.5 s no-ACK deadline.
                        member.pulse.last = clock
                        for frame, size in receipts.pop(i, ()):
                            receive(frame, size)
                        key, pts = i % 60 == 0, i * 1_000_000 // 60
                        if key or scenario != 'static':
                            kind, au = (b'I', IDR) if key else (b'V', DELTA)
                            member.offer(worker.SSC2.pack(kind, pts, 1, 0) + au, kind, pts, 1, 0, 1)
                            while member.write_media():
                                pass
                            self.assertEqual(member.video_pts, pts)
                            if scenario == 'first-gop-tail-lost':
                                if i == 180:
                                    receipts.setdefault(210, []).append((member.frame, len(au)))
                                elif key or i == 1 or i >= 210:
                                    receive(member.frame, len(au))
                            elif key or scenario == 'first-gop-loss' and i >= 60 or (
                                    scenario == 'one-delta-per-gop' and i % 60 == 1):
                                receive(member.frame, len(au))
                            elif scenario == 'delayed-feedback':
                                receipts.setdefault(i + 12, []).append((member.frame, len(au)))
                        member.check_video_path(clock)
                        if scenario == 'first-gop-tail-lost' and i == 209:
                            # The first GOP delivered frame 2, the second no P.
                            # Accept one real third-GOP tail receipt only after
                            # the second GOP's loss was eligible for judgment.
                            receive(180, len(DELTA))
                    resync.assert_not_called()
                # No failed-generation charges are incurred in any control.
                self.assertFalse(member.closed.is_set())
                self.assertEqual(member.generation, 1)

    def test_video_cost_pairs_complete_units_across_samples_and_plans(self):
        class Socket:
            def __init__(self):
                self.sent, self.limit = 0, 10000

            def getsockname(self):
                return fixture.LOOP, 55001

            def sendto(self, packet, endpoint):
                if self.sent >= self.limit:
                    raise BlockingIOError()
                self.sent += 1
                return len(packet)

            def close(self):
                pass

        class Link:
            inputs = {0: None}

            def pending(self):
                return 0

            def submit(self, packet, lane):
                pass

        native = ssm.Native(LIBRARY)
        gate = fixture.Gate()
        self.addCleanup(gate.close)
        config = dict(fixture.MEDIA, width=3840, height=2160)
        opts = fixture.host_options(config, gate, preference='quality')
        host = worker.Host(dict(**opts, ip='192.0.2.1', prefix=24), video=ssm)
        self.addCleanup(host.gate.close)
        host.invite = SimpleNamespace(room='0' * 32)
        a, b = [worker.Member(host, Link()) for _ in range(2)]
        for member in (a, b):
            host.members[member.ticket] = member
            host.budget.active.add(member.ticket)
            host.budget.stream[member.ticket] = member.generation = 1
            member.active = True
            member.admission = worker.Admission(member.ticket, 1, 1, 1, -1, 0)
            member.video_path = ssm.SendPath(native, Socket(), fixture.LOOP, worker.NOW())
            member.video_path.endpoint = (fixture.LOOP, 55002)
            self.addCleanup(member.video_path.close)

        host.budget.limit = 25_000_000
        samples, tick = [], host.budget.tick

        def capture(now, span, peers, burst):
            samples.append(peers)
            tick(now, span, peers, burst)

        host.budget.tick = capture

        def sample():
            host.sample_at = worker.NOW() - .25
            host.sample(worker.NOW())
            return samples[-1][a.ticket]

        def offer(member, pts, size):
            au = IDR + b'\xa5' * (size - len(IDR))
            member.offer(worker.SSC2.pack(b'I', pts, 1, 0) + au, b'I', pts, 1, 0, 1)
            while member.write_media():
                pass

        with patch.object(worker, 'emit'), patch.object(worker.Member, 'open_video'):
            for member in (a, b):
                offer(member, 500000, 1600)
            sock = a.video_path.socket
            sock.limit = sock.sent + 310
            offer(a, 1500000, 400000)
            first = sample()
            self.assertEqual((first.video_sent, first.video_sent_wire, first.udp_sent),
                             (1600, 3120, 325520))
            self.assertAlmostEqual(host.budget.video_cost, 1.95)
            self.assertGreater(host.budget.room(2), host.budget.floor)

            # Spend more of the unfinished IDR before the hot rate change.
            sock.limit += 8
            self.assertTrue(a.write_media())
            revision = host.plan['revision']
            host.proposal = dict(revision=1, enabled=True, pts=500000)
            gate.byte[0] = 1
            self.assertFalse(host.check_stop())
            self.assertFalse(host.budget.frozen)
            self.assertEqual((host.plan['generation'], host.budget.audio), (1, 123200))
            self.assertGreater(host.plan['revision'], revision)
            self.assertTrue(a.queue and a.queue[0].udp_bytes > first.udp_sent - 3120)
            for member in (a, b):
                self.assertEqual(worker.unpack(member.controls[0][1][4:])['op'], 'audio')
                self.assertTrue(member.write_control())
                self.assertFalse(member.suspended)

            sock.limit = 10000
            while a.write_media():
                pass
            second = sample()
            whole = (sock.sent - 3) * ssm.UDP_BYTES
            self.assertEqual((second.video_sent, second.video_sent_wire, second.udp_sent),
                             (400000, whole, whole - 310 * ssm.UDP_BYTES))
            self.assertAlmostEqual(host.budget.video_cost, whole / 400000)

            sock.limit = sock.sent + 8
            offer(a, 2500000, 400000)
            self.assertTrue(a.queue)
            host.reconcile(refresh=True)
            self.assertEqual(host.plan['generation'], 2)
            self.assertFalse(a.queue)
            discarded = sample()
            self.assertEqual((discarded.video_sent, discarded.video_sent_wire, discarded.udp_sent),
                             (0, 0, 8 * ssm.UDP_BYTES))
            self.assertAlmostEqual(host.budget.video_cost, whole / 400000)


class MediaProcess(fixture.Process):
    def __init__(self, protocol='both', scenario='normal', enabled=True, missing=False):
        super().__init__()
        path = LIBRARY + '.missing' if missing else LIBRARY
        self.args = [sys.executable, '-B', str(Path(__file__).resolve()), '--child',
                     protocol, scenario, path]
        self.enabled = enabled

    async def prepare(self):
        profile = dict(video_profile=worker.SUNSHINE) if self.enabled else {}
        await self.send('prepare', version=2, **profile)
        if (await self.event('initialized')) != dict(op='initialized', version=2, **profile):
            raise ValueError('wrong local video profile')


@unittest.skipUnless(LIBRARY, 'set HDRSHOT_SSM_TEST_LIBRARY to run the loopback path')
class Sessions(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.stack = AsyncExitStack()
        self.addAsyncCleanup(self.stack.aclose)

    async def start_host(self, transport, scenario='normal', enabled=True, media_spec=fixture.MEDIA):
        self.host = await self.stack.enter_async_context(MediaProcess(transport, scenario, enabled))
        await self.host.prepare()
        self.host.gate = fixture.Gate()
        setup = fixture.host_options(media_spec, self.host.gate)
        self.host.plan, self.host.session = setup['plan'], setup['session']
        self.host.audio_revision = 0
        await self.host.send('host', **LOCAL, **setup)
        self.invite = (await self.host.event('ready'))['invite']

    async def join(self, name, enabled=True):
        client = await self.stack.enter_async_context(MediaProcess(enabled=enabled))
        await client.prepare()
        client.session = secrets.token_hex(16)
        await client.send('join', **LOCAL, name=name, invite=self.invite, session=client.session, version=2)
        return client

    async def admit(self, client):
        await client.event('waiting')
        return (await self.host.event('request'))['id']

    async def allow(self, client, ticket):
        await self.host.send('allow', id=ticket)
        plan = (await self.host.event('video_plan'))
        self.host.plan = plan
        self.assertEqual(plan['video_profile'], worker.SUNSHINE)
        self.assertEqual(plan['admission_revision'], plan['revision'])
        self.assertEqual((await self.host.event('joined'))['id'], ticket)
        approved = await client.event('approved')
        self.assertEqual(approved['video_profile'], worker.SUNSHINE)
        self.assertNotIn('audio_profile', approved)
        self.assertNotIn('audio_profile', plan)
        self.assertEqual((await self.host.event('video_ready_test'))['id'], ticket)
        return plan

    async def publish(self, kind, pts, payload, marker=None, floor=None):
        marker = self.host.plan['admission_revision'] if marker is None else marker
        await self.host.write(fixture.encode_packet(
            media(kind, pts, payload), self.host.plan['generation'], self.host.audio_revision,
            capture=marker, floor=floor))

    async def expect(self, client, kind, pts, payload, *, generation=1, revision=0):
        self.assertEqual(fixture.read_packet(await client.read(3), generation, revision),
                         media(kind, pts, payload))

    async def expect_silence(self, client, pts):
        # A complete 480-frame source block spans 360 + 120 usable samples.
        await self.expect(client, b'A', pts, PCM[:1440], revision=1)
        await self.expect(client, b'A', pts + 7500, PCM[1440:], revision=1)

    async def quiet(self, client):
        with self.assertRaises(TimeoutError):
            await client.read(.08)

    async def exercise_listener_handoff(self, transport):
        # Both listeners are real. The fixture assigns different ephemeral
        # ports on its single permitted loopback IP, never a second LAN IP.
        await self.start_host(transport, 'rotate-entry')
        a = await self.join('A')
        ticket_a = await self.admit(a)
        await self.allow(a, ticket_a)
        await self.publish(b'I', 500000, IDR)
        await self.expect(a, b'I', 500000, IDR)
        b = await self.join('B')
        ticket_b = await self.admit(b)
        prior = self.invite
        await self.host.send('rebind', session=self.host.session, serial=1, index=1, **LOCAL)
        notice = await self.host.event('rebound')
        self.assertTrue(notice['session'] == self.host.session and notice['serial'] == 1)
        self.invite = notice['invite']
        former, current = (value.split()[-1].split('-') for value in (prior, self.invite))
        self.assertTrue(former[1] == current[1] == fixture.LOOP)
        self.assertTrue(former[2:4] != current[2:4])
        self.assertTrue(all(a != b for a, b in zip(former[-3:], current[-3:])))
        await self.publish(b'V', 516667, DELTA)
        await self.expect(a, b'V', 516667, DELTA)
        await self.quiet(b)
        await self.allow(b, ticket_b)
        await self.publish(b'I', 1000000, IDR)
        for client in (a, b):
            await self.expect(client, b'I', 1000000, IDR)

        c = await self.join('C')
        ticket_c = await self.admit(c)
        await self.allow(c, ticket_c)
        self.assertTrue(len({ticket_a, ticket_b, ticket_c}) == 3)
        await self.publish(b'I', 1500000, IDR)
        for client in (a, b, c):
            await self.expect(client, b'I', 1500000, IDR)
        for old, ticket in ((a, ticket_a), (b, ticket_b)):
            await self.host.send('remove', id=ticket)
            self.assertEqual((await old.event('end'))['reason'], 'removed')
            self.assertTrue((await self.host.event('left'))['id'] == ticket)
        await self.publish(b'V', 1516667, DELTA)
        await self.expect(c, b'V', 1516667, DELTA)
        await self.host.send('stop')
        self.assertEqual((await c.event('end'))['reason'], 'stopped')

    async def test_tcp_listener_handoff(self):
        await self.exercise_listener_handoff('tcp')

    async def test_quic_listener_handoff(self):
        await self.exercise_listener_handoff('quic')


    async def test_tls_single_application_multi_viewer_and_mix(self):
        await self.start_host('tcp', 'fec-first')
        a = await self.join('A')
        a_id = await self.admit(a)
        await self.quiet(a)
        a_plan = await self.allow(a, a_id)
        await self.publish(b'I', 500001, IDR + b'\xa5' * 6000)
        await self.expect(a, b'I', 500001, IDR + b'\xa5' * 6000)

        b = await self.join('B')
        b_id = await self.admit(b)
        b_plan = await self.allow(b, b_id)
        self.assertEqual(a_plan['generation'], b_plan['generation'])
        self.assertFalse(b_plan['request_idr'])
        await self.publish(b'V', 516668, DELTA, marker=a_plan['admission_revision'])
        await self.expect(a, b'V', 516668, DELTA)
        await self.publish(b'V', 533335, DELTA)
        await self.expect(a, b'V', 533335, DELTA)
        await self.quiet(b)

        c = await self.join('C')
        c_id = await self.admit(c)
        c_plan = await self.allow(c, c_id)
        self.assertEqual(a_plan['generation'], c_plan['generation'])
        self.assertFalse(c_plan['request_idr'])
        await self.host.write(fixture.applied(self.host, 550001))
        await self.publish(b'I', 550001, IDR, marker=b_plan['admission_revision'])
        for client in (a, b):
            await self.expect(client, b'I', 550001, IDR)
        await self.quiet(c)

        await fixture.mix(self.host, 1, 550001, True)
        for client in (a, b, c):
            await client.event('audio')
        await self.publish(b'A', 560001, PCM)
        for client in (a, b):
            await self.expect_silence(client, 560001)
        await self.quiet(c)
        await self.publish(b'I', 566669, IDR)
        for client in (a, b, c):
            await self.expect(client, b'I', 566669, IDR)

        await self.host.send('remove', id=b_id)
        self.assertEqual((await b.event('end'))['reason'], 'removed')
        self.assertEqual((await self.host.event('left'))['id'], b_id)
        await self.publish(b'V', 583336, DELTA)
        for client in (a, c):
            await self.expect(client, b'V', 583336, DELTA)
        b_again = await self.join('B')
        b_again_id = await self.admit(b_again)
        self.assertNotEqual(b_again_id, b_id)
        await self.quiet(b_again)
        await self.host.send('deny', id=b_again_id)
        self.assertEqual((await b_again.event('end'))['reason'], 'denied')

    async def test_quic_approval_barrier_with_lost_first_idr_and_pcm(self):
        await self.start_host('quic', 'lose-first')
        a = await self.join('A')
        await self.allow(a, await self.admit(a))
        await fixture.mix(self.host, 1, 500000, True)
        await a.event('audio')
        await self.publish(b'I', 500000, IDR + b'\xa5' * 6000)
        await self.publish(b'A', 510000, PCM)
        await self.quiet(a)
        await self.publish(b'I', 1000000, IDR)
        await self.expect(a, b'I', 1000000, IDR)
        await self.publish(b'A', 1010000, PCM)
        await self.expect_silence(a, 1010000)
        await self.host.send('stop')
        self.assertEqual((await a.event('end'))['reason'], 'stopped')

    async def test_reset_arrives_after_later_idr_on_both_transports(self):
        # The first IDR was submitted but lost. The complete segment has
        # already become eligible on the host. Only its tail is playable.
        pcm = tone(960)
        decoded = reference(ssm.Native(LIBRARY), pcm)
        self.assertNotEqual(decoded[3360:], bytes(480))
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start_host(protocol, 'lose-first')
                client = await self.join('A')
                await self.allow(client, await self.admit(client))
                await fixture.mix(self.host, 1, 500000, True)
                await client.event('audio')
                await self.publish(b'I', 500000, IDR)
                await self.quiet(client)
                await self.publish(b'I', 1000000, IDR)
                await self.expect(client, b'I', 1000000, IDR)
                await self.publish(b'A', 982500, pcm)
                await self.expect(client, b'A', 1000000, decoded[3360:], revision=1)
                await self.host.send('stop')
                self.assertEqual((await client.event('end'))['reason'], 'stopped')

    async def pcm_before_udp(self, transport):
        await self.start_host(transport, 'pcm-before-udp')
        client = await self.join('A')
        await self.allow(client, await self.admit(client))
        await fixture.mix(self.host, 1, 500000, True)
        await client.event('audio')
        await self.publish(b'I', 500000, IDR)
        await self.publish(b'A', 510000, PCM)
        ack = await self.host.event('preroll_receipt_test')
        self.assertEqual(ack['bytes'], 2 * 154)
        await self.expect(client, b'I', 500000, IDR)
        await self.expect_silence(client, 510000)

    async def test_tls_pcm_can_arrive_before_udp_idr(self):
        await self.pcm_before_udp('tcp')

    async def test_quic_pcm_can_arrive_before_udp_idr(self):
        await self.pcm_before_udp('quic')

    async def test_early_progress_with_parity_pending_does_not_block_other_viewer(self):
        await self.start_host('tcp', 'parity-late')
        a = await self.join('A')
        await self.allow(a, await self.admit(a))
        await self.publish(b'I', 480000, IDR)
        await self.expect(a, b'I', 480000, IDR)
        b = await self.join('B')
        ticket = await self.admit(b)
        await self.allow(b, ticket)
        await fixture.mix(self.host, 1, 500000, True)
        for client in (a, b):
            await client.event('audio')

        async def report(seq, kind, pts, au, previous):
            await self.publish(kind, pts, au)
            for client in (a, b):
                await self.expect(client, kind, pts, au)
            if seq == 1:
                await self.publish(b'A', 510000, PCM)
                await self.expect_silence(a, 510000)
                await self.quiet(b)
            await b.send('playback', seq=seq, generation=1, received_pts_us=pts,
                         decoded_pts_us=-1, selected_pts_us=-1, pending=1, resyncs=0,
                         session=b.session)
            report = await self.host.event('early_progress_test')
            self.assertEqual((report['id'], report['pts'], report['committed_pts'],
                              report['committed']), (ticket, pts, previous, seq > 1))
            receipt = await self.host.event('early_credit_test')
            self.assertEqual((receipt['id'], receipt['frame'], receipt['bytes']),
                             (ticket, seq, len(au)))

        await report(1, b'I', 500000, IDR + b'\xa5' * 6000, -1)
        await self.publish(b'A', 520000, PCM)
        for client in (a, b):
            await self.expect_silence(client, 520000)
        await asyncio.sleep(.1)  # Match the local player's progress throttle.
        await report(2, b'V', 533333, DELTA, 500000)
        await self.publish(b'V', 550000, DELTA)
        for client in (a, b):
            await self.expect(client, b'V', 550000, DELTA)

    async def test_full_peer_queue_rekeys_only_that_viewer(self):
        await self.start_host('tcp', 'stall-b')
        a = await self.join('A')
        await self.allow(a, await self.admit(a))
        await self.publish(b'I', 500000, IDR)
        await self.expect(a, b'I', 500000, IDR)
        b = await self.join('B')
        ticket = await self.admit(b)
        await self.allow(b, ticket)
        await self.publish(b'I', 516667, IDR + b'\xa5' * 6000)
        await self.expect(a, b'I', 516667, IDR + b'\xa5' * 6000)
        for i in range(worker.VIDEO_QUEUE):
            pts = 533334 + i * 16667
            await self.publish(b'V', pts, DELTA)
            await self.expect(a, b'V', pts, DELTA)
        self.assertEqual((await b.event('resumed'))['generation'], 2)
        self.assertEqual((await self.host.event('resumed'))['id'], ticket)
        self.assertEqual((await self.host.event('video_ready_test'))['id'], ticket)
        await self.publish(b'I', 1000000, IDR)
        await self.expect(a, b'I', 1000000, IDR)
        await self.expect(b, b'I', 1000000, IDR, generation=2)

    async def test_idr_only_delivery_recovers_or_retires_only_affected_viewers(self):
        await self.start_host('quic', 'selective-delta')
        clients = []
        for name in ('A', 'B', 'C'):
            client = await self.join(name)
            clients.append(client)
            await self.allow(client, await self.admit(client))
        source, first, fps = self.host.plan['generation'], 500000, 60
        samples = [(b'I' if frame % fps == 0 else b'V', first + frame * 1_000_000 // fps,
                    IDR if frame % fps == 0 else DELTA) for frame in range(13 * fps)]
        received = [[], [], []]
        events = [[], [], []]
        a_finished, c_finished = asyncio.Event(), asyncio.Event()

        async def sample_viewer(n, client):
            while True:
                data = await client.read(3)
                if data.startswith(b'{'):
                    event = worker.unpack(data)
                    events[n].append(event)
                    if event['op'] == 'end':
                        return
                else:
                    received[n].append(worker.SSC2.unpack_from(data)[:3])
                    if n == 0 and len(received[0]) == len(samples):
                        a_finished.set()
                    if n == 2 and received[n][-1][1] == samples[-1][1]:
                        c_finished.set()
                        return

        async def write_all():
            start = worker.NOW()
            last_idr = None
            for kind, pts, au in samples:
                await asyncio.sleep(max(0., start + (pts-first) / 1e6 - worker.NOW()))
                await self.publish(kind, pts, au)
                if kind == b'I':
                    now = worker.NOW()
                    if last_idr is not None:
                        self.assertLess(now - last_idr, worker.MAX_AGE,
                                        'test publisher stalled long enough to trigger ACK expiry')
                    last_idr = now
            async with asyncio.timeout(2):
                await a_finished.wait()
                await c_finished.wait()
            await self.host.send('stop')

        async def host_events():
            while True:
                event = worker.unpack(await self.host.read(6))
                if event['op'] == 'video_plan':
                    self.assertEqual(event['generation'], source)
                    self.assertFalse(event['request_idr'])
                if event['op'] == 'end':
                    return

        # Debug stack capture for every pipe read can slow the 60 Hz test
        # publisher past the IDR receipt deadline. Keep the real workers and
        # their timers untouched, and check the actual cadence above.
        loop = asyncio.get_running_loop()
        debug = loop.get_debug()
        loop.set_debug(False)
        try:
            async with asyncio.timeout(18):
                async with asyncio.TaskGroup() as tasks:
                    tasks.create_task(write_all())
                    tasks.create_task(host_events())
                    for n, client in enumerate(clients):
                        tasks.create_task(sample_viewer(n, client))
        finally:
            loop.set_debug(debug)

        a, b, c = received
        self.assertEqual(a, [(kind, pts, 1) for kind, pts, _ in samples])
        self.assertNotIn('resumed', [event['op'] for event in events[0]])
        self.assertEqual([event['generation'] for event in events[1] if event['op'] == 'resumed'], [2, 3])
        self.assertEqual([event['reason'] for event in events[1] if event['op'] == 'end'], ['lost'])
        self.assertTrue(b and all(kind == b'I' and (pts-first) % 1_000_000 == 0 for kind, pts, _ in b))
        self.assertEqual(set(generation for _, _, generation in b), {1, 2, 3})
        self.assertEqual([event['generation'] for event in events[2] if event['op'] == 'resumed'], [2])
        self.assertTrue(c and all(kind == b'I' for kind, _, generation in c if generation == 1))
        start = next(pts for _, pts, generation in c if generation == 2)
        self.assertEqual(c[-sum(pts >= start for _, pts, _ in samples):],
                         [(kind, pts, 2) for kind, pts, _ in samples if pts >= start])

    async def test_oversize_discards_chain_then_stops_on_second_idr(self):
        await self.start_host('tcp')
        a = await self.join('A')
        ticket = await self.admit(a)
        initial = await self.allow(a, ticket)
        await self.publish(b'I', 500000, IDR)
        await self.expect(a, b'I', 500000, IDR)
        oversized = IDR + b'\xa5' * (ssm.MAX_AU + 1 - len(IDR))
        await self.publish(b'I', 516667, oversized)
        self.host.plan = await self.host.event('video_plan')
        self.assertEqual(self.host.plan['generation'], initial['generation'] + 1)
        self.assertTrue(self.host.plan['request_idr'])
        self.assertEqual((await self.host.event('resumed'))['id'], ticket)
        self.assertEqual((await a.event('resumed'))['generation'], 2)
        self.assertEqual((await self.host.event('video_ready_test'))['id'], ticket)
        await self.publish(b'V', 533334, DELTA)
        await self.quiet(a)
        await self.publish(b'I', 550001, oversized)
        self.assertEqual((await a.event('end'))['reason'], 'unsupported')
        self.assertEqual((await self.host.event('left'))['id'], ticket)
        self.assertEqual((await self.host.event('end'))['reason'], 'unsupported')

    async def test_udp_challenge_binds_the_observed_port_and_expires(self):
        def local_socket():
            sock = worker.udp_socket(fixture.LOOP)
            self.addCleanup(sock.close)
            return sock

        listen, expected, other = local_socket(), local_socket(), local_socket()
        loop = asyncio.get_running_loop()
        path = ssm.SendPath(None, listen, fixture.LOOP, loop.time())
        self.addCleanup(path.close)
        port = listen.getsockname()
        token, challenge = path.token, path.challenge
        routes = []
        task = asyncio.create_task(path.probes(lambda: True, lambda *addr: routes.append(addr)))
        self.addAsyncCleanup(worker.cancel, task)
        expected.sendto(b'P' + bytes(16), port)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(loop.sock_recvfrom(expected, 100), .06)
        expected.sendto(b'P' + token, port)
        packet, source = await asyncio.wait_for(loop.sock_recvfrom(expected, 100), 1.)
        self.assertEqual((packet, source), (b'C' + challenge, port))
        other.sendto(b'P' + token, port)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(loop.sock_recvfrom(other, 100), .06)
        self.assertEqual(routes, [expected.getsockname()])
        self.assertFalse(path.confirm(bytes(16), loop.time()))
        self.assertFalse(path.confirm(challenge, path.deadline))
        self.assertTrue(path.confirm(challenge, loop.time()))
        self.assertEqual(path.endpoint, expected.getsockname())

    async def test_missing_library_and_both_profile_mismatches(self):
        async with MediaProcess(missing=True) as missing:
            await missing.send('prepare', version=2, video_profile=worker.SUNSHINE)
            self.assertEqual((await missing.event('end'))['reason'], 'unsupported')
        for host_enabled in (False, True):
            await self.start_host('tcp', enabled=host_enabled)
            a = await self.join('A', enabled=not host_enabled)
            self.assertEqual((await a.event('end'))['reason'], 'unsupported')
            # Profile failure precedes an application ticket.
            with self.assertRaises(TimeoutError):
                await self.host.read(.08)

    @unittest.skipUnless(os.environ.get('HDRSHOT_SSM_TEST_REAL_AUS'), 'optional 4K synthetic .ssau')
    async def test_paced_three_viewers_synthetic_capture(self):
        bits = int(os.environ.get('HDRSHOT_SSM_TEST_DEPTH', '10'))
        fps = 60 if bits == 10 else 30
        spec = dict(fixture.MEDIA, width=3840, height=2160, bits=bits,
                    color='pq' if bits == 10 else '709')
        await self.start_host('quic', media_spec=spec)
        clients = []
        for name in ('A', 'B', 'C'):
            client = await self.join(name)
            clients.append(client)
            await self.allow(client, await self.admit(client))

        samples = []
        with open(os.environ['HDRSHOT_SSM_TEST_REAL_AUS'], 'rb') as source:
            for i in range(fps * 3):
                magic, size, frame, key, _, _, _, _, pts = CAPTURE_HEADER.unpack(
                    source.read(CAPTURE_HEADER.size))
                self.assertEqual((magic, frame), (b'SSAU', i))
                samples.append((b'I' if key else b'V', pts, source.read(size)))

        async def read_all(client):
            for sample in samples:
                await self.expect(client, *sample)

        async def write_all():
            start = worker.NOW()
            for kind, pts, au in samples:
                await asyncio.sleep(max(0, start + pts / 1e6 - worker.NOW()))
                await self.publish(kind, pts, au)

        await asyncio.gather(write_all(), *[read_all(client) for client in clients])


def child(protocol, scenario, library):
    fixture.configure('both', 'loop', 'normal')
    host = worker.Host
    worker.Host = lambda options, video=None: host(
        options, ('tcp', 'quic') if protocol == 'both' else (protocol,), video)

    def configured_video():
        # The launch test separately uses fixed discovery. This test runner
        # directly injects only the specific build under test.
        native, transport = ssm.Native(library), ssm
        transport.native = native
        return transport

    worker.load_video = configured_video
    ready = worker.Member.video_ready

    def notify_ready(self, item, now):
        path = self.video_path
        before = path is None or path.endpoint is None
        ready(self, item, now)
        if before and path and path.endpoint:
            worker.emit('video_ready_test', id=self.ticket)

    worker.Member.video_ready = notify_ready
    if scenario == 'rotate-entry':
        # Exercise the real retirement and admission paths without configuring
        # another address. Only the different-IP decision is forced here.
        update = host.rebind

        async def rotate(self, item):
            worker.require(item['ip'] == self.interface.ip == fixture.LOOP)
            await self.listen(worker.Interface(item['ip'], item['prefix'], item['index']))
            await update(self, item)

        host.rebind = rotate


    if scenario == 'stall-b':
        run, media_send = worker.Member.run, worker.Member.write_video

        async def named(self, name):
            self.test_stall = name == 'B'
            await run(self, name)

        def stall(self, delivery):
            if self.test_stall and self.generation == 1 and delivery.udp_bytes:
                return False
            return media_send(self, delivery)

        worker.Member.run, worker.Member.write_video = named, stall
        ssm.BATCH = 1
    elif scenario == 'selective-delta':
        run, write_video, send = worker.Member.run, worker.Member.write_video, ssm.datagram
        drop_delta = False

        async def named(self, name):
            self.test_name = name
            await run(self, name)

        def select(self, delivery):
            nonlocal drop_delta
            drop_delta = (delivery.packet.startswith(b'V') and
                          (self.test_name == 'B' or self.test_name == 'C' and self.generation == 1))
            try:
                return write_video(self, delivery)
            finally:
                drop_delta = False

        def simulated_loss(sock, packet, endpoint):
            if drop_delta and len(packet) == ssm.UDP_BYTES:
                return True  # Successful send followed by deterministic synthetic network loss.
            return send(sock, packet, endpoint)

        worker.Member.run, worker.Member.write_video, ssm.datagram = named, select, simulated_loss
    elif scenario == 'pcm-before-udp':
        submit, receive_ack, held = ssm.datagram, worker.Member.accept_ack, {}

        def hold_idr(sock, packet, endpoint):
            if len(packet) == ssm.UDP_BYTES and ssm.FRAME.unpack_from(packet, 12)[0] == 1:
                held.setdefault(endpoint, []).append((sock, packet, endpoint))
                return True
            return submit(sock, packet, endpoint)

        def release_after_pcm_receipt(self, item, now):
            receive_ack(self, item, now)
            if item['bytes'] < 2 * 154:
                return  # Both compressed packets must be receipted before UDP is released.
            if packets := held.pop(self.video_path.endpoint, []):
                worker.emit('preroll_receipt_test', bytes=item['bytes'])
                for sock, packet, endpoint in packets:
                    if not submit(sock, packet, endpoint):
                        raise AssertionError('could not release delayed synthetic UDP')

        ssm.datagram, worker.Member.accept_ack = hold_idr, release_after_pcm_receipt
    elif scenario == 'parity-late':
        run, write_video = worker.Member.run, worker.Member.write_video
        send, progress = ssm.SendPath.send_one, worker.Member.accept_playback
        credit = worker.Member.credit_video_ack

        async def named(self, name):
            self.test_tail = name == 'B'
            self.test_released = set()
            await run(self, name)

        def assign_owner(self, delivery):
            self.video_path.test_member = self
            return write_video(self, delivery)

        def hold_parity(self, frame, current):
            member = self.test_member
            if (member.test_tail and frame <= 2 and frame not in member.test_released
                    and self.next_shard == self.count - 1):
                return False
            return send(self, frame, current)

        def release_on_progress(self, item, now):
            accepted = progress(self, item, now)
            if accepted and self.test_tail and (delivery := self.ackable_video()):
                if delivery.early_ack and delivery.frame not in self.test_released:
                    worker.emit('early_progress_test', id=self.ticket, pts=delivery.pts,
                                committed_pts=self.video_pts, committed=self.admission.committed)
                    self.test_released.add(delivery.frame)
                    self.host.changed.set()
            return accepted

        def report_credit(self, frame_id, payload, now):
            before = self.video_net
            credit(self, frame_id, payload, now)
            if self.test_tail and frame_id <= 2 and self.video_net > before:
                worker.emit('early_credit_test', id=self.ticket, frame=frame_id,
                            bytes=self.video_net - before)

        worker.Member.run, worker.Member.write_video = named, assign_owner
        worker.Member.accept_playback, worker.Member.credit_video_ack = release_on_progress, report_credit
        ssm.SendPath.send_one = hold_parity
    elif scenario in ('fec-first', 'lose-first'):
        submit, dropped = ssm.datagram, set()

        def simulated_loss(sock, packet, endpoint):
            if len(packet) == ssm.UDP_BYTES and ssm.FRAME.unpack_from(packet, 12)[0] == 1:
                if scenario == 'lose-first' or endpoint not in dropped:
                    dropped.add(endpoint)
                    return True
            return submit(sock, packet, endpoint)

        ssm.datagram = simulated_loss
    asyncio.run(worker.main())


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--child':
        child(*sys.argv[2:])
    else:
        unittest.main(verbosity=2)
