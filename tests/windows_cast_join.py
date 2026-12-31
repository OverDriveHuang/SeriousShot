"""Outbound-only interoperability check with a dedicated synthetic peer.

Launch the actual Windows GUI binary in worker mode. Compare native HEVC and
PyAV decoding on the same received packets. No microphone, screen or speakers.
"""
import argparse
import asyncio
from pathlib import Path
import json
import os
import sys

import windows_cast_pipe

sys.path.insert(0, str(Path(__file__).resolve().parent / 'cast'))
import synthetic


def embedded(package):
    app = package.resolve(strict=True) / 'SeriousShot.exe'
    if not app.is_file() or not (app.parent / 'cast' / 'worker.py').is_file():
        raise ValueError('missing packaged worker')

    class Embedded(synthetic.Process):
        async def __aenter__(self):
            self.proc = await asyncio.create_subprocess_exec(
                app, '--cast-worker', cwd=app.parent / 'cast',
                env={k: os.environ[k] for k in ('SystemRoot', 'TEMP', 'TMP')},
                stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE)
            return self

    return Embedded


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--package', type=Path, required=True)
    parser.add_argument('--decoder', type=Path, required=True)
    parser.add_argument('--local', required=True)
    parser.add_argument('--peer', required=True)
    parser.add_argument('--seconds', type=int, default=8)
    options = parser.parse_args()
    options.role = 'join'
    synthetic.Process = embedded(options.package)
    with windows_cast_pipe.install(synthetic, options.decoder, options.seconds):
        result = asyncio.run(synthetic.run(options))
    print(json.dumps(result), flush=True)


if __name__ == '__main__':
    main()
