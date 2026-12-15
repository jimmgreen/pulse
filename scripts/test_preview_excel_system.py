"""Capture native table and actual Excel system-preview pixels from an isolated Pulse window."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

from PIL import Image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--fixture", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    root = args.out.resolve()
    root.mkdir(parents=True)
    shutil.copy2(args.fixture, root / "chart-fixture.xlsx")
    tmp = root / "tmp"
    tmp.mkdir()
    report = root / "results.log"
    env = dict(os.environ, PULSE_TEST_DATA_DIR=str(root / "profile"),
               PULSE_TEST_DETAILS_PREVIEW_REPORT=str(report), PULSE_TEST_PREVIEW_EXCEL_SYSTEM="1",
               LOCALAPPDATA=str(root / "profile"), TEMP=str(tmp), TMP=str(tmp))
    result = subprocess.run([str(args.exe.resolve(strict=True)), "--test-instance", "--shot",
                             str(root / "main.png"), str(root)], env=env, capture_output=True, timeout=75)
    (root / "process.log").write_bytes(result.stdout + result.stderr)
    if report.exists():
        print(report.read_text(encoding="ascii", errors="replace"), end="")
    for name in ("excel-table.png", "excel-system.bmp", "excel-system-composed.bmp", "excel-system-composed.png"):
        path = root / name
        if path.exists():
            with Image.open(path) as shot:
                shot.thumbnail((1100, 730))
                shot.save(root / (path.stem + "-overview.png"))
    result.check_returncode()
    # This establishes presentation and capture, not chart fidelity. Compare
    # excel-system-composed.bmp with the Excel-exported reference.
    assert any((root / ("excel-system-composed" + ext)).is_file() for ext in (".bmp", ".png"))


if __name__ == "__main__":
    main()
