// Loaded exclusively on the private desktop in test_native_archive_dialog.py.
#include <pulse/archive.hpp>
#include <windows.h>
#include <filesystem>
#include <fstream>

namespace {
using namespace pulse::sdk;

class ArchiveProbe final : public App {
    inline static thread_local ArchiveProbe* current_ = nullptr;
    UINT_PTR timer_ = 0;
    ArchiveClient archive_;
    std::filesystem::path profile_;
    unsigned ticks_ = 0, accepted_ = 0;
    std::string report_;
    bool selected_ = false, done_ = false;
    bool sample_ = false;
    unsigned scenario_steps_ = 3;

    // Only this private desktop's hidden host thread sees the modifiers.
    // Do not alter the system keyboard state or inject global input.
    bool SampleShortcut(UINT key) {
        HWND owner = nullptr;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM value) -> BOOL {
            DWORD pid = 0;
            wchar_t name[96]{};
            if (GetWindowThreadProcessId(hwnd, &pid) != GetCurrentThreadId() ||
                pid != GetCurrentProcessId() || IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd) ||
                !GetClassNameW(hwnd, name, ARRAYSIZE(name)) || std::wstring_view(name) != L"PulseMainWindow")
                return TRUE;
            *reinterpret_cast<HWND*>(value) = hwnd;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&owner));
        BYTE saved[256]{}, down[256]{};
        if (!owner || !GetKeyboardState(saved)) return false;
        down[VK_CONTROL] = down[VK_LCONTROL] = down[VK_MENU] = down[VK_LMENU] = 0x80;
        if (!SetKeyboardState(down)) return false;
        const LPARAM bits = 1 | (static_cast<LPARAM>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC)) << 16);
        SendMessageW(owner, WM_KEYDOWN, key, bits);
        SendMessageW(owner, WM_KEYUP, key, bits | 0xc0000000u);
        return SetKeyboardState(saved) != FALSE;
    }

    static void CALLBACK Tick(HWND, UINT, UINT_PTR id, DWORD) noexcept {
        auto* self = current_;
        if (!self || id != self->timer_) return;
        // A key handler may pump messages or detach a session. Run inside
        // the host dispatch guard and keep at most one posted tick alive.
        if (self->posted_ || self->done_) return;
        self->posted_ = true;
        try {
            if (self->Post([self] {
                    try { self->Poll(); } catch (...) { self->Fail("exception"); }
                    self->posted_ = false;
                }) != PULSE_OK) self->Fail("dispatch");
        } catch (...) { self->Fail("dispatch exception"); }
    }
    bool posted_ = false;
    void Fail(const char* label) {
        done_ = true;
        report_ += std::string("[FAIL] ") + label + "\n";
    }
    void Poll() {
        if (done_ || ++ticks_ > 100 || archive_.Pending()) return;
        if (!archive_.Available()) return;
        if (!selected_) {
            ActionViewPage page;
            if (Actions()->ViewRead(page) != PULSE_OK || page.total != 1 ||
                page.items.size() != 1 || page.items[0].name != "fixture.zip") return;
            if (Actions()->SelectionSelectAll() != PULSE_OK) return Fail("selection");
            selected_ = true;
            report_ += "[PASS] discovered official service and selected fixture\n";
            return;
        }
        if (accepted_ && !std::filesystem::exists(profile_ / std::to_wstring(accepted_))) return;
        if (accepted_ == scenario_steps_) {
            done_ = true;
            report_ += "[PASS] expected dialog sequence acknowledged by private driver\n";
            return;
        }
        const auto selection = CurrentSelection();
        if (!selection || selection->Count() != 1 || selection->items[0].name != "fixture.zip")
            return Fail("fixture changed");
        const auto action = accepted_ < 2 ? ArchiveAction::Compress : ArchiveAction::ExtractTo;
        if (sample_) {
            // The driver acknowledges a shortcut only after checking and closing its expected dialog.
            const UINT key = action == ArchiveAction::Compress ? 'G' : 'U';
            ++accepted_;
            if (!SampleShortcut(key)) return Fail("private shortcut");
            report_ += std::string("sent Ctrl+Alt+") + static_cast<char>(key) + "\n";
            return;
        }
        const auto submitted = archive_.Request(action, *selection, [this](PulseStatus result) {
            report_ += "response=" + std::to_string(result) + " tick=" + std::to_string(ticks_) + "\n";
            if (result == PULSE_ERROR_STATE) return; // still loading settings or dismissing previous dialog
            if (result != PULSE_OK) { Fail("handoff"); return; }
            ++accepted_;
            report_ += "[PASS] handoff " + std::to_string(accepted_) + "\n";
        });
        report_ += "submit=" + std::to_string(submitted) + " tick=" + std::to_string(ticks_) + "\n";
        if (submitted != PULSE_OK) Fail("request");
    }
public:
    using App::App;
    bool PreloadSettings() const noexcept override { return false; }
    PulseStatus OnStart() override {
        wchar_t desktop[128]{}, expected[128]{}, profile[32768]{};
        DWORD length = 0;
        const auto n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", profile, ARRAYSIZE(profile));
        const auto d = GetEnvironmentVariableW(L"PULSE_TEST_ARCHIVE_DESKTOP", expected, ARRAYSIZE(expected));
        if (!n || n >= ARRAYSIZE(profile) || !d || d >= ARRAYSIZE(expected) || current_ ||
            !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), &length) ||
            !std::wstring_view(expected).starts_with(L"PulseArchive_") || std::wstring_view(expected) != desktop ||
            !std::filesystem::is_regular_file(std::filesystem::path(profile) / expected)) return PULSE_ERROR_STATE;
        // A new attachment (alternate owner or restart) must not replay a
        // scripted user action. Acquire this private fixture exactly once.
        const auto marker = std::filesystem::path(profile) / L"archive-started";
        const auto handle = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_EXISTS ? PULSE_OK : PULSE_ERROR_STATE;
        CloseHandle(handle);
        profile_ = profile;
        sample_ = std::filesystem::is_regular_file(profile_ / L"use-sample");
        if (sample_ && std::filesystem::is_regular_file(profile_ / L"compress-only")) scenario_steps_ = 1;
        if (!Actions() || archive_.Open(HostApi()) != PULSE_OK) return PULSE_ERROR_UNAVAILABLE;
        timer_ = SetTimer(nullptr, 0, 100, Tick);
        if (!timer_) return PULSE_ERROR_STATE;
        current_ = this;
        return PULSE_OK;
    }
    void OnStop() override {
        if (current_ == this) current_ = nullptr;
        if (timer_) KillTimer(nullptr, timer_);
        timer_ = 0;
        report_ += "ticks=" + std::to_string(ticks_) + " pending=" + std::to_string(archive_.Pending()) + "\n";
        archive_.Cancel();
        if (!profile_.empty()) {
            std::ofstream(profile_ / L"archive.txt", std::ios::binary)
                << "pid=" << GetCurrentProcessId() << "\n" << report_ << (done_ ? "complete\n" : "incomplete\n");
            profile_.clear();
        }
    }
};
} // namespace
PULSE_APP(ArchiveProbe)
