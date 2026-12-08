#include "setup_dialog_bridge.h"
#include "../common/dialog_bridge_paths.h"

#include <windows.h>
#include <wincrypt.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace fs = std::filesystem;
namespace paths = pulse::dialog_bridge_paths;
namespace setup = pulse::setup;

namespace {
struct TempDir {
    fs::path dir;
    ~TempDir() {
        std::error_code ec;
        if (!dir.empty()) fs::remove_all(dir, ec);
    }
};

void WriteBytes(const fs::path& p, const std::string& data) {
    fs::create_directories(p.parent_path());
    std::ofstream f{p, std::ios::binary | std::ios::trunc};
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
}

// Independent SHA-256 of a file, so the test pins are computed with CryptoAPI
// rather than by calling the code under test.
std::string Sha256FileHexForTest(const fs::path& p) {
    std::ifstream in{p, std::ios::binary};
    if (!in) return {};
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    std::string hex;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) return {};
    if (CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
        if (CryptHashData(hash, reinterpret_cast<const BYTE*>(bytes.data()),
                          static_cast<DWORD>(bytes.size()), 0)) {
            BYTE digest[32]{};
            DWORD len = sizeof(digest);
            if (CryptGetHashParam(hash, HP_HASHVAL, digest, &len, 0)) {
                static constexpr char kHex[] = "0123456789abcdef";
                for (DWORD i = 0; i < len; ++i) {
                    hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
                    hex.push_back(kHex[digest[i] & 0xF]);
                }
            }
        }
        CryptDestroyHash(hash);
    }
    CryptReleaseContext(prov, 0);
    return hex;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++failures;
    };

    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    TempDir fixture;
    fixture.dir = fs::path(temp) / (L"pulse-setup-bridge-test-" + std::to_wstring(GetCurrentProcessId()) +
                                    L"-" + std::to_wstring(GetTickCount64()));

    const fs::path fake_app = fixture.dir / L"D_Pulse";
    const fs::path stage_v1 = fixture.dir / L"stage_v1";
    const fs::path stage_v2 = fixture.dir / L"stage_v2";
    const fs::path stage_v3 = fixture.dir / L"stage_v3";
    const fs::path bridge_root = fixture.dir / L"CommonDialogBridge";

    // Optional real Stub64 DLL passed on argv[1] to test genuine LoadLibrary-locked upgrade!
    const bool has_real_stub = argc >= 2 && GetFileAttributesW(argv[1]) != INVALID_FILE_ATTRIBUTES;

    if (has_real_stub) {
        fs::create_directories(stage_v1);
        fs::copy_file(argv[1], stage_v1 / paths::kStubDllName64, fs::copy_options::overwrite_existing);
    } else {
        WriteBytes(stage_v1 / paths::kStubDllName64, "STUB64_V1");
    }
    WriteBytes(stage_v1 / paths::kStubDllName32, "STUB32_V1");
    WriteBytes(stage_v1 / paths::kCoreDllName64, "CORE64_PAYLOAD_V1");
    WriteBytes(stage_v1 / paths::kCoreDllName32, "CORE32_PAYLOAD_V1");
    WriteBytes(stage_v1 / paths::kBrokerExeName, "BROKER_V1");
    WriteBytes(stage_v1 / paths::kInject32ExeName, "INJECT32_V1");
    WriteBytes(stage_v1 / paths::kOverlayExeName, "OVERLAY_V1");

    // 1. Initial provision (simulating non-C: D:\Pulse install into isolated Common Files bridge root).
    setup::BridgeStageRequest req1;
    req1.app_dir = fake_app.wstring();
    req1.stage_source_dir = stage_v1.wstring();
    req1.host_exe = (fake_app / L"pulse.exe").wstring();
    req1.bridge_root_override = bridge_root.wstring();
    req1.harden_dacl = false;       // non-elevated test
    req1.configure_service = false; // never touch live SCM in tests
    req1.register_hklm_com = false;

    const auto r1 = setup::ProvisionDialogBridge(req1);
    check(r1.error == ERROR_SUCCESS && r1.generation == 1 &&
              r1.stub64_staged && r1.stub32_staged &&
              r1.core64_staged && r1.core32_staged &&
              r1.broker_staged && r1.inject32_staged && r1.overlay_staged,
          "initial ProvisionDialogBridge stages all 7 x64/x86 components at generation 1");

    paths::ActiveBridgePointer ptr1{};
    check(paths::ReadActiveBridgePointer(bridge_root.wstring(), ptr1) == ERROR_SUCCESS &&
              ptr1.generation == 1 &&
              ptr1.core_dir_x64 == r1.core_dir_x64 &&
              ptr1.core_dir_x86 == r1.core_dir_x86 &&
              ptr1.host_exe == req1.host_exe &&
              ptr1.core_digest_x64.size() == 64 &&
              ptr1.core_digest_x86.size() == 64,
          "active-bridge.json persists generation 1, SHA-256 digests, and non-C: host_exe");

    // 2. Upgrade to v2 while holding an exclusive/mapped lock on Stub64!
    WriteBytes(stage_v2 / paths::kStubDllName64, "STUB64_V2_REPLACED");
    WriteBytes(stage_v2 / paths::kCoreDllName64, "CORE64_PAYLOAD_V2");
    WriteBytes(stage_v2 / paths::kCoreDllName32, "CORE32_PAYLOAD_V2");

    // Lock Stub64 (mapped via LoadLibrary if real PE, or FILE_SHARE_READ | FILE_SHARE_DELETE handle simulating mapped image).
    HMODULE loaded_stub = has_real_stub ? LoadLibraryExW((bridge_root / paths::kStubDllName64).c_str(), nullptr,
                                                         DONT_RESOLVE_DLL_REFERENCES) : nullptr;
    HANDLE lock_handle = INVALID_HANDLE_VALUE;
    if (!loaded_stub) {
        lock_handle = CreateFileW((bridge_root / paths::kStubDllName64).c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    }

    setup::BridgeStageRequest req2 = req1;
    req2.stage_source_dir = stage_v2.wstring();
    const auto r2 = setup::ProvisionDialogBridge(req2);
    check(r2.error == ERROR_SUCCESS && r2.generation == 2 &&
              r2.stub64_staged && r2.core64_staged &&
              r2.core_dir_x64 != r1.core_dir_x64,
          "upgrade to v2 succeeds even while Stub64 is locked and advances generation to 2");

    if (loaded_stub) FreeLibrary(loaded_stub);
    if (lock_handle != INVALID_HANDLE_VALUE) CloseHandle(lock_handle);

    check(fs::exists(r1.core_dir_x64) && fs::exists(r2.core_dir_x64),
          "both current (v2) and previous (v1) Core directories retained after v2 upgrade");

    // 3. Create one locked old dir (alphabetically first) + one unlocked old dir + stale .old. file.
    const fs::path locked_old_dir = bridge_root / L"v" / L"cc0f1611811ee74d";
    const fs::path unlocked_old_dir = bridge_root / L"v" / L"a4bccaa56cc82d85";
    WriteBytes(locked_old_dir / paths::kCoreDllName64, "LOCKED_OLD_CORE");
    WriteBytes(unlocked_old_dir / paths::kCoreDllName64, "UNLOCKED_OLD_CORE");
    const fs::path stale_old_file = bridge_root / L"PulseDialogStub64.dll.old.123456";
    WriteBytes(stale_old_file, "STALE_OLD_STUB");
    const auto stale_new_file = bridge_root / L"PulseDialogStub32.dll.new.123.456";
    const auto user_old_file = bridge_root / L"notes.old.123";
    const auto wrong_suffix = bridge_root / L"PulseDialogStub64.dll.old.keep";
    const auto user_dir = bridge_root / L"v" / L"personal";
    const auto unknown_in_bundle = bridge_root / L"v" / L"123456789abcdef0";
    WriteBytes(stale_new_file, "STAGED");
    WriteBytes(user_old_file, "KEEP");
    WriteBytes(wrong_suffix, "KEEP");
    WriteBytes(user_dir / L"notes.txt", "KEEP");
    WriteBytes(unknown_in_bundle / paths::kCoreDllName64, "KEEP_CORE");
    WriteBytes(unknown_in_bundle / L"notes.txt", "KEEP");
    const auto held_pair = bridge_root / L"v" / L"f68093e313b9c8a0ff73c6718ea811daf18708ebc5d7e4a477a34270e12d6862";
    WriteBytes(held_pair / paths::kCoreDllName64, "PAIR_CORE");
    WriteBytes(held_pair / paths::kExplorerBridgeExeName, "PAIR_HELPER");
    HANDLE held_helper = CreateFileW((held_pair / paths::kExplorerBridgeExeName).c_str(), GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(held_helper != INVALID_HANDLE_VALUE, "hold old pair helper while cleanup runs");
    HANDLE locked_old_handle = CreateFileW((locked_old_dir / paths::kCoreDllName64).c_str(), GENERIC_READ,
                                           FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);

    // Upgrade to v3 -> v1 obsolete Core directory and unlocked_old_dir + stale .old. must be pruned!
    WriteBytes(stage_v3 / paths::kCoreDllName64, "CORE64_PAYLOAD_V3");
    setup::BridgeStageRequest req3 = req1;
    req3.stage_source_dir = stage_v3.wstring();
    const auto r3 = setup::ProvisionDialogBridge(req3);
    if (locked_old_handle != INVALID_HANDLE_VALUE) CloseHandle(locked_old_handle);
    check(fs::exists(held_pair / paths::kCoreDllName64) && fs::exists(held_pair / paths::kExplorerBridgeExeName),
          "a busy helper preserves the entire old Core pair");
    if (held_helper != INVALID_HANDLE_VALUE) CloseHandle(held_helper);
    check(r3.error == ERROR_SUCCESS && r3.generation == 3 && r3.core64_staged,
          "upgrade to v3 advances generation to 3");
    check(!fs::exists(r1.core_dir_x64) && fs::exists(r2.core_dir_x64) && fs::exists(r3.core_dir_x64),
          "obsolete v1 Core directory pruned while v2 (previous) and v3 (current) retained");
    check(fs::exists(locked_old_dir) && !fs::exists(unlocked_old_dir),
          "locked old Core directory does not abort pruning subsequent unlocked Core directories");
    check(!fs::exists(stale_old_file),
          "unlocked stale .old. artifact is pruned from bridge root");
    check(!fs::exists(stale_new_file) && fs::exists(user_old_file) && fs::exists(wrong_suffix),
          "only retired or staged bridge filenames with installer-generated suffixes are pruned");
    check(fs::exists(user_dir / L"notes.txt") && fs::exists(unknown_in_bundle / L"notes.txt") &&
          fs::exists(unknown_in_bundle / paths::kCoreDllName64),
          "unknown version directories and mixed-content directories remain intact");

    paths::ActiveBridgePointer ptr3{};
    check(paths::ReadActiveBridgePointer(bridge_root.wstring(), ptr3) == ERROR_SUCCESS &&
              ptr3.generation == 3 &&
              ptr3.core_dir_x64 == r3.core_dir_x64 &&
              ptr3.core_dir_x86 == r2.core_dir_x86,
          "partial x64-only update preserves previous x86 Core pointer cleanly");

    const auto helper = fixture.dir / L"helper.exe";
    WriteBytes(helper, "EXPLORER_HELPER_V1");
    setup::BridgeStageRequest helper_request = req1;
    helper_request.core_only = true;
    helper_request.core_source_x64 = (stage_v3 / paths::kCoreDllName64).wstring();
    helper_request.explorer_bridge_source_x64 = helper.wstring();
    const auto helper_v1 = setup::ProvisionDialogBridge(helper_request);
    check(fs::exists(held_pair), "a core-only update does not request installation cleanup");
    paths::ActiveBridgePointer helper_pointer{};
    check(helper_v1.error == ERROR_SUCCESS && helper_v1.explorer_bridge64_staged &&
          paths::ReadActiveBridgePointer(bridge_root.wstring(), helper_pointer) == ERROR_SUCCESS &&
          helper_pointer.core_digest_x64 == ptr3.core_digest_x64 &&
          helper_pointer.explorer_bridge_sha256_x64.size() == 64 &&
          helper_pointer.core_dir_x64 != ptr3.core_dir_x64 &&
          fs::path(helper_pointer.core_dir_x64).filename().wstring().size() == 64 &&
          helper_pointer.core_dir_x86 == ptr3.core_dir_x86 &&
          helper_pointer.host_exe == ptr3.host_exe && helper_pointer.install_root == ptr3.install_root,
          "Core plus helper uses combined immutable address and preserves installed host and x86 Core");
    check(!helper_v1.stub64_staged && !helper_v1.stub32_staged && !helper_v1.broker_staged &&
          !helper_v1.overlay_staged && !helper_v1.inject32_staged && !helper_v1.service_configured &&
          fs::exists(ptr3.core_dir_x64),
          "core-only update neither stages fixed components nor prunes old versions");
    WriteBytes(helper, "EXPLORER_HELPER_V2");
    helper_request.core_source_x64.clear();
    const auto helper_v2 = setup::ProvisionDialogBridge(helper_request);
    paths::ActiveBridgePointer helper_pointer_v2{};
    check(helper_v2.error == ERROR_SUCCESS &&
          paths::ReadActiveBridgePointer(bridge_root.wstring(), helper_pointer_v2) == ERROR_SUCCESS &&
          helper_pointer_v2.core_digest_x64 == helper_pointer.core_digest_x64 &&
          helper_pointer_v2.explorer_bridge_sha256_x64 != helper_pointer.explorer_bridge_sha256_x64 &&
          helper_pointer_v2.core_dir_x64 != helper_pointer.core_dir_x64 &&
          fs::exists(fs::path(helper_pointer.core_dir_x64) / paths::kExplorerBridgeExeName),
          "helper-only update retains Core bytes and publishes a distinct version without overwriting old helper");
    helper_request.explorer_bridge_source_x64 = (fixture.dir / L"missing.exe").wstring();
    const auto missing_helper = setup::ProvisionDialogBridge(helper_request);
    paths::ActiveBridgePointer after_failure{};
    check(missing_helper.error != ERROR_SUCCESS &&
          paths::ReadActiveBridgePointer(bridge_root.wstring(), after_failure) == ERROR_SUCCESS &&
          after_failure.generation == helper_pointer_v2.generation &&
          after_failure.core_dir_x64 == helper_pointer_v2.core_dir_x64,
          "helper staging failure preserves the published pointer");
    helper_request.explorer_bridge_source_x64 = helper.wstring();
    WriteBytes(fs::path(helper_pointer_v2.core_dir_x64) / paths::kExplorerBridgeExeName, "TAMPERED");
    const auto damaged_destination = setup::ProvisionDialogBridge(helper_request);
    check(damaged_destination.error == ERROR_CRC &&
          paths::ReadActiveBridgePointer(bridge_root.wstring(), after_failure) == ERROR_SUCCESS &&
          after_failure.generation == helper_pointer_v2.generation,
          "existing immutable helper mismatch is rejected rather than replaced or activated");

    const auto cleanup_retry = setup::ProvisionDialogBridge(req3);
    check(cleanup_retry.error == ERROR_SUCCESS && !fs::exists(held_pair),
          "next full install removes the complete verified pair after release");
    // Restore clean helper_v2 file, then verify core_only + allow_host_update across an app upgrade.
    WriteBytes(fs::path(helper_pointer_v2.core_dir_x64) / paths::kExplorerBridgeExeName, "EXPLORER_HELPER_V2");
    WriteBytes(helper, "EXPLORER_HELPER_V3");
    setup::BridgeStageRequest host_refresh{};
    host_refresh.core_only = true;
    host_refresh.allow_host_update = true;
    host_refresh.harden_dacl = false;
    host_refresh.bridge_root_override = bridge_root.wstring();
    host_refresh.app_dir = (fixture.dir / L"app_v2").wstring();
    host_refresh.host_exe = (fixture.dir / L"app_v2" / L"pulse.exe").wstring();
    host_refresh.explorer_bridge_source_x64 = helper.wstring();
    const auto refreshed = setup::ProvisionDialogBridge(host_refresh);
    paths::ActiveBridgePointer refreshed_ptr{};
    check(refreshed.error == ERROR_SUCCESS &&
          paths::ReadActiveBridgePointer(bridge_root.wstring(), refreshed_ptr) == ERROR_SUCCESS &&
          !refreshed_ptr.disabled &&
          refreshed_ptr.install_root == host_refresh.app_dir &&
          refreshed_ptr.host_exe == host_refresh.host_exe,
          "allow_host_update refreshes install_root and host_exe when stage is omitted");

    // DisableAndRemoveDialogBridge cleans unlocked files and removes empty bridge root; locked file leaves disabled=true.
    {
        const fs::path keep_locked = bridge_root / paths::kStubDllName64;
        HANDLE lock_stub = CreateFileW(keep_locked.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        const DWORD dis_err = setup::DisableAndRemoveDialogBridge(host_refresh.app_dir, bridge_root.wstring());
        paths::ActiveBridgePointer disabled_ptr{};
        check(dis_err == ERROR_SUCCESS &&
              paths::ReadActiveBridgePointer(bridge_root.wstring(), disabled_ptr) == ERROR_SUCCESS &&
              disabled_ptr.disabled,
              "DisableAndRemoveDialogBridge publishes disabled=true while Stub DLL is held open");
        if (lock_stub != INVALID_HANDLE_VALUE) CloseHandle(lock_stub);

        // Re-provisioning clears disabled flag.
        setup::BridgeStageRequest reenable = req3;
        reenable.app_dir = host_refresh.app_dir;
        reenable.host_exe = host_refresh.host_exe;
        const auto r_re = setup::ProvisionDialogBridge(reenable);
        paths::ActiveBridgePointer re_ptr{};
        check(r_re.error == ERROR_SUCCESS &&
              paths::ReadActiveBridgePointer(bridge_root.wstring(), re_ptr) == ERROR_SUCCESS &&
              !re_ptr.disabled,
              "re-provisioning after disable clears disabled flag");

        // Full unlocked removal deletes the entire bridge root cleanly.
        const DWORD full_rm = setup::DisableAndRemoveDialogBridge(host_refresh.app_dir, bridge_root.wstring());
        check(full_rm == ERROR_SUCCESS && !fs::exists(bridge_root),
              "DisableAndRemoveDialogBridge removes bridge root when no files are locked");
    }

    // VerifyStagedDialogPack is the elevated side's own hash check: the stage
    // directory lives under %LOCALAPPDATA%, so a pin mismatch must stop the
    // sweep before anything reaches Common Files.
    {
        const fs::path verify_stage = fixture.dir / L"verify_stage";
        WriteBytes(verify_stage / paths::kStubDllName64, "STUB64_GOOD");
        WriteBytes(verify_stage / paths::kCoreDllName64, "CORE64_GOOD");
        const std::string stub_sha = Sha256FileHexForTest(verify_stage / paths::kStubDllName64);
        const std::string core_sha = Sha256FileHexForTest(verify_stage / paths::kCoreDllName64);
        check(stub_sha.size() == 64 && core_sha.size() == 64, "test fixture hashes are 64 hex chars");

        const std::wstring name_stub = paths::kStubDllName64;
        const std::wstring name_core = paths::kCoreDllName64;
        const std::wstring good_pins = name_stub + L"=" + std::wstring(stub_sha.begin(), stub_sha.end()) + L"," +
                                       name_core + L"=" + std::wstring(core_sha.begin(), core_sha.end());

        check(setup::VerifyStagedDialogPack(verify_stage.wstring(), L"", L"", good_pins) == ERROR_SUCCESS,
              "VerifyStagedDialogPack accepts a stage whose bytes match the compiled-in pins");

        // The attack this exists for: an unprivileged writer swaps a binary between the
        // caller's verification and the elevated copy.
        WriteBytes(verify_stage / paths::kCoreDllName64, "CORE64_TAMPERED");
        check(setup::VerifyStagedDialogPack(verify_stage.wstring(), L"", L"", good_pins) == ERROR_CRC,
              "VerifyStagedDialogPack rejects a swapped binary with ERROR_CRC");
        WriteBytes(verify_stage / paths::kCoreDllName64, "CORE64_GOOD");

        check(setup::VerifyStagedDialogPack(verify_stage.wstring(), L"", L"", L"") == ERROR_INVALID_DATA,
              "an empty pin list is refused rather than treated as 'nothing to check'");
        check(setup::VerifyStagedDialogPack(verify_stage.wstring(), L"", L"",
                                            name_core + L"=nothex") == ERROR_INVALID_DATA,
              "malformed pins are refused");
        check(setup::VerifyStagedDialogPack(verify_stage.wstring(), L"", L"",
                                            name_core + L"=" + std::wstring(core_sha.begin(), core_sha.end()) + L"," +
                                            name_core + L"=" + std::wstring(core_sha.begin(), core_sha.end())) == ERROR_INVALID_DATA,
              "duplicate pins are refused");
        check(setup::VerifyStagedDialogPack(verify_stage.wstring(), L"", L"",
                                            L"..\\evil.dll=" + std::wstring(core_sha.begin(), core_sha.end())) == ERROR_INVALID_DATA,
              "path separators in a pinned name are refused");

        const std::wstring missing = L"PulseDialogCore64.dll=" + std::wstring(core_sha.begin(), core_sha.end());
        check(setup::VerifyStagedDialogPack((fixture.dir / L"no_such_stage").wstring(), L"", L"", missing) != ERROR_SUCCESS,
              "a missing stage file fails verification");

        // The catalog pins only the x64 binaries, so a 32-bit sidecar dropped into the
        // stage directory would otherwise be staged without ever being checked.
        const fs::path sidecar_stage = fixture.dir / L"sidecar_stage";
        WriteBytes(sidecar_stage / paths::kStubDllName64, "STUB64_GOOD");
        const std::wstring only_stub = name_stub + L"=" + std::wstring(stub_sha.begin(), stub_sha.end());
        check(setup::VerifyStagedDialogPack(sidecar_stage.wstring(), L"", L"", only_stub) == ERROR_SUCCESS,
              "an unpinned sidecar that is absent does not block provisioning");
        WriteBytes(sidecar_stage / paths::kStubDllName32, "ATTACKER_SUPPLIED_X86_STUB");
        check(setup::VerifyStagedDialogPack(sidecar_stage.wstring(), L"", L"", only_stub) == ERROR_INVALID_DATA,
              "a 32-bit sidecar with no pin is refused instead of staged unchecked");

        // PulseDialogAdminAuto.exe is a pack member (it is downloaded into the stage
        // directory and is absent from an installed app dir). Resolving it against the
        // install tree instead would reject a perfectly good download, so the empty
        // override must fall back to the stage directory.
        {
            const fs::path helper_stage = fixture.dir / L"helper_stage";
            const fs::path bare_app = fixture.dir / L"bare_app";
            fs::create_directories(bare_app);
            WriteBytes(helper_stage / L"PulseDialogAdminAuto.exe", "HELPER_PAYLOAD");
            WriteBytes(bare_app / L"PulseDialogAdminAuto.exe", "STALE_INSTALLED_COPY");
            const std::string helper_sha = Sha256FileHexForTest(helper_stage / L"PulseDialogAdminAuto.exe");
            const std::wstring helper_pins =
                L"PulseDialogAdminAuto.exe=" + std::wstring(helper_sha.begin(), helper_sha.end());
            check(setup::VerifyStagedDialogPack(helper_stage.wstring(), L"", L"", helper_pins) == ERROR_SUCCESS,
                  "a pack member absent from the install is still verified from the stage directory");
            check(setup::VerifyStagedDialogPack(helper_stage.wstring(),
                                                (bare_app / L"PulseDialogAdminAuto.exe").wstring(), L"",
                                                helper_pins) == ERROR_CRC,
                  "an explicit override is honoured, so staging the wrong copy is caught");
        }

        // CopyPinnedDialogPack: the elevated side copies the pinned files out of the
        // user-writable stage and verifies the copies, so later writes to the stage
        // cannot reach what gets staged.
        {
            const fs::path copy_stage = fixture.dir / L"copy_stage";
            WriteBytes(copy_stage / paths::kStubDllName64, "STUB64_GOOD");
            WriteBytes(copy_stage / paths::kCoreDllName64, "CORE64_GOOD");
            WriteBytes(copy_stage / paths::kStubDllName32, "ATTACKER_SUPPLIED_X86_STUB");
            WriteBytes(copy_stage / L"extra.dll", "NOT_IN_THE_CATALOG");

            const fs::path incoming = fixture.dir / L"incoming" / L"1";
            check(setup::CopyPinnedDialogPack(copy_stage.wstring(), incoming.wstring(), good_pins, false) == ERROR_SUCCESS,
                  "CopyPinnedDialogPack copies and verifies a stage that matches the pins");
            check(fs::exists(incoming / paths::kStubDllName64) && fs::exists(incoming / paths::kCoreDllName64) &&
                  !fs::exists(incoming / paths::kStubDllName32) && !fs::exists(incoming / L"extra.dll"),
                  "only pinned files reach the protected copy; unpinned sidecars and extras stay behind");

            // The swap the copy exists for: the stage changes after the copy was made.
            WriteBytes(copy_stage / paths::kCoreDllName64, "CORE64_TAMPERED_AFTER_COPY");
            check(Sha256FileHexForTest(incoming / paths::kCoreDllName64) == core_sha &&
                  setup::VerifyStagedDialogPack(incoming.wstring(), L"", L"", good_pins) == ERROR_SUCCESS,
                  "a write to the stage after the copy does not change the bytes that get staged");

            check(setup::CopyPinnedDialogPack(copy_stage.wstring(), incoming.wstring(), good_pins, false) == ERROR_ALREADY_EXISTS,
                  "an existing destination is refused rather than reused");

            const fs::path incoming_bad = fixture.dir / L"incoming" / L"2";
            check(setup::CopyPinnedDialogPack(copy_stage.wstring(), incoming_bad.wstring(), good_pins, false) == ERROR_CRC &&
                  !fs::exists(incoming_bad),
                  "a stage that does not match the pins fails and leaves no copy behind");

            const fs::path incoming_missing = fixture.dir / L"incoming" / L"3";
            fs::remove(copy_stage / paths::kStubDllName64);
            check(setup::CopyPinnedDialogPack(copy_stage.wstring(), incoming_missing.wstring(), good_pins, false) != ERROR_SUCCESS &&
                  !fs::exists(incoming_missing),
                  "a missing pinned file fails and leaves no copy behind");

            check(setup::CopyPinnedDialogPack(copy_stage.wstring(), (fixture.dir / L"incoming" / L"4").wstring(), L"", false) ==
                      ERROR_INVALID_DATA,
                  "no pins means nothing is copied");

            // A link planted in the stage must not make the elevated side copy whatever it
            // points at. Creating one needs Developer Mode or the privilege; skip otherwise.
            const fs::path link_stage = fixture.dir / L"link_stage";
            fs::create_directories(link_stage);
            WriteBytes(fixture.dir / L"link_target.dll", "STUB64_GOOD");
            std::error_code link_ec;
            fs::create_symlink(fixture.dir / L"link_target.dll", link_stage / paths::kStubDllName64, link_ec);
            if (link_ec) {
                std::printf("[SKIP] symlink stage case: cannot create symlinks here (%d)\n", link_ec.value());
            } else {
                const std::wstring stub_only = name_stub + L"=" + std::wstring(stub_sha.begin(), stub_sha.end());
                const fs::path incoming_link = fixture.dir / L"incoming" / L"5";
                check(setup::CopyPinnedDialogPack(link_stage.wstring(), incoming_link.wstring(), stub_only, false) != ERROR_SUCCESS &&
                      !fs::exists(incoming_link),
                      "a symlink in the stage is refused even when its target matches the pin");
            }
        }
    }

    // AnyUserDialogTakeoverEnabled walks a HKEY_USERS-shaped tree. A scratch key
    // under HKCU stands in for it, so no real user setting is read or changed.
    {
        const std::wstring fake = L"Software\\PulseTest\\DialogUsers-" + std::to_wstring(GetCurrentProcessId());
        HKEY users = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, fake.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &users, nullptr) ==
            ERROR_SUCCESS) {
            const auto set = [&](const wchar_t* sub, DWORD value) {
                HKEY key = nullptr;
                if (RegCreateKeyExW(users, sub, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
                RegSetValueExW(key, L"Enabled", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
                RegCloseKey(key);
            };
            check(!setup::AnyUserDialogTakeoverEnabled(users), "no user hives: nobody has Pulse dialogs on");
            set(L"S-1-5-21-1-2-3-1001\\Software\\Pulse\\DialogAuto", 0);
            set(L"S-1-5-21-1-2-3-1001_Classes\\Software\\Pulse\\DialogAuto", 1);
            check(!setup::AnyUserDialogTakeoverEnabled(users),
                  "a turned-off user is off, and a _Classes hive is not counted as a user");
            set(L"S-1-5-21-1-2-3-1002\\Software\\Pulse\\DialogAuto32", 1);
            check(setup::AnyUserDialogTakeoverEnabled(users),
                  "another signed-in user with 32-bit takeover on keeps the bridge");
            RegCloseKey(users);
            RegDeleteTreeW(HKEY_CURRENT_USER, fake.c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\PulseTest");
        } else {
            check(false, "could not create the scratch registry tree");
        }
    }

    // The opt-in marker lives next to active-bridge.json and goes with the sweep.
    {
        const fs::path marker_root = fixture.dir / L"marker_bridge";
        fs::create_directories(marker_root);
        check(!setup::DialogBridgeOptInMarkerPresent(marker_root.wstring()), "no marker before any opt-in");
        check(setup::WriteDialogBridgeOptInMarker(marker_root.wstring()) == ERROR_SUCCESS &&
                  setup::DialogBridgeOptInMarkerPresent(marker_root.wstring()),
              "provisioning by opt-in leaves a marker");
        check(setup::DisableAndRemoveDialogBridge({}, marker_root.wstring()) == ERROR_SUCCESS &&
                  !setup::DialogBridgeOptInMarkerPresent(marker_root.wstring()),
              "removing the bridge removes the marker too");
    }

    // Two elevated maintenance runs must not overlap: the second waits, then gives up.
    // The lock is a named mutex, so a second holder needs another thread (mutexes are
    // recursive for their owning thread).
    {
        DWORD first_error = ERROR_GEN_FAILURE, second_error = ERROR_SUCCESS, third_error = ERROR_GEN_FAILURE;
        HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread holder([&] {
            setup::DialogBridgeMaintenanceLock lock(1000);
            first_error = lock.error;
            SetEvent(held);
            WaitForSingleObject(release, 10000);
        });
        WaitForSingleObject(held, 10000);
        {
            setup::DialogBridgeMaintenanceLock busy(200);
            second_error = busy.error;
        }
        SetEvent(release);
        holder.join();
        {
            setup::DialogBridgeMaintenanceLock again(1000);
            third_error = again.error;
        }
        CloseHandle(release);
        CloseHandle(held);
        check(first_error == ERROR_SUCCESS, "the first maintenance run takes the lock");
        check(second_error == WAIT_TIMEOUT, "a second run while the first holds it times out instead of overlapping");
        check(third_error == ERROR_SUCCESS, "once released, the next run gets the lock");
    }

    return failures ? 1 : 0;
}
