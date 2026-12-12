// dock_system_panel.cpp - Frosted glass Dock .dk-sys panels & floating Volume Wheel OSD
// following docs/design/desktop_widgets_redesign.html (#v-dock .dk-panel & .osd).
#include "host/overlays/desktop_overlays.h"
#include "host/overlays/desktop_glass_controls.h"

#include "host/overlays/lunar_calendar.h"
#include "host/render/text_contrast.h"
#include "../../../../src/common/localization.h"

#include <commoncontrols.h>
#include <lmcons.h>
#include <shellapi.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>

namespace pulse::desktop::overlays {
namespace {
using Microsoft::WRL::ComPtr;

constexpr UINT_PTR kTimerDockOsd = 8804;
constexpr UINT_PTR kTimerDockPowerCountdown = 8805;  // desktop_overlays.cpp's WM_TIMER ticks it
constexpr uint64_t kPowerCountdownMs = 60000;         // macOS's 60 s before it signs out / restarts / shuts down

// 日历 panel: a 7 x 6 grid of two-line days, three lines on the picked day, three 通知 rows.
constexpr int kClockPanelW = 340;
constexpr float kClockGridTop = 72.0f;
constexpr float kClockCellH = 38.0f;
constexpr float kClockDetailH = 66.0f;
constexpr size_t kClockNoticeRows = 3;
constexpr float kClockNoticeRowH = 38.0f;

std::wstring CurrentUserName() {
    wchar_t name[UNLEN + 1]{};
    DWORD len = ARRAYSIZE(name);
    return GetUserNameW(name, &len) ? std::wstring(name) : std::wstring();
}

// The ⏻ panel's row glyphs, about 14 px across, centred on (cx, cy).
void DrawPowerActionGlyph(ID2D1Factory* fac, ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br,
                          ID2D1StrokeStyle* round, float cx, float cy, live::SystemPowerAction action) noexcept {
    using PA = live::SystemPowerAction;
    if (!fac) return;
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sk;
    if (FAILED(fac->CreatePathGeometry(&geo)) || FAILED(geo->Open(&sk))) return;
    switch (action) {
    case PA::Lock:
        // Shackle; the body is drawn below.
        sk->BeginFigure(D2D1::Point2F(cx - 3.4f, cy - 0.8f), D2D1_FIGURE_BEGIN_HOLLOW);
        sk->AddLine(D2D1::Point2F(cx - 3.4f, cy - 3.4f));
        sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 3.4f, cy - 3.4f), D2D1::SizeF(3.4f, 3.4f), 0.0f,
                                    D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sk->AddLine(D2D1::Point2F(cx + 3.4f, cy - 0.8f));
        sk->EndFigure(D2D1_FIGURE_END_OPEN);
        break;
    case PA::Sleep: {
        // Crescent moon: the outline of a disc with an offset disc taken out.
        ComPtr<ID2D1EllipseGeometry> outer, bite;
        if (FAILED(fac->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.6f, 6.6f), &outer)) ||
            FAILED(fac->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(cx + 4.0f, cy - 3.0f), 5.4f, 5.4f), &bite)) ||
            FAILED(outer->CombineWithGeometry(bite.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sk.Get()))) {
            return;
        }
        break;
    }
    case PA::SignOut:
        // A door frame open on the right, with an arrow leaving through it.
        sk->BeginFigure(D2D1::Point2F(cx + 0.8f, cy - 6.4f), D2D1_FIGURE_BEGIN_HOLLOW);
        sk->AddLine(D2D1::Point2F(cx - 5.6f, cy - 6.4f));
        sk->AddLine(D2D1::Point2F(cx - 5.6f, cy + 6.4f));
        sk->AddLine(D2D1::Point2F(cx + 0.8f, cy + 6.4f));
        sk->EndFigure(D2D1_FIGURE_END_OPEN);
        break;
    case PA::Restart: {
        // A ring that ends in an arrowhead just short of where it starts.
        constexpr float r = 6.0f, a0 = 0.62f, a1 = -0.30f;
        sk->BeginFigure(D2D1::Point2F(cx + r * std::sin(a0), cy - r * std::cos(a0)), D2D1_FIGURE_BEGIN_HOLLOW);
        sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + r * std::sin(a1), cy - r * std::cos(a1)), D2D1::SizeF(r, r), 0.0f,
                                    D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sk->EndFigure(D2D1_FIGURE_END_OPEN);
        break;
    }
    case PA::Shutdown: {
        constexpr float r = 6.3f, gap = 0.66f;
        const float ccy = cy + 0.8f;
        sk->BeginFigure(D2D1::Point2F(cx + r * std::sin(gap), ccy - r * std::cos(gap)), D2D1_FIGURE_BEGIN_HOLLOW);
        sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx - r * std::sin(gap), ccy - r * std::cos(gap)), D2D1::SizeF(r, r),
                                    0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sk->EndFigure(D2D1_FIGURE_END_OPEN);
        break;
    }
    }
    if (FAILED(sk->Close())) return;
    dc->DrawGeometry(geo.Get(), br, 1.5f, round);
    switch (action) {
    case PA::Lock:
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.6f, cy - 0.8f, cx + 5.6f, cy + 6.6f), 1.8f, 1.8f),
                                 br, 1.5f);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 2.9f), 1.1f, 1.1f), br);
        break;
    case PA::SignOut:
        dc->DrawLine(D2D1::Point2F(cx - 1.6f, cy), D2D1::Point2F(cx + 6.4f, cy), br, 1.5f, round);
        dc->DrawLine(D2D1::Point2F(cx + 3.4f, cy - 3.0f), D2D1::Point2F(cx + 6.4f, cy), br, 1.5f, round);
        dc->DrawLine(D2D1::Point2F(cx + 6.4f, cy), D2D1::Point2F(cx + 3.4f, cy + 3.0f), br, 1.5f, round);
        break;
    case PA::Restart: {
        // Arrowhead along the clockwise tangent at the ring's end.
        constexpr float r = 6.0f, a1 = -0.30f;
        const D2D1_POINT_2F end{cx + r * std::sin(a1), cy - r * std::cos(a1)};
        const float tx = std::cos(a1), ty = std::sin(a1);
        const float nx = -ty, ny = tx;
        ComPtr<ID2D1PathGeometry> head;
        ComPtr<ID2D1GeometrySink> hs;
        if (SUCCEEDED(fac->CreatePathGeometry(&head)) && SUCCEEDED(head->Open(&hs))) {
            hs->BeginFigure(D2D1::Point2F(end.x + tx * 2.6f, end.y + ty * 2.6f), D2D1_FIGURE_BEGIN_FILLED);
            hs->AddLine(D2D1::Point2F(end.x - tx * 1.2f + nx * 2.8f, end.y - ty * 1.2f + ny * 2.8f));
            hs->AddLine(D2D1::Point2F(end.x - tx * 1.2f - nx * 2.8f, end.y - ty * 1.2f - ny * 2.8f));
            hs->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(hs->Close())) dc->FillGeometry(head.Get(), br);
        }
        break;
    }
    case PA::Shutdown:
        dc->DrawLine(D2D1::Point2F(cx, cy - 6.5f), D2D1::Point2F(cx, cy - 0.8f), br, 1.5f, round);
        break;
    default:
        break;
    }
}

const std::wstring& PowerActionLabel(live::SystemPowerAction action) {
    using PA = live::SystemPowerAction;
    using Id = l10n::StringId;
    switch (action) {
    case PA::Lock: return l10n::Get(Id::DockPowerLock);
    case PA::Sleep: return l10n::Get(Id::DockPowerSleep);
    case PA::SignOut: return l10n::Get(Id::DockPowerSignOut);
    case PA::Restart: return l10n::Get(Id::DockPowerRestart);
    case PA::Shutdown: break;
    }
    return l10n::Get(Id::DockPowerShutdown);
}

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

std::wstring FirstVisiblePanelChar(const std::wstring& s) {
    for (wchar_t ch : s) {
        if (ch <= 0x0020 || ch == 0x00A0 || ch == 0xFEFF || ch == 0x3000) continue;
        if ((ch >= 0x200B && ch <= 0x200F) ||
            (ch >= 0x202A && ch <= 0x202E) ||
            (ch >= 0x2060 && ch <= 0x206F)) continue;
        return std::wstring(1, ch);
    }
    return L"•";
}

bool OverlayFileExists(const std::wstring& path) noexcept {
    if (path.empty()) return false;
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

HICON ExtractTrayAppHicon(const std::wstring& exe_path, HWND hwnd) noexcept {
    if (!exe_path.empty() && OverlayFileExists(exe_path)) {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(exe_path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX) != 0) {
            ComPtr<IImageList> il;
            if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&il))) && il) {
                HICON hi = nullptr;
                if (SUCCEEDED(il->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hi)) && hi) {
                    return hi;
                }
            }
        }
        SHFILEINFOW sfi2{};
        if (SHGetFileInfoW(exe_path.c_str(), 0, &sfi2, sizeof(sfi2), SHGFI_ICON | SHGFI_LARGEICON) != 0 && sfi2.hIcon) {
            return sfi2.hIcon;
        }
        HICON hi_large = nullptr;
        if (ExtractIconExW(exe_path.c_str(), 0, &hi_large, nullptr, 1) > 0 && hi_large) {
            return hi_large;
        }
    }
    if (hwnd && IsWindow(hwnd)) {
        DWORD_PTR res = 0;
        HICON raw = nullptr;
        if (SendMessageTimeoutW(hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 40, &res) && res) {
            raw = reinterpret_cast<HICON>(res);
        }
        if (!raw) raw = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
        if (!raw && SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 40, &res) && res) {
            raw = reinterpret_cast<HICON>(res);
        }
        if (!raw) raw = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
        if (raw) return CopyIcon(raw);
    }
    return nullptr;
}

D2D1_COLOR_F ArgbColor(uint32_t argb, float mul_a = 1.0f) noexcept {
    const float a = static_cast<float>((argb >> 24) & 0xFFu) / 255.0f;
    const float r = static_cast<float>((argb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((argb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(argb & 0xFFu) / 255.0f;
    return D2D1::ColorF(r, g, b, std::clamp(a * mul_a, 0.0f, 1.0f));
}

void DrawSmallEthernetGlyph(ID2D1Factory* fac, ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br,
                            ID2D1StrokeStyle* round, float cx, float cy, bool connected,
                            uint32_t pri, uint32_t dim) noexcept {
    br->SetColor(ArgbColor(connected ? pri : dim));
    const float ml = cx - 8.0f, mt = cy - 5.4f, mr = cx + 2.2f, mb = cy + 3.0f;
    const float pl = cx + 3.0f, pr = cx + 7.6f, pt = cy - 5.6f, pb = cy - 0.5f;
    const float pcx = (pl + pr) * 0.5f;
    if (fac) {
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sk;
        if (SUCCEEDED(fac->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sk))) {
            sk->BeginFigure(D2D1::Point2F(mr - 0.5f, mt), D2D1_FIGURE_BEGIN_HOLLOW);
            sk->AddLine(D2D1::Point2F(ml + 1.4f, mt));
            sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(ml, mt + 1.4f), D2D1::SizeF(1.4f, 1.4f), 0.0f,
                                        D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sk->AddLine(D2D1::Point2F(ml, mb - 1.4f));
            sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(ml + 1.4f, mb), D2D1::SizeF(1.4f, 1.4f), 0.0f,
                                        D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sk->AddLine(D2D1::Point2F(mr - 0.5f, mb));
            sk->EndFigure(D2D1_FIGURE_END_OPEN);
            sk->Close();
            dc->DrawGeometry(geo.Get(), br, 1.5f, round);
        }
    }
    const float mcx = (ml + mr) * 0.5f - 0.2f;
    dc->DrawLine(D2D1::Point2F(mcx, mb + 0.2f), D2D1::Point2F(mcx, cy + 5.6f), br, 1.5f, round);
    dc->DrawLine(D2D1::Point2F(mcx - 3.2f, cy + 5.6f), D2D1::Point2F(mcx + 3.2f, cy + 5.6f), br, 1.5f, round);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pl, pt, pr, pb), 1.3f, 1.3f), br, 1.35f);
    dc->DrawLine(D2D1::Point2F(pl + 1.0f, pt + 2.0f), D2D1::Point2F(pr - 1.0f, pt + 2.0f), br, 1.15f, round);
    dc->DrawLine(D2D1::Point2F(pcx, pb + 0.2f), D2D1::Point2F(pcx, cy + 5.6f), br, 1.5f, round);
}

int DaysInMonth(int year, int month) noexcept {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    return (month == 2 && leap) ? 29 : kDays[std::clamp(month, 1, 12) - 1];
}

int DayOfWeek(int y, int m, int d) noexcept { // 0 = Sunday
    static constexpr int t[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

void DrawSmallWifiBars(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br,
                       float x, float cy, int bars, uint32_t pri, uint32_t dim) noexcept {
    for (int i = 0; i < 3; ++i) {
        const float bh = 4.0f + static_cast<float>(i) * 3.0f;
        const float bx = x + static_cast<float>(i) * 4.5f;
        br->SetColor(ArgbColor(i < bars ? pri : dim));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, cy + 5.5f - bh, bx + 2.8f, cy + 5.5f), 1.2f, 1.2f), br);
    }
}

void DrawSmallSpeaker(ID2D1Factory* fac, ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br,
                      ID2D1StrokeStyle* round, float cx, float cy, int vol_pct, bool muted,
                      uint32_t pri, uint32_t dim) noexcept {
    const float sx = cx - 2.0f;
    if (fac) {
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sk;
        if (SUCCEEDED(fac->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sk))) {
            sk->BeginFigure(D2D1::Point2F(sx - 5.0f, cy - 2.5f), D2D1_FIGURE_BEGIN_FILLED);
            sk->AddLine(D2D1::Point2F(sx - 2.2f, cy - 2.5f));
            sk->AddLine(D2D1::Point2F(sx + 1.5f, cy - 5.5f));
            sk->AddLine(D2D1::Point2F(sx + 1.5f, cy + 5.5f));
            sk->AddLine(D2D1::Point2F(sx - 2.2f, cy + 2.5f));
            sk->AddLine(D2D1::Point2F(sx - 5.0f, cy + 2.5f));
            sk->EndFigure(D2D1_FIGURE_END_CLOSED);
            sk->Close();
            br->SetColor(ArgbColor(muted ? dim : pri));
            dc->FillGeometry(geo.Get(), br);
        }
    }
    if (muted || vol_pct <= 0) {
        br->SetColor(ArgbColor(0xFFFF453Au));
        dc->DrawLine(D2D1::Point2F(sx + 4.0f, cy - 3.0f), D2D1::Point2F(sx + 9.0f, cy + 3.0f), br, 1.6f, round);
        dc->DrawLine(D2D1::Point2F(sx + 9.0f, cy - 3.0f), D2D1::Point2F(sx + 4.0f, cy + 3.0f), br, 1.6f, round);
    } else if (fac) {
        const int waves = (vol_pct > 66) ? 2 : 1;
        constexpr float kWR[2] = {3.6f, 6.6f};
        for (int i = 0; i < 2; ++i) {
            const float r = kWR[i];
            const float x0 = sx + 2.0f + r * 0.62f;
            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sk;
            if (SUCCEEDED(fac->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sk))) {
                sk->BeginFigure(D2D1::Point2F(x0, cy - r * 0.72f), D2D1_FIGURE_BEGIN_HOLLOW);
                sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(x0, cy + r * 0.72f), D2D1::SizeF(r, r), 0.0f,
                                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sk->EndFigure(D2D1_FIGURE_END_OPEN);
                sk->Close();
                br->SetColor(ArgbColor(i < waves ? pri : dim));
                dc->DrawGeometry(geo.Get(), br, 1.5f, round);
            }
        }
    }
}

void DrawSmallCheck(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* round,
                    float cx, float cy, uint32_t col) noexcept {
    br->SetColor(ArgbColor(col));
    dc->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 0.2f), D2D1::Point2F(cx - 1.2f, cy + 3.4f), br, 1.8f, round);
    dc->DrawLine(D2D1::Point2F(cx - 1.2f, cy + 3.4f), D2D1::Point2F(cx + 4.6f, cy - 3.2f), br, 1.8f, round);
}

// Connected Bluetooth devices that report a battery level, at most four (one row of rings).
std::vector<const live::DockBluetoothDevice*> BatteryReportingDevices(const live::DockSystemSnapshot& snap) {
    std::vector<const live::DockBluetoothDevice*> out;
    for (const auto& d : snap.bt_devices) {
        if (d.connected && d.battery_pct >= 0 && out.size() < 4) out.push_back(&d);
    }
    return out;
}

// The volume panel's 应用 block (its rule and label, then a row per program); nothing without sessions.
constexpr float kAudioAppRowH = 36.0f;
int DockAudioAppsBlockH(const live::DockSystemSnapshot& snap) noexcept {
    const size_t m = std::min(snap.audio_apps.size(), live::kDockAudioAppRows);
    return m == 0 ? 0 : static_cast<int>(30.0f + static_cast<float>(m) * kAudioAppRowH + 4.0f);
}

// A program's name cut to about `em` characters' width (CJK counts as one, Latin as about half) with an ellipsis.
std::wstring FitAudioAppName(const std::wstring& s, float em) {
    float used = 0.0f;
    for (size_t i = 0; i < s.size(); ++i) {
        used += s[i] >= 0x2E80 ? 1.0f : 0.56f;
        if (used > em) return s.substr(0, i > 0 ? i - 1 : 0) + L"…";
    }
    return s;
}

void ComputeDockPanelDimensions(DockPanelKind kind, const live::DockSystemSnapshot& snap,
                                int& out_w, int& out_h, bool power_sleep_row = true) noexcept {
    out_w = 312;
    switch (kind) {
    case DockPanelKind::TrayOverflow: {
        const int count = static_cast<int>(std::min<size_t>(snap.tray_apps.size(), 12));
        const int rows = std::max(1, (count + 3) / 4);
        out_h = 52 + rows * 70 + 46;
        break;
    }
    case DockPanelKind::TrayAppMenu:
        out_w = 236;
        out_h = 166;
        break;
    case DockPanelKind::Ime: {
        const int n = std::max(1, static_cast<int>(std::min<size_t>(snap.ime_layouts.size(), 6)));
        out_h = 54 + n * 44 + 46;
        break;
    }
    case DockPanelKind::Wifi: {
        if (snap.ethernet_connected && !snap.wifi_available) {
            out_h = 204;
        } else if (snap.ethernet_connected && snap.wifi_available) {
            const int n = std::max(1, static_cast<int>(std::min<size_t>(snap.wifi_networks.size(), 5)));
            out_h = 132 + n * 40 + 46;
        } else {
            const int n = std::max(1, static_cast<int>(std::min<size_t>(snap.wifi_networks.size(), 6)));
            out_h = 56 + n * 40 + 46;
        }
        break;
    }
    case DockPanelKind::Volume: {
        const int n = std::max(1, static_cast<int>(std::min<size_t>(snap.audio_devices.size(), 5)));
        out_h = 128 + DockAudioAppsBlockH(snap) + n * 38 + 46;
        break;
    }
    case DockPanelKind::Bluetooth: {
        const int n = std::max(1, static_cast<int>(std::min<size_t>(snap.bt_devices.size(), 6)));
        out_h = 56 + n * 42 + 46;
        break;
    }
    case DockPanelKind::Battery:
        out_h = 224 + (BatteryReportingDevices(snap).empty() ? 0 : 108);
        break;
    case DockPanelKind::Clock:
        out_w = kClockPanelW;   // the height: DesktopOverlayController::ClockPanelHeight
        out_h = 566;
        break;
    case DockPanelKind::Power:
        // Header 44, 锁定 (睡眠) | 注销 重启 关机 at 38 each with an 8 px divider, footer 50.
        out_w = 264;
        out_h = power_sleep_row ? 298 : 260;
        break;
    default:
        out_w = 280;
        out_h = 180;
        break;
    }
}

// The short form of a device name that fits under its ring (CJK counts double).
std::wstring ShortDeviceName(const std::wstring& name, int max_units = 11) {
    int units = 0;
    std::wstring out;
    for (wchar_t ch : name) {
        const int u = (ch >= 0x2E80) ? 2 : 1;
        if (units + u > max_units) {
            if (!out.empty()) out.back() = L'\u2026';
            return out;
        }
        units += u;
        out.push_back(ch);
    }
    return out;
}

void AnchorDockPopup(const RECT& work_area, const RECT& anchor, uint8_t dock_pos,
                     int w, int h, int& out_x, int& out_y) noexcept {
    const int wa_l = static_cast<int>(work_area.left) + 12;
    const int wa_t = static_cast<int>(work_area.top) + 12;
    const int wa_r = static_cast<int>(work_area.right) - 12;
    const int wa_b = static_cast<int>(work_area.bottom) - 12;
    const int acx = (static_cast<int>(anchor.left) + static_cast<int>(anchor.right)) / 2;
    const int acy = (static_cast<int>(anchor.top) + static_cast<int>(anchor.bottom)) / 2;
    if (dock_pos == 1) {
        out_x = static_cast<int>(anchor.right) + 14;
        out_y = acy - h / 2;
    } else if (dock_pos == 2) {
        out_x = static_cast<int>(anchor.left) - w - 14;
        out_y = acy - h / 2;
    } else {
        out_x = acx - w / 2;
        out_y = static_cast<int>(anchor.top) - h - 14;
    }
    out_x = std::clamp(out_x, wa_l, std::max(wa_l, wa_r - w));
    out_y = std::clamp(out_y, wa_t, std::max(wa_t, wa_b - h));
}

} // namespace

ID2D1Bitmap* DesktopOverlayController::GetOrLoadDockTrayIcon(ID2D1DeviceContext* dc,
                                                             const std::wstring& exe_path,
                                                             HWND hwnd) noexcept {
    if (!dc || (exe_path.empty() && !hwnd)) return nullptr;
    if (dock_tray_icon_dc_ != dc) {
        dock_tray_icon_cache_.clear();
        dock_tray_icon_dc_ = dc;
    }
    const std::wstring key = !exe_path.empty()
        ? (L"exe:" + ToLowerW(exe_path))
        : (L"hwnd:" + std::to_wstring(reinterpret_cast<uintptr_t>(hwnd)));
    if (auto it = dock_tray_icon_cache_.find(key); it != dock_tray_icon_cache_.end()) {
        return it->second.Get();
    }
    if (!dock_tray_wic_) {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dock_tray_wic_));
    }
    if (!dock_tray_wic_) return nullptr;

    HICON hi = ExtractTrayAppHicon(exe_path, hwnd);
    if (!hi) return nullptr;

    ComPtr<ID2D1Bitmap> bmp;
    ComPtr<IWICBitmap> wic_bmp;
    if (SUCCEEDED(dock_tray_wic_->CreateBitmapFromHICON(hi, &wic_bmp)) && wic_bmp) {
        ComPtr<IWICFormatConverter> conv;
        if (SUCCEEDED(dock_tray_wic_->CreateFormatConverter(&conv)) && conv &&
            SUCCEEDED(conv->Initialize(wic_bmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            dc->CreateBitmapFromWicBitmap(conv.Get(), nullptr, &bmp);
        }
    }
    DestroyIcon(hi);
    ID2D1Bitmap* raw = bmp.Get();
    if (bmp) {
        dock_tray_icon_cache_[key] = std::move(bmp);
    }
    return raw;
}

bool DesktopOverlayController::OpenDockSystemPanel(const RECT& work_area,
                                                   const RECT& anchor_screen_rc,
                                                   uint8_t dock_position,
                                                   DockPanelKind kind,
                                                   const live::DockSystemSnapshot& snap,
                                                   int tray_app_index,
                                                   uint8_t week_start,
                                                   uint8_t battery_low_pct,
                                                   const std::vector<model::TodoItem>& todos) {
    if (kind == DockPanelKind::None) {
        Dismiss();
        return false;
    }
    Dismiss();
    work_area_ = work_area;
    active_kind_ = OverlayKind::DockSystemPanel;
    dock_panel_kind_ = kind;
    dock_panel_snap_ = snap;
    dock_panel_tray_index_ = tray_app_index;
    dock_panel_week_start_ = week_start ? 1u : 0u;
    dock_panel_battery_low_pct_ = battery_low_pct;
    dock_panel_todos_ = todos;
    dock_panel_month_offset_ = 0;
    dock_vol_dragging_ = false;
    dock_vol_track_ = {};
    dock_app_tracks_.clear();
    dock_app_drag_key_.clear();
    dock_panel_anchor_ = anchor_screen_rc;
    dock_panel_dock_pos_ = dock_position;
    dock_power_confirm_.reset();
    dock_power_drawn_left_ = -1;
    if (kind == DockPanelKind::Power) {
        dock_power_sleep_ = live::SystemSleepAvailable();
        dock_power_user_ = CurrentUserName();
    }

    int w = 312, h = 220;
    ComputeDockPanelDimensions(kind, snap, w, h, dock_power_sleep_);
    if (kind == DockPanelKind::Clock) {
        dock_cal_selected_ = {};
        h = ClockPanelHeight();
    }
    int x = 0, y = 0;
    AnchorDockPopup(work_area, anchor_screen_rc, dock_position, w, h, x, y);
    const model::CardMaterial eff_mat = (beautify_settings_.default_material == model::CardMaterial::FollowHost)
                                            ? host_material_
                                            : beautify_settings_.default_material;
    if (eff_mat == model::CardMaterial::LiquidGlass && callbacks_.on_prepare_menu_underlay) {
        const POINT center_px{
            static_cast<LONG>(std::lround((static_cast<float>(x) + static_cast<float>(w) * 0.5f) * scale_)),
            static_cast<LONG>(std::lround((static_cast<float>(y) + static_cast<float>(h) * 0.5f) * scale_)),
        };
        callbacks_.on_prepare_menu_underlay(center_px);
    }
    RepositionAndShow(x, y, w, h, true);
    return true;
}

void DesktopOverlayController::UpdateDockSystemPanel(const live::DockSystemSnapshot& snap) {
    if (active_kind_ != OverlayKind::DockSystemPanel) return;
    // While an app's slider is held its rows stay as they are, under the pointer.
    std::vector<live::AudioAppEntry> held;
    if (!dock_app_drag_key_.empty()) held = dock_panel_snap_.audio_apps;
    dock_panel_snap_ = snap;
    if (!dock_app_drag_key_.empty()) dock_panel_snap_.audio_apps = std::move(held);
    if (dock_panel_kind_ == DockPanelKind::Volume && hwnd_) {
        // Programs that start or stop having sound add or drop a row: the panel grows or shrinks.
        int w = 312, h = 220;
        ComputeDockPanelDimensions(DockPanelKind::Volume, dock_panel_snap_, w, h);
        if (h != card_h_ || w != card_w_) {
            int x = 0, y = 0;
            AnchorDockPopup(work_area_, dock_panel_anchor_, dock_panel_dock_pos_, w, h, x, y);
            RepositionAndShow(x, y, w, h, false);
            return;
        }
    }
    Render();
}

int DesktopOverlayController::ClockPanelHeight() const {
    // Grid, the picked day's lines, 通知 header + rows, then 待办 only when some are left, and the footer link.
    float y = kClockGridTop + kClockCellH * 6.0f + kClockDetailH + 36.0f + kClockNoticeRowH * static_cast<float>(kClockNoticeRows);
    int pending = 0;
    for (const auto& td : dock_panel_todos_) pending += (!td.done && !td.text.empty()) ? 1 : 0;
    if (pending > 0) y += 28.0f + 20.0f * static_cast<float>(std::min(pending, 2));
    return static_cast<int>(std::ceil(y + 50.0f));
}

void DesktopOverlayController::SetDockNoticeAccess(bool need_access) {
    if (dock_panel_notice_access_ == need_access) return;
    dock_panel_notice_access_ = need_access;
    if (active_kind_ == OverlayKind::DockSystemPanel && dock_panel_kind_ == DockPanelKind::Clock && hwnd_) Render();
}

void DesktopOverlayController::SetDockNotices(std::vector<live::DockNotice> notices, bool focus_mode) {
    dock_panel_notices_ = std::move(notices);
    dock_panel_focus_ = focus_mode;
    if (active_kind_ == OverlayKind::DockSystemPanel && dock_panel_kind_ == DockPanelKind::Clock && hwnd_) Render();
}

void DesktopOverlayController::SetDockPanelAttention(std::vector<std::wstring> tray_keys) {
    if (tray_keys == dock_panel_attention_keys_) return;
    dock_panel_attention_keys_ = std::move(tray_keys);
    if (active_kind_ == OverlayKind::DockSystemPanel && dock_panel_kind_ == DockPanelKind::TrayOverflow && hwnd_) {
        Render();
    }
}

bool DesktopOverlayController::ShowDockVolumeOsd(const RECT& work_area,
                                                 const RECT& anchor_screen_rc,
                                                 uint8_t dock_position,
                                                 int volume_pct,
                                                 bool muted,
                                                 uint32_t duration_ms) {
    const bool already_osd = (active_kind_ == OverlayKind::DockVolumeOsd && hwnd_ != nullptr);
    if (!already_osd) {
        Dismiss();
        active_kind_ = OverlayKind::DockVolumeOsd;
    }
    work_area_ = work_area;
    dock_osd_volume_pct_ = std::clamp(volume_pct, 0, 100);
    dock_osd_muted_ = muted || (dock_osd_volume_pct_ <= 0);
    const int w = 204, h = 40;
    int x = 0, y = 0;
    AnchorDockPopup(work_area, anchor_screen_rc, dock_position, w, h, x, y);
    if (already_osd) {
        Render();
    } else {
        const model::CardMaterial eff_mat = (beautify_settings_.default_material == model::CardMaterial::FollowHost)
                                                ? host_material_
                                                : beautify_settings_.default_material;
        if (eff_mat == model::CardMaterial::LiquidGlass && callbacks_.on_prepare_menu_underlay) {
            const POINT center_px{
                static_cast<LONG>(std::lround((static_cast<float>(x) + static_cast<float>(w) * 0.5f) * scale_)),
                static_cast<LONG>(std::lround((static_cast<float>(y) + static_cast<float>(h) * 0.5f) * scale_)),
            };
            callbacks_.on_prepare_menu_underlay(center_px);
        }
        RepositionAndShow(x, y, w, h, /*take_focus=*/false);
    }
    if (hwnd_) {
        KillTimer(hwnd_, kTimerDockOsd);
        SetTimer(hwnd_, kTimerDockOsd, std::clamp(duration_ms, 400u, 5000u), nullptr);
    }
    return true;
}

bool DesktopOverlayController::ApplyDockVolumeTrackAtX(int card_x, bool dragging) noexcept {
    if (dock_vol_track_.right <= dock_vol_track_.left) return false;
    const float t = std::clamp(
        static_cast<float>(card_x - dock_vol_track_.left) /
            static_cast<float>(std::max<LONG>(1, dock_vol_track_.right - dock_vol_track_.left)),
        0.0f, 1.0f);
    const int pct = std::clamp(static_cast<int>(std::lround(t * 100.0f)), 0, 100);
    dock_panel_snap_.volume_pct = pct;
    dock_panel_snap_.muted = (pct == 0);
    if (callbacks_.on_dock_volume_changed) {
        callbacks_.on_dock_volume_changed(pct, dragging);
    }
    Render();
    return true;
}

bool DesktopOverlayController::ApplyDockAppTrackAtX(int card_x, bool dragging) noexcept {
    const RECT tr = dock_app_drag_track_;
    if (dock_app_drag_key_.empty() || tr.right <= tr.left) return false;
    const float t = std::clamp(static_cast<float>(card_x - tr.left) / static_cast<float>(std::max<LONG>(1, tr.right - tr.left)),
                               0.0f, 1.0f);
    const int pct = std::clamp(static_cast<int>(std::lround(t * 100.0f)), 0, 100);
    for (auto& a : dock_panel_snap_.audio_apps) {
        if (a.key == dock_app_drag_key_) {
            a.pct = pct;
            a.muted = pct == 0;
        }
    }
    if (pct != dock_app_drag_sent_pct_ && callbacks_.on_dock_panel_action) {
        dock_app_drag_sent_pct_ = pct;
        callbacks_.on_dock_panel_action("app-vol:" + std::to_string(pct) + ":" + ipc::WideToUtf8(dock_app_drag_key_));
    }
    (void)dragging;
    Render();
    return true;
}

bool DesktopOverlayController::BeginDockAppTrackDrag(int card_x, int card_y) noexcept {
    if (active_kind_ != OverlayKind::DockSystemPanel || dock_panel_kind_ != DockPanelKind::Volume) return false;
    for (const auto& t : dock_app_tracks_) {
        // A little slack either side, so the ends are easy to grab.
        if (card_x < t.track.left - 8 || card_x > t.track.right + 8 || card_y < t.track.top || card_y >= t.track.bottom) continue;
        dock_app_drag_key_ = t.key;
        dock_app_drag_track_ = t.track;
        dock_app_drag_sent_pct_ = -1;
        if (hwnd_) SetCapture(hwnd_);
        ApplyDockAppTrackAtX(card_x, true);
        return true;
    }
    return false;
}

bool DesktopOverlayController::EndDockAppTrackDrag() noexcept {
    if (dock_app_drag_key_.empty()) return false;
    dock_app_drag_key_.clear();
    Render();
    return true;
}

bool DesktopOverlayController::HandleDockPanelAction(const std::string& act) {
    if (!act.starts_with("dk:")) return false;
    const std::string cmd = act.substr(3);
    if (cmd == "cal-prev" || cmd == "cal-next" || cmd == "cal-today") {
        dock_panel_month_offset_ = (cmd == "cal-today") ? 0 : (dock_panel_month_offset_ + (cmd == "cal-next" ? 1 : -1));
        if (cmd == "cal-today") dock_cal_selected_ = {};
        Render();
        return true;
    }
    if (cmd.starts_with("cal-day:") && cmd.size() == 16) {
        // A day of this month or, dimmed, of a neighbour: pick it (and turn to its month).
        const int v = std::atoi(cmd.c_str() + 8);
        const model::CivilDate day{v / 10000, (v / 100) % 100, v % 100};
        if (day.m >= 1 && day.m <= 12 && day.d >= 1) {
            SYSTEMTIME now{};
            GetLocalTime(&now);
            dock_cal_selected_ = day;
            dock_panel_month_offset_ = (day.y - now.wYear) * 12 + (day.m - now.wMonth);
            Render();
        }
        return true;
    }
    if (cmd == "notice-clear" || cmd == "focus-toggle") {
        if (cmd == "notice-clear") dock_panel_notices_.clear();
        else dock_panel_focus_ = !dock_panel_focus_;
        if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
        Render();
        return true;
    }
    if (cmd.starts_with("notice-remove:")) {
        // One notification goes; the panel stays open on the rest.
        const size_t i = static_cast<size_t>(std::atoi(cmd.c_str() + 14));
        if (i < dock_panel_notices_.size()) dock_panel_notices_.erase(dock_panel_notices_.begin() + static_cast<std::ptrdiff_t>(i));
        if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
        hovered_action_id_.clear();
        Render();
        return true;
    }
    if (cmd.starts_with("notice-open:")) {
        Dismiss();
        if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
        return true;
    }
    if (cmd.starts_with("power:")) {
        const auto action = live::ParseSystemPowerAction(std::string_view(cmd).substr(6));
        if (!action) return true;
        if (live::SystemPowerActionNeedsConfirm(*action)) {
            dock_power_confirm_ = *action;
            dock_power_deadline_ms_ = GetTickCount64() + kPowerCountdownMs;
            if (hwnd_) SetTimer(hwnd_, kTimerDockPowerCountdown, 250, nullptr);
            hovered_action_id_.clear();
            Render();
        } else {
            RunDockPowerAction(*action);
        }
        return true;
    }
    if (cmd == "power-cancel") {
        // Back to the list; closing the panel cancels as well.
        dock_power_confirm_.reset();
        if (hwnd_) KillTimer(hwnd_, kTimerDockPowerCountdown);
        hovered_action_id_.clear();
        Render();
        return true;
    }
    if (cmd == "power-confirm") {
        if (dock_power_confirm_) RunDockPowerAction(*dock_power_confirm_);
        return true;
    }
    if (cmd.starts_with("app-mute:")) {
        // An app's icon in the 应用 rows: mute it, or unmute it.
        const std::wstring key = ipc::Utf8ToWide(cmd.substr(9));
        for (auto& a : dock_panel_snap_.audio_apps) {
            if (a.key == key) a.muted = !a.muted;
        }
        if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
        Render();
        return true;
    }
    if (cmd == "vol-mute") {
        dock_panel_snap_.muted = !dock_panel_snap_.muted;
        if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
        Render();
        return true;
    }
    // Pin toggle, power mode switch, audio device switch, IME toggle keep panel responsive or dismiss appropriately
    const bool dismiss_after = cmd.starts_with("uri:") || cmd.starts_with("tray-open:") ||
                               cmd == "notif-center" || cmd.starts_with("tray-unpin:") ||
                               cmd.starts_with("ime-hkl:");
    if (cmd.starts_with("tray-pin:")) {
        const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 9));
        if (idx < dock_panel_snap_.tray_apps.size()) {
            dock_panel_snap_.tray_apps[idx].pinned = !dock_panel_snap_.tray_apps[idx].pinned;
        }
    } else if (cmd.starts_with("pwr:")) {
        dock_panel_snap_.power_mode = static_cast<uint8_t>(std::clamp(std::atoi(cmd.c_str() + 4), 0, 2));
        dock_panel_snap_.power_plan_name = (dock_panel_snap_.power_mode == 0) ? L"节能"
                                         : (dock_panel_snap_.power_mode == 2) ? L"性能" : L"平衡";
    } else if (cmd.starts_with("audio-dev:")) {
        const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 10));
        for (size_t i = 0; i < dock_panel_snap_.audio_devices.size(); ++i) {
            dock_panel_snap_.audio_devices[i].is_default = (i == idx);
        }
    } else if (cmd == "ime-toggle") {
        dock_panel_snap_.ime_chinese = !dock_panel_snap_.ime_chinese;
        dock_panel_snap_.ime_badge = dock_panel_snap_.ime_chinese ? L"中" : L"英";
    }
    if (dismiss_after) Dismiss();
    if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
    if (!dismiss_after && active_kind_ == OverlayKind::DockSystemPanel) Render();
    return true;
}

int DesktopOverlayController::DockPowerSecondsLeft() const noexcept {
    const uint64_t now = GetTickCount64();
    if (dock_power_deadline_ms_ <= now) return 0;
    return static_cast<int>((dock_power_deadline_ms_ - now + 999) / 1000);
}

// The panel closes first, then the host runs it ("power-run:<key>").
void DesktopOverlayController::RunDockPowerAction(live::SystemPowerAction action) {
    const std::string cmd = "power-run:" + std::string(live::SystemPowerActionKey(action));
    Dismiss();
    if (callbacks_.on_dock_panel_action) callbacks_.on_dock_panel_action(cmd);
}

void DesktopOverlayController::DrawDockVolumeOsd(ID2D1DeviceContext* dc, float ox, float oy) {
    const float w = static_cast<float>(card_w_);
    const float h = static_cast<float>(card_h_);
    const bool light_ink = dock_panel_light_ink_;
    auto& glass = BeginDesktopControls(ui_painter_, dc, light_ink);
    const uint32_t pri = light_ink ? 0xF5FFFFFFu : 0xF01D1D1Fu;
    const uint32_t dim = light_ink ? 0x4CFFFFFFu : 0x38000000u;
    const uint32_t track = light_ink ? 0x2AFFFFFFu : 0x1E000000u;

    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    ComPtr<ID2D1StrokeStyle> round;
    if (fac) {
        fac->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
            nullptr, 0, &round);
    }

    const float cy = oy + h * 0.5f;
    DrawSmallSpeaker(fac.Get(), dc, Brush(dc, pri), round.Get(), ox + 22.0f, cy,
                     dock_osd_volume_pct_, dock_osd_muted_, pri, dim);

    const float bx0 = ox + 40.0f;
    const float bx1 = ox + w - 48.0f;
    const float bh = 6.0f;
    const float frac = dock_osd_muted_ ? 0.0f : std::clamp(static_cast<float>(dock_osd_volume_pct_) / 100.0f, 0.0f, 1.0f);
    const D2D1_RECT_F meter{bx0, cy - bh * 0.5f, bx1, cy + bh * 0.5f};
    if (!DesktopMeter(glass, meter, light_ink ? 0xFFF5FAFFu : accent_argb_, frac)) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(meter, 3.0f, 3.0f), Brush(dc, track));
        if (frac > 0.0f) {
            const float fw = std::max(bh, (bx1 - bx0) * frac);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx0, cy - bh * 0.5f, bx0 + fw, cy + bh * 0.5f), 3.0f, 3.0f),
                                     Brush(dc, light_ink ? 0xF5FFFFFFu : accent_argb_));
        }
    }

    const std::wstring val = dock_osd_muted_ ? L"静音" : (std::to_wstring(dock_osd_volume_pct_) + L"%");
    detail_text_.DrawText(dwrite_.Get(), dc, val.c_str(), static_cast<UINT32>(val.size()),
                          fmt_small_right_.Get(),
                          D2D1::RectF(ox + w - 46.0f, oy + 10.0f, ox + w - 12.0f, oy + h - 8.0f),
                          Brush(dc, dock_osd_muted_ ? 0xFFFF453Au : pri));
}

void DesktopOverlayController::DrawDockSystemPanel(ID2D1DeviceContext* dc, float ox, float oy) {
    const float w = static_cast<float>(card_w_);
    const float h = static_cast<float>(card_h_);
    const bool light_ink = dock_panel_light_ink_;
    auto& glass = BeginDesktopControls(ui_painter_, dc, light_ink);
    const uint32_t pri = light_ink ? 0xF8FFFFFFu : 0xF21D1D1Fu;
    const uint32_t sec = light_ink ? 0xB4FFFFFFu : 0x9E26303Eu;
    const uint32_t dim = light_ink ? 0x52FFFFFFu : 0x42000000u;
    const uint32_t line = light_ink ? 0x26FFFFFFu : 0x1A000000u;
    const uint32_t hover_bg = light_ink ? 0x24FFFFFFu : 0x14000000u;
    const uint32_t chip_bg = light_ink ? 0x1AFFFFFFu : 0x10000000u;
    // The selected lens is blue already. Keep small labels and ticks legible
    // instead of painting the bright accent over a similarly bright surface.
    const uint32_t selected_ink = glass.Active() ? (light_ink ? 0xFFE0F3FFu : 0xFF123E71u) : accent_argb_;

    ComPtr<ID2D1Factory> fac;
    dc->GetFactory(&fac);
    ComPtr<ID2D1StrokeStyle> round;
    if (fac) {
        fac->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
            nullptr, 0, &round);
    }

    auto text = [&](const std::wstring& s, IDWriteTextFormat* f, float l, float t, float r, float b, uint32_t col) {
        if (!s.empty() && f && r > l) {
            detail_text_.DrawText(dwrite_.Get(), dc, s.c_str(), static_cast<UINT32>(s.size()), f,
                                  D2D1::RectF(ox + l, oy + t, ox + r, oy + b), Brush(dc, col));
        }
    };
    auto centered = [&](const std::wstring& s, IDWriteTextFormat* f, float l, float t, float r, float b, uint32_t col) {
        if (!s.empty() && f && r > l) {
            const auto prev = f->GetTextAlignment();
            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            text(s, f, l, t, r, b, col);
            f->SetTextAlignment(prev);
        }
    };
    auto right_aligned = [&](const std::wstring& s, IDWriteTextFormat* f, float l, float t, float r, float b, uint32_t col) {
        if (!s.empty() && f && r > l) {
            const auto prev = f->GetTextAlignment();
            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            text(s, f, l, t, r, b, col);
            f->SetTextAlignment(prev);
        }
    };
    auto hline = [&](float y) {
        dc->FillRectangle(D2D1::RectF(ox + 14.0f, oy + y, ox + w - 14.0f, oy + y + 1.0f), Brush(dc, line));
    };
    auto footer_link = [&](const std::wstring& label, const std::string& act) {
        const float fy = h - 42.0f;
        hline(fy - 4.0f);
        const D2D1_RECT_F rc = D2D1::RectF(ox + 8.0f, oy + fy, ox + w - 8.0f, oy + h - 8.0f);
        if (hovered_action_id_ == act && !DesktopRow(glass, rc, true)) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rc, 9.0f, 9.0f), Brush(dc, hover_bg));
        }
        text(label, fmt_small_.Get(), 16.0f, fy + 8.0f, w - 34.0f, h - 10.0f, sec);
        // Subtle right chevron ›
        const float cx = ox + w - 20.0f, cy = oy + fy + 16.0f;
        dc->DrawLine(D2D1::Point2F(cx - 2.0f, cy - 4.0f), D2D1::Point2F(cx + 2.2f, cy), Brush(dc, sec), 1.4f, round.Get());
        dc->DrawLine(D2D1::Point2F(cx + 2.2f, cy), D2D1::Point2F(cx - 2.0f, cy + 4.0f), Brush(dc, sec), 1.4f, round.Get());
        click_regions_.push_back({act, RECT{8, static_cast<LONG>(fy), static_cast<LONG>(w - 8.0f), static_cast<LONG>(h - 8.0f)}});
    };

    const auto& snap = dock_panel_snap_;

    switch (dock_panel_kind_) {
    case DockPanelKind::TrayOverflow: {
        // Apps asking for attention come first (their click actions keep the real tray index), and
        // the header says who they are instead of the pinning hint.
        auto wants_attention = [&](const live::DockTrayApp& a) {
            return !a.key.empty() && std::find(dock_panel_attention_keys_.begin(), dock_panel_attention_keys_.end(),
                                               a.key) != dock_panel_attention_keys_.end();
        };
        std::vector<size_t> order(snap.tray_apps.size());
        for (size_t k = 0; k < order.size(); ++k) order[k] = k;
        std::stable_partition(order.begin(), order.end(), [&](size_t k) { return wants_attention(snap.tray_apps[k]); });
        std::wstring callers;
        int caller_count = 0;
        for (size_t k : order) {
            if (!wants_attention(snap.tray_apps[k])) break;
            if (++caller_count <= 2) callers += (callers.empty() ? L"" : L"、") + snap.tray_apps[k].title;
        }
        text(L"托盘图标", fmt_body_semi_.Get(), 16.0f, 14.0f, 140.0f, 36.0f, pri);
        if (caller_count > 0) {
            if (caller_count > 2) callers += L" 等";
            text(callers + L" 有新消息", fmt_small_right_.Get(), 104.0f, 16.0f, w - 16.0f, 34.0f, 0xFFFF453Au);
        } else {
            text(L"点右上角圆点固定到程序坞", fmt_small_right_.Get(), 130.0f, 16.0f, w - 16.0f, 34.0f, sec);
        }
        hline(42.0f);

        const size_t n = std::min<size_t>(snap.tray_apps.size(), 12);
        if (n == 0) {
            centered(L"当前没有常驻托盘应用", fmt_small_.Get(), 16.0f, 68.0f, w - 16.0f, 92.0f, sec);
        } else {
            const float gx = 12.0f;
            const float gy = 50.0f;
            const float cw = (w - 24.0f) / 4.0f;
            const float ch = 68.0f;
            for (size_t pos = 0; pos < n; ++pos) {
                const size_t i = order[pos];
                const auto& app = snap.tray_apps[i];
                const int col = static_cast<int>(pos % 4);
                const int row = static_cast<int>(pos / 4);
                const float cl = gx + cw * static_cast<float>(col) + 2.0f;
                const float ct = gy + ch * static_cast<float>(row) + 2.0f;
                const float cr = cl + cw - 4.0f;
                const float cb = ct + ch - 4.0f;

                const std::string open_act = "dk:tray-open:" + std::to_string(i);
                const std::string pin_act = "dk:tray-pin:" + std::to_string(i);
                const bool hot = (hovered_action_id_ == open_act || hovered_action_id_ == pin_act);
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + cl, oy + ct, ox + cr, oy + cb), 11.0f, 11.0f),
                                         Brush(dc, hot ? hover_bg : chip_bg));

                const float icx = (cl + cr) * 0.5f;
                const float icy = ct + 23.0f;
                const D2D1_RECT_F ir{ox + icx - 14.0f, oy + icy - 14.0f, ox + icx + 14.0f, oy + icy + 14.0f};
                if (ID2D1Bitmap* bmp = GetOrLoadDockTrayIcon(dc, app.exe_path, app.hwnd)) {
                    dc->DrawBitmap(bmp, &ir, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                } else {
                    const D2D1_RECT_F sr{ox + icx - 13.0f, oy + icy - 13.0f, ox + icx + 13.0f, oy + icy + 13.0f};
                    const uint32_t bg = app.accent_argb ? app.accent_argb : 0xFF0A84FFu;
                    dc->FillRoundedRectangle(D2D1::RoundedRect(sr, 7.0f, 7.0f), Brush(dc, bg));
                    centered(FirstVisiblePanelChar(app.title), fmt_body_semi_.Get(),
                             icx - 13.0f, icy - 9.0f, icx + 13.0f, icy + 11.0f, 0xFFFFFFFFu);
                }

                if (app.badge_count > 0 || wants_attention(app)) {
                    const D2D1_RECT_F br_rc{ir.right - 6.0f, ir.top - 4.0f, ir.right + 6.0f, ir.top + 8.0f};
                    dc->FillRoundedRectangle(D2D1::RoundedRect(br_rc, 6.0f, 6.0f), Brush(dc, 0xFFFFFFFFu));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(br_rc.left + 1.5f, br_rc.top + 1.5f, br_rc.right - 1.5f,
                                                                           br_rc.bottom - 1.5f), 4.5f, 4.5f),
                                             Brush(dc, 0xFFFF3B30u));
                }

                centered(app.title, fmt_small_.Get(), cl + 2.0f, ct + 42.0f, cr - 2.0f, cb - 2.0f, pri);

                // Interactive pin dot at top-right of cell (accent blue when pinned)
                const float px = cr - 9.0f;
                const float py = ct + 9.0f;
                if (app.pinned) {
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + px, oy + py), 5.5f, 5.5f), Brush(dc, accent_argb_));
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + px, oy + py), 2.0f, 2.0f), Brush(dc, 0xFFFFFFFFu));
                } else {
                    dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ox + px, oy + py), 4.8f, 4.8f), Brush(dc, dim), 1.3f);
                }

                // Register pin dot region BEFORE cell body so clicking pin takes priority
                click_regions_.push_back({pin_act, RECT{static_cast<LONG>(cr - 18.0f), static_cast<LONG>(ct),
                                                        static_cast<LONG>(cr), static_cast<LONG>(ct + 18.0f)}});
                click_regions_.push_back({open_act, RECT{static_cast<LONG>(cl), static_cast<LONG>(ct),
                                                         static_cast<LONG>(cr), static_cast<LONG>(cb)}});
            }
        }
        footer_link(L"任务栏和托盘设置…", "dk:uri:ms-settings:taskbar");
        break;
    }

    case DockPanelKind::TrayAppMenu: {
        const bool valid_idx = (dock_panel_tray_index_ >= 0 &&
                                static_cast<size_t>(dock_panel_tray_index_) < snap.tray_apps.size());
        const live::DockTrayApp* app_ptr = valid_idx ? &snap.tray_apps[static_cast<size_t>(dock_panel_tray_index_)] : nullptr;
        const std::wstring title = app_ptr ? app_ptr->title : L"托盘应用";
        const uint32_t accent_bg = (app_ptr && app_ptr->accent_argb) ? app_ptr->accent_argb : accent_argb_;
        const D2D1_RECT_F hdr_ir{ox + 14.0f, oy + 12.0f, ox + 36.0f, oy + 34.0f};
        if (ID2D1Bitmap* bmp = app_ptr ? GetOrLoadDockTrayIcon(dc, app_ptr->exe_path, app_ptr->hwnd) : nullptr) {
            dc->DrawBitmap(bmp, &hdr_ir, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
        } else {
            dc->FillRoundedRectangle(D2D1::RoundedRect(hdr_ir, 6.0f, 6.0f), Brush(dc, accent_bg));
            centered(FirstVisiblePanelChar(title), fmt_small_.Get(), 14.0f, 15.0f, 36.0f, 33.0f, 0xFFFFFFFFu);
        }
        text(title, fmt_body_semi_.Get(), 44.0f, 13.0f, w - 14.0f, 35.0f, pri);
        hline(44.0f);

        auto menu_item = [&](float y, const std::wstring& lbl, const std::string& act) {
            const D2D1_RECT_F r{ox + 8.0f, oy + y, ox + w - 8.0f, oy + y + 34.0f};
            if (hovered_action_id_ == act && !DesktopRow(glass, r, true)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f, 8.0f), Brush(dc, hover_bg));
            }
            text(lbl, fmt_body_.Get(), 16.0f, y + 7.0f, w - 16.0f, y + 29.0f, pri);
            click_regions_.push_back({act, RECT{8, static_cast<LONG>(y), static_cast<LONG>(w - 8.0f), static_cast<LONG>(y + 34.0f)}});
        };
        const std::string idx_s = std::to_string(std::max(0, dock_panel_tray_index_));
        menu_item(50.0f, L"打开或激活窗口", "dk:tray-open:" + idx_s);
        menu_item(86.0f, L"不在程序坞上显示", "dk:tray-unpin:" + idx_s);
        footer_link(L"任务栏和托盘设置…", "dk:uri:ms-settings:taskbar");
        break;
    }

    case DockPanelKind::Ime: {
        text(L"输入法", fmt_body_semi_.Get(), 16.0f, 14.0f, 140.0f, 36.0f, pri);
        const std::string tog = "dk:ime-toggle";
        const D2D1_RECT_F pill{ox + w - 104.0f, oy + 12.0f, ox + w - 14.0f, oy + 36.0f};
        if (!glass.Draw(ui::GlassPart::Command, pill, hovered_action_id_ == tog)) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(pill, 12.0f, 12.0f),
                                     Brush(dc, hovered_action_id_ == tog ? accent_argb_ : chip_bg,
                                           hovered_action_id_ == tog ? 0.32f : 1.0f));
        }
        centered(snap.ime_chinese ? L"当前：中" : L"当前：英", fmt_small_.Get(), w - 104.0f, 16.0f, w - 14.0f, 34.0f, pri);
        click_regions_.push_back({tog, RECT{static_cast<LONG>(w - 104.0f), 12, static_cast<LONG>(w - 14.0f), 36}});
        hline(44.0f);

        float y = 52.0f;
        const size_t n = std::min<size_t>(snap.ime_layouts.size(), 6);
        for (size_t i = 0; i < n; ++i) {
            const auto& ly = snap.ime_layouts[i];
            const std::string act = "dk:ime-hkl:" + std::to_string(ly.hkl_raw);
            const D2D1_RECT_F r{ox + 8.0f, oy + y, ox + w - 8.0f, oy + y + 40.0f};
            if ((hovered_action_id_ == act || ly.active) && !DesktopRow(glass, r, hovered_action_id_ == act, ly.active)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f),
                                         Brush(dc, ly.active ? accent_argb_ : hover_bg, ly.active ? 0.22f : 1.0f));
            }
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + 16.0f, oy + y + 7.0f, ox + 42.0f, oy + y + 33.0f), 7.0f, 7.0f),
                                     Brush(dc, ly.active ? accent_argb_ : chip_bg));
            centered(ly.short_code, fmt_small_.Get(), 16.0f, y + 11.0f, 42.0f, y + 30.0f, ly.active ? 0xFFFFFFFFu : pri);
            text(ly.name, fmt_body_.Get(), 50.0f, y + 4.0f, w - 38.0f, y + 22.0f, pri);
            text(ly.sub, fmt_small_.Get(), 50.0f, y + 22.0f, w - 38.0f, y + 38.0f, sec);
            if (ly.active) DrawSmallCheck(dc, Brush(dc, selected_ink), round.Get(), ox + w - 24.0f, oy + y + 20.0f, selected_ink);
            click_regions_.push_back({act, RECT{8, static_cast<LONG>(y), static_cast<LONG>(w - 8.0f), static_cast<LONG>(y + 40.0f)}});
            y += 44.0f;
        }
        footer_link(L"Win+空格 切换输入法 · 语言设置…", "dk:uri:ms-settings:regionlanguage");
        break;
    }

    case DockPanelKind::Wifi: {
        const bool wired_only = snap.ethernet_connected && !snap.wifi_available;
        const wchar_t* hdr_title = wired_only ? L"以太网" : (snap.ethernet_connected ? L"网络" : L"Wi-Fi");
        text(hdr_title, fmt_body_semi_.Get(), 16.0f, 14.0f, 130.0f, 36.0f, pri);
        if (snap.wifi_connected) {
            const std::string dis = "dk:wifi-disconnect";
            const D2D1_RECT_F pill{ox + w - 76.0f, oy + 12.0f, ox + w - 14.0f, oy + 36.0f};
            if (!glass.Draw(ui::GlassPart::Command, pill, hovered_action_id_ == dis)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(pill, 12.0f, 12.0f),
                                         Brush(dc, hovered_action_id_ == dis ? hover_bg : chip_bg));
            }
            centered(L"断开", fmt_small_.Get(), w - 76.0f, 16.0f, w - 14.0f, 34.0f, pri);
            click_regions_.push_back({dis, RECT{static_cast<LONG>(w - 76.0f), 12, static_cast<LONG>(w - 14.0f), 36}});
        } else if (snap.ethernet_connected) {
            text(L"已连接", fmt_small_right_.Get(), 130.0f, 16.0f, w - 16.0f, 34.0f, 0xFF30D158u);
        } else {
            text(snap.wifi_available ? (snap.wifi_enabled ? L"未连接" : L"已关闭") : L"未连接",
                 fmt_small_right_.Get(), 120.0f, 16.0f, w - 16.0f, 34.0f, sec);
        }
        hline(44.0f);

        float y = 52.0f;
        if (snap.ethernet_connected) {
            // Crisp wired Ethernet status card
            const D2D1_RECT_F card{ox + 12.0f, oy + y, ox + w - 12.0f, oy + y + 54.0f};
            if (!glass.Draw(ui::GlassPart::Shelf, card)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(card, 11.0f, 11.0f), Brush(dc, chip_bg));
                dc->DrawRoundedRectangle(D2D1::RoundedRect(card, 11.0f, 11.0f), Brush(dc, line), 0.9f);
            }
            DrawSmallEthernetGlyph(fac.Get(), dc, Brush(dc, pri), round.Get(),
                                   ox + 34.0f, oy + y + 27.0f, true, pri, dim);
            const std::wstring ename = snap.ethernet_name.empty() ? L"以太网" : snap.ethernet_name;
            text(ename, fmt_body_semi_.Get(), 56.0f, y + 8.0f, w - 82.0f, y + 28.0f, pri);
            const uint32_t badge_col = light_ink ? 0xFF7CE0FFu : 0xFF0067C0u;
            text(L"有线连接", fmt_small_right_.Get(), w - 88.0f, y + 10.0f, w - 20.0f, y + 26.0f, badge_col);
            std::wstring sub = snap.ethernet_desc;
            if (!wired_only && !snap.ethernet_speed.empty()) {
                sub = sub.empty() ? snap.ethernet_speed : (sub + L" · " + snap.ethernet_speed);
            }
            if (sub.empty()) sub = L"已接入局域网与互联网";
            text(sub, fmt_small_.Get(), 56.0f, y + 30.0f, w - 20.0f, y + 48.0f, sec);
            y += 62.0f;

            if (wired_only) {
                auto kv_row = [&](const wchar_t* k, const std::wstring& v) {
                    if (v.empty()) return;
                    text(k, fmt_small_.Get(), 16.0f, y + 2.0f, 110.0f, y + 20.0f, sec);
                    text(v, fmt_small_right_.Get(), 110.0f, y + 2.0f, w - 16.0f, y + 20.0f, pri);
                    y += 22.0f;
                };
                kv_row(L"链路速率", snap.ethernet_speed.empty() ? L"自动协商" : snap.ethernet_speed);
                kv_row(L"IPv4 地址", snap.ethernet_ipv4.empty() ? L"—" : snap.ethernet_ipv4);
            } else {
                hline(y + 2.0f);
                text(L"Wi-Fi 网络", fmt_small_.Get(), 16.0f, y + 8.0f, w - 16.0f, y + 24.0f, sec);
                y += 28.0f;
            }
        }

        if (!wired_only) {
            const size_t max_nets = snap.ethernet_connected ? 5u : 6u;
            const size_t n = std::min<size_t>(snap.wifi_networks.size(), max_nets);
            if (n == 0) {
                centered(snap.wifi_available ? L"未扫描到附近的 Wi-Fi 网络" : L"当前未连接到有线或无线网络",
                         fmt_small_.Get(), 16.0f, y + 6.0f, w - 16.0f, y + 32.0f, sec);
            } else {
                for (size_t i = 0; i < n; ++i) {
                    const auto& net = snap.wifi_networks[i];
                    const std::string act = "dk:wifi-conn:" + std::to_string(i);
                    const D2D1_RECT_F r{ox + 8.0f, oy + y, ox + w - 8.0f, oy + y + 36.0f};
                    if ((hovered_action_id_ == act || net.connected) && !DesktopRow(glass, r, hovered_action_id_ == act, net.connected)) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f),
                                                 Brush(dc, net.connected ? accent_argb_ : hover_bg, net.connected ? 0.22f : 1.0f));
                    }
                    DrawSmallWifiBars(dc, Brush(dc, pri), ox + 18.0f, oy + y + 18.0f, net.bars,
                                      net.connected ? selected_ink : pri, dim);
                    text(net.ssid, net.connected ? fmt_body_semi_.Get() : fmt_body_.Get(), 40.0f, y + 8.0f, w - 86.0f, y + 29.0f, pri);
                    const std::wstring right = net.connected ? L"已连接" : (net.secured ? L"加密" : L"开放");
                    text(right, fmt_small_right_.Get(), w - 90.0f, y + 10.0f, w - 16.0f, y + 28.0f,
                         net.connected ? selected_ink : sec);
                    click_regions_.push_back({act, RECT{8, static_cast<LONG>(y), static_cast<LONG>(w - 8.0f), static_cast<LONG>(y + 36.0f)}});
                    y += 40.0f;
                }
            }
        }
        footer_link(L"网络和 Internet 设置…", wired_only ? "dk:uri:ms-settings:network-ethernet" : "dk:uri:ms-settings:network-wifi");
        break;
    }

    case DockPanelKind::Volume: {
        text(L"声音", fmt_body_semi_.Get(), 16.0f, 14.0f, 120.0f, 36.0f, pri);
        const std::wstring pct_s = snap.muted ? L"静音" : (std::to_wstring(snap.volume_pct) + L"%");
        right_aligned(pct_s, fmt_body_semi_.Get(), w - 96.0f, 14.0f, w - 16.0f, 36.0f, snap.muted ? 0xFFFF453Au : pri);

        // Interactive draggable glass volume pill (desktop_widgets_redesign.html .vol-bar)
        const float bar_l = 16.0f;
        const float bar_t = 46.0f;
        const float bar_r = w - 16.0f;
        const float bar_b = 78.0f;
        const float bar_h = bar_b - bar_t;
        const D2D1_RECT_F pill{ox + bar_l, oy + bar_t, ox + bar_r, oy + bar_b};
        const bool glass_track = glass.Draw(ui::GlassPart::Field, pill, dock_vol_dragging_);
        if (!glass_track)
            dc->FillRoundedRectangle(D2D1::RoundedRect(pill, bar_h * 0.5f, bar_h * 0.5f), Brush(dc, chip_bg));

        const float track_l = bar_l + 36.0f;
        const float track_r = bar_r - 6.0f;
        dock_vol_track_ = RECT{static_cast<LONG>(track_l), static_cast<LONG>(bar_t),
                               static_cast<LONG>(track_r), static_cast<LONG>(bar_b)};

        const float frac = snap.muted ? 0.0f : std::clamp(static_cast<float>(snap.volume_pct) / 100.0f, 0.0f, 1.0f);
        if (frac > 0.005f) {
            const float fill_r = bar_l + 32.0f + (bar_r - bar_l - 32.0f) * frac;
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + bar_l, oy + bar_t, ox + fill_r, oy + bar_b),
                                                       bar_h * 0.5f, bar_h * 0.5f),
                                     Brush(dc, light_ink ? 0xE6FFFFFFu : accent_argb_, light_ink ? 0.90f : 0.88f));
        }
        if (!glass_track)
            dc->DrawRoundedRectangle(D2D1::RoundedRect(pill, bar_h * 0.5f, bar_h * 0.5f), Brush(dc, line), 1.0f);

        // Mute button embedded at left of pill
        const uint32_t spk_ink = (!snap.muted && frac > 0.01f && light_ink) ? 0xFF1A1E28u
                               : (!snap.muted && frac > 0.01f && !light_ink) ? 0xFFFFFFFFu : pri;
        DrawSmallSpeaker(fac.Get(), dc, Brush(dc, spk_ink), round.Get(), ox + bar_l + 18.0f, oy + bar_t + bar_h * 0.5f,
                         snap.volume_pct, snap.muted, spk_ink, dim);
        click_regions_.push_back({"dk:vol-mute", RECT{static_cast<LONG>(bar_l), static_cast<LONG>(bar_t),
                                                      static_cast<LONG>(bar_l + 34.0f), static_cast<LONG>(bar_b)}});

        // 应用: each program with sound, its own level (a slider) and mute (its icon).
        dock_app_tracks_.clear();
        float sec_top = 92.0f;
        const size_t apps_n = std::min(snap.audio_apps.size(), live::kDockAudioAppRows);
        if (apps_n > 0) {
            hline(sec_top);
            text(l10n::Get(l10n::StringId::DockVolumeApps), fmt_small_.Get(), 16.0f, sec_top + 8.0f, w - 16.0f, sec_top + 26.0f, sec);
            float ay = sec_top + 30.0f;
            for (size_t i = 0; i < apps_n; ++i) {
                const auto& app = snap.audio_apps[i];
                const float cy = ay + kAudioAppRowH * 0.5f;
                const std::string mute_act = "dk:app-mute:" + ipc::WideToUtf8(app.key);
                const D2D1_RECT_F icon_hit{ox + 10.0f, oy + cy - 15.0f, ox + 40.0f, oy + cy + 15.0f};
                if (hovered_action_id_ == mute_act && !DesktopRow(glass, icon_hit, true)) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(icon_hit, 8.0f, 8.0f), Brush(dc, hover_bg));
                }
                ID2D1Bitmap* bmp = app.system ? nullptr : GetOrLoadDockTrayIcon(dc, app.exe_path, nullptr);
                if (bmp) {
                    const D2D1_RECT_F ir{ox + 15.0f, oy + cy - 10.0f, ox + 35.0f, oy + cy + 10.0f};
                    dc->DrawBitmap(bmp, &ir, app.muted ? 0.35f : 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr);
                    if (app.muted) {
                        // Muted: a red stroke across the icon.
                        dc->DrawLine(D2D1::Point2F(ox + 15.5f, oy + cy + 9.5f), D2D1::Point2F(ox + 34.5f, oy + cy - 9.5f),
                                     Brush(dc, 0xFFFF453Au), 2.0f, round.Get());
                    }
                } else {
                    DrawSmallSpeaker(fac.Get(), dc, Brush(dc, pri), round.Get(), ox + 25.0f, oy + cy, app.pct, app.muted, pri, dim);
                }
                click_regions_.push_back({mute_act, RECT{10, static_cast<LONG>(cy - 15.0f), 40, static_cast<LONG>(cy + 15.0f)}});

                const std::wstring name = app.system ? l10n::Get(l10n::StringId::DockSystemSounds) : app.name;
                text(FitAudioAppName(name, 6.4f), fmt_body_.Get(), 46.0f, cy - 10.0f, 138.0f, cy + 10.0f, app.muted ? sec : pri);

                // The slider: a thin track, filled up to the level, and a knob.
                const float tl = 144.0f, tr = w - 58.0f;
                // Muted keeps the knob at the level it returns to; the fill goes grey.
                const float frac_a = std::clamp(static_cast<float>(app.pct) / 100.0f, 0.0f, 1.0f);
                const bool held = dock_app_drag_key_ == app.key;
                // Pulse's slider has a 16.5 DIP end cap at 25 DIP tall. Preserve the
                // original pointer endpoints (tl, tr) even on fractional DPI displays.
                constexpr float slider_h = 15.0f, end_cap = 16.5f * slider_h / 25.0f;
                const D2D1_RECT_F slider{ox + tl - end_cap, oy + cy - slider_h * 0.5f,
                                         ox + tr + end_cap, oy + cy + slider_h * 0.5f};
                const auto slider_ink = ArgbColor(app.muted ? (light_ink ? 0xFF9DA9B7u : 0xFF697788u) : accent_argb_);
                if (!glass.Widget(ui::GlassWidget::Slider, slider, {.pressed = held}, slider_ink, frac_a)) {
                    const float kx = tl + (tr - tl) * frac_a;
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + tl, oy + cy - 2.0f, ox + tr, oy + cy + 2.0f), 2.0f, 2.0f),
                                             Brush(dc, chip_bg));
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + tl, oy + cy - 2.0f, ox + tr, oy + cy + 2.0f), 2.0f, 2.0f),
                                             Brush(dc, line));
                    if (frac_a > 0.0f) {
                        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + tl, oy + cy - 2.0f, ox + kx, oy + cy + 2.0f), 2.0f, 2.0f),
                                                 app.muted ? Brush(dc, dim)
                                                           : Brush(dc, light_ink ? 0xE6FFFFFFu : accent_argb_, light_ink ? 0.90f : 0.88f));
                    }
                    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + kx, oy + cy), held ? 7.0f : 6.0f, held ? 7.0f : 6.0f),
                                    Brush(dc, light_ink ? 0xFFF5F5F7u : 0xFFFFFFFFu));
                    dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ox + kx, oy + cy), held ? 7.0f : 6.0f, held ? 7.0f : 6.0f),
                                    Brush(dc, light_ink ? 0x33000000u : 0x2A000000u), 1.0f);
                }
                dock_app_tracks_.push_back({app.key, RECT{static_cast<LONG>(tl), static_cast<LONG>(ay + 2.0f),
                                                          static_cast<LONG>(tr), static_cast<LONG>(ay + kAudioAppRowH - 2.0f)}});

                right_aligned(app.muted ? std::wstring(L"静音") : (std::to_wstring(app.pct) + L"%"), fmt_small_right_.Get(),
                              w - 54.0f, cy - 9.0f, w - 16.0f, cy + 9.0f, app.muted ? 0xFFFF453Au : sec);
                ay += kAudioAppRowH;
            }
            sec_top = ay + 4.0f;
        }
        hline(sec_top);
        text(L"输出设备", fmt_small_.Get(), 16.0f, sec_top + 8.0f, w - 16.0f, sec_top + 26.0f, sec);

        float y = sec_top + 30.0f;
        const size_t n = std::min<size_t>(snap.audio_devices.size(), 5);
        for (size_t i = 0; i < n; ++i) {
            const auto& dev = snap.audio_devices[i];
            const std::string act = "dk:audio-dev:" + std::to_string(i);
            const D2D1_RECT_F r{ox + 8.0f, oy + y, ox + w - 8.0f, oy + y + 34.0f};
            if ((hovered_action_id_ == act || dev.is_default) && !DesktopRow(glass, r, hovered_action_id_ == act, dev.is_default)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f),
                                         Brush(dc, dev.is_default ? accent_argb_ : hover_bg, dev.is_default ? 0.16f : 1.0f));
            }
            text(dev.name, dev.is_default ? fmt_body_semi_.Get() : fmt_body_.Get(), 16.0f, y + 7.0f, w - 38.0f, y + 28.0f, pri);
            if (dev.is_default) DrawSmallCheck(dc, Brush(dc, selected_ink), round.Get(), ox + w - 24.0f, oy + y + 17.0f, selected_ink);
            click_regions_.push_back({act, RECT{8, static_cast<LONG>(y), static_cast<LONG>(w - 8.0f), static_cast<LONG>(y + 34.0f)}});
            y += 38.0f;
        }
        footer_link(L"音量合成器…", "dk:uri:ms-settings:apps-volume");
        break;
    }

    case DockPanelKind::Bluetooth: {
        text(L"蓝牙", fmt_body_semi_.Get(), 16.0f, 14.0f, 140.0f, 36.0f, pri);
        text(snap.bt_enabled ? L"已开启" : L"未开启", fmt_small_right_.Get(), 140.0f, 16.0f, w - 16.0f, 34.0f,
             snap.bt_enabled ? accent_argb_ : sec);
        hline(44.0f);

        float y = 52.0f;
        const size_t n = std::min<size_t>(snap.bt_devices.size(), 6);
        if (n == 0) {
            centered(L"暂无已配对的蓝牙设备", fmt_small_.Get(), 16.0f, y + 8.0f, w - 16.0f, y + 34.0f, sec);
        } else {
            for (size_t i = 0; i < n; ++i) {
                const auto& d = snap.bt_devices[i];
                const D2D1_RECT_F r{ox + 8.0f, oy + y, ox + w - 8.0f, oy + y + 38.0f};
                if (d.connected) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), Brush(dc, chip_bg));
                }
                const wchar_t* badge = (d.kind == 1) ? L"耳" : (d.kind == 2) ? L"鼠" : (d.kind == 3) ? L"键" : L"蓝";
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + 16.0f, oy + y + 7.0f, ox + 40.0f, oy + y + 31.0f), 7.0f, 7.0f),
                                         Brush(dc, d.connected ? accent_argb_ : chip_bg, d.connected ? 0.24f : 1.0f));
                centered(badge, fmt_small_.Get(), 16.0f, y + 10.0f, 40.0f, y + 29.0f, d.connected ? accent_argb_ : sec);
                text(d.name, fmt_body_.Get(), 48.0f, y + 4.0f, w - 68.0f, y + 22.0f, pri);
                text(d.connected ? L"已连接" : L"已配对", fmt_small_.Get(), 48.0f, y + 21.0f, w - 68.0f, y + 37.0f, sec);
                if (d.battery_pct >= 0) {
                    const uint32_t bc = (d.battery_pct <= static_cast<int>(dock_panel_battery_low_pct_)) ? 0xFFFF453Au : pri;
                    text(std::to_wstring(d.battery_pct) + L"%", fmt_small_right_.Get(), w - 64.0f, y + 11.0f, w - 16.0f, y + 29.0f, bc);
                }
                y += 42.0f;
            }
        }
        footer_link(L"添加蓝牙或其他设备…", "dk:uri:ms-settings:bluetooth");
        break;
    }

    case DockPanelKind::Battery: {
        const uint32_t bat_col = snap.battery_charging ? 0xFF30D158u
                               : (snap.battery_pct <= static_cast<int>(dock_panel_battery_low_pct_) ? 0xFFFF453Au : pri);
        text(L"电池", fmt_body_semi_.Get(), 16.0f, 14.0f, 120.0f, 36.0f, pri);
        right_aligned(std::to_wstring(snap.battery_pct) + L"%", fmt_title_.Get(), w - 108.0f, 10.0f, w - 16.0f, 40.0f, bat_col);
        std::wstring sub = snap.battery_charging ? L"正在充电 · 已接通电源" : L"使用电池供电";
        if (!snap.battery_charging && snap.battery_remaining_min > 0) {
            wchar_t rb[48]{};
            std::swprintf(rb, ARRAYSIZE(rb), L"预计剩余 %d 小时 %d 分钟",
                          snap.battery_remaining_min / 60, snap.battery_remaining_min % 60);
            sub = rb;
        }
        text(sub, fmt_small_.Get(), 16.0f, 42.0f, w - 16.0f, 60.0f, sec);

        // Battery level bar
        const D2D1_RECT_F trk{ox + 16.0f, oy + 68.0f, ox + w - 16.0f, oy + 76.0f};
        const float frac = std::clamp(static_cast<float>(snap.battery_pct) / 100.0f, 0.0f, 1.0f);
        if (!DesktopMeter(glass, trk, bat_col, frac)) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(trk, 4.0f, 4.0f), Brush(dc, chip_bg));
            if (frac > 0.0f) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(trk.left, trk.top, trk.left + (trk.right - trk.left) * frac, trk.bottom), 4.0f, 4.0f),
                    Brush(dc, bat_col));
            }
        }

        hline(92.0f);
        text(L"电源模式", fmt_small_.Get(), 16.0f, 102.0f, w - 16.0f, 120.0f, sec);
        static constexpr const wchar_t* kModes[3] = {L"节能", L"平衡", L"性能"};
        const float sw = (w - 32.0f - 12.0f) / 3.0f;
        for (int m = 0; m < 3; ++m) {
            const float mx = 16.0f + static_cast<float>(m) * (sw + 6.0f);
            const std::string act = "dk:pwr:" + std::to_string(m);
            const bool sel = (snap.power_mode == static_cast<uint8_t>(m));
            const bool hot = (hovered_action_id_ == act);
            const D2D1_RECT_F btn{ox + mx, oy + 126.0f, ox + mx + sw, oy + 160.0f};
            if (!glass.Draw(sel ? ui::GlassPart::File : ui::GlassPart::Command, btn, hot, sel ? 1.0f : 0.58f)) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(btn, 10.0f, 10.0f),
                                         Brush(dc, sel ? accent_argb_ : (hot ? hover_bg : chip_bg), sel ? 0.90f : 1.0f));
                centered(kModes[m], fmt_body_semi_.Get(), mx, 133.0f, mx + sw, 155.0f, sel ? 0xFFFFFFFFu : pri);
            } else {
                centered(kModes[m], fmt_body_semi_.Get(), mx, 133.0f, mx + sw, 155.0f, pri);
            }
            click_regions_.push_back({act, RECT{static_cast<LONG>(mx), 126, static_cast<LONG>(mx + sw), 160}});
        }
        // 设备电量: connected Bluetooth devices that report a level, as rings (low ones in red).
        if (const auto devices = BatteryReportingDevices(snap); !devices.empty()) {
            hline(172.0f);
            text(L"设备电量", fmt_small_.Get(), 16.0f, 180.0f, w - 16.0f, 198.0f, sec);
            const float cell = (w - 32.0f) / 4.0f;
            for (size_t i = 0; i < devices.size(); ++i) {
                const auto& d = *devices[i];
                const float cx = 16.0f + cell * (static_cast<float>(i) + 0.5f), cy = 226.0f, r = 19.0f;
                const bool low = d.battery_pct <= static_cast<int>(dock_panel_battery_low_pct_);
                const uint32_t ring = low ? 0xFFFF453Au : pri;
                dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ox + cx, oy + cy), r, r), Brush(dc, dim), 3.4f);
                const float level = std::clamp(static_cast<float>(d.battery_pct) / 100.0f, 0.0f, 1.0f);
                if (level >= 0.999f) {
                    dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ox + cx, oy + cy), r, r), Brush(dc, ring), 3.4f);
                } else if (level > 0.0f && fac) {
                    ComPtr<ID2D1PathGeometry> arc;
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(fac->CreatePathGeometry(&arc)) && SUCCEEDED(arc->Open(&sink))) {
                        const float a = level * 6.2831853f;
                        sink->BeginFigure(D2D1::Point2F(ox + cx, oy + cy - r), D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(ox + cx + r * std::sin(a), oy + cy - r * std::cos(a)),
                                                      D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                                      level > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        if (SUCCEEDED(sink->Close())) dc->DrawGeometry(arc.Get(), Brush(dc, ring), 3.4f, round.Get());
                    }
                }
                const wchar_t* badge = (d.kind == 1) ? L"耳" : (d.kind == 2) ? L"鼠" : (d.kind == 3) ? L"键" : (d.kind == 4) ? L"柄" : L"蓝";
                centered(badge, fmt_small_.Get(), cx - 12.0f, cy - 9.0f, cx + 12.0f, cy + 9.0f, sec);
                centered(std::to_wstring(d.battery_pct) + L"%", fmt_body_semi_.Get(), cx - cell * 0.5f, cy + r + 3.0f,
                         cx + cell * 0.5f, cy + r + 21.0f, low ? 0xFFFF453Au : pri);
                centered(ShortDeviceName(d.name), fmt_small_.Get(), cx - cell * 0.5f, cy + r + 21.0f, cx + cell * 0.5f,
                         cy + r + 37.0f, sec);
            }
        }
        footer_link(L"电源和电池设置…", "dk:uri:ms-settings:powersleep");
        break;
    }

    case DockPanelKind::Clock: {
        using Id = l10n::StringId;
        using model::CivilDate;
        using model::HolidayKind;
        auto fmt = [](Id id, auto... args) {
            wchar_t buf[256]{};
            std::swprintf(buf, ARRAYSIZE(buf), l10n::Get(id).c_str(), args...);
            return std::wstring(buf);
        };
        // Names from the data (holidays, solar terms, festivals) are Simplified Chinese.
        auto cn = [](const std::wstring& s) { return l10n::HantText(s); };
        SYSTEMTIME now{};
        GetLocalTime(&now);
        const CivilDate today{now.wYear, now.wMonth, now.wDay};
        int year = now.wYear;
        int month = now.wMonth + dock_panel_month_offset_;
        while (month < 1) { month += 12; --year; }
        while (month > 12) { month -= 12; ++year; }
        const CivilDate selected = dock_cal_selected_.y ? dock_cal_selected_ : today;
        const bool on_today = dock_panel_month_offset_ == 0 && selected == today;
        const uint32_t red = 0xFFFF3B30u;
        const uint32_t off_ink = light_ink ? 0xFF4CD98Au : 0xFF1F9D57u;      // 休
        const uint32_t off_bg = light_ink ? 0x2234C759u : 0x1A34C759u;
        const uint32_t work_ink = light_ink ? 0xFFFFB340u : 0xFFD9770Bu;     // 班
        const uint32_t named_ink = light_ink ? 0xFFFF7A70u : 0xFFD7372Cu;    // festivals and solar terms
        auto& holidays = model::SharedCnHolidays();

        // Header: the month, this month's lunar year, ‹ 今天 ›.
        text(fmt(Id::CalMonthTitle, year, month), fmt_title_.Get(), 16.0f, 10.0f, 150.0f, 34.0f, pri);
        click_regions_.push_back({"dk:cal-today", RECT{12, 8, 140, 34}});
        // The month's lunar year; both when 春节 falls in this month (乙巳蛇年 · 丙午马年).
        const CivilDate month_last = model::AddDays(CivilDate{month == 12 ? year + 1 : year, month == 12 ? 1 : month + 1, 1}, -1);
        std::wstring lunar_year = LunarYearText(year, month, 1);
        if (const std::wstring end_year = LunarYearText(month_last.y, month_last.m, month_last.d);
            !end_year.empty() && end_year != lunar_year)
            lunar_year += L" · " + end_year;
        if (!lunar_year.empty()) text(cn(lunar_year), fmt_small_.Get(), 16.0f, 33.0f, 200.0f, 50.0f, sec);
        for (const bool next : {false, true}) {
            const float cx = w - (next ? 26.0f : 56.0f);
            const float cy = 24.0f;
            const std::string act = next ? "dk:cal-next" : "dk:cal-prev";
            if (hovered_action_id_ == act) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + cx - 13.0f, oy + cy - 12.0f, ox + cx + 13.0f, oy + cy + 12.0f), 6.0f, 6.0f),
                                         Brush(dc, hover_bg));
            }
            const float dx = next ? 2.2f : -2.2f;
            dc->DrawLine(D2D1::Point2F(ox + cx - dx, oy + cy - 4.5f), D2D1::Point2F(ox + cx + dx, oy + cy), Brush(dc, pri), 1.5f, round.Get());
            dc->DrawLine(D2D1::Point2F(ox + cx + dx, oy + cy), D2D1::Point2F(ox + cx - dx, oy + cy + 4.5f), Brush(dc, pri), 1.5f, round.Get());
            click_regions_.push_back({act, RECT{static_cast<LONG>(cx - 13.0f), 12, static_cast<LONG>(cx + 13.0f), 36}});
        }
        if (!on_today) {   // 今天: back to this month and today
            const D2D1_RECT_F chip = D2D1::RectF(w - 124.0f, 13.0f, w - 74.0f, 35.0f);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + chip.left, oy + chip.top, ox + chip.right, oy + chip.bottom), 11.0f, 11.0f),
                                     Brush(dc, hovered_action_id_ == "dk:cal-today" ? hover_bg : chip_bg));
            centered(l10n::Get(Id::CalToday), fmt_small_.Get(), chip.left, chip.top, chip.right, chip.bottom, pri);
            click_regions_.push_back({"dk:cal-today", RECT{static_cast<LONG>(chip.left), static_cast<LONG>(chip.top),
                                                           static_cast<LONG>(chip.right), static_cast<LONG>(chip.bottom)}});
        }

        // Weekdays, then six weeks: the month's days and, dimmed, its neighbours'.
        std::vector<std::wstring> wd;
        {
            const std::wstring& all = l10n::Get(Id::CalWeekdays);
            size_t s = 0;
            for (size_t e; (e = all.find(L',', s)) != std::wstring::npos; s = e + 1) wd.push_back(all.substr(s, e - s));
            wd.push_back(all.substr(s));
            while (wd.size() < 7) wd.emplace_back();
        }
        const int ws = dock_panel_week_start_ ? 1 : 0;
        const float gx = 12.0f, cw = (w - 24.0f) / 7.0f, ch = kClockCellH, gy = kClockGridTop;
        for (int c = 0; c < 7; ++c) {
            const int dow = (c + ws) % 7;
            centered(wd[static_cast<size_t>(dow)].size() > 1 && l10n::IsChinese() ? wd[static_cast<size_t>(dow)].substr(1)
                                                                                  : wd[static_cast<size_t>(dow)],
                     fmt_small_.Get(), gx + cw * static_cast<float>(c), gy - 19.0f, gx + cw * static_cast<float>(c + 1),
                     gy - 3.0f, (dow == 0 || dow == 6) ? red : sec);
        }
        const CivilDate first{year, month, 1};
        const int lead = (model::DayOfWeekOf(first) - ws + 7) % 7;
        const CivilDate start = model::AddDays(first, -lead);
        for (int slot = 0; slot < 42; ++slot) {
            const CivilDate day = model::AddDays(start, slot);
            const bool in_month = day.m == month;
            const int col = slot % 7, row = slot / 7;
            const float l = gx + cw * static_cast<float>(col), t = gy + ch * static_cast<float>(row);
            const D2D1_RECT_F cell = D2D1::RectF(ox + l + 1.5f, oy + t + 1.0f, ox + l + cw - 1.5f, oy + t + ch - 1.0f);
            const auto mark = holidays.Lookup(day);
            const bool is_today = day == today;
            const bool is_sel = day == selected && !is_today;
            char act_buf[32]{};
            std::snprintf(act_buf, sizeof(act_buf), "dk:cal-day:%04d%02d%02d", day.y, day.m, day.d);
            const std::string act = act_buf;
            const float fade = in_month ? 1.0f : 0.38f;
            auto faded = [&](uint32_t argb) {
                const uint32_t a = static_cast<uint32_t>(static_cast<float>(argb >> 24) * fade);
                return (a << 24) | (argb & 0x00FFFFFFu);
            };
            if (mark.kind == HolidayKind::Off && !is_today)
                dc->FillRoundedRectangle(D2D1::RoundedRect(cell, 8.0f, 8.0f), Brush(dc, faded(off_bg)));
            if (is_today) dc->FillRoundedRectangle(D2D1::RoundedRect(cell, 8.0f, 8.0f), Brush(dc, faded(red)));
            else if (hovered_action_id_ == act && !DesktopRow(glass, cell, true))
                dc->FillRoundedRectangle(D2D1::RoundedRect(cell, 8.0f, 8.0f), Brush(dc, hover_bg));
            if (is_sel) {
                const D2D1_RECT_F ring = D2D1::RectF(cell.left + 0.75f, cell.top + 0.75f, cell.right - 0.75f, cell.bottom - 0.75f);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(ring, 7.5f, 7.5f), Brush(dc, red), 1.5f);
            }
            const int dow = model::DayOfWeekOf(day);
            const bool rest = mark.kind == HolidayKind::Off || ((dow == 0 || dow == 6) && mark.kind != HolidayKind::Work);
            const uint32_t num_ink = is_today ? 0xFFFFFFFFu : faded(rest ? red : pri);
            centered(std::to_wstring(day.d), fmt_cal_num_.Get(), l, t + 3.0f, l + cw, t + 21.0f, num_ink);
            bool named = false;
            const std::wstring sub = LunarCellLabel(day.y, day.m, day.d, &named);
            centered(cn(sub), fmt_cal_tiny_.Get(), l + 1.0f, t + 21.0f, l + cw - 1.0f, t + ch - 4.0f,
                     is_today ? 0xE6FFFFFFu : faded(named ? named_ink : sec));
            if (mark.kind != HolidayKind::None) {
                const bool off = mark.kind == HolidayKind::Off;
                const std::wstring& badge = l10n::Get(off ? Id::CalOffBadge : Id::CalWorkBadge);
                const float bw = l10n::IsChinese() ? 12.0f : 22.0f;
                text(badge, fmt_cal_tiny_.Get(), l + cw - bw - 3.0f, t + 2.0f, l + cw - 1.0f, t + 13.0f,
                     is_today ? 0xFFFFFFFFu : faded(off ? off_ink : work_ink));
            }
            click_regions_.push_back({act, RECT{static_cast<LONG>(l), static_cast<LONG>(t), static_cast<LONG>(l + cw),
                                                static_cast<LONG>(t + ch)}});
        }

        // The picked day (today unless another was clicked): its date and lunar day, what it is, the next holiday.
        float y = gy + ch * 6.0f + 6.0f;
        {
            const std::wstring& weekday = wd[static_cast<size_t>(model::DayOfWeekOf(selected))];
            std::wstring day_line = fmt(Id::CalDayLine, selected.m, selected.d, weekday.c_str());
            const std::wstring lunar = LunarFullText(selected.y, selected.m, selected.d);
            if (!lunar.empty()) day_line += L"  " + cn(lunar);
            text(day_line, fmt_body_semi_.Get(), 16.0f, y, w - 16.0f, y + 18.0f, pri);
            y += 20.0f;
            std::wstring what;
            uint32_t what_ink = named_ink;
            const auto mark = holidays.Lookup(selected);
            if (mark.kind == HolidayKind::Off) {
                if (const auto block = holidays.BlockOf(selected)) {
                    const int nth = static_cast<int>(model::DaysFromCivil(selected) - model::DaysFromCivil(block->first)) + 1;
                    what = fmt(Id::CalHolidayDay, cn(block->name).c_str(), nth, block->days);
                    what_ink = off_ink;
                }
            } else if (mark.kind == HolidayKind::Work) {
                what = fmt(Id::CalMakeupDay, cn(mark.name).c_str());
                what_ink = work_ink;
            }
            const std::wstring festival = FestivalName(selected.y, selected.m, selected.d);
            const int term = model::SolarTermOn(selected);
            std::wstring named_day = festival;
            if (term >= 0) named_day += (named_day.empty() ? L"" : L" · ") + std::wstring(model::SolarTermName(term));
            if (!named_day.empty()) {
                if (what.empty()) what = cn(named_day);
                else if (mark.kind == HolidayKind::Off && festival.empty()) what += L" · " + cn(named_day);
            }
            if (!what.empty()) {
                text(what, fmt_small_.Get(), 16.0f, y, w - 16.0f, y + 17.0f, what_ink);
                y += 19.0f;
            }
            if (const auto next = holidays.NextAfter(today)) {
                const int in_days = static_cast<int>(model::DaysFromCivil(next->first) - model::DaysFromCivil(today));
                const std::wstring countdown = fmt(Id::CalNextHoliday, cn(next->name).c_str(), in_days) + L" · " +
                                               fmt(Id::CalNextHolidaySpan, next->first.m, next->first.d, next->days);
                text(countdown, fmt_small_.Get(), 16.0f, y, w - 16.0f, y + 17.0f, sec);
            }
        }

        // 通知: who asked for attention, newest unread first; 专注模式 and 清除 on the right.
        y = gy + ch * 6.0f + kClockDetailH;
        hline(y);
        y += 8.0f;
        const auto& notices = dock_panel_notices_;
        int unread = 0;
        for (const auto& n : notices) unread += n.unread ? 1 : 0;
        text(l10n::Get(Id::NoticeTitle), fmt_body_semi_.Get(), 16.0f, y, 120.0f, y + 20.0f, pri);
        if (unread > 0) {
            const std::wstring count = std::to_wstring(unread);
            const float px = 16.0f + (l10n::IsChinese() ? 30.0f : 92.0f);
            const float pw = 8.0f + 6.5f * static_cast<float>(count.size());
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + px, oy + y + 3.0f, ox + px + pw, oy + y + 17.0f), 7.0f, 7.0f),
                                     Brush(dc, red));
            centered(count, fmt_cal_tiny_.Get(), px, y + 3.0f, px + pw, y + 17.0f, 0xFFFFFFFFu);
        }
        {
            const std::wstring focus = l10n::Get(dock_panel_focus_ ? Id::NoticeFocusOn : Id::NoticeFocusOff);
            const D2D1_RECT_F chip = D2D1::RectF(w - 16.0f - 74.0f, y, w - 16.0f, y + 21.0f);
            const uint32_t focus_bg = dock_panel_focus_ ? 0xFF5E5CE6u : (hovered_action_id_ == "dk:focus-toggle" ? hover_bg : chip_bg);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + chip.left, oy + chip.top, ox + chip.right, oy + chip.bottom), 10.5f, 10.5f),
                                     Brush(dc, focus_bg));
            centered(focus, fmt_small_.Get(), chip.left, chip.top, chip.right, chip.bottom, dock_panel_focus_ ? 0xFFFFFFFFu : pri);
            click_regions_.push_back({"dk:focus-toggle", RECT{static_cast<LONG>(chip.left), static_cast<LONG>(chip.top),
                                                              static_cast<LONG>(chip.right), static_cast<LONG>(chip.bottom)}});
            if (!notices.empty()) {
                const float cr = chip.left - 8.0f, cl = cr - 40.0f;
                if (hovered_action_id_ == "dk:notice-clear")
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + cl, oy + y, ox + cr, oy + y + 21.0f), 10.5f, 10.5f),
                                             Brush(dc, hover_bg));
                centered(l10n::Get(Id::NoticeClear), fmt_small_.Get(), cl, y, cr, y + 21.0f, sec);
                click_regions_.push_back({"dk:notice-clear", RECT{static_cast<LONG>(cl), static_cast<LONG>(y),
                                                                  static_cast<LONG>(cr), static_cast<LONG>(y + 21.0f)}});
            }
        }
        y += 28.0f;
        const int64_t now_ms = dock_panel_now_unix_ms_ ? dock_panel_now_unix_ms_ : [] {
            FILETIME ft{};
            GetSystemTimeAsFileTime(&ft);
            const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            return static_cast<int64_t>(t / 10000 - 11644473600000ull);
        }();
        auto ago = [&](int64_t when) {
            const int64_t m = std::max<int64_t>(0, now_ms - when) / 60000;
            if (m < 1) return l10n::Get(Id::NoticeJustNow);
            if (m < 60) return fmt(Id::NoticeMinutesAgo, static_cast<int>(m));
            if (m < 24 * 60) return fmt(Id::NoticeHoursAgo, static_cast<int>(m / 60));
            return l10n::Get(Id::NoticeYesterday);
        };
        if (notices.empty()) {
            centered(l10n::Get(Id::NoticeEmpty), fmt_small_.Get(), 16.0f, y + 30.0f, w - 16.0f, y + 50.0f, sec);
        }
        // Without notification access the last row says where to allow it (the rows then only know who asked).
        const size_t notice_rows = dock_panel_notice_access_ ? kClockNoticeRows - 1 : kClockNoticeRows;
        for (size_t i = 0; i < notices.size() && i < notice_rows; ++i) {
            const auto& n = notices[i];
            const float rt = y + kClockNoticeRowH * static_cast<float>(i);
            const std::string act = "dk:notice-open:" + std::to_string(i);
            const std::string close_act = "dk:notice-remove:" + std::to_string(i);
            const bool row_hot = hovered_action_id_ == act || hovered_action_id_ == close_act;
            const D2D1_RECT_F row = D2D1::RectF(ox + 8.0f, oy + rt, ox + w - 8.0f, oy + rt + kClockNoticeRowH - 2.0f);
            if (row_hot && !DesktopRow(glass, row, true))
                dc->FillRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), Brush(dc, hover_bg));
            if (ID2D1Bitmap* icon = GetOrLoadDockTrayIcon(dc, n.exe_path, n.hwnd)) {
                dc->DrawBitmap(icon, D2D1::RectF(ox + 16.0f, oy + rt + 6.0f, ox + 40.0f, oy + rt + 30.0f), n.unread ? 1.0f : 0.6f,
                               D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + 16.0f, oy + rt + 6.0f, ox + 40.0f, oy + rt + 30.0f), 6.0f, 6.0f),
                                         Brush(dc, chip_bg));
            }
            text(n.app, fmt_body_semi_.Get(), 50.0f, rt + 2.0f, w - 86.0f, rt + 19.0f, n.unread ? pri : sec);
            std::wstring detail = n.detail;
            if (n.messages && n.count > 0) detail = fmt(Id::NoticeMessages, n.count) + (detail.empty() ? L"" : L" · " + detail);
            else if (n.count > 1) detail = fmt(Id::NoticeAsked, n.count) + (detail.empty() ? L"" : L" · " + detail);
            text(detail, fmt_small_.Get(), 50.0f, rt + 19.0f, w - 30.0f, rt + 34.0f, sec);
            // Hovered, the time gives way to the row's own ×: that notification alone goes.
            if (row_hot) {
                const float cx = w - 26.0f, cy = rt + 11.0f, r = 8.5f;
                const bool x_hot = hovered_action_id_ == close_act;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + cx, oy + cy), r, r), Brush(dc, x_hot ? chip_bg : hover_bg));
                if (x_hot) dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ox + cx, oy + cy), r, r), Brush(dc, sec, 0.35f), 0.8f);
                const float a = 3.2f;
                dc->DrawLine(D2D1::Point2F(ox + cx - a, oy + cy - a), D2D1::Point2F(ox + cx + a, oy + cy + a), Brush(dc, x_hot ? pri : sec), 1.4f, round.Get());
                dc->DrawLine(D2D1::Point2F(ox + cx - a, oy + cy + a), D2D1::Point2F(ox + cx + a, oy + cy - a), Brush(dc, x_hot ? pri : sec), 1.4f, round.Get());
            } else {
                right_aligned(ago(n.last_unix_ms), fmt_small_right_.Get(), w - 110.0f, rt + 3.0f, w - 18.0f, rt + 19.0f, sec);
            }
            if (n.unread) dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + w - 22.0f, oy + rt + 26.0f), 3.2f, 3.2f), Brush(dc, red));
            // The × first: the first region under the pointer wins.
            click_regions_.push_back({close_act, RECT{static_cast<LONG>(w - 38.0f), static_cast<LONG>(rt),
                                                      static_cast<LONG>(w - 14.0f), static_cast<LONG>(rt + 22.0f)}});
            click_regions_.push_back({act, RECT{8, static_cast<LONG>(rt), static_cast<LONG>(w - 8.0f), static_cast<LONG>(rt + kClockNoticeRowH - 2.0f)}});
        }
        if (dock_panel_notice_access_) {
            const float rt = y + kClockNoticeRowH * static_cast<float>(kClockNoticeRows - 1);
            const std::string act = "dk:uri:ms-settings:privacy-notifications";
            const D2D1_RECT_F row = D2D1::RectF(ox + 8.0f, oy + rt, ox + w - 8.0f, oy + rt + kClockNoticeRowH - 2.0f);
            if (hovered_action_id_ == act && !DesktopRow(glass, row, true))
                dc->FillRoundedRectangle(D2D1::RoundedRect(row, 9.0f, 9.0f), Brush(dc, hover_bg));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + 16.0f, oy + rt + 6.0f, ox + 40.0f, oy + rt + 30.0f), 6.0f, 6.0f),
                                     Brush(dc, chip_bg));
            centered(L"i", fmt_body_semi_.Get(), 16.0f, rt + 6.0f, 40.0f, rt + 30.0f, sec);
            text(l10n::Get(Id::NoticeAccessTitle), fmt_body_semi_.Get(), 50.0f, rt + 2.0f, w - 30.0f, rt + 19.0f, pri);
            text(l10n::Get(Id::NoticeAccessHint), fmt_small_.Get(), 50.0f, rt + 19.0f, w - 18.0f, rt + 34.0f, sec);
            click_regions_.push_back({act, RECT{8, static_cast<LONG>(rt), static_cast<LONG>(w - 8.0f), static_cast<LONG>(rt + kClockNoticeRowH - 2.0f)}});
        }
        y += kClockNoticeRowH * static_cast<float>(kClockNoticeRows);

        // 待办, when there is any left for today.
        int pending = 0;
        for (const auto& td : dock_panel_todos_) pending += (!td.done && !td.text.empty()) ? 1 : 0;
        if (pending > 0) {
            hline(y);
            y += 8.0f;
            text(l10n::Get(Id::TodoSection), fmt_small_.Get(), 16.0f, y, w - 16.0f, y + 16.0f, sec);
            y += 20.0f;
            int shown = 0;
            for (const auto& td : dock_panel_todos_) {
                if (td.done || td.text.empty()) continue;
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + 20.0f, oy + y + 8.0f), 2.8f, 2.8f), Brush(dc, red));
                text(td.text, fmt_small_.Get(), 30.0f, y, w - 16.0f, y + 18.0f, pri);
                y += 20.0f;
                if (++shown >= 2) break;
            }
        }
        footer_link(l10n::Get(Id::NotifCenterLink), "dk:notif-center");
        break;
    }

    case DockPanelKind::Power: {
        using PA = live::SystemPowerAction;
        using Id = l10n::StringId;
        if (dock_power_confirm_) {
            // 要现在关机吗？, the seconds left as text and a draining bar, a reminder to save, then
            // 取消 and the action itself; the block is centred above the buttons.
            const PA a = *dock_power_confirm_;
            const float by0 = h - 58.0f, by1 = h - 22.0f;
            const float top = std::max(14.0f, (by0 - 162.0f) * 0.5f);
            const float cx = w * 0.5f, cy = top + 26.0f;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ox + cx, oy + cy), 26.0f, 26.0f), Brush(dc, chip_bg));
            D2D1_MATRIX_3X2_F prev{};
            dc->GetTransform(&prev);
            dc->SetTransform(D2D1::Matrix3x2F::Scale(1.7f, 1.7f, D2D1::Point2F(ox + cx, oy + cy)) * prev);
            DrawPowerActionGlyph(fac.Get(), dc, Brush(dc, pri), round.Get(), ox + cx, oy + cy, a);
            dc->SetTransform(prev);
            const Id ask = a == PA::SignOut ? Id::DockPowerAskSignOut
                         : a == PA::Restart ? Id::DockPowerAskRestart : Id::DockPowerAskShutdown;
            const Id count = a == PA::SignOut ? Id::DockPowerCountSignOut
                           : a == PA::Restart ? Id::DockPowerCountRestart : Id::DockPowerCountShutdown;
            centered(l10n::Get(ask), fmt_title_.Get(), 16.0f, top + 66.0f, w - 16.0f, top + 92.0f, pri);
            dock_power_drawn_left_ = DockPowerSecondsLeft();
            wchar_t left[128]{};
            swprintf_s(left, l10n::Get(count).c_str(), dock_power_drawn_left_);
            centered(left, fmt_body_.Get(), 16.0f, top + 96.0f, w - 16.0f, top + 114.0f, sec);
            const D2D1_RECT_F bar{ox + cx - 80.0f, oy + top + 126.0f, ox + cx + 80.0f, oy + top + 130.0f};
            dc->FillRoundedRectangle(D2D1::RoundedRect(bar, 2.0f, 2.0f), Brush(dc, chip_bg));
            const float frac = std::clamp(static_cast<float>(dock_power_drawn_left_) * 1000.0f /
                                              static_cast<float>(kPowerCountdownMs), 0.0f, 1.0f);
            if (frac > 0.0f) {
                dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(bar.left, bar.top, bar.left + (bar.right - bar.left) * frac, bar.bottom),
                                      2.0f, 2.0f),
                    Brush(dc, accent_argb_));
            }
            centered(l10n::Get(Id::DockPowerSaveHint), fmt_small_.Get(), 16.0f, top + 142.0f, w - 16.0f, top + 160.0f, sec);
            // The action button's label in whichever of white or near-black reads better on the accent.
            namespace tc = render::text_contrast;
            constexpr uint32_t kDarkInk = 0xFF09131Fu;
            const float fill_l = tc::RelativeLuminance(tc::FromArgb(accent_argb_));
            const uint32_t on_accent = tc::ContrastRatio(fill_l, 1.0f) >=
                                               tc::ContrastRatio(fill_l, tc::RelativeLuminance(tc::FromArgb(kDarkInk)))
                                           ? 0xFFFFFFFFu
                                           : kDarkInk;
            const float bw = (w - 32.0f - 10.0f) * 0.5f;
            for (const bool go : {false, true}) {
                const float bx = 16.0f + (go ? bw + 10.0f : 0.0f);
                const std::string act = go ? "dk:power-confirm" : "dk:power-cancel";
                const bool hot = (hovered_action_id_ == act);
                const D2D1_RECT_F btn{ox + bx, oy + by0, ox + bx + bw, oy + by1};
                dc->FillRoundedRectangle(D2D1::RoundedRect(btn, 10.0f, 10.0f),
                                         Brush(dc, go ? accent_argb_ : (hot ? hover_bg : chip_bg),
                                               go ? (hot ? 1.0f : 0.92f) : 1.0f));
                centered(go ? PowerActionLabel(a) : l10n::Get(Id::Cancel), fmt_body_semi_.Get(), bx, by0 + 7.0f,
                         bx + bw, by1 - 7.0f, go ? on_accent : pri);
                click_regions_.push_back({act, RECT{static_cast<LONG>(bx), static_cast<LONG>(by0),
                                                    static_cast<LONG>(bx + bw), static_cast<LONG>(by1)}});
            }
            break;
        }
        text(l10n::Get(Id::DockPowerTitle), fmt_body_semi_.Get(), 16.0f, 14.0f, 140.0f, 36.0f, pri);
        right_aligned(dock_power_user_, fmt_small_.Get(), 120.0f, 16.0f, w - 16.0f, 34.0f, sec);
        hline(44.0f);
        float y = 50.0f;
        auto row = [&](PA a, const wchar_t* hint) {
            const std::string act = "dk:power:" + std::string(live::SystemPowerActionKey(a));
            if (hovered_action_id_ == act) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ox + 8.0f, oy + y, ox + w - 8.0f, oy + y + 38.0f),
                                                           9.0f, 9.0f),
                                         Brush(dc, hover_bg));
            }
            DrawPowerActionGlyph(fac.Get(), dc, Brush(dc, pri), round.Get(), ox + 30.0f, oy + y + 19.0f, a);
            text(PowerActionLabel(a), fmt_body_.Get(), 50.0f, y + 9.0f, w - 76.0f, y + 29.0f, pri);
            if (hint) right_aligned(hint, fmt_small_.Get(), w - 90.0f, y + 10.0f, w - 20.0f, y + 28.0f, sec);
            click_regions_.push_back({act, RECT{8, static_cast<LONG>(y), static_cast<LONG>(w - 8.0f),
                                                static_cast<LONG>(y + 38.0f)}});
            y += 38.0f;
        };
        row(PA::Lock, L"Win+L");
        if (dock_power_sleep_) row(PA::Sleep, nullptr);
        hline(y + 4.0f);
        y += 8.0f;
        row(PA::SignOut, nullptr);
        row(PA::Restart, nullptr);
        row(PA::Shutdown, nullptr);
        footer_link(l10n::Get(Id::DockPowerSettings), "dk:uri:ms-settings:powersleep");
        break;
    }

    default:
        break;
    }
}

bool DesktopOverlayController::SaveDockPanelSnapshot(const wchar_t* path,
                                                     DockPanelKind kind,
                                                     const live::DockSystemSnapshot& snap,
                                                     bool dark,
                                                     uint8_t week_start,
                                                     uint8_t battery_low_pct,
                                                     std::optional<live::SystemPowerAction> power_confirm,
                                                     int cal_month_offset,
                                                     model::CivilDate cal_selected) {
    if (!path || !*path || kind == DockPanelKind::None) return false;
    if (!EnsureRenderDevices() || !d2d_factory_) return false;
    dark_mode_ = dark;
    dock_panel_light_ink_ = dark;
    active_kind_ = OverlayKind::DockSystemPanel;
    dock_panel_kind_ = kind;
    dock_panel_snap_ = snap;
    dock_panel_tray_index_ = 0;
    dock_panel_week_start_ = week_start ? 1u : 0u;
    dock_panel_battery_low_pct_ = battery_low_pct;
    dock_panel_month_offset_ = 0;
    dock_panel_todos_ = {{L"15:00 项目评审", false}, {L"整理桌面小组件", false}};
    dock_power_confirm_ = power_confirm;
    dock_power_deadline_ms_ = GetTickCount64() + kPowerCountdownMs;
    dock_power_sleep_ = true;
    dock_power_user_ = CurrentUserName();
    ComputeDockPanelDimensions(kind, snap, card_w_, card_h_, dock_power_sleep_);
    if (kind == DockPanelKind::Clock) {
        dock_cal_selected_ = cal_selected;
        dock_panel_month_offset_ = cal_month_offset;
        card_h_ = ClockPanelHeight();
    }

    const UINT pad = 20;
    const UINT img_w = static_cast<UINT>(card_w_) + pad * 2;
    const UINT img_h = static_cast<UINT>(card_h_) + pad * 2;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(wic->CreateBitmap(img_w, img_h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, &wic_bmp)) || !wic_bmp) {
        return false;
    }
    const D2D1_RENDER_TARGET_PROPERTIES rt_props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(d2d_factory_->CreateWicBitmapRenderTarget(wic_bmp.Get(), rt_props, &rt)) || !rt) return false;
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(rt.As(&dc)) || !dc) return false;

    dc->BeginDraw();
    // Backdrop wall so frosted glass panel contrast is accurately visible in snapshots
    dc->Clear(dark ? D2D1::ColorF(0.08f, 0.11f, 0.18f, 1.0f) : D2D1::ColorF(0.84f, 0.89f, 0.95f, 1.0f));
    click_regions_.clear();
    pulse_buttons_.clear();
    DrawMainContent(dc.Get(), static_cast<float>(pad), static_cast<float>(pad), true);
    if (FAILED(dc->EndDraw())) return false;

    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(img_w, img_h))) {
        return false;
    }
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&pf);
    const bool ok = SUCCEEDED(frame->WriteSource(wic_bmp.Get(), nullptr)) &&
                    SUCCEEDED(frame->Commit()) &&
                    SUCCEEDED(enc->Commit());
    active_kind_ = OverlayKind::None;
    dock_power_confirm_.reset();
    return ok;
}

} // namespace pulse::desktop::overlays
