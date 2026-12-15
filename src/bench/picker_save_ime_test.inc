// The default HIMC belongs to the UI thread, not to an individual EDIT.
// Sample it inside a repaint: checking only after the frame misses the flicker
// because the rename field is painted after the inactive filename field.
struct ImeAnchorProbe {
    HIMC context{};
    POINT composition{}, candidate{};
    unsigned samples = 0, changes = 0;
    bool Sample(bool initial) {
        COMPOSITIONFORM comp{};
        CANDIDATEFORM cand{};
        if (!ImmGetCompositionWindow(context, &comp) || comp.dwStyle != CFS_POINT ||
            !ImmGetCandidateWindow(context, 0, &cand) || cand.dwStyle != CFS_EXCLUDE) return false;
        if (initial) { composition = comp.ptCurrentPos; candidate = cand.ptCurrentPos; }
        else {
            ++samples;
            if (composition.x != comp.ptCurrentPos.x || composition.y != comp.ptCurrentPos.y ||
                candidate.x != cand.ptCurrentPos.x || candidate.y != cand.ptCurrentPos.y) ++changes;
        }
        return true;
    }
};

LRESULT CALLBACK SampleRenameAnchor(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    if (msg == EM_GETSEL) {
        auto& probe = *reinterpret_cast<ImeAnchorProbe*>(data);
        if (!probe.Sample(false)) ++probe.changes;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

UINT ImeProbeMessage() { return RegisterWindowMessageW(L"Pulse.Test.PickerImeAnchor"); }
LRESULT CALLBACK ProbePickerFrame(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg != ImeProbeMessage()) return DefSubclassProc(hwnd, msg, wp, lp);
    const HWND rename = GetDlgItem(hwnd, 104), filename = GetDlgItem(hwnd, 102);
    if (!rename || GetFocus() != rename || !IsWindowVisible(filename)) return 0;
    ImeAnchorProbe probe;
    probe.context = ImmGetContext(rename);
    const auto other = ImmGetContext(filename);
    const bool shared = probe.context && other == probe.context;
    if (other) ImmReleaseContext(filename, other);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    if (shared && probe.Sample(true) &&
        SetWindowSubclass(rename, SampleRenameAnchor, 1, reinterpret_cast<DWORD_PTR>(&probe))) {
        for (int i = 0; i < 3; ++i)
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        RemoveWindowSubclass(rename, SampleRenameAnchor, 1);
    }
    if (probe.context) ImmReleaseContext(rename, probe.context);
    std::printf("IME shared=%u anchor=%ld,%ld samples=%u changed=%u\n",
        shared, probe.candidate.x, probe.candidate.y, probe.samples, probe.changes);
    return probe.samples >= 3 && probe.changes == 0;
}

int SaveFolderImeCase() {
    Fixture fixture(true);
    const std::wstring leaf = L"existing-save-document.xml";
    FolderPickerSpec spec;
    spec.mode = PickerMode::Save;
    spec.initial_path = fixture.root.wstring();
    spec.filename = leaf;
    spec.on_ready = [](HWND window) -> HRESULT {
        return SetWindowSubclass(window, ProbePickerFrame, 1, 0) ? S_OK : E_FAIL;
    };
    bool stable = true;
    auto outcome = Run(spec, [&](HWND window, const std::atomic<bool>& done) {
        PickerInteractionTest q;
        const auto read = [&] { q = {}; return Send(window, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&q)) && q.ready; };
        if (!Until(read, done) || !PostMessageW(window, WM_KEYDOWN, VK_F7, 0) ||
            !Until([&] { return read() && q.rename_edit; }, done)) return false;
        const HWND edit = q.rename_edit;
        for (const auto* part : {L"测试", L"目录"}) {
            if (!Send(edit, WM_IME_STARTCOMPOSITION) ||
                !Send(edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(part))) return false;
            DWORD_PTR result = 0;
            if (!SendMessageTimeoutW(window, ImeProbeMessage(), 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &result) || !result)
                stable = false;
            if (!Send(edit, WM_IME_ENDCOMPOSITION)) return false;
        }
        if (!Send(edit, WM_KEYDOWN, VK_RETURN) ||
            !Until([&] { return std::filesystem::is_directory(fixture.root / L"测试目录"); }, done) ||
            Text(GetDlgItem(window, kFilenameId)) != leaf) return false;
        return PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
    });
    const bool created = outcome.driven && outcome.status == FilePickerStatus::Cancelled;
    std::printf("[%s] create Chinese folder and preserve save filename\n", created ? "PASS" : "FAIL");
    std::printf("[%s] preserve composition and candidate positions through sibling paints\n", created && stable ? "PASS" : "FAIL");
    return created && stable ? 0 : 1;
}
