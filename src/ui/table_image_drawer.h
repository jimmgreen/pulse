#pragma once
#include "table_view.h"
#include "../common/worksheet_drawings.h"
#include "thumbnail_cache.h"
#include "../ipc/preview_protocol.h"
#include <algorithm>
#include <cmath>
#include <string_view>

namespace pulse::ui {

// Only the isolated host's content-addressed cache can supply a sheet picture.
// Never ask the UI to open a path from workbook XML or stat a file while painting.
inline bool SheetImagePath(std::wstring_view path) {
    static const auto root = []() -> std::wstring {
        wchar_t temp[MAX_PATH + 1]{};
        const auto n = GetTempPathW(MAX_PATH + 1, temp);
        if (!n || n > MAX_PATH || n < 3 || temp[1] != L':') return {};
        return std::wstring(temp, n) + L"Pulse\\QuickLook\\";
    }();
    if (root.empty() || path.size() <= root.size() + 17 ||
        _wcsnicmp(root.c_str(), path.data(), root.size()) != 0) return false;
    return preview::IsSheetImageName(path.substr(root.size()));
}

inline TableView::ImageDrawer SheetImageDrawer(ThumbnailCache& cache, ID2D1DeviceContext* dc, uint64_t generation,
                                               std::shared_ptr<DocumentImageSession>& session) {
    return [&cache, dc, generation, &session](const std::wstring& path, const D2D1_RECT_F& bounds,
                                             uint64_t size, uint64_t modified) {
        const float extent = (std::max)(bounds.right - bounds.left, bounds.bottom - bounds.top);
        if (!std::isfinite(extent) || extent < 1 || !size || !SheetImagePath(path)) return;
        if (!session) session = std::make_shared<DocumentImageSession>();
        const auto pixels = ipc::BucketPreviewPixelSize(static_cast<uint32_t>((std::min)(4096.f, extent * 1.25f)));
        cache.Draw(dc, bounds, path, FILE_ATTRIBUTE_NORMAL, pixels, generation, modified, size, 1.f,
                   nullptr, nullptr, nullptr, false, nullptr, nullptr, nullptr, nullptr, nullptr, 0,
                   nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                   false, nullptr, nullptr, nullptr, session);
    };
}

} // namespace pulse::ui
