#pragma once
#include <windows.h>
#include "global_search_trigger.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "../ui/window_material.h"

namespace pulse {
namespace app { class JumpHistory; }
// What the quick search window hands to the main window when the user asks to
// continue there (Shift+Enter or the footer link). folder is empty when the
// search covers every indexed location.
struct GlobalSearchHandoff {
    std::wstring query;
    bool content = false;
    std::wstring folder;
    // Filter tokens from the type / date chips (" type:image dm:today"), each
    // with a leading space so they append straight onto the query.
    std::wstring filters;
};
using GlobalSearchHandoffHandler = std::function<void(const GlobalSearchHandoff&)>;

struct GlobalSearchRecentFile {
    std::wstring path;
    bool directory = false;
};
// What the popup shows before anything is typed, plus its remembered size.
// The controller refreshes it before every Show.
struct GlobalSearchContext {
    std::vector<std::wstring> pinned_folders;   // Quick access pins (first few become scopes)
    std::vector<std::wstring> recent_queries;
    std::vector<GlobalSearchRecentFile> recent_files;
    // Folders Pulse already knows, most relevant first: open tabs, Quick
    // access, recently opened folders. Typed text matches them instantly
    // (跳转 group, above the index results).
    struct JumpFolder { std::wstring path, label; };  // label: shown name when not the folder name
    std::vector<JumpFolder> jump_folders;
    // 应用 group: Start menu programs right after the best matches, the
    // most started first among equal matches (history: may be null).
    bool show_apps = true;
    bool apps_first = false;  // 应用 above 跳转 / 最佳匹配
    // Result order (global_search_arrange.h values), remembered between summons.
    int sort = 0, folders = 0, group = 0;
    bool sort_desc = false;
    std::shared_ptr<app::JumpHistory> history;
    bool positioned = false;
    int x = 0, y = 0;                         // screen pixels; negative monitor coordinates are valid
    int width = 0, height = 0;                  // DIP; 0 = default
};
struct GlobalSearchEvents {
    // After hiding the popup; true means the host owns this open request.
    std::function<bool(const std::wstring& path, bool directory, bool location)> open_path;
    std::function<void(const std::vector<std::wstring>& paths)> stage_paths;
    std::function<std::vector<std::wstring>()> staged_paths;
    std::function<void(const std::wstring& path)> unstage_path;
    std::function<void()> clear_staging;
    std::function<void()> toggle_theme;
    std::function<void()> clear_search_history;
    std::function<void(int x, int y, int width, int height)> placement_changed; // screen pixels + DIP size
    std::function<void(const std::wstring& path)> pin_folder;     // 添加常用位置…
    // The user changed the result order or 应用排在最前 in the popup.
    std::function<void(int sort, bool sort_desc, int folders, int group, bool apps_first)> order_changed;
    std::function<void(const GlobalSearchHandoff& search, const std::wstring& path, bool directory)> opened;
};

class GlobalSearchWindow {
public:
    GlobalSearchWindow();
    ~GlobalSearchWindow();
    GlobalSearchWindow(const GlobalSearchWindow&) = delete;
    GlobalSearchWindow& operator=(const GlobalSearchWindow&) = delete;
    // initial_query: text typed elsewhere (the desktop) that the box starts with, caret at the end.
    bool Show(HWND owner, bool dark, float scale, const std::wstring& current_folder, bool search_pinyin = true,
              const std::wstring& initial_query = {}, app::SearchTrigger trigger = app::SearchTrigger::Hotkey);
    void SetAppearance(bool dark, ui::WindowEffect effect, const std::wstring& background_image, D2D1_COLOR_F accent);
    // Called on the UI thread after the popup has hidden itself.
    void SetHandoffHandler(GlobalSearchHandoffHandler handler);
    void SetContext(GlobalSearchContext context);
    void SetEvents(GlobalSearchEvents events);
    void Hide();
    // Creates the hidden popup and renders one frame `delay_ms` from now,
    // once and only while no input is pending, so the first summon is warm.
    // `prepare` runs first, on the UI thread (context and appearance).
    void Prewarm(uint32_t delay_ms, std::function<void()> prepare);
    void Shutdown();
    // Destroys the window, its graphics and its search agents once it has
    // stayed hidden for idle_ms (0: now). The next Show builds it again.
    bool ReleaseWhenIdle(uint64_t idle_ms);
    bool Visible() const;
    app::SearchVisibility Visibility() const;
    // Diagnostic readback only: requires an already captured submitted frame.
    bool SavePresentedSnapshot(const std::wstring& path) const;
private:
    friend struct GlobalSearchWindowTestPeer;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    uint64_t hidden_since_ = 0;
};
}
