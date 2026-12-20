"""Check native batch publication and cancellation on private Windows desktops (pywin32)."""
import argparse
import json
import os
from pathlib import Path
import stat
import subprocess
import uuid


EXPECTED = {
    "report": None,
    "report/empty": None,
    "report/nested": None,
    "report/摘要.txt": "批量测试\n".encode("utf-8"),
    "report/nested/data.bin": bytes((0, 255, 10, 13, 128, 0, 65)),
    "readme.txt": b"root\r\n",
}


def read_tree(directory):
    result = {}

    def visit(path):
        info = path.lstat()
        if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise RuntimeError(f"unexpected reparse point in test output {path}")
        name = path.relative_to(directory).as_posix()
        if stat.S_ISDIR(info.st_mode):
            if path != directory:
                result[name] = None
            for child in path.iterdir():
                visit(child)
        elif name in EXPECTED and stat.S_ISREG(info.st_mode):
            result[name] = path.read_bytes()
        else:
            raise RuntimeError(f"unexpected test output {path}")

    visit(directory)
    return result


def run_case(pulse, plugin, root, mode):
    import win32con
    import win32event
    import win32process
    import win32service

    root.mkdir()
    profile, fixture, temp = root / "profile", root / "fixture", root / "temp"
    for folder in (profile, fixture, temp):
        folder.mkdir()
    manifest = root / "manifest.json"
    manifest.write_text(json.dumps({
        "apiVersion": 1, "id": "probe.file-writer", "name": "Native batch writer probe", "resources": [],
    }), encoding="utf-8")
    desktop_name = "PulseWriter_" + uuid.uuid4().hex
    (profile / desktop_name).touch(exist_ok=False)
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(profile), PULSE_TEST_WRITER_MODE=mode, PULSE_TEST_HIDDEN_SHOT="1",
               PULSE_TEST_WRITER_DESKTOP=desktop_name, PULSE_TEST_SHOT_SETTLE_MS="4000",
               TEMP=str(temp), TMP=str(temp))
    command = [pulse, "--test-instance", "--extension-manifest", manifest,
               "--extension-native", plugin, "--shot", root / "frame.png", fixture]
    desktop = win32service.CreateDesktop(desktop_name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = desktop_name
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
    worker = profile / "writer.txt"
    task = profile / "task.txt"
    worker_text = worker.read_text(encoding="utf-8") if worker.is_file() else "missing writer report"
    task_text = task.read_text(encoding="utf-8") if task.is_file() else "missing task report"
    print(f"{mode} Pulse exit={exit_code} pid={pid}\n{worker_text.strip()}\n{task_text.strip()}")
    state = 5 if mode == "cancel" else 2  # PULSE_TASK_CANCELLED / PULSE_TASK_COMPLETED
    if (exit_code or not worker_text.startswith(f"pid={pid}\nstaged-dialog={mode}\nstate={state} status=0 ")
            or task_text != f"start=0 finished={state}\n"):
        raise RuntimeError(f"{mode} did not complete with the expected confirmed stage and task state")
    expected = {} if mode == "cancel" else EXPECTED
    actual = read_tree(fixture)
    if actual != expected:
        raise RuntimeError(f"{mode} terminal output mismatch: {actual!r}")
    print(f"[PASS] {mode} matches exact directory tree and bytes, no residual stage")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True, help="new, non-existing directory for both cases")
    args = parser.parse_args()
    pulse, plugin = args.pulse.resolve(strict=True), args.plugin.resolve(strict=True)
    if pulse.name.lower() != "pulse.exe" or plugin.suffix.lower() != ".dll":
        parser.error("expected a Pulse executable and a test plugin DLL")
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    failed = False
    for mode in ("cancel", "confirm"):
        try:
            run_case(pulse, plugin, work / mode, mode)
        except (OSError, RuntimeError) as error:
            failed = True
            print(f"[FAIL] {error}")
    if failed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
