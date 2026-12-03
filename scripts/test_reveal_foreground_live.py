"""Windows / pywin32: verify external --reveal-item on a never-activated desktop.

This is an actual secondary Pulse process, not an original application's context
menu. A private desktop has no keyboard foreground: the topmost case deliberately
reports failure if Pulse remains covered, separately from activation-policy tests.
"""
import ctypes
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import uuid

import win32api
import win32con as C
import win32event
import win32gui as G
import win32process as P
import win32service


ROOT = Path(__file__).resolve().parents[1]


def launch(args, desktop, env=None, cwd=None):
    startup = P.STARTUPINFO()
    startup.lpDesktop = desktop
    process, thread, pid, _ = P.CreateProcess(
        None, subprocess.list2cmdline(list(map(str, args))), None, None, False,
        C.CREATE_NO_WINDOW, env, str(cwd or ROOT), startup)
    thread.Close()
    return process, pid


def order():
    windows = []
    G.EnumWindows(lambda hwnd, _: windows.append(hwnd), None)
    return windows


def pump():
    G.PumpWaitingMessages()
    time.sleep(.025)


def active_for(thread):
    class Info(ctypes.Structure):
        _fields_ = [('cbSize', W.DWORD), ('flags', W.DWORD),
                    *[(key, W.HWND) for key in ('active', 'focus', 'capture', 'menu', 'move', 'caret')],
                    ('rect', W.RECT)]
    info = Info()
    info.cbSize = ctypes.sizeof(info)
    if not ctypes.windll.user32.GetGUIThreadInfo(thread, ctypes.byref(info)):
        return -1
    return info.active or 0


def worker(pulse, profile, desktop, log):
    thread_desktop = win32service.GetThreadDesktop(win32api.GetCurrentThreadId())
    actual_name = ctypes.create_unicode_buffer(256)
    size = ctypes.c_ulong()
    if (not ctypes.windll.user32.GetUserObjectInformationW(
            ctypes.c_void_p(int(thread_desktop)), 2, actual_name, ctypes.sizeof(actual_name),
            ctypes.byref(size)) or actual_name.value != desktop or not desktop.startswith('PulseReveal_')):
        raise RuntimeError('worker is not on the requested private desktop')
    ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    env = dict(os.environ, PULSE_TEST_DATA_DIR=str(profile), TEMP=str(profile),
               TMP=str(profile), LOCALAPPDATA=str(profile), APPDATA=str(profile),
               PULSE_TEST_LIVE_SHELL_ENTRY='1')
    home = profile / 'home'
    home.mkdir()
    (profile / 'app.json').write_text(json.dumps(dict(
        startup_open=1, home_folder=str(home), external_open=1,
        keep_running_on_close=False, integration_enabled=False,
        take_over_explorer_windows=False, auto_check_updates=False)), encoding='utf8')
    primary, pid = launch([pulse, home], desktop, env, profile)
    owned = [primary]
    hwnd = 0

    def presented(path, timeout=12):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            pump()
            if P.GetExitCodeProcess(primary) != 259:
                raise RuntimeError(f'primary exit={P.GetExitCodeProcess(primary):#x}')
            for h in order():
                if (P.GetWindowThreadProcessId(h)[1] == pid and G.GetClassName(h) == 'PulseMainWindow'
                        and G.IsWindowVisible(h) and not G.IsIconic(h)
                        and G.GetWindowText(h).startswith(path.name + ' ')):
                    return h
        return 0

    try:
        hwnd = presented(home)
        if not hwnd:
            print([(G.GetClassName(h), G.GetWindowText(h), G.IsWindowVisible(h))
                   for h in order() if P.GetWindowThreadProcessId(h)[1] == pid],
                  file=log)
            raise RuntimeError('home not presented')
        monitor = win32api.GetMonitorInfo(win32api.MonitorFromWindow(hwnd, 2))['Monitor']
        x, y, right, bottom = monitor
        width, height = right - x, bottom - y
        failures = 0
        for name, topmost, style, inset in (
                ('fullscreen-topmost', True, C.WS_POPUP, 0),
                ('fullscreen-windowed', False, C.WS_POPUP, 0),
                ('near-fullscreen', False, C.WS_POPUP, 6),
                ('maximized', False, C.WS_OVERLAPPEDWINDOW, 0)):
            item = name + '.txt'
            folder = profile / ('downloads-' + name)
            folder.mkdir()
            (folder / '000-decoy.txt').write_text('not the reveal target', encoding='utf8')
            (folder / item).write_text(name, encoding='utf8')
            caller = G.CreateWindowEx(C.WS_EX_TOPMOST if topmost else 0, 'STATIC',
                'External reveal fixture: ' + name, style, x + inset, y + inset,
                width - 2 * inset, height - 2 * inset, 0, 0, 0, None)
            try:
                G.ShowWindow(caller, C.SW_SHOWMAXIMIZED if name == 'maximized' else C.SW_SHOW)
                G.SetWindowPos(caller, C.HWND_TOPMOST if topmost else C.HWND_TOP,
                               0, 0, 0, 0, C.SWP_NOMOVE | C.SWP_NOSIZE | C.SWP_SHOWWINDOW)
                caller_fg_request = ctypes.windll.user32.SetForegroundWindow(caller)
                for _ in range(8):
                    pump()
                before = order()
                before_above = before.index(caller) < before.index(hwnd)
                before_fg = G.GetForegroundWindow()
                caller_active = active_for(win32api.GetCurrentThreadId()) == caller
                before_rect = G.GetWindowRect(caller)
                maximized = bool(ctypes.windll.user32.IsZoomed(caller))
                actual_topmost = bool(G.GetWindowLong(caller, C.GWL_EXSTYLE) & C.WS_EX_TOPMOST)
                sender, _ = launch([pulse, '--reveal-item', folder / item], desktop, env, profile)
                owned.append(sender)
                target = presented(folder)
                sender_wait = win32event.WaitForSingleObject(sender, 5000)
                for _ in range(10):
                    pump()
                after = order()
                above = bool(target and target in after and after.index(target) < after.index(caller))
                pulse_topmost = bool(target and G.GetWindowLong(target, C.GWL_EXSTYLE) & C.WS_EX_TOPMOST)
                fg = G.GetForegroundWindow()
                target_active = bool(target and active_for(P.GetWindowThreadProcessId(target)[0]) == target)
                fg_queue_active = active_for(0)
                sender_exit = P.GetExitCodeProcess(sender)
                # A non-input desktop may never successfully Present. Read the native
                # rename editor's initial value after recording all z-order evidence.
                selected = None
                if target:
                    edit_deadline = time.monotonic() + 4
                    while time.monotonic() < edit_deadline and selected is None:
                        G.PostMessage(target, C.WM_KEYDOWN, C.VK_F2, 0)
                        for _ in range(4):
                            pump()
                        children = []
                        G.EnumChildWindows(target, lambda h, _: children.append(h), None)
                        for edit in children:
                            if G.IsWindowVisible(edit) and G.GetClassName(edit).lower() == 'edit':
                                buf = ctypes.create_unicode_buffer(512)
                                ctypes.windll.user32.SendMessageW(edit, C.WM_GETTEXT, len(buf), buf)
                                if buf.value == item:
                                    selected = buf.value
                                    G.PostMessage(edit, C.WM_KEYDOWN, C.VK_ESCAPE, 0)
                                    pump()
                                    break
                expected_rect = (x + inset, y + inset, right - inset, bottom - inset)
                setup = (before_above and (name == 'maximized' or before_rect == expected_rect)
                         and actual_topmost == topmost
                         and maximized == (name == 'maximized'))
                ok = (setup and sender_wait == 0 and sender_exit == 0 and target == hwnd and selected == item and above)
                # A diagnostic only; never counted towards the product's result above.
                target_fg_request = ctypes.windll.user32.SetForegroundWindow(target) if target else -1
                print(f'{"PASS" if ok else "FAIL"} {name} monitor={monitor} caller_rect={before_rect}'
                      f' zoomed={maximized} caller_topmost={actual_topmost}'
                      f' caller_style_ex={G.GetWindowLong(caller, C.GWL_EXSTYLE):#x} caller_fg_request={caller_fg_request}'
                      f' caller_queue_active={caller_active} pulse_queue_active={target_active} fg_queue_active={fg_queue_active}'
                      f' before_caller_above={before_above} before_fg_is_caller={before_fg == caller}'
                      f' before_fg={before_fg} selected={selected} same_window={target == hwnd}'
                      f' sender_exit={sender_exit} pulse_above={above} pulse_topmost={pulse_topmost}'
                      f' after_fg_is_pulse={bool(target and fg == target)} after_fg={fg}'
                      f' diagnostic_setforeground_pulse={target_fg_request}', file=log, flush=True)
                failures += not ok
            finally:
                G.DestroyWindow(caller)
        return int(bool(failures))
    finally:
        if hwnd and G.IsWindow(hwnd) and P.GetWindowThreadProcessId(hwnd)[1] == pid:
            G.PostMessage(hwnd, 0x8048, 0, 0)
        for proc in reversed(owned):
            if win32event.WaitForSingleObject(proc, 2000) != 0:
                win32api.TerminateProcess(proc, 3)
                win32event.WaitForSingleObject(proc, 3000)
            proc.Close()


if __name__ == '__main__':
    if len(sys.argv) == 5 and sys.argv[1] == '--worker':
        import traceback
        profile = Path(sys.argv[3])
        with (profile / 'result.txt').open('w', encoding='utf8') as log:
            try:
                code = worker(Path(sys.argv[2]), profile, sys.argv[4], log)
            except Exception:
                traceback.print_exc(file=log)
                code = 2
        sys.exit(code)
    pulse = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / 'build/pulse.exe').resolve(strict=True)
    if pulse.parent.parent != ROOT or pulse.name.lower() != 'pulse.exe':
        raise SystemExit('use a workspace build (required by the fixture-scoped IPC endpoint)')
    nonce = uuid.uuid4()
    profile = ROOT / 'bench_data' / f'shell-entry-live-reveal-{{{nonce}}}'
    profile.mkdir()
    name = 'PulseReveal_' + nonce.hex
    desktop = win32service.CreateDesktop(name, 0, C.GENERIC_ALL, None)
    try:
        proc, pid = launch([sys.executable, __file__, '--worker', pulse, profile, name], name)
        win32event.WaitForSingleObject(proc, win32event.INFINITE)
        code = P.GetExitCodeProcess(proc)
        proc.Close()
        print(profile / 'result.txt')
        print((profile / 'result.txt').read_text(encoding='utf8'), end='')
        sys.exit(code)
    finally:
        desktop.CloseDesktop()
