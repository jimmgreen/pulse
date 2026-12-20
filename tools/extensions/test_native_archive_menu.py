"""Test packaged 7-Zip and archive-actions on a private desktop (requires pywin32 and PULSE_WITH_TEST_HOOKS)."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import time
import uuid
import zipfile

from test_native_archive_dialog import windows


def exercise(pulse, store, root, fixture, capture, env):
    import win32con
    import win32event
    import win32gui
    import win32process
    import win32service

    name = "PulseArchiveMenu_" + uuid.uuid4().hex
    desktop = win32service.CreateDesktop(name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        startup.dwFlags = win32con.STARTF_USESHOWWINDOW
        startup.wShowWindow = win32con.SW_HIDE
        command = [pulse, "--test-instance", "--extension-store", store, fixture]
        process, thread, pid, _ = win32process.CreateProcess(
            str(pulse), subprocess.list2cmdline([str(x) for x in command]), None, None, False,
            win32con.CREATE_NO_WINDOW, env, str(root), startup)
        thread.Close()
        try:
            deadline = time.monotonic() + 65
            expected = ["PulseFormDialogWindow", "PulseFolderPickerWindow"]
            pending = None
            closed = []
            while win32event.WaitForSingleObject(process, 50) == win32event.WAIT_TIMEOUT:
                if time.monotonic() > deadline:
                    raise RuntimeError("menu host timeout")
                visible = windows(desktop, pid)
                if pending is not None:
                    if pending not in visible:
                        (capture / f"closed-{len(closed)}").touch(exist_ok=False)
                        pending = None
                    continue
                for hwnd, kind in visible.items():
                    if kind not in expected:
                        continue
                    if len(closed) >= len(expected) or expected[len(closed)] != kind:
                        raise RuntimeError(f"unexpected {kind} after {closed}")
                    if win32process.GetWindowThreadProcessId(hwnd)[1] != pid:
                        raise RuntimeError("dialog owner changed")
                    print("cancel", kind, win32gui.GetWindowText(hwnd), flush=True)
                    win32gui.PostMessage(hwnd, win32con.WM_CLOSE, 0, 0)
                    pending = hwnd
                    closed.append(kind)
                    break
            code = win32process.GetExitCodeProcess(process)
        finally:
            if win32event.WaitForSingleObject(process, 0) == win32event.WAIT_TIMEOUT:
                win32process.TerminateProcess(process, 124)
                win32event.WaitForSingleObject(process, 5000)
            process.Close()
    finally:
        desktop.CloseDesktop()
    report = (capture / "report.txt").read_text(encoding="utf-8")
    print(report)
    if code or closed != expected or "Result: PASS" not in report or "[FAIL]" in report:
        raise RuntimeError(f"menu host failed, exit={code}, closed={closed}")
    for theme in ("light", "dark"):
        for page in ("root", "groups", "create", "extract"):
            data = (capture / f"{theme}-{page}.png").read_bytes()
            if not data.startswith(b"\x89PNG\r\n\x1a\n"):
                raise RuntimeError("invalid menu snapshot")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--packages", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    pulse = args.pulse.resolve()
    root = args.work.resolve()
    root.mkdir(parents=True, exist_ok=False)
    fixture, profile, temp = root / "fixture", root / "profile", root / "temp"
    store, capture = profile / "extensions", profile / "capture"
    for directory in (fixture, profile, temp):
        directory.mkdir()
    source = fixture / "fixture.zip"
    with zipfile.ZipFile(source, "x") as z:
        z.writestr("test.txt", b"unchanged")
    before = source.stat().st_ino, source.read_bytes()
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(profile), PULSE_TEST_EXTENSION_CAPTURE=str(capture),
               PULSE_TEST_NATIVE_PACKAGES="1", PULSE_TEST_NATIVE_CASE="archive-actions",
               PULSE_TEST_NATIVE_ARCHIVE_ACTIONS="1", TEMP=str(temp), TMP=str(temp),
               LOCALAPPDATA=str(profile / "local"), APPDATA=str(profile / "roaming"))

    def cli(*parts):
        command = [sys.executable, Path(__file__).with_name("pulse_ext.py"), "--pulse", pulse, "--json", *parts]
        result = subprocess.run(command, env=env, capture_output=True, timeout=60)
        if result.returncode:
            raise RuntimeError((result.stderr + result.stdout).decode("utf-8", "replace"))

    for filename, plugin in (("pulse.7zip-local.pulse-ext", "pulse.7zip"),
                             ("archive-actions.pulse-ext", "example.archive-actions")):
        cli("install", args.packages.resolve() / filename, "--store", store, "--allow-native", "--accept-capabilities")
        cli("enable", plugin, "--store", store, "--allow-native")
    exercise(pulse, store, root, fixture, capture, env)
    if list(fixture.iterdir()) != [source] or (source.stat().st_ino, source.read_bytes()) != before:
        raise RuntimeError("menu test changed the fixture")
    print("[PASS] packaged pair, 8 screenshots, fixture unchanged")


if __name__ == "__main__":
    main()
