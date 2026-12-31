"""Assemble a relocatable cast worker from the locked CPython environment and wheel set."""
import argparse
import base64
import csv
import hashlib
import json
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
OPENSSL_CNF = 'a65a2cb9f4ee8ffdc7ef4f0ac600c0bdafb95b7b1ab457188ac610a62f5ad6b3'
def copy(root, relative, destination, digest=None):
    """Only regular files inside the input root. Materialize internal dylib links."""
    source = (root / relative).resolve(strict=True)
    source.relative_to(root)
    if not source.is_file():
        raise ValueError(f'Not a regular file: {relative}')
    data = source.read_bytes()
    if digest is not None and hashlib.sha256(data).digest() != digest:
        raise ValueError(f'Changed lab file: {relative}')
    destination.parent.mkdir(parents=True, exist_ok=True)
    with destination.open('xb') as stream:
        stream.write(data)
    destination.chmod(0o755 if destination.suffix in ('.so', '.dylib') or
                      destination.name == 'python3.14' else 0o644)


def stdlib_file(path):
    if not path.startswith('lib/python3.14/'):
        return False
    name = path.split('/', 2)[2]
    if name.startswith(('site-packages/', 'config-', '_sysconfig', 'ensurepip/', 'idlelib/',
                        'test/', 'tkinter/', 'turtledemo/', 'venv/', 'curses/', 'sqlite3/',
                        'dbm/', 'turtle.py', '__phello__/', '__hello__.py')):
        return False
    if name.startswith('lib-dynload/'):
        module = Path(name).name.split('.')[0]
        return name.endswith('.so') and not module.startswith((
            '_test', '_ctypes_test', '_xx', 'xx', '_tkinter', '_curses', '_sqlite3', 'readline'))
    return name.endswith('.py') or name == 'LICENSE.txt'


def python_runtime(env, target):
    # This conda-forge executable contains CPython. Refuse unrelated tools or site hooks.
    lock = (HERE / 'env-osx-arm64.lock').read_text().splitlines()
    links = set()
    records = {}
    for meta in (env / 'conda-meta').glob('*.json'):
        package = json.loads(meta.read_text())
        if package['url'] + '#' + package['sha256'] not in lock:
            raise ValueError(f'Unpinned environment: {meta.name}')
        for row in package['paths_data']['paths']:
            path = row['_path']
            if path.startswith('lib/lib') or path == 'bin/python3.14' or stdlib_file(path):
                records[path] = package, row['sha256_in_prefix']
    notices = {}

    def install(path):
        package, digest = records[path]
        if '..' in Path(path).parts:
            raise ValueError(path)
        copy(env, path, target / path, bytes.fromhex(digest))
        notices[package['name']] = {k: package[k] for k in ('version', 'build', 'license', 'url')}

    for path in records:
        if path.startswith('lib/lib'):
            continue
        install(path)
        if path.endswith('.so') or path.startswith('bin/'):
            links.add(target / path)
    # Keep @loader_path/../../ and @rpath intact. An install name can be a self-reference.
    while links:
        output = subprocess.check_output(['/usr/bin/otool', '-L', *sorted(links)], text=True)
        links = set()
        for line in output.splitlines():
            if not line.startswith('\t') or line.startswith(('\t/usr/lib/', '\t/System/Library/')):
                continue
            name = line.split()[0]
            if not name.startswith('@rpath/lib') or name.count('/') != 1 or not name.endswith('.dylib'):
                raise ValueError(f'Unexpected Python dependency: {name}')
            path = 'lib/' + name.split('/')[1]
            if not (target / path).exists():
                install(path)
                links.add(target / path)

    # The public OpenSSL 3.6.5 template has only commented-out .include examples.
    for name in ('openssl.cnf', 'openssl.cnf.dist'):
        if hashlib.sha256((env / 'ssl' / name).read_bytes()).hexdigest() != OPENSSL_CNF:
            raise ValueError(f'Expected the original OpenSSL configuration: {name}')
    copy(env, 'ssl/openssl.cnf.dist', target / 'ssl/openssl.cnf', bytes.fromhex(OPENSSL_CNF))
    (target / 'conda-notices.json').write_text(json.dumps(notices, indent=2, sort_keys=True) + '\n')


def wheels(source, target, versions):
    # Use only files recorded in the named wheels. cffi and pycparser are shared once.
    for name, version in versions.items():
        info = f"{name.lower().replace('-', '_')}-{version}.dist-info"
        with (source / info / 'RECORD').open(newline='', encoding='utf-8') as stream:
            for relative, signature, _ in csv.reader(stream):
                path = Path(relative)
                if path.is_absolute() or '..' in path.parts or path.parts[0] == 'bin':
                    continue
                if (path.suffix not in ('.py', '.so', '.dylib') and
                        not relative.startswith(info + '/licenses/') and
                        relative not in (info + '/METADATA', 'certifi/cacert.pem',
                                         '_sounddevice_data/portaudio-binaries/README.md')):
                    continue
                if not signature.startswith('sha256='):
                    raise ValueError(f'Expected a wheel checksum: {relative}')
                copy(source, path, target / path, base64.urlsafe_b64decode(signature[7:] + '='))


def assemble(lab, target):
    python_runtime(lab / 'env', target)
    versions = dict(line.split()[0].split('==') for line in
                    (HERE / 'quic-osx-arm64.txt').read_text().splitlines()
                    if line.strip() and not line.startswith('#'))
    wheels(lab / 'qstack', target / 'packages', versions)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('lab', type=Path)
    parser.add_argument('target', type=Path)
    args = parser.parse_args()
    assemble(args.lab.resolve(strict=True), args.target)
