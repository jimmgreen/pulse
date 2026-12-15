#include "host/group_refresh.h"
#include <cstdio>
#include <chrono>
#include <objbase.h>
#include <filesystem>
#include <fstream>

using namespace pulse::desktop;
namespace fs = std::filesystem;
namespace {
int failed;
void Check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failed;
}
std::vector<refresh::Result> Wait(refresh::DirectoryRefresh& reader) {
    const auto until = GetTickCount64() + 15000;
    while (GetTickCount64() < until) {
        auto batch = reader.Take();
        if (!batch.empty()) return batch;
        Sleep(5);
    }
    return {};
}
std::atomic_int slow_count;
bool Controlled(refresh::Result& out, const std::atomic_bool& cancel) {
    if (out.request.path == L"slow") {
        ++slow_count;
        while (!cancel) Sleep(1);
        return true;
    }
    return true;
}
struct Temp {
    fs::path dir;
    ~Temp() { std::error_code ec; fs::remove_all(dir, ec); }
};
}
// A/B only the mapped-directory part of a change notification. Both policies read the
// same on-disk data with the production enumerator. No desktop, rendering or watcher delay.
int MeasureRefresh(const fs::path& root) {
    using Clock = std::chrono::steady_clock;
    constexpr int groups = 6, files = 320, rounds = 32;
    constexpr UINT message = WM_APP + 41;
    model::DesktopModelState state;
    for (int i = 0; i < groups; ++i) {
        auto dir = root / std::to_wstring(i);
        if (!fs::create_directory(dir)) return 2;
        model::DesktopGroup g;
        g.id = std::to_string(i);
        g.mapped_folder_path = dir.wstring();
        state.groups.push_back(std::move(g));
        for (int j = 0; j < files; ++j) {
            std::ofstream f(dir / (std::to_wstring(j) + L".txt"));
            f << j;
            if (!f) return 2;
        }
    }
    auto foreground = state;
    HWND notify = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    if (!notify) return 2;
    refresh::GroupRefresh queue;
    std::vector<double> all, apply, elapsed;
    auto millis = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    auto full = [&](bool record) {
        const auto t = Clock::now();
        for (const auto& g : foreground.groups)
            if (!refresh::QueryFolderIdentity(g.mapped_folder_path)) return false;
        std::vector<model::DesktopItem> items;
        for (const auto& g : foreground.groups) {
            auto batch = mount::EnumerateDirectoryItems(g.mapped_folder_path, g.id, 500);
            for (auto& item : batch) items.push_back(std::move(item));
        }
        foreground.items = std::move(items);
        if (record) all.push_back(millis(t, Clock::now()));
        return foreground.items.size() == groups * files;
    };
    if (!full(false)) return 2;
    state.items = foreground.items;
    auto incremental = [&](int index, bool record) {
        const auto t = Clock::now();
        queue.Notify(state, {state.groups[index].mapped_folder_path}, notify, message);
        const auto sent = Clock::now();
        MSG msg{};
        while (!PeekMessageW(&msg, notify, message, message, PM_REMOVE)) {
            if (MsgWaitForMultipleObjectsEx(0, nullptr, 10000, QS_POSTMESSAGE, 0) != WAIT_OBJECT_0) return false;
        }
        const auto ready = Clock::now();
        auto delta = queue.Apply(state, queue.worker.Take());
        const auto end = Clock::now();
        if (record) {
            apply.push_back(millis(t, sent) + millis(ready, end));
            elapsed.push_back(millis(t, end));
        }
        return delta.groups.size() == 1 && delta.groups.contains(state.groups[index].id) &&
               state.items.size() == groups * files;
    };
    for (int j = 0; j < groups; ++j) if (!incremental(j, false)) return 2;
    for (int i = 0; i < rounds; ++i) {
        int j = i % groups;
        const auto file = fs::path(state.groups[j].mapped_folder_path) / L"0.txt";
        { std::ofstream f(file); f << std::string(i + 1, 'x'); if (!f) return 2; }
        if (i % 2 ? (!full(true) || !incremental(j, true)) : (!incremental(j, true) || !full(true))) return 2;
        auto matches = [&](const auto& s) {
            return std::count_if(s.items.begin(), s.items.end(), [&](const auto& item) {
                return item.path == file.native() && item.size_bytes == static_cast<uint64_t>(i + 1);
            }) == 1;
        };
        if (!matches(foreground) || !matches(state)) return 1;
        std::printf("round=%d full_ms=%.3f incremental_caller_ms=%.3f incremental_elapsed_ms=%.3f\n",
                    i + 1, all.back(), apply.back(), elapsed.back());
    }
    DestroyWindow(notify);
    auto summary = [](const char* name, auto& samples) {
        std::sort(samples.begin(), samples.end());
        std::printf("%s n=%zu p50=%.3f p95=%.3f max=%.3f ms\n", name, samples.size(),
                    samples[15], samples[30], samples.back());
    };
    summary("full mapped scan", all);
    summary("incremental caller", apply);
    summary("incremental elapsed", elapsed);
    std::printf("[PASS] both policies returned 1920 items with the exact updated file size on every round\n");
    return 0;
}

int main(int argc, char** argv) {
    const auto base = fs::current_path() / L"bench_data" / L"deskflow-1211";
    if (!fs::exists(base)) return 2;
    auto root = base / (L"folder-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root)) return 2;
    Temp tmp{root};
    if (argc == 2 && std::string_view(argv[1]) == "--measure-mapped") {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const int rc = MeasureRefresh(root);
        CoUninitialize();
        return rc;
    }
    const auto a = root / L"mapped";
    const auto b = root / L"unchanged";
    fs::create_directory(a);
    fs::create_directory(b);
    for (int i = 1; i <= 650; ++i) {
        std::ofstream f(a / (std::to_wstring(i) + L".txt"));
        f << i;
        if (!f) return 2;
    }
    model::DesktopModelState state;
    state.groups.resize(2);
    auto& g = state.groups[0];
    g.id = "a";
    g.title = L"mapped";
    g.mapped_folder_path = a.wstring();
    state.groups[1].id = "b";
    state.groups[1].mapped_folder_path = b.wstring();
    model::DesktopItem existing;
    existing.path = (b / L"held.txt").wstring();
    existing.mapped_owner_group_id = "b";
    state.items.push_back(existing);
    refresh::GroupRefresh queue;
    queue.Notify(state, {a.wstring()}, nullptr, 0);
    auto batch = Wait(queue.worker);
    Check(batch.size() == 1 && batch[0].request.group == "a" && g.mapped_folder_loading,
          "watch notification schedules only its directory");
    const auto delta = queue.Apply(state, std::move(batch));
    Check(delta.groups.size() == 1 && !delta.desktop && state.items.size() == 651 &&
          state.items.front().path == existing.path && !g.mapped_folder_loading, "650 entries with unrelated group retained");
    if (state.items.size() < 651) return 1;
    state.items.back().tag_id = L"blue";
    const auto tagged = state.items.back().name;
    const auto json = model::SerializeModelStateJson(state);
    Check(json.size() < 30000, "layout is independent of untagged mapped content");
    const auto old = g.mapped_folder_path;
    fs::rename(a, root / L"renamed");
    queue.Scan(g, nullptr, 0, true);
    const auto d = queue.Apply(state, Wait(queue.worker));
    Check(d.relink && g.title == L"renamed" && g.mapped_folder_path != old && state.items.size() == 651,
          "renamed directory found by identity");
    if (!d.relink || state.items.size() < 651) return 1;
    const auto tag_matches = [&] {
        return std::count_if(state.items.begin(), state.items.end(), [&](const auto& item) {
            return item.tag_id == L"blue" && item.name == tagged;
        }) == 1;
    };
    Check(tag_matches(), "tag follows file when parent was renamed by identity");
    queue.Scan(g, nullptr, 0);
    queue.Apply(state, Wait(queue.worker));
    Check(tag_matches(), "tag preserved on refresh");
    queue.Scan(g, nullptr, 0);
    g.mapped_folder_path = (root / L"removed").wstring();
    Check(!queue.Apply(state, Wait(queue.worker)).changed, "result discarded after remap");
    queue.Scan(g, nullptr, 0);
    queue.Apply(state, Wait(queue.worker));
    Check(g.mapped_folder_missing && state.items.size() == 1, "missing and empty are distinct");
    fs::create_directory(root / L"removed");
    queue.Scan(g, nullptr, 0, true);
    queue.Apply(state, Wait(queue.worker));
    Check(!g.mapped_folder_missing && !g.mapped_folder_read_failed && state.items.size() == 1, "empty directory reconnects");
    // Watch a real file change through the same Win32 notification, debounce and
    // posted-message path as the host. Ignore unrelated system desktop notifications.
    HWND window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    if (!window) return 2;
    constexpr UINT changed = WM_APP + 42, ready = WM_APP + 65;
    const std::wstring folder = g.mapped_folder_path;
    mount::DesktopFolderWatcher watcher;
    if (!watcher.Start([&](const auto& paths) {
            if (std::find(paths.begin(), paths.end(), folder) != paths.end())
                queue.worker.Changed({folder}, window, changed);
        }, {folder, b.wstring()})) return 2;
    MSG msg{};
    const fs::path observed = fs::path(folder) / L"observed.txt";
    const auto deadline = GetTickCount64() + 8000;
    bool received = false;
    while (GetTickCount64() < deadline && !received) {
        { std::ofstream f(observed, std::ios::app); f << 'x'; if (!f) return 2; }
        for (int tick = 0; tick < 40; ++tick) {
            if (PeekMessageW(&msg, window, changed, changed, PM_REMOVE)) {
                received = msg.wParam == 1;
                break;
            }
            Sleep(5);
        }
    }
    watcher.Stop();
    const auto paths = queue.worker.Changes();
    Check(received && paths == std::vector<std::wstring>{folder},
          "ReadDirectoryChangesW sends the changed root through the host message queue");
    if (received && paths.size() == 1) {
        queue.Notify(state, paths, window, ready);
        const auto until = GetTickCount64() + 8000;
        bool delivered = false;
        while (GetTickCount64() < until) {
            if (PeekMessageW(&msg, window, ready, ready, PM_REMOVE)) { delivered = true; break; }
            Sleep(5);
        }
        const auto applied = queue.Apply(state, queue.worker.Take());
        Check(delivered && !applied.desktop && applied.groups.size() == 1 && applied.groups.contains("a") &&
              state.items.size() == 2 && state.items.back().path == observed.native() &&
              state.items.front().path == existing.path,
              "worker completion updates only the affected group and leaves the other group's contents intact");
    }
    DestroyWindow(window);
    std::atomic_bool cancel{true};
    DWORD error = 0;
    auto aborted = mount::EnumerateDirectoryItems((root / L"renamed").wstring(), "a", SIZE_MAX, &error, &cancel);
    Check(error == ERROR_CANCELLED && aborted.empty(), "cancelled enumeration cannot publish partial rows");
    refresh::DirectoryRefresh isolated(Controlled);
    isolated.Queue({"a", L"slow"}, nullptr, 0);
    for (int i = 0; !slow_count && i < 1000; ++i) Sleep(1);
    isolated.Queue({}, nullptr, 0);
    auto other = Wait(isolated);
    Check(slow_count && other.size() == 1 && other[0].request.group.empty(), "slow mapped I/O does not stall desktop reader");
    isolated.Queue({"a", L"latest"}, nullptr, 0);
    auto latest = Wait(isolated);
    Check(latest.size() == 1 && latest[0].request.path == L"latest", "new request supersedes in-flight generation");
    return failed ? 1 : 0;
}
