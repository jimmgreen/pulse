"""Exercise the retired-delivery collector on disposable copies of a historical release.

Usage: python scripts/test_legacy_delivery_cleanup.py --source <old delivery> --test <built test> --work <new or empty path>
The source is read-only; positive fixtures copy only unnamed streams. NTFS stream
and junction negatives are created separately, only under the supplied work area.
"""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess

NAME = "1.0.60-delivery-" + "0" * 32


def inventory(folder):
    result = {}
    for p in sorted(folder.rglob("*")):
        if p.is_file():
            with p.open("rb") as f:
                result[str(p.relative_to(folder))] = hashlib.file_digest(f, "sha256").hexdigest()
    return result


def run(args):
    work = args.work.resolve()
    if work.name != "legacy-delivery-cleanup-20261203" or work.exists() and any(work.iterdir()):
        raise ValueError("expected a new empty legacy-delivery-cleanup-20261203 directory")
    work.mkdir(parents=True, exist_ok=True)
    local = work / "fixture"
    (local / "Installed").mkdir(parents=True)
    base = local / "Pulse" / "DialogBridge"
    old = base / NAME
    exe = args.test.resolve()
    source = args.source.resolve(strict=True)
    # Do not reproduce reparse points from untrusted input into the fixture.
    for p in (source, *source.rglob("*")):
        if p.stat(follow_symlinks=False).st_file_attributes & 1024:
            raise ValueError(f"unexpected source reparse point: {p}")
    def check(mode):
        result = subprocess.run([exe, mode, local], capture_output=True, text=True, check=False)
        print(f"{mode}: {result.stdout.strip()} exit={result.returncode}", flush=True)
        result.check_returncode()
    check("absent")
    shutil.copytree(source, old, copy_function=shutil.copyfile)
    snapshot = inventory(old)
    if len(snapshot) != 93:
        raise ValueError("expected 93 actual historical release files")
    def unchanged():
        now = inventory(old)
        if any(now.get(name) != digest for name, digest in snapshot.items()):
            raise ValueError("a verified member changed")
        print("  all 93 original file hashes unchanged")
    if args.baseline:
        # Run the old installed version-pruning action, restricted to a
        # disposable installation root. This is not a machine installation.
        stub = local / "Installed" / "uninstall.exe"
        shutil.copyfile(args.baseline, stub)
        shutil.copyfile(old / "pulse.exe", stub.parent / "pulse.exe")
        result = subprocess.run([stub, "/PULSETEST", "/CLEANUPVERSIONS", "/VERYSILENT",
                                 "/LOG=" + str(work / "old-cleanup.log")], timeout=60)
        print(f"old /PULSETEST /CLEANUPVERSIONS: exit={result.returncode}", flush=True)
        result.check_returncode()
        unchanged()
    for mode in ("current", "journal", "com", "profile", "busy", "reader", "image"):
        check(mode)
        unchanged()
    unknown = old / "unowned.txt"
    unknown.write_bytes(b"preserve")
    check("unknown")
    unchanged()
    assert unknown.read_bytes() == b"preserve"
    unknown.unlink()
    target = work / "outside"
    target.mkdir()
    sentinel = target / "private.txt"
    sentinel.write_bytes(b"outside")
    junction = old / "external-data"
    subprocess.run(["cmd", "/d", "/c", "mklink", "/J", str(junction), str(target)], check=True, capture_output=True)
    check("reparse")
    assert junction.is_dir() and sentinel.read_bytes() == b"outside"
    junction.rmdir()
    unchanged()
    pointer = old / "dialog-x86-current.json"
    original = pointer.read_bytes()
    changed = original.replace(b"de27", b"de28")
    pointer.write_bytes(changed)
    check("tampered")
    assert pointer.read_bytes() == changed
    pointer.write_bytes(original)
    unchanged()
    stream = str(old / "pulse.exe") + ":private-stream"
    with open(stream, "wb") as f:
        f.write(b"retain private stream")
    check("ads")
    with open(stream, "rb") as f:
        assert f.read() == b"retain private stream"
    Path(stream).unlink()
    unchanged()
    check("remove")
    assert not old.exists() and sentinel.read_bytes() == b"outside"
    check("absent")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    for argument in ("source", "work", "test"):
        ap.add_argument("--" + argument, type=Path, required=True)
    ap.add_argument("--baseline", type=Path, help="previous installed Pulse uninstall.exe supporting /CLEANUPVERSIONS")
    run(ap.parse_args())
