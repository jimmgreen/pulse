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
    // 5 x64 members always; the 4 x86 members (PULSE_DIALOG_X86_DIR) come all or none.
    const auto pinned = [&](const wchar_t* name) {
        for (size_t i = 0; i < rel.file_count; ++i)
            if (_wcsicmp(rel.files[i].name, name) == 0) return true;
        return false;
    };
    check(pinned(L"PulseDialogStub64.dll") && pinned(L"PulseDialogCore64.dll") && pinned(L"PulseDialogBroker.exe") &&
              pinned(L"PulseDialogOverlay.exe") && pinned(L"PulseDialogAdminAuto.exe"),
          "dialog pack catalog pins the 5 x64 takeover binaries");
    const int x86_members = pinned(L"PulseDialogStub32.dll") + pinned(L"PulseDialogCore32.dll") +
                            pinned(L"PulseDialogInject32.exe") + pinned(L"pulse_explorer_bridge32.exe");
    check((x86_members == 0 && rel.file_count == 5) || (x86_members == 4 && rel.file_count == 9),
          "dialog pack catalog has all 4 x86 members or none");
    std::printf("[INFO] dialog pack: %zu files (%s)\n", rel.file_count, x86_members ? "x64 + x86" : "x64 only");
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
          "InstallPack decompresses and verifies every LZMS dialog pack binary");

    // 3. Verify with held FILE_SHARE_READ handles blocks write tampering on disk.
    {
        std::vector<HANDLE> holds;
        const auto st = pulse::app::CheckContentPack(rel, sandbox.wstring(), &holds);
        check(st.state == pulse::app::ContentPackState::Ready && holds.size() == rel.file_count,
              "CheckContentPack verifies every binary and returns one read-lock handle per file");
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

    // 5. An upgrade keeps the previously provisioned Core; Settings must notice.
    {
        using pulse::app::DialogBridgeNeedsUpdate;
        const std::string a(64, 'a'), b(64, 'b'), upper_a(64, 'A');
        const pulse::app::PackFile x64_only[] = {{L"PulseDialogCore64.dll", 1, L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1, L""}};
        const pulse::app::PackRelease r64{L"dialog", L"1", L"https://invalid/", x64_only, 1};
        check(!DialogBridgeNeedsUpdate(r64, a, ""), "a bridge running this build's Core is current");
        check(!DialogBridgeNeedsUpdate(r64, upper_a, ""), "digest comparison ignores hex case");
        check(DialogBridgeNeedsUpdate(r64, b, ""), "a bridge running another build's Core needs an update");
        check(!DialogBridgeNeedsUpdate(r64, "", ""), "an unused bridge (no x64 digest) is never outdated");
        check(!DialogBridgeNeedsUpdate(r64, a, b), "an x64-only pack ignores the 32-bit Core");

        const pulse::app::PackFile dual[] = {
            {L"PulseDialogCore64.dll", 1, L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1, L""},
            {L"PulseDialogCore32.dll", 1, L"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", 1, L""}};
        const pulse::app::PackRelease rdual{L"dialog", L"1", L"https://invalid/", dual, 2};
        check(!DialogBridgeNeedsUpdate(rdual, a, b), "both Cores current with a dual-arch pack");
        check(DialogBridgeNeedsUpdate(rdual, a, ""), "a bridge without 32-bit Core updates when the pack carries one");
        check(DialogBridgeNeedsUpdate(rdual, a, a), "a stale 32-bit Core needs an update");

        const pulse::app::PackRelease empty{L"dialog", L"0", L"https://invalid/", nullptr, 0};
        check(!DialogBridgeNeedsUpdate(empty, b, ""), "a build without a catalog never asks for an update");

        // And the catalog this build ships: its own Core64 digest is current.
        // Catalog digests are ASCII hex, so a per-character narrowing is exact.
        const auto narrow_pin = [&](const wchar_t* name) {
            std::string out;
            for (size_t i = 0; i < rel.file_count; ++i) {
                if (_wcsicmp(rel.files[i].name, name) != 0) continue;
                for (const wchar_t* c = rel.files[i].sha256; *c; ++c) out.push_back(static_cast<char>(*c));
            }
            return out;
        };
        const std::string own_digest = narrow_pin(L"PulseDialogCore64.dll");
        const std::string own_x86 = narrow_pin(L"PulseDialogCore32.dll");
        check(!own_digest.empty() && !DialogBridgeNeedsUpdate(rel, own_digest, own_x86),
              "the shipped catalog treats its own Core as current");
    }

    fs::remove_all(sandbox, ec);
    return failures ? 1 : 0;
}
