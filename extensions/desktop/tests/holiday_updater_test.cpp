// holiday_updater_test.cpp - the holiday updater end to end, on the real network and a temporary folder only:
// this year's and next year's notice are downloaded, validated and saved; a second start hands them back from
// disk at once; Stop never waits for a request. Needs internet access (holiday-cn on jsDelivr or GitHub).
#include "host/live/holiday_updater.h"
#include "host/model/cn_calendar.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>

using namespace pulse::desktop;

namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}
double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

int main() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / (L"pulse-holiday-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::remove_all(dir, ec);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const int year = st.wYear;

    std::vector<std::string> got;
    double fetch_ms = 0;
    {
        live::HolidayUpdater up;
        const double t0 = NowMs();
        up.Start(nullptr, 0, dir.wstring());
        while (NowMs() - t0 < 60000 && got.size() < 2) {
            for (auto& j : up.TakeReady()) got.push_back(std::move(j));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        fetch_ms = NowMs() - t0;
        const double s0 = NowMs();
        up.Stop();
        Check(NowMs() - s0 < 200, "stop returns at once");
    }
    std::printf("       downloaded %zu year files in %.0f ms\n", got.size(), fetch_ms);
    model::CnHolidays h;
    bool parsed = !got.empty();
    for (const auto& j : got) parsed = parsed && h.MergeYearJson(j);
    Check(parsed && fs::exists(live::HolidayUpdater::CachePath(dir.wstring(), year)),
          "this year's notice is downloaded, valid and saved");
    if (!fs::exists(live::HolidayUpdater::CachePath(dir.wstring(), year + 1)))
        std::printf("       next year's notice (%d) is not published yet, or did not download\n", year + 1);
    bool no_temp = true;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == L".tmp") no_temp = false;
    Check(no_temp, "no temporary file is left behind");

    {
        live::HolidayUpdater up;
        const double t0 = NowMs();
        up.Start(nullptr, 0, dir.wstring());
        std::vector<std::string> again;
        while (NowMs() - t0 < 2000 && again.empty()) {
            again = up.TakeReady();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const double ms = NowMs() - t0;
        up.Stop();
        std::printf("       cached files back in %.0f ms\n", ms);
        Check(!again.empty() && ms < 1000, "a second start hands the saved files back from disk at once");
    }
    fs::remove_all(dir, ec);
    std::printf("Holiday updater: %d cases, %d failures\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
