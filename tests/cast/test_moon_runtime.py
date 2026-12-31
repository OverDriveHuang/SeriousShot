"""Headless smoke test of the staged Mac runtime and its prepare contract."""
import argparse
import ctypes
import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time


def expect_error(check, message):
    try:
        check()
    except ValueError as error:
        if message not in str(error):
            raise
    else:
        raise AssertionError(f'Missing expected failure: {message}')


def wrong_abi(directory, cc, destination):
    # Supply the complete symbol set and a successful codec probe: the version
    # mismatch alone must reject this otherwise loadable library at prepare.
    stub = directory / 'wrong.c'
    functions = ('ssm_packetize', 'ssm_rx_open', 'ssm_rx_feed', 'ssm_rx_poll',
                 'ssm_rx_take_idr_request', 'ssm_rx_close', 'ssm_opus_encode', 'ssm_opus_decode')
    stub.write_text('unsigned ssm_version(void) { return 1; }\n'
                    'int ssm_opus_open(unsigned role, void **state, unsigned *delay) {'
                    ' *state = state; *delay = 120; return 0; }\n'
                    'void ssm_opus_close(void **state) { *state = 0; }\n' + ''.join(
                        f'int {name}(void) {{ return -4; }}\n' for name in functions))
    subprocess.run([cc, '-dynamiclib', '-x', 'c', stub, '-o', destination], check=True, timeout=30)
    assert ctypes.CDLL(str(destination)).ssm_version() == 1


def check_library_damage(libraries, name, scratch, check):
    original = libraries / name
    backup = original.rename(scratch / name)
    expect_error(check, f'Missing FFmpeg development library: {name}')
    original.symlink_to(backup)
    expect_error(check, f'Unexpected FFmpeg development file: {name}')
    original.unlink()
    shutil.copyfile(backup, original)
    with original.open('ab') as stream:
        stream.write(b'\0')
    expect_error(check, f'Changed FFmpeg development library: {name}')
    original.unlink()
    backup.rename(original)


def check_ffmpeg(probe, frameworks, scratch, moved, verifier):
    libraries = frameworks / verifier.DEV_FFMPEG
    entries, hashes = verifier.verify_ffmpeg(libraries)
    commands = subprocess.run(['/usr/bin/otool', '-l', probe], check=True,
                              capture_output=True, text=True, timeout=20).stdout
    rpaths = re.findall(r'^ +path (.+) \(offset \d+\)$', commands, re.MULTILINE)
    assert rpaths == [f'@executable_path/../Frameworks/{verifier.DEV_FFMPEG}'], rpaths
    linked = subprocess.run(['/usr/bin/otool', '-L', probe], check=True,
                            capture_output=True, text=True, timeout=20).stdout
    dependencies = {line.strip().split(' (compatibility version ', maxsplit=1)[0]
                    for line in linked.splitlines()[1:] if line[:1].isspace()}
    assert dependencies and {dep for dep in dependencies if not dep.startswith(verifier.SYSTEM_LIBRARIES)} == {
        f'@rpath/{name}' for name in entries.values()}
    subprocess.run([probe], check=True, cwd=scratch, env={}, timeout=20)

    def check():
        verifier.verify(moved, moonlight_development=True)

    # Do not start a linked process when its layout is intentionally invalid.
    backup = libraries.rename(scratch / 'detached-ffmpeg')
    expect_error(check, 'Missing FFmpeg development libraries')
    backup.rename(libraries)
    manifest = libraries / verifier.DEV_FFMPEG_MANIFEST
    backup = manifest.rename(scratch / manifest.name)
    expect_error(check, 'Missing FFmpeg development manifest')
    backup.rename(manifest)
    transitive = sorted(hashes.keys() - entries.values())
    for name in (entries['avcodec'], entries['avutil'], *transitive[:1]):
        check_library_damage(libraries, name, scratch, check)
        verifier.verify_ffmpeg(libraries)
    extra = libraries / 'unlisted.dylib'
    extra.touch()
    expect_error(check, f'Unexpected FFmpeg development file: {extra.name}')
    extra.unlink()


def check_incremental_staging(args, verifier, scratch):
    source = scratch / 'stage-source'
    sdk = source / 'sdk' / 'lib'
    sdk.mkdir(parents=True)
    script = source / 'deploy_macos.cmake'
    for name in ('deploy_macos.cmake', 'verify_runtime.py'):
        shutil.copyfile(verifier.HERE / name, source / name)
    (source / 'CMakeLists.txt').write_text(
        'cmake_minimum_required(VERSION 3.24)\nproject(CastStageFixture NONE)\n'
        'set(HDRSHOT_CAST_FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/sdk")\n'
        'include(deploy_macos.cmake)\n')

    def dylib(name, code, *extra):
        output = sdk / f'lib{name}.1.dylib'
        command = [args.compiler, '-dynamiclib', '-x', 'c', '-',
                   '-install_name', f'@rpath/{output.name}', '-Wl,-headerpad_max_install_names',
                   '-o', output]
        if extra:
            command.extend(('-x', 'none', *extra))
        subprocess.run(command, input=code.encode(), check=True, timeout=20)
        return output

    util = dylib('avutil', 'int fixture_util(void) { return 1; }')
    # Exercise a non-entry dependency even when the real SDK has only two libraries.
    leaf = dylib('leaf', 'int fixture_leaf(void) { return 3; }')
    codec = dylib('avcodec', 'int fixture_util(void); int fixture_leaf(void); '
                  'int fixture_codec(void) { return fixture_util() + fixture_leaf(); }', util, leaf)
    for name, library in (('avutil', util), ('avcodec', codec)):
        (sdk / f'lib{name}.dylib').symlink_to(library.name)

    build = scratch / 'stage-build'
    subprocess.run([args.cmake, '-G', 'Unix Makefiles', '-S', source, '-B', build],
                   check=True, timeout=30)
    stamp = build / 'cast-dev' / 'cast-ffmpeg.stamp'
    stage = stamp.parent / verifier.DEV_FFMPEG
    manifest = stage / verifier.DEV_FFMPEG_MANIFEST

    def rebuild(*, error=None):
        result = subprocess.run([args.cmake, '--build', build, '--target', 'hdrshot_cast_ffmpeg_runtime'],
                                capture_output=True, text=True, timeout=30)
        if error is None:
            assert result.returncode == 0, result.stdout + result.stderr
            entries, hashes = verifier.verify_ffmpeg(stage)
            assert hashes.keys() - entries.values() == {leaf.name}
        else:
            assert result.returncode != 0 and error in result.stderr, result.stdout + result.stderr

    rebuild()
    check_library_damage(stage, leaf.name, scratch, lambda: verifier.verify_ffmpeg(stage))
    verifier.verify_ffmpeg(stage)
    first_stamp = stamp.stat().st_mtime_ns
    rebuild()
    assert stamp.stat().st_mtime_ns == first_stamp
    for path, error, damage in (
            (manifest, 'Missing FFmpeg development manifest', None),
            (stage / util.name, 'Missing FFmpeg development library', None),
            (manifest, 'manifest does not match the staging stamp', manifest.read_bytes() + b' '),
            (stage / util.name, 'Changed FFmpeg development library', b'changed dylib')):
        if damage is None:
            path.unlink()
        else:
            path.write_bytes(damage)
        rebuild(error=error)
        stamp.unlink()
        rebuild()
        assert path.is_file()

    # The macOS Make 3.81 generator compares dependencies at second precision.
    time.sleep(1.05)
    original_manifest = manifest.read_bytes()
    dylib('avutil', 'int fixture_util(void) { return 2; }')
    rebuild()
    assert manifest.read_bytes() != original_manifest
    before_script = stamp.stat().st_mtime_ns
    time.sleep(1.05)
    with script.open('a') as stream:
        stream.write('\n# Incremental staging dependency check\n')
    rebuild()
    assert stamp.stat().st_mtime_ns > before_script


def test_runtime(args, verifier):
    root = args.runtime.resolve(strict=True)
    verifier.verify(root, moonlight_development=args.moonlight)

    with tempfile.TemporaryDirectory(prefix='runtime-check-', dir=root.parents[2]) as tmp:
        scratch = Path(tmp)
        bundle = shutil.copytree(root.parents[1], scratch / 'source')
        relocated = bundle.rename(scratch / 'relocated')
        moved = relocated / 'Resources' / 'cast'
        frameworks = relocated / 'Frameworks'
        # Cold-load the relocated FFmpeg libraries before the worker startup probes.
        if args.moonlight:
            check_ffmpeg(relocated / 'MacOS' / args.probe, frameworks, scratch, moved, verifier)
        verifier.verify(moved, moonlight_development=args.moonlight)

        legacy = [{'op': 'initialized', 'version': 2}, {'op': 'end', 'reason': 'stopped'}]
        assert verifier.probe_worker(moved) == legacy
        unknown = [{'op': 'end', 'reason': 'unsupported'}]
        assert verifier.probe_worker(moved, profile='unknown') == unknown
        native = frameworks / verifier.DEV_NATIVE

        if args.moonlight:
            check_incremental_staging(args, verifier, scratch)

            expect_error(lambda: verifier.verify(moved), 'Development-only cast libraries')
            backup = native.rename(scratch / 'original.dylib')
            assert verifier.probe_worker(moved, profile=verifier.PROFILE) == unknown
            wrong_abi(scratch, args.compiler, native)
            assert verifier.probe_worker(moved, profile=verifier.PROFILE) == unknown
            native.unlink()
            backup.rename(native)
            (moved / verifier.DEV_MODULE).write_text('# Unexpected stale module\n')
            expect_error(lambda: verifier.verify(moved, moonlight_development=True),
                         'Missing or stale casting worker file')
        else:
            assert not native.exists()
            assert not (moved / verifier.DEV_MODULE).exists()
            assert not (frameworks / verifier.DEV_FFMPEG).exists()
            assert verifier.probe_worker(moved, profile=verifier.PROFILE) == unknown
            frameworks.mkdir(exist_ok=True)
            wrong_abi(scratch, args.compiler, native)
            assert verifier.probe_worker(moved) == legacy
            expect_error(lambda: verifier.verify(moved), 'Development-only cast libraries')
            native.unlink()

        (moved / 'unlisted.py').write_text('# Runtime inventory negative control\n')
        if args.moonlight:
            shutil.copyfile(verifier.WORKERS / verifier.DEV_MODULE, moved / verifier.DEV_MODULE)
        expect_error(lambda: verifier.verify(moved, moonlight_development=args.moonlight),
                     'Missing or unexpected runtime file')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('--compiler', required=True)
    parser.add_argument('--moonlight', action='store_true')
    parser.add_argument('--probe')
    parser.add_argument('--cmake')
    args = parser.parse_args()
    if args.moonlight and (not args.cmake or not args.probe or Path(args.probe).name != args.probe):
        parser.error('--moonlight requires the CMake path and bundled probe file name')

    path = Path(__file__).resolve().parents[2] / 'cmake' / 'cast' / 'verify_runtime.py'
    spec = importlib.util.spec_from_file_location('cast_runtime_verifier', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    test_runtime(args, module)
