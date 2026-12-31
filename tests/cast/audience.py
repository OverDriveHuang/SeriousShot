"""Two outbound synthetic viewers of macos_cast_live audience PEER.

On Windows run with --package DIR --decoder EXE --local A/PREFIX --peer B.
Use one sealed invitation from the paired test. No audio or video devices.
"""
import argparse
import asyncio
import hashlib
import ipaddress
import json
from pathlib import Path
import sys

import fixture
import synthetic
from synthetic import check, worker


class BlockClock:
    """Verify the real two-block timeline before removing its 2 s gap for decoding."""
    def __init__(self, offset):
        check(offset in (0, 4_000_000))
        self.offset = offset
        self.video = self.audio = 0
        self.image, self.sound = hashlib.sha256(), hashlib.sha256()

    def add(self, packet):
        kind, pts = worker.MEDIA.unpack_from(packet)
        payload = packet[worker.MEDIA.size:]
        sound = kind == b'A'
        count, rate = (self.audio, 100) if sound else (self.video, 60)
        block, index = divmod(count, 2*rate)
        check(block < 2 and pts == self.offset + block*4_000_000 + index*1_000_000//rate)
        if sound:
            check(payload == (synthetic.PULSE if index % 50 == 0 else synthetic.SILENCE))
            self.sound.update(packet)
            self.audio += 1
        else:
            # The 320×180 toolbar vector has a 30-frame GOP on both ends.
            check(kind == (b'V' if index % 30 else b'I'))
            self.image.update(packet)
            self.video += 1
        return worker.MEDIA.pack(kind, count*1_000_000//rate)+payload


async def read_block(viewer, offset, reason):
    approved = await viewer.event("approved", 50)
    check(approved["media"] == synthetic.MEDIA and approved["protocol"] == "tcp")
    check(approved["enabled"] and not approved["suspended"])
    receipt = synthetic.Receipt(approved["media"], True)
    clock = BlockClock(offset)
    while True:
        data = await viewer.read()
        if data[:1] == b"{":
            check(worker.unpack(data) == dict(op="end", reason=reason))
            break
        data = fixture.read_packet(data, approved["generation"], approved["revision"])
        # Keep sender PTS in the hashes. Only the local marker and native
        # decoders receive the compacted 0–4 s clock.
        receipt.add(clock.add(data))
    result = receipt.finish()
    check(result["video"] == result["decoded"] == 240 and result["audio"] == 400)
    native = result.get("windows_mft")
    return dict(video=result["video"], audio=result["audio"], start_us=offset,
                video_sha256=clock.image.hexdigest(), audio_sha256=clock.sound.hexdigest(),
                decoded=result["decoded"], native_decoded=native and native["decoded"],
                p95_ms=result["p95_ms"], reason=reason)


async def audience(process, local, invite):
    async with asyncio.timeout(65), process() as a, process() as b:
        for viewer in a, b:
            await fixture.join(viewer, local, "synthetic", invite)
            check((await viewer.event("waiting"))["protocol"] == "tcp")
        # B's first reply must be approval, even while A already has media.
        async with asyncio.TaskGroup() as group:
            removed = group.create_task(read_block(a, 0, "removed"))
            continued = group.create_task(read_block(b, 4_000_000, "stopped"))
        return dict(protocol="tcp", removed=removed.result(), continued=continued.result())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--local", required=True)
    parser.add_argument("--peer", required=True)
    parser.add_argument("--package", type=Path, required=True)
    parser.add_argument("--decoder", type=Path, required=True)
    opts = parser.parse_args()
    if sys.platform != "win32":
        parser.error("this network entry point requires a Windows test package")
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from windows_cast_join import embedded
    import windows_cast_pipe
    network = ipaddress.IPv4Interface(opts.local)
    local = dict(ip=str(network.ip), prefix=network.network.prefixlen)
    worker.Interface(**local).check_route(opts.peer, 65535)
    invite = synthetic.seal.receive()
    target = worker.Invite.parse(invite)
    check(target.ip == opts.peer and target.media == synthetic.MEDIA)
    with windows_cast_pipe.install(synthetic, opts.decoder, 4):
        result = asyncio.run(audience(embedded(opts.package), local, invite))
    print(json.dumps(result), flush=True)


if __name__ == "__main__":
    main()
