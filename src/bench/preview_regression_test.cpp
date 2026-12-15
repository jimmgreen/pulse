#include "preview_host_client.h"
#include "../preview_host/doc_payload.h"
#include "../preview_host/archive_listing.h"
#include <sqlite3.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace {
int failures = 0;
void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}
void Write(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
uint32_t Crc32(const std::string& s) {
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char c : s) {
        crc ^= c;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
std::string ZipEntries(const std::vector<std::pair<std::string, std::string>>& entries) {
    std::string data, central;
    const auto put = [](std::string& out, size_t at, uint32_t value, size_t size) {
        for (size_t i = 0; i < size; ++i) out[at + i] = static_cast<char>(value >> (8 * i));
    };
    for (const auto& [name, content] : entries) {
        const uint32_t crc = Crc32(content);
        const uint32_t sz = static_cast<uint32_t>(content.size());
        std::string local(30, '\0');
        put(local, 0, 0x04034B50, 4);
        put(local, 4, 20, 2);
        put(local, 14, crc, 4);
        put(local, 18, sz, 4);
        put(local, 22, sz, 4);
        put(local, 26, static_cast<uint32_t>(name.size()), 2);
        std::string header(46, '\0');
        put(header, 0, 0x02014B50, 4);
        put(header, 4, 20, 2);
        put(header, 6, 20, 2);
        put(header, 16, crc, 4);
        put(header, 20, sz, 4);
        put(header, 24, sz, 4);
        put(header, 28, static_cast<uint32_t>(name.size()), 2);
        put(header, 42, static_cast<uint32_t>(data.size()), 4);
        data += local + name + content;
        central += header + name;
    }
    std::string end(22, '\0');
    put(end, 0, 0x06054B50, 4);
    put(end, 8, static_cast<uint32_t>(entries.size()), 2);
    put(end, 10, static_cast<uint32_t>(entries.size()), 2);
    put(end, 12, static_cast<uint32_t>(central.size()), 4);
    put(end, 16, static_cast<uint32_t>(data.size()), 4);
    return data + central + end;
}
std::string Zip(const std::vector<std::string>& names) {
    std::vector<std::pair<std::string, std::string>> entries;
    entries.reserve(names.size());
    for (const auto& n : names) entries.emplace_back(n, std::string{});
    return ZipEntries(entries);
}
}

#include "office_paging_cases.h"

int wmain(int argc, wchar_t** argv) {
    namespace fs = std::filesystem;
    namespace ipc = pulse::ipc;
    const fs::path dir = fs::current_path() / L"bench_data" /
        (L"preview-regression-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(dir);
    pulse_test::Host host;
    if (!host.Start()) { Check(false, "start preview host"); return 1; }
    const bool office_pages = argc == 2 && std::wstring_view(argv[1]) == L"--office-pages";
    if (office_pages || argc == 1) CheckOfficePaging(host, dir);
    if (office_pages) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        Check(!ec, "isolated Office paging fixtures cleaned");
        return failures ? 1 : 0;
    }
    const std::string title = "# \xE4\xB8\xAD\xE6\x96\x87\n";
    for (const bool bom : {false, true}) {
        for (int cut = 1; cut <= 3; ++cut) {
            std::string bytes = (bom ? "\xEF\xBB\xBF" : "") + title;
            bytes.resize(32768 - cut, 'a');
            bytes += "\xF0\x9F\x98\x80\nend";
            const fs::path path = dir / (std::to_wstring(cut) + (bom ? L"-bom.md" : L".md"));
            Write(path, bytes);
            pulse_test::Result r;
            const bool got = host.Request(path.wstring(), r, MAXDWORD, 1024,
                ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText);
            Check(got && r.response.kind == ipc::PreviewContentKind::Markdown &&
                r.text.find(L"中文") != std::wstring::npos &&
                ((r.response.flags & ipc::kPreviewFlagEncodingMask) >> ipc::kPreviewFlagEncodingShift) == static_cast<uint32_t>(bom ?
                    ipc::PreviewTextEncoding::Utf8Bom : ipc::PreviewTextEncoding::Utf8),
                "UTF-8 prefix split keeps Chinese and encoding");
        }
    }
    if (argc >= 2) {
        pulse_test::Result r;
        Check(host.Request(argv[1], r, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                ipc::kPreviewRequestFlagRichText) && r.response.kind == ipc::PreviewContentKind::Markdown &&
            r.text.find(L"源码审查与修复任务清单") != std::wstring::npos &&
            ((r.response.flags & ipc::kPreviewFlagEncodingMask) >> ipc::kPreviewFlagEncodingShift) == static_cast<uint32_t>(ipc::PreviewTextEncoding::Utf8),
            "reported document previews with original Chinese title");
    }
    for (const size_t depth : {size_t{64}, size_t{65}, size_t{20000}}) {
        std::string name;
        for (size_t i = 1; i < depth; ++i) name += "x/";
        name += "leaf.txt";
        const fs::path path = dir / (std::to_wstring(depth) + L".zip");
        Write(path, Zip({name, "normal.txt"}));
        std::wstring payload, error;
        uint32_t read = 0;
        Check(pulse::preview::MakeArchiveListing(path.wstring(), payload, read, &error) &&
            payload.find(L"normal.txt") != std::wstring::npos &&
            (payload.find(L"leaf.txt") != std::wstring::npos) == (depth <= 64) &&
            payload.substr(0, payload.find(L'\n')).ends_with(depth > 64 ? L"\t1" : L"\t0"),
            "archive depth budget preserves normal entries and reports omission");
    }
    for (size_t size : {size_t{199999}, size_t{200000}, size_t{200001}}) {
        pulse::preview::DocPayload payload(600000);
        payload.Begin(L'p');
        payload.Text(std::wstring(size, L'中'), pulse::preview::kDocBold);
        Check(payload.text().size() <= 200000, "single run respects block limit");
        payload.End();
        Check(payload.full() == (size > 200000), "block limit reports truncation exactly");
        Check(payload.str().find(L"中") != std::wstring::npos,
              "truncated block retains readable prefix");
    }
    {
        pulse::preview::DocPayload payload(600000);
        payload.Begin(L'p');
        payload.Text(std::wstring(199999, L'a'));
        payload.Text(L"\xD83D\xDE00tail", pulse::preview::kDocBold);
        Check(payload.text().size() == 199999, "block truncation never splits surrogate pair");
        payload.End();
        Check(payload.full(), "multiple runs report truncation");
    }
    // ---- Office / ODF / SQLite / EML enhanced preview regressions ----
    {
        // DOCX textbox + mc:Fallback deduplication
        const fs::path docx = dir / L"textbox.docx";
        Write(docx, ZipEntries({
            {"word/document.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
             "xmlns:mc=\"http://schemas.openxmlformats.org/markup-compatibility/2006\">"
             "<w:body><w:p><w:r><w:t>BodyText</w:t></w:r>"
             "<mc:AlternateContent><mc:Choice><w:drawing><w:txbxContent><w:p><w:r><w:t>CalloutUnique</w:t></w:r></w:p></w:txbxContent></w:drawing></mc:Choice>"
             "<mc:Fallback><w:pict><w:txbxContent><w:p><w:r><w:t>CalloutUnique</w:t></w:r></w:p></w:txbxContent></w:pict></mc:Fallback></mc:AlternateContent>"
             "</w:p></w:body></w:document>"},
        }));
        pulse_test::Result r;
        const bool ok = host.Request(docx.wstring(), r, MAXDWORD, 1024,
            ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText);
        const size_t first = r.text.find(L"CalloutUnique");
        const size_t second = first == std::wstring::npos ? std::wstring::npos : r.text.find(L"CalloutUnique", first + 1);
        Check(ok && r.response.kind == ipc::PreviewContentKind::Markdown &&
              first != std::wstring::npos && second == std::wstring::npos,
              "DOCX parses w:txbxContent once while skipping mc:Fallback duplicate");
    }
    {
        // XLSX merge cells, col widths, alignment, font color, frozen pane
        const fs::path xlsx = dir / L"rich.xlsx";
        Write(xlsx, ZipEntries({
            {"xl/workbook.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
             "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
             "<sheets><sheet name=\"Summary\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>"},
            {"xl/_rels/workbook.xml.rels",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
             "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
             "</Relationships>"},
            {"xl/styles.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
             "<fonts count=\"2\"><font/><font><color rgb=\"FFFFFFFF\"/></font></fonts>"
             "<fills count=\"3\"><fill><patternFill patternType=\"none\"/></fill><fill><patternFill patternType=\"gray125\"/></fill>"
             "<fill><patternFill patternType=\"solid\"><fgColor rgb=\"FF1F4E79\"/></patternFill></fill></fills>"
             "<cellXfs count=\"2\"><xf fontId=\"0\" fillId=\"0\"/>"
             "<xf fontId=\"1\" fillId=\"2\" applyFont=\"1\" applyFill=\"1\" applyAlignment=\"1\"><alignment horizontal=\"center\"/></xf></cellXfs>"
             "</styleSheet>"},
            {"xl/worksheets/sheet1.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
             "<sheetViews><sheetView workbookViewId=\"0\"><pane ySplit=\"1\" state=\"frozen\"/></sheetView></sheetViews>"
             "<cols><col min=\"1\" max=\"1\" width=\"24\"/></cols>"
             "<sheetData><row r=\"1\"><c r=\"A1\" s=\"1\" t=\"inlineStr\"><is><t>MergedBanner</t></is></c></row>"
             "<row r=\"2\"><c r=\"A2\" t=\"n\"><v>42</v></c></row></sheetData>"
             "<mergeCells count=\"1\"><mergeCell ref=\"A1:C1\"/></mergeCells>"
             "</worksheet>"},
        }));
        pulse_test::Result r;
        const bool ok = host.Request(xlsx.wstring(), r, MAXDWORD, 1024,
            ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText);
        Check(ok && r.response.kind == ipc::PreviewContentKind::Table &&
              r.text.find(L"\nM\t0\t0\t0\t2\n") != std::wstring::npos &&
              r.text.find(L"\nC\t0\t240\n") != std::wstring::npos &&
              r.text.find(L"\nK\t0\t0\tFFFFFFFF\n") != std::wstring::npos &&
              r.text.find(L"\nA\t0\t0\t2\n") != std::wstring::npos &&
              r.text.find(L"\nZ\t1\t0\n") != std::wstring::npos,
              "XLSX emits mergeCells, column widths, font color, alignment, and frozen pane");
    }
    {
        // PPTX visual canvas + empty slide guard
        const fs::path pptx = dir / L"slides.pptx";
        Write(pptx, ZipEntries({
            {"_rels/.rels",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
             "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"ppt/presentation.xml\"/>"
             "</Relationships>"},
            {"ppt/presentation.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:presentation xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
             "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
             "<p:sldIdLst><p:sldId id=\"256\" r:id=\"rId1\"/><p:sldId id=\"257\" r:id=\"rId2\"/></p:sldIdLst>"
             "<p:sldSz cx=\"12192000\" cy=\"6858000\"/></p:presentation>"},
            {"ppt/_rels/presentation.xml.rels",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
             "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" Target=\"slides/slide1.xml\"/>"
             "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" Target=\"slides/slide2.xml\"/>"
             "</Relationships>"},
            {"ppt/slides/slide1.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
             "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\">"
             "<p:cSld><p:spTree><p:sp><p:txBody><a:p><a:r><a:t>VisualSlideOne</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld></p:sld>"},
            {"ppt/slides/slide2.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\"><p:cSld><p:spTree/></p:cSld></p:sld>"},
        }));
        pulse_test::Result r;
        const bool ok = host.Request(pptx.wstring(), r, MAXDWORD, 1024,
            ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText);
        const size_t p2 = r.text.find(L"\nP\t2\n");
        const size_t img1 = r.text.find(L",32,");
        const size_t img2 = p2 == std::wstring::npos ? std::wstring::npos : r.text.find(L",32,", p2);
        Check(ok && r.response.kind == ipc::PreviewContentKind::Markdown &&
              img1 != std::wstring::npos && (p2 != std::wstring::npos && img1 < p2) && img2 == std::wstring::npos,
              "PPTX renders visual canvas for content slide while keeping empty slide image-free");
    }
    {
        // ODT & ODS native readers
        const fs::path odt = dir / L"doc.odt";
        Write(odt, ZipEntries({
            {"content.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<office:document-content xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\" "
             "xmlns:text=\"urn:oasis:names:tc:opendocument:xmlns:text:1.0\">"
             "<office:body><office:text><text:h text:outline-level=\"1\">OdtTitle</text:h>"
             "<text:p>OdtParagraph</text:p></office:text></office:body></office:document-content>"},
        }));
        pulse_test::Result r;
        Check(host.Request(odt.wstring(), r, MAXDWORD, 1024,
              ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              r.response.kind == ipc::PreviewContentKind::Markdown &&
              r.text.find(L"M\todt\t") != std::wstring::npos &&
              r.text.find(L"OdtTitle") != std::wstring::npos && r.text.find(L"OdtParagraph") != std::wstring::npos,
              "ODT parses headings and paragraphs natively");

        const fs::path ods = dir / L"sheet.ods";
        Write(ods, ZipEntries({
            {"content.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<office:document-content xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\" "
             "xmlns:table=\"urn:oasis:names:tc:opendocument:xmlns:table:1.0\" "
             "xmlns:text=\"urn:oasis:names:tc:opendocument:xmlns:text:1.0\">"
             "<office:body><office:spreadsheet><table:table table:name=\"Budget\">"
             "<table:table-row><table:table-cell><text:p>Item</text:p></table:table-cell>"
             "<table:table-cell><text:p>Amount</text:p></table:table-cell></table:table-row>"
             "<table:table-row><table:table-cell><text:p>Server</text:p></table:table-cell>"
             "<table:table-cell><text:p>1200</text:p></table:table-cell></table:table-row>"
             "</table:table></office:spreadsheet></office:body></office:document-content>"},
        }));
        pulse_test::Result r2;
        Check(host.Request(ods.wstring(), r2, MAXDWORD, 1024,
              ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              r2.response.kind == ipc::PreviewContentKind::Table &&
              r2.text.find(L"S\tods\tBudget\t") != std::wstring::npos &&
              r2.text.find(L"Server\t1200") != std::wstring::npos,
              "ODS parses spreadsheet tables natively");
    }
    {
        // SQLite multi-table read-only preview + non-SQLite .db fallback
        const fs::path db_path = dir / L"test.sqlite";
        sqlite3* db = nullptr;
        const std::string db_u8 = db_path.u8string().empty() ? std::string{} :
            std::string(reinterpret_cast<const char*>(db_path.u8string().data()), db_path.u8string().size());
        bool db_ready = sqlite3_open(db_u8.c_str(), &db) == SQLITE_OK && db != nullptr;
        if (db_ready) {
            db_ready = sqlite3_exec(db,
                "CREATE TABLE alpha(id INT, name TEXT, raw BLOB);"
                "INSERT INTO alpha VALUES(1, 'Alice', X'01020304');"
                "CREATE TABLE beta(k TEXT, v INT);"
                "INSERT INTO beta VALUES('fps', 120);",
                nullptr, nullptr, nullptr) == SQLITE_OK;
            sqlite3_close(db);
        }
        pulse_test::Result r0, r1;
        Check(db_ready &&
              host.Request(db_path.wstring(), r0, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText, 0) &&
              r0.response.kind == ipc::PreviewContentKind::Table &&
              r0.text.find(L"S\tsqlite\talpha\t3\t2\t0\t\t1\n") != std::wstring::npos &&
              r0.text.find(L"S\tsqlite\tbeta\t0\t0\t0\tnot-loaded\t1\n") != std::wstring::npos &&
              r0.text.find(L"W\t2\t1\t0\n") != std::wstring::npos &&
              r0.text.find(L"Alice") != std::wstring::npos &&
              r0.text.find(L"[BLOB 4 B]") != std::wstring::npos,
              "SQLite renders table 0 with BLOB summary and TableView-compatible lazy tab header");
        Check(db_ready &&
              host.Request(db_path.wstring(), r1, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText, 1) &&
              r1.response.kind == ipc::PreviewContentKind::Table &&
              r1.text.find(L"S\tsqlite\tbeta\t2\t2\t0\t\t1\n") != std::wstring::npos &&
              r1.text.find(L"W\t2\t1\t1\n") != std::wstring::npos &&
              r1.text.find(L"fps\t120") != std::wstring::npos,
              "SQLite switches to second table via frame_index");

        const fs::path fake_db = dir / L"thumbs.db";
        Write(fake_db, std::string("\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0A\x0B\x0C\x0D\x0E\x0F", 16));
        pulse_test::Result rfake;
        Check(host.Request(fake_db.wstring(), rfake, MAXDWORD, 1024,
              ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              rfake.response.kind == ipc::PreviewContentKind::Hex,
              "Non-SQLite .db file falls back to Hex without false positive");
    }
    {
        // EML with RFC 2047 UTF-8 Base64 subject, Base64 body, attachment, and double-CR line endings
        const fs::path eml = dir / L"msg.eml";
        Write(eml,
              "From: =?UTF-8?B?5byg5LiJ?= <z@example.com>\r\r\n"
              "To: dev@pulse.local\r\r\n"
              "Subject: =?UTF-8?B?UHVsc2Ug6aKE6KeI5rWL6K+V?=\r\r\n"
              "Content-Type: multipart/mixed; boundary=\"B1\"\r\r\n"
              "\r\r\n"
              "--B1\r\r\n"
              "Content-Type: text/plain; charset=\"utf-8\"\r\r\n"
              "Content-Transfer-Encoding: base64\r\r\n"
              "\r\r\n"
              "5L2g5aW977yM6L+Z5piv5q2j5paH\r\r\n"
              "--B1\r\r\n"
              "Content-Type: application/pdf; name=\"spec.pdf\"\r\r\n"
              "Content-Disposition: attachment; filename=\"spec.pdf\"\r\r\n"
              "Content-Transfer-Encoding: base64\r\r\n"
              "\r\r\n"
              "JVBERi0xLjQK\r\r\n"
              "--B1--\r\r\n");
        pulse_test::Result r;
        Check(host.Request(eml.wstring(), r, MAXDWORD, 1024,
              ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              r.response.kind == ipc::PreviewContentKind::Markdown &&
              r.text.find(L"M\teml\t") != std::wstring::npos &&
              r.text.find(L"Pulse 预览测试") != std::wstring::npos &&
              r.text.find(L"张三") != std::wstring::npos &&
              r.text.find(L"你好，这是正文") != std::wstring::npos &&
              r.text.find(L"spec.pdf") != std::wstring::npos,
              "EML decodes RFC2047 subject/sender, Base64 body, attachments, and CRCRLF endings");
    }
    // ---- Seamless progressive streaming continuation regressions ----
    {
        // 1) PPTX deferred slide canvas on-demand rendering
        const fs::path pptx = dir / L"stream_slides.pptx";
        Write(pptx, ZipEntries({
            {"_rels/.rels",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
             "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"ppt/presentation.xml\"/>"
             "</Relationships>"},
            {"ppt/presentation.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:presentation xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" "
             "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
             "<p:sldIdLst><p:sldId id=\"256\" r:id=\"rId1\"/><p:sldId id=\"257\" r:id=\"rId2\"/><p:sldId id=\"258\" r:id=\"rId3\"/></p:sldIdLst>"
             "<p:sldSz cx=\"12192000\" cy=\"6858000\"/></p:presentation>"},
            {"ppt/_rels/presentation.xml.rels",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
             "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" Target=\"slides/slide1.xml\"/>"
             "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" Target=\"slides/slide2.xml\"/>"
             "<Relationship Id=\"rId3\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide\" Target=\"slides/slide3.xml\"/>"
             "</Relationships>"},
            {"ppt/slides/slide1.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\">"
             "<p:cSld><p:spTree><p:sp><p:txBody><a:p><a:r><a:t>SlideOneUpfront</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld></p:sld>"},
            {"ppt/slides/slide2.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\"><p:cSld><p:spTree/></p:cSld></p:sld>"},
            {"ppt/slides/slide3.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<p:sld xmlns:p=\"http://schemas.openxmlformats.org/presentationml/2006/main\" xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\">"
             "<p:cSld><p:spTree><p:sp><p:txBody><a:p><a:r><a:t>SlideThreeDeferred</a:t></a:r></a:p></p:txBody></p:sp></p:spTree></p:cSld></p:sld>"},
        }));
        pulse_test::Result r0, r2;
        const bool ok0 = host.Request(pptx.wstring(), r0, MAXDWORD, 1024,
            ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText);
        const bool ok2 = host.Request(pptx.wstring(), r2, MAXDWORD, 1024,
            ipc::PreviewRequestKind::Content,
            ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk, 2);
        Check(ok0 && r0.response.kind == ipc::PreviewContentKind::Markdown &&
              r0.text.find(L",32,") != std::wstring::npos &&
              r0.text.find(L"\nD\t1\n") == std::wstring::npos &&
              r0.text.find(L"\nD\t2\n") != std::wstring::npos &&
              ok2 && r2.response.kind == ipc::PreviewContentKind::Text &&
              !r2.text.empty() && fs::exists(r2.text),
              "PPTX streams slide 1 upfront, marks slide 3 deferred, and rasterizes slide 3 on demand");
    }
    {
        // 2) SQLite streaming chunk continuation past 500 rows
        const fs::path db_path = dir / L"stream.sqlite";
        sqlite3* db = nullptr;
        const std::string db_u8(reinterpret_cast<const char*>(db_path.u8string().data()), db_path.u8string().size());
        bool db_ok = sqlite3_open(db_u8.c_str(), &db) == SQLITE_OK && db != nullptr;
        if (db_ok) {
            std::string sql = "BEGIN; CREATE TABLE items(id INT, tag TEXT);";
            for (int i = 0; i < 650; ++i)
                sql += "INSERT INTO items VALUES(" + std::to_string(i) + ",'row_" + std::to_string(i) + "');";
            sql += "COMMIT;";
            db_ok = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
            sqlite3_close(db);
        }
        pulse_test::Result r0, r1;
        Check(db_ok &&
              host.Request(db_path.wstring(), r0, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText, 0) &&
              r0.response.kind == ipc::PreviewContentKind::Table &&
              r0.text.find(L"row_499") != std::wstring::npos &&
              r0.text.find(L"row_649") == std::wstring::npos &&
              host.Request(db_path.wstring(), r1, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                  ipc::PackStreamSheetChunk(0, 1)) &&
              r1.response.kind == ipc::PreviewContentKind::Table &&
              r1.text.rfind(L"PULSETBLCHUNK\t1\nH\t0\t1\t2\t150\t0\n", 0) == 0 &&
              r1.text.find(L"row_500") != std::wstring::npos &&
              r1.text.find(L"row_649") != std::wstring::npos,
              "SQLite streams rows beyond initial 500-row batch via PULSETBLCHUNK");
    }
    {
        // 3) XLSX streaming continuation past 1000-row initial batch
        const fs::path xlsx = dir / L"stream.xlsx";
        std::string sheet_xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\"><sheetData>";
        for (int i = 1; i <= 1250; ++i) {
            sheet_xml += "<row r=\"" + std::to_string(i) + "\"><c r=\"A" + std::to_string(i) +
                         "\" t=\"inlineStr\"><is><t>XRow" + std::to_string(i) + "</t></is></c></row>";
        }
        sheet_xml += "</sheetData></worksheet>";
        Write(xlsx, ZipEntries({
            {"xl/workbook.xml",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
             "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
             "<sheets><sheet name=\"Big\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>"},
            {"xl/_rels/workbook.xml.rels",
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
             "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
             "</Relationships>"},
            {"xl/worksheets/sheet1.xml", sheet_xml},
        }));
        pulse_test::Result r0, r1;
        Check(host.Request(xlsx.wstring(), r0, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText, 0) &&
              r0.response.kind == ipc::PreviewContentKind::Table &&
              r0.text.find(L"XRow1000") != std::wstring::npos &&
              r0.text.find(L"XRow1250") == std::wstring::npos &&
              host.Request(xlsx.wstring(), r1, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                  ipc::PackStreamSheetChunk(0, 1)) &&
              r1.response.kind == ipc::PreviewContentKind::Table &&
              r1.text.rfind(L"PULSETBLCHUNK\t1\nH\t0\t1\t1\t250\t0\n", 0) == 0 &&
              r1.text.find(L"XRow1001") != std::wstring::npos &&
              r1.text.find(L"XRow1250") != std::wstring::npos,
              "XLSX streams rows beyond initial 1000-row batch via ZipEntryStream");
    }
    {
        // 4) CSV streaming continuation beyond 256KB first screen (>512KB file)
        const fs::path csv = dir / L"stream.csv";
        std::string data = "id,payload\n";
        data.reserve(600000);
        for (int i = 0; i < 12000; ++i)
            data += std::to_string(i) + ",alpha_beta_gamma_delta_epsilon_0123456789\n";
        data += "99999,CsvTailMarker\n";
        Write(csv, data);
        pulse_test::Result r0;
        bool ok = host.Request(csv.wstring(), r0, MAXDWORD, 1024,
            ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
            r0.response.kind == ipc::PreviewContentKind::Table &&
            r0.text.find(L"CsvTailMarker") == std::wstring::npos;
        bool found_tail = false;
        for (uint32_t c = 1; ok && c <= 8; ++c) {
            pulse_test::Result rc;
            if (!host.Request(csv.wstring(), rc, MAXDWORD, 1024,
                    ipc::PreviewRequestKind::Content,
                    ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                    ipc::PackStreamSheetChunk(0, c))) { ok = false; break; }
            if (rc.text.find(L"CsvTailMarker") != std::wstring::npos) found_tail = true;
            if (rc.text.find(L"\t0\n") == rc.text.find(L'\n') + 5 + std::to_wstring(c).size()) break;
            if ((rc.response.flags & ipc::kPreviewFlagTruncated) == 0) break;
        }
        Check(ok && found_tail, "CSV streams past initial 256KB screen until EOF marker");
    }
    {
        // 5) DOCX, Markdown, Text streaming continuation + huge-pict RTF
        const fs::path docx = dir / L"stream.docx";
        std::string doc_xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\"><w:body>";
        for (int i = 0; i < 380; ++i)
            doc_xml += "<w:p><w:r><w:t>DocxPara_" + std::to_string(i) + "</w:t></w:r></w:p>";
        doc_xml += "</w:body></w:document>";
        Write(docx, ZipEntries({{"word/document.xml", doc_xml}}));
        pulse_test::Result d0, d1;
        Check(host.Request(docx.wstring(), d0, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              (d0.response.flags & ipc::kPreviewFlagTruncated) != 0 &&
              d0.text.find(L"DocxPara_249") != std::wstring::npos &&
              d0.text.find(L"DocxPara_379") == std::wstring::npos &&
              host.Request(docx.wstring(), d1, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk, 1) &&
              d1.text.rfind(L"PULSEMDCHUNK\t1\nH\t1\t0\n", 0) == 0 &&
              d1.text.find(L"DocxPara_250") != std::wstring::npos &&
              d1.text.find(L"DocxPara_379") != std::wstring::npos,
              "DOCX streams paragraphs beyond 250-block first screen via PULSEMDCHUNK");

        const fs::path md = dir / L"stream.md";
        std::string md_src;
        md_src.reserve(100000);
        for (int i = 0; i < 90; ++i) {
            md_src += "## Section " + std::to_string(i) + "\n\n";
            md_src += std::string(1000, 'm') + "\n\n";
        }
        md_src += "MdStreamTailEnd\n";
        Write(md, md_src);
        pulse_test::Result m0, m1;
        Check(host.Request(md.wstring(), m0, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              (m0.response.flags & ipc::kPreviewFlagTruncated) != 0 &&
              m0.text.find(L"MdStreamTailEnd") == std::wstring::npos &&
              host.Request(md.wstring(), m1, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk, 1) &&
              m1.text.rfind(L"PULSEMDCHUNK\t1\nH\t1\t0\n", 0) == 0 &&
              m1.text.find(L"MdStreamTailEnd") != std::wstring::npos,
              "Markdown streams paragraph-aligned chunks beyond 64KB first screen");

        const fs::path txt = dir / L"stream.log";
        std::string txt_src;
        txt_src.reserve(45000);
        for (int i = 0; i < 800; ++i)
            txt_src += "2026-12-01 INFO \xE6\x97\xA5\xE5\xBF\x97\xE8\xA1\x8C line_" + std::to_string(i) + " payload_0123456789\n";
        txt_src += "TxtStreamTailEnd\n";
        Write(txt, txt_src);
        pulse_test::Result t0, t1;
        Check(host.Request(txt.wstring(), t0, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              (t0.response.flags & ipc::kPreviewFlagTruncated) != 0 &&
              t0.text.find(L"TxtStreamTailEnd") == std::wstring::npos &&
              host.Request(txt.wstring(), t1, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk, 1) &&
              (t1.response.flags & ipc::kPreviewFlagTruncated) == 0 &&
              t1.text.find(L"TxtStreamTailEnd") != std::wstring::npos,
              "Text/Log streams UTF-8 continuation chunks without losing tail content");

        const fs::path rtf = dir / L"huge_pict.rtf";
        std::string rtf_src = "{\\rtf1\\ansi {\\pict\\pngblip ";
        rtf_src.append(1200000, 'a');
        rtf_src += "} \\par AfterPictBodyVisible }";
        Write(rtf, rtf_src);
        pulse_test::Result rtf_res;
        Check(host.Request(rtf.wstring(), rtf_res, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
              rtf_res.response.kind == ipc::PreviewContentKind::Markdown &&
              rtf_res.text.find(L"AfterPictBodyVisible") != std::wstring::npos,
              "RTF skips >1MB embedded hex \\pict group to keep body text visible");
    }
    host.Stop();
    {
        pulse::preview::DocPayload payload(600000);
        payload.Begin(L'p');
        payload.Text(std::wstring(199999, L'a') + L'\xD83D');
        payload.Text(L"\xDE00");
        Check(payload.text().size() == 199999 && payload.full(),
              "surrogate split across separate runs stays intact at limit");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    Check(!ec, "isolated preview fixtures cleaned");
    return failures ? 1 : 0;
}
