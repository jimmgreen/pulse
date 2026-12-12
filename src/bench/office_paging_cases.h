#pragma once

#include "../common/presentation_canvas.h"

// Included by preview_regression_test.cpp after the ZIP fixture helpers.
namespace {
void CheckOfficePaging(pulse_test::Host& host, const std::filesystem::path& dir) {
    namespace ipc = pulse::ipc;
    using pulse_test::Result;
    const auto request = [&](const std::filesystem::path& file, Result& result, uint32_t token = 0,
                             bool chunk = false) {
        result = {};
        return host.Request(file.wstring(), result, MAXDWORD, 2048, ipc::PreviewRequestKind::Content,
            ipc::kPreviewRequestFlagRichText | (chunk ? ipc::kPreviewRequestFlagStreamChunk : 0u), token) &&
            result.response.status == 0;
    };
    const auto replace = [&](const std::filesystem::path& path, const std::string& bytes) {
        const auto incoming = dir / L"incoming.zip";
        Write(incoming, bytes);
        std::filesystem::last_write_time(incoming, std::filesystem::last_write_time(path));
        const auto size = std::filesystem::file_size(path);
        if (size != std::filesystem::file_size(incoming)) {
            std::printf("replacement size mismatch: %llu vs %zu\n", size, bytes.size());
            return false;
        }
        if (MoveFileExW(incoming.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        std::printf("replacement failed: Win32 error %lu\n", GetLastError());
        return false;
    };
    const auto word = [](const std::string& body) {
        return ZipEntries({{"word/document.xml",
            "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
            "<w:body>" + body + "</w:body></w:document>"}});
    };
    const auto para = [](const std::string& s) { return "<w:p><w:r><w:t>" + s + "</w:t></w:r></w:p>"; };
    Result first, next, last;
    const auto doc = dir / L"pages.docx";
    std::string body;
    for (unsigned n = 1; n <= 551; ++n) {
        body += para("Token" + std::to_string(n) + ".");
        if (n != 250 && n != 300 && n != 301 && n != 550 && n != 551) continue;
        Write(doc, word(body + "<w:p/>"));
        const bool ok = request(doc, first) && first.response.kind == ipc::PreviewContentKind::Markdown;
        if (n <= 300) {
            Check(ok && !(first.response.flags & ipc::kPreviewFlagTruncated) &&
                  first.text.find(L"Token" + std::to_wstring(n) + L".") != std::wstring::npos,
                  "DOCX small and exact first batch have no empty continuation");
        } else {
            Check(ok && (first.response.flags & ipc::kPreviewFlagTruncated) &&
                  first.text.find(L"Token250.") != std::wstring::npos &&
                  first.text.find(L"Token251.") == std::wstring::npos &&
                  request(doc, next, 1, true) && next.text.find(L"Token251.") != std::wstring::npos &&
                  next.text.starts_with(n > 550 ? L"PULSEMDCHUNK\t1\nH\t1\t1\n" : L"PULSEMDCHUNK\t1\nH\t1\t0\n"),
                  "DOCX boundary has contiguous content and an exact continuation flag");
        }
    }
    Check(request(doc, last, 2, true) && last.text.find(L"Token551.") != std::wstring::npos &&
          last.text.find(L"M\tdocx\t0\n") == std::wstring::npos && last.text.find(L"M\tdocx\t") != std::wstring::npos &&
          request(doc, first, 1, true) && first.text == next.text,
          "DOCX last page supplies word count and repeated earlier page is stable");
    auto changed = body;
    changed.replace(changed.find("Token551."), 9, "Other551.");
    Check(replace(doc, word(changed + "<w:p/>")), "replace open DOCX preserving size and timestamp");
    Check(!request(doc, next, 2, true), "DOCX refuses to continue an obsolete cursor");
    Check(request(doc, last, 2, true) && last.text.find(L"Other551.") != std::wstring::npos &&
          last.text.find(L"Token551.") == std::wstring::npos,
          "DOCX reopens same-size replacement with original mtime");
    body.clear();
    for (unsigned n = 0; n < 1600; ++n)
        body += para("Row" + std::to_string(n) + "." + std::string(1600, 'x') + "中文🔍&amp;");
    Write(doc, word(body));
    bool complete = request(doc, first);
    std::wstring all = first.text;
    for (unsigned chunk = 1; complete && chunk <= 5; ++chunk) {
        complete = request(doc, next, chunk, true);
        all += next.text;
    }
    size_t pos = 0;
    for (unsigned n = 0; complete && n < 1600; ++n) {
        const auto expected = L"Row" + std::to_wstring(n) + L"." + std::wstring(1600, L'x') + L"中文🔍&";
        pos = all.find(L"Row", pos);
        complete = pos != std::wstring::npos && all.compare(pos, expected.size(), expected) == 0;
        if (complete) pos += expected.size();
    }
    Check(complete && all.find(L"Row", pos) == std::wstring::npos &&
          next.text.starts_with(L"PULSEMDCHUNK\t1\nH\t5\t0\n"),
          "DOCX reads every paragraph beyond one payload, including split UTF-8 and entities");
    Write(doc, word(para(std::string(199999, 'a') + "🔍TailAfterLongRun") +
                    "<w:del>" + para("Removed") + "</w:del>" + para("EndMarker")));
    Check(request(doc, first) && first.text.find(L"🔍TailAfterLongRun") != std::wstring::npos &&
          first.text.find(L"Removed") == std::wstring::npos && first.text.find(L"EndMarker") != std::wstring::npos,
          "DOCX preserves surrogate pair and text after oversized run, omits deleted paragraph");

    Write(doc, word(para("Lead") + "<w:p><w:pPr><w:jc w:val=\"center\"/></w:pPr>"
        "<w:r><w:rPr><w:rFonts w:ascii=\"Arial\"/><w:b/><w:color w:val=\"185089\"/>"
        "<w:sz w:val=\"36\"/><w:highlight w:val=\"yellow\"/></w:rPr><w:t>Title</w:t></w:r></w:p>"
        "<w:tbl><w:tr><w:tc><w:tcPr><w:shd w:fill=\"ECF5FA\"/></w:tcPr>" +
        para("Revenue") + "</w:tc></w:tr></w:tbl>"));
    Check(request(doc, first) && first.text.find(L"0,5,1,,185089,FFFF00,36,Arial;\t1\t") != std::wstring::npos &&
          first.text.find(L"\tECF5FA\n") != std::wstring::npos, "DOCX delivers size, font, color, highlight, alignment and cell fill");
    Write(doc, word("<w:tbl><w:tr><w:tc>" + para(std::string(220000, 'j') + "TailCell🔍") +
                    "</w:tc><w:tc>" + para("NextCell") + "</w:tc></w:tr></w:tbl>"));
    Check(request(doc, first) && std::count(first.text.begin(), first.text.end(), L'j') == 220000 &&
          first.text.find(L"TailCell🔍") < first.text.find(L"NextCell") &&
          first.text.find(L"NextCell") != std::wstring::npos, "DOCX split table cell retains reading order");
    Write(doc, ZipEntries({
        {"word/document.xml", "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
             "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\"><w:body>" +
             para("VisibleBody") + "<w:sectPr><w:headerReference w:type=\"default\" r:id=\"h\"/>"
             "<w:headerReference w:type=\"first\" r:id=\"unused\"/><w:footerReference w:type=\"default\" r:id=\"f\"/>"
             "</w:sectPr></w:body></w:document>"},
        {"word/_rels/document.xml.rels", "<Relationships>"
             "<Relationship Id=\"h\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"top.xml\"/>"
             "<Relationship Id=\"unused\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"omit.xml\"/>"
             "<Relationship Id=\"f\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/footer\" Target=\"end.xml\"/>"
             "</Relationships>"},
        {"word/top.xml", "<w:hdr>" + para("HeaderOnly") + "</w:hdr>"},
        {"word/omit.xml", "<w:hdr>" + para("InactiveHeader") + "</w:hdr>"},
        {"word/end.xml", "<w:ftr>" + para("FooterOnly") + "</w:ftr>"}}));
    Check(request(doc, first) && first.text.find(L"HeaderOnly") < first.text.find(L"VisibleBody") &&
          first.text.find(L"VisibleBody") < first.text.find(L"FooterOnly") &&
          first.text.find(L"FooterOnly") != std::wstring::npos && first.text.find(L"InactiveHeader") == std::wstring::npos,
          "DOCX referenced default header and footer surround text, inactive first-page header stays hidden");
    const auto xlsx = dir / L"shared.xlsx";
    std::string sheet = "<x:worksheet xmlns:x=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\"><x:sheetData>";
    std::string strings = "<sst><si/><si><r><t>R&amp;</t></r><r><t>D</t></r><rPh sb=\"0\" eb=\"1\"><t>phonetic</t></rPh></si>";
    for (int i = 2; i <= 1005; ++i) strings += "<si><t>Value" + std::to_string(i) + ".</t></si>";
    strings += "</sst>";
    for (int i = 1; i <= 1005; ++i) {
        const auto row = std::to_string(i);
        sheet += "<x:row r=\"" + row + "\"><x:c r=\"A" + row + "\" t=\"s\"><x:v>" + row + "</x:v></x:c></x:row>";
    }
    sheet += "</x:sheetData></x:worksheet>";
    const auto book = [&](const std::string& values) {
        return ZipEntries({
            {"xl/workbook.xml", "<workbook xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
                "<sheets><sheet name=\"Budget\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>"},
            {"xl/_rels/workbook.xml.rels", "<Relationships><Relationship Id=\"rId1\" "
                "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
                "Target=\"worksheets/sheet1.xml\"/></Relationships>"},
            {"xl/worksheets/sheet1.xml", sheet}, {"xl/sharedStrings.xml", values}});
    };
    Write(xlsx, book(strings));
    Check(request(xlsx, first) && first.response.kind == ipc::PreviewContentKind::Table &&
          first.text.find(L"R&D") != std::wstring::npos && first.text.find(L"phonetic") == std::wstring::npos &&
          first.text.find(L"Value1000.") != std::wstring::npos && first.text.find(L"Value1001.") == std::wstring::npos,
          "XLSX namespace-prefixed rows retain shared rich text, skip phonetic guides and respect empty indices");
    Check(request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) &&
          next.text.find(L"Value1001.") != std::wstring::npos && next.text.find(L"Value1005.") != std::wstring::npos,
          "XLSX prefixed sheet continues after row 1000 through the final string");
    strings.replace(strings.find("Value1000."), 10, "Fresh1000.");
    Check(replace(xlsx, book(strings)) && request(xlsx, first) && first.text.find(L"Fresh1000.") != std::wstring::npos,
          "XLSX same-size replacement invalidates shared strings and underlying ZIP");
    strings.replace(strings.find("Value1001."), 10, "Fresh1001.");
    Check(replace(xlsx, book(strings)) && request(xlsx, first) &&
          request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) &&
          next.text.find(L"Fresh1001.") != std::wstring::npos && next.text.find(L"Value1001.") == std::wstring::npos,
          "XLSX allows save over a paused worksheet and reads the new shared strings");

    const std::string rich = "<r><rPr><b/><sz val=\"15\"/><color rgb=\"FFD62349\"/></rPr><t>🔍A</t></r>"
                             "<r><rPr><i/><u/><color rgb=\"FF00705C\"/></rPr><t>Done</t></r>";
    sheet = "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is>" + rich + "</is></c></row>";
    for (int i = 2; i <= 1000; ++i) {
        const auto n = std::to_string(i);
        sheet += "<row r=\"" + n + "\"><c r=\"A" + n + "\"><v>1</v></c></row>";
    }
    sheet += "<row r=\"1001\"><c r=\"A1001\" t=\"s\"><v>0</v></c></row></sheetData></worksheet>";
    Write(xlsx, book("<sst><si>" + rich + "</si></sst>"));
    const auto has_runs = [](const Result& r) {
        return r.text.find(L"🔍ADone") != std::wstring::npos &&
            r.text.find(L"U\t0\t0\t0\t3\t150\t8\tFFD62349\t") != std::wstring::npos &&
            r.text.find(L"U\t0\t0\t3\t4\t0\t3\tFF00705C\t") != std::wstring::npos;
    };
    Check(request(xlsx, first) && has_runs(first) &&
          request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) && has_runs(next),
          "XLSX inline and continued shared runs retain UTF-16 ranges, size, weight, color and underline");

    // Five wide columns exceed the response size well before the row limit.
    // The first row that does not fit must be returned by the next request.
    sheet = "<worksheet><sheetData>";
    for (int i = 1; i <= 1020; ++i) {
        const auto number = std::to_string(i);
        sheet += "<row r=\"" + number + "\"><c r=\"A" + number +
                 "\" t=\"inlineStr\"><is><t>Wide" + number + ".</t></is></c>";
        for (char col = 'B'; col <= 'F'; ++col)
            sheet += std::string("<c r=\"") + col + number + "\" t=\"s\"><v>0</v></c>";
        sheet += "</row>";
    }
    sheet += "</sheetData></worksheet>";
    Write(xlsx, book("<sst><si><t>" + std::string(1000, 'a') + "</t></si></sst>"));
    bool ordered = request(xlsx, first);
    size_t expected = 1;
    for (unsigned page = 0; ordered && page < 8; ++page) {
        if (page && !request(xlsx, first, ipc::PackStreamSheetChunk(0, page), true)) {
            ordered = false;
            break;
        }
        size_t offset = 0;
        while ((offset = first.text.find(L"Wide", offset)) != std::wstring::npos) {
            const auto marker = L"Wide" + std::to_wstring(expected++) + L".";
            if (first.text.compare(offset, marker.size(), marker) != 0) { ordered = false; break; }
            offset += marker.size();
        }
        if (!page && (expected == 1 || expected > 1001)) ordered = false;
        if (expected == 1021) break;
    }
    Check(ordered && expected == 1021, "XLSX payload budget resumes at first unsent row without gaps or duplicates");

    std::string styled = "<worksheet><sheetData>";
    for (int i = 1; i <= 1001; ++i) {
        const auto n = std::to_string(i);
        styled += "<row r=\"" + n + "\" ht=\"36\" customHeight=\"1\"><c r=\"A" + n +
                  "\" s=\"1\"><v>" + n + "</v></c></row>";
    }
    styled += "</sheetData></worksheet>";
    Write(xlsx, ZipEntries({
        {"xl/workbook.xml", "<workbook xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
            "<sheets><sheet name=\"Font\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>"},
        {"xl/_rels/workbook.xml.rels", "<Relationships><Relationship Id=\"rId1\" "
            "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
            "Target=\"worksheets/sheet1.xml\"/></Relationships>"},
        {"xl/styles.xml", "<styleSheet><fonts><font/><font><name val=\"Arial\"/><sz val=\"18\"/>"
            "<i/><u/><strike/></font></fonts><borders><border/><border><bottom style=\"double\">"
            "<color rgb=\"FF2277AA\"/></bottom></border></borders><cellXfs><xf/><xf fontId=\"1\" borderId=\"1\">"
            "<alignment wrapText=\"1\" vertical=\"top\" horizontal=\"center\"/></xf></cellXfs></styleSheet>"},
        {"xl/worksheets/sheet1.xml", styled}}));
    const auto has_format = [](const Result& r) {
        return r.text.find(L"Y\t1\t180\t31\t16384\t") != std::wstring::npos &&
               r.text.find(L"\tFF2277AA\tArial\n") != std::wstring::npos &&
               r.text.find(L"B\t0\t0\t0\t1\n") != std::wstring::npos && r.text.find(L"D\t0\t360\n") != std::wstring::npos;
    };
    Check(request(xlsx, first) && has_format(first) &&
          request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) && has_format(next),
          "XLSX first and continued pages preserve typeface, wrap, decoration, double border and height");

    const auto deck = dir / L"background.pptx";
    std::string bmp(70, '\0');
    bmp[0] = 'B'; bmp[1] = 'M'; bmp[2] = 70; bmp[10] = 54; bmp[14] = 40;
    bmp[18] = 2; bmp[22] = 2; bmp[26] = 1; bmp[28] = 24;
    for (int i : {54, 57, 62, 65}) bmp[i] = static_cast<char>(0xff);
    Write(deck, ZipEntries({
        {"_rels/.rels", "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
            "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" "
            "Target=\"ppt/presentation.xml\"/></Relationships>"},
        {"ppt/presentation.xml", "<p:presentation xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
            "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
            "<p:sldIdLst><p:sldId id=\"256\" r:id=\"rId1\"/></p:sldIdLst>"
            "<p:sldSz cx=\"12192000\" cy=\"6858000\"/></p:presentation>"},
        {"ppt/_rels/presentation.xml.rels", "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship Id=\"rId1\" "
            "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" "
            "Target=\"slides/slide1.xml\"/></Relationships>"},
        {"ppt/slides/slide1.xml", "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
            "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" "
            "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
            "<p:cSld><p:bg><p:bgPr><a:blipFill><a:blip r:embed=\"art\"/><a:stretch><a:fillRect/>"
            "</a:stretch></a:blipFill></p:bgPr></p:bg><p:spTree/></p:cSld></p:sld>"},
        {"ppt/slides/_rels/slide1.xml.rels", "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship Id=\"art\" "
            "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/image\" "
            "Target=\"../media/art.bmp\"/></Relationships>"}, {"ppt/media/art.bmp", bmp}}));
    Check(request(deck, first) && first.text.find(L",32,") != std::wstring::npos,
          "PPTX background-only slide includes initial image");
    Check(request(deck, next, pulse::preview::SlideCanvasToken(0, 2048), true) && !next.text.empty(),
          "PPTX background-only slide creates 2048 px refinement");
    Check(!next.text.empty() && request(next.text, last) && last.response.width == 2048 && last.response.height == 1152,
          "PPTX cached PNG can be read at requested dimensions");
    if (last.response.width != 2048 || last.response.height != 1152)
        std::printf("canvas: %ux%u, errors: %ls %ls %ls\n", last.response.width, last.response.height,
                    first.error.c_str(), next.error.c_str(), last.error.c_str());
    Check(last.response.width == 2048 && last.response.height == 1152 &&
          last.pixels.size() == 4 * 2048 * 1152 && last.pixels[4 * 2048 * 576 + 4096] > 240 &&
          last.pixels[4 * 2048 * 576 + 4098] < 20,
          "PPTX background-only slide has a readable full-color high-resolution canvas");
}
} // namespace
