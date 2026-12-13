// Test-only DLL. Run with tools/extensions/test_native_view_selection.py.
#include <pulse/app.hpp>
#include <windows.h>
#include <array>
#include <filesystem>
#include <fstream>
#include <set>

using namespace pulse::sdk;

class ViewProbe final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        wchar_t profile[32768]{};
        const auto length = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", profile, ARRAYSIZE(profile));
        if (!length || length >= ARRAYSIZE(profile) || !GetEnvironmentVariableW(L"PULSE_TEST_VIEW_SELECTION", nullptr, 0))
            return PULSE_ERROR_STATE;
        output_ = std::filesystem::path(profile) / L"view-selection.txt";
        if (!Check(Actions() != nullptr, "query actions")) return PULSE_ERROR_UNAVAILABLE;
        const auto status = OnFolderChange([this](const FolderContext& folder) {
            if (!started_ && !folder.loading) Post([this] { StartWhenReady(); });
        });
        if (status != PULSE_OK) return status;
        return Post([this] { StartWhenReady(); });
    }

    void OnStop() override {
        if (output_.empty()) return;
        std::ofstream report(output_, std::ios::binary);
        report << log_ << (done_ ? "complete\n" : "incomplete\n");
    }

private:
    std::filesystem::path output_;
    bool started_ = false, done_ = false;
    std::string log_;

    bool Check(bool ok, const char* label) {
        log_ += std::string(ok ? "[PASS] " : "[FAIL] ") + label + "\n";
        return ok;
    }

    bool Selected(std::set<std::string> expected) {
        const auto actual = CurrentSelection();
        if (!actual || actual->items.size() != expected.size()) return false;
        for (const auto& item : actual->items)
            if (!expected.erase(item.name)) return false;
        return expected.empty();
    }

    void StartWhenReady() {
        if (started_) return;
        const auto folder = CurrentFolder();
        if (!folder || folder->loading || folder->directory.empty()) return;
        started_ = true;
        ActionViewPage page;
        const auto status = Actions()->ViewRead(page);
        log_ += "read=" + std::to_string(status) + " total=" + std::to_string(page.total) + "\n";
        if (!Check(status == PULSE_OK && page.total == 305 && page.items.size() == 256 &&
                   page.HasMore(), "real directory with a second page")) return;
        const auto start = SelectMatching([](const ActionViewItem& item) {
            return !item.Directory() && !item.Reparse() && !item.size_bytes;
        }, PULSE_ACTION_SELECT_REPLACE, [this](PulseStatus result, uint32_t matches) {
            if (!Check(result == PULSE_OK && matches == 3 && Selected({"a.txt", "z.TXT", "空白.txt"}),
                       "select empty files across pages and read back through pulse.context")) return;
            CheckEdits();
        });
        Check(start == PULSE_OK, "start asynchronous predicate");
    }

    void CheckEdits() {
        ActionViewPage page;
        auto* actions = Actions();
        if (!Check(actions->ViewRead(page) == PULSE_OK && actions->ViewReveal(page.revision, 304) == PULSE_OK &&
                   Selected({"a.txt", "z.TXT", "空白.txt"}), "reveal last row without changing selection")) return;
        const std::array rows{0u};
        if (!Check(actions->SelectionApply(page.revision, rows) == PULSE_OK &&
                   Selected({page.items[0].name}), "replace by displayed row")) return;
        const auto add = SelectMatching([](const ActionViewItem&) { return true; }, PULSE_ACTION_SELECT_ADD,
            [this](PulseStatus result, uint32_t count) {
                if (!Check(result == PULSE_ERROR_STATE && !count && Selected({}),
                           "intervening selection change rejects a queued scan")) return;
                ActionViewPage current;
                if (!Check(Actions()->ViewRead(current) == PULSE_OK && !current.items.empty() &&
                           Actions()->SelectionApply(current.revision, std::array{0u}) == PULSE_OK,
                           "restore selection before testing no matches")) return;
                const auto empty = SelectMatching([](const ActionViewItem&) { return false; },
                    PULSE_ACTION_SELECT_REPLACE, [this, name = current.items[0].name](PulseStatus status, uint32_t matched) {
                        done_ = Check(status == PULSE_OK && !matched && Selected({name}),
                                      "zero matches preserve the original selection");
                    });
                Check(empty == PULSE_OK, "start no-match scan");
            });
        if (!Check(add == PULSE_OK && actions->SelectionClear() == PULSE_OK, "change selection before dispatch")) return;
    }
};

PULSE_APP(ViewProbe)
