// table_document.h — Quick Look table payload for CSV/TSV and XLSX.
//
// Payload (UTF-16, one record per line, fields separated by tabs; text fields
// escape backslash, tab and newline as \\ \t \n):
//   PULSETBL\t1
//   S\t<kind>\t<name>\t<columns>\t<rows>\t<truncated>\t<detail>\t<header>
//       kind: "csv" or "xlsx"; rows/columns: what follows in R records;
//       truncated: 1 when rows, columns, fields or payload were clipped;
//       detail: CSV delimiter name ("comma", "semicolon", "tab", "pipe");
//       header: 1 when the first row is a header row (CSV heuristic).
//   R\t<cell>\t<cell>...   one per row of the preceding sheet; a cell that
//       starts with "\B" is bold (XLSX styles).
//   F\t<row>\t<column>\t<ARGB> optional solid cell fill, zero-based indices;
//       eight hexadecimal digits, separate from cell text. Older readers ignore it.
//   K\t<row>\t<column>\t<ARGB> optional explicit cell text color (XLSX font color).
//   A\t<row>\t<column>\t<1|2|3> optional cell horizontal alignment (1=left, 2=center, 3=right).
//   M\t<r0>\t<c0>\t<r1>\t<c1>  optional merged cell range, zero-based inclusive.
//   C\t<column>\t<tenths>       optional Excel column width in tenths of a character.
//   Z\t<frozen_rows>\t<frozen_cols> optional frozen pane split count.
//   G\t<kind>\t<from x4>\t<to x4>\t<fill>\t<stroke>\t<ink>\t<size>\t<bold>\t<bytes>\t<mtime>\t<value>
//       "defer" keeps the original anchor and stores a decimal drawing token
//       in value. Consecutive placeholders with that token form one group.
//   X\t<source>            CSV only: the decoded text for the source view.
//   W\t<total>\t<read>\t<selected> XLSX: total sheets, read parts (0/1), and
//       the requested zero-based workbook sheet index.
// XLSX S.detail explains unavailable sheets: hidden, missing-relationship,
// not-loaded (request this sheet on selection), time-limit, payload-limit,
// or read-failed. Only the selected sheet contains rows; not-loaded is not
// truncation. Hidden sheets remain listed but are not read.
// S records retain workbook order, including unavailable/hidden sheets; if
// metadata itself exceeds the payload budget W.total exceeds the S count.
#pragma once

#include <cstdint>
#include <string>

#include "../ipc/preview_protocol.h"

namespace pulse::preview {

// Reads up to max_bytes of a text file and decodes it (BOM, UTF-8, else the
// ANSI code page). cut: the file is longer; the text then ends at a line break.
bool ReadTextFile(const std::wstring& path, size_t max_bytes, std::wstring& text, bool& cut,
                  uint32_t& bytes_read, ipc::PreviewTextEncoding& encoding);

bool IsTableExtension(std::wstring_view extension);
bool IsSpreadsheetExtension(std::wstring_view extension);  // .xlsx / .xlsm
bool IsOdsExtension(std::wstring_view extension);        // .ods

bool MakeCsvTable(const std::wstring& path, std::wstring_view extension, std::wstring& payload,
                  uint32_t& bytes_read, bool& truncated, ipc::PreviewTextEncoding& encoding);
// Streams continuation row batch `chunk_index` (>= 1) for a large CSV/TSV file,
// emitting `PULSETBLCHUNK\t1` without imposing the initial row/size cap.
bool MakeCsvTableChunk(const std::wstring& path, std::wstring_view extension, std::wstring& payload,
                       uint32_t& bytes_read, bool& truncated, uint32_t chunk_index);
// Needs the system libarchive (archiveint.dll, Windows 10 1803+) via ReadZipEntry.
bool MakeXlsxTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                   uint32_t sheet_index = 0);
// Streams continuation row batch `chunk_index` (>= 1) of `sheet_index` from an
// active streaming XLSX session, emitting PULSETBLCHUNK\t1. Drawing tokens
// (>= kDrawingChunkBase) return PULSEDRAW\t1 followed by H\t<sheet>\t<token>
// and the group's G records, independently of row paging.
bool MakeXlsxTableChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                        bool& truncated, uint32_t sheet_index, uint32_t chunk_index);
bool MakeOdsTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                  uint32_t sheet_index = 0);

}  // namespace pulse::preview
