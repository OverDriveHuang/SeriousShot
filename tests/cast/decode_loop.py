"""Opt-in local synthetic HEVC and PCM verification. No device or LAN access.

Use the cast runtime: python -s -B tests/cast/decode_loop.py /path/to/ffmpeg
An FFmpeg build with libx265, lavfi and framehash is needed only for this test.
"""
import argparse
import asyncio
from contextlib import AsyncExitStack
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import time

import fixture
import seal
from fixture import Process, worker as w

SECONDS = 16
ACTIVATE = 3500000
LOCAL = dict(ip=fixture.LOOP, prefix=8)
STATES = ((0,0), (1,2), (3,3), (5,1), (7,0), (9,3))


def tone(pts, mask):
    if pts % 1000000 < 100000:
        return bytes(1920)
    out = bytearray()
    for i in range(480):
        t = (pts/1000000 + i/48000) * math.tau
        sample = sum(round(4096*math.sin(f*t)) for source,f in ((1,440),(2,880)) if source & mask)
        out.extend(struct.pack('<hh', sample, sample))
    return bytes(out)


def decoder(ffmpeg):
    return [ffmpeg, '-nostdin', '-loglevel', 'error', '-probesize', '32', '-analyzeduration', '0',
            '-f', 'hevc', '-threads', '1', '-i', 'pipe:0', '-threads', '1', '-f', 'framehash',
            '-hash', 'SHA256', '-flush_packets', '1', 'pipe:1']


def reference(ffmpeg, fps, color):
    flags = ('colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc' if color=='pq' else
             'colorprim=bt709:transfer=bt709:colormatrix=bt709')
    settings = (f'log-level=error:frame-threads=1:pools=none:open-gop=0:bframes=0:keyint={fps//2}:'
                f'repeat-headers=1:aud=1:scenecut=0:{flags}')
    stream = subprocess.run([ffmpeg, '-nostdin', '-loglevel', 'error', '-f', 'lavfi', '-i',
        f'testsrc2=s=320x180:r={fps}', '-frames:v', str(fps), '-pix_fmt',
        'yuv420p10le' if color=='pq' else 'yuv420p', '-c:v', 'libx265', '-preset', 'ultrafast',
        '-x265-params', settings, '-f', 'hevc', 'pipe:1'], stdout=subprocess.PIPE,
        check=True, timeout=15).stdout
    aud = bytes.fromhex('000000014601')
    frames = [aud+p for p in stream.split(aud)[1:]]
    w.require(len(frames) == fps and b''.join(frames)==stream)
    decoded = subprocess.run(decoder(ffmpeg), input=stream, stdout=subprocess.PIPE,
                             check=True, timeout=15).stdout
    checks = [line.split()[-1] for line in decoded.splitlines() if not line.startswith(b'#')]
    w.require(len(checks) == fps and len(set(checks)) > fps//2)
    return frames, checks


async def receive(viewer, process, first, fps, frame_sets, protocol):
    images, hashes = frame_sets
    v, a = first*fps//1000000, first//10000
    initial_v, audio_count = v, 0
    approved = await viewer.event('approved')
    w.require(approved['protocol'] == protocol and approved['generation'] == 1 and
              not approved['suspended'] and approved['enabled'] == bool(first))
    revision = approved['revision']
    w.require(revision == (2 if first else 0))
    selected = v-1
    digest = hashlib.sha256()
    seconds = {'video': {}, 'audio': {}}

    async def read_images():
        nonlocal selected
        async for line in process.stdout:
            if not line.startswith(b'#'):
                w.require(line.split()[-1] == hashes[(selected+1)%fps])
                selected += 1

    checker = asyncio.create_task(read_images())
    seq = 0
    try:
        while True:
            packet = await viewer.read()
            if packet.startswith(b'{'):
                item = w.unpack(packet)
                if item['op'] == 'end':
                    w.require(item['reason']=='stopped')
                    break
                revision += 1
                w.require(item == dict(op='audio', revision=revision, generation=1,
                                       pts=STATES[revision][0]*1000000, enabled=bool(STATES[revision][1])))
                continue
            sample = fixture.read_packet(packet, 1, revision)
            kind, pts = w.MEDIA.unpack_from(sample)
            data = sample[w.MEDIA.size:]
            key = 'audio' if kind == b'A' else 'video'
            seconds[key].setdefault(str(pts//1000000), hashlib.sha256()).update(sample)
            if kind == b'A':
                a = max(a, STATES[revision][0]*100)
                w.require(pts == a*10000 and STATES[revision][1] and
                          data == tone(pts, STATES[revision][1]))
                digest.update(data)
                a += 1
                audio_count += 1
            else:
                w.require(pts == v*1000000//fps and data == images[v%fps])
                process.stdin.write(data)
                await process.stdin.drain()
                v += 1
                if (v-initial_v) % (fps//4) == 0:
                    seq += 1
                    picked = selected*1000000//fps if selected >= initial_v else -1
                    await viewer.send('playback', session=viewer.session, generation=1, seq=seq,
                                      received_pts_us=pts, decoded_pts_us=picked, selected_pts_us=picked,
                                      pending=v-selected-1, resyncs=0)
        process.stdin.close()
        await asyncio.wait_for(checker, 5)
        code = await process.wait()
        errors = await process.stderr.read()
        w.require(code == 0 and not errors)
        w.require(v == SECONDS*fps and selected == v-1 and revision == len(STATES)-1)
        w.require(audio_count * 480 == (504000 if first else 624000))
    finally:
        await w.cancel(checker)
    summary = dict(video=v-initial_v, decoded=selected+1-initial_v, audio=audio_count,
                   audio_frames=audio_count*480,
                   feedback=seq, audio_sha256=digest.hexdigest())
    for lane, bins in seconds.items():
        summary[lane+'_seconds_sha256'] = {s: h.hexdigest() for s,h in bins.items()}
    return summary


async def run(ffmpeg, protocol, fps, color):
    frame_sets = reference(ffmpeg, fps, color)
    media = dict(fixture.MEDIA, color=color, bits=10 if color=='pq' else 8)
    async with AsyncExitStack() as stack, asyncio.timeout(40):
        host = await stack.enter_async_context(Process(protocol, True))
        invite = await fixture.start_host(host, LOCAL, media, fps=fps)
        await fixture.mix(host, 0, 0, False)
        guests = []
        for offset in (0, ACTIVATE):
            viewer = await stack.enter_async_context(Process(loopback=True))
            await fixture.join(viewer, LOCAL, 'synthetic', invite)
            await viewer.event('waiting')
            ticket = (await host.event('request'))['id']
            process = await asyncio.create_subprocess_exec(*decoder(ffmpeg),
                        stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
                        stderr=asyncio.subprocess.PIPE)

            async def cleanup(proc):
                if proc.returncode is None:
                    proc.kill()
                    await proc.communicate()
            stack.push_async_callback(cleanup, process)
            guests.append((offset, ticket, viewer, process))
        readers = []
        source_frames = 0
        origin = time.monotonic()
        for step in range(SECONDS*300):
            pts = step*1000000//300
            await asyncio.sleep(max(0, origin+pts/1000000-time.monotonic()))
            for offset,ticket,viewer,proc in guests:
                if pts == offset:
                    prior = host.plan
                    await fixture.joined(host,ticket)
                    w.require(host.plan['request_idr'] and host.plan['revision'] > prior['revision']
                              and host.plan['generation'] == prior['generation']+int(not offset))
                    reader = asyncio.create_task(receive(viewer,proc,offset,fps,frame_sets,protocol))
                    readers.append(reader)
                    stack.push_async_callback(w.cancel, reader)
            for revision,(second,new_mask) in enumerate(STATES):
                if pts == second*1000000:
                    mask = new_mask
                    if revision:
                        await fixture.mix(host, revision, pts, bool(mask))
            if step % (300//fps) == 0:
                v = step*fps//300
                sample = w.MEDIA.pack(b'V' if v%(fps//2) else b'I', pts)+frame_sets[0][v%fps]
                await fixture.publish(host, sample)
            if step % 3 == 0 and mask:
                pcm = tone(pts,mask)
                await fixture.publish(host, w.MEDIA.pack(b'A', pts)+pcm)
                source_frames += len(pcm)//4
            for reader in readers:
                if reader.done():
                    reader.result()
        await asyncio.sleep(.4)
        await host.send('stop')
        results = await asyncio.gather(*readers)
        w.require(source_frames == 624000 == results[0]['audio_frames'])
        for _ in readers:
            await host.event('left')
        w.require((await host.event('end'))['reason']=='stopped')
        # Compare canonical kind+PTS+payload on all complete overlapping
        # seconds. A has two earlier sound revisions, B joined mid-second.
        proof = dict(A=results[0], B=results[1], protocol=protocol, fps=fps, color=color)
        seal.receipt_line(json.dumps(proof), invite)
        matches = {}
        for key, expected in (('video', 12), ('audio', 10)):
            a, b = [result.pop(key+'_seconds_sha256') for result in results]
            overlap = {s for s in a if int(s) >= 4}
            w.require(len(overlap) == expected and all(a[s] == b.get(s) for s in overlap))
            matches[key] = len(overlap)
        print(json.dumps(dict(proof, source_frames=source_frames, matching_seconds=matches)), flush=True)


async def matrix(ffmpeg):
    for fps in (30, 60):
        for color in ('709', 'pq'):
            await asyncio.gather(*(run(ffmpeg, protocol, fps, color) for protocol in ('tcp','quic')))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ffmpeg', type=Path)
    parser.add_argument('--protocol', choices=('tcp','quic'), default='tcp')
    parser.add_argument('--fps', choices=(30,60), type=int, default=60)
    parser.add_argument('--color', choices=('pq','709'), default='pq')
    parser.add_argument('--matrix', action='store_true', help='exercise both protocols, rates and colors')
    args = parser.parse_args()
    path = args.ffmpeg.resolve(strict=True)
    asyncio.run(matrix(path) if args.matrix else run(path, args.protocol, args.fps, args.color))
