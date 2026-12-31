"""Relay a one-use test invitation between two independently started native tests.

python -B seal.py join -- /path/to/test join HOST_IP
python -B seal.py host --public PUBLIC -- /path/to/test host VIEWER_IP pq 8

Exchange PUBLIC and SEALED via the trusted operator channel. Child stdout after
the invitation must contain only a JSON receipt. No test credentials in argv.
"""
import argparse
import base64
import json
import math
import os
import queue
import re
import subprocess
import sys
import threading

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa

OAEP = padding.OAEP(mgf=padding.MGF1(algorithm=hashes.SHA256()),
                    algorithm=hashes.SHA256(), label=b'SeriousShot synthetic fixture')


# Keep the operator channel restricted to measurements. In particular neither
# an escaped invitation nor a nested room, IP, session, name or secret is a receipt.
KEYS = set("""
role protocol protocols error reason stage seconds fps preference color width height chroma bits
video audio decoded selected keys bytes frames size media decoder encoder hevc_bytes span_ms
generate_ms encode_ms decode_check_ms max_interval_ms video_sha256 audio_sha256 setup_ms
first_idr_ms p95_ms capture_worker source_inputs startup_encode_ms startup_generate_ms
removed continued blocks max_video_batch expected_pipe_bytes written_pipe_bytes queued_video
queued_audio stalled step first second opened rejoin_clicks test_pastes idle closed elapsed_ms
pq decoded_ms occluded visible edr_requested headroom device_pixel_ratio actual_width_px
actual_height_px one_to_one fit thumbnail expanded mapping_matches hidden_mute worker_ms
write_ms reply_ms ipc_out_bytes started_ms listener feedback ssc2 native initialized_ms dial_ms
worker_exit A B audio_frames audio_spans generation revision first_frame end_frame last_video_us
last_audio_us states per_second_video_count_bytes_audio_count_bytes first_pts last_pts
first_pts_us last_pts_us first_video_us first_audio_us mute_at unmute_at muted_input muted_copies
input played reference_bps floor_bps applied source_skipped gate_closed plans audience
source_generation target_bps peak_bps ceiling_fps suspended request_idr rebuild probe status
enabled through pts op seq pending resyncs selected_pts_us decoded_pts_us received_pts_us
first_selected_pts_us last_selected_pts_us first_decoded_pts_us last_decoded_pts_us
audio_count video_count audio_bytes video_bytes start_us end_us mask start end samples
media_span_ms max_lag_ms queued_peak finish_after_input_ms viewer audio_revision
join_ms first_frame_ms interval_ms gop p95_gap_ms valid count active dynamic muted
video_frames audio_samples actual_fps elapsed_us first_us last_us per_second
drained stale_outputs audio_pts_us peak_pending late mix_events pauses resumes copied starts
unequal_input unequal_output s peak quiet quiet_peak windows hz440 hz880
native_decoded windows_mft pixels_sha256 p010_sha256 sender
""".split())


def checked_invite(invite):
    # 3072-bit RSA OAEP SHA-256 can carry at most 318 bytes. The canonical
    # application invitation is shorter. The transport performs route checks.
    if (len(invite.encode('ascii')) > 318 or not re.fullmatch(
            r'SeriousShot  ([0-9.]{7,15})  SSC[12]-\1-[0-9]{1,5}-[0-9]{1,5}-'
            r'[0-9]{1,5}x[0-9]{1,5}-(?:8|10)-(?:420|444)-(?:pq|709|p3)-[01]-'
            r'[0-9a-f]{32}-[0-9a-f]{64}-[0-9a-f]{64}', invite)):
        raise ValueError('unexpected test invitation')
    return invite


DIGESTS = {'video_sha256', 'audio_sha256', 'pixels_sha256', 'p010_sha256'}
SECONDS = {'video_seconds_sha256', 'audio_seconds_sha256'}
KEYS.update(SECONDS)
FEEDBACK = 'feedback_ms_generation_rx_dec_sel_pending_resyncs_late'
KEYS.add(FEEDBACK)
WINDOWS_TIMING = set('''
last_late_ms max_gap_ms slow_frames slow_idr_us slow_next_us slow_selected_us
slow_zero_ms stale_group stall_at_us stall_idr_us stall_ms stall_next_us
stall_selected_us stall_zero_ms
'''.split())
KEYS.update(WINDOWS_TIMING)
MILLISECONDS = {'elapsed_ms', 'last_output_ms', 'last_output_lag_ms', 'delayed_ready_ms'}
KEYS.update(MILLISECONDS)
MEMORY_LIMITS = {'late_observation_frames': 180 * 48000, 'max_observation_lag_us': 8000}
KEYS.update(MEMORY_LIMITS)
REPORTS = {'sender', 'A', 'B', 'ssc2', 'native', 'media', 'windows_mft'}
TEXT = {'role', 'protocol', 'protocols', 'listener', 'status', 'op', 'color', 'preference',
        'encoder', 'decoder', 'error', 'reason', 'stage', 'step', 'states', 'audience'}
MAX_NUMBER = 2**53-1
SECOND = re.compile(r'(?:0|[1-9][0-9]{0,3})')
SHA256 = re.compile('[0-9a-f]{64}')


def finite(value):
    return type(value) in (int, float) and abs(value) <= MAX_NUMBER and math.isfinite(value)


def feedback_row(row):
    if not isinstance(row, list) or len(row) != 8 or not all(map(finite, row)):
        return False
    ms, generation, received, decoded, selected, pending, resyncs, late = row
    return (all(type(n) is int for n in row[1:]) and ms >= 0 and generation > 0 and
            received >= decoded >= selected >= -1 and 0 <= pending <= 4096 and
            0 <= resyncs < 2**31 and late in (0, 1))


def checked_receipt(value, key=None, depth=0):
    if depth > 10 or key is None and not isinstance(value, dict):
        raise ValueError('unexpected test receipt')
    if key in REPORTS and not isinstance(value, dict):
        raise ValueError('expected a chart report')
    if key in MEMORY_LIMITS:
        if type(value) is not int or not 0 <= value <= MEMORY_LIMITS[key]:
            raise ValueError('invalid scheduled playback measurement')
    elif key in MILLISECONDS:
        if not finite(value) or key != 'last_output_lag_ms' and value < 0:
            raise ValueError('invalid timing measurement')
    elif key in WINDOWS_TIMING:
        if type(value) is not int or not -1 <= value <= MAX_NUMBER:
            raise ValueError('invalid decoder measurement')
    elif key == FEEDBACK:
        if not isinstance(value, list) or not all(map(feedback_row, value)):
            raise ValueError('invalid playback measurements')
    elif key == 'per_second_video_count_bytes_audio_count_bytes':
        if not isinstance(value, dict):
            raise ValueError('expected per-second counters')
        for second, row in value.items():
            if (not isinstance(second, str) or not SECOND.fullmatch(second) or
                    not isinstance(row, list) or len(row) != 4 or
                    any(type(n) is not int or not 0 <= n <= MAX_NUMBER for n in row)):
                raise ValueError('invalid per-second counters')
    elif key in SECONDS:
        if not isinstance(value, dict):
            raise ValueError('expected per-second measurements')
        for second, digest in value.items():
            if (not isinstance(second, str) or not SECOND.fullmatch(second) or
                    not isinstance(digest, str) or not SHA256.fullmatch(digest)):
                raise ValueError('invalid per-second measurement')
    elif key in DIGESTS:
        if not isinstance(value, str) or not SHA256.fullmatch(value):
            raise ValueError('invalid measurement')
    elif isinstance(value, dict):
        for field, child in value.items():
            if not isinstance(field, str) or field not in KEYS and not SECOND.fullmatch(field):
                raise ValueError('unknown test field')
            checked_receipt(child, field, depth+1)
    elif isinstance(value, list):
        for child in value:
            checked_receipt(child, key, depth+1)
    elif isinstance(value, str):
        if (key not in TEXT or not re.fullmatch('[A-Za-z0-9_-]{0,48}', value) or
                re.search('SSC[0-9]-|[A-Fa-f0-9]{24,}', value)):
            raise ValueError('unexpected test text')
    elif value is not None and type(value) is not bool and not finite(value):
        raise ValueError('unexpected test measurement')
    return value


def receipt_line(output, invite):
    # Even an allowed digest field must never echo a component of the invite.
    def unique(pairs):
        item = dict(pairs)
        if len(item) != len(pairs):
            raise ValueError('duplicate test field')
        return item

    result = json.dumps(checked_receipt(json.loads(output, object_pairs_hook=unique)))
    if any(token in result for token in checked_invite(invite).rsplit('-', 3)[-3:]):
        raise ValueError('unsafe test receipt')
    return result


def line(stream, seconds=180):
    result = queue.Queue()

    def read():
        raw = bytearray()
        while len(raw) < 1024:
            char = os.read(stream.fileno(), 1)
            if not char or char == b'\n':
                break
            raw.extend(char)
        result.put(bytes(raw))

    threading.Thread(target=read, daemon=True).start()
    return result.get(timeout=seconds).decode('ascii').strip()


def receive():
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    pub = key.public_key().public_bytes(serialization.Encoding.DER,
                                        serialization.PublicFormat.SubjectPublicKeyInfo)
    print('PUBLIC', base64.b64encode(pub).decode(), flush=True)
    sealed = line(sys.stdin.buffer).removeprefix('SEALED ')
    invite = key.decrypt(base64.b64decode(sealed, validate=True), OAEP).decode('ascii')
    return checked_invite(invite)


def sender(encoded):
    public = serialization.load_der_public_key(base64.b64decode(encoded, validate=True))
    if not isinstance(public, rsa.RSAPublicKey) or public.key_size != 3072:
        raise ValueError('invalid test key')

    def deliver(invite):
        encrypted = public.encrypt(checked_invite(invite).encode('ascii'), OAEP)
        print('SEALED', base64.b64encode(encrypted).decode(), flush=True)

    return deliver


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('role', choices=['host', 'join'])
    parser.add_argument('--public')
    if '--' not in sys.argv or sys.argv[-1] == '--':
        parser.error('expected -- then a native test command')
    sep = sys.argv.index('--')
    args = parser.parse_args(sys.argv[1:sep])
    if args.role == 'host':
        deliver = sender(args.public)
        payload = None
    else:
        invite = receive()
        payload = (invite + '\n').encode('ascii')
    with subprocess.Popen(sys.argv[sep+1:], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, bufsize=0) as child:
        try:
            if args.role == 'host':
                invite = line(child.stdout, 30)
                deliver(invite)
            output, errors = child.communicate(input=payload, timeout=360)
            if errors:
                print(f"Native test stderr bytes={len(errors)}", file=sys.stderr)
            if len(output) > 256*1024:
                raise ValueError('unsafe test receipt')
            if output.strip():
                print(receipt_line(output, invite), flush=True)
            return child.returncode
        finally:
            if child.poll() is None:
                child.kill()


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as exc:
        sys.exit('Test handoff failed (' + type(exc).__name__ + ')')
