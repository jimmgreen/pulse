// app_drawer_ui_test.cpp - Unit, interaction, context menu, and 150%-DPI offscreen visual
// snapshot verification suite for the Dock Applications Drawer (DockAppDrawer).
#include "host/overlays/desktop_overlays.h"
#include "host/overlays/dock_app_drawer.h"
#include "host/render/liquid_dock_bar.h"
#include "host/render/wallpaper_backdrop.h"
#include "../../../src/ui/edit_host.h"

#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <ctime>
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
    apps.push_back(MakeApp(L"Google.Antigravity", L"Antigravity", L"C:\\Program Files\\Antigravity\\Antigravity.exe", L"Developer Tools", static_cast<int64_t>(std::time(nullptr)) - 2 * 86400));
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
    // Snapshot captions bypass the live child EDIT. Exercise both renderers
    // with a real hosted editor, checking alpha in the unused part of the field.
    static bool CheckEditPixels(DesktopOverlayController& ctrl, bool native) {
        using Microsoft::WRL::ComPtr;
        HWND edit = ctrl.popup_edit_hwnd_;
        if (!edit || !ctrl.shared_menu_compositor_) return false;
        auto& compositor = *ctrl.shared_menu_compositor_;
        auto* dc = compositor.Dc();
        RECT rc{};
        if (!dc || !GetClientRect(edit, &rc) || rc.right < 128 || rc.bottom < 8) return false;
        const auto size = D2D1::SizeU(static_cast<UINT>(rc.right), static_cast<UINT>(rc.bottom));
        const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        const auto gpu = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format);
        const auto cpu = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, format);
        ComPtr<ID2D1Bitmap1> target, readable;
        if (FAILED(dc->CreateBitmap(size, nullptr, 0, &gpu, &target)) ||
            FAILED(dc->CreateBitmap(size, nullptr, 0, &cpu, &readable))) return false;
        ComPtr<ID2D1Image> old;
        dc->GetTarget(&old);
        float dx = 0, dy = 0;
        dc->GetDpi(&dx, &dy);
        dc->SetTarget(target.Get());
        dc->SetDpi(96, 96);
        dc->BeginDraw();
        const auto clear = D2D1::ColorF(0, 0.0f);
        dc->Clear(clear);
        // A null text format forces the production WM_PRINTCLIENT fallback.
        const bool drew = ui::DrawPulsePaintedChildEdit(compositor, native ? nullptr : ctrl.HostedPopupEditFormat(),
            ctrl.HostedPopupEditForeground(), clear, edit,
            D2D1::RectF(0, 0, static_cast<float>(rc.right), static_cast<float>(rc.bottom)));
        const HRESULT hr = dc->EndDraw();
        dc->SetTarget(old.Get());
        dc->SetDpi(dx, dy);
        D2D1_MAPPED_RECT map{};
        if (!drew || FAILED(hr) || FAILED(readable->CopyFromBitmap(nullptr, target.Get(), nullptr)) ||
            FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
        unsigned ink = 0, opaque_tail = 0;
        for (UINT y = 0; y < size.height; ++y) {
            const auto* row = map.bits + y * map.pitch;
            for (UINT x = 0; x < size.width; ++x) {
                if (row[x * 4 + 3] == 0) continue;
                if (x < size.width / 2) ++ink;
                if (x >= size.width * 3 / 4) ++opaque_tail;
            }
        }
        readable->Unmap();
        std::printf("EDIT_PIXELS native=%d dark=%d width=%u ink=%u tail=%u\n", native, ctrl.dark_mode_, size.width, ink, opaque_tail);
        return ink > 10 && opaque_tail == 0;
    }

    static int Run(const std::wstring& dump_dir) {
        int total = 0;
        int failed = 0;
        auto check = [&](bool ok, const char* label) {
            ++total;
            if (!ok) ++failed;
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        };

        const auto sample_apps = BuildRealisticSampleApps();

        {
            render::WallpaperBackdrop backdrop;
            DesktopOverlayController ctrl;
            ctrl.active_kind_ = OverlayKind::DockAppDrawer;
            ctrl.beautify_settings_.default_material = model::CardMaterial::FollowHost;
            ctrl.host_material_ = model::CardMaterial::LiquidGlass;
            check(!ctrl.NeedsLiveVideoFrame(), "A drawer without a backdrop does not request wallpaper frames");
            ctrl.SetBackdropSource(&backdrop, nullptr);
            check(ctrl.NeedsLiveVideoFrame(), "Dock app drawer follows the host's live glass material");
            ctrl.host_material_ = model::CardMaterial::Solid;
            check(!ctrl.NeedsLiveVideoFrame(), "Solid Dock panel does not request video redraws");
            ctrl.active_kind_ = OverlayKind::BeautifyDrawer;
            ctrl.beautify_tab_ = DesktopOverlayController::BeautifyTab::Wall;
            check(ctrl.NeedsLiveVideoFrame(), "Wallpaper tab keeps a live preview on a solid panel");
            ctrl.beautify_tab_ = DesktopOverlayController::BeautifyTab::Fx;
            check(!ctrl.NeedsLiveVideoFrame(), "Leaving the wallpaper tab releases the solid panel's video demand");
            ctrl.beautify_settings_.default_material = model::CardMaterial::Mica;
            check(ctrl.NeedsLiveVideoFrame(), "A wallpaper-sampling material still refreshes on the effects tab");
            ctrl.active_kind_ = OverlayKind::ToastCapsule;
            check(!ctrl.NeedsLiveVideoFrame(), "Toasts never request wallpaper frames");
            ctrl.active_kind_ = OverlayKind::None;
            check(!ctrl.NeedsLiveVideoFrame(), "Closing an overlay stops its wallpaper demand");
        }

        for (bool dark : {false, true}) {
            DesktopOverlayController ctrl;
            ctrl.Initialize({});
            ctrl.SetDipScale(dark ? 1.5f : 1.0f);
            ctrl.SetAppearance(dark, 0xFF4CC2FFu);
            ctrl.beautify_settings_.default_material = model::CardMaterial::LiquidGlass;
            ctrl.card_w_ = 700;
            ctrl.card_h_ = 560;
            ctrl.active_kind_ = OverlayKind::DockAppDrawer;
            ctrl.app_drawer_.search_query = L"wx";
            ctrl.AttachAppDrawerEditToSearch();
            check(CheckEditPixels(ctrl, false), "Dock search renders text over a transparent edit surface");
            check(CheckEditPixels(ctrl, true), "Native Dock search fallback preserves the glass under text");
            ctrl.BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::CreateCategory, {});
            if (ctrl.popup_edit_hwnd_) {
                SetWindowTextW(ctrl.popup_edit_hwnd_, L"分类");
                SendMessageW(ctrl.popup_edit_hwnd_, EM_SETSEL, 0, 1);
            }
            check(CheckEditPixels(ctrl, false), "Category selection preserves the unused field background");
            check(CheckEditPixels(ctrl, true), "Native category edit fallback keeps the field transparent");
        }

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

        // 2. Layout math: sidebar + 常用 row + continuous grid, best-match card, empty state; zero overlap/clipping
        {
            const int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
            const auto q = cat.QueryDrawer(model::kAppCatAll, L"", now_utc);
            AppDrawerLayoutInput in;
            in.card_w = 700;
            in.card_h = 560;
            in.active_category = std::string(model::kAppCatAll);
            const auto lo = ComputeAppDrawerLayout(cat, q, in);

            const bool header_ok =
                !RectsOverlap(lo.search_rect, lo.more_btn_rect) &&
                lo.search_rect.left >= 12.0f && lo.more_btn_rect.right <= 700.0f - 12.0f &&
                lo.search_rect.bottom <= lo.header_h && lo.more_btn_rect.bottom <= lo.header_h &&
                lo.side_rect.right <= lo.grid_viewport.left + 0.5f &&
                std::abs((lo.side_rect.right - lo.side_rect.left) - 156.0f) < 1.0f;
            check(header_ok, "700x560 layout: one search field + one more button in the header, ~156 DIP sidebar left of the content");

            bool items_in_bounds = !lo.items.empty();
            bool no_item_overlap = true;
            bool two_line_labels = true;
            size_t frequent_boxes = 0, grid_boxes = 0;
            for (size_t i = 0; i < lo.items.size(); ++i) {
                const auto& b = lo.items[i];
                if (b.content_x < lo.grid_viewport.left - 0.5f || b.content_x + b.w > lo.grid_viewport.right + 0.5f) {
                    items_in_bounds = false;
                }
                // Two 14.5 DIP lines must fit under the icon inside the cell.
                if (b.label_h < 29.0f - 0.5f || b.label_top + b.label_h > b.h + 0.5f ||
                    b.icon_top + b.icon_size > b.label_top + 0.5f) {
                    two_line_labels = false;
                }
                if (b.kind == AppDrawerBoxKind::Frequent) ++frequent_boxes;
                if (b.kind == AppDrawerBoxKind::Grid) ++grid_boxes;
                for (size_t j = i + 1; j < lo.items.size(); ++j) {
                    const auto& c = lo.items[j];
                    const D2D1_RECT_F ra = D2D1::RectF(b.content_x, b.content_y, b.content_x + b.w, b.content_y + b.h);
                    const D2D1_RECT_F rb = D2D1::RectF(c.content_x, c.content_y, c.content_x + c.w, c.content_y + c.h);
                    if (RectsOverlap(ra, rb)) no_item_overlap = false;
                }
            }
            check(lo.grid_cols == 6 && items_in_bounds && no_item_overlap,
                  "700x560 layout: 6-column grid, every cell inside the content area, no cell overlaps another");
            check(two_line_labels,
                  "Every cell reserves room for a two-line name below the icon (label 29+ DIP, inside the cell)");

            bool has_frequent_sec = false, has_all_sec = false, frequent_before_all = false;
            size_t frequent_sec_idx = 0, all_sec_idx = 0;
            for (size_t i = 0; i < lo.sections.size(); ++i) {
                if (lo.sections[i].id == "frequent") { has_frequent_sec = true; frequent_sec_idx = i; }
                if (lo.sections[i].id == "all") { has_all_sec = true; all_sec_idx = i; }
            }
            frequent_before_all = has_frequent_sec && has_all_sec && frequent_sec_idx < all_sec_idx;
            const size_t visible_total = q.total_visible;
            check(frequent_before_all && frequent_boxes == q.frequent_indices.size() && frequent_boxes == 4 &&
                      grid_boxes == visible_total && lo.sections[all_sec_idx].count_text.find(L"个") != std::wstring::npos &&
                      lo.sections[frequent_sec_idx].title == L"常用",
                  "Home view: 常用 row (4 pinned/used apps) precedes one continuous 全部应用 grid with an 'N 个' count");

            bool frequent_icon_58 = true, grid_icon_52 = true;
            for (const auto& b : lo.items) {
                if (b.kind == AppDrawerBoxKind::Frequent && std::abs(b.icon_size - 58.0f) > 0.5f) frequent_icon_58 = false;
                if (b.kind == AppDrawerBoxKind::Grid && std::abs(b.icon_size - 52.0f) > 0.5f) grid_icon_52 = false;
            }
            check(frequent_icon_58 && grid_icon_52 && !lo.best.present && !lo.empty_search,
                  "常用 icons are 58 DIP, grid icons 52 DIP, and no best-match card without a query");

            // Sidebar: 全部, built-in categories that have apps, custom categories, then "+ 新建分类"
            bool side_ok = lo.side_rows.size() >= 4 && lo.side_rows.front().id == model::kAppCatAll &&
                           lo.side_rows.front().active && lo.side_rows.back().is_add;
            bool has_dev = false, has_custom = false, no_pinned_row = true;
            for (const auto& r : lo.side_rows) {
                if (r.id == model::kAppCatDev) has_dev = true;
                if (r.id == custom_ai) has_custom = true;
                if (r.id == model::kAppCatPinned) no_pinned_row = false;
            }
            check(side_ok && has_dev && has_custom && no_pinned_row && lo.side_separator_y > 0.0f,
                  "Sidebar lists 全部, built-in and custom categories (no 已固定 tab) and ends with the + 新建分类 row");

            // Footer link toggles hidden apps
            check(lo.footer_hidden_chip_rect.right > lo.footer_hidden_chip_rect.left &&
                      lo.footer_hidden_chip_rect.left >= lo.grid_viewport.left &&
                      lo.footer_hidden_chip_rect.top >= lo.footer_rect.top - 0.5f &&
                      lo.footer_hidden_chip_rect.bottom <= lo.footer_rect.bottom + 0.5f,
                  "Footer exposes the 隐藏的应用 (N) link inside the slim footer when apps are hidden");

            // Hit testing
            const int hit_item = lo.items.empty() ? -1 :
                lo.HitTestItem(lo.items[5].content_x + lo.items[5].w * 0.5f,
                               lo.grid_viewport.top + lo.items[5].content_y + lo.items[5].h * 0.5f, 0.0f);
            const auto& side1 = lo.side_rows[1].rect;
            const int hit_side = lo.HitTestSideRow((side1.left + side1.right) * 0.5f, (side1.top + side1.bottom) * 0.5f);
            check(hit_item == 5 && hit_side == 1 && lo.HitTestItem(2.0f, 2.0f, 0.0f) < 0,
                  "Hit testing maps card points to the cell / sidebar row under them and nothing in the header");

            // Search layout: best-match card + remaining results
            const auto qs = cat.QueryDrawer(model::kAppCatAll, L"w", now_utc);
            AppDrawerLayoutInput in_s = in;
            in_s.search_query = L"w";
            const auto los = ComputeAppDrawerLayout(cat, qs, in_s);
            bool best_box_first = !los.items.empty() && los.items[0].kind == AppDrawerBoxKind::Best;
            size_t others_boxes = 0;
            bool has_others_sec = false;
            for (const auto& b : los.items) if (b.kind == AppDrawerBoxKind::Grid) ++others_boxes;
            for (const auto& s : los.sections) if (s.id == "others") has_others_sec = true;
            const auto& bc = los.best;
            const bool best_ok = bc.present && best_box_first && has_others_sec &&
                                 others_boxes + 1 == qs.items.size() && bc.highlight_len > 0 &&
                                 std::abs((bc.icon_rect.right - bc.icon_rect.left) - 64.0f) < 0.5f &&
                                 !RectsOverlap(bc.admin_btn, bc.location_btn) &&
                                 !RectsOverlap(bc.location_btn, bc.open_btn) &&
                                 bc.admin_btn.left >= bc.rect.left && bc.open_btn.right <= bc.rect.right &&
                                 !RectsOverlap(bc.icon_rect, bc.name_rect);
            check(best_ok, "Search layout: 最佳匹配 card (64 DIP icon, highlighted name, 3 non-overlapping buttons) above 其他结果 grid");
            const int btn_open = los.HitTestBestButton((bc.open_btn.left + bc.open_btn.right) * 0.5f,
                                                       los.grid_viewport.top + (bc.open_btn.top + bc.open_btn.bottom) * 0.5f, 0.0f);
            const int btn_admin = los.HitTestBestButton((bc.admin_btn.left + bc.admin_btn.right) * 0.5f,
                                                        los.grid_viewport.top + (bc.admin_btn.top + bc.admin_btn.bottom) * 0.5f, 0.0f);
            check(btn_open == 3 && btn_admin == 1, "Best-match card button hit testing returns admin=1 / open=3");

            // Empty search
            const auto qe = cat.QueryDrawer(model::kAppCatAll, L"zzzqq", now_utc);
            AppDrawerLayoutInput in_e = in;
            in_e.search_query = L"zzzqq";
            const auto loe = ComputeAppDrawerLayout(cat, qe, in_e);
            check(loe.empty_search && loe.items.empty() && !loe.best.present &&
                      loe.empty_action_rect.right > loe.empty_action_rect.left,
                  "Zero-hit search lays out the empty state (no cells, no best card, clear-search action)");

            // Narrow card
            in.card_w = 500;
            in.card_h = 520;
            const auto narrow = ComputeAppDrawerLayout(cat, q, in);
            bool narrow_in_bounds = !narrow.items.empty();
            bool narrow_labels = true;
            for (const auto& b : narrow.items) {
                if (b.content_x < narrow.grid_viewport.left - 0.5f || b.content_x + b.w > narrow.grid_viewport.right + 0.5f) {
                    narrow_in_bounds = false;
                }
                if (b.label_h < 29.0f - 0.5f || b.label_top + b.label_h > b.h + 0.5f) narrow_labels = false;
            }
            check(narrow.compact && narrow.grid_cols >= 3 && narrow.grid_cols < 6 && narrow_in_bounds && narrow_labels &&
                      !RectsOverlap(narrow.search_rect, narrow.more_btn_rect) &&
                      (narrow.side_rect.right - narrow.side_rect.left) < (lo.side_rect.right - lo.side_rect.left) &&
                      (narrow.search_rect.right - narrow.search_rect.left) >= 200.0f &&
                      narrow.side_rect.right <= narrow.grid_viewport.left + 0.5f,
                  "500x520 narrow layout: compact sidebar, 3-5 columns, search + more button clear, two-line labels intact");

            // The + 新建分类 row stays visible (pinned under a separator) even when the category list must scroll.
            const auto& add_r = narrow.side_rows.back();
            check(narrow.side_max_scroll_y > 0.0f && add_r.is_add && add_r.rect.top >= narrow.side_separator_y &&
                      add_r.rect.bottom <= narrow.side_rect.bottom &&
                      narrow.HitTestSideRow((add_r.rect.left + add_r.rect.right) * 0.5f,
                                            (add_r.rect.top + add_r.rect.bottom) * 0.5f) ==
                          static_cast<int>(narrow.side_rows.size()) - 1,
                      "Narrow sidebar scrolls its category list while + 新建分类 stays pinned and clickable");

            in_s.card_w = 500;
            in_s.card_h = 520;
            const auto narrow_s = ComputeAppDrawerLayout(cat, qs, in_s);
            const auto& nb = narrow_s.best;
            check(nb.present && nb.rect.right <= narrow_s.grid_viewport.right + 0.5f &&
                      nb.rect.left >= narrow_s.grid_viewport.left - 0.5f &&
                      nb.admin_btn.left >= nb.rect.left - 0.5f && nb.open_btn.right <= nb.rect.right + 0.5f &&
                      nb.admin_btn.bottom <= nb.rect.bottom + 0.5f && nb.open_btn.bottom <= nb.rect.bottom + 0.5f &&
                      !RectsOverlap(nb.admin_btn, nb.location_btn) && !RectsOverlap(nb.location_btn, nb.open_btn) &&
                      !RectsOverlap(nb.admin_btn, nb.open_btn) && !RectsOverlap(nb.name_rect, nb.open_btn) &&
                      !RectsOverlap(nb.name_rect, nb.admin_btn),
                  "500px narrow best-match card keeps all three buttons and the name inside the card without overlap");
        }

        // 3. Interactive Controller Tests (sidebar, 常用 -> grid keyboard nav, footer link, view modes, search, inline editor)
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
            cb.on_app_drawer_is_running = [](const model::AppDrawerRawItem& app) {
                return app.display_name == L"微信";
            };
            ctrl.Initialize(std::move(cb));
            ctrl.card_w_ = 700;
            ctrl.card_h_ = 560;
            ctrl.active_kind_ = OverlayKind::DockAppDrawer;
            ctrl.SetAppDrawerState(cat.State());
            ctrl.SetAppDrawerApps(sample_apps, false);

            auto center_x = [](const D2D1_RECT_F& r) { return static_cast<int>(std::lround((r.left + r.right) * 0.5f)); };
            auto center_y = [](const D2D1_RECT_F& r) { return static_cast<int>(std::lround((r.top + r.bottom) * 0.5f)); };

            // Home view
            {
                const auto& lo_h = ctrl.app_drawer_.layout;
                size_t freq = 0;
                for (const auto& b : lo_h.items) if (b.kind == AppDrawerBoxKind::Frequent) ++freq;
                check(ctrl.app_drawer_.active_category == model::kAppCatAll && freq == 4 &&
                          ctrl.app_drawer_.selected_box < 0 && !lo_h.side_rows.empty() && !lo_h.empty_search,
                      "Opening the drawer shows the home view: 全部 selected, 常用 row populated, nothing selected yet");
            }

            // Keyboard: arrows start at the first 常用 icon, walk it, then Down drops into the grid, Up returns
            ctrl.HandleAppDrawerKeyDown(VK_RIGHT, false);
            const int sel0 = ctrl.app_drawer_.selected_box;
            ctrl.HandleAppDrawerKeyDown(VK_RIGHT, false);
            const int sel1 = ctrl.app_drawer_.selected_box;
            check(sel0 == 0 && sel1 == 1 &&
                      ctrl.app_drawer_.layout.items[0].kind == AppDrawerBoxKind::Frequent &&
                      ctrl.app_drawer_.layout.items[1].kind == AppDrawerBoxKind::Frequent,
                  "Keyboard Right walks the 常用 row from the first icon");
            ctrl.HandleAppDrawerKeyDown(VK_DOWN, false);
            const int sel_down = ctrl.app_drawer_.selected_box;
            const bool down_in_grid = sel_down >= 0 &&
                ctrl.app_drawer_.layout.items[static_cast<size_t>(sel_down)].kind == AppDrawerBoxKind::Grid &&
                ctrl.app_drawer_.layout.items[static_cast<size_t>(sel_down)].row_in_section == 0;
            ctrl.HandleAppDrawerKeyDown(VK_UP, false);
            const int sel_up = ctrl.app_drawer_.selected_box;
            check(down_in_grid && sel_up >= 0 &&
                      ctrl.app_drawer_.layout.items[static_cast<size_t>(sel_up)].kind == AppDrawerBoxKind::Frequent,
                  "Keyboard Down moves from the 常用 row into the first grid row and Up returns to 常用");
            for (int i = 0; i < 8; ++i) ctrl.HandleAppDrawerKeyDown(VK_DOWN, false);
            check(ctrl.app_drawer_.selected_box >= 0 &&
                      ctrl.app_drawer_.layout.items[static_cast<size_t>(ctrl.app_drawer_.selected_box)].kind == AppDrawerBoxKind::Grid &&
                      ctrl.app_drawer_.scroll_y > 0.0f,
                  "Keyboard Down through the grid scrolls the selected cell into view");
            ctrl.app_drawer_.scroll_y = 0.0f;
            ctrl.app_drawer_.selected_box = -1;
            ctrl.RecomputeAppDrawerLayout();

            // Sidebar category click
            int dev_row = -1, all_row = -1, add_row = -1;
            for (size_t i = 0; i < ctrl.app_drawer_.layout.side_rows.size(); ++i) {
                const auto& r = ctrl.app_drawer_.layout.side_rows[i];
                if (r.id == model::kAppCatDev) dev_row = static_cast<int>(i);
                if (r.id == model::kAppCatAll) all_row = static_cast<int>(i);
                if (r.is_add) add_row = static_cast<int>(i);
            }
            bool cat_switch_ok = false;
            if (dev_row >= 0) {
                const auto pr = ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(dev_row)].rect;
                ctrl.HandleAppDrawerLeftDown(center_x(pr), center_y(pr));
                bool only_dev = !ctrl.app_drawer_.query.items.empty();
                for (const auto& it : ctrl.app_drawer_.query.items) {
                    if (it.category_id != model::kAppCatDev) only_dev = false;
                }
                bool no_frequent = true;
                for (const auto& b : ctrl.app_drawer_.layout.items) if (b.kind == AppDrawerBoxKind::Frequent) no_frequent = false;
                const bool header_ok = !ctrl.app_drawer_.layout.sections.empty() &&
                                       ctrl.app_drawer_.layout.sections[0].id.rfind("cat:", 0) == 0 &&
                                       !ctrl.app_drawer_.layout.sections[0].hint.empty();
                cat_switch_ok = ctrl.app_drawer_.active_category == model::kAppCatDev && only_dev && no_frequent && header_ok;
            }
            check(cat_switch_ok, "Clicking a sidebar category filters to it: category header + 按使用习惯排序, no 常用 row");
            bool all_back_ok = false;
            if (all_row >= 0) {
                const auto pr = ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(all_row)].rect;
                ctrl.HandleAppDrawerLeftDown(center_x(pr), center_y(pr));
                all_back_ok = ctrl.app_drawer_.active_category == model::kAppCatAll &&
                              ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(all_row)].active;
            }
            check(all_back_ok, "Clicking 全部 returns to the home view and marks its sidebar row active");

            // Footer "隐藏的应用 (N)" link
            {
                const size_t before = ctrl.app_drawer_.query.total_visible;
                const auto chip = ctrl.app_drawer_.layout.footer_hidden_chip_rect;
                const bool had_chip = chip.right > chip.left;
                if (had_chip) ctrl.HandleAppDrawerLeftDown(center_x(chip), center_y(chip));
                const bool shown = ctrl.CurrentAppDrawerState().show_hidden && ctrl.app_drawer_.query.total_visible == before + 1;
                const auto chip2 = ctrl.app_drawer_.layout.footer_hidden_chip_rect;
                if (chip2.right > chip2.left) ctrl.HandleAppDrawerLeftDown(center_x(chip2), center_y(chip2));
                const bool restored = !ctrl.CurrentAppDrawerState().show_hidden && ctrl.app_drawer_.query.total_visible == before;
                check(had_chip && shown && restored,
                      "Footer 隐藏的应用 (N) link toggles show-hidden (+1 visible app) and toggles back");
            }

            // View modes: no A-Z rail any more; grouped modes still produce sections
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdViewGroupedByAlpha, nullptr, {}, {});
            bool alpha_ok = ctrl.CurrentAppDrawerState().view_mode == model::AppDrawerViewMode::GroupedByAlpha &&
                            ctrl.app_drawer_.layout.sections.size() > 3 && ctrl.app_drawer_.layout.max_scroll_y > 0.0f;
            for (const auto& s : ctrl.app_drawer_.layout.sections) {
                // Pinned apps keep their own leading section; everything else is one section per letter.
                if (s.id.rfind("alpha:", 0) != 0 && s.id != "pinned") alpha_ok = false;
            }
            check(alpha_ok, "Group-by-letter view mode still yields scrollable alpha sections (without a rail or bubble)");
            if (dev_row >= 0) {
                const auto pr = ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(dev_row)].rect;
                ctrl.HandleAppDrawerLeftDown(center_x(pr), center_y(pr));
            }
            check(ctrl.CurrentAppDrawerState().view_mode == model::AppDrawerViewMode::CategoryTabs &&
                      ctrl.app_drawer_.active_category == model::kAppCatDev,
                  "Clicking a sidebar category while grouped by letter switches back to the category view");

            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdViewGroupedByCat, nullptr, {}, {});
            bool grouped_cat_ok = ctrl.CurrentAppDrawerState().view_mode == model::AppDrawerViewMode::GroupedByCat &&
                                  ctrl.app_drawer_.layout.sections.size() >= 3;
            {
                int target_row = -1;
                float target_y = -1.0f;
                for (size_t i = 0; i < ctrl.app_drawer_.layout.side_rows.size(); ++i) {
                    const auto& r = ctrl.app_drawer_.layout.side_rows[i];
                    if (r.is_add || r.id == model::kAppCatAll) continue;
                    const float sy = ctrl.app_drawer_.layout.SectionContentY("cat:" + r.id);
                    if (sy > target_y) {
                        target_y = sy;
                        target_row = static_cast<int>(i);
                    }
                }
                if (target_row >= 0) {
                    const auto pr = ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(target_row)].rect;
                    ctrl.HandleAppDrawerLeftDown(center_x(pr), center_y(pr));
                    const float expect = std::clamp(target_y - 6.0f, 0.0f, ctrl.app_drawer_.layout.max_scroll_y);
                    grouped_cat_ok = grouped_cat_ok && target_y > 0.0f && std::abs(ctrl.app_drawer_.scroll_y - expect) < 1.0f;
                } else {
                    grouped_cat_ok = false;
                }
            }
            check(grouped_cat_ok, "Group-by-category view: clicking a sidebar category scrolls to that category's section");

            // Back to the category view and the home category
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdViewCategoryTabs, nullptr, {}, {});
            if (all_row >= 0) {
                const auto pr = ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(all_row)].rect;
                ctrl.HandleAppDrawerLeftDown(center_x(pr), center_y(pr));
            }

            // Search with Chinese Pinyin initials ("wx" -> 微信), best match first, running state from the host callback
            ctrl.SyncAppDrawerEditChanged(L"wx");
            bool found_wechat = false;
            for (const auto& it : ctrl.app_drawer_.query.items) {
                if (it.raw.display_name == L"微信") found_wechat = true;
            }
            const auto& lo_w = ctrl.app_drawer_.layout;
            const bool best_is_wechat = lo_w.best.present && !lo_w.items.empty() &&
                lo_w.items[0].kind == AppDrawerBoxKind::Best &&
                ctrl.app_drawer_.query.items[lo_w.items[0].item_idx].raw.display_name == L"微信";
            check(found_wechat && best_is_wechat && ctrl.app_drawer_.selected_box == 0 && ctrl.app_drawer_.best_running &&
                      lo_w.search_clear_rect.right > lo_w.search_clear_rect.left,
                  "Search 'wx' puts WeChat in the best-match card (running via host callback), selects it, and shows the clear button");

            // Best-match "以管理员身份运行" button launches elevated and closes the drawer; re-open for the rest
            {
                const auto ab = ctrl.app_drawer_.layout.best.admin_btn;
                ctrl.HandleAppDrawerLeftDown(center_x(ab), static_cast<int>(std::lround(ctrl.app_drawer_.layout.grid_viewport.top + (ab.top + ab.bottom) * 0.5f - ctrl.app_drawer_.scroll_y)));
                check(launched_id == model::NormalizeAppId(L"Tencent.WeChat") && launched_admin && ctrl.active_kind_ == OverlayKind::None,
                      "Best-match 以管理员身份运行 button launches the app elevated and closes the drawer");
                launched_id.clear();
                launched_admin = false;
                ctrl.active_kind_ = OverlayKind::DockAppDrawer;
                ctrl.SyncAppDrawerEditChanged(L"wx");
            }

            // Esc clears non-empty search first (keeping drawer open!), a second Esc closes
            ctrl.HandleAppDrawerKeyDown(VK_ESCAPE, false);
            check(ctrl.app_drawer_.search_query.empty() && ctrl.active_kind_ == OverlayKind::DockAppDrawer &&
                      !ctrl.app_drawer_.layout.best.present,
                  "Pressing Escape with active search clears search without closing drawer");
            ctrl.HandleAppDrawerKeyDown(VK_ESCAPE, false);
            check(ctrl.active_kind_ == OverlayKind::None, "A second Escape (empty search) closes the drawer");
            ctrl.active_kind_ = OverlayKind::DockAppDrawer;

            // Sidebar "+ 新建分类" row toggles the inline editor
            {
                bool add_ok = false;
                if (add_row >= 0) {
                    const auto pr = ctrl.app_drawer_.layout.side_rows[static_cast<size_t>(add_row)].rect;
                    ctrl.HandleAppDrawerLeftDown(center_x(pr), center_y(pr));
                    const bool opened = ctrl.app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory &&
                                        ctrl.app_drawer_.layout.inline_editor_open &&
                                        ctrl.app_drawer_.layout.grid_viewport.top >= ctrl.app_drawer_.layout.inline_bar_rect.bottom - 0.5f &&
                                        ctrl.app_drawer_.layout.inline_ok_rect.right > ctrl.app_drawer_.layout.inline_ok_rect.left;
                    ctrl.CancelAppDrawerInlineCategoryEdit();
                    add_ok = opened && ctrl.app_drawer_.inline_mode == AppDrawerInlineMode::None &&
                             !ctrl.app_drawer_.layout.inline_editor_open;
                }
                check(add_ok, "Sidebar + 新建分类 opens the inline editor bar under the header and Cancel closes it");
            }

            // Inline category creation & move-to-new-category workflow
            const auto first_item = ctrl.app_drawer_.query.items[0];
            ctrl.ExecuteAppDrawerMenuCommand(kAppCmdMoveToNewCat, &first_item, {}, {});
            const bool inline_opened =
                ctrl.app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory &&
                ctrl.app_drawer_.layout.inline_editor_open &&
                ctrl.app_drawer_.layout.inline_edit_rect.right > ctrl.app_drawer_.layout.inline_edit_rect.left;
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
            bool renamed_in_side = false;
            for (const auto& r : ctrl.app_drawer_.layout.side_rows) {
                if (r.id == new_cat_id && r.label == L"核心开发组") renamed_in_side = true;
            }
            check(renamed.has_value() && renamed->name == L"核心开发组" && renamed_in_side,
                  "Inline category rename updates the custom category label in place (catalog and sidebar)");

            // Enter opens the best match
            launched_id.clear();
            launched_admin = false;
            ctrl.active_kind_ = OverlayKind::DockAppDrawer;
            ctrl.SyncAppDrawerEditChanged(L"wx");
            ctrl.HandleAppDrawerKeyDown(VK_RETURN, false);
            check(launched_id == model::NormalizeAppId(L"Tencent.WeChat") && !launched_admin && ctrl.active_kind_ == OverlayKind::None,
                  "Pressing Enter on a search opens the best match, records usage, and closes the drawer");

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

            // 4f. 台前调度 has its own submenu: seats and the strip's length as radios, nothing of it left in the Dock's.
            {
                pulse::desktop::model::BeautifySettings st{};
                st.stage_manager = true;
                st.stage_seats = 2;
                st.stage_strip_apps = 20;
                DesktopOverlayController stage_ctrl;
                stage_ctrl.menu_spec_.target_kind = ContextMenuTargetKind::DockBar;
                stage_ctrl.BuildMenuRows(st);
                using RowPtr = decltype(stage_ctrl.menu_rows_)::const_pointer;
                RowPtr stage_sub = nullptr;
                RowPtr dock_sub = nullptr;
                for (const auto& r : stage_ctrl.menu_rows_) {
                    if (r.command_id == "sub:stage-settings") stage_sub = &r;
                    if (r.command_id == "sub:dock-settings") dock_sub = &r;
                }
                int seat_rows = 0, app_rows = 0;
                bool seats_checked = false, apps_checked = false, other_checked = false, dock_has_stage = false;
                if (stage_sub)
                    for (const auto& r : stage_sub->submenu_rows) {
                        if (r.command_id.starts_with("stage-seats:")) {
                            ++seat_rows;
                            if (r.checked) (r.command_id == "stage-seats:2" ? seats_checked : other_checked) = true;
                        }
                        if (r.command_id.starts_with("stage-apps:")) {
                            ++app_rows;
                            if (r.checked) (r.command_id == "stage-apps:20" ? apps_checked : other_checked) = true;
                        }
                    }
                if (dock_sub)
                    for (const auto& r : dock_sub->submenu_rows)
                        if (r.command_id.starts_with("stage")) dock_has_stage = true;
                check(stage_sub && dock_sub && seat_rows == 4 && app_rows == 3 && seats_checked && apps_checked && !other_checked && !dock_has_stage,
                      "Dock menu: 台前调度 submenu with 4 seat and 3 strip-length radios, the current ones checked");
                st.stage_manager = false;
                DesktopOverlayController off_ctrl;
                off_ctrl.menu_spec_.target_kind = ContextMenuTargetKind::DockBar;
                off_ctrl.BuildMenuRows(st);
                size_t off_rows = 99;
                for (const auto& r : off_ctrl.menu_rows_)
                    if (r.command_id == "sub:stage-settings") off_rows = r.submenu_rows.size();
                check(off_rows == 1, "Dock menu: with 台前调度 off its submenu is just the switch");
            }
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

            // 1. drawer_light_home.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.hovered_box = 7;
                save_case(L"drawer_light_home.png", o, base_state,
                          "Snapshot 1: drawer_light_home.png (Light, 全部 with 常用 row + continuous grid, 150% DPI)");
            }
            // 2. drawer_dark_home.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF4CC2FFu;
                o.selected_box = 1;
                o.hovered_box = 8;
                save_case(L"drawer_dark_home.png", o, base_state,
                          "Snapshot 2: drawer_dark_home.png (Dark, keyboard selection + hover, 150% DPI)");
            }
            {
                AppDrawerSnapshotOptions o;
                o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::LiquidGlass;
                o.inline_editor_open = true;
                save_case(L"drawer_light_liquidglass.png", o, base_state,
                          "Light Liquid Glass search and inline editor at 150% DPI");
            }
            // 3. drawer_dark_liquidglass.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::LiquidGlass;
                o.accent_argb = 0xFF4CC2FFu;
                o.hovered_box = 0;
                save_case(L"drawer_dark_liquidglass.png", o, base_state,
                          "Snapshot 3: drawer_dark_liquidglass.png (Dark Liquid Glass refraction over vivid Bloom, 150% DPI)");
            }
            // 4. drawer_light_category.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.active_category = std::string(model::kAppCatDev);
                o.hovered_box = 1;
                save_case(L"drawer_light_category.png", o, base_state,
                          "Snapshot 4: drawer_light_category.png (Light category view: header + 按使用习惯排序, 150% DPI)");
            }
            // 5. drawer_light_search_best.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.search_query = L"vs";
                o.selected_box = 0;
                o.best_running = true;
                save_case(L"drawer_light_search_best.png", o, base_state,
                          "Snapshot 5: drawer_light_search_best.png (Light search: 最佳匹配 card + 其他结果, 150% DPI)");
            }
            // 6. drawer_dark_search_empty.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF4CC2FFu;
                o.search_query = L"zzqx";
                save_case(L"drawer_dark_search_empty.png", o, base_state,
                          "Snapshot 6: drawer_dark_search_empty.png (Dark empty search state + pinyin suggestion, 150% DPI)");
            }
            // 7. drawer_narrow_home.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 500; o.height = 520; o.scale = 1.5f;
                o.dark = true; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF4CC2FFu;
                o.hovered_box = 2;
                save_case(L"drawer_narrow_home.png", o, base_state,
                          "Snapshot 7: drawer_narrow_home.png (Narrow 500px compact sidebar, two-line names, 150% DPI)");
            }
            // 8. drawer_light_inline_cat_edit.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 700; o.height = 560; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.inline_editor_open = true;
                o.inline_mode = AppDrawerInlineMode::CreateCategory;
                o.inline_text = L"前端开发";
                save_case(L"drawer_light_inline_cat_edit.png", o, base_state,
                          "Snapshot 8: drawer_light_inline_cat_edit.png (Light inline New Category bar open, 150% DPI)");
            }
            // 9. drawer_narrow_search_best.png
            {
                AppDrawerSnapshotOptions o;
                o.width = 500; o.height = 520; o.scale = 1.5f;
                o.dark = false; o.material = model::CardMaterial::Acrylic;
                o.accent_argb = 0xFF0067C0u;
                o.search_query = L"w";
                o.selected_box = 0;
                o.best_running = true;
                save_case(L"drawer_narrow_search_best.png", o, base_state,
                          "Snapshot 9: drawer_narrow_search_best.png (Narrow best-match card with wrapped buttons, 150% DPI)");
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
