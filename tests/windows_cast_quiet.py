"""Windows synthetic viewer only. Never install this file in an application.

Build CastQuietJoin.exe in a separate, empty test directory. Stage with
python -B tests/windows_cast_quiet.py PACKAGE CastQuietJoin.exe. Only
--test-worker with --tcp-timeout or --hold-receipts uses this isolated copy.
The parent gets the invite through the same sealed pipe as a normal trial.
"""
import asyncio
from contextlib import asynccontextmanager
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

WORKER_SHA = 'a84fc2e9c7fa90b9a0fc3a6450b68a8b628637b268c88d04fdde75c19c8808b7'
HOLD_SHA = '1638803ef7f6470eeb20768935bfc84cc22bd88b72225d6dc7fa00dfa3c663a7'


def check(ok):
    if not ok:
        raise ValueError('invalid isolated outbound trial')


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verified_lf(path, expected):
    script = path.read_bytes().replace(b'\r\n', b'\n')
    check(hashlib.sha256(script).hexdigest() == expected)
    return script


def verify(package, executable, *, stage=False):
    app = Path(package).resolve(strict=True)
    exe = Path(executable).resolve(strict=True)
    source = app / 'cast'
    destination = exe.parent / 'cast'
    check(exe.name == 'CastQuietJoin.exe' and exe.is_file() and
          not exe.is_relative_to(app) and not (exe.parent / 'SeriousShot.exe').exists())
    check(source.is_dir() and not (source / 'python.exe').exists())
    adapter = Path(__file__).resolve()
    reference = adapter.parents[1] / 'src/cast/worker.py'
    original = source / 'worker.py'
    check(original.read_bytes() == verified_lf(reference, WORKER_SHA))
    hold = verified_lf(adapter.parent / 'cast/hold_receipts.py', HOLD_SHA)
    check(not any((source / n).exists() for n in ('network_worker.py', 'hold_receipts.py')))
    if stage:
        # Never replace a previous executable or cast directory.
        check(not destination.exists())
        shutil.copytree(source, destination, ignore=lambda path, _: ['worker.py'] if Path(path) == source else [])
        shutil.copyfile(original, destination / 'network_worker.py')
        shutil.copyfile(adapter, destination / 'worker.py')
        (destination / 'hold_receipts.py').write_bytes(hold)
    check(destination.resolve(strict=True) != source.resolve(strict=True))
    expected = {p.relative_to(source): digest(p) for p in source.rglob('*') if p.is_file()}
    expected[Path('network_worker.py')] = expected[Path('worker.py')]
    expected[Path('worker.py')] = digest(adapter)
    expected[Path('hold_receipts.py')] = HOLD_SHA
    check(expected == {p.relative_to(destination): digest(p) for p in destination.rglob('*') if p.is_file()})
    return exe, expected[Path('network_worker.py')]


def process(opts, local, base):
    check((opts.package / 'SeriousShot.exe').is_file())
    check(opts.role == 'join' and opts.hold_receipts != opts.tcp_timeout and not opts.slow)
    exe, sha = verify(opts.package, opts.test_worker)

    class QuietJoin(base):
        async def __aenter__(self):
            env = {k: os.environ[k] for k in ('SystemRoot', 'TEMP', 'TMP')}
            env.update(T99_W_SHA=sha, T99_W_REMOTE=opts.peer,
                       T99_W_MODE='hold' if opts.hold_receipts else 'timeout',
                       T99_W_IP=local['ip'], T99_W_PREFIX=str(local['prefix']))
            self.proc = await asyncio.create_subprocess_exec(
                exe, '--quiet-join', cwd=exe.parent / 'cast', env=env,
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                creationflags=subprocess.CREATE_NO_WINDOW)
            return self

    return QuietJoin()


def install(worker, ip, prefix, peer, hold=None):
    """The original Viewer.connect owns the deadline and protocol choice."""
    dial, viewer = worker.dial, worker.Viewer
    initial = True

    def outbound(options, *, video=None):
        # This adapter only verifies the original SSC2 path.
        check(video is None)
        target = worker.Invite.parse(options['invite'])
        check(options['name'] == 'synthetic' and options['ip'] == ip and
              options['prefix'] == prefix and options['version'] == target.version == 2 and
              target.ip == peer and (hold is not None or (target.tcp and target.udp)))
        return viewer(options)

    @asynccontextmanager
    async def first_timeout(interface, target, kind, seen):
        nonlocal initial
        check(interface.ip == ip and interface.network.prefixlen == prefix and
              target.ip == peer and interface.accepts(peer))
        if initial:
            initial = False
            check(kind == 'tcp' and target.tcp and target.udp and not seen.is_set())
            interface.check_route(peer, target.tcp)
            # No SYN or application data. Let the production deadline expire.
            await asyncio.sleep(worker.ATTEMPT + 1)
            raise AssertionError('worker deadline did not expire')
        # Require the production fallback after a stable route check. QUIC
        # still uses the real endpoint, pin, session and secret.
        check(kind == 'quic')
        async with dial(interface, target, kind, seen) as link:
            yield link

    def forbidden(_):
        raise ValueError('outbound only')

    if hold is not None:
        # Keep the worker's actual viewer, dial policy and identity checks.
        apply = viewer.apply
        hold(worker)
        check(worker.dial is dial and worker.Viewer is viewer and viewer.apply is apply)
    else:
        worker.dial = first_timeout
    worker.Host, worker.Viewer = forbidden, outbound


def child():
    offline = os.environ.get('T99_W_VERIFY') == '1'
    if offline:
        def deny_network(event, _):
            if event.startswith('socket.') or event == 'subprocess.Popen':
                os._exit(79)
        sys.addaudithook(deny_network)
    path = Path.cwd() / 'network_worker.py'
    check(sys.flags.isolated and sys.flags.no_site and sys.dont_write_bytecode and
          Path(sys.executable).name == 'CastQuietJoin.exe' and
          digest(path) == os.environ['T99_W_SHA'] == WORKER_SHA)
    import network_worker as worker
    check(Path(worker.__file__).resolve() == path.resolve())
    mode = os.environ['T99_W_MODE']
    check(mode in ('hold', 'timeout'))
    hold = None
    if mode == 'hold':
        script = path.with_name('hold_receipts.py')
        check(digest(script) == HOLD_SHA)
        import hold_receipts
        check(Path(hold_receipts.__file__).resolve() == script.resolve())
        hold = hold_receipts.install
    install(worker, os.environ['T99_W_IP'], int(os.environ['T99_W_PREFIX']), os.environ['T99_W_REMOTE'], hold)
    if offline:
        print('isolated import verified')
        return
    asyncio.run(worker.main())


if __name__ == '__main__':
    if Path(__file__).name == 'worker.py':
        child()
    else:
        check(len(sys.argv) == 3)
        print('staged worker SHA-256', verify(*sys.argv[1:], stage=True)[1])
