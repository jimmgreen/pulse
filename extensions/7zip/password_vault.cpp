#include "password_vault.h"
#include "compression_presets.h"

#include <windows.h>
#include <dpapi.h>
#include <shlobj.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string_view>

namespace pulse::seven_zip {
namespace {
using Bytes = std::vector<uint8_t>;
constexpr size_t kMaxEntries = 127; // the SDK permits 128 options including Manual
constexpr size_t kMaxBytes = 1024 * 1024;
constexpr std::string_view kMagic = "P7ZV1";
constexpr std::string_view kPresetMagic = "P7ZP1";

struct File {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit File(HANDLE value) : handle(value) {}
    File(const File&) = delete;
    ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    explicit operator bool() const { return handle != INVALID_HANDLE_VALUE; }
};
struct Blob {
    DATA_BLOB data{};
    ~Blob() {
        if (data.pbData) {
            SecureZeroMemory(data.pbData, data.cbData);
            LocalFree(data.pbData);
        }
    }
};
struct ClearBytes {
    Bytes data;
    ~ClearBytes() { if (!data.empty()) SecureZeroMemory(data.data(), data.size()); }
};
struct Entry { std::string_view name, password; };

std::wstring DefaultDirectory() {
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &path))) return {};
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> release(path, CoTaskMemFree);
    return std::wstring(path) + L"\\Pulse\\7zip";
}

bool Read(const std::wstring& path, Bytes& sealed) {
    File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) {
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size) || size.QuadPart <= 0 || size.QuadPart > static_cast<LONGLONG>(kMaxBytes)) return false;
    sealed.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    return ReadFile(file.handle, sealed.data(), static_cast<DWORD>(sealed.size()), &read, nullptr) && read == sealed.size();
}

bool Write(const std::wstring& path, const Bytes& sealed) {
    const auto tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
    bool written = false;
    {
        File file(CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file) return false;
        DWORD bytes = 0;
        written = WriteFile(file.handle, sealed.data(), static_cast<DWORD>(sealed.size()), &bytes, nullptr) &&
                  bytes == sealed.size() && FlushFileBuffers(file.handle);
    }
    if (written && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

std::wstring Wide(std::string_view value) {
    if (value.empty() || value.size() > kMaxBytes || value.find('\0') != value.npos) return {};
    const auto n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), out.data(), n);
    return out;
}

bool ValidName(std::string_view name) {
    if (name.empty() || name.size() > 128 || name.find_first_of("\r\n\t") != name.npos || Wide(name).empty()) return false;
    return std::count_if(name.begin(), name.end(), [](unsigned char ch) { return (ch & 0xc0) != 0x80; }) <= 32;
}

bool Decode(Bytes& sealed, Blob& clear, std::vector<Entry>& entries, std::string_view magic) {
    if (sealed.empty()) return true;
    DATA_BLOB input{static_cast<DWORD>(sealed.size()), sealed.data()};
    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clear.data)) return false;
    std::string_view rest(reinterpret_cast<const char*>(clear.data.pbData), clear.data.cbData);
    if (!rest.starts_with(magic)) return false;
    rest.remove_prefix(magic.size());
    const auto take = [&](std::string_view& field) {
        auto end = rest.find('\0');
        if (!end || end == rest.npos) return false;
        field = rest.substr(0, end);
        rest.remove_prefix(end + 1);
        return true;
    };
    while (!rest.empty()) {
        Entry entry;
        if (entries.size() >= kMaxEntries || !take(entry.name) || !ValidName(entry.name) ||
            !take(entry.password)) return false;
        entries.push_back(entry);
    }
    return true;
}

bool Encode(const std::vector<Entry>& entries, Bytes& sealed, std::string_view magic) {
    size_t size = magic.size();
    for (const auto& e : entries) size += e.name.size() + e.password.size() + 2;
    if (size > kMaxBytes) return false;
    ClearBytes clear;
    auto& bytes = clear.data;
    bytes.reserve(size);
    bytes.insert(bytes.end(), magic.begin(), magic.end());
    for (const auto& entry : entries) {
        for (auto field : {entry.name, entry.password}) {
            bytes.insert(bytes.end(), field.begin(), field.end());
            bytes.push_back(0);
        }
    }
    DATA_BLOB input{static_cast<DWORD>(bytes.size()), bytes.data()};
    Blob cipher;
    if (!CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &cipher.data) ||
        cipher.data.cbData > kMaxBytes) return false;
    sealed.assign(cipher.data.pbData, cipher.data.pbData + cipher.data.cbData);
    return true;
}

VaultError Execute(const std::wstring& directory, const PasswordAction& action, PasswordResult& result) {
    if (directory.empty()) return VaultError::Storage;
    const auto path = directory + (action.preset_store ? L"\\presets.v1" : L"\\passwords.v1");
    const auto magic = action.preset_store ? kPresetMagic : kMagic;
    const bool writing = action.kind == PasswordAction::Save || action.kind == PasswordAction::Delete;
    if (writing) {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) return VaultError::Storage;
    }
    // Cover compare-and-replace across Pulse processes, including first save.
    File lock(writing ? CreateFileW((path + L".lock").c_str(), DELETE, 0, nullptr, OPEN_ALWAYS,
                                   FILE_FLAG_DELETE_ON_CLOSE, nullptr) : INVALID_HANDLE_VALUE);
    if (writing && !lock) return VaultError::Storage;
    auto list = std::make_shared<PasswordList>();
    if (!Read(path, list->sealed)) return VaultError::Storage;
    if (action.kind != PasswordAction::List && (!action.snapshot || action.snapshot->sealed != list->sealed))
        return VaultError::Changed;
    Blob clear;
    std::vector<Entry> entries;
    if (!Decode(list->sealed, clear, entries, magic)) return VaultError::Storage;
    if (action.preset_store) {
        if (action.kind == PasswordAction::Use) return VaultError::Storage;
        for (const auto& entry : entries) {
            presets::States fields;
            if (!presets::Decode(entry.password, fields)) return VaultError::Storage;
        }
        if (action.kind == PasswordAction::Save) {
            presets::States fields;
            if (!presets::Decode(action.password, fields)) return VaultError::Storage;
        }
    }
    const auto selected = action.selection;
    if (selected > entries.size()) return VaultError::Changed;
    if (action.kind == PasswordAction::Use) {
        if (!selected) return VaultError::Required;
        result.password = Wide(entries[selected - 1].password);
        return result.password.empty() ? VaultError::Storage : VaultError::None;
    }
    if (action.kind == PasswordAction::Delete) {
        if (!selected) return VaultError::Changed;
        entries.erase(entries.begin() + (selected - 1));
    } else if (action.kind == PasswordAction::Save) {
        std::string_view name(action.name);
        while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        if (!ValidName(name)) return VaultError::Name;
        const auto display = Wide(name);
        for (size_t i = 0; i < entries.size(); ++i) {
            if (i + 1 != selected &&
                CompareStringOrdinal(display.c_str(), -1, Wide(entries[i].name).c_str(), -1, TRUE) == CSTR_EQUAL)
                return VaultError::Name;
        }
        if (!selected && entries.size() == kMaxEntries) return VaultError::Full;
        std::string_view secret = action.password;
        if (secret.empty() && selected) secret = entries[selected - 1].password;
        if (secret.empty() || secret.find('\0') != secret.npos || secret.size() > kMaxBytes ||
            !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, secret.data(), static_cast<int>(secret.size()), nullptr, 0))
            return VaultError::Required;
        if (selected) entries.erase(entries.begin() + (selected - 1));
        const auto pos = action.first ? 0 : selected ? selected - 1 : entries.size();
        entries.insert(entries.begin() + pos, Entry{name, secret});
    }
    if (writing && (!Encode(entries, list->sealed, magic) || !Write(path, list->sealed))) return VaultError::Storage;
    for (const auto& entry : entries) {
        list->names.emplace_back(entry.name);
        if (action.preset_store) list->presets.emplace_back(entry.password);
    }
    result.snapshot = std::move(list);
    return VaultError::None;
}
} // namespace

PasswordAction::~PasswordAction() {
    if (!password.empty()) SecureZeroMemory(password.data(), password.size());
}
PasswordResult::~PasswordResult() {
    if (!password.empty()) SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
}

PasswordVault::PasswordVault(Post post, std::wstring directory)
    : post_(std::move(post)), directory_(std::move(directory)) {}

PasswordVault::~PasswordVault() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    ready_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void PasswordVault::Submit(std::shared_ptr<PasswordAction> action, Completion done) {
    auto task = [this, action, done] {
        auto result = std::make_shared<PasswordResult>();
        try {
            if (directory_.empty()) directory_ = DefaultDirectory();
            result->error = Execute(directory_, *action, *result);
        } catch (...) { result->error = VaultError::Storage; }
        // A temporarily full SDK queue must not leave an extraction waiting
        // forever. On unload the owner stops this worker before freeing the SDK.
        while (!post_([done, result] { done(result); })) {
            std::unique_lock lock(mutex_);
            if (ready_.wait_for(lock, std::chrono::milliseconds(40), [&] { return stop_; })) return;
        }
    };
    try {
        std::lock_guard lock(mutex_);
        if (!worker_.joinable()) worker_ = std::thread([this] { Run(); });
        tasks_.push_back(std::move(task));
    } catch (...) {
        done(std::make_shared<PasswordResult>());
        return;
    }
    ready_.notify_one();
}

void PasswordVault::Run() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [&] { return stop_ || !tasks_.empty(); });
            if (stop_ && tasks_.empty()) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        task();
    }
}
} // namespace pulse::seven_zip
