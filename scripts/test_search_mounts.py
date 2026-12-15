"""Exercise mounted-folder policy with private files and a real search pack.

Use the repository's test-only remote-drive marker. No mount, WSL instance or
provider credentials are needed. Never enumerate a physical drive root.
"""
import argparse
import os
from pathlib import Path
import sqlite3
import subprocess
import time

from test_nas_search import rows, selected_index, status, wait_idle, deny_read
from test_search_pack import configure, isolate, query, rpc, run_agent, S, U, Q, fixtures, ipc


def compile_policy(build, out):
    root = Path(__file__).resolve().parents[1]
    flags = ["/nologo", "/std:c++20", "/MT", "/O2", "/EHsc", "/utf-8", "/W4", "/WX", "/permissive-",
             "/DUNICODE", "/D_UNICODE", "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN", "/DNDEBUG",
             "/DWINVER=0x0603", "/D_WIN32_WINNT=0x0603", "/DNTDDI_VERSION=NTDDI_WIN10_NI",
             f"/I{build / 'generated'}"]
    subprocess.run(["cl.exe", *flags, root / "src/bench/mounted_scope_test.cpp",
                    "advapi32.lib", "user32.lib"], check=True, cwd=out)
    subprocess.run([out / "mounted_scope_test.exe"], check=True, cwd=out, timeout=20)


def selection(*folders):
    return Q(64 << 20) + U(len(folders)) + b"".join(S(str(p)) + U(0) for p in folders) + U(0)


def main():
    ap = argparse.ArgumentParser()
    for arg in ("build", "pack", "run"):
        ap.add_argument("--" + arg, type=Path, required=True)
    args = ap.parse_args()
    run = args.run.resolve()
    assert run.is_relative_to(Path(__file__).resolve().parents[1] / "bench_data")
    run.mkdir(parents=True, exist_ok=False)
    isolate(run, args.build.resolve())
    compile_policy(args.build.resolve(), run)
    assert selected_index().is_relative_to(run)
    folder, sibling = run / "挂载目录", run / "未选中"
    folder.mkdir()
    sibling.mkdir()
    fixtures(folder)
    (sibling / "other.txt").write_text("非授权范围", encoding="utf-8-sig")
    exe = args.pack.resolve() / "Pulse.Content.exe"
    marker = "PULSE_TEST_REMOTE_LIKE_DRIVES"
    assert len(run.drive) == 2
    count = len(list(folder.rglob("*.*")))

    def agent(check):
        run_agent(exe, "--content-instant-agent", check)

    def local(p, token):
        assert not status(rpc(p, token, 2, configure(sibling)))[-1]
        assert query(p, token, "", 1, "非授权范围") == ["other.txt"]

    os.environ.pop(marker, None)
    agent(local)
    os.environ[marker] = run.drive[0]

    def select(p, token):
        assert not query(p, token, "", 0x100, "非授权范围", cached=True), "old local drive permission leaked"
        assert not status(rpc(p, token, 2, selection()))[-1]
        assert not query(p, token, folder, 1, "住宿费")
        assert status(rpc(p, token, 10, configure(folder.anchor)))[-1] != 0
        assert not status(rpc(p, token, 10, configure(folder)))[-1]
        wait_idle(p, token, count)
        assert len(rows()) == count
        assert query(p, token, folder, 2, "住宿费", subscribe=True, cached=True) == ["a.txt"]
        assert query(p, token, folder / "office", 3, ipc["PHRASE"], cached=True) == ["note.docx"]
        assert not query(p, token, "", 4, "住宿费", cached=True)
        assert not query(p, token, run, 5, "住宿费", cached=True)
        assert not query(p, token, sibling, 6, "非授权范围", cached=True)
        (folder / "new.txt").write_text("静默变更仅在指定范围刷新", encoding="utf-8-sig")
        time.sleep(1.2)
        assert len(rows()) == count, "unexpected background watch"
        with sqlite3.connect(selected_index().as_uri() + "?mode=ro", uri=True) as con:
            identity, = con.execute("SELECT value FROM settings WHERE name='mount:'||?", (str(folder),)).fetchone()
            assert identity.startswith(r"\Device\Volume{")

    agent(select)

    def detached(p, token):
        # The same path now resolves to the underlying local drive. A saved
        # provider selection must not transfer its permission to that drive.
        assert not query(p, token, folder, 7, "住宿费", cached=True)
        assert not query(p, token, "", 8, "静默变更", cached=True)
        assert len(rows()) == count

    del os.environ[marker]
    agent(detached)
    os.environ[marker] = run.drive[0]

    def restart(p, token):
        assert not query(p, token, "", 9, "住宿费", cached=True)
        assert len(rows()) == count
        assert query(p, token, folder, 10, "静默变更") == ["new.txt"]
        wait_idle(p, token, count + 1)
        assert query(p, token, folder, 11, "静默变更", cached=True) == ["new.txt"]
        with deny_read(folder / "new.txt"):
            assert not query(p, token, folder, 12, "静默变更", partial=True)
        assert not status(rpc(p, token, 10, selection()))[-1]
        wait_idle(p, token, 0)
        assert not rows()
        assert not query(p, token, folder, 13, "住宿费")

    agent(restart)
    print("[PASS] explicitly scoped content, isolation, no watch, rebind, refresh, read failure and revoke")


if __name__ == "__main__":
    main()
