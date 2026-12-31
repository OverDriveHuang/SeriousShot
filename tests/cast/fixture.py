"""Binary IPC harness. Only this test entry point enables a loopback listener."""
import asyncio
import ipaddress
import json
import math
import mmap
import secrets
import tempfile
from pathlib import Path
import sys

WORKER = Path(__file__).resolve().parents[2] / 'src' / 'cast'
sys.path.insert(0, str(WORKER))
import worker

LOOP = '127.0.0.1'
MEDIA = dict(width=320, height=180, bits=10, chroma=420, color='pq', audio=True)



class Gate:
    """Test parent is the sole writer, just like CastQueue."""
    def __init__(self):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name)/'gate'
        self.path.write_bytes(b'\0')
        with open(self.path, 'r+b') as file:
            self.byte = mmap.mmap(file.fileno(), 1)

    def close(self):
        self.byte.close()
        self.temp.cleanup()


def host_options(media, gate, fps=60, preference='smooth', session=None):
    area = media['width']*media['height']
    base = max(1000, min(8000, math.floor(math.sqrt(area*4000**2/2073600))))
    ref = base*(2000 if preference=='quality' else 1000)
    floor = 1000*max(500, base//4, min(2500, area*2500//8294400))
    plan = dict(revision=1, generation=1, target_bps=ref, peak_bps=ref, fps=fps,
                suspended=False, request_idr=False, rebuild=False, probe=False)
    return dict(media=media, gate=str(gate.path), preference=preference, version=2,
                session=session or secrets.token_hex(16), plan=plan, ceiling_fps=fps,
                reference_bps=ref, floor_bps=floor)


async def prepare(proc):
    await proc.send('prepare', version=2)
    if (await proc.event('initialized', 30)) != dict(op='initialized', version=2):
        raise ValueError('worker version mismatch')


async def start_host(proc, local, media, **options):
    await prepare(proc)
    proc.gate = Gate()
    setup = host_options(media, proc.gate, **options)
    proc.plan, proc.session = setup['plan'], setup['session']
    proc.capture = proc.applied = proc.accepted = 0
    await proc.send('host', **local, **setup)
    ready = await proc.event('ready')
    if ready.get('session') != proc.session or 'SSC2-' not in ready['invite']:
        raise ValueError('invalid initialized cast')
    return ready['invite']


async def mix(proc, revision, pts, enabled):
    proc.gate.byte[0] = 0
    state = dict(session=proc.session, revision=revision, through=max(0, revision-1),
                 pts=pts, enabled=enabled)
    await proc.send('audio_state', **state)
    while True:
        answer = worker.unpack(await proc.read())
        if answer['op']=='sealed' and answer['session']==proc.session and answer['through']<revision:
            continue
        if answer != dict(op='audio_ack', **state):
            raise ValueError('invalid mix acknowledgement')
        break
    proc.audio_revision = revision
    proc.gate.byte[0] = int(enabled)


async def joined(proc, ticket):
    await proc.send('allow', id=ticket)
    await next_plan(proc)
    if (await proc.event('joined'))['id'] != ticket:
        raise ValueError('ticket mismatch')


async def next_plan(proc, timeout=8):
    plan = await proc.event('video_plan', timeout)
    if plan['session'] != proc.session or plan['revision'] <= proc.plan['revision']:
        raise ValueError('unexpected video plan')
    note_plan(proc, plan)
    return plan


def note_plan(proc, plan):
    if plan['generation'] != proc.plan['generation']:
        proc.capture = proc.accepted = 0
    if plan['request_idr'] and not plan['suspended'] and not plan['probe']:
        proc.capture = plan['revision']
    proc.plan = plan


async def join(proc, local, name, invite):
    await prepare(proc)
    proc.session = secrets.token_hex(16)
    await proc.send('join', **local, name=name, invite=invite, session=proc.session,
                    version=1 if 'SSC1-' in invite else 2)


def encode_packet(sample, generation, revision, *, capture=None, floor=None):
    """Native host view only. Synthetic sound blocks have exact 10 ms origins."""
    kind, pts = worker.MEDIA.unpack_from(sample)
    payload = sample[worker.MEDIA.size:]
    if kind == b'A':
        if floor is None:
            worker.require(len(payload) in (1920, 3840))
            floor = min(pts+i*10000 for i in range(len(payload)//1920))
        return (worker.LOCAL_AUDIO.pack(b'a', floor) +
                worker.SSC2.pack(kind, pts, generation, revision) + payload)
    worker.require(kind in (b'I', b'V') and capture is not None)
    return worker.SSC2.pack(kind.lower(), pts, generation, capture)+payload


def applied(proc, first):
    item = {k:proc.plan[k] for k in ('revision','generation','target_bps','peak_bps','fps')}
    return worker.control('video_applied', session=proc.session, first_pts_us=first,
                          status='applied', **item)


def read_packet(packet, generation=1, revision=1):
    kind, pts, epoch, mix = worker.atomic(packet)
    if epoch != generation or mix != (revision if kind == b'A' else 0):
        raise ValueError('wrong generation or audio revision')
    return worker.MEDIA.pack(kind, pts)+packet[worker.SSC2.size:]


async def publish(proc, *samples):
    records = []
    for sample in samples:
        packet = encode_packet(sample, proc.plan['generation'], proc.audio_revision,
                               capture=proc.capture)
        kind, pts = worker.MEDIA.unpack_from(sample)
        if (proc.capture and proc.applied != proc.plan['revision'] and
                (kind == b'I' or kind == b'V' and proc.accepted == proc.capture)):
            # Model an accepted access unit before emitting the success record.
            # The native pump can drain controls before that same queued unit.
            worker.local_media(packet)
            proc.accepted, proc.applied = proc.capture, proc.plan['revision']
            records.append(applied(proc, pts))
        records.append(packet)
    await proc.write(*records)


class Process:
    def __init__(self, protocol='both', loopback=False, scenario='normal'):
        self.args = [sys.executable, '-B', str(Path(__file__).resolve()), protocol,
                     'loop' if loopback else 'lan', scenario]
        self.proc = None

    async def __aenter__(self):
        self.proc = await asyncio.create_subprocess_exec(*self.args, stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE)
        return self

    async def __aexit__(self, *exc):
        if self.proc.returncode is None:
            self.proc.stdin.close()
            try:
                await asyncio.wait_for(self.proc.wait(), 2)
            except TimeoutError:
                self.proc.kill()
                await self.proc.communicate()
                raise
        if getattr(self, 'gate', None):
            self.gate.close()
        errors = await self.proc.stderr.read()
        if errors or self.proc.returncode:
            raise RuntimeError(f'Worker exited with {self.proc.returncode}, stderr bytes={len(errors)}')

    async def write(self, *packets):
        for packet in packets:
            self.proc.stdin.write(worker.frame(packet))
        await self.proc.stdin.drain()

    async def send(self, op, **fields):
        await self.write(worker.control(op, **fields))

    async def read(self, timeout=8):
        return await asyncio.wait_for(worker.receive(self.proc.stdout, worker.MAX_PACKET), timeout)

    async def event(self, expected, timeout=8):
        data = await self.read(timeout)
        if not data.startswith(b'{'):
            raise AssertionError('unexpected media')
        event = json.loads(data)
        if event['op'] != expected:
            raise AssertionError(f"Expected {expected}, got {event['op']} ({event.get('reason')})")
        return event


def loopback(ip):
    worker.require(ip == LOOP)
    return ipaddress.IPv4Address(ip)


def configure(protocol, mode, scenario):
    if mode == 'loop':
        worker.unicast = loopback
        worker.Interface.accepts = lambda self, addr: self.ip == addr == LOOP
        if scenario == 'expire':
            worker.APPROVAL = .4
        elif scenario in ('slow', 'pause'):
            submit = worker.Member.write_media
            stalled = set()

            def delay_first(self):
                if self.queue:
                    if not stalled:
                        stalled.add(self)
                    if self in stalled:
                        if scenario == 'slow':
                            return False
                        if self.queue[0].packet[:1] == b'V':
                            if not hasattr(self, 'slow_until'):
                                worker.emit('paused')
                                self.slow_until = worker.NOW()+.35
                            if worker.NOW() < self.slow_until:
                                return False
                            stalled.remove(self)
                            stalled.add(None)
                return submit(self)
            worker.Member.write_media = delay_first
        elif scenario in ('one', 'burst'):
            # Dedicated local viewer only. After delivery of the first tiny
            # IDR, its peer sends a single, large video access unit. Discard
            # real full-sized UDP datagrams before handing them to QUIC.
            before = worker.Quic.datagram_received
            media = worker.Viewer.media
            count = 1 if scenario == 'one' else 4

            def armed(self, data, stream):
                media(self, data, stream)
                if data[:1] == b'I' and not hasattr(self.link, 'loss_budget'):
                    self.link.loss_budget = count

            def lose(self, data, addr):
                if (self.host is None and addr == self.peer and len(data) > 1000 and
                        getattr(self, 'loss_budget', 0)):
                    self.loss_budget -= 1
                    if not self.loss_budget:
                        worker.emit('lost_test_datagrams', count=count)
                    return
                before(self, data, addr)
            worker.Viewer.media = armed
            worker.Quic.datagram_received = lose
        elif scenario in ('silent', 'seen', 'once'):
            if scenario == 'once':
                worker.ATTEMPT = .5
            silent = True
            original = worker.dial

            @worker.asynccontextmanager
            async def simulate(interface, target, kind, seen):
                nonlocal silent
                if kind == 'tcp' and silent:
                    silent = scenario != 'once'
                    if scenario == 'seen':
                        seen.set()
                    await asyncio.sleep(5)
                async with original(interface, target, kind, seen) as link:
                    yield link
            worker.dial = simulate
        elif scenario == 'hold-receipt':
            # Actual reliable stream and heartbeat. Withhold application media
            # receipts long enough for a pair of overfull budget windows.
            flush = worker.Viewer.flush

            def hold(self):
                if not hasattr(self, 'held_until'):
                    self.held_until = worker.NOW()+1.4
                delay = self.held_until-worker.NOW()
                if delay > 0:
                    if self.delayed:
                        self.delayed.cancel()
                    self.delayed = asyncio.get_running_loop().call_later(delay, self.flush)
                else:
                    flush(self)
            worker.Viewer.flush = hold
        elif scenario in ('missing-heartbeat', 'old-heartbeat'):
            post = worker.Viewer.post

            def no_receipt(self, op, **values):
                if op == 'alive_ack':
                    if scenario == 'missing-heartbeat':
                        return
                    values['seq'] = 1
                post(self, op, **values)
            worker.Viewer.post = no_receipt
        elif scenario == 'reorder':
            send = worker.Quic.submit

            def reordered(self, raw, lane):
                if lane == 0 and raw[4:5] == b'{' and worker.unpack(raw[4:])['op'] == 'approved':
                    self.hold = raw
                    return
                send(self, raw, lane)
                if lane == worker.AUDIO and hasattr(self, 'hold'):
                    send(self, self.hold, 0)
                    del self.hold
            worker.Quic.submit = reordered
    if protocol != 'both':
        cls = worker.Host
        worker.Host = lambda options: cls(options, (protocol,))


if __name__ == '__main__':
    configure(*sys.argv[1:])
    asyncio.run(worker.main())
