"""Outbound-only adapter for the isolated 48 s dual-viewer SSC2 chart.

Use install(worker) on the verified worker in a dedicated test process, or
run this file with the original network_worker.py alongside it. A test runner
may pre-load that module under the network_worker name. Never install in an app.
"""
import asyncio
import hashlib
import importlib.util
from pathlib import Path
import sys

WORKER_SHA256 = 'b47f953aeb64462dc06086fa60873b1d35e93d613959aacc59b2156eb0fc5fa8'
TRIGGER_US = 13_000_000
HOLD_SECONDS = 15


def _verify(path):
    if hashlib.sha256(Path(path).read_bytes()).hexdigest() != WORKER_SHA256:
        raise ValueError('unexpected chart worker version')


def _viewer_only(*args, **kwargs):
    raise ValueError('receipt adapter requires an outbound viewer')


def install(worker):
    """Once per isolated process. Preserve network, approval and playback paths."""
    _verify(worker.__file__)
    flush = worker.Viewer.flush
    if flush.__module__ != worker.__name__:
        raise ValueError('receipt adapter requires the unmodified viewer')

    def hold(viewer):
        # last_video advances only after the complete approved frame is accepted.
        # Keep the real counters across pauses, including old flight charges.
        if viewer.dynamic and viewer.approved and viewer.last_video >= TRIGGER_US:
            loop = asyncio.get_running_loop()
            now = loop.time()
            if not hasattr(viewer, '_chart_ack_until'):
                viewer._chart_ack_until = now + HOLD_SECONDS
            if now < viewer._chart_ack_until:
                if viewer.delayed:
                    viewer.delayed.cancel()
                # Viewer.run owns this timer and cancels it on withdrawal.
                viewer.delayed = loop.call_at(viewer._chart_ack_until, viewer.flush)
                return
        return flush(viewer)

    worker.Host = _viewer_only
    worker.Viewer.flush = hold


def _load():
    if 'network_worker' in sys.modules:
        return sys.modules['network_worker']
    path = Path(__file__).resolve().with_name('network_worker.py')
    _verify(path)
    spec = importlib.util.spec_from_file_location('network_worker', path)
    worker = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = worker
    spec.loader.exec_module(worker)
    return worker


if __name__ == '__main__':
    try:
        worker = _load()
        install(worker)
        asyncio.run(worker.main())
    except Exception:
        sys.exit('Chart adapter failed')
