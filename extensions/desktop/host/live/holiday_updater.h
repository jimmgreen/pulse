// holiday_updater.h - keeps the public holidays current without waiting for a release: the State Council
// publishes next year's notice each November (and now and then amends one). A worker thread reads the
// year files cached in %LOCALAPPDATA%\Pulse\holidays, then fetches this year's and next year's from
// holiday-cn (jsDelivr first, GitHub as the fallback) when missing or a week old, and checks again daily.
// Every file is validated (model::CnHolidays::ParseYearJson) before it is saved or handed over.
// Stop never waits for the network: the worker owns its state and finishes a request in flight on its own.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <memory>
#include <string>
#include <vector>

namespace pulse::desktop::live {

class HolidayUpdater {
public:
    HolidayUpdater() = default;
    HolidayUpdater(const HolidayUpdater&) = delete;
    HolidayUpdater& operator=(const HolidayUpdater&) = delete;
    ~HolidayUpdater() { Stop(); }

    // `notify` gets `msg` each time year files are ready for TakeReady (on the UI thread).
    void Start(HWND notify, UINT msg, std::wstring cache_dir);
    void Stop() noexcept;
    // The year files (UTF-8 JSON, already validated) read or downloaded since the last call.
    std::vector<std::string> TakeReady();

    static std::wstring CachePath(const std::wstring& dir, int year);
    static std::wstring MirrorPath(size_t mirror, int year);
    static const wchar_t* MirrorHost(size_t mirror);
    static size_t MirrorCount();

    struct State;

private:
    std::shared_ptr<State> state_;
};

} // namespace pulse::desktop::live
