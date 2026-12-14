#pragma once

namespace pulse::desktop::render {

inline bool CheckFlowMaterials(DesktopRenderer& renderer, const model::RectI& work) {
    using Material = model::CardMaterial;
    model::DesktopModelState state{};
    auto& cfg = state.settings;
    cfg.dock_enabled = true;
    cfg.dock_style = 1;
    cfg.dock_system_area = false;
    cfg.wallpaper_preset = model::WallpaperPreset::Bloom;
    LiveTileRuntimeData live{};
    auto& trash = live.dock.items.emplace_back();
    trash.kind = DockBarItemKind::Trash;
    trash.key = L"special:trash";
    live.dock.ComputeGeometry(work, cfg, -1, 0, 1000);
    DesktopInteractionState in{};
    in.banner_suppressed = true;
    in.dock_bar_reveal = 1.f;
    // The bar is the only surface. Switching away must also retire its native visual.
    auto check = [&](Material choice, Material host, bool transparency, unsigned expected) {
        cfg.default_material = choice;
        in.host_material = host;
        in.transparency_enabled = transparency;
        renderer.InvalidateAll();
        if (renderer.Tick(state, {}, {}, live, in) && renderer.NativeAcrylicVisualCount() == expected) return true;
        std::printf("[FAIL] flow material=%d host=%d transparency=%d acrylic visuals=%u expected=%u\n",
                    int(choice), int(host), int(transparency), renderer.NativeAcrylicVisualCount(), expected);
        return false;
    };
    if (!check(Material::Acrylic, Material::Solid, true, 1) ||
        !check(Material::LiquidGlass, Material::Acrylic, true, 0) ||
        !check(Material::Mica, Material::Acrylic, true, 0) ||
        !check(Material::MicaAlt, Material::Acrylic, true, 0) ||
        !check(Material::Solid, Material::Acrylic, true, 0) ||
        !check(Material::FollowHost, Material::Acrylic, true, 1) ||
        !check(Material::FollowHost, Material::Mica, true, 0) ||
        !check(Material::Acrylic, Material::Acrylic, false, 0)) return false;

    // The secondary overlay can be rendered at a different DPI than the desktop.
    // Sample the body well clear of icons, the rounded ends and any shadow.
    const model::RectI area{32, 48, 640, 160};
    cfg.default_material = Material::LiquidGlass;
    in.transparency_enabled = true;
    live.dock.ComputeGeometry(area, cfg, -1, 0, 2000);
    live.dock.ComputeGeometry(area, cfg, live.dock.items.front().rest_cx, 1.f, 2016);
    if (live.dock.HasActiveFlowMotion(2016)) {
        std::printf("[FAIL] hovering one icon started a separate flow animation\n");
        return false;
    }
    for (UINT dpi : {96u, 144u}) {
        const UINT w = 640 * dpi / 96, h = 160 * dpi / 96;
        std::vector<uint32_t> pixels(w * h);
        const auto& bar = live.dock.pill_rect;
        const auto y = static_cast<UINT>(((bar.top + bar.bottom) * 0.5f - area.y) * dpi / 96.f);
        if (y >= h || !renderer.RenderEdgeDock(live.dock, cfg, in, {}, {area.x, area.y}, dpi, pixels.data(), w, h) ||
            (pixels[y * w + w / 5] >> 24) == 0 || (pixels[w / 5] >> 24) != 0) {
            std::printf("[FAIL] secondary flow glass is outside its bar at %u DPI\n", dpi);
            return false;
        }
    }
    renderer.ResetEdgeDock();
    std::printf("[PASS] secondary flow glass aligns at 100%% and 150%% without a hover frame animation\n");

    for (int legacy : {0, 1}) {
        const std::string json = R"({"schema_version":3,"settings":{"dock_style":1,"default_material":5,"dock_flow_material":)" +
                                 std::to_string(legacy) + "}}";
        model::DesktopModelState loaded{};
        if (!model::DeserializeModelStateJson(json, loaded) || loaded.settings.dock_style != 1 ||
            loaded.settings.default_material != Material::LiquidGlass ||
            model::SerializeModelStateJson(loaded).find("dock_flow_material") != std::string::npos) {
            std::printf("[FAIL] retired flow material override %d survived load/save\n", legacy);
            return false;
        }
    }

    std::printf("[PASS] flow bar follows window effect, host and transparency, ignoring both legacy overrides\n");
    return true;
}

} // namespace pulse::desktop::render
