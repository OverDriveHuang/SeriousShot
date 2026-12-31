"""Send a generated 60 Hz HEVC chart + 10 ms PCM packets. No screen or audio I/O.

On the viewer: python -B synthetic.py join --local A/PREFIX --peer B
On the host:   python -B synthetic.py host --local B/PREFIX --peer A --public PUBLIC
Give the viewer the SEALED value via stdin. Compare the two per-track digests.
Run "python -B synthetic.py loop" for isolated transport + decode verification.
Only test processes import PyAV. Never pass a live product invitation to this tool.
"""
import argparse
import asyncio
from fractions import Fraction
import hashlib
import ipaddress
import json
import struct
import time

import fixture
import seal
from fixture import LOOP, MEDIA, Process, worker

WAIT = 180
FPS = 60
CYCLE = FPS * 2
MARKER = 1200
PULSE = struct.pack('<hh', MARKER, -MARKER) * 480
SILENCE = bytes(1920)


def check(condition):
    if not condition:
        raise ValueError('unexpected synthetic data')


def format_for(media):
    return 'yuv' + str(media['chroma']) + ('p10le' if media['bits'] == 10 else 'p')


def encoder(media):
    import av
    codec = av.CodecContext.create('libx265', 'w')
    codec.width, codec.height = media['width'], media['height']
    codec.pix_fmt = format_for(media)
    codec.time_base = Fraction(1, FPS)
    codec.framerate = FPS
    color = {'pq': 'colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc',
             'p3': 'colorprim=smpte432:transfer=iec61966-2-1:colormatrix=bt709',
             '709': 'colorprim=bt709:transfer=iec61966-2-1:colormatrix=bt709'}[media['color']]
    codec.options = dict(preset='ultrafast', tune='zerolatency', **{'x265-params':
        f'{color}:log-level=error:frame-threads=1:pools=none:scenecut=0:open-gop=0:'
        'keyint=30:min-keyint=30:repeat-headers=1:bframes=0:crf=15'})
    return codec


def source(media):
    import av
    codec = encoder(media)
    scale = 4 if media['bits'] == 10 else 1
    fmt = '<H' if scale == 4 else 'B'
    frames = []
    for index in range(CYCLE):
        picture = av.VideoFrame(codec.width, codec.height, codec.pix_fmt)
        picture.pts = index
        # First second moves, second second is stationary. A binary index in
        # the top band survives lossy coding and proves decode and frame order.
        marker = min(index, FPS)
        for plane_number, plane in enumerate(picture.planes):
            if not plane_number:
                row = b''.join(struct.pack(fmt, scale * (220 if (marker >> bit) & 1 else 32))
                               * 40 for bit in range(8))
                bars = b''.join(struct.pack(fmt, scale * (36 + ((x - marker * 4) % 320) // 2))
                                for x in range(plane.width))
                data = row.ljust(plane.line_size, b'\0') * 40
                data += bars.ljust(plane.line_size, b'\0') * (plane.height - 40)
            else:
                row = b''.join(struct.pack(fmt, scale * (96 + j * 8)) * (plane.width // 8)
                               for j in range(8))
                data = row.ljust(plane.line_size, b'\0') * plane.height
            plane.update(data)
        packets = codec.encode(picture)
        check(len(packets) == 1 and packets[0].is_keyframe == (index % 30 == 0))
        frames.append(bytes(packets[0]))
    check(not codec.encode(None))
    return frames


def samples(frames, seconds):
    for tick in range(seconds * 300):
        pts = tick * 1000000 // 300
        if tick % 5 == 0:
            number = tick // 5 % CYCLE
            yield worker.MEDIA.pack(b'V' if number % 30 else b'I', pts) + frames[number]
        if tick % 3 == 0:
            yield worker.MEDIA.pack(b'A', pts) + (PULSE if tick % 150 == 0 else SILENCE)


class Receipt:
    def __init__(self, media, decode):
        self.media = media
        if decode:
            import av
        self.decoder = av.CodecContext.create('hevc', 'r') if decode else None
        if self.decoder:
            self.decoder.thread_count = 1
        self.video, self.audio = 0, 0
        self.image = hashlib.sha256()
        self.sound = hashlib.sha256()
        self.decoded = 0
        self.last = None
        self.intervals = []

    def verify(self, frame):
        check(frame.width == self.media['width'] and frame.height == self.media['height']
              and frame.format.name == format_for(self.media))
        colors = {'pq': (9, 16, 9), 'p3': (12, 13, 1), '709': (1, 13, 1)}
        check((frame.color_primaries, frame.color_trc, frame.colorspace) == colors[self.media['color']])
        luma = frame.planes[0]
        word = 2 if self.media['bits'] == 10 else 1
        buf = memoryview(luma)
        value = 0
        for bit in range(8):
            pos = 20 * luma.line_size + (bit * 40 + 20) * word
            sample = int.from_bytes(buf[pos:pos + word], 'little')
            value |= (sample > (512 if word == 2 else 128)) << bit
        check(value == min(self.decoded % CYCLE, FPS))
        self.decoded += 1

    def add(self, packet):
        kind, pts = worker.MEDIA.unpack_from(packet)
        data = packet[worker.MEDIA.size:]
        if kind == b'A':
            check(pts == self.audio * 10000 and data == (PULSE if self.audio % 50 == 0 else SILENCE))
            self.audio += 1
            self.sound.update(packet)
        else:
            check(pts == self.video * 1000000 // FPS and kind == (b'V' if self.video % 30 else b'I'))
            self.video += 1
            now = time.perf_counter()
            if self.last is not None:
                self.intervals.append((now - self.last) * 1000)
            self.last = now
            self.image.update(packet)
            if self.decoder:
                import av
                for frame in self.decoder.decode(av.Packet(data)):
                    self.verify(frame)

    def finish(self):
        if self.decoder:
            for frame in self.decoder.decode(None):
                self.verify(frame)
            check(self.decoded == self.video)
        check(self.video > 0 and self.video % FPS == 0 and self.audio == self.video // FPS * 100)
        return dict(video=self.video, audio=self.audio, decoded=self.decoded,
                    video_sha256=self.image.hexdigest(), audio_sha256=self.sound.hexdigest(),
                    p95_ms=round(sorted(self.intervals)[int(.95 * len(self.intervals))], 3))


async def host(process, local, peer, opts, deliver):
    media = dict(MEDIA, color=opts.color, bits=10 if opts.color == 'pq' else 8, chroma=opts.chroma)
    worker.checked_media(media, True)
    frames = source(media)
    receipt = Receipt(media, False)
    invite = await fixture.start_host(process, local, media)
    await fixture.mix(process, 1, 0, True)
    deliver(invite)
    request = await process.event('request', WAIT)
    check(request['ip'] == peer and request['name'] == 'synthetic')
    check(opts.protocol == 'both' or opts.protocol == request['protocol'])
    await fixture.joined(process, request['id'])
    start = time.perf_counter()
    for packet in samples(frames, opts.seconds):
        _, pts = worker.MEDIA.unpack_from(packet)
        await asyncio.sleep(max(0, start + pts / 1000000 - time.perf_counter()))
        await fixture.publish(process, packet)
        receipt.add(packet)
    await asyncio.sleep(.75)
    await process.send('stop')
    await process.event('left')
    check((await process.event('end'))['reason'] == 'stopped')
    return dict(role='host', protocol=request['protocol'], **receipt.finish())


async def join(process, local, peer, invite):
    if peer != LOOP:
        target = worker.Invite.parse(invite)
        check(target.ip == peer)
    start = time.perf_counter()
    await fixture.join(process, local, 'synthetic', invite)
    event = worker.unpack(await process.read())
    if event['op'] == 'neighbor':
        if peer == LOOP:
            check(local['ip'] == LOOP)
        else:
            worker.Interface(**local).check_route(peer, target.udp or target.tcp)
        await process.send('neighbor', resolved=False, changed=False)
        event = worker.unpack(await process.read())
    check(event['op'] == 'waiting')
    waiting = time.perf_counter()
    approved = await process.event('approved', 50)
    accepted = time.perf_counter()
    dynamic = 'SSC2-' in invite
    if dynamic:
        check(approved['enabled'] and not approved['suspended'])
    receipt = Receipt(approved['media'], True)
    first = None
    seq = 0
    while True:
        packet = await process.read()
        if packet[:1] == b'{':
            check(worker.unpack(packet) == dict(op='end', reason='stopped'))
            break
        if first is None and packet[:1] == b'I':
            first = time.perf_counter()
        if dynamic:
            packet = fixture.read_packet(packet, approved['generation'], approved['revision'])
        receipt.add(packet)
        if dynamic and packet[:1] != b'A' and receipt.video % 15 == 0:
            seq += 1
            _, pts = worker.MEDIA.unpack_from(packet)
            # This receiver selects every decoded frame for content validation.
            decoded = (receipt.decoded-1)*1000000//FPS if receipt.decoded else -1
            await process.send('playback', session=process.session, seq=seq,
                               generation=approved['generation'], received_pts_us=pts,
                               decoded_pts_us=decoded, selected_pts_us=decoded,
                               pending=receipt.video-receipt.decoded, resyncs=0)
    return dict(role='join', protocol=event['protocol'], media=approved['media'],
                setup_ms=round((waiting - start) * 1000, 3),
                first_idr_ms=round((first - accepted) * 1000, 3), **receipt.finish())


async def run(opts):
    if opts.role == 'loop':
        local = dict(ip=LOOP, prefix=8)
        invite = asyncio.get_running_loop().create_future()
        async with Process(opts.protocol, True) as sender, Process(loopback=True) as viewer:
            task = asyncio.create_task(host(sender, local, LOOP, opts, invite.set_result))
            try:
                remote = await join(viewer, local, LOOP, await asyncio.wait_for(invite, 8))
                source_result = await task
                for key in ('video_sha256', 'audio_sha256', 'protocol'):
                    check(remote[key] == source_result[key])
                return remote
            finally:
                await worker.cancel(task)
    net = ipaddress.IPv4Interface(opts.local)
    local = dict(ip=str(net.ip), prefix=net.network.prefixlen)
    worker.Interface(**local).check_route(opts.peer, 65535)
    if opts.role == 'host':
        deliver = seal.sender(opts.public)
        async with Process(opts.protocol) as sender:
            return await host(sender, local, opts.peer, opts, deliver)
    invite = seal.receive()
    async with Process() as viewer:
        return await join(viewer, local, opts.peer, invite)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('role', choices=['host', 'join', 'loop'])
    parser.add_argument('--local')
    parser.add_argument('--peer')
    parser.add_argument('--public')
    parser.add_argument('--protocol', choices=['tcp', 'quic', 'both'], default='both')
    parser.add_argument('--color', choices=['pq', 'p3', '709'], default='pq')
    parser.add_argument('--chroma', type=int, choices=[420, 444], default=420)
    parser.add_argument('--seconds', type=int, default=8)
    args = parser.parse_args()
    if args.role != 'loop' and (not args.local or not args.peer):
        parser.error('host/join require --local and --peer')
    if args.role != 'join' and (args.color == 'p3' or args.chroma != 420):
        parser.error('SSC2 hosts require 4:2:0 and pq or 709')
    if args.role == 'host' and not args.public:
        parser.error('host requires --public')
    if not 1 <= args.seconds <= 3600:
        parser.error('use a duration from 1 to 3600 seconds')
    print(json.dumps(asyncio.run(run(args))), flush=True)


if __name__ == '__main__':
    main()
