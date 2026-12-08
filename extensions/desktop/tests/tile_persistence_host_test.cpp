// Test actual host load/save logic without reading or writing user preferences.
#define PULSE_DESKTOP_DRAG_TEST 1
#define PULSE_DESKTOP_PERSISTENCE_TEST 1
#define main DesktopPluginEntryForPersistenceTest
#include "host/host_main.cpp"
#undef main

namespace {
struct DesktopPersistenceHostTestPeer {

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
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    if (argc >= 2 && std::string_view(argv[1]) == "--display-fit-interaction") {
        const int result = DesktopPersistenceHostTestPeer::DisplayFitInteraction(argc == 3 ? std::filesystem::path(argv[2]).wstring() : L"");
        CoUninitialize();
        return result;
    }
    const int result = argc == 2 && std::string_view(argv[1]) == "--display-fit"
        ? DesktopPersistenceHostTestPeer::DisplayFit() : DesktopPersistenceHostTestPeer::Run();
    CoUninitialize();return result;
}

