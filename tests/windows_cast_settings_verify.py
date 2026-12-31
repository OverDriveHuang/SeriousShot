"""Exercise the Windows settings test in a clean offscreen Qt process only."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


STYLES = {"windows11": "QWindows11Style", "windows": "QWindowsStyle", "fusion": "QFusionStyle"}


def environment(qt, temp, style, scale, theme):
    # On Windows an empty environment value still satisfies Qt's
    # qEnvironmentVariableIsSet. Never inherit native mode or screenshot flags.
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("QT_", "HDRSHOT_"))}
    env.update(QT_QPA_PLATFORM="offscreen", QT_SCALE_FACTOR=str(scale), QT_STYLE_OVERRIDE=style,
               QT_QPA_FONTDIR=str(Path(env["WINDIR"]) / "Fonts"),
               PATH=str(qt / "bin") + os.pathsep + env["PATH"], TEMP=temp, TMP=temp)
    if theme in ("dark", "light"):
        env["HDRSHOT_SETTINGS_" + theme.upper()] = "1"
    if ("HDRSHOT_SETTINGS_NATIVE" in env or env["QT_QPA_PLATFORM"] != "offscreen" or
            not Path(env["QT_QPA_FONTDIR"]).is_dir() or
            not (qt / "plugins/platforms/qoffscreen.dll").is_file()):
        raise RuntimeError("offscreen preflight failed")
    return env


def run(exe, qt, style, scale, language, theme):
    command = [exe]
    if language == "en":
        command.append("--english-language-regression")
    scratch = Path(__file__).resolve().parents[1] / ".agent/tmp"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as temp:
        child = subprocess.run(command, cwd=exe.parent, env=environment(qt, temp, style, scale, theme),
                               creationflags=subprocess.CREATE_NO_WINDOW, stdin=subprocess.DEVNULL,
                               capture_output=True, timeout=90)
    lines = (child.stdout + child.stderr).decode("utf-8", "replace").splitlines()
    header = next((s for s in lines if s.startswith("cast-input ")), "")
    print(language, theme, header, "exit", child.returncode, flush=True)
    expected = f"cast-input platform=offscreen style={style} class={STYLES[style]} font="
    if (child.returncode or not header.startswith(expected) or not header.endswith(f"dpr={scale:.2f}")):
        for line in lines:
            if line.startswith(("[FAIL]", "cast-placeholder", "cast-text")):
                print(line)
        raise RuntimeError("unexpected platform, rendering style, scale or test failure")
    for state in ("stale-dark", "stale-light", "custom-dark", "custom-light", "opposite-dark", "opposite-light"):
        for kind in (["placeholder"] if state.startswith("stale") else ["placeholder", "text"]):
            rows = [line for line in lines if line.startswith(f"cast-{kind} {state} ")]
            if not all(any(field in row for row in rows) for field in ("castName", "castInvitation")):
                raise RuntimeError("missing measured cast fields")
            worst = min(rows, key=lambda row: float(re.search(r"peak=([0-9.]+)", row)[1]))
            print(worst)
    print(next(s for s in lines if "tests passed" in s))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--qt", type=Path, required=True)
    parser.add_argument("--matrix", action="store_true", help="both languages and themes at four scales")
    args = parser.parse_args()
    exe = (args.build / "hdrshot_settings_window_tests.exe").resolve(strict=True)
    qt = args.qt.resolve(strict=True)
    run(exe, qt, "windows11", 1, "en", "default")
    if args.matrix:
        for style in STYLES:
            for scale in (1, 1.25, 1.5, 2):
                for language in ("en", "zh"):
                    for theme in ("light", "dark"):
                        run(exe, qt, style, scale, language, theme)
