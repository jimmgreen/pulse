#include <pulse/rename.hpp>
#include "strings.gen.hpp"

using namespace pulse::sdk;

class RenameSelection final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        if (!Files()) return PULSE_OK;
        const auto status = Command("number", strings::Number()).Files(1, 64)
            .Run([this](const Selection& selection) { Begin(selection, false); });
        if (status != PULSE_OK || !Files()->SupportsRenameUndo()) return status;
        const auto undo = Command("undo-number", strings::Undo()).Anything().Background()
            .Run([this](const Selection& selection) { Begin(selection, true); });
        if (undo == PULSE_OK) Remember(0);
        return undo;
    }
    void OnStop() override {
        batch_.Cancel();
        last_ = 0;
    }

private:
    RenameBatch batch_;
    uint64_t last_ = 0;

    void Remember(uint64_t task) {
        last_ = task;
        if (auto* handle = FindCommand("undo-number")) handle->SetEnabled(last_ != 0);
    }
    void Problem(bool undo) {
        Toast(Text(undo ? strings::CannotUndo() : strings::Unavailable()), Tone::Warning);
    }
    void Begin(const Selection& selection, bool undo) {
        if (batch_.Busy()) {
            Toast(Text(strings::Busy()));
            return;
        }
        const auto preview = [this, undo](const FilesReplyData& plan) {
            if (plan.status != PULSE_OK) {
                Problem(undo);
                return;
            }
            // The host shows the reviewed mapping. Success here means only
            // that it accepted the request to show that review.
            const auto accepted = batch_.Commit([this, undo](const FilesReplyData& result) {
                if (result.error == "cancelled") return;
                if (result.status != PULSE_OK || !result.task.terminal || !result.task.completed) {
                    if (result.task.task_id) Remember(0);
                    Toast(Text(strings::Incomplete()), Tone::Warning);
                    return;
                }
                Remember(undo ? 0 : result.task.task_id);
                Toast(Text(undo ? strings::Restored() : strings::Done()), Tone::Success);
            });
            if (accepted != PULSE_OK) Problem(undo);
        };
        const auto accepted = undo ? batch_.PreviewUndo(*this, last_, preview)
            : batch_.Preview(*this, selection, [](const SelectedItem& file, size_t index) {
                const auto number = std::to_string(index + 1);
                return (index < 9 ? "0" : "") + number + "_" + file.name;
            }, preview);
        if (accepted != PULSE_OK) Problem(undo);
    }
};

PULSE_APP(RenameSelection)
