#!/usr/bin/env python3
"""Build the Windows x64 cast worker offline, into a new directory only.

Inputs are CPython's Windows 3.12.10 tools directory, an installed site-packages
directory and the shared worker.py. The GUI executable embeds python312.dll
in its dedicated cast process. No interpreter executable is shipped.
"""
import argparse
import base64
import csv
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile


# Wheel name/version -> permitted top-level import paths, including native modules.
WHEELS = {
    "aioquic-1.10.0": ("aioquic",),
    "attrs-26.1.0": ("attr", "attrs"),
    "certifi-2026.11.20": ("certifi",),
    "cffi-2.1.1": ("cffi", "_cffi_backend.cp312-win_amd64.pyd"),
    "cryptography-51.0.1": ("cryptography",),
    "pycparser-3.12": ("pycparser",),
    "pylsqpack-1.2.1": ("pylsqpack",),
    "pyopenssl-26.5.1": ("OpenSSL",),
    "service_identity-26.1.0": ("service_identity",),
    "typing_extensions-4.16.0": ("typing_extensions.py",),
}


def copy_worker(source: Path, target: Path) -> None:
    # Only the project's script may differ from its Git blob due to checkout
    # line endings. Never run RECORD-verified dependencies through this step.
    data = source.read_bytes().replace(b"\r\n", b"\n")
    if not data or b"\r" in data or b"\0" in data:
        raise ValueError("Invalid cast worker input")
    with target.open("xb") as copied:
        copied.write(data)
    if target.read_bytes() != data:
        raise ValueError("Staged cast worker differs from LF source")


def copy_wheels(packages: Path, target: Path) -> None:
    # Do not walk site-packages. Other tools (including media libraries) may
    # share this environment. Only use wheel-owned files with a recorded hash.
    for wheel, modules in WHEELS.items():
        info = wheel + ".dist-info"
        with (packages / info / "RECORD").open(encoding="utf-8", newline="") as record:
            for name, digest, size in csv.reader(record):
                rel = Path(name)
                if rel.anchor or ".." in rel.parts or "__pycache__" in rel.parts:
                    continue  # includes the external cffi build helper in Scripts
                if rel.parts[0] == info:
                    if rel.parts[1] not in ("licenses", "sboms", "METADATA", "WHEEL"):
                        continue
                elif rel.parts[0] not in modules or (
                    rel.suffix not in (".py", ".pyd") and name not in ("certifi/cacert.pem", "pycparser/_c_ast.cfg")
                ):
                    continue
                source = (packages / rel).resolve(strict=True)
                if not source.is_relative_to(packages):
                    raise ValueError(f"Dependency outside site-packages: {name}")
                data = source.read_bytes()
                actual = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).decode().rstrip("=")
                if digest != "sha256=" + actual or len(data) != int(size):
                    raise ValueError(f"Wheel RECORD mismatch: {name}")
                out = target / rel
                out.parent.mkdir(parents=True, exist_ok=True)
                with out.open("xb") as copied:
                    copied.write(data)
        if not (target / info / "licenses" / "LICENSE").is_file():
            raise ValueError(f"Missing license for {wheel}")


def copy_python(root: Path, target: Path) -> None:
    target.mkdir()
    for name in ("LICENSE.txt", "python3.dll", "python312.dll",
                 "vcruntime140.dll", "vcruntime140_1.dll"):
        shutil.copyfile(root / name, target / name)
    dlls = target / "DLLs"
    dlls.mkdir()
    for name in ("libcrypto-3.dll", "libssl-3.dll", "libffi-8.dll"):
        shutil.copyfile(root / "DLLs" / name, dlls / name)
    for module in ("_asyncio", "_bz2", "_ctypes", "_decimal", "_hashlib", "_lzma",
                   "_multiprocessing", "_overlapped", "_queue", "_socket", "_ssl",
                   "_uuid", "_wmi", "_zoneinfo", "pyexpat", "select", "unicodedata"):
        shutil.copyfile(root / "DLLs" / (module + ".pyd"), dlls / (module + ".pyd"))
    lib = root / "Lib"
    with zipfile.ZipFile(target / "python312.zip", "x", zipfile.ZIP_DEFLATED) as archive:
        for folder, dirs, files in os.walk(lib):
            dirs[:] = sorted(set(dirs) - {"__pycache__", "ensurepip", "site-packages", "venv"})
            for name in sorted(files):
                if name.endswith(".py"):
                    path = Path(folder) / name
                    archive.write(path, path.relative_to(lib))
    # No import site, CWD, registry entries, PYTHONPATH, user site or .pth hooks.
    (target / "python312._pth").write_text("python312.zip\nDLLs\npackages\n", encoding="ascii")


def verify(root: Path) -> None:
    # Exercise _pth without relying on the launcher's -I flag. Check the native
    # wheels and the worker's TLS/QUIC constructors without contacting any peer.
    check = """
import importlib.util, pathlib, runpy, sys
import _cffi_backend, aioquic, attrs, certifi, cffi, cryptography, OpenSSL
import pycparser, pylsqpack, service_identity, typing_extensions
assert sys.version_info[:3] == (3, 12, 10) and sys.maxsize > 2**32
assert sys.flags.isolated and sys.flags.no_site and sys.flags.ignore_environment
home = pathlib.Path(sys.executable).parent
assert [pathlib.Path(p) for p in sys.path] == [home / n for n in ('python312.zip', 'DLLs', 'packages')]
assert all(importlib.util.find_spec(n) is None for n in ('pip', 'av', 'numpy', 'sounddevice'))
assert pathlib.Path(certifi.where()).is_file()
worker = runpy.run_path(sys.argv[1])
for server in (False, True):
    worker['tls_context'](server)
    worker['quic_config'](server)
"""
    subprocess.run([root / "python.exe", "-B", "-c", check, root / "worker.py"],
                   cwd=root.parent, timeout=30, check=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--python-root", type=Path, required=True)
    parser.add_argument("--packages", type=Path, required=True)
    parser.add_argument("--worker", type=Path, required=True)
    parser.add_argument("--destination", type=Path, required=True)
    args = parser.parse_args()
    dest = args.destination.resolve()
    if dest.exists():
        parser.error(f"Destination already exists: {dest}")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent, prefix=".cast-") as staging:
        bundle = Path(staging) / "cast"
        copy_python(args.python_root, bundle)
        copy_worker(args.worker, bundle / "worker.py")
        copy_wheels(args.packages.resolve(strict=True), bundle / "packages")
        # Run the offline dependency check only in staging. The application
        # never spawns this build-time interpreter or requests access for it.
        launcher = bundle / "python.exe"
        shutil.copyfile(args.python_root / "python.exe", launcher)
        verify(bundle)
        launcher.unlink()
        if any(bundle.rglob("*.exe")):
            raise ValueError("Unexpected executable in the cast runtime")
        bundle.rename(dest)
    print(f"Verified Windows cast worker at {dest}")


if __name__ == "__main__":
    main()
