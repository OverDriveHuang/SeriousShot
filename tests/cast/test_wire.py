"""Focused framing, approval, generation and one-byte gate checks."""
import json
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from fixture import Gate, MEDIA, host_options, worker as w
import seal

IDR = bytes.fromhex('49000000000000000100000000000000020000000000000000'
                  '00000001400180000000014201800000000144018000000001260180')
FRAGMENT = bytes.fromhex('46000000000000000200000000000000070000003500000000') + IDR
PCM = bytes.fromhex('410000000000000003000000000000000200000000000000040100ffff')


class Link:
    kind = 'quic'
    inputs = {0:None}

    def __init__(self):
        self.out = []

    def submit(self, raw, lane):
        self.out.append((raw[4:], lane))

    def pending(self):
        return 0


class Wire(unittest.TestCase):
    def setUp(self):
        self.gate = Gate()
        self.addCleanup(self.gate.close)
        self.host = w.Host(dict(ip='10.0.0.3', prefix=24, **host_options(MEDIA, self.gate)))
        self.addCleanup(self.host.gate.close)
        self.host.invite = SimpleNamespace(room='0'*32)
        self.messages = []
        event = patch.object(w,'emit',lambda event,**data:self.messages.append((event,data)))
        event.start()
        self.addCleanup(event.stop)

    def pending(self):
        peer = w.Member(self.host,Link())
        self.host.members[peer.ticket] = peer
        self.host.budget.request(w.NOW(),peer.ticket)
        peer.deadline = self.host.budget.pending[peer.ticket]
        peer.decide('allow')
        self.assertTrue(peer.write_control())
        peer.confirmed = True
        peer.approve()
        return peer

    def joined(self):
        peer = self.pending()
        for _ in range(3):
            self.assertTrue(peer.write_control())
        self.assertTrue(peer.active)
        return peer

    def activate(self):
        self.host.audio_state(dict(op='audio_state', session=self.host.session,
                                   revision=4, through=3, pts=3, enabled=True))
        self.gate.byte[0] = 1
        self.host.check_stop()

    def test_binary_vectors(self):
        self.assertEqual(w.frame(IDR)[:4],bytes.fromhex('00000035'))
        self.assertEqual(w.frame(FRAGMENT)[:4],bytes.fromhex('0000004e'))
        self.assertEqual(w.atomic(IDR),(b'I',1,2,0))
        self.assertEqual(w.atomic(PCM),(b'A',3,2,4))
        self.assertEqual(w.Assembly().append(FRAGMENT,2), IDR)
        with self.assertRaises(ValueError):
            w.unpack(b'{"op":"stop","op":"host"}')
        for packet in (IDR[:25]+IDR[-7:], b'V'+IDR[1:], IDR[:17]+b'\1'+IDR[18:],
                       IDR[:-3]+b'\x26\0\x80', IDR[:-1], PCM[:-1], PCM+bytes(3840),
                       PCM[:17]+bytes(8)+PCM[25:], PCM[:9]+bytes(8)+PCM[17:]):
            with self.assertRaises(ValueError):
                w.atomic(packet)
        for invalid in (True,2.,-1,'2',2**53):
            with self.assertRaises(ValueError):
                w.number(invalid)

    def test_fragments_cannot_overlap_or_relabel(self):
        head = FRAGMENT[:35]
        def piece(epoch=2, seq=7, size=len(IDR), offset=10):
            return w.FRAGMENT.pack(b'F',epoch,seq,size,offset)+IDR[10:]
        for invalid in (piece(offset=9),piece(offset=11),piece(seq=8),piece(size=len(IDR)+1),
                        piece(size=w.MAX_PACKET+1),piece(epoch=3),head,FRAGMENT[:25],
                        FRAGMENT+b'x'*w.WIRE):
            a = w.Assembly()
            self.assertIsNone(a.append(head,2))
            with self.assertRaises(ValueError):
                a.append(invalid,2)
        a = w.Assembly()
        a.append(head,2)
        self.assertEqual(a.append(piece(),2),IDR)
        with self.assertRaises(ValueError):
            a.append(FRAGMENT,2)
        a.reset()
        self.assertIsNone(a.append(piece(),3))
        with self.assertRaises(ValueError):
            a.append(w.FRAGMENT.pack(b'F',3,8,len(IDR),0)+IDR,3)

    def test_ack_boundaries_survive_generation_changes(self):
        ledger = w.Ledger()
        for generation in (1,1,2):
            record = SimpleNamespace(generation=generation, source=9, queued=0, revision=0)
            ledger.post(100,record,71)
        for count,gen in ((99,1),(301,2),(200,2),(300,1)):
            with self.assertRaises(ValueError):
                ledger.accept(count,gen)
            self.assertEqual(ledger.acked,0)
        self.assertEqual(len(ledger.accept(200,1)),2)
        self.assertFalse(ledger.accept(100,1))
        self.assertEqual(len(ledger.accept(300,2)),1)
        self.assertFalse(ledger.records)

    def test_three_approvals_are_immutable_across_sound_change(self):
        member = self.pending()
        self.assertTrue(member.write_control())
        self.activate()
        self.assertFalse(member.active)
        self.assertFalse(member.queue)
        for _ in range(3):
            self.assertTrue(member.write_control())
        records = [(w.unpack(data),lane) for data,lane in member.link.out]
        self.assertEqual([lane for _,lane in records], [0,0,3,7,0])
        self.assertTrue(records[1][0] == records[2][0] == records[3][0])
        self.assertFalse(records[1][0]['enabled'])
        self.assertEqual((records[4][0]['op'], records[4][0]['revision']), ('audio',4))
        self.assertTrue(member.active)

    def test_capacity_disappears_during_quic_approval(self):
        member = self.pending()
        self.assertTrue(member.write_control())
        self.host.budget.limit = 1
        for _ in range(3):
            self.assertTrue(member.write_control())
        self.assertTrue(member.active and member.suspended)
        self.assertEqual([name for name,_ in self.messages if name != 'video_plan'], ['joined','paused'])
        self.assertEqual(w.unpack(member.link.out[-1][0])['op'],'paused')
        self.assertEqual(self.host.plan['target_bps'],0)

    def test_last_active_decoder_stays_a_decoder_pause(self):
        member = self.joined()
        key = member.ticket
        self.messages.clear()
        sample = w.Sample(3000, .004, True, True, 0, .001)
        for i in range(1, 5):
            self.host.budget.tick(i/4, .25, {key: sample}, 0)
            self.host.reconcile()
        self.assertTrue(self.host.plan['suspended'] and member.suspended)
        pauses = [data for op, data in self.messages if op == 'paused']
        self.assertEqual(len(pauses), 1)
        self.assertEqual((pauses[0]['generation'], pauses[0]['reason']), (3, 'decoder'))
        self.assertEqual(w.unpack(member.controls[-1][1][4:])['reason'], 'decoder')

    def test_last_healthy_exit_still_probes_the_parked_decoder(self):
        a, b = self.joined(), self.joined()
        a.link.out.clear()
        # Drive the real control serializers and wire handlers against a
        # memory link. Only the local clock, viewer pipe and sockets are absent.
        viewer = object.__new__(w.Viewer)
        viewer.approved = viewer.dynamic = True
        viewer.suspended = False
        viewer.generation, viewer.probe_seq = 1, 0
        viewer.start, viewer.last_video = None, -1
        viewer.session = 'f'*32
        viewer.binding = a.binding
        viewer.mix = self.host.mix.copy()
        viewer.link = Link()
        viewer.assembly, viewer.playback = w.Assembly(), w.Playback()
        viewer.pipe = SimpleNamespace(emit=lambda *args, **kw: None)
        viewer.transition = SimpleNamespace(set=lambda: None)
        now = w.NOW()
        for i in range(1,5):
            samples = {member.ticket: w.Sample(3000, .004, True, member is a, 0, .001)
                       for member in (a,b)}
            self.host.budget.tick(now+i/4, .25, samples, 0)
            self.host.reconcile()
            if a.controls:
                self.assertTrue(a.write_control())
                viewer.state(w.unpack(a.link.out.pop()[0]))
        self.assertTrue(viewer.suspended and not self.host.plan['suspended'])
        self.assertEqual(viewer.generation, 3)
        b.stop('removed')
        self.host.reconcile()
        self.assertTrue(self.host.plan['suspended'] and a.suspended)
        self.assertFalse(a.controls)
        for seq in (1, 2, 3):
            at = now+seq*2+.1
            with patch.object(w, 'NOW', return_value=at):
                challenge = a.pulse.ping(at-.01)
                self.assertTrue(a.pulse.accept(challenge, at-.006))
                if seq > 1:
                    viewer.progress(dict(op='playback', session=viewer.session,
                        generation=viewer.generation, seq=seq, received_pts_us=-1,
                        decoded_pts_us=-1, selected_pts_us=-1, pending=0, resyncs=0))
                    feedback = w.unpack(viewer.link.out.pop()[0])
                    self.assertEqual(feedback['op'], 'playback')
                    self.assertTrue(a.playback.update(feedback, at, a.generation, a.start, a.video_pts))
                self.host.probes(at)
                while self.host.dispatch(at):
                    self.assertLessEqual(len(a.link.out), 7)
                self.assertEqual(sum(len(raw)+4 for raw,lane in a.link.out), w.PROBE_TOTAL)
                for raw,lane in a.link.out:
                    self.assertEqual(lane, 0)
                    item = w.unpack(raw)
                    self.assertEqual(item['op'], 'probe')
                    viewer.probe(item, len(raw)+4)
                a.link.out.clear()
                self.assertEqual(len(viewer.link.out), 2)
                for j, (raw,lane) in enumerate(viewer.link.out):
                    a.probe.accept(w.unpack(raw), at+.005+j*.01)
                viewer.link.out.clear()
                self.host.probes(at+.016)
            self.assertEqual(a.suspended, seq < 3)
            self.assertEqual(self.host.plan['suspended'], seq < 3)
        self.assertTrue(a.write_control())
        viewer.state(w.unpack(a.link.out.pop()[0]))
        self.assertFalse(viewer.suspended)
        self.assertEqual(viewer.generation, 4)
        plan = self.host.plan
        self.assertEqual((plan['target_bps'],plan['fps'],plan['request_idr']), (500000,15,True))
        self.host.source_packet(w.SSC2.pack(b'i',1,plan['generation'],plan['revision'])+IDR[25:])
        self.assertTrue(a.write_media())
        frame = viewer.assembly.append(a.link.out.pop()[0], viewer.generation)
        self.assertEqual(w.atomic(frame), (b'I',1,4,0))

    def test_revoke_between_polls_and_per_recipient_last_check(self):
        a, b = self.joined(), self.joined()
        self.activate()
        for member in (a,b):
            self.assertTrue(member.write_control())
        source = self.host.plan['generation']
        self.host.source_packet(w.SSC2.pack(b'i',1,source,self.host.plan['revision'])+IDR[25:])
        self.host.source_packet(w.MEDIA.pack(b'a',3)+w.SSC2.pack(b'A',3,source,4)+PCM[25:])
        for member in (a,b):
            self.assertTrue(member.write_media())
        self.messages.clear()
        written = []
        def preempted(raw,lane):
            # Emulate descheduling AFTER the last check: this one handoff
            # can complete, but there must still be no seal at this point.
            self.gate.byte[0] = 0
            self.assertEqual(self.messages,[])
            written.append(lane)
        a.link.submit = preempted
        self.assertTrue(a.write_media())
        self.assertTrue(b.write_media())
        self.assertEqual(written,[w.AUDIO])
        self.assertEqual(self.messages,[('sealed',dict(session=self.host.session,through=4))])
        self.assertFalse(a.queue or b.queue)
        self.assertFalse(any(data.startswith(b'A') for data,_ in b.link.out))
        self.gate.byte[0] = 1
        self.host.source_packet(w.MEDIA.pack(b'a',4)+w.SSC2.pack(b'A',4,source,4)+PCM[25:])
        self.assertFalse(a.queue or b.queue)
        self.gate.byte[0] = 2
        self.assertTrue(self.host.check_stop())
        self.gate.byte[0] = 0
        self.assertTrue(self.host.check_stop())

    def test_dead_grant_and_post_queue_change_are_rejected(self):
        m = self.joined()
        self.activate()
        m.write_control()
        self.host.source_packet(w.SSC2.pack(b'i',1,2,2)+IDR[25:])
        self.host.source_packet(w.MEDIA.pack(b'a',3)+PCM)
        self.assertTrue(m.write_media())
        # The gate can close while a packet is waiting for its wire credit.
        prior = m.link.pending
        m.link.pending = lambda: w.FLIGHT
        self.assertFalse(m.write_media())
        m.link.pending = prior
        self.gate.byte[0] = 0
        self.host.check_stop()
        self.assertFalse(m.write_media())
        self.assertEqual(self.host.through,4)
        self.host.command(w.control('revoke', session=self.host.session, through=3))
        self.assertEqual(self.host.through,4)
        self.host.command(w.control('audio_state',session='0'*32,revision=8,through=7,pts=12,enabled=True))
        self.assertEqual(self.host.proposal['revision'],4)
        with self.assertRaises(TypeError):
            self.host.gate[0] = 1

    def test_partial_assembly_requires_new_wire_generation(self):
        a = self.joined()
        self.host.source_packet(w.SSC2.pack(b'i',1,2,2)+IDR[25:]+bytes(100000))
        self.assertTrue(a.write_media())
        self.assertTrue(a.write_media())
        self.assertFalse(a.write_media())
        self.assertEqual(a.flight(),w.FLIGHT)
        self.assertLessEqual(a.total(),w.MAX_BACKLOG)
        b = self.joined()
        self.assertEqual((a.generation,b.generation), (2,1))
        self.assertFalse(a.queue)
        self.assertEqual(a.flight(),w.FLIGHT)
        self.assertEqual(a.controls[0][0],'resumed')
        a.accept_ack(dict(op='ack', **a.binding, lane=w.VIDEO, bytes=w.FLIGHT,
                          generation=1),w.NOW())
        self.assertEqual((a.flight(),a.delivered), (0,0))

    def test_playback_bounds_and_freshness(self):
        p = w.Playback()
        base = dict(seq=1,generation=3,received_pts_us=900000,decoded_pts_us=100000,
                    selected_pts_us=100000,pending=10,resyncs=0)
        self.assertTrue(p.update(base,5,3,0,900000))
        self.assertEqual(p.status(5.1,60),(True,True))
        self.assertFalse(p.update(base,5.25,3,0,900000))
        self.assertEqual(p.status(6.1,60),(False,False))
        for change in (dict(decoded_pts_us=950000),dict(pending=4097),dict(resyncs=True),
                       dict(received_pts_us=999999),dict(selected_pts_us=99999)):
            with self.assertRaises(ValueError):
                p.update(dict(base,seq=2,**change),5.25,3,0,900000)
        p.reset()
        self.assertFalse(p.update(dict(base,seq=2),5.5,4,0,900000))
        paused = dict(base, seq=2, generation=4, pending=0,
                      received_pts_us=-1, decoded_pts_us=-1, selected_pts_us=-1)
        self.assertTrue(p.update(paused,6,4,None,-1))
        self.assertEqual(p.status(6.1,60),(False,False))
        self.assertEqual(p.status(6.1,60,suspended=True),(True,False))

    def playback_peers(self, count=1, *, udp=True, fps=30):
        # Keep real approval, feedback, sampling and wire transitions. Substitute
        # only the clock and the endpoint, with an IDR already handed off.
        self.clock = self.enterContext(patch.object(w, 'NOW', return_value=10.))
        self.enterContext(patch.object(w.Member, 'open_video'))
        options = host_options(MEDIA, self.gate, fps=fps)
        self.host = w.Host(dict(ip='10.0.0.3', prefix=24, **options),
                           video=object() if udp else None)
        self.addCleanup(self.host.gate.close)
        self.host.invite = SimpleNamespace(room='0'*32)
        peers = [self.joined() for _ in range(count)]
        for peer in peers:
            self.idr_sent(peer, 0)
        return peers

    def idr_sent(self, peer, pts):
        if self.host.video:
            peer.video_path = SimpleNamespace(endpoint=True, close=lambda: None)
        peer.admission.minimum = peer.admission.start = peer.start = peer.video_pts = pts
        peer.admission.committed = True

    def report(self, peer, at, seq, received, decoded, selected, pending=0, generation=None):
        return peer.accept_playback(dict(op='playback', **peer.binding, seq=seq,
            generation=peer.generation if generation is None else generation,
            received_pts_us=received, decoded_pts_us=decoded, selected_pts_us=selected,
            pending=pending, resyncs=0), at)

    def sample(self, at):
        self.clock.return_value = at
        self.host.sample(at)

    def test_sparse_idr_feedback_on_either_side_of_sample(self):
        for udp in (True, False):
            for fps in (30, 60):
                for interval in (.250, .252):
                    with self.subTest(udp=udp, fps=fps, interval=interval):
                        peer, = self.playback_peers(udp=udp, fps=fps)
                        seat = peer.admission
                        self.host.sample_at = 10.800
                        self.assertTrue(self.report(peer, 10.799, 11, 0, 0, 0))
                        peer.video_pts = self.host.last_video = 1_000_000
                        self.assertTrue(self.report(peer, 11.049, 12, 1_000_000, 1_000_000, 0))
                        self.assertEqual(peer.playback.status(11.05, fps), (True, True))
                        self.sample(11.050)
                        at = 11.049 + interval
                        if at > 11.300:
                            self.sample(11.300)
                        accepted = self.report(peer, at, 13, 1_000_000, 1_000_000,
                                               1_000_000, generation=1)
                        if at <= 11.300:
                            self.sample(11.300)
                        self.clock.return_value = 11.333333
                        allowed = peer.permits(seat, b'V', 1_333_333, seat.source, 0, seat.marker)
                        self.assertEqual((accepted, allowed, peer.generation), (True, True, 1))
                        self.assertEqual(self.host.budget.lag[peer.ticket], ('', 0))

    def test_only_report_times_can_establish_wait_at_each_threshold(self):
        for decode, gap in ((True, 500_000), (False, 750_000)):
            with self.subTest(decode=decode):
                peer, = self.playback_peers()
                peer.video_pts = gap
                self.assertTrue(self.report(peer, 10., 1, gap, 0 if decode else gap, 0))
                self.assertEqual(peer.playback.status(10.25, 30), (True, False))
                self.sample(10.25)
                # The host samples after the threshold, but the report arrived
                # 1 ms before it. Only the next report proves a long enough wait.
                threshold = 10.+gap/1_000_000
                peer.video_pts = rx = gap+1
                for seq, offset in ((2, -.001), (3, .050)):
                    self.assertTrue(self.report(peer, threshold+offset, seq, rx,
                                                0 if decode else rx, 0))
                    self.sample(threshold+.01+(seq-2)*.25)
                    self.assertEqual(self.host.budget.lag[peer.ticket],
                                     ('', 0) if seq == 2 else ('decode', 1))

    def test_real_decode_and_selection_stalls_resync_then_park_only_that_peer(self):
        for decode, wait, gap in ((True, 2, 500_001), (False, 3, 750_001)):
            with self.subTest(decode=decode):
                a, b = self.playback_peers(2)
                other = b.admission
                budget = self.host.budget
                seq, now = 0, 10.
                for epoch in (1, 2):
                    origin = (epoch-1)*2_000_000
                    if epoch == 2:
                        self.assertFalse(a.permits(a.admission, b'V', origin, other.source, 0,
                                                   a.admission.marker))
                        self.assertTrue(a.write_control())
                        self.assertFalse(self.report(a, now+.1, seq, -1, -1, -1))
                        self.assertFalse(self.report(a, now+.1, seq+1, -1, -1, -1, generation=1))
                        seq, now = seq+1, now+.25
                        self.assertTrue(self.report(a, now, seq, -1, -1, -1))
                        self.sample(now)
                        self.assertEqual(budget.lag[a.ticket], ('decode', 2))
                        self.idr_sent(a, origin)
                    a.video_pts = origin+gap
                    # Epoch two has not selected anything. An old watermark
                    # would count immediately against -1 if it leaked across.
                    progress = 0 if epoch == 1 else -1
                    for i in range(wait+2):
                        seq, now = seq+1, now+.25
                        self.assertTrue(self.report(a, now, seq, a.video_pts,
                                                    progress if decode else a.video_pts, progress))
                        self.assertEqual(a.playback.status(now, budget.fps), (epoch == 1, True))
                        self.assertTrue(self.report(b, now, seq, 0, 0, 0))
                        self.sample(now)
                        votes = 2*(epoch-1)+max(0, i-wait+1)
                        self.assertEqual(budget.lag[a.ticket], ('decode', votes) if votes else ('', 0))
                        self.assertEqual((a.generation, a.suspended), (1+votes//2, votes == 4))
                        self.assertEqual((b.generation, b.suspended), (1, False))
                self.assertEqual(budget.paused, {a.ticket: 'decode'})
                self.assertTrue(b.permits(other, b'V', 4_000_000, other.source, 0, other.marker))
                self.assertFalse(budget.frozen)

    def test_slow_reports_need_two_distinct_confirmations(self):
        peer, = self.playback_peers()
        peer.video_pts = 1_000_000
        arrivals = (1, 3, 6, 8)
        for window in range(1, 9):
            if window in arrivals:
                i = arrivals.index(window)
                self.assertTrue(self.report(peer, 10.1+i*.6, i+1, 1_000_000, 1_000_000, 0))
            self.sample(10+window/4)
            votes = 0 if window < 6 else 1 if window < 8 else 2
            self.assertEqual(self.host.budget.lag[peer.ticket], ('decode', votes) if votes else ('', 0))
            self.assertEqual(peer.generation, 1+(window == 8))

    def test_advance_to_prior_watermark_and_gap_break_the_proof(self):
        peer, = self.playback_peers()
        peer.video_pts = 1_000_000
        self.assertTrue(self.report(peer, 10.25, 1, 1_000_000, 1_000_000, 0))
        self.sample(10.25)
        self.assertTrue(self.report(peer, 11., 2, 1_000_000, 1_000_000, 0))
        self.sample(11.)
        self.assertEqual(self.host.budget.lag[peer.ticket], ('decode', 1))
        peer.video_pts = 2_000_000
        self.assertTrue(self.report(peer, 11.25, 3, 2_000_000, 2_000_000, 1_000_000))
        self.sample(11.25)
        self.assertEqual(self.host.budget.lag[peer.ticket], ('decode', 1))
        self.assertTrue(self.report(peer, 11.40, 4, 2_000_000, 2_000_000, 1_000_000, pending=99))
        self.assertTrue(peer.pulse.accept(peer.pulse.ping(12.), 12.01))
        self.sample(12.5)  # Stale. A later report must establish its own history.
        self.assertEqual(self.host.budget.lag[peer.ticket], ('decode', 1))
        self.assertTrue(self.report(peer, 12.6, 5, 2_000_000, 2_000_000, 1_000_000))
        self.sample(12.75)
        self.assertEqual(self.host.budget.lag[peer.ticket], ('decode', 1))
        self.assertTrue(self.report(peer, 13., 6, 2_000_000, 2_000_000, 2_000_000))
        self.sample(13.)
        self.assertEqual(self.host.budget.lag[peer.ticket], ('', 0))
        self.assertEqual(peer.generation, 1)

    def test_pending_is_immediate_but_each_report_votes_only_once(self):
        peer, = self.playback_peers(fps=60)
        b = self.host.budget
        b.device_fps = 30
        b.apply(10., 'rebuild')
        self.host.reconcile()
        self.assertTrue(self.report(peer, 10.25, 1, 0, 0, 0, pending=16))
        self.sample(10.25)
        self.assertFalse(self.report(peer, 10.28, 2, 0, 0, 0, pending=100))
        self.assertFalse(self.report(peer, 10.50, 1, 0, 0, 0, pending=0))
        self.sample(10.50)
        self.assertEqual(b.lag[peer.ticket], ('decode', 1))
        b.device_fps = 60
        b.apply(10.5, 'device-trial')
        self.host.reconcile()
        self.assertEqual(peer.playback.status(10.75, b.fps), (True, False))
        self.sample(10.75)  # The same report cannot now clear the vote either.
        self.assertEqual(b.lag[peer.ticket], ('decode', 1))
        self.assertTrue(self.report(peer, 11., 2, 0, 0, 0, pending=31))
        self.sample(11.)
        self.assertEqual((peer.generation, b.lag[peer.ticket]), (2, ('decode', 2)))

    def test_unconfirmed_jump_blocks_eighth_promotion_window(self):
        peer, = self.playback_peers()
        b = self.host.budget
        b.limit = 900_000
        b.apply(10., 'pressure')
        self.host.reconcile()
        before = b.target
        for i in range(1, 17):
            now = 10+i/4
            peer.video_pts = rx = 0 if i < 8 else 1_000_000
            self.assertTrue(self.report(peer, now-.001, i, rx, rx, 0 if i == 8 else rx))
            self.host.bins = {0: 6000, 1: 6000, 2: 6000}
            self.sample(now)
            self.assertEqual(b.lag[peer.ticket], ('', 0))
            self.assertEqual(b.promote(now), i == 16)
        self.assertGreater(b.target, before)

    def test_link_pressure_is_per_window_even_without_new_feedback(self):
        a, b = self.playback_peers(2)
        self.assertTrue(self.report(a, 10.1, 1, 0, 0, 0))
        for i in range(1, 5):
            if not a.queue:
                a.queue.append(SimpleNamespace(queued=10+i/4-.1))
            self.sample(10+i/4)
            self.assertEqual(self.host.budget.lag[a.ticket], ('link', i))
        self.assertEqual(self.host.budget.paused, {a.ticket: 'link'})
        self.assertEqual((b.generation, b.suspended), (1, False))

    def pressure_window(self, peers, window, slow, pending, delivered=30_000):
        now = 10+window/4
        for peer in peers:
            if peer.start is None:
                self.assertIn(len(peer.controls), (1, 2))
                for _ in range(len(peer.controls)):
                    self.assertTrue(peer.write_control())
                self.idr_sent(peer, 2_000_000)
            peer.queue.clear()
            peer.size = 0
            if peer in slow:
                seat = peer.admission
                peer.queue.append(w.Outgoing(now-.110, bytes(4096), seat.source, peer.generation,
                                             w.VIDEO, 1, peer.video_pts+600_000, 0, seat, seat.marker))
                peer.size = 4096
            # 960 kb/s of each viewer's 1 Mb/s allocation, plus 30% on UDP.
            peer.delivered = peer.video_sent = delivered
            peer.video_wire = peer.video_sent_wire = delivered*13//10
        if pending is not None:
            a = peers[0]
            a.video_pts = max(a.start+533_333, a.video_pts+250_000)
            progress = max(a.playback.pts[2], a.video_pts-533_333) if pending else a.video_pts
            self.assertTrue(self.report(a, now-.001, window, a.video_pts, progress,
                                        progress, pending=pending))
        self.sample(now)

    def test_other_links_cannot_swallow_decode_actions(self):
        for udp in (True, False):
            for threshold in (2, 4):
                for length in (1, 2):
                    with self.subTest(udp=udp, threshold=threshold, length=length):
                        peers = self.playback_peers(3, udp=udp)
                        a, b, c = peers
                        budget = self.host.budget
                        for i in range(1, threshold+1):
                            slow = (b, c) if i > threshold-length else ()
                            self.pressure_window(peers, i, slow, 16)
                            self.assertEqual((a.generation, a.suspended), (1+i//2, i == 4))
                            self.assertEqual((b.generation, c.generation), (1, 1))
                        # 2.88 Mb/s net × .82 reserve factor / 3, rounded down.
                        self.assertEqual(budget.target, 787_000 if length == 2 else 1_000_000)
                        if length == 2:
                            self.assertAlmostEqual(budget.limit, 3_070_080 if udp else 2_361_600)
                        else:
                            self.assertIsNone(budget.limit)
                        self.assertEqual(budget.failures, length-1)
                        self.assertEqual(budget.paused, {a.ticket:'decode'} if threshold == 4 else {})
                        self.assertFalse(budget.frozen)

    def test_link_and_decoder_votes_are_independent_and_act_once(self):
        for udp in (True, False):
            for slow, pending, expected, cause in (
                    ((2,), (16, None, None, 16), (1,1,1,2), None),
                    ((2,), (16, 0, None, 16), (1,1,1,1), None),
                    ((1,2,3,4), (16, 16, 16, 16), (1,2,2,3), 'link'),
                    ((1,2,3,4), (None, None, 16, 16), (1,2,2,3), 'link'),
                    ((3,4), (16, 16, 16, 16), (1,2,2,3), 'decode')):
                with self.subTest(udp=udp, slow=slow, pending=pending):
                    a, b = self.playback_peers(2, udp=udp)
                    for i, value in enumerate(pending, 1):
                        self.pressure_window((a,b), i, (a,) if i in slow else (), value)
                        self.assertEqual((a.generation, b.generation), (expected[i-1], 1))
                        self.assertEqual(a.suspended, bool(cause and i == 4))
                    self.assertEqual(self.host.budget.paused, {a.ticket:cause} if cause else {})

    def test_global_freeze_replaces_local_action_and_recovery_starts_clean(self):
        from test_budget import train
        for threshold in (2, 4):
            with self.subTest(threshold=threshold):
                peers = self.playback_peers(3)
                a, b, c = peers
                budget = self.host.budget
                for i in range(1, threshold+1):
                    slow = (b, c) if i > threshold-2 else ()
                    self.pressure_window(peers, i, slow, 16, delivered=0)
                self.assertTrue(budget.frozen and all(m.suspended for m in peers))
                self.assertEqual((a.generation, b.generation, c.generation), (1+threshold//2, 2, 2))
                self.sample(11.5)
                for at in (12., 14.):
                    probe, replies = train(budget, at, 50_000_000)
                    self.assertEqual(budget.finish_probe(at+.05, probe, replies), at == 14.)
                self.clock.return_value = 14.05
                self.host.reconcile()
                self.assertFalse(budget.frozen or budget.paused)
                self.assertEqual(a.generation, 2+threshold//2)
                self.pressure_window(peers, 18, (), 16)
                self.assertEqual(budget.lag[a.ticket], ('decode', 1))
                self.assertEqual(a.generation, 2+threshold//2)

    def test_terminal_gate_is_irreversible_at_last_check(self):
        peer = self.joined()
        self.host.source_packet(w.SSC2.pack(b'i',1,2,2)+IDR[25:])
        initial = self.host.read_gate
        def read():
            self.gate.byte[0] = 2
            result = initial()
            self.gate.byte[0] = 0
            return result
        with patch.object(self.host, 'read_gate', side_effect=[0, 2]):
            self.assertFalse(peer.write_media())
        with patch.object(self.host, 'check_stop', return_value=False), \
                patch.object(self.host, 'read_gate', side_effect=read):
            self.assertFalse(peer.write_media())
        self.assertFalse(any(data.startswith(b'F') for data,_ in peer.link.out))
        self.assertTrue(self.host.check_stop())

    def test_invitation_and_receipt_safety(self):
        text = w.Invite('10.0.0.1', 56789, 45678, MEDIA, '1'*32, '2'*64, '3'*64).text()
        self.assertTrue(seal.checked_invite(text) == text)
        for change in (text+'x',text.replace('SSC2-','SSC3-'),text.replace('10.0.0.1','10.0.0.2',1)):
            with self.assertRaises(ValueError):
                seal.checked_invite(change)
        for obj in (dict(invite=text),dict(error=text),dict(native=dict(session='abc')),
                    dict(listener='1'*32),dict(video=float('nan')),dict(audio='x'*100)):
            with self.assertRaises(ValueError):
                seal.checked_receipt(obj)
        sample = dict(listener='A',native=dict(selected=75,input=[dict(s=0,windows=8,hz440=1000)]),
                      ssc2=dict(video_sha256='f'*64, states=[['approved',1,0,0,False]]))
        self.assertTrue(seal.checked_receipt(sample) == sample)

    def test_windows_decoder_timing_receipt(self):
        names = ('last_late_ms max_gap_ms slow_frames slow_idr_us slow_next_us '
                 'slow_selected_us slow_zero_ms stale_group stall_at_us stall_idr_us '
                 'stall_ms stall_next_us stall_selected_us stall_zero_ms').split()
        timing = {name: 0 for name in names}
        seal.checked_receipt(dict(A=dict(native=timing), B=dict(native=timing)))
        seal.checked_receipt(dict(native=dict(timing, stall_ms=640, slow_next_us=7000000)))
        for invalid in (-2, 2**53, 'unexpected', [], {}, True, 1.5):
            with self.assertRaises(ValueError):
                seal.checked_receipt(dict(native=dict(timing, last_late_ms=invalid)))

    def test_playback_diagnostic_receipt_is_numbers_only(self):
        key = 'feedback_ms_generation_rx_dec_sel_pending_resyncs_late'
        row = [251.5, 4, 400000, 300000, -1, 8, 0, 0]
        seal.checked_receipt({'native': {key: [row]}})
        for invalid in (row, [row[:-1]], [row+[1]], [[row]],
                        [row[:-1]+['unexpected']], [row[:-1]+[float('nan')]]):
            with self.assertRaises(ValueError):
                seal.checked_receipt({key: invalid})

    def test_per_second_hashes_remain_receipt_only(self):
        text = w.Invite('10.0.0.1', 56789, 45678, MEDIA, '1'*32, '2'*64, '3'*64).text()
        hashes = {'0':'f'*64, '11':'a'*64, '179':'0'*64}
        sample = dict(A=dict(ssc2=dict(video_seconds_sha256=hashes, audio_seconds_sha256={})),
                      B=dict(ssc2=dict(audio_seconds_sha256=hashes, video_seconds_sha256={})))
        self.assertTrue(json.loads(seal.receipt_line(json.dumps(sample), text)) == sample)
        for bad in ([], 'a'*64, {'0':[]}, {'id':'f'*64}, {'1.2':'f'*64}, {'000':'f'*64},
                    {'0':'A'*64}, {'0':'f'*63}, {'0':'f'*65}, {'0':'3'*64}, {'1':text}):
            with self.assertRaises(ValueError):
                seal.receipt_line(json.dumps(dict(ssc2=dict(audio_seconds_sha256=bad))), text)
        with self.assertRaises(ValueError):
            seal.receipt_line(json.dumps(dict(video_sha256='2'*64)), text)


if __name__ == '__main__':
    unittest.main(verbosity=2)
