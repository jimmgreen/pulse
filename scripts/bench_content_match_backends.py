"""Windows real task-search IPC benchmark. No GUI, cold-disk or kernel-only claims.

Protocol is predeclared in DESIGN; a fresh generation and session are used for
every search. Keep partial/failed runs instead of dropping outliers.
"""
import argparse
import ctypes
import itertools
import json
import math
import os
from pathlib import Path
import random
import subprocess
import sys
import threading
import time
import traceback
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))  # sibling with -I
import probe_content_pack_ipc as ipc

BASE = Path(__file__).resolve().parents[1] / "bench_data/content-search-rust-p2/workloads"
DESIGN = {
    "primary": ["hot", "ascii-late", "first_correct_ms", "p95"],
    "threshold": "C vs B primary reduction >=15%, paired cycle bootstrap 95% interval lower bound >0%",
    "guard": "Any key latency p95 increase >15% and >2ms with paired interval entirely slower blocks adoption",
    "sampling": "30 independent processes per backend; six permutations repeated five times; one agent at a time. "
                "New generation and session per query. Rotate order of hot scenarios per cycle identically on A,B,C. "
                "Cold from before Popen; hot from before pipe connect; end at receipt of the relevant frame. "
                "OS disk cache not flushed. Exact path/name, line and full snippet; terminal success, scanned and total. "
                "No-result first correct is undefined. Nearest-rank quantiles; 10000 paired bootstrap resamples.",
    "pilot_amendment": "Before any A/B/C comparison, P0-only pilot 20261201-213621-a25afdb6 found a truncated "
                       "snippet at exactly 4MiB+3. Preserve that identical sample under boundary and remove one "
                       "99-byte filler row for the timed 4MiB near-EOF case. Pilot DOCX 2/3 timeouts: mixed "
                       "DOCX is a separate last-cycle check; pure UTF-8/16/GB18030 control remains timed every cycle.",
}


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding="utf-8")


def append(path, value):
    with path.open("a", encoding="utf-8") as f:
        f.write(json.dumps(value, ensure_ascii=False) + "\n")


def fixtures(base):
    manifest, queries = {}, {}

    def put(scope, filename, data):
        path = base / scope / filename
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("xb") as f:
            f.write(data)
        manifest.setdefault(scope, {})[filename] = dict(bytes=len(data), sha256=ipc.digest(data))

    def case(name, scope, needle, exact, truth):
        queries[name] = dict(scope=scope, needle=needle, exact=exact, truth=truth)

    prefix = b"early record: startup signal clear\n"
    row = b"09:32:17.235 INFO worker=07 sequence=000342 job=copy record=inventory_revision_a payload committed\n"
    count = (4 << 20) // len(row)
    late_line = "audit: inventory_revision_z confirmed"
    put("boundary", "application.log", prefix + row * count + late_line.encode() + b"\n")
    case("boundary", "boundary", "inventory_revision_z", False, {"application.log": [count + 2, late_line]})
    count -= 1
    put("ascii", "application.log", prefix + row * count + late_line.encode() + b"\n")
    case("ascii-late", "ascii", "inventory_revision_z", False, {"application.log": [count + 2, late_line]})
    case("ascii-near-absent", "ascii", "inventory_revision_y", False, {})
    case("ascii-early", "ascii", "startup signal clear", False, {"application.log": [1, prefix.decode().strip()]})
    mixed = "项目日志 build 42：文件队列正在处理，下一条任务稍后提交。\n".encode()
    count = (4 << 20) // len(mixed)
    cjk_line = "归档记录：蓝色河岸证据 已核对"
    put("mixed", "mixed.log", mixed * count + cjk_line.encode() + b"\n")
    for name, exact in (("cjk-late-exact", True), ("cjk-late-fold", False)):
        case(name, "mixed", ipc.PHRASE, exact, {"mixed.log": [count + 1, cjk_line]})
    small_hits = {}
    for i in range(96):
        name = f"task-{i:03d}.txt"
        line = f"task {i}: release approved"
        hit = i in (13, 52, 90)
        put("small", name, b"task queue\n" + (b"worker idle and ready\n" * 32) +
            ((line if hit else "task pending") + "\n").encode())
        if hit:
            small_hits[name] = [34, line]
    case("many-small", "small", "release approved", False, small_hits)
    put("documents", "note.docx", ipc.docx())
    doc_hits = {"note.docx": [1, "正文 " + ipc.PHRASE + " 签收"]}
    for name, encoding in (("memo.txt", "gb18030"), ("note.md", "utf-16"), ("memo.log", "utf-8")):
        for scope in ("documents", "encodings"):
            put(scope, name, ("标题\n" + cjk_line + "\n").encode(encoding))
        doc_hits[name] = [2, cjk_line]
    case("document-encodings", "documents", ipc.PHRASE, False, doc_hits)
    case("encodings", "encodings", ipc.PHRASE, False, {k:v for k,v in doc_hits.items() if k != "note.docx"})
    return manifest, queries


def query(proc, token, generation, root, spec, files, start, cancel=False):
    Q, U, S = ipc.Q, ipc.U, ipc.wire_string
    now = lambda: round((time.perf_counter() - start) * 1000, 3)
    batches, problems, observed = [], [], []
    first = cancel_ack_ms = None
    expected = spec["truth"]
    with ipc.connect(token, proc) as pipe:
        connected = now()
        ipc.transact(pipe, 1, Q(generation) + U(0) + U(33 | (2 if spec["exact"] else 0)) +
                     Q(64 << 20) + U(0) + S(str(root)) + S(spec["needle"]) + Q(0) +
                     U(0) + U(1) + U(0) + U(0) + U(0) + S("") + U(0) + U(0) + U(1) +
                     Q(generation) + Q(512 << 20) + U(1))
        while True:
            kind, data = ipc.frame(pipe)
            ms = now()  # timestamp before Python parsing/validation
            if kind != 101:
                raise ValueError(f"unexpected search frame: {kind}")
            b = ipc.parse(data)
            batches.append(dict(ms=ms, **b))
            if b["generation"] != generation or b["trailing"]:
                problems.append("bad generation/trailing payload")
            for h in b["hits"]:
                name = h["name"]
                observed.append(name)
                if (Path(h["path"]) == root / name and name in files and
                        h["size"] == files[name]["bytes"] and expected.get(name) == [h["line"], h["snippet"]]):
                    if first is None:
                        first = ms
                else:
                    problems.append(f"wrong hit: {h!r}")
            if b["flags"] & 1:
                break
            if cancel and cancel_ack_ms is None:
                with ipc.connect(token, proc) as ctl:
                    ipc.transact(ctl, 3, Q(generation))
                    if ipc.frame(ctl)[0] != 102:
                        problems.append("bad cancellation ACK")
                cancel_ack_ms = now()
    if cancel:
        if cancel_ack_ms is None or b["error"] != 1223 or observed:
            problems.append(f"expected cancelled before a hit, got error={b['error']} hits={observed}")
    elif (sorted(observed) != sorted(expected) or b["flags"] != 1 or b["error"] != 0 or
          b["sub_error"] or b["sub_reason"] or b["scanned"] != len(files) or b["total"] != len(files)):
        problems.append(f"expected complete {sorted(expected)} and {len(files)} scanned; got {observed} / {b!r}")
    return dict(generation=generation, connected_ms=connected, first_correct_ms=first, done_ms=ms,
                cancel_ack_ms=cancel_ack_ms, problems=problems, batches=batches)


def percentile(values, q):
    return sorted(values)[math.ceil(q * len(values)) - 1]


def report(rows, out):
    summary, comparisons = [], []
    for temp, key in sorted({(r["condition"], r["key"]) for r in rows}):
        for field in ("first_correct_ms", "done_ms"):
            by_label = {}
            for label in "ABC":
                group = [r for r in rows if (r["condition"], r["key"], r["label"]) == (temp, key, label)]
                values = {r["cycle"]: r[field] for r in group if r[field] is not None}
                by_label[label] = values
                summary.append(dict(condition=temp, key=key, field=field, label=label, n=len(group),
                                    measured=len(values), failed=sum(bool(r["problems"]) for r in group),
                                    p50=percentile(values.values(), .5) if values else None,
                                    p95=percentile(values.values(), .95) if values else None))
            b, c = by_label["B"], by_label["C"]
            if b and sorted(b) == sorted(c):
                cycles = sorted(b)
                pb, pc = percentile(b.values(), .95), percentile(c.values(), .95)
                rng = random.Random(831051)
                boot = []
                for _ in range(10000):
                    take = rng.choices(cycles, k=len(cycles))
                    boot.append(100 * (1 - percentile([c[i] for i in take], .95) /
                                       percentile([b[i] for i in take], .95)))
                lower, upper = percentile(boot, .025), percentile(boot, .975)
                gain = 100 * (1 - pc / pb)
                comparisons.append(dict(condition=temp, key=key, field=field, n=len(b),
                                        B_p95=pb, C_p95=pc, gain_pct=gain, paired_ci95=[lower, upper],
                                        severe=gain < -15 and pc - pb > 2 and upper < 0))
    write_json(out / "summary.json", summary)
    write_json(out / "paired.json", comparisons)
    runs = [json.loads(line) for line in (out / "processes.jsonl").read_text(encoding="utf-8").splitlines()]
    primary = next((x for x in comparisons if [x["condition"], x["key"], x["field"], "p95"] == DESIGN["primary"]), None)
    perf_pass = bool(primary and primary["n"] >= 30 and primary["gain_pct"] >= 15 and primary["paired_ci95"][0] > 0)
    severe = [x for x in comparisons if x["condition"] != "check" and x["severe"]]
    failures = [{k:r[k] for k in ("condition", "key", "label", "cycle", "problems")} for r in rows if r["problems"]]
    bad_exits = [r for r in runs if r["exit"] or r.get("exception") or not r["shutdown_ack"]]
    complete = bool(summary) and all(x["n"] >= 30 for x in summary if x["condition"] != "check")
    write_json(out / "gate.json", dict(primary=primary, primary_speed_pass=perf_pass, full_sample=complete,
                                       severe=severe, bad_results=failures, bad_exits=bad_exits,
                                       adopt=complete and perf_pass and not (severe or failures or bad_exits)))


def execute(args, run):
    buf = ctypes.create_unicode_buffer(32768)
    if (ctypes.windll.shell32.SHGetFolderPathW(0, 28, 0, 0, buf) or
            Path(buf.value) != run / "profile/AppData/Local"):
        raise RuntimeError("known-folder redirect failed")
    packs = {k: Path(getattr(args, k)).resolve() for k in "ABC"}
    manifest, queries = fixtures(run / "corpus")
    digests = {k: {f: ipc.digest((d / f).read_bytes()) for f in ("Pulse.Content.exe", "Pulse.Document.exe")}
               for k, d in packs.items()}
    orders = list(itertools.permutations("ABC"))
    write_json(run / "manifest.json", dict(design=DESIGN, queries=queries, files=manifest, repeat=args.repeat,
               order=orders, command=sys.argv, packs={k: str(d) for k,d in packs.items()}, hashes=digests,
               known_folder=buf.value, python=sys.version))
    rows, failures = [], 0
    for i in range(args.repeat):
        for label in orders[i % 6]:
            token = uuid.uuid4().hex
            env = os.environ.copy()
            # Separate telemetry files to prevent the product's log rotation pruning prior samples.
            log = run / "timing" / f"{i:02d}-{label}"
            log.mkdir(parents=True)
            env["PULSE_CONTENT_TIMING_DIR"] = str(log)
            cmd = [str(packs[label] / "Pulse.Content.exe"), "--content-instant-agent", token, str(os.getpid())]
            start = time.perf_counter()
            proc = subprocess.Popen(cmd, creationflags=subprocess.CREATE_NO_WINDOW, cwd=run, env=env)
            watchdog = threading.Timer(90, proc.kill)
            watchdog.start()
            teardown = dict(label=label, cycle=i, pid=proc.pid, command=cmd, shutdown_ack=False, forced=False)
            try:
                keys = [k for k in queries if k not in ("boundary", "document-encodings")]
                offset = i % len(keys)
                sequence = [("cold", "ascii-late")] + [("hot", k) for k in keys[offset:] + keys[:offset]]
                if i == 0:
                    sequence.append(("check", "cancel"))
                    sequence.append(("check", "boundary"))
                if i == args.repeat - 1:
                    sequence.append(("check", "document-encodings"))
                for j, (cond, name) in enumerate(sequence):
                    spec = queries["ascii-near-absent" if name == "cancel" else name]
                    gen = 1 + i * 100 + j
                    result = query(proc, token, gen, run / "corpus" / spec["scope"], spec, manifest[spec["scope"]],
                                   start if cond == "cold" else time.perf_counter(), name == "cancel")
                    row = dict(label=label, cycle=i, pid=proc.pid, key=name, condition=cond, **result)
                    append(run / "responses.jsonl", row)
                    rows.append({k:v for k,v in row.items() if k != "batches"})
                    failures += bool(row["problems"])
                with ipc.connect(token, proc) as pipe:
                    ipc.transact(pipe, 8, b"")
                    teardown["shutdown_ack"] = ipc.frame(pipe)[0] == 102
                proc.wait(5)
            except Exception:
                teardown["exception"] = traceback.format_exc()
            finally:
                watchdog.cancel()
                if proc.poll() is None:
                    teardown["forced"] = True
                    proc.kill()
                teardown["exit"] = proc.wait()
                failures += bool(teardown["exit"] or teardown.get("exception") or not teardown["shutdown_ack"])
                append(run / "processes.jsonl", teardown)
        print(f"cycle={i+1}/{args.repeat} cumulative_failures={failures}", flush=True)
    report(rows, run)
    print(f"responses={len(rows)} failures={failures} run={run}", flush=True)
    return int(bool(failures))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for label in "ABC":
        p.add_argument("--" + label, required=True, type=Path)
    p.add_argument("--repeat", type=int, default=30)
    p.add_argument("--worker", type=Path, help=argparse.SUPPRESS)
    args = p.parse_args()
    if not 1 <= args.repeat <= 120:
        p.error("repeat must be 1..120")
    if args.worker:
        run = args.worker.resolve()
        if run.parent != BASE.resolve():
            p.error("worker must be inside isolated benchmark root")
        return execute(args, run)
    run = BASE / (time.strftime("%Y%m%d-%H%M%S-") + uuid.uuid4().hex[:8])
    env = os.environ.copy()
    for key, sub in dict(USERPROFILE="profile", LOCALAPPDATA="profile/AppData/Local", APPDATA="profile/AppData/Roaming",
                         TMP="tmp", TEMP="tmp", PULSE_TEST_DATA_DIR="test-data",
                         PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
        directory = run / sub
        directory.mkdir(exist_ok=True, parents=True)
        env[key] = str(directory)
    print("RUN", run, flush=True)
    return subprocess.call([sys.executable, "-I", __file__, *sys.argv[1:], "--worker", str(run)], env=env)


if __name__ == "__main__":
    sys.exit(main())
