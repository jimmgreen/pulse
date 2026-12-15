#pragma once
#include "engine.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <utility>

namespace pulse::seven_zip {

// One visit to one archive. The IO thread asks only after the worker returns,
// so reading the dialog never spends the worker's time or ties up its pipe.
class BrowseSession {
public:
    using Prompt = std::function<bool(const std::wstring&, bool, const engine::Cancelled&, std::wstring&)>;
    BrowseSession(Prompt prompt, std::function<bool()> current)
        : prompt_(std::move(prompt)), current_(std::move(current)) {}

    void Close() noexcept { closed_.store(true); }
    bool Closed() const noexcept { return closed_.load(); }
    bool Protected() const noexcept { return protected_.load(); }

    template<class Read>
    auto Run(const std::wstring& path, const engine::Cancelled& cancelled, Read read) {
        const auto stopped = [&] { return Closed() || (cancelled && cancelled()); };
        auto previous = saved_.load();
        const auto declined = declined_.load();
        const auto attempt = [&](const std::shared_ptr<Secret>& secret) {
            engine::AskPassword ask;
            if (secret) ask = [&](bool, std::wstring& value) {
                // The archive may have been replaced while the dialog was open.
                // Check its identity again at the point the decoder asks.
                if (!current_()) Close();
                if (stopped()) return false;
                value = secret->value;
                return true;
            };
            return read(ask);
        };
        auto result = attempt(previous);
        std::unique_lock lock(prompt_lock_, std::defer_lock);
        while (result.status == engine::Status::NeedPassword || result.status == engine::Status::WrongPassword) {
            protected_.store(true);
            if (!prompt_ || stopped()) break;
            // Coalesce simultaneous file previews, including a cancelled prompt.
            if (!lock.owns_lock()) {
                while (!lock.try_lock_for(std::chrono::milliseconds(50))) {
                    if (stopped()) return result;
                }
            }
            if (stopped() || declined_.load() != declined) break;
            if (auto current = saved_.load(); current && current != previous) {
                previous = std::move(current);
                result = attempt(previous);
                continue;
            }
            saved_.store(nullptr);
            const auto entered = std::make_shared<Secret>();
            if (!prompt_(path, result.status == engine::Status::WrongPassword, stopped, entered->value) ||
                entered->value.empty() || stopped()) {
                if (!stopped()) ++declined_;
                result.status = engine::Status::Cancelled;
                result.error.clear();
                break;
            }
            previous = entered;
            result = attempt(entered);
            if (result.status == engine::Status::Ok && !stopped()) saved_.store(entered);
        }
        if (stopped()) {
            result.status = engine::Status::Cancelled;
            result.error.clear();
        }
        return result;
    }

private:
    struct Secret {
        std::wstring value;
        ~Secret() {
            if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
        }
    };
    Prompt prompt_;
    std::function<bool()> current_;
    std::atomic<bool> closed_{false}, protected_{false};
    std::atomic<unsigned> declined_{0};
    std::timed_mutex prompt_lock_;
    std::atomic<std::shared_ptr<Secret>> saved_;
};
} // namespace pulse::seven_zip
