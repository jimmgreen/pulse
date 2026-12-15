"""Run the archive-hover host on a never-activated Windows desktop (pywin32)."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import uuid
import zipfile
import zlib

import win32con
import win32event
import win32process
import win32service


def fixtures(root):
    folder = root / "fixture"
    folder.mkdir(exist_ok=True)
    with zipfile.ZipFile(folder / "01-many.zip", "w") as z:
        z.writestr("branch/level/deeper/deep-leaf.txt", "nested")
        for i in range(160):
            z.writestr(f"row-{i:03}.txt", str(i))
        z.writestr("zz-last.txt", "last")
    with zipfile.ZipFile(folder / "02-second.zip", "w") as z:
        z.writestr("only-second.txt", "new file")
    with zipfile.ZipFile(folder / "03-partial.zip", "w") as z:
        for i in range(20100):
            z.writestr(f"member-{i:05}.txt", b"x")
    (root / "seven.txt").write_text("real 7z")
    subprocess.run(["tar.exe", "-acf", str(folder / "04-seven.7z"), "seven.txt"], cwd=root, check=True)
    # RAR 4 stored member; each header includes the RAR low 16 bits of CRC32.
    def header(kind, flags, body):
        h = struct.pack("<BHH", kind, flags, len(body) + 7) + body
        return struct.pack("<H", zlib.crc32(h) & 0xffff) + h
    data, name = b"real RAR", b"rar-member.txt"
    file_header = struct.pack("<IIBIIBBHI", len(data), len(data), 2, zlib.crc32(data),
                              0x58810000, 20, 0x30, len(name), 0x20) + name
    (folder / "05-rar.rar").write_bytes(b"Rar!\x1a\x07\x00" + header(0x73, 0, bytes(6)) +
                                       header(0x74, 0x8000, file_header) + data + header(0x7b, 0, b""))
    for name in ("04-seven.7z", "05-rar.rar"):
        print(name, subprocess.check_output(["tar.exe", "-tf", str(folder / name)], text=True).strip())
    return folder


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--plugin", type=Path)
    args = parser.parse_args()
    root, exe = args.out.resolve(), args.exe.resolve()
    root.mkdir(parents=True, exist_ok=False)
    fixture = fixtures(root)
    profile = root / "profile"
    profile.mkdir()
    for d in ("local", "tmp"): (root / d).mkdir()
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(profile), LOCALAPPDATA=str(root / "local"),
               TEMP=str(root / "tmp"), TMP=str(root / "tmp"))
    if args.plugin:
        cli = [sys.executable, str(Path(__file__).resolve().parents[2] / "tools/extensions/pulse_ext.py"),
               "--pulse", str(exe), "--json"]
        for cmd in (["install", str(args.plugin.resolve())], ["enable", "pulse.7zip"]):
            subprocess.run(cli + cmd + ["--store", str(profile / "extensions"), "--allow-native"],
                           env=env, check=True)
        env["PULSE_TEST_HOVER_PLUGIN"] = "1"
    command = [str(exe), "--test-instance"]
    if args.baseline:
        command += ["--shot", str(root / "baseline.png"), "--shot-hover-preview", "0"]
    else:
        env["PULSE_TEST_ARCHIVE_HOVER_REPORT"] = str(root / "report.txt")
    command.append(str(fixture))
    name = "PulseArchiveHover_" + uuid.uuid4().hex
    desk = win32service.CreateDesktop(name, 0, win32con.GENERIC_ALL, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        proc, thread, _, _ = win32process.CreateProcess(None, subprocess.list2cmdline(command), None,
            None, False, win32con.CREATE_NO_WINDOW, env, str(exe.parent), startup)
        thread.Close()
        try:
            if win32event.WaitForSingleObject(proc, 120000) != win32event.WAIT_OBJECT_0:
                win32process.TerminateProcess(proc, 124)
                raise RuntimeError("isolated probe timed out")
            code = win32process.GetExitCodeProcess(proc)
        finally:
            proc.Close()
    finally:
        desk.CloseDesktop()
    print(subprocess.list2cmdline(command), "exit:", code)
    if args.baseline:
        if not (root / "baseline.png").is_file(): raise RuntimeError("no baseline frame")
    else:
        print((root / "report.txt").read_text(encoding="utf-8", errors="replace"))
    return code


if __name__ == "__main__":
    sys.exit(main())
