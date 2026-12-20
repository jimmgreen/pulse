# Pulse Native SDK — Autonomous Agent Playbook (`AGENTS.md`)

High-density reference for AI coding agents (Antigravity, Claude Code, Cursor, Codex) authoring Windows x64 C++20 plugins against the Pulse Native SDK (`PULSE_SDK_PREVIEW = 0`, `PULSE_ABI_VERSION_1 = 1`).

- **Source of truth**: Public C headers in [`include/pulse/`](include/pulse/abi.h) and machine metadata in [`api-catalog.json`](api-catalog.json).
- **Agent skill & MCP config**: [`skills/pulse-plugin-author/SKILL.md`](skills/pulse-plugin-author/SKILL.md) and [`mcp.example.json`](mcp.example.json).
- **Out-of-process worker reference**: [`samples/sandboxed-worker/`](samples/sandboxed-worker/README.md) (Stage D Win32 Job Object + framed pipe sidecar).

---

## 1. Five-Command Autonomous Loop (`new -> build -> test -> stage -> install`)

`tools/extensions/pulse_ext.py` works **100% offline** (no `pulse.exe` GUI required) and **auto-discovers** MSVC `vcvars64.bat`, `cmake`, and `ninja` via `vswhere.exe`. Run from the repository root or extracted SDK root:

```powershell
# 1. Scaffold from one of the 11 packable templates (default: quickstart; never overwrites existing files)
python tools/extensions/pulse_ext.py --json new C:/Work/my-plugin --id com.acme.my-plugin --name "Acme Plugin" --template quickstart

# 2. Build x64 DLL (auto-discovers MSVC vcvars64.bat + CMake + Ninja; zero pre-activated prompt needed)
python tools/extensions/pulse_ext.py --json build C:/Work/my-plugin --config Release

# 3. Smoke-test headlessly (<1s): validates manifest, PE64 exports, ABI lifecycle, commands & clean unload
#    (the Windows SDK zip ships bin/pulse_plugin_harness.exe, so no Pulse repository build is needed)
python tools/extensions/pulse_ext.py --json test C:/Work/my-plugin --smoke-commands --strict-resources

# 4. Stage: bind DLL (+ optional --file sidecars) SHA-256 into manifest, pack .pulse-ext, and verify
python tools/extensions/pulse_ext.py --json native-manifest C:/Work/my-plugin/manifest.json --library C:/Work/my-plugin/build/com_acme_my_plugin.dll --output C:/Work/my-plugin/build/manifest.json
python tools/extensions/pulse_ext.py --json pack C:/Work/my-plugin/build/manifest.json --output C:/Work/my-plugin/build/com.acme.my-plugin.pulse-ext
python tools/extensions/pulse_ext.py --json verify C:/Work/my-plugin/build/com.acme.my-plugin.pulse-ext

# 5. Install & enable into an isolated test store (never touch %LOCALAPPDATA%\Pulse during automated tests)
python tools/extensions/pulse_ext.py --json install C:/Work/my-plugin/build/com.acme.my-plugin.pulse-ext --store C:/Work/test-store --allow-native --accept-capabilities
python tools/extensions/pulse_ext.py --json enable com.acme.my-plugin --store C:/Work/test-store --allow-native
```

### Equivalent MCP Server Loop (`tools/extensions/native_author_mcp.py`)

1. `native_sdk_describe` — inspect interfaces, `cppWorkflows`, `templates` (11 packable), `abiSamples`, and `referenceSamples`. Use `pulse_ext.py --json capabilities --keyword archive-actions` to find a workflow offline.
2. `native_project_create` — scaffold `projects/<name>` with collision-free `id` and CMake target names.
3. `native_project_build` — auto-discover MSVC/CMake/Ninja and compile (`Release`, `RelWithDebInfo`, or `Debug`).
4. `native_plugin_test` — run offline manifest + PE64 checks and headless lifecycle/command smoke tests (`pulse_plugin_harness.exe`).
5. `native_package_stage` -> `native_package_install` — produce verified `.pulse-ext` and install into `<workspace>/.pulse-author/extensions`.
6. Optional live host check: `native_host_diagnose` -> `native_host_run` -> `native_host_logs` -> `native_host_stop`.

---

### Activation (when `OnStart` runs)

The host activates a package on first use of a `contributes.commands` entry, its settings page, or a preview/thumbnail it may serve. Packages that declare **no** `contributes.commands` (status items, columns, badges, folder/selection/file-operation hooks, or commands registered only at runtime) are activated ~0.4 s after each main window opens; so are packages that declare the `context.events` resource, even with static commands. A package that declares static commands **and** needs status items, columns or badges from the start (without `context.events`) must set the manifest root field `"activation": "startup"`; `"onDemand"` keeps a commandless package lazy.

### Localized strings (`strings.tsv`)

Put user-visible text in `<project>/strings.tsv` (UTF-8, tab-separated, header `key	zh-CN	zh-TW	en`; `zh-CN` required, empty cells fall back to it; placeholders `{0}`..`{9}` must match across languages). `build`/`dev` regenerate `strings.gen.hpp` automatically; `pulse_ext.py --json strings <project> --check` reports `strings_stale` (exit 1) and malformed tables fail with `invalid_strings` (exit 2, with the line number). Use `strings::Key()` / `strings::Key(a, b)` (returns `LocalText`) instead of inline `Tr(...)`; never edit the generated header.

## 2. C ABI Golden Rules (Non-Negotiable)

1. **Required exports**: Every primary plugin DLL must declare `PULSE_PLUGIN_SDK_PREVIEW()` at file scope (exports `PulsePluginSdkPreview` returning `0`) and `extern "C" __declspec(dllexport) PulseStatus PULSE_CALL PulsePluginEntryV1(const PulseHostV1* host, PulsePluginV1* out)`.
2. **Never throw C++ exceptions across `PULSE_CALL` boundaries**: Wrap every callback in `try { ... } catch (...)`: return a valid `PulseStatus` (`PULSE_ERROR_INITIALIZATION` in `PulsePluginEntryV1`/`activate`, `PULSE_ERROR_STATE` in status-returning callbacks such as preview/VFS/column hooks, `PULSE_TASK_FAILED` in task `work`) and swallow exceptions cleanly in `void` callbacks (`deactivate`, `destroy`, command/data/event callbacks); or use the RAII wrappers in `pulse/client.hpp` (`CommandRegistration`, `TaskGroup`, `DispatchQueue`, `Subscription`). Simplest: derive from `pulse::sdk::App` in `pulse/app.hpp` and finish the file with `PULSE_APP(YourApp)`; it writes the entry points, catches every exception at the ABI and tears everything down on deactivate.
3. **Strict `size` / `version` negotiation**: Check `host != nullptr && out != nullptr && host->size >= sizeof(PulseHostV1) && host->version == PULSE_ABI_VERSION_1 && host->query_interface != nullptr` and `out->size >= sizeof(PulsePluginV1)`. Set `out->size = sizeof(PulsePluginV1)` and `out->version = PULSE_ABI_VERSION_1`, and initialize every queried descriptor's `.size = sizeof(...)` before calling host functions.
4. **Borrowed `PulseStringView` lifetime**: Every `PulseStringView` (`{const char* data; uint32_t length;}`, UTF-8, **not guaranteed NUL-terminated**) passed into a plugin callback is **borrowed only until that callback returns**. Copy into `std::string` before capturing in async tasks or storing in plugin state. Conversely, views passed *to* synchronous-copy host APIs (`model.create`, `data.publish`, `task_ctx->report`, `preview_req->publish`) need only outlive that call.
5. **No cross-CRT ownership**: Never `free` / `delete` memory allocated by the host, and never pass `std::string` / `std::vector` across the C ABI.
6. **UI-thread affinity vs worker threads**:
   - `PulsePluginEntryV1`, `activate`, `deactivate`, `destroy`, `host->query_interface`, and all UI-thread-only host service calls (`pulse.ui.*` except `pulse.ui.data::publish`, `pulse.commands`, `pulse.context`, `pulse.directories`, `pulse.files`, `pulse.fileops`, `pulse.resources`, `pulse.settings.pages`, `pulse.dialogs`, `pulse.icons`, `pulse.diagnostics` `get_last_error`/`clear_last_error`, `pulse.pickers`, `pulse.workbench`, `pulse.tray`, `pulse.search`, `pulse.shell`, `pulse.associations`, `pulse.vfs`, `pulse.columns`, `pulse.statusbar`, `pulse.fileevents`, `pulse.messaging`, `pulse.actions`, `pulse.decorators`, `pulse.sidebar` except `set_item_badge`, `pulse.ai.tools` register/unregister, plus `pulse.preview` register/unregister/set_states/update_model, `pulse.tasks` create/cancel/get/release, and `pulse.staging::choose_destination`) run **exclusively on the owner UI thread**. Never block the UI thread with file I/O, hashing, compression, or `WaitForSingleObject`.
   - Offload heavy work to `pulse::sdk::TaskGroup` (`pulse.tasks` host workers) or a Win32 Job-Object-governed helper `.exe` (see [`samples/sandboxed-worker/`](samples/sandboxed-worker/README.md)).
   - From background threads, **only** `pulse.dispatch` (`post`/`cancel`), `pulse.ui.data` (`publish`), `pulse.diagnostics` V2 (`log`), `pulse.sidebar` (`set_item_badge`), `pulse.tasks` (`context->report` / `context->cancelled` before `work` returns), `pulse.preview` (`request->publish` / `request->cancelled` inside the preview worker callback), `pulse.decorators` / `pulse.ai.tools` / `pulse.commands` V3 menu-provider worker query callbacks, and `pulse.staging` (`create`/`commit`/`get`/`cancel`/`release`) are legal.
   - Before `destroy` returns, join all plugin-owned threads, release completed tasks (`TaskGroup::Collect`), unregister providers/commands, and close open file/process handles so `FreeLibrary` unloads cleanly (`unloadClean: true`).
7. **`frozen` vs `experimental` stability fallback (34 queryable host service interfaces: 12 `frozen` + 22 `experimental`)**:
   - **12 `frozen` interfaces** (`pulse.files`, `pulse.resources`, `pulse.dispatch`, `pulse.directories`, `pulse.context`, `pulse.fileops`, `pulse.commands` V1–V3, `pulse.preview`, `pulse.tasks`, `pulse.staging`, `pulse.settings.pages`, `pulse.dialogs`) + core entry ABI are binary-frozen for 1.x.
   - **22 `experimental` interfaces** (`pulse.ui.model`, `pulse.ui.events`, `pulse.ui.data`, `pulse.ui.mount`, `pulse.icons`, `pulse.diagnostics`, `pulse.pickers`, `pulse.workbench`, `pulse.tray`, `pulse.search`, `pulse.shell`, `pulse.associations`, `pulse.vfs`, `pulse.columns`, `pulse.statusbar`, `pulse.fileevents`, `pulse.messaging`, `pulse.actions`, `pulse.decorators`, `pulse.sidebar`, `pulse.ai.tools`, `pulse.palette`) may return `PULSE_ERROR_UNAVAILABLE` or `PULSE_ERROR_ABI` from `Host::Query` (`std::nullopt` in `TryQuery` helpers / `nullptr` in `App` optional accessors). Command/task/preview plugins must degrade gracefully when experimental surfaces are absent (test with `pulse_ext.py test --omit-experimental-ui`).
8. **Out-of-process isolation for untrusted parsers (`samples/sandboxed-worker`)**:
   - In-process DLLs share Pulse's address space and user privileges (`LoadLibraryExW` runs `DllMain` before `PulsePluginSdkPreview` is checked). Whenever parsing untrusted third-party formats or isolating crash/memory risk, keep the DLL as a thin `pulse.commands` + `pulse.tasks` bridge and spawn a sidecar `.exe` (bundled via `native.files`) inside a Win32 Job Object (`ActiveProcessLimit = 1`, `ProcessMemoryLimit`, `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, `PROCESS_CREATION_CHILD_PROCESS_RESTRICTED`, explicit `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` pipe inheritance, zero `USER32`/`GDI32`/`SHELL32` imports).

---

## 3. Manifest Rules & `resources` Mapping Table

`manifest.json` must be strict UTF-8 JSON (no BOM, no duplicate keys, `<= 65536` bytes) containing only `apiVersion` (`1`), `id` (`1..64` ASCII `[A-Za-z0-9._-]`, never `sample.*` or Windows device names), `name` (`<= 128` UTF-8 bytes), optional `resources` (unique subset of the 15 values below), optional `activation` (`"onDemand"` or `"startup"`), optional `contributes` (`commands` <= 32, `icons` <= 32, `fileHandlers` <= 32, `themes` <= 8, `iconThemes` <= 4, `layouts` <= 8), optional `showcase`, and `native` (injected via `pulse_ext.py native-manifest`).

| Queried SDK Interface / Operation | Required `manifest.json` `resources` Declaration(s) | Stability Tier |
|---|---|---|
| `pulse.palette` list / invoke | `context.read` for both, plus `operations.own` to invoke and the file declarations in `additionalActionResources` for matching actions | `experimental` |
| `pulse.ui.model` host bindings | `context.read` for folder and selection. Add `files.readCurrentDirectory` for `context.directoryEntries`. Transfer status and task require `operations.own` | `experimental` |
| `pulse.context` (`get`, `get_selection`) | `context.read` | `frozen` |
| `pulse.context` (`subscribe`) | `context.read`, `context.events` | `frozen` |
| `pulse.actions` V4 (`workspace_subscribe`) | `context.read`, `files.readDirectory`, `context.events` | `experimental` |
| `pulse.actions` V3+ (`workspace_read`, `pane_read`) | `context.read`, `files.readDirectory` | `experimental` |
| `pulse.actions` V2+ (`view_read`, `view_reveal`, `selection_apply`) and V3+ (`view_set_filter`, `view_set_group`) | `context.read`, `files.readCurrentDirectory` | `experimental` |
| `pulse.files` (`current_directory`) | `context.read` | `frozen` |
| `pulse.files` (`list`) | `files.readCurrentDirectory` | `frozen` |
| `pulse.files` V2 (`prepare_undo_rename`) | `files.readCurrentDirectory`, `files.renameCurrentDirectory`, `operations.own` | `frozen` |
| `pulse.files` (`prepare_rename`, `commit_rename`) | `files.readCurrentDirectory`, `files.renameCurrentDirectory`, `operations.own` | `frozen` |
| `pulse.files` (`task_get`, `task_cancel`) / `pulse.tasks` / `pulse.staging` | `operations.own` | `frozen` |
| `pulse.directories` (`open`, `refresh`, `list`) | `files.readDirectory` | `frozen` |
| `pulse.directories` (`watch`, `unwatch`) | `files.readDirectory`, `files.watchDirectory` | `frozen` |
| `pulse.directories` (`open_entry`) | `files.readDirectory`, `files.open` | `frozen` |
| `pulse.fileops` V5 (`list`, `peek`, `release`, `subscribe`) | `operations.own` | `frozen` |
| `pulse.fileops` (`submit` copy/move) | `files.transferCurrentSelection`, `operations.own` | `frozen` |
| `pulse.fileops` (`submit` recycle) | `files.deleteCurrentSelection`, `operations.own` | `frozen` |
| `pulse.fileops` (`submit_to_directory`) | `files.transferToDirectory`, `files.readDirectory`, `operations.own` | `frozen` |
| `pulse.fileops` (`submit_entries`) | `files.transferFromDirectory`, `files.transferToDirectory`, `files.readDirectory`, `operations.own` | `frozen` |
| `pulse.fileops` (`submit_directory_tree`) | `files.transferFromDirectory`, `files.transferToDirectory`, `files.readDirectory`, `files.transferDirectoryTree`, `operations.own` | `frozen` |
| `pulse.resources` (`stat`) | `files.readDirectory` (or `files.readCurrentDirectory`) | `frozen` |
| `pulse.resources` (`settings_get`, `settings_set`) / `pulse.settings.pages` | `settings.own` | `frozen` |
| `pulse.resources` (`audit_list`) | `audit.own` | `frozen` |
| `pulse.commands`, `pulse.preview`, `pulse.dispatch`, `pulse.dialogs` | *(none required by interface alone; declare resources for underlying data/ops)* | `frozen` |
| `pulse.ui.*`, `pulse.icons`, `pulse.diagnostics`, `pulse.pickers`, `pulse.workbench`, `pulse.tray`, `pulse.search`, `pulse.shell`, `pulse.associations`, `pulse.vfs`, `pulse.columns`, `pulse.statusbar`, `pulse.fileevents`, `pulse.messaging`, `pulse.actions`, `pulse.decorators`, `pulse.sidebar`, `pulse.ai.tools` | *(none required by interface alone; declare resources for underlying data/ops)* | `experimental` |

---

## 4. Packable Templates vs Reference Samples

- **11 Packable `new` Templates** (`examples/native/catalog.json`):
  - `quickstart` (default) — `pulse/app.hpp` + `pulse/kit.hpp`: commands, Pulse-styled dialog, background task, auto-saving settings page, zh-CN/zh-TW/en text that follows the host language. Start here unless a more specific template fits.
  - `file-columns` — extra Details columns and icon badges (`pulse.columns`, experimental): `AddColumn` / `AddBadge` callbacks on a host worker thread, tones, `RefreshColumns`, retitle on language change.
  - Status bar items (`pulse.statusbar`, experimental, no template): `App::AddStatusItem` / `UpdateStatusItem` / `SetStatusItemVisible` / `RemoveStatusItem` in `pulse/app.hpp`; up to 2 per package, text and/or icon, tone, tooltip, optional `on_click` on the UI thread; removed on stop.
  - Toolbar buttons: mark a command with `PULSE_COMMAND_TOOLBAR` (manifest `"toolbar": true`, `Command(...).Toolbar()`); the host pins it once on first sight (max 2 per package, not while hidden); a user unpin is final.
  - Read-only hooks: `App::OnFolderChange` / `OnSelectionChange` (`pulse.context`, `FolderContext`), `CurrentFolder()` / `CurrentSelection()`, and `OnFileOperation(fn, kinds)` (`pulse.fileevents`, experimental: finished copy/move/rename/delete/create/restore, max 8 subscriptions, 1024 items per event). UI thread; removed on stop.
  - Previews and thumbnails: `App::AddPreview(".ext", fn, flags)` (`pulse.preview`, `PreviewContext`: `Path()`, `Pixels()`, `Thumbnail()`, `Cancelled()`, `PublishBitmap` / `PublishArchive` / `PublishModel`). `fn` runs on a host worker (max 2 at once, no UI calls). `PULSE_PREVIEW_PROVIDER_THUMBNAIL` also feeds grid thumbnails (bitmap only; host scales down and caches; failure falls back to the system thumbnail).
  - `archive-dialog` — 7-Zip-style host dialog (`pulse.dialogs` V2: heading, icon, subject card, footnote), derived form states, folder picker via `pulse.pickers`.
  - `inspector` — directory stats, CAS settings (`pulse.resources`), audit view.
  - `rename-panel` — two-phase rename plan + host confirmation (`pulse.files`).
  - `reactive-panel` — `std::jthread` worker + `pulse.dispatch` + `pulse/client.hpp`.
  - `live-data` — paged & delta `pulse.ui.data` provider (`virtualList` / `dataTable` / `tree`).
  - `directory-browser` — read-only paged `pulse.directories` + `pulse.ui.data`.
  - `file-operations` — selection copy/move/recycle via `pulse.fileops`.
  - `directory-transfer` — explicit destination directory & tree copy (`PulseFileOpsV4`).
  - `directory-workbench` — dockable/windowed `pulse.ui.mount` + dual-directory transfer.
- **Reference Samples** (inspect/copy directly; not `pulse_ext.py new` templates):
  - [My Workbench](samples/workbench-customizer/README.md) connects commands, a status item, a sidebar, a live folder panel and the built-in action palette. Use [the platform guide](../../docs/extensions-native-platform.md) to choose services and fallback paths.
  - [Tree Compare](samples/tree-compare/README.md) compares folder contents in the background, with progress and cancellation.
  - [Archive actions](samples/archive-actions/README.md) combines owner-window shortcuts, nested menus and the 7-Zip dialog service. Only request an action from an explicit command. A successful handoff leaves the final decision to the user. Override `PreloadSettings()` to return false for commands that do not use settings.
  - [Folder comparison](include/pulse/folder_compare.hpp) needs two loaded panes and `pulse.actions` V3 or newer. Process one page per UI turn. On a stale cursor discard the scan and request a new comparison.
  - [`samples/view-selection`](samples/view-selection/README.md) — `App::SelectMatching` pages the focused list and applies one revision-checked batch. Use `ActionsClient::ViewRead`, `ViewReveal` and `SelectionApply` for explicit row control. Handle a missing V2 table and stale revisions.
  - [`samples/rename-selection/`](samples/rename-selection/README.md) — retain a `RenameBatch`, call `Preview` for a 1–64 file selection and `Commit` for native review. Only offer `PreviewUndo` on V2 for your own completed task. Cancel in `OnStop` to release an unused plan.
  - Use `App::OperationQueue()` on V5 for coalesced snapshots of the current attachment's file operations. Keep the subscription until teardown. `Peek` preserves a terminal result, `Release` drops it, including unread tree items.
  - [`samples/workspace-tools/`](samples/workspace-tools/README.md) — read pane totals, toggle filtering and group by a plugin column. On V4, retain a `WorkspaceSubscription` for the coalesced initial and change notifications. Re-read only the state you need.
  - `Messaging::Discover` and `CallAsync` require V2. Keep the `MessageRequest` alive and cancel it on the UI thread before teardown. Deferred delivery still runs the provider on that thread.
  - Use `FileWriter::WriteBatch` inside a worker for one staged directory tree. Cancellation during delivery may leave partial output.
  - [`samples/sandboxed-worker/`](samples/sandboxed-worker/README.md) — Stage D out-of-process worker (`pulse.commands` + `pulse.tasks` + Job Object + pipe IPC + `native.files` sidecar `.exe`).
  - [`samples/archive/`](samples/archive/plugin.cpp) — multi-file archive preview, extraction staging, settings page, and 7z/ZIP writer.

---

## 5. Rapid Troubleshooting Table

| Error Code / Symptom | Root Cause | Immediate Fix |
|---|---|---|
| `PULSE_ERROR_SDK_PREVIEW` / `abi_exports_missing` | Missing `PULSE_PLUGIN_SDK_PREVIEW()` macro or compiled against old `abi.h` | Include `<pulse/sdk.hpp>`, place `PULSE_PLUGIN_SDK_PREVIEW()` at file scope, rebuild x64 DLL. |
| `toolchain_not_ready` | MSVC x64 / Windows SDK / CMake / Ninja missing | Run `pulse_ext.py --json doctor --toolchain` to inspect `missingReasons`; install VS C++ x64 workload. |
| `reserved_id` / `invalid_manifest` | `id` starts with `sample.`, uses Windows device name, or legacy manifest keys (`runtime`, `commands`, `panel`) | Use reverse-DNS `com.org.feature`; put static commands under `contributes.commands`, remove legacy keys. |
| `plugin_test_failed` (`missingResourceDeclarations`) | Plugin queried `pulse.tasks` / `pulse.context` / `pulse.files` without declaring matching `resources` | Add the missing permission string(s) from Section 3 to `manifest.json` `resources`. |
| `plugin_test_failed` (`unloadClean: false`) | Detached thread, unreleased `TaskGroup` / open file handle, or `LoadLibrary` cycle pinning DLL | Join threads in `deactivate`/`destroy`, call `tasks.CancelAll()` + `tasks.Collect()`, `dispatch.Close()`, `commands.clear()`, close handles before `destroy` returns. |
| `PULSE_ERROR_ARGUMENT` on `model.create` | `Stack`/`ScrollView` node given `.text`, or `TextInput`/`Select` missing accessible `.text` label | Remove `.text` from layout containers; always set `.String(&PulseUiModelNode::text, "Label")` (or `.Text("Label")`) on inputs/selects. |
| `extras(...)`/`padding`/`tooltip`/`pointerState` rejected | `Padding` on a non-container, `Tooltip` on a container, `PointerState` off a Canvas or undeclared, or an extra naming a missing node ID | Padding only on `VStack`/`HStack`/`Grid`/`Card`; tooltips on controls; declare the pointer state key with `ModelTree::State`. Prefer `ModelTree::Build`, which also keeps the tree at `PULSE_UI_MODEL_TREE_SIZE_V1` when no extras are used. |
| Sidecar `.exe` / `.dll` missing after install | Helper binary not bound in `manifest.json` `native.files` | Pass `--file path/to/worker.exe` to `pulse_ext.py native-manifest` (or `files=[...]` in `native_package_stage`). |
