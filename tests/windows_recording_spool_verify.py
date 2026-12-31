"""Optional real HEVC/AAC readback. Pass the built Windows spool test executable.

Uses the P1 synthetic generator and independent PyAV/NumPy oracle. No capture,
UI, audio devices or application installation are needed.
"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

PROJECT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PROJECT / "artifacts/2026-12-28_cast_controls/prototypes/windows/audio"))
from run import synthetic_video
import validate


def main(executable):
    if not __debug__:
        raise RuntimeError("Do not disable the independent oracle's assertions")
    base = PROJECT / ".agent/tmp/2026-12-28_cast_controls/spool-live"
    base.mkdir(parents=True, exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix="readback-", dir=base))
    synthetic_video(folder / "source.mp4", still=False)
    subprocess.run([str(executable.resolve()), "source.mp4", "results"], cwd=folder, check=True, timeout=45)
    outputs = folder / "results"
    reports = {}
    for name, samples, scenario in [
        ("full", 1_920_000, "normal"),
        ("prefix", 770_048, "normal"),
        ("single", 720_000, "normal"),
        ("silent", 240_000, "normal"),
        ("revised", 240_000, "normal"),
        ("blink", 96_000, "blink"),
        ("exact", 48_000, "exact"),
        ("switches", 192_000, "switches"),
        ("lost", 672_000, "lost"),
    ]:
        path = outputs / (name + ".mp4")
        raw = validate.oracle(scenario, "dynamic", (samples + 479) // 480)
        truth = {key: values[:samples] for key, values in raw.items()}
        validate.layout(path, list(truth), samples)
        report = validate.video(folder / "source.mp4", path, samples, still=False)
        report["audio"] = {
            key: validate.audio(path, i, key, values, scenario == "normal")
            for i, (key, values) in enumerate(truth.items())
        }
        reports[name] = report
    results = json.dumps(reports, indent=2)
    (folder / "readback.json").write_text(results, encoding="utf-8")
    print(folder)
    print(results)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
