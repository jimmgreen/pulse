# Pulse dialog takeover acceptance

## Bounded smoke test for supported legacy dialogs

Use a Core DLL built for the same architecture as the test executable. Run the
fixture from a new disposable directory on a Windows test machine; the fixture
uses a private desktop and does not modify the user's dialog registrations in
`--supported-case` mode. A fresh process for each case avoids coupling the result
to a preceding dialog. The outer timeout stops only the fixture it starts.

```powershell
cmake --build build --target pulse_dialog_core_legacy_route_test
$exe = (Resolve-Path build\pulse_dialog_core_legacy_route_test.exe).Path
$core = (Resolve-Path build\PulseDialogCore64.dll).Path
$temp = Join-Path ([IO.Path]::GetTempPath()) ('pulse-dialog-smoke-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $temp | Out-Null
foreach ($case in 'open-w','open-a','save-w','save-a','folder','cancel','native-invalid','native-folder-callback') {
    $out = Join-Path $temp "$case.txt"
    $test = Start-Process -FilePath $exe -ArgumentList ('"{0}" --supported-case {1}' -f $core,$case) `
        -WorkingDirectory $temp -RedirectStandardOutput $out -WindowStyle Hidden -PassThru
    if (-not $test.WaitForExit(20000)) {
        try { $test.Kill() } catch [InvalidOperationException] {}
        throw "Dialog case '$case' timed out; do not count it as a pass."
    }
    Get-Content -LiteralPath $out
    if ($test.ExitCode -ne 0) { throw "Dialog case '$case' failed: $($test.ExitCode)" }
}
```

The supported cases exercise the real `GetOpenFileNameA/W`, `GetSaveFileNameA/W`
and `SHBrowseForFolderW` APIs through the supplied Core. A test-owned host
simulates the user response: acceptance must return the expected fixture path
without a native dialog; cancellation must not retry natively. Malformed Open
input and an unsupported customized folder request check native compatibility
separately, not successful takeover. Passing verifies routing and returned
results, not the rendered Pulse UI.

Run the same fixture and dataset on both the baseline and candidate DLL. Separate
release checks still need supported modern COM `IFileOpenDialog` and
`IFileSaveDialog` positive acceptance with real Pulse UI, multiple selections
(`GetResults` and exact order), save type/default extension, cancellation (no stale
result), no startup loading side effects, and native fallback for unsupported
requests. The full-mode live disable case is not covered by this smoke test.

## Real picker integration probes

`pulse_file_dialog_family_host_test.exe <absolute-pulse.exe>` tests actual Open
and folder chooser interactions; add `--save` for Save accept and cancel. The
Save acceptance must supply `owned-save.txt` without creating the file. This
fixture uses a native COM mirror, a separate Pulse process, and a private desktop,
and rejects any fallback to the native chooser. A visible picker HWND proves
window availability, not a composed frame.

`pulse_picker_remote_v2_test.exe <absolute-pulse.exe> ready-close --private-only`
exercises V2 remote `READY` and `UI_SHOWN` signals. `save-accept` types into the
real picker, checks the exact accepted path, and verifies that only the caller
creates the disposable output. `save-cancel` checks there is no result or file.
Specify `--private-only` on a workstation without explicit permission for visible
UI. A never-active private desktop can fail before READY because DWM does not
compose it; report that as a limitation, not as accepted UI. Use `--interactive`
only on an explicitly authorized or dedicated input desktop. Disable the warm-host
connection with `PULSE_DISABLE_WARM_REMOTE=1` and use disposable test data, so a
test does not reuse an unrelated Pulse host. Neither fixture should be run against
a real clipboard: inactive private desktops still share the clipboard with other
desktops in their window station. Use a dedicated test station/VM, or a build
whose test-only clipboard adapter was explicitly enabled. Do not clear or swap
the real clipboard to make a test pass.
