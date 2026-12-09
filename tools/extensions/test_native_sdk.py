"""Validate a native source SDK, compile author DLLs and run wrapper lifecycle tests."""
import argparse
import hashlib
import json
import re
from pathlib import Path, PurePosixPath
import struct
import subprocess
import zipfile

from bundle_native_sdk import THEME_ASSETS, THEME_FILES

# The one prebuilt tool a source SDK may carry (bundle_native_sdk.py --harness).
PREBUILT_ALLOWED = frozenset({"bin/pulse_plugin_harness.exe"})
PREBUILT_MAX_BYTES = 16 * 1024 * 1024


def _x64_executable(data):
    if len(data) < 64 or data[:2] != b"MZ":
        return False
    offset = struct.unpack_from("<I", data, 60)[0]
    return (offset + 24 <= len(data) and data[offset:offset + 4] == b"PE\0\0" and
            struct.unpack_from("<H", data, offset + 4)[0] == 0x8664 and
            not struct.unpack_from("<H", data, offset + 22)[0] & 0x2000)


def extract(archive, destination):
    destination = Path(destination)
    if destination.exists():
        raise ValueError("Extraction destination must not exist")
    with zipfile.ZipFile(archive) as source:
        infos = source.infolist()
        names = [entry.filename for entry in infos]
        if len(names) != len(set(names)):
            raise ValueError("Duplicate names or excessive SDK size")
        for entry in infos:
            name = PurePosixPath(entry.filename)
            if name.is_absolute() or ".." in name.parts or "\\" in entry.filename or ":" in entry.filename or entry.is_dir() or (entry.external_attr >> 16) & 0o170000 == 0o120000:
                raise ValueError("Unsafe archive entry")
        if "native-sdk-manifest.json" not in names or source.getinfo("native-sdk-manifest.json").file_size > 1024 * 1024:
            raise ValueError("Missing or excessive SDK manifest")
        manifest = json.loads(source.read("native-sdk-manifest.json"))
        prebuilt = manifest.get("prebuilt", {})
        if not isinstance(prebuilt, dict) or set(prebuilt) - PREBUILT_ALLOWED:
            raise ValueError("Unexpected prebuilt SDK content")
        # Separate budgets for sources, the fixed list of image assets and the declared harness.
        if (sum(entry.file_size for entry in infos
                if entry.filename not in prebuilt and entry.filename not in THEME_ASSETS) > 4 * 1024 * 1024 or
                sum(entry.file_size for entry in infos if entry.filename in THEME_ASSETS) > 2 * 1024 * 1024 or
                any(entry.file_size > PREBUILT_MAX_BYTES for entry in infos if entry.filename in prebuilt)):
            raise ValueError("Duplicate names or excessive SDK size")
        if set(names) != set(manifest["files"]) | {"native-sdk-manifest.json"}:
            raise ValueError("Unexpected SDK contents")
        for name, digest in manifest["files"].items():
            if hashlib.sha256(source.read(name)).hexdigest() != digest:
                raise ValueError("SDK content hash mismatch")
        destination.mkdir(parents=True)
        source.extractall(destination)
    return destination


def validate(root):
    root = Path(root).resolve()
    manifest = json.loads((root / "native-sdk-manifest.json").read_text(encoding="utf-8"))
    if manifest["delivery"] != "source-only" or manifest["hostIncluded"] is not False:
        raise ValueError("Expected source SDK without host")
    prebuilt = manifest.get("prebuilt", {})
    if not isinstance(prebuilt, dict) or set(prebuilt) - PREBUILT_ALLOWED or not set(prebuilt) <= set(manifest["files"]):
        raise ValueError("Unexpected prebuilt SDK content")
    for name, info in prebuilt.items():
        data = (root / name).read_bytes()
        if (not isinstance(info, dict) or info.get("purpose") != "headless-plugin-harness" or
                info.get("architecture") != "windows-x64" or info.get("bytes") != len(data) or not _x64_executable(data)):
            raise ValueError("Prebuilt harness is not the declared x64 executable")
    allowed = ("sdk/native/", "examples/native/", "tools/extensions/")
    authoring_files = {
        "docs/extensions-sdk-quickstart.md",
        "docs/extensions-native-platform.md",
        "docs/extensions-sdk-lifecycle-and-support.md",
        "docs/extensions-themes.md",
        "docs/native-packages.md",
        *THEME_FILES,
        "sdk/native/README.md",
        "sdk/typescript/index.d.ts",
        "sdk/typescript/manifest.generated.d.ts",
        "sdk/typescript/api.generated.d.ts",
        "schemas/extensions/manifest.schema.json",
        "schemas/extensions/layout-profile.schema.json",
        "schemas/extensions/api_metadata.json",
        "schemas/extensions/resource-request.schema.json",
        "schemas/extensions/resource-response.schema.json",
        "schemas/extensions/store.schema.json",
        "examples/native/catalog.json",
    }
    missing_examples = set(THEME_FILES).difference(manifest["files"])
    if missing_examples:
        raise ValueError(f"Missing theme example files: {sorted(missing_examples)}")
    for name, digest in manifest["files"].items():
        if name in prebuilt:
            pass
        elif (not name.startswith(allowed) and name not in authoring_files) or PurePosixPath(name).suffix.lower() in (".dll", ".exe", ".lib"):
            raise ValueError("Private or binary content in source SDK")
        path = (root / name).resolve()
        try:
            path.relative_to(root)
        except ValueError as error:
            raise ValueError("SDK path escapes its root") from error
        if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
            raise ValueError("SDK content mismatch")
    catalog = json.loads((root / "sdk/native/api-catalog.json").read_text(encoding="utf-8"))
    if any(item["name"] == "pulse.ui" for item in catalog["interfaces"]):
        raise ValueError("Unexpected native interface contract")
    abi = (root / "sdk/native/include/pulse/abi.h").read_text(encoding="utf-8")
    preview = int(re.search(r"#define PULSE_SDK_PREVIEW (\d+)u?", abi).group(1))
    if catalog.get("sdkPreview") != preview:
        raise ValueError("Native SDK preview discovery/header mismatch")
    model = next(item for item in catalog["interfaces"] if item["name"] == "pulse.ui.model")
    header = (root / "sdk/native/include/pulse/ui_model.h").read_bytes()
    if hashlib.sha256(header).hexdigest() != model["headerContract"]["sha256"]:
        raise ValueError("Native model discovery/header mismatch")
    data = next(item for item in catalog["interfaces"] if item["name"] == "pulse.ui.data")
    data_header = (root / "sdk/native/include/pulse/ui_data.h").read_bytes()
    if (hashlib.sha256(data_header).hexdigest() != data["headerContract"]["sha256"] or
            data_header.decode("utf-8") != data["headerContract"]["text"]):
        raise ValueError("Native data discovery/header mismatch")
    if not {"sdk/native/include/pulse/ui_data.h", "sdk/native/README.md"}.issubset(manifest["files"]):
        raise ValueError("Missing native data authoring files")
    for name, filename in (("pulse.files", "files.h"), ("pulse.resources", "resources.h"),
                           ("pulse.ui.events", "ui_events.h"), ("pulse.dispatch", "dispatch.h"),
                           ("pulse.directories", "directories.h"), ("pulse.context", "context.h"),
                           ("pulse.fileops", "fileops.h"), ("pulse.actions", "actions.h"), ("pulse.ui.mount", "ui_mount.h"), ("pulse.commands", "commands.h"), ("pulse.icons", "icons.h"), ("pulse.dialogs", "dialogs.h"), ("pulse.diagnostics", "diagnostics.h"), ("pulse.pickers", "pickers.h"), ("pulse.workbench", "workbench.h"), ("pulse.tray", "tray.h"), ("pulse.search", "search.h"), ("pulse.shell", "shell.h"), ("pulse.associations", "associations.h"), ("pulse.vfs", "vfs.h"), ("pulse.columns", "columns.h"), ("pulse.statusbar", "statusbar.h"), ("pulse.fileevents", "fileevents.h"), ("pulse.messaging", "messaging.h"), ("pulse.decorators", "decorators.h"), ("pulse.sidebar", "sidebar.h"), ("pulse.palette", "palette.h"), ("pulse.ai.tools", "ai_tools.h"), ("pulse.preview", "preview.h"), ("pulse.preview.viewport", "preview_viewport.h"), ("pulse.tasks", "tasks.h"), ("pulse.staging", "staging.h"), ("pulse.settings.pages", "settings_pages.h")):
        interface = next(item for item in catalog["interfaces"] if item["name"] == name)
        header_path = "sdk/native/include/pulse/" + filename
        if header_path not in manifest["files"]:
            raise ValueError("Missing native directory/context authoring header")
        header = (root / header_path).read_bytes()
        if (hashlib.sha256(header).hexdigest() != interface["headerContract"]["sha256"] or
                header.decode("utf-8") != interface["headerContract"]["text"]):
            raise ValueError("Native interface discovery/header mismatch")
    if "sdk/native/README.md" not in manifest["files"]:
        raise ValueError("Missing native directory authoring guide")
    if "sdk/native/README.md" not in manifest["files"]:
        raise ValueError("Missing native file operation authoring guide")
    if not {"examples/native/directory-transfer/" + name for name in
            ("CMakeLists.txt", "plugin.cpp", "manifest.json", "README.md")}.issubset(manifest["files"]):
        raise ValueError("Missing native directory transfer authoring files")
    permissions = json.loads((root / "schemas/extensions/manifest.schema.json").read_text(encoding="utf-8"))["properties"]["resources"]
    if catalog["resourceDeclarations"] != permissions:
        raise ValueError("Native resource declarations/schema mismatch")
    return root


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--sdk-root", type=Path)
    source.add_argument("--archive", type=Path)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--validate-only", action="store_true")
    # The archive reference sample links official 7-Zip; its x64 7z.dll, License.txt and
    # NOTICE.txt are not part of the SDK, so that sample builds only when they are given.
    parser.add_argument("--sevenzip-dir", type=Path)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    root = validate(extract(args.archive, args.work / "sdk") if args.archive else args.sdk_root)
    report = {"validated": True, "hostIncluded": False, "dllsCompiled": False, "hostUiTested": False}
    if not args.validate_only:
        with (args.work / "compile.log").open("w", encoding="utf-8") as log:
            abi = args.work / "abi-check"
            abi.mkdir()
            (abi / "main.cpp").write_text('''#include <cstddef>
#pragma pack(push, 1)
#include <pulse/abi.h>
#include <pulse/actions.h>
#include <pulse/messaging.h>
#include <pulse/ui.h>
#include <pulse/files.h>
#include <pulse/directories.h>
#include <pulse/context.h>
#include <pulse/commands.h>
#include <pulse/preview.h>
#include <pulse/preview_viewport.h>
#include <pulse/tasks.h>
#include <pulse/staging.h>
#include <pulse/settings_pages.h>
#include <pulse/fileops.h>
#include <pulse/ui_model.h>
#include <pulse/ui_data.h>
#include <pulse/resources.h>
#include <pulse/ui_events.h>
#include <pulse/ui_mount.h>
#include <pulse/icons.h>
#include <pulse/dialogs.h>
#include <pulse/diagnostics.h>
#include <pulse/pickers.h>
#include <pulse/workbench.h>
#include <pulse/tray.h>
#include <pulse/search.h>
#include <pulse/shell.h>
#include <pulse/associations.h>
#include <pulse/vfs.h>
#include <pulse/columns.h>
#include <pulse/statusbar.h>
#include <pulse/fileevents.h>
#include <pulse/decorators.h>
#include <pulse/sidebar.h>
#include <pulse/ai_tools.h>
#include <pulse/palette.h>
#include <pulse/dispatch.h>
struct RestoredPacking { char c; uint64_t value; };
#pragma pack(pop)
#include <pulse/messaging.hpp>
#include <pulse/workspace.hpp>
#include <pulse/panel.hpp>
#include <pulse/file_writer.hpp>
static_assert(offsetof(RestoredPacking, value) == 1);
static_assert(alignof(PulseHostV1) == 8);
static_assert(alignof(PulseIconsV1) == 8);
static_assert(alignof(PulseIconsV2) == 8);
static_assert(offsetof(PulseIconsV2, register_icon) == offsetof(PulseIconsV1, register_icon));
static_assert(offsetof(PulseIconsV2, resolve_builtin) == offsetof(PulseIconsV1, resolve_builtin));
static_assert(offsetof(PulseIconsV2, resolve_icon) == sizeof(PulseIconsV1));
static_assert(alignof(PulseDialogsV1) == 8);
static_assert(alignof(PulseDialogsV2) == 8);
static_assert(offsetof(PulseDialogsV2, show) == offsetof(PulseDialogsV1, show));
static_assert(offsetof(PulseDialogsV2, set_states) == offsetof(PulseDialogsV1, set_states));
static_assert(offsetof(PulseDialogsV2, close) == offsetof(PulseDialogsV1, close));
static_assert(offsetof(PulseDialogsV2, subscribe_command) == sizeof(PulseDialogsV1));
static_assert(alignof(PulseDiagnosticsV1) == 8);
static_assert(alignof(PulseDiagnosticsV2) == 8);
static_assert(offsetof(PulseDiagnosticsV2, get_last_error) == offsetof(PulseDiagnosticsV1, get_last_error));
static_assert(offsetof(PulseDiagnosticsV2, clear_last_error) == offsetof(PulseDiagnosticsV1, clear_last_error));
static_assert(offsetof(PulseDiagnosticsV2, log) == sizeof(PulseDiagnosticsV1));
static_assert(alignof(PulseActionsV1) == 8);
static_assert(offsetof(PulseActionsV2, view_read) == sizeof(PulseActionsV1));
static_assert(offsetof(PulseActionsV2, selection_clear) == offsetof(PulseActionsV1, selection_clear));
static_assert(sizeof(PulseActionsV2) == sizeof(PulseActionsV1) + 3 * sizeof(void*));
static_assert(alignof(PulseActionViewPage) == 8 && alignof(PulseActionViewItem) == 8);
static_assert(alignof(PulseTabState) == 4);
static_assert(sizeof(PulseTabState) == 24);
static_assert(alignof(PulsePaneState) == 4);
static_assert(sizeof(PulsePaneState) == 16);
static_assert(alignof(PulsePreviewV2) == 8);
static_assert(offsetof(PulsePreviewV2, register_provider) == offsetof(PulsePreviewV1, register_provider));
static_assert(offsetof(PulsePreviewV2, unregister_provider) == offsetof(PulsePreviewV1, unregister_provider));
static_assert(offsetof(PulsePreviewV2, register_provider_v2) == sizeof(PulsePreviewV1));
static_assert(alignof(PulsePreviewProviderV2) == 8);
static_assert(PULSE_PREVIEW_RESULT_SIZE_V1 == offsetof(PulsePreviewResult, text_content));
static_assert(PULSE_COLUMN_VALUE_V1_SIZE == offsetof(PulseColumnValue, has_sort_number));
static_assert(PULSE_COLUMN_VALUE_V2_SIZE == sizeof(PulseColumnValue));
static_assert(offsetof(PulseActionsV3, workspace_read) == sizeof(PulseActionsV2));
static_assert(offsetof(PulseUiMountV3, get_bounds) == sizeof(PulseUiMountV2));
static_assert(alignof(PulseMessagingV1) == 8);
static_assert(offsetof(PulseActionsV4, workspace_subscribe) == sizeof(PulseActionsV3));
static_assert(offsetof(PulseMessagingV2, discover) == sizeof(PulseMessagingV1));
static_assert(alignof(PulseUiMountV2) == 8);
static_assert(offsetof(PulseUiMountV2, unsubscribe) == offsetof(PulseUiMountV1, unsubscribe));
static_assert(offsetof(PulseUiMountV2, supported_placements) == sizeof(PulseUiMountV1));
static_assert(alignof(PulsePickersV1) == 8);
static_assert(alignof(PulseWorkbenchV1) == 8);
static_assert(alignof(PulseWorkbenchV2) == 8);
static_assert(offsetof(PulseWorkbenchV2, show_snack) == offsetof(PulseWorkbenchV1, show_snack));
static_assert(offsetof(PulseWorkbenchV2, set_clipboard_text) == offsetof(PulseWorkbenchV1, set_clipboard_text));
static_assert(offsetof(PulseWorkbenchV2, open_search) == sizeof(PulseWorkbenchV1));
static_assert(alignof(PulseWorkbenchV3) == 8);
static_assert(offsetof(PulseWorkbenchV3, unsubscribe_appearance) == offsetof(PulseWorkbenchV2, unsubscribe_appearance));
static_assert(offsetof(PulseWorkbenchV3, query_locale) == sizeof(PulseWorkbenchV2));
static_assert(alignof(PulseTrayV1) == 8);
static_assert(alignof(PulseSearchV1) == 8);
static_assert(alignof(PulseShellV1) == 8);
static_assert(alignof(PulseAssociationsV1) == 8);
static_assert(alignof(PulseAssociationEntry) == 8);
static_assert(alignof(PulseAssociationStatus) == 8);
static_assert(alignof(PulseVfsV1) == 8);
static_assert(alignof(PulseVfsEntry) == 8);
static_assert(alignof(PulseVfsMountDesc) == 8);
static_assert(PULSE_VFS_MOUNT_DESC_V1_SIZE == offsetof(PulseVfsMountDesc, extract_items));
static_assert(PULSE_VFS_MOUNT_DESC_V2_SIZE == sizeof(PulseVfsMountDesc));
static_assert(alignof(PulseVfsOperation) == 8);
static_assert(alignof(PulseVfsChange) == 8);
static_assert(alignof(PulseColumnsV1) == 8);
static_assert(alignof(PulseColumnItem) == 8);
static_assert(alignof(PulseColumnValue) == 8);
static_assert(alignof(PulseBadgeValue) == 8);
static_assert(alignof(PulseColumnBatch) == 8);
static_assert(alignof(PulseColumnDesc) == 8);
static_assert(alignof(PulseBadgeDesc) == 8);
static_assert(alignof(PulseStatusBarV1) == 8);
static_assert(alignof(PulseStatusItemDesc) == 8);
static_assert(alignof(PulseFileEventsV1) == 8);
static_assert(alignof(PulseFileEventItem) == 8);
static_assert(alignof(PulseFileEvent) == 8);
static_assert(alignof(PulseCommandsV2) == 8);
static_assert(offsetof(PulseCommandsV2, register_command) == offsetof(PulseCommandsV1, register_command));
static_assert(offsetof(PulseCommandsV2, unregister_command) == offsetof(PulseCommandsV1, unregister_command));
static_assert(offsetof(PulseCommandsV2, update_command) == sizeof(PulseCommandsV1));
static_assert(alignof(PulseCommandsV3) == 8);
static_assert(offsetof(PulseCommandsV3, set_command_flags) == offsetof(PulseCommandsV2, set_command_flags));
static_assert(offsetof(PulseCommandsV3, register_menu_provider) == sizeof(PulseCommandsV2));
static_assert(alignof(PulseDecoratorsV1) == 8);
static_assert(alignof(PulseItemDecoration) == 8);
static_assert(alignof(PulseDetailsSection) == 8);
static_assert(alignof(PulseSidebarV1) == 8);
static_assert(sizeof(PulseSidebarV1) == 56);
static_assert(alignof(PulseSidebarSectionDesc) == 8);
static_assert(alignof(PulseSidebarItemDesc) == 8);
static_assert(alignof(PulseAiToolsV1) == 8);
static_assert(alignof(PulseAiToolDesc) == 8);
static_assert(alignof(PulseAiContextRequest) == 8);
static_assert(alignof(PulsePreviewV1) == 8);
static_assert(alignof(PulsePreviewViewportV1) == 8);
static_assert(alignof(PulseStagingV1) == 8);
static_assert(alignof(PulseSettingsPagesV1) == 8);
static_assert(sizeof(PulseSettingsPagesV1) == 40);
static_assert(offsetof(PulseSettingsPagesV1, create) == 16);
static_assert(offsetof(PulseSettingsPagesV1, query) == 24);
static_assert(offsetof(PulseSettingsPagesV1, remove) == 32);
static_assert(alignof(PulseSettingsPagesV2) == 8);
static_assert(offsetof(PulseSettingsPagesV2, create) == offsetof(PulseSettingsPagesV1, create));
static_assert(offsetof(PulseSettingsPagesV2, remove) == offsetof(PulseSettingsPagesV1, remove));
static_assert(offsetof(PulseSettingsPagesV2, create_tab) == sizeof(PulseSettingsPagesV1));
static_assert(alignof(PulseSettingsTabDesc) == 8);
static_assert(alignof(PulseStageSnapshot) == 8);
static_assert(offsetof(PulseStageSnapshot, task_id) == 16);
static_assert(offsetof(PulseStagingV1, choose_destination) == 56);
static_assert(alignof(PulseUiModelV1) == 8);
static_assert(alignof(PulseFilesV1) == 8);
static_assert(offsetof(PulseFilesV2, prepare_undo_rename) == sizeof(PulseFilesV1));
static_assert(offsetof(PulseFilesV2, discard_rename_plan) == sizeof(PulseFilesV1) + sizeof(void*));
static_assert(offsetof(PulseFileOpsV5, list) == sizeof(PulseFileOpsV4));
static_assert(alignof(PulseFileOperationQueueEvent) == 8);
static_assert(alignof(PulseDirectoriesV1) == 8);
static_assert(alignof(PulseDirectoryRow) == 8);
static_assert(alignof(PulseDirectoryReply) == 8);
static_assert(alignof(PulseDirectoryChange) == 8);
static_assert(alignof(PulseContextV1) == 8);
static_assert(alignof(PulseFileOpsV1) == 8);
static_assert(alignof(PulseFileOpsV2) == 8);
static_assert(alignof(PulseFileOpsV3) == 8);
static_assert(alignof(PulseFileOpsV4) == 8);
static_assert(offsetof(PulseFileOpsV2, submit) == offsetof(PulseFileOpsV1, submit));
static_assert(offsetof(PulseFileOpsV2, get) == offsetof(PulseFileOpsV1, get));
static_assert(offsetof(PulseFileOpsV2, cancel) == offsetof(PulseFileOpsV1, cancel));
static_assert(offsetof(PulseFileOpsV2, submit_to_directory) == sizeof(PulseFileOpsV1));
static_assert(offsetof(PulseFileOpsV3, submit) == offsetof(PulseFileOpsV1, submit));
static_assert(offsetof(PulseFileOpsV3, get) == offsetof(PulseFileOpsV1, get));
static_assert(offsetof(PulseFileOpsV3, cancel) == offsetof(PulseFileOpsV1, cancel));
static_assert(offsetof(PulseFileOpsV3, submit_to_directory) == offsetof(PulseFileOpsV2, submit_to_directory));
static_assert(offsetof(PulseFileOpsV3, submit_entries) == sizeof(PulseFileOpsV2));
static_assert(offsetof(PulseFileOpsV4, submit_directory_tree) == sizeof(PulseFileOpsV3));
static_assert(offsetof(PulseFileOpsV4, get_item) == sizeof(PulseFileOpsV3) + sizeof(void*));
static_assert(alignof(PulseContextSnapshot) == 8);
static_assert(alignof(PulseUiModelV1) == 8);
static_assert(alignof(PulseUiDataV1) == 8);
static_assert(alignof(PulseUiDataRequest) == 8);
static_assert(alignof(PulseUiDataBinding) == 8);
static_assert(alignof(PulseUiDataPage) == 8);
static_assert(alignof(PulseResourcesV1) == 8);
static_assert(alignof(PulseUiEventsV1) == 8);
static_assert(alignof(PulseUiMountV1) == 8);
static_assert(sizeof(PulseUiMountInfo) == 40);
static_assert(offsetof(PulseUiMountV1, set) == 16);
static_assert(alignof(PulseDispatchV1) == 8);
static_assert(offsetof(PulseUiModelString, value) == 8);
int main() { return 0; }
''', encoding="utf-8")
            (abi / "CMakeLists.txt").write_text('cmake_minimum_required(VERSION 3.25)\nproject(NativeAbiCheck LANGUAGES CXX)\nadd_executable(abi_check main.cpp)\ntarget_compile_features(abi_check PRIVATE cxx_std_20)\ntarget_compile_options(abi_check PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)\ntarget_include_directories(abi_check PRIVATE "${PULSE_SDK_INCLUDE}")\n', encoding="utf-8")
            for command in (["cmake", "-S", str(abi.resolve()), "-B", str((abi / "build").resolve()), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DPULSE_SDK_INCLUDE=" + str(root / "sdk/native/include")], ["cmake", "--build", str((abi / "build").resolve())]):
                subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
            for example in ("basic", "quickstart", "file-columns", "archive-dialog", "rename-panel", "inspector", "reactive-panel", "live-data", "directory-browser", "file-operations", "directory-transfer", "directory-workbench"):
                build = (args.work / ("build-" + example)).resolve()
                for command in (["cmake", "-S", str(root / "examples/native" / example), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DPULSE_SDK_INCLUDE=" + str(root / "sdk/native/include")], ["cmake", "--build", str(build)]):
                    subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
            for name in ("pulse_rename_lower.dll", "pulse_rename_upper.dll"):
                if not (args.work / "build-rename-panel" / name).is_file():
                    raise ValueError("Missing author DLL " + name)
            for directory, name in (("basic", "pulse_native_example.dll"), ("quickstart", "pulse_quickstart.dll"), ("file-columns", "pulse_file_columns.dll"), ("archive-dialog", "pulse_archive_dialog.dll"), ("inspector", "pulse_inspector.dll"), ("reactive-panel", "pulse_reactive.dll"), ("live-data", "pulse_live_data.dll"), ("directory-browser", "pulse_directory_browser.dll"), ("file-operations", "pulse_file_operations.dll"), ("directory-transfer", "pulse_directory_transfer.dll"), ("directory-workbench", "pulse_directory_workbench.dll")):
                if not (args.work / ("build-" + directory) / name).is_file():
                    raise ValueError("Missing author DLL " + name)
            # Reference samples under sdk/native/samples: the out-of-process worker always,
            # the 7-Zip archive sample when its third-party engine is supplied.
            samples = [("sandboxed-worker", [], ("pulse_sandboxed_worker.dll", "sandboxed_worker.exe")),
                       ("view-selection", [], ("pulse_view_selection.dll",)),
                       ("workspace-tools", [], ("pulse_workspace_tools.dll",)),
                       ("rename-selection", [], ("pulse_rename_selection.dll",)),
                       ("archive-actions", [], ("pulse_archive_actions.dll",)),
                       ("tree-compare", [], ("pulse_tree_compare.dll",)),
                       ("workbench-customizer", [], ("pulse_workbench_customizer.dll",))]
            if args.sevenzip_dir:
                samples.append(("archive", ["-DPULSE_7ZIP_DIR=" + str(args.sevenzip_dir.resolve())], ("pulse_archive.dll",)))
            for sample, extra, outputs in samples:
                build = (args.work / ("build-sample-" + sample)).resolve()
                for command in (["cmake", "-S", str(root / "sdk/native/samples" / sample), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DPULSE_SDK_INCLUDE=" + str(root / "sdk/native/include")] + extra, ["cmake", "--build", str(build)]):
                    subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)
                for name in outputs:
                    if not (build / name).is_file():
                        raise ValueError("Missing sample output " + name)
            with (args.work / "wrapper-test.log").open("w", encoding="utf-8") as test_log:
                subprocess.run([str((args.work / "build-reactive-panel/pulse_client_wrapper_test.exe").resolve())], check=True, stdout=test_log, stderr=subprocess.STDOUT)
            with (args.work / "data-provider-test.log").open("w", encoding="utf-8") as test_log:
                subprocess.run([str((args.work / "build-live-data/pulse_live_data_test.exe").resolve())], check=True, stdout=test_log, stderr=subprocess.STDOUT)
            with (args.work / "directory-provider-test.log").open("w", encoding="utf-8") as test_log:
                subprocess.run([str((args.work / "build-directory-browser/pulse_directory_browser_test.exe").resolve())], check=True, stdout=test_log, stderr=subprocess.STDOUT)
        report["dllsCompiled"] = True
        report["abiPackingCompiled"] = True
        report["dllCount"] = 13 + len(samples)
        report["samplesCompiled"] = [sample for sample, _, _ in samples]
        report["directoryProviderTestsPassed"] = True
        report["dataProviderTestsPassed"] = True
        report["wrapperTestsPassed"] = True
    (args.work / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report))


if __name__ == "__main__":
    main()
