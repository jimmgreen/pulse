// Included by QuickPreviewAuditTest; run inside the existing private-desktop audit.
static bool ArchiveInput(QuickPreviewWindow& q, bool embedded) {
    QuickPreviewItem item;
    item.name = L"archive-input.zip";
    item.path = L"C:\\PulseAuditFixtures\\archive-input.zip";
    item.attrs = FILE_ATTRIBUTE_NORMAL;
    item.size = 1024;
    if (embedded) q.ShowEmbedded(item, {0, 0, 900, 630}, false, true);
    else q.Show(item, false, WindowEffect::None, true);
    SetWindowPos(q.hwnd_, nullptr, 0, 0, 900, 630, SWP_NOACTIVATE | SWP_NOZORDER);
    q.Resize();
    const auto list = [&] {
        ThumbnailCache::Item data;
        data.kind = ipc::PreviewContentKind::Archive;
        data.text = L"PULSEARC\t1\tZIP\t1024\t0\n0\tf\t10\t5\t-\ta.txt\n0\tf\t20\t9\t-\tb.txt\n0\tf\t30\t8\t-\tc.txt\n";
        Store(q, 0, std::move(data));
        q.Render();
    };
    list();
    q.archive_.SetGridMode(false);
    q.Render();
    bool ok = Check(q.native_kind_ == QuickPreviewWindow::NativeKind::Archive && q.archive_.visible_.size() == 3,
                    embedded ? "embedded HWND renders three ZIP members" : "popup HWND renders three ZIP members");
    if (!ok) return false;
    const auto click = [&](int i, WPARAM mods) {
        const auto r = q.archive_.ItemRect(i);
        const auto pos = MAKELPARAM(static_cast<int>((r.left + r.right) / 2), static_cast<int>((r.top + r.bottom) / 2));
        SendMessageW(q.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON | mods, pos);
        SendMessageW(q.hwnd_, WM_LBUTTONUP, mods, pos);
    };
    BYTE saved[256]{};
    if (!GetKeyboardState(saved)) return false;
    const auto mods = [&](bool ctrl, bool shift) {
        BYTE keys[256]{};
        keys[VK_CONTROL] = keys[VK_LCONTROL] = ctrl ? 0x80 : 0;
        keys[VK_SHIFT] = keys[VK_LSHIFT] = shift ? 0x80 : 0;
        return SetKeyboardState(keys) != FALSE; // thread-local; never use SendInput.
    };
    static std::vector<std::wstring> copied;
    static uint64_t bytes;
    copied.clear(); bytes = 0;
    QuickPreviewArchiveBridge bridge{};
    bridge.export_members = [](HWND, const std::wstring&, const std::vector<std::wstring>& members,
                               uint64_t size, bool extract_to) {
        if (!extract_to) { copied = members; bytes = size; }
    };
    SetQuickPreviewArchiveBridge(bridge);
    ok &= mods(false, false);
    click(0, 0);
    ok &= mods(true, false);
    click(2, MK_CONTROL);
    ok &= Check(q.archive_.SelectionCount() == 2, "Ctrl+mouse retains two nonadjacent members");
    SendMessageW(q.hwnd_, WM_KEYDOWN, 'C', 0);
    ok &= Check(copied == std::vector<std::wstring>{L"a.txt", L"c.txt"} && bytes == 40,
                "Ctrl+C exports both selected members, not the container or the focused row");
    SendMessageW(q.hwnd_, WM_KEYDOWN, 'A', 0);
    ok &= Check(q.archive_.SelectionCount() == 3, "archive HWND consumes Ctrl+A");
    ok &= mods(false, false);
    click(0, 0);
    ok &= mods(false, true);
    SendMessageW(q.hwnd_, WM_KEYDOWN, VK_DOWN, 0);
    ok &= Check(q.archive_.SelectionCount() == 2, "Shift+Down extends from clicked anchor");
    ok &= mods(false, false);
    q.OpenFind();
    SetWindowTextW(q.find_edit_, L"txt");
    q.SyncFindFromEdit();
    q.Render();
    ok &= mods(true, false);
    SendMessageW(q.find_edit_, EM_SETSEL, 1, 1);
    SendMessageW(q.find_edit_, WM_KEYDOWN, 'A', 0);
    DWORD lo = 0, hi = 0;
    SendMessageW(q.find_edit_, EM_GETSEL, reinterpret_cast<WPARAM>(&lo), reinterpret_cast<LPARAM>(&hi));
    ok &= Check(lo == 0 && hi == 3, "Ctrl+A inside the search edit selects its text");
    ok &= mods(false, false);
    click(0, 0);
    ok &= mods(true, false);
    SendMessageW(q.hwnd_, WM_KEYDOWN, 'A', 0);
    copied.clear();
    SendMessageW(q.hwnd_, WM_KEYDOWN, 'C', 0);
    ok &= Check(q.find_open_ && q.archive_.SelectionCount() == 3 && copied.size() == 3 && bytes == 60,
                "Ctrl+A and Ctrl+C in focused filtered rows select and export results, not search text");
    q.CloseFind();
    SetQuickPreviewArchiveBridge({});
    SetKeyboardState(saved);
    item.path = L"C:\\PulseAuditFixtures\\another-directory\\archive-input.zip";
    if (embedded) q.ShowEmbedded(item, {0, 0, 900, 630}, false, true);
    else q.Update(item);
    list();
    ok &= Check(q.item_.path == item.path, "preview host switched even when the second ZIP has the same name");
    ok &= Check(q.archive_.SelectionCount() == 0, "switching to a different archive clears member selection");
    return ok;
}
