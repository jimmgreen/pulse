// Test actual host load/save logic without reading or writing user preferences.
#define PULSE_DESKTOP_DRAG_TEST 1
#define PULSE_DESKTOP_PERSISTENCE_TEST 1
#define main DesktopPluginEntryForPersistenceTest
#include "host/host_main.cpp"
#undef main

namespace {
struct DesktopPersistenceHostTestPeer {

    static bool CheckFlowReversal(DesktopHostSession& host, const model::RectI& wa,
                                  render::DesktopInteractionState inter) {
        auto& dock = host.live_data_.dock;
        const auto key = dock.items[1].key;
        dock.OpenFlowPills(key, dock.flow_pills, 3000.);
        for (int tick = 3000; tick <= 3128; tick += 16)
            dock.ComputeGeometry(wa, host.state_.settings, dock.items[1].rest_cx, 1, tick);
        if (dock.flow_open_amt <= 0 || dock.flow_open_amt >= 1) return false;
        const auto clip = dock.flow_pills_clip;
        // Hold geometry fixed across the two input events. The title pixels must
        // match until the next motion step, even with time spent outside the bar.
        const auto capture = [&](double time, std::vector<uint8_t>& pixels) {
            inter.dock_now_ms = time;
            return host.renderer_.RenderCompositeMapped(host.state_, host.group_views_, host.tile_board_rect_,
                host.live_data_, inter, {}, [&](const uint8_t* data, uint32_t pitch, uint32_t w, uint32_t h) {
                    const int x0 = std::max(0, static_cast<int>(clip.left));
                    const int x1 = std::min(static_cast<int>(w), static_cast<int>(clip.right));
                    const int y0 = std::max(0, static_cast<int>(clip.top));
                    const int y1 = std::min(static_cast<int>(h), static_cast<int>(clip.bottom));
                    if (x1 <= x0 || y1 <= y0) return false;
                    for (int y = y0; y < y1; ++y) {
                        const auto* row = data + static_cast<size_t>(y) * pitch;
                        pixels.insert(pixels.end(), row + 4 * x0, row + 4 * x1);
                    }
                    return true;
                });
        };
        std::vector<uint8_t> partial, full, folding, resumed;
        if (!capture(3128., partial) || !capture(3900., full) || partial.empty() || partial == full) return false;
        dock.CloseFlowPills(3130.);
        if (!capture(3140., folding) || partial != folding) return false;
        dock.OpenFlowPills(key, dock.flow_pills, 3140.);
        return capture(3140., resumed) && resumed == partial;
    }

    static int RenderDesktopFlow(const std::filesystem::path& output, bool long_titles) {
        if (output.empty() || !output.is_absolute()) return 2;
        DesktopHostSession host({}, 0);
        auto& state = host.state_;
        auto& live = host.live_data_;
        auto& gfx = host.renderer_;
        constexpr model::RectI wa{0, 0, 1100, 670};
        if (!gfx.InitializeOffscreen(wa.w, wa.h)) return 2;
        gfx.Backdrop().SetUseVectorIconsOnly(true);
        state.monitors = {{L"demo", wa, wa, 96, true}};
        state.settings.tiles_enabled = false;
        state.settings.dock_enabled = true;
        state.settings.dock_style = 1;
        state.settings.dock_system_area = true;
        state.settings.dock_hide_taskbar = false;
        state.settings.dock_icon_size = 44;
        state.settings.wallpaper_preset = model::WallpaperPreset::Bloom;
        state.groups = model::MakeDefaultGroups(wa);
        if (state.groups.empty()) return 1;
        if (state.groups.size() > 2) state.groups.resize(2);
        for (size_t i = 0; i < state.groups.size(); ++i) {
            auto& g = state.groups[i];
            g.x = 48 + static_cast<int>(i) * 502;
            g.y = 54;
            g.title = i ? L"Design" : L"Documents";
            for (int j = 1; j <= 5; ++j) {
                model::DesktopItem file;
                file.name = (i ? L"Cover " : L"Brief ") + std::to_wstring(j) + (i ? L".png" : L".docx");
                file.path = L"C:\\Example\\" + file.name;
                file.extension = i ? L".png" : L".docx";
                file.pinned_group_id = g.id;
                state.items.push_back(std::move(file));
            }
        }
        int failed = 0;
        for (auto look : {"look-clean", "look-soft", "look-glass"}) {
            state.settings.dark_mode = std::string_view(look) != "look-soft";
            host.ExecuteContextMenuCommand(look, {});
            gfx.ReloadWallpaper(model::WallpaperPreset::Bloom, state.settings.dark_mode);
            host.RecomputeLayout();
            live.dock = {};
            live.dock.BuildDemoItems(true);
            live.dock.BuildDemoSystemSnapshot(false, true);
            const auto demo = live.dock.items;
            if (demo.size() < 4) return 1;
            for (size_t i = 0; i < 40; ++i) {
                auto it = demo[i % 4];
                it.key = L"sample-" + std::to_wstring(i);
                live.dock.items.push_back(std::move(it));
            }
            live.dock.ComputeGeometry(wa, state.settings, -1, 0, 0);
            std::vector<render::LiquidDockBarState::FlowPill> pills(15);
            for (size_t i = 0; i < pills.size(); ++i) {
                pills[i].title = L"Quarterly report " + std::to_wstring(i + 1);
                if (long_titles) {
                    const std::wstring prefixes[] = {L"Quarterly report ", L"年度计划与项目预算汇总", L"Café 📌 Résumé ",
                                                     L"東京オフィスの予定表", L"Design notes 🗂️ "};
                    pills[i].title = prefixes[i % 5] + std::to_wstring(i + 1);
                    pills[i].title.resize(255, i % 2 ? L'文' : L'W');
                }
                pills[i].hwnd = reinterpret_cast<HWND>(0x100 + i);
            }
            pills[1].focused = true;
            live.dock.OpenFlowPills(live.dock.items[2].key, std::move(pills), 1000);
            for (int tick = 1000; tick <= 2000; tick += 16)
                live.dock.ComputeGeometry(wa, state.settings, live.dock.items[2].rest_cx, 1, tick);
            if (live.dock.flow_pills.size() != 6) return 1;
            const auto last = live.dock.flow_pills.back().rect;
            const bool hit = live.dock.flow_pills.back().overflow == 10 &&
                live.dock.flow_pills_clip.right > live.dock.flow_pills_clip.left &&
                live.dock.HitTestFlowPill((last.left + last.right) * .5f, (last.top + last.bottom) * .5f) == 5;
            render::DesktopInteractionState inter{};
            inter.dock_now_ms = 2000;
            inter.force_opaque_wallpaper = true;
            inter.dock_bar_hovered = true;
            const auto png = output / (std::string(look) + ".png");
            // Verify actual composited pixels, not just hit boxes. Both frames use the same
            // positions, wallpaper and time, with only the window captions removed in the reference.
            std::vector<uint8_t> before;
            auto without = live.dock.flow_pills;
            for (auto& pill : live.dock.flow_pills) pill.title.clear();
            const bool have_reference = gfx.RenderCompositeMapped(state, host.group_views_, host.tile_board_rect_, live,
                inter, {}, [&](const uint8_t* data, uint32_t pitch, uint32_t, uint32_t height) {
                    before.assign(data, data + static_cast<size_t>(pitch) * height);
                    return true;
                });
            live.dock.flow_pills = std::move(without);
            size_t readable = 0;
            const bool compared = have_reference && gfx.RenderCompositeMapped(state, host.group_views_, host.tile_board_rect_,
                live, inter, {}, [&](const uint8_t* data, uint32_t pitch, uint32_t width, uint32_t height) {
                    if (before.size() != static_cast<size_t>(pitch) * height) return false;
                    for (const auto& pill : live.dock.flow_pills) {
                        int changed = 0;
                        const auto& r = pill.rect;
                        for (int y = std::max(0, static_cast<int>(r.top)); y < std::min(static_cast<int>(height), static_cast<int>(r.bottom)); ++y) {
                            for (int x = std::max(0, static_cast<int>(r.left)); x < std::min(static_cast<int>(width), static_cast<int>(r.right)); ++x) {
                                const size_t i = static_cast<size_t>(y) * pitch + x * 4;
                                if (std::abs(int(data[i+1]) - int(before[i+1])) > 28) ++changed;
                            }
                        }
                        if (changed >= 12) ++readable;
                    }
                    return true;
                });
            const bool png_ok = gfx.RenderCompositePng(png.wstring(), state, host.group_views_, host.tile_board_rect_, live, inter);
            if (long_titles) {
                // Measure full offscreen composition and readback after the first draw.
                for (int frame = 0; frame < 7; ++frame) {
                    const double start = NowAnimMs();
                    const bool mapped = gfx.RenderCompositeMapped(state, host.group_views_, host.tile_board_rect_,
                        live, inter, {}, [](const uint8_t*, uint32_t, uint32_t, uint32_t) { return true; });
                    if (!mapped) return 1;
                    std::printf("[COMPOSITE] look=%s frame=%d ms=%.3f\n", look, frame, NowAnimMs() - start);
                }
            }
            const bool complete = png_ok && hit && compared && readable == 6 && live.dock.HasAppOverflow() &&
                                  live.dock.flow_pills.size() == 6;
            const bool reversal = complete && CheckFlowReversal(host, wa, inter);
            const bool ok = complete && reversal;
            std::printf("title pixels continuous on leave and return=%d\n", reversal);
            std::printf("captions visible=%zu/6\n", readable);
            std::printf("[%s] %s, pages=%d, overflow row=%d\n", ok ? "PASS" : "FAIL", look,
                        static_cast<int>(live.dock.app_page_count), live.dock.flow_pills_above);
            failed += !ok;
        }
        gfx.Shutdown();
        return failed ? 1 : 0;
    }

    static int DesktopFlow() {
        DesktopHostSession host({}, 0);
        host.test_model_input_.clear();
        host.LoadOrInitModel();
        auto& state = host.state_;
        bool ok = true;
        const auto check = [&](bool pass, const char* label) {
            std::printf("[%s] %s\n", pass ? "PASS" : "FAIL", label);
            ok &= pass;
        };
        check(!state.settings.dock_enabled && !state.settings.dock_hide_taskbar && !state.settings.stage_manager,
              "first use preserves the Windows taskbar without stage or dock");
        state.monitors = {{L"display", {0, 0, 1536, 864}, {0, 0, 1536, 824}, 120, true}};
        state.groups.resize(1);
        state.groups[0].id = "sample";
        state.groups[0].title = L"Old";
        state.projects = {{L"Files", {L"C:\\sample.txt"}}};
        state.settings.dark_mode = true;
        host.RecomputeLayout();
        host.SaveNamedLayout(L"Work", false);
        state.groups[0].title = L"Updated";
        host.SaveNamedLayout(L"Other", false);
        overlays::ContextMenuSpec spec{};
        host.FillDesktopCommands(spec);
        check(spec.project_names == std::vector<std::wstring>{L"Files"} && spec.layout_names.size() == 2 &&
              spec.active_profile == L"Other", "menu built from live projects and layouts");
        host.ExecuteContextMenuCommand("profile-switch:0", spec);
        check(state.active_layout_profile == L"Work" && !state.groups.empty() && state.groups[0].title == L"Old" &&
              state.projects.size() == 1 && state.settings.dark_mode, "live layout switch keeps projects and visual preferences");
        spec = {};
        host.FillDesktopCommands(spec);
        host.ExecuteContextMenuCommand("profile-remember", spec);
        check(pulse::desktop::IsLayoutRemembered(state, L"Work"), "remember the chosen display configuration");
        host.ExecuteContextMenuCommand("look-glass", spec);
        check(state.settings.default_material == model::CardMaterial::LiquidGlass &&
              state.settings.card_opacity_percent == 72, "glass preset changes the material and opacity");
        host.ExecuteContextMenuCommand("look-clean", spec);
        check(state.settings.default_material == model::CardMaterial::Solid &&
              state.settings.card_opacity_percent == 92, "minimal preset is available from the desktop context menu");
        host.ExecuteContextMenuCommand("look-soft", spec);
        check(state.settings.default_material == model::CardMaterial::Acrylic &&
              state.settings.card_opacity_percent == 60 && state.settings.dark_mode, "soft preset retains the selected theme");
        DesktopHostSession reopened({}, 0);
        reopened.test_model_input_ = host.test_saved_model_;
        reopened.LoadOrInitModel();
        auto& loaded = reopened.state_;
        loaded.monitors = state.monitors;
        check(loaded.active_layout_profile == L"Work" && loaded.projects == state.projects &&
              pulse::desktop::IsLayoutRemembered(loaded, L"Work"), "restart restores binding and project membership");
        reopened.ExecuteContextMenuCommand("quick-project:0", spec);
        check(IsWindowVisible(reopened.quick_access_.Window()) != FALSE, "project command opens a real quick panel");
        reopened.quick_access_.Close();
        loaded.settings.active_scene = model::DesktopScene::Present;
        reopened.ExecuteContextMenuCommand("quick-project:0", spec);
        check(!reopened.quick_access_.Window(), "presentation mode suppresses quick access even with an old menu command");
        reopened.ExecuteContextMenuCommand("profile-delete", spec);
        check(loaded.layout_profiles.size() == 1 && loaded.active_layout_profile.empty() &&
              loaded.projects == state.projects, "deleting a layout never deletes project content");
        return ok ? 0 : 1;
    }

    static int DisplayFit() {
        DesktopHostSession host({}, 0);
        auto& state = host.state_;
        state.settings.dock_enabled = false;
        state.settings.tiles_enabled = true;
        state.widget_defaults_applied = true;
        for (int x : {880, 2000, 2108, 2216}) {
            model::DesktopTile t;
            t.id = std::to_string(x);
            t.free_placed = true;
            t.x = x; t.y = 152; t.w = t.h = 100;
            state.tiles.push_back(t);
        }
        const auto layout = [&](int w, int h, unsigned dpi) {
            state.monitors = {{L"display", {0, 0, w, h}, {0, 0, w, h}, dpi, true}};
            host.RecomputeLayout();
        };
        const auto rects = [&] {
            return model::CollectTileObstacleRects(state.tiles, host.tile_board_rect_, true);
        };
        layout(2458, 1496, 120);
        const auto original = rects();
        layout(1920, 1040, 96);
        const auto fitted = rects();
        bool ok = true;
        const auto check = [&](bool pass, const char* label) {
            std::printf("[%s] %s\n", pass ? "PASS" : "FAIL", label);
            ok &= pass;
        };
        bool visible = true, row = true;
        for (size_t i = 1; i < fitted.size(); ++i) {
            const auto r = fitted[i];
            visible &= r.x >= 0 && r.y >= 0 && r.right() <= 1920 && r.bottom() <= 1040;
            for (size_t j = 0; j < i; ++j) visible &= !r.intersects(fitted[j]);
            row &= r.y == fitted[1].y && r.x - fitted[1].x == static_cast<int>(i - 1) * 108;
        }
        check(visible, "three free tiles fully inside 1080p work area without overlap");
        check(row && fitted[0] == original[0], "right-hand row retains order and spacing; visible tile stays fixed");
        host.RecomputeLayout();
        check(rects() == fitted, "repeated layout is stable");
        host.SaveModel();
        DesktopHostSession reopened({}, 0);
        reopened.test_model_input_ = host.test_saved_model_;
        reopened.LoadOrInitModel();
        reopened.state_.monitors = state.monitors;
        reopened.RecomputeLayout();
        check(model::CollectTileObstacleRects(reopened.state_.tiles, reopened.tile_board_rect_, true) == fitted,
              "reopening the layout on the external display produces the same positions");
        layout(2458, 1496, 120);
        check(rects() == original, "returning to 125 percent restores original positions");
        reopened.state_.monitors = state.monitors;
        reopened.RecomputeLayout();
        check(model::CollectTileObstacleRects(reopened.state_.tiles, reopened.tile_board_rect_, true) == original,
              "saving on the smaller display preserves laptop positions across restart");
        return ok ? 0 : 1;
    }


    static int DisplayFitInteraction(const std::wstring& output) {
        DesktopHostSession host({}, 0);
        auto& state = host.state_;
        state.settings.dock_enabled = false;
        state.settings.tiles_enabled = true;
        state.monitors = {{L"external", {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 96, true}};
        model::DesktopGroup group;
        group.id = "keep"; group.title = L"Workspace"; group.x = 1544; group.y = 120;
        group.cols = 3; group.visible_rows = 2;
        state.groups.push_back(group);
        for (const auto& t : model::MakeDefaultTiles()) {
            if (t.kind != model::TileKind::ThisPC && t.kind != model::TileKind::DiskRing &&
                t.kind != model::TileKind::PulseLauncher) continue;
            auto card = t;
            card.x = 1888 + 108 * static_cast<int>(state.tiles.size()); card.y = 152;
            card.free_placed = true;
            state.tiles.push_back(card);
        }
        host.RecomputeLayout();
        if (state.tiles.size() != 3 || host.group_views_.empty()) return 2;
        bool ok = true;
        for (const auto& card : state.tiles) {
            const auto r = render::DesktopRenderer::ComputeTileRectInline(host.tile_board_rect_, card);
            const int x = r.x + r.w / 2, y = r.y + r.h / 2;
            bool handled = false;
            host.OnSurfaceMessage(nullptr, WM_MOUSEMOVE, 0, MAKELPARAM(x, y), handled);
            ok &= handled && host.interaction_.hovered_tile_id == card.id && !r.intersects(host.group_views_[0].frame)
                  && r.x >= 0 && r.right() <= 1920 && r.y >= 0 && r.bottom() <= 1040;
            std::printf("%s=(%d,%d,%d,%d) hover=%s\n", card.id.c_str(), r.x, r.y, r.w, r.h,
                        host.interaction_.hovered_tile_id.c_str());
        }
        std::printf("[%s] renderer rectangles, group clearance and host mouse hit targets\n", ok ? "PASS" : "FAIL");
        if (!output.empty()) {
            render::DesktopRenderer renderer;
            if (!renderer.InitializeOffscreen(1920, 1040)) return 3;
            renderer.Backdrop().SetUseVectorIconsOnly(true);
            if (!renderer.RenderCompositePng(output, state, host.group_views_, host.tile_board_rect_,
                                             host.live_data_, host.interaction_)) return 4;
        }
        // A deliberate move on the external display becomes the preferred location.
        const auto moved = model::PreviewTileReorder(state.tiles, 0, {240, 400},
                                                     {0, 0, 1920, 1040}, host.tile_board_rect_, {});
        if (!moved.valid) return 5;
        state.tiles = moved.updated_tiles;
        const auto expected = model::ResolveTileRect(state.tiles[0], host.tile_board_rect_);
        state.monitors[0].work_area = {0, 0, 2458, 1496};
        host.RecomputeLayout();
        const bool kept = model::ResolveTileRect(state.tiles[0], host.tile_board_rect_) == expected;
        std::printf("[%s] manual move survives reconnect\n", kept ? "PASS" : "FAIL");
        return ok && kept ? 0 : 1;
    }

    static int Run() {
        int cases=0,failed=0;
        const auto check=[&](bool ok,const char* label){++cases;failed+=!ok;std::printf("[%s] %s\n",ok?"PASS":"FAIL",label);};
        DesktopHostSession host({},0);
        auto load=[&](std::string text) {
            host.state_={}; host.test_saved_model_="not-written";
            host.test_model_input_=std::move(text);host.LoadOrInitModel();
        };
        model::DesktopModelState cleared;
        cleared.tiles=model::MakeDefaultTiles();cleared.widget_defaults_applied=true;
        cleared.tiles.clear();
        load(model::SerializeModelStateJson(cleared));
        check(host.state_.tiles.empty(),"deleting all tiles survives actual host load");
        check(host.test_saved_model_=="not-written","loading does not rewrite persisted model");
        host.SaveModel();const auto once=host.test_saved_model_;
        load(once);
        check(host.state_.tiles.empty(),"saved empty board remains empty across second restart");
        load(R"({"version":1,"tiles":[]})");
        check(host.state_.tiles.empty(),"explicit empty array without migration marker stays empty");
        load(" \n {\"version\":1, \"t\\u0069les\" : [ ] } \t");
        check(host.state_.tiles.empty(),"escaped top-level tiles key and whitespace preserve empty intent");
        load(R"({"version":1,"settings":{"tiles_enabled":false},"tiles":[]})");
        check(host.state_.tiles.empty()&&!host.state_.settings.tiles_enabled,"disabled empty board stays disabled and empty");
        load(R"({"version":1})");
        check(!host.state_.tiles.empty(),"legacy model missing tiles field receives initial defaults");
        load(R"({"version":1,"metadata":{"tiles":[]}})");
        check(!host.state_.tiles.empty(),"nested tiles key does not suppress legacy initialization");
        load(R"({"version":1,"note":"\"tiles\":[]"})");
        check(!host.state_.tiles.empty(),"text mentioning tiles is not a root field");
        model::DesktopModelState custom;custom.widget_defaults_applied=true;
        model::DesktopTile tile;tile.id="retained-note";tile.kind=model::TileKind::StickyNote;tile.note_body=L"保留内容";
        custom.tiles={tile};load(model::SerializeModelStateJson(custom));
        check(host.state_.tiles.size()==1&&host.state_.tiles[0].id==tile.id&&host.state_.tiles[0].note_body==tile.note_body,
              "nonempty customized board is not replaced or padded");
        for(const auto* broken:{R"({"version":1,"tiles":null})",R"({"version":1,"tiles":[1]})",R"({"version":1,"tiles":[)",R"({"version":999,"tiles":[]})"}) {
            load(broken);check(!host.state_.tiles.empty(),"invalid model follows existing default initialization instead of empty intent");
            check(host.test_saved_model_=="not-written","invalid load never overwrites source automatically");
        }
        load({});check(!host.state_.tiles.empty(),"missing model still creates initial tile board");
        {
            model::DesktopModelState glass_video;
            glass_video.widget_defaults_applied = true;
            glass_video.tiles = model::MakeDefaultTiles();
            glass_video.settings.default_material = model::CardMaterial::LiquidGlass;
            glass_video.settings.glass_preset = 4;
            glass_video.settings.glass_live_rate = 2;
            glass_video.settings.glass_options.thickness = 34.0;
            glass_video.settings.glass_options.ior = 1.65;
            glass_video.video_wallpaper.active = true;
            glass_video.video_wallpaper.source_path = L"C:\\Videos\\summer.mp4";
            glass_video.video_wallpaper.fill_mode = video::VideoFillMode::Fit;
            load(model::SerializeModelStateJson(glass_video));
            check(host.state_.settings.default_material == model::CardMaterial::LiquidGlass &&
                  host.state_.settings.glass_live_rate == 2 &&
                  host.state_.settings.glass_options == glass_video.settings.glass_options &&
                  host.state_.video_wallpaper.active &&
                  host.state_.video_wallpaper.source_path == L"C:\\Videos\\summer.mp4" &&
                  host.state_.video_wallpaper.fill_mode == video::VideoFillMode::Fit,
                  "Liquid Glass and active video wallpaper survive host model load");
            ipc::Frame req{};
            req.type = ipc::MessageType::SettingsSync;
            req.request_id = 1;
            const std::string body = "{\"request_host_sync\":true}";
            req.payload.assign(body.begin(), body.end());
            host.ipc_inbox_.push_back(std::move(req));
            host.DrainIpcInbox();
            check(host.state_.settings.default_material == model::CardMaterial::LiquidGlass &&
                  host.state_.settings.glass_live_rate == 2 &&
                  host.state_.settings.glass_options == glass_video.settings.glass_options &&
                  host.state_.video_wallpaper.active &&
                  host.test_saved_model_ == "not-written",
                  "request_host_sync leaves persisted Liquid Glass and active video wallpaper untouched");
        }
        std::printf("Tile persistence host: %d cases, %d failures\n",cases,failed);
        return failed?1:0;
    }
};
}
int main(int argc, char** argv) {
    setvbuf(stdout,nullptr,_IONBF,0);
    if (argc == 2 && std::string_view(argv[1]) == "--desktop-flow") {
        const auto name = L"PulseDesktopFlowTest-" + std::to_wstring(GetCurrentProcessId());
        HDESK original = GetThreadDesktop(GetCurrentThreadId());
        HDESK desk = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!desk || !SetThreadDesktop(desk)) return 2;
        SetEnvironmentVariableW(L"PULSE_DESKTOP_HEADLESS_TEST", L"1");
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const int result = DesktopPersistenceHostTestPeer::DesktopFlow();
        CoUninitialize();
        SetThreadDesktop(original);
        CloseDesktop(desk);
        return result;
    }
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    const bool long_titles = argc == 3 && std::string_view(argv[1]) == "--render-desktop-flow-long";
    if (argc == 3 && (long_titles || std::string_view(argv[1]) == "--render-desktop-flow")) {
        const int code = DesktopPersistenceHostTestPeer::RenderDesktopFlow(argv[2], long_titles);
        CoUninitialize();
        return code;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--display-fit-interaction") {
        const int result = DesktopPersistenceHostTestPeer::DisplayFitInteraction(argc == 3 ? std::filesystem::path(argv[2]).wstring() : L"");
        CoUninitialize();
        return result;
    }
    const int result = argc == 2 && std::string_view(argv[1]) == "--display-fit"
        ? DesktopPersistenceHostTestPeer::DisplayFit() : DesktopPersistenceHostTestPeer::Run();
    CoUninitialize();return result;
}

