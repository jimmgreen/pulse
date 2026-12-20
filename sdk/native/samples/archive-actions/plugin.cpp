#include <pulse/archive.hpp>
#include <pulse/menu_path.hpp>
#include "strings.gen.hpp"

using namespace pulse::sdk;

class ArchiveActions final : public App {
public:
    using App::App;
    bool PreloadSettings() const noexcept override { return false; }
    LocalText Name() const override { return strings::Name(); }

    PulseStatus OnStart() override {
        // The provider may start later. Keep both commands available for feedback.
        (void)archive_.Open(HostApi());
        const auto status = Command("compress", strings::Compress())
            .Group(ArchiveGroup(strings::Create()), true).Icon(PULSE_ICON_ARCHIVE)
            .Detail(strings::Review()).Anything(1, 4096)
            .Shortcut("Ctrl+Alt+G")
            .Run([this](const Selection& s) { Request(ArchiveAction::Compress, s); });
        if (status != PULSE_OK) return status;
        return Command("extract-to", strings::ExtractTo())
            .Group(ArchiveGroup(strings::Extract()), true).Icon(PULSE_ICON_EXTRACT_TO)
            .Detail(strings::Review()).Files(1, 64)
            .Extensions({".7z", ".zip", ".rar", ".tar", ".gz", ".tgz", ".bz2", ".xz"})
            .Shortcut('U', ShortcutModifier::Ctrl | ShortcutModifier::Alt)
            .Run([this](const Selection& s) { Request(ArchiveAction::ExtractTo, s); });
    }

    void OnStop() override { archive_.Cancel(); }

private:
    ArchiveClient archive_;

    static LocalText ArchiveGroup(const LocalText& branch) {
        const auto root = strings::Archive();
        return Tr(menu::Path({root.zh, branch.zh}), menu::Path({root.tw, branch.tw}),
                  menu::Path({root.en, branch.en}));
    }

    void Warn(const LocalText& message) {
        if (Toast(Text(message), Tone::Warning) != PULSE_OK) Alert(Name(), message);
    }

    void Request(ArchiveAction action, const Selection& selection) {
        if (archive_.Pending()) return Warn(strings::Busy());
        if (!archive_.Available()) return Warn(strings::Missing());

        const auto done = [this](PulseStatus result) {
            // Acceptance only queues a dialog. The user may still cancel.
            // Discovery is unavailable from inside a messaging callback.
            if (result != PULSE_OK) Warn(result == PULSE_ERROR_UNAVAILABLE ? strings::Missing() : strings::Failed());
        };
        const auto status = archive_.Request(action, selection, done);
        if (status != PULSE_OK) done(status);  // No callback on immediate failure.
    }
};

PULSE_APP(ArchiveActions)
