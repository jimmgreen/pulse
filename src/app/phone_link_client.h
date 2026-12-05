#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace pulse::phone_link {

struct Options {
    std::wstring helper_path;
    std::wstring state_dir;
    std::wstring bind;
    uint16_t port = 39537;
    bool isolated = false;
    bool require_existing_state = false;
    bool lan_test = false;
    std::wstring borrowed_state{};
    bool clipboard_at_start = false;
};

struct Reply {
    bool ok = false;
    std::string data_json;
    std::wstring error;
};

class Client {
public:
    Client();
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // One owner serializes Start and Stop. Start does not wait for the helper.
    bool Start(const Options& options);
    // Accepted requests complete once on the worker, including cancellation.
    // Callbacks must not wait for the owner or call Start, Stop, or destroy the client.
    bool Request(std::string command_json, std::function<void(Reply)> callback);
    // Call from the foreground window before handing off to the verified helper.
    bool AllowHelperForeground();
    // Cancel queued and active requests, then optionally shut down the verified
    // helper. Stop joins the worker; it performs no pipe I/O on the caller.
    void Stop(bool shutdown_helper = true);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::phone_link
