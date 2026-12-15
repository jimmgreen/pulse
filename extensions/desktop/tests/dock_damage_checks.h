#pragma once

namespace pulse::desktop::render {

struct DesktopRendererTestAccess {
    static void ReportIcons(const DesktopRenderer& r, const LiquidDockBarState& dock) {
        DockCacheTestAccess::ReportIcons(r.dock_icon_cache_, dock.items);
    }
    static bool HasIcons(const DesktopRenderer& r, const LiquidDockBarState& dock) {
        return DockCacheTestAccess::HasIcons(r.dock_icon_cache_, dock.items);
    }

    static ID2D1DeviceContext* Context(DesktopRenderer& r) { return r.d2d_dc_.Get(); }

    static bool Native(DesktopRenderer& r, const model::RectI& work, const LiveTileRuntimeData& source) {
        if (!r.UsingVirtualSurface() || !r.NativeAcrylicActive()) {
            std::printf("[FAIL] native acrylic backdrop unavailable for retention test\n");
            return false;
        }
        model::DesktopModelState state{};
        auto& cfg = state.settings;
        cfg.dock_enabled = cfg.organize_enabled = cfg.tiles_enabled = true;
        cfg.default_material = model::CardMaterial::Acrylic;
        cfg.dock_system_area = false;
        model::DesktopGroup group{};
        group.id = "other";
        group.title = L"Untouched";
        group.x = group.y = 24;
        group.cols = 3;
        group.visible_rows = 2;
        state.groups.push_back(group);
        model::GroupComputedView view{};
        view.group_id = group.id;
        view.frame = {24, 24, 280, 220};
        std::vector<model::GroupComputedView> views{view};
        model::DesktopTile tile{};
        tile.id = "clock";
        tile.kind = model::TileKind::Clock;
        tile.title = L"Clock";
        tile.size = {2, 2};
        tile.free_placed = true;
        tile.x = 440;
        tile.y = 24;
        tile.w = tile.h = 208;
        state.tiles.push_back(tile);
        LiveTileRuntimeData live{};
        live.dock.items = source.dock.items;
        live.dock.items.front().windows.clear();
        DesktopInteractionState in{};
        in.banner_suppressed = true;
        in.external_dock_name_tip = true;
        in.dock_bar_hovered = true;
        in.dock_bar_reveal = 1.f;
        for (int flow = 0; flow <= 1; ++flow) {
            cfg.dock_style = static_cast<uint8_t>(flow);
            live.dock.ComputeGeometry(work, cfg, -1, 0, 1000);
            r.InvalidateAll();
            if (!r.Tick(state, views, {}, live, in) || r.NativeAcrylicVisualCount() != 3) return false;
            const auto a = r.NativeAcrylicVisualIdentity(0);
            const auto b = r.NativeAcrylicVisualIdentity(1);
            const auto full = r.Metrics().last_update_pixels;
            for (int step = 1; step <= 10; ++step) {
                DockMotionBounds bounds;
                bounds.Add(live.dock);
                live.dock.ComputeGeometry(work, cfg, live.dock.items[step % 6].draw_cx,
                                          step * .1f, 1000 + step * 16.);
                bounds.Add(live.dock);
                r.InvalidateDockMotion(bounds.rect);
                if (!r.Tick(state, views, {}, live, in) || r.NativeAcrylicVisualCount() != 3 ||
                    !r.Metrics().last_update_pixels || r.Metrics().last_update_pixels >= full ||
                    r.NativeAcrylicVisualIdentity(0) != a || r.NativeAcrylicVisualIdentity(1) != b) {
                    std::printf("[FAIL] native retention step=%d flow=%d visuals=%u pixels=%llu full=%llu\n",
                                step, flow, r.NativeAcrylicVisualCount(), r.Metrics().last_update_pixels, full);
                    return false;
                }
            }
            r.InvalidateDockMotion(live.dock.DamageRect(work));
            r.InvalidateRect(view.frame);
            state.groups.clear();
            if (!r.Tick(state, {}, {}, live, in) || r.NativeAcrylicVisualCount() != 2) return false;
            state.groups.push_back(group);
            std::printf("[PASS] native partial updates preserve group and clock, mixed invalidation removes group flow=%d\n", flow);
        }
        return true;
    }

    static bool CompareArt() {
        auto renderer = std::make_unique<DesktopRenderer>();
        auto& r = *renderer;
        if (!r.InitializeForHwnd(nullptr, 1280, 720, true, false)) return false;
        model::DesktopModelState state{};
        auto& cfg = state.settings;
        cfg.dock_enabled = true;
        cfg.dock_system_area = false;
        cfg.default_material = model::CardMaterial::Solid;
        DesktopInteractionState in{};
        in.banner_suppressed = true;
        in.dock_bar_reveal = 1.f;
        LiveTileRuntimeData live{};
        for (int i = 0; i < 8; ++i) {
            DockBarItem item{};
            item.title = item.key = std::to_wstring(i);
            item.pinned = true;
            live.dock.items.push_back(item);
        }
        live.dock.ComputeGeometry({0, 0, 1280, 720}, cfg, -1, 0, 1000.);
        bool ready = true;
        bool cached = false;
        const auto paint = [&](ID2D1DeviceContext* dc) {
            // Use the real bar above to populate all eight variants. Compare the
            // background alone with the original path, under a fractional offset.
            dc->Clear(D2D1::ColorF(0, 0.f));
            auto& tile = r.dock_icon_cache_.IconTile(dc);
            for (int row = 0; row < 5; ++row) {
                const float width = 24.f + row * 24.125f;
                for (size_t i = 0; i < live.dock.items.size(); ++i) {
                    const auto& title = live.dock.items[i].title;
                    const float x = 14.f + i * 148.f + .25f;
                    const float y = 10.f + row * 138.f + .5f;
                    const D2D1_RECT_F box{x, y, x + width, y + width};
                    if (cached) {
                        const UINT32 h = (2166136261u ^ static_cast<UINT32>(title.front())) * 16777619u;
                        ready &= tile.Paint(dc, box, h % 8u);
                    } else {
                        DrawDockGenericAppVectorIcon(dc, box, title, {});
                    }
                }
            }
        };
        std::vector<uint8_t> bytes, reference;
        const auto copy = [&](const uint8_t* data, uint32_t pitch, uint32_t w, uint32_t h) {
            for (uint32_t y = 0; y < h; ++y)
                bytes.insert(bytes.end(), data + y * pitch, data + y * pitch + w * 4);
            return true;
        };
        if (!r.RenderCompositeMapped(state, {}, {}, live, in, paint, copy)) return false;
        reference.swap(bytes);
        cached = true;
        if (!r.RenderCompositeMapped(state, {}, {}, live, in, paint, copy) || bytes.size() != reference.size())
            return false;
        size_t painted = 0, total_error = 0, max_error = 0;
        for (size_t i = 0; i < bytes.size(); ++i) {
            if ((i % 4) == 3 && reference[i]) ++painted;
            const auto delta = static_cast<size_t>(std::abs(int(bytes[i]) - int(reference[i])));
            max_error = std::max(max_error, delta);
            total_error += delta;
        }
        const double mean = total_error / (4. * std::max<size_t>(painted, 1));
        const bool valid = ready && painted > 150000 && mean < 1. && max_error < 64;
        std::printf("[%s] vector backgrounds 8 colors x 5 sizes, painted=%zu mean_absolute_error=%.4f worst=%zu\n",
                    valid ? "PASS" : "FAIL", painted, mean, max_error);
        return valid;
    }

    static bool Pixels() {
        auto renderer = std::make_unique<DesktopRenderer>();
        auto& r = *renderer;
        if (!r.InitializeForHwnd(nullptr, 1280, 720, true, false)) return false;
        model::DesktopModelState state{};
        auto& cfg = state.settings;
        cfg.wallpaper_preset = model::WallpaperPreset::Bloom;
        cfg.default_material = model::CardMaterial::Solid;
        cfg.dock_enabled = cfg.dock_magnification = true;
        cfg.tiles_enabled = cfg.dock_system_area = false;
        cfg.dock_icon_size = 48;
        DesktopInteractionState in{};
        in.dock_bar_hovered = in.external_dock_name_tip = in.banner_suppressed = true;
        in.dock_bar_reveal = 1.f;
        in.dock_now_ms = 2000;
        const model::RectI work{0, 0, 1280, 720};
        bool all_same = true;
        // Flow styles 3..5 cover a window row, a nearby icon and a return to rest.
        for (int style = 0; style < 6; ++style) {
            cfg.dock_style = style >= 3 ? 1 : 0;
            cfg.dock_position = static_cast<uint8_t>(style >= 3 ? 0 : style);
            cfg.dark_mode = style % 2 != 0;
            LiveTileRuntimeData old{}, next{};
            for (int i = 0; i < 8; ++i) {
                DockBarItem item{};
                item.key = L"test:" + std::to_wstring(i);
                item.title = L"Test";
                item.pinned = true;
                old.dock.items.push_back(item);
            }
            old.dock.ComputeGeometry(work, cfg, -1, 0, 1000.);
            const auto& f = old.dock.items.front();
            old.dock.ComputeGeometry(work, cfg, old.dock.IsVertical() ? f.rest_cy : f.rest_cx, 1, 1100.);
            next.dock = old.dock;
            if (style == 3) {
                std::vector<LiquidDockBarState::FlowPill> pills(6);
                for (auto& pill : pills) pill.title = L"Window title";
                next.dock.OpenFlowPills(f.key, pills, 1100.);
            }
            for (int k = 1; k <= 50; ++k) {
                const auto& last = style >= 4 ? next.dock.items[1] : next.dock.items.back();
                next.dock.ComputeGeometry(work, cfg, next.dock.IsVertical() ? last.rest_cy : last.rest_cx,
                                          style == 5 ? 0.f : .85f, 1100. + k * 18., nullptr, .018f, 1.f);
            }
            DockMotionBounds damage;
            damage.Add(old.dock);
            damage.Add(next.dock);
            if (style >= 4) {
                const bool local = !damage.rect.empty() && damage.rect.right() < next.dock.items[4].draw_cx;
                std::printf("[%s] nearby flow motion skips distant stationary icons style=%d width=%d\n",
                            local ? "PASS" : "FAIL", style, damage.rect.w);
                if (!local) all_same = false;
            }
            r.full_dirty_ = false;
            r.dirty_rects_.clear();
            r.InvalidateDockMotion(damage.rect);
            if (!r.dock_motion_only_ || r.dirty_rects_.size() != 1) return false;
            const auto d = r.dirty_rects_.front();
            const auto clip = D2D1::RectF(static_cast<float>(std::max(0L, d.left - 2)),
                                         static_cast<float>(std::max(0L, d.top - 2)),
                                         static_cast<float>(std::min(1280L, d.right + 2)),
                                         static_cast<float>(std::min(720L, d.bottom + 2)));
            const auto partial = [&](ID2D1DeviceContext* dc) {
                r.active_clip_dip_ = clip;
                dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
                dc->Clear(D2D1::ColorF(0, 0.f));
                auto snap = in;
                snap.force_opaque_wallpaper = true;
                r.DrawScene(state, {}, {}, next, snap);
                dc->PopAxisAlignedClip();
                r.active_clip_dip_ = D2D1::RectF(0, 0, 1e6f, 1e6f);
            };
            std::vector<uint8_t> pixels;
            const auto copy = [&](const uint8_t* data, uint32_t pitch, uint32_t w, uint32_t h) {
                for (uint32_t y = 0; y < h; ++y)
                    pixels.insert(pixels.end(), data + y * pitch, data + y * pitch + w * 4);
                return true;
            };
            if (style == 3) {
                auto row = next.dock;
                if (row.flow_pills.size() != 6) return false;
                unsigned labels = 0;
                const auto paint = [&](ID2D1DeviceContext* dc) {
                    DrawLiquidDockBarContents(r.d2d_factory_.Get(), dc, r.dock_icon_cache_, row, -1, -1, 0.f, 0,
                        true, 1280.f, {}, [&](const std::wstring& text, const D2D1_RECT_F&, float, bool, uint32_t, float) {
                            if (text == L"Window title") ++labels;
                        }, nullptr, 2000.);
                };
                row.flow_pills_clip.right = row.flow_pills[1].rect.left + 5.f;
                if (!r.RenderCompositeMapped(state, {}, {}, next, in, paint, copy)) return false;
                const auto partial_labels = labels;
                labels = 0;
                pixels.clear();
                row.flow_pills_clip = next.dock.flow_pills_clip;
                if (!r.RenderCompositeMapped(state, {}, {}, next, in, paint, copy)) return false;
                pixels.clear();
                const bool visible_only = partial_labels == 2 && labels == 6;
                std::printf("[%s] title draws with second card partially visible=%u expanded=%u\n",
                            visible_only ? "PASS" : "FAIL", partial_labels, labels);
                if (!visible_only) all_same = false;
            }
            // Identical cold full draws can differ as the D2D geometry cache warms up.
            // Check the first partial draw outside its clip, then compare the entire
            // surface with both paths using the same warmed resources.
            if (!r.RenderCompositeMapped(state, {}, {}, old, in, partial, copy)) return false;
            std::vector<uint8_t> cold;
            cold.swap(pixels);
            if (!r.RenderCompositeMapped(state, {}, {}, next, in, {}, copy) || cold.size() != pixels.size()) return false;
            size_t cold_outside = 0;
            for (size_t i = 0; i < pixels.size(); ++i) {
                if (pixels[i] == cold[i]) continue;
                const auto x = static_cast<float>((i / 4) % 1280);
                const auto y = static_cast<float>((i / 4) / 1280);
                if (x < clip.left || x >= clip.right || y < clip.top || y >= clip.bottom) ++cold_outside;
            }
            std::printf("[%s] cold partial leaves no stale pixels outside clip style=%d changed=%zu\n",
                        cold_outside ? "FAIL" : "PASS", style, cold_outside);
            if (cold_outside) all_same = false;
            pixels.clear();
            if (!r.RenderCompositeMapped(state, {}, {}, old, in, partial, copy)) return false;
            std::vector<uint8_t> ref;
            ref.swap(pixels);
            if (!r.RenderCompositeMapped(state, {}, {}, next, in, {}, copy)) return false;
            const bool same = ref == pixels && pixels.size() == 1280 * 720 * 4;
            std::printf("[%s] partial and complete frames match pixel for pixel style=%d\n", same ? "PASS" : "FAIL", style);
            if (!same) {
                all_same = false;
                size_t diff = 0, outside = 0, max_diff = 0;
                RECT bounds{1280, 720, 0, 0};
                for (size_t i = 0; i < std::min(pixels.size(), ref.size()); ++i) {
                    if (ref[i] == pixels[i]) continue;
                    const LONG x = static_cast<LONG>((i / 4) % 1280);
                    const LONG y = static_cast<LONG>((i / 4) / 1280);
                    bounds.left = std::min(bounds.left, x);
                    bounds.right = std::max(bounds.right, x);
                    bounds.top = std::min(bounds.top, y);
                    bounds.bottom = std::max(bounds.bottom, y);
                    ++diff;
                    max_diff = std::max(max_diff, static_cast<size_t>(std::abs(int(ref[i]) - int(pixels[i]))));
                    if (x < clip.left || y < clip.top || x >= clip.right || y >= clip.bottom) ++outside;
                }
                std::printf("[PIXELS] changed=%zu outside=%zu max=%zu bounds=%ld,%ld,%ld,%ld clip=%.0f,%.0f,%.0f,%.0f\n",
                            diff, outside, max_diff, bounds.left, bounds.top, bounds.right, bounds.bottom,
                            clip.left, clip.top, clip.right, clip.bottom);
                std::vector<uint8_t> previous;
                previous.swap(pixels);
                if (!r.RenderCompositeMapped(state, {}, {}, next, in, {}, copy)) return false;
                std::printf("[PIXELS] full_repeat_identical=%d\n", ref == pixels);
            }
        }
        return all_same;
    }
};

} // namespace pulse::desktop::render
