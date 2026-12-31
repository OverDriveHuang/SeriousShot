"""Offline SSC2 slow-pair tests. Both child processes are memory fixtures."""
import asyncio
from functools import wraps
from contextlib import redirect_stderr, redirect_stdout
import io
import itertools
import json
import os
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import windows_cast_chart as chart
import windows_cast_ssc2 as ssc2
from windows_cast_quiet_verify import run
from windows_cast_ssc2_verify import picture


MEDIA = dict(width=1920, height=1080, bits=10, chroma=420, color='pq', audio=True)
SLOW = 'T99_CAST_TEST_SLOW'
PAIR = ['join', '--dynamic', '--listener', 'both', '--av-height', '1080', '--slow',
        '--decoder', __file__, '--local', '192.168.35.1/24', '--peer', '192.168.35.2',
        '--package', 'unused']


class Worker:
    """Require prepare, join and the relayed final observation before ending."""
    def __init__(self, who, pause, missing):
        self.who, self.pause = who, pause
        self.missing = missing
        self.inbox = asyncio.Queue()
        self.feedback = []

    async def __aenter__(self):
        self.proc = self
        self.stdout = asyncio.StreamReader()
        self.returncode = None
        return self

    async def __aexit__(self, *_):
        self.stdout.feed_eof()
        self.returncode = 0

    async def send(self, op, **message):
        put = self.inbox.put_nowait
        if op == 'prepare' and message == {'version': 2}:
            return put(ssc2.wire(dict(op='initialized', version=2)))
        ssc2.require(op == 'join' and message['version'] == 2 and message['name'] == 'synthetic')
        self.session = message['session']
        put(ssc2.wire(dict(op='waiting', protocol='tcp')))
        mix = dict(enabled=True, revision=1, pts=0)
        put(ssc2.wire(dict(op='approved', media=MEDIA, protocol='tcp', generation=1,
                           suspended=False, **mix)))
        generation = 1
        for s in range(1 if self.who == 'A' else 4, 13):
            if self.pause and s == 6:
                put(ssc2.wire(dict(op='paused', generation=2, reason='decoder')))
                put(ssc2.wire(dict(op='resumed', generation=3, **mix)))
                generation = 3
                continue
            put(ssc2.HEADER.pack(b'I', s*1000000, generation, 0) + picture(32, 33, 34, 19))
            if s not in (7, 8):
                for i in range(5):
                    pts = s * 1000000 + 150000 + i * 10000
                    put(ssc2.HEADER.pack(b'A', pts, generation, 1) + bytes(1920))
            if s in (9, 10):
                pts = 9500000 if s == 9 else 10250000
                put(ssc2.HEADER.pack(b'V', pts, generation, 0) + picture(1))
        if self.missing:
            put(ssc2.wire(dict(op='end', reason='stopped')))

    async def read(self, _):
        return await asyncio.wait_for(self.inbox.get(), 2)

    async def write(self, data):
        message = ssc2.control(data)
        ssc2.require(message.pop('session') == self.session and message.pop('seq') == len(self.feedback) + 1)
        self.feedback.append(message)
        if message['received_pts_us'] == 12000000:
            self.inbox.put_nowait(ssc2.wire(dict(op='end', reason='stopped')))


class Decoder:
    """Stand in for the two native pipes, including their measured counters."""
    def __init__(self, who, env, fault):
        self.who, self.delay, self.fault = who, env.get(SLOW), fault
        self.stdin, self.stdout, self.returncode = self, asyncio.StreamReader(), 0
        self.track = ssc2.Timeline(True)
        self.progress = []

    def write(self, frame):
        data = frame[4:]
        ssc2.require(int.from_bytes(frame[:4], 'big') == len(data))
        if data.startswith(b'{'):
            op = ssc2.control(data)
            if op['op'] == 'end':
                line = json.dumps(self.receipt(), separators=(',', ':')).encode()
                if self.fault in ('max_receipt', 'large_receipt'):
                    line = line.ljust(ssc2.MAX_NATIVE_RECEIPT - int(self.fault == 'max_receipt'))
                self.stdout.feed_data(line + b'\n')
            else:
                self.track.change(op)
            return
        pts = self.track.add(data)
        if data[:1] == b'A' or self.fault == 'missing' or (self.fault == 'single' and pts < 12000000):
            return
        selected = pts
        if self.delay and 9500000 <= pts < 10250000:
            selected = 9000000
        if self.fault == 'a_slow' and pts == 6000000:
            selected = 5000000
        if self.fault == 'a_stall' and pts == 10000000:
            selected = 9500000
        if self.fault == 'b_slow' and 7000000 <= pts < 9500000:
            selected = 6000000
        if self.fault == 'b_stall' and 10250000 <= pts < 12000000:
            selected = 9500000
        if self.fault == 'stale' and pts == 12000000:
            selected = 11000000
        progress = dict(op='playback', generation=self.track.generation,
                        received_pts_us=pts, decoded_pts_us=pts,
                        selected_pts_us=selected, pending=0, resyncs=0)
        self.progress.append(progress)
        line = ssc2.wire(progress)
        if self.fault == 'large_feedback':
            line = line.ljust(16384)
        self.stdout.feed_data(line + b'\n')

    async def drain(self):
        # Let the feedback task run before injecting a later generation.
        await asyncio.sleep(0)

    async def communicate(self):
        return b'', b''

    def receipt(self):
        early = self.who == 'A'
        delay = self.delay == '1'
        rows = [dict(s=s, frames=2400, peak=4096, quiet=0, quiet_peak=0, windows=1,
                     hz440=4096 if s >= 3 else 0, hz880=0 if s in (5, 6) else 4096)
                for s, sample in self.track.seconds.items() if sample[2]]
        totals = self.track.report()
        played = [dict(r, copied=r['frames'], samples=r['frames'])
                  for r in rows if not early or r['s'] not in range(2, 10)]
        basic = {k: totals[k] for k in ('video', 'keys', 'audio', 'audio_frames',
                                        'video_sha256', 'audio_sha256')}
        result = dict(op='receipt', listener=self.who, generation=self.track.generation,
                      decoded=self.track.frames, selected=len(self.progress), drained=0, stale_outputs=0,
                      first_pts_us=1000000 if early else 4000000, last_pts_us=self.track.last_video,
                      decoded_pts_us=12000000, selected_pts_us=12000000, audio_pts_us=self.track.last_audio,
                      peak_pending=1, late=0, mix_events=0, pauses=int(self.track.generation > 1),
                      resumes=int(self.track.generation > 1), mute_at=2000000 if early else -1,
                      unmute_at=10150000 if early else -1, muted_input=int(early), muted_copies=0,
                      copied=sum(r['copied'] for r in played), starts=1,
                      unequal_input=0, unequal_output=0, resyncs=0, stale_group=0,
                      slow_frames=10 if delay else 0, stall_ms=650 if delay else 0,
                      stall_at_us=9500000 if delay else -1, slow_idr_us=-1, slow_selected_us=-1,
                      stall_idr_us=-1, stall_selected_us=-1, slow_next_us=7000000 if delay else -1,
                      stall_next_us=10250000 if delay else -1, max_gap_ms=0, last_late_ms=0,
                      slow_zero_ms=0, stall_zero_ms=0, input=rows, played=played, **basic)
        if self.fault == 'digest':
            result['video_sha256'] = '0' * 64
        elif self.fault == 'tone':
            rows[-1]['hz880'] = 0
        elif self.fault == 'video_unmute':
            result['unmute_at'] = 10000000
        elif self.fault == 'recovery':
            result['slow_next_us'] = -1
        elif self.fault in ('unexpected', 'one_delay'):
            result['slow_frames'] = 1
        return result


def memory_loop(case):
    @wraps(case)
    def test(self):
        run(case(self))
    return test


class SlowPair(unittest.TestCase):
    def test_full_pair_receipt_cap(self):
        rows = [dict(s=s, frames=48000, peak=4096, quiet=2880, quiet_peak=0, windows=16,
                     hz440=2048, hz880=2048) for s in range(180)]
        output = [dict(r, copied=48000, samples=48000) for r in rows]
        output += [dict(s=s, frames=0, peak=0, quiet=0, quiet_peak=0, windows=0,
                        hz440=0, hz880=0, copied=0, samples=480) for s in (180, 181)]
        native = dict(input=rows, played=output)
        line = chart.report_text(native, False).encode() + b'\n'
        self.assertTrue(16384 < len(line) < ssc2.MAX_NATIVE_RECEIPT)
        trace = [[ms, 1, ms*1000, ms*1000, ms*1000, 15, 0, 0] for ms in range(0, 180000, 250)]
        seconds = {str(s): 'd'*64 for s in range(180)}
        counts = {s: [60, 800000, 100, 194500] for s in seconds}
        track = dict(video_seconds_sha256=seconds, audio_seconds_sha256=seconds,
                     per_second_video_count_bytes_audio_count_bytes=counts)
        viewer = dict(native=native, ssc2=track, feedback_ms_generation_rx_dec_sel_pending_resyncs_late=trace)
        report = dict(A=viewer, B=viewer)
        for tty in (False, True):
            text = chart.report_text(report, tty)
            self.assertEqual(json.loads(text), report)
            self.assertLessEqual(len(text.encode()) + len(os.linesep), 256*1024)
        # Test the actual byte boundary including the final platform newline.
        n = 256*1024 - len(os.linesep) - len('{"s":""}')
        self.assertEqual(len(chart.report_text(dict(s='x'*n), False)) + len(os.linesep), 256*1024)
        for tty in (False, True):
            with self.assertRaisesRegex(ValueError, '256 KiB'):
                chart.report_text(dict(s='x'*(n+1)), tty)

    async def trial(self, fault=None, pause=False, args=PAIR):
        workers, decoders = {}, {}
        def embedded(_):
            who = 'B' if workers else 'A'
            workers[who] = Worker(who, pause and who == 'B', fault == 'missing' and who == 'B')
            return lambda: workers[who]

        async def spawn(_, *command, env, **kwargs):
            self.assertEqual(kwargs['limit'], ssc2.MAX_NATIVE_RECEIPT)
            if command[0] == '--route-index':
                self.assertEqual(command[1:], ('192.168.35.1', '192.168.35.2', '24'))
                async def reply():
                    return ssc2.wire(dict(index=5)), b''
                return SimpleNamespace(returncode=0, communicate=reply)
            who = command[-1]
            self.assertEqual(command, ('--dynamic', '1920', '1080', 'pq', who))
            target = 'A' if fault in ('unexpected', 'a_slow', 'a_stall', 'video_unmute') else 'B'
            error = fault if who == target else None
            decoders[who] = Decoder(who, env, error)
            return decoders[who]

        invite = chart.worker.Invite('192.168.35.2', 1234, 1235, MEDIA, 'a'*32, 'b'*64, 'c'*64)
        out, err = io.StringIO(), io.StringIO()
        # Advance only the fixture's feedback clock, not asyncio's deadlines.
        clock = SimpleNamespace(monotonic=itertools.count(10., .125).__next__)
        with (patch.object(sys, 'argv', [__file__, *args]), patch.dict(os.environ, {SLOW: '1'}),
              patch.object(ssc2, 'time', clock),
              patch.object(ssc2.synthetic.seal, 'receive', return_value=invite.text()),
              patch.object(ssc2, 'embedded', embedded), patch.object(asyncio, 'create_subprocess_exec', spawn),
              redirect_stdout(out), redirect_stderr(err)):
            code = 0
            try:
                await chart.main()
            except SystemExit as exc:
                code = exc.code
        self.assertEqual(set(decoders), {'A', 'B'})
        self.assertIsNone(decoders['A'].delay)
        self.assertEqual(decoders['B'].delay, '1' if '--slow' in args else None)
        for who, proc in decoders.items():
            self.assertEqual(workers[who].feedback, proc.progress)
        self.assertEqual(bool(err.getvalue()), code == 3)
        data = json.loads(ssc2.synthetic.seal.receipt_line(out.getvalue().encode(), invite.text()))
        return code, data

    @memory_loop
    async def test_b_only_and_ordinary_pair(self):
        self.assertEqual((await self.trial())[0], 0)
        self.assertEqual((await self.trial(args=[a for a in PAIR if a != '--slow']))[0], 0)

    @memory_loop
    async def test_native_line_limits(self):
        self.assertEqual((await self.trial('max_receipt'))[0], 0)
        for fault in ('large_receipt', 'large_feedback'):
            with self.subTest(fault=fault), self.assertRaises(ExceptionGroup) as caught:
                await self.trial(fault)
            self.assertIsNotNone(caught.exception.subgroup(ValueError))

    @memory_loop
    async def test_partial_preserves_both_receipts(self):
        code, data = await self.trial(pause=True)
        self.assertEqual(code, 3)
        self.assertEqual(data['A']['native']['pauses'], 0)
        self.assertEqual(data['B']['native']['resumes'], 1)
        self.assertNotIn('6', data['B']['ssc2']['audio_seconds_sha256'])
        self.assertEqual((await self.trial('recovery'))[0], 3)

    @memory_loop
    async def test_inadequate_progress_is_partial(self):
        for fault in ('missing', 'single', 'one_delay', 'a_slow', 'a_stall', 'b_slow', 'b_stall', 'stale'):
            with self.subTest(fault=fault):
                code, data = await self.trial(fault)
                self.assertEqual(code, 3)
                self.assertEqual(set(data), {'A', 'B'})

    def test_pressure_window_requires_fresh_selection_in_same_generation(self):
        def progress(ms, generation, selected):
            rx = selected + 250000
            return [ms, generation, rx, rx, selected, 0, 0, 0]

        first = progress(0, 1, 9500000)
        for ms, generation, selected, expected in (
                (250, 1, 9750000, True), (1000, 1, 10000000, True),
                (250, 2, 9750000, False), (1001, 1, 10000000, False),
                (250, 1, 10150000, False), (250, 1, 9500000, False)):
            rows = [first, progress(ms, generation, selected)]
            self.assertEqual(ssc2._advancing(rows, 9500000, 10150000), expected)

    @memory_loop
    async def test_corruption_never_becomes_partial(self):
        with self.assertRaisesRegex(ValueError, 'unexpected hz880'):
            await self.trial('tone', pause=True)
        for fault, reason in (('digest', 'native SSC2 mismatch'), ('unexpected', 'unexpected test injection'),
                              ('video_unmute', 'unmute does not match first eligible PCM')):
            with self.subTest(fault=fault):
                with self.assertRaises(ExceptionGroup) as caught:
                    await self.trial(fault, pause=True)
                self.assertIsNotNone(caught.exception.subgroup(
                    lambda e: isinstance(e, ValueError) and reason in str(e)))

    @memory_loop
    async def test_cli(self):
        for role, who, dynamic, accepted in (
                ('check', 'B', True, True), ('check', 'A', True, False), ('check', 'both', True, False),
                ('join', 'A', True, False), ('join', 'B', True, False), ('join', 'both', False, False),
                ('host', 'A', True, False), ('local', 'B', True, False)):
            args = [__file__, role, '--listener', who, '--av-height', '1080', '--slow',
                    '--encoder', __file__, '--decoder', __file__, '--local', 'unused',
                    '--peer', 'unused', '--package', 'unused', '--public', 'unused']
            if dynamic:
                args.append('--dynamic')
            with (self.subTest(role=role, who=who, dynamic=dynamic), patch.object(sys, 'argv', args),
                  patch.object(chart, 'run', return_value={}) as run,
                  redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO())):
                if accepted:
                    await chart.main()
                    run.assert_awaited_once()
                else:
                    with self.assertRaises(SystemExit) as caught:
                        await chart.main()
                    self.assertEqual(caught.exception.code, 2)
                    run.assert_not_awaited()


if __name__ == '__main__':
    def forbid(event, _):
        if event.startswith('socket.') or event == 'subprocess.Popen':
            raise AssertionError('offline test attempted real IO')
    sys.addaudithook(forbid)
    unittest.main()
