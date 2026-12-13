"""Exercise the public Actions V2/V3/V4, messaging and panel contracts in an isolated, hidden Pulse instance."""
import argparse
import json
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    profile, fixture = work / "profile", work / "fixture"
    profile.mkdir()
    fixture.mkdir()
    (fixture / "folder.txt").mkdir()
    for i in range(300):
        (fixture / f"file-{i:03d}.bin").write_bytes(b"x")
    for name in ("a.txt", "z.TXT", "空白.txt"):
        (fixture / name).touch()
    (fixture / "nonempty.csv").write_bytes(b"data")
    manifest = work / "manifest.json"
    manifest.write_text(json.dumps({
        "apiVersion": 1, "id": "probe.view-selection", "name": "View selection probe",
        "resources": ["context.read", "context.events", "files.readCurrentDirectory", "files.readDirectory"],
    }), encoding="utf-8")
    env = dict(os.environ, PULSE_TEST_HIDDEN_SHOT="1", PULSE_TEST_DATA_DIR=str(profile),
               PULSE_TEST_VIEW_SELECTION="1", PULSE_TEST_SHOT_SETTLE_MS="1500")
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 0
    result = subprocess.run([str(args.pulse.resolve()), "--test-instance",
                             "--extension-manifest", str(manifest), "--extension-native", str(args.plugin.resolve()),
                             "--shot", str(work / "view.png"), str(fixture)],
                            env=env, startupinfo=startup, timeout=60)
    report = profile / "view-selection.txt"
    text = report.read_text(encoding="utf-8") if report.is_file() else "missing probe report"
    print(text)
    if result.returncode or "[FAIL]" in text or not text.endswith("\ncomplete\n"):
        raise SystemExit(f"Native view selection failed (Pulse exit {result.returncode})")


if __name__ == "__main__":
    main()
