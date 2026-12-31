"""Memory-only tests for the opt-in outbound adapter. No sockets or devices."""
import asyncio
from contextlib import asynccontextmanager, AsyncExitStack, redirect_stdout, redirect_stderr
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import secrets
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import windows_cast_quiet as quiet
import windows_cast_chart as chart
import windows_cast_ssc2 as s
from windows_cast_ssc2_verify import picture, run_offline as run

w = s.synthetic.worker
IP, PEER = '192.168.35.1', '192.168.35.2'
MEDIA = dict(width=1920, height=1080, chroma=420, bits=10, color='pq', audio=True)


def target():
    return w.Invite(PEER, 40000, 40001, MEDIA, secrets.token_hex(16),
                    secrets.token_hex(32), secrets.token_hex(32))


class Quiet(unittest.TestCase):
    def test_final_timeline(self):
        track = dict(states=[('approved', 1), ('paused', 2), ('resumed', 3)],
                     last_video_us=47_966_666, last_audio_us=47_990_000)
        item = dict(generation=3, pauses=1, resumes=1, last_pts_us=47_966_666, audio_pts_us=47_990_000)
        s.verify_final_timeline(item, track)
        for field in item:
            with self.subTest(field=field), self.assertRaises(ValueError):
                s.verify_final_timeline(dict(item, **{field: 0}), track)

    def test_fixed_both_directions(self):
        # The old Mac fixture requested two IDRs per second. SSC2 uses one.
        async def source(gop):
            for n in range(360):
                key = n % gop == 0
                yield chart.FIXTURE.pack(b'I' if key else b'V', n * 1_000_000 // 60) + (
                    picture(32, 33, 34, 19) if key else picture(1))
                for m in range((n * 5 + 2) // 3, ((n + 1) * 5 + 2) // 3):
                    yield chart.pcm_record(m)

        async def trial():
            opts = SimpleNamespace(role='host', color='pq', av_height=2160, decoder=None)
            sent = await chart.av_trial(opts, source(60))
            self.assertEqual((sent['video'], sent['audio'], sent['keys']), (360, 600, 6))
            @asynccontextmanager
            async def native(_, *args):
                self.assertEqual(args[-2:], ('--gop', '60'))
                data = []
                async def drain():
                    pass
                async def finish():
                    self.assertEqual(len(data), 960)
                    stats = {key: sent[key] for key in ('video', 'audio', 'keys', 'video_sha256', 'audio_sha256')}
                    stats.update(decoded=360, elapsed_ms=6000, last_output_ms=6000, last_output_lag_ms=1)
                    return s.wire(stats), b''
                yield SimpleNamespace(returncode=0, communicate=finish,
                                      stdin=SimpleNamespace(write=data.append, drain=drain))
            with patch.object(chart, 'native', native):
                opts.role = 'join'
                result = await chart.av_trial(opts, source(60))
                self.assertEqual(result['keys'], sent['keys'])
                with self.assertRaises(ExceptionGroup) as failure:
                    await chart.av_trial(opts, source(30))
                self.assertIsNotNone(failure.exception.subgroup(ValueError))
        run(trial())

    def test_hold_requires_both_recoveries(self):
        def viewer(who):
            def row(ms, gen, pts):
                return [ms, gen, pts, pts, pts, 0, 0, 0]
            rows = [row(1000, 1, 11_000_000), row(1250, 1, 11_250_000),
                    row(3200, 1, 13_200_000), row(37_000, 3, 47_000_000),
                    row(37_500, 3, 47_500_000)]
            tone = dict(s=47, windows=1, hz440=2000, hz880=2000, frames=2400)
            played = dict(tone, copied=2400, samples=4800)
            return dict(listener=who, native=dict(pauses=1, resumes=1, generation=3, selected_pts_us=47_700_000,
                                                   input=[tone], played=[played]),
                        ssc2=dict(states=[('approved', 1), ('paused', 2), ('resumed', 3)],
                                  audio_spans=[dict(generation=3, end_frame=48 * 48000)],
                                  last_video_us=47_950_000, last_audio_us=47_990_000),
                        feedback_ms_generation_rx_dec_sel_pending_resyncs_late=rows)
        report = {who: viewer(who) for who in 'AB'}
        self.assertTrue(s.hold_pair_complete(report))
        for who in 'AB':
            for field, value in (('states', [('approved', 1)]), ('audio_spans', []),
                                 ('last_video_us', 12_900_000), ('last_audio_us', 12_900_000)):
                with patch.dict(report[who]['ssc2'], {field: value}):
                    self.assertFalse(s.hold_pair_complete(report))
            rows = report[who]['feedback_ms_generation_rx_dec_sel_pending_resyncs_late']
            for index in (2, 3, 4):
                saved = rows.pop(index)
                self.assertFalse(s.hold_pair_complete(report))
                rows.insert(index, saved)
            for lane in ('input', 'played'):
                meter = report[who]['native'][lane][0]
                for field, value in (('s', 12), ('windows', 0), ('hz440', 499), ('hz880', 499)):
                    with patch.dict(meter, {field: value}):
                        self.assertFalse(s.hold_pair_complete(report))
            meter = report[who]['native']['played'][0]
            with patch.dict(meter, copied=0):
                self.assertFalse(s.hold_pair_complete(report))
            with patch.dict(meter, frames=0, copied=0, windows=0, hz440=0, hz880=0):
                self.assertFalse(s.hold_pair_complete(report))

    def test_cli_isolation(self):
        common = ['--decoder', __file__, '--av-height', '1080', '--local', 'unused',
                  '--peer', 'unused', '--package', 'unused', '--encoder', __file__, '--public', 'unused']
        pair = ['--dynamic', '--listener', 'both', '--seconds', '48']
        exe = ['--test-worker', 'CastQuietJoin.exe']
        hold = ['--hold-receipts']
        timeout = ['--tcp-timeout']
        fallback = pair[:-1] + ['16'] + timeout + exe
        for role, options, valid in (
                ('join', [], True), ('join', timeout + exe, True), ('join', pair + hold + exe, True),
                ('join', fallback, True), ('join', fallback + ['--slow'], False),
                ('join', fallback + hold, False), ('join', pair[:-1] + ['17'] + timeout + exe, False),
                ('join', ['--dynamic', '--seconds', '16'] + timeout + exe, False),
                ('join', fallback + ['--listener', 'B'], False), ('host', fallback, False),
                ('join', exe, False), ('join', timeout, False), ('join', pair + hold, False),
                ('join', pair + timeout + exe, False), ('join', hold + exe, False),
                ('join', pair[:-1] + ['47'] + hold + exe, False),
                ('join', pair + hold + exe + ['--slow'], False),
                ('join', pair + hold + exe + timeout, False),
                ('host', timeout + exe, False), ('check', timeout + exe, False),
                ('host', pair + hold + exe, False)):
            with (self.subTest(role=role, args=options),
                  patch.object(sys, 'argv', [__file__, role] + common + options),
                  patch.object(chart, 'run', return_value={}) as trial,
                  patch.object(s, 'hold_pair_complete', return_value=True),
                  patch.object(s, 'timeout_pair_complete', return_value=True),
                  redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO())):
                if valid:
                    run(chart.main())
                    trial.assert_awaited_once()
                else:
                    with self.assertRaises(SystemExit) as caught:
                        run(chart.main())
                    self.assertEqual(caught.exception.code, 2)
                    trial.assert_not_awaited()

    def test_dynamic_fallback_pair(self):
        from windows_cast_slow_verify import Decoder, Worker

        async def trial(first, fault=''):
            workers, checks, decoders = {}, [], {}
            now = 10.

            def monotonic():
                nonlocal now
                now += .125
                return now

            class Outbound(Worker):
                async def send(self, op, **fields):
                    nonlocal now
                    if op == 'prepare':
                        return await super().send(op, **fields)
                    put = self.inbox.put_nowait
                    if op == 'join':
                        if self.who == 'B':
                            s.require(decoders['A'].track.last_video == s.LATE_US)
                        self.session = fields['session']
                        now += .25 if self.who == 'B' and fault == 'early' else w.ATTEMPT
                        return put(s.wire(dict(op='neighbor')))
                    s.require(op == 'neighbor' and fields == dict(changed=False, resolved=False))
                    protocol = 'tcp' if self.who == 'B' and fault == 'tcp' else 'quic'
                    put(s.wire(dict(op='waiting', protocol=protocol)))
                    put(s.wire(dict(op='approved', protocol=protocol, media=MEDIA, generation=1,
                                    revision=1, pts=0, enabled=True, suspended=False)))
                    if self.who == 'A':
                        self.seconds(1, 4)
                        put(s.HEADER.pack(b'V', s.LATE_US, 1, 0) + picture(1))
                    else:
                        workers['A'].seconds(4, 13)
                        put(s.HEADER.pack(b'I', first, 1, 0) + picture(32, 33, 34, 19))
                        self.seconds(7, 13)

                def seconds(self, start, stop):
                    put = self.inbox.put_nowait
                    for sec in range(start, stop):
                        pts = sec * 1_000_000
                        if self.who == 'A' or pts > first:
                            put(s.HEADER.pack(b'I', pts, 1, 0) + picture(32, 33, 34, 19))
                        if sec in (7, 8):
                            put(s.HEADER.pack(b'V', pts + 500_000, 1, 0) + picture(1))
                        else:
                            for step in range(5):
                                put(s.HEADER.pack(b'A', pts + 150000 + step * 10000, 1, 1) + bytes(1920))

            class Playback(Decoder):
                def receipt(self):
                    obj = super().receipt()
                    if self.who == 'B':
                        obj['first_pts_us'] = first
                    return obj

            def outbound(*_):
                who = 'B' if workers else 'A'
                workers[who] = Outbound(who, False, False)
                return workers[who]

            @asynccontextmanager
            async def native(_, cmd, *args, slow=False):
                self.assertFalse(slow)
                if cmd == '--dynamic':
                    who = args[-1]
                    decoders[who] = Playback(who, {}, None)
                    yield decoders[who]
                    return
                self.assertEqual(args[:3], (IP, PEER, '24'))
                checks.append(cmd)
                if cmd == '--route-index':
                    result = dict(index=len(checks))
                else:
                    self.assertEqual((cmd, args[3]), ('--neighbor', str(len(checks) - 1)))
                    result = dict(changed=False, resolved=False)
                async def reply():
                    return s.wire(result), b''
                yield SimpleNamespace(returncode=0, communicate=reply)

            argv = [__file__, 'join', '--dynamic', '--listener', 'both', '--seconds', '16', '--tcp-timeout',
                    '--test-worker', 'unused', '--decoder', 'unused', '--av-height', '1080',
                    '--local', IP + '/24', '--peer', PEER, '--package', 'unused']
            out, err, code = io.StringIO(), io.StringIO(), 0
            invite = target().text()
            with (patch.object(sys, 'argv', argv), patch.object(s, 'time', SimpleNamespace(monotonic=monotonic)),
                  patch.object(s.synthetic.seal, 'receive', return_value=invite), patch.object(chart, 'native', native),
                  patch.object(quiet, 'process', outbound), patch.object(s, 'embedded', side_effect=AssertionError),
                  redirect_stdout(out), redirect_stderr(err)):
                try:
                    await chart.main()
                except SystemExit as exc:
                    code = exc.code
            self.assertEqual(checks, ['--route-index', '--neighbor'] * 2)
            self.assertEqual(bool(err.getvalue()), code == 3)
            return code, json.loads(s.synthetic.seal.receipt_line(out.getvalue().encode(), invite))

        code, report = run(trial(6_960_000))
        self.assertEqual(code, 0)
        self.assertEqual([report[who]['protocol'] for who in 'AB'], ['quic', 'quic'])
        self.assertFalse(s.audio_contract(report['B']['native'], 'B'))
        self.assertTrue(s.timeout_pair_complete(report))
        b = report['B']
        buckets = b['ssc2']['per_second_video_count_bytes_audio_count_bytes']
        for second in ('7', '8'):
            with patch.dict(buckets, {second: [0, 0, 0, 0]}):
                self.assertFalse(s.timeout_pair_complete(report))
            with patch.dict(buckets, {second: [1, 128, 1, 1945]}), self.assertRaises(ValueError):
                s.timeout_pair_complete(report)
        with patch.dict(b, feedback_ms_generation_rx_dec_sel_pending_resyncs_late=[]):
            self.assertFalse(s.timeout_pair_complete(report))
        crossing = dict(first_frame=7 * 48000 - 479, end_frame=7 * 48000 + 1)
        with patch.dict(b['ssc2'], audio_spans=[crossing]), self.assertRaises(ValueError):
            s.timeout_pair_complete(report)
        full = dict(first_frame=6900 * 48, end_frame=6950 * 48)
        with (patch.dict(b['native'], first_pts_us=6_900_000),
              patch.dict(b['ssc2'], audio_spans=[full]), self.assertRaises(ValueError)):
            s.timeout_pair_complete(report)
        with patch.dict(report['A']['native'], mute_at=-1, unmute_at=-1):
            self.assertFalse(s.timeout_pair_complete(report))
        code, late = run(trial(7_000_000))
        self.assertEqual(code, 3)
        self.assertEqual(late['B']['native']['first_pts_us'], 7_000_000)
        self.assertEqual(late['A']['worker_exit'], 0)
        for fault in ('early', 'tcp'):
            with self.assertRaises(ExceptionGroup) as failure:
                run(trial(6_960_000, fault))
            self.assertIsNotNone(failure.exception.subgroup(ValueError))

    def test_verified_hold(self):
        # Load the exact LF worker and receipt adapter into a fresh module
        # for each viewer. Advance only the receipt timer, never a socket.
        root = Path(__file__).resolve().parent
        def load(path, name):
            spec = importlib.util.spec_from_file_location(name, path)
            module = importlib.util.module_from_spec(spec)
            with patch.dict(sys.modules, {name: module}):
                spec.loader.exec_module(module)
            return module

        async def trial(module, adapter):
            invite = target()
            opts = dict(version=2, ip=IP, prefix=24, session=secrets.token_hex(16),
                        invite=invite.text(), name='synthetic')
            dial, apply = module.dial, module.Viewer.apply
            quiet.install(module, IP, 24, PEER, adapter.install)
            self.assertIs(module.dial, dial)
            with self.assertRaises(ValueError):
                module.Host(opts)
            with self.assertRaises(ValueError):
                module.Viewer(dict(opts, ip=PEER))
            for invalid in (False, 0, '', object()):
                with self.assertRaises(ValueError):
                    module.Viewer(opts, video=invalid)
            with patch.object(module, 'ViewerPipe', return_value=None):
                viewer = module.Viewer(opts, video=None)
            self.assertIs(type(viewer).apply, apply)
            events = []
            viewer.post = lambda *args, **kw: events.append((args, kw))
            loop = asyncio.get_running_loop()
            viewer.approved = True
            for pts, now, total in ((12_999_999, 1, 1), (13_000_000, 2, 1),
                                    (13_010_000, 16.99, 1), (13_020_000, 17, 2),
                                    (13_030_000, 17.1, 3)):
                viewer.last_video = pts
                viewer.receipts[module.VIDEO] = 1
                viewer.received[module.VIDEO] += 100
                with patch.object(loop, 'time', return_value=now):
                    viewer.flush()
                self.assertEqual(len(events), total)
                if total == 1 and pts >= 13_000_000:
                    self.assertEqual(viewer.delayed.when(), 17)
            self.assertEqual([entry[1]['bytes'] for entry in events], [100, 400, 500])
            self.assertIsNone(viewer.delayed)

        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / 'network_worker.py'
            hold = Path(tmp) / 'hold_receipts.py'
            script.write_bytes(quiet.verified_lf(root.parent / 'src/cast/worker.py', quiet.WORKER_SHA))
            hold.write_bytes(quiet.verified_lf(root / 'cast/hold_receipts.py', quiet.HOLD_SHA))
            adapter = load(hold, 'hold_receipts')
            for _ in range(2):
                run(trial(load(script, 'network_worker'), adapter))
            script.write_bytes(script.read_bytes() + b'# stale')
            with self.assertRaises(ValueError):
                quiet.verified_lf(script, quiet.WORKER_SHA)
            with self.assertRaises(ValueError):
                adapter.install(SimpleNamespace(__file__=script))

    def test_real_deadline_and_identity(self):
        async def trial():
            invite = target()
            choices, events, messages = [], [], []

            @asynccontextmanager
            async def original(interface, remote, kind, seen):
                self.assertEqual(remote.text() == invite.text(), True)
                choices.append(kind)
                stream = asyncio.StreamReader()
                stream.feed_data(w.frame(w.control('session', public=invite.public,
                    room=invite.room, id=secrets.token_hex(16))))

                async def send(data):
                    messages.append(w.unpack(data)['op'])
                yield SimpleNamespace(kind=kind, local=(IP, 5555), peer=(PEER, invite.udp),
                                      fingerprint=lambda: invite.pin, inputs=[stream], send=send)

            def emit(op, **kwargs):
                events.append(op)
                if op == 'neighbor':
                    viewer.neighbor.set_result(dict(changed=False, resolved=False))

            opts = dict(version=2, ip=IP, prefix=24, session=secrets.token_hex(16),
                        invite=invite.text(), name='synthetic')
            with (patch.multiple(w, dial=original, Host=w.Host, Viewer=w.Viewer,
                                 ViewerPipe=lambda: SimpleNamespace(emit=emit)),
                  patch.object(w.Interface, 'check_route') as route):
                quiet.install(w, IP, 24, PEER)
                with self.assertRaises(ValueError):
                    w.Host(opts)
                with self.assertRaises(ValueError):
                    w.Viewer(dict(opts, name='unexpected'))
                viewer = w.Viewer(opts)
                start = time.monotonic()
                async with AsyncExitStack() as stack:
                    viewer.link = await viewer.connect(stack)
                    elapsed = time.monotonic() - start
                    self.assertGreaterEqual(elapsed, w.ATTEMPT - .05)
                    self.assertLess(elapsed, w.ATTEMPT + 1)
                    print('injected first attempt ms', round(elapsed * 1000, 1))
                    route.assert_called_once_with(PEER, invite.tcp)
                    self.assertEqual(choices, ['quic'])
                    self.assertEqual(events, ['neighbor'])
                    real = viewer.link
                    for different in (dict(fingerprint=lambda: 'x' * 64),
                                      dict(peer=(IP, invite.udp)), dict(local=(PEER, 5555))):
                        viewer.link = SimpleNamespace(**(vars(real) | different))
                        with self.assertRaises(w.IdentityError):
                            await viewer.apply()
                    self.assertFalse(messages)
                    viewer.link = real
                    await viewer.apply()
                    self.assertEqual(messages, ['hello', 'apply'])
                    self.assertEqual(events, ['neighbor', 'waiting'])
        run(trial())

    def test_unicast_routes(self):
        for local, peer in ((IP + '/24', PEER), (IP + '/24', '100.64.0.8'),
                            ('169.254.10.1/16', '169.254.10.2'), ('203.0.113.2/24', '198.51.100.8'),
                            ('192.0.2.0/31', '192.0.2.1'), ('192.0.2.5/32', '203.0.113.8')):
            with self.subTest(local=local, peer=peer):
                ip, prefix = local.split('/')
                self.assertEqual(s.local_network(SimpleNamespace(local=local, peer=peer)),
                                 dict(ip=ip, prefix=int(prefix)))
        for peer in (IP, '192.168.35.0', '192.168.35.255', '0.1.2.3', '127.0.0.1',
                     '224.0.0.1', '240.1.2.3', '255.255.255.255', '::1', 'example.org'):
            with self.subTest(peer=peer), self.assertRaises(ValueError):
                s.local_network(SimpleNamespace(local=IP + '/24', peer=peer))
        for local in ('192.168.35.0/24', '192.168.35.255/24', '127.0.0.1/32', IP + '/0'):
            with self.subTest(local=local), self.assertRaises(ValueError):
                s.local_network(SimpleNamespace(local=local, peer=PEER))

    def test_original_and_injected_application(self):
        async def scenario(events, *, status=(False, True), elapsed=3.1, quiet=True):
            sent = []
            async def read(_):
                return s.wire(events.pop(0))
            async def send(op, **kwargs):
                sent.append(op)
            @asynccontextmanager
            async def native(_, cmd, ip, peer, prefix, pin):
                self.assertEqual((cmd, ip, peer, prefix, pin), ('--neighbor', IP, PEER, '24', '5'))
                async def reply():
                    return s.wire(dict(changed=status[0], resolved=status[1])), b''
                yield SimpleNamespace(returncode=0, communicate=reply)
            asked = events[0]['op'] == 'neighbor'
            result = await s.await_application(SimpleNamespace(peer=PEER, decoder=None, tcp_timeout=quiet), native,
                dict(ip=IP, prefix=24), SimpleNamespace(read=read, send=send), time.monotonic()-elapsed, 5)
            self.assertEqual(sent, ['neighbor'] if asked else [])
            return result

        ask = dict(op='neighbor')
        tcp, quic = (dict(op='waiting', protocol=p) for p in ('tcp', 'quic'))
        self.assertEqual(run(scenario([tcp], quiet=False)), 'tcp')
        self.assertEqual(run(scenario([ask, quic])), 'quic')
        self.assertEqual(run(scenario([ask, quic], status=(False, False))), 'quic')
        self.assertEqual(run(scenario([ask, tcp], status=(False, False), quiet=False)), 'tcp')
        for items, options in (([quic], {}), ([ask, tcp], {}), ([ask, ask], {}),
                               ([ask], dict(elapsed=.2)), ([ask], dict(status=(False, 0))),
                               ([ask], dict(status=(True, False))), ([ask], dict(status=(True, False), quiet=False))):
            with self.assertRaises(ValueError):
                run(scenario(items, **options))

    def test_exit_and_digest_scope(self):
        def check(generation):
            sender = s.Timeline()
            sender.change(dict(op='approved', generation=generation, revision=1,
                               enabled=True, suspended=False, pts=0))
            hashes = []
            for kind, payload in ((b'I', picture(32, 33, 34, 19)), (b'A', bytes(1920))):
                packet = s.HEADER.pack(kind, 0, generation, int(kind == b'A')) + payload
                sender.add(packet)
                hashes.append(hashlib.sha256(packet[:9] + packet[25:]).hexdigest())
            report = dict(keys=1, video_sha256=hashes[0], audio_sha256=hashes[1], ssc2=sender.report())
            proc = SimpleNamespace(proc=SimpleNamespace(returncode=0, stdout=SimpleNamespace(at_eof=lambda: True)))
            with patch.object(proc.proc.stdout, 'at_eof', return_value=False), self.assertRaises(ValueError):
                s.finished(proc, report, False, 'tcp')
            for rc in (None, 1, False):
                with self.assertRaises(ValueError):
                    s.finished(SimpleNamespace(proc=SimpleNamespace(returncode=rc)), report, False, 'tcp')
            with self.assertRaises(ValueError):
                s.finished(proc, dict(report, keys=0), False, 'tcp')
            return s.finished(proc, report, False, 'quic')
        a, b = check(2), check(1)
        for key in ('audio_sha256', 'video_sha256'):
            self.assertEqual(a[key], b[key])
            self.assertNotEqual(a['ssc2'][key], b['ssc2'][key])
        self.assertEqual((a['keys'], a['protocol'], a['worker_exit']), (1, 'quic', 0))


if __name__ == '__main__':
    def forbid(event, _):
        if event.startswith('socket.') or event == 'subprocess.Popen':
            raise AssertionError('offline test attempted real IO')
    sys.addaudithook(forbid)
    unittest.main()
