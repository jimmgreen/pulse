#pragma once
#include "operation_eta.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pulse::ops {

// Whole-selection countdown for a delete of several selected roots.
//
// The per-root estimator only sees the folder being deleted, so with many roots
// its interval is not a countdown for the selection. This model times each
// finished root (active time, authorization waits excluded) and projects the
// roots still to come from those samples, plus what the current root still needs.
// The interval widens with the spread of the samples; a selection whose roots
// differ wildly (or a current root far bigger than any seen) reports Unknown.
// Advisory presentation only, like OperationEta.
class MultiRootEta {
public:
    void Reset(uint64_t total_roots) {
        total_ = total_roots;
        settled_ = 0;
        samples_ = 0;
        sum_ms_ = sum_sq_ms_ = 0.0;
        max_ms_ = 0.0;
    }
    // A root finished after `active_ms` of work.
    void RootDone(uint64_t active_ms) {
        ++settled_;
        const double ms = (std::max)(0.05, static_cast<double>(active_ms));
        ++samples_;
        sum_ms_ += ms;
        sum_sq_ms_ += ms * ms;
        max_ms_ = (std::max)(max_ms_, ms);
    }
    // A root skipped, refused or failed: it leaves the remaining work but says
    // nothing about the cost of the others.
    void RootSettledWithoutSample() { ++settled_; }

    uint64_t Settled() const { return settled_; }
    uint64_t Samples() const { return samples_; }

    // `current_active_ms`: work time spent on the root in flight (0 between roots).
    // `current`: the in-flight root's own advisory, used when it is a Range.
    OperationEta Estimate(uint64_t task_id, uint64_t now_tick, uint64_t elapsed_ms,
                          bool root_in_flight, uint64_t current_active_ms,
                          const OperationEta* current) const {
        OperationEta result;
        result.task_id = task_id;
        result.sample_tick = now_tick;
        if (current && current->has_processed_items) {
            result.has_processed_items = true;
            result.processed_items = current->processed_items;
        }
        result.stage = elapsed_ms < kLearningMs ? EtaStage::Learning : EtaStage::Unknown;
        if (settled_ >= total_) {
            result.stage = EtaStage::Finishing;
            return result;
        }
        const uint64_t after_current = total_ - settled_ - (root_in_flight ? 1 : 0);
        const bool current_range = root_in_flight && current && current->task_id == task_id &&
            (current->stage == EtaStage::Range || current->stage == EtaStage::Finishing);
        // The last root's own interval is the whole remaining selection.
        if (after_current == 0 && current_range) {
            OperationEta last = *current;
            last.sample_tick = now_tick;
            return last;
        }
        if (samples_ < kMinSamples || sum_ms_ < kMinSampledMs) return result;
        const double k = static_cast<double>(samples_);
        const double mean = sum_ms_ / k;
        const double var = (std::max)(0.0, sum_sq_ms_ / k - mean * mean);
        const double cv = mean > 0.0 ? std::sqrt(var) / mean : 0.0;
        if (!(mean > 0.0) || cv > kMaxSpread) return result;
        double current_ms = 0.0;
        if (root_in_flight) {
            const double spent = static_cast<double>(current_active_ms);
            if (current_range) {
                current_ms = 500.0 * static_cast<double>(current->lower_seconds + current->upper_seconds);
            } else {
                // Far past any root seen so far: an outlier of unknown size.
                if (spent > (std::max)(kOutlierFactor * mean, max_ms_ * 1.5) && spent > 1500.0) return result;
                current_ms = (std::max)(mean - spent, 0.1 * mean);
            }
        }
        const double rest = static_cast<double>(after_current);
        const double central_ms = rest * mean + current_ms;
        // Mean error from the samples plus the spread of the roots still to come.
        const double u = std::clamp(0.08 + 1.2 * cv * std::sqrt(1.0 / k + 1.0 / (std::max)(1.0, rest)), 0.08, 0.7);
        const double central = central_ms / 1000.0;
        if (central < 1.0) {
            result.stage = EtaStage::Finishing;
            return result;
        }
        result.lower_seconds = (std::max)(uint64_t{1}, static_cast<uint64_t>(std::floor(central * (1.0 - u))));
        result.upper_seconds = (std::max)(result.lower_seconds + 1, static_cast<uint64_t>(std::ceil(central * (1.0 + u))));
        result.stage = EtaStage::Range;
        result.source = EtaSource::DirectorySamples;
        return result;
    }

private:
    static constexpr uint64_t kLearningMs = 3000;
    static constexpr uint64_t kMinSamples = 3;
    static constexpr double kMinSampledMs = 300.0;
    static constexpr double kMaxSpread = 2.5;
    static constexpr double kOutlierFactor = 4.0;
    uint64_t total_ = 0;
    uint64_t settled_ = 0;
    uint64_t samples_ = 0;
    double sum_ms_ = 0.0, sum_sq_ms_ = 0.0, max_ms_ = 0.0;
};

} // namespace pulse::ops
