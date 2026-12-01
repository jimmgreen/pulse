// dialog_pack_test.cpp - Verifies generated dialog-pack catalog, LZMS round-trip,
// SHA-256 verification with read-lock handles, and tamper rejection.
#include "../app/dialog_pack.h"
#include "../app/content_pack.h"
#include "../app/pack_installer.h"
#include "dialog_pack_catalog.h"
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool ReadBytes(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    out.resize(static_cast<size_t>(sz));
    in.seekg(0);
    return sz == 0 || static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), sz));
}

} // namespace

int wmain() {
    unsigned failures = 0;
    auto check = [&](bool ok, const char* msg) {
        std::printf("%s %s\n", ok ? "[PASS]" : "[FAIL]", msg);
        if (!ok) ++failures;
    };

    const auto& rel = pulse::app::kDialogPackRelease;
    check(rel.file_count == 5, "dialog pack catalog pins 5 x64 takeover binaries");
    check(std::wstring_view(rel.key) == L"dialog", "dialog pack catalog key is 'dialog'");

    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const fs::path build_dir = fs::path(exe_buf).parent_path();
    const fs::path pack_assets_dir = build_dir / L"dialog-pack";
    const fs::path sandbox = build_dir / (L"bench_data\\dialog_pack_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    fs::create_directories(sandbox, ec);

    // 1. Missing before install.
    {
        std::vector<HANDLE> holds;
        const auto st = pulse::app::CheckContentPack(rel, sandbox.wstring(), &holds);
        check(st.state == pulse::app::ContentPackState::Missing && holds.empty(),
              "dialog pack reports Missing before on-demand download");
    }

    // 2. Install from real LZMS assets generated in build/dialog-pack via mock UpdateResponseReader.
    DWORD install_err = 0;
    const pulse::app::UpdateResponseReader local_reader = [&](std::wstring_view url, uint64_t max_bytes,
                                                              const std::atomic<bool>&,
                                                              const std::function<bool(const void*, DWORD)>& consume,
                                                              pulse::app::UpdateError& category,
                                                              DWORD& error) -> bool {
        const size_t slash = url.find_last_of(L'/');
        const std::wstring asset(slash == std::wstring_view::npos ? url : url.substr(slash + 1));
        std::vector<uint8_t> body;
        if (!ReadBytes(pack_assets_dir / asset, body)) {
            category = pulse::app::UpdateError::HttpStatus;
            error = 404;
            return false;
        }
        if (body.size() > max_bytes) {
            category = pulse::app::UpdateError::ResponseTooLarge;
            error = ERROR_FILE_TOO_LARGE;
            return false;
        }
        error = ERROR_SUCCESS;
        return consume(body.data(), static_cast<DWORD>(body.size()));
    };
    pulse::app::PackInstallProgress progress{};
    const auto outcome = pulse::app::InstallPack(rel, sandbox.wstring(), progress, install_err, local_reader, true);
    check(outcome == pulse::app::PackInstallOutcome::Installed && install_err == ERROR_SUCCESS,
          "InstallPack decompresses and verifies all 5 LZMS dialog pack binaries");

    // 3. Verify with held FILE_SHARE_READ handles blocks write tampering on disk.
    {
        std::vector<HANDLE> holds;
        const auto st = pulse::app::CheckContentPack(rel, sandbox.wstring(), &holds);
        check(st.state == pulse::app::ContentPackState::Ready && holds.size() == 5,
              "CheckContentPack verifies all 5 binaries and returns 5 open read-lock handles");
        const fs::path stub_path = fs::path(st.directory) / L"PulseDialogStub64.dll";
        HANDLE write_attempt = CreateFileW(stub_path.c_str(), GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(write_attempt == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION,
              "held read-lock handle blocks concurrent modification before elevated provisioning");
        if (write_attempt != INVALID_HANDLE_VALUE) CloseHandle(write_attempt);
        for (HANDLE h : holds) CloseHandle(h);
    }

    // 4. Tampering after handles are released is caught by SHA-256 verification.
    {
        const fs::path core_path = sandbox / L"dialog" / rel.version / L"PulseDialogCore64.dll";
        {
            std::ofstream tamper(core_path, std::ios::binary | std::ios::app);
            tamper.put('X');
        }
        std::vector<HANDLE> holds;
        const auto st = pulse::app::CheckContentPack(rel, sandbox.wstring(), &holds);
        check(st.state == pulse::app::ContentPackState::Damaged && holds.empty(),
              "tampered binary is rejected as Damaged");
    }

    fs::remove_all(sandbox, ec);
    return failures ? 1 : 0;
}
