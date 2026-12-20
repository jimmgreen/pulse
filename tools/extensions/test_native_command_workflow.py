"""Test native command shortcuts in a hidden Pulse instance on a private Windows desktop (pywin32)."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import uuid


def run_hidden(pulse, plugin, work):
    import win32con
    import win32event
    import win32process
    import win32service

    desktop_name = "PulseCommand_" + uuid.uuid4().hex
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_COMMAND_DESKTOP=desktop_name, PULSE_TEST_DATA_DIR=str(work / "profile"),
               PULSE_TEST_HIDDEN_SHOT="1", PULSE_TEST_SHOT_SETTLE_MS="2000",
               TEMP=str(work / "temp"), TMP=str(work / "temp"))
    args = [pulse, "--test-instance", "--extension-manifest", work / "manifest.json",
            "--extension-native", plugin, "--shot", work / "frame.png", work / "fixture"]
    desktop = win32service.CreateDesktop(desktop_name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = desktop_name
        startup.dwFlags |= win32con.STARTF_USESHOWWINDOW
        startup.wShowWindow = win32con.SW_HIDE
        process, thread, pid, _ = win32process.CreateProcess(
            str(pulse), subprocess.list2cmdline([str(arg) for arg in args]), None, None, False,
            win32con.CREATE_NO_WINDOW, env, str(work), startup)
        thread.Close()
        try:
            if win32event.WaitForSingleObject(process, 60000) != win32event.WAIT_OBJECT_0:
                win32process.TerminateProcess(process, 124)
                win32event.WaitForSingleObject(process, 5000)
                raise SystemExit(f"Test instance {pid} timed out")
            return pid, win32process.GetExitCodeProcess(process)
        finally:
            process.Close()
    finally:
        desktop.CloseDesktop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--plugin", type=Path, required=True, help="pulse_native_command_workflow_probe.dll")
    parser.add_argument("--work", type=Path, required=True, help="new directory for the profile, fixture and report")
    args = parser.parse_args()
    pulse, plugin = args.pulse.resolve(strict=True), args.plugin.resolve(strict=True)
    if pulse.name.lower() != "pulse.exe" or plugin.suffix.lower() != ".dll":
        parser.error("expected pulse.exe and a test plugin DLL")
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    fixture = work / "fixture"
    for directory in (work / "profile", work / "temp", fixture, fixture / "folder.txt"):
        directory.mkdir()
    for name in ("alpha.txt", "中文.TXT", "skip.bin"):
        (fixture / name).write_bytes(b"test\n")
    (work / "manifest.json").write_text(json.dumps({
        "apiVersion": 1, "id": "probe.command-workflow", "name": "Command workflow probe",
        "resources": ["context.read", "context.events", "files.readCurrentDirectory"],
    }), encoding="utf-8")
    pid, code = run_hidden(pulse, plugin, work)
    report = work / "profile" / "command-workflow.txt"
    text = report.read_text(encoding="utf-8") if report.is_file() else "missing probe report"
    print(f"Pulse exit={code} pid={pid}\n{text.strip()}", flush=True)
    if (code or not text.startswith(f"pid={pid}\n") or "[FAIL]" in text
            or not text.endswith("\ncalls=3\ncomplete\n")):
        raise SystemExit(f"Native command workflow failed in {work}")
    frame = work / "frame.png"
    if not frame.is_file() or not frame.stat().st_size:
        raise SystemExit(f"Missing hidden screenshot in {work}")


if __name__ == "__main__":
    main()
