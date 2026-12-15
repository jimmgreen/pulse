// stage_manager.h - 台前调度 for the desktop host: keeps the stage model in step with the real windows,
// carries out its plans, and drives the strip and the flights (stage_view.h). The host forwards window
// events (foreground, minimise), its heartbeat and its pointer tick; everything else happens here.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "host/stage/stage_capture.h"
#include "host/stage/stage_model.h"
#include "host/stage/stage_reveal.h"
#include "host/stage/stage_view.h"
#include "host/stage/stage_windows.h"
#include "host/render/tile_liquid_glass.h"
#include "../../../../src/ui/fluent_menu.h"

#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace pulse::desktop::stage {

struct StageOptions {
    bool auto_hide = false;                             // 最近使用的应用: only at the edge
    FullscreenReveal fullscreen = FullscreenReveal::Push;
    bool dark = true;
    bool right_side = false;                            // the Dock takes the left edge
    RECT work{};                                        // the managed monitor's work area, px
    float scale = 1.0f;                                 // px per DIP there
    size_t seats = 1;                                   // apps the stage holds at once (1: a pick swaps the stage)
    size_t strip_apps = 24;                             // the strip lists the most recent this many waiting groups
    bool glass = false;                                 // the stage bar on the desktop's Liquid Glass
    render::TileGlassConfig glass_cfg;                  // the user's glass settings (MakeTileGlassConfig)
};

class StageManager {
public:
    using ActivateFn = std::function<void(HWND)>;
    // A picture of a window the host already has (the one 神奇效果 keeps), for windows that cannot be
    // captured from the screen at the moment they leave (covered by another window).
    using SnapshotFn = std::function<bool(HWND, StageImage&)>;
    explicit StageManager(ActivateFn activate);
    ~StageManager();
    StageManager(const StageManager&) = delete;
    StageManager& operator=(const StageManager&) = delete;

    // Window show / hide / destroy notifications (and finished icons and pictures) are posted to `notify` as
    // `msg`; the host answers with Sync().
    void SetNotify(HWND notify, UINT msg) noexcept {
        notify_ = notify;
        notify_msg_ = msg;
        pictures_.SetNotify(notify, msg, 2);
    }
    // Called when Tick() is wanted again (a switch started from a card click): the host starts its timer.
    void SetWake(std::function<void()> wake) { wake_ = std::move(wake); }
    void SetSnapshotFallback(SnapshotFn fn) { snapshot_fallback_ = std::move(fn); }
    // The wallpaper as the screen shows it (any resolution) and the screen px it covers: what the stage bar's glass
    // bends on the desktop.
    void SetGlassWallpaper(std::shared_ptr<const StageImage> wallpaper, const RECT& covers);
    // The host's own menus (so a card's menu looks like every other Pulse menu); returns the picked command.
    using MenuFn = std::function<int(POINT, std::vector<ui::FluentMenuItem>)>;
    void SetMenuHandler(MenuFn fn) { menu_ = std::move(fn); }
    // The user left an app out of 台前调度 from its card's menu (the host saves it and calls SetExcluded).
    using ExcludeFn = std::function<void(const std::wstring& app, const std::wstring& name)>;
    void SetExcludeHandler(ExcludeFn fn) { exclude_ = std::move(fn); }
    void SetExcluded(const std::vector<std::wstring>& apps, uint64_t now_ms);
    void SetOnlyApps(std::vector<std::wstring> exe_names) { catalog_.SetOnly(std::move(exe_names)); }   // diagnostics
    StageView& View() noexcept { return view_; }
    // Off in tests on a private desktop: leaves the session-wide animation setting and the hotkey alone.
    void SetSystemAnimationGuard(bool on) noexcept { system_animation_ = on; switcher_.SetSystemAnimationGuard(on); }
    void SetOptions(const StageOptions& options);
    // Turning on arranges the desktop (the foreground app stays, the rest fly to the strip); turning off
    // brings every window we tucked away back. `monitor` is the screen 台前调度 manages (px).
    void SetEnabled(bool on, const RECT& monitor, uint64_t now_ms);
    bool Enabled() const noexcept { return enabled_; }

    void Sync(uint64_t now_ms);       // re-read the windows, carry out the model's decision
    void Pointer(uint64_t now_ms);    // the strip in or out (edge rest, push, held buttons, window drags)
    void Tick(uint64_t now_ms);
    bool NeedsTick() const noexcept;

    void Pick(uint32_t group, uint64_t now_ms);      // a card was clicked: up on the stage
    void Solo(uint32_t group, uint64_t now_ms);      // Ctrl+click / 只看它: only this group on the stage
    void Merge(uint32_t group, uint64_t now_ms);     // Shift+click: join the stage, nobody goes back
    void Evict(uint32_t group, uint64_t now_ms);     // the stage bar's ×: that group back to the strip
    void LockStage();                                // 锁成组合: the stage's apps from now on one group
    void Split(uint32_t group);                      // 拆开组合: a group of several apps into one per app
    void Detach(HWND window, uint64_t now_ms);       // a window dropped on the strip
    void CloseGroup(uint32_t group, uint64_t now_ms); // the card's 关闭窗口

    const StageModel& Model() const noexcept { return model_; }
    const RECT& Monitor() const noexcept { return monitor_; }
    StageView::Mode StripMode() const noexcept { return view_.GetMode(); }
    ForegroundKind Foreground() const noexcept;
    uint64_t Revision() const noexcept { return revision_; }
    // Where the time of the last switch went on the calling thread (diagnostics, the live check).
    struct SwitchTiming {
        double pictures_ms = 0, cards_ms = 0, flights_ms = 0, apply_ms = 0;
        int flights = 0, later = 0, from_cache = 0;   // flights started, windows restored as theirs land, cached pictures used
        double Total() const noexcept { return pictures_ms + cards_ms + flights_ms + apply_ms; }
    };
    const SwitchTiming& LastSwitch() const noexcept { return timing_; }
    bool HasPicture(HWND w) const { auto it = shots_.find(reinterpret_cast<WinId>(w)); return it != shots_.end() && it->second; }
    const PictureWorker& Pictures() const noexcept { return pictures_; }
    bool HasSheetBackdrop() const noexcept { return behind_ != nullptr; }   // diagnostics: the sheet's glass has its picture
    void OnWindowEvent() noexcept;                   // WinEvent hook: post one pending sync
    void OnMoveSize(bool start, HWND window) noexcept;

private:
    friend struct StageManagerTestAccess;
    void Run(const Plan& plan, uint64_t now_ms, const std::vector<WinId>& arriving = {},
             const std::vector<RECT>& arriving_from = {});
    void Bring(uint32_t group, uint64_t now_ms, Plan (StageModel::*how)(uint32_t, uint64_t));   // a card's windows fly out
    void RefreshCards(const std::vector<uint32_t>& appear, double appear_delay_s);
    std::vector<WinId> StageWindows() const;   // every window of every group on the stage
    uint32_t FocusGroup() const;               // the stage group with the foreground window, or 0
    std::wstring GroupName(const Group& g, size_t max_apps = 2);
    void ArrangeNow(uint64_t now_ms);
    void CompactPictures(uint64_t now_ms);
    bool TakePictures(bool any_window);   // true: a card's picture changed
    void AskPictures(uint64_t now_ms);
    void AskStagePictures(uint64_t now_ms);   // the pointer is on its way to a card
    void AskBehind(uint64_t now_ms);          // the pointer nears the edge over a window: what is under the band
    void ShowCardMenu(uint32_t group, POINT screen);
    bool DesktopInFront() const noexcept;
    std::shared_ptr<StageImage> Capture(HWND w);
    std::shared_ptr<const StageImage> IconFor(const std::wstring& app);
    std::wstring NameFor(const std::wstring& app);
    void InstallHooks() noexcept;
    void RemoveHooks() noexcept;
    RECT Band() const noexcept;
    static WinId RootOf(HWND w) noexcept;

    StageModel model_;
    WindowCatalog catalog_;
    StageSwitcher switcher_;
    StageView view_;
    StageOptions options_;
    SnapshotFn snapshot_fallback_;
    MenuFn menu_;
    ExcludeFn exclude_;
    std::vector<std::wstring> excluded_;
    // Windows we minimised that their app then hid (QQ closing to the tray): when it shows them again they are still
    // minimised (ShowWindow(SW_SHOW) keeps that), outside 台前调度 and out of reach; they are brought up instead.
    std::unordered_map<WinId, uint64_t> hidden_stashed_;
    void RecoverHiddenStashed(const std::vector<LiveWindow>& live, uint64_t now_ms);
    std::shared_ptr<const StageImage> glass_wallpaper_;
    RECT glass_covers_{};
    struct Closing { WinId window; uint64_t check_at; };
    std::vector<Closing> closing_;
    RECT monitor_{};
    bool enabled_ = false;
    bool system_animation_ = true;
    HWND notify_ = nullptr;
    UINT notify_msg_ = 0;
    bool event_posted_ = false;
    HWINEVENTHOOK show_hook_ = nullptr;
    HWINEVENTHOOK destroy_hook_ = nullptr;
    HWINEVENTHOOK movesize_hook_ = nullptr;
    uint64_t revision_ = 0;
    uint64_t signature_ = 0;
    uint64_t last_process_purge_ = 0;

    // Pictures and icons. A window's picture is taken as it leaves when nothing covers it; otherwise the one
    // the worker took ahead of time (when the user left the window, or when it had none) flies.
    std::unordered_map<WinId, std::shared_ptr<StageImage>> shots_;
    std::unordered_map<WinId, uint64_t> shot_time_;   // when each was taken
    std::unordered_map<WinId, uint64_t> asked_;       // when the worker was last asked for one
    // Each window's invisible resize borders (window rect less its visible frame) when it last left: a
    // picture flying back lands on the visible window, not on the larger rect Windows restores it to.
    std::unordered_map<WinId, RECT> borders_;
    PictureWorker pictures_;
    HWND last_fg_ = nullptr;
    uint64_t stage_asked_ = 0;
    double screen_copy_ms_ = 0;   // the last copy off the screen; once slow, a click never waits for one again
    // What is under the band (frosted), for the sheet's glass over a window. Taken only while the strip is away,
    // and kept for the app that was in front then.
    std::shared_ptr<const StageImage> behind_;
    WinId behind_fg_ = 0, behind_pending_fg_ = 0;
    uint64_t behind_at_ = 0, behind_asked_ = 0;
    bool behind_pending_ = false;
    bool behind_clean_ = false;   // the strip stayed away since the request: it is not in the picture
    uint64_t last_pick_ms_ = 0;     // a card picked (a quick second pick does not wait for flights)
    bool arrange_pending_ = false;   // turning on waits (briefly) for the pictures of the windows about to go
    uint64_t enabled_at_ = 0;        // pictures taken before this belong to an earlier time on
    uint64_t arrange_at_ = 0;
    std::function<void()> wake_;
    SwitchTiming timing_;
    struct IconStore;
    std::shared_ptr<IconStore> icons_;
    std::unordered_map<std::wstring, std::wstring> names_;
    uint32_t icons_seen_ = 0;

    // Reveal state.
    uint64_t edge_since_ = 0;
    uint64_t leave_since_ = 0;
    uint64_t released_at_ = 0;
    double push_ = 0;
    bool held_ = false;
    bool revealed_ = false;          // came out at the edge; goes back once the pointer leaves
    bool hotkey_revealed_ = false;   // came out on the shortcut; goes back on a pick or a click elsewhere
    bool near_edge_ = false;
    bool moving_window_ = false;
    HWND moving_hwnd_ = nullptr;
};

}  // namespace pulse::desktop::stage
