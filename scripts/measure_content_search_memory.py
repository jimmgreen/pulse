"""Windows real instant-agent memory probe (no GUI, trim, disk flush, or index)."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import threading
import time
import traceback
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_content_match_backends as bench

ipc = bench.ipc
ROOT = Path(__file__).resolve().parents[1] / "bench_data/content-search-cpp-r3/memory"
K = C.WinDLL("kernel32", use_last_error=True)
P = C.WinDLL("psapi", use_last_error=True)
SIZE = C.c_size_t


def api(dll, name, result, *args):
    f = getattr(dll, name)
    f.argtypes, f.restype = args, result
    return f


def checked(value):
    if not value:
        raise C.WinError(C.get_last_error())
    return value


class Mem(C.Structure):
    _fields_ = [("size", W.DWORD), ("faults", W.DWORD)] + [
        (k, SIZE) for k in ("peak_ws", "ws", "peak_paged", "paged", "peak_nonpaged",
                            "nonpaged", "commit", "peak_commit", "private")]


class JobPids(C.Structure):
    _fields_ = [("assigned", W.DWORD), ("listed", W.DWORD), ("pids", SIZE * 64)]


class JobTotals(C.Structure):
    _fields_ = [(k, C.c_longlong) for k in ("user", "kernel", "period_user", "period_kernel")] + [
        (k, W.DWORD) for k in ("faults", "total", "active", "terminated")]


memory = api(P, "GetProcessMemoryInfo", W.BOOL, W.HANDLE, C.POINTER(Mem), W.DWORD)
new_job = api(K, "CreateJobObjectW", W.HANDLE, W.LPVOID, W.LPCWSTR)
assign = api(K, "AssignProcessToJobObject", W.BOOL, W.HANDLE, W.HANDLE)
job_info = api(K, "QueryInformationJobObject", W.BOOL, W.HANDLE, C.c_int, W.LPVOID, W.DWORD, W.LPVOID)
close = api(K, "CloseHandle", W.BOOL, W.HANDLE)
open_pid = api(K, "OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
image_name = api(K, "QueryFullProcessImageNameW", W.BOOL, W.HANDLE, W.DWORD, W.LPWSTR, W.LPDWORD)


def counters(handle):
    v = Mem()
    v.size = C.sizeof(v)
    checked(memory(handle, C.byref(v), v.size))
    return [v.ws, v.private, v.peak_ws, v.peak_commit]


def job_record(job, kind, obj):
    checked(job_info(job, kind, C.byref(obj), C.sizeof(obj), None))
    return obj


def corpus(run):
    manifest, queries = bench.fixtures(run / "seed")
    cases, files = {}, {}
    for scope, seed, q, count in (("ascii", "application.log", "ascii-near-absent", 8),
                                  ("mixed", "mixed.log", "cjk-late-fold", 8)):
        src = run / "seed" / scope / seed
        folder = run / "corpus" / scope
        folder.mkdir(parents=True)
        data = src.read_bytes()
        files[scope] = {}
        truth = {}
        for i in range(count):
            name = f"trace-{i:02}.log"
            (folder / name).write_bytes(data)
            files[scope][name] = manifest[scope][seed]
            if queries[q]["truth"]:
                truth[name] = queries[q]["truth"][seed]
        cases[scope] = dict(queries[q], truth=truth)
    return files, cases


def measure(run, folder, label, cycle, key, spec, files, idle, interval):
    token = uuid.uuid4().hex
    env = os.environ.copy()
    out = run / f"{cycle:02}-{label}-{key}"
    out.mkdir()
    env["PULSE_CONTENT_TIMING_DIR"] = str(out)
    cmd = [str(folder / "Pulse.Content.exe"), "--content-instant-agent", token, str(os.getpid())]
    job = checked(new_job(None, None))
    proc = None
    watchdog = None
    thread = None
    stopped = threading.Event()
    start = time.perf_counter()
    now = lambda: (time.perf_counter() - start) * 1000
    row = dict(label=label, cycle=cycle, key=key, command=cmd, problems=[], sample_fields=[
        "t_ms", "sum_ws", "sum_private", "content_os_peak_ws", "content_os_peak_commit", "process_count"])
    samples, helpers = [], {}
    try:
        proc = subprocess.Popen(cmd, cwd=out, env=env, creationflags=subprocess.CREATE_NO_WINDOW)
        handle = int(proc._handle)
        # No search request can arrive before assignment; agent never starts document
        # helpers without a query. A nested job tracks descendants, not same-name user PIDs.
        checked(assign(job, handle))
        watchdog = threading.Timer(60, proc.kill)
        watchdog.start()
        row["pid"] = proc.pid

        def sample():
            while not stopped.is_set():
                try:
                    pids = job_record(job, 3, JobPids())
                    if proc.pid not in pids.pids[:pids.listed]:
                        raise RuntimeError("content process left job before shutdown")
                    ws, private, peak_ws, peak_commit = counters(handle)
                    for pid in pids.pids[:pids.listed]:
                        if pid == proc.pid:
                            continue
                        if pid not in helpers:
                            h = checked(open_pid(0x0410, False, pid))
                            try:
                                path = C.create_unicode_buffer(32768)
                                length = W.DWORD(len(path))
                                checked(image_name(h, 0, path, C.byref(length)))
                                if Path(path.value) != folder / "Pulse.Document.exe":
                                    raise RuntimeError(f"unexpected child {pid}: {path.value}")
                            except BaseException:
                                close(h)
                                raise
                            helpers[pid] = h
                        m = counters(helpers[pid])
                        ws += m[0]
                        private += m[1]
                    samples.append([now(), ws, private, peak_ws, peak_commit, pids.listed])
                except Exception:
                    row["problems"].append(traceback.format_exc())
                    return
                # CPython on Windows uses a high-resolution waitable timer in
                # sleep(); Event.wait(0.002) can silently round up to ~15.6 ms.
                time.sleep(interval)

        thread = threading.Thread(target=sample)
        thread.start()
        row["begin_ms"] = now()
        result = bench.query(proc, token, cycle + 1, run / "corpus" / key,
                             spec, files, time.perf_counter())
        row["done_ms"] = now()
        row["problems"].extend(result["problems"])
        row["query"] = result
        time.sleep(idle)
        stopped.set()
        thread.join()
        totals = job_record(job, 1, JobTotals())
        row.update(job_total=totals.total, document_pids=list(helpers))
        if totals.total != 1 + len(helpers):
            row["problems"].append("job contains child process missed by sampler")
        if helpers:
            row["problems"].append("unexpected document helper on plain text")
        high = [s for s in samples if row["begin_ms"] <= s[0] <= row["done_ms"]]
        quiet = [s for s in samples if s[0] >= row["done_ms"] + 0.5 * idle * 1000]
        if len(high) < 2 or len(quiet) < 2:
            raise RuntimeError("insufficient phase samples")
        row.update(high_samples=len(high), idle_samples=len(quiet), load_ws=max(s[1] for s in high),
                   load_private=max(s[2] for s in high), os_peak_ws=counters(handle)[2],
                   os_peak_commit=counters(handle)[3], idle_ws=statistics.median(s[1] for s in quiet),
                   idle_private=statistics.median(s[2] for s in quiet),
                   interval_median_ms=statistics.median(b[0]-a[0] for a,b in zip(samples,samples[1:])),
                   interval_max_ms=max(b[0]-a[0] for a,b in zip(samples,samples[1:])))
        with ipc.connect(token, proc) as pipe:
            ipc.transact(pipe, 8, b"")
            if ipc.frame(pipe)[0] != 102:
                raise RuntimeError("shutdown ACK missing")
        proc.wait(5)
    except Exception:
        row["problems"].append(traceback.format_exc())
    finally:
        stopped.set()
        if thread:
            thread.join()
        if watchdog:
            watchdog.cancel()
        if proc:
            if proc.poll() is None:
                proc.kill()
            row["exit"] = proc.wait()
        for h in helpers.values():
            close(h)
        close(job)
        bench.write_json(out / "samples.json", samples)
        bench.write_json(out / "result.json", row)
    return row


def execute(args):
    run = args.worker.resolve()
    folder = C.create_unicode_buffer(32768)
    if (run.parent != ROOT.resolve() or C.windll.shell32.SHGetFolderPathW(0, 28, 0, 0, folder) or
            Path(folder.value) != run / "profile/AppData/Local"):
        raise RuntimeError("private known folder verification failed")
    packs = {k: getattr(args,k).resolve() for k in ("old", "new")}
    files, cases = corpus(run)
    bench.write_json(run / "design.json", dict(command=sys.argv, packs={k:str(p) for k,p in packs.items()},
        hashes={k:{n:ipc.digest((p/n).read_bytes()) for n in ("Pulse.Content.exe","Pulse.Document.exe")}
                for k,p in packs.items()}, files=files, cases=cases, idle_seconds=args.idle,
        sample_wait_ms=args.interval_ms, profile=folder.value, notes="OS peak is lifetime Content WS before shutdown; "
        "phase peak is sampled simultaneous process WS sum and may miss short peaks. WS includes shared pages; "
        "private bytes measure private commit, not private resident pages. Idle is final half of post-query pause."))
    rows = []
    for cycle in range(args.repeat):
        for key in (list(cases) if cycle % 2 == 0 else list(reversed(cases))):
            for label in (("old", "new") if cycle % 2 == 0 else ("new", "old")):
                r = measure(run, packs[label], label, cycle, key, cases[key], files[key], args.idle,
                            args.interval_ms / 1000)
                rows.append(r)
                print(cycle,key,label,"errors",len(r["problems"]),"exit",r.get("exit"), flush=True)
    bad = [r for r in rows if r["problems"] or r.get("exit") != 0]
    summary = {"errors":len(bad), "runs":len(rows), "results":[]}
    for key in cases:
        for label in packs:
            g = [r for r in rows if r["key"] == key and r["label"] == label]
            if all("os_peak_ws" in r for r in g):
                summary["results"].append(dict(key=key, label=label, n=len(g), median_bytes={
                    field:statistics.median(r[field] for r in g) for field in
                    ("load_ws", "load_private", "os_peak_ws", "os_peak_commit", "idle_ws", "idle_private")}))
    bench.write_json(run / "summary.json", summary)
    print("run",run,"problems",len(bad),flush=True)
    return int(bool(bad))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for k in ("old", "new"):
        p.add_argument("--" + k, type=Path, required=True)
    p.add_argument("--repeat", type=int, default=6)
    p.add_argument("--idle", type=float, default=1.0)
    p.add_argument("--interval-ms", type=float, default=2.0)
    p.add_argument("--worker", type=Path, help=argparse.SUPPRESS)
    args = p.parse_args()
    if not (1 <= args.repeat <= 120 and .2 <= args.idle <= 60 and 1 <= args.interval_ms <= 25):
        p.error("invalid sample schedule")
    if args.worker:
        return execute(args)
    run = ROOT / (time.strftime("%Y%m%d-%H%M%S-") + uuid.uuid4().hex[:8])
    env = os.environ.copy()
    for k, v in dict(USERPROFILE="profile", LOCALAPPDATA="profile/AppData/Local",
                     APPDATA="profile/AppData/Roaming", TEMP="tmp", TMP="tmp",
                     PULSE_TEST_DATA_DIR="test-data", PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
        (run / v).mkdir(parents=True, exist_ok=True)
        env[k] = str(run / v)
    return subprocess.call([sys.executable, "-I", __file__, *sys.argv[1:], "--worker", str(run)], env=env)


if __name__ == "__main__":
    sys.exit(main())
