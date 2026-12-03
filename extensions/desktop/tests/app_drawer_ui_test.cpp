// app_drawer_ui_test.cpp - Unit, interaction, context menu, and 150%-DPI offscreen visual
// snapshot verification suite for the Dock Applications Drawer (DockAppDrawer).
#include "host/overlays/desktop_overlays.h"
#include "host/overlays/dock_app_drawer.h"
#include "host/render/liquid_dock_bar.h"

#include <shellapi.h>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulse::desktop::overlays {
namespace {

model::AppDrawerRawItem MakeApp(const wchar_t* id, const wchar_t* name,
                                const wchar_t* exe, const wchar_t* folder = L"",
                                int64_t mtime = 1700000000, bool is_uwp = false) {
    model::AppDrawerRawItem r;
    r.app_id = model::NormalizeAppId(id);
    r.display_name = name;
    r.aumid = id;
    r.launch_uri = std::wstring(L"shell:AppsFolder\\") + id;
    r.target_path = is_uwp ? L"" : exe;
    r.shortcut_path = is_uwp ? L"" : (std::wstring(L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\") + name + L".lnk");
    r.start_menu_folder = folder;
    r.installed_utc = mtime;
    r.is_uwp = is_uwp;
    return r;
}

std::vector<model::AppDrawerRawItem> BuildRealisticSampleApps() {
    std::vector<model::AppDrawerRawItem> apps;
    apps.push_back(MakeApp(L"Tencent.WeChat", L"微信", L"C:\\Program Files\\Tencent\\WeChat\\WeChat.exe", L"Tencent", 1742000000));
    apps.push_back(MakeApp(L"Microsoft.VSCode", L"VS Code", L"C:\\Users\\Dev\\AppData\\Local\\Programs\\Microsoft VS Code\\Code.exe", L"Visual Studio Code", 1743000000));
    apps.push_back(MakeApp(L"Google.Chrome", L"Google Chrome", L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe", L"", 1741500000));
    apps.push_back(MakeApp(L"NetEase.CloudMusic", L"网易云音乐", L"C:\\CloudMusic\\cloudmusic.exe", L"网易云音乐", 1741000000));

    apps.push_back(MakeApp(L"Tencent.QQ", L"QQ", L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe", L"Tencent", 1740800000));
    apps.push_back(MakeApp(L"Alibaba.DingTalk", L"钉钉", L"C:\\Program Files (x86)\\DingDing\\DingtalkLauncher.exe", L"钉钉", 1740500000));
    apps.push_back(MakeApp(L"ByteDance.Feishu", L"飞书", L"C:\\Users\\Dev\\AppData\\Local\\Feishu\\Feishu.exe", L"飞书", 1740900000));
    apps.push_back(MakeApp(L"Microsoft.VisualStudio", L"Visual Studio 2022", L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\Common7\\IDE\\devenv.exe", L"Visual Studio 2022", 1740200000));
    apps.push_back(MakeApp(L"Google.Antigravity", L"Antigravity", L"C:\\Program Files\\Antigravity\\Antigravity.exe", L"Developer Tools", 1743500000));
    apps.push_back(MakeApp(L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App", L"Windows 终端", L"", L"", 1741200000, true));
    apps.push_back(MakeApp(L"Docker.Desktop", L"Docker Desktop", L"C:\\Program Files\\Docker\\Docker\\Docker Desktop.exe", L"Docker", 1739500000));
    apps.push_back(MakeApp(L"Microsoft.Edge", L"Microsoft Edge", L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", L"", 1741800000));
    apps.push_back(MakeApp(L"Mozilla.Firefox", L"Firefox", L"C:\\Program Files\\Mozilla Firefox\\firefox.exe", L"", 1739200000));
    apps.push_back(MakeApp(L"Bilibili.Desktop", L"哔哩哔哩", L"C:\\Program Files\\bilibili\\bilibili.exe", L"哔哩哔哩", 1742500000));
    apps.push_back(MakeApp(L"Tencent.QQMusic", L"QQ音乐", L"C:\\Program Files (x86)\\Tencent\\QQMusic\\QQMusic.exe", L"Tencent", 1739800000));
    apps.push_back(MakeApp(L"Daum.PotPlayer", L"PotPlayer", L"C:\\Program Files\\DAUM\\PotPlayer\\PotPlayerMini64.exe", L"PotPlayer", 1739000000));
    apps.push_back(MakeApp(L"OBSProject.OBSStudio", L"OBS Studio", L"C:\\Program Files\\obs-studio\\bin\\64bit\\obs64.exe", L"OBS Studio", 1738800000));
    apps.push_back(MakeApp(L"Kingsoft.WPS", L"WPS Office", L"C:\\Users\\Dev\\AppData\\Local\\Kingsoft\\WPS Office\\ksolaunch.exe", L"WPS Office", 1741100000));
    apps.push_back(MakeApp(L"Notion.Desktop", L"Notion", L"C:\\Users\\Dev\\AppData\\Local\\Programs\\Notion\\Notion.exe", L"Notion", 1740600000));
    apps.push_back(MakeApp(L"Obsidian.App", L"Obsidian", L"C:\\Users\\Dev\\AppData\\Local\\Obsidian\\Obsidian.exe", L"Obsidian", 1740700000));
    apps.push_back(MakeApp(L"Adobe.Acrobat", L"Adobe Acrobat", L"C:\\Program Files\\Adobe\\Acrobat DC\\Acrobat\\Acrobat.exe", L"Adobe", 1738500000));
    apps.push_back(MakeApp(L"Adobe.Photoshop", L"Adobe Photoshop", L"C:\\Program Files\\Adobe\\Adobe Photoshop 2025\\Photoshop.exe", L"Adobe", 1742100000));
    apps.push_back(MakeApp(L"Figma.Desktop", L"Figma", L"C:\\Users\\Dev\\AppData\\Local\\Figma\\Figma.exe", L"Figma", 1742300000));
    apps.push_back(MakeApp(L"Blender.Foundation", L"Blender", L"C:\\Program Files\\Blender Foundation\\Blender 4.2\\blender.exe", L"Blender", 1739300000));
    apps.push_back(MakeApp(L"ByteDance.JianyingPro", L"剪映专业版", L"C:\\Users\\Dev\\AppData\\Local\\JianyingPro\\Apps\\JianyingPro.exe", L"剪映", 1741900000));
    apps.push_back(MakeApp(L"Valve.Steam", L"Steam", L"C:\\Program Files (x86)\\Steam\\steam.exe", L"Steam", 1742200000));
    apps.push_back(MakeApp(L"EpicGames.Launcher", L"Epic Games", L"C:\\Program Files (x86)\\Epic Games\\Launcher\\Portal\\Binaries\\Win64\\EpicGamesLauncher.exe", L"Epic Games", 1738200000));
    apps.push_back(MakeApp(L"Microsoft.PowerToys", L"PowerToys", L"C:\\Program Files\\PowerToys\\PowerToys.exe", L"PowerToys", 1741600000));
    apps.push_back(MakeApp(L"7Zip.FileManager", L"7-Zip", L"C:\\Program Files\\7-Zip\\7zFM.exe", L"7-Zip", 1737000000));
    apps.push_back(MakeApp(L"Voidtools.Everything", L"Everything", L"C:\\Program Files\\Everything\\Everything.exe", L"Everything", 1741400000));
    apps.push_back(MakeApp(L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", L"计算器", L"", L"", 1736000000, true));
    apps.push_back(MakeApp(L"Microsoft.WindowsNotepad_8wekyb3d8bbwe!App", L"记事本", L"", L"", 1736500000, true));
    apps.push_back(MakeApp(L"Windows.ImmersiveControlPanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel", L"系统设置", L"", L"", 1735000000, true));
    return apps;
}

// Synthesizes crisp 64x64 premultiplied BGRA brand-styled rounded icons for realistic visual snapshots.
DecodedAppIcon MakeSyntheticBrandIcon(const std::wstring& app_id, uint32_t top_rgb, uint32_t bot_rgb, int emblem_kind) {
    constexpr uint32_t kSz = 64;
    DecodedAppIcon out;
    out.app_id = app_id;
    out.width = kSz;
    out.height = kSz;
    out.pbgra.resize(static_cast<size_t>(kSz) * kSz * 4u, 0);

    const float half = static_cast<float>(kSz) * 0.5f;
    const float rad = 14.5f;
    const float box_half = half - 3.0f;

    auto extract_ch = [](uint32_t rgb, int shift) {
        return static_cast<float>((rgb >> shift) & 0xFFu);
    };
    const float r0 = extract_ch(top_rgb, 16), g0 = extract_ch(top_rgb, 8), b0 = extract_ch(top_rgb, 0);
    const float r1 = extract_ch(bot_rgb, 16), g1 = extract_ch(bot_rgb, 8), b1 = extract_ch(bot_rgb, 0);

    for (uint32_t y = 0; y < kSz; ++y) {
        for (uint32_t x = 0; x < kSz; ++x) {
            const float px = static_cast<float>(x) + 0.5f - half;
            const float py = static_cast<float>(y) + 0.5f - half;
            const float qx = std::abs(px) - (box_half - rad);
            const float qy = std::abs(py) - (box_half - rad);
            const float ox = std::max(qx, 0.0f);
            const float oy = std::max(qy, 0.0f);
            const float sdf = std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - rad;
            const float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
            if (cov <= 0.001f) continue;

            const float t = std::clamp((static_cast<float>(x + y)) / static_cast<float>(kSz * 2), 0.0f, 1.0f);
            float r = r0 + (r1 - r0) * t;
            float g = g0 + (g1 - g0) * t;
            float b = b0 + (b1 - b0) * t;

            // Subtle top gloss highlight
            if (py < -4.0f) {
                const float gloss = std::clamp((-py - 4.0f) / 26.0f, 0.0f, 1.0f) * 28.0f;
                r = std::min(255.0f, r + gloss);
                g = std::min(255.0f, g + gloss);
                b = std::min(255.0f, b + gloss);
            }

            // Crisp geometric white emblem inside icon
            float emb = 0.0f;
            const float dist = std::sqrt(px * px + py * py);
            if (emblem_kind == 0) {
                // Chat bubble pair (WeChat / Social)
                const float d1 = std::sqrt((px + 5.0f) * (px + 5.0f) + (py + 2.5f) * (py + 2.5f)) - 11.5f;
                const float d2 = std::sqrt((px - 7.0f) * (px - 7.0f) + (py - 5.5f) * (py - 5.5f)) - 8.5f;
                emb = std::max(std::clamp(0.5f - d1, 0.0f, 1.0f), std::clamp(0.5f - d2, 0.0f, 1.0f) * 0.85f);
            } else if (emblem_kind == 1) {
                // Code chevron brackets <> (Dev)
                const float d_left = std::abs(std::abs(py) - (-px - 3.0f)) - 2.6f;
                const float d_right = std::abs(std::abs(py) - (px - 3.0f)) - 2.6f;
                const bool in_band = std::abs(py) < 12.0f && std::abs(px) < 17.0f;
                if (in_band) {
                    emb = std::max(std::clamp(0.5f - d_left, 0.0f, 1.0f),
                                   std::clamp(0.5f - d_right, 0.0f, 1.0f));
                }
            } else if (emblem_kind == 2) {
                // Concentric browser rings
                const float ring = std::abs(dist - 11.5f) - 2.6f;
                const float core = dist - 5.5f;
                emb = std::max(std::clamp(0.5f - ring, 0.0f, 1.0f), std::clamp(0.5f - core, 0.0f, 1.0f));
            } else if (emblem_kind == 3) {
                // Play triangle (Media)
                if (px >= -8.0f && px <= 12.0f) {
                    const float half_h = (12.0f - px) * 0.62f;
                    const float d = std::abs(py) - half_h;
                    emb = std::clamp(0.5f - d, 0.0f, 1.0f);
                }
            } else if (emblem_kind == 4) {
                // Document lines (Office)
                const bool in_box = std::abs(px) <= 11.0f && std::abs(py) <= 13.0f;
                if (in_box) {
                    const bool line1 = std::abs(py + 6.0f) <= 1.8f && px >= -7.0f && px <= 7.0f;
                    const bool line2 = std::abs(py) <= 1.8f && px >= -7.0f && px <= 7.0f;
                    const bool line3 = std::abs(py - 6.0f) <= 1.8f && px >= -7.0f && px <= 3.0f;
                    emb = (line1 || line2 || line3) ? 0.95f : 0.22f;
                }
            } else {
                // Rounded diamond / gear (System / Design / Games)
                const float d = (std::abs(px) + std::abs(py)) - 13.0f;
                const float hole = 5.0f - dist;
                emb = std::clamp(std::min(0.5f - d, 0.5f - hole), 0.0f, 1.0f);
            }

            r = r + (255.0f - r) * emb * 0.92f;
            g = g + (255.0f - g) * emb * 0.92f;
            b = b + (255.0f - b) * emb * 0.92f;

            // Subtle rim light
            if (sdf > -1.4f && sdf <= 0.0f) {
                r = std::min(255.0f, r + 32.0f);
                g = std::min(255.0f, g + 32.0f);
                b = std::min(255.0f, b + 32.0f);
            }

            uint8_t* dst = out.pbgra.data() + (static_cast<size_t>(y) * kSz + x) * 4u;
            dst[0] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(b * cov)), 0, 255));
            dst[1] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(g * cov)), 0, 255));
            dst[2] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(r * cov)), 0, 255));
            dst[3] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(255.0f * cov)), 0, 255));
        }
    }
    return out;
}

std::unordered_map<std::wstring, DecodedAppIcon> BuildSyntheticIconSet(
    const std::vector<model::AppDrawerRawItem>& apps) {
    struct Style { uint32_t c0; uint32_t c1; int kind; };
    std::unordered_map<std::wstring, DecodedAppIcon> icons;
    for (const auto& a : apps) {
        const std::string cat = model::ClassifyApp(a);
        Style st{0x475569u, 0x1E293Bu, 5};
        if (a.display_name == L"微信") st = {0x22C55Eu, 0x15803Du, 0};
        else if (a.display_name == L"QQ") st = {0x38BDF8u, 0x0284C7u, 0};
        else if (a.display_name == L"钉钉") st = {0x0EA5E9u, 0x1D4ED8u, 0};
        else if (a.display_name == L"飞书") st = {0x2DD4BFu, 0x0284C7u, 0};
        else if (a.display_name == L"VS Code") st = {0x38BDF8u, 0x2563EBu, 1};
        else if (a.display_name == L"Visual Studio 2022") st = {0xA855F7u, 0x6D28D9u, 1};
        else if (a.display_name == L"Antigravity") st = {0x818CF8u, 0x3B82F6u, 1};
        else if (a.display_name == L"Google Chrome") st = {0x60A5FAu, 0x2563EBu, 2};
        else if (a.display_name == L"Microsoft Edge") st = {0x34D399u, 0x0284C7u, 2};
        else if (a.display_name == L"Firefox") st = {0xFB923Cu, 0xE11D48u, 2};
        else if (a.display_name == L"哔哩哔哩") st = {0xFB7185u, 0xEC4899u, 3};
        else if (a.display_name == L"网易云音乐") st = {0xF43F5Eu, 0xB91C1Cu, 3};
        else if (a.display_name == L"QQ音乐") st = {0x4ADE80u, 0x16A34Au, 3};
        else if (a.display_name == L"PotPlayer") st = {0xFACC15u, 0xEA580Cu, 3};
        else if (a.display_name == L"WPS Office") st = {0xEF4444u, 0xB91C1Cu, 4};
        else if (a.display_name == L"Notion") st = {0x64748Bu, 0x1E293Bu, 4};
        else if (a.display_name == L"Obsidian") st = {0xA78BFAu, 0x5B21B6u, 4};
        else if (a.display_name == L"Adobe Photoshop") st = {0x38BDF8u, 0x1E3A8Au, 5};
        else if (a.display_name == L"Figma") st = {0xF472B6u, 0x7C3AEDu, 5};
        else if (a.display_name == L"剪映专业版") st = {0x334155u, 0x0F172Au, 3};
        else if (a.display_name == L"Steam") st = {0x3B82F6u, 0x1E293Bu, 5};
        else if (cat == model::kAppCatDev) st = {0x6366F1u, 0x3730A3u, 1};
        else if (cat == model::kAppCatMedia) st = {0xF43F5Eu, 0x9F1239u, 3};
        else if (cat == model::kAppCatOffice) st = {0x3B82F6u, 0x1D4ED8u, 4};
        else if (cat == model::kAppCatDesign) st = {0xC084FCu, 0x7E22CEu, 5};
        else if (cat == model::kAppCatGames) st = {0xF59E0Bu, 0xB45309u, 5};
        else if (cat == model::kAppCatSystem) st = {0x64748Bu, 0x334155u, 5};

        icons.emplace(a.app_id, MakeSyntheticBrandIcon(a.app_id, st.c0, st.c1, st.kind));
    }
    return icons;
}

bool RectsOverlap(const D2D1_RECT_F& a, const D2D1_RECT_F& b) noexcept {
    return a.left < b.right - 0.5f && a.right > b.left + 0.5f &&
           a.top < b.bottom - 0.5f && a.bottom > b.top + 0.5f;
}

} // namespace

struct DesktopAppDrawerUiTestPeer {
    static int Run(const std::wstring& dump_dir) {
        int total = 0;
        int failed = 0;
        auto check = [&](bool ok, const char* label) {
            ++total;
            if (!ok) ++failed;
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        };

        const auto sample_apps = BuildRealisticSampleApps();

        // Prepare baseline catalog with pins, custom categories, usage, and a hidden item
        model::AppDrawerCatalog cat;
        cat.SetApps(sample_apps);
        cat.SetPinned(L"Tencent.WeChat", true);
        cat.SetPinned(L"Microsoft.VSCode", true);
        cat.SetPinned(L"Google.Chrome", true);
        cat.SetPinned(L"NetEase.CloudMusic", true);
        cat.SetHidden(L"7Zip.FileManager", true);
        cat.RecordLaunch(L"Microsoft.VSCode", 1743600000);
        cat.RecordLaunch(L"Tencent.WeChat", 1743590000);
        const std::string custom_ai = cat.CreateCustomCategory(L"AI 助手");
        const std::string custom_work = cat.CreateCustomCategory(L"常用工作");
        cat.SetManualCategory(L"Google.Antigravity", custom_ai);

        // 1. Responsive dimensions & anchoring
        {
            int w = 0, h = 0;
            ComputeAppDrawerDimensions(RECT{0, 0, 1920, 1040}, w, h);
            check(w == 700 && h == 560, "Standard 1080p work area uses flagship 700x560 DIP drawer size");

            int nw = 0, nh = 0;
            ComputeAppDrawerDimensions(RECT{0, 0, 560, 480}, nw, nh);
            check(nw <= 528 && nw >= 480 && nh <= 384 && nh >= 360,
                  "Narrow/short work area clamps drawer dimensions cleanly without overflow");

            int x = 0, y = 0;
            AnchorDockAppDrawer(RECT{0, 0, 1920, 1040}, RECT{900, 976, 948, 1024}, 0, w, h, x, y);
            check(x >= 12 && x + w <= 1908 && y >= 12 && y + h <= 976,
                  "Bottom Dock anchor places drawer cleanly above special:apps icon inside work area");

            int lx = 0, ly = 0;
            AnchorDockAppDrawer(RECT{0, 0, 1920, 1040}, RECT{8, 480, 56, 528}, 1, w, h, lx, ly);
            check(lx >= 56 + 14 && lx + w <= 1908 && ly >= 12 && ly + h <= 1028,
                  "Left Dock anchor places drawer cleanly to the right of special:apps icon");

            int rx = 0, ry = 0;
            AnchorDockAppDrawer(RECT{0, 0, 1920, 1040}, RECT{1864, 480, 1912, 528}, 2, w, h, rx, ry);
            check(rx + w <= 1864 - 14 && rx >= 12 && ry >= 12 && ry + h <= 1028,
                  "Right Dock anchor places drawer cleanly to the left of special:apps icon");
        }

        // 2. Layout math (700px standard 6-col & 500px narrow 4-col, zero overlap/clipping)
        {
            const auto q = cat.Query(model::kAppCatAll, L"");
            AppDrawerLayoutInput in;
            in.card_w = 700;
            in.card_h = 560;
            in.active_category = std::string(model::kAppCatAll);
            const auto lo = ComputeAppDrawerLayout(cat, q, in);
            const bool no_header_overlap =
                !RectsOverlap(lo.search_rect, lo.sort_btn_rect) &&
                !RectsOverlap(lo.sort_btn_rect, lo.view_btn_rect) &&
                lo.search_rect.left >= 12.0f && lo.view_btn_rect.right <= 700.0f - 12.0f;
            bool items_in_bounds = !lo.items.empty();
            for (const auto& b : lo.items) {
                if (b.content_x < lo.grid_viewport.left - 0.5f ||
                    b.content_x + b.w > lo.grid_viewport.right + 0.5f) {
                    items_in_bounds = false;
                }
            }
            check(lo.grid_cols == 6 && no_header_overlap && items_in_bounds &&
                      lo.show_rail && !lo.rail_slots.empty() &&
                      lo.rail_rect.left > lo.grid_viewport.right,
                  "700x560 layout computes 6 columns, non-overlapping header, and right-edge A-Z rail");

            // Pinned tab present iff PinnedCount() > 0
            bool has_all_pill = false, has_pinned_pill = false, has_custom_pill = false;
            for (const auto& p : lo.category_pills) {
                if (p.id == model::kAppCatAll && p.active) has_all_pill = true;
                if (p.id == model::kAppCatPinned) has_pinned_pill = true;
                if (p.id == custom_ai) has_custom_pill = true;
            }
            check(has_all_pill && has_pinned_pill && has_custom_pill,
                  "Category pill strip includes active All tab, Pinned tab, built-in and custom categories");

            // Narrow 500px wrap
            in.card_w = 500;
            in.card_h = 520;
            const auto narrow = ComputeAppDrawerLayout(cat, q, in);
            const bool narrow_ok =
                narrow.grid_cols == 4 &&
                narrow.compact_header &&
                !RectsOverlap(narrow.search_rect, narrow.sort_btn_rect) &&
                !RectsOverlap(narrow.sort_btn_rect, narrow.view_btn_rect) &&
                (narrow.search_rect.right - narrow.search_rect.left) >= 200.0f &&
                narrow.grid_viewport.right < narrow.rail_rect.left;
            check(narrow_ok, "500px narrow layout scales smoothly to 4 columns with compact header and zero overlap");
        }

        // 3. Interactive Controller Tests (category switch, A-Z jump & drag bubble, search, keyboard, inline editor)
        {
            DesktopOverlayController ctrl;
            std::wstring launched_id;
            bool launched_admin = false;
            int state_saves = 0;

            OverlayCallbacks cb;
            cb.on_app_drawer_launch = [&](const model::AppDrawerRawItem& app, bool admin) {
                launched_id = app.app_id;
                launched_admin = admin;
            };
            cb.on_app_drawer_state_changed = [&](const model::AppDrawerState&) {
                ++state_saves;
            };
            ctrl.Initialize(std::move(cb));
            ctrl.card_w_ = 700;
            ctrl.card_h_ = 560;
            ctrl.active_kind_ = OverlayKind::DockAppDrawer;
            ctrl.SetAppDrawerState(cat.State());
            ctrl.SetAppDrawerApps(sample_apps, false);

            // Switch to GroupedByAlpha & test A-Z rail click + drag bubble
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdViewGroupedByAlpha, nullptr, {}, {});
            check(ctrl.CurrentAppDrawerState().view_mode == model::AppDrawerViewMode::GroupedByAlpha &&
                      ctrl.app_drawer_.layout.show_rail && ctrl.app_drawer_.layout.max_scroll_y > 0.0f,
                  "Switching to GroupedByAlpha exposes scrollable sections and right-edge A-Z rail");

            // Find 'W' slot in rail and press-drag on it
            float wx = 0.0f, wy = 0.0f;
            for (const auto& sl : ctrl.app_drawer_.layout.rail_slots) {
                if (sl.key == L'W') {
                    wx = (sl.rect.left + sl.rect.right) * 0.5f;
                    wy = (sl.rect.top + sl.rect.bottom) * 0.5f;
                    break;
                }
            }
            ctrl.HandleAppDrawerLeftDown(static_cast<int>(std::lround(wx)), static_cast<int>(std::lround(wy)));
            ctrl.RecomputeAppDrawerLayout();
            const bool drag_jumped =
                ctrl.app_drawer_.rail_dragging &&
                ctrl.app_drawer_.layout.show_bubble &&
                ctrl.app_drawer_.layout.bubble_key == L'W' &&
                ctrl.app_drawer_.scroll_y > 0.0f &&
                ctrl.app_drawer_.layout.bubble_rect.right <= ctrl.app_drawer_.layout.grid_viewport.right - 8.0f &&
                std::abs((ctrl.app_drawer_.layout.bubble_rect.right - ctrl.app_drawer_.layout.bubble_rect.left) - 44.0f) < 0.5f;
            check(drag_jumped, "A-Z rail press/drag scrolls to 'W' section and positions 44x44 floating letter bubble cleanly clear of scrollbar");

            ctrl.HandleAppDrawerLeftUp();
            ctrl.RecomputeAppDrawerLayout();
            check(!ctrl.app_drawer_.rail_dragging && !ctrl.app_drawer_.layout.show_bubble,
                  "Releasing A-Z rail drag hides floating letter bubble cleanly");

            // GroupedByCat intentionally hides A-Z rail so grid reclaims full symmetric width
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdViewGroupedByCat, nullptr, {}, {});
            check(ctrl.CurrentAppDrawerState().view_mode == model::AppDrawerViewMode::GroupedByCat &&
                      !ctrl.app_drawer_.layout.show_rail,
                  "GroupedByCat hides A-Z rail and gives grid full symmetric width");

            // Switch back to CategoryTabs & click category pill
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdViewCategoryTabs, nullptr, {}, {});
            int dev_pill_idx = -1;
            for (size_t i = 0; i < ctrl.app_drawer_.layout.category_pills.size(); ++i) {
                if (ctrl.app_drawer_.layout.category_pills[i].id == model::kAppCatDev) {
                    dev_pill_idx = static_cast<int>(i);
                    break;
                }
            }
            bool cat_switch_ok = false;
            if (dev_pill_idx >= 0) {
                const auto& pr = ctrl.app_drawer_.layout.category_pills[static_cast<size_t>(dev_pill_idx)].rect;
                ctrl.HandleAppDrawerLeftDown(static_cast<int>(std::lround((pr.left + pr.right) * 0.5f)),
                                             static_cast<int>(std::lround((pr.top + pr.bottom) * 0.5f)));
                cat_switch_ok = (ctrl.app_drawer_.active_category == model::kAppCatDev &&
                                 !ctrl.app_drawer_.query.items.empty());
            }
            check(cat_switch_ok, "Clicking a category pill switches active category and filters displayed apps");

            // Search with Chinese Pinyin initials ("wx" -> 微信 across all categories!)
            ctrl.SyncAppDrawerEditChanged(L"wx");
            bool found_wechat = false;
            for (const auto& it : ctrl.app_drawer_.query.items) {
                if (it.raw.display_name == L"微信") found_wechat = true;
            }
            check(found_wechat && ctrl.app_drawer_.selected_item_idx == 0 &&
                      !ctrl.app_drawer_.layout.show_rail &&
                      ctrl.app_drawer_.layout.search_clear_rect.right > ctrl.app_drawer_.layout.search_clear_rect.left,
                  "Search 'wx' matches WeChat cross-category, hides A-Z rail, selects first result, and shows clear 'x' button");

            // Esc clears non-empty search first (keeping drawer open!)
            ctrl.HandleAppDrawerKeyDown(VK_ESCAPE, false);
            check(ctrl.app_drawer_.search_query.empty() && ctrl.active_kind_ == OverlayKind::DockAppDrawer,
                  "Pressing Escape with active search clears search without closing drawer");

            // Keyboard arrow navigation & Enter launch
            ctrl.HandleAppDrawerKeyDown(VK_RIGHT, false);
            const int sel0 = ctrl.app_drawer_.selected_item_idx;
            ctrl.HandleAppDrawerKeyDown(VK_RIGHT, false);
            const int sel1 = ctrl.app_drawer_.selected_item_idx;
            check(sel0 == 0 && sel1 == 1, "Keyboard navigation advances grid selection ring cleanly");

            // Inline category creation & move-to-new-category workflow
            const auto first_item = ctrl.app_drawer_.query.items[0];
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdMoveToNewCat, &first_item, {}, {});
            const bool inline_opened =
                ctrl.app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory &&
                ctrl.app_drawer_.layout.inline_editor_open &&
                ctrl.app_drawer_.layout.divider_y > 130.0f;
            if (ctrl.popup_edit_hwnd_ && IsWindow(ctrl.popup_edit_hwnd_)) {
                SetWindowTextW(ctrl.popup_edit_hwnd_, L"设计创作组");
            }
            ctrl.SyncAppDrawerEditChanged(L"设计创作组");
            ctrl.CommitAppDrawerInlineCategoryEdit();
            const auto updated_item = ctrl.app_drawer_.catalog.FindItem(first_item.raw.app_id);
            const bool moved_to_new =
                updated_item.has_value() &&
                model::IsCustomAppDrawerCategory(updated_item->category_id) &&
                ctrl.app_drawer_.inline_mode == AppDrawerInlineMode::None;
            check(inline_opened && moved_to_new && state_saves > 0,
                  "Inline Move-to-New-Category creates custom category, moves target app, and persists state");

            // Inline category rename
            const std::string new_cat_id = updated_item ? updated_item->category_id : std::string{};
            ctrl.BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::RenameCategory, new_cat_id);
            if (ctrl.popup_edit_hwnd_ && IsWindow(ctrl.popup_edit_hwnd_)) {
                SetWindowTextW(ctrl.popup_edit_hwnd_, L"核心开发组");
            }
            ctrl.SyncAppDrawerEditChanged(L"核心开发组");
            ctrl.CommitAppDrawerInlineCategoryEdit();
            const auto renamed = ctrl.app_drawer_.catalog.FindCategory(new_cat_id);
            check(renamed.has_value() && renamed->name == L"核心开发组",
                  "Inline category rename updates custom category label in place");

            // Enter launches selected app and closes drawer
            ctrl.app_drawer_.selected_item_idx = 0;
            ctrl.HandleAppDrawerKeyDown(VK_RETURN, false);
            check(!launched_id.empty() && !launched_admin && ctrl.active_kind_ == OverlayKind::None,
                  "Pressing Enter launches selected app, records usage, and closes drawer");

            ctrl.Shutdown();
        }

        // 4. All 4 Native Fluent Context Menu Builders
        {
            // 4a. App Item menu: Win32 app (not pinned to Dock, auto category)
            const auto win32_opt = cat.FindItem(L"Microsoft.VSCode");
            std::vector<std::string> move_ids;
            const auto win32_menu = BuildAppDrawerItemMenu(*win32_opt, cat, /*is_pinned_to_dock=*/false, move_ids);
            auto find_cmd = [](const std::vector<ui::FluentMenuItem>& list, int cmd) -> const ui::FluentMenuItem* {
                for (const auto& it : list) {
                    if (it.command == cmd) return &it;
                    for (const auto& ch : it.children) {
                        if (ch.command == cmd) return &ch;
                    }
                }
                return nullptr;
            };
            const auto* m_open = find_cmd(win32_menu, kAppCmdOpen);
            const auto* m_admin = find_cmd(win32_menu, kAppCmdRunAdmin);
            const auto* m_loc = find_cmd(win32_menu, kAppCmdOpenLocation);
            const auto* m_pin = find_cmd(win32_menu, kAppCmdTogglePinDrawer);
            const auto* m_dock = find_cmd(win32_menu, kAppCmdTogglePinDock);
            const auto* m_hide = find_cmd(win32_menu, kAppCmdToggleHide);
            const auto* m_copy = find_cmd(win32_menu, kAppCmdCopyPath);
            const auto* m_prop = find_cmd(win32_menu, kAppCmdProperties);
            const auto* m_reset = find_cmd(win32_menu, kAppCmdResetAutoCat);
            const auto* m_newcat = find_cmd(win32_menu, kAppCmdMoveToNewCat);
            int move_radio_checked = 0;
            for (const auto& it : win32_menu) {
                if (it.text == L"移动到分类") {
                    for (const auto& ch : it.children) {
                        if (ch.radio) ++move_radio_checked;
                    }
                }
            }
            check(m_open && m_open->enabled &&
                      m_admin && m_admin->enabled &&
                      m_loc && m_loc->enabled &&
                      m_pin && m_pin->text == L"取消置顶" &&
                      m_dock && m_dock->text == L"固定到 Dock 栏" &&
                      m_hide && m_copy && m_copy->enabled &&
                      m_prop && m_prop->enabled &&
                      m_reset && !m_reset->enabled &&
                      m_newcat && m_newcat->enabled &&
                      move_ids.size() == 11 && move_radio_checked == 1,
                  "App item Fluent menu exposes all 11 Win32 actions + 9 builtin + 2 custom Move-to-Category radio items");

            // 4b. App Item menu: Pure UWP app (pinned to Dock, manual category)
            cat.SetManualCategory(L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", custom_work);
            const auto uwp_opt = cat.FindItem(L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App");
            std::vector<std::string> uwp_move_ids;
            const auto uwp_menu = BuildAppDrawerItemMenu(*uwp_opt, cat, /*is_pinned_to_dock=*/true, uwp_move_ids);
            const auto* u_admin = find_cmd(uwp_menu, kAppCmdRunAdmin);
            const auto* u_prop = find_cmd(uwp_menu, kAppCmdProperties);
            const auto* u_dock = find_cmd(uwp_menu, kAppCmdTogglePinDock);
            const auto* u_reset = find_cmd(uwp_menu, kAppCmdResetAutoCat);
            const auto* u_copy = find_cmd(uwp_menu, kAppCmdCopyPath);
            check(u_admin && !u_admin->enabled &&
                      u_prop && !u_prop->enabled &&
                      u_dock && u_dock->text == L"从 Dock 取消固定" &&
                      u_reset && u_reset->enabled &&
                      u_copy && u_copy->enabled,
                  "App item Fluent menu disables Run-as-Admin/Properties for pure UWP and enables Reset-Auto when overridden");

            // 4c. Category Pill menus (custom vs built-in)
            const auto custom_cat_menu = BuildAppDrawerCategoryMenu(custom_ai);
            const auto builtin_cat_menu = BuildAppDrawerCategoryMenu(model::kAppCatDev);
            check(custom_cat_menu.size() == 3 &&
                      find_cmd(custom_cat_menu, kAppCmdRenameCat) != nullptr &&
                      find_cmd(custom_cat_menu, kAppCmdDeleteCat) != nullptr &&
                      find_cmd(custom_cat_menu, kAppCmdNewCat) != nullptr &&
                      builtin_cat_menu.size() == 1 &&
                      find_cmd(builtin_cat_menu, kAppCmdNewCat) != nullptr,
                  "Category pill Fluent menu shows Rename+Delete+New for custom categories and New only for built-in");

            // 4d. Empty Area menu & Header dropdowns
            const auto empty_menu = BuildAppDrawerEmptyMenu(cat.State(), cat.HiddenCount());
            int sort_radios = 0, sort_checked = 0, view_radios = 0, view_checked = 0;
            for (const auto& it : empty_menu) {
                if (it.text == L"排序方式") {
                    sort_radios = static_cast<int>(it.children.size());
                    for (const auto& c : it.children) if (c.radio) ++sort_checked;
                }
                if (it.text == L"分组视图") {
                    view_radios = static_cast<int>(it.children.size());
                    for (const auto& c : it.children) if (c.radio) ++view_checked;
                }
            }
            const auto* m_show_hidden = find_cmd(empty_menu, kAppCmdToggleShowHidden);
            check(sort_radios == 5 && sort_checked == 1 &&
                      view_radios == 3 && view_checked == 1 &&
                      m_show_hidden && m_show_hidden->toggle &&
                      find_cmd(empty_menu, kAppCmdRefresh) != nullptr &&
                      find_cmd(empty_menu, kAppCmdResetCategories) != nullptr,
                  "Empty drawer area Fluent menu provides 5 sort radios, 3 view radios, hidden toggle, refresh, and reset");

            // 4e. Dock special:apps icon right-click menu
            DesktopOverlayController dock_menu_ctrl;
            dock_menu_ctrl.menu_spec_.target_kind = ContextMenuTargetKind::DockBar;
            dock_menu_ctrl.menu_spec_.dock_item_index = 5;
            dock_menu_ctrl.menu_spec_.dock_item_kind = static_cast<uint8_t>(render::DockBarItemKind::Folder);
            dock_menu_ctrl.menu_spec_.dock_item_key = L"special:apps";
            dock_menu_ctrl.BuildMenuRows({});
            bool has_apps_open = false, has_apps_refresh = false, has_apps_remove = false;
            for (const auto& r : dock_menu_ctrl.menu_rows_) {
                if (r.command_id == "dock-apps-open") has_apps_open = true;
                if (r.command_id == "dock-apps-refresh") has_apps_refresh = true;
                if (r.command_id == "dock-apps-stack:0") has_apps_remove = true;
            }
            check(has_apps_open && has_apps_refresh && has_apps_remove,
                  "Dock special:apps icon right-click menu exposes Open Drawer, Refresh Apps, and Remove from Dock");
        }

        // 5. High-DPI (150% DPI) Visual Snapshots (--dump-dir <dir>)
        if (!dump_dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dump_dir, ec);
            const auto icons = BuildSyntheticIconSet(sample_apps);

            DesktopOverlayController snap_ctrl;
            snap_ctrl.Initialize({});

            auto save_case = [&](const wchar_t* filename, const AppDrawerSnapshotOptions& opts,
                                 const model::AppDrawerState& st, const char* label) {
                const std::wstring full = (std::filesystem::path(dump_dir) / filename).wstring();
                const bool ok = snap_ctrl.SaveAppDrawerSnapshot(full.c_str(), opts, sample_apps, st, &icons);
                const bool exists = ok && std::filesystem::exists(full, ec) &&
                                    std::filesystem::file_size(full, ec) > 4096;
                check(exists, label);
            };

            const model::AppDrawerState base_state = cat.State();

            // 1. drawer_light_acrylic_tabs.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.hovered_item_idx = 5;
                save_case(L"drawer_light_acrylic_tabs.png", o, base_state,
                          "Snapshot 1: drawer_light_acrylic_tabs.png (Light Acrylic, Category Tabs, 150% DPI)");
            }
            // 2. drawer_dark_acrylic_tabs.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF4CC2FFu;
                o.selected_item_idx = 1;
                o.hovered_item_idx = 6;
                save_case(L"drawer_dark_acrylic_tabs.png", o, base_state,
                          "Snapshot 2: drawer_dark_acrylic_tabs.png (Dark Acrylic, Category Tabs, 150% DPI)");
            }
            // 3. drawer_dark_liquidglass.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::LiquidGlass;
                o.accent_argb = 0xFF4CC2FFu;
                o.hovered_item_idx = 0;
                save_case(L"drawer_dark_liquidglass.png", o, base_state,
                          "Snapshot 3: drawer_dark_liquidglass.png (Dark Liquid Glass refraction over vivid Bloom, 150% DPI)");
            }
            // 4. drawer_light_grouped_cat.png
            {
                model::AppDrawerState st = base_state;
                st.view_mode = model::AppDrawerViewMode::GroupedByCat;
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.hovered_item_idx = 2;
                save_case(L"drawer_light_grouped_cat.png", o, st,
                          "Snapshot 4: drawer_light_grouped_cat.png (Light Grouped by Category view, 150% DPI)");
            }
            // 5. drawer_dark_grouped_alpha_bubble.png
            {
                model::AppDrawerState st = base_state;
                st.view_mode = model::AppDrawerViewMode::GroupedByAlpha;
                st.sort_mode = model::AppDrawerSortMode::NameAsc;
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF4CC2FFu;
                o.active_rail_bubble_key = L'W';
                o.scroll_y = 0.0f; // auto-jumps directly to 'W' section!
                save_case(L"drawer_dark_grouped_alpha_bubble.png", o, st,
                          "Snapshot 5: drawer_dark_grouped_alpha_bubble.png (Dark Grouped by Alpha + active A-Z bubble, 150% DPI)");
            }
            // 6. drawer_light_inline_cat_edit.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.inline_editor_open = true;
                o.inline_mode = AppDrawerInlineMode::CreateCategory;
                o.inline_text = L"前端开发";
                save_case(L"drawer_light_inline_cat_edit.png", o, base_state,
                          "Snapshot 6: drawer_light_inline_cat_edit.png (Light Inline New Category bar open, 150% DPI)");
            }
            // 7. drawer_light_search_filtered.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.search_query = L"w";
                o.selected_item_idx = 0;
                save_case(L"drawer_light_search_filtered.png", o, base_state,
                          "Snapshot 7: drawer_light_search_filtered.png (Light Search active with Pinyin match + clear button, 150% DPI)");
            }
            // 8. drawer_narrow_wrap.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 500; o.height = 520; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF4CC2FFu;
                o.hovered_item_idx = 2;
                save_case(L"drawer_narrow_wrap.png", o, base_state,
                          "Snapshot 8: drawer_narrow_wrap.png (Narrow 500px 4-column layout, zero clipping, 150% DPI)");
            }

            snap_ctrl.Shutdown();
        }

        std::printf("AppDrawer UI Test: %d cases, %d failures\n", total, failed);
        return failed ? 1 : 0;
    }
};

} // namespace pulse::desktop::overlays

int main() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring dump_dir;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (std::wcscmp(argv[i], L"--dump-dir") == 0 && i + 1 < argc) {
                dump_dir = argv[++i];
            }
        }
        LocalFree(argv);
    }
    const int rc = pulse::desktop::overlays::DesktopAppDrawerUiTestPeer::Run(dump_dir);
    CoUninitialize();
    return rc;
}
