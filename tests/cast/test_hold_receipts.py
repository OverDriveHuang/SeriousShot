"""Opt-in 48s SSC2 pressure trial on 127.0.0.1 only, outside the fast suite.

python -s -B tests/cast/test_hold_receipts.py
Uses real worker processes, encrypted streams and clocks. The frames are
synthetic syntax vectors, and playback feedback here comes from the test reader.
Reader B reports a decoder backlog during the pause until A receives a new IDR.
The optional 1080 smooth / 2160 quality profiles change only the sizing budget.
Optional retry, late and silent scenarios isolate a failed second local round.
Only this host harness withholds application processing of real probe replies.
If the 48 s goal fails, continue to 72 s for diagnosis, then fail the trial.
"""
import asyncio
from contextlib import AsyncExitStack
import json
from pathlib import Path
import sys
import time
import unittest

import fixture
import hold_receipts
import recovery_trace
from fixture import worker as w

LOCAL = dict(ip=fixture.LOOP, prefix=8)
MIX = {1: (1, True), 3: (2, True), 5: (3, True), 7: (4, False), 9: (5, True)}
PARAMETERS = b''.join(b'\0\0\0\1' + bytes((v, 1, 128)) for v in (64, 66, 68))
SECONDS = 48
SCENARIOS = ('normal','retry','late','silent')


def check(condition, message):
    if not condition:
        raise ValueError(message)


class GlobalRecovery(unittest.TestCase):
    def test_both_rounds_must_cover_all_approved_seats(self):
        from test_budget import freeze, train

        # Each viewer needs 4.036 Mbps. After the reserve, the slow round
        # leaves 6.56 Mbps and the fast round 9.84 Mbps. Even if A qualifies
        # twice, a global thaw must cover both seats in BOTH rounds.
        for rates, late, expected in (
            ((8, 12), (), []), ((12, 8), (), []),
            ((12, 12), (1,), [1]), ((12, 12), (), [1, 2]),
        ):
            with self.subTest(rates=rates, late=late), recovery_trace.observe(w) as trace:
                budget = freeze(2)
                self.assertTrue(budget.frozen)
                for at, rate in zip((2, 4), rates):
                    probe, replies = train(budget, at, rate*1_000_000, late=late)
                    resumed = budget.finish_probe(at+.2, probe, replies)
                    self.assertEqual(resumed, at == 4 and bool(expected))
                active = [] if budget.frozen else sorted(k+1 for k in budget.active-set(budget.paused))
                self.assertEqual(active, expected)
                self.assertEqual([row['resumed'] for row in trace['rows']], [[], expected])
                self.assertEqual((trace['errors'], trace['dropped']), (0, 0))


def packet(kind, pts):
    if kind == b'A':
        payload = bytes([1 + pts//10000 % 125, 0, 0, 0])*480
    else:
        nal = PARAMETERS+b'\0\0\1\x26\x01\x80' if kind == b'I' else b'\0\0\1\x02\x01\x80'
        payload = nal+str(pts).encode('ascii')+b'\x55'*500
    return w.MEDIA.pack(kind, pts)+payload


async def host_child(protocol, scenario, recovery):
    host_cls = w.Host
    fixture.configure(protocol, 'loop', 'normal')
    begin = w.NOW()
    rounds = []
    first_round = {}
    finish = w.Budget.finish_probe
    probe = host_cls.probes
    accept = w.Probe.accept
    withheld, flight, late_ms = set(), {}, []

    def intercept(self, item, now):
        if self.train.token not in withheld:
            return accept(self, item, now)
        # Do not fabricate a reply. A late original may retire its old charge,
        # but cannot change the verdict or count against a later train.
        flight[self.train.token] = self
        if scenario == 'late':
            def deliver():
                at = w.NOW()
                accept(self, item, at)
                late_ms.append(round(1000*(at-self.train.at)))
            asyncio.get_running_loop().call_later(1.1, deliver)

    def eligibility(self, now):
        probe(self, now)
        train = self.budget.train
        if train and scenario != 'normal' and not self.budget.frozen:
            if train.prior and not withheld or withheld and scenario == 'silent':
                withheld.add(train.token)
        if train and not first_round:
            paused = [m for m in self.members.values() if m.active and m.suspended]
            first_round.update(paused=len(paused), drained=sum(
                not (m.controls or m.link.pending() or m.flight()) for m in paused),
                backlogged=sum(m.playback.status(now, self.budget.ceiling, suspended=True)
                               == (True, True) for m in paused),
                fresh_rtt=sum(bool(m.pulse.rtt(now)) for m in paused))


    def collect(self, now, train, replies):
        previous = len(self.probes)
        blocked = bool(self.recovery and self.recovery.blocked)
        ok = finish(self, now, train, replies)
        p = flight.get(train.token)
        rounds.append([round(now-begin, 2), len(train.keys), len(replies), previous,
                       len(self.probes), self.target, int(ok), int(blocked),
                       round(1000*(now-train.at)), p.sent-p.acked if p else 0])
        return ok

    if scenario != 'normal':
        w.Probe.accept = intercept
    w.Budget.finish_probe = collect
    host_cls.probes = eligibility
    await w.main()
    w.emit('rounds', samples=rounds, first_round=first_round, late_ms=late_ms, recovery=recovery)


class Host(fixture.Process):
    def __init__(self, protocol, scenario):
        super().__init__(protocol, True)
        self.args = [sys.executable, '-B', str(Path(__file__).resolve()), '--host-child', protocol, scenario]


async def viewer_child():
    # The test subprocess never accepts host commands or external peers.
    fixture.configure('both', 'loop', 'normal')
    hold_receipts.install(w)
    post, state, media = w.Viewer.post, w.Viewer.state, w.Viewer.media
    marks = {}
    counts = dict(heartbeat=0, echo=0, playback=0, probe=0)

    def observe_media(self, data, lane):
        media(self, data, lane)
        if self.last_video >= hold_receipts.TRIGGER_US:
            marks.setdefault('trigger', time.monotonic())

    def observe_state(self, item):
        if item['op'] == 'paused':
            marks['partial'] = len(self.assembly.buf)
            marks['outstanding'] = sum(self.received.values())-self.reported
            marks['pause'] = time.monotonic()
        elif item['op'] == 'resumed':
            marks['resume'] = time.monotonic()
        state(self, item)

    def observe_post(self, op, **values):
        post(self, op, **values)
        if op == 'ack' and 'trigger' in marks and 'release' not in marks:
            marks['release'] = time.monotonic()
            marks['retired_epoch'] = values['generation']
        if self.approved and self.suspended:
            key = {'alive':'heartbeat', 'alive_ack':'echo', 'playback':'playback',
                   'probe_ack':'probe'}.get(op)
            if key:
                counts[key] += 1

    w.Viewer.post, w.Viewer.state, w.Viewer.media = observe_post, observe_state, observe_media
    await w.main()
    # After end, report only bounded measurement fields to this local runner.
    if {'release', 'trigger', 'pause'} <= marks.keys():
        w.emit('measurements', **counts,
               hold_ms=round(1000*(marks['release']-marks['trigger'])),
               pause_ms=round(1000*(marks.get('resume', time.monotonic())-marks['pause'])),
               partial=marks['partial'], outstanding=marks['outstanding'],
               retired_epoch=marks['retired_epoch'])


class Viewer(fixture.Process):
    def __init__(self, name, wait_for=None):
        super().__init__(loopback=True)
        self.args = [sys.executable, '-B', str(Path(__file__).resolve()), '--viewer-child']
        self.name = name
        self.wait_for = wait_for
        self.epoch = 1
        self.last = self.last_video = self.last_audio = -1
        self.paused = False
        self.started = self.images = self.batches = 0
        self.recovered = None
        self.recovered_at = None
        self.epochs = [1]

    async def join_session(self, host, invite, protocol, stack):
        await fixture.join(self, LOCAL, 'synthetic', invite)
        check((await self.event('waiting'))['protocol'] == protocol, 'protocol mismatch')
        self.ticket = (await host.event('request'))['id']
        await fixture.joined(host, self.ticket)
        approval = await self.event('approved')
        self.revision = approval['revision']
        self.enabled = approval['enabled']
        check(self.revision == host.audio_revision and approval['generation'] == 1 and
              not approval['suspended'], 'incorrect approval')
        self.reader = asyncio.create_task(self.consume())
        self.reports = asyncio.create_task(self.feedback())
        stack.push_async_callback(w.cancel, self.reader, self.reports)

    async def feedback(self):
        for seq in range(1, 321):
            # A missing RTT on the first probe alone does not force a split.
            # Later rounds can qualify both viewers together. Exercise the
            # real playback channel without changing probe timing or replies.
            blocked = self.paused and self.wait_for is not None and self.wait_for.recovered is None
            await self.send('playback', session=self.session, generation=self.epoch, seq=seq,
                            received_pts_us=self.last, decoded_pts_us=self.last,
                            selected_pts_us=self.last, pending=60 if blocked else 0, resyncs=0)
            await asyncio.sleep(.25)

    async def consume(self):
        while True:
            data = await self.read(75)
            if data.startswith(b'{'):
                event = w.unpack(data)
                op = event['op']
                if op == 'end':
                    check(event['reason'] == 'stopped', 'unexpected disconnection')
                    break
                if op == 'audio':
                    check(event['generation'] == self.epoch and event['revision'] == self.revision+1,
                          'audio update out of order')
                    self.revision, self.enabled = event['revision'], event['enabled']
                    continue
                check(op == ('resumed' if self.paused else 'paused'), 'unexpected transition')
                self.paused = op == 'paused'
                self.epoch = event['generation']
                self.epochs.append(self.epoch)
                self.last = -1
                if self.paused:
                    self.started = None
                    check(event['reason'] == 'bandwidth', 'wrong pressure cause')
                else:
                    check(event['enabled'] and event['revision'] == self.revision == 5,
                          'wrong recovery mix')
                continue
            check(not self.paused, 'media during pause')
            raw = fixture.read_packet(data, self.epoch, self.revision)
            kind, pts = w.MEDIA.unpack_from(raw)
            check(raw == packet(kind, pts), 'changed payload or leaked test fragment')
            if self.last == -1:
                check(kind == b'I' and pts == self.started, 'wrong first keyframe')
                if self.epoch > 1:
                    self.recovered = pts
                    self.recovered_at = time.monotonic()
            if kind == b'A':
                check(self.enabled and pts > self.last_audio, 'retired or duplicate audio')
                self.last_audio = pts
                self.batches += 1
            else:
                check(pts > self.last_video, 'duplicate video')
                self.last_video = self.last = pts
                self.images += 1
        report = await self.event('measurements')
        if self.paused:
            check(self.epochs == [1, 2] and self.recovered is None and
                  max(self.last_video, self.last_audio) <= 13_000_000, 'parked reader received media')
        else:
            check(self.epochs == [1, 2, 3] and self.recovered is not None and
                  min(self.last_video, self.last_audio) >= 47_800_000, 'incomplete recovery')
        check(15000 <= report['hold_ms'] < 17000 and report['pause_ms'] > 12000,
              'receipt delay or pause too short')
        check(0 < report['partial'] < 2*1024*1024 and 0 < report['outstanding'] <= w.FLIGHT and
              report['retired_epoch'] == 1, 'missing old in-flight media')
        check(min(report['heartbeat'], report['echo']) >= 5 and report['playback'] >= 40 and
              report['probe'] >= 4, 'missing live control or recovery evidence')
        return dict(listener=self.name, video=self.images, audio=self.batches, first_after=self.recovered,
                    epochs=self.epochs, **report)


async def trial(protocol, height, preference, scenario):
    async with AsyncExitStack() as stack, asyncio.timeout(90):
        host = await stack.enter_async_context(Host(protocol, scenario))
        # Larger profiles exercise rate-plan timing only. These syntax vectors
        # make no claim about compressed size or decoding at the chosen height.
        media = dict(fixture.MEDIA, width=height*16//9, height=height)
        invite = await fixture.start_host(host, LOCAL, media, fps=30, preference=preference)
        await fixture.mix(host, 0, 0, False)
        a = await stack.enter_async_context(Viewer('A'))
        b = await stack.enter_async_context(Viewer('B', wait_for=a))
        await a.join_session(host, invite, protocol, stack)
        start = time.monotonic()
        enabled = False

        async def pace(pts):
            await asyncio.sleep(max(0., start+pts/1e6-time.monotonic()))
            for viewer in (a,b):
                if hasattr(viewer,'reader') and viewer.reader.done():
                    viewer.reader.result()
                    raise ValueError('early viewer exit')

        # 30 fps and 10 ms PCM on a common integer clock. B joins at 3.5 s.
        for tick in range(13*300+1):
            if tick % 10 and tick % 3:
                continue
            pts = tick*1_000_000//300
            await pace(pts)
            if tick % 300 == 0 and tick//300 in MIX:
                rev, enabled = MIX[tick//300]
                await fixture.mix(host, rev, pts, enabled)
            if pts == 3_500_000:
                b.started = pts
                prior = host.plan
                await b.join_session(host, invite, protocol, stack)
                check(host.plan['generation'] == prior['generation'] and
                      host.plan['revision'] > prior['revision'] and host.plan['request_idr'],
                      'second viewer restarted a healthy source')
            if not tick % 10:
                await fixture.publish(host, packet(b'I' if tick%150 == 0 else b'V', pts))
            if not tick % 3 and enabled:
                await fixture.publish(host, packet(b'A', pts))

        # Leave an incomplete keyframe on both links, larger than the shared
        # media window. Approval, feedback, probes and all heartbeats stay real.
        old, old_capture = host.plan['generation'], host.capture
        await fixture.publish(host, packet(b'I', 13_033_333)+b'\x66'*(2*1024*1024))
        pause = await fixture.next_plan(host)
        check(pause['suspended'] and pause['generation'] > old, 'expected global pause')
        paused = [await host.event('paused') for _ in (a,b)]
        check({e['id'] for e in paused} == {a.ticket,b.ticket} and
              all(e['generation'] == 2 and e['reason'] == 'bandwidth' for e in paused),
              'unexpected paused cohort')
        await host.write(fixture.encode_packet(packet(b'I', 14_000_000), old, 0, capture=old_capture))
        ready = await fixture.next_plan(host, timeout=30)
        check(not ready['suspended'] and ready['request_idr'] and ready['generation'] > pause['generation']
              and ready['fps'] == 15, 'bad floor recovery')

        # Only the global thaw requests a key. Later readers must join the
        # same periodic GOP without changing the producer's cadence.
        resumed = set()
        joined = {a.ticket, b.ticket}
        expected = 1 if scenario == 'silent' else 2
        source = ready['generation']
        next_key = None
        end = asyncio.Event()
        plans = []
        def remember(plan):
            plans.append([round(time.monotonic()-start, 2), plan['generation'],
                          plan['target_bps'], plan['fps']])
        remember(ready)
        async def controls():
            while True:
                msg = w.unpack(await host.read(75))
                op = msg['op']
                if op == 'video_plan':
                    check(not msg['suspended'] and msg['revision'] > host.plan['revision'],
                          'unexpected second suspension')
                    fixture.note_plan(host, msg)
                    remember(msg)
                    check(msg['generation'] == source and not msg['request_idr'],
                          'a single return restarted the shared source')
                elif op == 'resumed':
                    check(msg['generation'] == 3 and msg['id'] in (a.ticket, b.ticket) and
                          msg['id'] not in resumed, 'unexpected peer resumption')
                    if msg['id'] == b.ticket:
                        check(a.recovered is not None, 'B resumed before A received its IDR')
                    resumed.add(msg['id'])
                elif op == 'left':
                    check(end.is_set() and msg['id'] in joined, 'early departure')
                    joined.remove(msg['id'])
                else:
                    check(end.is_set() and msg == dict(op='end', reason='stopped') and not joined,
                          'unexpected host event')
                    return

        monitor = asyncio.create_task(controls())
        stack.push_async_callback(w.cancel, monitor)
        await host.write(fixture.encode_packet(packet(b'I', 14_100_000), old, 0, capture=old_capture),
                         fixture.encode_packet(packet(b'A', 14_100_000), old, 5))
        await fixture.publish(host, packet(b'V', 14_200_000), packet(b'A', 14_200_000))
        await asyncio.sleep(.15)
        step = int((time.monotonic()-start)*300)+1
        complete = None
        for tick in range(step, 72*300):
            if tick >= SECONDS*300 and complete is not None and tick > complete+90:
                break
            if tick % 3 and tick % 10:
                continue
            pts = tick*1_000_000//300
            await pace(pts)
            if complete is None and sum(v.recovered is not None for v in (a,b)) == expected:
                complete = tick
            if monitor.done():
                monitor.result()
                raise ValueError('early host exit')
            if next_key is None and (tick % 20 or not resumed):
                continue
            # Like the native sender, restart the one-second GOP clock at
            # the actual post-thaw IDR. Never move it for a returning reader.
            if next_key is None or tick >= next_key:
                next_key = tick + 300
                for viewer in (a,b):
                    if viewer.ticket in resumed and viewer.started is None:
                        viewer.started = pts
                await fixture.publish(host, packet(b'I', pts))
            elif not tick % (300//host.plan['fps']):
                await fixture.publish(host, packet(b'V', pts))
            if not tick % 3:
                await fixture.publish(host, packet(b'A', pts))
        check(len(resumed) == expected, 'wrong number of viewers recovered')
        await asyncio.sleep(.25)
        end.set()
        await host.send('stop')
        await monitor
        results = await asyncio.gather(a.reader, b.reader)
        trace = await host.event('rounds')
        first = sorted(r['first_after'] for r in results if r['first_after'] is not None)
        # A producer timestamp alone cannot prove the reader got the frame in time.
        arrivals = [v.recovered_at-start for v in (a,b) if v.recovered_at is not None]
        on_time = (len(first) == len(arrivals) == expected and first[-1] < SECONDS*1e6
                   and max(arrivals) < SECONDS)
        print(json.dumps(dict(protocol=protocol, height=height, preference=preference,
                              scenario=scenario, plans=plans, late_ms=trace['late_ms'],
                              rounds=trace['samples'], first_round=trace['first_round'],
                              reader_arrival_s=arrivals,
                              recovery=trace['recovery'], recovered_by_48=on_time, readers=results)), flush=True)
        diagnostics = trace['recovery']
        check(not diagnostics['dropped'] and not diagnostics['errors'] and
              sum(r['event'] == 'probe' for r in diagnostics['rows']) == len(trace['samples']),
              'incomplete recovery diagnostics')
        check(trace['first_round'] == dict(paused=2, drained=2, fresh_rtt=1, backlogged=1),
              'first round did not isolate RTT expiry and decoder backlog')
        check(sum(r[6] for r in trace['samples']) == expected, 'expected staggered recovery')
        decisions = [r['resumed'] for r in diagnostics['rows'] if r['event']=='probe' and r['ok']]
        check(decisions == [[1], [2]][:expected] and a.recovered is not None and
              (b.recovered is None if expected == 1 else b.recovered > a.recovered),
              'recovery order disagrees with reader keyframes')
        raises = [t for t,_,bps,_ in plans if bps > plans[0][2]]
        check(raises and raises[0]-plans[0][0] < 7, 'active viewer starved')
        if scenario != 'normal':
            failed = [r for r in trace['samples'] if r[9]]
            check(failed and failed[0][7] and all(
                0 < r[9] <= w.PROBE_TOTAL and r[8] >= 950 and r[2] == r[4] == r[6] == 0
                for r in failed), 'failed probe earned credit or lost its charge')
            if scenario == 'silent':
                check(len(failed) >= 2, 'probes did not continue during silence')
            else:
                check(len(failed) == 1 and raises[0] < first[-1]/1e6,
                      'active viewer did not regain a turn before recovery')
            if scenario == 'late':
                check(len(trace['late_ms']) == 2 and min(trace['late_ms']) > 950,
                      'late delivery not observed')
        return on_time


async def run(height=180, preference="smooth", scenario="normal"):
    async with asyncio.TaskGroup() as tasks:
        jobs = [tasks.create_task(trial(protocol, height, preference, scenario))
                for protocol in ('tcp', 'quic')]
    check(all(job.result() for job in jobs), 'recovery exceeded the 48 s chart')


if __name__ == '__main__':
    if sys.argv[1:] == ['--viewer-child']:
        asyncio.run(viewer_child())
    elif (len(sys.argv) == 4 and sys.argv[1] == '--host-child'
          and sys.argv[2] in ('tcp','quic') and sys.argv[3] in SCENARIOS):
        with recovery_trace.observe(w) as report:
            asyncio.run(host_child(*sys.argv[2:], report))
    elif not sys.argv[1:]:
        asyncio.run(run())
    elif (len(sys.argv) in (3,4) and sys.argv[1] in ('1080','2160')
          and sys.argv[2] in ('smooth','quality') and (len(sys.argv)==3 or sys.argv[3] in SCENARIOS)):
        asyncio.run(run(int(sys.argv[1]), *sys.argv[2:]))
    else:
        sys.exit('Expected (1080|2160) (smooth|quality) [normal|retry|late|silent]')
