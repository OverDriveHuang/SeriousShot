"""Synthetic cast checks. No capture, audio devices or real input.

check --av-height 2160 --encoder ENCODE --decoder PIPE runs a local SSC2
replay. Fixed mode is six seconds of 60 Hz video and 10 ms pulse PCM.
Add --dynamic --seconds 16 --fps 30 --preference quality for mixed tones,
source changes, playback feedback and local mute. Use --size 1536x864
instead of --av-height for a non-standard dynamic selection.

Only host/join use the packaged worker. Both require --package --local
(IP/prefix) and --peer. Host needs --public and --encoder, join needs
--decoder. Dynamic join --listener both starts B at A's source PTS 3.5 s.
Add --slow to this pair to delay only B's decoder. A partial observation
prints both measured receipts and exits 3. Invalid data remains an error.
The old 720p fixture and opt-in window are local only.
--test-worker CastQuietJoin.exe is required with either --tcp-timeout for
a fixed viewer or the 16 s dynamic pair, or --hold-receipts for the 48 s
dynamic pair. These outbound trials never patch or start the packaged app.
"""
import argparse
import asyncio
from contextlib import asynccontextmanager
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

import av
from windows_cast_join import synthetic
import windows_cast_ssc2 as ssc2

worker, check = synthetic.worker, synthetic.check
FPS = 60
REPORT_BYTES = 256 * 1024
# Local decoder fixtures retain the original 9-byte header even if worker.MEDIA changes.
FIXTURE = struct.Struct('!cQ')


def describe(options):
    height = options.av_height or 720
    return dict(width=height * 16 // 9, height=height, bits=10 if options.color == 'pq' else 8,
                color=options.color, chroma=420, audio=bool(options.av_height))


class Chart:
    def __init__(self, options):
        self.media = describe(options)
        self.expected = options.seconds * FPS
        self.count = self.decoded = self.keys = 0
        self.digest = hashlib.sha256()
        self.decoder = av.CodecContext.create('hevc', 'r')
        self.decoder.thread_count = 1

    def verify(self, images):
        for picture in images:
            check((picture.width, picture.height) == (1280, 720) and picture.color_range == 1)
            check(picture.format.name == synthetic.format_for(self.media))
            expected = {'pq': (9, 16, 9), '709': (1, 13, 1), 'p3': (12, 13, 1)}
            check((picture.color_primaries, picture.color_trc, picture.colorspace)
                  == expected[self.media['color']])
            self.decoded += 1

    def add(self, packet):
        kind, pts = FIXTURE.unpack_from(packet)
        check(kind in (b'I', b'V') and (self.count or kind == b'I'))
        check(self.count < self.expected and pts == self.count * 1_000_000 // FPS)
        self.verify(self.decoder.decode(av.Packet(packet[FIXTURE.size:])))
        self.digest.update(packet)
        self.keys += kind == b'I'
        self.count += 1
        return pts

    def finish(self):
        self.verify(self.decoder.decode(None))
        check(self.count == self.decoded == self.expected)
        return dict(media=self.media, frames=self.count, decoded=self.decoded,
                    keys=self.keys, video_sha256=self.digest.hexdigest())


@asynccontextmanager
async def native(exe, *args, slow=False):
    env = os.environ.copy()
    env.pop('T99_CAST_TEST_SLOW', None)
    if slow:
        check(args[0] == '--dynamic' and args[-1] == 'B')
        env['T99_CAST_TEST_SLOW'] = '1'
    proc = await asyncio.create_subprocess_exec(
        exe.resolve(strict=True), *args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW, env=env,
        limit=ssc2.MAX_NATIVE_RECEIPT)
    try:
        yield proc
    finally:
        if proc.returncode is None:
            proc.kill()
            await proc.communicate()


@asynccontextmanager
async def window(options):
    async with native(options.viewer, options.color, '420', str(options.seconds), 'silent720') as viewer:
        ready = (await asyncio.wait_for(viewer.stdout.readline(), 5)).strip()
        if ready != b'READY':
            raise RuntimeError('Local viewer requires an active console session')

        async def display(packet):
            viewer.stdin.write(worker.frame(packet))
            await viewer.stdin.drain()

        stats = {}
        yield display, stats
        out, _ = await asyncio.wait_for(viewer.communicate(), 6)
        check(viewer.returncode == 0)
        stats.update(json.loads(out))
        check(stats['closed'] and stats['actual_pixel_match'] and not stats['has_audio'])
        check(stats['viewport_stable'] and stats['actual'] and stats['fit_restored'])
        check((stats['actual_physical_width'], stats['actual_physical_height']) == (1280, 720))


async def encode(options, deliver=None):
    chart = Chart(options)
    async with native(options.encoder, '--synthetic-pipe', options.color, str(options.seconds)) as proc:
        start = None
        for _ in range(chart.expected):
            packet = await asyncio.wait_for(worker.receive(proc.stdout, worker.MAX_PACKET), 8)
            pts = chart.add(packet)
            if deliver:
                if start is None:
                    start = time.monotonic()
                await asyncio.sleep(max(0, start + pts / 1_000_000 - time.monotonic()))
                await deliver(packet)
        extra, diagnostics = await asyncio.wait_for(proc.communicate(), 5)
        check(not extra and proc.returncode == 0)
        driver = re.search(rb'\b(NVENC|AMF|QSV)\b', diagnostics)
        check(driver is not None)
        return dict(encoder=driver[1].decode(), **chart.finish())


def pcm_record(number):
    pulse = synthetic.PULSE if number % 50 == 0 else synthetic.SILENCE
    return FIXTURE.pack(b'A', number * 10_000) + pulse


class AvReceipt:
    """Check both wire timelines independently, without opening audio devices."""
    def __init__(self, options, gop):
        self.media = describe(options)
        self.gop = gop
        self.frames = self.keys = self.pcm = self.size = 0
        self.video = hashlib.sha256()
        self.sound = hashlib.sha256()
        self.start = self.last = None
        self.max_lag = 0

    def add(self, packet):
        now = time.perf_counter()
        kind, pts = FIXTURE.unpack_from(packet)
        track = 'audio' if kind == b'A' else 'video'
        expected = self.pcm * 10_000 if kind == b'A' else self.frames * 1_000_000 // FPS
        if pts != expected:
            raise ValueError(f'AV gap on {track}: expected {expected} us, got {pts} us '
                             f'after {self.frames} video and {self.pcm} audio packets')
        if self.start is None:
            check(kind == b'I' and pts == 0)
            self.start = now
        if kind == b'A':
            check(self.pcm < 600 and packet == pcm_record(self.pcm))
            self.pcm += 1
            self.sound.update(packet)
        else:
            check(self.frames < 360)
            check(kind == (b'V' if self.frames % self.gop else b'I'))
            check(packet.startswith((b'\0\0\1', b'\0\0\0\1'), FIXTURE.size))
            self.video.update(packet)
            self.frames += 1
            self.keys += kind == b'I'
        self.size += len(packet)
        self.max_lag = max(self.max_lag, now - self.start - pts / 1_000_000)
        self.last = now

    def finish(self, *, protocol=None, queued_peak=0):
        span = self.last - self.start if self.start is not None else 0
        report = dict(media=self.media, video=self.frames, keys=self.keys, audio=self.pcm,
                      video_sha256=self.video.hexdigest(), audio_sha256=self.sound.hexdigest(),
                      bytes=self.size, media_span_ms=round(span * 1000, 1),
                      max_lag_ms=round(self.max_lag * 1000, 1))
        if (self.frames, self.pcm, self.keys) != (360, 600, 360 // self.gop):
            # A stopped session can end before all queued records arrive.
            # Report only synthetic track counters and validated prefix hashes.
            report.update(protocol=protocol, queued_peak=queued_peak,
                          last_video_us=(self.frames - 1) * 1_000_000 // FPS if self.frames else None,
                          last_audio_us=(self.pcm - 1) * 10_000 if self.pcm else None)
            raise ValueError('Incomplete AV at stop: ' + json.dumps(report))
        return report


async def av_source(options):
    # Merge native AUs and 10 ms PCM on a 300 Hz clock. Video wins every tie.
    async with native(options.encoder, '--synthetic-pipe', options.color, '6',
                      str(options.av_height)) as encoder:
        start = None
        for tick in range(1800):
            if tick % 5 and tick % 3:
                continue
            if tick % 5 == 0:
                try:
                    packet = await asyncio.wait_for(worker.receive(encoder.stdout, worker.MAX_PACKET), 8)
                except asyncio.IncompleteReadError as exc:
                    _, err = await asyncio.wait_for(encoder.communicate(), 3)
                    raise RuntimeError(f'Encoder stopped at tick {tick}, stderr bytes={len(err)}') from exc
                if start is None:
                    start = time.perf_counter()
            await asyncio.sleep(max(0, start + tick / 300 - time.perf_counter()))
            if tick % 5 == 0:
                yield packet
            if tick % 3 == 0:
                yield pcm_record(tick // 3)
        extra, err = await asyncio.wait_for(encoder.communicate(), 5)
        check(encoder.returncode == 0 and not extra and b'NVENC' in err)


async def av_trial(options, source, protocol=None):
    gop = FPS  # One independent picture per second on both SSC2 endpoints.
    receipt = AvReceipt(options, gop)
    if options.role == 'host':
        async for packet in source:
            receipt.add(packet)
        return receipt.finish(protocol=protocol)

    # Buffer only compressed records and PCM, with a hard memory limit. The
    # network reader never blocks on a slow frame from Media Foundation.
    async with native(options.decoder, options.color, '420', '6', '--av-height',
                      str(options.av_height), '--gop', str(gop)) as decoder:
        backlog = asyncio.Queue(maxsize=960)
        queued = peak = 0

        async def feed():
            nonlocal queued
            for _ in range(960):
                packet = await asyncio.wait_for(backlog.get(), 12)
                decoder.stdin.write(worker.frame(packet))
                await decoder.stdin.drain()
                queued -= len(packet)
            # Close as soon as all media arrived. Do not charge a remote
            # sender's post-roll / end notification to local decoding time.
            data, errors = await asyncio.wait_for(decoder.communicate(), 40)
            if decoder.returncode or errors:
                raise RuntimeError(f'Native decoder exit={decoder.returncode}, stderr bytes={len(errors)}')
            return json.loads(data), time.perf_counter()

        async with asyncio.TaskGroup() as tasks:
            done = tasks.create_task(feed())
            async for packet in source:
                receipt.add(packet)
                queued += len(packet)
                check(queued <= 128 * 1024 * 1024)
                peak = max(peak, queued)
                backlog.put_nowait(packet)
            report = receipt.finish(protocol=protocol, queued_peak=peak)
        stats, finished = done.result()
        same = ('video', 'audio', 'keys', 'video_sha256', 'audio_sha256')
        timing = ('elapsed_ms', 'last_output_ms', 'last_output_lag_ms')
        check(set(stats) == {*same, *timing, 'decoded'})
        for field in same:
            check(stats[field] == report[field])
        check(all(type(stats[key]) in (float, int) and math.isfinite(stats[key]) for key in timing))
        check(stats['decoded'] == report['video'])
        return dict(**report, native=stats, queued_peak=peak,
                    finish_after_input_ms=round((finished - receipt.last) * 1000, 1))


async def run(options):
    if options.av_height:
        if options.legacy_pipe:
            return await av_trial(options, av_source(options))
        return await ssc2.run(options, describe(options), native, av_trial)
    if options.role == 'check':
        return await encode(options)
    check(options.role == 'local')
    async with window(options) as (display, stats):
        result = await encode(options, display)
    return dict(viewer=stats, **result)


def report_text(report, tty):
    # Bound the actual JSON line including its platform newline, not the
    # number of observations. Never trim per-second evidence to fit.
    if tty:
        text = json.dumps(report, indent=2, allow_nan=False).replace('_sha256": ', '_sha256":\n  ')
        if len((text + '\n').replace('\n', os.linesep).encode('utf-8')) <= REPORT_BYTES:
            return text
    text = json.dumps(report, separators=(',', ':'), allow_nan=False)
    ssc2.require(len((text + os.linesep).encode('utf-8')) <= REPORT_BYTES,
                 'synthetic receipt exceeds 256 KiB')
    return text


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('role', choices=['check', 'local', 'host', 'join'])
    parser.add_argument('--color', choices=['pq', '709', 'p3'], default='pq')
    parser.add_argument('--seconds', type=int)
    parser.add_argument('--dynamic', action='store_true')
    fault = parser.add_mutually_exclusive_group()
    fault.add_argument('--slow', action='store_true', help='delay B only in dynamic check B or join both')
    fault.add_argument('--tcp-timeout', action='store_true')
    fault.add_argument('--hold-receipts', action='store_true')
    parser.add_argument('--size', choices=['1536x864'])
    parser.add_argument('--fps', type=int, choices=[30, 60], default=60)
    parser.add_argument('--preference', choices=['smooth', 'quality'], default='smooth')
    parser.add_argument('--listener', choices=['A', 'B', 'both'], default='A')
    parser.add_argument('--legacy-pipe', action='store_true', help='local fixed 9-byte AV fixture only')
    parser.add_argument('--encoder', type=Path)
    parser.add_argument('--decoder', type=Path)
    parser.add_argument('--av-height', type=int, choices=[1080, 2160])
    parser.add_argument('--viewer', type=Path)
    parser.add_argument('--show-muted-chart', action='store_true')
    parser.add_argument('--package', type=Path)
    parser.add_argument('--test-worker', type=Path, metavar='CastQuietJoin.exe')
    parser.add_argument('--local')
    parser.add_argument('--peer')
    parser.add_argument('--public')
    opts = parser.parse_args()
    if bool(opts.test_worker) != (opts.tcp_timeout or opts.hold_receipts):
        parser.error('--test-worker must accompany exactly one isolated outbound trial')
    if opts.hold_receipts and not (opts.role == 'join' and opts.dynamic and
                                   opts.listener == 'both' and opts.seconds == 48):
        parser.error('--hold-receipts requires join --dynamic --listener both --seconds 48')
    if opts.tcp_timeout and not (opts.role == 'join' and
            ((not opts.dynamic and opts.listener == 'A') or
             (opts.dynamic and opts.listener == 'both' and opts.seconds == 16))):
        parser.error('--tcp-timeout requires fixed join or join --dynamic --listener both --seconds 16')
    if opts.slow and not (opts.dynamic and (opts.role, opts.listener) in
                          (('check', 'B'), ('join', 'both'))):
        parser.error('--slow requires --dynamic and either check --listener B or join --listener both')
    if opts.size:
        if not opts.dynamic or opts.av_height:
            parser.error('--size requires --dynamic instead of --av-height')
        opts.av_height = 864
    if opts.seconds is None:
        opts.seconds = 16 if opts.dynamic else 6
    if opts.role != 'join' and not opts.encoder:
        parser.error('encoder required')
    if opts.legacy_pipe and (opts.role != 'check' or opts.dynamic or not opts.av_height):
        parser.error('--legacy-pipe is only for fixed check --av-height')
    if opts.listener != 'A' and (not opts.dynamic or opts.role == 'host' or
                                (opts.listener == 'both' and opts.role != 'join')):
        parser.error('choose A or B for dynamic check, A/B/both for dynamic join')
    if opts.av_height:
        if opts.role == 'local' or opts.viewer or opts.show_muted_chart:
            parser.error('AV checks are headless only')
        if opts.seconds not in (range(16, 181) if opts.dynamic else (6,)) or opts.color not in ('pq', '709'):
            parser.error('use 6 seconds (16 to 180 for dynamic) and pq or 709')
        if opts.role != 'host' and not opts.decoder:
            parser.error('native --decoder required for AV verification')
    elif opts.dynamic or opts.role in ('host', 'join') or opts.seconds not in range(4, 9):
        parser.error('specify --av-height 1080 or 2160, or --size 1536x864 for dynamic')
    elif opts.role == 'local' and not (opts.viewer and opts.show_muted_chart):
        parser.error('viewer and --show-muted-chart required')
    if not opts.dynamic and (opts.fps != FPS or opts.preference != 'smooth'):
        parser.error('custom fps and preference require --dynamic')
    if opts.role in ('host', 'join') and not (opts.local and opts.peer and opts.package):
        parser.error('local, peer and package required')
    if opts.role == 'host' and not opts.public:
        parser.error('public key required')
    async with asyncio.timeout(360 + max(0, opts.seconds - 16)):
        report = await run(opts)
    incomplete = ((opts.slow and opts.role == 'join' and not ssc2.slow_pair_complete(report))
                  or (opts.tcp_timeout and opts.dynamic and not ssc2.timeout_pair_complete(report))
                  or (opts.hold_receipts and not ssc2.hold_pair_complete(report)))
    print(report_text(report, sys.stdout.isatty()), flush=True)
    if incomplete:
        print('Incomplete observations. See both measured receipts.', file=sys.stderr)
        raise SystemExit(3)


if __name__ == '__main__':
    asyncio.run(main())
