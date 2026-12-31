"""Offline, non-interactive smoke test of a complete Windows cast preview.

No host/join requests, LAN listeners, capture, playback or application startup.
"""
import argparse
import asyncio
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def head_worker_sha256() -> str:
    # Hash the committed content, not a CRLF checkout, Git object ID or manifest.
    data = subprocess.check_output(
        ["git", "--no-lazy-fetch", "cat-file", "blob", "HEAD:./src/cast/worker.py"],
        cwd=Path(__file__).resolve().parents[1], timeout=10)
    return hashlib.sha256(data).hexdigest()


def check_worker(worker: Path, expected: str) -> None:
    data = worker.read_bytes()
    check(data and b"\r" not in data and b"\0" not in data, "expected a nonempty LF worker")
    actual = hashlib.sha256(data).hexdigest()
    check(actual == expected.lower(), "worker differs from expected Git blob")
    print(f"PASS: LF worker SHA-256 {actual}")


PREPARE = {"op": "prepare", "version": 2}
READY = {"op": "initialized", "version": 2}
STOP = {"op": "stop"}
STOPPED = {"op": "end", "reason": "stopped"}
FAILED = {"op": "end", "reason": "failed"}


def frame(command):
    data = json.dumps(command).encode()
    return struct.pack("!I", len(data)) + data


def check_event(data, expected):
    event = json.loads(data)
    check(event == expected and ("version" not in expected or type(event["version"]) is int),
          "bad startup event")


async def cancel_startup(exe, cwd, env):
    """Wait for the real readiness event *before* sending the cancel."""
    start = time.monotonic()
    child = await asyncio.create_subprocess_exec(
        exe, "--cast-worker", cwd=cwd, env=env, stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    async def exchange(command, expected):
        child.stdin.write(frame(command))
        await child.stdin.drain()
        size, = struct.unpack("!I", await child.stdout.readexactly(4))
        check(0 < size <= 4096, "invalid control length")
        check_event(await child.stdout.readexactly(size), expected)

    try:
        async with asyncio.timeout(30):
            await exchange(PREPARE, READY)
        initialized = time.monotonic()
        async with asyncio.timeout(5):
            await exchange(STOP, STOPPED)
            extra, errors = await child.communicate()
            check(not extra and not errors and child.returncode == 0, "unclean cancellation")
        print(f"PASS: initialized in {(initialized - start)*1000:.1f} ms, "
              f"stopped in {(time.monotonic() - initialized)*1000:.1f} ms")
    finally:
        if child.returncode is None:
            child.kill()
            await child.communicate()


def check_offline(exe, cwd, env):
    # Also cancel before receiving readiness. No host or join is ever sent.
    for commands, expected in (
        ([PREPARE, STOP], [READY, STOPPED]),
        ([{"op": "prepare"}], [FAILED]),
        ([{"op": "prepare", "version": 1}], [FAILED]),
        ([{"op": "offline"}], [FAILED]),
    ):
        child = subprocess.run([exe, "--cast-worker"], cwd=cwd, env=env, timeout=12,
                               input=b"".join(map(frame, commands)), capture_output=True)
        check(child.returncode == 0 and not child.stderr, f"worker exit {child.returncode}, "
              f"diagnostic bytes={len(child.stderr)}")
        data = child.stdout
        for event in expected:
            check(len(data) >= 4, "missing control event")
            size, = struct.unpack("!I", data[:4])
            check(0 < size <= 4096 and len(data) >= 4 + size, "invalid control length")
            check_event(data[4:4+size], event)
            data = data[4+size:]
        check(not data, "unexpected trailing event")


def verify(package: Path, worker_sha256: str) -> None:
    exe = package / "SeriousShot.exe"
    runtime = package / "cast"
    check(not any(package.rglob("python*.exe")), "unexpected Python launcher in preview")
    check(not any(runtime.rglob("*.exe")), "cast directory contains an executable")
    check_worker(runtime / "worker.py", worker_sha256)
    expected = ["SeriousShot.exe", "SeriousShotUpdater.exe", "cast/worker.py", "cast/python312.dll"]
    hashes = (package / "SHA256.txt").read_text(encoding="ascii").splitlines()
    check(len(hashes) == len(expected), "unexpected preview manifest")
    for line, name in zip(hashes, expected):
        with (package / name).open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest().upper()
        check(line == f"{digest}  {name}", f"preview hash mismatch: {name}")
    # PE subsystem at offset 68 of both the PE32 and PE32+ optional headers.
    image = exe.read_bytes()
    pe, = struct.unpack_from("<I", image, 0x3C)
    check(image[pe:pe+4] == b"PE\0\0" and struct.unpack_from("<H", image, pe+24+68) == (2,),
          "expected a Windows GUI binary")
    check((runtime / "python312._pth").read_text().splitlines() == ["python312.zip", "DLLs", "packages"],
          "unexpected module search paths")
    with tempfile.TemporaryDirectory() as tmp:
        # A stray current-directory worker and environment must have no effect.
        (Path(tmp) / "worker.py").write_text("raise SystemExit(43)\n", encoding="ascii")
        (Path(tmp) / "sitecustomize.py").write_text("raise SystemExit(44)\n", encoding="ascii")
        env = {k: os.environ[k] for k in ("SystemRoot", "TEMP", "TMP")}
        for cwd in (runtime, Path(tmp)):
            if cwd != runtime:
                env.update(PYTHONHOME=tmp, PYTHONPATH=tmp)
            asyncio.run(cancel_startup(exe, cwd, env))
            check_offline(exe, cwd, env)
    check(not any(runtime.rglob("__pycache__")), "interpreter wrote a bytecode cache")
    print("PASS: GUI --cast-worker, isolated imports, binary IPC, offline rejection, clean exit")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("--worker-sha256", default=None,
                        help="Expected SHA-256 of raw LF worker bytes (default: Git HEAD blob)")
    args = parser.parse_args()
    verify(args.package.resolve(strict=True),
           head_worker_sha256() if args.worker_sha256 is None else args.worker_sha256)
