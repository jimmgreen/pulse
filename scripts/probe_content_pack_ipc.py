"""Windows only; measure real private-pipe query responses, not GUI or disk coldness."""
import argparse
import ctypes as C
import hashlib
import io
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import threading
import time
import uuid
import zipfile

BASE = Path(__file__).resolve().parents[1] / "bench_data" / "content-search-pack-p0"
MAGIC = 0x43535051
PHRASE = "蓝色河岸证据"
WHOLE = "季度报告"
MARK = "ENDMARK"
PRIMARY = {"alpha.txt": 2, "beta.md": 2, "gamma.log": 2,
           "delta.cpp": 3, "epsilon.txt": 1, "note.docx": None}
QUERIES = {
    "phrase": (PHRASE, False, PRIMARY),
    "text": (PHRASE, False, {k:v for k,v in PRIMARY.items() if k != "note.docx"}),
    "locked": (PHRASE, False, {}),
    "corrupt": (PHRASE, False, {}),
    "word": (WHOLE, True, {"title.txt": 1}),
    "snippet": (MARK, False, {"long.txt": 1}),
    "absent": ("missing_unique_881", False, {}),
    "limit_mixed": (PHRASE, False, {"exact.txt": 1, "exact.docx": None}),
    "limit_zero_hits": ("only_above_limit_781", False, {}),
    "limit_filtered": (PHRASE, False, {"exact.txt": 1, "exact.docx": None}),
}
U = lambda n: struct.pack("<I", n)
Q = lambda n: struct.pack("<Q", n)


def wire_string(s):
    b = s.encode("utf-16-le")
    return U(len(b)//2) + b


def digest(b):
    return hashlib.sha256(b).hexdigest()


def docx():
    output = io.BytesIO()
    parts = {
        "[Content_Types].xml": '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/></Types>',
        "_rels/.rels": '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>',
        "word/document.xml": '<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body><w:p><w:r><w:t>正文 '+PHRASE+' 签收</w:t></w:r></w:p></w:body></w:document>',
    }
    with zipfile.ZipFile(output, "w") as z:
        for name, xml in parts.items():
            zi = zipfile.ZipInfo(name, (2020, 1, 1, 0, 0, 0))
            z.writestr(zi, xml.encode(), compress_type=zipfile.ZIP_DEFLATED)
    return output.getvalue()


def corpus():
    root = BASE / "corpus-v1"
    root.mkdir(exist_ok=True)
    content = {
        "alpha.txt": ("header\r\ntext "+PHRASE+" after\r\n").encode(),
        "beta.md": ("# title\n"+PHRASE+"\n").encode("utf-16"),
        "gamma.log": ("logs\n"+PHRASE+"\n").encode("gb18030"),
        "delta.cpp": ("// header\n// another\n// "+PHRASE+" suffix").encode(),
        "epsilon.txt": (b"x"*65533) + PHRASE.encode() + b" end",
        "note.docx": docx(), "broken.docx": b"not a zip archive",
        "locked.txt": PHRASE.encode(), "ordinary.txt": b"no marker",
        (PHRASE+".txt"): b"name-only negative control",
        "title.txt": ("标题：《"+WHOLE+"》，已归档").encode(),
        "compound.txt": (WHOLE+"书").encode(),
        "long.txt": ("x"*320 + MARK + "\nNEXT_LINE_PRIVATE").encode(),
    }
    for name, data in content.items():
        file = root/name
        if file.exists():
            if file.read_bytes() != data:
                raise ValueError(f"fixture drift: {file}")
        else:
            with file.open("xb") as out:
                out.write(data)
    if set(content) != {f.name for f in root.iterdir()}:
        raise ValueError("unexpected corpus files")
    return root, {name: digest(data) for name,data in content.items()}


def transact(pipe, type_, payload):
    pipe.write(struct.pack("<4I", MAGIC, type_, 0, len(payload)) + payload)


def read_n(stream, n):
    chunks = bytearray()
    while len(chunks) < n:
        data = stream.read(n-len(chunks))
        if not data:
            raise EOFError(f"short pipe read: needed {n}, got {len(chunks)}")
        chunks.extend(data)
    return bytes(chunks)


def frame(pipe):
    magic, kind, _, n = struct.unpack("<4I", read_n(pipe, 16))
    if magic != MAGIC or n > 8 << 20:
        raise ValueError("invalid response header")
    return kind, read_n(pipe,n)


def parse(data):
    s = io.BytesIO(data)
    def unpack(fmt):
        st = struct.Struct("<"+fmt)
        return st.unpack(read_n(s,st.size))
    def string():
        n, = unpack("I")
        return read_n(s,2*n).decode("utf-16-le")
    g, scanned, bytes_, flags, error, phase, total = unpack("QQQIIIQ")
    root = string()
    n, = unpack("I")
    hits = []
    for _ in range(n):
        path,name,snippet = string(),string(),string()
        size, mtime, line, group = unpack("QQII")
        hits.append(dict(path=path,name=name,snippet=snippet,size=size,mtime=mtime,line=line,group=group))
    rev, = unpack("Q")
    ids, = unpack("I")
    if ids != n:
        raise ValueError("bad identity count")
    for hit in hits:
        hit["file_id"], = unpack("Q")
    sub_error, sub_reason = unpack("II") if s.tell() < len(data) else (None,None)
    skipped_oversize, = unpack("Q") if s.tell() < len(data) else (0,)
    return dict(generation=g,scanned=scanned,bytes=bytes_,flags=flags,error=error,phase=phase,total=total,
                skipped_oversize=skipped_oversize,
                root=root,hits=hits,revision=rev,sub_error=sub_error,sub_reason=sub_reason,
                trailing=s.read().hex())


def connect(token,proc):
    path = r"\\.\pipe\PulseContentSearch." + token
    end = time.monotonic()+8
    while time.monotonic() < end:
        if proc.poll() is not None:
            raise ValueError(f"agent exited {proc.returncode}")
        try:
            return os.fdopen(os.open(path,os.O_RDWR|os.O_BINARY),"r+b",buffering=0)
        except OSError:
            time.sleep(.003)
    raise TimeoutError("agent did not create pipe")


def run_query(proc,token,root,generation,key,start,limits=None):
    needle,whole,expected = QUERIES[key]
    maximum_text, maximum_document = limits or (64<<20,512<<20)
    filename_filter = "exact" if key == "limit_filtered" else ""
    now = lambda: round((time.perf_counter()-start)*1000,3)
    with connect(token,proc) as pipe:
        connected = now()
        payload = (Q(generation)+U(0)+U(1|32|(8 if whole else 0))+Q(maximum_text)+U(0)+wire_string(str(root))+
                   wire_string(needle)+Q(0)+U(0)+U(1)+U(0)+U(0)+U(0)+wire_string(filename_filter)+U(0)+U(0)+U(1)+
                   Q(generation)+Q(maximum_document)+U(1))
        transact(pipe,1,payload)
        batches = []
        results = []
        first = None
        while True:
            kind,data = frame(pipe)
            if kind != 101:
                raise ValueError(kind)
            b = parse(data)
            ms = now()
            batches.append(dict(ms=ms,**b))
            if b["generation"] != generation:
                raise ValueError("generation mismatch")
            for hit in b["hits"]:
                results.append(hit)
                if Path(hit["path"]).parent != root:
                    raise ValueError("outside requested root")
                if hit["name"] in expected and needle in hit["snippet"] and first is None:
                    first = ms
            if b["flags"] & 1:
                break
    names = [h["name"] for h in results]
    problems = []
    if sorted(names) != sorted(expected):
        problems.append(f"expected {sorted(expected)}; got {sorted(names)}")
    for hit in results:
        if hit["name"] not in expected:
            continue
        if needle not in hit["snippet"]:
            problems.append(f"needle missing in snippet: {hit['name']}")
        if key == "snippet" and ("\n" in hit["snippet"] or "NEXT_LINE_PRIVATE" in hit["snippet"]):
            problems.append("snippet includes adjacent line")
        if expected[hit["name"]] is not None and expected[hit["name"]] != hit["line"]:
            problems.append(f"{hit['name']}: line {hit['line']} != {expected[hit['name']]}")
    expected_errors = {"phrase": {11,32}, "locked": {32}, "corrupt": {11}}.get(key,{0})
    if b["error"] not in expected_errors or b["flags"] & 2:
        problems.append(f"unexpected terminal state: error={b['error']} flags={b['flags']}")
    if limits:
        expected_skipped = 0 if key == "limit_filtered" else 2
        if b["skipped_oversize"] != expected_skipped or b["trailing"]:
            problems.append(f"expected {expected_skipped} skipped, got {b['skipped_oversize']}")
        if expected_skipped and (b["scanned"], b["total"]) != (2,4):
            problems.append(f"oversize counted as scanned: {b['scanned']}/{b['total']}")
    return dict(key=key,generation=generation,pid=proc.pid,connected_ms=connected,
                first_correct_snippet_ms=first,done_ms=ms,problems=problems,batches=batches)


def execute(args,run):
    local = Path(os.environ["LOCALAPPDATA"])
    buf = C.create_unicode_buffer(260)
    if C.windll.shell32.SHGetFolderPathW(0,28,0,0,buf) or Path(buf.value) != local or not local.is_relative_to(run):
        raise RuntimeError("shell known folder isolation check failed")
    root,manifest = corpus()
    pack = Path(args.pack).resolve()
    content,document = pack/"Pulse.Content.exe", pack/"Pulse.Document.exe"
    info = dict(command=sys.argv,content=str(content),document=str(document),
                pack_sha256={p.name:digest(p.read_bytes()) for p in (content,document)},
                corpus=manifest,truth={k:q[2] for k,q in QUERIES.items()},known_folder=str(local))
    (run/"manifest.json").write_text(json.dumps(info,ensure_ascii=False,indent=2),"utf-8")
    scopes = {"phrase": root}
    for name,files in {"text":[k for k in manifest if not k.endswith(".docx") and k!="locked.txt"],
                       "locked":["locked.txt"], "corrupt":["broken.docx"]}.items():
        dest = BASE/"scopes-v1"/name
        dest.mkdir(exist_ok=True,parents=True)
        for f in files:
            if not (dest/f).exists():
                try:
                    os.link(root/f,dest/f)
                except FileExistsError:
                    pass
            if not os.path.samefile(root/f,dest/f):
                raise ValueError("scope fixture drift")
        if set(files) != {f.name for f in dest.iterdir()}:
            raise ValueError("unexpected scope files")
        scopes[name] = dest
    scopes.update({k:scopes["text"] for k in ("word","snippet","absent")})
    limits = None
    if args.mode == "limits":
        size_root = run/"limits"
        size_root.mkdir()
        plain = PHRASE.encode().ljust(96,b" ")
        document_bytes = docx()
        skipped_text = b"only_above_limit_781".ljust(len(plain)+1,b" ")
        for leaf,data in {"exact.txt":plain,"exact.docx":document_bytes,
                          "oversize.txt":skipped_text,"oversize.docx":document_bytes+b" "}.items():
            (size_root/leaf).write_bytes(data)
        limits = len(plain),len(document_bytes)
        scopes.update({k:size_root for k in ("limit_mixed","limit_zero_hits","limit_filtered")})
    kernel = C.windll.kernel32
    kernel.CreateFileW.restype = C.c_void_p
    lock = kernel.CreateFileW(str(root/"locked.txt"),0x80000000,0,None,3,0,None)
    if lock in (None,C.c_void_p(-1).value):
        raise RuntimeError("could not acquire exclusive fixture lock")
    results = []
    shutdown_timeouts = 0
    try:
        with (run/"responses.jsonl").open("x",encoding="utf-8") as out:
            for i in range(args.repeat):
                token = uuid.uuid4().hex
                started = time.perf_counter()
                proc = subprocess.Popen([str(content),"--content-instant-agent",token,str(os.getpid())],
                                        creationflags=subprocess.CREATE_NO_WINDOW,cwd=run)
                watchdog = threading.Timer(90,proc.kill)
                watchdog.start()
                try:
                    keys = {"coverage":["phrase","phrase","locked","corrupt"],
                            "text":["text","text","word","snippet","absent"],
                            "limits":["limit_mixed","limit_zero_hits","limit_filtered"]}[args.mode]
                    for j,key in enumerate(keys):
                        row = run_query(proc,token,scopes[key],100*i+j+1,key,started if j==0 else time.perf_counter(),limits)
                        row.update(cycle=i,condition="process-cold" if j==0 else "same-process")
                        out.write(json.dumps(row,ensure_ascii=False)+"\n")
                        out.flush()
                        results.append(row)
                    with connect(token,proc) as pipe:
                        transact(pipe,8,b"")
                        kind,_ = frame(pipe)
                        if kind != 102:
                            raise ValueError("unexpected shutdown response")
                    try:
                        if proc.wait(5):
                            raise RuntimeError(f"agent exit {proc.returncode}")
                    except subprocess.TimeoutExpired:
                        shutdown_timeouts += 1
                        with (run/"teardown-errors.jsonl").open("a",encoding="utf-8") as errors:
                            errors.write(json.dumps(dict(pid=proc.pid,cycle=i,reason="shutdown ACK received, no exit within 5s; killed own child"))+chr(10))
                finally:
                    watchdog.cancel()
                    if proc.poll() is None:
                        proc.kill()
                    proc.wait()
    finally:
        kernel.CloseHandle(C.c_void_p(lock))
    report = []
    for key,condition in sorted({(r["key"],r["condition"]) for r in results}):
        subset = [r for r in results if r["key"]==key and r["condition"]==condition]
        entry = dict(query=key,condition=condition,n=len(subset),
                     problems=sorted({m for r in subset for m in r["problems"]}),
                     failed=sum(bool(r["problems"]) for r in subset))
        for field in ("first_correct_snippet_ms","done_ms"):
            v=sorted(r[field] for r in subset if r[field] is not None)
            entry[field]={f"p{p}":v[math.ceil(len(v)*p/100)-1] for p in (50,95)} if v else None
        report.append(entry)
    (run/"summary.json").write_text(json.dumps(report,ensure_ascii=False,indent=2),"utf-8")
    print(json.dumps(report,ensure_ascii=True))
    return int(any(r["problems"] for r in results) or shutdown_timeouts > 0)


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--pack",required=True)
    p.add_argument("--mode",choices=["coverage","text","limits"],default="text")
    p.add_argument("--repeat",type=int,default=30)
    p.add_argument("--run",help=argparse.SUPPRESS)
    a = p.parse_args()
    if not 1<=a.repeat<=200:
        p.error("--repeat must be 1..200")
    if a.run:
        if not Path(a.run).resolve().is_relative_to(BASE/"runs"):
            p.error("run must be inside the fixture area")
        sys.exit(execute(a,Path(a.run).resolve()))
    run = BASE/"runs"/(time.strftime("%Y%m%d-%H%M%S")+"-"+uuid.uuid4().hex[:8])
    env = os.environ.copy()
    for key,sub in dict(USERPROFILE="profile",LOCALAPPDATA="profile/AppData/Local",APPDATA="profile/AppData/Roaming",
                        TMP="tmp",TEMP="tmp",PULSE_TEST_DATA_DIR="test-data",PULSE_DOCUMENT_ADMISSION_DIR="admission",
                        PULSE_CONTENT_TIMING_DIR="timing").items():
        d=run/sub
        d.mkdir(exist_ok=True,parents=True)
        env[key]=str(d)
    if run.exists():
        print("RUN",run,flush=True)
    sys.exit(subprocess.call([sys.executable,"-I",__file__,"--pack",str(Path(a.pack).resolve()),
                              "--repeat",str(a.repeat),"--mode",a.mode,"--run",str(run)],env=env))





