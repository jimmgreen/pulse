#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace pulse::setup {

struct BridgeStageRequest {
    std::wstring app_dir;              // User's chosen Pulse install dir (may be on D:\ / E:\ / F:\).
    std::wstring stage_source_dir;     // Directory containing built Stub/Core/Broker/Inject32/Overlay files.
    std::wstring host_exe;             // Pulse host executable path (e.g. D:\Pulse\pulse.exe).
    std::wstring explorer_bridge_source_x64; // Explicit optional helper source; never inferred across architectures.
    std::wstring explorer_bridge_source_x86;
    std::wstring core_source_x64;
    std::wstring core_source_x86;
    bool core_only = false;            // Explicit sources only; no fixed components, service, COM or cleanup.
    bool allow_host_update = false;    // Allow core_only update to refresh host_exe/install_root across upgrades.
    std::wstring bridge_root_override; // Empty => C:\Program Files\Common Files\Pulse\DialogBridge.
    bool harden_dacl = true;
    bool configure_service = true;
    bool start_service = true;
    bool register_hklm_com = false;
};

struct BrokerServiceDiagnostic {
    const wchar_t* step = L"not_attempted";
    DWORD state = 0;
    DWORD win32_exit = 0;
    DWORD service_exit = 0;
    DWORD description_error = ERROR_SUCCESS;
    DWORD recovery_error = ERROR_SUCCESS;
};

struct BridgeStageResult {
    const wchar_t* step = L"resolve_root";
    BrokerServiceDiagnostic broker;
    DWORD error = ERROR_SUCCESS;
    std::wstring bridge_root;
    std::wstring core_dir_x64;
    std::wstring core_dir_x86;
    uint64_t generation = 0;
    bool stub64_staged = false;
    bool stub32_staged = false;
    bool core64_staged = false;
    bool core32_staged = false;
    bool explorer_bridge64_staged = false;
    bool explorer_bridge32_staged = false;
    bool broker_staged = false;
    bool inject32_staged = false;
    bool overlay_staged = false;
    bool service_configured = false;
    bool service_running = false;
};

std::wstring DescribeBridgeProvisionSteps(const BridgeStageResult& result);

// Provisions the protected shared bridge root (C:\Program Files\Common Files\Pulse\DialogBridge),
// stages fixed-path Stub/Broker/Inject32/Overlay binaries (lock-safe rename if running),
// stages hash-addressed Core64/Core32 DLLs under v\<sha256>\, atomically updates active-bridge.json,
// and optionally installs/updates/starts the PulseDialogBroker SYSTEM service.
BridgeStageResult ProvisionDialogBridge(const BridgeStageRequest& request) noexcept;

// Installs or updates and optionally starts the PulseDialogBroker SYSTEM service pointing to `broker_exe`.
DWORD InstallOrUpdateDialogBrokerService(const std::wstring& broker_exe, bool start_now,
                                         bool& running_out, BrokerServiceDiagnostic* diagnostic = nullptr) noexcept;

// Verifies every pinned file in `stage_dir` against `pins`, a
// "name=sha256,name=sha256,..." list; the helper binary and the optional explorer
// bridge are matched by base name. The check holds only at the moment of the call:
// run it on a directory nobody but administrators can write (CopyPinnedDialogPack
// does), never on a user-writable one whose files could change before they are
// copied. An empty `pins` list is a hard failure.
DWORD VerifyStagedDialogPack(const std::wstring& stage_dir, const std::wstring& admin_auto_path,
                             const std::wstring& explorer_bridge_path,
                             const std::wstring& pins) noexcept;

// Copies exactly the files `pins` names from the user-writable `stage_dir` into
// `protected_dir` (newly created; with `harden_dacl`, writable only by
// administrators and SYSTEM), then verifies the copies. Hashing the copy rather
// than the source closes the window in which an unprivileged process could swap a
// file between verification and staging. Nothing outside the pin list is copied.
// On failure `protected_dir` is removed.
DWORD CopyPinnedDialogPack(const std::wstring& stage_dir, const std::wstring& protected_dir,
                           const std::wstring& pins, bool harden_dacl) noexcept;

// True when any user hive under `users_root` has Pulse dialogs turned on
// (Software\Pulse\DialogAuto or DialogAuto32, Enabled=1). Production passes
// HKEY_USERS: every signed-in user's hive is loaded there, whichever account the
// elevated process itself runs as (an over-the-shoulder admin reads its own HKCU).
bool AnyUserDialogTakeoverEnabled(HKEY users_root = HKEY_USERS) noexcept;

// A file next to active-bridge.json recording that a user's own opt-in put the
// bridge there (on-demand provisioning, or setup staging it while takeover was on).
// It covers users who are not signed in when setup runs. DisableAndRemoveDialogBridge
// sweeps it with everything else.
inline constexpr wchar_t kDialogBridgeOptInMarker[] = L"user-opt-in";
DWORD WriteDialogBridgeOptInMarker(const std::wstring& bridge_root_override = {}) noexcept;
bool DialogBridgeOptInMarkerPresent(const std::wstring& bridge_root_override = {}) noexcept;

// Serializes everything that changes the shared bridge (on-demand provisioning,
// removal, and setup's own staging) across processes and sessions, so a second
// elevated run started while the first is still busy waits instead of stopping
// the service and replacing files under it. `error` is ERROR_SUCCESS once held,
// WAIT_TIMEOUT if another run kept it for `timeout_ms`.
class DialogBridgeMaintenanceLock {
public:
    explicit DialogBridgeMaintenanceLock(DWORD timeout_ms) noexcept;
    ~DialogBridgeMaintenanceLock();
    DialogBridgeMaintenanceLock(const DialogBridgeMaintenanceLock&) = delete;
    DialogBridgeMaintenanceLock& operator=(const DialogBridgeMaintenanceLock&) = delete;
    DWORD error = ERROR_SUCCESS;

private:
    HANDLE mutex_ = nullptr;
    bool held_ = false;
};

// Marks active-bridge.json disabled, restores HKLM COM backups, stops and deletes
// PulseDialogBroker service, and removes unlocked files under Common Files\Pulse\DialogBridge.
DWORD DisableAndRemoveDialogBridge(const std::wstring& app_dir_filter = {},
                                   const std::wstring& bridge_root_override = {}) noexcept;

} // namespace pulse::setup
