#pragma once

#include "host/overlays/dock_trace.h"
#include <dwmapi.h>

#include <atomic>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace pulse::desktop::overlays {

// Only the window thread can make a thumbnail visible. The producer registers
// invisible handles in order and never reads the preview's mutable state.
class DockPreviewQueue {
public:
    static constexpr UINT kReady = WM_APP + 41; // private preview window procedure
    struct Card {
        size_t index{};
        HWND source{};
        DWORD thread{}, process{};
        HTHUMBNAIL handle{};
        SIZE size{};
        dock_trace::Counter registration{};

        bool Current() const noexcept {
            DWORD pid = 0;
            return thread && GetWindowThreadProcessId(source, &pid) == thread && process == pid &&
                   IsWindowVisible(source);
        }
    };

    ~DockPreviewQueue() {
        for (const auto& card : cards_)
            if (card.handle) DwmUnregisterThumbnail(card.handle);
    }

    void Add(size_t index, HWND source) {
        Card card{index, source};
        card.thread = GetWindowThreadProcessId(source, &card.process);
        cards_.push_back(card);
    }

    size_t Count() const noexcept { return cards_.size(); }
    bool Ready() const noexcept { return taken_ < published_.load(std::memory_order_acquire); }
    bool Done() const noexcept { return taken_ == cards_.size(); }
    bool Pending(size_t index) const noexcept {
        return !Done() && index >= cards_[taken_].index;
    }

    static bool Start(const std::shared_ptr<DockPreviewQueue>& queue, HWND destination) noexcept {
        queue->destination_ = destination;
        queue->owner_ = GetCurrentThreadId();
        queue->trace_ = dock_trace::active != nullptr;
        auto* job = new (std::nothrow) std::shared_ptr<DockPreviewQueue>(queue);
        if (job && TrySubmitThreadpoolCallback(Run, job, nullptr)) return true;
        delete job;
        return false;
    }

    void Cancel() noexcept { canceled_.store(true, std::memory_order_release); }

    // A wake carries no pointers. Even a stale message can only advance the
    // queue currently owned by the window.
    void Wake() noexcept {
        if (!posted_.exchange(true) && !PostMessageW(destination_, kReady, 0, 0))
            posted_.store(false);
    }
    void Acknowledge() noexcept { posted_.store(false); }

    Card Take() noexcept {
        auto& slot = cards_[taken_++];
        Card result = slot;
        slot.handle = nullptr;
        if (dock_trace::active && result.registration.calls) {
            auto& total = (*dock_trace::active)[static_cast<size_t>(dock_trace::Stage::PreviewRegister)];
            total.calls += result.registration.calls;
            total.total += result.registration.total;
            if (total.longest < result.registration.longest) total.longest = result.registration.longest;
        }
        return result;
    }

private:
    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* raw) noexcept {
        std::unique_ptr<std::shared_ptr<DockPreviewQueue>> job(static_cast<std::shared_ptr<DockPreviewQueue>*>(raw));
        auto& q = **job;
        for (size_t i = 0; i < q.cards_.size(); ++i) {
            if (q.canceled_.load(std::memory_order_acquire) ||
                GetWindowThreadProcessId(q.destination_, nullptr) != q.owner_) return;
            auto& card = q.cards_[i];
            if (card.Current()) {
                LARGE_INTEGER start{};
                if (q.trace_) QueryPerformanceCounter(&start);
                if (SUCCEEDED(DwmRegisterThumbnail(q.destination_, card.source, &card.handle)) && card.handle) {
                    if (FAILED(DwmQueryThumbnailSourceSize(card.handle, &card.size))) card.size = {};
                }
                if (q.trace_) dock_trace::Record(card.registration, start);
            }
            if (q.canceled_.load(std::memory_order_acquire)) return;
            q.published_.store(i + 1, std::memory_order_release);
            q.Wake();
        }
    }

    HWND destination_{};
    DWORD owner_{};
    bool trace_{};
    std::vector<Card> cards_;
    size_t taken_{};
    std::atomic<size_t> published_{};
    std::atomic<bool> posted_{}, canceled_{};
};

} // namespace pulse::desktop::overlays
