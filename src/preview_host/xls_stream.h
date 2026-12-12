#pragma once

// Included by office_sheet_model.cpp after the BIFF index and row decoder.
namespace {

std::wstring EscapeXls(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        if (c == L'\\') out += L"\\\\";
        else if (c == L'\t') out += L"\\t";
        else if (c == L'\n') out += L"\\n";
        else if (c != L'\r') out += c;
    }
    return out;
}

struct BiffPages {
    SheetIndex sheet;
    std::wstring path;
    PreviewFileStamp stamp;
    uint32_t sheet_index = 0;
    // Boundaries, not rendered cells. A request can be retried after changes
    // of selection, or replayed from the start after a host restart.
    std::vector<size_t> starts{0};

    void Prefix(std::wstring& data) const {
        const auto& styles = sheet.styles;
        if (styles.frozen && (styles.frozen_cols || styles.frozen_rows))
            data += L"Z\t" + std::to_wstring(styles.frozen_rows) + L'\t' + std::to_wstring(styles.frozen_cols) + L'\n';
        for (size_t c = 0; c < sheet.columns; ++c)
            if (styles.widths[c])
                data += L"C\t" + std::to_wstring(c) + L'\t' + std::to_wstring(styles.widths[c]) + L'\n';
    }

    void AppendRow(std::wstring& out, size_t row, size_t base, const XlsRow& cells, std::set<unsigned>& defined) const {
        const auto& styles = sheet.styles;
        std::wstring decoration;
        if (const auto h = styles.heights.find(row); h != styles.heights.end())
            decoration = L"D\t" + std::to_wstring(row - base) + L'\t' + std::to_wstring(h->second) + L'\n';
        out += L'R';
        size_t previous = 0;
        for (auto cell = cells.begin(); cell != cells.end();) {
            const size_t first = cell->first;
            const auto format = cell->second.format;
            auto end = cell;
            size_t last = first;
            while (++end != cells.end() && end->first == last + 1 && end->second.format == format) ++last;
            const bool bold = styles.Run(decoration, defined, row - base, first, last, format);
            out.append(first - previous, L'\t');
            for (; cell != end; ++cell) {
                out += L'\t';
                if (bold) out += L"\\B";
                out += EscapeXls(cell->second.text);
            }
            previous = last + 1;
        }
        out.append(sheet.columns - previous, L'\t');
        out += L'\n';
        out += decoration;
    }

    bool Page(uint32_t chunk, std::wstring& payload, bool& more, bool replay = false) {
        if (chunk >= kDrawingChunkBase) {
            more = false;
            payload = L"PULSEDRAW\t1\nH\t" + std::to_wstring(sheet_index) + L'\t' + std::to_wstring(chunk) + L'\n';
            return sheet.images.Append(payload, sheet.stream, sheet.styles, chunk, EscapeXls);
        }
        if (chunk >= starts.size()) return false;
        const auto& book = sheet.book;
        const size_t base = starts[chunk], rows = sheet.records.size();
        if (chunk && base >= rows) return false;
        std::wstring data;
        if (!chunk) Prefix(data);
        std::set<unsigned> defined;
        bool clipped = book.truncated;
        // Row boundaries are independent of cache paths or writer failures.
        const size_t image_space = chunk ? 0 : sheet.images.pictures.size() * (sheet.images.Deferred() ? 224 : 4480);
        const size_t reserve = (chunk ? 128 : 65536) + sheet.styles.merges.size() * 34 + image_space;
        const size_t limit = ipc::kPreviewMaxTableChars - reserve;
        size_t r = base, count = 0;
        for (; r < rows; ++r) {
            if ((r & 127u) == 0 && IsCurrentRequestCancelled()) return false;
            XlsRow cells;
            if (!DecodeRow(sheet, r, true, cells, clipped)) return false;
            // Empty stretches are cheap and must not force an early stop
            // before a distant populated cell. Dense sheets page by work.
            if (count && count + cells.size() > 32768) break;
            const size_t prior = data.size();
            AppendRow(data, r, base, cells, defined);
            if (data.size() > limit) {
                if (r == base) return false;
                data.resize(prior);
                break;
            }
            count += cells.size();
        }
        more = r < rows;
        if (more && chunk + 1 == starts.size()) starts.push_back(r);
        // A merge appears exactly once, in the batch containing its last row.
        for (const auto& m : sheet.styles.merges) {
            if (m[2] < base || m[2] >= r || m[3] >= sheet.columns) continue;
            data += L"M\t" + std::to_wstring(m[0]) + L'\t' + std::to_wstring(m[1]) + L'\t' +
                    std::to_wstring(m[2]) + L'\t' + std::to_wstring(m[3]) + L'\n';
        }
        if (chunk) {
            payload = L"PULSETBLCHUNK\t1\nH\t" + std::to_wstring(sheet_index) + L'\t' + std::to_wstring(chunk) +
                      L'\t' + std::to_wstring(sheet.columns) + L'\t' + std::to_wstring(r - base) +
                      (more ? L"\t1\n" : L"\t0\n");
            payload += data;
            if (clipped) payload += L"Q\tcut\n";
        } else {
            if (!replay && !sheet.images.Append(data, sheet.stream, sheet.styles, 0, EscapeXls)) return false;
            payload = L"PULSETBL\t1\n";
            for (size_t i = 0; i < book.sheet_names.size(); ++i) {
                const bool selected = i == sheet_index;
                payload += L"S\txls\t" + EscapeXls(book.sheet_names[i]) + L'\t' +
                    std::to_wstring(selected ? sheet.columns : 0) + L'\t' +
                    std::to_wstring(selected ? r : 0) + L'\t' +
                    (selected && (clipped || more) ? L"1" : L"0") + L"\t" +
                    (selected ? L"" : L"not-loaded") + L"\t0\n";
                if (selected) {
                    payload += data;
                    if (more && !clipped) payload += L"Q\trows\n";
                }
            }
            payload += L"W\t" + std::to_wstring(book.sheet_names.size()) + L"\t1\t" +
                       std::to_wstring(sheet_index) + L'\n';
        }
        return payload.size() <= ipc::kPreviewMaxTableChars;
    }
};

bool BiffPage(const std::wstring& path, uint32_t sheet_index, uint32_t chunk,
              std::wstring& payload, uint32_t& bytes_read, bool& more) {
    payload.clear();
    bytes_read = 0;
    more = false;
    if (chunk >= kDrawingChunkBase + kSheetDrawingLimit / kDrawingBatch || IsCurrentRequestCancelled()) return false;
    const auto stamp = ReadPreviewFileStamp(path);
    if (!stamp.valid) return false;
    static thread_local std::unique_ptr<BiffPages> session;
    if (!session || session->path != path || session->stamp != stamp || session->sheet_index != sheet_index) {
        session.reset();
        auto fresh = std::make_unique<BiffPages>();
        fresh->path = path;
        fresh->stamp = stamp;
        fresh->sheet_index = sheet_index;
        if (!IndexSheet(path, sheet_index, fresh->sheet, true, nullptr)) return false;
        session = std::move(fresh);
    }
    while (chunk < kDrawingChunkBase && session->starts.size() <= chunk) {
        if (!session->Page(static_cast<uint32_t>(session->starts.size() - 1), payload, more, true) || !more ||
            IsCurrentRequestCancelled()) { payload.clear(); more = false; return false; }
    }
    if (!session->Page(chunk, payload, more) || IsCurrentRequestCancelled() || ReadPreviewFileStamp(path) != stamp) {
        session.reset();
        payload.clear();
        more = false;
        return false;
    }
    bytes_read = session->sheet.book.bytes_read;
    if (!more && !session->sheet.images.Deferred()) session.reset();
    return true;
}

} // namespace

bool MakeXlsTable(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read, uint32_t sheet_index) {
    bool more = false;
    return BiffPage(path, sheet_index, 0, payload, bytes_read, more);
}

bool MakeXlsTableChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                       bool& more, uint32_t sheet_index, uint32_t chunk) {
    return chunk && BiffPage(path, sheet_index, chunk, payload, bytes_read, more);
}
