#pragma once
#include "document_office_phases.h"
#include "../common/current_user_security.h"
#include "../common/runtime_log.h"
#include <array>
#include <atomic>
#include <exception>

namespace pulse::index::office_phase {
// Accessed under DocumentWorker's mutex. Child writes are independent and
// atomic. Losing diagnostics at any point must not change document admission,
// validation, IPC, the timeout, or how a search result is classified.
class ParentView : private PageView {
public:
    void Launched(HANDLE process, DWORD pid) noexcept {
        worker_pid_ = pid;
        if (active_) pid_ = pid;
        if (!diagnostics::runtime::Enabled()) return;
        try {
            wchar_t name[96]{};
            static CurrentUserSecurityAttributes security;
            if (!security || !PageName(process, pid, name)) return;
            HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, security.get(), PAGE_READWRITE, 0, sizeof(Page), name);
            if (!section) return;
            if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(section); return; }
            Map(section);
            if (page_) page_->signature = magic;
        } catch (...) {}
    }

    void Begin(const std::wstring& path) noexcept {
        const auto dot = path.rfind(L'.');
        active_ = dot != path.npos && (!_wcsicmp(path.c_str() + dot, L".docx") ||
            !_wcsicmp(path.c_str() + dot, L".xlsx") || !_wcsicmp(path.c_str() + dot, L".pptx")) &&
            diagnostics::runtime::Enabled();
        if (!active_) return;
        start_ = DocumentMicros();
        system_measured_ = SystemTimes(start_idle_, start_total_);
        marks_.fill(0); received_.fill(0);
        pid_ = 0;
        armed_ = cold_ = false;
        resumed_ = sent_ = 0;
    }
    void Resuming() noexcept { if (active_) { resumed_ = DocumentMicros(); cold_ = true; } }
    void Sending() noexcept {
        if (!active_) return;
        pid_ = worker_pid_;
        if (page_) for (unsigned i = static_cast<unsigned>(Phase::Open); i < count; ++i)
            InterlockedExchange64(&page_->mark[i], 0);
        armed_ = true;
        sent_ = DocumentMicros();
    }
    enum class Received { Begin, Header, Body, Completion };
    void Record(Received item) noexcept {
        if (active_) received_[static_cast<unsigned>(item)] = DocumentMicros();
    }
    void Detach() noexcept {
        if (active_) {
            if (armed_) Snapshot();
            else if (cold_ && pid_ && worker_pid_ == pid_ && page_)
                for (unsigned i = 0; i < static_cast<unsigned>(Phase::Open); ++i)
                    marks_[i] = static_cast<uint64_t>(InterlockedCompareExchange64(&page_->mark[i], 0, 0));
        }
        armed_ = false;
        worker_pid_ = 0;
        Close();
    }
    void Finish(DWORD error, const DocumentReadMetrics& metrics) noexcept {
        if (!active_) return;
        active_ = false;
        const auto end = DocumentMicros();
        const auto elapsed = end - start_;
        if (error == ERROR_CANCELLED || (elapsed < 1000000 && error != ERROR_TIMEOUT) || !TakeSlot(error, end)) return;
        if (armed_) Snapshot();
        const auto at = [&](uint64_t stamp) { return stamp && stamp >= start_ && stamp <= end ? stamp - start_ : 0ull; };
        unsigned last = 0;
        uint64_t last_at = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!marks_[i] || marks_[i] < start_ || marks_[i] > end) { marks_[i] = 0; continue; }
            if (marks_[i] > last_at) { last = i + 1; last_at = marks_[i]; }
        }
        using namespace diagnostics::runtime;
        const auto sample = NextId();
        const auto level = error == ERROR_TIMEOUT ? Level::Error : Level::Warning;
        uint64_t idle = 0, total = 0;
        const bool measured = system_measured_ && SystemTimes(idle, total) && total > start_total_ &&
            idle >= start_idle_ && idle - start_idle_ <= total - start_total_;
        const auto busy = measured ? 1000 - (idle - start_idle_) * 1000 / (total - start_total_) : 0;
        Event("document_office_slow", {{"sample", sample}, {"child_pid", pid_}, {"error", error},
            {"elapsed_us", elapsed}, {"cold", cold_}, {"last_stage", last}, {"stage_age_us", last ? end - last_at : 0},
            {"admission_us", metrics.admission_wait_us}, {"create_us", metrics.process_start_us},
            {"resume_at_us", at(resumed_)}, {"sent_at_us", at(sent_)}}, level);
        // Offsets from this read (after obtaining the worker), not overlapping
        // durations. In a warm read the first three cold-start offsets are zero.
        Event("document_office_phases", {{"sample", sample}, {"main", at(marks_[0])}, {"com", at(marks_[1])},
            {"ready", at(marks_[2])}, {"open", at(marks_[3])}, {"package", at(marks_[4])},
            {"partset", at(marks_[5])}, {"enumerator", at(marks_[6])}, {"walk", at(marks_[7])},
            {"parse", at(marks_[8])}, {"reply", at(marks_[9])}, {"cleanup", at(marks_[10])}}, level);
        Event("document_office_returns", {{"sample", sample}, {"completion_start", at(marks_[11])},
            {"begin_received", at(received_[0])}, {"header_received", at(received_[1])},
            {"body_received", at(received_[2])}, {"completion_received", at(received_[3])},
            {"parts_done", at(marks_[12])}, {"extracted", at(marks_[13])}, {"child_cpu_us", metrics.attempt_cpu_us},
            {"ipc_wait_us", metrics.response_us}, {"system_busy_permille", busy}, {"system_sampled", measured}}, level);
    }
private:
    void Snapshot() noexcept {
        if (!page_) return;
        for (unsigned i = cold_ ? 0 : static_cast<unsigned>(Phase::Open); i < count; ++i)
            marks_[i] = static_cast<uint64_t>(InterlockedCompareExchange64(&page_->mark[i], 0, 0));
    }
    static bool SystemTimes(uint64_t& idle, uint64_t& total) noexcept {
        FILETIME i{}, k{}, u{};
        if (!GetSystemTimes(&i, &k, &u)) return false;
        const auto ticks = [](FILETIME t) { return (uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
        idle = ticks(i); total = ticks(k) + ticks(u);
        return true;
    }
    static bool TakeSlot(DWORD error, uint64_t now) noexcept {
        // Separate quotas: a slow success cannot hide the next timeout.
        static std::atomic<uint64_t> last[3]{};
        auto& slot = last[error == ERROR_TIMEOUT ? 2 : error ? 1 : 0];
        auto old = slot.load(std::memory_order_relaxed);
        return (!old || (now >= old && now - old >= 30000000)) &&
            slot.compare_exchange_strong(old, now, std::memory_order_relaxed);
    }
    DWORD worker_pid_ = 0, pid_ = 0;
    bool active_ = false, armed_ = false, cold_ = false;
    bool system_measured_ = false;
    uint64_t start_idle_ = 0, start_total_ = 0;
    uint64_t start_ = 0, resumed_ = 0, sent_ = 0;
    std::array<uint64_t, count> marks_{};
    std::array<uint64_t, 4> received_{};
};
}
