# My workbench

Enable the plugin and restart Pulse. Open **My workbench** on the sidebar or
press **Ctrl+Alt+F8** to browse available actions. The shortcut respects
user overrides. The toolbar and folder menus also expose a split-view toggle.
Click the selection count in the status bar for a second entry point.

Open **Plugins → Preferences → My workbench** to customize the selection count,
what clicking it does, the split direction and the folder panel sort order.
Pulse stores these four preferences under this plugin's own settings.
Reopening an active dock keeps the current search on hosts with UI Mount V3.

**Browse Pulse settings** lists current values and named choices. A host dialog
confirms changes before applying them through the built-in setting handler.
Changes made by the user persist according to normal Pulse preferences.
Disabled actions and actions requiring a manual step cannot be invoked.
A changed view invalidates the current list. Reopen it to get fresh choices.

Build with the Release SDK. The Pulse host supplies the live action registry.
The offline harness only verifies registration and teardown.

Use **Ctrl+Alt+F9** or **Folder panel** in the sidebar to open a dockable view of the
current directory. Search the loaded snapshot by filename. Refresh and Next page are
local model actions. The host resolves the directory and selection and cancels
obsolete pages without exposing application internals. If the dock is unavailable,
the panel can stay in an independent window.
