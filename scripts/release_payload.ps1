# Shared production executables for installer payload, signing and symbol packaging.
$PulseReleaseExecutables = @('pulse.exe', 'pulse_launcher.exe', 'Pulse.AI.exe', 'Pulse.Content.exe', 'Pulse.Document.exe', 'Pulse.Index.exe',
    'Pulse.Preview.exe', 'pulse_shell.exe', 'pulse_integration.exe', 'pulse_elevated.exe', 'pulse_hotkey_broker.exe',
    'pulse_explorer_bridge.exe')
$PulseReleaseRuntimeDlls = @('lumatext.dll', 'pdfium.dll', 'pulse_start_pin.dll')
$PulseReleasePayload = $PulseReleaseExecutables + $PulseReleaseRuntimeDlls
# Content helpers ship with the app so same-version local builds use their
# matching binaries. Separate enhancement-pack release assets remain available.
$PulseContentPackExecutables = @('Pulse.Content.exe', 'Pulse.Document.exe')
# The AI enhancement pack (the MCP server AI apps connect to), released the same
# way: the pulse_ai_pack target writes <build>/ai-pack, key "ai".
$PulseAiPackExecutables = @('Pulse.AI.exe')
# On-demand dialog takeover pack (excluded from PulseSetup to avoid AV false positives):
# the pulse_dialog_pack target writes <build>/dialog-pack, key "dialog".
$PulseDialogPackExecutables = @('PulseDialogStub64.dll', 'PulseDialogCore64.dll', 'PulseDialogBroker.exe',
    'PulseDialogOverlay.exe', 'PulseDialogAdminAuto.exe')
$PulsePackExecutables = $PulseContentPackExecutables + $PulseAiPackExecutables + $PulseDialogPackExecutables
$PulseSignedExecutables = @($PulsePackExecutables + $PulseReleaseExecutables | Select-Object -Unique)
