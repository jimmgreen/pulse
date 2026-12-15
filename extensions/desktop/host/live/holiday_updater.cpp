// holiday_updater.cpp - see holiday_updater.h.
#include "host/live/holiday_updater.h"

#include "host/live/widget_data.h"
#include "host/model/cn_calendar.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

namespace pulse::desktop::live {

struct HolidayUpdater::State {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    HWND notify = nullptr;
    UINT msg = 0;
    std::wstring dir;
    std::vector<std::string> ready;
};

namespace {

namespace fs = std::filesystem;

struct Mirror {
    const wchar_t* host;
    const wchar_t* prefix;   // + year + L".json"
};
constexpr Mirror kMirrors[] = {
    {L"cdn.jsdelivr.net", L"/gh/NateScarlet/holiday-cn@master/"},
    {L"fastly.jsdelivr.net", L"/gh/NateScarlet/holiday-cn@master/"},
    {L"raw.githubusercontent.com", L"/NateScarlet/holiday-cn/master/"},
};

constexpr auto kStale = std::chrono::hours(24 * 7);
constexpr auto kRecheck = std::chrono::hours(24);

bool ReadFile(const fs::path& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return !out.empty() && out.size() < (1u << 20);
}

bool WriteAtomically(const fs::path& path, const std::string& body) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.wstring() + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!f) return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool Valid(const std::string& body, int year) {
    int y = 0;
    std::vector<model::CnHolidays::Day> days;
    return model::CnHolidays::ParseYearJson(body, y, days) && y == year && !days.empty();
}

int ThisYear() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return st.wYear;
}

bool Stopped(HolidayUpdater::State& s) {
    std::lock_guard<std::mutex> lk(s.mu);
    return s.stop;
}

void Hand(HolidayUpdater::State& s, std::string json) {
    HWND to = nullptr;
    UINT msg = 0;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.stop) return;
        s.ready.push_back(std::move(json));
        to = s.notify;
        msg = s.msg;
    }
    if (to && msg) PostMessageW(to, msg, 0, 0);
}

void Run(std::shared_ptr<HolidayUpdater::State> state) {
    auto& s = *state;
    const std::wstring dir = s.dir;   // set before the thread started, never changed
    // 1. What is already on disk, at once (no network needed to show a downloaded year).
    const int now_year = ThisYear();
    for (int y = now_year - 1; y <= now_year + 1; ++y) {
        std::string body;
        if (ReadFile(HolidayUpdater::CachePath(dir, y), body) && Valid(body, y)) Hand(s, std::move(body));
    }
    // 2. This year's and next year's notice, when missing or a week old; then again once a day.
    for (;;) {
        const int year = ThisYear();
        for (int y = year; y <= year + 1; ++y) {
            if (Stopped(s)) return;
            const fs::path path = HolidayUpdater::CachePath(dir, y);
            std::error_code ec;
            const auto when = fs::last_write_time(path, ec);
            if (!ec && fs::file_time_type::clock::now() - when < kStale) continue;
            for (size_t m = 0; m < std::size(kMirrors); ++m) {
                std::string body;
                if (Stopped(s)) return;
                if (!HttpsGetText(kMirrors[m].host, HolidayUpdater::MirrorPath(m, y), body) || !Valid(body, y)) continue;
                std::string old;
                const bool same = ReadFile(path, old) && old == body;
                if (Stopped(s)) return;
                WriteAtomically(path, body);   // also refreshes the file's time when nothing changed
                if (!same) Hand(s, std::move(body));
                break;
            }
        }
        std::unique_lock<std::mutex> lk(s.mu);
        if (s.cv.wait_for(lk, kRecheck, [&] { return s.stop; })) return;
    }
}

} // namespace

std::wstring HolidayUpdater::CachePath(const std::wstring& dir, int year) {
    return (fs::path(dir) / (std::to_wstring(year) + L".json")).wstring();
}
std::wstring HolidayUpdater::MirrorPath(size_t mirror, int year) {
    return std::wstring(kMirrors[mirror % std::size(kMirrors)].prefix) + std::to_wstring(year) + L".json";
}
const wchar_t* HolidayUpdater::MirrorHost(size_t mirror) { return kMirrors[mirror % std::size(kMirrors)].host; }
size_t HolidayUpdater::MirrorCount() { return std::size(kMirrors); }

void HolidayUpdater::Start(HWND notify, UINT msg, std::wstring cache_dir) {
    if (state_ || cache_dir.empty()) return;
    state_ = std::make_shared<State>();
    state_->notify = notify;
    state_->msg = msg;
    state_->dir = std::move(cache_dir);
    std::thread(Run, state_).detach();
}

void HolidayUpdater::Stop() noexcept {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        state_->stop = true;
        state_->notify = nullptr;
        state_->ready.clear();
    }
    state_->cv.notify_all();
    state_.reset();   // the worker keeps its own reference and ends at its next check
}

std::vector<std::string> HolidayUpdater::TakeReady() {
    if (!state_) return {};
    std::lock_guard<std::mutex> lk(state_->mu);
    return std::exchange(state_->ready, {});
}

} // namespace pulse::desktop::live
