"""Build a public-headers-only plugin and exercise an isolated Release host."""
import argparse
import base64
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import uuid
import time
import zipfile


ROOT = Path(__file__).resolve().parents[2]


def build_probe(sdk, work, env):
    native = sdk / "sdk/native"
    catalog = json.loads((native / "api-catalog.json").read_text(encoding="utf-8"))
    headers, checks = [], []
    for service in catalog["interfaces"]:
        header = native / service["header"]
        headers.append("#include <pulse/" + header.name + ">")
        text = header.read_text(encoding="utf-8")
        versions = {}
        for name, version in re.findall(r"typedef struct (Pulse\w+V([1-9]))\s*\{", text):
            if name != "PulsePreviewProviderV2":
                versions[int(version)] = name
        for version in range(1, service["version"] + 1):
            checks.append('Service<{}>("{}", {});'.format(versions[version], service["name"], version))
    (work / "service_checks.inc").write_text(
        "\n".join(headers) + "\n#define PULSE_CHECK_ALL_SERVICES " + " ".join(checks) + "\n", encoding="ascii")
    dll = work / "platform_probe.dll"
    subprocess.run(["cl", "/nologo", "/O2", "/DNDEBUG", "/LD", "/MT", "/utf-8", "/W4", "/WX",
                    "/EHsc", "/permissive-", "/std:c++20", "/DNOMINMAX", "/I" + str(work),
                    "/I" + str(native / "include"), str(ROOT / "src/bench/native_sdk/platform_probe.cpp"),
                    "/Fe:" + str(dll), "user32.lib", "oleacc.lib", "oleaut32.lib", "uuid.lib"], cwd=work, check=True, env=env, timeout=180)
    print("Probe compiled against", len(headers), "services and", len(checks), "versions", flush=True)
    return dll


def handle_workbench(process, pid, desktop):
    import win32con
    import win32event
    import win32gui
    import win32process

    from test_native_archive_dialog import windows
    handled = set()
    events = []
    deadline = time.monotonic() + 32
    while win32event.WaitForSingleObject(process, 40) == win32event.WAIT_TIMEOUT and time.monotonic() < deadline:
        for window, kind in windows(desktop, pid).items():
            if window in handled or kind not in ("PulseQuickPickDialogWindow", "PulseConfirmWindow"):
                continue
            title = win32gui.GetWindowText(window)
            print("Window", kind, title, flush=True)
            if win32process.GetWindowThreadProcessId(window)[1] != pid:
                raise RuntimeError("fixture process mismatch")
            if kind == "PulseQuickPickDialogWindow" and not events:
                if title not in ("浏览内置操作", "瀏覽內建操作", "Browse built-in actions"):
                    raise RuntimeError("unexpected quick pick")
                # Filter the plugin-provided list by stable semantic id. Only
                # accept if the filter control belongs to this private window.
                edits = []
                def collect(child, unused):
                    if win32gui.GetClassName(child).lower() == "edit":
                        edits.append(child)
                    return True
                win32gui.EnumChildWindows(window, collect, 0)
                print("Quick pick edits", len(edits), flush=True)
                if len(edits) != 1:
                    raise RuntimeError("missing search edit")
                send = ctypes.WinDLL("user32", use_last_error=True).SendMessageTimeoutW
                send.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_size_t, ctypes.c_void_p,
                                 ctypes.c_uint, ctypes.c_uint, ctypes.POINTER(ctypes.c_size_t)]
                send.restype = ctypes.c_ssize_t
                text = ctypes.create_unicode_buffer("select.all")
                verify = ctypes.create_unicode_buffer(128)
                result = ctypes.c_size_t()
                if not send(edits[0], win32con.WM_SETTEXT, 0, text, 2, 3000, ctypes.byref(result)):
                    raise RuntimeError("could not set the private fixture filter")
                if (not send(edits[0], win32con.WM_GETTEXT, len(verify), verify, 2, 3000, ctypes.byref(result))
                        or verify.value != "select.all"):
                    raise RuntimeError("filter was not applied")
                win32gui.PostMessage(window, win32con.WM_KEYDOWN, win32con.VK_RETURN, 1)
                events.append("select")
            elif kind == "PulseConfirmWindow" and title == "probe.platform" and len(events) in (1, 2):
                cancel = len(events) == 1
                win32gui.PostMessage(window, win32con.WM_KEYDOWN,
                                     win32con.VK_ESCAPE if cancel else win32con.VK_RETURN, 1)
                events.append("cancel" if cancel else "confirm")
            else:
                raise RuntimeError("unexpected modal window")
            handled.add(window)
    print("Window events", events, flush=True)
    if events != ["select", "cancel", "confirm"]:
        raise RuntimeError("missing interaction")


def handle_cards(process, pid, desktop):
    import win32con
    import win32event
    import win32gui
    import win32process

    from test_native_archive_dialog import windows
    handled = set()
    deadline = time.monotonic() + 32
    while win32event.WaitForSingleObject(process, 40) == win32event.WAIT_TIMEOUT and time.monotonic() < deadline:
        for window, kind in windows(desktop, pid).items():
            if kind != "PulseConfirmWindow" or window in handled:
                continue
            if (len(handled) >= 5 or win32process.GetWindowThreadProcessId(window)[1] != pid
                    or win32gui.GetWindowText(window) != "probe.platform"):
                raise RuntimeError("unexpected folder confirmation")
            win32gui.PostMessage(window, win32con.WM_KEYDOWN, win32con.VK_RETURN, 1)
            handled.add(window)
    return len(handled)


def run(pulse, sdk, work, packages, scale, theme, interactive, descending=False, cards=False):
    import win32con
    import win32event
    import win32process
    import win32service

    work.mkdir(parents=True, exist_ok=False)
    profile, temp, fixture = (work / name for name in ("profile", "temp", "fixture"))
    store = profile / "extensions"
    for directory in (profile, temp, fixture):
        directory.mkdir()
    files = {"alpha.txt": b"alpha", "中文.txt": b"beta"}
    if cards:
        if interactive or packages:
            raise ValueError("--folder-cards requires the standalone probe")
        (fixture / "Album").mkdir()
        files = {"alpha.txt": b"alpha", "cover.png": base64.b64decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=")}
    for leaf, data in files.items():
        (fixture / leaf).write_bytes(data)
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PULSE_")}
    name = "PulsePlatform_" + uuid.uuid4().hex
    (profile / name).touch(exist_ok=False)
    env.update(PULSE_TEST_DATA_DIR=str(profile), PULSE_PLATFORM_DESKTOP=name,
               PULSE_TEST_HIDDEN_SHOT="1", PULSE_TEST_SHOT_SETTLE_MS="4500", TEMP=str(temp),
               TMP=str(temp), LOCALAPPDATA=str(profile / "local"), APPDATA=str(profile / "roaming"))
    if interactive:
        env["PULSE_PLATFORM_INTERACTIVE"] = "1"
        env["PULSE_TEST_SHOT_SETTLE_MS"] = "11000"
    if cards:
        # The release host must read the isolated profile and never save over it.
        preferences = json.dumps({"folder_card_style": False, "list_zebra_rows": False})
        (profile / "app.json").write_text(preferences, encoding="utf-8")
        env["PULSE_PLATFORM_CARDS"] = "1"
        env["PULSE_TEST_SHOT_SETTLE_MS"] = "11000"
    if descending:
        if not interactive:
            raise ValueError("--descending requires --interactive")
        env["PULSE_PLATFORM_DESCENDING"] = "1"
        storage = profile / "extension-settings"
        storage.mkdir()
        key = b"example.workbench-customizer".hex()
        saved = storage / ("pkg-" + key + ".json")
        saved.write_text(json.dumps({"version": 1, "values": {"sort": "1", "split": "1",
                                                               "counts": "false", "click": "1"}}), encoding="utf-8")
    dll = build_probe(sdk, work, env)

    def cli(*args):
        command = [sys.executable, sdk / "tools/extensions/pulse_ext.py", "--pulse", pulse, "--json", *args]
        result = subprocess.run(command, env=env, cwd=work, capture_output=True, timeout=90)
        if result.returncode:
            raise RuntimeError((result.stderr + result.stdout).decode("utf-8", "replace")[-1800:])

    source = work / "input.json"
    manifest = work / "manifest.json"
    source.write_text(json.dumps(dict(apiVersion=1, id="probe.platform", name="SDK verification",
                                     activation="startup", resources=["context.read", "context.events",
                                     "files.readCurrentDirectory", "files.readDirectory", "operations.own"])))
    cli("native-manifest", source, "--library", dll, "--output", manifest)
    cli("install", manifest, "--store", store, "--allow-native", "--accept-capabilities")
    cli("enable", "probe.platform", "--store", store, "--allow-native")
    for package in packages:
        with zipfile.ZipFile(package) as z:
            identity = json.loads(z.read("manifest.json"))["id"]
        cli("install", package, "--store", store, "--allow-native", "--accept-capabilities")
        cli("enable", identity, "--store", store, "--allow-native")
    desktop = win32service.CreateDesktop(name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        startup.dwFlags = win32con.STARTF_USESHOWWINDOW
        startup.wShowWindow = win32con.SW_HIDE
        command = [pulse, "--test-instance", "--extension-store", store, "--shot", work / "host.png",
                   "--shot-scale", scale, *([theme] if theme else []), fixture]
        process, thread, pid, _ = win32process.CreateProcess(
            str(pulse), subprocess.list2cmdline([str(x) for x in command]), None, None, False,
            win32con.CREATE_NO_WINDOW, env, str(work), startup)
        thread.Close()
        try:
            if interactive:
                handle_workbench(process, pid, desktop)
            if cards:
                confirmations = handle_cards(process, pid, desktop)
            if win32event.WaitForSingleObject(process, 60000) == win32event.WAIT_TIMEOUT:
                win32process.TerminateProcess(process, 124)
                win32event.WaitForSingleObject(process, 5000)
                raise RuntimeError("private test process timeout")
            if win32process.GetExitCodeProcess(process) != 0:
                raise RuntimeError("private test process failed")
        finally:
            if win32event.WaitForSingleObject(process, 0) == win32event.WAIT_TIMEOUT:
                win32process.TerminateProcess(process, 124)
                win32event.WaitForSingleObject(process, 5000)
            process.Close()
    finally:
        desktop.CloseDesktop()
    report = (profile / "platform.txt").read_text(encoding="utf-8")
    print("\n".join(line for line in report.splitlines() if not line.startswith("ROW ")))
    if not report.startswith(f"PID {pid}\n") or not report.endswith("failures=0\n") or "[FAIL]" in report:
        raise RuntimeError("Release host verification failed")
    if cards and (profile / "app.json").read_text(encoding="utf-8") != preferences:
        raise RuntimeError("isolated settings were overwritten")
    if cards and confirmations != 5:
        raise RuntimeError(f"expected five folder confirmations, got {confirmations}")
    dirs = {p.name for p in fixture.iterdir() if p.is_dir()}
    if dirs != ({"Album"} if cards else set()) or (cards and any((fixture / "Album").iterdir())):
        raise RuntimeError("fixture folders changed")
    if {p.name: p.read_bytes() for p in fixture.iterdir() if p.is_file()} != files:
        raise RuntimeError("fixture changed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--sdk", type=Path, default=ROOT)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--package", type=Path, action="append", default=[])
    parser.add_argument("--scale", default="1.0")
    parser.add_argument("--dark", action="store_true")
    parser.add_argument("--folder-cards", action="store_true")
    parser.add_argument("--interactive", action="store_true")
    parser.add_argument("--descending", action="store_true", help="load saved workbench preferences from the test profile")
    args = parser.parse_args()
    run(args.pulse.resolve(), args.sdk.resolve(), args.work.resolve(), [p.resolve() for p in args.package],
        args.scale, "--dark" if args.dark else "", args.interactive, args.descending, args.folder_cards)
