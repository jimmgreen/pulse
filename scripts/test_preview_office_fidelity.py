"""Compare synthetic Office documents rendered by Office, Pulse's host and Quick Look."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

import pymupdf


CASES = [
    ("word-fixture.docx", "word-reference.pdf", ("Office Fidelity Test", "BeforeManualBreak", "PageTwoAnchor",
                                               "FootnoteUniquePulseContent"), 6),
    ("slides-fixture.pptx", "slides-reference.pdf", ("SlideBodyAnchor",), 6),
    ("chart-fixture.xlsx", "chart-reference.pdf", ("SeriesAnchor", "ChartUniquePulseTitle"), 7),
]


def extract(root, exe, inputs):
    env = os.environ.copy()
    temp = root / "tmp"
    temp.mkdir()
    env.update(PULSE_PREVIEW_DUMP=";".join(map(str, inputs)), PULSE_PREVIEW_DUMP_RICH="1",
               TEMP=str(temp), TMP=str(temp))
    result = subprocess.run([str(exe), "--office-only"], env=env, capture_output=True, timeout=60)
    (root / "host.log").write_bytes(result.stdout + result.stderr)
    result.check_returncode()
    return [path.with_name(path.name + ".preview.txt").read_text(encoding="utf-8") for path in inputs]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixtures", required=True, type=Path)
    parser.add_argument("--exe-dir", required=True, type=Path)
    parser.add_argument("--old-host", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    root = args.out.resolve()
    exe = args.exe_dir.resolve() / "pulse_preview_test.exe"
    inputs = []
    payloads = {}
    for version in ("before", "after"):
        dest = root / version
        dest.mkdir(parents=True)
        inputs = [Path(shutil.copy2(args.fixtures / filename, dest)) for filename, *_ in CASES]
        client = exe
        if version == "before":
            client = Path(shutil.copy2(exe, dest))
            shutil.copy2(args.old_host, dest / "Pulse.Preview.exe")
        payloads[version] = extract(dest, client, inputs)

    report = []
    for index, (filename, reference, anchors, kind) in enumerate(CASES):
        with pymupdf.open(args.fixtures / reference) as pdf:
            pages = [page.get_text() for page in pdf]
        marker_pages = {anchor: [i + 1 for i, page in enumerate(pages) if anchor in page] for anchor in anchors}
        before, after = (payloads[version][index] for version in ("before", "after"))
        assert all(marker_pages.values()), (filename, marker_pages)
        assert all(payload.startswith(f"ok=1 kind={kind} ") for payload in (before, after)), (filename, before[:90], after[:90])
        report.append({"filename": filename, "reference_pages": len(pages), "reference_markers": marker_pages,
                       "before": {a: a in before for a in anchors},
                       "after": {a: a in after for a in anchors}})
    print(json.dumps(report, indent=2))
    (root / "comparison.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    word, slides, chart = report
    assert word["reference_pages"] == 2
    assert word["reference_markers"]["BeforeManualBreak"] == [1]
    assert word["reference_markers"]["PageTwoAnchor"] == [2]
    assert not word["before"]["FootnoteUniquePulseContent"] and all(word["after"].values())
    word_content = payloads["after"][0]
    assert word_content.count("[1]") >= 2 and word_content.count("FootnoteUniquePulseContent") == 1
    assert word_content.index("PageTwoAnchor") < word_content.index("FootnoteUniquePulseContent")
    assert slides["before"]["SlideBodyAnchor"] and slides["after"]["SlideBodyAnchor"]
    assert chart["before"]["SeriesAnchor"] and chart["after"]["SeriesAnchor"]

    ui = root / "ui"
    ui.mkdir()
    shutil.copy2(args.fixtures / "word-fixture.docx", ui)
    (ui / "tmp").mkdir()
    output = ui / "results.log"
    env = os.environ.copy()
    env.update(PULSE_TEST_DATA_DIR=str(ui / "profile"), PULSE_TEST_DETAILS_PREVIEW_REPORT=str(output),
               PULSE_TEST_PREVIEW_OFFICE_READING="1", TEMP=str(ui / "tmp"), TMP=str(ui / "tmp"),
               LOCALAPPDATA=str(ui / "profile"))
    result = subprocess.run([str(args.exe_dir.resolve() / "pulse.exe"), "--test-instance", "--shot",
                             str(ui / "main.png"), str(ui)], env=env, capture_output=True, timeout=90)
    (ui / "process.log").write_bytes(result.stdout + result.stderr)
    print(output.read_text(encoding="utf-8", errors="replace"), end="")
    result.check_returncode()


if __name__ == "__main__":
    main()
