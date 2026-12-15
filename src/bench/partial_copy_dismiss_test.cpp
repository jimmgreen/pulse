#include "../app/app_internal.h"
#include "../app/app_ops_ui.h"
#include "../ui/file_operation_dialog.h"
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace pulse::ui {
struct FileOperationWindowTestAccess {
    static bool WindowVisible(FileOperationWindow& w) { return IsWindowVisible(w.hwnd_) != FALSE; }
    static bool ClickCloseEdge(FileOperationWindow& w, LONG x_from_right, LONG y_from_top) {
        RECT rc{}; GetClientRect(w.hwnd_, &rc);
        POINT point{rc.right-x_from_right,y_from_top};
        if (!w.IsVisible() || w.HitTestControl(static_cast<float>(point.x),static_cast<float>(point.y))!=1) return false;
        const LPARAM client=MAKELPARAM(point.x,point.y);
        ClientToScreen(w.hwnd_,&point);
        if (SendMessageW(w.hwnd_,WM_NCHITTEST,0,MAKELPARAM(point.x,point.y)) != HTCLIENT) return false;
        SendMessageW(w.hwnd_,WM_LBUTTONDOWN,MK_LBUTTON,client);
        SendMessageW(w.hwnd_,WM_LBUTTONUP,0,client);
        return true;
    }
    static bool Click(FileOperationWindow& window, int control) {
        RECT bounds{};
        if (!window.IsVisible() || !GetClientRect(window.hwnd_, &bounds)) return false;
        // Resolve the actual hit target at the current DPI; no desktop input.
        const LONG y = control == 1 ? static_cast<LONG>(window.scale_ * 12)
                                    : bounds.bottom - static_cast<LONG>(window.scale_ * 25);
        for (LONG x = bounds.right - 4; x > 0; x -= 3) {
            if (window.HitTestControl(static_cast<float>(x), static_cast<float>(y)) != control) continue;
            POINT screen{x,y}; ClientToScreen(window.hwnd_,&screen);
            if (SendMessageW(window.hwnd_,WM_NCHITTEST,0,MAKELPARAM(screen.x,screen.y)) != HTCLIENT) continue;
            const auto point = MAKELPARAM(x, y);
            SendMessageW(window.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, point);
            SendMessageW(window.hwnd_, WM_LBUTTONUP, 0, point);
            return true;
        }
        return false;
    }
};
}

namespace {
using namespace pulse;
namespace files = std::filesystem;
int failures = 0;
bool Check(bool result, const char* message) {
    printf("[%s] %s\n", result ? "PASS" : "FAIL", message);
    fflush(stdout);
    failures += !result;
    return result;
}
template<typename Predicate> bool Wait(Predicate done, DWORD ms = 15000) {
    const auto deadline = GetTickCount64() + ms;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done()) return true;
        Sleep(10);
    } while (GetTickCount64() < deadline);
    return done();
}
void Run(AppState& s, const files::path& root) {
    const auto output = root / L"dest";
    files::create_directory(output);
    const auto keep = root / L"keep.txt", lock = root / L"schema.sr.lock";
    const auto copied = output / keep.filename();
    std::ofstream(keep) << "new";
    std::ofstream(copied) << "old";
    std::ofstream(lock) << "owner running";
    ops::OpRequest request;
    request.type = ops::OpType::Copy;
    request.sources = {keep.wstring(), lock.wstring()};
    request.dest_dir = output.wstring();
    const auto original = s.ops.Submit(request);
    if (!Check(Wait([&]{ return s.ops.PendingConflict().has_value(); }), "copy paused on first source name conflict")) return;
    if (!Check(files::remove(lock), "temporary source disappears during submitted copy")) return;
    s.ops.ResolveConflict(s.ops.PendingConflict()->token, ops::ConflictChoice::Replace, false);
    const auto failed = [&](uint64_t id) {
        const auto status = s.ops.FinalStatus(id);
        return status && status->phase == ops::OpPhase::Failed && status->failed_items == 1 &&
            status->failures.size() == 1 && files::path(status->failures.front().source).filename() == lock.filename();
    };
    if (!Check(Wait([&]{ return failed(original); }), "copy reports exactly the disappeared source as failed")) return;
    std::string contents;
    std::ifstream(copied) >> contents;
    Check(contents == "new" && !files::exists(output / lock.filename()), "surviving file really copied; absent file not created");
    UpdateOperationWindow(s, true);
    auto& window = s.operationWindow;
    if (!Check(window && window->IsVisible(), "partial-copy board opens automatically")) return;
    const auto close = [&] { return ui::FileOperationWindowTestAccess::Click(*window, 1); };
    const auto stays_hidden = [&] {
        bool visible = false;
        const auto start = GetTickCount64();
        Wait([&] {
            UpdateOperationWindow(s, false); UpdateOperationWindow(s, true);
            visible |= window->IsVisible();
            return visible || GetTickCount64() - start >= 700;
        });
        return !visible;
    };
    Check(close() && stays_hidden(), "title-bar X stays closed through timer and operation notifications without retry");
    PinAndShowOperationWindow(s);
    Wait([&] { return !GetQueueStatus(QS_PAINT); }, 500);
    // The writer briefly recreates the lock. Stop the real retry at a target
    // conflict, then remove its source after enumeration (as on the first run).
    std::ofstream(lock) << "writer reopened";
    std::ofstream(output / lock.filename()) << "existing lock";
    if (!Check(ui::FileOperationWindowTestAccess::Click(*window, 4), "explicit reopen permits Retry failed items button")) return;
    if (!Check(Wait([&]{ return s.ops.PendingConflict().has_value(); }), "retry reaches the temporary source")) return;
    if (!Check(files::remove(lock), "temporary source disappears during retry")) return;
    s.ops.ResolveConflict(s.ops.PendingConflict()->token, ops::ConflictChoice::Replace, false);
    uint64_t retry = 0;
    if (!Check(Wait([&] {
        retry = s.ops.Status().task_id;
        return retry != original && window->TracksRetry(retry) && failed(retry);
    }), "retried vanished source fails under distinct tracked task ID")) {
        const auto st = s.ops.Status();
        printf("initial=%llu retry=%llu tracked=%d active=%d phase=%d failed_items=%llu failures=%zu\n",
            original, retry, window->TracksRetry(retry), st.active, static_cast<int>(st.phase), st.failed_items, st.failures.size());
        for (const auto& item : st.failures) wprintf(L"source=%ls reason=%ls\n", item.source.c_str(), item.reason.c_str());
        wprintf(L"error=%ls\n", st.last_error.c_str());
        return;
    }
    UpdateOperationWindow(s, true);
    Check(close() && stays_hidden(), "title-bar X stays closed through repeated failed retry snapshots");
    // This time the writer stays closed: early metadata failure has no item
    // list, but the error must contain the exact missing path and Win32 reason.
    PinAndShowOperationWindow(s);
    if (!Check(ui::FileOperationWindowTestAccess::Click(*window, 4), "explicit reopen allows a second retry")) return;
    wchar_t* missing_text = nullptr;
    const auto length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, ERROR_FILE_NOT_FOUND, 0,
        reinterpret_cast<wchar_t*>(&missing_text), 0, nullptr);
    std::wstring reason = length ? missing_text : L"";
    LocalFree(missing_text);
    const auto tail = reason.find_last_not_of(L" \r\n\t");
    if (tail != std::wstring::npos) reason.resize(tail + 1);
    const bool missing_retry = Wait([&] {
        const auto id = s.ops.Status().task_id;
        const auto st = s.ops.FinalStatus(id);
        return id != retry && id != original && window->TracksRetry(id) && st &&
            st->phase == ops::OpPhase::Failed && st->last_error.find(lock.wstring()) != std::wstring::npos &&
            !reason.empty() && st->last_error.find(reason) != std::wstring::npos && !files::exists(lock);
    });
    if (!Check(missing_retry, "still-absent source retry identifies the actual path and OS file-not-found reason")) return;
    UpdateOperationWindow(s, true);
    Check(close() && stays_hidden(), "closed board stays hidden when the retry fails before enumeration");
    // Acknowledgement belongs to this board, not to the next operation.
    files::remove(output / lock.filename());
    std::ofstream(lock) << "another owner running";
    const auto unrelated = s.ops.Submit(request);
    if (!Check(Wait([&]{ return s.ops.PendingConflict().has_value(); }), "new independent copy waits at conflict")) return;
    if (!Check(files::remove(lock), "new temporary file disappears independently")) return;
    s.ops.ResolveConflict(s.ops.PendingConflict()->token, ops::ConflictChoice::Replace, false);
    if (!Check(Wait([&]{ return failed(unrelated); }), "new independent failure recorded")) return;
    UpdateOperationWindow(s, true);
    Check(window->IsVisible(), "unrelated failed copy still opens details");
}
}

namespace {
int unexpected_lock_prompts=0;
void CALLBACK CloseUnexpectedLockPrompt(HWND,UINT,UINT_PTR,DWORD) {
    EnumThreadWindows(GetCurrentThreadId(),[](HWND w,LPARAM)->BOOL {
        wchar_t name[80]{}; GetClassNameW(w,name,80);
        if (wcscmp(name,L"PulseLockedItemWindow")==0 && IsWindowVisible(w)) {
            ++unexpected_lock_prompts; PostMessageW(w,WM_CLOSE,0,0);
        }
        return TRUE;
    },0);
}
void RunFailedDelete(AppState& s, const files::path& root, bool hold_child) {
    // Hold the directory itself without FILE_SHARE_DELETE: Explorer's recycle
    // operation must fail. Never submit a system directory or unlock a user file.
    const auto held=root/L"locked-folder";
    files::create_directory(held);
    const auto marker=held/L"marker.txt";
    std::ofstream(marker) << "fixture";
    const HANDLE h=CreateFileW(held.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
        nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    if (!Check(h!=INVALID_HANDLE_VALUE,"temporary folder held without delete sharing")) return;
    struct Unlock { HANDLE h; ~Unlock(){ if (h!=INVALID_HANDLE_VALUE) CloseHandle(h); } } unlock{h};
    const HANDLE child=hold_child ? CreateFileW(marker.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr) : INVALID_HANDLE_VALUE;
    if (hold_child && !Check(child!=INVALID_HANDLE_VALUE,"marker also held without delete sharing")) return;
    Unlock unlock_child{child};
    struct StopTimer { UINT_PTR id; ~StopTimer(){ KillTimer(nullptr,id); } } timer{SetTimer(nullptr,0,30,CloseUnexpectedLockPrompt)};
    const auto submit=[&] {
        ops::OpRequest req; req.type=ops::OpType::RecycleDelete; req.sources={held.wstring()};
        return s.ops.Submit(req);
    };
    const auto failed=[&](uint64_t id) {
        const auto st=s.ops.FinalStatus(id);
        if (!st) return false;
        return st->phase==ops::OpPhase::Failed && st->completed_items==0 &&
            st->failed_items==1 && st->failures.size()==1 && files::exists(marker);
    };
    const auto present=[&](uint64_t id) {
        // An identified locker normally gets its own prompt. Opening details
        // from history before its notification must still let X dismiss it.
        UpdateOperationWindow(s,false);
        if (!s.ops.FinalStatus(id)->lock_owners.empty()) HandleOperationHistoryAction(s,id,0);
        else UpdateOperationWindow(s,true);
    };
    const auto click=[&] {
        return s.operationWindow && ui::FileOperationWindowTestAccess::Click(*s.operationWindow,1);
    };
    const auto hidden=[&] {
        unexpected_lock_prompts=0;
        bool reopened=false;
        const auto deadline=GetTickCount64()+850;
        Wait([&] {
            UpdateOperationWindow(s,false); UpdateOperationWindow(s,true);
            reopened |= s.operationWindow && s.operationWindow->IsVisible();
            return reopened || GetTickCount64()>=deadline;
        });
        return !reopened && unexpected_lock_prompts==0 && (!s.operationWindow || !ui::FileOperationWindowTestAccess::WindowVisible(*s.operationWindow));
    };
    const auto a=submit();
    if (!Check(Wait([&]{return failed(a);}),"recycling a locked folder reports zero deleted and one failed row")) {
        const auto st=s.ops.Status();
        printf("phase=%d active=%d auth=%d done=%llu failed=%llu rows=%zu marker=%d error=%ls\n",
               int(st.phase),int(st.active),int(st.authorization),st.completed_items,st.failed_items,st.failures.size(),
               int(files::exists(marker)),st.last_error.c_str());
        return;
    }
    present(a);
    if (!Check(click() && hidden(),"X closes failed delete through both refresh paths")) return;
    for (const POINT edge : {POINT{2,15}, POINT{20,2}}) {
        HandleOperationHistoryAction(s,a,0);
        Check(s.operationWindow && ui::FileOperationWindowTestAccess::ClickCloseEdge(*s.operationWindow,edge.x,edge.y)
              && hidden(),"painted X edge really receives a client click and stays closed");
    }
    const auto b=submit();
    if (!Check(Wait([&]{return failed(b);}),"a second independent delete fails on the same held folder")) return;
    present(b);
    if (!Check(click() && hidden(),"the new failed delete is visible and can be closed independently")) return;
    HandleOperationHistoryAction(s,a,0);
    Check(s.operationHistoryTaskId==a && click() && hidden(),
          "closing an earlier delete result does not bring back the already dismissed latest failure");
    Check(s.ops.Status().task_id==b && files::exists(marker),"closing neither retries the delete nor changes the source");
}
}
int wmain(int argc, wchar_t** argv) {
    const auto name = L"PulsePartialCopy-" + std::to_wstring(GetCurrentProcessId());
    const auto desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop) || FAILED(OleInitialize(nullptr))) return 2;
    const auto root = files::absolute(files::path(L"bench_data") /
        (name + L"-" + std::to_wstring(GetTickCount64())));
    if (!files::create_directory(root)) return 2;
    SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", root.c_str());
    l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    auto state = std::make_unique<AppState>();
    auto& s = *state;
    s.isolatedTest = true;
    s.appPrefs.persist = s.searchHistory.persist = s.ctxMenuPrefs.persist = s.places.persist = false;
    s.hwnd = CreateWindowW(L"STATIC", L"isolated copy test", WS_POPUP, 0, 0, 900, 600,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!s.hwnd) return 2;
    SetWindowLongPtrW(s.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&s));
    s.ops.Start([] {});
    s.ops.SetUiWindow(s.hwnd);
    if (argc >= 2 && wcscmp(argv[1], L"--failed-delete") == 0) RunFailedDelete(s,root,argc==3 && wcscmp(argv[2], L"--known-owner")==0);
    else Run(s, root);
    s.ops.Stop();
    s.operationWindow.reset();
    DestroyWindow(s.hwnd); s.hwnd = nullptr;
    state.reset();
    OleUninitialize();
    std::error_code error;
    files::remove_all(root, error);
    Check(!error, "isolated filesystem fixture cleaned");
    printf("failures=%d\n", failures);
    return failures != 0;
}
