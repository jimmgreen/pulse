#include "legacy_word_document.h"
#include "office_doc_model.h"
#include "docx_document.h"
#include "doc_payload.h"
#include "compound_file.h"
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
    bool cut = false;
    std::wstring doc_error;
    if (format == WordFileFormat::Binary) {
        if (!ReadDocBinaryModel(path, model, &doc_error, &cut)) {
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
    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    size_t words = 0;
    for (const auto& block : model.blocks) {
        if (out.full()) { cut = true; break; }
        if (!block.table) {
            out.Begin(L'p', {}, 0, 0, {}, static_cast<int>(block.align));
            if (block.spans.empty()) {
                DocTextStyle style;
                style.half_points = static_cast<int>(block.points * 2 + .5f);
                out.Text(block.text, block.bold ? kDocBold : 0u, {}, style);
            }
            for (size_t i = 0; i < block.spans.size(); ++i) {
                const auto& span = block.spans[i];
                const auto end = i + 1 < block.spans.size() ? block.spans[i + 1].start : block.text.size();
                const DocTextStyle style{span.color, span.highlight, span.half_points, {}};
                out.Text(std::wstring_view(block.text).substr(span.start, end - span.start), span.flags, {}, style);
            }
            out.End();
            if (block.break_after) out.Record(L"B\tr\tpage\t0\t0\t\t\t");
            words += CountWords(block.text);
        } else {
            size_t columns = 0;
            for (const auto& row : block.rows) columns = (std::max)(columns, row.size());
            if (!columns) continue;
            out.TableBegin(columns);
            for (const auto& row : block.rows) {
                if (out.full()) { cut = true; break; }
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
            out.TableEnd();
        }
    }
    if (!out.blocks()) return false;
    truncated = cut || out.full();
    out.str() += std::wstring(L"M\t") + (format == WordFileFormat::Rtf ? L"rtf" : L"doc") +
                 L"\t" + std::to_wstring(words) + L'\n';
    File file;
    if (file.Open(path)) bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(file.Size(), 0xFFFFFFFFu));
    payload.swap(out.str());
    return true;
}
}
