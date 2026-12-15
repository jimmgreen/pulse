"""Windows: query the same real, isolated FTS database with fresh pack observers."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import runpy
import statistics
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "bench_data/content-search-cpp-r3/cached"
ipc = runpy.run_path(str(ROOT/"scripts/probe_content_pack_ipc.py"))
Q,U,S = (ipc[k] for k in ("Q","U","wire_string"))
connect, send, frame, parse = (ipc[k] for k in ("connect","transact","frame","parse"))
MARK = "季度核验标记"
BODY = { "a-large.txt": 16<<20, "b-short.txt": 128, "c-mid.txt": 96<<10,
         "d-large.txt": 16<<20, "e-short.txt": 256}


class Memory(C.Structure):
    _fields_ = [('cb',W.DWORD),('faults',W.DWORD)] + [(n,C.c_size_t) for n in
        ('peak_ws','ws','peak_pp','pp','peak_np','np','commit','peak_commit','private')]


def memory(proc):
    c = Memory(); c.cb = C.sizeof(c)
    if not C.windll.psapi.GetProcessMemoryInfo(W.HANDLE(int(proc._handle)),C.byref(c),c.cb):
        raise C.WinError()
    return dict(ws=c.ws,peak_ws=c.peak_ws,private=c.private,peak_commit=c.peak_commit)


def rpc(proc,token,kind,data=b''):
    with connect(token,proc) as pipe:
        send(pipe,kind,data)
        t,r=frame(pipe)
        if t!=102: raise ValueError(t)
        return r


def run_agent(exe, mode, action):
    tok=uuid.uuid4().hex
    p=subprocess.Popen([str(exe),mode,tok,str(os.getpid())],creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        return action(p,tok)
    finally:
        try:
            rpc(p,tok,8)
            if p.wait(5): raise RuntimeError("nonzero host exit")
        finally:
            if p.poll() is None:
                p.kill(); p.wait()


def search(p,t,folder,term,descending=False,cancel=False,limit=0):
    payload=(Q(710)+U(0)+U(1)+Q(64<<20)+U(limit)+S(str(folder))+S(term)+
             Q(0)+U(0)+U(0)+U(0)+U(0)+U(0)+S("")+U(1)+U(int(descending)))
    start=time.perf_counter()
    hits=[]; first=None; did_cancel=False
    with connect(t,p) as f:
        send(f,1,payload)
        while True:
            kind,data=frame(f)
            if kind!=101: raise RuntimeError(kind)
            packet=parse(data)
            if packet["generation"]!=710: raise RuntimeError("wrong generation")
            for hit in packet["hits"]:
                if first is None: first=(time.perf_counter()-start)*1000
                hits.append([hit["name"],hit["line"],hit["snippet"]])
            if packet["flags"]&1: break
            if cancel and hits and not did_cancel:
                rpc(p,t,3,Q(710)); did_cancel=True
    return dict(first_ms=first,done_ms=(time.perf_counter()-start)*1000, hits=hits,
                error=packet["error"], scanned=packet["scanned"], flags=packet["flags"])


def worker(a):
    base=a.run
    known=C.create_unicode_buffer(32768)
    if C.windll.shell32.SHGetFolderPathW(0,28,0,0,known) or Path(known.value)!=base/"profile/AppData/Local":
        raise RuntimeError("known-folder isolation unavailable")
    files=base/"files"
    files.mkdir(exist_ok=True)
    def line(name): return f"{name}: {MARK} complete"
    if not (base/"prepared.json").exists():
        if list(files.iterdir()): raise RuntimeError("test directory not empty; create a new run")
        for name,n in BODY.items():
            with (files/name).open("xb") as f:
                f.write((b'x'*63+b'\n')*(n//64)); f.write((line(name)+"\n").encode())
        def prepare(p,t):
            status=rpc(p,t,2,Q(64<<20)+U(1)+S(str(files))+U(0)+U(0))
            until=time.monotonic()+90
            while time.monotonic()<until:
                import struct
                indexed,skipped,errors,pending,_,flags,error=struct.unpack_from("<5Q2I",status)
                if indexed==len(BODY) and not (errors or skipped or pending or error or flags&2): return
                time.sleep(.15); status=rpc(p,t,4)
            raise RuntimeError((indexed,skipped,errors,pending,flags,error))
        run_agent(a.A/"Pulse.Content.exe","--content-index-agent",prepare)
        (base/"prepared.json").write_text(json.dumps(BODY))
    out=base/("measure-"+uuid.uuid4().hex[:8]);out.mkdir()
    log=out/"samples.jsonl"; print(out,flush=True)
    for i in range(a.repeat):
        packs=[("A",a.A),("B",a.B)] if a.B else [("A",a.A)]
        for label,pack in packs[::1 if i%2==0 else -1]:
            def trial(p,t):
                tomb=rpc(p,t,4); del tomb
                before=memory(p)
                r=search(p,t,files,MARK, i%2==1)
                if r["hits"]!=[[name,BODY[name]//64+1,line(name)] for name in sorted(BODY,reverse=i%2==1)] or r["error"] or r["flags"]!=1:
                    raise RuntimeError(r)
                after=memory(p)
                if i==0:
                    empty=search(p,t,files,"无此季度词组")
                    if empty["hits"] or empty["error"]: raise RuntimeError(empty)
                    bounded=search(p,t,files,MARK,limit=2)
                    if bounded["hits"]!=r["hits"][:2] or bounded["flags"]!=3 or bounded["error"]:
                        raise RuntimeError(bounded)
                    cancelled=search(p,t,files,MARK,cancel=True)
                    if cancelled["error"]!=1223: raise RuntimeError(cancelled)
                return dict(**r,label=label,cycle=i,before=before,after=after)
            result=run_agent(pack/"Pulse.Content.exe","--content-index-observer",trial)
            with log.open("a",encoding="utf8") as f:f.write(json.dumps(result,ensure_ascii=False)+"\n")
    rows=[json.loads(x) for x in log.read_text("utf8").splitlines()]
    for label in sorted({r["label"] for r in rows}):
        group=[r for r in rows if r["label"]==label]
        print(label,"n=",len(group),"p50_peak_WS_MiB=",statistics.median(r["after"]["peak_ws"]/2**20 for r in group),
              "p50_peak_commit_MiB=",statistics.median(r["after"]["peak_commit"]/2**20 for r in group),
              "p50_done_ms=",round(statistics.median(r["done_ms"] for r in group),2))


if __name__=="__main__":
    ap=argparse.ArgumentParser()
    ap.add_argument("--A",type=Path,required=True);ap.add_argument("--B",type=Path)
    ap.add_argument("--repeat",type=int,default=8);ap.add_argument("--run",type=Path,required=True)
    ap.add_argument("--worker",action="store_true")
    a=ap.parse_args();a.run=a.run.resolve();a.A=a.A.resolve();a.B=a.B.resolve() if a.B else None
    if not a.run.is_relative_to(OUT) or a.run==OUT: raise ValueError("use a dedicated directory under "+str(OUT))
    if a.worker: worker(a)
    else:
        env=os.environ.copy()
        for k,sub in dict(USERPROFILE="profile",APPDATA="profile/AppData/Roaming",LOCALAPPDATA="profile/AppData/Local",
                          TMP="tmp",TEMP="tmp",PULSE_TEST_DATA_DIR="settings",PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
            d=a.run/sub;d.mkdir(parents=True,exist_ok=True);env[k]=str(d)
        raise SystemExit(subprocess.call([sys.executable,"-I",__file__,*sys.argv[1:],"--worker"],env=env))
