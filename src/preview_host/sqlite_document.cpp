// sqlite_document.cpp — read-only SQLite 3 preview into PULSETBL\t1 (see sqlite_document.h).
#include "sqlite_document.h"

#include <windows.h>
#include <sqlite3.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

#include "../ipc/preview_protocol.h"

namespace pulse::preview {
namespace {

constexpr size_t kMaxTables = 128;
constexpr size_t kMaxCols = 64;
constexpr size_t kMaxRows = 500;
constexpr size_t kMaxCellChars = 256;

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const char* data, int len) {
    if (!data || len <= 0) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, data, len, nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, data, len, out.data(), n);
    return out;
}

bool HasSqlite3Magic(const std::wstring& path, uint32_t& file_size_out) {
    file_size_out = 0;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        file_size_out = static_cast<uint32_t>((std::min<uint64_t>)(
            static_cast<uint64_t>(sz.QuadPart), 0xFFFFFFFFull));
    }
    char header[16]{};
    DWORD read = 0;
    const BOOL ok = ReadFile(h, header, sizeof(header), &read, nullptr);
    CloseHandle(h);
    static constexpr char kMagic[16] = "SQLite format 3";
    return ok && read == sizeof(header) && std::memcmp(header, kMagic, 16) == 0;
}

std::string BuildSqliteUri(const std::wstring& raw_path, bool immutable) {
    std::wstring p = raw_path;
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        p = L"\\\\" + p.substr(8);
    } else if (p.rfind(L"\\\\?\\", 0) == 0) {
        p = p.substr(4);
    }
    const std::string utf8 = WideToUtf8(p);
    std::string uri = "file:";
    const bool unc = utf8.size() >= 2 && (utf8[0] == '\\' || utf8[0] == '/') &&
                     (utf8[1] == '\\' || utf8[1] == '/');
    size_t start = 0;
    if (unc) {
        uri += "//";
        start = 2;
    } else if (utf8.size() >= 2 && utf8[1] == ':') {
        uri += "/";
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (size_t i = start; i < utf8.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c == '\\') {
            uri.push_back('/');
        } else if (c == '?' || c == '#' || c == '%' || c <= 0x20) {
            uri.push_back('%');
            uri.push_back(kHex[c >> 4]);
            uri.push_back(kHex[c & 0xF]);
        } else {
            uri.push_back(static_cast<char>(c));
        }
    }
    uri += immutable ? "?mode=ro&immutable=1" : "?mode=ro";
    return uri;
}

std::string QuoteSqlIdent(const std::string& name) {
    std::string out;
    out.reserve(name.size() + 2);
    out.push_back('"');
    for (char c : name) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

void AppendEscapedCell(std::wstring& out, std::wstring_view text) {
    size_t written = 0;
    for (wchar_t c : text) {
        if (written >= kMaxCellChars) {
            out += L'\u2026';
            break;
        }
        if (c == L'\\') {
            out += L"\\\\";
        } else if (c == L'\t') {
            out += L"\\t";
        } else if (c == L'\n') {
            out += L" ";
        } else if (c == L'\r') {
            continue;
        } else if (c < 0x20) {
            out += L' ';
        } else {
            out += c;
        }
        ++written;
    }
}

struct DbGuard {
    sqlite3* db = nullptr;
    ~DbGuard() {
        if (db) sqlite3_close_v2(db);
    }
};

struct StmtGuard {
    sqlite3_stmt* stmt = nullptr;
    ~StmtGuard() {
        if (stmt) sqlite3_finalize(stmt);
    }
};

} // namespace

bool IsSqliteExtension(std::wstring_view extension) {
    if (extension.size() < 3 || extension.size() > 8 || extension[0] != L'.') return false;
    std::wstring lower(extension);
    for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
    return lower == L".sqlite" || lower == L".sqlite3" || lower == L".db" ||
           lower == L".db3" || lower == L".s3db";
}

bool MakeSqliteTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                     bool& truncated, uint32_t table_index) {
    payload.clear();
    bytes_read = 0;
    truncated = false;

    uint32_t file_size = 0;
    if (!HasSqlite3Magic(path, file_size)) return false;

    DbGuard guard;
    const std::string uri_imm = BuildSqliteUri(path, true);
    int rc = sqlite3_open_v2(uri_imm.c_str(), &guard.db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    if (rc != SQLITE_OK || !guard.db) {
        if (guard.db) { sqlite3_close_v2(guard.db); guard.db = nullptr; }
        const std::string uri_ro = BuildSqliteUri(path, false);
        rc = sqlite3_open_v2(uri_ro.c_str(), &guard.db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
        if (rc != SQLITE_OK || !guard.db) return false;
    }
    sqlite3_busy_timeout(guard.db, 150);

    std::vector<std::string> tables;
    {
        StmtGuard q;
        static constexpr char kListSql[] =
            "SELECT name FROM sqlite_master WHERE type IN ('table','view') "
            "AND name NOT LIKE 'sqlite_%' ORDER BY type, name LIMIT 128";
        if (sqlite3_prepare_v2(guard.db, kListSql, -1, &q.stmt, nullptr) != SQLITE_OK || !q.stmt) {
            return false;
        }
        while (sqlite3_step(q.stmt) == SQLITE_ROW && tables.size() < kMaxTables) {
            const unsigned char* name = sqlite3_column_text(q.stmt, 0);
            const int len = sqlite3_column_bytes(q.stmt, 0);
            if (name && len > 0) tables.emplace_back(reinterpret_cast<const char*>(name), static_cast<size_t>(len));
        }
    }
    if (tables.empty()) return false;

    const size_t selected = table_index < tables.size() ? static_cast<size_t>(table_index) : 0;
    const std::string sql = "SELECT * FROM " + QuoteSqlIdent(tables[selected]) +
                            " LIMIT " + std::to_string(kMaxRows + 1);
    StmtGuard data_q;
    if (sqlite3_prepare_v2(guard.db, sql.c_str(), -1, &data_q.stmt, nullptr) != SQLITE_OK || !data_q.stmt) {
        return false;
    }

    const int raw_cols = sqlite3_column_count(data_q.stmt);
    if (raw_cols <= 0) return false;
    const size_t total_cols = static_cast<size_t>(raw_cols);
    const size_t cols = (std::min)(total_cols, kMaxCols);

    std::vector<std::vector<std::wstring>> rows;
    rows.reserve(64);
    std::vector<std::wstring> header_row;
    header_row.reserve(cols);
    for (size_t c = 0; c < cols; ++c) {
        const char* cname = sqlite3_column_name(data_q.stmt, static_cast<int>(c));
        header_row.push_back(cname ? Utf8ToWide(cname, static_cast<int>(std::strlen(cname))) : L"");
    }
    rows.push_back(std::move(header_row));

    std::vector<std::pair<size_t, size_t>> numeric_cells;
    bool row_truncated = false;
    while (true) {
        const int step_rc = sqlite3_step(data_q.stmt);
        if (step_rc == SQLITE_ROW) {
            if (rows.size() > kMaxRows) {
                row_truncated = true;
                break;
            }
            const size_t r_idx = rows.size();
            std::vector<std::wstring> row;
            row.reserve(cols);
            for (size_t c = 0; c < cols; ++c) {
                const int type = sqlite3_column_type(data_q.stmt, static_cast<int>(c));
                if (type == SQLITE_NULL) {
                    row.emplace_back(L"NULL");
                } else if (type == SQLITE_BLOB) {
                    const int blob_bytes = sqlite3_column_bytes(data_q.stmt, static_cast<int>(c));
                    wchar_t buf[48]{};
                    swprintf_s(buf, L"[BLOB %d B]", blob_bytes);
                    row.emplace_back(buf);
                } else {
                    const unsigned char* txt = sqlite3_column_text(data_q.stmt, static_cast<int>(c));
                    const int len = sqlite3_column_bytes(data_q.stmt, static_cast<int>(c));
                    row.push_back(txt && len > 0 ? Utf8ToWide(reinterpret_cast<const char*>(txt), len) : L"");
                    if (type == SQLITE_INTEGER || type == SQLITE_FLOAT) {
                        numeric_cells.emplace_back(r_idx, c);
                    }
                }
            }
            rows.push_back(std::move(row));
        } else {
            break;
        }
    }

    truncated = row_truncated || total_cols > kMaxCols;
    bytes_read = file_size;

    const size_t limit = ipc::kPreviewMaxTableChars;
    payload.reserve((std::min)(limit, static_cast<size_t>(65536)));
    payload += L"PULSETBL\t1\n";

    for (size_t ti = 0; ti < tables.size(); ++ti) {
        const std::wstring tname = Utf8ToWide(tables[ti].data(), static_cast<int>(tables[ti].size()));
        if (ti != selected) {
            payload += L"S\tsqlite\t";
            AppendEscapedCell(payload, tname);
            payload += L"\t0\t0\t0\tnot-loaded\t1\n";
            continue;
        }
        std::wstring body;
        body += L"Z\t1\t0\n";
        size_t written_rows = 0;
        for (size_t r_idx = 0; r_idx < rows.size(); ++r_idx) {
            std::wstring line = L"R";
            for (size_t c = 0; c < cols; ++c) {
                line += L'\t';
                if (r_idx == 0) line += L'\x0001';
                if (c < rows[r_idx].size()) AppendEscapedCell(line, rows[r_idx][c]);
            }
            line += L'\n';
            if (payload.size() + body.size() + line.size() + 512 > limit) {
                truncated = true;
                break;
            }
            body += line;
            ++written_rows;
        }
        if (written_rows > 0) {
            // Emit fills and numeric right-alignments after R records so TableView accepts them.
            for (size_t c = 0; c < cols; ++c) {
                std::wstring rec = L"F\t0\t" + std::to_wstring(c) + L"\tFFE8EEF5\n";
                if (payload.size() + body.size() + rec.size() + 256 > limit) break;
                body += rec;
            }
            for (const auto& [r_idx, c_idx] : numeric_cells) {
                if (r_idx >= written_rows) continue;
                std::wstring rec = L"A\t" + std::to_wstring(r_idx) + L"\t" + std::to_wstring(c_idx) + L"\t3\n";
                if (payload.size() + body.size() + rec.size() + 256 > limit) break;
                body += rec;
            }
        }
        payload += L"S\tsqlite\t";
        AppendEscapedCell(payload, tname);
        payload += L"\t" + std::to_wstring(cols) + L"\t" + std::to_wstring(written_rows) +
                   L"\t" + (truncated ? L"1" : L"0") + L"\t\t1\n";
        payload += body;
    }
    payload += L"W\t" + std::to_wstring(tables.size()) + L"\t1\t" + std::to_wstring(selected) + L"\n";
    return true;
}

bool MakeSqliteTableChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                          bool& truncated, uint32_t table_index, uint32_t chunk_index) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (chunk_index == 0) return false;

    uint32_t file_size = 0;
    if (!HasSqlite3Magic(path, file_size)) return false;

    DbGuard guard;
    const std::string uri_imm = BuildSqliteUri(path, true);
    int rc = sqlite3_open_v2(uri_imm.c_str(), &guard.db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    if (rc != SQLITE_OK || !guard.db) {
        if (guard.db) { sqlite3_close_v2(guard.db); guard.db = nullptr; }
        const std::string uri_ro = BuildSqliteUri(path, false);
        rc = sqlite3_open_v2(uri_ro.c_str(), &guard.db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
        if (rc != SQLITE_OK || !guard.db) return false;
    }
    sqlite3_busy_timeout(guard.db, 150);

    std::vector<std::string> tables;
    {
        StmtGuard q;
        static constexpr char kListSql[] =
            "SELECT name FROM sqlite_master WHERE type IN ('table','view') "
            "AND name NOT LIKE 'sqlite_%' ORDER BY type, name LIMIT 128";
        if (sqlite3_prepare_v2(guard.db, kListSql, -1, &q.stmt, nullptr) != SQLITE_OK || !q.stmt)
            return false;
        while (sqlite3_step(q.stmt) == SQLITE_ROW && tables.size() < kMaxTables) {
            const unsigned char* name = sqlite3_column_text(q.stmt, 0);
            const int len = sqlite3_column_bytes(q.stmt, 0);
            if (name && len > 0) tables.emplace_back(reinterpret_cast<const char*>(name), static_cast<size_t>(len));
        }
    }
    if (table_index >= tables.size()) return false;

    const uint64_t row_offset = static_cast<uint64_t>(chunk_index) * kMaxRows;
    const std::string sql = "SELECT * FROM " + QuoteSqlIdent(tables[table_index]) +
                            " LIMIT " + std::to_string(kMaxRows + 1) +
                            " OFFSET " + std::to_string(row_offset);
    StmtGuard data_q;
    if (sqlite3_prepare_v2(guard.db, sql.c_str(), -1, &data_q.stmt, nullptr) != SQLITE_OK || !data_q.stmt)
        return false;

    const int raw_cols = sqlite3_column_count(data_q.stmt);
    if (raw_cols <= 0) return false;
    const size_t cols = (std::min)(static_cast<size_t>(raw_cols), kMaxCols);

    const size_t limit = ipc::kPreviewMaxTableChars;
    std::wstring body;
    body.reserve(32768);
    std::vector<std::pair<size_t, size_t>> numeric_cells;
    size_t count = 0;
    bool has_more = false;
    while (sqlite3_step(data_q.stmt) == SQLITE_ROW) {
        if (count >= kMaxRows) {
            has_more = true;
            break;
        }
        std::wstring line = L"R";
        for (size_t c = 0; c < cols; ++c) {
            line += L'\t';
            const int type = sqlite3_column_type(data_q.stmt, static_cast<int>(c));
            if (type == SQLITE_NULL) {
                line += L"NULL";
            } else if (type == SQLITE_BLOB) {
                const int blob_bytes = sqlite3_column_bytes(data_q.stmt, static_cast<int>(c));
                wchar_t buf[48]{};
                swprintf_s(buf, L"[BLOB %d B]", blob_bytes);
                line += buf;
            } else {
                const unsigned char* txt = sqlite3_column_text(data_q.stmt, static_cast<int>(c));
                const int len = sqlite3_column_bytes(data_q.stmt, static_cast<int>(c));
                if (txt && len > 0) AppendEscapedCell(line, Utf8ToWide(reinterpret_cast<const char*>(txt), len));
                if (type == SQLITE_INTEGER || type == SQLITE_FLOAT) numeric_cells.emplace_back(count, c);
            }
        }
        line += L'\n';
        if (body.size() + line.size() + 256 > limit) {
            has_more = true;
            break;
        }
        body += line;
        ++count;
    }
    for (const auto& [r_rel, c_idx] : numeric_cells) {
        std::wstring rec = L"A\t" + std::to_wstring(r_rel) + L"\t" + std::to_wstring(c_idx) + L"\t3\n";
        if (body.size() + rec.size() + 64 > limit) break;
        body += rec;
    }
    truncated = has_more;
    bytes_read = file_size;
    payload = L"PULSETBLCHUNK\t1\nH\t" + std::to_wstring(table_index) + L"\t" +
              std::to_wstring(chunk_index) + L"\t" + std::to_wstring(cols) + L"\t" +
              std::to_wstring(count) + L"\t" + (has_more ? L"1" : L"0") + L"\n";
    payload += body;
    return true;
}

} // namespace pulse::preview
