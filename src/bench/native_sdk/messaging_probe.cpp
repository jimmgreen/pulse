// Two test DLLs. Loaded only from a disposable extension store by test_native_messaging.py.
#include <pulse/app.hpp>
#include <pulse/messaging.hpp>
#include <windows.h>
#include <filesystem>
#include <fstream>

using namespace pulse::sdk;

class MessagingProbe final : public App {
public:
    using App::App;

    PulseStatus OnStart() override {
        wchar_t profile[32768]{};
        const auto n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", profile, ARRAYSIZE(profile));
        if (!n || n >= ARRAYSIZE(profile) || !GetEnvironmentVariableW(L"PULSE_TEST_MESSAGING", nullptr, 0))
            return PULSE_ERROR_STATE;
        root_ = profile;
        const auto status = bus_.Open(HostApi());
        if (status != PULSE_OK) return status;
#ifdef PULSE_TEST_MESSAGING_PROVIDER
        const auto registered = bus_.RegisterService("classify", [](const Message& message, std::string& response) {
            response = std::string(message.sender_package) + "/" + std::string(message.payload);
            return PULSE_OK;
        }, service_);
        if (registered != PULSE_OK) return registered;
        return bus_.Subscribe("classified", [this](const Message& message) {
            std::ofstream(root_ / L"provider.txt", std::ios::binary)
                << message.sender_package << "/" << message.payload;
        }, event_, "probe.requester");
#else
        return Post([this] {
            std::string reply;
            const auto call = bus_.Call("probe.provider", "classify", "例子.txt", reply);
            uint32_t delivered = 0;
            const auto publish = bus_.Publish("classified", reply, "probe.provider", &delivered);
            std::ofstream(root_ / L"requester.txt", std::ios::binary)
                << call << "/" << publish << "/" << delivered << "/" << reply;
            std::vector<MessageServiceInfo> providers;
            if (!bus_.SupportsV2() || bus_.Discover(providers, {}, "classify") != PULSE_OK ||
                providers.size() != 1 || providers[0].package_id != "probe.provider" ||
                providers[0].name != "classify") return;
            const auto& provider = providers.front();
            const auto cancelled = bus_.CallAsync(provider.package_id, provider.name, "cancel",
                [this](PulseStatus, std::string_view) {
                    std::ofstream(root_ / L"cancelled.txt") << "unexpected callback";
                }, request_);
            if (cancelled != PULSE_OK || !request_.Pending() || request_.Cancel() != PULSE_OK) return;
            const auto accepted = bus_.CallAsync(provider.package_id, provider.name, "异步.csv",
                [this](PulseStatus result, std::string_view value) {
                    std::ofstream(root_ / L"async.txt", std::ios::binary)
                        << result << "/" << deferred_ << "/" << request_.Pending() << "/" << value;
                }, request_);
            deferred_ = accepted == PULSE_OK && request_.Pending();
        });
#endif
    }

    void OnStop() override {
        if (request_.Pending()) request_.Cancel();
        event_.Reset();
        service_.Reset();
    }

private:
    std::filesystem::path root_;
    Messaging bus_;
    MessageRequest request_;
    bool deferred_ = false;
    MessageRegistration service_, event_;
};

PULSE_APP(MessagingProbe)
