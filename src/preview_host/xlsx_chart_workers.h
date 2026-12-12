#pragma once

#include <windows.h>
#include <wincodec.h>

#include "xlsx_charts.h"
#include "preview_codec_utils.h"
#include "request_cancel.h"

#include <algorithm>
#include <atomic>

namespace pulse::preview::xlsx {

// Each rendering thread owns a Direct2D factory. Keep successive batches on a
// bounded pool so a long workbook cannot populate the entire process pool.
class ChartWorkerPool {
public:
    ChartWorkerPool() noexcept {
        InitializeThreadpoolEnvironment(&env_);
        if (pool_) {
            SetThreadpoolThreadMaximum(pool_, 3);
            SetThreadpoolCallbackPool(&env_, pool_);
        }
    }
    ~ChartWorkerPool() {
        DestroyThreadpoolEnvironment(&env_);
        if (pool_) CloseThreadpool(pool_);
    }
    ChartWorkerPool(const ChartWorkerPool&) = delete;
    ChartWorkerPool& operator=(const ChartWorkerPool&) = delete;

    PTP_WORK Create(PTP_WORK_CALLBACK callback, void* context) noexcept {
        return pool_ ? CreateThreadpoolWork(callback, context, &env_) : nullptr;
    }

private:
    PTP_POOL pool_ = CreateThreadpool(nullptr);
    TP_CALLBACK_ENVIRON env_{};
};

struct ChartBatch {
    std::span<ChartRenderJob> jobs;
    const std::vector<unsigned>& theme;
    RequestCancelState cancel;
    std::atomic_size_t next{0};

    void Consume() noexcept {
        while (!IsCurrentRequestCancelled()) {
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= jobs.size()) break;
            jobs[index].Render(theme);
        }
    }

    static void CALLBACK Worker(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
        auto& batch = *static_cast<ChartBatch*>(context);
        RequestCancelScope scope(batch.cancel.slot, batch.cancel.request_id);
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
        batch.Consume();
        codec_utils::ReleaseSharedWicFactory();
        CoUninitialize();
    }
};

inline void RenderChartBatch(std::span<ChartRenderJob> jobs, const std::vector<unsigned>& theme) noexcept {
    if (jobs.empty() || IsCurrentRequestCancelled()) return;
    size_t largest = 1;
    for (const auto& job : jobs) largest = (std::max)(largest, size_t{job.width} * job.height);
    // Bound simultaneous raster surfaces without scaling down the chart.
    const size_t concurrency = (std::min)({jobs.size(), size_t{GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)},
                                          (12u * 1024u * 1024u) / largest});
    ChartBatch batch{jobs, theme, CurrentRequestCancelState()};
    if (concurrency <= 1) return batch.Consume();
    static ChartWorkerPool pool;
    auto work = pool.Create(ChartBatch::Worker, &batch);
    if (!work) return batch.Consume();
    for (size_t i = 1; i < concurrency; ++i) SubmitThreadpoolWork(work);
    batch.Consume();
    // The caller has claimed every remaining job or observed cancellation.
    WaitForThreadpoolWorkCallbacks(work, TRUE);
    CloseThreadpoolWork(work);
}

} // namespace pulse::preview::xlsx
