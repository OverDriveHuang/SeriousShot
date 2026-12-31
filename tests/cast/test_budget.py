"""Deterministic checks against the production controller. No socket or clock I/O."""
from types import SimpleNamespace
from unittest.mock import patch
import unittest

from fixture import Gate, MEDIA, host_options, worker as w
from test_wire import Link


def admitted(count, fps=60, detail=False, reserve=.18):
    b = w.Budget(16000000 if detail else 8000000, 2500000, detail, fps, reserve)
    for k in range(count):
        b.request(0, k)
        seq = b.allow(0, k)
        if not b.confirm(0, k, seq) or not b.joined(0, k, seq):
            raise ValueError('fixture failed to admit')
    return b


def sample(b, now, delivered, slow=(), decode=(), backlog=100000, fresh=True):
    active = sorted(b.active-set(b.paused))
    each, remainder = divmod(delivered//32, len(active))
    peers = {k: w.Sample(each+(i<remainder), .1 if k in slow else .005, fresh, k in decode,
                         backlog if k in slow else 0, .004) for i,k in enumerate(active)}
    b.tick(now, .25, peers, 50000000)
    b.promote(now)


def freeze(n):
    b = admitted(n)
    b.sound(0, True)
    for t in (.25, .5):
        sample(b, t, 1200000, b.active)
    return b


def train(b, start, capacity, rtt=.004, missing=(), late=(), simultaneous=False):
    t = b.begin_probe(start, b.active)
    replies = {}
    for i,k in enumerate(t.keys):
        if k in missing:
            continue
        per_byte = 8 / capacity
        at = t.at + rtt
        if simultaneous:
            per_byte *= len(t.keys)
        else:
            at += i*t.size*per_byte
        replies[k] = w.Reply(t.token, at+w.MARK*per_byte, at+t.size*per_byte,
                             rtt, k, b.stream[k], True, k not in late)
    return t, replies


class Budget(unittest.TestCase):
    def test_example_and_preference(self):
        for fps in (30, 60):
            b = admitted(8, fps, reserve=.20)
            for t in (.25, .5):
                sample(b, t, 50000000, b.active)
            self.assertEqual(b.limit, 40000000)
            for key in (7, 6, 5):
                b.leave(.6, key)
            for i in range(1,25):
                sample(b, .6+i/4, b.target*5)
            self.assertEqual((b.target, b.fps), (8000000, fps))
            self.assertEqual(b.request(7,101), 6666000)
            seq = b.allow(7.1,101)
            self.assertIsNone(b.allow(7.1,101))
            self.assertTrue(b.confirm(7.2,101,seq))
            self.assertFalse(b.confirm(7.2,101,seq))
            self.assertEqual((len(b.active), b.target), (5, 8000000))
            self.assertTrue(b.joined(7.3,101,seq))
            self.assertEqual((b.target,b.fps), (6666000,fps))
            for mask in (1,3,2):
                b.sound(8, mask)
                self.assertEqual((b.target,b.audio), (5130000,1536000))
            for detail in (False, True):
                b = admitted(3, fps, detail, reserve=.2)
                self.assertEqual(b.fps, fps)
                for t in (.25, .5):
                    sample(b, t, 24000000, b.active)
                self.assertEqual((b.target,b.fps), (6400000, fps//2 if detail else fps))

    def test_admission_is_transactional(self):
        b = admitted(3, reserve=.20)
        sample(b, .25, 12500000, b.active)
        b.request(.25,10)
        b.request(.25,11)
        old = b.allow(.25,10)
        self.assertEqual(b.allow(.25,11), 'deferred')
        self.assertEqual(b.target, 8000000)
        sample(b, .50, 12500000, b.active)
        self.assertEqual((b.slots(), b.target), (4,3333000))
        b.leave(.51,10)
        self.assertFalse(b.confirm(.52,10,old))
        self.assertIn(11, b.pending)
        seq = b.allow(.55,11)
        self.assertTrue(b.confirm(.56,11,seq))
        self.assertTrue(b.joined(.57,11,seq))
        self.assertEqual(b.target,2500000)
        b.request(1,12)
        self.assertEqual(b.allow(2,12), 'deferred')
        b.leave(3,11)
        late = b.allow(45,12)
        self.assertFalse(b.confirm(46,12,late))
        self.assertNotIn(12,b.pending)
        b.request(47,13)
        self.assertTrue(b.allow(48,13))
        b.tick(92,.25,{},0)
        self.assertEqual(b.slots(),3)
        b = admitted(3,reserve=.20)
        for t in (.25,.5):
            sample(b,t,16000000,b.active)
        b.request(1,20)
        old = b.allow(1,20)
        b.sound(2,1)
        self.assertEqual(b.confirm(3,20,old), 'deferred')
        self.assertEqual((b.pending[20],b.slots()), (46,3))
        b.sound(4,0)
        seq = b.allow(5,20)
        self.assertNotEqual(seq,old)
        self.assertFalse(b.confirm(5,20,old))
        self.assertTrue(b.confirm(5,20,seq))
        b.leave(6,20)
        self.assertFalse(b.joined(7,20,seq))
        for k in b.active.copy():
            b.leave(8,k)
        self.assertEqual(b.room(0), b.ref)

    def test_network_and_decoder_pressure(self):
        for decode in (True, False):
            b = admitted(3)
            for i in range(1,5):
                sample(b,i/4,16000000,decode=(0,) if decode else (), slow=() if decode else (0,))
                if i == 2:
                    self.assertEqual(b.stream, {0:2,1:1,2:1})
            self.assertEqual(b.paused,{0:'decode' if decode else 'link'})
            self.assertEqual((b.fps,b.target), (60,8000000))
            b.leave(1.2,1)
            b.leave(1.2,2)
            self.assertTrue(b.frozen)
            for t in (2,4):
                tr,rs = train(b,t,5000000,.040)
                self.assertEqual(b.finish_probe(t+.2,tr,rs), t==4)
            self.assertEqual((b.target,b.fps), (2500000,15))
        b = admitted(3)
        sample(b,.25,13200000,slow=(0,1))
        sample(b,.5,13200000,slow=(1,2))
        self.assertFalse(b.paused)
        self.assertEqual((b.target,b.fps), (3608000,15))
        for i in range(1,17):
            sample(b,.5+i/4,10824000,fresh=False)
        self.assertEqual(b.target,3608000)
        for i in range(1,9):
            sample(b,4.5+i/4,10824000)
        self.assertEqual(b.target,4329000)
        # A transient IDR may take longer than 80ms but drain steadily.
        b = admitted(3)
        for i in range(1,5):
            sample(b,i/4,24000000,b.active,backlog=1000000//i)
        self.assertEqual(b.target,8000000)

    def test_resync_and_admission_recovery_use_full_windows(self):
        b = admitted(2)
        for t in (.25,.5):
            sample(b,t,12000000,decode=(0,))
        self.assertEqual(b.stream, {0:2,1:1})
        sample(b,.75,12000000,fresh=False)
        self.assertFalse(b.paused)
        for t in (1,1.25):
            sample(b,t,12000000,decode=(0,))
        self.assertEqual(b.paused,{0:'decode'})
        self.assertEqual(b.stream,{0:3,1:1})
        b.leave(1.4,1)
        self.assertTrue(b.frozen)
        self.assertEqual(b.stream,{0:3})
        b = admitted(1)
        b.limit = b.ref
        for i in range(1,17):
            sample(b,i/4,b.ref)
            trial = 0 if i < 8 else 1 if i < 16 else 2
            self.assertAlmostEqual(b.limit,b.ref*1.2**trial)
            self.assertEqual(b.target,b.ref)

    def test_low_demand_keeps_ceiling(self):
        for detail in (False,True):
            for fps in (30,60):
                for event in ('join','sound'):
                    for demand in (0,120000,1500000,8000000):
                        b = admitted(1, fps, detail)
                        b.limit = b.ref
                        self.assertEqual(b.encoder(1,b.rev,demand,0), 'ok')
                        if event == 'sound':
                            b.sound(1.1,1)
                        else:
                            b.request(1,1)
                            seq = b.allow(1.05,1)
                            self.assertTrue(b.confirm(1.07,1,seq))
                            self.assertTrue(b.joined(1.1,1,seq))
                        self.assertEqual(b.target,b.ref//2 if event=='join' else b.ref-1536000)
                        if demand <= b.target:
                            self.assertEqual(b.fps, fps)

    def test_aggregate_is_not_the_sum_of_individual_rates(self):
        for path, expected in ((10500000,0), (18000000,3)):
            b = freeze(3)
            self.assertTrue(b.frozen)
            for t in (2,4):
                tr,rs = train(b,t,path)
                self.assertLessEqual(w.aggregate(tr,rs.values()), path+1)
                self.assertEqual(b.finish_probe(t+.2,tr,rs), bool(t==4 and expected))
            self.assertEqual(0 if b.frozen else len(b.active-set(b.paused)), expected)
        for missing, expected in ((0,64),(1,63),(23,41),(24,0)):
            b = freeze(64)
            for t in (2,4):
                tr,rs = train(b,t,500000000,.040,missing=range(missing),simultaneous=True)
                self.assertEqual(tr.size, 384)
                b.finish_probe(t+.2,tr,rs)
            self.assertEqual(0 if b.frozen else len(b.active-set(b.paused)), expected)

    def test_recovery_requires_fresh_stable_evidence(self):
        for speed, expected in ((4000000,False),(6000000,True)):
            for rtt in (.004,.008,.020,.040):
                b = freeze(1)
                for t in (2,4):
                    tr,rs = train(b,t,speed,rtt)
                    self.assertFalse(b.finish_probe(t+.2,tr,rs) and (t==2 or not expected))
                self.assertEqual(b.frozen, not expected)
        for change in ('withdraw', 'mute', 'late', 'stale', 'other', 'old', 'stop'):
            b = freeze(1)
            for t in (2,4):
                tr,rs = train(b,t,6000000)
                if t == 4:
                    if change == 'withdraw':
                        b.leave(t, 0)
                    elif change == 'mute':
                        b.sound(t, False)
                    elif change == 'stop':
                        b.stop()
                    else:
                        r = rs[0].__dict__.copy()
                        r.update(dict(late=dict(playable=False),stale=dict(fresh=False),
                                      other=dict(token=8),old=dict(generation=1))[change])
                        rs[0] = w.Reply(**r)
                self.assertFalse(b.finish_probe(t+.2,tr,rs))

    def test_partial_recovery_charges_existing_traffic_once(self):
        for occupancy, want in ((0,1), (40000000,0)):
            b = admitted(4)
            for i in range(1,5):
                sample(b, i/4, 32000000, decode=(0,1))
            for t in (2,4):
                tr,rs = train(b,t,29526000,simultaneous=True)
                # Complete healthy second. An isolated spike must not add a
                # second copy of the measured aggregate to the probe budget.
                for i in range(500):
                    count = occupancy//4000 if occupancy else (10000 if i%10<4 else 0)
                    b.receipts.add(t+.1+(i-499)/500, count, True)
                b.finish_probe(t+.1,tr,rs)
            self.assertEqual(len(b.paused),2-want)
            self.assertEqual((b.target,b.fps), (8000000,60))

    def test_source_feedback_and_device_trial_are_versioned(self):
        gate = Gate()
        self.addCleanup(gate.close)
        host = w.Host(dict(ip='10.0.0.3', prefix=24, **host_options(MEDIA, gate)))
        self.addCleanup(host.gate.close)
        b = host.budget
        b.request(0, 'A')
        seq = b.allow(0,'A')
        self.assertTrue(b.confirm(0,'A',seq))
        self.assertTrue(b.joined(0,'A',seq))
        def status(status='applied', **extra):
            p = host.plan
            info = {k:p[k] for k in ('revision','generation','target_bps','peak_bps','fps')}
            info.update(extra)
            host.video_feedback(dict(info, op='video_applied', status=status,
                                     first_pts_us=1, session=host.session))
        def report(micros, size, drops=0):
            host.video_feedback(dict(op='video_stats', session=host.session, revision=b.rev,
                generation=host.plan['generation'], elapsed_us=micros, bytes=size, frames=micros//100000,
                dropped=drops, drop_streak=drops, idr_pts_us=1))
        with patch.object(w,'emit') as events, patch.object(w,'NOW',return_value=1) as clock:
            status()
            report(250000,200000)
            self.assertEqual(host.plan['revision'],1)
            report(1000000,200000)
            self.assertEqual(host.plan['revision'],1)
            report(2000000,400000)
            self.assertTrue(host.plan['rebuild'])
            self.assertEqual((b.rev, host.plan['generation'],b.fps), (2,2,30))
            status('encoder_failed', revision=1, generation=1)
            self.assertEqual(b.rev,2)
            report(250000,0,2)
            self.assertEqual((b.rev,b.fps), (3,15))
            status('configuration_failed')
            self.assertTrue(b.fault and b.frozen)
            self.assertEqual((b.rev,b.fps), (4,0))
            self.assertIsNone(b.begin_probe(90,['A']))
            clock.return_value = 16
            host.probes(16)
            self.assertFalse(host.plan['probe'])
            clock.return_value = 17
            host.probes(17)
            self.assertTrue(host.plan['probe'] and host.plan['request_idr'])
            old = b.rev
            status('configuration_failed')
            self.assertTrue(b.fault and not host.plan['probe'])
            status(revision=old)
            self.assertTrue(b.fault)
            clock.return_value = 49
            host.probes(49)
            self.assertTrue(host.plan['probe'])
            status()
            report(1000000,60000)
            self.assertTrue(b.frozen and not b.fault)
            self.assertFalse(host.plan['probe'])
            self.assertEqual((b.target, b.fps), (0,0))
            for start in (50,52):
                tr,rs = train(b,start,10000000)
                self.assertEqual(b.finish_probe(start+.1,tr,rs), start==52)
            host.reconcile(refresh=True)
            self.assertFalse(host.plan['suspended'])
            self.assertEqual((b.target,b.fps), (500000,15))
            self.assertTrue(host.plan['request_idr'])
            self.assertTrue(all(e.args == ('video_plan',) for e in events.call_args_list))


class EncoderRate(unittest.TestCase):
    def setUp(self):
        self.clock = self.enterContext(patch.object(w, 'NOW', return_value=10.))
        self.events = self.enterContext(patch.object(w, 'emit'))
        self.enterContext(patch.object(w.Member, 'open_video'))

    def start(self, video_udp=True):
        self.clock.return_value = 10.
        gate = Gate()
        self.addCleanup(gate.close)
        media = dict(MEDIA, width=3840, height=2160)
        host = w.Host(dict(ip='10.0.0.3', prefix=24, **host_options(media, gate, fps=30)),
                      video=object() if video_udp else None)
        self.addCleanup(host.gate.close)
        host.invite = SimpleNamespace(room='0'*32)
        member = self.join(host)
        member.admission.minimum = member.admission.start = 0
        member.admission.committed = True
        if video_udp:
            member.video_path = SimpleNamespace(endpoint=('10.0.0.4', 60100), close=lambda: None)
            member.video_receipts[1] = w.VideoReceipt(w.NOW(), host.plan['generation'],
                                                     1200, 1600, True)
        self.applied(host)
        self.events.reset_mock()
        return host, member

    def join(self, host):
        b = host.budget
        member = w.Member(host, Link())
        host.members[member.ticket] = member
        b.request(w.NOW(), member.ticket)
        seq = b.allow(w.NOW(), member.ticket)
        self.assertTrue(b.confirm(w.NOW(), member.ticket, seq))
        self.assertTrue(b.joined(w.NOW(), member.ticket, seq))
        member.active, member.generation = True, b.stream[member.ticket]
        host.reconcile(joining=member)
        return member

    def applied(self, host, status='applied'):
        plan = {k: host.plan[k] for k in ('revision','generation','target_bps','peak_bps','fps')}
        host.video_feedback(dict(op='video_applied', status=status, first_pts_us=0,
                                 session=host.session, **plan))

    def stats(self, host, elapsed, size, frames, *, dropped=0, streak=0, idr=0, **changes):
        item = dict(op='video_stats', session=host.session, revision=host.plan['revision'],
                    generation=host.plan['generation'], elapsed_us=elapsed, bytes=size,
                    frames=frames, dropped=dropped, drop_streak=streak, idr_pts_us=idr)
        item.update(changes)
        host.last_video = max(host.last_video, idr)
        self.clock.return_value = 10. + elapsed/1_000_000
        host.video_feedback(item)

    def window(self, host, size, micros=1_000_000, frames=30):
        elapsed, total, n, dropped = host.encoding.last
        self.stats(host, elapsed+micros, total+size, n+frames, dropped=dropped)

    def assert_rebuild(self, host, source):
        self.assertTrue(host.plan['rebuild'])
        self.assertEqual((host.plan['generation'], host.plan['fps']), (source+1, 15))
        self.assertEqual([event.args[0] for event in self.events.call_args_list].count('video_plan'), 1)

    def test_same_31_and_30_au_windows_with_2ms_phase_shift(self):
        # Cumulative counters from the synthetic 4K30 SDR capture. The first
        # complete window carries two IDRs, the second carries one.
        reports = [(255_000, 411_639, 8, 0), (510_000, 598_374, 15, 0),
                   (765_000, 820_612, 23, 0), (1_025_000, 1_257_104, 31, 1_000_000),
                   (1_276_000, 1_417_868, 38, 1_000_000), (1_527_000, 1_621_451, 46, 1_000_000),
                   (1_778_000, 1_812_218, 53, 1_000_000)]
        for video_udp in (True, False):
            for end in (2_029_000, 2_031_000):
                with self.subTest(video_udp=video_udp, end=end):
                    host, member = self.start(video_udp)
                    plan = host.plan.copy()
                    wire_generation = member.generation
                    seat, route = member.admission, member.video_path
                    receipts = member.video_receipts.copy()
                    for elapsed, size, frames, idr in reports:
                        self.stats(host, elapsed, size, frames, idr=idr)
                    self.assertEqual(host.budget.over, 1)
                    self.stats(host, end, 2_262_685, 61, idr=2_000_000)
                    if not video_udp and end == 2_029_000:
                        self.assert_rebuild(host, plan['generation'])
                    else:
                        self.assertEqual(host.plan, plan)
                        self.assertEqual(host.budget.over, 0)
                        self.assertEqual(host.budget.active, {member.ticket})
                        self.assertEqual(member.generation, wire_generation)
                        self.assertIs(member.admission, seat)
                        self.assertIs(member.video_path, route)
                        self.assertEqual(member.video_receipts, receipts)
                        self.events.assert_not_called()

    def test_strict_margin_and_no_demand_from_tolerated_overshoot(self):
        host, _ = self.start()
        b = host.budget
        self.window(host, 900_000)
        self.assertEqual(b.demand[1], 7_200_000)
        self.assertEqual(b.device_sample[2], 7_200_000)
        outcomes = []
        encoder = b.encoder

        def observe(*args, **kwargs):
            result = encoder(*args, **kwargs)
            outcomes.append(result)
            return result

        with patch.object(b, 'encoder', side_effect=observe):
            for size, over in ((1_000_001, 0), (1_099_999, 0), (1_100_001, 1),
                               (1_100_000, 0), (1_100_001, 1), (1_000_001, 0)):
                self.window(host, size)
                self.assertEqual(b.over, over)
                self.assertIsNone(b.demand)
                self.assertIsNone(b.device_sample)
        self.assertEqual(outcomes, ['watch']*6)
        self.events.assert_not_called()
        source = host.plan['generation']
        # Each window exceeds 110% by less than 0.5 bps.
        self.window(host, 1_980_010, micros=1_800_009)
        self.assertEqual(b.over, 1)
        self.window(host, 1_980_010, micros=1_800_009)
        self.assert_rebuild(host, source)

    def test_streak_breaks_on_empty_complete_window_or_new_plan(self):
        host, member = self.start()
        b = host.budget
        self.window(host, 1_200_000)
        self.stats(host, 1_200_000, 1_200_000, 30)
        self.assertEqual(b.over, 1)
        self.stats(host, 2_000_000, 2_400_000, 60, revision=b.rev-1)
        self.assertEqual(b.over, 1)
        self.window(host, 0, micros=800_000, frames=0)
        self.assertEqual(b.over, 0)
        self.window(host, 1_200_000)
        self.assertEqual(b.over, 1)
        self.events.assert_not_called()
        old_plan = host.plan.copy()
        self.join(host)
        self.assertEqual(host.plan['generation'], old_plan['generation'])
        self.assertEqual(b.over, 0)
        self.assertTrue(member.playing(w.NOW()))
        self.events.reset_mock()
        self.applied(host)
        self.stats(host, 1_000_000, 1_200_000, 30, revision=old_plan['revision'])
        self.assertEqual(b.over, 0)
        self.window(host, 1_200_000)
        self.assertEqual(b.over, 1)
        self.assertEqual(host.plan['fps'], 30)
        self.events.assert_not_called()

    def test_encoder_failures_still_rebuild_without_two_rate_windows(self):
        for failure in ('configuration_failed', 'encoder_failed', 'drop_streak'):
            with self.subTest(failure=failure):
                host, _ = self.start()
                generation = host.plan['generation']
                if failure == 'drop_streak':
                    self.stats(host, 250_000, 80_000, 5, dropped=2, streak=2)
                else:
                    self.applied(host, failure)
                self.assert_rebuild(host, generation)


if __name__ == '__main__':
    unittest.main(verbosity=2)
