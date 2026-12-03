# Shared production executables for installer payload, signing and symbol packaging.
$PulseReleaseExecutables = @('pulse.exe', 'pulse_launcher.exe', 'Pulse.Content.exe', 'Pulse.Document.exe', 'Pulse.Index.exe',
    'Pulse.Preview.exe', 'pulse_shell.exe', 'pulse_integration.exe', 'pulse_elevated.exe', 'pulse_hotkey_broker.exe')
$PulseReleaseRuntimeDlls = @('lumatext.dll', 'pdfium.dll', 'pulse_start_pin.dll')
$PulseReleasePayload = $PulseReleaseExecutables + $PulseReleaseRuntimeDlls
# Content helpers ship with the app so same-version local builds use their
# matching binaries. Separate enhancement-pack release assets remain available.
$PulseContentPackExecutables = @('Pulse.Content.exe', 'Pulse.Document.exe')
$PulsePackExecutables = $PulseContentPackExecutables
$PulseSignedExecutables = @($PulsePackExecutables + $PulseReleaseExecutables | Select-Object -Unique)

function Test-PulsePhoneLinkPayload([string]$BuildDir) {
    $cache = Join-Path $BuildDir 'CMakeCache.txt'
    (Test-Path -LiteralPath $cache -PathType Leaf) -and
        (Select-String -LiteralPath $cache -Pattern '^PULSE_WITH_PHONE_LINK:BOOL=ON$' -Quiet)
}
