"""Exercise native rename review and task-scoped undo on private Windows desktops (pywin32)."""
import argparse
import json
import os
from pathlib import Path
import stat
import subprocess
import uuid


INPUT = {"alpha.txt": b"alpha\n", "中文.txt": b"second\n", "keep.bin": b"untouched\n"}
RENAMES = {"alpha.txt": "done-alpha.txt", "中文.txt": "已改名.txt"}
REVIEWS = {"cancel": 1, "confirm": 1, "retry": 2, "undo": 3, "stale": 1, "discard": 1}


def read_file(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise RuntimeError(f"unexpected fixture entry {path}")
    return info.st_ino, path.read_bytes()


def verify(fixture, mode, before, replacement):
    if fixture.lstat().st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise RuntimeError("fixture directory was replaced")
    expected = before.copy()
    if mode not in ("cancel", "undo"):
        for source, target in RENAMES.items():
            expected[target] = expected.pop(source)
    if mode == "stale":
        if read_file(fixture.parent / "retained.txt") != before["alpha.txt"]:
            raise RuntimeError("the original file moved aside by the test was modified")
        expected["done-alpha.txt"] = replacement
    actual = {entry.name: read_file(entry) for entry in fixture.iterdir()}
    if actual != expected:
        raise RuntimeError(f"{mode} file names, identities or bytes differ: {actual!r}")


def run_case(pulse, plugin, root, mode):
    import win32con
    import win32event
    import win32process
    import win32service

    root.mkdir()
    profile, fixture, temp = root / "profile", root / "fixture", root / "temp"
    for directory in (profile, fixture, temp):
        directory.mkdir()
    for name, data in INPUT.items():
        (fixture / name).write_bytes(data)
    before = {name: read_file(fixture / name) for name in INPUT}
    replacement = None
    if mode == "stale":
        original = (fixture / "alpha.txt").stat()
        substitute = root / "replacement.txt"
        substitute.write_bytes(b"other\n")
        os.utime(substitute, ns=(original.st_atime_ns, original.st_mtime_ns))
        replacement = read_file(substitute)
        if (replacement[0] == original.st_ino or substitute.stat().st_size != original.st_size
                or substitute.stat().st_mtime_ns != original.st_mtime_ns):
            raise RuntimeError("expected a distinct replacement with matching size and modification time")
    manifest = root / "manifest.json"
    manifest.write_text(json.dumps({
        "apiVersion": 1, "id": "probe.rename-batch", "name": "Native rename batch probe",
        "resources": ["context.read", "context.events", "files.readCurrentDirectory",
                      "files.readDirectory", "files.renameCurrentDirectory", "operations.own"],
    }), encoding="utf-8")
    name = "PulseRename_" + uuid.uuid4().hex
    (profile / name).touch(exist_ok=False)
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(profile), PULSE_TEST_RENAME_MODE=mode, PULSE_TEST_HIDDEN_SHOT="1",
               PULSE_TEST_RENAME_DESKTOP=name, PULSE_TEST_SHOT_SETTLE_MS="10000", TEMP=str(temp), TMP=str(temp))
    command = [pulse, "--test-instance", "--extension-manifest", manifest,
               "--extension-native", plugin, "--shot", root / "frame.png", fixture]
    desktop = win32service.CreateDesktop(name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        startup.dwFlags |= win32con.STARTF_USESHOWWINDOW
        startup.wShowWindow = win32con.SW_HIDE
        process, thread, pid, _ = win32process.CreateProcess(
            str(pulse), subprocess.list2cmdline([str(arg) for arg in command]), None, None, False,
            win32con.CREATE_NO_WINDOW, env, str(root), startup)
        thread.Close()
        try:
            if win32event.WaitForSingleObject(process, 45000) != win32event.WAIT_OBJECT_0:
                # Only the process handle created above belongs to this fixture.
                win32process.TerminateProcess(process, 124)
                win32event.WaitForSingleObject(process, 5000)
                raise RuntimeError(f"{mode} test instance {pid} timed out")
            exit_code = win32process.GetExitCodeProcess(process)
        finally:
            process.Close()
    finally:
        desktop.CloseDesktop()
    report = profile / "rename.txt"
    text = report.read_text(encoding="utf-8") if report.is_file() else "missing report"
    print(f"{mode} Pulse exit={exit_code} pid={pid}\n{text.strip()}", flush=True)
    if (exit_code or "[FAIL]" in text or not text.startswith(f"pid={pid}\n")
            or not text.endswith(f"dialogs={REVIEWS[mode]}\ncomplete\n")):
        raise RuntimeError(f"{mode} native review or task did not complete as expected")
    if mode == "discard" and (text.count("[PASS] discarded uncommitted preview\n") != 6
                              or text.count("[PASS] received a distinct preview plan\n") != 7):
        raise RuntimeError("expected six discarded previews and a seventh plan submitted for native review")
    verify(fixture, mode, before, replacement)
    print(f"[PASS] {mode} verified all file names, identities and bytes, including the unselected item")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True, help="non-existing directory for fresh samples")
    parser.add_argument("--undo", action="store_true", help="also refuse and retry native undo (pulse.files V2)")
    parser.add_argument("--stale", action="store_true", help="also verify replaced targets block undo (pulse.files V2)")
    parser.add_argument("--discard", action="store_true", help="discard six ready plans then commit a fresh preview")
    args = parser.parse_args()
    pulse, plugin = args.pulse.resolve(strict=True), args.plugin.resolve(strict=True)
    if pulse.name.lower() != "pulse.exe" or plugin.suffix.lower() != ".dll":
        parser.error("expected a Pulse executable and a test plugin DLL")
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    modes = ["cancel", "confirm", "retry"]
    if args.undo:
        modes.append("undo")
    if args.stale:
        modes.append("stale")
    if args.discard:
        modes.append("discard")
    failed = False
    for mode in modes:
        try:
            run_case(pulse, plugin, work / mode, mode)
        except (OSError, RuntimeError) as error:
            failed = True
            print(f"[FAIL] {error}")
    if failed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
