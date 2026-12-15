"""Check package-based WPS, macro-enabled and template files via the real search host."""
import argparse
from pathlib import Path
import zipfile

from test_nas_search import wait_idle
from test_search_pack import configure, isolate, query, rpc, run_agent

OPC = "application/vnd.openxmlformats-officedocument."
MS = "application/vnd.ms-"
OFFICE = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/"
MARK = "江南会议纪要"


def write_package(path, main, mime, xml, extra=None):
    parts = {main: (mime, xml)}
    if extra:
        parts.update(extra)
    types = '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">'
    types += '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, (kind, text) in parts.items():
            types += f'<Override PartName="/{name}" ContentType="{kind}"/>'
            archive.writestr(name, text)
        archive.writestr("[Content_Types].xml", types + '</Types>')
        archive.writestr("_rels/.rels", '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">'
                         f'<Relationship Id="rId1" Type="{OFFICE}officeDocument" Target="{main}"/></Relationships>')


def fixtures(folder):
    folder.mkdir()
    for extension, mime in {
        "WPS": OPC + "wordprocessingml.document.main+xml",
        "dotx": OPC + "wordprocessingml.template.main+xml",
        "docm": MS + "word.document.macroEnabled.main+xml",
        "dotm": MS + "word.template.macroEnabledTemplate.main+xml",
    }.items():
        write_package(folder / ("record." + extension), "word/document.xml", mime,
                      '<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">'
                      f'<w:body><w:p><w:r><w:t>{MARK}</w:t></w:r></w:p></w:body></w:document>',
                      {"word/vbaProject.bin": (MS + "office.vbaProject", "ignoredmacro")})
    sheet = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
    for extension, mime in {
        "et": OPC + "spreadsheetml.sheet.main+xml",
        "xltx": OPC + "spreadsheetml.template.main+xml",
        "xlsm": MS + "excel.sheet.macroEnabled.main+xml",
        "xltm": MS + "excel.template.macroEnabled.main+xml",
    }.items():
        write_package(folder / ("record." + extension), "xl/workbook.xml", mime,
                      f'<workbook xmlns="{sheet}"><sheets><sheet name="表一" sheetId="1"/></sheets></workbook>',
                      {"xl/worksheets/sheet1.xml": (OPC + "spreadsheetml.worksheet+xml",
                       f'<worksheet xmlns="{sheet}"><sheetData><row><c t="inlineStr"><is><t>{MARK}</t></is></c>'
                       '</row></sheetData></worksheet>')})
    slides = "http://schemas.openxmlformats.org/presentationml/2006/main"
    for extension, mime in {
        "dps": OPC + "presentationml.presentation.main+xml",
        "potx": OPC + "presentationml.template.main+xml",
        "ppsx": OPC + "presentationml.slideshow.main+xml",
        "pptm": MS + "powerpoint.presentation.macroEnabled.main+xml",
        "potm": MS + "powerpoint.template.macroEnabled.main+xml",
        "ppsm": MS + "powerpoint.slideshow.macroEnabled.main+xml",
    }.items():
        write_package(folder / ("record." + extension), "ppt/presentation.xml", mime,
                      f'<p:presentation xmlns:p="{slides}"/>',
                      {"ppt/slides/slide1.xml": (OPC + "presentationml.slide+xml",
                       f'<p:sld xmlns:p="{slides}" xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main">'
                       f'<p:cSld><p:spTree><p:sp><p:txBody><a:p><a:r><a:t>{MARK}</a:t></a:r></a:p>'
                       '</p:txBody></p:sp></p:spTree></p:cSld></p:sld>')})


def main():
    parser = argparse.ArgumentParser()
    for name in ("build", "pack", "run"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    run = args.run.resolve()
    run.mkdir(parents=True, exist_ok=False)
    isolate(run, args.build.resolve())
    folder = run / "office"
    fixtures(folder)
    expected = {p.name for p in folder.iterdir()}
    assert len(expected) == 14

    def check(proc, token):
        rpc(proc, token, 2, configure(run))
        assert set(query(proc, token, folder, 1, MARK)) == expected
        assert not query(proc, token, folder, 2, "ignoredmacro")
        rpc(proc, token, 10, configure(folder))
        wait_idle(proc, token, len(expected))
        assert set(query(proc, token, folder, 3, MARK, cached=True)) == expected

    run_agent(args.pack.resolve() / "Pulse.Content.exe", "--content-instant-agent", check)
    print("[PASS] 14 OPC variants live and indexed, excluding macro payloads")


if __name__ == "__main__":
    main()
