#pragma once

// Included after the Office ZIP fixture helpers.
namespace {
template <class Request>
void CheckOfficeFormulas(const Request& request, const std::filesystem::path& dir) {
    using pulse_test::Result;
    const auto file = dir / L"reference-chain.xlsx";
    Write(file, ZipEntries({
        {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <sheets><sheet name="Summary" sheetId="1" r:id="a"/>
            <sheet name="原料 表" sheetId="2" r:id="b"/>
            <sheet name="O'Brien" sheetId="3" state="hidden" r:id="c"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels", R"(<Relationships>
            <Relationship Id="a" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
                Target="worksheets/sheet1.xml"/>
            <Relationship Id="b" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
                Target="worksheets/sheet2.xml"/>
            <Relationship Id="c" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
                Target="worksheets/sheet3.xml"/></Relationships>)"},
        {"xl/worksheets/sheet1.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="A1"><f>B1002+1</f></c><c r="B1"><f>AVERAGE('O''Brien'!$B1:B$3)</f></c>
                <c r="C1"><f>IF('原料 表'!A1&gt;5,"OK","No")</f></c>
                <c r="D1"><f>SUM('原料 表'!A1:A2,'原料 表'!C2,2)</f></c></row>
            <row r="2"><c r="A2"><f>'原料 表'!D3</f></c><c r="B2"><f>SUM('[external.xlsx]原料 表'!A1:A2)</f></c>
                <c r="C2"><f>Missing!A1</f></c><c r="D2"><f>'原料 表'!A2+500</f><v>77</v></c>
                <c r="E2"><f>D2+3</f></c><c r="F2"><f>'原料 表'!E1</f></c></row>
            <row r="1002"><c r="B1002"><f>'原料 表'!$C$2*2</f></c></row>
            </sheetData></worksheet>)"},
        {"xl/worksheets/sheet2.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="A1"><v>12</v></c><c r="E1" t="e"><v>#N/A</v></c></row>
            <row r="2"><c r="A2"><v>8</v></c><c r="C2"><f>SUM(A1:A2)</f></c></row>
            <row r="3"><c r="D3"><f>Summary!A2+1</f></c></row></sheetData></worksheet>)"},
        {"xl/worksheets/sheet3.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="B1"><v>90</v></c></row><row r="2"><c r="B2"><v>30</v></c></row>
            <row r="3"><c r="B3"><v>15</v></c></row></sheetData></worksheet>)"}}));
    Result packet;
    const auto has = [&](std::wstring_view s) { return packet.text.find(s) != std::wstring::npos; };
    Check(request(file, packet) && has(L"\nR\t=B1002+1\t") &&
          has(L"\nV\t0\t0\t41\n") && has(L"\nV\t0\t1\t45\n") && has(L"\nV\t0\t2\tOK\n") &&
          has(L"\nV\t0\t3\t42\n"),
          "XLSX resolves cross-page chains, quoted hidden sheets and mixed-sheet aggregates");
    Check(has(L"='原料 表'!D3\t=SUM('[external.xlsx]原料 表'!A1:A2)\t=Missing!A1\t77\t=D2+3") &&
          !has(L"\nV\t1\t0\t") && !has(L"\nV\t1\t1\t") && !has(L"\nV\t1\t2\t") &&
          !has(L"\nV\t1\t3\t") && !has(L"\nV\t1\t5\t") && has(L"\nV\t1\t4\t80\n"),
          "XLSX preserves cached values and refuses circular, external, missing and error inputs");
    Check(request(file, packet, pulse::ipc::PackStreamSheetChunk(0, 1), true) &&
          has(L"='原料 表'!$C$2*2") && has(L"\nV\t1\t1\t40\n"),
          "XLSX resolves the same cross-sheet reference on its own continuation page");
}
} // namespace
