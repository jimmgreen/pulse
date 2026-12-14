#pragma once
#include "../ipc/protocol.h"
#include "change_tracking.h"
#include "folder_size_protocol.h"
#include <windows.h>
#include <string>
#include <vector>

namespace pulse::index {
inline constexpr uint32_t kFeedRequest = 7, kFeedResponse = 107, kFeedMagic = 0x58444950;
struct FileFeedPage {
    uint64_t epoch = 0, sequence = 0, next = 0;
    bool ready = false, done = false, gap = false;
    std::vector<ChangeRecord> records;
};
inline void PutFeedPage(ipc::PayloadWriter& w, const FileFeedPage& page) {
    w.PutU32(1); w.PutU64(page.epoch); w.PutU64(page.sequence); w.PutU64(page.next);
    w.PutU32((page.ready ? 1u : 0u) | (page.done ? 2u : 0u) | (page.gap ? 4u : 0u));
    w.PutU32(static_cast<uint32_t>(page.records.size()));
    for (const auto& record : page.records) {
        w.PutU64(record.id); w.PutU64(record.file_id); w.PutU64(record.time);
        w.PutU32(static_cast<uint32_t>(record.kind)); w.PutU32(record.is_dir ? 1u : 0u);
        w.PutString(record.path); w.PutString(record.old_path);
    }
}
// Dedicated connection, used only off the window thread. The event interrupts
// both connect/retry and overlapped transfers when scope or process changes.
class IndexFeedConnection {
public:
    explicit IndexFeedConnection(HANDLE cancel) : cancel_(cancel) {}
    ~IndexFeedConnection() { Close(); }

    bool SupportsFolderSizeV2() const noexcept { return v2_supported_; }

    // Auto-uses V2 when host advertises FSV2, else transparently falls back to V1.
    bool FolderSizes(const std::vector<std::wstring>& paths, std::vector<IndexedFolderSize>& values,
                     uint64_t* revision = nullptr) {
        if (paths.empty() || paths.size() > kFolderSizeBatch) return false;
        if (!EnsureConnected()) return false;
        // The folder-size worker outlives its requests. A completed batch
        // must not keep an otherwise unused search host alive indefinitely.
        struct Batch {
            HANDLE& pipe;
            ~Batch() {
                if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
            }
        } batch{pipe_};
        // Peek briefly for the host's initial unsolicited status frame so even
        // the very first query upgrades to V2 without stalling mock V1 fixtures.
        if (!status_seen_) DrainPendingStatus(2);
        const bool use_v2 = v2_supported_;
        ipc::PayloadWriter request;
        request.PutU32(use_v2 ? 2u : 1u);
        request.PutU32(static_cast<uint32_t>(paths.size()));
        for (const auto& path : paths) {
            if (path.size() > 32768) return false;
            request.PutString(path);
        }
        if (request.data().size() > 256 * 1024) return false;
        ipc::MsgHeader header{};
        header.magic = kFeedMagic;
        header.type = use_v2 ? kFolderSizeV2Request : kFolderSizeRequest;
        header.request_id = NextRequestId();
        header.payload_size = static_cast<uint32_t>(request.data().size());
        const uint32_t expected_id = header.request_id;
        const uint32_t expected_type = use_v2 ? kFolderSizeV2Response : kFolderSizeResponse;
        if (!Transfer(&header, sizeof(header), true, 750) ||
            !Transfer(const_cast<uint8_t*>(request.data().data()), header.payload_size, true, 750)) {
            Close();
            return false;
        }
        const auto deadline = GetTickCount64() + 750;
        for (;;) {
            if (GetTickCount64() >= deadline || (cancel_ && WaitForSingleObject(cancel_, 0) == WAIT_OBJECT_0)) {
                Close();
                return false;
            }
            if (!Transfer(&header, sizeof(header), false, 750) || header.magic != kFeedMagic ||
                header.payload_size > 128 * 1024) {
                Close();
                return false;
            }
            std::vector<uint8_t> bytes(header.payload_size);
            if (!bytes.empty() && !Transfer(bytes.data(), header.payload_size, false, 750)) {
                Close();
                return false;
            }
            if (header.type == 101) {
                ParseStatusCapabilities(bytes.data(), bytes.size());
                continue;
            }
            if (header.type != expected_type || (use_v2 && header.request_id != expected_id)) {
                Close();
                return false;
            }
            ipc::PayloadReader reader(bytes.data(), bytes.size());
            if (use_v2) {
                uint64_t rev = 0;
                if (!ReadFolderSizesV2(reader, paths.size(), rev, values)) {
                    Close();
                    return false;
                }
                if (revision) *revision = rev;
                return true;
            }
            if (!ReadFolderSizes(reader, paths.size(), values)) {
                Close();
                return false;
            }
            if (revision) *revision = last_status_revision_;
            return true;
        }
    }

    // One-shot batch query for all direct child directories of `parent_path`
    // (with revision short-circuit). Returns false only on transport/protocol
    // error; on legacy hosts without FSV2 returns true with result.supported==false.
    bool FolderSizeChildren(const std::wstring& parent_path, uint64_t known_revision,
                            IndexedFolderChildrenResult& result) {
        result = {};
        if (parent_path.empty() || parent_path.size() > 32768) return false;
        if (!EnsureConnected()) return false;
        if (!status_seen_) DrainPendingStatus(15);
        if (!v2_supported_) {
            result.supported = false;
            return true;
        }
        ipc::PayloadWriter request;
        request.PutU32(1u);
        request.PutU64(known_revision);
        request.PutString(parent_path);
        if (request.data().size() > 256 * 1024) return false;
        ipc::MsgHeader header{};
        header.magic = kFeedMagic;
        header.type = kFolderSizeChildrenRequest;
        header.request_id = NextRequestId();
        header.payload_size = static_cast<uint32_t>(request.data().size());
        const uint32_t expected_id = header.request_id;
        if (!Transfer(&header, sizeof(header), true, 750) ||
            !Transfer(const_cast<uint8_t*>(request.data().data()), header.payload_size, true, 750)) {
            Close();
            return false;
        }
        const auto deadline = GetTickCount64() + 1000;
        for (;;) {
            if (GetTickCount64() >= deadline || (cancel_ && WaitForSingleObject(cancel_, 0) == WAIT_OBJECT_0)) {
                Close();
                return false;
            }
            if (!Transfer(&header, sizeof(header), false, 1000) || header.magic != kFeedMagic ||
                header.payload_size > 4 * 1024 * 1024) {
                Close();
                return false;
            }
            std::vector<uint8_t> bytes(header.payload_size);
            if (!bytes.empty() && !Transfer(bytes.data(), header.payload_size, false, 1000)) {
                Close();
                return false;
            }
            if (header.type == 101) {
                ParseStatusCapabilities(bytes.data(), bytes.size());
                continue;
            }
            if (header.type != kFolderSizeChildrenResponse || header.request_id != expected_id) {
                Close();
                return false;
            }
            ipc::PayloadReader reader(bytes.data(), bytes.size());
            if (!ReadFolderSizeChildren(reader, result)) {
                Close();
                return false;
            }
            return true;
        }
    }

    bool Request(bool changes, const std::wstring& root, uint64_t epoch, uint64_t cursor, FileFeedPage& page) {
        if (!EnsureConnected()) return false;
        ipc::PayloadWriter request;
        request.PutU32(1); request.PutU32(changes ? 1u : 0u); request.PutString(root); request.PutU64(epoch); request.PutU64(cursor);
        ipc::MsgHeader header{}; header.magic = kFeedMagic; header.type = kFeedRequest; header.payload_size = static_cast<uint32_t>(request.data().size());
        if (!Transfer(&header, sizeof(header), true) || !Transfer(const_cast<uint8_t*>(request.data().data()), header.payload_size, true)) { Close(); return false; }
        for (;;) {
            if (!Transfer(&header, sizeof(header), false) || header.magic != kFeedMagic || header.payload_size > 8 * 1024 * 1024) { Close(); return false; }
            std::vector<uint8_t> bytes(header.payload_size);
            if (!bytes.empty() && !Transfer(bytes.data(), header.payload_size, false)) { Close(); return false; }
            // Hosts also send status broadcasts to connected clients.
            if (header.type == 101) {
                ParseStatusCapabilities(bytes.data(), bytes.size());
                continue;
            }
            if (header.type != kFeedResponse) { Close(); return false; }
            ipc::PayloadReader r(bytes.data(), bytes.size()); uint32_t version = 0, flags = 0, count = 0;
            if (!r.GetU32(version) || version != 1 || !r.GetU64(page.epoch) || !r.GetU64(page.sequence) || !r.GetU64(page.next) || !r.GetU32(flags) || !r.GetU32(count) || count > 1024) return false;
            page.ready = (flags & 1) != 0; page.done = (flags & 2) != 0; page.gap = (flags & 4) != 0; page.records.clear();
            for (uint32_t i = 0; i < count; ++i) {
                ChangeRecord record; uint32_t kind = 0, directory = 0;
                if (!r.GetU64(record.id) || !r.GetU64(record.file_id) || !r.GetU64(record.time) || !r.GetU32(kind) || kind > 5 || !r.GetU32(directory) || !r.GetString(record.path) || !r.GetString(record.old_path)) return false;
                record.kind = static_cast<ChangeKind>(kind); record.is_dir = directory != 0; page.records.push_back(std::move(record));
            }
            return r.remaining() == 0;
        }
    }

private:
    bool EnsureConnected() {
        if (pipe_ != INVALID_HANDLE_VALUE) return true;
        v2_supported_ = false;
        status_seen_ = false;
        last_status_revision_ = 0;
        wchar_t override_name[256]{};
        const auto n = GetEnvironmentVariableW(L"PULSE_INDEX_FEED_PIPE", override_name, 256);
        const std::wstring name = n && n < 256 ? override_name : L"\\\\.\\pipe\\PulseIndex";
        pipe_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        return pipe_ != INVALID_HANDLE_VALUE;
    }

    uint32_t NextRequestId() noexcept {
        if (++next_request_id_ == 0) ++next_request_id_;
        return next_request_id_;
    }

    void ParseStatusCapabilities(const uint8_t* p, size_t n) {
        status_seen_ = true;
        ipc::PayloadReader r(p, n);
        uint32_t ready = 0, count = 0, pinyin = 0, version = 0;
        uint64_t rev = 0;
        std::wstring text;
        if (!r.GetU32(ready) || !r.GetU32(count) || !r.GetString(text)) return;
        if (!r.GetU32(pinyin) || !r.GetU64(rev) || !r.GetU32(version) || version != 1) return;
        last_status_revision_ = rev;
        uint32_t cap = 0;
        while (r.GetU32(cap)) {
            if (cap == kFolderSizeV2Capability) v2_supported_ = true;
        }
    }

    // Consume any unsolicited RSP_IDX_STATUS (101) already queued by the host on connect.
    // Never blocks indefinitely on mock servers that omit unsolicited status broadcasts.
    void DrainPendingStatus(DWORD max_wait_ms) {
        if (pipe_ == INVALID_HANDLE_VALUE) return;
        const ULONGLONG deadline = GetTickCount64() + max_wait_ms;
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) {
                Close();
                return;
            }
            if (avail >= sizeof(ipc::MsgHeader)) {
                ipc::MsgHeader hdr{};
                DWORD peeked = 0;
                if (!PeekNamedPipe(pipe_, &hdr, sizeof(hdr), &peeked, &avail, nullptr) ||
                    peeked < sizeof(hdr) || hdr.magic != kFeedMagic || hdr.type != 101 ||
                    hdr.payload_size > 65536) {
                    return;
                }
                if (!Transfer(&hdr, sizeof(hdr), false, 200)) { Close(); return; }
                std::vector<uint8_t> bytes(hdr.payload_size);
                if (!bytes.empty() && !Transfer(bytes.data(), hdr.payload_size, false, 200)) { Close(); return; }
                ParseStatusCapabilities(bytes.data(), bytes.size());
                // Drain any additional already-queued status frames without extra wait.
                max_wait_ms = 0;
                continue;
            }
            if (status_seen_ || max_wait_ms == 0 || GetTickCount64() >= deadline) return;
            if (cancel_ && WaitForSingleObject(cancel_, 0) == WAIT_OBJECT_0) return;
            Sleep(1);
        }
    }

    bool Transfer(void* value, DWORD count, bool write, DWORD timeout = 5000) {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool ok = true;
        if (!event) return false;
        auto* bytes = static_cast<uint8_t*>(value);
        while (count) {
            if (cancel_ && WaitForSingleObject(cancel_, 0) == WAIT_OBJECT_0) { ok = false; break; }
            OVERLAPPED operation{}; operation.hEvent = event; ResetEvent(event); DWORD done = 0;
            BOOL result = write ? WriteFile(pipe_, bytes, count, &done, &operation) : ReadFile(pipe_, bytes, count, &done, &operation);
            if (!result && GetLastError() == ERROR_IO_PENDING) {
                HANDLE events[]{event, cancel_};
                const DWORD wait = WaitForMultipleObjects(cancel_ ? 2u : 1u, events, FALSE, timeout);
                if (wait != WAIT_OBJECT_0) { CancelIoEx(pipe_, &operation); GetOverlappedResult(pipe_, &operation, &done, TRUE); ok = false; break; }
                result = GetOverlappedResult(pipe_, &operation, &done, FALSE);
            }
            if (!result || !done) { ok = false; break; }
            bytes += done; count -= done;
        }
        CloseHandle(event);
        return ok;
    }

    void Close() {
        if (pipe_ != INVALID_HANDLE_VALUE) { CloseHandle(pipe_); pipe_ = INVALID_HANDLE_VALUE; }
        v2_supported_ = false;
        status_seen_ = false;
        last_status_revision_ = 0;
    }

    HANDLE cancel_ = nullptr, pipe_ = INVALID_HANDLE_VALUE;
    bool v2_supported_ = false;
    bool status_seen_ = false;
    uint64_t last_status_revision_ = 0;
    uint32_t next_request_id_ = 0;
};
} // namespace pulse::index
