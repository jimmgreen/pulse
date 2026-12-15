#include "fileops_adapter.h"
#include "crash_guard.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

namespace pulse::extensions::native {
namespace {
using QueueEntry = PulseFileOperationQueueEntry;
using Snapshot = std::array<QueueEntry, PULSE_FILEOPS_QUEUE_MAX_REQUESTS>;
struct FlagScope {
    explicit FlagScope(bool& flag) : value(flag) { value = true; }
    ~FlagScope() { value = false; }
    bool& value;
};
PulseFileOperationSubscription NextSubscription() noexcept {
    static std::atomic<uint64_t> next{0};
    auto value = next.load();
    while (value != UINT64_MAX) {
        if (next.compare_exchange_weak(value, value + 1)) return value + 1;
    }
    return 0;
}
}

struct FileOpsAdapter::Impl {
    struct Subscriber {
        PulseFileOperationQueueFn callback;
        void* user;
        uint32_t pending = PULSE_FILEOPS_QUEUE_INITIAL;
    };
    CallerBinding caller;
    FileOpsBackend backend;
    DWORD thread = GetCurrentThreadId();
    bool closed = false;
    bool polling = false;
    bool notifying = false;
    bool active = false;
    uint64_t revision = 1;
    std::vector<QueueEntry> requests;
    std::map<PulseFileOperationSubscription, Subscriber> subscribers;
    std::function<void()> wake;
    explicit Impl(CallerBinding value, FileOpsBackend functions) : caller(std::move(value)), backend(std::move(functions)) {
        requests.reserve(PULSE_FILEOPS_QUEUE_MAX_REQUESTS);
    }
    PulseStatus Ready() const noexcept {
        if (GetCurrentThreadId() != thread || closed || !backend.live) return PULSE_ERROR_STATE;
        try { return backend.live(caller) ? PULSE_OK : PULSE_ERROR_STATE; }
        catch (...) { return PULSE_ERROR_STATE; }
    }
    PulseStatus Observe() const noexcept {
        if (Ready() != PULSE_OK) return PULSE_ERROR_STATE;
        if (!backend.can_observe || !backend.get) return PULSE_ERROR_UNAVAILABLE;
        try { return backend.can_observe(caller) ? PULSE_OK : PULSE_ERROR_PERMISSION; }
        catch (...) { return PULSE_ERROR_UNAVAILABLE; }
    }
    void Wake() noexcept {
        if (!wake || notifying || polling || subscribers.empty()) return;
        const FlagScope hold(notifying);
        try { wake(); } catch (...) {}
    }
    void Change(uint32_t flag) noexcept {
        ++revision;
        for (auto& [token, subscriber] : subscribers) {
            if (subscriber.pending != PULSE_FILEOPS_QUEUE_INITIAL) subscriber.pending |= flag;
        }
        Wake();
    }
    QueueEntry* Find(PulseFileOperationRequestId id) noexcept {
        for (auto& item : requests) {
            if (item.status.request_id == id) return &item;
        }
        return nullptr;
    }
    PulseStatus Track(PulseStatus status, uint32_t operation, PulseFileOperationRequestId* id) {
        if (status != PULSE_OK) { *id = 0; return status; }
        if (!*id || Find(*id)) { *id = 0; return PULSE_ERROR_STATE; }
        QueueEntry entry{sizeof(QueueEntry), operation, {}};
        entry.status.request_id = *id;
        requests.push_back(entry);
        Change(PULSE_FILEOPS_QUEUE_ADDED);
        return PULSE_OK;
    }
    PulseStatus Refresh(QueueEntry& item) noexcept {
        // The recycle-bin backend forgets a request on its first terminal read.
        // Retain that snapshot until explicit release or a consuming legacy read.
        if (item.status.terminal) return PULSE_OK;
        if (!backend.get) return PULSE_ERROR_STATE;
        const auto id = item.status.request_id;
        PulseFileOperation fresh{};
        fresh.size = sizeof(fresh);
        try {
            const auto status = backend.get(caller, id, &fresh);
            if (status != PULSE_OK) return status;
        } catch (...) { return PULSE_ERROR_UNAVAILABLE; }
        if (fresh.size < sizeof(fresh) || fresh.request_id != id) return PULSE_ERROR_STATE;
        const bool changed = item.status.size && std::memcmp(&item.status, &fresh, sizeof(fresh)) != 0;
        item.status = fresh;
        if (changed) Change(PULSE_FILEOPS_QUEUE_CHANGED);
        return PULSE_OK;
    }
    PulseStatus Capture(Snapshot& snapshot) noexcept {
        size_t index = 0;
        for (auto& item : requests) {
            const auto status = Refresh(item);
            if (status != PULSE_OK) return status;
            snapshot[index++] = item;
        }
        return PULSE_OK;
    }
    PulseStatus Consume(PulseFileOperationRequestId id) noexcept {
        try { if (backend.consume) backend.consume(caller, id); }
        catch (...) { return PULSE_ERROR_UNAVAILABLE; }
        std::erase_if(requests, [id](const auto& item) { return item.status.request_id == id; });
        Change(PULSE_FILEOPS_QUEUE_REMOVED);
        return PULSE_OK;
    }
};

namespace {
PulseStatus Submit(void* context, uint32_t operation, PulseFileOperationRequestId* id) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context); if (!self || !id) return PULSE_ERROR_ARGUMENT;
    *id = 0;
    if (self->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    try {
        if (operation != PULSE_FILEOPS_COPY_SELECTION_TO_OTHER_PANE &&
            operation != PULSE_FILEOPS_MOVE_SELECTION_TO_OTHER_PANE &&
            operation != PULSE_FILEOPS_DELETE_SELECTION_TO_RECYCLE_BIN)
            return PULSE_ERROR_ARGUMENT;
        if (self->requests.size() >= PULSE_FILEOPS_QUEUE_MAX_REQUESTS) return PULSE_ERROR_STATE;
        if (!self->backend.submit) return PULSE_ERROR_UNAVAILABLE;
        return self->Track(self->backend.submit(self->caller, operation, id), operation, id);
    } catch (...) { *id = 0; return PULSE_ERROR_UNAVAILABLE; }
}
PulseStatus Get(void* context, PulseFileOperationRequestId id, PulseFileOperation* out) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context); if (!self || !out || out->size < sizeof(PulseFileOperation)) return PULSE_ERROR_ARGUMENT;
    if (self->Ready() != PULSE_OK || !self->backend.get) return PULSE_ERROR_STATE;
    auto* item = self->Find(id);
    if (!item) return PULSE_ERROR_STATE;
    const auto status = self->Refresh(*item);
    if (status != PULSE_OK) return status;
    *out = item->status;
    if (out->terminal && (item->operation != PULSE_FILEOPS_COPY_DIRECTORY_TREE_TO_DIRECTORY || !out->total_items))
        return self->Consume(id);
    return PULSE_OK;
}
PulseStatus SubmitToDirectory(void* context, uint32_t operation, PulseDirectoryId directory,
    PulseFileOperationRequestId* id) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !id) return PULSE_ERROR_ARGUMENT;
    *id = 0;
    if (self->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    if (!directory || (operation != PULSE_FILEOPS_COPY_SELECTION_TO_DIRECTORY &&
        operation != PULSE_FILEOPS_MOVE_SELECTION_TO_DIRECTORY)) return PULSE_ERROR_ARGUMENT;
    try {
        if (self->requests.size() >= PULSE_FILEOPS_QUEUE_MAX_REQUESTS) return PULSE_ERROR_STATE;
        if (!self->backend.submit_to_directory) return PULSE_ERROR_UNAVAILABLE;
        const auto status = self->backend.submit_to_directory(self->caller, operation, directory, id);
        return self->Track(status, operation, id);
    } catch (...) { *id = 0; return PULSE_ERROR_UNAVAILABLE; }
}
PulseStatus SubmitEntries(void* context, uint32_t operation, PulseDirectoryId source, uint64_t snapshot,
    const uint64_t* entries, uint32_t count, PulseDirectoryId destination, PulseFileOperationRequestId* id) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !id) return PULSE_ERROR_ARGUMENT;
    *id = 0;
    if (self->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    if (!source || !snapshot || !destination || !entries || !count || count > 64 ||
        (operation != PULSE_FILEOPS_COPY_ENTRIES_TO_DIRECTORY && operation != PULSE_FILEOPS_MOVE_ENTRIES_TO_DIRECTORY))
        return PULSE_ERROR_ARGUMENT;
    try {
        if (self->requests.size() >= PULSE_FILEOPS_QUEUE_MAX_REQUESTS) return PULSE_ERROR_STATE;
        if (!self->backend.submit_entries) return PULSE_ERROR_UNAVAILABLE;
        const auto status = self->backend.submit_entries(self->caller, operation, source, snapshot,
            entries, count, destination, id);
        return self->Track(status, operation, id);
    } catch (...) { *id = 0; return PULSE_ERROR_UNAVAILABLE; }
}
PulseStatus SubmitDirectoryTree(void* context, PulseDirectoryId source, uint64_t snapshot, uint64_t entry,
    PulseDirectoryId destination, PulseFileOperationRequestId* id) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !id) return PULSE_ERROR_ARGUMENT;
    *id = 0;
    if (self->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    if (!source || !snapshot || !entry || !destination) return PULSE_ERROR_ARGUMENT;
    try {
        if (self->requests.size() >= PULSE_FILEOPS_QUEUE_MAX_REQUESTS) return PULSE_ERROR_STATE;
        if (!self->backend.submit_directory_tree) return PULSE_ERROR_UNAVAILABLE;
        const auto status = self->backend.submit_directory_tree(self->caller, source, snapshot, entry, destination, id);
        return self->Track(status, PULSE_FILEOPS_COPY_DIRECTORY_TREE_TO_DIRECTORY, id);
    } catch (...) { *id = 0; return PULSE_ERROR_UNAVAILABLE; }
}
PulseStatus GetItem(void* context, PulseFileOperationRequestId id, uint32_t index,
    char* path, uint32_t capacity, PulseFileOperationItem* out) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !id || !out || out->size < sizeof(PulseFileOperationItem) || (!path && capacity))
        return PULSE_ERROR_ARGUMENT;
    if (self->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    try {
        auto* item = self->Find(id);
        if (!item) return PULSE_ERROR_STATE;
        if (!self->backend.get_item) return PULSE_ERROR_UNAVAILABLE;
        const auto status = self->backend.get_item(self->caller, id, index, path, capacity, out);
        if (status == PULSE_OK && self->Refresh(*item) == PULSE_OK && item->status.terminal &&
            item->status.total_items && index >= item->status.total_items - 1) return self->Consume(id);
        return status;
    } catch (...) { return PULSE_ERROR_UNAVAILABLE; }
}
PulseStatus Cancel(void* context, PulseFileOperationRequestId id) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context); if (!self || !id) return PULSE_ERROR_ARGUMENT;
    if (self->Ready() != PULSE_OK || !self->backend.cancel) return PULSE_ERROR_STATE;
    try {
        if (!self->Find(id)) return PULSE_ERROR_STATE;
        const auto status = self->backend.cancel(self->caller, id);
        if (status == PULSE_OK) self->Wake();
        return status;
    }
    catch (...) { return PULSE_ERROR_UNAVAILABLE; }
}

PulseStatus List(void* context, QueueEntry* entries, uint32_t capacity, uint32_t* count) noexcept {
    if (count) *count = 0;
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !count || (!entries && capacity)) return PULSE_ERROR_ARGUMENT;
    const auto access = self->Observe();
    if (access != PULSE_OK) return access;
    const auto needed = static_cast<uint32_t>(self->requests.size());
    if (!entries || capacity < needed) {
        *count = needed;
        return entries ? PULSE_ERROR_ARGUMENT : PULSE_OK;
    }
    Snapshot snapshot{};
    const auto status = self->Capture(snapshot);
    if (status != PULSE_OK) return status;
    std::copy_n(snapshot.data(), needed, entries);
    *count = needed;
    return PULSE_OK;
}

PulseStatus Peek(void* context, PulseFileOperationRequestId id, PulseFileOperation* out) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !id || !out || out->size < sizeof(*out)) return PULSE_ERROR_ARGUMENT;
    const auto access = self->Observe();
    if (access != PULSE_OK) return access;
    auto* item = self->Find(id);
    if (!item) return PULSE_ERROR_STATE;
    const auto status = self->Refresh(*item);
    if (status == PULSE_OK) *out = item->status;
    return status;
}

PulseStatus Release(void* context, PulseFileOperationRequestId id) noexcept {
    PulseFileOperation value{};
    value.size = sizeof(value);
    const auto status = Peek(context, id, &value);
    if (status != PULSE_OK) return status;
    if (!value.terminal) return PULSE_ERROR_STATE;
    return static_cast<FileOpsAdapter::Impl*>(context)->Consume(id);
}

PulseStatus Subscribe(void* context, PulseFileOperationQueueFn callback, void* user,
                      PulseFileOperationSubscription* out) noexcept {
    if (out) *out = 0;
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !out || !callback) return PULSE_ERROR_ARGUMENT;
    const auto access = self->Observe();
    if (access != PULSE_OK) return access;
    if (self->subscribers.size() >= PULSE_FILEOPS_QUEUE_MAX_SUBSCRIPTIONS) return PULSE_ERROR_UNAVAILABLE;
    const auto token = NextSubscription();
    if (!token) return PULSE_ERROR_UNAVAILABLE;
    try {
        self->subscribers.emplace(token, FileOpsAdapter::Impl::Subscriber{callback, user});
    } catch (...) { return PULSE_ERROR_UNAVAILABLE; }
    *out = token;
    self->Wake();
    return PULSE_OK;
}

PulseStatus Unsubscribe(void* context, PulseFileOperationSubscription token) noexcept {
    auto* self = static_cast<FileOpsAdapter::Impl*>(context);
    if (!self || !token) return PULSE_ERROR_ARGUMENT;
    if (self->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    return self->subscribers.erase(token) ? PULSE_OK : PULSE_ERROR_STATE;
}
}
FileOpsAdapter::FileOpsAdapter(CallerBinding caller, FileOpsBackend backend) : impl_(std::make_shared<Impl>(std::move(caller), std::move(backend))) {}
FileOpsAdapter::~FileOpsAdapter() { Close(); }
PulseFileOpsV1 FileOpsAdapter::Table() const noexcept { return {sizeof(PulseFileOpsV1), PULSE_FILEOPS_VERSION_1, impl_.get(), Submit, Get, Cancel}; }
PulseFileOpsV2 FileOpsAdapter::TableV2() const noexcept {
    return {sizeof(PulseFileOpsV2), PULSE_FILEOPS_VERSION_2, impl_.get(), Submit, Get, Cancel, SubmitToDirectory};
}
PulseFileOpsV3 FileOpsAdapter::TableV3() const noexcept {
    return {sizeof(PulseFileOpsV3), PULSE_FILEOPS_VERSION_3, impl_.get(), Submit, Get, Cancel, SubmitToDirectory, SubmitEntries};
}
PulseFileOpsV4 FileOpsAdapter::TableV4() const noexcept {
    return {sizeof(PulseFileOpsV4), PULSE_FILEOPS_VERSION_4, impl_.get(), Submit, Get, Cancel,
        SubmitToDirectory, SubmitEntries, SubmitDirectoryTree, GetItem};
}
PulseFileOpsV5 FileOpsAdapter::TableV5() const noexcept {
    return {sizeof(PulseFileOpsV5), PULSE_FILEOPS_VERSION_5, impl_.get(), Submit, Get, Cancel,
        SubmitToDirectory, SubmitEntries, SubmitDirectoryTree, GetItem, List, Peek, Release, Subscribe, Unsubscribe};
}
PulseStatus FileOpsAdapter::Query(uint32_t version, void* output, uint32_t size) const noexcept {
    if (!output) return PULSE_ERROR_ARGUMENT;
    if (version < PULSE_FILEOPS_VERSION_1 || version > PULSE_FILEOPS_VERSION_5) return PULSE_ERROR_ABI;
    if (size < (version == PULSE_FILEOPS_VERSION_1 ? sizeof(PulseFileOpsV1) :
        version == PULSE_FILEOPS_VERSION_2 ? sizeof(PulseFileOpsV2) :
        version == PULSE_FILEOPS_VERSION_3 ? sizeof(PulseFileOpsV3) :
        version == PULSE_FILEOPS_VERSION_4 ? sizeof(PulseFileOpsV4) : sizeof(PulseFileOpsV5)))
        return PULSE_ERROR_ARGUMENT;
    if (impl_->Ready() != PULSE_OK) return PULSE_ERROR_STATE;
    if (version == PULSE_FILEOPS_VERSION_1) {
        const auto table = Table(); std::memcpy(output, &table, sizeof(table));
    } else if (version == PULSE_FILEOPS_VERSION_2) {
        const auto table = TableV2(); std::memcpy(output, &table, sizeof(table));
    } else if (version == PULSE_FILEOPS_VERSION_3) {
        const auto table = TableV3(); std::memcpy(output, &table, sizeof(table));
    } else if (version == PULSE_FILEOPS_VERSION_4) {
        const auto table = TableV4(); std::memcpy(output, &table, sizeof(table));
    } else {
        const auto table = TableV5(); std::memcpy(output, &table, sizeof(table));
    }
    return PULSE_OK;
}

void FileOpsAdapter::SetWake(std::function<void()> wake) {
    impl_->wake = std::move(wake);
    impl_->Wake();
}

bool FileOpsAdapter::HasSubscriptions() const noexcept {
    return GetCurrentThreadId() == impl_->thread && !impl_->closed && !impl_->subscribers.empty();
}

bool FileOpsAdapter::CallbackActive() const noexcept {
    return GetCurrentThreadId() == impl_->thread && impl_->active;
}

void FileOpsAdapter::Poll() noexcept {
    const auto self = impl_;
    if (!HasSubscriptions() || self->polling || self->notifying || self->Observe() != PULSE_OK) return;
    const FlagScope poll(self->polling);
    Snapshot entries{};
    if (self->Capture(entries) != PULSE_OK) return;
    const auto count = static_cast<uint32_t>(self->requests.size());
    const uint64_t revision = self->revision;
    std::array<PulseFileOperationSubscription, PULSE_FILEOPS_QUEUE_MAX_SUBSCRIPTIONS> pending{};
    size_t n = 0;
    for (const auto& [token, subscriber] : self->subscribers) {
        if (subscriber.pending) pending[n++] = token;
    }
    for (size_t i = 0; i < n; ++i) {
        // A preceding callback may consume a result or stop. Never deliver
        // an older snapshot to the remaining listeners after such a change.
        if (self->revision != revision || self->Observe() != PULSE_OK) break;
        const auto it = self->subscribers.find(pending[i]);
        if (it == self->subscribers.end()) continue;
        const auto callback = it->second.callback;
        void* const user = it->second.user;
        const auto changes = std::exchange(it->second.pending, 0u);
        const PulseFileOperationQueueEvent event{sizeof(PulseFileOperationQueueEvent), changes,
            revision, count ? entries.data() : nullptr, count, 0};
        const FlagScope hold(self->active);
        const crash_guard::CallScope scope(self->caller.Package().id.c_str());
        try { callback(user, &event); }
        catch (...) { self->subscribers.erase(pending[i]); }
    }
}

PulseStatus FileOpsAdapter::Close() noexcept {
    if (!impl_) return PULSE_OK;
    if (GetCurrentThreadId() != impl_->thread) return PULSE_ERROR_STATE;
    if (!impl_->closed) {
        impl_->closed = true;
        impl_->subscribers.clear();
        for (const auto& item : impl_->requests) {
            try { if (impl_->backend.cancel) impl_->backend.cancel(impl_->caller, item.status.request_id); } catch (...) {}
        }
        impl_->requests.clear();
        try { if (impl_->backend.release) impl_->backend.release(impl_->caller); } catch (...) {}
    }
    return PULSE_OK;
}
} // namespace pulse::extensions::native
