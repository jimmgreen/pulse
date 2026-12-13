#include <pulse/app.hpp>
#include "strings.gen.hpp"

using namespace pulse::sdk;

namespace {
std::string Extension(std::string_view name) {
    const auto dot = name.rfind('.');
    if (!dot || dot == name.npos || dot + 1 == name.size()) return {};
    std::string extension(name.substr(dot));
    for (auto& ch : extension) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return extension;
}

class ViewSelection final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        const auto status = Command("same-extension", strings::SameExtension()).Files(1, 1)
            .Run([this](const Selection& selected) {
                if (selected.Count() != 1 || selected.First().directory) return;
                const auto suffix = Extension(selected.First().name);
                if (suffix.empty()) {
                    Toast(Text(strings::MissingExtension()));
                    return;
                }
                Select([suffix](const ActionViewItem& item) {
                    return !item.Directory() && Extension(item.name) == suffix;
                });
            });
        if (status != PULSE_OK) return status;
        return Command("empty-files", strings::EmptyFiles()).Anything().Background()
            .Run([this](const Selection&) {
                Select([](const ActionViewItem& item) {
                    return !item.Directory() && !item.Reparse() && item.size_bytes == 0;
                });
            });
    }

private:
    void Select(std::function<bool(const ActionViewItem&)> match) {
        const auto status = SelectMatching(std::move(match), PULSE_ACTION_SELECT_REPLACE,
            [this](PulseStatus result, uint32_t count) {
                if (result == PULSE_ERROR_UNAVAILABLE) Toast(Text(strings::Limit()), Tone::Warning);
                else if (result != PULSE_OK) Toast(Text(strings::Retry()), Tone::Warning);
                else if (!count) Toast(Text(strings::NoMatch()));
            });
        if (status != PULSE_OK) Toast(Text(strings::Unavailable()), Tone::Warning);
    }
};
} // namespace

PULSE_APP(ViewSelection)
