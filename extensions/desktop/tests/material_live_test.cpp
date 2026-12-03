#include "host/render/desktop_renderer.h"
#include "host/render/desktop_appearance.h"
#include <dwmapi.h>
#include <wincodec.h>
#include <filesystem>
#include <cstdio>
#include <cwchar>
#include <vector>
#include <memory>
#include <cmath>
#include <algorithm>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")

using namespace pulse::desktop;
using Microsoft::WRL::ComPtr;
namespace {
constexpr int width = 520, height = 360;
COLORREF fixture_background = RGB(0, 0, 0);
bool fixture_split_background = false;
LRESULT CALLBACK FixtureProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        HBRUSH brush = CreateSolidBrush(fixture_background);
        FillRect(dc, &paint.rcPaint, brush);
        DeleteObject(brush);
        if (fixture_split_background) {
            RECT lower{0, height / 2, width, height};
            FillRect(dc, &lower, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        }
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
void Pump() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}
struct Window {
    HWND hwnd = nullptr;
    ~Window() { if (hwnd) DestroyWindow(hwnd); }
};
bool Capture(HWND hwnd, const std::filesystem::path& path, std::vector<unsigned char>& pixels) {
    POINT origin{};
    if (!ClientToScreen(hwnd, &origin)) return false;
    HDC screen = GetDC(nullptr), memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = bitmap ? SelectObject(memory, bitmap) : nullptr;
    bool ok = bitmap && BitBlt(memory, 0, 0, width, height, screen, origin.x, origin.y, SRCCOPY | CAPTUREBLT);
    if (ok) {
        GdiFlush();
        pixels.assign(static_cast<unsigned char*>(bits), static_cast<unsigned char*>(bits) + width * height * 4);
        for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
    }
    if (old) SelectObject(memory, old);
    if (bitmap) DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (!ok) return false;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(width, height))) return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(frame->SetPixelFormat(&format)) && format == GUID_WICPixelFormat32bppBGRA &&
        SUCCEEDED(frame->WritePixels(height, width * 4, static_cast<UINT>(pixels.size()), pixels.data())) &&
        SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}
double Difference(const std::vector<unsigned char>& a, const std::vector<unsigned char>& b) {
    if (a.size() != width * height * 4 || a.size() != b.size()) return -1;
    // Interior material only, excluding all text, borders, and empty-group hint.
    double total = 0;
    for (int y = 240; y < 280; ++y) for (int x = 70; x < 430; ++x) {
        const size_t p = static_cast<size_t>((y * width + x) * 4);
        for (int c = 0; c < 3; ++c) total += std::abs(int(a[p + c]) - int(b[p + c]));
    }
    return total / (40 * 360 * 3);
}
double PatchBrightness(const std::vector<unsigned char>& pixels, int y0) {
    if (pixels.size() != width * height * 4) return -1;
    double total = 0;
    for (int y = y0; y < y0 + 30; ++y) for (int x = 70; x < 130; ++x) {
        const size_t offset = static_cast<size_t>((y * width + x) * 4);
        for (int c = 0; c < 3; ++c) total += pixels[offset + c];
    }
    return total / (30 * 60 * 3);
}
// Removes each channel's mean so a uniform tint change cannot masquerade as texture.
double SpatialRms(const std::vector<unsigned char>& a, const std::vector<unsigned char>* b = nullptr) {
    if (a.size() != width * height * 4 || (b && b->size() != a.size())) return -1;
    double sum[3]{}, squares[3]{};
    constexpr double samples = 40 * 360;
    for (int y = 240; y < 280; ++y) for (int x = 70; x < 430; ++x) {
        const size_t p = static_cast<size_t>((y * width + x) * 4);
        for (int c = 0; c < 3; ++c) {
            const double value = double(a[p + c]) - (b ? double((*b)[p + c]) : 0.0);
            sum[c] += value;
            squares[c] += value * value;
        }
    }
    double variance = 0;
    for (int c = 0; c < 3; ++c) variance += (std::max)(0.0, squares[c] / samples - std::pow(sum[c] / samples, 2));
    return std::sqrt(variance / 3);
}

bool WriteBgraPng(const std::filesystem::path& path, const uint8_t* pixels, uint32_t row_pitch,
                  uint32_t w, uint32_t h) {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h))) return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    return SUCCEEDED(frame->SetPixelFormat(&format)) && format == GUID_WICPixelFormat32bppBGRA &&
        SUCCEEDED(frame->WritePixels(h, row_pitch, row_pitch * h, const_cast<BYTE*>(pixels))) &&
        SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

bool WriteZoomedCropPng(const std::filesystem::path& path, const uint8_t* pixels, uint32_t row_pitch,
                        uint32_t src_w, uint32_t src_h, int x0, int y0, int cw, int ch, int zoom) {
    x0 = std::clamp(x0, 0, static_cast<int>(src_w) - 1);
    y0 = std::clamp(y0, 0, static_cast<int>(src_h) - 1);
    cw = std::clamp(cw, 1, static_cast<int>(src_w) - x0);
    ch = std::clamp(ch, 1, static_cast<int>(src_h) - y0);
    const uint32_t dw = static_cast<uint32_t>(cw * zoom);
    const uint32_t dh = static_cast<uint32_t>(ch * zoom);
    std::vector<uint8_t> out(static_cast<size_t>(dw) * dh * 4u, 255u);
    for (int y = 0; y < ch; ++y) {
        const uint8_t* srow = pixels + static_cast<size_t>(y0 + y) * row_pitch;
        for (int x = 0; x < cw; ++x) {
            const uint8_t* sp = srow + static_cast<size_t>(x0 + x) * 4u;
            for (int dy = 0; dy < zoom; ++dy) {
                uint8_t* drow = out.data() + static_cast<size_t>((y * zoom + dy) * static_cast<int>(dw)) * 4u;
                for (int dx = 0; dx < zoom; ++dx) {
                    uint8_t* dp = drow + static_cast<size_t>(x * zoom + dx) * 4u;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255u;
                }
            }
        }
    }
    return WriteBgraPng(path, out.data(), dw * 4u, dw, dh);
}

int RunDockCornerAndDefaultsSuite(const std::filesystem::path& out_dir) {
    std::filesystem::create_directories(out_dir);
    int failed = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        failed += !ok;
    };

    // 1. Single-source-of-truth physical pixel alignment across 100%/125%/150%/200% DPI.
    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        const D2D1_RECT_F raw = D2D1::RectF(532.33f, 951.7f, 1387.67f, 1019.7f);
        const auto a = render::AlignRoundedRectToPixels(raw, 21.08f, scale);
        const bool int_edges =
            std::fabs(a.x_px - std::round(a.x_px)) < 1e-4f &&
            std::fabs(a.y_px - std::round(a.y_px)) < 1e-4f &&
            std::fabs(a.w_px - std::round(a.w_px)) < 1e-4f &&
            std::fabs(a.h_px - std::round(a.h_px)) < 1e-4f;
        const bool roundtrip =
            std::fabs(a.rect_dip.left * scale - a.x_px) < 1e-3f &&
            std::fabs((a.rect_dip.right - a.rect_dip.left) * scale - a.w_px) < 1e-3f &&
            std::fabs(a.radius_dip * scale - a.radius_px) < 1e-3f &&
            a.radius_px <= std::min(a.w_px, a.h_px) * 0.5f + 1e-4f;
        check(int_edges && roundtrip, "AlignRoundedRectToPixels snaps edges & radius cleanly at DPI");
    }

    // 2. Live ReadSystemAppearance / ReadWindowsSystemDarkMode matches Windows registry directly.
    {
        DWORD reg_light = 1, reg_sz = sizeof(reg_light);
        const bool has_sys = RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &reg_light, &reg_sz) == ERROR_SUCCESS;
        const auto app = render::ReadSystemAppearance();
        check(!has_sys || app.dark == (reg_light == 0),
              "ReadSystemAppearance follows live Windows SystemUsesLightTheme registry value");
        std::printf("SYSTEM_THEME reg_present=%d reg_light=%lu appearance_dark=%d transparency=%d\n",
                    has_sys ? 1 : 0, static_cast<unsigned long>(reg_light), app.dark ? 1 : 0,
                    app.transparency ? 1 : 0);
    }

    // 3. Live DComp + HostBackdropLayer: Dock-only Acrylic + Default Desktop (Group+Tile+Dock) Acrylic.
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PulseDockAcrylicLiveFixture";
        RegisterClassW(&wc);
        Window win{CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
            wc.lpszClassName, L"Pulse Dock Acrylic Fixture", WS_POPUP,
            -30000, -30000, 1440, 600, nullptr, nullptr, wc.hInstance, nullptr)};
        render::DesktopRenderer live_r;
        const bool ok = win.hwnd && live_r.InitializeForHwnd(win.hwnd, 1440, 600, true, false);
        check(ok && live_r.UsingVirtualSurface(), "live DComp virtual surface initialized for Dock Acrylic test");
        if (ok) {
            live_r.SetSurfaceGeometry(144, {0, 0, 1440, 600}, {-30000, -30000, 1440, 600});
            model::DesktopModelState st{};
            check(st.settings.default_material == model::CardMaterial::Acrylic,
                  "BeautifySettings::default_material defaults to Acrylic");
            st.settings.organize_enabled = false;
            st.settings.tiles_enabled = false;
            st.settings.dock_enabled = true;
            st.settings.dark_mode = false;
            render::LiveTileRuntimeData live{};
            live.dock.BuildDemoItems(true);
            live.dock.BuildDemoSystemSnapshot(true, false);
            live.dock.ComputeGeometry({0, 0, 960, 400}, st.settings, -1.0f, 0.0f, 0.0);
            render::DesktopInteractionState inter{};
            inter.banner_suppressed = true;
            inter.transparency_enabled = true;
            inter.dock_bar_reveal = 1.0f;

            live_r.InvalidateAll();
            check(live_r.Tick(st, {}, {}, live, inter), "Dock-only default Acrylic frame rendered");
            if (live_r.NativeAcrylicActive()) {
                check(live_r.NativeAcrylicVisualCount() == 1,
                      "Dock-only Acrylic creates exactly 1 native HostBackdrop visual (even with organize_enabled=false)");
                const auto upd_light = live_r.NativeAcrylicUpdateCount();
                st.settings.dark_mode = true;
                inter.host_dark_mode = true;
                live_r.InvalidateAll();
                check(live_r.Tick(st, {}, {}, live, inter), "Dock Acrylic Light -> Dark theme transition rendered");
                check(live_r.NativeAcrylicVisualCount() == 1 && live_r.NativeAcrylicUpdateCount() == upd_light,
                      "Light -> Dark Acrylic switch updates HostBackdrop brush in-place without rebuilding visual");

                // Now add 1 default group + 1 default tile (both FollowHost): ALL 3 must resolve to Acrylic!
                st.settings.organize_enabled = true;
                st.settings.tiles_enabled = true;
                model::DesktopGroup grp{};
                grp.id = "def_grp"; grp.title = L"默认分组"; grp.x = 24; grp.y = 24; grp.cols = 3; grp.visible_rows = 2;
                st.groups.push_back(grp);
                model::GroupComputedView gv{};
                gv.group_id = grp.id; gv.frame = {24, 24, 280, 220};
                std::vector<model::GroupComputedView> gvs{gv};
                model::DesktopTile tile{};
                tile.id = "def_tile"; tile.kind = model::TileKind::Clock; tile.title = L"时钟";
                tile.size = {2, 2}; tile.free_placed = true; tile.x = 640; tile.y = 24; tile.w = 208; tile.h = 208;
                st.tiles.push_back(tile);

                live_r.InvalidateAll();
                check(live_r.Tick(st, gvs, {}, live, inter), "Default Desktop Organizer (Group + Tile + Dock) rendered");
                check(live_r.NativeAcrylicVisualCount() == 3,
                      "Default Group + Tile + Dock ALL resolve to Acrylic (3 native visuals; tile not forced to LiquidGlass)");

                st.settings.default_material = model::CardMaterial::Solid;
                live_r.InvalidateAll();
                check(live_r.Tick(st, gvs, {}, live, inter) && live_r.NativeAcrylicVisualCount() == 0,
                      "Switching Desktop effect to Solid clears all 3 native Acrylic visuals");
            }
            live_r.Shutdown();
        }
    }

    // 4. Create a uniform pale-blue (#DBE7FF) test wallpaper matching media_1796268259365_87ee7da6.png.
    const std::filesystem::path wall_path = out_dir / L"pale_blue_wallpaper.png";
    {
        constexpr uint32_t ww = 256, wh = 256;
        std::vector<uint8_t> wp(static_cast<size_t>(ww) * wh * 4u);
        for (size_t i = 0; i < static_cast<size_t>(ww) * wh; ++i) {
            wp[i * 4 + 0] = 255u; // B
            wp[i * 4 + 1] = 231u; // G
            wp[i * 4 + 2] = 219u; // R (#DBE7FF)
            wp[i * 4 + 3] = 255u; // A
        }
        check(WriteBgraPng(wall_path, wp.data(), ww * 4u, ww, wh), "generated #DBE7FF pale-blue test wallpaper");
    }

    // 5. Pixel-exact Dock rounded-corner audit across DPIs (100%, 125%, 150%, 200%) & materials & Light/Dark.
    struct CornerCase {
        const char* name;
        uint32_t dpi;
        model::CardMaterial mat;
        bool dark;
        bool check_shadow_gap;
    };
    const CornerCase cases[] = {
        {"acrylic_light_100dpi",     96,  model::CardMaterial::Acrylic,     false, true},
        {"acrylic_light_125dpi",     120, model::CardMaterial::Acrylic,     false, true},
        {"acrylic_light_150dpi",     144, model::CardMaterial::Acrylic,     false, true},
        {"acrylic_light_200dpi",     192, model::CardMaterial::Acrylic,     false, true},
        {"acrylic_dark_100dpi",      96,  model::CardMaterial::Acrylic,     true,  true},
        {"acrylic_dark_150dpi",      144, model::CardMaterial::Acrylic,     true,  true},
        {"liquidglass_light_100dpi", 96,  model::CardMaterial::LiquidGlass, false, false},
        {"liquidglass_light_150dpi", 144, model::CardMaterial::LiquidGlass, false, false},
        {"liquidglass_dark_150dpi",  144, model::CardMaterial::LiquidGlass, true,  false},
        {"mica_light_150dpi",        144, model::CardMaterial::Mica,        false, true},
        {"solid_light_150dpi",       144, model::CardMaterial::Solid,       false, true},
    };

    double acrylic_light_mean = -1.0;
    double acrylic_dark_mean = -1.0;
    uint64_t acrylic_150_hash = 0;
    uint64_t liquidglass_150_hash = 0;
    // Keep offscreen renderers alive across the loop so Windows' heap cannot recycle a freed
    // ID2D1Factory1* address into tile_liquid_glass.cpp's raw-pointer factory registration cache.
    std::vector<std::unique_ptr<render::DesktopRenderer>> keep_renderers;

    for (const auto& tc : cases) {
        const float s = static_cast<float>(tc.dpi) / 96.0f;
        const int dip_w = 1280, dip_h = 220;
        const uint32_t px_w = static_cast<uint32_t>(std::lround(dip_w * s));
        const uint32_t px_h = static_cast<uint32_t>(std::lround(dip_h * s));

        keep_renderers.push_back(std::make_unique<render::DesktopRenderer>());
        render::DesktopRenderer& r = *keep_renderers.back();
        const bool init_ok = r.InitializeOffscreen(px_w, px_h);
        check(init_ok, tc.name);
        if (!init_ok) continue;
        r.SetSurfaceGeometry(tc.dpi, {0, 0, static_cast<int>(px_w), static_cast<int>(px_h)},
                             {0, 0, static_cast<int>(px_w), static_cast<int>(px_h)});

        model::DesktopModelState st{};
        st.settings.organize_enabled = false;
        st.settings.tiles_enabled = false;
        st.settings.dock_enabled = true;
        st.settings.dark_mode = tc.dark;
        st.settings.default_material = tc.mat;
        st.settings.card_opacity_percent = 60;
        st.settings.wallpaper_preset = model::WallpaperPreset::Bloom;

        render::LiveTileRuntimeData live{};
        live.dock.BuildDemoItems(true);
        live.dock.BuildDemoSystemSnapshot(true, false);
        live.dock.ComputeGeometry({0, 0, dip_w, dip_h}, st.settings, -1.0f, 0.0f, 0.0);

        render::DesktopInteractionState inter{};
        inter.banner_suppressed = true;
        inter.transparency_enabled = true;
        inter.force_opaque_wallpaper = true;
        inter.host_dark_mode = tc.dark;
        inter.dock_bar_reveal = 1.0f;

        const auto aligned = render::AlignRoundedRectToPixels(live.dock.pill_rect, live.dock.pill_radius, s);

        const bool rendered = r.RenderCompositeMapped(st, {}, {}, live, inter, nullptr,
            [&](const uint8_t* pixels, uint32_t pitch, uint32_t w, uint32_t h) -> bool {
                const std::wstring wname(tc.name, tc.name + std::strlen(tc.name));
                WriteBgraPng(out_dir / (L"dock_" + wname + L".png"), pixels, pitch, w, h);

                uint64_t frame_hash = 14695981039346656037ull;
                for (uint32_t y = 0; y < h; y += 2) {
                    const uint8_t* row = pixels + static_cast<size_t>(y) * pitch;
                    for (uint32_t x = 0; x < w * 4u; x += 4) {
                        frame_hash = (frame_hash ^ row[x]) * 1099511628211ull;
                    }
                }
                if (tc.dpi == 144 && !tc.dark) {
                    if (tc.mat == model::CardMaterial::Acrylic) acrylic_150_hash = frame_hash;
                    if (tc.mat == model::CardMaterial::LiquidGlass) liquidglass_150_hash = frame_hash;
                }

                // Save 4x zoomed left-corner and right-corner close-ups around the rounded cap.
                const int pad_px = static_cast<int>(std::lround(22.0f * s));
                const int box_w = static_cast<int>(std::lround(96.0f * s));
                const int box_h = static_cast<int>(std::lround(aligned.h_px)) + pad_px * 2;
                const int lx0 = static_cast<int>(aligned.x_px) - pad_px;
                const int ly0 = static_cast<int>(aligned.y_px) - pad_px;
                WriteZoomedCropPng(out_dir / (L"dock_" + wname + L"_left_4x.png"),
                                   pixels, pitch, w, h, lx0, ly0, box_w, box_h, 4);
                const int rx0 = static_cast<int>(aligned.x_px + aligned.w_px) - box_w + pad_px;
                WriteZoomedCropPng(out_dir / (L"dock_" + wname + L"_right_4x.png"),
                                   pixels, pitch, w, h, rx0, ly0, box_w, box_h, 4);

                // Measure interior mean brightness on the pill left padding strip (away from icons).
                if (tc.mat == model::CardMaterial::Acrylic && tc.dpi == 144) {
                    double sum = 0.0;
                    int cnt = 0;
                    const int sx0 = static_cast<int>(aligned.x_px) + 5;
                    const int sx1 = static_cast<int>(aligned.x_px) + 14;
                    const int sy0 = static_cast<int>(aligned.y_px + aligned.h_px * 0.35f);
                    const int sy1 = static_cast<int>(aligned.y_px + aligned.h_px * 0.65f);
                    for (int y = sy0; y < sy1; ++y) {
                        const uint8_t* row = pixels + static_cast<size_t>(y) * pitch;
                        for (int x = sx0; x < sx1; ++x) {
                            sum += (row[x * 4 + 0] + row[x * 4 + 1] + row[x * 4 + 2]) / 3.0;
                            ++cnt;
                        }
                    }
                    const double mean = cnt > 0 ? sum / cnt : -1.0;
                    if (tc.dark) acrylic_dark_mean = mean;
                    else acrylic_light_mean = mean;
                }

                // Scan all 4 rounded corners: verify there is NO abrupt shadow-cutoff gap
                // (dark shadow -> pure unshadowed background -> pill border) at the 45-degree corner arc!
                if (tc.check_shadow_gap) {
                    const float cx_l = aligned.x_px + aligned.radius_px;
                    const float cx_r = aligned.x_px + aligned.w_px - aligned.radius_px;
                    const float cy_t = aligned.y_px + aligned.radius_px;
                    const float cy_b = aligned.y_px + aligned.h_px - aligned.radius_px;
                    auto check_corner_arc = [&](float cx, float cy, float dir_x, float dir_y) -> int {
                        int valley_spikes = 0;
                        const float r_start = aligned.radius_px + 12.0f * s;
                        const float r_end = aligned.radius_px + 1.5f;
                        const int bg_x = std::clamp(static_cast<int>(std::lround(cx + dir_x * (aligned.radius_px + 22.0f * s) * 0.7071f)), 0, static_cast<int>(w) - 1);
                        const int bg_y = std::clamp(static_cast<int>(std::lround(cy + dir_y * (aligned.radius_px + 22.0f * s) * 0.7071f)), 0, static_cast<int>(h) - 1);
                        const uint8_t* bgp = pixels + static_cast<size_t>(bg_y) * pitch + static_cast<size_t>(bg_x) * 4u;
                        const double bg_lum = (bgp[0] + bgp[1] + bgp[2]) / 3.0;
                        double min_shadow_lum = bg_lum;
                        for (float d = r_start; d >= r_end; d -= 0.75f) {
                            const int px = std::clamp(static_cast<int>(std::lround(cx + dir_x * d * 0.7071f)), 0, static_cast<int>(w) - 1);
                            const int py = std::clamp(static_cast<int>(std::lround(cy + dir_y * d * 0.7071f)), 0, static_cast<int>(h) - 1);
                            const uint8_t* p = pixels + static_cast<size_t>(py) * pitch + static_cast<size_t>(px) * 4u;
                            const double lum = (p[0] + p[1] + p[2]) / 3.0;
                            if (min_shadow_lum < bg_lum - 4.0 && lum > bg_lum - 2.0 && d > aligned.radius_px + 2.0f) {
                                ++valley_spikes;
                            }
                            if (lum < min_shadow_lum) min_shadow_lum = lum;
                        }
                        return valley_spikes;
                    };
                    const int tl_gaps = check_corner_arc(cx_l, cy_t, -1.0f, -1.0f);
                    const int bl_gaps = check_corner_arc(cx_l, cy_b, -1.0f, +1.0f);
                    const int tr_gaps = check_corner_arc(cx_r, cy_t, +1.0f, -1.0f);
                    const int br_gaps = check_corner_arc(cx_r, cy_b, +1.0f, +1.0f);
                    std::printf("CORNER_AUDIT %s dpi=%u r_px=%.1f tl=%d bl=%d tr=%d br=%d\n",
                                tc.name, tc.dpi, aligned.radius_px, tl_gaps, bl_gaps, tr_gaps, br_gaps);
                    check(tl_gaps == 0 && bl_gaps == 0 && tr_gaps == 0 && br_gaps == 0,
                          "zero corner crescent gap between exterior shadow and pill boundary");
                }
                return true;
            });
        check(rendered, "rendered Dock corner snapshot");
    }
    keep_renderers.clear();

    check(acrylic_150_hash != 0 && liquidglass_150_hash != 0 && acrylic_150_hash != liquidglass_150_hash,
          "150% DPI Dock LiquidGlass renders distinctly from Acrylic (not silently falling back)");

    std::printf("DOCK_ACRYLIC_THEME light_mean=%.1f dark_mean=%.1f\n", acrylic_light_mean, acrylic_dark_mean);
    check(acrylic_light_mean > 195.0 && acrylic_dark_mean >= 0.0 && acrylic_dark_mean < 110.0,
          "Dock Acrylic visibly flips between bright Light theme and dark Charcoal theme");

    // 6. Full default Desktop Organizer (Groups + Tiles + Dock) Light & Dark at 150% DPI.
    for (bool dark : {false, true}) {
        const uint32_t dpi = 144;
        const float s = 1.5f;
        const int dip_w = 1280, dip_h = 720;
        const uint32_t px_w = static_cast<uint32_t>(dip_w * s);
        const uint32_t px_h = static_cast<uint32_t>(dip_h * s);
        render::DesktopRenderer r;
        if (!r.InitializeOffscreen(px_w, px_h)) { check(false, "default desktop offscreen init"); continue; }
        r.SetSurfaceGeometry(dpi, {0, 0, static_cast<int>(px_w), static_cast<int>(px_h)},
                             {0, 0, static_cast<int>(px_w), static_cast<int>(px_h)});
        model::DesktopModelState st{};
        st.settings.dark_mode = dark;
        st.settings.dock_enabled = true;
        st.settings.wallpaper_preset = model::WallpaperPreset::Bloom;
        st.groups = model::MakeDefaultGroups({0, 0, dip_w, dip_h});
        st.tiles = model::MakeDefaultTiles();
        const auto board = model::ComputeTileBoardRect({0, 0, dip_w, dip_h}, true);
        const auto gvs = model::ComputeGroupViews(st, 0);
        render::LiveTileRuntimeData live{};
        live.dock.BuildDemoItems(true);
        live.dock.BuildDemoSystemSnapshot(true, false);
        live.dock.ComputeGeometry({0, 0, dip_w, dip_h}, st.settings, -1.0f, 0.0f, 0.0);
        render::DesktopInteractionState inter{};
        inter.banner_suppressed = true;
        inter.transparency_enabled = true;
        inter.force_opaque_wallpaper = true;
        inter.host_dark_mode = dark;
        inter.dock_bar_reveal = 1.0f;
        const auto path = out_dir / (dark ? L"default_desktop_dark_150dpi.png" : L"default_desktop_light_150dpi.png");
        check(r.RenderCompositePng(path.wstring(), st, gvs, board, live, inter),
              dark ? "default Desktop Organizer + Dock Dark Acrylic PNG" : "default Desktop Organizer + Dock Light Acrylic PNG");
    }

    std::printf("DOCK_CORNERS_RESULT failed=%d\n", failed);
    return failed ? 1 : 0;
}

}
int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wcscmp(argv[1], L"--dock-corners") == 0) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(com)) return 3;
        const int rc = RunDockCornerAndDefaultsSuite(argv[2]);
        CoUninitialize();
        return rc;
    }
    if (argc != 2) { std::printf("usage: pulse_desktop_material_live_test [--dock-corners] OUTPUT_DIRECTORY\n"); return 2; }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return 3;
    int failed = 0;
    auto check = [&](bool ok, const char* name) { std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); failed += !ok; };
    const auto thin_light = render::CardAcrylicProfile(false, 80);
    const auto thin_dark = render::CardAcrylicProfile(true, 80);
    check(thin_light.luminosity_opacity >= 0.72f && thin_light.luminosity_opacity <= 0.90f &&
          thin_light.tint_opacity >= 0.20f && thin_light.tint_opacity <= 0.48f,
          "light Acrylic menu clamps WUC backdrop luminosity for WCAG contrast while staying translucent");
    check(thin_dark.luminosity_opacity >= 0.76f && thin_dark.luminosity_opacity <= 0.92f &&
          thin_dark.tint_opacity >= 0.25f && thin_dark.tint_opacity <= 0.52f,
          "dark Acrylic menu clamps WUC backdrop luminosity for WCAG contrast while staying translucent");
    check(render::CardMicaProfile(true, false).luminosity_opacity < 0.65f &&
          render::CardMicaProfile(false, false).tint_opacity >= 0.65f &&
          render::CardSurfaceProfile(false, 30).luminosity_opacity >= 0.65f &&
          render::CardAcrylicProfile(false, 30).luminosity_opacity < thin_light.luminosity_opacity,
          "desktop Mica/MicaAlt/Acrylic lock theme brightness while keeping chroma and slider responsive");
    {
        std::filesystem::create_directories(argv[1]);
        WNDCLASSW wc{};
        wc.lpfnWndProc = FixtureProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = L"PulseDesktopMaterialLiveFixture";
        RegisterClassW(&wc);
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int x = (std::max)(work.left, work.right - width - 40);
        const int y = (std::max)(work.top, work.bottom - height - 40);
        std::printf("FIXTURE screen_x=%d screen_y=%d width=%d height=%d\n", x, y, width, height);
        Window backing{CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            wc.lpszClassName, L"Pulse material fixture backing", WS_POPUP, x, y, width, height,
            nullptr, nullptr, wc.hInstance, nullptr)};
        Window window{CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
            wc.lpszClassName, L"Pulse live material fixture", WS_POPUP, x, y, width, height,
            backing.hwnd, nullptr, wc.hInstance, nullptr)};
        render::DesktopRenderer renderer;
        const bool initialized = backing.hwnd && window.hwnd && renderer.InitializeForHwnd(window.hwnd, width, height, true);
        check(initialized, "InitializeForHwnd real hardware window");
        if (initialized) {
            check(renderer.UsingComposition(), "DirectComposition active (no HWND fallback)");
            std::printf("PATH HWND=%p composition=%d virtual_surface=%d capture=screen-BitBlt-CAPTUREBLT\n",
                static_cast<void*>(window.hwnd), renderer.UsingComposition(), renderer.UsingVirtualSurface());
            ComPtr<IDXGIFactory1> factory;
            ComPtr<IDXGIAdapter1> adapter;
            DXGI_ADAPTER_DESC1 desc{};
            const bool adapter_ok = SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
                SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && SUCCEEDED(adapter->GetDesc1(&desc));
            check(adapter_ok && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE), "default hardware adapter available");
            if (adapter_ok) std::printf("DEFAULT_ADAPTER %ls vendor=%04x device=%04x\n", desc.Description, desc.VendorId, desc.DeviceId);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromWindow(window.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            renderer.SetSurfaceGeometry(96, {mi.rcMonitor.left, mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top}, {x, y, width, height});
            check(renderer.ReloadWallpaper(model::WallpaperPreset::System, true), "load real system wallpaper");
            check(!renderer.Backdrop().WallpaperPath().empty(), "system wallpaper path resolved");
            std::printf("WALLPAPER %ls\n", renderer.Backdrop().WallpaperPath().c_str());
            ShowWindow(backing.hwnd, SW_SHOWNOACTIVATE);
            UpdateWindow(backing.hwnd);
            ShowWindow(window.hwnd, SW_SHOWNOACTIVATE);
            model::DesktopModelState state;
            state.settings.tiles_enabled = false;
            state.settings.default_material = model::CardMaterial::FollowHost;
            model::DesktopGroup group;
            group.id = "material-fixture";
            group.title = L"Live material fixture";
            group.x = 30; group.y = 30; group.cols = 5; group.visible_rows = 2;
            state.groups.push_back(group);
            model::GroupComputedView view;
            view.group_id = group.id;
            view.frame = {30, 30, 460, 290};
            std::vector<model::GroupComputedView> views{view};
            render::DesktopInteractionState interaction;
            interaction.banner_suppressed = true;
            std::vector<unsigned char> themes[2];
            for (int dark = 0; dark <= 1; ++dark) {
                state.settings.dark_mode = dark != 0;
                interaction.host_dark_mode = dark != 0;
                std::vector<unsigned char> captures[7];
                for (int mode = 0; mode < 7; ++mode) {
                    state.groups[0].material = mode == 0 ? model::CardMaterial::Mica : mode == 1 ? model::CardMaterial::MicaAlt :
                        mode == 2 ? model::CardMaterial::FollowHost : mode == 3 ? model::CardMaterial::Mica :
                        mode == 4 ? model::CardMaterial::Solid : model::CardMaterial::MicaAlt;
                    state.settings.card_opacity_percent = mode == 5 ? 30 : mode == 6 ? 100 : 78;
                    interaction.host_material = model::CardMaterial::Mica;
                    interaction.transparency_enabled = mode != 3;
                    renderer.InvalidateAll();
                    check(renderer.Tick(state, views, {}, {}, interaction), "Tick presented actual fixture");
                    for (int n = 0; n < 12; ++n) { Pump(); Sleep(16); }
                    check(SUCCEEDED(DwmFlush()), "DWM composition completed");
                    const auto path = std::filesystem::path(argv[1]) / (L"live-" + std::to_wstring(dark) + L"-" + std::to_wstring(mode) + L".png");
                    check(Capture(window.hwnd, path, captures[mode]), "screen PNG captured");
                }
                const double alt = Difference(captures[0], captures[1]);
                const double follow = Difference(captures[0], captures[2]);
                const double opaque = Difference(captures[3], captures[4]);
                std::printf("PIXELS dark=%d mica_alt_mean_delta=%.6f follow_mean_delta=%.6f opaque_mean_delta=%.6f\n", dark, alt, follow, opaque);
                check(alt > 0.5, "Mica and MicaAlt visibly distinct");
                check(follow >= 0 && follow < 0.05, "FollowHost matches explicit Mica");
                check(opaque >= 0 && opaque < 0.05, "transparency disabled matches Solid");
                const double opacity = Difference(captures[5], captures[6]);
                std::printf("PIXELS dark=%d mica_alt_opacity30_100_mean_delta=%.6f\n", dark, opacity);
                // Official Mica recipe is opaque; the Acrylic strength slider does not alter it.
                check(opacity >= 0 && opacity < 0.05, "opaque MicaAlt remains independent of Acrylic opacity slider");
                themes[dark] = std::move(captures[0]);
            }
            check(Difference(themes[0], themes[1]) > 20, "light and dark Mica visibly distinct");
            state.settings.dark_mode = false;
            state.settings.card_opacity_percent = 78;
            state.groups[0].material = model::CardMaterial::MicaAlt;
            interaction.host_dark_mode = false;
            interaction.transparency_enabled = true;
            const int center_x = work.left + ((work.right - work.left) - width) / 2;
            const int center_y = work.top + ((work.bottom - work.top) - height) / 2;
            std::vector<unsigned char> positions[3];
            for (int location = 0; location < 3; ++location) {
                const int sx = location == 0 ? x : location == 1 ? work.left + 40 : center_x;
                const int sy = location == 0 ? y : location == 1 ? work.top + 40 : center_y;
                std::printf("WALLPAPER_POSITION index=%d sx=%d sy=%d width=%d height=%d\n", location, sx, sy, width, height);
                SetWindowPos(backing.hwnd, HWND_TOPMOST, sx, sy, width, height, SWP_NOACTIVATE);
                SetWindowPos(window.hwnd, HWND_TOPMOST, sx, sy, width, height, SWP_NOACTIVATE);
                renderer.SetSurfaceGeometry(96, {mi.rcMonitor.left, mi.rcMonitor.top,
                    mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top}, {sx, sy, width, height});
                renderer.InvalidateAll();
                check(renderer.Tick(state, views, {}, {}, interaction), "position-mapped live MicaAlt Tick");
                for (int n = 0; n < 12; ++n) { Pump(); Sleep(16); }
                check(SUCCEEDED(DwmFlush()), "position-mapped DWM flush");
                const auto path = std::filesystem::path(argv[1]) / (L"live-wallpaper-position-" + std::to_wstring(location) + L".png");
                check(Capture(window.hwnd, path, positions[location]), "position-mapped real-screen capture");
            }
            const double local_rms = SpatialRms(positions[0]);
            const double position_delta = Difference(positions[0], positions[1]);
            const double pattern_delta = SpatialRms(positions[0], &positions[1]);
            std::printf("TEXTURE local_rms=%.6f position_mean_delta=%.6f position_centered_rms=%.6f\n",
                local_rms, position_delta, pattern_delta);
            check(local_rms > 0.1, "wallpaper variation visible inside card (not uniform fill)");
            check(position_delta > 0.5 && pattern_delta > 0.1, "screen position changes sampled wallpaper pattern, not merely mean tint");
            const double center_rms = SpatialRms(positions[2]);
            std::printf("TEXTURE_CENTER local_rms=%.6f sx=%d sy=%d wallpaper=%ls\n",
                center_rms, center_x, center_y, renderer.Backdrop().WallpaperPath().c_str());
            // One foreground frame per material. Only the owned, nonactivating backing
            // repaints below it: this distinguishes live host backdrop from wallpaper.
            check(GetWindow(window.hwnd, GW_OWNER) == backing.hwnd, "fixture foreground is owned above nonactivating backing");
            for (int material = 0; material < 3; ++material) {
                state.groups[0].material = material == 0 ? model::CardMaterial::Mica :
                    material == 1 ? model::CardMaterial::MicaAlt : model::CardMaterial::Acrylic;
                renderer.InvalidateAll();
                check(renderer.Tick(state, views, {}, {}, interaction), "single foreground frame before dynamic backing changes");
                const auto presents_before = renderer.Metrics().total_presents;
                std::vector<unsigned char> backgrounds[3];
                for (int background = 0; background < 3; ++background) {
                    fixture_background = background == 0 ? RGB(255, 255, 255) : RGB(0, 0, 0);
                    fixture_split_background = background == 2;
                    // No foreground Tick, invalidation, position or activation operation here.
                    RedrawWindow(backing.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
                    for (int n = 0; n < 12; ++n) { Pump(); Sleep(16); }
                    check(SUCCEEDED(DwmFlush()), "dynamic backing DWM flush");
                    const auto path = std::filesystem::path(argv[1]) / (L"live-backing-" + std::to_wstring(material) + L"-" + std::to_wstring(background) + L".png");
                    check(Capture(window.hwnd, path, backgrounds[background]), "dynamic backing real-screen capture");
                }
                const double backing_delta = Difference(backgrounds[0], backgrounds[1]);
                const double split_delta = Difference(backgrounds[0], backgrounds[2]);
                const double split_top = PatchBrightness(backgrounds[2], 90);
                const double split_bottom = PatchBrightness(backgrounds[2], 250);
                bool backing_changed = false;
                if (backgrounds[0].size() == width * height * 4 && backgrounds[1].size() == backgrounds[0].size()) {
                    constexpr size_t corner = (5 * width + 5) * 4;
                    backing_changed = int(backgrounds[0][corner]) - int(backgrounds[1][corner]) > 200;
                }
                std::printf("DYNAMIC_BACKING material=%d white_black_delta=%.6f white_split_bottom_delta=%.6f split_top=%.6f split_bottom=%.6f backing_changed=%d\n",
                    material, backing_delta, split_delta, split_top, split_bottom, backing_changed);
                check(backing_changed, "owned backing visibly changes white to black outside card");
                check(renderer.Metrics().total_presents == presents_before, "dynamic backing test performs zero foreground presents");
                if (material < 2) {
                    check(backing_delta >= 0 && backing_delta < 0.05 && split_delta >= 0 && split_delta < 0.05,
                        "opaque Mica ignores live white/black/split behind-window changes");
                } else {
                    check(backing_delta > 20, "Acrylic follows live behind-window change without foreground redraw");
                    check(split_top >= 0 && split_bottom - split_top > 20,
                        "Acrylic spatial source is correct: lower white half is brighter than upper black half");
                    check(split_delta >= 0 && split_delta < 10,
                        "Acrylic lower-half sample agrees with white backing rather than stale black backing");
                    check(split_bottom > 240,
                        "Acrylic white backing is not darkened by filled foreground shadow rectangles");
                }
            }
            fixture_split_background = false;
            fixture_background = RGB(0, 0, 0);
            RedrawWindow(backing.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE);
            check(renderer.NativeAcrylicActive() && renderer.NativeAcrylicVisualCount() == 1,
                "Acrylic owns exactly one native backdrop visual");
            const auto native_updates = renderer.NativeAcrylicUpdateCount();
            int forced_frames = 0;
            for (int n = 0; n < 100; ++n) {
                renderer.InvalidateAll();
                forced_frames += renderer.Tick(state, views, {}, {}, interaction) ? 1 : 0;
            }
            check(forced_frames == 100 && renderer.NativeAcrylicUpdateCount() == native_updates,
                "100 unchanged-geometry foreground redraws do not rebuild native Acrylic visuals");
            const auto unchanged_updates_after = renderer.NativeAcrylicUpdateCount();
            state.groups[0].material = model::CardMaterial::Solid;
            renderer.InvalidateAll();
            check(renderer.Tick(state, views, {}, {}, interaction) && renderer.NativeAcrylicVisualCount() == 0,
                "switching Acrylic to Solid removes native backdrop visual");
            state.groups[0].material = model::CardMaterial::Acrylic;
            renderer.InvalidateAll();
            check(renderer.Tick(state, views, {}, {}, interaction) && renderer.NativeAcrylicVisualCount() == 1,
                "switching Solid back to Acrylic restores one native visual");
            interaction.transparency_enabled = false;
            renderer.InvalidateAll();
            check(renderer.Tick(state, views, {}, {}, interaction) && renderer.NativeAcrylicVisualCount() == 0,
                "disabling transparency removes native Acrylic visual");
            interaction.transparency_enabled = true;
            renderer.InvalidateAll();
            check(renderer.Tick(state, views, {}, {}, interaction) && renderer.NativeAcrylicVisualCount() == 1,
                "restoring transparency restores one native Acrylic visual");
            const auto saved_groups = state.groups;
            const auto saved_views = views;
            state.groups.clear();
            views.clear();
            renderer.InvalidateAll();
            check(renderer.Tick(state, views, {}, {}, interaction) && renderer.NativeAcrylicVisualCount() == 0,
                "removing every group removes every native Acrylic visual");
            for (int n = 0; n < 12; ++n) { Pump(); Sleep(16); }
            check(SUCCEEDED(DwmFlush()), "removed group DWM flush");
            std::vector<unsigned char> removed;
            check(Capture(window.hwnd, std::filesystem::path(argv[1]) / L"live-acrylic-removed.png", removed),
                "removed Acrylic real-screen capture");
            const double removed_top = PatchBrightness(removed, 90);
            const double removed_bottom = PatchBrightness(removed, 250);
            check(removed_top >= 0 && removed_top < 1 && removed_bottom >= 0 && removed_bottom < 1,
                "removed card exposes black backing without orphan Acrylic regions");
            std::printf("ACRYLIC_LIFECYCLE unchanged_geometry_updates=%llu->%llu removed_top=%.6f removed_bottom=%.6f\n",
                static_cast<unsigned long long>(native_updates), static_cast<unsigned long long>(unchanged_updates_after),
                removed_top, removed_bottom);
            state.groups = saved_groups;
            views = saved_views;
            renderer.InvalidateAll();
            check(renderer.Tick(state, views, {}, {}, interaction) && renderer.NativeAcrylicVisualCount() == 1,
                "restoring group restores exactly one native Acrylic visual");
            // Warm up before resource accounting; budgets permit lazy runtime allocation,
            // not persistent per-tick growth. These are process metrics, not VRAM claims.
            for (int n = 0; n < 32; ++n) renderer.Tick(state, views, {}, {}, interaction);
            PROCESS_MEMORY_COUNTERS_EX before{}, after{};
            before.cb = sizeof(before); after.cb = sizeof(after);
            DWORD handles_before = 0, handles_after = 0;
            const bool before_ok = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&before), sizeof(before)) &&
                GetProcessHandleCount(GetCurrentProcess(), &handles_before);
            const auto metrics_before = renderer.Metrics();
            const auto material_before = renderer.Backdrop().MaterialStats();
            auto* const mica_bitmap = renderer.Backdrop().MicaBlurBitmap();
            auto* const mica_brush = renderer.Backdrop().MicaBrush();
            FILETIME created{}, exited{}, kernel_before{}, user_before{}, kernel_after{}, user_after{};
            LARGE_INTEGER qpc_before{}, qpc_after{}, qpc_frequency{};
            const bool cpu_before_ok = GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel_before, &user_before) != FALSE;
            const bool frequency_ok = QueryPerformanceFrequency(&qpc_frequency) != FALSE;
            QueryPerformanceCounter(&qpc_before);
            int idle_draws = 0;
            for (int n = 0; n < 1000; ++n) idle_draws += renderer.Tick(state, views, {}, {}, interaction) ? 1 : 0;
            QueryPerformanceCounter(&qpc_after);
            const bool cpu_after_ok = GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel_after, &user_after) != FALSE;
            auto ticks = [](FILETIME ft) { return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; };
            check(cpu_before_ok && cpu_after_ok && frequency_ok, "idle CPU and elapsed measurements available");
            if (cpu_before_ok && cpu_after_ok && frequency_ok) {
                const double cpu_ms = static_cast<double>(ticks(kernel_after) + ticks(user_after) - ticks(kernel_before) - ticks(user_before)) / 10000.0;
                const double elapsed_ms = 1000.0 * static_cast<double>(qpc_after.QuadPart - qpc_before.QuadPart) / static_cast<double>(qpc_frequency.QuadPart);
                std::printf("IDLE_CPU ticks=1000 process_kernel_user_ms=%.6f elapsed_ms=%.6f\n", cpu_ms, elapsed_ms);
            }
            const auto metrics_after = renderer.Metrics();
            const auto material_after = renderer.Backdrop().MaterialStats();
            const bool after_ok = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&after), sizeof(after)) &&
                GetProcessHandleCount(GetCurrentProcess(), &handles_after);
            check(before_ok && after_ok, "process memory and handle measurements available");
            check(idle_draws == 0 && metrics_after.total_presents == metrics_before.total_presents &&
                metrics_after.idle_ticks_skipped - metrics_before.idle_ticks_skipped == 1000, "1000 idle Tick calls perform zero presents");
            check(mica_bitmap == renderer.Backdrop().MicaBlurBitmap() && mica_brush == renderer.Backdrop().MicaBrush(),
                "idle Tick retains wallpaper bitmap and brush identities");
            check(material_after.card_builds == material_before.card_builds &&
                material_after.menu_builds == material_before.menu_builds &&
                material_after.menu_uploads == material_before.menu_uploads,
                "1000 idle Tick calls rebuild/upload zero material resources");
            std::printf("IDLE_MATERIAL card_builds=%llu->%llu menu_builds=%llu->%llu menu_uploads=%llu->%llu cpu_wallpaper_bytes=%zu\n",
                static_cast<unsigned long long>(material_before.card_builds), static_cast<unsigned long long>(material_after.card_builds),
                static_cast<unsigned long long>(material_before.menu_builds), static_cast<unsigned long long>(material_after.menu_builds),
                static_cast<unsigned long long>(material_before.menu_uploads), static_cast<unsigned long long>(material_after.menu_uploads),
                material_after.cpu_wallpaper_bytes);
            check(material_after.cpu_wallpaper_bytes <= 4u * 1024u * 1024u &&
                material_after.card_bitmap_bytes <= 16u * 1024u * 1024u &&
                material_after.menu_bitmap_bytes <= 8u * 1024u * 1024u,
                "explicit backing budgets: CPU<=4MiB cards<=16MiB menu<=8MiB (not driver total VRAM)");
            std::printf("MATERIAL_BYTES cpu_wallpaper=%zu card_bitmap=%zu menu_bitmap=%zu accounting=explicit_buffers_not_driver_total_VRAM\n",
                material_after.cpu_wallpaper_bytes, material_after.card_bitmap_bytes, material_after.menu_bitmap_bytes);
            constexpr SIZE_T memory_tolerance = 8u * 1024u * 1024u;
            check(before_ok && after_ok && after.PrivateUsage <= before.PrivateUsage + memory_tolerance &&
                after.WorkingSetSize <= before.WorkingSetSize + memory_tolerance && handles_after <= handles_before + 8,
                "idle process private/working-set growth <=8MiB and handle growth <=8");
            std::printf("IDLE private_before=%zu private_after=%zu working_set_before=%zu working_set_after=%zu handles_before=%lu handles_after=%lu presents_delta=%llu\n",
                before.PrivateUsage, after.PrivateUsage, before.WorkingSetSize, after.WorkingSetSize, handles_before, handles_after,
                static_cast<unsigned long long>(metrics_after.total_presents - metrics_before.total_presents));
            SetWindowPos(backing.hwnd, HWND_TOPMOST, center_x, center_y, width, height, SWP_NOACTIVATE);
            SetWindowPos(window.hwnd, HWND_TOPMOST, center_x, center_y, width, height, SWP_NOACTIVATE);
            renderer.Shutdown();
            // Virtual desktop surfaces intentionally omit the wallpaper plane. Use the
            // real HWND swapchain path for this supplementary mapping screenshot.
            const bool composite_ready = renderer.InitializeForHwnd(window.hwnd, width, height, false);
            check(composite_ready, "supplementary real HWND wallpaper composite initialized");
            if (composite_ready) {
                renderer.SetSurfaceGeometry(96, {mi.rcMonitor.left, mi.rcMonitor.top,
                    mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top}, {center_x, center_y, width, height});
                std::printf("COMPOSITE_POSITION sx=%d sy=%d\n", center_x, center_y);
                check(renderer.ReloadWallpaper(model::WallpaperPreset::System, false), "composite loads same system wallpaper");
                interaction.force_opaque_wallpaper = true;
                interaction.transparency_enabled = true;
                state.settings.card_opacity_percent = 78;
                state.groups[0].material = model::CardMaterial::MicaAlt;
                for (int dark = 0; dark <= 1; ++dark) {
                    state.settings.dark_mode = dark != 0;
                    interaction.host_dark_mode = dark != 0;
                    renderer.InvalidateAll();
                    check(renderer.Tick(state, views, {}, {}, interaction), "supplementary wallpaper composite Tick");
                    for (int n = 0; n < 12; ++n) { Pump(); Sleep(16); }
                    check(SUCCEEDED(DwmFlush()), "supplementary composite DWM flush");
                    std::vector<unsigned char> composite;
                    const auto path = std::filesystem::path(argv[1]) / (L"live-wallpaper-composite-" + std::to_wstring(dark) + L".png");
                    check(Capture(window.hwnd, path, composite), "supplementary actual-screen wallpaper composite PNG");
                }
                std::printf("COMPOSITE_PATH real_HWND_swapchain force_opaque_wallpaper=1 capture=screen-BitBlt\n");
                renderer.Shutdown();
            }
        }
    }
    CoUninitialize();
    std::printf("RESULT failed=%d windows destroyed; no desktop settings changed\n", failed);
    return failed ? 1 : 0;
}


