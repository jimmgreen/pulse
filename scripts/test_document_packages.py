"""Exercise packaged document extraction through Pulse.Content and Pulse.Document."""
import argparse
import io
import os
from pathlib import Path
import struct
import subprocess
import time
import zipfile
import zlib

from test_search_pack import configure, ipc, isolate, query, rpc, run_agent


MARK = "榕树契约"
HIDDEN = "NoIndexLeak"


def zipped(parts):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for name, data in parts.items():
            method = zipfile.ZIP_STORED if name == "mimetype" else zipfile.ZIP_DEFLATED
            archive.writestr(name, data, compress_type=method)
    return stream.getvalue()


def rar(name, data):
    # RAR 4, a single uncompressed regular file with valid header and data CRCs.
    def header(kind, flags, payload):
        body = struct.pack("<BHH", kind, flags, 7 + len(payload)) + payload
        return struct.pack("<H", zlib.crc32(body) & 0xffff) + body

    item = struct.pack("<IIBIIBBHI", len(data), len(data), 2, zlib.crc32(data),
                       0x50210000, 20, 0x30, len(name), 0x20)
    return (b"Rar!\x1a\x07\x00" + header(0x73, 0, bytes(6)) +
            header(0x74, 0x8000, item + name) + data + header(0x7b, 0, b""))


def book(text):
    return zipped({
        "mimetype": "application/epub+zip",
        "META-INF/container.xml": (
            '<container xmlns="urn:oasis:names:tc:opendocument:xmlns:container" version="1.0">'
            '<rootfiles><rootfile full-path="Book/data.opf" media-type="application/oebps-package+xml"/>'
            '</rootfiles></container>'),
        "Book/data.opf": (
            '<package xmlns="http://www.idpf.org/2007/opf" version="3.0"><manifest>'
            '<item id="p" href="chapter.xhtml" media-type="application/xhtml+xml"/>'
            '<item id="q" href="legacy.xhtml" media-type="application/xhtml+xml"/>'
            '</manifest><spine><itemref idref="p"/><itemref idref="q"/></spine></package>'),
        "Book/chapter.xhtml": (
            '<!DOCTYPE html><html xmlns="http://www.w3.org/1999/xhtml">'
            f'<head><title>{HIDDEN}</title></head><body><script>{HIDDEN}</script>'
            f'<style>{HIDDEN}</style><span hidden="hidden">{HIDDEN}</span>'
            f'<p aria-hidden="true">{HIDDEN}</p><p>{text}</p></body></html>'),
        "Book/legacy.xhtml": (
            '<!DOCTYPE html PUBLIC "-//W3C//DTD XHTML 1.1//EN" '
            '"http://www.w3.org/TR/xhtml11/DTD/xhtml11.dtd">'
            '<html xmlns="http://www.w3.org/1999/xhtml"><body><p>卷首&nbsp;历史卷册</p></body></html>'),
    })


def fixtures(run):
    docs = run / "valid"
    docs.mkdir()
    for suffix, mime, tag in (("odt", "text", "office:text"), ("ods", "spreadsheet", "office:spreadsheet"),
                              ("odp", "presentation", "office:presentation")):
        text = f"<text:p>榕树<text:span>契约</text:span><text:hidden-text>{HIDDEN}</text:hidden-text></text:p>"
        if suffix == "ods":
            text = ("<table:table><table:table-row><table:table-cell>" + text +
                    "</table:table-cell></table:table-row></table:table>")
        elif suffix == "odp":
            text = f"<draw:page><draw:frame><draw:text-box>{text}</draw:text-box></draw:frame></draw:page>"
        xml = ('<office:document-content xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" '
               'xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0" '
               'xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0" '
               'xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0">'
               f'<office:body><{tag}>{text}</{tag}></office:body></office:document-content>')
        (docs / f"sample.{suffix}").write_bytes(zipped({
            "mimetype": f"application/vnd.oasis.opendocument.{mime}",
            "content.xml": xml, "meta.xml": f"<meta>{HIDDEN}</meta>",
        }))
    (docs / "reader.epub").write_bytes(book("榕树<em>契约</em>"))
    ns = 'xmlns:ofd="http://www.ofdspec.org/2016"'
    (docs / "receipt.ofd").write_bytes(zipped({
        "OFD.xml": f"<ofd:OFD {ns}><ofd:DocBody><ofd:DocRoot>Doc_0/Document.xml</ofd:DocRoot></ofd:DocBody></ofd:OFD>",
        "Doc_0/Document.xml": (f'<ofd:Document {ns}><ofd:Pages><ofd:Page ID="1" '
                               'BaseLoc="Pages/Page_0/Content.xml"/></ofd:Pages></ofd:Document>'),
        "Doc_0/Pages/Page_0/Content.xml": (
            f'<ofd:Page {ns}><ofd:Content><ofd:Layer><ofd:TextObject ID="4">'
            '<ofd:TextCode X="0" Y="3">榕树</ofd:TextCode><ofd:TextCode X="8" Y="3">契约</ofd:TextCode>'
            f'</ofd:TextObject><ofd:TextObject ID="5" Visible="false"><ofd:TextCode>{HIDDEN}</ofd:TextCode>'
            '</ofd:TextObject></ofd:Layer></ofd:Content></ofd:Page>'),
    }))
    link = zipfile.ZipInfo("pointer.txt")
    link.create_system = 3
    link.external_attr = 0o120777 << 16
    (docs / "data.zip").write_bytes(zipped({
        "资料/清单证据.TXT": MARK, "notes.csv": "外贸结算".encode("utf-16"),
        "journal.md": b"\xfe\xff" + "旅行札记".encode("utf-16-be"),
        "note.docx": ipc["docx"](), "nested.epub": book("包内图书"),
        "grid.xlsx": zipped({"xl/sharedStrings.xml": "<sst><si><t>清点存货</t></si></sst>"}),
        "deck.pptx": zipped({"ppt/slides/slide1.xml": "<sld><p><t>计划汇报</t></p></sld>"}),
        "nested.zip": zipped({"too-deep.txt": HIDDEN}), "binary.bin": HIDDEN,
        "not-text.txt": b"\0" + HIDDEN.encode(), "../outside.txt": HIDDEN, "C:/bad.txt": HIDDEN,
        link: HIDDEN,
    }))
    (docs / "data.rar").write_bytes(rar(b"inner-four.txt", MARK.encode("utf-8")))
    seven = run / "inner-seven.txt"
    seven.write_text(MARK, encoding="utf-8")
    subprocess.run([Path(os.environ["SystemRoot"]) / "System32/tar.exe", "--format", "7zip",
                    "-cf", docs / "data.7z", "-C", run, seven.name],
                   check=True, creationflags=subprocess.CREATE_NO_WINDOW)
    invalid = []
    for kind in ("doctype", "xhtml-dtd", "truncated", "bytes", "count", "chars"):
        folder = run / kind
        folder.mkdir()
        invalid.append(folder)
        if kind == "doctype":
            (folder / "forbidden.odt").write_bytes(zipped({"content.xml": (
                '<!DOCTYPE document-content [<!ENTITY x "NoIndexLeak">]>'
                '<document-content><body><p>&x;</p></body></document-content>')}))
        elif kind == "xhtml-dtd":
            (folder / "forbidden.epub").write_bytes(zipped({"a.xhtml": (
                '<!DOCTYPE html [<!ENTITY x "NoIndexLeak">]><html><body><p>&x;</p></body></html>')}))
        elif kind == "truncated":
            (folder / "broken.epub").write_bytes(zipped({"a.xhtml": f"<html><body><p>{HIDDEN}</p>"}))
        elif kind == "bytes":
            (folder / "large.zip").write_bytes(zipped({"a.txt": HIDDEN, "b.txt": b"x" * ((16 << 20) + 1)}))
        elif kind == "chars":
            (folder / "long.zip").write_bytes(zipped({"a.txt": HIDDEN, "b.txt": b"x" * (8 << 20)}))
        else:
            (folder / "many.zip").write_bytes(zipped({"a.txt": HIDDEN, **{f"{i}.txt": b"" for i in range(4096)}}))
    return docs, invalid


def check(proc, token, docs, invalid):
    rpc(proc, token, 2, configure(docs.parent))
    expected = {p.name for p in docs.iterdir()}
    assert len(expected) == 8
    assert set(query(proc, token, docs, 1, MARK)) == expected
    for i, term in enumerate(("清单证据", "外贸结算", "旅行札记", ipc["PHRASE"], "包内图书", "清点存货", "计划汇报")):
        assert query(proc, token, docs, 2 + i, term) == ["data.zip"]
    assert query(proc, token, docs, 10, "inner-four") == ["data.rar"]
    assert query(proc, token, docs, 11, "inner-seven") == ["data.7z"]
    assert not query(proc, token, docs, 12, HIDDEN)
    assert not query(proc, token, docs, 13, "outside.txt")
    assert set(query(proc, token, docs, 14, "历史卷册")) == {"reader.epub", "data.zip"}
    for i, folder in enumerate(invalid):
        assert not query(proc, token, folder, 15 + i, HIDDEN, partial=True)
    status = rpc(proc, token, 10, configure(docs))
    deadline = time.monotonic() + 40
    while True:
        count, skipped, errors, pending, _, flags, code = struct.unpack_from("<5Q2I", status)
        assert not (skipped or errors or code), (count, skipped, errors, flags, code)
        if count == len(expected) and not pending and not flags & 2:
            break
        if time.monotonic() >= deadline:
            raise TimeoutError((count, pending, flags))
        time.sleep(.1)
        status = rpc(proc, token, 11)
    assert set(query(proc, token, docs, 21, MARK, cached=True)) == expected


def main():
    parser = argparse.ArgumentParser()
    for option in ("build", "pack", "run"):
        parser.add_argument("--" + option, type=Path, required=True)
    args = parser.parse_args()
    run = args.run.resolve()
    run.mkdir(parents=True, exist_ok=False)
    isolate(run, args.build.resolve())
    docs, invalid = fixtures(run)
    run_agent(args.pack.resolve() / "Pulse.Content.exe", "--content-instant-agent",
              lambda proc, token: check(proc, token, docs, invalid))
    assert not (run / "outside.txt").exists()
    print("[PASS] ODT ODS ODP EPUB OFD ZIP RAR 7z live and indexed search")


if __name__ == "__main__":
    main()
