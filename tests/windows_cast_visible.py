"""Opt-in synthetic viewer test. No capture, input injection or sound output."""
import argparse
import asyncio
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import time

from windows_cast_join import embedded, synthetic, windows_cast_pipe


def view(options):
    if not 1 <= options.seconds <= 10:
        raise ValueError('expected 1..10 seconds')
    exe = options.viewer.resolve(strict=True)
    with ExitStack() as resources:
        if options.package:
            if not options.decoder or not options.local or not options.peer:
                raise ValueError('network test requires decoder, local and peer')
            synthetic.Process = embedded(options.package)
            resources.enter_context(windows_cast_pipe.install(synthetic, options.decoder, options.seconds))

        class Visible(synthetic.Receipt):
            def __init__(self, media, decode):
                super().__init__(media, decode)
                synthetic.check(media['color'] == options.color and media['chroma'] == 420)
                self.child = resources.enter_context(subprocess.Popen(
                    [exe, options.color, '420', str(options.seconds)],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                    creationflags=subprocess.CREATE_NO_WINDOW))
                resources.callback(self.child.kill)
                # Before timing a generated chart, wait for the Windows
                # renderer. The real LAN path starts on first packet as usual.
                if not options.package:
                    mark = self.child.stdout.readline()
                    if mark.strip() != b'READY':
                        raise RuntimeError(f'Viewer initialization: {mark!r}')

            def add(self, packet):
                super().add(packet)
                try:
                    self.child.stdin.write(synthetic.worker.frame(packet))
                    self.child.stdin.flush()
                except (BrokenPipeError, OSError):
                    self.report()
                    raise

            def report(self):
                out, err = self.child.communicate(timeout=8)
                if self.child.returncode:
                    raise RuntimeError(f'Viewer exit {self.child.returncode}: {out!r} {err[-400:]!r}')
                return json.loads(out.splitlines()[-1])

            def finish(self):
                result = super().finish()
                result['viewer'] = self.report()
                return result

        if options.package:
            synthetic.Receipt = Visible
            options.role = 'join'
            return asyncio.run(synthetic.run(options))
        media = dict(synthetic.MEDIA, color=options.color, bits=10 if options.color == 'pq' else 8)
        frames = synthetic.source(media)
        receipt = Visible(media, True)
        start = time.perf_counter()
        for packet in synthetic.samples(frames, options.seconds):
            _, pts = synthetic.worker.MEDIA.unpack_from(packet)
            time.sleep(max(0, start + pts / 1000000 - time.perf_counter()))
            receipt.add(packet)
        return receipt.finish()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--viewer', required=True, type=Path)
    parser.add_argument('--show-muted-chart', action='store_true', required=True)
    parser.add_argument('--color', required=True, choices=['pq', '709', 'p3'])
    parser.add_argument('--seconds', type=int, default=3)
    parser.add_argument('--package', type=Path)
    parser.add_argument('--decoder', type=Path)
    parser.add_argument('--local')
    parser.add_argument('--peer')
    print(json.dumps(view(parser.parse_args())), flush=True)
