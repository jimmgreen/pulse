// dock_stack_popup.cpp - Dock stacks (叠放): Fan / Grid / List popups for Dock folders and the
// 应用程序 stack. A layered top-level window painted with Direct2D into a DIB (UpdateLayeredWindow),
// so the Fan can float its icons and name pills straight over the desktop with no panel behind.
#include "host/overlays/dock_stack_popup.h"
#include "host/overlays/dock_stack_loader.h"
#include "host/overlays/ole_drag_drop.h"

#include "../../../../src/common/localization.h"

#include <d2d1.h>
#include <dwrite.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <knownfolders.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

namespace pulse::desktop::overlays {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kClassName[] = L"PulseDockStackPopup";
constexpr UINT_PTR kTimerFrame = 1;
constexpr UINT_PTR kTimerWatch = 2;
constexpr UINT_PTR kTimerSpring = 3;      // 弹簧文件夹: a folder held under a file drag opens
constexpr ULONGLONG kSpringOpenMs = 650;  // how long a drag rests on a folder before it opens
constexpr ULONGLONG kSpringLeaveMs = 450; // grace before a wandering drag closes the stack
constexpr float kFanRadius = 1250.0f;   // DIP; the arc the fan's items rise along
constexpr int kFanMaxFiles = 14;
constexpr float kFanOpenMs = 300.0f;
constexpr float kFanCascadeMs = 16.0f;
constexpr float kFanCloseMs = 170.0f;
constexpr float kPanelOpenMs = 200.0f;
constexpr float kPanelCloseMs = 140.0f;
constexpr float kGridCellW = 96.0f, kGridCellH = 100.0f, kGridIcon = 56.0f;
constexpr float kListW = 300.0f, kListRow = 32.0f, kListIcon = 22.0f;
constexpr float kHeader = 44.0f, kFooter = 36.0f, kPad = 12.0f, kShadow = 22.0f, kArrow = 10.0f;
constexpr int kHitNone = -1, kHitOpenFolder = -2, kHitBack = -3, kHitRetry = -4;

std::wstring OpenInPulseText() { return std::wstring(l10n::Get(l10n::StringId::PickerPulseOpenPlaces)); }

float Clamp01(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }
float EaseOutCubic(float t) noexcept { t = Clamp01(t); const float u = 1.0f - t; return 1.0f - u * u * u; }
float EaseInCubic(float t) noexcept { t = Clamp01(t); return t * t * t; }
// A small overshoot, so each fan item settles onto the arc like the Mac's spring.
float EaseOutBack(float t, float k = 1.15f) noexcept {
    t = Clamp01(t);
    const float u = t - 1.0f;
    return 1.0f + (k + 1.0f) * u * u * u + k * u * u;
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    const size_t n = wcslen(suffix);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

std::wstring Extension(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot == 0) return {};
    return Lower(name.substr(dot + 1));
}

uint64_t Ticks(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

double NowMs() noexcept {
    LARGE_INTEGER f{}, c{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

struct ShellApartment {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ShellApartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

struct AppsCache {
    std::vector<DockStackEntry> entries;
    ULONGLONG tick = 0;
};

// Every app of the Start menu's 所有应用 list (desktop and Store apps), from shell:AppsFolder.
DockStackListing EnumerateApps(AppsCache& cache, std::stop_token stop) {
    const ULONGLONG now = GetTickCount64();
    if (!cache.entries.empty() && now - cache.tick < 60000) return {cache.entries};
    ShellApartment com;
    if (FAILED(com.hr)) return {{}, ERROR_GEN_FAILURE};
    std::vector<DockStackEntry> out;
    ComPtr<IShellItem> apps;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&apps))) || !apps) {
        return {{}, ERROR_GEN_FAILURE};
    }
    ComPtr<IEnumShellItems> items;
    if (FAILED(apps->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items))) || !items) {
        return {{}, ERROR_GEN_FAILURE};
    }
    std::unordered_set<std::wstring> seen;
    for (;;) {
        ComPtr<IShellItem> item;
        ULONG fetched = 0;
        if (stop.stop_requested()) return {{}, ERROR_CANCELLED};
        const HRESULT hr = items->Next(1, &item, &fetched);
        if (hr == S_FALSE) break;
        if (FAILED(hr) || !item) return {{}, ERROR_GEN_FAILURE};
        PWSTR display = nullptr, parsing = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &display)) && display &&
            SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &parsing)) && parsing) {
            const std::wstring name = display;
            if (!name.empty() && !IsDockStackAppNoise(name) && seen.insert(Lower(name)).second) {
                DockStackEntry e;
                e.name = name;
                e.path = std::wstring(L"shell:AppsFolder\\") + parsing;
                e.is_app = true;
                out.push_back(std::move(e));
            }
        }
        if (display) CoTaskMemFree(display);
        if (parsing) CoTaskMemFree(parsing);
    }
    if (stop.stop_requested()) return {{}, ERROR_CANCELLED};
    SortDockStackEntries(out, DockStackSort::Name);
    cache.entries = out;
    cache.tick = now;
    return {std::move(out)};
}

// Converts a shell image (straight or premultiplied, or alpha-less thumbnails) to a premultiplied
// BGRA buffer. Shell objects and GDI bitmaps stay on the worker thread.
struct StackIcon {
    int index = -1;
    UINT32 width = 0, height = 0;
    std::vector<uint32_t> pixels;
};

StackIcon PixelsFromHbitmap(HBITMAP hbm) {
    if (!hbm) return {};
    BITMAP bm{};
    if (!GetObjectW(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight == 0) return {};
    if (bm.bmWidth > 1024 || bm.bmHeight < -1024 || bm.bmHeight > 1024) return {};
    const int w = bm.bmWidth, h = std::abs(bm.bmHeight);
    std::vector<uint32_t> px(static_cast<size_t>(w) * h);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(nullptr);
    const int lines = GetDIBits(dc, hbm, 0, static_cast<UINT>(h), px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (lines != h) return {};
    bool any_alpha = false, straight = false;
    for (uint32_t p : px) {
        const uint32_t a = p >> 24;
        if (a) any_alpha = true;
        if (((p >> 16) & 0xFF) > a || ((p >> 8) & 0xFF) > a || (p & 0xFF) > a) straight = true;
    }
    for (auto& p : px) {
        if (!any_alpha) { p |= 0xFF000000u; continue; }
        if (!straight) continue;
        const uint32_t a = p >> 24;
        const uint32_t r = ((p >> 16) & 0xFF) * a / 255, g = ((p >> 8) & 0xFF) * a / 255, b = (p & 0xFF) * a / 255;
        p = (a << 24) | (r << 16) | (g << 8) | b;
    }
    return {-1, static_cast<UINT32>(w), static_cast<UINT32>(h), std::move(px)};
}

bool IsImageExtension(const std::wstring& ext) {
    for (const wchar_t* e : {L"jpg", L"jpeg", L"png", L"gif", L"bmp", L"webp", L"heic", L"tif", L"tiff", L"ico"}) {
        if (ext == e) return true;
    }
    return false;
}

StackIcon ReadIcon(const DockStackEntry& entry, int want, std::stop_token stop) {
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(entry.path.c_str(), nullptr, IID_PPV_ARGS(&factory))) || !factory) return {};
    const SIZE size{want, want};
    const auto read = [&](SIIGBF flags) {
        struct Bitmap {
            HBITMAP handle = nullptr;
            ~Bitmap() { if (handle) DeleteObject(handle); }
        } bitmap;
        if (stop.stop_requested() || FAILED(factory->GetImage(size, flags, &bitmap.handle))) return StackIcon{};
        return PixelsFromHbitmap(bitmap.handle);
    };
    StackIcon icon;
    if (!entry.is_dir && !entry.is_app) {
        if (IsImageExtension(Extension(entry.path))) icon = read(SIIGBF_RESIZETOFIT);
        if (icon.pixels.empty()) icon = read(static_cast<SIIGBF>(SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY));
    }
    if (icon.pixels.empty()) icon = read(SIIGBF_ICONONLY);
    return icon;
}

bool SortEntries(std::vector<DockStackEntry>& entries, DockStackSort sort, std::stop_token stop) {
    struct Cancelled {};
    try {
        std::stable_sort(entries.begin(), entries.end(), [&](const DockStackEntry& a, const DockStackEntry& b) {
            if (stop.stop_requested()) throw Cancelled{};
            switch (sort) {
            case DockStackSort::Name:
                break;
            case DockStackSort::DateModified:
                if (a.modified != b.modified) return a.modified > b.modified;
                break;
            case DockStackSort::Kind: {
                if (a.is_dir != b.is_dir) return a.is_dir;
                const std::wstring ea = Extension(a.path), eb = Extension(b.path);
                if (ea != eb) return ea < eb;
                break;
            }
            case DockStackSort::DateAdded:
            default: {
                const uint64_t ta = std::max(a.added, a.modified), tb = std::max(b.added, b.modified);
                if (ta != tb) return ta > tb;
                break;
            }
            }
            return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });
    } catch (const Cancelled&) {
        return false;
    }
    return !stop.stop_requested();
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------------------------

void SortDockStackEntries(std::vector<DockStackEntry>& entries, DockStackSort sort) {
    SortEntries(entries, sort, {});
}

std::wstring DockStackDisplayName(const std::wstring& file_name, bool is_dir) {
    if (is_dir) return file_name;
    for (const wchar_t* hidden : {L".lnk", L".url", L".appref-ms"}) {
        if (EndsWithI(file_name, hidden) && file_name.size() > wcslen(hidden)) {
            return file_name.substr(0, file_name.size() - wcslen(hidden));
        }
    }
    return file_name;
}

DockStackListing ReadDockStackFolder(const std::wstring& folder, DockStackSort sort, std::stop_token stop) {
    if (stop.stop_requested()) return {{}, ERROR_CANCELLED};
    if (folder.empty()) return {{}, ERROR_INVALID_NAME};
    std::wstring base = folder;
    if (base.back() != L'\\' && base.back() != L'/') base += L'\\';
    const std::wstring pattern = base + L'*';
    std::vector<DockStackEntry> entries;
    {
        WIN32_FIND_DATAW fd{};
        struct Search {
            HANDLE handle;
            ~Search() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
        } search{FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                  FIND_FIRST_EX_LARGE_FETCH)};
        if (search.handle == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES) {
                const DWORD attrs = GetFileAttributesW(folder.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES) return {{}, GetLastError()};
                if (attrs & FILE_ATTRIBUTE_DIRECTORY) return {};
                return {{}, ERROR_DIRECTORY};
            }
            return {{}, error};
        }
        for (;;) {
            if (stop.stop_requested()) return {{}, ERROR_CANCELLED};
            const wchar_t* name = fd.cFileName;
            if (!(fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) &&
                wcscmp(name, L".") && wcscmp(name, L"..") && _wcsicmp(name, L"desktop.ini") && _wcsicmp(name, L"thumbs.db")) {
                DockStackEntry e;
                e.path = base + name;
                e.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                e.name = DockStackDisplayName(name, e.is_dir);
                e.added = Ticks(fd.ftCreationTime);
                e.modified = Ticks(fd.ftLastWriteTime);
                entries.push_back(std::move(e));
            }
            if (!FindNextFileW(search.handle, &fd)) {
                const DWORD error = GetLastError();
                if (error != ERROR_NO_MORE_FILES) return {{}, error};
                break;
            }
        }
    }
    if (!SortEntries(entries, sort, stop)) return {{}, ERROR_CANCELLED};
    return {std::move(entries)};
}

std::vector<DockStackEntry> ListDockStackFolder(const std::wstring& folder, DockStackSort sort) {
    return ReadDockStackFolder(folder, sort).entries;
}

bool IsDockStackAppNoise(const std::wstring& name) {
    const std::wstring l = Lower(name);
    for (const wchar_t* k : {L"uninstall", L"卸载", L"readme", L"read me", L"release notes", L"help", L"帮助",
                             L"documentation", L"website", L"官方网站", L"manual", L"license"}) {
        if (l.find(k) != std::wstring::npos) return true;
    }
    return false;
}

DockFanPoint DockFanItemCenter(int i) noexcept {
    const float d = 10.0f + kDockFanIcon * 0.5f + kDockFanStep * static_cast<float>(std::max(0, i));
    const float theta = d / kFanRadius;
    return {kFanRadius * (1.0f - std::cos(theta)), -kFanRadius * std::sin(theta)};
}

int DockFanCapacity(float room_dip) noexcept {
    // Rows whose centre plus half an icon and a 12 DIP margin stay inside the room, less the
    // 在 Pulse 中打开 row on top.
    int rows = 0;
    while (rows < kFanMaxFiles + 1 && -DockFanItemCenter(rows).y + kDockFanIcon * 0.5f + 12.0f <= room_dip) ++rows;
    return std::max(0, rows - 1);
}

DockStackView ResolveDockStackView(DockStackView requested, bool is_apps, uint8_t dock_edge,
                                   size_t item_count, int fan_capacity) noexcept {
    if (is_apps) return DockStackView::Grid;
    const bool fan_possible = dock_edge == 0 && fan_capacity >= 3;
    switch (requested) {
    case DockStackView::Fan: return fan_possible ? DockStackView::Fan : DockStackView::Grid;
    case DockStackView::Grid: return DockStackView::Grid;
    case DockStackView::List: return DockStackView::List;
    case DockStackView::Automatic:
    default:
        return (fan_possible && item_count > 0) ? DockStackView::Fan : DockStackView::Grid;
    }
}

// ---------------------------------------------------------------------------------------------
// Popup
// ---------------------------------------------------------------------------------------------

struct DockStackPopup::Impl {
    HWND hwnd = nullptr;
    OpenFn open_fn;
    DockStackRequest req;
    DockStackView view = DockStackView::Grid;
    std::vector<std::wstring> nav;           // grid/list subfolders opened inside the stack
    std::vector<DockStackEntry> entries;     // the current folder's items (sorted)
    DockStackLoader<DockStackListing> folders;
    DockStackLoader<StackIcon> images;
    std::shared_ptr<AppsCache> apps_cache = std::make_shared<AppsCache>();
    bool loading = false;
    DWORD load_error = ERROR_SUCCESS;
    int shown = 0;                           // items laid out (fan: newest that fit)
    bool open = false, closing = false;
    double anim_start = 0.0;
    float forced_progress = -1.0f;
    int hover = kHitNone, pressed = kHitNone;
    float scroll = 0.0f, scroll_max = 0.0f;
    bool had_foreground = false;
    bool mouse_was_down = true;
    std::wstring closed_key;
    ULONGLONG closed_tick = 0;
    // 弹簧文件夹 (spring-loaded): the stack as a drop target.
    DropFn drop_fn;
    ComPtr<IDropTarget> drop_target;
    bool drop_registered = false;
    bool drag_inside = false;
    std::vector<std::wstring> drag_paths;
    int spring_hit = kHitNone;
    ULONGLONG spring_due = 0, spring_leave_at = 0;

    // Layout, window-relative DIP.
    float win_w = 0, win_h = 0;           // DIP
    int px_x = 0, px_y = 0, px_w = 0, px_h = 0;
    D2D1_POINT_2F fan_origin{};           // top centre of the Dock icon
    std::vector<float> label_w;           // fan label widths (index shown = open item)
    D2D1_RECT_F panel{};                  // grid/list panel
    D2D1_POINT_2F arrow_tip{};
    bool has_arrow = false;
    int cols = 1, rows_visible = 1;

    // Rendering.
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTextFormat> fmt_label, fmt_caption, fmt_title, fmt_link, fmt_empty;
    ComPtr<IDWriteInlineObject> ellipsis_label, ellipsis_caption;
    ComPtr<ID2D1DCRenderTarget> rt;
    HDC mem_dc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ old_bmp = nullptr;
    void* dib_bits = nullptr;
    int dib_w = 0, dib_h = 0;
    std::unordered_map<int, ComPtr<ID2D1Bitmap>> icons; // a null value keeps a failed request from looping
    DockStackRange requested_icons;

    ~Impl() {
        CancelLoads();
        ReleaseSurface();
        if (drop_registered && hwnd && IsWindow(hwnd)) RevokeDragDrop(hwnd);
        if (hwnd && IsWindow(hwnd)) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            DestroyWindow(hwnd);
        }
    }

    bool EnsureFactories() {
        if (!d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))) return false;
        if (!dwrite && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                  reinterpret_cast<IUnknown**>(dwrite.GetAddressOf())))) {
            return false;
        }
        auto make = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                        ComPtr<IDWriteTextFormat>& f, ComPtr<IDWriteInlineObject>* ellipsis) {
            if (f) return;
            if (FAILED(dwrite->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &f)) || !f) return;
            f->SetTextAlignment(align);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            if (ellipsis && SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(f.Get(), ellipsis->GetAddressOf()))) {
                const DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                f->SetTrimming(&trim, ellipsis->Get());
            }
        };
        make(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, fmt_label, &ellipsis_label);
        make(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, fmt_caption, &ellipsis_caption);
        make(14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, fmt_title, nullptr);
        make(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, fmt_link, nullptr);
        make(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, fmt_empty, nullptr);
        return fmt_label && fmt_caption && fmt_title && fmt_link && fmt_empty;
    }

    float TextWidth(const std::wstring& s, IDWriteTextFormat* f) const {
        ComPtr<IDWriteTextLayout> layout;
        if (!dwrite || !f || FAILED(dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), f, 2000.0f,
                                                             40.0f, &layout)) || !layout) {
            return static_cast<float>(s.size()) * 7.0f;
        }
        DWRITE_TEXT_METRICS m{};
        layout->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    }

    std::wstring CurrentFolder() const { return nav.empty() ? req.folder : nav.back(); }

    std::wstring CurrentTitle() const {
        if (nav.empty()) return req.title;
        const std::wstring& p = nav.back();
        const size_t slash = p.find_last_of(L"\\/");
        return slash == std::wstring::npos ? p : p.substr(slash + 1);
    }

    bool EnsureWindow() {
        if (hwnd) return true;
        static ATOM atom = 0;
        if (!atom) {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.lpfnWndProc = &Impl::WndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kClassName;
            atom = RegisterClassExW(&wc);
            if (!atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        }
        hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kClassName, L"", WS_POPUP,
                               0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd) return false;
        // Files can be dropped on any open stack; a spring-loaded one is opened by the drag itself.
        drop_target.Attach(new DropTarget(this));
        drop_registered = SUCCEEDED(RegisterDragDrop(hwnd, drop_target.Get()));
        return true;
    }

    void ReleaseSurface() {
        rt.Reset();
        icons.clear();
        requested_icons = {};
        if (mem_dc) {
            if (old_bmp) SelectObject(mem_dc, old_bmp);
            DeleteDC(mem_dc);
            mem_dc = nullptr;
        }
        if (dib) {
            DeleteObject(dib);
            dib = nullptr;
        }
        old_bmp = nullptr;
        dib_bits = nullptr;
        dib_w = dib_h = 0;
    }

    bool EnsureSurface() {
        if (px_w <= 0 || px_h <= 0) return false;
        if (dib && dib_w == px_w && dib_h == px_h && rt) return true;
        if (dib) {
            SelectObject(mem_dc, old_bmp);
            DeleteObject(dib);
            dib = nullptr;
        }
        if (!mem_dc) mem_dc = CreateCompatibleDC(nullptr);
        if (!mem_dc) return false;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = px_w;
        bi.bmiHeader.biHeight = -px_h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(mem_dc, &bi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
        if (!dib) return false;
        HGDIOBJ prev = SelectObject(mem_dc, dib);
        if (!old_bmp) old_bmp = prev;
        dib_w = px_w;
        dib_h = px_h;
        if (!rt) {
            const auto props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
            if (FAILED(d2d->CreateDCRenderTarget(&props, &rt)) || !rt) return false;
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        return true;
    }

    DockStackRange VisibleRange() const {
        if (view == DockStackView::Fan) return {0, shown};
        const auto row = view == DockStackView::List ? kListRow : kGridCellH;
        return VisibleDockStackRange(shown, cols, rows_visible, row, scroll);
    }

    void RequestIcons() {
        const auto visible = VisibleRange();
        if (requested_icons == visible) return;
        requested_icons = visible;
        if (icons.size() > 96) {
            std::erase_if(icons, [&](const auto& kv) { return kv.first < visible.first || kv.first >= visible.end; });
        }
        std::vector<std::pair<int, DockStackEntry>> missing;
        for (int i = visible.first; i < visible.end; ++i) {
            if (!icons.contains(i)) missing.emplace_back(i, entries[static_cast<size_t>(i)]);
        }
        if (missing.empty()) {
            images.Cancel();
            return;
        }
        const float size = view == DockStackView::Fan ? kDockFanIcon : view == DockStackView::List ? kListIcon : kGridIcon;
        const int want = std::clamp(static_cast<int>(std::ceil(size * req.scale)), 32, 256);
        images.Start([batch = std::move(missing), want](const auto& job) {
            ShellApartment com;
            for (const auto& [index, entry] : batch) {
                if (job.stop.stop_requested()) return;
                StackIcon icon;
                if (SUCCEEDED(com.hr)) icon = ReadIcon(entry, want, job.stop);
                icon.index = index;
                if (!job.Publish(std::move(icon))) return;
            }
        });
    }

    void UploadIcons() {
        std::vector<StackIcon> ready;
        images.Take(ready);
        for (const auto& icon : ready) {
            ComPtr<ID2D1Bitmap> bitmap;
            if (!icon.pixels.empty()) {
                rt->CreateBitmap(D2D1::SizeU(icon.width, icon.height), icon.pixels.data(), icon.width * 4,
                                 D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                                         D2D1_ALPHA_MODE_PREMULTIPLIED)),
                                 &bitmap);
            }
            icons.emplace(icon.index, std::move(bitmap));
        }
    }

    // -----------------------------------------------------------------------------------------
    // Layout
    // -----------------------------------------------------------------------------------------

    void CancelLoads() {
        folders.Cancel();
        images.Cancel();
        spring_hit = kHitNone;
        if (hwnd) KillTimer(hwnd, kTimerSpring);
    }

    void ApplyListing() {
        std::vector<DockStackListing> ready;
        const bool ok = folders.Take(ready);
        if (ok && ready.empty()) return;
        loading = false;
        load_error = ok ? ready.back().error : ERROR_GEN_FAILURE;
        if (!load_error) entries = std::move(ready.back().entries);
        if (nav.empty()) {
            view = ResolveDockStackView(req.view, req.is_apps, req.dock_edge, entries.size(), DockFanCapacity(RoomAboveDip()));
            if (view == DockStackView::Fan && entries.empty()) view = DockStackView::Grid;
        }
        hover = pressed = spring_hit = kHitNone;
    }

    void LoadEntries() {
        CancelLoads();
        entries.clear();
        icons.clear();
        requested_icons = {};
        scroll = scroll_max = 0.0f;
        load_error = ERROR_SUCCESS;
        view = req.view == DockStackView::List && !req.is_apps ? DockStackView::List : DockStackView::Grid;
        loading = folders.Start([folder = CurrentFolder(), sort = req.sort, apps = req.is_apps && nav.empty(),
                                 cache = apps_cache](const auto& job) {
            job.Publish(apps ? EnumerateApps(*cache, job.stop) : ReadDockStackFolder(folder, sort, job.stop));
        });
        if (!loading) {
            load_error = ERROR_NOT_ENOUGH_MEMORY;
        } else if (req.headless && !req.poll_headless) {
            if (folders.Wait()) ApplyListing();
            else {
                folders.Cancel();
                loading = false;
                load_error = ERROR_TIMEOUT;
            }
        }
    }

    float RoomAboveDip() const {
        return static_cast<float>(req.icon_screen.top - req.work_screen.top) / req.scale - 8.0f;
    }

    void Layout() {
        const float s = req.scale;
        const float icon_cx = (req.icon_screen.left + req.icon_screen.right) * 0.5f;
        const float icon_cy = (req.icon_screen.top + req.icon_screen.bottom) * 0.5f;
        has_arrow = false;
        if (view == DockStackView::Fan) {
            const int capacity = DockFanCapacity(RoomAboveDip());
            shown = std::min<int>(static_cast<int>(entries.size()), std::min(capacity, kFanMaxFiles));
            label_w.assign(static_cast<size_t>(shown) + 1, 0.0f);
            float max_label = 0.0f;
            for (int i = 0; i <= shown; ++i) {
                const std::wstring& text = (i == shown) ? OpenInPulseText() : entries[static_cast<size_t>(i)].name;
                label_w[static_cast<size_t>(i)] = std::min(250.0f, TextWidth(text, fmt_label.Get())) + 22.0f;
                max_label = std::max(max_label, label_w[static_cast<size_t>(i)]);
            }
            const DockFanPoint top = DockFanItemCenter(shown);
            fan_origin = D2D1::Point2F(16.0f + max_label + 8.0f + kDockFanIcon * 0.5f, 16.0f - top.y + kDockFanIcon * 0.5f);
            win_w = fan_origin.x + top.x + kDockFanIcon * 0.5f + 16.0f;
            win_h = fan_origin.y + 4.0f;
            px_x = static_cast<int>(std::lround(icon_cx - fan_origin.x * s));
            px_y = static_cast<int>(std::lround(req.icon_screen.top - 2.0f * s - fan_origin.y * s));
        } else {
            const bool list = view == DockStackView::List;
            const bool footer = !req.is_apps || !nav.empty();
            const int n = static_cast<int>(entries.size());
            shown = n;
            float room = 0.0f;
            if (req.dock_edge == 0) room = RoomAboveDip() - kArrow - 2.0f * kShadow;
            else room = static_cast<float>(req.work_screen.bottom - req.work_screen.top) / s - 2.0f * kShadow - 16.0f;
            const float chrome = kHeader + (footer ? kFooter : kPad);
            float content_w = 0.0f;
            int total_rows = 0;
            float row_h = 0.0f;
            if (list) {
                cols = 1;
                row_h = kListRow;
                total_rows = n;
                content_w = kListW;
                rows_visible = std::clamp(static_cast<int>((room - chrome) / row_h), 1, 14);
            } else {
                cols = req.is_apps ? std::clamp(static_cast<int>(std::ceil(std::sqrt(std::max(1, n)))), 4, 7)
                                   : std::clamp(static_cast<int>(std::ceil(std::sqrt(std::max(1, n)))), 3, 6);
                if (n > 0 && n < cols) cols = n;
                cols = std::max(cols, 3);
                row_h = kGridCellH;
                total_rows = (n + cols - 1) / cols;
                content_w = cols * kGridCellW;
                rows_visible = std::clamp(static_cast<int>((room - chrome) / row_h), 1, 5);
            }
            rows_visible = std::max(1, std::min(rows_visible, std::max(1, total_rows)));
            scroll_max = std::max(0.0f, (total_rows - rows_visible) * row_h);
            const float pw = content_w + 2.0f * kPad;
            const float ph = chrome + rows_visible * row_h;
            const float arrow = (req.dock_edge == 0) ? kArrow : 0.0f;
            win_w = pw + 2.0f * kShadow;
            win_h = ph + 2.0f * kShadow + arrow;
            panel = D2D1::RectF(kShadow, kShadow, kShadow + pw, kShadow + ph);
            const float work_l = static_cast<float>(req.work_screen.left), work_r = static_cast<float>(req.work_screen.right);
            const float work_t = static_cast<float>(req.work_screen.top), work_b = static_cast<float>(req.work_screen.bottom);
            if (req.dock_edge == 0) {
                float x = icon_cx - win_w * 0.5f * s;
                x = std::clamp(x, work_l - kShadow * s + 4.0f, std::max(work_l, work_r - (win_w - kShadow) * s - 4.0f));
                px_x = static_cast<int>(std::lround(x));
                px_y = static_cast<int>(std::lround(req.icon_screen.top - 4.0f * s - (win_h - kShadow) * s));
                has_arrow = true;
                arrow_tip = D2D1::Point2F(std::clamp((icon_cx - px_x) / s, panel.left + 22.0f, panel.right - 22.0f),
                                          panel.bottom + kArrow);
            } else {
                const float x = (req.dock_edge == 1) ? req.icon_screen.right + 8.0f * s - kShadow * s
                                                     : req.icon_screen.left - 8.0f * s - (win_w - kShadow) * s;
                float y = icon_cy - win_h * 0.5f * s;
                y = std::clamp(y, work_t - kShadow * s, std::max(work_t, work_b - (win_h - kShadow) * s));
                px_x = static_cast<int>(std::lround(x));
                px_y = static_cast<int>(std::lround(y));
            }
        }
        px_w = std::max(1, static_cast<int>(std::ceil(win_w * s)));
        px_h = std::max(1, static_cast<int>(std::ceil(win_h * s)));
    }

    // -----------------------------------------------------------------------------------------
    // Hit testing (window DIP)
    // -----------------------------------------------------------------------------------------

    D2D1_RECT_F FanIconRect(int i) const {
        const DockFanPoint c = DockFanItemCenter(i);
        const float x = fan_origin.x + c.x, y = fan_origin.y + c.y, h = kDockFanIcon * 0.5f;
        return D2D1::RectF(x - h, y - h, x + h, y + h);
    }

    D2D1_RECT_F FanLabelRect(int i) const {
        const D2D1_RECT_F ic = FanIconRect(i);
        const float cy = (ic.top + ic.bottom) * 0.5f;
        const float w = label_w.empty() ? 80.0f : label_w[static_cast<size_t>(std::min<int>(i, static_cast<int>(label_w.size()) - 1))];
        return D2D1::RectF(ic.left - 8.0f - w, cy - 12.0f, ic.left - 8.0f, cy + 12.0f);
    }

    float ContentTop() const { return panel.top + kHeader; }

    D2D1_RECT_F CellRect(int index) const {
        if (view == DockStackView::List) {
            const float top = ContentTop() + index * kListRow - scroll;
            return D2D1::RectF(panel.left + 6.0f, top, panel.right - 6.0f, top + kListRow);
        }
        const int r = index / cols, c = index % cols;
        const float left = panel.left + kPad + c * kGridCellW;
        const float top = ContentTop() + r * kGridCellH - scroll;
        return D2D1::RectF(left, top, left + kGridCellW, top + kGridCellH);
    }

    D2D1_RECT_F BackRect() const { return D2D1::RectF(panel.left + 8.0f, panel.top + 8.0f, panel.left + 36.0f, panel.top + 36.0f); }
    D2D1_RECT_F LinkRect() const {
        return D2D1::RectF(panel.right - 170.0f, panel.bottom - kFooter + 4.0f, panel.right - 12.0f, panel.bottom - 4.0f);
    }
    D2D1_RECT_F RetryRect() const {
        const float cy = ContentTop() + (view == DockStackView::List ? kListRow : kGridCellH) * 0.5f;
        return D2D1::RectF(panel.right - 88.0f, cy - 14.0f, panel.right - kPad, cy + 14.0f);
    }
    bool HasFooter() const { return !req.is_apps || !nav.empty(); }

    static bool In(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

    int HitTest(float x, float y) const {
        if (closing) return kHitNone;
        if (view == DockStackView::Fan) {
            for (int i = 0; i <= shown; ++i) {
                if (In(FanIconRect(i), x, y) || In(FanLabelRect(i), x, y)) return i == shown ? kHitOpenFolder : i;
            }
            return kHitNone;
        }
        if (!nav.empty() && In(BackRect(), x, y)) return kHitBack;
        if (HasFooter() && In(LinkRect(), x, y)) return kHitOpenFolder;
        const float top = ContentTop();
        const float bottom = top + rows_visible * (view == DockStackView::List ? kListRow : kGridCellH);
        if (y < top || y >= bottom) return kHitNone;
        if (load_error && In(RetryRect(), x, y)) return kHitRetry;
        const auto visible = VisibleRange();
        for (int i = visible.first; i < visible.end; ++i) {
            if (In(CellRect(i), x, y)) return i;
        }
        return kHitNone;
    }

    // -----------------------------------------------------------------------------------------
    // Painting
    // -----------------------------------------------------------------------------------------

    float Progress(double now) const {
        if (forced_progress >= 0.0f) return forced_progress;
        const float dur = (view == DockStackView::Fan) ? (closing ? kFanCloseMs : kFanOpenMs + kFanCascadeMs * shown)
                                                       : (closing ? kPanelCloseMs : kPanelOpenMs);
        const float t = Clamp01(static_cast<float>((now - anim_start) / dur));
        return closing ? 1.0f - t : t;
    }

    bool Animating(double now) const {
        if (forced_progress >= 0.0f) return false;
        const float dur = (view == DockStackView::Fan) ? (closing ? kFanCloseMs : kFanOpenMs + kFanCascadeMs * shown)
                                                       : (closing ? kPanelCloseMs : kPanelOpenMs);
        return (now - anim_start) < dur;
    }

    D2D1_COLOR_F Ink(float a = 1.0f) const {
        return req.dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f * a) : D2D1::ColorF(0.06f, 0.07f, 0.09f, 0.92f * a);
    }

    void DrawOpenFolderGlyph(ID2D1SolidColorBrush* br, const D2D1_RECT_F& r, float alpha) {
        const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f, rad = (r.right - r.left) * 0.42f;
        br->SetColor(D2D1::ColorF(0.10f, 0.48f, 1.0f, 0.96f * alpha));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), br);
        br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.32f * alpha));
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad - 0.5f, rad - 0.5f), br, 1.0f);
        br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha));
        const float a = rad * 0.46f, st = std::max(2.0f, rad * 0.14f);
        rt->DrawLine(D2D1::Point2F(cx - a, cy), D2D1::Point2F(cx + a, cy), br, st);
        rt->DrawLine(D2D1::Point2F(cx + a * 0.25f, cy - a * 0.72f), D2D1::Point2F(cx + a, cy), br, st);
        rt->DrawLine(D2D1::Point2F(cx + a * 0.25f, cy + a * 0.72f), D2D1::Point2F(cx + a, cy), br, st);
    }

    void DrawGenericIcon(ID2D1SolidColorBrush* br, const D2D1_RECT_F& r, bool dir, float alpha) {
        const float w = r.right - r.left;
        if (dir) {
            br->SetColor(D2D1::ColorF(0.30f, 0.62f, 0.98f, alpha));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + w * 0.06f, r.top + w * 0.22f, r.right - w * 0.06f, r.bottom - w * 0.12f), w * 0.08f, w * 0.08f), br);
        } else {
            br->SetColor(D2D1::ColorF(0.95f, 0.95f, 0.97f, alpha));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + w * 0.18f, r.top + w * 0.06f, r.right - w * 0.18f, r.bottom - w * 0.06f), w * 0.06f, w * 0.06f), br);
        }
    }

    void DrawEntryIcon(ID2D1SolidColorBrush* br, int index, const D2D1_RECT_F& r, float alpha) {
        const auto it = icons.find(index);
        if (it != icons.end() && it->second) {
            auto* bmp = it->second.Get();
            const D2D1_SIZE_F sz = bmp->GetSize();
            const float k = std::min((r.right - r.left) / std::max(1.0f, sz.width), (r.bottom - r.top) / std::max(1.0f, sz.height));
            const float w = sz.width * k, h = sz.height * k;
            const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
            rt->DrawBitmap(bmp, D2D1::RectF(cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f), alpha,
                           D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            DrawGenericIcon(br, r, entries[static_cast<size_t>(index)].is_dir, alpha);
        }
    }

    void PaintFan(ID2D1SolidColorBrush* br, float progress) {
        const float total = kFanOpenMs + kFanCascadeMs * shown;
        for (int i = shown; i >= 0; --i) {
            float e = 0.0f;
            if (forced_progress >= 0.0f) {
                e = EaseOutBack(Clamp01((progress * total - kFanCascadeMs * i) / kFanOpenMs));
            } else if (closing) {
                const float t = Clamp01(1.0f - progress);           // 0 -> 1 while closing
                const float lag = 0.06f * (shown - i) / std::max(1, shown); // the top goes first
                e = 1.0f - EaseInCubic(Clamp01((t - lag) / (1.0f - 0.06f)));
            } else {
                const float ms = progress * total;
                e = EaseOutBack(Clamp01((ms - kFanCascadeMs * i) / kFanOpenMs));
            }
            if (e <= 0.001f) continue;
            const DockFanPoint c = DockFanItemCenter(i);
            // Each item travels from the Dock icon to its place on the arc.
            const float x = fan_origin.x + c.x * e;
            const float y = fan_origin.y + kDockFanIcon * 0.5f + (c.y - kDockFanIcon * 0.5f) * e;
            const float size = kDockFanIcon * (0.42f + 0.58f * std::min(1.0f, e));
            const float alpha = Clamp01(e * 1.7f);
            const D2D1_RECT_F ir = D2D1::RectF(x - size * 0.5f, y - size * 0.5f, x + size * 0.5f, y + size * 0.5f);
            const bool hot = (hover == (i == shown ? kHitOpenFolder : i));
            // A soft contact shadow lifts each icon off busy wallpapers.
            br->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f * alpha));
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y + size * 0.42f), size * 0.38f, size * 0.09f), br);
            if (i == shown) DrawOpenFolderGlyph(br, ir, alpha);
            else DrawEntryIcon(br, i, ir, alpha);
            if (hot) {
                br->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha));
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ir.left - 3, ir.top - 3, ir.right + 3, ir.bottom + 3), 10.0f, 10.0f), br);
            }
            // The name pill to the left, fading in as the item lands.
            const float la = Clamp01((e - 0.35f) / 0.65f) * alpha;
            if (la <= 0.01f) continue;
            const float w = label_w[static_cast<size_t>(i)];
            const D2D1_RECT_F lr = D2D1::RectF(ir.left - 8.0f - w, y - 12.0f, ir.left - 8.0f, y + 12.0f);
            if (hot) br->SetColor(D2D1::ColorF(0.04f, 0.42f, 0.96f, 0.96f * la));
            else if (req.dark) br->SetColor(D2D1::ColorF(0.13f, 0.13f, 0.15f, 0.84f * la));
            else br->SetColor(D2D1::ColorF(0.98f, 0.98f, 0.99f, 0.90f * la));
            rt->FillRoundedRectangle(D2D1::RoundedRect(lr, 12.0f, 12.0f), br);
            if (!req.dark && !hot) {
                br->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f * la));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lr.left + 0.5f, lr.top + 0.5f, lr.right - 0.5f, lr.bottom - 0.5f), 11.5f, 11.5f), br, 1.0f);
            }
            br->SetColor(hot ? D2D1::ColorF(1, 1, 1, la) : Ink(la));
            const std::wstring& text = (i == shown) ? OpenInPulseText() : entries[static_cast<size_t>(i)].name;
            rt->DrawText(text.c_str(), static_cast<UINT32>(text.size()), fmt_label.Get(),
                         D2D1::RectF(lr.left + 11.0f, lr.top, lr.right - 9.0f, lr.bottom), br,
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    void PaintPanel(ID2D1SolidColorBrush* br, float progress) {
        const float e = closing ? EaseInCubic(progress) : EaseOutCubic(progress);
        const float alpha = Clamp01(e * 1.2f);
        const float k = 0.92f + 0.08f * e;
        const D2D1_POINT_2F pivot = has_arrow ? arrow_tip
            : D2D1::Point2F(req.dock_edge == 1 ? panel.left : panel.right, (panel.top + panel.bottom) * 0.5f);
        const D2D1::Matrix3x2F base = D2D1::Matrix3x2F::Scale(req.scale, req.scale);
        rt->SetTransform(D2D1::Matrix3x2F::Scale(k, k, pivot) * base);
        const float r = 14.0f;
        // Soft shadow.
        for (int i = 6; i >= 1; --i) {
            const float g = i * 3.0f;
            br->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.028f * alpha));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(panel.left - g * 0.6f, panel.top - g * 0.3f + 4.0f,
                                                                   panel.right + g * 0.6f, panel.bottom + g * 0.8f + 4.0f),
                                                       r + g, r + g), br);
        }
        const D2D1_COLOR_F fill = req.dark ? D2D1::ColorF(0.14f, 0.14f, 0.16f, 0.95f * alpha)
                                           : D2D1::ColorF(0.97f, 0.97f, 0.98f, 0.96f * alpha);
        br->SetColor(fill);
        rt->FillRoundedRectangle(D2D1::RoundedRect(panel, r, r), br);
        br->SetColor(req.dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * alpha) : D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f * alpha));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(panel.left + 0.5f, panel.top + 0.5f, panel.right - 0.5f, panel.bottom - 0.5f), r - 0.5f, r - 0.5f), br, 1.0f);
        if (has_arrow) {
            ComPtr<ID2D1PathGeometry> tri;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(arrow_tip.x - kArrow * 1.3f, panel.bottom - 1.0f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(arrow_tip);
                sink->AddLine(D2D1::Point2F(arrow_tip.x + kArrow * 1.3f, panel.bottom - 1.0f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                br->SetColor(fill);
                rt->FillGeometry(tri.Get(), br);
            }
        }
        // Header: back chevron and title.
        if (!nav.empty()) {
            const D2D1_RECT_F b = BackRect();
            if (hover == kHitBack) {
                br->SetColor(req.dark ? D2D1::ColorF(1, 1, 1, 0.12f * alpha) : D2D1::ColorF(0, 0, 0, 0.07f * alpha));
                rt->FillRoundedRectangle(D2D1::RoundedRect(b, 7.0f, 7.0f), br);
            }
            br->SetColor(Ink(alpha));
            const float cx = (b.left + b.right) * 0.5f, cy = (b.top + b.bottom) * 0.5f;
            rt->DrawLine(D2D1::Point2F(cx + 3.0f, cy - 6.0f), D2D1::Point2F(cx - 3.0f, cy), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - 3.0f, cy), D2D1::Point2F(cx + 3.0f, cy + 6.0f), br, 1.8f);
        }
        const std::wstring title = CurrentTitle();
        br->SetColor(Ink(alpha));
        rt->DrawText(title.c_str(), static_cast<UINT32>(title.size()), fmt_title.Get(),
                     D2D1::RectF(panel.left + 40.0f, panel.top, panel.right - 40.0f, panel.top + kHeader), br,
                     D2D1_DRAW_TEXT_OPTIONS_CLIP);
        // Content.
        const float top = ContentTop();
        const bool list = view == DockStackView::List;
        const float bottom = top + rows_visible * (list ? kListRow : kGridCellH);
        if (shown == 0) {
            auto id = loading ? l10n::StringId::PickerLoading : l10n::StringId::FolderEmpty;
            float right = panel.right - kPad;
            if (load_error) {
                id = req.is_apps ? l10n::StringId::DockStackAppsFailed : l10n::StringId::TreeReadFailed;
                const auto button = RetryRect();
                right = button.left - 8.0f;
                const float strength = pressed == kHitRetry ? 0.25f : hover == kHitRetry ? 0.18f : 0.10f;
                br->SetColor(Ink(strength * alpha));
                rt->FillRoundedRectangle(D2D1::RoundedRect(button, 7.0f, 7.0f), br);
                br->SetColor(Ink(alpha));
                const auto retry = l10n::Get(l10n::StringId::RecoveryRetry);
                rt->DrawText(retry.data(), static_cast<UINT32>(retry.size()), fmt_empty.Get(), button, br,
                             D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            const auto status = l10n::Get(id);
            br->SetColor(Ink((load_error ? 0.85f : 0.64f) * alpha));
            rt->DrawText(status.data(), static_cast<UINT32>(status.size()), fmt_empty.Get(),
                         D2D1::RectF(panel.left + kPad, top, right, bottom), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        rt->PushAxisAlignedClip(D2D1::RectF(panel.left, top, panel.right, bottom), D2D1_ANTIALIAS_MODE_ALIASED);
        const auto visible = VisibleRange();
        for (int i = visible.first; i < visible.end; ++i) {
            const D2D1_RECT_F c = CellRect(i);
            const auto& entry = entries[static_cast<size_t>(i)];
            const bool hot = hover == i;
            if (hot) {
                br->SetColor(req.dark ? D2D1::ColorF(1, 1, 1, (pressed == i ? 0.18f : 0.11f) * alpha)
                                      : D2D1::ColorF(0, 0, 0, (pressed == i ? 0.10f : 0.06f) * alpha));
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(c.left + 3, c.top + 2, c.right - 3, c.bottom - 2), 9.0f, 9.0f), br);
            }
            if (list) {
                const float cy = (c.top + c.bottom) * 0.5f;
                DrawEntryIcon(br, i, D2D1::RectF(c.left + 8, cy - kListIcon * 0.5f, c.left + 8 + kListIcon, cy + kListIcon * 0.5f), alpha);
                br->SetColor(Ink(alpha));
                rt->DrawText(entry.name.c_str(), static_cast<UINT32>(entry.name.size()), fmt_label.Get(),
                             D2D1::RectF(c.left + 16 + kListIcon, c.top, c.right - 22, c.bottom), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                if (entry.is_dir) {
                    br->SetColor(Ink(0.45f * alpha));
                    rt->DrawLine(D2D1::Point2F(c.right - 14, cy - 4), D2D1::Point2F(c.right - 10, cy), br, 1.4f);
                    rt->DrawLine(D2D1::Point2F(c.right - 10, cy), D2D1::Point2F(c.right - 14, cy + 4), br, 1.4f);
                }
            } else {
                const float cx = (c.left + c.right) * 0.5f;
                DrawEntryIcon(br, i, D2D1::RectF(cx - kGridIcon * 0.5f, c.top + 8, cx + kGridIcon * 0.5f, c.top + 8 + kGridIcon), alpha);
                br->SetColor(Ink(alpha));
                rt->DrawText(entry.name.c_str(), static_cast<UINT32>(entry.name.size()), fmt_caption.Get(),
                             D2D1::RectF(c.left + 4, c.top + 8 + kGridIcon + 4, c.right - 4, c.bottom - 6), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        rt->PopAxisAlignedClip();
        // Scroll indicator.
        if (scroll_max > 0.5f) {
            const float track = bottom - top - 8.0f;
            const float vis = rows_visible * (list ? kListRow : kGridCellH);
            const float thumb = std::max(24.0f, track * vis / (vis + scroll_max));
            const float y0 = top + 4.0f + (track - thumb) * (scroll / scroll_max);
            br->SetColor(Ink(0.28f * alpha));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(panel.right - 7.0f, y0, panel.right - 4.0f, y0 + thumb), 1.5f, 1.5f), br);
        }
        if (HasFooter()) {
            br->SetColor(req.dark ? D2D1::ColorF(1, 1, 1, 0.08f * alpha) : D2D1::ColorF(0, 0, 0, 0.07f * alpha));
            rt->DrawLine(D2D1::Point2F(panel.left + 12, panel.bottom - kFooter), D2D1::Point2F(panel.right - 12, panel.bottom - kFooter), br, 1.0f);
            const std::wstring link = OpenInPulseText() + L" \u203A";
            br->SetColor(hover == kHitOpenFolder ? D2D1::ColorF(0.10f, 0.50f, 1.0f, alpha)
                                                 : D2D1::ColorF(0.16f, 0.54f, 1.0f, 0.86f * alpha));
            rt->DrawText(link.c_str(), static_cast<UINT32>(link.size()), fmt_link.Get(), LinkRect(), br);
        }
        rt->SetTransform(base);
    }

    // Paints the current frame into the DIB; returns true when another frame is needed.
    bool Paint() {
        if (!EnsureFactories() || !EnsureSurface()) return false;
        RECT rc{0, 0, px_w, px_h};
        if (FAILED(rt->BindDC(mem_dc, &rc))) return false;
        if (!closing) {
            RequestIcons();
            if (req.headless && shown > 0) images.Wait();
            UploadIcons();
        }
        const double now = NowMs();
        const float progress = Progress(now);
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Scale(req.scale, req.scale));
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        ComPtr<ID2D1SolidColorBrush> br;
        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br);
        if (br) {
            if (view == DockStackView::Fan) PaintFan(br.Get(), progress);
            else PaintPanel(br.Get(), progress);
        }
        const HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            rt.Reset();
            icons.clear();
            requested_icons = {};
            return true;
        }
        return Animating(now);
    }

    void Present() {
        if (!hwnd || req.headless) return;
        HDC screen = GetDC(nullptr);
        POINT dst{px_x, px_y}, src{0, 0};
        SIZE size{px_w, px_h};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd, screen, &dst, &size, mem_dc, &src, 0, &bf, ULW_ALPHA);
        ReleaseDC(nullptr, screen);
    }

    void PollListing() {
        if (!closing && loading && folders.Ready()) {
            ApplyListing();
            Layout();
            if (view == DockStackView::Fan) anim_start = NowMs();
        }
    }

    void Frame() {
        if (!open || req.headless) return;
        PollListing();
        const bool more = Paint();
        Present();
        if (closing && !Animating(NowMs())) {
            FinishClose();
            return;
        }
        if (hwnd) {
            if (more) SetTimer(hwnd, kTimerFrame, 8, nullptr);
            else KillTimer(hwnd, kTimerFrame);
        }
    }

    // -----------------------------------------------------------------------------------------
    // Open / close / navigation
    // -----------------------------------------------------------------------------------------

    bool Show(const DockStackRequest& r) {
        if (open) FinishClose();
        req = r;
        if (req.scale < 0.5f) req.scale = 1.0f;
        nav.clear();
        if (!EnsureFactories()) return false;
        if (!req.headless && !EnsureWindow()) return false;
        LoadEntries();
        Layout();
        open = true;
        closing = false;
        hover = pressed = kHitNone;
        anim_start = NowMs();
        had_foreground = false;
        mouse_was_down = true;
        drag_inside = false;
        spring_hit = kHitNone;
        spring_leave_at = 0;
        if (req.headless) return true;
        Frame();
        SetWindowPos(hwnd, HWND_TOPMOST, px_x, px_y, px_w, px_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (!req.spring) {   // a drag in progress keeps its own window in front
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
        }
        SetTimer(hwnd, kTimerWatch, 40, nullptr);
        return true;
    }

    void Relayout() {
        Layout();
        anim_start = NowMs() - 1000.0; // already open: no entrance animation
        hover = pressed = kHitNone;
        if (hwnd && !req.headless) {
            Frame();
            SetWindowPos(hwnd, HWND_TOPMOST, px_x, px_y, px_w, px_h, SWP_NOACTIVATE);
        }
    }

    void Close(bool animate) {
        if (!open || closing) return;
        CancelLoads();
        if (!animate || !hwnd || req.headless) {
            FinishClose();
            return;
        }
        closed_key = req.key;
        closed_tick = GetTickCount64();
        // Reverse from wherever the entrance animation is.
        const double now = NowMs();
        const float p = Progress(now);
        closing = true;
        const float dur = (view == DockStackView::Fan) ? kFanCloseMs : kPanelCloseMs;
        anim_start = now - (1.0f - p) * dur;
        hover = kHitNone;
        Frame();
    }

    void FinishClose() {
        if (!open) return;
        CancelLoads();
        open = false;
        closing = false;
        loading = false;
        load_error = ERROR_SUCCESS;
        shown = 0;
        closed_key = req.key;
        closed_tick = GetTickCount64();
        drag_inside = false;
        spring_hit = kHitNone;
        if (hwnd) {
            KillTimer(hwnd, kTimerFrame);
            KillTimer(hwnd, kTimerWatch);
            KillTimer(hwnd, kTimerSpring);
            if (GetCapture() == hwnd) ReleaseCapture();
            ShowWindow(hwnd, SW_HIDE);
        }
        entries.clear();
        nav.clear();
        ReleaseSurface();
    }

    void Activate(int hit) {
        if (!open || closing) return;
        if (hit == kHitRetry && load_error) {
            LoadEntries();
            Relayout();
            return;
        }
        if (hit == kHitBack) {
            if (!nav.empty()) nav.pop_back();
            LoadEntries();
            Relayout();
            return;
        }
        if (hit == kHitOpenFolder) {
            DockStackEntry folder;
            folder.path = CurrentFolder();
            folder.is_dir = true;
            Close(true);
            if (open_fn && !folder.path.empty()) open_fn(folder);
            return;
        }
        if (hit < 0 || hit >= static_cast<int>(entries.size())) return;
        const DockStackEntry entry = entries[static_cast<size_t>(hit)];
        if (entry.is_dir) {
            // A subfolder opens inside the stack, in the Grid (or stays a List), as on the Mac.
            nav.push_back(entry.path);
            if (view == DockStackView::Fan) req.view = DockStackView::Grid;
            LoadEntries();
            Relayout();
            return;
        }
        Close(true);
        if (open_fn) open_fn(entry);
    }

    void OnMouse(UINT msg, int x, int y) {
        const float dx = x / req.scale, dy = y / req.scale;
        const int hit = HitTest(dx, dy);
        switch (msg) {
        case WM_MOUSEMOVE:
            if (hit != hover) {
                hover = hit;
                Frame();
            }
            {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            break;
        case WM_LBUTTONDOWN:
            pressed = hit;
            SetCapture(hwnd);
            Frame();
            break;
        case WM_LBUTTONUP:
            if (GetCapture() == hwnd) ReleaseCapture();
            if (hit != kHitNone && hit == pressed) {
                pressed = kHitNone;
                Activate(hit);
            } else {
                pressed = kHitNone;
                if (hit == kHitNone && view == DockStackView::Fan) Close(true); // a click between fan items
                else Frame();
            }
            break;
        default:
            break;
        }
    }

    // Closes on a click anywhere else, or when another window takes the foreground (also covers a
    // host that could not hand the popup the foreground).
    void Watch() {
        if (!open || closing) return;
        if ((loading && folders.Ready()) || images.Ready()) Frame();
        if (req.spring) {
            SpringWatch();
            return;
        }
        const HWND fg = GetForegroundWindow();
        if (fg == hwnd) had_foreground = true;
        else if (had_foreground) {
            Close(true);
            return;
        }
        const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) ||
                          (GetAsyncKeyState(VK_MBUTTON) & 0x8000);
        if (down && !mouse_was_down) {
            POINT pt{};
            GetCursorPos(&pt);
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            const bool inside = PtInRect(&wr, pt) && HitTest((pt.x - wr.left) / req.scale, (pt.y - wr.top) / req.scale) != kHitNone;
            const bool inside_panel = PtInRect(&wr, pt) && view != DockStackView::Fan &&
                In(panel, (pt.x - wr.left) / req.scale, (pt.y - wr.top) / req.scale);
            if (!inside && !inside_panel) Close(true);
        }
        mouse_was_down = down;
    }

    // A spring-loaded stack lives as long as the drag stays on it or its Dock icon.
    void SpringWatch() {
        POINT pt{};
        GetCursorPos(&pt);
        const RECT wr{px_x, px_y, px_x + px_w, px_y + px_h};
        RECT icon = req.icon_screen;
        InflateRect(&icon, 6, 6);
        const bool buttons = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000);
        if (!buttons && !drag_inside) {   // the drag ended (dropped elsewhere or cancelled)
            Close(true);
            return;
        }
        const bool near_stack = drag_inside || PtInRect(&wr, pt) || PtInRect(&icon, pt);
        const ULONGLONG now = GetTickCount64();
        if (near_stack) spring_leave_at = 0;
        else if (!spring_leave_at) spring_leave_at = now + kSpringLeaveMs;
        else if (now >= spring_leave_at) Close(true);
    }

    // Where a drop at `hit` goes: a folder item itself, else the folder the stack shows.
    std::wstring DropFolderAt(int hit) const {
        if (req.is_apps && nav.empty()) return {};
        if (hit == kHitBack || hit == kHitRetry || load_error) return {};
        if (hit >= 0 && hit < static_cast<int>(entries.size())) {
            const DockStackEntry& e = entries[static_cast<size_t>(hit)];
            if (e.is_dir && !e.is_app) return e.path;
        }
        return CurrentFolder();
    }

    bool Springable(int hit) const {
        return hit == kHitBack ||
               (hit >= 0 && hit < static_cast<int>(entries.size()) && entries[static_cast<size_t>(hit)].is_dir &&
                !entries[static_cast<size_t>(hit)].is_app);
    }

    DWORD DragOverAt(const std::vector<std::wstring>& paths, float x, float y, DWORD key_state, ULONGLONG now) {
        if (!open || closing) return DROPEFFECT_NONE;
        const int hit = HitTest(x, y);
        if (hit != hover) {
            hover = hit;
            if (!req.headless) Frame();
        }
        if (!Springable(hit)) {
            spring_hit = kHitNone;
        } else if (spring_hit != hit) {
            spring_hit = hit;
            spring_due = now + kSpringOpenMs;
            if (hwnd && !req.headless) SetTimer(hwnd, kTimerSpring, 60, nullptr);
        }
        return DockStackDropEffect(paths, DropFolderAt(hit), key_state);
    }

    void SpringTick(ULONGLONG now) {
        if (spring_hit == kHitNone) {
            if (hwnd) KillTimer(hwnd, kTimerSpring);
            return;
        }
        if (now < spring_due) return;
        const int h = spring_hit;
        spring_hit = kHitNone;
        if (hwnd) KillTimer(hwnd, kTimerSpring);
        if (Springable(h)) Activate(h);   // into the folder (or back out), still under the drag
    }

    DWORD DropAt(const std::vector<std::wstring>& paths, float x, float y, DWORD key_state, DWORD allowed) {
        if (!open || closing) return DROPEFFECT_NONE;
        const std::wstring dest = DropFolderAt(HitTest(x, y));
        DWORD eff = DockStackDropEffect(paths, dest, key_state);
        if (eff != DROPEFFECT_NONE && (eff & allowed) == 0) eff = (allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        drag_inside = false;
        spring_hit = kHitNone;
        if (eff == DROPEFFECT_NONE) return eff;
        DropFn fn = drop_fn;
        Close(true);
        if (fn) fn(dest, paths, eff == DROPEFFECT_COPY);
        return eff;
    }

    struct DropTarget final : public IDropTarget {
        explicit DropTarget(Impl* owner) : impl(owner) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_IDropTarget) {
                *ppv = static_cast<IDropTarget*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
        ULONG STDMETHODCALLTYPE Release() override {
            const LONG n = InterlockedDecrement(&refs);
            if (n == 0) delete this;
            return static_cast<ULONG>(n);
        }
        HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD key_state, POINTL pt, DWORD* effect) override {
            impl->drag_paths = DesktopDropManager::ExtractHDropPaths(data);
            impl->drag_inside = true;
            impl->spring_leave_at = 0;
            return DragOver(key_state, pt, effect);
        }
        HRESULT STDMETHODCALLTYPE DragOver(DWORD key_state, POINTL pt, DWORD* effect) override {
            if (!effect) return E_POINTER;
            if (impl->drag_paths.empty()) {
                *effect = DROPEFFECT_NONE;
                return S_OK;
            }
            const DWORD want = impl->DragOverAt(impl->drag_paths, (pt.x - impl->px_x) / impl->req.scale,
                                                (pt.y - impl->px_y) / impl->req.scale, key_state, GetTickCount64());
            *effect = (*effect & want) ? want : DROPEFFECT_NONE;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE DragLeave() override {
            impl->drag_inside = false;
            impl->spring_hit = kHitNone;
            if (impl->hover != kHitNone && impl->open) {
                impl->hover = kHitNone;
                impl->Frame();
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD key_state, POINTL pt, DWORD* effect) override {
            if (!effect) return E_POINTER;
            std::vector<std::wstring> paths = DesktopDropManager::ExtractHDropPaths(data);
            if (paths.empty()) paths = impl->drag_paths;
            impl->drag_paths.clear();
            *effect = impl->DropAt(paths, (pt.x - impl->px_x) / impl->req.scale, (pt.y - impl->px_y) / impl->req.scale,
                                   key_state, *effect);
            return S_OK;
        }
        Impl* impl;
        LONG refs = 1;
    };

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        switch (msg) {
        case WM_TIMER:
            if (wp == kTimerFrame) self->Frame();
            else if (wp == kTimerWatch) self->Watch();
            else if (wp == kTimerSpring) self->SpringTick(GetTickCount64());
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            self->OnMouse(msg, static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)));
            return 0;
        case WM_MOUSELEAVE:
            if (self->hover != kHitNone) {
                self->hover = kHitNone;
                self->Frame();
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (self->view != DockStackView::Fan && self->scroll_max > 0.0f) {
                const float delta = -static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA * 64.0f;
                self->scroll = std::clamp(self->scroll + delta, 0.0f, self->scroll_max);
                POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                ScreenToClient(h, &pt);
                self->hover = self->HitTest(pt.x / self->req.scale, pt.y / self->req.scale);
                self->Frame();
            }
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) self->Close(true);
            else if ((wp == VK_RETURN || wp == VK_F5) && self->load_error) self->Activate(kHitRetry);
            else if (wp == VK_BACK && !self->nav.empty()) self->Activate(kHitBack);
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && self->open) self->Close(true);
            else if (LOWORD(wp) != WA_INACTIVE) self->had_foreground = true;
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_ACTIVATE;
        default:
            break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

DockStackPopup::DockStackPopup() : impl_(std::make_unique<Impl>()) {}
DockStackPopup::~DockStackPopup() = default;
void DockStackPopup::SetOpenHandler(OpenFn fn) { impl_->open_fn = std::move(fn); }
void DockStackPopup::SetDropHandler(DropFn fn) { impl_->drop_fn = std::move(fn); }
bool DockStackPopup::IsSpringLoaded() const noexcept { return impl_->open && !impl_->closing && impl_->req.spring; }
std::wstring DockStackPopup::CurrentFolder() const { return impl_->CurrentFolder(); }
DWORD DockStackPopup::SimulateDragOver(const std::vector<std::wstring>& paths, float x_dip, float y_dip, DWORD key_state,
                                       ULONGLONG now) {
    return impl_->DragOverAt(paths, x_dip, y_dip, key_state, now);
}
void DockStackPopup::SimulateSpringTick(ULONGLONG now) { impl_->SpringTick(now); }
DWORD DockStackPopup::SimulateDrop(const std::vector<std::wstring>& paths, float x_dip, float y_dip, DWORD key_state) {
    return impl_->DropAt(paths, x_dip, y_dip, key_state, DROPEFFECT_COPY | DROPEFFECT_MOVE);
}
POINT DockStackPopup::EntryCenterDip(int index) const {
    const auto& im = *impl_;
    if (!im.open || index < 0 || index >= im.shown) return POINT{-1, -1};
    const D2D1_RECT_F r = im.view == DockStackView::Fan ? im.FanIconRect(index) : im.CellRect(index);
    return POINT{static_cast<LONG>((r.left + r.right) * 0.5f), static_cast<LONG>((r.top + r.bottom) * 0.5f)};
}
int DockStackPopup::EntryIndexByName(const std::wstring& name) const {
    for (size_t i = 0; i < impl_->entries.size(); ++i)
        if (impl_->entries[i].name == name) return static_cast<int>(i);
    return -1;
}
DWORD DockStackPopup::LoadError() const noexcept { return impl_->load_error; }
bool DockStackPopup::PollHeadlessEntries() {
    if (!impl_->open || !impl_->req.headless) return false;
    impl_->PollListing();
    return !impl_->loading;
}
size_t DockStackPopup::LoadedIconCount() const noexcept {
    return static_cast<size_t>(std::count_if(impl_->icons.begin(), impl_->icons.end(),
                                            [](const auto& kv) { return kv.second.Get() != nullptr; }));
}
void DockStackPopup::SimulateClick(float x_dip, float y_dip) {
    impl_->Activate(impl_->HitTest(x_dip, y_dip));
}
bool DockStackPopup::Show(const DockStackRequest& request) { return impl_->Show(request); }
void DockStackPopup::Close(bool animate) { impl_->Close(animate); }
bool DockStackPopup::IsOpen() const noexcept { return impl_->open; }
bool DockStackPopup::IsOpenFor(const std::wstring& key) const noexcept { return impl_->open && !impl_->closing && impl_->req.key == key; }
bool DockStackPopup::RecentlyClosedFor(const std::wstring& key, ULONGLONG window_ms) const noexcept {
    return (!impl_->open || impl_->closing) && impl_->closed_key == key &&
           GetTickCount64() - impl_->closed_tick < window_ms;
}
HWND DockStackPopup::Hwnd() const noexcept { return impl_->hwnd; }

bool DockStackPopup::RenderSnapshot(std::vector<uint32_t>& out_bgra, int& out_w, int& out_h, float progress) {
    if (!impl_->open) return false;
    impl_->forced_progress = Clamp01(progress);
    impl_->Paint();
    impl_->forced_progress = -1.0f;
    if (!impl_->dib_bits) return false;
    out_w = impl_->px_w;
    out_h = impl_->px_h;
    out_bgra.assign(static_cast<const uint32_t*>(impl_->dib_bits),
                    static_cast<const uint32_t*>(impl_->dib_bits) + static_cast<size_t>(out_w) * out_h);
    return true;
}

} // namespace pulse::desktop::overlays
