"""Offline NVENC SSC2 configuration matrix. Decodes only synthetic, in-memory test data."""

import argparse
import asyncio
from fractions import Fraction
from itertools import product
from pathlib import Path
import struct
import subprocess

import av


def verify(encoder, height, fps, color, preference):
    result = subprocess.run(
        [encoder, "--matrix-pipe", color, str(height), str(fps), preference],
        capture_output=True, timeout=90, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    if result.returncode:
        raise RuntimeError((result.returncode, result.stderr[:256]))
    stream = result.stdout
    expected = ((9, 16, 9, 1, "yuv420p10le") if color == "pq"
                else (1, 13, 1, 1, "yuv420p"))
    pos = count = decoded = keys = 0
    decoder = None
    start = 0

    def consume(packet):
        nonlocal decoded
        for frame in decoder.decode(packet):
            assert (frame.width, frame.height) == (height * 16 // 9, height)
            assert frame.pts == decoded * 1_000_000 // fps
            assert not frame.is_corrupt and int(frame.pict_type) in (1, 2)
            # NVENC can emit an additional CRA at frame 30. It is an
            # intra picture, but never an advertised independent start.
            if decoded == start:
                assert frame.key_frame and int(frame.pict_type) == 1
            assert (frame.color_primaries, frame.color_trc, frame.colorspace,
                    frame.color_range, frame.format.name) == expected
            decoded += 1

    while pos < len(stream):
        # Encoder fixture framing only. The transport has its own header.
        size, tag, pts = struct.unpack_from(">IcQ", stream, pos)
        end = pos + 4 + size
        assert size > 9 and end <= len(stream) and tag in (b"V", b"I")
        assert pts == count * 1_000_000 // fps
        if tag == b"I":
            if decoder is not None:
                consume(None)
            assert decoded == count and count - start <= fps
            start = count
            keys += 1
            decoder = av.CodecContext.create("hevc", "r")
            decoder.thread_count = 4
            decoder.options = {"err_detect": "explode"}
        assert decoder and count - start < fps
        packet = av.Packet(stream[pos + 13:end])
        packet.time_base = Fraction(1, 1_000_000)
        packet.pts = packet.dts = pts
        consume(packet)
        count += 1
        pos = end
    assert decoder
    consume(None)
    assert keys >= 2 and count == decoded == 2 * fps
    print(height, fps, color, preference, "frames", decoded, "idr", keys, flush=True)
    return decoded, keys


async def adaptive(encoder):
    """Drive the real C queue with local feedback. No worker or network."""
    from windows_cast_chart import native
    from windows_cast_ssc2 import HEADER, LocalSource, read, send

    # revision, source epoch, rate, fps, probe, rebuild
    plans = [(3, 2, 2_000_000, 30, False, False),
             (4, 3, 0, 0, False, False),
             (5, 4, 1_000_000, 15, True, True),
             (6, 5, 1_000_000, 15, False, False),
             (7, 5, 4_000_000, 60, False, False)]
    replies, local, media = {}, {}, {}
    source = LocalSource()
    async with asyncio.timeout(30), native(
            encoder, "--ssc2", "1080", "pq", "60", "smooth", "7", "dynamic") as proc:
        host = await read(proc)
        assert host["op"] == "host" and host["reference_bps"] == 4_000_000
        await send(proc, {"op": "arm"})
        await send(proc, source.plan(dict(host["plan"], op="video_plan", revision=2,
                                          generation=2, request_idr=True)))
        await send(proc, {"op": "begin"})
        while True:
            item = await read(proc)
            if isinstance(item, bytes):
                item, _ = source.measure(item)
                kind, pts, generation, revision = HEADER.unpack_from(item)
                assert generation in (2, 5) and (kind == b"A") == bool(revision)
                if generation not in media:
                    assert kind == b"I"
                    media[generation] = [pts, 0, 0]
                assert pts >= media[generation][0]
                media[generation][1 + (kind == b"A")] += 1
                continue
            op = item["op"]
            source.control(item)
            if op == "complete":
                break
            if op == "audio_state":
                await send(proc, dict(item, op="audio_ack"))
            elif op == "revoke":
                await send(proc, {"op": "sealed", "through": item["through"]})
            elif op == "video_applied":
                rev = item["revision"]
                assert rev not in replies and item["status"] == ("suspended" if rev == 4 else "applied")
                assert (item["first_pts_us"] == -1) == (rev == 4)
                replies[rev] = item["first_pts_us"]
            elif op == "video_stats":
                rev = item["revision"]
                local[rev] = item["frames"]
                if plans and rev == plans[0][0] - 1 and item["elapsed_us"] >= 800_000:
                    assert rev in replies
                    new, epoch, rate, fps, probe, rebuild = plans.pop(0)
                    plan = dict(op="video_plan", revision=new, generation=epoch,
                                target_bps=rate, peak_bps=rate, fps=fps, suspended=not fps or probe,
                                request_idr=bool(fps), rebuild=rebuild, probe=probe)
                    await send(proc, source.plan(plan))
            else:
                raise AssertionError("unexpected source control")
        await send(proc, {"op": "stop"})
        tail, err = await proc.communicate()
        assert not tail and not err and not proc.returncode
    assert not plans and list(replies) == list(range(2, 8))
    assert not local[4] and local[5] > 0 and media[5][0] == replies[6]
    assert all(media[gen][1] and media[gen][2] for gen in (2, 5))
    print("applied_pts", replies, "last_stats_frames", local, "epochs_start_video_pcm", media)


async def source_controls(encoder, worker):
    """Feed C's real records into D's parser. No invite, endpoint or audio device."""
    from unittest.mock import patch
    from windows_cast_chart import native
    from windows_cast_ssc2 import (LocalSource, acknowledgement, encoder_records, read, seal_source,
                                   send, wire)

    source = LocalSource()
    session, pending = "1" * 32, []
    metrics, proposals, seals = {}, [], []
    frames = samples = dropped_pcm = 0

    def emit(op, **fields):
        pending.append(acknowledgement(dict(op=op, **fields), session))

    async with asyncio.timeout(45), native(
            encoder, "--ssc2", "1080", "709", "60", "smooth", "11", "dynamic") as proc:
        config = await read(proc)
        assert config["op"] == "host" and config["version"] == 2
        # Only construct the parser and its read-only gate. Never run the
        # worker, bind a socket, issue an identity or simulate a connection.
        relay = worker.Host(dict(config, ip="192.168.100.2", prefix=24, session=session))
        with relay.gate, patch.object(worker, "emit", emit):
            assert relay.gate[0] == 0
            await send(proc, dict(op="arm"))
            relay.reconcile(refresh=True)
            assert len(pending) == 1 and pending[0]["op"] == "video_plan"
            assert pending[0]["generation"] == pending[0]["revision"] == 2 and pending[0]["request_idr"]
            await send(proc, source.plan(pending.pop()))
            await send(proc, dict(op="begin"))
            async for item in encoder_records(proc, metrics, source):
                if isinstance(item, bytes):
                    measured, _ = source.measure(item)
                    kind, pts, generation, _ = worker.atomic(measured)
                    assert generation == 2 and relay.command(item)
                    if kind == b"A":
                        count = (len(measured) - worker.SSC2.size) // 4
                        if relay.last_audio == pts:
                            samples += count
                        else:
                            dropped_pcm += count
                    else:
                        assert relay.last_video == pts
                        frames += 1
                else:
                    assert relay.command(wire(dict(item, session=session)))
                for msg in pending:
                    if msg["op"] == "audio_ack":
                        proposals.append((msg["revision"], msg["pts"], msg["enabled"]))
                    elif msg["op"] == "sealed":
                        seals.append(msg["through"])
                    elif msg["op"] == "video_plan":
                        source.plan(msg)
                    await send(proc, msg)
                pending.clear()
            assert relay.encoding.applied and not relay.check_stop()
            await seal_source(proc, config, metrics)
            assert relay.check_stop() and relay.gate[0] == 2
        await send(proc, {"op": "stop"})
        tail, err = await proc.communicate()
        assert not tail and not err and not proc.returncode
    print("video", frames, "stereo_frames", samples, "withheld", dropped_pcm,
          "ack", proposals, "sealed", seals, "gate", 2)
    # The initial revision is an explicit disabled snapshot, before the
    # first microphone activation. It is not a request to open the gate.
    assert proposals == [(0, 0, False)] + [
        (n, (n * 2 - 1) * 1_000_000, n != 4) for n in range(1, 6)]
    assert seals == [1, 2, 3, 4] and frames and samples and samples + dropped_pcm == 8 * 48000


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("encoder", type=Path)
    scenario = parser.add_mutually_exclusive_group()
    scenario.add_argument("--adaptive", action="store_true", help="run the local feedback scenario instead")
    scenario.add_argument("--source-controls", action="store_true", help="check SSC2 worker commands offline")
    args = parser.parse_args()
    if not __debug__:
        parser.error("Run with assertions enabled")
    if args.adaptive:
        return asyncio.run(adaptive(args.encoder))
    if args.source_controls:
        from windows_cast_chart import worker
        if not hasattr(worker, "SSC2"):
            parser.error("the integrated SSC2 worker is required for --source-controls")
        return asyncio.run(source_controls(args.encoder, worker))
    runs = [verify(args.encoder, *case) for case in product(
        (720, 1080, 2160), (30, 60), ("709", "pq"), ("smooth", "quality"))]
    print("cases", len(runs), "frames", sum(row[0] for row in runs), "idr", sum(row[1] for row in runs))


if __name__ == "__main__":
    main()
