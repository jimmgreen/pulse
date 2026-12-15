"""Drive the real Windows Quick Look PDF viewer with isolated synthetic fixtures."""
import argparse
from pathlib import Path
import os
import re
import subprocess


def write_pdf(path, modes):
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"",
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    ]
    pages = []
    for text in modes:
        page = len(objects) + 1
        pages.append(f"{page} 0 R")
        draw = (b"BT /F1 22 Tf 60 160 Td (PreviewNeedle) Tj ET "
                b"BT /F1 12 Tf 230 80 Td (PreviewNeedle) Tj ET" if text else
                b"0.15 0.4 0.6 rg 60 60 160 180 re f")
        if isinstance(text, bytes):
            draw = b"BT /F1 8 Tf 15 300 Td (" + text + b") Tj ET"
        objects.extend((
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 360 360] /Resources << /Font << /F1 3 0 R >> >> /Contents {page + 1} 0 R >>".encode(),
            b"<< /Length " + str(len(draw)).encode() + b" >>\nstream\n" + draw + b"\nendstream",
        ))
    objects[1] = f"<< /Type /Pages /Count {len(pages)} /Kids [{' '.join(pages)}] >>".encode()
    body = bytearray(b"%PDF-1.4\n")
    offsets = [0]
    for n, payload in enumerate(objects, 1):
        offsets.append(len(body))
        body.extend(f"{n} 0 obj\n".encode() + payload + b"\nendobj\n")
    xref = len(body)
    body.extend(f"xref\n0 {len(offsets)}\n0000000000 65535 f \n".encode())
    for offset in offsets[1:]:
        body.extend(f"{offset:010} 00000 n \n".encode())
    body.extend(f"trailer\n<< /Size {len(offsets)} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode())
    path.write_bytes(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    root = args.out.resolve()
    root.mkdir(parents=True)
    write_pdf(root / "one-text.pdf", [True])
    write_pdf(root / "one-image.pdf", [False])
    write_pdf(root / "limited.pdf", [False] * 200 + [True])
    write_pdf(root / "thousand.pdf", [True] + [b"bounded batch nonmatching text " * 28] * 998 + [True])
    report = root / "results.log"
    tmp = root / "tmp"
    tmp.mkdir()
    env = os.environ.copy()
    env.update(PULSE_TEST_DATA_DIR=str(root / "profile"),
               PULSE_TEST_DETAILS_PREVIEW_REPORT=str(report),
               PULSE_TEST_PREVIEW_PDF_FIND="1",
               PULSE_TEST_PREVIEW_TRACE=str(root / "preview"),
               LOCALAPPDATA=str(root / "profile"),
               TMP=str(tmp), TEMP=str(tmp))
    process = subprocess.run(
        [str(args.exe.resolve(strict=True)), "--test-instance", "--shot",
         str(root / "main.png"), str(root)],
        env=env, timeout=100, capture_output=True,
    )
    (root / "process.log").write_bytes(process.stdout + process.stderr)
    if report.exists():
        result = report.read_text(encoding="ascii", errors="replace")
        print(result, end="")
        host_samples = {}
        for trace in root.glob("preview.ordinary-*.log"):
            for line in trace.read_text(encoding="utf-8", errors="replace").splitlines():
                if "thousand.pdf" not in line or "memory_ok=1" not in line:
                    continue
                sample = re.search(r" host=(\d+).* private=(\d+) ", line)
                if sample:
                    pid, private = map(int, sample.groups())
                    host_samples[pid] = max(host_samples.get(pid, 0), private)
        if host_samples:
            print("[MEASURE] preview host per-process sampled private peaks (bytes):",
                  dict(sorted(host_samples.items())))
        if result.count("[PASS]") == 16 and "[FAIL]" not in result:
            return process.returncode
    print(f"PDF Quick Look acceptance failed (exit {process.returncode}): {report}")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
