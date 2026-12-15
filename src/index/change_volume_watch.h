#pragma once
#include "change_session.h"
#include "index_protocol.h"
#include "../fs/fs_watch.h"
#include <bit>
#include <deque>
#include <memory>

namespace pulse::index {

// Ordinary local volumes without a journal need a recursive watch. Keep the
// removal-aware DirWatch in the user process and buffer only the handoff window.
class ChangeVolumeWatch {
public:
    void Configure(uint32_t mask, const std::shared_ptr<ChangeSession>& ticket, const std::wstring& fixture) {
        if (mask == UINT32_MAX || (mask == mask_ && ticket == ticket_)) return;
        watches_.clear();
        mask_ = mask;
        ticket_ = ticket;
        if (!ticket) {
            events_.clear();
            bytes_ = 0;
            gap_ = false;
            return;
        }
        for (unsigned i = 0; i < 26; ++i) {
            if (!(mask & (1u << i))) continue;
            const std::wstring root = fixture.empty()
                ? std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":\\" : fixture + L"\\";
            if (fixture.empty()) {
                const auto type = GetDriveTypeW(root.c_str());
                if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
            }
            auto watch = std::make_unique<fs::DirWatch>();
            if (watch->Start(root, [this, ticket, root, i](bool overflow, std::vector<fs::DirNotifyEvent> events) {
                    if (ticket->Relay() & (1u << i)) Capture(root, overflow, events);
                }, true)) watches_.push_back(std::move(watch));
        }
    }

    uint32_t Armed() const {
        if (watches_.size() != static_cast<size_t>(std::popcount(mask_))) return UINT32_MAX;
        for (const auto& watch : watches_) if (!watch->Armed()) return UINT32_MAX;
        return mask_;
    }
    bool NeedsFlush() {
        std::lock_guard lock(mu_);
        return gap_ || bytes_ >= kIndexMaxRequestPayload ||
            (!events_.empty() && GetTickCount64() - first_tick_ >= 60000);
    }
    bool Send(HANDLE pipe, auto&& exchange) {
        for (;;) {
            std::unique_lock lock(mu_);
            if (!gap_ && events_.empty()) return true;
            ipc::PayloadWriter writer;
            const bool gap = gap_;
            writer.PutU32(gap);
            gap_ = false;
            size_t count = 0;
            for (const auto& e : events_) {
                if (writer.data().size() + Size(e) > kIndexMaxRequestPayload || count == 256) break;
                writer.PutU64(e.time);
                writer.PutU32(static_cast<uint32_t>(e.kind));
                writer.PutU32(e.is_dir);
                writer.PutString(e.path);
                writer.PutString(e.old_path);
                ++count;
            }
            lock.unlock();
            const bool ok = exchange(pipe, REQ_IDX_CHANGE_OBSERVED, writer.data());
            lock.lock();
            if (!ok) { gap_ |= gap; return false; }
            for (size_t i = 0; i < count; ++i) {
                bytes_ -= Size(events_.front());
                events_.pop_front();
            }
        }
    }
private:
    static size_t Size(const ChangeRecord& e) {
        return 24 + (e.path.size() + e.old_path.size()) * sizeof(wchar_t);
    }
    void Capture(const std::wstring& root, bool overflow, const std::vector<fs::DirNotifyEvent>& events) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        const auto now = ((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000 - 11644473600ULL;
        std::lock_guard lock(mu_);
        gap_ |= overflow;
        for (const auto& item : events) {
            if (item.action == FILE_ACTION_RENAMED_OLD_NAME) continue;
            if (item.name.empty() || events_.size() >= 4096 || bytes_ >= 1024 * 1024) { gap_ = true; break; }
            ChangeRecord e;
            e.time = now;
            e.path = root + item.name;
            const auto base = std::wstring_view(item.name).substr(item.name.find_last_of(L'\\') + 1);
            if (base.starts_with(L"pulse-index") || (base.starts_with(L"changes-") &&
                (base.ends_with(L".bin") || base.ends_with(L".bin.log") || base.ends_with(L".bin.tmp")))) continue;
            switch (item.action) {
            case FILE_ACTION_ADDED: e.kind = ChangeKind::Created; break;
            case FILE_ACTION_REMOVED: e.kind = ChangeKind::Deleted; break;
            case FILE_ACTION_MODIFIED: e.kind = ChangeKind::Modified; break;
            case FILE_ACTION_RENAMED_NEW_NAME:
                if (item.old_name.empty()) { gap_ = true; continue; }
                e.kind = ChangeKind::Renamed;
                e.old_path = root + item.old_name;
                break;
            default: gap_ = true; continue;
            }
            if (e.kind == ChangeKind::Created || e.kind == ChangeKind::Renamed) {
                const DWORD attrs = GetFileAttributesW((L"\\\\?\\" + e.path).c_str());
                e.is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
            }
            if (Size(e) + 4 > kIndexMaxRequestPayload) { gap_ = true; continue; }
            if (events_.empty()) first_tick_ = GetTickCount64();
            bytes_ += Size(e);
            events_.push_back(std::move(e));
        }
    }
    uint32_t mask_ = 0;
    std::shared_ptr<ChangeSession> ticket_;
    std::mutex mu_;
    std::deque<ChangeRecord> events_;
    size_t bytes_ = 0;
    ULONGLONG first_tick_ = 0;
    bool gap_ = false;
    std::vector<std::unique_ptr<fs::DirWatch>> watches_;
};
}
