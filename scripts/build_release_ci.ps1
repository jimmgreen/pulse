#requires -Version 7.2
param(
    [ValidateSet('windows', 'win81')][string]$Channel = 'windows',
    [string]$BuildDir = 'build-ci',
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
& python (Join-Path $repo 'scripts/test_release_packs.py')
if ($LASTEXITCODE -ne 0) { throw 'Release pack catalog validation failed before compilation' }
& python (Join-Path $repo 'tools/extensions/check_docs_and_contracts.py')
if ($LASTEXITCODE -ne 0) { throw 'Extension SDK docs and contracts validation failed before compilation' }
$build = [IO.Path]::GetFullPath((Join-Path $repo $BuildDir))
if (-not $build.StartsWith($repo + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'BuildDir must be inside the repository'
}
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$toolsetEnvironment = ''
$compilerArguments = ''
if (-not $vs) {
    # A local extracted v143 toolset can share the installed Windows SDK.
    $toolset = Join-Path $repo 'tools/win81-toolchain/VC/Tools/MSVC/14.44.35207'
    if (-not (Test-Path "$toolset/bin/Hostx64/x64/cl.exe")) { throw 'Visual Studio 2022 C++ tools are required' }
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'An installed Windows SDK developer environment is required' }
    $toolsetEnvironment = @"
set "PATH=$toolset\bin\Hostx64\x64;%PATH%"
set "INCLUDE=$toolset\include;%WindowsSdkDir%Include\%WindowsSDKVersion%ucrt;%WindowsSdkDir%Include\%WindowsSDKVersion%shared;%WindowsSdkDir%Include\%WindowsSDKVersion%um;%WindowsSdkDir%Include\%WindowsSDKVersion%winrt"
set "LIB=$toolset\lib\x64;%WindowsSdkDir%Lib\%WindowsSDKVersion%ucrt\x64;%WindowsSdkDir%Lib\%WindowsSDKVersion%um\x64"
"@
    $compilerArguments = "-DCMAKE_C_COMPILER=`"$toolset/bin/Hostx64/x64/cl.exe`" -DCMAKE_CXX_COMPILER=`"$toolset/bin/Hostx64/x64/cl.exe`" -DCMAKE_LINKER=`"$toolset/bin/Hostx64/x64/link.exe`""
}
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
# The release tag pins the complete SDK; CI verifies it before configuring CMake.
$sdkRoot = & (Join-Path $PSScriptRoot 'verify_lumatext_sdk.ps1')
$candidate = if ($Channel -eq 'win81') { 'ON' } else { 'OFF' }
$manifest = if ($Channel -eq 'win81') { 'update-manifest-win81.json' } else { 'update-manifest.json' }
$publicKey = (Get-Content (Join-Path $repo 'cmake/update-public-key.txt') -Raw).Trim()
New-Item -ItemType Directory -Path $build -Force | Out-Null
# Release verification is scoped to the changes being shipped. pulse already
# depends on all three packaged hosts; standalone tests need explicit targets.
$testNames = @('pulse_rename_ops_test', 'pulse_child_edit_test', 'pulse_localization_test',
    'pulse_update_test', 'pulse_update_installer_test', 'pulse_update_session_test', 'pulse_app_controllers_test',
    'pulse_change_tracking_polling_test', 'pulse_change_tracking_test', 'pulse_index_delta_replay_test',
    'pulse_runtime_log_test', 'pulse_diagnostics_export_test', 'pulse_shell_command_test', 'pulse_reparse_entry_test',
    'pulse_link_destination_test', 'pulse_link_pill_test', 'pulse_shell_icons_test', 'pulse_network_locations_test',
    'pulse_archive_integrity_test', 'pulse_document_completeness_test', 'pulse_preview_command_test',
    'pulse_image_preview_integrity_test', 'pulse_udf_listing_test', 'pulse_preview_integrity_test',
    'pulse_change_tracking_memory_test', 'pulse_change_feed_memory_test', 'pulse_usn_packet_queue_test',
    'pulse_content_progress_ui_test', 'pulse_operation_presentation_test', 'pulse_column_strip_test', 'pulse_entry_sort_key_test',
    'pulse_file_lock_test', 'pulse_dialogs_test', 'pulse_content_pack_test', 'pulse_git_pack_test',
    # AI & Dialog enhancement packs: catalog/install, JSON, broker, tools, MCP over real pipes.
    'pulse_ai_pack_test', 'pulse_dialog_pack_test', 'pulse_ai_json_test', 'pulse_ai_broker_test', 'pulse_ai_tools_test', 'pulse_ai_mcp_test')
$testTargets = (@('pulse', 'pulse_index_engine_test', 'pulse_index_host_stress',
    'pulse_preview_test', 'pulse_preview_handler_probe', 'pulse_playback_controls_test', 'pulse_ops_test',
    'pulse_content_paging_test') + $testNames) -join ' '
$testConfiguration = '-DPULSE_WITH_SELFTEST=ON -DPULSE_BUILD_PROGRESS_UI_TESTS=ON'
if ($SkipTests) {
    Write-Output 'Quick release: reuse local test results; build production only and retain all payload/pack/compatibility checks.'
    $testTargets = 'pulse'
    $testConfiguration = '-DPULSE_WITH_SELFTEST=OFF -DPULSE_WITH_TEST_HOOKS=OFF -DPULSE_BUILD_PROGRESS_UI_TESTS=OFF'
}
$batch = Join-Path $build 'compile-release.bat'
@"
@echo off
call "$vcvars"
if errorlevel 1 exit /b 1
chcp 65001 >nul
set "VSLANG=1033"
$toolsetEnvironment
cmake -S "$repo" -B "$build" -G Ninja $compilerArguments -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DPULSE_WIN81_CANDIDATE=$candidate $testConfiguration -DPULSE_WITH_LUMATEXT=ON -DLUMATEXT_SOURCE_DIR= -DCMAKE_PREFIX_PATH="$sdkRoot" -DPULSE_UPDATE_MANIFEST_URL="https://github.com/jimmgreen/pulse/releases/latest/download/$manifest" -DPULSE_UPDATE_PUBLIC_KEY_HEX=$publicKey
if errorlevel 1 exit /b 1
cmake --build "$build" --parallel 4 --target $testTargets
exit /b %errorlevel%
"@ | Set-Content -LiteralPath $batch -Encoding ascii
& $batch
if ($LASTEXITCODE -ne 0) { throw 'Release compilation failed' }
if (-not $SkipTests) {
    $releaseTestFailures = [System.Collections.Generic.List[string]]::new()
    function Record-ReleaseTestFailure([string]$message) {
        $releaseTestFailures.Add($message)
        Write-Output "[FAIL] $message"
    }
    foreach ($testName in $testNames) {
        & (Join-Path $build "$testName.exe")
        if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure "$testName failed" }
    }
    & (Join-Path $build 'pulse_content_paging_test.exe') --task-stream
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Mixed content stream ordering and stable selection regression failed' }
    & (Join-Path $build 'pulse_ops_test.exe') --update-shutdown
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Update shutdown and automatic wait regression failed' }
    & (Join-Path $build 'pulse_ops_test.exe') --delete-progress-only
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Delete progress rate and remaining-time regression failed' }
    & (Join-Path $build 'pulse_playback_controls_test.exe') --timeline-only
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Playback timeline regression failed' }
    & (Join-Path $build 'pulse_preview_test.exe') --vector-only
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Vector preview regression failed' }
    & (Join-Path $build 'pulse_preview_handler_probe.exe') --cooldown-test
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Preview provider cooldown regression failed' }
    foreach ($mode in @('--startup-stop', '--shell-roundtrip')) {
        & (Join-Path $build 'pulse_rename_ops_test.exe') $mode
        if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure "Rename lifecycle check $mode failed" }
    }
    $env:PULSE_SELFTEST_NO_SCREENSHOTS = '1'
    foreach ($mode in @('--parent-cycle-only', '--quiet-maintenance-only', '--name-pool-only',
        '--maintenance-only', '--usn-only', '--feed-only', '--folder-sizes-only', '--hierarchy-only', '--visibility-cache-only')) {
        & (Join-Path $build 'pulse_index_engine_test.exe') $mode
        if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure "Index regression $mode failed" }
    }
    & (Join-Path $build 'pulse_app_controllers_test.exe') --layout-search-prefs
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Panel layout/preferences regression failed' }
    foreach ($mode in @('--layout-active-pane', '--network-locations-view')) {
        & (Join-Path $build 'pulse_app_controllers_test.exe') $mode
        if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure "Panel/network navigation regression $mode failed" }
    }
    & (Join-Path $build 'pulse_change_feed_memory_test.exe') --probe
    if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure 'Opt-in memory probe regression failed' }
    foreach ($mode in @('--service-start-only', '--shutdown-only', '--live-dedup-only', '--folder-sizes-only')) {
        & (Join-Path $build 'pulse_index_host_stress.exe') $mode
        if ($LASTEXITCODE -ne 0) { Record-ReleaseTestFailure "Index lifecycle check $mode failed" }
    }
    $selftestCases = @('rename-editor', 'rename-editor-native', 'operation-toast',
        'filter-controls', 'rename-outside', 'address-editor', 'address-editor-native', 'release-panels-hidden', 'pr-shell', 'pin-reorder', 'snapshot-patch', 'list-columns',
        'filename-render', 'filename-render-native', 'folder-views', 'pane-header-icons', 'folder-sizes', 'tray-stack')
    $selftestLogs = @{
        'folder-sizes' = 'bench_data/folder-sizes/results.log'
        'pane-header-icons' = 'bench_data/pane-header-icons/results.log'
        'filename-render' = 'bench_data/filename-render/results.log'
        'filename-render-native' = 'bench_data/filename-render/results.log'
        'rename-editor' = 'bench_data/rename-editor/results.log'
        'rename-editor-native' = 'bench_data/rename-editor/results.log'
        'operation-toast' = 'bench_data/operation-toast/results.log'
        'address-editor' = 'bench_data/address-editor/results.log'
        'address-editor-native' = 'bench_data/address-editor/results.log'
    }
    foreach ($testCase in $selftestCases) {
        $env:PULSE_SELFTEST_CASE = $testCase -replace '-native$', ''
        $env:PULSE_LUMATEXT = if ($testCase.EndsWith('-native')) { '0' } else { '1' }
        $selftest = Start-Process -FilePath (Join-Path $build 'pulse.exe') -ArgumentList '--selftest' -WindowStyle Hidden -PassThru
        $finished = $selftest.WaitForExit(120000)
        if (-not $finished) { $selftest.Kill(); $selftest.WaitForExit() }
        $selftest.Refresh()
        $caseLog = Join-Path $build "selftest-$testCase.log"
        $sourceLog = if ($selftestLogs.ContainsKey($testCase)) { $selftestLogs[$testCase] } else { 'bench_data/selftest_1b2_last.log' }
        Copy-Item $sourceLog $caseLog -ErrorAction SilentlyContinue
        if (-not $finished) { Record-ReleaseTestFailure "Selftest $testCase timed out"; continue }
        if ($selftest.ExitCode -ne 0) {
            Get-Content $caseLog -ErrorAction SilentlyContinue | Select-String '\[FAIL\]'
            Record-ReleaseTestFailure "Selftest $testCase failed: $($selftest.ExitCode)"
        }
    }
    Remove-Item Env:PULSE_SELFTEST_CASE
    $contentUiCases = [ordered]@{
        'content-live-selection' = 'PULSE_TEST_CONTENT_LIVE_SELECTION'
        'content-size-limit' = 'PULSE_TEST_CONTENT_SIZE_LIMIT'
    }
    foreach ($case in $contentUiCases.GetEnumerator()) {
        $flowLog = Join-Path $build "$($case.Key).log"
        $flowFlag = "Env:$($case.Value)"
        Remove-Item -LiteralPath $flowLog -ErrorAction SilentlyContinue
        $env:PULSE_TEST_SEARCH_FLOW = $flowLog
        Set-Item -LiteralPath $flowFlag -Value '1'
        try {
            $flow = Start-Process -FilePath (Join-Path $build 'pulse.exe') -ArgumentList '--test-instance', '--shot',
                (Join-Path $build "$($case.Key).png"), $env:TEMP -WindowStyle Hidden -PassThru
            $flowDone = $flow.WaitForExit(60000)
            if (-not $flowDone) { $flow.Kill(); $flow.WaitForExit() }
            $flow.Refresh()
            if (-not $flowDone -or $flow.ExitCode -ne 0 -or -not (Test-Path -LiteralPath $flowLog)) {
                Get-Content -LiteralPath $flowLog -ErrorAction SilentlyContinue
                Record-ReleaseTestFailure "Content UI regression $($case.Key) failed"
            }
        } finally {
            Remove-Item -LiteralPath 'Env:PULSE_TEST_SEARCH_FLOW', $flowFlag
        }
    }
    Remove-Item Env:PULSE_LUMATEXT
    if ($releaseTestFailures.Count -ne 0) {
        throw ("Release verification failed ({0}): {1}" -f $releaseTestFailures.Count,
            ($releaseTestFailures -join '; '))
    }
    # Strip the embedded test suite and GUI probes from the shipped executable after verification.
    (Get-Content -LiteralPath $batch -Raw).Replace('-DPULSE_WITH_SELFTEST=ON', '-DPULSE_WITH_SELFTEST=OFF -DPULSE_WITH_TEST_HOOKS=OFF').Replace("--target $testTargets", '--target pulse') |
        Set-Content -LiteralPath $batch -Encoding ascii
    & $batch
    if ($LASTEXITCODE -ne 0) { throw 'Production compilation failed' }
}
# Exercise the final production host, not the preceding selftest build.
if (-not $SkipTests) {
    foreach ($mode in @('text', 'coverage', 'limits')) {
        & python -I (Join-Path $PSScriptRoot 'probe_content_pack_ipc.py') --pack $build --mode $mode --repeat 1
        if ($LASTEXITCODE -ne 0) { throw "Content pack IPC regression failed ($Channel, $mode)" }
    }
}
& (Join-Path $repo 'scripts/check_release_payload.ps1') -BuildDir $build
# Content enhancement pack assets of this channel, matching the catalog in pulse.exe.
$contentPack = Join-Path $build 'content-pack'
& (Join-Path $repo 'scripts/check_content_pack.ps1') -PackDir $contentPack -BuildDir $build
$contentDist = Join-Path $repo "dist/content-pack-$Channel"
New-Item -ItemType Directory -Path $contentDist -Force | Out-Null
Copy-Item -Path (Join-Path $contentPack '*') -Destination $contentDist -Force
# AI enhancement pack assets of this channel, likewise.
$aiPack = Join-Path $build 'ai-pack'
& (Join-Path $repo 'scripts/check_content_pack.ps1') -Key ai -PackDir $aiPack -BuildDir $build
$aiDist = Join-Path $repo "dist/ai-pack-$Channel"
New-Item -ItemType Directory -Path $aiDist -Force | Out-Null
Copy-Item -Path (Join-Path $aiPack '*') -Destination $aiDist -Force
# On-demand dialog takeover pack assets of this channel.
$dialogPack = Join-Path $build 'dialog-pack'
& (Join-Path $repo 'scripts/check_content_pack.ps1') -Key dialog -PackDir $dialogPack -BuildDir $build
$dialogDist = Join-Path $repo "dist/dialog-pack-$Channel"
New-Item -ItemType Directory -Path $dialogDist -Force | Out-Null
Copy-Item -Path (Join-Path $dialogPack '*') -Destination $dialogDist -Force
# Git business logic and windows must not leak into the host or picker.
& python (Join-Path $PSScriptRoot 'check_git_pack_boundary.py') --build-dir $build
if ($LASTEXITCODE -ne 0) { throw "Git enhancement pack separation failed ($Channel)" }
# Verify and stage the production pack even on quick releases.
& (Join-Path $repo 'scripts/check_content_pack.ps1') -Key git -PackDir (Join-Path $build 'git-pack') -BuildDir $build `
    -HostPath (Join-Path $build 'pulse.exe') -ExpectedChannel $Channel -StageDir (Join-Path $repo "dist/git-pack-$Channel")
$licenses = Join-Path $build 'licenses/LumaText'
New-Item -ItemType Directory -Path $licenses -Force | Out-Null
Copy-Item -Path (Join-Path $sdkRoot 'share/LumaText/licenses/*') -Destination $licenses -Force
if ($Channel -eq 'windows') {
    $version = (Get-Content (Join-Path $repo 'version.txt') -Raw).Trim()
    $sdkDist = Join-Path $repo 'dist/native-sdk'
    if (Test-Path -LiteralPath $sdkDist) {
        Remove-Item -LiteralPath $sdkDist -Recurse -Force
    }
    New-Item -ItemType Directory -Path $sdkDist -Force | Out-Null
    $sdkArchiveName = "Pulse-NativeSDK-$version-windows-x64.zip"
    $sdkArchivePath = Join-Path $sdkDist $sdkArchiveName
    $sdkShaPath = "$sdkArchivePath.sha256"
    $sdkCompatPath = Join-Path $sdkDist 'native-sdk-compatibility.json'
    # The SDK carries the headless plugin harness so `pulse_ext test` needs no repository build.
    $harnessBatch = Join-Path $build 'build-plugin-harness.bat'
    @"
@echo off
call "$vcvars"
if errorlevel 1 exit /b 1
$toolsetEnvironment
cmake --build "$build" --target pulse_plugin_harness
exit /b %errorlevel%
"@ | Set-Content -LiteralPath $harnessBatch -Encoding ascii
    & $harnessBatch
    if ($LASTEXITCODE -ne 0) { throw 'Plugin harness build failed' }
    $harnessExe = Join-Path $build 'pulse_plugin_harness.exe'
    & python (Join-Path $repo 'tools/extensions/bundle_native_sdk.py') bundle --output $sdkArchivePath --harness $harnessExe
    if ($LASTEXITCODE -ne 0) { throw 'Native SDK ZIP bundling failed' }
    $sdkHash = (Get-FileHash -LiteralPath $sdkArchivePath -Algorithm SHA256).Hash.ToLowerInvariant()
    [IO.File]::WriteAllText($sdkShaPath, "$sdkHash *$sdkArchiveName`n", [Text.UTF8Encoding]::new($false))
    & python (Join-Path $repo 'tools/extensions/bundle_native_sdk.py') compatibility --archive $sdkArchivePath --output $sdkCompatPath
    if ($LASTEXITCODE -ne 0) { throw 'Native SDK compatibility report generation failed' }
    $verifySdkScript = Join-Path $repo 'tools/extensions/verify_sdk_bundle.py'
    $verifySdkBatch = Join-Path $build 'verify-sdk-bundle.bat'
    @"
@echo off
call "$vcvars"
if errorlevel 1 exit /b 1
chcp 65001 >nul
set "VSLANG=1033"
$toolsetEnvironment
python "$verifySdkScript" --archive "$sdkArchivePath" --require-compile
exit /b %errorlevel%
"@ | Set-Content -LiteralPath $verifySdkBatch -Encoding ascii
    & $verifySdkBatch
    if ($LASTEXITCODE -ne 0) { throw 'Native SDK standalone bundle compile and lifecycle verification failed' }
    $previewArchiveName = "Pulse-NativePreview-$version-windows-x64.zip"
    $previewArchivePath = Join-Path $sdkDist $previewArchiveName
    $previewShaPath = "$previewArchivePath.sha256"
    & python (Join-Path $repo 'tools/extensions/bundle_native_preview.py') --source-sdk $sdkArchivePath --host (Join-Path $build 'pulse.exe') --output $previewArchivePath
    if ($LASTEXITCODE -ne 0) { throw 'Native Preview ZIP bundling failed' }
    $previewHash = (Get-FileHash -LiteralPath $previewArchivePath -Algorithm SHA256).Hash.ToLowerInvariant()
    [IO.File]::WriteAllText($previewShaPath, "$previewHash *$previewArchiveName`n", [Text.UTF8Encoding]::new($false))
}
if ($Channel -eq 'win81') {
    python tools/audit_win81_imports.py $build
    if ($LASTEXITCODE -ne 0) { throw 'Windows 8.1 startup import guard failed' }
}
# Pulse setup: bootstrapper + xz payload (scripts/pack_setup.bat).
& (Join-Path $repo 'scripts/pack_setup.bat') $build $Channel
if ($LASTEXITCODE -ne 0) { throw 'Installer packaging failed' }
$installerSuffix = if ($Channel -eq 'win81') { '-win81' } else { '' }
$installerName = 'PulseSetup-{0}{1}.exe' -f (Get-Content (Join-Path $repo 'version.txt') -Raw).Trim(), $installerSuffix
& python -B (Join-Path $repo 'scripts/check_git_pack_boundary.py') --build-dir $build --installer (Join-Path $repo "dist/$installerName")
if ($LASTEXITCODE -ne 0) { throw "Setup contains a bundled Git pack or mismatched main program ($Channel)" }