#pragma once
#include "change_tracking.h"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <atomic>
#include <string>

namespace pulse::index {

// The service creates a read-only ticket for a single authenticated logon.
// Only Pulse keeps it open across host exits. No paths, query data or durable
// "always enabled" flag are needed to resume before the first USN read.
class ChangeSession {
    struct Ticket {
        uint64_t start;
        uint32_t relay;
    };
public:
    ChangeSession() = default;
    ChangeSession(const ChangeSession&) = delete;
    ChangeSession& operator=(const ChangeSession&) = delete;
    ~ChangeSession() { Reset(); }
    void Reset() {
        if (view_) UnmapViewOfFile(view_);
        view_ = nullptr;
        if (handle_) CloseHandle(handle_);
        handle_ = nullptr;
    }
    explicit operator bool() const { return view_ != nullptr; }
    uint32_t Relay() const { return view_ ? std::atomic_ref(view_->relay).load() : 0; }
    void SetRelay(uint32_t mask) { if (view_) std::atomic_ref(view_->relay).store(mask); }

    bool Hold(const std::wstring& name) {
        Reset();
        handle_ = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
        return Map(FILE_MAP_READ);
    }

    static std::wstring Name(const std::wstring& owner, const std::wstring& test_scope) {
        return (test_scope.empty() ? L"Global\\Pulse.Index.Tracking.1" : test_scope) + L"." + owner;
    }

    bool Offer(const std::wstring& name, const std::wstring& owner, uint64_t start, bool test) {
        if (!start || !ValidOwner(owner)) return false;
        Reset();
        const auto sid = owner.substr(0, owner.rfind(L'-'));
        handle_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE | READ_CONTROL, FALSE, name.c_str());
        if (handle_) return Map(FILE_MAP_WRITE) && ReadStart(test) == start;
        const auto acl = L"O:SYD:P(A;;GA;;;SY)(A;;GR;;;" + sid + L")";
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!test && !ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(),
                SDDL_REVISION_1, &descriptor, nullptr)) return false;
        SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
        handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(Ticket), name.c_str());
        const bool existing = GetLastError() == ERROR_ALREADY_EXISTS;
        if (descriptor) LocalFree(descriptor);
        if (!Map(FILE_MAP_WRITE)) return false;
        if (existing) return ReadStart(test) == start;
        view_->start = start;
        return true;
    }

    static void Restore(ChangeTracker& tracker, const std::wstring& directory, const std::wstring& test_scope) {
        if (directory.empty()) return;
        WIN32_FIND_DATAW entry{};
        const auto mask = directory + L"\\changes-S-*.bin";
        const auto find = FindFirstFileW(mask.c_str(), &entry);
        if (find == INVALID_HANDLE_VALUE) return;
        do {
            if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const std::wstring file = entry.cFileName;
            if (!file.starts_with(L"changes-") || !file.ends_with(L".bin")) continue;
            const auto owner = file.substr(8, file.size() - 12);
            if (!ValidOwner(owner)) continue;
            ChangeSession session;
            session.handle_ = OpenFileMappingW(FILE_MAP_READ | READ_CONTROL, FALSE, Name(owner, test_scope).c_str());
            if (session.Map(FILE_MAP_READ))
                tracker.Resume(owner, session.ReadStart(!test_scope.empty()), session.Relay());
        } while (FindNextFileW(find, &entry));
        FindClose(find);
    }

private:
    bool Map(DWORD access) {
        if (handle_) view_ = static_cast<Ticket*>(MapViewOfFile(handle_, access, 0, 0, sizeof(Ticket)));
        return view_ != nullptr;
    }
    static bool ValidOwner(const std::wstring& owner) {
        return owner.starts_with(L"S-1-") && owner.size() <= 200 &&
            owner.find_first_not_of(L"0123456789-", 1) == std::wstring::npos;
    }
    uint64_t ReadStart(bool test) const {
        if (!test) {
            PSID owner = nullptr;
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (GetSecurityInfo(handle_, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                    nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) return 0;
            const bool trusted = owner && IsWellKnownSid(owner, WinLocalSystemSid);
            LocalFree(sd);
            if (!trusted) return 0;
        }
        return view_->start;
    }
    HANDLE handle_ = nullptr;
    Ticket* view_ = nullptr;
};
}
