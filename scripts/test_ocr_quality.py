"""Regression for the optional OCR pack. No installed Pulse, model downloads or real documents."""

import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import time

from test_search_pack import configure, isolate, query, rpc, run_agent
from test_nas_search import rows, status


CASES = [
    {"title": "设备采购合同",
     "lines": ["合同编号 HT-2026-0718", "甲方 海棠精密装备有限公司", "乙方 远景自动化研究所",
               "设备名称 数控精密加工中心", "采购数量 共计十二台", "含税总价 128,650.00 元",
               "计划交付 2026年12月17日", "交付地点 苏州市工业园区", "质量保证期为验收合格之日起两年",
               "验收通过后十五个工作日内支付尾款", "如有异议请向采购管理部门提交书面说明", "补充协议与本合同具有同等效力"],
     "keys": ["设备采购合同", "精密加工中心", "验收合格", "HT-2026-0718", "128,650.00", "2026年12月17日"]},
    {"title": "差旅费用报销明细表", "grid": True,
     "lines": ["报销单号|BX2026100589|已审核", "所属部门|财务管理中心|南京分部", "出差人员|周思远|运营主管",
               "出差地点|上海虹桥|项目协调会", "费用名称|报销金额|备注", "市内交通费|168.00|地铁与出租车",
               "住宿费|1,286.50|三晚", "高铁车票|553.00|二等座", "出差补贴|260.00|四天",
               "报销合计|2,267.50|人民币", "审批人|林清源|同意报销"],
     "keys": ["差旅费用", "财务管理中心", "上海虹桥", "BX2026100589", "1,286.50", "2,267.50"]},
    {"title": "电气工程设计变更通知",
     "lines": ["图纸编号 PD-2026-584", "工程名称 华南数据中心改造项目", "施工区域 地下一层东侧检修走廊",
               "设计单位 城市建筑设计研究院", "设备型号 XJ7B-0251", "电缆规格 YJV-4x35",
               "设备布置详见配电室平面图", "电气桥架与风管交叉时注意净高", "不得擅自修改原有接地保护装置",
               "现场施工前应复核预留孔洞尺寸", "本次修改内容以会审纪要为准", "负责人 王明宇"],
     "keys": ["设计变更通知", "东侧检修走廊", "配电室", "PD-2026-584", "XJ7B-0251", "YJV-4x35"]},
    {"title": "仓储物流交接记录",
     "lines": ["订单号码 PO85729164", "出库日期 2026-11-26", "运输批次 LS-8205A",
               "发货仓库 深圳宝安物流园", "收货地址 武汉市东湖高新技术开发区", "包装方式 防潮加固木箱",
               "收货时请检查运输封条是否完整", "包装破损请拍照并及时联系承运人", "附件一 箱内零件明细表",
               "附件二 质量检验合格证", "请在三个工作日内完成退货登记", "交接人 陈子安"],
     "keys": ["物流交接", "宝安物流园", "质量检验合格证", "PO85729164", "2026-11-26", "LS-8205A"]}
]
VARIANTS = ("clear", "scan", "small", "low", "tilt", "side", "footer", "left", "upside", "negative", "faint", "poster")
DRAW = r"""
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$data=Get-Content -LiteralPath "$PWD/samples.json" -Raw -Encoding UTF8|ConvertFrom-Json
$canvas = Join-Path $PWD 'render'
[void][IO.Directory]::CreateDirectory($canvas)
foreach($variant in @('clear','small','tilt','side','low','left','upside','negative','faint','poster')) {
    $scale=if ($variant -eq 'low'){0.5}else{1.0}
    $angle=@{tilt=5;side=90;left=-90;upside=180;negative=-6}[$variant]
    $ink=if($variant -eq 'faint'){[Drawing.Brushes]::Gainsboro}else{[Drawing.Brushes]::Black}
    $w=if([Math]::Abs([int]$angle) -eq 90){1754}else{1240}
    $h=if([Math]::Abs([int]$angle) -eq 90){1240}else{1754}
    $size=if ($variant -eq 'small'){14}elseif($variant -eq 'poster'){17}else{26}
    if($variant -eq 'poster') { $w=2880; $h=2080 }
    $i=0
    foreach($doc in $data) {
        $i++
        $img=[Drawing.Bitmap]::new([int]($w*$scale),[int]($h*$scale))
        $g=[Drawing.Graphics]::FromImage($img)
        $g.Clear([Drawing.Color]::White)
        $g.TextRenderingHint=[Drawing.Text.TextRenderingHint]::AntiAliasGridFit
        $g.TranslateTransform([single]($img.Width/2),[single]($img.Height/2))
        $g.ScaleTransform($scale,$scale)
        $g.RotateTransform([single]$angle)
        $g.TranslateTransform(-620,-877)
        $text=[Drawing.Font]::new('Microsoft YaHei',[single]$size,[Drawing.FontStyle]::Regular,[Drawing.GraphicsUnit]::Pixel)
        $head=[Drawing.Font]::new('Microsoft YaHei',[single]($size*1.45),[Drawing.FontStyle]::Bold,[Drawing.GraphicsUnit]::Pixel)
        $g.DrawString($doc.title,$head,$ink,[single]120,[single]160)
        $y=295
        foreach($line in $doc.lines) {
            $cells=$line.Split('|')
            if ($doc.grid) {
                $pen=if($variant -eq 'faint'){[Drawing.Pens]::Gainsboro}else{[Drawing.Pens]::Gray}
                $g.DrawRectangle($pen,120,($y-16),1000,72)
                foreach ($xPos in @(410,790)) { $g.DrawLine($pen,$xPos,($y-16),$xPos,($y+56)) }
            }
            for ($j=0;$j -lt $cells.Length;$j++) {
                $pos=@(136,426,806)[$j]
                if($g.MeasureString($cells[$j],$text).Width -gt 1115-$pos){throw "line clip $line"}
                $g.DrawString($cells[$j],$text,$ink,[single]$pos,[single]$y)
            }
            $y+=72
        }
        $g.Dispose()
        $text.Dispose()
        $head.Dispose()
        $img.Save((Join-Path $canvas "$variant-$i.png"),[Drawing.Imaging.ImageFormat]::Png)
        if ($variant -eq 'clear') {$img.Save((Join-Path $canvas "page-$i.jpg"),[Drawing.Imaging.ImageFormat]::Jpeg)}
        $img.Dispose()
    }
}

"""


def pdf(path, jpeg, kind):
    # All four cases use the same resources. Only the page's paint operations
    # differ. An unused image or small logo must not trigger a full scan.
    def stream(header, body):
        return b'<< ' + header + b' /Length %d >>\nstream\n' % len(body) + body + b'\nendstream'

    blobs = []
    blobs.append(b'<< /Type /Catalog /Pages 2 0 R >>')
    blobs.append(b'<< /Type /Pages /Kids [3 0 R] /Count 1 >>')
    blobs.append(b'<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] '
                 b'/Resources << /XObject << /Pic 4 0 R >> /Font << /F1 6 0 R >> >> /Contents 5 0 R >>')
    blobs.append(stream(b'/Type /XObject /Subtype /Image /Width 1240 /Height 1754 '
                        b'/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode', jpeg))
    body = b'q 595 0 0 842 0 0 cm /Pic Do Q'
    if kind == "native":
        body = b"BT /F1 16 Tf 100 150 Td (DigitalLayer) Tj ET"
    elif kind == "logo":
        body = b"q 40 0 0 56 0 0 cm /Pic Do Q BT /F1 12 Tf 100 150 Td (SmallLogo) Tj ET"
    elif kind == "footer":
        body += b"\nBT /F1 11 Tf 240 22 Td (Page 1) Tj ET"
    blobs.append(stream(b'', body))
    blobs.append(b'<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>')
    data = bytearray(b'%PDF-1.4\n')
    offsets = []
    for i, blob in enumerate(blobs, 1):
        offsets.append(len(data))
        data.extend(b'%d 0 obj\n' % i + blob + b'\nendobj\n')
    off = len(data)
    data.extend(b'xref\n0 7\n0000000000 65535 f \n')
    for pos in offsets:
        data.extend(b'%010d 00000 n \n' % pos)
    data.extend(b'trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n' % off)
    path.write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("build", "pack", "run"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    work = args.run.resolve()
    exe = args.pack.resolve() / "Pulse.Content.exe"
    work.mkdir(parents=True, exist_ok=False)
    isolate(work, args.build.resolve())
    os.environ["PULSE_DOCUMENT_DIAGNOSTICS_DIR"] = str(work)
    (work / "samples.json").write_text(json.dumps(CASES, ensure_ascii=False), encoding="utf8")
    subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", DRAW],
                   cwd=work, check=True, creationflags=subprocess.CREATE_NO_WINDOW)
    docs = work / "docs"
    docs.mkdir()
    for image in (work / "render").glob("*.png"):
        image.rename(docs / image.name)
    for i in range(1, len(CASES) + 1):
        jpeg = (work / "render" / f"page-{i}.jpg").read_bytes()
        for kind in ("scan", "footer"):
            pdf(docs / f"{kind}-{i}.pdf", jpeg, kind)
        if i == 1:
            for kind in ("native", "logo"):
                pdf(docs / (kind + ".pdf"), jpeg, kind)

    def index(p, t):
        result = status(rpc(p, t, 2, configure(docs)))
        assert not result[-1], result
        start = time.perf_counter()
        current = status(rpc(p, t, 10, configure(docs)))
        while current[3] or current[5] & 2 or not current[0]:
            if time.perf_counter() - start > 240:
                raise TimeoutError(current)
            time.sleep(.1)
            current = status(rpc(p, t, 11))
        print("indexed", current, "seconds", round(time.perf_counter() - start, 3), flush=True)
        bodies = {Path(path).name: body for path, body in rows().items()}
        (work / "bodies.json").write_text(json.dumps(bodies, ensure_ascii=False, indent=2), encoding="utf8")
        assert current[0] == len(CASES) * len(VARIANTS) + 2 and not (current[1] or current[2] or current[-1]), current
        return bodies

    bodies = run_agent(exe, "--content-instant-agent", index)
    missing, extra, times, hits = [], [], [], {}

    def search(p, t):
        for i, case in enumerate(CASES, 1):
            expected = {f"{kind}-{i}." + ("pdf" if kind in ("scan", "footer") else "png") for kind in VARIANTS}
            for term in case["keys"]:
                start = time.perf_counter()
                actual = query(p, t, docs, 100 + len(times), term, cached=True)
                times.append(round((time.perf_counter() - start) * 1000, 3))
                hits[term] = actual
                missing.extend((name, term) for name in sorted(expected - set(actual)))
                extra.extend((name, term) for name in sorted(set(actual) - expected))

    run_agent(exe, "--content-instant-agent", search)
    (work / "hits.json").write_text(json.dumps(dict(hits=hits, ms=times), ensure_ascii=False, indent=2), encoding="utf8")
    print("first/median ms", times[0], statistics.median(times), "misses", missing, "unexpected", extra)
    assert bodies["native.pdf"].strip() == "DigitalLayer" and bodies["logo.pdf"].strip() == "SmallLogo"
    for i in range(1, len(CASES) + 1):
        assert bodies[f"footer-{i}.pdf"].count("Page 1") == 1
    for name, body in bodies.items():
        if Path(name).stem.endswith("-2"):
            expected = "".join(CASES[1]["lines"]).replace("|", "")
            assert expected in "".join(body.split()), (name, body)
    assert not missing and not extra, (missing, extra)
    print("PASS", len(times) * len(VARIANTS), "file/term checks, table order, native and mixed PDFs")


if __name__ == "__main__":
    main()
