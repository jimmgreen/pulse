// Shared by the client and the official 7-Zip provider. No filesystem access.
// The provider must source all paths from its own live host snapshot and keep
// the normal command filters, settings and explicit confirmation UI in force.
#pragma once
#include "context.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::sdk {

enum class ArchiveAction { Compress, ExtractTo };

namespace archive_protocol {

inline constexpr std::string_view kPackage = "pulse.7zip";
inline constexpr std::string_view kService = "pulse.archive.dialog.v1";
inline constexpr std::string_view kAccepted = "accepted";
inline constexpr size_t kMaxPayloadBytes = 25;

struct Request {
    ArchiveAction action{};
    uint32_t count = 0;
    uint64_t fingerprint = 0;
};

namespace detail {

inline bool ValidCount(ArchiveAction action, size_t count) noexcept {
    return count && ((action == ArchiveAction::Compress && count <= 4096) ||
                     (action == ArchiveAction::ExtractTo && count <= 64));
}

// FNV-1a over length-framed, ordered UTF-8 fields. Only detects changes in
// already loaded context. A matching fingerprint never authorizes a write.
struct Fingerprint {
    uint64_t value = 14695981039346656037ull;
    uint32_t remaining = 4u * 1024u * 1024u;

    void Byte(uint8_t byte) noexcept {
        value = (value ^ byte) * 1099511628211ull;
    }
    bool Field(PulseStringView field) noexcept {
        if (!field.data || !field.length || field.length > 131072 || field.length > remaining) return false;
        remaining -= field.length;
        for (unsigned shift = 0; shift < 32; shift += 8)
            Byte(static_cast<uint8_t>(field.length >> shift));
        for (uint32_t i = 0; i < field.length; ++i) {
            if (!field.data[i]) return false;
            Byte(static_cast<uint8_t>(field.data[i]));
        }
        return true;
    }
};

inline PulseStatus Describe(ArchiveAction action, const PulseContextSelectionSnapshot& selection,
                            Request& out) noexcept {
    if (selection.size < sizeof(selection)) return PULSE_ERROR_ABI;
    if (!selection.selection_revision) return PULSE_ERROR_STATE;
    if (!ValidCount(action, selection.entry_count) || !selection.entries) return PULSE_ERROR_ARGUMENT;
    Fingerprint fingerprint;
    if (!fingerprint.Field(selection.directory)) return PULSE_ERROR_ARGUMENT;
    for (uint32_t i = 0; i < selection.entry_count; ++i) {
        const auto& entry = selection.entries[i];
        if (entry.size < sizeof(entry)) return PULSE_ERROR_ABI;
        if (entry.flags != 0 && (entry.flags != PULSE_CONTEXT_ENTRY_DIRECTORY ||
                                 action == ArchiveAction::ExtractTo)) return PULSE_ERROR_ARGUMENT;
        fingerprint.Byte(static_cast<uint8_t>(entry.flags));
        if (!fingerprint.Field(entry.path) || !fingerprint.Field(entry.name)) return PULSE_ERROR_ARGUMENT;
    }
    out = {action, selection.entry_count, fingerprint.value};
    return PULSE_OK;
}

} // namespace detail

// Canonical ASCII only, e.g. "1:E:2:0123456789abcdef". Revisions are local
// to each attachment and deliberately absent from the wire format.
inline PulseStatus Parse(std::string_view payload, Request& out) noexcept {
    if (payload.size() < 22 || payload.size() > kMaxPayloadBytes ||
        payload[0] != '1' || payload[1] != ':' || payload[3] != ':' ||
        (payload[2] != 'C' && payload[2] != 'E') || payload[4] == '0') return PULSE_ERROR_ARGUMENT;
    const size_t separator = payload.size() - 17;
    if (payload[separator] != ':') return PULSE_ERROR_ARGUMENT;
    Request request{};
    request.action = payload[2] == 'C' ? ArchiveAction::Compress : ArchiveAction::ExtractTo;
    for (size_t i = 4; i < separator; ++i) {
        const char c = payload[i];
        if (c < '0' || c > '9') return PULSE_ERROR_ARGUMENT;
        request.count = request.count * 10 + static_cast<uint32_t>(c - '0');
    }
    if (!detail::ValidCount(request.action, request.count)) return PULSE_ERROR_ARGUMENT;
    for (const char c : payload.substr(separator + 1)) {
        uint64_t digit;
        if (c >= '0' && c <= '9') digit = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<uint64_t>(c - 'a' + 10);
        else return PULSE_ERROR_ARGUMENT;
        request.fingerprint = (request.fingerprint << 4) | digit;
    }
    out = request;
    return PULSE_OK;
}

inline PulseStatus Encode(ArchiveAction action, const PulseContextSelectionSnapshot& selection,
                          std::string& payload) {
    Request request{};
    const auto status = detail::Describe(action, selection, request);
    if (status != PULSE_OK) return status;
    std::string result = action == ArchiveAction::Compress ? "1:C:" : "1:E:";
    result += std::to_string(request.count);
    result += ':';
    for (int shift = 60; shift >= 0; shift -= 4)
        result += "0123456789abcdef"[(request.fingerprint >> shift) & 15u];
    payload.swap(result);
    return PULSE_OK;
}

// Call on the provider's fresh get_selection snapshot. If handoff is deferred,
// recheck its local revision as well as Match before opening any dialog.
inline PulseStatus Match(const Request& request, const PulseContextSelectionSnapshot& selection) noexcept {
    if (!detail::ValidCount(request.action, request.count)) return PULSE_ERROR_ARGUMENT;
    if (selection.size < sizeof(selection)) return PULSE_ERROR_ABI;
    if (request.count != selection.entry_count) return PULSE_ERROR_STATE;
    Request live{};
    const auto status = detail::Describe(request.action, selection, live);
    if (status != PULSE_OK) return status;
    return request.fingerprint == live.fingerprint ? PULSE_OK : PULSE_ERROR_STATE;
}

} // namespace archive_protocol
} // namespace pulse::sdk
