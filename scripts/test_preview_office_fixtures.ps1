param([Parameter(Mandatory=$true)][string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
if (Get-Process WINWORD,POWERPNT,EXCEL -ErrorAction SilentlyContinue) {
    throw 'Close any Word, PowerPoint or Excel session before running this isolated fixture generator.'
}
if (Test-Path -LiteralPath $OutputDirectory) { throw 'Use a new output directory.' }
$root = (New-Item -ItemType Directory -Path $OutputDirectory).FullName
$word = $doc = $ppt = $deck = $excel = $book = $null
try {
    $word = New-Object -ComObject Word.Application
    $word.Visible = $false
    $word.DisplayAlerts = 0
    $doc = $word.Documents.Add()
    $sel = $word.Selection
    $sel.TypeText('Office Fidelity Test: PageOneAnchor')
    $sel.TypeParagraph()
    $sel.TypeText('BeforeManualBreak')
    $sel.InsertBreak(7)
    $sel.TypeText('PageTwoAnchor: after a manual page break.')
    $fn = $doc.Footnotes.Add($doc.Range(21, 21), [Type]::Missing, 'FootnoteUniquePulseContent')
    $doc.SaveAs2((Join-Path $root 'word-fixture.docx'), 12)
    $doc.ExportAsFixedFormat((Join-Path $root 'word-reference.pdf'), 17)
    $doc.Close(0); $doc = $null
    $word.Quit(0); $word = $null

    $ppt = New-Object -ComObject PowerPoint.Application
    $ppt.DisplayAlerts = 1
    $deck = $ppt.Presentations.Add(0)
    $slide = $deck.Slides.Add(1, 12)
    $label = $slide.Shapes.AddTextbox(1, 44, 25, 400, 32)
    $label.TextFrame.TextRange.Text = 'SlideBodyAnchor'
    $deck.SaveAs((Join-Path $root 'slides-fixture.pptx'), 24)
    $deck.SaveAs((Join-Path $root 'slides-reference.pdf'), 32)
    $deck.Close(); $deck = $null
    $ppt.Quit(); $ppt = $null

    # Create a deterministic embedded chart without launching an Office chart editor.
    @'
import sys
from openpyxl import Workbook
from openpyxl.chart import BarChart, Reference

book = Workbook()
sheet = book.active
for row in [('SeriesAnchor',), (2,), (7,), (3,)]:
    sheet.append(row)
chart = BarChart()
chart.title = 'ChartUniquePulseTitle'
chart.add_data(Reference(sheet, min_col=1, min_row=1, max_row=4), titles_from_data=True)
sheet.add_chart(chart, 'C2')
sheet.print_area = 'A1:K22'
sheet.sheet_properties.pageSetUpPr.fitToPage = True
sheet.page_setup.fitToWidth = 1
sheet.page_setup.fitToHeight = 1
book.save(sys.argv[1])
'@ | python - (Join-Path $root 'chart-fixture.xlsx')
    if ($LASTEXITCODE) { throw 'Could not create chart workbook (Python/openpyxl required).' }
    $excel = New-Object -ComObject Excel.Application
    $excel.Visible = $false
    $excel.DisplayAlerts = $false
    $book = $excel.Workbooks.Open((Join-Path $root 'chart-fixture.xlsx'), 0, $true)
    $book.ExportAsFixedFormat(0, (Join-Path $root 'chart-reference.pdf'))
} finally {
    if ($null -ne $doc) { $doc.Close(0) }
    if ($null -ne $word) { $word.Quit(0) }
    if ($null -ne $deck) { $deck.Close() }
    if ($null -ne $ppt) { $ppt.Quit() }
    if ($null -ne $book) { $book.Close($false) }
    if ($null -ne $excel) { $excel.Quit() }
}
Get-ChildItem -LiteralPath $root | Select-Object Name,Length
