"""Issue real archive requests on a private Windows desktop and cancel all three dialogs (pywin32)."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import uuid
import zipfile


def windows(desktop, pid):
    import win32gui
    import win32process

    result = {}
    callback_type = ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_ssize_t)

    @callback_type
    def collect(hwnd, unused):
        try:
            if win32process.GetWindowThreadProcessId(hwnd)[1] == pid and win32gui.IsWindowVisible(hwnd):
                result[hwnd] = win32gui.GetClassName(hwnd)
        except Exception:
            pass  # Window destroyed during enumeration.
        return 1

    # A newly created private desktop may still have no windows.
    enum = ctypes.WinDLL("user32", use_last_error=True).EnumDesktopWindows
    enum.argtypes = (ctypes.c_void_p, callback_type, ctypes.c_ssize_t)
    enum.restype = ctypes.c_int
    ctypes.set_last_error(0)
    if not enum(int(desktop), collect, 0) and ctypes.get_last_error():
        raise ctypes.WinError(ctypes.get_last_error())
    return result


def exercise(pulse, root, env, profile, store, fixture):
    import win32con
    import win32event
    import win32gui
    import win32process
    import win32service

    name = "PulseArchive_" + uuid.uuid4().hex
    (profile / name).touch(exist_ok=False)
    env["PULSE_TEST_ARCHIVE_DESKTOP"] = name
    desktop = win32service.CreateDesktop(name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        startup.dwFlags = win32con.STARTF_USESHOWWINDOW
        startup.wShowWindow = win32con.SW_HIDE
        command = [pulse, "--test-instance", "--extension-store", store, "--shot", root / "host.png", fixture]
        process, thread, pid, _ = win32process.CreateProcess(
            str(pulse), subprocess.list2cmdline([str(x) for x in command]), None, None, False,
            win32con.CREATE_NO_WINDOW, env, str(root), startup)
        thread.Close()
        try:
            closed = []
            pending = None
            expected = ["PulseFormDialogWindow", "PulseFormDialogWindow", "PulseFolderPickerWindow"]
            limit = time.monotonic() + 180
            seen = set()
            while win32event.WaitForSingleObject(process, 50) == win32event.WAIT_TIMEOUT:
                if time.monotonic() > limit:
                    raise RuntimeError(f"private host timeout, windows={seen}, closed={closed}")
                visible = windows(desktop, pid)
                seen.update(visible.values())
                if pending is not None:
                    if pending not in visible:
                        (profile / str(len(closed))).touch(exist_ok=False)
                        pending = None
                    continue
                for hwnd, kind in visible.items():
                    if kind not in expected:
                        continue
                    caption = win32gui.GetWindowText(hwnd)
                    if len(closed) >= len(expected) or kind != expected[len(closed)]:
                        raise RuntimeError(f"unexpected {kind} {caption!r} hwnd={hwnd} after {closed}")
                    if win32process.GetWindowThreadProcessId(hwnd)[1] != pid:
                        raise RuntimeError("dialog owner changed")
                    print("dialog", caption, hwnd, win32gui.GetWindowRect(hwnd), flush=True)
                    win32gui.PostMessage(hwnd, win32con.WM_CLOSE, 0, 0)
                    pending = hwnd
                    closed.append(kind)
                    print("cancel", kind, round(time.monotonic() - limit + 180, 2), flush=True)
                    break
            code = win32process.GetExitCodeProcess(process)
        finally:
            if win32event.WaitForSingleObject(process, 0) == win32event.WAIT_TIMEOUT:
                win32process.TerminateProcess(process, 124)
                win32event.WaitForSingleObject(process, 5000)
            process.Close()
    finally:
        desktop.CloseDesktop()
    report = profile / "archive.txt"
    log = report.read_text(encoding="utf-8") if report.is_file() else "missing probe report"
    print(log)
    if (code or closed != expected or not log.startswith(f"pid={pid}\n") or "[FAIL]" in log
            or not log.endswith("\ncomplete\n")):
        raise RuntimeError(f"archive UI check failed, exit={code}, windows={seen}, closed={closed}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("build", "seven", "work"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--sample", type=Path, help="Test the packaged archive-actions example via its keyboard commands")
    args = parser.parse_args()
    root = args.work.resolve()
    root.mkdir(parents=True, exist_ok=False)
    pulse = args.build.resolve() / "pulse.exe"
    profile, fixture, temp = root / "profile", root / "fixture", root / "temp"
    for path in (profile, fixture, temp):
        path.mkdir()
    archive = fixture / "fixture.zip"
    with zipfile.ZipFile(archive, "x") as out:
        out.writestr("test.txt", "unchanged")
    before = (archive.stat().st_ino, archive.read_bytes())
    store = profile / "extensions"
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(profile), PULSE_TEST_HIDDEN_SHOT="1", PULSE_TEST_SHOT_SETTLE_MS="15000",
               TEMP=str(temp), TMP=str(temp), LOCALAPPDATA=str(profile / "local"), APPDATA=str(profile / "roaming"))

    def cli(*parts):
        command = [sys.executable, Path(__file__).with_name("pulse_ext.py"), "--pulse", pulse, "--json", *parts]
        result = subprocess.run(command, env=env, capture_output=True, timeout=60)
        if result.returncode:
            raise RuntimeError((result.stderr + result.stdout).decode("utf-8", "replace"))

    def install(template, build, dll, dependencies=()):
        package = root / template["id"]
        package.mkdir()
        extra = []
        shutil.copyfile(build / dll, package / dll)
        for dep in dependencies:
            shutil.copyfile(build / dep, package / dep)
            extra.extend(["--file", package / dep])
        source, manifest = package / "input.json", package / "manifest.json"
        source.write_text(json.dumps(template, ensure_ascii=False), encoding="utf-8")
        cli("native-manifest", source, "--library", package / dll, *extra, "--output", manifest)
        cli("install", manifest, "--store", store, "--allow-native", "--accept-capabilities")
        cli("enable", template["id"], "--store", store, "--allow-native")

    provider = Path(__file__).resolve().parents[2] / "extensions/7zip/manifest.json"
    template = json.loads(provider.read_text(encoding="utf-8"))
    # Exercise an already activated provider without simulating clicks in a separate application.
    template["activation"] = "startup"
    install(template, args.seven, "pulse_7zip.dll", ("pulse_7zip_worker.exe", "7z.dll", "License.txt", "NOTICE.txt"))
    # No static commands. Scanning shortcuts must preserve the startup attachment.
    install(dict(apiVersion=1, id="probe.archive-dialog", name="Archive dialog probe", activation="startup",
                 resources=["context.read", "files.readCurrentDirectory"]),
            args.build, "pulse_native_archive_dialog_probe.dll")
    if args.sample:
        cli("install", args.sample.resolve(), "--store", store, "--allow-native", "--accept-capabilities")
        cli("enable", "example.archive-actions", "--store", store, "--allow-native")
        (profile / "use-sample").touch(exist_ok=False)
    exercise(pulse, root, env, profile, store, fixture)
    if list(fixture.iterdir()) != [archive] or (archive.stat().st_ino, archive.read_bytes()) != before:
        raise RuntimeError("cancel changed the source or left an output")
    print("[PASS] unchanged fixture identity and bytes, no output after cancellation")


if __name__ == "__main__":
    main()
