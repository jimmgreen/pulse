#include <pulse/app.hpp>
#include <pulse/tree_compare.hpp>
#include "strings.gen.hpp"

using namespace pulse::sdk;
namespace {
std::wstring Path(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > 131072) return {};
    const auto length = static_cast<int>(utf8.size());
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), length, nullptr, 0);
    std::wstring result(n, L'\0');
    if (!n || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), length, result.data(), n) != n)
        return {};
    return result;
}

class TreeCompare final : public App {
public:
    using App::App;
    bool PreloadSettings() const noexcept override { return false; }
    PulseStatus OnStart() override {
        return Command("compare-content", strings::Compare()).Folders(2, 2).Run([this](const Selection& selection) {
            if (running_ || selection.Count() != 2 || selection.Folders() != 2) return;
            auto result = std::make_shared<TreeProgress>();
            auto paths = selection.Paths();
            running_ = true;
            auto status = RunTask(strings::Running(), [paths, result](TaskProgress& progress) {
                TreeCompareOptions options;
                ULONGLONG next = 0;
                options.cancel = [&](const TreeProgress& current) {
                    if (progress.Cancelled()) return true;
                    const auto now = GetTickCount64();
                    if (now >= next) {
                        progress.Report(-1, std::to_string(current.compared));
                        next = now + 120;
                    }
                    return false;
                };
                *result = CompareTrees(Path(paths[0]), Path(paths[1]), options);
                if (result->cancelled) return PULSE_TASK_CANCELLED;
                return result->Complete() ? PULSE_TASK_COMPLETED : PULSE_TASK_PARTIAL;
            }, [this, result, paths, revision = selection.revision](PulseTaskState state) {
                running_ = false;
                const auto now = CurrentSelection();
                if (!now || now->revision != revision || now->Paths() != paths || state == PULSE_TASK_CANCELLED) return;
                if (state != PULSE_TASK_COMPLETED) Toast(Text(strings::Incomplete()), Tone::Warning);
                else Toast(Text(result->Equal() ? strings::Same() : strings::Changes(std::to_string(result->different))));
            });
            if (status != PULSE_OK) {
                running_ = false;
                Toast(Text(strings::Incomplete()), Tone::Warning);
            }
        });
    }
private:
    bool running_ = false;
};
}
PULSE_APP(TreeCompare)
