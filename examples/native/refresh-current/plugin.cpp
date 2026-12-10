// Refresh the current folder through pulse.directories V2.
//
// The command is deliberately small: it takes the FolderContext that
// pulse.context already observed, asks the host to re-enumerate it, and reports
// the completion separately from acceptance. A real extension would call the
// same code after its own copy/download/sync step.
#include <pulse/app.hpp>

#include <string>

using namespace pulse::sdk;

class RefreshCurrent : public App {
public:
    using App::App;

    LocalText Name() const override { return Tr("当前目录刷新示例", "目前目錄重新整理範例", "Refresh current folder"); }

    PulseStatus OnStart() override {
        Command("refresh-current", Tr("刷新当前目录", "重新整理目前目錄", "Refresh current folder"))
            .Icon("refresh")
            .Background()
            .Run([this](const Selection&) { StartRefresh(); });
        return PULSE_OK;
    }

private:
    void StartRefresh() {
        const auto folder = CurrentFolder();
        if (!folder) {
            Toast(Text(Tr("当前没有可刷新的目录。", "目前沒有可重新整理的目錄。", "No folder to refresh.")), Tone::Warning);
            return;
        }

        const auto accepted = RefreshCurrentFolder(*folder, [this](PulseStatus status, uint32_t error, uint64_t rows) {
            // Runs later on the owner UI thread. PULSE_OK here means the new
            // listing is already applied, not merely accepted.
            if (status == PULSE_OK) {
                Toast(Format(Text(Tr("已刷新 {0} 项", "已重新整理 {0} 項", "Refreshed {0} items")),
                             {std::to_string(rows)}),
                      Tone::Success);
            } else if (status == PULSE_ERROR_LOAD) {
                Toast(Format(Text(Tr("刷新失败（系统错误 {0}）", "重新整理失敗（系統錯誤 {0}）", "Refresh failed (system error {0})")),
                             {std::to_string(error)}),
                      Tone::Error);
            } else {
                Toast(Text(Tr("刷新请求已过期，目录可能已经切换。", "重新整理要求已過期，目錄可能已經切換。",
                              "The refresh request is stale; the folder may have changed.")),
                      Tone::Warning);
            }
        });

        if (accepted == PULSE_OK) {
            Toast(Text(Tr("已请求刷新…", "已要求重新整理…", "Refresh requested…")), Tone::Info);
        } else if (accepted == PULSE_ERROR_UNAVAILABLE) {
            // Old hosts do not expose pulse.directories V2. Keep a manual
            // refresh shortcut instead of failing the feature outright.
            Toast(Text(Tr("当前 Pulse 版本不支持目录刷新，请按 F5。", "目前 Pulse 版本不支援目錄重新整理，請按 F5。",
                          "This Pulse build cannot refresh folders; press F5 instead.")),
                  Tone::Warning);
        } else {
            Toast(Text(Tr("宿主拒绝了刷新请求。", "宿主拒絕了重新整理要求。", "The host rejected the refresh request.")),
                  Tone::Warning);
        }
    }
};

PULSE_APP(RefreshCurrent)
