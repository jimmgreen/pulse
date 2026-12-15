#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pulse::seven_zip {

enum class VaultError { None, Storage, Changed, Name, Required, Full };

struct PasswordList {
    std::vector<std::string> names;
    std::vector<std::string> presets; // only for the distinct preset store
    std::vector<uint8_t> sealed; // exact revision the user saw, never plaintext
};
using PasswordSnapshot = std::shared_ptr<const PasswordList>;

struct PasswordAction {
    enum Kind { List, Use, Save, Delete } kind = List;
    PasswordSnapshot snapshot;
    size_t selection = 0; // select index, zero is manual / new
    std::string name, password;
    bool preset_store = false;
    bool first = false;
    ~PasswordAction();
};

struct PasswordResult {
    VaultError error = VaultError::Storage;
    PasswordSnapshot snapshot;
    std::wstring password; // only populated for an explicit Use
    ~PasswordResult();
};

// One serial worker per extension, started only on first use. No UI-thread
// filesystem access, DPAPI calls or decrypted password cache.
class PasswordVault {
public:
    using Completion = std::function<void(std::shared_ptr<PasswordResult>)>;
    using Post = std::function<bool(std::function<void()>)>;
    explicit PasswordVault(Post post, std::wstring directory = {});
    ~PasswordVault();
    void Submit(std::shared_ptr<PasswordAction> action, Completion done);

private:
    void Run();
    Post post_;
    std::wstring directory_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::function<void()>> tasks_;
    bool stop_ = false;
    std::thread worker_;
};

} // namespace pulse::seven_zip
