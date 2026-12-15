#pragma once
#include <cstdint>
#include <string>

namespace pulse::app {

// An MTP folder can retain its Pulse path but get a different Shell ID on reconnect.
struct DeviceWatchBinding {
    std::wstring path;
    std::wstring shell_id;
    uint64_t ticket = 0;

    bool Matches(const std::wstring& wanted, const std::wstring& id) const {
        return !wanted.empty() && !id.empty() && path == wanted && shell_id == id;
    }

    bool Accepts(uint64_t reply) const { return ticket != 0 && ticket == reply; }
};

} // namespace pulse::app
