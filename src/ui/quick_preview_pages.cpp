// Quick Look reader for paged documents (multi-page PDF / PDF-compatible AI).
//
// The preview host renders one page per request: the page number travels as
// the request's frame_index and the page count comes back as frame_count with
// a zero frame delay (see RunPdf in preview_decoders.cpp). Pages are laid out
// as one continuous vertical scroll at "fit width" times pages_zoom_, with an
// optional thumbnail strip on the left and a page indicator pill. Only pages
// near the viewport are requested; the thumbnail cache keeps them resident.
#include "quick_preview_window.h"
#include "quick_preview_pdf_session.h"
#include "../ipc/preview_protocol.h"
#include "../common/localization.h"
#include "../common/pdf_find_geometry.h"
#include "../common/text_format.h"
#include "../ops/clipboard.h"
#include <d2d1helper.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>

namespace pulse::ui {
namespace {
constexpr float kStripWidth = 104.0f;       // DIP
constexpr float kOutlineStripWidth = 168.0f; // DIP when outline tab is active
constexpr float kOutlineTabHeight = 28.0f;
constexpr float kOutlineRowHeight = 26.0f;
constexpr float kStripMinWindow = 560.0f;   // narrower windows hide the strip
constexpr float kStripPad = 14.0f;
constexpr float kStripLabel = 16.0f;
constexpr float kStripGap = 8.0f;
constexpr float kPageMargin = 16.0f;
constexpr float kPageGap = 12.0f;
constexpr float kMinZoom = 0.25f;
constexpr float kMaxZoom = 5.0f;
constexpr float kWheelStep = 100.0f;
constexpr uint32_t kThumbPixels = 160;      // strip thumbnails only
constexpr uint32_t kMaxPrefetchPixels = 3072;
constexpr float kDefaultAspect = 1.41421356f;  // A4 portrait until page 1 reports its size

constexpr uint32_t kLegacyIndexRetry = UINT32_MAX;

uint32_t PdfIndexToken(uint32_t pages, uint32_t start) {
    if (pages <= kPdfTextBatchPages || start == kLegacyIndexRetry) return kPdfTextIndexToken;
    return kPdfTextBatchToken | start;
}

bool Inside(const D2D1_RECT_F& rect, POINT point) {
    return point.x >= rect.left && point.x < rect.right &&
        point.y >= rect.top && point.y < rect.bottom;
}

bool ParsePdfPage(std::wstring_view value, uint32_t& page) {
    if (value.empty() || value.size() > 10) return false;
    uint64_t parsed = 0;
    for (const wchar_t c : value) {
        if (c < L'0' || c > L'9') return false;
        parsed = parsed * 10 + static_cast<uint32_t>(c - L'0');
    }
    if (parsed > UINT32_MAX) return false;
    page = static_cast<uint32_t>(parsed);
    return true;
}

std::wstring UnescapePdfField(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\\' && i + 1 < text.size()) {
            const wchar_t n = text[++i];
            if (n == L't') out.push_back(L'\t');
            else if (n == L'n') out.push_back(L'\n');
            else if (n == L'r') out.push_back(L'\r');
            else out.push_back(n);
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}
}  // namespace

void QuickPreviewWindow::ResetPages() {
    if (pages_count_ && hwnd_) {
        // Release the previous document's viewport even when switching to a picture.
        thumbnails_.AdvanceFrame(hwnd_);
        thumbnails_.EndInterestFrame();
    }
    pages_count_ = 0;
    page_aspect_.clear();
    pdf_outline_.clear();
    pdf_page_text_.clear();
    pdf_find_matches_.clear();
    pdf_find_index_ = 0;
    pdf_text_prefix_end_ = pdf_find_scan_end_ = 0;
    pdf_prefix_incomplete_ = pdf_find_incomplete_ = false;
    pdf_find_scan_active_ = pdf_find_scan_failed_ = pdf_find_any_text_ = false;
    pdf_geometry_page_ = UINT32_MAX;
    pdf_geometry_.clear();
    pdf_text_loaded_ = false;
    pdf_has_text_ = false;
    pdf_text_partial_ = false;
    pdf_text_failed_ = false;
    pdf_outline_mode_ = false;
    pages_scroll_ = 0.0f;
    pages_pan_x_ = 0.0f;
    pages_zoom_ = 1.0f;
    pages_strip_scroll_ = 0.0f;
    pages_follow_ = UINT32_MAX;
    pages_scrollbar_drag_ = false;
    pages_scrollbar_hover_ = false;
}

void QuickPreviewWindow::EnsurePdfTextIndex() {
    if (pdf_text_loaded_ || pdf_text_failed_ || !pages_count_ || item_.path.empty()) return;
    const uint32_t token = PdfIndexToken(pages_count_, pdf_text_prefix_end_);
    const bool batch = token != kPdfTextIndexToken;
    const uint32_t start = batch ? pdf_text_prefix_end_ : 0;
    const auto chunk = thumbnails_.FetchStreamChunk(
        item_.path, item_.attrs, generation_, item_.modified, item_.size, token, batch);
    if (chunk.status == ThumbnailCache::StreamChunkStatus::Pending) return;
    if (chunk.status != ThumbnailCache::StreamChunkStatus::Ready || !chunk.text ||
        !chunk.text->starts_with(L"PULSEPDFT\t1\n")) {
        // A previous host treats unknown text tokens as single-page copy.
        // Retry the original index protocol once, without duplicating rows.
        if (batch && !start) {
            pdf_text_prefix_end_ = kLegacyIndexRetry;
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (start) {
            pdf_text_loaded_ = true;
            pdf_prefix_incomplete_ = true;
            UpdateFindMatches();
        } else {
            pdf_text_failed_ = true;
        }
        return;
    }
    const std::wstring& payload = *chunk.text;
    bool has_cursor = false;
    bool legacy_partial = false;
    uint32_t cursor = pages_count_;
    size_t pos = payload.find(L'\n') + 1;
    while (pos < payload.size()) {
        size_t end = payload.find(L'\n', pos);
        if (end == std::wstring::npos) end = payload.size();
        const std::wstring_view line(payload.data() + pos, end - pos);
        pos = end + 1;
        if (line == L"L\t1") {
            legacy_partial = true;
        } else if (line == L"U\t1") {
            pdf_prefix_incomplete_ = true;
        } else if (line.starts_with(L"N\t")) {
            uint32_t next{};
            if (ParsePdfPage(line.substr(2), next) && next > start && next <= pages_count_ &&
                (!batch || (next - start <= kPdfTextBatchPages && next <= kPdfTextPrefixPages))) {
                has_cursor = true;
                cursor = next;
            }
        } else if (!start && line.rfind(L"O\t", 0) == 0) {
            const size_t t1 = line.find(L'\t', 2);
            const size_t t2 = t1 != std::wstring_view::npos ? line.find(L'\t', t1 + 1) : std::wstring_view::npos;
            if (t1 != std::wstring_view::npos && t2 != std::wstring_view::npos) {
                PdfOutlineEntry entry;
                entry.depth = static_cast<uint32_t>(_wtoi(std::wstring(line.substr(2, t1 - 2)).c_str()));
                entry.page = static_cast<uint32_t>(_wtoi(std::wstring(line.substr(t1 + 1, t2 - (t1 + 1))).c_str()));
                entry.page = (std::min)(entry.page, pages_count_ - 1u);
                entry.title = UnescapePdfField(line.substr(t2 + 1));
                if (!entry.title.empty()) pdf_outline_.push_back(std::move(entry));
            }
        } else if (line.rfind(L"P\t", 0) == 0) {
            const size_t t1 = line.find(L'\t', 2);
            if (t1 != std::wstring_view::npos) {
                uint32_t page{};
                if (ParsePdfPage(line.substr(2, t1 - 2), page) && page >= start &&
                    page < pages_count_ && page < kPdfTextPrefixPages &&
                    (!batch || page - start < kPdfTextBatchPages)) {
                    if (pdf_page_text_.size() <= page) pdf_page_text_.resize(static_cast<size_t>(page) + 1);
                    pdf_page_text_[page] = UnescapePdfField(line.substr(t1 + 1));
                    pdf_has_text_ = pdf_has_text_ || pdf_page_text_[page].find_first_not_of(L" \r\n\t\f\v") != std::wstring::npos;
                }
            }
        }
    }
    if (!has_cursor) pdf_prefix_incomplete_ |= legacy_partial || batch;
    pdf_text_prefix_end_ = cursor;
    if (batch && has_cursor && cursor < (std::min)(pages_count_, kPdfTextPrefixPages)) {
        size_t chars = 0;
        for (const auto& page : pdf_page_text_) chars += page.size();
        if (chars < kPdfTextPrefixChars) {
            // Give a new viewport a chance to enqueue work before the next batch.
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
    }
    pdf_text_loaded_ = true;
    UpdateFindMatches();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool QuickPreviewWindow::CanContinuePdfFind() const {
    return native_kind_ == NativeKind::Pages && find_open_ && !find_query_.empty() &&
        pdf_text_loaded_ && !pdf_find_scan_failed_ &&
        pdf_find_scan_end_ > 0 && pdf_find_scan_end_ < pages_count_ &&
        pdf_find_scan_end_ <= kPdfGeometryPageMask && pdf_find_matches_.size() < kPdfFindMaxMatches;
}

void QuickPreviewWindow::AdvancePdfFindScan() {
    if (!pdf_find_scan_active_ || !CanContinuePdfFind()) return;
    const uint32_t start = pdf_find_scan_end_;
    const auto chunk = thumbnails_.FetchStreamChunk(item_.path, item_.attrs, generation_,
        item_.modified, item_.size, kPdfTextContinueToken | start, true);
    if (chunk.status == ThumbnailCache::StreamChunkStatus::Pending) return;
    const auto fail = [&] {
        pdf_find_scan_active_ = false;
        pdf_find_scan_failed_ = true;
        pdf_text_partial_ = true;
    };
    constexpr std::wstring_view header = L"PULSEPDFT\t1\n";
    if (chunk.status != ThumbnailCache::StreamChunkStatus::Ready || !chunk.text ||
        !chunk.text->starts_with(header)) { fail(); return; }

    std::vector<std::pair<uint32_t, std::wstring_view>> pages;
    uint32_t next = 0;
    bool incomplete = false;
    const auto& text = *chunk.text;
    for (size_t pos = header.size(); pos < text.size();) {
        const auto end = text.find(L'\n', pos);
        if (end == std::wstring::npos) { fail(); return; }
        const std::wstring_view line(text.data() + pos, end - pos);
        pos = end + 1;
        if (line.starts_with(L"N\t")) {
            if (next || !ParsePdfPage(line.substr(2), next) || next <= start ||
                next > pages_count_ || next - start > kPdfTextContinuePages) { fail(); return; }
        } else if (line == L"U\t1") {
            incomplete = true;
        } else if (line.starts_with(L"P\t")) {
            const auto tab = line.find(L'\t', 2);
            uint32_t page{};
            if (tab == std::wstring_view::npos || !ParsePdfPage(line.substr(2, tab - 2), page) ||
                page < start || page - start >= kPdfTextContinuePages ||
                (!pages.empty() && page <= pages.back().first)) { fail(); return; }
            pages.emplace_back(page, line.substr(tab + 1));
        }
    }
    if (!next || (!pages.empty() && pages.back().first >= next)) { fail(); return; }
    const size_t previous_hits = pdf_find_matches_.size();
    for (const auto& [page, field] : pages) {
        const auto value = UnescapePdfField(field);
        pdf_find_any_text_ |= value.find_first_not_of(L" \r\n\t\f\v") != std::wstring::npos;
        AppendPdfPageMatches(page, value);
    }
    pdf_find_scan_end_ = next;
    // Complete page coverage does not imply that every page's text was readable.
    pdf_find_incomplete_ |= incomplete;
    pdf_text_partial_ = pdf_find_incomplete_ || next < pages_count_ ||
        pdf_find_matches_.size() >= kPdfFindMaxMatches;
    if (pdf_find_matches_.size() > previous_hits) {
        pdf_find_scan_active_ = false;
        RevealPdfFindMatch(static_cast<uint32_t>(previous_hits));
    } else if (!CanContinuePdfFind()) {
        pdf_find_scan_active_ = false;
        if (!pdf_find_matches_.empty() && !pdf_text_partial_) RevealPdfFindMatch(0);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool QuickPreviewWindow::CopyCurrentPdfPageText() const {
    if (native_kind_ != NativeKind::Pages || !pages_count_) return false;
    const uint32_t page = CurrentPage(ComputePagesLayout());
    if (page >= pdf_page_text_.size() || pdf_page_text_[page].empty()) return false;
    return pulse::ops::WriteClipboardText(pdf_page_text_[page]);
}

QuickPreviewWindow::PagesLayout QuickPreviewWindow::ComputePagesLayout() const {
    PagesLayout layout;
    const D2D1_RECT_F content = ContentRect();
    layout.view = content;
    const float width = content.right - content.left;
    if (pages_strip_ && (pages_count_ > 1 || !pdf_outline_.empty()) && width >= kStripMinWindow * scale_) {
        const float strip_w = (pdf_outline_mode_ && !pdf_outline_.empty() ? kOutlineStripWidth : kStripWidth) * scale_;
        layout.strip = D2D1::RectF(content.left, content.top,
                                   content.left + strip_w, content.bottom);
        layout.view.left = layout.strip.right;
    }
    layout.margin = (embedded_ ? 6.0f : kPageMargin) * scale_;
    layout.gap = kPageGap * scale_;
    float fit = (std::max)(40.0f * scale_,
                           layout.view.right - layout.view.left - layout.margin * 2.0f);
    // Preserve the single-page preview's whole-page fit, including with Find open.
    if (pages_count_ == 1) {
        const float available = (std::max)(40.0f * scale_,
            layout.view.bottom - layout.view.top - layout.margin * 2.0f);
        fit = (std::min)(fit, available / PageAspect(0));
    }
    layout.page_w = fit * pages_zoom_;
    return layout;
}

float QuickPreviewWindow::PageAspect(uint32_t page) const noexcept {
    if (page < page_aspect_.size() && page_aspect_[page] > 0.0f) return page_aspect_[page];
    if (!page_aspect_.empty() && page_aspect_[0] > 0.0f) return page_aspect_[0];
    return kDefaultAspect;
}

float QuickPreviewWindow::PageTop(const PagesLayout& layout, uint32_t page) const {
    float top = layout.margin;
    for (uint32_t i = 0; i < page && i < pages_count_; ++i)
        top += layout.page_w * PageAspect(i) + layout.gap;
    return top;
}

float QuickPreviewWindow::PagesDocHeight(const PagesLayout& layout) const {
    return PageTop(layout, pages_count_) - layout.gap + layout.margin;
}

uint32_t QuickPreviewWindow::CurrentPage(const PagesLayout& layout) const {
    const float probe = pages_scroll_ + (layout.view.bottom - layout.view.top) * 0.35f;
    float top = layout.margin;
    for (uint32_t i = 0; i < pages_count_; ++i) {
        const float bottom = top + layout.page_w * PageAspect(i);
        if (probe < bottom + layout.gap * 0.5f) return i;
        top = bottom + layout.gap;
    }
    return pages_count_ ? pages_count_ - 1 : 0;
}

void QuickPreviewWindow::ClampPages(const PagesLayout& layout) {
    const float view_w = layout.view.right - layout.view.left;
    const float view_h = layout.view.bottom - layout.view.top;
    const float max_scroll = (std::max)(0.0f, PagesDocHeight(layout) - view_h);
    const float max_pan = (std::max)(0.0f, layout.page_w + layout.margin * 2.0f - view_w);
    pages_scroll_ = std::clamp(pages_scroll_, 0.0f, max_scroll);
    pages_pan_x_ = std::clamp(pages_pan_x_, 0.0f, max_pan);
}

void QuickPreviewWindow::ScrollToPage(uint32_t page) {
    if (!pages_count_) return;
    page = (std::min)(page, pages_count_ - 1);
    const PagesLayout layout = ComputePagesLayout();
    pages_scroll_ = PageTop(layout, page) - layout.margin;
    ClampPages(layout);
}

void QuickPreviewWindow::ZoomPages(float cursor_x, float cursor_y, float factor) {
    const PagesLayout before = ComputePagesLayout();
    const float old_zoom = pages_zoom_;
    float next = std::clamp(old_zoom * factor, kMinZoom, kMaxZoom);
    if (std::fabs(next - 1.0f) < 0.03f) next = 1.0f;
    if (next == old_zoom) return;
    const float ratio = next / old_zoom;
    // Keep the document point under the cursor in place. Page heights scale
    // with the zoom; margins and gaps do not, which is close enough here.
    const float local_y = cursor_y - before.view.top;
    const float local_x = cursor_x - before.view.left;
    const float doc_y = pages_scroll_ + local_y;
    const float doc_x = pages_pan_x_ + local_x;
    pages_zoom_ = next;
    pages_scroll_ = (doc_y - before.margin) * ratio + before.margin - local_y;
    pages_pan_x_ = (doc_x - before.margin) * ratio + before.margin - local_x;
    ClampPages(ComputePagesLayout());
}

void QuickPreviewWindow::TogglePagesFit() {
    const PagesLayout layout = ComputePagesLayout();
    const uint32_t page = CurrentPage(layout);
    if (pages_zoom_ != 1.0f) {
        pages_zoom_ = 1.0f;
    } else if (pages_count_ == 1) {
        const float width = layout.view.right - layout.view.left - layout.margin * 2.0f;
        if (width <= layout.page_w + 0.5f) return;
        pages_zoom_ = std::clamp(width / layout.page_w, 1.0f, kMaxZoom);
    } else {
        // Fit page: the whole current page fits the view height.
        const float view_h = layout.view.bottom - layout.view.top - layout.margin * 2.0f;
        const float fit_w = layout.page_w;  // zoom is 1 here
        const float page_h = fit_w * PageAspect(page);
        if (page_h <= view_h + 0.5f) return;  // already fully visible
        pages_zoom_ = std::clamp(view_h / page_h, kMinZoom, 1.0f);
    }
    pages_pan_x_ = 0.0f;
    ScrollToPage(page);
}

bool QuickPreviewWindow::PagesWheel(POINT client, float steps, bool ctrl, bool shift) {
    if (native_kind_ != NativeKind::Pages) return false;
    pending_search_reveal_ = false;
    const PagesLayout layout = ComputePagesLayout();
    if (layout.strip.right > layout.strip.left && Inside(layout.strip, client) && !ctrl) {
        pages_strip_scroll_ -= steps * kWheelStep * scale_;  // clamped while drawing
        return true;
    }
    if (ctrl) {
        ZoomPages(static_cast<float>(client.x), static_cast<float>(client.y),
                  std::pow(1.15f, steps));
        return true;
    }
    if (shift) pages_pan_x_ -= steps * kWheelStep * scale_;
    else pages_scroll_ -= steps * kWheelStep * scale_;
    ClampPages(layout);
    return true;
}

QuickPreviewWindow::OverlayScrollbar QuickPreviewWindow::PagesScrollbar() const {
    OverlayScrollbar bar;
    if (native_kind_ != NativeKind::Pages || !pages_count_) return bar;
    const PagesLayout layout = ComputePagesLayout();
    const float view_h = layout.view.bottom - layout.view.top;
    const float doc_h = PagesDocHeight(layout);
    if (view_h <= 0.0f || doc_h <= view_h + 1.0f) return bar;
    const float track_top = layout.view.top + 4.0f * scale_;
    const float track_h = (std::max)(0.0f, view_h - 8.0f * scale_);
    const float thumb_h = (std::min)(track_h, (std::max)(24.0f * scale_, track_h * view_h / doc_h));
    bar.maximum = doc_h - view_h;
    bar.travel = track_h - thumb_h;
    const float y = track_top + bar.travel * std::clamp(pages_scroll_ / bar.maximum, 0.0f, 1.0f);
    // Keep the painted thumb clear of Quick Look's outer 3 DIP resize edge.
    bar.thumb = D2D1::RectF(layout.view.right - 9.0f * scale_, y,
                            layout.view.right - 5.0f * scale_, y + thumb_h);
    bar.hit = D2D1::RectF((std::max)(layout.view.left, layout.view.right - 14.0f * scale_),
                          track_top, layout.view.right, track_top + track_h);
    return bar;
}

bool QuickPreviewWindow::OverPagesScrollbar(float x, float y) const {
    const auto bar = PagesScrollbar();
    return bar.maximum > 0.0f && x >= bar.hit.left && x < bar.hit.right &&
        y >= bar.hit.top && y < bar.hit.bottom;
}

bool QuickPreviewWindow::PagesScrollbarMouseDown(float x, float y) {
    pages_scrollbar_drag_ = false;
    const auto bar = PagesScrollbar();
    if (bar.maximum <= 0.0f || x < bar.hit.left || x >= bar.hit.right ||
        y < bar.hit.top || y >= bar.hit.bottom)
        return false;
    if (y >= bar.thumb.top && y < bar.thumb.bottom && bar.travel > 0.0f) {
        pages_scrollbar_drag_ = true;
        pages_scrollbar_press_ = y;
        pages_scrollbar_start_ = pages_scroll_;
        SetCapture(hwnd_);
    } else {
        const PagesLayout layout = ComputePagesLayout();
        const float view_h = layout.view.bottom - layout.view.top;
        pages_scroll_ += (y < bar.thumb.top ? -1.0f : 1.0f) * view_h * 0.9f;
        ClampPages(layout);
    }
    return true;
}

bool QuickPreviewWindow::PagesScrollbarMouseMove(float y) {
    if (!pages_scrollbar_drag_) return false;
    const auto bar = PagesScrollbar();
    if (bar.travel <= 0.0f) { pages_scrollbar_drag_ = false; return false; }
    const float before = pages_scroll_;
    pages_scroll_ = pages_scrollbar_start_ + (y - pages_scrollbar_press_) * bar.maximum / bar.travel;
    ClampPages(ComputePagesLayout());
    return pages_scroll_ != before;
}

bool QuickPreviewWindow::PagesScrollbarHover(float x, float y) {
    const bool over = native_kind_ == NativeKind::Pages && OverPagesScrollbar(x, y);
    if (over == pages_scrollbar_hover_) return false;
    pages_scrollbar_hover_ = over;
    return true;
}

bool QuickPreviewWindow::PagesMouseDown(POINT client) {
    if (native_kind_ != NativeKind::Pages) return false;
    if (PagesScrollbarMouseDown(static_cast<float>(client.x), static_cast<float>(client.y))) {
        panning_ = false;
        return true;
    }
    const PagesLayout layout = ComputePagesLayout();
    if (layout.strip.right > layout.strip.left && Inside(layout.strip, client)) {
        const float tab_h = !pdf_outline_.empty() ? kOutlineTabHeight * scale_ : 0.0f;
        if (tab_h > 0.0f && client.y < layout.strip.top + tab_h) {
            const float mid_x = (layout.strip.left + layout.strip.right) * 0.5f;
            const bool want_outline = static_cast<float>(client.x) >= mid_x;
            if (want_outline != pdf_outline_mode_) {
                pdf_outline_mode_ = want_outline;
                pages_strip_scroll_ = 0.0f;
            }
            return true;
        }
        const float body_top = layout.strip.top + tab_h;
        if (pdf_outline_mode_ && !pdf_outline_.empty()) {
            const float row_h = kOutlineRowHeight * scale_;
            const float pad = 6.0f * scale_;
            const float local_y = static_cast<float>(client.y) - (body_top + pad - pages_strip_scroll_);
            if (local_y >= 0.0f) {
                const size_t idx = static_cast<size_t>(local_y / row_h);
                if (idx < pdf_outline_.size()) ScrollToPage(pdf_outline_[idx].page);
            }
            return true;
        }
        const float pad = kStripPad * scale_;
        const float thumb_w = (layout.strip.right - layout.strip.left) - pad * 2.0f;
        float y = body_top + pad - pages_strip_scroll_;
        for (uint32_t i = 0; i < pages_count_; ++i) {
            const float h = thumb_w * PageAspect(i) + kStripLabel * scale_;
            if (client.y >= y && client.y < y + h) {
                ScrollToPage(i);
                break;
            }
            y += h + kStripGap * scale_;
            if (y > layout.strip.bottom) break;
        }
        return true;
    }
    if (Inside(layout.view, client)) {
        SetCapture(hwnd_);
        panning_ = true;
        pan_anchor_ = client;
        pan_start_x_ = pages_pan_x_;
        pan_start_y_ = pages_scroll_;
    }
    return true;
}

bool QuickPreviewWindow::PagesKey(WPARAM key) {
    if (native_kind_ != NativeKind::Pages || !pages_count_) return false;
    const PagesLayout layout = ComputePagesLayout();
    const uint32_t page = CurrentPage(layout);
    switch (key) {
    case VK_PRIOR: {
        // First to the top of a partly scrolled page, then to the previous one.
        const float top = PageTop(layout, page) - layout.margin;
        ScrollToPage(pages_scroll_ > top + 2.0f ? page : (page ? page - 1 : 0));
        return true;
    }
    case VK_NEXT:
        ScrollToPage(page + 1);
        return true;
    case VK_HOME:
        ScrollToPage(0);
        return true;
    case VK_END:
        ScrollToPage(pages_count_ - 1);
        return true;
    case '1': case VK_NUMPAD1:
        pages_zoom_ = 1.0f;
        pages_pan_x_ = 0.0f;
        ScrollToPage(page);
        return true;
    case '2': case VK_NUMPAD2:
        if (pages_zoom_ != 1.0f) {
            pages_zoom_ = 1.0f;
            ScrollToPage(page);
        }
        TogglePagesFit();
        return true;
    default:
        return false;
    }
}

bool QuickPreviewWindow::DrawPdfFindHighlights(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect,
                                                  uint32_t page, ID2D1SolidColorBrush* accent) {
    if (page > kPdfGeometryPageMask || !accent ||
        pdf_find_index_ >= pdf_find_matches_.size() || find_query_.empty()) return false;
    const auto& match = pdf_find_matches_[pdf_find_index_];
    if (match.offset >= kPdfGeometryMaxChars ||
        find_query_.size() > kPdfGeometryMaxChars - match.offset) return false;
    if (pdf_geometry_page_ != page) {
        const auto chunk = thumbnails_.FetchStreamChunk(
            item_.path, item_.attrs, generation_, item_.modified, item_.size, kPdfGeometryToken | page);
        if (chunk.status == ThumbnailCache::StreamChunkStatus::Pending) return false;
        pdf_geometry_page_ = page;
        pdf_geometry_.clear();
        constexpr std::wstring_view header = L"PULSEPDFG\t1\n";
        if (chunk.status != ThumbnailCache::StreamChunkStatus::Ready ||
            !chunk.text || !chunk.text->starts_with(header)) return false;
        const auto& text = *chunk.text;
        for (size_t pos = header.size(); pos < text.size() && pdf_geometry_.size() < kPdfGeometryMaxChars;) {
            const auto end = text.find(L'\n', pos);
            if (end == std::wstring::npos || end - pos >= 80) break;
            unsigned offset{};
            int left{}, top{}, right{}, bottom{}, consumed{};
            if (swscanf_s(text.c_str() + pos, L"%u\t%d\t%d\t%d\t%d%n",
                          &offset, &left, &top, &right, &bottom, &consumed) != 5 ||
                consumed < 0 || static_cast<size_t>(consumed) != end - pos || offset >= kPdfGeometryMaxChars ||
                (!pdf_geometry_.empty() && offset <= pdf_geometry_.back().offset) ||
                left < 0 || top < 0 || right > kPdfGeometryUnits || bottom > kPdfGeometryUnits ||
                right <= left || bottom <= top) {
                pdf_geometry_.clear();
                return false;
            }
            const auto f = [](int units) { return static_cast<float>(units) / kPdfGeometryUnits; };
            pdf_geometry_.push_back({offset, D2D1::RectF(f(left), f(top), f(right), f(bottom))});
            pos = end + 1;
        }
    }
    const uint32_t end = match.offset + static_cast<uint32_t>(find_query_.size());
    auto pos = std::lower_bound(pdf_geometry_.begin(), pdf_geometry_.end(), match.offset,
                                [](const PdfCharBox& b, uint32_t index) { return b.offset < index; });
    std::vector<D2D1_RECT_F> spans;
    for (uint32_t index = match.offset; index < end; ++index) {
        const wchar_t c = find_query_[index - match.offset];
        if (c <= L' ' || std::iswspace(c)) continue;
        while (pos != pdf_geometry_.end() && pos->offset < index) ++pos;
        if (pos == pdf_geometry_.end() || pos->offset != index) return false;
        const auto box = pos->rect;
        if (!spans.empty()) {
            auto& previous = spans.back();
            const float overlap = (std::min)(box.bottom, previous.bottom) - (std::max)(box.top, previous.top);
            if (overlap > 0.6f * (std::min)(box.bottom - box.top, previous.bottom - previous.top) &&
                box.left <= previous.right + 0.006f && previous.left <= box.right + 0.006f) {
                previous.left = (std::min)(previous.left, box.left);
                previous.top = (std::min)(previous.top, box.top);
                previous.right = (std::max)(previous.right, box.right);
                previous.bottom = (std::max)(previous.bottom, box.bottom);
                continue;
            }
        }
        spans.push_back(box);
    }
    if (spans.empty()) return false;
    if (pending_search_reveal_) {
        pending_search_reveal_ = false;
        const auto layout = ComputePagesLayout();
        const float y = rect.top + spans.front().top * (rect.bottom - rect.top);
        const float h = (spans.front().bottom - spans.front().top) * (rect.bottom - rect.top);
        const float inset = 12.0f * scale_;
        if (y < layout.view.top + inset || y + h > layout.view.bottom - inset) {
            pages_scroll_ += y - layout.view.top - inset;
            ClampPages(layout);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
    const auto original_color = accent->GetColor();
    for (const auto& box : spans) {
        const auto target = D2D1::RectF(rect.left + box.left * (rect.right - rect.left),
                                       rect.top + box.top * (rect.bottom - rect.top),
                                       rect.left + box.right * (rect.right - rect.left),
                                       rect.top + box.bottom * (rect.bottom - rect.top));
        auto fill = original_color;
        fill.a = 0.24f;
        accent->SetColor(fill);
        dc->FillRectangle(target, accent);
        accent->SetColor(original_color);
        dc->DrawRectangle(target, accent, scale_);
    }
    return true;
}

void QuickPreviewWindow::DrawPages(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* secondary_brush) {
    displayed_page_ = UINT32_MAX;
    displayed_page_w_ = displayed_page_h_ = 0;
    if (!dc || !pages_count_) return;
    EnsurePdfTextIndex();
    AdvancePdfFindScan();
    if (page_aspect_.size() != pages_count_) page_aspect_.resize(pages_count_, 0.0f);
    const PagesLayout layout = ComputePagesLayout();
    ClampPages(layout);
    const float view_w = layout.view.right - layout.view.left;
    const float view_h = layout.view.bottom - layout.view.top;
    const uint32_t current = CurrentPage(layout);

    ComPtr<ID2D1SolidColorBrush> paper, shadow, accent, fill;
    dc->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), &paper);
    dc->CreateSolidColorBrush(D2D1::ColorF(0x000000, dark_ ? 0.45f : 0.16f), &shadow);
    dc->CreateSolidColorBrush(dark_ ? D2D1::ColorF(0x60CDFF) : D2D1::ColorF(0x005FB8), &accent);
    dc->CreateSolidColorBrush(dark_ ? D2D1::ColorF(0x0F0F0F) : D2D1::ColorF(0xE6E6E6), &fill);
    if (!paper.get() || !shadow.get() || !accent.get() || !fill.get()) return;

    const bool pdf = pdf_preview::Supports(item_.path);
    if (pdf) thumbnails_.AdvanceFrame(hwnd_);
    std::vector<ThumbnailCache::PageRaster> wanted;
    // The same host owns body, strip, tiles, text and highlights. Retain
    // stream tokens along with the visible rasters when dropping old work.
    if (!pdf_text_loaded_ && !pdf_text_failed_)
        wanted.emplace_back(PdfIndexToken(pages_count_, pdf_text_prefix_end_), 1024u);
    if (pdf_find_scan_active_) wanted.emplace_back(kPdfTextContinueToken | pdf_find_scan_end_, 1024u);
    if (pdf_find_index_ < pdf_find_matches_.size())
        wanted.emplace_back(kPdfGeometryToken | pdf_find_matches_[pdf_find_index_].page, 1024u);
    auto draw_page = [&](uint32_t page, const D2D1_RECT_F& rect, uint32_t pixels, bool current_body) {
        wanted.emplace_back(page, pixels);
        uint32_t w, h, source_w, source_h;
        const auto result = thumbnails_.DrawDocumentPage(dc, rect, item_.path, item_.attrs, pixels,
            generation_, item_.modified, item_.size, page, current_body, w, h, source_w, source_h);
        if (result == PreviewDrawResult::Bitmap) {
            if (source_w && source_h)
                page_aspect_[page] = static_cast<float>(source_h) / static_cast<float>(source_w);
            if (current_body) {
                displayed_page_ = page;
                displayed_page_w_ = w;
                displayed_page_h_ = h;
            }
        }
        return result;
    };

    // --- Pages: visible ones plus a prefetch band above and below. ---
    struct Slot { uint32_t page; D2D1_RECT_F rect; float distance; };
    std::vector<Slot> slots;
    const float x0 = layout.page_w + layout.margin * 2.0f <= view_w
        ? layout.view.left + (view_w - layout.page_w) * 0.5f
        : layout.view.left + layout.margin - pages_pan_x_;
    const float band_top = pages_scroll_ - view_h * 0.6f;
    const float band_bottom = pages_scroll_ + view_h * 1.6f;
    const float center = pages_scroll_ + view_h * 0.5f;
    float top = layout.margin;
    for (uint32_t i = 0; i < pages_count_ && top < band_bottom; ++i) {
        const float h = layout.page_w * PageAspect(i);
        if (top + h >= band_top) {
            const float y = layout.view.top + top - pages_scroll_;
            slots.push_back({i, D2D1::RectF(x0, y, x0 + layout.page_w, y + h),
                             std::fabs(top + h * 0.5f - center)});
        }
        top += h + layout.gap;
    }
    // Submit the actual current page before neighbors or any strip work.
    std::sort(slots.begin(), slots.end(),
              [current](const Slot& a, const Slot& b) {
                  if ((a.page == current) != (b.page == current)) return a.page == current;
                  return a.distance < b.distance;
              });
    dc->PushAxisAlignedClip(layout.view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    IDWriteTextFormat* text_format = compositor_.TextFormat();
    for (const Slot& slot : slots) {
        const D2D1_RECT_F& rect = slot.rect;
        const float s = 2.0f * scale_;
        dc->FillRectangle(D2D1::RectF(rect.left - s * 0.5f, rect.top, rect.right + s * 0.5f,
                                      rect.bottom + s), shadow.get());
        dc->FillRectangle(rect, paper.get());
        const float edge = (std::max)(rect.right - rect.left, rect.bottom - rect.top);
        // Render visible detail up to the native transport limit. Keep the
        // smaller prefetch budget for pages still outside the viewport.
        const bool visible = rect.bottom > layout.view.top && rect.top < layout.view.bottom;
        uint32_t pixels = (std::min)(visible ? ipc::kPreviewMaxPixelSize : kMaxPrefetchPixels,
            ipc::BucketPreviewPixelSize(static_cast<uint32_t>((std::max)(1.0f, edge))));
        // Refine a settled single sheet in the existing preview timer. Keep
        // the opening image visible and reuse the parsed page while it is hot.
        // Explicit zoom never waits for this opportunistic upgrade.
        if (pdf && !embedded_ && pages_count_ == 1 && visible) {
            if (pages_zoom_ == 1.0f && edge >= 1024.0f && item_.size <= (4ull << 20) &&
                pixels < ipc::kPreviewMaxPixelSize) {
                const auto now = GetTickCount64();
                if (!refine_due_ && issued_pixels_ < ipc::kPreviewMaxPixelSize) refine_due_ = now + 160;
                if (issued_pixels_ >= ipc::kPreviewMaxPixelSize || now >= refine_due_) {
                    pixels = issued_pixels_ = ipc::kPreviewMaxPixelSize;
                    refine_due_ = 0;
                }
            } else {
                refine_due_ = 0;
            }
        }
        const auto result = draw_page(slot.page, rect, pixels, slot.page == current);
        if (result == PreviewDrawResult::Bitmap && pdf && visible && edge > ipc::kPreviewMaxPixelSize) {
            pdf_preview::DrawDetail(thumbnails_, wanted, dc, rect, layout.view, item_.path, item_.attrs,
                                    generation_, item_.modified, item_.size, slot.page);
        }
        if (result != PreviewDrawResult::Bitmap && text_format) {
            wchar_t label[16];
            swprintf_s(label, L"%u", slot.page + 1);
            text_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            text_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ComPtr<ID2D1SolidColorBrush> grey;
            dc->CreateSolidColorBrush(D2D1::ColorF(0x9A9A9A), &grey);
            if (grey.get())
                dc->DrawTextW(label, static_cast<UINT32>(wcslen(label)), text_format, rect,
                              grey.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            text_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            text_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (find_open_ && !pdf_find_matches_.empty()) {
            if (pdf_find_index_ < pdf_find_matches_.size() && pdf_find_matches_[pdf_find_index_].page == slot.page &&
                DrawPdfFindHighlights(dc, rect, slot.page, accent.get()))
                continue;
            const bool active_match = pdf_find_index_ < pdf_find_matches_.size() &&
                pdf_find_matches_[pdf_find_index_].page == slot.page;
            const bool any_match = active_match || std::any_of(pdf_find_matches_.begin(), pdf_find_matches_.end(),
                [&](const PdfTextMatch& m) { return m.page == slot.page; });
            if (any_match) {
                ComPtr<ID2D1SolidColorBrush> match_border;
                D2D1_COLOR_F mc = accent.get()->GetColor();
                mc.a = active_match ? 0.92f : 0.45f;
                dc->CreateSolidColorBrush(mc, &match_border);
                if (match_border.get()) {
                    const float stroke = (active_match ? 2.5f : 1.5f) * scale_;
                    dc->DrawRectangle(rect, match_border.get(), stroke);
                }
            }
        }
    }

    // --- Scroll indicator (draggable thumb). ---
    const auto scrollbar = PagesScrollbar();
    if (scrollbar.maximum > 0.0f) {
        const float alpha = pages_scrollbar_drag_ ? 0.50f
                          : pages_scrollbar_hover_ ? 0.42f
                          : (dark_ ? 0.35f : 0.30f);
        ComPtr<ID2D1SolidColorBrush> bar;
        dc->CreateSolidColorBrush(dark_ ? D2D1::ColorF(0xFFFFFF, alpha)
                                        : D2D1::ColorF(0x000000, alpha), &bar);
        if (bar.get())
            dc->FillRoundedRectangle(D2D1::RoundedRect(scrollbar.thumb, 2.0f * scale_, 2.0f * scale_), bar.get());
    }

    // --- Page and zoom live in the footer. ---
    {
        std::vector<std::wstring> parts;
        std::wstring ext;
        if (const size_t dot = item_.name.find_last_of(L'.'); dot != std::wstring::npos && dot + 1 < item_.name.size()) {
            ext = item_.name.substr(dot + 1);
            for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towupper(c));
        }
        if (!ext.empty()) parts.push_back(std::move(ext));
        wchar_t label[96];
        swprintf_s(label, pulse::l10n::Get(pulse::l10n::StringId::PreviewPageOf).c_str(), current + 1, pages_count_);
        parts.push_back(label);
        if (item_.size) parts.push_back(pulse::format::ByteSize(item_.size, true));
        SetFooterParts(std::move(parts));
        if (find_open_ && pdf_text_partial_ && !pdf_find_matches_.empty())
            footer_hint_ = pulse::l10n::Get(CanContinuePdfFind()
                ? pulse::l10n::StringId::PreviewPdfFindContinueHint : pulse::l10n::StringId::PreviewPdfFindPartial);
        std::wstring zoom;
        if (pages_zoom_ == 1.0f) {
            zoom = pulse::l10n::Get(pulse::l10n::StringId::PreviewFit).c_str();
        } else {
            wchar_t percent[16];
            swprintf_s(percent, L"%d%%", static_cast<int>(std::lround(pages_zoom_ * 100.0f)));
            zoom = percent;
        }
        AddFooterControl(kFooterZoomOut, L"\x2212");
        AddFooterControl(kFooterZoom, std::move(zoom));
        AddFooterControl(kFooterZoomIn, L"+");
    }
    dc->PopAxisAlignedClip();

    // Strip thumbnails (and PDF bookmark outline tab) never compete with the current page.
    if (layout.strip.right > layout.strip.left) {
        dc->FillRectangle(layout.strip, fill.get());
        const float tab_h = !pdf_outline_.empty() ? kOutlineTabHeight * scale_ : 0.0f;
        const D2D1_RECT_F body = D2D1::RectF(layout.strip.left, layout.strip.top + tab_h,
                                             layout.strip.right, layout.strip.bottom);
        IDWriteTextFormat* small_format = compositor_.SmallFormat();
        if (tab_h > 0.0f && small_format) {
            const float mid_x = (layout.strip.left + layout.strip.right) * 0.5f;
            const D2D1_RECT_F pages_tab = D2D1::RectF(layout.strip.left, layout.strip.top, mid_x, body.top);
            const D2D1_RECT_F outline_tab = D2D1::RectF(mid_x, layout.strip.top, layout.strip.right, body.top);
            ComPtr<ID2D1SolidColorBrush> divider, ink;
            dc->CreateSolidColorBrush(D2D1::ColorF(dark_ ? 0xFFFFFF : 0x000000, 0.12f), &divider);
            dc->CreateSolidColorBrush(dark_ ? D2D1::ColorF(0xF3F3F3) : D2D1::ColorF(0x1B1B1B), &ink);
            small_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            small_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const bool zh = pulse::l10n::IsChinese();
            const std::wstring pages_label = zh ? std::wstring(pulse::l10n::Cn(L"\x9875\x9762")) : L"Pages";
            const std::wstring outline_label = zh ? std::wstring(pulse::l10n::Cn(L"\x76EE\x5F55")) : L"Outline";
            dc->DrawTextW(pages_label.data(), static_cast<UINT32>(pages_label.size()), small_format,
                          pages_tab, !pdf_outline_mode_ ? accent.get() : secondary_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            dc->DrawTextW(outline_label.data(), static_cast<UINT32>(outline_label.size()), small_format,
                          outline_tab, pdf_outline_mode_ ? accent.get() : secondary_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            const D2D1_RECT_F& active_tab = pdf_outline_mode_ ? outline_tab : pages_tab;
            dc->FillRectangle(D2D1::RectF(active_tab.left + 8.0f * scale_, active_tab.bottom - 2.0f * scale_,
                                          active_tab.right - 8.0f * scale_, active_tab.bottom), accent.get());
            if (divider.get()) {
                dc->FillRectangle(D2D1::RectF(layout.strip.left, body.top - 1.0f,
                                              layout.strip.right, body.top), divider.get());
            }
        }
        const float strip_h = body.bottom - body.top;
        if (pdf_outline_mode_ && !pdf_outline_.empty()) {
            const float pad = 6.0f * scale_;
            const float row_h = kOutlineRowHeight * scale_;
            const float total = pad * 2.0f + row_h * static_cast<float>(pdf_outline_.size());
            pages_strip_scroll_ = std::clamp(pages_strip_scroll_, 0.0f, (std::max)(0.0f, total - strip_h));
            dc->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            ComPtr<ID2D1SolidColorBrush> active_bg, primary_ink;
            dc->CreateSolidColorBrush(D2D1::ColorF(accent.get()->GetColor().r,
                accent.get()->GetColor().g, accent.get()->GetColor().b, 0.14f), &active_bg);
            dc->CreateSolidColorBrush(dark_ ? D2D1::ColorF(0xEDEDED) : D2D1::ColorF(0x1E1E1E), &primary_ink);
            float y = body.top + pad - pages_strip_scroll_;
            for (size_t i = 0; i < pdf_outline_.size() && y < body.bottom; ++i) {
                if (y + row_h >= body.top) {
                    const auto& item = pdf_outline_[i];
                    const bool is_cur = item.page == current;
                    const D2D1_RECT_F row_rect = D2D1::RectF(body.left + 4.0f * scale_, y,
                                                              body.right - 4.0f * scale_, y + row_h);
                    if (is_cur && active_bg.get())
                        dc->FillRoundedRectangle(D2D1::RoundedRect(row_rect, 4.0f * scale_, 4.0f * scale_), active_bg.get());
                    if (small_format) {
                        const float indent = (8.0f + static_cast<float>((std::min)(item.depth, 4u)) * 10.0f) * scale_;
                        const float page_col = 28.0f * scale_;
                        small_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        small_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        small_format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                        dc->DrawTextW(item.title.data(), static_cast<UINT32>(item.title.size()), small_format,
                                      D2D1::RectF(row_rect.left + indent, row_rect.top,
                                                  row_rect.right - page_col, row_rect.bottom),
                                      is_cur ? accent.get() : (primary_ink.get() ? primary_ink.get() : secondary_brush),
                                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
                        wchar_t pg[16];
                        swprintf_s(pg, L"%u", item.page + 1);
                        small_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                        dc->DrawTextW(pg, static_cast<UINT32>(wcslen(pg)), small_format,
                                      D2D1::RectF(row_rect.right - page_col, row_rect.top,
                                                  row_rect.right - 6.0f * scale_, row_rect.bottom),
                                      secondary_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                        small_format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                    }
                }
                y += row_h;
            }
            if (small_format) {
                small_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                small_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }
            dc->PopAxisAlignedClip();
        } else {
            const float pad = kStripPad * scale_;
            const float thumb_w = (layout.strip.right - layout.strip.left) - pad * 2.0f;
            const float label_h = kStripLabel * scale_;
            const float step_gap = kStripGap * scale_;
            float total = pad;
            float current_top = 0.0f, current_bottom = 0.0f;
            for (uint32_t i = 0; i < pages_count_; ++i) {
                const float h = thumb_w * PageAspect(i) + label_h;
                if (i == current) { current_top = total; current_bottom = total + h; }
                total += h + step_gap;
            }
            total += pad - step_gap;
            if (current != pages_follow_) {
                pages_follow_ = current;
                if (current_top - pad < pages_strip_scroll_)
                    pages_strip_scroll_ = current_top - pad;
                else if (current_bottom + pad > pages_strip_scroll_ + strip_h)
                    pages_strip_scroll_ = current_bottom + pad - strip_h;
            }
            pages_strip_scroll_ = std::clamp(pages_strip_scroll_, 0.0f, (std::max)(0.0f, total - strip_h));
            dc->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            if (small_format) {
                small_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                small_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
            float y = body.top + pad - pages_strip_scroll_;
            for (uint32_t i = 0; i < pages_count_ && y < body.bottom; ++i) {
                const float h = thumb_w * PageAspect(i);
                if (y + h + label_h >= body.top) {
                    const D2D1_RECT_F rect = D2D1::RectF(layout.strip.left + pad, y,
                                                         layout.strip.left + pad + thumb_w, y + h);
                    dc->FillRectangle(rect, paper.get());
                    draw_page(i, rect, kThumbPixels, false);
                    if (i == current) {
                        const float o = 2.5f * scale_;
                        dc->DrawRectangle(D2D1::RectF(rect.left - o, rect.top - o,
                                                      rect.right + o, rect.bottom + o),
                                          accent.get(), 2.0f * scale_);
                    }
                    if (small_format) {
                        wchar_t label[16];
                        swprintf_s(label, L"%u", i + 1);
                        dc->DrawTextW(label, static_cast<UINT32>(wcslen(label)), small_format,
                            D2D1::RectF(rect.left, rect.bottom, rect.right, rect.bottom + label_h),
                            i == current ? accent.get() : secondary_brush);
                    }
                }
                y += h + label_h + step_gap;
            }
            if (small_format) {
                small_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                small_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            }
            dc->PopAxisAlignedClip();
        }
    }
    thumbnails_.RetainDocumentPageRequests(wanted);
    if (pdf) thumbnails_.EndInterestFrame();
}

}  // namespace pulse::ui
