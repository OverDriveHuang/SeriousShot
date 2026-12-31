#!/usr/bin/env python3
"""Audit a Windows release ZIP against its exported source and build, without installing it."""
import argparse
from pathlib import Path
import struct
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import package_windows_release as release
from package_windows_cast import WHEELS


def audit(path, build, licenses):
    cfg = release.release_config(build)
    version = cfg["CMAKE_PROJECT_VERSION"]
    files = release.sources(build, licenses, cfg) | release.documents(version)
    release.verify_zip(path, version, files)
    with zipfile.ZipFile(path) as z:
        for wheel in WHEELS:
            name = f"cast/packages/{wheel}.dist-info/licenses/LICENSE"
            release.check(z.read(name).strip(), f"Missing wheel license: {wheel}")
        for name in z.namelist():
            if name.lower().endswith((".dll", ".exe", ".pyd")):
                data = z.read(name)
                pos, = struct.unpack_from("<I", data, 60)
                arch = 0x14c if name == "vc_redist.x64.exe" else 0x8664
                release.check(data[:2] == b"MZ" and data[pos:pos+4] == b"PE\0\0"
                              and struct.unpack_from("<H", data, pos+4)[0] == arch,
                              f"Wrong Windows binary: {name}")
            if name.startswith("docs/images/"):
                release.check(z.read(name)[:4] in (b"\x89PNG", b"RIFF") or z.read(name)[:2] == b"\xff\xd8",
                              f"Invalid image: {name}")
        for name in (release.APP, release.UPDATER, release.MOON):
            print(f"{name} SHA256 {release.sha(z.read(name))}")


class ReleaseChecks(unittest.TestCase):
    def test_private_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            (path / "CMakeCache.txt").write_text(
                "CMAKE_BUILD_TYPE:STRING=Release\nHDRSHOT_RELEASE_BUILD:BOOL=ON\n"
                "HDRSHOT_PUBLIC_CAST_RELEASE:BOOL=ON\nHDRSHOT_PRIVATE_CAST_CANDIDATE:BOOL=ON\n",
                encoding="utf8")
            with self.assertRaisesRegex(ValueError, "HDRSHOT_PRIVATE_CAST_CANDIDATE"):
                release.release_config(path)

    def test_paths(self):
        self.assertTrue(release.valid_path("docs/images/zh-CN.png"))
        for name in ("D:/app", "logs/../app", r"cast\worker.py", "cast/python.exe",
                     "settings.ini", "DEVELOPMENT_BUILD.txt", "bin/app.pdb", ".git/config",
                     "docs/NUL.txt", "COM1", "log/lpt9.log"):
            self.assertFalse(release.valid_path(name))

    def test_bad_archives(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad.zip"
            for name, error in [("MANIFEST", "Invalid update metadata"),
                                ("PACKAGE_MANIFEST.JSON", "duplicate path"), ("../bad", "Invalid Windows")]:
                with zipfile.ZipFile(path, "w") as z:
                    z.writestr(release.MANIFEST, '{"files":[]}')
                    z.writestr(name, b"")
                with self.assertRaisesRegex(ValueError, error):
                    release.verify_zip(path, "1.0.0", {})


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        unittest.main(argv=sys.argv[:1])
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("--build", required=True, type=Path)
        parser.add_argument("--licenses", required=True, type=Path)
        parser.add_argument("zip", type=Path)
        args = parser.parse_args()
        audit(args.zip, args.build, args.licenses)
