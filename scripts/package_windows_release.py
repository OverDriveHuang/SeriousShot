#!/usr/bin/env python3
"""Assemble a new Windows release ZIP offline from a clean export and a Release build."""
import argparse
import hashlib
import json
from pathlib import Path
import posixpath
import re
import subprocess
import sys
import tempfile
from urllib.parse import unquote, urlsplit
import zipfile

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = "package_manifest.json"
APP = "SeriousShot.exe"
UPDATER = "SeriousShotUpdater.exe"
MOON = "cast/hdrshot_cast_moon.dll"
QT_LICENSES = "qt-license-texts-6.11.2"
# Signed Windows x64 libraries corresponding to moonlight-qt-deps v19.
CODECS = {
    "avcodec-63.dll": "e3cb8b26444f047fa985e14435f6773eec7866ff3e6bdc8a2d52d3d5461e153b",
    "avutil-61.dll": "b9133c5c5ce01e4e74957dadac5c1788a360d1f2d50025750bcf27b56902b508",
    "dav1d.dll": "ef776bf1718a8377dfa57e0f26ae545acc709cd4b4e7c8bee9b471bdb075ed88",
}
NOTICES = {
    "FFmpeg-COPYING.LGPLv2.1.txt": "246041b6ecf9bc32d718a62c57877c78b5eb397b6467e74ed7ae2626ab189c30",
    "dav1d-1.5.4-COPYING.txt": "dd92c3c2247c5651606fc23a5e2d6a1ebc5ace9a3e49cbde0e12f05ad1cb1ee5",
    "OpenSSL-3.0.16-LICENSE.txt": "7d5450cb2d142651b8afa315b5f238efc805dad827d91ba367d8516bc9d49e7a",
}
STABLE_KEY = "0a55bcd13ad1c0a156b97fa7c3306c68eacad6881bd10d59fb692ffd1b8b9ad0"


def check(ok, message):
    if not ok:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def file_hash(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def release_config(build):
    cfg = dict(re.findall(r"^([^:#/\r\n]+):\w+=(.*)$",
                          (build / "CMakeCache.txt").read_text("utf8"), re.M))
    expected = dict(CMAKE_BUILD_TYPE="Release", HDRSHOT_RELEASE_BUILD="ON",
                    HDRSHOT_PUBLIC_CAST_RELEASE="ON", HDRSHOT_PRIVATE_CAST_CANDIDATE="OFF",
                    HDRSHOT_CAST_MOONLIGHT="ON", HDRSHOT_WINDOWS_UPDATE_NATIVE_VALIDATED="ON",
                    HDRSHOT_UPDATE_CHANNEL="stable", HDRSHOT_UPDATE_TESTING="OFF",
                    HDRSHOT_UPDATE_TEST_VERSION="", HDRSHOT_UPDATE_KEY_ID="stable-20261013",
                    HDRSHOT_UPDATE_PUBLIC_KEY=STABLE_KEY)
    for name, value in expected.items():
        check(cfg.get(name) == value, f"Unexpected release configuration: {name}")
    check(Path(cfg["CMAKE_HOME_DIRECTORY"]).samefile(ROOT), "Wrong source tree")
    check(re.fullmatch(r"\d+\.\d+\.\d+", cfg["CMAKE_PROJECT_VERSION"]), "Missing release version")
    return cfg


def sources(build, licenses, cfg):
    """Files which must be identical across source, build, staging and ZIP."""
    receipt = (ROOT / ".seriousshot-export.json").read_bytes()
    exported = json.loads(receipt)
    check(exported["schema"] == 2 and exported["files"], "Unknown export receipt")
    for name, record in exported["files"].items():
        check(file_hash(ROOT / name) == record["sha256"], f"Changed export: {name}")
    status = subprocess.check_output(["git", "status", "--porcelain", "--untracked-files=all"], cwd=ROOT)
    check(not status, "Uncommitted changes in export")
    image = (build / APP).read_bytes()
    for marker in [sha(receipt), STABLE_KEY, cfg["HDRSHOT_UPDATE_KEY_ID"], "/updates/stable.json"]:
        check(any(marker.encode(enc) in image for enc in ("ascii", "utf-16le")), "Wrong executable identity")
    files = {name: build / name for name in [APP, UPDATER, MOON, *CODECS]}
    for name, digest in CODECS.items():
        check(file_hash(files[name]) == digest, f"Unexpected shared library: {name}")
    for name in ["worker.py", "ssm_transport.py"]:
        files["cast/" + name] = ROOT / "src/cast" / name
    check((build / "cast/ssm_transport.py").read_bytes() == files["cast/ssm_transport.py"].read_bytes(),
          "Transport source differs from build")
    moon = Path(cfg["HDRSHOT_CAST_MOON_ROOT"])
    for name, origin in [("moonlight-common-c", "LICENSE.txt"), ("nanors", "nanors/LICENSE"),
                         ("enet", "enet/LICENSE")]:
        files[f"licenses/{name}-LICENSE.txt"] = moon / origin
    for name, digest in NOTICES.items():
        check(file_hash(licenses / name) == digest, f"Unexpected notice: {name}")
        files["licenses/" + name] = licenses / name
    for name in ["Opus-COPYING.txt", "Skia-RWTMO-LICENSE.txt"]:
        files["licenses/" + name] = ROOT / "assets/licenses" / name

    sdk = Path(cfg["Qt6_DIR"]).parents[2]
    for path in (sdk / "sbom").glob("*"):
        if path.is_file():
            files["licenses/sbom/" + path.name] = path
    check(any(k.startswith("licenses/sbom/") for k in files), "Missing Qt SBOM")
    qt = licenses / QT_LICENSES
    index = qt / "SOURCES.json"
    texts = json.loads(index.read_text("utf8"))
    names = {entry["file"] for entry in texts}
    expected = {"LGPL-3.0-only.txt", "GPL-3.0-only.txt", "FTL.TXT", "MIT.txt",
                "MIT-open-group.txt", "BSD-2-Clause.txt", "BSD-3-Clause.txt",
                "Libpng.txt", "libpng-2.0.txt", "Zlib.txt"}
    check(len(names) == len(texts) and expected <= names,
          "Incomplete Qt license index")
    for entry in texts:
        name = entry["file"]
        check(Path(name).name == name and file_hash(qt / name) == entry["sha256"].lower(),
              f"Invalid Qt license: {name}")
    for name in names | {"QT_SDK_COPYRIGHTS.txt", index.name}:
        files[f"licenses/{QT_LICENSES}/{name}"] = qt / name
    return files


def documents(version):
    """Only include linked documentation from the public tree."""
    paths = {"LICENSE", "README.md", "README.en.md", "THIRD_PARTY_NOTICES.md",
             "docs/BUILDING.md", "docs/UPDATES.md"}
    links = re.compile(r"""\]\(([^\s)]+)|(?:src|href)=["']([^"']+)""")
    for name in sorted(paths - {"LICENSE"}):
        data = (ROOT / name).read_text("utf8")
        if name.startswith("README"):
            tags = re.findall(r"/SeriousShot/releases/(?:tag|download)/v([\d.]+)", data)
            check(set(tags) == {version}, f"Missing or stale release link: {name}")
        for md, html in links.findall(data):
            url = urlsplit(md or html)
            if url.scheme or url.netloc or not url.path:
                continue
            rel = posixpath.normpath(posixpath.join(posixpath.dirname(name), unquote(url.path)))
            if rel == "updates/stable.public" or rel in paths:
                continue
            check(re.fullmatch(r"docs/images/[\w.-]+\.(png|jpe?g|webp)|assets/licenses/[\w.-]+\.txt", rel),
                  f"Unexpected local link in {name}: {rel}")
            paths.add(rel)
    return {name: ROOT / name for name in paths}


def valid_path(name):
    parts = name.split("/")
    return (0 < len(name.encode("utf-16le")) <= 480 and not re.search(r'[\x00-\x1f\\:*?"<>|]', name)
            and not any(re.fullmatch(r"CON|PRN|AUX|NUL|CLOCK\$|(?:COM|LPT)[1-9]",
                                     p.partition(".")[0].upper()) for p in parts)
            and all(p and not p.startswith(".") and not p.endswith((" ", ".")) for p in parts)
            and not name.lower().endswith((".pdb", ".pyc", ".log", ".ilk", ".obj", ".lib"))
            and (not name.lower().endswith(".exe") or name in (APP, UPDATER, "vc_redist.x64.exe"))
            and name not in ("DEVELOPMENT_BUILD.txt", "SHA256.txt", "settings.ini"))


def verify_zip(path, version, files):
    """Check the updater inventory, read every byte and compare critical inputs independently."""
    with zipfile.ZipFile(path) as z:
        names = z.namelist()
        check(1 < len(names) <= 4097 and len(set(s.casefold() for s in names)) == len(names),
              "Invalid file count or duplicate path")
        check(all(i.file_size <= 1024**3 and valid_path(i.filename)
                  and ((i.external_attr >> 16) & 0o170000) in (0, 0o100000)
                  for i in z.infolist()), "Invalid Windows ZIP entry")
        check(z.getinfo(MANIFEST).file_size <= 1024**2, "Oversized manifest")
        manifest = json.loads(z.read(MANIFEST))
        rows = manifest.pop("files")
        total = sum(i.file_size for i in z.infolist() if i.filename != MANIFEST)
        check(total <= 4 * 1024**3 and manifest == dict(
            product="SeriousShot", version=version, platform="windows", architecture="x64",
            entrypoint=APP, installer_protocol=1, unpacked_size=total), "Invalid update metadata")
        managed = {row["path"] for row in rows}
        check(len(rows) == len(managed) == len(names)-1 and managed == set(names) - {MANIFEST},
              "Inventory and ZIP differ")
        required = {APP, UPDATER, MOON, *CODECS, "Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll",
                    "Qt6Network.dll", "platforms/qwindows.dll", "msvcp140.dll", "vcruntime140.dll",
                    "vc_redist.x64.exe", "assets/fonts/NotoSansSC-VF.ttf", "cast/python312.dll",
                    "cast/python312.zip", "cast/LICENSE.txt", "cast/DLLs/libssl-3.dll",
                    "cast/DLLs/libcrypto-3.dll", "cast/DLLs/libffi-8.dll", *files}
        for name in ("Adobe-NOTICE.txt", "CC0-1.0.txt", "Intel-libvpl-LICENSE.txt", "OFL.txt",
                     "libarchive-COPYING.txt", "libjpeg-turbo-LICENSE.md", "libsodium-LICENSE.txt",
                     "libultrahdr-LICENSE.txt", "Qt-Translations-BSD-3-Clause.txt", "zlib-LICENSE.txt"):
            required.add("licenses/" + name)
        check(not required - managed, f"Missing files: {sorted(required - managed)}")
        check(sum(n.endswith(".dist-info/licenses/LICENSE") for n in managed) == 10, "Missing wheel licenses")
        check(z.read("cast/python312._pth").splitlines() == [b"python312.zip", b"DLLs", b"packages"],
              "Unexpected Python search path")
        check(z.read("updates/stable.public").strip() == STABLE_KEY.encode(), "Incorrect update key")
        for row in rows:
            name = row["path"]
            with z.open(name) as entry:
                digest = hashlib.file_digest(entry, "sha256").hexdigest()
            check(row["size"] == z.getinfo(name).file_size and row["sha256"] == digest,
                  f"File differs from inventory: {name}")
            if name in files:
                check(file_hash(files[name]) == digest, f"File differs from input: {name}")
        print(f"Verified {len(rows)} managed files, {total} bytes, manifest SHA256 {sha(z.read(MANIFEST))}")
    print(f"ZIP {path.stat().st_size} bytes, SHA256 {file_hash(path)}")


def assemble(args):
    output = args.output.absolute()
    check(output.suffix.lower() == ".zip" and not output.exists(), "Expected a new ZIP path")
    cfg = release_config(args.build)
    version = cfg["CMAKE_PROJECT_VERSION"]
    files = sources(args.build, args.licenses, cfg) | documents(version)
    check((args.tools / "Qt/6.11.2/msvc2022_64").samefile(Path(cfg["Qt6_DIR"]).parents[2]),
          "Qt SDK mismatch")
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        stage = Path(tmp) / "stage"
        # Reuse dependency deployment only. Do not take any previous package as input.
        subprocess.run(["pwsh.exe", "-NoProfile", "-NonInteractive", "-File",
                        ROOT / "scripts/package_windows_cast_preview.ps1",
                        "-BuildDir", args.build, "-ToolsRoot", args.tools,
                        "-UltraHdrRoot", cfg["FETCHCONTENT_SOURCE_DIR_ULTRAHDR"],
                        "-Packages", args.packages, "-Destination", stage], check=True)
        for name in ("DEVELOPMENT_BUILD.txt", "SHA256.txt", "licenses/THIRD_PARTY_NOTICES.md"):
            (stage / name).unlink()
        for name, source in files.items():
            target = stage / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(source.read_bytes())
        (stage / "updates").mkdir()
        (stage / "updates/stable.public").write_bytes((STABLE_KEY + "\n").encode())
        subprocess.run([sys.executable, "-I", "-B", ROOT / "scripts/generate_update_package.py",
                        stage, "--version", version, "--platform", "windows", "--architecture", "x64",
                        "--entrypoint", APP], check=True)
        archive = Path(tmp) / "release.zip"
        with zipfile.ZipFile(archive, "x", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for path in sorted(stage.rglob("*")):
                if path.is_file():
                    z.write(path, path.relative_to(stage).as_posix())
        verify_zip(archive, version, files)
        archive.rename(output)  # Same-volume Windows rename refuses an existing destination.


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("build", "tools", "packages", "licenses", "output"):
        parser.add_argument("--" + option, type=Path, required=True)
    assemble(parser.parse_args())
