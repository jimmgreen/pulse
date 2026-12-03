// email_document.cpp — RFC 5322 / MIME (.eml) native preview (see email_document.h).
#include "email_document.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../ipc/preview_protocol.h"
#include "doc_payload.h"

namespace pulse::preview {
namespace {

constexpr DWORD kMaxEmailReadBytes = 4u * 1024u * 1024u;
constexpr int kMaxMimeDepth = 6;

std::string LowerAscii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

std::string TrimAscii(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

UINT CodePageFromCharset(std::string_view raw) {
    std::string cs = LowerAscii(TrimAscii(raw));
    if (cs.empty() || cs == "utf-8" || cs == "utf8" || cs == "us-ascii" || cs == "ascii") return CP_UTF8;
    if (cs == "gbk" || cs == "gb2312" || cs == "gb18030" || cs == "cp936") return 936;
    if (cs == "big5" || cs == "cp950") return 950;
    if (cs == "shift_jis" || cs == "shift-jis" || cs == "sjis" || cs == "cp932") return 932;
    if (cs == "euc-kr" || cs == "ks_c_5601-1987" || cs == "cp949") return 949;
    if (cs == "iso-8859-1" || cs == "latin1") return 28591;
    if (cs == "windows-1252" || cs == "cp1252") return 1252;
    if (cs == "windows-1251" || cs == "cp1251") return 1251;
    if (cs == "koi8-r") return 20866;
    return CP_UTF8;
}

std::wstring DecodeCharset(std::string_view bytes, std::string_view charset) {
    if (bytes.empty()) return {};
    const UINT cp = CodePageFromCharset(charset);
    DWORD flags = cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    int n = MultiByteToWideChar(cp, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    UINT actual_cp = cp;
    if (n <= 0 && cp == CP_UTF8) {
        actual_cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(actual_cp, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(actual_cp, flags, bytes.data(), static_cast<int>(bytes.size()), out.data(), n);
    return out;
}

std::string DecodeBase64(std::string_view in) {
    std::string out;
    out.reserve(in.size() * 3 / 4);
    uint32_t bits = 0;
    int count = 0;
    for (char c : in) {
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else continue;
        bits = (bits << 6) | static_cast<uint32_t>(v);
        if (++count == 4) {
            out.push_back(static_cast<char>((bits >> 16) & 0xFF));
            out.push_back(static_cast<char>((bits >> 8) & 0xFF));
            out.push_back(static_cast<char>(bits & 0xFF));
            bits = 0;
            count = 0;
        }
    }
    if (count == 3) {
        out.push_back(static_cast<char>((bits >> 10) & 0xFF));
        out.push_back(static_cast<char>((bits >> 2) & 0xFF));
    } else if (count == 2) {
        out.push_back(static_cast<char>((bits >> 4) & 0xFF));
    }
    return out;
}

std::string DecodeQuotedPrintable(std::string_view in, bool header_q_mode) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (header_q_mode && c == '_') {
            out.push_back(' ');
        } else if (c == '=') {
            if (!header_q_mode && i + 1 < in.size() && in[i + 1] == '\n') {
                ++i;
            } else if (!header_q_mode && i + 2 < in.size() && in[i + 1] == '\r' && in[i + 2] == '\n') {
                i += 2;
            } else if (i + 2 < in.size()) {
                const int hi = HexVal(in[i + 1]);
                const int lo = HexVal(in[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 2;
                } else {
                    out.push_back(c);
                }
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Decodes RFC 2047 encoded-words (`=?charset?B|Q?text?=`) in mail headers.
std::wstring DecodeRfc2047(std::string_view raw) {
    std::wstring out;
    size_t i = 0;
    bool prev_encoded = false;
    while (i < raw.size()) {
        const size_t start = raw.find("=?", i);
        if (start == std::string_view::npos) {
            out += DecodeCharset(raw.substr(i), "utf-8");
            break;
        }
        const std::string_view between = raw.substr(i, start - i);
        bool only_space = true;
        for (char c : between) {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') { only_space = false; break; }
        }
        if (!(prev_encoded && only_space) && !between.empty()) {
            out += DecodeCharset(between, "utf-8");
        }
        const size_t q1 = raw.find('?', start + 2);
        const size_t q2 = q1 != std::string_view::npos ? raw.find('?', q1 + 1) : std::string_view::npos;
        const size_t end = q2 != std::string_view::npos ? raw.find("?=", q2 + 1) : std::string_view::npos;
        if (q1 == std::string_view::npos || q2 == std::string_view::npos || end == std::string_view::npos ||
            q2 - q1 != 2) {
            out += DecodeCharset(raw.substr(start, 2), "utf-8");
            i = start + 2;
            prev_encoded = false;
            continue;
        }
        const std::string_view charset = raw.substr(start + 2, q1 - (start + 2));
        const char enc = static_cast<char>(std::toupper(static_cast<unsigned char>(raw[q1 + 1])));
        const std::string_view payload = raw.substr(q2 + 1, end - (q2 + 1));
        if (enc == 'B') {
            out += DecodeCharset(DecodeBase64(payload), charset);
            i = end + 2;
            prev_encoded = true;
        } else if (enc == 'Q') {
            out += DecodeCharset(DecodeQuotedPrintable(payload, true), charset);
            i = end + 2;
            prev_encoded = true;
        } else {
            out += DecodeCharset(raw.substr(start, 2), "utf-8");
            i = start + 2;
            prev_encoded = false;
        }
    }
    return out;
}

std::string ExtractHeaderParam(std::string_view header_val, std::string_view param_lower) {
    const std::string lower = LowerAscii(header_val);
    size_t pos = 0;
    while (pos < lower.size()) {
        const size_t found = lower.find(param_lower, pos);
        if (found == std::string::npos) return {};
        const bool boundary_before = found == 0 || lower[found - 1] == ';' ||
                                     lower[found - 1] == ' ' || lower[found - 1] == '\t';
        size_t eq = found + param_lower.size();
        while (eq < lower.size() && (lower[eq] == ' ' || lower[eq] == '\t')) ++eq;
        if (boundary_before && eq < lower.size() && lower[eq] == '=') {
            size_t v = eq + 1;
            while (v < header_val.size() && (header_val[v] == ' ' || header_val[v] == '\t')) ++v;
            if (v < header_val.size() && header_val[v] == '"') {
                ++v;
                std::string val;
                while (v < header_val.size() && header_val[v] != '"') {
                    if (header_val[v] == '\\' && v + 1 < header_val.size()) ++v;
                    val.push_back(header_val[v++]);
                }
                return val;
            }
            size_t end = v;
            while (end < header_val.size() && header_val[end] != ';' &&
                   header_val[end] != '\r' && header_val[end] != '\n')
                ++end;
            return TrimAscii(header_val.substr(v, end - v));
        }
        pos = found + 1;
    }
    return {};
}

struct HeaderMap {
    std::vector<std::pair<std::string, std::string>> entries;

    std::string Get(std::string_view lower_name) const {
        for (const auto& [k, v] : entries) {
            if (k == lower_name) return v;
        }
        return {};
    }
};

void ParseHeadersAndBody(std::string_view raw, HeaderMap& headers, std::string_view& body) {
    body = {};
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        const bool has_nl = eol != std::string_view::npos;
        if (!has_nl) eol = raw.size();
        std::string_view line = raw.substr(pos, eol - pos);
        pos = has_nl ? eol + 1 : raw.size();
        while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) {
            body = raw.substr(pos);
            break;
        }
        if ((line[0] == ' ' || line[0] == '\t') && !headers.entries.empty()) {
            headers.entries.back().second += ' ';
            headers.entries.back().second += TrimAscii(line);
        } else {
            const size_t colon = line.find(':');
            if (colon != std::string_view::npos && colon > 0) {
                headers.entries.emplace_back(LowerAscii(TrimAscii(line.substr(0, colon))),
                                             TrimAscii(line.substr(colon + 1)));
            }
        }
    }
}

std::wstring HtmlToPlainText(const std::wstring& html) {
    std::wstring out;
    out.reserve(html.size() / 2 + 64);
    bool in_tag = false;
    bool skip_block = false;
    std::wstring tag;
    for (size_t i = 0; i < html.size(); ++i) {
        const wchar_t c = html[i];
        if (c == L'<') {
            in_tag = true;
            tag.clear();
            continue;
        }
        if (in_tag) {
            if (c == L'>') {
                in_tag = false;
                std::wstring lower = tag;
                for (auto& ch : lower) ch = static_cast<wchar_t>(std::towlower(ch));
                const bool closing = !lower.empty() && lower[0] == L'/';
                std::wstring name = closing ? lower.substr(1) : lower;
                const size_t sp = name.find_first_of(L" \t\r\n/");
                if (sp != std::wstring::npos) name.resize(sp);
                if (name == L"style" || name == L"script" || name == L"head") {
                    skip_block = !closing;
                } else if (!skip_block && (name == L"br" || name == L"p" || name == L"div" ||
                                           name == L"li" || name == L"tr" || name == L"h1" ||
                                           name == L"h2" || name == L"h3")) {
                    if (!out.empty() && out.back() != L'\n') out += L'\n';
                }
            } else if (tag.size() < 48) {
                tag += c;
            }
            continue;
        }
        if (skip_block) continue;
        if (c == L'&') {
            const size_t semi = html.find(L';', i);
            if (semi != std::wstring::npos && semi - i <= 10) {
                const std::wstring ent = html.substr(i, semi - i + 1);
                if (ent == L"&nbsp;") { out += L' '; i = semi; continue; }
                out += DecodeXmlEntities(ent);
                i = semi;
                continue;
            }
        }
        out += c;
    }
    return out;
}

struct Attachment {
    std::wstring name;
    size_t size_bytes = 0;
};

struct ParsedEmail {
    std::wstring plain_body;
    std::wstring html_body;
    std::vector<Attachment> attachments;
};

std::string DecodeTransfer(std::string_view body, const std::string& encoding) {
    const std::string enc = LowerAscii(TrimAscii(encoding));
    if (enc == "base64") return DecodeBase64(body);
    if (enc == "quoted-printable") return DecodeQuotedPrintable(body, false);
    return std::string(body);
}

void WalkMimePart(const HeaderMap& headers, std::string_view body, ParsedEmail& out, int depth) {
    if (depth > kMaxMimeDepth) return;
    const std::string ct = headers.Get("content-type");
    const std::string ct_lower = LowerAscii(ct);
    const std::string cd = headers.Get("content-disposition");
    const std::string cd_lower = LowerAscii(cd);
    const std::string cte = headers.Get("content-transfer-encoding");

    if (ct_lower.rfind("multipart/", 0) == 0) {
        const std::string boundary = ExtractHeaderParam(ct, "boundary");
        if (boundary.empty()) return;
        const std::string delim = "--" + boundary;
        size_t pos = body.find(delim);
        while (pos != std::string_view::npos) {
            pos += delim.size();
            if (pos + 2 <= body.size() && body[pos] == '-' && body[pos + 1] == '-') break;
            while (pos < body.size() && body[pos] == '\r') ++pos;
            if (pos < body.size() && body[pos] == '\n') ++pos;
            const size_t next = body.find(delim, pos);
            std::string_view part = next == std::string_view::npos ? body.substr(pos) : body.substr(pos, next - pos);
            while (!part.empty() && (part.back() == '\n' || part.back() == '\r')) part.remove_suffix(1);
            if (!part.empty()) {
                HeaderMap part_headers;
                std::string_view part_body;
                ParseHeadersAndBody(part, part_headers, part_body);
                WalkMimePart(part_headers, part_body, out, depth + 1);
            }
            pos = next;
        }
        return;
    }

    std::string filename = ExtractHeaderParam(cd, "filename");
    if (filename.empty()) filename = ExtractHeaderParam(ct, "name");
    const bool is_attachment = cd_lower.rfind("attachment", 0) == 0 ||
                               (!filename.empty() && ct_lower.rfind("text/", 0) != 0);
    if (is_attachment) {
        if (out.attachments.size() < 64) {
            const std::string decoded = DecodeTransfer(body, cte);
            std::wstring wname = filename.empty() ? std::wstring(L"attachment") : DecodeRfc2047(filename);
            out.attachments.push_back({std::move(wname), decoded.size()});
        }
        return;
    }

    const std::string charset = ExtractHeaderParam(ct, "charset");
    const std::string decoded = DecodeTransfer(body, cte);
    if (ct_lower.empty() || ct_lower.rfind("text/plain", 0) == 0) {
        if (out.plain_body.size() < 65536) {
            if (!out.plain_body.empty()) out.plain_body += L"\n\n";
            out.plain_body += DecodeCharset(decoded, charset);
        }
    } else if (ct_lower.rfind("text/html", 0) == 0) {
        if (out.html_body.size() < 65536) {
            out.html_body += HtmlToPlainText(DecodeCharset(decoded, charset));
        }
    }
}

std::wstring FormatBytes(size_t n) {
    wchar_t buf[48]{};
    if (n >= 1024u * 1024u) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(n) / (1024.0 * 1024.0));
    } else if (n >= 1024u) {
        swprintf_s(buf, L"%.1f KB", static_cast<double>(n) / 1024.0);
    } else {
        swprintf_s(buf, L"%zu B", n);
    }
    return buf;
}

} // namespace

bool IsEmailExtension(std::wstring_view extension) {
    if (extension.size() != 4 || extension[0] != L'.') return false;
    return std::towlower(extension[1]) == L'e' &&
           std::towlower(extension[2]) == L'm' &&
           std::towlower(extension[3]) == L'l';
}

bool MakeEmailDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                       bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    const bool sized = GetFileSizeEx(h, &sz) != 0;
    const uint64_t file_size = sized && sz.QuadPart > 0 ? static_cast<uint64_t>(sz.QuadPart) : 0;
    const DWORD to_read = static_cast<DWORD>((std::min<uint64_t>)(file_size, kMaxEmailReadBytes));
    if (to_read == 0) {
        CloseHandle(h);
        return false;
    }
    std::string raw(to_read, '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(h, raw.data(), to_read, &got, nullptr);
    CloseHandle(h);
    if (!ok || got == 0) return false;
    raw.resize(got);
    bytes_read = got;
    truncated = file_size > got;

    HeaderMap headers;
    std::string_view body;
    ParseHeadersAndBody(raw, headers, body);
    const std::string raw_subject = headers.Get("subject");
    const std::string raw_from = headers.Get("from");
    const std::string raw_to = headers.Get("to");
    const std::string raw_cc = headers.Get("cc");
    const std::string raw_date = headers.Get("date");
    if (raw_subject.empty() && raw_from.empty() && raw_to.empty() && headers.Get("content-type").empty()) {
        return false;
    }

    ParsedEmail parsed;
    WalkMimePart(headers, body, parsed, 0);

    const std::wstring subject = raw_subject.empty() ? std::wstring(L"(No Subject)") : DecodeRfc2047(raw_subject);
    const std::wstring from = DecodeRfc2047(raw_from);
    const std::wstring to = DecodeRfc2047(raw_to);
    const std::wstring cc = DecodeRfc2047(raw_cc);
    const std::wstring date = DecodeRfc2047(raw_date);
    const std::wstring& final_body = !parsed.plain_body.empty() ? parsed.plain_body : parsed.html_body;

    size_t words = 0;
    bool in_word = false;
    for (wchar_t c : final_body) {
        if (c >= 0x4E00 && c <= 0x9FFF) { ++words; in_word = false; }
        else if (std::iswspace(c)) in_word = false;
        else if (!in_word) { ++words; in_word = true; }
    }

    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    out.Record(L"M\teml\t" + std::to_wstring(words));

    out.Begin(L'h', L"1");
    out.Text(subject);
    out.End();

    std::vector<std::pair<std::wstring, std::wstring>> meta;
    if (!from.empty()) meta.emplace_back(L"From", from);
    if (!to.empty()) meta.emplace_back(L"To", to);
    if (!cc.empty()) meta.emplace_back(L"Cc", cc);
    if (!date.empty()) meta.emplace_back(L"Date", date);
    if (!meta.empty()) {
        out.TableBegin(2);
        for (const auto& [k, v] : meta) {
            out.TableRow();
            out.Begin(L't');
            out.Text(k, kDocBold);
            out.End(true);
            out.Begin(L't');
            out.Text(v);
            out.End(true);
        }
        out.TableEnd();
    }

    out.Rule();

    // Emit body split into clean paragraphs.
    std::wstring para;
    auto flush_para = [&]() {
        size_t a = 0, b = para.size();
        while (a < b && (para[a] == L' ' || para[a] == L'\t' || para[a] == L'\r' || para[a] == L'\n')) ++a;
        while (b > a && (para[b - 1] == L' ' || para[b - 1] == L'\t' || para[b - 1] == L'\r' || para[b - 1] == L'\n')) --b;
        if (b > a && !out.full()) {
            out.Begin(L'p');
            out.Text(std::wstring_view(para).substr(a, b - a));
            out.End();
        }
        para.clear();
    };

    for (size_t i = 0; i < final_body.size() && !out.full(); ++i) {
        const wchar_t c = final_body[i];
        if (c == L'\r') continue;
        if (c == L'\n') {
            if (i + 1 < final_body.size() && (final_body[i + 1] == L'\n' ||
                (final_body[i + 1] == L'\r' && i + 2 < final_body.size() && final_body[i + 2] == L'\n'))) {
                flush_para();
            } else {
                para += L'\n';
            }
        } else {
            para += c;
        }
    }
    flush_para();

    if (!parsed.attachments.empty() && !out.full()) {
        out.Rule();
        out.Begin(L'h', L"2");
        out.Text(L"Attachments (" + std::to_wstring(parsed.attachments.size()) + L")");
        out.End();
        for (const auto& att : parsed.attachments) {
            if (out.full()) break;
            out.Begin(L'p', {}, 0, 1, L"\u2022");
            out.Text(att.name, kDocBold);
            out.Text(L"  (" + FormatBytes(att.size_bytes) + L")");
            out.End();
        }
    }

    truncated = truncated || out.full();
    payload = std::move(out.str());
    return !payload.empty();
}

} // namespace pulse::preview
