// docx_document.h — Quick Look body text for Word documents (.docx/.docm).
//
// The Word reader extends doc_payload.h with optional tab-separated layout
// records. They introduce no characters and never split a table row.
//   L page    width height left top right bottom section type header footer flags start
//             [columns columnGap separator [columnWidths columnGaps]]
//   L margin  header|footer first|even|default   ...   L margin end
//   L para    flags before after line rule
//   L float   cx cy x y relH relV alignH alignV wrap [wrapText distL distT
//             distR distB fill stroke strokeWidth anchor lIns tIns rIns bIns
//             behindDoc pctWidth pctHeight relativeWidth relativeHeight geometry
//             paragraphAlignments [cropL cropT cropR cropB rotation flips]]
// Page geometry and paragraph distances are twips. Empty means unspecified.
// Unequal columns carry comma-separated widths and following gaps in twips.
// Section type 0/1/2/3/4/5 = unspecified/continuous/nextPage/evenPage/oddPage/
// nextColumn. The page flags retain previous header/footer pairs (default,
// first, even, in bits 0..5) and enable first/even variants (bits 6 and 7).
// Start is an explicit page-number restart. A late section prefix can carry
// only L page via the existing A header begin/end insertion envelope.
// Para flags 1/2/4 = keepNext/keepLines/widowControl (default 4). Line rule
// 0/1/2 = auto (240ths of one line)/exact (twips)/atLeast (twips).
// Drawing dimensions, offsets, distances, stroke and insets use EMUs. Fill
// and stroke are RRGGBB or "none". Percentages are in 1/1000 percent. Only
// pictures may carry a crop rectangle, in signed percentage units of the
// source, followed by clockwise 1/60000 degrees and flips (1=H, 2=V). Only
// trailing empty fields of the optional suffix are omitted. One B paragraph
// contains a textbox's rich lines. Mixed alignments use a comma-separated
// list in logical line order. Para/float apply to the next B. B r column
// advances to the next column. T's continuation flag also retains repeat rows.
// M docx carries the final word count, or zero while streaming.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::preview {

bool IsDocxExtension(std::wstring_view extension);
bool IsOdtExtension(std::wstring_view extension);

// False when the package has no readable main document (other decoders,
// e.g. the shell preview handler, get the file).
bool MakeDocxDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                      bool& truncated);
// Streams continuation block batch `chunk_index` (>= 1) for a large DOCX document,
// emitting `PULSEMDCHUNK\t1` incremental records.
bool MakeDocxDocumentChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                           bool& truncated, uint32_t chunk_index);
bool MakeOdtDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                     bool& truncated);

// Words as a reader counts them: every CJK character is one, other text by
// runs of letters and digits.
size_t CountWords(std::wstring_view text);

}  // namespace pulse::preview
