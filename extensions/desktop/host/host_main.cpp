// host_main.cpp - Out-of-process Desktop Enhancement Host (pulse_desktop_host.exe)
// Modes:
//   --probe-hierarchy               Read-only desktop HWND & Shell COM snapshot JSON probe
//   --benchmark-4k                  Hardware 3840x2160 D3D11/D2D/WIC memory (<25 MB) & 0-Present idle benchmark
//   --render-snapshots <out_dir>    Headless 1920x1080 PNG exporter for all 8 1:1 mockup states
//   --pipe <name> --parent-pid <n>  Interactive desktop takeover session supervised by pulse_desktop.dll
//   --restore-icons                 Give back what a dead host took (desktop icons, the Dock's hidden taskbar)
//   --taskbar-guard <host pid>      Outside the host's job: restores the taskbar the moment that host dies
//   --taskbar-guard-launch <pid>    Starts that guard and exits, so the guard is no process's child
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <atomic>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <imm.h>
#include <objbase.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shldisp.h>
#include <exdisp.h>
#include <tlhelp32.h>
#include <wtsapi32.h>

#pragma comment(lib, "wtsapi32.lib")

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include "desktop_takeover_record.h"
#include "host/ai/desktop_ai_organizer.h"
#include "host/desktop_mount.h"
#include "host/group_refresh.h"
#include "host/overlays/group_rule_editor.h"
#include "host/overlays/desktop_quick_access.h"
#include "host/desktop_layout_profiles.h"
#include "host/host_single_instance.h"
#include "host/wallpaper_follow.h"
#include "host/live_wallpaper_watcher.h"
#include "host/live/widget_data.h"
#include "host/live/drive_sampler.h"
#include "host/live/flow_work_area.h"
#include "host/live/widget_live_extras.h"
#include "host/live/dock_attention.h"
#include "host/live/app_volume.h"
#include "host/live/dock_displays.h"
#include "host/live/win_key.h"
#include "host/live/jump_list.h"
#include "host/live/app_processes.h"
#include "host/live/dock_device_use.h"
#include "host/live/dock_downloads.h"
#include "host/live/dock_focus.h"
#include "host/live/download_watch.h"
#include "host/live/dock_now_playing.h"
#include "host/live/shell_attention.h"
#include "host/live/attention_log.h"
#include "host/live/toast_listener.h"
#include "host/live/chat_sources.h"
#include "host/live/holiday_updater.h"
#include "host/model/cn_calendar.h"
#include "host/live/system_power.h"
#include "host/stage/stage_manager.h"
#include "host/model/desktop_model.h"
#include "host/model/select_all_scope.h"
#include "host/group_interaction.h"
#include "host/preview_request.h"
#include "host/hover_preview_session.h"
#include "host/file_clipboard.h"
#include "host/window_restore.h"
#include "../../../src/common/localization.h"
#include "../../../src/common/config_json.h"
#include "../../../src/ops/shortcut_launch.h"
#include "host/model/drag_damage.h"
#include "host/model/app_drawer_catalog.h"
#include "host/model/drag_motion.h"
#include "host/model/tile_drag_session.h"
#include "host/overlays/app_drawer_scanner.h"
#include "host/overlays/desktop_overlays.h"
#include "host/overlays/ole_drag_drop.h"
#include "host/render/desktop_renderer.h"
#include "host/render/desktop_appearance.h"
#include "host/render/dock_tile.h"
#include "host/render/liquid_dock_bar.h"
#include "host/render/dock_motion.h"
#include "host/render/dock_frame_policy.h"
#include "host/render/dock_damage.h"
#include "host/render/dock_genie.h"
#include "host/render/dock_snapshot_cache.h"
#include "host/overlays/edge_dock.h"
#include "host/dock_app_handoff.h"
#include "host/overlays/dock_stack_popup.h"
#include "host/overlays/dock_window_preview.h"
#include "host/overlays/dock_name_tip.h"
#include "host/overlays/dock_trace.h"
#include "host/video/video_visibility.h"
#include "host/video/video_wallpaper_controller.h"
#include "ipc/assistant_availability.h"
#include "ipc/desktop_ipc.h"
#include "tests/hosted_edit_checks.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <malloc.h>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// A host started from a console (development) unmounts on Ctrl+C or console close instead of dying with
// Explorer's icons still hidden; Pulse-launched hosts have no console and shut down over the pipe.
std::atomic<HWND> g_console_close_target{nullptr};

BOOL WINAPI OnConsoleCtrl(DWORD type) noexcept {
    const HWND target = g_console_close_target.load();
    if (!target || !IsWindow(target)) return FALSE;
    PostMessageW(target, WM_CLOSE, 0, 0);
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT) Sleep(3000);
    return TRUE;
}

// While the Dock has the taskbar, Explorer shows it again on its own (the pointer at the screen edge, the Win
// key, a notification): the window goes straight back to hidden. Out-of-context, scoped to Explorer's process.
std::atomic<bool> g_taskbar_hidden_for_dock{false};

void CALLBACK OnTaskbarShowEvent(HWINEVENTHOOK, DWORD, HWND hwnd, LONG id_object, LONG id_child, DWORD, DWORD) {
    if (!g_taskbar_hidden_for_dock.load() || id_object != OBJID_WINDOW || id_child != CHILDID_SELF) return;
    if (desktop_takeover::IsTaskbarWindow(hwnd)) ShowWindowAsync(hwnd, SW_HIDE);
}

// Named while a guard watches that host, so the host can tell its guard is running without holding a handle.
std::wstring TaskbarGuardMutexName(DWORD host_pid) {
    return L"Local\\Pulse.DesktopHost.TaskbarGuard." + std::to_wstring(host_pid);
}

// Set by a host that has given the taskbar back itself: its guard has nothing left to watch and ends.
std::wstring TaskbarGuardReleaseName(DWORD host_pid) {
    return L"Local\\Pulse.DesktopHost.TaskbarGuard.Release." + std::to_wstring(host_pid);
}

// Starts this executable with `args`, outside the plugin's KILL_ON_JOB_CLOSE job where it allows breakaway.
bool SpawnDetachedSelf(const std::wstring& args) {
    wchar_t exe[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (n == 0 || n >= ARRAYSIZE(exe)) return false;
    std::wstring cmd = L"\"" + std::wstring(exe, n) + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB,
                             nullptr, nullptr, &si, &pi);
    if (!ok) ok = CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// `--taskbar-guard <host pid>`: watches a host that hid the taskbar. It runs outside the host's job and is
// started through `--taskbar-guard-launch`, which exits at once, so it is nobody's child: it outlives a host
// that crashes, is killed, dies with Pulse (the job closes) or goes with "End process tree". Once that host is
// gone and the taskbar is still its to give back, the taskbar comes back at once, not at Pulse's next start.
// A host that gives the taskbar back itself (the Dock off, or its taskbar setting) ends its guard through
// TaskbarGuardReleaseName, so the guard runs only while the taskbar is actually hidden.
int RunTaskbarGuard(DWORD host_pid) {
    HANDLE host_proc = host_pid != 0 ? OpenProcess(SYNCHRONIZE, FALSE, host_pid) : nullptr;
    HANDLE alive = host_proc ? CreateMutexW(nullptr, FALSE, TaskbarGuardMutexName(host_pid).c_str()) : nullptr;
    // Auto-reset: the release ends this wait only, never a guard launched for the next hide.
    HANDLE release = host_proc ? CreateEventW(nullptr, FALSE, FALSE, TaskbarGuardReleaseName(host_pid).c_str()) : nullptr;
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    bool released = false;
    if (host_proc) {
        const HANDLE waits[] = {host_proc, release};
        released = WaitForMultipleObjects(release ? 2u : 1u, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1;
        CloseHandle(host_proc);
    }
    if (!released && desktop_takeover::TaskbarGuardShouldRestore(desktop_takeover::ReadTaskbarRecord(), host_pid)) {
        desktop_takeover::RestoreTaskbar();
    }
    if (release) CloseHandle(release);
    if (alive) CloseHandle(alive);
    return 0;
}

namespace l10n = pulse::l10n;
namespace ai = pulse::desktop::ai;
namespace host = pulse::desktop::host;
namespace ipc = pulse::desktop::ipc;
namespace model = pulse::desktop::model;
namespace mount = pulse::desktop::mount;
namespace render = pulse::desktop::render;
namespace live = pulse::desktop::live;
namespace overlays = pulse::desktop::overlays;
namespace video = pulse::desktop::video;
namespace stage = pulse::desktop::stage;

constexpr UINT kMsgDrainIpc = WM_APP + 41;
constexpr UINT kMsgFolderChanged = WM_APP + 42;
constexpr UINT kMsgDirectoryReady = WM_APP + 65;
constexpr UINT kMsgDockTipReady = WM_APP + 67;
constexpr UINT kMsgDrivesReady = WM_APP + 68;
constexpr UINT_PTR kTimerApplyDirectories = 124;
constexpr UINT kMsgAiPlanReady = WM_APP + 43;
constexpr UINT kMsgIconsReady = WM_APP + 44;
constexpr UINT kMsgWeatherReady = WM_APP + 46;   // lParam: live::WeatherResult* from the fetch thread
constexpr UINT kMsgLiveWallpaperProbe = WM_APP + 47;
constexpr UINT kMsgLiveGlassFrame = WM_APP + 48;
constexpr UINT kMsgAnimFrame = WM_APP + 49;
constexpr UINT kMsgDockTrashReady = WM_APP + 50;
constexpr UINT kMsgDockWinMinimize = WM_APP + 51;
constexpr UINT kMsgMediaReady = WM_APP + 52;
constexpr UINT kMsgDockSysReady = WM_APP + 53;
constexpr UINT kMsgVideoWallpaper = WM_APP + 54;
constexpr UINT kMsgForegroundChanged = WM_APP + 55;
constexpr UINT kMsgAppDrawerScanReady = WM_APP + 56;
constexpr UINT kMsgDeviceUseChanged = WM_APP + 57; // an app started or stopped using the microphone / camera
constexpr UINT kMsgDownloadsChanged = WM_APP + 58; // a browser download grew, finished or was cancelled
constexpr UINT kMsgDockPowerFailed = WM_APP + 59;  // ⏻ 睡眠 was refused (it runs off the UI thread)
constexpr UINT kMsgStageWindows = WM_APP + 60;     // 台前调度: a top-level window appeared, hid or went away
constexpr UINT kMsgWinKey = WM_APP + 64;          // the Windows key: wParam 0 alone, 1..9 Win + that digit (WinKeyHook)
constexpr UINT kMsgChatsReady = WM_APP + 63;       // 通知: WeChat's chat list or a Feishu popup was read
constexpr UINT kMsgToastsReady = WM_APP + 62;      // 通知: new Windows notifications, or their access changed
constexpr UINT kMsgHolidaysReady = WM_APP + 61;    // 节假日: year files read or downloaded (HolidayUpdater)
constexpr UINT_PTR kTimerGroupInteraction = 109;
constexpr UINT_PTR kTimerHoverGlass = 110;
constexpr UINT_PTR kTimerDockFollowup = 111;
constexpr UINT_PTR kTimerDockAutoHide = 112;
constexpr UINT_PTR kTimerHeartbeat = 101;
constexpr UINT_PTR kTimerLiveTiles = 102;
constexpr UINT_PTR kTimerPhotos = 106;     // the 照片 slideshow, at the tile's own interval
constexpr UINT_PTR kTimerTileReorder = 108; // only while considering a stack drop
constexpr UINT_PTR kTimerTilePress = 107;  // a pressed card sinking in or springing back
constexpr UINT_PTR kTimerLongPress = 103;    // a held tile enters 编辑磁贴区
constexpr UINT_PTR kTimerEditJiggle = 104;   // the jiggle while editing (stops with edit mode)
constexpr UINT_PTR kTimerWeatherCity = 105;
constexpr UINT_PTR kTimerDockPreview = 114;   // 窗口预览: while a preview is pending or open
constexpr int kHotkeyQuick = 0x5F33;
constexpr int kHotkeyFlowNext = 0x5F31;       // 流转栏: Alt + ` - the next window of the app in front
constexpr int kHotkeyFlowPrev = 0x5F32;       // ... Alt + Shift + ` - the one before
constexpr UINT_PTR kTimerFgSnapshot = 116;    // 神奇效果: the window just brought forward, once it settles
constexpr UINT_PTR kTimerSpringLoad = 115;    // 弹簧文件夹: a file drag resting on a Dock folder
constexpr UINT_PTR kTimerDockAttention = 117; // an app asks for attention: re-check every 500 ms whether it was answered
constexpr UINT_PTR kTimerDockHolds = 119;     // 稍后提醒 / 免打扰 on a Dock app: end them on time
constexpr UINT_PTR kTimerStage = 120;         // 台前调度: while windows settle after a switch
constexpr UINT_PTR kTimerEdgeDock = 121;      // frames while the fullscreen edge Dock is in motion
constexpr UINT_PTR kTimerEdgeLine = 123;      // 流转栏: the line of light while the pointer rests on the edge
constexpr UINT_PTR kTimerScreenDock = 122;    // 所有屏幕: frames while a secondary Dock is in motion
constexpr UINT_PTR kTimerDockNowPlaying = 118; // the player's progress ring on the Dock moves: repaint once a second
constexpr UINT_PTR kTimerDragPageFlip = 113;  // a dragged file held on a group's 上一页/下一页 turns the page  // the city is still being typed in settings: fetch when it settles

int64_t NowUnixMs() noexcept {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

double NowAnimMs() noexcept {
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

struct ProcessMemorySnapshot {
    uint64_t private_working_set_bytes = 0;
    uint64_t working_set_bytes = 0;
    uint64_t private_commit_bytes = 0;
};

ProcessMemorySnapshot QueryCurrentProcessMemory() noexcept {
    ProcessMemorySnapshot out{};
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        out.working_set_bytes = pmc.WorkingSetSize;
        out.private_commit_bytes = pmc.PrivateUsage;
    }

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uint64_t page_size = si.dwPageSize > 0 ? si.dwPageSize : 4096u;

    std::vector<ULONG_PTR> ws_buf(16384);
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (QueryWorkingSet(GetCurrentProcess(), ws_buf.data(),
                            static_cast<DWORD>(ws_buf.size() * sizeof(ULONG_PTR)))) {
            const ULONG_PTR count = ws_buf[0];
            uint64_t priv_pages = 0;
            for (ULONG_PTR i = 1; i <= count && i < ws_buf.size(); ++i) {
                const ULONG_PTR flags = ws_buf[i] & 0xFFFu;
                const bool shared = (flags & 0x100u) != 0; // PSAPI_WORKING_SET_BLOCK::Shared bit 8
                if (!shared) ++priv_pages;
            }
            out.private_working_set_bytes = priv_pages * page_size;
            break;
        }
        if (GetLastError() == ERROR_BAD_LENGTH && ws_buf[0] > 0) {
            ws_buf.resize(static_cast<size_t>(ws_buf[0]) + 1024);
        } else {
            break;
        }
    }
    if (out.private_working_set_bytes == 0) {
        out.private_working_set_bytes = out.working_set_bytes;
    }
    return out;
}

bool SaveTextFileAtomic(const std::wstring& file_path, std::string_view utf8) {
    if (file_path.empty()) return false;
    std::error_code ec;
    const auto parent = std::filesystem::path(file_path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    const std::wstring tmp =
        file_path + L".pid" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = utf8.empty() || WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != utf8.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), file_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

std::string LoadTextFile(const std::wstring& file_path) {
    std::ifstream ifs(std::filesystem::path(file_path), std::ios::binary);
    if (!ifs) return {};
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

bool CopyWideTextToClipboard(HWND owner, const std::wstring& text) noexcept {
    // Clipboard listeners (history, managers) open it right after every change: wait them out.
    bool opened = false;
    for (int attempt = 0; attempt < 20 && !(opened = OpenClipboard(owner) != FALSE); ++attempt) Sleep(5);
    if (!opened) return false;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) {
        CloseClipboard();
        return false;
    }
    void* ptr = GlobalLock(mem);
    if (ptr) {
        std::memcpy(ptr, text.c_str(), bytes);
        GlobalUnlock(mem);
        SetClipboardData(CF_UNICODETEXT, mem);
    } else {
        GlobalFree(mem);
    }
    CloseClipboard();
    return true;
}

std::vector<overlays::ColorTagOption> DefaultTagPalette() {
    return {
        {L"red",    L"红", 0xFFE5484Du},
        {L"orange", L"橙", 0xFFF5A524u},
        {L"green",  L"绿", 0xFF30A46Cu},
        {L"yellow", L"黄", 0xFFF2C94Cu},
        {L"blue",   L"蓝", 0xFF3B82F6u},
        {L"purple", L"紫", 0xFF8B5CF6u},
        {L"gray",   L"灰", 0xFF8E96A4u},
    };
}

// ---------------------------------------------------------------------------
// Mode 1: --probe-hierarchy (Strictly Read-Only!)
// ---------------------------------------------------------------------------
int RunProbeHierarchyMode() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const mount::DesktopHierarchyInfo h = mount::ProbeDesktopHierarchy();
    mount::NativeIconSnapshot snap{};
    HRESULT snap_hr = E_FAIL;
    const bool snap_ok = mount::CaptureNativeIconSnapshot(snap, &snap_hr);

    std::printf(
        "{\n"
        "  \"mode\": \"%s\",\n"
        "  \"progman\": \"0x%llX\",\n"
        "  \"shelldll_defview\": \"0x%llX\",\n"
        "  \"sys_listview32\": \"0x%llX\",\n"
        "  \"explorer_pid\": %lu,\n"
        "  \"listview_visible\": %s,\n"
        "  \"virtual_bounds\": {\"x\": %d, \"y\": %d, \"w\": %d, \"h\": %d},\n"
        "  \"snapshot_ok\": %s,\n"
        "  \"snapshot_hr\": \"0x%08lX\",\n"
        "  \"monitor_count\": %zu,\n"
        "  \"native_icon_count\": %zu\n"
        "}\n",
        mount::HierarchyModeName(h.mode),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h.progman)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h.shelldll_defview)),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(h.sys_listview32)),
        static_cast<unsigned long>(h.explorer_pid),
        h.listview_visible ? "true" : "false",
        h.virtual_bounds.x, h.virtual_bounds.y, h.virtual_bounds.w, h.virtual_bounds.h,
        snap_ok ? "true" : "false",
        static_cast<unsigned long>(snap_hr),
        snap.monitors.size(),
        snap.items.size());

    CoUninitialize();
    return (h.mode != mount::DesktopHierarchyMode::NotFound && snap_ok) ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Mode 2: --benchmark-4k (3840x2160 Hardware D3D11/D2D <25 MB + 0-Present Idle)
// ---------------------------------------------------------------------------
int RunBenchmark4KMode() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    bool pass = false;
    {
        render::DesktopRenderer renderer;
        if (!renderer.InitializeOffscreen(3840, 2160)) {
            std::fprintf(stderr, "{\"error\":\"InitializeOffscreen(3840,2160) failed\"}\n");
            CoUninitialize();
            return 2;
        }
        renderer.Backdrop().SetUseVectorIconsOnly(true);

        model::DesktopModelState state{};
        const model::RectI work_area{0, 0, 3840, 2112};
        state.monitors.push_back({L"\\\\.\\DISPLAY1", {0, 0, 3840, 2160}, work_area, 144, true});
        state.groups = model::MakeDefaultGroups(work_area);
        state.tiles = model::MakeDefaultTiles();

        const int64_t now_ms = NowUnixMs();
        for (int i = 0; i < 24; ++i) {
            model::DesktopItem it{};
            it.path = L"C:\\Users\\Public\\Desktop\\BenchItem_" + std::to_wstring(i) + L".docx";
            it.name = L"基准文档_" + std::to_wstring(i) + L".docx";
            it.extension = L".docx";
            it.size_bytes = 4096u * static_cast<uint64_t>(i + 1);
            it.modified_unix_ms = now_ms - i * 3600000ll;
            if (i < 12 && !state.groups.empty()) {
                it.pinned_group_id = state.groups[static_cast<size_t>(i) % state.groups.size()].id;
            } else {
                it.force_loose = true;
            }
            state.items.push_back(std::move(it));
        }

        const model::RectI board_rect = model::ComputeTileBoardRect(work_area, true);
        const auto group_views = model::ComputeGroupViews(state, now_ms);
        model::SettleLooseIcons(state.items, group_views, work_area, board_rect,
                                state.settings.icon_size,
                                state.settings.organize_enabled,
                                state.settings.align_to_grid,
                                state.settings.loose_sort_by,
                                state.settings.loose_sort_ascending);

        render::LiveTileRuntimeData live{};
        live.drives.push_back(mount::QueryDriveSpaceStats(L"C:\\"));
        live.recycle_bin = {437, 128ull * 1024ull * 1024ull};
        render::DesktopInteractionState inter{};
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;

        // 5 warm full frames
        double warm_ms_sum = 0.0;
        for (int i = 0; i < 5; ++i) {
            renderer.InvalidateAll();
            renderer.Tick(state, group_views, board_rect, live, inter);
            warm_ms_sum += renderer.Metrics().last_draw_ms;
        }

        // 1 dirty-rect single-card update
        if (!group_views.empty()) {
            renderer.InvalidateRect(group_views[0].frame);
            renderer.Tick(state, group_views, board_rect, live, inter);
        }
        const double dirty_draw_ms = renderer.Metrics().last_draw_ms;
        const uint64_t presents_before_idle = renderer.Metrics().total_presents;

        // 10 idle ticks (MUST perform 0 BeginDraw and 0 Present1!)
        for (int i = 0; i < 10; ++i) {
            renderer.Tick(state, group_views, board_rect, live, inter);
        }
        const uint64_t idle_presents = renderer.Metrics().total_presents - presents_before_idle;

        renderer.TrimDxgiMemory();
        const ProcessMemorySnapshot mem = QueryCurrentProcessMemory();
        const double priv_ws_mb = static_cast<double>(mem.private_working_set_bytes) / (1024.0 * 1024.0);
        const double total_ws_mb = static_cast<double>(mem.working_set_bytes) / (1024.0 * 1024.0);
        const double commit_mb = static_cast<double>(mem.private_commit_bytes) / (1024.0 * 1024.0);

        // LiquidGlass 4K pass: verify sharp source + frost + pass pool stay bounded & 0-Present idle
        state.settings.default_material = model::CardMaterial::LiquidGlass;
        model::ApplyGlassPreset(static_cast<uint8_t>(model::GlassPreset::ClearDroplet), state.settings);
        double lg_warm_ms_sum = 0.0;
        for (int i = 0; i < 5; ++i) {
            renderer.InvalidateAll();
            renderer.Tick(state, group_views, board_rect, live, inter);
            lg_warm_ms_sum += renderer.Metrics().last_draw_ms;
        }
        const uint64_t lg_presents_before_idle = renderer.Metrics().total_presents;
        for (int i = 0; i < 10; ++i) {
            renderer.Tick(state, group_views, board_rect, live, inter);
        }
        const uint64_t lg_idle_presents = renderer.Metrics().total_presents - lg_presents_before_idle;
        renderer.TrimDxgiMemory();
        const ProcessMemorySnapshot lg_mem = QueryCurrentProcessMemory();
        const double lg_priv_ws_mb = static_cast<double>(lg_mem.private_working_set_bytes) / (1024.0 * 1024.0);

        std::printf(
            "{\n"
            "  \"resolution\": \"3840x2160\",\n"
            "  \"quarter_backdrop\": \"%ux%u\",\n"
            "  \"vibrant_accent_argb\": \"0x%08X\",\n"
            "  \"private_working_set_mb\": %.2f,\n"
            "  \"working_set_mb\": %.2f,\n"
            "  \"private_commit_mb\": %.2f,\n"
            "  \"lru_cache_bytes\": %zu,\n"
            "  \"avg_warm_frame_ms\": %.3f,\n"
            "  \"dirty_card_frame_ms\": %.3f,\n"
            "  \"dirty_presents\": %llu,\n"
            "  \"idle_presents\": %llu,\n"
            "  \"idle_ticks_skipped\": %llu,\n"
            "  \"liquid_glass_private_working_set_mb\": %.2f,\n"
            "  \"liquid_glass_warm_frame_ms\": %.3f,\n"
            "  \"liquid_glass_idle_presents\": %llu\n"
            "}\n",
            renderer.Backdrop().QuarterWidth(),
            renderer.Backdrop().QuarterHeight(),
            renderer.Backdrop().VibrantAccentArgb(),
            priv_ws_mb,
            total_ws_mb,
            commit_mb,
            renderer.Backdrop().CachedBytes(),
            warm_ms_sum / 5.0,
            dirty_draw_ms,
            static_cast<unsigned long long>(renderer.Metrics().dirty_presents),
            static_cast<unsigned long long>(idle_presents),
            static_cast<unsigned long long>(renderer.Metrics().idle_ticks_skipped),
            lg_priv_ws_mb,
            lg_warm_ms_sum / 5.0,
            static_cast<unsigned long long>(lg_idle_presents));
        std::fflush(stdout);

        pass = (mem.private_working_set_bytes < 25ull * 1024ull * 1024ull) &&
               (lg_mem.private_working_set_bytes < 25ull * 1024ull * 1024ull) &&
               (idle_presents == 0) && (lg_idle_presents == 0);
        renderer.Shutdown();
    }

    CoUninitialize();
    return pass ? 0 : 1;
}

uint32_t CountCurrentProcessThreads() noexcept {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    const DWORD pid = GetCurrentProcessId();
    uint32_t count = 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) ++count;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return count;
}

int RunBenchmarkLiveMemoryMode() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PulseDesktopLiveMemProbe";
        RegisterClassW(&wc);

        const uint32_t sw = static_cast<uint32_t>(std::max(64, GetSystemMetrics(SM_CXSCREEN)));
        const uint32_t sh = static_cast<uint32_t>(std::max(64, GetSystemMetrics(SM_CYSCREEN)));
        const UINT dpi = GetDpiForSystem();
        const float dip_scale = static_cast<float>(dpi) / 96.0f;
        const int work_w = static_cast<int>(std::lround(static_cast<float>(sw) / dip_scale));
        const int work_h = std::max(200, static_cast<int>(std::lround(static_cast<float>(sh) / dip_scale)) - 48);

        HWND hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
            wc.lpszClassName, L"", WS_POPUP,
            -32000, -32000, static_cast<int>(sw), static_cast<int>(sh),
            nullptr, nullptr, wc.hInstance, nullptr);

        mount::NativeIconSnapshot snap{};
        mount::CaptureNativeIconSnapshot(snap, nullptr);

        model::DesktopModelState state{};
        const model::RectI work_area{0, 0, work_w, work_h};
        state.monitors.push_back({L"\\\\.\\DISPLAY1", {0, 0, work_w, work_h + 48}, work_area, static_cast<uint32_t>(dpi), true});
        state.settings.tiles_enabled = false;
        state.settings.dark_mode = false;
        state.groups = model::MakeDefaultGroups(work_area);
        state.items = mount::EnumerateDesktopItems(&snap);

        const int64_t now_ms = NowUnixMs();
        const auto group_views = model::ComputeGroupViews(state, now_ms);
        model::SettleLooseIcons(state.items, group_views, work_area, {},
                                state.settings.icon_size, true, true,
                                state.settings.loose_sort_by, state.settings.loose_sort_ascending);

        render::DesktopRenderer renderer;
        renderer.SetSurfaceGeometry(dpi, {0, 0, static_cast<int>(sw), static_cast<int>(sh)},
                                    {0, 0, static_cast<int>(sw), static_cast<int>(sh)});
        if (!renderer.InitializeForHwnd(hwnd, sw, sh, true)) {
            if (hwnd) DestroyWindow(hwnd);
            CoUninitialize();
            return 2;
        }

        overlays::DesktopOverlayController overlays;
        overlays.SetDipScale(dip_scale);
        overlays.Initialize({});
        overlays.SetBackdropSource(&renderer.Backdrop(), renderer.DeviceContext());

        render::LiveTileRuntimeData live{};
        render::DesktopInteractionState inter{};
        renderer.InvalidateAll();
        renderer.Tick(state, group_views, {}, live, inter);

        // Wait up to 2.2s for real async Shell icons & image thumbnails to decode, then draw them in.
        const ULONGLONG t_icons = GetTickCount64();
        while (GetTickCount64() - t_icons < 2200) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            renderer.InvalidateAll();
            renderer.Tick(state, group_views, {}, live, inter);
            Sleep(120);
        }

        // Exercise context menu + Beautify drawer + AI drawer + Toast (all sharing one thread D3D11/D2D device).
        overlays::ContextMenuSpec mspec{};
        mspec.target_kind = overlays::ContextMenuTargetKind::BlankDesktop;
        mspec.screen_anchor = POINT{200, 200};
        overlays.OpenContextMenu(mspec, state.settings);
        overlays.Dismiss();

        overlays.OpenBeautifyDrawer(RECT{0, 0, work_w, work_h}, state.settings, {});
        overlays.Dismiss();

        overlays::AiDrawerViewState ai_st{};
        ai_st.phase = overlays::AiDrawerPhase::UnconfiguredGuide;
        overlays.OpenAiOrganizeDrawer(RECT{0, 0, work_w, work_h}, ai_st);
        overlays.Dismiss();

        // Wait > 4s for async icon worker auto-retirement, then run idle trim just like heartbeat.
        Sleep(4300);
        overlays.TrimIdleResources();
        renderer.TrimDxgiMemory();
        _heapmin();

        const ProcessMemorySnapshot mem = QueryCurrentProcessMemory();
        const uint32_t threads = CountCurrentProcessThreads();
        DWORD handles = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handles);

        std::printf(
            "{\n"
            "  \"screen_px\": \"%ux%u\",\n"
            "  \"dpi\": %u,\n"
            "  \"desktop_items\": %zu,\n"
            "  \"cached_icons\": %zu,\n"
            "  \"cached_icon_kb\": %.1f,\n"
            "  \"private_working_set_mb\": %.2f,\n"
            "  \"working_set_mb\": %.2f,\n"
            "  \"private_commit_mb\": %.2f,\n"
            "  \"threads\": %u,\n"
            "  \"handles\": %lu\n"
            "}\n",
            sw, sh, static_cast<unsigned>(dpi),
            state.items.size(),
            renderer.Backdrop().CachedEntryCount(),
            static_cast<double>(renderer.Backdrop().CachedBytes()) / 1024.0,
            static_cast<double>(mem.private_working_set_bytes) / (1024.0 * 1024.0),
            static_cast<double>(mem.working_set_bytes) / (1024.0 * 1024.0),
            static_cast<double>(mem.private_commit_bytes) / (1024.0 * 1024.0),
            threads,
            static_cast<unsigned long>(handles));
        std::fflush(stdout);

        overlays.Shutdown();
        renderer.Shutdown();
        if (hwnd) DestroyWindow(hwnd);
    }
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------
// Mode 3: --render-snapshots <output_dir> (1:1 Showcase 1920x1080 PNG Exporter)
// ---------------------------------------------------------------------------
int RunRenderSnapshotsMode(const std::wstring& out_dir_str) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::error_code ec;
    const std::filesystem::path out_dir(out_dir_str);
    std::filesystem::create_directories(out_dir, ec);

    render::DesktopRenderer renderer;
    if (!renderer.InitializeOffscreen(1920, 1080)) {
        std::fprintf(stderr, "Failed to initialize offscreen 1920x1080 renderer\n");
        CoUninitialize();
        return 2;
    }
    renderer.Backdrop().SetUseVectorIconsOnly(true);

    overlays::DesktopOverlayController ov;
    // The 添加小组件 drawer's preview comes from a renderer of its own (it cannot nest in this frame).
    render::DesktopRenderer preview_renderer;
    const bool preview_ok = preview_renderer.InitializeOffscreen(4 * model::kTileUnitPx + 3 * model::kTileGapPx + 16,
                                                                 4 * model::kTileUnitPx + 3 * model::kTileGapPx + 16);
    const model::DesktopModelState* preview_state = nullptr;
    const render::LiveTileRuntimeData* preview_live = nullptr;
    overlays::OverlayCallbacks snap_cb{};
    snap_cb.on_render_widget_preview = [&](model::TileKind kind, model::TileSize size, std::vector<uint8_t>& bgra,
                                           uint32_t& w, uint32_t& h) -> bool {
        if (!preview_ok || !preview_state || !preview_live) return false;
        model::DesktopTile t{};
        t.id = "gallery-preview";
        t.kind = kind;
        t.size = size;
        t.live_content = true;
        return preview_renderer.RenderTilePixels(t, *preview_state, *preview_live, bgra, w, h);
    };
    ov.Initialize(snap_cb);
    ov.SetBackdropSource(&renderer.Backdrop(), renderer.DeviceContext());

    const model::RectI work_area{0, 0, 1920, 1032};
    const RECT work_area_rc{0, 0, 1920, 1032};
    const int64_t now_ms = NowUnixMs();
    constexpr int64_t kHourMs = 3600ll * 1000ll;
    constexpr int64_t kDayMs = 24ll * kHourMs;

    model::DesktopModelState base_state{};
    base_state.monitors.push_back({L"\\\\.\\DISPLAY1", {0, 0, 1920, 1080}, work_area, 96, true});
    base_state.settings.dark_mode = true;
    base_state.settings.default_material = model::CardMaterial::Acrylic;
    base_state.settings.card_opacity_percent = 60;
    base_state.settings.auto_wallpaper_accent = true;
    base_state.settings.accent_argb = 0xFF4CC2FFu;
    base_state.settings.wallpaper_preset = model::WallpaperPreset::Bloom;
    base_state.settings.label_style = model::IconLabelStyle::Shadow;
    base_state.settings.icon_size = model::DesktopIconSize::Medium;
    base_state.settings.active_scene = model::DesktopScene::Work;
    base_state.settings.organize_enabled = true;
    base_state.settings.tiles_enabled = true;
    base_state.settings.live_tiles_enabled = true;

    base_state.groups = model::MakeDefaultGroups(work_area);
    // Ensure canonical 4-group layout & metadata matching desktop_pack_mockup.html
    if (base_state.groups.size() >= 4) {
        base_state.groups[0].title = L"进行中";
        base_state.groups[0].icon_glyph = L'\xE8A5';
        base_state.groups[0].rule_summary = L"最近 7 天改过的文档";
        base_state.groups[0].focus_visible = true;
        base_state.groups[0].cols = 4;
        base_state.groups[0].visible_rows = 2;
        base_state.groups[0].x = 24;
        base_state.groups[0].y = 24;

        base_state.groups[1].title = L"安装包";
        base_state.groups[1].icon_glyph = L'\xE7B8';
        base_state.groups[1].rule_summary = L".exe · .msi";
        base_state.groups[1].cols = 4;
        base_state.groups[1].visible_rows = 1;
        base_state.groups[1].x = 424;
        base_state.groups[1].y = 24;

        base_state.groups[2].title = L"截图与图片";
        base_state.groups[2].icon_glyph = L'\xEB9F';
        base_state.groups[2].rule_summary = L".png · .jpg · .webp";
        base_state.groups[2].cols = 4;
        base_state.groups[2].visible_rows = 2;
        base_state.groups[2].x = 24;
        base_state.groups[2].y = 296;

        base_state.groups[3].title = L"未归类";
        base_state.groups[3].icon_glyph = L'\xE8B7';
        base_state.groups[3].rule_summary = L"其余桌面文件";
        base_state.groups[3].cols = 4;
        base_state.groups[3].visible_rows = 2;
        base_state.groups[3].x = 424;
        base_state.groups[3].y = 204;
    }

    const std::string gid_work = base_state.groups.size() > 0 ? base_state.groups[0].id : "work";
    const std::string gid_inst = base_state.groups.size() > 1 ? base_state.groups[1].id : "installers";
    const std::string gid_shot = base_state.groups.size() > 2 ? base_state.groups[2].id : "screenshots";
    const std::string gid_misc = base_state.groups.size() > 3 ? base_state.groups[3].id : "misc";

    auto add_item = [&](const wchar_t* name, const wchar_t* ext, bool is_folder, uint64_t bytes,
                        int64_t age_ms, const std::string& gid, const wchar_t* tag_id = L"",
                        uint32_t tag_argb = 0, bool force_loose = false) {
        model::DesktopItem it{};
        it.name = name;
        it.path = std::wstring(L"C:\\Users\\SS\\Desktop\\") + name;
        it.extension = is_folder ? std::wstring{} : std::wstring(ext);
        it.is_folder = is_folder;
        it.size_bytes = bytes;
        it.modified_unix_ms = now_ms - age_ms;
        it.pinned_group_id = gid;
        it.tag_id = tag_id;
        it.tag_argb = tag_argb;
        it.force_loose = force_loose;
        base_state.items.push_back(std::move(it));
    };

    // Group 0: 进行中 (6 items)
    add_item(L"季度汇报.pptx",    L".pptx", false, 14800000ull,  2 * kHourMs, gid_work, L"red",    0xFFE5484Du);
    add_item(L"预算表-2026.xlsx", L".xlsx", false,  1920000ull,  5 * kHourMs, gid_work, L"green",  0xFF30A46Cu);
    add_item(L"合同评审-v3.pdf",  L".pdf",  false,  4380000ull, 20 * kHourMs, gid_work, L"orange", 0xFFF5A524u);
    add_item(L"产品路线图.docx",  L".docx", false,   860000ull,  2 * kDayMs,  gid_work, L"blue",   0xFF3B82F6u);
    add_item(L"架构备忘.md",      L".md",   false,    42000ull,  3 * kDayMs,  gid_work);
    add_item(L"周会纪要.docx",    L".docx", false,   320000ull,  4 * kDayMs,  gid_work);

    // Group 1: 安装包 (4 items -> 753 MB cleanable)
    add_item(L"PulseSetup-1.0.58.exe", L".exe", false,  28ull * 1024ull * 1024ull, 12 * kDayMs, gid_inst);
    add_item(L"7z2600-x64.exe",        L".exe", false,   2ull * 1024ull * 1024ull, 40 * kDayMs, gid_inst);
    add_item(L"node-v22.11.0-x64.msi", L".msi", false,  31ull * 1024ull * 1024ull, 35 * kDayMs, gid_inst);
    add_item(L"显卡驱动-566.14.exe",    L".exe", false, 692ull * 1024ull * 1024ull, 28 * kDayMs, gid_inst);

    // Group 2: 截图与图片 (6 items)
    add_item(L"屏幕截图 2026-11-12.png", L".png",  false,  940000ull,  1 * kDayMs,  gid_shot);
    add_item(L"界面走查-暗色.png",        L".png",  false, 1240000ull,  3 * kDayMs,  gid_shot);
    add_item(L"设计稿参考.webp",          L".webp", false,  620000ull,  6 * kDayMs,  gid_shot);
    add_item(L"白板拍照.jpg",             L".jpg",  false, 3100000ull, 18 * kDayMs,  gid_shot);
    add_item(L"报错截图-已修.png",        L".png",  false,  510000ull, 22 * kDayMs,  gid_shot);
    add_item(L"图标导出预览.png",         L".png",  false,  380000ull,  5 * kDayMs,  gid_shot);

    // Group 3: 未归类 (4 items)
    add_item(L"临时归档",       L"",     true,         0ull, 10 * kDayMs, gid_misc);
    add_item(L"字体备份",       L"",     true,         0ull, 25 * kDayMs, gid_misc);
    add_item(L"ffmpeg-7.1.zip", L".zip", false, 92000000ull, 19 * kDayMs, gid_misc);
    add_item(L"todo.txt",       L".txt", false,     4096ull,  1 * kDayMs, gid_misc);

    // 2 loose items settled cleanly below groups
    add_item(L"年度述职提纲.docx", L".docx", false, 640000ull, 6 * kHourMs, "", L"purple", 0xFF8B5CF6u, true);
    add_item(L"素材包整理",        L"",      true,       0ull, 2 * kDayMs,  "", L"",       0u,          true);

    // Canonical 10-tile 5x7 board matching HTML mockup
    base_state.tiles.clear();
    auto push_tile = [&](const char* id, model::TileKind kind, const wchar_t* title,
                         int col, int row, int w, int h, const wchar_t* target = L"",
                         const wchar_t* note = L"") {
        model::DesktopTile t{};
        t.id = id;
        t.kind = kind;
        t.title = title;
        t.col = col;
        t.row = row;
        t.size = {w, h};
        t.target_path = target;
        t.note_body = note;
        t.analog_clock = true;
        t.live_content = true;
        base_state.tiles.push_back(std::move(t));
    };
    push_tile("t_photos",  model::TileKind::Photos,        L"照片",     0, 0, 4, 2);
    push_tile("t_recycle", model::TileKind::RecycleBin,    L"回收站",   4, 0, 1, 1);
    push_tile("t_thispc",  model::TileKind::ThisPC,        L"此电脑",   4, 1, 1, 1);
    push_tile("t_dl",      model::TileKind::Downloads,     L"下载",     0, 2, 2, 2);
    push_tile("t_recent",  model::TileKind::Recent,        L"最近使用", 2, 2, 2, 2);
    push_tile("t_disk",    model::TileKind::DiskRing,      L"D: 剩 140 GB", 4, 2, 1, 1, L"D:\\");
    push_tile("t_pulse",   model::TileKind::PulseLauncher, L"Pulse",    4, 3, 1, 1);
    push_tile("t_apps",    model::TileKind::Apps,          L"应用",     0, 4, 4, 2);
    push_tile("t_clock",   model::TileKind::Clock,         L"时钟",     4, 4, 1, 1);
    push_tile("t_tray",    model::TileKind::StagingTray,   L"暂存区",   0, 6, 4, 1);
    push_tile("t_note",    model::TileKind::StickyNote,    L"便笺",     4, 5, 1, 2, L"",
              L"周五前发版检查单\n· 4K 显存压测\n· 8 张快照核对");
    // The default smart stack where 最近使用 sits.
    base_state.tiles[4].stack = {{model::TileKind::Recent, L"最近使用", L"", "t_recent"},
                                 {model::TileKind::Calendar, L"日历", L"", "t_cal"},
                                 {model::TileKind::Weather, L"天气", L"", "t_weather"}};
    // App shortcuts the installers left on the desktop: the 应用 tile collects them.
    for (const wchar_t* app : {L"微信.lnk", L"QQ.lnk", L"钉钉.lnk", L"WPS Office.lnk", L"腾讯会议.lnk",
                               L"网易云音乐.lnk", L"Microsoft Edge.lnk", L"百度网盘.lnk", L"剪映.lnk", L"Steam.lnk"}) {
        model::DesktopItem it{};
        it.name = app;
        it.path = std::wstring(L"C:\\Users\\Public\\Desktop\\") + app;
        it.extension = L".lnk";
        it.is_shortcut = true;
        it.modified_unix_ms = now_ms - 20 * kDayMs;
        base_state.items.push_back(std::move(it));
    }
    base_state.todos = model::MakeDefaultTodos();
    base_state.settings.weather_city = L"北京";

    render::LiveTileRuntimeData live{};
    live.photo_total_count = 128;
    live.recycle_bin = {437, 1820ull * 1024ull * 1024ull};
    live.drives = {{L"D:\\", 140ull * 1024ull * 1024ull * 1024ull, 584ull * 1024ull * 1024ull * 1024ull}};
    live.download_items = {
        {L"C:\\Users\\SS\\Downloads\\设计评审-终版.pptx", L"设计评审-终版.pptx", L".pptx", false, 18400000ull, now_ms - 8 * 60000ll},
        {L"C:\\Users\\SS\\Downloads\\账单明细-11月.xlsx", L"账单明细-11月.xlsx", L".xlsx", false,   920000ull, now_ms - 2 * kHourMs},
        {L"C:\\Users\\SS\\Downloads\\字体授权书.pdf",     L"字体授权书.pdf",     L".pdf",  false,  2100000ull, now_ms - 6 * kHourMs},
        {L"C:\\Users\\SS\\Downloads\\组件图标集.zip",     L"组件图标集.zip",     L".zip",  false, 12400000ull, now_ms - 1 * kDayMs},
    };
    live.recent_items = {
        {L"C:\\Users\\SS\\Desktop\\季度汇报.pptx",    L"季度汇报.pptx",    L".pptx", false, 14800000ull, now_ms - 15 * 60000ll},
        {L"P:\\源代码\\desktop_renderer.cpp",         L"desktop_renderer.cpp", L".cpp", false, 98000ull, now_ms - 42 * 60000ll},
        {L"C:\\Users\\SS\\Desktop\\预算表-2026.xlsx", L"预算表-2026.xlsx", L".xlsx", false,  1920000ull, now_ms - 3 * kHourMs},
        {L"C:\\Users\\SS\\Desktop\\合同评审-v3.pdf",  L"合同评审-v3.pdf",  L".pdf",  false,  4380000ull, now_ms - 9 * kHourMs},
    };
    live.pinned_folder_items[L"P:\\源代码"] = {
        {L"P:\\源代码\\src",                  L"src",                  L"",     true,        0ull, now_ms - 10 * 60000ll},
        {L"P:\\源代码\\desktop_renderer.cpp", L"desktop_renderer.cpp", L".cpp", false,  112000ull, now_ms - 18 * 60000ll},
        {L"P:\\源代码\\desktop_overlays.cpp", L"desktop_overlays.cpp", L".cpp", false,  104000ull, now_ms - 25 * 60000ll},
        {L"P:\\源代码\\CMakeLists.txt",       L"CMakeLists.txt",       L".txt", false,    6400ull, now_ms - 2 * kHourMs},
        {L"P:\\源代码\\README.md",            L"README.md",            L".md",  false,   14200ull, now_ms - 1 * kDayMs},
    };
    live.tray_entries = {
        {1, 14800000ull, false, false, L"C:\\Users\\SS\\Desktop\\季度汇报.pptx",   L"季度汇报.pptx"},
        {2,  4380000ull, false, false, L"C:\\Users\\SS\\Desktop\\合同评审-v3.pdf", L"合同评审-v3.pdf"},
        {3,  1240000ull, false, false, L"C:\\Users\\SS\\Desktop\\界面走查-暗色.png", L"界面走查-暗色.png"},
    };
    live.tray_total_bytes = 20420000ull;
    live.weather.valid = true;
    live.weather.city = L"北京";
    live.weather.temp_c = 12; live.weather.code = 2; live.weather.hi_c = 15; live.weather.lo_c = 7;
    live.weather.is_day = true; live.weather.has_sun = true;
    live.weather.sunrise_min = 6 * 60 + 32; live.weather.sunset_min = 17 * 60 + 48;
    live.weather.hours = {{L"15时", 2, 15, true}, {L"16时", 0, 15, true}, {L"17时", 0, 14, true},
                          {L"18时", 3, 12, false}, {L"19时", 1, 11, false}};
    live.weather.days = {{L"明天", 61, 6, 11}, {L"周日", 2, 5, 13}, {L"周一", 0, 7, 16}};
    live.system.valid = true;
    live.system.cpu_pct = 28;
    live.system.mem_used = 10ull << 30;
    live.system.mem_total = 16ull << 30;
    live.system.disk_used_pct = 76;
    live.system.disk_free = 113ull << 30;
    live.system.net_down_bps = 2500000ull;
    live.system.net_up_bps = 420000ull;
    live.system.logical_cores = 16;
    live.system.has_vram = true;
    live.system.vram_used_gb = 4.2f;
    live.system.vram_total_gb = 12.0f;
    live.system.vram_pct = 35.0f;
    live.system.gpu_name = L"RTX 4070";
    for (int i = 0; i < 48; ++i) {
        const float phase = static_cast<float>(i) * 0.24f;
        live.system.cpu_history.push_back(std::clamp(26.0f + 14.0f * std::sin(phase) + 6.0f * std::cos(phase * 2.1f), 6.0f, 88.0f));
        live.system.mem_history.push_back(std::clamp(61.5f + 1.8f * std::sin(phase * 0.4f), 40.0f, 85.0f));
        live.system.net_history.push_back(std::max(12.0f, 1800.0f + 1100.0f * std::sin(phase * 0.7f)));
    }

    auto compute_views_and_settle = [&](model::DesktopModelState& st, bool drawer_open)
        -> std::pair<model::RectI, std::vector<model::GroupComputedView>> {
        const model::RectI br = model::ComputeTileBoardRect(
            work_area, st.settings.tiles_enabled && !drawer_open);
        model::UpdateAppsTileMembership(st);
        model::ResolveGroupCollisions(st.groups, std::nullopt, work_area, br, st.settings.icon_size);
        auto gvs = model::ComputeGroupViews(st, now_ms);
        model::SettleLooseIcons(st.items, gvs, work_area, br,
                                st.settings.icon_size, st.settings.organize_enabled,
                                st.settings.align_to_grid, st.settings.loose_sort_by,
                                st.settings.loose_sort_ascending);
        return {br, std::move(gvs)};
    };

    bool all_ok = true;
    auto export_png = [&](const wchar_t* filename,
                          const model::DesktopModelState& st,
                          const std::vector<model::GroupComputedView>& gvs,
                          const model::RectI& br,
                          const render::DesktopInteractionState& inter,
                          bool with_overlay) {
        const std::wstring path = (out_dir / filename).wstring();
        preview_state = &st;
        preview_live = &live;
        const bool ok = renderer.RenderCompositePng(
            path, st, gvs, br, live, inter,
            with_overlay ? std::function<void(ID2D1DeviceContext*)>([&](ID2D1DeviceContext* dc) {
                ov.CompositeOnto(dc, 0, 0);
            }) : std::function<void(ID2D1DeviceContext*)>{});
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", ipc::WideToUtf8(path).c_str());
        if (!ok) all_ok = false;
    };

    // -----------------------------------------------------------------------
    // 01_organized_work.png: Bloom wallpaper + 4 groups + [可清理 753 MB] + 5x7 tiles
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        inter.hovered_group_id = gid_work;
        export_png(L"01_organized_work.png", st, gvs, br, inter, false);
    }

    // -----------------------------------------------------------------------
    // 09_widgets_edit.png: 1:1 Fig.2 — Tile Edit Mode ([+ 添加小组件] [完成], − badges, + cells)
    // + floating "+ 添加小组件" visual picker beside the visible 5x7 board;
    // 10_widgets_light.png: light theme widget showcase;
    // 11_weather_note_hover.png: 1:1 Fig.1 — Weather 2x2 hovered ([✏] + stack dots) + StickyNote 2x2 + snow-grain headers.
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = true;
        st.tiles.clear();
        auto wt = [&](const char* id, model::TileKind k, const wchar_t* title, int c, int r, int w, int h,
                      const wchar_t* target = L"", const wchar_t* note = L"") {
            model::DesktopTile t{};
            t.id = id; t.kind = k; t.title = title; t.col = c; t.row = r; t.size = {w, h};
            t.target_path = target; t.note_body = note; t.analog_clock = true; t.live_content = true;
            st.tiles.push_back(std::move(t));
        };
        wt("w_photos", model::TileKind::Photos, L"照片", 0, 0, 4, 2);
        wt("w_bin",    model::TileKind::RecycleBin, L"回收站", 4, 0, 1, 1);
        wt("w_pc",     model::TileKind::ThisPC, L"此电脑", 4, 1, 1, 1);
        wt("w_apps",   model::TileKind::Apps, L"应用", 0, 2, 4, 2);
        wt("w_disk",   model::TileKind::DiskRing, L"D: 剩 140 GB", 4, 2, 1, 1, L"D:\\");
        wt("w_pulse",  model::TileKind::PulseLauncher, L"Pulse", 4, 3, 1, 1);
        wt("w_tray",   model::TileKind::StagingTray, L"暂存区", 0, 4, 4, 1);
        wt("w_clock",  model::TileKind::Clock, L"时钟", 4, 4, 1, 1);
        wt("w_wx",     model::TileKind::Weather, L"天气", 1, 5, 2, 2);
        wt("w_note",   model::TileKind::StickyNote, L"便笺", 3, 5, 2, 2, L"",
           L"周五 16:00 前交季度汇报\n· 预算表再核一遍\n· 合同扫描件发法务");
        // Stack Calendar + Todo + Recent inside w_wx (active index 2 = Weather) so green dots & stack dots match Fig.1 & Fig.2!
        st.tiles[8].stack = {
            {model::TileKind::Calendar, L"日历", L"", "s_cal"},
            {model::TileKind::Todo,     L"待办", L"", "s_todo"},
            {model::TileKind::Weather,  L"天气", L"", "s_wx"},
        };
        st.tiles[8].stack_index = 2;

        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);

        // Save/restore tray entries so StagingTray shows the inline <kbd>Ctrl+Shift+S</kbd> empty state per Fig.2
        const auto saved_tray = live.tray_entries;
        const uint64_t saved_tray_bytes = live.tray_total_bytes;
        live.tray_entries.clear();
        live.tray_total_bytes = 0;

        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        inter.tile_edit_mode = true;
        inter.edit_phase = 0.0f;

        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenWidgetGalleryDrawer(work_area_rc, br.x, br.y, st.tiles, model::TileKind::Calendar, std::nullopt);
        export_png(L"09_widgets_edit.png", st, gvs, br, inter, true);
        ov.Dismiss();

        // 11_weather_note_hover.png: normal desktop mode with Weather 2x2 hovered ([✏] + stack dots) + StickyNote 2x2
        render::DesktopInteractionState hover_inter{};
        hover_inter.force_opaque_wallpaper = true;
        hover_inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        hover_inter.hovered_tile_id = "w_wx";
        hover_inter.hovered_tile_edit_btn = true;
        export_png(L"11_weather_note_hover.png", st, gvs, br, hover_inter, false);

        live.tray_entries = saved_tray;
        live.tray_total_bytes = saved_tray_bytes;
    }
    {
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = false;
        st.tiles.clear();
        auto wt = [&](const char* id, model::TileKind k, const wchar_t* title, int c, int r, int w, int h) {
            model::DesktopTile t{}; t.id = id; t.kind = k; t.title = title; t.col = c; t.row = r; t.size = {w, h};
            st.tiles.push_back(std::move(t));
        };
        wt("w_weather", model::TileKind::Weather, L"天气", 0, 0, 4, 2);
        wt("w_clock", model::TileKind::Clock, L"时钟", 4, 0, 1, 1);
        wt("w_bin", model::TileKind::RecycleBin, L"回收站", 4, 1, 1, 1);
        wt("w_todo", model::TileKind::Todo, L"待办", 0, 2, 2, 2);
        wt("w_sys", model::TileKind::System, L"系统", 2, 2, 2, 2);
        wt("w_cal", model::TileKind::Calendar, L"日历", 4, 2, 1, 1);
        wt("w_disk", model::TileKind::DiskRing, L"D:", 4, 3, 1, 1);
        wt("w_apps", model::TileKind::Apps, L"应用", 0, 4, 4, 2);
        wt("w_tray", model::TileKind::StagingTray, L"暂存区", 0, 6, 4, 1);
        st.tiles[3].look.background = model::TileBackground::Color;
        st.tiles[3].look.color_argb = 0xFF10893Eu;
        st.tiles[6].look.show_title = false;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, false);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        export_png(L"10_widgets_light.png", st, gvs, br, inter, false);
    }
    // 12/13_widget_sizes_*.png: every size opened up for the widgets (glance strips, 4x4 to-dos, 2x2 clock…).
    for (const bool dark : {true, false}) {
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = dark;
        st.tiles.clear();
        auto wt = [&](const char* id, model::TileKind k, const wchar_t* title, int c, int r, int w, int h) {
            model::DesktopTile t{}; t.id = id; t.kind = k; t.title = title; t.col = c; t.row = r; t.size = {w, h};
            t.analog_clock = true;
            st.tiles.push_back(std::move(t));
        };
        if (dark) {
            wt("s_wx4", model::TileKind::Weather, L"天气", 0, 0, 4, 1);
            wt("s_clk", model::TileKind::Clock, L"时钟", 4, 0, 1, 1);
            wt("s_cal4", model::TileKind::Calendar, L"日历", 0, 1, 4, 1);
            wt("s_wx2", model::TileKind::Weather, L"天气", 0, 2, 2, 1);
            wt("s_sys2", model::TileKind::System, L"系统", 2, 2, 2, 1);
            wt("s_todo4", model::TileKind::Todo, L"待办", 0, 3, 4, 1);
            wt("s_cal2", model::TileKind::Calendar, L"日历", 0, 4, 2, 1);
            wt("s_todo2", model::TileKind::Todo, L"待办", 2, 4, 2, 1);
            wt("s_sys4", model::TileKind::System, L"系统", 0, 5, 4, 1);
            wt("s_clk4", model::TileKind::Clock, L"时钟", 0, 6, 4, 1);
        } else {
            wt("s_todo44", model::TileKind::Todo, L"待办", 0, 0, 4, 4);
            wt("s_clk", model::TileKind::Clock, L"时钟", 4, 0, 1, 1);
            wt("s_note42", model::TileKind::StickyNote, L"便笺", 0, 4, 4, 2);
            wt("s_tray42", model::TileKind::StagingTray, L"暂存区", 0, 6, 4, 1);
            st.tiles[2].note_body = L"周五 16:00 前交季度汇报\n· 预算表再核一遍\n· 合同扫描件发法务";
        }
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, dark);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        export_png(dark ? L"12_widget_sizes_dark.png" : L"13_widget_sizes_light.png", st, gvs, br, inter, false);
    }
    {
        // 15_gallery_*.png: the drawer's preview at one-row sizes, as the strips draw them on the desktop.
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = true;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        const std::pair<model::TileKind, model::TileSize> cases[] = {
            {model::TileKind::Calendar, {2, 1}}, {model::TileKind::Weather, {4, 1}},
            {model::TileKind::Todo, {2, 1}}, {model::TileKind::System, {4, 1}}};
        for (const auto& [kind, size] : cases) {
            ov.OpenWidgetGalleryDrawer(work_area_rc, br.x, br.y, st.tiles, kind, std::nullopt);
            ov.SelectGallerySize(size);
            const std::wstring name = L"15_gallery_" + std::to_wstring(static_cast<int>(kind)) + L"_" +
                                      std::to_wstring(size.cols) + L"x" + std::to_wstring(size.rows) + L".png";
            export_png(name.c_str(), st, gvs, br, inter, true);
            ov.Dismiss();
        }
    }
    {
        // 16_detail_*.png: the cards 天气 / 日历 / 系统 open beside their tile; the 最近使用 stack hovered (dots + arrows).
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = true;
        st.todos = {{L"核对预算表", false}, {L"合同扫描件发法务", false}, {L"订周五的会议室", true}, {L"给设计评审写纪要", true}};
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        for (const auto& t : st.tiles)
            if (t.stack.size() >= 2) inter.hovered_tile_id = t.id;
        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        overlays::WidgetDetailData d;
        d.weather.valid = true;
        d.weather.city = L"上海";
        d.weather.temp_c = 18; d.weather.code = 2; d.weather.hi_c = 21; d.weather.lo_c = 13;
        d.weather.feels_c = 17; d.weather.humidity_pct = 64; d.weather.wind_kmh = 11; d.weather.updated = L"07:42";
        const int temps[8] = {18, 19, 20, 21, 20, 18, 16, 15};
        const int codes[8] = {2, 1, 0, 0, 2, 3, 61, 61};
        for (int i = 0; i < 8; ++i) d.weather.hours.push_back({std::to_wstring(9 + i) + L"时", codes[i], temps[i]});
        d.weather.days = {{L"明天", 61, 12, 17}, {L"周三", 3, 11, 16}, {L"周四", 2, 10, 18}, {L"周五", 0, 9, 19}, {L"周六", 1, 11, 20}, {L"周日", 71, 4, 9}};
        d.system.valid = true; d.system.cpu_pct = 23; d.system.mem_used = 10ull << 30; d.system.mem_total = 16ull << 30;
        d.system.disk_used_pct = 71; d.system.disk_free = 113ull << 30; d.system.net_down_bps = 2400ull * 1024;
        d.todos = st.todos;
        d.weather_city = L"上海";
        const RECT anchor{br.x + 400, br.y + 40, br.x + 584, br.y + 224};
        d.weather.has_utc_offset = true;
        d.weather.utc_offset_s = 8 * 3600 + 3 * 3600;  // a city three hours ahead of UTC+8, so the card shows it
        d.drives = {{L"C:\\", 113ull << 30, 476ull << 30}, {L"D:\\", 3546ull << 30, 3726ull << 30}, {L"E:\\", 12ull << 30, 238ull << 30}};
        d.analog_clock = true;
        for (const auto kind : {model::TileKind::Weather, model::TileKind::Calendar, model::TileKind::System,
                                model::TileKind::Clock, model::TileKind::DiskRing}) {
            d.kind = kind;
            ov.OpenWidgetDetail(anchor, "snap", d);
            export_png((L"16_detail_" + std::to_wstring(static_cast<int>(kind)) + L".png").c_str(), st, gvs, br, inter, true);
            ov.Dismiss();
        }
    }
    {
        // 17_hover_*.png: a hovered 下载 row (在文件夹中显示), a hovered 回收站 (清空), a blue 便笺.
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = true;
        for (auto& t : st.tiles)
            if (t.kind == model::TileKind::StickyNote) t.note_color = 2;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        // 1x1 stack (dots only, no arrows) and a blue note with its matching accent.
        for (auto& t : st.tiles)
            if (t.kind == model::TileKind::RecycleBin && t.stack.empty())
                t.stack = {{model::TileKind::RecycleBin, L"回收站", L"", t.id}, {model::TileKind::ThisPC, L"此电脑", L"", "pc2"}};
        for (const auto kind : {model::TileKind::Downloads, model::TileKind::RecycleBin}) {
            render::DesktopInteractionState inter{};
            inter.force_opaque_wallpaper = true;
            for (const auto& t : st.tiles)
                if (model::ActiveTileView(t).kind == kind) inter.hovered_tile_id = t.id;
            inter.hovered_tile_row = 1;
            export_png((L"17_hover_" + std::to_wstring(static_cast<int>(kind)) + L".png").c_str(), st, gvs, br, inter, false);
        }
        {
            // An app pressed in the 应用坞 tile: only its icon reacts, the card stays put.
            render::DesktopInteractionState inter{};
            inter.force_opaque_wallpaper = true;
            inter.pressed_app_index = 1;
            export_png(L"17_app_pressed.png", st, gvs, br, inter, false);
        }
        {
            // 18_dock_hover.png: Reference-faithful bottom-center macOS 26 Tahoe Liquid Glass Dock
            // with dynamic capsule expansion, raised-cosine fisheye magnification wave, live active/running
            // indicator dots, vertical glass divider, Downloads + Widgets + Trash, and floating frosted tooltip.
            model::DesktopModelState dock_st = base_state;
            dock_st.settings.dark_mode = true;
            dock_st.settings.default_material = model::CardMaterial::LiquidGlass;
            dock_st.settings.dock_enabled = true;
            dock_st.settings.dock_icon_size = 48;
            dock_st.settings.dock_magnification = true;
            dock_st.settings.dock_max_scale_x100 = 152;
            dock_st.tiles.clear();

            renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
            auto [dock_br, dock_gvs] = compute_views_and_settle(dock_st, false);

            auto saved_dock = live.dock;
            live.dock.BuildDemoItems(true);
            // Show unread notification badge on Edge to verify macOS #FF3B30 pill rendering as well.
            if (live.dock.items.size() > 1) live.dock.items[1].badge_count = 3;
            const model::RectI wa{0, 0, 1920, 1032};
            live.dock.ComputeGeometry(wa, dock_st.settings, -1.0f, 0.0f, 0.0);
            const int focus_idx = live.dock.items.size() > 4 ? 4 : 0; // 系统设置 (redrawn Tahoe double-gear icon)
            const float focus_x = live.dock.items[static_cast<size_t>(focus_idx)].rest_cx;
            live.dock.ComputeGeometry(wa, dock_st.settings, focus_x, 1.0f, 0.0);

            render::DesktopInteractionState dock_inter{};
            dock_inter.force_opaque_wallpaper = true;
            dock_inter.dock_bar_hovered = true;
            dock_inter.dock_bar_tooltip_index = focus_idx;
            dock_inter.dock_bar_tooltip_alpha = 1.0f;
            export_png(L"18_dock_hover.png", dock_st, dock_gvs, dock_br, dock_inter, false);

            // 18_flow_bar*.png: the same items as 流转栏 — the full-width bar with the system capsule at
            // the right end, at rest and with the hovered item name visible.
            {
                model::DesktopModelState flow_st = dock_st;
                flow_st.settings.dock_style = 1;
                flow_st.settings.dock_position = 0;
                flow_st.settings.dock_system_area = true;
                live.dock.BuildDemoSystemSnapshot(false, true);
                for (size_t i = 0; i < live.dock.items.size(); ++i) {
                    auto& it = live.dock.items[i];
                    if (it.kind != render::DockBarItemKind::App) continue;
                    if (i == 1 || i == 2 || i == 5) it.running = true;
                    it.active = (i == 2);
                }
                live.dock.ComputeGeometry(wa, flow_st.settings, -1.0f, 0.0f, 0.0);
                render::DesktopInteractionState flow_inter{};
                flow_inter.force_opaque_wallpaper = true;
                export_png(L"18_flow_bar.png", flow_st, dock_gvs, dock_br, flow_inter, false);
                const float hover_x = live.dock.items[static_cast<size_t>(focus_idx)].rest_cx;
                live.dock.ComputeGeometry(wa, flow_st.settings, hover_x, 1.0f, 0.0);
                live.dock.flow_feedback.Advance(focus_idx, .1f, 0.);
                flow_inter.dock_bar_hovered = true;
                flow_inter.dock_bar_tooltip_index = focus_idx;
                flow_inter.dock_bar_tooltip_alpha = 1.0f;
                export_png(L"18_flow_bar_hover.png", flow_st, dock_gvs, dock_br, flow_inter, false);
                // 18_flow_bar_pills.png: the app in front with three windows, its capsules out, the pointer on the second.
                {
                    std::vector<render::LiquidDockBarState::FlowPill> pills(3);
                    pills[0].title = L"\u5B63\u5EA6\u62A5\u544A.docx";
                    pills[1].title = L"Pulse \u8BBE\u8BA1\u7A3F";
                    pills[2].title = L"Release notes 1.0.27 - draft for review";
                    pills[1].focused = true;
                    for (size_t i = 0; i < pills.size(); ++i) pills[i].hwnd = reinterpret_cast<HWND>(0x100 + i);
                    live.dock.items[2].windows.clear();
                    for (const auto& p : pills) live.dock.items[2].windows.push_back(p.hwnd);   // three marks under it
                    live.dock.OpenFlowPills(live.dock.items[2].key, std::move(pills), 0.0);
                    live.dock.ComputeGeometry(wa, flow_st.settings, live.dock.items[2].rest_cx, 1.0f, 0.0);
                    if (live.dock.flow_pills.size() > 1) {
                        const auto& r = live.dock.flow_pills[1].rect;
                        live.dock.flow_hot_pill = 1;
                        live.dock.ComputeGeometry(wa, flow_st.settings, (r.left + r.right) * 0.5f, 1.0f, 0.0);
                    }
                    flow_inter.dock_bar_tooltip_index = 2;
                    flow_inter.dock_bar_tooltip_alpha = 0.0f;
                    export_png(L"18_flow_bar_pills.png", flow_st, dock_gvs, dock_br, flow_inter, false);
                }
            }
            live.dock = std::move(saved_dock);
        }
    }
    {
        // 14: a 2x2 clock and a 4x2 tray, the remaining new sizes.
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = true;
        st.tiles.clear();
        auto wt = [&](const char* id, model::TileKind k, const wchar_t* title, int c, int r, int w, int h) {
            model::DesktopTile t{}; t.id = id; t.kind = k; t.title = title; t.col = c; t.row = r; t.size = {w, h};
            t.analog_clock = true;
            st.tiles.push_back(std::move(t));
        };
        wt("s_clk22", model::TileKind::Clock, L"时钟", 0, 0, 2, 2);
        wt("s_tray42", model::TileKind::StagingTray, L"暂存区", 0, 2, 4, 2);
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        export_png(L"14_widget_sizes_more.png", st, gvs, br, inter, false);
    }

    // -----------------------------------------------------------------------
    // 02_context_menu_file.png: FileIcon context menu + cascading "移到分组 ▸" submenu
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        inter.selected_paths.insert(st.items[0].path);
        inter.focused_path = st.items[0].path;

        overlays::ContextMenuSpec spec{};
        spec.target_kind = overlays::ContextMenuTargetKind::FileIcon;
        spec.screen_anchor = POINT{118, 128};
        spec.target_path = st.items[0].path;
        spec.target_name = st.items[0].name;
        spec.current_group_id = gid_work;
        spec.current_tag_id = L"red";
        spec.item_in_tray = true;
        spec.tag_palette = DefaultTagPalette();
        for (const auto& g : st.groups) {
            spec.groups_list.push_back({g.id, g.title, g.icon_glyph});
        }
        spec.initial_open_submenu_id = "sub:move-group";

        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenContextMenu(spec, st.settings);
        ov.SetAsyncShellVerbs(1, {
            {101, true, false, false, 0, L"", L"7zip", L"用 7-Zip 打开压缩包"},
            {102, true, false, false, 0, L"", L"defender", L"使用 Microsoft Defender 扫描"},
        });
        export_png(L"02_context_menu_file.png", st, gvs, br, inter, true);
        ov.Dismiss();
    }

    // -----------------------------------------------------------------------
    // 03_type_to_search.png: #dsearch popup ("汇报") + local & Pulse hits + highlighted icon
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        inter.search_highlight_query = L"汇报";
        inter.banner_suppressed = true;

        std::vector<overlays::SearchHitEntry> local_hits = {
            {st.items[0].path, L"季度汇报.pptx", 14800000ull, false, true, L"进行中"},
        };
        std::vector<overlays::SearchHitEntry> remote_hits = {
            {L"D:\\归档\\2026Q3\\Q3业务汇报终稿.pptx", L"Q3业务汇报终稿.pptx", 22400000ull, false, false, L"D:\\归档\\2026Q3"},
            {L"D:\\文档\\汇报模板-深色宽屏.potx",      L"汇报模板-深色宽屏.potx", 6100000ull, false, false, L"D:\\文档"},
            {L"P:\\项目\\周度进展汇报汇总.xlsx",       L"周度进展汇报汇总.xlsx", 1450000ull, false, false, L"P:\\项目"},
        };
        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenSearchPopup(work_area_rc, L"汇报", std::move(local_hits));
        ov.UpdateRemoteSearchHits(std::move(remote_hits));
        export_png(L"03_type_to_search.png", st, gvs, br, inter, true);
        ov.Dismiss();
    }

    // -----------------------------------------------------------------------
    // 04_health_drawer.png: Right-hand Health Check drawer (tiles hidden per HTML)
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, true);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.side_drawer_open = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;

        model::HealthReport rep{};
        rep.score = 72;
        rep.issues = {
            {model::HealthIssueKind::InstalledInstaller, L"C:\\Users\\SS\\Desktop\\显卡驱动-566.14.exe",
             L"显卡驱动-566.14.exe", 692ull * 1024ull * 1024ull, L"已安装同版本 · 692 MB", true},
            {model::HealthIssueKind::InstalledInstaller, L"C:\\Users\\SS\\Desktop\\node-v22.11.0-x64.msi",
             L"node-v22.11.0-x64.msi", 31ull * 1024ull * 1024ull, L"已安装 Node.js 22.11 · 31 MB", true},
            {model::HealthIssueKind::InstalledInstaller, L"C:\\Users\\SS\\Desktop\\7z2600-x64.exe",
             L"7z2600-x64.exe", 2ull * 1024ull * 1024ull, L"已安装 7-Zip 26.00 · 2.0 MB", true},
            {model::HealthIssueKind::StaleScreenshot, L"C:\\Users\\SS\\Desktop\\报错截图-已修.png",
             L"报错截图-已修.png", 510000ull, L"22 天未打开 · 498 KB", true},
            {model::HealthIssueKind::StaleScreenshot, L"C:\\Users\\SS\\Desktop\\白板拍照.jpg",
             L"白板拍照.jpg", 3100000ull, L"18 天未打开 · 3.0 MB", true},
            {model::HealthIssueKind::BrokenShortcut, L"C:\\Users\\SS\\Desktop\\旧版原型预览.lnk",
             L"旧版原型预览.lnk", 2048ull, L"目标路径已不存在", true},
            {model::HealthIssueKind::EmptyFolder, L"C:\\Users\\SS\\Desktop\\临时归档",
             L"临时归档", 0ull, L"空文件夹", true},
            {model::HealthIssueKind::OneTimeUse, L"C:\\Users\\SS\\Desktop\\ffmpeg-7.1.zip",
             L"ffmpeg-7.1.zip", 92000000ull, L"已解压过 · 87.7 MB", false},
        };
        for (const auto& iss : rep.issues) rep.total_reclaimable_bytes += iss.reclaimable_bytes;

        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenHealthDrawer(work_area_rc, rep, st.items.size());
        export_png(L"04_health_drawer.png", st, gvs, br, inter, true);
        ov.Dismiss();
    }

    // -----------------------------------------------------------------------
    // 05_beautify_drawer.png: Dusk preset wallpaper + Beautify drawer open (Liquid Glass modes)
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        st.settings.wallpaper_preset = model::WallpaperPreset::Dusk;
        st.settings.default_material = model::CardMaterial::LiquidGlass;
        model::ApplyGlassPreset(static_cast<uint8_t>(model::GlassPreset::ClearDroplet), st.settings);
        renderer.ReloadWallpaper(model::WallpaperPreset::Dusk, true);
        auto [br, gvs] = compute_views_and_settle(st, true);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.side_drawer_open = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;

        std::unordered_set<uint8_t> active_widgets{
            static_cast<uint8_t>(model::TileKind::Clock),
            static_cast<uint8_t>(model::TileKind::StickyNote),
            static_cast<uint8_t>(model::TileKind::StagingTray),
        };
        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenBeautifyDrawer(work_area_rc, st.settings, active_widgets);
        export_png(L"05_beautify_drawer.png", st, gvs, br, inter, true);
        ov.Dismiss();

        // 13_widget_gallery_4x4.png: 4x4 16-widget gallery drawer showcasing Pomodoro & new widgets
        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenWidgetGalleryDrawer(work_area_rc, br.x, br.y, st.tiles, model::TileKind::Pomodoro, std::nullopt);
        export_png(L"13_widget_gallery_4x4.png", st, gvs, br, inter, true);
        ov.Dismiss();
    }

    // -----------------------------------------------------------------------
    // 06_focus_scene.png: Focus scene (only 进行中 expanded; others collapsed & dimmed + #banner)
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        st.settings.active_scene = model::DesktopScene::Focus;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        export_png(L"06_focus_scene.png", st, gvs, br, inter, false);
    }

    // -----------------------------------------------------------------------
    // 07_present_scene.png: Present scene (groups/loose hidden, personal tiles veiled + #banner)
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        st.settings.active_scene = model::DesktopScene::Present;
        st.settings.wallpaper_preset = model::WallpaperPreset::Photo;
        renderer.ReloadWallpaper(model::WallpaperPreset::Photo, true);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        export_png(L"07_present_scene.png", st, gvs, br, inter, false);
    }

    // -----------------------------------------------------------------------
    // 08_ai_organize_drawer.png: Right-hand "✦ AI 智能收纳" acrylic drawer (22 -> 12 / 4 / 13)
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, true);
        auto [br, gvs] = compute_views_and_settle(st, true);
        render::DesktopInteractionState inter{};
        inter.force_opaque_wallpaper = true;
        inter.side_drawer_open = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;

        overlays::AiDrawerViewState ais{};
        ais.phase = overlays::AiDrawerPhase::PlanReady;
        ais.connection.configured = true;
        ais.connection.assistant_enabled = true;
        ais.connection.service_id = "deepseek";
        ais.connection.provider_name = L"DeepSeek";
        ais.connection.model_id = "deepseek-flash";
        ais.strategy = ai::AiOrganizeStrategy::ArchiveClutter;
        ais.pin_created_folders = true;

        ais.plan.from_ai_model = true;
        ais.plan.model_badge = L"DeepSeek · deepseek-flash";
        ais.plan.summary = L"保留「进行中」活跃文档，将 13 项散落与历史文件归入 4 个目录";
        ais.plan.desktop_before_count = st.items.size(); // 22 items -> 12 after archiving 13 into 3 new + 1 existing

        {
            ai::AiArchiveGroupPlan g1{};
            g1.folder_name = L"项目汇报与文档归档";
            g1.target_folder_path = L"C:\\Users\\SS\\Desktop\\项目汇报与文档归档";
            g1.reason = L"汇集述职提纲、历史周会纪要与备忘文档，便于按阶段查阅";
            g1.folder_already_exists = false;
            g1.items = {
                {L"年度述职提纲.docx", L"C:\\Users\\SS\\Desktop\\年度述职提纲.docx", 640000ull, 0, false, true},
                {L"周会纪要.docx",     L"C:\\Users\\SS\\Desktop\\周会纪要.docx",     320000ull, 4, false, true},
                {L"架构备忘.md",       L"C:\\Users\\SS\\Desktop\\架构备忘.md",        42000ull, 3, false, true},
                {L"todo.txt",          L"C:\\Users\\SS\\Desktop\\todo.txt",            4096ull, 1, false, true},
            };
            ais.plan.groups.push_back(std::move(g1));
        }
        {
            ai::AiArchiveGroupPlan g2{};
            g2.folder_name = L"安装包与驱动归档";
            g2.target_folder_path = L"C:\\Users\\SS\\Desktop\\安装包与驱动归档";
            g2.reason = L"已安装或一次性使用的安装程序统一收纳，释放 753 MB 空间";
            g2.folder_already_exists = false;
            g2.items = {
                {L"显卡驱动-566.14.exe",    L"C:\\Users\\SS\\Desktop\\显卡驱动-566.14.exe",    692ull * 1024ull * 1024ull, 28, false, true},
                {L"node-v22.11.0-x64.msi",  L"C:\\Users\\SS\\Desktop\\node-v22.11.0-x64.msi",   31ull * 1024ull * 1024ull, 35, false, true},
                {L"PulseSetup-1.0.58.exe",  L"C:\\Users\\SS\\Desktop\\PulseSetup-1.0.58.exe",   28ull * 1024ull * 1024ull, 12, false, true},
                {L"7z2600-x64.exe",         L"C:\\Users\\SS\\Desktop\\7z2600-x64.exe",           2ull * 1024ull * 1024ull, 40, false, true},
            };
            ais.plan.groups.push_back(std::move(g2));
        }
        {
            ai::AiArchiveGroupPlan g3{};
            g3.folder_name = L"素材包整理";
            g3.target_folder_path = L"C:\\Users\\SS\\Desktop\\素材包整理";
            g3.reason = L"复用桌面上已有的「素材包整理」目录收纳历史截图与白板照片";
            g3.folder_already_exists = true;
            g3.items = {
                {L"白板拍照.jpg",      L"C:\\Users\\SS\\Desktop\\白板拍照.jpg",      3100000ull, 18, false, true},
                {L"报错截图-已修.png", L"C:\\Users\\SS\\Desktop\\报错截图-已修.png",  510000ull, 22, false, true},
                {L"设计稿参考.webp",   L"C:\\Users\\SS\\Desktop\\设计稿参考.webp",    620000ull,  6, false, true},
            };
            ais.plan.groups.push_back(std::move(g3));
        }
        {
            ai::AiArchiveGroupPlan g4{};
            g4.folder_name = L"工具包与历史备份";
            g4.target_folder_path = L"C:\\Users\\SS\\Desktop\\工具包与历史备份";
            g4.reason = L"压缩包与字体备份集中存放，保持工作桌面专注清爽";
            g4.folder_already_exists = false;
            g4.items = {
                {L"ffmpeg-7.1.zip", L"C:\\Users\\SS\\Desktop\\ffmpeg-7.1.zip", 92000000ull, 19, false, true},
                {L"字体备份",       L"C:\\Users\\SS\\Desktop\\字体备份",              0ull, 25, true,  true},
            };
            ais.plan.groups.push_back(std::move(g4));
        }

        ov.SetAppearance(true, renderer.Backdrop().VibrantAccentArgb());
        ov.OpenAiOrganizeDrawer(work_area_rc, ais);
        export_png(L"08_ai_organize_drawer.png", st, gvs, br, inter, true);
        ov.Dismiss();
    }

    // -----------------------------------------------------------------------
    // 09_sticky_and_beautify_light.png: Light-mode Sticky Note + Beautify verification
    // -----------------------------------------------------------------------
    {
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = false;
        st.settings.wallpaper_preset = model::WallpaperPreset::Bloom;
        renderer.ReloadWallpaper(model::WallpaperPreset::Bloom, false);
        auto [br, gvs] = compute_views_and_settle(st, false);
        render::DesktopInteractionState inter{};
        inter.host_dark_mode = false;
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;

        ov.SetAppearance(false, 0xFF0078D4u);
        ov.OpenStickyNotePopover(RECT{960, 260, 1280, 480}, "tile_note", L"下载\n整理桌面安装包");
        export_png(L"09_sticky_note_light.png", st, gvs, br, inter, true);
        ov.Dismiss();

        inter.side_drawer_open = true;
        auto [br2, gvs2] = compute_views_and_settle(st, true);
        std::unordered_set<uint8_t> active_widgets{
            static_cast<uint8_t>(model::TileKind::Clock),
            static_cast<uint8_t>(model::TileKind::StagingTray),
        };
        ov.SetAppearance(false, 0xFF0078D4u);
        ov.OpenBeautifyDrawer(work_area_rc, st.settings, active_widgets);
        export_png(L"10_beautify_light.png", st, gvs2, br2, inter, true);
        ov.Dismiss();
    }

    // 11-12. Liquid Glass dark & light full desktop states
    for (int lg_dark : {1, 0}) {
        model::DesktopModelState st = base_state;
        st.settings.dark_mode = (lg_dark != 0);
        st.settings.default_material = model::CardMaterial::LiquidGlass;
        model::ApplyGlassPreset(static_cast<uint8_t>(model::GlassPreset::ClearDroplet), st.settings);
        st.settings.wallpaper_preset = lg_dark ? model::WallpaperPreset::Dusk : model::WallpaperPreset::Bloom;
        st.settings.dock_enabled = true;
        st.tiles.erase(std::remove_if(st.tiles.begin(), st.tiles.end(),
                                      [](const model::DesktopTile& t) { return t.kind == model::TileKind::Apps; }),
                       st.tiles.end());
        renderer.ReloadWallpaper(st.settings.wallpaper_preset, st.settings.dark_mode);
        auto [br, gvs] = compute_views_and_settle(st, false);
        auto saved_dock = live.dock;
        live.dock.BuildDemoItems(true);
        live.dock.ComputeGeometry({0, 0, 1920, 1032}, st.settings, -1.0f, 0.0f, 0.0);
        render::DesktopInteractionState inter{};
        inter.host_dark_mode = st.settings.dark_mode;
        inter.force_opaque_wallpaper = true;
        inter.cleanable_installer_bytes = 753ull * 1024ull * 1024ull;
        export_png(lg_dark ? L"11_liquid_glass_dark.png" : L"12_liquid_glass_light.png",
                   st, gvs, br, inter, false);
        live.dock = std::move(saved_dock);
    }

    ov.Shutdown();
    renderer.Shutdown();
    CoUninitialize();
    return all_ok ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Mode 4: Interactive Out-of-Process Desktop Session
// ---------------------------------------------------------------------------
class DesktopHostSession {
    friend struct DesktopDragHostTestPeer;
    friend struct DesktopGroupHostTestPeer;
    friend struct DesktopPersistenceHostTestPeer;
    friend struct DesktopPreviewHostTestPeer;
    friend struct DesktopVideoPauseHostTestPeer;
public:
    DesktopHostSession(std::wstring pipe_name, DWORD parent_pid, std::wstring instance_id = {})
        : pipe_name_(std::move(pipe_name)),
          parent_pid_(parent_pid),
          instance_id_(host::SanitizeInstanceId(instance_id)) {}
    ~DesktopHostSession() { StopVsyncClockThread(); }

    int Run() {
        if (parent_pid_ != 0) {
            parent_proc_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent_pid_);
        }

        msg_host_takeover_ = host::RegisterHostTakeoverMessage();
        const bool use_single_instance = !host::IsHeadlessTestMode();
        if (use_single_instance) {
            if (!single_instance_.AcquireAndTakeOver(instance_id_)) {
                mount::MountLog("session abort: single_instance AcquireAndTakeOver failed");
                if (parent_proc_) {
                    CloseHandle(parent_proc_);
                    parent_proc_ = nullptr;
                }
                return 4;
            }
        }

        tag_palette_ = DefaultTagPalette();
        SeedTagsFromLocalPulseFiles();
        overlays_.SetTagPalette(tag_palette_);
        LoadOrInitModel();
        // 应用程序 opens with last session's apps and icons, read on the scan thread: an update of the extension
        // (which restarts this host) no longer means a rescan and every icon decoded again before it shows.
        if (!host::IsHeadlessTestMode()) {
            app_drawer_scanner_.UseDiskCache(
                (std::filesystem::path(mount::DefaultLayoutStateFilePath()).parent_path() / L"desktop_app_catalog.cache").wstring());
        }
        MaybeTakeDailyLayoutSnapshot();
        ApplyWidgetPrefs();
        ApplySystemAppearance();

        mount::MountHostCallbacks mcb{};
        mcb.include_host_strip = [this](const RECT& monitor, RECT& work) {
            flow_work_areas_.IncludeStrip(monitor, work);
        };
        mcb.on_message = [this](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
            return OnSurfaceMessage(hwnd, msg, wp, lp, handled);
        };
        mcb.on_geometry_changed = [this](const model::RectI& bounds, uint32_t dpi) {
            state_.monitors = MonitorsInDip();
            RefreshDockDisplays();
            RecomputeLayout();
            renderer_.Resize(static_cast<uint32_t>(bounds.w), static_cast<uint32_t>(bounds.h));
            renderer_.SetSurfaceGeometry(dpi, PrimaryMonitorPx(), bounds);
            const model::RectI pm = PrimaryMonitorPx();
            video_ctrl_.OnMonitorGeometryChanged(static_cast<uint32_t>(std::max(320, pm.w)),
                                                 static_cast<uint32_t>(std::max(240, pm.h)));
            SyncSecondaryVideoMonitors();
            overlays_.SetDipScale(dpi / 96.0f);
            RefreshLiveWallpaperState();
            renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
            renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
            video_ctrl_.SetGlassConsumers(renderer_.HasLiveGlassConsumers(), overlays_.NeedsLiveVideoFrame());
            SyncHoverGlassTimer();
        };
        mcb.on_wallpaper_changed = [this]() {
            last_sys_wallpaper_token_ = render::WallpaperBackdrop::QuerySystemWallpaperChangeToken();
            RecordExternalSystemWallpaperIfChanged();
            RefreshLiveWallpaperState();
            if (state_.settings.wallpaper_preset == model::WallpaperPreset::System) {
                renderer_.ReloadWallpaper(model::WallpaperPreset::System, state_.settings.dark_mode);
                renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
                SyncHoverGlassTimer();
            }
        };
        mcb.on_explorer_restarted = [this]() {
            SyncTaskbarForDock(true);
            RefreshLiveWallpaperState();
            SyncSecondaryVideoMonitors();
            renderer_.InvalidateAll();
            renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
            video_ctrl_.SetGlassConsumers(renderer_.HasLiveGlassConsumers(), overlays_.NeedsLiveVideoFrame());
            SyncHoverGlassTimer();
        };

        const bool isolated_instance = !instance_id_.empty();
        if (isolated_instance) ApplyDockDisplayTestEnv();
        // A test or isolated instance shares the desktop's windows with the user: 台前调度 would tuck the user's
        // windows away. There it starts only when turned on explicitly (the stage: command).
        stage_auto_start_ = !isolated_instance && !host::IsHeadlessTestMode();
        const std::wstring snapshot_path = SnapshotFilePath();
        const std::wstring takeover_reg_key = TakeoverRegKey();
        if (!mount_.Mount(!isolated_instance, snapshot_path, std::move(mcb), takeover_reg_key.c_str())) {
            if (parent_proc_) {
                CloseHandle(parent_proc_);
                parent_proc_ = nullptr;
            }
            return 2;
        }

        RefreshDesktopItems(&mount_.InitialSnapshot());
        RefreshLiveTileData();
        RefreshHealthStats();
        RecomputeLayout();

        const model::RectI sb = mount_.SurfaceBounds();
        state_.monitors = MonitorsInDip();
        RefreshDockDisplays();
        if (DockDisplayIndex() != live::PrimaryDockDisplay(dock_displays_)) RecomputeLayout();
        renderer_.SetSurfaceGeometry(mount_.CurrentDpi(), PrimaryMonitorPx(), sb);
        if (!renderer_.InitializeForHwnd(mount_.Hwnd(),
                                         static_cast<uint32_t>(sb.w),
                                         static_cast<uint32_t>(sb.h),
                                         true,
                                         false)) {
            mount_.Unmount(!isolated_instance);
            if (parent_proc_) {
                CloseHandle(parent_proc_);
                parent_proc_ = nullptr;
            }
            return 3;
        }
        renderer_.Backdrop().SetAsyncReadyCallback([this, hwnd = mount_.Hwnd()]() {
            if (!icons_ready_posted_.exchange(true) && hwnd && IsWindow(hwnd)) PostMessageW(hwnd, kMsgIconsReady, 0, 0);
        });
        renderer_.ConfigureLiveWallpaperNotification(mount_.Hwnd(), kMsgLiveGlassFrame);
        live_watcher_.Start(mount_.Hwnd(), kMsgLiveWallpaperProbe);
        RefreshLiveWallpaperState();
        wts_registered_ = WTSRegisterSessionNotification(mount_.Hwnd(), NOTIFY_FOR_THIS_SESSION) != FALSE;
        display_power_notify_ = RegisterPowerSettingNotification(
            mount_.Hwnd(), &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
        InitVideoWallpaperController();
        last_sys_wallpaper_token_ = render::WallpaperBackdrop::QuerySystemWallpaperChangeToken();
        last_spi_wallpaper_ = CurrentSystemWallpaperPath();
        renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
        if (!isolated_instance && state_.settings.wallpaper_preset != model::WallpaperPreset::System) {
            SyncSystemDesktopWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode, false);
        }
        last_activity_tick_ = GetTickCount64();
        working_set_trimmed_ = false;
        SyncOverlayInteractionFlags();

        overlays_.SetDipScale(mount_.DipScale());
        SetupOverlays();
        SetupDropTarget();
        if (layout_recovered_from_snapshot_) ShowInfoToast(l10n::Get(l10n::StringId::LayoutSnapshotRecovered));

        SyncWatcherDirectories(true);

        g_console_close_target.store(mount_.Hwnd());
        SetConsoleCtrlHandler(&OnConsoleCtrl, TRUE);
        dock_bar_reveal_ = state_.settings.dock_enabled ? 1.0f : 0.0f;
        interaction_.dock_bar_reveal = dock_bar_reveal_;
        interaction_.external_dock_name_tip = !host::IsHeadlessTestMode();
        StartVsyncClockThread();
        SetTimer(mount_.Hwnd(), kTimerHeartbeat, 1000, nullptr);
        SetTimer(mount_.Hwnd(), kTimerLiveTiles, 3000, nullptr);
        SetTimer(mount_.Hwnd(), kTimerDockAutoHide, 120, nullptr);
        taskbar_control_allowed_ = TaskbarControlAllowed();
        SyncTaskbarForDock(false);
        SyncFlowWorkAreas();
#ifndef PULSE_DESKTOP_DRAG_TEST
        media_monitor_.Start(mount_.Hwnd(), kMsgMediaReady);
        media_monitor_.SetEnabled(WantMediaSessions());
        device_use_monitor_.Start(mount_.Hwnd(), kMsgDeviceUseChanged);
        download_watch_.Start(mount_.Hwnd(), kMsgDownloadsChanged);
        dock_sys_monitor_.SetClock24h(state_.settings.widgets.clock_24h);
        dock_sys_monitor_.SetPinnedTrayKeys(state_.settings.dock_tray_pinned_keys);
        dock_sys_monitor_.Start(mount_.Hwnd(), kMsgDockSysReady);
        dock_sys_monitor_.SetEnabled(state_.settings.dock_enabled && state_.settings.dock_system_area);
        StartShellAttention();
        if (!host::IsHeadlessTestMode()) live::StartJumpListIndex();  // the Dock menus' jump lists
        // 节假日: the built-in notices at once, then cached and downloaded years (never in tests: no network).
        if (!host::IsHeadlessTestMode()) {
            holiday_updater_.Start(mount_.Hwnd(), kMsgHolidaysReady,
                                   (std::filesystem::path(mount::DefaultLayoutStateFilePath()).parent_path() / L"holidays").wstring());
            toast_listener_.Start(mount_.Hwnd(), kMsgToastsReady);   // 通知: what the notifications say
            chat_reader_.Start(mount_.Hwnd(), kMsgChatsReady);       // 通知: WeChat's chats, Feishu's popups
        }
        if (model::BoardHasKind(state_.tiles, model::TileKind::Battery)) {
            live_data_.battery = live::SampleBatteryPower(true);
            last_battery_sample_ms_ = GetTickCount64();
            last_bt_sample_ms_ = last_battery_sample_ms_;
        }
        g_dock_minimize_notify_hwnd.store(mount_.Hwnd());
        g_fg_change_posted.store(false);
        dock_min_hook_ = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                         &OnDockWinMinimizeEvent, 0, 0,
                                         WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        foreground_hook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                           &OnSystemForegroundEvent, 0, 0,
                                           WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
#endif
        SyncWinKeyHook();
        SyncQuickHotkey();
        stage_.SetNotify(mount_.Hwnd(), kMsgStageWindows);
        stage_.SetWake([this]() { KickStageTimer(); });
        stage_.SetSnapshotFallback([this](HWND w, stage::StageImage& out) { return StageSnapshotFallback(w, out); });
        stage_.SetMenuHandler([this](POINT at, std::vector<pulse::ui::FluentMenuItem> items) {
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            return overlays_.TrackOverlayFluentMenu(at, std::move(items));
        });
        stage_.SetExcludeHandler([this](const std::wstring& app, const std::wstring& name) {
            auto& keys = state_.settings.stage_excluded_apps;
            if (std::find(keys.begin(), keys.end(), app) != keys.end()) return;
            keys.push_back(app);
            state_.settings.stage_excluded_names.resize(keys.size() - 1);
            state_.settings.stage_excluded_names.push_back(name);
            SaveModel();
            ApplyStageSettings();
        });
        ApplyStageSettings();

        renderer_.InvalidateAll();
        renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
        mount_.HideNativeIconsNow();
        if (use_single_instance) {
            single_instance_.PublishHwndAndReleaseTakeoverLock(mount_.Hwnd());
        }
        if (!isolated_instance) {
            const model::RectI pm = PrimaryMonitorPx();
            video_ctrl_.RestorePersisted(state_.video_wallpaper, mount_.NativeIconsHidden(),
                                         static_cast<uint32_t>(std::max(320, pm.w)),
                                         static_cast<uint32_t>(std::max(240, pm.h)),
                                         state_.settings.glass_live_rate);
            SyncSecondaryVideoMonitors();
        }
        // Start IPC and send Hello only after RestorePersisted() so video_ctrl_.IsVideoActive()
        // and video status reflect desktop_layout_state.json before any SettingsSync exchange.
        if (!pipe_name_.empty()) {
            pipe_.StartClient(
                pipe_name_,
                [this](ipc::Frame&& f) {
                    {
                        std::lock_guard<std::mutex> lk(ipc_mutex_);
                        ipc_inbox_.push_back(std::move(f));
                    }
                    if (HWND h = mount_.Hwnd()) PostMessageW(h, kMsgDrainIpc, 0, 0);
                },
                [hwnd = mount_.Hwnd()]() {
                    if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
                });
            std::string hello = BuildWatchedPathsPayload();
            if (!hello.empty() && hello.back() == '}') {
                hello.pop_back();
                hello += ",\"video_name\":" + ipc::JsonQuote(video_ctrl_.DisplayNameUtf8()) +
                         ",\"video_status\":" + ipc::JsonQuote(video_ctrl_.StatusSummaryUtf8()) + "}";
            }
            pipe_.Send(ipc::MessageType::Hello, ++next_req_id_, hello);
            items_paths_dirty_ = false;
        }
        renderer_.TrimDxgiMemory();
        _heapmin();

        MSG msg{};
        while (!taken_over_ && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (taken_over_) break;
            // Coalesce consecutive queued WM_MOUSEMOVE / VSync / live video glass messages in strict FIFO order
            // before invoking GPU Tick(), eliminating high-polling-rate mouse lag and double commits.
            int drained = 0;
            MSG peek{};
            while (!taken_over_ && drained < 16 && PeekMessageW(&peek, nullptr, 0, 0, PM_NOREMOVE)) {
                if (peek.message != WM_MOUSEMOVE &&
                    peek.message != kMsgAnimFrame &&
                    peek.message != kMsgVideoWallpaper &&
                    peek.message != kMsgLiveGlassFrame) {
                    break;
                }
                if (!PeekMessageW(&peek, nullptr, 0, 0, PM_REMOVE)) break;
                TranslateMessage(&peek);
                DispatchMessageW(&peek);
                ++drained;
            }
            if (taken_over_) break;
            renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
            video_ctrl_.SetGlassConsumers(renderer_.HasLiveGlassConsumers(), overlays_.NeedsLiveVideoFrame());
            SyncHoverGlassTimer();
        }

        StopVsyncClockThread();
#ifndef PULSE_DESKTOP_DRAG_TEST
        shell_hook_window_.Stop();
        dock_sys_monitor_.Stop();
        media_monitor_.Stop();
        device_use_monitor_.Stop();
        download_watch_.Stop();
#endif
        StopTimersAndHooksForExit();
        dock_handoff_.Reset();
        CloseEdgeDock();
        dock_genie_.Shutdown();
        dock_stack_.Close(/*animate=*/false);
        dock_preview_.Close();
        if (mount_.Hwnd()) {
            KillTimer(mount_.Hwnd(), kTimerDockAutoHide);
        }
        app_drawer_scanner_.Stop();
        if (active_ai_session_) {
            active_ai_session_->Cancel();
            active_ai_session_.reset();
        }
        video_ctrl_.Shutdown();
        live_watcher_.Stop();
        if (!model_saved_for_takeover_) {
            SaveModel();
        }
        if (quick_hotkey_registered_) UnregisterHotKey(mount_.Hwnd(), kHotkeyQuick);
        quick_access_.Close();
        rule_editor_.Close();
        watcher_.Stop();
        directory_refresh_.worker.Stop();
        CancelHoverPreview();
        pipe_.Stop();
        drop_mgr_.Detach();
        overlays_.Shutdown();
        renderer_.Shutdown();
        if (restore_on_exit_ && !isolated_instance) {
            SyncSystemDesktopWallpaper(model::WallpaperPreset::System, state_.settings.dark_mode, true);
        }
        // The taskbar comes back on every clean exit, restore_on_exit_ or not: the Dock is gone with this host.
        ReleaseTaskbarForDock();
        taskbar_control_allowed_ = false;
        mount_.Unmount(restore_on_exit_ && !isolated_instance);
        single_instance_.ReleaseActive();
        single_instance_.ReleaseTakeoverLock();
        if (parent_proc_) {
            CloseHandle(parent_proc_);
            parent_proc_ = nullptr;
        }
        return 0;
    }

private:
    // -----------------------------------------------------------------------
    // Windows taskbar while the Dock is on. The crash-safe record lives in desktop_takeover_record.h; this
    // host's --taskbar-guard process, the plugin and Pulse startup restore it if this host dies with it.
    // -----------------------------------------------------------------------
    static bool TaskbarControlAllowed() noexcept {
        wchar_t val[8]{};  // headless test runs never touch the real taskbar
        const DWORD len = GetEnvironmentVariableW(L"PULSE_DESKTOP_HEADLESS_TEST", val, ARRAYSIZE(val));
        return !(len > 0 && val[0] != L'0');
    }

    // enforce: also re-hide what Explorer brought back (a new secondary taskbar, a restarted Explorer).
    void SyncTaskbarForDock(bool enforce) {
#ifndef PULSE_DESKTOP_DRAG_TEST
        const bool want = taskbar_control_allowed_ && state_.settings.dock_enabled && state_.settings.dock_hide_taskbar;
        if (want && !taskbar_hidden_) {
            StartTaskbarGuard();
            if (!desktop_takeover::HideTaskbarForDock(GetCurrentProcessId())) return;  // no Explorer yet: next tick
            taskbar_hidden_ = true;
            g_taskbar_hidden_for_dock.store(true);
            InstallTaskbarShowHook();
            return;
        }
        if (!want) {
            if (taskbar_hidden_) ReleaseTaskbarForDock();
            return;
        }
        if (!enforce) return;
        HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD shell_pid = 0;
        if (tray) GetWindowThreadProcessId(tray, &shell_pid);
        if (shell_pid != 0 && shell_pid != taskbar_shell_pid_) {
            desktop_takeover::HideTaskbarForDock(GetCurrentProcessId());  // keeps the recorded original state
            InstallTaskbarShowHook();
        } else {
            desktop_takeover::HideTaskbarWindows();
        }
        StartTaskbarGuard();  // replaces a guard that is no longer running
#else
        (void)enforce;
#endif
    }

    void ReleaseTaskbarForDock() {
        g_taskbar_hidden_for_dock.store(false);
        if (taskbar_show_hook_) {
            UnhookWinEvent(taskbar_show_hook_);
            taskbar_show_hook_ = nullptr;
        }
        taskbar_shell_pid_ = 0;
        if (!taskbar_hidden_) return;
        taskbar_hidden_ = false;
        desktop_takeover::RestoreTaskbar();  // without Explorer the record stays for the guard / next start
        // Nothing left for the guard to give back (the guard's own test): it ends now, not when this host does.
        if (!desktop_takeover::TaskbarGuardShouldRestore(desktop_takeover::ReadTaskbarRecord(), GetCurrentProcessId())) {
            EndTaskbarGuard();
            taskbar_guard_launch_ms_ = 0;  // a Dock that takes the taskbar again gets a new guard at once
        }
    }

    static void EndTaskbarGuard() noexcept {
        if (HANDLE release = OpenEventW(EVENT_MODIFY_STATE, FALSE, TaskbarGuardReleaseName(GetCurrentProcessId()).c_str())) {
            SetEvent(release);
            CloseHandle(release);
        }
    }

    void InstallTaskbarShowHook() {
        if (taskbar_show_hook_) {
            UnhookWinEvent(taskbar_show_hook_);
            taskbar_show_hook_ = nullptr;
        }
        HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD shell_pid = 0;
        if (tray) GetWindowThreadProcessId(tray, &shell_pid);
        taskbar_shell_pid_ = shell_pid;
        if (shell_pid == 0) return;
        taskbar_show_hook_ = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, &OnTaskbarShowEvent,
                                             shell_pid, 0, WINEVENT_OUTOFCONTEXT);
    }

    // Non-blocking: a guard that is not (or no longer) running is launched again, at most every 5 s.
    void StartTaskbarGuard() {
        const DWORD self = GetCurrentProcessId();
        if (HANDLE running = OpenMutexW(SYNCHRONIZE, FALSE, TaskbarGuardMutexName(self).c_str())) {
            CloseHandle(running);
            return;
        }
        const uint64_t now = GetTickCount64();
        if (taskbar_guard_launch_ms_ != 0 && now - taskbar_guard_launch_ms_ < 5000) return;
        taskbar_guard_launch_ms_ = now;
        SpawnDetachedSelf(L"--taskbar-guard-launch " + std::to_wstring(self));
    }

    model::RectI PrimaryWorkAreaClient() const noexcept {
        const model::RectI surf = mount_.SurfaceBoundsDip();
        for (const auto& m : state_.monitors) {
            if (m.primary) {
                return model::RectI{
                    m.work_area.x - surf.x,
                    m.work_area.y - surf.y,
                    m.work_area.w,
                    m.work_area.h,
                };
            }
        }
        return model::RectI{0, 0, std::max(1280, surf.w), std::max(720, surf.h - 48)};
    }

    // ---- 程序坞显示在: which screen the Dock is on (live/dock_displays.h) ----
    // dock_displays_ are in physical pixels; these turn them into the desktop's client DIPs with the rounding
    // MonitorsInDip uses, so the primary screen comes out exactly as PrimaryWorkAreaClient().
    model::RectI ScreenPxToClientDipRect(const RECT& r) const noexcept {
        uint32_t dpi = 96;
        for (const auto& m : state_.monitors) {
            if (m.primary && m.dpi) dpi = m.dpi;
        }
        const float s = dpi / 96.0f;
        const model::RectI surf = mount_.SurfaceBoundsDip();
        return model::RectI{static_cast<int>(std::lround(r.left / s)) - surf.x, static_cast<int>(std::lround(r.top / s)) - surf.y,
                            static_cast<int>(std::lround((r.right - r.left) / s)),
                            static_cast<int>(std::lround((r.bottom - r.top) / s))};
    }

    // Explorer reports the space left for applications. The desktop surface
    // and both Dock layouts also need the part we reserved for the Flow Bar.
    std::vector<model::MonitorWorkArea> DesktopMonitors() const {
        auto monitors = mount::QueryMonitorWorkAreas();
        for (auto& m : monitors) {
            const RECT bounds{m.bounds.x, m.bounds.y, m.bounds.right(), m.bounds.bottom()};
            RECT work{m.work_area.x, m.work_area.y, m.work_area.right(), m.work_area.bottom()};
            flow_work_areas_.IncludeStrip(bounds, work);
            m.work_area.h = work.bottom - work.top;
        }
        return monitors;
    }

    // The screens again (start, a display change): a Dock on a screen that went away is on the primary for now
    // and goes back when that screen returns, as its id is still saved.
    void RefreshDockDisplays() {
        std::vector<live::MonitorRects> rects;
        for (const auto& m : DesktopMonitors()) {
            rects.push_back({m.device_name, RECT{m.bounds.x, m.bounds.y, m.bounds.right(), m.bounds.bottom()},
                             RECT{m.work_area.x, m.work_area.y, m.work_area.right(), m.work_area.bottom()}, m.primary});
        }
        std::vector<live::DockDisplay> next = live::DockDisplaysFor(rects);
        if (test_split_screen_) next = live::SplitForTest(next);
        bool same = next.size() == dock_displays_.size();
        for (size_t i = 0; same && i < next.size(); ++i) {
            same = next[i].id == dock_displays_[i].id && next[i].primary == dock_displays_[i].primary &&
                   EqualRect(&next[i].bounds, &dock_displays_[i].bounds) && EqualRect(&next[i].work, &dock_displays_[i].work);
        }
        dock_displays_ = std::move(next);
        dock_follow_ = {};
        if (test_fixed_pick_ > 0 && static_cast<size_t>(test_fixed_pick_) <= dock_displays_.size()) {
            state_.settings.dock_display_id = dock_displays_[static_cast<size_t>(test_fixed_pick_ - 1)].id;
            test_fixed_pick_ = 0;
        }
        if (!same) {
            screen_docks_.clear();   // rebuilt at the new places on the next tick
            SetDockWindowClock(kTimerScreenDock, false);
            if (edge_dock_.Window()) CloseEdgeDock();
        }
    }

    // The screen the desktop's Dock is on (index into dock_displays_), -1 when the screens are unknown.
    int DockDisplayIndex() const noexcept {
        if (dock_display_override_ >= 0 && static_cast<size_t>(dock_display_override_) < dock_displays_.size())
            return dock_display_override_;
        const uint8_t mode = state_.settings.dock_display_mode;
        return live::ResolveDockDisplay(dock_displays_, mode == live::kDockDisplayAll ? live::kDockDisplayPrimary : mode,
                                        state_.settings.dock_display_id, dock_follow_id_);
    }

    model::RectI DisplayWorkAreaClient(int idx) const noexcept {
        if (idx < 0 || static_cast<size_t>(idx) >= dock_displays_.size()) idx = DockDisplayIndex();
        if (idx < 0) return PrimaryWorkAreaClient();
        const auto& d = dock_displays_[static_cast<size_t>(idx)];
        if (d.primary && !test_split_screen_) return PrimaryWorkAreaClient();
        return ScreenPxToClientDipRect(d.work);
    }

    model::RectI DockWorkAreaClient() const noexcept { return DisplayWorkAreaClient(DockDisplayIndex()); }

    RECT DockWorkAreaScreen() const noexcept {
        const int idx = DockDisplayIndex();
        if (idx < 0 || (dock_displays_[static_cast<size_t>(idx)].primary && !test_split_screen_)) return PrimaryWorkAreaScreen();
        const model::RectI c = ScreenPxToClientDipRect(dock_displays_[static_cast<size_t>(idx)].work);
        const model::RectI surf = mount_.SurfaceBoundsDip();
        return RECT{c.x + surf.x, c.y + surf.y, c.x + surf.x + c.w, c.y + surf.y + c.h};
    }

    RECT DisplayPx(int idx) const noexcept {
        if (idx >= 0 && static_cast<size_t>(idx) < dock_displays_.size()) return dock_displays_[static_cast<size_t>(idx)].bounds;
        return DockMonitorPx();
    }
    RECT EdgeMonitorPx() const noexcept { return DisplayPx(edge_display_ >= 0 ? edge_display_ : DockDisplayIndex()); }

    // The screen whose edge calls the edge Dock up over a fullscreen app: any screen while it follows the pointer
    // or is on every screen, otherwise only its own.
    int EdgeDisplayFor(POINT cursor) const noexcept {
        const uint8_t mode = state_.settings.dock_display_mode;
        if (dock_displays_.size() > 1 && (mode == live::kDockDisplayFollow || mode == live::kDockDisplayAll)) {
            for (size_t i = 0; i < dock_displays_.size(); ++i) {
                if (PtInRect(&dock_displays_[i].bounds, cursor)) return static_cast<int>(i);
            }
        }
        return DockDisplayIndex();
    }

    // What settings shows: the chosen screen as its place in the list (1-based), 0 when it is not connected.
    pulse::desktop::DockPrefs CurrentDockPrefs() const {
        pulse::desktop::DockPrefs d = model::ExtractDockPrefs(state_.settings);
        const int i = live::FindDockDisplay(dock_displays_, state_.settings.dock_display_id);
        d.display_pick = static_cast<uint8_t>(i >= 0 ? std::min(i + 1, 9) : 0);
        return d;
    }

    // 固定到某块屏: the screen picked in settings, or (just switched to 固定 without picking one) the screen the
    // Dock is on now.
    void ApplyDockDisplayChoice(uint8_t pick, uint8_t prev_mode) {
        if (state_.settings.dock_display_mode != live::kDockDisplayFixed) return;
        if (pick > 0 && pick <= dock_displays_.size()) {
            state_.settings.dock_display_id = dock_displays_[pick - 1u].id;
            return;
        }
        if (prev_mode == live::kDockDisplayFixed && !state_.settings.dock_display_id.empty()) return;
        const int cur = live::ResolveDockDisplay(dock_displays_,
                                                 prev_mode == live::kDockDisplayAll ? live::kDockDisplayPrimary : prev_mode,
                                                 state_.settings.dock_display_id, dock_follow_id_);
        if (cur >= 0) state_.settings.dock_display_id = dock_displays_[static_cast<size_t>(cur)].id;
    }

    // Test instances only: PULSE_DESKTOP_TEST_SCREENS=split shows the one monitor as two side by side, and
    // PULSE_DESKTOP_TEST_DOCK_DISPLAY=follow|primary|all|fixed:N picks 程序坞显示在, to try the screens on one monitor.
    void ApplyDockDisplayTestEnv() {
        wchar_t v[64]{};
        if (GetEnvironmentVariableW(L"PULSE_DESKTOP_TEST_SCREENS", v, ARRAYSIZE(v)) && _wcsicmp(v, L"split") == 0)
            test_split_screen_ = true;
        v[0] = 0;
        if (GetEnvironmentVariableW(L"PULSE_DESKTOP_TEST_INJECTED_KEYS", v, ARRAYSIZE(v)) && v[0] == L'1') test_injected_keys_ = true;
        v[0] = 0;
        if (GetEnvironmentVariableW(L"PULSE_DESKTOP_TEST_DOCK_HIDE", v, ARRAYSIZE(v)) && v[0] >= L'0' && v[0] <= L'2')
            state_.settings.dock_hide_mode = static_cast<uint8_t>(v[0] - L'0');
        v[0] = 0;
        // PULSE_DESKTOP_TEST_DOCK_POS=0|1|2 (bottom / left / right): clear of the installed Dock's bar.
        if (GetEnvironmentVariableW(L"PULSE_DESKTOP_TEST_DOCK_POS", v, ARRAYSIZE(v)) && v[0] >= L'0' && v[0] <= L'2')
            state_.settings.dock_position = static_cast<uint8_t>(v[0] - L'0');
        v[0] = 0;
        if (!GetEnvironmentVariableW(L"PULSE_DESKTOP_TEST_DOCK_DISPLAY", v, ARRAYSIZE(v))) return;
        const std::wstring s = v;
        if (s == L"follow") state_.settings.dock_display_mode = live::kDockDisplayFollow;
        else if (s == L"primary") state_.settings.dock_display_mode = live::kDockDisplayPrimary;
        else if (s == L"all") state_.settings.dock_display_mode = live::kDockDisplayAll;
        else if (s.rfind(L"fixed:", 0) == 0) {
            state_.settings.dock_display_mode = live::kDockDisplayFixed;
            test_fixed_pick_ = std::clamp(_wtoi(s.c_str() + 6), 1, 9);
        }
    }

    // 跟随: resting the pointer on another screen's Dock edge for a moment calls the Dock over to that screen.
    // Never while a button is held (a drag, a window being moved) or a Dock popup is open.
    void TickDockFollow(POINT cursor) {
        if (state_.settings.dock_display_mode != live::kDockDisplayFollow || dock_displays_.size() < 2 ||
            !state_.settings.dock_enabled || state_.settings.active_scene == model::DesktopScene::Present ||
            (GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) ||
            (GetAsyncKeyState(VK_MBUTTON) & 0x8000) || interaction_.dock_bar_drag.active || dock_bar_resizing_ ||
            interaction_.side_drawer_open || overlays_.IsOpen() || dock_stack_.IsOpen() || dock_preview_.IsOpen()) {
            dock_follow_ = {};
            return;
        }
        const LONG margin = std::max(2, MulDiv(3, static_cast<int>(mount_.CurrentDpi()), 96));
        const int to = live::StepDockFollow(dock_displays_, DockDisplayIndex(), cursor, state_.settings.dock_position,
                                            margin, GetTickCount64(), live::kDockFollowDelayMs, dock_follow_);
        if (to < 0) return;
        dock_follow_id_ = dock_displays_[static_cast<size_t>(to)].id;
        DockScreenChanged();
    }

    // The desktop's Dock is on another screen now: hover state from the old place goes, the layout follows.
    void DockScreenChanged() {
        dock_bar_pointer_inside_ = false;
        dock_bar_hover_presence_ = 0.0f;
        dock_bar_target_x_ = -1.0f;
        dock_bar_smooth_x_ = -1.0f;
        dock_bar_hovered_idx_ = -1;
        interaction_.dock_bar_hovered = false;
        interaction_.dock_bar_tooltip_index = -1;
        interaction_.dock_bar_tooltip_alpha = 0.0f;
        dock_bar_should_hide_ = false;
        dock_bar_last_reveal_touch_ms_ = NowAnimMs();
        RecomputeLayout();
        renderer_.InvalidateAll();
        renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
        SyncDockNameTip();
    }

    // ---- The Windows key (live/win_key.h) ----
    // One hook while the Dock is on and it has a use: Win + 1..9 (the setting), or the reveal (auto/smart hide).
    void SyncWinKeyHook() {
        SyncFlowHotkeys();
        const bool on = state_.settings.dock_enabled && !host::IsHeadlessTestMode() && mount_.Hwnd() != nullptr;
        const bool numbers = on && state_.settings.dock_win_numbers;
        const bool alone = on && state_.settings.dock_hide_mode != 0;
        if (!numbers && !alone) {
            win_key_.reset();
            win_reveal_since_ = -1;
            return;
        }
        if (win_key_ && win_key_->Numbers() == numbers && win_key_->Alone() == alone) return;
        win_key_.reset();
        win_key_ = std::make_unique<live::WinKeyHook>(mount_.Hwnd(), kMsgWinKey, numbers, alone, test_injected_keys_);
    }

    // 流转栏: Alt + ` (and Alt + Shift + `) step through the windows of the app in front, as ⌘` does on a Mac.
    void SyncFlowHotkeys() {
        HWND h = mount_.Hwnd();
        const bool want = h && state_.settings.dock_enabled && state_.settings.dock_style == 1 &&
                          !host::IsHeadlessTestMode();
        if (want == flow_hotkeys_) return;
        if (want) {
            const bool a = RegisterHotKey(h, kHotkeyFlowNext, MOD_ALT | MOD_NOREPEAT, VK_OEM_3) != FALSE;
            const bool b = RegisterHotKey(h, kHotkeyFlowPrev, MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_OEM_3) != FALSE;
            flow_hotkeys_ = a || b;   // taken by another program: the next sync tries again
        } else {
            if (h) {
                UnregisterHotKey(h, kHotkeyFlowNext);
                UnregisterHotKey(h, kHotkeyFlowPrev);
            }
            flow_hotkeys_ = false;
        }
    }

    void CycleSameAppWindows(bool back) {
        if (!state_.settings.dock_enabled || session_locked_ || display_off_) return;
        const HWND fg = GetForegroundWindow();
        if (!fg) return;
        const HWND root = GetAncestor(fg, GA_ROOTOWNER);
        auto& dock = live_data_.dock;
        for (size_t i = 0; i < dock.items.size(); ++i) {
            const auto& it = dock.items[i];
            if (it.kind != render::DockBarItemKind::App || it.is_ghost) continue;
            const std::vector<HWND> wins = DockPreviewWindows(it);
            auto pos = std::find(wins.begin(), wins.end(), fg);
            if (pos == wins.end()) pos = std::find(wins.begin(), wins.end(), root);
            if (pos == wins.end()) continue;
            if (wins.size() < 2) return;
            const size_t n = wins.size(), k = static_cast<size_t>(pos - wins.begin());
            const HWND next = wins[back ? (k + n - 1) % n : (k + 1) % n];
            if (IsIconic(next)) RestoreWindowWithGenie(next, static_cast<int>(i));
            else ActivateWindowReliably(next);
            if (dock.flow_open_key == it.key) {
                for (auto& p : dock.flow_pills) p.focused = p.hwnd == next;
                InvalidateDockBar();
            }
            return;
        }
    }

    void OnWinKey(WPARAM wp) {
        if (!state_.settings.dock_enabled || session_locked_ || display_off_) return;
        if (wp == 0) BeginWinReveal();
        else if (wp <= 9) ActivateDockNumber(static_cast<int>(wp));
    }

    // Win + n: the Dock's n-th app (apps only, left to right) opens, comes to the front, or (already in front)
    // minimizes or shows its next window, as a click on its icon does.
    void ActivateDockNumber(int n) {
        std::vector<live::DockNumberItem> items;
        items.reserve(live_data_.dock.items.size());
        for (const auto& it : live_data_.dock.items) {
            items.push_back({it.kind == render::DockBarItemKind::App && it.key.rfind(L"special:", 0) != 0, it.is_ghost});
        }
        const int idx = live::DockItemForNumber(items.data(), items.size(), n);
        if (idx < 0) return;
        live::TapForegroundKey();
        const HWND fg = GetForegroundWindow();
        // The keys went to the app in front: share its input state so Windows lets the switch happen.
        const DWORD fg_thread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD me = GetCurrentThreadId();
        const bool attached = fg_thread && fg_thread != me && AttachThreadInput(me, fg_thread, TRUE);
        AllowSetForegroundWindow(ASFW_ANY);
        if (fg && fg != mount_.Hwnd()) last_external_fg_hwnd_ = fg;
        ActivateDockBarItem(static_cast<size_t>(idx), false, true, fg);
        if (attached) AttachThreadInput(me, fg_thread, FALSE);
    }

    bool WinRevealActive() const noexcept { return win_reveal_since_ >= 0; }

    // The Windows key alone (the Start menu opening): an auto-hidden Dock comes up with it, over the app in front
    // when that covers the desktop, and goes again once the Start menu closes.
    void BeginWinReveal() {
        if (state_.settings.dock_hide_mode == 0) return;
        const HWND fg = GetForegroundWindow();
        if (live::IsSystemStartMenuWindow(fg)) return;   // the Windows key closing the Start menu
        const double now = NowAnimMs();
        win_reveal_since_ = now;
        win_reveal_seen_start_ = false;
        win_reveal_fg_ = fg;
        win_reveal_covered_ = fg && video::IsWindowCoveringDesktop(fg, mount_.Hwnd(), overlays_.OverlayHwnd(), GetCurrentProcessId());
        EvaluateDockAutoHide(now);
        POINT cursor{};
        GetCursorPos(&cursor);
        UpdateEdgeDock(fg, cursor, now);
    }

    void TickWinReveal(double now) {
        if (!WinRevealActive()) return;
        const bool start = live::IsSystemStartMenuWindow(GetForegroundWindow());
        if (start) win_reveal_seen_start_ = true;
        if (start || (!win_reveal_seen_start_ && now - win_reveal_since_ < 1200.0)) return;
        win_reveal_since_ = -1;
        dock_bar_last_reveal_touch_ms_ = now;   // the usual grace before it hides again
        // The edge Dock stays while the pointer is on it and slides away as usual once it is not.
        if (edge_dock_.Window()) edge_dock_.Adopt(GetForegroundWindow(), state_.settings.dock_position, now);
        EvaluateDockAutoHide(now);
    }

    // The top of the desktop's own layer: the window holding the desktop icons' view, or the surface the desktop
    // is drawn on when that sits higher. A screen's Dock rests right above it.
    HWND DesktopLayerTop() const noexcept {
        const HWND surface = mount_.Hwnd() ? GetAncestor(mount_.Hwnd(), GA_ROOT) : nullptr;
        HWND icons = nullptr;
        if (const HWND progman = FindWindowW(L"Progman", nullptr);
            progman && FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr))
            icons = progman;
        for (HWND w = nullptr; !icons && (w = FindWindowExW(nullptr, w, L"WorkerW", nullptr)) != nullptr;) {
            if (FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr)) icons = w;
        }
        if (!surface) return icons;
        if (!icons || icons == surface) return surface;
        for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
            if (w == surface) return surface;
            if (w == icons) return icons;
        }
        return surface;
    }

    model::RectI TileDragWorkAreaClient(model::PointI point) const noexcept {
        const auto surface = mount_.SurfaceBoundsDip();
        for (const auto& monitor : state_.monitors) {
            const model::RectI bounds{monitor.bounds.x - surface.x, monitor.bounds.y - surface.y,
                                      monitor.bounds.w, monitor.bounds.h};
            if (bounds.contains(point.x, point.y))
                return {monitor.work_area.x - surface.x, monitor.work_area.y - surface.y,
                        monitor.work_area.w, monitor.work_area.h};
        }
        return PrimaryWorkAreaClient();
    }

    RECT PrimaryWorkAreaScreen() const noexcept {
        for (const auto& m : state_.monitors) {
            if (m.primary) {
                return RECT{m.work_area.x, m.work_area.y, m.work_area.right(), m.work_area.bottom()};
            }
        }
        RECT rc{0, 0, 1920, 1032};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0);
        return rc;
    }

    uint32_t EffectiveAccentArgb() const noexcept {
        if (state_.settings.auto_wallpaper_accent) {
            if (video_ctrl_.IsVideoActive() && (video_accent_argb_ & 0x00FFFFFFu) != 0) {
                return video_accent_argb_;
            }
            const uint32_t vib = renderer_.Backdrop().VibrantAccentArgb();
            if ((vib & 0x00FFFFFFu) != 0) return vib;
        }
        return (state_.settings.accent_argb & 0x00FFFFFFu) != 0
                   ? state_.settings.accent_argb
                   : interaction_.host_accent_argb;
    }

    void InitVideoWallpaperController() {
        video::VideoWallpaperControllerCallbacks vcb{};
        vcb.on_ui_state_changed = [this](const video::VideoWallpaperUiState& ui) {
            overlays_.SetBeautifyVideoState(ui, overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer);
            SyncSettingsToPlugin();
        };
        vcb.on_persisted_changed = [this](const video::VideoWallpaperPersistedState& persisted) {
            state_.video_wallpaper = persisted;
            SaveModel();
            SyncSettingsToPlugin();
        };
        vcb.on_accent_extracted = [this](uint32_t accent_argb) {
            video_accent_argb_ = accent_argb;
            if (state_.settings.auto_wallpaper_accent) {
                overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                renderer_.InvalidateAll();
            }
        };
        vcb.on_drawer_preview_frame = [this](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) {
            if (overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer) {
                overlays_.UpdateBeautifyVideoLiveFrame(bgra, w, h, stride);
            }
        };
        vcb.on_live_glass_updated = [this](bool force) {
            if (overlays_.IsOpen()) {
                overlays_.OnLiveVideoFrameArrived(force);
            }
        };
        vcb.on_video_active_changed = [this]() {
            RefreshLiveWallpaperState();
            SyncSecondaryVideoMonitors();
            renderer_.InvalidateAll();
            if (overlays_.IsOpen()) {
                overlays_.OnLiveVideoFrameArrived(true);
            }
        };
        video_ctrl_.SetExternalGlassIpcEnabled(true);
        video_ctrl_.Initialize(mount_.Hwnd(), kMsgVideoWallpaper, &renderer_, std::move(vcb));
    }

    void SyncSecondaryVideoMonitors() noexcept {
        const auto mons = mount::QueryMonitorWorkAreas();
        renderer_.SyncSecondaryVideoMonitors(mons, mount_.LayerHostHwnd());
    }

    void SetVideoWallpaperPath(const std::wstring& path) {
        if (path.empty()) {
            video_ctrl_.StopVideoWallpaper(true);
            return;
        }
        const model::RectI pm = PrimaryMonitorPx();
        video_ctrl_.SetVideoWallpaper(path, mount_.NativeIconsHidden(),
                                      static_cast<uint32_t>(std::max(320, pm.w)),
                                      static_cast<uint32_t>(std::max(240, pm.h)),
                                      state_.settings.glass_live_rate);
    }

    void PickAndSetVideoWallpaper() {
        const bool was_beautify = (overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer);
        if (was_beautify) overlays_.SetDeactivateSuppressed(true);
        const HWND owner = was_beautify ? overlays_.OverlayHwnd() : mount_.Hwnd();
        const std::wstring picked = video::VideoWallpaperController::PickVideoFileDialog(owner);
        if (was_beautify) overlays_.SetDeactivateSuppressed(false);
        if (!picked.empty()) {
            SetVideoWallpaperPath(picked);
            if (was_beautify) {
                overlays_.SetBeautifyTab(overlays::DesktopOverlayController::BeautifyTab::Wall, true);
            }
        }
    }

    std::unordered_set<uint8_t> ActiveWidgetKinds() const {
        std::unordered_set<uint8_t> out;
        for (const auto& t : state_.tiles) {
            out.insert(static_cast<uint8_t>(t.kind));
            for (const auto& m : t.stack) {
                out.insert(static_cast<uint8_t>(m.kind));
            }
        }
        return out;
    }

    void SyncOverlayInteractionFlags() noexcept {
        if (overlays_.IsOpen()) CancelHoverPreview();
        interaction_.side_drawer_open = overlays_.IsSideDrawerOpen();
        interaction_.banner_suppressed = (overlays_.ActiveKind() == overlays::OverlayKind::SearchPopup);
        // Live desktop uses a sparse 256x256 virtual surface; presets apply directly to Windows' desktop wallpaper
        // so unoccupied tiles remain 100% transparent without creating an opaque color block on the desktop.
        interaction_.force_opaque_wallpaper = false;
    }

    void RefreshLiveWallpaperState() noexcept {
        if (video_ctrl_.IsVideoActive() || state_.settings.wallpaper_preset != model::WallpaperPreset::System) {
            live_watcher_.Clear();
            renderer_.SetLiveWallpaperDecision({});
            return;
        }
        const auto fresh_hier = mount::ProbeDesktopHierarchy();
        const auto& hier = fresh_hier.progman ? fresh_hier : mount_.Hierarchy();
        const model::RectI sb = mount_.SurfaceBounds();
        live_watcher_.Refresh(hier, sb.w, sb.h, mount_.Hwnd(), /*allow_desktop_host_capture=*/true);
        renderer_.SetLiveWallpaperDecision(live_watcher_.Current());
    }

    void QueueAnimationFrame(HWND hwnd, bool deadline = false) noexcept {
        if (vsync_frame_pending_.exchange(true)) return;
        WPARAM source = deadline ? 1 : 0;
        LPARAM posted = 0;
#ifdef PULSE_DESKTOP_CLOCK_PROBE
        dock_bench_clock::Stamp(source, posted, NowAnimMs());
#endif
        if (!PostMessageW(hwnd, kMsgAnimFrame, source, posted)) vsync_frame_pending_.store(false);
    }

    void StartVsyncClockThread() {
        const HWND hwnd = mount_.Hwnd();
        if (!hwnd || vsync_wake_event_) return;
        vsync_stop_.store(false);
        vsync_active_.store(false);
        vsync_frame_pending_.store(false);
        vsync_wake_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!vsync_wake_event_) return;
        vsync_thread_ = std::thread([this, hwnd]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            while (!vsync_stop_.load()) {
                if (!vsync_active_.load()) {
                    WaitForSingleObject(vsync_wake_event_, INFINITE);
                    if (vsync_stop_.load()) break;
                }
#ifdef PULSE_DESKTOP_CLOCK_PROBE
                dock_bench_clock::wait_start = NowAnimMs();
#endif
                if (FAILED(DwmFlush())) Sleep(8);
                if (vsync_stop_.load() || !vsync_active_.load()) continue;
                if (IsWindow(hwnd)) QueueAnimationFrame(hwnd);
            }
        });
    }

    void StopVsyncClockThread() noexcept {
        dock_response_pending_ = false;
        vsync_active_.store(false);
        vsync_stop_.store(true);
        if (vsync_wake_event_) SetEvent(vsync_wake_event_);
        if (vsync_thread_.joinable()) vsync_thread_.join();
        if (vsync_wake_event_) {
            CloseHandle(vsync_wake_event_);
            vsync_wake_event_ = nullptr;
        }
        vsync_frame_pending_.store(false);
    }

    static inline std::atomic<HWND> g_dock_minimize_notify_hwnd{nullptr};
    static inline std::atomic<bool> g_fg_change_posted{false};

    static void CALLBACK OnDockWinMinimizeEvent(HWINEVENTHOOK, DWORD ev, HWND hwnd, LONG id_object,
                                                LONG id_child, DWORD, DWORD) noexcept {
        if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || !hwnd) return;
        if (ev != EVENT_SYSTEM_MINIMIZESTART && ev != EVENT_SYSTEM_MINIMIZEEND) return;
        HWND notify = g_dock_minimize_notify_hwnd.load();
        if (notify && IsWindow(notify)) {
            PostMessageW(notify, kMsgDockWinMinimize, (ev == EVENT_SYSTEM_MINIMIZESTART) ? 1u : 0u,
                         reinterpret_cast<LPARAM>(hwnd));
        }
    }

    static void CALLBACK OnSystemForegroundEvent(HWINEVENTHOOK, DWORD ev, HWND, LONG, LONG, DWORD, DWORD) noexcept {
        if (ev != EVENT_SYSTEM_FOREGROUND) return;
        HWND notify = g_dock_minimize_notify_hwnd.load();
        if (notify && IsWindow(notify) && !g_fg_change_posted.exchange(true, std::memory_order_acq_rel)) {
            if (!PostMessageW(notify, kMsgForegroundChanged, 0, 0)) {
                g_fg_change_posted.store(false, std::memory_order_release);
            }
        }
    }

    float TargetDockReveal() const noexcept {
        if (!state_.settings.dock_enabled || interaction_.side_drawer_open ||
            state_.settings.active_scene == model::DesktopScene::Present) {
            return 0.0f;
        }
        return dock_bar_should_hide_ ? 0.0f : 1.0f;
    }

    render::dock_motion::HoverTarget DockHoverTarget() const noexcept {
        auto target = render::dock_motion::Target(dock_bar_pointer_inside_, dock_bar_sys_hover_, dock_bar_reveal_,
                                                 dock_bar_target_x_, dock_bar_hovered_idx_, dock_preview_.IsOpen());
        if (live_data_.dock.flow_style) {
            target.tracking = false; // Exact hit, no fisheye cursor chase.
            target.presence = 0.f;
            if (target.tip >= 0 && state_.settings.dock_window_preview &&
                static_cast<size_t>(target.tip) < live_data_.dock.items.size() &&
                !live_data_.dock.items[static_cast<size_t>(target.tip)].windows.empty()) target.tip = -1;
        }
        return target;
    }

    int FlowHighlightTarget() const noexcept {
        return dock_bar_pointer_inside_ && !dock_bar_sys_hover_ && dock_bar_reveal_ > .7f &&
               !interaction_.dock_bar_drag.active ? dock_bar_hovered_idx_ : -1;
    }

    bool DockEffectsActive(double now_ms) const noexcept {
        const auto& dock = live_data_.dock;
        return interaction_.dock_bar_drag.active || dock.HasActiveBounce(now_ms) || dock.HasActivePoof(now_ms) ||
               dock.HasActiveBadgeDrag(now_ms) || dock.HasActiveSlotMotion(now_ms) || dock.HasActiveSysMotion() ||
               dock.HasActiveAttentionPulse(now_ms) || dock.HasActiveFlowMotion(now_ms);
    }

    bool HasActiveDockBarMotion(double now_ms) const noexcept {
        if (TargetDockReveal() != dock_bar_reveal_ || dock_genie_.IsActive()) return true;
        if (!state_.settings.dock_enabled || dock_bar_reveal_ == 0.f) return false;
        if (live_data_.dock.flow_style && live_data_.dock.flow_feedback.Pending(FlowHighlightTarget())) return true;
        return DockHoverTarget().Pending(dock_bar_smooth_x_, dock_bar_hover_presence_,
                                         interaction_.dock_bar_tooltip_alpha, interaction_.dock_bar_tooltip_index) ||
               dock_bar_finish_frame_ || DockEffectsActive(now_ms);
    }

    bool AppTileMotionPending(double now_ms) const noexcept {
        const auto& inter = interaction_;
        if (render::IsDockBounceActive(inter.dock_bounce_start_ms, now_ms) || !inter.dock_bounce_path.empty())
            return true;
        if (!dock_target_hover_)
            return inter.dock_hover_presence > 0.f || inter.dock_tooltip_alpha > 0.f || !inter.dock_anim_tile_id.empty();
        const bool tip = dock_target_hovered_idx_ >= 0;
        return inter.dock_hover_presence != 1.f || inter.dock_tooltip_alpha != (tip ? 1.f : 0.f) ||
               inter.dock_hovered_index != (tip ? dock_target_hovered_idx_ : -1) ||
               (!dock_target_tile_id_.empty() && (inter.dock_anim_tile_id != dock_target_tile_id_ ||
                inter.dock_cursor_y != dock_target_cursor_y_)) || inter.dock_smooth_cursor_x != dock_target_cursor_x_;
    }

    bool HasActiveDockMotion(double now_ms) const noexcept {
        return AppTileMotionPending(now_ms) || HasActiveDockBarMotion(now_ms);
    }

    void MigrateLegacyAppsTileToDock() {
        bool migrated = false;
        auto it = state_.tiles.begin();
        while (it != state_.tiles.end()) {
            if (it->kind == model::TileKind::Apps) {
                it = state_.tiles.erase(it);
                migrated = true;
            } else {
                if (!it->stack.empty()) {
                    const size_t before = it->stack.size();
                    it->stack.erase(std::remove_if(it->stack.begin(), it->stack.end(),
                                                   [](const model::TileStackEntry& m) { return m.kind == model::TileKind::Apps; }),
                                    it->stack.end());
                    if (it->stack.size() != before) {
                        migrated = true;
                        if (it->stack.size() <= 1) {
                            if (it->stack.size() == 1) {
                                it->kind = it->stack.front().kind;
                                it->title = it->stack.front().title;
                                it->target_path = it->stack.front().target_path;
                            }
                            it->stack.clear();
                            it->stack_index = 0;
                        } else {
                            it->stack_index = std::clamp(it->stack_index, 0, static_cast<int>(it->stack.size()) - 1);
                        }
                    }
                }
                ++it;
            }
        }
        for (auto& item : state_.items) {
            if (item.pinned_group_id == model::kAppsTileGroupId) {
                item.pinned_group_id.clear();
            }
            item.in_apps_tile = false;
        }
        if (migrated) {
            state_.settings.dock_enabled = true;
        }
    }

    enum class DockTipRefresh { Verify, Motion };

    bool widget_resources_attempted_ = false;
    void PrepareIdleWidgetResources() {
        if (widget_resources_attempted_ || !state_.settings.tiles_enabled || state_.tiles.empty() ||
            session_locked_ || display_off_ || overlays_.IsOpen() || interaction_.side_drawer_open ||
            state_.settings.active_scene == model::DesktopScene::Present || dock_bar_pointer_inside_ ||
            interaction_.dragging_items || pending_item_drag_ || pending_tile_idx_ || group_drag_session_.Pending() ||
            dragging_tile_idx_ || resizing_tile_idx_ || GetCapture() || renderer_.ActivitySuspended() ||
            !renderer_.Metrics().total_presents || renderer_.HasDirtyWork() || vsync_active_.load() ||
            !IsWindowVisible(mount_.Hwnd()) || (GetQueueStatus(QS_INPUT) >> 16)) return;
        LASTINPUTINFO last{sizeof(LASTINPUTINFO)};
        if (!GetLastInputInfo(&last) || GetTickCount() - last.dwTime < 1000) return;
        widget_resources_attempted_ = true;
        overlays_.PrepareWidgetResources(); // Normal show retries if setup failed.
    }

    void PrepareIdleDockTip() {
        // Reuse the low-priority Dock timer, after the first frame. Do not create
        // graphics resources or wake a timer just for the label.
        if (dock_tip_idle_attempted_ || dock_name_tip_.Hwnd() || !state_.settings.dock_enabled ||
            !interaction_.external_dock_name_tip || session_locked_ || display_off_ ||
            state_.settings.active_scene == model::DesktopScene::Present || interaction_.side_drawer_open ||
            dock_bar_pointer_inside_ || interaction_.dock_bar_drag.active || interaction_.dragging_items ||
            renderer_.ActivitySuspended() || !renderer_.Metrics().total_presents || renderer_.HasDirtyWork() ||
            vsync_active_.load() || live_data_.dock.items.empty() || !dock_name_tip_.CanPrepare() ||
            !IsWindowVisible(mount_.Hwnd())) return;
        dock_tip_idle_attempted_ = true;
        dock_name_tip_.EnsureWindow(); // Show retries on demand if creation fails.
    }

    void SyncDockNameTip(DockTipRefresh refresh = DockTipRefresh::Verify) {
        overlays::dock_trace::Scope tip_time(overlays::dock_trace::Stage::Tip);
        if (!interaction_.external_dock_name_tip) return;
        const HWND host = mount_.Hwnd();
        const bool modal = overlays_.IsOpen() && overlays_.ActiveKind() != overlays::OverlayKind::ToastCapsule &&
                           overlays_.ActiveKind() != overlays::OverlayKind::DockVolumeOsd;
        if (!host || !IsWindowVisible(host) || session_locked_ || display_off_ || renderer_.ActivitySuspended() ||
            !dock_bar_pointer_inside_ || TargetDockReveal() < 0.85f || dock_bar_reveal_ < 0.85f ||
            dock_preview_.IsOpen() || modal || dock_stack_.IsOpen() || dock_bar_pressed_idx_ >= 0 ||
            interaction_.dock_bar_drag.active || dock_bar_resizing_ || interaction_.dragging_items ||
            interaction_.drop_hint_visible) {
            dock_name_tip_.Hide();
            return;
        }

        D2D1_RECT_F anchor{};
        const std::wstring* title = nullptr;
        float alpha = 1.f;
        const auto& dock = live_data_.dock;
        if (interaction_.dock_sys_hovered_kind != render::DockSysSlotKind::None) {
            if (auto* slot = dock.FindSysSlot(interaction_.dock_sys_hovered_kind, interaction_.dock_sys_hovered_tray_idx)) {
                anchor = slot->rect;
                title = &slot->tooltip;
            }
        } else if (dock_bar_hovered_idx_ >= 0 && static_cast<size_t>(dock_bar_hovered_idx_) < dock.items.size()) {
            const auto& item = dock.items[static_cast<size_t>(dock_bar_hovered_idx_)];
            // Do not flash a name bubble just before a grouped thumbnail strip.
            if ((dock.flow_style || item.windows.size() > 1) && DockPreviewTargetIndex() == dock_bar_hovered_idx_) {
                dock_name_tip_.Hide();
                return;
            }
            if (!item.is_ghost && item.kind != render::DockBarItemKind::Divider) {
                const float half = item.draw_size * 0.5f;
                anchor = {item.draw_cx - half, item.draw_cy - half, item.draw_cx + half, item.draw_cy + half};
                title = &item.title;
                alpha = interaction_.dock_bar_tooltip_alpha;
            }
        }
        const bool prepare = alpha <= 0.01f && dock_response_pending_ && vsync_active_.load() &&
                             dock_name_tip_.CanPrepare();
        if (!title || title->empty() || (!prepare && alpha <= 0.01f)) { dock_name_tip_.Hide(); return; }

        const POINT tl = mount_.ClientDipToScreenPx({static_cast<LONG>(std::floor(anchor.left)),
                                                      static_cast<LONG>(std::floor(anchor.top))});
        const POINT br = mount_.ClientDipToScreenPx({static_cast<LONG>(std::ceil(anchor.right)),
                                                      static_cast<LONG>(std::ceil(anchor.bottom))});
        RECT icon{tl.x, tl.y, br.x, br.y};
        const UINT dpi = mount_.CurrentDpi();
        POINT pt{};
        if (!GetCursorPos(&pt)) { dock_name_tip_.Hide(); return; }

        // Only coalesce identical motion samples. Foreground changes and the visibility
        // timer must still catch a window covering an otherwise stationary pointer.
        if (refresh == DockTipRefresh::Motion && pt.x == dock_tip_point_.x && pt.y == dock_tip_point_.y &&
            dock_name_tip_.MatchesVisible(icon, dpi, dock.dock_position, *title, alpha)) return;
        HWND under = nullptr;
        {
            overlays::dock_trace::Scope hit_time(overlays::dock_trace::Stage::Hit);
            under = WindowFromPoint(pt);
        }
        if (under != host && (!under || !IsChild(host, under))) {
            dock_name_tip_.Hide();
            return;
        }
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        {
            overlays::dock_trace::Scope monitor_time(overlays::dock_trace::Stage::Monitor);
            if (!GetMonitorInfoW(MonitorFromRect(&icon, MONITOR_DEFAULTTONEAREST), &mi)) {
                dock_name_tip_.Hide();
                return;
            }
        }
        if (prepare) {
            dock_name_tip_.Prepare(host, kMsgDockTipReady, icon, mi.rcWork, dpi, dock.dock_position, *title);
            return;
        }
        if (dock_name_tip_.Show(icon, mi.rcWork, dpi, dock.dock_position, *title, alpha))
            dock_tip_point_ = pt;
    }

    void InvalidateDockBar(const model::RectI& extra = {}) noexcept {
        SyncDockNameTip();
        const model::RectI wa = DockWorkAreaClient();
        model::RectI dmg = live_data_.dock.DamageRect(wa);
        if (!extra.empty()) {
            if (dmg.empty()) {
                dmg = extra;
            } else {
                const int x0 = std::min(dmg.x, extra.x);
                const int y0 = std::min(dmg.y, extra.y);
                const int x1 = std::max(dmg.right(), extra.right());
                const int y1 = std::max(dmg.bottom(), extra.bottom());
                dmg = {x0, y0, x1 - x0, y1 - y0};
            }
        }
        if (!dmg.empty()) renderer_.InvalidateRect(dmg);
    }

    struct DockTrashAsyncState {
        std::atomic<bool> running{false};
        std::atomic<bool> again{false};
        std::atomic<int> cached{-1};
    };

    void RequestDockTrashRefreshAsync() {
        if (!dock_trash_state_) return;
        if (dock_trash_state_->running.exchange(true)) {
            dock_trash_state_->again.store(true);
            return;
        }
        HWND notify = mount_.Hwnd();
        auto shared = dock_trash_state_;
        std::thread([shared, notify] {
            const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool not_empty = false;
            do {
                shared->again.store(false);
                SHQUERYRBINFO q{sizeof(q)};
                not_empty = SUCCEEDED(SHQueryRecycleBinW(nullptr, &q)) && q.i64NumItems > 0;
            } while (shared->again.load());
            if (SUCCEEDED(ci)) CoUninitialize();
            shared->cached.store(not_empty ? 1 : 0);
            shared->running.store(false);
            if (notify && IsWindow(notify)) {
                PostMessageW(notify, kMsgDockTrashReady, not_empty ? 1u : 0u, 0);
            }
        }).detach();
    }

    void RefreshLiquidDockBar(bool invalidate_if_changed, bool request_trash_async = true) {
        if (!state_.settings.dock_enabled) return;
        // Avoid shuffling items mid-drag while the user is actively reordering the Dock.
        if (interaction_.dock_bar_drag.active) return;
        const model::RectI wa = DockWorkAreaClient();
        const model::RectI old_dmg = live_data_.dock.DamageRect(wa);
        const int trash_override = dock_trash_state_ ? dock_trash_state_->cached.load() : -1;
        const double now_ms = NowAnimMs();
        live_data_.dock.apps_stack_enabled = state_.settings.dock_apps_stack;
        const auto chat_badges = ChatBadgesNow();
        bool changed = live_data_.dock.RefreshSystemItems(
            state_.settings.dock_pinned_paths, GetCurrentProcessId(), trash_override, now_ms);
        changed |= ApplyChatBadges(chat_badges);   // WeChat's unread messages (ChatReader)
        changed |= ApplyDismissedBadges();          // badges pulled off into a poof
        if (request_trash_async) {
            RequestDockTrashRefreshAsync();
        }
        live_data_.dock.ComputeGeometry(wa, state_.settings, dock_bar_smooth_x_,
                                        dock_bar_hover_presence_, now_ms, nullptr, 0.016f, dock_bar_reveal_);
        if (live_data_.dock.HasActiveSlotMotion(now_ms) ||
            live_data_.dock.HasActiveFlowMotion(now_ms)) {
            StartAnimClock();
        }
        if (!shell_attention_.Empty() || !live_data_.dock.item_attention.empty()) {
            SyncDockAttention(); // an app's windows came, went or moved to another Dock icon
        }
        if (live_data_.media.active || !live_data_.dock.now_playing.item_key.empty()) {
            SyncDockNowPlaying(); // the player may have been pinned, launched or closed
        }
        if (!device_uses_.empty() || !live_data_.dock.mic_item_keys.empty() || !live_data_.dock.cam_item_keys.empty()) {
            live::ApplyDockCapabilityUse(live_data_.dock, device_uses_);
        }
        if (dock_bar_pressed_idx_ >= 0 && !dock_bar_pressed_key_.empty()) {
            dock_bar_pressed_idx_ = live_data_.dock.FindItemIndexByKey(dock_bar_pressed_key_);
            interaction_.dock_bar_pressed_index = dock_bar_pressed_idx_;
        }
        if (dock_bar_hovered_idx_ >= static_cast<int>(live_data_.dock.items.size())) dock_bar_hovered_idx_ = -1;
        if (interaction_.dock_bar_tooltip_index >= static_cast<int>(live_data_.dock.items.size())) {
            interaction_.dock_bar_tooltip_index = -1;
        }
        // A running window may first enter the model while the pointer is resting on a
        // pinned icon. Restart hit testing from its screen position, not an obsolete slot index.
        if (dock_bar_pointer_inside_ && mount_.Hwnd()) {
            POINT screen{};
            if (DockInputUnderPointer(screen)) {
                const POINT pt = mount_.ScreenPxToClientDip(screen);
                dock_bar_hovered_idx_ = live_data_.dock.HitTestItem(static_cast<float>(pt.x), static_cast<float>(pt.y));
                TickDockPreview(GetTickCount64());
            }
        }
        if (invalidate_if_changed && changed) {
            InvalidateDockBar(old_dmg);
        }
    }

    RECT DockSysSlotScreenRect(const render::DockSysSlotRect& slot) const noexcept {
        POINT tl{static_cast<LONG>(std::floor(slot.rect.left)), static_cast<LONG>(std::floor(slot.rect.top))};
        POINT br{static_cast<LONG>(std::ceil(slot.rect.right)), static_cast<LONG>(std::ceil(slot.rect.bottom))};
        mount_.ClientToScreenDip(&tl);
        mount_.ClientToScreenDip(&br);
        return RECT{tl.x, tl.y, br.x, br.y};
    }

    void OpenDockSystemPanelForSlot(const render::DockSysSlotRect& slot, bool right_click) {
        using SK = render::DockSysSlotKind;
        using PK = overlays::DockPanelKind;
        if (slot.kind == SK::None) return;

        if (slot.kind == SK::Focus) {
            SetDockFocusMode(!live_data_.dock.focus_mode);
            return;
        }

        // Left-clicking IME toggles 中/英 directly; right-click opens input method layout panel (design spec!)
        if (slot.kind == SK::Ime && !right_click) {
            if (live::ToggleImeChineseEnglish(last_external_fg_hwnd_)) {
                live_data_.dock.sys_snap.ime_chinese = !live_data_.dock.sys_snap.ime_chinese;
                live_data_.dock.sys_snap.ime_badge = live_data_.dock.sys_snap.ime_chinese ? L"中" : L"英";
                InvalidateDockBar();
                dock_sys_monitor_.RequestRefresh(false);
            }
            return;
        }

        // Left-clicking a pinned tray icon activates the app directly; right-click opens its Dock menu popover
        if (slot.kind == SK::PinnedTrayApp && !right_click) {
            if (slot.tray_index >= 0 &&
                static_cast<size_t>(slot.tray_index) < live_data_.dock.sys_snap.tray_apps.size()) {
                if (shell_attention_.ClearApp(live_data_.dock.sys_snap.tray_apps[static_cast<size_t>(slot.tray_index)])) {
                    SyncDockAttention();
                }
#ifdef PULSE_DESKTOP_DRAG_TEST
                test_dock_activations_.push_back(
                    L"tray:" + live_data_.dock.sys_snap.tray_apps[static_cast<size_t>(slot.tray_index)].key);
                return;
#endif
                POINT scr{};
                GetCursorPos(&scr);
                live::ActivateDockTrayApp(live_data_.dock.sys_snap.tray_apps[static_cast<size_t>(slot.tray_index)],
                                          false, scr);
            }
            return;
        }

        PK pk = PK::None;
        switch (slot.kind) {
        case SK::PinnedTrayApp: pk = PK::TrayAppMenu; break;
        case SK::TrayOverflow:  pk = PK::TrayOverflow; break;
        case SK::Ime:           pk = PK::Ime; break;
        case SK::Wifi:          pk = PK::Wifi; break;
        case SK::Volume:        pk = PK::Volume; break;
        case SK::Bluetooth:     pk = PK::Bluetooth; break;
        case SK::Battery:       pk = PK::Battery; break;
        case SK::Clock:         pk = PK::Clock; break;
        case SK::Power:         pk = PK::Power; break;
        default: break;
        }
        if (pk == PK::None) return;

        // Clicking the same active slot toggles the panel closed cleanly.
        if (overlays_.ActiveKind() == overlays::OverlayKind::DockSystemPanel &&
            overlays_.ActiveDockPanelKind() == pk &&
            (pk != PK::TrayAppMenu || overlays_.ActiveDockPanelTrayIndex() == slot.tray_index)) {
            overlays_.Dismiss();
            interaction_.dock_sys_open_kind = SK::None;
            interaction_.dock_sys_open_tray_idx = -1;
            InvalidateDockBar();
            return;
        }

        // The volume panel's 应用 rows: read now, so it opens at its full size, then each second while open.
        if (pk == PK::Volume) live_data_.dock.sys_snap.audio_apps = live::ListAudioApps(live::kDockAudioAppRows);
        dock_sys_monitor_.SetAudioAppsWanted(pk == PK::Volume);
        dock_sys_monitor_.RequestRefresh(true);
        const RECT wa_dip = DockWorkAreaScreen();
        const RECT anchor = DockSysSlotScreenRect(slot);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.SetBeautifySettings(state_.settings);
        // Dock popups use DrawMenuMaterial (theme-locked frost + body veil across LiquidGlass,
        // Acrylic, Mica, MicaAlt, and Solid), so foreground ink tracks state_.settings.dark_mode directly.
        overlays_.SetDockPanelLightInk(state_.settings.dark_mode);
        if (pk == PK::Clock) PushDockNotices();
        if (overlays_.OpenDockSystemPanel(wa_dip, anchor, state_.settings.dock_position, pk,
                                          live_data_.dock.sys_snap, slot.tray_index,
                                          state_.settings.widgets.week_start,
                                          state_.settings.widgets.battery_low_pct,
                                          state_.todos)) {
            interaction_.dock_sys_open_kind = slot.kind;
            interaction_.dock_sys_open_tray_idx = slot.tray_index;
            SyncOverlayInteractionFlags();
            InvalidateDockBar();
        }
    }

    // QQ / 微信 and other apps flash their window on a new message (FlashWindowEx). Windows reports that
    // as HSHELL_FLASH to shell-hook windows even while the taskbar is hidden; the app's Dock icon gets a
    // ring and one bounce, its .dk-sys tray icon a red dot, until the app is opened.
    void StartShellAttention() {
        shell_hook_window_.Start([this](UINT code, HWND hwnd) { OnShellAttentionHook(code, hwnd); });
    }

    void OnShellAttentionHook(UINT code, HWND hwnd) {
        DWORD pid = 0;
        std::wstring exe;
        if (code == live::kShellHookFlash) live::ResolveWindowProcess(hwnd, pid, exe);
        if (shell_attention_.OnShellHook(code, hwnd, GetTickCount64(), pid, exe)) SyncDockAttention();
    }

    // The app behind a window, as the Dock names it: its Dock icon's title, else its tray icon's, else the
    // executable's name. No file is read on the UI thread.
    std::wstring NoticeAppName(HWND hwnd, const std::wstring& exe) const {
        for (const auto& it : live_data_.dock.items)
            if (!it.title.empty() && std::find(it.windows.begin(), it.windows.end(), hwnd) != it.windows.end()) return it.title;
        const std::wstring key = live::AttentionLog::KeyOf(exe);
        for (const auto& it : live_data_.dock.items)
            if (!it.title.empty() && !it.launch_path.empty() && live::AttentionLog::KeyOf(it.launch_path) == key) return it.title;
        for (const auto& t : live_data_.dock.sys_snap.tray_apps) {
            if (t.title.empty() || live::AttentionLog::KeyOf(t.exe_path) != key) continue;
            const size_t cut = t.title.find_first_of(L":：\r\n(（");   // "QQ: 昵称(1234)" -> "QQ"
            return cut == std::wstring::npos ? t.title : t.title.substr(0, cut);
        }
        std::wstring stem = std::filesystem::path(exe).stem().wstring();
        return stem.empty() ? exe : stem;
    }

    // 通知: every window asking right now, with its app and title; a window that newly asks is a new row.
    void FeedAttentionLog() {
        std::vector<live::AttentionRequest> asking;
        for (const auto& e : shell_attention_.Entries()) {
            if (!e.hwnd || !IsWindow(e.hwnd)) continue;
            if (IsWeChatProgram(e.exe_path)) chat_reader_.WakeWeChat();   // a new message: its chat list says which
            wchar_t title[256]{};
            GetWindowTextW(e.hwnd, title, ARRAYSIZE(title));   // a top-level window's caption: no message sent
            asking.push_back({e.hwnd, e.exe_path, NoticeAppName(e.hwnd, e.exe_path), title});
        }
        if (attention_log_.Sync(asking, NowUnixMs())) PushDockNotices();
    }

    // The program behind a toast's sender, for its row's icon and to share the row of its window requests: a Dock
    // icon with that AppUserModelID (its own, its shortcut's, or the one Windows derives from its path), else one
    // or a tray icon of that name, else an id that is itself a program path. Remembered per id.
    std::wstring ToastSenderExe(const live::ToastNotice& t) {
        const std::wstring id = live::AttentionLog::KeyOf(t.app_id);
        if (!id.empty())
            if (const auto hit = toast_sender_cache_.find(id); hit != toast_sender_cache_.end()) return hit->second;
        const auto program = [](std::wstring path) -> std::wstring {
            // "{known folder id}\rest" (what Windows makes of a program run from the Start menu) -> a full path
            if (path.size() > 39 && path[0] == L'{' && path[37] == L'}' && path[38] == L'\\') {
                KNOWNFOLDERID folder{};
                PWSTR base = nullptr;
                if (SUCCEEDED(CLSIDFromString(path.substr(0, 38).c_str(), &folder)) &&
                    SUCCEEDED(SHGetKnownFolderPath(folder, KF_FLAG_DONT_VERIFY, nullptr, &base)) && base)
                    path = std::wstring(base) + path.substr(38);
                CoTaskMemFree(base);
            }
            if (path.size() < 3 || path[1] != L':' || live::IsRemotePath(path)) return {};
            std::wstring p = live::ResolveShortcutProgram(path);
            return (p.size() > 4 && _wcsicmp(p.c_str() + p.size() - 4, L".exe") == 0) ? p : std::wstring{};
        };
        std::wstring exe;
        for (int pass = 0; pass < 3 && exe.empty(); ++pass) {
            for (const auto& it : live_data_.dock.items) {
                if (it.kind != render::DockBarItemKind::App) continue;
                bool match = false;
                if (pass == 0) match = !id.empty() && live::AttentionLog::KeyOf(it.aumid) == id;
                else if (pass == 1) match = !id.empty() && it.aumid.empty() &&
                                            live::AttentionLog::KeyOf(live::ResolveJumpAppId(L"", it.launch_path, nullptr)) == id;
                else match = !t.app.empty() && it.title == t.app;
                if (match && !(exe = program(it.launch_path)).empty()) break;
            }
        }
        if (exe.empty() && !t.app.empty()) {
            for (const auto& tr : live_data_.dock.sys_snap.tray_apps) {
                const size_t cut = tr.title.find_first_of(L":：\r\n(（");
                if (!tr.exe_path.empty() && (cut == std::wstring::npos ? tr.title : tr.title.substr(0, cut)) == t.app) {
                    exe = tr.exe_path;
                    break;
                }
            }
        }
        if (exe.empty()) exe = program(t.app_id);
        if (!id.empty() && !exe.empty() && toast_sender_cache_.size() < 256) toast_sender_cache_[id] = exe;
        return exe;
    }

    static bool IsWeChatProgram(const std::wstring& path) {
        const std::wstring name = std::filesystem::path(path).filename().wstring();
        return _wcsicmp(name.c_str(), L"Weixin.exe") == 0 || _wcsicmp(name.c_str(), L"WeChat.exe") == 0;
    }

    // A Dock icon that is WeChat (its shortcut's or program's file name), remembered per icon.
    bool IsWeChatDockItem(const render::DockBarItem& it) {
        if (it.kind != render::DockBarItemKind::App) return false;
        if (const auto hit = chat_badge_items_.find(it.key); hit != chat_badge_items_.end()) return hit->second;
        bool yes = IsWeChatProgram(it.launch_path);
        if (!yes && it.launch_path.size() > 4 && _wcsicmp(it.launch_path.c_str() + it.launch_path.size() - 4, L".lnk") == 0 &&
            !live::IsRemotePath(it.launch_path))
            yes = IsWeChatProgram(live::ResolveShortcutProgram(it.launch_path));
        for (HWND w : it.windows) {
            if (yes) break;
            DWORD pid = 0;
            std::wstring exe;
            yes = live::ResolveWindowProcess(w, pid, exe) && IsWeChatProgram(exe);
        }
        if (chat_badge_items_.size() > 256) chat_badge_items_.clear();
        chat_badge_items_[it.key] = yes;
        return yes;
    }

    // WeChat's icon shows its unread messages in chats that alert (its window title carries no count).
    bool ApplyChatBadges(const std::vector<std::pair<std::wstring, int>>& before) {
        bool changed = false;
        for (auto& it : live_data_.dock.items) {
            if (!IsWeChatDockItem(it)) continue;
            if (wechat_badge_ > it.badge_count) it.badge_count = wechat_badge_;
            const auto was = std::find_if(before.begin(), before.end(), [&](const auto& b) { return b.first == it.key; });
            if (was == before.end() || was->second != it.badge_count) changed = true;
        }
        return changed;
    }

    // A badge pulled off its icon stays gone while the count is what it was then (or less); a rise brings it back,
    // and once the count is gone the next one is news again.
    bool ApplyDismissedBadges() {
        if (badge_dismissed_.empty()) return false;
        bool changed = false;
        for (auto d = badge_dismissed_.begin(); d != badge_dismissed_.end();) {
            const int idx = live_data_.dock.FindItemIndexByKey(d->first);
            if (idx < 0) {   // the app closed
                d = badge_dismissed_.erase(d);
                continue;
            }
            auto& it = live_data_.dock.items[static_cast<size_t>(idx)];
            if (it.badge_count <= 0 || it.badge_count > d->second) {
                d = badge_dismissed_.erase(d);
                continue;
            }
            it.badge_count = 0;
            changed = true;
            ++d;
        }
        return changed;
    }

    // The red count badge held on a Dock icon: pressed, it is a click on the icon unless pulled.
    bool BeginDockBadgePress(int x, int y) {
        auto& dock = live_data_.dock;
        for (size_t i = 0; i < dock.items.size(); ++i) {
            D2D1_RECT_F r{};
            float d = 0.0f;
            if (!dock.BadgePillRect(static_cast<int>(i), &r, &d)) continue;
            if (static_cast<float>(x) < r.left - 3.0f || static_cast<float>(x) > r.right + 3.0f ||
                static_cast<float>(y) < r.top - 3.0f || static_cast<float>(y) > r.bottom + 3.0f)
                continue;
            dock.badge_drag = {};
            dock.badge_drag.key = dock.items[i].key;
            dock.badge_drag.count = dock.items[i].badge_count;
            dock.badge_drag.d = d;
            dock.badge_drag.origin_x = dock.badge_drag.x = dock.badge_drag.release_x = (r.left + r.right) * 0.5f;
            dock.badge_drag.origin_y = dock.badge_drag.y = dock.badge_drag.release_y = (r.top + r.bottom) * 0.5f;
            dock_badge_press_ = true;
            dock_badge_press_pt_ = {x, y};
            return true;
        }
        return false;
    }

    // Pulling it: the pill follows the pointer, clinging by a neck until pulled past about an icon's length.
    bool UpdateDockBadgeDrag(int x, int y) {
        auto& bd = live_data_.dock.badge_drag;
        if (!dock_badge_press_ || bd.key.empty()) return false;
        if (!bd.active) {
            if (std::abs(x - dock_badge_press_pt_.x) + std::abs(y - dock_badge_press_pt_.y) < 6) return false;
            bd.active = true;
            dock_bar_pressed_idx_ = -1;   // no longer a click, nor the icon's drag
            interaction_.dock_bar_pressed_index = -1;
            interaction_.dock_bar_tooltip_alpha = 0.0f;
            interaction_.dock_bar_tooltip_index = -1;
        }
        const model::RectI wa = DockWorkAreaClient();
        const model::RectI before = live_data_.dock.DamageRect(wa);
        bd.x = bd.origin_x + static_cast<float>(x - dock_badge_press_pt_.x);
        bd.y = bd.origin_y + static_cast<float>(y - dock_badge_press_pt_.y);
        const float dist = std::hypot(bd.x - bd.origin_x, bd.y - bd.origin_y);
        if (dist > live_data_.dock.effective_base_icon * 1.15f) bd.torn = true;
        StartAnimClock();
        InvalidateDockBar(before);
        InvalidateDockBar(live_data_.dock.DamageRect(wa));
        renderer_.InvalidateAll();   // the pill can be anywhere on the desktop, like a dragged icon
        return true;
    }

    // Let go: torn off and away from the icon, it goes up in a poof; otherwise it springs back.
    bool EndDockBadgeDrag() {
        auto& bd = live_data_.dock.badge_drag;
        const bool was_drag = bd.active;
        dock_badge_press_ = false;
        if (!was_drag) {
            bd = {};
            return false;
        }
        const model::RectI wa = DockWorkAreaClient();
        const model::RectI before = live_data_.dock.DamageRect(wa);
        const double now = NowAnimMs();
        const float dist = std::hypot(bd.x - bd.origin_x, bd.y - bd.origin_y);
        if (bd.torn && dist > live_data_.dock.effective_base_icon * 0.7f) {
            badge_dismissed_[bd.key] = bd.count;
            live_data_.dock.TriggerPoof(bd.x, bd.y, now);
            interaction_.dock_now_ms = now;
            const int idx = live_data_.dock.FindItemIndexByKey(bd.key);
            if (idx >= 0) live_data_.dock.items[static_cast<size_t>(idx)].badge_count = 0;
            bd = {};
        } else {
            bd.active = false;
            bd.release_ms = now;
            bd.release_x = bd.x;
            bd.release_y = bd.y;
        }
        StartAnimClock();
        InvalidateDockBar(before);
        InvalidateDockBar(live_data_.dock.DamageRect(wa));
        renderer_.InvalidateAll();
        return true;
    }

    // Capture taken away mid-pull: the badge springs back.
    void CancelDockBadgeDrag() {
        auto& bd = live_data_.dock.badge_drag;
        dock_badge_press_ = false;
        if (!bd.active) {
            bd = {};
            return;
        }
        bd.active = false;
        bd.torn = false;
        bd.release_ms = NowAnimMs();
        bd.release_x = bd.x;
        bd.release_y = bd.y;
        StartAnimClock();
        renderer_.InvalidateAll();
    }

    std::vector<std::pair<std::wstring, int>> ChatBadgesNow() {
        std::vector<std::pair<std::wstring, int>> out;
        for (const auto& it : live_data_.dock.items)
            if (IsWeChatDockItem(it)) out.emplace_back(it.key, it.badge_count);
        return out;
    }

    // ChatReader: WeChat's chats as rows of their own (one per chat with unread messages), Feishu's popups as
    // rows like a notification's.
    void OnChatsReady() {
        live::ChatBatch b = chat_reader_.TakeBatch();
        const int64_t now = NowUnixMs();
        bool changed = false;
        if (b.wechat_read) {
            const int badge_before = wechat_badge_;
            if (!b.wechat_rows.empty() && !b.wechat_exe.empty()) {
                if (!wechat_exe_.empty() && live::AttentionLog::KeyOf(wechat_exe_) != live::AttentionLog::KeyOf(b.wechat_exe))
                    attention_log_.SetChatsCover(wechat_exe_, false);
                wechat_exe_ = b.wechat_exe;
                changed |= attention_log_.SetChatsCover(wechat_exe_, true);
                std::vector<live::ChatUnread> chats;
                chats.reserve(b.wechat_rows.size());
                for (const auto& r : b.wechat_rows) chats.push_back({r.chat, r.summary, r.unread, live::ChatAlerts(r)});
                changed |= attention_log_.SyncChats(L"wechat", NoticeAppName(nullptr, wechat_exe_), wechat_exe_, chats, now);
                wechat_badge_ = live::AlertingUnread(b.wechat_rows);
            } else {   // WeChat ended: its requests are rows again, its icon has no count
                if (!wechat_exe_.empty()) attention_log_.SetChatsCover(wechat_exe_, false);
                wechat_exe_.clear();
                wechat_badge_ = 0;
            }
            if (wechat_badge_ != badge_before) RefreshLiquidDockBar(true, false);
        }
        for (const auto& p : b.feishu_popups) {
            live::ToastRequest r;
            r.exe_path = b.feishu_exe;
            r.app = NoticeAppName(nullptr, b.feishu_exe);
            r.detail = live::ToastDetail(r.app, p.sender, p.message);
            changed |= attention_log_.AddToast(r, now);
        }
        if (changed) PushDockNotices();
    }

    // Windows notifications (ToastListener): each one is its app's 通知 row with what it said.
    void OnToastsReady() {
        overlays_.SetDockNoticeAccess(toast_listener_.Access() == live::ToastAccess::Denied);
        bool changed = false;
        for (const live::ToastNotice& t : toast_listener_.TakeNew()) {
            live::ToastRequest r;
            r.exe_path = ToastSenderExe(t);
            r.app = t.app;
            if (!r.exe_path.empty()) {
                // The Dock's name for it when it has one (its window requests use the same), else the toast's.
                const std::wstring dock_name = NoticeAppName(nullptr, r.exe_path);
                if (r.app.empty() || dock_name != std::filesystem::path(r.exe_path).stem().wstring()) r.app = dock_name;
            }
            r.app_id = t.app_id;
            r.detail = live::ToastDetail(r.app, t.title, t.body);
            changed |= attention_log_.AddToast(r, NowUnixMs());
        }
        if (changed) PushDockNotices();
    }

    void PushDockNotices() {
        attention_log_.Prune(NowUnixMs());
        overlays_.SetDockNotices(attention_log_.Items(), live_data_.dock.focus_mode);
    }

    // The user is looking at that app now: its rows are read.
    void MarkForegroundNoticeRead(HWND fg) {
        if (!fg || attention_log_.Items().empty()) return;
        DWORD pid = 0;
        std::wstring exe;
        if (live::ResolveWindowProcess(fg, pid, exe) && attention_log_.MarkRead(exe)) PushDockNotices();
    }

    // 专注模式: marks stay but turn into still grey dots; when it ends the user hears who asked.
    void SetDockFocusMode(bool on) {
        auto& dock = live_data_.dock;
        if (dock.focus_mode == on) return;
        dock.focus_mode = on;
        if (on) {
            focus_log_.Begin(dock);
            ShowInfoToast(L"专注模式已开启：提醒会安静地收起来");
        } else {
            ShowInfoToast(focus_log_.Summary());
        }
        RecomputeDockSysLayout(); // the slot's tint and tooltip follow
        StartAnimClock();
        InvalidateDockBar();
        PushDockNotices();   // the 日历 panel's 专注模式 switch
    }

    void SyncDockAttention() {
        FeedAttentionLog();   // after every change of the tracker, so a window that asks again counts again
        auto& dock = live_data_.dock;
        if (!live::ResolveDockAttention(shell_attention_, dock, NowAnimMs())) return;
        if (dock.focus_mode) focus_log_.Note(dock);
        const bool any = !dock.item_attention.empty() || !dock.sys_attention.empty();
        if (mount_.Hwnd()) {
            if (any) {
                SetTimer(mount_.Hwnd(), kTimerDockAttention, 500, nullptr);
            } else {
                KillTimer(mount_.Hwnd(), kTimerDockAttention);
            }
        }
        StartAnimClock(); // the new marks breathe (and a Dock icon bounces) for a few seconds
        InvalidateDockBar();
        std::vector<std::wstring> tray_keys;
        for (const auto& m : dock.sys_attention) tray_keys.push_back(m.key);
        overlays_.SetDockPanelAttention(std::move(tray_keys));
    }

    // The media session feeds both the 正在播放 widget and the Dock (the player's icon shows the cover).
    bool WantMediaSessions() const {
        return state_.settings.dock_enabled || model::BoardHasKind(state_.tiles, model::TileKind::MediaPlayer);
    }

    // Puts what plays now on the player's Dock icon (cover, progress ring, still equaliser mark).
    void SyncDockNowPlaying() {
        auto& dock = live_data_.dock;
        const bool changed = live::ApplyDockNowPlaying(dock, live_data_.media, state_.settings.dock_enabled,
                                                       NowAnimMs(), GetTickCount64());
        if (mount_.Hwnd()) {
            if (live::DockNowPlayingNeedsTicks(dock)) {
                SetTimer(mount_.Hwnd(), kTimerDockNowPlaying, 1000, nullptr);
            } else {
                KillTimer(mount_.Hwnd(), kTimerDockNowPlaying);
            }
        }
        if (changed) InvalidateDockBar();
    }

    // The wheel on the player of what plays now: that app's own volume, 5% a notch (touchpads add up
    // partial notches), shown in the Dock volume pill above its icon. False when the icon is not the
    // player or the app has no audio session, so the wheel keeps stepping through its windows.
    bool StepNowPlayingVolume(size_t idx, int wheel_delta) {
        auto& dock = live_data_.dock;
        if (idx >= dock.items.size() || !dock.IsNowPlayingItem(dock.items[idx])) return false;
        const uint64_t now = GetTickCount64();
        if (now - dock_media_wheel_tick_ > 400) dock_media_wheel_accum_ = 0;
        dock_media_wheel_tick_ = now;
        dock_media_wheel_accum_ += wheel_delta;
        const int notches = dock_media_wheel_accum_ / WHEEL_DELTA;
        dock_media_wheel_accum_ -= notches * WHEEL_DELTA;
        const auto& it = dock.items[idx];
        std::vector<DWORD> pids;
        for (HWND w : it.windows) {
            DWORD pid = 0;
            if (w && GetWindowThreadProcessId(w, &pid) && pid) pids.push_back(pid);
        }
        const std::wstring& lp = it.launch_path;
        const bool lp_is_exe = lp.size() > 4 && _wcsicmp(lp.c_str() + lp.size() - 4, L".exe") == 0;
#ifdef PULSE_DESKTOP_DRAG_TEST
        test_dock_activations_.push_back(L"media:volume:" + std::to_wstring(notches * 5));
        if (!test_real_dock_app_) return true; // never change the tester's own volume
#endif
        const live::AppVolumeResult r = live::StepAppVolume(pids, lp_is_exe ? lp : std::wstring(), notches * 5);
        if (!r.found) return false;
        if (notches != 0) {
            const float half = it.draw_size * 0.5f;
            POINT tl{static_cast<LONG>(std::floor(it.draw_cx - half)), static_cast<LONG>(std::floor(it.draw_cy - half))};
            POINT br{static_cast<LONG>(std::ceil(it.draw_cx + half)), static_cast<LONG>(std::ceil(it.draw_cy + half))};
            mount_.ClientToScreenDip(&tl);
            mount_.ClientToScreenDip(&br);
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.SetBeautifySettings(state_.settings);
            overlays_.SetDockPanelLightInk(state_.settings.dark_mode);
            overlays_.ShowDockVolumeOsd(DockWorkAreaScreen(), RECT{tl.x, tl.y, br.x, br.y},
                                        state_.settings.dock_position, r.pct, r.muted, 1200);
        }
        return true;
    }

    // Which audio sessions are a Dock app's (live/app_volume.h): its windows' processes and programs, its
    // package, and with no window the program its shortcut starts. Pulse's own sounds are never an app's.
    live::AudioAppMatch DockAudioMatch(const render::DockBarItem& it) const {
        live::AudioAppMatch m;
        for (HWND wh : it.windows) {
            DWORD pid = 0;
            std::wstring exe;
            if (!wh || !IsWindow(wh) || !live::ResolveWindowProcess(wh, pid, exe) || pid == GetCurrentProcessId()) continue;
            m.pids.push_back(pid);
            if (!exe.empty() && !live::IsSharedHostProgram(exe)) m.exe_paths.push_back(std::move(exe));
        }
        m.aumid = it.aumid;
        if (m.pids.empty() && !it.launch_path.empty() && !live::IsRemotePath(it.launch_path)) {
            std::wstring program = live::ResolveShortcutProgram(it.launch_path);
            if (program.size() > 4 && _wcsicmp(program.c_str() + program.size() - 4, L".exe") == 0 &&
                !live::IsRemotePath(program) && !live::IsSharedHostProgram(program)) {
                m.exe_paths.push_back(std::move(program));
            }
        }
        return m;
    }

    // The Dock volume pill above an app's icon.
    void ShowDockAppVolumeOsd(const render::DockBarItem& it, int pct, bool muted) {
        const float half = it.draw_size * 0.5f;
        POINT tl{static_cast<LONG>(std::floor(it.draw_cx - half)), static_cast<LONG>(std::floor(it.draw_cy - half))};
        POINT br{static_cast<LONG>(std::ceil(it.draw_cx + half)), static_cast<LONG>(std::ceil(it.draw_cy + half))};
        mount_.ClientToScreenDip(&tl);
        mount_.ClientToScreenDip(&br);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.SetBeautifySettings(state_.settings);
        overlays_.SetDockPanelLightInk(state_.settings.dark_mode);
        overlays_.ShowDockVolumeOsd(DockWorkAreaScreen(), RECT{tl.x, tl.y, br.x, br.y},
                                    state_.settings.dock_position, pct, muted, 1200);
    }

    // The wheel on any other Dock app that sounds now: its own volume, 5% a notch (partial notches add up).
    // False when it is silent, so the wheel keeps stepping through its windows.
    bool StepPlayingAppVolume(size_t idx, int wheel_delta) {
        auto& dock = live_data_.dock;
        if (idx >= dock.items.size()) return false;
        const auto& it = dock.items[idx];
        if (!it.running || it.is_ghost) return false;
#ifdef PULSE_DESKTOP_DRAG_TEST
        if (!test_real_dock_app_) return false; // the tester's own apps keep their volume
#endif
        const uint64_t now = GetTickCount64();
        if (dock_app_wheel_key_ != it.key || now - dock_app_wheel_tick_ > 400) dock_app_wheel_accum_ = 0;
        const int accum = dock_app_wheel_accum_ + wheel_delta;
        const int notches = accum / WHEEL_DELTA;
        const live::AudioAppMatch match = DockAudioMatch(it);
        if (match.empty()) return false;
        const live::AppVolumeResult r = live::ChangeAppAudio(match, notches * 5, false, /*only_if_playing=*/true);
        if (!r.found) {
            dock_app_wheel_accum_ = 0;
            return false;
        }
        dock_app_wheel_key_ = it.key;
        dock_app_wheel_tick_ = now;
        dock_app_wheel_accum_ = accum - notches * WHEEL_DELTA;
        if (notches != 0) ShowDockAppVolumeOsd(it, r.pct, r.muted);
        return true;
    }

    // Ctrl+click on a running Dock app: mute it, or unmute it. False for an app that is not running, which
    // then opens as with a plain click.
    bool ToggleDockAppMute(size_t idx) {
        auto& dock = live_data_.dock;
        if (idx >= dock.items.size()) return false;
        const auto& it = dock.items[idx];
        if (!it.running || it.is_ghost) return false;
#ifdef PULSE_DESKTOP_DRAG_TEST
        test_dock_activations_.push_back(L"app:mute");
        if (!test_real_dock_app_) return true; // never mute the tester's own apps
#endif
        const live::AudioAppMatch match = DockAudioMatch(it);
        const live::AppVolumeResult r = match.empty() ? live::AppVolumeResult{} : live::ChangeAppAudio(match, 0, true, false);
        if (!r.found) {
            wchar_t text[256]{};
            swprintf_s(text, l10n::Get(l10n::StringId::DockNoAudioSession).c_str(),
                       it.title.empty() ? L"该应用" : it.title.c_str());
            ShowInfoToast(text);
            return true;
        }
        ShowDockAppVolumeOsd(it, r.pct, r.muted);
        if (overlays_.ActiveKind() == overlays::OverlayKind::DockSystemPanel) dock_sys_monitor_.RequestRefresh(false);
        return true;
    }

    // Answered or stopped flashes drop out. Nothing to repaint otherwise: the marks hold still once
    // their pulse ends, and the animation clock drives the pulse itself.
    // 稍后提醒 hides an app's current request for 15 minutes; 免打扰 keeps its marks grey for an hour.
    static constexpr uint64_t kDockSnoozeMs = 15ull * 60 * 1000;
    static constexpr uint64_t kDockMuteMs = 60ull * 60 * 1000;

    static std::wstring LocalClockAfter(uint64_t ms) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        u.QuadPart += ms * 10000ull;
        ft.dwLowDateTime = u.LowPart;
        ft.dwHighDateTime = u.HighPart;
        FILETIME local{};
        SYSTEMTIME st{};
        if (!FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &st)) return {};
        wchar_t buf[16]{};
        swprintf_s(buf, L"%u:%02u", st.wHour, st.wMinute);
        return buf;
    }

    static void SetDockHold(std::vector<std::pair<std::wstring, uint64_t>>& holds, const std::wstring& key,
                            uint64_t until) {
        std::erase_if(holds, [&](const auto& h) { return h.first == key; });
        if (until) holds.emplace_back(key, until);
    }

    // Drops holds that ran out, mirrors the rest into the Dock and re-reads attention (a snoozed
    // request that is still pending shows again).
    void SyncDockHolds() {
        const uint64_t now = GetTickCount64();
        auto& dock = live_data_.dock;
        std::vector<std::wstring> muted, snoozed;
        for (auto* holds : {&dock_mute_until_, &dock_snooze_until_}) {
            std::erase_if(*holds, [&](const auto& h) { return h.second <= now; });
        }
        for (const auto& h : dock_mute_until_) muted.push_back(h.first);
        for (const auto& h : dock_snooze_until_) snoozed.push_back(h.first);
        dock.muted_item_keys = std::move(muted);
        dock.snoozed_item_keys = std::move(snoozed);
        if (mount_.Hwnd()) {
            if (!dock_mute_until_.empty() || !dock_snooze_until_.empty()) {
                SetTimer(mount_.Hwnd(), kTimerDockHolds, 30000, nullptr);
            } else {
                KillTimer(mount_.Hwnd(), kTimerDockHolds);
            }
        }
        SyncDockAttention();
        InvalidateDockBar();
    }

    std::wstring DockMutedUntilText(const std::wstring& key) const {
        for (const auto& h : dock_mute_until_) {
            if (h.first == key) {
                const uint64_t now = GetTickCount64();
                return LocalClockAfter(h.second > now ? h.second - now : 0);
            }
        }
        return {};
    }

    void TickDockAttention() {
        if (shell_attention_.Prune(GetTickCount64(), GetForegroundWindow())) SyncDockAttention();
    }

    void RecomputeDockSysLayout() {
        const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
        live_data_.dock.ComputeGeometry(DockWorkAreaClient(), state_.settings, dock_bar_smooth_x_,
                                        dock_bar_hover_presence_, NowAnimMs(), nullptr, 0.016f, dock_bar_reveal_);
        StartAnimClock();
        InvalidateDockBar(old_dmg);
    }

    // A press on a .dk-sys slot: releasing in place clicks it; moving first picks it up to reorder.
    void BeginDockSysPress(const render::DockSysSlotRect& slot, int x, int y, bool closes_open_panel) {
        dock_sys_pressed_ = true;
        dock_sys_press_closes_panel_ = closes_open_panel;
        dock_sys_press_key_ = slot.order_key;
        dock_sys_press_pt_ = {x, y};
        if (mount_.Hwnd()) SetCapture(mount_.Hwnd());
    }

    void UpdateDockSysPress(int x, int y) {
        auto& drag = live_data_.dock.sys_drag;
        const bool vertical = live_data_.dock.IsVertical();
        const float axis = static_cast<float>(vertical ? y : x);
        if (!drag.active) {
            if (std::abs(x - dock_sys_press_pt_.x) + std::abs(y - dock_sys_press_pt_.y) < 6) return;
            const auto* slot = live_data_.dock.FindSysSlotByKey(dock_sys_press_key_);
            if (!slot) return;
            drag.active = true;
            drag.order_key = dock_sys_press_key_;
            const float press_axis = static_cast<float>(vertical ? dock_sys_press_pt_.y : dock_sys_press_pt_.x);
            drag.grab_offset = press_axis - (vertical ? slot->rect.top : slot->rect.left);
            interaction_.dock_sys_hovered_kind = render::DockSysSlotKind::None;
            interaction_.dock_sys_hovered_tray_idx = -1;
        }
        drag.cursor_axis = axis;
        RecomputeDockSysLayout();
    }

    void FinishDockSysPress(int x, int y) {
        const std::wstring key = dock_sys_press_key_;
        const bool closes_panel = dock_sys_press_closes_panel_;
        dock_sys_pressed_ = false;
        dock_sys_press_closes_panel_ = false;
        dock_sys_press_key_.clear();
        auto& drag = live_data_.dock.sys_drag;
        if (drag.active) {
            const auto merged = render::LiquidDockBarState::MergeSysSlotOrder(state_.settings.dock_sys_order,
                                                                              live_data_.dock.SysSlotOrder());
            drag = {};
            if (merged != state_.settings.dock_sys_order) {
                state_.settings.dock_sys_order = merged;
                SaveModel();
            }
            RecomputeDockSysLayout();
            return;
        }
        if (closes_panel) return; // the press already closed this slot's own panel
        const auto* slot = live_data_.dock.HitTestSysSlot(static_cast<float>(x), static_cast<float>(y));
        if (!slot || slot->order_key != key) slot = live_data_.dock.FindSysSlotByKey(key);
        const float travel = std::hypot(static_cast<float>(x - dock_sys_press_pt_.x),
                                        static_cast<float>(y - dock_sys_press_pt_.y));
        if (slot && travel <= 14.0f) {
            const render::DockSysSlotRect copy = *slot;
            OpenDockSystemPanelForSlot(copy, /*right_click=*/false);
        }
    }

    void CancelDockSysPress() {
        const bool was_dragging = live_data_.dock.sys_drag.active;
        dock_sys_pressed_ = false;
        dock_sys_press_closes_panel_ = false;
        dock_sys_press_key_.clear();
        live_data_.dock.sys_drag = {};
        if (was_dragging) RecomputeDockSysLayout();
    }

    // ⏻ panel: the overlay has already asked for (and closed on) 注销 / 重启 / 关机.
    void RunDockPowerAction(const std::string& key) {
        const auto action = live::ParseSystemPowerAction(key);
        if (!action) return;
#ifdef PULSE_DESKTOP_DRAG_TEST
        test_dock_activations_.push_back(L"power:" + ipc::Utf8ToWide(key));
        return;
#endif
        HWND owner = mount_.Hwnd();
        if (*action == live::SystemPowerAction::Sleep) {
            // SetSuspendState returns only after the PC wakes.
            std::thread([owner]() {
                if (!live::RunSystemPowerAction(live::SystemPowerAction::Sleep, owner) && owner && IsWindow(owner)) {
                    PostMessageW(owner, kMsgDockPowerFailed, 0, 0);
                }
            }).detach();
            return;
        }
        if (!live::RunSystemPowerAction(*action, owner)) {
            overlays_.ShowToast(PrimaryWorkAreaScreen(), std::wstring(l10n::Get(l10n::StringId::DockPowerFailed)));
        }
    }

    void HandleDockSystemPanelAction(const std::string& cmd) {
        auto sync_tray_pins_from_snap = [&]() {
            state_.settings.dock_tray_pinned_keys.clear();
            for (const auto& a : live_data_.dock.sys_snap.tray_apps) {
                if (a.pinned && !a.key.empty()) {
                    state_.settings.dock_tray_pinned_keys.push_back(a.key);
                }
            }
            // Keep explicit sentinel when user unpinned everything so auto-pin doesn't re-add them
            if (state_.settings.dock_tray_pinned_keys.empty()) {
                state_.settings.dock_tray_pinned_keys.push_back(L"@none");
            }
            dock_sys_monitor_.SetPinnedTrayKeys(state_.settings.dock_tray_pinned_keys);
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            live_data_.dock.ComputeGeometry(DockWorkAreaClient(), state_.settings, dock_bar_smooth_x_,
                                            dock_bar_hover_presence_, NowAnimMs(), nullptr, 0.016f, dock_bar_reveal_);
            SaveModel();
            InvalidateDockBar(old_dmg);
            renderer_.InvalidateAll();
        };

        if (cmd.starts_with("power-run:")) {
            RunDockPowerAction(cmd.substr(10));
        } else if (cmd.starts_with("uri:")) {
            const std::wstring uri = ipc::Utf8ToWide(cmd.substr(4));
            live::OpenWindowsSettingsUri(uri.c_str());
        } else if (cmd == "notif-center") {
            live::OpenWindowsNotificationCenter();
        } else if (cmd == "notice-clear") {
            attention_log_.Clear();
            PushDockNotices();
        } else if (cmd.starts_with("notice-remove:")) {
            // A row's ×: that notification alone (a chat's comes back with its next message).
            if (attention_log_.Remove(static_cast<size_t>(std::atoi(cmd.c_str() + 14)))) PushDockNotices();
        } else if (cmd == "focus-toggle") {
            SetDockFocusMode(!live_data_.dock.focus_mode);
        } else if (cmd.starts_with("notice-open:")) {
            // Bring that app's window up (restored if minimised); its row is read once it is in front.
            const size_t i = static_cast<size_t>(std::atoi(cmd.c_str() + 12));
            if (i < attention_log_.Items().size()) {
                const live::DockNotice n = attention_log_.Items()[i];
                attention_log_.MarkRead(n.exe_path.empty() ? n.key : n.exe_path);
                PushDockNotices();
                if (n.hwnd && IsWindow(n.hwnd)) {
                    ActivateWindowReliably(n.hwnd);
                } else if (!n.exe_path.empty()) {
                    OpenRunningAppOrLaunch(n.exe_path);
                } else if (!n.app_id.empty()) {
                    LaunchDetached(L"shell:AppsFolder\\" + n.app_id);   // a sender known only by its id
                }
            }
        } else if (cmd.starts_with("app-mute:")) {
            // 应用 rows of the volume panel: an app's icon mutes or unmutes it.
            const std::wstring key = ipc::Utf8ToWide(cmd.substr(9));
            auto& apps = live_data_.dock.sys_snap.audio_apps;
            const auto a = std::find_if(apps.begin(), apps.end(), [&](const live::AudioAppEntry& e) { return e.key == key; });
            const bool mute = a == apps.end() || !a->muted;
            if (live::SetAudioAppMute(key, mute) && a != apps.end()) a->muted = mute;
            dock_sys_monitor_.RequestRefresh(false);
        } else if (cmd.starts_with("app-vol:")) {
            // ... and its slider sets its level ("app-vol:<pct>:<key>").
            const std::string rest = cmd.substr(8);
            const size_t colon = rest.find(':');
            if (colon != std::string::npos) {
                const int pct = std::clamp(std::atoi(rest.c_str()), 0, 100);
                const std::wstring key = ipc::Utf8ToWide(rest.substr(colon + 1));
                if (live::SetAudioAppVolume(key, pct)) {
                    for (auto& e : live_data_.dock.sys_snap.audio_apps) {
                        if (e.key == key) {
                            e.pct = pct;
                            e.muted = pct == 0;
                        }
                    }
                }
                dock_sys_monitor_.RequestRefresh(false);
            }
        } else if (cmd == "vol-mute") {
            int p = live_data_.dock.sys_snap.volume_pct;
            bool m = live_data_.dock.sys_snap.muted;
            if (live::ToggleMasterAudioMute(p, m)) {
                live_data_.dock.sys_snap.volume_pct = p;
                live_data_.dock.sys_snap.muted = m;
                overlays_.UpdateDockSystemPanel(live_data_.dock.sys_snap);
                InvalidateDockBar();
            }
        } else if (cmd.starts_with("audio-dev:")) {
            const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 10));
            if (idx < live_data_.dock.sys_snap.audio_devices.size()) {
                const std::wstring id = live_data_.dock.sys_snap.audio_devices[idx].id;
                if (live::SetDefaultAudioOutputDevice(id)) {
                    for (size_t i = 0; i < live_data_.dock.sys_snap.audio_devices.size(); ++i) {
                        live_data_.dock.sys_snap.audio_devices[i].is_default = (i == idx);
                    }
                    dock_sys_monitor_.RequestRefresh(true);
                }
            }
        } else if (cmd.starts_with("pwr:")) {
            const uint8_t mode = static_cast<uint8_t>(std::clamp(std::atoi(cmd.c_str() + 4), 0, 2));
            if (live::SetSystemPowerMode(mode)) {
                live_data_.dock.sys_snap.power_mode = mode;
                live_data_.dock.sys_snap.power_plan_name = (mode == 0) ? L"节能" : (mode == 2 ? L"性能" : L"平衡");
                dock_sys_monitor_.RequestRefresh(true);
            }
        } else if (cmd == "ime-toggle") {
            live::ToggleImeChineseEnglish(last_external_fg_hwnd_);
            dock_sys_monitor_.RequestRefresh(false);
        } else if (cmd.starts_with("ime-hkl:")) {
            const uint64_t raw = std::strtoull(cmd.c_str() + 8, nullptr, 10);
            live::SwitchKeyboardLayout(last_external_fg_hwnd_, raw);
            dock_sys_monitor_.RequestRefresh(false);
        } else if (cmd == "wifi-disconnect") {
            HWND notify = mount_.Hwnd();
            std::thread([notify]() {
                live::DisconnectWifiNetwork();
                if (notify && IsWindow(notify)) PostMessageW(notify, kMsgDockSysReady, 1, 0);
            }).detach();
        } else if (cmd.starts_with("wifi-conn:")) {
            const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 10));
            if (idx < live_data_.dock.sys_snap.wifi_networks.size()) {
                const std::wstring ssid = live_data_.dock.sys_snap.wifi_networks[idx].ssid;
                const bool has_prof = live_data_.dock.sys_snap.wifi_networks[idx].has_profile;
                if (!has_prof) {
                    live::OpenWindowsSettingsUri(L"ms-settings:network-wifi");
                } else {
                    HWND notify = mount_.Hwnd();
                    std::thread([notify, ssid]() {
                        live::ConnectWifiNetwork(ssid);
                        if (notify && IsWindow(notify)) PostMessageW(notify, kMsgDockSysReady, 1, 0);
                    }).detach();
                }
            }
        } else if (cmd.starts_with("tray-open:")) {
            const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 10));
            if (idx < live_data_.dock.sys_snap.tray_apps.size()) {
                if (shell_attention_.ClearApp(live_data_.dock.sys_snap.tray_apps[idx])) SyncDockAttention();
                POINT scr{};
                GetCursorPos(&scr);
                live::ActivateDockTrayApp(live_data_.dock.sys_snap.tray_apps[idx], false, scr);
            }
        } else if (cmd.starts_with("tray-pin:")) {
            const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 9));
            if (idx < live_data_.dock.sys_snap.tray_apps.size()) {
                live_data_.dock.sys_snap.tray_apps[idx].pinned = !live_data_.dock.sys_snap.tray_apps[idx].pinned;
                sync_tray_pins_from_snap();
            }
        } else if (cmd.starts_with("tray-unpin:")) {
            const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 11));
            if (idx < live_data_.dock.sys_snap.tray_apps.size()) {
                live_data_.dock.sys_snap.tray_apps[idx].pinned = false;
                sync_tray_pins_from_snap();
            }
        }
    }

    static RECT DockMonitorPx() noexcept {
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info);
        return info.rcMonitor;
    }

    static bool FillsDockMonitor(const RECT& frame) noexcept {
        const RECT m = DockMonitorPx();
        return m.right > m.left && m.bottom > m.top &&
               frame.left <= m.left + 1 && frame.top <= m.top + 1 &&
               frame.right >= m.right - 1 && frame.bottom >= m.bottom - 1;
    }

    static bool FullscreenDockWindow(HWND w) noexcept {
        RECT frame{};
        if (!w || IsIconic(w) || !IsWindowVisible(w)) return false;
        if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) &&
            !GetWindowRect(w, &frame)) return false;
        return FillsDockMonitor(frame);
    }

    bool WantsFlowWorkArea() const noexcept {
        const auto& cfg = state_.settings;
        return cfg.dock_enabled && cfg.dock_style == 1 && cfg.dock_position == 0 && cfg.dock_hide_mode == 0 &&
               cfg.active_scene != model::DesktopScene::Present;
    }

    // Use the final painted top edge, including the bottom inset and any
    // shrink-to-fit on a narrow screen. Hover and slide frames never resize apps.
    void SyncFlowWorkAreas(live::FlowWorkAreas::Message send = SHAppBarMessage) {
        if (!taskbar_control_allowed_ || !instance_id_.empty() || !WantsFlowWorkArea()) {
            flow_work_areas_.Clear();
            return;
        }
        if (dock_bar_resizing_ || display_off_ || session_locked_) return;
        const auto reserve = [&](int display, const render::LiquidDockBarState& dock) {
            if (display < 0 || static_cast<size_t>(display) >= dock_displays_.size() ||
                !dock.flow_style || !dock.HasItems() || dock.pill_rect.bottom <= dock.pill_rect.top) return;
            const auto& screen = dock_displays_[static_cast<size_t>(display)];
            // Round outwards in physical pixels, including the first antialiased row.
            const LONG top = mount_.SurfaceBounds().y + static_cast<LONG>(std::floor(dock.flow_rest_top * mount_.DipScale()));
            flow_work_areas_.Reserve(screen.bounds, screen.work.bottom - top, send);
        };
        flow_work_areas_.Begin();
        reserve(DockDisplayIndex(), live_data_.dock);
        if (state_.settings.dock_display_mode == live::kDockDisplayAll) {
            for (const auto& sd : screen_docks_)
                reserve(live::FindDockDisplay(dock_displays_, sd->id), sd->layout);
        }
        flow_work_areas_.End();
    }

    // A maximized window ending at the reserved strip leaves the desktop
    // Flow Bar visible. Keep it interactive and avoid painting a second copy.
    bool FlowBarExposed(HWND fg, const RECT& monitor) const noexcept {
        const auto* strip = flow_work_areas_.Strip(monitor);
        if (!strip || !fg || !WantsFlowWorkArea()) return false;
        RECT frame{};
        if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) &&
            !GetWindowRect(fg, &frame)) return false;
        if (frame.bottom <= strip->top + 1) return true;
        // Maximized non-client resize borders can extend past the visible frame.
        if (!IsZoomed(fg)) return false;
        RECT client{};
        if (!GetClientRect(fg, &client)) return false;
        POINT bottom{0, client.bottom};
        return ClientToScreen(fg, &bottom) && bottom.y <= strip->top + 1;
    }

    // This tick is independent of wallpaper suspension. The real screen edge can be a taskbar's
    // width away from the Dock's work area. Keep the path between the edge and the capsule open.
    void UpdateEdgeDock(HWND fg, POINT cursor, double now) {
        if (!state_.settings.dock_enabled || session_locked_ || display_off_ ||
            interaction_.side_drawer_open || state_.settings.active_scene == model::DesktopScene::Present ||
            overlays_.IsOpen() || dock_stack_.IsOpen() || dock_preview_.IsOpen()) {
            CloseEdgeDock();
            return;
        }
        if (WinRevealActive()) {   // the Windows key: up with the Start menu, over the app covering the desktop
            if (win_reveal_covered_ && !edge_dock_.Window()) {
                edge_display_ = DockDisplayIndex();
                OpenEdgeDock(now, cursor, win_reveal_fg_);
            }
            return;   // its frame timer runs it meanwhile
        }
        if (!edge_dock_.Window()) edge_display_ = EdgeDisplayFor(cursor);
        const RECT monitor = EdgeMonitorPx();
        const unsigned side = state_.settings.dock_position;
        const bool at_edge = overlays::EdgeDock::AtEdge(cursor, monitor, side,
            std::max(2, MulDiv(3, static_cast<int>(mount_.CurrentDpi()), 96)));
        // The capsule where it rests (not the clear room above it for the fisheye and the name tip), to the edge.
        RECT corridor = edge_motion_.pill_px;
        if (side == 1) corridor.left = monitor.left;
        else if (side == 2) corridor.right = monitor.right;
        else corridor.bottom = monitor.bottom;
        // Only promote the flow bar on a covered Dock monitor. Ordinary windows
        // keep the desktop layer, and both hide modes still require edge dwell.
        const bool flow = state_.settings.dock_style == 1 && side == 0;
        const bool exposed = FlowBarExposed(fg, monitor);
        // Borderless full-screen apps can intentionally bypass rcWork. The edge
        // still summons the bar there, without permanently covering their controls.
        const bool persistent = WantsFlowWorkArea() && (exposed || !flow_work_areas_.Strip(monitor));
        if (exposed && !renderer_.ActivitySuspended()) {
            CloseEdgeDock();
            return;
        }
        if ((!persistent && !at_edge && !edge_dock_.Window()) ||
            !video::IsWindowCoveringDesktop(fg, mount_.Hwnd(), overlays_.OverlayHwnd(), GetCurrentProcessId(),
                                             MonitorFromRect(&monitor, MONITOR_DEFAULTTONULL))) {
            CloseEdgeDock();
            return;
        }
        if (persistent) {
            SyncEdgeLine(false, 0.0f, cursor, monitor);
            if (edge_dock_.Window() && (edge_motion_.fg != fg || !edge_dock_layout_.flow_style)) CloseEdgeDock();
            const bool opening = !edge_dock_.Window();
            if (opening) OpenEdgeDock(now, cursor, fg);
            if (!edge_dock_.Window()) return;
            edge_dock_.Adopt(fg, side, now);
            if (!opening) EdgeDockFrame(now, &cursor);
            return;
        }
        // 流转栏: a shorter rest (250 ms), shown as a line of light growing from under the pointer.
        const double dwell = flow ? 250.0 : 420.0;
        const bool was_open = edge_dock_.Window() != nullptr;
        const bool ready = edge_dock_.Ready(fg, side, at_edge, PtInRect(&corridor, cursor) != FALSE, now, dwell);
        if (was_open && !edge_dock_.Window()) CloseEdgeDock();   // a new foreground app or edge closed it
        if (!ready) {
            SyncEdgeLine(flow && at_edge && !edge_dock_.Window(),
                         static_cast<float>(edge_dock_.DwellProgress(now, dwell)), cursor, monitor);
            return;
        }
        SyncEdgeLine(false, 0.0f, cursor, monitor);
        if (edge_dock_.Window()) {
            EdgeDockFrame(now, &cursor);   // the frame timer drives it too; this keeps a stalled timer honest
            return;
        }
        OpenEdgeDock(now, cursor, fg);
    }

    void SyncEdgeLine(bool dwelling, float progress, POINT cursor, const RECT& monitor) {
        const HWND host = mount_.Hwnd();
        if (!dwelling || !host) {
            edge_line_.Hide();
            if (edge_line_timer_ && host) KillTimer(host, kTimerEdgeLine);
            edge_line_timer_ = false;
            return;
        }
        BOOL anim = TRUE;   // "Show animations in Windows" off: the line appears whole, without growing
        if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) anim = TRUE;
        edge_line_.Show(monitor, cursor.x, progress, static_cast<float>(mount_.CurrentDpi()) / 96.0f, !anim);
        if (!edge_line_timer_) edge_line_timer_ = SetTimer(host, kTimerEdgeLine, 16, nullptr) != 0;
    }

    // Mouse moves wake a resting overlay. Never restart a pending timer for every
    // input sample or a high-polling mouse can postpone its first frame indefinitely.
    void SetDockWindowClock(UINT_PTR id, bool active) noexcept {
        bool& armed = id == kTimerScreenDock ? screen_clock_armed_ : edge_clock_armed_;
        const HWND hwnd = mount_.Hwnd();
        if (!hwnd || armed == active) return;
        if (active) armed = SetTimer(hwnd, id, 15, nullptr) != 0;
        else {
            KillTimer(hwnd, id);
            armed = false;
        }
    }

    void CloseEdgeDock() {
        SyncEdgeLine(false, 0.0f, POINT{}, RECT{});
        edge_dock_.Close();
        SetDockWindowClock(kTimerEdgeDock, false);
        renderer_.ResetEdgeDock();
        const uint64_t serial = edge_motion_.back_serial;
        edge_motion_ = {};
        edge_motion_.back_serial = serial;
        edge_display_ = -1;
    }

    struct EdgeDockMotion;
    struct ScreenDock;

    // Snapshot changes (badges, running apps) are shared. Paging and the
    // expanded window row belong to a single Dock.
    void RefreshDockWindowLayout(render::LiquidDockBarState& layout, bool opening = false) {
        const int page = opening ? live_data_.dock.app_page : layout.app_page;
        const auto previous_feedback = layout.flow_feedback;
        layout = live_data_.dock;
        layout.app_page = page;
        layout.flow_feedback = opening ? render::LiquidDockBarState::FlowFeedback{} : previous_feedback;
        layout.CloseFlowPills();
        layout.flow_open_key.clear();
        layout.flow_pills.clear();
        layout.flow_pills_clip = {};
        layout.flow_open_amt = layout.flow_open_vel = 0.f;
        layout.flow_pill_pressed = false;
    }

    void OpenEdgeDock(double now, POINT cursor, HWND fg) {
        if (edge_display_ < 0) edge_display_ = EdgeDisplayFor(cursor);
        RefreshLiquidDockBar(false, false);
        // A passive frame before the capsule obscures any of the fullscreen app.
        SampleSettledForegroundSnapshot(now, render::WindowCaptureMode::PassiveScreenOnly);
        RefreshDockWindowLayout(edge_dock_layout_, true);
        edge_dock_next_draw_ = now + 1000;
        auto& dock = edge_dock_layout_;
        const model::RectI wa = DisplayWorkAreaClient(edge_display_);
        dock.ComputeGeometry(wa, state_.settings, -1, 0, now, nullptr, 0.016f, 1);
        if (!dock.HasItems()) { CloseEdgeDock(); return; }
        auto& m = edge_motion_;
        if (!PlaceDockWindow(dock, wa, EdgeMonitorPx(), m)) { CloseEdgeDock(); return; }
        GrabScreenBehind(m);
        m.reveal = 0.0f;
        m.last_ms = now;
        m.fg = fg;
        if (!EdgeDockFrame(now, &cursor, true)) { CloseEdgeDock(); return; }
        edge_dock_.SetMotionWake([this] { SetDockWindowClock(kTimerEdgeDock, true); });
        SetDockWindowClock(kTimerEdgeDock, true);
    }

    // Where a Dock in a window of its own goes (the edge Dock, a screen's Dock): the window holds all the Dock does
    // (the fisheye, the name tip and its shadow above, the slide from the edge) and reaches the screen edge on the
    // Dock's side. `dock` is laid out in `wa` already.
    bool PlaceDockWindow(render::LiquidDockBarState& dock, const model::RectI& wa, const RECT& monitor, EdgeDockMotion& m) {
        const unsigned side = state_.settings.dock_position;
        {   // where the capsule rests, for the corridor
            const auto& r = dock.pill_rect;
            const auto a = mount_.ClientDipToScreenPx({static_cast<LONG>(std::floor(r.left)), static_cast<LONG>(std::floor(r.top))});
            const auto b = mount_.ClientDipToScreenPx({static_cast<LONG>(std::ceil(r.right)), static_cast<LONG>(std::ceil(r.bottom))});
            m.pill_px = {a.x, a.y, b.x, b.y};
        }
        const model::RectI env = dock.DamageRect(wa);
        POINT origin{env.x, env.y};
        POINT far_corner{env.right(), env.bottom()};
        if (side == 1) origin.x = mount_.ScreenPxToClientDip({monitor.left, 0}).x;
        const POINT tl = mount_.ClientDipToScreenPx(origin);
        POINT br = mount_.ClientDipToScreenPx(far_corner);
        if (side == 0) br.y = monitor.bottom;
        else if (side == 2) br.x = monitor.right;
        const RECT win{tl.x, tl.y, br.x, br.y};
        if (win.right - win.left < 8 || win.bottom - win.top < 8) return false;
        m.origin_dip = origin;
        m.window_px = win;
        return true;
    }

    // What the glass bends: the screen behind the window, before the window exists.
    static void GrabScreenBehind(EdgeDockMotion& m) {
        const RECT win = m.window_px;
        m.back.clear();
        m.back_w = m.back_h = 0;
        const int bw = win.right - win.left, bh = win.bottom - win.top;
        if (HDC scr = GetDC(nullptr)) {
            if (HDC mem = CreateCompatibleDC(scr)) {
                BITMAPINFO bi{};
                bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bw, -bh, 1, 32, BI_RGB};
                void* bits = nullptr;
                if (HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0)) {
                    const HGDIOBJ old = SelectObject(mem, dib);
                    if (bits && BitBlt(mem, 0, 0, bw, bh, scr, win.left, win.top, SRCCOPY)) {
                        GdiFlush();
                        const auto* px = static_cast<const uint32_t*>(bits);
                        m.back.assign(px, px + static_cast<size_t>(bw) * static_cast<size_t>(bh));
                        for (auto& p : m.back) p |= 0xFF000000u;   // the screen is opaque; GDI leaves alpha 0
                        m.back_w = static_cast<UINT>(bw);
                        m.back_h = static_cast<UINT>(bh);
                        ++m.back_serial;
                    }
                    SelectObject(mem, old);
                    DeleteObject(dib);
                }
                DeleteDC(mem);
            }
            ReleaseDC(nullptr, scr);
        }
    }

    // One frame of the edge Dock: the same motion the desktop's Dock has (reveal slide, fisheye, name tip, press),
    // painted only when something moved. Returns false when it could not be painted.
    bool EdgeDockFrame(double now, const POINT* cursor_in = nullptr, bool force = false) {
        if (!edge_dock_.Window() && !force) { CloseEdgeDock(); return false; }
        auto& m = edge_motion_;
        auto& dock = edge_dock_layout_;
        const float dt = static_cast<float>(std::clamp((now - m.last_ms) / 1000.0, 0.0, 0.05));
        if (!force && dt <= 0.0f) return true;
        m.last_ms = now;
        POINT cursor{};
        if (cursor_in) cursor = *cursor_in;
        else if (!GetCursorPos(&cursor)) cursor = {-100000, -100000};
        bool changed = force;
        if (now >= edge_dock_next_draw_) {   // running dots, the clock, badges: as the desktop's Dock has them
            RefreshDockWindowLayout(dock);
            edge_dock_next_draw_ = now + 1000;
            // The copy carries the desktop Dock's geometry (hidden there): put it back where this one is before
            // anything hit-tests it.
            dock.ComputeGeometry(DisplayWorkAreaClient(edge_display_), state_.settings, m.smooth_x, m.presence, now, nullptr,
                                 0.001f, m.reveal);
            changed = true;
        }
        const bool leaving = edge_dock_.Leaving();
        const float target_reveal = leaving ? 0.0f : 1.0f;
        changed |= render::dock_motion::Slide(m.reveal, target_reveal, dt,
                                              state_.settings.dock_style == 1 ? .46f : .30f);
        if (leaving && m.reveal <= 0.001f) { CloseEdgeDock(); return true; }
        const bool ok = StepDockWindow(edge_dock_, dock, m, edge_display_, now, dt, cursor, changed, leaving);
        SetDockWindowClock(kTimerEdgeDock, ok && (m.moving || m.reveal != target_reveal));
        return ok;
    }

    // Hover, fisheye, name tip, press and paint of a Dock in a window of its own, and its clicks and menus: the
    // edge Dock over a fullscreen app and a screen's own Dock (所有屏幕) alike. `display` is the screen it is on.
    bool StepDockWindow(overlays::EdgeDock& win, render::LiquidDockBarState& dock, EdgeDockMotion& m, int display,
                        double now, float dt, POINT cursor, bool changed, bool leaving) {
        const POINT pt = mount_.ScreenPxToClientDip(cursor);
        const float x = static_cast<float>(pt.x), y = static_cast<float>(pt.y);
        const bool was_inside = m.inside;
        m.inside = !leaving && m.reveal > 0.7f && dock.HitTestBar(x, y, was_inside);
        const auto* slot = m.inside ? dock.HitTestSysSlot(x, y) : nullptr;
        const auto sys_kind = slot ? slot->kind : render::DockSysSlotKind::None;
        const int sys_tray = slot ? slot->tray_index : -1;
        const int hovered = m.inside && !slot ? dock.HitTestItem(x, y) : -1;
        const int pressed = win.Pressed() ? hovered : -1;
        if (m.inside != was_inside || sys_kind != m.sys_kind || sys_tray != m.sys_tray || hovered != m.hovered || pressed != m.pressed)
            changed = true;
        m.sys_hover = slot != nullptr;
        m.sys_kind = sys_kind;
        m.sys_tray = sys_tray;
        if (dock.flow_style) {
            auto& f = dock.flow_feedback;
            if (m.pressed >= 0 && !win.Pressed()) { f.released = m.pressed; f.released_ms = now; }
            const int next = m.reveal > .7f ? hovered : -1;
            changed |= f.Pending(next);
            f.Advance(next, dt, now);
        }
        m.hovered = hovered;
        m.pressed = pressed;
        const float axis = dock.IsVertical() ? y : x;
        if (m.inside && !was_inside) m.smooth_x = axis;
        auto target = render::dock_motion::Target(m.inside, m.sys_hover, m.reveal, axis, hovered);
        if (dock.flow_style) {
            target.tracking = false;
            target.presence = 0.f;
        }
        changed |= target.Advance(dt, m.smooth_x, m.presence, m.tip_alpha, m.tip_index);
        const bool effects = dock.HasActiveBounce(now) || dock.HasActivePoof(now) || dock.HasActiveSlotMotion(now) ||
                             dock.HasActiveAttentionPulse(now) || dock.HasActiveFlowMotion(now);
        changed |= m.moving || m.page_dirty || effects;
        m.page_dirty = false;
        m.moving = target.Pending(m.smooth_x, m.presence, m.tip_alpha, m.tip_index) || effects ||
                   (dock.flow_style && dock.flow_feedback.Pending(m.reveal > .7f ? hovered : -1));
        if (!changed) return true;
        dock.ComputeGeometry(DisplayWorkAreaClient(display), state_.settings, m.smooth_x, m.presence, now, nullptr,
                             std::max(dt, 0.001f), m.reveal);
        m.moving |= dock.HasActiveFlowMotion(now) || dock.HasActiveSlotMotion(now);
        render::DesktopInteractionState in{};
        in.transparency_enabled = interaction_.transparency_enabled;
        in.host_material = interaction_.host_material;
        in.host_dark_mode = interaction_.host_dark_mode;
        in.host_accent_argb = interaction_.host_accent_argb;
        in.dock_now_ms = now;
        in.dock_bar_hovered = m.inside;
        in.dock_bar_pressed_index = m.pressed;
        in.dock_bar_tooltip_index = m.tip_index;
        in.dock_bar_tooltip_alpha = m.tip_alpha;
        in.dock_bar_reveal = m.reveal;
        in.dock_sys_hovered_kind = m.sys_kind;
        in.dock_sys_hovered_tray_idx = m.sys_tray;
        const render::DesktopRenderer::EdgeDockBackdrop back{m.back.empty() ? nullptr : m.back.data(), m.back_w, m.back_h, 0.0f, 0.0f,
                                                             m.back_serial};
        const double t0 = NowAnimMs();
        const POINT origin = m.origin_dip;
        const HWND fg_at_open = m.fg;
        overlays::EdgeDock* const wp = &win;
        render::LiquidDockBarState* const lp = &dock;
        const bool ok = win.Show(m.window_px, [&](void* pixels, UINT w, UINT h) {
            return renderer_.RenderEdgeDock(dock, state_.settings, in, back, origin, mount_.CurrentDpi(), pixels, w, h);
        }, [this, fg_at_open, wp, lp, display, &m](POINT screen, bool menu) {
            const POINT p = mount_.ScreenPxToClientDip(screen);
            const float cx = static_cast<float>(p.x), cy = static_cast<float>(p.y);
            if (const int page = lp->HitTestAppScroll(cx, cy); page && !menu) {
                if (lp->ScrollApps(page)) {
                    m.page_dirty = true;
                    m.hovered = m.tip_index = -1;
                    m.tip_alpha = 0.f;
                    SetDockWindowClock(wp == &edge_dock_ ? kTimerEdgeDock : kTimerScreenDock, true);
                }
                return;
            }
            if (const auto* s = lp->HitTestSysSlot(cx, cy)) {
                // Its panel opens on the screen this Dock is on.
                const int prev = dock_display_override_;
                dock_display_override_ = display;
                OpenDockSystemPanelForSlot(*s, menu);
                dock_display_override_ = prev;
                return;
            }
            const int hit = lp->HitTestItem(cx, cy);
            const int live = hit < 0 ? -1 : live_data_.dock.FindItemIndexByKey(lp->items[static_cast<size_t>(hit)].key);
            if (menu) {
                POINT dip = p;
                mount_.ClientToScreenDip(&dip);
                OpenDockBarContextMenu(live, dip);
            } else if (live >= 0) {
                // A screen's Dock never takes the foreground: the app in front is still the one the user was in.
                const HWND fg = fg_at_open ? fg_at_open : GetForegroundWindow();
                last_external_fg_hwnd_ = fg;
                // Only the explicit click takes foreground rights, never the dwell/hover.
                if (lp->items[static_cast<size_t>(hit)].kind == render::DockBarItemKind::App)
                    SetForegroundWindow(wp->Window());
                ActivateDockBarItem(static_cast<size_t>(live), (GetKeyState(VK_SHIFT) & 0x8000) != 0, true, fg);
            }
        });
        m.frame_ms_sum += NowAnimMs() - t0;
        ++m.frames;
        return ok;
    }

    // 所有屏幕: every screen but the primary gets a Dock of its own, resting at the desktop layer under every app
    // window (the edge Dock still comes up over a fullscreen app there). It paints, magnifies, clicks and opens
    // menus as the edge Dock does; the primary keeps the desktop's own Dock.
    bool WantScreenDocks() const noexcept {
        return state_.settings.dock_enabled && state_.settings.dock_display_mode == live::kDockDisplayAll &&
               dock_displays_.size() > 1 && !session_locked_ && !display_off_ &&
               state_.settings.active_scene != model::DesktopScene::Present;
    }

    void SyncScreenDocks(double now) {
        if (!WantScreenDocks()) {
            if (!screen_docks_.empty()) {
                screen_docks_.clear();
                SetDockWindowClock(kTimerScreenDock, false);
            }
            return;
        }
        // Retire the Docks of screens that went away or became the primary.
        screen_docks_.erase(std::remove_if(screen_docks_.begin(), screen_docks_.end(), [this](const std::unique_ptr<ScreenDock>& sd) {
            const int i = live::FindDockDisplay(dock_displays_, sd->id);
            return i < 0 || dock_displays_[static_cast<size_t>(i)].primary;
        }), screen_docks_.end());
        if (now >= desktop_layer_due_ || !desktop_layer_top_ || !IsWindow(desktop_layer_top_)) {
            desktop_layer_top_ = DesktopLayerTop();
            desktop_layer_due_ = now + 1000;
        }
        for (const auto& d : dock_displays_) {
            if (d.primary) continue;
            const bool have = std::any_of(screen_docks_.begin(), screen_docks_.end(),
                                          [&](const std::unique_ptr<ScreenDock>& sd) { return sd->id == d.id; });
            if (have) continue;
            auto sd = std::make_unique<ScreenDock>();
            sd->id = d.id;
            sd->win.SetResident(true, desktop_layer_top_);
            sd->win.SetMotionWake([this] { SetDockWindowClock(kTimerScreenDock, true); });
            screen_docks_.push_back(std::move(sd));
        }
        POINT cursor{-100000, -100000};
        GetCursorPos(&cursor);
        bool hot = false;
        for (auto& sd : screen_docks_) {
            sd->win.SetDesktopLayer(desktop_layer_top_);
            sd->win.KeepAtDesktopLayer();
            ScreenDockFrame(*sd, now, cursor);
            if (sd->win.Window() && sd->m.moving) hot = true;
        }
        SetDockWindowClock(kTimerScreenDock, hot);
    }

    // Only the transition needs fast frames. The regular slow sync still handles
    // system changes and checks pointer position if the leave event was missed.
    void FrameScreenDocks(double now) {
        POINT cursor{-100000, -100000};
        GetCursorPos(&cursor);
        bool busy = false;
        for (auto& sd : screen_docks_) {
            ScreenDockFrame(*sd, now, cursor);
            const auto& m = sd->m;
            if (sd->win.Window() && m.moving) busy = true;
        }
        SetDockWindowClock(kTimerScreenDock, busy);
    }

    void ScreenDockFrame(ScreenDock& sd, double now, POINT cursor) {
        const int display = live::FindDockDisplay(dock_displays_, sd.id);
        if (display < 0) return;
        auto& m = sd.m;
        const bool first = !sd.win.Window();
        const float dt = first ? 0.016f : static_cast<float>(std::clamp((now - m.last_ms) / 1000.0, 0.0, 0.05));
        if (!first && dt <= 0.0f) return;
        m.last_ms = now;
        bool changed = first;
        if (first || now >= sd.next_draw) {   // running dots, the clock, badges, items coming and going
            RefreshDockWindowLayout(sd.layout);
            sd.next_draw = now + 1000;
            m.reveal = 1.0f;
            const model::RectI wa = DisplayWorkAreaClient(display);
            if (!m.inside && !sd.win.Pressed()) {
                sd.layout.ComputeGeometry(wa, state_.settings, -1.0f, 0.0f, now, nullptr, 0.016f, 1.0f);
                if (!sd.layout.HasItems() ||
                    !PlaceDockWindow(sd.layout, wa, dock_displays_[static_cast<size_t>(display)].bounds, m)) {
                    sd.win.Close();
                    return;
                }
            }
            sd.layout.ComputeGeometry(wa, state_.settings, m.smooth_x, m.presence, now, nullptr, 0.001f, 1.0f);
            changed = true;
        }
        if (!StepDockWindow(sd.win, sd.layout, m, display, now, dt, cursor, changed, false)) sd.win.Close();
    }

    // Evaluates macOS / WacOS Auto-Hide & Smart-Hide policy and kicks the VSync reveal/collapse slide.
    void EvaluateDockAutoHide(double now_ms) {
        const bool prev_hide = dock_bar_should_hide_;
        if (!state_.settings.dock_enabled || state_.settings.dock_hide_mode == 0) {
            dock_bar_should_hide_ = false;
        } else if (WinRevealActive() || dock_bar_pointer_inside_ || dock_bar_pressed_idx_ >= 0 || dock_sys_pressed_ ||
                   interaction_.dock_bar_drag.active || dock_bar_resizing_ || overlays_.IsOpen()) {
            dock_bar_should_hide_ = false;
            dock_bar_last_reveal_touch_ms_ = now_ms;
        } else {
            POINT pt{};
            GetCursorPos(&pt);
            const RECT wa_px = DockWorkAreaScreen();
            const model::RectI rest = live_data_.dock.RestingObstacleRect();
            const POINT left_px = mount_.Hwnd() ? mount_.ClientDipToScreenPx(POINT{rest.x, rest.y}) : POINT{wa_px.left, wa_px.bottom - 80};
            const POINT right_px = mount_.Hwnd() ? mount_.ClientDipToScreenPx(POINT{rest.right(), rest.bottom()}) : POINT{wa_px.right, wa_px.bottom};
            const uint8_t dpos = state_.settings.dock_position;
            bool near_edge = false;
            bool inside_revealed = false;
            RECT dock_rc{};
            if (dpos == 1) {
                near_edge = (pt.x >= wa_px.left - 8 && pt.x <= wa_px.left + 10 &&
                             pt.y >= left_px.y - 48 && pt.y <= right_px.y + 48);
                inside_revealed = (dock_bar_reveal_ > 0.4f &&
                                   pt.x >= wa_px.left - 4 && pt.x <= right_px.x + 24 &&
                                   pt.y >= left_px.y - 16 && pt.y <= right_px.y + 16);
                dock_rc = RECT{wa_px.left, left_px.y, right_px.x, right_px.y};
            } else if (dpos == 2) {
                near_edge = (pt.x >= wa_px.right - 10 && pt.x <= wa_px.right + 8 &&
                             pt.y >= left_px.y - 48 && pt.y <= right_px.y + 48);
                inside_revealed = (dock_bar_reveal_ > 0.4f &&
                                   pt.x >= left_px.x - 24 && pt.x <= wa_px.right + 4 &&
                                   pt.y >= left_px.y - 16 && pt.y <= right_px.y + 16);
                dock_rc = RECT{left_px.x, left_px.y, wa_px.right, right_px.y};
            } else {
                near_edge = (pt.y >= wa_px.bottom - 10 && pt.y <= wa_px.bottom + 8 &&
                             pt.x >= left_px.x - 48 && pt.x <= right_px.x + 48);
                inside_revealed = (dock_bar_reveal_ > 0.4f &&
                                   pt.y >= left_px.y - 24 && pt.y <= wa_px.bottom + 4 &&
                                   pt.x >= left_px.x - 16 && pt.x <= right_px.x + 16);
                dock_rc = RECT{left_px.x, left_px.y, right_px.x, wa_px.bottom};
            }
            if (near_edge || inside_revealed) {
                dock_bar_should_hide_ = false;
                dock_bar_last_reveal_touch_ms_ = now_ms;
            } else if (state_.settings.dock_hide_mode == 2) {
                // AutoHide: brief 220ms leave grace prevents accidental flicker on quick mouse exits.
                dock_bar_should_hide_ = (now_ms - dock_bar_last_reveal_touch_ms_) >= 220.0;
            } else {
                // SmartHide: collapse only when an external visible foreground window overlaps resting Dock bounds.
                bool overlapped = false;
                HWND fg = GetForegroundWindow();
                if (fg && fg != mount_.Hwnd() && IsWindowVisible(fg) && !IsIconic(fg)) {
                    DWORD fg_pid = 0;
                    GetWindowThreadProcessId(fg, &fg_pid);
                    if (fg_pid != 0 && fg_pid != GetCurrentProcessId()) {
                        wchar_t cls[64]{};
                        GetClassNameW(fg, cls, ARRAYSIZE(cls));
                        if (wcscmp(cls, L"Progman") != 0 && wcscmp(cls, L"WorkerW") != 0 &&
                            wcscmp(cls, L"Shell_TrayWnd") != 0 && wcscmp(cls, L"Shell_SecondaryTrayWnd") != 0) {
                            RECT fg_rc{};
                            if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &fg_rc, sizeof(fg_rc)))) {
                                GetWindowRect(fg, &fg_rc);
                            }
                            RECT inter{};
                            overlapped = IntersectRect(&inter, &fg_rc, &dock_rc) != FALSE;
                        }
                    }
                }
                dock_bar_should_hide_ = overlapped && ((now_ms - dock_bar_last_reveal_touch_ms_) >= 180.0);
            }
        }
        if (dock_bar_should_hide_ != prev_hide ||
            std::fabs(TargetDockReveal() - dock_bar_reveal_) > 0.002f) {
            StartAnimClock();
        }
    }

    // `resting`: where the icon sits once the Dock is up (it may still be sliding in from its hidden place).
    RECT DockItemScreenRectPx(int idx, bool resting = false) const noexcept {
        float cx = 960.0f;
        float cy = 1000.0f;
        float sz = static_cast<float>(state_.settings.dock_icon_size);
        const auto* geometry = &live_data_.dock;
        if (edge_dock_.Window() && idx >= 0 && static_cast<size_t>(idx) < geometry->items.size()) {
            idx = edge_dock_layout_.FindItemIndexByKey(geometry->items[static_cast<size_t>(idx)].key);
            geometry = &edge_dock_layout_;
            resting = false;
        }
        if (idx >= 0 && static_cast<size_t>(idx) < geometry->items.size()) {
            const auto& it = geometry->items[static_cast<size_t>(idx)];
            cx = it.draw_cx;
            cy = it.draw_cy;
            sz = std::max(32.0f, it.draw_size);
        } else if (live_data_.dock.pill_rect.right > live_data_.dock.pill_rect.left) {
            cx = (live_data_.dock.pill_rect.left + live_data_.dock.pill_rect.right) * 0.5f;
            cy = (live_data_.dock.pill_rect.top + live_data_.dock.pill_rect.bottom) * 0.5f;
        }
        if (resting) {
            const model::RectI rest = live_data_.dock.RestingObstacleRect();
            if (rest.w > 0 && rest.h > 0) {
                if (state_.settings.dock_position == 0) cy = static_cast<float>(rest.y) + static_cast<float>(rest.h) * 0.5f;
                else cx = static_cast<float>(rest.x) + static_cast<float>(rest.w) * 0.5f;
            }
        }
        const float half = sz * 0.45f;
        const POINT tl = mount_.ClientDipToScreenPx(POINT{
            static_cast<LONG>(std::lround(cx - half)), static_cast<LONG>(std::lround(cy - half))});
        const POINT br = mount_.ClientDipToScreenPx(POINT{
            static_cast<LONG>(std::lround(cx + half)), static_cast<LONG>(std::lround(cy + half))});
        return RECT{tl.x, tl.y, std::max(tl.x + 16, br.x), std::max(tl.y + 16, br.y)};
    }

    struct RecentWindowSnap {
        HWND hwnd = nullptr;
        render::CachedDockSnapshot snap;
        RECT normal_rect{};
        bool was_maximized = false;
        double captured_ms = 0.0;
    };

    RecentWindowSnap* FindRecentSnap(HWND target) noexcept {
        for (auto& e : recent_win_snaps_) {
            if (e.hwnd == target) return &e;
        }
        return nullptr;
    }

    void RememberWindowSnap(HWND target, render::DockWindowSnapshot snap, bool was_max, double now_ms) {
        if (!target || !snap.Valid()) return;
        const RECT rect = snap.screen_rect;
        if (auto* existing = FindRecentSnap(target)) {
            existing->snap = render::CachedDockSnapshot(std::move(snap));
            existing->normal_rect = rect;
            existing->was_maximized = was_max;
            existing->captured_ms = now_ms;
            return;
        }
        if (recent_win_snaps_.size() >= 8) {
            auto oldest = std::min_element(recent_win_snaps_.begin(), recent_win_snaps_.end(),
                                           [](const RecentWindowSnap& a, const RecentWindowSnap& b) {
                                               return a.captured_ms < b.captured_ms;
                                           });
            if (oldest != recent_win_snaps_.end()) recent_win_snaps_.erase(oldest);
        }
        recent_win_snaps_.push_back(RecentWindowSnap{target, render::CachedDockSnapshot(std::move(snap)),
                                                    rect, was_max, now_ms});
    }

    void AgeDockSnapshots(double now_ms) {
        if (dock_genie_.IsActive()) return;
        const auto& settings = state_.settings;
        if (!settings.dock_enabled || settings.dock_minimize_effect == 0) {
            if (dock_genie_ready_) {
                dock_genie_.Shutdown();
                dock_genie_ready_ = false;
            }
            if (!settings.dock_enabled || !settings.dock_window_preview) {
                recent_win_snaps_.clear();
                return;
            }
        }
        std::erase_if(recent_win_snaps_, [](const RecentWindowSnap& e) { return !IsWindow(e.hwnd); });
        // Compress at most one older frame per heartbeat, leaving new captures ready for immediate use.
        for (const auto& e : recent_win_snaps_) if (e.snap.Packing()) return;
        for (auto& e : recent_win_snaps_) {
            if (now_ms - e.captured_ms >= 2000.0 && e.snap.CompactAsync()) break;
        }
    }

    void SampleForegroundWindowSnapshot(double now_ms) {
        if (!state_.settings.dock_enabled || state_.settings.dock_minimize_effect == 0 || dock_genie_.IsActive()) {
            fg_snap_in_caption_ = false;
            fg_snap_caption_hwnd_ = nullptr;
            return;
        }

        // NEVER poll PrintWindow on an active foreground app (calling PrintWindow on apps such as
        // AutoCAD synchronously repaints GDI/MFC/DirectX child toolbars and causes visible flicker).
        // Instead, take at most ONE passive read-only screen snapshot only when the pointer enters
        // the foreground window's top-right caption-button zone (minimize button area).
        HWND fg = GetForegroundWindow();
        if (!fg || fg == mount_.Hwnd() || IsIconic(fg) || !render::LiquidDockBarState::IsWindowLiveForActivation(fg)) {
            fg_snap_in_caption_ = false;
            fg_snap_caption_hwnd_ = nullptr;
            return;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == 0 || pid == GetCurrentProcessId()) {
            fg_snap_in_caption_ = false;
            fg_snap_caption_hwnd_ = nullptr;
            return;
        }
        if (!IsGenieCandidateWindow(fg)) {
            fg_snap_in_caption_ = false;
            fg_snap_caption_hwnd_ = nullptr;
            return;
        }

        POINT cur{};
        if (!GetCursorPos(&cur)) return;
        RECT ext{};
        if (!GetWindowRect(fg, &ext)) return;
        DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext));
        const UINT wdpi = GetDpiForWindow(fg);
        const float ds = (wdpi >= 72u && wdpi <= 480u) ? (static_cast<float>(wdpi) / 96.0f) : 1.0f;
        // Custom title bars (QQ, WeChat, Office) are taller and their buttons wider than the system's.
        const LONG cap_w = static_cast<LONG>(std::lround(240.0f * ds));
        const LONG cap_h = static_cast<LONG>(std::lround(56.0f * ds));
        const bool in_caption_corner =
            (cur.x >= ext.right - cap_w && cur.x <= ext.right &&
             cur.y >= ext.top && cur.y <= ext.top + cap_h);

        if (!in_caption_corner) {
            fg_snap_in_caption_ = false;
            fg_snap_caption_hwnd_ = nullptr;
            return;
        }
        if (fg_snap_in_caption_ && fg_snap_caption_hwnd_ == fg) {
            return;
        }
        fg_snap_in_caption_ = true;
        fg_snap_caption_hwnd_ = fg;
        // Per window, so minimising two windows one after the other still finds a fresh frame for each.
        if (const auto* recent = FindRecentSnap(fg); recent && (now_ms - recent->captured_ms) < 1500.0) return;
        if ((now_ms - last_fg_snap_ms_) < 250.0) return;
        last_fg_snap_ms_ = now_ms;

        render::DockWindowSnapshot snap;
        if (render::CaptureWindowSnapshotForDock(
                fg, snap, 1200, render::WindowCaptureMode::PassiveScreenOnly, mount_.Hwnd())) {
            RememberWindowSnap(fg, std::move(snap), IsZoomed(fg) != FALSE, now_ms);
        }
    }

    // 神奇效果 needs the window's picture from before it went down, and Windows only reports a minimise once
    // the window is already iconic. Besides the caption-corner capture above, the window just brought to the
    // front is captured once it settles, so Win+Down, the window menu or an app's own shortcut still find a
    // frame, and so does that window's minimised card in 窗口预览. A passive screen copy first; when an
    // always-on-top window (a pinned screenshot, a sticky note, a video PiP) covers part of it, the screen copy
    // would carry that window too, so it falls back to one PrintWindow(PW_RENDERFULLCONTENT) - once per
    // activation, never for a hung window. Found on the real desktop: a QQ window under a LumaShot pin never
    // got a frame and its minimise had no effect.
    void SampleSettledForegroundSnapshot(double now_ms, render::WindowCaptureMode mode =
            render::WindowCaptureMode::PreferScreenFallbackPrint) {
        if (!state_.settings.dock_enabled || session_locked_ || display_off_ || dock_genie_.IsActive()) return;
        if (state_.settings.dock_minimize_effect == 0 && !state_.settings.dock_window_preview) return;
        HWND fg = GetForegroundWindow();
        if (!fg || fg == mount_.Hwnd() || IsIconic(fg) || !IsWindowVisible(fg) ||
            !render::LiquidDockBarState::IsWindowLiveForActivation(fg) || !IsGenieCandidateWindow(fg)) {
            return;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == 0 || pid == GetCurrentProcessId()) return;
        if (const auto* recent = FindRecentSnap(fg); recent && (now_ms - recent->captured_ms) < 1500.0 &&
                                                     recent->was_maximized == (IsZoomed(fg) != FALSE) &&
                                                     FillsDockMonitor(recent->normal_rect) == FullscreenDockWindow(fg)) {
            return;
        }
        render::DockWindowSnapshot snap;
        // A tray restore can leave the surface occluded. Never send a synchronous
        // PrintWindow request to WeChat just because screen capture missed it.
        if (mode == render::WindowCaptureMode::PreferScreenFallbackPrint) {
            std::wstring image;
            DWORD owner_pid = 0;
            if (live::ResolveWindowProcess(fg, owner_pid, image) && IsWeChatProgram(image))
                mode = render::WindowCaptureMode::PassiveScreenOnly;
        }
        if (render::CaptureWindowSnapshotForDock(fg, snap, 1200, mode,
                                                 mount_.Hwnd())) {
            RememberWindowSnap(fg, std::move(snap), IsZoomed(fg) != FALSE, now_ms);
        }
    }

    // A frame taken before the foreground window was maximised or restored shows the old layout at the old place
    // (seen on the real desktop: a maximised QQ window flew down from its earlier, smaller frame). Once the new
    // size has settled (the maximise animation runs ~250 ms) it is taken again, one attempt per change.
    void ResampleForegroundOnZoomChange(double now_ms) {
        HWND fg = GetForegroundWindow();
        if (!fg || IsIconic(fg) || dock_genie_.IsActive()) {
            zoom_resample_hwnd_ = nullptr;
            return;
        }
        const bool zoomed = IsZoomed(fg) != FALSE;
        const auto* recent = FindRecentSnap(fg);
        if (!recent) { zoom_resample_hwnd_ = nullptr; return; }
        const bool fullscreen = FullscreenDockWindow(fg);
        if (recent->was_maximized == zoomed && FillsDockMonitor(recent->normal_rect) == fullscreen) {
            zoom_resample_hwnd_ = nullptr;
            return;
        }
        if (zoom_resample_hwnd_ != fg || zoom_resample_max_ != zoomed || zoom_resample_fullscreen_ != fullscreen) {
            zoom_resample_hwnd_ = fg;
            zoom_resample_max_ = zoomed;
            zoom_resample_fullscreen_ = fullscreen;
            zoom_resample_since_ms_ = now_ms;
            zoom_resample_done_ = false;
            return;
        }
        if (zoom_resample_done_ || (now_ms - zoom_resample_since_ms_) < 400.0) return;
        zoom_resample_done_ = true;
        SampleSettledForegroundSnapshot(now_ms);
    }

    // A window the Dock animates into: an app's top-level window, captioned or frameless. QQ, WeChat and other
    // custom-drawn title bars carry no WS_CAPTION yet are minimised by their own buttons all the same.
    bool IsGenieCandidateWindow(HWND w) const noexcept {
        if (!w) return false;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        const LONG_PTR st = GetWindowLongPtrW(w, GWL_STYLE);
        if ((ex & WS_EX_TOOLWINDOW) || (st & WS_CHILD)) return false;
        if ((st & WS_CAPTION) || (st & WS_MINIMIZEBOX)) return true;
        return live_data_.dock.FindItemIndexForHwnd(w) >= 0 ||
               (!GetWindow(w, GW_OWNER) && FullscreenDockWindow(w) &&
                !video::IsForegroundDesktopShell(w, mount_.Hwnd(), overlays_.OverlayHwnd(), GetCurrentProcessId()));
    }

    RECT ComputeWindowRestoreRect(HWND target, const RecentWindowSnap* cached) const noexcept {
        if (cached && (cached->normal_rect.right - cached->normal_rect.left) > 40 &&
            (cached->normal_rect.bottom - cached->normal_rect.top) > 40) {
            return cached->normal_rect;
        }
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (GetWindowPlacement(target, &wp)) {
            HMONITOR mon = MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(mon, &mi);
            const bool maxed = ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0) || (cached && cached->was_maximized);
            if (maxed) {
                return mi.rcWork;
            }
            RECT r = wp.rcNormalPosition;
            OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
            UINT dpi = GetDpiForWindow(target);
            if (dpi == 0) dpi = 96;
            const int border = MulDiv(7, static_cast<int>(dpi), 96);
            return RECT{r.left + border, r.top, r.right - border, r.bottom - border};
        }
        return RECT{200, 120, 1100, 760};
    }

    bool EnsureDockGenieReady() {
        if (dock_genie_ready_) return true;
        dock_genie_ready_ = dock_genie_.Initialize(GetModuleHandleW(nullptr));
        return dock_genie_ready_;
    }

    bool IsDockBarOccludedByOtherWindow(HWND ignore_hwnd) const noexcept {
        if (!mount_.Hwnd() || live_data_.dock.pill_rect.right <= live_data_.dock.pill_rect.left) return false;
        const POINT tl = mount_.ClientDipToScreenPx(POINT{
            static_cast<LONG>(std::floor(live_data_.dock.pill_rect.left)),
            static_cast<LONG>(std::floor(live_data_.dock.pill_rect.top))});
        const POINT br = mount_.ClientDipToScreenPx(POINT{
            static_cast<LONG>(std::ceil(live_data_.dock.pill_rect.right)),
            static_cast<LONG>(std::ceil(live_data_.dock.pill_rect.bottom))});
        const RECT dock_rc{tl.x, tl.y, br.x, br.y};
        if (dock_rc.right <= dock_rc.left || dock_rc.bottom <= dock_rc.top) return false;

        const DWORD self_pid = GetCurrentProcessId();
        for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
            if (w == mount_.Hwnd()) break; // Reached desktop layer; nothing above covers Dock.
            if (w == ignore_hwnd || !IsWindowVisible(w) || IsIconic(w)) continue;
            BOOL cloaked = FALSE;
            DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
            if (cloaked) continue;
            DWORD wpid = 0;
            GetWindowThreadProcessId(w, &wpid);
            if (wpid == 0 || wpid == self_pid) continue;
            wchar_t cls[64]{};
            GetClassNameW(w, cls, ARRAYSIZE(cls));
            if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
                _wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
                continue;
            }
            const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
            if ((ex & WS_EX_TOOLWINDOW) && (ex & WS_EX_TRANSPARENT)) continue;
            RECT wext{};
            if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &wext, sizeof(wext))) &&
                !GetWindowRect(w, &wext)) continue;
            RECT inter{};
            if (IntersectRect(&inter, &dock_rc, &wext)) {
                const int64_t dock_area = static_cast<int64_t>(dock_rc.right - dock_rc.left) *
                                          (dock_rc.bottom - dock_rc.top);
                const int64_t cover_area = static_cast<int64_t>(inter.right - inter.left) *
                                           (inter.bottom - inter.top);
                if (dock_area > 0 && cover_area * 100 >= dock_area * 65) {
                    return true;
                }
            }
        }
        return false;
    }

    void MinimizeWindowWithGenie(HWND target, int slot_idx, bool already_minimizing_from_os) {
        if (!target || !IsWindow(target)) return;
        const auto fx = static_cast<render::DockMinimizeEffect>(state_.settings.dock_minimize_effect);
        // Skip Genie when disabled, Dock hidden, target is hung, or OS-initiated minimize happens
        // while the Dock itself is buried underneath another maximized app (e.g. AutoCAD).
        // A Dock tucked away by 智能隐藏 / 自动隐藏 (a maximised window hides it) slides up to take the window,
        // as on the Mac, instead of the effect silently not playing.
        const bool dock_hidden = dock_bar_reveal_ <= 0.05f;
        const auto* before_minimize = FindRecentSnap(target);
        const bool from_fullscreen = (before_minimize && FillsDockMonitor(before_minimize->normal_rect)) ||
                                     FullscreenDockWindow(target);
        const bool can_reveal = state_.settings.dock_hide_mode != 0 && !interaction_.side_drawer_open &&
                                state_.settings.active_scene != model::DesktopScene::Present;
        if (fx == render::DockMinimizeEffect::Off || !state_.settings.dock_enabled || !mount_.Hwnd() ||
            (dock_hidden && !can_reveal) || IsHungAppWindow(target) ||
            (already_minimizing_from_os && !from_fullscreen && !edge_dock_.Window() &&
             IsDockBarOccludedByOtherWindow(target))) {
            if (!already_minimizing_from_os) ShowWindowAsync(target, SW_MINIMIZE);
            return;
        }
        const double now_ms = NowAnimMs();
        render::DockWindowSnapshot snap;
        bool have_snap = false;
        if (edge_dock_.Window() && before_minimize && before_minimize->snap.Valid()) {
            snap = before_minimize->snap.Restore();
            have_snap = snap.Valid();
        } else if (!IsIconic(target) && render::CaptureWindowSnapshotForDock(
                                     target, snap, 1280,
                                     render::WindowCaptureMode::PreferScreenFallbackPrint,
                                     mount_.Hwnd())) {
            RememberWindowSnap(target, snap, IsZoomed(target) != FALSE, now_ms);
            have_snap = true;
        } else if (auto* cached = FindRecentSnap(target); cached && cached->snap.Valid()) {
            snap = cached->snap.Restore();
            have_snap = snap.Valid();
            // A frame from before a maximise / restore still flies from where the window really was.
            WINDOWPLACEMENT place{sizeof(place)};
            if (IsIconic(target) && GetWindowPlacement(target, &place) &&
                ((place.flags & WPF_RESTORETOMAXIMIZED) != 0) != cached->was_maximized) {
                snap.screen_rect = ComputeWindowRestoreRect(target, nullptr);
            }
        }

        if (!have_snap || !EnsureDockGenieReady()) {
            if (!already_minimizing_from_os) ShowWindowAsync(target, SW_MINIMIZE);
            return;
        }

        if (dock_hidden) {
            dock_bar_should_hide_ = false;
            dock_bar_last_reveal_touch_ms_ = now_ms + 900.0;   // stays up while the window flies in
            StartAnimClock();
        }
        if (slot_idx < 0) slot_idx = live_data_.dock.FindItemIndexForHwnd(target);
        const RECT slot_rect = DockItemScreenRectPx(slot_idx, /*resting=*/dock_hidden);
        const RECT src_rect = snap.screen_rect;
        suppress_genie_hwnd_ = target;
        suppress_genie_until_ms_ = now_ms + 750.0;

        if (dock_genie_.Start(snap, src_rect, slot_rect, /*reverse=*/false, fx, [this, target]() {
                if (IsWindow(target) && !IsIconic(target)) {
                    ShowWindowAsync(target, SW_MINIMIZE);
                }
                InvalidateDockBar();
            }, state_.settings.dock_position)) {
            if (!already_minimizing_from_os) {
                // Use non-blocking ShowWindowAsync so a busy target (e.g. CAD/modal dialog) never
                // stalls the desktop host UI thread or freezes the Genie overlay.
                ShowWindowAsync(target, SW_SHOWMINNOACTIVE);
            }
            StartAnimClock();
        } else if (!already_minimizing_from_os) {
            ShowWindowAsync(target, SW_MINIMIZE);
        }
    }

    void RestoreWindowWithGenie(HWND target, int slot_idx, HWND source = nullptr) {
        if (!source) source = DockActionSource();
        if (!target || !IsWindow(target)) return;
        const auto fx = static_cast<render::DockMinimizeEffect>(state_.settings.dock_minimize_effect);
        auto* cached = FindRecentSnap(target);
        if (fx == render::DockMinimizeEffect::Off || !state_.settings.dock_enabled || !mount_.Hwnd() ||
            !cached || !cached->snap.Valid() || !EnsureDockGenieReady()) {
            ActivateWindowReliably(target, source);
            return;
        }

        if (slot_idx < 0) slot_idx = live_data_.dock.FindItemIndexForHwnd(target);
        const RECT slot_rect = DockItemScreenRectPx(slot_idx);
        const RECT dst_rect = ComputeWindowRestoreRect(target, cached);
        const render::DockWindowSnapshot snap = cached->snap.Restore();
        if (!snap.Valid()) {
            ActivateWindowReliably(target, source);
            return;
        }
        suppress_genie_hwnd_ = target;
        suppress_genie_until_ms_ = NowAnimMs() + 750.0;

        if (dock_genie_.Start(snap, dst_rect, slot_rect, /*reverse=*/true, fx, [this, target, source]() {
                const HWND current = DockActionSource();
                if (!current || current == target || current == source)
                    ActivateWindowReliably(target, source);
                RefreshLiquidDockBar(true, false);
            }, state_.settings.dock_position)) {
            StartAnimClock();
        } else {
            ActivateWindowReliably(target, source);
        }
    }

    static bool EndsWithNoCase(std::wstring_view s, std::wstring_view suffix) noexcept {
        return s.size() >= suffix.size() &&
               _wcsnicmp(s.data() + s.size() - suffix.size(), suffix.data(), suffix.size()) == 0;
    }

    // Programs and shortcuts dropped on the Dock are pinned, whatever icon they land on.
    static bool IsAppLikePath(std::wstring_view p) noexcept {
        return EndsWithNoCase(p, L".exe") || EndsWithNoCase(p, L".lnk") || EndsWithNoCase(p, L".url") ||
               EndsWithNoCase(p, L".appref-ms");
    }

    // An app icon that can take files (as on the Mac): an exe or a shortcut, a packaged app, or a running app.
    static bool DockItemOpensFiles(const render::DockBarItem& item) noexcept {
        if (item.kind != render::DockBarItemKind::App || item.is_ghost) return false;
        return EndsWithNoCase(item.launch_path, L".exe") || EndsWithNoCase(item.launch_path, L".lnk") ||
               !item.aumid.empty() || !item.windows.empty();
    }

    static std::wstring DockOpenWithLabel(const render::DockBarItem& item) {
        wchar_t buf[256]{};
        swprintf_s(buf, l10n::Get(l10n::StringId::DockOpenWithFormat).c_str(), item.title.c_str());
        return buf;
    }

    // One command-line argument the way CommandLineToArgvW reads it back.
    static std::wstring QuoteCommandArgument(const std::wstring& arg) {
        std::wstring out = L"\"";
        size_t slashes = 0;
        for (const wchar_t ch : arg) {
            if (ch == L'\\') { ++slashes; continue; }
            out.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            out.push_back(ch);
        }
        out.append(slashes * 2, L'\\');
        out.push_back(L'"');
        return out;
    }

    void DropPathsOnDockApp(const std::wstring& key, const std::vector<std::wstring>& paths) {
        if (paths.empty()) return;
        if (std::all_of(paths.begin(), paths.end(), [](const std::wstring& p) { return IsAppLikePath(p); })) {
            PinPathsToDock(paths);
            return;
        }
        const int idx = live_data_.dock.FindItemIndexByKey(key);
        if (idx < 0 || static_cast<size_t>(idx) >= live_data_.dock.items.size()) return;
        auto& item = live_data_.dock.items[static_cast<size_t>(idx)];
        item.bounce_start_ms = NowAnimMs();
        StartAnimClock();
        InvalidateDockBar();
#ifdef PULSE_DESKTOP_DRAG_TEST
        std::wstring rec = L"open-with:" + (item.launch_path.empty() ? key : item.launch_path);
        for (const auto& p : paths) rec += L"|" + p;
        test_dock_activations_.push_back(std::move(rec));
#else
        if (!LaunchDockAppWithFiles(item, paths)) ShowInfoToast(l10n::Get(l10n::StringId::DockOpenWithFailed));
#endif
    }

    static bool ResolveShortcut(const std::wstring& lnk, std::wstring& target, std::wstring& args) {
        using Microsoft::WRL::ComPtr;
        ComPtr<IShellLinkW> link;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
        ComPtr<IPersistFile> file;
        if (FAILED(link.As(&file)) || FAILED(file->Load(lnk.c_str(), STGM_READ))) return false;
        wchar_t path[MAX_PATH * 2]{};
        wchar_t arg_buf[INFOTIPSIZE]{};
        if (FAILED(link->GetPath(path, ARRAYSIZE(path), nullptr, SLGP_RAWPATH)) || !path[0]) return false;
        wchar_t expanded[MAX_PATH * 2]{};
        const DWORD n = ExpandEnvironmentStringsW(path, expanded, ARRAYSIZE(expanded));
        target = (n > 0 && n <= ARRAYSIZE(expanded)) ? expanded : path;
        if (SUCCEEDED(link->GetArguments(arg_buf, ARRAYSIZE(arg_buf)))) args = arg_buf;
        return true;
    }

    static bool ActivatePackagedAppForFiles(const std::wstring& aumid, const std::vector<std::wstring>& paths) {
        using Microsoft::WRL::ComPtr;
        std::vector<PIDLIST_ABSOLUTE> pidls;
        for (const auto& p : paths) {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) pidls.push_back(pidl);
        }
        bool ok = false;
        ComPtr<IShellItemArray> items;
        std::vector<PCIDLIST_ABSOLUTE> ids(pidls.begin(), pidls.end());
        if (!ids.empty() &&
            SUCCEEDED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()), ids.data(), &items))) {
            ComPtr<IApplicationActivationManager> mgr;
            if (SUCCEEDED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER,
                                           IID_PPV_ARGS(&mgr)))) {
                DWORD pid = 0;
                ok = SUCCEEDED(mgr->ActivateForFile(aumid.c_str(), items.Get(), L"open", &pid));
            }
        }
        for (auto* pidl : pidls) CoTaskMemFree(pidl);
        return ok;
    }

    static std::wstring ProcessImageOfWindow(HWND hwnd) {
        DWORD pid = 0;
        if (!hwnd || !GetWindowThreadProcessId(hwnd, &pid) || pid == 0) return {};
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc) return {};
        wchar_t path[MAX_PATH * 2]{};
        DWORD len = ARRAYSIZE(path);
        std::wstring out;
        if (QueryFullProcessImageNameW(proc, 0, path, &len)) out.assign(path, len);
        CloseHandle(proc);
        return out;
    }

    // 拖到程序坞的应用上 = 用它打开: the exe gets the files as arguments; a packaged app gets them through
    // its file activation; a running app without either is found through its window's process.
    static bool LaunchDockAppWithFiles(const render::DockBarItem& item, const std::vector<std::wstring>& paths) {
        std::wstring exe;
        std::wstring args;
        if (EndsWithNoCase(item.launch_path, L".exe")) {
            exe = item.launch_path;
        } else if (EndsWithNoCase(item.launch_path, L".lnk")) {
            if (!ResolveShortcut(item.launch_path, exe, args) || !EndsWithNoCase(exe, L".exe")) {
                exe.clear();
                args.clear();
            }
        }
        if (exe.empty() && !item.aumid.empty() && ActivatePackagedAppForFiles(item.aumid, paths)) return true;
        if (exe.empty()) {
            for (HWND h : item.windows) {
                const std::wstring image = ProcessImageOfWindow(h);
                if (!image.empty() && !EndsWithNoCase(image, L"\\ApplicationFrameHost.exe")) { exe = image; break; }
            }
        }
        if (exe.empty() || !EndsWithNoCase(exe, L".exe")) return false;
        for (const auto& p : paths) {
            if (!args.empty()) args.push_back(L' ');
            args += QuoteCommandArgument(p);
        }
        LaunchDetached(exe, args, std::filesystem::path(exe).parent_path().wstring());
        return true;
    }

    // The wheel over a running app's Dock icon steps through its windows (down: next, up: previous).
    // Returns whether the icon took the wheel.
    bool CycleDockAppWindows(size_t idx, int wheel_delta) {
        if (idx >= live_data_.dock.items.size()) return false;
        const auto& item = live_data_.dock.items[idx];
        if (item.kind != render::DockBarItemKind::App || item.windows.empty()) return false;
#ifdef PULSE_DESKTOP_DRAG_TEST
        const std::vector<HWND> wins = item.windows;   // fixtures use stand-in handles
#else
        std::vector<HWND> wins;
        for (HWND h : item.windows)
            if (render::LiquidDockBarState::IsWindowLiveForActivation(h)) wins.push_back(h);
        if (wins.empty()) return false;
#endif
        if (dock_wheel_key_ != item.key) {
            dock_wheel_key_ = item.key;
            dock_wheel_accum_ = 0;
            dock_wheel_pos_ = -1;
#ifndef PULSE_DESKTOP_DRAG_TEST
            const HWND fg = GetForegroundWindow();
            for (size_t i = 0; i < wins.size(); ++i)
                if (wins[i] == fg) dock_wheel_pos_ = static_cast<int>(i);
#endif
        }
        dock_wheel_accum_ += wheel_delta;
        if (std::abs(dock_wheel_accum_) < WHEEL_DELTA) return true;   // fine touchpad steps add up first
        const int step = dock_wheel_accum_ < 0 ? 1 : -1;
        dock_wheel_accum_ = 0;
        const int n = static_cast<int>(wins.size());
        dock_wheel_pos_ = dock_wheel_pos_ < 0 ? (step > 0 ? 0 : n - 1) : ((dock_wheel_pos_ + step) % n + n) % n;
        const HWND target = wins[static_cast<size_t>(dock_wheel_pos_)];
#ifdef PULSE_DESKTOP_DRAG_TEST
        test_dock_activations_.push_back(L"cycle:" + std::to_wstring(dock_wheel_pos_));
        (void)target;
#else
        ActivateWindowReliably(target);
#endif
        return true;
    }

    // 窗口预览: the running app under the pointer whose windows may be previewed now (-1 for none).
    // `blocked` tells a press, a drag, a menu or a stack apart from simply pointing elsewhere.
    int DockPreviewTargetIndex(bool* blocked = nullptr) const {
        const bool busy = session_locked_ || display_off_ || interaction_.side_drawer_open ||
                          state_.settings.active_scene == model::DesktopScene::Present ||
                          interaction_.dock_bar_drag.active || dock_bar_pressed_idx_ >= 0 || dock_bar_resizing_ ||
                          dock_sys_pressed_ ||
                          (overlays_.IsOpen() && overlays_.ActiveKind() != overlays::OverlayKind::ToastCapsule &&
                           overlays_.ActiveKind() != overlays::OverlayKind::DockVolumeOsd) ||
                          dock_stack_.IsOpen() || interaction_.dragging_items ||
                          interaction_.drop_hint_visible;
        if (blocked) *blocked = busy;
        if (busy || !state_.settings.dock_enabled || !state_.settings.dock_window_preview) return -1;
        if (!dock_bar_pointer_inside_ || dock_bar_reveal_ <= 0.35f || TargetDockReveal() < 0.85f) return -1;
        const int idx = dock_bar_hovered_idx_;
        if (idx < 0 || static_cast<size_t>(idx) >= live_data_.dock.items.size()) return -1;
        const auto& it = live_data_.dock.items[static_cast<size_t>(idx)];
        if (it.kind != render::DockBarItemKind::App || it.is_ghost || it.windows.empty()) return -1;
        return idx;
    }

    std::vector<HWND> DockPreviewWindows(const render::DockBarItem& item) const {
#ifdef PULSE_DESKTOP_DRAG_TEST
        return item.windows;   // fixtures use stand-in handles
#else
        std::vector<HWND> wins;
        for (HWND h : item.windows)
            if (render::LiquidDockBarState::IsWindowLiveForActivation(h)) wins.push_back(h);
        return wins;
#endif
    }

    bool PointerOverDockPreview() const {
#ifdef PULSE_DESKTOP_DRAG_TEST
        return test_pointer_over_preview_;
#else
        POINT cur{};
        return GetCursorPos(&cur) && dock_preview_.KeepsHoverAtScreenPoint(cur);
#endif
    }

    void SyncDockPreviewTip() {
        // An external name tip and the preview own their windows. Preserve any
        // pending motion damage without expanding it to the entire bar.
        if (interaction_.external_dock_name_tip) SyncDockNameTip();
        else InvalidateDockBar();
    }

    bool ShowDockPreview(size_t idx, bool picker = false) {
        overlays::dock_trace::Scope open_time(overlays::dock_trace::Stage::Open);
        if (idx >= live_data_.dock.items.size()) return false;
        const auto& item = live_data_.dock.items[idx];
        overlays::DockWindowPreviewRequest rq;
        rq.key = item.key;
        rq.windows = DockPreviewWindows(item);
        if (rq.windows.empty()) return false;
        const overlays::DockStackRequest geo = BuildDockStackRequest(idx);
        rq.icon_screen = geo.icon_screen;

        rq.work_screen = geo.work_screen;
        rq.scale = geo.scale;
        rq.dock_edge = geo.dock_edge;
        rq.dark = geo.dark;
        rq.accent_argb = EffectiveAccentArgb();
        // A minimised window's card shows the frame captured before it went down (the 神奇效果 snapshot).
        rq.snapshot_fn = [this](HWND h, overlays::DockPreviewImage& out) {
            const RecentWindowSnap* recent = FindRecentSnap(h);
            return recent && recent->snap.ShareTo(out.width, out.height, out.shared);
        };
#ifdef PULSE_DESKTOP_DRAG_TEST
        rq.headless = true;
#endif
        const std::wstring key = item.key, hover_key = rq.key;
        dock_preview_.SetActivateHandler([this, key, hover_key](HWND h) {
            dock_preview_hover_.Dismissed(hover_key);
#ifdef PULSE_DESKTOP_DRAG_TEST
            test_dock_activations_.push_back(L"preview:" + std::to_wstring(reinterpret_cast<uintptr_t>(h)));
#else
            if (IsIconic(h)) RestoreWindowWithGenie(h, live_data_.dock.FindItemIndexByKey(key));
            else ActivateWindowReliably(h);
#endif
        });
        dock_preview_.SetCloseHandler([this](HWND h) {
#ifdef PULSE_DESKTOP_DRAG_TEST
            test_dock_activations_.push_back(L"preview-close:" + std::to_wstring(reinterpret_cast<uintptr_t>(h)));
#else
            PostMessageW(h, WM_CLOSE, 0, 0);
#endif
        });
        const bool shown = picker ? dock_preview_.ShowPicker(rq) : dock_preview_.Show(rq);
        if (shown) SyncDockPreviewTip();
        return shown;
    }

    void DismissDockPreview() {
        if (!dock_preview_.IsOpen() && !dock_preview_hover_.NeedsTick()) {
            SetDockPreviewTimer(false);
            return;
        }
        const int idx = dock_bar_hovered_idx_;
        const std::wstring key = (idx >= 0 && static_cast<size_t>(idx) < live_data_.dock.items.size())
            ? live_data_.dock.items[static_cast<size_t>(idx)].key : dock_preview_hover_.Shown();
        dock_preview_.Close();
        dock_preview_hover_.Dismissed(key);
        SetDockPreviewTimer(false);
    }

    bool DockInputUnderPointer(POINT& screen) const {
        HWND hit = GetCursorPos(&screen) ? WindowFromPoint(screen) : nullptr;
        return hit && (hit == mount_.Hwnd() || IsChild(mount_.Hwnd(), hit));
    }

    void SetDockPreviewTimer(bool needed) {
        HWND hwnd = mount_.Hwnd();
        if (!hwnd || needed == dock_preview_timer_armed_) return;
        if (needed) {
            dock_preview_timer_armed_ = SetTimer(hwnd, kTimerDockPreview, 40, nullptr) != 0;
        } else {
            KillTimer(hwnd, kTimerDockPreview);
            dock_preview_timer_armed_ = false;
        }
    }

    // Start dwell on the input hit, not on the next animation frame. The short timer also
    // observes a stationary pointer (or the gap to the open preview) without frame traffic.
    void TickDockPreview(uint64_t now) {
        overlays::dock_trace::Scope preview_time(overlays::dock_trace::Stage::Preview);
        if (dock_preview_.IsPickerOpen()) return;
        if (!dock_preview_hover_.Shown().empty() && !dock_preview_.IsOpen()) {
            dock_preview_hover_.Dismissed(dock_preview_hover_.Shown());   // its last window was closed from it
        }
        bool blocked = false;
        int idx = DockPreviewTargetIndex(&blocked);
        if (blocked) {
            DismissDockPreview();
            return;
        }
        // Flow and the regular Dock both preview the complete group from the icon.
        // The preview preference never selects an inline row or changes hit geometry.
        const std::wstring key = idx >= 0 ? live_data_.dock.items[static_cast<size_t>(idx)].key : std::wstring{};
        switch (dock_preview_hover_.Update(key, dock_preview_.IsOpen() && PointerOverDockPreview(), now,
                                          dock_bar_reveal_ >= 0.85f)) {
        case overlays::DockPreviewHover::Action::Show: {
            POINT screen{};
            // An ordinary foreground window may move over a stationary Dock icon during dwell.
            if (idx < 0 || (mount_.Hwnd() && !DockInputUnderPointer(screen)) || !ShowDockPreview(static_cast<size_t>(idx))) {
                dock_preview_.Close();
                dock_preview_hover_.Dismissed(key);
            }
            break;
        }
        case overlays::DockPreviewHover::Action::Close:
            dock_preview_.HideAfterHover();
            SyncDockPreviewTip();
            break;
        default:
            break;
        }

        SetDockPreviewTimer(dock_preview_hover_.NeedsTick());
    }



    void PinPathsToDock(const std::vector<std::wstring>& raw_paths) {
        if (raw_paths.empty()) return;
        const model::RectI wa = DockWorkAreaClient();
        const model::RectI old_dmg = live_data_.dock.DamageRect(wa);
        if (state_.settings.dock_pinned_paths.empty()) {
            state_.settings.dock_pinned_paths = render::LiquidDockBarState::DiscoverDefaultPinnedApps();
        }
        auto to_lower = [](std::wstring s) {
            for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
            return s;
        };
        int added = 0;
        for (const auto& raw : raw_paths) {
            if (raw.empty()) continue;
            const std::wstring norm = render::LiquidDockBarState::NormalizePathForPin(raw);
            if (norm.empty()) continue;
            const std::wstring key = to_lower(norm);
            bool exists = false;
            for (const auto& existing : state_.settings.dock_pinned_paths) {
                if (to_lower(existing) == key) { exists = true; break; }
            }
            if (!exists) {
                state_.settings.dock_pinned_paths.push_back(norm);
                ++added;
            }
        }
        state_.settings.dock_enabled = true;
        RefreshLiquidDockBar(false, false);
        SaveModel();
        InvalidateDockBar(old_dmg);
        ShowUndoToast(added > 0 ? L"已固定到程序坞（原文件保留）" : L"已在程序坞中");
    }

    void PinOrUnpinDockPath(const std::wstring& path, bool pin,
                            const std::wstring& fallback_key = {},
                            bool show_toast = true) {
        if (path.empty() && fallback_key.empty()) return;
        const model::RectI wa = DockWorkAreaClient();
        const model::RectI old_dmg = live_data_.dock.DamageRect(wa);
        if (state_.settings.dock_pinned_paths.empty()) {
            state_.settings.dock_pinned_paths = render::LiquidDockBarState::DiscoverDefaultPinnedApps();
        }
        auto to_lower = [](std::wstring s) {
            for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
            return s;
        };
        const std::wstring key = to_lower(path);
        const std::wstring fkey = to_lower(fallback_key);
        auto it = std::find_if(state_.settings.dock_pinned_paths.begin(),
                               state_.settings.dock_pinned_paths.end(),
                               [&](const std::wstring& s) {
                                   const std::wstring sl = to_lower(s);
                                   if (!key.empty() && sl == key) return true;
                                   if (!fkey.empty() && sl == fkey) return true;
                                   const std::wstring resolved = to_lower(render::LiquidDockBarState::NormalizePathForPin(s));
                                   return (!key.empty() && resolved == key) || (!fkey.empty() && resolved == fkey);
                               });
        bool mutated = false;
        if (pin) {
            const std::wstring to_add = !path.empty() ? path : fallback_key;
            if (it == state_.settings.dock_pinned_paths.end() && !to_add.empty()) {
                state_.settings.dock_pinned_paths.push_back(to_add);
                mutated = true;
            }
        } else {
            if (it != state_.settings.dock_pinned_paths.end()) {
                state_.settings.dock_pinned_paths.erase(it);
                mutated = true;
            }
        }
        RefreshLiquidDockBar(false, false);
        SaveModel();
        SyncSettingsToPlugin();
        InvalidateDockBar(old_dmg);
        StartAnimClock();
        if (mutated && show_toast) {
            ShowUndoToast(pin ? L"已固定到程序坞" : L"已从程序坞移除（原文件保留）");
        }
    }

    bool IsAppDrawerItemPinnedToDock(const model::AppDrawerRawItem& raw) const {
        const auto& pins = state_.settings.dock_pinned_paths.empty()
                               ? render::LiquidDockBarState::DiscoverDefaultPinnedApps()
                               : state_.settings.dock_pinned_paths;
        auto to_lower = [](std::wstring s) {
            for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
            return s;
        };
        const std::wstring target_low = to_lower(raw.target_path);
        const std::wstring uri_low = to_lower(raw.launch_uri);
        const std::wstring aumid_low = to_lower(raw.aumid);
        for (const auto& s : pins) {
            const std::wstring sl = to_lower(s);
            const std::wstring resolved = to_lower(render::LiquidDockBarState::NormalizePathForPin(s));
            auto match = [&](const std::wstring& k) {
                return !k.empty() && (sl == k || resolved == k);
            };
            if (match(target_low) || match(uri_low) || match(aumid_low)) return true;
        }
        return false;
    }

    void EnsureAppDrawerInitialized() {
        if (app_drawer_state_loaded_) return;
        app_drawer_state_loaded_ = true;
        model::AppDrawerState loaded{};
        const std::wstring state_path = model::DefaultAppDrawerStateFilePath(mount::DefaultLayoutStateFilePath());
        if (model::LoadAppDrawerStateFile(state_path, loaded)) {
            overlays_.SetAppDrawerState(loaded);
        }
    }

    void OpenDockAppDrawerForItem(int dock_idx, bool force_refresh = false) {
        dock_stack_.Close(/*animate=*/false);
        EnsureAppDrawerInitialized();
        const bool has_cache = app_drawer_scanner_.HasCachedApps();
        if (has_cache && !force_refresh) {
            overlays_.SetAppDrawerApps(app_drawer_scanner_.CachedApps(), false);
        }
        const bool started_scan = app_drawer_scanner_.RequestScan(mount_.Hwnd(), kMsgAppDrawerScanReady, force_refresh);
        if (started_scan && (!has_cache || force_refresh)) {
            overlays_.SetAppDrawerApps(has_cache ? app_drawer_scanner_.CachedApps() : std::vector<model::AppDrawerRawItem>{},
                                       true);
        }

        const RECT wa_dip = DockWorkAreaScreen();
        RECT anchor = wa_dip;
        if (dock_idx >= 0 && static_cast<size_t>(dock_idx) < live_data_.dock.items.size()) {
            const model::RectI rc = DockItemClientRect(dock_idx);
            POINT tl{rc.x, rc.y};
            POINT br{rc.right(), rc.bottom()};
            mount_.ClientToScreenDip(&tl);
            mount_.ClientToScreenDip(&br);
            anchor = RECT{tl.x, tl.y, std::max(tl.x + 1, br.x), std::max(tl.y + 1, br.y)};
        } else {
            // Fallback anchor centered above bottom edge if icon index unavailable
            const int mid_x = (wa_dip.left + wa_dip.right) / 2;
            anchor = RECT{mid_x - 24, wa_dip.bottom - 64, mid_x + 24, wa_dip.bottom - 16};
        }

        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.SetBeautifySettings(state_.settings);
        overlays_.SetDockPanelLightInk(state_.settings.dark_mode);
        overlays_.OpenDockAppDrawer(wa_dip, anchor, state_.settings.dock_position);
        SyncOverlayInteractionFlags();
    }

    void ReorderOrInsertDockPin(const std::wstring& path, int target_slot) {
        if (path.empty()) return;
        const model::RectI wa = DockWorkAreaClient();
        const model::RectI old_dmg = live_data_.dock.DamageRect(wa);
        if (state_.settings.dock_pinned_paths.empty()) {
            state_.settings.dock_pinned_paths = render::LiquidDockBarState::DiscoverDefaultPinnedApps();
        }
        auto to_lower = [](std::wstring s) {
            for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
            return s;
        };
        const std::wstring key = to_lower(path);
        auto& pins = state_.settings.dock_pinned_paths;
        auto it = std::find_if(pins.begin(), pins.end(), [&](const std::wstring& s) { return to_lower(s) == key; });
        std::wstring entry = path;
        if (it != pins.end()) {
            entry = *it;
            pins.erase(it);
        }
        const int clamped = std::clamp(target_slot, 0, static_cast<int>(pins.size()));
        pins.insert(pins.begin() + clamped, std::move(entry));
        RefreshLiquidDockBar(false, false);
        SaveModel();
        InvalidateDockBar(old_dmg);
    }

    static bool IsCurrentProcessElevated() noexcept {
        static const bool elevated = []() {
            HANDLE tok = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
            TOKEN_ELEVATION te{};
            DWORD bytes = 0;
            const bool ok = GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &bytes) != FALSE;
            CloseHandle(tok);
            return ok && te.TokenIsElevated != 0;
        }();
        return elevated;
    }

    HWND DockActionSource() const noexcept {
        const HWND fg = GetForegroundWindow();
        return fg && host::DockAppHandoff::Pid(fg) != GetCurrentProcessId() ? fg : last_external_fg_hwnd_;
    }

    void ActivateWindowReliably(HWND target, HWND source = nullptr) {
        dock_handoff_.Select(target, source ? source : DockActionSource(), GetTickCount64());
    }

    // 台前调度 (host/stage): on or off as the settings say, and kept in step with the windows.
    void ApplyStageSettings() {
        stage::StageOptions o;
        o.auto_hide = state_.settings.stage_auto_hide;
        o.fullscreen = static_cast<stage::FullscreenReveal>(std::min<uint8_t>(state_.settings.stage_fullscreen_reveal, 2));
        o.dark = state_.settings.dark_mode;
        o.right_side = state_.settings.dock_enabled && state_.settings.dock_position == 1;   // the Dock has the left edge
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        o.work = mi.rcWork;
        o.scale = std::max(1.0f, mount_.DipScale());
        o.seats = std::clamp<size_t>(state_.settings.stage_seats, 1, stage::StageModel::kMaxSeats);
        o.strip_apps = state_.settings.stage_strip_apps;
        o.glass = true;   // the stage bar on the desktop's Liquid Glass, with the user's glass settings
        o.glass_cfg = render::MakeTileGlassConfig(state_.settings, 14.0f);
        stage_.SetOptions(o);
        stage_.SetExcluded(state_.settings.stage_excluded_apps, GetTickCount64());
        const bool was_on = stage_.Enabled();
        stage_.SetEnabled(state_.settings.stage_manager && (stage_auto_start_ || stage_turned_on_), DockMonitorPx(), GetTickCount64());
        if (stage_.Enabled() != was_on && mount_.Hwnd()) {   // reflow loose icons and widgets around the strip
            RecomputeLayout();
            renderer_.InvalidateAll();
        }
        RefreshStageGlassWallpaper();
        KickStageTimer();
    }
    // The stage bar's glass bends the wallpaper behind it: the strip gets the renderer's quarter-size copy whenever
    // that copy is replaced (a new wallpaper, theme or screen).
    void RefreshStageGlassWallpaper() {
        if (!stage_.Enabled()) return;
        const auto& bd = renderer_.Backdrop();
        const auto& px = bd.QuarterPixels();
        if (px.data() == stage_glass_px_ && px.size() == stage_glass_size_) return;
        stage_glass_px_ = px.data();
        stage_glass_size_ = px.size();
        std::shared_ptr<stage::StageImage> img;
        const uint32_t w = bd.QuarterWidth(), h = bd.QuarterHeight();
        if (w && h && px.size() >= static_cast<size_t>(w) * h * 4u) {
            img = std::make_shared<stage::StageImage>();
            img->width = static_cast<int>(w);
            img->height = static_cast<int>(h);
            img->bgra.resize(static_cast<size_t>(w) * h);
            std::memcpy(img->bgra.data(), px.data(), img->bgra.size() * 4u);
        }
        const model::RectI m = PrimaryMonitorPx();   // the renderer maps its wallpaper onto the primary monitor
        stage_.SetGlassWallpaper(std::move(img), RECT{m.x, m.y, m.x + m.w, m.y + m.h});
    }
    // 神奇效果's last frame of a window, for a card whose window was covered when it left.
    bool StageSnapshotFallback(HWND w, stage::StageImage& out) {
        const auto* recent = FindRecentSnap(w);
        return recent && out.UseWindowSnapshot(recent->snap);
    }
    void SyncStage() {
        if (!stage_.Enabled() || session_locked_) return;
        RefreshStageGlassWallpaper();
        stage_.Sync(GetTickCount64());
        KickStageTimer();
    }
    void KickStageTimer() {
        if (stage_.NeedsTick() && mount_.Hwnd()) SetTimer(mount_.Hwnd(), kTimerStage, 50, nullptr);
    }

    // A chat's notification (WeChat, QQ…) knows the app, not its window. A running app is brought up the way its
    // own tray icon would: starting its exe again is no way to reach it — WeChat 4 answers a second start with a
    // fresh sign-in window for another account, QQ likewise. Only an app that is not running is started.
    void OpenRunningAppOrLaunch(const std::wstring& exe_path) {
        int score = 0;
        const HWND win = live::FindDockTrayAppWindow(0, exe_path, &score);
        if (win && score >= 2) {   // a window of it on screen (or minimised)
            ActivateWindowReliably(win);
            return;
        }
        if (OpenFromItsTrayIcon(exe_path)) return;   // its tray icon's click: the app shows its own main window
        if (win) {   // hidden in the tray with no icon we can click: its hidden main window
            ShowWindowAsync(win, SW_SHOW);
            ActivateWindowReliably(win);
            return;
        }
        if (IsExeRunning(exe_path)) return;   // running with nothing to show: never a second instance
        LaunchFromDock(exe_path);
    }

    // An app living in the tray (WeChat, QQ… closed to it): open it as a click on its tray icon would.
    bool OpenFromItsTrayIcon(const std::wstring& exe_path) {
        if (exe_path.empty()) return false;
        const std::wstring want = ToLowerCopy(exe_path);
        const std::wstring want_file = ToLowerCopy(std::filesystem::path(exe_path).filename().wstring());
        for (const auto& t : live_data_.dock.sys_snap.tray_apps) {
            if (t.exe_path.empty()) continue;
            if (ToLowerCopy(t.exe_path) != want && ToLowerCopy(std::filesystem::path(t.exe_path).filename().wstring()) != want_file)
                continue;
            POINT scr{};
            GetCursorPos(&scr);
            return live::ActivateDockTrayApp(t, false, scr);
        }
        return false;
    }

    static std::wstring ToLowerCopy(std::wstring s) {
        for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
        return s;
    }

    static bool IsExeRunning(const std::wstring& exe_path) noexcept {
        const std::wstring want_file = ToLowerCopy(std::filesystem::path(exe_path).filename().wstring());
        bool found = false;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return false;
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
            found = ToLowerCopy(pe.szExeFile) == want_file;
        CloseHandle(snap);
        return found;
    }

    void LaunchFromDock(const std::wstring& path, const std::wstring& args = {}, HWND source = nullptr) {
        if (path.empty()) return;
        auto receipt = dock_handoff_.Begin(source ? source : DockActionSource(), GetTickCount64());
        LaunchDetached(path, args, {}, std::move(receipt));
    }

    static bool SupportsNewWindowArg(const std::wstring& path) noexcept {
        const size_t slash = path.find_last_of(L"\\/");
        const std::wstring file = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
        for (const wchar_t* name : {L"chrome.exe", L"msedge.exe", L"brave.exe", L"vivaldi.exe", L"opera.exe",
                                    L"code.exe", L"antigravity.exe", L"firefox.exe"}) {
            if (_wcsicmp(file.c_str(), name) == 0) return true;
        }
        return false;
    }

    static bool IsExplorerExePath(const std::wstring& path) noexcept {
        const size_t slash = path.find_last_of(L"\\/");
        const std::wstring file = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
        return _wcsicmp(file.c_str(), L"explorer.exe") == 0;
    }

    int ResolveLiveDockItemIndex(const overlays::ContextMenuSpec& spec) const noexcept {
        if (!spec.dock_item_key.empty()) {
            const int by_key = live_data_.dock.FindItemIndexByKey(spec.dock_item_key);
            if (by_key >= 0) return by_key;
        }
        if (spec.dock_item_index >= 0 &&
            static_cast<size_t>(spec.dock_item_index) < live_data_.dock.items.size()) {
            return spec.dock_item_index;
        }
        return -1;
    }

    model::RectI DockItemClientRect(int idx) const noexcept {
        if (idx < 0 || static_cast<size_t>(idx) >= live_data_.dock.items.size()) return {};
        const auto& it = live_data_.dock.items[static_cast<size_t>(idx)];
        const int sz = std::max(1, static_cast<int>(std::lround(it.draw_size)));
        return model::RectI{static_cast<int>(std::lround(it.draw_cx - it.draw_size * 0.5f)),
                            static_cast<int>(std::lround(it.draw_cy - it.draw_size * 0.5f)), sz, sz};
    }

    // Dock stacks (叠放): a Dock folder (下载, a pinned folder) or the 应用程序 stack opens as a Fan /
    // Grid / List above its icon instead of a window, as on the Mac. A second click closes it.
    overlays::DockStackRequest BuildDockStackRequest(size_t idx) const {
        overlays::DockStackRequest rq;
        const auto& item = live_data_.dock.items[idx];
        rq.key = item.key;
        rq.title = item.title;
        rq.is_apps = item.key == L"special:apps";
        rq.folder = rq.is_apps ? std::wstring{} : item.launch_path;
        rq.view = static_cast<overlays::DockStackView>(std::min<uint8_t>(state_.settings.dock_stack_view, 3));
        rq.sort = static_cast<overlays::DockStackSort>(std::min<uint8_t>(state_.settings.dock_stack_sort, 3));
        const model::RectI rc = DockItemClientRect(static_cast<int>(idx));
        const POINT tl = mount_.ClientDipToScreenPx(POINT{rc.x, rc.y});
        const POINT br = mount_.ClientDipToScreenPx(POINT{rc.right(), rc.bottom()});
        rq.icon_screen = RECT{tl.x, tl.y, std::max(tl.x + 1, br.x), std::max(tl.y + 1, br.y)};
        const POINT o0 = mount_.ClientDipToScreenPx(POINT{0, 0});
        const POINT o1 = mount_.ClientDipToScreenPx(POINT{1000, 0});
        rq.scale = std::clamp(static_cast<float>(o1.x - o0.x) / 1000.0f, 0.5f, 4.0f);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        const POINT c{(tl.x + br.x) / 2, (tl.y + br.y) / 2};
        if (GetMonitorInfoW(MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST), &mi)) rq.work_screen = mi.rcWork;
        else rq.work_screen = RECT{0, 0, 1920, 1080};
        rq.dock_edge = std::min<uint8_t>(state_.settings.dock_position, 2);
        rq.dark = state_.settings.dark_mode;
        return rq;
    }

    void ToggleDockStack(size_t idx) {
        if (idx >= live_data_.dock.items.size()) return;
        const auto& item = live_data_.dock.items[idx];
        if (item.key == L"special:apps") {
            if (overlays_.ActiveKind() == overlays::OverlayKind::DockAppDrawer) {
                overlays_.Dismiss();
                return;
            }
            if (overlays_.WasAppDrawerRecentlyDismissed(350)) return;
            OpenDockAppDrawerForItem(static_cast<int>(idx), /*force_refresh=*/false);
            return;
        }
        if (item.launch_path.empty()) return;
        if (dock_stack_.IsOpenFor(item.key)) {
            dock_stack_.Close(true);
            return;
        }
        // The press on this icon already closed its stack (it took the focus away): stay closed.
        if (dock_stack_.RecentlyClosedFor(item.key)) return;
        dock_stack_.SetOpenHandler([this, key = item.key](const overlays::DockStackEntry& e) {
            if (e.is_dir) {
                const int i = live_data_.dock.FindItemIndexByKey(key);
                const model::RectI origin = DockItemClientRect(i);
                OpenPathInPulseOrShell(e.path, i >= 0 ? &origin : nullptr);
            } else {
                // Files open in their app; .lnk / .exe / Start menu apps launch directly.
                LaunchFromDock(e.path);
            }
        });
        dock_stack_.Show(BuildDockStackRequest(idx));
    }

    // 弹簧文件夹: a Dock folder (下载, a pinned folder — not 应用程序) takes dropped files.
    static bool DockItemTakesFilesAsFolder(const render::DockBarItem& item) {
        return item.kind == render::DockBarItemKind::Folder && item.key != L"special:apps" && !item.launch_path.empty();
    }

    static std::wstring FormatWithTitle(l10n::StringId id, const std::wstring& title) {
        wchar_t buf[320]{};
        swprintf_s(buf, l10n::Get(id).c_str(), title.c_str());
        return buf;
    }

    // A file drag resting on a Dock folder opens its stack after a moment, as on the Mac; inside it a
    // subfolder held under the drag opens in turn, and the drop lands where the pointer is. Resting on
    // a running app (微信, QQ, a mail client...) brings its window forward instead, so the file can be
    // dropped straight into the chat or message.
    void ArmSpringLoad(const std::wstring& key) {
        if (dock_stack_.IsOpenFor(key)) {
            spring_key_.clear();
            return;
        }
        if (spring_key_ == key) return;
        spring_key_ = key;
        spring_due_ = GetTickCount64() + 650;
        if (mount_.Hwnd()) SetTimer(mount_.Hwnd(), kTimerSpringLoad, 60, nullptr);
    }

    void TickSpringLoad(uint64_t now) {
        if (spring_key_.empty()) {
            if (mount_.Hwnd()) KillTimer(mount_.Hwnd(), kTimerSpringLoad);
            return;
        }
        const int idx = live_data_.dock.FindItemIndexByKey(spring_key_);
#ifndef PULSE_DESKTOP_DRAG_TEST
        // Still resting there? (OLE only reports moves, so look at the pointer itself.)
        POINT cur{};
        bool still = false;
        if (idx >= 0 && GetCursorPos(&cur)) {
            const POINT c = mount_.ScreenPxToClientDip(cur);
            still = live_data_.dock.HitTestItem(static_cast<float>(c.x), static_cast<float>(c.y)) == idx;
        }
        if (!still) {
            spring_key_.clear();
            if (mount_.Hwnd()) KillTimer(mount_.Hwnd(), kTimerSpringLoad);
            return;
        }
#endif
        if (now < spring_due_) return;
        spring_key_.clear();
        if (mount_.Hwnd()) KillTimer(mount_.Hwnd(), kTimerSpringLoad);
        if (idx < 0) return;
        const auto& item = live_data_.dock.items[static_cast<size_t>(idx)];
        if (DockItemTakesFilesAsFolder(item)) {
            OpenSpringLoadedStack(static_cast<size_t>(idx));
        } else if (DockItemSpringsWindow(item)) {
            // Forward only: a drag never minimises the app that is already in front.
            ActivateDockBarItem(static_cast<size_t>(idx), /*force_new_instance=*/false, /*allow_minimize_if_front=*/false);
        }
    }

    static bool DockItemSpringsWindow(const render::DockBarItem& item) noexcept {
        return item.kind == render::DockBarItemKind::App && !item.is_ghost && item.running && !item.windows.empty();
    }

    void OpenSpringLoadedStack(size_t idx) {
        if (idx >= live_data_.dock.items.size() || !DockItemTakesFilesAsFolder(live_data_.dock.items[idx])) return;
        DismissDockPreview();
        dock_stack_.SetOpenHandler([this, key = live_data_.dock.items[idx].key](const overlays::DockStackEntry& e) {
            if (e.is_dir) {
                const int i = live_data_.dock.FindItemIndexByKey(key);
                const model::RectI origin = DockItemClientRect(i);
                OpenPathInPulseOrShell(e.path, i >= 0 ? &origin : nullptr);
            } else {
                LaunchFromDock(e.path);
            }
        });
        dock_stack_.SetDropHandler([this](const std::wstring& folder, const std::vector<std::wstring>& paths, bool copy) {
            DropPathsIntoFolder(folder, paths, copy);
        });
        overlays::DockStackRequest rq = BuildDockStackRequest(idx);
        rq.spring = true;
#ifdef PULSE_DESKTOP_DRAG_TEST
        rq.headless = true;
#endif
        dock_stack_.Show(rq);
    }

    // Files dropped into a folder through the Dock (its icon or its stack): moved or copied, renamed on a
    // clash, then a short note names the folder.
    void DropPathsIntoFolder(const std::wstring& folder, const std::vector<std::wstring>& paths, bool copy) {
        if (folder.empty() || paths.empty()) return;
#ifdef PULSE_DESKTOP_DRAG_TEST
        std::wstring rec = (copy ? L"spring-copy:" : L"spring-move:") + folder;
        for (const auto& p : paths) rec += L"|" + p;
        test_dock_activations_.push_back(std::move(rec));
#else
        size_t done = 0;
        for (const auto& src : paths)
            if (!MoveOrCopyToDirectoryCollisionSafe(src, folder, copy).empty()) ++done;
        SyncWatcherDirectories();
        RefreshDesktopItems();
        RecomputeLayout();
        SaveModel();
        renderer_.InvalidateAll();
        if (done > 0) {
            const size_t slash = folder.find_last_of(L"\\/");
            const std::wstring name = (slash == std::wstring::npos || slash + 1 >= folder.size()) ? folder : folder.substr(slash + 1);
            ShowInfoToast(FormatWithTitle(l10n::StringId::DockSpringDropped, name));
        }
#endif
    }

    void ActivateDockBarItem(size_t idx, bool force_new_instance, bool allow_minimize_if_front = true,
                             HWND source = nullptr) {
        if (idx >= live_data_.dock.items.size()) return;
        auto& item = live_data_.dock.items[idx];
        if (item.kind == render::DockBarItemKind::Divider) return;

        // Capture fields up front so any live refresh cannot invalidate references.
        const render::DockBarItemKind kind = item.kind;
        const std::wstring key = item.key;
        const std::wstring launch_path = item.launch_path;
        const model::RectI icon_origin{
            static_cast<int>(std::lround(item.draw_cx - item.draw_size * 0.5f)),
            static_cast<int>(std::lround(item.draw_cy - item.draw_size * 0.5f)),
            std::max(1, static_cast<int>(std::lround(item.draw_size))),
            std::max(1, static_cast<int>(std::lround(item.draw_size))),
        };

        item.bounce_start_ms = NowAnimMs();
        StartAnimClock();
        InvalidateDockBar();
        // Opening the app from the Dock answers its attention request.
        if (kind == render::DockBarItemKind::App && shell_attention_.ClearWindows(item.windows)) {
            SyncDockAttention();
        }
        if (kind == render::DockBarItemKind::App &&
            std::any_of(dock_snooze_until_.begin(), dock_snooze_until_.end(), [&](const auto& h) { return h.first == key; })) {
            SetDockHold(dock_snooze_until_, key, 0); // answered: a later request shows at once
            SyncDockHolds();
        }
        if (key == L"special:downloads") live_data_.dock.downloads.unseen_finished = 0;

#ifdef PULSE_DESKTOP_DRAG_TEST
        test_dock_activations_.push_back(
            (force_new_instance ? std::wstring(L"new:") : std::wstring(L"act:")) +
            (launch_path.empty() ? key : launch_path));
        if (!test_real_dock_app_ && kind != render::DockBarItemKind::WidgetsToggle) return;
#endif

        if (kind == render::DockBarItemKind::WidgetsToggle) {
            SetDesktopViewMode(state_.settings.organize_enabled, !state_.settings.tiles_enabled, true);
            return;
        }
        if (kind == render::DockBarItemKind::Trash) {
            LaunchFromDock(L"shell:RecycleBinFolder", {}, source);
            return;
        }
        if (kind == render::DockBarItemKind::Folder) {
            (void)icon_origin;
            ToggleDockStack(idx);
            return;
        }

        // Running app: live-filter windows (rejects destroyed/invisible/cloaked UWP hosts like Settings/Calc!)
        if (!force_new_instance && item.running) {
            auto collect_live = [](const std::vector<HWND>& raw) {
                std::vector<HWND> out;
                for (HWND wh : raw) {
                    if (render::LiquidDockBarState::IsWindowLiveForActivation(wh)) out.push_back(wh);
                }
                return out;
            };
            std::vector<HWND> live_wins = collect_live(item.windows);
            if (live_wins.empty()) {
                // Re-scan once in case the app created/replaced its HWND within the last heartbeat interval.
                RefreshLiquidDockBar(false, false);
                const int re_idx = live_data_.dock.FindItemIndexByKey(key);
                if (re_idx >= 0 && static_cast<size_t>(re_idx) < live_data_.dock.items.size()) {
                    live_wins = collect_live(live_data_.dock.items[static_cast<size_t>(re_idx)].windows);
                }
            }

            if (!live_wins.empty()) {
                const HWND fg_now = source ? source : DockActionSource();
                const HWND prev_ext = last_external_fg_hwnd_;
                last_external_fg_hwnd_ = nullptr;
                const HWND fg_check = (fg_now && fg_now != mount_.Hwnd()) ? fg_now : prev_ext;
                const HWND fg_owner = fg_check ? GetAncestor(fg_check, GA_ROOTOWNER) : nullptr;

                bool was_front = false;
                std::vector<HWND> visible_wins;
                HWND first_iconic = nullptr;
                for (HWND wh : live_wins) {
                    const bool iconic = IsIconic(wh) != FALSE;
                    if (!iconic && fg_check && (wh == fg_check || wh == fg_owner)) {
                        was_front = true;
                    }
                    if (iconic) {
                        if (!first_iconic) first_iconic = wh;
                    } else {
                        visible_wins.push_back(wh);
                    }
                }

                // If this app was literally the active front app right before clicking the Dock, collapse it into the Dock icon!
                if (allow_minimize_if_front && was_front && !visible_wins.empty()) {
                    MinimizeWindowWithGenie(visible_wins.front(), static_cast<int>(idx), /*already_minimizing_from_os=*/false);
                    for (size_t wi = 1; wi < visible_wins.size(); ++wi) {
                        ShowWindowAsync(visible_wins[wi], SW_MINIMIZE);
                    }
                    return;
                }

                if (!visible_wins.empty()) {
                    // Bring all visible windows of this app forward back-to-front (matching macOS & WacOS).
                    for (size_t wi = visible_wins.size(); wi > 1; --wi) {
                        SetWindowPos(visible_wins[wi - 1], HWND_TOP, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                    }
                    ActivateWindowReliably(visible_wins.front(), fg_check);
                    return;
                }
                if (first_iconic) {
                    RestoreWindowWithGenie(first_iconic, static_cast<int>(idx), fg_check);
                    return;
                }
            }
        }

        if (!launch_path.empty()) {
            std::wstring args;
            if (force_new_instance && SupportsNewWindowArg(launch_path)) {
                args = L"--new-window";
            } else if (IsExplorerExePath(launch_path)) {
                args = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
            }
            // Running with no window but a tray icon (WeChat, QQ closed to the tray): starting its exe again would be
            // a second instance (WeChat 4 then asks to sign in another account). Its tray icon opens it instead.
            if (!force_new_instance && !IsExplorerExePath(launch_path) && OpenFromItsTrayIcon(launch_path)) return;
            LaunchFromDock(launch_path, args, source);
            if (mount_.Hwnd()) {
                SetTimer(mount_.Hwnd(), kTimerDockFollowup, 450, nullptr);
            }
        }
    }

    // 强制退出: the programs behind a Dock app (live/app_processes.h): its windows' programs and its package; with
    // no window left (an app only in the tray), the program its shortcut starts.
    std::vector<live::AppProcessIdentity> DockAppIdentities(const render::DockBarItem& it) const {
        std::vector<live::AppProcessIdentity> apps;
        const auto add = [&](std::wstring exe, std::wstring aumid) {
            live::AppProcessIdentity id{std::move(exe), std::move(aumid)};
            if (!live::CanTerminateApp(id)) return;
            for (const auto& a : apps)
                if (_wcsicmp(a.exe_path.c_str(), id.exe_path.c_str()) == 0 && _wcsicmp(a.aumid.c_str(), id.aumid.c_str()) == 0) return;
            apps.push_back(std::move(id));
        };
        bool any_window = false;
        for (HWND wh : it.windows) {
            DWORD pid = 0;
            std::wstring exe;
            if (!wh || !IsWindow(wh) || !live::ResolveWindowProcess(wh, pid, exe) || exe.empty()) continue;
            if (pid == GetCurrentProcessId()) continue;
            any_window = true;
            add(std::move(exe), {});
        }
        if (!it.aumid.empty()) add({}, it.aumid);
        if (!any_window && !it.launch_path.empty() && !live::IsRemotePath(it.launch_path)) {
            std::wstring program = live::ResolveShortcutProgram(it.launch_path);
            if (program.size() > 4 && _wcsicmp(program.c_str() + program.size() - 4, L".exe") == 0 && !live::IsRemotePath(program))
                add(std::move(program), {});
        }
        return apps;
    }

    // The app's jump list for its Dock menu (live/jump_list.h): the program behind its shortcut or running window,
    // the AppUserModelID Windows files the list under, then the sections trimmed for a menu.
    void FillDockJumpList(const render::DockBarItem& it, overlays::ContextMenuSpec& spec) {
        const std::wstring& path = it.launch_path;
        const bool local = path.size() >= 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/') &&
                           !live::IsRemotePath(path);
        std::wstring lower = path;
        for (auto& ch : lower) ch = static_cast<wchar_t>(std::towlower(ch));
        const bool is_program = lower.ends_with(L".exe") || lower.ends_with(L".lnk");
        spec.dock_item_can_run_as = local && is_program && lower.find(L"\\windowsapps\\") == std::wstring::npos;
        spec.dock_item_has_properties = local;
        if (host::IsHeadlessTestMode()) return;  // tests see the menu, not this profile's jump lists
        HWND window = nullptr;
        for (HWND wh : it.windows) {
            if (wh && IsWindow(wh)) {
                window = wh;
                break;
            }
        }
        std::wstring exe = local && is_program ? live::ResolveShortcutProgram(path) : std::wstring{};
        if (window && !(exe.size() > 4 && _wcsicmp(exe.c_str() + exe.size() - 4, L".exe") == 0)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (HANDLE process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr) {
                wchar_t image[MAX_PATH * 2]{};
                DWORD size = ARRAYSIZE(image);
                if (QueryFullProcessImageNameW(process, 0, image, &size)) exe = image;
                CloseHandle(process);
            }
        }
        const std::wstring app_id = live::ResolveJumpAppId(it.aumid, local ? path : exe, window);
        if (app_id.empty() && exe.empty()) return;
        for (auto& section : live::LoadJumpSections(app_id, exe)) {
            overlays::ContextMenuSpec::DockJumpSection out;
            switch (section.kind) {
            case live::JumpSectionKind::Pinned: out.title = std::wstring(l10n::Get(l10n::StringId::GroupNetworkPinned)); break;
            case live::JumpSectionKind::Frequent: out.title = std::wstring(l10n::Get(l10n::StringId::ActPalCommon)); break;
            case live::JumpSectionKind::Tasks: out.title = std::wstring(l10n::Get(l10n::StringId::DockJumpTasks)); break;
            case live::JumpSectionKind::Folders: out.title = std::wstring(l10n::Get(l10n::StringId::GroupFolders)); break;
            case live::JumpSectionKind::Workspaces: out.title = std::wstring(l10n::Get(l10n::StringId::SidebarWorkspaces)); break;
            case live::JumpSectionKind::Custom: out.title = section.title; break;
            case live::JumpSectionKind::Recent: break;
            }
            if (out.title.empty()) out.title = std::wstring(l10n::Get(l10n::StringId::Recent));
            const bool tasks = section.kind == live::JumpSectionKind::Tasks;
            for (live::JumpItem& item : section.items) {
                if (out.rows.size() >= (tasks ? 8u : 6u)) break;
                overlays::ContextMenuSpec::DockJumpRow row;
                row.label = item.name.size() > 34 ? item.name.substr(0, 33) + L"…" : item.name;
                row.glyph = tasks ? L'\xE8A7' : item.folder ? L'\xE8B7' : live::IsWorkspaceFile(item.target) ? L'\xE943' : L'\xE8A5';
                row.program = std::move(item.program);
                row.args = std::move(item.args);
                row.work_dir = std::move(item.work_dir);
                row.target = std::move(item.target);
                row.folder = item.folder;
                if (!row.label.empty()) out.rows.push_back(std::move(row));
            }
            if (!out.rows.empty()) spec.dock_jump_sections.push_back(std::move(out));
        }
    }

    // 以管理员身份运行 from the Dock: a shortcut brings its own arguments and folder, a program starts in its own.
    // The consent prompt blocks ShellExecuteEx until answered, so it runs off the UI thread.
    static void RunDockItemAsAdmin(const std::wstring& path) {
        if (path.empty()) return;
        std::thread([path] {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            AllowSetForegroundWindow(ASFW_ANY);
            const bool is_link = path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".lnk") == 0;
            std::wstring dir;
            if (!is_link) {
                const size_t slash = path.find_last_of(L"\\/");
                if (slash != std::wstring::npos && slash > 2) dir = path.substr(0, slash);
            }
            SHELLEXECUTEINFOW info{sizeof(info)};
            info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;  // declining the prompt is not an error to show
            info.lpVerb = L"runas";
            info.lpFile = path.c_str();
            info.lpDirectory = dir.empty() ? nullptr : dir.c_str();
            info.nShow = SW_SHOWNORMAL;
            ShellExecuteExW(&info);
            if (SUCCEEDED(com)) CoUninitialize();
        }).detach();
    }

    void OpenDockBarContextMenu(int hit_idx, POINT scr) {
        overlays::ContextMenuSpec spec{};
        FillDesktopCommands(spec);
        spec.target_kind = overlays::ContextMenuTargetKind::DockBar;
        spec.screen_anchor = scr;
        spec.dock_item_index = hit_idx;
        if (hit_idx >= 0 && static_cast<size_t>(hit_idx) < live_data_.dock.items.size() &&
            live_data_.dock.items[static_cast<size_t>(hit_idx)].kind == render::DockBarItemKind::Trash) {
            SHQUERYRBINFO rb_info{sizeof(rb_info)};
            if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &rb_info))) {
                live_data_.dock.trash_not_empty = (rb_info.i64NumItems > 0);
                if (dock_trash_state_) dock_trash_state_->cached.store(live_data_.dock.trash_not_empty ? 1 : 0);
            }
        }
        spec.recycle_bin_empty = !live_data_.dock.trash_not_empty;
        if (hit_idx >= 0 && static_cast<size_t>(hit_idx) < live_data_.dock.items.size()) {
            const auto& it = live_data_.dock.items[static_cast<size_t>(hit_idx)];
            spec.dock_item_key = it.key;
            spec.dock_item_aumid = it.aumid;
            spec.dock_item_kind = static_cast<uint8_t>(it.kind);
            spec.target_path = it.launch_path;
            spec.target_name = it.title;
            spec.dock_item_pinned = it.pinned && it.key != L"special:downloads";
            spec.dock_item_running = it.running;
            spec.dock_item_attention = it.kind == render::DockBarItemKind::App && live_data_.dock.ItemAttention(it.key) != nullptr;
            spec.dock_item_muted_until = DockMutedUntilText(it.key);
            bool any_visible = false;
            bool all_minimized = !it.windows.empty();
            for (HWND wh : it.windows) {
                if (!render::LiquidDockBarState::IsWindowLiveForActivation(wh)) continue;
                ++spec.dock_item_window_count;
                if (IsIconic(wh)) {
                    // stays minimized
                } else {
                    any_visible = true;
                    all_minimized = false;
                }
            }
            spec.dock_item_has_visible_window = any_visible;
            spec.dock_item_minimized = all_minimized;
            const HWND active_ref = (last_external_fg_hwnd_ && IsWindow(last_external_fg_hwnd_))
                ? last_external_fg_hwnd_
                : GetForegroundWindow();
            spec.dock_active_hwnd = reinterpret_cast<uint64_t>(active_ref);

            if (it.kind == render::DockBarItemKind::App && !it.windows.empty()) {
                for (HWND wh : it.windows) {
                    if (spec.dock_item_windows.size() >= 6) break;
                    if (!render::LiquidDockBarState::IsWindowLiveForActivation(wh)) continue;
                    wchar_t buf[128]{};
                    GetWindowTextW(wh, buf, ARRAYSIZE(buf));
                    std::wstring wt = buf[0] ? std::wstring(buf) : it.title;
                    if (wt.size() > 36) wt = wt.substr(0, 35) + L"…";
                    spec.dock_item_windows.emplace_back(reinterpret_cast<uint64_t>(wh), std::move(wt));
                }
            } else if (it.kind == render::DockBarItemKind::Folder && it.key == L"special:downloads") {
                if (!live_data_.download_items.empty()) {
                    for (const auto& dl : live_data_.download_items) {
                        if (spec.dock_recent_downloads.size() >= 8) break;
                        std::wstring nm = dl.name;
                        if (nm.size() > 34) nm = nm.substr(0, 33) + L"…";
                        spec.dock_recent_downloads.emplace_back(dl.path, std::move(nm));
                    }
                } else if (!live_data_.dock.downloads_path.empty()) {
                    // Scan recent downloads directly even when Desktop Widgets are disabled.
                    struct DlFile { uint64_t ts; std::wstring path; std::wstring name; };
                    std::vector<DlFile> found;
                    WIN32_FIND_DATAW fd{};
                    HANDLE hf = FindFirstFileW((live_data_.dock.downloads_path + L"\\*").c_str(), &fd);
                    if (hf != INVALID_HANDLE_VALUE) {
                        do {
                            if (fd.cFileName[0] == L'.') continue;
                            if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
                            const uint64_t ts = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                                static_cast<uint64_t>(fd.ftLastWriteTime.dwLowDateTime);
                            found.push_back({ts, live_data_.dock.downloads_path + L"\\" + fd.cFileName, fd.cFileName});
                        } while (FindNextFileW(hf, &fd) && found.size() < 64);
                        FindClose(hf);
                    }
                    std::sort(found.begin(), found.end(),
                              [](const DlFile& a, const DlFile& b) { return a.ts > b.ts; });
                    for (size_t i = 0; i < std::min<size_t>(8, found.size()); ++i) {
                        std::wstring nm = found[i].name;
                        if (nm.size() > 34) nm = nm.substr(0, 33) + L"…";
                        spec.dock_recent_downloads.emplace_back(found[i].path, std::move(nm));
                    }
                }
            }
            if (it.kind == render::DockBarItemKind::App) FillDockJumpList(it, spec);
            if (it.kind == render::DockBarItemKind::App && it.running) {
                // 强制退出: what would end now (its submenu tells how many background helpers go with it).
                const auto apps = DockAppIdentities(it);
                if (!apps.empty()) {
                    const live::AppTermination plan = live::PlanAppTermination(apps);
                    spec.dock_item_can_force_quit = plan.app > 0;
                    spec.dock_item_force_helpers = static_cast<int>(plan.helpers);
                }
            }
        }
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.SetHostMaterial(interaction_.host_material);
        overlays_.OpenContextMenu(spec, state_.settings);
        SyncOverlayInteractionFlags();
    }

    bool HasActiveMotion() const noexcept {
        return !tile_springs_.Empty() || !group_springs_.Empty() ||
               tile_ghost_.visible || group_ghost_.visible ||
               HasActiveDockMotion(NowAnimMs());
    }

    render::DockLayoutInput MakeDockLayoutInput(const std::string& tile_id, double now_ms) const noexcept {
        render::DockLayoutInput in{};
        in.apps_page = interaction_.apps_page;
        in.pressed_app_index = interaction_.pressed_app_index;
        if (interaction_.dock_anim_tile_id == tile_id && interaction_.dock_hover_presence > 0.001f) {
            in.hover_presence = interaction_.dock_hover_presence;
            in.smooth_cursor_x = interaction_.dock_smooth_cursor_x;
            in.cursor_y = interaction_.dock_cursor_y;
        }
        if (!interaction_.dock_bounce_path.empty() &&
            render::IsDockBounceActive(interaction_.dock_bounce_start_ms, now_ms)) {
            const auto apps = AppsInTile();
            for (size_t i = 0; i < apps.size(); ++i) {
                if (state_.items[apps[i]].path == interaction_.dock_bounce_path) {
                    in.bouncing_app_index = static_cast<int>(i);
                    in.bounce_offset_dip = render::EvaluateDockBounceDip(interaction_.dock_bounce_start_ms, now_ms);
                    break;
                }
            }
        }
        return in;
    }

    void InvalidateDockTile(const std::string& tile_id) noexcept {
        if (tile_id.empty()) return;
        for (const auto& t : state_.tiles) {
            if (t.id != tile_id) continue;
            const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
            renderer_.InvalidateRect({tr.x - 44, tr.y - 78, tr.w + 88, tr.h + 108});
            return;
        }
    }

    void RefreshDockAppMetadata() {
        std::unordered_set<std::wstring> active_paths;
        for (const auto& it : state_.items) {
            if (!it.in_apps_tile) continue;
            active_paths.insert(it.path);
            if (!live_data_.app_exe_basenames.contains(it.path)) {
                live_data_.app_exe_basenames[it.path] = render::ResolveShortcutExeBasename(it.path);
            }
        }
        for (auto it = live_data_.app_exe_basenames.begin(); it != live_data_.app_exe_basenames.end();) {
            if (!active_paths.contains(it->first)) it = live_data_.app_exe_basenames.erase(it);
            else ++it;
        }
    }

    void RefreshDockRunningApps(bool invalidate_if_changed) {
        if (!model::BoardHasKind(state_.tiles, model::TileKind::Apps)) return;
        RefreshDockAppMetadata();
        auto snap = render::QueryRunningAppSnapshot();
        const bool changed = (snap.running_exes != live_data_.running_app_exes) ||
                             (snap.active_exe != live_data_.active_app_exe);
        if (!changed) return;
        live_data_.running_app_exes = std::move(snap.running_exes);
        live_data_.active_app_exe = std::move(snap.active_exe);
        if (invalidate_if_changed) {
            for (const auto& t : state_.tiles) {
                if (model::ActiveTileView(t).kind == model::TileKind::Apps) {
                    InvalidateDockTile(t.id);
                }
            }
        }
    }

    void UpdateDesktopActivity() noexcept {
        const HWND fg = GetForegroundWindow();
        const bool fg_is_desktop = video::IsForegroundDesktopShell(
            fg, mount_.Hwnd(), overlays_.OverlayHwnd(), GetCurrentProcessId());
        const bool automatic_pause = state_.settings.pause_on_fullscreen_or_battery &&
            (render::DesktopRenderer::ShouldPauseLiveActivity(true, fg_is_desktop) ||
             (video::IsWindowCoveringDesktop(fg, mount_.Hwnd(), overlays_.OverlayHwnd(), GetCurrentProcessId()) &&
              !FlowBarExposed(fg, DockMonitorPx())));
        const bool suspended = session_locked_ || display_off_ || automatic_pause;
        if (suspended != renderer_.ActivitySuspended()) {
            renderer_.SetActivitySuspended(suspended);
            if (suspended) dock_name_tip_.Hide();
            else RequestDriveSample();
            suspended_since_ms_ = suspended ? GetTickCount64() : 0;
            suspended_resources_trimmed_ = false;
            if (suspended && !dock_genie_.IsActive()) StopAnimClock();
            SyncHoverGlassTimer();
        }
        if (suspended && !suspended_resources_trimmed_ && suspended_since_ms_ &&
            GetTickCount64() - suspended_since_ms_ >= 30000) {
            overlays_.TrimIdleResources();
            renderer_.Backdrop().ReleaseMenuMaterialCache();
            renderer_.TrimDxgiMemory();
            suspended_resources_trimmed_ = true;
        }
    }

    void StartAnimClock() noexcept {
        if (renderer_.ActivitySuspended() && !dock_genie_.IsActive()) return;
        if (vsync_wake_event_) {
            if (!vsync_active_.load()) {
                last_motion_ms_ = NowAnimMs();
                vsync_frame_pending_.store(false);
                vsync_active_.store(true);
                SetEvent(vsync_wake_event_);
            }
            return;
        }
        SyncHoverGlassTimer();
    }

    void StartDockInputClock(bool changed_target) noexcept {
        const bool resting = !vsync_active_.load();
        StartAnimClock();
        // Give the first response a shorter fallback if the compositor is late.
        // Further moves share that deadline until the first tick consumes it.
        if ((resting || changed_target) && vsync_active_.load() && !dock_response_pending_) {
            dock_response_pending_ = true;
            dock_frame_deadline_base_ = -1.;
        }
    }

    void StopAnimClock() noexcept {
        dock_response_pending_ = false;
        if (vsync_wake_event_) {
            vsync_active_.store(false);
            ResetEvent(vsync_wake_event_);
        }
    }

    void SyncHoverGlassTimer() noexcept {
        const HWND hwnd = mount_.Hwnd();
        if (!hwnd) return;
        const bool want = dock_genie_.IsActive() ||
                          (!renderer_.ActivitySuspended() && (renderer_.HasDirtyWork() || HasActiveMotion()));
        if (vsync_wake_event_) {
            if (want) StartAnimClock();
            else StopAnimClock();
            // DwmFlush can block for many refreshes. Reset the deadline on a
            // real animation tick only. Repeated input must not defer it.
            const bool watch = want && !renderer_.ActivitySuspended() && !dock_genie_.IsActive() &&
                               HasActiveDockBarMotion(NowAnimMs());
            if (!watch) dock_response_pending_ = false;
            if (watch && (!hover_glass_timer_active_ || dock_frame_deadline_base_ != last_motion_ms_)) {
                dock_frame_deadline_base_ = last_motion_ms_;
                hover_glass_timer_active_ = SetTimer(hwnd, kTimerHoverGlass,
                                                     dock_response_pending_ ? USER_TIMER_MINIMUM : 40, nullptr) != 0;
            } else if (!watch && hover_glass_timer_active_) {
                KillTimer(hwnd, kTimerHoverGlass);
                hover_glass_timer_active_ = false;
            }
            return;
        }
        if (want && !hover_glass_timer_active_) {
            SetTimer(hwnd, kTimerHoverGlass, 16, nullptr);
            hover_glass_timer_active_ = true;
        } else if (!want && hover_glass_timer_active_) {
            KillTimer(hwnd, kTimerHoverGlass);
            hover_glass_timer_active_ = false;
        }
    }

    bool TickMotionAnimations(double now_ms) {
        dock_response_pending_ = false;
        const double elapsed_ms = last_motion_ms_ > 0.0 ? now_ms - last_motion_ms_ : 16.0;
        const double dt_ms = std::clamp(elapsed_ms, 4.0, 50.0);
        last_motion_ms_ = now_ms;

        const bool had_drag_motion = !tile_springs_.Empty() || !group_springs_.Empty() ||
                                     tile_ghost_.visible || group_ghost_.visible;
        const bool tile_motion = AppTileMotionPending(now_ms);
        const bool bar_motion = HasActiveDockBarMotion(now_ms);
        if (!had_drag_motion && !tile_motion && !bar_motion) return false;

        bool tiles_moving = false;
        bool groups_moving = false;
        bool tile_ghost_active = false;
        bool group_ghost_active = false;
        if (had_drag_motion) {
            const auto before = CaptureDragDamage();
            tiles_moving = tile_springs_.Step(now_ms, interaction_.tile_anim_positions);
            groups_moving = group_springs_.Step(now_ms, interaction_.group_anim_positions);
            tile_ghost_active = tile_ghost_.Step(dt_ms, interaction_.dragging_tile, tiles_moving);
            group_ghost_active = group_ghost_.Step(dt_ms, interaction_.dragging_group, groups_moving);

            interaction_.drag_tile_preview_rect = tile_ghost_.CurrentRect();
            interaction_.drag_tile_merge_armed = tile_ghost_.merge_armed;
            interaction_.drag_group_preview_rect = group_ghost_.CurrentRect();
            interaction_.drag_group_merge_armed = group_ghost_.merge_armed;

            InvalidateDragDamage(before);
        }

        // Liquid Glass Dock fisheye magnification, floating tooltip fade, and 3-hop launch bounce.
        bool dock_active = false;
        if (tile_motion) {
            const float dt_sec = static_cast<float>(dt_ms / 1000.0);
            const std::string prev_tile = interaction_.dock_anim_tile_id;
            const float prev_pres = interaction_.dock_hover_presence;
            const float prev_cx = interaction_.dock_smooth_cursor_x;
            const float prev_cy = interaction_.dock_cursor_y;
            const float prev_tip = interaction_.dock_tooltip_alpha;
            const int prev_tip_idx = interaction_.dock_tooltip_index;

            if (dock_target_hover_ && !dock_target_tile_id_.empty()) {
                if (interaction_.dock_anim_tile_id != dock_target_tile_id_) {
                    InvalidateDockTile(prev_tile);
                    interaction_.dock_anim_tile_id = dock_target_tile_id_;
                    interaction_.dock_smooth_cursor_x = dock_target_cursor_x_;
                }
                interaction_.dock_cursor_y = dock_target_cursor_y_;
            }

            const float target_pres = dock_target_hover_ ? 1.0f : 0.0f;
            render::dock_motion::Approach(interaction_.dock_hover_presence, target_pres, dt_sec,
                                          dock_target_hover_ ? 26.f : 20.f, .002f);
            if (dock_target_hover_) {
                render::dock_motion::Approach(interaction_.dock_smooth_cursor_x, dock_target_cursor_x_,
                                              dt_sec, 60.f, .125f, 32.f);
            }

            const bool want_tip = dock_target_hover_ && (dock_target_hovered_idx_ >= 0);
            if (want_tip) {
                interaction_.dock_hovered_index = dock_target_hovered_idx_;
                interaction_.dock_tooltip_index = dock_target_hovered_idx_;
            } else {
                interaction_.dock_hovered_index = -1;
            }
            const float tip_target = want_tip ? 1.0f : 0.0f;
            render::dock_motion::Approach(interaction_.dock_tooltip_alpha, tip_target, dt_sec, 24.f, .004f);
            if (interaction_.dock_tooltip_alpha == 0.f) interaction_.dock_tooltip_index = -1;
            interaction_.dock_now_ms = now_ms;

            const bool bouncing = render::IsDockBounceActive(interaction_.dock_bounce_start_ms, now_ms);
            if (!bouncing && !interaction_.dock_bounce_path.empty()) {
                interaction_.dock_bounce_path.clear();
                interaction_.dock_bounce_start_ms = 0.0;
                for (const auto& t : state_.tiles) {
                    if (model::ActiveTileView(t).kind == model::TileKind::Apps) InvalidateDockTile(t.id);
                }
            }

            const bool visual_changed =
                bouncing ||
                std::fabs(interaction_.dock_hover_presence - prev_pres) > 0.0005f ||
                std::fabs(interaction_.dock_smooth_cursor_x - prev_cx) > 0.1f ||
                std::fabs(interaction_.dock_cursor_y - prev_cy) > 0.5f ||
                std::fabs(interaction_.dock_tooltip_alpha - prev_tip) > 0.001f ||
                interaction_.dock_tooltip_index != prev_tip_idx;

            if (visual_changed) {
                if (!interaction_.dock_anim_tile_id.empty()) {
                    InvalidateDockTile(interaction_.dock_anim_tile_id);
                } else {
                    for (const auto& t : state_.tiles) {
                        if (model::ActiveTileView(t).kind == model::TileKind::Apps) InvalidateDockTile(t.id);
                    }
                }
            }

            const bool hover_settling = std::fabs(target_pres - interaction_.dock_hover_presence) >= 0.002f;
            const bool cursor_settling = dock_target_hover_ &&
                std::fabs(dock_target_cursor_x_ - interaction_.dock_smooth_cursor_x) >= 0.25f;
            const bool tip_settling = std::fabs(tip_target - interaction_.dock_tooltip_alpha) >= 0.004f;
            dock_active = bouncing || hover_settling || cursor_settling || tip_settling;
            if (!dock_target_hover_ && !hover_settling && !tip_settling && !bouncing) {
                interaction_.dock_anim_tile_id.clear();
            }
        }

        // Bottom-center Liquid Glass Dock bar: smooth vertical collapse/expand reveal slide,
        // icon enter/exit slot expand/collapse, fisheye magnification, tooltip fade, bounce, poof,
        // and D3D11 Genie/Scale window minimize/restore warp overlay.
        bool dock_bar_active = false;
        if (dock_genie_.Tick(now_ms)) {
            dock_bar_active = true;
        }
        if (bar_motion && (state_.settings.dock_enabled || dock_bar_reveal_ > 0.f)) {
            const float dt_sec = static_cast<float>(dt_ms / 1000.0);
            const float hover_dt = render::dock_motion::HoverSeconds(elapsed_ms);
            const bool reveal = render::dock_motion::Slide(dock_bar_reveal_, TargetDockReveal(), hover_dt, .30f);
            interaction_.dock_bar_reveal = dock_bar_reveal_;
            const float old_axis = dock_bar_smooth_x_, old_presence = dock_bar_hover_presence_;
            const float old_alpha = interaction_.dock_bar_tooltip_alpha;
            const int old_tip = interaction_.dock_bar_tooltip_index;
            DockHoverTarget().Advance(hover_dt, dock_bar_smooth_x_, dock_bar_hover_presence_,
                                      interaction_.dock_bar_tooltip_alpha, interaction_.dock_bar_tooltip_index);
            const bool hover = old_axis != dock_bar_smooth_x_ || old_presence != dock_bar_hover_presence_;
            const bool tip = old_alpha != interaction_.dock_bar_tooltip_alpha ||
                             old_tip != interaction_.dock_bar_tooltip_index;
            // Timed effects need a final clean frame even if the last tick was delayed
            // until after their deadline. A stationary pointer alone needs no clock.
            const bool effects = DockEffectsActive(now_ms);
            const bool finish_effects = dock_bar_finish_frame_;
            const bool stable = renderer_.CanClipDockMotion(interaction_.dock_bar_hovered);
            const bool magnifies = !live_data_.dock.flow_style && state_.settings.dock_magnification;
            const bool tint = live_data_.dock.flow_style && live_data_.dock.flow_feedback.Pending(FlowHighlightTarget());
            bool bar_changed = render::dock_motion::NeedsBody(reveal, effects || dock_bar_finish_frame_, hover, tip,
                interaction_.external_dock_name_tip, stable, magnifies);
            bar_changed |= tint;
            dock_bar_finish_frame_ = effects;
            if (!effects && !live_data_.dock.leaving_ghosts.empty()) {
                RefreshLiquidDockBar(false, false);
                bar_changed = true;
            }

            if (!bar_changed && tip) SyncDockNameTip(DockTipRefresh::Motion);
            if (bar_changed) {
                const auto& dock = live_data_.dock;
                const model::RectI wa = DockWorkAreaClient();
                const model::RectI before_dmg = dock.DamageRect(wa);
                const bool full_damage = interaction_.dock_bar_drag.active || interaction_.dragging_items ||
                    dock.HasActiveBadgeDrag(now_ms) || dock.HasActivePoof(now_ms) ||
                    dock.HasActiveSysMotion() || dock.HasActiveSlotMotion(now_ms) ||
                    dock.HasActiveAttentionPulse(now_ms) || dock.HasActiveBounce(now_ms);
                const bool clip = !full_damage && !dock_full_damage_pending_ && interaction_.external_dock_name_tip &&
                    dock_bar_reveal_ == 1.f && dock.reveal_progress == 1.f && stable;
                dock_full_damage_pending_ = full_damage;
                render::DockMotionBounds motion;
                if (clip) motion.Add(dock);
                interaction_.dock_now_ms = now_ms;
                if (dock.flow_style) live_data_.dock.flow_feedback.Advance(FlowHighlightTarget(), hover_dt, now_ms);
                // A tint-only frame never changes positions, hit boxes or ordering.
                if (!dock.flow_style || reveal || effects || finish_effects || dock.reveal_progress != dock_bar_reveal_ || !tint) {
                    overlays::dock_trace::Scope geometry_time(overlays::dock_trace::Stage::Geometry);
                    live_data_.dock.ComputeGeometry(
                        wa, state_.settings, dock_bar_smooth_x_, dock_bar_hover_presence_, now_ms,
                        interaction_.dock_bar_drag.active ? &interaction_.dock_bar_drag : nullptr, dt_sec,
                        dock_bar_reveal_);
                }
                if (clip) motion.Add(dock);
                if (motion.rect.empty()) {
                    InvalidateDockBar(before_dmg);
                } else {
                    SyncDockNameTip(DockTipRefresh::Motion);
                    renderer_.InvalidateDockMotion(motion.rect);
                }
            }
            dock_bar_active |= HasActiveDockBarMotion(now_ms);
        }

        return tiles_moving || groups_moving || tile_ghost_active || group_ghost_active || dock_active || dock_bar_active;
    }

    static std::wstring PresetWallpaperPngPath() {
        const std::filesystem::path base(mount::DefaultLayoutStateFilePath());
        return (base.parent_path() / L"pulse_preset_wallpaper.png").wstring();
    }

    static std::wstring OriginalWallpaperRecordPath() {
        const std::filesystem::path base(mount::DefaultLayoutStateFilePath());
        return (base.parent_path() / L"desktop_original_wallpaper.txt").wstring();
    }

    static std::wstring CurrentSystemWallpaperPath() {
        wchar_t cur[MAX_PATH * 2]{};
        if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, ARRAYSIZE(cur), cur, 0)) return {};
        return cur;
    }

    // A Pulse preset is the desktop's wallpaper (applied by making a picture of it Windows' wallpaper), and
    // Windows' wallpaper changed to another picture: the user picked a new desktop background in Windows.
    // Follow it: the desktop shows that picture now, so the glass samples it; it becomes the wallpaper that
    // leaving Pulse comes back to; and 美化 shows 系统壁纸. True when it did.
    bool FollowExternalSystemWallpaper() {
        if (!instance_id_.empty()) return false;   // an isolated instance never applied the preset
        const std::wstring cur = CurrentSystemWallpaperPath();
        const bool chose = host::UserChoseSystemWallpaper(state_.settings.wallpaper_preset != model::WallpaperPreset::System, cur,
                                                          PresetWallpaperPngPath(), last_spi_wallpaper_);
        if (!cur.empty()) last_spi_wallpaper_ = cur;
        if (!chose) return false;
        ++(*wallpaper_apply_seq_);   // a preset still being rendered must not go on over the user's picture
        RecordExternalSystemWallpaperIfChanged();
        state_.settings.wallpaper_preset = model::WallpaperPreset::System;
        SaveModel();
        overlays_.SetBeautifySettings(state_.settings);
        last_sys_wallpaper_token_ = render::WallpaperBackdrop::QuerySystemWallpaperChangeToken();
        RefreshLiveWallpaperState();
        renderer_.ReloadWallpaper(model::WallpaperPreset::System, state_.settings.dark_mode);
        renderer_.InvalidateAll();
        return true;
    }

    void RecordExternalSystemWallpaperIfChanged() {
        wchar_t cur_wp[MAX_PATH * 2]{};
        if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, ARRAYSIZE(cur_wp), cur_wp, 0) || cur_wp[0] == L'\0') return;
        const std::wstring preset_png = PresetWallpaperPngPath();
        if (_wcsicmp(cur_wp, preset_png.c_str()) != 0) {
            SaveTextFileAtomic(OriginalWallpaperRecordPath(), ipc::WideToUtf8(cur_wp));
        }
    }

    void SyncSystemDesktopWallpaper(model::WallpaperPreset preset, bool dark_mode, bool synchronous_restore) {
        const std::wstring preset_png = PresetWallpaperPngPath();
        const std::wstring record_path = OriginalWallpaperRecordPath();
        wchar_t cur_wp[MAX_PATH * 2]{};
        SystemParametersInfoW(SPI_GETDESKWALLPAPER, ARRAYSIZE(cur_wp), cur_wp, 0);

        if (preset == model::WallpaperPreset::System) {
            ++(*wallpaper_apply_seq_);
            if (_wcsicmp(cur_wp, preset_png.c_str()) == 0) {
                const std::wstring orig = ipc::Utf8ToWide(LoadTextFile(record_path));
                std::error_code ec;
                if (!orig.empty() && std::filesystem::exists(orig, ec)) {
                    if (synchronous_restore) {
                        SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, const_cast<wchar_t*>(orig.c_str()),
                                              SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
                    } else {
                        std::thread([orig]() {
                            SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, const_cast<wchar_t*>(orig.c_str()),
                                                  SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
                        }).detach();
                    }
                }
            }
            return;
        }

        if (cur_wp[0] != L'\0' && _wcsicmp(cur_wp, preset_png.c_str()) != 0) {
            SaveTextFileAtomic(record_path, ipc::WideToUtf8(cur_wp));
        }

        const model::RectI pm = PrimaryMonitorPx();
        const uint32_t mon_w = static_cast<uint32_t>(std::clamp(pm.w, 1280, 7680));
        const uint32_t mon_h = static_cast<uint32_t>(std::clamp(pm.h, 720, 4320));
        const uint64_t seq = ++(*wallpaper_apply_seq_);
        auto seq_holder = wallpaper_apply_seq_;
        std::thread([seq, seq_holder, preset_png, mon_w, mon_h, preset, dark_mode]() {
            if (seq != seq_holder->load()) return;
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool ok = render::WallpaperBackdrop::RenderPresetWallpaperFile(
                preset_png, mon_w, mon_h, preset, dark_mode);
            if (ok && seq == seq_holder->load()) {
                SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, const_cast<wchar_t*>(preset_png.c_str()),
                                      SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
            }
            CoUninitialize();
        }).detach();
    }

    void SeedTagsFromLocalPulseFiles() {
        wchar_t local_app[MAX_PATH]{};
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local_app))) return;
        const std::filesystem::path tags_file = std::filesystem::path(local_app) / L"Pulse" / L"tags.json";
        const std::string raw = LoadTextFile(tags_file.wstring());
        if (raw.empty()) return;
        std::vector<overlays::ColorTagOption> parsed;
        size_t pos = raw.find("\"tags\"");
        if (pos == std::string::npos) pos = 0;
        pos = raw.find('[', pos);
        while (pos != std::string::npos) {
            const size_t ob = raw.find('{', pos);
            if (ob == std::string::npos) break;
            const size_t cb = raw.find('}', ob);
            if (cb == std::string::npos) break;
            const std::string_view obj(raw.data() + ob, cb - ob + 1);
            overlays::ColorTagOption t{};
            uint64_t argb = 0;
            ipc::JsonFindWide(obj, "id", t.id);
            ipc::JsonFindWide(obj, "name", t.name);
            if (t.name.empty()) ipc::JsonFindWide(obj, "label", t.name);
            if (ipc::JsonFindUint64(obj, "argb", argb) || ipc::JsonFindUint64(obj, "color", argb)) {
                t.argb = static_cast<uint32_t>(argb | 0xFF000000ull);
            }
            if (!t.id.empty() && !t.name.empty() && t.argb != 0) {
                parsed.push_back(std::move(t));
            }
            pos = cb + 1;
        }
        if (!parsed.empty()) {
            tag_palette_ = std::move(parsed);
        }
    }

    std::string BuildWatchedPathsPayload() const {
        std::string out = "{\"client\":\"pulse_desktop_host\",\"paths\":[";
        bool first = true;
        for (const auto& it : state_.items) {
            if (it.path.empty()) continue;
            if (!first) out.push_back(',');
            first = false;
            out += ipc::JsonQuoteWide(it.path);
        }
        out += "]}";
        return out;
    }

    // Monitors as the host sees them: screen DIPs at the primary monitor's scale (the layer's scale).
    std::vector<model::MonitorWorkArea> MonitorsInDip() const {
        auto mons = DesktopMonitors();
        uint32_t dpi = 96;
        for (const auto& m : mons) {
            if (m.primary && m.dpi) dpi = m.dpi;
        }
        const float s = dpi / 96.0f;
        auto scale = [s](model::RectI r) {
            return model::RectI{static_cast<int>(std::lround(r.x / s)), static_cast<int>(std::lround(r.y / s)),
                                static_cast<int>(std::lround(r.w / s)), static_cast<int>(std::lround(r.h / s))};
        };
        for (auto& m : mons) {
            m.bounds = scale(m.bounds);
            m.work_area = scale(m.work_area);
        }
        return mons;
    }

    model::RectI PrimaryMonitorPx() const {
        for (const auto& m : mount::QueryMonitorWorkAreas()) {
            if (m.primary) return m.bounds;
        }
        return mount_.SurfaceBounds();
    }

    std::wstring IsolatedTempDir() const {
        wchar_t tmp[MAX_PATH * 2]{};
        const DWORD len = GetTempPathW(ARRAYSIZE(tmp), tmp);
        if (len == 0 || len >= ARRAYSIZE(tmp)) return L".";
        return std::wstring(tmp, len);
    }

    std::wstring LayoutStatePath() const {
        if (instance_id_.empty()) return mount::DefaultLayoutStateFilePath();
        return IsolatedTempDir() + L"pulse_desktop_layout_" + instance_id_ + L".json";
    }

    std::wstring SnapshotFilePath() const {
        if (instance_id_.empty()) return mount::DefaultSnapshotFilePath();
        return IsolatedTempDir() + L"pulse_desktop_snapshot_" + instance_id_ + L".json";
    }

    std::wstring TakeoverRegKey() const {
        if (instance_id_.empty()) return desktop_takeover::kDefaultRecordKey;
        return std::wstring(desktop_takeover::kDefaultRecordKey) + L"_" + instance_id_;
    }

    void StopTimersAndHooksForExit() noexcept {
        flow_work_areas_.Clear();
        // Every window 台前调度 tucked away comes back before the host goes.
        try { stage_.SetEnabled(false, DockMonitorPx(), GetTickCount64()); } catch (...) {}
        screen_docks_.clear();
        SetDockWindowClock(kTimerScreenDock, false);
        win_key_.reset();
        interaction_.external_dock_name_tip = false;
        dock_name_tip_.Hide();
        g_console_close_target.store(nullptr);
#ifndef PULSE_DESKTOP_DRAG_TEST
        g_dock_minimize_notify_hwnd.store(nullptr);
        if (dock_min_hook_) {
            UnhookWinEvent(dock_min_hook_);
            dock_min_hook_ = nullptr;
        }
        if (foreground_hook_) {
            UnhookWinEvent(foreground_hook_);
            foreground_hook_ = nullptr;
        }
#endif
        if (HWND h = mount_.Hwnd()) {
            KillTimer(h, kTimerHeartbeat);
            KillTimer(h, kTimerLiveTiles);
            KillTimer(h, kTimerDockAutoHide);
            KillTimer(h, kTimerDockFollowup);
            KillTimer(h, kTimerGroupInteraction);
            KillTimer(h, kTimerEditJiggle);
            KillTimer(h, kTimerTilePress);
            KillTimer(h, kTimerPhotos);
            KillTimer(h, kTimerTileReorder);
            KillTimer(h, kTimerWeatherCity);
            KillTimer(h, kTimerLongPress);
            if (hover_glass_timer_active_) {
                KillTimer(h, kTimerHoverGlass);
            }
            if (wts_registered_) {
                WTSUnRegisterSessionNotification(h);
                wts_registered_ = false;
            }
        }
        hover_glass_timer_active_ = false;
        if (display_power_notify_) {
            UnregisterPowerSettingNotification(display_power_notify_);
            display_power_notify_ = nullptr;
        }
    }

    void LoadOrInitModel() {
        state_.monitors = MonitorsInDip();
        RefreshDockDisplays();
#ifdef PULSE_DESKTOP_PERSISTENCE_TEST
        std::string saved = test_model_input_;
#else
        std::string saved = LoadTextFile(LayoutStatePath());
#endif
        bool parsed = !saved.empty() && model::DeserializeModelStateJson(saved, state_);
        if (!saved.empty() && !parsed) {
            // A damaged layout file: put back the newest 布局快照 rather than starting over.
            for (const auto& file : ListLayoutSnapshots()) {
                std::string snap = LoadTextFile((LayoutSnapshotDir() / file).wstring());
                model::DesktopModelState recovered;
                if (snap.empty() || !model::DeserializeModelStateJson(snap, recovered)) continue;
                state_ = std::move(recovered);
                saved = std::move(snap);
                parsed = true;
                layout_recovered_from_snapshot_ = true;
#ifndef PULSE_DESKTOP_PERSISTENCE_TEST
                std::error_code ec;
                const std::filesystem::path damaged(mount::DefaultLayoutStateFilePath());
                std::filesystem::copy_file(damaged, damaged.wstring() + L".damaged",
                                           std::filesystem::copy_options::overwrite_existing, ec);
#endif
                break;
            }
        }
        if (parsed) {
            state_.monitors = MonitorsInDip();
            RefreshDockDisplays();
            if (state_.groups.empty()) {
                state_.groups = model::MakeDefaultGroups(PrimaryWorkAreaClient());
            }
            // Empty is a persisted deletion, not first-run initialization.
            // Only older models without a top-level tiles member need defaults.
            if (state_.tiles.empty() && pulse::json::ConfigSyntax(ipc::Utf8ToWide(saved), false)
                    .MemberPosition(L"tiles") == std::wstring_view::npos) {
                state_.tiles = model::MakeDefaultTiles();
            }
            model::MigrateDefaultTiles(state_.tiles);
            model::ApplyWidgetDefaults(state_);
            if (state_.todos.empty() && saved.find("\"todos\"") == std::string::npos) state_.todos = model::MakeDefaultTodos();
            if (state_.settings.weather_city.empty()) state_.settings.weather_city = L"北京";
#ifndef PULSE_DESKTOP_PERSISTENCE_TEST
            if (saved.find("\"dock_enabled\"") == std::string::npos) {
                state_.settings.dock_enabled = true;
            }
            MigrateLegacyAppsTileToDock();
#endif
            return;
        }
        const model::RectI wa = state_.monitors.empty()
                                    ? model::RectI{0, 0, 1920, 1032}
                                    : state_.monitors.front().work_area;
        state_.groups = model::MakeDefaultGroups(wa);
        state_.tiles = model::MakeDefaultTiles();
        state_.todos = model::MakeDefaultTodos();
        state_.settings.weather_city = L"北京";
        state_.widget_defaults_applied = true;
#ifndef PULSE_DESKTOP_PERSISTENCE_TEST
        MigrateLegacyAppsTileToDock();
#endif
        state_.settings.dock_enabled = false;
        state_.settings.dock_hide_taskbar = false;
        state_.settings.stage_manager = false;
        state_.settings.dock_style = 1;
    }

    std::string CommittedModelJson() const {
        if (!tile_drag_session_.Active() && !group_drag_session_.Pending()) return model::SerializeModelStateJson(state_);
        auto committed = state_;
        if (tile_drag_session_.Active()) committed.tiles = tile_drag_session_.Original();
        if (group_drag_session_.Pending()) committed.groups = group_drag_session_.Original();
        return model::SerializeModelStateJson(committed);
    }

    // ---- 布局快照: copies of the layout file, by hand from the desktop menu or once a day ----
    static constexpr size_t kKeepManualSnapshots = 20;
    static constexpr size_t kKeepDailySnapshots = 7;
    static constexpr size_t kSnapshotMenuRows = 8;

    std::filesystem::path LayoutSnapshotDir() const {
        if (!snapshot_dir_override_.empty()) return std::filesystem::path(snapshot_dir_override_);
#if defined(PULSE_DESKTOP_DRAG_TEST) || defined(PULSE_DESKTOP_PERSISTENCE_TEST)
        return {};   // test hosts never read or write the real profile's snapshots
#else
        return std::filesystem::path(mount::DefaultLayoutStateFilePath()).parent_path() / L"layout_snapshots";
#endif
    }

    std::vector<std::wstring> ListLayoutSnapshots() const {
        std::vector<std::wstring> names;
        if (LayoutSnapshotDir().empty()) return names;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(LayoutSnapshotDir(), ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec)) names.push_back(it->path().filename().wstring());
        }
        return model::SortLayoutSnapshots(std::move(names));
    }

    static model::LayoutSnapshotName LayoutSnapshotNameNow(bool automatic) {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        model::LayoutSnapshotName n;
        n.automatic = automatic;
        n.year = t.wYear; n.month = t.wMonth; n.day = t.wDay;
        n.hour = t.wHour; n.minute = t.wMinute; n.second = t.wSecond;
        return n;
    }

    static std::wstring LayoutSnapshotLabel(const std::wstring& file) {
        const auto n = model::ParseLayoutSnapshotFileName(file);
        if (!n) return file;
        wchar_t buf[128]{};
        swprintf_s(buf, L"%d-%02d-%02d %02d:%02d \u00b7 %s", n->year, n->month, n->day, n->hour, n->minute,
                   l10n::Get(n->automatic ? l10n::StringId::LayoutSnapshotAuto
                                          : l10n::StringId::LayoutSnapshotManual).c_str());
        return buf;
    }

    std::vector<std::pair<std::wstring, std::wstring>> LayoutSnapshotMenuEntries() const {
        std::vector<std::pair<std::wstring, std::wstring>> out;
        for (const auto& file : ListLayoutSnapshots()) {
            if (out.size() >= kSnapshotMenuRows) break;
            out.emplace_back(file, LayoutSnapshotLabel(file));
        }
        return out;
    }

    bool SaveLayoutSnapshot(bool automatic) {
        const std::filesystem::path dir = LayoutSnapshotDir();
        if (dir.empty()) return false;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::wstring name = model::MakeLayoutSnapshotFileName(LayoutSnapshotNameNow(automatic));
        if (!SaveTextFileAtomic((dir / name).wstring(), CommittedModelJson())) return false;
        for (const auto& old : model::LayoutSnapshotsToPrune(ListLayoutSnapshots(), kKeepManualSnapshots,
                                                             kKeepDailySnapshots)) {
            std::filesystem::remove(dir / old, ec);
        }
        return true;
    }

    void MaybeTakeDailyLayoutSnapshot() {
        if (model::DailyLayoutSnapshotDue(ListLayoutSnapshots(), LayoutSnapshotNameNow(true))) {
            SaveLayoutSnapshot(true);
        }
    }

    std::unordered_map<std::string, std::wstring> MappedFolderKeys() const {
        std::unordered_map<std::string, std::wstring> keys;
        for (const auto& g : state_.groups)
            if (!g.mapped_folder_path.empty()) keys.emplace(g.id, NormalizeFolderKey(g.mapped_folder_path));
        return keys;
    }

    // Puts a snapshot's groups, widgets and file places back, as one undoable step.
    void RestoreLayoutContents(const model::DesktopModelState& snap) {
        const auto mapped_before = MappedFolderKeys();
        model::ApplyLayoutSnapshot(snap, state_);
        interaction_.group_pages.clear();
        interaction_.group_anim_positions.clear();
        group_springs_.Clear();
        group_hover_.Reset();
        if (MappedFolderKeys() != mapped_before) {
            SyncWatcherDirectories();
            // Only the ownership changed. Do not re-enumerate the user's desktop on a layout switch.
            std::vector<model::DesktopItem> desktop;
            std::erase_if(state_.items, [&](model::DesktopItem& item) {
                if (!item.mapped_owner_group_id.empty()) return false;
                desktop.push_back(std::move(item));
                return true;
            });
            directory_refresh_.Desktop(state_, std::move(desktop), 0.f);
            for (auto& g : state_.groups) directory_refresh_.Scan(g, mount_.Hwnd(), kMsgDirectoryReady);
            items_paths_dirty_ = true;
            RefreshHealthStats();
        }
        RecomputeLayout();
        SaveModel();
        renderer_.InvalidateAll();
    }

    void ApplyNamedLayout(const std::wstring& name) {
        using namespace pulse::desktop;
        const auto profile = layout_profile_detail::Find(state_, name);
        model::DesktopModelState snapshot;
        if (profile == state_.layout_profiles.end() || !layout_profile_detail::Decode(*profile, snapshot)) {
            ShowInfoToast(l10n::Get(l10n::StringId::LayoutSnapshotFailed));
            return;
        }
        CancelGroupDrag(false);
        PushUndo(l10n::Get(l10n::StringId::DesktopLayoutSwitch));
        state_.active_layout_profile = profile->name;
        RestoreLayoutContents(snapshot);
        ShowUndoToast(l10n::Get(l10n::StringId::DesktopLayoutSwitch) + L" · " + state_.active_layout_profile);
    }

    void SaveNamedLayout(const std::wstring& name, bool replace) {
        if (!pulse::desktop::SaveLayoutProfile(state_, name, replace)) {
            ShowInfoToast(l10n::Get(l10n::StringId::DesktopLayoutInvalid));
            return;
        }
        SaveModel();
        ShowInfoToast(l10n::Get(l10n::StringId::LayoutSnapshotSaved) + L" · " + state_.active_layout_profile);
    }

    void NameCurrentLayout(POINT anchor) {
        const auto pt = mount_.ScreenPxToClientDip(anchor);
        model::RectI edit{static_cast<int>(pt.x), static_cast<int>(pt.y), 268, 32};
        for (const auto& m : state_.monitors) {
            const auto& r = m.work_area;
            if (pt.x < r.x || pt.y < r.y || pt.x >= r.x + r.w || pt.y >= r.y + r.h) continue;
            edit.w = std::min(edit.w, std::max(1, r.w - 20));
            edit.x = std::clamp(edit.x, r.x + 8, std::max(r.x + 8, r.x + r.w - edit.w - 8));
            edit.y = std::clamp(edit.y, r.y + 8, std::max(r.y + 8, r.y + r.h - edit.h - 8));
            break;
        }
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.BeginInlineRename(mount_.Hwnd(), edit, L"", false,
            [this](const std::wstring& text) { SaveNamedLayout(text, false); }, -1, false,
            l10n::Get(l10n::StringId::DesktopLayoutName));
    }

    void ApplyDesktopLook(model::CardMaterial material, uint8_t opacity, model::IconLabelStyle labels) {
        auto& s = state_.settings;
        PushUndo(l10n::Get(l10n::StringId::DesktopLooks));
        s.default_material = material;
        s.card_opacity_percent = opacity;
        s.label_style = labels;
        if (material == model::CardMaterial::LiquidGlass)
            model::ApplyGlassPreset(static_cast<uint8_t>(model::GlassPreset::ClearDroplet), s);
        video_ctrl_.SetGlassLiveRate(s.glass_live_rate);
        overlays_.SetAppearance(s.dark_mode, EffectiveAccentArgb());
        SaveModel();
        SyncSettingsToPlugin();
        renderer_.InvalidateAll();
    }

    bool RestoreLayoutSnapshot(const std::wstring& file) {
        if (!model::ParseLayoutSnapshotFileName(file)) return false;   // a bare snapshot name, never a path
        const std::string text = LoadTextFile((LayoutSnapshotDir() / file).wstring());
        model::DesktopModelState snap;
        if (text.empty() || !model::DeserializeModelStateJson(text, snap)) {
            ShowInfoToast(l10n::Get(l10n::StringId::LayoutSnapshotFailed));
            return false;
        }
        CancelGroupDrag(false);
        PushUndo(l10n::Get(l10n::StringId::LayoutSnapshotRestore));
        state_.active_layout_profile.clear();
        RestoreLayoutContents(snap);
        wchar_t buf[192]{};
        swprintf_s(buf, l10n::Get(l10n::StringId::LayoutSnapshotRestoredFormat).c_str(),
                   LayoutSnapshotLabel(file).c_str());
        ShowUndoToast(buf);
        return true;
    }

    void SaveModel() {
#ifdef PULSE_DESKTOP_DRAG_TEST
        test_saved_model_ = CommittedModelJson();
#else
        SaveTextFileAtomic(LayoutStatePath(), CommittedModelJson());
#endif
    }

    static std::wstring NormalizeFolderKey(std::wstring p) {
        while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
            p.pop_back();
        }
        for (auto& ch : p) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
        return p;
    }

    static std::wstring MappedFolderLeafName(std::wstring p) {
        while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
            p.pop_back();
        }
        const std::wstring leaf = std::filesystem::path(p).filename().wstring();
        return leaf.empty() ? p : leaf;
    }

    static bool IsDirectChildOfDir(const std::wstring& item_path, const std::wstring& dir_path) {
        std::filesystem::path parent = std::filesystem::path(item_path).parent_path();
        return NormalizeFolderKey(parent.wstring()) == NormalizeFolderKey(dir_path);
    }

    static std::wstring MoveOrCopyToDirectoryCollisionSafe(const std::wstring& src,
                                                           const std::wstring& dst_dir,
                                                           bool copy_mode) {
        if (src.empty() || dst_dir.empty()) return {};
        const std::wstring src_key = NormalizeFolderKey(src);
        const std::wstring dst_key = NormalizeFolderKey(dst_dir);
        if (src_key == dst_key) return src;
        if (IsDirectChildOfDir(src, dst_dir) && !copy_mode) return src;

        std::filesystem::path sp(src);
        std::filesystem::path dp_base(dst_dir);
        std::filesystem::path cand = dp_base / sp.filename();
        const bool is_dir = (GetFileAttributesW(src.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring stem = is_dir ? sp.filename().wstring() : sp.stem().wstring();
        const std::wstring ext = is_dir ? std::wstring{} : sp.extension().wstring();
        for (int n = 2; GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES && n < 500; ++n) {
            cand = dp_base / (stem + L" (" + std::to_wstring(n) + L")" + ext);
        }
        if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return {};

        const std::wstring dst = cand.wstring();
        bool ok = false;
        if (copy_mode) {
            if (!is_dir) {
                ok = CopyFileW(src.c_str(), dst.c_str(), TRUE) != FALSE;
            }
        } else {
            ok = MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED) != FALSE;
        }
        if (!ok) {
            std::wstring from_zz = src;
            from_zz.push_back(L'\0');
            from_zz.push_back(L'\0');
            std::wstring to_zz = dst;
            to_zz.push_back(L'\0');
            to_zz.push_back(L'\0');
            SHFILEOPSTRUCTW op{};
            op.wFunc = copy_mode ? FO_COPY : FO_MOVE;
            op.pFrom = from_zz.c_str();
            op.pTo = to_zz.c_str();
            op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
            ok = (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted);
        }
        return ok ? dst : std::wstring{};
    }

    // `landed` (optional) gets each path where it is afterwards, in the order of `paths`.
    std::unordered_set<std::wstring> EvacuateMappedItemsToDesktop(const std::vector<std::wstring>& paths,
                                                                  std::vector<std::wstring>* landed = nullptr) {
        const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
        std::unordered_set<std::wstring> dest_keys;
        bool physical_moved = false;
        for (const auto& tp : paths) {
            const std::wstring tp_key = NormalizeFolderKey(tp);
            bool is_mapped_child = false;
            for (const auto& it : state_.items) {
                if (NormalizeFolderKey(it.path) == tp_key && !it.mapped_owner_group_id.empty()) {
                    is_mapped_child = true;
                    break;
                }
            }
            if (is_mapped_child && !desk.empty()) {
                const std::wstring moved = MoveOrCopyToDirectoryCollisionSafe(tp, desk, false);
                if (!moved.empty()) {
                    dest_keys.insert(NormalizeFolderKey(moved));
                    if (landed) landed->push_back(moved);
                    physical_moved = true;
                    continue;
                }
            }
            dest_keys.insert(tp_key);
            if (landed) landed->push_back(tp);
        }
        if (physical_moved) {
            RefreshDesktopItems();
            RefreshHealthStats();
            interaction_.selected_paths.clear();
        }
        return dest_keys;
    }

    void SyncWatcherDirectories(bool force = false) {
        std::vector<std::wstring> desired;
        std::unordered_set<std::wstring> seen;
        for (const auto& g : state_.groups) {
            if (g.mapped_folder_path.empty()) continue;
            const std::wstring key = NormalizeFolderKey(g.mapped_folder_path);
            if (!key.empty() && seen.insert(key).second) {
                desired.push_back(g.mapped_folder_path);
            }
        }
        if (!force && desired.size() == watched_extra_dirs_.size()) {
            bool same = true;
            for (size_t i = 0; i < desired.size(); ++i) {
                if (NormalizeFolderKey(desired[i]) != NormalizeFolderKey(watched_extra_dirs_[i])) {
                    same = false;
                    break;
                }
            }
            if (same) return;
        }
        watched_extra_dirs_ = desired;
        watcher_.Start(
            [this, hwnd = mount_.Hwnd()](const std::vector<std::wstring>& paths) {
                directory_refresh_.worker.Changed(paths, hwnd, kMsgFolderChanged);
            },
            watched_extra_dirs_);
    }

    void BindGroupToFolder(size_t group_idx, const std::wstring& raw_dir, bool push_undo = true) {
        if (group_idx >= state_.groups.size() || raw_dir.empty()) return;
        std::wstring clean_dir = raw_dir;
        while (clean_dir.size() > 3 && (clean_dir.back() == L'\\' || clean_dir.back() == L'/')) {
            clean_dir.pop_back();
        }
        const DWORD attrs = GetFileAttributesW(clean_dir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ShowUndoToast(L"所选路径不是有效文件夹");
            return;
        }

        const std::wstring leaf = MappedFolderLeafName(clean_dir);
        const std::wstring target_key = NormalizeFolderKey(clean_dir);
        if (IsDesktopFolderKey(target_key)) {
            ShowUndoToast(L"桌面本身无法映射为分组");
            return;
        }
        if (push_undo) {
            PushUndo(L"映射文件夹");
        }
        if (state_.groups[group_idx].rule.fallback_catch_all) {
            model::DesktopGroup ng{};
            ng.id = "grp_" + std::to_string(NowUnixMs());
            ng.title = leaf;
            ng.icon_glyph = L'\xE8B7';
            ng.x = state_.groups[group_idx].x + 28;
            ng.y = state_.groups[group_idx].y + 28;
            state_.groups.push_back(std::move(ng));
            group_idx = state_.groups.size() - 1;
        }
        auto& g = state_.groups[group_idx];
        g.mapped_folder_path = clean_dir;
        g.mapped_folder_missing = false;
        g.collapsed = false;
        if (g.title.empty() || g.title == L"新建分组") {
            g.title = leaf;
        }
        if (g.icon_glyph == 0) {
            g.icon_glyph = L'\xE8B7';
        }
        interaction_.group_pages[g.id] = 0;

        for (auto& it : state_.items) {
            if (it.is_folder && NormalizeFolderKey(it.path) == target_key) {
                it.pinned_group_id.clear();
            }
        }

        SyncWatcherDirectories();
        RefreshDesktopItems();
        RefreshHealthStats();
        RecomputeLayout();
        SaveModel();
        renderer_.InvalidateAll();
        ShowUndoToast(L"已将「" + leaf + L"」映射到此分组");
    }

    bool IsDesktopFolderKey(const std::wstring& key) const {
        for (const KNOWNFOLDERID* kf : {&FOLDERID_Desktop, &FOLDERID_PublicDesktop}) {
            const std::wstring desk = mount::ResolveKnownFolder(*kf);
            if (!desk.empty() && NormalizeFolderKey(desk) == key) return true;
        }
        return false;
    }

    void ApplyDirectoryChanges() {
        if (interaction_.dragging_items || tile_drag_session_.Active() || group_drag_session_.Pending()) {
            SetTimer(mount_.Hwnd(), kTimerApplyDirectories, 80, nullptr);
            return;
        }
        KillTimer(mount_.Hwnd(), kTimerApplyDirectories);
        auto delta = directory_refresh_.Apply(state_, directory_refresh_.worker.Take());
        if (!delta.changed) return;
        items_paths_dirty_ = true;
        CancelHoverPreview();
        if (delta.relink) {
            SyncWatcherDirectories(true);
            SaveModel();
        }
        if (delta.desktop || delta.relink) {
            if (delta.desktop) RefreshLiveTileData();
            RefreshHealthStats();
            RecomputeLayout();
            renderer_.InvalidateAll();
            return;
        }
        // A change inside a mapped group cannot move a loose icon unless the card
        // itself grew or shrank. Avoid touching unrelated widgets and Dock state.
        model::UpdateGroupContentCounts(state_, NowUnixMs());
        auto old = std::move(group_views_);
        RefreshGroupViews();
        for (size_t i = 0; i < group_views_.size(); ++i) {
            const auto& gv = group_views_[i];
            if (!delta.groups.contains(gv.group_id)) continue;
            interaction_.group_pages[gv.group_id] = gv.page_index;
            if (i >= old.size() || gv.frame != old[i].frame) {
                RecomputeLayout();
                renderer_.InvalidateAll();
                return;
            }
            renderer_.InvalidateRect(gv.frame);
        }
    }

    void FillGroupContextMenuSpec(size_t group_idx, overlays::ContextMenuSpec& spec) {
        if (group_idx >= state_.groups.size()) return;
        const auto& g = state_.groups[group_idx];
        spec.target_kind = overlays::ContextMenuTargetKind::GroupHeader;
        spec.ai_organize_enabled = AiOrganizerEnabled();
        spec.target_group_id = g.id;
        spec.group_collapsed = g.collapsed;
        spec.group_view_mode = g.view_mode;
        spec.group_tabbed = model::TabMembers(state_.groups, g.id).size() > 1;
        spec.group_focus_visible = g.focus_visible;
        spec.group_locked = GroupLocked(group_idx);
        spec.group_filtered = !g.filter_text.empty();
        spec.group_cols = g.cols;
        spec.group_material = g.material;
        spec.group_sort = g.sort_by;
        spec.group_mapped_folder_path = g.mapped_folder_path;
        if (group_idx < group_views_.size()) {
            spec.group_single_subfolder_path = group_views_[group_idx].single_subfolder_path;
            spec.group_single_subfolder_name = group_views_[group_idx].single_subfolder_name;
        }
    }

    void RefreshDesktopItems(const mount::NativeIconSnapshot* snap = nullptr) {
        directory_refresh_.worker.Cancel({});
        directory_refresh_.Desktop(state_, mount::EnumerateDesktopItems(snap), snap ? mount_.DipScale() : 0.f);
        for (auto& g : state_.groups) directory_refresh_.Scan(g, mount_.Hwnd(), kMsgDirectoryReady);
        items_paths_dirty_ = true;
    }

    void RefreshHealthStats() {
        if (!state_.settings.health_check_enabled) {
            cached_health_report_ = {};
            interaction_.cleanable_installer_bytes = 0;
            return;
        }
        if (installed_apps_cache_.empty()) {
            installed_apps_cache_ = model::QueryInstalledAppsFromRegistry();
        }
        const int64_t now_ms = NowUnixMs();
        cached_health_report_ = model::AnalyzeDesktopHealth(state_.items, installed_apps_cache_, now_ms);

        // Also surface installer & archive packages inside the 安装包 group so the mockup's
        // [🗑 可清理 XXX MB] pill reflects total reclaimable installer/archive space and opens Health Check cleanly.
        std::optional<size_t> installer_gi;
        for (size_t gi = 0; gi < state_.groups.size(); ++gi) {
            if (state_.groups[gi].id == "grp_installers" || state_.groups[gi].title == L"安装包") {
                installer_gi = gi;
                break;
            }
        }
        if (installer_gi) {
            for (const auto& it : state_.items) {
                if (it.is_folder || it.size_bytes == 0) continue;
                if (model::ClassifyItemToGroup(it, state_.groups, now_ms) != *installer_gi) continue;
                bool already_listed = false;
                for (auto& iss : cached_health_report_.issues) {
                    if (_wcsicmp(iss.path.c_str(), it.path.c_str()) == 0) {
                        already_listed = true;
                        break;
                    }
                }
                if (!already_listed) {
                    const bool is_setup_bin =
                        (it.extension == L".exe" || it.extension == L".msi" ||
                         it.extension == L".msix" || it.extension == L".appx");
                    model::HealthIssue extra{};
                    extra.kind = model::HealthIssueKind::InstalledInstaller;
                    extra.path = it.path;
                    extra.name = it.name;
                    extra.reclaimable_bytes = it.size_bytes;
                    extra.reason = is_setup_bin ? L"桌面安装程序 · 安装后可归档或清理"
                                                : L"桌面压缩包 · 解压后可归档或清理";
                    extra.selected_by_default = is_setup_bin;
                    cached_health_report_.issues.push_back(std::move(extra));
                    cached_health_report_.total_reclaimable_bytes += it.size_bytes;
                }
            }
        }

        uint64_t inst_bytes = 0;
        std::unordered_set<std::wstring> counted;
        for (const auto& iss : cached_health_report_.issues) {
            if (iss.kind == model::HealthIssueKind::InstalledInstaller ||
                (installer_gi && iss.kind == model::HealthIssueKind::OneTimeUse)) {
                std::wstring key = iss.path;
                for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
                if (counted.insert(std::move(key)).second) {
                    inst_bytes += iss.reclaimable_bytes;
                }
            }
        }
        interaction_.cleanable_installer_bytes = inst_bytes;
    }

    void RefreshLiveTileData() {
        if (!state_.settings.tiles_enabled) return;
        const std::wstring dl = mount::ResolveKnownFolder(FOLDERID_Downloads);
        if (!dl.empty()) live_data_.download_items = mount::QueryFolderTopItems(dl, 24);

        const std::wstring rec = mount::ResolveKnownFolder(FOLDERID_Recent);
        if (!rec.empty()) live_data_.recent_items = mount::QueryFolderTopItems(rec, 24);

        std::wstring pics = mount::ResolveKnownFolder(FOLDERID_Pictures);
        for (const auto& t : state_.tiles) {
            if (model::ActiveTileView(t).kind == model::TileKind::Photos && !t.target_path.empty()) {
                pics = t.target_path;
                break;
            }
        }
        if (!pics.empty()) {
            const auto pic_items = mount::QueryFolderTopItems(pics, 64);
            live_data_.photo_paths.clear();
            for (const auto& m : pic_items) {
                if (m.extension == L".jpg" || m.extension == L".jpeg" ||
                    m.extension == L".png" || m.extension == L".webp") {
                    live_data_.photo_paths.push_back(m.path);
                }
            }
            if (!live_data_.photo_paths.empty()) {
                live_data_.photo_total_count = live_data_.photo_paths.size();
                live_data_.active_photo_index %= live_data_.photo_paths.size();
            }
        }

        live_data_.pinned_folder_items.clear();
        for (const auto& t : state_.tiles) {
            if (t.kind == model::TileKind::PinnedFolder && !t.target_path.empty() &&
                !live_data_.pinned_folder_items.contains(t.target_path)) {
                live_data_.pinned_folder_items[t.target_path] = mount::QueryFolderTopItems(t.target_path, 24);
            }
            for (const auto& m : t.stack) {
                if (m.kind == model::TileKind::PinnedFolder && !m.target_path.empty() &&
                    !live_data_.pinned_folder_items.contains(m.target_path)) {
                    live_data_.pinned_folder_items[m.target_path] = mount::QueryFolderTopItems(m.target_path, 24);
                }
            }
        }
        live_data_.recycle_bin = mount::QueryRecycleBinStats();

        RequestDriveSample();
        RefreshDockRunningApps(false);
        RefreshLiquidDockBar(false);
    }

    void ApplySystemAppearance() {
        const auto appearance = render::ReadSystemAppearance();
        state_.settings.dark_mode = appearance.dark;
        interaction_.host_dark_mode = appearance.dark;
        // The desktop follows Pulse's accent (a theme pack's) once Pulse has sent it; light or dark
        // stays with Windows, as the desktop does.
        interaction_.host_accent_argb = pulse_accent_argb_ != 0 ? pulse_accent_argb_ : appearance.accent_argb;
        interaction_.transparency_enabled = appearance.transparency;
        overlays_.SetAppearance(appearance.dark, EffectiveAccentArgb());
        overlays_.SetHostMaterial(interaction_.host_material);
        if (stage_.Enabled()) ApplyStageSettings();   // the strip's cards follow light / dark
    }

    std::vector<model::RectI> CurrentGroupFrames() const {
        std::vector<model::RectI> frames;
        if (!state_.settings.organize_enabled || state_.settings.icons_hidden ||
            state_.settings.active_scene == model::DesktopScene::Present) {
            return frames;
        }
        const bool focus_scene = (state_.settings.active_scene == model::DesktopScene::Focus);
        frames.reserve(group_views_.size());
        for (size_t i = 0; i < group_views_.size() && i < state_.groups.size(); ++i) {
            model::RectI f = group_views_[i].frame;
            if (f.empty()) continue;
            if (state_.groups[i].collapsed || (focus_scene && !state_.groups[i].focus_visible)) {
                f.h = model::kGroupHeaderHeight;
            }
            frames.push_back(f);
        }
        return frames;
    }

    std::vector<model::RectI> CurrentTileObstacles() const {
        const bool show_board = state_.settings.tiles_enabled && !interaction_.side_drawer_open;
        auto rects = model::CollectTileObstacleRects(state_.tiles, tile_board_rect_, show_board);
        if (state_.settings.dock_enabled && !interaction_.side_drawer_open) {
            const model::RectI dock_rc = live_data_.dock.RestingObstacleRect();
            if (!dock_rc.empty()) rects.push_back(dock_rc);
        }
        return rects;
    }

    // Only automatically placed widgets and loose icons reserve the strip.
    // Desktop groups can be positioned beneath it, including at either edge.
    model::RectI StageStripObstacle(const model::RectI& wa) const noexcept {
        if (!stage_.Enabled() || wa.empty()) return {};
        const int w = static_cast<int>(stage::kStripBandDip);
        const bool right = state_.settings.dock_enabled && state_.settings.dock_position == 1;
        return model::RectI{right ? wa.x + wa.w - w : wa.x, wa.y, w, wa.h};
    }

    model::DragDamageSnapshot CaptureDragDamage() const {
        model::DragDamageSnapshot snapshot;
        const bool focus_scene = (state_.settings.active_scene == model::DesktopScene::Focus);
        for (size_t i = 0; i < group_views_.size() && i < state_.groups.size(); ++i) {
            model::RectI f = group_views_[i].frame;
            if (f.empty()) continue;
            if (auto it = interaction_.group_anim_positions.find(state_.groups[i].id);
                it != interaction_.group_anim_positions.end()) {
                f.x = it->second.x;
                f.y = it->second.y;
            }
            if (state_.groups[i].collapsed || (focus_scene && !state_.groups[i].focus_visible)) {
                f.h = model::kGroupHeaderHeight;
            }
            snapshot.frames.push_back(f);
        }
        if (state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
            for (const auto& t : state_.tiles) {
                model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                if (auto it = interaction_.tile_anim_positions.find(t.id);
                    it != interaction_.tile_anim_positions.end()) {
                    tr.x = it->second.x;
                    tr.y = it->second.y;
                }
                // Include generous ambient shadow & Dock tooltip/magnification bounds.
                const bool is_dock = (model::ActiveTileView(t).kind == model::TileKind::Apps);
                snapshot.frames.push_back(is_dock
                    ? model::RectI{tr.x - 44, tr.y - 78, tr.w + 88, tr.h + 114}
                    : model::RectI{tr.x - 40, tr.y - 32, tr.w + 80, tr.h + 88});
            }
        }
        snapshot.frames.push_back(interaction_.drag_group_preview_rect);
        snapshot.preview = interaction_.drag_tile_preview_rect;
        snapshot.stack_target = interaction_.stack_drop_target_tile_id;
        return snapshot;
    }

    void InvalidateDragDamage(const model::DragDamageSnapshot& before) {
        const auto damage = model::ComputeDragDamage(before, CaptureDragDamage());
        if (damage.empty()) return;
        // Native acrylic records the complete card visual list only when Acrylic visuals are active.
        if (renderer_.NativeAcrylicVisualCount() > 0) renderer_.InvalidateAll();
        else renderer_.InvalidateRect(damage);
    }

    void RefreshGroupViews() {
        if (!group_hover_.Expanded().empty() && std::none_of(state_.groups.begin(), state_.groups.end(),
                [&](const auto& g) { return g.id == group_hover_.Expanded(); })) group_hover_.Reset();
        group_views_ = model::ComputeGroupViews(state_, NowUnixMs(), &interaction_.group_pages, group_hover_.Expanded());
    }

    std::vector<size_t> GroupHitOrder() const {
        std::vector<size_t> order;
        for (size_t i = 0; i < group_views_.size() && i < state_.groups.size(); ++i)
            if (!group_views_[i].frame.empty() && group_views_[i].group_id == group_hover_.Expanded()) order.push_back(i);
        for (size_t i = group_views_.size(); i > 0; --i) {
            const size_t at = i - 1;
            if (at < state_.groups.size() && !group_views_[at].frame.empty() &&
                group_views_[at].group_id != group_hover_.Expanded()) order.push_back(at);
        }
        return order;
    }

    void ArmGroupInteractionTimer() {
        if (mount_.Hwnd()) SetTimer(mount_.Hwnd(), kTimerGroupInteraction, 50, nullptr);
    }

    void UpdateGroupHoverAt(int x, int y, bool on_desktop, uint64_t now) {
        std::string id;
        bool collapsed = false;
        if (on_desktop && state_.settings.organize_enabled && !state_.settings.icons_hidden &&
            state_.settings.active_scene != model::DesktopScene::Present && !group_drag_session_.Pending()) {
            for (const size_t i : GroupHitOrder()) {
                if (!group_views_[i].frame.contains(x, y)) continue;
                id = state_.groups[i].id;
                collapsed = state_.groups[i].collapsed ||
                    (state_.settings.active_scene == model::DesktopScene::Focus && !state_.groups[i].focus_visible);
                break;
            }
        }
        const bool keep = overlays_.IsOpen() || overlays_.IsInlineRenaming() ||
            ((interaction_.dragging_items || interaction_.drop_hint_visible) && id == group_hover_.Expanded());
        if (group_hover_.Update(id, collapsed, keep, now)) {
            RefreshGroupViews();
            renderer_.InvalidateAll();
        }
        if (group_hover_.Pending() || group_drag_session_.Pending()) ArmGroupInteractionTimer();
        else if (mount_.Hwnd()) KillTimer(mount_.Hwnd(), kTimerGroupInteraction);
    }

    // 锁定分组: a tab stack moves as one card, so any locked tab locks the stack.
    bool GroupLocked(size_t index) const {
        if (index >= state_.groups.size()) return false;
        for (size_t member : model::TabMembers(state_.groups, state_.groups[index].id))
            if (member < state_.groups.size() && state_.groups[member].locked) return true;
        return state_.groups[index].locked;
    }

    void ShowGroupLockedHint() {
        if (group_lock_hint_shown_) return;
        group_lock_hint_shown_ = true;
        ShowInfoToast(l10n::Get(l10n::StringId::DesktopGroupLockedHint));
    }

    void BeginGroupDrag(size_t index, int x, int y, bool resize) {
        if (index >= state_.groups.size()) return;
        group_lock_hint_shown_ = false;
        locked_press_.reset();
        if (GroupLocked(index)) {
            // A locked card still takes clicks on its header (tab switching) but never moves or resizes.
            if (resize) { ShowGroupLockedHint(); return; }
            locked_press_ = model::PointI{x, y};
        }
        CancelTileDrag(false);
        if (group_hover_.Pending()) { group_hover_.Reset(); RefreshGroupViews(); }
        for (size_t member : model::TabMembers(state_.groups, state_.groups[index].id)) {
            group_springs_.Cancel(state_.groups[member].id);
            interaction_.group_anim_positions.erase(state_.groups[member].id);
        }
        drag_group_undo_snapshot_ = state_;
        group_drag_session_.Begin(state_.groups, group_views_, index, {x, y}, resize,
                                  PrimaryWorkAreaClient(), state_.settings.icon_size, CurrentTileObstacles());
        pending_group_idx_ = index;
        pending_group_tab_id_.clear();
        if (resize) resizing_group_idx_ = index;
        ArmGroupInteractionTimer();
    }

    void UpdateGroupDrag(int x, int y, uint64_t now) {
        if (!group_drag_session_.Pending()) return;
        if (locked_press_) {
            if (pulse::desktop::interaction::DragStarted(*locked_press_, {x, y})) ShowGroupLockedHint();
            return;
        }
        const auto before = CaptureDragDamage();
        const bool was_active = group_drag_session_.Active();
        if (group_drag_session_.Update(state_.groups, {x, y}, now)) {
            if (!group_drag_session_.Resizing()) {
                dragging_group_idx_ = pending_group_idx_;
                interaction_.dragging_group = true;
                interaction_.dragging_group_id = group_drag_session_.DraggingGroupId();
                const bool merge_ready = group_drag_session_.MergeReady(now);
                const model::RectI target_rc = group_drag_session_.TargetRect();
                if (!was_active && !target_rc.empty()) {
                    group_ghost_.StartAt(target_rc, 14.0f);
                } else {
                    group_ghost_.SetTarget(target_rc, true, merge_ready);
                }
                if (!mount_.Hwnd() && group_ghost_.visible) {
                    group_ghost_.current_x = static_cast<double>(group_ghost_.target.x);
                    group_ghost_.current_y = static_cast<double>(group_ghost_.target.y);
                }
                interaction_.drag_group_preview_rect = group_ghost_.CurrentRect();
                interaction_.drag_group_merge_armed = merge_ready;
                StartAnimClock();
            }
            if (group_drag_session_.Resizing() || !model::UpdateMovedGroupViewOrigins(state_.groups, group_views_))
                RefreshGroupViews();
            const std::string target = group_drag_session_.MergeReady(now) ? group_drag_session_.MergeTarget() : std::string();
            if (interaction_.drop_target_group_id != target) {
                interaction_.drop_target_group_id = target;
                renderer_.InvalidateAll();
            }
            InvalidateDragDamage(before);
        }
    }

    void CancelGroupDrag(bool redraw = true) {
        if (!group_drag_session_.Pending()) return;
        group_drag_session_.Cancel(state_.groups);
        locked_press_.reset();
        interaction_.drop_target_group_id.clear();
        interaction_.dragging_group = false;
        interaction_.dragging_group_id.clear();
        interaction_.drag_group_preview_rect = {};
        interaction_.drag_group_merge_armed = false;
        group_ghost_.Hide();
        pending_group_idx_.reset(); dragging_group_idx_.reset(); resizing_group_idx_.reset();
        pending_group_tab_id_.clear();
        drag_group_undo_snapshot_ = {};
        RefreshGroupViews();
        if (redraw) renderer_.InvalidateAll();
    }

    void FinishGroupDrag(int x, int y) {
        if (!group_drag_session_.Pending()) return;
        const uint64_t now = GetTickCount64();
        UpdateGroupDrag(x, y, now);
        const bool resize = group_drag_session_.Resizing();
        const bool was_active = group_drag_session_.Active();
        const std::string moved_group_id = group_drag_session_.DraggingGroupId();
        if (group_drag_session_.MergeReady(now) && pending_group_idx_ &&
            model::TabMembers(group_drag_session_.Original(), group_drag_session_.Original()[*pending_group_idx_].id).size() +
            model::TabMembers(group_drag_session_.Original(), group_drag_session_.MergeTarget()).size() > model::kMaxGroupTabs) {
            CancelGroupDrag();
            ShowUndoToast(l10n::Get(l10n::StringId::DesktopGroupTabsFull));
            return;
        }
        std::unordered_map<std::string, model::PointI> visual_before;
        if (was_active && !resize) {
            for (const auto& g : state_.groups) {
                visual_before[g.id] = {g.x, g.y};
            }
        }

        interaction_.drop_target_group_id.clear();
        interaction_.dragging_group = false;
        interaction_.dragging_group_id.clear();
        bool merged = false;
        const bool changed = group_drag_session_.Commit(state_.groups, now, merged);
        bool selected = false;
        if (!pending_group_tab_id_.empty()) {
            const auto tab = std::find_if(state_.groups.begin(), state_.groups.end(),
                [&](const auto& g) { return g.id == pending_group_tab_id_; });
            if (tab != state_.groups.end() && !tab->tab_active)
                selected = model::SelectGroupTab(state_.groups, pending_group_tab_id_);
        }
        pending_group_tab_id_.clear();
        pending_group_idx_.reset(); dragging_group_idx_.reset(); resizing_group_idx_.reset();
        if (changed || selected) {
            auto undo_state = state_;
            undo_state.groups = drag_group_undo_snapshot_.groups;
            undo_.Push(undo_state, merged ? l10n::Get(l10n::StringId::DesktopGroupMergeTabs) :
                (!changed ? l10n::Get(l10n::StringId::DesktopGroupSelectTab) :
                 (resize ? l10n::Get(l10n::StringId::DesktopGroupResize) : l10n::Get(l10n::StringId::DesktopGroupMove))));
            last_undo_is_ai_archive_ = false;
            RecomputeLayout();
            SaveModel();
        } else RefreshGroupViews();
        drag_group_undo_snapshot_ = {};

        // Reference-aligned SwiftUI spring snap-back from drop position to final snapped slot.
        if (was_active && !resize && !merged) {
            const double anim_now = NowAnimMs();
            bool any_spring = false;
            model::RectI settled_ghost_rc{};
            for (size_t i = 0; i < state_.groups.size() && i < group_views_.size(); ++i) {
                const auto& g = state_.groups[i];
                if (group_views_[i].frame.empty()) continue;
                auto it = visual_before.find(g.id);
                if (it != visual_before.end() && it->second != model::PointI{g.x, g.y}) {
                    group_springs_.AddOrReplace(g.id, it->second, {g.x, g.y}, anim_now);
                    interaction_.group_anim_positions[g.id] = it->second;
                    any_spring = true;
                }
                if (g.id == moved_group_id) {
                    settled_ghost_rc = group_views_[i].frame;
                }
            }
            if (any_spring && !settled_ghost_rc.empty()) {
                group_ghost_.SetTarget(settled_ghost_rc, true, false);
                interaction_.drag_group_preview_rect = group_ghost_.CurrentRect();
                interaction_.drag_group_merge_armed = false;
                StartAnimClock();
            } else {
                group_ghost_.Hide();
                interaction_.drag_group_preview_rect = {};
                interaction_.drag_group_merge_armed = false;
            }
        } else {
            group_ghost_.Hide();
            interaction_.drag_group_preview_rect = {};
            interaction_.drag_group_merge_armed = false;
        }
        renderer_.InvalidateAll();
    }

    void RecomputeLayout() {
        // A changed work area, files or groups invalidates the drag's fixed obstacle snapshot.
        if (tile_drag_session_.Active()) CancelTileDrag(false);
        if (group_drag_session_.Pending()) CancelGroupDrag(false);
        model::NormalizeGroupTabs(state_.groups);
        SyncOverlayInteractionFlags();
        const model::RectI wa = PrimaryWorkAreaClient();
        const bool show_board = state_.settings.tiles_enabled && !interaction_.side_drawer_open;
        tile_board_rect_ = model::ComputeTileBoardRect(wa, show_board);
        if (state_.settings.dock_enabled) {
            if (!live_data_.dock.HasItems()) {
                live_data_.dock.apps_stack_enabled = state_.settings.dock_apps_stack;
                live_data_.dock.RefreshSystemItems(state_.settings.dock_pinned_paths, GetCurrentProcessId(), -1, NowAnimMs());
            }
            live_data_.dock.ComputeGeometry(DockWorkAreaClient(), state_.settings, dock_bar_smooth_x_,
                                            dock_bar_hover_presence_, NowAnimMs(), nullptr, 0.016f, dock_bar_reveal_);
        }
        model::UpdateAppsTileMembership(state_);
        model::UpdateGroupContentCounts(state_, NowUnixMs());
        if (show_board) {
            std::vector<model::RectI> fixed;
            if (state_.settings.organize_enabled) {
                for (const auto& group : state_.groups)
                    fixed.push_back(model::ComputeGroupFrame(group, state_.settings.icon_size));
            }
            if (state_.settings.dock_enabled) fixed.push_back(live_data_.dock.RestingObstacleRect());
            if (const model::RectI strip = StageStripObstacle(wa); !strip.empty()) fixed.push_back(strip);
            model::FitFreeTilesToWorkArea(state_.tiles, wa, tile_board_rect_, fixed);
        }
        auto tile_obs = model::CollectTileObstacleRects(state_.tiles, tile_board_rect_, show_board);
        if (state_.settings.dock_enabled && !interaction_.side_drawer_open) {
            const model::RectI dock_rc = live_data_.dock.RestingObstacleRect();
            if (!dock_rc.empty()) tile_obs.push_back(dock_rc);
        }
        model::ResolveGroupCollisions(state_.groups, std::nullopt, wa, model::RectI{}, state_.settings.icon_size, tile_obs);
        group_views_ = model::ComputeGroupViews(state_, NowUnixMs(), &interaction_.group_pages);
        for (const auto& gv : group_views_) {
            if (gv.page_count <= 1) {
                interaction_.group_pages.erase(gv.group_id);
            } else {
                interaction_.group_pages[gv.group_id] = gv.page_index;
            }
        }
        if (const model::RectI strip = StageStripObstacle(wa); !strip.empty()) tile_obs.push_back(strip);
        model::SettleLooseIcons(state_.items, group_views_, wa, model::RectI{},
                                state_.settings.icon_size,
                                state_.settings.organize_enabled,
                                state_.settings.align_to_grid,
                                state_.settings.loose_sort_by,
                                state_.settings.loose_sort_ascending,
                                tile_obs);
        if (!group_hover_.Expanded().empty()) RefreshGroupViews();
    }

    void PushUndo(std::wstring label) {
        undo_.Push(state_, std::move(label));
        last_undo_is_ai_archive_ = false;
    }

    // 整理 + 小组件 / 只显示小组件, and the 小组件 switch: one place for the right-click 查看 menu, the dock,
    // the settings page and the shortcuts, so every one of them shows the same state afterwards.
    void SetDesktopViewMode(bool organize, bool tiles, bool toast) {
        const bool organize_changed = organize != state_.settings.organize_enabled;
        const bool tiles_changed = tiles != state_.settings.tiles_enabled;
        if (!organize_changed && !tiles_changed) {
            SyncSettingsToPlugin();
            return;
        }
        state_.settings.organize_enabled = organize;
        state_.settings.tiles_enabled = tiles;
        if (tiles && tiles_changed) RefreshLiveTileData();
        if (!organize) CancelHoverPreview();
        RecomputeLayout();
        SaveModel();
        SyncSettingsToPlugin();
        renderer_.InvalidateAll();
        if (!toast) return;
        if (organize_changed) ShowUndoToast(organize ? l10n::Get(l10n::StringId::DesktopViewSwitchedOrganize) : l10n::Get(l10n::StringId::DesktopViewSwitchedWidgets));
        else ShowUndoToast(tiles ? l10n::Get(l10n::StringId::DesktopWidgetsShown) : l10n::Get(l10n::StringId::DesktopWidgetsHidden));
    }

    // The group title becomes an edit box (the group menu's 重命名, and a group just made).
    void BeginGroupTitleRename(const std::string& gid) {
        for (size_t i = 0; i < state_.groups.size() && i < group_views_.size(); ++i) {
            const auto& g = state_.groups[i];
            if (g.id != gid) continue;
            const model::RectI r{g.x + 34, g.y + 6, std::max(120, group_views_[i].frame.w - 96), 28};
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.BeginInlineRename(mount_.Hwnd(), r, g.title, false,
                                        [this, gid](const std::wstring& txt) {
                                            PushUndo(l10n::Get(l10n::StringId::DesktopGroupRename));
                                            for (auto& gg : state_.groups) {
                                                if (gg.id == gid) gg.title = txt;
                                            }
                                            SaveModel();
                                            renderer_.InvalidateAll();
                                        });
            return;
        }
    }

    // 筛选 (in-group filter): the title bar becomes a search box; the card narrows to matching names as you
    // type. Enter keeps the keyword (shown in the header, cleared from the menu, Ctrl+F or Esc on a new edit),
    // Esc drops it. The keyword is transient: it is never saved and never pushes undo.
    void SetGroupFilter(const std::string& gid, const std::wstring& text) {
        bool changed = false;
        for (auto& g : state_.groups) {
            if (g.id != gid || g.filter_text == text) continue;
            g.filter_text = text;
            changed = true;
        }
        if (!changed) return;
        interaction_.group_pages.erase(gid);
        RecomputeLayout();
        renderer_.InvalidateAll();
    }

    void BeginGroupFilter(const std::string& gid) {
        for (size_t i = 0; i < state_.groups.size() && i < group_views_.size(); ++i) {
            const auto& g = state_.groups[i];
            if (g.id != gid) continue;
            if (group_views_[i].tab_active && !group_views_[i].expanded) {
                group_hover_.Force(gid);   // a rolled-up card opens while its filter is typed
                RefreshGroupViews();
                ArmGroupInteractionTimer();
                renderer_.InvalidateAll();
            }
            if (i >= group_views_.size()) return;
            const model::RectI r{g.x + 34, g.y + 6, std::max(120, group_views_[i].frame.w - 96), 28};
            const std::wstring before = g.filter_text;
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.BeginInlineRename(mount_.Hwnd(), r, before, false,
                                        [this, gid](const std::wstring& txt) { SetGroupFilter(gid, TrimFilter(txt)); },
                                        -1, /*allow_empty=*/true, l10n::Get(l10n::StringId::DesktopGroupFilterCue));
            overlays_.SetInlineEditLiveHandlers([this, gid](const std::wstring& txt) { SetGroupFilter(gid, TrimFilter(txt)); },
                                                [this, gid] { SetGroupFilter(gid, {}); });
            return;
        }
    }

    static std::wstring TrimFilter(const std::wstring& s) {
        size_t a = 0, b = s.size();
        while (a < b && iswspace(s[a])) ++a;
        while (b > a && iswspace(s[b - 1])) --b;
        return s.substr(a, b - a);
    }

    // Ctrl+A stays inside one card (model::SelectAllScopeGroup): the card of the focused or a
    // selected file, else the card under the pointer, else the loose desktop icons. Files of
    // other cards and of the 应用 tile are left alone.
    void SelectAllInScope() {
        std::wstring anchor;
        if (!interaction_.focused_path.empty() && interaction_.selected_paths.contains(interaction_.focused_path))
            anchor = interaction_.focused_path;
        else if (!interaction_.selected_paths.empty())
            anchor = *interaction_.selected_paths.begin();
        const std::string scope = model::SelectAllScopeGroup(state_, group_views_, anchor, GroupUnderCursor());
        interaction_.selected_paths.clear();
        for (const size_t index : model::SelectAllScopeItems(state_, group_views_, scope))
            interaction_.selected_paths.insert(state_.items[index].path);
        renderer_.InvalidateAll();
    }

    // Ctrl+F over a group card filters that group; anywhere else it opens quick search.
    std::string GroupUnderCursor() {
        POINT screen{};
        if (!GetCursorPos(&screen)) return {};
        const POINT c = mount_.ScreenPxToClientDip(screen);
        for (size_t i = group_views_.size(); i-- > 0;) {
            if (i >= state_.groups.size() || !group_views_[i].tab_active) continue;
            if (group_views_[i].frame.contains(c.x, c.y)) return state_.groups[i].id;
        }
        return {};
    }

    // 新建分组: an empty group at the free spot nearest (x, y) — or right of `beside_id` — that never covers
    // another group, a widget or the dock; `paths` move into it. Its name is then ready to type.
    std::string CreateNewGroupNear(int x, int y, const std::vector<std::wstring>& paths = {},
                                   const std::string& beside_id = {}) {
        PushUndo(paths.empty() ? l10n::Get(l10n::StringId::DesktopGroupNew) : l10n::Get(l10n::StringId::DesktopGroupNewWithItems));
        model::DesktopGroup g{};
        g.id = "grp_" + std::to_string(NowUnixMs());
        while (std::any_of(state_.groups.begin(), state_.groups.end(),
                           [&](const model::DesktopGroup& o) { return o.id == g.id; })) g.id += "x";
        g.title = model::NextNewGroupTitle(state_.groups, l10n::Get(l10n::StringId::DesktopGroupNew));
        for (size_t i = 0; i < state_.groups.size() && i < group_views_.size(); ++i) {
            if (beside_id.empty() || state_.groups[i].id != beside_id) continue;
            const model::RectI f = group_views_[i].frame.empty()
                ? model::ComputeGroupFrame(state_.groups[i], state_.settings.icon_size) : group_views_[i].frame;
            g.cols = state_.groups[i].cols;
            g.visible_rows = state_.groups[i].visible_rows;
            x = f.right() + model::kSnapGridPx;
            y = f.y;
            break;
        }
        g.x = x;
        g.y = y;
        const std::string gid = g.id;
        state_.groups.push_back(std::move(g));
        const size_t gi = state_.groups.size() - 1;
        const auto obstacles = CurrentTileObstacles();
        if (const auto spot = model::FindNearestFreeGroupSpot(state_.groups, gi, x, y, PrimaryWorkAreaClient(),
                                                              model::RectI{}, state_.settings.icon_size, obstacles)) {
            state_.groups[gi].x = spot->x;
            state_.groups[gi].y = spot->y;
        }
        if (!paths.empty()) {
            const auto dest_keys = EvacuateMappedItemsToDesktop(paths);
            for (auto& it : state_.items) {
                if (dest_keys.contains(NormalizeFolderKey(it.path))) {
                    it.pinned_group_id = gid;
                    it.force_loose = false;
                }
            }
        }
        const bool turned_on = !state_.settings.organize_enabled;  // a group is only seen with 整理 on
        state_.settings.organize_enabled = true;
        RecomputeLayout();
        SaveModel();
        if (turned_on) SyncSettingsToPlugin();
        renderer_.InvalidateAll();
        BeginGroupTitleRename(gid);
        return gid;
    }

    // 新建分组 from the keyboard (Ctrl+Shift+G): near the pointer when it is on this desktop, else top-left.
    void CreateNewGroupFromKeyboard() {
        POINT screen{};
        const model::RectI wa = PrimaryWorkAreaClient();
        int x = wa.x + 24, y = wa.y + 24;
        if (GetCursorPos(&screen) && mount_.Hwnd()) {
            const POINT client = mount_.ScreenPxToClientDip(screen);
            if (wa.contains(client.x, client.y)) { x = client.x; y = client.y; }
        }
        std::vector<std::wstring> paths;
        CreateNewGroupNear(x, y, paths);
    }

    // 映射文件夹 (#24): a new group showing `raw_dir` live, placed at the nearest free spot to (x, y). Shared by
    // the desktop's 「从文件夹创建分组…」 / 「将此文件夹转为分组」 and Pulse's 「映射到桌面格子」. A folder that
    // is already mapped is not mapped twice: its group is brought back into view instead.
    void CreateMappedGroupAt(const std::wstring& raw_dir, int x, int y, const std::wstring& undo_label) {
        std::wstring dir = raw_dir;
        while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        const DWORD attrs = dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(dir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ShowUndoToast(L"所选路径不是有效文件夹");
            return;
        }
        const std::wstring key = NormalizeFolderKey(dir);
        if (IsDesktopFolderKey(key)) {
            ShowUndoToast(L"桌面本身无法映射为分组");
            return;
        }
        for (size_t gi = 0; gi < state_.groups.size(); ++gi) {
            auto& og = state_.groups[gi];
            if (og.mapped_folder_path.empty() || NormalizeFolderKey(og.mapped_folder_path) != key) continue;
            const bool turned_on = !state_.settings.organize_enabled;
            state_.settings.organize_enabled = true;
            og.collapsed = false;
            RecomputeLayout();
            SaveModel();
            if (turned_on) SyncSettingsToPlugin();
            renderer_.InvalidateAll();
            ShowUndoToast(L"「" + MappedFolderLeafName(dir) + L"」已映射在分组「" + og.title + L"」中");
            return;
        }
        PushUndo(undo_label);
        model::DesktopGroup g{};
        g.id = "grp_" + std::to_string(NowUnixMs());
        while (std::any_of(state_.groups.begin(), state_.groups.end(),
                           [&](const model::DesktopGroup& o) { return o.id == g.id; })) g.id += "x";
        g.title = MappedFolderLeafName(dir);
        g.icon_glyph = L'\xE8B7';
        g.x = x;
        g.y = y;
        state_.groups.push_back(std::move(g));
        const size_t gi = state_.groups.size() - 1;
        const auto obstacles = CurrentTileObstacles();
        if (const auto spot = model::FindNearestFreeGroupSpot(state_.groups, gi, x, y, PrimaryWorkAreaClient(),
                                                              model::RectI{}, state_.settings.icon_size, obstacles)) {
            state_.groups[gi].x = spot->x;
            state_.groups[gi].y = spot->y;
        }
        const bool turned_on = !state_.settings.organize_enabled;  // a group is only seen with 整理 on
        state_.settings.organize_enabled = true;
        if (turned_on) SyncSettingsToPlugin();
        BindGroupToFolder(gi, dir, /*push_undo=*/false);
    }

    // Pulse's 「映射到桌面格子」: near the pointer when it is on this desktop, else the work area's top-left.
    void CreateMappedGroupFromPulse(const std::wstring& dir) {
        POINT screen{};
        const model::RectI wa = PrimaryWorkAreaClient();
        int x = wa.x + 24, y = wa.y + 24;
        if (GetCursorPos(&screen) && mount_.Hwnd()) {
            const POINT client = mount_.ScreenPxToClientDip(screen);
            if (wa.contains(client.x, client.y)) { x = client.x; y = client.y; }
        }
        CreateMappedGroupAt(dir, x, y, L"映射文件夹到桌面格子");
    }

    // 任意拖动 — while files are dragged over group `gi`: where they would land (caret + index), and whether
    // the pointer rests on the card's 上一页 / 下一页 (held there, the page turns: cross-page drops).
    bool UpdateItemDropSlot(size_t gi, int x, int y) {
        if (gi >= state_.groups.size() || gi >= group_views_.size()) return false;
        const auto& gv = group_views_[gi];
        if (gv.page_count > 1) {
            const bool focus_scene = state_.settings.active_scene == model::DesktopScene::Focus;
            const auto zone = renderer_.HitTestGroupCard(state_.groups[gi], gv, focus_scene,
                                                         interaction_.cleanable_installer_bytes, true, x, y);
            if (zone == render::GroupHeaderHitZone::FooterPrevPage || zone == render::GroupHeaderHitZone::FooterNextPage) {
                const int step = zone == render::GroupHeaderHitZone::FooterNextPage ? 1 : -1;
                if (drag_flip_group_ != state_.groups[gi].id || drag_flip_step_ != step) {
                    drag_flip_group_ = state_.groups[gi].id;
                    drag_flip_step_ = step;
                    if (mount_.Hwnd()) SetTimer(mount_.Hwnd(), kTimerDragPageFlip, 450, nullptr);
                }
                return true;
            }
        }
        if (!state_.groups[gi].mapped_folder_path.empty()) return false;  // a folder-backed group sorts its folder
        if (const auto slot = model::ComputeGroupDropSlot(gv, x, y)) {
            drop_insert_index_ = slot->insert_index;
            interaction_.drop_insert_caret = slot->caret;
        }
        return false;
    }

    // Keep preview and release hit testing identical, even with coalesced mouse moves.
    void UpdateItemDragTarget(int x, int y) {
        interaction_.drag_cursor_pos = {x, y};
        interaction_.drag_item_preview_rect = ItemDragRect(x, y);
        interaction_.drop_target_group_id.clear();
        interaction_.drop_insert_caret = {};
        drop_insert_index_.reset();
        interaction_.drop_target_tile_id.clear();
        interaction_.drop_target_dock = 0;
        dock_drop_key_.clear();
        interaction_.drop_hint_visible = false;
        if (state_.settings.dock_enabled && !interaction_.side_drawer_open &&
            state_.settings.active_scene != model::DesktopScene::Present &&
            live_data_.dock.HitTestBar(static_cast<float>(x), static_cast<float>(y), true)) {
            const int hit = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
            if (hit >= 0 && static_cast<size_t>(hit) < live_data_.dock.items.size() &&
                live_data_.dock.items[static_cast<size_t>(hit)].kind == render::DockBarItemKind::Trash) {
                interaction_.drop_target_dock = 2;
                interaction_.drop_hint_visible = true;
                interaction_.drop_hint_pos = {x, y};
                interaction_.drop_hint_label = L"移入回收站";
            } else if (hit >= 0 && static_cast<size_t>(hit) < live_data_.dock.items.size() &&
                       DockItemOpensFiles(live_data_.dock.items[static_cast<size_t>(hit)])) {
                const auto& app = live_data_.dock.items[static_cast<size_t>(hit)];
                interaction_.drop_target_dock = 3;
                dock_drop_key_ = app.key;
                interaction_.drop_hint_visible = true;
                interaction_.drop_hint_pos = {x, y};
                interaction_.drop_hint_label = DockOpenWithLabel(app);
            } else {
                interaction_.drop_target_dock = 1;
                interaction_.drop_hint_visible = true;
                interaction_.drop_hint_pos = {x, y};
                interaction_.drop_hint_label = L"固定到程序坞";
            }
            return;
        }
        bool on_pager = false;
        for (const size_t gi : state_.settings.organize_enabled ? GroupHitOrder() : std::vector<size_t>{}) {
            if (group_views_[gi].frame.contains(x, y)) {
                interaction_.drop_target_group_id = state_.groups[gi].id;
                on_pager = UpdateItemDropSlot(gi, x, y);
                break;
            }
        }
        if (!on_pager) DisarmDragPageFlip();
        if (interaction_.drop_target_group_id.empty() &&
            state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
            for (const auto& t : state_.tiles) {
                const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                if (!tr.contains(x, y)) continue;
                const auto vk = model::ActiveTileView(t).kind;
                if (vk == model::TileKind::StagingTray || vk == model::TileKind::RecycleBin ||
                    (vk == model::TileKind::Apps && std::any_of(state_.items.begin(), state_.items.end(),
                        [&](const auto& it) { return it.is_shortcut && interaction_.selected_paths.contains(it.path); }))) {
                    interaction_.drop_target_tile_id = t.id;
                    break;
                }
            }
        }
    }

    void CancelItemDrag() {
        if (!pending_item_drag_ && !interaction_.dragging_items) return;
        pending_item_drag_ = false;
        interaction_.dragging_items = false;
        interaction_.drag_item_count = 0;
        interaction_.drop_target_group_id.clear();
        interaction_.drop_insert_caret = {};
        drop_insert_index_.reset();
        DisarmDragPageFlip();
        interaction_.drop_target_tile_id.clear();
        interaction_.drop_target_dock = 0;
        interaction_.drop_hint_visible = false;
        dock_drop_key_.clear();
        renderer_.InvalidateAll();
    }

    void DisarmDragPageFlip() {
        if (drag_flip_group_.empty()) return;
        drag_flip_group_.clear();
        drag_flip_step_ = 0;
        if (mount_.Hwnd()) KillTimer(mount_.Hwnd(), kTimerDragPageFlip);
    }

    void FlipDragPage() {
        if (!interaction_.dragging_items || drag_flip_group_.empty()) {
            DisarmDragPageFlip();
            return;
        }
        for (const auto& gv : group_views_) {
            if (gv.group_id != drag_flip_group_ || gv.page_count <= 1) continue;
            const int next = std::clamp(gv.page_index + drag_flip_step_, 0, gv.page_count - 1);
            if (next != gv.page_index) {
                interaction_.group_pages[gv.group_id] = next;
                RefreshGroupViews();
                renderer_.InvalidateAll();
            }
            if (mount_.Hwnd()) SetTimer(mount_.Hwnd(), kTimerDragPageFlip, 700, nullptr);  // keeps turning while held
            return;
        }
        DisarmDragPageFlip();
    }

    // Files dropped on an ordinary group: they join it (from the desktop, another group or a folder-backed
    // group, whose files come back to the desktop first). Dropped between icons, they land exactly there and
    // the group switches to 手动排列 — also how a group is reordered.
    void DropItemsIntoGroup(const std::string& gid, const std::vector<std::wstring>& paths,
                            std::optional<size_t> insert_index) {
        size_t gi = state_.groups.size();
        for (size_t i = 0; i < state_.groups.size(); ++i)
            if (state_.groups[i].id == gid) gi = i;
        if (gi == state_.groups.size() || paths.empty()) return;
        // The group's order as shown, before anything moves (an insert index counts in it).
        std::vector<std::wstring> shown;
        if (gi < group_views_.size()) {
            const auto& gv = group_views_[gi];
            for (const size_t idx : gv.member_item_indices)
                if (idx < state_.items.size()) shown.push_back(state_.items[idx].path);
            // 筛选: the drop index counts the matching icons only; land before the same icon in the full order.
            if (insert_index && gv.shown_item_indices.size() != gv.member_item_indices.size())
                insert_index = model::FilteredToMemberIndex(gv.member_item_indices, gv.shown_item_indices, *insert_index);
        }
        // Dragged files in the order the user sees them: the group's order first, then the rest.
        std::vector<std::wstring> dragged;
        for (const auto& p : shown)
            if (interaction_.selected_paths.contains(p) || std::find(paths.begin(), paths.end(), p) != paths.end())
                dragged.push_back(p);
        for (const auto& p : paths)
            if (std::find(dragged.begin(), dragged.end(), p) == dragged.end()) dragged.push_back(p);

        PushUndo(insert_index ? l10n::Get(l10n::StringId::DesktopGroupReorderItems) : l10n::Get(l10n::StringId::DesktopGroupAddItems));
        std::vector<std::wstring> landed;    // the same files at their paths now (a folder group's moved out)
        const auto dest_keys = EvacuateMappedItemsToDesktop(dragged, &landed);
        for (auto& it : state_.items) {
            if (dest_keys.contains(NormalizeFolderKey(it.path))) {
                it.pinned_group_id = gid;
                it.force_loose = false;
            }
        }
        bool switched = false;
        if (insert_index) {
            // Translate the index from `shown` (with the dragged files still in it) to the composed order.
            switched = model::ApplyGroupManualOrder(state_.groups, gid,
                                                    model::ComposeManualOrder(shown, landed, *insert_index));
        } else if (state_.groups[gi].sort_by == model::GroupSortBy::Manual) {
            // Joined at the end of a hand-ordered group: keep the order, append them.
            model::ApplyGroupManualOrder(state_.groups, gid,
                                         model::ComposeManualOrder(shown, landed, shown.size()));
        }
        RecomputeLayout();
        SaveModel();
        if (switched) ShowUndoToast(l10n::Get(l10n::StringId::DesktopGroupSwitchedManual));
    }

    void PerformUndo() {
        if (last_undo_is_ai_archive_ && !last_ai_archive_undo_.empty()) {
            size_t restored_files = 0;
            model::DesktopModelState restored_model = state_;
            if (ai::UndoAiArchiveTransaction(last_ai_archive_undo_, restored_model, &restored_files)) {
                last_ai_archive_undo_ = {};
                last_undo_is_ai_archive_ = false;
                pending_ai_archive_toast_count_ = 0;
                state_ = std::move(restored_model);
                RefreshDesktopItems();
                RefreshLiveTileData();
                RefreshHealthStats();
                renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
                RecomputeLayout();
                SaveModel();
                SyncSettingsToPlugin();
                renderer_.InvalidateAll();
                overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                overlays_.ShowToast(PrimaryWorkAreaScreen(),
                                    L"已无损恢复 " + std::to_wstring(restored_files) + L" 个归档文件至桌面原位");
                SyncOverlayInteractionFlags();
            }
            return;
        }
        if (undo_.Undo(state_)) {
            SyncWatcherDirectories();
            RefreshDesktopItems();
            RefreshLiveTileData();
            RefreshHealthStats();
            renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
            RecomputeLayout();
            SaveModel();
            SyncSettingsToPlugin();
            renderer_.InvalidateAll();
        }
    }

    // The 日历 Dock icon shows today's date: repaint it when the day turns over (even with the
    // .dk-sys clock, which repaints every minute, switched off).
    void TickDockCalendarDay() {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        if (now.wDay == dock_calendar_day_) return;
        const bool first = dock_calendar_day_ == 0;
        dock_calendar_day_ = now.wDay;
        if (first) return;
        const auto& items = live_data_.dock.items;
        if (std::any_of(items.begin(), items.end(), [](const render::DockBarItem& it) { return render::IsDockCalendarApp(it); })) {
            InvalidateDockBar();
        }
    }

    void OnDownloadsChanged(const live::DownloadSnapshot& snap) {
        auto& dock = live_data_.dock;
        const int fresh = live::ApplyDockDownloads(dock, snap, downloads_seen_finished_);
        if (fresh > 0 && !dock.focus_mode) {
            const int idx = dock.FindItemIndexByKey(L"special:downloads");
            if (idx >= 0) dock.items[static_cast<size_t>(idx)].bounce_start_ms = NowAnimMs();
            StartAnimClock();
        }
        InvalidateDockBar();
    }

    void ShowInfoToast(const std::wstring& msg) {
#ifdef PULSE_DESKTOP_DRAG_TEST
        test_info_toasts_.push_back(msg);
#endif
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.ShowToast(PrimaryWorkAreaScreen(), msg);
        SyncOverlayInteractionFlags();
    }

    void ShowUndoToast(const std::wstring& msg) {
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.ShowToast(PrimaryWorkAreaScreen(), msg, L"撤销", [this]() { PerformUndo(); });
        SyncOverlayInteractionFlags();
    }

    std::vector<overlays::SearchHitEntry> BuildLocalSearchHits(std::wstring_view q) const {
        std::vector<overlays::SearchHitEntry> local;
        if (q.empty()) return local;
        for (size_t idx = 0; idx < state_.items.size(); ++idx) {
            const auto& it = state_.items[idx];
            if (!model::MatchesDesktopSearchQuery(it, q)) continue;
            std::wstring loc = L"桌面";
            for (size_t gi = 0; gi < group_views_.size() && gi < state_.groups.size(); ++gi) {
                const auto& gv = group_views_[gi];
                if (std::find(gv.member_item_indices.begin(), gv.member_item_indices.end(), idx) !=
                    gv.member_item_indices.end() ||
                    it.pinned_group_id == state_.groups[gi].id) {
                    loc = state_.groups[gi].title;
                    break;
                }
            }
            local.push_back({it.path, it.name, it.size_bytes, it.is_folder, true, std::move(loc)});
        }
        return local;
    }

    void LaunchPulseUriFallback(std::wstring_view uri) const {
        if (uri.empty() || parent_pid_ == 0) return;
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent_pid_);
        if (!proc) return;
        wchar_t pulse_exe[MAX_PATH * 4]{};
        DWORD len = ARRAYSIZE(pulse_exe);
        const BOOL ok = QueryFullProcessImageNameW(proc, 0, pulse_exe, &len);
        CloseHandle(proc);
        if (!ok || len == 0) return;

        AllowSetForegroundWindow(ASFW_ANY);
        std::wstring cmdline = L"\"" + std::wstring(pulse_exe, len) + L"\" \"" + std::wstring(uri) + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(pulse_exe, cmdline.data(), nullptr, nullptr, FALSE,
                           0, nullptr, nullptr, &si, &pi)) {
            if (pi.dwProcessId != 0) AllowSetForegroundWindow(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    void OpenPathInPulseOrShell(const std::wstring& path, const model::RectI* client_origin_rc = nullptr) {
        if (path.empty()) return;
        if (pipe_.IsConnected()) {
            AllowSetForegroundWindow(ASFW_ANY);
            RECT scr{0, 0, 0, 0};
            if (client_origin_rc && mount_.Hwnd()) {
                const POINT tl = mount_.ClientDipToScreenPx(POINT{client_origin_rc->x, client_origin_rc->y});
                const POINT br = mount_.ClientDipToScreenPx(POINT{client_origin_rc->right(), client_origin_rc->bottom()});
                scr = RECT{tl.x, tl.y, br.x, br.y};
            }
            char rect_json[160]{};
            std::snprintf(rect_json, sizeof(rect_json),
                          ",\"rect_x\":%ld,\"rect_y\":%ld,\"rect_w\":%ld,\"rect_h\":%ld",
                          scr.left, scr.top, scr.right - scr.left, scr.bottom - scr.top);
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"open\",\"path\":" + ipc::JsonQuoteWide(path) + rect_json + "}");
        } else {
            LaunchAsync(path);
        }
    }

    // -----------------------------------------------------------------------
    // Overlays & OLE Drag-Drop Wiring
    // -----------------------------------------------------------------------
    void SetupOverlays() {
        overlays::OverlayCallbacks cb{};
        cb.on_menu_command = [this](const std::string& cmd, const overlays::ContextMenuSpec& spec) {
            ExecuteContextMenuCommand(cmd, spec);
        };
        cb.on_invoke_shell_verb = [this](uint64_t sid, uint32_t iid, const std::wstring& verb) {
            const std::string json = "{\"session_id\":" + std::to_string(sid) +
                                     ",\"item_id\":" + std::to_string(iid) +
                                     ",\"verb\":" + ipc::JsonQuoteWide(verb) + "}";
            pipe_.Send(ipc::MessageType::ShellMenuInvokeReq, ++next_req_id_, json);
        };
        cb.on_close_shell_session = [this](uint64_t sid) {
            const std::string json = "{\"session_id\":" + std::to_string(sid) + ",\"close\":true}";
            pipe_.Send(ipc::MessageType::ShellMenuInvokeReq, ++next_req_id_, json);
        };
        cb.on_prepare_menu_underlay = [this](POINT anchor_screen_px) {
            renderer_.CaptureMenuUnderlay(
                anchor_screen_px, state_, group_views_, tile_board_rect_, live_data_, interaction_);
        };
        cb.on_search_query_changed = [this](const std::wstring& q) {
            interaction_.search_highlight_query = q;
            if (!q.empty()) {
                bool page_changed = false;
                for (const auto& gv : group_views_) {
                    if (gv.page_count <= 1 || gv.page_capacity == 0) continue;
                    auto matches = [&](size_t idx) {
                        return idx < state_.items.size() &&
                               model::MatchesDesktopSearchQuery(state_.items[idx], q);
                    };
                    bool visible_has_match = false;
                    for (size_t idx : gv.visible_item_indices) {
                        if (matches(idx)) {
                            visible_has_match = true;
                            break;
                        }
                    }
                    if (!visible_has_match) {
                        for (size_t pos = 0; pos < gv.shown_item_indices.size(); ++pos) {
                            if (matches(gv.shown_item_indices[pos])) {
                                interaction_.group_pages[gv.group_id] = static_cast<int>(pos / gv.page_capacity);
                                page_changed = true;
                                break;
                            }
                        }
                    }
                }
                if (page_changed) {
                    RefreshGroupViews();
                }
            }
            overlays_.UpdateLocalSearchHits(BuildLocalSearchHits(q));
            renderer_.InvalidateAll();
            if (!q.empty()) {
                pipe_.Send(ipc::MessageType::SearchQueryReq, ++next_req_id_,
                           "{\"query\":" + ipc::JsonQuoteWide(q) + "}");
            }
        };
        cb.on_open_path = [this](const std::wstring& p) {
            interaction_.search_highlight_query.clear();
            SyncOverlayInteractionFlags();
            renderer_.InvalidateAll();
            if (!p.empty()) LaunchAsync(p);
        };
        cb.on_open_search_in_pulse = [this](const std::wstring& q) {
            interaction_.search_highlight_query.clear();
            SyncOverlayInteractionFlags();
            renderer_.InvalidateAll();
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"search\",\"query\":" + ipc::JsonQuoteWide(q) + "}");
        };
        cb.on_execute_health_action = [this](bool archive, const std::vector<std::wstring>& paths) {
            ExecuteHealthRemediation(archive, paths);
        };
        cb.on_undo_requested = [this]() { PerformUndo(); };
        auto apply_beautify = [this](const model::BeautifySettings& s, bool dragging) {
            const bool wp_changed = (s.wallpaper_preset != state_.settings.wallpaper_preset) ||
                                    (s.dark_mode != state_.settings.dark_mode);
            const bool dock_pos_changed = (s.dock_position != state_.settings.dock_position);
            const bool dock_vis_changed =
                (s.dock_enabled != state_.settings.dock_enabled) ||
                (s.dock_hide_mode != state_.settings.dock_hide_mode) ||
                dock_pos_changed;
            const bool layout_changed =
                (s.icon_size != state_.settings.icon_size) ||
                (s.tiles_enabled != state_.settings.tiles_enabled) ||
                (s.dock_enabled != state_.settings.dock_enabled) ||
                dock_pos_changed ||
                (s.organize_enabled != state_.settings.organize_enabled) ||
                (s.active_scene != state_.settings.active_scene) ||
                (s.icons_hidden != state_.settings.icons_hidden);
            state_.settings = s;
            if (dock_pos_changed) {
                dock_bar_pointer_inside_ = false;
                dock_bar_hover_presence_ = 0.0f;
                dock_bar_target_x_ = -1.0f;
                dock_bar_smooth_x_ = -1.0f;
                dock_bar_hovered_idx_ = -1;
                interaction_.dock_bar_hovered = false;
                interaction_.dock_bar_tooltip_index = -1;
                interaction_.dock_bar_tooltip_alpha = 0.0f;
            }
            if (dock_vis_changed) {
                dock_bar_last_reveal_touch_ms_ = NowAnimMs();
                EvaluateDockAutoHide(NowAnimMs());
                StartAnimClock();
                media_monitor_.SetEnabled(WantMediaSessions());
                SyncDockNowPlaying();
            }
            if (wp_changed) {
                RefreshLiveWallpaperState();
                renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
                SyncSystemDesktopWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode, false);
            }
            video_ctrl_.SetGlassLiveRate(state_.settings.glass_live_rate);
            if (!dragging) {
                overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            }
            if (layout_changed) {
                RecomputeLayout();
            }
            if (!dragging) {
                SaveModel();
                SyncSettingsToPlugin();
            }
            renderer_.InvalidateAll();
        };
        cb.on_beautify_changed = [apply_beautify](const model::BeautifySettings& s) {
            apply_beautify(s, false);
        };
        cb.on_beautify_live_changed = apply_beautify;
        cb.on_set_video_wallpaper = [this](const std::wstring& path) { SetVideoWallpaperPath(path); };
        cb.on_pick_video_wallpaper = [this]() { PickAndSetVideoWallpaper(); };
        cb.on_toggle_video_pause = [this]() { video_ctrl_.ToggleManualPause(); };
        cb.on_set_video_fill_mode = [this](video::VideoFillMode fm) { video_ctrl_.SetFillMode(fm); };
        cb.on_cancel_video_optimize = [this]() { video_ctrl_.CancelOptimize(); };
        cb.on_confirm_heavy_video_optimize = [this]() { video_ctrl_.ConfirmHeavyOptimize(); };
        cb.on_open_codec_store = [](const std::wstring& uri) {
            if (!uri.empty()) ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        };
        cb.on_enable_icon_takeover = [this]() {
            if (mount_.EnableIconTakeover()) {
                video_ctrl_.SetIconTakeoverActive(true);
            }
        };
        cb.on_toggle_widget_tile = [this](model::TileKind wk) {
            PushUndo(L"切换桌面小工具");
            auto it = std::find_if(state_.tiles.begin(), state_.tiles.end(),
                                   [wk](const model::DesktopTile& t) {
                                       if (t.kind == wk) return true;
                                       for (const auto& m : t.stack) if (m.kind == wk) return true;
                                       return false;
                                   });
            if (it != state_.tiles.end()) {
                if (it->stack.size() > 1) {
                    std::erase_if(it->stack, [wk](const model::TileStackEntry& m) { return m.kind == wk; });
                    it->stack_index = std::clamp(it->stack_index, 0, static_cast<int>(it->stack.size()) - 1);
                    if (it->stack.size() == 1) {
                        it->kind = it->stack[0].kind;
                        it->title = it->stack[0].title;
                        it->target_path = it->stack[0].target_path;
                        it->analog_clock = it->stack[0].analog_clock;
                        it->stack.clear();
                        it->stack_index = 0;
                    }
                } else {
                    state_.tiles.erase(it);
                }
            } else {
                InsertOrStackWidgetKind(wk);
            }
            RecomputeLayout();
            SaveModel();
            if (overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer) {
                overlays_.OpenBeautifyDrawer(PrimaryWorkAreaScreen(), state_.settings, ActiveWidgetKinds());
            } else if (overlays_.ActiveKind() == overlays::OverlayKind::WidgetGalleryDrawer) {
                overlays_.UpdateWidgetGalleryTiles(state_.tiles);
            }
            renderer_.InvalidateAll();
        };
        cb.on_request_open_widget_gallery = [this](std::optional<model::TileKind> wk) {
            OpenWidgetGallery(wk, std::nullopt);
        };
        cb.on_add_widget_tile = [this](model::TileKind wk, model::TileSize sz, std::optional<model::PointI> target_cell) {
            if (wk == model::TileKind::Apps) {
                state_.settings.dock_enabled = true;
                RefreshLiquidDockBar(false);
                SaveModel();
                overlays_.Dismiss();
                renderer_.InvalidateAll();
                ShowUndoToast(L"已开启底部液态玻璃程序坞");
                return;
            }
            if (model::BoardHasKind(state_.tiles, wk)) {
                overlays_.UpdateWidgetGalleryTiles(state_.tiles);
                return;
            }
            PushUndo(L"添加小组件");
            state_.settings.tiles_enabled = true;
            if (wk == model::TileKind::StagingTray) state_.settings.sync_staging_tray = true;
            model::DesktopTile nt = MakeWidgetTileForKind(wk, sz);

            const bool any_free = std::any_of(state_.tiles.begin(), state_.tiles.end(),
                                              [](const model::DesktopTile& t) { return t.free_placed; });
            auto fits_at = [&](int c, int r, model::TileSize s) -> bool {
                if (any_free) return false;
                if (c < 0 || r < 0 || c + s.cols > model::kTileCols || r + s.rows > model::kTileRows) return false;
                for (const auto& o : state_.tiles) {
                    const bool ox = !(c + s.cols <= o.col || o.col + o.size.cols <= c);
                    const bool oy = !(r + s.rows <= o.row || o.row + o.size.rows <= r);
                    if (ox && oy) return false;
                }
                return true;
            };

            bool placed = false;
            if (target_cell && fits_at(target_cell->x, target_cell->y, sz)) {
                nt.col = target_cell->x;
                nt.row = target_cell->y;
                state_.tiles.push_back(nt);
                placed = true;
            } else if (!any_free && model::FindFreeTileCell(state_.tiles, sz)) {
                const auto free_spot = *model::FindFreeTileCell(state_.tiles, sz);
                nt.col = free_spot.x;
                nt.row = free_spot.y;
                state_.tiles.push_back(nt);
                placed = true;
            } else {
                auto ins = !any_free ? model::InsertNewTile(state_.tiles, nt) : model::TilePlacementResult{};
                if (ins.valid) {
                    state_.tiles = std::move(ins.updated_tiles);
                    placed = true;
                } else {
                    const model::RectI wa = PrimaryWorkAreaClient();
                    const model::RectI br = !tile_board_rect_.empty() ? tile_board_rect_ : model::ComputeTileBoardRect(wa, true);
                    nt.w = model::DefaultTileSpanPx(sz.cols);
                    nt.h = model::DefaultTileSpanPx(sz.rows);
                    const model::PointI spot = model::FindFreeDesktopSpotForTile(
                        state_.tiles, CurrentGroupFrames(), wa, br, nt.w, nt.h);
                    nt.free_placed = true;
                    nt.x = spot.x;
                    nt.y = spot.y;
                    state_.tiles.push_back(nt);
                    placed = true;
                }
            }

            if (!placed) {
                model::DesktopModelState discarded = state_;
                undo_.Undo(discarded);
                return;
            }

            if (wk == model::TileKind::Weather) RequestWeather(true);
            if (wk == model::TileKind::System) SampleSystemMetrics();
            if (wk == model::TileKind::MediaPlayer) {
                media_monitor_.SetEnabled(true);
                media_monitor_.RequestRefresh();
            }
            if (wk == model::TileKind::Battery) {
                live_data_.battery = live::SampleBatteryPower(true);
                last_battery_sample_ms_ = GetTickCount64();
                last_bt_sample_ms_ = last_battery_sample_ms_;
            }
            RefreshLiveTileData();
            RecomputeLayout();
            SaveModel();
            SyncSettingsToPlugin();
            if (overlays_.ActiveKind() == overlays::OverlayKind::WidgetGalleryDrawer) {
                overlays_.UpdateWidgetGalleryTiles(state_.tiles);
            }
            renderer_.InvalidateAll();
        };
        cb.on_tray_remove_item = [this](uint64_t id) {
            pipe_.Send(ipc::MessageType::TrayMutateReq, ++next_req_id_,
                       "{\"op\":\"remove\",\"item_id\":" + std::to_string(id) + "}");
        };
        cb.on_tray_clear = [this]() {
            pipe_.Send(ipc::MessageType::TrayMutateReq, ++next_req_id_, "{\"op\":\"clear\"}");
        };
        cb.on_tray_release_to_desktop = [this]() {
            const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
            if (!desk.empty()) {
                pipe_.Send(ipc::MessageType::TrayMutateReq, ++next_req_id_,
                           "{\"op\":\"release\",\"dest\":" + ipc::JsonQuoteWide(desk) + "}");
            }
        };
        cb.on_tray_open_in_pulse = [this]() {
            const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"tray\",\"path\":" + ipc::JsonQuoteWide(desk) + "}");
        };
        cb.on_group_rule_changed = [this](const auto& gid, const auto& rule) { ApplyGroupRule(gid, rule); };
        cb.on_sticky_note_changed = [this](const std::string& tid, const std::wstring& body) {
            if (tid == "@weather_city") {
                std::wstring line = body.substr(0, body.find(L'\n'));
                while (!line.empty() && (line.back() == L' ' || line.back() == L'\r')) line.pop_back();
                if (line != state_.settings.weather_city) {
                    state_.settings.weather_city = line;
                    RequestWeather(true);
                    SaveModel();
                    SyncSettingsToPlugin();
                    renderer_.InvalidateAll();
                }
                return;
            }
            if (tid.starts_with("@title:")) {
                for (auto& t : state_.tiles) {
                    if (t.id != tid.substr(7)) continue;
                    std::wstring line = body.substr(0, body.find(L'\n'));
                    t.look.title_override = line == model::ActiveTileView(t).title ? std::wstring{} : line;
                }
                SaveModel();
                renderer_.InvalidateAll();
                return;
            }
            if (tid.starts_with("@countdown_title:")) {
                const std::string target_id = tid.substr(17);
                std::wstring line = body.substr(0, body.find(L'\n'));
                while (!line.empty() && (line.back() == L' ' || line.back() == L'\r')) line.pop_back();
                for (auto& t : state_.tiles) {
                    if (t.id == target_id) {
                        t.title = line.empty() ? L"倒数日" : line;
                        t.look.title_override.clear();
                        break;
                    }
                }
                SaveModel();
                RefreshWidgetDetail(model::TileKind::Countdown);
                renderer_.InvalidateAll();
                return;
            }
            if (tid.starts_with("@countdown_date:")) {
                const std::string target_id = tid.substr(16);
                std::wstring line = body.substr(0, body.find(L'\n'));
                while (!line.empty() && (line.back() == L' ' || line.back() == L'\r')) line.pop_back();
                while (!line.empty() && line.front() == L' ') line.erase(line.begin());
                int y = 0, m = 0, d = 0;
                if (line.empty() || live::ParseIsoDate(line, y, m, d)) {
                    for (auto& t : state_.tiles) {
                        if (t.id == target_id) {
                            if (line.empty()) {
                                t.countdown_date.clear();
                            } else {
                                wchar_t iso[16]{};
                                std::swprintf(iso, ARRAYSIZE(iso), L"%04d-%02d-%02d", y, m, d);
                                t.countdown_date = iso;
                            }
                            break;
                        }
                    }
                    SaveModel();
                    RefreshWidgetDetail(model::TileKind::Countdown);
                    renderer_.InvalidateAll();
                } else {
                    ShowUndoToast(L"日期格式应为 YYYY-MM-DD（如 2027-01-01）");
                }
                return;
            }
            if (tid == "@todos") {
                // One to-do per line; a line kept from before keeps its tick.
                std::vector<model::TodoItem> next;
                size_t start = 0;
                while (start <= body.size()) {
                    size_t nl = body.find(L'\n', start);
                    std::wstring line = body.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
                    while (!line.empty() && (line.back() == L' ' || line.back() == L'\r')) line.pop_back();
                    if (!line.empty()) {
                        bool done = false;
                        for (const auto& old : state_.todos) if (old.text == line) done = old.done;
                        next.push_back({line, done});
                    }
                    if (nl == std::wstring::npos) break;
                    start = nl + 1;
                }
                state_.todos = std::move(next);
                SaveModel();
                renderer_.InvalidateAll();
                return;
            }
            for (auto& t : state_.tiles) {
                if (t.id == tid) {
                    t.note_body = body;
                    break;
                }
            }
            SaveModel();
            renderer_.InvalidateAll();
        };
        cb.on_ai_open_assistant_settings = [this]() {
            if (!RequireAiOrganizerEnabled()) return;
            overlays_.Dismiss();
            if (pipe_.IsConnected()) {
                pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                           "{\"mode\":\"open\",\"path\":\"pulse:settings:assistant\"}");
            }
        };
        cb.on_ai_request_plan = [this](ai::AiOrganizeStrategy strat,
                                       const std::wstring& custom_prompt,
                                       bool force_local) {
            StartAiPlanRequest(strat, custom_prompt, force_local);
        };
        cb.on_ai_cancel = [this]() {
            if (!RequireAiOrganizerEnabled()) return;
            if (active_ai_session_) {
                active_ai_session_->Cancel();
                active_ai_session_.reset();
            }
            ++ai_req_seq_;
            if (!ai_view_state_.plan.groups.empty()) {
                ai_view_state_.phase = overlays::AiDrawerPhase::PlanReady;
            } else if (!ai_view_state_.connection.configured) {
                ai_view_state_.phase = overlays::AiDrawerPhase::UnconfiguredGuide;
            } else {
                std::vector<ai::DesktopAiCandidate> cands;
                std::vector<ai::ExistingDesktopFolder> existing_dirs;
                const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
                ai::CollectDesktopAiContext(desk, state_.items, state_.groups, NowUnixMs(), cands, existing_dirs);
                ai_view_state_.plan = ai::BuildSmartLocalOrganizePlan(
                    desk, ai_view_state_.strategy, ai_view_state_.custom_instruction, cands, existing_dirs);
                ai_view_state_.phase = overlays::AiDrawerPhase::PlanReady;
            }
            if (overlays_.ActiveKind() == overlays::OverlayKind::AiOrganizeDrawer) {
                overlays_.UpdateAiOrganizeDrawer(ai_view_state_);
            }
        };
        cb.on_ai_execute_archive = [this](const ai::AiOrganizePlan& plan, bool pin_created_folders) {
            ExecuteAiArchiveAndRecordUndo(plan, pin_created_folders);
        };
        cb.on_ai_apply_virtual_groups = [this](const ai::AiOrganizePlan& plan) {
            if (!RequireAiOrganizerEnabled()) return;
            PushUndo(L"AI 虚拟分组整理");
            state_.settings.organize_enabled = true;
            const model::RectI wa = PrimaryWorkAreaClient();
            const model::RectI br = model::ComputeTileBoardRect(wa, state_.settings.tiles_enabled);
            ai::ApplyAiPlanAsVirtualGroups(plan, state_, wa, br);
            overlays_.Dismiss();
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
            ShowUndoToast(L"已按 AI 方案更新桌面虚拟分组");
        };
        cb.on_ai_open_desktop_in_pulse = [this]() {
            if (!RequireAiOrganizerEnabled()) return;
            OpenPathInPulseOrShell(mount::ResolveKnownFolder(FOLDERID_Desktop));
        };
        cb.on_dock_volume_changed = [this](int new_vol_pct, bool /*dragging*/) {
            live_data_.dock.sys_snap.volume_pct = std::clamp(new_vol_pct, 0, 100);
            live_data_.dock.sys_snap.muted = (new_vol_pct <= 0);
            live::SetMasterAudioVolume(new_vol_pct);
            InvalidateDockBar();
        };
        cb.on_dock_panel_action = [this](const std::string& cmd) {
            HandleDockSystemPanelAction(cmd);
        };
        cb.on_app_drawer_launch = [this](const model::AppDrawerRawItem& app, bool run_as_admin) {
            if (run_as_admin && !app.is_uwp && !app.target_path.empty()) {
                AllowSetForegroundWindow(ASFW_ANY);
                std::wstring target = app.target_path;
                std::thread([target = std::move(target)] {
                    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                    SHELLEXECUTEINFOW sei{};
                    sei.cbSize = sizeof(sei);
                    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS;
                    sei.lpVerb = L"runas";
                    sei.lpFile = target.c_str();
                    sei.nShow = SW_SHOWNORMAL;
                    if (ShellExecuteExW(&sei) && sei.hProcess) {
                        CloseHandle(sei.hProcess);
                    }
                    if (SUCCEEDED(com)) CoUninitialize();
                }).detach();
                return;
            }
            const std::wstring& launch = !app.launch_uri.empty() ? app.launch_uri : app.target_path;
            if (!launch.empty()) {
                LaunchDetached(launch);
            }
        };
        cb.on_app_drawer_open_location = [this](const model::AppDrawerRawItem& app) {
            const std::wstring& target = !app.target_path.empty() ? app.target_path : app.shortcut_path;
            if (target.empty()) return;
            if (pipe_.IsConnected()) {
                for (const auto& it : live_data_.dock.items) {
                    if (it.kind == render::DockBarItemKind::App &&
                        it.title == L"Pulse" && !it.windows.empty()) {
                        if (IsIconic(it.windows.front())) ActivateWindowReliably(it.windows.front());
                        break;
                    }
                }
                AllowSetForegroundWindow(ASFW_ANY);
                pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                           "{\"mode\":\"reveal\",\"path\":" + ipc::JsonQuoteWide(target) + "}");
            } else {
                LaunchDetached(L"explorer.exe", L"/select,\"" + target + L"\"");
            }
        };
        cb.on_app_drawer_properties = [](const model::AppDrawerRawItem& app) {
            const std::wstring& target = !app.target_path.empty() ? app.target_path : app.shortcut_path;
            if (target.empty()) return;
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_INVOKEIDLIST;
            sei.lpVerb = L"properties";
            sei.lpFile = target.c_str();
            sei.nShow = SW_SHOWNORMAL;
            ShellExecuteExW(&sei);
        };
        cb.on_app_drawer_is_pinned_to_dock = [this](const model::AppDrawerRawItem& app) {
            return IsAppDrawerItemPinnedToDock(app);
        };
        // 正在运行 under the best match: the Dock already lists every running app with a window.
        cb.on_app_drawer_is_running = [this](const model::AppDrawerRawItem& app) {
            auto same = [](const std::wstring& a, const std::wstring& b) {
                return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
            };
            for (const auto& it : live_data_.dock.items) {
                if (it.kind != render::DockBarItemKind::App || !it.running || it.is_ghost) continue;
                if (same(it.aumid, app.aumid) || same(it.launch_path, app.target_path) ||
                    same(it.launch_path, app.launch_uri)) {
                    return true;
                }
            }
            return false;
        };
        cb.on_app_drawer_toggle_dock_pin = [this](const model::AppDrawerRawItem& app, bool pin) {
            const std::wstring pin_path = (!app.is_uwp && !app.target_path.empty())
                                              ? app.target_path
                                              : app.launch_uri;
            PinOrUnpinDockPath(pin_path, pin, app.launch_uri, /*show_toast=*/false);
        };
        cb.on_app_drawer_state_changed = [](const model::AppDrawerState& st) {
            const std::wstring path = model::DefaultAppDrawerStateFilePath(mount::DefaultLayoutStateFilePath());
            model::SaveAppDrawerStateFile(path, st);
        };
        cb.on_app_drawer_request_refresh = [this]() {
            app_drawer_scanner_.RequestScan(mount_.Hwnd(), kMsgAppDrawerScanReady, /*force_refresh=*/true);
        };
        cb.on_render_widget_preview = [this](model::TileKind kind, model::TileSize size, std::vector<uint8_t>& bgra,
                                             uint32_t& w, uint32_t& h) -> bool {
            // A small renderer of its own, alive only while the 添加小组件 drawer is open.
            if (!preview_renderer_) {
                preview_renderer_ = std::make_unique<render::DesktopRenderer>();
                if (!preview_renderer_->InitializeOffscreen(4 * model::kTileUnitPx + 3 * model::kTileGapPx + 16,
                                                            4 * model::kTileUnitPx + 3 * model::kTileGapPx + 16)) {
                    preview_renderer_.reset();
                    return false;
                }
            }
            model::DesktopTile t{};
            t.id = "gallery-preview";
            t.kind = kind;
            t.size = size;
            t.live_content = true;
            t.analog_clock = true;
            return preview_renderer_->RenderTilePixels(t, state_, live_data_, bgra, w, h);
        };
        cb.on_overlay_dismissed = [this]() {
            preview_renderer_.reset();  // the drawer's preview renderer goes with it
            last_activity_tick_ = GetTickCount64();
            working_set_trimmed_ = false;
            interaction_.dock_sys_open_kind = render::DockSysSlotKind::None;
            interaction_.dock_sys_open_tray_idx = -1;
            if (active_ai_session_) {
                active_ai_session_->Cancel();
                active_ai_session_.reset();
            }
            interaction_.search_highlight_query.clear();
            RecomputeLayout();
            renderer_.InvalidateAll();
            const size_t moved = std::exchange(pending_ai_archive_toast_count_, 0);
            if (moved > 0 && last_undo_is_ai_archive_ && !last_ai_archive_undo_.empty()) {
                ShowUndoToast(L"已归档 " + std::to_wstring(moved) + L" 项到桌面子目录");
            }
        };

        overlays_.Initialize(std::move(cb));
        overlays_.SetAppDrawerScanner(&app_drawer_scanner_);
        overlays_.SetBackdropSource(&renderer_.Backdrop(), renderer_.DeviceContext());
        overlays_.SetLiveWallpaperSource(&renderer_.LiveWallpaper(), renderer_.D2dDevice());
    }

    void SetupDropTarget() {
        overlays::DropTargetCallbacks dcb{};
        dcb.hit_test_zone = [this](model::PointI pt) {
            overlays::DropZoneQueryResult z{};
            z.kind = overlays::DropZoneKind::BareDesktop;
            if (state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                state_.settings.active_scene != model::DesktopScene::Present &&
                live_data_.dock.HitTestBar(static_cast<float>(pt.x), static_cast<float>(pt.y), dock_bar_pointer_inside_)) {
                const int hit = live_data_.dock.HitTestItem(static_cast<float>(pt.x), static_cast<float>(pt.y));
                if (hit >= 0 && static_cast<size_t>(hit) < live_data_.dock.items.size() &&
                    live_data_.dock.items[static_cast<size_t>(hit)].kind == render::DockBarItemKind::Trash) {
                    z.kind = overlays::DropZoneKind::DockTrash;
                    return z;
                }
                if (hit >= 0 && static_cast<size_t>(hit) < live_data_.dock.items.size() &&
                    DockItemTakesFilesAsFolder(live_data_.dock.items[static_cast<size_t>(hit)])) {
                    const auto& folder = live_data_.dock.items[static_cast<size_t>(hit)];
                    z.kind = overlays::DropZoneKind::DockFolder;
                    z.target_title = folder.title;
                    z.target_path = folder.launch_path;
                    z.hint = FormatWithTitle(l10n::StringId::DockSpringMoveFormat, folder.title);
                    z.hint_copy = FormatWithTitle(l10n::StringId::DockSpringCopyFormat, folder.title);
                    ArmSpringLoad(folder.key);
                    return z;
                }
                spring_key_.clear();
                if (hit >= 0 && static_cast<size_t>(hit) < live_data_.dock.items.size() &&
                    DockItemOpensFiles(live_data_.dock.items[static_cast<size_t>(hit)])) {
                    const auto& app = live_data_.dock.items[static_cast<size_t>(hit)];
                    z.kind = overlays::DropZoneKind::DockApp;
                    z.target_title = app.title;
                    z.target_path = app.key;
                    z.hint = DockOpenWithLabel(app);
                    if (DockItemSpringsWindow(app)) ArmSpringLoad(app.key);
                    return z;
                }
                z.kind = overlays::DropZoneKind::DockBar;
                return z;
            }
            spring_key_.clear();
            for (const size_t i : GroupHitOrder()) {
                if (group_views_[i].frame.contains(pt.x, pt.y)) {
                    z.kind = overlays::DropZoneKind::GroupCard;
                    z.target_id = state_.groups[i].id;
                    z.target_title = state_.groups[i].title;
                    z.target_path = state_.groups[i].mapped_folder_path;
                    return z;
                }
            }
            if (state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
                for (const auto& t : state_.tiles) {
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    if (!tr.contains(pt.x, pt.y)) continue;
                    if (t.kind == model::TileKind::StagingTray) {
                        z.kind = overlays::DropZoneKind::StagingTrayTile;
                        z.target_id = t.id;
                        return z;
                    }
                    if (t.kind == model::TileKind::RecycleBin) {
                        z.kind = overlays::DropZoneKind::RecycleBinTile;
                        z.target_id = t.id;
                        return z;
                    }
                    if (t.kind == model::TileKind::PinnedFolder && !t.target_path.empty()) {
                        z.kind = overlays::DropZoneKind::PinnedFolderTile;
                        z.target_id = t.id;
                        z.target_title = t.title;
                        z.target_path = t.target_path;
                        return z;
                    }
                }
            }
            return z;
        };
        dcb.on_drag_hint = [this](bool vis, model::PointI pt, const std::wstring& lbl) {
            if (vis) CancelHoverPreview();
            interaction_.drop_hint_visible = vis;
            UpdateGroupHoverAt(pt.x, pt.y, vis, GetTickCount64());
            interaction_.drop_hint_pos = pt;
            interaction_.drop_hint_label = lbl;
            renderer_.InvalidateAll();
            renderer_.Tick(state_, group_views_, tile_board_rect_, live_data_, interaction_);
        };
        dcb.on_drop_files = [this](const overlays::DropZoneQueryResult& zone, model::PointI pt,
                                   const std::vector<std::wstring>& paths, DWORD key_state, DWORD& /*eff*/) {
            spring_key_.clear();
            if (zone.map_folder && paths.size() == 1) {   // Alt + one folder: 映射, the folder stays put
                if (zone.kind == overlays::DropZoneKind::BareDesktop) {
                    CreateMappedGroupAt(paths.front(), pt.x, pt.y, L"拖放映射文件夹");
                    return;
                }
                for (size_t gi = 0; gi < state_.groups.size(); ++gi) {
                    if (state_.groups[gi].id == zone.target_id) {
                        BindGroupToFolder(gi, paths.front(), /*push_undo=*/true);
                        break;
                    }
                }
                return;
            }
            if (zone.kind == overlays::DropZoneKind::DockFolder) {
                const DWORD eff = overlays::DockStackDropEffect(paths, zone.target_path, key_state);
                if (dock_stack_.IsSpringLoaded()) dock_stack_.Close(true);
                if (eff != DROPEFFECT_NONE) DropPathsIntoFolder(zone.target_path, paths, eff == DROPEFFECT_COPY);
                return;
            }
            HandleDroppedFiles(zone, pt, paths, (key_state & MK_CONTROL) != 0);
        };
        dcb.to_client = [this](POINTL p) {
            const POINT c = mount_.ScreenPxToClientDip(POINT{p.x, p.y});
            return model::PointI{c.x, c.y};
        };
        drop_mgr_.Attach(mount_.Hwnd(), std::move(dcb));
    }

    void HandleDroppedFiles(const overlays::DropZoneQueryResult& zone, model::PointI pt,
                            const std::vector<std::wstring>& paths, bool copy_mode) {
        if (paths.empty()) return;

        if (zone.kind == overlays::DropZoneKind::DockBar) {
            PinPathsToDock(paths);
            return;
        }
        if (zone.kind == overlays::DropZoneKind::DockApp) {
            DropPathsOnDockApp(zone.target_path, paths);
            return;
        }
        if (zone.kind == overlays::DropZoneKind::DockTrash) {
            RecyclePathsWithUndoToast(paths);
            return;
        }

        if (zone.kind == overlays::DropZoneKind::StagingTrayTile) {
            StagePathsInTray(paths);
            return;
        }

        if (zone.kind == overlays::DropZoneKind::RecycleBinTile) {
            RecyclePathsWithUndoToast(paths);
            return;
        }

        std::wstring dest_dir;
        bool target_is_mapped_group = false;
        if (zone.kind == overlays::DropZoneKind::PinnedFolderTile && !zone.target_path.empty()) {
            dest_dir = zone.target_path;
        } else if (zone.kind == overlays::DropZoneKind::GroupCard) {
            for (const auto& g : state_.groups) {
                if (g.id == zone.target_id && !g.mapped_folder_path.empty()) {
                    dest_dir = g.mapped_folder_path;
                    target_is_mapped_group = true;
                    break;
                }
            }
        }
        if (dest_dir.empty()) {
            dest_dir = mount::ResolveKnownFolder(FOLDERID_Desktop);
        }
        if (dest_dir.empty()) return;

        PushUndo(L"拖放文件");
        std::vector<std::wstring> final_paths;
        final_paths.reserve(paths.size());
        for (const auto& src : paths) {
            const std::wstring final_path = MoveOrCopyToDirectoryCollisionSafe(src, dest_dir, copy_mode);
            if (!final_path.empty()) {
                final_paths.push_back(final_path);
            }
        }
        SyncWatcherDirectories();
        RefreshDesktopItems();
        if (!target_is_mapped_group) {
            if (zone.kind == overlays::DropZoneKind::GroupCard) {
                for (const auto& fp : final_paths) {
                    const std::wstring fp_key = NormalizeFolderKey(fp);
                    for (auto& it : state_.items) {
                        if (NormalizeFolderKey(it.path) == fp_key) {
                            it.pinned_group_id = zone.target_id;
                            it.force_loose = false;
                        }
                    }
                }
            } else if (zone.kind == overlays::DropZoneKind::BareDesktop) {
                int idx = 0;
                for (const auto& fp : final_paths) {
                    const std::wstring fp_key = NormalizeFolderKey(fp);
                    for (auto& it : state_.items) {
                        if (NormalizeFolderKey(it.path) == fp_key) {
                            it.pinned_group_id.clear();
                            it.force_loose = true;
                            it.loose_pos = {pt.x + (idx % 3) * model::kLooseCellW,
                                            pt.y + (idx / 3) * model::kLooseCellH};
                            ++idx;
                        }
                    }
                }
            }
        }
        RefreshHealthStats();
        RecomputeLayout();
        SaveModel();
        renderer_.InvalidateAll();
    }

    void StagePathsInTray(const std::vector<std::wstring>& paths) {
        if (paths.empty()) return;
        std::string json = "{\"op\":\"collect\",\"move\":false,\"paths\":[";
        for (size_t i = 0; i < paths.size(); ++i) {
            if (i > 0) json.push_back(',');
            json += ipc::JsonQuoteWide(paths[i]);
        }
        json += "]}";
        pipe_.Send(ipc::MessageType::TrayMutateReq, ++next_req_id_, json);
    }

    void RecyclePathsWithUndoToast(const std::vector<std::wstring>& paths) {
        if (paths.empty()) return;
        std::wstring dbl;
        for (const auto& p : paths) {
            dbl += p;
            dbl.push_back(L'\0');
        }
        dbl.push_back(L'\0');
        SHFILEOPSTRUCTW op{};
        op.wFunc = FO_DELETE;
        op.pFrom = dbl.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
        SHFileOperationW(&op);
        RefreshDesktopItems();
        RefreshLiveTileData();
        RefreshHealthStats();
        RecomputeLayout();
        renderer_.InvalidateAll();
        ShowUndoToast(L"已将 " + std::to_wstring(paths.size()) + L" 项移入回收站");
    }

    bool IsPathInTray(const std::wstring& path) const noexcept {
        for (const auto& te : live_data_.tray_entries) {
            if (_wcsicmp(te.path.c_str(), path.c_str()) == 0) return true;
        }
        return false;
    }

    // -----------------------------------------------------------------------
    // Hit Testing & Item Geometry
    // -----------------------------------------------------------------------
    std::optional<size_t> HitTestItem(int x, int y, model::RectI* out_cell_rc = nullptr,
                                      std::string* out_group_id = nullptr) const {
        if (state_.settings.icons_hidden || state_.settings.active_scene == model::DesktopScene::Present)
            return std::nullopt;
        const auto cell = model::IconCellMetrics(state_.settings.icon_size);
        std::unordered_set<size_t> claimed;
        for (size_t i = 0; i < state_.items.size(); ++i)
            if (state_.items[i].in_apps_tile) claimed.insert(i);
        if (state_.settings.organize_enabled) {
            for (const auto& view : group_views_)
                claimed.insert(view.member_item_indices.begin(), view.member_item_indices.end());
            for (const size_t gi : GroupHitOrder()) {
                const auto& view = group_views_[gi];
                if (!view.frame.contains(x, y)) continue;
                if (view.expanded) {
                    for (size_t ci = 0; ci < view.visible_item_indices.size(); ++ci) {
                        const auto rect = model::GroupItemRect(view, ci);
                        if (!rect.contains(x, y)) continue;
                        if (out_cell_rc) *out_cell_rc = rect;
                        if (out_group_id) *out_group_id = view.group_id;
                        return view.visible_item_indices[ci];
                    }
                }
                return std::nullopt; // Opaque top card blocks items on cards underneath.
            }
        }
        const int width = std::max(model::kLooseCellW, cell.x + 6);
        const int height = std::max(model::kLooseCellH, cell.y + 6);
        for (size_t i = 0; i < state_.items.size(); ++i) {
            if (claimed.contains(i)) continue;
            const auto& item = state_.items[i];
            if (item.hidden_by_mapped_group || !item.mapped_owner_group_id.empty()) continue;
            if (state_.settings.organize_enabled && !item.force_loose && !item.pinned_group_id.empty()) continue;
            const model::RectI rect{item.loose_pos.x, item.loose_pos.y, width, height};
            if (!rect.contains(x, y)) continue;
            if (out_cell_rc) *out_cell_rc = rect;
            if (out_group_id) out_group_id->clear();
            return i;
        }
        return std::nullopt;
    }

    std::optional<model::RectI> FindItemCellRect(const std::wstring& path) const {
        std::unordered_set<size_t> claimed;
        if (state_.settings.organize_enabled) {
            for (const auto& view : group_views_)
                claimed.insert(view.member_item_indices.begin(), view.member_item_indices.end());
            for (const size_t gi : GroupHitOrder()) {
                const auto& view = group_views_[gi];
                if (!view.expanded) continue;
                for (size_t ci = 0; ci < view.visible_item_indices.size(); ++ci) {
                    const size_t index = view.visible_item_indices[ci];
                    if (index < state_.items.size() && _wcsicmp(state_.items[index].path.c_str(), path.c_str()) == 0)
                        return model::GroupItemRect(view, ci);
                }
            }
        }
        const auto cell = model::IconCellMetrics(state_.settings.icon_size);
        for (size_t i = 0; i < state_.items.size(); ++i) {
            const auto& item = state_.items[i];
            if (claimed.contains(i) || item.in_apps_tile || item.hidden_by_mapped_group || !item.mapped_owner_group_id.empty()) continue;
            if (_wcsicmp(item.path.c_str(), path.c_str()) == 0)
                return model::RectI{item.loose_pos.x, item.loose_pos.y,
                    std::max(model::kLooseCellW, cell.x + 6), std::max(model::kLooseCellH, cell.y + 6)};
        }
        return std::nullopt;
    }

    // -----------------------------------------------------------------------
    // 4-State Context Menu & Action Execution
    // -----------------------------------------------------------------------
    void CreateNewDesktopEntry(bool folder, const wchar_t* default_name) {
        const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
        if (desk.empty()) return;
        std::filesystem::path base = std::filesystem::path(desk) / default_name;
        std::filesystem::path target = base;
        for (int n = 2; std::filesystem::exists(target) && n < 100; ++n) {
            if (folder) {
                target = std::filesystem::path(desk) / (std::wstring(default_name) + L" (" + std::to_wstring(n) + L")");
            } else {
                target = std::filesystem::path(desk) /
                         (base.stem().wstring() + L" (" + std::to_wstring(n) + L")" + base.extension().wstring());
            }
        }
        std::error_code ec;
        if (folder) {
            std::filesystem::create_directory(target, ec);
        } else {
            HANDLE h = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        RefreshDesktopItems();
        RecomputeLayout();
        interaction_.selected_paths.clear();
        interaction_.selected_paths.insert(target.wstring());
        interaction_.focused_path = target.wstring();
        renderer_.InvalidateAll();
        StartInlineRenameForPath(target.wstring());
    }

    static model::DesktopTile MakeWidgetTileForKind(model::TileKind wk,
                                                    std::optional<model::TileSize> custom_size = std::nullopt) {
        model::DesktopTile nt{};
        nt.id = "tile_" + std::to_string(NowUnixMs());
        nt.kind = wk;
        switch (nt.kind) {
        case model::TileKind::Weather:       nt.title = L"天气";     nt.size = {2, 2}; break;
        case model::TileKind::Calendar:      nt.title = L"日历";     nt.size = {1, 1}; break;
        case model::TileKind::Todo:          nt.title = L"待办";     nt.size = {2, 2}; break;
        case model::TileKind::System:        nt.title = L"系统";     nt.size = {2, 2}; break;
        case model::TileKind::Apps:          nt.title = L"应用坞";   nt.size = {4, 1}; break;
        case model::TileKind::Photos:        nt.title = L"照片";     nt.size = {4, 2}; break;
        case model::TileKind::Downloads:     nt.title = L"下载";     nt.size = {2, 2}; break;
        case model::TileKind::Recent:        nt.title = L"最近使用"; nt.size = {2, 2}; break;
        case model::TileKind::PinnedFolder:  nt.title = L"文件夹";   nt.size = {2, 2}; break;
        case model::TileKind::DiskRing:      nt.title = L"本地磁盘"; nt.size = {1, 1}; break;
        case model::TileKind::Clock:         nt.title = L"时钟";     nt.size = {1, 1}; break;
        case model::TileKind::StickyNote:    nt.title = L"便笺";     nt.size = {2, 2}; nt.note_body.clear(); break;
        case model::TileKind::StagingTray:   nt.title = L"暂存区";   nt.size = {4, 1}; break;
        case model::TileKind::RecycleBin:    nt.title = L"回收站";   nt.size = {1, 1}; break;
        case model::TileKind::ThisPC:        nt.title = L"此电脑";   nt.size = {1, 1}; break;
        case model::TileKind::PulseLauncher: nt.title = L"Pulse";    nt.size = {1, 1}; break;
        case model::TileKind::Pomodoro:      nt.title = L"番茄专注"; nt.size = {2, 2}; break;
        case model::TileKind::MediaPlayer:   nt.title = L"正在播放"; nt.size = {4, 2}; break;
        case model::TileKind::Countdown:     nt.title = L"倒数日";   nt.size = {2, 2}; break;
        case model::TileKind::Battery:       nt.title = L"电池设备"; nt.size = {2, 2}; break;
        default:                             nt.title = L"磁贴";     nt.size = {1, 1}; break;
        }
        if (custom_size) nt.size = *custom_size;
        return nt;
    }

    void OpenWidgetGallery(std::optional<model::TileKind> initial_kind = std::nullopt,
                           std::optional<model::PointI> target_cell = std::nullopt) {
        // 小组件 show with or without 桌面分组 (只显示小组件): opening the library only turns them on.
        state_.settings.tiles_enabled = true;
        if (overlays_.IsSideDrawerOpen()) {
            overlays_.Dismiss();
        }
        RecomputeLayout();
        POINT board_scr{tile_board_rect_.x, tile_board_rect_.y};
        mount_.ClientToScreenDip(&board_scr);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenWidgetGalleryDrawer(PrimaryWorkAreaScreen(), board_scr.x, board_scr.y,
                                          state_.tiles, initial_kind, target_cell);
        SyncOverlayInteractionFlags();
        renderer_.InvalidateAll();
    }

    void InsertOrStackWidgetKind(model::TileKind wk) {
        model::DesktopTile nt = MakeWidgetTileForKind(wk);
        const bool any_free = std::any_of(state_.tiles.begin(), state_.tiles.end(),
                                          [](const model::DesktopTile& t) { return t.free_placed; });
        model::TilePlacementResult res{};
        if (!any_free) {
            res = model::InsertNewTile(state_.tiles, nt);
            if (!res.valid) {
                for (const auto s : model::AllowedTileSizesFor(nt.kind)) {
                    nt.size = s;
                    res = model::InsertNewTile(state_.tiles, nt);
                    if (res.valid) break;
                }
            }
        }
        if (res.valid) {
            state_.tiles = std::move(res.updated_tiles);
        } else {
            const model::RectI wa = PrimaryWorkAreaClient();
            const model::RectI br = !tile_board_rect_.empty() ? tile_board_rect_ : model::ComputeTileBoardRect(wa, true);
            nt.w = model::DefaultTileSpanPx(nt.size.cols);
            nt.h = model::DefaultTileSpanPx(nt.size.rows);
            const model::PointI spot = model::FindFreeDesktopSpotForTile(
                state_.tiles, CurrentGroupFrames(), wa, br, nt.w, nt.h);
            nt.free_placed = true;
            nt.x = spot.x;
            nt.y = spot.y;
            state_.tiles.push_back(nt);
        }
        if (nt.kind == model::TileKind::Weather) RequestWeather(true);
        if (nt.kind == model::TileKind::System) SampleSystemMetrics();
        if (nt.kind == model::TileKind::MediaPlayer) {
            media_monitor_.SetEnabled(true);
            media_monitor_.RequestRefresh();
        }
        if (nt.kind == model::TileKind::Battery) {
            live_data_.battery = live::SampleBatteryPower(true);
            last_battery_sample_ms_ = GetTickCount64();
            last_bt_sample_ms_ = last_battery_sample_ms_;
        }
        RefreshLiveTileData();
    }

    static HRESULT LaunchViaDesktopExplorer(const std::wstring& executable,
                                            const std::wstring& arguments = {},
                                            const std::wstring& directory = {},
                                            const wchar_t* verb = L"open",
                                            int show = SW_SHOWNORMAL) {
        using Microsoft::WRL::ComPtr;
        ComPtr<IShellWindows> windows;
        HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows));
        if (FAILED(hr) || !windows) return FAILED(hr) ? hr : E_FAIL;

        VARIANT location{}, empty{};
        location.vt = VT_I4;
        location.lVal = CSIDL_DESKTOP;
        long hwnd = 0;
        ComPtr<IDispatch> desktop;
        hr = windows->FindWindowSW(&location, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &desktop);
        if (FAILED(hr) || !desktop) return FAILED(hr) ? hr : E_NOINTERFACE;

        DWORD pid = 0, session = 0, own_session = 0;
        GetWindowThreadProcessId(reinterpret_cast<HWND>(static_cast<LONG_PTR>(hwnd)), &pid);
        if (!pid || !ProcessIdToSessionId(pid, &session) ||
            !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || session != own_session) {
            return E_ACCESSDENIED;
        }

        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) return HRESULT_FROM_WIN32(GetLastError());
        HANDLE token = nullptr;
        const bool opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
        CloseHandle(process);
        if (!opened) return HRESULT_FROM_WIN32(GetLastError());

        TOKEN_ELEVATION elevation{};
        alignas(TOKEN_MANDATORY_LABEL) BYTE label[256]{};
        alignas(TOKEN_USER) BYTE desk_user_buf[256]{};
        DWORD bytes = 0;
        const bool queried =
            GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &bytes) &&
            GetTokenInformation(token, TokenIntegrityLevel, label, sizeof(label), &bytes) &&
            GetTokenInformation(token, TokenUser, desk_user_buf, sizeof(desk_user_buf), &bytes);
        CloseHandle(token);
        if (!queried) return E_ACCESSDENIED;

        const PSID il_sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
        const UCHAR il_count = il_sid ? *GetSidSubAuthorityCount(il_sid) : 0;
        if (!il_count || *GetSidSubAuthority(il_sid, il_count - 1) != SECURITY_MANDATORY_MEDIUM_RID ||
            elevation.TokenIsElevated) {
            return E_ACCESSDENIED;
        }

        HANDLE self_tok = nullptr;
        alignas(TOKEN_USER) BYTE self_user_buf[256]{};
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &self_tok)) return E_ACCESSDENIED;
        const bool self_ok =
            GetTokenInformation(self_tok, TokenUser, self_user_buf, sizeof(self_user_buf), &bytes) != FALSE;
        CloseHandle(self_tok);
        if (!self_ok || !EqualSid(reinterpret_cast<TOKEN_USER*>(desk_user_buf)->User.Sid,
                                  reinterpret_cast<TOKEN_USER*>(self_user_buf)->User.Sid)) {
            return E_ACCESSDENIED;
        }

        ComPtr<IServiceProvider> services;
        if (FAILED(hr = desktop.As(&services))) return hr;
        ComPtr<IShellBrowser> browser;
        if (FAILED(hr = services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser)))) return hr;
        ComPtr<IShellView> view;
        if (FAILED(hr = browser->QueryActiveShellView(&view))) return hr;
        ComPtr<IDispatch> background;
        if (FAILED(hr = view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background)))) return hr;
        ComPtr<IShellFolderViewDual> folder;
        if (FAILED(hr = background.As(&folder))) return hr;
        ComPtr<IDispatch> application;
        if (FAILED(hr = folder->get_Application(&application))) return hr;
        ComPtr<IShellDispatch2> shell;
        if (FAILED(hr = application.As(&shell))) return hr;

        BSTR file = SysAllocString(executable.c_str());
        VARIANT v_args{}, v_dir{}, v_verb{}, v_show{};
        v_args.vt = v_dir.vt = v_verb.vt = VT_BSTR;
        v_args.bstrVal = SysAllocString(arguments.c_str());
        v_dir.bstrVal = SysAllocString(directory.c_str());
        v_verb.bstrVal = SysAllocString(verb ? verb : L"open");
        v_show.vt = VT_I4;
        v_show.lVal = show;
        CoAllowSetForegroundWindow(shell.Get(), nullptr);
        hr = (file && v_args.bstrVal && v_dir.bstrVal && v_verb.bstrVal)
            ? shell->ShellExecute(file, v_args, v_dir, v_verb, v_show)
            : E_OUTOFMEMORY;
        SysFreeString(file);
        VariantClear(&v_args);
        VariantClear(&v_dir);
        VariantClear(&v_verb);
        return hr;
    }

    static void LaunchDetached(const std::wstring& target,
                               const std::wstring& arguments = {},
                               const std::wstring& directory = {},
                               std::shared_ptr<host::DockLaunchReceipt> receipt = {}) {
        if (target.empty()) return;
        AllowSetForegroundWindow(ASFW_ANY);

        const size_t colon = target.find(L':');
        const bool is_uri = (colon != std::wstring::npos) && !(target.size() >= 2 && target[1] == L':');

        std::wstring work_dir = directory;
        const bool should_deelevate = IsCurrentProcessElevated() && !is_uri;
        std::thread([path = target, args = arguments, dir = std::move(work_dir), should_deelevate, is_uri, receipt = std::move(receipt)]() mutable {
            // The parent may be on a sleeping disk or network share. Probe only on this worker.
            if (dir.empty() && !is_uri && path.size() > 4 &&
                _wcsicmp(path.c_str() + path.size() - 4, L".exe") == 0) {
                std::wstring lower_path = path;
                for (auto& ch : lower_path) ch = static_cast<wchar_t>(std::towlower(ch));
                // Do not set CWD inside WindowsApps (restricted ACL AppExecutionAliases) or System32.
                if (lower_path.find(L"\\windowsapps\\") == std::wstring::npos &&
                    lower_path.find(L"\\windows\\system32\\") == std::wstring::npos &&
                    lower_path.find(L"\\windows\\explorer.exe") == std::wstring::npos) {
                    const size_t slash = path.find_last_of(L"\\/");
                    if (slash != std::wstring::npos && slash > 2) {
                        const std::wstring parent = path.substr(0, slash);
                        const DWORD attr = GetFileAttributesW(parent.c_str());
                        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                            dir = parent;
                        }
                    }
                }
            }

            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            if (dir.empty() && !is_uri && SUCCEEDED(com))
                dir = pulse::ops::ProgramShortcutDirectory(path);
            bool launched = false;
            if (receipt && !is_uri) {
                auto image = ResolveShortcutTargetPath(path);
                if (EndsWithNoCase(image, L".exe")) receipt->exe = std::move(image);
            }
            if (should_deelevate && SUCCEEDED(com)) {
                launched = SUCCEEDED(LaunchViaDesktopExplorer(path, args, dir));
            }
            if (!launched) {
                auto try_shell_exec = [&](const wchar_t* verb) -> bool {
                    SHELLEXECUTEINFOW sei{};
                    sei.cbSize = sizeof(sei);
                    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
                    sei.lpVerb = verb;
                    sei.lpFile = path.c_str();
                    if (!args.empty()) sei.lpParameters = args.c_str();
                    if (!dir.empty()) sei.lpDirectory = dir.c_str();
                    sei.nShow = SW_SHOWNORMAL;
                    if (ShellExecuteExW(&sei)) {
                        if (sei.hProcess) {
                            const DWORD pid = GetProcessId(sei.hProcess);
                            if (pid != 0) AllowSetForegroundWindow(pid);
                            if (receipt) receipt->process = sei.hProcess;
                            else CloseHandle(sei.hProcess);
                        }
                        return true;
                    }
                    return false;
                };
                // URIs (ms-settings:, shell:...) require "open"; filesystem items use default verb first.
                launched = is_uri
                    ? (try_shell_exec(L"open") || try_shell_exec(nullptr))
                    : (try_shell_exec(nullptr) || try_shell_exec(L"open"));
            }
            if (receipt) {
                receipt->launched = launched;
                receipt->ready.store(true, std::memory_order_release);
            }
            if (SUCCEEDED(com)) CoUninitialize();
        }).detach();
    }

    static std::wstring ResolveShortcutTargetPath(const std::wstring& lnk_path) {
        if (lnk_path.size() < 4 || _wcsicmp(lnk_path.c_str() + lnk_path.size() - 4, L".lnk") != 0) {
            return lnk_path;
        }
        Microsoft::WRL::ComPtr<IShellLinkW> sl;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) || !sl) {
            return lnk_path;
        }
        Microsoft::WRL::ComPtr<IPersistFile> pf;
        if (FAILED(sl.As(&pf)) || !pf || FAILED(pf->Load(lnk_path.c_str(), STGM_READ))) {
            return lnk_path;
        }
        wchar_t target[MAX_PATH * 2]{};
        if (SUCCEEDED(sl->GetPath(target, ARRAYSIZE(target), nullptr, SLGP_RAWPATH)) && target[0] != L'\0') {
            std::error_code ec;
            if (std::filesystem::exists(target, ec)) return target;
        }
        return lnk_path;
    }

    std::wstring PickFolderDialog(const wchar_t* title) {
        std::wstring out;
        Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
            return out;
        }
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        }
        if (title) dlg->SetTitle(title);
        if (FAILED(dlg->Show(mount_.Hwnd()))) return out;
        Microsoft::WRL::ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
            out = path;
            CoTaskMemFree(path);
        }
        return out;
    }

    // 复制 / 剪切 of desktop items: the files themselves, pasteable in Explorer and other apps.
    void CopyItemsToClipboard(HWND owner, const std::vector<std::wstring>& paths, bool cut) {
        if (paths.empty()) return;
        if (!pulse::desktop::WriteFilesToClipboard(owner, paths, cut)) {
            ShowUndoToast(L"无法写入剪贴板，请稍后再试");
            return;
        }
        std::wstring text = cut ? L"已剪切" : L"已复制";
        text += paths.size() == 1 ? L"到剪贴板" : L" " + std::to_wstring(paths.size()) + L" 项到剪贴板";
        ShowUndoToast(text);
    }

    void SyncQuickHotkey() {
        const HWND hwnd = mount_.Hwnd();
        const bool want = state_.quick_access_hotkey && !host::IsHeadlessTestMode() && instance_id_.empty() &&
                          state_.settings.active_scene != model::DesktopScene::Present;
        if (state_.settings.active_scene == model::DesktopScene::Present && quick_access_.Window()) quick_access_.Close();
        if (!want) quick_hotkey_conflict_ = false;
        if (!hwnd || want == quick_hotkey_registered_ || quick_hotkey_conflict_) return;
        if (!want) {
            UnregisterHotKey(hwnd, kHotkeyQuick);
            quick_hotkey_registered_ = false;
        } else {
            quick_hotkey_registered_ = RegisterHotKey(hwnd, kHotkeyQuick,
                MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_SPACE) != FALSE;
            quick_hotkey_conflict_ = !quick_hotkey_registered_;
            if (quick_hotkey_conflict_) ShowInfoToast(l10n::Get(l10n::StringId::DesktopQuickShortcut));
        }
    }

    void FillDesktopCommands(overlays::ContextMenuSpec& spec) const {
        spec.quick_access_hotkey = state_.quick_access_hotkey;
        spec.quick_hotkey_conflict = quick_hotkey_conflict_;
        for (const auto& project : state_.projects) spec.project_names.push_back(project.name);
        for (const auto& profile : state_.layout_profiles) spec.layout_names.push_back(profile.name);
        spec.active_profile = state_.active_layout_profile;
        spec.remember_layout = pulse::desktop::IsLayoutRemembered(state_, spec.active_profile);
    }

    void OpenDesktopQuickAccess(int project = -1) {
        if (state_.settings.active_scene == model::DesktopScene::Present || session_locked_ || display_off_ ||
            interaction_.dragging_items || interaction_.dock_bar_drag.active) return;
        DismissDockPreview();
        dock_stack_.Close(false);
        std::vector<overlays::QuickFile> tray;
        for (const auto& entry : live_data_.tray_entries) tray.push_back({entry.path, entry.name, {}});
        overlays::QuickActions actions;
        actions.open = [this](const auto& path) { OpenPathInPulseOrShell(path); };
        actions.preview = [this](const auto& path) { OpenQuickLookForPath(path); };
        actions.drag = [](const auto& paths) {
            overlays::DesktopDropManager::StartFileDragOut(paths, DROPEFFECT_COPY | DROPEFFECT_MOVE);
        };
        actions.update = [this](auto projects, std::wstring label) {
            PushUndo(std::move(label));
            state_.projects = std::move(projects);
            SaveModel();
        };
        quick_access_.Open(mount_.Hwnd(), state_, std::move(tray), std::move(actions), project);
    }

    void PageDockApps(int direction) {
        if (!live_data_.dock.ScrollApps(direction)) return;
        DismissDockPreview();
        dock_name_tip_.Hide();
        dock_bar_hovered_idx_ = -1;
        interaction_.dock_bar_tooltip_index = -1;
        interaction_.dock_bar_tooltip_alpha = 0.0f;
        RecomputeDockSysLayout();
        InvalidateDockBar();
    }

    bool ExecuteDesktopShortcut(const std::string& cmd, const overlays::ContextMenuSpec& spec) {
        using Id = l10n::StringId;
        if (cmd == "quick-open") {
            OpenDesktopQuickAccess();
        } else if (cmd == "quick-toggle") {
            quick_hotkey_conflict_ = false;
            state_.quick_access_hotkey = !state_.quick_access_hotkey;
            SyncQuickHotkey();
            SaveModel();
        } else if (cmd.starts_with("quick-project:")) {
            const size_t idx = static_cast<size_t>(std::strtoull(cmd.c_str() + 14, nullptr, 10));
            if (idx < spec.project_names.size() && idx < state_.projects.size() &&
                state_.projects[idx].name == spec.project_names[idx]) OpenDesktopQuickAccess(static_cast<int>(idx));
        } else if (cmd == "profile-save") {
            NameCurrentLayout(spec.screen_anchor);
        } else if (cmd.starts_with("profile-switch:")) {
            const size_t idx = static_cast<size_t>(std::strtoull(cmd.c_str() + 15, nullptr, 10));
            if (idx < spec.layout_names.size()) ApplyNamedLayout(spec.layout_names[idx]);
        } else if (cmd == "profile-update") {
            if (!spec.active_profile.empty() && state_.active_layout_profile == spec.active_profile) {
                PushUndo(l10n::Get(Id::DesktopLayoutUpdate));
                SaveNamedLayout(spec.active_profile, true);
            }
        } else if (cmd == "profile-remember") {
            if (pulse::desktop::RememberLayoutProfile(state_, spec.active_profile, !spec.remember_layout)) SaveModel();
            else ShowInfoToast(l10n::Get(Id::LayoutSnapshotFailed));
        } else if (cmd == "profile-delete") {
            if (!spec.active_profile.empty() && state_.active_layout_profile == spec.active_profile) {
                PushUndo(l10n::Get(Id::DesktopLayoutDelete));
                pulse::desktop::DeleteLayoutProfile(state_, spec.active_profile);
                SaveModel();
                ShowUndoToast(l10n::Get(Id::DesktopLayoutDelete));
            }
        } else if (cmd == "look-clean") {
            ApplyDesktopLook(model::CardMaterial::Solid, 92, model::IconLabelStyle::Normal);
        } else if (cmd == "look-soft") {
            ApplyDesktopLook(model::CardMaterial::Acrylic, 60, model::IconLabelStyle::Shadow);
        } else if (cmd == "look-glass") {
            ApplyDesktopLook(model::CardMaterial::LiquidGlass, 72, model::IconLabelStyle::FrostedPill);
        } else {
            return false;
        }
        return true;
    }

    void ExecuteContextMenuCommand(const std::string& cmd, const overlays::ContextMenuSpec& spec) {
        if (ExecuteDesktopShortcut(cmd, spec)) return;
        std::vector<std::wstring> target_paths;
        if (!interaction_.selected_paths.empty() &&
            (!spec.target_path.empty() && interaction_.selected_paths.contains(spec.target_path))) {
            target_paths.assign(interaction_.selected_paths.begin(), interaction_.selected_paths.end());
        } else if (!spec.target_path.empty()) {
            target_paths.push_back(spec.target_path);
        }

        // Handled ahead of the long else-if chain below, which is at the compiler's block nesting limit.
        if (cmd.starts_with("dock-jump:")) {  // "dock-jump:<section>:<row>"
            char* end = nullptr;
            const size_t si = static_cast<size_t>(std::strtoull(cmd.c_str() + 10, &end, 10));
            const size_t ri = (end && *end == ':') ? static_cast<size_t>(std::strtoull(end + 1, nullptr, 10)) : SIZE_MAX;
            if (si < spec.dock_jump_sections.size() && ri < spec.dock_jump_sections[si].rows.size()) {
                const auto& row = spec.dock_jump_sections[si].rows[ri];
                if (!row.program.empty()) {
                    LaunchDetached(row.program, row.args, live::IsRemotePath(row.work_dir) ? std::wstring{} : row.work_dir);
                } else if (row.folder) {
                    LaunchDetached(L"explorer.exe", L"\"" + row.target + L"\"");
                } else {
                    LaunchDetached(row.target);
                }
            }
            return;
        }
        if (cmd == "dock-runas") {
            RunDockItemAsAdmin(spec.target_path);
            return;
        }
        if (cmd == "dock-properties") {
            if (!spec.target_path.empty()) SHObjectProperties(mount_.Hwnd(), SHOP_FILEPATH, spec.target_path.c_str(), nullptr);
            return;
        }
        if (cmd == "dock-apps-open") {
            const int idx = live_data_.dock.FindItemIndexByKey(L"special:apps");
            OpenDockAppDrawerForItem(idx, /*force_refresh=*/false);
            return;
        }
        if (cmd == "dock-apps-refresh") {
            EnsureAppDrawerInitialized();
            app_drawer_scanner_.RequestScan(mount_.Hwnd(), kMsgAppDrawerScanReady, /*force_refresh=*/true);
            if (overlays_.ActiveKind() == overlays::OverlayKind::DockAppDrawer) {
                overlays_.SetAppDrawerApps(app_drawer_scanner_.CachedApps(), true);
            } else {
                ShowUndoToast(L"正在后台刷新应用程序列表…");
            }
            return;
        }

        if (cmd == "new-group") {
            POINT cpt = spec.screen_anchor;
            mount_.ScreenDipToClient(&cpt);
            CreateNewGroupNear(cpt.x, cpt.y);
        } else if (cmd == "new-mapped-group") {
            const std::wstring dir = PickFolderDialog(L"选择要映射为新分组的文件夹");
            if (!dir.empty()) {
                POINT cpt = spec.screen_anchor;
                mount_.ScreenDipToClient(&cpt);
                CreateMappedGroupAt(dir, cpt.x, cpt.y, L"从文件夹创建分组");
            }
        } else if (cmd == "map-folder-to-current-group" && !spec.target_path.empty() && !spec.current_group_id.empty()) {
            for (size_t gi = 0; gi < state_.groups.size(); ++gi) {
                if (state_.groups[gi].id == spec.current_group_id && state_.groups[gi].mapped_folder_path.empty()) {
                    BindGroupToFolder(gi, spec.target_path, /*push_undo=*/true);
                    break;
                }
            }
        } else if (cmd == "create-mapped-group-from-folder" && !spec.target_path.empty()) {
            POINT cpt = spec.screen_anchor;
            mount_.ScreenDipToClient(&cpt);
            CreateMappedGroupAt(spec.target_path, cpt.x, cpt.y, L"将文件夹转为分组");
        } else if (cmd == "new-group-with-sel" && !target_paths.empty()) {
            POINT cpt = spec.screen_anchor;
            mount_.ScreenDipToClient(&cpt);
            CreateNewGroupNear(cpt.x, cpt.y, target_paths);
        } else if (cmd.starts_with("move-to-group:") && !target_paths.empty()) {
            const std::string gid = cmd.substr(14);
            std::wstring mapped_dst_dir;
            for (const auto& g : state_.groups) {
                if (g.id == gid) {
                    mapped_dst_dir = g.mapped_folder_path;
                    break;
                }
            }
            PushUndo(L"移到分组");
            if (!mapped_dst_dir.empty()) {
                for (const auto& tp : target_paths) {
                    MoveOrCopyToDirectoryCollisionSafe(tp, mapped_dst_dir, false);
                }
                interaction_.selected_paths.clear();
                RefreshDesktopItems();
                RefreshHealthStats();
            } else {
                const auto dest_keys = EvacuateMappedItemsToDesktop(target_paths);
                for (auto& it : state_.items) {
                    if (dest_keys.contains(NormalizeFolderKey(it.path))) {
                        it.pinned_group_id = gid;
                        it.force_loose = false;
                    }
                }
            }
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd == "move-to-loose" && !target_paths.empty()) {
            PushUndo(L"放到桌面");
            const auto dest_keys = EvacuateMappedItemsToDesktop(target_paths);
            for (auto& it : state_.items) {
                if (dest_keys.contains(NormalizeFolderKey(it.path))) {
                    it.pinned_group_id.clear();
                    it.force_loose = true;
                }
            }
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd == "pin-as-tile" && !spec.target_path.empty()) {
            PushUndo(L"固定为磁贴");
            model::DesktopTile nt{};
            nt.id = "pin_" + std::to_string(NowUnixMs());
            nt.kind = spec.target_is_folder ? model::TileKind::PinnedFolder : model::TileKind::PinnedItem;
            nt.title = spec.target_name.empty()
                           ? std::filesystem::path(spec.target_path).filename().wstring()
                           : spec.target_name;
            nt.target_path = spec.target_path;
            nt.size = spec.target_is_folder ? model::TileSize{2, 2} : model::TileSize{1, 1};
            auto res = model::InsertNewTile(state_.tiles, nt);
            if (res.valid) {
                state_.tiles = std::move(res.updated_tiles);
                RefreshLiveTileData();
                SaveModel();
                renderer_.InvalidateAll();
            }
        } else if (cmd == "tiles-edit" || cmd == "tiles-edit-done") {
            SetTileEditMode(cmd == "tiles-edit");
        } else if (cmd == "app-out" && !spec.target_path.empty()) {
            PushUndo(L"放回桌面");
            for (auto& it : state_.items) if (it.path == spec.target_path) { it.pinned_group_id.clear(); it.force_loose = true; }
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd.starts_with("add-tile:")) {
            const int kind_val = std::stoi(cmd.substr(9));
            const auto wk = static_cast<model::TileKind>(std::clamp(kind_val, 0, static_cast<int>(model::kLastTileKind)));
            if (wk == model::TileKind::Apps) {
                state_.settings.dock_enabled = true;
                RefreshLiquidDockBar(false);
                SaveModel();
                renderer_.InvalidateAll();
                ShowUndoToast(L"已开启底部液态玻璃程序坞");
                return;
            }
            PushUndo(L"添加小组件");
            InsertOrStackWidgetKind(wk);
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd == "widget-gallery") {
            OpenWidgetGallery();
        } else if (cmd == "ai-organize") {
            OpenAiOrganizeDrawer();
        } else if (cmd == "auto-organize") {
            PushUndo(L"按规则重新整理");
            state_.settings.organize_enabled = true;
            for (auto& it : state_.items) {
                it.force_loose = false;
                it.pinned_group_id.clear();
            }
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
            ShowUndoToast(L"已按规则重新整理桌面图标");
        } else if (cmd == "refresh") {
            RefreshDesktopItems();
            RefreshLiveTileData();
            RefreshHealthStats();
            RecomputeLayout();
            renderer_.InvalidateAll();
        } else if (cmd == "undo") {
            PerformUndo();
        } else if (cmd == "layout-snap-save") {
            if (SaveLayoutSnapshot(false)) ShowInfoToast(l10n::Get(l10n::StringId::LayoutSnapshotSaved));
        } else if (cmd.starts_with("layout-snap-restore:")) {
            RestoreLayoutSnapshot(ipc::Utf8ToWide(cmd.substr(20)));
        } else if (cmd == "layout-snap-folder") {
            std::error_code ec;
            std::filesystem::create_directories(LayoutSnapshotDir(), ec);
            OpenPathInPulseOrShell(LayoutSnapshotDir().wstring());
        } else if (cmd == "open-search") {
            OpenSearchOverlay(L"");
        } else if (cmd == "health-check") {
            OpenHealthCheckDrawer();
        } else if (cmd == "beautify") {
            OpenBeautifyOverlay();
        } else if (cmd.starts_with("view-size:")) {
            const int sz = std::clamp(cmd[10] - '0', 0, 2);
            state_.settings.icon_size = static_cast<model::DesktopIconSize>(sz);
            RecomputeLayout();
            SaveModel();
            SyncSettingsToPlugin();
            renderer_.InvalidateAll();
        } else if (cmd == "toggle-organize") {
            SetDesktopViewMode(!state_.settings.organize_enabled, state_.settings.tiles_enabled, false);
        } else if (cmd == "toggle-tiles") {
            SetDesktopViewMode(state_.settings.organize_enabled, !state_.settings.tiles_enabled, false);
        } else if (cmd == "view-mode-organize") {
            SetDesktopViewMode(true, true, true);
        } else if (cmd == "view-mode-widgets") {
            SetDesktopViewMode(false, true, true);
        } else if (cmd == "toggle-dock") {
            state_.settings.dock_enabled = !state_.settings.dock_enabled;
            if (state_.settings.dock_enabled) {
                dock_bar_should_hide_ = false;
                RefreshLiquidDockBar(false);
            }
            StartAnimClock();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd.starts_with("dock-focus-win:")) {
            const uint64_t raw = std::strtoull(cmd.c_str() + 15, nullptr, 10);
            HWND wh = reinterpret_cast<HWND>(static_cast<uintptr_t>(raw));
            const int slot = ResolveLiveDockItemIndex(spec);
            if (wh && IsWindow(wh)) {
                if (IsIconic(wh)) {
                    RestoreWindowWithGenie(wh, slot);
                } else {
                    ActivateWindowReliably(wh);
                }
            }
        } else if (cmd == "dock-snooze" || cmd == "dock-mute" || cmd == "dock-unmute") {
            if (!spec.dock_item_key.empty()) {
                const uint64_t now = GetTickCount64();
                const std::wstring name = spec.target_name.empty() ? std::wstring(L"该应用") : spec.target_name;
                if (cmd == "dock-snooze") {
                    SetDockHold(dock_snooze_until_, spec.dock_item_key, now + kDockSnoozeMs);
                    ShowInfoToast(name + L" 的提醒先收起，" + LocalClockAfter(kDockSnoozeMs) + L" 再提醒");
                } else if (cmd == "dock-mute") {
                    SetDockHold(dock_mute_until_, spec.dock_item_key, now + kDockMuteMs);
                    ShowInfoToast(name + L" 已免打扰，" + LocalClockAfter(kDockMuteMs) + L" 恢复");
                } else {
                    SetDockHold(dock_mute_until_, spec.dock_item_key, 0);
                    ShowInfoToast(name + L" 已结束免打扰");
                }
                SyncDockHolds();
            }
        } else if (cmd == "dock-all-windows") {
            const int slot = ResolveLiveDockItemIndex(spec);
            DismissDockPreview();
            if (slot >= 0) ShowDockPreview(static_cast<size_t>(slot), true);
        } else if (cmd == "dock-open" || cmd == "dock-new-instance") {
            const int slot = ResolveLiveDockItemIndex(spec);
            if (slot >= 0) {
                ActivateDockBarItem(static_cast<size_t>(slot), cmd == "dock-new-instance",
                                    /*allow_minimize_if_front=*/false);
            } else if (!spec.target_path.empty()) {
                LaunchFromDock(spec.target_path);
            }
        } else if (cmd == "dock-restore-app") {
            const int slot = ResolveLiveDockItemIndex(spec);
            std::vector<HWND> wins;
            if (slot >= 0) wins = live_data_.dock.items[static_cast<size_t>(slot)].windows;
            if (wins.empty()) {
                for (const auto& [raw_wh, _] : spec.dock_item_windows) {
                    wins.push_back(reinterpret_cast<HWND>(static_cast<uintptr_t>(raw_wh)));
                }
            }
            bool restored_first = false;
            for (HWND wh : wins) {
                if (!wh || !IsWindow(wh)) continue;
                if (!restored_first) {
                    if (IsIconic(wh)) RestoreWindowWithGenie(wh, slot);
                    else ActivateWindowReliably(wh);
                    restored_first = true;
                } else if (IsIconic(wh)) {
                    ShowWindowAsync(wh, SW_RESTORE);
                }
            }
            if (!restored_first && slot >= 0) {
                ActivateDockBarItem(static_cast<size_t>(slot), false, /*allow_minimize_if_front=*/false);
            }
        } else if (cmd == "dock-reveal") {
            if (!spec.target_path.empty()) {
                if (pipe_.IsConnected()) {
                    // If Pulse main window is currently minimized, bring it up so the revealed file is visible!
                    for (const auto& it : live_data_.dock.items) {
                        if (it.kind == render::DockBarItemKind::App &&
                            it.title == L"Pulse" && !it.windows.empty()) {
                            if (IsIconic(it.windows.front())) ActivateWindowReliably(it.windows.front());
                            break;
                        }
                    }
                    AllowSetForegroundWindow(ASFW_ANY);
                    pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                               "{\"mode\":\"reveal\",\"path\":" + ipc::JsonQuoteWide(spec.target_path) + "}");
                } else {
                    LaunchDetached(L"explorer.exe", L"/select,\"" + spec.target_path + L"\"");
                }
            }
        } else if (cmd == "dock-hide-app") {
            const int slot = ResolveLiveDockItemIndex(spec);
            std::vector<HWND> wins;
            if (slot >= 0) wins = live_data_.dock.items[static_cast<size_t>(slot)].windows;
            if (wins.empty()) {
                for (const auto& [raw_wh, _] : spec.dock_item_windows) {
                    wins.push_back(reinterpret_cast<HWND>(static_cast<uintptr_t>(raw_wh)));
                }
            }
            bool animated_first = false;
            for (HWND wh : wins) {
                if (wh && IsWindow(wh) && !IsIconic(wh)) {
                    if (!animated_first) {
                        MinimizeWindowWithGenie(wh, slot, false);
                        animated_first = true;
                    } else {
                        ShowWindowAsync(wh, SW_MINIMIZE);
                    }
                }
            }
            if (animated_first) {
                RefreshLiquidDockBar(true, false);
            }
        } else if (cmd.starts_with("dock-open-download:")) {
            const size_t di = static_cast<size_t>(std::strtoull(cmd.c_str() + 19, nullptr, 10));
            if (di < spec.dock_recent_downloads.size() && !spec.dock_recent_downloads[di].first.empty()) {
                LaunchDetached(spec.dock_recent_downloads[di].first);
            }
        } else if (cmd == "dock-pin-toggle") {
            const int slot = ResolveLiveDockItemIndex(spec);
            if (slot >= 0) {
                const auto it = live_data_.dock.items[static_cast<size_t>(slot)];
                PinOrUnpinDockPath(it.launch_path, !it.pinned, it.key);
            } else if (!spec.target_path.empty() || !spec.dock_item_key.empty()) {
                PinOrUnpinDockPath(spec.target_path, !spec.dock_item_pinned, spec.dock_item_key);
            }
        } else if (cmd == "dock-close-app") {
            const int slot = ResolveLiveDockItemIndex(spec);
            std::vector<HWND> wins;
            if (slot >= 0) wins = live_data_.dock.items[static_cast<size_t>(slot)].windows;
            if (wins.empty()) {
                for (const auto& [raw_wh, _] : spec.dock_item_windows) {
                    wins.push_back(reinterpret_cast<HWND>(static_cast<uintptr_t>(raw_wh)));
                }
            }
            int sent = 0;
            int denied = 0;
            for (HWND wh : wins) {
                if (!wh || !IsWindow(wh)) continue;
                SetLastError(0);
                if (PostMessageW(wh, WM_SYSCOMMAND, SC_CLOSE, 0) || PostMessageW(wh, WM_CLOSE, 0, 0)) {
                    ++sent;
                } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                    ++denied;
                }
            }
            if (denied > 0 && sent == 0) {
                ShowUndoToast(L"该窗口以管理员权限运行，请在窗口内关闭");
            } else if (sent > 0 && mount_.Hwnd()) {
                SetTimer(mount_.Hwnd(), kTimerDockFollowup, 320, nullptr);
            }
        } else if (cmd == "dock-force-quit") {
            // Confirmed in its submenu: end the app and the helpers from its folder, nothing it started elsewhere.
            const int slot = ResolveLiveDockItemIndex(spec);
            if (slot >= 0) {
                const auto apps = DockAppIdentities(live_data_.dock.items[static_cast<size_t>(slot)]);
                const live::AppTerminationResult done = live::TerminateAppProcesses(apps);
                const std::wstring name = spec.target_name.empty() ? std::wstring(L"该应用") : spec.target_name;
                wchar_t text[256]{};
                swprintf_s(text, l10n::Get(done.failed > 0 ? l10n::StringId::DockForceQuitFailed : l10n::StringId::DockForceQuitDone).c_str(),
                           name.c_str());
                if (done.ended + done.failed > 0) ShowInfoToast(text);
                if (done.ended > 0 && mount_.Hwnd()) SetTimer(mount_.Hwnd(), kTimerDockFollowup, 320, nullptr);
            }
        } else if (cmd == "dock-empty-trash") {
            EmptyRecycleBinAsync();
        } else if (cmd == "dock-toggle-widgets") {
            SetDesktopViewMode(state_.settings.organize_enabled, !state_.settings.tiles_enabled, true);
        } else if (cmd == "dock-mag-toggle") {
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            state_.settings.dock_magnification = !state_.settings.dock_magnification;
            RefreshLiquidDockBar(false, false);
            SaveModel();
            SyncSettingsToPlugin();
            InvalidateDockBar(old_dmg);
            renderer_.InvalidateAll();
            ShowUndoToast(state_.settings.dock_magnification ? L"已开启程序坞悬停放大" : L"已关闭程序坞悬停放大");
        } else if (cmd == "dock-sys-toggle") {
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            state_.settings.dock_system_area = !state_.settings.dock_system_area;
            RefreshLiquidDockBar(false, false);
            RecomputeLayout();
            SaveModel();
            SyncSettingsToPlugin();
            InvalidateDockBar(old_dmg);
            renderer_.InvalidateAll();
            ShowUndoToast(state_.settings.dock_system_area ? L"已开启程序坞系统状态与托盘区" : L"已隐藏程序坞系统状态与托盘区");
        } else if (cmd.starts_with("dock-style:")) {
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            const uint8_t style = static_cast<uint8_t>(std::clamp(std::atoi(cmd.c_str() + 11), 0, 1));
            if (style != state_.settings.dock_style) {
                state_.settings.dock_style = style;
                if (style == 1 && state_.settings.dock_position != 0) {   // 流转栏 runs along the bottom
                    state_.settings.dock_position = 0;
                    if (stage_.Enabled()) ApplyStageSettings();
                }
                SyncFlowHotkeys();
                dock_bar_hovered_idx_ = -1;
                interaction_.dock_bar_tooltip_index = -1;
                interaction_.dock_bar_tooltip_alpha = 0.0f;
                RefreshLiquidDockBar(false, false);
                RecomputeLayout();
                EvaluateDockAutoHide(NowAnimMs());
                StartAnimClock();
                SaveModel();
                SyncSettingsToPlugin();
                InvalidateDockBar(old_dmg);
                renderer_.InvalidateAll();
                ShowUndoToast(style == 1 ? L"程序坞已换成流转栏" : L"程序坞已换回 macOS 样式");
            }
        } else if (cmd.starts_with("dock-pos:")) {
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            const int pos = std::clamp(std::atoi(cmd.c_str() + 9), 0, 2);
            state_.settings.dock_position = static_cast<uint8_t>(pos);
            if (pos != 0) state_.settings.dock_style = 0;   // 流转栏 is bottom-only: a side Dock is the macOS style
            if (stage_.Enabled()) ApplyStageSettings();   // a Dock on the left sends the strip to the right
            dock_bar_pointer_inside_ = false;
            dock_bar_hover_presence_ = 0.0f;
            dock_bar_target_x_ = -1.0f;
            dock_bar_smooth_x_ = -1.0f;
            dock_bar_hovered_idx_ = -1;
            interaction_.dock_bar_hovered = false;
            interaction_.dock_bar_tooltip_index = -1;
            interaction_.dock_bar_tooltip_alpha = 0.0f;
            RefreshLiquidDockBar(false, false);
            RecomputeLayout();
            dock_bar_last_reveal_touch_ms_ = NowAnimMs();
            EvaluateDockAutoHide(NowAnimMs());
            StartAnimClock();
            SaveModel();
            SyncSettingsToPlugin();
            InvalidateDockBar(old_dmg);
            renderer_.InvalidateAll();
            ShowUndoToast(pos == 1 ? L"程序坞位置：屏幕左侧"
                          : (pos == 2 ? L"程序坞位置：屏幕右侧" : L"程序坞位置：屏幕底部"));
        } else if (cmd.starts_with("dock-size:")) {
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            const int sz = std::clamp(std::atoi(cmd.c_str() + 10), 36, 64);
            state_.settings.dock_icon_size = static_cast<uint8_t>(sz);
            RefreshLiquidDockBar(false, false);
            RecomputeLayout();
            SaveModel();
            SyncSettingsToPlugin();
            InvalidateDockBar(old_dmg);
            renderer_.InvalidateAll();
            ShowUndoToast(L"程序坞图标大小：" + std::to_wstring(sz));
        } else if (cmd.starts_with("dock-scale:")) {
            const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
            const int sc = std::clamp(std::atoi(cmd.c_str() + 11), 100, 195);
            state_.settings.dock_max_scale_x100 = static_cast<uint16_t>(sc);
            state_.settings.dock_magnification = true;
            RefreshLiquidDockBar(false, false);
            SaveModel();
            SyncSettingsToPlugin();
            InvalidateDockBar(old_dmg);
            renderer_.InvalidateAll();
            wchar_t msg[64]{};
            std::swprintf(msg, ARRAYSIZE(msg), L"悬停放大倍数：%.2f×", static_cast<double>(sc) / 100.0);
            ShowUndoToast(msg);
        } else if (cmd.starts_with("dock-hide:")) {
            const int mode = std::clamp(std::atoi(cmd.c_str() + 10), 0, 2);
            state_.settings.dock_hide_mode = static_cast<uint8_t>(mode);
            dock_bar_pointer_inside_ = false;
            dock_bar_last_reveal_touch_ms_ = (mode == 2) ? (NowAnimMs() - 500.0) : NowAnimMs();
            EvaluateDockAutoHide(NowAnimMs());
            StartAnimClock();
            SaveModel();
            SyncSettingsToPlugin();
            ShowUndoToast(mode == 0 ? L"程序坞：常驻显示"
                          : (mode == 1 ? L"程序坞：智能隐藏（有窗口遮挡时收回）"
                                       : L"程序坞：自动隐藏（鼠标贴边唤出）"));
        } else if (cmd == "dock-open-folder") {
            if (!spec.target_path.empty()) {
                const int slot = ResolveLiveDockItemIndex(spec);
                const model::RectI origin = DockItemClientRect(slot);
                OpenPathInPulseOrShell(spec.target_path, slot >= 0 ? &origin : nullptr);
            }
        } else if (cmd.starts_with("dock-stack-view:")) {
            const int v = std::clamp(std::atoi(cmd.c_str() + 16), 0, 3);
            state_.settings.dock_stack_view = static_cast<uint8_t>(v);
            SaveModel();
            const l10n::StringId names[] = {l10n::StringId::TextRenderAuto, l10n::StringId::DockStackViewFan,
                                            l10n::StringId::DockStackViewGrid, l10n::StringId::ViewList};
            ShowUndoToast(std::wstring(l10n::Get(l10n::StringId::DockStackViewAs)) + L" \u00B7 " +
                          std::wstring(l10n::Get(names[v])));
        } else if (cmd.starts_with("dock-stack-sort:")) {
            const int v = std::clamp(std::atoi(cmd.c_str() + 16), 0, 3);
            state_.settings.dock_stack_sort = static_cast<uint8_t>(v);
            SaveModel();
            const l10n::StringId names[] = {l10n::StringId::ColumnCreated, l10n::StringId::ColumnName,
                                            l10n::StringId::ColumnModified, l10n::StringId::ColumnType};
            ShowUndoToast(std::wstring(l10n::Get(l10n::StringId::SortBy)) + L" \u00B7 " +
                          std::wstring(l10n::Get(names[v])));
        } else if (cmd.starts_with("stage:")) {
            state_.settings.stage_manager = std::atoi(cmd.c_str() + 6) != 0;
            stage_turned_on_ = state_.settings.stage_manager;
            SaveModel();
            ApplyStageSettings();
        } else if (cmd.starts_with("stage-autohide:")) {
            state_.settings.stage_auto_hide = std::atoi(cmd.c_str() + 15) != 0;
            SaveModel();
            ApplyStageSettings();
        } else if (cmd.starts_with("stage-include:")) {
            const size_t idx = static_cast<size_t>(std::atoi(cmd.c_str() + 14));
            auto& keys = state_.settings.stage_excluded_apps;
            auto& names = state_.settings.stage_excluded_names;
            if (idx < keys.size()) {
                keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(idx));
                if (idx < names.size()) names.erase(names.begin() + static_cast<std::ptrdiff_t>(idx));
                SaveModel();
                ApplyStageSettings();
            }
        } else if (cmd.starts_with("stage-fs:")) {
            state_.settings.stage_fullscreen_reveal = static_cast<uint8_t>(std::clamp(std::atoi(cmd.c_str() + 9), 0, 2));
            SaveModel();
            ApplyStageSettings();
        } else if (cmd.starts_with("stage-seats:")) {
            state_.settings.stage_seats = static_cast<uint8_t>(std::clamp(std::atoi(cmd.c_str() + 12), 1, 4));
            SaveModel();
            ApplyStageSettings();
        } else if (cmd.starts_with("stage-apps:")) {
            const int n = std::atoi(cmd.c_str() + 11);
            state_.settings.stage_strip_apps = static_cast<uint8_t>(n <= 6 ? 6 : n <= 12 ? 12 : 20);
            SaveModel();
            ApplyStageSettings();
        } else if (cmd.starts_with("dock-preview:")) {
            state_.settings.dock_window_preview = std::atoi(cmd.c_str() + 13) != 0;
            if (!state_.settings.dock_window_preview) DismissDockPreview();
            SaveModel();
        } else if (cmd.starts_with("dock-apps-stack:")) {
            const bool on = std::atoi(cmd.c_str() + 16) != 0;
            if (!on) {
                dock_stack_.Close(false);
                if (overlays_.ActiveKind() == overlays::OverlayKind::DockAppDrawer) {
                    overlays_.Dismiss();
                }
            }
            state_.settings.dock_apps_stack = on;
            RefreshLiquidDockBar(true, false);
            StartAnimClock();
            SaveModel();
        } else if (cmd.starts_with("dock-minfx:")) {
            const int fx = std::clamp(std::atoi(cmd.c_str() + 11), 0, 2);
            state_.settings.dock_minimize_effect = static_cast<uint8_t>(fx);
            SaveModel();
            SyncSettingsToPlugin();
            ShowUndoToast(fx == 1 ? L"窗口收回/展开：神奇效果（Genie）"
                          : (fx == 2 ? L"窗口收回/展开：缩放效果（Scale）"
                                     : L"已关闭窗口收回/展开动画"));
        } else if (cmd == "dock-disable") {
            state_.settings.dock_enabled = false;
            dock_bar_pointer_inside_ = false;
            dock_bar_hover_presence_ = 0.0f;
            interaction_.dock_bar_hovered = false;
            interaction_.dock_bar_tooltip_alpha = 0.0f;
            RecomputeLayout();
            StartAnimClock(); // Smoothly slide Dock downward off-screen instead of snapping out
            SaveModel();
            SyncSettingsToPlugin();
            ShowUndoToast(L"已隐藏程序坞（桌面右键 → 查看可重新开启）");
        } else if (cmd == "toggle-grid") {
            state_.settings.align_to_grid = !state_.settings.align_to_grid;
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd.starts_with("loose-sort:")) {
            const int sb = std::clamp(cmd[11] - '0', 0, 4);
            state_.settings.loose_sort_by = static_cast<model::GroupSortBy>(sb);
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd == "scene-work" || cmd == "scene-focus" || cmd == "scene-present") {
            state_.settings.active_scene = (cmd == "scene-focus")
                                               ? model::DesktopScene::Focus
                                               : ((cmd == "scene-present") ? model::DesktopScene::Present
                                                                           : model::DesktopScene::Work);
            RecomputeLayout();
            SaveModel();
            SyncSettingsToPlugin();
            renderer_.InvalidateAll();
        } else if (cmd == "toggle-icons") {
            state_.settings.icons_hidden = !state_.settings.icons_hidden;
            if (state_.settings.icons_hidden) CancelHoverPreview();
            SaveModel();
            SyncSettingsToPlugin();
            renderer_.InvalidateAll();
        } else if (cmd == "new-folder") {
            CreateNewDesktopEntry(true, L"新建文件夹");
        } else if (cmd == "new-txt") {
            CreateNewDesktopEntry(false, L"新建文本文档.txt");
        } else if (cmd == "new-md") {
            CreateNewDesktopEntry(false, L"新建笔记.md");
        } else if (cmd == "open-desktop-pulse") {
            OpenPathInPulseOrShell(mount::ResolveKnownFolder(FOLDERID_Desktop));
        } else if (cmd == "open-terminal") {
            const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
            std::thread([desk] {
                const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                if (FAILED(com) || FAILED(LaunchViaDesktopExplorer(L"wt.exe", L"", desk))) {
                    if (ShellExecuteW(nullptr, L"open", L"wt.exe", nullptr, desk.c_str(), SW_SHOWNORMAL) <=
                        reinterpret_cast<HINSTANCE>(32)) {
                        ShellExecuteW(nullptr, L"open", L"powershell.exe", nullptr, desk.c_str(), SW_SHOWNORMAL);
                    }
                }
                if (SUCCEEDED(com)) CoUninitialize();
            }).detach();
        } else if (cmd == "sys-display") {
            ShellExecuteW(nullptr, L"open", L"ms-settings:display", nullptr, nullptr, SW_SHOWNORMAL);
        } else if (cmd == "sys-personalize") {
            ShellExecuteW(nullptr, L"open", L"ms-settings:personalization", nullptr, nullptr, SW_SHOWNORMAL);
        } else if (cmd == "open-pack-settings") {
            AllowSetForegroundWindow(ASFW_ANY);
            if (pipe_.IsConnected()) {
                pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                           "{\"mode\":\"settings\",\"path\":\"pulse:settings:native-extensions/pulse.desktop\"}");
            } else {
                LaunchPulseUriFallback(L"pulse:settings:native-extensions/pulse.desktop");
            }
        } else if (cmd == "open-item" && !spec.target_path.empty()) {
            LaunchAsync(spec.target_path);
        } else if (cmd == "run-as-admin" && !spec.target_path.empty()) {
            ShellExecuteW(nullptr, L"runas", spec.target_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (cmd == "reveal-shortcut-target" && !spec.target_path.empty()) {
            const std::wstring target = ResolveShortcutTargetPath(spec.target_path);
            if (pipe_.IsConnected()) {
                AllowSetForegroundWindow(ASFW_ANY);
                pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                           "{\"mode\":\"reveal\",\"path\":" + ipc::JsonQuoteWide(target) + "}");
            } else {
                const std::wstring arg = L"/select,\"" + target + L"\"";
                LaunchDetached(L"explorer.exe", arg);
            }
        } else if (cmd == "quick-look" && !spec.target_path.empty()) {
            OpenQuickLookForPath(spec.target_path);
        } else if (cmd == "reveal-in-pulse" && !spec.target_path.empty()) {
            AllowSetForegroundWindow(ASFW_ANY);
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"reveal\",\"path\":" + ipc::JsonQuoteWide(spec.target_path) + "}");
        } else if ((cmd == "copy-item" || cmd == "cut-item") && !target_paths.empty()) {
            CopyItemsToClipboard(mount_.Hwnd(), target_paths, cmd == "cut-item");
        } else if (cmd == "copy-path" && !target_paths.empty()) {
            std::wstring joined;
            for (size_t i = 0; i < target_paths.size(); ++i) {
                if (i > 0) joined += L"\r\n";
                joined += target_paths[i];
            }
            CopyWideTextToClipboard(mount_.Hwnd(), joined);
            ShowUndoToast(L"已复制路径到剪贴板");
        } else if (cmd == "properties" && !spec.target_path.empty()) {
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_INVOKEIDLIST;
            sei.lpVerb = L"properties";
            sei.lpFile = spec.target_path.c_str();
            sei.nShow = SW_SHOWNORMAL;
            ShellExecuteExW(&sei);
        } else if (cmd == "open-tag-pulse" && !spec.current_tag_id.empty()) {
            if (parent_pid_ != 0) AllowSetForegroundWindow(parent_pid_);
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"open\",\"path\":" + ipc::JsonQuoteWide(L"pulse:tag:" + spec.current_tag_id) + "}");
        } else if (cmd == "manage-tags-pulse") {
            if (parent_pid_ != 0) AllowSetForegroundWindow(parent_pid_);
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"open\",\"path\":\"pulse:tag-manager\"}");
        } else if (cmd.starts_with("tag:") && !target_paths.empty()) {
            const std::wstring tid = ipc::Utf8ToWide(cmd.substr(4));
            const bool clear_mode = (tid == L"clear");
            for (auto& it : state_.items) {
                if (std::find(target_paths.begin(), target_paths.end(), it.path) == target_paths.end()) continue;
                const std::wstring prev_tid = it.tag_id;
                const bool clear = clear_mode || (prev_tid == tid);
                it.tag_id = clear ? L"" : tid;
                it.tag_argb = 0;
                if (!clear) {
                    for (const auto& opt : tag_palette_) {
                        if (opt.id == tid) it.tag_argb = opt.argb;
                    }
                }
                if (clear_mode) {
                    pipe_.Send(ipc::MessageType::SetTagReq, ++next_req_id_,
                               "{\"path\":" + ipc::JsonQuoteWide(it.path) +
                               ",\"tag_id\":\"*\",\"clear_all\":true,\"tagged\":false}");
                } else if (clear) {
                    pipe_.Send(ipc::MessageType::SetTagReq, ++next_req_id_,
                               "{\"path\":" + ipc::JsonQuoteWide(it.path) +
                               ",\"tag_id\":" + ipc::JsonQuoteWide(tid) +
                               ",\"tagged\":false}");
                } else {
                    pipe_.Send(ipc::MessageType::SetTagReq, ++next_req_id_,
                               "{\"path\":" + ipc::JsonQuoteWide(it.path) +
                               ",\"tag_id\":" + ipc::JsonQuoteWide(tid) +
                               ",\"prev_tag_id\":" + ipc::JsonQuoteWide(prev_tid) +
                               ",\"tagged\":true}");
                }
            }
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (cmd == "add-to-tray" && !target_paths.empty()) {
            StagePathsInTray(target_paths);
        } else if (cmd == "rename-item" && !spec.target_path.empty()) {
            StartInlineRenameForPath(spec.target_path);
        } else if (cmd == "delete-item" && !target_paths.empty()) {
            RecyclePathsWithUndoToast(target_paths);
        } else if (!spec.target_group_id.empty()) {
            for (size_t i = 0; i < state_.groups.size(); ++i) {
                auto& g = state_.groups[i];
                if (g.id != spec.target_group_id) continue;
                if (cmd.starts_with("group-view:") && cmd.size() == 12 && cmd[11] >= '0' && cmd[11] <= '3') {
                    const auto view = static_cast<model::GroupViewMode>(cmd[11] - '0');
                    if (g.view_mode == view) return;
                    PushUndo(l10n::Get(l10n::StringId::DesktopGroupChangeView));
                    g.view_mode = view;
                    interaction_.group_pages.erase(g.id);
                } else if (cmd == "group-detach-tab") {
                    auto detached = state_.groups;
                    if (!model::DetachGroupTab(detached, g.id, PrimaryWorkAreaClient(), {},
                                              state_.settings.icon_size, CurrentTileObstacles())) {
                        ShowUndoToast(l10n::Get(l10n::StringId::DesktopGroupDetachNoSpace));
                        return;
                    }
                    PushUndo(l10n::Get(l10n::StringId::DesktopGroupDetachTab));
                    state_.groups = std::move(detached);
                    group_hover_.Reset();
                } else if (cmd == "toggle-collapse") {
                    g.collapsed = !g.collapsed;
                } else if (cmd == "rename-group") {
                    BeginGroupTitleRename(g.id);
                    return;
                } else if (cmd == "advanced-rule") {
                    OpenGroupRulePopoverForIndex(i, true);
                    return;
                } else if (cmd == "retry-mapped") {
                    g.mapped_folder_loading = true;
                    directory_refresh_.Scan(g, mount_.Hwnd(), kMsgDirectoryReady);
                    renderer_.InvalidateAll();
                    return;
                } else if (cmd == "group-filter") {
                    BeginGroupFilter(g.id);
                    return;
                } else if (cmd == "group-filter-clear") {
                    SetGroupFilter(g.id, {});
                    return;
                } else if (cmd == "edit-rule") {
                    OpenGroupRulePopoverForIndex(i);
                    return;
                } else if (cmd == "ai-organize-group") {
                    OpenAiOrganizeDrawer(g.id);
                    return;
                } else if (cmd == "sort-name") g.sort_by = model::GroupSortBy::Name;
                else if (cmd == "sort-mtime") g.sort_by = model::GroupSortBy::ModifiedTime;
                else if (cmd == "sort-size") g.sort_by = model::GroupSortBy::Size;
                else if (cmd == "sort-type") g.sort_by = model::GroupSortBy::Type;
                else if (cmd == "sort-manual") g.sort_by = model::GroupSortBy::Manual;
                else if (cmd.starts_with("group-cols:") && cmd.size() >= 12) {
                    if (GroupLocked(i)) { group_lock_hint_shown_ = false; ShowGroupLockedHint(); return; }
                    PushUndo(L"调整分组列数");
                    const int c = std::clamp(cmd[11] - '0', model::kGroupMinCols, model::kGroupMaxCols);
                    model::ResizeGroupColumns(state_.groups, i, c, g.visible_rows,
                                              PrimaryWorkAreaClient(), model::RectI{},
                                              state_.settings.icon_size, CurrentTileObstacles());
                } else if (cmd == "mat-follow") g.material = model::CardMaterial::FollowHost;
                else if (cmd == "mat-acrylic") g.material = model::CardMaterial::Acrylic;
                else if (cmd == "mat-liquid") g.material = model::CardMaterial::LiquidGlass;
                else if (cmd == "mat-mica") g.material = model::CardMaterial::Mica;
                else if (cmd == "mat-mica-alt") g.material = model::CardMaterial::MicaAlt;
                else if (cmd == "mat-solid") g.material = model::CardMaterial::Solid;
                else if (cmd == "toggle-focus") g.focus_visible = !g.focus_visible;
                else if (cmd == "toggle-lock") {
                    const bool lock = !GroupLocked(i);
                    for (size_t member : model::TabMembers(state_.groups, g.id)) state_.groups[member].locked = lock;
                    g.locked = lock;
                }
                else if (cmd == "open-group-pulse") {
                    OpenPathInPulseOrShell(g.mapped_folder_path.empty()
                                               ? mount::ResolveKnownFolder(FOLDERID_Desktop)
                                               : g.mapped_folder_path,
                                           &group_views_[i].frame);
                    return;
                } else if (cmd == "map-single-child-folder") {
                    if (i < group_views_.size() && !group_views_[i].single_subfolder_path.empty()) {
                        BindGroupToFolder(i, group_views_[i].single_subfolder_path, /*push_undo=*/true);
                        return;
                    }
                } else if (cmd == "map-real-folder") {
                    const std::wstring dir = PickFolderDialog(L"选择要映射到此分组的文件夹");
                    if (!dir.empty()) {
                        BindGroupToFolder(i, dir, /*push_undo=*/true);
                    }
                    return;
                } else if (cmd == "unmap-real-folder") {
                    if (!g.mapped_folder_path.empty()) {
                        PushUndo(L"解除文件夹映射");
                        g.mapped_folder_path.clear();
                        g.mapped_folder_missing = false;
                        interaction_.group_pages.erase(g.id);
                        SyncWatcherDirectories();
                        RefreshDesktopItems();
                        RefreshHealthStats();
                        ShowUndoToast(L"已解除文件夹映射，原文件夹未改动");
                    }
                } else if (cmd == "delete-group") {
                    PushUndo(L"删除分组");
                    const std::string gid = g.id;
                    const bool was_mapped = !g.mapped_folder_path.empty();
                    interaction_.group_pages.erase(gid);
                    for (auto& it : state_.items) {
                        if (it.pinned_group_id == gid) it.pinned_group_id.clear();
                    }
                    state_.groups.erase(state_.groups.begin() + static_cast<ptrdiff_t>(i));
                    if (was_mapped) {
                        SyncWatcherDirectories();
                        RefreshDesktopItems();
                        RefreshHealthStats();
                    }
                }
                break;
            }
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
        } else if (!spec.target_tile_id.empty()) {
            for (size_t i = 0; i < state_.tiles.size(); ++i) {
                auto& t = state_.tiles[i];
                if (t.id != spec.target_tile_id) continue;
                if (cmd == "toggle-clock") {
                    if (t.stack.empty()) t.analog_clock = !t.analog_clock;
                    else { auto& m = t.stack[static_cast<size_t>(std::clamp(t.stack_index, 0, static_cast<int>(t.stack.size()) - 1))]; m.analog_clock = !m.analog_clock; }
                    RefreshWidgetDetail(model::TileKind::Clock);
                } else if (cmd.starts_with("tile-stack-sel:")) {
                    t.stack_index = std::clamp(std::atoi(cmd.c_str() + 15), 0, std::max(0, static_cast<int>(t.stack.size()) - 1));
                } else if (cmd == "tile-stack-rotate") {
                    t.smart_rotate = !t.smart_rotate;
                } else if (cmd == "tile-unstack") {
                    PushUndo(L"移出叠放");
                    const size_t before = state_.tiles.size();
                    if (!model::UnstackActiveMember(state_.tiles, spec.target_tile_id)) {
                        ShowUndoToast(L"没有足够空间拆分叠放");
                    } else if (state_.tiles.size() > before && state_.tiles.back().free_placed) {
                        auto& extra_tile = state_.tiles.back();
                        const std::vector<model::DesktopTile> prior(state_.tiles.begin(), state_.tiles.end() - 1);
                        const model::PointI spot = model::FindFreeDesktopSpotForTile(
                            prior, CurrentGroupFrames(), PrimaryWorkAreaClient(), tile_board_rect_,
                            extra_tile.w, extra_tile.h);
                        extra_tile.x = spot.x;
                        extra_tile.y = spot.y;
                    }
                    RecomputeLayout();
                    break;
                } else if (cmd.starts_with("tile-mat:")) {
                    PushUndo(L"磁贴效果");
                    const std::string v = cmd.substr(9);
                    t.material = v == "acrylic" ? model::CardMaterial::Acrylic
                               : v == "liquid-glass" ? model::CardMaterial::LiquidGlass
                               : v == "mica" ? model::CardMaterial::Mica
                               : v == "mica-alt" ? model::CardMaterial::MicaAlt : v == "solid" ? model::CardMaterial::Solid
                               : model::CardMaterial::FollowHost;
                } else if (cmd == "tile-bg:material") {
                    PushUndo(L"磁贴背景");
                    t.look.background = model::TileBackground::Material;
                } else if (cmd.starts_with("tile-color:")) {
                    PushUndo(L"磁贴背景");
                    t.look.background = model::TileBackground::Color;
                    t.look.color_argb = static_cast<uint32_t>(std::strtoul(cmd.c_str() + 11, nullptr, 16));
                } else if (cmd == "tile-image-pick" || cmd == "tile-image-photos") {
                    std::wstring path;
                    if (cmd == "tile-image-photos") {
                        if (!live_data_.photo_paths.empty()) path = live_data_.photo_paths[live_data_.active_photo_index % live_data_.photo_paths.size()];
                    } else {
                        const std::string tid = t.id;
                        path = PickImageFile();
                        auto again = std::find_if(state_.tiles.begin(), state_.tiles.end(), [&](const model::DesktopTile& x) { return x.id == tid; });
                        if (again == state_.tiles.end() || path.empty()) return;
                        PushUndo(L"磁贴背景");
                        again->look.background = model::TileBackground::Image;
                        again->look.image_path = path;
                        SaveModel();
                        renderer_.InvalidateAll();
                        return;
                    }
                    if (path.empty()) return;
                    PushUndo(L"磁贴背景");
                    t.look.background = model::TileBackground::Image;
                    t.look.image_path = path;
                } else if (cmd == "tile-show-title") {
                    t.look.show_title = !t.look.show_title;
                } else if (cmd == "tile-rename") {
                    OpenTileTextEditor(t, "@title:" + t.id, t.look.title_override.empty() ? model::ActiveTileView(t).title : t.look.title_override);
                    return;
                } else if (cmd == "tile-reset-look") {
                    PushUndo(L"恢复磁贴默认");
                    t.look = {};
                    t.material = model::CardMaterial::FollowHost;
                }
                // Widget commands are disjoint from tile appearance commands above.
                if (cmd == "todo-add") {
                    std::wstring lines;
                    for (const auto& td : state_.todos) lines += td.text + L"\n";
                    OpenTileTextEditor(t, "@todos", lines);
                    return;
                } else if (cmd.starts_with("todo-toggle:")) {
                    // From the 日历 detail card: tick a to-do off (or back on) without leaving the card.
                    const size_t todo_i = static_cast<size_t>(std::max(0, std::atoi(cmd.c_str() + 12)));
                    if (todo_i < state_.todos.size()) {
                        state_.todos[todo_i].done = !state_.todos[todo_i].done;
                        SaveModel();
                        RefreshWidgetDetail(model::TileKind::Calendar);
                        for (const auto& x : state_.tiles) {
                            const auto k = model::ActiveTileView(x).kind;
                            if (k == model::TileKind::Todo || k == model::TileKind::Calendar)
                                renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, x));
                        }
                    }
                    return;
                } else if (cmd == "todo-clear-done") {
                    PushUndo(L"清除已完成");
                    std::erase_if(state_.todos, [](const model::TodoItem& td) { return td.done; });
                } else if (cmd == "weather-refresh") {
                    RequestWeather(true);
                } else if (cmd.starts_with("weather-city:")) {
                    state_.settings.weather_city = ipc::Utf8ToWide(cmd.substr(13));
                    RequestWeather(true);
                    SyncSettingsToPlugin();
                } else if (cmd == "weather-city-custom") {
                    OpenTileTextEditor(t, "@weather_city", state_.settings.weather_city);
                    return;
                } else if (cmd == "photo-next") {
                    AdvancePhoto(t.photo_shuffle);
                    photo_last_switch_ms_ = GetTickCount64();
                } else if (cmd.starts_with("photo-interval:")) {
                    const int seconds = std::clamp(std::atoi(cmd.c_str() + 15), 0, 3600);
                    for (auto& x : state_.tiles)
                        if (x.id == t.id) x.photo_interval_s = seconds;
                    state_.settings.widgets.photo_interval_s = static_cast<uint16_t>(seconds);
                    photo_last_switch_ms_ = GetTickCount64();
                    SaveModel();
                    SyncSettingsToPlugin();
                    EnsurePhotoTimer();
                    return;
                } else if (cmd == "open-clock-app") {
                    ShellExecuteW(nullptr, L"open", L"ms-clock:", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "open-this-pc") {
                    OpenPathInPulseOrShell(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", nullptr);
                    return;
                } else if (cmd == "disk-cleanup") {
                    ShellExecuteW(nullptr, L"open", L"cleanmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd.starts_with("note-color:")) {
                    const int colour = std::clamp(std::atoi(cmd.c_str() + 11), 0, 5);
                    for (auto& x : state_.tiles)
                        if (x.id == t.id) x.note_color = colour;
                    SaveModel();
                    renderer_.InvalidateAll();
                    return;
                } else if (cmd == "photo-shuffle") {
                    bool new_shuf = !state_.settings.widgets.photo_shuffle;
                    for (auto& x : state_.tiles) {
                        if (x.id == t.id) {
                            x.photo_shuffle = !x.photo_shuffle;
                            new_shuf = x.photo_shuffle;
                        }
                    }
                    state_.settings.widgets.photo_shuffle = new_shuf;
                    SaveModel();
                    SyncSettingsToPlugin();
                    return;
                } else if (cmd == "photo-folder-reset") {
                    for (auto& x : state_.tiles)
                        if (x.id == t.id) x.target_path.clear();
                    SaveModel();
                    RefreshLiveTileData();
                    renderer_.InvalidateAll();
                    return;
                } else if (cmd == "pick-photo-folder") {
                    const std::string tid = t.id;
                    const std::wstring dir = PickFolderDialog(L"选择照片轮播文件夹");
                    if (dir.empty()) return;
                    for (auto& x : state_.tiles) {
                        if (x.id == tid) x.target_path = dir;
                    }
                    RefreshLiveTileData();
                } else if (cmd == "open-latest-download") {
                    if (!live_data_.download_items.empty()) {
                        LaunchAsync(live_data_.download_items.front().path);
                    }
                    return;
                } else if (cmd == "clear-recent") {
                    live_data_.recent_items.clear();
                    std::thread([]() { SHAddToRecentDocs(SHARD_PIDL, nullptr); }).detach();
                    ShowUndoToast(L"已清除最近访问记录");
                } else if (cmd == "change-tile-target") {
                    const std::string tid = t.id;
                    const std::wstring dir = PickFolderDialog(L"选择磁贴目标文件夹");
                    if (dir.empty()) return;
                    for (auto& x : state_.tiles) {
                        if (x.id == tid) {
                            x.target_path = dir;
                            const std::wstring fn = std::filesystem::path(dir).filename().wstring();
                            if (!fn.empty()) x.title = fn;
                        }
                    }
                    RefreshLiveTileData();
                } else if (cmd == "empty-recycle-bin") {
                    const HWND notify_hwnd = mount_.Hwnd();
                    std::thread([notify_hwnd]() {
                        SHEmptyRecycleBinW(notify_hwnd, nullptr, 0);
                        if (notify_hwnd && IsWindow(notify_hwnd)) {
                            PostMessageW(notify_hwnd, kMsgFolderChanged, 0, 0);
                        }
                    }).detach();
                    return;
                } else if (cmd == "open-storage-settings") {
                    ShellExecuteW(nullptr, L"open", L"ms-settings:storagesense", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "open-clock-app") {
                    ShellExecuteW(nullptr, L"open", L"ms-clock:", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "open-calendar-app") {
                    ShellExecuteW(nullptr, L"open", L"outlookcal:", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "copy-note") {
                    CopyWideTextToClipboard(mount_.Hwnd(), model::ActiveTileView(t).note_body);
                    ShowUndoToast(L"已复制便笺内容");
                    return;
                } else if (cmd == "clear-note") {
                    PushUndo(L"清空便笺");
                    t.note_body.clear();
                } else if (cmd == "tray-open-pulse") {
                    const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
                    pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                               "{\"mode\":\"tray\",\"path\":" + ipc::JsonQuoteWide(desk) + "}");
                    return;
                } else if (cmd == "tray-release-desktop") {
                    const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
                    if (!desk.empty()) {
                        pipe_.Send(ipc::MessageType::TrayMutateReq, ++next_req_id_,
                                   "{\"op\":\"release\",\"dest\":" + ipc::JsonQuoteWide(desk) + "}");
                    }
                    return;
                } else if (cmd == "tray-clear") {
                    live_data_.tray_entries.clear();
                    live_data_.tray_total_bytes = 0;
                    pipe_.Send(ipc::MessageType::TrayMutateReq, ++next_req_id_, "{\"op\":\"clear\"}");
                } else if (cmd == "open-taskmgr") {
                    ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "open-resmon") {
                    ShellExecuteW(nullptr, L"open", L"resmon.exe", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "open-sys-about") {
                    ShellExecuteW(nullptr, L"open", L"ms-settings:about", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                }
                if (cmd == "open-power-settings") {
                    ShellExecuteW(nullptr, L"open", L"ms-settings:powersleep", nullptr, nullptr, SW_SHOWNORMAL);
                    return;
                } else if (cmd == "pomo-toggle") {
                    live_data_.pomodoro.Toggle();
                    renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                    return;
                } else if (cmd == "pomo-reset") {
                    live_data_.pomodoro.Reset();
                    renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                    return;
                } else if (cmd == "pomo-25") {
                    live_data_.pomodoro.SetPreset(live::PomodoroPhase::Focus, 25);
                    renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                    return;
                } else if (cmd == "pomo-45") {
                    live_data_.pomodoro.SetPreset(live::PomodoroPhase::Focus, 45);
                    renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                    return;
                } else if (cmd == "pomo-break") {
                    live_data_.pomodoro.SetPreset(live::PomodoroPhase::ShortBreak, live_data_.pomodoro.focus_minutes);
                    renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                    return;
                } else if (cmd == "media-play") {
                    media_monitor_.SendCommand(live::MediaCommand::PlayPause);
                    return;
                } else if (cmd == "media-prev") {
                    media_monitor_.SendCommand(live::MediaCommand::Previous);
                    return;
                } else if (cmd == "media-next") {
                    media_monitor_.SendCommand(live::MediaCommand::Next);
                    return;
                } else if (cmd == "countdown-edit-title") {
                    OpenTileTextEditor(t, "@countdown_title:" + t.id, t.title);
                    return;
                } else if (cmd == "countdown-edit-date") {
                    SYSTEMTIME now{};
                    GetLocalTime(&now);
                    const auto cd = live::ComputeCountdown(t.title, t.countdown_date, now);
                    OpenTileTextEditor(t, "@countdown_date:" + t.id, t.countdown_date.empty() ? cd.target_iso : t.countdown_date);
                    return;
                } else if (cmd == "countdown-plus30") {
                    SYSTEMTIME now{};
                    GetLocalTime(&now);
                    FILETIME ft{};
                    if (SystemTimeToFileTime(&now, &ft)) {
                        ULARGE_INTEGER ul{};
                        ul.LowPart = ft.dwLowDateTime;
                        ul.HighPart = ft.dwHighDateTime;
                        ul.QuadPart += 30ull * 86400ull * 10000000ull;
                        ft.dwLowDateTime = ul.LowPart;
                        ft.dwHighDateTime = ul.HighPart;
                        SYSTEMTIME fut{};
                        if (FileTimeToSystemTime(&ft, &fut)) {
                            wchar_t iso[16]{};
                            std::swprintf(iso, ARRAYSIZE(iso), L"%04u-%02u-%02u", fut.wYear, fut.wMonth, fut.wDay);
                            t.countdown_date = iso;
                            RefreshWidgetDetail(model::TileKind::Countdown);
                        }
                    }
                    break;
                }
                if (cmd == "apps-all-out") {
                    PushUndo(L"全部放回桌面");
                    for (auto& it : state_.items) if (it.in_apps_tile) { it.pinned_group_id.clear(); it.force_loose = true; }
                    RecomputeLayout();
                } else if (cmd == "tiles-edit" || cmd == "tiles-edit-done") {
                    SetTileEditMode(cmd == "tiles-edit");
                    return;
                } else if (cmd == "toggle-tile-live") {
                    t.live_content = !t.live_content;
                } else if (cmd == "edit-note") {
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    OpenStickyNotePopoverForTile(t, tr);
                    return;
                } else if (cmd == "remove-tile") {
                    PushUndo(L"取消固定磁贴");
                    state_.tiles.erase(state_.tiles.begin() + static_cast<ptrdiff_t>(i));
                    media_monitor_.SetEnabled(WantMediaSessions());
                } else if (cmd.starts_with("tile-size:") && cmd.size() >= 13) {
                    const size_t xp = cmd.find('x', 10);
                    if (xp != std::string::npos) {
                        const int c = std::clamp(std::stoi(cmd.substr(10, xp - 10)), 1, model::kTileMaxCols);
                        const int r = std::clamp(std::stoi(cmd.substr(xp + 1)), 1, model::kTileMaxRows);
                        const bool any_free = std::any_of(state_.tiles.begin(), state_.tiles.end(),
                                                          [](const model::DesktopTile& x) { return x.free_placed; });
                        auto res = !any_free
                            ? model::PreviewTilePlacement(state_.tiles, t.id, std::min(t.col, model::kTileCols - c),
                                                          std::min(t.row, model::kTileRows - r), {c, r})
                            : model::TilePlacementResult{};
                        PushUndo(L"调整磁贴大小");
                        if (res.valid) {
                            state_.tiles = std::move(res.updated_tiles);
                        } else {
                            model::ResizeTileFreeInteractive(
                                state_.tiles, i,
                                model::DefaultTileSpanPx(c), model::DefaultTileSpanPx(r),
                                PrimaryWorkAreaClient(), tile_board_rect_, CurrentGroupFrames());
                            model::CommitTileRestOrigins(state_.tiles);
                        }
                        RecomputeLayout();
                    }
                } else if (cmd == "open-tile") {
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    ActivateTileClick(i, tr);
                    return;
                }
                break;
            }
            SaveModel();
            renderer_.InvalidateAll();
        }
    }

    std::vector<std::pair<model::TileKind, bool>> WidgetCatalog() const {
        static constexpr model::TileKind kWidgets[] = {
            model::TileKind::Photos, model::TileKind::Weather, model::TileKind::Calendar, model::TileKind::Todo,
            model::TileKind::Clock, model::TileKind::StickyNote, model::TileKind::Apps, model::TileKind::StagingTray,
            model::TileKind::Downloads, model::TileKind::Recent, model::TileKind::System, model::TileKind::DiskRing,
            model::TileKind::Pomodoro, model::TileKind::MediaPlayer, model::TileKind::Countdown, model::TileKind::Battery,
            model::TileKind::RecycleBin, model::TileKind::ThisPC, model::TileKind::PulseLauncher};
        std::vector<std::pair<model::TileKind, bool>> out;
        for (const auto k : kWidgets) out.push_back({k, model::BoardHasKind(state_.tiles, k)});
        return out;
    }
    void OpenTileMenu(size_t ti, int x, int y, std::string initial_submenu = {}) {
        if (ti >= state_.tiles.size()) return;
        const auto& t = state_.tiles[ti];
        const auto view = model::ActiveTileView(t);
        POINT scr{x, y};
        mount_.ClientToScreenDip(&scr);
        overlays::ContextMenuSpec spec{};
        spec.screen_anchor = scr;
        spec.target_kind = overlays::ContextMenuTargetKind::LiveTile;
        spec.target_tile_id = t.id;
        spec.tile_kind = view.kind;
        spec.tile_size = t.size;
        spec.tile_live_content = t.live_content;
        spec.tile_analog_clock = view.analog_clock;
        spec.tile_material = t.material;
        spec.tile_look = t.look;
        for (const auto& m : t.stack) spec.tile_stack_names.push_back(m.title);
        spec.tile_stack_index = t.stack_index;
        spec.tile_smart_rotate = t.smart_rotate;
        spec.tile_photo_interval_s = t.photo_interval_s;
        spec.tile_photo_shuffle = t.photo_shuffle;
        spec.tile_photo_custom_folder = !t.target_path.empty();
        spec.tile_note_color = t.note_color;
        spec.tile_edit_mode = interaction_.tile_edit_mode;
        spec.tile_has_photos = !live_data_.photo_paths.empty();
        spec.current_weather_city = state_.settings.weather_city;
        spec.recycle_bin_empty = (live_data_.recycle_bin.item_count == 0 && live_data_.recycle_bin.total_bytes == 0);
        spec.undo_label = undo_.NextUndoLabel();
        spec.initial_open_submenu_id = std::move(initial_submenu);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenContextMenu(spec, state_.settings);
    }

    void ApplyGroupRule(const std::string& gid, const model::GroupRule& rule) {
        for (auto& g : state_.groups) {
            if (g.id != gid || !g.mapped_folder_path.empty() || g.rule == rule) continue;
            PushUndo(l10n::Get(l10n::StringId::DesktopRuleChange));
            g.rule = rule;
            g.rule_summary = model::FormatRuleSummary(rule);
            RecomputeLayout();
            SaveModel();
            renderer_.InvalidateAll();
            return;
        }
    }

    void OpenGroupRulePopoverForIndex(size_t group_idx, bool advanced = false) {
        if (group_idx >= state_.groups.size() || group_idx >= group_views_.size()) return;
        POINT tl{group_views_[group_idx].frame.x, group_views_[group_idx].frame.y};
        POINT br{group_views_[group_idx].frame.right(),
                 group_views_[group_idx].frame.y + model::kGroupHeaderHeight};
        mount_.ClientToScreenDip(&tl);
        mount_.ClientToScreenDip(&br);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        if (advanced) {
            rule_editor_.Open(mount_.Hwnd(), RECT{tl.x, tl.y, br.x, br.y}, state_, group_idx,
                [this](const auto& gid, const auto& rule) { ApplyGroupRule(gid, rule); });
        } else {
            overlays_.OpenGroupRulePopover(RECT{tl.x, tl.y, br.x, br.y}, state_.groups[group_idx]);
        }
        SyncOverlayInteractionFlags();
    }

    void OpenStickyNotePopoverForTile(const model::DesktopTile& tile, const model::RectI& tile_rc) {
        POINT tl{tile_rc.x, tile_rc.y};
        POINT br{tile_rc.right(), tile_rc.bottom()};
        mount_.ClientToScreenDip(&tl);
        mount_.ClientToScreenDip(&br);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenStickyNotePopover(RECT{tl.x, tl.y, br.x, br.y}, tile.id, tile.note_body);
        SyncOverlayInteractionFlags();
    }

    // ----- widgets: edit mode, stacks, the 应用 and 待办 tiles -----
    // 天气: fetched off the UI thread at most every 30 minutes (or now, when asked or the city changed).
    void RequestWeather(bool force) {
        const std::wstring city = state_.settings.weather_city;
        if (city.empty()) {
            live_data_.weather = {};
            live_data_.weather.status = L"在设置里选一个城市";
            return;
        }
        const uint64_t now = GetTickCount64();
        if (!force && city == weather_fetched_city_ && weather_fetched_tick_ && now - weather_fetched_tick_ < static_cast<uint64_t>(std::max<uint8_t>(state_.settings.widgets.weather_refresh_min, 15)) * 60ull * 1000) return;
        if (weather_inflight_->exchange(true)) return;
        weather_fetched_city_ = city;
        weather_fetched_tick_ = now;
        if (!live_data_.weather.valid) live_data_.weather.status = L"正在获取天气…";
        const HWND target = mount_.Hwnd();
        auto inflight = weather_inflight_;
        std::thread([city, target, inflight]() {
            auto* result = new live::WeatherResult(live::FetchWeather(city));
            inflight->store(false);
            if (!PostMessageW(target, kMsgWeatherReady, 0, reinterpret_cast<LPARAM>(result))) delete result;
        }).detach();
    }
    void ApplyWeather(std::unique_ptr<live::WeatherResult> r) {
        auto& w = live_data_.weather;
        if (!r->ok) {
            // Keep the last good forecast and say why it is old only when there is none.
            if (!w.valid) w.status = r->error;
            // Retry in five minutes, whatever the refresh interval (back-date the last fetch accordingly).
            const uint64_t refresh_ms = static_cast<uint64_t>(std::max<uint8_t>(state_.settings.widgets.weather_refresh_min, 15)) * 60ull * 1000;
            weather_fetched_tick_ = GetTickCount64() - (refresh_ms - 5ull * 60 * 1000);
        } else {
            w.valid = true;
            w.status.clear();
            w.city = r->city.empty() ? state_.settings.weather_city : r->city;
            w.temp_c = r->temp_c; w.code = r->code; w.hi_c = r->hi_c; w.lo_c = r->lo_c;
            w.feels_c = r->feels_c; w.humidity_pct = r->humidity_pct; w.wind_kmh = r->wind_kmh;
            w.utc_offset_s = r->utc_offset_s; w.has_utc_offset = r->has_utc_offset;
            w.is_day = r->is_day; w.has_sun = r->has_sun;
            w.sunrise_min = r->sunrise_min; w.sunset_min = r->sunset_min;
            SYSTEMTIME now{};
            GetLocalTime(&now);
            wchar_t at[8]{};
            std::swprintf(at, ARRAYSIZE(at), L"%02u:%02u", now.wHour, now.wMinute);
            w.updated = at;
            w.hours.clear();
            for (const auto& h : r->hours) w.hours.push_back({h.label, h.code, h.temp_c, h.is_day});
            w.days.clear();
            for (const auto& d : r->days) w.days.push_back({d.label, d.code, d.lo_c, d.hi_c});
        }
        for (const auto& t : state_.tiles)
            if (model::ActiveTileView(t).kind == model::TileKind::Weather)
                renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
        RefreshWidgetDetail(model::TileKind::Weather);
    }
    // 小组件 options changed (or loaded): carry them into the live widget state.
    void ApplyWidgetPrefs() {
        const auto& w = state_.settings.widgets;
        auto& p = live_data_.pomodoro;
        p.short_min = w.short_break_min;
        p.long_min = w.long_break_min;
        if (!p.running) {
            p.focus_minutes = w.focus_min;
            p.Reset();
        }
        if (!w.battery_bluetooth) live_data_.battery.bt_devices.clear();
        for (auto& t : state_.tiles) {
            if (model::ActiveTileView(t).kind == model::TileKind::Photos) {
                t.photo_interval_s = static_cast<int>(w.photo_interval_s);
                t.photo_shuffle = w.photo_shuffle;
            }
        }
        EnsurePhotoTimer();
        dock_sys_monitor_.SetClock24h(w.clock_24h);
        last_bt_sample_ms_ = 0;
        last_battery_sample_ms_ = 0;  // sample again on the next tick
    }
    void RequestDriveSample() {
        if (renderer_.ActivitySuspended() || !state_.settings.tiles_enabled) return;
        const bool all = model::BoardHasKind(state_.tiles, model::TileKind::DiskRing) ||
                         model::BoardHasKind(state_.tiles, model::TileKind::ThisPC) ||
                         overlays_.WidgetDetailShows(model::TileKind::DiskRing);
        if (all || model::BoardHasKind(state_.tiles, model::TileKind::System) ||
            overlays_.WidgetDetailShows(model::TileKind::System))
            drive_sampler_.Request(mount_.Hwnd(), kMsgDrivesReady, all);
    }

    void ApplyDriveSample(live::DriveSampler::Drives drives) {
        auto& previous = live_data_.drives;
        // A transient volume error must not turn a healthy disk into a 0 GB reading.
        // Removed drive letters are absent from the enumeration and fall out naturally.
        for (auto& d : drives) {
            if (d.total_bytes) continue;
            const auto old = std::find_if(previous.begin(), previous.end(),
                                          [&](const auto& v) { return v.root_path == d.root_path; });
            if (old != previous.end()) d = *old;
        }
        std::erase_if(drives, [](const auto& d) { return !d.total_bytes; });
        if (drives.empty()) return;
        auto& system = live_data_.system;
        bool system_changed = false;
        for (const auto& d : drives) {
            if (d.root_path != live::DriveSampler::SystemRoot()) continue;
            const int used = live::DiskUsedPercent(d.free_bytes, d.total_bytes);
            system_changed = system.disk_free != d.free_bytes || system.disk_used_pct != used;
            system.disk_free = d.free_bytes;
            system.disk_used_pct = used;
            break;
        }
        const bool changed = !std::equal(drives.begin(), drives.end(), previous.begin(), previous.end(),
            [](const auto& a, const auto& b) {
                return a.root_path == b.root_path && a.free_bytes == b.free_bytes && a.total_bytes == b.total_bytes;
            });
        if (!changed && !system_changed) return;
        previous = std::move(drives);
        for (const auto& t : state_.tiles) {
            const auto kind = model::ActiveTileView(t).kind;
            if ((changed && (kind == model::TileKind::DiskRing || kind == model::TileKind::ThisPC)) ||
                (system_changed && kind == model::TileKind::System))
                renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
        }
        if (changed) RefreshWidgetDetail(model::TileKind::DiskRing);
        if (system_changed) RefreshWidgetDetail(model::TileKind::System);
    }

    void SampleSystemMetrics() {
        const auto s = system_sampler_.Sample(false);
        auto& v = live_data_.system;
        v.valid = s.valid;
        v.cpu_pct = s.cpu_pct;
        v.cpu_pct_exact = s.cpu_pct_exact;
        v.physical_cores = s.physical_cores;
        v.logical_cores = s.logical_cores;
        v.mem_used = s.mem_used;
        v.mem_total = s.mem_total;
        v.mem_pct_exact = s.mem_pct_exact;
        v.has_vram = s.has_vram;
        v.vram_pct = s.vram_pct;
        v.vram_used_gb = s.vram_used_gb;
        v.vram_total_gb = s.vram_total_gb;
        v.gpu_name = s.gpu_name;
        v.net_down_bps = s.net_down_bps;
        v.net_up_bps = s.net_up_bps;
        v.cpu_history = s.cpu_history;
        v.mem_history = s.mem_history;
        v.net_history = s.net_history;
        for (const auto& t : state_.tiles)
            if (model::ActiveTileView(t).kind == model::TileKind::System)
                renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
        RefreshWidgetDetail(model::TileKind::System);
    }
    // The detail card's data for a widget kind, from what the tiles show.
    overlays::WidgetDetailData MakeWidgetDetail(model::TileKind kind) const {
        overlays::WidgetDetailData d;
        d.kind = kind;
        // Match DrawWidgetDetail: a battery refresh must not copy the calendar or disk inventory.
        using Kind = model::TileKind;
        if (kind == Kind::Weather || kind == Kind::Clock) {
            d.weather = live_data_.weather;
            d.weather_city = state_.settings.weather_city;
        }
        if (kind == Kind::System || kind == Kind::DiskRing) d.system = live_data_.system;
        if (kind == Kind::Battery) d.battery = live_data_.battery;
        if (kind == Kind::Calendar) d.todos = state_.todos;
        if (kind == Kind::DiskRing) d.drives = live_data_.drives;
        if (kind == Kind::Clock || kind == Kind::Countdown) {
            for (const auto& t : state_.tiles) {
                if (t.id != detail_tile_id_) continue;
                const auto tv = model::ActiveTileView(t);
                d.analog_clock = tv.analog_clock;
                d.countdown_title = tv.title;
                d.countdown_date = tv.countdown_date;
                break;
            }
        }
        return d;
    }
    void RefreshWidgetDetail(model::TileKind kind) {
        if (overlays_.WidgetDetailShows(kind)) overlays_.UpdateWidgetDetail(MakeWidgetDetail(kind));
    }
    void OpenWidgetDetailForTile(const model::DesktopTile& tile, model::TileKind kind, const model::RectI& tr) {
        POINT tl{tr.x, tr.y};
        POINT br{tr.right(), tr.bottom()};
        mount_.ClientToScreenDip(&tl);
        mount_.ClientToScreenDip(&br);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        // Paint the last snapshot first. The heartbeat already refreshes open details;
        // never enumerate Bluetooth devices or sample GPU counters in button-up.
        detail_tile_id_ = tile.id;
        overlays_.OpenWidgetDetail(RECT{tl.x, tl.y, br.x, br.y}, tile.id, MakeWidgetDetail(kind));
        SyncOverlayInteractionFlags();
        if (kind == model::TileKind::System || kind == model::TileKind::DiskRing) RequestDriveSample();
    }

    void SetTileEditMode(bool on) {
        if (interaction_.tile_edit_mode == on) return;
        interaction_.tile_edit_mode = on;
        interaction_.edit_phase = 0.0f;
        interaction_.hovered_tile_header_btn = 0;
        if (on) {
            SetTimer(mount_.Hwnd(), kTimerEditJiggle, 33, nullptr);
        } else {
            KillTimer(mount_.Hwnd(), kTimerEditJiggle);
            if (overlays_.ActiveKind() == overlays::OverlayKind::WidgetGalleryDrawer) {
                overlays_.Dismiss();
                SyncOverlayInteractionFlags();
            }
        }
        renderer_.InvalidateAll();
    }
    // The shortcuts the 应用 tile shows, in its order (by name, as the renderer draws them).
    std::vector<size_t> AppsInTile() const {
        std::vector<size_t> idx;
        for (size_t i = 0; i < state_.items.size(); ++i) if (state_.items[i].in_apps_tile) idx.push_back(i);
        std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return state_.items[a].name < state_.items[b].name; });
        return idx;
    }
    // Press feel: in over ~90 ms (ease-out), back over ~280 ms with a small spring overshoot.
    void AnimateTilePress(const std::string& id, bool down) {
        if (id.empty() || (!down && interaction_.pressed_tile_id != id)) return;
        if (down) interaction_.pressed_tile_id = id;
        press_from_ = interaction_.tile_press;
        press_to_ = down ? 1.0f : 0.0f;
        press_start_ms_ = GetTickCount64();
        if (down && press_from_ < 0.35f) {
            interaction_.tile_press = press_from_ = 0.35f;
            StepTilePress();
        }
        SetTimer(mount_.Hwnd(), kTimerTilePress, 15, nullptr);
    }
    void ReleaseTilePress() {
        if (!interaction_.pressed_tile_id.empty()) AnimateTilePress(interaction_.pressed_tile_id, false);
        if (interaction_.pressed_app_index >= 0) {
            interaction_.pressed_app_index = -1;
            InvalidateDockTile(pressed_app_tile_id_);
            pressed_app_tile_id_.clear();
        }
    }
    void StepTilePress() {
        const bool down = press_to_ > 0.5f;
        const float duration = down ? 90.0f : 280.0f;
        const float t = std::clamp(static_cast<float>(GetTickCount64() - press_start_ms_) / duration, 0.0f, 1.0f);
        float eased;
        if (down) {
            eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
        } else {
            constexpr float c1 = 1.70158f, c3 = c1 + 1.0f;  // ease-out-back
            eased = 1.0f + c3 * std::pow(t - 1.0f, 3.0f) + c1 * std::pow(t - 1.0f, 2.0f);
        }
        interaction_.tile_press = press_from_ + (press_to_ - press_from_) * eased;
        for (const auto& tile : state_.tiles) {
            if (tile.id != interaction_.pressed_tile_id) continue;
            const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, tile);
            renderer_.InvalidateRect(model::RectI{tr.x - 12, tr.y - 12, tr.w + 24, tr.h + 24});
        }
        if (t >= 1.0f) {
            KillTimer(mount_.Hwnd(), kTimerTilePress);
            interaction_.tile_press = press_to_;
            if (!down) interaction_.pressed_tile_id.clear();
        }
    }
    // The first live 照片 tile (they share one slideshow), stacked ones included when showing.
    const model::DesktopTile* PhotoTile() const {
        for (const auto& t : state_.tiles)
            if (model::ActiveTileView(t).kind == model::TileKind::Photos && t.live_content) return &t;
        return nullptr;
    }
    // Opens a file or app via Explorer's desktop shell (so launched apps never inherit Pulse's job object),
    // on a worker thread so slow start-up never freezes the desktop. Falls back to ShellExecuteExW.
    static void LaunchAsync(const std::wstring& target) {
        LaunchDetached(target);
    }
    // 在文件夹中显示: Pulse selects it when connected, otherwise Explorer.
    void RevealPath(const std::wstring& path) {
        if (pipe_.IsConnected()) {
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"reveal\",\"path\":" + ipc::JsonQuoteWide(path) + "}");
            return;
        }
        const std::wstring args = L"/select,\"" + path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    }
    // Windows' own confirmation, then the emptying, on a worker; the tile & Dock trash icon refresh when done.
    void EmptyRecycleBinAsync() {
        const HWND hwnd = mount_.Hwnd();
        auto trash_state = dock_trash_state_;
        std::thread([hwnd, trash_state] {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            SHEmptyRecycleBinW(nullptr, nullptr, 0);
            SHQUERYRBINFO q{sizeof(q)};
            const bool not_empty = SUCCEEDED(SHQueryRecycleBinW(nullptr, &q)) && q.i64NumItems > 0;
            if (trash_state) trash_state->cached.store(not_empty ? 1 : 0);
            if (SUCCEEDED(com)) CoUninitialize();
            if (hwnd && IsWindow(hwnd)) {
                PostMessageW(hwnd, kMsgFolderChanged, 0, 0);
                PostMessageW(hwnd, kMsgDockTrashReady, not_empty ? 1u : 0u, 0);
            }
        }).detach();
    }
    // One picture back or forward (back is always the previous in order).
    void StepPhoto(int dir, bool shuffle) {
        if (dir >= 0) { AdvancePhoto(shuffle); return; }
        const size_t n = live_data_.photo_paths.size() > 1 ? live_data_.photo_paths.size() : 3u;
        live_data_.prev_photo_index = live_data_.active_photo_index;
        live_data_.active_photo_index = (live_data_.active_photo_index + n - 1) % n;
        live_data_.photo_crossfade = 1.0f;
        for (const auto& t : state_.tiles)
            if (model::ActiveTileView(t).kind == model::TileKind::Photos)
                renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
    }
    // Next picture: in order, or a different random one.
    void AdvancePhoto(bool shuffle) {
        const size_t n = live_data_.photo_paths.size() > 1 ? live_data_.photo_paths.size() : 3u;
        live_data_.prev_photo_index = live_data_.active_photo_index;
        size_t next = (live_data_.active_photo_index + 1) % n;
        if (shuffle && n > 2) {
            photo_rng_ = photo_rng_ * 6364136223846793005ull + 1442695040888963407ull;
            next = (live_data_.active_photo_index + 1 + static_cast<size_t>((photo_rng_ >> 33) % (n - 1))) % n;
        }
        live_data_.active_photo_index = next;
        live_data_.photo_crossfade = 1.0f;
        for (const auto& t : state_.tiles)
            if (model::ActiveTileView(t).kind == model::TileKind::Photos)
                renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
    }
    // Keeps the slideshow timer at the photo tile's interval (none without a live photo tile or at 0).
    void EnsurePhotoTimer() {
        const model::DesktopTile* photo = PhotoTile();
        const UINT period = photo && photo->photo_interval_s > 0 ? static_cast<UINT>(photo->photo_interval_s) * 1000u : 0u;
        if (period == photo_timer_ms_) return;
        photo_timer_ms_ = period;
        if (period) SetTimer(mount_.Hwnd(), kTimerPhotos, period, nullptr);
        else KillTimer(mount_.Hwnd(), kTimerPhotos);
    }
    void ClearTileDrag(bool keep_ghost = false) {
        if (mount_.Hwnd()) KillTimer(mount_.Hwnd(), kTimerTileReorder);
        tile_drag_session_.Reset();
        dragging_tile_idx_.reset();
        drag_tile_undo_snapshot_ = {};
        interaction_.dragging_tile = false;
        interaction_.dragging_tile_id.clear();
        interaction_.stack_drop_target_tile_id.clear();
        interaction_.drag_tile_merge_armed = false;
        if (!keep_ghost) {
            tile_ghost_.Hide();
            interaction_.drag_tile_preview_rect = {};
            interaction_.drag_tile_valid = false;
        }
    }

    void CancelTileDrag(bool recompute = true) {
        if (!tile_drag_session_.Active()) return;
        tile_drag_session_.Cancel(state_.tiles);
        ClearTileDrag(false);
        if (mount_.Hwnd() && GetCapture() == mount_.Hwnd()) {
            releasing_capture_ = true;
            ReleaseCapture();
            releasing_capture_ = false;
        }
        if (recompute) RecomputeLayout();
        renderer_.InvalidateAll();
    }

    void UpdateTileDrag(int x, int y) {
        if (!tile_drag_session_.Active() || !dragging_tile_idx_) return;
        const auto before = CaptureDragDamage();
        drag_tile_cursor_ = {x, y};
        if (tile_drag_session_.Update({x - drag_offset_.x, y - drag_offset_.y},
                                     drag_tile_cursor_, GetTickCount64())) {
            state_.tiles = tile_drag_session_.Preview();
            const bool merge_armed = !tile_drag_session_.StackTarget().empty();
            interaction_.stack_drop_target_tile_id = tile_drag_session_.StackTarget();
            interaction_.drag_tile_valid = tile_drag_session_.Valid();
            interaction_.drag_tile_merge_armed = merge_armed;

            const model::RectI target_rc = tile_drag_session_.Target();
            if (!tile_ghost_.visible && !target_rc.empty()) {
                const D2D1_RECT_F trf = D2D1::RectF(static_cast<float>(target_rc.x), static_cast<float>(target_rc.y),
                                                    static_cast<float>(target_rc.right()), static_cast<float>(target_rc.bottom()));
                tile_ghost_.StartAt(target_rc, render::TileCornerRadiusDip(state_.tiles[*dragging_tile_idx_], trf));
                tile_ghost_.valid = tile_drag_session_.Valid();
                tile_ghost_.merge_armed = merge_armed;
            } else {
                tile_ghost_.SetTarget(target_rc, tile_drag_session_.Valid(), merge_armed);
            }
            if (!mount_.Hwnd() && tile_ghost_.visible) {
                tile_ghost_.current_x = static_cast<double>(tile_ghost_.target.x);
                tile_ghost_.current_y = static_cast<double>(tile_ghost_.target.y);
            }
            interaction_.drag_tile_preview_rect = tile_ghost_.CurrentRect();
            InvalidateDragDamage(before);
            StartAnimClock();
        }
        if (mount_.Hwnd()) {
            if (tile_drag_session_.NeedsDwellTimer()) SetTimer(mount_.Hwnd(), kTimerTileReorder, 50, nullptr);
            else KillTimer(mount_.Hwnd(), kTimerTileReorder);
        }
    }

    void FinishTileDrag(int x, int y) {
        UpdateTileDrag(x, y);
        if (!tile_drag_session_.Active() || !dragging_tile_idx_) return;
        const model::PointI release_pos{tile_drag_session_.ProposalRect().x, tile_drag_session_.ProposalRect().y};
        const std::string moving_id = tile_drag_session_.Original()[*dragging_tile_idx_].id;
        if (!tile_drag_session_.Valid()) { CancelTileDrag(); return; }
        const auto stack_on = tile_drag_session_.StackTarget();
        const bool changed = tile_drag_session_.PlacementChanged();
        auto before = std::move(drag_tile_undo_snapshot_);
        if (!stack_on.empty()) {
            auto stacked = tile_drag_session_.Original();
            if (!model::StackTiles(stacked, moving_id, stack_on)) { CancelTileDrag(); return; }
            state_.tiles = std::move(stacked);
            ClearTileDrag(false);
        } else {
            if (!tile_drag_session_.Commit(state_.tiles)) {
                CancelTileDrag();
                return;
            }
            ClearTileDrag(true);
        }
        if (changed || !stack_on.empty()) {
            undo_.Push(before, stack_on.empty() ? L"移动磁贴" : L"叠放");
            last_undo_is_ai_archive_ = false;
            RecomputeLayout();
            SaveModel();
            if (!stack_on.empty()) ShowUndoToast(L"已叠放 · 滚动滚轮切换");
        }
        // Reference-aligned SwiftUI spring snap-back from drop position to final snapped cell.
        if (stack_on.empty()) {
            model::RectI committed_rc{};
            for (const auto& t : state_.tiles) {
                if (t.id == moving_id) {
                    committed_rc = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    break;
                }
            }
            if (!committed_rc.empty() && release_pos != model::PointI{committed_rc.x, committed_rc.y}) {
                const double anim_now = NowAnimMs();
                tile_springs_.AddOrReplace(moving_id, release_pos, {committed_rc.x, committed_rc.y}, anim_now);
                interaction_.tile_anim_positions[moving_id] = release_pos;
                tile_ghost_.SetTarget(committed_rc, true, false);
                interaction_.drag_tile_preview_rect = tile_ghost_.CurrentRect();
                interaction_.drag_tile_valid = true;
                interaction_.drag_tile_merge_armed = false;
                StartAnimClock();
            } else {
                tile_ghost_.Hide();
                interaction_.drag_tile_preview_rect = {};
                interaction_.drag_tile_valid = false;
                interaction_.drag_tile_merge_armed = false;
            }
        }
        renderer_.InvalidateAll();
    }

    // Index into AppsInTile() under (x, y) for an 应用坞 Dock tile drawn at tr, or -1 (mirrors DrawLiveTile).
    int AppCellAt(const model::DesktopTile& t, const model::RectI& tr, int x, int y) const {
        const auto view = model::ActiveTileView(t);
        if (view.kind != model::TileKind::Apps || t.size.cols < 2) return -1;
        const size_t n = AppsInTile().size();
        const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                           static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
        return render::HitTestDockTileApp(t, rf, n, MakeDockLayoutInput(t.id, NowAnimMs()),
                                          static_cast<float>(x), static_cast<float>(y));
    }
    // 待办: the to-do (index into state_.todos) under (x, y), laid out as the face draws it (open first,
    // done below; two columns from 4 wide), or -1. Mirrors DesktopRenderer::TodoRowRect.
    int TodoRowAt(const model::DesktopTile& t, const model::RectI& tr, int x, int y) const {
        const auto view = model::ActiveTileView(t);
        if (view.kind != model::TileKind::Todo || t.size.cols < 2 || t.size.rows < 2) return -1;
        const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                           static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
        const auto order = render::DesktopRenderer::TodoDisplayOrder(state_.todos);
        const size_t shown = std::min(order.size(), render::DesktopRenderer::TodoRowCapacity(t, rf));
        for (size_t row = 0; row < shown; ++row) {
            const D2D1_RECT_F r = render::DesktopRenderer::TodoRowRect(t, rf, row);
            if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return static_cast<int>(order[row]);
        }
        return -1;
    }
    // The row a to-do is shown on (for its × button), or -1.
    int TodoDisplayRow(int todo) const {
        const auto order = render::DesktopRenderer::TodoDisplayOrder(state_.todos);
        for (size_t row = 0; row < order.size(); ++row)
            if (static_cast<int>(order[row]) == todo) return static_cast<int>(row);
        return -1;
    }
    bool IsTodoAddButtonAt(const model::DesktopTile& t, const model::RectI& tr, int x, int y) const {
        const auto view = model::ActiveTileView(t);
        if (view.kind != model::TileKind::Todo || t.size.cols < 2 || t.size.rows < 2) return false;
        const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                           static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
        const size_t shown = std::min(state_.todos.size(), render::DesktopRenderer::TodoRowCapacity(t, rf));
        const D2D1_RECT_F r = render::DesktopRenderer::TodoAddRect(t, rf, shown);
        return r.bottom > r.top && x >= r.left && x < r.right && y >= r.top && y < r.bottom;
    }
    int ListTileRowAt(const model::DesktopTile& t, const model::RectI& tr, int x, int y,
                      std::wstring* out_path = nullptr, bool* out_is_folder = nullptr, bool* out_action = nullptr) const {
        const auto view = model::ActiveTileView(t);
        if (out_action) *out_action = false;
        if (view.kind == model::TileKind::Downloads || view.kind == model::TileKind::Recent) {
            if (t.size.cols < 2 || !t.live_content) return -1;
            const auto& rows = (view.kind == model::TileKind::Downloads) ? live_data_.download_items : live_data_.recent_items;
            const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                               static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
            const float fx = static_cast<float>(x), fy = static_cast<float>(y);
            for (size_t i = 0; i < rows.size(); ++i) {
                const D2D1_RECT_F row = render::DesktopRenderer::ListRowRect(view.kind, rf, i, t.look.show_title);
                if (row.bottom <= row.top) break;
                if (fx < row.left || fx >= row.right || fy < row.top || fy >= row.bottom) continue;
                if (out_path) *out_path = rows[i].path;
                if (out_is_folder) *out_is_folder = rows[i].is_folder;
                if (out_action) {
                    const D2D1_RECT_F b = render::DesktopRenderer::ListRowActionRect(row);
                    *out_action = fx >= b.left && fx < b.right && fy >= b.top && fy < b.bottom;
                }
                return static_cast<int>(i);
            }
            return -1;
        }
        if (view.kind == model::TileKind::PinnedFolder) {
            if (t.size.cols < 2 || t.size.rows < 2 || !t.live_content) return -1;
            auto it = live_data_.pinned_folder_items.find(view.target_path);
            if (it == live_data_.pinned_folder_items.end() || it->second.empty()) return -1;
            if (x < tr.x + 10 || x > tr.right() - 10) return -1;
            const int top = tr.y + (t.look.show_title ? 46 : 12);
            if (y < top) return -1;
            const int idx = (y - top) / 29;
            if (idx >= 0 && static_cast<size_t>(idx) < it->second.size() && top + idx * 29 + 26 <= tr.bottom() - 8) {
                if (out_path) *out_path = it->second[static_cast<size_t>(idx)].path;
                if (out_is_folder) *out_is_folder = it->second[static_cast<size_t>(idx)].is_folder;
                return idx;
            }
            return -1;
        }
        if (view.kind == model::TileKind::StagingTray) {
            if (live_data_.tray_entries.empty()) return -1;
            // The chips the renderer draws (TrayChipRect), minus the "+N" cell when they do not all fit.
            const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                               static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
            const size_t room = render::DesktopRenderer::TrayChipCapacity(t, rf);
            const size_t shown = live_data_.tray_entries.size() > room ? (room > 0 ? room - 1 : 0) : live_data_.tray_entries.size();
            for (size_t i = 0; i < shown; ++i) {
                const D2D1_RECT_F c = render::DesktopRenderer::TrayChipRect(t, rf, i);
                if (static_cast<float>(x) >= c.left && static_cast<float>(x) < c.right &&
                    static_cast<float>(y) >= c.top && static_cast<float>(y) < c.bottom) {
                    if (out_path) *out_path = live_data_.tray_entries[i].path;
                    if (out_is_folder) *out_is_folder = live_data_.tray_entries[i].is_folder;
                    return static_cast<int>(i);
                }
            }
        }
        return -1;
    }
    void CycleTileSize(size_t i) {
        if (i >= state_.tiles.size()) return;
        const auto sizes = model::AllowedTileSizesFor(model::ActiveTileView(state_.tiles[i]).kind);
        if (sizes.size() < 2) return;
        auto cur = std::find(sizes.begin(), sizes.end(), state_.tiles[i].size);
        size_t at = cur == sizes.end() ? 0 : static_cast<size_t>(cur - sizes.begin());
        const auto next_sz = sizes[(at + 1) % sizes.size()];
        const bool any_free = std::any_of(state_.tiles.begin(), state_.tiles.end(),
                                          [](const model::DesktopTile& t) { return t.free_placed; });
        if (!any_free) {
            for (size_t step = 1; step < sizes.size(); ++step) {
                const auto s = sizes[(at + step) % sizes.size()];
                auto res = model::PreviewTilePlacement(state_.tiles, state_.tiles[i].id,
                                                       std::min(state_.tiles[i].col, model::kTileCols - s.cols),
                                                       std::min(state_.tiles[i].row, model::kTileRows - s.rows), s);
                if (res.valid) {
                    PushUndo(L"调整磁贴大小");
                    state_.tiles = std::move(res.updated_tiles);
                    RecomputeLayout();
                    SaveModel();
                    renderer_.InvalidateAll();
                    return;
                }
            }
        }
        PushUndo(L"调整磁贴大小");
        model::ResizeTileFreeInteractive(
            state_.tiles, i,
            model::DefaultTileSpanPx(next_sz.cols), model::DefaultTileSpanPx(next_sz.rows),
            PrimaryWorkAreaClient(), tile_board_rect_, CurrentGroupFrames());
        model::CommitTileRestOrigins(state_.tiles);
        RecomputeLayout();
        SaveModel();
        renderer_.InvalidateAll();
    }
    void RotateStacks() {
        if (interaction_.tile_edit_mode || !state_.settings.widgets.stack_rotate) return;
        for (auto& t : state_.tiles) {
            if (t.stack.size() < 2 || !t.smart_rotate || interaction_.hovered_tile_id == t.id) continue;
            t.stack_index = (t.stack_index + 1) % static_cast<int>(t.stack.size());
            renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
        }
    }
    void OpenTileTextEditor(const model::DesktopTile& t, const std::string& token, const std::wstring& text) {
        const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
        POINT tl{tr.x, tr.y}, br{tr.right(), tr.bottom()};
        mount_.ClientToScreenDip(&tl);
        mount_.ClientToScreenDip(&br);
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenStickyNotePopover(RECT{tl.x, tl.y, br.x, br.y}, token, text);
        SyncOverlayInteractionFlags();
    }
    std::wstring PickImageFile() {
        std::wstring out;
        Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
        static const COMDLG_FILTERSPEC kTypes[] = {{L"图片", L"*.jpg;*.jpeg;*.png;*.webp;*.bmp"}};
        dlg->SetFileTypes(1, kTypes);
        dlg->SetTitle(L"选择磁贴的背景图片");
        Microsoft::WRL::ComPtr<IShellItem> pics;
        if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_Pictures, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&pics)))) dlg->SetFolder(pics.Get());
        if (FAILED(dlg->Show(mount_.Hwnd()))) return out;
        Microsoft::WRL::ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
            out = path;
            CoTaskMemFree(path);
        }
        return out;
    }

    void ActivateTileClick(size_t idx, const model::RectI& tr) {
        if (idx >= state_.tiles.size()) return;
        auto& t_in = state_.tiles[idx];
        const model::DesktopTile t = model::ActiveTileView(t_in);
        switch (t.kind) {
        case model::TileKind::Apps:
            OpenPathInPulseOrShell(mount::ResolveKnownFolder(FOLDERID_Desktop), &tr);
            return;
        case model::TileKind::Weather:
            if (state_.settings.weather_city.empty()) {
                OpenTileTextEditor(t_in, "@weather_city", L"北京");
            } else {
                // The forecast card; a stale forecast refreshes behind it.
                RequestWeather(false);
                OpenWidgetDetailForTile(t_in, t.kind, tr);
            }
            return;
        case model::TileKind::System:
        case model::TileKind::Calendar:
        case model::TileKind::Clock:
        case model::TileKind::DiskRing:
        case model::TileKind::Countdown:
        case model::TileKind::Battery:
            OpenWidgetDetailForTile(t_in, t.kind, tr);
            return;
        case model::TileKind::Pomodoro:
            live_data_.pomodoro.Toggle();
            renderer_.InvalidateRect(tr);
            return;
        case model::TileKind::MediaPlayer:
        case model::TileKind::Todo:
            return;
        default:
            break;
        }
        switch (t.kind) {
        case model::TileKind::StagingTray: {
            POINT tl{tr.x, tr.y};
            POINT br{tr.right(), tr.bottom()};
            mount_.ClientToScreenDip(&tl);
            mount_.ClientToScreenDip(&br);
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.OpenStagingTrayPopover(RECT{tl.x, tl.y, br.x, br.y},
                                             live_data_.tray_entries, live_data_.tray_total_bytes);
            SyncOverlayInteractionFlags();
            break;
        }
        case model::TileKind::StickyNote:
            OpenStickyNotePopoverForTile(t, tr);
            break;
        case model::TileKind::Clock:
            if (t_in.stack.empty()) t_in.analog_clock = !t_in.analog_clock;
            else if (t_in.stack_index >= 0 && t_in.stack_index < static_cast<int>(t_in.stack.size()))
                t_in.stack[static_cast<size_t>(t_in.stack_index)].analog_clock = !t_in.stack[static_cast<size_t>(t_in.stack_index)].analog_clock;
            SaveModel();
            renderer_.InvalidateRect(tr);
            break;
        case model::TileKind::Downloads:
            OpenPathInPulseOrShell(mount::ResolveKnownFolder(FOLDERID_Downloads), &tr);
            break;
        case model::TileKind::Recent:
            OpenPathInPulseOrShell(mount::ResolveKnownFolder(FOLDERID_Recent), &tr);
            break;
        case model::TileKind::Photos:
            OpenPathInPulseOrShell(t.target_path.empty()
                                       ? mount::ResolveKnownFolder(FOLDERID_Pictures)
                                       : t.target_path, &tr);
            break;
        case model::TileKind::RecycleBin:
            LaunchAsync(L"shell:RecycleBinFolder");
            break;
        case model::TileKind::ThisPC:
            OpenPathInPulseOrShell(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", &tr);
            break;
        case model::TileKind::DiskRing:
            OpenPathInPulseOrShell(t.target_path.empty() ? L"C:\\" : t.target_path, &tr);
            break;
        case model::TileKind::PulseLauncher:
            OpenPathInPulseOrShell(mount::ResolveKnownFolder(FOLDERID_Desktop), &tr);
            break;
        case model::TileKind::PinnedFolder:
        case model::TileKind::PinnedItem:
            OpenPathInPulseOrShell(t.target_path, &tr);
            break;
        }
    }

    void OpenSearchOverlay(const std::wstring& initial_query) {
        // With Pulse running, desktop search is Pulse's quick search. Keys typed before its window takes
        // focus land here and are re-sent with everything typed so far.
        if (pipe_.IsConnected()) {
            const uint64_t now = GetTickCount64();
            if (initial_query.empty() || now - quick_search_tick_ > 1500) quick_search_seed_.clear();
            quick_search_seed_ += initial_query;
            quick_search_tick_ = now;
            if (parent_pid_ != 0) AllowSetForegroundWindow(parent_pid_);
            pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_,
                       "{\"mode\":\"quick_search\",\"query\":" + ipc::JsonQuoteWide(quick_search_seed_) + "}");
            return;
        }
        interaction_.search_highlight_query = initial_query;
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenSearchPopup(PrimaryWorkAreaScreen(), initial_query, BuildLocalSearchHits(initial_query));
        SyncOverlayInteractionFlags();
        if (!initial_query.empty()) {
            pipe_.Send(ipc::MessageType::SearchQueryReq, ++next_req_id_,
                       "{\"query\":" + ipc::JsonQuoteWide(initial_query) + "}");
        }
        renderer_.InvalidateAll();
    }

    void OpenHealthCheckDrawer() {
        installed_apps_cache_ = model::QueryInstalledAppsFromRegistry();
        RefreshHealthStats();
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenHealthDrawer(PrimaryWorkAreaScreen(), cached_health_report_, state_.items.size());
        RecomputeLayout();
        renderer_.InvalidateAll();
    }

    void OpenBeautifyOverlay() {
        video_ctrl_.SetIconTakeoverActive(mount_.NativeIconsHidden());
        video_ctrl_.SetGlassConsumers(renderer_.HasLiveGlassConsumers(), true);
        overlays_.SetLiveWallpaperSource(&renderer_.LiveWallpaper(), renderer_.D2dDevice());
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.SetBeautifyVideoState(video_ctrl_.BuildUiState(), false);
        overlays_.OpenBeautifyDrawer(PrimaryWorkAreaScreen(), state_.settings, ActiveWidgetKinds());
        RecomputeLayout();
        renderer_.InvalidateAll();
    }

    bool AiOrganizerEnabled() {
        if (!assistant_availability_) assistant_availability_.emplace(parent_proc_);
        return assistant_availability_->Enabled();
    }

    bool RequireAiOrganizerEnabled() {
        if (AiOrganizerEnabled()) return true;
        if (active_ai_session_ || overlays_.IsAiOrganizeUiOpen()) {
            ++ai_req_seq_;
            if (active_ai_session_) {
                active_ai_session_->Cancel();
                active_ai_session_.reset();
            }
            if (overlays_.IsAiOrganizeUiOpen()) overlays_.Dismiss();
        }
        return false;
    }

    void OpenAiOrganizeDrawer(std::string scope_group_id = {}) {
        if (!RequireAiOrganizerEnabled()) return;
        if (active_ai_session_) {
            active_ai_session_->Cancel();
            active_ai_session_.reset();
        }
        ++ai_req_seq_;
        RefreshDesktopItems();

        ai_view_state_.connection = ai::ProbePulseAiAssistantConnection();
        ai_view_state_.scope_group_id = std::move(scope_group_id);
        ai_view_state_.scope_group_title.clear();
        ai_view_state_.error_banner.clear();
        for (const auto& g : state_.groups) {
            if (g.id == ai_view_state_.scope_group_id) {
                ai_view_state_.scope_group_title = g.title;
                break;
            }
        }
        if (!ai_view_state_.scope_group_id.empty()) {
            ai_view_state_.strategy = ai::AiOrganizeStrategy::ByProjectTopic;
        }

        if (!ai_view_state_.connection.configured) {
            ai_view_state_.phase = overlays::AiDrawerPhase::UnconfiguredGuide;
            ai_view_state_.plan = {};
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.OpenAiOrganizeDrawer(PrimaryWorkAreaScreen(), ai_view_state_);
            RecomputeLayout();
            renderer_.InvalidateAll();
            return;
        }

        ai_view_state_.phase = overlays::AiDrawerPhase::Loading;
        ai_view_state_.plan = {};
        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
        overlays_.OpenAiOrganizeDrawer(PrimaryWorkAreaScreen(), ai_view_state_);
        RecomputeLayout();
        renderer_.InvalidateAll();
        StartAiPlanRequest(ai_view_state_.strategy, ai_view_state_.custom_instruction, false);
    }

    void StartAiPlanRequest(ai::AiOrganizeStrategy strategy,
                            const std::wstring& custom_instruction,
                            bool force_local) {
        if (!RequireAiOrganizerEnabled()) return;
        if (active_ai_session_) {
            active_ai_session_->Cancel();
            active_ai_session_.reset();
        }
        const uint64_t seq = ++ai_req_seq_;
        ai_view_state_.connection = ai::ProbePulseAiAssistantConnection();
        ai_view_state_.strategy = strategy;
        ai_view_state_.custom_instruction = custom_instruction;
        ai_view_state_.error_banner.clear();
        ai_view_state_.phase = overlays::AiDrawerPhase::Loading;
        if (overlays_.ActiveKind() == overlays::OverlayKind::AiOrganizeDrawer) {
            overlays_.UpdateAiOrganizeDrawer(ai_view_state_);
        }

        ai::AiOrganizeSession::Request req{};
        req.desktop_dir = mount::ResolveKnownFolder(FOLDERID_Desktop);
        req.strategy = strategy;
        req.custom_instruction = custom_instruction;
        if (req.custom_instruction.empty() && !ai_view_state_.scope_group_title.empty()) {
            req.custom_instruction = L"聚焦归档「" + ai_view_state_.scope_group_title + L"」分组内的文件";
        }
        req.force_local_fallback = force_local;
        req.groups = state_.groups;
        req.now_unix_ms = NowUnixMs();

        if (ai_view_state_.scope_group_id.empty()) {
            req.items = state_.items;
        } else {
            std::optional<size_t> target_gi;
            for (size_t gi = 0; gi < state_.groups.size(); ++gi) {
                if (state_.groups[gi].id == ai_view_state_.scope_group_id) {
                    target_gi = gi;
                    break;
                }
            }
            for (const auto& it : state_.items) {
                if (target_gi && model::ClassifyItemToGroup(it, state_.groups, req.now_unix_ms) == *target_gi) {
                    req.items.push_back(it);
                }
            }
            if (req.items.empty()) {
                req.items = state_.items;
            }
        }

        const HWND target_hwnd = mount_.Hwnd();
        active_ai_session_ = ai::AiOrganizeSession::Start(
            std::move(req),
            [this, seq, target_hwnd](ai::AiOrganizeSession::Outcome outcome) {
                {
                    std::lock_guard<std::mutex> lk(ai_mutex_);
                    pending_ai_seq_ = seq;
                    pending_ai_outcome_ = std::move(outcome);
                }
                if (target_hwnd && IsWindow(target_hwnd)) {
                    PostMessageW(target_hwnd, kMsgAiPlanReady, 0, 0);
                }
            });
    }

    void OnAiPlanReady() {
        if (!RequireAiOrganizerEnabled()) return;
        uint64_t seq = 0;
        ai::AiOrganizeSession::Outcome outcome{};
        {
            std::lock_guard<std::mutex> lk(ai_mutex_);
            seq = pending_ai_seq_;
            outcome = std::move(pending_ai_outcome_);
        }
        if (seq == 0 || seq != ai_req_seq_ || outcome.cancelled) {
            return;
        }
        active_ai_session_.reset();

        if (outcome.ok) {
            ai_view_state_.plan = std::move(outcome.plan);
            if (!ai_view_state_.scope_group_id.empty() &&
                state_.items.size() > ai_view_state_.plan.desktop_before_count) {
                ai_view_state_.plan.desktop_before_count = state_.items.size();
            }
            ai_view_state_.error_banner.clear();
            ai_view_state_.phase = overlays::AiDrawerPhase::PlanReady;
        } else if (outcome.unconfigured) {
            ai_view_state_.connection = ai::ProbePulseAiAssistantConnection();
            ai_view_state_.error_banner = outcome.error_message;
            ai_view_state_.phase = overlays::AiDrawerPhase::UnconfiguredGuide;
        } else {
            std::vector<ai::DesktopAiCandidate> cands;
            std::vector<ai::ExistingDesktopFolder> existing_dirs;
            const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
            ai::CollectDesktopAiContext(desk, state_.items, state_.groups, NowUnixMs(), cands, existing_dirs);
            ai_view_state_.plan = ai::BuildSmartLocalOrganizePlan(
                desk, ai_view_state_.strategy, ai_view_state_.custom_instruction, cands, existing_dirs);
            ai_view_state_.error_banner = outcome.error_message.empty()
                                              ? L"AI 服务暂不可用，已切换为本地智能规则预览"
                                              : (outcome.error_message + L"（已展示本地智能预览）");
            ai_view_state_.phase = overlays::AiDrawerPhase::PlanReady;
        }

        if (overlays_.ActiveKind() == overlays::OverlayKind::AiOrganizeDrawer) {
            overlays_.UpdateAiOrganizeDrawer(ai_view_state_);
        }
    }

    void ExecuteAiArchiveAndRecordUndo(const ai::AiOrganizePlan& plan, bool pin_created_folders) {
        if (!RequireAiOrganizerEnabled()) return;
        model::DesktopModelState updated_model = state_;
        ai::AiArchiveExecutionResult res =
            ai::ExecuteAiArchivePlan(plan, state_, pin_created_folders, &updated_model);
        if (!res.ok) {
            ai_view_state_.error_banner =
                res.error_message.empty() ? L"归档执行失败，未改动桌面原文件" : res.error_message;
            ai_view_state_.phase = overlays::AiDrawerPhase::PlanReady;
            if (overlays_.ActiveKind() == overlays::OverlayKind::AiOrganizeDrawer) {
                overlays_.UpdateAiOrganizeDrawer(ai_view_state_);
            }
            return;
        }

        state_ = std::move(updated_model);
        last_ai_archive_undo_ = std::move(res.undo_tx);
        last_undo_is_ai_archive_ = !last_ai_archive_undo_.empty();
        pending_ai_archive_toast_count_ = res.moved_count;

        RefreshDesktopItems();
        RefreshLiveTileData();
        RefreshHealthStats();
        RecomputeLayout();
        SaveModel();
        renderer_.InvalidateAll();

        ai_view_state_.phase = overlays::AiDrawerPhase::Completed;
        ai_view_state_.completed_moved_count = res.moved_count;
        ai_view_state_.completed_folder_count = std::max(res.created_folder_count, plan.ActiveFolderCount());
        ai_view_state_.error_banner.clear();
        if (overlays_.ActiveKind() == overlays::OverlayKind::AiOrganizeDrawer) {
            overlays_.UpdateAiOrganizeDrawer(ai_view_state_);
        }
    }

    void ExecuteHealthRemediation(bool archive, const std::vector<std::wstring>& paths) {
        if (paths.empty()) return;
        PushUndo(L"桌面体检清理");
        if (archive) {
            const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
            const std::filesystem::path archive_dir = std::filesystem::path(desk) / L"桌面归档";
            std::error_code ec;
            std::filesystem::create_directories(archive_dir, ec);
            size_t moved = 0;
            for (const auto& p : paths) {
                std::filesystem::path sp(p);
                std::filesystem::path dp = archive_dir / sp.filename();
                if (MoveFileExW(p.c_str(), dp.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    ++moved;
                }
            }
            RefreshDesktopItems();
            RefreshHealthStats();
            RecomputeLayout();
            renderer_.InvalidateAll();
            ShowUndoToast(L"已归档 " + std::to_wstring(moved) + L" 个桌面项目至「桌面归档」");
        } else {
            RecyclePathsWithUndoToast(paths);
        }
    }

    void SendHoverPreview(const std::string& request) {
        if (request.empty()) return;
#ifdef PULSE_DESKTOP_PREVIEW_TEST
        test_hover_request_ = request;
#else
        pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_, request);
#endif
    }

    void CancelHoverPreview() { SendHoverPreview(hover_preview_.Cancel()); }

    void UpdateHoverPreviewAt(int x, int y) {
        if (state_.settings.icons_hidden || state_.settings.active_scene == model::DesktopScene::Present ||
            overlays_.IsOpen() || interaction_.tile_edit_mode || pending_item_drag_ ||
            pending_tile_idx_ || interaction_.marquee_active ||
            interaction_.dragging_items || interaction_.drop_hint_visible || group_drag_session_.Pending() ||
            dragging_tile_idx_ || resizing_tile_idx_ || resizing_group_idx_) {
            CancelHoverPreview();
            return;
        }
        std::wstring path;
        model::RectI rect{};
        bool tile_hit = false;
        if (state_.settings.tiles_enabled) {
            for (const auto& tile : state_.tiles) {
                const auto tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, tile);
                if (!tr.contains(x, y)) continue;
                tile_hit = true;
                rect = tr;
                bool folder = false;
                bool action = false;
                ListTileRowAt(tile, tr, x, y, &path, &folder, &action);
                if (action) path.clear(); // folders preview as Pulse's folder listing, like files
                const int app = AppCellAt(tile, tr, x, y);
                if (app >= 0) path = state_.items[AppsInTile()[static_cast<size_t>(app)]].path;
                break;
            }
        }
        if (!tile_hit) {
            if (const auto hit = HitTestItem(x, y, &rect)) path = state_.items[*hit].path;
        }
        const POINT tl = mount_.ClientDipToScreenPx({rect.x, rect.y});
        const POINT br = mount_.ClientDipToScreenPx({rect.right(), rect.bottom()});
        SendHoverPreview(hover_preview_.Update(path, tl.x, tl.y, br.x - tl.x, br.y - tl.y));
    }

    // Files and folders both open in Pulse's full preview; a folder shows as Pulse's folder listing.
    void OpenQuickLookForPath(const std::wstring& path) {
        RECT anchor{};
        const auto cell = FindItemCellRect(path);
        if (cell) {
            const auto tl = mount_.ClientDipToScreenPx({cell->x, cell->y});
            const auto br = mount_.ClientDipToScreenPx({cell->right(), cell->bottom()});
            anchor = {tl.x, tl.y, br.x, br.y};
        }
        const auto request = pulse::desktop::PulseFilePreviewRequest(path, cell ? &anchor : nullptr);
        if (request.empty()) return;
        CancelHoverPreview();
        interaction_.focused_path = path;
        SyncOverlayInteractionFlags();
#ifdef PULSE_DESKTOP_PREVIEW_TEST
        test_preview_request_ = request;
#else
        pipe_.Send(ipc::MessageType::OpenInPulseReq, ++next_req_id_, request);
#endif
    }

    void StartInlineRenameForPath(const std::wstring& path) {
        for (size_t i = 0; i < state_.items.size(); ++i) {
            if (_wcsicmp(state_.items[i].path.c_str(), path.c_str()) != 0) continue;
            const auto cell_opt = FindItemCellRect(path);
            const model::RectI cell = cell_opt.value_or(
                model::RectI{state_.items[i].loose_pos.x, state_.items[i].loose_pos.y,
                             model::kLooseCellW, model::kLooseCellH});
            const model::RectI label_rc{cell.x + 2, cell.bottom() - 32, cell.w - 4, 26};

            int stem_len = -1;
            if (!state_.items[i].is_folder) {
                const auto dot = state_.items[i].name.rfind(L'.');
                if (dot != std::wstring::npos && dot > 0) {
                    stem_len = static_cast<int>(dot);
                }
            }

            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.BeginInlineRename(
                mount_.Hwnd(), label_rc, state_.items[i].name, false,
                [this, old_path = path](const std::wstring& new_name) {
                    if (new_name.empty()) return;
                    std::filesystem::path sp(old_path);
                    std::filesystem::path dp = sp.parent_path() / new_name;
                    if (_wcsicmp(old_path.c_str(), dp.c_str()) != 0 &&
                        MoveFileExW(old_path.c_str(), dp.c_str(), 0)) {
                        RefreshDesktopItems();
                        RecomputeLayout();
                        renderer_.InvalidateAll();
                    }
                },
                stem_len);
            break;
        }
    }

    void SyncSettingsToPlugin() {
        SyncQuickHotkey();
        char buf[1024]{};
        std::snprintf(
            buf, sizeof(buf),
            "{\"enabled\":true,\"material\":%u,"
            "\"glass_preset\":%u,\"glass_thickness\":%u,\"glass_ior\":%u,"
            "\"glass_disp_gain\":%u,\"glass_glare\":%u,\"glass_angle\":%d,\"glass_frost\":%u,"
            "\"glass_disp\":%u,\"glass_rate\":%u,"
            "\"scene\":%u,\"label_style\":%u,"
            "\"icon_size\":%u,\"wallpaper_preset\":%u,"
            "\"opacity\":%u,\"auto_accent\":%s,\"accent\":%u,"
            "\"live_tiles\":%s,\"sync_tray\":%s,\"type_search\":%s,"
            "\"dbl_hide\":%s,\"icons_hidden\":%s,\"auto_sleep\":%s}",
            static_cast<unsigned>(state_.settings.default_material),
            static_cast<unsigned>(std::min<uint8_t>(static_cast<uint8_t>(state_.settings.glass_preset), 5)),
            static_cast<unsigned>(std::clamp<uint8_t>(state_.settings.glass_thickness, 1, 80)),
            static_cast<unsigned>(std::clamp<uint16_t>(state_.settings.glass_ior_x100, 100, 400)),
            static_cast<unsigned>(std::min<uint8_t>(state_.settings.glass_dispersion, 50)),
            static_cast<unsigned>(std::min<uint8_t>(state_.settings.glass_glare, 120)),
            static_cast<int>(std::clamp<int16_t>(state_.settings.glass_glare_angle, -180, 180)),
            static_cast<unsigned>(std::min<uint8_t>(state_.settings.glass_frost, 100)),
            static_cast<unsigned>(model::MapGlassGainToLegacyTier(state_.settings.glass_dispersion)),
            static_cast<unsigned>(state_.settings.glass_live_rate),
            static_cast<unsigned>(state_.settings.active_scene),
            static_cast<unsigned>(state_.settings.label_style),
            static_cast<unsigned>(state_.settings.icon_size),
            static_cast<unsigned>(state_.settings.wallpaper_preset),
            static_cast<unsigned>(state_.settings.card_opacity_percent),
            state_.settings.auto_wallpaper_accent ? "true" : "false",
            state_.settings.accent_argb,
            state_.settings.live_tiles_enabled ? "true" : "false",
            state_.settings.sync_staging_tray ? "true" : "false",
            state_.settings.type_to_search ? "true" : "false",
            state_.settings.double_click_hide_icons ? "true" : "false",
            state_.settings.icons_hidden ? "true" : "false",
            state_.settings.pause_on_fullscreen_or_battery ? "true" : "false");
        std::string synced = buf;
        synced.pop_back();
        // 整理 and 小组件 change on the desktop too (查看 menu, dock, shortcuts): the settings page follows.
        synced += std::string(",\"organize\":") + (state_.settings.organize_enabled ? "true" : "false") +
                  ",\"tiles\":" + (state_.settings.tiles_enabled ? "true" : "false");
        synced += GlassOpticalJson(state_.settings.glass_options);
        synced += ",\"glass_reference\":" + std::string(state_.settings.glass_reference ? "true" : "false") +
            ",\"glass_blur_radius\":" + std::to_string(state_.settings.glass_blur_radius) +
            ",\"glass_blur_edge\":" + (state_.settings.glass_blur_edge ? "true" : "false") +
            ",\"weather_city\":" + ipc::JsonQuoteWide(state_.settings.weather_city) +
            ",\"widgets\":" + ipc::JsonQuoteWide(EncodeWidgetPrefs(state_.settings.widgets)) +
            ",\"dock\":" + ipc::JsonQuoteWide(EncodeDockPrefs(CurrentDockPrefs())) +
            ",\"wallpaper_kind\":" + std::to_string(video_ctrl_.IsVideoActive() ? 1 : 0) +
            ",\"video_fill\":" + std::to_string(static_cast<unsigned>(video_ctrl_.PersistedState().fill_mode)) +
            ",\"video_name\":" + ipc::JsonQuote(video_ctrl_.DisplayNameUtf8()) +
            ",\"video_status\":" + ipc::JsonQuote(video_ctrl_.StatusSummaryUtf8()) + "}";
        pipe_.Send(ipc::MessageType::SettingsSync, ++next_req_id_, synced);
    }

    // -----------------------------------------------------------------------
    // IPC Drain on Main UI Thread
    // -----------------------------------------------------------------------
    void DrainIpcInbox() {
        std::deque<ipc::Frame> batch;
        {
            std::lock_guard<std::mutex> lk(ipc_mutex_);
            batch.swap(ipc_inbox_);
        }

        for (auto& f : batch) {
            const std::string_view json = f.PayloadText();
            switch (f.type) {
            case ipc::MessageType::AppearanceSync: {
                uint64_t eff = 1;
                if (ipc::JsonFindUint64(json, "effect", eff)) {
                    interaction_.host_material = (eff == 0) ? model::CardMaterial::Solid
                                               : (eff == 2) ? model::CardMaterial::Mica
                                               : (eff == 3) ? model::CardMaterial::MicaAlt
                                                            : model::CardMaterial::Acrylic;
                }
                uint64_t accent = 0;
                if (ipc::JsonFindUint64(json, "accent", accent) && (accent & 0x00FFFFFFu) != 0)
                    pulse_accent_argb_ = 0xFF000000u | (static_cast<uint32_t>(accent) & 0x00FFFFFFu);
                ApplySystemAppearance();
                renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
                renderer_.InvalidateAll();
                break;
            }
            case ipc::MessageType::SettingsSync: {
                bool request_host_sync = false;
                if (ipc::JsonFindBool(json, "request_host_sync", request_host_sync) && request_host_sync) {
                    SyncSettingsToPlugin();
                    break;
                }
                const model::BeautifySettings prev_settings = state_.settings;
                uint64_t u = 0;
                bool b = false;
                if (ipc::JsonFindUint64(json, "material", u)) {
                    state_.settings.default_material =
                        (u <= 5) ? static_cast<model::CardMaterial>(u) : model::CardMaterial::Acrylic;
                }
                if (ipc::JsonFindUint64(json, "glass_preset", u)) {
                    state_.settings.glass_preset = static_cast<uint8_t>(std::min<uint64_t>(u, 5));
                }
                bool glass_preview = false;
                ipc::JsonFindBool(json,"glass_preview",glass_preview);
                if (ipc::JsonFindUint64(json,"glass_schema",u) && u >= 2) {
                    for (const auto& field : pulse::desktop::kGlassOpticalFields) {
                        double value=0;
                        if(ipc::JsonFindDouble(json,field.key,value)) state_.settings.glass_options.*(field.member)=pulse::desktop::ClampGlassValue(field,value);
                    }
                    if(ipc::JsonFindBool(json,"glass2_blur_edge",b)) state_.settings.glass_options.blur_edge=b;
                }
                if (ipc::JsonFindBool(json, "glass_reference", b)) state_.settings.glass_reference = b;
                else if (ipc::JsonFindUint64(json, "glass_preset", u)) state_.settings.glass_reference = (u == 5);
                if (ipc::JsonFindBool(json, "glass_blur_edge", b)) state_.settings.glass_blur_edge = b;
                if (ipc::JsonFindUint64(json, "glass_blur_radius", u)) state_.settings.glass_blur_radius = static_cast<uint8_t>(std::clamp<uint64_t>(u, 1, 200));
                if (ipc::JsonFindUint64(json, "glass_thickness", u)) {
                    state_.settings.glass_thickness = static_cast<uint8_t>(std::clamp<uint64_t>(u, 1, 80));
                }
                if (ipc::JsonFindUint64(json, "glass_ior", u)) {
                    state_.settings.glass_ior_x100 = static_cast<uint16_t>(std::clamp<uint64_t>(u, 100, 400));
                }
                if (ipc::JsonFindUint64(json, "glass_disp_gain", u)) {
                    state_.settings.glass_dispersion = static_cast<uint8_t>(std::min<uint64_t>(u, 50));
                } else if (ipc::JsonFindUint64(json, "glass_disp", u)) {
                    state_.settings.glass_dispersion = model::MapLegacyGlassDispersionToGain(static_cast<uint8_t>(u));
                }
                if (ipc::JsonFindUint64(json, "glass_glare", u)) {
                    state_.settings.glass_glare = static_cast<uint8_t>(std::min<uint64_t>(u, 120));
                }
                if (int64_t s = 0; ipc::JsonFindInt64(json, "glass_angle", s)) {
                    state_.settings.glass_glare_angle = static_cast<int16_t>(std::clamp<int64_t>(s, -180, 180));
                }
                if (ipc::JsonFindUint64(json, "glass_frost", u)) {
                    state_.settings.glass_frost = static_cast<uint8_t>(std::min<uint64_t>(u, 100));
                }
                if (ipc::JsonFindUint64(json, "glass_rate", u)) {
                    state_.settings.glass_live_rate = static_cast<uint8_t>(std::min<uint64_t>(u, 2));
                    video_ctrl_.SetGlassLiveRate(state_.settings.glass_live_rate);
                }
                if (ipc::JsonFindUint64(json, "video_fill", u)) {
                    video_ctrl_.SetFillMode(u == 1 ? video::VideoFillMode::Fit : video::VideoFillMode::Fill);
                }
                if (ipc::JsonFindUint64(json, "wallpaper_kind", u)) {
                    if (u == 0 && video_ctrl_.IsVideoActive()) {
                        video_ctrl_.StopVideoWallpaper(true);
                    } else if (u == 1 && !video_ctrl_.IsVideoActive()) {
                        if (!state_.video_wallpaper.source_path.empty()) {
                            SetVideoWallpaperPath(state_.video_wallpaper.source_path);
                        } else if (!state_.video_wallpaper.recent.empty()) {
                            SetVideoWallpaperPath(state_.video_wallpaper.recent.front().path);
                        } else {
                            PickAndSetVideoWallpaper();
                        }
                    }
                }
                if (ipc::JsonFindUint64(json, "scene", u)) state_.settings.active_scene = static_cast<model::DesktopScene>(std::min<uint64_t>(u, 2));
                if (ipc::JsonFindUint64(json, "label_style", u)) state_.settings.label_style = static_cast<model::IconLabelStyle>(std::min<uint64_t>(u, static_cast<uint64_t>(model::IconLabelStyle::Normal)));
                if (ipc::JsonFindUint64(json, "icon_size", u)) state_.settings.icon_size = static_cast<model::DesktopIconSize>(std::min<uint64_t>(u, 2));
                if (ipc::JsonFindUint64(json, "wallpaper_preset", u)) {
                    const auto np = static_cast<model::WallpaperPreset>(std::min<uint64_t>(u, 4));
                    if (np != state_.settings.wallpaper_preset) {
                        state_.settings.wallpaper_preset = np;
                        RefreshLiveWallpaperState();
                        renderer_.ReloadWallpaper(np, state_.settings.dark_mode);
                        SyncSystemDesktopWallpaper(np, state_.settings.dark_mode, false);
                    }
                }
                if (ipc::JsonFindUint64(json, "opacity", u)) state_.settings.card_opacity_percent = static_cast<uint8_t>(std::min<uint64_t>(u, 100));
                if (ipc::JsonFindBool(json, "live_tiles", b)) state_.settings.live_tiles_enabled = b;
                if (ipc::JsonFindBool(json, "sync_tray", b)) state_.settings.sync_staging_tray = b;
                if (ipc::JsonFindBool(json, "type_search", b)) state_.settings.type_to_search = b;
                if (ipc::JsonFindBool(json, "dbl_hide", b)) state_.settings.double_click_hide_icons = b;
                if (ipc::JsonFindBool(json, "auto_sleep", b)) state_.settings.pause_on_fullscreen_or_battery = b;
                if (std::wstring city; ipc::JsonFindWide(json, "weather_city", city) && city != state_.settings.weather_city) {
                    state_.settings.weather_city = city;
                    live_data_.weather = {};
                    live_data_.weather.status = city.empty() ? L"在设置里选一个城市" : L"正在获取天气…";
                    SetTimer(mount_.Hwnd(), kTimerWeatherCity, 1200, nullptr);
                }
                if (std::wstring enc; ipc::JsonFindWide(json, "widgets", enc)) {
                    pulse::desktop::WidgetPrefs next = state_.settings.widgets;
                    if (pulse::desktop::DecodeWidgetPrefs(enc, next) && !(next == state_.settings.widgets)) {
                        state_.settings.widgets = next;
                        ApplyWidgetPrefs();
                    }
                }
                if (std::wstring enc; ipc::JsonFindWide(json, "dock", enc)) {
                    pulse::desktop::DockPrefs next = CurrentDockPrefs();
                    if (pulse::desktop::DecodeDockPrefs(enc, next) &&
                        !(next == CurrentDockPrefs())) {
                        const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
                        const uint8_t prev_pos = state_.settings.dock_position;
                        const bool prev_en = state_.settings.dock_enabled;
                        const int prev_display = DockDisplayIndex();
                        const uint8_t prev_display_mode = state_.settings.dock_display_mode;
                        const uint8_t prev_style = state_.settings.dock_style;
                        const bool prev_stage = state_.settings.stage_manager;
                        model::ApplyDockPrefs(next, state_.settings);
                        if (prev_stage != state_.settings.stage_manager) {
                            stage_turned_on_ = state_.settings.stage_manager;
                            ApplyStageSettings();
                            RecomputeLayout();
                            renderer_.InvalidateAll();
                        } else if (prev_style != state_.settings.dock_style && prev_pos != state_.settings.dock_position &&
                            stage_.Enabled())
                            ApplyStageSettings();   // 流转栏 brought the Dock to the bottom
                        ApplyDockDisplayChoice(next.display_pick, prev_display_mode);
                        if (DockDisplayIndex() != prev_display) DockScreenChanged();
                        SyncScreenDocks(NowAnimMs());
                        SyncWinKeyHook();
                        if (prev_pos != state_.settings.dock_position || prev_style != state_.settings.dock_style) {
                            dock_bar_pointer_inside_ = false;
                            dock_bar_hover_presence_ = 0.0f;
                            dock_bar_target_x_ = -1.0f;
                            dock_bar_smooth_x_ = -1.0f;
                            dock_bar_hovered_idx_ = -1;
                            interaction_.dock_bar_hovered = false;
                            interaction_.dock_bar_tooltip_index = -1;
                            interaction_.dock_bar_tooltip_alpha = 0.0f;
                        }
                        if (state_.settings.dock_enabled && !prev_en) {
                            dock_bar_should_hide_ = false;
                            dock_bar_last_reveal_touch_ms_ = NowAnimMs();
                        }
                        if (state_.settings.dock_enabled) {
                            RefreshLiquidDockBar(false, false);
                        }
                        dock_sys_monitor_.SetEnabled(state_.settings.dock_enabled && state_.settings.dock_system_area);
                        EvaluateDockAutoHide(NowAnimMs());
                        StartAnimClock();
                        InvalidateDockBar(old_dmg);
                    }
                }
                if (overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer &&
                    !overlays_.IsDraggingBeautifySlider() &&
                    !(state_.settings == prev_settings)) {
                    overlays_.OpenBeautifyDrawer(PrimaryWorkAreaScreen(), state_.settings, ActiveWidgetKinds());
                }
                if (!glass_preview) { RecomputeLayout(); SaveModel(); }
                renderer_.InvalidateAll();
                // 整理 and 小组件 belong to the desktop (changed by the 查看 menu, the dock, the settings page's
                // commands): a page showing other values — just opened, or from before they synced — is told.
                if (bool po = false, pt = false;
                    (ipc::JsonFindBool(json, "organize", po) && po != state_.settings.organize_enabled) ||
                    (ipc::JsonFindBool(json, "tiles", pt) && pt != state_.settings.tiles_enabled)) {
                    SyncSettingsToPlugin();
                }
                break;
            }
            case ipc::MessageType::TraySnapshotSync: {
                uint64_t tot = 0;
                ipc::JsonFindUint64(json, "total_bytes", tot);
                live_data_.tray_total_bytes = tot;
                live_data_.tray_entries.clear();
                size_t pos = json.find("\"entries\"");
                if (pos != std::string_view::npos) {
                    pos = json.find('[', pos);
                    while (pos != std::string_view::npos) {
                        const size_t ob = json.find('{', pos);
                        if (ob == std::string_view::npos) break;
                        const size_t cb = json.find('}', ob);
                        if (cb == std::string_view::npos) break;
                        std::string_view obj = json.substr(ob, cb - ob + 1);
                        render::TrayViewEntry e{};
                        ipc::JsonFindUint64(obj, "id", e.item_id);
                        ipc::JsonFindUint64(obj, "size", e.size_bytes);
                        ipc::JsonFindBool(obj, "folder", e.is_folder);
                        ipc::JsonFindBool(obj, "move", e.move_intent);
                        ipc::JsonFindWide(obj, "path", e.path);
                        ipc::JsonFindWide(obj, "name", e.name);
                        live_data_.tray_entries.push_back(std::move(e));
                        pos = cb + 1;
                    }
                }
                renderer_.InvalidateAll();
                break;
            }
            case ipc::MessageType::SearchReplyMsg: {
                std::vector<overlays::SearchHitEntry> hits;
                size_t pos = json.find("\"hits\"");
                if (pos != std::string_view::npos) {
                    pos = json.find('[', pos);
                    while (pos != std::string_view::npos) {
                        const size_t ob = json.find('{', pos);
                        if (ob == std::string_view::npos) break;
                        const size_t cb = json.find('}', ob);
                        if (cb == std::string_view::npos) break;
                        std::string_view obj = json.substr(ob, cb - ob + 1);
                        overlays::SearchHitEntry h{};
                        ipc::JsonFindWide(obj, "path", h.path);
                        ipc::JsonFindWide(obj, "name", h.name);
                        ipc::JsonFindUint64(obj, "size", h.size_bytes);
                        ipc::JsonFindBool(obj, "folder", h.is_folder);
                        h.from_local_desktop = false;
                        hits.push_back(std::move(h));
                        pos = cb + 1;
                    }
                }
                overlays_.UpdateRemoteSearchHits(std::move(hits));
                break;
            }
            case ipc::MessageType::ShellMenuReplyMsg: {
                uint64_t sid = 0;
                ipc::JsonFindUint64(json, "session_id", sid);
                std::vector<overlays::ShellVerbEntry> verbs;
                size_t pos = json.find("\"items\"");
                if (pos != std::string_view::npos) {
                    pos = json.find('[', pos);
                    while (pos != std::string_view::npos) {
                        const size_t ob = json.find('{', pos);
                        if (ob == std::string_view::npos) break;
                        const size_t cb = json.find('}', ob);
                        if (cb == std::string_view::npos) break;
                        std::string_view obj = json.substr(ob, cb - ob + 1);
                        overlays::ShellVerbEntry v{};
                        uint64_t id = 0;
                        ipc::JsonFindUint64(obj, "id", id);
                        v.item_id = static_cast<uint32_t>(id);
                        ipc::JsonFindBool(obj, "enabled", v.enabled);
                        ipc::JsonFindBool(obj, "sep", v.separator_after);
                        ipc::JsonFindBool(obj, "submenu", v.has_children);
                        uint64_t depth = 0;
                        if (ipc::JsonFindUint64(obj, "depth", depth)) v.depth = static_cast<uint32_t>(depth);
                        ipc::JsonFindWide(obj, "handler", v.handler);
                        ipc::JsonFindWide(obj, "verb", v.verb);
                        ipc::JsonFindWide(obj, "label", v.label);
                        verbs.push_back(std::move(v));
                        pos = cb + 1;
                    }
                }
                if (shell_prewarm_pending_) {
                    // Start-up warm-up: fills the cache so the first right-click opens complete.
                    shell_prewarm_pending_ = false;
                    overlays_.CacheShellVerbs("bg", std::move(verbs));
                    if (sid != 0) {
                        pipe_.Send(ipc::MessageType::ShellMenuInvokeReq, ++next_req_id_,
                                   "{\"session_id\":" + std::to_string(sid) + ",\"close\":true}");
                    }
                    break;
                }
                overlays_.SetAsyncShellVerbs(sid, std::move(verbs));
                break;
            }
            case ipc::MessageType::PreviewReplyMsg:
                break; // Quick Look is Pulse's own preview window now; nothing here shows the reply
            case ipc::MessageType::TagSyncMsg: {
                std::vector<overlays::ColorTagOption> incoming;
                size_t pos = json.find("\"tags\"");
                if (pos != std::string_view::npos) {
                    const size_t arr_open = json.find('[', pos);
                    const size_t arr_close = (arr_open != std::string_view::npos) ? json.find(']', arr_open) : std::string_view::npos;
                    if (arr_open != std::string_view::npos && arr_close != std::string_view::npos) {
                        size_t cur = arr_open;
                        while (cur < arr_close) {
                            const size_t ob = json.find('{', cur);
                            if (ob == std::string_view::npos || ob > arr_close) break;
                            const size_t cb = json.find('}', ob);
                            if (cb == std::string_view::npos || cb > arr_close) break;
                            std::string_view obj = json.substr(ob, cb - ob + 1);
                            overlays::ColorTagOption t{};
                            uint64_t argb = 0;
                            ipc::JsonFindWide(obj, "id", t.id);
                            ipc::JsonFindWide(obj, "name", t.name);
                            ipc::JsonFindUint64(obj, "argb", argb);
                            t.argb = static_cast<uint32_t>(argb);
                            if (!t.id.empty()) incoming.push_back(std::move(t));
                            cur = cb + 1;
                        }
                    }
                }
                if (!incoming.empty()) {
                    tag_palette_ = std::move(incoming);
                    overlays_.SetTagPalette(tag_palette_);
                }

                const size_t ti_pos = json.find("\"tagged_items\"");
                if (ti_pos != std::string_view::npos) {
                    const size_t arr_open = json.find('[', ti_pos);
                    const size_t arr_close = (arr_open != std::string_view::npos) ? json.find(']', arr_open) : std::string_view::npos;
                    if (arr_open != std::string_view::npos && arr_close != std::string_view::npos) {
                        auto norm_key = [](std::wstring s) {
                            for (auto& ch : s) {
                                if (ch == L'/') ch = L'\\';
                                ch = static_cast<wchar_t>(std::towlower(ch));
                            }
                            return s;
                        };
                        std::unordered_map<std::wstring, std::pair<std::wstring, uint32_t>> tagged_map;
                        size_t cur = arr_open;
                        while (cur < arr_close) {
                            const size_t ob = json.find('{', cur);
                            if (ob == std::string_view::npos || ob > arr_close) break;
                            const size_t cb = json.find('}', ob);
                            if (cb == std::string_view::npos || cb > arr_close) break;
                            std::string_view obj = json.substr(ob, cb - ob + 1);
                            std::wstring ipath, tid;
                            uint64_t argb = 0;
                            ipc::JsonFindWide(obj, "path", ipath);
                            ipc::JsonFindWide(obj, "id", tid);
                            ipc::JsonFindUint64(obj, "argb", argb);
                            if (!ipath.empty() && !tid.empty()) {
                                tagged_map[norm_key(std::move(ipath))] = {std::move(tid), static_cast<uint32_t>(argb)};
                            }
                            cur = cb + 1;
                        }

                        bool any_changed = false;
                        for (auto& it : state_.items) {
                            const auto found = tagged_map.find(norm_key(it.path));
                            const std::wstring next_id = (found != tagged_map.end()) ? found->second.first : std::wstring{};
                            const uint32_t next_argb = (found != tagged_map.end()) ? found->second.second : 0u;
                            if (it.tag_id != next_id || it.tag_argb != next_argb) {
                                it.tag_id = next_id;
                                it.tag_argb = next_argb;
                                any_changed = true;
                            }
                        }
                        if (any_changed) {
                            RecomputeLayout();
                            SaveModel();
                            renderer_.InvalidateAll();
                        }
                    }
                }
                break;
            }
            case ipc::MessageType::CommandActionMsg: {
                std::string act;
                ipc::JsonFindString(json, "action", act);
                if (act == "desktop-ai-organize") {
                    OpenAiOrganizeDrawer();
                } else if (act == "desktop-health") {
                    OpenHealthCheckDrawer();
                } else if (act == "desktop-beautify") {
                    OpenBeautifyOverlay();
                } else if (act == "desktop-toggle-icons") {
                    state_.settings.icons_hidden = !state_.settings.icons_hidden;
            if (state_.settings.icons_hidden) CancelHoverPreview();
                    SaveModel();
                    renderer_.InvalidateAll();
                } else if (act == "desktop-view-organize") {
                    SetDesktopViewMode(true, true, false);
                } else if (act == "desktop-view-widgets") {
                    SetDesktopViewMode(false, true, false);
                } else if (act == "desktop-organize-on" || act == "desktop-organize-off") {
                    SetDesktopViewMode(act == "desktop-organize-on", state_.settings.tiles_enabled, false);
                } else if (act == "desktop-tiles-on" || act == "desktop-tiles-off") {
                    SetDesktopViewMode(state_.settings.organize_enabled, act == "desktop-tiles-on", false);
                } else if (act == "desktop-new-group") {
                    CreateNewGroupFromKeyboard();
                } else if (act == "restore-native-icons") {
                    mount::RestoreNativeIconSnapshot(mount_.InitialSnapshot());
                } else if (act == "set-video-wallpaper") {
                    std::wstring vpath;
                    if (ipc::JsonFindWide(json, "path", vpath) && !vpath.empty()) {
                        SetVideoWallpaperPath(vpath);
                    }
                } else if (act == "map-folder-to-new-group") {
                    std::wstring dir;
                    if (ipc::JsonFindWide(json, "path", dir) && !dir.empty()) {
                        CreateMappedGroupFromPulse(dir);
                    }
                } else if (act == "pick-video-wallpaper") {
                    PickAndSetVideoWallpaper();
                } else if (act == "cancel-video-optimize") {
                    video_ctrl_.CancelOptimize();
                } else if (act == "pick-photo-folder") {
                    const std::wstring dir = PickFolderDialog(L"选择照片轮播文件夹");
                    if (!dir.empty()) {
                        bool updated = false;
                        for (auto& x : state_.tiles) {
                            if (model::ActiveTileView(x).kind == model::TileKind::Photos) {
                                x.target_path = dir;
                                updated = true;
                            }
                        }
                        if (!updated) {
                            InsertOrStackWidgetKind(model::TileKind::Photos);
                            for (auto& x : state_.tiles) {
                                if (model::ActiveTileView(x).kind == model::TileKind::Photos) {
                                    x.target_path = dir;
                                    break;
                                }
                            }
                        }
                        SaveModel();
                        RefreshLiveTileData();
                        renderer_.InvalidateAll();
                    }
                }
                break;
            }
            case ipc::MessageType::ShutdownClean: {
                bool restore = true;
                ipc::JsonFindBool(json, "restore", restore);
                restore_on_exit_ = restore;
                PostQuitMessage(0);
                return;
            }
            default:
                break;
            }
        }
    }

    // -----------------------------------------------------------------------
    // Win32 Surface Mouse / Keyboard Dispatch
    // -----------------------------------------------------------------------
    LRESULT OnSurfaceMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, bool& handled) {
        if (msg_host_takeover_ != 0 && msg == msg_host_takeover_) {
            handled = true;
            if (!taken_over_) {
                taken_over_ = true;
                restore_on_exit_ = (lp == 0);
                mount::MountLog("takeover received from_pid=%lu skip_restore=%d",
                                static_cast<unsigned long>(wp), (lp != 0) ? 1 : 0);
                SaveModel();
                model_saved_for_takeover_ = true;
                StopTimersAndHooksForExit();
                drop_mgr_.Detach();
                overlays_.Shutdown();
                video_ctrl_.Shutdown();
                renderer_.Shutdown();
                mount_.Unmount(restore_on_exit_ && instance_id_.empty());
                single_instance_.ReleaseActive();
                PostQuitMessage(0);
            }
            return host::kTakeoverAck;
        }
        if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
            msg == kMsgFolderChanged || msg == kMsgIconsReady) {
            last_activity_tick_ = GetTickCount64();
            working_set_trimmed_ = false;
        }
        switch (msg) {
        case WM_ACTIVATE: {
            if (LOWORD(wp) != WA_INACTIVE) {
                HWND prev = reinterpret_cast<HWND>(lp);
                if (prev && prev != hwnd && IsWindow(prev)) {
                    DWORD prev_pid = 0;
                    GetWindowThreadProcessId(prev, &prev_pid);
                    if (prev_pid != 0 && prev_pid != GetCurrentProcessId()) {
                        last_external_fg_hwnd_ = prev;
                        dock_sys_monitor_.SetForegroundHint(prev);
                    }
                }
                UpdateDesktopActivity();
                video_ctrl_.TickSecond(
                    state_.settings.pause_on_fullscreen_or_battery,
                    mount_.Hwnd(),
                    overlays_.OverlayHwnd(),
                    overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer);
            }
            break;
        }
        case kMsgDockSysReady: {
            handled = true;
            if (wp == 1) {
                dock_sys_monitor_.RequestRefresh(true);
                return 0;
            }
            if (state_.settings.dock_enabled && state_.settings.dock_system_area) {
                const model::RectI old_dmg = live_data_.dock.DamageRect(DockWorkAreaClient());
                const size_t prev_slots = live_data_.dock.sys_slots.size();
                live_data_.dock.sys_snap = dock_sys_monitor_.Snapshot();
                SyncDockAttention(); // tray icons came, went or changed pid
                // 应用 rows are sampled only while the volume panel is open.
                dock_sys_monitor_.SetAudioAppsWanted(overlays_.ActiveKind() == overlays::OverlayKind::DockSystemPanel &&
                                                     overlays_.ActiveDockPanelKind() == overlays::DockPanelKind::Volume);
                if (overlays_.ActiveKind() == overlays::OverlayKind::DockSystemPanel) {
                    overlays_.UpdateDockSystemPanel(live_data_.dock.sys_snap);
                }
                live_data_.dock.ComputeGeometry(DockWorkAreaClient(), state_.settings,
                                                dock_bar_smooth_x_, dock_bar_hover_presence_, NowAnimMs(),
                                                interaction_.dock_bar_drag.active ? &interaction_.dock_bar_drag : nullptr,
                                                0.016f, dock_bar_reveal_);
                if (live_data_.dock.sys_slots.size() != prev_slots) {
                    RecomputeLayout();
                }
                InvalidateDockBar(old_dmg);
            }
            return 0;
        }
        case render::kDockIconsReady: {
            handled = true;
            if (renderer_.ConsumeDockIcons() && state_.settings.dock_enabled) {
                InvalidateDockBar();
                edge_dock_next_draw_ = 0;
                for (auto& sd : screen_docks_) sd->next_draw = 0;
            }
            return 0;
        }
        case kMsgDockTrashReady: {
            handled = true;
            if (state_.settings.dock_enabled) {
                RefreshLiquidDockBar(true, false);
            }
            return 0;
        }
        case kMsgDockWinMinimize: {
            handled = true;
            HWND target = reinterpret_cast<HWND>(lp);
            const bool is_start = (wp != 0);
            const double now_ms = NowAnimMs();
            // A window 台前调度 tucks away flies to its card, not into the Dock.
            const bool stage_stash = stage_.Enabled() && stage_.Model().Stashed(reinterpret_cast<stage::WinId>(target));
            if (is_start && target && target != mount_.Hwnd() && state_.settings.dock_enabled &&
                state_.settings.dock_minimize_effect != 0 && !stage_stash &&
                !(target == suppress_genie_hwnd_ && now_ms < suppress_genie_until_ms_)) {
                DWORD tpid = 0;
                GetWindowThreadProcessId(target, &tpid);
                if (tpid != 0 && tpid != GetCurrentProcessId()) {
                    if (IsGenieCandidateWindow(target) || FindRecentSnap(target)) {
                        MinimizeWindowWithGenie(target, -1, /*already_minimizing_from_os=*/true);
                    }
                }
            }
            if (state_.settings.dock_enabled && !interaction_.dock_bar_drag.active) {
                RefreshLiquidDockBar(true, false);
            }
            SyncStage();
            UpdateDesktopActivity();
            video_ctrl_.TickSecond(
                state_.settings.pause_on_fullscreen_or_battery,
                mount_.Hwnd(),
                overlays_.OverlayHwnd(),
                overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer);
            return 0;
        }
        case kMsgStageWindows:
            handled = true;
            SyncStage();
            return 0;
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
            CancelHoverPreview();
            DismissDockPreview();
            break;
        case WM_MBUTTONUP: {
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            if (state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                state_.settings.active_scene != model::DesktopScene::Present &&
                live_data_.dock.HitTestBar(static_cast<float>(x), static_cast<float>(y), dock_bar_pointer_inside_)) {
                const int hit = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
                if (hit >= 0) {
                    handled = true;
                    if (live_data_.dock.IsNowPlayingItem(live_data_.dock.items[static_cast<size_t>(hit)])) {
                        // The player of what plays now: the middle button plays / pauses it.
#ifdef PULSE_DESKTOP_DRAG_TEST
                        test_dock_activations_.push_back(L"media:playpause");
                        if (!test_real_dock_app_) return 0; // never toggle the tester's own music
#endif
                        media_monitor_.SendCommand(live::MediaCommand::PlayPause);
                        return 0;
                    }
                    ActivateDockBarItem(static_cast<size_t>(hit), /*force_new_instance=*/true);
                    return 0;
                }
            }
            break;
        }
        case WM_SHOWWINDOW:
            if (!wp) { dock_name_tip_.Hide(); CancelHoverPreview(); }
            break;
        case WM_POWERBROADCAST:
            if (wp == PBT_POWERSETTINGCHANGE && lp != 0) {
                const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                if (IsEqualGUID(pbs->PowerSetting, GUID_CONSOLE_DISPLAY_STATE) && pbs->DataLength >= sizeof(DWORD)) {
                    const DWORD state_val = *reinterpret_cast<const DWORD*>(pbs->Data);
                    display_off_ = (state_val == 0);
                    if (display_off_) { dock_handoff_.Reset(); CloseEdgeDock(); dock_genie_.ForceComplete(); }
                    video_ctrl_.OnDisplayOffChanged(display_off_);
                    UpdateDesktopActivity();
                    return TRUE;
                }
            }
            [[fallthrough]];
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            ApplySystemAppearance();
            if (msg == WM_SETTINGCHANGE) FollowExternalSystemWallpaper();
            if (msg == WM_SETTINGCHANGE && state_.settings.wallpaper_preset == model::WallpaperPreset::System) {
                last_sys_wallpaper_token_ = render::WallpaperBackdrop::QuerySystemWallpaperChangeToken();
                RecordExternalSystemWallpaperIfChanged();
            }
            RefreshLiveWallpaperState();
            renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
            renderer_.InvalidateAll();
            break;

        case WM_WTSSESSION_CHANGE:
            if (wp == WTS_SESSION_LOCK) {
                session_locked_ = true;
                dock_handoff_.Reset();
                CloseEdgeDock();
                dock_genie_.ForceComplete();
                video_ctrl_.OnSessionLockChanged(true);
                renderer_.OnLiveWallpaperFrameNotification(true);
            } else if (wp == WTS_SESSION_UNLOCK) {
                session_locked_ = false;
                video_ctrl_.OnSessionLockChanged(false);
                RefreshLiveWallpaperState();
                renderer_.InvalidateGlassOnly();
            }
            UpdateDesktopActivity();
            break;

        case kMsgWinKey:
            handled = true;
            OnWinKey(wp);
            return 0;

        case WM_HOTKEY:
            if (wp == kHotkeyQuick && quick_hotkey_registered_) {
                handled = true;
                OpenDesktopQuickAccess();
                return 0;
            }
            if (wp == kHotkeyFlowNext || wp == kHotkeyFlowPrev) {
                handled = true;
                CycleSameAppWindows(wp == kHotkeyFlowPrev);
                return 0;
            }
            break;

        case kMsgForegroundChanged:
            handled = true;
            dock_handoff_.Tick(GetForegroundWindow(), GetTickCount64());
            SyncStage();
            MarkForegroundNoticeRead(GetForegroundWindow());
            g_fg_change_posted.store(false, std::memory_order_release);
            if (IsWindowVisible(dock_name_tip_.Hwnd())) SyncDockNameTip();
            if (HWND h = mount_.Hwnd()) SetTimer(h, kTimerFgSnapshot, 700, nullptr);   // restarts on each change
            UpdateDesktopActivity();
            video_ctrl_.TickSecond(
                state_.settings.pause_on_fullscreen_or_battery,
                mount_.Hwnd(),
                overlays_.OverlayHwnd(),
                overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer);
            return 0;

        case kMsgAppDrawerScanReady:
            handled = true;
            overlays_.SetAppDrawerApps(app_drawer_scanner_.CachedApps(), app_drawer_scanner_.IsScanning());
            return 0;

        case kMsgChatsReady: {
            handled = true;
            OnChatsReady();
            return 0;
        }

        case kMsgToastsReady: {
            handled = true;
            OnToastsReady();
            return 0;
        }

        case kMsgHolidaysReady: {
            handled = true;
            bool merged = false;
            for (const auto& json : holiday_updater_.TakeReady()) merged |= model::SharedCnHolidays().MergeYearJson(json);
            if (merged) {
                // The 日历 panel, the calendar widgets and their detail card show 休 / 班 from the new notice.
                overlays_.UpdateDockSystemPanel(live_data_.dock.sys_snap);
                renderer_.InvalidateAll();
            }
            return 0;
        }

        case kMsgVideoWallpaper: {
            handled = true;
            // Without a cached poster, activation precedes the first usable
            // composition content. Attach the passive slices when it arrives.
            const bool had_video = renderer_.IsVideoWallpaperActive();
            video_ctrl_.DrainUiEvents();
            if (!had_video && renderer_.IsVideoWallpaperActive()) SyncSecondaryVideoMonitors();
            return 0;
        }

        case kMsgLiveWallpaperProbe:
            handled = true;
            RefreshLiveWallpaperState();
            return 0;

        case kMsgLiveGlassFrame: {
            handled = true;
            const bool paused = session_locked_ ||
                render::DesktopRenderer::ShouldPauseLiveActivity(state_.settings.pause_on_fullscreen_or_battery);
            renderer_.OnLiveWallpaperFrameNotification(paused);
            return 0;
        }

        case kMsgDockTipReady:
            handled = true;
            if (dock_name_tip_.WantsPreparedTip()) SyncDockNameTip();
            return 0;
        case kMsgAnimFrame: {
            handled = true;
            vsync_frame_pending_.store(false);
            if (renderer_.ActivitySuspended()) {
                // Keep ticking an in-flight Dock Genie warp even if the desktop became covered
                // underneath (e.g. minimizing a window over maximized AutoCAD), so the topmost
                // Genie overlay and its completion callback can never freeze on screen.
                if (dock_genie_.IsActive()) {
                    if (!dock_genie_.Tick(NowAnimMs())) {
                        StopAnimClock();
                    }
                } else {
                    StopAnimClock();
                }
                return 0;
            }
            const bool motion_active = TickMotionAnimations(NowAnimMs());
            if (!motion_active && !renderer_.HasDirtyWork()) {
                StopAnimClock();
            }
            return 0;
        }

        case kMsgDrainIpc:
            handled = true;
            DrainIpcInbox();
            return 0;

        case kMsgIconsReady:
            // A batch of shell icons and thumbnails finished decoding: draw them in.
            handled = true;
            icons_ready_posted_.store(false);
            renderer_.InvalidateAll();
            return 0;
        case kMsgFolderChanged:
            handled = true;
            if (wp) {
                auto paths = directory_refresh_.worker.Changes();
                if (!paths.empty()) directory_refresh_.Notify(state_, paths, hwnd, kMsgDirectoryReady);
            } else {
                directory_refresh_.Notify(state_, {}, hwnd, kMsgDirectoryReady);
                for (auto& g : state_.groups) directory_refresh_.Scan(g, hwnd, kMsgDirectoryReady);
            }
            return 0;
        case kMsgDirectoryReady:
            handled = true;
            ApplyDirectoryChanges();
            return 0;

        case kMsgAiPlanReady:
            handled = true;
            OnAiPlanReady();
            return 0;

        case kMsgDrivesReady:
            handled = true;
            ApplyDriveSample(drive_sampler_.Take());
            return 0;

        case kMsgWeatherReady:
            handled = true;
            ApplyWeather(std::unique_ptr<live::WeatherResult>(reinterpret_cast<live::WeatherResult*>(lp)));
            return 0;

        case kMsgDownloadsChanged:
            handled = true;
            OnDownloadsChanged(download_watch_.Snapshot());
            return 0;

        case kMsgDockPowerFailed:
            handled = true;
            overlays_.ShowToast(PrimaryWorkAreaScreen(), std::wstring(l10n::Get(l10n::StringId::DockPowerFailed)));
            return 0;

        case kMsgDeviceUseChanged:
            handled = true;
            device_uses_ = device_use_monitor_.Snapshot();
            if (live::ApplyDockCapabilityUse(live_data_.dock, device_uses_)) InvalidateDockBar();
            return 0;

        case kMsgMediaReady:
            handled = true;
            live_data_.media = media_monitor_.Snapshot();
            SyncDockNowPlaying();
            for (const auto& t : state_.tiles) {
                if (model::ActiveTileView(t).kind == model::TileKind::MediaPlayer) {
                    renderer_.InvalidateRect(render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                }
            }
            return 0;

        case WM_TIMER:
            if (wp == kTimerHoverGlass) {
                handled = true;
                if (vsync_wake_event_) {
                    const double now = NowAnimMs();
                    if (hover_glass_timer_active_ && vsync_active_.load() && !renderer_.ActivitySuspended() &&
                        now - last_motion_ms_ >= (dock_response_pending_ ? 8. : 32.) && HasActiveDockBarMotion(now))
                        QueueAnimationFrame(hwnd, true);
                    return 0;
                }
                if (renderer_.ActivitySuspended()) {
                    if (dock_genie_.IsActive()) {
                        (void)dock_genie_.Tick(NowAnimMs());
                    }
                    return 0;
                }
                (void)TickMotionAnimations(NowAnimMs());
                return 0;
            }
            if (wp == kTimerDockPreview) {
                TickDockPreview(GetTickCount64());
                return 0;
            }
            if (wp == kTimerDockAttention) {
                handled = true;
                TickDockAttention();
                return 0;
            }
            if (wp == kTimerDockHolds) {
                handled = true;
                SyncDockHolds();
                return 0;
            }
            if (wp == kTimerDockNowPlaying) {
                handled = true;
                if (live::DockNowPlayingNeedsTicks(live_data_.dock)) {
                    InvalidateDockBar();
                } else {
                    KillTimer(mount_.Hwnd(), kTimerDockNowPlaying);
                }
                return 0;
            }
            if (wp == kTimerSpringLoad) {
                TickSpringLoad(GetTickCount64());
                return 0;
            }
            if (wp == kTimerDragPageFlip) {
                handled = true;
                FlipDragPage();
                return 0;
            }
            if (wp == kTimerGroupInteraction) {
                handled = true;
                const uint64_t now_tick = GetTickCount64();
                const std::string merge_target = group_drag_session_.MergeReady(now_tick)
                    ? group_drag_session_.MergeTarget() : std::string();
                if (group_drag_session_.Pending()) {
                    const bool target_changed = group_drag_session_.RefreshTargetRect(now_tick);
                    if (interaction_.drop_target_group_id != merge_target || target_changed) {
                        interaction_.drop_target_group_id = merge_target;
                        if (group_drag_session_.Active() && !group_drag_session_.Resizing()) {
                            group_ghost_.SetTarget(group_drag_session_.TargetRect(), true,
                                                   group_drag_session_.MergeReady(now_tick));
                            interaction_.drag_group_preview_rect = group_ghost_.CurrentRect();
                            interaction_.drag_group_merge_armed = group_drag_session_.MergeReady(now_tick);
                            StartAnimClock();
                        }
                        renderer_.InvalidateAll();
                    }
                }
                POINT screen{};
                if (GetCursorPos(&screen)) {
                    const POINT client = mount_.ScreenPxToClientDip(screen);
                    const HWND hit = WindowFromPoint(screen);
                    const bool on_desktop = hit == hwnd || (hit && IsChild(hwnd, hit));
                    if (!on_desktop) CancelHoverPreview();
                    UpdateGroupHoverAt(client.x, client.y, on_desktop, GetTickCount64());
                }
                return 0;
            }
            if (wp == kTimerStage) {
                handled = true;
                stage_.Tick(GetTickCount64());
                if (!stage_.NeedsTick()) KillTimer(hwnd, kTimerStage);
                return 0;
            }
            if (wp == kTimerDockAutoHide && stage_.Enabled() && !session_locked_ && !display_off_) {
                stage_.Pointer(GetTickCount64());   // the strip at the edge; fast ticks only while near it
                KickStageTimer();
            }
            if (wp == kTimerApplyDirectories) {
                handled = true;
                ApplyDirectoryChanges();
                return 0;
            }
            if (wp == kTimerHeartbeat) {
                handled = true;
                if (!group_drag_session_.Pending() && !tile_drag_session_.Active() && !interaction_.dragging_items &&
                    !interaction_.dock_bar_drag.active && !session_locked_ && !display_off_ && !overlays_.IsOpen() &&
                    !IsWindowVisible(quick_access_.Window())) {
                    const auto profile = layout_monitor_.Observe(state_, GetTickCount64());
                    if (!profile.empty() && profile != state_.active_layout_profile) ApplyNamedLayout(profile);
                }
                AgeDockSnapshots(NowAnimMs());
                SyncStage();   // a fallback: windows also report through their own events
                UpdateDesktopActivity();
                TickDockCalendarDay();
                SyncTaskbarForDock(true);
                if (active_ai_session_ || overlays_.IsAiOrganizeUiOpen()) RequireAiOrganizerEnabled();
                video_ctrl_.TickSecond(
                    state_.settings.pause_on_fullscreen_or_battery,
                    mount_.Hwnd(),
                    overlays_.OverlayHwnd(),
                    overlays_.ActiveKind() == overlays::OverlayKind::BeautifyDrawer);
                // WM_SETTINGCHANGE is broadcast to top-level windows only: a mounted desktop may not see it.
                if (!video_ctrl_.IsVideoActive() && state_.settings.wallpaper_preset != model::WallpaperPreset::System)
                    FollowExternalSystemWallpaper();
                if (!video_ctrl_.IsVideoActive() && state_.settings.wallpaper_preset == model::WallpaperPreset::System) {
                    const std::wstring wp_token = render::WallpaperBackdrop::QuerySystemWallpaperChangeToken();
                    if (!wp_token.empty() && wp_token != last_sys_wallpaper_token_) {
                        last_sys_wallpaper_token_ = wp_token;
                        RecordExternalSystemWallpaperIfChanged();
                        RefreshLiveWallpaperState();
                        renderer_.ReloadWallpaper(model::WallpaperPreset::System, state_.settings.dark_mode);
                        renderer_.InvalidateAll();
                    } else if ((heartbeat_tick_ % 2) == 0) {
                        RefreshLiveWallpaperState();
                    }
                }
                if (!renderer_.ActivitySuspended()) {
                    RefreshWidgetDetail(model::TileKind::Clock);
                    RefreshDockRunningApps(true);
                    RefreshLiquidDockBar(true);
                }
                // Release temporary overlay contexts and D2D/DXGI staging buffers after idle,
                // without evicting working-set pages via SetProcessWorkingSetSize.
                if (!working_set_trimmed_ && !overlays_.IsOpen() && GetTickCount64() - last_activity_tick_ > 8000) {
                    overlays_.TrimIdleResources();
                    renderer_.Backdrop().ReleaseMenuMaterialCache();
                    renderer_.TrimDxgiMemory();
                    _heapmin();
                    working_set_trimmed_ = true;
                }
                if (parent_proc_ && WaitForSingleObject(parent_proc_, 0) == WAIT_OBJECT_0) {
                    PostQuitMessage(0);
                    return 0;
                }
                ++heartbeat_tick_;
                if (heartbeat_tick_ % 15 == 1) {
                    for (auto& g : state_.groups) directory_refresh_.Scan(g, hwnd, kMsgDirectoryReady, true);
                }
                if (pipe_.IsConnected() && (items_paths_dirty_ || (heartbeat_tick_ % 3 == 0))) {
                    if (items_paths_dirty_) {
                        pipe_.Send(ipc::MessageType::Ping, ++next_req_id_, BuildWatchedPathsPayload());
                        items_paths_dirty_ = false;
                    } else {
                        pipe_.Send(ipc::MessageType::Ping, ++next_req_id_, "{\"tick\":1}");
                    }
                }
                if (!renderer_.ActivitySuspended() && !tile_board_rect_.empty() &&
                    !render::DesktopRenderer::ShouldPauseLiveActivity(state_.settings.pause_on_fullscreen_or_battery)) {
                    SYSTEMTIME st{};
                    GetLocalTime(&st);
                    for (const auto& t : state_.tiles) {
                        const auto tv = model::ActiveTileView(t);
                        if (tv.kind != model::TileKind::Clock) continue;
                        // Every second only while a sweep hand shows; otherwise once a minute.
                        const bool sweep = (tv.analog_clock || tv.size.cols >= 4) && state_.settings.widgets.clock_seconds;
                        if (sweep || st.wMinute != last_clock_minute_) {
                            renderer_.InvalidateRect(
                                render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                        }
                    }
                    last_clock_minute_ = st.wMinute;
                    if (heartbeat_tick_ % std::max<uint8_t>(state_.settings.widgets.system_refresh_s, 1) == 0) {
                        RequestDriveSample();
                        if (model::BoardHasKind(state_.tiles, model::TileKind::System) ||
                            overlays_.WidgetDetailShows(model::TileKind::System))
                            SampleSystemMetrics();
                    }
                    if (live_data_.pomodoro.running) {
                        bool finished_focus = false;
                        const bool transitioned = live_data_.pomodoro.TickOneSecond(finished_focus);
                        for (const auto& t : state_.tiles) {
                            if (model::ActiveTileView(t).kind == model::TileKind::Pomodoro) {
                                renderer_.InvalidateRect(
                                    render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                            }
                        }
                        if (transitioned) {
                            if (state_.settings.widgets.chime) MessageBeep(MB_OK);
                            ShowUndoToast(finished_focus ? L"番茄专注完成！休息一下吧" : L"休息结束，准备下一轮专注");
                        }
                    }
                    if (model::BoardHasKind(state_.tiles, model::TileKind::Battery) ||
                        overlays_.WidgetDetailShows(model::TileKind::Battery)) {
                        const uint64_t now_ms = GetTickCount64();
                        if (!live_data_.battery.valid || now_ms - last_battery_sample_ms_ >= 5000) {
                            const bool want_bt = state_.settings.widgets.battery_bluetooth;
                            const bool poll_bt = want_bt && (!live_data_.battery.valid || (now_ms - last_bt_sample_ms_ >= 15000));
                            auto next_bat = live::SampleBatteryPower(poll_bt);
                            if (!want_bt) next_bat.bt_devices.clear();
                            else if (!poll_bt) next_bat.bt_devices = live_data_.battery.bt_devices;
                            else last_bt_sample_ms_ = now_ms;
                            live_data_.battery = std::move(next_bat);
                            last_battery_sample_ms_ = now_ms;
                            for (const auto& t : state_.tiles) {
                                if (model::ActiveTileView(t).kind == model::TileKind::Battery) {
                                    renderer_.InvalidateRect(
                                        render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                                }
                            }
                            RefreshWidgetDetail(model::TileKind::Battery);
                        }
                    }
                    if ((model::BoardHasKind(state_.tiles, model::TileKind::Countdown) ||
                         overlays_.WidgetDetailShows(model::TileKind::Countdown)) &&
                        st.wMinute != last_countdown_minute_) {
                        last_countdown_minute_ = st.wMinute;
                        for (const auto& t : state_.tiles) {
                            if (model::ActiveTileView(t).kind == model::TileKind::Countdown) {
                                renderer_.InvalidateRect(
                                    render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t));
                            }
                        }
                        RefreshWidgetDetail(model::TileKind::Countdown);
                    }
                    media_monitor_.SetEnabled(WantMediaSessions());
                }
                return 0;
            }
            if (wp == kTimerDockFollowup) {
                handled = true;
                KillTimer(hwnd, kTimerDockFollowup);
                RefreshLiquidDockBar(true, false);
                return 0;
            }
            if (wp == kTimerFgSnapshot) {
                handled = true;
                KillTimer(hwnd, kTimerFgSnapshot);
                SampleSettledForegroundSnapshot(NowAnimMs());
                return 0;
            }
            if (wp == kTimerScreenDock) {
                handled = true;
                FrameScreenDocks(NowAnimMs());
                return 0;
            }
            if (wp == kTimerEdgeLine) {
                handled = true;
                POINT cursor{};
                if (session_locked_ || display_off_ || !GetCursorPos(&cursor)) CloseEdgeDock();
                else UpdateEdgeDock(GetForegroundWindow(), cursor, NowAnimMs());
                return 0;
            }
            if (wp == kTimerEdgeDock) {
                handled = true;
                if (session_locked_ || display_off_) CloseEdgeDock();
                else EdgeDockFrame(NowAnimMs());
                return 0;
            }
            if (wp == kTimerDockAutoHide) {
                if (state_.settings.dock_enabled && !session_locked_ && !display_off_)
                    dock_handoff_.Tick(GetForegroundWindow(), GetTickCount64());
                else
                    dock_handoff_.Reset();
                if (IsWindowVisible(dock_name_tip_.Hwnd())) SyncDockNameTip();
                SyncTaskbarForDock(false);
                // Sampled even while a maximised window has paused the desktop: that is the window most often
                // minimised, and without its frame 神奇效果 would not play.
                if (!session_locked_ && !display_off_) {
                    SampleForegroundWindowSnapshot(NowAnimMs());
                    ResampleForegroundOnZoomChange(NowAnimMs());
                }
                POINT cursor{};
                TickWinReveal(NowAnimMs());
                if (!session_locked_ && !display_off_ && GetCursorPos(&cursor)) {
                    UpdateEdgeDock(GetForegroundWindow(), cursor, NowAnimMs());
                    TickDockFollow(cursor);
                } else {
                    CloseEdgeDock();
                    dock_follow_ = {};
                }
                SyncScreenDocks(NowAnimMs());
                SyncFlowWorkAreas();
                if (renderer_.ActivitySuspended()) { handled = true; return 0; }
                handled = true;
                const double now_ms = NowAnimMs();
                EvaluateDockAutoHide(now_ms);
                PrepareIdleDockTip();
                PrepareIdleWidgetResources();
                if (state_.settings.dock_enabled && !interaction_.dock_bar_drag.active) {
                    const HWND fg_now = GetForegroundWindow();
                    if (fg_now != last_dock_fg_hwnd_) {
                        last_dock_fg_hwnd_ = fg_now;
                        RefreshLiquidDockBar(true, false);
                    }
                }
                return 0;
            }
            if (wp == kTimerWeatherCity) {
                handled = true;
                KillTimer(hwnd, kTimerWeatherCity);
                RequestWeather(true);
                renderer_.InvalidateAll();
                return 0;
            }
            if (wp == kTimerTileReorder) {
                handled = true;
                UpdateTileDrag(drag_tile_cursor_.x, drag_tile_cursor_.y);
                return 0;
            }
            if (wp == kTimerTilePress) {
                handled = true;
                StepTilePress();
                return 0;
            }
            if (wp == kTimerLongPress) {
                handled = true;
                KillTimer(hwnd, kTimerLongPress);
                if (pending_tile_idx_ && !dragging_tile_idx_) {
                    tile_long_pressed_ = true;
                    ReleaseTilePress();
                    SetTileEditMode(true);
                }
                return 0;
            }
            if (wp == kTimerEditJiggle) {
                handled = true;
                interaction_.edit_phase += 0.033f / 0.56f;
                if (interaction_.edit_phase >= 1.0f) interaction_.edit_phase -= 1.0f;
                const model::RectI hdr_anchor = !tile_board_rect_.empty()
                    ? tile_board_rect_
                    : render::DesktopRenderer::ComputeBoardRectFallback(PrimaryWorkAreaClient(), true);
                if (!hdr_anchor.empty()) {
                    renderer_.InvalidateRect(model::RectI{hdr_anchor.x - 16, hdr_anchor.y - 42,
                                                          hdr_anchor.w + 32, 46});
                }
                for (const auto& t : state_.tiles) {
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    // Cover rotated LiquidGlass hollowed drop shadow + top-left remove badge cleanly.
                    renderer_.InvalidateRect(model::RectI{tr.x - 58, tr.y - 50, tr.w + 116, tr.h + 122});
                }
                return 0;
            }
            if (wp == kTimerLiveTiles) {
                handled = true;
                if (renderer_.ActivitySuspended()) return 0;
                if (tile_board_rect_.empty()) return 0;
                ++live_tick_;
                if (live_tick_ % 3 == 0 && state_.settings.live_tiles_enabled &&
                    !render::DesktopRenderer::ShouldPauseLiveActivity(state_.settings.pause_on_fullscreen_or_battery))
                    RotateStacks();
                if (model::BoardHasKind(state_.tiles, model::TileKind::Weather)) RequestWeather(false);
                EnsurePhotoTimer();
                return 0;
            }
            if (wp == kTimerPhotos) {
                handled = true;
                if (renderer_.ActivitySuspended()) return 0;
                const model::DesktopTile* photo = PhotoTile();
                if (photo && state_.settings.live_tiles_enabled &&
                    !render::DesktopRenderer::ShouldPauseLiveActivity(state_.settings.pause_on_fullscreen_or_battery)) {
                    AdvancePhoto(photo->photo_shuffle);
                    photo_last_switch_ms_ = GetTickCount64();
                }
                return 0;
            }
            break;

        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT) {
                handled = true;
                LPCTSTR cursor_id = IDC_ARROW;
                if (dock_bar_resizing_ || dock_bar_divider_hover_) {
                    cursor_id = live_data_.dock.IsVertical() ? IDC_SIZEWE : IDC_SIZENS;
                } else if (resizing_group_idx_ || interaction_.hovered_group_zone == render::GroupHeaderHitZone::ResizeGrip) {
                    cursor_id = IDC_SIZENWSE;
                } else if (resizing_tile_idx_) {
                    if (resizing_tile_zone_ == render::TileResizeZone::Right) cursor_id = IDC_SIZEWE;
                    else if (resizing_tile_zone_ == render::TileResizeZone::Bottom) cursor_id = IDC_SIZENS;
                    else cursor_id = IDC_SIZENWSE;
                } else if (interaction_.hovered_tile_resize == render::TileResizeZone::Right) {
                    cursor_id = IDC_SIZEWE;
                } else if (interaction_.hovered_tile_resize == render::TileResizeZone::Bottom) {
                    cursor_id = IDC_SIZENS;
                } else if (interaction_.hovered_tile_resize == render::TileResizeZone::BottomRight) {
                    cursor_id = IDC_SIZENWSE;
                }
                SetCursor(LoadCursorW(nullptr, cursor_id));
                return TRUE;
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            CancelHoverPreview();
            DismissDockPreview();
            handled = true;
            // A press on the slot whose panel is open only closes that panel (taskbar-style toggle).
            const bool dock_panel_was_open = overlays_.ActiveKind() == overlays::OverlayKind::DockSystemPanel;
            const render::DockSysSlotKind open_sys_kind = interaction_.dock_sys_open_kind;
            const int open_sys_tray = interaction_.dock_sys_open_tray_idx;
            overlays_.Dismiss();
            SetFocus(hwnd);
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            drag_start_pt_ = {x, y};
            pending_tile_idx_.reset();
            pending_item_drag_ = false;

            // 0. Check bottom-left #banner action button ("退出专注" / "退出演示" / "显示图标")
            const model::RectI banner_btn = renderer_.LastBannerActionRect();
            if (!banner_btn.empty() && banner_btn.contains(x, y)) {
                if (state_.settings.icons_hidden) {
                    state_.settings.icons_hidden = false;
                } else {
                    state_.settings.active_scene = model::DesktopScene::Work;
                }
                RecomputeLayout();
                SaveModel();
                SyncSettingsToPlugin();
                renderer_.InvalidateAll();
                return 0;
            }

            // 0.5. Bottom-center Liquid Glass Dock bar divider resize, .dk-sys system slot, or icon press
            // The count badge sits on the icon's corner, partly past the capsule: it is found before the bar is.
            const bool dock_can_press = state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                                        state_.settings.active_scene != model::DesktopScene::Present;
            const bool on_badge = dock_can_press && BeginDockBadgePress(x, y);   // a click on the icon unless pulled
            if (dock_can_press &&
                (on_badge || live_data_.dock.HitTestBar(static_cast<float>(x), static_cast<float>(y), dock_bar_pointer_inside_))) {
                if (const auto* sys_slot = on_badge ? nullptr : live_data_.dock.HitTestSysSlot(static_cast<float>(x), static_cast<float>(y))) {
                    const bool closes = dock_panel_was_open && open_sys_kind == sys_slot->kind &&
                                        (sys_slot->kind != render::DockSysSlotKind::PinnedTrayApp ||
                                         open_sys_tray == sys_slot->tray_index);
                    BeginDockSysPress(*sys_slot, x, y, closes);
                    return 0;
                }
                if (!on_badge && live_data_.dock.IsPointInSysArea(static_cast<float>(x), static_cast<float>(y))) {
                    return 0;
                }
                if (!on_badge && live_data_.dock.HitTestDivider(static_cast<float>(x), static_cast<float>(y)) >= 0) {
                    dock_bar_resizing_ = true;
                    dock_bar_resize_start_x_ = x;
                    dock_bar_resize_start_y_ = y;
                    dock_bar_resize_start_size_ = state_.settings.dock_icon_size;
                    SetCapture(hwnd);
                    return 0;
                }
                if (!on_badge) {
                    const int turn = live_data_.dock.HitTestAppScroll(static_cast<float>(x), static_cast<float>(y));
                    if (turn) {
                        PageDockApps(turn);
                        return 0;
                    }

                }
                int hit = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
                if (on_badge && hit < 0) hit = live_data_.dock.FindItemIndexByKey(live_data_.dock.badge_drag.key);
                dock_bar_pressed_idx_ = hit;
                dock_bar_press_pt_ = {x, y};
                dock_bar_pressed_key_ = (hit >= 0 && static_cast<size_t>(hit) < live_data_.dock.items.size())
                    ? live_data_.dock.items[static_cast<size_t>(hit)].key
                    : std::wstring{};
                interaction_.dock_bar_pressed_index = hit;
                if (hit >= 0 && live_data_.dock.flow_style) live_data_.dock.flow_feedback.released = -1;
                if (hit >= 0 || on_badge) {   // one SetCapture: a second one would cancel the press (WM_CAPTURECHANGED)
                    SetCapture(hwnd);
                    InvalidateDockBar();
                }
                return 0;
            }

            // 1. Check group header chips, action buttons, footer & resize grips
            if (state_.settings.organize_enabled && !state_.settings.icons_hidden &&
                state_.settings.active_scene != model::DesktopScene::Present) {
                const bool focus_scene = (state_.settings.active_scene == model::DesktopScene::Focus);
                for (const size_t i : GroupHitOrder()) {
                    const auto& gv = group_views_[i];
                    int hit_x = x, hit_y = y;
                    if (auto anim_it = interaction_.group_anim_positions.find(state_.groups[i].id);
                        anim_it != interaction_.group_anim_positions.end()) {
                        hit_x -= (anim_it->second.x - gv.frame.x);
                        hit_y -= (anim_it->second.y - gv.frame.y);
                    }
                    if (!gv.frame.contains(hit_x, hit_y)) continue;

                    const auto zone = renderer_.HitTestGroupCard(
                        state_.groups[i], gv, focus_scene, interaction_.cleanable_installer_bytes,
                        interaction_.hovered_group_id == state_.groups[i].id, hit_x, hit_y);

                    if (zone == render::GroupHeaderHitZone::Tab ||
                        zone == render::GroupHeaderHitZone::TabPrev || zone == render::GroupHeaderHitZone::TabNext) {
                        const auto target = render::HitTestGroupTab(gv, hit_x, hit_y);
                        if (target.empty()) return 0;
                        if (zone == render::GroupHeaderHitZone::Tab) {
                            // Defer selection until release so an inactive-tab drag
                            // remains one transaction, not selection + movement undo.
                            for (size_t ti = 0; ti < state_.groups.size(); ++ti) {
                                if (state_.groups[ti].id != target) continue;
                                BeginGroupDrag(ti, x, y, false);
                                pending_group_tab_id_ = target;
                                SetCapture(hwnd); break;
                            }
                        } else if (target != state_.groups[i].id) {
                            PushUndo(l10n::Get(l10n::StringId::DesktopGroupSelectTab));
                            model::SelectGroupTab(state_.groups, target);
                            group_hover_.Reset();
                            RecomputeLayout(); SaveModel(); renderer_.InvalidateAll();
                        }
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::NewGroup) {
                        CreateNewGroupNear(gv.frame.right() + model::kSnapGridPx, gv.frame.y, {}, state_.groups[i].id);
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::CleanChip) {
                        OpenHealthCheckDrawer();
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::MapSingleFolderChip) {
                        if (!gv.single_subfolder_path.empty()) {
                            BindGroupToFolder(i, gv.single_subfolder_path, /*push_undo=*/true);
                        }
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::RuleButton) {
                        if (!state_.groups[i].mapped_folder_path.empty()) {
                            OpenPathInPulseOrShell(state_.groups[i].mapped_folder_path, &gv.frame);
                        } else {
                            OpenGroupRulePopoverForIndex(i);
                        }
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::CollapseChevron) {
                        state_.groups[i].collapsed = !state_.groups[i].collapsed;
                        RecomputeLayout();
                        SaveModel();
                        renderer_.InvalidateAll();
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::MenuButton) {
                        POINT scr{gv.frame.right() - 28, gv.frame.y + model::kGroupHeaderHeight};
                        mount_.ClientToScreenDip(&scr);
                        overlays::ContextMenuSpec spec{};
                        spec.screen_anchor = scr;
                        FillGroupContextMenuSpec(i, spec);
                        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                        overlays_.OpenContextMenu(spec, state_.settings);
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::FooterPrevPage) {
                        if (gv.page_count > 1) {
                            const int cur = std::clamp(gv.page_index, 0, gv.page_count - 1);
                            const int next = std::clamp(cur - 1, 0, gv.page_count - 1);
                            if (next != cur) {
                                interaction_.group_pages[state_.groups[i].id] = next;
                                RefreshGroupViews();
                                renderer_.InvalidateRect(gv.frame);
                            }
                        }
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::FooterNextPage) {
                        if (gv.page_count > 1) {
                            const int cur = std::clamp(gv.page_index, 0, gv.page_count - 1);
                            const int next = std::clamp(cur + 1, 0, gv.page_count - 1);
                            if (next != cur) {
                                interaction_.group_pages[state_.groups[i].id] = next;
                                RefreshGroupViews();
                                renderer_.InvalidateRect(gv.frame);
                            }
                        }
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::FooterPagerDots) {
                        const int dot = renderer_.HitTestGroupFooterDot(gv, x, y);
                        if (dot >= 0 && dot < gv.page_count && dot != gv.page_index) {
                            interaction_.group_pages[state_.groups[i].id] = dot;
                            RefreshGroupViews();
                            renderer_.InvalidateRect(gv.frame);
                        }
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::FooterViewAll) {
                        OpenPathInPulseOrShell(
                            state_.groups[i].mapped_folder_path.empty()
                                ? mount::ResolveKnownFolder(FOLDERID_Desktop)
                                : state_.groups[i].mapped_folder_path,
                            &gv.frame);
                        return 0;
                    }
                    if (zone == render::GroupHeaderHitZone::ResizeGrip) {
                        BeginGroupDrag(i, x, y, true);
                        SetCapture(hwnd);
                        return 0;
                    }
                    if (hit_y < gv.frame.y + model::kGroupHeaderHeight) {
                        BeginGroupDrag(i, x, y, false);
                        SetCapture(hwnd);
                        return 0;
                    }
                    break; // Expanded card content occludes headers on lower cards.
                }
            }

            // Capture the original grab point; the pointer is not the cell's top-left.
            model::RectI grabbed_cell{};
            if (auto hit = HitTestItem(x, y, &grabbed_cell)) {
                item_grab_offset_ = {x - grabbed_cell.x, y - grabbed_cell.y};
                interaction_.drag_source_index = *hit;
                const std::wstring& p = state_.items[*hit].path;
                if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    if (interaction_.selected_paths.contains(p)) interaction_.selected_paths.erase(p);
                    else interaction_.selected_paths.insert(p);
                } else if (!interaction_.selected_paths.contains(p)) {
                    interaction_.selected_paths.clear();
                    interaction_.selected_paths.insert(p);
                }
                interaction_.focused_path = p;
                pending_item_drag_ = true;
                SetCapture(hwnd);
                renderer_.InvalidateAll();
                return 0;
            }

            if (state_.settings.organize_enabled) {
                for (const size_t i : GroupHitOrder())
                    if (group_views_[i].frame.contains(x, y)) return 0;
            }

            // 3. Check live tiles (edge/corner resize, pending click, drag >= 6px)
            if (state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
                const model::RectI hdr_anchor = !tile_board_rect_.empty()
                    ? tile_board_rect_
                    : render::DesktopRenderer::ComputeBoardRectFallback(PrimaryWorkAreaClient(), true);
                const bool any_free_tiles = std::any_of(state_.tiles.begin(), state_.tiles.end(),
                                                        [](const model::DesktopTile& t) { return t.free_placed; });
                if (interaction_.tile_edit_mode && !hdr_anchor.empty()) {
                    if (render::DesktopRenderer::TileHeaderAddWidgetRect(hdr_anchor).contains(x, y)) {
                        OpenWidgetGallery();
                        return 0;
                    }
                    if (render::DesktopRenderer::TileHeaderDoneRect(hdr_anchor).contains(x, y)) {
                        SetTileEditMode(false);
                        return 0;
                    }
                    // − badges (outside the corner) and the size label of the tile under the pointer.
                    for (size_t i = 0; i < state_.tiles.size(); ++i) {
                        const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, state_.tiles[i]);
                        const D2D1_RECT_F trf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                            static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                        const D2D1_RECT_F b = render::DesktopRenderer::TileRemoveBadgeRect(trf);
                        if (x >= b.left && x < b.right && y >= b.top && y < b.bottom) {
                            PushUndo(L"移除磁贴");
                            state_.tiles.erase(state_.tiles.begin() + static_cast<ptrdiff_t>(i));
                            RecomputeLayout();
                            SaveModel();
                            if (overlays_.ActiveKind() == overlays::OverlayKind::WidgetGalleryDrawer) {
                                overlays_.UpdateWidgetGalleryTiles(state_.tiles);
                            }
                            renderer_.InvalidateAll();
                            return 0;
                        }
                        const bool px_pill = state_.tiles[i].w > 0 || state_.tiles[i].h > 0;
                        const D2D1_RECT_F p = render::DesktopRenderer::TileSizePillRect(trf, px_pill);
                        if (interaction_.hovered_tile_id == state_.tiles[i].id && x >= p.left && x < p.right && y >= p.top && y < p.bottom) {
                            CycleTileSize(i);
                            return 0;
                        }
                    }
                }
                // The 照片 card's hover arrows: the previous / next picture.
                for (const auto& pt : state_.tiles) {
                    if (model::ActiveTileView(pt).kind != model::TileKind::Photos || interaction_.hovered_tile_id != pt.id ||
                        live_data_.photo_paths.size() < 2 || interaction_.tile_edit_mode)
                        continue;
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, pt);
                    const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                       static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    for (const bool next : {false, true}) {
                        const D2D1_RECT_F b = render::DesktopRenderer::PhotoNavRect(pt, rf, next);
                        if (x < b.left || x >= b.right || y < b.top || y >= b.bottom) continue;
                        StepPhoto(next ? 1 : -1, pt.photo_shuffle);
                        photo_last_switch_ms_ = GetTickCount64();
                        photo_timer_ms_ = 0;  // restart the interval from this picture
                        EnsurePhotoTimer();
                        return 0;
                    }
                }
                // A stack's dots and hover arrows switch the widget shown, as on a phone's smart stack.
                for (auto& st : state_.tiles) {
                    if (st.stack.size() < 2 || interaction_.hovered_tile_id != st.id) continue;
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, st);
                    const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                       static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    const size_t n = st.stack.size();
                    auto hit = [&](D2D1_RECT_F b, float pad) {
                        return b.right > b.left && x >= b.left - pad && x < b.right + pad && y >= b.top - 1.0f && y < b.bottom + 1.0f;
                    };
                    int target = -1;
                    if (hit(render::DesktopRenderer::StackArrowRect(rf, n, true), 2.0f)) target = (st.stack_index + static_cast<int>(n) - 1) % static_cast<int>(n);
                    else if (hit(render::DesktopRenderer::StackArrowRect(rf, n, false), 2.0f)) target = (st.stack_index + 1) % static_cast<int>(n);
                    else
                        for (size_t d = 0; d < n; ++d)
                            if (hit(render::DesktopRenderer::StackDotRect(rf, n, st.stack_index, d), 5.0f)) target = static_cast<int>(d);
                    if (target < 0) continue;
                    st.stack_index = target;
                    SaveModel();
                    renderer_.InvalidateRect(model::RectI{tr.x - 12, tr.y - 30, tr.w + 24, tr.h + 60});
                    return 0;
                }
                for (size_t i = 0; i < state_.tiles.size(); ++i) {
                    model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, state_.tiles[i]);
                    if (auto anim_it = interaction_.tile_anim_positions.find(state_.tiles[i].id);
                        anim_it != interaction_.tile_anim_positions.end()) {
                        tr.x = anim_it->second.x;
                        tr.y = anim_it->second.y;
                    }
                    if (!tr.contains(x, y)) continue;
                    const render::TileResizeZone rzone = render::DesktopRenderer::HitTestTileResize(state_.tiles[i], tr, x, y);
                    if (rzone != render::TileResizeZone::None) {
                        PushUndo(L"调整磁贴大小");
                        resizing_tile_idx_ = i;
                        resizing_tile_zone_ = rzone;
                        resize_tile_start_rect_ = tr;
                        interaction_.resizing_tile_id = state_.tiles[i].id;
                        SetCapture(hwnd);
                        renderer_.InvalidateAll();
                        return 0;
                    }
                    pending_tile_idx_ = i;
                    tile_long_pressed_ = false;
                    {
                        const int app_cell = interaction_.tile_edit_mode ? -1 : AppCellAt(state_.tiles[i], tr, x, y);
                        const bool inner_control = !interaction_.tile_edit_mode &&
                            (app_cell >= 0 || TodoRowAt(state_.tiles[i], tr, x, y) >= 0 || IsTodoAddButtonAt(state_.tiles[i], tr, x, y) ||
                             ListTileRowAt(state_.tiles[i], tr, x, y) >= 0);
                        if (app_cell >= 0) {
                            interaction_.pressed_app_index = app_cell;
                            pressed_app_tile_id_ = state_.tiles[i].id;
                            renderer_.InvalidateRect(tr);
                        }
                        if (!inner_control) AnimateTilePress(state_.tiles[i].id, true);
                    }
                    drag_offset_ = {x - tr.x, y - tr.y};
                    SetCapture(hwnd);
                    if (!interaction_.tile_edit_mode) SetTimer(hwnd, kTimerLongPress, 550, nullptr);
                    return 0;
                }
                // An empty + cell while editing on default 5x7 board: open the visual "+ 添加小组件" picker targeting this cell!
                if (interaction_.tile_edit_mode && !any_free_tiles && tile_board_rect_.contains(x, y)) {
                    const int col = std::clamp((x - tile_board_rect_.x) / (model::kTileUnitPx + model::kTileGapPx),
                                               0, model::kTileCols - 1);
                    const int row = std::clamp((y - tile_board_rect_.y) / (model::kTileUnitPx + model::kTileGapPx),
                                               0, model::kTileRows - 1);
                    OpenWidgetGallery(std::nullopt, model::PointI{col, row});
                    return 0;
                }
            }
            if (interaction_.tile_edit_mode) SetTileEditMode(false);  // a click elsewhere finishes editing

            // 4. Bare desktop rubber-band marquee
            marquee_base_selection_ = ((GetKeyState(VK_CONTROL) & 0x8000) != 0)
                                          ? interaction_.selected_paths
                                          : std::unordered_set<std::wstring>{};
            interaction_.selected_paths = marquee_base_selection_;
            interaction_.marquee_active = true;
            interaction_.marquee_rect = {x, y, 0, 0};
            SetCapture(hwnd);
            renderer_.InvalidateAll();
            return 0;
        }

        case WM_MOUSEMOVE: {
            handled = true;
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            UpdateHoverPreviewAt(x, y);
            interaction_.cursor_pos = {x, y};
            interaction_.cursor_inside = true;
            if (!tracking_mouse_leave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme)) tracking_mouse_leave_ = true;
            }
            if (dock_bar_resizing_) {
                const model::RectI wa = DockWorkAreaClient();
                const model::RectI old_dmg = live_data_.dock.DamageRect(wa);
                int delta = dock_bar_resize_start_y_ - y; // Bottom: upward = larger
                if (state_.settings.dock_position == 1) {
                    delta = x - dock_bar_resize_start_x_; // Left: rightward = larger
                } else if (state_.settings.dock_position == 2) {
                    delta = dock_bar_resize_start_x_ - x; // Right: leftward = larger
                }
                const uint8_t next_sz = static_cast<uint8_t>(std::clamp(static_cast<int>(dock_bar_resize_start_size_) + delta / 3, 36, 64));
                if (next_sz != state_.settings.dock_icon_size) {
                    state_.settings.dock_icon_size = next_sz;
                    live_data_.dock.ComputeGeometry(wa, state_.settings, -1.0f, 0.0f, NowAnimMs());
                    InvalidateDockBar(old_dmg);
                }
                return 0;
            }

            if (dock_sys_pressed_) {
                if ((wp & MK_LBUTTON) != 0) UpdateDockSysPress(x, y);
                return 0;
            }

            if (dock_badge_press_ && (wp & MK_LBUTTON) != 0 && UpdateDockBadgeDrag(x, y)) return 0;

            if (dock_bar_pressed_idx_ >= 0) {
                if ((wp & MK_LBUTTON) != 0) {
                    const int dist = std::abs(x - dock_bar_press_pt_.x) + std::abs(y - dock_bar_press_pt_.y);
                    if (!interaction_.dock_bar_drag.active && dist >= 8 &&
                        static_cast<size_t>(dock_bar_pressed_idx_) < live_data_.dock.items.size()) {
                        const auto& pressed_item = live_data_.dock.items[static_cast<size_t>(dock_bar_pressed_idx_)];
                        const bool draggable = (pressed_item.kind == render::DockBarItemKind::App) ||
                            (pressed_item.kind == render::DockBarItemKind::Folder &&
                             pressed_item.pinned && pressed_item.key != L"special:downloads");
                        if (draggable) {
                            interaction_.dock_bar_drag.active = true;
                            interaction_.dock_bar_drag.source_index = dock_bar_pressed_idx_;
                            interaction_.dock_bar_drag.source_key = pressed_item.key;
                            interaction_.dock_bar_tooltip_alpha = 0.0f;
                            interaction_.dock_bar_tooltip_index = -1;
                            StartAnimClock();
                        }
                    }
                    if (interaction_.dock_bar_drag.active) {
                        const model::RectI wa = DockWorkAreaClient();
                        const model::RectI before_dmg = live_data_.dock.DamageRect(wa);
                        interaction_.dock_bar_drag.cursor_x = static_cast<float>(x);
                        interaction_.dock_bar_drag.cursor_y = static_cast<float>(y);
                        const float pull_dist = live_data_.dock.effective_base_icon * 1.15f;
                        if (state_.settings.dock_position == 1) {
                            interaction_.dock_bar_drag.drag_out = (static_cast<float>(x) > live_data_.dock.pill_rect.right + pull_dist);
                        } else if (state_.settings.dock_position == 2) {
                            interaction_.dock_bar_drag.drag_out = (static_cast<float>(x) < live_data_.dock.pill_rect.left - pull_dist);
                        } else {
                            interaction_.dock_bar_drag.drag_out = (static_cast<float>(y) < live_data_.dock.pill_rect.top - pull_dist);
                        }
                        live_data_.dock.ComputeGeometry(wa, state_.settings, -1.0f, 0.0f, NowAnimMs(),
                                                        &interaction_.dock_bar_drag, 0.016f);
                        StartAnimClock();
                        InvalidateDockBar(before_dmg);
                        renderer_.InvalidateAll();
                    }
                }
                // Keep icon anchored while pressed so fisheye drift cannot break click release.
                return 0;
            }

            UpdateGroupHoverAt(x, y, true, GetTickCount64());
            if (group_drag_session_.Pending()) {
                if ((wp & MK_LBUTTON) != 0) UpdateGroupDrag(x, y, GetTickCount64());
                return 0;
            }

            const bool was_item_drag = interaction_.dragging_items;
            // Start internal item drag ghost (.dghost) after >= 6px threshold
            if (pending_item_drag_ && (wp & MK_LBUTTON) != 0 &&
                pulse::desktop::interaction::DragStarted(drag_start_pt_, {x, y})) {
                pending_item_drag_ = false;
                if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
                    if (GetCapture() == hwnd) ReleaseCapture();
                    std::vector<std::wstring> drag_paths(interaction_.selected_paths.begin(),
                                                         interaction_.selected_paths.end());
                    overlays::DesktopDropManager::StartFileDragOut(drag_paths, DROPEFFECT_COPY | DROPEFFECT_MOVE);
                    return 0;
                }
                interaction_.dragging_items = true;
                interaction_.drag_item_count = interaction_.selected_paths.size();
                interaction_.drag_primary_ext.clear();
                interaction_.drag_primary_folder = false;
                for (const auto& it : state_.items) {
                    if (it.path == interaction_.focused_path || interaction_.selected_paths.contains(it.path)) {
                        interaction_.drag_primary_ext = it.extension.empty() ? it.name : it.extension;
                        interaction_.drag_primary_folder = it.is_folder;
                        break;
                    }
                }
            }

            if (interaction_.dragging_items) {
                const POINT screen = mount_.ClientDipToScreenPx(POINT{x, y});
                if ((wp & MK_LBUTTON) != 0 && overlays::DesktopDropManager::IsExternalDragWindow(
                        hwnd, WindowFromPoint(screen))) {
                    const std::vector<std::wstring> paths(interaction_.selected_paths.begin(),
                                                          interaction_.selected_paths.end());
                    interaction_.dragging_items = false;
                    interaction_.drag_item_count = 0;
                    interaction_.drop_target_group_id.clear();
                    interaction_.drop_insert_caret = {};
                    drop_insert_index_.reset();
                    DisarmDragPageFlip();
                    interaction_.drop_target_tile_id.clear();
                    renderer_.InvalidateAll();
                    // OLE owns capture and the release event from here. Clear the
                    // internal target first so cancellation cannot commit a move.
                    releasing_capture_ = true;
                    if (GetCapture() == hwnd) ReleaseCapture();
                    releasing_capture_ = false;
                    overlays::DesktopDropManager::StartFileDragOut(paths, DROPEFFECT_COPY | DROPEFFECT_MOVE);
                    return 0;
                }
                const auto previous_preview = interaction_.drag_item_preview_rect;
                const auto previous_group = interaction_.drop_target_group_id;
                const auto previous_tile = interaction_.drop_target_tile_id;
                const auto previous_caret = interaction_.drop_insert_caret;
                const bool from_dock = interaction_.drop_target_dock != 0 || interaction_.drop_hint_visible;
                UpdateItemDragTarget(x, y);
                if (interaction_.drop_target_dock != 0) {
                    renderer_.InvalidateAll();
                    return 0;
                }
                // Like group drags, union old and new bounds; target changes can affect whole cards.
                if (!was_item_drag || from_dock || previous_group != interaction_.drop_target_group_id ||
                    previous_tile != interaction_.drop_target_tile_id || renderer_.NativeAcrylicVisualCount() > 0) {
                    renderer_.InvalidateAll();
                } else {
                    model::DragDamageSnapshot before, after;
                    before.preview = previous_preview;
                    after.preview = interaction_.drag_item_preview_rect;
                    if (previous_caret != interaction_.drop_insert_caret) {
                        before.frames.push_back(previous_caret);
                        after.frames.push_back(interaction_.drop_insert_caret);
                    }
                    const auto dirty = model::ComputeDragDamage(before, after);
                    if (!dirty.empty()) renderer_.InvalidateRect(dirty);
                }
                return 0;
            }

            // A refreshed tile list can invalidate the pressed index before movement.
            if (pending_tile_idx_ && *pending_tile_idx_ >= state_.tiles.size()) {
                pending_tile_idx_.reset();
                KillTimer(hwnd, kTimerLongPress);
                ReleaseTilePress();
            }
            // Start live tile drag ONLY when cursor moves >= 6px from press!
            if (pending_tile_idx_ && (wp & MK_LBUTTON) != 0 && !tile_long_pressed_ &&
                pulse::desktop::interaction::DragStarted(drag_start_pt_, {x, y})) {
                KillTimer(hwnd, kTimerLongPress);
                ReleaseTilePress();
                const auto& picked = state_.tiles[*pending_tile_idx_];
                tile_springs_.Cancel(picked.id);
                interaction_.tile_anim_positions.erase(picked.id);
                drag_tile_undo_snapshot_ = state_;
                dragging_tile_idx_ = *pending_tile_idx_;
                tile_drag_session_.Begin(state_.tiles, *dragging_tile_idx_, TileDragWorkAreaClient(drag_start_pt_),
                                         tile_board_rect_, CurrentGroupFrames());
                pending_tile_idx_.reset();
                const auto& t = state_.tiles[*dragging_tile_idx_];
                const model::RectI start_rc = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                const D2D1_RECT_F start_rf = D2D1::RectF(static_cast<float>(start_rc.x), static_cast<float>(start_rc.y),
                                                         static_cast<float>(start_rc.right()), static_cast<float>(start_rc.bottom()));
                tile_ghost_.StartAt(start_rc, render::TileCornerRadiusDip(t, start_rf));
                if (dock_target_hover_ && dock_target_tile_id_ == t.id) {
                    dock_target_hover_ = false;
                    dock_target_hovered_idx_ = -1;
                }
                interaction_.dragging_tile = true;
                interaction_.dragging_tile_id = t.id;
                interaction_.drag_tile_preview_rect = tile_ghost_.CurrentRect();
                interaction_.drag_tile_valid = true;
                interaction_.drag_tile_merge_armed = false;
                StartAnimClock();
            }

            if (resizing_tile_idx_ && *resizing_tile_idx_ < state_.tiles.size()) {
                const auto before = CaptureDragDamage();
                const int dx = x - drag_start_pt_.x;
                const int dy = y - drag_start_pt_.y;
                const int want_w = (resizing_tile_zone_ == render::TileResizeZone::Right ||
                                    resizing_tile_zone_ == render::TileResizeZone::BottomRight)
                    ? (resize_tile_start_rect_.w + dx)
                    : resize_tile_start_rect_.w;
                const int want_h = (resizing_tile_zone_ == render::TileResizeZone::Bottom ||
                                    resizing_tile_zone_ == render::TileResizeZone::BottomRight)
                    ? (resize_tile_start_rect_.h + dy)
                    : resize_tile_start_rect_.h;
                model::ResizeTileFreeInteractive(state_.tiles, *resizing_tile_idx_, want_w, want_h,
                                                 PrimaryWorkAreaClient(), tile_board_rect_, CurrentGroupFrames());
                InvalidateDragDamage(before);
                return 0;
            }

            if (dragging_tile_idx_) {
                UpdateTileDrag(x, y);
                return 0;
            }

            if (interaction_.marquee_active) {
                const int x0 = std::min(drag_start_pt_.x, x);
                const int y0 = std::min(drag_start_pt_.y, y);
                interaction_.marquee_rect = {x0, y0, std::abs(x - drag_start_pt_.x), std::abs(y - drag_start_pt_.y)};
                interaction_.selected_paths = marquee_base_selection_;

                const model::PointI cm = model::IconCellMetrics(state_.settings.icon_size);
                std::unordered_set<size_t> claimed;
                for (size_t ai = 0; ai < state_.items.size(); ++ai)
                    if (state_.items[ai].in_apps_tile) claimed.insert(ai);
                if (state_.settings.organize_enabled) {
                    for (size_t gi = 0; gi < group_views_.size() && gi < state_.groups.size(); ++gi) {
                        const auto& gv = group_views_[gi];
                        for (size_t idx : gv.member_item_indices) claimed.insert(idx);
                        if (!gv.expanded || gv.frame.empty()) continue;
                        for (size_t ci = 0; ci < gv.visible_item_indices.size(); ++ci) {
                            const model::RectI cr = model::GroupItemRect(gv, ci);
                            if (interaction_.marquee_rect.intersects(cr)) {
                                interaction_.selected_paths.insert(state_.items[gv.visible_item_indices[ci]].path);
                            }
                        }
                    }
                }
                const int lw = std::max(model::kLooseCellW, cm.x + 6);
                const int lh = std::max(model::kLooseCellH, cm.y + 6);
                for (size_t i = 0; i < state_.items.size(); ++i) {
                    if (claimed.contains(i)) continue;
                    const auto& it = state_.items[i];
                    if (it.hidden_by_mapped_group || !it.mapped_owner_group_id.empty()) continue;
                    if (state_.settings.organize_enabled && !it.force_loose && !it.pinned_group_id.empty()) continue;
                    const model::RectI cr{it.loose_pos.x, it.loose_pos.y, lw, lh};
                    if (interaction_.marquee_rect.intersects(cr)) {
                        interaction_.selected_paths.insert(it.path);
                    }
                }
                renderer_.InvalidateAll();
                return 0;
            }

            // Hover state update (invalidates ONLY when hover target actually changes!)
            std::wstring new_hover_path;
            if (auto hit = HitTestItem(x, y)) {
                new_hover_path = state_.items[*hit].path;
            }
            std::string new_hover_grp;
            render::GroupHeaderHitZone new_hover_zone = render::GroupHeaderHitZone::None;
            int new_hover_dot = -1;
            const bool focus_scene = (state_.settings.active_scene == model::DesktopScene::Focus);
            for (const size_t i : GroupHitOrder()) {
                if (group_views_[i].frame.contains(x, y)) {
                    new_hover_grp = state_.groups[i].id;
                    new_hover_zone = renderer_.HitTestGroupCard(
                        state_.groups[i], group_views_[i], focus_scene,
                        interaction_.cleanable_installer_bytes, true, x, y);
                    if (new_hover_zone == render::GroupHeaderHitZone::FooterPagerDots) {
                        new_hover_dot = renderer_.HitTestGroupFooterDot(group_views_[i], x, y);
                    }
                    break;
                }
            }
            std::string new_hover_tile;
            int new_todo = -1;
            int new_tile_row = -1;
            int new_widget_btn = -1;
            bool new_tile_action = false;
            bool new_tile_edit_btn = false;
            render::TileResizeZone new_tile_resize = render::TileResizeZone::None;
            int new_tile_hdr_btn = 0;
            // Bottom-center Liquid Glass Dock bar hover, bottom-edge wake, and fisheye magnification tracking
            if (state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                state_.settings.active_scene != model::DesktopScene::Present &&
                !dragging_tile_idx_ && !resizing_tile_idx_ && !group_drag_session_.Active() &&
                !interaction_.marquee_active && !interaction_.dragging_items) {
                const model::RectI wa_dock = DockWorkAreaClient();
                const bool edge_wake = (state_.settings.dock_position == 1) ? (x <= wa_dock.x + 12)
                                     : (state_.settings.dock_position == 2) ? (x >= wa_dock.right() - 12)
                                                                            : (y >= wa_dock.bottom() - 12);
                if (state_.settings.dock_hide_mode != 0 && dock_bar_should_hide_ && edge_wake) {
                    dock_bar_should_hide_ = false;
                    dock_bar_last_reveal_touch_ms_ = NowAnimMs();
                    StartAnimClock();
                }
                const bool over_dock = (dock_bar_reveal_ > 0.35f) && live_data_.dock.HitTestBar(
                    static_cast<float>(x), static_cast<float>(y), dock_bar_pointer_inside_);
                if (over_dock) {
                    const int previous_icon = dock_bar_hovered_idx_;
                    const float previous_axis = dock_bar_target_x_;
                    const bool fresh = !dock_bar_pointer_inside_ || (!live_data_.dock.flow_style && dock_bar_hover_presence_ < 0.02f);
                    dock_bar_pointer_inside_ = true;
                    dock_bar_should_hide_ = false;
                    dock_bar_last_reveal_touch_ms_ = NowAnimMs();
                    const auto* sys_slot = live_data_.dock.HitTestSysSlot(static_cast<float>(x), static_cast<float>(y));
                    const bool in_sys = (sys_slot != nullptr) ||
                                        live_data_.dock.IsPointInSysArea(static_cast<float>(x), static_cast<float>(y));
                    const auto new_sys_kind = sys_slot ? sys_slot->kind : render::DockSysSlotKind::None;
                    const int new_sys_tray = sys_slot ? sys_slot->tray_index : -1;
                    const bool sys_changed = (new_sys_kind != interaction_.dock_sys_hovered_kind ||
                                              new_sys_tray != interaction_.dock_sys_hovered_tray_idx);
                    interaction_.dock_sys_hovered_kind = new_sys_kind;
                    interaction_.dock_sys_hovered_tray_idx = new_sys_tray;
                    dock_bar_sys_hover_ = in_sys;
                    if (in_sys) {
                        dock_bar_hovered_idx_ = -1;
                        dock_bar_divider_hover_ = false;
                        if (sys_changed) InvalidateDockBar();
                    } else {
                        const float cursor_axis = live_data_.dock.IsVertical() ? static_cast<float>(y) : static_cast<float>(x);
                        dock_bar_target_x_ = cursor_axis;
                        if (fresh) dock_bar_smooth_x_ = cursor_axis;
                        dock_bar_hovered_idx_ = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
                        dock_bar_divider_hover_ = (live_data_.dock.HitTestDivider(static_cast<float>(x), static_cast<float>(y)) >= 0);
                        if (sys_changed) InvalidateDockBar();
                    }
                    interaction_.dock_bar_hovered = true;
                    if (HasActiveDockBarMotion(dock_bar_last_reveal_touch_ms_)) {
                        StartDockInputClock(fresh);
                        // Crossing icons changes the magnification target. Share the queued
                        // tick with vsync instead of waiting another refresh under load.
                        const bool crossed = previous_icon >= 0 && dock_bar_hovered_idx_ >= 0 &&
                            previous_icon != dock_bar_hovered_idx_ && previous_axis != dock_bar_target_x_;
                        const bool new_target = crossed && (live_data_.dock.flow_style || state_.settings.dock_magnification);
                        const double since_frame = dock_bar_last_reveal_touch_ms_ - last_motion_ms_;
                        // In an expanded row, the pointer can move between titles without
                        // hitting an icon. Bound the fallback only while the axis is moving.
                        const bool flow_move = live_data_.dock.flow_style && previous_axis != dock_bar_target_x_;
                        if (vsync_active_.load() && (new_target || since_frame >= (flow_move ? 16.0 : 32.0)))
                            QueueAnimationFrame(hwnd);
                    }
                } else if (dock_bar_pointer_inside_) {
                    dock_bar_pointer_inside_ = false;
                    dock_bar_sys_hover_ = false;
                    dock_bar_hovered_idx_ = -1;
                    dock_bar_divider_hover_ = false;
                    dock_bar_last_reveal_touch_ms_ = NowAnimMs();
                    interaction_.dock_bar_hovered = false;
                    interaction_.dock_sys_hovered_kind = render::DockSysSlotKind::None;
                    interaction_.dock_sys_hovered_tray_idx = -1;
                    StartAnimClock();
                }
            } else if (dock_bar_pointer_inside_) {
                dock_bar_pointer_inside_ = false;
                dock_bar_sys_hover_ = false;
                dock_bar_hovered_idx_ = -1;
                dock_bar_divider_hover_ = false;
                interaction_.dock_bar_hovered = false;
                interaction_.dock_sys_hovered_kind = render::DockSysSlotKind::None;
                interaction_.dock_sys_hovered_tray_idx = -1;
                StartAnimClock();
            }


            if (dock_bar_pointer_inside_ || dock_preview_hover_.NeedsTick())
                TickDockPreview(GetTickCount64());
            else
                dock_preview_hover_.Reset(); // release click suppression once the pointer leaves the Dock
            if (dock_bar_pointer_inside_ || IsWindowVisible(dock_name_tip_.Hwnd()))
                SyncDockNameTip(DockTipRefresh::Motion);

            if (dock_target_hover_ && !state_.settings.tiles_enabled) {
                dock_target_hover_ = false;
                dock_target_hovered_idx_ = -1;
            }
            if (state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
                const model::RectI hdr_anchor = !tile_board_rect_.empty()
                    ? tile_board_rect_
                    : render::DesktopRenderer::ComputeBoardRectFallback(PrimaryWorkAreaClient(), true);
                if (interaction_.tile_edit_mode && !hdr_anchor.empty()) {
                    if (render::DesktopRenderer::TileHeaderAddWidgetRect(hdr_anchor).contains(x, y)) {
                        new_tile_hdr_btn = 1;
                    } else if (render::DesktopRenderer::TileHeaderDoneRect(hdr_anchor).contains(x, y)) {
                        new_tile_hdr_btn = 2;
                    }
                }
                bool hit_dock = false;
                for (const auto& t : state_.tiles) {
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    if (tr.contains(x, y)) {
                        new_hover_tile = t.id;
                        new_tile_resize = render::DesktopRenderer::HitTestTileResize(t, tr, x, y);
                        if (!interaction_.tile_edit_mode && new_tile_resize == render::TileResizeZone::None) {
                            const D2D1_RECT_F trf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                                static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                            const D2D1_RECT_F eb = render::DesktopRenderer::TileEditButtonRect(trf, t.size.cols == 1);
                            if (x >= eb.left && x < eb.right && y >= eb.top && y < eb.bottom) {
                                new_tile_edit_btn = true;
                            } else {
                                const int app = AppCellAt(t, tr, x, y);
                                if (app >= 0) new_hover_path = state_.items[AppsInTile()[static_cast<size_t>(app)]].path;
                                const auto tv_kind = model::ActiveTileView(t).kind;
                                if (tv_kind == model::TileKind::Apps && t.size.cols >= 2) {
                                    hit_dock = true;
                                    const bool fresh_enter = !dock_target_hover_ ||
                                        dock_target_tile_id_ != t.id ||
                                        interaction_.dock_hover_presence < 0.02f;
                                    dock_target_hover_ = true;
                                    dock_target_tile_id_ = t.id;
                                    dock_target_cursor_x_ = static_cast<float>(x);
                                    dock_target_cursor_y_ = static_cast<float>(y);
                                    dock_target_hovered_idx_ = app;
                                    if (fresh_enter) {
                                        interaction_.dock_anim_tile_id = t.id;
                                        interaction_.dock_smooth_cursor_x = static_cast<float>(x);
                                        interaction_.dock_cursor_y = static_cast<float>(y);
                                    }
                                    StartAnimClock();
                                } else if (tv_kind == model::TileKind::Pomodoro) {
                                    new_widget_btn = render::DesktopRenderer::HitTestPomodoroButton(
                                        t, trf, static_cast<float>(x), static_cast<float>(y));
                                } else if (tv_kind == model::TileKind::MediaPlayer) {
                                    new_widget_btn = render::DesktopRenderer::HitTestMediaButton(
                                        t, trf, static_cast<float>(x), static_cast<float>(y));
                                }
                                new_todo = TodoRowAt(t, tr, x, y);
                                if (new_todo < 0 && IsTodoAddButtonAt(t, tr, x, y)) {
                                    new_tile_action = true;
                                }
                                new_tile_row = ListTileRowAt(t, tr, x, y);
                            }
                        }
                        break;
                    }
                }
                if (!hit_dock && dock_target_hover_) {
                    dock_target_hover_ = false;
                    dock_target_hovered_idx_ = -1;
                    StartAnimClock();
                }
            } else if (dock_target_hover_) {
                dock_target_hover_ = false;
                dock_target_hovered_idx_ = -1;
                StartAnimClock();
            }
            auto invalidate_hover_tiles = [&] {
                for (const auto& tile : state_.tiles) {
                    if (tile.id != interaction_.hovered_tile_id && tile.id != new_hover_tile) continue;
                    const auto r = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, tile);
                    renderer_.InvalidateRect({r.x - 20, r.y - 20, r.w + 40, r.h + 40});
                }
            };
            if (new_todo != interaction_.hovered_todo_index ||
                new_tile_row != interaction_.hovered_tile_row ||
                new_widget_btn != interaction_.hovered_widget_btn ||
                new_tile_action != interaction_.hovered_tile_action ||
                new_tile_edit_btn != interaction_.hovered_tile_edit_btn ||
                new_tile_resize != interaction_.hovered_tile_resize ||
                new_tile_hdr_btn != interaction_.hovered_tile_header_btn) {
                interaction_.hovered_todo_index = new_todo;
                interaction_.hovered_tile_row = new_tile_row;
                interaction_.hovered_widget_btn = new_widget_btn;
                interaction_.hovered_tile_action = new_tile_action;
                interaction_.hovered_tile_edit_btn = new_tile_edit_btn;
                interaction_.hovered_tile_resize = new_tile_resize;
                interaction_.hovered_tile_header_btn = new_tile_hdr_btn;
                invalidate_hover_tiles();
            }

            auto invalidate_group_by_id = [&](const std::string& gid) {
                if (gid.empty()) return;
                for (size_t i = 0; i < group_views_.size() && i < state_.groups.size(); ++i) {
                    if (state_.groups[i].id != gid) continue;
                    model::RectI f = group_views_[i].frame;
                    if (!group_views_[i].expanded) {
                        f.h = model::kGroupHeaderHeight;
                    }
                    renderer_.InvalidateRect({f.x - 20, f.y - 20, f.w + 40, f.h + 40});
                    break;
                }
            };
            auto invalidate_item_by_path = [&](const std::wstring& path) {
                if (path.empty()) return;
                const model::PointI cm = model::IconCellMetrics(state_.settings.icon_size);
                const int lw = std::max(model::kLooseCellW, cm.x + 6);
                const int lh = std::max(model::kLooseCellH, cm.y + 6);
                for (const auto& it : state_.items) {
                    if (it.path != path) continue;
                    renderer_.InvalidateRect({it.loose_pos.x - 8, it.loose_pos.y - 8, lw + 16, lh + 16});
                    break;
                }
                for (size_t i = 0; i < group_views_.size() && i < state_.groups.size(); ++i) {
                    const auto& gv = group_views_[i];
                    for (size_t idx : gv.visible_item_indices) {
                        if (idx < state_.items.size() && state_.items[idx].path == path) {
                            const auto& f = gv.frame;
                            renderer_.InvalidateRect({f.x - 20, f.y - 20, f.w + 40, f.h + 40});
                            return;
                        }
                    }
                }
            };

            if (new_hover_path != interaction_.hovered_path ||
                new_hover_grp != interaction_.hovered_group_id ||
                new_hover_zone != interaction_.hovered_group_zone ||
                new_hover_dot != interaction_.hovered_group_dot ||
                new_hover_tile != interaction_.hovered_tile_id) {
                if (new_hover_path != interaction_.hovered_path) {
                    invalidate_item_by_path(interaction_.hovered_path);
                    invalidate_item_by_path(new_hover_path);
                }
                if (new_hover_grp != interaction_.hovered_group_id ||
                    new_hover_zone != interaction_.hovered_group_zone ||
                    new_hover_dot != interaction_.hovered_group_dot) {
                    invalidate_group_by_id(interaction_.hovered_group_id);
                    invalidate_group_by_id(new_hover_grp);
                }
                if (new_hover_tile != interaction_.hovered_tile_id) {
                    invalidate_hover_tiles();
                }
                interaction_.hovered_path = std::move(new_hover_path);
                interaction_.hovered_group_id = std::move(new_hover_grp);
                interaction_.hovered_group_zone = new_hover_zone;
                interaction_.hovered_group_dot = new_hover_dot;
                interaction_.hovered_tile_id = std::move(new_hover_tile);
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            dock_name_tip_.Hide();
            CancelHoverPreview();
            handled = true;
            tracking_mouse_leave_ = false;
            interaction_.cursor_inside = false;
            if (dock_target_hover_) {
                dock_target_hover_ = false;
                dock_target_hovered_idx_ = -1;
                StartAnimClock();
            }
            if (dock_bar_pointer_inside_ && dock_bar_pressed_idx_ < 0 &&
                !interaction_.dock_bar_drag.active && !dock_bar_resizing_) {
                dock_bar_pointer_inside_ = false;
                dock_bar_sys_hover_ = false;
                dock_bar_hovered_idx_ = -1;
                dock_bar_divider_hover_ = false;
                interaction_.dock_bar_hovered = false;
                interaction_.dock_sys_hovered_kind = render::DockSysSlotKind::None;
                interaction_.dock_sys_hovered_tray_idx = -1;
                StartAnimClock();
            }
            if (dock_preview_hover_.NeedsTick()) TickDockPreview(GetTickCount64());
            else if (!dock_bar_pointer_inside_) dock_preview_hover_.Reset();

            return 0;
        }

        case WM_LBUTTONUP: {
            handled = true;
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            pending_item_drag_ = false;
            releasing_capture_ = true;
            if (GetCapture() == hwnd) ReleaseCapture();
            releasing_capture_ = false;

            if (dock_bar_resizing_) {
                dock_bar_resizing_ = false;
                RecomputeLayout();
                SaveModel();
                renderer_.InvalidateAll();
                return 0;
            }
            if (dock_sys_pressed_) {
                FinishDockSysPress(x, y);
                return 0;
            }
            const bool tapped_badge = dock_badge_press_;   // a press on the badge that was not pulled: the icon's click
            if (dock_badge_press_ && EndDockBadgeDrag()) return 0;
            if (dock_bar_pressed_idx_ >= 0) {
                const int prev = dock_bar_pressed_idx_;
                const std::wstring prev_key = dock_bar_pressed_key_;
                const model::PointI press_pt = dock_bar_press_pt_;
                if (live_data_.dock.flow_style && !interaction_.dock_bar_drag.active) {
                    auto& feedback = live_data_.dock.flow_feedback;
                    feedback.released = prev;
                    feedback.released_ms = interaction_.dock_now_ms = NowAnimMs();
                    StartAnimClock();
                }
                dock_bar_pressed_idx_ = -1;
                dock_bar_pressed_key_.clear();
                interaction_.dock_bar_pressed_index = -1;

                if (interaction_.dock_bar_drag.active) {
                    const render::DockBarDragState finished = interaction_.dock_bar_drag;
                    interaction_.dock_bar_drag = {};
                    int src_idx = live_data_.dock.FindItemIndexByKey(finished.source_key);
                    if (src_idx < 0) src_idx = finished.source_index;
                    if (src_idx >= 0 && static_cast<size_t>(src_idx) < live_data_.dock.items.size()) {
                        const auto src_copy = live_data_.dock.items[static_cast<size_t>(src_idx)];
                        if (finished.drag_out && src_copy.pinned && src_copy.key != L"special:downloads") {
                            PinOrUnpinDockPath(src_copy.launch_path, false);
                            const double poof_ms = NowAnimMs();
                            live_data_.dock.TriggerPoof(static_cast<float>(x), static_cast<float>(y), poof_ms);
                            interaction_.dock_now_ms = poof_ms;
                            StartAnimClock();
                        } else if (!finished.drag_out && finished.target_pinned_slot >= 0 && !src_copy.launch_path.empty()) {
                            ReorderOrInsertDockPin(src_copy.launch_path, finished.target_pinned_slot);
                            if (!src_copy.pinned) {
                                ShowUndoToast(L"已固定到程序坞");
                            }
                        } else {
                            live_data_.dock.ComputeGeometry(DockWorkAreaClient(), state_.settings,
                                                            dock_bar_smooth_x_, dock_bar_hover_presence_, NowAnimMs());
                        }
                    }
                    renderer_.InvalidateAll();
                    return 0;
                }

                int resolved = live_data_.dock.FindItemIndexByKey(prev_key);
                if (resolved < 0) resolved = prev;
                const int hit = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
                const float move_dist = std::hypot(static_cast<float>(x - press_pt.x), static_cast<float>(y - press_pt.y));
                const bool in_bar = live_data_.dock.HitTestBar(static_cast<float>(x), static_cast<float>(y), true);
                InvalidateDockBar();
                if (resolved >= 0 && static_cast<size_t>(resolved) < live_data_.dock.items.size() &&
                    (hit == resolved || (move_dist <= 14.0f && (in_bar || tapped_badge)))) {
                    const bool shift_new = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    if (ctrl && !shift_new && ToggleDockAppMute(static_cast<size_t>(resolved))) return 0;
                    ActivateDockBarItem(static_cast<size_t>(resolved), shift_new);
                }
                return 0;
            }
            if (group_drag_session_.Pending()) {
                FinishGroupDrag(x, y);
                return 0;
            }

            if (interaction_.dragging_items) {
                const std::vector<std::wstring> paths(interaction_.selected_paths.begin(),
                                                      interaction_.selected_paths.end());
                // As for FinishGroupDrag, the button-up point is authoritative.
                UpdateItemDragTarget(x, y);
                const std::string dst_grp = interaction_.drop_target_group_id;
                const std::string dst_tile = interaction_.drop_target_tile_id;
                const int dst_dock = interaction_.drop_target_dock;
                const std::optional<size_t> dst_index = drop_insert_index_;
                interaction_.dragging_items = false;
                interaction_.drop_target_group_id.clear();
                interaction_.drop_insert_caret = {};
                drop_insert_index_.reset();
                DisarmDragPageFlip();
                interaction_.drop_target_tile_id.clear();
                interaction_.drop_target_dock = 0;
                interaction_.drop_hint_visible = false;

                if (dst_dock == 2) {
                    RecyclePathsWithUndoToast(paths);
                    renderer_.InvalidateAll();
                    return 0;
                }
                if (dst_dock == 3) {
                    DropPathsOnDockApp(dock_drop_key_, paths);
                    dock_drop_key_.clear();
                    renderer_.InvalidateAll();
                    return 0;
                }
                if (dst_dock == 1) {
                    // Non-destructive pin to Dock: original desktop icon / group membership stays untouched!
                    PinPathsToDock(paths);
                    renderer_.InvalidateAll();
                    return 0;
                }

                if (!dst_grp.empty()) {
                    std::wstring mapped_dst_dir;
                    for (const auto& g : state_.groups) {
                        if (g.id == dst_grp) {
                            mapped_dst_dir = g.mapped_folder_path;
                            break;
                        }
                    }
                    if (!mapped_dst_dir.empty()) {
                        PushUndo(L"移动到关联文件夹");
                        for (const auto& p : paths) {
                            MoveOrCopyToDirectoryCollisionSafe(p, mapped_dst_dir, false);
                        }
                        interaction_.selected_paths.clear();
                        RefreshDesktopItems();
                        RefreshHealthStats();
                        RecomputeLayout();
                        SaveModel();
                    } else {
                        DropItemsIntoGroup(dst_grp, paths, dst_index);
                    }
                } else if (!dst_tile.empty()) {
                    for (const auto& t : state_.tiles) {
                        if (t.id != dst_tile) continue;
                        const auto vk = model::ActiveTileView(t).kind;
                        if (vk == model::TileKind::StagingTray) StagePathsInTray(paths);
                        else if (vk == model::TileKind::RecycleBin) RecyclePathsWithUndoToast(paths);
                        else if (vk == model::TileKind::Apps) {
                            PushUndo(L"收进应用");
                            for (auto& it : state_.items) {
                                if (!it.is_shortcut || !interaction_.selected_paths.contains(it.path)) continue;
                                it.pinned_group_id = model::kAppsTileGroupId;
                                it.force_loose = false;
                            }
                            RecomputeLayout();
                            SaveModel();
                        }
                        break;
                    }
                } else {
                    PushUndo(L"放到桌面");
                    const auto drop = interaction_.drag_item_preview_rect;
                    const auto work = PrimaryWorkAreaClient();
                    const auto dest_keys = EvacuateMappedItemsToDesktop(paths);
                    // Pack additional icons inward at the right and bottom edges.
                    const int dx = drop.right() + 2 * drop.w > work.right() ? -drop.w : drop.w;
                    const int dy = drop.bottom() + drop.h > work.bottom() ? -drop.h : drop.h;
                    int idx = dest_keys.contains(NormalizeFolderKey(interaction_.focused_path)) ? 1 : 0;
                    for (auto& it : state_.items) {
                        if (!dest_keys.contains(NormalizeFolderKey(it.path))) continue;
                        const int slot = it.path == interaction_.focused_path ? 0 : idx++;
                        it.pinned_group_id.clear();
                        it.force_loose = true;
                        it.manual_loose_pos = true;
                        it.loose_pos = {drop.x + (slot % 3) * dx, drop.y + (slot / 3) * dy};
                    }
                    RecomputeLayout();
                    SaveModel();
                }
                renderer_.InvalidateAll();
                return 0;
            }

            // Tile click (< 6px without dragging!)
            KillTimer(hwnd, kTimerLongPress);
            ReleaseTilePress();
            if (pending_tile_idx_ && *pending_tile_idx_ < state_.tiles.size()) {
                const size_t ti = *pending_tile_idx_;
                pending_tile_idx_.reset();
                if (tile_long_pressed_) { tile_long_pressed_ = false; return 0; }
                const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, state_.tiles[ti]);
                if (!tr.contains(x, y)) return 0;
                if (interaction_.tile_edit_mode) {
                    // Editing: a tap opens the tile's menu (自定义磁贴, 大小, 叠放).
                    OpenTileMenu(ti, x, y);
                    return 0;
                }
                {
                    const D2D1_RECT_F trf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                        static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    const D2D1_RECT_F eb = render::DesktopRenderer::TileEditButtonRect(trf, state_.tiles[ti].size.cols == 1);
                    if (x >= eb.left && x < eb.right && y >= eb.top && y < eb.bottom) {
                        OpenTileMenu(ti, x, y, "sub:tile-custom");
                        return 0;
                    }
                }
                if (model::ActiveTileView(state_.tiles[ti]).kind == model::TileKind::RecycleBin &&
                    live_data_.recycle_bin.item_count > 0) {
                    const D2D1_RECT_F trf3 = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                         static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    const D2D1_RECT_F eb3 = render::DesktopRenderer::RecycleEmptyRect(trf3);
                    if (x >= eb3.left && x < eb3.right && y >= eb3.top && y < eb3.bottom) {
                        EmptyRecycleBinAsync();
                        return 0;
                    }
                }
                if (model::ActiveTileView(state_.tiles[ti]).kind == model::TileKind::Apps &&
                    state_.tiles[ti].size.cols >= 2) {
                    const D2D1_RECT_F drf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                        static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    const auto dlay = render::ComputeDockTileLayout(state_.tiles[ti], drf, AppsInTile().size(),
                                                                    MakeDockLayoutInput(state_.tiles[ti].id, NowAnimMs()));
                    if (dlay.single_row && dlay.pages > 1) {
                        const D2D1_RECT_F prev_btn = render::DockPagerArrowRect(drf, false);
                        const D2D1_RECT_F next_btn = render::DockPagerArrowRect(drf, true);
                        if (x >= prev_btn.left && x < prev_btn.right && y >= prev_btn.top && y < prev_btn.bottom) {
                            const int next = std::clamp(interaction_.apps_page - 1, 0, dlay.pages - 1);
                            if (next != interaction_.apps_page) { interaction_.apps_page = next; InvalidateDockTile(state_.tiles[ti].id); }
                            return 0;
                        }
                        if (x >= next_btn.left && x < next_btn.right && y >= next_btn.top && y < next_btn.bottom) {
                            const int next = std::clamp(interaction_.apps_page + 1, 0, dlay.pages - 1);
                            if (next != interaction_.apps_page) { interaction_.apps_page = next; InvalidateDockTile(state_.tiles[ti].id); }
                            return 0;
                        }
                    }
                }
                const int app = AppCellAt(state_.tiles[ti], tr, x, y);
                if (app >= 0) {
                    const auto& it = state_.items[AppsInTile()[static_cast<size_t>(app)]];
                    interaction_.dock_bounce_path = it.path;
                    interaction_.dock_bounce_start_ms = NowAnimMs();
                    interaction_.dock_now_ms = interaction_.dock_bounce_start_ms;
                    InvalidateDockTile(state_.tiles[ti].id);
                    StartAnimClock();
                    LaunchAsync(it.path);
                    return 0;
                }
                const int todo = TodoRowAt(state_.tiles[ti], tr, x, y);
                if (todo >= 0 && interaction_.hovered_todo_index == todo) {
                    const D2D1_RECT_F trf2 = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                         static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    const D2D1_RECT_F xb = render::DesktopRenderer::TodoDeleteRect(state_.tiles[ti], trf2, static_cast<size_t>(std::max(0, TodoDisplayRow(todo))));
                    if (x >= xb.left && x < xb.right && y >= xb.top && y < xb.bottom) {
                        PushUndo(L"删除待办");
                        state_.todos.erase(state_.todos.begin() + todo);
                        interaction_.hovered_todo_index = -1;
                        SaveModel();
                        ShowUndoToast(L"已删除待办");
                        renderer_.InvalidateAll();
                        return 0;
                    }
                }
                if (todo >= 0) {
                    state_.todos[static_cast<size_t>(todo)].done = !state_.todos[static_cast<size_t>(todo)].done;
                    SaveModel();
                    renderer_.InvalidateRect(tr);
                    return 0;
                }
                if (IsTodoAddButtonAt(state_.tiles[ti], tr, x, y)) {
                    std::wstring lines;
                    for (const auto& td : state_.todos) lines += td.text + L"\n";
                    OpenTileTextEditor(state_.tiles[ti], "@todos", lines);
                    return 0;
                }
                std::wstring row_path;
                bool row_is_folder = false, row_action = false;
                if (ListTileRowAt(state_.tiles[ti], tr, x, y, &row_path, &row_is_folder, &row_action) >= 0 && !row_path.empty()) {
                    if (row_action) RevealPath(row_path);
                    else if (row_is_folder) OpenPathInPulseOrShell(row_path, &tr);
                    else LaunchAsync(row_path);
                    return 0;
                }
                {
                    const auto tv_k = model::ActiveTileView(state_.tiles[ti]).kind;
                    const D2D1_RECT_F trf_btn = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                            static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                    if (tv_k == model::TileKind::Pomodoro) {
                        const int pbtn = render::DesktopRenderer::HitTestPomodoroButton(
                            state_.tiles[ti], trf_btn, static_cast<float>(x), static_cast<float>(y));
                        if (pbtn == 0) {
                            live_data_.pomodoro.Toggle();
                            renderer_.InvalidateRect(tr);
                            return 0;
                        } else if (pbtn == 1) {
                            live_data_.pomodoro.Reset();
                            renderer_.InvalidateRect(tr);
                            return 0;
                        } else if (pbtn == 2) {
                            live_data_.pomodoro.CyclePhase();
                            renderer_.InvalidateRect(tr);
                            return 0;
                        } else if (pbtn == 3) {
                            live_data_.pomodoro.SetPreset(live::PomodoroPhase::Focus, 25);
                            renderer_.InvalidateRect(tr);
                            return 0;
                        } else if (pbtn == 4) {
                            live_data_.pomodoro.SetPreset(live::PomodoroPhase::Focus, 45);
                            renderer_.InvalidateRect(tr);
                            return 0;
                        } else if (pbtn == 5) {
                            live_data_.pomodoro.SetPreset(live::PomodoroPhase::ShortBreak, live_data_.pomodoro.focus_minutes);
                            renderer_.InvalidateRect(tr);
                            return 0;
                        }
                    } else if (tv_k == model::TileKind::MediaPlayer) {
                        const int mbtn = render::DesktopRenderer::HitTestMediaButton(
                            state_.tiles[ti], trf_btn, static_cast<float>(x), static_cast<float>(y));
                        if (mbtn == 0) {
                            media_monitor_.SendCommand(live::MediaCommand::Previous);
                            return 0;
                        } else if (mbtn == 1) {
                            media_monitor_.SendCommand(live::MediaCommand::PlayPause);
                            return 0;
                        } else if (mbtn == 2) {
                            media_monitor_.SendCommand(live::MediaCommand::Next);
                            return 0;
                        }
                    }
                }
                ActivateTileClick(ti, tr);
                return 0;
            }
            pending_tile_idx_.reset();

            if (resizing_tile_idx_) {
                model::CommitTileRestOrigins(state_.tiles);
                resizing_tile_idx_.reset();
                resizing_tile_zone_ = render::TileResizeZone::None;
                interaction_.resizing_tile_id.clear();
                RecomputeLayout();
                SaveModel();
                renderer_.InvalidateAll();
            }
            if (dragging_tile_idx_) FinishTileDrag(x, y);

            if (interaction_.marquee_active) {
                interaction_.marquee_active = false;
                renderer_.InvalidateAll();
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            handled = true;
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);

            // Double-click on the Dock bar activates the clicked icon and never hides desktop icons.
            if (state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                state_.settings.active_scene != model::DesktopScene::Present &&
                live_data_.dock.HitTestBar(static_cast<float>(x), static_cast<float>(y), dock_bar_pointer_inside_)) {
                // The second press of a double-click on .dk-sys is a press of its own (a quick 中/英 twice).
                if (const auto* sys_slot = live_data_.dock.HitTestSysSlot(static_cast<float>(x), static_cast<float>(y))) {
                    const bool closes = overlays_.ActiveKind() == overlays::OverlayKind::DockSystemPanel &&
                                        interaction_.dock_sys_open_kind == sys_slot->kind &&
                                        (sys_slot->kind != render::DockSysSlotKind::PinnedTrayApp ||
                                         interaction_.dock_sys_open_tray_idx == sys_slot->tray_index);
                    overlays_.Dismiss();
                    BeginDockSysPress(*sys_slot, x, y, closes);
                    return 0;
                }
                if (live_data_.dock.IsPointInSysArea(static_cast<float>(x), static_cast<float>(y))) return 0;
                const int hit = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
                if (hit >= 0) {
                    const bool shift_new = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    if (ctrl && !shift_new && ToggleDockAppMute(static_cast<size_t>(hit))) return 0; // a second Ctrl+click
                    ActivateDockBarItem(static_cast<size_t>(hit), shift_new);
                }
                return 0;
            }

            // Double-click group header -> collapse / expand!
            if (state_.settings.organize_enabled && !state_.settings.icons_hidden &&
                state_.settings.active_scene != model::DesktopScene::Present) {
                for (const size_t i : GroupHitOrder()) {
                    const auto& gv = group_views_[i];
                    if (gv.frame.contains(x, y) && y < gv.frame.y + model::kGroupHeaderHeight) {
                        state_.groups[i].collapsed = !state_.groups[i].collapsed;
                        RecomputeLayout();
                        SaveModel();
                        renderer_.InvalidateAll();
                        return 0;
                    }
                    if (gv.frame.contains(x, y)) break;
                }
            }

            model::RectI cell_rc{};
            if (auto hit = HitTestItem(x, y, &cell_rc)) {
                const auto& it = state_.items[*hit];
                if (it.is_folder) {
                    OpenPathInPulseOrShell(it.path, &cell_rc);
                } else {
                    LaunchAsync(it.path);
                }
                return 0;
            }

            if (state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
                for (const auto& t : state_.tiles) {
                    if (render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t).contains(x, y)) {
                        return 0;
                    }
                }
            }

            if (state_.settings.active_scene == model::DesktopScene::Present) {
                state_.settings.active_scene = model::DesktopScene::Work;
                RecomputeLayout();
                SaveModel();
                SyncSettingsToPlugin();
                renderer_.InvalidateAll();
                return 0;
            }

            if (state_.settings.double_click_hide_icons) {
                state_.settings.icons_hidden = !state_.settings.icons_hidden;
            if (state_.settings.icons_hidden) CancelHoverPreview();
                SaveModel();
                SyncSettingsToPlugin();
                renderer_.InvalidateAll();
            }
            return 0;
        }

        case WM_CANCELMODE:
            CancelHoverPreview();
            if (pending_item_drag_ || interaction_.dragging_items) {
                CancelItemDrag();
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            if (dock_sys_pressed_ || live_data_.dock.sys_drag.active) CancelDockSysPress();
            if (dock_badge_press_) CancelDockBadgeDrag();
            if (dock_bar_pressed_idx_ >= 0 || interaction_.dock_bar_drag.active || dock_bar_resizing_) {
                dock_bar_pressed_idx_ = -1;
                dock_bar_pressed_key_.clear();
                dock_bar_resizing_ = false;
                interaction_.dock_bar_pressed_index = -1;
                interaction_.dock_bar_drag = {};
                live_data_.dock.ComputeGeometry(DockWorkAreaClient(), state_.settings,
                                                dock_bar_smooth_x_, dock_bar_hover_presence_, NowAnimMs());
                renderer_.InvalidateAll();
            }
            if (group_drag_session_.Pending()) {
                handled = true;
                CancelGroupDrag();
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            if (tile_drag_session_.Active()) {
                handled = true;
                CancelTileDrag();
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            return 0;
        case WM_CAPTURECHANGED:
            CancelHoverPreview();
            // Capture taken away mid-press or mid-drag (Alt+Tab, a dialog): cancel cleanly and restore layout state.
            ReleaseTilePress();
            if (!releasing_capture_) {
                bool need_recompute = false;
                if (dock_sys_pressed_ || live_data_.dock.sys_drag.active) CancelDockSysPress();
                if (dock_badge_press_) CancelDockBadgeDrag();
                if (dock_bar_pressed_idx_ >= 0 || interaction_.dock_bar_drag.active || dock_bar_resizing_) {
                    dock_bar_pressed_idx_ = -1;
                    dock_bar_pressed_key_.clear();
                    dock_bar_resizing_ = false;
                    interaction_.dock_bar_pressed_index = -1;
                    interaction_.dock_bar_drag = {};
                    need_recompute = true;
                }
                if (resizing_tile_idx_) {
                    resizing_tile_idx_.reset();
                    resizing_tile_zone_ = render::TileResizeZone::None;
                    interaction_.resizing_tile_id.clear();
                    model::CommitTileRestOrigins(state_.tiles);
                    need_recompute = true;
                }
                if (dragging_tile_idx_) {
                    CancelTileDrag(false);
                    need_recompute = true;
                }
                if (group_drag_session_.Pending()) CancelGroupDrag();
                pending_tile_idx_.reset();
                CancelItemDrag();
                interaction_.marquee_active = false;
                if (need_recompute) {
                    RecomputeLayout();
                    renderer_.InvalidateAll();
                }
            }
            break;

        case WM_MOUSEWHEEL: {
            // Over Dock Volume icon: scroll adjusts master volume ±2% + floating glass Volume OSD (1.2s)!
            POINT scr{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            const POINT c = mount_.ScreenPxToClientDip(scr);
            if (state_.settings.dock_enabled && state_.settings.dock_system_area &&
                !interaction_.side_drawer_open &&
                state_.settings.active_scene != model::DesktopScene::Present) {
                if (const auto* slot = live_data_.dock.HitTestSysSlot(static_cast<float>(c.x), static_cast<float>(c.y));
                    slot && slot->kind == render::DockSysSlotKind::Volume) {
                    handled = true;
                    const int step = (GET_WHEEL_DELTA_WPARAM(wp) > 0) ? 2 : -2;
                    int new_pct = std::clamp(live_data_.dock.sys_snap.volume_pct + step, 0, 100);
                    bool new_muted = (new_pct == 0);
                    live::StepMasterAudioVolume(step, new_pct, new_muted);
                    live_data_.dock.sys_snap.volume_pct = new_pct;
                    live_data_.dock.sys_snap.muted = new_muted;
                    overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                    overlays_.SetBeautifySettings(state_.settings);
                    overlays_.SetDockPanelLightInk(state_.settings.dark_mode);
                    overlays_.ShowDockVolumeOsd(DockWorkAreaScreen(), DockSysSlotScreenRect(*slot),
                                                state_.settings.dock_position, new_pct, new_muted, 1200);
                    InvalidateDockBar();
                    return 0;
                }
            }
            // Over a running app on the Dock, the wheel steps through its windows; over the player of
            // what plays now it sets that app's own volume instead.
            if (state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                state_.settings.active_scene != model::DesktopScene::Present &&
                live_data_.dock.HitTestBar(static_cast<float>(c.x), static_cast<float>(c.y), dock_bar_pointer_inside_)) {
                const int hit = live_data_.dock.HitTestItem(static_cast<float>(c.x), static_cast<float>(c.y));
                const bool page = live_data_.dock.HasAppOverflow() &&
                                  !live_data_.dock.IsPointInSysArea(static_cast<float>(c.x), static_cast<float>(c.y));
                if (page && (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT)) {
                    PageDockApps(GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1);
                    handled = true;
                    return 0;
                }
                if (hit >= 0 && StepNowPlayingVolume(static_cast<size_t>(hit), GET_WHEEL_DELTA_WPARAM(wp))) {
                    handled = true;
                    return 0;
                }
                if (hit >= 0 && StepPlayingAppVolume(static_cast<size_t>(hit), GET_WHEEL_DELTA_WPARAM(wp))) {
                    handled = true;
                    return 0;
                }
                if (hit >= 0 && CycleDockAppWindows(static_cast<size_t>(hit), GET_WHEEL_DELTA_WPARAM(wp))) {
                    handled = true;
                    return 0;
                }
                if (page) {
                    PageDockApps(GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1);
                    handled = true;
                    return 0;
                }
            }
            // Over a group card or tile stack, the wheel turns its pages.
            if (state_.settings.organize_enabled && !state_.settings.icons_hidden &&
                state_.settings.active_scene != model::DesktopScene::Present &&
                !interaction_.side_drawer_open && !overlays_.IsOpen()) {
                for (const size_t i : GroupHitOrder()) {
                    const auto& g = state_.groups[i];
                    const auto& gv = group_views_[i];
                    if (!gv.expanded || gv.page_count < 2 || !gv.frame.contains(c.x, c.y)) continue;
                    handled = true;
                    const uint64_t now = GetTickCount64();
                    if (wheel_group_id_ != g.id || (now - last_group_wheel_tick_) > 450) {
                        wheel_group_id_ = g.id;
                        wheel_group_accum_ = 0;
                    }
                    last_group_wheel_tick_ = now;
                    wheel_group_accum_ += GET_WHEEL_DELTA_WPARAM(wp);
                    int steps = 0;
                    while (wheel_group_accum_ <= -WHEEL_DELTA) {
                        ++steps;
                        wheel_group_accum_ += WHEEL_DELTA;
                    }
                    while (wheel_group_accum_ >= WHEEL_DELTA) {
                        --steps;
                        wheel_group_accum_ -= WHEEL_DELTA;
                    }
                    if (steps != 0) {
                        const int cur = std::clamp(gv.page_index, 0, gv.page_count - 1);
                        const int next = std::clamp(cur + steps, 0, gv.page_count - 1);
                        if (next != cur) {
                            interaction_.group_pages[g.id] = next;
                            RefreshGroupViews();
                            renderer_.InvalidateRect(gv.frame);
                        }
                    }
                    return 0;
                }
            }
            // Over the 应用 tile (not stacked) the wheel turns its pages.
            for (const auto& t : state_.tiles) {
                if (!t.stack.empty() || t.kind != model::TileKind::Apps) continue;
                const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                if (!tr.contains(c.x, c.y)) continue;
                const D2D1_RECT_F rf = D2D1::RectF(static_cast<float>(tr.x), static_cast<float>(tr.y),
                                                   static_cast<float>(tr.right()), static_cast<float>(tr.bottom()));
                const int pages = render::DesktopRenderer::AppsTilePaging(t, rf, AppsInTile().size()).pages;
                if (pages < 2) break;
                handled = true;
                const uint64_t now = GetTickCount64();
                if (now - last_wheel_tick_ < 220) return 0;
                last_wheel_tick_ = now;
                const int next = std::clamp(interaction_.apps_page + (GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1), 0, pages - 1);
                if (next != interaction_.apps_page) { interaction_.apps_page = next; InvalidateDockTile(t.id); }
                return 0;
            }
            for (auto& t : state_.tiles) {
                if (t.stack.size() < 2) continue;
                const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                if (!tr.contains(c.x, c.y)) continue;
                handled = true;
                const uint64_t now = GetTickCount64();
                if (now - last_wheel_tick_ < 280) return 0;
                last_wheel_tick_ = now;
                const int dir = GET_WHEEL_DELTA_WPARAM(wp) < 0 ? 1 : -1;
                const int n = static_cast<int>(t.stack.size());
                t.stack_index = ((t.stack_index + dir) % n + n) % n;
                SaveModel();
                renderer_.InvalidateRect(tr);
                return 0;
            }
            break;
        }

        case WM_RBUTTONUP: {
            CancelHoverPreview();
            handled = true;
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            POINT scr{x, y};
            mount_.ClientToScreenDip(&scr);

            // The count badge sits on the icon's corner, partly past the capsule: it is found before the bar is.
            const bool dock_can_press = state_.settings.dock_enabled && !interaction_.side_drawer_open &&
                                        state_.settings.active_scene != model::DesktopScene::Present;
            const bool on_badge = dock_can_press && BeginDockBadgePress(x, y);   // a click on the icon unless pulled
            if (dock_can_press &&
                (on_badge || live_data_.dock.HitTestBar(static_cast<float>(x), static_cast<float>(y), dock_bar_pointer_inside_))) {
                if (const auto* sys_slot = on_badge ? nullptr : live_data_.dock.HitTestSysSlot(static_cast<float>(x), static_cast<float>(y))) {
                    if (sys_slot->kind == render::DockSysSlotKind::Ime ||
                        sys_slot->kind == render::DockSysSlotKind::PinnedTrayApp) {
                        OpenDockSystemPanelForSlot(*sys_slot, /*right_click=*/true);
                        return 0;
                    }
                }
                const int hit = live_data_.dock.HitTestItem(static_cast<float>(x), static_cast<float>(y));
                OpenDockBarContextMenu(hit, scr);
                return 0;
            }

            overlays::ContextMenuSpec spec{};
            spec.screen_anchor = scr;
            spec.tag_palette = tag_palette_;
            spec.undo_label = (last_undo_is_ai_archive_ && !last_ai_archive_undo_.empty())
                                  ? std::wstring(L"AI 智能归档")
                                  : undo_.NextUndoLabel();
            spec.health_issue_count = cached_health_report_.issues.size();
            for (const auto& g : state_.groups) {
                spec.groups_list.push_back({g.id, g.title, g.icon_glyph});
            }

            std::string hit_grp_id;
            if (auto hit = HitTestItem(x, y, nullptr, &hit_grp_id)) {
                const auto& it = state_.items[*hit];
                if (!interaction_.selected_paths.contains(it.path)) {
                    interaction_.selected_paths.clear();
                    interaction_.selected_paths.insert(it.path);
                    interaction_.focused_path = it.path;
                    renderer_.InvalidateAll();
                }
                spec.target_kind = overlays::ContextMenuTargetKind::FileIcon;
                spec.target_path = it.path;
                spec.target_name = it.name;
                spec.target_is_folder = it.is_folder;
                spec.selected_count = interaction_.selected_paths.size();
                spec.item_in_tray = IsPathInTray(it.path);
                spec.current_group_id = hit_grp_id;
                spec.current_tag_id = it.tag_id;
                if (it.is_folder) {
                    const std::wstring item_key = NormalizeFolderKey(it.path);
                    for (const auto& g : state_.groups) {
                        if (!g.mapped_folder_path.empty() && NormalizeFolderKey(g.mapped_folder_path) == item_key) {
                            spec.target_folder_already_mapped = true;
                        }
                        if (!hit_grp_id.empty() && g.id == hit_grp_id && !g.rule.fallback_catch_all && g.mapped_folder_path.empty()) {
                            spec.current_group_can_map_folder = true;
                        }
                    }
                }
                overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                overlays_.OpenContextMenu(spec, state_.settings);
                pipe_.Send(ipc::MessageType::ShellMenuReq, ++next_req_id_,
                           "{\"background\":false,\"paths\":[" + ipc::JsonQuoteWide(spec.target_path) + "]}");
                return 0;
            }

            if (state_.settings.organize_enabled && !state_.settings.icons_hidden &&
                state_.settings.active_scene != model::DesktopScene::Present) {
                for (const size_t i : GroupHitOrder()) {
                    if (group_views_[i].frame.contains(x, y)) {
                        FillGroupContextMenuSpec(i, spec);
                        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                        overlays_.OpenContextMenu(spec, state_.settings);
                        return 0;
                    }
                }
            }

            if (state_.settings.tiles_enabled && !interaction_.side_drawer_open) {
                for (size_t ti = 0; ti < state_.tiles.size(); ++ti) {
                    const auto& t = state_.tiles[ti];
                    const model::RectI tr = render::DesktopRenderer::ComputeTileRectInline(tile_board_rect_, t);
                    if (!tr.contains(x, y)) continue;
                    // A shortcut in the 应用 tile: dedicated clean shortcut menu (打开 / 管理员运行 / 所在位置 / 放回桌面 / 固定 / 属性 / 删除).
                    const int app = interaction_.tile_edit_mode ? -1 : AppCellAt(t, tr, x, y);
                    if (app >= 0) {
                        const auto& it = state_.items[AppsInTile()[static_cast<size_t>(app)]];
                        interaction_.selected_paths = {it.path};
                        interaction_.focused_path = it.path;
                        spec.target_kind = overlays::ContextMenuTargetKind::AppTileShortcut;
                        spec.target_path = it.path;
                        spec.target_name = it.name;
                        spec.selected_count = 1;
                        spec.item_in_apps_tile = true;
                        overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
                        overlays_.OpenContextMenu(spec, state_.settings);
                        return 0;
                    }
                    OpenTileMenu(ti, x, y);
                    return 0;
                }
            }
            spec.widget_catalog = WidgetCatalog();
            spec.layout_snapshots = LayoutSnapshotMenuEntries();
            FillDesktopCommands(spec);

            spec.target_kind = overlays::ContextMenuTargetKind::BlankDesktop;
            spec.ai_organize_enabled = AiOrganizerEnabled();
            overlays_.SetAppearance(state_.settings.dark_mode, EffectiveAccentArgb());
            overlays_.OpenContextMenu(spec, state_.settings);
            const std::wstring desk = mount::ResolveKnownFolder(FOLDERID_Desktop);
            if (!desk.empty()) {
                pipe_.Send(ipc::MessageType::ShellMenuReq, ++next_req_id_,
                           "{\"background\":true,\"paths\":[" + ipc::JsonQuoteWide(desk) + "]}");
            }
            return 0;
        }

        case WM_KEYDOWN: {
            handled = true;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

            if (wp == VK_SPACE && !interaction_.focused_path.empty()) {
                OpenQuickLookForPath(interaction_.focused_path);
            } else if (wp == VK_F2 && !interaction_.focused_path.empty()) {
                StartInlineRenameForPath(interaction_.focused_path);
            } else if (wp == VK_F5) {
                RefreshDesktopItems();
                RefreshLiveTileData();
                RefreshHealthStats();
                RecomputeLayout();
                renderer_.InvalidateAll();
            } else if (wp == VK_RETURN && !interaction_.selected_paths.empty()) {
                for (const auto& p : interaction_.selected_paths) {
                    LaunchAsync(p);
                }
            } else if (wp == VK_DELETE && !interaction_.selected_paths.empty()) {
                std::vector<std::wstring> paths(interaction_.selected_paths.begin(),
                                                interaction_.selected_paths.end());
                interaction_.selected_paths.clear();
                RecyclePathsWithUndoToast(paths);
            } else if (ctrl && shift && wp == 'S' && !interaction_.selected_paths.empty()) {
                std::vector<std::wstring> paths(interaction_.selected_paths.begin(),
                                                interaction_.selected_paths.end());
                StagePathsInTray(paths);
            } else if (ctrl && shift && wp == 'N') {
                CreateNewDesktopEntry(true, L"新建文件夹");
            } else if (ctrl && shift && wp == 'G') {
                // 新建分组 (Ctrl+Shift+N stays 新建文件夹, as on the Windows desktop); selected files move in.
                std::vector<std::wstring> paths(interaction_.selected_paths.begin(), interaction_.selected_paths.end());
                if (paths.empty()) {
                    CreateNewGroupFromKeyboard();
                } else {
                    const model::RectI wa = PrimaryWorkAreaClient();
                    POINT screen{};
                    int gx = wa.x + 24, gy = wa.y + 24;
                    if (GetCursorPos(&screen)) {
                        const POINT client = mount_.ScreenPxToClientDip(screen);
                        if (wa.contains(client.x, client.y)) { gx = client.x; gy = client.y; }
                    }
                    CreateNewGroupNear(gx, gy, paths);
                }
            } else if (ctrl && shift && wp == 'C' && !interaction_.selected_paths.empty()) {
                std::wstring joined;
                for (const auto& p : interaction_.selected_paths) {
                    if (!joined.empty()) joined += L"\r\n";
                    joined += p;
                }
                CopyWideTextToClipboard(hwnd, joined);
                ShowUndoToast(L"已复制路径到剪贴板");
            } else if (ctrl && !shift && (wp == 'C' || wp == 'X') && !interaction_.selected_paths.empty()) {
                const std::vector<std::wstring> paths(interaction_.selected_paths.begin(), interaction_.selected_paths.end());
                CopyItemsToClipboard(hwnd, paths, wp == 'X');
            } else if (ctrl && shift && wp == 'A') {
                OpenAiOrganizeDrawer();
            } else if (ctrl && wp == 'F') {
                if (const std::string gid = GroupUnderCursor(); !gid.empty() && state_.settings.organize_enabled) {
                    BeginGroupFilter(gid);
                } else {
                    OpenSearchOverlay(L"");
                }
            } else if (ctrl && wp == 'A') {
                SelectAllInScope();
            } else if (ctrl && wp == 'Z') {
                CancelGroupDrag();
                CancelTileDrag();
                PerformUndo();
            } else if (ctrl && wp == 'Y') {
                CancelGroupDrag();
                CancelTileDrag();
                if (undo_.Redo(state_)) {
                    renderer_.ReloadWallpaper(state_.settings.wallpaper_preset, state_.settings.dark_mode);
                    SyncWatcherDirectories();
                    RefreshDesktopItems();
                    RefreshHealthStats();
                    RecomputeLayout();
                    SaveModel();
                    renderer_.InvalidateAll();
                }
            } else if (wp == VK_ESCAPE) {
                if (pending_item_drag_ || interaction_.dragging_items) {
                    CancelItemDrag();
                    if (GetCapture() == hwnd) ReleaseCapture();
                } else if (group_drag_session_.Pending()) {
                    CancelGroupDrag();
                    if (GetCapture() == hwnd) ReleaseCapture();
                } else if (tile_drag_session_.Active()) {
                    CancelTileDrag();
                    if (GetCapture() == hwnd) ReleaseCapture();
                } else if (overlays_.IsOpen()) {
                    overlays_.Dismiss();
                } else if (interaction_.tile_edit_mode) {
                    SetTileEditMode(false);
                } else if (state_.settings.active_scene != model::DesktopScene::Work) {
                    state_.settings.active_scene = model::DesktopScene::Work;
                    RecomputeLayout();
                    SaveModel();
                    SyncSettingsToPlugin();
                    renderer_.InvalidateAll();
                } else {
                    interaction_.search_highlight_query.clear();
                    interaction_.selected_paths.clear();
                    renderer_.InvalidateAll();
                }
            }
            return 0;
        }

        case WM_IME_STARTCOMPOSITION: {
            if (state_.settings.type_to_search && !overlays_.IsOpen() && !overlays_.IsInlineRenaming()) {
                if (HIMC imc = ImmGetContext(hwnd)) {
                    const RECT wa = PrimaryWorkAreaScreen();
                    POINT dip_pt{wa.left + ((wa.right - wa.left) - 540) / 2 + 42, wa.top + 132};
                    mount_.ScreenDipToClient(&dip_pt);
                    const float s = mount_.DipScale();
                    const POINT px_pt{
                        static_cast<LONG>(std::lround(static_cast<float>(dip_pt.x) * s)),
                        static_cast<LONG>(std::lround(static_cast<float>(dip_pt.y) * s)),
                    };
                    COMPOSITIONFORM cf{};
                    cf.dwStyle = CFS_POINT;
                    cf.ptCurrentPos = px_pt;
                    ImmSetCompositionWindow(imc, &cf);
                    CANDIDATEFORM cand{};
                    cand.dwStyle = CFS_CANDIDATEPOS;
                    cand.ptCurrentPos = POINT{px_pt.x, px_pt.y + static_cast<LONG>(std::lround(24.0f * s))};
                    ImmSetCandidateWindow(imc, &cand);
                    ImmReleaseContext(hwnd, imc);
                }
            }
            break;
        }

        case WM_CHAR: {
            const wchar_t ch = static_cast<wchar_t>(wp);
            if (state_.settings.type_to_search && ch > 0x20 && ch != 0x7F &&
                (GetKeyState(VK_CONTROL) & 0x8000) == 0 && !overlays_.IsInlineRenaming()) {
                handled = true;
                if (overlays_.ActiveKind() == overlays::OverlayKind::SearchPopup) {
                    overlays_.AppendSearchChar(ch);
                } else {
                    OpenSearchOverlay(std::wstring(1, ch));
                }
                return 0;
            }
            break;
        }

        case WM_DESTROY:
            PostQuitMessage(0);
            handled = true;
            return 0;

        default:
            break;
        }
        return 0;
    }

    std::wstring pipe_name_;
    DWORD parent_pid_ = 0;
    std::wstring instance_id_;
    HANDLE parent_proc_ = nullptr;
    host::HostSingleInstance single_instance_;
    UINT msg_host_takeover_ = 0;
    bool taken_over_ = false;
    bool model_saved_for_takeover_ = false;
    bool wts_registered_ = false;
    bool restore_on_exit_ = true;
    WORD last_clock_minute_ = 0xFFFFu;

    live::FlowWorkAreas flow_work_areas_;
    mount::DesktopMountHost mount_;
    pulse::desktop::refresh::GroupRefresh directory_refresh_;
    overlays::DesktopQuickAccess quick_access_;
    bool quick_hotkey_registered_ = false;
    bool quick_hotkey_conflict_ = false;
    pulse::desktop::LayoutProfileMonitor layout_monitor_;
    overlays::GroupRuleEditor rule_editor_;
    mount::DesktopFolderWatcher watcher_;
    host::LiveWallpaperWatcher live_watcher_;
    video::VideoWallpaperController video_ctrl_;
    HPOWERNOTIFY display_power_notify_ = nullptr;
    uint32_t video_accent_argb_ = 0;
    // Pulse's accent (its theme pack's, light or dark) from AppearanceSync; 0 until Pulse sends one.
    uint32_t pulse_accent_argb_ = 0;
    render::DesktopRenderer renderer_;
    std::unique_ptr<render::DesktopRenderer> preview_renderer_;  // 添加小组件 preview, only while the drawer is open
    overlays::DesktopOverlayController overlays_;
    overlays::DesktopDropManager drop_mgr_;
    ipc::AsyncPipeEndpoint pipe_;
    uint64_t next_req_id_ = 1;

    std::mutex ipc_mutex_;
    std::deque<ipc::Frame> ipc_inbox_;

    model::DesktopModelState state_{};
    model::UndoHistory undo_{32};
    model::RectI tile_board_rect_{};
    std::vector<model::GroupComputedView> group_views_;
    render::LiveTileRuntimeData live_data_{};
    render::DesktopInteractionState interaction_{};
    std::vector<overlays::ColorTagOption> tag_palette_;
    std::vector<model::InstalledAppRecord> installed_apps_cache_;
    model::HealthReport cached_health_report_{};

    std::optional<ai::AssistantAvailability> assistant_availability_;
    overlays::AiDrawerViewState ai_view_state_{};
    std::shared_ptr<ai::AiOrganizeSession> active_ai_session_;
    uint64_t ai_req_seq_ = 0;
    std::mutex ai_mutex_;
    uint64_t pending_ai_seq_ = 0;
    ai::AiOrganizeSession::Outcome pending_ai_outcome_{};
    ai::AiArchiveUndoTransaction last_ai_archive_undo_{};
    bool last_undo_is_ai_archive_ = false;
    size_t pending_ai_archive_toast_count_ = 0;

    bool releasing_capture_ = false;
    model::PointI drag_start_pt_{0, 0};
    model::PointI drag_offset_{0, 0};
    std::optional<size_t> drop_insert_index_;   // 任意拖动: the slot under the pointer in drop_target_group_id
    std::string drag_flip_group_;                // a group whose pager a dragged file is held on
    int drag_flip_step_ = 0;
    bool pending_item_drag_ = false;
    model::PointI item_grab_offset_{};
    model::RectI ItemDragRect(int x, int y) const noexcept {
        const auto work = PrimaryWorkAreaClient();
        const auto cell = model::LooseCellMetrics(state_.settings.icon_size);
        return model::DragFrameAt({x, y}, item_grab_offset_, {0, 0, cell.x, cell.y}, work);
    }
    std::string pressed_app_tile_id_;
    std::optional<size_t> pending_tile_idx_;
    bool tile_long_pressed_ = false;
    live::SystemSampler system_sampler_;
    live::DriveSampler drive_sampler_;
    live::MediaSessionMonitor media_monitor_;
    live::DockSystemMonitor dock_sys_monitor_;
    live::ShellHookWindow shell_hook_window_;
    live::ShellAttentionTracker shell_attention_;
    live::AttentionLog attention_log_;        // the 日历 panel's 通知
    live::HolidayUpdater holiday_updater_;
    live::ToastListener toast_listener_;      // the Windows notifications' text for the 通知 rows
    live::ChatReader chat_reader_;            // WeChat's chats and Feishu's popups (UI Automation, read only)
    std::wstring wechat_exe_;                 // WeChat's program while its chats read
    int wechat_badge_ = 0;                    // its unread messages in chats that alert (the Dock icon's badge)
    std::map<std::wstring, bool> chat_badge_items_;   // Dock item key -> is WeChat
    std::map<std::wstring, std::wstring> toast_sender_cache_;   // AppUserModelID -> program
    live::CapabilityUsageMonitor device_use_monitor_;
    live::DownloadWatcher download_watch_;
    size_t downloads_seen_finished_ = 0;
    WORD dock_calendar_day_ = 0;
    std::vector<std::pair<std::wstring, uint64_t>> dock_mute_until_;   // key, GetTickCount64 deadline
    std::vector<std::pair<std::wstring, uint64_t>> dock_snooze_until_;
    live::DockFocusLog focus_log_;
    std::vector<live::CapabilityUse> device_uses_; // apps using the microphone / camera now
    int dock_media_wheel_accum_ = 0;     // partial wheel notches over the now-playing icon
    uint64_t dock_media_wheel_tick_ = 0;
    int dock_app_wheel_accum_ = 0;       // the same over another app that sounds now
    uint64_t dock_app_wheel_tick_ = 0;
    std::wstring dock_app_wheel_key_;
    bool dock_bar_sys_hover_ = false;
    uint64_t last_battery_sample_ms_ = 0;
    uint64_t last_bt_sample_ms_ = 0;
    WORD last_countdown_minute_ = 65535;
    std::shared_ptr<std::atomic<bool>> weather_inflight_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<uint64_t>> wallpaper_apply_seq_ = std::make_shared<std::atomic<uint64_t>>(0);
    std::wstring last_sys_wallpaper_token_;
    std::wstring last_spi_wallpaper_;   // Windows' wallpaper when last looked at (FollowExternalSystemWallpaper)
    bool stage_auto_start_ = true;      // false in test / isolated instances (Run)
    bool stage_turned_on_ = false;      // turned on with the stage: command in this run
    const uint8_t* stage_glass_px_ = nullptr;   // the wallpaper copy the stage bar's glass last got
    size_t stage_glass_size_ = 0;
    bool items_paths_dirty_ = true;
    uint32_t heartbeat_tick_ = 0;
    uint64_t weather_fetched_tick_ = 0;
    std::wstring weather_fetched_city_;
    uint32_t live_tick_ = 0;
    uint64_t last_wheel_tick_ = 0;
    std::vector<std::wstring> watched_extra_dirs_;
    std::string wheel_group_id_;
    int wheel_group_accum_ = 0;
    uint64_t last_group_wheel_tick_ = 0;
    pulse::desktop::HoverPreviewSession hover_preview_;
    pulse::desktop::interaction::GroupHoverSession group_hover_;
    pulse::desktop::interaction::GroupDragSession group_drag_session_;
    model::DesktopModelState drag_group_undo_snapshot_{};
    std::optional<size_t> pending_group_idx_;
    std::optional<model::PointI> locked_press_;   // the press on a locked card's header (never becomes a drag)
    bool group_lock_hint_shown_ = false;
    std::wstring dock_drop_key_;                  // the Dock app under an internal file drag (open with it)
    std::wstring dock_wheel_key_;                 // wheel over a Dock app: the app and window it reached
    int dock_wheel_pos_ = -1;
    int dock_wheel_accum_ = 0;
    std::wstring snapshot_dir_override_;          // tests keep 布局快照 out of the real profile
    bool layout_recovered_from_snapshot_ = false;
    std::string pending_group_tab_id_;
    std::optional<size_t> dragging_group_idx_;
    std::optional<size_t> resizing_group_idx_;
    std::optional<size_t> dragging_tile_idx_;
    std::optional<size_t> resizing_tile_idx_;
    render::TileResizeZone resizing_tile_zone_ = render::TileResizeZone::None;
    model::RectI resize_tile_start_rect_{};
    model::DesktopModelState drag_tile_undo_snapshot_{};
    model::TileDragSession tile_drag_session_;
    model::SmoothGhostState tile_ghost_{};
    model::SmoothGhostState group_ghost_{};
    model::SpringMoveList tile_springs_{};
    model::SpringMoveList group_springs_{};
    double last_motion_ms_ = 0.0;
    bool dock_target_hover_ = false;
    std::string dock_target_tile_id_;
    float dock_target_cursor_x_ = 0.0f;
    float dock_target_cursor_y_ = 0.0f;
    int dock_target_hovered_idx_ = -1;
    bool dock_bar_pointer_inside_ = false;
    bool dock_bar_finish_frame_ = false;
    bool dock_full_damage_pending_ = false;
    float dock_bar_target_x_ = -1.0f;
    float dock_bar_smooth_x_ = -1.0f;
    float dock_bar_hover_presence_ = 0.0f;
    int dock_bar_hovered_idx_ = -1;
    int dock_bar_pressed_idx_ = -1;
    std::wstring dock_bar_pressed_key_;
    bool dock_badge_press_ = false;                   // the press began on an icon's count badge
    POINT dock_badge_press_pt_{};
    std::unordered_map<std::wstring, int> badge_dismissed_;   // item key -> count when its badge was pulled off
    model::PointI dock_bar_press_pt_{};
    bool dock_sys_pressed_ = false;            // a .dk-sys slot is pressed (click on release, or drag)
    bool dock_sys_press_closes_panel_ = false; // the press closed that slot's own open panel
    std::wstring dock_sys_press_key_;
    model::PointI dock_sys_press_pt_{};
    bool dock_bar_divider_hover_ = false;
    bool dock_bar_resizing_ = false;
    int dock_bar_resize_start_x_ = 0;
    int dock_bar_resize_start_y_ = 0;
    uint8_t dock_bar_resize_start_size_ = 48;
    float dock_bar_reveal_ = 1.0f;
    host::DockAppHandoff dock_handoff_;
    stage::StageManager stage_{[this](HWND target) { ActivateWindowReliably(target); }};
    overlays::EdgeDock edge_dock_;
    overlays::EdgeLine edge_line_;      // 流转栏: the rest on the edge, as a growing line of light
    bool edge_line_timer_ = false;
    render::LiquidDockBarState edge_dock_layout_;
    double edge_dock_next_draw_ = 0;
    // The edge Dock's own motion, as the desktop Dock's: slide, fisheye, the name tip, the pressed icon.
    struct EdgeDockMotion {
        float reveal = 0.0f, presence = 0.0f, smooth_x = -1.0f, tip_alpha = 0.0f;
        int tip_index = -1, hovered = -1, pressed = -1;
        HWND fg = nullptr;            // the fullscreen app the Dock came up over
        bool inside = false, sys_hover = false;
        bool moving = false, page_dirty = false;
        render::DockSysSlotKind sys_kind = render::DockSysSlotKind::None;
        int sys_tray = -1;
        double last_ms = 0;
        POINT origin_dip{};
        RECT window_px{}, pill_px{};
        std::vector<uint32_t> back;   // the screen behind the window, grabbed before it came up
        UINT back_w = 0, back_h = 0;
        uint64_t back_serial = 0;
        double frame_ms_sum = 0;
        uint32_t frames = 0;
    } edge_motion_;
    bool screen_clock_armed_ = false, edge_clock_armed_ = false;
    int edge_display_ = -1;                              // the screen the edge Dock came up on (dock_displays_)
    // 程序坞显示在 (live/dock_displays.h): the screens in physical pixels, in QueryMonitorWorkAreas order.
    std::vector<live::DockDisplay> dock_displays_;
    std::wstring dock_follow_id_;                        // 跟随: the screen the pointer last called the Dock to
    live::DockFollowState dock_follow_{};
    int dock_display_override_ = -1;                     // a panel opened from a Dock on another screen
    bool test_split_screen_ = false;                     // test instances: the one monitor as two
    int test_fixed_pick_ = 0;
    struct ScreenDock {                                  // 所有屏幕: a secondary screen's own Dock
        std::wstring id;
        overlays::EdgeDock win;
        render::LiquidDockBarState layout;
        EdgeDockMotion m;
        double next_draw = 0;
    };
    std::vector<std::unique_ptr<ScreenDock>> screen_docks_;
    HWND desktop_layer_top_ = nullptr;
    double desktop_layer_due_ = 0;
    bool test_injected_keys_ = false;                    // test instances: synthetic keys count (smoke tests)
    std::unique_ptr<live::WinKeyHook> win_key_;          // Win + 1..9 and the Windows key alone (live/win_key.h)
    double win_reveal_since_ = -1;                       // the Windows key alone brought the auto-hidden Dock up
    HWND win_reveal_fg_ = nullptr;                       // the app in front when it did
    bool win_reveal_seen_start_ = false;                 // the Start menu has been in front since
    bool win_reveal_covered_ = false;                    // that app covers the desktop: the edge Dock comes up
    bool dock_bar_should_hide_ = false;
    double dock_bar_last_reveal_touch_ms_ = 0.0;
    HWINEVENTHOOK dock_min_hook_ = nullptr;
    HWINEVENTHOOK foreground_hook_ = nullptr;
    render::DockGenieAnimator dock_genie_{};
    bool dock_genie_ready_ = false;
    overlays::DockStackPopup dock_stack_{}; // Dock stacks (叠放): Fan / Grid / List popups
    overlays::AppDrawerScanner app_drawer_scanner_{}; // Background STA scanner & icon worker for special:apps
    bool app_drawer_state_loaded_ = false;
    overlays::DockNameTip dock_name_tip_{};
    bool dock_tip_idle_attempted_ = false;
    POINT dock_tip_point_{};
    overlays::DockWindowPreview dock_preview_{};       // 窗口预览 above a running app
    overlays::DockPreviewHover dock_preview_hover_{};
    bool dock_preview_timer_armed_ = false;

    bool flow_hotkeys_ = false;         // Alt + ` registered
    std::wstring spring_key_;                          // 弹簧文件夹: the Dock folder a file drag rests on
    uint64_t spring_due_ = 0;
#ifdef PULSE_DESKTOP_DRAG_TEST
    bool test_pointer_over_preview_ = false;
#endif
    std::vector<RecentWindowSnap> recent_win_snaps_;
    double last_fg_snap_ms_ = 0.0;
    bool fg_snap_in_caption_ = false;
    HWND fg_snap_caption_hwnd_ = nullptr;
    HWND zoom_resample_hwnd_ = nullptr;
    bool zoom_resample_fullscreen_ = false;
    bool zoom_resample_max_ = false;
    bool zoom_resample_done_ = false;
    double zoom_resample_since_ms_ = 0.0;
    HWND suppress_genie_hwnd_ = nullptr;
    double suppress_genie_until_ms_ = 0.0;
    HWND last_external_fg_hwnd_ = nullptr;
    HWND last_dock_fg_hwnd_ = nullptr;
    std::shared_ptr<DockTrashAsyncState> dock_trash_state_ = std::make_shared<DockTrashAsyncState>();
    std::thread vsync_thread_;
    HANDLE vsync_wake_event_ = nullptr;
    std::atomic<bool> vsync_stop_{false};
    std::atomic<bool> vsync_active_{false};
    std::atomic<bool> vsync_frame_pending_{false};
#ifdef PULSE_DESKTOP_DRAG_TEST
    std::string test_saved_model_;
    bool test_real_dock_app_ = false;
    std::vector<std::wstring> test_dock_activations_;
    std::vector<std::wstring> test_info_toasts_;
#endif
#ifdef PULSE_DESKTOP_PERSISTENCE_TEST
    std::string test_model_input_;
#endif
#ifdef PULSE_DESKTOP_PREVIEW_TEST
    std::string test_preview_request_;
    std::string test_hover_request_;
#endif
    model::PointI drag_tile_cursor_{};
    UINT photo_timer_ms_ = 0;
    std::string detail_tile_id_;   // the tile whose detail card is (or was last) open
    float press_from_ = 0.0f, press_to_ = 0.0f;
    uint64_t press_start_ms_ = 0;
    uint64_t photo_last_switch_ms_ = 0;
    uint64_t photo_rng_ = 0x9E3779B97F4A7C15ull ^ GetTickCount64();
    std::atomic<bool> icons_ready_posted_{false};
    std::wstring quick_search_seed_;
    bool shell_prewarm_pending_ = false;
    uint64_t quick_search_tick_ = 0;
    uint64_t last_activity_tick_ = 0;
    bool working_set_trimmed_ = false;
    double dock_frame_deadline_base_ = 0.;
    bool dock_response_pending_ = false;
    bool hover_glass_timer_active_ = false;
    bool tracking_mouse_leave_ = false;
    bool session_locked_ = false;
    bool display_off_ = false;
    bool taskbar_control_allowed_ = false;  // set by Run(): fixtures that never run the session never touch it
    bool taskbar_hidden_ = false;           // this host holds the taskbar (desktop_takeover TaskbarRecord)
    DWORD taskbar_shell_pid_ = 0;           // Explorer process the show hook watches
    HWINEVENTHOOK taskbar_show_hook_ = nullptr;
    uint64_t taskbar_guard_launch_ms_ = 0;  // last launch; the guard ends when this host gives the taskbar back or exits
    uint64_t suspended_since_ms_ = 0;
    bool suspended_resources_trimmed_ = false;
    std::unordered_set<std::wstring> marquee_base_selection_;
};

} // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;

    bool mode_probe = false;
    bool mode_bench = false;
    bool mode_bench_live = false;
    bool mode_restore_icons = false;
    bool mode_verify_hosted_edit = false;
    bool mode_selftest = false;
    bool mode_taskbar_guard = false;
    bool has_instance_id_arg = false;
    std::wstring snapshots_dir;
    std::wstring pipe_name;
    std::wstring instance_id;
    DWORD parent_pid = 0;
    DWORD taskbar_guard_pid = 0;
    DWORD taskbar_guard_launch_pid = 0;
    bool mode_check_lumatext = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--probe-hierarchy") {
            mode_probe = true;
        } else if (arg == L"--restore-icons") {
            mode_restore_icons = true;
        } else if (arg == L"--verify-hosted-edit") {
            mode_verify_hosted_edit = true;
        } else if (arg == L"--benchmark-4k") {
            mode_bench = true;
        } else if (arg == L"--benchmark-live-memory") {
            mode_bench_live = true;
        } else if (arg == L"--render-snapshots" && i + 1 < argc) {
            snapshots_dir = argv[++i];
        } else if (arg == L"--pipe" && i + 1 < argc) {
            pipe_name = argv[++i];
        } else if (arg == L"--parent-pid" && i + 1 < argc) {
            parent_pid = static_cast<DWORD>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--instance-id" && i + 1 < argc) {
            has_instance_id_arg = true;
            instance_id = host::SanitizeInstanceId(argv[++i]);
        } else if (arg == L"--selftest") {
            mode_selftest = true;
        } else if (arg == L"--taskbar-guard") {
            // `--taskbar-guard <host pid>`: never an interactive host (single instance skips it too).
            mode_taskbar_guard = true;
            if (i + 1 < argc) taskbar_guard_pid = static_cast<DWORD>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--check-lumatext") {
            mode_check_lumatext = true;
        } else if (arg == L"--taskbar-guard-launch" && i + 1 < argc) {
            taskbar_guard_launch_pid = static_cast<DWORD>(std::wcstoul(argv[++i], nullptr, 10));
        }
    }
    LocalFree(argv);
    if (taskbar_guard_launch_pid != 0) {
        return SpawnDetachedSelf(L"--taskbar-guard " + std::to_wstring(taskbar_guard_launch_pid)) ? 0 : 1;
    }
    if (taskbar_guard_pid != 0) return RunTaskbarGuard(taskbar_guard_pid);

    if (has_instance_id_arg && instance_id.empty()) {
        return 2;
    }

    // Pulse's text engine ships with Pulse itself, beside the pulse.exe that started this host: load that copy
    // (by full path, its own imports from System32 only) so the plugin's delay-loaded lumatext.dll binds to it
    // instead of carrying a second copy. Without it LumaText stays off and the edits fall back to native drawing.
    if (parent_pid != 0 && !GetModuleHandleW(L"lumatext.dll")) {
        if (HANDLE parent = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent_pid)) {
            wchar_t image[MAX_PATH * 2]{};
            DWORD len = ARRAYSIZE(image);
            if (QueryFullProcessImageNameW(parent, 0, image, &len)) {
                std::wstring dll(image, len);
                const size_t slash = dll.find_last_of(L"\\/");
                if (slash != std::wstring::npos) {
                    dll.resize(slash + 1);
                    dll += L"lumatext.dll";
                    if (GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES)
                        LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
                }
            }
            CloseHandle(parent);
        }
    }
    if (mode_check_lumatext) {
        // Diagnostic: which lumatext.dll this host would use (prints the path, exit 0 when found).
        wchar_t path[MAX_PATH * 2]{};
        const HMODULE luma = GetModuleHandleW(L"lumatext.dll");
        if (luma) GetModuleFileNameW(luma, path, ARRAYSIZE(path));
        std::fwprintf(stdout, L"lumatext: %ls\n", luma ? path : L"(not loaded)");
        return luma ? 0 : 1;
    }

    if (mode_probe) {
        return RunProbeHierarchyMode();
    }
    if (mode_restore_icons) {
        desktop_takeover::RecoverOrphanedTakeover(false);
        return 0;
    }
    if (mode_verify_hosted_edit) {
        return pulse::desktop::tests::RunHostedEditVerification();
    }
    if (mode_bench) {
        return RunBenchmark4KMode();
    }
    if (mode_bench_live) {
        return RunBenchmarkLiveMemoryMode();
    }
    if (!snapshots_dir.empty()) {
        return RunRenderSnapshotsMode(snapshots_dir);
    }

    if (mode_selftest || mode_taskbar_guard) {
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int code = 0;
    {
        DesktopHostSession session(std::move(pipe_name), parent_pid, std::move(instance_id));
        code = session.Run();
    }
    CoUninitialize();
    return code;
}
