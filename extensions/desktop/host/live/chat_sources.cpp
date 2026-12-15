// chat_sources.cpp - see chat_sources.h.
#include "host/live/chat_sources.h"

#include <ole2.h>
#include <tlhelp32.h>
#include <uiautomation.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>

namespace pulse::desktop::live {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kSettleMs = 300;         // after a wake, let the app finish updating its rows
constexpr ULONGLONG kMinGapMs = 1000;    // a burst of list changes is read at most once a second
constexpr DWORD kPopupRetryMs = 700;     // a popup whose text is still loading is read once more
constexpr ULONGLONG kPopupKeepMs = 30000;
constexpr ULONGLONG kProcessListMs = 10000;

std::wstring ProcessPath(DWORD pid) {
    std::wstring out;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD n = ARRAYSIZE(buf);
        if (QueryFullProcessImageNameW(p, 0, buf, &n)) out.assign(buf, n);
        CloseHandle(p);
    }
    return out;
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool IsWeChatExe(const std::wstring& name) { return _wcsicmp(name.c_str(), L"Weixin.exe") == 0 || _wcsicmp(name.c_str(), L"WeChat.exe") == 0; }
bool IsFeishuExe(const std::wstring& name) { return _wcsicmp(name.c_str(), L"Feishu.exe") == 0 || _wcsicmp(name.c_str(), L"Lark.exe") == 0; }

// Process ids of the running WeChat and Feishu (listed again at most every 10 s, or when asked).
struct Processes {
    std::map<DWORD, std::wstring> wechat, feishu;
    ULONGLONG listed = 0;

    void Refresh(bool force) {
        const ULONGLONG now = GetTickCount64();
        if (!force && listed && now - listed < kProcessListMs) return;
        listed = now;
        wechat.clear();
        feishu.clear();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return;
        PROCESSENTRY32W pe{sizeof(pe)};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (IsWeChatExe(pe.szExeFile)) wechat[pe.th32ProcessID] = ProcessPath(pe.th32ProcessID);
            else if (IsFeishuExe(pe.szExeFile)) feishu[pe.th32ProcessID] = ProcessPath(pe.th32ProcessID);
        }
        CloseHandle(snap);
    }
};

// WeChat's main window: a top-level, unowned Qt window of its process (shown, minimised or hidden in the tray).
HWND FindWeChatMain(const std::map<DWORD, std::wstring>& pids, DWORD& pid_out) {
    struct Ctx {
        const std::map<DWORD, std::wstring>* pids;
        HWND best = nullptr;
        DWORD pid = 0;
        int score = 0;
    } ctx{&pids};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!c->pids->count(pid) || GetWindow(h, GW_OWNER)) return TRUE;
            if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, ARRAYSIZE(cls));
            if (!wcsstr(cls, L"QWindowIcon") && wcscmp(cls, L"WeChatMainWndForPC") != 0) return TRUE;
            wchar_t title[32]{};
            InternalGetWindowText(h, title, ARRAYSIZE(title));   // sends no message
            RECT r{};
            GetWindowRect(h, &r);
            int score = 1;
            if (wcscmp(title, L"微信") == 0 || _wcsicmp(title, L"WeChat") == 0 || _wcsicmp(title, L"Weixin") == 0) score += 4;
            if (IsWindowVisible(h)) score += 2;
            if (r.right - r.left >= 600 && r.bottom - r.top >= 400) score += 2;
            if (score > c->score) {
                c->score = score;
                c->best = h;
                c->pid = pid;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    pid_out = ctx.pid;
    return ctx.score >= 3 ? ctx.best : nullptr;
}

// UI Automation callbacks only wake the reader; the reads stay on its thread.
class Changes : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                    IUIAutomationPropertyChangedEventHandler,
                                                    IUIAutomationStructureChangedEventHandler> {
public:
    Changes(HANDLE wake, std::shared_ptr<ChatReader::State> state) : state_(std::move(state)) {
        DuplicateHandle(GetCurrentProcess(), wake, GetCurrentProcess(), &wake_, 0, FALSE, DUPLICATE_SAME_ACCESS);
    }
    ~Changes() override {
        if (wake_) CloseHandle(wake_);
    }
    HRESULT STDMETHODCALLTYPE HandlePropertyChangedEvent(IUIAutomationElement*, PROPERTYID, VARIANT) noexcept override {
        MarkDue();
        if (wake_) SetEvent(wake_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE HandleStructureChangedEvent(IUIAutomationElement*, StructureChangeType, SAFEARRAY*) noexcept override {
        MarkDue();
        if (wake_) SetEvent(wake_);
        return S_OK;
    }

private:
    void MarkDue() noexcept;
    HANDLE wake_ = nullptr;
    std::shared_ptr<ChatReader::State> state_;
};

std::vector<std::wstring> CachedNames(IUIAutomationElementArray* all, int limit) {
    std::vector<std::wstring> out;
    int n = 0;
    if (!all || FAILED(all->get_Length(&n))) return out;
    for (int i = 0; i < n && i < limit; ++i) {
        ComPtr<IUIAutomationElement> e;
        BSTR name = nullptr;
        if (SUCCEEDED(all->GetElement(i, &e)) && e && SUCCEEDED(e->get_CachedName(&name)) && name) out.emplace_back(name, SysStringLen(name));
        SysFreeString(name);
    }
    return out;
}

} // namespace

struct ChatReader::State {
    HWND notify = nullptr;
    UINT msg = 0;
    HANDLE wake = nullptr;        // auto-reset: WakeWeChat, OnWindowShown, UI Automation events
    std::atomic<bool> stop{false};
    std::mutex lock;
    ChatBatch ready;
    bool ready_posted = false;
    std::vector<HWND> shown;      // windows shown since the reader last looked (Feishu popups among them?)
    std::atomic<bool> wechat_due{true};
    std::thread worker;

    ~State() {
        if (wake) CloseHandle(wake);
    }
    void Post(ChatBatch&& batch) {
        {
            std::lock_guard<std::mutex> guard(lock);
            if (batch.wechat_read) {
                ready.wechat_read = true;
                ready.wechat_exe = std::move(batch.wechat_exe);
                ready.wechat_rows = std::move(batch.wechat_rows);
            }
            if (!batch.feishu_popups.empty()) {
                ready.feishu_exe = std::move(batch.feishu_exe);
                for (auto& p : batch.feishu_popups) ready.feishu_popups.push_back(std::move(p));
                if (ready.feishu_popups.size() > 16) ready.feishu_popups.erase(ready.feishu_popups.begin(), ready.feishu_popups.end() - 16);
            }
            if (ready_posted) return;
            ready_posted = true;
        }
        if (notify) PostMessageW(notify, msg, 0, 0);
    }
};

namespace {

void Changes::MarkDue() noexcept {
    if (state_) state_->wechat_due.store(true);
}

class Runner {
public:
    explicit Runner(std::shared_ptr<ChatReader::State> state) : state_(std::move(state)) {}

    void Run() {
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia_)))) return;
        changes_ = Microsoft::WRL::Make<Changes>(state_->wake, state_);
        VARIANT v{};
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(L"mmui::ChatSessionCell");
        uia_->CreatePropertyCondition(UIA_ClassNamePropertyId, v, &cells_);
        VariantClear(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(L"mmui::ChatSessionList");
        uia_->CreatePropertyCondition(UIA_ClassNamePropertyId, v, &list_cond_);
        VariantClear(&v);
        v.vt = VT_I4;
        v.lVal = UIA_TextControlTypeId;
        uia_->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &texts_);
        uia_->CreateCacheRequest(&cache_);
        if (!cells_ || !list_cond_ || !texts_ || !cache_) return;
        cache_->AddProperty(UIA_NamePropertyId);

        // Shown windows (Feishu's popups) and foreground changes (leaving WeChat) arrive on this thread.
        t_runner = this;
        HWINEVENTHOOK show = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, &Runner::OnEvent, 0, 0,
                                             WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        HWINEVENTHOOK fg = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, &Runner::OnEvent, 0, 0,
                                           WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        while (!state_->stop.load()) {
            if (MsgWaitForMultipleObjects(1, &state_->wake, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
                Pump();
                continue;
            }
            if (state_->stop.load()) break;
            // Settle: let the app finish its update, and fold the burst of events it raises into one read.
            const ULONGLONG since = GetTickCount64() - last_read_;
            DWORD settle = kSettleMs;
            if (since < kMinGapMs) settle = std::max<DWORD>(settle, static_cast<DWORD>(kMinGapMs - since));
            PumpFor(settle);
            if (state_->stop.load()) break;
            ResetEvent(state_->wake);
            ChatBatch batch;
            ReadPopups(batch);
            if (state_->wechat_due.exchange(false)) ReadWeChat(batch);
            last_read_ = GetTickCount64();
            if (batch.wechat_read || !batch.feishu_popups.empty()) state_->Post(std::move(batch));
        }
        if (show) UnhookWinEvent(show);
        if (fg) UnhookWinEvent(fg);
        if (wechat_hook_) UnhookWinEvent(wechat_hook_);
        t_runner = nullptr;
        Unwatch();
    }

private:
    static inline thread_local Runner* t_runner = nullptr;

    void Pump() {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    }
    void PumpFor(DWORD ms) {
        const ULONGLONG until = GetTickCount64() + ms;
        for (ULONGLONG now = GetTickCount64(); now < until && !state_->stop.load(); now = GetTickCount64()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(until - now), QS_ALLINPUT);
            Pump();
        }
    }

    static void CALLBACK OnEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG obj, LONG child, DWORD, DWORD) {
        Runner* self = t_runner;
        if (!self || !hwnd) return;
        if (event >= EVENT_OBJECT_NAMECHANGE && event <= EVENT_OBJECT_VALUECHANGE) {
            // WeChat's own accessibility events (its Qt objects): its list may have changed. While it is in front
            // they mostly come from typing; leaving it reads anyway.
            if (obj > 0 && !self->wechat_front_) {
                self->state_->wechat_due.store(true);
                SetEvent(self->state_->wake);
            }
            return;
        }
        if (obj != OBJID_WINDOW || child != CHILDID_SELF) return;
        if (event == EVENT_SYSTEM_FOREGROUND) {
            // Leaving WeChat (or coming to it): what the user read there shows in its list.
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            const bool wechat = self->procs_.wechat.count(pid) != 0;
            if (wechat || self->wechat_front_) {
                self->state_->wechat_due.store(true);
                SetEvent(self->state_->wake);
            }
            self->wechat_front_ = wechat;
            return;
        }
        // Shown: an untitled top-level Chromium window may be Feishu's popup; the reader looks at it.
        wchar_t cls[24]{}, title[2]{};
        if (GetAncestor(hwnd, GA_ROOT) != hwnd || GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0 ||
            wcscmp(cls, L"Chrome_WidgetWin_1") != 0 || InternalGetWindowText(hwnd, title, 2) > 0)
            return;
        {
            std::lock_guard<std::mutex> guard(self->state_->lock);
            if (self->state_->shown.size() < 32) self->state_->shown.push_back(hwnd);
        }
        SetEvent(self->state_->wake);
    }

    void Unwatch() {
        if (watched_ && uia_) {
            if (!IsHungAppWindow(watched_hwnd_)) uia_->RemoveAllEventHandlers();
        }
        watched_.Reset();
        watched_hwnd_ = nullptr;
    }

    // Name and structure changes under WeChat's chat list wake the reader (only the list: not its open chat).
    void Watch(HWND main, IUIAutomationElement* root) {
        if (watched_ && watched_hwnd_ == main) return;
        Unwatch();
        ComPtr<IUIAutomationElement> list;
        if (FAILED(root->FindFirst(TreeScope_Descendants, list_cond_.Get(), &list)) || !list) return;
        PROPERTYID name = UIA_NamePropertyId;
        uia_->AddPropertyChangedEventHandlerNativeArray(list.Get(), TreeScope_Subtree, nullptr, changes_.Get(), &name, 1);
        uia_->AddStructureChangedEventHandler(list.Get(), TreeScope_Subtree, nullptr, changes_.Get());
        watched_ = list;
        watched_hwnd_ = main;
    }

    void ReadWeChat(ChatBatch& batch) {
        procs_.Refresh(false);
        if (procs_.wechat.empty()) procs_.Refresh(true);
        DWORD pid = 0;
        HWND main = procs_.wechat.empty() ? nullptr : FindWeChatMain(procs_.wechat, pid);
        if (!main) {
            if (watched_) Unwatch();
            if (wechat_hook_) UnhookWinEvent(wechat_hook_);
            wechat_hook_ = nullptr;
            wechat_hook_pid_ = 0;
            held_.clear();
            if (published_any_) {   // WeChat ended: its rows are gone
                published_any_ = false;
                last_rows_.clear();
                batch.wechat_read = true;
            }
            return;
        }
        // Avoid synchronous UIA traversal during tray activation and interaction.
        // The foreground hook schedules a fresh read when the user switches away.
        DWORD active_pid = 0;
        if (HWND active = GetForegroundWindow()) GetWindowThreadProcessId(active, &active_pid);
        if (active_pid == pid || IsHungAppWindow(main)) return;
        if (pid != wechat_hook_pid_) {
            if (wechat_hook_) UnhookWinEvent(wechat_hook_);
            wechat_hook_ = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_VALUECHANGE, nullptr, &Runner::OnEvent, pid, 0,
                                           WINEVENT_OUTOFCONTEXT);
            wechat_hook_pid_ = pid;
        }
        std::vector<std::wstring> names;
        ComPtr<IUIAutomationElement> root;
        ComPtr<IUIAutomationElementArray> all;
        if (SUCCEEDED(uia_->ElementFromHandle(main, &root)) && root &&
            SUCCEEDED(root->FindAllBuildCache(TreeScope_Descendants, cells_.Get(), cache_.Get(), &all)) && all) {
            names = CachedNames(all.Get(), 64);
            if (!names.empty()) {
                Watch(main, root.Get());
                held_.clear();
                int n = 0;
                all->get_Length(&n);
                for (int i = 0; i < n && i < 64; ++i) {
                    ComPtr<IUIAutomationElement> e;
                    if (SUCCEEDED(all->GetElement(i, &e)) && e) held_.push_back(e);
                }
            }
        }
        if (names.empty()) {
            // Closed to the tray, the window's rows leave the tree; the rows held from when it was shown still read.
            for (auto it = held_.begin(); it != held_.end();) {
                ComPtr<IUIAutomationElement> fresh;
                BSTR name = nullptr;
                if (SUCCEEDED((*it)->BuildUpdatedCache(cache_.Get(), &fresh)) && fresh && SUCCEEDED(fresh->get_CachedName(&name)) && name) {
                    names.emplace_back(name, SysStringLen(name));
                    SysFreeString(name);
                    ++it;
                } else {
                    SysFreeString(name);
                    it = held_.erase(it);
                }
            }
        }
        if (names.empty()) return;   // not readable now: what was published stands
        std::vector<ChatRow> rows;
        for (const auto& n : names) {
            ChatRow r = ParseWeChatCell(n);
            if (r.chat.empty()) continue;
            if (std::any_of(rows.begin(), rows.end(), [&](const ChatRow& o) { return o.chat == r.chat; })) continue;
            rows.push_back(std::move(r));
        }
        const bool same = published_any_ && rows.size() == last_rows_.size() &&
                          std::equal(rows.begin(), rows.end(), last_rows_.begin(), [](const ChatRow& a, const ChatRow& b) {
                              return a.chat == b.chat && a.summary == b.summary && a.unread == b.unread && a.muted == b.muted;
                          });
        if (same) return;
        last_rows_ = rows;
        published_any_ = true;
        batch.wechat_read = true;
        batch.wechat_exe = procs_.wechat[pid];
        batch.wechat_rows = std::move(rows);
    }

    void ReadPopups(ChatBatch& batch) {
        std::vector<HWND> shown;
        {
            std::lock_guard<std::mutex> guard(state_->lock);
            shown.swap(state_->shown);
        }
        const ULONGLONG now = GetTickCount64();
        std::erase_if(popups_seen_, [&](const auto& kv) { return now - kv.second > kPopupKeepMs; });
        for (HWND h : shown) {
            if (!IsWindow(h) || !IsWindowVisible(h) || IsHungAppWindow(h)) continue;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            procs_.Refresh(false);
            if (!procs_.feishu.count(pid)) procs_.Refresh(true);
            const auto proc = procs_.feishu.find(pid);
            if (proc == procs_.feishu.end()) continue;
            RECT r{};
            GetWindowRect(h, &r);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
            wchar_t cls[64]{}, title[2]{};
            GetClassNameW(h, cls, ARRAYSIZE(cls));
            const bool titled = InternalGetWindowText(h, title, 2) > 0;
            if (!IsFeishuPopupRect(r, mi.rcWork, static_cast<float>(GetDpiForWindow(h)) / 96.0f, wcscmp(cls, L"Chrome_WidgetWin_1") == 0, titled))
                continue;
            ChatPopup p;
            for (int attempt = 0; attempt < 2 && p.sender.empty(); ++attempt) {
                if (attempt) Sleep(kPopupRetryMs);
                ComPtr<IUIAutomationElement> root;
                ComPtr<IUIAutomationElementArray> all;
                if (SUCCEEDED(uia_->ElementFromHandle(h, &root)) && root &&
                    SUCCEEDED(root->FindAllBuildCache(TreeScope_Descendants, texts_.Get(), cache_.Get(), &all)) && all)
                    p = ParseFeishuPopup(CachedNames(all.Get(), 16));
                if (p.message.empty()) p.sender.clear();
            }
            if (p.sender.empty()) continue;
            const std::wstring key = p.sender + L"\n" + p.message;
            if (popups_seen_.count(key)) continue;   // the same popup shown again (or re-laid out)
            popups_seen_[key] = now;
            batch.feishu_exe = proc->second;
            batch.feishu_popups.push_back(std::move(p));
        }
    }

    std::shared_ptr<ChatReader::State> state_;
    ComPtr<IUIAutomation> uia_;
    ComPtr<IUIAutomationCondition> cells_, list_cond_, texts_;
    ComPtr<IUIAutomationCacheRequest> cache_;
    ComPtr<Changes> changes_;
    ComPtr<IUIAutomationElement> watched_;
    HWND watched_hwnd_ = nullptr;
    std::vector<ComPtr<IUIAutomationElement>> held_;
    std::vector<ChatRow> last_rows_;
    bool published_any_ = false;
    Processes procs_;
    std::map<std::wstring, ULONGLONG> popups_seen_;
    ULONGLONG last_read_ = 0;
    bool wechat_front_ = false;
    HWINEVENTHOOK wechat_hook_ = nullptr;   // WeChat's name/value changes (its pid only)
    DWORD wechat_hook_pid_ = 0;
};

} // namespace

void ChatReader::Start(HWND notify, UINT msg) {
    if (state_) return;
    state_ = std::make_shared<State>();
    state_->notify = notify;
    state_->msg = msg;
    state_->wake = CreateEventW(nullptr, TRUE, TRUE, nullptr);   // set: the first round reads WeChat's list
    state_->worker = std::thread([state = state_] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
        Runner(state).Run();
        CoUninitialize();
    });
}

void ChatReader::Stop() noexcept {
    if (!state_) return;
    state_->stop.store(true);
    if (state_->wake) SetEvent(state_->wake);
    if (state_->worker.joinable()) state_->worker.join();
    state_.reset();
}

void ChatReader::WakeWeChat() noexcept {
    if (!state_ || !state_->wake) return;
    state_->wechat_due.store(true);
    SetEvent(state_->wake);
}

ChatBatch ChatReader::TakeBatch() {
    ChatBatch out;
    if (!state_) return out;
    std::lock_guard<std::mutex> guard(state_->lock);
    out = std::move(state_->ready);
    state_->ready = {};
    state_->ready_posted = false;
    return out;
}

} // namespace pulse::desktop::live
