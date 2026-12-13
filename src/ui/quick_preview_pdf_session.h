#pragma once

#include "thumbnail_cache.h"
#include "../common/pdf_tile.h"
#include "../common/preview_extensions.h"
#include <commctrl.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace pulse::ui {

// The window's primary preview host keeps the opening page and even pages.
// Each extra cache starts its own isolated host lazily. Alternate pages keep
// their owner when a prefetched neighbor becomes the current page.
class PdfPreviewSession {
public:
    static bool Supports(std::wstring_view path) {
        for (const auto ext : preview::formats::kPdfRaster) {
            if (path.size() < ext.size()) continue;
            const auto suffix = path.substr(path.size() - ext.size());
            const auto length = static_cast<int>(ext.size());
            if (CompareStringOrdinal(suffix.data(), length, ext.data(), length, TRUE) == CSTR_EQUAL) return true;
        }
        return false;
    }

    static PdfPreviewSession* Get(HWND window, bool create = true) {
        if (!window) return nullptr;
        DWORD_PTR data = 0;
        if (GetWindowSubclass(window, WindowProc, kId, &data))
            return reinterpret_cast<PdfPreviewSession*>(data);
        if (!create) return nullptr;
        auto session = std::make_unique<PdfPreviewSession>();
        session->window_ = window;
        if (!SetWindowSubclass(window, WindowProc, kId, reinterpret_cast<DWORD_PTR>(session.get())))
            return nullptr;
        return session.release();
    }

    void Clear() {
        KillTimer(window_, TimerId());
        for (auto* lane : {&neighbor_, &tiles_, &text_}) {
            if (!*lane) continue;
            (*lane)->Evict();
            (*lane)->SetDeviceContext(nullptr);
        }
    }

    // A one-page drawing benefits from parsed-page reuse for text. A longer
    // index may walk hundreds of pages, so keep it off both raster queues.
    static ThumbnailCache& Text(HWND window, uint32_t pages, std::wstring_view path, ThumbnailCache& primary) {
        if (pages > 1 && Supports(path)) {
            if (auto session = Get(window)) return session->Lane(session->text_, 16);
        }
        return primary;
    }

    void Begin(ID2D1DeviceContext* dc) {
        for (auto* lane : {&neighbor_, &tiles_, &text_}) {
            if (!*lane) continue;
            (*lane)->BeginFrame();
            if (lane != &text_) (*lane)->SetDeviceContext(dc);
        }
        neighbor_wanted_.clear();
        tile_wanted_.clear();
    }

    ThumbnailCache& Neighbor(ID2D1DeviceContext* dc, uint32_t page, uint32_t edge) {
        neighbor_wanted_.emplace_back(page, edge);
        return Lane(neighbor_, 160, dc);
    }

    void End() {
        if (neighbor_) neighbor_->RetainDocumentPageRequests(neighbor_wanted_);
        if (tiles_) tiles_->RetainDocumentPageRequests(tile_wanted_);
        uint64_t deadline = 0;
        for (const auto* lane : {&neighbor_, &tiles_, &text_}) {
            if (!*lane) continue;
            const auto retry = (*lane)->TakeRetryDeadline();
            if (retry && (!deadline || retry < deadline)) deadline = retry;
        }
        if (deadline) {
            const auto now = GetTickCount64();
            const auto delay = deadline > now ? (std::min<uint64_t>)(deadline - now, 60000) : 16;
            SetTimer(window_, TimerId(), static_cast<UINT>(delay), nullptr);
        }
    }

    void DrawDetail(ID2D1DeviceContext* dc, const D2D1_RECT_F& paper, const D2D1_RECT_F& view,
                    const std::wstring& path, DWORD attrs, uint64_t generation, uint64_t modified,
                    uint64_t size, uint32_t page, bool single) {
        namespace tile = pdf_tile;
        const float width = paper.right - paper.left;
        const float height = paper.bottom - paper.top;
        const float edge = (std::max)(width, height);
        if (page > tile::kMaxPage || !std::isfinite(edge) || edge <= tile::kLevels.front()) return;
        const uint32_t level = tile::LevelFor(edge);
        const float step = edge * tile::kStep / static_cast<float>(tile::kLevels[level]);
        const auto cell = [step](float pos) {
            return static_cast<uint32_t>(std::clamp(std::floor(pos / step), 0.0f, 15.0f));
        };
        const uint32_t first_x = cell(view.left - paper.left), first_y = cell(view.top - paper.top);
        const uint32_t last_x = cell((std::min)(view.right, paper.right) - paper.left - 0.01f);
        const uint32_t last_y = cell((std::min)(view.bottom, paper.bottom) - paper.top - 0.01f);
        struct Visible { tile::Tile tile; float distance; };
        std::vector<Visible> visible;
        for (uint32_t y = first_y; y <= last_y; ++y) {
            for (uint32_t x = first_x; x <= last_x; ++x) {
                const float dx = paper.left + (x + 0.5f) * step - (view.left + view.right) * 0.5f;
                const float dy = paper.top + (y + 0.5f) * step - (view.top + view.bottom) * 0.5f;
                visible.push_back({{page, level, x, y}, dx * dx + dy * dy});
            }
        }
        // Direct requests go to the head of the queue. Leave the nearest
        // tile first in line and drop queued work outside this frame in End.
        std::sort(visible.begin(), visible.end(),
                  [](const Visible& a, const Visible& b) { return a.distance > b.distance; });
        for (const auto& entry : visible) {
            const auto part = entry.tile;
            const bool share = single && (part.x + part.y) % 2;
            auto& cache = share ? Neighbor(dc, part.Token(), tile::kRequestEdge) : Lane(tiles_, 224, dc);
            if (!share) tile_wanted_.emplace_back(part.Token(), tile::kRequestEdge);
            uint32_t w = 0, h = 0, full_w = 0, full_h = 0;
            const auto draw = [&](D2D1_RECT_F dest, float opacity) {
                return cache.Draw(dc, dest, path, attrs, tile::kRequestEdge, generation, modified,
                                  size, opacity, nullptr, nullptr, nullptr, true, nullptr, nullptr,
                                  nullptr, nullptr, nullptr, part.Token(), nullptr, nullptr, nullptr,
                                  &w, &h, &full_w, &full_h);
            };
            // An older host can return a full last page for an unknown frame
            // token. Validate the tile contract before drawing anything opaque.
            if (draw(D2D1::RectF(0, 0, 1, 1), 0.0f) != PreviewDrawResult::Bitmap ||
                w != tile::kBitmap || h != tile::kBitmap || !full_w || !full_h ||
                (std::max)(full_w, full_h) != part.Edge()) continue;
            const float scale = (std::min)(width / full_w, height / full_h);
            const float left = paper.left + (width - scale * full_w) * 0.5f;
            const float top = paper.top + (height - scale * full_h) * 0.5f;
            const auto clip = D2D1::RectF(left + part.x * tile::kStep * scale,
                top + part.y * tile::kStep * scale,
                left + (std::min)((part.x + 1) * tile::kStep, full_w) * scale,
                top + (std::min)((part.y + 1) * tile::kStep, full_h) * scale);
            const float x = left + part.Left() * scale, y = top + part.Top() * scale;
            dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
            draw(D2D1::RectF(x, y, x + w * scale, y + h * scale), 1.0f);
            dc->PopAxisAlignedClip();
        }
    }

private:
    friend struct ThumbnailCacheTestAccess;

    // Lifetime follows the actual preview HWND, including embedded previews.
    static constexpr UINT_PTR kId = 0x504446;
    UINT_PTR TimerId() const { return reinterpret_cast<UINT_PTR>(this); }
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM w, LPARAM l,
                                       UINT_PTR id, DWORD_PTR data) {
        auto* self = reinterpret_cast<PdfPreviewSession*>(data);
        if (message == WM_TIMER && w == self->TimerId()) {
            KillTimer(hwnd, w);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, WindowProc, id);
            KillTimer(hwnd, self->TimerId());
            delete self;
        }
        return DefSubclassProc(hwnd, message, w, l);
    }

    ThumbnailCache& Lane(std::unique_ptr<ThumbnailCache>& lane, size_t mib, ID2D1DeviceContext* dc = nullptr) {
        if (!lane) {
            lane = std::make_unique<ThumbnailCache>(mib << 20, 128);
            lane->SetNotifyWindow(window_);
            if (dc) lane->SetDeviceContext(dc);
            lane->BeginFrame();
        }
        return *lane;
    }

    HWND window_ = nullptr;
    std::unique_ptr<ThumbnailCache> neighbor_, tiles_, text_;
    std::vector<ThumbnailCache::PageRaster> neighbor_wanted_, tile_wanted_;
};

} // namespace pulse::ui
