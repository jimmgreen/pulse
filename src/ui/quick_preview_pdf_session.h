#pragma once

#include "thumbnail_cache.h"
#include "../common/pdf_tile.h"
#include "../common/preview_extensions.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace pulse::ui::pdf_preview {

inline bool Supports(std::wstring_view path) {
    for (const auto ext : preview::formats::kPdfRaster) {
        if (path.size() < ext.size()) continue;
        const auto suffix = path.substr(path.size() - ext.size());
        const auto length = static_cast<int>(ext.size());
        if (CompareStringOrdinal(suffix.data(), length, ext.data(), length, TRUE) == CSTR_EQUAL) return true;
    }
    return false;
}

struct VisibleTile { pdf_tile::Tile tile; float distance; };

inline std::vector<VisibleTile> VisibleTiles(const D2D1_RECT_F& paper, const D2D1_RECT_F& view, uint32_t page) {
    namespace tile = pdf_tile;
    const float width = paper.right - paper.left;
    const float height = paper.bottom - paper.top;
    const float edge = (std::max)(width, height);
    if (page > tile::kMaxPage || !std::isfinite(edge) || edge <= tile::kLevels.front() ||
        paper.left >= view.right || paper.right <= view.left || paper.top >= view.bottom ||
        paper.bottom <= view.top) return {};
    const uint32_t level = tile::LevelFor(edge);
    const float step = edge * tile::kStep / static_cast<float>(tile::kLevels[level]);
    const auto cell = [step](float pos) {
        return static_cast<uint32_t>(std::clamp(std::floor(pos / step), 0.0f, 15.0f));
    };
    const uint32_t first_x = cell(view.left - paper.left), first_y = cell(view.top - paper.top);
    const uint32_t last_x = cell((std::min)(view.right, paper.right) - paper.left - 0.01f);
    const uint32_t last_y = cell((std::min)(view.bottom, paper.bottom) - paper.top - 0.01f);
    if (last_x < first_x || last_y < first_y) return {};
    // Quantize the offscreen area so small pans can reuse the same bitmap.
    // Keep a rounding margin in addition to the renderer's normal bleed.
    const auto cut = [page, step](float first, float last, float origin) -> uint32_t {
        if (page > tile::kMaxBorderPage) return 0;
        const auto quarters = [step](float gap) {
            return static_cast<uint32_t>(std::clamp((gap - 2.0f) * 4.0f / step, 0.0f, 3.0f));
        };
        const auto before = quarters(first - origin);
        const auto after = quarters(origin + step - last);
        return after > before ? 3 + after : before;
    };
    std::vector<VisibleTile> visible;
    visible.reserve((last_y - first_y + 1) * (last_x - first_x + 1));
    for (uint32_t y = first_y; y <= last_y; ++y) {
        for (uint32_t x = first_x; x <= last_x; ++x) {
            const float dx = paper.left + (x + 0.5f) * step - (view.left + view.right) * 0.5f;
            const float dy = paper.top + (y + 0.5f) * step - (view.top + view.bottom) * 0.5f;
            const auto cut_x = cut(view.left, (std::min)(view.right, paper.right), paper.left + x * step);
            const auto cut_y = cut(view.top, (std::min)(view.bottom, paper.bottom), paper.top + y * step);
            visible.push_back({{page, level, x, y, cut_x, cut_y}, dx * dx + dy * dy});
        }
    }
    // Direct requests go to the head of the queue. Leave the nearest
    // tile first in line on the window's one preview worker.
    std::sort(visible.begin(), visible.end(),
              [](const VisibleTile& a, const VisibleTile& b) { return a.distance > b.distance; });
    return visible;
}

inline void DrawDetail(ThumbnailCache& cache, std::vector<ThumbnailCache::PageRaster>& wanted,
                       ID2D1DeviceContext* dc, const D2D1_RECT_F& paper, const D2D1_RECT_F& view,
                       const std::wstring& path, DWORD attrs, uint64_t generation, uint64_t modified,
                       uint64_t size, uint32_t page) {
    namespace tile = pdf_tile;
    const float width = paper.right - paper.left;
    const float height = paper.bottom - paper.top;
    for (const auto& entry : VisibleTiles(paper, view, page)) {
        const auto part = entry.tile;
        wanted.emplace_back(part.Token(), tile::kRequestEdge);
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
            w != part.Width() || h != part.Height() || !full_w || !full_h ||
            (std::max)(full_w, full_h) != part.Edge()) continue;
        const float scale = (std::min)(width / full_w, height / full_h);
        const float left = paper.left + (width - scale * full_w) * 0.5f;
        const float top = paper.top + (height - scale * full_h) * 0.5f;
        const auto clip = D2D1::RectF(left + part.X() * scale, top + part.Y() * scale,
            left + (std::min)(part.X() + tile::Tile::Span(part.cut_x), full_w) * scale,
            top + (std::min)(part.Y() + tile::Tile::Span(part.cut_y), full_h) * scale);
        const float x = left + part.Left() * scale, y = top + part.Top() * scale;
        dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        draw(D2D1::RectF(x, y, x + w * scale, y + h * scale), 1.0f);
        dc->PopAxisAlignedClip();
    }
}

} // namespace pulse::ui::pdf_preview
