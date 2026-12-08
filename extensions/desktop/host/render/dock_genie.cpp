// dock_genie.cpp - Direct3D 11 + DirectComposition Genie & Scale minimize/restore animator.
// Pure GPU single-pass vertex warp (precompiled FXC shaders, zero CPU vertex rebuilds),
// SSE2 1-pass capture downscaling, dedicated VSync-locked render thread (immune to host UI
// stalls and dual-clock collisions), and strict zero-retention transient VRAM cleanup.
#include "host/render/dock_genie.h"

#include "dock_genie_ps.h"
#include "dock_genie_vs.h"

#include <d3d11_4.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <emmintrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>

namespace pulse::desktop::render {
namespace {

using Microsoft::WRL::ComPtr;

constexpr int kMeshCols = 32;
constexpr int kMeshRows = 96; // dense along funnel axis for smooth curved walls on all edges

struct alignas(16) GenieShaderParams {
    float win_rect[4];    // x0, y0, x1, y1 in canvas px
    float dock_rect[4];   // dx0, dy0, dx1, dy1 in canvas px
    float canvas_tex[4];  // inv_cw, inv_ch, tex_w, tex_h
    float anim_params[4]; // progress [0..1], corner_rad_tex_px, style (0=Genie,1=Scale), dock_edge
};
static_assert(sizeof(GenieShaderParams) == 64, "GenieShaderParams must stay 16-byte aligned (64 B)");

inline float Clamp01(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }

bool HasNonBlackPixelsStrided(const uint32_t* base, int stride, int w, int h) noexcept {
    if (!base || stride < w || w < 4 || h < 4) return false;
    int non_zero = 0;
    for (int gy = 1; gy <= 5; ++gy) {
        const uint32_t* row = base + static_cast<size_t>((h * gy) / 6) * static_cast<size_t>(stride);
        for (int gx = 1; gx <= 5; ++gx) {
            const uint32_t c = row[(w * gx) / 6];
            if ((c & 0x00FFFFFFu) != 0) ++non_zero;
        }
    }
    return non_zero >= 2;
}

void CopyOpaqueSSE2(const uint32_t* src, int src_stride, uint32_t* dst, int w, int h) noexcept {
    const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
    for (int y = 0; y < h; ++y) {
        const uint32_t* srow = src + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        uint32_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(w);
        int x = 0;
        for (; x + 3 < w; x += 4) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srow + x));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(drow + x), _mm_or_si128(v, alpha_mask));
        }
        for (; x < w; ++x) {
            drow[x] = srow[x] | 0xFF000000u;
        }
    }
}

// Single-pass 7-bit fixed-point SSE2 bilinear downscale directly from DIB memory into out_snap,
// setting opaque alpha in-register without allocating any full-resolution intermediate buffer.
void DownscaleBilinearOpaqueSSE2(const uint32_t* src,
                                 int src_stride,
                                 int cw,
                                 int ch,
                                 uint32_t* dst,
                                 int nw,
                                 int nh) {
    std::vector<int> x0_lut(static_cast<size_t>(nw));
    std::vector<int> x1_lut(static_cast<size_t>(nw));
    std::vector<uint16_t> fx_lut(static_cast<size_t>(nw));

    const float sx_scale = static_cast<float>(cw) / static_cast<float>(nw);
    const float sy_scale = static_cast<float>(ch) / static_cast<float>(nh);
    for (int x = 0; x < nw; ++x) {
        const float sx = (static_cast<float>(x) + 0.5f) * sx_scale - 0.5f;
        const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, cw - 1);
        x0_lut[static_cast<size_t>(x)] = x0;
        x1_lut[static_cast<size_t>(x)] = std::min(cw - 1, x0 + 1);
        fx_lut[static_cast<size_t>(x)] = static_cast<uint16_t>(Clamp01(sx - static_cast<float>(x0)) * 128.0f + 0.5f);
    }

    const __m128i zero = _mm_setzero_si128();
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i c64 = _mm_set1_epi16(64);
    const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));

    for (int y = 0; y < nh; ++y) {
        const float sy = (static_cast<float>(y) + 0.5f) * sy_scale - 0.5f;
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, ch - 1);
        const int y1 = std::min(ch - 1, y0 + 1);
        const uint16_t fy = static_cast<uint16_t>(Clamp01(sy - static_cast<float>(y0)) * 128.0f + 0.5f);
        const __m128i vfy = _mm_set1_epi16(static_cast<short>(fy));
        const __m128i vify = _mm_sub_epi16(c128, vfy);

        const uint32_t* r0 = src + static_cast<size_t>(y0) * static_cast<size_t>(src_stride);
        const uint32_t* r1 = src + static_cast<size_t>(y1) * static_cast<size_t>(src_stride);
        uint32_t* dr = dst + static_cast<size_t>(y) * static_cast<size_t>(nw);

        int x = 0;
        for (; x + 1 < nw; x += 2) {
            const size_t ux = static_cast<size_t>(x);
            const int ax0 = x0_lut[ux];
            const int ax1 = x1_lut[ux];
            const int bx0 = x0_lut[ux + 1];
            const int bx1 = x1_lut[ux + 1];

            const __m128i p00 = _mm_unpacklo_epi8(
                _mm_set_epi32(0, 0, static_cast<int>(r0[bx0]), static_cast<int>(r0[ax0])), zero);
            const __m128i p10 = _mm_unpacklo_epi8(
                _mm_set_epi32(0, 0, static_cast<int>(r0[bx1]), static_cast<int>(r0[ax1])), zero);
            const __m128i p01 = _mm_unpacklo_epi8(
                _mm_set_epi32(0, 0, static_cast<int>(r1[bx0]), static_cast<int>(r1[ax0])), zero);
            const __m128i p11 = _mm_unpacklo_epi8(
                _mm_set_epi32(0, 0, static_cast<int>(r1[bx1]), static_cast<int>(r1[ax1])), zero);

            const short fa = static_cast<short>(fx_lut[ux]);
            const short fb = static_cast<short>(fx_lut[ux + 1]);
            const __m128i vfx = _mm_set_epi16(fb, fb, fb, fb, fa, fa, fa, fa);
            const __m128i vifx = _mm_sub_epi16(c128, vfx);

            const __m128i top = _mm_srli_epi16(
                _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(p00, vifx), _mm_mullo_epi16(p10, vfx)), c64), 7);
            const __m128i bot = _mm_srli_epi16(
                _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(p01, vifx), _mm_mullo_epi16(p11, vfx)), c64), 7);
            const __m128i res = _mm_srli_epi16(
                _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(top, vify), _mm_mullo_epi16(bot, vfy)), c64), 7);

            const __m128i packed = _mm_or_si128(_mm_packus_epi16(res, zero), alpha_mask);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(dr + x), packed);
        }
        for (; x < nw; ++x) {
            const size_t ux = static_cast<size_t>(x);
            const int x0 = x0_lut[ux];
            const int x1 = x1_lut[ux];
            const uint32_t fx = fx_lut[ux];
            const uint32_t ifx = 128u - fx;
            const uint32_t ify = 128u - fy;
            const uint32_t c00 = r0[x0], c10 = r0[x1], c01 = r1[x0], c11 = r1[x1];
            const uint32_t rb0 = (((c00 & 0x00FF00FFu) * ifx + (c10 & 0x00FF00FFu) * fx + 0x00400040u) >> 7) & 0x00FF00FFu;
            const uint32_t g0 = (((c00 & 0x0000FF00u) * ifx + (c10 & 0x0000FF00u) * fx + 0x00004000u) >> 7) & 0x0000FF00u;
            const uint32_t rb1 = (((c01 & 0x00FF00FFu) * ifx + (c11 & 0x00FF00FFu) * fx + 0x00400040u) >> 7) & 0x00FF00FFu;
            const uint32_t g1 = (((c01 & 0x0000FF00u) * ifx + (c11 & 0x0000FF00u) * fx + 0x00004000u) >> 7) & 0x0000FF00u;
            const uint32_t rb = ((rb0 * ify + rb1 * fy + 0x00400040u) >> 7) & 0x00FF00FFu;
            const uint32_t g = ((g0 * ify + g1 * fy + 0x00004000u) >> 7) & 0x0000FF00u;
            dr[x] = 0xFF000000u | rb | g;
        }
    }
}

bool ExtractCroppedSnapshot(const uint32_t* src_base,
                            int src_stride,
                            int cw,
                            int ch,
                            const RECT& screen_rect,
                            int max_long_edge,
                            DockWindowSnapshot& out_snap) {
    if (!HasNonBlackPixelsStrided(src_base, src_stride, cw, ch)) {
        out_snap = {};
        return false;
    }

    int nw = cw;
    int nh = ch;
    const int long_edge = std::max(cw, ch);
    const bool need_downscale = (long_edge > max_long_edge && max_long_edge >= 32);
    if (need_downscale) {
        const double scale = static_cast<double>(max_long_edge) / static_cast<double>(long_edge);
        nw = std::max(4, static_cast<int>(std::lround(cw * scale)));
        nh = std::max(4, static_cast<int>(std::lround(ch * scale)));
    }

    out_snap.width = nw;
    out_snap.height = nh;
    out_snap.screen_rect = screen_rect;
    out_snap.pixels.resize(static_cast<size_t>(nw) * static_cast<size_t>(nh));

    if (need_downscale) {
        DownscaleBilinearOpaqueSSE2(src_base, src_stride, cw, ch, out_snap.pixels.data(), nw, nh);
    } else {
        CopyOpaqueSSE2(src_base, src_stride, out_snap.pixels.data(), nw, nh);
    }
    return true;
}

double NowGenieMs() noexcept {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return freq.QuadPart > 0
        ? (static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
        : static_cast<double>(GetTickCount64());
}

// Queries the exact display refresh period (ms) for the monitor hosting `win_rect`, combining
// EnumDisplaySettingsW (per-monitor Hz) with DwmGetCompositionTimingInfo (sub-us fractional Hz).
double QueryMonitorFramePeriodMs(const RECT& win_rect) noexcept {
    double mon_hz = 0.0;
    HMONITOR hmon = MonitorFromRect(&win_rect, MONITOR_DEFAULTTONEAREST);
    if (hmon) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
                mon_hz = static_cast<double>(dm.dmDisplayFrequency);
            }
        }
    }

    double dwm_period_ms = 0.0;
    DWM_TIMING_INFO dti{};
    dti.cbSize = sizeof(dti);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &dti))) {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        if (freq.QuadPart > 0 && dti.qpcRefreshPeriod > 0) {
            dwm_period_ms = static_cast<double>(dti.qpcRefreshPeriod) * 1000.0 / static_cast<double>(freq.QuadPart);
        } else if (dti.rateRefresh.uiNumerator > 0 && dti.rateRefresh.uiDenominator > 0) {
            dwm_period_ms = 1000.0 * static_cast<double>(dti.rateRefresh.uiDenominator) /
                            static_cast<double>(dti.rateRefresh.uiNumerator);
        }
    }

    return ResolveGenieFramePeriodMs(mon_hz, dwm_period_ms);
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool IsTooltipWindowClass(std::wstring_view class_name) noexcept {
    return EqualsIgnoreCase(class_name, L"tooltips_class32");
}

bool IsTargetInModalMenuOrMoveSize(HWND hwnd) noexcept {
    DWORD target_pid = 0;
    const DWORD target_tid = GetWindowThreadProcessId(hwnd, &target_pid);
    if (target_tid != 0) {
        GUITHREADINFO gti{sizeof(gti)};
        if (GetGUIThreadInfo(target_tid, &gti) && IsGuiThreadInModalMenuOrMoveSize(gti.flags)) {
            return true;
        }
    }
    GUITHREADINFO fg_gti{sizeof(fg_gti)};
    if (GetGUIThreadInfo(0, &fg_gti) && IsGuiThreadInModalMenuOrMoveSize(fg_gti.flags) && target_pid != 0) {
        auto same_pid = [target_pid](HWND w) noexcept -> bool {
            if (!w || !IsWindow(w)) return false;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            return pid == target_pid;
        };
        if (fg_gti.hwndActive == hwnd || same_pid(fg_gti.hwndActive) || same_pid(fg_gti.hwndMenuOwner)) {
            return true;
        }
    }
    return false;
}

struct ScreenOcclusion {
    bool unobstructed = true;
    bool covered_by_menu = false;
};

ScreenOcclusion InspectWindowOcclusionOnScreen(HWND target, const RECT& ext, HWND ignore_above_hwnd) noexcept {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (ext.left < vx || ext.top < vy || ext.right > vx + vw || ext.bottom > vy + vh) {
        return {false, false};
    }

    const DWORD self_pid = GetCurrentProcessId();
    for (HWND w = GetWindow(target, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
        if (w == ignore_above_hwnd || !IsWindowVisible(w) || IsIconic(w)) continue;
        BOOL cloaked = FALSE;
        DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (cloaked) continue;

        DWORD wpid = 0;
        GetWindowThreadProcessId(w, &wpid);
        if (wpid == self_pid) continue;

        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (ex & WS_EX_LAYERED) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(w, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) {
                continue;
            }
        }

        RECT wr{};
        if (!GetWindowRect(w, &wr)) continue;
        RECT wext = wr;
        DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &wext, sizeof(wext));
        if (wext.right <= wext.left || wext.bottom <= wext.top) continue;

        RECT inter{};
        if (IntersectRect(&inter, &ext, &wext)) {
            if ((inter.right - inter.left) > 12 && (inter.bottom - inter.top) > 12) {
                wchar_t cls[64]{};
                const int cls_len = GetClassNameW(w, cls, ARRAYSIZE(cls));
                if (cls_len > 0) {
                    const std::wstring_view cls_view(cls, static_cast<size_t>(cls_len));
                    if (IsPopupMenuWindowClass(cls_view)) {
                        return {false, true};
                    }
                    if (IsTooltipWindowClass(cls_view)) {
                        continue;
                    }
                }
                return {false, false};
            }
        }
    }
    return {true, false};
}

} // namespace

bool IsGuiThreadInModalMenuOrMoveSize(DWORD gui_flags) noexcept {
    constexpr DWORD kModalFlags =
        GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
    return (gui_flags & kModalFlags) != 0;
}

bool IsPopupMenuWindowClass(std::wstring_view class_name) noexcept {
    return EqualsIgnoreCase(class_name, L"#32768") ||
           EqualsIgnoreCase(class_name, L"DropDown");
}

double ResolveGenieFramePeriodMs(double mon_hz, double dwm_period_ms) noexcept {
    constexpr double kDefaultHz = 60.0;
    const bool mon_valid = std::isfinite(mon_hz) && mon_hz >= kGenieMinRefreshHz && mon_hz <= 1000.0;
    const double raw_mon_hz = mon_valid ? mon_hz : 0.0;
    const double clamped_mon_hz = mon_valid ? std::clamp(mon_hz, kGenieMinRefreshHz, kGenieMaxRefreshHz) : 0.0;

    if (std::isfinite(dwm_period_ms) && dwm_period_ms >= 1.5 && dwm_period_ms <= 34.0) {
        const double dwm_hz = 1000.0 / dwm_period_ms;
        // Tolerate fractional crystals (e.g. 59.94 vs 59/60, 479.52 vs 480) while preserving
        // per-monitor Hz on mixed-refresh multi-monitor setups (e.g. 60Hz primary + 240/360/480Hz secondary)
        // and distinguishing 48Hz vs 50Hz power-saving panels.
        const double match_tol_hz = std::max(1.5, raw_mon_hz * 0.015);
        if (raw_mon_hz <= 0.0 || std::fabs(dwm_hz - raw_mon_hz) <= match_tol_hz) {
            return std::clamp(dwm_period_ms, kGenieMinFramePeriodMs, kGenieMaxFramePeriodMs);
        }
    }

    const double target_hz = (clamped_mon_hz > 0.0) ? clamped_mon_hz : kDefaultHz;
    return 1000.0 / target_hz;
}

double AdvanceGenieNextTickMs(double prev_target_ms, double present_done_ms, double period_ms) noexcept {
    const double p = std::clamp(
        (std::isfinite(period_ms) && period_ms > 0.0) ? period_ms : (1000.0 / 60.0),
        kGenieMinFramePeriodMs, kGenieMaxFramePeriodMs);
    const double phase_next = prev_target_ms + p;
    // Anchor to post-Present `present_done_ms + p` whenever a cold GPU Present hiccup or OS wake
    // stall leaves less than half a frame period before the next beat so two frames never collide
    // back-to-back inside the same scanout interval (dbl = 0 even on cold start).
    if (!std::isfinite(phase_next) || phase_next < present_done_ms + p * 0.5) {
        return present_done_ms + p;
    }
    return phase_next;
}

bool CaptureWindowSnapshotForDock(HWND hwnd,
                                  DockWindowSnapshot& out_snap,
                                  int max_long_edge,
                                  WindowCaptureMode mode,
                                  HWND ignore_above_hwnd) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd)) return false;

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    RECT ext = wr;
    DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext));

    const int full_w = static_cast<int>(wr.right - wr.left);
    const int full_h = static_cast<int>(wr.bottom - wr.top);
    const int vis_w = static_cast<int>(ext.right - ext.left);
    const int vis_h = static_cast<int>(ext.bottom - ext.top);
    if (full_w < 8 || full_h < 8 || vis_w < 8 || vis_h < 8) return false;
    if (full_w > 8192 || full_h > 8192) return false;

    if (IsTargetInModalMenuOrMoveSize(hwnd)) {
        return false;
    }

    const ScreenOcclusion occ = InspectWindowOcclusionOnScreen(hwnd, ext, ignore_above_hwnd);
    if (occ.covered_by_menu) {
        return false;
    }
    if (mode == WindowCaptureMode::PassiveScreenOnly && !occ.unobstructed) {
        return false;
    }

    auto capture_passive_screen = [&]() -> bool {
        HDC scr_dc = GetDC(nullptr);
        if (!scr_dc) return false;
        HDC mem_dc = CreateCompatibleDC(scr_dc);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), vis_w, -vis_h, 1, 32, BI_RGB};
        void* bits = nullptr;
        HBITMAP dib = mem_dc ? CreateDIBSection(mem_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (!dib || !bits) {
            if (dib) DeleteObject(dib);
            if (mem_dc) DeleteDC(mem_dc);
            ReleaseDC(nullptr, scr_dc);
            return false;
        }
        HGDIOBJ old_obj = SelectObject(mem_dc, dib);
        const BOOL ok = BitBlt(mem_dc, 0, 0, vis_w, vis_h, scr_dc, ext.left, ext.top, SRCCOPY);
        bool valid = false;
        if (ok) {
            valid = ExtractCroppedSnapshot(static_cast<const uint32_t*>(bits), vis_w, vis_w, vis_h,
                                           ext, max_long_edge, out_snap);
        }
        SelectObject(mem_dc, old_obj);
        DeleteObject(dib);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, scr_dc);
        return valid;
    };

    if (occ.unobstructed && capture_passive_screen()) {
        return true;
    }
    if (mode == WindowCaptureMode::PassiveScreenOnly) {
        return false;
    }

    // Never send synchronous WM_PRINT / PrintWindow to an unresponsive window (prevents UI deadlock).
    if (IsHungAppWindow(hwnd)) {
        return false;
    }
    const DWORD target_tid = GetWindowThreadProcessId(hwnd, nullptr);
    if (target_tid != 0 && target_tid != GetCurrentThreadId()) {
        DWORD_PTR probe_res = 0;
        if (SendMessageTimeoutW(hwnd, WM_NULL, 0, 0,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &probe_res) == 0) {
            return false;
        }
        if (IsTargetInModalMenuOrMoveSize(hwnd)) {
            return false;
        }
    }

    // Fallback when target is occluded behind another window (only during explicit minimize requests).
    HDC scr_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(scr_dc);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), full_w, -full_h, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP dib = mem_dc ? CreateDIBSection(mem_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        if (mem_dc) DeleteDC(mem_dc);
        if (scr_dc) ReleaseDC(nullptr, scr_dc);
        return false;
    }

    HGDIOBJ old_obj = SelectObject(mem_dc, dib);
    constexpr UINT kPwRenderFullContent = 0x00000002u;
    const BOOL ok = PrintWindow(hwnd, mem_dc, kPwRenderFullContent);

    bool valid = false;
    if (ok) {
        const int off_x = std::clamp(static_cast<int>(ext.left - wr.left), 0, full_w - 1);
        const int off_y = std::clamp(static_cast<int>(ext.top - wr.top), 0, full_h - 1);
        const int cw = std::min(vis_w, full_w - off_x);
        const int ch = std::min(vis_h, full_h - off_y);
        if (cw >= 8 && ch >= 8) {
            const uint32_t* crop_base = static_cast<const uint32_t*>(bits) +
                                        static_cast<size_t>(off_y) * static_cast<size_t>(full_w) +
                                        static_cast<size_t>(off_x);
            valid = ExtractCroppedSnapshot(crop_base, full_w, cw, ch, ext, max_long_edge, out_snap);
        }
    }

    SelectObject(mem_dc, old_obj);
    DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, scr_dc);
    return valid;
}

struct DockGenieAnimator::Impl {
    HINSTANCE hinst = nullptr;
    HWND overlay_hwnd = nullptr;

    ComPtr<ID3D11Device> d3d_dev;
    ComPtr<ID3D11DeviceContext> d3d_ctx;
    ComPtr<IDXGIDevice3> dxgi_dev3;
    ComPtr<IDXGIFactory2> dxgi_fac;
    ComPtr<IDCompositionDevice> dcomp_dev;
    ComPtr<IDCompositionTarget> dcomp_target;
    ComPtr<IDCompositionVisual> dcomp_visual;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> rast;
    ComPtr<ID3D11Buffer> ib;
    UINT index_count = 0;

    // Transient per-animation GPU buffers (freed + Flushed + DXGI-Trimmed immediately on finish).
    ComPtr<IDXGISwapChain1> swap_chain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> snap_srv;
    int swap_w = 0;
    int swap_h = 0;
    int snap_w = 0;
    int snap_h = 0;

    // Dedicated QPC high-resolution paced animation thread (zero CPU when idle; isolates Genie
    // from host UI bursts and DwmFlush IPC jitter).
    std::thread worker_thread;
    HANDLE wake_event = nullptr;
    HANDLE idle_event = nullptr;
    HANDLE cancel_event = nullptr;
    HANDLE pace_timer = nullptr;
    std::atomic<bool> worker_stop{false};
    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> worker_finished{false};
    std::atomic<uint32_t> anim_generation{0};

    mutable std::mutex telemetry_mu;
    DockGenieTelemetry last_telemetry;

    bool active = false;
    bool reverse = false;
    bool settling_restore = false;
    bool watchdog_armed = false;
    bool settle_timer_armed = false;
    double settle_start_ms = 0.0;
    bool os_anim_suppressed = false;
    BOOL saved_os_min_anim = FALSE;
    DockMinimizeEffect style = DockMinimizeEffect::Genie;
    uint8_t dock_edge = 0;
    RECT canvas_rect{};
    RECT win_rect{};
    RECT dock_rect{};
    double start_ms = 0.0;
    double duration_ms = 420.0;
    double frame_period_ms = 1000.0 / 60.0;
    double test_frame_period_override_ms = 0.0;
    float corner_px = 8.0f;
    std::function<void()> on_complete;

    static constexpr double kRestoreSettleMs = 120.0;
    static constexpr UINT kMsgGenieWorkerDone = WM_APP + 0x51;
    static constexpr UINT_PTR kTimerGenieWatchdog = 0x5D77;
    static constexpr UINT_PTR kTimerRestoreSettle = 0x5D78;

    static LRESULT CALLBACK OverlayWndProc(HWND h, UINT m, WPARAM w, LPARAM l) noexcept {
        if (m == WM_NCCREATE) {
            auto* cs = reinterpret_cast<const CREATESTRUCTW*>(l);
            if (cs && cs->lpCreateParams) {
                SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            }
            return DefWindowProcW(h, m, w, l);
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == kMsgGenieWorkerDone) {
            if (self && static_cast<uint32_t>(w) == self->anim_generation.load(std::memory_order_acquire)) {
                self->FinishAnimationOnUiThread(NowGenieMs());
            }
            return 0;
        }
        if (m == WM_TIMER && w == kTimerRestoreSettle) {
            if (self) {
                self->CompleteRestoreSettle();
            } else {
                KillTimer(h, kTimerRestoreSettle);
                ShowWindow(h, SW_HIDE);
            }
            return 0;
        }
        if (m == WM_TIMER && w == kTimerGenieWatchdog) {
            if (self) {
                self->ForceCompleteAnim();
            } else {
                KillTimer(h, kTimerGenieWatchdog);
                ShowWindow(h, SW_HIDE);
            }
            return 0;
        }
        if (m == WM_NCHITTEST) return HTTRANSPARENT;
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(h, m, w, l);
    }

    // Temporarily suppresses Windows' built-in DWM minimize/restore fly-in transition ONLY during
    // our Genie restore handoff (in-memory only, never persisted to registry), and always
    // restores the user's original ANIMATIONINFO setting immediately after handoff/cancel/shutdown.
    void SuppressOsMinAnimate() noexcept {
        if (os_anim_suppressed) return;
        ANIMATIONINFO ai{sizeof(ai)};
        if (SystemParametersInfoW(SPI_GETANIMATION, sizeof(ai), &ai, 0) && ai.iMinAnimate) {
            saved_os_min_anim = ai.iMinAnimate;
            ai.iMinAnimate = FALSE;
            if (SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0)) {
                os_anim_suppressed = true;
            }
        }
    }

    void RestoreOsMinAnimate() noexcept {
        if (!os_anim_suppressed) return;
        ANIMATIONINFO ai{sizeof(ai)};
        ai.iMinAnimate = saved_os_min_anim;
        SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0);
        os_anim_suppressed = false;
    }

    void DisarmTimers() noexcept {
        if (overlay_hwnd && IsWindow(overlay_hwnd)) {
            if (watchdog_armed) KillTimer(overlay_hwnd, kTimerGenieWatchdog);
            if (settle_timer_armed) KillTimer(overlay_hwnd, kTimerRestoreSettle);
        }
        watchdog_armed = false;
        settle_timer_armed = false;
    }

    void WaitUntilMs(double target_ms, double period_ms) noexcept {
        const double wake_eps_ms = std::min(0.25, std::max(0.08, period_ms * 0.06));
        for (;;) {
            const double wait_ms = target_ms - NowGenieMs();
            if (wait_ms <= wake_eps_ms) return;
            if (cancel_requested.load(std::memory_order_acquire) ||
                worker_stop.load(std::memory_order_acquire)) {
                return;
            }
            if (pace_timer) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(wait_ms * 10000.0);
                if (SetWaitableTimerEx(pace_timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                    HANDLE waits[2] = {cancel_event, pace_timer};
                    const DWORD res = WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(wait_ms + 32.0));
                    if (res == WAIT_OBJECT_0) return;
                    continue;
                }
            }
            if (WaitForSingleObject(cancel_event, static_cast<DWORD>(std::max(1.0, std::floor(wait_ms)))) == WAIT_OBJECT_0) {
                return;
            }
        }
    }

    bool EnsureWorkerStarted() {
        if (worker_thread.joinable()) return true;
        worker_stop.store(false, std::memory_order_release);
        cancel_requested.store(false, std::memory_order_release);
        worker_finished.store(false, std::memory_order_release);
        wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        idle_event = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        cancel_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        pace_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!pace_timer) {
            pace_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }
        if (!wake_event || !idle_event || !cancel_event) {
            if (wake_event) { CloseHandle(wake_event); wake_event = nullptr; }
            if (idle_event) { CloseHandle(idle_event); idle_event = nullptr; }
            if (cancel_event) { CloseHandle(cancel_event); cancel_event = nullptr; }
            if (pace_timer) { CloseHandle(pace_timer); pace_timer = nullptr; }
            return false;
        }
        worker_thread = std::thread([this]() { WorkerMain(); });
        return true;
    }

    void StopWorkerJobAndWait() noexcept {
        cancel_requested.store(true, std::memory_order_release);
        if (cancel_event) SetEvent(cancel_event);
        if (idle_event) {
            WaitForSingleObject(idle_event, INFINITE);
        }
    }

    void ShutdownWorker() noexcept {
        if (worker_thread.joinable()) {
            cancel_requested.store(true, std::memory_order_release);
            worker_stop.store(true, std::memory_order_release);
            if (cancel_event) SetEvent(cancel_event);
            if (wake_event) SetEvent(wake_event);
            worker_thread.join();
        }
        if (pace_timer) { CloseHandle(pace_timer); pace_timer = nullptr; }
        if (cancel_event) { CloseHandle(cancel_event); cancel_event = nullptr; }
        if (idle_event) { CloseHandle(idle_event); idle_event = nullptr; }
        if (wake_event) { CloseHandle(wake_event); wake_event = nullptr; }
    }

    void WorkerMain() noexcept {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        while (!worker_stop.load(std::memory_order_acquire)) {
            WaitForSingleObject(wake_event, INFINITE);
            if (worker_stop.load(std::memory_order_acquire)) {
                SetEvent(idle_event);
                break;
            }

            const uint32_t my_gen = anim_generation.load(std::memory_order_acquire);
            const double period = std::clamp(frame_period_ms, kGenieMinFramePeriodMs, kGenieMaxFramePeriodMs);
            double next_tick_ms = start_ms + period;

            while (!cancel_requested.load(std::memory_order_acquire) &&
                   !worker_stop.load(std::memory_order_acquire)) {
                WaitUntilMs(next_tick_ms, period);
                if (cancel_requested.load(std::memory_order_acquire) ||
                    worker_stop.load(std::memory_order_acquire)) {
                    break;
                }

                const double t0 = NowGenieMs();
                const float norm_t = Clamp01(static_cast<float>((t0 - start_ms) / duration_ms));
                const float raw_t = reverse ? Clamp01(0.02f + 0.98f * norm_t) : norm_t;
                const float p = reverse ? (1.0f - raw_t) : raw_t;

                DrawMeshToRtv(rtv.Get(), swap_w, swap_h, canvas_rect, win_rect, dock_rect,
                              snap_srv.Get(), snap_w, snap_h, p, style, dock_edge, corner_px);
                if (swap_chain) {
                    swap_chain->Present(0, 0);
                }
                const double t1 = NowGenieMs();
                next_tick_ms = AdvanceGenieNextTickMs(next_tick_ms, t1, period);

                {
                    std::lock_guard<std::mutex> lk(telemetry_mu);
                    last_telemetry.present_timestamps_ms.push_back(t1);
                    last_telemetry.draw_present_ms.push_back(t1 - t0);
                    last_telemetry.anim_duration_ms = t1 - start_ms;
                }

                if (norm_t >= 1.0f) {
                    worker_finished.store(true, std::memory_order_release);
                    if (overlay_hwnd && IsWindow(overlay_hwnd)) {
                        PostMessageW(overlay_hwnd, kMsgGenieWorkerDone, static_cast<WPARAM>(my_gen), 0);
                    }
                    break;
                }
            }
            SetEvent(idle_event);
        }
    }

    ~Impl() { Shutdown(); }

    void ReleaseTransient() noexcept {
        StopWorkerJobAndWait();
        DisarmTimers();
        if (dcomp_visual) {
            dcomp_visual->SetContent(nullptr);
            D2D_MATRIX_3X2_F ident{};
            ident._11 = 1.0f;
            ident._22 = 1.0f;
            dcomp_visual->SetTransform(ident);
            if (dcomp_dev) dcomp_dev->Commit();
        }
        // Unbind all pipeline references (especially the swapchain backbuffer RTV!) BEFORE resetting
        // COM pointers, then Flush + DXGI Trim so transient GPU surfaces are reclaimed immediately.
        if (d3d_ctx) {
            d3d_ctx->ClearState();
            d3d_ctx->Flush();
        }
        rtv.Reset();
        swap_chain.Reset();
        snap_srv.Reset();
        swap_w = 0;
        swap_h = 0;
        snap_w = 0;
        snap_h = 0;
        if (d3d_ctx) {
            d3d_ctx->Flush();
        }
        if (dxgi_dev3) {
            dxgi_dev3->Trim();
        }
        if (overlay_hwnd && IsWindow(overlay_hwnd)) {
            ShowWindow(overlay_hwnd, SW_HIDE);
        }
    }

    void CompleteRestoreSettle() noexcept {
        if (!settling_restore) return;
        active = false;
        settling_restore = false;
        ReleaseTransient();
        RestoreOsMinAnimate();
    }

    void FinishAnimationOnUiThread(double now_ms) noexcept {
        if (!active || settling_restore) return;
        StopWorkerJobAndWait();
        worker_finished.store(false, std::memory_order_release);

        auto done = std::move(on_complete);
        if (reverse) {
            // Suppress OS restore fly-in strictly during the restore invocation and immediately
            // restore SPI_SETANIMATION afterward so the global OS setting can never leak.
            SuppressOsMinAnimate();
            if (done) done();
            RestoreOsMinAnimate();
            if (overlay_hwnd && IsWindow(overlay_hwnd)) {
                SetWindowPos(overlay_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                if (watchdog_armed) {
                    KillTimer(overlay_hwnd, kTimerGenieWatchdog);
                    watchdog_armed = false;
                }
                settle_timer_armed = (SetTimer(overlay_hwnd, kTimerRestoreSettle,
                                               static_cast<UINT>(kRestoreSettleMs), nullptr) != 0);
            }
            settling_restore = true;
            settle_start_ms = now_ms;
            return;
        }

        active = false;
        ReleaseTransient();
        RestoreOsMinAnimate();
        if (done) done();
    }

    void ForceCompleteAnim() noexcept {
        StopWorkerJobAndWait();
        worker_finished.store(false, std::memory_order_release);
        if (!active) {
            ReleaseTransient();
            RestoreOsMinAnimate();
            return;
        }
        auto done_cb = std::move(on_complete);
        active = false;
        settling_restore = false;
        ReleaseTransient();
        RestoreOsMinAnimate();
        if (done_cb) done_cb();
    }

    bool InitD3D() {
        if (d3d_dev) return true;

        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                   nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
        }
        if (FAILED(hr) || !d3d_dev || !d3d_ctx) return false;

        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(d3d_ctx.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }

        ComPtr<IDXGIDevice> dxgi_dev;
        if (SUCCEEDED(d3d_dev.As(&dxgi_dev)) && dxgi_dev) {
            dxgi_dev.As(&dxgi_dev3);
            ComPtr<IDXGIAdapter> ad;
            if (SUCCEEDED(dxgi_dev->GetAdapter(&ad)) && ad) {
                ad->GetParent(IID_PPV_ARGS(&dxgi_fac));
            }
            DCompositionCreateDevice(dxgi_dev.Get(), IID_PPV_ARGS(&dcomp_dev));
        }
        if (!dxgi_fac) return false;

        if (FAILED(d3d_dev->CreateVertexShader(g_dock_genie_vs, sizeof(g_dock_genie_vs), nullptr, &vs)) ||
            FAILED(d3d_dev->CreatePixelShader(g_dock_genie_ps, sizeof(g_dock_genie_ps), nullptr, &ps)) ||
            !vs || !ps) {
            return false;
        }

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(GenieShaderParams);
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(d3d_dev->CreateBuffer(&cbd, nullptr, &cb)) || !cb) {
            return false;
        }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = 8;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        d3d_dev->CreateSamplerState(&sd, &sampler);

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        d3d_dev->CreateBlendState(&bd, &blend);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        d3d_dev->CreateRasterizerState(&rd, &rast);

        std::vector<uint16_t> indices;
        indices.reserve(static_cast<size_t>(kMeshRows * kMeshCols * 6));
        for (int r = 0; r < kMeshRows; ++r) {
            for (int c = 0; c < kMeshCols; ++c) {
                const uint16_t i0 = static_cast<uint16_t>(r * (kMeshCols + 1) + c);
                const uint16_t i1 = static_cast<uint16_t>(i0 + 1);
                const uint16_t i2 = static_cast<uint16_t>(i0 + (kMeshCols + 1));
                const uint16_t i3 = static_cast<uint16_t>(i2 + 1);
                indices.push_back(i0); indices.push_back(i1); indices.push_back(i2);
                indices.push_back(i1); indices.push_back(i3); indices.push_back(i2);
            }
        }
        index_count = static_cast<UINT>(indices.size());
        D3D11_BUFFER_DESC ibd{};
        ibd.ByteWidth = index_count * sizeof(uint16_t);
        ibd.Usage = D3D11_USAGE_IMMUTABLE;
        ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        const D3D11_SUBRESOURCE_DATA isd{indices.data(), 0, 0};
        d3d_dev->CreateBuffer(&ibd, &isd, &ib);

        return ib != nullptr;
    }

    bool InitOverlayWindow(HINSTANCE hi) {
        hinst = hi;
        if (!InitD3D() || !dcomp_dev) return false;
        if (overlay_hwnd && IsWindow(overlay_hwnd)) return true;

        constexpr const wchar_t* kCls = L"PulseDockGenieOverlay";
        WNDCLASSEXW wc{sizeof(wc)};
        if (!GetClassInfoExW(hinst, kCls, &wc)) {
            wc = {sizeof(wc)};
            wc.lpfnWndProc = &Impl::OverlayWndProc;
            wc.hInstance = hinst;
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
        }

        overlay_hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
            kCls, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, hinst, this);
        if (!overlay_hwnd) return false;

        if (FAILED(dcomp_dev->CreateTargetForHwnd(overlay_hwnd, TRUE, &dcomp_target)) ||
            FAILED(dcomp_dev->CreateVisual(&dcomp_visual))) {
            return false;
        }
        dcomp_target->SetRoot(dcomp_visual.Get());
        dcomp_dev->Commit();
        return true;
    }

    ComPtr<ID3D11ShaderResourceView> UploadSnapshotTexture(const DockWindowSnapshot& snap) {
        if (!d3d_dev || !snap.Valid()) return {};
        // Full mip chain keeps minified icon frames crisp without shimmer/aliasing.
        if (d3d_ctx) {
            D3D11_TEXTURE2D_DESC md{};
            md.Width = static_cast<UINT>(snap.width);
            md.Height = static_cast<UINT>(snap.height);
            md.MipLevels = 0;
            md.ArraySize = 1;
            md.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            md.SampleDesc.Count = 1;
            md.Usage = D3D11_USAGE_DEFAULT;
            md.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            md.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
            ComPtr<ID3D11Texture2D> mtex;
            ComPtr<ID3D11ShaderResourceView> msrv;
            if (SUCCEEDED(d3d_dev->CreateTexture2D(&md, nullptr, &mtex)) && mtex &&
                SUCCEEDED(d3d_dev->CreateShaderResourceView(mtex.Get(), nullptr, &msrv)) && msrv) {
                d3d_ctx->UpdateSubresource(mtex.Get(), 0, nullptr, snap.pixels.data(),
                                           static_cast<UINT>(snap.width * 4), 0);
                d3d_ctx->GenerateMips(msrv.Get());
                return msrv;
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(snap.width);
        td.Height = static_cast<UINT>(snap.height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA sd{snap.pixels.data(), static_cast<UINT>(snap.width * 4), 0};
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(d3d_dev->CreateTexture2D(&td, &sd, &tex)) || !tex) return {};
        ComPtr<ID3D11ShaderResourceView> srv;
        d3d_dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
        return srv;
    }

    void DrawMeshToRtv(ID3D11RenderTargetView* target_rtv,
                       int rt_w,
                       int rt_h,
                       const RECT& c_rect,
                       const RECT& w_rect,
                       const RECT& d_rect,
                       ID3D11ShaderResourceView* srv,
                       int tex_w,
                       int tex_h,
                       float progress,
                       DockMinimizeEffect st,
                       uint8_t edge,
                       float win_corner_px) {
        if (!d3d_ctx || !target_rtv || !srv || !cb) return;

        const float cw = static_cast<float>(std::max(1L, c_rect.right - c_rect.left));
        const float ch = static_cast<float>(std::max(1L, c_rect.bottom - c_rect.top));
        const float x0 = static_cast<float>(w_rect.left - c_rect.left);
        const float y0 = static_cast<float>(w_rect.top - c_rect.top);
        const float x1 = static_cast<float>(w_rect.right - c_rect.left);
        const float y1 = static_cast<float>(w_rect.bottom - c_rect.top);
        const float tw = static_cast<float>(std::max(1, tex_w));
        const float th = static_cast<float>(std::max(1, tex_h));

        GenieShaderParams gp{};
        gp.win_rect[0] = x0;
        gp.win_rect[1] = y0;
        gp.win_rect[2] = x1;
        gp.win_rect[3] = y1;
        gp.dock_rect[0] = static_cast<float>(d_rect.left - c_rect.left);
        gp.dock_rect[1] = static_cast<float>(d_rect.top - c_rect.top);
        gp.dock_rect[2] = static_cast<float>(d_rect.right - c_rect.left);
        gp.dock_rect[3] = static_cast<float>(d_rect.bottom - c_rect.top);
        gp.canvas_tex[0] = 1.0f / cw;
        gp.canvas_tex[1] = 1.0f / ch;
        gp.canvas_tex[2] = tw;
        gp.canvas_tex[3] = th;
        gp.anim_params[0] = Clamp01(progress);
        gp.anim_params[1] = std::max(0.5f, (win_corner_px / std::max(16.0f, x1 - x0)) * tw);
        gp.anim_params[2] = (st == DockMinimizeEffect::Scale) ? 1.0f : 0.0f;
        gp.anim_params[3] = static_cast<float>(edge);

        d3d_ctx->UpdateSubresource(cb.Get(), 0, nullptr, &gp, 0, 0);

        constexpr float kClear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        d3d_ctx->OMSetRenderTargets(1, &target_rtv, nullptr);
        d3d_ctx->ClearRenderTargetView(target_rtv, kClear);

        const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(rt_w), static_cast<float>(rt_h), 0.0f, 1.0f};
        d3d_ctx->RSSetViewports(1, &vp);
        d3d_ctx->RSSetState(rast.Get());
        d3d_ctx->OMSetBlendState(blend.Get(), nullptr, 0xFFFFFFFFu);

        d3d_ctx->IASetInputLayout(nullptr);
        d3d_ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        d3d_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        ID3D11Buffer* cb_raw = cb.Get();
        d3d_ctx->VSSetShader(vs.Get(), nullptr, 0);
        d3d_ctx->VSSetConstantBuffers(0, 1, &cb_raw);
        d3d_ctx->PSSetShader(ps.Get(), nullptr, 0);
        d3d_ctx->PSSetConstantBuffers(0, 1, &cb_raw);
        d3d_ctx->PSSetShaderResources(0, 1, &srv);
        ID3D11SamplerState* samp_raw = sampler.Get();
        d3d_ctx->PSSetSamplers(0, 1, &samp_raw);

        d3d_ctx->DrawIndexed(index_count, 0, 0);

        ID3D11ShaderResourceView* null_srv = nullptr;
        d3d_ctx->PSSetShaderResources(0, 1, &null_srv);
        ID3D11RenderTargetView* null_rtv = nullptr;
        d3d_ctx->OMSetRenderTargets(1, &null_rtv, nullptr);
    }

    bool StartAnim(const DockWindowSnapshot& snap,
                   RECT w_rect,
                   RECT d_rect,
                   bool rev,
                   DockMinimizeEffect st,
                   std::function<void()> cb_done,
                   uint8_t edge = 0) {
        if (st == DockMinimizeEffect::Off || !overlay_hwnd || !dcomp_dev || !dcomp_visual || !dxgi_fac || !snap.Valid()) {
            return false;
        }

        if (active) {
            ForceCompleteAnim();
        }
        if (!EnsureWorkerStarted()) {
            return false;
        }
        StopWorkerJobAndWait();

        UnionRect(&canvas_rect, &w_rect, &d_rect);
        InflateRect(&canvas_rect, 6, 6);
        const int cw = std::clamp<int>(canvas_rect.right - canvas_rect.left, 16, 4096);
        const int ch = std::clamp<int>(canvas_rect.bottom - canvas_rect.top, 16, 2400);
        canvas_rect.right = canvas_rect.left + cw;
        canvas_rect.bottom = canvas_rect.top + ch;

        // Cap transient swapchain long edge to 1920 px and scale via DComp visual transform.
        constexpr int kMaxSwapEdge = 1920;
        int sw = cw;
        int sh = ch;
        const int long_edge = std::max(cw, ch);
        if (long_edge > kMaxSwapEdge) {
            const double sc = static_cast<double>(kMaxSwapEdge) / static_cast<double>(long_edge);
            sw = std::max(16, static_cast<int>(std::lround(cw * sc)));
            sh = std::max(16, static_cast<int>(std::lround(ch * sc)));
        }

        snap_srv = UploadSnapshotTexture(snap);
        if (!snap_srv) return false;

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = static_cast<UINT>(sw);
        scd.Height = static_cast<UINT>(sh);
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        // Triple-buffered FLIP_DISCARD mailbox: 1 buffer on-screen in DWM, 1 queued for next scanout,
        // and 1 always free so Present(0, 0) never blocks on DWM VBlank phase jitter (~0 MB idle VRAM).
        scd.BufferCount = 3;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        scd.Scaling = DXGI_SCALING_STRETCH;

        if (FAILED(dxgi_fac->CreateSwapChainForComposition(d3d_dev.Get(), &scd, nullptr, &swap_chain)) || !swap_chain) {
            ReleaseTransient();
            return false;
        }

        ComPtr<ID3D11Texture2D> back_buf;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buf))) && back_buf) {
            d3d_dev->CreateRenderTargetView(back_buf.Get(), nullptr, &rtv);
        }
        if (!rtv) {
            ReleaseTransient();
            return false;
        }

        swap_w = sw;
        swap_h = sh;
        snap_w = snap.width;
        snap_h = snap.height;
        win_rect = w_rect;
        dock_rect = d_rect;
        reverse = rev;
        settling_restore = false;
        settle_start_ms = 0.0;
        style = st;
        dock_edge = edge;
        corner_px = 8.0f * static_cast<float>(std::max(96u, GetDpiForSystem())) / 96.0f;
        duration_ms = (st == DockMinimizeEffect::Genie) ? 470.0 : 340.0;
        frame_period_ms = (test_frame_period_override_ms > 0.0)
            ? std::clamp(test_frame_period_override_ms, kGenieMinFramePeriodMs, kGenieMaxFramePeriodMs)
            : QueryMonitorFramePeriodMs(w_rect);
        on_complete = std::move(cb_done);
        active = true;

        // Draw & Present Frame 0 BEFORE committing DComp + showing overlay so the very first
        // composited frame already carries the crisp window (zero blank flash on hide handoff).
        const float p0 = reverse ? 0.98f : 0.0f;
        const double f0_t0 = NowGenieMs();
        DrawMeshToRtv(rtv.Get(), swap_w, swap_h, canvas_rect, win_rect, dock_rect,
                      snap_srv.Get(), snap_w, snap_h, p0, style, dock_edge, corner_px);
        swap_chain->Present(0, 0);
        const double f0_t1 = NowGenieMs();

        dcomp_visual->SetContent(swap_chain.Get());
        D2D_MATRIX_3X2_F scale_mat{};
        scale_mat._11 = static_cast<float>(cw) / static_cast<float>(sw);
        scale_mat._22 = static_cast<float>(ch) / static_cast<float>(sh);
        dcomp_visual->SetTransform(scale_mat);
        dcomp_visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        dcomp_dev->Commit();

        SetWindowPos(overlay_hwnd, HWND_TOPMOST, canvas_rect.left, canvas_rect.top, cw, ch,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);

        // Anchor animation start clock right after Frame 0 presentation so Frame 1 begins smoothly.
        start_ms = f0_t1;
        {
            const size_t est_frames = static_cast<size_t>(
                std::ceil(duration_ms / std::max(kGenieMinFramePeriodMs, frame_period_ms))) + 8u;
            std::lock_guard<std::mutex> lk(telemetry_mu);
            last_telemetry.present_timestamps_ms.clear();
            last_telemetry.draw_present_ms.clear();
            last_telemetry.present_timestamps_ms.reserve(est_frames);
            last_telemetry.draw_present_ms.reserve(est_frames);
            last_telemetry.present_timestamps_ms.push_back(f0_t1);
            last_telemetry.draw_present_ms.push_back(f0_t1 - f0_t0);
            last_telemetry.anim_duration_ms = 0.0;
            last_telemetry.frame_period_ms = frame_period_ms;
        }

        // Safety-only watchdog (fires only if worker/OS somehow stalls well past duration_ms).
        // Never fires during normal playback -> zero dual-clock collision with VSync thread.
        const UINT safety_ms = static_cast<UINT>(duration_ms + 450.0);
        watchdog_armed = (SetTimer(overlay_hwnd, kTimerGenieWatchdog, safety_ms, nullptr) != 0);

        anim_generation.fetch_add(1, std::memory_order_acq_rel);
        cancel_requested.store(false, std::memory_order_release);
        worker_finished.store(false, std::memory_order_release);
        if (cancel_event) ResetEvent(cancel_event);
        ResetEvent(idle_event);
        SetEvent(wake_event);
        return true;
    }

    bool TickAnim(double now_ms) {
        if (!active) return false;
        const double mono_now = NowGenieMs();
        if (now_ms < start_ms || std::fabs(now_ms - mono_now) > 5000.0) {
            now_ms = mono_now;
        }
        if (settling_restore) {
            if ((now_ms - settle_start_ms) >= kRestoreSettleMs) {
                CompleteRestoreSettle();
                return false;
            }
            return true;
        }
        if (worker_finished.load(std::memory_order_acquire)) {
            FinishAnimationOnUiThread(now_ms);
            return active;
        }
        return true;
    }

    void Shutdown() noexcept {
        active = false;
        settling_restore = false;
        on_complete = nullptr;
        ShutdownWorker();
        ReleaseTransient();
        RestoreOsMinAnimate();
        dcomp_visual.Reset();
        dcomp_target.Reset();
        dcomp_dev.Reset();
        if (overlay_hwnd && IsWindow(overlay_hwnd)) {
            SetWindowLongPtrW(overlay_hwnd, GWLP_USERDATA, 0);
            DestroyWindow(overlay_hwnd);
            overlay_hwnd = nullptr;
        }
        ib.Reset();
        rast.Reset();
        blend.Reset();
        sampler.Reset();
        cb.Reset();
        ps.Reset();
        vs.Reset();
        dxgi_fac.Reset();
        dxgi_dev3.Reset();
        d3d_ctx.Reset();
        d3d_dev.Reset();
    }
};

DockGenieAnimator::DockGenieAnimator() : impl_(std::make_unique<Impl>()) {}
DockGenieAnimator::~DockGenieAnimator() = default;

bool DockGenieAnimator::Initialize(HINSTANCE hinst) { return impl_->InitOverlayWindow(hinst); }
void DockGenieAnimator::Shutdown() { impl_->Shutdown(); }

bool DockGenieAnimator::Start(const DockWindowSnapshot& snap,
                              RECT window_screen_rect,
                              RECT dock_slot_screen_rect,
                              bool reverse,
                              DockMinimizeEffect style,
                              std::function<void()> on_complete,
                              uint8_t dock_edge) {
    return impl_->StartAnim(snap, window_screen_rect, dock_slot_screen_rect, reverse, style, std::move(on_complete), dock_edge);
}

bool DockGenieAnimator::Tick(double now_ms) { return impl_->TickAnim(now_ms); }
void DockGenieAnimator::ForceComplete() noexcept { impl_->ForceCompleteAnim(); }
bool DockGenieAnimator::IsActive() const noexcept { return impl_->active; }
HWND DockGenieAnimator::OverlayHandle() const noexcept { return impl_->overlay_hwnd; }

DockGenieTelemetry DockGenieAnimator::LastTelemetry() const {
    std::lock_guard<std::mutex> lk(impl_->telemetry_mu);
    return impl_->last_telemetry;
}

void DockGenieAnimator::SetFramePeriodOverrideMsForTest(double period_ms) noexcept {
    impl_->test_frame_period_override_ms =
        (std::isfinite(period_ms) && period_ms > 0.0) ? period_ms : 0.0;
}

bool DockGenieAnimator::RenderPreviewFrame(const DockWindowSnapshot& snap,
                                           int canvas_w,
                                           int canvas_h,
                                           RECT win_rect,
                                           RECT dock_rect,
                                           float progress,
                                           DockMinimizeEffect style,
                                           std::vector<uint32_t>& out_bgra,
                                           uint8_t dock_edge) {
    if (!impl_->InitD3D() || !snap.Valid() || canvas_w < 4 || canvas_h < 4) return false;
    impl_->StopWorkerJobAndWait();
    auto srv = impl_->UploadSnapshotTexture(snap);
    if (!srv) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(canvas_w);
    td.Height = static_cast<UINT>(canvas_h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> rt_tex;
    ComPtr<ID3D11RenderTargetView> rt_view;
    if (FAILED(impl_->d3d_dev->CreateTexture2D(&td, nullptr, &rt_tex)) || !rt_tex ||
        FAILED(impl_->d3d_dev->CreateRenderTargetView(rt_tex.Get(), nullptr, &rt_view)) || !rt_view) {
        return false;
    }

    const RECT c_rect{0, 0, canvas_w, canvas_h};
    const float cpx = 8.0f * static_cast<float>(std::max(96u, GetDpiForSystem())) / 96.0f;
    impl_->DrawMeshToRtv(rt_view.Get(), canvas_w, canvas_h, c_rect, win_rect, dock_rect,
                         srv.Get(), snap.width, snap.height, progress, style, dock_edge, cpx);

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(impl_->d3d_dev->CreateTexture2D(&td, nullptr, &staging)) || !staging) return false;

    impl_->d3d_ctx->CopyResource(staging.Get(), rt_tex.Get());
    D3D11_MAPPED_SUBRESOURCE ms{};
    if (FAILED(impl_->d3d_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &ms))) return false;

    out_bgra.resize(static_cast<size_t>(canvas_w) * static_cast<size_t>(canvas_h));
    for (int y = 0; y < canvas_h; ++y) {
        std::memcpy(out_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(canvas_w),
                    static_cast<const uint8_t*>(ms.pData) + static_cast<size_t>(y) * ms.RowPitch,
                    static_cast<size_t>(canvas_w) * 4);
    }
    impl_->d3d_ctx->Unmap(staging.Get(), 0);
    impl_->d3d_ctx->ClearState();
    impl_->d3d_ctx->Flush();
    return true;
}

} // namespace pulse::desktop::render
