"""One IPv4 cast. The parent owns discovery, capture, playback and consent.

stdin/stdout and each encrypted stream carry u32be length + UTF-8 JSON or
SSC2 I/V/A packets (u64be PTS, generation, mix revision + Annex B / s16le).
On the wire SSC2 negotiates Sunshine video and reliable O (Opus) audio
together. SSC1 is explicit receive-only.
The network never dispatches local commands. No session state survives exit.
"""
import asyncio
from collections import deque
from contextlib import AsyncExitStack, ExitStack, asynccontextmanager, suppress
from dataclasses import dataclass
from math import ceil, isfinite, isqrt
from datetime import datetime, timedelta, timezone
import errno
import hashlib
import importlib.util
import ipaddress
import json
import logging
import mmap
import os
from pathlib import Path
import re
import secrets
import socket
import ssl
import struct
import sys
import tempfile
import threading
import time
import unicodedata

from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.asyncio.server import QuicServer
from aioquic.buffer import Buffer
from aioquic.quic import events
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.connection import QuicConnection
from aioquic.quic.packet import QuicProtocolVersion, pull_quic_header
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

ALPN = 'seriousshot-cast/2'
LEGACY_ALPN = 'seriousshot-cast/1'
SUNSHINE = 'sunshine-hevc-1'
OPUS = 'opus-48k-stereo-96-cbr-10-v1'
FIRST_PICTURE = 12.
VIDEO_QUEUE = 6
VIDEO_RECEIPTS = 128
VIDEO, AUDIO = 3, 7  # QUIC server-initiated unidirectional stream IDs
MAX_PACKET = 16 * 1024 * 1024
MAX_CONTROL = 4096
MAX_BACKLOG = MAX_PACKET + 512 * 1024
MAX_AGE = 1.5
MAX_PEERS = 64
APPROVAL = 45
ATTEMPT = 3
HEARTBEAT = 2
LIVENESS = 8
LENGTH = struct.Struct('!I')
MEDIA = struct.Struct('!cQ')  # SSC1 receive and test fixture digests only.
LOCAL_AUDIO = struct.Struct('!cQ')  # Host pipe only. Never an SSC2 wire record.
SSC2 = struct.Struct('!cQQQ')
OPUS_HEADER = struct.Struct('!BHH')  # reset/end flags, skip, valid stereo samples
OPUS_WIRE = LENGTH.size + SSC2.size + OPUS_HEADER.size + 120
OPUS_SAMPLES, OPUS_DELAY = 480, 120
FRAGMENT = struct.Struct('!cQQII')
WIRE = 16 * 1024
MAX_NUMBER = 2**53 - 1
RESERVE = 64 * 1024
MAX_ITEMS = 384
# On Windows with Python 3.12 a whole LAN round trip can fit in one
# monotonic() tick. Recovery needs measured, positive heartbeat and probe times.
NOW = time.perf_counter if sys.platform == 'win32' else time.monotonic


def _video_path_time():
    # SendPath uses asyncio.timeout_at(). Its deadlines belong to the loop clock.
    return asyncio.get_running_loop().time()


def number(value, minimum=0, maximum=MAX_NUMBER):
    require(type(value) is int and minimum <= value <= maximum)
    return value


def binding_id(value):
    require(isinstance(value, str) and re.fullmatch('[0-9a-f]{32}', value))
    return value


def fields(item, *expected):
    require(set(item) == {'op', *expected})


def checked_media(media, dynamic):
    require(set(media) == {'width', 'height', 'bits', 'chroma', 'color', 'audio'})
    w, h, bits, chroma, color, audio = (media[k] for k in
        ('width', 'height', 'bits', 'chroma', 'color', 'audio'))
    require(all(type(n) is int for n in (w, h, bits, chroma)))
    require(1 <= w <= 16384 and 1 <= h <= 16384 and bits in (8, 10)
            and chroma in (420, 444) and color in ('pq', 'p3', '709') and type(audio) is bool)
    require(color != 'pq' or bits == 10)
    if dynamic:
        require(not ((w | h) & 1) and chroma == 420 and audio and
                (bits, color) in ((8, '709'), (10, 'pq')))
    return w, h, bits, chroma, color, audio


def require(condition):
    if not condition:
        raise ValueError('invalid cast record')


class IdentityError(Exception):
    pass


class UnsupportedVideo(Exception):
    pass


def wire_profile(video):
    return dict(video_profile=SUNSHINE, audio_profile=OPUS) if video else {}


def matches_profile(item, profile):
    return {k: item[k] for k in ('video_profile', 'audio_profile') if k in item} == profile


def load_video():
    # Python -I omits the entry script's directory. Resolve this sibling and
    # its native dependency from the trusted installation layout explicitly.
    path = Path(__file__).resolve().with_name('ssm_transport.py')
    spec = importlib.util.spec_from_file_location('ssm_transport', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.native = module.Native()
    return module


def control(op, **fields):
    return json.dumps(dict(op=op, **fields), separators=(',', ':')).encode()


def unpack(data):
    require(len(data) <= MAX_CONTROL and data.startswith(b'{'))
    def unique(pairs):
        result = dict(pairs)
        require(len(result) == len(pairs))
        return result
    item = json.loads(data.decode('utf-8'), object_pairs_hook=unique)
    require(isinstance(item, dict) and isinstance(item['op'], str))
    return item


def frame(data):
    require(0 < len(data) <= MAX_PACKET)
    return LENGTH.pack(len(data)) + data


async def receive(reader, limit=MAX_CONTROL):
    size, = LENGTH.unpack(await reader.readexactly(4))
    require(0 < size <= limit)
    return await reader.readexactly(size)


def output(data):
    buf = memoryview(frame(data))
    while buf:
        written = os.write(1, buf)
        if not written:
            raise BrokenPipeError()
        buf = buf[written:]


def emit(op, **fields):
    output(control(op, **fields))


def display_name(name):
    name = unicodedata.normalize('NFC', name.strip())
    require(1 <= len(name) <= 64 and all(
        unicodedata.category(c) not in ('Cc', 'Cs', 'Zl', 'Zp')
        and unicodedata.bidirectional(c) not in ('RLO', 'LRO', 'LRE', 'RLE', 'PDF', 'FSI', 'PDI', 'LRI', 'RLI')
        for c in name))
    return name


def unicast(ip):
    require(isinstance(ip, str))
    addr = ipaddress.IPv4Address(ip)
    first = int(addr) >> 24
    require(str(addr) == ip and 0 < first < 224 and first != 127)
    return addr


class Interface:
    def __init__(self, ip, prefix, index=0):
        local = unicast(ip)
        require(type(prefix) is int and 1 <= prefix <= 32)
        self.network = ipaddress.IPv4Network((ip, prefix), strict=False)
        require(self.usable(local))
        self.ip = ip
        self.index = number(index, 0, 2**31 - 1)

    def usable(self, address):
        # Only the attached subnet has known boundaries. Point-to-point
        # links and single-host routes have no reserved endpoint addresses.
        net = self.network
        return net.prefixlen >= 31 or address not in (net.network_address, net.broadcast_address)

    def accepts(self, ip):
        try:
            return ip != self.ip and self.usable(unicast(ip))
        except ValueError:
            return False

    def source(self, ip, port, scope=None):
        require(self.accepts(ip))
        # Leave the probe unbound so the kernel must select its own source.
        # UDP connect does not send a packet.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            if scope:
                probe.setsockopt(socket.IPPROTO_IP, *scope)
            probe.connect((ip, port))
            return probe.getsockname()[0]

    def check_route(self, ip, port):
        require(self.source(ip, port) == self.ip)

    def video_route(self, sock):
        """Check an approved peer using this media socket's own egress policy."""
        scope = None

        def check(ip, port):
            nonlocal scope
            number(port, 1, 65535)
            require(sock.getsockname()[0] == self.ip)
            if self.source(ip, port, scope) == self.ip:
                return
            # Once scoped, never validate a retry against an unscoped route.
            require(scope is None and self.index)
            if sys.platform == 'darwin':
                option = getattr(socket, 'IP_BOUND_IF', 25), struct.pack('=I', self.index)
            elif sys.platform == 'win32':
                option = getattr(socket, 'IP_UNICAST_IF', 31), struct.pack('!I', self.index)
            else:
                raise ValueError('unsupported interface scope')
            require(self.source(ip, port, option) == self.ip)
            sock.setsockopt(socket.IPPROTO_IP, *option)
            scope = option

        return check


class Invite:
    def __init__(self, ip, tcp, udp, media, room, pin, secret, version=2):
        unicast(ip)
        require(all(p == 0 or 1024 <= p <= 65535 for p in (tcp, udp)) and (tcp or udp))
        self.version = number(version, 1, 2)
        self.alpn = ALPN if version == 2 else LEGACY_ALPN
        w, h, bits, chroma, color, audio = checked_media(media, version == 2)
        require(re.fullmatch('[0-9a-f]{32}', room) and re.fullmatch('[0-9a-f]{64}', pin)
                and re.fullmatch('[0-9a-f]{64}', secret))
        self.ip, self.tcp, self.udp = ip, tcp, udp
        self.room, self.pin, self.secret = room, pin, secret
        self.media = dict(width=w, height=h, bits=bits, chroma=chroma, color=color, audio=audio)
        self.public = f'SSC{version}-{ip}-{tcp}-{udp}-{w}x{h}-{bits}-{chroma}-{color}-{int(audio)}-{room}-{pin}'

    def text(self):
        return f'SeriousShot  {self.ip}  {self.public}-{self.secret}'

    @classmethod
    def parse(cls, text):
        require(len(text) <= 1024)
        words = text.split()
        key = words[-1]
        version, ip, tcp, udp, size, bits, chroma, color, audio, room, pin, secret = key.split('-')
        require(version in ('SSC1', 'SSC2') and (len(words) == 1 or words[:-1] == ['SeriousShot', ip]))
        w, h = size.split('x')
        media = dict(width=int(w), height=int(h), bits=int(bits), chroma=int(chroma),
                     color=color, audio=audio == '1')
        invite = cls(ip, int(tcp), int(udp), media, room, pin, secret, int(version[-1]))
        require(key == invite.public + '-' + secret)
        return invite


class Timeline:
    def __init__(self):
        self.last = {VIDEO: -1, AUDIO: -1}

    def validate(self, data):
        require(len(data) > MEDIA.size)
        kind, pts = MEDIA.unpack_from(data)
        require(kind in (b'I', b'V', b'A'))
        lane = AUDIO if kind == b'A' else VIDEO
        require(self.last[lane] <= pts < 2**63)
        if lane == AUDIO:
            require((len(data) - MEDIA.size) % 4 == 0)
        else:
            require(data.startswith((b'\0\0\1', b'\0\0\0\1'), MEDIA.size))
            require(self.last[VIDEO] < pts and (self.last[VIDEO] >= 0 or kind == b'I'))
        self.last[lane] = pts
        return lane, pts


def tls_context(server, alpn=ALPN):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if server else ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_3
    context.set_alpn_protocols([alpn])
    if server:
        context.num_tickets = 0
    else:
        # Trust only the out-of-band SHA-256 pin, checked before application writes.
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
    return context


def quic_config(server, alpn=ALPN):
    return QuicConfiguration(is_client=not server, alpn_protocols=[alpn],
        supported_versions=[QuicProtocolVersion.VERSION_1],
        initial_rtt=.030, idle_timeout=LIVENESS, congestion_control_algorithm='cubic',
        migrate_to_preferred_address=False, max_data=8192 if server else 2 * 1024 * 1024,
        max_stream_data=4096 if server else 1024 * 1024, verify_mode=ssl.CERT_NONE)


def issue(ip):
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, 'SeriousShot Cast')])
    now = datetime.now(timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - timedelta(minutes=1)).not_valid_after(now + timedelta(days=1))
            .add_extension(x509.SubjectAlternativeName([x509.IPAddress(unicast(ip))]), False)
            .sign(key, hashes.SHA256()))
    tls = tls_context(True)
    # CPython's TLS server accepts only a pathname. Use a pipe on Mac and
    # a password-encrypted temporary identity on Windows, removed before bind.
    pem = cert.public_bytes(serialization.Encoding.PEM)
    if os.name == 'posix':
        with ExitStack() as stack:
            paths = []
            for blob in (pem, key.private_bytes(serialization.Encoding.PEM,
                    serialization.PrivateFormat.PKCS8, serialization.NoEncryption())):
                r, w = os.pipe()
                stack.callback(os.close, r)
                with os.fdopen(w, 'wb') as out:
                    out.write(blob)
                paths.append('/dev/fd/' + str(r))
            tls.load_cert_chain(*paths)
    else:
        password = secrets.token_hex(32).encode()
        pem += key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                 serialization.BestAvailableEncryption(password))
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'cast.pem'
            path.write_bytes(pem)
            tls.load_cert_chain(str(path), password=password)
    config = quic_config(True)
    config.certificate, config.private_key = cert, key
    return tls, config, cert.fingerprint(hashes.SHA256()).hex()


class Tcp:
    kind = 'tcp'

    def __init__(self, reader, writer, alpn=ALPN):
        self.inputs = {0: reader}
        self.writer = writer
        self.peer = writer.get_extra_info('peername')
        self.local = writer.get_extra_info('sockname')
        self.tls = writer.get_extra_info('ssl_object')
        if (self.tls.version() != 'TLSv1.3' or self.tls.selected_alpn_protocol() != alpn
                or self.tls.session_reused):
            raise IdentityError()
        writer.transport.set_write_buffer_limits(high=256 * 1024, low=64 * 1024)

    def fingerprint(self):
        return hashlib.sha256(self.tls.getpeercert(binary_form=True)).hexdigest()

    def pending(self):
        return self.writer.transport.get_write_buffer_size()

    def submit(self, raw, lane):
        self.writer.write(raw)

    async def send(self, data, lane=0):
        self.submit(frame(data), lane)
        async with asyncio.timeout(MAX_AGE):
            await self.writer.drain()

    def close(self):
        self.writer.close()


class Quic(QuicConnectionProtocol):
    kind = 'quic'

    def __init__(self, *args, host=None, peer=None, alpn=ALPN, **kwargs):
        super().__init__(*args, **kwargs)
        self.host, self.peer, self.alpn = host, peer, alpn
        self.inputs = {lane: asyncio.StreamReader() for lane in ((0,) if host else (0, VIDEO, AUDIO))}
        self.established = asyncio.Event()
        self.ready = self.reply = False
        self.dial_error = None

    def datagram_received(self, data, addr):
        if self.peer is not None and self.peer != addr:
            return
        self.peer, self.reply = addr, True
        super().datagram_received(data, addr)

    def error_received(self, exc):
        if not self.host:
            self.dial_error = exc
            self.fail()

    def fail(self):
        self.established.set()
        for reader in self.inputs.values():
            reader.feed_eof()
        if not self._quic.is_closing():
            self.close(error_code=0x100)

    def quic_event_received(self, event):
        if isinstance(event, events.HandshakeCompleted):
            if (event.early_data_accepted or event.session_resumed or event.alpn_protocol != self.alpn
                    or self._quic._version != QuicProtocolVersion.VERSION_1):
                self.dial_error = IdentityError()
                return self.fail()
            self.local = self._transport.get_extra_info('sockname')
            self.ready = True
            self.established.set()
            if self.host:
                self.host.accept(self)
        elif isinstance(event, events.StreamDataReceived):
            reader = self.inputs.get(event.stream_id)
            limit = MAX_BACKLOG if event.stream_id else RESERVE
            if (not self.ready or reader is None or reader.at_eof() or event.end_stream
                    or len(reader._buffer) + len(event.data) > limit):
                return self.fail()
            reader.feed_data(event.data)
        elif isinstance(event, (events.ConnectionTerminated, events.StreamReset, events.StopSendingReceived)):
            self.fail()

    def fingerprint(self):
        chain = self._quic.tls.peer_certificates
        if len(chain) != 1:
            raise IdentityError()
        return chain[0].fingerprint(hashes.SHA256()).hex()

    def pending(self):
        # aioquic 1.10 retains bytes even after releasing them to the UDP socket.
        return sum(len(stream.sender._buffer) for stream in self._quic._streams.values())

    def submit(self, raw, lane):
        self._quic.send_stream_data(lane, raw)
        self.transmit()

    async def send(self, data, lane=0):
        require(self.ready and not self._quic.is_closing() and self.pending() < MAX_BACKLOG)
        self.submit(frame(data), lane)


def cleanup(action, *args):
    # Synchronous teardown only. A failed close cannot undo admission,
    # mask cancellation or skip the remaining resources.
    with suppress(Exception):
        action(*args)


class Endpoint(QuicServer):
    def __init__(self, host, config):
        self.host = host
        self.registered = set()
        self.retired = False
        super().__init__(configuration=config, retry=True,
            create_protocol=lambda *a, **kw: Quic(*a, host=host, **kw))

    def retire(self):
        self.retired = True
        # QuicServer.close() would stop at the first failing protocol.
        for protocol in set(self._protocols.values()) - self.registered:
            cleanup(protocol.close)
        if not self.registered:
            self._protocols.clear()
            try:
                self._transport.close()
            except Exception:
                cleanup(self._transport.abort)

    def release(self, link):
        self.registered.remove(link)
        if self.retired and not self.registered:
            self.retire()

    def datagram_received(self, data, addr):
        if not self.host.interface.accepts(addr[0]):
            return
        draining = self.retired or self.host.stopping
        if draining or len(self._protocols) >= MAX_PEERS * 8:
            try:
                header = pull_quic_header(Buffer(data=data),
                    host_cid_length=self._configuration.connection_id_length)
            except ValueError:
                return
            # The server's generic path can send Version Negotiation or Retry
            # before looking up the CID. A retired socket serves members only.
            protocol = self._protocols.get(header.destination_cid)
            if (protocol is not None and protocol.peer == addr and
                    (not draining or protocol in self.registered)):
                protocol.datagram_received(data, addr)
            return
        super().datagram_received(data, addr)


def udp_socket(ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for opt in (socket.SO_SNDBUF, socket.SO_RCVBUF):
            for size in (2 * 1024 * 1024, 512 * 1024, 256 * 1024):
                try:
                    s.setsockopt(socket.SOL_SOCKET, opt, size)
                    break
                except OSError:
                    continue
        s.bind((ip, 0))
        s.setblocking(False)
        return s
    except BaseException:
        s.close()
        raise


async def cancel(*tasks):
    for task in tasks:
        task.cancel()
    await asyncio.gather(*tasks, return_exceptions=True)


# SSC2: validate the same Annex B subset as the native queue. An I marker
# alone is insufficient to anchor a newly approved or recovering viewer.
def check_video(packet, key):
    start = SSC2.size
    parameters = 0
    picture = False
    while start < len(packet):
        if packet.startswith(b'\0\0\1', start):
            start += 3
        else:
            require(packet.startswith(b'\0\0\0\1', start))
            start += 4
        require(start + 3 <= len(packet) and not (packet[start] & 128) and packet[start+1] & 7)
        nal = packet[start] >> 1
        if 32 <= nal <= 34:
            parameters |= 1 << (nal - 32)
        if nal < 32:
            require((nal in (19, 20)) == key and (not key or parameters == 7))
            picture = True
        end = packet.find(b'\0\0\1', start + 2)
        if end < 0:
            break
        next_start = end - int(packet[end-1] == 0)
        require(next_start > start + 2)
        start = next_start
    require(picture)


def atomic(data):
    require(SSC2.size < len(data) <= MAX_PACKET)
    kind, pts, generation, revision = SSC2.unpack_from(data)
    number(pts)
    number(generation, 1)
    if kind == b'A':
        number(revision, 1)
        count = len(data) - SSC2.size
        require(count <= 3840 and count % 4 == 0)
    else:
        require(kind in (b'I', b'V') and revision == 0)
        check_video(data, kind == b'I')
    return kind, pts, generation, revision


def local_media(data):
    """Validate the native source record, retaining its evidence off the wire."""
    require(SSC2.size < len(data) <= MAX_PACKET)
    if data[:1] == b'a':
        _, evidence = LOCAL_AUDIO.unpack_from(data)
        data = data[LOCAL_AUDIO.size:]
        kind, pts, source, revision = atomic(data)
        require(kind == b'A')
        number(evidence, 0, pts)
    else:
        tag, pts, source, evidence = SSC2.unpack_from(data)
        require(tag in (b'i', b'v'))
        number(evidence)
        data = SSC2.pack(tag.upper(), pts, source, 0) + memoryview(data)[SSC2.size:]
        kind, pts, source, revision = atomic(data)
    return data, kind, pts, source, revision, evidence


def audio_snapshot(item):
    revision = number(item['revision'])
    pts = number(item['pts'])
    enabled = item['enabled']
    require(type(enabled) is bool and (revision or not (enabled or pts)))
    return dict(revision=revision, pts=pts, enabled=enabled)


class Assembly:
    """One incomplete video per stream. Never splice prefixes across restarts."""
    def __init__(self):
        self.last = 0
        self.reset()

    def reset(self):
        self.key = None
        self.buf = bytearray()

    def append(self, data, generation):
        require(FRAGMENT.size < len(data) <= WIRE-4)
        kind, epoch, seq, total, offset = FRAGMENT.unpack_from(data)
        number(epoch, 1)
        number(seq, 1)
        count = len(data) - FRAGMENT.size
        require(kind == b'F' and SSC2.size < total <= MAX_PACKET and offset + count <= total)
        if epoch < generation:
            return None
        require(epoch == generation and seq > self.last)
        if self.key is None:
            require(not offset)
            self.key = (epoch, seq, total)
        require(self.key == (epoch, seq, total) and offset == len(self.buf))
        self.buf.extend(data[FRAGMENT.size:])
        if len(self.buf) == total:
            packet = bytes(self.buf)
            require(packet[:1] in (b'I', b'V') and SSC2.unpack_from(packet)[2] == epoch)
            self.last = seq
            self.reset()
            return packet


class Pulse:
    """Each direction has its own outstanding challenges and absolute deadline."""
    def __init__(self):
        self.last = self.sent = NOW()
        self.seq = self.seen = 0
        self.outstanding = {}
        self.samples = deque(maxlen=5)

    def ping(self, now, clean=True):
        require(now < self.last + LIVENESS)
        if now < self.sent + HEARTBEAT:
            return None
        self.sent = now
        self.seq = number(self.seq+1)
        self.outstanding = {k: v for k, v in self.outstanding.items() if now-v[0] < LIVENESS}
        self.outstanding[self.seq] = now, clean
        return self.seq

    def accept(self, seq, now):
        number(seq, 1)
        record = self.outstanding.pop(seq, None)
        if not record or now-record[0] >= LIVENESS or now >= self.last + LIVENESS:
            return
        self.last = now
        if record[1]:
            self.samples.append((now, now-record[0]))
        self.outstanding = {k: v for k, v in self.outstanding.items() if k > seq}
        return True

    def rtt(self, now, through=None):
        latest = now if through is None else min(now, through)
        return min((r for t,r in self.samples if t <= latest and now-t < 10), default=0.)


class Playback:
    """Feedback is progress in a media timeline, never a remote clock reading."""
    def __init__(self):
        self.seq = 0
        self.reset()

    def reset(self):
        self.pts = (-1, -1, -1)
        self.pending = self.resyncs = 0
        self.at = -float('inf')
        self.first = None
        self.sampled = self.seq
        self.watermarks = deque(maxlen=52)  # Two seconds at the 40 ms admission limit.

    def update(self, item, now, generation, first, last):
        seq = number(item['seq'], 1)
        epoch = number(item['generation'], 1)
        if epoch != generation or seq <= self.seq:
            return False
        pts = tuple(number(item[k + '_pts_us'], -1) for k in ('received','decoded','selected'))
        require(last >= pts[0] >= pts[1] >= pts[2])
        require(all(t == -1 or first is not None and t >= first for t in pts))
        require(all(t >= prior for t, prior in zip(pts, self.pts)))
        if now-self.at < .04:
            return False
        pending = number(item['pending'], 0, 4096)
        resyncs = number(item['resyncs'], self.resyncs, 2**31-1)
        if now-self.at > 1:
            self.watermarks.clear()
        while self.watermarks and now-self.watermarks[0][0] > 2:
            self.watermarks.popleft()
        self.watermarks.append((now, pts[0]))
        self.seq, self.at, self.pts, self.first = seq, now, pts, first
        self.pending, self.resyncs = pending, resyncs
        return True

    def _late(self, fps, confirm=False):
        if self.pending > max(8, fps // 2):
            return True
        received, decoded, selected = self.pts
        # Leave room for the viewer's intentional 250ms playback buffer.
        origin = self.first if self.first is not None else received
        for progress, limit in ((decoded, 500000), (selected, 750000)):
            if received - max(origin, progress) <= limit:
                continue
            # A PTS jump can just be the first new picture after a still.
            # Only accepted reports can prove how long a picture has waited.
            if not confirm or any(progress < pts and self.at-at >= limit/1_000_000
                                  for at, pts in self.watermarks):
                return True
        return False

    def status(self, now, fps, suspended=False):
        # A live heartbeat proves nothing about playback. During a pause there
        # are deliberately no frames to select in the new generation.
        current = 0 <= now-self.at <= 1
        return current and (suspended or self.pts[2] >= 0), current and self._late(fps)

    def sample(self, now, fps):
        """Consume at most one report per budget window. Status stays read-only."""
        fresh, late = self.status(now, fps)
        new = self.seq != self.sampled
        self.sampled = self.seq
        evidence = new and (self._late(fps, confirm=True) if late else fresh)
        return fresh, late, evidence


PLAYBACK_FIELDS = ('seq', 'generation', 'received_pts_us', 'decoded_pts_us',
                   'selected_pts_us', 'pending', 'resyncs')


PCM = 48000 * 16 * 2
PCM_PREROLL = .250
PCM_PREROLL_BYTES = PCM // 32  # 250 ms of 48 kHz stereo s16le
PCM_PREROLL_ITEMS = 64
FLIGHT = 32768
PROBE_TOTAL = 24576  # whole host, including framing, at most once every 2s
MARK = 192          # compact SSC2 probe header and four-byte length fit even at MAX_PEERS
PIECE = 4096        # application wire bytes: resumed video fragment, PCM <= 3869
COALESCE = .004
SLOT = .002
LOCAL_DEADLINE = .95  # Leave the start inside the observed 1 s service window.
PAIR_LIFETIME = 3.5  # One 2 s interval and at most one original 1.5 s timeout.
PROBE_DRAIN_GRACE = .1  # Measured from the last start, within the 2-3 s probe interval.


@dataclass(frozen=True)
class Sample:
    # Per-window deltas. oldest includes unfinished data released into flight.
    delivered: int
    oldest: float
    fresh: bool = True
    decoder_late: bool = False
    backlog: int = 0
    rtt: float = 0.0  # recent unqueued control minimum, not a congested RTT
    video_net: int = 0
    video_wire: int = 0
    audio_wire: int = 0
    video_sent: int = 0
    udp_sent: int = 0  # Since the last sample, including abandoned AUs.
    video_sent_wire: int = 0  # Paired with video_sent at AU completion only.
    playback_evidence: bool = True  # A new healthy report or a confirmed stall.


@dataclass(frozen=True)
class Train:
    token: int
    at: float
    keys: tuple
    size: int
    scope: tuple
    prior: int  # fixed first token, even if the pair becomes ineligible mid-flight


@dataclass
class Recovery:
    """A partial recovery gets just the next round, never a rolling lease."""
    first: Train
    protected: bool
    blocked: bool = False


@dataclass(frozen=True)
class Reply:
    token: int
    first: float  # sender clock, ACK for leading 192-byte record
    last: float   # sender clock, validated cumulative ACK for final record
    rtt: float    # minimum of fresh clean control round trips
    key: object
    generation: int
    fresh: bool
    playable: bool


def elapsed(train, ack):
    return max(.0001,ack.last-ack.first,ack.last-train.at-ack.rtt)


def estimate(train, ack, now, piece=PIECE):
    """Return an upper bound for recovery, never the instantaneous true link speed."""
    if (not ack or ack.token!=train.token or not ack.fresh or
            not isfinite(ack.rtt) or not 0<ack.rtt<=1.5 or
            not train.at<ack.first<=ack.last<=now or now-train.at>1.5):
        return 0
    # Subtract only previously evidenced propagation. Keep a second guard against
    # ACK compression, and account for a complete media fragment before credit.
    gap = (train.size-MARK)*8/max(.0001,ack.last-ack.first)
    full = train.size*8/max(.0001,ack.last-train.at-ack.rtt)
    useful = min(gap,full)
    window = 8*FLIGHT/(ack.rtt+COALESCE+8*piece/useful)
    return min(useful,window)


def aggregate(train, valid):
    # Same clock origin as the FULL acknowledged record (including the marker).
    # Every completed peer contributes once. A missing tail contributes nothing.
    spans = sorted(elapsed(train,ack) for ack in valid)
    return max((i*train.size*8/span for i,span in enumerate(spans,1)),default=0)


def probe_size(count,live,want,reserve):
    """At most 24 KiB. For local recovery size one train to test one more slot."""
    full = PROBE_TOTAL//count
    if not live:
        return full
    required = (live+1)*want/(1-reserve)
    ticks = min(4,int((PROBE_TOTAL-MARK)*8/(SLOT*required)))
    if not ticks:
        return full
    # One marker of rounding margin for the whole train, not per participant.
    return min(full,max(2*MARK,ceil((ticks*SLOT*required/8+MARK)/count)))


class Receipts:
    """One host clock. Observe real media separately from probe/control traffic."""
    def __init__(self):
        self.bins = deque(maxlen=501)

    def add(self,now,count,healthy):
        index = int(now*500+1e-8)
        if self.bins and index==self.bins[-1][0]:
            _,prior,ok = self.bins.pop()
            count += prior
            healthy &= ok
        # The event loop samples at least every 5ms. A callback scheduled
        # late cannot certify the missing interval as healthy.
        if self.bins:
            previous, _, ok = self.bins[-1]
            if index-previous > 10 or index <= previous:
                self.bins.clear()
            else:
                for slot in range(previous+1, index):
                    self.bins.append((slot, 0, ok and healthy))
        self.bins.append((index,count,healthy))

    def read(self,now,train):
        # A full second, including this train and at least 15 frame periods.
        end = int(now*500+1e-8)
        start = end-499
        if (len(self.bins)<500 or self.bins[-500][0]!=start or self.bins[-1][0]!=end
                or train.at*500<start-1e-7):
            return None
        window = [0]*500
        for slot,count,healthy in self.bins:
            if slot>=start:
                if not healthy:
                    return None
                window[slot-start] = count
        # In every quarter require three distinct groups of 8 ms. Use the
        # lowest recurring rate. No extrapolation from a lone IDR or idle gap.
        recurring = min(sorted(sum(window[i:i+4]) for i in range(j,j+122,4))[-3]
                        for j in range(0,500,125))*1000
        return sum(window)*8,recurring


class HostTrace:
    """Host event loop only. No peer identifiers, remote records or media."""
    COUNTS = ('source_seen source_ok source_bytes source_idr source_pts_us '
              'queued cleared partial refused saturated queue_peak wait_us '
              'gate_denied blocked shards wire_bytes sent sent_bytes sent_idr sent_pts_us '
              'acked ack_bytes changes admissions switches transitions routes '
              'pressure slow late adjustments reason').split()
    REASONS = {'audio': 1, 'join': 2, 'leave': 3, 'rebuild': 4, 'encoder-failed': 5,
               'pressure': 6, 'all-parked': 7, 'raise': 8, 'device-trial': 9, 'resume': 10}

    def __init__(self, host, epoch):
        self.epoch = epoch
        # Take one wall-clock anchor per activation. Later clock corrections
        # cannot backdate an event into a sealed second.
        wall = time.time_ns()
        self.offset = wall - time.monotonic_ns()
        self.expected = wall // 1_000_000_000
        self.completed = deque(maxlen=8)
        self.uncertain = False
        # Histogram of queue lengths, not a history or a per-client log.
        self.depths = {}
        for member in host.members.values():
            self.depth(0, member.video_queued)
        self.live = dict(udp=int(bool(host.video)))
        self._state(host)
        self.bucket = self._new(self.expected, 1000 - wall // 1_000_000 % 1000)

    def _state(self, host):
        b = host.budget
        self.live.update(active=len(b.active), paused=len(b.active if b.frozen else b.paused),
                         generation=host.plan['generation'], revision=host.plan['revision'],
                         fps=host.plan['fps'], target_bps=host.plan['target_bps'])

    def _new(self, sec, span=1000):
        row = dict.fromkeys(self.COUNTS, 0)
        row.update(self.live, sec=sec, span_ms=span, queue_peak=max(self.depths, default=0))
        return row

    def slot(self):
        try:
            sec = (time.monotonic_ns() + self.offset) // 1_000_000_000
        except (OSError, OverflowError):
            # A diagnostic clock failure cannot retire a viewer or stop the
            # sender. Skip the uncertain interval instead of reporting zeros.
            self.uncertain = True
            return self.bucket
        if sec > self.bucket['sec']:
            if not self.uncertain:
                self.completed.append(self.bucket)
                # Bounded work even after an arbitrarily long scheduling gap.
                for skipped in range(max(self.bucket['sec'] + 1, sec - 8), sec):
                    self.completed.append(self._new(skipped))
            self.uncertain = False
            self.bucket = self._new(sec)
        return self.bucket

    def poll(self):
        self.slot()
        if not self.completed:
            return {}
        row = self.completed[0]
        row['missing'] = row['sec'] - self.expected
        return {key: min(value, MAX_NUMBER) for key, value in row.items()}

    def reported(self):
        self.expected = self.completed.popleft()['sec'] + 1

    def plan(self, host, changed=False, admission=False, switch=False):
        row = self.slot()
        self._state(host)
        row.update(self.live)
        row['changes'] += int(changed)
        row['admissions'] += int(admission)
        row['switches'] += int(switch)

    def depth(self, before, after):
        if before:
            if self.depths.get(before, 0) > 1:
                self.depths[before] -= 1
            else:
                self.depths.pop(before, None)
        if after:
            self.depths[after] = self.depths.get(after, 0) + 1

    def queued(self, depth):
        row = self.slot()
        row['queued'] += 1
        row['queue_peak'] = max(row['queue_peak'], depth)
        self.depth(depth - 1, depth)

    def clear(self, member):
        depth = member.video_queued
        row = self.slot()
        row['cleared'] += depth
        self.depth(depth, 0)
        # Only the head of the video lane can have a partial submission.
        for delivery in member.queue:
            if delivery.lane == VIDEO:
                self.wait(row, delivery)
                row['partial'] += int(bool(delivery.offset or delivery.udp_bytes))
                break

    @staticmethod
    def wait(row, delivery):
        row['wait_us'] = max(row['wait_us'], int((NOW() - delivery.queued) * 1_000_000))

    def handed(self, size, delivery, complete, depth):
        # The final successful shard and the complete AU share a timestamp.
        row = self.slot()
        row['shards'] += 1
        row['wire_bytes'] += size
        if complete:
            self.depth(depth, depth - 1)
            self.wait(row, delivery)
            row['sent'] += 1
            row['sent_bytes'] += len(delivery.packet) - SSC2.size
            row['sent_idr'] += int(delivery.packet.startswith(b'I'))
            row['sent_pts_us'] = delivery.pts


class Budget:
    """No link-rate input. Keep the once-encoded rate and the fan-out separate."""
    def __init__(self, reference, floor, detail, fps, reserve=.18, *, video_udp=False):
        require(0 < floor <= reference and floor % 1000 == reference % 1000 == 0)
        self.ref, self.floor = reference, floor
        self.video_udp = video_udp
        self.trace = None
        # Startup estimate only. Each completed AU contributes its actual
        # wire and media bytes together once sending begins.
        self.video_cost = 1.3 if video_udp else 1.
        self.detail, self.ceiling, self.reserve = detail, fps, reserve
        self.active, self.pending, self.reserved = set(), {}, {}
        self.lag, self.decoder_lag = {}, {}
        self.paused, self.probes = {}, {}
        self.audio = self.serial = 0
        self.rev = 1
        self.limit = None  # Unknown until common pressure. Never the idle sending rate.
        self.lower = self.over = 0
        self.preview = None
        self.past = deque(maxlen=8)
        self.cap = self.ref
        self.fps, self.target = fps, self.ref
        self.frozen = self.fault = False
        self.device_fps, self.device_retry = fps, 0
        self.device_until = self.retry_after = self.failures = 0
        self.rebuild = False
        self.stopped = self.hold_fps = False
        self.demand = None
        self.probe_time = -2.
        self.train = None
        self.token = 0
        self.stream = {}
        self.receipts = Receipts()
        self.proof = None
        self.pair, self.cursor = (), 0
        self.recovery = self.window = self.device_sample = None
        self.raise_due = False

    def scope(self):
        members = frozenset((k, self.stream[k], k in self.paused) for k in self.active)
        return self.rev, self.target, self.fps, self.audio, self.frozen, members

    def release(self):
        if self.recovery and self.recovery.blocked:
            self.raise_due = True
        self.recovery = None
        self.probes.clear()

    def retain(self, now, eligible=None):
        """Shrink this pair only. No new candidate can extend the first round."""
        if not self.recovery:
            return
        first = self.recovery.first
        if (first.scope != self.scope() or now >= first.at + PAIR_LIFETIME or
                self.train is None and now > first.at + 3):
            self.release()
            return
        if eligible is not None:
            for key in self.probes.keys() - eligible:
                del self.probes[key]
        if not self.probes:
            self.release()

    def invalidate(self):
        self.train = None  # Old bytes are still charged until drained on the wire.
        self.release()
        self.receipts.bins.clear()
        self.pair = ()
        self.window = self.device_sample = None

    def sync(self, keys):
        for k in keys:
            self.stream[k] = number(self.stream.get(k, 0) + 1)

    def stop(self):
        self.stopped = self.frozen = True
        self.target = self.fps = 0
        self.invalidate()
        self.raise_due = False
        for state in (self.active, self.reserved, self.pending, self.paused, self.lag,
                      self.decoder_lag, self.stream):
            state.clear()

    def slots(self):
        return len(self.active) + len(self.reserved)

    def room(self, n, admission=False):
        limit = self.limit
        if admission and self.preview is not None:
            limit = self.preview if limit is None else min(limit,self.preview)
        return self.room_at(n, limit)

    def room_at(self, n, limit):
        if not n or limit is None:
            return self.ref
        return max(0, min(self.ref, int((limit/n-self.audio)/self.video_cost//1000)*1000))

    def apply(self, now, reason, up=False):
        if self.stopped:
            return
        n = len(self.active)
        room = self.room(n)
        was = self.frozen
        self.frozen = bool(n and (self.fault or room < self.floor or (was and not up)
                                  or not self.active-set(self.paused)))
        if was != self.frozen:
            self.invalidate()
            # Previously parked viewers retain their own clock while other
            # viewers enter or leave a global pause.
            self.sync(self.active-set(self.paused))
            self.demand, self.hold_fps = None, False
        if not n:
            self.raise_due = False
            self.cap, self.limit = self.ref, None
            self.lower, self.preview = 0, None
            self.device_fps = self.ceiling
            self.fault = False
            self.demand, self.hold_fps = None, False
            self.past.clear()
        elif was and not self.frozen:
            self.cap = self.floor
        elif up:
            self.cap = min(room, self.cap*6//5000*1000)
        else:
            self.cap = min(self.cap, room)  # Joins or audio-on can cut immediately.
        target = 0 if self.frozen else self.cap
        # Smooth compresses first. Detail gives the reduced budget to fewer frames.
        fps = min(self.ceiling, self.device_fps)
        if reason in ('join','audio') and target<self.target:
            # A smaller ceiling doesn't imply less video is needed. Keep fps if the
            # latest complete healthy second actually fits; still cap encoded bytes.
            self.hold_fps = (self.demand is not None and 0<=now-self.demand[0]<=1.25
                             and self.demand[1]<=target and self.fps==self.ceiling)
        if reason in ('pressure','rebuild','encoder-failed') or target>=self.ref:
            self.hold_fps = False
        if target < self.ref and not self.hold_fps:
            if target < 2*self.floor:
                fps = 15
            elif self.detail:
                fps = min(fps, self.ceiling//2)
            elif target == 2*self.floor:
                fps = min(fps, 30)
        if self.frozen:
            fps = 0
        elif self.fps:
            fps = min(fps,2*self.fps)
        if (target, fps) != (self.target, self.fps):
            self.invalidate()
            if fps != self.fps:
                self.demand = None
            self.over = 0
            self.target, self.fps = target, fps
            self.past.clear()
            if self.trace:
                row = self.trace.slot()
                row['adjustments'] += 1
                row['reason'] = HostTrace.REASONS.get(reason, 0)

    def sound(self, now, mask):
        if self.stopped:
            return
        rate = OPUS_WIRE * 8 * 100 if self.video_udp else PCM
        if self.audio != (rate if mask else 0):
            self.invalidate()
            self.audio = rate if mask else 0
            self.past.clear()
            self.apply(now, 'audio')

    def request(self, now, key):
        if self.stopped:
            return None
        self.expire(now)
        require(key not in self.pending and key not in self.active)
        self.pending[key] = now+APPROVAL  # One ticket, one original deadline.
        return self.room(self.slots()+1,True)

    def allow(self, now, key):
        self.expire(now)
        if now >= self.pending.get(key, 0) or key in self.reserved:
            return None
        if self.frozen or self.room(self.slots()+1,True) < self.floor:
            return 'deferred'
        self.serial += 1
        self.reserved[key] = self.serial  # Private reservation, separately bound to a wire nonce.
        return self.serial

    def confirm(self, now, key, seq):
        self.expire(now)
        if key not in self.reserved or seq != self.reserved[key] or seq <= 0:
            return False
        if self.frozen or self.room(self.slots(),True) < self.floor:
            del self.reserved[key]
            return 'deferred'
        self.reserved[key] = -seq  # Approval being written. Replays cannot activate it.
        return True

    def joined(self, now, key, seq):
        self.expire(now)
        if key not in self.reserved or seq <= 0 or self.reserved[key] != -seq:
            return False
        del self.pending[key], self.reserved[key]
        self.active.add(key)
        self.sync((key,))
        self.invalidate()
        self.past.clear()
        self.apply(now,'join')
        return True

    def expire(self, now):
        for k,deadline in tuple(self.pending.items()):
            if now>=deadline:
                self.leave(now,k)

    def leave(self, now, key):
        for d in self.pending, self.reserved, self.lag, self.decoder_lag, self.paused, self.probes:
            d.pop(key,None)
        if key in self.active:
            self.invalidate()
            self.active.remove(key)
            self.stream.pop(key, None)
            self.past.clear()
            self.apply(now,'leave')

    def encoder(self, now, revision, actual_bps, drops, accepted=True, *, window=None):
        """A completed 1s revision or an early hard failure. Never estimate network here."""
        if revision != self.rev or self.frozen:
            return 'stale'
        above_target = over_limit = actual_bps > self.target
        if self.video_udp and window is not None:
            size, micros = window
            scaled_bits = size * 8_000_000
            scaled_target = self.target * micros
            above_target = scaled_bits > scaled_target
            over_limit = 10 * scaled_bits > 11 * scaled_target
        self.over = self.over+1 if over_limit else 0
        # Even a tolerated overshoot cannot establish low encoder demand.
        self.demand = (now,actual_bps) if accepted and not drops and not above_target else None
        # Record the observation only. The sender settles due probe replies
        # before deciding both voluntary trials together, even on a stats tick.
        self.device_sample = (now,revision,actual_bps) if self.demand else None
        if accepted and drops < 2 and self.over < 2:
            return 'watch' if above_target else 'ok'
        self.device_retry += 1
        self.device_until = now + min(60, 4*2**min(4,self.device_retry-1))
        if self.fps > 15:
            self.device_fps = self.fps//2
            self.rebuild = True
            self.apply(now,'rebuild')
            return 'rebuild'
        self.fault, self.device_fps = True, 15
        self.apply(now,'encoder-failed')
        return 'failed'

    def device_check(self, now, revision, ok):
        """A bounded local floor/15 fps trial only, never a media probe to viewers."""
        if self.stopped or not self.fault or revision!=self.rev or now < self.device_until:
            return False
        self.device_retry += 1
        self.device_until = now + min(60,4*2**min(4,self.device_retry-1))
        if ok:
            self.fault = False
            # Local proof says nothing about transport or playback. Stay paused
            # until two new complete rounds qualify the connections.
            self.invalidate()
        return ok

    def _pressure(self, key, sample, slow):
        # A link queue is measured every window. A decoder streak spans
        # silence, a transient queue and resync until fresh feedback arrives.
        stalled = sample.playback_evidence and sample.decoder_late
        if stalled:
            self.decoder_lag[key] = self.decoder_lag.get(key, 0)+1
        elif sample.playback_evidence and sample.fresh:
            self.decoder_lag.pop(key, None)
        decoder = self.decoder_lag.get(key, 0)
        if slow:
            old, count = self.lag.get(key, ('', 0))
            link = count+1 if old == 'link' else 1
            self.lag[key] = ('link', link)
        else:
            link = 0
            self.lag[key] = ('decode', decoder) if decoder else ('', 0)
        return link, decoder if stalled else 0

    def tick(self, now, span, peers, burst):
        """250ms. burst = third largest 8ms ACK bin in that span, normalized to bit/s."""
        self.expire(now)
        self.window = None
        self.retain(now)
        if self.frozen or not peers or set(peers) != self.active-set(self.paused):
            self.past.clear()
            return
        if self.video_udp:
            wire = sum(p.video_sent_wire for p in peers.values())
            net = sum(p.video_sent for p in peers.values())
            if net:
                self.video_cost = max(1., wire / net)
            received = sum(p.video_wire + p.audio_wire for p in peers.values()) * 8 / span
        else:
            received = sum(p.delivered for p in peers.values())*8/span
        self.lower = received  # recent successful traffic, never an idle cap
        slow = {k for k, p in peers.items() if p.oldest-p.rtt >= .08}
        waiting = sum(p.backlog for p in peers.values())
        quorum = (2*len(peers)+2)//3
        last = self.past[-1] if self.past else (0,set(),0,False,0)
        self.past.append((received,slow,burst,all(p.fresh and p.oldest-p.rtt<.04 and
                          not p.decoder_late for p in peers.values()),waiting))
        if self.recovery and not self.past[-1][3]:
            self.release()
        shared = bool(slow and last[1] and len(last[1]|slow)>=quorum)
        common = shared or len(slow)>=quorum
        if self.trace:
            row = self.trace.slot()
            row['slow'] += len(slow)
            row['late'] += sum(p.playback_evidence and p.decoder_late for p in peers.values())
        self.preview = received*(1-self.reserve) if common else None
        if shared and received <= last[0]*1.10 and waiting >= last[4]:
            if self.trace:
                row['pressure'] += 1
            # Majority over adjacent windows, no material drain, delivery plateaued.
            estimate = (received+last[0])/2
            measured = estimate*(1-self.reserve)
            self.limit = min(self.limit,measured) if self.limit is not None else measured
            self.invalidate()
            self.failures += 1
            self.retry_after = now + min(16, 2**min(4,self.failures))
            self.apply(now,'pressure')
            self.past.clear()
            if self.frozen:
                return  # The global pause already changed every live stream.
        for k, p in peers.items():
            link, decoder = self._pressure(k, p, k in slow)
            if common:
                link = 0  # Shared pressure supersedes only local link actions.
            if link >= 4 or decoder >= 4:
                self.paused[k] = 'link' if link >= 4 else 'decode'
                self.past.clear()
            elif link != 2 and decoder != 2:
                continue
            self.invalidate()
            self.sync((k,))  # At most one discontinuity, even if both thresholds hit.
        if not self.active-set(self.paused):
            self.apply(now,'all-parked')
            return
        if common:
            return
        if len(self.past)==8 and all(x[3] for x in self.past):
            # Repeated ACK bursts justify a bounded trial, never an immediate jump.
            trial = min(x[2] for x in self.past)*(1-self.reserve)
            if not self.video_udp and all(p.rtt>0 for p in peers.values()):
                trial = min(trial,sum(8*FLIGHT/(p.rtt+COALESCE) for p in peers.values())
                            *(1-self.reserve))
            self.window = now, trial

    def promote(self, now):
        """Run after safety actions and probe settlement. Never replay a delayed trial."""
        self.retain(now)
        if self.stopped or self.frozen or not self.active:
            return False
        if self.target == self.ref and self.fps == self.ceiling:
            self.raise_due = False
        if not self.window or not 0 <= now-self.window[0] <= .25:
            return False
        limit = self.limit
        if now >= self.retry_after and limit is not None and self.window[1] > limit*1.05:
            limit = min(self.window[1], limit*1.20)
        network = now >= self.retry_after and (
            self.room_at(len(self.active), limit) > self.target or
            self.fps < min(self.device_fps, self.ceiling) and self.target == self.ref)
        device = False
        if self.device_sample and self.device_fps < self.ceiling:
            at, revision, actual = self.device_sample
            # Require fresh room for a doubling, not just the current frame rate.
            device = (revision == self.rev and self.device_until <= at <= now and
                      now-at <= 1.25 and 0 < actual <= .40*self.target)
        if not (network or device or limit != self.limit):
            return False
        if self.recovery and self.recovery.protected:
            self.recovery.blocked = True
            return False
        self.raise_due = False
        if limit != self.limit:
            self.limit = limit
            # A larger transport limit can admit another viewer even at source cap.
            self.retry_after = now+2
        if device:
            self.device_fps = min(self.ceiling, self.device_fps*2)
            self.device_until = now+4
        if network or device:
            self.apply(now, 'raise' if network else 'device-trial', network)
        return True

    def begin_probe(self, now, drained):
        """drained: keys with zero old media/probe flight and no waiting priority control."""
        self.retain(now)
        if self.stopped or self.fault or now < self.probe_time + 2:
            return None
        keys = tuple(sorted((self.active if self.frozen else set(self.paused)) & set(drained)))
        # A heartbeat may take priority on the very tick the next probe is
        # due. No train started, so retry after dispatch within the original
        # start interval. Expiry and feedback loss still apply on every tick.
        if not keys or self.recovery and self.probes.keys().isdisjoint(keys):
            return None
        self.retain(now, set(keys))
        if self.train is not None:
            # Expired ACKs cannot release media. Transport still owns stale charges.
            self.invalidate()
        live = 0 if self.frozen else len(self.active-set(self.paused))
        prior = 0
        if self.recovery:
            prior = self.recovery.first.token
            keys = tuple(k for k in self.recovery.first.keys if k in self.probes)
            self.pair = ()
        elif live and len(keys)>live+1:
            # Splitting the test of (live + 1) slots among more peers makes
            # every individual measurement too small. Test the same cohort
            # twice before rotating, including when none of them is playable.
            if self.pair and now-self.probe_time<=3 and set(self.pair)<=set(keys):
                keys,self.pair = self.pair,()
            else:
                offset = self.cursor%len(keys)
                self.cursor = (offset+live+1)%len(keys)
                keys = (keys[offset:]+keys[:offset])[:live+1]
                self.pair = keys
        else:
            self.pair = ()
        self.token += 1
        self.probe_time = now
        size = probe_size(len(keys),live,self.target*self.video_cost+self.audio,self.reserve)
        self.train = Train(self.token,now,keys,size,self.scope(),prior)
        return self.train

    def finish_probe(self, now, train, replies, piece=PIECE):
        """A round is single-use. Only actual sender-observed, matched ACKs feed it."""
        if not train or train is not self.train or self.stopped or self.fault:
            return False
        self.retain(now)
        before = self.probes.copy()
        paired = self.recovery and self.recovery.first.token == train.prior == train.token-1
        self.train = None
        self.release()
        if train.scope != self.scope() or train.prior and not paired:
            return False
        low = self.floor*self.video_cost+self.audio
        want = low if self.frozen else self.target*self.video_cost+self.audio
        ready, valid = {}, {}
        for k in train.keys:
            if train.prior and k not in before:
                continue
            ack = replies.get(k)
            if (ack and ack.key==k and ack.generation==self.stream.get(k)
                    and (self.frozen or ack.last <= train.at+LOCAL_DEADLINE)
                    and estimate(train,ack,now,piece)>0):
                valid[k] = ack
        common_probe = aggregate(train,valid.values())*(1-self.reserve)
        shared = common_probe
        self.proof = None
        if not self.frozen:
            sample = self.receipts.read(now,train)
            if sample is None:
                return False
            media,recurring = sample
            occupied = max(media,len(self.active-set(self.paused))*want)
            # Both recurring real delivery and the same-round probe can show
            # service on this uplink. They must never be ADDED. The probe group
            # may itself be on a slower shared downstream path.
            # An 8 ms media ACK bin can contain up to 12 ms of service under
            # coalescing. Never extrapolate a compressed bin as 8 ms of service.
            total = max(common_probe,recurring*.008/(.008+COALESCE)*(1-self.reserve))
            shared = max(0,min(common_probe,total-occupied))
            self.proof = tuple(round(v) for v in
                              (media,recurring,common_probe,total,occupied,shared))
            if shared < want:
                return False
        for k,ack in valid.items():
            result = estimate(train,ack,now,piece)*(1-self.reserve)
            if not ack.playable or result<want:
                continue
            self.probes[k] = result,train.at,shared
            old,at,old_shared = before.get(k,(0,-1.e9,0))
            if old>=want and 1.9<=train.at-at<=3:
                ready[k] = min(old,result),min(old_shared,shared)
        if not ready:
            if not self.frozen:
                if train.prior:
                    self.probes.clear()  # A failed second cannot seed another first.
                elif self.probes:
                    self.recovery = Recovery(train, protected=not self.raise_due)
            return False
        # Common interval bound across both rounds. Never add successively sampled
        # per-link rates. Inactive slots are charged even if their ACKs are missing.
        common = min(x[1] for x in ready.values())
        if self.frozen:
            # No one is sending: all remaining approvals share a new floor trial.
            # Preserve the slot of any decoder still blocked, but never send to it.
            total = min(common,len(self.active)*min(x[0] for x in ready.values()))
            if total < low*len(self.active):
                return False
            for k in self.active-set(ready):
                self.paused.setdefault(k,'await-feedback')
            self.limit = total
            self.preview = None
        else:
            # Limit simultaneous returns using both complete one-second windows.
            count = int(common//want)
            if not count:
                return False
            ready = sorted(ready,key=lambda k:-ready[k][0])[:count]
        for k in ready:
            self.paused.pop(k,None)
            self.lag.pop(k,None)
            self.decoder_lag.pop(k,None)
        self.invalidate()
        self.past.clear()
        if self.frozen:
            self.apply(now,'resume',True)
        else:
            self.sync(ready)
        return True


@dataclass
class Admission:
    """One viewer, source and wire generation. A complete IDR opens this path."""
    ticket: str
    source: int
    generation: int
    marker: int
    after: int  # last source video seen before this approval
    minimum: int | None  # First source PTS with proof for this ticket.
    start: int | None = None
    committed: bool = False


@dataclass
class Outgoing:
    queued: float
    packet: bytes
    source: int
    generation: int
    lane: int
    frame: int
    pts: int
    revision: int
    admission: Admission
    evidence: int  # capture revision for video, earliest contribution for audio
    offset: int = 0
    udp_bytes: int = 0
    early_ack: bool = False
    early_trace_epoch: int = 0


@dataclass(frozen=True)
class VideoReceipt:
    sent: float
    source: int
    payload: int
    wire: int
    key: bool
    trace_epoch: int = 0


@dataclass(frozen=True)
class Boundary:
    end: int
    generation: int
    queued: float
    source: int
    revision: int
    payload: int


class Ledger:
    """A lane's cumulative counter never resets, including across pauses."""
    def __init__(self):
        self.sent = self.acked = 0
        self.records = deque()

    def post(self, size, delivery, payload):
        self.sent = number(self.sent + size)
        self.records.append(Boundary(self.sent, delivery.generation, delivery.queued,
                                     delivery.source, delivery.revision, payload))

    def accept(self, count, epoch):
        if count <= self.acked:
            return ()
        require(count <= self.sent)
        for record in self.records:
            if record.end >= count:
                require(record.end == count and record.generation == epoch)
                break
        else:
            raise ValueError('unknown receipt')
        self.acked = count
        retired = []
        while self.records and self.records[0].end <= count:
            retired.append(self.records.popleft())
        return retired


class Probe:
    """One ordered, non-media train. Charge even a retired train until delivered."""
    def __init__(self, train, generation):
        self.train, self.generation = train, generation
        tail = train.size-MARK
        others = ceil(tail / MAX_CONTROL)
        self.sizes = [MARK] + [tail//others + int(i < tail%others) for i in range(others)]
        self.part = self.sent = self.acked = 0
        self.first = self.last = 0.
        self.retired_ping = None

    def send(self, member):
        if self.part == len(self.sizes):
            return False
        data = control('probe', **member.binding, seq=self.train.token, generation=self.generation,
                       part=self.part, count=len(self.sizes), pad='')
        size = self.sizes[self.part]
        require(size >= len(data)+4 and size <= MAX_CONTROL)
        data = data[:-2] + b'0'*(size-4-len(data)) + data[-2:]
        if not member.room(size) or member.host.check_stop():
            return False
        member.link.submit(frame(data), 0)
        self.sent += size
        self.part += 1
        return True

    def accept(self, item, now):
        fields(item, 'room', 'id', 'seq', 'generation', 'part', 'count')
        if (number(item['seq'], 1) != self.train.token or
                number(item['generation'], 1) != self.generation):
            return
        part = number(item['part'])
        require(number(item['count']) == len(self.sizes) and part < self.part)
        if not part and not self.first:
            self.first = now
            self.acked = MARK
        elif part == len(self.sizes)-1 and self.first and not self.last:
            self.last = now
            self.acked = self.sent


class Member:
    """One ticket and one reservation. Only a parent command can offer consent."""
    def __init__(self, host, link):
        self.host, self.link = host, link
        self.interface = getattr(host, 'interface', None)
        self.reader = link.inputs[0]
        self.ticket = secrets.token_hex(16)
        self.binding = dict(room=host.invite.room, id=self.ticket)
        self.deadline = 0.
        self.closed = asyncio.Event()
        self.reason = self.nonce = self.approval = None
        self.confirmed = self.active = self.deferred = self.suspended = False
        self.reservation = self.generation = 0
        self.start = self.probe = self.admission = None
        self.video_pts = -1
        self.frame = self.size = self.delivered = 0
        self.queue, self.controls = deque(), deque()
        self.ledgers = {VIDEO: Ledger(), AUDIO: Ledger()}
        self.playback, self.pulse = Playback(), Pulse()
        self.rate_start = NOW()
        self.messages = 0
        self.piece = WIRE
        self.video_path = self.video_task = None
        self.video_receipts = {}
        self.video_queued = self.video_failures = 0
        self.video_deadline = self.video_ack_at = 0.
        self.video_gops = deque(maxlen=VIDEO_RECEIPTS)
        self.video_delta_span = self.video_delta_source = None
        self.video_delta_ack = self.video_missed_gops = self.video_delta_failures = 0
        self.video_net = self.video_wire = self.audio_wire = 0
        self.video_sent = self.udp_sent = self.video_sent_wire = 0

    @property
    def trace(self):
        return getattr(self.host, 'trace', None)

    def stop(self, reason):
        if self.closed.is_set():
            return
        self.reason = reason
        self.host.members_changed |= self.active
        self.active = False
        self.closed.set()
        self.clear()
        self.controls.clear()
        self.host.budget.leave(NOW(), self.ticket)
        if self.trace:
            self.trace.plan(self.host)
        self.host.changed.set()

    def oldest(self, now):
        oldest = self.queue[0].queued if self.queue else now
        for ledger in self.ledgers.values():
            if ledger.records:
                oldest = min(oldest, ledger.records[0].queued)
        return now-oldest

    def flight(self):
        return sum(x.sent-x.acked for x in self.ledgers.values()) + (
            self.probe.sent-self.probe.acked if self.probe else 0)

    def items(self):
        return len(self.controls) + len(self.queue) + sum(len(x.records) for x in self.ledgers.values())

    def total(self):
        return (self.size + sum(len(raw) for op, raw, lane in self.controls) +
                max(self.link.pending(), self.flight()))

    def room(self, count, released=0):
        return (max(self.flight(), self.link.pending()) + count <= FLIGHT and
                self.total() + count - released <= MAX_BACKLOG-RESERVE)

    def enqueue(self, packet, stream=0):
        op = unpack(packet)['op']
        if op == 'audio' and self.controls and self.controls[-1][0] == 'audio':
            self.controls.pop()
        raw = frame(packet)
        if (len(raw) > MAX_CONTROL or self.items() >= MAX_ITEMS or
                sum(len(v) for _,v,_ in self.controls)+len(raw) > RESERVE or
                self.total()+len(raw) > MAX_BACKLOG):
            return self.stop('lost')
        self.controls.append((op, raw, stream))
        self.host.changed.set()

    def notify(self, op, **values):
        self.enqueue(control(op, **self.binding, **values))

    def reconsider(self, now):
        if self.closed.is_set() or self.active:
            return
        budget = self.host.budget
        if now >= self.deadline:
            return self.stop('timeout')
        if self.approval:
            return
        slots = budget.slots() + int(not self.reservation)
        blocked = budget.frozen or budget.room(slots, True) < budget.floor
        if blocked and self.reservation:
            budget.reserved.pop(self.ticket, None)
            self.controls = deque(x for x in self.controls if x[0] != 'confirm')
            self.nonce, self.confirmed, self.reservation = None, False, 0
        if self.deferred != blocked:
            self.deferred = blocked
            op = 'deferred' if blocked else 'pending'
            self.notify(op)
            emit(op, id=self.ticket)

    def decide(self, op):
        if self.closed.is_set() or self.host.check_stop():
            return
        if self.active or self.approval:
            if op == 'remove':
                self.stop('removed')
            return
        now = NOW()
        if now >= self.deadline:
            return self.stop('timeout')
        if op == 'deny':
            return self.stop('denied')
        if op != 'allow' or self.reservation or self.deferred:
            return
        result = self.host.budget.allow(now, self.ticket)
        if result == 'deferred':
            return self.reconsider(now)
        if result:
            self.reservation = result
            self.nonce = secrets.token_hex(16)
            self.notify('confirm', nonce=self.nonce)

    def approve(self):
        now = NOW()
        if self.closed.is_set() or self.host.check_stop() or not self.confirmed or self.approval:
            return
        budget = self.host.budget
        if now >= self.deadline:
            return self.stop('timeout')
        result = budget.confirm(now, self.ticket, self.reservation)
        if result == 'deferred':
            self.reservation, self.confirmed, self.nonce = 0, False, None
            return self.reconsider(now)
        require(result is True)
        self.approval = self.host.mix.copy()
        packet = control('approved', **self.binding, generation=1, suspended=False,
                         **self.approval, **wire_profile(self.host.video))
        for stream in ((0, VIDEO, AUDIO) if self.link.kind == 'quic' else (0,)):
            self.enqueue(packet, stream)

    def write_control(self):
        if not self.controls or self.closed.is_set() or self.host.check_stop():
            return False
        op, raw, stream = self.controls[0]
        if self.link.pending() + len(raw) > RESERVE + FLIGHT:
            return False
        if not self.active and NOW() >= self.deadline:
            self.stop('timeout')
            return False
        self.controls.popleft()
        self.link.submit(raw, stream)
        if op == 'approved' and not any(k == 'approved' for k, _, _ in self.controls):
            now = NOW()
            if (self.host.check_stop() or
                    not self.host.budget.joined(now, self.ticket, self.reservation)):
                self.stop('timeout')
                return True
            self.active = True
            self.generation = 1
            if self.host.budget.frozen:
                # Capacity can fall after the first QUIC approval was sent.
                # Complete that exact snapshot, then immediately stop the new seat.
                if self.host.budget.stream[self.ticket] == 1:
                    self.host.budget.sync((self.ticket,))
                emit('joined', id=self.ticket)
                self.host.reconcile()
            else:
                self.host.reconcile(joining=self)
                emit('joined', id=self.ticket)
            if self.approval != self.host.mix:
                self.notify('audio', generation=self.generation, **self.host.mix)
            self.open_video()
        return True

    def open_video(self):
        video = self.host.video
        if not video or self.video_path or not self.current(self.admission, NOW()):
            return
        try:
            interface = self.interface
            path = video.SendPath(video.native, udp_socket(interface.ip), self.link.peer[0],
                                  _video_path_time())
        except (OSError, ValueError):
            self.stop('lost')
            return
        self.video_path = path
        self.video_deadline = NOW() + FIRST_PICTURE
        self.notify('video_path', generation=self.generation, **path.setup)
        path.setup = None
        if self.video_path is path:
            self.video_task = self.host.track(path.probes(
                lambda: self.video_path is path and not self.host.check_stop()
                and self.current(self.admission, NOW()), interface.video_route(path.socket)))

    def close_video(self):
        path, self.video_path = self.video_path, None
        if self.video_task:
            self.video_task.cancel()
            self.video_task = None
        if path:
            with suppress(OSError):
                path.close()
        self.controls = deque(x for x in self.controls if x[0] != 'video_path')
        self.video_receipts.clear()
        self.video_gops.clear()
        self.video_delta_span = None
        self.video_delta_ack = self.video_missed_gops = 0
        self.video_deadline = self.video_ack_at = 0.
        self.video_queued = self.frame = 0

    def video_ready(self, item, now):
        fields(item, 'room', 'id', 'generation', 'challenge')
        epoch = number(item['generation'], 1)
        if epoch < self.generation:
            return
        require(epoch == self.generation)
        challenge = self.host.video.decode_hex(item['challenge'], self.host.video.TOKEN_BYTES)
        path = self.video_path
        if not path or self.host.check_stop() or not self.current(self.admission, now):
            return
        if path.confirm(challenge, _video_path_time()):
            if self.video_task:
                self.video_task.cancel()
                self.video_task = None
            self.host.changed.set()

    def check_video_path(self, now):
        path = self.video_path
        if not path:
            return
        path_now = None if path.endpoint else _video_path_time()
        if (path_now is not None and path_now >= path.deadline) or (
                not self.video_ack_at and now >= self.video_deadline):
            self.stop('timeout')
            return
        if path_now is not None and path.retry_confirmation(path_now):
            if self.video_task:
                self.video_task.cancel()
                self.video_task = None
            self.host.changed.set()
        expired = False
        while self.video_receipts:
            frame_id = next(iter(self.video_receipts))
            if now - self.video_receipts[frame_id].sent < MAX_AGE:
                break
            del self.video_receipts[frame_id]
            expired = True
        while self.video_gops and now - self.video_gops[0][1] >= MAX_AGE:
            first_delta, _ = self.video_gops.popleft()
            if first_delta > self.video_delta_ack:
                self.video_missed_gops += 1
        if self.video_missed_gops >= 2:
            self.video_delta_failures += 1
            self.host.resync(self)
        elif expired and now - self.video_ack_at >= MAX_AGE:
            self.host.resync(self)

    def clear(self, audio=False):
        if self.host.opus:
            self.host.opus.remove(self)
        if audio:
            self.queue = deque(p for p in self.queue if p.lane != AUDIO)
            self.size = sum(len(p.packet)-p.offset for p in self.queue)
        else:
            if self.video_queued and self.trace:
                self.trace.clear(self)
            if self.host.video:
                self.close_video()
            else:
                self.video_queued = 0
            self.queue.clear()
            self.admission = None
            self.size = 0
            if self.video_pts < 0:
                self.start = None

    def transition(self, generation, reason):
        require(generation > self.generation)
        # A local discontinuity discards this reader's partial frame, never
        # the common source. Carry only its existing approval bounds across
        # the wire reset. The next ordinary IDR reopens media at its real PTS.
        seat = self.admission
        self.clear()
        if seat is not None:
            require(seat.ticket == self.ticket and seat.generation == self.generation
                    and seat.source == self.host.plan['generation'])
            self.admission = Admission(self.ticket, seat.source, generation,
                                       seat.marker, seat.after, seat.minimum)
        self.generation = generation
        if self.trace:
            self.trace.slot()['transitions'] += 1
        self.playback.reset()
        self.start, self.video_pts = None, -1
        self.suspended = bool(reason)
        if reason:
            self.notify('paused', generation=generation, reason=reason)
            emit('paused', id=self.ticket, generation=generation, reason=reason)
        else:
            self.piece = PIECE
            self.notify('resumed', generation=generation, **self.host.mix)
            emit('resumed', id=self.ticket, generation=generation)

    def bound(self, seat, now):
        # A matching capture proof can arrive while this reader is parked.
        # Recording that proof alone must never enable media submission.
        b = self.host.budget
        return (seat is not None and seat is self.admission and seat.ticket == self.ticket
                and self.host.members.get(self.ticket) is self and self.active
                and not self.closed.is_set() and not self.host.stopping
                and not b.frozen and self.ticket in b.active
                and now < self.pulse.last + LIVENESS
                and seat.source == self.host.plan['generation']
                and seat.generation == self.generation == b.stream.get(self.ticket))

    def current(self, seat, now):
        return (not self.suspended and self.ticket not in self.host.budget.paused
                and self.bound(seat, now))

    def playing(self, now):
        return self.current(self.admission, now) and self.admission.committed

    def permits(self, seat, kind, pts, source, revision, evidence):
        if not self.current(seat, NOW()) or source != seat.source or seat.minimum is None:
            return False
        if pts < seat.minimum or pts <= seat.after or seat.start is not None and pts < seat.start:
            return False
        if self.host.video and not (self.video_path and self.video_path.endpoint):
            return False
        if kind == b'A':
            return (seat.start is not None and (not self.host.video or seat.committed) and
                    seat.start <= evidence <= pts and
                    self.host.mix['enabled'] and pts >= self.host.mix['pts'] and
                    revision == self.host.mix['revision'] == self.host.granted and
                    revision > self.host.through)
        return evidence >= seat.marker and (seat.start is not None or kind == b'I')

    def offer(self, packet, kind, pts, source, revision, evidence):
        seat = self.admission
        trace = self.trace if kind != b'A' and self.active else None
        if not self.permits(seat, kind, pts, source, revision, evidence):
            if trace:
                trace.slot()['refused'] += 1
            return
        cost = len(packet) + (LENGTH.size if self.host.video and kind == b'A' else 0)
        saturated = self.total()+cost > MAX_BACKLOG-RESERVE or self.items() >= MAX_ITEMS-2
        full = self.host.video and kind != b'A' and self.video_queued >= VIDEO_QUEUE
        if trace and (saturated or full):
            row = trace.slot()
            row['refused'] += 1
            row['saturated'] += 1
        if self.host.video and (saturated or full):
            self.host.resync(self)
            return
        if saturated:
            return self.stop('lost')
        if seat.start is None:
            seat.start = pts
            if self.start is None:
                self.start = pts  # wire origin can outlive a source restart
        lane = AUDIO if kind == b'A' else VIDEO
        if lane == VIDEO:
            limit = self.host.video.MAX_FRAME if self.host.video else MAX_NUMBER
            if self.frame == limit:
                if trace:
                    trace.slot()['refused'] += 1
                self.host.resync(self)
                return
            self.frame += 1
            self.video_queued += 1
        self.queue.append(Outgoing(NOW(), packet, source, self.generation, lane, self.frame,
                                   pts, revision, seat, evidence))
        if trace:
            trace.queued(self.video_queued)
        self.size += cost
        self.host.changed.set()
        return True

    def write_media(self):
        if not self.queue or self.controls or not self.active or self.suspended:
            return False
        delivery = self.queue[0]
        packet, lane = delivery.packet, delivery.lane
        if self.host.check_stop():
            return False
        if self.controls or not self.queue or self.queue[0] is not delivery:
            return True
        if NOW()-delivery.queued >= MAX_AGE:
            self.host.resync(self)
            return True
        if lane == VIDEO and self.host.video:
            return self.write_video(delivery)
        total, start = len(packet), delivery.offset
        end = total if lane == AUDIO else min(start + self.piece - FRAGMENT.size - 4, total)
        size = end-start+4+(FRAGMENT.size if lane == VIDEO else 0)
        released = size if self.host.video else end-start
        trace = self.trace if lane == VIDEO else None
        if not self.room(size, released) or self.items() >= MAX_ITEMS-1:
            if trace:
                row = trace.slot()
                row['blocked'] += 1
                trace.wait(row, delivery)
            return False
        # The stored connection generation is immutable. Build only this fragment,
        # including at most one replacement of the source-generation header.
        if start < SSC2.size:
            kind = b'O' if self.host.video else packet[:1]  # Video already took the UDP path.
            header = SSC2.pack(kind, delivery.pts, delivery.generation, delivery.revision)
            chunk = header[start:end] + packet[SSC2.size:end]
        else:
            chunk = packet[start:end]
        if lane == VIDEO:
            chunk = FRAGMENT.pack(b'F', delivery.generation, delivery.frame, total, start) + chunk
        raw = frame(chunk)
        # Last check and the *one* synchronous handoff run on the only writer.
        # No waiting, queued callbacks or other recipients in this critical path.
        seat = delivery.admission
        if (delivery.generation != self.generation or
                not self.permits(seat, packet[:1], delivery.pts, delivery.source,
                                 delivery.revision, delivery.evidence) or
                not seat.committed and (packet[:1] != b'I' or delivery.pts != seat.start)):
            if trace:
                trace.slot()['gate_denied'] += 1
            return False
        level = self.host.read_gate()
        if level not in (0, 1) or lane == AUDIO and level != 1:
            if trace:
                trace.slot()['gate_denied'] += 1
            return False
        self.link.submit(raw, lane)
        if trace:
            trace.handed(len(raw), delivery, end == total, self.video_queued)
        self.ledgers[lane].post(len(raw), delivery, end-max(start, SSC2.size))
        self.size -= released
        delivery.offset = end
        if end == total:
            self.queue.popleft()
            if lane == VIDEO:
                self.video_queued -= 1
                self.video_pts = delivery.pts
                if packet[:1] == b'I' and delivery.pts == seat.start:
                    seat.committed = True
        return True

    def write_video(self, delivery):
        path = self.video_path
        packet, seat = delivery.packet, delivery.admission
        key = packet[:1] == b'I'
        trace, denied = self.trace, False

        def current():
            nonlocal denied
            if (self.video_path is path and not self.controls and
                    delivery.generation == self.generation and
                    self.permits(seat, packet[:1], delivery.pts, delivery.source,
                                 delivery.revision, delivery.evidence) and
                    (seat.committed or key and delivery.pts == seat.start) and
                    self.host.read_gate() in (0, 1)):
                return True
            denied = True
            return False

        if not path or not current():
            if trace and denied:
                trace.slot()['gate_denied'] += 1
            return False
        if not delivery.udp_bytes and path.pending is None:
            path.stage(packet, SSC2.size, key, delivery.pts, delivery.frame)
        sent = False
        for _ in range(min(self.host.video.BATCH, path.count - path.next_shard)):
            if not path.send_one(delivery.frame, current):
                if trace:
                    row = trace.slot()
                    row['gate_denied' if denied else 'blocked'] += 1
                    trace.wait(row, delivery)
                break
            sent = True
            delivery.udp_bytes += self.host.video.UDP_BYTES
            self.udp_sent += self.host.video.UDP_BYTES
            if trace:
                trace.handed(self.host.video.UDP_BYTES, delivery, path.next_shard == path.count,
                             self.video_queued)
        if path.next_shard == path.count:
            payload = len(packet) - SSC2.size
            sent_at = NOW()
            epoch = trace.epoch if trace else 0
            if delivery.early_ack:
                epoch = delivery.early_trace_epoch
            self.video_receipts[delivery.frame] = VideoReceipt(
                sent_at, delivery.source, payload, delivery.udp_bytes, key, epoch)
            if self.video_delta_source != delivery.source:
                self.video_delta_source = delivery.source
                self.video_delta_failures = 0
            # Only completed handoffs count. An IDR closes the previous GOP,
            # and the last ordinary frame gets the full receipt deadline.
            if key:
                if self.video_delta_span is not None:
                    self.video_gops.append(self.video_delta_span)
                    self.video_delta_span = None
            else:
                first_delta = self.video_delta_span[0] if self.video_delta_span else delivery.frame
                self.video_delta_span = first_delta, sent_at
            if len(self.video_receipts) > VIDEO_RECEIPTS:
                del self.video_receipts[next(iter(self.video_receipts))]
            self.video_sent += payload
            self.video_sent_wire += delivery.udp_bytes
            self.size -= len(packet)
            self.video_queued -= 1
            self.queue.popleft()
            self.video_pts = delivery.pts
            if key and delivery.pts == seat.start:
                seat.committed = True
            if delivery.early_ack:
                self.credit_video_ack(delivery.frame, payload, NOW())
        return sent

    def accept_video_ack(self, item, now):
        fields(item, 'room', 'id', 'generation', 'frame', 'bytes')
        generation = number(item['generation'], 1)
        frame_id = number(item['frame'], 1, self.host.video.MAX_FRAME)
        payload = number(item['bytes'], 1, self.host.video.MAX_AU)
        if (generation != self.generation or self.host.check_stop() or
                not self.current(self.admission, now)):
            return
        # Decode can finish on the systematic shards before the last parity
        # datagram is handed off. Credit only after the complete send.
        delivery = self.ackable_video()
        if (delivery and delivery.frame == frame_id and
                payload == len(delivery.packet) - SSC2.size):
            if not delivery.early_ack and self.trace:
                delivery.early_trace_epoch = self.trace.epoch
            delivery.early_ack = True
            return
        self.credit_video_ack(frame_id, payload, now)

    def ackable_video(self):
        delivery = self.queue[0] if self.queue else None
        if (delivery and delivery.lane == VIDEO and delivery.generation == self.generation
                and delivery.admission is self.admission and delivery.udp_bytes
                and self.video_path and self.video_path.can_ack()):
            return delivery
        return None

    def accept_playback(self, item, now):
        fields(item, 'room', 'id', *PLAYBACK_FIELDS)
        received_limit = self.video_pts
        if (self.host.video and not self.host.check_stop()
                and self.current(self.admission, now)):
            delivery = self.ackable_video()
            if delivery and delivery.early_ack:
                # This is only a receipt proof. Nothing is committed, credited
                # or allowed to release audio until the last handoff.
                received_limit = max(received_limit, delivery.pts)
        return self.playback.update(item, now, self.generation, self.start, received_limit)

    def credit_video_ack(self, frame_id, payload, now):
        receipt = self.video_receipts.get(frame_id)
        if (receipt is None or receipt.payload != payload or now - receipt.sent >= MAX_AGE or
                receipt.source != self.host.plan['generation']):
            return
        del self.video_receipts[frame_id]
        if receipt.key:
            for earlier in tuple(self.video_receipts):
                if earlier >= frame_id:
                    break
                del self.video_receipts[earlier]
        elif frame_id > self.video_delta_ack:
            self.video_delta_ack = frame_id
            self.video_missed_gops = self.video_delta_failures = 0
        self.video_ack_at, self.video_failures = now, 0
        self.video_net += payload
        self.video_wire += receipt.wire
        self.delivered += payload
        if self.trace and self.trace.epoch == receipt.trace_epoch:
            row = self.trace.slot()
            row['acked'] += 1
            row['ack_bytes'] += payload
        self.host.receipt(now, receipt.wire)
        self.host.changed.set()

    def accept_ack(self, item, now):
        fields(item, 'room', 'id', 'bytes', 'lane', 'generation')
        lane = number(item['lane'])
        require(lane in self.ledgers and (not self.host.video or lane == AUDIO))
        records = self.ledgers[lane].accept(number(item['bytes'], 1),
                                            number(item['generation'], 1))
        current = [r for r in records if r.generation == self.generation and
                   r.source == self.host.plan['generation'] and
                   (not r.revision or r.revision > self.host.through)]
        delivered = sum(r.payload for r in current)
        if delivered:
            self.delivered += delivered
            cost = delivered
            if self.host.video:
                cost += len(current) * (4 + SSC2.size)
                self.audio_wire += cost
            self.host.receipt(now, cost)
        self.host.changed.set()

    async def monitor(self):
        while not self.closed.is_set():
            item = unpack(await receive(self.reader))
            now = NOW()
            if now-self.rate_start >= 1:
                self.messages, self.rate_start = 0, now
            self.messages += 1
            require(self.messages <= 4096 and all(item[k] == v for k,v in self.binding.items()))
            op = item['op']
            if op in ('alive', 'alive_ack'):
                fields(item, 'room', 'id', 'seq')
                seq = number(item['seq'], 1)
                if op == 'alive_ack':
                    if (self.pulse.accept(seq, now) and self.probe and
                            self.probe.retired_ping and seq >= self.probe.retired_ping):
                        self.probe = None
                elif seq > self.pulse.seen:
                    self.pulse.seen = seq
                    self.notify('alive_ack', seq=seq)
            elif op == 'confirmed':
                fields(item, 'room', 'id', 'nonce')
                if binding_id(item['nonce']) == self.nonce and not self.confirmed:
                    self.confirmed = True
                    self.host.changed.set()
            elif op == 'ack' and self.active:
                self.accept_ack(item, now)
            elif op == 'video_ready' and self.active and self.host.video:
                self.video_ready(item, now)
            elif op == 'video_ack' and self.active and self.host.video:
                self.accept_video_ack(item, now)
            elif op == 'probe_ack' and self.active:
                if self.probe:
                    self.probe.accept(item, now)
                    self.host.changed.set()
            elif op == 'playback' and self.active:
                self.accept_playback(item, now)
            else:
                raise ValueError('unexpected response')

    async def run(self, name):
        emit('request', id=self.ticket, name=name, ip=self.link.peer[0], protocol=self.link.kind)
        self.reconsider(NOW())
        tasks = [asyncio.create_task(self.monitor()), asyncio.create_task(self.closed.wait())]
        try:
            await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        finally:
            self.stop('lost')
            emit('left', id=self.ticket)
            await cancel(*tasks)
        if self.reason != 'lost':
            await finish(self.link, self.reason, self.binding)


async def finish(link, reason, binding):
    # On QUIC, close frames can overtake a final stream record. Wait for a
    # bounded receipt instead of treating transport EOF as an explicit stop.
    async with asyncio.timeout(.45):
        await link.send(control('end', reason=reason, **binding))
        while True:
            if unpack(await receive(link.inputs[0])) == dict(op='bye'):
                return


@dataclass(frozen=True)
class Applied:
    first: int


class Encoding:
    """Collect only complete same-plan intervals, including local-only trials."""
    def __init__(self):
        self.start = NOW()
        self.applied = False
        self.last = self.base = (0, 0, 0, 0)
        self.idr = self.first = -1

    def observe(self, item, plan):
        if number(item['revision'], 1) != plan['revision'] or (
                number(item['generation'], 1) != plan['generation']):
            return None
        if plan['suspended'] and not plan['probe']:
            return None
        if item['op'] == 'video_applied':
            fields(item, 'session', 'revision', 'generation', 'target_bps', 'peak_bps',
                   'fps', 'first_pts_us', 'status')
            state = item['status']
            require(state in ('applied', 'configuration_failed', 'encoder_failed', 'suspended', 'dropped'))
            actual = tuple(number(item[k]) for k in ('target_bps', 'peak_bps', 'fps'))
            first = number(item['first_pts_us'], -1)
            if state == 'dropped':
                return None
            if (state != 'applied' or first < 0 or min(actual) <= 0 or
                    actual != (plan['target_bps'], plan['peak_bps'], plan['fps'])):
                return 0, 0, False, None
            if self.applied and self.first != first:
                return None
            self.applied, self.first = True, first
            # Success is an event, not a flag that stale stats can replay.
            return None if plan['probe'] else Applied(first)
        fields(item, 'session', 'revision', 'generation', 'elapsed_us', 'bytes', 'frames',
               'dropped', 'drop_streak', 'idr_pts_us')
        sample = tuple(number(item[k]) for k in ('elapsed_us', 'bytes', 'frames', 'dropped'))
        peak = number(item['drop_streak'])
        idr = number(item['idr_pts_us'], -1)
        if sample[0] <= self.last[0]:
            return None
        require(all(new >= old for new,old in zip(sample, self.last)) and
                peak <= sample[3] and idr >= self.idr)
        self.last = sample
        self.idr = idr
        if peak >= 2:
            return 0, peak, False, None
        micros, size, frames, dropped = (n-b for n,b in zip(sample, self.base))
        if micros >= 1000000:
            self.base = sample
            if self.applied and frames and size and (not plan['probe'] or self.idr >= self.first):
                return size*8000000/micros, int(bool(dropped)), True, (size, micros)
        return None


def audio_frame(pts):
    # The mixer timestamps sample i with floor(i * 1e6 / 48000).
    return (pts * 48000 + 999999) // 1000000


class OpusSender:
    """One continuous mix, shared only by seats authorized for its whole history."""
    def __init__(self, host):
        self.host = host
        self.encoder = None
        self.seats = {}
        self.pending = bytearray()
        self.end = 0  # Absolute sample watermark, including abandoned tails.
        self.deadline = None

    def clear(self):
        # A hard cut discards at most 479 buffered samples + 120 in the codec.
        if self.encoder:
            self.encoder.close()
            self.encoder = None
        self.pending.clear()
        self.seats.clear()
        self.deadline = None

    def remove(self, member):
        if self.seats.pop(member, None) is not None and not self.seats:
            self.clear()

    def push(self, pcm, pts, source, revision, evidence):
        first = audio_frame(pts)
        if first < self.end:  # Duplicate or overlapping source block.
            return
        host = self.host
        eligible = {m: m.admission for m in host.members.values()
                    if m.permits(m.admission, b'A', pts, source, revision, evidence)}
        for member, seat in tuple(self.seats.items()):
            if eligible.get(member) is not seat:
                self.remove(member)
        if not eligible:
            return
        if self.encoder and (self.source != source or self.revision != revision):
            self.clear()
        if self.encoder and (first != self.end or len(eligible) > len(self.seats)):
            # Only surviving old seats can receive the tail. Even a fully
            # committed newcomer must never hear the encoder's prior history.
            self.finish()
        if not self.encoder:
            # Finishing a segment may itself have resynchronized a full peer.
            self.seats = {m: seat for m, seat in eligible.items()
                          if m.permits(seat, b'A', pts, source, revision, evidence)}
            if not self.seats or host.read_gate() != 1:
                return self.clear()
            self.source, self.revision = source, revision
            self.pts, self.cursor = pts, first
            self.evidence = evidence
            self.encoder = host.video.Encoder(host.video.native)
            require(self.encoder.delay == OPUS_DELAY)
            self.skip = self.encoder.delay
        self.evidence = min(self.evidence, evidence)
        self.end = first + len(pcm) // 4
        self.pending.extend(pcm)
        self.deadline = NOW() + .030
        while len(self.pending) >= 4 * OPUS_SAMPLES:
            self.packet()

    def finish(self):
        # Drain only real input (possibly two padded packets), never during
        # revoke/stop. clear() also interrupts this loop on loss of the last seat.
        while self.encoder and self.cursor < self.end:
            self.packet()
        self.clear()

    def packet(self):
        if self.host.read_gate() != 1:
            return self.clear()
        size = 4 * OPUS_SAMPLES
        pcm = bytes(self.pending[:size]).ljust(size, b'\0')
        del self.pending[:size]
        valid = min(OPUS_SAMPLES - self.skip, self.end - self.cursor)
        flags = int(bool(self.skip)) | (2 if self.cursor + valid == self.end else 0)
        pts = number(self.pts)
        packet = (SSC2.pack(b'A', pts, self.source, self.revision)
                  + OPUS_HEADER.pack(flags, self.skip, valid) + self.encoder.encode(pcm))
        require(len(packet) + LENGTH.size == OPUS_WIRE)
        self.cursor += valid
        # All non-final spans are exact microseconds (360 or 480 samples).
        # Keeping the source origin also preserves non-grid fixture timestamps.
        self.pts += valid * 1000000 // 48000
        self.skip = 0
        if self.host.read_gate() != 1:
            return self.clear()
        for member, seat in tuple(self.seats.items()):
            if (self.seats.get(member) is not seat or member.admission is not seat or
                    not member.offer(packet, b'A', pts, self.source, self.revision, self.evidence)):
                self.remove(member)


class Listener:
    """One invitation. Already registered links outlive admission on its IP."""
    def __init__(self, host, interface):
        self.host, self.interface = host, interface
        self.tcp = self.udp = self.acceptor = None
        self.pending = set()

    @property
    def stopping(self):
        return self.host.stopping or self.host.listener is not self

    def accept(self, link):
        # Only QUIC calls this after the handshake. Capture this listener
        # before scheduling handle(), even if the same IP is later re-used.
        host = self.host
        if (self.stopping or host.check_stop() or len(host.tasks) >= MAX_PEERS
                or not self.interface.accepts(link.peer[0])):
            cleanup(link.close)
            return
        host.track(host.handle(link, self))

    async def prepare(self):
        host, ip = self.host, self.interface.ip
        if host.check_stop():
            return
        # Keep issuing a replacement identity (including any local file I/O)
        # off the publisher's event loop. Never bind from the background thread.
        self.tls, cfg, pin = (await asyncio.to_thread(issue, ip)
                              if host.listener else issue(ip))
        if host.check_stop():
            return
        if 'tcp' in host.transports:
            self.tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                self.tcp.bind((ip, 0))
                self.tcp.setblocking(False)
                if host.check_stop():
                    return
                self.tcp.listen(MAX_PEERS)
            except OSError:
                cleanup(self.tcp.close)
                self.tcp = None
        if host.check_stop():
            return
        if 'quic' in host.transports:
            with suppress(OSError):
                sock = udp_socket(ip)
                try:
                    if host.check_stop():
                        cleanup(sock.close)
                        return
                    port = sock.getsockname()[1]
                    _, self.udp = await asyncio.get_running_loop().create_datagram_endpoint(
                        lambda: Endpoint(self, cfg), sock=sock)
                except BaseException:
                    cleanup(sock.close)
                    raise
        if not host.check_stop():
            self.invite = Invite(ip, self.tcp.getsockname()[1] if self.tcp else 0,
                port if self.udp else 0, host.media, secrets.token_hex(16), pin, secrets.token_hex(32))

    def retire(self):
        if self.acceptor:
            cleanup(self.acceptor.cancel)
        if self.tcp:
            cleanup(self.tcp.close)
        for task in tuple(self.pending):
            cleanup(task.cancel)
        if self.udp:
            cleanup(self.udp.retire)


class Host:
    trace = None
    trace_serial = trace_epoch = 0

    def __init__(self, options, transports=('tcp', 'quic'), video=None):
        require(number(options['version']) == 2)
        self.video = video
        self.opus = OpusSender(self) if video else None
        self.oversize = False
        self.end_reason = 'stopped'
        self.session = binding_id(options['session'])
        self.interface = Interface(options['ip'], options['prefix'], options.get('index', 0))
        self.listener = self.rebinding = None
        self.serial = 0
        self.transports = transports
        self.media = options['media']
        checked_media(self.media, True)
        ceiling = number(options['ceiling_fps'])
        reference = number(options['reference_bps'], 1000000, 16000000)
        floor = number(options['floor_bps'], 500000, min(reference, 2500000))
        area = self.media['width'] * self.media['height']
        base = min(8000, max(1000, isqrt(area*4000**2//2073600)))
        require(options['preference'] in ('smooth', 'quality') and ceiling in (30, 60)
                and reference == base*(2000 if options['preference']=='quality' else 1000)
                and floor == max(500, base//4, min(2500, area*2500//8294400))*1000)
        self.plan = dict(options['plan'])
        for key in ('generation', 'revision', 'target_bps', 'peak_bps', 'fps'):
            number(self.plan[key], 1)
        for key in ('request_idr', 'suspended', 'probe', 'rebuild'):
            require(type(self.plan[key]) is bool)
        require(self.plan == dict(revision=1, generation=1, target_bps=reference,
                peak_bps=reference, fps=ceiling, request_idr=self.plan['request_idr'],
                suspended=False, probe=False, rebuild=False))
        self.budget = Budget(reference, floor, options['preference']=='quality', ceiling,
                             video_udp=bool(video))
        self.encoding = Encoding()
        self.trial = None
        self.last_video = self.last_audio = -1
        self.need_key = True
        self.capture = 0
        self.markers = deque(maxlen=MAX_ITEMS)  # bounded history of explicit requests
        self.mix = dict(revision=0, enabled=False, pts=0)
        self.proposal = self.mix.copy()
        self.through = self.granted = 0
        self.members = {}
        self.members_changed = False
        self.tasks = set()
        self.stopping = False
        self.changed = asyncio.Event()
        self.sample_at = NOW()
        self.bins = {}
        self.cursor = 0
        path = options['gate']
        require(isinstance(path, str) and os.path.isabs(path))
        with open(path, 'rb') as file:
            require(os.fstat(file.fileno()).st_size == 1)
            self.gate = mmap.mmap(file.fileno(), 1, access=mmap.ACCESS_READ)

        initial = self.gate[0]
        self.terminal = initial == 2
        if initial not in (0, 2):
            self.gate.close()
            raise ValueError('gate was not initially closed')

    def read_gate(self):
        level = 2 if self.terminal else self.gate[0]
        if level not in (0, 1):
            self.terminal = True
            return 2
        if level == 1 and self.proposal['enabled'] and self.proposal['revision'] > self.through:
            self.granted = self.proposal['revision']
        return level

    def check_stop(self):
        if self.stopping:
            return True
        level = self.read_gate()
        if level not in (0, 1):
            self.stopping = True
            if self.opus:
                cleanup(self.opus.clear)
            self.changed.set()
            self.budget.stop()
            for member in self.members.values():
                cleanup(member.stop, 'stopped')
        elif level == 1:
            # Every observation is a grant latch, not just the periodic poll.
            # Publish only a mix that the parent has actually opened.
            if self.granted and self.mix != self.proposal:
                self.activate_mix()
        elif self.granted:
            self.revoke(self.granted, explicit=True)
        return self.stopping

    def revoke(self, through, explicit):
        if through > self.through:
            self.through = through
            if self.opus:
                self.opus.clear()
            if self.granted <= through:
                self.granted = 0
            for member in self.members.values():
                member.clear(audio=True)
            if self.mix['revision'] <= through:
                self.budget.sound(NOW(), False)
        if explicit:
            # The sole synchronous media writer cannot have an outstanding
            # handoff here. The parent may also have a larger revoke in stdin.
            emit('sealed', session=self.session, through=self.through)

    def activate_mix(self):
        self.mix = self.proposal.copy()
        self.budget.invalidate()
        self.budget.sound(NOW(), self.mix['enabled'])
        for member in self.members.values():
            if member.active:
                member.notify('audio', generation=member.generation, **self.mix)
        self.reconcile()

    def audio_state(self, item):
        fields(item, 'session', 'revision', 'through', 'pts', 'enabled')
        snapshot = audio_snapshot(item)
        revision = snapshot['revision']
        through = number(item['through'])
        if (revision < self.proposal['revision'] or through < self.through or
                revision and revision <= self.through):
            return
        require((not revision and not through or revision > through) and
                snapshot['pts'] >= self.proposal['pts'])
        if revision == self.proposal['revision']:
            require(self.proposal == snapshot)
        else:
            require(through >= self.proposal['revision'] and self.read_gate() == 0)
            self.revoke(through, explicit=False)
            self.proposal = snapshot
            if not snapshot['enabled']:
                self.activate_mix()
        emit('audio_ack', session=self.session, through=through, **snapshot)

    def reconcile(self, refresh=False, joining=None):
        """Apply one budget to the encoder and all affected connections."""
        if self.stopping:
            return
        b = self.budget
        if not b.fault:
            self.trial = None
        probe = self.trial is not None
        rebuild, b.rebuild = b.rebuild, False
        target, fps = (b.floor, 15) if probe else (b.target, b.fps)
        prior = self.plan
        switch = (refresh or rebuild or prior['suspended'] != b.frozen or prior['probe'] != probe)
        if joining is not None:
            now = NOW()
            # A new path waiting for its endpoint or first IDR already uses
            # this source. Another approval may not repeatedly restart it.
            switch |= not any(m is not joining and (
                m.current(m.admission, now) if self.video else m.playing(now))
                for m in self.members.values())
        admission = switch or joining is not None
        request = switch or (joining is not None and not self.video)
        changed = admission or (target, fps) != (prior['target_bps'], prior['fps'])
        if changed:
            b.rev = number(b.rev+1)
            self.plan = dict(revision=b.rev, generation=number(prior['generation']+int(switch)),
                             target_bps=target, peak_bps=target, fps=fps, suspended=b.frozen,
                             request_idr=bool(request and target), rebuild=bool(rebuild or probe),
                             probe=probe)
            self.encoding = Encoding()
            b.invalidate()
            b.over = 0
            b.past.clear()
            self.sample_at = NOW()
            self.bins.clear()
            for member in self.members.values():
                member.delivered = 0
                member.video_net = member.video_wire = member.audio_wire = 0
                # A plan change restarts the budget measurements. Raw UDP
                # bytes already spent still belong to the next sample.
                member.video_sent = member.video_sent_wire = 0
            if switch:
                if self.opus:
                    self.opus.clear()
                self.need_key = True
                self.capture = 0
                self.markers.clear()
            valid = target and not b.frozen and not probe
            if admission and valid:
                self.markers.append(b.rev)
            if self.video:
                marker = (b.rev if admission else prior.get('admission_revision', 0)) if valid else 0
                self.plan.update(video_profile=SUNSHINE, admission_revision=marker)
            emit('video_plan', session=self.session, **self.plan)
        if self.trace:
            self.trace.plan(self, changed, admission, switch)
        for member in self.members.values():
            key = member.ticket
            if not member.active:
                continue
            if switch:
                # A partially submitted frame needs an explicit wire discontinuity.
                # A healthy peer with no partial frame keeps its clock and generation.
                # New media always changes wire generation on a real source
                # switch, including when an old ciphertext is already in flight.
                discontinuity = (member.video_path if self.video else
                                 member.queue and member.queue[0].offset)
                if (discontinuity and b.stream[key] == member.generation and
                        key not in b.paused and not b.frozen):
                    b.sync((key,))
                member.clear()
            if b.stream[key] > member.generation:
                # The last active decoder can also stop the shared encoder.
                # Preserve that viewer's actual cause across the global pause.
                if b.fault:
                    reason = 'encoder'
                elif b.paused.get(key) == 'decode':
                    reason = 'decoder'
                elif b.frozen or key in b.paused:
                    reason = 'bandwidth'
                else:
                    reason = ''
                member.transition(b.stream[key], reason)
            # After a real source restart, parked approvals also belong to
            # the new source. current() still denies them until their own
            # recovery succeeds, even if everyone else has resumed.
            if (switch or member is joining) and member.active and not b.frozen and not probe:
                minimum = 0 if switch and not self.video else None
                member.admission = Admission(key, self.plan['generation'], member.generation,
                                             b.rev, self.last_video, minimum)
            if member is not joining:
                member.open_video()
        self.changed.set()

    def resync(self, member):
        if self.video:
            member.video_failures += 1
            if max(member.video_failures, member.video_delta_failures) >= 3:
                member.stop('lost')
                return
        self.budget.sync((member.ticket,))
        self.reconcile()

    def video_feedback(self, item):
        if self.stopping or item['session'] != self.session:
            return
        b = self.budget
        base = self.encoding.base
        result = self.encoding.observe(item, self.plan)
        if result is None:
            if b.video_udp and self.encoding.base != base:
                # An empty complete window breaks the streak. Partial and
                # stale reports leave the window base in place.
                b.over = 0
            return
        now = NOW()
        if isinstance(result, Applied):
            if self.video:
                return
            for member in self.members.values():
                seat = member.admission
                if (member.bound(seat, now) and seat.minimum is None and
                        item['revision'] >= seat.marker and result.first > seat.after):
                    seat.minimum = result.first
            return
        actual, drops, accepted, window = result
        if self.trial is not None:
            b.device_check(now, b.rev, accepted and not drops and actual <= b.floor)
            self.trial = None
        elif b.active:
            b.encoder(now, b.rev, actual, drops, accepted, window=window)
        elif accepted and not drops and actual <= b.target:
            b.demand = now, actual
        self.reconcile()

    def source_packet(self, data):
        if self.trace and data[:1] in (b'i', b'v'):
            self.trace.slot()['source_seen'] += 1
        data, kind, pts, generation, revision, evidence = local_media(data)
        if (self.check_stop() or self.plan['suspended'] or generation != self.plan['generation']
                or self.video and self.plan['probe']):
            return
        if kind == b'A':
            if (revision != self.mix['revision'] or revision <= self.through or
                    revision != self.granted or pts < self.mix['pts'] or pts <= self.last_audio):
                return
            self.last_audio = pts
            if self.opus:
                return self.opus.push(data[SSC2.size:], pts, generation, revision, evidence)
        else:
            # Reject old or unissued surfaces before touching any clock. A
            # protected static refresh may retain the latest accepted marker.
            if (not evidence or evidence < self.capture or
                    evidence != self.capture and evidence not in self.markers or
                    kind != b'I' and (self.need_key or not self.video and evidence > self.capture)):
                return
            if self.video:
                if pts <= self.last_video:
                    return
                if len(data) - SSC2.size > self.video.MAX_AU:
                    if self.oversize:
                        self.stop_unsupported()
                    else:
                        self.oversize = True
                        self.reconcile(refresh=True)
                    return
                self.oversize = False
                now = NOW()
                for member in self.members.values():
                    seat = member.admission
                    if (member.bound(seat, now) and seat.minimum is None and
                            evidence >= seat.marker and pts > seat.after):
                        seat.minimum = pts
            else:
                require(pts > self.last_video)
            self.last_video, self.capture, self.need_key = pts, evidence, False
            if self.trace:
                row = self.trace.slot()
                row['source_ok'] += 1
                row['source_bytes'] += len(data) - SSC2.size
                row['source_idr'] += int(kind == b'I')
                row['source_pts_us'] = pts
        for member in self.members.values():
            member.offer(data, kind, pts, generation, revision, evidence)

    def stop_unsupported(self):
        self.end_reason = 'unsupported'
        self.stopping = True
        if self.opus:
            cleanup(self.opus.clear)
        self.budget.stop()
        for member in self.members.values():
            cleanup(member.stop, self.end_reason)
        self.changed.set()

    def trace_request(self, item):
        # Local IPC only. Never re-use a retired epoch, even when an old
        # request arrives with a newer serial. Rebind has its own sequence.
        try:
            fields(item, 'session', 'serial', 'epoch')
            serial = number(item['serial'], self.trace_serial + 1)
            epoch = number(item['epoch'])
            if (item['session'] != self.session or epoch and
                    (not epoch % 2 or epoch < self.trace_epoch or
                     epoch == self.trace_epoch and not self.trace)):
                return
            self.trace_serial = serial
            if not epoch or self.stopping:
                self.trace = self.budget.trace = None
            elif epoch != self.trace_epoch:
                self.trace = self.budget.trace = None
                self.trace = self.budget.trace = HostTrace(self, epoch)
                self.trace_epoch = epoch
            sample = self.trace.poll() if self.trace else {}
            emit('trace', session=self.session, serial=serial, epoch=epoch, sample=sample)
            if sample:
                self.trace.reported()
        except (KeyError, TypeError, ValueError, OSError, OverflowError):
            # A malformed measurement or unavailable diagnostic output must
            # not be dispatched as a production command or retire the host.
            return

    def command(self, data):
        if not data.startswith(b'{'):
            self.source_packet(data)
            return True
        item = unpack(data)
        op = item['op']
        if op == 'trace':
            self.trace_request(item)
            return True
        if op == 'stop':
            self.stopping = True
            return False
        if op in ('allow', 'deny', 'remove'):
            member = self.members.get(binding_id(item['id']))
            if member:
                member.decide(op)
        elif item['session'] == self.session:
            if op == 'rebind':
                fields(item, 'session', 'serial', 'ip', 'prefix', 'index')
                serial = number(item['serial'])
                if (serial == self.serial + 1 and not self.check_stop() and
                        (self.rebinding is None or self.rebinding.done())):
                    self.serial = serial
                    self.rebinding = asyncio.create_task(self.rebind(item))
                    self.rebinding.add_done_callback(self.rebind_finished)
            elif op == 'audio_state':
                self.audio_state(item)
            elif op == 'revoke':
                fields(item, 'session', 'through')
                self.revoke(number(item['through']), explicit=True)
            else:
                require(op in ('video_applied', 'video_stats'))
                self.video_feedback(item)
        return True

    def receipt(self, now, count=0):
        b = self.budget
        if count:
            slot = int((now - self.sample_at) / .008)
            self.bins[slot] = self.bins.get(slot, 0) + count
        if not b.paused or b.frozen:
            return
        for member in self.members.values():
            if member.active and not member.suspended:
                fresh, late = member.playback.status(now, b.fps)
                if not fresh or late or member.oldest(now)-member.pulse.rtt(now) >= .04:
                    b.receipts.add(now, count, False)
                    b.window = None
                    if b.recovery:
                        b.release()
                    return
        b.receipts.add(now, count, True)

    def sample(self, now):
        span = now-self.sample_at
        peers = {}
        for member in self.members.values():
            if member.active and not member.suspended:
                fresh, late, evidence = member.playback.sample(now, self.budget.fps)
                peers[member.ticket] = Sample(member.delivered, member.oldest(now), fresh, late,
                                              member.total(), member.pulse.rtt(now),
                                              member.video_net, member.video_wire, member.audio_wire,
                                              member.video_sent, member.udp_sent,
                                              member.video_sent_wire, playback_evidence=evidence)
            member.delivered = 0
            member.video_net = member.video_wire = member.audio_wire = 0
            member.video_sent = member.udp_sent = member.video_sent_wire = 0
        bins = sorted(self.bins.values(), reverse=True)
        self.bins.clear()
        self.sample_at = now
        self.budget.tick(now, span, peers, 1000*bins[2] if len(bins)>=3 else 0)
        self.reconcile()

    def probes(self, now):
        b = self.budget
        if b.fault:
            if self.trial is None and now >= b.device_until:
                self.trial = now
                self.reconcile()
            elif self.trial is not None and now-self.trial > 4:
                b.device_check(now, b.rev, False)
                self.trial = None
                self.reconcile()
            return
        if b.recovery:
            b.retain(now, {k for k in b.probes if (m := self.members.get(k)) and
                           m.active and m.suspended and m.generation == b.stream.get(k) and
                           0 < m.pulse.rtt(now) <= MAX_AGE and
                           m.playback.status(now, b.ceiling, suspended=True) == (True, False)})
        train = b.train
        if train:
            deadline = train.at + (MAX_AGE-.01 if b.frozen else LOCAL_DEADLINE)
            replies = {}
            for key in train.keys:
                member = self.members.get(key)
                probe = member and member.probe
                if (probe and probe.train is train and probe.last and
                        probe.sent == probe.acked == train.size and member.active and
                        member.suspended and member.generation == probe.generation):
                    fresh, late = member.playback.status(now, b.ceiling, suspended=True)
                    through = now if b.frozen else deadline
                    fresh &= member.playback.at <= through
                    replies[key] = Reply(train.token, probe.first, probe.last,
                                         member.pulse.rtt(now, through), key,
                                         probe.generation, fresh, not late)
            if len(replies) == len(train.keys) or now >= deadline:
                self.receipt(now)
                if b.finish_probe(now, train, replies):
                    self.reconcile()  # Only a global thaw changes the source.
            return
        if not (b.paused or b.frozen) or now-b.probe_time < HEARTBEAT:
            return
        available = [k for k, m in self.members.items() if m.active and m.suspended and
                     not m.controls and not m.flight() and not m.link.pending() and m.pulse.rtt(now)]
        # A heartbeat and a recovery probe can coincide every two seconds.
        # QUIC retains sent control bytes until ACK. Starting with the other
        # viewers on every such tick can permanently exclude a ready viewer.
        # Recheck on the next maintenance tick, without reserving a probe or
        # admitting anyone before their transport has drained.
        if (b.frozen and available and now < b.probe_time + HEARTBEAT + PROBE_DRAIN_GRACE
                and any(k in b.active and m.active and m.suspended and not m.flight()
                        and (m.controls or m.link.pending()) and 0 < m.pulse.rtt(now) <= MAX_AGE
                        and m.generation == b.stream.get(k)
                        and m.playback.status(now, b.ceiling, suspended=True) == (True, False)
                        for k, m in self.members.items())):
            return
        train = b.begin_probe(now, available)
        if train:
            for key in train.keys:
                self.members[key].probe = Probe(train, b.stream[key])
            self.changed.set()

    def maintain(self, now):
        b = self.budget
        for member in self.members.values():
            if member.closed.is_set():
                continue
            member.reconsider(now)
            if b.video_udp:
                member.check_video_path(now)
            if member.closed.is_set():
                continue
            if now >= member.pulse.last + LIVENESS:
                member.stop('lost')
                continue
            seq = member.pulse.ping(now, member.oldest(now) < .04 and
                                    not member.controls and not member.link.pending())
            if seq:
                member.notify('alive', seq=seq)
                if member.probe and member.probe.train is not b.train:
                    # This echo on the same ordered stream proves all fragments
                    # of an interrupted train have arrived. Never use it as rate evidence.
                    member.probe.retired_ping = member.probe.retired_ping or seq
        if self.opus and self.opus.deadline is not None and now >= self.opus.deadline:
            self.opus.finish()
        self.receipt(now)
        if now-self.sample_at >= .25:
            self.sample(now)
        self.probes(NOW())
        if b.promote(NOW()):
            self.reconcile()

    def dispatch(self, now):
        # Round-robin among peers. One synchronous submission, then yield so
        # revocation, heartbeats and withdrawals can overtake remaining media.
        members = tuple(self.members.values())
        if not members:
            return False
        self.cursor %= len(members)
        order = members[self.cursor:] + members[:self.cursor]
        train = self.budget.train
        modes = ['control', 'media']
        if train:
            early = (now-train.at < .008 and
                     all(not m.queue or now-m.queue[0].queued < .04 for m in members))
            modes.insert(1 if early else 2, 'probe')
        for mode in modes:
            for i, member in enumerate(order):
                if member.closed.is_set():
                    continue
                try:
                    if mode == 'control':
                        if (member.confirmed and not member.approval and not member.controls and
                                member.link.pending() <= FLIGHT):
                            member.approve()
                        sent = member.write_control()
                    elif mode == 'media':
                        sent = member.write_media()
                    else:
                        probe = member.probe
                        sent = (probe and probe.train is train and member.active and member.suspended
                                and not member.controls and probe.generation == member.generation
                                and now < train.at + (MAX_AGE if self.budget.frozen else LOCAL_DEADLINE)
                                and probe.send(member))
                except (OSError, ConnectionError, RuntimeError, ValueError):
                    member.stop('lost')
                    continue
                if sent:
                    self.cursor += i+1
                    return True
        return False

    async def publisher(self):
        next_tick = NOW()
        while not self.check_stop():
            self.changed.clear()
            if self.members_changed:
                self.members_changed = False
                self.reconcile()
            now = NOW()
            if now >= next_tick:
                self.maintain(now)
                next_tick = now+.005
            if self.dispatch(now):
                await asyncio.sleep(0)
            else:
                with suppress(TimeoutError):
                    async with asyncio.timeout(max(0., next_tick-NOW())):
                        await self.changed.wait()
        return self.end_reason

    async def parent(self, inbox):
        while not self.stopping:
            data = await inbox.get()
            if self.check_stop():
                break
            if isinstance(data, Listener):
                # A failed accept may have queued its notification just before
                # this listener retired. It cannot end the replacement session.
                if data is not self.listener:
                    continue
                data = None
            if not data:
                self.stopping = True
                self.end_reason = 'lost'
                break
            if not self.command(data):
                break
        return self.end_reason

    async def handle(self, link, listener=None):
        registered = None
        try:
            if listener is not None:
                require(listener is self.listener)
                listener.pending.add(asyncio.current_task())
            async with asyncio.timeout(6):
                require(link.local[0] == self.interface.ip and not self.check_stop())
                require(self.interface.accepts(link.peer[0]))
                require(unpack(await receive(link.inputs[0])) == dict(op='hello'))
                require(listener is self.listener and not self.check_stop())
                member = Member(self, link)
                invite = self.invite
                profile = wire_profile(self.video)
                await link.send(control('session', public=invite.public, **member.binding, **profile))
                item = unpack(await receive(link.inputs[0]))
                require(item['op'] == 'apply' and item['id'] == member.ticket and
                        item['room'] == invite.room)
                if not secrets.compare_digest(item['secret'], invite.secret):
                    return await finish(link, 'mismatch', member.binding)
                if not matches_profile(item, profile):
                    return await finish(link, 'unsupported', member.binding)
                name = display_name(item['name'])
            # No await from this check through registration. A pre-switch
            # hello / TLS handshake is not a ticket on the replacement IP.
            require(listener is self.listener and invite is self.invite and
                    self.interface.accepts(link.peer[0]) and not self.check_stop())
            self.budget.request(NOW(), member.ticket)
            member.deadline = self.budget.pending[member.ticket]
            self.members[member.ticket] = member
            try:
                if listener is not None:
                    listener.pending.discard(asyncio.current_task())
                    if link.kind == 'quic':
                        listener.udp.registered.add(link)
                        registered = listener.udp
                await member.run(name)
            finally:
                self.members.pop(member.ticket, None)
        except Exception:
            # Malformed input, disconnect and slow peers affect only this link.
            pass
        finally:
            if listener is not None:
                listener.pending.discard(asyncio.current_task())
            cleanup(link.close)
            if registered is not None:
                registered.release(link)

    def track(self, coroutine):
        task = asyncio.create_task(coroutine)
        self.tasks.add(task)
        task.add_done_callback(self.tasks.discard)
        return task

    async def accept_tls(self, sock, listener):
        loop = asyncio.get_running_loop()
        reader = asyncio.StreamReader(limit=MAX_CONTROL)
        protocol = asyncio.StreamReaderProtocol(reader)
        transport = None
        try:
            if listener.stopping or self.check_stop():
                return
            listener.pending.add(asyncio.current_task())
            transport, _ = await loop.connect_accepted_socket(lambda: protocol, sock, ssl=listener.tls,
                ssl_handshake_timeout=3, ssl_shutdown_timeout=.4)
            link = Tcp(reader, asyncio.StreamWriter(transport, protocol, reader, loop))
            await self.handle(link, listener)
        except Exception:
            pass
        finally:
            listener.pending.discard(asyncio.current_task())
            cleanup((transport or sock).close)

    async def accept_tcp(self, server, listener, inbox):
        loop = asyncio.get_running_loop()
        try:
            while not self.stopping and listener is self.listener:
                sock, peer = await loop.sock_accept(server)
                # Bound incomplete handshakes too.
                if (listener is not self.listener or self.check_stop() or len(self.tasks) >= MAX_PEERS
                        or not self.interface.accepts(peer[0])):
                    cleanup(sock.close)
                else:
                    self.track(self.accept_tls(sock, listener))
        except OSError:
            if not self.stopping and listener is self.listener:
                await inbox.put(listener)

    async def listen(self, interface):
        listener = Listener(self, interface)
        try:
            await listener.prepare()
            if self.check_stop():
                return
            if listener.tcp:
                listener.acceptor = asyncio.create_task(
                    self.accept_tcp(listener.tcp, listener, self.inbox))
            # One event-loop turn publishes both transports and the credentials.
            previous = self.listener
            self.listener, self.interface, self.invite = listener, interface, listener.invite
            if previous:
                previous.retire()
        finally:
            if self.listener is not listener:
                listener.retire()

    async def rebind(self, item):
        serial = item['serial']
        previous = self.listener
        try:
            interface = Interface(item['ip'], item['prefix'], item['index'])
            changed = (interface.ip != self.interface.ip or
                       interface.network != self.interface.network or
                       interface.index != self.interface.index)
            if interface.ip != self.interface.ip:
                await self.listen(interface)
        except Exception:
            if self.listener is not previous:
                raise  # Committed. Never claim the previous invitation still works.
            if not self.check_stop():
                emit('retained', session=self.session, serial=serial)
            return
        if self.check_stop():
            return
        # Preserve the object used by in-flight video probes. Re-check only
        # members of this IP, including an earlier visit to it (A -> B -> A).
        self.interface.network, self.interface.index = interface.network, interface.index
        for member in self.members.values():
            bound = member.interface
            if bound.ip == interface.ip:
                bound.network, bound.index = interface.network, interface.index
                if not bound.accepts(member.link.peer[0]):
                    member.stop('lost')
        if not self.check_stop():
            if changed and self.trace:
                self.trace.slot()['routes'] += 1
            emit('rebound', session=self.session, serial=serial, invite=self.invite.text())

    def rebind_finished(self, task):
        # A broken parent pipe or an unexpected post-commit failure leaves no
        # safe receipt. Observe the task and wake serve() for normal shutdown.
        if not task.cancelled() and task.exception() is not None and not self.stopping:
            self.end_reason = 'lost'
            self.stopping = True
            self.changed.set()

    async def run(self, inbox):
        with self.gate:
            return await self.serve(inbox)

    async def serve(self, inbox):
        if self.check_stop():
            return 'stopped'
        self.inbox = inbox
        jobs = []
        reason = 'lost'
        try:
            await self.listen(self.interface)
            if self.check_stop():
                return 'stopped'
            emit('ready', session=self.session, invite=self.invite.text(), trace_v=1)
            jobs = [asyncio.create_task(self.publisher()), asyncio.create_task(self.parent(inbox))]
            done, _ = await asyncio.wait(jobs, return_when=asyncio.FIRST_COMPLETED)
            reason = next(iter(done)).result()
            return reason
        finally:
            self.stopping = True
            if self.opus:
                cleanup(self.opus.clear)
            self.budget.stop()
            if self.rebinding:
                jobs.append(self.rebinding)
            if self.listener:
                self.listener.retire()
                if self.listener.acceptor:
                    jobs.append(self.listener.acceptor)
            await cancel(*jobs)
            for member in self.members.values():
                cleanup(member.stop, reason)
            if self.tasks:
                _, pending = await asyncio.wait(self.tasks, timeout=.55)
                await cancel(*pending)


@asynccontextmanager
async def dial(interface, target, kind, seen):
    ip = target.ip
    alpn = target.alpn
    port = target.tcp if kind == 'tcp' else target.udp
    interface.check_route(ip, port)
    loop = asyncio.get_running_loop()
    if kind == 'tcp':
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        writer = None
        try:
            sock.setblocking(False)
            sock.bind((interface.ip, 0))
            await loop.sock_connect(sock, (ip, port))
            seen.set()
            reader, writer = await asyncio.open_connection(sock=sock, ssl=tls_context(False, alpn),
                server_hostname=ip, ssl_handshake_timeout=ATTEMPT, ssl_shutdown_timeout=.4)
            yield Tcp(reader, writer, alpn)
        finally:
            if writer:
                writer.close()
            else:
                sock.close()
    else:
        config = quic_config(False, alpn)
        config.server_name = ip
        sock = udp_socket(interface.ip)
        transport = None
        try:
            transport, link = await loop.create_datagram_endpoint(
                lambda: Quic(QuicConnection(configuration=config), peer=(ip, port), alpn=alpn), sock=sock)
            try:
                link.connect(link.peer)
                await link.established.wait()
                if link.dial_error:
                    raise link.dial_error
                require(link.ready and not link._quic.is_closing())
                yield link
            finally:
                if link.reply:
                    seen.set()
                link.close()
        finally:
            if transport:
                transport.close()
            else:
                sock.close()


class ViewerPipe:
    """Keep a stalled local decoder pipe out of the network event loop.

    This writer has no network access. FIFO order includes playback-state events,
    their media and the final reason. Account for the item inside os.write too.
    """
    def __init__(self):
        self.queue = deque()
        self.ready = threading.Condition()
        self.size = 0
        self.failed = self.sealed = self.finishing = False
        self.writing = None
        self.thread = threading.Thread(target=self.write, daemon=True)
        self.thread.start()

    def put(self, data):
        with self.ready:
            if (self.failed or self.sealed or len(self.queue) + (self.writing is not None) >= MAX_ITEMS
                    or self.size + len(data)+4 > MAX_BACKLOG):
                raise BrokenPipeError()
            self.queue.append(data)
            self.size += len(data)+4
            self.ready.notify()

    def emit(self, op, **values):
        self.put(control(op, **values))

    def write(self):
        try:
            while True:
                with self.ready:
                    self.ready.wait_for(lambda: self.queue or self.finishing)
                    if not self.queue:
                        return
                    self.writing = data = self.queue.popleft()
                output(data)
                with self.ready:
                    self.writing = None
                    self.size -= len(data)+4
        except OSError:
            with self.ready:
                self.failed = True

    def seal(self):
        with self.ready:
            self.sealed = True
            # The writer may already be in os.write. Drop every media record
            # it has not taken, retaining earlier control events and their order.
            self.queue = deque(data for data in self.queue if data.startswith(b'{'))
            self.size = sum(len(data)+4 for data in self.queue)
            if self.writing is not None:
                self.size += len(self.writing)+4

    def finish(self, reason):
        with self.ready:
            end = control('end', reason=reason)
            self.queue.append(end)
            self.size += len(end)+4
            self.finishing = True
            self.ready.notify()
        # The peer has already closed. A parent that stopped reading cannot
        # keep its abandoned worker alive indefinitely.
        self.thread.join(.45)


class AudioPreroll:
    """Only current approved PCM waiting briefly for a complete first DU."""
    def __init__(self):
        self.pending = deque()
        self.size = 0
        self.timer = None

    def trim(self, now, incoming=0):
        while self.pending and (now >= self.pending[0][0] or incoming and (
                self.size + incoming > PCM_PREROLL_BYTES
                or len(self.pending) >= PCM_PREROLL_ITEMS)):
            _, data = self.pending.popleft()
            self.size -= len(data) - SSC2.size

    def expire(self):
        self.timer = None
        self.trim(NOW())
        self.arm()

    def arm(self):
        if self.pending and self.timer is None:
            self.timer = asyncio.get_running_loop().call_later(
                max(0., self.pending[0][0] - NOW()), self.expire)

    def put(self, data):
        now = NOW()
        size = len(data) - SSC2.size
        self.trim(now, size)
        self.pending.append((now + PCM_PREROLL, data))
        self.size += size
        self.arm()

    def take(self):
        self.trim(NOW())
        packets = [data for _, data in self.pending]
        self.clear()
        return packets

    def clear(self):
        if self.timer:
            self.timer.cancel()
            self.timer = None
        self.pending.clear()
        self.size = 0


def opus_header(data):
    require(len(data) + LENGTH.size == OPUS_WIRE)
    kind, pts, generation, revision = SSC2.unpack_from(data)
    require(kind == b'O')
    number(pts)
    number(generation, 1)
    number(revision, 1)
    flags, skip, valid = OPUS_HEADER.unpack_from(data, SSC2.size)
    require(flags <= 3 and skip == (OPUS_DELAY if flags & 1 else 0) and
            0 < valid <= OPUS_SAMPLES - skip and (flags & 2 or skip + valid == OPUS_SAMPLES))
    return pts, generation, revision, flags, skip, valid


class OpusReceiver:
    """Decode in reliable stream order, independently of the first playable IDR."""
    def __init__(self, video):
        self.video = video
        self.decoder = None
        self.end = 0

    def clear(self):
        if self.decoder:
            self.decoder.close()
            self.decoder = None

    def decode(self, data, header):
        pts, generation, revision, flags, skip, valid = header
        first = audio_frame(pts)
        if flags & 1:
            require(first >= self.end)
            self.clear()
            self.decoder = self.video.Decoder(self.video.native)
            require(self.decoder.delay == OPUS_DELAY)
        else:
            require(self.decoder and first == self.end and pts == self.next_pts)
        pcm = self.decoder.decode(data[SSC2.size + OPUS_HEADER.size:])
        require(len(pcm) == 4 * OPUS_SAMPLES)
        self.end = first + valid
        self.next_pts = pts + valid * 1000000 // 48000
        if flags & 2:
            self.clear()
        return SSC2.pack(b'A', pts, generation, revision) + pcm[4*skip:4*(skip+valid)]


class Viewer:
    def __init__(self, options, video=None):
        self.interface = Interface(options['ip'], options['prefix'], options.get('index', 0))
        self.invite = Invite.parse(options['invite'])
        self.name = display_name(options['name'])
        self.neighbor = asyncio.get_running_loop().create_future()
        self.approved = False
        self.confirmed = False
        self.audio = self.invite.media['audio']
        self.timeline = Timeline()
        self.decision = self.delayed = None
        self.session = binding_id(options['session'])
        require(number(options['version'], 1, 2) == self.invite.version)
        self.dynamic = self.invite.version == 2
        self.video = video if self.dynamic else None
        self.opus = OpusReceiver(self.video) if self.video else None
        self.preroll = AudioPreroll() if self.video else None
        self.video_path = self.video_task = None
        self.video_frame = 0
        self.playback, self.assembly = Playback(), Assembly()
        self.ready, self.transition = asyncio.Event(), asyncio.Event()
        self.approvals = set()
        self.received = {VIDEO: 0, AUDIO: 0}
        self.receipts = {}
        self.reported = self.probe_seq = 0
        self.last_video = self.last_audio = -1
        self.start = None
        self.closed = self.peer_ending = False
        self.end_reason = self.ending_video_task = None
        self.pipe = ViewerPipe()

    async def connect(self, stack):
        kind = 'tcp' if self.invite.tcp else 'quic'
        loop = asyncio.get_running_loop()
        deadline = loop.time() + 2 * ATTEMPT
        for attempt in range(2):
            seen = asyncio.Event()
            try:
                async with asyncio.timeout_at(min(deadline, loop.time() + ATTEMPT)):
                    return await stack.enter_async_context(dial(self.interface, self.invite, kind, seen))
            except OSError as exc:
                silent = isinstance(exc, TimeoutError)
                retryable = silent or exc.errno in (errno.EHOSTUNREACH, getattr(errno, 'EHOSTDOWN', -1))
                if self.closed or attempt or seen.is_set() or not retryable:
                    raise
                self.pipe.emit('neighbor')
                async with asyncio.timeout_at(deadline):
                    status = await self.neighbor
                # A reachable peer need not have a local ARP entry. The parent
                # verifies interface stability and dial rechecks the source.
                require(status.get('changed') is False)
                if silent and kind == 'tcp' and self.invite.udp:
                    kind = 'quic'
                elif not silent:
                    await asyncio.sleep(.2)
        raise ConnectionError()

    async def apply(self):
        link = self.link
        port = self.invite.tcp if link.kind == 'tcp' else self.invite.udp
        if (link.local[0] != self.interface.ip or link.peer != (self.invite.ip, port)
                or not secrets.compare_digest(link.fingerprint(), self.invite.pin)):
            raise IdentityError()
        await link.send(control('hello'))
        item = unpack(await receive(link.inputs[0]))
        if self.closed:
            return
        if (item['op'] != 'session' or item['public'] != self.invite.public
                or item['room'] != self.invite.room or not re.fullmatch('[0-9a-f]{32}', item['id'])):
            raise IdentityError()
        self.binding = dict(room=self.invite.room, id=item['id'])
        profile = wire_profile(self.video)
        if not matches_profile(item, profile):
            raise UnsupportedVideo()
        await link.send(control('apply', secret=self.invite.secret, name=self.name,
                                **self.binding, **profile))
        if not self.closed:
            self.pipe.emit('waiting', protocol=link.kind)

    def approval(self, item):
        require(self.confirmed and type(item['audio']) is bool and
                item == dict(op='approved', audio=item['audio'], **self.binding))
        require(self.invite.media['audio'] or not item['audio'])
        if not self.approved:
            self.approved = True
            self.decision = item
            self.audio = item['audio']
            self.pipe.emit('approved', media=self.invite.media, protocol=self.link.kind)
            if self.audio != self.invite.media['audio']:
                self.pipe.emit('audio', enabled=self.audio)
        else:
            # QUIC control, video and audio can arrive in any order.
            require(self.link.kind == 'quic' and self.decision == item)

    def legacy_media(self, data, stream):
        if self.closed:
            return
        require(self.approved)
        lane, _ = self.timeline.validate(data)
        require((self.link.kind == 'tcp' or stream == lane) and
                (lane != AUDIO or self.invite.media['audio']))
        if lane != AUDIO or self.audio:
            self.pipe.put(data)

    async def legacy_lane(self, stream):
        reader = self.link.inputs[stream]
        item = unpack(await receive(reader))
        if self.closed:
            return
        self.approval(item)
        while not self.closed:
            self.legacy_media(await receive(reader, MAX_PACKET), stream)

    async def legacy_watch(self):
        reader = self.link.inputs[0]
        control_approved = False
        while not self.closed:
            async with asyncio.timeout(LIVENESS):
                data = await receive(reader, MAX_PACKET if control_approved and
                                     self.link.kind == 'tcp' else MAX_CONTROL)
            if self.closed:
                return
            if not data.startswith(b'{'):
                require(control_approved and self.link.kind == 'tcp')
                self.legacy_media(data, 0)
                continue
            item = unpack(data)
            op = item['op']
            if item == dict(op='alive'):
                continue
            if op == 'audio':
                require(control_approved and type(item['enabled']) is bool
                        and (not item['enabled'] or self.invite.media['audio']))
                self.audio = item['enabled']
                self.pipe.emit('audio', enabled=self.audio)
                continue
            require(all(item[k] == v for k, v in self.binding.items()))
            if op == 'confirm':
                require(not self.confirmed and re.fullmatch('[0-9a-f]{32}', item['nonce']))
                self.confirmed = True
                await self.link.send(control('confirmed', nonce=item['nonce'], **self.binding))
            elif op == 'approved':
                require(not control_approved)
                self.approval(item)
                control_approved = True
            elif op == 'end':
                reason = item['reason']
                require(reason == 'stopped' or (reason == 'removed' if self.approved else
                        reason in ('denied', 'timeout', 'mismatch')))
                return await self.peer_end(reason)
            else:
                raise ValueError('unexpected control')

    async def legacy_heartbeat(self):
        end = time.monotonic() + APPROVAL + 2
        while not self.closed:
            await asyncio.sleep(HEARTBEAT)
            if self.closed:
                return
            if not self.approved and time.monotonic() > end:
                return 'timeout'
            await self.link.send(control('alive'))

    def post(self, op, **values):
        packet = frame(control(op, **self.binding, **values))
        require(len(packet) <= MAX_CONTROL and self.link.pending()+len(packet) <= RESERVE)
        self.link.submit(packet, 0)

    def activate(self, item, stream):
        profile = wire_profile(self.video)
        if not matches_profile(item, profile):
            raise UnsupportedVideo()
        fields(item, 'room', 'id', 'generation', 'revision', 'pts', 'enabled', 'suspended', *profile)
        require(self.confirmed and not self.approved and stream not in self.approvals and
                all(item[k] == v for k,v in self.binding.items()) and
                item['op'] == 'approved' and number(item['generation']) == 1 and
                type(item['suspended']) is bool)
        snapshot = audio_snapshot(item)
        if self.decision is not None:
            require(self.decision == item)
        self.approvals.add(stream)
        self.decision = item
        if self.approvals == set(self.link.inputs):
            self.approved = True
            self.mix, self.generation, self.suspended = snapshot, 1, item['suspended']
            self.pipe.emit('approved', media=self.invite.media, protocol=self.link.kind, generation=1,
                 suspended=self.suspended, **self.mix, **(dict(video_profile=SUNSHINE) if self.video else {}))
            self.ready.set()

    def close_video(self):
        if self.preroll is not None:
            self.preroll.clear()
            self.opus.clear()
        path, self.video_path = self.video_path, None
        task, self.video_task = self.video_task, None
        if task and task is not asyncio.current_task():
            task.cancel()
        if path:
            path.close()

    def seal(self, reason=None):
        # Latch before waking other lanes or starting a potentially blocking bye.
        if self.closed:
            return
        self.closed, self.end_reason = True, reason
        self.pipe.seal()
        self.ending_video_task = self.video_task
        self.close_video()
        self.assembly.reset()
        if self.delayed:
            self.delayed.cancel()
            self.delayed = None
        self.receipts.clear()
        self.transition.set()
        self.ready.set()

    def install_video(self, item):
        fields(item, 'room', 'id', 'generation', 'port', 'key', 'token')
        epoch = number(item['generation'], 1)
        require(self.approved)
        if epoch < self.generation:
            return
        require(epoch == self.generation and not self.suspended and self.video_path is None)
        video = self.video
        key = video.decode_hex(item['key'], video.KEY_BYTES)
        token = video.decode_hex(item['token'], video.TOKEN_BYTES)
        endpoint = self.link.peer[0], number(item['port'], 1, 65535)
        require(self.link.local[0] == self.interface.ip and self.interface.accepts(endpoint[0]))
        sock = udp_socket(self.link.local[0])
        path = video.ReceivePath(video.native, sock, endpoint, key, token,
                                 self.invite.media['bits'], self.interface.video_route(sock))
        self.video_path = path
        self.video_frame = 0

        def confirm(challenge):
            if not self.closed and self.video_path is path and self.generation == epoch:
                self.post('video_ready', generation=epoch, challenge=challenge.hex())

        def submit(au, key, frame_id, pts):
            if self.closed or self.video_path is not path or self.generation != epoch or self.suspended:
                return
            require(frame_id > self.video_frame)
            self.video_frame = frame_id
            kind = b'I' if key else b'V'
            self.media(SSC2.pack(kind, pts, epoch, 0) + au, VIDEO)
            if not self.closed:
                self.post('video_ack', generation=epoch, frame=frame_id, bytes=len(au))

        async def read_video():
            with suppress(Exception):
                await path.run(confirm, submit)
            if self.video_path is path:
                self.seal()
                self.link.close()

        self.video_task = asyncio.create_task(read_video())

    def state(self, item):
        require(self.approved)
        op = item['op']
        epoch = number(item['generation'], 1)
        if epoch < self.generation:
            return
        if epoch > self.generation and getattr(self, 'video', None):
            self.close_video()
        if op == 'paused':
            fields(item, 'room', 'id', 'generation', 'reason')
            require(item['reason'] in ('decoder', 'encoder', 'bandwidth'))
            if epoch == self.generation:
                return
            self.suspended = True
            self.pipe.emit(op, generation=epoch, reason=item['reason'])
        else:
            fields(item, 'room', 'id', 'generation', 'revision', 'pts', 'enabled')
            snapshot = audio_snapshot(item)
            if op == 'audio':
                require(epoch == self.generation)
                if snapshot['revision'] < self.mix['revision']:
                    return
            elif epoch == self.generation:
                return
            require(snapshot['revision'] >= self.mix['revision'] and
                    snapshot['pts'] >= self.mix['pts'])
            if snapshot['revision'] == self.mix['revision']:
                require(snapshot == self.mix)
                if op == 'audio':
                    return
            if getattr(self, 'video', None):
                self.preroll.clear()
                self.opus.clear()
            self.mix = snapshot
            if op == 'resumed':
                self.suspended = False
            self.pipe.emit(op, generation=epoch, **snapshot)
        if epoch > self.generation:
            self.generation = epoch
            self.start = None
            self.assembly.reset()
            self.playback.reset()
        self.transition.set()

    def acknowledge(self, lane, generation, count):
        self.received[lane] = number(self.received[lane] + count)
        self.receipts[lane] = generation
        if count >= PIECE or sum(self.received.values())-self.reported >= FLIGHT//2:
            self.flush()
        elif self.delayed is None:
            self.delayed = asyncio.get_running_loop().call_later(COALESCE, self.flush)

    def flush(self):
        if self.delayed:
            self.delayed.cancel()
            self.delayed = None
        if not self.receipts:
            return
        try:
            for lane, generation in self.receipts.items():
                self.post('ack', lane=lane, generation=generation, bytes=self.received[lane])
            self.receipts.clear()
            self.reported = sum(self.received.values())
        except Exception:
            self.seal()
            self.link.close()

    def media(self, data, stream):
        if self.closed:
            return
        kind, pts, generation, revision = atomic(data)
        if generation != self.generation or self.suspended:
            return
        first = False
        if kind == b'A':
            if (not self.mix['enabled'] or revision != self.mix['revision'] or
                    pts < self.mix['pts']):
                return
            if self.start is None:
                if self.preroll is not None and pts > self.last_audio:
                    self.preroll.put(data)
                return
            if pts < self.start:
                return
            require(pts > self.last_audio)
            self.last_audio = pts
        else:
            require(pts > self.last_video and (self.start is not None or kind == b'I'))
            first = self.start is None
            if first:
                self.start = pts
                self.transition.set()
            self.last_video = pts
        self.pipe.put(data)
        if first and self.preroll is not None:
            for audio in self.preroll.take():
                self.media(audio, AUDIO)

    async def accept_packet(self, data, stream):
        if self.closed:
            return
        require(self.approved and 0 < len(data) <= WIRE-4)
        if data[:1] == b'F':
            require(not self.video and len(data) > FRAGMENT.size)
            _, generation, _, _, _ = FRAGMENT.unpack_from(data)
            lane, revision = VIDEO, 0
        elif self.video:
            header = opus_header(data)
            pts, generation, revision = header[:3]
            lane = AUDIO
        else:
            require(data[:1] == b'A')
            _, _, generation, revision = atomic(data)
            lane = AUDIO
        require(self.link.kind == 'tcp' or stream == lane)
        # QUIC can deliver audio before its control record. Only its own
        # lane may wait for that record. The Sunshine IDR gate is separate:
        # current PCM is eligible for preroll without blocking either link.
        async with asyncio.timeout(MAX_AGE):
            while not self.closed and (generation > self.generation or generation == self.generation and
                    lane == AUDIO and (revision > self.mix['revision'] or
                    not self.video and revision == self.mix['revision'] and self.mix['enabled'] and
                    not self.suspended and self.start is None)):
                require(self.link.kind == 'quic')
                self.transition.clear()
                await self.transition.wait()
        if self.closed:
            return
        if lane == VIDEO:
            packet = self.assembly.append(data, self.generation)
            if packet:
                self.media(packet, stream)
        elif self.video:
            # A delayed reset packet before the actual first DU still seeds
            # the decoder. Only media() may discard PCM behind that IDR.
            if (generation == self.generation and not self.suspended and self.mix['enabled']
                    and revision == self.mix['revision'] and pts >= self.mix['pts']):
                self.media(self.opus.decode(data, header), stream)
        else:
            self.media(data, stream)
        # Release reliable flow control on receipt, even if playback is still
        # waiting for its first complete video or discarded stale PCM.
        if not self.closed:
            self.acknowledge(lane, generation, len(data)+4)

    async def lane(self, stream):
        reader = self.link.inputs[stream]
        item = unpack(await receive(reader))
        if self.closed:
            return
        self.activate(item, stream)
        async with asyncio.timeout(LIVENESS):
            await self.ready.wait()
        if self.closed:
            return
        if self.video and stream == VIDEO:
            # The QUIC video lane remains open as an approval barrier. Data
            # or EOF here is an error, never a successful end of watching.
            await receive(reader, WIRE-4)
            raise ValueError('unexpected reliable video')
        while not self.closed:
            await self.accept_packet(await receive(reader, WIRE-4), stream)

    def probe(self, item, size):
        fields(item, 'room', 'id', 'generation', 'seq', 'part', 'count', 'pad')
        epoch = number(item['generation'], 1)
        seq, count = number(item['seq'], 1), number(item['count'], 2, 7)
        part = number(item['part'], 0, count-1)
        require(size <= MAX_CONTROL and isinstance(item['pad'], str) and not item['pad'].strip('0'))
        if epoch < self.generation:
            return
        require(self.approved and self.suspended and epoch == self.generation)
        if part == 0:
            require(seq > self.probe_seq and size == MARK)
            self.probe_seq, self.probe_count, self.probe_part, self.probe_size = seq, count, 0, 0
        require(seq == self.probe_seq and count == self.probe_count and part == self.probe_part)
        self.probe_size += size
        self.probe_part += 1
        require(self.probe_size <= PROBE_TOTAL)
        if part in (0, count-1):
            self.post('probe_ack', generation=epoch, seq=seq, part=part, count=count)

    async def watch(self):
        reader = self.link.inputs[0]
        while not self.closed:
            data = await receive(reader, WIRE-4 if self.approved and
                                 self.link.kind == 'tcp' else MAX_CONTROL)
            if self.closed:
                return
            if not data.startswith(b'{'):
                require(self.link.kind == 'tcp')
                await self.accept_packet(data, 0)
                continue
            item = unpack(data)
            require(all(item[k] == v for k,v in self.binding.items()))
            op = item['op']
            if op == 'confirm':
                fields(item, 'room', 'id', 'nonce')
                require(not self.confirmed and not self.approved)
                self.confirmed = True
                self.post('confirmed', nonce=binding_id(item['nonce']))
            elif op in ('pending', 'deferred'):
                fields(item, 'room', 'id')
                require(not self.approved and self.decision is None)
                self.confirmed = False
                self.pipe.emit(op)
            elif op == 'approved':
                self.activate(item, 0)
                async with asyncio.timeout(LIVENESS):
                    await self.ready.wait()
            elif op in ('audio', 'paused', 'resumed'):
                self.state(item)
            elif op == 'video_path' and self.video:
                self.install_video(item)
            elif op == 'probe':
                self.probe(item, len(data)+4)
            elif op in ('alive', 'alive_ack'):
                fields(item, 'room', 'id', 'seq')
                seq = number(item['seq'], 1)
                if op == 'alive_ack':
                    self.pulse.accept(seq, NOW())
                elif seq > self.pulse.seen:
                    self.pulse.seen = seq
                    self.post('alive_ack', seq=seq)
            elif op == 'end':
                reason = item['reason']
                allowed = ('removed', 'timeout') if self.video else ('removed',)
                if not self.approved:
                    allowed = ('timeout', 'denied', 'mismatch')
                require(reason in ('stopped', 'unsupported', *allowed))
                return await self.peer_end(reason)
            else:
                raise ValueError('unexpected control')

    async def heartbeat(self):
        deadline = NOW()+APPROVAL+2
        while not self.closed:
            await asyncio.sleep(max(0., min(self.pulse.sent+HEARTBEAT, self.pulse.last+LIVENESS,
                                            deadline if not self.approved else float('inf'))-NOW()))
            if self.closed:
                return
            now = NOW()
            if not self.approved and now >= deadline:
                return 'timeout'
            seq = self.pulse.ping(now)
            if seq:
                self.post('alive', seq=seq)

    def progress(self, item):
        if not self.approved or not self.dynamic or item['session'] != self.session:
            return
        fields(item, 'session', *PLAYBACK_FIELDS)
        if self.playback.update(item, NOW(), self.generation, self.start, self.last_video):
            self.post('playback', **{k: item[k] for k in PLAYBACK_FIELDS})

    async def peer_end(self, reason):
        self.peer_ending = True
        self.seal(reason)
        with suppress(Exception):
            await self.link.send(control('bye'))
        return reason

    async def monitor(self, action, *args):
        reason = None
        try:
            reason = await action(*args)
            return reason
        finally:
            self.seal(reason)

    async def run(self):
        try:
            async with AsyncExitStack() as stack:
                self.link = await self.connect(stack)
                if self.closed:
                    return self.end_reason
                async with asyncio.timeout(3):
                    await self.apply()
                if self.closed:
                    return self.end_reason
                self.pulse = Pulse()
                watch = asyncio.create_task(self.monitor(self.watch if self.dynamic else self.legacy_watch))
                tasks = [watch, asyncio.create_task(self.monitor(self.heartbeat if self.dynamic
                                                                 else self.legacy_heartbeat))]
                if self.link.kind == 'quic':
                    lane = self.lane if self.dynamic else self.legacy_lane
                    tasks.extend(asyncio.create_task(self.monitor(lane, k)) for k in (VIDEO, AUDIO))
                try:
                    done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
                    if self.peer_ending:
                        return await watch
                    result = (watch if watch in done else next(iter(done))).result()
                    return result or ('lost' if self.approved else 'failed')
                finally:
                    self.seal()
                    if self.ending_video_task:
                        tasks.append(self.ending_video_task)
                    await cancel(*tasks)
        except UnsupportedVideo:
            return 'unsupported'
        except IdentityError:
            return 'identity'
        except Exception:
            return 'lost' if self.approved else 'failed'
        finally:
            self.seal()

    async def read_parent(self, inbox):
        while not self.closed:
            data = await inbox.get()
            if self.closed:
                return
            if not data:
                return 'lost'
            item = unpack(data)
            if item['op'] == 'stop':
                return 'stopped'
            if item['op'] == 'playback':
                self.progress(item)
                continue
            require(item['op'] == 'neighbor' and not self.neighbor.done())
            self.neighbor.set_result(item)

    async def listen(self, inbox):
        task = asyncio.create_task(self.run())
        parent = asyncio.create_task(self.monitor(self.read_parent, inbox))
        try:
            done, _ = await asyncio.wait((task, parent), return_when=asyncio.FIRST_COMPLETED)
            if task not in done:
                reason = parent.result()
                if reason is not None:
                    return reason
            # A late parent record can wake an already sealed read loop.
            # Let the worker settle the reason and complete the peer's bye.
            reason = await task
            return self.end_reason or reason or ('lost' if self.approved else 'failed')
        finally:
            self.seal()
            await cancel(task, parent)


def read_pipe(size):
    data = bytearray()
    while len(data) < size:
        part = os.read(0, min(size - len(data), 256 * 1024))
        if not part:
            raise EOFError()
        data.extend(part)
    return bytes(data)


def read_parent(loop, inbox):
    # One blocking reader works on Windows anonymous pipes and on macOS.
    # An exit can race with EOF or one last packet. Create coroutines only
    # inside the loop, so a callback discarded during teardown owns no coroutine.
    delivered = threading.Event()

    def enqueue(data):
        if not inbox.full():
            inbox.put_nowait(data)
            delivered.set()
        else:
            task = loop.create_task(inbox.put(data))
            task.add_done_callback(lambda _: delivered.set())

    try:
        while True:
            size, = LENGTH.unpack(read_pipe(4))
            require(0 < size <= MAX_PACKET)
            data = read_pipe(size)
            delivered.clear()
            loop.call_soon_threadsafe(enqueue, data)
            # Maintain back pressure without holding the event loop thread.
            while not delivered.wait(.25):
                if loop.is_closed():
                    return
    except Exception:
        with suppress(RuntimeError):
            loop.call_soon_threadsafe(enqueue, None)


async def main():
    if os.name == 'nt':
        import msvcrt
        for fd in (0, 1):
            msvcrt.setmode(fd, os.O_BINARY)
    logging.disable(logging.CRITICAL)
    loop = asyncio.get_running_loop()
    loop.set_exception_handler(lambda *_: None)  # no exception payloads in application logs
    inbox = asyncio.Queue(maxsize=2)
    threading.Thread(target=read_parent, args=(loop, inbox), daemon=True).start()
    reason = 'failed'
    viewer = None
    try:
        options = unpack(await inbox.get())
        # Local parent only. No sockets or invitation processing while loading.
        profile = ('video_profile',) if 'video_profile' in options else ()
        fields(options, 'version', *profile)
        require(options['op'] == 'prepare' and number(options['version']) == 2)
        video = None
        if profile:
            if options['video_profile'] != SUNSHINE:
                raise UnsupportedVideo()
            try:
                video = load_video()
            except (OSError, ValueError, AttributeError, ImportError):
                raise UnsupportedVideo() from None
        emit('initialized', version=2, **(dict(video_profile=SUNSHINE) if video else {}))
        options = unpack(await inbox.get())
        if options == {'op': 'stop'}:
            return emit('end', reason='stopped')
        if options['op'] == 'host':
            host = Host(options, video=video) if video else Host(options)
            reason = await host.run(inbox)
        elif options['op'] == 'join':
            viewer = Viewer(options, video=video)
            reason = await viewer.listen(inbox)
    except UnsupportedVideo:
        reason = 'unsupported'
    except Exception:
        pass
    if viewer:
        viewer.pipe.finish(reason)
    else:
        with suppress(OSError):
            emit('end', reason=reason)


if __name__ == '__main__':
    asyncio.run(main())
