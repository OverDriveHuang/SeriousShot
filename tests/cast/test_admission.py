"""Admission proofs and per-ticket media boundaries, with no sockets."""
import unittest
from unittest.mock import patch

from fixture import worker as w
from test_wire import IDR, PCM, Wire


def video(pts, source, capture, tail=b''):
    return w.SSC2.pack(b'i', pts, source, capture)+IDR[25:]+tail


def pcm(pts, source, floor, revision=4):
    return w.MEDIA.pack(b'a', floor)+w.SSC2.pack(b'A', pts, source, revision)+PCM[25:]


def applied(host, pts, **extra):
    item = {k:host.plan[k] for k in ('revision','generation','target_bps','peak_bps','fps')}
    item.update(op='video_applied', session=host.session, first_pts_us=pts, status='applied')
    item.update(extra)
    return item


class Admission(unittest.TestCase):
    setUp, pending, joined, activate = Wire.setUp, Wire.pending, Wire.joined, Wire.activate

    def start(self):
        a = self.joined()
        self.assertEqual(self.host.plan['generation'], 2)
        self.host.source_packet(video(1,2,2))
        self.assertTrue(a.write_media())
        return a

    def test_no_network_media_on_the_local_pipe_or_local_markers_on_wire(self):
        for item in (IDR, PCM, b'a', b'v', pcm(1,2,2), w.MEDIA.pack(b'a', 0)+IDR,
                     w.MEDIA.pack(b'a', 0)+pcm(1,2,0), pcm(2,2,0)+b'x'*3840):
            with self.assertRaises(ValueError):
                self.host.source_packet(item)
        for item in (pcm(1,2,0), video(2,2,2), video(2,2,2).upper()):
            with self.assertRaises(ValueError):
                w.atomic(item)

    def test_same_source_requires_an_actual_new_event_and_new_surface(self):
        a = self.start()
        b = self.joined()
        self.assertEqual((self.host.plan['generation'], self.host.plan['revision']), (2,3))
        self.assertTrue(self.host.plan['request_idr'])
        for update in (dict(status='dropped', first_pts_us=-1), dict(session='0'*32),
                       dict(generation=1), dict(revision=2)):
            self.host.video_feedback(applied(self.host, 2, **update))
        self.host.source_packet(video(2,2,2))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)
        self.host.source_packet(video(3,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)  # even a real surface cannot be replayed later
        self.host.video_feedback(applied(self.host, 2))
        self.assertFalse(b.queue)
        self.host.source_packet(video(500000,2,2))
        self.assertFalse(a.queue or b.queue)
        self.host.source_packet(video(4,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        self.assertEqual(b.start, 4)

    def test_wrong_video_feedback_never_proves_admission(self):
        plan = dict(revision=3, generation=2, target_bps=6_666_000, peak_bps=6_666_000,
                    fps=30, probe=False, suspended=False)
        proof = dict(op='video_applied', session=self.host.session,
                     first_pts_us=100, status='applied',
                     **{k:plan[k] for k in ('revision','generation','target_bps','peak_bps','fps')})
        for update in (dict(target_bps=6666664), dict(peak_bps=6666664), dict(peak_bps=0),
                       dict(status='dropped'), dict(first_pts_us=-1), dict(status='encoder_failed'),
                       dict(fps=15), dict(generation=1), dict(revision=2)):
            e = w.Encoding()
            e.observe(dict(proof, **update), plan)
            self.assertFalse(e.applied)
        e = w.Encoding()
        event = e.observe(proof, plan)
        self.assertIsNotNone(event)
        self.assertEqual(e.observe(proof, plan), event)
        self.assertIsNone(e.observe(dict(proof, status='dropped', first_pts_us=-1), plan))
        self.assertEqual(e.first, 100)
        for pts in (99,101):
            self.assertNotEqual(e.observe(dict(proof, first_pts_us=pts), plan), event)
            self.assertEqual(e.first, 100)
        self.assertIsNone(w.Encoding().observe(proof, dict(plan, suspended=True, probe=True)))

    def test_rejected_preflight_future_or_wrong_source_cannot_set_the_clock(self):
        a = self.joined()
        for packet in (video(700,1,0), video(701,2,0), video(702,2,3), video(703,1,1),
                       video(704,3,3), video(705,2,1)):
            self.host.source_packet(packet)
            self.assertFalse(a.queue)
        self.host.source_packet(video(1,2,2))
        self.assertTrue(a.write_media())
        self.assertEqual(a.video_pts, 1)

    def test_no_partial_or_old_source_credit_on_consecutive_approvals(self):
        a = self.start()
        self.host.reconcile(refresh=True)
        self.assertEqual(a.video_pts, 1)  # useful for old playback, no admission credit
        b = self.joined()
        self.assertEqual(self.host.plan['generation'], 4)
        self.host.source_packet(video(2,4,4,b'x'*50000))
        self.assertTrue(a.write_media())
        self.assertFalse(b.video_pts >= 0)
        c = self.joined()
        self.assertEqual(self.host.plan['generation'], 5)
        self.assertFalse(a.queue or b.queue or c.queue)
        self.assertEqual(a.generation, 2)

    def test_quantized_boundary_does_not_round_up_shared_capacity(self):
        b = w.Budget(8_000_000, 2_500_000, False, 30)
        b.limit = 40_000_000
        self.assertEqual(b.room(6), 6_666_000)
        b.sound(0, True)
        for delta, expected in ((-1,2_499_000),(0,2_500_000),(1,2_500_000)):
            b.limit = 24_216_000+delta
            self.assertEqual(b.room(6), expected)

    def test_audience_overlap_does_not_share_an_approval(self):
        a = self.start()
        b = self.joined()
        self.host.video_feedback(applied(self.host, 2))
        c = self.joined()
        self.assertEqual((b.admission.marker, c.admission.marker), (3,4))
        self.host.video_feedback(applied(self.host, 2, revision=3))
        self.host.source_packet(video(2,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        self.assertFalse(c.queue)
        # An updated bitrate can be applied to a surface still belonging to B.
        self.host.video_feedback(applied(self.host, 3))
        self.host.source_packet(video(3,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        self.assertFalse(c.queue)
        self.host.source_packet(video(4,2,4))
        self.assertTrue(all(m.write_media() for m in (a,b,c)))
        self.assertEqual([m.start for m in (a,b,c)], [1,2,4])
        self.host.source_packet(video(1000,2,3))
        self.assertFalse(a.queue or b.queue or c.queue)
        self.host.source_packet(video(5,2,4))
        self.assertTrue(all(m.write_media() for m in (a,b,c)))

    def test_superseded_approval_needs_current_applied_then_key(self):
        a = self.start()
        b, c = self.joined(), self.joined()
        self.host.video_feedback(applied(self.host, 2, revision=3))
        self.host.source_packet(video(2,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue or c.queue)
        self.host.video_feedback(applied(self.host, 5))
        self.host.source_packet(video(3,2,3))
        self.host.source_packet(video(4,2,4))
        self.assertTrue(a.write_media() and a.write_media())
        self.assertFalse(b.queue or c.queue)
        delta = w.SSC2.pack(b'v',5,2,4)+b'\0\0\1\x02\x01\x80'
        self.host.source_packet(delta)
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue or c.queue)
        self.host.source_packet(video(6,2,4))
        self.assertTrue(all(m.write_media() for m in (a,b,c)))
        self.assertEqual((b.start,c.start), (6,6))

    def test_current_source_keeps_queued_media_and_real_charge(self):
        self.activate()
        a = self.start()
        self.host.source_packet(video(2,2,2,b'x'*18000))
        self.host.source_packet(pcm(3,2,3))
        self.assertTrue(a.write_media())
        prior = a.queue[0]
        charged, offset = a.flight(), prior.offset
        self.assertTrue(0 < offset < len(prior.packet))
        b = self.joined()
        self.assertEqual((self.host.plan['generation'], a.generation, a.start), (2,1,1))
        self.assertIs(a.queue[0], prior)
        self.assertEqual((a.flight(), prior.offset), (charged,offset))
        self.assertTrue(a.write_media() and a.write_media())
        self.assertFalse(a.queue or b.queue)
        self.assertEqual(a.link.out[-1], (w.SSC2.pack(b'A',3,1,4)+PCM[25:],w.AUDIO))

    def test_expired_partial_frame_only_restarts_its_own_reader(self):
        self.activate()
        a = self.start()
        b = self.joined()
        self.host.video_feedback(applied(self.host, 2))
        self.host.source_packet(video(2,2,3,b'x'*18000))
        self.host.source_packet(pcm(3,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        held = a.queue[0]
        snapshot = a.flight(), held.offset, a.start, a.generation, a.admission
        self.assertGreater(held.offset, 0)
        charged = b.flight()
        plan = self.host.plan.copy()
        self.messages.clear()
        b.queue[0].queued -= w.MAX_AGE+1
        self.assertTrue(b.write_media())
        self.assertEqual(self.messages, [('resumed', dict(id=b.ticket, generation=2))])
        self.assertEqual(self.host.plan, plan)
        self.assertIs(a.queue[0], held)
        self.assertEqual((a.flight(), held.offset, a.start, a.generation, a.admission), snapshot)
        self.assertEqual((len(b.queue), b.flight(), b.start), (0, charged, None))
        self.assertTrue(b.write_control())
        self.assertTrue(a.write_media() and a.write_media())
        self.host.source_packet(w.SSC2.pack(b'v',4,2,3)+b'\0\0\1\x02\x01\x80')
        self.host.source_packet(pcm(4,2,4))
        self.assertFalse(b.queue)
        self.assertTrue(a.write_media() and a.write_media())
        self.host.source_packet(video(5,2,3))
        self.host.source_packet(pcm(5,2,4))
        self.host.source_packet(pcm(6,2,5))
        self.assertEqual([p.pts for p in a.queue], [5,5,6])
        self.assertEqual([p.pts for p in b.queue], [5,6])
        self.assertIs(a.queue[0].packet, b.queue[0].packet)
        self.assertIs(a.queue[-1].packet, b.queue[-1].packet)
        self.assertTrue(b.write_media() and b.write_media())
        self.assertEqual((a.generation,b.generation,b.start), (1,2,5))

    def test_local_restart_never_grants_an_unproved_approval(self):
        a = self.start()
        b = self.joined()
        self.host.resync(b)
        self.assertTrue(b.write_control())
        self.host.source_packet(video(2,2,2))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)
        self.host.source_packet(video(3,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)
        self.host.video_feedback(applied(self.host, 3))
        self.host.source_packet(video(4,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        self.assertEqual((a.start,b.start), (1,4))

    def test_local_pause_retains_proof_but_cannot_receive_media(self):
        a = self.start()
        b = self.joined()
        budget = self.host.budget
        self.messages.clear()
        budget.paused[b.ticket] = 'decode'
        budget.sync((b.ticket,))
        self.host.reconcile()
        self.assertTrue(b.write_control() and b.suspended)
        self.host.video_feedback(applied(self.host, 2))
        self.host.source_packet(video(2,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue or b.write_media())
        del budget.paused[b.ticket]
        budget.sync((b.ticket,))
        self.host.reconcile()
        self.assertTrue(b.write_control() and not b.suspended)
        self.assertEqual([op for op,_ in self.messages], ['paused','resumed'])
        self.assertFalse(b.queue)
        self.host.source_packet(video(3,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        self.assertEqual((a.start,b.start), (1,3))

    def test_check_first_sample_and_ticket_again_at_handoff(self):
        self.activate()
        a = self.start()
        b = self.joined()
        for pts in (3_500_000,3_510_000):
            self.host.source_packet(pcm(pts,2,pts))
            self.assertTrue(a.write_media())
            self.assertFalse(b.queue)
        first = 3_516_666
        self.host.video_feedback(applied(self.host, first))
        self.host.source_packet(video(first,2,3))
        self.host.source_packet(pcm(3_520_000,2,first-1))
        self.host.source_packet(pcm(3_530_000,2,first))
        self.assertTrue(a.write_media() and a.write_media() and a.write_media())
        self.assertEqual([item.pts for item in b.queue], [first,3_530_000])
        item = b.queue[0]
        seat = b.admission
        self.assertFalse(b.playing(w.NOW()))
        item.admission = a.admission
        self.assertFalse(b.write_media())
        item.admission = seat
        item.evidence = 2
        self.assertFalse(b.write_media())
        item.evidence = 3
        self.assertTrue(b.write_media() and b.playing(w.NOW()))
        b.queue[0].evidence = first-1
        self.assertFalse(b.write_media())
        b.queue[0].evidence = first
        self.assertTrue(b.write_media())
        self.assertEqual(b.link.out[-1], (w.SSC2.pack(b'A',3_530_000,1,4)+PCM[25:],w.AUDIO))
        self.assertFalse(b.queue)

    def test_approval_timeout_stale_connection_and_rejoin(self):
        a = self.start()
        old = self.joined()
        self.host.video_feedback(applied(self.host, 2))
        old.stop('removed')
        self.assertIsNone(old.admission)
        pending = self.pending()
        self.assertTrue(pending.write_control() and pending.write_control())
        self.assertIsNone(pending.admission)
        with patch.object(w, 'NOW', return_value=pending.deadline):
            self.assertFalse(pending.write_control())
        self.assertTrue(pending.closed.is_set())
        self.assertIsNone(pending.admission)
        recent = self.joined()
        self.assertNotEqual(recent.ticket, old.ticket)
        self.host.video_feedback(applied(self.host, 2, revision=3))
        self.host.source_packet(video(2,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(old.queue or recent.queue or pending.queue)
        self.host.video_feedback(applied(self.host, 3))
        self.host.source_packet(video(3,2,4))
        self.assertTrue(a.write_media() and recent.write_media())
        a.pulse.last = recent.pulse.last = w.NOW()-w.LIVENESS
        other = self.joined()
        self.assertEqual(self.host.plan['generation'], 3)
        self.host.source_packet(video(4,3,5))
        self.assertFalse(a.queue or recent.queue)
        self.assertTrue(other.write_media())

    def test_keep_a_proved_floor_through_a_hot_adjustment(self):
        a = self.start()
        b = self.joined()
        self.host.video_feedback(applied(self.host, 3))
        budget = self.host.budget
        budget.limit = 1_800_000
        budget.apply(w.NOW(), 'pressure')
        self.host.reconcile()
        self.assertEqual((self.host.plan['generation'], self.host.plan['revision']), (2,4))
        self.assertFalse(self.host.plan['request_idr'])
        self.host.source_packet(video(999,2,4))  # hot plan did not create capture 4
        self.assertFalse(a.queue or b.queue)
        self.host.source_packet(video(2,2,2))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)
        self.host.source_packet(video(3,2,3))
        self.assertTrue(a.write_media() and b.write_media())
        self.assertEqual(b.admission.minimum, 3)

    def test_future_pts_and_preapproval_feedback_never_replace_a_proof(self):
        a = self.start()
        b = self.joined()
        self.host.video_feedback(applied(self.host, 1))  # earlier than any possible acceptance
        self.host.source_packet(video(2,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)
        self.host.video_feedback(applied(self.host, 3))
        self.host.source_packet(video(3,2,3))
        self.assertTrue(a.write_media())
        self.assertFalse(b.queue)
        self.host.reconcile(refresh=True)
        self.host.source_packet(video(999,2,3))
        self.host.source_packet(video(998,3,3))
        self.assertFalse(a.queue or b.queue)
        self.host.source_packet(video(4,3,4))
        self.assertTrue(a.write_media() and b.write_media())

    def test_static_surface_after_12_seconds_never_proves_fresh_admission(self):
        self.activate()
        a = self.start()
        b = self.joined()
        self.host.video_feedback(applied(self.host, 500_000))
        origin = w.NOW()
        # The production receiver owns the 12 s watchdog. Simulate its
        # withdrawal here while the old surface remains independently valid.
        with patch.object(w, 'NOW') as clock:
            for n in range(1, 27):
                clock.return_value = origin+n*.5
                for m in (a,b):
                    if m.active and n % 4 == 1 and n > 1:
                        ping = m.pulse.ping(clock.return_value-.002)
                        self.assertTrue(m.pulse.accept(ping, clock.return_value))
                if n in (5,13):
                    self.host.budget.device_fps = 30 if n == 5 else 15
                    self.host.budget.apply(w.NOW(), 'pressure')
                    self.host.reconcile()
                    self.host.video_feedback(applied(self.host, n*500_000))
                if n == 25:
                    b.stop('lost')
                pts = n*500_000
                self.host.source_packet(video(pts,2,2))
                self.host.source_packet(pcm(pts,2,pts))
                self.assertTrue(a.write_media() and a.write_media())
                self.assertFalse(b.queue)
                self.assertEqual(a.video_pts, pts)
                self.assertEqual(self.host.plan['fps'], 60 if n < 5 else 30 if n < 13 else 15)
            c = self.joined()
            self.assertEqual((self.host.plan['generation'], c.admission.marker), (2,6))
            self.host.video_feedback(applied(self.host, 13_500_000))
            self.host.source_packet(video(13_500_000,2,2))
            self.assertTrue(a.write_media())
            self.assertFalse(b.queue or c.queue)
            self.host.source_packet(video(13_600_000,2,6))
            self.assertTrue(a.write_media() and c.write_media())
            self.assertFalse(b.queue)
            self.host.source_packet(video(14_000_000,2,6))
            self.gate.byte[0] = 2
            self.assertFalse(a.write_media() or c.write_media())
            self.assertTrue(self.host.stopping)
            self.assertFalse(a.admission or b.admission or c.admission)

    def test_nonstandard_dimensions_and_non_kilobit_options(self):
        from fixture import MEDIA, host_options
        for width, height, reference, floor in (
                (320,180,1_000_000,500_000), (1574,866,3_243_000,810_000),
                (1920,1080,4_000_000,1_000_000), (3840,2160,8_000_000,2_500_000)):
            for preference in ('smooth','quality'):
                media = dict(MEDIA, width=width, height=height)
                options = dict(ip='10.0.0.3', prefix=24,
                               **host_options(media, self.gate, preference=preference))
                host = w.Host(options)
                self.addCleanup(host.gate.close)
                target = reference*(2 if preference=='quality' else 1)
                self.assertEqual((host.budget.ref, host.budget.floor), (target, floor))
                for wrong in (dict(floor_bps=floor+8), dict(reference_bps=target+8),
                              dict(plan=dict(options['plan'], peak_bps=target-8))):
                    with self.assertRaises(ValueError):
                        w.Host(dict(options, **wrong))
