"""Check synthetic.py receipts with the Windows product decoder in parallel.

Offline: python -B tests/windows_cast_pipe.py NATIVE_EXE --color pq --chroma 420
To attach to an existing synthetic test, enter the install(synthetic, exe, seconds)
context before calling synthetic.main(). No control messages enter the decoder.
"""
import argparse
from contextlib import contextmanager, ExitStack
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import threading


@contextmanager
def install(synthetic, exe, seconds):
    executable = str(Path(exe).resolve(strict=True))
    original = synthetic.Receipt
    if not 1 <= seconds <= 3600:
        raise ValueError('expected 1 to 3600 seconds')

    with ExitStack() as resources:
        class NativeReceipt(original):
            def __init__(self, media, decode):
                super().__init__(media, decode)
                self.pipe = None
                if not decode:
                    return
                synthetic.check(media['width'] == 320 and media['height'] == 180 and media['audio'])
                synthetic.check(media['color'] in ('pq', 'p3', '709') and media['chroma'] in (420, 444))
                synthetic.check(media['bits'] == (10 if media['color'] == 'pq' else 8))
                self.pixels = hashlib.sha256()
                self.pipe = resources.enter_context(subprocess.Popen(
                    [executable, media['color'], str(media['chroma']), str(seconds)],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW))
                resources.callback(self.pipe.kill)
                self.limit = threading.Timer(seconds * 2 + 30, self.pipe.kill)
                self.limit.daemon = True
                resources.callback(self.limit.cancel)
                self.limit.start()

            def verify(self, frame):
                super().verify(frame)
                synthetic.check(frame.color_range == 1)
                for plane in frame.planes:
                    data = memoryview(plane).cast('B')
                    row = plane.width * (2 if self.media['bits'] == 10 else 1)
                    synthetic.check(plane.line_size >= row)
                    if plane.line_size == row:
                        self.pixels.update(data[:plane.height * row])
                    else:
                        for y in range(plane.height):
                            start = y * plane.line_size
                            self.pixels.update(data[start:start + row])

            def add(self, packet):
                super().add(packet)
                if self.pipe is not None:
                    self.pipe.stdin.write(synthetic.worker.frame(packet))
                    self.pipe.stdin.flush()

            def finish(self):
                result = super().finish()
                if self.pipe is not None:
                    stdout, _ = self.pipe.communicate(timeout=15)
                    self.limit.cancel()
                    if self.pipe.returncode:
                        raise RuntimeError(f'Windows decoder exited with {self.pipe.returncode}')
                    native = json.loads(stdout)
                    expected = dict(result, pixels_sha256=self.pixels.hexdigest())
                    for key in ('video', 'audio', 'decoded', 'video_sha256', 'audio_sha256', 'pixels_sha256'):
                        if expected[key] != native[key]:
                            raise ValueError(f'Windows synthetic receipt mismatch for {key}')
                    result['windows_mft'] = native
                return result

        synthetic.Receipt = NativeReceipt
        try:
            yield
        finally:
            synthetic.Receipt = original


def source_4k(encoder):
    source = subprocess.run([str(encoder.resolve(strict=True)), '--synthetic-pipe', 'pq', '6', '2160'],
                            timeout=45, capture_output=True, check=True,
                            creationflags=subprocess.CREATE_NO_WINDOW)
    if b'NVENC' not in source.stderr:
        raise RuntimeError('Expected NVENC PQ 2160p input')
    return source.stdout


def pixels_4k(exe, encoder):
    """Verify the visible P010 bytes against FFmpeg separately from timed playback."""
    from fractions import Fraction
    import av
    import numpy as np

    source = source_4k(encoder)
    native = json.loads(subprocess.run(
        [str(exe.resolve(strict=True)), '--pixels-4k'], input=source, stdout=subprocess.PIPE,
        timeout=180, creationflags=subprocess.CREATE_NO_WINDOW, check=True).stdout)
    decoder = av.CodecContext.create('hevc', 'r')
    decoder.thread_count = 3
    p010 = np.empty((3240, 3840), dtype='<u2')
    video, pixels = hashlib.sha256(), hashlib.sha256()
    offset = decoded = 0
    for index in range(361):
        packet = None
        if index < 360:
            size = int.from_bytes(source[offset:offset + 4], 'big')
            record = source[offset + 4:offset + 4 + size]
            offset += size + 4
            video.update(record)
            packet = av.Packet(record[9:])
            packet.pts = packet.dts = index
            packet.time_base = Fraction(1, 60)
        for frame in decoder.decode(packet):
            if ((frame.width, frame.height, frame.format.name, frame.pts) != (3840, 2160, 'yuv420p10le', decoded)
                    or (frame.color_primaries, frame.color_trc, frame.colorspace, frame.color_range) != (9, 16, 9, 1)):
                raise ValueError('Unexpected 4K reference format or timestamp')
            for plane, target in zip(frame.planes, (p010[:2160], p010[2160:, ::2], p010[2160:, 1::2]), strict=True):
                samples = np.ndarray(target.shape, dtype='<u2', buffer=plane, strides=(plane.line_size, 2))
                np.left_shift(samples, 6, out=target)
            pixels.update(memoryview(p010).cast('B'))
            decoded += 1
    if offset != len(source) or decoded != 360 or native != dict(
            decoded=decoded, video_sha256=video.hexdigest(), p010_sha256=pixels.hexdigest()):
        raise ValueError('4K decoder payload, frame count or P010 mismatch')
    print(json.dumps(native))


def check_realtime_4k(rows):
    """Opt-in local acceptance budgets, not playback or network thresholds."""
    if [r['mode'] for r in rows] != ['natural', '33ms_floor_2s_to_6s']:
        raise RuntimeError('Expected one natural and one throttled replay')
    r = rows[0]
    # The MFT may hold up to two pictures for drain. They do not count as
    # real-time outputs. Check the tail separately from gaps between frames.
    if not (r['input'] == r['mft_inputs'] == 720 and
            718 <= r['accepted'] == r['live_outputs'] <= 720 and
            r['late_discard'] == r['idr_resumes'] == 0 and
            11950 <= r['last_pts_ms'] < 12000 and
            0 < r['max_gap_ms'] <= 150 and 0 <= r['cutoff_after_last_ms'] <= 150 and
            0 <= r['tail_age_ms'] <= 325 and r['tail_age_ms'] <= r['max_age_ms'] <= 400):
        raise RuntimeError('Natural 4K replay fell outside the real-time budget')


def wall_clock(exe, encoder, require_realtime=False):
    """Generate exactly one six-second GOP sequence and replay it in memory."""
    proc = subprocess.run([str(exe.resolve(strict=True)), '--wall-4k'], input=source_4k(encoder),
                          stdout=subprocess.PIPE, timeout=60, creationflags=subprocess.CREATE_NO_WINDOW,
                          check=True)
    rows = [json.loads(line) for line in proc.stdout.splitlines()]
    print(json.dumps(rows, indent=2))
    if len(rows) != 2 or rows[0]['video_sha256'] != rows[1]['video_sha256']:
        raise RuntimeError('Expected two replays of the same video')
    for row in rows:
        if (row['input'] != 720 or row['marker_matches'] != row['mft_inputs']
                or row['audio_frames'] != 576000 or row['audio_missing'] or row['audio_repeats']
                or row['internal_silence'] or row['clock_changes']):
            raise RuntimeError('Marker, clock or audio continuity failure in ' + row['mode'])
    if require_realtime:
        check_realtime_4k(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('exe', type=Path)
    parser.add_argument('--color', choices=['pq', 'p3', '709'], default='pq')
    parser.add_argument('--chroma', type=int, choices=[420, 444], default=420)
    parser.add_argument('--seconds', type=int, default=2)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--wall-4k-encoder', type=Path,
                       help='NVENC test executable for offline 12s wall-clock runs at 2160p60 PQ')
    modes.add_argument('--pixels-4k-encoder', type=Path,
                       help='Compare all 360 P010 pictures with PyAV and NumPy using the NVENC test executable')
    parser.add_argument('--require-realtime-4k', action='store_true',
                        help='Apply frame, gap and tail budgets to the natural --wall-4k-encoder run only')
    parser.add_argument('--recovery', action='store_true',
                        help='8s virtual playout cases, HEVC 420, tagged in-memory PCM')
    parser.add_argument('--require-continuity', action='store_true',
                        help='also fail on a PCM discontinuity or persistent extra video lag')
    args = parser.parse_args()
    if args.require_realtime_4k and not args.wall_4k_encoder:
        parser.error('--require-realtime-4k needs --wall-4k-encoder')
    if args.require_continuity and not args.recovery:
        parser.error('--require-continuity needs --recovery')
    if args.wall_4k_encoder or args.pixels_4k_encoder:
        if args.recovery or args.color != 'pq' or args.chroma != 420 or args.seconds != 2:
            parser.error('4K tests use a fixed 6s NVENC input and their own timing')
        if args.pixels_4k_encoder:
            return pixels_4k(args.exe, args.pixels_4k_encoder)
        return wall_clock(args.exe, args.wall_4k_encoder, args.require_realtime_4k)
    sys.path.insert(0, str(Path(__file__).resolve().parent / 'cast'))
    import synthetic

    media = dict(synthetic.MEDIA, color=args.color, bits=10 if args.color == 'pq' else 8,
                 chroma=args.chroma)
    if args.recovery:
        if args.chroma != 420 or args.seconds != 2:
            parser.error('recovery repeats a 2s HEVC 420 chart four times')
        chart = b''.join(synthetic.worker.frame(au) for au in synthetic.source(media))
        proc = subprocess.run([str(args.exe.resolve(strict=True)), '--recovery', args.color],
                              input=chart, stdout=subprocess.PIPE, timeout=60,
                              creationflags=subprocess.CREATE_NO_WINDOW, check=True)
        results = json.loads(proc.stdout)
        print(json.dumps(dict(color=args.color, recovery=results), indent=2))
        if args.require_continuity:
            # The native checks bound unavoidable silence when audio itself
            # was unavailable. All other cases require every sample in order.
            failed = [r['case'] for r in results
                      if (not r['audio_interrupted'] and (r['missing_samples'] or r['silent_ms']))
                      or r['repeated_samples'] or r['tail_age_ms'] > 267 or r['catch_up_ms'] < 0]
            if failed:
                raise SystemExit('continuity failure in ' + ', '.join(failed))
        return
    with install(synthetic, args.exe, args.seconds):
        frames = synthetic.source(media)
        receipt = synthetic.Receipt(media, True)
        for packet in synthetic.samples(frames, args.seconds):
            receipt.add(packet)
        result = receipt.finish()
        print(json.dumps(dict(media=media, windows_mft=result['windows_mft'])))


if __name__ == '__main__':
    main()
