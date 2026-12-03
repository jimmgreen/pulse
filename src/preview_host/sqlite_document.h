// sqlite_document.h — SQLite database (.sqlite/.sqlite3/.db) read-only table preview.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::preview {

bool IsSqliteExtension(std::wstring_view extension);

// Reads table list and up to 500 rows of `table_index` from a SQLite 3 database
// in read-only mode (no WAL/SHM creation), emitting a PULSETBL\t1 payload.
bool MakeSqliteTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                     bool& truncated, uint32_t table_index = 0);

// Reads continuation batch `chunk_index` (>= 1, 500 rows per chunk) of `table_index`
// and emits a `PULSETBLCHUNK\t1` incremental row payload (R/A records + EOF flag).
bool MakeSqliteTableChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                          bool& truncated, uint32_t table_index, uint32_t chunk_index);

} // namespace pulse::preview
