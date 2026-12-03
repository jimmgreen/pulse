"""Rebuild the Release Content/Document/reader test graph outside the live build.

Run with Python from an x64 VS prompt, after configuring a Release Ninja build.
Only the compile/link recipes and generated headers/resources are read from build/.
No object or library is imported from the live build. Diagnostic variants are
separate binaries and are never used for timing.
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import threading
import time
import uuid


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
OUT = ROOT / "bench_data/content-search-rust-p2/builds"
tag = os.environ.get("PULSE_MATCH_BUILD_TAG")
if tag:
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]{0,47}", tag):
        raise ValueError("PULSE_MATCH_BUILD_TAG must be a short alphanumeric run label")
    OUT = OUT.with_name("builds-" + tag)
SHARED = OUT / "shared"
KERNEL = ROOT / "tools/content_match_experiment"
CONTENT, DOC, TEST = "Pulse.Content.exe", "Pulse.Document.exe", "pulse_text_task_test.exe"
TASK = "pulse_content_task.lib"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def record(path, value):
    path.write_text(json.dumps(value, indent=2), encoding="utf-8")


def graph():
    text = (BUILD / "build.ninja").read_text("utf-8")
    out = {}
    for m in re.finditer(r"^build ([^\s:]+): (\S+) ([^\n]+)\n((?:  [^\n]+\n)*)", text, re.M):
        target, rule, inputs, spec = m.groups()
        out[target] = (rule, inputs.split(" |")[0].replace("$:", ":").split(),
                       dict(re.findall(r"^  (\w+) = (.*)$", spec, re.M)))
    return out


def run(args, cwd, log, env=None):
    args = list(map(str, args))
    with log.open("w", encoding="utf-8") as f:
        f.write(subprocess.list2cmdline(args) + "\n")
        f.flush()
        result = subprocess.run(args, cwd=cwd, env=env, stdout=f, stderr=subprocess.STDOUT)
        f.write(f"\nEXIT={result.returncode}\n")
    if result.returncode:
        raise RuntimeError(log.read_text("utf-8", errors="replace")[-3500:])


def diag_query(dest, edge_label=None):
    # The child inherits private known folders/TEMP; do not write normal Pulse state.
    import ctypes
    import runpy
    p = runpy.run_path(str(ROOT / "scripts/probe_content_pack_ipc.py"))
    buf = ctypes.create_unicode_buffer(260)
    assert not ctypes.windll.shell32.SHGetFolderPathW(0, 28, 0, 0, buf)
    assert Path(buf.value) == Path(os.environ["LOCALAPPDATA"]) and Path(buf.value).is_relative_to(dest)
    scope = (dest.parent / "edge-scope") if edge_label else dest / "ipc-scope"
    scope.mkdir(exist_ok=True)
    if edge_label:
        p["QUERIES"]["diag"] = ("inventory_revision_z", False, {"application.log": 42368})
    else:
        (scope / "hit.txt").write_bytes(b"x" * (250 * 1024) + b"\n" + b"x" * 1024 + b"real_needle\n" + b"z" * 12000)
        p["QUERIES"]["diag"] = ("real_needle", False, {"hit.txt": 2})
    token = uuid.uuid4().hex
    marker = dest / "kernel-returned.marker"
    marker.unlink(missing_ok=True)
    binary = (OUT / edge_label if edge_label else dest) / CONTENT
    proc = subprocess.Popen([binary, "--content-instant-agent", token, str(os.getpid())],
                            cwd=dest, creationflags=subprocess.CREATE_NO_WINDOW)
    timer = threading.Timer(30, proc.kill)
    timer.start()
    try:
        row = p["run_query"](proc, token, scope, 1, "diag", time.perf_counter())
        assert not row["problems"], row
        with p["connect"](token, proc) as pipe:
            p["transact"](pipe, 8, b"")
            assert p["frame"](pipe)[0] == 102
        assert proc.wait(5) == 0
        if edge_label:
            hits = [hit for batch in row["batches"] for hit in batch["hits"]]
            assert len(hits) == 1
            expected = "audit: inventory_revision_z confirmed"
            record(dest / "edge-ipc.json", dict(binary=digest(binary), row=row, expected=expected,
                   sample=digest(scope/"application.log"), full_snippet=hits[0]["snippet"]==expected, exit=proc.returncode))
            assert hits[0]["snippet"] == (expected if edge_label != "A" else expected[:-2]), hits
        else:
            record(dest / "diagnostic-ipc.json", dict(binary=digest(binary), row=row,
                                                      marker=marker.read_text("ascii"), exit=proc.returncode))
    finally:
        timer.cancel()
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--phase", choices=("all", "common", "variants"), default="all")
    p.add_argument("--guarded-only", action="store_true",
                   help="Reuse the V1 common objects and Rust archive; build B2/C2 without touching A/B/C.")
    p.add_argument("--guarded-diagnostic", action="store_true")
    p.add_argument("--edge-reader", type=Path, help="Build E from a corrected reader only; no experimental matcher.")
    p.add_argument("--edge-sample", type=Path, help="A/E real IPC regression fixture")
    p.add_argument("--edge-query", choices=("A", "E", "Final"))
    p.add_argument("--edge-container", choices=("E", "Final"), default="E")
    p.add_argument("--final-agent", type=Path, help="Combine corrected agent and reader in the default C++ pack.")
    p.add_argument("--final-ack", action="store_true")
    p.add_argument("--pack-final", action="store_true", help="Pack/verify the existing Final without relinking.")
    p.add_argument("--diag-query", choices=("B-diagnostic", "C-diagnostic", "B2-diagnostic", "C2-diagnostic"))
    a = p.parse_args()
    if a.diag_query:
        diag_query(OUT / a.diag_query)
        return
    if a.edge_query:
        diag_query(OUT / a.edge_container / ("edge-" + a.edge_query), a.edge_query)
        return
    if a.final_ack:
        import runpy
        import ctypes
        dest = OUT / "Final"
        state = dest / "edge-Final"
        buf = ctypes.create_unicode_buffer(32768)
        assert not ctypes.windll.shell32.SHGetFolderPathW(0,28,0,0,buf)
        assert Path(buf.value) == state / "profile/AppData/Local"
        check = runpy.run_path(str(OUT.parent / "ackfix/check.py"))["check"]
        rows = [check("Final", dest / CONTENT, mode, state, i) for i in range(5)
                for mode in ("normal", "late-header", "late-body", "unread", "parent-end")]
        record(dest / "ack-probe.json", dict(sha256=digest(dest / CONTENT), rows=rows))
        assert all(r["pass"] for r in rows)
        return
    if a.pack_final:
        dest = OUT / "Final"
        src = ROOT / "src/index/text_task_reader.cpp"
        agent = ROOT / "src/index/content_agent.cpp"
        assert digest(src) == digest(OUT.parent / "edgefix/private/src/index/text_task_reader.cpp")
        assert digest(agent) == digest(OUT.parent / "ackfix/content_agent.cpp")
        content_map = (dest / "Pulse.Content.map").read_text(errors="replace")
        assert "pulse_content_task:text_task_reader.cpp.obj" in content_map
        assert not any(s in content_map for s in ("pulse_rs_find", "match_experiment", "pulse_match_rust"))
        assert digest(dest / DOC) == digest(OUT / "A" / DOC)
        test = (dest / "reader-tests.log").read_text("utf-8", errors="replace")
        assert "failures=0" in test
        result = json.loads((dest / "edge-Final/edge-ipc.json").read_text("utf-8"))
        ack = json.loads((dest / "ack-probe.json").read_text("utf-8"))
        files = [dest / CONTENT, dest / DOC, dest / TEST, dest / TASK, dest / "text_task_reader.cpp.obj",
                 dest / "content_agent.cpp.obj"]
        assert digest(files[0]) == result["binary"] == ack["sha256"] and result["full_snippet"]
        record(dest / "manifest.json", dict(variant="Final", reader=digest(src), agent=digest(agent),
               reader_tests=test.count("[PASS]"), ack_passed=sum(r["pass"] for r in ack["rows"]),
               ack_total=len(ack["rows"]), sha256={f.name:digest(f) for f in files}, rust_symbols=False))
        version = (ROOT / "version.txt").read_text("utf-8").strip()
        pack = dest / ("content-pack-" + version)
        pack.mkdir(exist_ok=True)
        run([BUILD / "pulse_pack_catalog.exe", "--key", "content", "--symbol", "Content",
             "--version", version, "--channel", "windows", "--base-url",
             f"https://github.com/jimmgreen/pulse/releases/download/v{version}/",
             "--out-dir", pack, "--header", pack / "content_pack_catalog.h",
             dest / CONTENT, dest / DOC], dest, dest / "pack-generate.log")
        run(["pwsh", "-NoProfile", "-File", ROOT / "scripts/check_content_pack.ps1",
             "-PackDir", pack, "-BuildDir", dest], dest, dest / "pack-verify.log")
        return
    if a.final_agent and not a.edge_reader:
        p.error("--final-agent requires --edge-reader")
    SHARED.mkdir(parents=True, exist_ok=True)
    g = graph()
    libraries = sorted({lib for exe in (CONTENT, DOC, TEST)
                        for lib in g[exe][2]["LINK_LIBRARIES"].split() if lib in g})
    objs = {obj for target in [*libraries, CONTENT, DOC, TEST] for obj in g[target][1]}
    reader = next(x for x in g[TASK][1] if x.endswith("text_task_reader.cpp.obj"))
    shared_objs = sorted(x for x in objs if not x.endswith("text_task_reader.cpp.obj"))

    def compile_obj(key, target, source=None, more=()):
        rule, inputs, spec = g[key]
        assert spec["CONFIG"] == "Release"
        src = source or Path(inputs[0])
        flags = sum((spec.get(k, "").split() for k in ("DEFINES", "FLAGS", "INCLUDES")), [])
        target.parent.mkdir(exist_ok=True, parents=True)
        if rule.startswith("RC_COMPILER"):
            cmd = ["rc.exe", "/nologo", *flags, "/fo", target, src]
        else:
            assert rule.startswith(("CXX_COMPILER", "C_COMPILER")), rule
            cmd = ["cl.exe", "/nologo", *flags, *more, "/c", "/Fo" + str(target), src]
        run(cmd, src.parent, target.with_suffix(".log"))

    def arch(name, dest, objpaths):
        out = dest / name
        # Always create a fresh archive; no stale original reader member.
        if out.exists():
            out.unlink()
        run(["lib.exe", "/nologo", "/machine:x64", "/out:" + str(out), *objpaths],
            dest, out.with_suffix(".archive.log"))

    def link(exe, dest, reader_path=None, rustlib=None, test_override=None):
        _, inputs, spec = g[exe]
        objects = [dest / "content_agent.cpp.obj" if a.final_agent and obj.endswith("content_agent.cpp.obj") else
                   reader_path if obj.endswith("text_task_reader.cpp.obj") else
                   test_override if test_override and obj.endswith("text_task_reader_test.cpp.obj") else
                   SHARED / obj for obj in inputs]
        libs = [((dest if lib == TASK else SHARED) / lib) if lib in libraries else lib
                for lib in spec["LINK_LIBRARIES"].split()]
        if rustlib:
            libs.append(rustlib)
        name = Path(exe).stem
        run(["link.exe", "/nologo", *spec["LINK_FLAGS"].split(), "/MANIFEST:EMBED" if exe != CONTENT
             else "/MANIFEST:NO", "/map:" + str(dest / (name + ".map")), "/out:" + str(dest / exe),
             *objects, *libs], dest, dest / (name + ".link.log"))

    if (a.guarded_only or a.guarded_diagnostic or a.edge_reader) and a.phase != "variants":
        p.error("private variant builds require --phase variants")
    if a.phase != "variants":
        with concurrent.futures.ThreadPoolExecutor(max_workers=5) as pool:
            list(pool.map(lambda x: compile_obj(x, SHARED / x), shared_objs))
        for lib in libraries:
            if lib != TASK:
                arch(lib, SHARED, [SHARED / x for x in g[lib][1]])
        link(DOC, SHARED)
        items = dict(ninja_sha256=digest(BUILD / "build.ninja"), objects=[
            dict(obj=k, source=g[k][1][0], source_sha256=digest(Path(g[k][1][0])),
                 obj_sha256=digest(SHARED / k)) for k in shared_objs])
        record(SHARED / "manifest.json", items)
    if a.phase == "common":
        return

    gen = SHARED / ("candidate-v2.cpp" if a.guarded_only or a.guarded_diagnostic else "candidate.cpp")
    if not (a.guarded_diagnostic or a.edge_reader):
        run([sys.executable, "-I", KERNEL / "make_reader.py", gen], OUT, gen.with_suffix(".generate.log"))
    lib = SHARED / "pulse_match_rust.lib"
    if not (a.guarded_only or a.guarded_diagnostic or a.edge_reader):
        run(["rustc", "--edition", "2021", "--crate-type", "staticlib", "-C", "opt-level=3", "-C",
             "panic=abort", "-C", "target-feature=+crt-static", KERNEL / "kernel.rs", "-o", lib],
            SHARED, SHARED / "rust.log")
    labels = (("Final",) if a.final_agent else ("E",) if a.edge_reader else ("B2-diagnostic", "C2-diagnostic") if a.guarded_diagnostic
              else ("B2", "C2") if a.guarded_only else ("A", "B", "C", "B-diagnostic", "C-diagnostic"))
    for label in labels:
        dest = OUT / label
        dest.mkdir(exist_ok=True)
        index = 0 if a.edge_reader else "ABC".index(label[0]) + (2 if "2" in label else 0)
        src, reader_obj = gen if index else Path(g[reader][1][0]), dest / "text_task_reader.cpp.obj"
        if a.edge_reader:
            src = a.edge_reader.resolve(strict=True)
        if label.endswith("diagnostic"):
            text = gen.read_text("utf-8")
            probe = """
            static const bool seen = [] {
                HANDLE h = CreateFileW(L"kernel-returned.marker", GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;
                DWORD n = 0; const char* proof = "VARIANT returned a concrete result\\n";
                WriteFile(h, proof, (DWORD)strlen(proof), &n, nullptr); CloseHandle(h); return true;
            }(); (void)seen;
""".replace("VARIANT", label)
            if a.guarded_diagnostic:
                # Only log a real match returned BY the guarded skip loop itself,
                # not a prefix hit, miss, fallback or merely dispatch into GuardedFind.
                header = (KERNEL / "guard_v2.h").read_text("utf-8")
                marker = "const size_t result = find(h+prefix,n-prefix,p,m,fold);"
                assert header.count(marker) == 1
                header = header.replace(marker, marker + "\nif (result != miss && result != fallback) {" +
                                        probe.replace("a concrete result", "a guarded skip-table hit") + "}")
                local_guard = dest / "guard_diag.h"
                header = header.replace('"match_kernel.h"', f'"{(KERNEL / "match_kernel.h").as_posix()}"')
                local_guard.write_text("#include <windows.h>\n" + header, "utf-8")
                text = text.replace((KERNEL / "guard_v2.h").as_posix(), local_guard.as_posix())
            else:
                marker = "if (result != fallback) {"
                assert text.count(marker) == 1
                text = text.replace(marker, marker + probe)
            src = dest / "diagnostic.cpp"
            src.write_text(text, encoding="utf-8")
        compile_obj(reader, reader_obj, src, [f"/DPULSE_MATCH_VARIANT={index}", "/I" + str(ROOT / "src/index")])
        arch(TASK, dest, [reader_obj if k == reader else SHARED / k for k in g[TASK][1]])
        rust = lib if index in (2, 4) else None
        if a.final_agent:
            agent_key = next(obj for obj in g[CONTENT][1] if obj.endswith("content_agent.cpp.obj"))
            compile_obj(agent_key, dest / "content_agent.cpp.obj", a.final_agent.resolve(strict=True),
                        ["/I" + str(ROOT / "src/index")])
        link(CONTENT, dest, rustlib=rust)
        link(TEST, dest, reader_obj, rust)
        for source in (SHARED / DOC, ROOT / "third_party/pdfium/bin/pdfium.dll"):
            shutil.copyfile(source, dest / source.name)
        temp = dest / "test-tmp"
        temp.mkdir(exist_ok=True)
        # The production harness creates its own file names beneath cwd/bench_data.
        (temp / "bench_data").mkdir(exist_ok=True)
        marker = temp / "kernel-returned.marker"
        marker.unlink(missing_ok=True)
        run([dest / TEST], temp, dest / "reader-tests.log", {**os.environ, "TMP": str(temp), "TEMP": str(temp)})
        if not a.guarded_diagnostic:
            assert marker.is_file() == label.endswith("diagnostic")
        if label.endswith("diagnostic"):
            env = os.environ.copy()
            for key, sub in dict(USERPROFILE="profile", LOCALAPPDATA="profile/AppData/Local",
                    APPDATA="profile/AppData/Roaming", TEMP="test-tmp", TMP="test-tmp",
                    PULSE_TEST_DATA_DIR="data", PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
                folder = dest / sub
                folder.mkdir(parents=True, exist_ok=True)
                env[key] = str(folder)
            run([sys.executable, "-I", __file__, "--diag-query", label], dest, dest / "ipc.log", env)
        if a.edge_reader:
            if not a.edge_sample:
                p.error("--edge-reader requires --edge-sample")
            scope = dest / "edge-scope"
            scope.mkdir(exist_ok=True)
            sample = a.edge_sample.resolve(strict=True)
            shutil.copyfile(sample, scope / "application.log")
            assert digest(sample) == digest(scope / "application.log")
            key = next(obj for obj in g[TEST][1] if obj.endswith("text_task_reader_test.cpp.obj"))
            extra_test = dest / "edge-test.obj"
            compile_obj(key, extra_test, src.parents[1] / "bench/text_task_reader_test.cpp",
                        ["/I" + str(ROOT / "src/bench")])
            for ref in ("A", label):
                check = dest / ("edge-" + ref)
                check.mkdir(exist_ok=True)
                link(TEST, check, OUT / ref / reader_obj.name, test_override=extra_test)
                (check / "bench_data").mkdir(exist_ok=True)
                with (check / "chunk-end-tests.log").open("w", encoding="utf-8") as log:
                    argv = [str(check / TEST), "--chunk-end-context"]
                    print(subprocess.list2cmdline(argv), file=log, flush=True)
                    proc = subprocess.run(argv, cwd=check, stdout=log, stderr=subprocess.STDOUT)
                    print("EXIT=" + str(proc.returncode), file=log)
                    assert proc.returncode == (1 if ref == "A" else 0)
                env = os.environ.copy()
                for key, sub in dict(USERPROFILE="profile", LOCALAPPDATA="profile/AppData/Local",
                        APPDATA="profile/AppData/Roaming", TMP="tmp", TEMP="tmp", PULSE_TEST_DATA_DIR="data",
                        PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
                    folder = check / sub
                    folder.mkdir(exist_ok=True, parents=True)
                    env[key] = str(folder)
                run([sys.executable, "-I", __file__, "--edge-query", ref, "--edge-container", label],
                    check, check / "ipc.log", env)
                if ref == "Final":
                    run([sys.executable, "-I", __file__, "--final-ack"], check, check / "ack.log", env)
        test = (dest / "reader-tests.log").read_text("utf-8", errors="replace")
        assert "failures=0" in test
        content_map = (dest / "Pulse.Content.map").read_text(errors="replace")
        assert "pulse_content_task:text_task_reader.cpp.obj" in content_map
        assert ("pulse_rs_find" in content_map) == (index in (2, 4))
        record(dest / "manifest.json", dict(variant=label, kernel=digest(src), reader_tests=test.count("[PASS]"),
               sha256={f.name: digest(f) for f in (dest / CONTENT, dest / DOC, dest / TEST, dest / TASK, reader_obj)}))
        if a.final_agent:
            run([sys.executable, "-I", __file__, "--pack-final"], dest, dest / "pack-final.log")
        print(label, dest, flush=True)


if __name__ == "__main__":
    main()
