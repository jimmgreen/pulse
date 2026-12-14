"""Search structured drawing and Photoshop text using the isolated production IPC path."""
import argparse
from pathlib import Path
import shutil
import struct

from test_search_pack import configure, isolate, query, rpc, run_agent
from test_nas_search import wait_idle


def drawing(binary=False, legacy=False):
    header = [(0, "SECTION"), (2, "HEADER"), (9, "$ACADVER"), (1, "AC1018" if legacy else "AC1027"),
              (9, "$DWGCODEPAGE"), (3, "ANSI_936" if legacy else "ANSI_1252"), (0, "ENDSEC")]
    records = header + [(0, "SECTION"), (2, "ENTITIES")]
    if binary:
        result = bytearray(b"AutoCAD Binary DXF\r\n\x1a\x00")
        for code, value in records + [(0, "TEXT"), (8, "RawDecoy")]:
            result.extend(struct.pack("<H", code) + value.encode() + b"\0")
        for code in (10, 20, 30, 40):
            result.extend(struct.pack("<Hd", code, 1.0))
        for code, value in [(1, "二进制图签"), (0, "ENDSEC"), (0, "EOF")]:
            result.extend(struct.pack("<H", code) + value.encode() + b"\0")
        return bytes(result)
    if legacy:
        records += [(0, "TEXT"), (8, "0"), (10, "0"), (20, "0"), (40, "1"),
                    (1, r"老图纸\U+7535\U+68AF")]
    else:
        records += [(999, "RawDecoy"), (0, "MTEXT"), (8, "RawDecoy"), (10, "0"), (20, "0"), (40, "1"),
                    (3, r"{\C1;东区地"), (1, r"下室}\P风管\~%%c250"),
                    (0, "ATTRIB"), (1, "项目甲方"), (2, "RawDecoy"), (0, "ENDSEC"),
                    (0, "SECTION"), (2, "BLOCKS"), (0, "BLOCK"), (2, "RawDecoy"), (0, "ATTDEF"),
                    (1, "默认图号"), (2, "RawDecoy"), (3, "填写工程名称"), (0, "ENDBLK")]
    records += [(0, "ENDSEC"), (0, "EOF")]
    return "".join(f"{code:3}\r\n{value}\r\n" for code, value in records).encode("gbk" if legacy else "utf-8")


def sized(data, wide=False):
    return struct.pack(">Q" if wide else ">I", len(data)) + data


def unicode_string(text):
    data = text.encode("utf-16be")
    return struct.pack(">I", len(data) // 2) + data


def tagged(key, payload, wide=False):
    return b"8BIM" + key + sized(payload, wide) + b"\0" * (-len(payload) % 4)


def photoshop(psb=False, dtd=False):
    # One RGB pixel, with real layer records/channels and a separate composite.
    # 16-bit PSBs store the layer section in the global Lr16 tagged block.
    header = struct.pack(">4sH6xHIIHH", b"8BPS", 2 if psb else 1, 3, 1, 1, 16 if psb else 8, 3)
    title = "海报校样" if psb else "手册封面"
    packet = (f'<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF '
              'xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">'
              '<rdf:Description xmlns:dc="http://purl.org/dc/elements/1.1/" '
              'xmlns:photoshop="http://ns.adobe.com/photoshop/1.0/" '
              'photoshop:Headline="青松设计" x:Ignored="RawDecoy">'
              f'<dc:title><rdf:Alt><rdf:li xml:lang="x-default">{title}</rdf:li></rdf:Alt></dc:title>'
              '</rdf:Description></rdf:RDF></x:xmpmeta>').encode()
    if dtd:
        packet = b'<!DOCTYPE x:xmpmeta [<!ENTITY trap "RawDecoy">]>' + packet
    resources = b"8BIM" + struct.pack(">H2x", 1060) + sized(packet) + b"\0" * (len(packet) % 2)
    layer_name = "背面说明" if psb else "正面说明"
    content = "大画布广告语" if psb else "首版正文\r图层换行"
    descriptor = (unicode_string("") + b"\0\0\0\0TxLr" + struct.pack(">I", 3) +
                  sized(b"TextIndex") + b"long" + struct.pack(">I", 1) +
                  b"\0\0\0\0Txt TEXT" + unicode_string(content + "\0") +
                  sized(b"EngineData") + b"tdta" + sized(b"RawDecoy"))
    warp = struct.pack(">HI", 1, 16) + unicode_string("") + sized(b"warp") + bytes(4 + 32)
    type_tool = struct.pack(">H6dHI", 1, 1, 0, 0, 1, 0, 0, 50, 16) + descriptor + warp
    extras = (bytes(8) + b"\x03Old" + tagged(b"TySh", type_tool) +
              tagged(b"luni", unicode_string(layer_name)) + tagged(b"zzzz", b"RawDecoy"))
    channel = bytes(4 if psb else 3)
    channels = b"".join(struct.pack(">HQ" if psb else ">HI", i, len(channel)) for i in range(3))
    layer = (struct.pack(">h4iH", 1, 0, 0, 1, 1, 3) + channels + b"8BIMnorm\xff\0\0\0" +
             sized(extras) + channel * 3)
    layer += b"\0" * (len(layer) % 2)
    masks = (bytes(12) + tagged(b"Lr16", layer, True)) if psb else (sized(layer) + bytes(4))
    return header + bytes(4) + sized(resources) + sized(masks, psb) + bytes(8 if psb else 5)


def fixtures(root, dwg):
    valid = root / "valid"
    valid.mkdir(parents=True)
    # Put a continuation across a 64 KiB buffered read boundary.
    plan = drawing()
    insertion = plan.index(b"  0\r\nMTEXT")
    padding = 65536 - plan.index("东区".encode()) - 2
    full, tail = divmod(padding - 7, 256)
    comments = (b"999\r\n" + b"." * 249 + b"\r\n") * full + b"999\r\n" + b"." * tail + b"\r\n"
    (valid / "floor.DXF").write_bytes(plan[:insertion] + comments + plan[insertion:])
    (valid / "legacy.dxf").write_bytes(drawing(legacy=True))
    (valid / "compact.dxf").write_bytes(drawing(binary=True))
    (valid / "book.psd").write_bytes(photoshop())
    (valid / "poster.psb").write_bytes(photoshop(psb=True))
    if dwg:
        (root / "vendor").mkdir()
        shutil.copyfile(dwg, root / "vendor/sample.dwg")
    # Each failing file has its own search scope so none can mask another error.
    bad = {"unfinished.dxf": (drawing().split(b"ENDSEC\r\n  0\r\nEOF")[0], "东区地下室"),
           "broken.psd": (photoshop()[:-30], "手册封面"),
           "overflow.psb": (photoshop(True).replace(b"8BIMLr16" + bytes(4), b"8BIMLr16" + b"\xff" * 4), "海报校样"),
           "dtd.psd": (photoshop(dtd=True), "首版正文"),
           "fake.dwg": (b"RawDecoy AC1032", "RawDecoy")}
    for name, (data, _) in bad.items():
        folder = root / Path(name).stem
        folder.mkdir()
        (folder / name).write_bytes(data)
    return {name: term for name, (_, term) in bad.items()}


def check(proc, token, root, bad, dwg_term, dwg_error):
    rpc(proc, token, 2, configure(root))
    cases = {"东区地下室": ["floor.DXF"], "项目甲方": ["floor.DXF"], "填写工程名称": ["floor.DXF"],
             "老图纸电梯": ["legacy.dxf"], "二进制图签": ["compact.dxf"],
             "首版正文": ["book.psd"], "图层换行": ["book.psd"], "大画布广告语": ["poster.psb"],
             "正面说明": ["book.psd"], "背面说明": ["poster.psb"],
             "手册封面": ["book.psd"], "海报校样": ["poster.psb"],
             "青松设计": ["book.psd", "poster.psb"], "RawDecoy": []}
    for generation, (term, expected) in enumerate(cases.items(), 1):
        hits = query(proc, token, root / "valid", generation, term)
        assert sorted(hits) == expected, (term, hits)
    for generation, (name, term) in enumerate(bad.items(), 100):
        hits = query(proc, token, root / Path(name).stem, generation, term, partial=True)
        assert not hits, (name, hits)
    if dwg_error:
        assert not query(proc, token, root / "vendor", 201, dwg_term, partial=True)
        assert query(proc, token, root / "valid", 202, "东区地下室") == ["floor.DXF"]
        print("[PASS] DWG handler failure reported; subsequent drawing still searchable")
        print("[SKIP] DWG text extraction unavailable on this machine")
    elif dwg_term:
        assert query(proc, token, root / "vendor", 200, dwg_term) == ["sample.dwg"]
        rpc(proc, token, 10, configure(root / "vendor"))
        wait_idle(proc, token, 1)
        assert query(proc, token, root / "vendor", 201, dwg_term, cached=True) == ["sample.dwg"]
    else:
        print("[SKIP] DWG text requires a known --dwg / --dwg-term pair")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--pack", required=True, type=Path)
    parser.add_argument("--run", required=True, type=Path)
    dwg = parser.add_mutually_exclusive_group()
    dwg.add_argument("--dwg", type=Path, help="known drawing with an embedded text entity")
    dwg.add_argument("--dwg-error", type=Path, help="drawing that cannot be extracted by the selected pack")
    parser.add_argument("--dwg-term")
    args = parser.parse_args()
    if bool(args.dwg or args.dwg_error) != bool(args.dwg_term):
        parser.error("supply --dwg-term together with --dwg or --dwg-error")
    run = args.run.resolve()
    run.mkdir(parents=True, exist_ok=False)
    isolate(run, args.build.resolve())
    root = run / "samples"
    bad = fixtures(root, args.dwg or args.dwg_error)
    run_agent(args.pack.resolve() / "Pulse.Content.exe", "--content-instant-agent",
              lambda p, t: check(p, t, root, bad, args.dwg_term, args.dwg_error))
    if args.dwg:
        cached = run_agent(args.pack.resolve() / "Pulse.Content.exe", "--content-instant-agent",
                           lambda p, t: query(p, t, root / "vendor", 202, args.dwg_term, cached=True))
        assert cached == ["sample.dwg"]
        print("[PASS] DWG entity text live, indexed and cached after restart")
    print("[PASS] Design document IPC")


if __name__ == "__main__":
    main()
