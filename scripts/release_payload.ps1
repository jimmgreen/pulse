# Shared production executables for installer payload, signing and symbol packaging.
$PulseReleaseExecutables = @('pulse.exe', 'pulse_launcher.exe', 'Pulse.AI.exe', 'Pulse.Document.exe', 'Pulse.Index.exe',
    'Pulse.Preview.exe', 'pulse_shell.exe', 'pulse_integration.exe', 'pulse_elevated.exe', 'pulse_hotkey_broker.exe',
    'pulse_explorer_bridge.exe')
$PulseReleaseRuntimeDlls = @('lumatext.dll', 'pdfium.dll', 'pulse_start_pin.dll')
$PulseReleasePayload = $PulseReleaseExecutables + $PulseReleaseRuntimeDlls
# Pulse.Content.exe is pack-only. Both the app and the separate search agent
# launch their own sibling Pulse.Document.exe for PDF and Office extraction.
$PulseContentPackExecutables = @('Pulse.Content.exe', 'Pulse.Document.exe')
# The AI enhancement pack (the MCP server AI apps connect to), released the same
# way: the pulse_ai_pack target writes <build>/ai-pack, key "ai".
$PulseAiPackExecutables = @('Pulse.AI.exe')
# Git is signed and cataloged, but is never part of the installer/runtime payload.
$PulseGitPackExecutables = @('Pulse.Git.dll')
# On-demand dialog takeover pack (excluded from PulseSetup to avoid AV false positives):
# the pulse_dialog_pack target writes <build>/dialog-pack, key "dialog".
$PulseDialogPackExecutables = @('PulseDialogStub64.dll', 'PulseDialogCore64.dll', 'PulseDialogBroker.exe',
    'PulseDialogOverlay.exe', 'PulseDialogAdminAuto.exe')
# The same pack's 32-bit members, present when the x64 build was configured with
# PULSE_DIALOG_X86_DIR (build_installer.bat). They live in the x86 build, not in
# <build>, so they stay out of the signed/hashed executable lists below.
$PulseDialogPackX86Executables = @('PulseDialogStub32.dll', 'PulseDialogCore32.dll', 'PulseDialogInject32.exe',
    'pulse_explorer_bridge32.exe')
$PulsePackExecutables = $PulseContentPackExecutables + $PulseAiPackExecutables + $PulseGitPackExecutables + $PulseDialogPackExecutables
# Shared files have already been signed before pulse.exe pins the pack hashes.
$PulsePostCatalogExecutables = @($PulseReleaseExecutables | Where-Object { $_ -notin $PulsePackExecutables })
$PulseSignedExecutables = @($PulsePackExecutables + $PulsePostCatalogExecutables | Select-Object -Unique)
