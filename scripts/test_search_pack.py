"""Exercise an unpacked Windows search pack through both real helper processes."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import struct
import subprocess
import time
from unittest.mock import patch
import uuid

from bench_content_cached_body import Q, U, S, connect, frame, ipc, parse, rpc, run_agent, send


def make_scan(path, jpeg, mixed=False):
    # The scanned page has no text layer or OCR metadata.
    data = bytearray(b"%PDF-1.4\n")
    positions = []

    def obj(value):
        positions.append(len(data))
        data.extend(b"%d 0 obj\n" % len(positions) + value + b"\nendobj\n")

    def stream(info, body):
        obj(b"<< " + info + b" /Length %d >>\nstream\n" % len(body) + body + b"\nendstream")

    obj(b"<< /Type /Catalog /Pages 2 0 R >>")
    obj(b"<< /Type /Pages /Count 2 /Kids [6 0 R 3 0 R] >>" if mixed else
        b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>")
    obj(b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 480 128] "
        b"/Resources << /XObject << /Pic 4 0 R >> >> /Contents 5 0 R >>")
    stream(b"/Type /XObject /Subtype /Image /Width 960 /Height 256 "
           b"/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode", jpeg)
    stream(b"", b"q 480 0 0 128 0 0 cm /Pic Do Q")
    if mixed:
        obj(b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 480 128] "
            b"/Resources << /Font << /F1 7 0 R >> >> /Contents 8 0 R >>")
        obj(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
        stream(b"", b"BT /F1 20 Tf 40 60 Td (DigitalLayer) Tj ET")
    start = len(data)
    count = len(positions) + 1
    data.extend(b"xref\n0 %d\n0000000000 65535 f \n" % count)
    for pos in positions:
        data.extend(b"%010d 00000 n \n" % pos)
    data.extend(b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (count, start))
    path.write_bytes(data)


def fixtures(root):
    scans = root / "scans"
    scans.mkdir()
    # Draw test glyphs with the same Windows system fonts available to Pulse.
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", r"""
        $ErrorActionPreference = 'Stop'
        Add-Type -AssemblyName System.Drawing
        $img = [Drawing.Bitmap]::new(960,256)
        $g = [Drawing.Graphics]::FromImage($img)
        $g.Clear([Drawing.Color]::White)
        $g.TextRenderingHint = [Drawing.Text.TextRenderingHint]::AntiAliasGridFit
        $font = [Drawing.Font]::new('Microsoft YaHei',36)
        $g.DrawString('海棠合同报销清单', $font, [Drawing.Brushes]::Black, 54, 48)
        $g.DrawString('PULSE ORCHARD', $font, [Drawing.Brushes]::Black, 54, 128)
        $g.Dispose()
        $font.Dispose()
        foreach ($fmt in @('Png','Jpeg','Bmp','Tiff')) {
            $img.Save((Join-Path $PWD "sample.$fmt"), [Drawing.Imaging.ImageFormat]::$fmt)
        }
        $img.Dispose()
    """], cwd=scans, creationflags=subprocess.CREATE_NO_WINDOW, check=True)
    make_scan(scans / "scan.pdf", (scans / "sample.Jpeg").read_bytes())
    make_scan(scans / "mixed.pdf", (scans / "sample.Jpeg").read_bytes(), mixed=True)
    (root / "office").mkdir()
    (root / "office/note.docx").write_bytes(ipc["docx"]())
    return text_fixtures(root), scans


def text_fixtures(root):
    docs = root / "docs"
    docs.mkdir()
    for name, body in {
        "a": "差旅费用管理办法规定，外派人员的住宿费凭酒店发票和行程单在财务系统办理报销。",
        "b": "项目开发计划和团队工作安排。订单编号 8725。",
        "c": "园艺工具的保养步骤和仓库的物料盘点。",
        "d": "考勤记录每月底需提交人力资源部门核对。",
    }.items():
        (docs / (name + ".txt")).write_text(body, encoding="utf-8-sig")
    return docs


def configure(folder):
    return Q(64 << 20) + U(1) + S(str(folder)) + U(0) + U(0)


def query(proc, token, root, generation, text, subscribe=False, cancelled=False, cached=False, partial=False,
          on_batch=None, related=None):
    flags = 5 | (64 if on_batch else 0) | (128 if related is not None else 0)
    payload = (Q(generation) + U(0) + U(flags) + Q(64 << 20) + U(20) + S(str(root)) + S(text) +
               Q(0) + U(0) * 5 + S("") + U(0) + U(0) + U(1) + Q(43) + Q(512 << 20) + U(1))
    hits = []
    start = time.perf_counter()
    with connect(token, proc) as pipe:
        send(pipe, 9 if subscribe else 1, payload)
        while True:
            kind, data = frame(pipe)
            packet = parse(data)
            assert kind == 101 and packet["generation"] == generation and not packet["trailing"], packet
            for hit in packet["hits"]:
                if hit["group"] == 0x40000000:
                    assert related is not None, "legacy clients must never see optional suggestions"
                    related.append(hit["name"])
                    continue
                if hit["group"] & 0x80000000:
                    assert on_batch and any(row["path"] == hit["path"] for row in hits), hit
                    hits = [row for row in hits if row["path"] != hit["path"]]
                else:
                    hits.append(hit)
            if on_batch and packet["hits"]:
                on_batch(packet["hits"])
            if packet["flags"] & 1:
                break
    print(text, round((time.perf_counter() - start) * 1000), "ms", packet["scanned"], "files",
          packet["error"], packet["flags"], [(hit["name"], hit["snippet"]) for hit in hits], flush=True)
    assert packet["flags"] == 1, packet
    if partial:
        assert packet["error"] not in (0, 1223), packet
    else:
        assert packet["error"] == (1223 if cancelled else 0), packet
    if cached:
        assert packet["bytes"] == 0, ("unexpected source reads", packet["bytes"])
    return [hit["name"] for hit in hits]


def runtime_loaded(proc):
    handle = ctypes.c_void_p(int(proc._handle))
    modules = (ctypes.c_void_p * 512)()
    size = ctypes.c_ulong()
    psapi = ctypes.windll.psapi
    if not psapi.EnumProcessModules(handle, modules, ctypes.sizeof(modules), ctypes.byref(size)):
        raise ctypes.WinError()
    assert size.value <= ctypes.sizeof(modules)
    name = ctypes.create_unicode_buffer(512)
    for module in modules[:size.value // ctypes.sizeof(ctypes.c_void_p)]:
        if not psapi.GetModuleBaseNameW(handle, ctypes.c_void_p(module), name, len(name)):
            raise ctypes.WinError()
        if name.value.lower() == "onnxruntime.dll":
            return True
    return False


def check_parallel(proc, token, root):
    # More than one worker's worth of distinct passages, plus two files
    # sharing a vector. Reusing a vector must not collapse file identities.
    batch = root / "parallel"
    batch.mkdir()
    for i in range(64):
        (batch / f"log-{i}.txt").write_text(f"苗圃记录第{i}号花盆的灌溉时间和土壤湿度。", encoding="utf-8-sig")
    for name in ("first.txt", "second.txt"):
        (batch / name).write_bytes((root / "docs/a.txt").read_bytes())
    term = "语义:出差住宾馆怎么报账"
    expected = {"first.txt", "second.txt"}
    for generation in (18, 19):
        hits = query(proc, token, batch, generation, term)
        assert set(hits[:2]) == expected and len(hits) == len(set(hits)), hits
    (batch / "first.txt").write_text("苗圃工作日志", encoding="utf-8-sig")
    hits = query(proc, token, batch, 20, term)
    assert hits[:1] == ["second.txt"] and "first.txt" not in hits, hits


def check(proc, token, docs, scans):
    rpc(proc, token, 2, configure(docs.parent))
    assert query(proc, token, docs, 1, "住宿费") == ["a.txt"]
    assert query(proc, token, docs, 2, "语义:订单编号 8725") == ["b.txt"]
    assert not query(proc, token, docs, 3, "语义:订单编号 8726")
    assert not query(proc, token, docs, 4, "出差住宾馆怎么报账")
    assert not runtime_loaded(proc)
    assert query(proc, token, docs, 5, "语义:出差住宾馆怎么报账", subscribe=True)[:1] == ["a.txt"]
    assert runtime_loaded(proc)
    assert query(proc, token, docs, 6, "semantic:出差住宾馆怎么报账")[:1] == ["a.txt"]
    expected = {item.name for item in scans.iterdir()}
    assert set(query(proc, token, scans, 7, "合同")) == expected
    status = rpc(proc, token, 10, configure(scans))
    until = time.monotonic() + 90
    while True:
        count, skipped, errors, pending, _, flags, code = struct.unpack_from("<5Q2I", status)
        assert not (code or errors or skipped), (count, skipped, errors, flags, code)
        if count == len(expected) and not pending and not flags & 2:
            break
        if time.monotonic() > until:
            raise TimeoutError((count, pending, flags))
        time.sleep(.2)
        status = rpc(proc, token, 11)
    assert set(query(proc, token, scans, 8, "ORCHARD")) == expected
    assert query(proc, token, docs, 9, "需求表") == []
    assert set(query(proc, token, scans, 10, "語意：合同", cached=True)) == expected
    # A cached paragraph must never reappear after its file is changed.
    assert query(proc, token, docs, 11, "语义:出差住宾馆怎么报账")[:1] == ["a.txt"]
    (docs / "a.txt").write_text("盆栽植物养护", encoding="utf-8-sig")
    assert "a.txt" not in query(proc, token, docs, 12, "语义:出差住宾馆怎么报账")
    assert query(proc, token, scans, 13, "DigitalLayer") == ["mixed.pdf"]
    assert query(proc, token, docs.parent / "office", 14, ipc["PHRASE"]) == ["note.docx"]
    rpc(proc, token, 3, Q(15))
    assert not query(proc, token, docs, 15, "语义:出差住宾馆怎么报账", cancelled=True)
    assert query(proc, token, docs, 16, "盆栽") == ["a.txt"]
    (docs / "broken.png").write_bytes(b"invalid image")
    (docs / "a.txt").write_text("差旅费用管理办法规定，外派人员的住宿费凭酒店发票和行程单在财务系统办理报销。", encoding="utf-8-sig")
    assert query(proc, token, docs, 17, "语义:出差住宾馆怎么报账", partial=True)[:1] == ["a.txt"]
    check_parallel(proc, token, docs.parent)
    rpc(proc, token, 3, Q(100) + Q(43))


def isolate(run, build):
    for name, subdir in dict(USERPROFILE="profile", APPDATA="profile/AppData/Roaming",
                             LOCALAPPDATA="profile/AppData/Local", TMP="tmp", TEMP="tmp",
                             PROGRAMDATA="program", PULSE_TEST_DATA_DIR="test-data",
                             PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
        folder = run / subdir
        folder.mkdir(parents=True, exist_ok=True)
        os.environ[name] = str(folder)
    os.environ["PULSE_INDEX_FEED_PIPE"] = r"\\.\pipe\PulseIndex.NoFeed." + uuid.uuid4().hex
    os.environ["PULSE_PDFIUM_DIR"] = str(build)


def check_restart(pack, build, root):
    isolate(root, build)
    docs = text_fixtures(root)
    cache = Path(os.environ["LOCALAPPDATA"]) / "Pulse/ContentIndex/semantic-v1.pvec"
    term = "语义:出差住宾馆怎么报账"

    def restart(label, jobs, question=term):
        trace = root / (label + ".csv")

        def search(proc, token):
            rpc(proc, token, 2, configure(docs))
            if label == "first":
                assert query(proc, token, docs, 1, "住宿费") == ["a.txt"]
                assert query(proc, token, docs, 2, "语义:订单编号 8725") == ["b.txt"]
                assert not cache.exists() and not runtime_loaded(proc)
            return query(proc, token, docs, 3, question)

        with patch.dict(os.environ, PULSE_SEARCH_TRACE=str(trace)):
            hits = run_agent(pack / "Pulse.Content.exe", "--content-instant-agent", search)
        counts = [int(row.split(",")[4]) for row in trace.read_text("utf-8").splitlines()
                  if ",semantic_encode_passages," in row]
        assert counts == [jobs], (label, counts, jobs)
        return hits

    assert restart("tiny", 4)[:1] == ["a.txt"] and not cache.exists()
    for i in range(28):
        (docs / f"plant-{i}.txt").write_text(f"苗圃记录第{i}号花盆的灌溉时间和土壤湿度。", encoding="utf-8-sig")
    assert restart("first", 32)[:1] == ["a.txt"]
    original, stamp = cache.read_bytes(), cache.stat().st_mtime_ns
    assert original.startswith(b"Pulse.Semantic.Vectors/1\r\n")
    for text in (str(docs), "住宿费", term[3:]):
        assert all(text.encode(codec) not in original for codec in ("utf-8", "utf-16le"))
    assert restart("reworded", 0, "语义:外派回来怎样申请旅馆费用")[:1] == ["a.txt"]
    assert cache.stat().st_mtime_ns == stamp and cache.read_bytes() == original
    (docs / "copy.txt").write_bytes((docs / "a.txt").read_bytes())
    assert set(restart("duplicate", 0)[:2]) == {"a.txt", "copy.txt"}
    (docs / "a.txt").write_text("盆栽植物养护", encoding="utf-8-sig")
    changed = restart("edited", 1)
    assert changed[:1] == ["copy.txt"] and "a.txt" not in changed
    (docs / "copy.txt").unlink()
    remaining = restart("removed", 0)
    assert "copy.txt" not in remaining
    broken = bytearray(cache.read_bytes())
    broken[-1] ^= 1
    cache.write_bytes(broken)
    assert restart("damaged", 32) == remaining
    assert restart("repaired", 0) == remaining
    cache.write_bytes(b"unrelated file")
    assert restart("foreign", 32) == remaining and cache.read_bytes() == b"unrelated file"


def check_progressive(pack, build, root):
    isolate(root, build)
    docs = text_fixtures(root)
    for i in range(320):
        (docs / f"plant-{i}.txt").write_text(f"苗圃记录第{i}号花盆的灌溉时间和土壤湿度。", encoding="utf-8-sig")
    term = "语义:外派回来怎样申请旅馆费用"

    def search(proc, token):
        rpc(proc, token, 2, configure(docs))
        original = (docs / "a.txt").read_bytes()
        for generation in (1, 2):
            batches = []

            def received(rows):
                batches.append(rows)
                if len(batches) == 1:
                    assert [row["name"] for row in rows] == ["a.txt"], rows
                    if generation == 1:
                        rpc(proc, token, 3, Q(generation))
                    else:
                        (docs / "a.txt").write_text("盆栽植物养护", encoding="utf-8-sig")

            final = query(proc, token, docs, generation, term, subscribe=True,
                          cancelled=generation == 1, on_batch=received)
            assert "a.txt" not in final and len(batches) == 2, (final, batches)
            assert batches[1][0]["group"] & 0x80000000 and batches[1][0]["name"] == "a.txt"
        assert query(proc, token, docs, 3, "盆栽") == ["a.txt"]

        # Equal top matches should arrive together, never as a guessed winner.
        (docs / "a.txt").write_bytes(original)
        (docs / "tie.txt").write_bytes(original)
        for i in range(160):
            (docs / f"log-{i}.txt").write_text(f"工具箱第{i}号入库盘点记录。", encoding="utf-8-sig")
        batches = []
        tied = query(proc, token, docs, 4, term, on_batch=batches.append)
        assert len(batches) == 1 and set(tied[:2]) == {"a.txt", "tie.txt"}, tied

        # Similar characters in an unrelated file must not force an early guess.
        (docs / "filter.txt").write_text("办公区域空调过滤网每季度清洗，通风口周围不得堆放杂物。", encoding="utf-8-sig")
        for i in range(160):
            (docs / f"log-{i}.txt").write_text(f"苗圃第{i}号设备的检修日期和责任人。", encoding="utf-8-sig")
        remote = "语义:家里办公连不上内网"
        assert not query(proc, token, docs, 5, remote, on_batch=batches.append)
        (docs / "vpn.txt").write_text("在家远程办公连接公司内网失败，检查 VPN 客户端与网络设置。", encoding="utf-8-sig")
        assert query(proc, token, docs, 6, remote) == ["vpn.txt"]
        suggestions = []
        assert query(proc, token, docs, 7, remote, related=suggestions) == ["vpn.txt"]
        assert "vpn.txt" not in suggestions and len(suggestions) == len(set(suggestions))
        (docs / "vpn.txt").unlink()
        suggestions.clear()
        assert not query(proc, token, docs, 8, remote, related=suggestions)
        assert suggestions == ["filter.txt"], suggestions
        suggestions.clear()
        assert not query(proc, token, docs, 9, "语义:内网编号 8726", related=suggestions)
        assert not suggestions

    trace = root / "progressive.csv"
    with patch.dict(os.environ, PULSE_SEARCH_TRACE=str(trace)):
        run_agent(pack / "Pulse.Content.exe", "--content-instant-agent", search)
    events = trace.read_text("utf-8")
    assert events.count(",semantic_preview,") == 2  # Only the two clear matches above.


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True, type=Path)
    ap.add_argument("--pack", type=Path)
    ap.add_argument("--run", required=True, type=Path)
    args = ap.parse_args()
    run, build = args.run.resolve(), args.build.resolve()
    run.mkdir(parents=True, exist_ok=False)
    isolate(run, build)
    if args.pack:
        pack = args.pack.resolve()
    else:
        catalog = build / "content-pack"
        release = json.loads((catalog / "content-pack-assets.json").read_text("utf-8"))
        subprocess.run([build / "pulse_search_pack_test.exe", catalog, run / "packs"],
                       check=True, creationflags=subprocess.CREATE_NO_WINDOW)
        pack = run / "packs/content" / release["version"]
    docs, scans = fixtures(run)
    run_agent(pack / "Pulse.Content.exe", "--content-instant-agent",
              lambda p, t: check(p, t, docs, scans))
    check_restart(pack, build, run / "restart")
    check_progressive(pack, build, run / "progressive")
    print("[PASS] Search pack")


if __name__ == "__main__":
    main()
