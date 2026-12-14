// Install the actual catalog and compressed payload into a fresh test directory.
// Only the HTTP transport is replaced, so a test build never contacts a release.
#include "../app/content_pack.h"
#include "../app/pack_installer.h"
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>

using namespace pulse::app;
namespace fs = std::filesystem;

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    const fs::path assets(argv[1]), root(argv[2]);
    if (!fs::is_directory(assets) || !fs::create_directory(root)) return 2;
    const auto& release = ContentPackRelease();
    std::set<std::wstring_view> names;
    for (size_t i = 0; i < release.file_count; ++i) names.emplace(release.files[i].name);
    for (auto name : {L"Pulse.Content.exe", L"Pulse.Document.exe", L"vocab.txt", L"bge-zh-int8.onnx",
                      L"dictionary.txt", L"rec.onnx", L"det.onnx", L"onnxruntime.dll",
                      L"Pulse.Drawing.dll", L"ACadSharp.dll", L"ACadSharp-LICENSE.txt", L"Drawing-Notices.txt"}) {
        if (!names.contains(name)) return 3;
    }
    const UpdateResponseReader read = [&](std::wstring_view url, uint64_t maximum, const std::atomic<bool>& cancelled,
                                         const std::function<bool(const void*, DWORD)>& consume,
                                         UpdateError& category, DWORD& error) {
        for (size_t i = 0; i < release.file_count; ++i) {
            const auto& file = release.files[i];
            if (url != std::wstring(release.base_url) + file.download_name) continue;
            if (file.packed_size > maximum) break;
            std::ifstream input(assets / file.download_name, std::ios::binary);
            std::array<char, 65536> block;
            while (input && !cancelled) {
                input.read(block.data(), block.size());
                if (input.gcount() && !consume(block.data(), static_cast<DWORD>(input.gcount()))) return false;
            }
            return input.eof();
        }
        category = UpdateError::HttpStatus;
        error = 404;
        return false;
    };
    PackInstallProgress progress;
    DWORD error = 0;
    const auto outcome = InstallPack(release, root.wstring(), progress, error, read);
    if (outcome != PackInstallOutcome::Installed) {
        std::printf("[FAIL] InstallPack error %lu\n", error);
        return 4;
    }
    std::vector<HANDLE> handles;
    const auto ready = CheckContentPack(release, root.wstring(), &handles);
    for (HANDLE handle : handles) CloseHandle(handle);
    if (ready.state != ContentPackState::Ready || handles.size() != release.file_count ||
        progress.received.load() != ContentPackDownloadBytes(release)) return 5;
    // Verify damage detection and leave a usable pack for the IPC test.
    const auto model = fs::path(ready.directory) / L"rec.onnx";
    auto moved = model;
    moved += L".missing";
    fs::rename(model, moved);
    const auto state = CheckContentPack(release, root.wstring()).state;
    fs::rename(moved, model);
    if (state != ContentPackState::Damaged) return 6;
    std::printf("[PASS] Verified %zu installed files and detected missing OCR model\n", handles.size());
    return 0;
}
