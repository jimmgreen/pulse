# Native DLL packages

Native packages load a trusted Windows x64 DLL inside the Pulse process with the user's privileges. Resource declarations appear at installation. The new `pulse.actions` V2 operations `view_read`, `view_reveal` and `selection_apply` also check for both `context.read` and `files.readCurrentDirectory`. V3 applies the same checks for filter and group changes. Reading tabs or other panes requires both `context.read` and `files.readDirectory`. Subscribing to workspace changes with `pulse.actions` V4 also requires `context.events`. The `pulse.files` V2 undo preview requires `files.readCurrentDirectory`, `files.renameCurrentDirectory` and `operations.own`. Queue access in `pulse.fileops` V5 requires `operations.own` and covers only requests from this attachment. These checks do not sandbox the DLL. Review the source and binary provenance before explicitly consenting. `describe_extension_api`, manifest validation, SDK discovery and manifest generation never grant execution authority.

**Trust boundary (`LoadLibraryExW` and `PULSE_SDK_PREVIEW`)**: When activating an enabled native package, Windows `LoadLibraryExW` maps the DLL image and may execute `DllMain` and TLS callbacks **before** Pulse queries `PulsePluginSdkPreview` (`PULSE_SDK_PREVIEW = 0`). The SDK 1.0.0 Release host accepts marker 0 and the reviewed Preview 3 marker. It rejects missing or other markers. The export check establishes ABI compatibility only. Load trusted binaries only.

**Stability tiers (`frozen` vs `experimental`)**: `sdk/native/api-catalog.json` partitions the **35 queryable host service interfaces** (plus Core Entry ABI) into **`frozen`** (Core Entry ABI + 12 host service interfaces: `pulse.files`, `pulse.resources`, `pulse.dispatch`, `pulse.directories`, `pulse.context`, `pulse.fileops`, `pulse.commands`, `pulse.preview`, `pulse.tasks`, `pulse.staging`, `pulse.settings.pages`, `pulse.dialogs`) and **`experimental`** (23 interfaces: `pulse.ui.model`, `pulse.ui.events`, `pulse.ui.data`, `pulse.ui.mount`, `pulse.icons`, `pulse.diagnostics`, `pulse.pickers`, `pulse.workbench`, `pulse.tray`, `pulse.search`, `pulse.shell`, `pulse.associations`, `pulse.vfs`, `pulse.columns`, `pulse.statusbar`, `pulse.fileevents`, `pulse.messaging`, `pulse.actions`, `pulse.decorators`, `pulse.sidebar`, `pulse.ai.tools`, `pulse.palette`, `pulse.preview.viewport`, which require `PULSE_ERROR_UNAVAILABLE` / `PULSE_ERROR_ABI` graceful fallback). For the full 1.0 freeze matrix, `>= 2` minor releases & `>= 180` days deprecation policy, emergency revocation (`revokedPackages` / `revokedRevisions`), out-of-process worker migration, and `Draining` → `RestartRequired` recovery rules, see [SDK Lifecycle, Compatibility, Deprecation & Migration Policy][lifecycle-policy].

[lifecycle-policy]: extensions-sdk-lifecycle-and-support.md

## Manifest contract

The manifest accepts `apiVersion`, `id`, `name`, `resources`, `native`, `activation`, `contributes`, and `showcase`. Legacy declarative `commands`, `toolbar`, `palette`, `workflows`, `panel`, and `runtime` fields are rejected. Optional `contributes.commands` (`[{"id", "title", "kinds", "minSelection", "maxSelection", "icon?", "toolbar?", "shortcut?": {"key", "ctrl?", "shift?", "alt?"}}]`, up to 32 entries) provides zero-load static command discovery so Pulse can display package commands in menus and the command palette before loading the DLL, activating the package on first invocation; `contributes` also supports `icons` (up to 32), `fileHandlers` (up to 32), `themes` (up to 8, with optional `wallpaper` and backdrop `material`), `iconThemes` (up to 4 declarative SVG/icon packs), and `layouts` (up to 8, allowed alongside `native` as well as in pure theme/layout/icon-pack packages). Dynamic selection-gated commands and V3 pre-popup context menu hooks continue to register through `pulse.commands`. A template may omit `native` until `native-manifest` binds its DLL. Native package declarations use:

```json
"native": {
  "version": 1,
  "architecture": "windows-x64",
  "library": "plugin.dll",
  "sha256": "64 lowercase hexadecimal digits generated from the DLL"
}
```

The `native` object is closed: the four fields above are required; an optional `files` array declares 1–63 additional DLLs or resources. Each item is exactly `{ "path": "7z.dll", "sha256": "<64 lowercase hex>" }`. Paths must be flat ASCII filenames (letters, digits, dot, underscore, hyphen), start with a letter or digit, and contain at most 128 bytes. Trailing dots, Windows device names, manifest.json/package.json and case-insensitive duplicates (including the entry DLL) are rejected. Omit files for a single-DLL package; an empty array is rejected. `library` is one ASCII filename matching `[A-Za-z0-9][A-Za-z0-9._-]{0,123}\.dll`; paths, alternate streams, uppercase extensions and traversal are rejected. Windows device stems `CON`, `PRN`, `AUX`, `NUL`, `COM1`–`COM9` and `LPT1`–`LPT9` are rejected case-insensitively, including names such as `CON.extra.dll`. `sha256` is exactly 64 lowercase hexadecimal digits. JavaScript `runtime` and `runtime.invoke` have been removed and are rejected; executable packages use `native`. The DLL must be a regular non-reparse file, at most 64 MiB, with an x64 PE32+ DLL header. These structural checks do not prove that the DLL implements the ABI or that its code is trustworthy; activation additionally requires the public `PulsePluginEntryV1` ABI.

Multi-file packages support private DLL dependencies, isolated worker executables (`.exe`) and resource files. Every declared file is hash-verified at installation, enable/rollback, host discovery and again before loading; `.dll` and `.exe` files also require matching x64 PE32+ DLL/executable headers. The loader holds file and ancestor-directory handles until unload. Fully verified multi-file packages use `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32`; no process-wide search path is changed. Native code remains trusted in-process code unless the extension delegates risky decoding to a Job-Object-governed worker sidecar (as `pulse.7zip` does with `pulse_7zip_worker.exe`).

### Declared status bar items

Optional `contributes.statusItems` (`[{"id", "text", "icon?", "tooltip?"}]`, 1–2 entries, the same limit `pulse.statusbar` applies per package) declares status bar items up front. While the package is enabled but its native runtime is not loaded, the status bar shows each declared item quietly (muted tone, not clickable) with its declared text and icon, so a layout's places are taken before any DLL loads. Once the runtime loads, only the items it adds through `pulse.statusbar` are shown; it should add them with the declared ids. A layout places items by id in `ui_status_items` (`ext:<id>`; `-ext:<id>` hides one).

## Author and install

Scaffold a new project from one of the 11 packable templates (`quickstart` [default], `archive-dialog`, `directory-browser`, `directory-transfer`, `directory-workbench`, `file-columns`, `file-operations`, `inspector`, `live-data`, `reactive-panel`, `rename-panel`; e.g. `pulse_ext.py new DEST --id PACKAGE_ID --name NAME --template rename-panel`) or build an existing project using `pulse_ext.py build` / `sdk/native/include/pulse` (`PULSE_SDK_PREVIEW = 0`). Put the DLL in the desired package directory. `native-manifest` reads an ordinary manifest template, computes the DLL hash, validates the result offline (or against `--pulse` when specified), and atomically creates a new manifest beside the DLL (optional `--version` records `showcase.version`). It never loads the DLL and refuses to overwrite an existing output:

```powershell
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json new C:/packages/my-rename --id com.example.rename --name "Example Rename" --template rename-panel
cmake -S C:/packages/my-rename -B C:/packages/my-rename/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build C:/packages/my-rename/build
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json native-manifest C:/packages/my-rename/manifest.json --library C:/packages/my-rename/build/com_example_rename_lower.dll --output C:/packages/my-rename/build/manifest.json
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json install C:/packages/my-rename/build/manifest.json --allow-native --accept-capabilities
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json enable com.example.rename --allow-native
```

Use the manifest's `id` for `PACKAGE_ID`. `--json` returns structured success/error objects, including generated manifest and binary hashes. The default store is `%LOCALAPPDATA%/Pulse/extensions`; add `--store C:/absolute/local/store` to every lifecycle command for an isolated store. Installation starts a new package disabled. Enabling is a separate explicit action. None of these authoring commands launches Pulse's normal UI or immediately invokes a plugin. Normal Pulse startup discovers this store; opening an enabled native package from the command palette (or invoking one of its `contributes.commands` entries) activates its DLL. For an explicit store, `pulse_ext.py run --store STORE --profile PROFILE` uses `--extension-store` + `--test-instance`, verifies enabled binaries before launching, and records `extension-host-instance.json` so `pulse_ext.py stop-host --pid <PID> --profile PROFILE` can cooperatively close that isolated host without force-killing unrelated Pulse windows. Test instances use their isolated `PULSE_TEST_DATA_DIR/extensions` store and do not fall back to the user store.

Old archives containing declarative execution fields are rejected. Native packages use format v2 for a distributable archive containing exactly `manifest.json`, `package.json`, the entry DLL and all declared additional files. Native installation accepts either the archive or a manifest beside its DLL:

```powershell
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json pack C:/packages/rename/manifest.json --output C:/packages/rename.pulse-ext
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json verify C:/packages/rename.pulse-ext
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json install C:/packages/rename.pulse-ext --allow-native
```

The v2 `package.json` contains `format: "pulse-extension-local"`, `formatVersion: 2`, the manifest `apiVersion` and `id`, `manifestSha256` for the exact UTF-8 manifest bytes, and `native: {library, sha256, files?}` matching the native declaration. Unknown metadata or ZIP members are rejected. The manifest hash binds all native fields; every declared file must match its recorded hash. Signatures, when configured, cover the exact manifest bytes and therefore bind the declared file hashes. Existing signature policy enforcement still applies. `verify` returns `authorizationReview.nativeCode` and `nativeExecutionConsentRequired` without granting consent or loading the DLL.

Archive reads are bounded to 256 MiB + 256 KiB before ZIP parsing. A preflight bounds the directory to 2–66 members before allocating ZIP entry objects; ZIP64 and multidisk packages are rejected. The decompressed manifest, metadata and DLL limits are 64 KiB, 16 KiB and 64 MiB per file, with a 256 MiB total file budget. Only stored/deflated, unencrypted regular single-filename members are accepted. Duplicate names, directories, symlinks, traversal, alternate streams and extra files are rejected. Installation consumes the same immutable manifest and file snapshots validated from one archive read; it never extracts arbitrary ZIP paths or reopens the source archive after validation. Packing likewise hashes and packages the same captured file bytes.

## Signing and distributing a release

Sign the exact generated manifest after the DLL and dependencies are final. The detached signature binds all declared file hashes. It is distributed beside the `.pulse-ext` archive, not inserted as an extra ZIP member. Changing manifest whitespace or rebuilding a DLL requires regenerating the manifest, signature and package. This signature is separate from Windows Authenticode.

`package_signing.py` uses Windows CNG RSA-PKCS1-SHA256. Supply a 2048–4096-bit `RSAFULLPRIVATEBLOB` and matching `RSAPUBLICBLOB` exported by your signing system; PEM and certificate files are not accepted. The SDK does not provide a production key provisioning service. Keep the private key outside the SDK, plugin package and published artifacts. The publisher ID is the lowercase SHA-256 of the exact public blob. Verify that fingerprint through a trusted channel before adding it to an installation store.

From the extracted SDK root, replace the host, package, key paths and fingerprint below:

```powershell
python tools/extensions/package_signing.py sign C:/packages/rename/manifest.json --private-key C:/Signing/private.blob --output C:/packages/rename.sig.json
python tools/extensions/package_signing.py trust --store C:/PulseAuthor/signed-store --public-key C:/Signing/public.blob --fingerprint PUBLISHER_SHA256 --require-signed
python tools/extensions/pulse_ext.py --pulse C:/Pulse/pulse.exe --json verify C:/packages/rename.pulse-ext --signature C:/packages/rename.sig.json --policy C:/PulseAuthor/signed-store/signature-policy.json
python tools/extensions/pulse_ext.py --pulse C:/Pulse/pulse.exe --json install C:/packages/rename.pulse-ext --store C:/PulseAuthor/signed-store --signature C:/packages/rename.sig.json --allow-native
python tools/extensions/pulse_ext.py --pulse C:/Pulse/pulse.exe --json enable PACKAGE_ID --store C:/PulseAuthor/signed-store --allow-native
```

`verify` must report both integrity verification and a trusted signature. Trust does not activate a DLL. `--require-signed` applies to the whole chosen store; do not use a production store for this walkthrough.

### Publisher continuity & cryptographic key rotation (`rotate`)

Both the GUI store installer and CLI `install`/`rollback` enforce **publisher continuity** across revisions of an installed package ID:

1. **Signed → unsigned downgrade is rejected**: If `versions/<activeRevision>.sig.json` exists, an unsigned upgrade is rejected with `installed_publisher_mismatch`.
2. **Cross-publisher takeover is rejected by default**: If `oldPublisher != newPublisher`, CLI `install` fails with `installed_publisher_mismatch` unless a valid cryptographic rotation proof (`--rotation ROTATION.json`) or an explicit override (`--allow-publisher-change`) is provided:
   ```powershell
   python tools/extensions/package_signing.py rotate --id PACKAGE_ID --old-private-key C:/Signing/old_priv.blob --old-public-key C:/Signing/old_pub.blob --new-public-key C:/Signing/new_pub.blob --output C:/packages/rotation.json
   python tools/extensions/package_signing.py trust --store C:/PulseAuthor/signed-store --public-key C:/Signing/new_pub.blob --fingerprint NEW_PUBLISHER_SHA256 --require-signed
   python tools/extensions/pulse_ext.py --pulse C:/Pulse/pulse.exe --json install C:/packages/rename-v2.pulse-ext --store C:/PulseAuthor/signed-store --signature C:/packages/rename-v2.sig.json --rotation C:/packages/rotation.json --allow-native
   python tools/extensions/package_signing.py untrust --store C:/PulseAuthor/signed-store --fingerprint OLD_PUBLISHER_SHA256
   ```
   `rotate` signs `Pulse.Extension.Publisher.Rotation\0v1\0<id>\0<oldPublisher>\0<newPublisher>` with the old private key; the new publisher must already be trusted in `signature-policy.json`.
3. **Explicit override resets enabled state**: When `--allow-publisher-change` is supplied **without** a valid `--rotation` proof, the replacement revision is stored with `enabled: false` (never silently inheriting active execution state from the previous publisher). Removing trust does not unload an already running DLL; restart the host.

Publish the immutable `.pulse-ext`, detached signature, public key/fingerprint, license notices, source/build instructions, the SDK version and its compatibility marker (`0` for SDK 1.0.0 Release) and release notes through the author's chosen release channel. Include the tested host version and actual interaction/cleanup results. There is no SDK upload command, plugin marketplace or automatic external publication. Installation and rollback select immutable manifest revisions; changing an installed package requires a host restart. For local unsigned development use an isolated store without a required-signature policy, then perform signed-package verification before distribution.

## Upgrade, rollback, removal and garbage collection (`gc`)

Generate a new manifest for the rebuilt DLL, then call `install` again with the same package ID and `--allow-native`. Every native installation, enable and rollback requires this explicit consent, including installation of a new DLL hash. `--accept-capabilities` remains a separate acknowledgement when a manifest upgrade (or `rollback` to an older revision with broader `resources` / `contributes.commands`) expands declared capabilities; omitting it fails with `capability_confirmation_required`.

```powershell
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json install C:/packages/rename-v2/manifest.json --allow-native --accept-capabilities
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json rollback PACKAGE_ID --allow-native --accept-capabilities
python tools/extensions/pulse_ext.py --json disable PACKAGE_ID
python tools/extensions/pulse_ext.py --json uninstall PACKAGE_ID
python tools/extensions/pulse_ext.py --json gc --store C:/PulseAuthor/extensions
```

Upgrades preserve the package's enabled state (when publisher continuity holds) and retain one `previousRevision` pointer. Rollback swaps active and previous manifest revisions after validating the target signature, publisher continuity, capability delta, identity and every file hash; a missing or damaged target file leaves the registry unchanged. Restart Pulse after changing an enabled native package: a loaded DLL is not hot-replaced. Deactivation/shutdown must cancel and join plugin workers and remove callbacks before unloading, as required by the native ABI.

Disable and uninstall do not require an intact DLL, so a damaged package can be removed from activation. Disabled missing or corrupt packages do not block management of other packages. Uninstall removes the registry entry while keeping immutable files untouched until explicit garbage collection.

`pulse_ext.py gc [--store STORE]` acquires `.registry.lock`, computes the live reachability set from every registered package's `activeRevision` and `previousRevision`, and deletes unreferenced files/directories under `versions/`, `binaries/`, and `packages/`. Any DLL or sidecar currently mapped/locked by a running Pulse instance is safely skipped and reported in `gc.skipped`; `registry.json` and `signature-policy.json` are always preserved.

CLI enable/disable changes persistent registry state and takes effect on the next startup. Palette enable/disable changes the current process only; it does not persist to the registry. Each `(owner window, package)` has a separate native session. Two active packages in one window can be opened, closed and disabled independently. Loaded modules retain their startup revision until restart, including after an external upgrade or rollback.

If automatic default-store discovery fails, Pulse starts with no packages from that transaction and keeps its core UI available. It records `extension-startup-status.json` beside the `extensions` directory, with `status` (`disabled` or `loaded`), `error`, `packageCount` and `timestampFileTime`. Repairing the store and restarting clears the old error on successful loading. An explicitly supplied invalid `--extension-store` remains a strict startup error (exit 2). The diagnostic file is a startup result, not a live list of DLL activation states.

## Store layout and transaction

The existing `formatVersion: 1` registry remains unchanged. A package points to the SHA-256 of the exact stored manifest bytes:

```text
extensions/
  registry.json
  signature-policy.json                (optional)
  .registry.lock
  versions/<manifest-sha256>.json
  versions/<manifest-sha256>.sig.json  (optional)
  versions/<manifest-sha256>.rotation.json (optional)
  binaries/<binary-sha256>.dll       (single DLL)
  packages/<manifest-sha256>/<name> (multi-file package)
```

Multi-file installation writes and flushes every file into a new staging directory, verifies the whole set, then publishes the complete revision directory before committing the registry. Upgrade and rollback select an entire immutable package revision, including licenses and resources.

Mutation takes the existing exclusive store lock. Installation reads and verifies a bounded DLL snapshot from the manifest directory, flushes a temporary binary, then atomically publishes it under its content hash without replacing an existing file. It publishes the immutable manifest before atomically replacing the registry. A failed registry commit leaves the previous active revision intact; unreferenced immutable files may remain. Existing incorrect content at a hash path is rejected, never overwritten. A concurrent mutation reports `store_busy`; retry after the other operation finishes.

## AI authoring prompt

```text
Create a Pulse native package using only the public SDK headers and published interfaces.
Target Windows x64 and export PulsePluginEntryV1. Declare every private DLL and resource with repeated native-manifest --file arguments.
Use flat filenames and include dependencies and required licenses in the same package.
Use only native executable packages; no JavaScript runtime field. Generate native.library and
native.sha256 with pulse_ext.py native-manifest, then validate against the target host.
Return the DLL path, manifest path, binary hash and explicit install/enable commands.
Do not run those lifecycle commands without the user's explicit native-code consent.
Discovery, validation and a successful build are not execution or UI verification.
```

## Directed verification

`python -m unittest discover -s tools/extensions -p test_native_package_store.py` exercises store and CLI behavior in temporary directories using synthetic PE headers and a mocked manifest validator. `test_native_archive.py` additionally verifies v2 pack/verify/install roundtrips, archive replacement after validation, DLL replacement during packing, metadata/hash binding, consent, rollback and malformed ZIP rejection. These tests do not load a real DLL or assert native UI/lifecycle correctness; those require separate tests against a built host and plugin.

## Archive reference sample

The source-only `sdk/native/samples/archive` loads the real 7-Zip engine and registers extract/add-to-archive command entries using the selected file types. The extraction commands use host-owned same-volume staging and commit (P1.5 real-host acceptance passed), `verify-archive` performs real extraction to a private temporary directory with progress and cleanup (P1.4 passed), and `archive_writer.cpp` provides a local-path 7z/ZIP archive writer reference (P1.10 accepted). For full encrypted archives, split volumes, tar variants, checksums, and `pulse.dialogs` password/compression modals, see the separate official `extensions/7zip/` candidate below. Supply an x64 7-Zip distribution with `7z.dll`, `License.txt` and `NOTICE.txt`; SDK bundles do not redistribute that binary. Build with `cmake -S sdk/native/samples/archive -B archive-build -G Ninja -DPULSE_7ZIP_DIR=C:/7zip`, then `cmake --build archive-build` in an x64 MSVC environment. Generate its manifest beside the DLL:

```powershell
python tools/extensions/pulse_ext.py --pulse build/pulse.exe --json native-manifest sdk/native/samples/archive/manifest.json --library archive-build/pulse_archive.dll --file archive-build/7z.dll --file archive-build/License.txt --file archive-build/NOTICE.txt --output archive-build/manifest.json
```

`--file` is repeatable and never copies or changes author files. MCP `native_package_stage` accepts a `files` array of workspace paths and copies them into its new staging directory before generating the manifest. `test_native_multifile.py` covers transaction, exact archive members, hashes and budgets; `test_native_multifile_ui.py --pulse HOST --sample-build ARCHIVE_BUILD --output NEW_DIRECTORY` exercises the real sample through install, upgrade, rollback and application capture.

### Preview provider source packaging

The source SDK includes `pulse/preview.h` and the archive sample's `archive_reader.h`, `archive_reader.cpp`, and `archive_reader_test.cpp`, alongside its CMake file. `-DPULSE_ARCHIVE_READER_TEST=ON` enables the standalone reader test; supply real archive fixtures as required by that test. The 7-Zip DLL and license notices remain explicit external inputs and are included in the generated package file/hash inventory, not redistributed in the source SDK.

`pulse.preview` is available in SDK 1.0.0 Release. Registration/unregistration runs on the owner UI thread; provider callbacks run on host workers (at most two per instance), poll cancellation, and synchronously publish borrowed archive, premultiplied-BGRA bitmap, or UI-model data before returning. The host retains the DLL until callbacks finish. Do not retain a request or call UI APIs on those workers. `PULSE_PREVIEW_UI_MODEL` borrows `PulseUiModelTree` through `model`, which the host converts and copies on the worker via the same `ConvertUiModel` path as `pulse.ui.model`. Quick Preview and Details render existing docked controls with local state/actions under the standard `pulse.ui.model` budgets (384 nodes, depth 12, 128 states, 4096-byte strings, 256 KiB UTF-8 total). The primary preview-specific restriction is that native command callbacks are unavailable (`command_count > 0` returns `PULSE_ERROR_UNAVAILABLE`); data sources, context bindings and data-operation actions remain unsupported. The P1.3 host acceptance covers both preview surfaces, light/dark rendering, rapid selection, local model actions and bitmap replacement. See the implementation roadmap for evidence. The verify-archive source now extracts to a private temporary directory and cleans it; P1.4 installed-package host acceptance has passed, and publishing output through staged commit passed P1.5 acceptance.

Provider unregistration is two-phase: `unregister_provider` immediately retires the provider and cancels its work, preventing new requests. It returns `PULSE_ERROR_STATE` while callbacks drain. Keep userdata alive and retry on the UI thread until `PULSE_OK`, or retain it through `destroy`; STATE is not permission to free callback state.

### Task source packaging (P1.4 host acceptance passed)

The source SDK includes `pulse/tasks.h` and the archive sample's `archive_tasks.h` / `archive_tasks.cpp`. Task descriptors carry copied title/type (1–128 UTF-8 bytes), a worker callback and optional UI cancellation callback. The host runs at most two workers with 16 retained tasks; terminal records can be released or evicted at capacity. Progress carries percent (0–100 or UINT32_MAX indeterminate), completed/total items and bytes, current_item (32768 UTF-8 bytes) and error (4096 bytes), copied during report.

The worker explicitly returns Completed/Partial/Failed/Cancelled. Cancellation is cooperative, never a rollback guarantee; reporting stays valid during cancellation cleanup until work returns, and a cleanup failure remains Failed. Keep userdata until terminal get/release or destroy. The verify-archive source performs real extraction into a private process/task temporary directory and cleans it on completion, cancellation or failure; cleanup failure remains Failed with diagnostic text. It does not publish output files. P1.4 installed-package host acceptance used a real 2 GiB extraction and covered success, failure, cancellation at 18 percent, disable cleanup, and the existing operation window/progress pill. Progress counts successful WriteFile bytes, including cancellation cleanup diagnostics. P1.5 staged extraction is implemented through the public interface and real-host acceptance has passed; compression remains a labelled demonstration. P1.5 installed, upgraded and rolled-back packages each passed the staged publication flow.

### Staged extraction lifecycle (P1.5 accepted)

The archive sample queries public `pulse.staging` during entry. `extract-here` selects the archive parent lexically; `extract-to` uses the host directory chooser on the owner UI thread and copies its callback-borrowed UTF-8 result. Cancelling that chooser starts no task. Extraction commands register only `.7z` and `.rar`, matching the reader.

The task worker requests a stage asynchronously, retains its Job userdata through the creation callback even after cancellation, and writes only into the host-created directory. After the reader closes its output handles it submits commit and polls every 10ms. The host owns final confirmation, ordinary conflict handling, file operations and undo. The sample preserves Completed/Partial/Failed/Cancelled and cancellation waits for commit termination before release. Extraction occupies 0–90 percent; publication remains at 90 until actual successful commit.

`release` accepts asynchronous cleanup; it is not proof that the directory has already disappeared. Host shutdown drains writers and cleanup before unloading. Cancellation does not roll back already published files. The verification command retains its private-temporary-directory behavior. P1.5 real-host evidence covers chooser/confirmation cancellation, publication, Replace conflict, Locate, undo/redo and staging cleanup across installation, upgrade and rollback. Writer shutdown and cleanup ordering are covered separately by staging lifecycle tests.

Publication currently supports local absolute paths, including long paths; UNC and network destinations are unsupported. The host publishes via same-volume Move and retains the old destination before Replace. Generated-output undo/redo is session-only and is not serialized. If a redo destination is occupied, restoration fails conservatively without consuming its recovery item; retry after resolving the collision instead of silently choosing another filename while retaining the old history path.

Stage cleanup and old-version retention are separate. Normal stage release does not delete `.pulse-generated-original-*` backups holding the user's pre-Replace content. These backups may remain beside the target after history eviction or application exit for manual recovery. Automatic backup garbage collection and crash-restored undo history are not promised. A retained old-version backup does not itself indicate failed stage cleanup.

Only `choose_destination` is UI-thread-only and calls back synchronously; `get` invokes its borrowed-snapshot callback synchronously on its calling thread. Other staging calls may originate on workers, and create/commit/release filesystem work runs on host workers. All callback views must be copied before return. P1.5 real-host acceptance has passed.

P1.5 evidence: 40 staging tests and 28 generated-output history tests passed. See `build-extensions/p15-staging-host-final/profile` for the three host reports and application-rendered confirmation/conflict screenshots. Generated redo records the exact recycled generation rather than resolving an ambiguous original path; an unresolved receipt blocks repeat deletion of a subsequently recreated file.

### Embedded settings page (P1.6 accepted)

The SDK includes `pulse/settings_pages.h` and archive_settings.h/.cpp. `pulse.settings.pages` V1 creates at most one existing UI-model page per package session under host extension settings; V2 (`PulseSettingsPagesV2`) extends this to up to 6 tabs (`create_tab`), header status pills (`set_status`), and live read-only side previews (`set_side_preview`). All calls/callbacks run on the owner UI thread; create copies title/model synchronously. `query` returns dedicated `pulse.ui.model`, `pulse.ui.events`, and `pulse.ui.data` tables for the page's panel ID, independent of the main engine panel; `pulse.ui.mount` is unavailable. remove/stop invalidates IDs/subscriptions; retain callback userdata through callback return and copy borrowed values. Contexts remain valid through session destroy.

The sample loads package resources on entry and atomically saves one versioned `archive.preferences` value through existing settings_get/settings_set (1024 UTF-8 byte maximum). It announces Saved only on completion. Version conflicts reload the latest version while retaining the draft and require explicit Save retry. Destruction cancels pending resource callbacks; committed settings are not rolled back.

Preferences cover extraction destination (empty means archive parent), native Browse, and future 7z/zip compression format and Store/Fast/Normal/Maximum level. extract-to initializes its chooser from the saved destination; extract-here is unchanged. Compression is still unimplemented. P1.6 real-host layout, persistence/restart, conflict and lifecycle acceptance has passed.

```text
Build an embedded page using only settings_pages.h and the existing UI-model controls.
Use dedicated query contexts and keep the engine panel independent.
Persist with resource version CAS; copy callback values, retain userdata, and cancel pending requests on teardown.
Show loading/error/retry states; never report Saved before completion or overwrite a version conflict automatically.
Mark compression choices as future preferences and verify restart persistence and host UI separately from compilation.
```

P1.6 acceptance: 23 settings-page adapter checks and the public-header ABI layout check passed. `build-extensions/p16-settings-host-verified` records installed/upgraded/rolled-back host runs, including persistence across processes, real Save, optimistic-version conflict/retry, draft retention, focus, invalid paths, stop/reload, and narrow scrolling to Save. Application-rendered screenshots cover the entry, light page, dark narrow page and scrolled actions. The archive manifest discloses `settings.own`; compression preferences remain future-only.


## P1.7 C++20 开发便利层（2026-11-08）

包含 `pulse/client.hpp` 即可使用拥有数据的 `ModelNode`、`ModelRow`、`ModelColumn`、`ModelTree`，由构建器填写 present 和数组视图。控件仍是 Pulse 原生模型，宿主保留属性、可访问性标签及状态绑定验证。输入框、下拉框必须提供 text 标签；布局中另有文字标签不能替代它。

```cpp
using namespace pulse::sdk;
using N = PulseUiModelNode;
auto tree = ModelTree(ModelNode(PULSE_UI_MODEL_STACK, "root").Children({
    ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "query")
        .String(&N::text, "Search").String(&N::state, "query")}))
    .State("query", "");
// model 为 Host::Query 得到的 PulseUiModelV1。
uint64_t panel = 0;
auto status = model.create(model.context, View("Example"), &tree.Build(), &panel);
```

构建器拥有字符串及子节点；Build 返回借用视图，只可在所属对象下次修改、Build、移动或销毁之前使用，宿主 create/update 同步复制。复制或移动后重新 Build，禁止缓存旧指针。显式空字符串、false、0、空数组与未设置属性不同。

`Subscription` 管理 UI 订阅，`CommandRegistration::Register` 接受命令描述符与 lambda，移动句柄转移注销责任；回调可自行 Reset，异常不会跨 C ABI。`DispatchQueue` 支持工作线程投递 UI lambda；Close 不负责 join，销毁前必须结束生产线程。

`TaskGroup::Start(title, type, work, on_cancel, &id)` 把 lambda 交给宿主工作线程，out 必须非空；UI 线程调用 Collect 回收已成功 release 的终态任务。CancelAll 只请求取消，不等待完成。未知任务 ID、释放失败仍保留捕获对象；必须等 Collect 清空，或宿主排空工作线程和取消回调后的插件 destroy 才销毁 TaskGroup，禁止回调内销毁组。所有 STL 对象和捕获分配留在 DLL，C ABI 未改变。

压缩包样例的设置树、引擎状态树、UI 订阅、命令和后台任务已迁移；目录工作台的模型与订阅也已迁移。定向 wrapper_test 共 28 项通过。真实宿主证据：`build-extensions/p17-settings-host-final`（安装/升级/回退与设置持久化）、`build-extensions/p17-archive-host`（真实 2 GiB 解压取消、停用排空、发布/冲突/撤销重做）、`build-extensions/p17-workbench-host`（18 项，通过应用内截图核对）。

SDK 1.0.0 Release 使用标记 0。旧压缩下载包已移除。`sdk/native/samples/archive` 包含本地 7z/ZIP 创建参考（P1.10），而加密归档、分卷、tar 变体与模态对话框交互位于下述独立官方 `extensions/7zip` 扩展，不应将两者混淆。本阶段没有引入 JavaScript 运行时。

## Host-drawn dialogs and official 7-Zip candidate (2026-11-09)

`pulse.dialogs` V1 (`pulse/dialogs.h`) provides a host-owned modal form with title, optional message, optional copied UI-model tree and one to three footer buttons. Calls and callbacks are UI-thread-only. `show` returns immediately; the owner is disabled until closure. One dialog per package session is allowed. Width is DIP (default 480, clamped 360–720); height is the form area, not the entire window (default 240 with a model, capped at 640). Set an appropriate form height for labels, input controls, gaps and tree padding; a password form with a label and input uses 96 DIP in the official candidate.

V2 adds `subscribe_command`/`unsubscribe_command` (form buttons that run code without closing the dialog), `update_model` and `get_state`. Optional request fields after `model`, read only when `size` covers them, set the presentation used by the 7-Zip extension: `heading` (a large line above the message; `title` then only names the window), `icon` (`PULSE_DIALOG_ICON_*`), a subject card (`subject_kind` file/folder/archive, `subject`, `subject_detail`) and a `footnote` with `footnote_icon` left of the buttons. The packable template `examples/native/archive-dialog` shows all of them together with derived form states and a folder picker bound to a form button.

`default_button` handles Enter unless the input is composing or Ctrl/Shift is held; `cancel_button` handles Esc and the close button. `PULSE_DIALOG_NO_BUTTON` closes with STATE and an empty button id. The optional state callback reports edits; `set_states` can update the form. `closed` reports all declared state values once on normal completion. Borrowed strings/states must be copied during callbacks; keep callback userdata alive until closure or session stop. Session stop destroys the dialog without calling `closed`, so a worker waiting for an answer must also poll task cancellation. In V1, UI-model commands are unavailable inside this form (use states and footer buttons); V2 enables declared model commands via `subscribe_command`. Text inputs with kind `password` mask their text. Owner-disabled modal prompts defer automatic operation-progress popups so progress does not obscure the prompt.

The separate source at `extensions/7zip/` uses only public native SDK interfaces for commands, previews, tasks, settings, dialogs and staged publication. Its real engine is official 7-Zip 26.00 `7z.dll`; no NanaZip-exclusive codecs are promised. It supports smart/same-folder/chosen-destination extraction, archive testing, real archive creation (7z/zip/tar and compressed tar variants), encrypted archives, split volumes and CRC32/SHA-1/SHA-256, whereas `sdk/native/samples/archive` remains a compact SDK reference sample. New DLLs require regenerating the native manifest, repacking and resigning; a catalog signature never replaces verification of the downloaded package and its detached signature. Current candidate and verification limits are recorded in `docs/extension-store-7zip-handoff.md`; no public release is implied.

Staging currently limits a commit to 4,096 top-level entries, 2,000,000 total entries and 1 GiB of accumulated UTF-8 path bytes (not file-content bytes). It rejects reparse or inaccessible entries. This enlarged counting budget does not promise bounded extraction size or free space, and million-entry publication performance has not been established. Normal release is asynchronous cleanup, not proof that the stage has already disappeared; cancellation never undoes already published output.

GUI checks use `--test-instance` and isolated fixtures. In the current test environment, an independent native `CreateDirectoryW` probe is denied access to the default Windows temporary directory even outside Pulse; the cause has not been repaired. `PULSE_7ZIP_TEMP` names an explicit writable scratch directory for engine tests and nested archives. This override is diagnostic/test configuration, not evidence that the default-directory case passed. Never rewrite user directory permissions or substitute a silent success for this failure.

## In-app installer and store integration (verification in progress)

`store/package_archive.h` verifies an immutable memory snapshot before disk publication. `VerifyCatalogPackage` requires associated extension/release/publisher metadata from a previously verified catalog; ZIP metadata does not establish trust. It checks both downloaded assets' exact lengths and SHA-256, raw manifest digest, package id and resources, publisher identity/key and detached manifest signature. A bounded ZIP inventory precedes system `archiveint.dll` decoding: 2–66 flat regular members, no ZIP64/multi-disk/encryption/links/duplicate case-folded names, only stored or DEFLATE, 16 KiB central directory, 64 MiB per payload and 256 MiB total payload. Package metadata and the complete member set must match the manifest. Actual streamed size and CRC are checked. DLLs use the same structural x64 PE validator as startup. This is not execution or malware certification. Win8.1 without the system reader fails explicitly rather than invoking Python or a package-supplied extractor.

`store/install_transaction.h` supplies worker-only `ReviewInstall` and `CommitInstall`. The root must already exist on a local drive. Ancestors are pinned from volume root down, reparse paths are rejected and the shared `.registry.lock` byte-range protocol excludes cooperating Python/host writers. A hardlinked lock is rejected before any initialization write. Review binds the store root, candidate digest and publisher identity as well as the active revision, enabled state, newly requested resources and native execution; commit re-reads these under lock and rejects stale review. Byte-identical manifests signed by different trusted publishers cannot reuse one authorization. Explicit installation, additional-resource and native-code consent are separate; a new package defaults disabled. Upgrades retain enabled state and the previous revision. The current core does not provide enable/uninstall/rollback UI actions.

Publisher trust must already be explicitly configured in `signature-policy.json`; the installer rechecks both the candidate and installed manifest against it, refuses a publisher takeover of an installed id, and never silently inserts a publisher or loosens policy. `store/publisher_trust.h` provides a separate explicit provisioning action: `ReviewPublisherTrust` never creates a missing root or grants trust; `CommitPublisherTrust` requires approval bound to the same normalized root, immutable package, publisher, previous policy digest and store-existence state. It may then create the root and atomically add one publisher, preserving all existing pins/settings. Freshly created stores require signatures; an existing development store without a policy retains its previous implicit unsigned mode. Malformed/full policy is not reset. A stale review requires fresh consent. Publisher trust neither installs/enables the package nor supplies native execution consent. Loading a signed catalog alone is not publisher authorization. The host store UI now supplies separate publisher and installation forms; their positive network-backed GUI flow remains to be verified.

All cooperating policy writers, including the Python trust/untrust commands, use `.registry.lock`. The last byte comparison before atomic replacement detects intervening policy changes, but is not a compare-and-swap against a non-cooperating local process changing policy in the final read/rename gap. This does not establish protection from arbitrary same-user edits to the store. Store paths reject volume roots, reparse ancestors, relative/dot traversal and Win32 trailing-dot/space aliases before provisioning.

Payload files and exact manifest/signature bytes use flushed exclusive temporary files. Multi-file payloads are published as a complete revision directory. Existing immutable files are checked, not overwritten/repaired; unexpected members are rejected. Verified files and policy stay write/delete-locked through registry commit. Open descendant handles can temporarily prevent a Windows directory rename; payload publication uses a cancellation-aware, bounded retry (at most 900 ms waiting), not permission repair. Permanent failure leaves the registry unchanged. Registry replacement is the commit point; cancellation before it does not activate a package. Already published, verified immutable revisions may remain for retry/rollback, and externally locked temporary files can prevent best-effort cleanup; use `pulse_ext.py gc [--store STORE]` to reclaim unreferenced revisions, binaries and multi-file directories under `.registry.lock` (crash/power-loss journal recovery is not automatic). Successful changes return `restart_required` instead of hot-loading native code.

`store/package_download.h` adds worker-only `FetchCatalogPackage`: select extension/version/publisher from one verified catalog, capture the download source once, independently retry each fixed-size/hash asset using the existing GitHub release mirrors, reset partial buffers, reject sticky overflow and stop fallback on cancellation. After both complete it invokes the archive verifier; failure preserves the previous output. This API authenticates downloaded bytes, not user authorization, and writes nothing to the store.

`store/catalog_service.h` moves catalog fetches onto one serial worker. `Refresh` publishes a new Loading generation immediately, cancels the previous operation and coalesces pending refreshes. Late results/exceptions cannot overwrite a newer Refresh/Cancel/Stop. Online/Offline/Failed/Cancelled snapshots share immutable results; `GetSnapshot` does no filesystem/network I/O. `Stop` signals cancellation without joining; the destructor joins and must be used off the live UI thread (network cancellation can still wait for existing WinHTTP timeouts). There are no raw window-owner callbacks. Share one app-level service for a shared cache path: serialization within one instance is not a cross-instance or cross-process cache lock. The host now lazily shares one service through AppCore. It signals Stop at last-window teardown and joins only during AppCore destruction after live windows are gone. The cache is a sibling of the selected store, not a reason to initialize the installation root; cache-parent creation is not yet provisioned if that parent is absent.

`store/install_service.h` now coordinates the installation flow on one worker: retain the selected verified catalog snapshot; reject incompatible minimum host versions/SDK preview before downloading; download and verify; await separate publisher trust if necessary; obtain a fresh install review; await explicit install/resources/native consent; commit. Commands bind generation and phase, display reviews are immutable copies distinct from worker authority, and stale commands/results cannot affect a new package. A successful commit ORs pending-restart into session state even when its generation was cancelled/stopped meanwhile; later idempotent results never clear it. Trust already committed before cancellation is not automatically revoked. Stop signals, while destruction joins off the active UI thread.

`extension_store_ui` shares those services through AppCore. It honors the immutable startup store root (including `--extension-store`); with no loaded manifest/store it can use the default local store, but preference-isolated runs do not silently fall back there. Preference isolation is not a filesystem sandbox: an explicitly supplied store remains the write target, with its path shown in the consent form. Tests must supply their own fixture store. Missing/malformed roots are not repaired automatically. The settings page supplies Browse/Manage tabs, real signed-catalog rows only, loading/error/offline states, compatibility gating, and the original pack/AI/native/source controls on Manage. Failed/loading requests must not masquerade as a successfully loaded empty catalog.

Publisher and installation modals have no default approval button; native/resources/new-package-enable checkboxes start unchecked. Missing mandatory checks leave the service awaiting review and show a validation message rather than sending partial consent. Every response, including cancellation, checks captured generation/phase. Closing the initiating window destroys its form and cancels its active request using both AppState identity and HWND; the service cannot remain stuck waiting for an owner that no longer exists. A late already-committed installation can still require restart. Positive signed-catalog install GUI, broader mockup parity, and remaining visual/7-Zip checks are not yet fully verified. Do not describe successful unit tests or a production build as end-to-end in-app installation or public release.
