// stage_manager.cpp - see stage_manager.h.
#include "host/stage/stage_manager.h"

#include "host/render/dock_genie.h"
#include "host/stage/stage_capture.h"
#include "host/render/liquid_dock_bar.h"
#include "../../../../src/common/localization.h"

#include <dwmapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace pulse::desktop::stage {
namespace {
using Microsoft::WRL::ComPtr;

std::atomic<StageManager*> g_active{nullptr};
constexpr double kFlightS = 0.34;   // a window flying between its place and its card
// A pick while the previous one's pictures are still in the air is someone switching quickly: its windows come up
// at once instead of waiting for their pictures to land (the leaving ones still fly into their cards).
constexpr uint64_t kQuickPickMs = static_cast<uint64_t>((kFlightStartHoldS + kFlightS) * 1000.0) + 60;
// A window flying out of its card comes back as its picture lands (95 % of the time is 99.99 % of the way with
// ease-out cubic): earlier, the window stood out around the still-growing picture (seen at 250 ms on a 4K
// screen: its title bar and right edge, for ~170 ms). The picture then rests on it while the app repaints
// (stage_view.cpp: kLandHoldS) and fades.
constexpr uint64_t kArriveRestoreMs = static_cast<uint64_t>((kFlightStartHoldS + kFlightS * 0.95) * 1000.0);
constexpr uint64_t kArrangeWaitMs = 800;       // turning on: at most this long for the pictures of covered windows
                                               // (a first capture took 460 ms on a 4K screen: device and all)
constexpr uint64_t kPictureRefreshMs = 20000;  // a picture of a window on the stage older than this is taken again
constexpr uint64_t kPictureRetryMs = 5000;     // a window with no picture to be had (protected) is not asked every sync
// A picture this recent flies as it is. Copying a window off the screen instead (BitBlt of the screen DC) makes
// DWM read the frame back: ~100 ms for a large window on a 4K screen, too long for a click.
constexpr uint64_t kPictureFreshMs = 3000;
constexpr uint64_t kStageAskMs = 1500;         // while the pointer stays on the strip, the stage's pictures this often
// A copy off the screen slower than this (a virtual display adapter: ~300 ms) is not made in a click again: a
// stale picture flies instead, or none (the window just goes, its card keeps its icon).
constexpr double kScreenCopySlowMs = 40.0;
constexpr uint64_t kBehindAskMs = 1500;       // at most this often, what is under the band
constexpr uint64_t kBehindFreshMs = 4000;     // a picture this recent of the same app's screen is not taken again
constexpr uint64_t kBehindKeepMs = 60000;     // older than this, the sheet goes back to its plain tint

double Ms(const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
    static const double freq = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart); }();
    return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / freq;
}
LARGE_INTEGER Qpc() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t;
}

void CALLBACK OnStageWinEvent(HWINEVENTHOOK, DWORD ev, HWND hwnd, LONG id_object, LONG id_child, DWORD, DWORD) noexcept {
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || !hwnd) return;
    // Only top-level windows can change what 台前调度 manages; child controls fire these all the time.
    if (GetAncestor(hwnd, GA_PARENT) != GetDesktopWindow()) return;
    if (ev != EVENT_OBJECT_DESTROY) {
        // Menus, tooltips and tool windows come and go with every hover; none of them is ever managed.
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && !(ex & WS_EX_APPWINDOW)) return;
        wchar_t cls[24]{};
        GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
        if (wcscmp(cls, L"#32768") == 0 || wcscmp(cls, L"tooltips_class32") == 0) return;
    }
    if (StageManager* m = g_active.load(std::memory_order_acquire)) m->OnWindowEvent();
}

void CALLBACK OnStageMoveSize(HWINEVENTHOOK, DWORD ev, HWND hwnd, LONG id_object, LONG, DWORD, DWORD) noexcept {
    if (id_object != OBJID_WINDOW || !hwnd) return;
    if (StageManager* m = g_active.load(std::memory_order_acquire)) m->OnMoveSize(ev == EVENT_SYSTEM_MOVESIZESTART, hwnd);
}

// What the strip and the stage bar show: every group on the stage in order (the bar), the one with the focus,
// and every waiting group with its windows.
uint64_t Signature(const StageModel& m, uint32_t focus_group) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    for (const uint32_t id : m.StageGroups()) {
        mix(id);
        if (const Group* g = m.Find(id)) for (const WinId w : g->windows) mix(w);
    }
    mix(0xFFFF);
    mix(focus_group);
    mix(m.Seats());
    for (const uint32_t id : m.Strip()) {
        mix(id);
        if (const Group* g = m.Find(id)) for (const WinId w : g->windows) mix(w);
    }
    return h;
}

RECT FrameOf(HWND w) {
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(w, &r);
    return r;
}

// Where a minimised window comes back: its monitor's work area when it was maximised, else its normal place.
RECT RestoreRectOf(HWND w) {
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!GetWindowPlacement(w, &wp)) return RECT{};
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONEAREST), &mi);
    if (wp.flags & WPF_RESTORETOMAXIMIZED) return mi.rcWork;
    RECT r = wp.rcNormalPosition;
    // Placement is in work-area coordinates for ordinary windows.
    if (!(GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
        OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
    return r;
}

// The Start menu's icon for an exe or a packaged app (shell:AppsFolder\<AUMID>): packaged apps rarely carry
// a usable icon in their exe. Runs on a worker thread (Shell).
std::shared_ptr<StageImage> LoadShellIcon(const std::wstring& path, int size) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::shared_ptr<StageImage> out;
    ComPtr<IShellItemImageFactory> factory;
    HBITMAP hb = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->GetImage(SIZE{size, size}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hb)) && hb) {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> wb;
        ComPtr<IWICFormatConverter> cv;
        UINT w = 0, h = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateBitmapFromHBITMAP(hb, nullptr, WICBitmapUseAlpha, &wb)) &&
            SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(wb.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(cv->GetSize(&w, &h)) && w && h && w <= 512 && h <= 512) {
            auto img = std::make_shared<StageImage>();
            img->width = static_cast<int>(w);
            img->height = static_cast<int>(h);
            img->bgra.resize(static_cast<size_t>(w) * h);
            if (SUCCEEDED(cv->CopyPixels(nullptr, w * 4, w * h * 4, reinterpret_cast<BYTE*>(img->bgra.data())))) out = std::move(img);
        }
        DeleteObject(hb);
    }
    if (co == S_OK || co == S_FALSE) CoUninitialize();
    return out;
}

}  // namespace

struct StageManager::IconStore {
    std::mutex mu;
    std::unordered_map<std::wstring, std::shared_ptr<const StageImage>> done;
    std::unordered_set<std::wstring> pending;
    std::atomic<uint32_t> generation{0};   // bumped when an icon arrives: the cards are drawn again
};

StageManager::StageManager(ActivateFn activate) : switcher_(std::move(activate)), icons_(std::make_shared<IconStore>()) {
    StageView::Callbacks cb;
    cb.pick = [this](uint32_t group, StageView::PickMode mode) {
        const uint64_t now = GetTickCount64();
        revealed_ = hotkey_revealed_ = false;
        if (mode == StageView::PickMode::Keep) Merge(group, now);
        else if (mode == StageView::PickMode::Solo) Solo(group, now);
        else Pick(group, now);
    };
    cb.menu = [this](uint32_t group, POINT screen) { ShowCardMenu(group, screen); };
    // The stage bar: an app clicked gets the focus (it is already up); its × sends it back to the strip.
    cb.bar = [this](uint32_t group, bool close) {
        const uint64_t now = GetTickCount64();
        if (close) Evict(group, now);
        else if (enabled_) Run(model_.Switch(group, now), now);
    };
    cb.hotkey = [this]() {
        if (!enabled_ || !HotkeyMayReveal(Foreground(), options_.fullscreen, false)) return;
        hotkey_revealed_ = !hotkey_revealed_;
        Pointer(GetTickCount64());
    };
    view_.SetCallbacks(std::move(cb));
}

StageManager::~StageManager() {
    RemoveHooks();
    switcher_.Release();
    view_.Shutdown();
}

WinId StageManager::RootOf(HWND w) noexcept {
    if (!w) return 0;
    HWND root = GetAncestor(w, GA_ROOTOWNER);
    return reinterpret_cast<WinId>(root ? root : w);
}

ForegroundKind StageManager::Foreground() const noexcept {
    return ClassifyForeground(GetForegroundWindow(), monitor_, GetCurrentProcessId());
}

RECT StageManager::Band() const noexcept {
    const RECT work = IsRectEmpty(&options_.work) ? monitor_ : options_.work;
    return LayoutStrip(work, options_.scale, 0, options_.right_side).band;
}

void StageManager::SetOptions(const StageOptions& o) {
    const bool changed = o.dark != options_.dark || o.right_side != options_.right_side || !EqualRect(&o.work, &options_.work) ||
                         o.scale != options_.scale || o.strip_apps != options_.strip_apps;
    const bool seats_changed = o.seats != model_.Seats();
    options_ = o;
    view_.SetBarGlass(o.glass, o.glass_cfg, glass_wallpaper_, glass_covers_);
    if (seats_changed) {
        const uint64_t now = GetTickCount64();
        const Plan p = model_.SetSeats(o.seats, now);   // fewer seats: the stalest apps go back now
        if (enabled_) Run(p, now);
    }
    if (enabled_ && (changed || seats_changed)) RefreshCards({}, 0.0);
}

void StageManager::SetGlassWallpaper(std::shared_ptr<const StageImage> wallpaper, const RECT& covers) {
    glass_wallpaper_ = std::move(wallpaper);
    glass_covers_ = covers;
    view_.SetBarGlass(options_.glass, options_.glass_cfg, glass_wallpaper_, glass_covers_);
}

std::shared_ptr<StageImage> StageManager::Capture(HWND w) {
    render::DockWindowSnapshot snap;
    // A copy of what the compositor shows, never PrintWindow: that makes apps such as AutoCAD repaint and flicker.
    // Refused when another window covers part of it; the caller then asks Windows.Graphics.Capture.
    if (render::CaptureWindowSnapshotForDock(w, snap, 720, render::WindowCaptureMode::PassiveScreenOnly, view_.StripHwnd()) && snap.Valid()) {
        auto img = std::make_shared<StageImage>();
        img->width = snap.width;
        img->height = snap.height;
        img->bgra = std::move(snap.pixels);
        return img;
    }
    return nullptr;
}

std::shared_ptr<const StageImage> StageManager::IconFor(const std::wstring& app) {
    {
        std::lock_guard<std::mutex> lock(icons_->mu);
        if (auto it = icons_->done.find(app); it != icons_->done.end()) return it->second;
        if (icons_->pending.count(app)) return nullptr;
    }
    const auto* id = catalog_.App(app);
    if (!id) return nullptr;
    std::wstring path;
    if (!id->aumid.empty() && id->launch_path.rfind(L"shell:AppsFolder\\", 0) == 0) path = id->launch_path;
    else if (!id->exe.empty()) path = id->exe;
    else path = id->launch_path;
    if (path.empty()) return nullptr;
    {
        std::lock_guard<std::mutex> lock(icons_->mu);
        icons_->pending.insert(app);
    }
    auto store = icons_;
    const HWND notify = notify_;
    const UINT msg = notify_msg_;
    std::thread([store, path, app, notify, msg]() {
        auto img = LoadShellIcon(path, 64);
        {
            std::lock_guard<std::mutex> lock(store->mu);
            store->done[app] = std::move(img);
            store->pending.erase(app);
        }
        store->generation.fetch_add(1, std::memory_order_release);
        if (notify && IsWindow(notify)) PostMessageW(notify, msg, 1, 0);
    }).detach();
    return nullptr;
}

std::wstring StageManager::NameFor(const std::wstring& app) {
    if (auto it = names_.find(app); it != names_.end()) return it->second;
    std::wstring name;
    if (const auto* id = catalog_.App(app)) {
        const std::wstring& path = !id->launch_path.empty() ? id->launch_path : id->exe;
        if (!path.empty()) name = render::LiquidDockBarState::FriendlyAppName(path);
        if (name.empty()) name = id->title;
    }
    if (name.empty()) name = app;
    names_[app] = name;
    return name;
}

std::wstring StageManager::GroupName(const Group& g, size_t max_apps) {
    std::vector<std::wstring> apps;
    for (const WinId w : g.windows) {
        const std::wstring a = model_.AppOf(w);
        if (std::find(apps.begin(), apps.end(), a) == apps.end()) apps.push_back(a);
    }
    std::wstring name;
    for (size_t j = 0; j < apps.size() && j < max_apps; ++j) name += (j ? L" + " : L"") + NameFor(apps[j]);
    return name;
}

std::vector<WinId> StageManager::StageWindows() const {
    std::vector<WinId> out;
    for (const uint32_t id : model_.StageGroups())
        if (const Group* g = model_.Find(id)) out.insert(out.end(), g->windows.begin(), g->windows.end());
    return out;
}

uint32_t StageManager::FocusGroup() const {
    const Group* g = model_.GroupOf(RootOf(GetForegroundWindow()));
    return g && model_.OnStage(g->id) ? g->id : 0;
}

void StageManager::RefreshCards(const std::vector<uint32_t>& appear, double appear_delay_s) {
    // The most recent waiting groups, as many as the setting lists; the strip shows all of them at once (big cards,
    // then the shelf). Older ones stay reachable from the taskbar, the Dock and Alt+Tab.
    const size_t list_max = std::clamp<size_t>(options_.strip_apps, 1, 40);
    const bool seats = options_.seats > 1;
    // Who goes back on the next pick shows on the stage bar (its orange dot), not as text under every card.
    std::vector<StripCard> cards;
    for (const uint32_t gid : model_.Strip()) {
        if (cards.size() >= list_max) break;
        const Group* g = model_.Find(gid);
        if (!g || g->windows.empty()) continue;
        StripCard c;
        c.group = g->id;
        c.windows = static_cast<int>(g->windows.size());
        std::vector<std::wstring> apps;
        for (const WinId w : g->windows) {
            const std::wstring a = model_.AppOf(w);
            if (std::find(apps.begin(), apps.end(), a) == apps.end()) apps.push_back(a);
        }
        c.label = GroupName(*g);
        const size_t n = std::min<size_t>(3, g->windows.size());
        for (size_t k = g->windows.size() - n; k < g->windows.size(); ++k) {
            const WinId w = g->windows[k];
            const HWND h = reinterpret_cast<HWND>(w);
            auto it = shots_.find(w);
            c.stack.push_back(it != shots_.end() ? it->second : nullptr);
            const RECT r = IsWindow(h) && IsIconic(h) ? RestoreRectOf(h) : FrameOf(h);
            c.aspects.push_back(r.bottom > r.top ? static_cast<double>(r.right - r.left) / (r.bottom - r.top) : 1.6);
            if (model_.Fullscreen(w)) c.fullscreen = true;
        }
        if (c.fullscreen) c.tag = std::wstring(l10n::Get(l10n::StringId::StageCardFullscreen));
        c.icon = IconFor(apps.front());
        if (apps.size() > 1) c.icon2 = IconFor(apps[1]);
        cards.push_back(std::move(c));
    }
    // The stage bar: who is up, most recent first; who has the focus; who goes back on the next pick.
    StageBar bar;
    if (seats) {
        const uint32_t focus = FocusGroup(), next_out = model_.NextOut();
        for (const uint32_t gid : model_.StageGroups()) {
            const Group* g = model_.Find(gid);
            if (!g || g->windows.empty()) continue;
            StageBarItem item;
            item.group = gid;
            std::vector<std::wstring> apps;
            for (auto it = g->windows.rbegin(); it != g->windows.rend(); ++it) {   // front window's app first
                const std::wstring a = model_.AppOf(*it);
                if (std::find(apps.begin(), apps.end(), a) == apps.end()) apps.push_back(a);
            }
            for (size_t j = 0; j < apps.size() && j < 3; ++j) item.icons.push_back(IconFor(apps[j]));
            item.focus = gid == focus;
            item.next_out = gid == next_out;
            bar.items.push_back(std::move(item));
        }
        bar.title = std::wstring(l10n::Get(l10n::StringId::StageBarTitle));
        wchar_t buf[64]{};
        swprintf_s(buf, l10n::Get(l10n::StringId::StageBarSeats).c_str(), static_cast<int>(model_.StageGroups().size()),
                   static_cast<int>(options_.seats));
        bar.count = buf;
        bar.full = model_.StageGroups().size() >= options_.seats;
    }
    const RECT work = IsRectEmpty(&options_.work) ? monitor_ : options_.work;
    view_.SetCards(cards, bar, seats, work, options_.scale, options_.right_side, options_.dark, appear, appear_delay_s);
    auto prune = [&](auto& map) {
        for (auto it = map.begin(); it != map.end();) {
            if (!model_.Managed(it->first)) it = map.erase(it);
            else ++it;
        }
    };
    prune(shots_);
    prune(shot_time_);
    prune(asked_);
    prune(borders_);
}

bool StageManager::TakePictures(bool any_window) {
    bool card_changed = false;
    for (auto& r : pictures_.Take()) {
        if (r.monitor) {   // what is under the band
            const bool usable = behind_pending_ && behind_clean_ && r.picture && r.taken_ms >= enabled_at_;
            behind_pending_ = false;
            if (!usable) continue;
            const RECT band = Band();
            if (auto frosted = FrostBehindBand(*r.picture, band, band)) {   // the picture is the band's slice
                behind_ = std::move(frosted);
                behind_at_ = r.taken_ms;
                behind_fg_ = behind_pending_fg_;
                if (view_.GetMode() == StageView::Mode::Overlay && behind_fg_ == RootOf(GetForegroundWindow())) view_.SetSheetBackdrop(behind_);
            }
            continue;
        }
        const WinId id = reinterpret_cast<WinId>(r.window);
        if (!r.picture || r.taken_ms < enabled_at_ || (!any_window && !model_.Managed(id))) continue;
        if (auto t = shot_time_.find(id); t != shot_time_.end() && t->second > r.taken_ms) continue;   // newer: taken as it left
        shots_[id] = std::move(r.picture);
        shot_time_[id] = r.taken_ms;
        if (const Group* g = model_.GroupOf(id); g && !model_.OnStage(g->id)) card_changed = true;
    }
    return card_changed;
}

void StageManager::AskPictures(uint64_t now_ms) {
    const HWND fg = reinterpret_cast<HWND>(RootOf(GetForegroundWindow()));
    const HWND left = last_fg_ != fg ? last_fg_ : nullptr;   // the window the user just left: as it is now is how it should fly
    last_fg_ = fg;
    if (!PictureWorker::Available() || switcher_.Settling()) return;
    const std::vector<WinId> up = StageWindows();
    if (up.empty()) return;
    std::vector<HWND> want;
    for (const WinId w : up) {
        const HWND h = reinterpret_cast<HWND>(w);
        if (!IsWindow(h) || IsIconic(h) || !IsWindowVisible(h)) continue;
        const auto t = shot_time_.find(w);
        const auto a = asked_.find(w);
        const bool stale = t == shot_time_.end() || now_ms - t->second > kPictureRefreshMs;
        const bool asked_lately = a != asked_.end() && now_ms - a->second < kPictureRetryMs;
        if (h != left && (!stale || asked_lately)) continue;
        want.push_back(h);
        asked_[w] = now_ms;
    }
    pictures_.Request(want);
}

void StageManager::Run(const Plan& plan, uint64_t now_ms, const std::vector<WinId>& arriving, const std::vector<RECT>& arriving_from) {
    SwitchTiming timing;
    const LARGE_INTEGER t0 = Qpc();
    // 1. Pictures of the windows about to go down, while they are still on the screen: copied from the screen
    // when nothing covers them, else the worker's picture from before, else the host's last frame of the window.
    // Nothing here waits for the compositor.
    std::vector<std::pair<WinId, RECT>> leaving;
    for (const WinId id : plan.stash) {
        const HWND h = reinterpret_cast<HWND>(id);
        if (!IsWindow(h) || IsIconic(h)) continue;
        leaving.emplace_back(id, FrameOf(h));
        RECT wr{};
        if (GetWindowRect(h, &wr)) {
            const RECT& fr = leaving.back().second;
            borders_[id] = RECT{std::max(0L, fr.left - wr.left), std::max(0L, fr.top - wr.top), std::max(0L, wr.right - fr.right),
                                std::max(0L, wr.bottom - fr.bottom)};
        }
        const auto it = shots_.find(id);
        const bool cached = it != shots_.end() && it->second;
        if (cached) {
            const auto t = shot_time_.find(id);
            if (t != shot_time_.end() && now_ms - t->second <= kPictureFreshMs) {
                ++timing.from_cache;
                continue;
            }
        }
        if (screen_copy_ms_ <= kScreenCopySlowMs) {
            const LARGE_INTEGER c0 = Qpc();
            auto img = Capture(h);
            if (img) screen_copy_ms_ = Ms(c0, Qpc());   // refused copies (covered) cost nothing and say nothing
            if (img) {
                shots_[id] = std::move(img);
                shot_time_[id] = now_ms;
                continue;
            }
        }
        if (cached) {
            ++timing.from_cache;
            continue;
        }
        StageImage fallback;
        if (snapshot_fallback_ && snapshot_fallback_(h, fallback) && fallback.Valid()) {
            shots_[id] = std::make_shared<StageImage>(std::move(fallback));
            shot_time_[id] = 0;   // of unknown age: any picture the worker brings is better
        }
    }
    const LARGE_INTEGER t1 = Qpc();
    // 2. The strip as it will be; the cards the windows fly into appear as they land.
    std::vector<uint32_t> appear;
    for (const auto& [id, r] : leaving)
        if (const Group* g = model_.GroupOf(id); g && std::find(appear.begin(), appear.end(), g->id) == appear.end()) appear.push_back(g->id);
    RefreshCards(appear, appear.empty() ? 0.0 : kFlightStartHoldS + kFlightS * 0.75);
    const LARGE_INTEGER t2 = Qpc();
    // 3. Flights: leaving windows into their card, the picked card's windows out to their place.
    std::vector<StageView::Flight> flights;
    for (const auto& [id, from] : leaving) {
        auto it = shots_.find(id);
        const Group* g = model_.GroupOf(id);
        std::vector<RECT> minis;
        if (it == shots_.end() || !it->second || !g || !view_.CardMinis(g->id, minis) || minis.empty()) continue;
        const auto& ws = g->windows;
        const size_t n = std::min<size_t>(3, ws.size());
        size_t slot = minis.size() - 1;
        for (size_t k = 0; k < n; ++k)
            if (ws[ws.size() - n + k] == id) slot = std::min(k, minis.size() - 1);
        flights.push_back(StageView::Flight{it->second, from, minis[slot], false});
    }
    std::vector<WinId> later;
    for (size_t i = 0; i < arriving.size(); ++i) {
        const HWND h = reinterpret_cast<HWND>(arriving[i]);
        if (!IsWindow(h) || !IsIconic(h)) continue;   // already up (a fullscreen app behind the stage)
        auto it = shots_.find(arriving[i]);
        if (it == shots_.end() || !it->second) continue;
        RECT to = RestoreRectOf(h);
        WINDOWPLACEMENT wp{sizeof(wp)};
        const bool to_maximised = GetWindowPlacement(h, &wp) && (wp.flags & WPF_RESTORETOMAXIMIZED);
        if (auto b = borders_.find(arriving[i]); b != borders_.end() && !to_maximised) {   // the visible window
            to.left += b->second.left;
            to.top += b->second.top;
            to.right -= b->second.right;
            to.bottom -= b->second.bottom;
        }
        if (IsRectEmpty(&to)) continue;
        RECT from = to;
        if (!arriving_from.empty()) {
            const size_t first_shown = arriving.size() > arriving_from.size() ? arriving.size() - arriving_from.size() : 0;
            from = arriving_from[i >= first_shown ? std::min(i - first_shown, arriving_from.size() - 1) : 0];
        }
        flights.push_back(StageView::Flight{it->second, from, to, true});
        later.push_back(arriving[i]);
    }
    if (!flights.empty()) view_.Fly(flights, kFlightS);
    const LARGE_INTEGER t3 = Qpc();
    // 4. Carry it out under the flights.
    switcher_.Apply(plan, now_ms, later, GetTickCount64() + kArriveRestoreMs);
    const LARGE_INTEGER t4 = Qpc();
    const uint64_t sig = Signature(model_, FocusGroup());
    if (sig != signature_ || !plan.Empty()) {
        signature_ = sig;
        ++revision_;
    }
    timing.pictures_ms = Ms(t0, t1);
    timing.cards_ms = Ms(t1, t2);
    timing.flights_ms = Ms(t2, t3);
    timing.apply_ms = Ms(t3, t4);
    timing.flights = static_cast<int>(flights.size());
    timing.later = static_cast<int>(later.size());
    if (!plan.Empty()) timing_ = timing;
    if (wake_ && NeedsTick()) wake_();
}

void StageManager::SetEnabled(bool on, const RECT& monitor, uint64_t now_ms) {
    monitor_ = monitor;
    if (on == enabled_) return;
    enabled_ = on;
    if (on) {
        enabled_at_ = now_ms;
        if (system_animation_) MinAnimateGuard::RepairAfterCrash();
        InstallHooks();
        // Win+Alt+S; taken by another app, the edge still works. Hotkeys are session-wide: tests leave it alone.
        if (system_animation_) view_.RegisterHotkey(MOD_WIN | MOD_ALT, 'S');
        // The windows about to fly to the strip may be covered: their pictures come from the worker, which
        // takes a few hundred ms. Arranging waits for them (or kArrangeWaitMs) on the host's timer, not here.
        std::vector<HWND> visible;
        for (const auto& lw : catalog_.List(monitor_, GetCurrentProcessId()))
            if (!lw.minimized) visible.push_back(reinterpret_cast<HWND>(lw.id));
        if (PictureWorker::Available() && visible.size() > 1) {
            pictures_.Request(visible);
            arrange_pending_ = true;
            arrange_at_ = now_ms + kArrangeWaitMs;
            if (wake_) wake_();
            return;
        }
        ArrangeNow(now_ms);
    } else {
        arrange_pending_ = false;
        RemoveHooks();
        switcher_.Apply(model_.ReleaseAll(), now_ms);
        hidden_stashed_.clear();
        shots_.clear();
        shot_time_.clear();
        asked_.clear();
        pictures_.Take();
        last_fg_ = nullptr;
        stage_asked_ = 0;
        behind_.reset();
        behind_pending_ = false;
        behind_fg_ = 0;
        view_.SetSheetBackdrop(nullptr);
        names_.clear();
        revealed_ = hotkey_revealed_ = moving_window_ = false;
        edge_since_ = leave_since_ = 0;
        view_.Shutdown();
        ++revision_;
    }
}

void StageManager::ArrangeNow(uint64_t now_ms) {
    arrange_pending_ = false;
    TakePictures(true);
    const auto live = catalog_.List(monitor_, GetCurrentProcessId());
    Run(model_.Arrange(live, RootOf(GetForegroundWindow()), now_ms), now_ms);
    last_fg_ = reinterpret_cast<HWND>(RootOf(GetForegroundWindow()));
    Pointer(now_ms);
}

void StageManager::AskStagePictures(uint64_t now_ms) {
    if (!PictureWorker::Available() || switcher_.Settling() || now_ms - stage_asked_ < kStageAskMs) return;
    const std::vector<WinId> up = StageWindows();
    if (up.empty()) return;
    stage_asked_ = now_ms;
    std::vector<HWND> want;
    for (const WinId w : up) {
        const HWND h = reinterpret_cast<HWND>(w);
        if (!IsWindow(h) || IsIconic(h) || !IsWindowVisible(h)) continue;
        if (const auto t = shot_time_.find(w); t != shot_time_.end() && now_ms - t->second < 1000) continue;
        want.push_back(h);
        asked_[w] = now_ms;
    }
    pictures_.Request(want);
}

void StageManager::AskBehind(uint64_t now_ms) {
    if (!PictureWorker::Available() || behind_pending_ || now_ms - behind_asked_ < kBehindAskMs) return;
    const WinId fg = RootOf(GetForegroundWindow());
    if (behind_ && behind_fg_ == fg && now_ms - behind_at_ < kBehindFreshMs) return;
    behind_asked_ = now_ms;
    behind_pending_ = true;
    behind_clean_ = true;
    behind_pending_fg_ = fg;
    const RECT band = Band();
    const RECT crop{band.left - monitor_.left, band.top - monitor_.top, band.right - monitor_.left, band.bottom - monitor_.top};
    pictures_.RequestMonitor(MonitorFromRect(&monitor_, MONITOR_DEFAULTTOPRIMARY), crop);
}

void StageManager::CompactPictures(uint64_t now_ms) {
    // Use the existing sync tick. Never queue a burst of compression jobs
    // when a large group is stashed or a capture batch arrives.
    if (view_.Animating(now_ms)) return;
    for (const auto& [id, image] : shots_)
        if (image && image->Packing()) return;
    for (const auto& [id, image] : shots_) {
        const auto t = shot_time_.find(id);
        if (t != shot_time_.end() && now_ms < t->second + 2000) continue;
        if (image && image->StoreWindowPixels()) break;
    }
}

void StageManager::Sync(uint64_t now_ms) {
    event_posted_ = false;
    if (!enabled_) return;
    if (arrange_pending_) {
        if (pictures_.Idle() || now_ms >= arrange_at_) ArrangeNow(now_ms);
        return;
    }
    const bool card_pictures = TakePictures(false);
    CompactPictures(now_ms);
    if (now_ms - last_process_purge_ > 30000) {   // pids get reused
        last_process_purge_ = now_ms;
        catalog_.ForgetProcesses();
    }
    const auto live = catalog_.List(monitor_, GetCurrentProcessId());
    RecoverHiddenStashed(live, now_ms);
    const Plan plan = model_.Sync(live, RootOf(GetForegroundWindow()), now_ms, DesktopInFront());
    if (!plan.Empty()) {
        Run(plan, now_ms);
        AskPictures(now_ms);
        return;
    }
    // Nothing to carry out: the cards are drawn again only when a window came or went, or an icon or a
    // picture arrived.
    const uint64_t sig = Signature(model_, FocusGroup());
    const uint32_t icons = icons_->generation.load(std::memory_order_acquire);
    if (sig != signature_ || icons != icons_seen_ || card_pictures) {
        signature_ = sig;
        icons_seen_ = icons;
        ++revision_;
        RefreshCards({}, 0.0);
    }
    AskPictures(now_ms);
}

void StageManager::RecoverHiddenStashed(const std::vector<LiveWindow>& live, uint64_t now_ms) {
    std::unordered_set<WinId> listed;
    for (const auto& lw : live) listed.insert(lw.id);
    // A window we minimised that left the list while it still exists: its app hid it (closed to the tray).
    for (const uint32_t gid : model_.Strip())
        if (const Group* g = model_.Find(gid))
            for (const WinId w : g->windows) {
                const HWND h = reinterpret_cast<HWND>(w);
                if (model_.Stashed(w) && !listed.count(w) && IsWindow(h) && !IsWindowVisible(h)) hidden_stashed_[w] = now_ms;
            }
    // Shown again by its app and still minimised: it comes up, with the focus, and the next sync puts it on the stage
    // as a window the user opened.
    Plan up;
    for (const auto& lw : live) {
        if (!lw.minimized) {
            hidden_stashed_.erase(lw.id);   // the app restored it itself
            continue;
        }
        if (hidden_stashed_.erase(lw.id)) {
            up.bring.push_back(lw.id);
            up.focus = lw.id;
        }
    }
    if (!up.Empty()) switcher_.Apply(up, now_ms);
    for (auto it = hidden_stashed_.begin(); it != hidden_stashed_.end();)
        it = IsWindow(reinterpret_cast<HWND>(it->first)) ? std::next(it) : hidden_stashed_.erase(it);   // gone for good
}

void StageManager::Pointer(uint64_t now_ms) {
    if (!enabled_) return;
    if (model_.Strip().empty()) {
        view_.SetMode(StageView::Mode::Hidden);
        view_.SetFlightLayerReady(false);   // no card to click: nothing to wait for (and never over a fullscreen app)
        view_.TrackPush(false);
        near_edge_ = revealed_ = hotkey_revealed_ = false;
        edge_since_ = leave_since_ = 0;
        push_ = 0;
        return;
    }
    POINT c{};
    // No cursor to read (a locked or secure desktop): the pointer is nowhere, certainly not at the edge.
    const bool have_cursor = GetCursorPos(&c) != FALSE;
    const RECT work = IsRectEmpty(&options_.work) ? monitor_ : options_.work;
    const RECT band = Band();
    const SideHit side = have_cursor && PtInRect(&monitor_, c)
        ? HitSide(c.x - monitor_.left, c.y - work.top, monitor_.right - monitor_.left,
                  work.bottom - work.top, options_.right_side, options_.scale)
        : SideHit::Away;
    const bool at_edge = side == SideHit::Edge;
    near_edge_ = side != SideHit::Away;
    if (at_edge) {
        if (!edge_since_) edge_since_ = now_ms;
    } else {
        edge_since_ = 0;
        push_ = 0;
    }
    const ForegroundKind fg = Foreground();
    const bool want_push = at_edge && fg == ForegroundKind::Fullscreen && options_.fullscreen == FullscreenReveal::Push;
    view_.TrackPush(want_push);
    const double pushed = view_.TakePush();
    if (want_push) push_ += pushed;
    const bool held = ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0;
    if (held_ && !held) released_at_ = now_ms;
    held_ = held;
    if (held && !moving_window_) push_ = 0;   // a drag that reaches the edge does not count once it is released

    bool covered = false, behind_fullscreen = false;
    for (const WinId w : StageWindows()) {
        const HWND h = reinterpret_cast<HWND>(w);
        // A fullscreen window on stage still covers the band while its menu takes focus.
        if (!IsWindowVisible(h) || IsIconic(h)) continue;
        RECT f = FrameOf(h), x{};
        if (IntersectRect(&x, &f, &band)) covered = true;
    }
    for (const uint32_t gid : model_.Strip())
        if (const Group* g = model_.Find(gid))
            for (const WinId w : g->windows)
                if (model_.Fullscreen(w) && IsWindow(reinterpret_cast<HWND>(w)) && !IsIconic(reinterpret_cast<HWND>(w))) behind_fullscreen = true;

    RevealInput in;
    in.foreground = fg;
    in.strip_covered = covered || options_.auto_hide;
    in.at_edge = at_edge;
    in.dwell_ms = edge_since_ ? static_cast<double>(now_ms - edge_since_) : 0.0;
    in.push_dip = push_;
    in.button_held = held;
    in.moving_window = moving_window_;
    in.ms_since_release = released_at_ ? static_cast<double>(now_ms - released_at_) : 1e9;
    in.fullscreen_mode = options_.fullscreen;
    const Reveal r = DecideReveal(in);
    if (r == Reveal::Reveal) revealed_ = true;
    if (r == Reveal::Disabled) revealed_ = false;
    if (fg == ForegroundKind::Exclusive) hotkey_revealed_ = false;
    const bool over = have_cursor && view_.Contains(c);
    // On the strip, a click may come any moment: the windows that would fly into it, as they are now.
    if (over || revealed_ || hotkey_revealed_) AskStagePictures(now_ms);
    if (revealed_) {
        if (over || at_edge || moving_window_) leave_since_ = 0;
        else if (!leave_since_) leave_since_ = now_ms;
        else if (static_cast<double>(now_ms - leave_since_) >= kLeaveMs) { revealed_ = false; leave_since_ = 0; }
    }
    if (hotkey_revealed_ && held && !over) hotkey_revealed_ = false;   // a click elsewhere puts it back

    // The flight layer waits, up and empty, for the next switch; not over a fullscreen app.
    view_.SetFlightLayerReady(fg != ForegroundKind::Fullscreen && fg != ForegroundKind::Exclusive);
    // Nearing the edge with the band covered: a picture of what is under it for the sheet's glass, taken while
    // the strip is still away (the compositor takes a few hundred ms; the rest at the edge is about as long).
    if (near_edge_ && view_.GetMode() == StageView::Mode::Hidden &&
        (covered || fg == ForegroundKind::Fullscreen || fg == ForegroundKind::Covering || options_.auto_hide))
        AskBehind(now_ms);
    StageView::Mode mode = StageView::Mode::Hidden;
    if (revealed_ || hotkey_revealed_) mode = StageView::Mode::Overlay;
    else if (r == Reveal::Shown) mode = behind_fullscreen ? StageView::Mode::Overlay : StageView::Mode::Shown;
    if (mode != StageView::Mode::Hidden && behind_pending_) behind_clean_ = false;   // the strip may be in that picture
    if (mode == StageView::Mode::Overlay) {
        const WinId front = RootOf(GetForegroundWindow());
        view_.SetSheetBackdrop(behind_ && behind_fg_ == front && now_ms - behind_at_ < kBehindKeepMs ? behind_ : nullptr);
    }
    view_.SetMode(mode);
}

void StageManager::Tick(uint64_t now_ms) {
    if (arrange_pending_ && enabled_ && (pictures_.Idle() || now_ms >= arrange_at_)) ArrangeNow(now_ms);
    switcher_.Tick(now_ms);
    // A window asked to close that is still there with a dialog up ("save changes?"): bring its card to the
    // stage so the question is not left under a minimised window.
    for (auto it = closing_.begin(); it != closing_.end();) {
        const HWND h = reinterpret_cast<HWND>(it->window);
        if (!IsWindow(h)) { it = closing_.erase(it); continue; }
        if (now_ms < it->check_at) { ++it; continue; }
        const HWND popup = GetLastActivePopup(h);
        if (popup && popup != h && IsWindowVisible(popup) && enabled_)
            if (const Group* g = model_.GroupOf(it->window); g && !model_.OnStage(g->id)) Pick(g->id, now_ms);
        it = closing_.erase(it);
    }
    view_.Tick(now_ms);
    if (enabled_) Pointer(now_ms);
}

bool StageManager::NeedsTick() const noexcept {
    // Turned off, the windows still come back under the animation guard: its Tick puts the system's minimise
    // animation back (without it, turning 台前调度 off left that setting off for the rest of the session).
    if (switcher_.Settling()) return true;
    return enabled_ && (arrange_pending_ || view_.Animating(0) || near_edge_ || revealed_ || hotkey_revealed_ || moving_window_ ||
                        !closing_.empty() || view_.Dragging());
}

void StageManager::Bring(uint32_t group, uint64_t now_ms, Plan (StageModel::*how)(uint32_t, uint64_t)) {
    if (!enabled_) return;
    const Group* g = model_.Find(group);
    if (!g) return;
    const bool quick = last_pick_ms_ && now_ms - last_pick_ms_ < kQuickPickMs;
    last_pick_ms_ = now_ms;
    std::vector<WinId> arriving;
    std::vector<RECT> from;
    if (!quick) {   // quick: no flights out of the card, so nothing waits for one
        arriving = g->windows;
        view_.CardMinis(group, from);
    }
    Run((model_.*how)(group, now_ms), now_ms, arriving, from);
}

void StageManager::Pick(uint32_t group, uint64_t now_ms) { Bring(group, now_ms, &StageModel::Switch); }

void StageManager::Solo(uint32_t group, uint64_t now_ms) { Bring(group, now_ms, &StageModel::Solo); }

void StageManager::Merge(uint32_t group, uint64_t now_ms) { Bring(group, now_ms, &StageModel::Merge); }

void StageManager::Evict(uint32_t group, uint64_t now_ms) {
    if (enabled_) Run(model_.Evict(group, now_ms), now_ms);
}

void StageManager::Detach(HWND window, uint64_t now_ms) {
    if (enabled_) Run(model_.Detach(reinterpret_cast<WinId>(window), now_ms), now_ms);
}

void StageManager::CloseGroup(uint32_t group, uint64_t now_ms) {
    const Group* g = model_.Find(group);
    if (!g) return;
    for (const WinId w : g->windows) {
        const HWND h = reinterpret_cast<HWND>(w);
        if (!IsWindow(h)) continue;
        PostMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0);   // as the title bar's × would: apps may still ask to save
        closing_.push_back(Closing{w, now_ms + 1500});
    }
}

void StageManager::SetExcluded(const std::vector<std::wstring>& apps, uint64_t now_ms) {
    for (const auto& a : apps)
        if (enabled_ && std::find(excluded_.begin(), excluded_.end(), a) == excluded_.end()) Run(model_.ReleaseApp(a, now_ms), now_ms);
    excluded_ = apps;
    catalog_.SetExcluded(apps);
}

bool StageManager::DesktopInFront() const noexcept {
    const HWND fg = GetForegroundWindow();
    if (!fg) return false;
    wchar_t cls[32]{};
    GetClassNameW(fg, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId() && fg != view_.StripHwnd();   // Pulse's own desktop
}

void StageManager::ShowCardMenu(uint32_t group, POINT screen) {
    const Group* g = model_.Find(group);
    if (!g || !menu_) return;
    std::vector<std::wstring> apps;
    for (const WinId w : g->windows) {
        const std::wstring a = model_.AppOf(w);
        if (std::find(apps.begin(), apps.end(), a) == apps.end()) apps.push_back(a);
    }
    using Id = l10n::StringId;
    const bool up = model_.OnStage(group);   // a stage bar item, not a card
    const bool seats = options_.seats > 1;
    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem show;
    show.command = 1;
    show.text = l10n::Get(Id::StageMenuShow);
    show.glyph = L"\xE8A7";
    items.push_back(show);
    if (seats) {   // one seat: 显示 already leaves it alone on the stage
        ui::FluentMenuItem solo;
        solo.command = 5;
        solo.text = l10n::Get(Id::StageMenuSolo);
        solo.shortcut = up ? std::wstring() : std::wstring(l10n::Get(Id::StageMenuCtrlClick));
        solo.glyph = L"\xE890";
        solo.enabled = !up || model_.StageGroups().size() > 1;
        items.push_back(solo);
    }
    if (up) {
        ui::FluentMenuItem back;
        back.command = 6;
        back.text = l10n::Get(Id::StageMenuBack);
        back.glyph = L"\xE72B";
        back.separator_after = true;
        items.push_back(back);
    } else {
        ui::FluentMenuItem join;
        join.command = 2;
        join.text = l10n::Get(Id::StageMenuJoin);
        join.shortcut = l10n::Get(Id::StageMenuShiftClick);
        join.glyph = L"\xE710";
        join.enabled = !model_.StageGroups().empty();
        join.separator_after = true;
        items.push_back(join);
    }
    // Combos: the stage's apps locked together (one seat, up and back together), or a group split into its apps.
    if (up && seats && model_.StageGroups().size() >= 2) {
        ui::FluentMenuItem lock;
        lock.command = 7;
        lock.text = l10n::Get(Id::StageMenuLock);
        lock.glyph = L"\xE71B";
        lock.separator_after = apps.size() < 2;
        items.push_back(lock);
    }
    if (apps.size() >= 2) {
        ui::FluentMenuItem split;
        split.command = 8;
        split.text = l10n::Get(Id::StageMenuSplit);
        split.glyph = L"\xE8C6";
        split.separator_after = true;
        items.push_back(split);
    }
    wchar_t buf[256]{};
    ui::FluentMenuItem close;
    close.command = 3;
    swprintf_s(buf, l10n::Get(Id::StageMenuClose).c_str(), static_cast<int>(g->windows.size()));
    close.text = buf;
    close.glyph = L"\xE8BB";
    close.separator_after = apps.size() == 1;
    items.push_back(close);
    std::wstring name;
    if (apps.size() == 1) {
        name = NameFor(apps.front());
        ui::FluentMenuItem out;
        out.command = 4;
        swprintf_s(buf, l10n::Get(Id::StageMenuExclude).c_str(), name.c_str());
        out.text = buf;
        out.glyph = L"\xE77A";
        items.push_back(out);
    }
    const int cmd = menu_(screen, std::move(items));
    const uint64_t now = GetTickCount64();
    if (cmd == 1) Pick(group, now);
    else if (cmd == 2) Merge(group, now);
    else if (cmd == 3) CloseGroup(group, now);
    else if (cmd == 4 && exclude_) exclude_(apps.front(), name);
    else if (cmd == 5) Solo(group, now);
    else if (cmd == 6) Evict(group, now);
    else if (cmd == 7) LockStage();
    else if (cmd == 8) Split(group);
}

void StageManager::LockStage() {
    if (!enabled_ || !model_.LockStage()) return;
    ++revision_;
    RefreshCards({}, 0.0);
}

void StageManager::Split(uint32_t group) {
    if (!enabled_ || !model_.Split(group)) return;
    ++revision_;
    RefreshCards({}, 0.0);
}

void StageManager::OnWindowEvent() noexcept {
    if (!enabled_ || event_posted_ || !notify_ || !IsWindow(notify_)) return;
    event_posted_ = PostMessageW(notify_, notify_msg_, 0, 0) != FALSE;
}

void StageManager::OnMoveSize(bool start, HWND window) noexcept {
    if (!enabled_) return;
    if (start) {
        moving_window_ = true;
        moving_hwnd_ = window;
        return;
    }
    moving_window_ = false;
    const HWND h = moving_hwnd_ ? moving_hwnd_ : window;
    moving_hwnd_ = nullptr;
    // A stage window dropped on the strip becomes its first card.
    POINT c{};
    const RECT band = Band();
    if (!GetCursorPos(&c) || !PtInRect(&band, c) || view_.GetMode() == StageView::Mode::Hidden) return;
    const WinId root = RootOf(h);
    if (const Group* s = model_.GroupOf(root); s && model_.OnStage(s->id)) {
        try { Detach(reinterpret_cast<HWND>(root), GetTickCount64()); } catch (...) {}
    }
}

void StageManager::InstallHooks() noexcept {
    g_active.store(this, std::memory_order_release);
    constexpr DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    if (!show_hook_) show_hook_ = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, &OnStageWinEvent, 0, 0, flags);
    if (!destroy_hook_) destroy_hook_ = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, nullptr, &OnStageWinEvent, 0, 0, flags);
    if (!movesize_hook_)
        movesize_hook_ = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr, &OnStageMoveSize, 0, 0, flags);
}

void StageManager::RemoveHooks() noexcept {
    for (HWINEVENTHOOK* h : {&show_hook_, &destroy_hook_, &movesize_hook_}) {
        if (*h) UnhookWinEvent(*h);
        *h = nullptr;
    }
    StageManager* self = this;
    g_active.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
}

}  // namespace pulse::desktop::stage
