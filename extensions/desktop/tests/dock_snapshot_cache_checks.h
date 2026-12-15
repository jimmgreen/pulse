#pragma once

#include "host/render/dock_snapshot_cache.h"

#include <cstdio>

inline int RunDockSnapshotCacheChecks() {
    using namespace pulse::desktop::render;
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        if (!ok) ++failures;
    };
    DockWindowSnapshot frame{1199, 673, {-1200, 12, -1, 685}, {}};
    check(!CachedDockSnapshot(frame).Valid(), "empty frame is not a usable window picture");
    frame.pixels.assign(1199 * 673, 0xffddeeaa);
    for (size_t i = 0; i < frame.pixels.size(); i += 97) frame.pixels[i] = static_cast<uint32_t>(i);
    const auto finish = [](const CachedDockSnapshot& s) {
        const auto start = GetTickCount64();
        while (s.Packing() && GetTickCount64() - start < 3000) Sleep(1);
        return !s.Packing();
    };
    CachedDockSnapshot cached(frame);
    check(cached.CompactAsync() && !cached.CompactAsync() && cached.Restore().pixels == frame.pixels,
          "read during background compression and suppress duplicate work");
    check(finish(cached), "background compression finishes");
    const auto restored = cached.Restore();
    check(cached.Valid() && cached.Bytes() < frame.pixels.size() * sizeof(uint32_t) / 4,
          "solid regions relinquish their raw backing storage");
    check(restored.Valid() && restored.width == frame.width && restored.height == frame.height &&
          EqualRect(&restored.screen_rect, &frame.screen_rect) && restored.pixels == frame.pixels,
          "restore preserves monitor coordinates, alpha, and odd dimensions");
    int w = 0, h = 0;
    std::vector<uint32_t> preview(31, 0);
    cached.CopyTo(w, h, preview);
    check(w == frame.width && h == frame.height && preview == frame.pixels,
          "preview and Stage receive the identical image");
    uint32_t seed = 31;
    for (auto& pixel : frame.pixels) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        pixel = seed;
    }
    cached = CachedDockSnapshot(frame);
    check(cached.CompactAsync() && finish(cached) &&
          cached.Bytes() == frame.pixels.size() * sizeof(uint32_t) && cached.Restore().pixels == frame.pixels,
          "a detailed replacement uses no more than one raw buffer");
    for (auto& pixel : frame.pixels) pixel |= 0xff000000u;
    cached = CachedDockSnapshot(frame);
    check(cached.CompactAsync() && finish(cached) && cached.Bytes() <= frame.pixels.size() * 3 &&
          cached.Restore().pixels == frame.pixels,
          "an opaque detailed image uses at most three bytes per pixel, including the last odd pixel");
    frame.pixels.back() = 0x80201350;
    cached = CachedDockSnapshot(frame);
    check(cached.CompactAsync() && finish(cached) && cached.Restore().pixels == frame.pixels,
          "a single translucent edge pixel prevents dropping alpha");
    frame.width = frame.height = 128;
    frame.pixels.assign(128 * 128, 0x81203450);
    cached = CachedDockSnapshot(frame);
    check(cached.CompactAsync() && finish(cached) && cached.Restore().pixels == frame.pixels,
          "smallest eligible image round-trips");
    cached = CachedDockSnapshot(frame);
    check(cached.CompactAsync(), "queue a frame before replacing it");
    frame.width = frame.height = 5;
    frame.pixels.resize(25);
    cached = CachedDockSnapshot(frame);
    check(cached.Valid() && !cached.CompactAsync() && cached.Restore().pixels == frame.pixels,
          "a small replacement retains its own pixels without scheduling work");
    return failures ? 1 : 0;
}
