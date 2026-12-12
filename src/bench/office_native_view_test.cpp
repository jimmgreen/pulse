#include "../common/localization.h"
#include "preview_host_client.h"
#include "../common/office_preview_policy.h"
#include "../ui/markdown_view.h"
#include "../ui/thumbnail_cache.h"
#include "../ui/table_image_drawer.h"
#include "../common/presentation_canvas.h"
#include "../ui/ui_compositor.h"
#include <wincodec.h>
#include <filesystem>
#include <cstdio>
#include <chrono>
#include <string>
template<class T> using WrlPtr = Microsoft::WRL::ComPtr<T>;
bool SavePng(ID2D1DeviceContext* dc, ID2D1Bitmap1* bitmap, const std::filesystem::path& path) {
    WrlPtr<ID2D1Bitmap1> readable;
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, bitmap->GetPixelFormat());
    const auto size = bitmap->GetPixelSize();
    if (FAILED(dc->CreateBitmap(size, nullptr, 0, props, &readable)) || FAILED(readable->CopyFromBitmap(nullptr, bitmap, nullptr))) return false;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
    WrlPtr<IWICImagingFactory> wic;
    WrlPtr<IWICStream> stream;
    WrlPtr<IWICBitmapEncoder> encoder;
    WrlPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    const bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
        SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
        SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(size.width, size.height)) &&
        SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WritePixels(size.height, mapped.pitch, mapped.pitch * size.height, mapped.bits)) &&
        SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    readable->Unmap();
    return ok;
}


bool EmptyMessageHasInk(ID2D1DeviceContext* dc, ID2D1Bitmap1* bitmap) {
    WrlPtr<ID2D1Bitmap1> readable;
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        bitmap->GetPixelFormat());
    const auto size = bitmap->GetPixelSize();
    if (FAILED(dc->CreateBitmap(size, nullptr, 0, props, &readable)) ||
        FAILED(readable->CopyFromBitmap(nullptr, bitmap, nullptr))) return false;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
    size_t ink = 0;
    for (unsigned y = 250; y < 550; ++y)
        for (unsigned x = 250; x < 1000; ++x) {
            const auto pixel = mapped.bits + y * mapped.pitch + x * 4;
            if (pixel[0] < 180 && pixel[1] < 180 && pixel[2] < 180) ++ink;
        }
    readable->Unmap();
    return ink > 50;
}

static bool FirstDraw(pulse_test::Host& host, pulse::ui::Compositor& comp, ID2D1Bitmap1* bitmap,
                      pulse::ui::MarkdownView& view, const std::filesystem::path& root,
                      const std::wstring& path, const wchar_t* marker) {
    using namespace pulse;
    auto dc = comp.Dc();
    // Include IPC, conversion, layout and D2D EndDraw, not PNG encoding.
    // The HWND stays hidden. The real host is reused just as in a warm session.
    const auto theme = ui::MakeTheme(false, ui::HexColor(0x0078d4));
    for (unsigned i = 0; i < 30; ++i) {
        view.Clear();
        pulse_test::Result result;
        const auto start = std::chrono::steady_clock::now();
        if (!host.Request(path, result, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                          ipc::kPreviewRequestFlagRichText) || result.response.status != 0 ||
            !view.SetPayload(result.text, path)) return false;
        dc->BeginDraw();
        dc->Clear(ui::HexColor(0xffffff));
        view.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, 1100, 800), theme, false,
                  1.0f, nullptr, 1, 0, 0, {});
        if (FAILED(dc->EndDraw())) return false;
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        if (view.PlainText().find(marker) == std::wstring::npos) return false;
        printf("first-draw-ms=%.3f\n", ms);
    }
    return SavePng(dc, bitmap, root / L"first-draw.png");
}

#include "../ui/word_pagination.h"

namespace pulse::ui {
struct TableViewTestAccess {
    static bool DrawingGroup(const TableView& table) {
        const auto* s = table.Current();
        if (!s || s->drawings.size() != 13) return false;
        const auto& diamond = s->drawings[0];
        const auto& line = s->drawings[2];
        const auto bounds = table.DrawingBounds(*s, diamond);
        const auto close = [&](float pixels, float dip) { return std::abs(pixels - dip * table.scale_) < .1f; };
        return diamond.kind == L"diamond" && diamond.value == L"Review" && diamond.bold &&
               line.kind == L"bentConnector3" && line.line_width == 28575 && line.shape_flags == 9 &&
               close(bounds.left, 50) && close(bounds.top, 60) &&
               close(bounds.right, 250) && close(bounds.bottom, 140);
    }
    static bool DrawingGeometry(const TableView& table) {
        const auto* sheet = table.Current();
        if (!sheet || sheet->drawings.size() != 13) return false;
        const auto& curve = sheet->drawings.front();
        const auto bounds = table.DrawingBounds(*sheet, curve);
        return curve.rotations.size() == 2 && curve.rotations.front()[2] == -900000 &&
               curve.rotations.back()[2] == 1800000 && curve.path.size() >= 3 && curve.value == L"Review" &&
               bounds.right - bounds.left > 200.f * table.scale_ &&
               bounds.bottom - bounds.top > 110.f * table.scale_;
    }
    static bool WorkbookTail(TableView& table, bool binary, bool late) {
        const auto* sheet = table.Current();
        if (!sheet || sheet->pending_rows || sheet->truncated || sheet->merges.size() != 1) return false;
        const auto& cells = sheet->cells;
        const auto& merge = sheet->merges[0];
        if (binary) {
            if (cells.size() != 28401 || sheet->cols != 10 || cells[4050][8] != L"CrossPage" ||
                cells.back()[7] != L"LastRow28401" || !cells.back()[8].ends_with(L"长尾完整") ||
                merge.r0 != 4050 || merge.r1 != 4200 || merge.c0 != 8 || merge.c1 != 9) return false;
        } else if (late) {
            if (cells.size() != 100002 || sheet->cols != 3 || cells.back()[1] != L"13" ||
                cells.back()[2] != L"EndAfter100k" || merge.r0 != 99999 || merge.r1 != 100000) return false;
        } else {
            if (cells.size() != 1002 || sheet->cols != 7 || cells[1][2] != L"14.00" ||
                cells[1][4] != L"In stock" || cells[1][5] != L"14.00%" || cells[1][6] != L"12" ||
                cells[5][0] != L"=1/0" || cells[5][1] != L"=B6+1" || cells[5][2] != L"=SUM(A6:B6)" ||
                cells[5][6] != L"77" || cells[6][2] != L"42" || cells[8][0].size() != 32767 ||
                !cells[8][0].ends_with(L"LongZ") || cells.back()[2] != L"148" || cells.back()[3] != L"LastCell" ||
                merge.r0 != 998 || merge.r1 != 1001 || merge.c0 != 4 || merge.c1 != 5) return false;
        }
        const int row = static_cast<int>(cells.size() - 1);
        const int col = binary ? 7 : late ? 2 : 3;
        table.EnsureVisible(row, col);
        const auto g = table.Measure();
        const float x = g.body.left + sheet->col_x[col] - sheet->sx + 2.f;
        const float y = g.body.top + table.RowTop(*sheet, row) - sheet->sy + 2.f;
        int r = -1, c = -1;
        return x < g.body.right && y < g.body.bottom && table.CellAt(x, y, r, c, false) && r == row && c == col;
    }
    static bool LegacySheet(const TableView& table) {
        const auto* s = table.Current();
        if (!s || !s->xlsx || s->cells.size() < 3 || s->cells[2].size() != 4 || s->merges.size() != 1 ||
            s->fills.empty() || s->fills[0].empty() || s->text_colors.size() < 3 || s->text_colors[2].size() < 2)
            return false;
        const auto& m = s->merges[0];
        return m.r0 == 0 && m.c0 == 0 && m.c1 == 3 && m.r1 == 0 && s->frozen_rows == 2 && s->frozen_cols == 1 &&
               s->cells[2][1] == L"12,345.25" && s->cells[2][2] == L"25.00%" && s->cells[2][3] == L"2026-01-01" &&
               (s->fills[0][0] & 0xffffff) == 0x154365 && (s->text_colors[2][1] & 0xffffff) == 0xff0000;
    }
    static bool LastBiffRow(TableView& table, bool sparse) {
        const auto* sheet = table.Current();
        const int row = sparse ? 65535 : 6000;
        const int col = sparse ? 2 : 4;
        if (!sheet || sheet->truncated || sheet->cells.size() != static_cast<size_t>(row) + 1 ||
            sheet->cells.back().size() <= static_cast<size_t>(col) || sheet->col_x.size() <= static_cast<size_t>(col) + 1 ||
            sheet->cells.back()[col] != (sparse ? L"LastRecord" : L"LastDense")) return false;
        if (sparse && (sheet->merges.size() != 1 || sheet->merges[0].r0 != 65533 || sheet->merges[0].c1 != 2))
            return false;
        const float width = sheet->col_x[col + 1] - sheet->col_x[col] - 20.f * table.scale_;
        const auto layout = table.BodyLayout(*sheet, row, col, width, 48.f * table.scale_);
        DWRITE_LINE_METRICS line{};
        UINT32 lines = 0;
        if (!layout || FAILED(layout->GetLineMetrics(&line, 1, &lines)) || lines != 1 || line.isTrimmed) return false;
        table.EnsureVisible(row, col);
        const auto g = table.Measure();
        const float x = g.body.left + sheet->col_x[col] - sheet->sx + 2.f;
        const float y = g.body.top + table.RowTop(*sheet, row) - sheet->sy + 2.f;
        int r = -1, c = -1;
        return x < g.body.right && y < g.body.bottom && table.CellAt(x, y, r, c, false) && r == row && c == col;
    }
    static void OpenReport(TableView& table) { table.SwitchSheet(1); }
    static bool RangeRules(const TableView& table, bool unresolved) {
        const auto* s = table.Current();
        if (!s || s->cells.size() < 7 || s->cells[5].size() < 10 ||
            s->cells[5][1] != (unresolved ? L"=NA()" : L"4")) return false;
        // B6 is either unknown or 2+2. A calculated 4 makes the sum 104,
        // the mean > 30 and all seven conditions true, including COUNT.
        const unsigned columns[]{0, 0xe8, 0xc0, 0x3f8, 0x338, unresolved ? 0x200u : 0x3f8u, 0};
        for (size_t row = 1; row < std::size(columns); ++row) {
            for (size_t col = 3; col < 10; ++col) {
                const bool on = row < s->fills.size() && col < s->fills[row].size() &&
                                (s->fills[row][col] & 0xffffff) == 0xBCDDF3;
                if (on != ((columns[row] & (1u << col)) != 0)) return false;
            }
        }
        return true;
    }
    static bool ExtendedIcons(const TableView& table) {
        const auto* s = table.Current();
        if (!s || s->icons.size() != 72 || s->cells.size() != 13) return false;
        using Set = preview::WorksheetIcon;
        constexpr int values[]{0,20,40,41,45,50,60,75,79,80,95,100};
        for (size_t r = 1; r <= std::size(values); ++r) {
            const int value = values[r - 1];
            const int slot = value >= 80 ? 2 : value > 40 ? 1 : 0;
            const auto match = [&](size_t c, Set set, int level, bool show = true) {
                const auto* icon = s->IconAt(r, c);
                return icon && icon->set == set && icon->level == level && icon->show_value == show;
            };
            if (!match(1, Set::Stars3, slot) || !match(2, Set::Triangles3, slot) ||
                !match(3, Set::Boxes5, value / 25) || !match(4, Set::Stars3, 2 - slot) ||
                !match(5, !slot ? Set::NoIcons : slot == 1 ? Set::Triangles3 : Set::Boxes5,
                       !slot ? 0 : slot == 1 ? 1 : 4, false) ||
                !match(6, Set::Flags3, value >= 90 ? 2 : value >= 45 ? 1 : 0)) return false;
        }
        return true;
    }
    static bool FrozenGrid(TableView& table) {
        auto* sheet = table.Current();
        if (!sheet || sheet->col_x.size() != 30 || sheet->cells.size() != 138 ||
            sheet->sx <= 0 || sheet->sy <= 0) return false;
        const auto g = table.Measure();
        if (g.frozen_w != sheet->col_x[2] || g.frozen_h != table.RowTop(*sheet, 2)) return false;
        const auto hit = [&](float x, float y, int row, int col) {
            int r = -1, c = -1;
            return table.CellAt(g.body.left + x, g.body.top + y, r, c, false) && r == row && c == col;
        };
        const float x = sheet->col_x[28] - sheet->sx + 4.f;
        const float y = table.RowTop(*sheet, 137) - sheet->sy + 4.f;
        if (!hit(5, 5, 0, 0) || !hit(x, 5, 0, 28) || !hit(5, y, 137, 0) ||
            !hit(x, y, 137, 28)) return false;
        const float sx = sheet->sx, sy = sheet->sy;
        table.EnsureVisible(0, 0);
        if (sheet->sx != sx || sheet->sy != sy) return false;
        table.EnsureVisible(2, 2);
        return hit(g.frozen_w + 2, g.frozen_h + 2, 2, 2);
    }
    static bool IconRules(const TableView& table, bool complete) {
        const auto* s = table.Current();
        if (!s || s->cells.size() <= 20 || s->icons.size() < 85) return false;
        const auto* a = s->IconAt(1, 1);
        const auto* b = s->IconAt(1, 5);
        const auto* flag = s->IconAt(14, 2);
        if (!a || !b || !flag || a->level != 0 || b->level != 2 || !a->show_value || flag->show_value ||
            flag->set != preview::WorksheetIcon::Flags3 || s->cells[14][2] != L"25") return false;
        if (!complete) return !s->IconAt(21, 1);
        const auto* reverse = s->IconAt(18, 1);
        const auto* start = s->IconAt(21, 1);
        const auto* end = s->IconAt(1087, 1);
        return reverse && reverse->level == 2 && start && end && end->level == 0 &&
               start->set == preview::WorksheetIcon::Rating4 && s->icons.size() == 1167;
    }
};
struct ThumbnailCacheTestAccess {
    static bool FloatingWord(const MarkdownView& view) {
        const auto& blocks = view.blocks_;
        if (blocks.size() < 4) return false;
        const auto& box = blocks[1];
        const auto& text = blocks[2];
        if (!box.word || !box.word->drawing.frame || !box.word->drawing.floating ||
            !box.layout || !text.layout || box.text != L"FirstBox\nNextBox" || box.runs.size() != 2 ||
            !(box.runs[1].flags & 1) || text.text != L"Behind the scenes") return false;
        const auto& frame = *box.word->drawing.frame;
        const bool right = frame.wrap == word::Frame::Wrap::Right;
        if (box.fill != 0xAACCEE || frame.kind != L"roundRect" || box.box_top >= box.y ||
            box.y + box.h > box.box_bottom || text.y >= box.box_bottom ||
            (right ? text.x < frame.x + frame.width : text.x + text.w > frame.x)) return false;
        float y = text.y + text.h * .5f;
        if (view.BlockAt(view.origin_x_ + text.x + 5.f, y) != 2) return false;
        y = box.y + box.h * .5f;
        return view.BlockAt(view.origin_x_ + box.x + box.w * .5f, y) == 1 &&
               blocks.back().y >= box.box_bottom && blocks.back().w > text.w;
    }

    static bool HasSheetImage(ThumbnailCache& cache, unsigned needed = 1, std::wstring_view leaf = {}) {
        std::lock_guard lock(cache.mutex_);
        // One image can have multiple DPI buckets. Each chart must have its own bitmap.
        std::vector<std::wstring_view> paths;
        for (const auto& [key, item] : cache.items_) {
            if (!item.bitmap.get() || !item.w || !item.h) continue;
            const auto path = std::wstring_view(key).substr(0, key.find(L'\n'));
            if (!leaf.empty() && !path.ends_with(leaf)) continue;
            if (std::find(paths.begin(), paths.end(), path) != paths.end()) continue;
            paths.push_back(path);
            if (paths.size() >= needed) return true;
        }
        return false;
    }
    static bool WordPaper(const MarkdownView& view, bool ledger, bool markers) {
        const auto& text = view.PlainText();
        const auto& blocks = view.blocks_;
        if (blocks.empty() || !blocks[0].word || blocks[0].word->paper.width != 10200 ||
            view.page_bands_.size() < 3 || text.find(L"Operations / 2026") == text.npos ||
            text.find(L"Operations / 2026") != text.rfind(L"Operations / 2026")) return false;
        size_t titles = 0, footers = 0;
        float bottom = 0;
        for (const auto& band : view.page_bands_) {
            if (band.top < bottom - .5f || band.bottom <= band.top) return false;
            bottom = band.bottom;
            if (band.first == SIZE_MAX) continue;
            const auto& source = blocks[band.first];
            if (!source.layout || !source.word) return false;
            if (source.word->margin == word::Margin::Header) ++titles;
            if (source.word->margin == word::Margin::Footer) ++footers;
            uint32_t hit = 0;
            if (!view.HitTest(view.origin_x_ + source.x + source.w - 8, view.view_.top - view.scroll_ +
                              band.top + source.h * .5f, hit) || hit < source.plain_start ||
                hit > source.plain_start + source.text.size()) return false;
        }
        if (!titles || titles != footers) return false;
        if (markers) {
            const auto count = std::count_if(blocks.begin(), blocks.end(), [](const auto& b) {
                return b.kind == L'r' && b.arg == L"page";
            });
            return count == 3 && titles == 3 && view.page_bands_.size() == 6 &&
                   text.find(L"INTERNAL / Budget Review") != text.npos &&
                   text.find(L"INTERNAL / Budget Review") == text.rfind(L"INTERNAL / Budget Review");
        }
        if (ledger) {
            if (view.tables_.size() != 1) return false;
            const auto& t = view.tables_.front();
            return t.page_breaks.empty() && !t.page_starts.empty() && t.header_rows == 2 &&
                   t.header_height > 0 && text.find(L"Region0") == text.rfind(L"Region0");
        }
        bool keep = false, split = false;
        for (size_t i = 0; i < blocks.size(); ++i) {
            const auto& b = blocks[i];
            if (b.text.starts_with(L"2026  |")) {
                if (i + 1 >= blocks.size() || !b.word || !b.word->keep_next || !b.word->keep_lines ||
                    b.word->widow || b.word->before != 120 || b.word->line != 360) return false;
                keep = std::none_of(view.page_bands_.begin(), view.page_bands_.end(), [&](const auto& band) {
                    return band.top >= b.box_top && band.top < blocks[i + 1].box_bottom;
                });
            }
            if (!b.text.starts_with(L"GroupLine")) continue;
            if (!b.layout || !b.word || b.word->splits.size() < 2) return false;
            split = true;
            for (const auto at : {L"GroupLine01", L"GroupLine12", L"GroupLine23"}) {
                const auto pos = b.text.find(at);
                if (pos == b.text.npos) return false;
                FLOAT px = 0, py = 0;
                DWRITE_HIT_TEST_METRICS hit{};
                uint32_t offset = 0;
                if (FAILED(b.layout->HitTestTextPosition(static_cast<UINT32>(pos), FALSE, &px, &py, &hit)) ||
                    !view.HitTest(view.origin_x_ + b.x + px + 1, view.view_.top - view.scroll_ +
                                  b.y + b.word->TextY(py + hit.height * .5f), offset) ||
                    offset != b.plain_start + pos) return false;
            }
        }
        return keep && split;
    }
    static bool RepeatedHeaders(const MarkdownView& view) {
        if (view.tables_.size() != 1) return false;
        const auto& t = view.tables_.front();
        const auto& text = view.PlainText();
        if (t.header_rows != 2 || t.header_height <= 0 || t.page_starts != std::vector<int>{5, 10} ||
            text.find(L"Quarter0") == text.npos || text.find(L"Quarter0") != text.rfind(L"Quarter0")) return false;
        for (int row : t.page_starts) {
            const auto gap = t.row_y[row] - t.row_y[row - 1] - t.row_h[row - 1];
            if (std::abs(gap - t.header_height - 14 * view.scale_) > .1f) return false;
            for (const auto& b : view.blocks_) {
                if (b.table != 0 || b.row >= t.header_rows || b.text.empty()) continue;
                const float x = view.origin_x_ + b.x + 3 * view.scale_;
                const float y = view.view_.top + b.y + b.h * .5f - view.scroll_;
                uint32_t original = 0, copy = 0;
                if (!view.HitTest(x, y, original) || original < b.plain_start ||
                    original > b.plain_start + b.text.size() ||
                    !view.HitTest(x, y + t.row_y[row] - t.header_height, copy) || copy != original) return false;
            }
        }
        return true;
    }
    static bool WordFormulas(const MarkdownView& view) {
        unsigned display = 0, embedded = 0;
        for (const auto& block : view.blocks_) {
            for (const auto& run : block.runs) {
                if (!(run.flags & (128u | 256u))) continue;
                WrlPtr<IDWriteInlineObject> object;
                DWRITE_INLINE_OBJECT_METRICS metrics{};
                if (!block.layout || FAILED(block.layout->GetInlineObject(run.start, &object)) || !object ||
                    FAILED(object->GetMetrics(&metrics)) || metrics.height < 20 || metrics.width < 10 ||
                    metrics.height > block.h + 1 || metrics.width > block.w + 1) return false;
                if (run.flags & 256u) ++display;
                else ++embedded;
            }
        }
        return display == 2 && embedded == 1 && view.PlainText().find(L"(a)/(b)+√(c)") != std::wstring::npos &&
               view.PlainText().find(L"\\frac") == std::wstring::npos;
    }
    static bool MergedRows(const MarkdownView& view) {
        if (view.tables_.empty()) return false;
        const auto& t = view.tables_.front();
        if (!t.merged || !t.vertical || t.columns != 3 || t.cells.size() < 4 || t.row_h.size() < 2) return false;
        // Horizontal span slots are removed, vertical continuations keep an empty TSV field.
        const auto& anchor = view.blocks_[t.cells[0]];
        const auto& upper = view.blocks_[t.cells[1]];
        const auto& below = view.blocks_[t.cells[2]];
        const auto& right = view.blocks_[t.cells[3]];
        return anchor.row == 0 && anchor.col == 0 && anchor.text == L"NorthEast" &&
               anchor.row_span == 2 && anchor.span == 2 && anchor.layout &&
               upper.row == 0 && upper.col == 2 && upper.text == L"Q1" && upper.layout &&
               below.row == 1 && below.col == 0 && !below.row_span && !below.layout && below.text.empty() &&
               right.row == 1 && right.col == 2 && right.text == L"Q2" && right.layout &&
               std::abs(anchor.box_bottom - right.box_bottom) < .1f &&
               std::abs(anchor.box_bottom - anchor.box_top - t.row_h[0] - t.row_h[1]) < .1f &&
               view.PlainText().find(L"NorthEast") == view.PlainText().rfind(L"NorthEast") &&
               view.PlainText().find(L"NorthEast\tQ1\n\tQ2") != std::wstring::npos;
    }
    static bool MergedGrid(const MarkdownView& view) {
        if (view.tables_.empty()) return false;
        const auto& t = view.tables_.front();
        if (!t.merged || t.columns != 3 || t.cells.empty() || t.col_w.size() != 3 || t.w <= 0) return false;
        const auto& head = view.blocks_[t.cells.front()];
        return head.col == 0 && head.span == 2 && head.layout &&
               std::abs(t.CellWidth(head) - t.w * .5f) < 1.f &&
               std::abs(t.col_w[1] - 2.f * t.col_w[0]) < 1.f &&
               std::abs(t.col_w[2] - 3.f * t.col_w[0]) < 1.f;
    }
    static std::pair<std::wstring, float> Anchor(const MarkdownView& view) {
        for (const auto& b : view.blocks_)
            if (!b.text.empty() && b.box_top >= view.scroll_ && b.box_top < view.scroll_ + 300)
                return {b.text, b.box_top - view.scroll_};
        return {};
    }
    static bool SectionOutline(const MarkdownView& view) {
        if (view.toc_.size() != 3) return false;
        size_t i = 0;
        for (const auto name : {L"AlphaStart", L"BetaStart", L"GammaStart"}) {
            const auto& entry = view.toc_[i++];
            if (entry.title != name || static_cast<size_t>(entry.block) >= view.blocks_.size() ||
                view.blocks_[entry.block].text != name) return false;
        }
        return true;
    }
    static bool TableWrapping(const MarkdownView& view, bool narrow) {
        bool quarter = false, forecast = false, wrapped = false;
        for (const auto& b : view.blocks_) {
            if (b.table < 0) continue;
            DWRITE_TEXT_METRICS m{};
            if (!b.layout || FAILED(b.layout->GetMetrics(&m)) || m.height > b.h + .1f ||
                m.widthIncludingTrailingWhitespace > b.w + 1.f) {
                printf("cell row=%d col=%d width=%.2f/%.2f height=%.2f/%.2f\n",
                       b.row, b.col, m.widthIncludingTrailingWhitespace, b.w, m.height, b.h);
                return false;
            }
            if (b.text == L"Quarter")
                quarter = m.lineCount == 1 && b.layout->GetTextAlignment() == DWRITE_TEXT_ALIGNMENT_CENTER;
            if (b.text == L"Forecast")
                forecast = m.lineCount == 1 && b.layout->GetTextAlignment() == DWRITE_TEXT_ALIGNMENT_TRAILING;
            if (b.text.starts_with(L"Long reference ") && m.lineCount > 1) wrapped = true;
        }
        return quarter && forecast && (!narrow || wrapped) &&
               view.doc_width_ <= view.view_.right - view.view_.left;
    }
    static void TraceSlide(const MarkdownView& view, ThumbnailCache& cache) {
        if (view.blocks_.empty()) { printf("no blocks\n"); return; }
        const auto& b = view.blocks_.front();
        printf("section=%d blocks=%zu image=%d metadata=%d width=%.0f height=%.0f aspect=%.2f path=%ls\n",
               view.section_, view.blocks_.size(), b.image, b.image_metadata_ready, b.w, b.h, b.image_aspect, b.image_path.c_str());
        if (!view.sections_.empty()) printf("pending canvas=%ls\n", view.sections_.front().pending_canvas.c_str());
        std::lock_guard lock(cache.mutex_);
        printf("queued=%zu pending=%zu items=%zu\n", cache.queue_.size(), cache.pending_.size(), cache.items_.size());
        for (auto& [key, item] : cache.items_) {
            printf("key=%ls pixels=%zu bitmap=%d %ux%u failed=%d error=%ls\n", key.c_str(), item.pixels.size(),
                   item.bitmap.get() != nullptr, item.w, item.h, item.failed, item.error.c_str());
        }
    }
    static bool Showing(const MarkdownView& view, const std::wstring& file) {
        return !file.empty() && !view.blocks_.empty() && !view.blocks_.front().runs.empty() &&
            view.blocks_.front().runs.front().target == file && view.blocks_.front().w > 2048.0f;
    }
    static bool VisibleText(const MarkdownView& view, std::wstring_view marker = {}) {
        const float bottom = view.scroll_ + view.view_.bottom - view.view_.top;
        bool found = false;
        for (const auto& b : view.blocks_) {
            if (b.image || b.text.empty() || b.box_bottom <= view.scroll_ || b.box_top >= bottom) continue;
            DWRITE_TEXT_METRICS m{};
            if (!b.layout || FAILED(b.layout->GetMetrics(&m)) || m.height > b.h + 0.5f) return false;
            const auto pos = b.text.find(marker);
            if (pos == std::wstring::npos) continue;
            FLOAT x = 0, y = 0;
            DWRITE_HIT_TEST_METRICS hit{};
            if (FAILED(b.layout->HitTestTextPosition(static_cast<UINT32>(pos), FALSE, &x, &y, &hit))) return false;
            if (marker.empty() || (b.y + y + hit.height > view.scroll_ && b.y + y < bottom)) found = true;
        }
        return found;
    }
    static bool HasLogo(const MarkdownView& view) {
        for (const auto& block : view.blocks_) {
            if (block.image && block.image_aspect > 0 && block.image_metadata_ready &&
                block.w >= 95.9f && block.w <= 96.1f) return true;
        }
        return false;
    }
};
}

int wmain(int argc, wchar_t** argv) {
    const bool timed = argc == 5 && std::wstring_view(argv[2]) == L"--first-draw";
    const bool word_table = argc == 5 && std::wstring_view(argv[2]) == L"--word-table";
    const bool word_grid = argc == 5 && std::wstring_view(argv[2]) == L"--word-grid";
    const bool word_merge = argc == 5 && std::wstring_view(argv[2]) == L"--word-merge";
    const bool formulas = argc == 5 && std::wstring_view(argv[2]) == L"--word-formulas";
    const bool repeated = argc == 5 && std::wstring_view(argv[2]) == L"--word-pages";
    const bool auto_pages = argc == 5 && std::wstring_view(argv[2]) == L"--word-auto";
    const bool ledger = argc == 5 && std::wstring_view(argv[2]) == L"--word-ledger";
    const bool markers = argc == 5 && std::wstring_view(argv[2]) == L"--word-markers";
    const bool floating = argc == 5 && std::wstring_view(argv[2]) == L"--word-float";
    const bool formatted = floating || auto_pages || ledger || markers || repeated || formulas || word_grid || word_table || word_merge ||
                           (argc == 5 && std::wstring_view(argv[2]) == L"--format");
    const bool tail_slide = argc == 4 && std::wstring_view(argv[2]) == L"--slide-tail";
    const bool ppt97 = argc == 4 && (std::wstring_view(argv[2]) == L"--ppt97" ||
                                      std::wstring_view(argv[2]) == L"--ppt97-next");
    const bool ppt97_next = ppt97 && std::wstring_view(argv[2]) == L"--ppt97-next";
    const bool slides = ppt97 || tail_slide || (argc == 4 && std::wstring_view(argv[2]) == L"--slide-view");
    const bool letterhead = argc == 4 && std::wstring_view(argv[2]) == L"--letterhead";
    const bool many = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-many";
    const bool deferred = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-range";
    const bool charts = deferred || many || (argc == 4 && std::wstring_view(argv[2]) == L"--sheet-charts");
    const bool drawing97 = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-drawing97";
    const bool sheet = drawing97 || charts || (argc == 4 && std::wstring_view(argv[2]) == L"--sheet-pictures");
    const bool header = argc == 6 && std::wstring_view(argv[2]) == L"--header-stream";
    const bool sections = argc == 5 && std::wstring_view(argv[2]) == L"--section-stream";
    const bool icons = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-icons";
    const bool freeze = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-freeze";
    const bool extended = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-extended";
    const bool objects = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-objects";
    const bool legacy = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-legacy";
    const bool unresolved = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-unresolved";
    const bool aggregate = unresolved || (argc == 4 && std::wstring_view(argv[2]) == L"--sheet-aggregates");
    const bool sparse = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-sparse";
    const bool long_biff = sparse || (argc == 4 && std::wstring_view(argv[2]) == L"--sheet-dense");
    const bool geometry = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-geometry";
    const bool paged_biff = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-paged-biff";
    const bool late_cells = argc == 4 && std::wstring_view(argv[2]) == L"--sheet-late-cells";
    const bool streamed = paged_biff || late_cells || (argc == 4 && std::wstring_view(argv[2]) == L"--sheet-calcs");
    const bool rules = streamed || geometry || long_biff || objects || legacy || aggregate || extended || freeze || icons ||
                       (argc == 4 && std::wstring_view(argv[2]) == L"--sheet-rules");
    const bool margins = argc == 5 && std::wstring_view(argv[2]) == L"--word-margin-pages";
    const bool read_tail = sections || header || margins || (argc == 5 && std::wstring_view(argv[2]) == L"--docx-stream");
    if (argc != 2 && !timed && !read_tail && !formatted && !slides && !letterhead && !sheet && !rules) return 2;
    OleInitialize(nullptr);
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    const std::filesystem::path root(argv[1]);
    int failed = 0;
    const auto check = [&](bool ok, const char* name) {
        printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); failed += !ok;
    };
    using namespace pulse;
    check(!l10n::Get(l10n::StringId::PreviewNativeDocumentEmpty).empty() &&
          !l10n::Get(l10n::StringId::PreviewNextSlide).empty(), "empty-state and slide navigation resources are loaded");
    for (const auto ext : {L".DOC", L".dot", L".wps", L".rtf", L".docx", L".docm", L".dotx", L".dotm",
                           L".PPT", L".pptx", L".pptm", L".pps", L".ppsx", L".ppsm", L".pot", L".potx", L".potm", L".dps"})
        check(preview::IsNativeOfficeDocumentExtension(ext), "Office format defaults to native document routing");
    check(!preview::IsNativeOfficeDocumentExtension(L".pdf"), "other native families unchanged");
    pulse_test::Host host;
    if (!host.Start()) return 2;
    HWND window = CreateWindowExW(0, L"STATIC", L"Office offscreen test", WS_POPUP,
        0, 0, 1100, 800, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    {
        ui::Compositor comp;
        if (!comp.Init(window)) return 2;
        auto dc = comp.Dc();
        WrlPtr<ID2D1Bitmap1> bitmap;
        auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(1100, 800), nullptr, 0, props, &bitmap))) return 2;
        dc->SetTarget(bitmap.Get()); dc->SetDpi(96, 96);
        ui::MarkdownView view;
        if (rules) {
            ui::TableView table;
            pulse_test::Result first, second;
            const auto path = std::filesystem::absolute(argv[3]).wstring();
            const bool ready = host.Request(path, first, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                ipc::kPreviewRequestFlagRichText) && !first.response.status &&
                table.SetPayload(first.text) && table.IsSpreadsheet();
            if (streamed || geometry || long_biff || objects || legacy || aggregate)
                check(ready, "formatted workbook loads via the preview process");
            else if (extended) check(ready && ui::TableViewTestAccess::ExtendedIcons(table) &&
                                first.text.find(L"J\t3\t7\tFFACE3CA") != std::wstring::npos &&
                                first.text.find(L"J\t4\t7\t") == std::wstring::npos,
                                "extended icons replace legacy fallback and preserve arithmetic thresholds");
            else if (freeze) check(ready && first.text.find(L"\nZ\t2\t2\n") != std::wstring::npos,
                              "workbook specifies two frozen rows and columns");
            else if (icons) check(ready && ui::TableViewTestAccess::IconRules(table, false),
                             "known icon thresholds apply immediately and icon-only numbers stay selectable");
            else check(ready && first.text.find(L"J\t2\t0\tFFB7E7C8\t") != std::wstring::npos &&
                  first.text.find(L"J\t4\t3\tFF83B9E8\t") != std::wstring::npos &&
                  first.text.find(L"J\t1040\t") == std::wstring::npos &&
                  first.text.find(L"FF437C95") == std::wstring::npos,
                  "first viewport gets known colors and rankings, future references wait");
            const auto draw_rules = [&](bool dark, const wchar_t* name) {
                const auto bg = ui::HexColor(dark ? 0x202020 : 0xffffff);
                dc->BeginDraw();
                dc->Clear(bg);
                table.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, 1100, 800),
                    ui::MakeTheme(dark, ui::HexColor(0x0078d4)), dark, dark ? 1.5f : 1.f, bg, {});
                return SUCCEEDED(dc->EndDraw()) && SavePng(dc, bitmap.Get(), root / name);
            };
            check(ready && draw_rules(false, L"rules-first.png"), "first viewport paints before any continuation");
            if (streamed) {
                const uint32_t chunks = paged_biff ? 6 : late_cells ? 100 : 1;
                bool ok = ready && first.text.find(L"\nQ\trows\n") != std::wstring::npos;
                for (uint32_t i = 1; ok && i <= chunks; ++i) {
                    second = {};
                    if (late_cells && i == 100) {
                        uint32_t tab = 99, chunk = 0;
                        ok = draw_rules(false, L"before-scroll.png") && table.Scroll(-1e8f, false) &&
                             table.NeedsStreamChunk(tab, chunk) && tab == 0 && chunk == i;
                    }
                    ok = ok && host.Request(path, second, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                        ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                        ipc::PackStreamSheetChunk(0, i)) && !second.response.status &&
                        table.AppendChunkPayload(second.text) && !table.AppendChunkPayload(second.text);
                }
                check(ok, "workbook continuation is sequential and rejects stale packets");
                for (bool dark : {false, true}) {
                    check(ok && draw_rules(dark, dark ? L"rules-dark.png" : L"rules-light.png") &&
                          ui::TableViewTestAccess::WorkbookTail(table, paged_biff, late_cells) &&
                          draw_rules(dark, dark ? L"end-dark.png" : L"end-light.png"),
                          "streamed workbook keeps values, formatting, merge and last cell hit target");
                }
            } else if (long_biff) {
                for (bool dark : {false, true}) {
                    check(draw_rules(dark, dark ? L"rules-dark.png" : L"rules-light.png") &&
                          ui::TableViewTestAccess::LastBiffRow(table, sparse) &&
                          draw_rules(dark, dark ? L"end-dark.png" : L"end-light.png"),
                          "BIFF sheet reveals and hit-tests its actual last row at both scales");
                }
            } else if (geometry || objects || legacy || aggregate) {
                const auto intact = [&] {
                    if (geometry) return ui::TableViewTestAccess::DrawingGeometry(table);
                    if (objects) return ui::TableViewTestAccess::DrawingGroup(table);
                    if (legacy) return ui::TableViewTestAccess::LegacySheet(table);
                    return ui::TableViewTestAccess::RangeRules(table, unresolved);
                };
                check(intact(), "sheet geometry, number formats or range-dependent fills match fixture");
                check(draw_rules(true, L"rules-dark.png") && intact(), "workbook survives DPI and theme switch");
            } else if (extended) {
                check(draw_rules(true, L"rules-dark.png"), "custom icons draw on a high-DPI dark sheet");
            } else if (freeze) {
                for (bool dark : {false, true}) {
                    check(draw_rules(dark, dark ? L"freeze-dark.png" : L"freeze.png") &&
                          table.Scroll(-10000.f, true) && table.Scroll(-10000.f, false) &&
                          draw_rules(dark, dark ? L"frozen-end-dark.png" : L"frozen-end.png") &&
                          ui::TableViewTestAccess::FrozenGrid(table),
                          "all four frozen quadrants map to the correct cells after scrolling and reveal");
                }
            } else {
                const bool applied = ready && host.Request(path, second, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                    ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk, ipc::PackStreamSheetChunk(0, 1)) &&
                    !second.response.status && table.AppendChunkPayload(second.text);
                if (icons) check(applied && ui::TableViewTestAccess::IconRules(table, true),
                                 "absolute icon records cover both ends of a streamed percentile range");
                else check(applied && second.text.find(L"J\t2\t0\tFFB7E7C8\t") != std::wstring::npos &&
                      second.text.find(L"J\t1040\t0\tFF48D7A9\t") != std::wstring::npos &&
                      second.text.find(L"J\t3\t4\tFF437C95\t") != std::wstring::npos &&
                      second.text.find(L"FFDEAD00") == std::wstring::npos && second.text.find(L"FFABCD00") == std::wstring::npos,
                      "formula on a later page decorates text on both pages, external references stay inactive");
                check(draw_rules(false, L"rules.png") && draw_rules(true, L"rules-dark.png"),
                      "real table view draws the updated rules in light and high-DPI dark themes");
                if (icons) check(table.Scroll(-10000.f, false) && draw_rules(true, L"last-icons.png"),
                                 "icon sets survive a jump to the bottom of the updated sheet");
            }
        } else if (sheet) {
            ui::TableView table;
            pulse_test::Result first;
            const bool ready = host.Request(std::filesystem::absolute(argv[3]).wstring(), first,
                MAXDWORD, 1024, ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
                !first.response.status && table.SetPayload(first.text) && table.IsSpreadsheet();
            if (drawing97)
                check(ready && first.text.find(L"\nG\tpic\t0\t1\t") != std::wstring::npos &&
                      first.text.find(L".png\n") != std::wstring::npos &&
                      table.PlainText().find(L"CoverPicture") != std::wstring::npos,
                      "binary workbook first sheet has the embedded cover image");
            else
                check(ready && first.text.find(L"\nG\t") != std::wstring::npos &&
                      first.text.find(L"\nJ\t") != std::wstring::npos, "worksheet contains drawings and conditional styles");
            ui::ThumbnailCache images(64ull * 1024 * 1024, 48);
            images.SetQuickLookContent(true);
            images.SetDeviceContext(dc);
            images.SetNotifyWindow(window);
            std::shared_ptr<ui::DocumentImageSession> session;
            const auto draw_sheet = [&](bool dark, unsigned count, const wchar_t* name, std::wstring_view leaf = {}) {
                const auto deadline = GetTickCount64() + 8000;
                const auto bg = ui::HexColor(dark ? 0x202020 : 0xffffff);
                while (ready && GetTickCount64() < deadline) {
                    images.BeginFrame();
                    dc->BeginDraw();
                    dc->Clear(bg);
                    table.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, 1100, 800),
                        ui::MakeTheme(dark, ui::HexColor(0x0078d4)), dark, dark ? 1.5f : 1.f, bg, {},
                        ui::SheetImageDrawer(images, dc, 1, session));
                    if (FAILED(dc->EndDraw())) break;
                    if (ui::ThumbnailCacheTestAccess::HasSheetImage(images, count, leaf))
                        return SavePng(dc, bitmap.Get(), root / name);
                    Sleep(12);
                }
                return false;
            };
            pulse_test::Result top_group;
            const auto request_group = [&](pulse_test::Result& result, bool bottom) {
                images.BeginFrame();
                dc->BeginDraw();
                dc->Clear(ui::HexColor(0xffffff));
                table.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, 1100, 800),
                    ui::MakeTheme(bottom, ui::HexColor(0x0078d4)), bottom, bottom ? 1.5f : 1.f,
                    ui::HexColor(0xffffff), {});
                uint32_t sheet_index = 0, chunk = 0;
                if (FAILED(dc->EndDraw()) || !table.NeedsStreamChunk(sheet_index, chunk) ||
                    sheet_index || chunk != (bottom ? 0xf014u : 0xf000u)) return false;
                const auto before = table.PlainText();
                if (bottom && table.AppendChunkPayload(top_group.text)) return false;
                if (!host.Request(std::filesystem::absolute(argv[3]).wstring(), result, MAXDWORD, 1024,
                    ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText |
                    ipc::kPreviewRequestFlagStreamChunk, ipc::PackStreamSheetChunk(sheet_index, chunk)) ||
                    result.response.status) return false;
                auto wrong_anchor = result.text;
                const auto col = wrong_anchor.rfind(L"G\tpic\t3\t");
                if (col == std::wstring::npos) return false;
                wrong_anchor[col + 6] = L'4';
                return !table.AppendChunkPayload(wrong_anchor) &&
                       !table.AppendChunkPayload(L"PULSETBLCHUNK\t1\nH\t0\t1\t3\t1\t0\nR\tstale\n") &&
                       table.AppendChunkPayload(result.text) && !table.AppendChunkPayload(result.text) &&
                       before == table.PlainText();
            };
            if (deferred)
                check(ready && request_group(top_group, false), "first visible chart group preserves plain text");
            for (const bool dark : {false, true}) {
                check(draw_sheet(dark, charts ? 2 : 1, dark ? L"sheet-dark.png" : L"sheet.png"),
                      "worksheet image loaded via the Quick Look thumbnail queue and drawn to the device");
            }
            if (drawing97) {
                ui::TableViewTestAccess::OpenReport(table);
                pulse_test::Result report;
                uint32_t index = 0;
                check(table.TakePendingSheetRequest(index) && index == 1 &&
                      host.Request(std::filesystem::absolute(argv[3]).wstring(), report, MAXDWORD, 1024,
                                   ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText, index) &&
                      !report.response.status && report.text.find(L"\nG\tpic\t1\t2\t") != std::wstring::npos &&
                      report.text.find(L"\nG\tpic\t2\t12\t") != std::wstring::npos &&
                      report.text.find(L".jpg\n") != std::wstring::npos && table.SetPayload(report.text) &&
                      table.SelectedSheetIndex() == 1 && table.PlainText().find(L"FirstTail") != std::wstring::npos &&
                      draw_sheet(false, 2, L"report.png"), "second binary sheet resolves PNG and JPEG anchors");
            }
            if (deferred) {
                pulse_test::Result bottom;
                const bool loaded = table.Scroll(-10000.f, false) && request_group(bottom, true);
                const auto pos = bottom.text.find(L"G\tpic\t3\t2171\t");
                const auto end = bottom.text.find(L'\n', pos);
                const auto slash = bottom.text.rfind(L'\\', end);
                check(loaded && pos != std::wstring::npos && end != std::wstring::npos && slash > pos && slash < end &&
                      draw_sheet(true, 1, L"sheet-bottom.png", bottom.text.substr(slash + 1, end - slash - 1)),
                      "direct jump to chart 168 rejects stale top group and loads the final high-DPI bitmap");
            } else if (many) {
                size_t count = 0;
                std::wstring_view leaf;
                const std::wstring_view payload = first.text;
                for (size_t pos = 0; (pos = payload.find(L"\nG\tpic\t", pos)) != payload.npos;) {
                    ++pos;
                    const auto line = payload.substr(pos, payload.find(L'\n', pos) - pos);
                    leaf = line.substr(line.find_last_of(L"\\/") + 1);
                    ++count;
                }
                check(count == 16 && !leaf.empty(), "all 16 chart anchors survive the host round trip");
                check(table.Scroll(-1000.f, false) && !leaf.empty() && draw_sheet(true, 1, L"sheet-bottom.png", leaf),
                      "last chart reaches the high-DPI thumbnail cache after scrolling to the end");
            } else if (charts) {
                check(table.Scroll(-100.f, false), "chart anchors extend the scroll range below the last data row");
                check(draw_sheet(true, 3, L"sheet-bottom.png"),
                      "third chart loads when scrolling to the end of the sheet at high DPI");
            }
        } else if (letterhead) {
            const auto path = std::filesystem::absolute(argv[3]).wstring();
            pulse_test::Result first;
            ui::ThumbnailCache images(64ull * 1024 * 1024, 48);
            images.SetQuickLookContent(true);
            images.SetDeviceContext(dc);
            images.SetNotifyWindow(window);
            view.SetNotifyWindow(window);
            const bool ready = host.Request(path, first, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                ipc::kPreviewRequestFlagRichText) && !first.response.status && view.SetPayload(first.text, path);
            const auto& text = view.PlainText();
            check(ready && text.find(L"HeaderLogo") < text.find(L"ContentBody") &&
                  text.find(L"ContentBody") < text.find(L"FooterTag") && text.find(L"FooterTag") != std::wstring::npos,
                  "header, document and footer are selectable in reading order");
            const auto deadline = GetTickCount64() + 8000;
            bool shown = false;
            while (ready && GetTickCount64() < deadline) {
                images.BeginFrame();
                dc->BeginDraw();
                dc->Clear(ui::HexColor(0xffffff));
                view.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, 1100, 800),
                    ui::MakeTheme(false, ui::HexColor(0x0078d4)), false, 1, &images, 1, 0, 0, {});
                if (FAILED(dc->EndDraw())) break;
                if (ui::ThumbnailCacheTestAccess::HasLogo(view)) { shown = true; break; }
                Sleep(12);
            }
            check(shown && SavePng(dc, bitmap.Get(), root / L"letterhead.png"),
                  "embedded one-inch header logo resolves to 96 pixels at 100% scale");
            view.Clear();
        } else if (slides) {
            const auto path = std::filesystem::absolute(argv[3]).wstring();
            pulse_test::Result first, hd;
            ui::ThumbnailCache images(160ull * 1024 * 1024, 192);
            images.SetQuickLookContent(true);
            images.SetDeviceContext(dc);
            images.SetNotifyWindow(window);
            view.SetNotifyWindow(window);
            const auto started = std::chrono::steady_clock::now();
            const auto elapsed = [&] {
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            };
            const bool ready = host.Request(path, first, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                ipc::kPreviewRequestFlagRichText) && !first.response.status && view.SetPayload(first.text, path);
            const double payload_ms = elapsed();
            const bool binary = ppt97 || std::filesystem::path(path).extension() == L".ppt";
            check(ready && view.DocFormat() == (binary ? L"ppt" : L"pptx"), "presentation opens with first canvas");
            const int page = tail_slide ? 619 : ppt97_next ? 1 : 0;
            if (ppt97) {
                const auto text = view.PlainText();
                check(view.SectionCount() == 2 && text.find(L"Next") != std::wstring::npos &&
                      (text.find(L"PulseArt2026") != std::wstring::npos ||
                       text.find(L"Budget overview 2026") != std::wstring::npos),
                      "binary presentation keeps the searchable text for both pages");
                if (ppt97_next) {
                    pulse_test::Result next;
                    int index = -1;
                    check(view.ShowSection(page) && view.NeedsSectionCanvas(index) && index == page &&
                          host.Request(path, next, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                              ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                              preview::SlideCanvasToken(page, preview::kSlideBaseEdge)) &&
                          !next.response.status && view.ApplySectionCanvas(page, next.text) &&
                          view.ShowSection(0) && view.ShowSection(page) && view.PlainText() == text,
                          "binary slide canvas supports lazy navigation and return");
                }
            }
            if (tail_slide) {
                pulse_test::Result base;
                int requested = -1;
                const auto original = view.PlainText();
                if (binary)
                    check(original.find(L"Page0513Tail") != std::wstring::npos &&
                          original.find(L"Page0620Tail") != std::wstring::npos,
                          "binary presentation retains searchable text past page 512");
                check(view.SectionCount() == 620 && view.ShowSection(page) &&
                      view.NeedsSectionCanvas(requested) && requested == page &&
                      host.Request(path, base, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                          ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                          preview::SlideCanvasToken(page, preview::kSlideBaseEdge)) &&
                      !base.response.status && view.ApplySectionCanvas(page, base.text) &&
                      view.ShowSection(0) && view.ShowSection(page) && view.CurrentSectionHasContent() &&
                      original == view.PlainText(), "slide 620 materializes in place and survives a round trip");
            }
            WrlPtr<ID2D1Bitmap1> wide;
            if (FAILED(dc->CreateBitmap(D2D1::SizeU(2880, 1620), nullptr, 0, props, &wide))) return 2;
            dc->SetTarget(wide.Get());
            const auto theme = ui::MakeTheme(false, ui::HexColor(0x0078d4));
            const auto deadline = GetTickCount64() + 20000;
            bool shown = false;
            double base_ms = -1.0, probe_ms = 0.0;
            while (ready && GetTickCount64() < deadline) {
                images.BeginFrame();
                dc->BeginDraw();
                dc->Clear(ui::HexColor(0xffffff));
                view.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, 2880, 1620), theme, false,
                          1.0f, &images, 1, 0, 0, {});
                if (FAILED(dc->EndDraw())) break;
                if (ui::ThumbnailCacheTestAccess::Showing(view, hd.text)) { shown = true; break; }
                if (const uint32_t edge = view.VisibleSlideRefinement()) {
                    if (ui::ThumbnailCacheTestAccess::HasSheetImage(images)) base_ms = elapsed();
                    printf("request edge=%u\n", edge);
                    if (edge != 4096 || !host.Request(path, hd, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                        ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk,
                        preview::SlideCanvasToken(page, edge)) || hd.response.status) break;
                    pulse_test::Result decoded;
                    const double decode_start = elapsed();
                    const bool got = host.Request(hd.text, decoded, MAXDWORD, edge, ipc::PreviewRequestKind::Content,
                                                  ipc::kPreviewRequestFlagDocumentImage);
                    probe_ms = elapsed() - decode_start;
                    printf("decode=%d kind=%u size=%ux%u status=%d error=%ls\n", got,
                        static_cast<unsigned>(decoded.response.kind), decoded.response.width,
                        decoded.response.height, decoded.response.status, decoded.error.c_str());
                    check(got && !decoded.response.status && decoded.response.width == edge,
                          "embedded image decoder keeps the full generated slide resolution");
                    view.ReceiveSlideRefinement(edge, hd.text);
                }
                Sleep(12);
            }
            if (!shown) ui::ThumbnailCacheTestAccess::TraceSlide(view, images);
            // The extra synchronous decoder assertion above is test-only.
            // Report it separately, before PNG readback, alongside total elapsed time.
            if (shown) printf("slide-ms payload=%.3f base=%.3f probe=%.3f total=%.3f\n",
                              payload_ms, base_ms, probe_ms, elapsed());
            const bool saved = SavePng(dc, wide.Get(), root / L"slide-screen.png");
            check(shown && saved,
                  "wide screen replaces base canvas with visible 4096 px refinement");
            view.Clear();
            dc->SetTarget(bitmap.Get());
        } else if (formatted) {
            const auto path = std::filesystem::absolute(argv[3]).wstring();
            pulse_test::Result payload;
            check(host.Request(path, payload, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText) && !payload.response.status && view.SetPayload(payload.text, path) &&
                  view.PlainText().find(argv[4]) != std::wstring::npos, "formatted DOCX retains selectable text");
            for (bool dark : {false, true}) {
                for (const float scale : {1.0f, 1.5f}) {
                    dc->BeginDraw();
                    dc->Clear(ui::HexColor(dark ? 0x202020 : 0xffffff));
                    const auto bounds = D2D1::RectF(0, 0, scale > 1 ? 820.0f : 1100.0f, 800);
                    view.Draw(dc, comp.DwriteFactory(), bounds, ui::MakeTheme(dark, ui::HexColor(0x0078d4)),
                              dark, scale, nullptr, 1, 0, 0, {});
                    const std::wstring filename = std::wstring(dark ? L"dark" : L"light") +
                                                  (scale > 1 ? L"-150.png" : L"-100.png");
                    check(SUCCEEDED(dc->EndDraw()) && SavePng(dc, bitmap.Get(), root / filename),
                          "formatted DOCX draws in light/dark and narrow high-DPI layouts");
                    if (floating)
                        check(ui::ThumbnailCacheTestAccess::FloatingWord(view),
                              "text box keeps paragraphs, wraps on specified side and has independent selection");
                    if (auto_pages || ledger || markers)
                        check(ui::ThumbnailCacheTestAccess::WordPaper(view, ledger, markers),
                              "Word pages keep titles, repeat margins and map glyphs to original text");
                    if (repeated)
                        check(ui::ThumbnailCacheTestAccess::RepeatedHeaders(view),
                              "repeated Word title rows reserve space and do not duplicate copied text");
                    if (formulas)
                        check(ui::ThumbnailCacheTestAccess::WordFormulas(view),
                              "Word inline and display fractions use 2D DirectWrite objects with searchable text");
                    if (word_table)
                        check(ui::ThumbnailCacheTestAccess::TableWrapping(view, scale > 1.f),
                              "natural-width headers stay aligned, compressed cells wrap within their bounds");
                    if (word_merge)
                        check(ui::ThumbnailCacheTestAccess::MergedRows(view),
                              "2x2 Word cell spans both rows and exposes its selectable text once");
                    if (word_grid)
                        check(ui::ThumbnailCacheTestAccess::MergedGrid(view),
                              "merged header spans the first two columns of a 1:2:3 Word grid");
                }
            }
        } else if (read_tail) {
            const auto path = std::filesystem::absolute(argv[3]).wstring();
            pulse_test::Result first;
            const bool ready = host.Request(path, first, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                ipc::kPreviewRequestFlagRichText) && !first.response.status &&
                (first.response.flags & ipc::kPreviewFlagTruncated) && view.SetPayload(first.text, path);
            view.SetStreamTruncated(ready);
            check(ready && view.DocFormat() == L"docx" && view.WordCount() == 0 &&
                  view.PlainText().find(argv[4]) == std::wstring::npos, "first page defers total word count");
            const auto draw = [&](std::wstring_view marker = {}, bool narrow = false) {
                dc->BeginDraw();
                dc->Clear(ui::HexColor(narrow ? 0x202020 : 0xffffff));
                view.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0, 0, narrow ? 680.f : 1100.f, 800.f),
                    ui::MakeTheme(narrow, ui::HexColor(0x0078d4)), narrow, narrow ? 1.5f : 1.f, nullptr, 1, 0, 0, {});
                return SUCCEEDED(dc->EndDraw()) && ui::ThumbnailCacheTestAccess::VisibleText(view, marker);
            };
            check(draw(), "first viewport has complete DirectWrite layouts");
            bool scrolling = true;
            for (unsigned i = 0; i < 10; ++i) {
                view.Key(VK_NEXT);
                scrolling = draw() && scrolling;
            }
            for (unsigned i = 0; i < 10; ++i) {
                view.Key(VK_PRIOR);
                scrolling = draw() && scrolling;
            }
            check(scrolling, "paging both directions produces measured text on every frame");
            view.Key(VK_END);
            uint32_t token = 0;
            check(draw() && view.NeedsStreamChunk(token) && token == 1, "end of first viewport range triggers continuation");
            if (header || sections) {
                view.Key(VK_PRIOR);
                check(draw(), "position inside first chunk before late header");
            }
            const auto anchor = ui::ThumbnailCacheTestAccess::Anchor(view);
            bool ok = ready;
            unsigned inserted_headers = 0;
            for (uint32_t n = 1; ok && view.IsStreamTruncated() && n <= 512; ++n) {
                pulse_test::Result page;
                uint32_t shift = 0, at = 0;
                ok = host.Request(path, page, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                    ipc::kPreviewRequestFlagRichText | ipc::kPreviewRequestFlagStreamChunk, n) &&
                    !page.response.status && view.AppendChunkPayload(page.text, &shift, &at);
                if (sections && shift) {
                    const auto& text = view.PlainText();
                    const auto start = text.find(inserted_headers ? L"GammaStart" : L"BetaStart");
                    check(at > 0 && at + shift == start && draw(),
                          "late header moves exactly its own section's text offsets");
                    ++inserted_headers;
                }
                if (view.IsStreamTruncated() && view.WordCount()) ok = false;
            }
            check(ok && !view.IsStreamTruncated() && view.WordCount() &&
                  view.PlainText().find(argv[4]) != std::wstring::npos, "final chunk supplies total and selectable tail");
            if (margins) {
                const auto& text = view.PlainText();
                size_t next = 0;
                bool ordered = true;
                for (const std::wstring_view marker : {L"FirstHeader", L"DocumentTitle", L"PageOneEnd",
                     L"FirstFooter", L"EvenHeader", L"PageTwoStart", L"PageTwoEnd", L"EvenFooter",
                     L"DefaultHeader", L"PageThreeStart", L"LastBody", L"DefaultFooter"}) {
                    const auto at = text.find(marker);
                    if (at == text.npos || at < next || text.find(marker, at + 1) != text.npos) {
                        std::wprintf(L"Unexpected position of %ls at %zu, expected >= %zu\n", marker.data(), at, next);
                        ordered = false;
                        break;
                    }
                    next = at + marker.size();
                }
                check(ordered, "streamed Word first, even and default headers and footers enclose their own page text");
            } else if (sections) {
                const auto& text = view.PlainText();
                size_t prev = 0;
                bool ordered = inserted_headers == 2;
                for (const wchar_t* marker : {L"AlphaHeader", L"AlphaStart", L"AlphaFooter", L"BetaHeader",
                     L"BetaCode", L"BetaStart", L"BetaBodyTable", L"BetaEnd", L"BetaFooter", L"LinkedBody",
                     L"GammaHeader", L"GammaStart", L"GammaEnd", L"GammaFooter"}) {
                    const size_t pos = text.find(marker);
                    if (pos == std::wstring::npos || pos < prev || text.find(marker, pos + 1) != std::wstring::npos)
                        ordered = false;
                    prev = pos;
                }
                check(ordered, "four Word sections retain unique running headers, footers and table order");
                check(ui::ThumbnailCacheTestAccess::SectionOutline(view),
                      "late headings and inserted table headers retain all outline destinations");
                const auto updated = ui::ThumbnailCacheTestAccess::Anchor(view);
                check(!anchor.first.empty() && updated.first == anchor.first &&
                      std::abs(updated.second - anchor.second) <= 1.f, "inserting before and below the viewport keeps the reader in place");
                for (const auto name : {L"BetaHeader", L"GammaHeader"}) {
                    view.Reveal(static_cast<uint32_t>(text.find(name)));
                    check(draw(name) && SavePng(dc, bitmap.Get(), root / (std::wstring(name) + L".png")),
                          "search lands on the late section header");
                }
            } else if (header) {
                const auto& text = view.PlainText();
                const auto pos = text.find(argv[5]);
                check(pos < 16 && text.find(argv[5], pos + 1) == std::wstring::npos,
                      "late section header appears once at the start of the document");
                const bool drawn = draw();
                const auto updated = ui::ThumbnailCacheTestAccess::Anchor(view);
                check(drawn && !anchor.first.empty() && updated.first == anchor.first &&
                      std::abs(updated.second - anchor.second) <= 1.f, "header insertion preserves the reading position");
                view.Key(VK_HOME);
                check(draw(argv[5]) && SavePng(dc, bitmap.Get(), root / L"header.png"),
                      "late header can be reached and drawn at the top");
            }
            check(!view.AppendChunkPayload(L"PULSEMDCHUNK\t1\nH\t1\t0\nM\tdocx\t0\n") && view.WordCount(),
                  "stale continuation cannot replace the word count");
            const auto tail = view.PlainText().find(argv[4]);
            if (tail != std::wstring::npos) {
                view.Reveal(static_cast<uint32_t>(tail));
                check(draw(argv[4]), "search reveals the last match after appending all pages");
                view.Key(VK_HOME);
                check(draw({}, true), "theme, scale and width switch recomputes cached layouts");
                view.Key(VK_END);
                check(draw({}, true) && SavePng(dc, bitmap.Get(), root / L"tail.png"),
                      "end key renders the final page in narrow high-DPI mode");
                view.Reveal(static_cast<uint32_t>(tail));
                check(draw(argv[4], true), "high-DPI search restores exact final-hit coordinates");
            }
        } else if (timed) {
            check(FirstDraw(host, comp, bitmap.Get(), view, root, std::filesystem::absolute(argv[3]).wstring(),
                            argv[4]), "render timed document and save pixels");
        } else {
            struct Case { const wchar_t* file; const wchar_t* tail; int sections; };
            const Case cases[] = {
                {L"fixture/sample.doc", L"After", 0},
                {L"fixture/sample.rtf", L"EndOfDocument", 0},
                {L"fixture/disguised.doc", L"Paragraph-99", 0},
                {L"fixture/zip-disguised.doc", L"EndOfDocx", 0},
                {L"fixture/sample.docx", L"EndOfDocx", 0},
                {L"fixtures/ordered.ppt", L"Last physical first", 3},
                {L"fixtures/ordered.pptx", L"Slide 3", 3},
                {L"fixtures/shared-text.ppt", L"Last physical first", 3},
                {L"fixture/sample.doc", L"After", 0}
            };
            int index = 0;
            for (const auto& test : cases) {
                const auto file = (root / test.file).wstring();
                pulse_test::Result result;
                const bool received = host.Request(file, result, MAXDWORD, 1024,
                    ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText);
                check(received && result.response.kind == ipc::PreviewContentKind::Markdown && result.response.status == 0,
                      "actual preview worker returns native document");
                check(view.SetPayload(result.text, file) && !view.DocFormat().empty(), "shared document view accepts payload");
                check(view.PlainText().find(test.tail) != std::wstring::npos, "tail content present, not first-page thumbnail");
                check(view.SectionCount() == test.sections, "section count and presentation order preserved");
                if (std::wstring(test.file).find(L"shared-text") != std::wstring::npos) {
                    const auto& text = view.PlainText();
                    const auto first = text.find(L"Shared placeholder"), second = text.find(L"Independent body");
                    const auto last = text.find(L"Last physical first");
                    check(first < second && second < last && text.find(L"Last physical first", last + 1) == text.npos,
                          "PPT shared text is resolved in shape order without duplicate body text");
                }
                for (const bool dark : {false, true}) {
                    const auto bg = ui::HexColor(dark ? 0x202020 : 0xffffff);
                    const float scale = dark ? 1.5f : 1.0f;
                    const auto rect = D2D1::RectF(0, 0, dark ? 650.0f : 1100.0f, 800.0f);
                    bool drawn = true;
                    for (int frame = 0; frame < 30; ++frame) {
                        dc->BeginDraw(); dc->Clear(bg);
                        view.Draw(dc, comp.DwriteFactory(), rect, ui::MakeTheme(dark, ui::HexColor(0x0078d4)),
                            dark, scale, nullptr, 1, 0, 0, {});
                        drawn = drawn && SUCCEEDED(dc->EndDraw());
                    }
                    check(drawn && view.PlainText().find(test.tail) != std::wstring::npos,
                          "30 redraws retain content in light/wide and dark/narrow high-scale layouts");
                    check(SavePng(dc, bitmap.Get(), root / (L"view-" + std::to_wstring(index) + (dark ? L"-dark.png" : L"-light.png"))),
                          "save actual document renderer");
                }
                if (test.sections) {
                    check(view.ShowSection(1) && !view.CurrentSectionHasContent(), "empty middle slide has explicit empty-content state");
                    dc->BeginDraw(); dc->Clear(ui::HexColor(0xffffff));
                    view.Draw(dc, comp.DwriteFactory(), D2D1::RectF(0,0,1100,800), ui::MakeTheme(false,ui::HexColor(0x0078d4)),false,1,nullptr,1,0,0,{});
                    check(SUCCEEDED(dc->EndDraw()) && SavePng(dc,bitmap.Get(),root/(L"empty-"+std::to_wstring(index)+L".png")),
                          "empty slide renders explanatory message, not silent white");
                    check(EmptyMessageHasInk(dc, bitmap.Get()), "empty-page explanatory message has visible pixels");
                    check(view.ShowSection(2) && view.CurrentSectionHasContent(), "last slide reachable");
                    check(view.ShowSection(0) && view.ShowSection(2) && view.ShowSection(0) && view.SectionIndex() == 0,
                          "rapid slide switches keep latest selection");
                    check(!view.ShowSection(3), "out-of-range slide rejected");
                }
                ++index;
            }
            for (const auto name : {L"fixture/encrypted.doc", L"fixture/damaged.doc", L"fixture/damaged.ppt",
                                   L"fixtures/malformed.pptx", L"fixtures/encrypted.ppt", L"fixtures/broken.ppt", L"fixtures/garbage.ppt"}) {
                pulse_test::Result result;
                check(host.Request((root/name).wstring(), result, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                      ipc::kPreviewRequestFlagRichText) && result.response.status != 0 && result.text.empty(),
                      "damaged/encrypted file returns explicit failure without shell fallback or stale text");
            }
            pulse_test::Result artwork;
            const auto artwork_path = (root/L"fixture/artwork.pptx").wstring();
            check(host.Request(artwork_path, artwork, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
                  ipc::kPreviewRequestFlagRichText) && (artwork.response.flags & ipc::kPreviewFlagTruncated) &&
                  view.SetPayload(artwork.text, artwork_path) && !view.CurrentSectionHasContent(),
                  "image-only slide explicitly reports partial content and empty-text state");
            check(view.ShowSection(1) && view.CurrentSectionHasContent() && view.PlainText().find(L"TableCell") != std::wstring::npos,
                  "PPTX table-cell text survives native content conversion");
            pulse_test::Result offline;
            check(host.Request((root/L"fixture/sample.doc").wstring(), offline, FILE_ATTRIBUTE_OFFLINE, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) && offline.response.bytes_read == 0 &&
                  offline.error == L"offline-placeholder", "native Office respects cloud placeholder no-read guard");
            pulse_test::Result limit;
            check(host.Request((root/L"fixtures/limit.ppsx").wstring(), limit, MAXDWORD, 1024,
                  ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagRichText) &&
                  limit.text.find(L"V\tchapters\t512\t514") != std::wstring::npos,
                  "presentation limit retains explicit loaded/total counts");
            view.Clear();
            check(!view.HasData() && view.PlainText().empty(), "close/cancel clears document view state");
        }
    }
    DestroyWindow(window); OleUninitialize();
    printf("office-view failed=%d\n", failed);
    return failed ? 1 : 0;
}
