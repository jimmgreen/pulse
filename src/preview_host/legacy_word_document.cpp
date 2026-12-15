#include "legacy_word_document.h"
#include "office_doc_model.h"
#include "docx_document.h"
#include "doc_payload.h"
#include "legacy_word_images.h"
#include "preview_file_stamp.h"
#include "../ipc/preview_protocol.h"
#include <algorithm>

namespace pulse::preview {
bool MakeLegacyWordDocument(const std::wstring& path, std::wstring& payload,
                            uint32_t& bytes_read, bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    const WordFileFormat format = SniffWordFile(path);
    if (format == WordFileFormat::OpenXml)
        return MakeDocxDocument(path, payload, bytes_read, truncated);
    DocModel model;
    CompoundFile::StreamIndex data;
    PreviewFileStamp stamp;
    bool cut = false;
    std::wstring doc_error;
    if (format == WordFileFormat::Binary) {
        stamp = ReadPreviewFileStamp(path);
        if (!ReadDocBinaryModel(path, model, &doc_error, &cut, &data)) {
            const bool can_filter_fallback =
                doc_error == L"doc-legacy-format" || doc_error == L"doc-no-text" ||
                doc_error == L"doc-no-table-stream" || doc_error == L"doc-empty";
            if (!can_filter_fallback || IsEncryptedOfficeCompoundFile(path) ||
                !ReadFilterTextModel(path, model, nullptr)) {
                return false;
            }
        }
    } else if (format == WordFileFormat::Rtf) {
        if (!ReadRtfModel(path, model, nullptr, &cut)) return false;
    } else if (format == WordFileFormat::WordXml) {
        if (!ReadWordXmlModel(path, model, nullptr, &cut)) return false;
    } else if (format == WordFileFormat::Html) {
        if (!ReadHtmlDocModel(path, model, nullptr, &cut)) return false;
    } else return false;
    File file;
    const bool opened = file.Open(path);
    if (data.Size() && (!opened || !stamp.valid || stamp != ReadPreviewFileStamp(path))) return false;
    LegacyWordImages images(data, file);
    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    size_t words = 0;
    for (const auto& block : model.blocks) {
        if (out.full()) { cut = true; break; }
        if (IsCurrentRequestCancelled()) return false;
        const int alignment = static_cast<int>(block.align);
        const auto begin = [&] { out.Begin(L'p', {}, 0, 0, {}, alignment); };
        size_t picture = 0;
        const auto write = [&](std::wstring_view text, unsigned flags, const DocTextStyle& style) {
            // A displayed image is a standalone PULSEMD paragraph. Split only
            // at real placements, retaining the run style on either side.
            while (picture < block.picture_offsets.size() && !out.full()) {
                const size_t pos = text.find(L'\x01');
                if (pos == text.npos) break;
                out.Text(text.substr(0, pos), flags, {}, style);
                text.remove_prefix(pos + 1);
                const auto* image = images.Get(block.picture_offsets[picture++]);
                if (!image) { cut = true; continue; }
                out.End();
                if (!image->width.empty() && !image->height.empty()) {
                    out.Record(L"L\tfloat\t" + image->width + L"\t" + image->height + L"\t\t\t\t\t\t\tinline");
                } else cut = true;
                out.Begin(L'p', image->width, 0, 0, {}, alignment);
                out.Text(L"image", kDocImage, image->path);
                out.End();
                begin();
            }
            out.Text(text, flags, {}, style);
        };
        if (!block.table) {
            begin();
            if (block.spans.empty()) {
                DocTextStyle style;
                style.half_points = static_cast<int>(block.points * 2 + .5f);
                write(block.text, block.bold ? kDocBold : 0u, style);
            }
            for (size_t i = 0; i < block.spans.size(); ++i) {
                const auto& span = block.spans[i];
                const auto end = i + 1 < block.spans.size() ? block.spans[i + 1].start : block.text.size();
                const DocTextStyle style{span.color, span.highlight, span.half_points, {}};
                write(std::wstring_view(block.text).substr(span.start, end - span.start), span.flags, style);
            }
            out.End();
            if (block.break_after) out.Record(L"B\tr\tpage\t0\t0\t\t\t");
            words += CountWords(block.text);
        } else {
            size_t columns = 0;
            for (const auto& row : block.rows) columns = (std::max)(columns, row.size());
            if (!columns) continue;
            bool table_open = false;
            for (const auto& row : block.rows) {
                if (out.full()) { cut = true; break; }
                if (IsCurrentRequestCancelled()) return false;
                // The reader cannot paint a picture inside a table cell. Reflow
                // just that row in reading order, preserving surrounding tables.
                if (picture < block.picture_offsets.size() && std::any_of(row.begin(), row.end(),
                        [](const auto& cell) { return cell.find(L'\x01') != cell.npos; })) {
                    if (table_open) out.TableEnd();
                    table_open = false;
                    cut = true;
                    for (const auto& cell : row) {
                        begin();
                        write(cell, 0, {});
                        out.End();
                        words += CountWords(cell);
                    }
                    continue;
                }
                if (!table_open) out.TableBegin(columns);
                table_open = true;
                out.TableRow();
                for (size_t column = 0; column < columns; ++column) {
                    out.Begin(L't');
                    if (column < row.size()) {
                        out.Text(row[column]);
                        words += CountWords(row[column]);
                    }
                    out.End(true);
                }
            }
            if (table_open) out.TableEnd();
        }
    }
    if (!out.blocks() || IsCurrentRequestCancelled() || (data.Size() && stamp != ReadPreviewFileStamp(path)))
        return false;
    truncated = cut || out.full();
    out.str() += std::wstring(L"M\t") + (format == WordFileFormat::Rtf ? L"rtf" : L"doc") +
                 L"\t" + std::to_wstring(words) + L'\n';
    if (opened) bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(file.Size(), 0xFFFFFFFFu));
    payload.swap(out.str());
    return true;
}
}
