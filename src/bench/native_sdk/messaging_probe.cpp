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
        });
#endif
    }

    void OnStop() override {
        event_.Reset();
        service_.Reset();
    }

private:
    std::filesystem::path root_;
    Messaging bus_;
    MessageRegistration service_, event_;
};

PULSE_APP(MessagingProbe)
