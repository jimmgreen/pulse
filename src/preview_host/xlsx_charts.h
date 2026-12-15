// Rendering stays in the presentation host. Standalone table readers do not
// link Direct2D, DirectWrite, WIC or the optional PNG encoder.
#pragma once

#include <array>
#include <span>
#include <utility>
#include <vector>

namespace pulse::preview::xlsx {

inline bool (*g_chart_renderer)(const std::vector<unsigned char>& xml, unsigned width_px, unsigned height_px,
                                const std::vector<unsigned>& theme, std::vector<unsigned char>& png) = nullptr;

struct ChartRenderJob {
    std::vector<unsigned char> xml;
    unsigned width = 0;
    unsigned height = 0;
    std::vector<unsigned char>* png = nullptr;

    void Render(const std::vector<unsigned>& theme) noexcept {
        try {
            if (g_chart_renderer(xml, width, height, theme, *png)) return;
        } catch (...) {
            // A bad chart must not discard the rest of the sheet.
        }
        png->clear();
    }
};

inline void (*g_chart_render_batch)(std::span<ChartRenderJob>, const std::vector<unsigned>&) noexcept = nullptr;

// XML is owned by the queue. The caller retains distinct, stable output slots
// until Drain returns and publishes the results in spreadsheet drawing order.
class ChartRenderQueue {
public:
    explicit ChartRenderQueue(const std::vector<unsigned>& theme) noexcept : theme_(theme) {}
    ~ChartRenderQueue() { Drain(); }
    ChartRenderQueue(const ChartRenderQueue&) = delete;
    ChartRenderQueue& operator=(const ChartRenderQueue&) = delete;

    bool Submit(std::vector<unsigned char>&& xml, unsigned width, unsigned height,
                std::vector<unsigned char>& png) noexcept {
        if (!g_chart_renderer || !width || !height || xml.empty() || count_ == jobs_.size()) return false;
        png.clear();
        jobs_[count_++] = {std::move(xml), width, height, &png};
        return true;
    }

    void Drain() noexcept {
        if (!count_) return;
        const std::span<ChartRenderJob> batch(jobs_.data(), count_);
        if (count_ > 1 && g_chart_render_batch) {
            g_chart_render_batch(batch, theme_);
        } else {
            for (auto& job : batch) job.Render(theme_);
        }
        for (auto& job : batch) job = {};
        count_ = 0;
    }

private:
    const std::vector<unsigned>& theme_;
    std::array<ChartRenderJob, 4> jobs_;
    size_t count_ = 0;
};

} // namespace pulse::preview::xlsx
