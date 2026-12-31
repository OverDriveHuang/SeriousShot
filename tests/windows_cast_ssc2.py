"""SSC2 local pipes and optional packaged-worker relay for windows_cast_chart.

Only host and join construct an Embedded process. check emulates D's exact
audio acknowledgements and a single approved viewer in memory, without a
socket. Source generations and per-viewer generations are distinct.
"""
import asyncio
from contextlib import asynccontextmanager
import hashlib
import ipaddress
import json
import mmap
from pathlib import Path
import re
import secrets
import struct
import time

from windows_cast_join import embedded, synthetic

HEADER = struct.Struct('!cQQQ')
LOCAL_AUDIO = struct.Struct('!cQ')
LIMIT = (1 << 53) - 1
MAX_PACKET = 16 << 20
MAX_CONTROL = 4096
MAX_NATIVE_RECEIPT = 64 * 1024
LATE_US = 3_500_000


def require(condition, message='invalid SSC2 record'):
    if not condition:
        raise ValueError(message)


def number(n, low=0, high=LIMIT):
    return type(n) is int and low <= n <= high


def unique(pairs):
    result = dict(pairs)
    require(len(pairs) == len(result))
    return result


def control(data):
    require(data[:1] == b'{' and len(data) <= MAX_CONTROL)
    obj = json.loads(data.decode('utf-8'), object_pairs_hook=unique)
    require(isinstance(obj.get('op'), str))
    return obj


def wire(obj):
    data = json.dumps(obj, allow_nan=False, separators=(',', ':')).encode()
    require(len(data) <= MAX_CONTROL)
    return data


async def send(proc, item):
    data = wire(item) if isinstance(item, dict) else item
    require(0 < len(data) <= MAX_PACKET)
    proc.stdin.write(struct.pack('!I', len(data)) + data)
    await proc.stdin.drain()


async def read(proc, timeout=12):
    async with asyncio.timeout(timeout):
        size = int.from_bytes(await proc.stdout.readexactly(4), 'big')
        require(0 < size <= MAX_PACKET)
        data = await proc.stdout.readexactly(size)
        return control(data) if data[:1] == b'{' else data


def check_media(obj, expected):
    require(obj == expected and obj['audio'] is True)
    require(all(number(obj[k]) for k in ('width', 'height', 'bits', 'chroma')))


def invitation(text, expected_ip, media):
    # All public capabilities must match this exact trial before sending
    # anything to the worker. Do not echo a malformed ticket in an error.
    require(isinstance(text, str) and len(text) <= 1024)
    words = text.split()
    require(len(words) == 3 and words[:2] == ['SeriousShot', expected_ip])
    match = re.fullmatch(
        r'SSC2-' + re.escape(expected_ip) + r'-(0|[1-9]\d{3,4})-(0|[1-9]\d{3,4})-'
        + f"{media['width']}x{media['height']}-{media['bits']}-420-{media['color']}-1-"
        + r'[0-9a-f]{32}-[0-9a-f]{64}-[0-9a-f]{64}', words[2], re.ASCII)
    require(match is not None, 'wrong invitation version, peer or media')
    ports = list(map(int, match.groups()))
    require(any(ports) and all(not p or 1024 <= p <= 65535 for p in ports))


def local_network(opts):
    addr = ipaddress.IPv4Interface(opts.local)
    require(1 <= addr.network.prefixlen <= 32)
    local = dict(ip=str(addr.ip), prefix=addr.network.prefixlen)
    require(synthetic.worker.Interface(**local).accepts(opts.peer))
    return local


async def prepare(process):
    start = time.monotonic()
    await process.send('prepare', version=2)
    ack = control(await process.read(30))
    require(ack == dict(op='initialized', version=2) and number(ack['version']),
            'worker must initialize IPC version 2')
    return round((time.monotonic() - start) * 1000, 1)


def acknowledgement(obj, session):
    """Only D's three session-bound controls may reach the encoder."""
    require(obj.get('session') == session, 'wrong SSC2 acknowledgement session')
    fields = {
        'video_plan': ('revision generation target_bps peak_bps fps', 'suspended request_idr rebuild probe'),
        'audio_ack': ('revision through pts', 'enabled'),
        'sealed': ('through', ''),
    }
    integers, flags = (s.split() for s in fields[obj['op']])
    require(set(obj) == {'op', 'session', *integers, *flags})
    require(all(number(obj[k]) for k in integers) and all(type(obj[k]) is bool for k in flags))
    return {k: v for k, v in obj.items() if k != 'session'}


def access_unit(payload, key):
    # Validate encoded parameter sets and the actual IDR flag, not just 'I'.
    units = re.split(b'\x00\x00\x00?\x01', payload)
    require(not units[0])
    seen = set()
    picture = False
    for data in units[1:]:
        require(len(data) >= 3 and not data[0] & 128 and data[1] & 7)
        kind = data[0] >> 1
        if kind < 32:
            require(key == (kind in (19, 20)))
            require(not key or {32, 33, 34} <= seen)
            picture = True
        seen.add(kind)
    require(picture)


class LocalSource:
    """Verify C's local origin fields. Only the original bytes go to D."""
    def __init__(self):
        self.revision = self.generation = 1  # preflight cannot authorize a viewer
        self.authorized = {}
        self.issued, self.applied = {}, {}
        self.seen_generation = self.seen_marker = 0
        self.mix = self.through = self.effective = 0
        self.enabled = False

    def plan(self, obj):
        revision, gen = obj['revision'], obj['generation']
        require(obj['op'] == 'video_plan' and number(revision, self.revision + 1)
                and number(gen, self.generation))
        require(all(type(obj[k]) is bool for k in ('probe', 'suspended', 'request_idr', 'rebuild')))
        target, peak, fps = obj['target_bps'], obj['peak_bps'], obj['fps']
        require(number(target) and number(peak, target) and number(fps))
        require(not obj['probe'] or obj['suspended'])
        if obj['suspended'] and not obj['probe']:
            require(not (target or peak or fps or obj['request_idr'] or obj['rebuild']))
        else:
            require(target and not target % 1000 and not peak % 1000 and fps in (15, 30, 60))
            require(gen == self.generation or obj['request_idr'])
        if not obj['suspended'] and obj['request_idr']:
            self.authorized[revision] = gen
        self.issued[revision] = gen, target, peak, fps
        self.revision, self.generation = revision, gen
        return obj

    def control(self, obj):
        if obj['op'] == 'video_applied':
            revision, gen, first = obj['revision'], obj['generation'], obj['first_pts_us']
            require(number(revision, 1) and number(gen, 1) and revision in self.issued)
            expected = self.issued[revision]
            require(gen == expected[0])
            if obj['status'] == 'applied':
                actual = tuple(obj[k] for k in ('target_bps', 'peak_bps', 'fps'))
                require(number(first) and all(number(n, 1) for n in actual) and actual == expected[1:])
                require(self.applied.setdefault(revision, first) == first)
            elif obj['status'] == 'suspended':
                require(not expected[3] and first == -1)
        elif obj['op'] == 'revoke':
            require(number(obj['through'], self.through))
            self.through = obj['through']
        elif obj['op'] == 'audio_state':
            rev, through, pts, enabled = (obj[k] for k in ('revision', 'through', 'pts', 'enabled'))
            require(number(rev, self.mix) and number(through, self.through)
                    and number(pts, self.effective) and type(enabled) is bool)
            require(rev > through or rev == through == pts == 0 and not enabled)
            require(rev != self.mix or (pts, enabled) == (self.effective, self.enabled))
            self.mix, self.through, self.effective, self.enabled = rev, through, pts, enabled

    def measure(self, raw):
        require(HEADER.size < len(raw) <= MAX_PACKET)
        if raw[:1] == b'a':
            _, floor = LOCAL_AUDIO.unpack_from(raw)
            data = raw[LOCAL_AUDIO.size:]
            size = len(data) - HEADER.size
            require(0 < size <= 3840 and size % 4 == 0)
            kind, pts, gen, revision = HEADER.unpack_from(data)
            require(kind == b'A' and number(pts, floor) and number(revision, 1)
                    and gen == self.seen_generation and gen > 0)
            require(self.enabled and self.through < revision == self.mix and pts >= self.effective)
            return data, floor
        kind, pts, gen, marker = HEADER.unpack_from(raw)
        require(kind in (b'i', b'v') and number(pts) and self.authorized.get(marker) == gen
                and gen >= self.seen_generation and marker >= self.seen_marker)
        # An older in-flight frame can still serve an existing viewer, up
        # to the first IDR proving the newer capture, never afterwards.
        require(marker == self.seen_marker or kind == b'i')
        access_unit(raw[HEADER.size:], kind == b'i')
        self.seen_generation, self.seen_marker = gen, marker
        return HEADER.pack(kind.upper(), pts, gen, 0) + raw[HEADER.size:], marker


class Timeline:
    """Track exact SSC2 digests and comparable header-independent fixture hashes."""
    def __init__(self, dynamic=False):
        self.digests = {lane: {} for lane in ('video', 'audio')} if dynamic else {}
        self.generation = self.revision = self.effective = 0
        self.enabled = self.paused = False
        self.start = self.last_video = self.last_audio = -1
        self.first_unmute_pcm = -1
        self.frames = self.keys = self.pcm = self.size = 0
        self.audio_frames = 0
        self.audio_spans = []
        self.video, self.sound = hashlib.sha256(), hashlib.sha256()
        self.states, self.seconds = [], {}

    def change(self, obj):
        op, gen = obj['op'], obj['generation']
        require(number(gen, 1))
        if op == 'audio':
            require(gen == self.generation and self.generation)
        else:
            require(gen > self.generation and op in ('approved', 'resumed', 'paused'))
            self.generation, self.start = gen, -1
            self.paused = op == 'paused' or (op == 'approved' and obj['suspended'])
            require(type(self.paused) is bool)
        if op != 'paused':
            revision, pts, enabled = obj['revision'], obj['pts'], obj['enabled']
            require(number(revision, self.revision) and number(pts, self.effective))
            require(type(enabled) is bool and (revision or (not enabled and not pts)))
            if revision == self.revision:
                require((pts, enabled) == (self.effective, self.enabled))
            self.revision, self.effective, self.enabled = revision, pts, enabled
        self.states.append((op, gen, self.revision, self.effective, self.enabled))

    def add(self, data):
        require(HEADER.size < len(data) <= MAX_PACKET)
        kind, pts, gen, rev = HEADER.unpack_from(data)
        require(number(pts) and gen == self.generation and gen > 0 and not self.paused)
        sample = self.seconds.setdefault(pts // 1_000_000, [0, 0, 0, 0])
        if kind == b'A':
            require(self.enabled and rev == self.revision and rev > 0)
            require(0 <= self.start <= pts and pts >= self.effective and pts > self.last_audio)
            require((len(data) - HEADER.size) % 4 == 0 and len(data) - HEADER.size <= 3840)
            # One stereo frame per four bytes. Repacketization can change
            # packet count, but must not duplicate or roll back samples.
            start = (pts * 48 + 500) // 1000
            count = (len(data) - HEADER.size) // 4
            previous = self.audio_spans[-1] if self.audio_spans else None
            require(not previous or start >= previous['end_frame'])
            if (not previous or previous['generation'] != gen or previous['revision'] != rev
                    or previous['end_frame'] != start):
                self.audio_spans.append(dict(generation=gen, revision=rev, first_frame=start))
            self.audio_spans[-1]['end_frame'] = start + count
            self.audio_frames += count
            self.pcm += 1
            # Spans coalesce adjacent packets, so keep the exact first
            # accepted packet boundary rather than deriving it from a span.
            if self.first_unmute_pcm < 0 and pts >= 10_000_000:
                self.first_unmute_pcm = pts
            self.last_audio = pts
            self.sound.update(data)
            sample[2] += 1
            sample[3] += len(data)
        else:
            require(kind in (b'I', b'V') and rev == 0 and pts > self.last_video)
            if self.start < 0:
                require(kind == b'I')
                self.start = pts
            access_unit(data[HEADER.size:], kind == b'I')
            self.frames += 1
            self.keys += kind == b'I'
            self.last_video = pts
            self.video.update(data)
            sample[0] += 1
            sample[1] += len(data)
        if self.digests:
            # A and B can have different access epochs for identical content.
            # Keep the original full-packet hashes as the local integrity check.
            lane = self.digests['audio' if kind == b'A' else 'video']
            second = str(pts // 1_000_000)
            if second not in lane:
                lane[second] = hashlib.sha256()
            lane[second].update(data[:9])
            lane[second].update(memoryview(data)[HEADER.size:])
        self.size += len(data)
        return pts

    def report(self, *, allow_empty=False):
        require(allow_empty or (self.frames and self.pcm and self.keys), 'no validated audio/video')
        return dict(video=self.frames, keys=self.keys, audio=self.pcm, bytes=self.size,
                    audio_frames=self.audio_frames, audio_spans=self.audio_spans,
                    video_sha256=self.video.hexdigest(), audio_sha256=self.sound.hexdigest(),
                    last_video_us=self.last_video, last_audio_us=self.last_audio,
                    states=self.states, per_second_video_count_bytes_audio_count_bytes=self.seconds,
                    **{name + '_seconds_sha256': {s: v.hexdigest() for s, v in hashes.items()}
                       for name, hashes in self.digests.items()})


async def encoder_records(proc, metrics, source):
    while True:
        item = await read(proc, 240)
        if isinstance(item, dict):
            if item['op'] == 'complete':
                skipped = item.get('skipped', 0)
                require(number(skipped))
                metrics['source_skipped'] = skipped
                return
            require(item['op'] in ('video_applied', 'video_stats', 'audio_state', 'revoke')
                    and 'session' not in item)
            source.control(item)
            if item['op'] == 'video_applied':
                status = item['status']
                require(status in ('applied', 'suspended', 'configuration_failed', 'encoder_failed'))
                record = {k: item[k] for k in ('revision', 'generation', 'target_bps', 'peak_bps',
                                               'fps', 'first_pts_us')}
                require(all(number(n, -1) for n in record.values()))
                metrics.setdefault('applied', []).append(dict(record, status=status))
        yield item


@asynccontextmanager
async def encoder(opts, media, native, metrics):
    async with native(opts.encoder, '--ssc2', str(opts.av_height), opts.color,
                      str(opts.fps), opts.preference, str(opts.seconds),
                      'dynamic' if opts.dynamic else 'fixed') as proc:
        try:
            host = await read(proc, 30)
            require(host['op'] == 'host' and host['version'] == 2 and number(host['version']))
            require(host['preference'] == opts.preference and host['ceiling_fps'] == opts.fps)
            require(Path(host['gate']).is_absolute())
            require(all(number(host['plan'][field], 1, 1) for field in ('generation', 'revision')))
            for field in ('reference_bps', 'floor_bps'):
                require(number(host[field], 1) and host[field] % 1000 == 0)
                metrics[field] = host[field]
            require(host['plan']['target_bps'] == host['plan']['peak_bps'] == host['reference_bps'])
            check_media(host['media'], media)
            yield proc, host
        finally:
            # Only the native owner may revoke the one-byte gate.
            if proc.returncode is None and not (opts.role == 'check' and 'source_skipped' in metrics):
                await send(proc, dict(op='stop'))
            tail, errors = await asyncio.wait_for(proc.communicate(), 5)
            require(not tail and not proc.returncode,
                    f'encoder exit={proc.returncode}, stderr bytes={len(errors)}')


async def seal_source(proc, config, metrics):
    # Keep the native mapping alive until D has observed the terminal value.
    with open(config['gate'], 'rb') as fd, mmap.mmap(fd.fileno(), 1, access=mmap.ACCESS_READ) as gate:
        require(gate[0] in (0, 1))
        await send(proc, dict(op='seal_source'))
        require(await read(proc, 3) == {'op': 'source_closed'} and gate[0] == 2)
        metrics['gate_closed'] = True


async def offline(proc, media, listener, metrics, config):
    """Mock only D. A and B are separate offline replays, never network proof."""
    mix = dict(revision=0, pts=0, enabled=False)
    source = LocalSource()
    first = None
    # Admission starts a new source epoch. The viewer independently starts
    # at generation 1. A preflight or pre-approval picture must never arrive.
    activate = dict(config['plan'], op='video_plan', revision=2, generation=2, request_idr=True)
    if listener == 'B':
        pause = dict(activate, suspended=True, fps=0, target_bps=0, peak_bps=0, request_idr=False)
        await send(proc, source.plan(pause))
        activate.update(revision=3, generation=3)
    else:
        await send(proc, source.plan(activate))
    await send(proc, dict(op='begin'))
    started = False
    late = None
    async for item in encoder_records(proc, metrics, source):
        if isinstance(item, dict):
            if item['op'] == 'audio_state':
                await send(proc, {**item, 'op': 'audio_ack'})
                mix = {k: item[k] for k in mix}
                if first is not None:
                    yield dict(op='audio', generation=1, **mix)
            elif item['op'] == 'revoke':
                await send(proc, dict(op='sealed', through=item['through']))
            elif item['op'] == 'video_applied' and item['status'] == 'suspended':
                require(listener == 'B' and item['generation'] == 2 and not started)
                await send(proc, source.plan(activate))
            elif item['op'] == 'video_applied' and late and item['revision'] == late['revision']:
                require(item['status'] == 'applied')
            continue
        item, origin = source.measure(item)
        kind, pts, generation, revision = HEADER.unpack_from(item)
        require(generation == activate['generation'])
        if not started:
            require(kind == b'I' and pts == 0)
            started = True
        if listener == 'B' and late is None and pts >= LATE_US:
            # A is already playing. B needs a new picture, but not a new
            # source generation. Do not replay an IDR that arrived first.
            late = dict(activate, revision=activate['revision'] + 1)
            await send(proc, source.plan(late))
        if first is None:
            if listener == 'B':
                proof = source.applied.get(late['revision']) if late else None
                if proof is None or kind != b'I' or pts < max(proof, LATE_US) or origin < late['revision']:
                    continue
            require(kind == b'I')
            yield dict(op='approved', generation=1, suspended=False, protocol='tcp',
                       media=media, **mix)
            first = pts
        if kind == b'A' and origin < first:
            continue
        yield HEADER.pack(kind, pts, 1, revision) + item[HEADER.size:]
    # MFT drain can outlast the native writer's deadline on a slow machine.
    await seal_source(proc, config, metrics)
    await send(proc, dict(op='stop'))
    yield dict(op='end', reason='stopped')


def audio_contract(report, listener, *, timeout_pair=False):
    """Reject wrong samples. Return False for unobserved measurement windows."""
    require(report['unequal_input'] == report['unequal_output'] == report['muted_copies'] == 0)
    complete = report['copied'] > 0 and report['selected'] > 0 and report['decoded'] > 0
    if listener == 'A':
        mute, unmute = report['mute_at'], report['unmute_at']
        require(mute == -1 or mute >= 2_000_000)
        require(unmute == -1 or (mute >= 0 and unmute >= max(mute, 10_000_000)))
        complete &= 2_000_000 <= mute < 3_000_000 and report['muted_input'] > 0
        complete &= 10_000_000 <= unmute < 11_000_000
    else:
        require(report['mute_at'] == report['unmute_at'] == -1 and not report['muted_input'])
        require(report['first_pts_us'] >= LATE_US or
                (report['first_pts_us'] == -1 and not report['video']))
    for key in ('input', 'played'):
        bands = {row['s']: row for row in report[key]}
        require(len(bands) == len(report[key]) and
                all(number(s, 0, 181 if key == 'played' else 179) for s in bands))
        required = {1, 3, 5, 6, 9, 10, 11, 12} if listener == 'A' else {6, 9, 10, 11, 12}
        if key == 'played' and listener == 'A':
            required = {1, 11, 12}
        if timeout_pair and listener == 'B':
            # B starts dialing at 3.5 s and spends 3 s on its own TCP
            # deadline. The meter counts only complete 50 ms tone windows.
            row = bands.get(6)
            if not row or not row['windows']:
                require(not row or (not row['hz440'] and not row['hz880']))
                required.remove(6)
        complete &= required <= bands.keys()
        for second, row in bands.items():
            if key == 'input':
                require(second not in (0, 7, 8) and not row['quiet_peak'], 'unexpected PCM during silence')
            if second not in required:
                continue
            if not row['windows']:
                complete = False
                continue
            for name, expected in (('hz440', second >= 3), ('hz880', second not in (5, 6))):
                require(row[name] >= 500 if expected else row[name] < 100,
                        f'unexpected {name} in {key} second {second}')
    return complete


def delay_observed(result):
    # Both recovery counters belong to their injection generation. A later
    # generation's first frame cannot stand in for either measurement.
    return (result['slow_frames'] > 0 and result['stall_ms'] >= 640
            and 7_000_000 <= result['slow_next_us'] < result['stall_at_us']
            and 9_500_000 <= result['stall_at_us'] < 10_000_000
            and result['stall_next_us'] >= result['stall_at_us'])


def _advancing(rows, start, end):
    # Align the two viewers by selected source PTS, not by process uptime.
    # Require two current, advancing selections in one generation. A heartbeat
    # repeated with the same picture or the first picture after a reset cannot
    # by itself demonstrate progress. Playback considers feedback stale at 1 s.
    prior = None
    for ms, generation, received, _, selected, _, _, late in rows:
        if not start <= selected < end or late:
            continue
        if prior is not None:
            at, owner, rx, shown = prior
            if generation == owner and 0 < ms - at <= 1000 and received > rx and selected > shown:
                return True
        prior = ms, generation, received, selected
    return False


def timeout_pair_complete(report):
    """Keep receipts on missing overlap. Never accept corrupt or disallowed PCM."""
    complete = True
    for who in ('A', 'B'):
        viewer = report[who]
        require(viewer['listener'] == who and viewer['protocol'] == 'quic' and
                viewer['worker_exit'] == 0 and viewer['dial_ms'] >= 1000 * synthetic.worker.ATTEMPT - 10)
        track, actual = viewer['ssc2'], viewer['native']
        complete &= audio_contract(actual, who, timeout_pair=True)
        complete &= bool(viewer['feedback'])
        require(all(span['end_frame'] <= 7 * 48000 or span['first_frame'] >= 9 * 48000
                    for span in track['audio_spans']), 'PCM overlaps the disabled interval')
        if who == 'B':
            # The native meter uses contiguous 2400-frame windows only in
            # [6.150, 6.950). A fully received window cannot be waived.
            full = any(min(span['end_frame'], 6950 * 48) - max(span['first_frame'], 6150 * 48) >= 2400
                       for span in track['audio_spans'])
            require(not full or any(row['s'] == 6 and row['windows'] for row in actual['input']),
                    'missing native measurement for a complete input window')
        buckets = track['per_second_video_count_bytes_audio_count_bytes']
        for second in (7, 8):
            video, _, pcm, _ = buckets.get(second, buckets.get(str(second), (0, 0, 0, 0)))
            require(not pcm, 'PCM during silence')
            if who == 'B':
                complete &= video > 0
    viewer = report['B']
    rows = viewer['feedback_ms_generation_rx_dec_sel_pending_resyncs_late']
    return (complete and LATE_US <= viewer['native']['first_pts_us'] < 7_000_000
            and _advancing(rows, 7_000_000, 8_000_000) and _advancing(rows, 8_000_000, 9_000_000))


def slow_pair_complete(report):
    # A D pause can skip a required tone, a delay injection or the selection
    # after it. Keep both original reports. Check actual violations even when
    # a different measurement is unavailable.
    complete = True
    traces = {}
    for who in ('A', 'B'):
        viewer = report[who]
        result = viewer['native']
        require(viewer['listener'] == who)
        complete &= audio_contract(result, who)
        rows = traces[who] = viewer['feedback_ms_generation_rx_dec_sel_pending_resyncs_late']
        if not rows:
            complete = False
            continue
        last = rows[-1]
        end = viewer['ssc2']['last_video_us']
        # Allow for a 250 ms feedback tick and the native playout lead. A
        # selection only made by the final drain is not live recovery.
        complete &= (last[1] == result['generation'] and not last[7] and last[4] >= 0
                     and 0 <= end - last[4] <= 1_000_000
                     and 0 <= end - result['selected_pts_us'] <= 750_000)
    b = report['B']['native']
    if not complete or not delay_observed(b) or b['slow_frames'] < 2:
        return False
    stall = b['stall_at_us']
    # D may re-sync a viewer without pausing it. A local decoder may also
    # catch up without dropping a GOP, so do not require a new IDR unconditionally.
    return (not report['A']['native']['pauses']
            and _advancing(traces['A'], max(5_000_000, b['first_pts_us']), 7_000_000)
            and _advancing(traces['A'], stall, stall + b['stall_ms'] * 1000)
            and _advancing(traces['B'], b['slow_next_us'], stall)
            and _advancing(traces['B'], max(stall + 1, b['stall_next_us']), b['last_pts_us'] + 1))


def audible_tail(actual):
    """A pre-pause tone and post-pause video do not prove audio recovery."""
    for key in ('input', 'played'):
        tail = next((row for row in actual[key] if row['s'] == 47), None)
        if not tail or not tail['windows'] or min(tail['hz440'], tail['hz880']) < 500:
            return False
        if key == 'played' and not (0 < tail['copied'] <= tail['samples']):
            return False
    return True


def hold_pair_complete(report):
    """Require both real viewers to survive the 13 s + 15 s hold.

    Timeline.add checks the very first access unit after every reset is an
    IDR with parameter sets. A control event alone cannot prove recovery.
    """
    for who in ('A', 'B'):
        viewer = report[who]
        track, actual = viewer['ssc2'], viewer['native']
        rows = viewer['feedback_ms_generation_rx_dec_sel_pending_resyncs_late']
        require(viewer['listener'] == who)
        if not rows or not _advancing(rows, 10_000_000, 13_000_000):
            return False
        recovered = False
        for op, generation, *_ in track['states']:
            if op != 'paused':
                continue
            if any(row[1] < generation and row[2] >= 13_000_000 for row in rows):
                recovered = any(event == 'resumed' and owner > generation
                                for event, owner, *_ in track['states'])
            if recovered:
                break
        if not recovered or not actual['pauses'] or not actual['resumes']:
            return False
        # Do not infer elapsed wall time from a jump in the media clock.
        before = next((r for r in rows if r[2] >= 13_000_000), None)
        last = rows[-1]
        if (before is None or last[0] - before[0] < 15_000 or last[7] or
                last[1] != actual['generation'] or last[1] <= generation):
            return False
        tail = [row for row in rows if row[1] == last[1]]
        if not _advancing(tail, 45_000_000, 48_000_000):
            return False
        end = track['last_video_us']
        if not (audible_tail(actual) and end >= 47_000_000 and track['last_audio_us'] >= 47_000_000 and
                0 <= end - last[4] <= 1_000_000 and
                0 <= end - actual['selected_pts_us'] <= 750_000 and
                any(span['generation'] == last[1] and span['end_frame'] > 47 * 48000
                    for span in track['audio_spans'])):
            return False
    return True


def verify_final_timeline(item, track):
    """Match the entire native run, beyond the receipt's per-track hashes."""
    require(item['generation'] == track['states'][-1][1] and
            item['last_pts_us'] == track['last_video_us'] and item['audio_pts_us'] == track['last_audio_us'],
            'native timeline mismatch')
    for field, event in (('pauses', 'paused'), ('resumes', 'resumed')):
        require(item[field] == sum(state[0] == event for state in track['states']),
                'native state mismatch')


def receipt(item, listener, track, *, seconds=180):
    # No credentials, identifiers or free-form output in test receipts.
    require(item['op'] == 'receipt' and item['listener'] == listener)
    accepted = {}
    for field in ('video', 'keys', 'audio', 'audio_frames', 'video_sha256', 'audio_sha256'):
        require(item[field] == track[field], f'native SSC2 mismatch: {field}')
    for field in ('generation video keys audio audio_frames decoded selected drained stale_outputs first_pts_us '
                  'last_pts_us decoded_pts_us selected_pts_us audio_pts_us peak_pending late mix_events '
                  'pauses resumes mute_at unmute_at muted_input muted_copies copied starts unequal_input '
                  'unequal_output resyncs stale_group slow_frames stall_ms stall_at_us slow_idr_us '
                  'slow_selected_us stall_idr_us stall_selected_us slow_next_us stall_next_us '
                  'max_gap_ms last_late_ms slow_zero_ms stall_zero_ms').split():
        require(number(item[field], -1))
        accepted[field] = item[field]
    for field in ('input', 'played'):
        accepted[field] = meter_rows(item[field], seconds, played=field == 'played')
    return accepted


def meter_rows(rows, seconds, *, played):
    # During drain the output clock may continue pulling empty blocks.
    limit = seconds + (2 if played else 0)
    fields = {'s', 'frames', 'peak', 'quiet', 'quiet_peak', 'windows', 'hz440', 'hz880'}
    if played:
        fields |= {'copied', 'samples'}
    require(isinstance(rows, list) and len(rows) <= limit)
    seen = set()
    for row in rows:
        require(isinstance(row, dict) and set(row) == fields)
        require(all(number(n) for n in row.values()))
        require(row['s'] < limit and row['s'] not in seen)
        seen.add(row['s'])
        require(row['quiet'] <= row['frames'] and 2400 * row['windows'] <= row['frames'])
        require(row['windows'] or not (row['hz440'] or row['hz880']))
        require(row['quiet_peak'] <= row['peak'] <= 32768 and (row['frames'] or not row['peak']))
        if played:
            # The meter accepts only complete 10 ms pulls in the central
            # 800 ms, whose callback starts necessarily lie in this second.
            require(row['samples'] % 480 == 0 and 2400 * row['windows'] <= row['copied'] <= row['samples'])
            require(row['s'] < seconds or not row['copied'], 'copied beyond media')
            require(row['frames'] or row['samples'])
        else:
            require(0 < row['frames'] <= 48000)
    return rows


def verify_audio_buckets(actual, listener, track, seconds):
    require(actual['unmute_at'] == (track.first_unmute_pcm if listener == 'A' else -1),
            'unmute does not match first eligible PCM')
    # Unlike the wire counters, meter bins split a cross-second packet by
    # media sample index. Reconstruct exactly from the validated PCM spans.
    expected = {}
    for span in track.audio_spans:
        start, end = span['first_frame'], span['end_frame']
        require(end <= seconds * 48000, 'PCM beyond media')
        while start < end:
            second = start // 48000
            stop = min(end, (second + 1) * 48000)
            expected[second] = expected.get(second, 0) + stop - start
            start = stop
    require({r['s']: r['frames'] for r in actual['input']} == expected, 'input meter mismatch')
    # The complete callback belongs to its starting second, while the tone
    # meter splits nonempty pulls by sample. Compare those counts globally.
    copied, frames, samples = (sum(r[key] for r in actual['played'])
                               for key in ('copied', 'frames', 'samples'))
    require(copied == actual['copied'] <= track.audio_frames and copied <= frames <= samples,
            'output meter mismatch')


class FeedbackTrace:
    """Exercise D's own playback checks before relaying genuine native reports."""
    def __init__(self, fps):
        self.check = synthetic.worker.Playback()
        self.fresh = False
        self.fps = fps
        self.generation = 0
        self.start = None
        self.rows = []

    def add(self, obj, track, now):
        if self.generation != track.generation:
            self.check.reset()
            self.generation = track.generation
        if self.start is None:
            self.start = now
        seq = len(self.rows) + 1
        first = track.start if track.start >= 0 else None
        require(self.check.update(dict(obj, seq=seq), now, self.generation, first, track.last_video))
        # Progress can precede the first selection at startup or after a reset.
        # Keep forwarding it. Only D can decide whether it proves playback.
        self.fresh, late = self.check.status(now, self.fps, suspended=track.paused)
        self.rows.append([round((now - self.start) * 1000), self.generation, *self.check.pts,
                          self.check.pending, self.check.resyncs, int(late)])
        return seq


async def consume(opts, media, native, av_trial, listener, source, feedback=None, late=None):
    track = Timeline(opts.dynamic)
    protocol = None
    ending = False
    first_video = -1

    async def incoming():
        nonlocal protocol, ending, first_video
        async for item in source:
            if isinstance(item, dict):
                op = item['op']
                if op == 'end':
                    require(item['reason'] == 'stopped' or
                            (listener == 'B' and not getattr(opts, 'hold_receipts', False)
                             and item['reason'] == 'removed'))
                    ending = True
                    yield item
                    return
                if op == 'approved':
                    check_media(item['media'], media)
                    require(protocol is None and item['protocol'] in ('tcp', 'quic'))
                    protocol = item['protocol']
                require(protocol is not None)
                track.change(item)
            else:
                pts = track.add(item)
                if first_video < 0 and item[:1] == b'I':
                    first_video = pts
                if late is not None and pts >= LATE_US:
                    late.set()
            yield item
        raise ValueError('missing SSC2 end')

    if not opts.dynamic:
        async def fixtures():
            async for record in incoming():
                if isinstance(record, bytes):
                    yield record[:9] + record[HEADER.size:]

        report = await av_trial(opts, fixtures())
        return dict(**report, ssc2=track.report(), protocol=protocol)

    timeout_pair = getattr(opts, 'tcp_timeout', False) and opts.role == 'join'
    pair = (opts.slow and opts.role == 'join') or timeout_pair
    inject = opts.slow and listener == 'B'
    async with native(opts.decoder, '--dynamic', str(media['width']), str(media['height']),
                      opts.color, listener, slow=inject) as proc:
        trace = FeedbackTrace(opts.fps)
        async def collect():
            count = 0
            previous = 0
            while True:
                line = await proc.stdout.readline()
                require(line.endswith(b'\n') and len(line) <= MAX_NATIVE_RECEIPT,
                        'missing or oversized native playback receipt')
                obj = json.loads(line, object_pairs_hook=unique)
                if obj['op'] == 'receipt':
                    require(ending)
                    return obj, count
                require(len(line) <= 16384 and obj['op'] == 'playback' and set(obj) == {
                    'op', 'generation', 'received_pts_us', 'decoded_pts_us',
                    'selected_pts_us', 'pending', 'resyncs'})
                require(number(obj['generation'], 1))
                if ending or obj['generation'] != track.generation:
                    continue
                selected, decoded, received = (obj[k + '_pts_us'] for k in ('selected', 'decoded', 'received'))
                require(all(number(n, -1) for n in (selected, decoded, received)))
                require(selected <= decoded <= received <= track.last_video)
                require(number(obj['pending'], 0, 4096) and number(obj['resyncs'], 0, 2**31 - 1))
                now = time.monotonic()
                if now - previous < .1:
                    continue
                count = trace.add(obj, track, now)
                previous = now
                if feedback:
                    await feedback(obj, count)

        async with asyncio.TaskGroup() as tasks:
            output = tasks.create_task(collect())
            async for record in incoming():
                await send(proc, record)
        item, count = output.result()
        tail, err = await asyncio.wait_for(proc.communicate(), 5)
        require(not tail and not err and proc.returncode == 0 and (pair or count),
                f'native exit={proc.returncode}, stderr bytes={len(err)}, feedback={count}')
        report = track.report(allow_empty=pair)
        result = receipt(item, listener, report, seconds=opts.seconds)
        verify_final_timeline(result, report)
        verify_audio_buckets(result, listener, track, opts.seconds)
        if timeout_pair:
            require(result['first_pts_us'] == first_video, 'native first picture mismatch')
        if not pair:
            require(audio_contract(result, listener), 'incomplete audio or selection')
            if opts.role == 'check' and opts.seconds == 48:
                require(audible_tail(result), 'missing final-second input or playback tones')
        if not inject:
            require(result['slow_frames'] == result['stall_ms'] == 0, 'unexpected test injection')
        elif not pair:
            require(delay_observed(result), 'incomplete decoder delay or recovery')
        return dict(listener=listener, media=media, protocol=protocol, feedback=count, ssc2=report,
                    native=result, feedback_ms_generation_rx_dec_sel_pending_resyncs_late=trace.rows)


async def route_index(opts, native, local):
    async with native(opts.decoder, '--route-index', local['ip'], opts.peer, str(local['prefix'])) as proc:
        data, err = await asyncio.wait_for(proc.communicate(), 3)
        require(not proc.returncode and not err)
        obj = json.loads(data, object_pairs_hook=unique)
        require(set(obj) == {'index'} and number(obj['index'], 1, 2**32 - 1))
        return obj['index']


async def neighbor(opts, native, local, index):
    require(number(index, 1, 2**32 - 1))
    async with native(opts.decoder, '--neighbor', local['ip'], opts.peer, str(local['prefix']), str(index)) as proc:
        data, err = await asyncio.wait_for(proc.communicate(), 3)
        require(not proc.returncode and not err)
        obj = json.loads(data, object_pairs_hook=unique)
        require(set(obj) == {'changed', 'resolved'} and all(type(x) is bool for x in obj.values()))
        require(not (obj['changed'] and obj['resolved']))
        return obj


async def await_application(opts, native, local, worker, start, index):
    event = control(await worker.read(12))
    quiet = getattr(opts, 'tcp_timeout', False)
    if quiet:
        require(event['op'] == 'neighbor' and
                time.monotonic() - start >= synthetic.worker.ATTEMPT - .01,
                'missing TCP deadline or neighbor request')
    if event['op'] == 'neighbor':
        status = await neighbor(opts, native, local, index)
        require(not status['changed'], 'source interface changed')
        await worker.send('neighbor', **status)
        event = control(await worker.read(12))
    require(event['op'] == 'waiting' and event['protocol'] in ('tcp', 'quic'))
    if quiet:
        require(event['protocol'] == 'quic', 'missing automatic QUIC fallback')
    return event['protocol']


def finished(worker, report, dynamic, protocol):
    code = worker.proc.returncode
    require(type(code) is int and code == 0 and protocol in ('tcp', 'quic'))
    require(worker.proc.stdout.at_eof(), 'trailing worker output')
    if not dynamic:
        require(number(report['keys'], 1) and report['keys'] == report['ssc2']['keys'])
    return dict(report, protocol=protocol, worker_exit=code)


async def join(opts, media, native, av_trial, local, invite, who, late=None, *, start_on=None):
    session = secrets.token_hex(16)
    quiet = getattr(opts, 'tcp_timeout', False)
    hold = getattr(opts, 'hold_receipts', False)
    if quiet or hold:
        import windows_cast_quiet
        target = synthetic.worker.Invite.parse(invite)
        require(quiet != hold and not opts.slow and target.ip == opts.peer)
        if quiet:
            require(target.tcp and target.udp)
            require((not opts.dynamic and who == 'A') or
                    (opts.dynamic and opts.seconds == 16 and opts.listener == 'both' and who in ('A', 'B')))
        else:
            require(opts.dynamic and opts.seconds == 48 and opts.listener == 'both' and who in ('A', 'B'))
        process = windows_cast_quiet.process(opts, local, synthetic.Process)
    else:
        process = embedded(opts.package)()
    async with process as worker:
        initialized = await prepare(worker)
        if start_on is not None:
            # Initializing B is local only. Pin its interface and begin its
            # separate first attempt after A actually crosses 3.5 s.
            await asyncio.wait_for(start_on.wait(), 120)
        index = await route_index(opts, native, local)
        start = time.monotonic()
        await worker.send('join', **local, version=2, session=session, invite=invite, name='synthetic')
        async with asyncio.timeout(12):
            protocol = await await_application(opts, native, local, worker, start, index)
        dial = round((time.monotonic() - start) * 1000, 1)
        async with asyncio.timeout(50):
            while True:
                approved = control(await worker.read(50))
                if approved['op'] not in ('deferred', 'pending'):
                    break
            require(approved['op'] == 'approved' and approved['protocol'] == protocol)

        async def records():
            yield approved
            while True:
                data = await worker.read(60)
                if data[:1] == b'{':
                    yield control(data)
                else:
                    yield data

        async def feedback(obj, seq):
            await worker.write(wire(dict(**obj, seq=seq, session=session)))

        result = await consume(opts, media, native, av_trial, who, records(), feedback, late)
    require(result['protocol'] == protocol)
    return finished(worker, dict(**result, initialized_ms=initialized, dial_ms=dial), opts.dynamic, protocol)


class Audience:
    """Admit only the preset synthetic peer. Never approve by display name alone."""
    def __init__(self, opts):
        self.peer = opts.peer
        self.limit = 2 if opts.dynamic else 1
        self.status = {}
        self.protocols = []
        self.events = []
        self.started = asyncio.Event()

    def plan_receipt(self, plan):
        # Count only events already observed, before the matching joined.
        return (plan['revision'], plan['generation'], plan['target_bps'], plan['fps'],
                plan['request_idr'], plan['suspended'], plan['probe'], len(self.events))

    async def update(self, worker, obj):
        op, ticket = obj['op'], obj['id']
        require(re.fullmatch('[0-9a-f]{32}', ticket))
        prior = self.status.get(ticket)
        if op == 'request':
            if (obj['ip'] != self.peer or obj['name'] != 'synthetic' or prior is not None
                    or len(self.status) >= self.limit or obj['protocol'] not in ('tcp', 'quic')):
                await worker.send('deny', id=ticket)
                raise ValueError('unexpected synthetic viewer')
            self.protocols.append(obj['protocol'])
        elif op == 'deferred':
            require(prior in ('request', 'pending'))
        elif op == 'pending':
            require(prior == 'deferred')
        elif op == 'joined':
            require(prior in ('request', 'pending'))
            self.started.set()
        elif op == 'paused':
            require(prior in ('joined', 'resumed'))
        elif op == 'resumed':
            require(prior in ('joined', 'resumed', 'paused'))
        else:
            require(op == 'left' and prior in ('joined', 'resumed', 'paused'))
        self.status[ticket] = op
        self.events.append((list(self.status).index(ticket) + 1, op))
        if op in ('request', 'pending'):
            await worker.send('allow', id=ticket)


async def host(opts, media, native, av_trial, local):
    seal = synthetic.seal.sender(opts.public)
    session = secrets.token_hex(16)
    audience = Audience(opts)
    track = Timeline(opts.dynamic)
    plans = []
    local_source = LocalSource()
    completed = False
    metrics = {}
    async with prepared(opts.package) as (worker, initialized), encoder(opts, media, native, metrics) as (proc, config):
        await worker.write(wire(dict(**config, **local, session=session)))
        ready = control(await worker.read(12))
        require(ready['op'] == 'ready' and ready['session'] == session)
        invitation(ready['invite'], local['ip'], media)
        await send(proc, dict(op='arm'))
        seal(ready['invite'])

        async def responses():
            while True:
                obj = control(await worker.read(240))
                op = obj['op']
                if op == 'end':
                    require(completed and obj['reason'] == 'stopped')
                    return
                if op not in ('audio_ack', 'video_plan', 'sealed'):
                    await audience.update(worker, obj)
                    continue
                obj = acknowledgement(obj, session)
                if op == 'video_plan':
                    local_source.plan(obj)
                    plans.append(audience.plan_receipt(obj))
                if not completed:
                    await send(proc, obj)

        async def source():
            # Drain source control events even while waiting for approval.
            generation = 0
            async for item in encoder_records(proc, metrics, local_source):
                if isinstance(item, dict):
                    if item['op'] == 'audio_state':
                        track.change(dict(item, op='audio', generation=track.generation))
                    await worker.write(wire(dict(item, session=session)))
                    continue
                require(audience.started.is_set(), 'media before approval')
                measured, _ = local_source.measure(item)
                _, _, gen, _ = HEADER.unpack_from(measured)
                if gen != generation:
                    require(gen > generation)
                    generation = gen
                    track.generation, track.start = gen, -1
                track.add(measured)
                await worker.write(item)
                yield measured[:9] + measured[HEADER.size:]

        async def begin():
            await asyncio.wait_for(audience.started.wait(), 225)
            await send(proc, dict(op='begin'))

        # C++ owns the source clock and gate. D and the encoder can both
        # initiate messages. Keep D's control reader alive through stop.
        track.generation = 1
        async with asyncio.TaskGroup() as tasks:
            received = tasks.create_task(responses())
            tasks.create_task(begin())
            if opts.dynamic:
                async for _ in source():
                    pass
                report = dict(media=media)
            else:
                report = await av_trial(opts, source())
            await asyncio.sleep(.75)
            completed = True
            await seal_source(proc, config, metrics)
            if not received.done():
                await worker.send('stop')
            await asyncio.wait_for(received, 5)
        require(audience.status and all(op == 'left' for op in audience.status.values()))
    result = dict(**report, **metrics, ssc2=track.report(), initialized_ms=initialized,
                  audience=audience.events, protocols=audience.protocols, plans=plans)
    return finished(worker, result, opts.dynamic, audience.protocols[0])


@asynccontextmanager
async def prepared(package):
    # Cold initialization must not consume a source's 2 s audio ACK budget.
    async with embedded(package)() as worker:
        yield worker, await prepare(worker)


async def run(opts, media, native, av_trial):
    if opts.role == 'check':
        metrics = {}
        async with encoder(opts, media, native, metrics) as (proc, config):
            if not opts.dynamic:
                # Simulate a ready event arriving after the mix ACK timeout.
                try:
                    await read(proc, 2.1)
                except TimeoutError:
                    metrics['delayed_ready_ms'] = 2100
                else:
                    raise ValueError('source control or media before ready')
            await send(proc, dict(op='arm'))
            result = await consume(opts, media, native, av_trial, opts.listener,
                                   offline(proc, media, opts.listener, metrics, config))
            if opts.dynamic:
                start = (result['native']['first_pts_us'] + 9999) // 10000 * 480
                spans = [(max(start, left * 48000), right * 48000)
                         for left, right in ((1, 3), (3, 5), (5, 7), (9, opts.seconds))
                         if start < right * 48000]
                require([(s['first_frame'], s['end_frame']) for s in result['ssc2']['audio_spans']]
                        == spans, 'unexpected PCM hole or overlap')
            else:
                require(result['ssc2']['audio_frames'] == 6 * 48000)
            result['protocol'] = 'offline'
            return dict(**result, **metrics)
    local = local_network(opts)
    if opts.role == 'host':
        return await host(opts, media, native, av_trial, local)
    require(opts.role == 'join')
    text = synthetic.seal.receive()
    invitation(text, opts.peer, media)
    if opts.listener != 'both':
        return await join(opts, media, native, av_trial, local, text, opts.listener)
    late = asyncio.Event()
    async with asyncio.TaskGroup() as tasks:
        first = tasks.create_task(join(opts, media, native, av_trial, local, text, 'A', late))
        if getattr(opts, 'tcp_timeout', False):
            second = tasks.create_task(join(opts, media, native, av_trial, local, text, 'B', start_on=late))
        else:
            await asyncio.wait_for(late.wait(), 120)
            second = tasks.create_task(join(opts, media, native, av_trial, local, text, 'B'))
    return {'A': first.result(), 'B': second.result()}
