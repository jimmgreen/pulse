// Visual check that Pulse's own dialogs follow a theme pack.
//
//   pulse.exe --theme-dialogs-probe
//     PULSE_TEST_DATA_DIR    fixture and output folder (required)
//     PULSE_TEST_FRAME_DUMP  where frames land (Compositor::SetFrameDumpTag); defaults to the data folder
//     PULSE_TEST_THEME_PACK  a manifest.json; its first theme is captured after Pulse's own colors
//     PULSE_TEST_GIT_ROOT    optional: disposable repository and a matching installed Git pack
//
// Runs on a private desktop: every dialog is real, opened through its public
// entry point, rendered once settled and closed with WM_CLOSE (Cancel).
#include "../common/windows_compat.h"
#include "../common/localization.h"
#include "../app/extensions/manifest.h"
#include "../app/theme_packs.h"
#include "../app/git_pack.h"
#include "../app/git_pack_ui_bridge.h"
#include "../ui/ui_compositor.h"
#include "../ui/confirm_dialog.h"
#include "../ui/file_operation_dialog.h"
#include "../ui/fluent_menu.h"
#include "../ui/typography.h"
#include "../ui/shortcut_help.h"
#include "../ui/text_diff_window.h"
#include <objbase.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace {

using namespace pulse;
using namespace pulse::ui;

HWND g_owner = nullptr;

void WINAPI IgnoreGitEvent(void*, git_pack::UiAction, const wchar_t*, const wchar_t*, const wchar_t*, int) noexcept {}

BOOL CALLBACK CloseOne(HWND hwnd, LPARAM) {
    if (hwnd != g_owner && IsWindowVisible(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
    return TRUE;
}

// Stops capturing first, so the saved frame is the settled one, not the close animation.
void CALLBACK CloseDialogs(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    Compositor::SetFrameDumpTag(L"");
    EnumThreadWindows(GetCurrentThreadId(), CloseOne, 0);
}

void Pump(DWORD ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    MSG message{};
    while (GetTickCount64() < until) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(10);
    }
}

std::wstring Env(const wchar_t* name) {
    wchar_t buffer[32768]{};
    const DWORD n = GetEnvironmentVariableW(name, buffer, ARRAYSIZE(buffer));
    return n > 0 && n < ARRAYSIZE(buffer) ? std::wstring(buffer, n) : std::wstring();
}

FILETIME Now() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return ft;
}

bool RunScenes(const std::filesystem::path& root, const std::wstring& prefix, D2D1_COLOR_F accent, FILE* log) {
    const bool dark = true;
    int shown = 0;
    // One dialog: tag its frames, close it after `ms`, and for a modeless one pump until then.
    const auto scene = [&](const wchar_t* name, DWORD ms, const auto& open) {
        Compositor::SetFrameDumpTag(prefix + name);
        SetTimer(nullptr, 0, ms, CloseDialogs);
        open();
        Pump(ms + 300);
        Compositor::SetFrameDumpTag(L"");
        Pump(200);
        fprintf(log, "scene %ls-%ls\n", prefix.c_str(), name);
        ++shown;
    };
    const std::wstring a = (root / L"report.md").wstring(), b = (root / L"target" / L"report.md").wstring();

    scene(L"confirm", 900, [&] {
        ConfirmDialogSpec spec;
        spec.title = L"删除 3 个项目？";
        spec.message = L"这些项目会移到回收站。";
        spec.confirm_text = L"删除";
        spec.cancel_text = L"取消";
        spec.danger = true;
        spec.items = {L"report.md", L"photo.jpg", L"notes"};
        spec.default_choice = ConfirmChoice::Cancel;
        ShowConfirmDialogEx(g_owner, spec, dark, accent);
    });
    scene(L"permanent-delete", 900, [&] {
        PermanentDeleteInfo info;
        info.paths = {a, (root / L"photo.jpg").wstring()};
        info.no_recycle_bin = true;
        info.offer_recycle = false;
        ShowPermanentDeleteDialog(g_owner, info, dark, accent);
    });
    scene(L"locked", 900, [&] {
        LockedItemInfo info;
        info.path = a;
        ops::LockOwner owner;
        owner.pid = 4242;
        owner.app_name = L"Microsoft Word";
        owner.image_name = L"WINWORD.EXE";
        info.owners = {owner};
        info.can_end = true;
        info.can_skip = true;
        ShowLockedItemDialog(g_owner, info, dark, accent);
    });
    std::shared_ptr<PendingFileConflict> pending;
    scene(L"conflict", 900, [&] {
        ops::ConflictItemInfo conflict;
        conflict.token = 1;
        conflict.task_id = 1;
        conflict.source = a;
        conflict.destination = b;
        conflict.source_size = 2048;
        conflict.destination_size = 1024;
        conflict.source_modified = Now();
        conflict.destination_modified = Now();
        conflict.remaining = 3;
        conflict.ordinal = 1;
        conflict.keep_both_name = L"report (2).md";
        pending = PresentFileConflict(g_owner, conflict, dark, accent, [](ConflictDialogResult) {});
    });
    pending.reset();
    FileOperationWindow progress;
    scene(L"progress", 900, [&] {
        if (!progress.Create(g_owner, FileOperationCallbacks{})) return;
        progress.SetTheme(dark, accent);
        ops::OpStatus status;
        status.active = true;
        status.type = ops::OpType::Copy;
        status.phase = ops::OpPhase::Running;
        status.task_id = 7;
        status.source_label = root.wstring();
        status.destination_label = (root / L"target").wstring();
        status.current_item = L"photo.jpg";
        status.total_bytes = 512ull << 20;
        status.transferred_bytes = 205ull << 20;
        status.total_items = 120;
        status.completed_items = 48;
        progress.Update(status);
        progress.Show(false);
    });
    scene(L"shortcuts", 900, [&] { ShowShortcutHelp(g_owner, dark, accent); });
    TextDiffWindow diff;
    scene(L"diff", 1500, [&] { diff.Show(g_owner, a, b, dark, accent); });
    diff.Close();
    const std::wstring git_root = Env(L"PULSE_TEST_GIT_ROOT");
    if (!git_root.empty()) {
        const auto state = app::QueryGitPackState();
        if (state != app::GitPackState::Ready) {
            fprintf(log, "scene %lsgit skipped: no verified Git pack (state=%u)\n",
                    prefix.c_str(), static_cast<unsigned>(state));
        } else {
            // The DLL has its own compositor. Exercise the actual package but
            // never count a host frame or an old PNG as the Git window.
            const auto git = app::GitFeatureUi::Create(IgnoreGitEvent, nullptr);
            const auto* palette = ActiveThemePalette();
            const git_pack::UiShowV1 request{sizeof(request), g_owner, git_root.c_str(), L"", {}, accent,
                static_cast<DWORD>(l10n::effective_language()), 0, TRUE, FALSE, FALSE,
                typography::UiFontScalePercent(), static_cast<int>(typography::CurrentTextRenderMode()),
                palette ? static_cast<DWORD>(palette->light.size()) : DWORD{0},
                palette ? palette->light_set.data() : nullptr, palette ? palette->dark_set.data() : nullptr,
                palette ? palette->light.data() : nullptr, palette ? palette->dark.data() : nullptr};
            const bool opened = git && git->Show(request, false);
            fprintf(log, "scene %lsgit opened=%d screenshot=unavailable (separate pack compositor)\n",
                    prefix.c_str(), opened ? 1 : 0);
            if (!opened) return false;
            Pump(2500);
        }
    }
    // Menus render through their own surfaces: SaveDebugSnapshot draws the real menu.
    Compositor compositor;
    FluentMenu menu;
    const std::wstring dump = Env(L"PULSE_TEST_FRAME_DUMP");
    if (compositor.Init(g_owner) && menu.Create(g_owner, &compositor, 1.5f)) {
        menu.SetTheme(dark, accent);
        std::vector<FluentMenuItem> items(6);
        const wchar_t* texts[] = {L"打开", L"复制", L"剪切", L"重命名", L"属性", L"删除"};
        const wchar_t* glyphs[] = {L"\xE8E5", L"\xE8C8", L"\xE8C6", L"\xE8AC", L"\xE946", L"\xE74D"};
        for (int i = 0; i < 6; ++i) {
            items[static_cast<size_t>(i)].command = i + 1;
            items[static_cast<size_t>(i)].text = texts[i];
            items[static_cast<size_t>(i)].glyph = glyphs[i];
        }
        items[1].shortcut = L"Ctrl+C";
        items[4].separator_after = true;
        const std::wstring path = dump + L"\\" + prefix + L"menu.png";
        fprintf(log, "scene %ls-menu saved=%d\n", prefix.c_str(), menu.SaveDebugSnapshot(path.c_str(), items, 1) ? 1 : 0);
        ++shown;
    }
    compositor.Shutdown();
    return shown > 0;
}

bool RunProbe() {
    const std::filesystem::path root = Env(L"PULSE_TEST_DATA_DIR");
    if (root.empty()) return false;
    if (Env(L"PULSE_TEST_FRAME_DUMP").empty()) return false;  // read once by the compositor at first Present
    FILE* log = nullptr;
    _wfopen_s(&log, (root / L"theme-dialogs.log").c_str(), L"w");
    if (!log) return false;
    std::error_code error;
    std::filesystem::create_directories(root / L"target", error);
    std::ofstream(root / L"report.md") << "# Report\n\nfirst line\nsecond line\nshared tail\n";
    std::ofstream(root / L"target" / L"report.md") << "# Report\n\nfirst line changed\nshared tail\nextra\n";
    std::ofstream(root / L"photo.jpg") << "x";
    g_owner = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 1280, 860,
                              nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    bool ok = g_owner != nullptr;
    const D2D1_COLOR_F pulse_accent = HexColor(0x0078D4);
    ok = ok && RunScenes(root, L"pulse-", pulse_accent, log);
    const std::wstring pack_path = Env(L"PULSE_TEST_THEME_PACK");
    if (ok && !pack_path.empty()) {
        std::ifstream file(std::filesystem::path(pack_path), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const auto pack = extensions::ParseManifest(text);
        ok = pack && !pack.manifest->themes.empty();
        fprintf(log, "pack parsed=%d\n", ok ? 1 : 0);
        if (ok) {
            SetActiveThemePalette(pulse::ThemePaletteFrom(pack.manifest->themes.front(), L"probe/pack"));
            ok = RunScenes(root, L"pack-", ThemePackAccentOr(pulse_accent), log);
            SetActiveThemePalette(nullptr);
        }
    }
    if (g_owner) DestroyWindow(g_owner);
    fprintf(log, "result=%s\n", ok ? "ok" : "failed");
    fclose(log);
    return ok;
}

}  // namespace

int RunThemeDialogsProbe() {
    l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    const std::wstring name = L"PulseThemeDialogs" + std::to_wstring(GetCurrentProcessId());
    HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) return 1;
    bool ok = false;
    std::thread worker([&] {
        if (!SetThreadDesktop(desktop)) return;
        OleInitialize(nullptr);
        ok = RunProbe();
        OleUninitialize();
    });
    worker.join();
    CloseDesktop(desktop);
    return ok ? 0 : 1;
}
