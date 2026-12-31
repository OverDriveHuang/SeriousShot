"""A silent, non-flashing 720p pattern for short native viewing checks.

Launch the viewer through seal.py first. Supply its PUBLIC value to this sender.
The network process on Windows must be a packaged SeriousShot.exe.
"""
import argparse
import asyncio
import hashlib
import ipaddress
import json
import math
from pathlib import Path
import struct
import sys
import time

import fixture
import synthetic


def frames(media):
    import av
    codec = synthetic.encoder(media)
    factor = 4 if media['bits'] == 10 else 1
    fmt = '<H' if factor == 4 else 'B'
    # Soft chromatic ramps, a neutral ramp and a narrow moving index.
    def row(plane, samples):
        data = b''.join(struct.pack(fmt, factor * int(s)) for s in samples)
        return data.ljust(plane.line_size, b'\0')

    for index in range(120):
        picture = av.VideoFrame(codec.width, codec.height, codec.pix_fmt)
        picture.pts = index
        cursor = .5 - .42 * math.cos(math.tau * index / 120)
        for n, plane in enumerate(picture.planes):
            w, h = plane.width, plane.height
            if n == 0:
                top = row(plane, (60 + 55 * x / w for x in range(w)))
                ramp = row(plane, (20 + 134 * x / w for x in range(w)))
                strip = row(plane, (158 if abs(x / w - cursor) < .006 else 45 for x in range(w)))
            else:
                phase = n * math.pi / 2
                top = row(plane, (128 + 33 * math.cos(math.tau * x / w + phase) for x in range(w)))
                ramp = strip = row(plane, [128] * w)
            plane.update(top * (h // 2) + ramp * (h * 2 // 5) + strip * (h // 10))
        packets = codec.encode(picture)
        synthetic.check(len(packets) == 1 and packets[0].is_keyframe == (index % 30 == 0))
        yield bytes(packets[0])
    synthetic.check(not codec.encode(None))


async def admission(host, peer, samples):
    """Paired with hdrshot_macos_cast_view PEER admission. No local input."""
    tickets = set()

    async def request():
        event = await host.event('request', 180 if not tickets else 15)
        synthetic.check(event['ip'] == peer and event['name'] == 'synthetic'
                        and event['protocol'] == 'tcp' and event['id'] not in tickets)
        tickets.add(event['id'])
        return event['id']

    async def approve_after_stale(current, old, second):
        # Only a fresh click may approve this attempt. The same-name client's
        # old approval must leave the current connection waiting.
        await host.send('allow', id=old)
        await fixture.publish(host, synthetic.worker.MEDIA.pack(b'I', second * 1000000) + samples[0])
        try:
            await host.read(.6)
        except TimeoutError:
            pass
        else:
            raise AssertionError('stale approval produced an event')
        await fixture.joined(host, current)
        for index in range(12):
            pts = second * 1000000 + 100000 + index * 1000000 // 60
            await fixture.publish(host, synthetic.worker.MEDIA.pack(b'V' if index else b'I', pts) + samples[index])
            await asyncio.sleep(1 / 60)

    first, second = await request(), await request()
    await host.send('deny', id=second)
    left = {(await host.event('left'))['id'] for _ in range(2)}
    synthetic.check(left == {first, second})
    retry = await request()
    await approve_after_stale(retry, first, 1)
    synthetic.check((await host.event('left'))['id'] == retry)
    rejoin = await request()
    await approve_after_stale(rejoin, retry, 2)
    await asyncio.sleep(1)
    await host.send('remove', id=rejoin)
    synthetic.check((await host.event('left'))['id'] == rejoin)
    last = await request()
    await asyncio.sleep(.3)
    await host.send('stop')
    synthetic.check((await host.event('left'))['id'] == last)
    synthetic.check((await host.event('end'))['reason'] == 'stopped')
    return dict(protocol='tcp', distinct_requests=len(tickets), joined=2, stale_ignored=2,
                simultaneous_same_name=True, denied=1, withdrawn=1, removed=1, stopped_pending=1)


async def run(args):
    media = dict(width=1280, height=720, bits=10 if args.color == 'pq' else 8, chroma=420,
                 color=args.color, audio=False)
    samples = list(frames(media))
    if args.check:
        import av
        decoder = av.CodecContext.create('hevc', 'r')
        decoded = [image for data in samples for image in decoder.decode(av.Packet(data))]
        decoded.extend(decoder.decode(None))
        synthetic.check(len(decoded) == 120 and all(
            frame.format.name == synthetic.format_for(media) and frame.width == 1280 and
            frame.height == 720 for frame in decoded))
        return dict(verified=len(decoded), media=media)
    network = ipaddress.IPv4Interface(args.local)
    local = dict(ip=str(network.ip), prefix=network.network.prefixlen)
    synthetic.worker.Interface(**local).check_route(args.peer, 65535)
    deliver = synthetic.seal.sender(args.public)
    process = synthetic.Process
    if sys.platform == 'win32':
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        from windows_cast_join import embedded
        process = embedded(args.package)
    async with asyncio.timeout(240), process() as host:
        invite = await fixture.start_host(host, local, dict(media, audio=True))
        await fixture.mix(host, 0, 0, False)
        deliver(invite)
        if args.admission:
            return await admission(host, args.peer, samples)
        request = await host.event('request', 180)
        synthetic.check(request['ip'] == args.peer and request['name'] == 'synthetic')
        await fixture.joined(host, request['id'])
        digest = hashlib.sha256()
        start = time.perf_counter()
        for index in range(args.seconds * 60):
            pts = index * 1000000 // 60
            packet = synthetic.worker.MEDIA.pack(b'V' if index % 30 else b'I', pts) + samples[index % 120]
            await asyncio.sleep(max(0, start + pts / 1000000 - time.perf_counter()))
            await fixture.publish(host, packet)
            digest.update(packet)
        await asyncio.sleep(.5)
        await host.send('stop')
        await host.event('left')
        synthetic.check((await host.event('end'))['reason'] == 'stopped')
        return dict(media=media, frames=args.seconds * 60, protocol=request['protocol'],
                    video_sha256=digest.hexdigest())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--package', type=Path)
    parser.add_argument('--local')
    parser.add_argument('--peer')
    parser.add_argument('--public')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--admission', action='store_true',
                        help='Exercise two same-name requests, withdrawal, denial, rejoin and stop')
    parser.add_argument('--color', choices=['pq', 'p3', '709'], default='pq')
    parser.add_argument('--seconds', type=int, choices=range(4, 9), default=6)
    args = parser.parse_args()
    if not args.check and (not (args.local and args.peer and args.public) or
                           (sys.platform == 'win32' and not args.package)):
        parser.error('missing network test inputs')
    if not args.check and args.color == 'p3':
        parser.error('SSC2 hosts require 709 or pq')
    print(json.dumps(asyncio.run(run(args))), flush=True)
