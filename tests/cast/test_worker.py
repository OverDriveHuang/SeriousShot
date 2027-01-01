"""Run with the cast runtime, e.g. python -B tests/cast/test_worker.py."""
import asyncio
import gc
from contextlib import AsyncExitStack
from pathlib import Path
import socket
import tempfile
from types import SimpleNamespace
import unittest
import warnings
from unittest.mock import Mock, patch

import fixture
from test_legacy import Legacy
from test_budget import Budget
from test_admission import Admission
from test_audience import Audience
from test_recovery import Recovery
from test_hold_receipts import GlobalRecovery
from test_routes import Routes
from test_wire import Wire
from fixture import LOOP, MEDIA, Process, worker

LOCAL = dict(ip=LOOP, prefix=8)
PARAMETERS = b''.join(b'\0\0\0\1' + bytes((v,1,128)) for v in (64,66,68))
IDR = worker.MEDIA.pack(b'I', 500000) + PARAMETERS + b'\0\0\0\1\x26\x01\x80'
DELTA = worker.MEDIA.pack(b'V', 510000) + b'\0\0\1\x02\x01\x80'
PCM = worker.MEDIA.pack(b'A', 500000) + b'\0' * 1920


def at(packet, pts):
    return worker.MEDIA.pack(packet[:1], pts) + packet[worker.MEDIA.size:]


class Contract(unittest.TestCase):
    def test_reader_finishing_after_event_loop_exit(self):
        # EOF or an in-flight packet can reach the blocking reader after the
        # final event has already gone to the parent. No coroutine may leak.
        loop = asyncio.new_event_loop()
        loop.close()
        for reads in ([EOFError()], [worker.LENGTH.pack(1), b'x']):
            with self.subTest(count=len(reads)), warnings.catch_warnings(record=True) as log, \
                 patch.object(worker, 'read_pipe', side_effect=reads):
                warnings.simplefilter('always', RuntimeWarning)
                worker.read_parent(loop, asyncio.Queue(maxsize=2))
                gc.collect()
                self.assertFalse([str(w.message) for w in log if issubclass(w.category, RuntimeWarning)])

    def test_restricted_invite(self):
        args = ('10.2.16.1', 50001, 50002, MEDIA, '1' * 32, '2' * 64, '3' * 64)
        text = worker.Invite(*args).text()
        self.assertEqual(worker.Invite.parse(text.split()[-1]).text(), text)
        for invalid in (text + '0', text.replace('10.2.', '127.2.'), text.replace('50001', '050001'),
                        text.replace('50001', '80'), text.replace('10.2.', '10.3.', 1),
                        text.replace('320x180', '0x180'), text.replace('pq', 'invalid'),
                        text.replace('50001-50002', '0-0'), text.replace('-10-420-', '-8-420-')):
            with self.assertRaises(ValueError):
                worker.Invite.parse(invalid)
        interface = worker.Interface('10.2.16.1', 20)
        self.assertTrue(interface.accepts('10.2.31.254'))
        self.assertTrue(interface.accepts('10.2.32.1'))
        self.assertTrue(interface.accepts('203.0.113.1'))
        for addr in ('10.2.16.0', '10.2.16.1', '10.2.31.255', '224.0.0.1'):
            self.assertFalse(interface.accepts(addr))

    def test_local_media_limits(self):
        timeline = worker.Timeline()
        with self.assertRaises(ValueError):
            timeline.validate(DELTA)
        timeline.validate(IDR)
        timeline.validate(DELTA)
        timeline.validate(PCM)
        for invalid in (PCM[:-1], IDR, DELTA, at(IDR, 510000), at(DELTA, 520000)[:9] + b'broken'):
            with self.assertRaises(ValueError):
                timeline.validate(invalid)


class Session(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.stack = AsyncExitStack()
        self.addAsyncCleanup(self.stack.aclose)

    async def start(self, protocol, scenario='normal', enabled=True, **options):
        self.host = await self.stack.enter_async_context(Process(protocol, True, scenario))
        self.invite = await fixture.start_host(self.host, LOCAL, MEDIA, **options)
        await fixture.mix(self.host, int(enabled), 0, enabled)
        self.key = self.invite.split()[-1]
        tcp, udp = map(int, self.key.split('-')[2:4])
        self.assertEqual((bool(tcp), bool(udp)), (protocol != 'quic', protocol != 'tcp'))
        self.ports = tcp, udp

    async def client(self, key=None, scenario='normal', name='同名'):
        client = await self.stack.enter_async_context(Process(loopback=True, scenario=scenario))
        await fixture.join(client, LOCAL, name, key or self.invite)
        return client

    async def media(self, client):
        return fixture.read_packet(await client.read())

    async def apply(self, protocol):
        client = await self.client()
        self.assertEqual((await client.event('waiting'))['protocol'], protocol)
        request = await self.host.event('request')
        self.assertEqual(request['name'], '同名')
        return client, request['id']

    async def approve(self, client, ticket):
        await fixture.joined(self.host, ticket)
        approved = await client.event('approved')
        self.assertEqual(approved['media'], MEDIA)
        self.assertEqual(approved['generation'], 1)
        self.assertEqual(approved['revision'], self.host.audio_revision)
        return approved

    async def quiet(self, client):
        with self.assertRaises(TimeoutError):
            await client.read(.12)

    async def flow(self, protocol, scenario='normal'):
        await self.start(protocol, scenario)
        first, ticket1 = await self.apply(protocol)
        second, ticket2 = await self.apply(protocol)
        self.assertNotEqual(ticket1, ticket2)
        await fixture.publish(self.host, at(IDR, 0), at(PCM, 0))
        await self.quiet(first)
        await self.quiet(second)
        await first.send('stop')
        self.assertEqual((await self.host.event('left'))['id'], ticket1)
        await self.host.send('allow', id=ticket1)
        await self.quiet(second)
        await self.approve(second, ticket2)
        await fixture.publish(self.host, at(PCM, 490000))
        await self.quiet(second)
        await fixture.publish(self.host, IDR, DELTA, PCM)
        packets = [await self.media(second) for _ in range(3)]
        self.assertCountEqual(packets, [IDR, DELTA, PCM])
        self.assertLess(packets.index(IDR), packets.index(DELTA))
        await fixture.mix(self.host, 2, 510000, False)
        self.assertFalse((await second.event('audio'))['enabled'])
        await fixture.publish(self.host, at(PCM, 510000))
        await self.quiet(second)
        await self.host.send('remove', id=ticket2)
        self.assertEqual((await second.event('end'))['reason'], 'removed')
        self.assertEqual((await self.host.event('left'))['id'], ticket2)
        again, ticket3 = await self.apply(protocol)
        self.assertFalse((await self.approve(again, ticket3))['enabled'])
        await self.host.send('stop')
        self.assertEqual((await again.event('end'))['reason'], 'stopped')
        await self.host.event('left')
        await self.host.event('end')
        await asyncio.wait_for(self.host.proc.wait(), 2)
        for port, kind in zip(self.ports, (socket.SOCK_STREAM, socket.SOCK_DGRAM)):
            if port:
                with socket.socket(socket.AF_INET, kind) as sock:
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    sock.bind((LOOP, port))

    async def test_bad_prepare_and_no_permit(self):
        for fields in ({}, {'version': 1}, {'version': True}, {'version': 2.0}):
            with self.subTest(fields=fields):
                async with Process(loopback=True) as child:
                    await child.send('prepare', **fields)
                    self.assertEqual((await child.event('end'))['reason'], 'failed')
        async with Process(loopback=True) as child:
            await child.send('host', **LOCAL, version=2, media=MEDIA)
            self.assertEqual((await child.event('end'))['reason'], 'failed')

    async def dynamic(self, protocol):
        await self.start(protocol, enabled=False)
        first, key = await self.apply(protocol)
        self.assertFalse((await self.approve(first, key))['enabled'])
        await fixture.publish(self.host, at(IDR, 0))
        self.assertEqual(await self.media(first), at(IDR, 0))
        late, other = await self.apply(protocol)
        audience = [first]
        source, capture = self.host.plan['generation'], self.host.capture
        for rev, pts, mask in ((1,1000000,2), (2,3000000,3), (3,5000000,1),
                               (4,7000000,0), (5,9000000,3)):
            await fixture.mix(self.host, rev, pts, bool(mask))
            for viewer in audience:
                self.assertEqual(await viewer.event('audio'), dict(op='audio', revision=rev,
                    generation=1, pts=pts, enabled=bool(mask)))
            if rev == 2:
                await self.quiet(late)
                approved = await self.approve(late, other)
                self.assertTrue(approved['enabled'])
                self.assertEqual(approved['pts'], pts)
                self.assertEqual(self.host.plan['generation'], source)
                self.assertGreater(self.host.capture, capture)
                self.assertTrue(self.host.plan['request_idr'])
                # Old queued material still belongs to the existing recipient.
                await self.host.write(fixture.encode_packet(at(IDR, pts), source, rev, capture=capture))
                self.assertEqual(await self.media(first), at(IDR, pts))
                await self.quiet(late)
                audience.append(late)
            start = pts+500000
            keyframe = at(IDR, start)
            await fixture.publish(self.host, keyframe)
            for viewer in audience:
                self.assertEqual(await self.media(viewer), keyframe)
            # Retired, current-silent, and current marked batches. Only current
            # packets for an enabled revision may reach either receiver.
            generation = self.host.plan['generation']
            if rev > 1:
                await self.host.write(fixture.encode_packet(at(PCM, start), generation, rev-1))
            marked = worker.MEDIA.pack(b'A', start+10000) + bytes([mask,0,rev,0])*960
            silent = at(PCM, start)
            await fixture.publish(self.host, silent, marked, at(DELTA, start+40000))
            for viewer in audience:
                received = [fixture.read_packet(await viewer.read(), revision=rev)
                            for _ in range(3 if mask else 1)]
                self.assertCountEqual(received, ([silent, marked] if mask else []) +
                                      [at(DELTA, start+40000)])
                await self.quiet(viewer)
        await self.stop_pair(first, late)

    async def test_dynamic_tcp(self):
        await self.dynamic('tcp')

    async def test_dynamic_quic(self):
        await self.dynamic('quic')

    async def test_gate_seal_precedes_incomplete_video(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol)
                viewer, key = await self.apply(protocol)
                await self.approve(viewer, key)
                await fixture.publish(self.host, IDR, PCM)
                self.assertCountEqual([await self.media(viewer) for _ in range(2)], [IDR, PCM])
                # The anonymous input pipe is mid-record. A later normal IPC
                # command cannot pass this point. The separate gate must work.
                self.host.proc.stdin.write(worker.LENGTH.pack(8*1024*1024)+b'V')
                await self.host.proc.stdin.drain()
                self.host.gate.byte[0] = 0
                self.assertEqual(await self.host.event('sealed', .9),
                                 dict(op='sealed', session=self.host.session, through=1))
                await self.quiet(viewer)
                self.host.gate.byte[0] = 2
                self.assertEqual((await viewer.event('end', 1))['reason'], 'stopped')
                await self.host.event('left')
                self.assertEqual((await self.host.event('end'))['reason'], 'stopped')

    async def test_fast_grant_never_replays_a_revoked_mix(self):
        await self.start('tcp', enabled=False)
        viewer, key = await self.apply('tcp')
        await self.approve(viewer, key)
        await fixture.publish(self.host, at(IDR, 0))
        await self.media(viewer)
        # Simulate an ACK that never reached the granting side. No network
        # announcement without 1, even if the parent supplied stray PCM.
        await self.host.send('audio_state', session=self.host.session,
                             revision=1, through=0, enabled=True, pts=10000)
        await self.host.event('audio_ack')
        await self.host.write(fixture.encode_packet(at(PCM, 10000), self.host.plan['generation'], 1))
        await self.quiet(viewer)
        await self.host.send('revoke', session=self.host.session, through=1)
        self.assertEqual((await self.host.event('sealed'))['through'], 1)
        for rev in range(2, 20):
            await fixture.mix(self.host, rev, rev*10000, True)
            self.assertEqual((await viewer.event('audio'))['revision'], rev)
            await self.host.write(*(fixture.encode_packet(at(PCM, rev*10000),
                self.host.plan['generation'], r) for r in (rev-1, rev)))
            self.assertEqual(fixture.read_packet(await viewer.read(), revision=rev), at(PCM, rev*10000))
            self.host.gate.byte[0] = 0
            self.assertEqual((await self.host.event('sealed', .9))['through'], rev)
        await self.host.send('stop')
        self.assertEqual((await viewer.event('end'))['reason'], 'stopped')
        await self.host.event('left')
        await self.host.event('end')

    async def pressure(self, protocol):
        await self.start(protocol)
        viewer = await self.client(scenario='hold-receipt')
        await viewer.event('waiting')
        ticket = (await self.host.event('request'))['id']
        await self.approve(viewer, ticket)
        before, capture = self.host.plan['generation'], self.host.capture
        # No application ACK until a full 32 KiB window has been charged.
        await fixture.publish(self.host, IDR + b'\x99'*(2*1024*1024), PCM)
        self.assertTrue((await fixture.next_plan(self.host))['suspended'])
        paused = await self.host.event('paused')
        self.assertEqual((paused['id'], paused['reason']), (ticket, 'bandwidth'))
        blocked = await viewer.event('paused')
        self.assertEqual(blocked['generation'], paused['generation'])
        self.assertEqual(blocked['reason'], 'bandwidth')
        epoch = blocked['generation']
        # Control replies, including non-media probes, remain live. No fresh
        # playback feedback means no recovery. Keep the whole approval intact.
        pending, other = await self.apply(protocol)
        self.assertEqual((await self.host.event('deferred'))['id'], other)
        await pending.event('deferred')
        await self.host.send('allow', id=other)
        await self.host.write(fixture.encode_packet(at(IDR, 750000), before, 1, capture=capture))
        start = worker.NOW()
        with self.assertRaises(TimeoutError):
            await viewer.read(12.25)
        self.assertGreaterEqual(worker.NOW() - start, 12)
        await self.quiet(self.host)
        await self.quiet(pending)
        async def heartbeat():
            for seq in range(1, 40):
                await viewer.send('playback', session=viewer.session, seq=seq, generation=epoch,
                                  received_pts_us=-1, decoded_pts_us=-1, selected_pts_us=-1,
                                  pending=0, resyncs=0)
                await asyncio.sleep(.25)
        report = asyncio.create_task(heartbeat())
        try:
            plan = await fixture.next_plan(self.host)
        finally:
            await worker.cancel(report)
        self.assertTrue(plan['request_idr'])
        self.assertFalse(plan['suspended'])
        self.assertEqual((plan['fps'], plan['target_bps']), (15, 500000))
        self.assertGreater(plan['generation'], before)
        resumed = await self.host.event('resumed')
        self.assertEqual(resumed['id'], ticket)
        state = await viewer.event('resumed')
        self.assertEqual(resumed['generation'], state['generation'])
        self.assertGreater(state['generation'], epoch)
        self.assertTrue(state['enabled'])
        self.assertEqual((await self.host.event('pending'))['id'], other)
        await pending.event('pending')
        await self.host.write(fixture.encode_packet(at(IDR, 760000), before, 1, capture=capture))
        await fixture.publish(self.host, at(DELTA, 800000), at(PCM, 820000))
        await self.quiet(viewer)
        await self.quiet(pending)
        start_key, sound = at(IDR, 910000), at(PCM, 910000)
        await fixture.publish(self.host, start_key, sound)
        self.assertEqual([fixture.read_packet(await viewer.read(), state['generation'])
                          for _ in range(2)], [start_key, sound])
        await self.quiet(pending)
        await self.approve(pending, other)
        await self.stop_pair(viewer, pending)

    async def test_large_idr_control_and_network_recovery(self):
        # The two independent sessions use distinct ports, private gates and tokens.
        async def check(protocol):
            case = Session()
            async with AsyncExitStack() as stack:
                case.stack = stack
                await case.pressure(protocol)
        await asyncio.gather(check('tcp'), check('quic'))

    async def decoder_pressure(self, protocol, leave=False):
        await self.start(protocol, enabled=False)
        slow, ticket = await self.apply(protocol)
        await self.approve(slow, ticket)
        good, other = await self.apply(protocol)
        await self.approve(good, other)
        # Network receipts continue for both. Only the first decoder stalls.
        epochs = [1, 1]
        pts = [-1, -1]
        viewers = [slow, good]
        async def report():
            for seq in range(1, 200):
                for i, viewer in enumerate(viewers):
                    await viewer.send('playback', session=viewer.session, generation=epochs[i],
                                      seq=seq, received_pts_us=pts[i], decoded_pts_us=pts[i],
                                      selected_pts_us=pts[i], resyncs=0,
                                      pending=90 if not i and pts[i] >= 0 else 0)
                await asyncio.sleep(.1)
        async def keyframe(t):
            frame = at(IDR, t)
            await fixture.publish(self.host, frame)
            for i, viewer in enumerate(viewers):
                self.assertEqual(fixture.read_packet(await viewer.read(), epochs[i]), frame)
                pts[i] = t
        await keyframe(0)
        original = self.host.plan.copy()
        feedback = asyncio.create_task(report())
        try:
            for attempt in (1, 2):
                if leave and attempt == 2:
                    plan = await fixture.next_plan(self.host, timeout=16)
                    self.assertEqual((plan['fps'], plan['target_bps'], plan['request_idr']),
                                     (15, 500000, True))
                    self.assertGreater(plan['generation'], original['generation'])
                # A local decoder reset or local return must be the next event.
                # A new encoder plan on behalf of that reader fails this check.
                self.assertEqual((await self.host.event('resumed', timeout=16))['id'], ticket)
                resume = await slow.event('resumed')
                self.assertGreater(resume['generation'], epochs[0])
                epochs[0], pts[0] = resume['generation'], -1
                if len(viewers) == 2:
                    self.assertEqual(self.host.plan, original)
                    timestamp = attempt*1000000-40000
                    delta = at(DELTA, timestamp)
                    await fixture.publish(self.host, delta)
                    self.assertEqual(await self.media(good), delta)
                    pts[1] = timestamp
                    await self.quiet(slow)
                await keyframe(attempt*1000000)
                if attempt == 1:
                    event = await self.host.event('paused')
                    self.assertEqual((event['id'], event['reason']), (ticket, 'decoder'))
                    pause = await slow.event('paused')
                    self.assertGreater(pause['generation'], epochs[0])
                    epochs[0], pts[0] = pause['generation'], -1
                    for j in range(1, 21):
                        t = 1000000 + j*40000
                        frame = at(DELTA, t)
                        await fixture.publish(self.host, frame)
                        self.assertEqual(await self.media(good), frame)
                        pts[1] = t
                        await asyncio.sleep(.04)
                    await self.quiet(slow)
                    if leave:
                        # Only the previously paused decoder remains. No second
                        # pause or generation reset may discard its feedback.
                        viewers.pop()
                        await self.host.send('remove', id=other)
                        self.assertEqual((await good.event('end'))['reason'], 'removed')
                        updates = [worker.unpack(await self.host.read()) for _ in range(2)]
                        self.assertCountEqual([item['op'] for item in updates], ['left','video_plan'])
                        for item in updates:
                            if item['op'] == 'left':
                                self.assertEqual(item['id'], other)
                            else:
                                self.assertTrue(item['suspended'])
                                fixture.note_plan(self.host, item)
                        await self.quiet(slow)
        finally:
            await worker.cancel(feedback)
        if leave:
            await self.host.send('stop')
            self.assertEqual((await slow.event('end'))['reason'], 'stopped')
            self.assertEqual((await self.host.event('left'))['id'], ticket)
            await self.host.event('end')
        else:
            await self.stop_pair(slow, good)

    async def test_decoder_isolation_and_partial_recovery(self):
        async def check(protocol):
            case = Session()
            async with AsyncExitStack() as stack:
                case.stack = stack
                await case.decoder_pressure(protocol)
        await asyncio.gather(check('tcp'), check('quic'))

    async def test_recover_parked_decoder_after_last_healthy_exit(self):
        async def check(protocol):
            case = Session()
            async with AsyncExitStack() as stack:
                case.stack = stack
                await case.decoder_pressure(protocol, leave=True)
        await asyncio.gather(check('tcp'), check('quic'))

    async def check_media_and_stop(self, viewer, ticket, generation):
        delta, sound = at(DELTA, 1010000), at(PCM, 1000000)
        await fixture.publish(self.host, delta, sound)
        self.assertCountEqual([fixture.read_packet(await viewer.read(), generation)
                               for _ in range(2)], [delta, sound])
        await self.host.send('stop')
        self.assertEqual((await viewer.event('end'))['reason'], 'stopped')
        self.assertEqual((await self.host.event('left'))['id'], ticket)
        self.assertEqual((await self.host.event('end'))['reason'], 'stopped')

    async def test_local_pipe_stall_does_not_consume_the_heartbeat(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol)
                viewer, ticket = await self.apply(protocol)
                await self.approve(viewer, ticket)
                # An incomplete network frame never reaches the local pipe.
                # Observe asyncio pausing the actual reader mid-record before
                # starting the clock, rather than timing from host publication.
                large = IDR + b'\x55'*(512*1024)
                await fixture.publish(self.host, large)
                pipe = viewer.proc.stdout
                async with asyncio.timeout(4):
                    # Windows can finish an overlapped read already in flight
                    # at pause. Wait for the partial record to settle first.
                    buffered = 0
                    while not pipe._paused or len(pipe._buffer) != buffered:
                        buffered = len(pipe._buffer)
                        await asyncio.sleep(.05)
                self.assertTrue(0 < buffered < len(large))
                started = worker.NOW()
                with self.assertRaises(TimeoutError):
                    await self.host.read(8.35)
                self.assertGreaterEqual(worker.NOW()-started, worker.LIVENESS)
                self.assertTrue(pipe._paused)
                self.assertEqual(len(pipe._buffer), buffered)
                self.assertTrue(await self.media(viewer) == large)
                await self.check_media_and_stop(viewer, ticket, 1)

    async def test_two_mib_idr_delivery_or_expired_frame_restart(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol)
                viewer, ticket = await self.apply(protocol)
                await self.approve(viewer, ticket)
                large = IDR + b'\x55'*(2*1024*1024)
                started = worker.NOW()
                await fixture.publish(self.host, large)
                first = await viewer.read()
                generation = 1
                if first.startswith(b'{'):
                    # Expiry of an unfinished network frame is a discontinuity,
                    # never permission to deliver a partial or stale picture.
                    self.assertGreaterEqual(worker.NOW()-started, worker.MAX_AGE)
                    state = worker.unpack(first)
                    self.assertEqual((state['op'], state['generation']), ('resumed', 2))
                    generation = state['generation']
                    self.assertEqual(await self.host.event('resumed'),
                                     dict(op='resumed', id=ticket, generation=generation))
                    await fixture.publish(self.host, DELTA, PCM)
                    await self.quiet(viewer)
                    fresh = at(IDR, 1000000)
                    await fixture.publish(self.host, fresh)
                    self.assertEqual(fixture.read_packet(await viewer.read(), generation), fresh)
                else:
                    self.assertTrue(fixture.read_packet(first) == large)
                await self.check_media_and_stop(viewer, ticket, generation)

    async def test_missing_or_replayed_heartbeat(self):
        await self.start('both')
        async def attempt(scenario):
            viewer = await self.client(scenario=scenario)
            await viewer.event('waiting')
            await self.host.event('request')
            started = worker.NOW()
            return viewer, started
        missing, first = await attempt('missing-heartbeat')
        replay, second = await attempt('old-heartbeat')
        self.assertEqual((await missing.event('end', 11))['reason'], 'failed')
        self.assertTrue(7.5 <= worker.NOW()-first < 10.5)
        self.assertEqual((await replay.event('end', 6))['reason'], 'failed')
        self.assertTrue(9.5 <= worker.NOW()-second < 12.5)
        await self.host.event('left')
        await self.host.event('left')

    async def test_tcp(self):
        await self.flow('tcp')

    async def test_quic(self):
        await self.flow('quic')

    async def test_revoke_while_opening_listener(self):
        for phase in ('certificate', 'bind', 'listen'):
            with self.subTest(phase=phase):
                marker = fixture.Gate()
                self.addCleanup(marker.close)
                host = worker.Host(dict(ip='10.2.16.1', prefix=24,
                                        **fixture.host_options(MEDIA, marker)))

                def issue(_):
                    if phase == 'certificate':
                        marker.byte[0] = 2
                    return None, None, '2' * 64

                tcp = Mock()
                if phase == 'bind':
                    tcp.bind.side_effect = lambda _: marker.byte.__setitem__(0, 2)
                if phase == 'listen':
                    tcp.listen.side_effect = lambda _: marker.byte.__setitem__(0, 2)
                sockets = Mock()
                sockets.socket.return_value = tcp
                with patch.object(worker, 'issue', issue), patch.object(worker, 'socket', sockets), \
                     patch.object(worker, 'udp_socket', side_effect=AssertionError('unexpected datagram socket')), \
                     patch.object(worker, 'emit') as emit:
                    self.assertEqual(await host.run(asyncio.Queue()), 'stopped')
                    emit.assert_not_called()
                if phase == 'certificate':
                    sockets.socket.assert_not_called()
                else:
                    tcp.close.assert_called_once()
                if phase != 'listen':
                    tcp.listen.assert_not_called()

    async def test_cancel_preparation_before_network(self):
        async with Process(loopback=True) as child:
            await child.send('prepare', version=2)
            await child.event('initialized')
            await self.quiet(child)
            await child.send('stop')
            self.assertEqual((await child.event('end'))['reason'], 'stopped')
            await asyncio.wait_for(child.proc.wait(), 2)

    async def test_quic_approval_arrives_on_media_first(self):
        await self.flow('quic', 'reorder')

    async def test_wire_quiet_until_consent(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol)
                target = SimpleNamespace(ip=LOOP, tcp=self.ports[0], udp=self.ports[1], alpn=worker.ALPN)
                interface = SimpleNamespace(ip=LOOP, check_route=lambda *_: None)
                async with worker.dial(interface, target, protocol, asyncio.Event()) as link:
                    await link.send(worker.control('hello'))
                    session = worker.unpack(await worker.receive(link.inputs[0]))
                    secret = self.key.split('-')[-1]
                    self.assertTrue(session['public'] + '-' + secret == self.key)
                    await link.send(worker.control('apply', room=session['room'], id=session['id'],
                                                   secret=secret, name='synthetic'))
                    request = await self.host.event('request')
                    await fixture.publish(self.host, IDR, PCM)
                    # Inspect each decrypted stream before the viewer parser:
                    # even a partial record or one byte of media must fail.
                    for reader in link.inputs.values():
                        with self.assertRaises(TimeoutError):
                            await asyncio.wait_for(reader.read(1), .1)
                    await self.host.send('allow', id=request['id'])
                    confirm = worker.unpack(await worker.receive(link.inputs[0]))
                    self.assertEqual(confirm['op'], 'confirm')
                    # Withdraw immediately. A late confirmation cannot carry over.
                self.assertEqual((await self.host.event('left'))['id'], request['id'])
                await self.host.send('stop')
                await self.host.event('end')

    async def stop_pair(self, first, second):
        await self.host.send('stop')
        for client in (first, second):
            self.assertEqual((await client.event('end'))['reason'], 'stopped')
        left = [(await self.host.event('left'))['id'] for _ in range(2)]
        self.assertNotEqual(*left)
        await self.host.event('end')
        await asyncio.wait_for(self.host.proc.wait(), 2)

    async def test_audio_during_video_recovery(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol)
                old, ticket = await self.apply(protocol)
                await self.approve(old, ticket)
                await fixture.publish(self.host, at(IDR, 0))
                self.assertEqual(await self.media(old), at(IDR, 0))
                recent, ticket = await self.apply(protocol)
                await self.approve(recent, ticket)
                packets = [at(PCM, i * 10000) for i in range(41, 49)]
                await fixture.publish(self.host, *packets)
                self.assertEqual([await self.media(old) for _ in packets], packets)
                await self.quiet(recent)
                await fixture.publish(self.host, IDR, at(PCM, 490000), PCM)
                self.assertCountEqual([await self.media(old) for _ in range(3)], [IDR, at(PCM, 490000), PCM])
                self.assertCountEqual([await self.media(recent), await self.media(recent)], [IDR, PCM])
                await self.quiet(recent)
                await self.stop_pair(old, recent)

    async def test_applied_after_key_and_crossing_audio(self):
        for protocol in ('tcp','quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol)
                a, first = await self.apply(protocol)
                await self.approve(a, first)
                await fixture.publish(self.host, at(IDR,0))
                self.assertEqual(await self.media(a), at(IDR,0))
                source, old = self.host.plan['generation'], self.host.capture
                b, second = await self.apply(protocol)
                await self.approve(b, second)
                self.assertEqual(self.host.plan['generation'], source)
                self.assertGreater(self.host.capture, old)
                # Native admission unit reaches the pipe before its applied
                # report. The existing viewer keeps both 3.50 and 3.51 s PCM.
                early = [at(IDR,3500000), at(PCM,3500000), at(PCM,3510000)]
                await self.host.write(*(fixture.encode_packet(p,source,1,capture=self.host.capture)
                                        for p in early))
                self.assertCountEqual([await self.media(a) for _ in early], early)
                await self.quiet(b)
                await self.host.write(fixture.applied(self.host,3500000),
                                       fixture.encode_packet(at(IDR,6000000),source,1,capture=old))
                await self.quiet(b)  # no replay and no late old origin
                key, crossing, clean = at(IDR,3516666), at(PCM,3520000), at(PCM,3530000)
                await self.host.write(fixture.encode_packet(key,source,1,capture=self.host.capture),
                                       fixture.encode_packet(crossing,source,1,floor=3516665),
                                       fixture.encode_packet(clean,source,1,floor=3516666))
                self.assertCountEqual([await self.media(a) for _ in range(3)], [key,crossing,clean])
                self.assertEqual([await self.media(b) for _ in range(2)], [key,clean])
                await self.quiet(b)
                await self.stop_pair(a,b)

    async def test_quic_recovers_lost_media(self):
        for scenario, count in [('one', 1), ('burst', 4)]:
            with self.subTest(scenario=scenario):
                await self.start('quic')
                affected = await self.client(scenario=scenario)
                await affected.event('waiting')
                await self.approve(affected, (await self.host.event('request'))['id'])
                normal, ticket = await self.apply('quic')
                await self.approve(normal, ticket)
                await fixture.publish(self.host, IDR)
                self.assertEqual(await self.media(affected), IDR)
                self.assertEqual(await self.media(normal), IDR)
                # No other payload is sent until both viewers return this
                # exact 32 KiB access unit, including bytes lost on one link.
                data = DELTA + bytes(range(256)) * 128
                at_start = asyncio.get_running_loop().time()
                await fixture.publish(self.host, data)

                async def checked(client):
                    if client is affected:
                        self.assertEqual((await client.event('lost_test_datagrams'))['count'], count)
                    self.assertEqual(await self.media(client), data)
                    return round(1000 * (asyncio.get_running_loop().time() - at_start), 2)
                good, recovered = await asyncio.gather(checked(normal), checked(affected))
                print(f'quic dropped={count} good_ms={good} recovered_ms={recovered}', flush=True)
                tail = [at(DELTA, 530000), at(PCM, 520000), at(PCM, 530000), at(IDR, 1000000)]
                await fixture.publish(self.host, *tail)
                for client in (normal, affected):
                    out = [await self.media(client) for _ in tail]
                    for audio in (False, True):
                        self.assertEqual([x for x in out if (x[:1] == b'A') == audio],
                                         [x for x in tail if (x[:1] == b'A') == audio])
                    await self.quiet(client)
                await self.stop_pair(normal, affected)

    async def test_short_ordered_pause(self):
        await self.start('tcp', 'pause')
        first, ticket = await self.apply('tcp')
        await self.approve(first, ticket)
        await fixture.publish(self.host, at(IDR, 0))
        self.assertEqual(await self.media(first), at(IDR, 0))
        normal, other = await self.apply('tcp')
        await self.approve(normal, other)
        await fixture.publish(self.host, IDR)
        self.assertEqual(await self.media(normal), IDR)
        self.assertEqual(await self.media(first), IDR)
        packets = [DELTA, at(PCM, 520000), at(DELTA, 530000), at(IDR, 1000000)]
        start = asyncio.get_running_loop().time()
        await fixture.publish(self.host, *packets)
        await self.host.event('paused')
        self.assertEqual([await self.media(normal) for _ in packets], packets)
        fast = asyncio.get_running_loop().time() - start
        await self.quiet(first)
        self.assertEqual([await self.media(first) for _ in packets], packets)
        slow = asyncio.get_running_loop().time() - start
        print(f'tcp pause good_ms={fast * 1000:.2f} recovered_ms={slow * 1000:.2f}', flush=True)
        self.assertGreaterEqual(slow, .34)
        await self.stop_pair(normal, first)

    async def test_slow_viewer_isolation(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol):
                await self.start(protocol, 'slow')
                slow, ticket = await self.apply(protocol)
                await self.approve(slow, ticket)
                # Both approvals precede the fault: a sole stalled recipient
                # correctly blocks other admissions after the first sample.
                fast, other = await self.apply(protocol)
                await self.approve(fast, other)
                await fixture.publish(self.host, at(IDR, 0))
                self.assertEqual(await self.media(fast), at(IDR, 0))
                await self.quiet(slow)
                burst = [at(DELTA, 510000 + i * 10000) for i in range(400)]
                await fixture.publish(self.host, IDR, *burst)
                self.assertEqual((await self.host.event('left'))['id'], ticket)
                self.assertEqual(await self.media(fast), IDR)
                for packet in burst:
                    self.assertEqual(await self.media(fast), packet)
                await fixture.publish(self.host, PCM)
                self.assertEqual(await self.media(fast), PCM)
                self.assertEqual((await slow.event('end'))['reason'], 'lost')
                again, fresh = await self.apply(protocol)
                self.assertNotEqual(ticket, fresh)
                await self.host.send('allow', id=ticket)
                await fixture.publish(self.host, at(IDR, 5000000))
                self.assertEqual(await self.media(fast), at(IDR, 5000000))
                await self.quiet(again)
                await self.approve(again, fresh)
                await fixture.publish(self.host, at(IDR, 5500000))
                for client in (fast, again):
                    self.assertEqual(await self.media(client), at(IDR, 5500000))
                await self.stop_pair(fast, again)

    async def test_stop_marker_bypasses_incomplete_stdin(self):
        for protocol in ('tcp', 'quic'):
            with self.subTest(protocol=protocol), tempfile.TemporaryDirectory() as folder:
                await self.start(protocol)
                marker = self.host.gate
                watching, ticket = await self.apply(protocol)
                await self.approve(watching, ticket)
                await fixture.publish(self.host, IDR)
                self.assertEqual(await self.media(watching), IDR)
                waiting, other = await self.apply(protocol)
                # The reader cannot parse this frame or an ordinary stop
                # behind it. Setting the stop byte must close both links.
                self.host.proc.stdin.write(worker.LENGTH.pack(worker.MAX_PACKET) + b'V')
                await self.host.proc.stdin.drain()
                marker.byte[0] = 2
                for client in (watching, waiting):
                    self.assertEqual((await client.event('end', 1))['reason'], 'stopped')
                self.assertCountEqual([(await self.host.event('left'))['id'] for _ in range(2)],
                                      [ticket, other])
                self.assertEqual((await self.host.event('end'))['reason'], 'stopped')
                await asyncio.wait_for(self.host.proc.wait(), 1)
                missing = await self.stack.enter_async_context(Process(loopback=True))
                await fixture.prepare(missing)
                await missing.send('host', **LOCAL, **fixture.host_options(MEDIA, marker))
                self.assertEqual((await missing.event('end'))['reason'], 'stopped')
                invalid = await self.stack.enter_async_context(Process(loopback=True))
                await fixture.prepare(invalid)
                values = fixture.host_options(MEDIA, marker)
                values['gate'] = str(Path(folder)/'missing')
                await invalid.send('host', **LOCAL, **values)
                self.assertEqual((await invalid.event('end'))['reason'], 'failed')

    async def test_parent_eof_does_not_forge_stop(self):
        await self.start('tcp')
        viewer, ticket = await self.apply('tcp')
        await self.approve(viewer, ticket)
        self.host.proc.stdin.close()
        self.assertEqual((await viewer.event('end'))['reason'], 'lost')
        await self.host.event('left')
        self.assertEqual((await self.host.event('end'))['reason'], 'lost')

    async def test_neighbor_unknown_and_changed(self):
        await self.start('both')
        for changed in (True, False):
            client = await self.client(scenario='once')
            await client.event('neighbor')
            await client.send('neighbor', resolved=False, changed=changed)
            if changed:
                self.assertEqual((await client.event('end'))['reason'], 'failed')
                await self.quiet(self.host)
            else:
                self.assertEqual((await client.event('waiting'))['protocol'], 'quic')
                self.assertEqual((await self.host.event('request'))['protocol'], 'quic')

    async def test_credential_identity_and_denial(self):
        await self.start('both')
        for idx, reason in ((-1, 'mismatch'), (-2, 'identity'), (-3, 'identity')):
            parts = self.key.split('-')
            parts[idx] = ('0' if parts[idx][0] != '0' else '1') + parts[idx][1:]
            client = await self.client('-'.join(parts))
            if reason == 'mismatch':
                await client.event('waiting')
            self.assertEqual((await client.event('end'))['reason'], reason)
            await self.quiet(self.host)
        valid, ticket = await self.apply('tcp')
        await self.host.send('deny', id=ticket)
        self.assertEqual((await valid.event('end'))['reason'], 'denied')
        await self.host.event('left')
        await self.quiet(self.host)

    async def test_expiry(self):
        await self.start('both', 'expire')
        valid, ticket = await self.apply('tcp')
        self.assertEqual((await valid.event('end'))['reason'], 'timeout')
        await self.host.event('left')
        await self.host.send('allow', id=ticket)
        await self.quiet(self.host)

    async def test_quic_fallback_and_seen(self):
        await self.start('both')
        silent = await self.client(scenario='silent')
        replied = await self.client(scenario='seen')
        await silent.event('neighbor')
        await silent.send('neighbor', resolved=True, changed=False)
        self.assertEqual((await silent.event('waiting'))['protocol'], 'quic')
        self.assertEqual((await self.host.event('request'))['protocol'], 'quic')
        self.assertEqual((await replied.event('end'))['reason'], 'failed')
        await self.quiet(self.host)


if __name__ == '__main__':
    unittest.main(verbosity=2)
