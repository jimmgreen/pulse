// Lossless storage for the last usable frame of each Dock window.
#pragma once

#include "host/render/dock_genie.h"

#include "host/render/window_snapshot_pixels.h"

namespace pulse::desktop::render {

class CachedDockSnapshot {
public:
    CachedDockSnapshot() = default;
    CachedDockSnapshot(const CachedDockSnapshot&) = delete;
    CachedDockSnapshot& operator=(const CachedDockSnapshot&) = delete;
    CachedDockSnapshot(CachedDockSnapshot&&) noexcept = default;
    CachedDockSnapshot& operator=(CachedDockSnapshot&&) noexcept = default;
    explicit CachedDockSnapshot(DockWindowSnapshot frame) {
        if (!frame.Valid()) return;
        width_ = frame.width;
        height_ = frame.height;
        rect_ = frame.screen_rect;
        pixels_ = WindowSnapshotPixels(std::move(frame.pixels));
    }

    bool Valid() const noexcept { return pixels_.Size() != 0; }
    bool Packing() const noexcept { return pixels_.Packing(); }
    bool CompactAsync() { return pixels_.CompactAsync(); }
    size_t Bytes() const { return pixels_.Bytes(); }

    // Copies only the handle to this frame. A new capture replaces the
    // cache slot, while readers of the old frame keep its pixels alive.
    bool ShareTo(int& width, int& height, WindowSnapshotPixels& pixels) const noexcept {
        if (!Valid()) return false;
        width = width_;
        height = height_;
        pixels = pixels_;
        return true;
    }

    bool CopyTo(int& width, int& height, std::vector<uint32_t>& pixels) const {
        if (!pixels_.CopyTo(pixels)) return false;
        width = width_;
        height = height_;
        return true;
    }

    DockWindowSnapshot Restore() const {
        DockWindowSnapshot frame;
        frame.screen_rect = rect_;
        if (!CopyTo(frame.width, frame.height, frame.pixels)) return {};
        return frame;
    }

private:
    int width_ = 0, height_ = 0;
    RECT rect_{};
    WindowSnapshotPixels pixels_;
};

}  // namespace pulse::desktop::render
