"""HEVC and reliable Opus transport for approved SSC2 media."""

import asyncio
import ctypes
import errno
from pathlib import Path
import secrets
import struct
import sys
import weakref

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

SHARD = 1008
MAX_SHARDS = 1020
MAX_AU = 827640
UDP_BYTES = SHARD + 32
PROBE_INTERVAL = .250
PROBE_TIMEOUT = 3.
NONCE = struct.Struct('<Q3xB')
FRAME = struct.Struct('<I')
FEC = struct.Struct('<I')
FEC_OFFSET = 28
SEQ = struct.Struct('!H')
KEY_BYTES = TOKEN_BYTES = 16
MAX_FRAME = 2**32 - 1
WINDOW = 4096
WINDOW_MASK = (1 << WINDOW) - 1
BATCH = 8
PCM_BYTES = 1920
OPUS_BYTES = 120
OPUS_DELAY = 120


class Native:
    """Bounded buffers for the packaged packetizer and process-local receiver."""

    def __init__(self, path=None):
        if path is None:
            root = Path(__file__).resolve().parent
            if sys.platform == 'darwin':
                path = root.parent.parent / 'Frameworks' / 'libhdrshot_cast_moon.dylib'
            elif sys.platform == 'win32':
                path = root / 'hdrshot_cast_moon.dll'
            else:
                raise OSError('unsupported media platform')
        library = ctypes.CDLL(str(path))
        u32, u64, buffer = ctypes.c_uint32, ctypes.c_uint64, ctypes.c_void_p
        library.ssm_version.restype = u32
        library.ssm_version.argtypes = ()
        if library.ssm_version() != 2:
            raise ValueError('incompatible media library')
        handle = ctypes.POINTER(buffer)
        audio = (buffer, ctypes.c_char_p, u32, buffer, u32)
        signatures = (
            ('ssm_opus_open', ctypes.c_int32, (u32, handle, ctypes.POINTER(u32))),
            ('ssm_opus_encode', ctypes.c_int32, audio),
            ('ssm_opus_decode', ctypes.c_int32, audio),
            ('ssm_opus_close', None, (handle,)),
            ('ssm_packetize', ctypes.c_int32, (buffer, u32, u32, u64, u32, u32, buffer, u32, buffer)),
            ('ssm_rx_open', ctypes.c_int32, (u32,)),
            ('ssm_rx_feed', ctypes.c_int32, (buffer, u32)),
            ('ssm_rx_poll', ctypes.c_int32, (buffer, u32, buffer, buffer, buffer, buffer)),
            ('ssm_rx_take_idr_request', ctypes.c_int32, ()),
            ('ssm_rx_close', ctypes.c_int32, ()),
        )
        for name, result, arguments in signatures:
            function = getattr(library, name)
            function.restype = result
            function.argtypes = arguments
        self.library = library
        # Fail prepare before any network activity if the pinned codec,
        # encoder settings or decoder are unavailable.
        Encoder(self).close()
        Decoder(self).close()

    def packetize(self, out, packet, offset, key, pts, frame, sequence):
        size = len(packet) - offset
        if not 0 < size <= MAX_AU:
            raise ValueError('HEVC media size')
        # The source bytes outlive the synchronous call. Only each recipient's
        # packetizer output is copied and mutated.
        start = ctypes.cast(ctypes.c_char_p(packet), ctypes.c_void_p).value + offset
        count = ctypes.c_uint32()
        result = self.library.ssm_packetize(start, size, int(key), pts, frame,
                                            sequence & 0xffffff, out, len(out), ctypes.byref(count))
        if result != 0 or not 1 <= count.value <= MAX_SHARDS:
            raise ValueError('HEVC packetizer rejected access unit')
        return count.value


class _Opus:
    """A single worker event loop owns and serializes each codec instance."""

    def __init__(self, native, role):
        self._library = native.library
        self._handle = ctypes.c_void_p()
        self._release = weakref.finalize(self, self._library.ssm_opus_close,
                                         ctypes.byref(self._handle))
        delay = ctypes.c_uint32()
        if (self._library.ssm_opus_open(role, ctypes.byref(self._handle), ctypes.byref(delay))
                or not self._handle or delay.value != OPUS_DELAY):
            self.close()
            raise ValueError('incompatible Opus configuration')
        self.delay = delay.value

    def close(self):
        self._release()

    def _convert(self, function, data, input_bytes, output_bytes):
        if not self._handle or type(data) is not bytes or len(data) != input_bytes:
            raise ValueError('invalid Opus input or closed codec')
        out = ctypes.create_string_buffer(output_bytes)
        if function(self._handle, data, input_bytes, out, output_bytes):
            raise ValueError('invalid Opus frame')
        return out.raw


class Encoder(_Opus):
    def __init__(self, native):
        super().__init__(native, 1)

    def encode(self, pcm):
        return self._convert(self._library.ssm_opus_encode, pcm, PCM_BYTES, OPUS_BYTES)


class Decoder(_Opus):
    def __init__(self, native):
        super().__init__(native, 2)

    def decode(self, packet):
        return self._convert(self._library.ssm_opus_decode, packet, OPUS_BYTES, PCM_BYTES)


class Reassembly:
    def __init__(self, native, depth):
        self.library = native.library
        self.au = ctypes.create_string_buffer(MAX_AU)
        if self.library.ssm_rx_open(depth) != 0:
            raise ValueError('HEVC reassembly unavailable')

    def feed(self, shard):
        result = self.library.ssm_rx_feed(shard, SHARD)
        if result == -2:
            return  # A rejected shard never participates in a decode unit.
        if result not in (0, 1):
            raise ValueError('HEVC reassembly failed')
        length, key, frame, pts = (ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint32(),
                                   ctypes.c_uint64())
        while True:
            result = self.library.ssm_rx_poll(self.au, len(self.au), ctypes.byref(length),
                                              ctypes.byref(key), ctypes.byref(frame), ctypes.byref(pts))
            if result == 0:
                break
            if result == -2:
                # The native receiver discarded a bad unit and its chain.
                continue
            if result != 1 or not (0 < length.value <= MAX_AU and key.value in (0, 1) and frame.value):
                raise ValueError('invalid HEVC decode unit')
            yield self.au[:length.value], bool(key.value), frame.value, pts.value
        # The library discards damage to this receiver's reference chain.
        # Recovery uses the next natural IDR, without a shared source request.
        if self.library.ssm_rx_take_idr_request() < 0:
            raise ValueError('HEVC reassembly state')

    def close(self):
        if self.library is not None:
            self.library.ssm_rx_close()
            self.library = None


class VideoCipher:
    def __init__(self, key):
        self.aes = AESGCM(key)
        self.highest = -1
        self.seen = 0

    def seal(self, shard, serial, frame):
        nonce = NONCE.pack(serial, ord('V'))
        encrypted = self.aes.encrypt(nonce, shard, None)
        return nonce + FRAME.pack(frame) + encrypted[-16:] + encrypted[:-16]

    def open(self, data):
        if len(data) != UDP_BYTES or data[8:12] != b'\0\0\0V':
            return None
        nonce = data[:12]
        serial, _ = NONCE.unpack(nonce)
        try:
            plain = self.aes.decrypt(nonce, data[32:] + data[16:32], None)
        except InvalidTag:
            return None
        frame = FRAME.unpack_from(data, 12)[0]
        if (not frame or frame != FRAME.unpack_from(plain, 20)[0] or
                SEQ.unpack_from(plain, 2)[0] != serial & 0xffff):
            return None
        delta = self.highest - serial
        if delta >= WINDOW or (delta >= 0 and self.seen & (1 << delta)):
            return None
        if delta < 0:
            self.seen = (self.seen << -delta) & WINDOW_MASK if -delta < WINDOW else 0
            self.highest = serial
            delta = 0
        self.seen |= 1 << delta
        return plain


def datagram(sock, packet, endpoint):
    try:
        if sock.sendto(packet, endpoint) != len(packet):
            raise OSError('partial UDP handoff')
    except OSError as exc:
        if isinstance(exc, BlockingIOError) or exc.errno in (
                errno.EAGAIN, errno.EWOULDBLOCK, errno.ENOBUFS, getattr(errno, 'WSAENOBUFS', 10055)):
            return False
        raise
    return True


def probe_route(route, endpoint):
    try:
        route(*endpoint)
    except (OSError, ValueError):
        return False
    return True


def probe_datagram(sock, packet, endpoint, deadline):
    try:
        return asyncio.get_running_loop().time() < deadline and datagram(sock, packet, endpoint)
    except OSError:
        return False


class SendPath:
    """Independent endpoint, key, packetization cursor and shard sequence."""

    def __init__(self, native, sock, peer_ip, now):
        self.native, self.socket, self.peer_ip = native, sock, peer_ip
        self.deadline = now + PROBE_TIMEOUT
        self.token = secrets.token_bytes(TOKEN_BYTES)
        self.challenge = secrets.token_bytes(TOKEN_BYTES)
        key = secrets.token_bytes(KEY_BYTES)
        self.cipher = VideoCipher(key)
        self.setup = dict(port=sock.getsockname()[1], key=key.hex(), token=self.token.hex())
        self.candidate = self.endpoint = None
        self.route_valid, self.recheck, self.retry_at = False, None, None
        self.probe_sent = -float('inf')
        self.serial = 0
        self.shards = self.pending = None
        self.next_shard = self.count = self.ack_after = 0

    async def probes(self, current, route):
        loop = asyncio.get_running_loop()
        try:
            async with asyncio.timeout_at(self.deadline):
                while self.socket and not self.endpoint:
                    packet, addr = await loop.sock_recvfrom(self.socket, TOKEN_BYTES + 2)
                    now = loop.time()
                    if now >= self.deadline or self.retry_at is not None:
                        return
                    if (not current() or addr[0] != self.peer_ip or not 1 <= addr[1] <= 65535 or
                            packet != b'P' + self.token or
                            self.candidate not in (None, addr) or now < self.probe_sent + PROBE_INTERVAL):
                        # Bound the work on a readable or flooded socket.
                        await asyncio.sleep(0)
                        continue
                    self.probe_sent = now
                    if not probe_route(route, addr):
                        # Keep the port locked if a previous challenge is in flight.
                        if self.route_valid:
                            self.route_valid, self.recheck = False, (current, route)
                        continue
                    if probe_datagram(self.socket, b'C' + self.challenge, addr, self.deadline):
                        self.candidate = addr
                        self.route_valid, self.recheck = True, None
        except (TimeoutError, OSError, ValueError):
            # The connection watchdog closes an unverified path at its deadline.
            return

    def confirm(self, value, now):
        if self.endpoint is not None:
            return True
        if (self.candidate is None or now >= self.deadline or
                not secrets.compare_digest(value, self.challenge)):
            return False
        if not self.route_valid:
            # A viewer stops probing after its one valid control reply. Keep
            # that proof on this port and share the original probe cadence.
            if self.recheck is None:
                return False
            if self.retry_at is None:
                self.retry_at = self.probe_sent + PROBE_INTERVAL
            return self.retry_confirmation(now)
        return self._activate()

    def retry_confirmation(self, now):
        if self.retry_at is None or not self.retry_at <= now < self.deadline:
            return False
        current, route = self.recheck
        loop = asyncio.get_running_loop()
        if not current():
            return False
        checked_at = max(now, loop.time())
        if checked_at >= self.deadline:
            return False
        self.retry_at = checked_at + PROBE_INTERVAL
        if (not probe_route(route, self.candidate) or not current()
                or loop.time() >= self.deadline):
            return False
        return self._activate()

    def _activate(self):
        self.route_valid, self.recheck, self.retry_at = True, None, None
        self.endpoint, self.candidate = self.candidate, None
        self.challenge = self.token = None
        return True

    def stage(self, packet, offset, key, pts, frame):
        if self.shards is None:
            self.shards = ctypes.create_string_buffer(MAX_SHARDS * SHARD)
        self.next_shard = 0
        self.count = self.native.packetize(self.shards, packet, offset, key, pts, frame, self.serial)
        # All blocks before the last have been sent when the last block's
        # data shards are out. Its remaining parity cannot hold back a DU.
        fec, = FEC.unpack_from(self.shards, (self.count - 1) * SHARD + FEC_OFFSET)
        data_count, last_index = fec >> 22, (fec >> 12) & 1023
        if not 0 < data_count <= last_index + 1 <= self.count:
            raise ValueError('invalid final FEC block')
        self.ack_after = self.count - (last_index + 1 - data_count)

    def can_ack(self):
        return 0 < self.ack_after <= self.next_shard

    def send_one(self, frame, current):
        if self.pending is None:
            start = self.next_shard * SHARD
            shard = self.shards[start:start + SHARD]
            self.pending = self.cipher.seal(shard, self.serial, frame)
        # Check the final gate after encryption and immediately before handoff.
        if not current() or not datagram(self.socket, self.pending, self.endpoint):
            return False
        self.serial += 1
        self.next_shard += 1
        self.pending = None
        return True

    def close(self):
        self.cipher = self.setup = self.token = self.challenge = self.pending = self.shards = None
        self.endpoint = self.candidate = self.recheck = self.retry_at = None
        self.route_valid = False
        self.ack_after = 0
        if self.socket:
            self.socket.close()
            self.socket = None


class ReceivePath:
    """Probe only the authenticated peer, then forward only authenticated shards."""

    def __init__(self, native, sock, endpoint, key, token, depth, route):
        self.socket, self.endpoint, self.token = sock, endpoint, token
        self.route = route
        self.cipher = VideoCipher(key)
        try:
            self.rx = Reassembly(native, depth)
        except BaseException:
            sock.close()
            raise

    async def run(self, confirm, submit):
        loop = asyncio.get_running_loop()
        deadline = loop.time() + PROBE_TIMEOUT
        next_probe = 0.
        sent = confirmed = False
        count = 0
        while self.socket:
            if not confirmed:
                now = loop.time()
                if now >= deadline:
                    raise TimeoutError()
                if now >= next_probe:
                    sent = probe_route(self.route, self.endpoint) and probe_datagram(
                        self.socket, b'P' + self.token, self.endpoint, deadline)
                    next_probe = now + PROBE_INTERVAL
                try:
                    async with asyncio.timeout_at(min(deadline, next_probe)):
                        packet, addr = await loop.sock_recvfrom(self.socket, UDP_BYTES + 1)
                except TimeoutError:
                    continue
                if (sent and addr == self.endpoint and len(packet) == TOKEN_BYTES + 1
                        and packet[:1] == b'C' and loop.time() < deadline):
                    confirm(packet[1:])
                    confirmed = True
                    self.token = self.route = None
            else:
                packet, addr = await loop.sock_recvfrom(self.socket, UDP_BYTES + 1)
                if addr == self.endpoint:
                    shard = self.cipher.open(packet)
                    if shard is not None:
                        for du in self.rx.feed(shard):
                            submit(*du)
            count += 1
            if count == BATCH:
                count = 0
                await asyncio.sleep(0)

    def close(self):
        self.cipher = self.token = self.route = None
        if self.socket:
            self.socket.close()
            self.socket = None
            self.rx.close()


def decode_hex(value, size):
    if type(value) is not str or len(value) != size * 2 or any(c not in '0123456789abcdef' for c in value):
        raise ValueError('invalid media handshake field')
    return bytes.fromhex(value)
