// Replays multi-root delete selections against MultiRootEta: the shown interval
// must contain the true remaining time most of the time, and appear early.
#include "../ops/multi_root_eta.h"
#include <cstdio>
#include <random>
#include <vector>

using namespace pulse::ops;
static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

struct Replay { double coverage = 0; double first_range_s = -1; int samples = 0; double mean_rel_width = 0; };

// Roots processed in order; the estimator is sampled every 100 ms.
static Replay Run(const std::vector<double>& root_ms) {
    MultiRootEta eta;
    eta.Reset(root_ms.size());
    double total = 0;
    for (double v : root_ms) total += v;
    Replay r;
    int inside = 0, ranged = 0;
    double width = 0;
    double t = 0;
    size_t i = 0;
    double root_start = 0;
    for (double tick = 0; tick < total; tick += 100) {
        while (i < root_ms.size() && root_start + root_ms[i] <= tick) {
            eta.RootDone(static_cast<uint64_t>(root_ms[i]));
            root_start += root_ms[i];
            ++i;
        }
        const double remaining = (total - tick) / 1000.0;
        const auto e = eta.Estimate(1, static_cast<uint64_t>(tick), static_cast<uint64_t>(tick), i < root_ms.size(),
                                    static_cast<uint64_t>(tick - root_start), nullptr);
        if (e.stage == EtaStage::Range) {
            ++ranged;
            if (r.first_range_s < 0) r.first_range_s = tick / 1000.0;
            // Allow the rounding of a whole second.
            if (remaining >= e.lower_seconds - 1.0 && remaining <= e.upper_seconds + 1.0) ++inside;
            width += (e.upper_seconds - e.lower_seconds) / (std::max)(1.0, remaining);
        }
        (void)t;
    }
    r.samples = ranged;
    r.coverage = ranged ? static_cast<double>(inside) / ranged : 0;
    r.mean_rel_width = ranged ? width / ranged : 0;
    return r;
}

int main() {
    std::mt19937 rng(7);
    {   // 120 equal folders of 500 files at ~4,270 items/s: the del-many fixture.
        std::vector<double> roots(120, 117.0);
        const auto r = Run(roots);
        std::printf("  uniform: cov %.2f first %.1fs width %.2f\n", r.coverage, r.first_range_s, r.mean_rel_width);
        check(r.coverage >= 0.9, "uniform roots: interval holds the true remaining time");
        check(r.first_range_s >= 0 && r.first_range_s <= 1.0, "uniform roots: a range within the first second");
    }
    {   // Same fixture on a slow disk (fresh files): ~0.75 s per folder.
        std::lognormal_distribution<double> d(std::log(750.0), 0.2);
        std::vector<double> roots(120);
        for (auto& v : roots) v = d(rng);
        const auto r = Run(roots);
        std::printf("  slow-jitter: cov %.2f first %.1fs width %.2f\n", r.coverage, r.first_range_s, r.mean_rel_width);
        check(r.coverage >= 0.85, "jittered roots: interval holds the true remaining time");
        check(r.first_range_s >= 0 && r.first_range_s <= 3.0, "jittered roots: a range within three seconds");
    }
    {   // Mixed sizes (lognormal sigma 0.8): still useful, wider.
        std::lognormal_distribution<double> d(std::log(300.0), 0.8);
        std::vector<double> roots(80);
        for (auto& v : roots) v = d(rng);
        const auto r = Run(roots);
        std::printf("  mixed: cov %.2f first %.1fs width %.2f\n", r.coverage, r.first_range_s, r.mean_rel_width);
        check(r.coverage >= 0.75, "mixed roots: interval mostly holds");
    }
    {   // Small files first, then one huge folder: the outlier must not get a confident short range.
        std::vector<double> roots(30, 40.0);
        roots.push_back(60000.0);
        MultiRootEta eta;
        eta.Reset(roots.size());
        for (int i = 0; i < 30; ++i) eta.RootDone(40);
        const auto early = eta.Estimate(1, 5000, 5000, true, 200, nullptr);
        const auto late = eta.Estimate(1, 20000, 20000, true, 15000, nullptr);
        check(late.stage == EtaStage::Unknown, "a root far past every sample reports Unknown, not a short range");
        (void)early;
    }
    {   // Last root: its own range is the selection's.
        MultiRootEta eta;
        eta.Reset(4);
        for (int i = 0; i < 3; ++i) eta.RootDone(1000);
        OperationEta cur; cur.task_id = 1; cur.stage = EtaStage::Range; cur.lower_seconds = 20; cur.upper_seconds = 30;
        const auto e = eta.Estimate(1, 9000, 9000, true, 2000, &cur);
        check(e.stage == EtaStage::Range && e.lower_seconds == 20 && e.upper_seconds == 30, "last root passes its own range through");
    }
    {   // Too few samples early: learning, then unknown, never a fabricated range.
        MultiRootEta eta;
        eta.Reset(10);
        eta.RootDone(5000);
        check(eta.Estimate(1, 1500, 1500, true, 1000, nullptr).stage == EtaStage::Learning, "one sample, early: still learning");
        check(eta.Estimate(1, 6000, 6000, true, 1000, nullptr).stage == EtaStage::Unknown, "one sample, later: unknown");
        check(eta.Estimate(1, 6000, 6000, true, 1000, nullptr).lower_seconds == 0, "one sample: no range");
    }
    {   // Skipped roots shrink the remainder without becoming samples.
        MultiRootEta eta;
        eta.Reset(10);
        for (int i = 0; i < 4; ++i) eta.RootDone(1000);
        for (int i = 0; i < 5; ++i) eta.RootSettledWithoutSample();
        const auto e = eta.Estimate(1, 9000, 9000, true, 500, nullptr);
        check(e.stage == EtaStage::Finishing || (e.stage == EtaStage::Range && e.upper_seconds <= 2), "skips leave only the current root");
    }
    std::printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
