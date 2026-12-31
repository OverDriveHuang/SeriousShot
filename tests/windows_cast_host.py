"""Single approved synthetic peer, fixed Windows preview executable.

The test driver only constructs HEVC/PCM in memory and speaks binary IPC.
All network I/O belongs to the packaged GUI executable. Only the one-use
sealed invitation and the resulting synthetic receipt may leave the test.
"""
import argparse
import asyncio
import ipaddress
import json
from pathlib import Path

from windows_cast_join import embedded, synthetic


async def run(options):
    network = ipaddress.IPv4Interface(options.local)
    local = dict(ip=str(network.ip), prefix=network.network.prefixlen)
    interface = synthetic.worker.Interface(**local)
    synthetic.check(interface.accepts(options.peer))
    seal = synthetic.seal.sender(options.public)
    process = embedded(options.package)
    async with asyncio.timeout(210 + options.seconds), process() as sender:
        return await synthetic.host(sender, local, options.peer, options, seal)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--package', type=Path, required=True)
    parser.add_argument('--local', required=True)
    parser.add_argument('--peer', required=True)
    parser.add_argument('--public', required=True)
    parser.add_argument('--color', choices=['pq', '709', 'p3'], default='pq')
    parser.add_argument('--seconds', type=int, choices=range(1, 61), default=30, metavar='1..60')
    parser.add_argument('--accept-synthetic-test', action='store_true', required=True)
    options = parser.parse_args()
    options.chroma = 420
    options.protocol = 'both'
    print(json.dumps(asyncio.run(run(options))), flush=True)


if __name__ == '__main__':
    main()
