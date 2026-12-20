// UI thread only. Keep an ArchiveClient as an App member, Open(HostApi())
// during startup, Request from an explicit command and Cancel in OnStop.
// PULSE_OK in the completion means the official provider accepted a dialog
// request. The user chooses whether to proceed. No job result is reported.
#pragma once
#include "app.hpp"
#include "archive_protocol.hpp"
#include "messaging.hpp"
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::sdk {

class ArchiveClient {
public:
    using Completion = std::function<void(PulseStatus)>;

    PulseStatus Open(const PulseHostV1& host) noexcept {
        if (host.size < sizeof(host) || host.version != PULSE_ABI_VERSION_1 || !host.query_interface)
            return PULSE_ERROR_ABI;
        return Open(Host(host));
    }

    PulseStatus Open(const Host& host) noexcept {
        if (Pending()) return PULSE_ERROR_STATE;
        context_ = {};
        const auto status = messaging_.Open(host);
        if (status != PULSE_OK) return status;
        if (!messaging_.SupportsV2()) return PULSE_ERROR_UNAVAILABLE;
        PulseContextV1 context{};
        const auto queried = host.Query(PULSE_CONTEXT_INTERFACE_NAME, PULSE_CONTEXT_VERSION_1, context);
        if (queried != PULSE_OK) return queried;
        if (context.version != PULSE_CONTEXT_VERSION_1) return PULSE_ERROR_ABI;
        if (context.size < sizeof(context) || !context.get_selection || !context.get)
            return PULSE_ERROR_UNAVAILABLE;
        context_ = context;
        return PULSE_OK;
    }

    // Advisory only. A provider may disappear between discovery and delivery.
    bool Available() const noexcept {
        if (!context_.get_selection) return false;
        std::vector<MessageServiceInfo> services;
        return messaging_.Discover(services, archive_protocol::kPackage, archive_protocol::kService) == PULSE_OK &&
               services.size() == 1 && services.front().package_id == archive_protocol::kPackage &&
               services.front().name == archive_protocol::kService;
    }

    bool Pending() const noexcept { return request_.Pending(); }
    PulseStatus Cancel() noexcept { return Pending() ? request_.Cancel() : PULSE_OK; }

    // One outstanding request per client. Immediate failure has no callback.
    // Cancellation suppresses delivery, but cannot undo a running service.
    PulseStatus Request(ArchiveAction action, const Selection& selection, Completion done) {
        if (Pending()) return PULSE_ERROR_STATE;
        if (!context_.get_selection) return PULSE_ERROR_UNAVAILABLE;
        if (!done || !archive_protocol::detail::ValidCount(action, selection.Count()))
            return PULSE_ERROR_ARGUMENT;
        Capture capture{action, selection};
        auto status = context_.get_selection(context_.context, Capture::Read, &capture);
        if (status != PULSE_OK) return status;
        if (capture.status != PULSE_OK) return capture.status;
        // Context reads cannot nest. Recheck after returning the borrowed
        // snapshot, including for frozen menu selections without a revision.
        capture.status = PULSE_ERROR_ABI;
        status = context_.get(context_.context, Capture::Verify, &capture);
        if (status != PULSE_OK) return status;
        if (capture.status != PULSE_OK) return capture.status;
        return messaging_.CallAsync(archive_protocol::kPackage, archive_protocol::kService, capture.payload,
            [done = std::move(done)](PulseStatus result, std::string_view reply) {
                if (result == PULSE_OK && reply != archive_protocol::kAccepted) result = PULSE_ERROR_ABI;
                done(result);
            }, request_);
    }

private:
    struct Capture {
        ArchiveAction action;
        const Selection& expected;
        std::string payload{};
        uint64_t revision = 0;
        PulseStatus status = PULSE_ERROR_ABI;

        static bool Same(PulseStringView text, const std::string& expected) noexcept {
            return text.data && text.length == expected.size() &&
                   std::string_view(text.data, text.length) == expected;
        }
        static void PULSE_CALL Read(void* user, const PulseContextSelectionSnapshot* live) noexcept {
            auto& self = *static_cast<Capture*>(user);
            if (!live || live->size < sizeof(*live)) return;
            const auto& expected = self.expected;
            self.status = PULSE_ERROR_STATE;
            if (!live->selection_revision || (expected.revision && expected.revision != live->selection_revision) ||
                expected.Count() != live->entry_count || !Same(live->directory, expected.directory)) return;
            try {
                const auto status = archive_protocol::Encode(self.action, *live, self.payload);
                if (status != PULSE_OK) {
                    self.status = status;
                    return;
                }
                // Compare all fields exactly, even if the caller supplied a
                // revision. Only the host's own data went into the payload.
                for (size_t i = 0; i < expected.Count(); ++i) {
                    const auto& entry = live->entries[i];
                    const auto& item = expected.items[i];
                    if (!Same(entry.name, item.name) || !Same(entry.path, item.path) ||
                        item.directory != (entry.flags == PULSE_CONTEXT_ENTRY_DIRECTORY)) return;
                }
                self.revision = live->selection_revision;
                self.status = PULSE_OK;
            } catch (...) {
                self.status = PULSE_ERROR_STATE;
            }
        }
        static void PULSE_CALL Verify(void* user, const PulseContextSnapshot* now) noexcept {
            auto& self = *static_cast<Capture*>(user);
            if (!now || now->size < sizeof(*now)) return;
            // The summary can contain a friendly display path while get_selection
            // returns an extended path. The exact directory was verified in Read.
            self.status = !now->loading && self.revision == now->selection_revision &&
                          self.expected.Count() == now->selection_count
                ? PULSE_OK : PULSE_ERROR_STATE;
        }
    };

    PulseContextV1 context_{};
    Messaging messaging_;
    MessageRequest request_;
};

} // namespace pulse::sdk
