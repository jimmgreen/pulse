"""Run with: python run_archive_multiselect_test.py PATH-TO-TEST.EXE PATH-TO-WORKER.EXE"""
import pathlib
import subprocess
import sys
import tempfile
import zipfile


def main(executable, worker):
    files = {
        "a.txt": b"AAA", "b.txt": b"BB", "c.txt": b"C",
        "left/same.txt": b"left bytes", "right/same.txt": b"right bytes",
    }
    with tempfile.TemporaryDirectory(prefix="pulse-archive-multiselect-") as tmp:
        root = pathlib.Path(tmp)
        archive = root / "fixture.zip"
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as z:
            for name, data in files.items():
                z.writestr(name, data)
        output = root / "staging"
        output.mkdir()
        process = subprocess.run([executable, archive, output, worker], check=False, timeout=90)
        expected = {
            "siblings/a.txt": files["a.txt"], "siblings/c.txt": files["c.txt"],
            "parents/left/same.txt": files["left/same.txt"],
            "parents/right/same.txt": files["right/same.txt"],
            "ancestor/left/same.txt": files["left/same.txt"],
        }
        actual = {p.relative_to(output).as_posix(): p.read_bytes() for p in output.rglob("*") if p.is_file()}
        ok = actual == expected
        print(("[PASS]" if ok else "[FAIL]"), "all staged paths and actual bytes:", actual)
        return process.returncode or int(not ok)


if __name__ == "__main__":
    sys.exit(main(*(str(pathlib.Path(p).resolve()) for p in sys.argv[1:])))

