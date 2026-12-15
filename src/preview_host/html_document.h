#pragma once

// Sub-2ms native HTML / XHTML / MHTML renderer outputting PULSEMD\t1.
// Reuses XmlPull(html=true) and DocPayload from doc_payload.h, strips scripts
// and styles cleanly, decodes MHTML multipart/related quoted-printable/base64,
// and emits the S\t source record with NO M\t tag so Quick Look's built-in
// "Rendered | Source" toggle activates automatically with zero Chromium/WebView2.

#include "../common/preview_extensions.h"
#include "doc_payload.h"
#include "preview_codec_utils.h"
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::preview {

namespace html_detail {

inline std::string LowerAscii(std::string_view s) { return codec_utils::AsciiLower(s); }

inline std::wstring CollapseSpaces(std::wstring_view in) {
    std::wstring out;
    out.reserve(in.size());
    bool space = false;
    for (wchar_t c : in) {
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') {
            if (!space && !out.empty()) out.push_back(L' ');
            space = true;
        } else {
            out.push_back(c);
            space = false;
        }
    }
    return out;
}

} // namespace html_detail

inline bool MakeHtmlDocument(const std::wstring& path, std::wstring_view extension,
                             std::wstring& out, uint32_t& bytes_read, bool& truncated) {
    out.clear();
    bytes_read = 0;
    truncated = false;

    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(f, &fsz) || fsz.QuadPart <= 0) { CloseHandle(f); return false; }

    constexpr uint64_t kMaxRead = 512u * 1024u;
    const DWORD want = static_cast<DWORD>((std::min<uint64_t>)(static_cast<uint64_t>(fsz.QuadPart), kMaxRead));
    std::vector<unsigned char> raw(want);
    DWORD got = 0;
    const bool ok = ReadFile(f, raw.data(), want, &got, nullptr) && got > 0;
    CloseHandle(f);
    if (!ok) return false;
    raw.resize(got);
    bytes_read = got;
    truncated = static_cast<uint64_t>(fsz.QuadPart) > got;

    if (extension == L".mht" || extension == L".mhtml") {
        std::string_view sv(reinterpret_cast<const char*>(raw.data()), raw.size());
        std::string extracted = codec_utils::ExtractMhtmlHtmlBody(sv);
        if (!extracted.empty()) {
            raw.assign(extracted.begin(), extracted.end());
        }
    }

    const std::wstring html_source = DecodeDocumentText(raw);
    if (html_source.empty()) return false;

    DocPayload doc(512u * 1024u);
    XmlPull pull(html_source, true);

    unsigned style_flags = 0;
    int bold_depth = 0, italic_depth = 0, code_depth = 0, strike_depth = 0, link_depth = 0;
    int quote_depth = 0, list_depth = 0;
    bool in_pre = false, in_title = false, saw_h1 = false;
    std::wstring link_target;
    std::wstring title_text;
    std::vector<int> ordered_counts;

    struct HtmlCell {
        bool is_header = false;
        std::wstring text;
    };
    struct HtmlTableBuffer {
        bool active = false;
        int quote = 0;
        int indent = 0;
        std::vector<std::vector<HtmlCell>> rows;
        bool in_cell = false;
        bool cell_header = false;
        std::wstring cell_text;
    } tbl;

    auto flush_table = [&]() {
        if (!tbl.active) return;
        size_t cols = 0;
        for (const auto& r : tbl.rows) cols = (std::max)(cols, r.size());
        if (cols > 0 && cols <= 32) {
            doc.TableBegin(cols, tbl.quote, tbl.indent);
            for (const auto& r : tbl.rows) {
                if (doc.full()) break;
                doc.TableRow();
                for (size_t c = 0; c < cols; ++c) {
                    const bool hdr = c < r.size() && r[c].is_header;
                    doc.Begin(L't', L"l", 0, 0, hdr ? L"h" : L"");
                    if (c < r.size() && !r[c].text.empty()) {
                        doc.Text(r[c].text, hdr ? kDocBold : 0u);
                    }
                    doc.End(true);
                }
            }
            doc.TableEnd();
        }
        tbl = {};
    };

    auto sync_flags = [&]() {
        style_flags = (bold_depth > 0 ? kDocBold : 0u) |
                      (italic_depth > 0 ? kDocItalic : 0u) |
                      (code_depth > 0 ? kDocCode : 0u) |
                      (strike_depth > 0 ? kDocStrike : 0u) |
                      (link_depth > 0 ? kDocLink : 0u);
    };

    auto ensure_paragraph = [&]() {
        if (!doc.open() && !tbl.active) {
            const std::wstring marker = list_depth > 0
                ? (!ordered_counts.empty() && ordered_counts.back() > 0
                    ? (L"o" + std::to_wstring(ordered_counts.back()++))
                    : std::wstring(L"u"))
                : std::wstring{};
            doc.Begin(L'p', {}, quote_depth, list_depth, marker);
        }
    };

    auto close_open = [&]() {
        if (doc.open()) doc.End(false);
    };

    for (auto kind = pull.Next(); kind != XmlPull::Eof && !doc.full(); kind = pull.Next()) {
        if (kind == XmlPull::Text) {
            if (in_title) {
                title_text += html_detail::CollapseSpaces(pull.text());
                continue;
            }
            if (tbl.active) {
                if (tbl.in_cell) {
                    std::wstring collapsed = html_detail::CollapseSpaces(pull.text());
                    if (!collapsed.empty()) {
                        if ((tbl.cell_text.empty() || tbl.cell_text.back() == L' ') && collapsed.front() == L' ') {
                            collapsed.erase(collapsed.begin());
                        }
                        tbl.cell_text += collapsed;
                    }
                }
                continue;
            }
            if (!doc.open()) {
                const std::wstring trimmed = html_detail::CollapseSpaces(pull.text());
                if (trimmed.empty() || trimmed == L" ") continue;
                ensure_paragraph();
            }
            if (doc.open()) {
                if (in_pre) {
                    doc.Text(pull.text());
                } else {
                    std::wstring collapsed = html_detail::CollapseSpaces(pull.text());
                    if (!collapsed.empty()) {
                        if ((doc.text().empty() || doc.text().back() == L' ') && collapsed.front() == L' ') collapsed.erase(collapsed.begin());
                        doc.Text(collapsed, style_flags, link_depth > 0 ? link_target : std::wstring{});
                    }
                }
            }
            continue;
        }

        const std::wstring& tag = pull.name();
        if (kind == XmlPull::Open) {
            if (tag == L"head" || tag == L"svg" || tag == L"template" || tag == L"noscript") {
                if (tag == L"head") {
                    for (auto hk = pull.Next(); hk != XmlPull::Eof; hk = pull.Next()) {
                        if (hk == XmlPull::Close && pull.name() == L"head") break;
                        if (hk == XmlPull::Open && pull.name() == L"title" && !pull.self_closing()) in_title = true;
                        else if (hk == XmlPull::Close && pull.name() == L"title") in_title = false;
                        else if (hk == XmlPull::Text && in_title) title_text += html_detail::CollapseSpaces(pull.text());
                    }
                    in_title = false;
                } else if (!pull.self_closing()) {
                    pull.SkipElement();
                }
            } else if (tag == L"title" && !pull.self_closing()) {
                in_title = true;
            } else if (tag == L"table") {
                close_open();
                flush_table();
                tbl.active = true;
                tbl.quote = quote_depth;
                tbl.indent = list_depth;
            } else if (tbl.active && tag == L"tr") {
                tbl.rows.emplace_back();
            } else if (tbl.active && (tag == L"td" || tag == L"th")) {
                if (tbl.rows.empty()) tbl.rows.emplace_back();
                tbl.in_cell = true;
                tbl.cell_header = (tag == L"th");
                tbl.cell_text.clear();
            } else if (tag == L"h1" || tag == L"h2" || tag == L"h3" || tag == L"h4" || tag == L"h5" || tag == L"h6") {
                close_open();
                if (tag == L"h1") saw_h1 = true;
                doc.Begin(L'h', std::wstring(1, tag[1]), quote_depth, list_depth);
            } else if (tag == L"p" || tag == L"div" || tag == L"section" || tag == L"article" || tag == L"header" || tag == L"footer") {
                if (!tbl.active) close_open();
                if (tag == L"p" && !tbl.active) doc.Begin(L'p', {}, quote_depth, list_depth);
            } else if (tag == L"blockquote") {
                close_open();
                ++quote_depth;
            } else if (tag == L"ul") {
                close_open();
                ++list_depth;
                ordered_counts.push_back(0);
            } else if (tag == L"ol") {
                close_open();
                ++list_depth;
                ordered_counts.push_back(1);
            } else if (tag == L"li") {
                close_open();
                const std::wstring marker = (!ordered_counts.empty() && ordered_counts.back() > 0)
                    ? (L"o" + std::to_wstring(ordered_counts.back()++))
                    : std::wstring(L"u");
                doc.Begin(L'p', {}, quote_depth, (std::max)(1, list_depth), marker);
            } else if (tag == L"pre") {
                close_open();
                in_pre = true;
                doc.Begin(L'c', L"html", quote_depth, list_depth);
            } else if (tag == L"hr") {
                close_open();
                doc.Rule();
            } else if (tag == L"br") {
                if (tbl.in_cell) tbl.cell_text.push_back(L' ');
                else if (doc.open()) doc.Text(L"\n");
            } else if (tag == L"b" || tag == L"strong") {
                ++bold_depth; sync_flags();
            } else if (tag == L"i" || tag == L"em") {
                ++italic_depth; sync_flags();
            } else if (tag == L"code" || tag == L"kbd" || tag == L"samp") {
                if (!in_pre) { ++code_depth; sync_flags(); }
            } else if (tag == L"s" || tag == L"del" || tag == L"strike") {
                ++strike_depth; sync_flags();
            } else if (tag == L"a") {
                ++link_depth;
                link_target = pull.Attr(L"href");
                sync_flags();
            } else if (tag == L"img") {
                const auto alt = pull.Attr(L"alt");
                if (!alt.empty()) {
                    if (tbl.in_cell) tbl.cell_text += L"[" + alt + L"]";
                    else {
                        ensure_paragraph();
                        if (doc.open()) doc.Text(L"[" + alt + L"]", kDocItalic);
                    }
                }
            }
        } else if (kind == XmlPull::Close) {
            if (tag == L"title") {
                in_title = false;
            } else if (tbl.active && (tag == L"td" || tag == L"th")) {
                if (tbl.in_cell && !tbl.rows.empty()) {
                    while (!tbl.cell_text.empty() && tbl.cell_text.back() == L' ') tbl.cell_text.pop_back();
                    tbl.rows.back().push_back({tbl.cell_header, std::move(tbl.cell_text)});
                }
                tbl.in_cell = false;
                tbl.cell_text.clear();
            } else if (tbl.active && tag == L"tr") {
                tbl.in_cell = false;
            } else if (tbl.active && tag == L"table") {
                flush_table();
            } else if (tag == L"h1" || tag == L"h2" || tag == L"h3" || tag == L"h4" || tag == L"h5" || tag == L"h6" || tag == L"p" || tag == L"li") {
                if (!tbl.active) close_open();
            } else if (tag == L"blockquote") {
                close_open();
                if (quote_depth > 0) --quote_depth;
            } else if (tag == L"ul" || tag == L"ol") {
                close_open();
                if (list_depth > 0) --list_depth;
                if (!ordered_counts.empty()) ordered_counts.pop_back();
            } else if (tag == L"pre") {
                close_open();
                in_pre = false;
            } else if (tag == L"b" || tag == L"strong") {
                if (bold_depth > 0) --bold_depth; sync_flags();
            } else if (tag == L"i" || tag == L"em") {
                if (italic_depth > 0) --italic_depth; sync_flags();
            } else if (tag == L"code" || tag == L"kbd" || tag == L"samp") {
                if (!in_pre && code_depth > 0) { --code_depth; sync_flags(); }
            } else if (tag == L"s" || tag == L"del" || tag == L"strike") {
                if (strike_depth > 0) --strike_depth; sync_flags();
            } else if (tag == L"a") {
                if (link_depth > 0) --link_depth;
                if (link_depth == 0) link_target.clear();
                sync_flags();
            }
        }
    }
    flush_table();
    close_open();

    // If HTML had <title> but no rendered blocks or no <h1>, prepend a clean title block.
    if (!title_text.empty() && (!saw_h1 || doc.blocks() == 0)) {
        DocPayload titled(512u * 1024u);
        titled.Begin(L'h', L"1");
        titled.Text(title_text);
        titled.End();
        const size_t hdr_nl = doc.str().find(L'\n');
        if (hdr_nl != std::wstring::npos && hdr_nl + 1 < doc.str().size()) {
            doc.str() = titled.str() + doc.str().substr(hdr_nl + 1);
        } else {
            doc.str() = std::move(titled.str());
        }
    }
    if (doc.blocks() == 0) {
        doc.Begin(L'p');
        doc.Text(L"(Empty HTML document)");
        doc.End();
    }

    // Append S\t source record (capped at 128 KiB chars) with NO M\t tag so
    // QuickLook's "Rendered | Source" toggle works automatically.
    std::wstring s_rec = L"S\t";
    const size_t src_cap = 128u * 1024u;
    AppendPayloadField(s_rec, std::wstring_view(html_source).substr(0, src_cap));
    out = std::move(doc.str());
    out += s_rec;
    out.push_back(L'\n');
    return true;
}

} // namespace pulse::preview
