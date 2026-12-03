"""Windows Release x64 private-desktop UI trial; no installed pack or user config changes."""
import argparse
import hashlib
import itertools
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build"
OUT = ROOT / "bench_data/content-search-rust-p2/ui"
PC = r"CMakeFiles\pulse.dir\src\app\content_pack.cpp.obj"
WM = r"CMakeFiles\pulse.dir\src\bench\animation_integration_probe.cpp.obj"
APP = r"CMakeFiles\pulse.dir\src\app\app_main.cpp.obj"
ART = ROOT / "bench_data/content-search-rust-p2/builds"


def prepare(label, pack):
    p = OUT / label
    p.mkdir(parents=True, exist_ok=True)
    version = (ROOT / "version.txt").read_text().strip()
    subprocess.run([BUILD/"pulse_pack_catalog.exe", "--key", "content", "--symbol", "Content",
                    "--version", version, "--channel", "windows", "--base-url",
                    f"https://github.com/jimmgreen/pulse/releases/download/v{version}/",
                    "--out-dir", p/"catalog", "--header", p/"content_pack_catalog.h",
                    pack/"Pulse.Content.exe", pack/"Pulse.Document.exe"], check=True)
    (p / "pack-source.txt").write_text(str(pack.resolve()))
    rules = (BUILD/"build.ninja").read_text().splitlines()
    def rule(name):
        i = next(i for i,l in enumerate(rules) if l.startswith(f"build {name}: "))
        return rules[i], dict(l.strip().split(" = ",1) for l in rules[i+1:i+10] if " = " in l)
    _, a = rule(APP)
    line, ld = rule("pulse.exe")
    objs = line.partition(": ")[2].split(" |",1)[0].split()[1:]
    jobs = []
    for key, src, firstinc in [(WM, Path(__file__).with_name("window.cpp"), ""),
                               (PC, ROOT/"src/app/content_pack.cpp", f'-I"{p}" '),
                               (r"CMakeFiles\pulse.dir\src\app\app_model.cpp.obj", ROOT/"src/app/app_model.cpp", ""),
                               (r"CMakeFiles\pulse.dir\src\ui\ui_pane_list.cpp.obj", ROOT/"src/ui/ui_pane_list.cpp", "")]:
        target = p/(src.stem+".obj") if key == PC else OUT/(src.stem+".obj")
        flags = a if key==WM else rule(key)[1]
        assert objs.count(key)==1
        objs[objs.index(key)] = '"'+str(target)+'"'
        rsp = p/(src.stem+".rsp")
        rsp.write_text(f'{flags["DEFINES"]} {a["FLAGS"] if key!=PC else flags["FLAGS"]} {firstinc}{flags["INCLUDES"]} /c "{src}" /Fo"{target}" /Fd"{p/src.stem}.pdb"', encoding="utf-8")
        if key == PC or not target.exists() or target.stat().st_mtime < max(src.stat().st_mtime,(BUILD/"pulse_app_state.pch").stat().st_mtime):
            jobs.append(f'cl /nologo @"{rsp}"')
    rsp = p/"link.rsp"
    link = " ".join(objs)+" "+ld["LINK_FLAGS"].replace(" /MAP ", " ")+f' /OUT:"{p/"pulse.exe"}" '+ld["LINK_LIBRARIES"]
    # A concurrently regenerated build.ninja can reference unrelated objects not
    # yet built. Reuse a saved, previously linked list from this very UI experiment.
    frozen = os.environ.get("PULSE_MATCH_UI_LINK_TEMPLATE")
    if frozen:
        template = Path(frozen).resolve()
        if not template.is_relative_to(OUT.resolve()): raise ValueError("template outside experiment")
        link = template.read_text().replace(str(template.parent/"content_pack.obj"),str(p/"content_pack.obj")).replace(str(template.parent/"pulse.exe"),str(p/"pulse.exe"))
        assert str(p/"pulse.exe") in link and str(p/"content_pack.obj") in link
    rsp.write_text(link, encoding="utf-8")
    jobs.append(f'link /nologo @"{rsp}"')
    batch = p/"private-build.cmd"
    batch.write_text(f'@echo off\ncall "{ROOT/"scripts/vcvars.bat"}"\nif errorlevel 1 exit /b 1\n'+
                     "\nif errorlevel 1 exit /b 1\n".join(jobs)+"\nexit /b %errorlevel%\n")
    with (p/"build.log").open("wb") as log:
        subprocess.run(["cmd", "/d", "/c", str(batch)], cwd=BUILD, stdout=log, stderr=subprocess.STDOUT, check=True)
    shutil.copyfile(BUILD/"lumatext.dll", p/"lumatext.dll")


def run(label, runroot, block):
    p = OUT/label
    pack = Path((p/"pack-source.txt").read_text())
    base = runroot/f"{block}-{label}"
    dirs = {n:base/n for n in ("files","local","profile","roaming","temp")}
    for d in dirs.values():
        d.mkdir(parents=True)
    meta = json.loads((p/"catalog/content-pack-assets.json").read_text())
    version = meta["version"]
    target = dirs["local"]/"Pulse/packs/content"
    (target/version).mkdir(parents=True)
    for e in meta["files"]:
        path = pack/e["name"]
        assert hashlib.sha256(path.read_bytes()).hexdigest() == e["sha256"]
        shutil.copyfile(path, target/version/e["name"])
    (target/"installed.json").write_text(json.dumps(dict(dir=version, version=version)))
    body = (b"The team reviewed the ordinary account notes.".ljust(63,b" ")+b"\n") * 16384
    for name in ["report","other1","other2","other3"]:
        suffix = "".join(f"Memo: ReportMarkerQX{i}.\n" for i in range(6)).encode() if name=="report" else b""
        (dirs["files"]/f"{name}.txt").write_bytes(b"\xef\xbb\xbf"+body+suffix)
    env = dict(os.environ, LOCALAPPDATA=str(dirs["local"]), APPDATA=str(dirs["roaming"]),
               USERPROFILE=str(dirs["profile"]), TEMP=str(dirs["temp"]), TMP=str(dirs["temp"]),
               PULSE_TEST_DATA_DIR=str(dirs["profile"]), PULSE_TEST_ANIMATION_INTEGRATION="1",
               PULSE_TEST_ISOLATED_DESKTOP="PulseAnimationCloseout-"+str(time.time_ns()),
               PULSE_TEST_WINDOW_MANAGEMENT=str(base/"window.log"))
    info = subprocess.STARTUPINFO()
    info.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    info.wShowWindow = 0
    proc = subprocess.run([p/"pulse.exe","--test-instance"], env=env, cwd=base, timeout=120, startupinfo=info)
    (base/"process-exit.txt").write_text(str(proc.returncode))
    lines=(base/"window.log").read_text().splitlines() if (base/"window.log").exists() else []
    ok = proc.returncode == 0 and "result 0" in lines
    samples = [l.split() for l in lines if l.startswith("sample ")]
    return ([dict(pack=label,block=block,query=int(i),row_ms=float(r),render_ms=float(f)) for _,i,r,f in samples],
            None if ok and len(samples)==6 else dict(pack=label,block=block,exit=proc.returncode,messages=lines))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("build","pilot","measure"))
    parser.add_argument("labels", nargs="*")
    parser.add_argument("--pack", type=Path)
    args = parser.parse_args()
    if args.action=="build":
        for label in args.labels:
            prepare(label, args.pack.resolve() if args.pack else ART/label)
    else:
        root = OUT/("run-"+uuid.uuid4().hex[:10])
        root.mkdir(parents=True)
        if args.action=="measure" and (len(args.labels) not in (2, 3) or len(set(args.labels)) != len(args.labels)):
            parser.error("measurement requires two or three distinct prebuilt pack labels")
        order=[args.labels] if args.action=="pilot" else list(itertools.permutations(args.labels))
        if args.action=="measure" and len(args.labels)==2:
            order *= 3  # six alternating blocks, 30 repeated queries per arm
        rows, failures = [], []
        for b, ls in enumerate(order):
            for label in ls:
                try:
                    measured, failure = run(label, root, b)
                except (subprocess.TimeoutExpired, OSError) as error:
                    measured, failure = [], dict(pack=label,block=b,message=str(error))
                rows.extend(measured)
                if failure: failures.append(failure)
                (root/"samples.json").write_text(json.dumps(rows,indent=1))
                (root/"failures.json").write_text(json.dumps(failures,indent=1))
        for label in sorted(set(r["pack"] for r in rows)):
            for cond in ["first","repeat"]:
                v=sorted(r["render_ms"] for r in rows if r["pack"]==label and (r["query"]==0)==(cond=="first"))
                if v:
                    print(label,cond,len(v),"p50,p95",*[v[math.ceil(len(v)*q)-1] for q in (.5,.95)])
        print("evidence",root)
        raise SystemExit(int(bool(failures)))
