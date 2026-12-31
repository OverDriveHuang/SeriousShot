"""Check the unsigned macOS runtime before staging. Signing changes native binaries."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

HERE = Path(__file__).resolve().parent
WORKERS = HERE.parents[1] / 'src/cast'
MANIFEST = 'unsigned-runtime.json'
PROFILE = 'sunshine-hevc-1'
DEV_MODULE = 'ssm_transport.py'
DEV_NATIVE = 'libhdrshot_cast_moon.dylib'
DEV_FFMPEG = 'SeriousShotCastFFmpeg'
DEV_FFMPEG_MANIFEST = 'ffmpeg-development.json'
SYSTEM_LIBRARIES = ('/usr/lib/', '/System/Library/Frameworks/')
BOOTSTRAP = ("import sys,runpy,os;sys.path[:0]=[os.getcwd(),os.path.abspath('packages')];"
             "runpy.run_path(sys.argv[1],run_name='__main__')")


def version():
    digest = hashlib.sha256()
    for name in ('env-osx-arm64.lock', 'quic-osx-arm64.txt', 'mac_runtime.py'):
        digest.update((HERE / name).read_bytes())
    return digest.hexdigest()[:16]


def inventory(root, *, moonlight_development=False):
    ignored = {MANIFEST, 'worker.py'}
    if moonlight_development:
        ignored.add(DEV_MODULE)
    result = {}
    for source in sorted(root.rglob('*')):
        if source.is_symlink():
            raise ValueError(f'Unexpected runtime symlink: {source}')
        path = source.relative_to(root).as_posix()
        if not source.is_dir() and path not in ignored:
            if not source.is_file():
                raise ValueError(f'Invalid runtime file: {source}')
            result[path] = hashlib.sha256(source.read_bytes()).hexdigest()
    return result


def control_packet(item):
    data = json.dumps(item, separators=(',', ':')).encode()
    return struct.pack('!I', len(data)) + data


def probe_worker(root, *, profile=None, worker=None):
    """Exercise only the selected local worker's prepare/stop handshake."""
    prepare = {'op': 'prepare', 'version': 2}
    if profile is not None:
        prepare['video_profile'] = profile
    if worker is None:
        worker = root / 'worker.py'

    response = subprocess.run(
        [root / 'bin/python3.14', '-I', '-B', '-u', '-c', BOOTSTRAP, worker],
        input=control_packet(prepare) + control_packet({'op': 'stop'}),
        capture_output=True, check=True, cwd=root,
        env={'OPENSSL_CONF': str(root / 'ssl/openssl.cnf')}, timeout=20
    ).stdout
    records = []
    while response:
        if len(response) < 4:
            raise ValueError('Invalid worker startup response')
        size, = struct.unpack_from('!I', response)
        if not 0 < size <= min(8192, len(response) - 4):
            raise ValueError('Invalid worker startup record')
        records.append(json.loads(response[4:4 + size]))
        response = response[4 + size:]
    return records


def ffmpeg_inventory(root, *, stamp=None):
    if root.is_symlink() or not root.is_dir():
        raise ValueError('Missing FFmpeg development libraries at the fixed Frameworks path')
    manifest = root / DEV_FFMPEG_MANIFEST
    if manifest.is_symlink() or not manifest.is_file():
        raise ValueError('Missing FFmpeg development manifest')
    manifest_bytes = manifest.read_bytes()
    if stamp is not None and (stamp.is_symlink() or not stamp.is_file() or
                              stamp.read_text().strip() != hashlib.sha256(manifest_bytes).hexdigest()):
        raise ValueError('FFmpeg development manifest does not match the staging stamp')
    data = json.loads(manifest_bytes)
    if not isinstance(data, dict) or data.keys() != {'entry_points', 'sha256'}:
        raise ValueError('Invalid FFmpeg development manifest')
    entries, hashes = data['entry_points'], data['sha256']
    if (not isinstance(entries, dict) or entries.keys() != {'avcodec', 'avutil'} or
            not isinstance(hashes, dict) or
            any(not re.fullmatch(r'[a-zA-Z0-9_.+-]+\.dylib', name) or
                not isinstance(digest, str) or not re.fullmatch(r'[0-9a-f]{64}', digest)
                for name, digest in hashes.items()) or
            any(not isinstance(name, str) or not re.fullmatch(rf'lib{lib}\.[0-9]+\.dylib', name)
                or name not in hashes for lib, name in entries.items())):
        raise ValueError('Invalid FFmpeg development manifest')

    actual = {path.name: path for path in root.iterdir() if path != manifest}
    for name in sorted(hashes.keys() | actual.keys()):
        path = actual.get(name)
        if path is None:
            raise ValueError(f'Missing FFmpeg development library: {name}')
        if name not in hashes or path.is_symlink() or not path.is_file():
            raise ValueError(f'Unexpected FFmpeg development file: {name}')
        if hashlib.sha256(path.read_bytes()).hexdigest() != hashes[name]:
            raise ValueError(f'Changed FFmpeg development library: {name}')

    return entries, hashes, actual


def verify_ffmpeg(root):
    entries, hashes, actual = ffmpeg_inventory(root)
    # Independently walk the staged Mach-O references. The build may use its
    # SDK to link, but the copied closure can refer only to siblings and macOS.
    linked = subprocess.run(['/usr/bin/otool', '-L', *actual.values()], check=True,
                            capture_output=True, text=True, timeout=20).stdout
    references = {}
    for line in linked.splitlines():
        if not line[:1].isspace():
            name = Path(line.removesuffix(':').split(' (architecture ', maxsplit=1)[0]).name
            if name not in actual:
                raise ValueError('Invalid FFmpeg development Mach-O dependencies')
            references.setdefault(name, set())
        elif line.strip():
            references[name].add(line.strip().split(' (compatibility version ', maxsplit=1)[0])

    remaining = list(entries.values())
    visited = set()
    while remaining:
        name = remaining.pop()
        if name in visited:
            continue
        ref = references.get(name, set())
        identity = f'@rpath/{name}'
        if identity not in ref:
            raise ValueError(f'Invalid FFmpeg development install name: {name}')
        visited.add(name)
        for dependency in ref - {identity}:
            if dependency.startswith(SYSTEM_LIBRARIES):
                continue
            sibling = dependency.removeprefix('@loader_path/')
            if sibling == dependency or sibling not in actual:
                raise ValueError(f'Invalid FFmpeg development dependency in {name}: {dependency}')
            remaining.append(sibling)
    if visited != actual.keys():
        raise ValueError('Unexpected library outside the FFmpeg development dependency closure')
    return entries, hashes


def verify(root, *, create=False, deployed=False, moonlight_development=False):
    if moonlight_development and (create or deployed):
        raise ValueError('Development cast verification requires an unsigned staged runtime')
    root = root.resolve(strict=True)
    if (root / '.version').read_text().strip() != version():
        raise ValueError('The cast runtime is out of date. Rebuild it from the current lock files.')

    worker = root / 'worker.py'
    names = ('worker.py', DEV_MODULE) if moonlight_development else ('worker.py',)
    for name in names:
        local = root / name
        if local.exists() or local.is_symlink() or moonlight_development or deployed:
            if local.is_symlink() or not local.is_file() or local.read_bytes() != (WORKERS / name).read_bytes():
                raise ValueError(f'Missing or stale casting worker file: {name}')

    frameworks = root.parent.parent / 'Frameworks'
    if moonlight_development:
        if (frameworks.is_symlink() or (frameworks / DEV_NATIVE).is_symlink()
                or not (frameworks / DEV_NATIVE).is_file()):
            raise ValueError('Missing development cast library at the fixed Frameworks path')
        verify_ffmpeg(frameworks / DEV_FFMPEG)
    elif root.name == 'cast' and root.parent.name == 'Resources':
        reserved = (frameworks / DEV_NATIVE, frameworks / DEV_FFMPEG)
        if any(path.exists() or path.is_symlink() for path in reserved):
            raise ValueError('Development-only cast libraries are present')

    actual = inventory(root, moonlight_development=moonlight_development)
    if create:
        with (root / MANIFEST).open('x') as stream:
            json.dump(actual, stream, sort_keys=True, indent=2)
    expected = json.loads((root / MANIFEST).read_text())
    for name in sorted(actual.keys() | expected.keys()):
        if name not in actual or name not in expected:
            raise ValueError(f'Missing or unexpected runtime file: {name}')
        if deployed and (name == 'bin/python3.14' or name.endswith(('.dylib', '.so'))):
            continue
        if actual[name] != expected[name]:
            raise ValueError(f'Changed runtime file: {name}')

    initialized = {'op': 'initialized', 'version': 2}
    profile = PROFILE if moonlight_development else None
    if profile:
        initialized['video_profile'] = profile
    if not worker.is_file():
        worker = WORKERS / 'worker.py'
    records = probe_worker(root, profile=profile, worker=worker)
    if records != [initialized, {'op': 'end', 'reason': 'stopped'}]:
        raise ValueError(f'Unexpected casting worker startup response: {records}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    parser.add_argument('--create', action='store_true')
    parser.add_argument('--deployed', action='store_true')
    parser.add_argument('--moonlight-development', action='store_true')
    parser.add_argument('--ffmpeg-stage', type=Path, metavar='STAMP',
                        help='check the developer staging files against their generated stamp')
    args = parser.parse_args()
    if args.ffmpeg_stage is not None:
        if args.create or args.deployed or args.moonlight_development:
            parser.error('--ffmpeg-stage only checks the developer FFmpeg staging directory')
        try:
            ffmpeg_inventory(args.root, stamp=args.ffmpeg_stage)
        except (OSError, ValueError) as error:
            raise SystemExit(f'{error}. Remove the cast-ffmpeg.stamp in the build directory and rebuild.')
    else:
        verify(args.root, create=args.create, deployed=args.deployed,
               moonlight_development=args.moonlight_development)
