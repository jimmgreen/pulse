#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <exception>

namespace pulse::index {

// Shared only by the fallback full-name scan. Windows retires idle workers.
// The query thread participates and can finish the scan even if no helper
// starts, including when allocation of a pool or work item fails.
class IndexMatchWorkers {
public:
    static constexpr unsigned kMaxLanes = 8;

    IndexMatchWorkers() {
        InitializeThreadpoolEnvironment(&environment_);
        if (pool_) {
            SetThreadpoolThreadMaximum(pool_, kMaxLanes - 1);
            SetThreadpoolCallbackPool(&environment_, pool_);
        }
    }
    ~IndexMatchWorkers() {
        DestroyThreadpoolEnvironment(&environment_);
        if (pool_) CloseThreadpool(pool_);
    }
    IndexMatchWorkers(const IndexMatchWorkers&) = delete;
    IndexMatchWorkers& operator=(const IndexMatchWorkers&) = delete;

    template<class Scan>
    void Run(unsigned lanes, const Scan& scan) {
        lanes = (std::min)(lanes, kMaxLanes);
        struct Batch {
            const Scan& scan;
            unsigned lanes;
            std::atomic<unsigned> next{0};
            std::array<std::exception_ptr, kMaxLanes> failures{};

            void Drain() noexcept {
                for (;;) {
                    const unsigned lane = next.fetch_add(1, std::memory_order_relaxed);
                    if (lane >= lanes) return;
                    try {
                        scan(lane);
                    } catch (...) {
                        failures[lane] = std::current_exception();
                        return;
                    }
                }
            }
            static void CALLBACK Work(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
                static_cast<Batch*>(context)->Drain();
            }
        } batch{scan, lanes};
        PTP_WORK work = pool_ && lanes > 1 ? CreateThreadpoolWork(Batch::Work, &batch, &environment_) : nullptr;
        if (work) {
            for (unsigned i = 1; i < lanes; ++i) SubmitThreadpoolWork(work);
        }
        batch.Drain();
        if (work) {
            // No callback can outlive the stack-owned batch or its query.
            WaitForThreadpoolWorkCallbacks(work, TRUE);
            CloseThreadpoolWork(work);
        }
        for (const auto& failure : batch.failures)
            if (failure) std::rethrow_exception(failure);
    }

private:
    PTP_POOL pool_ = CreateThreadpool(nullptr);
    TP_CALLBACK_ENVIRON environment_{};
};

} // namespace pulse::index
