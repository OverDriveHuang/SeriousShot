#!/bin/bash
# Keep all dependencies private to this checkout. No global install or shell hooks.
set -euo pipefail
test "$(uname -s)-$(uname -m)" = Darwin-arm64 || { echo 'Apple silicon required.' >&2; exit 1; }
project=$(cd "$(dirname "$0")/.." && pwd)
here="$project/cmake/cast"
root="$project/.build-tools"
version=$(cat "$here/"{env-osx-arm64.lock,quic-osx-arm64.txt,mac_runtime.py} | shasum -a 256 | cut -c1-16)
work="$root/cast-build-$version"
mkdir -p "$work"
cd "$work"
if [[ -e "$root/cast-runtime" ]]; then
  if [[ "$(cat "$root/cast-runtime/.version")" == "$version" ]]; then
    exec python3 -B "$here/verify_runtime.py" "$root/cast-runtime"
  fi
  echo 'Please move aside the previous .build-tools/cast-runtime before rebuilding.' >&2
  exit 1
fi
if [[ ! -f micromamba.tar.bz2 ]]; then
  curl -fsSL --proto '=https' --proto-redir '=https' --retry 2 \
    https://conda.anaconda.org/conda-forge/osx-arm64/micromamba-2.10.0-1.tar.bz2 -o micromamba.part
  mv micromamba.part micromamba.tar.bz2
fi
echo '9288bb5412a65b1f71ee0651292750fe53c91bd49561707a5d4d164d6afdeb6f  micromamba.tar.bz2' | shasum -a 256 -c -
tar -xjf micromamba.tar.bz2 bin/micromamba
mkdir -p mamba-home
if [[ ! -f env/conda-meta/history ]]; then
  HOME="$work/mamba-home" ./bin/micromamba create --no-rc --no-env --yes \
    --root-prefix "$work/mamba" --prefix "$work/env" --skip-run-link-scripts --no-pyc \
    --file "$here/env-osx-arm64.lock"
fi
python3 -B - "$here/env-osx-arm64.lock" <<'PY'
import sys,json
from pathlib import Path
expected=Path(sys.argv[1]).read_text().splitlines()
records=[json.loads(p.read_text()) for p in Path('env/conda-meta').glob('*.json')]
if expected[:1]!=['@EXPLICIT'] or sorted(expected[1:])!=sorted(r['url']+'#'+r['sha256'] for r in records):
    sys.exit('Installed dependencies differ from the lock file.')
PY
if [[ ! -d qstack ]]; then
  wheels=$(mktemp -d "$work/wheels.XXXXXXXX")
  env/bin/python -I -B -m pip --isolated --disable-pip-version-check --no-cache-dir --no-input \
    install --only-binary=:all: --require-hashes --no-compile --index-url https://pypi.org/simple \
    --target "$wheels" -r "$here/quic-osx-arm64.txt"
  mv "$wheels" qstack
fi
stage=$(mktemp -d "$work/runtime.XXXXXXXX")
python3 -B "$here/mac_runtime.py" "$work" "$stage"
python3 -B - "$stage" <<'COPY_LICENSES'
import json,sys,shutil
from pathlib import Path
stage=Path(sys.argv[1])
cache=Path('mamba/pkgs/https/conda.anaconda.org/conda-forge').resolve()
for name,record in json.loads((stage/'conda-notices.json').read_text()).items():
    component=record['url'].split('/conda-forge/')[1].removesuffix('.conda')
    folder=(cache/component/'info/licenses').resolve(strict=True)
    folder.relative_to(cache)
    shutil.copytree(folder,stage/'licenses'/name)
COPY_LICENSES
chmod 755 "$stage"
echo "$version" > "$stage/.version"
python3 -B "$here/verify_runtime.py" --create "$stage"
mv "$stage" "$root/cast-runtime"
