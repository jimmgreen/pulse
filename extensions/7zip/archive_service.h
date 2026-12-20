#pragma once

#include <pulse/archive_protocol.hpp>
#include <pulse/messaging.hpp>
#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::seven_zip {
namespace wire = sdk::archive_protocol;

// The caller supplies no file paths. Both reads are from this attachment's
// host context. Keep a lease through the picker/compression form, so a flood
// of requests cannot queue dialogs. Closing the attachment revokes the lease.
class ArchiveService {
public:
    struct Dialog {
        wire::Request request{};
        uint64_t revision = 0;
        bool folder = false;
        bool active = true;
        std::vector<std::string> paths;
        // The dialog or its worker may keep copies of its completion handler.
        // Only the first completion is allowed to publish or release this request.
        bool Finish() noexcept { return std::exchange(active, false); }
    };
    using Lease = std::shared_ptr<Dialog>;
    using Post = std::function<PulseStatus(std::function<void()>)>;
    using Ready = std::function<bool(sdk::ArchiveAction)>;
    using Show = std::function<void(Lease)>;

    ArchiveService() = default;
    ArchiveService(const ArchiveService&) = delete;
    ArchiveService& operator=(const ArchiveService&) = delete;
    ~ArchiveService() { Close(); }

    // A cold settings load can finish synchronously on failure. Retain only
    // one continuation and release it on failure, close or consumption.
    template<class Load>
    PulseStatus AfterSettings(std::function<void()> resume, Load load) {
        if (!resume || after_settings_) return PULSE_ERROR_STATE;
        after_settings_ = std::move(resume);
        try { load(); }
        catch (...) { after_settings_ = {}; return PULSE_ERROR_STATE; }
        return after_settings_ ? PULSE_OK : PULSE_ERROR_STATE;
    }

    void SettingsLoaded(bool ready) {
        auto resume = std::exchange(after_settings_, {});
        if (ready && resume) resume();
    }

    void Close() noexcept {
        after_settings_ = {};
        registration_.Reset();
        if (const auto dialog = pending_.lock()) dialog->Finish();
        pending_.reset();
    }

    PulseStatus Open(const sdk::Host& host, std::vector<std::string> extensions,
                     Post post, Ready ready, Show show) {
        Close();
        sdk::Messaging messaging;
        auto status = messaging.Open(host);
        if (status != PULSE_OK) return status;
        if (!messaging.SupportsV2()) return PULSE_ERROR_UNAVAILABLE;
        PulseContextV1 context{};
        status = host.Query(PULSE_CONTEXT_INTERFACE_NAME, PULSE_CONTEXT_VERSION_1, context);
        if (status != PULSE_OK) return status;
        if (context.size < sizeof(context) || context.version != PULSE_CONTEXT_VERSION_1 ||
            !context.get_selection) return PULSE_ERROR_ABI;
        if (!post || !ready || !show) return PULSE_ERROR_ARGUMENT;
        return messaging.RegisterService(wire::kService,
            [this, context, extensions = std::move(extensions), post = std::move(post),
             ready = std::move(ready), show = std::move(show)]
            (const sdk::Message& message, std::string& reply) -> PulseStatus {
                if (message.name != wire::kService || message.sender_package.empty()) return PULSE_ERROR_ARGUMENT;
                wire::Request request{};
                const auto parsed = wire::Parse(message.payload, request);
                if (parsed != PULSE_OK) return parsed;
                if (const auto previous = pending_.lock(); previous && previous->active) return PULSE_ERROR_STATE;
                if (!ready(request.action)) return PULSE_ERROR_STATE;
                auto dialog = std::make_shared<Dialog>();
                dialog->request = request;
                const auto checked = Read(context, extensions, *dialog);
                if (checked != PULSE_OK) return checked;
                reply = wire::kAccepted;
                pending_ = dialog;
                // DispatchQueue may retain a copy of the closure until its next
                // post. Drain the shared slot even on stale reads or failed posts.
                auto slot = std::make_shared<Lease>(std::move(dialog));
                const auto queued = post([context, extensions, ready, show, slot] {
                    auto current = std::exchange(*slot, {});
                    if (!current || !current->active || !ready(current->request.action)) return;
                    if (Read(context, extensions, *current) == PULSE_OK && current->active) show(current);
                });
                if (queued != PULSE_OK) slot->reset();
                return queued;
            }, registration_);
    }

private:
    static bool LocalPath(std::string_view value) noexcept {
        if (value.starts_with("\\\\?\\")) value.remove_prefix(4);
        if (value.size() < 3 || value[1] != ':' || (value[2] != '\\' && value[2] != '/')) return false;
        const char drive = value.front();
        return (drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z');
    }

    struct Capture {
        Dialog& dialog;
        const std::vector<std::string>& extensions;
        PulseStatus status = PULSE_ERROR_ABI;
        static void PULSE_CALL Snapshot(void* user, const PulseContextSelectionSnapshot* selection) noexcept {
            auto& self = *static_cast<Capture*>(user);
            if (!selection || selection->size < sizeof(*selection)) return;
            try { self.status = self.Check(*selection); }
            catch (...) { self.status = PULSE_ERROR_STATE; }
        }
        PulseStatus Check(const PulseContextSelectionSnapshot& selection) {
            if (dialog.revision && selection.selection_revision != dialog.revision) return PULSE_ERROR_STATE;
            const auto matched = wire::Match(dialog.request, selection);
            if (matched != PULSE_OK) return matched;
            if (!LocalPath({selection.directory.data, selection.directory.length})) return PULSE_ERROR_UNAVAILABLE;
            const bool copy = dialog.revision != 0;
            if (copy) dialog.paths.reserve(selection.entry_count);
            for (uint32_t i = 0; i < selection.entry_count; ++i) {
                const auto& entry = selection.entries[i];
                const std::string_view path(entry.path.data, entry.path.length);
                if (!LocalPath(path) || path.size() <= 3) return PULSE_ERROR_UNAVAILABLE;
                if (dialog.request.action == sdk::ArchiveAction::ExtractTo) {
                    const std::string_view name(entry.name.data, entry.name.length);
                    const auto dot = name.rfind('.');
                    if (dot == name.npos || name.size() - dot > 32) return PULSE_ERROR_UNAVAILABLE;
                    std::string extension(name.substr(dot));
                    for (auto& c : extension) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                    if (std::find(extensions.begin(), extensions.end(), extension) == extensions.end())
                        return PULSE_ERROR_UNAVAILABLE;
                }
                if (copy) dialog.paths.emplace_back(path);
            }
            dialog.folder = (selection.entries[0].flags & PULSE_CONTEXT_ENTRY_DIRECTORY) != 0;
            dialog.revision = selection.selection_revision;
            return PULSE_OK;
        }
    };
    static PulseStatus Read(const PulseContextV1& context, const std::vector<std::string>& extensions, Dialog& dialog) {
        Capture capture{dialog, extensions};
        const auto status = context.get_selection(context.context, Capture::Snapshot, &capture);
        return status == PULSE_OK ? capture.status : status;
    }
    std::function<void()> after_settings_;
    sdk::MessageRegistration registration_;
    std::weak_ptr<Dialog> pending_;
};
} // namespace pulse::seven_zip
