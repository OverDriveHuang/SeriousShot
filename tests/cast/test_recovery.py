"""Controlled host clocks and transport inputs for partial SSC2 recovery."""
from types import SimpleNamespace
from unittest.mock import Mock, patch
import unittest

from fixture import worker as w
from test_budget import admitted, sample, train


def partial(n=2, target=1_000_000, device=30, sound=False, *, video_udp=False):
    b = w.Budget(4_000_000, 1_000_000, False, 30, video_udp=video_udp)
    for k in range(n):
        b.request(0, k)
        seq = b.allow(0, k)
        w.require(b.confirm(0, k, seq) and b.joined(0, k, seq))
    b.paused = {k:'link' for k in range(1, n)}
    b.sync(b.paused)
    b.sound(0, sound)
    b.device_fps = device
    b.limit = n*(target+b.audio)
    b.apply(0, 'pressure')
    return b


def tick(b, at, fresh=True, slow=False, burst=50_000_000):
    sample = w.Sample(0 if slow else 31250, .2 if slow else .005, fresh, False,
                      500000 if slow else 0, .004)
    b.tick(at, .25, {0:sample}, burst)


def window(b, at, count=250):
    for i in range(500):
        b.receipts.add(at+(i-499)/500, count, True)


def host_round(b, tr, replies, now):
    """The real host evaluates freshness, settlement time and charge retirement."""
    members = {}
    for k in tr.keys:
        m = SimpleNamespace(active=True, suspended=True, generation=b.stream[k],
                            playback=w.Playback(), pulse=w.Pulse(), probe=w.Probe(tr, b.stream[k]))
        members[k] = m
        m.playback.at = min(now, tr.at+.95)-.01
        m.pulse.samples.append((tr.at-.01, .004))
        p = m.probe
        p.part, p.sent = len(p.sizes), tr.size
        if k in replies:
            ack = replies[k]
            item = dict(op='probe_ack', room='', id='', seq=tr.token, generation=m.generation,
                        count=p.part, part=0)
            p.accept(item, ack.first)
            p.accept(dict(item, part=p.part-1), ack.last)
    return SimpleNamespace(budget=b, members=members, receipt=lambda t:b.receipts.add(t, 0, True),
                           reconcile=Mock())


class Recovery(unittest.TestCase):
    def pressure_host(self, video_udp, frozen=True):
        b = partial(n=2 if frozen else 3, target=2_000_000, video_udp=video_udp)
        if frozen:
            for t in (.25, .5):
                sample(b, t, 120000, b.active)
        self.assertEqual(b.frozen, frozen)
        b.probe_time = 28.
        members = {}
        for k in sorted(b.active):
            m = SimpleNamespace(active=True, suspended=frozen or k in b.paused,
                                generation=b.stream[k], playback=w.Playback(), pulse=w.Pulse(),
                                controls=[], flight=lambda: 0, link=SimpleNamespace(pending=Mock(return_value=0)))
            m.playback.at = 29.9
            m.pulse.samples.append((29.9, .002))
            members[k] = m
        return SimpleNamespace(budget=b, members=members, receipt=Mock(), reconcile=Mock(), changed=Mock())

    def test_heartbeat_clearance_does_not_starve_a_frozen_viewer(self):
        # A two-digit heartbeat and echo occupy 109+113 bytes in QUIC until
        # acknowledged. Only viewer 0 can play; viewer 1 still reports a backlog.
        for udp in (False, True):
            with self.subTest(video_udp=udp):
                host = self.pressure_host(udp)
                b, a, other = host.budget, host.members[0], host.members[1]
                other.playback.pending = 60
                for turn in (1, 2):
                    due = b.probe_time + 2
                    a.playback.at = other.playback.at = due-.05
                    w.Host.probes(host, due-.001)
                    self.assertIsNone(b.train)
                    a.link.pending.return_value = 222
                    w.Host.probes(host, due)
                    self.assertIsNone(b.train)
                    self.assertEqual(b.probe_time, due-2)
                    a.link.pending.return_value = 0
                    w.Host.probes(host, due+.03125)
                    tr = b.train
                    self.assertEqual(tr.keys, (0, 1))
                    self.assertEqual(tr.at, due+.03125)
                    self.assertLessEqual(tr.size*len(tr.keys), w.PROBE_TOTAL)
                    self.assertEqual(tr.token, turn)
                    for member in host.members.values():
                        p = member.probe
                        p.sent = p.acked = tr.size
                        p.first, p.last = tr.at+.003, tr.at+.005
                    w.Host.probes(host, tr.at+.01)
                    self.assertEqual(b.frozen, turn == 1)
                self.assertEqual(set(b.paused), {1})
                host.reconcile.assert_called_once()

    def test_heartbeat_clearance_is_bounded_and_only_for_eligible_viewers(self):
        for udp in (False, True):
            for case in ('pending', 'controls', 'flight', 'stale_rtt', 'slow_rtt', 'stale_feedback',
                         'decode', 'epoch', 'inactive', 'unapproved', 'playing', 'partial'):
                with self.subTest(video_udp=udp, case=case):
                    host = self.pressure_host(udp, frozen=case != 'partial')
                    b = host.budget
                    a = host.members[1 if case == 'partial' else 0]
                    a.link.pending.return_value = 222
                    if case == 'controls':
                        a.link.pending.return_value = 0
                        a.controls.append(b'heartbeat')
                    elif case == 'flight':
                        a.flight = lambda: 1
                    elif case == 'stale_rtt':
                        a.pulse.samples.clear()
                    elif case == 'slow_rtt':
                        a.pulse.samples.clear()
                        a.pulse.samples.append((29.9, w.MAX_AGE+.01))
                    elif case == 'stale_feedback':
                        a.playback.at = 28.
                    elif case == 'decode':
                        a.playback.pending = 60
                    elif case == 'epoch':
                        a.generation -= 1
                    elif case == 'inactive':
                        a.active = False
                    elif case == 'unapproved':
                        b.active.remove(0)
                    elif case == 'playing':
                        a.suspended = False
                    w.Host.probes(host, 30.)
                    if case in ('pending', 'controls'):
                        self.assertIsNone(b.train)
                        w.Host.probes(host, 30.099)
                        self.assertIsNone(b.train)
                        w.Host.probes(host, 30.1)
                        self.assertEqual(b.train.at, 30.1)
                    else:
                        self.assertEqual(b.train.at, 30.)
                    self.assertEqual(b.train.keys, (2,) if case == 'partial' else (1,))

    def test_short_round_trip_starts_udp_recovery_but_zero_does_not(self):
        if w.sys.platform == 'win32':
            self.assertIs(w.NOW, w.time.perf_counter)
        for rtt in (0., .001, .005):
            with self.subTest(rtt=rtt), patch.object(w, 'NOW', return_value=0.):
                b = partial(target=2_000_000, video_udp=True)
                self.assertFalse(b.frozen)
                pulse = w.Pulse()
                now = w.HEARTBEAT + rtt
                self.assertTrue(pulse.accept(pulse.ping(w.HEARTBEAT), now))
                member = SimpleNamespace(active=True, suspended=True, controls=[], pulse=pulse,
                                         flight=lambda: 0, link=SimpleNamespace(pending=lambda: False))
                host = SimpleNamespace(budget=b, members={1: member}, changed=Mock())
                w.Host.probes(host, now)
                self.assertEqual(b.train is not None, rtt > 0)
                if b.train:
                    self.assertEqual(b.train.keys, (1,))
                    self.assertIs(member.probe.train, b.train)

    def test_due_train_beats_network_and_device_at_same_tick(self):
        b = partial(target=2_000_000, device=15)
        for i in range(1,8):
            tick(b, i/4)
        tr, rs = train(b, 1.99, 50_000_000)
        window(b, 2)
        wire = host_round(b, tr, rs, 2)
        host = SimpleNamespace(budget=b, members={}, opus=None, receipt=wire.receipt, sample_at=1.75,
                               sample=lambda t:tick(b,t), probes=lambda t:w.Host.probes(wire,t),
                               reconcile=Mock())
        def state():
            return b.target, b.fps, b.limit, b.retry_after, b.device_fps, b.device_until
        prior = state()
        self.assertEqual(b.encoder(2, b.rev, 300000, 0), 'ok')
        with patch.object(w, 'NOW', return_value=2):
            w.Host.maintain(host, 2)
        self.assertEqual(state(), prior)
        self.assertEqual(len(b.past), 8)
        self.assertTrue(b.recovery.protected and b.recovery.blocked)
        self.assertIs(b.recovery.first, tr)
        self.assertEqual(set(b.probes), {1})
        host.reconcile.assert_not_called()
        # A fresh second reaches the same clock edge as an optional step.
        for i in range(9,16):
            tick(b, i/4)
            self.assertFalse(b.promote(i/4))
        tr, rs = train(b, 3.99, 50_000_000)
        window(b, 4)
        tick(b, 4)
        self.assertTrue(b.finish_probe(4, tr, rs))
        self.assertFalse(b.promote(4))  # no reuse of the 1-person observation
        self.assertEqual(state(), prior)
        self.assertEqual((b.stream, b.paused), ({0:1,1:3}, {}))

    def test_only_on_time_complete_replies_count(self):
        for delay in (.9, .95, .98, .994, .998, 1., 1.49):
            with self.subTest(delay=delay):
                b = partial(3)
                for at in (2, 4):
                    tr, rs = train(b, at, 50_000_000, missing=(2,))
                    now = at + delay
                    window(b, now)
                    host = host_round(b, tr, rs, now)
                    w.Host.probes(host, now)
                    if delay < .95:
                        self.assertIs(b.train, tr)  # still waiting for missing peer
                        w.Host.probes(host, at+.95)
                        self.assertFalse(b.probes)  # unsampled 50 ms is not healthy
                        continue
                    self.assertIsNone(b.train)
                    if at == 2:
                        self.assertEqual(set(b.probes), {1} if delay < 1 else set())
                        self.assertEqual(host.members[2].probe.acked, 0)
                        self.assertEqual(host.members[2].probe.sent, tr.size)
                self.assertEqual(set(b.paused), {2} if .95 <= delay < 1 else {1,2})

    def test_late_or_unusable_evidence_cannot_buy_a_window(self):
        for issue in ('tail', 'heartbeat', 'playback', 'pending', 'partial', 'epoch', 'empty'):
            with self.subTest(issue=issue):
                b = partial(3)
                tr, rs = train(b, 2, 50_000_000, missing=(2,))
                host = host_round(b, tr, rs, 2.98)
                m = host.members[1]
                m.playback.at = 2.94
                if issue == 'tail':
                    m.probe.last = 2.951
                if issue == 'heartbeat':
                    m.pulse.samples.clear()
                    m.pulse.samples.extend(((-7.02,.004),(2.951,.001)))
                if issue == 'playback':
                    m.playback.at = 2.951
                if issue == 'pending':
                    m.playback.pending = 100
                if issue == 'partial':
                    m.probe.acked = w.MARK
                if issue == 'epoch':
                    m.generation += 1
                if issue == 'empty':
                    m.probe.last = 0
                window(b, 2.98)
                w.Host.probes(host, 2.98)
                self.assertFalse(b.probes or b.recovery or b.train)
                if issue != 'pending':
                    self.assertEqual(b.proof[2], 0)
                self.assertEqual(set(b.paused), {1,2})
                m.probe.last = 2.99
                self.assertFalse(b.finish_probe(2.99, tr, rs))  # no late replay

    def test_fairness_uses_current_observations_only(self):
        for issue in ('healthy', 'stale', 'drop', 'expired', 'oldrev', 'absent'):
            with self.subTest(issue=issue):
                b = partial(target=2_000_000, device=15)
                for i in range(1,9):
                    tick(b, i/4)
                tr, rs = train(b, 2, 50_000_000)
                window(b, 2.01)
                b.finish_probe(2.01, tr, rs)
                b.encoder(2.01, b.rev, 300000, 0)
                self.assertFalse(b.promote(2.01))
                self.assertTrue(b.recovery.blocked)
                tr, rs = train(b, 4, 50_000_000)
                window(b, 4.95)
                if issue != 'absent':
                    tick(b, 4.95, fresh=issue != 'stale')
                if issue != 'expired':
                    b.encoder(4.95, b.rev, 300000, int(issue == 'drop'))
                if issue == 'oldrev':
                    b.rev += 1
                self.assertFalse(b.finish_probe(4.95, tr, {}))
                self.assertTrue(b.raise_due and not b.recovery)
                self.assertEqual(b.promote(4.95), issue not in ('absent', 'stale'))
                if issue in ('absent', 'stale'):
                    self.assertEqual((b.target,b.fps,b.retry_after,b.device_until),
                                     (2_000_000,15,0,0))
                else:
                    self.assertEqual((b.target, b.limit, b.retry_after), (2_400_000,4_800_000,6.95))
                    self.assertEqual((b.device_fps,b.device_until),
                                     (30,8.95) if issue == 'healthy' else (15,0))
                    self.assertFalse(b.raise_due)
                self.assertEqual(set(b.paused), {1})

    def test_one_budget_for_rotating_candidates(self):
        b = partial(5)
        seen = []
        for at in range(2,18,2):
            for n in range(1,9):
                tick(b, at-2+n/4)
            tr, rs = train(b, at, 50_000_000)
            self.assertLessEqual(tr.size*len(tr.keys), 24576)
            self.assertIsNone(b.begin_probe(at+1.999, b.active))
            window(b, at+.01)
            if at % 4:
                seen.append(tr.keys)
                self.assertFalse(b.finish_probe(at+.01, tr, rs))
                self.assertTrue(b.recovery.protected)
                self.assertFalse(b.promote(at+.01))
                self.assertTrue(b.recovery.blocked)
            else:
                self.assertEqual(tr.keys, seen[-1])
                self.assertFalse(b.finish_probe(at+.01, tr, {}))
                self.assertTrue(b.raise_due)
                self.assertFalse(b.probes or b.recovery)
                previous = b.target
                self.assertTrue(b.promote(at+.01))
                self.assertGreater(b.target, previous)
        self.assertEqual(seen, [(1,2),(3,4)] * 2)
        self.assertEqual(set(b.paused), {1,2,3,4})

    def test_priority_control_can_drain_before_second_start(self):
        for delay in (.005, 1., 1.001):
            b = partial(3)
            for i in range(1,9):
                tick(b, i/4)
            tr, rs = train(b, 2, 50_000_000, missing=(2,))
            window(b, 2.01)
            b.finish_probe(2.01, tr, rs)
            self.assertFalse(b.promote(2.01))
            for i in range(9,17):
                tick(b, i/4)
            # The pending heartbeat disqualifies B for this dispatch only.
            # A different drained candidate cannot take over its second round.
            self.assertIsNone(b.begin_probe(4, []))
            self.assertIsNone(b.begin_probe(4, [2]))
            self.assertFalse(b.promote(4))
            self.assertEqual(b.recovery.first.at, 2)
            self.assertEqual(b.probe_time, 2)
            tr, rs = train(b, 4+delay, 50_000_000)
            window(b, 4.01+delay)
            self.assertEqual(tr.prior, int(delay<=1))
            self.assertEqual(b.finish_probe(4.01+delay, tr, rs), delay<=1)
            self.assertEqual(1 in b.paused, delay>1)
            self.assertIn(2, b.paused)

    def test_expiry_and_debt_do_not_slide_across_members(self):
        for delay in (2.5, 2.99):
            b = partial(3)
            for n in range(1,9):
                tick(b, n/4)
            tr, rs = train(b, 2, 50_000_000)
            window(b, 2.01)
            b.finish_probe(2.01, tr, rs)
            self.assertFalse(b.promote(2.01))
            b.retain(3, {1})
            tr, rs = train(b, 2+delay, 50_000_000)
            self.assertEqual(tr.keys, (1,))
            window(b, 5.5)
            self.assertFalse(b.finish_probe(5.5, tr, rs))
            self.assertTrue(b.raise_due)
            self.assertFalse(b.recovery or b.probes)
            self.assertFalse(b.promote(5.5))  # no old 2 s estimate replay
            tr, rs = train(b, 7, 50_000_000)
            window(b, 7.01)
            self.assertFalse(b.finish_probe(7.01, tr, rs))
            self.assertFalse(b.recovery.protected)
            tick(b, 7.01)
            self.assertTrue(b.promote(7.01))
            self.assertEqual(b.target, 1_200_000)
            self.assertFalse(b.probes or b.recovery or b.raise_due)

    def test_urgent_changes_end_the_pair(self):
        for action in ('mute', 'leave', 'join', 'epoch', 'stale', 'pressure', 'failure', 'stop'):
            with self.subTest(action=action):
                b = partial(sound=True)
                tr, rs = train(b, 2, 50_000_000)
                window(b, 2.01)
                b.finish_probe(2.01, tr, rs)
                self.assertTrue(b.recovery)
                if action == 'mute':
                    b.sound(2.1, False)
                    self.assertEqual(b.audio, 0)
                elif action == 'leave':
                    b.leave(2.1, 1)
                elif action == 'join':
                    b.limit *= 2
                    b.request(2.1, 2)
                    seq = b.allow(2.11, 2)
                    self.assertTrue(b.confirm(2.12, 2, seq) and b.joined(2.13, 2, seq))
                elif action == 'epoch':
                    b.sync((1,))
                    b.retain(2.1)
                elif action == 'stale':
                    b.retain(2.1, set())
                elif action == 'pressure':
                    tick(b, 2.25, slow=True)
                    tick(b, 2.5, slow=True)
                    self.assertTrue(b.frozen)
                elif action == 'failure':
                    self.assertEqual(b.encoder(2.1, b.rev, 0, 2, False), 'failed')
                    self.assertTrue(b.frozen and b.fault)
                else:
                    b.stop()
                self.assertFalse(b.recovery or b.probes or b.train)
                self.assertFalse(b.finish_probe(2.2, tr, rs))

    def test_two_real_windows_bound_shared_capacity(self):
        for audio, rates, expected in (
                (False, (31,31), 1), (False, (31,50), 1), (False, (50,31), 1),
                (True, (31,31), 0), (True, (31,36), 0), (True, (36,36), 1)):
            with self.subTest(audio=audio, rates=rates):
                b = admitted(4, fps=30)
                b.sound(0, audio)
                b.paused = {2:'decode',3:'decode'}
                b.sync(b.paused)
                for at, rate in zip((2,4), rates):
                    tr, rs = train(b, at, rate*1_000_000, simultaneous=True)
                    window(b, at+.1, count=2*(b.target+b.audio)//4000)
                    self.assertEqual(b.finish_probe(at+.1, tr, rs), bool(expected and at==4))
                    if at == 2:
                        self.assertEqual(bool(b.recovery), not (audio and rate==31))
                self.assertEqual(len(b.paused), 2-expected)
                self.assertEqual((b.target,b.fps), (8_000_000,30))

    def test_no_pressure_creates_no_recovery_work(self):
        b = admitted(3, fps=30)
        for n in range(1,41):
            at = n/4
            b.tick(at, .25, {k:w.Sample(100, .004, rtt=.004) for k in b.active}, 3200)
            self.assertFalse(b.promote(at))
            self.assertIsNone(b.begin_probe(at, b.active))
        self.assertFalse(b.probes or b.recovery or b.train or b.paused or b.raise_due)
        self.assertEqual((b.target,b.fps,b.limit), (8_000_000,30,None))
