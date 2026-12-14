"""End-to-end content indexing with a new fixture on *this PC's* existing SMB share.

Never mounts, creates or reconfigures a share. Fails clearly if loopback access
to the checkout's drive is unavailable. All writes use the local path.
"""
import argparse
from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import sqlite3
import struct
import time

from test_search_pack import Q, U, configure, fixtures, ipc, isolate, query, rpc, run_agent


def loopback(path):
    assert path.is_absolute() and len(path.drive) == 2 and path.drive[1] == ":"
    return Path(r"\\localhost" + "\\" + path.drive[0] + "$", *path.parts[1:])


def status(data):
    return struct.unpack_from("<5Q2I", data)


def wait_idle(p, token, count):
    deadline = time.monotonic() + 45
    while True:
        rows, skipped, errors, pending, _, flags, code = current = status(rpc(p, token, 11))
        if not pending and not (flags & 2) and rows == count:
            assert not (skipped or errors or code), current
            print("folder index ready", current, flush=True)
            return
        if time.monotonic() > deadline:
            raise TimeoutError(current)
        time.sleep(.1)


@contextmanager
def deny_read(path):
    # Sharing violation: metadata is still visible but a body read must fail.
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    create.restype = wintypes.HANDLE
    handle = create(str(path), 0x80000000, 0, None, 3, 0, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        kernel.CloseHandle(wintypes.HANDLE(handle))


def selected_index():
    return Path(os.environ["LOCALAPPDATA"]) / "Pulse/ContentIndex/folders-v1.sqlite"


def rows():
    db = selected_index()
    assert db.is_file()
    con = sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)
    try:
        return dict(con.execute("SELECT path,body FROM documents"))
    finally:
        con.close()


def main():
    ap = argparse.ArgumentParser()
    for arg in ("build", "pack", "run"):
        ap.add_argument("--" + arg, type=Path, required=True)
    args = ap.parse_args()
    run = args.run.resolve()
    run.mkdir(parents=True, exist_ok=False)
    isolate(run, args.build.resolve())
    root = run / "共享资料"
    root.mkdir()
    docs, scans = fixtures(root)
    local = run / "local"
    local.mkdir()
    (local / "here.txt").write_text("独立目录", encoding="utf-8-sig")
    (run / "sibling").mkdir()
    (run / "sibling/other.txt").write_text("非授权范围", encoding="utf-8-sig")
    remote = loopback(root)
    assert (remote / "docs/a.txt").is_file(), "Local SMB loopback unavailable"
    assert selected_index().is_relative_to(run)
    exe = args.pack.resolve() / "Pulse.Content.exe"

    def agent(check):
        run_agent(exe, "--content-instant-agent", check)

    def initial(p, t):
        assert status(rpc(p, t, 2, configure(local)))[-1] == 0
        assert not query(p, t, remote, 1, "住宿费")
        assert status(rpc(p, t, 2, configure(remote)))[-1] != 0
        for invalid in (r"\\localhost", str(remote) + r"\..\sibling", r"\\.\pipe\Pulse",
                        r"\\localhost\IPC$", r"\\localhost\PIPE$", r"\\localhost@SSL@0\share",
                        r"\\localhost@SSL\PIPE$", r"\\wsl$\distro", r"\\wsl.localhost\distro\proc\self"):
            assert status(rpc(p, t, 10, configure(invalid)))[-1] != 0, invalid
        start = status(rpc(p, t, 10, configure("\\\\?\\UNC\\" + str(remote)[2:])))
        assert not start[-1], start
        wait_idle(p, t, len(list(root.rglob("*.*"))))
        assert all(path.lower().startswith(str(remote).lower() + "\\") for path in rows())
        assert query(p, t, remote / "docs", 2, "住宿费", subscribe=True, cached=True) == ["a.txt"]
        assert query(p, t, remote / "office", 3, ipc["PHRASE"], cached=True) == ["note.docx"]
        assert "sample.Png" in query(p, t, remote / "scans", 4, "ORCHARD", cached=True)
        assert query(p, t, remote / "docs", 5, "语义:出差住宾馆怎么报账", cached=True)[:1] == ["a.txt"]
        assert not query(p, t, loopback(run), 6, "非授权范围")
        assert query(p, t, local, 7, "独立目录") == ["here.txt"]
        assert query(p, t, "", 8, "住宿费", cached=False) == ["a.txt"]
        # Production shares the local filename scope. With no local volumes
        # enabled, a global search must not start or depend on the local feed.
        nas_only = Q(64 << 20) + U(0) + U(0) + U(1) + U(0)
        assert not status(rpc(p, t, 2, nas_only))[-1]
        assert query(p, t, "", 9, "住宿费", subscribe=True, cached=True) == ["a.txt"]
        assert not status(rpc(p, t, 2, configure(local)))[-1]

    agent(initial)

    def restart(p, t):
        assert query(p, t, remote, 10, "住宿费", cached=True) == ["a.txt"]
        with deny_read(docs / "a.txt"):
            assert not query(p, t, remote / "docs", 11, "住宿费", partial=True)
        # Simulate a disappearing directory without disrupting anyone's SMB session.
        offline = root.with_name("offline")
        root.rename(offline)
        try:
            assert not query(p, t, remote, 12, "住宿费", partial=True)
            assert query(p, t, local, 13, "独立目录") == ["here.txt"]
            assert any("住宿费" in body for body in rows().values())
        finally:
            offline.rename(root)
        assert query(p, t, remote, 14, "住宿费", cached=True) == ["a.txt"]
        (docs / "a.txt").write_text("合同编号 284751", encoding="utf-8-sig")
        (docs / "b.txt").rename(docs / "renamed.txt")
        (docs / "c.txt").unlink()
        (docs / "new.txt").write_text("增量入库", encoding="utf-8-sig")
        assert not query(p, t, remote, 15, "住宿费")
        assert query(p, t, remote, 16, "增量入库") == ["new.txt"]
        assert query(p, t, remote, 17, "项目开发") == ["renamed.txt"]
        assert not query(p, t, remote, 18, "园艺工具")
        deadline = time.monotonic() + 30
        while not any("增量入库" in body for body in rows().values()):
            if time.monotonic() > deadline:
                raise TimeoutError("folder refresh")
            time.sleep(.1)
        wait_idle(p, t, len(list(root.rglob("*.*"))))
        assert query(p, t, remote, 19, "284751", cached=True) == ["a.txt"]
        assert not any("住宿费" in body or "园艺工具" in body for body in rows().values())
        assert not status(rpc(p, t, 10, Q(64 << 20) + U(0) + U(0)))[-1]
        assert not query(p, t, remote, 20, "284751")
        # The config is effective immediately. SQLite pruning is performed by
        # the writer, so inspect the database after the idle acknowledgement.
        wait_idle(p, t, 0)
        assert not rows()

    agent(restart)
    print("[PASS] SMB opt-in, local cache, OCR, semantic, restart, unreadable, reconnect, incremental and removal")


if __name__ == "__main__":
    main()
