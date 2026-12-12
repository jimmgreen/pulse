// Runs the real stack scanner and popup offscreen. Fixtures are unique to this invocation.
#include "host/overlays/dock_stack_loader.h"
#include "../../../src/common/localization.h"

#include <cstdio>
#include <filesystem>
#include <future>

namespace fs = std::filesystem;
using namespace pulse::desktop::overlays;

namespace {

bool Touch(const fs::path& path, DWORD attributes = FILE_ATTRIBUTE_NORMAL, bool newest = false) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, attributes, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    if (newest) {
        FILETIME time{};
        GetSystemTimeAsFileTime(&time);
        ULARGE_INTEGER value{};
        value.LowPart = time.dwLowDateTime;
        value.HighPart = time.dwHighDateTime;
        value.QuadPart += 86400ull * 10000000;
        time.dwLowDateTime = value.LowPart;
        time.dwHighDateTime = value.HighPart;
        ok = SetFileTime(file, nullptr, nullptr, &time) != FALSE;
    }
    CloseHandle(file);
    return ok;
}

bool LatestOnly(const fs::path& first, const fs::path& next) {
    using namespace std::chrono_literals;
    const auto started = std::make_shared<std::promise<bool>>();
    const auto release = std::make_shared<std::promise<void>>();
    const auto stopped = std::make_shared<std::promise<bool>>();
    auto ready = started->get_future();
    auto rejected = stopped->get_future();
    DockStackLoader<DockStackListing> loader;
    const DWORD caller = GetCurrentThreadId();
    if (!loader.Start([first, started, stopped, caller, resume = release->get_future().share()](const auto& job) {
            auto old = ReadDockStackFolder(first.wstring(), DockStackSort::Name, job.stop);
            started->set_value(GetCurrentThreadId() != caller && job.Publish(std::move(old)));
            resume.wait();
            stopped->set_value(job.stop.stop_requested() && !job.Publish({{}, ERROR_INVALID_DATA}));
        })) return false;
    const bool first_ready = ready.wait_for(20s) == std::future_status::ready && ready.get() && loader.Ready();
    const bool second = loader.Start([next](const auto& job) {
        job.Publish(ReadDockStackFolder(next.wstring(), DockStackSort::Name, job.stop));
    });
    release->set_value();
    if (!first_ready || !second || !loader.Wait() || rejected.wait_for(1s) != std::future_status::ready ||
        !rejected.get()) return false;
    std::vector<DockStackListing> results;
    return loader.Take(results) && results.size() == 1 && results[0].error == ERROR_SUCCESS &&
           results[0].entries.size() == 1 && results[0].entries.front().name == L"current.txt" && !loader.Ready();
}

bool StopDuringRequest() {
    using namespace std::chrono_literals;
    auto started = std::make_shared<std::promise<void>>();
    auto resume = std::make_shared<std::promise<void>>();
    auto finished = std::make_shared<std::promise<bool>>();
    auto result = finished->get_future();
    {
        DockStackLoader<int> loader;
        if (!loader.Start([started, finished, signal = resume->get_future().share()](const auto& job) {
                started->set_value();
                const auto status = signal.wait_for(5s);
                finished->set_value(status == std::future_status::ready && job.stop.stop_requested() && !job.Publish(1));
            })) return false;
        if (started->get_future().wait_for(5s) != std::future_status::ready) return false;
        // The provider hasn't returned yet. Destroy the loader before letting it publish.
    }
    resume->set_value();
    return result.wait_for(5s) == std::future_status::ready && result.get();
}

bool Snapshot(DockStackPopup& popup, std::vector<uint32_t>& pixels, int& width, int& height) {
    return popup.RenderSnapshot(pixels, width, height) && width > 0 && height > 0 &&
           std::any_of(pixels.begin(), pixels.end(), [](uint32_t p) { return (p >> 24) > 200; });
}

bool SwitchDuringLoad(const fs::path& big, const fs::path& current) {
    using namespace std::chrono_literals;
    DockStackPopup popup;
    DockStackRequest request;
    request.headless = true;
    request.poll_headless = true;
    request.view = DockStackView::Grid;
    request.folder = big.wstring();
    request.work_screen = {0, 0, 1920, 1060};
    request.icon_screen = {900, 1000, 948, 1048};
    std::vector<uint32_t> pending, ready;
    int w = 0, h = 0;
    if (!popup.Show(request) || popup.EntryIndexByName(L"zz-newest.txt") >= 0 ||
        !Snapshot(popup, pending, w, h) || popup.LoadedIconCount() != 0) return false;
    request.folder = current.wstring();
    if (!popup.Show(request)) return false;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!popup.PollHeadlessEntries()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(1ms);
    }
    if (popup.LoadError() || popup.CurrentFolder() != current.wstring() || popup.EntryIndexByName(L"current.txt") != 0 ||
        popup.EntryIndexByName(L"zz-newest.txt") >= 0 || !Snapshot(popup, ready, w, h) || ready == pending) return false;
    request.folder = big.wstring();
    if (!popup.Show(request)) return false;
    popup.Close(false);
    return !popup.IsOpen() && !popup.PollHeadlessEntries() && popup.LoadedIconCount() == 0;
}

bool RetryAndNavigate(const fs::path& missing, float scale, bool dark) {
    DockStackPopup popup;
    DockStackRequest request;
    request.headless = true;
    request.view = DockStackView::List;
    request.folder = missing.wstring();
    request.title = L"Retry";
    request.icon_screen = {900, 1000, 948, 1048};
    request.work_screen = {0, 0, 1920, 1060};
    request.scale = scale;
    request.dark = dark;
    std::vector<uint32_t> error_frame, empty_frame, filled_frame;
    int w = 0, h = 0;
    if (!popup.Show(request) || !popup.LoadError() || !Snapshot(popup, error_frame, w, h)) return false;
    if (!fs::create_directory(missing)) return false;
    // The retry control is on the right side of the single status row.
    popup.SimulateClick(static_cast<float>(w) / scale - 72.0f, 82.0f);
    if (popup.LoadError() || !Snapshot(popup, empty_frame, w, h) || empty_frame == error_frame) return false;
    const auto sub = missing / L"Sub";
    if (!fs::create_directory(sub) || !Touch(sub / L"inside.txt") || !popup.Show(request) ||
        popup.EntryIndexByName(L"Sub") != 0 || !Snapshot(popup, filled_frame, w, h) || filled_frame == empty_frame) return false;
    const POINT center = popup.EntryCenterDip(0);
    popup.SimulateClick(static_cast<float>(center.x), static_cast<float>(center.y));
    if (popup.CurrentFolder() != sub.wstring() || popup.EntryIndexByName(L"inside.txt") != 0) return false;
    popup.SimulateClick(44.0f, 44.0f); // header back chevron
    if (popup.CurrentFolder() != missing.wstring() || popup.EntryIndexByName(L"Sub") != 0) return false;
    popup.Close(false);
    return !popup.IsOpen();
}

} // namespace

int main() {
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en");
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failed;
    };
    const auto repo = fs::absolute(fs::path(__FILE__)).parent_path().parent_path().parent_path().parent_path();
    if (!fs::is_regular_file(repo / L"scripts" / L"pulse_workspace.py")) {
        std::puts("[FAIL] Could not locate the workspace from the test source path.");
        return 1;
    }
    const auto base = repo / L"bench_data" / L"deskflow-1211" / L"stack";
    const auto root = base / (L"fixture-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(base);
    if (root.parent_path() != base || !fs::create_directory(root)) {
        std::puts("[FAIL] Could not create a private fixture directory.");
        return 1;
    }
    try {
        const auto big = root / L"large";
        const auto current = root / L"new";
        fs::create_directory(big);
        fs::create_directory(current);
        constexpr int count = 4100;
        bool created = Touch(current / L"current.txt");
        for (int i = 0; i < count && created; ++i) {
            created = Touch(big / (L"file" + std::to_wstring(i) + L".txt"));
        }
        created = created && Touch(big / L"zz-newest.txt", FILE_ATTRIBUTE_NORMAL, true) &&
                  Touch(big / L"thumbs.db") && Touch(big / L"desktop.ini") &&
                  Touch(big / L"ignored.txt", FILE_ATTRIBUTE_HIDDEN);
        check(created, "Created 4101 visible files plus excluded items");
        if (created) {
            const auto listing = ReadDockStackFolder(big.wstring(), DockStackSort::DateModified);
            check(!listing.error && listing.entries.size() == count + 1 && listing.entries.front().name == L"zz-newest.txt",
                  "Sort by modified time includes the newest item beyond the old 4000 limit");
            const auto named = ListDockStackFolder(big.wstring(), DockStackSort::Name);
            check(named.size() == count + 1 && named[2].name == L"file2.txt" && named.back().name == L"zz-newest.txt",
                  "Full-folder listing keeps natural order and excludes hidden and system metadata");
            DockStackPopup popup;
            DockStackRequest request;
            request.headless = true;
            request.folder = big.wstring();
            request.work_screen = {0, 0, 1920, 1060};
            request.icon_screen = {900, 1000, 948, 1048};
            std::vector<uint32_t> pixels;
            int w = 0, h = 0;
            check(popup.Show(request) && !popup.LoadError() && popup.EntryIndexByName(L"zz-newest.txt") == 0 &&
                      Snapshot(popup, pixels, w, h),
                  "Automatic fan displays the globally newest entry through the production worker");
            check(popup.LoadedIconCount() > 0 && popup.LoadedIconCount() <=
                      static_cast<size_t>(DockFanCapacity(992.0f)),
                  "Shell icons reach the render target and stay within the visible fan capacity");
            popup.Close(false);
            check(LatestOnly(big, current), "Navigation clears queued results and rejects late replies from the old folder");
            check(SwitchDuringLoad(big, current), "Offscreen popup renders loading, accepts only the latest folder and closes mid-load");
        }
        check(StopDuringRequest(), "A provider returning after loader destruction cannot publish");
        std::stop_source stop;
        stop.request_stop();
        const auto cancelled = ReadDockStackFolder(big.wstring(), DockStackSort::Name, stop.get_token());
        check(cancelled.error == ERROR_CANCELLED && cancelled.entries.empty(), "Cancelled scans never expose partial results");
        check(ReadDockStackFolder((root / L"missing").wstring(), DockStackSort::Name).error != ERROR_SUCCESS &&
                  ReadDockStackFolder((current / L"current.txt").wstring(), DockStackSort::Name).error != ERROR_SUCCESS,
              "A missing directory and a file are both errors");
        check(RetryAndNavigate(root / L"dark", 1.0f, true) && RetryAndNavigate(root / L"light", 1.5f, false),
              "List error, retry, empty state, subfolder and back render offscreen at 100% dark and 150% light");
        check(VisibleDockStackRange(4101, 6, 5, 100.0f, 0.0f) == DockStackRange{0, 30} &&
                  VisibleDockStackRange(4101, 6, 5, 100.0f, 164.0f) == DockStackRange{6, 42} &&
                  VisibleDockStackRange(4101, 6, 5, 100.0f, 67900.0f) == DockStackRange{4074, 4101} &&
                  VisibleDockStackRange(4101, 1, 14, 32.0f, 64.0f) == DockStackRange{2, 16},
              "Grid and list include only visible rows including clipped edges and the last partial row");
    } catch (const std::exception& error) {
        std::printf("[FAIL] Fixture or test error: %s\n", error.what());
        ++failed;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    check(!ec, "Private fixtures cleaned up");
    return failed ? 1 : 0;
}
