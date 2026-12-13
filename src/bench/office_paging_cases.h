#pragma once

#include "../common/presentation_canvas.h"
#include "../common/worksheet_drawings.h"
#include "office_formula_cases.h"
#include "office_vector_cases.h"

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
    CheckOfficeFormulas(request, dir);
    CheckOfficeVectorDrawings(request, dir);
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
    Write(doc, word("<w:p><w:r><w:t>ColumnOne</w:t><w:br w:type=\"column\"/>"
                    "<w:t>ColumnTwo</w:t></w:r></w:p><w:sectPr><w:cols w:equalWidth=\"0\" w:sep=\"1\">"
                    "<w:col w:w=\"3000\" w:space=\"600\"/><w:col w:w=\"6000\"/></w:cols></w:sectPr>"));
    Check(request(doc, first) && first.text.find(L"\t2\t600\t1\t3000,6000\t600,0\n") != std::wstring::npos &&
          first.text.find(L"ColumnOne") < first.text.find(L"ColumnTwo") &&
          first.text.find(L"ColumnTwo") != std::wstring::npos &&
          first.text.find(L"\tcolumn\t") != std::wstring::npos,
          "DOCX explicit break preserves both runs, unequal column widths, spacing and separator");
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
    const auto boxes = dir / L"choices.docx";
    Write(boxes, word(R"(<w:p xmlns:mc="http://schemas.openxmlformats.org/markup-compatibility/2006"
        xmlns:v="urn:schemas-microsoft-com:vml" xmlns:future="urn:future"><w:r>
        <mc:AlternateContent><mc:Choice Requires="future"><w:drawing/></mc:Choice>
        <mc:Fallback><w:pict><v:shape><v:textbox><w:txbxContent>)" + para("FallbackOnly") +
        R"(</w:txbxContent></v:textbox></v:shape></w:pict></mc:Fallback></mc:AlternateContent>
        <mc:AlternateContent><mc:Choice Requires="v"><w:pict><v:shape><v:textbox><w:txbxContent>)" +
        para("PrimaryBox") + R"(</w:txbxContent></v:textbox></v:shape></w:pict></mc:Choice>
        <mc:Fallback><w:pict><v:shape><v:textbox><w:txbxContent>)" + para("IgnoredBox") +
        "</w:txbxContent></v:textbox></v:shape></w:pict></mc:Fallback></mc:AlternateContent></w:r></w:p>"));
    Check(request(boxes, first) && first.text.find(L"FallbackOnly") < first.text.find(L"PrimaryBox") &&
          first.text.find(L"PrimaryBox") != std::wstring::npos && first.text.find(L"IgnoredBox") == std::wstring::npos,
          "DOCX falls back from unsupported drawing content and reads just one renderable branch");
    const auto group_box = dir / L"vml-group.docx";
    Write(group_box, word(R"(<w:p><w:r><w:pict xmlns:v="urn:schemas-microsoft-com:vml">
        <v:group style="position:absolute;left:10pt;top:20pt;width:200pt;height:100pt"
                 coordorigin="100,200" coordsize="1000,500">
        <v:shape style="left:200;top:250;width:50%;height:100" fillcolor="#113355"
                 strokecolor="#ABCDEF" strokeweight="1.5pt"><v:textbox inset="2pt,1pt,2pt,1pt">
        <w:txbxContent>)" + para("FirstBox") + para("NextBox") +
        "</w:txbxContent></v:textbox></v:shape></v:group></w:pict></w:r></w:p>" + para("Outside")));
    Check(request(group_box, first) &&
          first.text.find(L"L\tfloat\t1270000\t254000\t381000\t381000\t") != std::wstring::npos &&
          first.text.find(L"\t113355\tABCDEF\t19050\t\t25400\t12700\t25400\t12700") != std::wstring::npos &&
          first.text.find(L"FirstBox\\nNextBox") < first.text.find(L"Outside") &&
          first.text.find(L"Outside") != std::wstring::npos &&
          first.text.find(L"L\tfloat") == first.text.rfind(L"L\tfloat"),
          "DOCX grouped textbox applies the group origin, percentage extent and inset to both paragraphs");
    const auto merge_doc = dir / L"merge.docx";
    std::string merge_rows;
    for (unsigned i = 0; i < 249; ++i)
        merge_rows += "<w:tr><w:tc>" + para("Left") + "</w:tc><w:tc>" + para("Right") + "</w:tc></w:tr>";
    Write(merge_doc, word("<w:tbl>" + merge_rows +
        R"(<w:tr><w:tc><w:tcPr><w:vMerge w:val="restart"/></w:tcPr>)" + para("MergeAnchor") +
        "</w:tc><w:tc>" + para("Row250") + "</w:tc></w:tr>"
        "<w:tr><w:tc><w:tcPr><w:vMerge/></w:tcPr><w:p/></w:tc><w:tc>" + para("Row251") + "</w:tc></w:tr>"
        "<w:tr><w:tc><w:tcPr><w:vMerge/></w:tcPr>" + para("KeepThisValue") + "</w:tc><w:tc><w:p/></w:tc></w:tr></w:tbl>"));
    Check(request(merge_doc, first) && first.text.find(L"MergeAnchor") != std::wstring::npos &&
          first.text.find(L"\t1\t1\n") != std::wstring::npos && first.text.find(L"\t1\t2\n") != std::wstring::npos &&
          first.text.find(L"\t\tv\n") != std::wstring::npos && first.text.find(L"Row251") != std::wstring::npos &&
          first.text.find(L"KeepThisValue") != std::wstring::npos,
          "DOCX vertical merge crosses the 250-row table batch without hiding a populated continuation");
    Write(doc, word("<w:p><w:r><w:t>BeforePage</w:t><w:br w:type=\"page\"/>"
        "<w:t>AfterPage</w:t></w:r></w:p>"
        "<w:p><w:pPr><w:pageBreakBefore w:val=\"0\"/></w:pPr><w:r><w:t>SamePage</w:t></w:r></w:p>"
        "<w:p><w:pPr><w:pageBreakBefore/></w:pPr><w:r><w:t>AnotherPage</w:t></w:r></w:p>"
        "<w:p><w:r><w:br w:type=\"page\"/></w:r></w:p>"));
    const bool pages = request(doc, first);
    const auto page1 = first.text.find(L"B\tr\tpage\t");
    const auto page2 = first.text.find(L"B\tr\tpage\t", page1 + 1);
    Check(pages && first.text.find(L"BeforePage") < page1 && page1 < first.text.find(L"AfterPage") &&
          first.text.find(L"SamePage") < page2 && page2 < first.text.find(L"AnotherPage") &&
          first.text.find(L"AnotherPage") != std::wstring::npos &&
          first.text.find(L"B\tr\tpage\t", page2 + 1) == std::wstring::npos,
          "DOCX explicit and paragraph page breaks separate content without trailing blank pages");
    Write(doc, word("<w:p><w:r><w:t>FirstEnd</w:t><w:lastRenderedPageBreak/><w:t>SecondStart</w:t>"
                    "<w:br w:type=\"page\"/><w:lastRenderedPageBreak/><w:t>ThirdStart</w:t></w:r></w:p>"
                    "<w:tbl><w:tr><w:trPr><w:tblHeader/></w:trPr><w:tc>" + para("Heading") +
                    "</w:tc></w:tr><w:tr><w:tc>" + para("RowOne") + "</w:tc></w:tr>"
                    "<w:tr><w:tc><w:p><w:r><w:lastRenderedPageBreak/><w:t>RowTwo</w:t></w:r></w:p></w:tc>"
                    "</w:tr></w:tbl>"));
    const bool saved_breaks = request(doc, first);
    const auto p2 = first.text.find(L"B\tr\tpage\t");
    const auto p3 = first.text.find(L"B\tr\tpage\t", p2 + 1);
    Check(saved_breaks && first.text.find(L"FirstEnd") < p2 && p2 < first.text.find(L"SecondStart") &&
          first.text.find(L"SecondStart") < p3 && p3 < first.text.find(L"ThirdStart") &&
          first.text.find(L"ThirdStart") != std::wstring::npos &&
          first.text.find(L"B\tr\tpage\t", p3 + 1) == std::wstring::npos,
          "DOCX saved breaks divide a run and do not double an adjacent explicit page break");
    Check(saved_breaks && first.text.find(L"\nR\theader\n") < first.text.find(L"Heading") &&
          first.text.find(L"Heading") < first.text.find(L"RowOne") &&
          first.text.find(L"RowOne") < first.text.find(L"\nR\tpage\n") &&
          first.text.find(L"\nR\tpage\n") < first.text.find(L"RowTwo") &&
          first.text.find(L"RowTwo") != std::wstring::npos,
          "DOCX passes saved row boundaries and a distinct repeat-header flag");
    Write(doc, ZipEntries({
        {"word/document.xml", "<w:document><w:body>" + para("Start") +
            "<w:p><w:pPr><w:pStyle w:val=\"Chapter\"/></w:pPr><w:r><w:t>ChapterTitle</w:t></w:r></w:p>"
            "</w:body></w:document>"},
        {"word/styles.xml", "<w:styles><w:latentStyles><w:lsdException w:name=\"Ignore\"/></w:latentStyles>"
            "<w:style w:styleId=\"Base\"><w:tblStylePr><w:tcPr><w:shd w:fill=\"FF0000\"/></w:tcPr></w:tblStylePr>"
            "<w:tblStylePr><!-- </w:tblStylePr> --><w:rPr><w:i/></w:rPr></w:tblStylePr>"
            "<w:pPr><w:pageBreakBefore/></w:pPr><w:rPr><w:b/><w:color w:val=\"008855\"/></w:rPr></w:style>"
            "<w:style w:styleId=\"Chapter\"><w:basedOn w:val=\"Base\"/></w:style></w:styles>"}}));
    Check(request(doc, first) && first.text.find(L"B\tr\tpage\t") < first.text.find(L"ChapterTitle") &&
          first.text.find(L"0,12,1,,008855,") != std::wstring::npos && first.text.find(L"FF0000") == std::wstring::npos,
          "DOCX inherited page and run styles survive ignored table properties and a misleading XML comment");
    const auto with_margins = [&](const std::string& content) { return ZipEntries({
        {"word/document.xml", "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
             "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\"><w:body>" +
             content + "<w:sectPr><w:headerReference w:type=\"default\" r:id=\"h\"/>"
             "<w:headerReference w:type=\"first\" r:id=\"unused\"/><w:footerReference w:type=\"default\" r:id=\"f\"/>"
             "</w:sectPr></w:body></w:document>"},
        {"word/_rels/document.xml.rels", "<Relationships>"
             "<Relationship Id=\"h\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"top.xml\"/>"
             "<Relationship Id=\"unused\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"omit.xml\"/>"
             "<Relationship Id=\"f\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/footer\" Target=\"end.xml\"/>"
             "</Relationships>"},
        {"word/top.xml", "<w:hdr>" + para("HeaderOnly") + "</w:hdr>"},
        {"word/omit.xml", "<w:hdr>" + para("InactiveHeader") + "</w:hdr>"},
        {"word/end.xml", "<w:ftr>" + para("FooterOnly") + "</w:ftr>"}}); };
    Write(doc, with_margins(para("VisibleBody")));
    Check(request(doc, first) && first.text.find(L"HeaderOnly") < first.text.find(L"VisibleBody") &&
          first.text.find(L"VisibleBody") < first.text.find(L"FooterOnly") &&
          first.text.find(L"FooterOnly") != std::wstring::npos && first.text.find(L"InactiveHeader") == std::wstring::npos,
          "DOCX referenced default header and footer surround text, inactive first-page header stays hidden");
    body.clear();
    for (int n = 0; n < 355; ++n) body += para("Part" + std::to_string(n));
    Write(doc, with_margins(body));
    Check(request(doc, first) && first.text.find(L"HeaderOnly") == std::wstring::npos &&
          request(doc, last, 1, true) && last.text.find(L"\nA\theader\tbegin\n") < last.text.find(L"HeaderOnly") &&
          last.text.find(L"HeaderOnly") < last.text.find(L"\nA\theader\tend\n") &&
          last.text.find(L"\nA\theader\tend\n") < last.text.find(L"Part354") &&
          last.text.find(L"Part354") < last.text.find(L"FooterOnly") && last.text.find(L"FooterOnly") != std::wstring::npos &&
          last.text.find(L"InactiveHeader") == std::wstring::npos,
          "DOCX final section supplies the active header as a prefix and keeps the footer after the body");
    Check(request(doc, next) && first.text == next.text && request(doc, next, 1, true) && next.text == last.text,
          "DOCX cached first response replays the exact continuation and late header");
    auto revised = body;
    revised.replace(revised.find("Part0"), 5, "Edit0");
    Check(replace(doc, with_margins(revised)) && request(doc, next) &&
          next.text.find(L"Edit0") != std::wstring::npos && next.text.find(L"Part0") == std::wstring::npos,
          "DOCX same-size replacement invalidates first response even with an unchanged mtime");
    const auto section = [](const std::string& refs) {
        return "<w:p><w:pPr><w:sectPr><w:type w:val=\"continuous\"/>" + refs +
               "</w:sectPr></w:pPr></w:p>";
    };
    const auto running = [](const std::string& id) {
        return "<w:headerReference w:type=\"default\" r:id=\"" + id + "\"/>";
    };
    Write(doc, ZipEntries({
        {"word/document.xml", "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
            "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\"><w:body>" +
            para("Body1") + section(running("a")) + para("Body2") +
            section(running("b") + "<w:footerReference w:type=\"default\" r:id=\"tail\"/>") +
            para("Linked3") + section("") + para("Cover4") +
            section("<w:titlePg/><w:headerReference w:type=\"first\" r:id=\"first\"/>") +
            para("Body5") + "<w:sectPr>" + running("ext") + "</w:sectPr></w:body></w:document>"},
        {"word/_rels/document.xml.rels", "<Relationships>"
            "<Relationship Id=\"a\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"one.xml\"/>"
            "<Relationship Id=\"b\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"two.xml\"/>"
            "<Relationship Id=\"first\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" Target=\"first.xml\"/>"
            "<Relationship Id=\"tail\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/footer\" Target=\"tail.xml\"/>"
            "<Relationship Id=\"ext\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" "
            "TargetMode=\"External\" Target=\"ignore.xml\"/></Relationships>"},
        {"word/one.xml", "<w:hdr>" + para("SectionOne") + "</w:hdr>"},
        {"word/two.xml", "<w:hdr>" + para("SectionTwo") + "</w:hdr>"},
        {"word/first.xml", "<w:hdr>" + para("CoverTitle") + "</w:hdr>"},
        {"word/tail.xml", "<w:ftr>" + para("SecondEnd") + "</w:ftr>"},
        {"word/ignore.xml", "<w:hdr>" + para("ExternalHeader") + "</w:hdr>"}}));
    bool ordered_sections = request(doc, first);
    size_t cursor = 0;
    for (const auto marker : {L"SectionOne", L"Body1", L"SectionTwo", L"Body2", L"SecondEnd",
                              L"Linked3", L"CoverTitle", L"Cover4", L"Body5"}) {
        const auto found = first.text.find(marker, cursor);
        if (found == std::wstring::npos) { ordered_sections = false; break; }
        cursor = found + 1;
    }
    Check(ordered_sections && first.text.find(L"SectionTwo") == first.text.rfind(L"SectionTwo") &&
          first.text.find(L"ExternalHeader") == std::wstring::npos && first.text.find(L"B\tr\tpage\t") == std::wstring::npos,
          "DOCX continuous sections keep changed margins in order, inherit once, and reject an external header");

    const auto paper = dir / L"paper.docx";
    Write(paper, ZipEntries({
        {"word/document.xml", R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
            <w:body><w:p><w:pPr><w:keepNext/><w:keepLines/><w:widowControl w:val="off"/>
            <w:spacing w:before="120" w:after="240" w:line="360" w:lineRule="exact"/></w:pPr>
            <w:r><w:t>BudgetTitle</w:t></w:r></w:p><w:p><w:r><w:t>BudgetBody</w:t></w:r></w:p>
            <w:sectPr><w:pgSz w:w="10200" w:h="5040"/><w:pgMar w:left="720" w:top="700"
            w:right="680" w:bottom="660"/></w:sectPr></w:body></w:document>)"}}));
    Check(request(paper, first) && first.text.find(L"L\tpage\t10200\t5040\t720\t700\t680\t660\t") <
          first.text.find(L"L\tpara\t3\t120\t240\t360\t1\n") &&
          first.text.find(L"L\tpara\t3\t120\t240\t360\t1\n") < first.text.find(L"BudgetTitle") &&
          first.text.find(L"BudgetTitle") < first.text.find(L"BudgetBody") &&
          first.text.find(L"BudgetBody") != std::wstring::npos,
          "DOCX late paper geometry precedes the text and keeps paragraph spacing and pagination flags");

    const auto striped = dir / L"striped.docx";
    const auto stripe_table = [&](unsigned count) {
        std::string rows;
        for (unsigned i = 1; i <= count; ++i) {
            rows += "<w:tr><w:tc>";
            if (i == 4) rows += "<w:tcPr><w:shd w:fill=\"992211\"/></w:tcPr>";
            rows += para("Row" + std::to_string(i)) + "</w:tc></w:tr>";
        }
        const std::string ns = " xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">";
        Write(striped, ZipEntries({
            {"word/document.xml", "<w:document" + ns + "<w:body><w:tbl><w:tblPr>"
                "<w:tblStyle w:val=\"Child\"/><w:tblLook w:val=\"0460\"/></w:tblPr>" + rows +
                "</w:tbl></w:body></w:document>"},
            {"word/styles.xml", "<w:styles" + ns + R"(<w:style w:type="table" w:styleId="Parent">
                <w:tblPr><w:tblStyleRowBandSize w:val="2"/></w:tblPr>
                <w:tblStylePr w:type="band1Horz"><w:tcPr><w:shd w:fill="BFEEDD"/></w:tcPr></w:tblStylePr>
                <w:tblStylePr w:type="band2Horz"><w:tcPr><w:shd w:fill="FFDDCC"/></w:tcPr></w:tblStylePr>
                </w:style><w:style w:type="table" w:styleId="Child"><w:basedOn w:val="Parent"/>
                <w:tblStylePr w:type="firstRow"><w:tcPr><w:shd w:fill="115577"/></w:tcPr></w:tblStylePr>
                <w:tblStylePr w:type="lastRow"><w:tcPr><w:shd w:fill="257777"/></w:tcPr></w:tblStylePr>
                </w:style></w:styles>)"}}));
        return request(striped, first);
    };
    const auto row_fill = [&](unsigned row, const wchar_t* color) {
        const auto start = first.text.find(L"\tRow" + std::to_wstring(row) + L"\t");
        return start != std::wstring::npos &&
            std::wstring_view(first.text).substr(start, first.text.find(L'\n', start) - start).ends_with(color);
    };
    Check(stripe_table(250) && row_fill(1, L"115577") && row_fill(2, L"BFEEDD") && row_fill(3, L"BFEEDD") &&
          row_fill(4, L"992211") && row_fill(5, L"FFDDCC") && row_fill(250, L"257777"),
          "DOCX table inherits two-row bands, explicit fills and a footer exactly at the batch limit");
    Check(stripe_table(251) && row_fill(250, L"BFEEDD") && row_fill(251, L"257777"),
          "DOCX table applies the footer only to the real last row across batches");
    const auto math = dir / L"merged.docx";
    Write(math, ZipEntries({
        {"word/document.xml", R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"
            xmlns:m="http://schemas.openxmlformats.org/officeDocument/2006/math"><w:body>
            <w:tbl><w:tblGrid><w:gridCol w:w="1440"/><w:gridCol w:w="2880"/><w:gridCol w:w="4320"/></w:tblGrid>
            <w:tr><w:tc><w:tcPr><w:gridSpan w:val="2"/></w:tcPr><w:p><w:r><w:t>Merged</w:t></w:r></w:p></w:tc>
            <w:tc><w:p><w:r><w:t>Right</w:t></w:r></w:p></w:tc></w:tr></w:tbl>
            <w:p><w:r><w:t>Inter</w:t></w:r><w:r><w:commentReference w:id="0"/></w:r>
            <w:r><w:t>nal</w:t></w:r><w:r><w:endnoteReference w:id="3"/></w:r></w:p>
            <w:p><m:oMath><m:f><m:num><m:r><m:t>a</m:t></m:r></m:num><m:den><m:r><m:t>b</m:t></m:r></m:den>
            </m:f><m:r><m:t>+</m:t></m:r><m:rad><m:deg/><m:e><m:r><m:t>c</m:t></m:r></m:e></m:rad></m:oMath></w:p>
            </w:body></w:document>)"},
        {"word/_rels/document.xml.rels", R"(<Relationships>
            <Relationship Id="r1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/comments"
            Target="comments.xml"/><Relationship Id="r2"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/endnotes" Target="endnotes.xml"/>
            </Relationships>)"},
        {"word/comments.xml", R"(<w:comments xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
            <w:comment w:id="0"><w:p><w:r><w:t>ReviewComment</w:t></w:r></w:p></w:comment></w:comments>)"},
        {"word/endnotes.xml", R"(<w:endnotes xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">
            <w:endnote w:id="3"><w:p><w:r><w:t>FinalNote</w:t></w:r></w:p></w:endnote>
            <w:endnote w:id="5"><w:p><w:r><w:t>UnusedNote</w:t></w:r></w:p></w:endnote></w:endnotes>)"}}));
    Check(request(math, first) && first.text.find(L"T\t3\t0\t0\t1440,2880,4320\n") != std::wstring::npos &&
          first.text.find(L"\t0\t\t2\n") != std::wstring::npos && first.text.find(L"Right") != std::wstring::npos,
          "DOCX transmits original grid widths and horizontal spans without losing the adjacent cell");
    Check(first.text.find(L"(a)/(b)+√(c)") != std::wstring::npos && first.text.find(L"Internal") != std::wstring::npos &&
          first.text.find(L"ReviewComment") != std::wstring::npos && first.text.find(L"FinalNote") != std::wstring::npos &&
          first.text.find(L"UnusedNote") == std::wstring::npos,
          "DOCX keeps fraction and radical structure and referenced notes without splitting searchable words");
    Check(first.text.find(L"0,12,128,\\\\frac{a}{b}+\\\\sqrt{c};") != std::wstring::npos,
          "DOCX inline fraction and radical include a layout expression alongside the plain text");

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
    sheet = "<worksheet><sheetData>";
    for (int i = 1; i <= 1001; ++i) {
        const auto row = std::to_string(i);
        sheet += "<row r=\"" + row + "\"><c r=\"A" + row + "\" t=\"s\"><v>1</v></c></row>";
    }
    sheet += "</sheetData></worksheet>";
    Write(xlsx, book("<sst><si/><si><t>开发 &amp; Design&#x1F50D;</t></si></sst>"));
    Check(request(xlsx, first) && first.text.find(L"开发 & Design🔍") != std::wstring::npos &&
          request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) &&
          next.text.find(L"开发 & Design🔍") != std::wstring::npos,
          "XLSX shared label retains Unicode, entities and supplementary characters across requests");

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
    styled += "</sheetData><conditionalFormatting sqref=\"A1:A1001\">"
        "<cfRule type=\"cellIs\" dxfId=\"0\" priority=\"1\" operator=\"greaterThan\"><formula>999</formula></cfRule>"
        "<cfRule type=\"colorScale\" priority=\"2\"><colorScale><cfvo type=\"min\"/><cfvo type=\"max\"/>"
        "<color rgb=\"FF993300\"/><color rgb=\"FF003399\"/></colorScale></cfRule>"
        "</conditionalFormatting></worksheet>";
    Write(xlsx, ZipEntries({
        {"xl/workbook.xml", "<workbook xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
            "<sheets><sheet name=\"Font\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>"},
        {"xl/_rels/workbook.xml.rels", "<Relationships><Relationship Id=\"rId1\" "
            "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
            "Target=\"worksheets/sheet1.xml\"/></Relationships>"},
        {"xl/styles.xml", "<styleSheet><fonts><font/><font><name val=\"Arial\"/><sz val=\"18\"/>"
            "<i/><u/><strike/></font></fonts><borders><border/><border><bottom style=\"double\">"
            "<color rgb=\"FF2277AA\"/></bottom></border></borders><cellXfs><xf/><xf fontId=\"1\" borderId=\"1\">"
            "<alignment wrapText=\"1\" vertical=\"top\" horizontal=\"center\"/></xf></cellXfs>"
            "<dxfs count=\"1\"><dxf><font><b/><color rgb=\"FF007766\"/></font></dxf></dxfs></styleSheet>"},
        {"xl/worksheets/sheet1.xml", styled}}));
    const auto has_format = [](const Result& r) {
        return r.text.find(L"Y\t1\t180\t31\t16384\t") != std::wstring::npos &&
               r.text.find(L"\tFF2277AA\tArial\n") != std::wstring::npos &&
               r.text.find(L"B\t0\t0\t0\t1\n") != std::wstring::npos && r.text.find(L"D\t0\t360\n") != std::wstring::npos;
    };
    Check(request(xlsx, first) && has_format(first) &&
          request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) && has_format(next),
          "XLSX first and continued pages preserve typeface, wrap, decoration, double border and height");
    Check(next.text.find(L"J\t0\t0\tFF993300\t") != std::wstring::npos &&
          next.text.find(L"J\t1000\t0\tFF003399\tFF007766\t1\t") != std::wstring::npos,
          "XLSX conditional colors cover earlier rows and the new page on the same numeric scale");
    Check(request(xlsx, last) && first.text == last.text &&
          request(xlsx, last, ipc::PackStreamSheetChunk(0, 1), true) && last.text == next.text,
          "XLSX cached first page resumes the correct worksheet with full conditional styles");

    sheet = "<worksheet><sheetData>";
    for (int i = 1; i <= 1001; ++i) {
        const auto row = std::to_string(i);
        sheet += "<row r=\"" + row + "\"><c r=\"A" + row + "\" t=\"inlineStr\"><is><t>Label</t></is></c>"
                 "<c r=\"B" + row + "\"><v>" + row + "</v></c></row>";
    }
    sheet += "</sheetData><conditionalFormatting sqref=\"A1:B1001\">"
        "<cfRule type=\"expression\" dxfId=\"1\" priority=\"1\"><formula>OR([Other.xlsx]Sheet!B2=1,1=1)</formula></cfRule>"
        "<cfRule type=\"expression\" dxfId=\"0\" priority=\"2\" stopIfTrue=\"1\">"
        "<formula>AND($B1&gt;=$B$1000,$B1&lt;1001)</formula></cfRule>"
        "<cfRule type=\"expression\" dxfId=\"1\" priority=\"3\"><formula>$B1&gt;=1000</formula></cfRule>"
        "</conditionalFormatting><conditionalFormatting sqref=\"A2\">"
        "<cfRule type=\"expression\" dxfId=\"0\" priority=\"4\" stopIfTrue=\"1\">"
        "<formula>$B$1001=1001</formula></cfRule>"
        "<cfRule type=\"expression\" dxfId=\"1\" priority=\"5\"><formula>$B2&gt;0</formula></cfRule>"
        "</conditionalFormatting><conditionalFormatting sqref=\"A2:A4\">"
        "<cfRule type=\"beginsWith\" text=\"lab\" dxfId=\"1\" priority=\"6\"/>"
        "</conditionalFormatting></worksheet>";
    Write(xlsx, ZipEntries({
        {"xl/workbook.xml", "<workbook xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
            "<sheets><sheet name=\"Score\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>"},
        {"xl/_rels/workbook.xml.rels", "<Relationships><Relationship Id=\"rId1\" "
            "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
            "Target=\"worksheets/sheet1.xml\"/></Relationships>"},
        {"xl/styles.xml", "<styleSheet><dxfs count=\"2\"><dxf><fill><patternFill><bgColor rgb=\"FF338877\"/>"
            "</patternFill></fill></dxf><dxf><fill><patternFill><bgColor rgb=\"FFAA5511\"/></patternFill></fill></dxf>"
            "</dxfs></styleSheet>"},
        {"xl/worksheets/sheet1.xml", sheet}}));
    Check(request(xlsx, first) && request(xlsx, next, ipc::PackStreamSheetChunk(0, 1), true) &&
          next.text.find(L"J\t999\t0\tFF338877\t") != std::wstring::npos &&
          next.text.find(L"J\t999\t1\tFF338877\t") != std::wstring::npos &&
          next.text.find(L"J\t1000\t0\tFFAA5511\t") != std::wstring::npos &&
          next.text.find(L"J\t0\t0\t") == std::wstring::npos,
          "XLSX mixed references and priority style whole rows across pages without running external expressions");
    Check(first.text.find(L"J\t999\t0\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t1\t0\t") == std::wstring::npos &&
          next.text.find(L"J\t1\t0\tFF338877\t") != std::wstring::npos,
          "XLSX first page shows known colors but defers a priority decision referencing the last page");
    Check(first.text.find(L"J\t2\t0\tFFAA5511\t") != std::wstring::npos &&
          first.text.find(L"J\t3\t0\tFFAA5511\t") != std::wstring::npos &&
          first.text.find(L"J\t1\t0\t") == std::wstring::npos,
          "XLSX a pending decision on A2 does not hide unrelated text highlights on the first page");
    const auto stars = dir / L"stars.xlsx";
    Write(stars, ZipEntries({
        {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <sheets><sheet name="Sales" sheetId="1" r:id="sheet"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels", R"(<Relationships><Relationship Id="sheet"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
            Target="worksheets/sheet1.xml"/></Relationships>)"},
        {"xl/worksheets/sheet1.xml", R"(<worksheet xmlns:x14="http://schemas.microsoft.com/office/spreadsheetml/2009/9/main"
            xmlns:xm="http://schemas.microsoft.com/office/excel/2006/main"><sheetData>
            <row r="1"><c r="A1"><v>20</v></c><c r="B1"><v>40</v></c></row>
            <row r="2"><c r="B2"><v>41</v></c></row></sheetData>
            <conditionalFormatting sqref="B1:B2"><cfRule type="iconSet" priority="1">
            <iconSet iconSet="3Arrows"><cfvo type="num" val="0"/><cfvo type="num" val="30"/>
            <cfvo type="num" val="80"/></iconSet><extLst><ext uri="{B025F937-C7B1-47D3-B67F-A62EFF666E3E}">
            <x14:id>{10000000-0000-0000-0000-000000000001}</x14:id></ext></extLst></cfRule></conditionalFormatting>
            <extLst><ext uri="{78C0D931-6437-407D-A8EE-F0AAD7539E65}"><x14:conditionalFormattings>
            <x14:conditionalFormatting><x14:cfRule type="iconSet" priority="1" id="{10000000-0000-0000-0000-000000000001}">
            <x14:iconSet iconSet="3Stars"><x14:cfvo type="num"><xm:f>0</xm:f></x14:cfvo>
            <x14:cfvo type="formula" gte="0"><xm:f>$A$1*2</xm:f></x14:cfvo>
            <x14:cfvo type="num"><xm:f>80</xm:f></x14:cfvo></x14:iconSet></x14:cfRule>
            <xm:sqref>B1:B2</xm:sqref></x14:conditionalFormatting></x14:conditionalFormattings></ext></extLst></worksheet>)"}}));
    Check(request(stars, first) && first.text.find(L"I\t0\t1\t3Stars\t0\t1") != std::wstring::npos &&
          first.text.find(L"I\t1\t1\t3Stars\t1\t1") != std::wstring::npos &&
          first.text.find(L"3Arrows") == std::wstring::npos,
          "XLSX x14 icon sets supersede their legacy rule and apply a strict formula threshold");

    const auto tasks = dir / L"tasks.xlsx";
    Write(tasks, ZipEntries({
        {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <sheets><sheet name="Tasks" sheetId="1" r:id="rId1"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels", R"(<Relationships><Relationship Id="rId1"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
            Target="worksheets/sheet1.xml"/></Relationships>)"},
        {"xl/styles.xml", R"(<styleSheet><dxfs count="2">
            <dxf><fill><patternFill><bgColor rgb="FF338877"/></patternFill></fill></dxf>
            <dxf><fill><patternFill><bgColor rgb="FFAA5511"/></patternFill></fill></dxf>
            </dxfs></styleSheet>)"},
        {"xl/worksheets/sheet1.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="A1"><v>92</v></c><c r="B1" t="inlineStr"><is><t>Done</t></is></c></row>
            <row r="2"><c r="A2"><v>63</v></c><c r="B2" t="inlineStr"><is><t>dOnE</t></is></c></row>
            <row r="3"><c r="A3"><v>80</v></c><c r="B3" t="inlineStr"><is><t>待办"A"</t></is></c></row>
            <row r="4"><c r="B4" t="inlineStr"><is><t>待办"B"</t></is></c></row>
            </sheetData><conditionalFormatting sqref="A1:B3">
            <cfRule type="expression" dxfId="0" priority="1" stopIfTrue="1">
            <formula>AND($A1&gt;=80,$B1="done")</formula></cfRule>
            <cfRule type="expression" dxfId="0" priority="2"><formula>$B1="待办""A"""</formula></cfRule>
            </conditionalFormatting><conditionalFormatting sqref="B1:B3">
            <cfRule type="duplicateValues" dxfId="1" priority="3"/>
            </conditionalFormatting><conditionalFormatting sqref="B2:B4">
            <cfRule type="containsText" text="待办&quot;" dxfId="1" priority="4"/>
            </conditionalFormatting></worksheet>)"}}));
    Check(request(tasks, first) && first.text.find(L"J\t0\t0\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t0\t1\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t1\t0\t") == std::wstring::npos &&
          first.text.find(L"J\t1\t1\tFFAA5511\t") != std::wstring::npos &&
          first.text.find(L"J\t2\t0\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t3\t1\tFFAA5511\t") != std::wstring::npos,
          "XLSX text conditions preserve priority, case-insensitive duplicates and escaped literal quotes");

    const auto aggregate = dir / L"range-functions.xlsx";
    Write(aggregate, ZipEntries({
        {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <sheets><sheet name="Numbers" sheetId="1" r:id="rId1"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels", R"(<Relationships><Relationship Id="rId1"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
            Target="worksheets/sheet1.xml"/></Relationships>)"},
        {"xl/styles.xml", R"(<styleSheet><dxfs count="1"><dxf><fill><patternFill>
            <bgColor rgb="FF338877"/></patternFill></fill></dxf></dxfs></styleSheet>)"},
        {"xl/worksheets/sheet1.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="A1"><v>3</v></c><c r="B1"><v>1</v></c></row>
            <row r="2"><c r="A2"><v>5</v></c><c r="B2"><v>2</v></c></row>
            <row r="3"><c r="A3"><f>NA()</f></c><c r="B3"><v>3</v></c></row>
            <row r="4"><c r="A4" t="e"><v>#DIV/0!</v></c><c r="B4"><v>4</v></c></row>
            </sheetData><conditionalFormatting sqref="B1:B4">
            <cfRule type="expression" dxfId="0" priority="1">
            <formula>SUM($A$1:$A1)&gt;=3</formula></cfRule></conditionalFormatting>
            <conditionalFormatting sqref="A1:A2"><cfRule type="expression" dxfId="0" priority="2">
            <formula>AND(COUNT($A$1:$A$2)=2,AVERAGE($A$1:$A$2)=4,MIN($A$1:$A$2)=3,MAX($A$1:$A$2)=5)</formula>
            </cfRule></conditionalFormatting></worksheet>)"}}));
    Check(request(aggregate, first) &&
          first.text.find(L"J\t0\t0\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t1\t0\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t0\t1\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t1\t1\tFF338877\t") != std::wstring::npos &&
          first.text.find(L"J\t2\t1\t") == std::wstring::npos && first.text.find(L"J\t3\t1\t") == std::wstring::npos,
          "XLSX range rules preserve mixed references and never infer values for uncalculated or error cells");
    const auto computed = dir / L"computed.xlsx";
    Write(computed, ZipEntries({
        {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <sheets><sheet name="Numbers" sheetId="1" r:id="rId1"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels", R"(<Relationships><Relationship Id="rId1"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
            Target="worksheets/sheet1.xml"/></Relationships>)"},
        {"xl/worksheets/sheet1.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="A1"><v>4</v></c><c r="B1"><f t="shared" si="0" ref="B1:B2">A1*2</f></c>
            <c r="C1"><f>SUM(A1:A2)</f></c><c r="D1"><f>IF(C1&gt;5,"OK","No")</f></c>
            <c r="E1"><f>1+1</f><v>77</v></c><c r="F1"><f>ROUND(1.005,2)</f></c></row>
            <row r="2"><c r="A2"><v>3</v></c><c r="B2"><f t="shared" si="0"/></c>
            <c r="C2"><f>SUM(B1:B2)</f></c><c r="D2"><f>1/0</f></c><c r="E2"><f>SUM(A2:D2)</f></c>
            <c r="F2"><f>[Other.xlsx]Sheet1!A1</f></c><c r="G2"><f>G2+1</f></c></row>
            <row r="3"><c r="A3" t="inlineStr"><is><t>)" + std::string(32762, 'v') + R"(TailZ</t></is></c></row>
            <row r="1002"><c r="A1002"><f>C2+1</f></c></row>
            </sheetData><mergeCells><mergeCell ref="D999:E1002"/></mergeCells></worksheet>)"}}));
    Check(request(computed, first) && first.text.find(L"=A2*2") != std::wstring::npos &&
          first.text.find(L"\nV\t0\t1\t8\n") != std::wstring::npos &&
          first.text.find(L"\nV\t0\t2\t7\n") != std::wstring::npos &&
          first.text.find(L"\nV\t0\t3\tOK\n") != std::wstring::npos &&
          first.text.find(L"\nV\t0\t5\t1.01\n") != std::wstring::npos &&
          first.text.find(L"\nV\t1\t1\t6\n") != std::wstring::npos &&
          first.text.find(L"\nV\t1\t2\t14\n") != std::wstring::npos &&
          first.text.find(std::wstring(32762, L'v') + L"TailZ") != std::wstring::npos,
          "XLSX keeps full text and resolves shared, forward and dependent local values");
    Check(first.text.find(L"\t77\t") != std::wstring::npos && first.text.find(L"\nV\t0\t4\t") == std::wstring::npos &&
          first.text.find(L"=1/0\t=SUM(A2:D2)\t=[Other.xlsx]Sheet1!A1\t=G2+1") != std::wstring::npos &&
          first.text.find(L"\nV\t1\t3\t") == std::wstring::npos && first.text.find(L"\nV\t1\t4\t") == std::wstring::npos &&
          first.text.find(L"\nV\t1\t5\t") == std::wstring::npos && first.text.find(L"\nV\t1\t6\t") == std::wstring::npos,
          "XLSX preserves cached values and never guesses results for errors, external links or cycles");
    Check(request(computed, next, ipc::PackStreamSheetChunk(0, 1), true) &&
          next.text.find(L"\nV\t1\t0\t15\n") != std::wstring::npos &&
          next.text.find(L"\nM\t998\t3\t1001\t4\n") != std::wstring::npos,
          "XLSX continuation resolves prior values and emits a cross-packet absolute merge");

    const auto sales = dir / L"sales.xlsx";
    const auto sales_chart = [](const std::string& range, unsigned copies = 1) {
        std::string anchors, relationships;
        std::vector<std::pair<std::string, std::string>> charts;
        for (unsigned i = 0; i < copies; ++i) {
            const auto id = std::to_string(i + 1);
            anchors += "<xdr:oneCellAnchor><xdr:from><xdr:col>2</xdr:col><xdr:row>" + std::to_string(i * 12) +
                R"(</xdr:row></xdr:from><xdr:ext cx="4572000" cy="2286000"/><xdr:graphicFrame><a:graphic>
                <a:graphicData uri="http://schemas.openxmlformats.org/drawingml/2006/chart">
                <c:chart r:id="plot)" + id + R"("/></a:graphicData></a:graphic></xdr:graphicFrame>
                <xdr:clientData/></xdr:oneCellAnchor>)";
            relationships += R"(<Relationship Id="plot)" + id + R"("
                Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/chart"
                Target="../charts/chart)" + id + R"(.xml"/>)";
            charts.emplace_back("xl/charts/chart" + id + ".xml",
                R"(<c:chartSpace xmlns:c="http://schemas.openxmlformats.org/drawingml/2006/chart">
                <c:chart><c:plotArea><c:pieChart><c:ser><c:idx val="0"/><c:order val="0"/>
                <c:val><c:numRef><c:f>)" + range + R"(</c:f></c:numRef></c:val></c:ser></c:pieChart>
                </c:plotArea></c:chart></c:chartSpace>)");
        }
        charts.insert(charts.end(), {
            {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
                <sheets><sheet name="Sales" sheetId="1" r:id="s"/>
                <sheet name="West &amp; East" sheetId="2" state="hidden" r:id="h"/></sheets></workbook>)"},
            {"xl/_rels/workbook.xml.rels", R"(<Relationships><Relationship Id="s"
                Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
                Target="worksheets/sheet1.xml"/><Relationship Id="h"
                Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
                Target="worksheets/sheet2.xml"/></Relationships>)"},
            {"xl/worksheets/sheet2.xml", R"(<worksheet><sheetData>
                <row r="1200"><c r="B1200"><v>31</v></c></row><row r="1201"><c r="B1201"><v>77</v></c></row>
                <row r="1202"><c r="B1202"><f>SUM(B1200:B1201)</f></c></row></sheetData></worksheet>)"},
            {"xl/worksheets/sheet1.xml", R"(<worksheet xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
                <sheetData><row r="1"><c r="A1"><v>10</v></c></row><row r="2"><c r="A2"><v>5</v></c></row></sheetData>
                <drawing r:id="d"/></worksheet>)"},
            {"xl/worksheets/_rels/sheet1.xml.rels", R"(<Relationships><Relationship Id="d"
                Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/drawing"
                Target="../drawings/drawing1.xml"/></Relationships>)"},
            {"xl/drawings/drawing1.xml", R"(<xdr:wsDr xmlns:xdr="http://schemas.openxmlformats.org/drawingml/2006/spreadsheetDrawing"
                xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
                xmlns:c="http://schemas.openxmlformats.org/drawingml/2006/chart"
                xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
                )" + anchors + "</xdr:wsDr>"},
            {"xl/drawings/_rels/drawing1.xml.rels", "<Relationships>" + relationships + "</Relationships>"}});
        return ZipEntries(charts);
    };
    Write(sales, sales_chart("'Sales'!$A$1:$A$2"));
    const bool opened = request(sales, first);
    const bool reopened = request(sales, next);
    const bool chart_ready = opened && first.text.find(L"G\tpic\t2\t0\t") != std::wstring::npos;
    if (!chart_ready || !reopened || next.text != first.text)
        std::printf("local chart loaded=%d picture=%d reopened=%d equal=%d sizes=%zu,%zu deferred=%d\n",
                    opened, chart_ready, reopened, first.text == next.text, first.text.size(), next.text.size(),
                    first.text.find(L"G\tdefer\t") != std::wstring::npos);
    Check(chart_ready && reopened && next.text == first.text,
          "XLSX chart without cached points reads the local range and preserves its anchor on reopen");
    const auto cross_chart = dir / L"hidden-source.xlsx";
    Write(cross_chart, sales_chart("'West &amp; East'!$B$1200:$B$1201", 11));
    bool ordered_charts = request(cross_chart, first);
    size_t chart_pos = 0;
    for (unsigned i = 0; ordered_charts && i < 11; ++i) {
        const auto anchor_pos = first.text.find(L"\nG\tpic\t", chart_pos);
        ordered_charts = anchor_pos != std::wstring::npos &&
            first.text.find(L"\nG\tpic\t2\t" + std::to_wstring(i * 12) + L"\t", chart_pos) == anchor_pos;
        if (ordered_charts) chart_pos = anchor_pos + 1;
    }
    Check(ordered_charts && first.text.find(L"\nG\tpic\t", chart_pos) == std::wstring::npos &&
          first.text.find(L"R\t77\n") == std::wstring::npos && request(cross_chart, next) && next.text == first.text,
          "XLSX 11 charts keep their order across batches and read a hidden range without replacing active rows");
    const auto many = dir / L"many-charts.xlsx";
    Write(many, sales_chart("'West &amp; East'!$B$1200:$B$1201", 168));
    const auto drawings = [](uint32_t batch) {
        return ipc::PackStreamSheetChunk(0, pulse::preview::kDrawingChunkBase + batch);
    };
    Check(request(many, first) && first.text.find(L"G\tdefer\t2\t2004\t") != std::wstring::npos &&
          first.text.find(L"G\tpic\t") == std::wstring::npos &&
          request(many, last, drawings(20), true) && last.text.starts_with(L"PULSEDRAW\t1\nH\t0\t61460\n") &&
          last.text.find(L"G\tpic\t2\t2004\t") != std::wstring::npos &&
          request(many, next, drawings(0), true) && next.text.find(L"G\tpic\t2\t0\t") != std::wstring::npos &&
          !request(many, next, drawings(21), true),
          "XLSX opens all 168 anchors, streams last and first chart groups out of order and rejects an extra group");
    const auto formula_chart = dir / L"missing-value.xlsx";
    Write(formula_chart, sales_chart("'West &amp; East'!$B$1201:$B$1202"));
    Check(request(formula_chart, first) && first.text.find(L"G\tpic\t") == std::wstring::npos,
          "XLSX chart does not invent missing formula results on another sheet");
    const auto external = dir / L"external.xlsx";
    Write(external, sales_chart("'[other.xlsx]Sales'!$A$1:$A$2"));
    Check(request(external, first) && first.text.find(L"G\tpic\t") == std::wstring::npos &&
          first.text.find(L"10") != std::wstring::npos,
          "XLSX chart with an external source never substitutes cells from the current sheet");

    const auto long_deck = dir / L"sections.pptx";
    {
        std::vector<std::pair<std::string, std::string>> parts;
        std::string ids, relationships;
        for (int i = 1; i <= 513; ++i) {
            const auto id = std::to_string(i);
            ids += "<p:sldId id=\"" + std::to_string(255 + i) + "\" r:id=\"s" + id + "\"/>";
            relationships += "<Relationship Id=\"s" + id + "\" "
                "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" "
                "Target=\"slides/slide" + id + ".xml\"/>";
            parts.emplace_back("ppt/slides/slide" + id + ".xml",
                "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
                "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\">"
                "<p:cSld><p:spTree><p:sp><p:spPr><a:xfrm><a:off x=\"10000\" y=\"10000\"/>"
                "<a:ext cx=\"8000000\" cy=\"1000000\"/></a:xfrm><a:prstGeom prst=\"rect\"/></p:spPr>"
                "<p:txBody><a:p><a:r><a:t>Position" + id +
                "</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld></p:sld>");
        }
        parts.emplace_back("_rels/.rels",
            "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
            "<Relationship Id=\"main\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" "
            "Target=\"ppt/presentation.xml\"/></Relationships>");
        parts.emplace_back("ppt/presentation.xml",
            "<p:presentation xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
            "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\" "
            "xmlns:p14=\"http://schemas.microsoft.com/office/powerpoint/2010/main\">"
            "<p:sldIdLst>" + ids + "</p:sldIdLst><p:sldSz cx=\"12192000\" cy=\"6858000\"/>"
            "<p:extLst><p:ext><p14:sectionLst><p14:section><p14:sldIdLst><p14:sldId id=\"256\"/>"
            "</p14:sldIdLst></p14:section></p14:sectionLst></p:ext></p:extLst></p:presentation>");
        parts.emplace_back("ppt/_rels/presentation.xml.rels",
            "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">" +
            relationships + "</Relationships>");
        Write(long_deck, ZipEntries(parts));
    }
    Check(request(long_deck, first) && first.text.find(L"V\tchapters\t513\t513") != std::wstring::npos &&
          first.text.find(L"Position513") != std::wstring::npos &&
          request(long_deck, last, pulse::preview::SlideCanvasToken(512, 4096), true) && !last.text.empty() &&
          request(long_deck, next, pulse::preview::SlideCanvasToken(1, 2048), true) && !next.text.empty(),
          "PPTX section references never inflate the page count and slide 513 opens directly at high resolution");
    const auto icons = dir / L"conditional-icons.xlsx";
    Write(icons, ZipEntries({
        {"xl/workbook.xml", R"(<workbook xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <sheets><sheet name="Icons" sheetId="1" r:id="s"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels", R"(<Relationships><Relationship Id="s"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet"
            Target="worksheets/sheet1.xml"/></Relationships>)"},
        {"xl/worksheets/sheet1.xml", R"(<worksheet><sheetData>
            <row r="1"><c r="A1"><v>49</v></c><c r="B1"><v>50</v></c><c r="C1"><v>51</v></c>
            <c r="D1"><v>79</v></c><c r="E1"><v>80</v></c></row></sheetData>
            <conditionalFormatting sqref="A1"><cfRule type="cellIs" operator="lessThan" priority="1" stopIfTrue="1">
            <formula>50</formula></cfRule></conditionalFormatting>
            <conditionalFormatting sqref="A1:E1"><cfRule type="iconSet" priority="2">
            <iconSet iconSet="3Arrows" reverse="1" showValue="0"><cfvo type="num" val="0"/>
            <cfvo type="num" val="50" gte="0"/><cfvo type="num" val="80"/></iconSet></cfRule>
            </conditionalFormatting></worksheet>)"}}));
    Check(request(icons, first) && first.text.find(L"\nI\t0\t0\t") == std::wstring::npos &&
          first.text.find(L"\nI\t0\t1\t3Arrows\t2\t0\n") != std::wstring::npos &&
          first.text.find(L"\nI\t0\t2\t3Arrows\t1\t0\n") != std::wstring::npos &&
          first.text.find(L"\nI\t0\t3\t3Arrows\t1\t0\n") != std::wstring::npos &&
          first.text.find(L"\nI\t0\t4\t3Arrows\t0\t0\n") != std::wstring::npos,
          "XLSX stop-only rules, exclusive cutoffs, reversal and icon-only display preserve threshold order");
    const auto deck = dir / L"background.pptx";
    std::string bmp(70, '\0');
    bmp[0] = 'B'; bmp[1] = 'M'; bmp[2] = 70; bmp[10] = 54; bmp[14] = 40;
    bmp[18] = 2; bmp[22] = 2; bmp[26] = 1; bmp[28] = 24;
    for (int i : {54, 57, 62, 65}) bmp[i] = static_cast<char>(0xff);
    const auto background = [&](const std::string& tree = "<p:spTree/>") { return ZipEntries({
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
            "</a:stretch></a:blipFill></p:bgPr></p:bg>" + tree + "</p:cSld></p:sld>"},
        {"ppt/slides/_rels/slide1.xml.rels", "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship Id=\"art\" "
            "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/image\" "
            "Target=\"../media/art.bmp\"/></Relationships>"}, {"ppt/media/art.bmp", bmp}}); };
    Write(deck, background());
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
    Check(request(deck, first) && first.text.find(next.text.substr(next.text.find_last_of(L'\\') + 1)) != std::wstring::npos,
          "PPTX repeated open reuses the latest sharp canvas");
    for (int i : {54, 57, 62, 65}) { bmp[i] = 0; bmp[i + 2] = static_cast<char>(0xff); }
    Check(replace(deck, background()) && request(deck, first) &&
          request(deck, next, pulse::preview::SlideCanvasToken(0, 2048), true) &&
          request(next.text, last) && last.pixels.size() == 4 * 2048 * 1152 &&
          last.pixels[4 * 2048 * 576 + 4096] < 20 && last.pixels[4 * 2048 * 576 + 4098] > 240,
          "PPTX replacement preserving file size and mtime invalidates cached layout and pixels");
    const auto turned = dir / L"turned.pptx";
    Write(turned, background(
        "<p:spTree><p:grpSp><p:grpSpPr><a:xfrm rot=\"5400000\" flipH=\"1\">"
        "<a:off x=\"3000000\" y=\"2000000\"/><a:ext cx=\"4000000\" cy=\"2400000\"/>"
        "<a:chOff x=\"0\" y=\"0\"/><a:chExt cx=\"4000000\" cy=\"2400000\"/></a:xfrm></p:grpSpPr>"
        "<p:sp><p:spPr><a:xfrm><a:off x=\"0\" y=\"0\"/><a:ext cx=\"2000000\" cy=\"2400000\"/>"
        "</a:xfrm><a:prstGeom prst=\"rect\"/><a:solidFill><a:srgbClr val=\"165E87\"/></a:solidFill></p:spPr></p:sp>"
        "<p:sp><p:spPr><a:xfrm><a:off x=\"2000000\" y=\"0\"/><a:ext cx=\"2000000\" cy=\"2400000\"/>"
        "</a:xfrm><a:prstGeom prst=\"rect\"/><a:solidFill><a:srgbClr val=\"B86318\"/></a:solidFill></p:spPr></p:sp>"
        "</p:grpSp><p:sp><p:spPr><a:xfrm><a:off x=\"9000000\" y=\"2000000\"/>"
        "<a:ext cx=\"1500000\" cy=\"2400000\"/></a:xfrm><a:prstGeom prst=\"rect\"/>"
        "<a:solidFill><a:srgbClr val=\"26864B\"/></a:solidFill></p:spPr></p:sp></p:spTree>"));
    const auto pixel = [&](size_t x, size_t y, unsigned rgb) {
        const auto* p = last.pixels.data() + 4 * (y * 2048 + x);
        return p[0] == (rgb & 255) && p[1] == ((rgb >> 8) & 255) && p[2] == (rgb >> 16);
    };
    Check(request(turned, first) && request(turned, next, pulse::preview::SlideCanvasToken(0, 2048), true) &&
          request(next.text, last) && last.response.width == 2048 && last.response.height == 1152 &&
          last.pixels.size() == 4 * 2048 * 1152 && pixel(840, 353, 0xB86318) &&
          pixel(840, 690, 0x165E87) && pixel(1620, 450, 0x26864B),
          "PPTX group flip and rotation preserve both child fills and the following shape's geometry");
    Check(request(deck, first) && first.text.find(next.text.substr(next.text.find_last_of(L'\\') + 1)) == std::wstring::npos &&
          request(turned, last) && last.text.find(next.text.substr(next.text.find_last_of(L'\\') + 1)) != std::wstring::npos,
          "PPTX switching between files restores only the matching deck's sharp canvas");

    const auto freeform = dir / L"freeform.pptx";
    Write(freeform, background(R"(<p:spTree><p:sp><p:spPr><a:xfrm><a:off x="0" y="0"/>
        <a:ext cx="12192000" cy="6858000"/></a:xfrm><a:custGeom><a:pathLst>
        <a:path w="100" h="100" stroke="0"><a:moveTo><a:pt x="0" y="0"/></a:moveTo>
        <a:lnTo><a:pt x="100" y="0"/></a:lnTo><a:quadBezTo><a:pt x="100" y="100"/>
        <a:pt x="0" y="100"/></a:quadBezTo><a:close/></a:path></a:pathLst></a:custGeom>
        <a:solidFill><a:srgbClr val="008769"/></a:solidFill></p:spPr></p:sp></p:spTree>)"));
    Check(request(freeform, first) && request(freeform, next, pulse::preview::SlideCanvasToken(0, 2048), true) &&
          request(next.text, last) && last.response.width == 2048 && last.response.height == 1152 &&
          last.pixels.size() == 4 * 2048 * 1152 && pixel(1280, 690, 0x008769) && !pixel(1900, 1050, 0x008769),
          "PPTX quadratic freeform paints beyond the diagonal and leaves the outer corner unfilled");
    const auto smart = dir / L"smartart-process.pptx";
    Write(smart, ZipEntries({
        {"_rels/.rels", R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
            <Relationship Id="root" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument"
            Target="ppt/presentation.xml"/></Relationships>)"},
        {"ppt/presentation.xml", R"(<p:presentation xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:sldIdLst><p:sldId id="256" r:id="one"/><p:sldId id="257" r:id="two"/></p:sldIdLst>
            <p:sldSz cx="12192000" cy="6858000"/></p:presentation>)"},
        {"ppt/_rels/presentation.xml.rels", R"(<Relationships><Relationship Id="one"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide"
            Target="slides/slide1.xml"/><Relationship Id="two"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide"
            Target="slides/slide2.xml"/></Relationships>)"},
        {"ppt/slides/slide2.xml", R"(<p:sld xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
            xmlns:dgm="http://schemas.openxmlformats.org/drawingml/2006/diagram"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:cSld><p:spTree><p:graphicFrame><p:xfrm><a:off x="0" y="0"/><a:ext cx="12192000" cy="6858000"/>
            </p:xfrm><a:graphic><a:graphicData uri="http://schemas.openxmlformats.org/drawingml/2006/diagram">
            <dgm:relIds r:dm="data"/></a:graphicData></a:graphic></p:graphicFrame></p:spTree></p:cSld></p:sld>)"},
        {"ppt/slides/_rels/slide2.xml.rels", R"(<Relationships><Relationship Id="data"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/diagramData"
            Target="../diagrams/late.xml"/></Relationships>)"},
        {"ppt/diagrams/late.xml", R"(<dgm:dataModel xmlns:dgm="http://schemas.openxmlformats.org/drawingml/2006/diagram"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"><dgm:ptLst>
            <dgm:pt type="doc" modelId="root"/><dgm:pt modelId="a"><dgm:t><a:p><a:r><a:t>验收完成</a:t>
            </a:r></a:p></dgm:t></dgm:pt></dgm:ptLst></dgm:dataModel>)"},
        {"ppt/slides/slide1.xml", R"(<p:sld xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
            xmlns:dgm="http://schemas.openxmlformats.org/drawingml/2006/diagram"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:cSld><p:spTree><p:graphicFrame><p:xfrm><a:off x="0" y="0"/><a:ext cx="12192000" cy="6858000"/>
            </p:xfrm><a:graphic><a:graphicData uri="http://schemas.openxmlformats.org/drawingml/2006/diagram">
            <dgm:relIds r:dm="data"/></a:graphicData></a:graphic></p:graphicFrame></p:spTree></p:cSld></p:sld>)"},
        {"ppt/slides/_rels/slide1.xml.rels", R"(<Relationships><Relationship Id="data"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/diagramData"
            Target="../diagrams/data.xml"/></Relationships>)"},
        {"ppt/diagrams/data.xml", R"(<dgm:dataModel xmlns:dgm="http://schemas.openxmlformats.org/drawingml/2006/diagram"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"><dgm:ptLst>
            <dgm:pt modelId="root" type="doc"><dgm:prSet loTypeId="urn:test/process"/></dgm:pt>
            <dgm:pt modelId="b"><dgm:spPr><a:solidFill><a:srgbClr val="1E6091"/></a:solidFill></dgm:spPr>
            <dgm:t><a:p><a:r><a:t>Review</a:t></a:r></a:p></dgm:t></dgm:pt>
            <dgm:pt modelId="a"><dgm:spPr><a:solidFill><a:srgbClr val="146C60"/></a:solidFill></dgm:spPr>
            <dgm:t><a:p><a:r><a:t>Research</a:t></a:r></a:p></dgm:t></dgm:pt></dgm:ptLst><dgm:cxnLst>
            <dgm:cxn modelId="first" type="parOf" srcId="root" destId="b" srcOrd="1"/>
            <dgm:cxn modelId="second" type="parOf" srcId="root" destId="a" srcOrd="0"/>
            </dgm:cxnLst></dgm:dataModel>)"}}));
    Check(request(smart, first) && first.text.find(L"Research") < first.text.find(L"Review") &&
          first.text.find(L"Review") != std::wstring::npos &&
          request(smart, next, pulse::preview::SlideCanvasToken(0, 2048), true) &&
          request(next.text, last) && last.response.width == 2048 && last.response.height == 1152 &&
          last.pixels.size() == 4 * 2048 * 1152 && pixel(320, 400, 0x146C60) && pixel(1400, 400, 0x1E6091),
          "PPTX SmartArt without a drawing retains ordered, searchable, colored process nodes");
    Check(first.text.find(L"验收完成") != std::wstring::npos &&
          first.text.find(L"验收完成") == first.text.rfind(L"验收完成") &&
          first.text.find(L"Review") < first.text.find(L"验收完成"),
          "PPTX indexes the second slide's own SmartArt text once before opening its canvas");
    const auto ring = dir / L"ring.pptx";
    Write(ring, ZipEntries({
        {"_rels/.rels", R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
            <Relationship Id="root" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument"
            Target="ppt/presentation.xml"/></Relationships>)"},
        {"ppt/presentation.xml", R"(<p:presentation xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:sldIdLst><p:sldId id="256" r:id="one"/></p:sldIdLst>
            <p:sldSz cx="12192000" cy="6858000"/></p:presentation>)"},
        {"ppt/_rels/presentation.xml.rels", R"(<Relationships><Relationship Id="one"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide"
            Target="slides/slide1.xml"/></Relationships>)"},
        {"ppt/slides/slide1.xml", R"(<p:sld xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
            xmlns:c="http://schemas.openxmlformats.org/drawingml/2006/chart"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:cSld><p:spTree><p:graphicFrame><p:xfrm><a:off x="0" y="0"/>
            <a:ext cx="12192000" cy="6858000"/></p:xfrm><a:graphic>
            <a:graphicData uri="http://schemas.openxmlformats.org/drawingml/2006/chart"><c:chart r:id="chart"/>
            </a:graphicData></a:graphic></p:graphicFrame></p:spTree></p:cSld></p:sld>)"},
        {"ppt/slides/_rels/slide1.xml.rels", R"(<Relationships><Relationship Id="chart"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/chart"
            Target="../charts/chart1.xml"/></Relationships>)"},
        {"ppt/charts/chart1.xml", R"(<c:chartSpace xmlns:c="http://schemas.openxmlformats.org/drawingml/2006/chart"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main">
            <c:chart><c:plotArea><c:doughnutChart><c:ser><c:idx val="0"/><c:order val="0"/>
            <c:spPr><a:solidFill><a:srgbClr val="167687"/></a:solidFill></c:spPr>
            <c:dPt><c:idx val="1"/><c:spPr><a:solidFill><a:srgbClr val="C02A8A"/></a:solidFill></c:spPr></c:dPt>
            <c:val><c:numLit><c:ptCount val="2"/><c:pt idx="0"><c:v>1</c:v></c:pt>
            <c:pt idx="1"><c:v>1</c:v></c:pt></c:numLit></c:val></c:ser>
            <c:firstSliceAng val="90"/><c:holeSize val="55"/></c:doughnutChart>
            </c:plotArea></c:chart></c:chartSpace>)"}}));
    Check(request(ring, first) && request(ring, next, pulse::preview::SlideCanvasToken(0, 2048), true) &&
          request(next.text, last) && last.response.width == 2048 && last.response.height == 1152 &&
          last.pixels.size() == 4 * 2048 * 1152 && pixel(1024, 576, 0xFFFFFF) &&
          pixel(1024, 210, 0xC02A8A) && pixel(1024, 942, 0x167687),
          "PPTX doughnut preserves its central hole, rotated first slice and point-specific color");
}
} // namespace
