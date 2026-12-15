#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <thread>
#include <utility>

namespace pulse::app::dup {
struct RecycleDemand { uint64_t total = 0, largest = 0; };
struct RecycleCapacity { bool known = false, available = false; uint64_t limit = 0, used = 0; };
enum class RecycleDecisionKind { Unknown, Room, Tight, Permanent };
struct RecycleDecision {
    RecycleDecisionKind kind = RecycleDecisionKind::Unknown;
    wchar_t drive = L'?';
    uint64_t free = 0;
};

inline void AddRecycleDemand(RecycleDemand& out, uint64_t bytes) {
    out.total += bytes > UINT64_MAX - out.total ? UINT64_MAX - out.total : bytes;
    if (out.largest < bytes) out.largest = bytes;
}

template<class Query>
RecycleDecision PlanRecycle(const std::map<wchar_t, RecycleDemand>& demand, Query&& query,
                            const std::atomic<bool>& cancel) {
    RecycleDecision result, tight, permanent;
    bool seen = false, insufficient = false, refused = false;
    for (const auto& [drive, files] : demand) {
        if (cancel.load()) return {};
        const RecycleCapacity cap = drive ? query(drive, files.largest, cancel) : RecycleCapacity{true, false};
        if (cancel.load() || !cap.known || (cap.available && !cap.limit)) return {};
        if (!cap.available || files.largest > cap.limit) {
            if (!refused) permanent = {RecycleDecisionKind::Permanent, drive ? drive : L'?', 0};
            refused = true;
            continue;
        }
        const uint64_t free = cap.limit > cap.used ? cap.limit - cap.used : 0;
        if (!seen || free < result.free) result = {RecycleDecisionKind::Room, drive, free};
        seen = true;
        if (files.total > free && (!insufficient || free < tight.free)) {
            tight = {RecycleDecisionKind::Tight, drive, free};
            insufficient = true;
        }
    }
    if (cancel.load()) return {};
    if (refused) return permanent;
    return insufficient ? tight : result;
}

inline bool NeedsPermanentDelete(const RecycleCapacity& cap, uint64_t bytes) {
    return cap.known && (!cap.available || (cap.limit && bytes > cap.limit));
}

struct RecycleProbeJob {
    std::map<wchar_t, RecycleCapacity> capacities;
    std::atomic<bool> cancel{false}, ready{false};
    RecycleDecision decision;
};

// No UI references are retained. Publish the complete result before posting
// the wakeup; the owner must still validate the job and current tab.
template<class Query, class Notify>
bool StartRecycleProbe(std::shared_ptr<RecycleProbeJob> job, std::map<wchar_t, RecycleDemand> demand,
                       Query query, Notify notify, std::function<void()> prepare = {}) {
    try {
        std::thread([job = std::move(job), demand = std::move(demand), query, notify, prepare = std::move(prepare)] {
            try {
                if (prepare) prepare();
                job->decision = PlanRecycle(demand, [&](wchar_t drive, uint64_t largest, const auto& cancel) {
                    const auto cap = query(drive, largest, cancel);
                    job->capacities[drive] = cap;
                    return cap;
                }, job->cancel);
            } catch (...) {}
            job->ready.store(true, std::memory_order_release);
            notify();
        }).detach();
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace pulse::app::dup
