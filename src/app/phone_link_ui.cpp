#include "phone_link_ui.h"

#ifdef PULSE_WITH_PHONE_LINK

#include "app_internal.h"
#include "app_hosted_edit.h"
#include "phone_link_client.h"
#include "phone_link_ui_model.h"
#include "session.h"
#include "shell_tag_menu.h"
#include "../common/utf8_file.h"
#include "../common/windows_compat.h"
#include "../ui/edit_host.h"
#include "../ui/settings_page_ids.h"
#include "../ui/ui_renderer.h"

#include <shobjidl.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace pulse {
namespace {

using I = l10n::StringId;
using namespace phone_link::ui_model;
using phone_link::Client;
using phone_link::Reply;

std::wstring T(I id) { return l10n::Get(id); }
std::wstring ErrorText(const std::wstring& error) {
    if (error == L"helper_missing") return T(I::PhoneLinkComponentMissing);
    if (error == L"protocol_error" || error == L"peer_rejected" || error == L"invalid_command")
        return T(I::PhoneLinkComponentProtocol);
    if (error.empty() || error == L"invalid_options" || error == L"helper_start_failed" ||
        error == L"helper_unavailable" || error == L"request_timed_out" ||
        error == L"cancelled" || error == L"pipe_error")
        return T(I::PhoneLinkComponentUnavailable);
    return l10n::HantText(error);
}

using AfterReply = std::function<void(AppState&, const Value&, bool)>;

struct Completion {
    Reply reply;
    AfterReply after;
    bool snapshot = false;
};
struct Inbox {
    std::mutex lock;
    std::vector<Completion> ready;
};

enum class TextMode { None, Clipboard, History, Compose };

struct SettingsPageState {
    HWND window = nullptr, editor = nullptr;
    RECT editor_rect{};
    TaskKey selected;
    std::shared_ptr<const std::vector<std::string>> qr;
    std::string drawn_pair;
    std::wstring text;
    TextMode text_mode = TextMode::None;
    UINT_PTR qr_snapshot = 0;
    bool pairing_requested = false;
    bool focus_editor = false;

    void ClearText() {
        if (editor) DestroyWindow(std::exchange(editor, nullptr));
        text_mode = TextMode::None;
        text.clear();
        focus_editor = false;
        editor_rect = {};
    }
};

// A generation owns its mailbox. Worker callbacks never retain an AppState,
// window pointer, HWND or UI-owned result object.
struct Runtime {
    std::shared_ptr<Client> client;
    std::shared_ptr<Inbox> inbox;
    std::jthread stopping;
    std::atomic_bool stopped = true;
    Snapshot snapshot;
    bool polling = false, command_pending = false, requested = false;
    bool close_pair_when_idle = false;
    bool opened_lan_settings = false;
    ULONGLONG next_poll = 0, next_start = 0;
    UINT_PTR snapshot_serial = 0;
    std::wstring transport_error, operation_error;
    SettingsPageState page;
    UINT_PTR page_serial = 0;
    TaskKey offer_notice;
    bool tray_offer = false;
    UINT_PTR offer_serial = 0;
    std::string notice_session;
    std::set<std::string> noticed;
    ULONGLONG next_notice = 0;

    ~Runtime() {
        if (stopping.joinable()) stopping.join();
    }

    bool BindPage(HWND window) {
        if (window == page.window) return false;
        if (page.pairing_requested) close_pair_when_idle = true;
        page.ClearText();
        const HWND previous = page.window;
        page = {};
        page.window = window;
        ++page_serial;
        if (previous) InvalidateRect(previous, nullptr, FALSE);
        return true;
    }

    bool Send(Value command, AfterReply after = {}, bool poll = false) {
        if (!client || !inbox || (poll ? polling : command_pending)) return false;
        auto target = inbox;
        if (!client->Request(json::Serialize(command), [target, after = std::move(after), poll](Reply reply) mutable {
                const std::lock_guard lock(target->lock);
                target->ready.push_back({std::move(reply), std::move(after), poll});
            })) return false;
        if (poll) polling = true;
        else command_pending = true;
        return true;
    }

    void Start(const phone_link::Options& options) {
        if (client || !stopped.load()) return;
        if (stopping.joinable()) stopping.join();
        auto next = std::make_shared<Client>();
        if (!next->Start(options)) {
            transport_error = T(I::PhoneLinkComponentUnavailable);
            next_start = GetTickCount64() + 4000;
            return;
        }
        client = std::move(next);
        inbox = std::make_shared<Inbox>();
        next_poll = 0;
        transport_error.clear();
    }

    void Stop(bool synchronous) {
        BindPage(nullptr);
        inbox.reset();
        snapshot = {};
        transport_error.clear();
        operation_error.clear();
        polling = command_pending = requested = false;
        close_pair_when_idle = false;
        next_poll = next_start = 0;
        offer_notice = {};
        tray_offer = false;
        notice_session.clear();
        noticed.clear();
        next_notice = 0;
        auto previous = std::exchange(client, {});
        if (previous && synchronous) previous->Stop(true);
        if (previous && !synchronous) {
            stopped.store(false);
            stopping = std::jthread([this, previous = std::move(previous)] {
                previous->Stop(true);
                stopped.store(true);
            });
        }
        if (synchronous && stopping.joinable()) stopping.join();
    }

    bool Pump(AppState& s) {
        if (!inbox) return false;
        const auto generation = inbox;
        std::vector<Completion> ready;
        {
            const std::lock_guard lock(generation->lock);
            ready.swap(generation->ready);
        }
        for (auto& done : ready) {
            if (generation != inbox) break;
            Value data;
            const bool valid = !done.reply.ok || (json::Parse(done.reply.data_json, data) && data.is_object());
            const bool ok = done.reply.ok && valid;
            if (done.snapshot) {
                polling = false;
                ++snapshot_serial;
                if (ok) {
                    snapshot.Set(std::move(data));
                    transport_error.clear();
                } else {
                    snapshot = {};
                    transport_error = ErrorText(valid ? done.reply.error : L"protocol_error");
                }
                continue;
            }
            command_pending = false;
            operation_error = ok ? std::wstring{} : ErrorText(valid ? done.reply.error : L"protocol_error");
            next_poll = 0;
            if (done.after) done.after(s, data, ok);
            if (!ok) s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkCommandFailed), operation_error);
        }
        return !ready.empty();
    }
};

Runtime& Link() {
    static Runtime runtime;
    return runtime;
}

bool IsolatedAllowed(const AppState& s) {
    if (!s.isolatedTest) return true;
    wchar_t marker[2]{};
    return GetEnvironmentVariableW(L"PULSE_PHONE_LINK_TEST", marker, ARRAYSIZE(marker)) == 1 && marker[0] == L'1';
}

std::filesystem::path FixtureRoot() {
    std::wstring path(32768, L'\0');
    const auto length = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    std::filesystem::path root(path);
    return root.is_absolute() ? std::move(root) : std::filesystem::path{};
}

std::wstring ModuleDirectory() {
    std::wstring full(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, full.data(), static_cast<DWORD>(full.size()));
    if (!size || size >= full.size()) return {};
    full.resize(size);
    return std::filesystem::path(full).parent_path().wstring();
}

std::wstring LanReviewAddress(const AppState& s) {
    if (!s.isolatedTest || !IsolatedAllowed(s)) return {};
    wchar_t address[16]{};
    const DWORD length = GetEnvironmentVariableW(L"PULSE_PHONE_LINK_LAN", address, ARRAYSIZE(address));
    return length && length < ARRAYSIZE(address) ? std::wstring(address, length) : std::wstring{};
}

std::wstring BorrowedReviewState(const AppState& s) {
    if (LanReviewAddress(s).empty()) return {};
    std::wstring path(32768, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"PULSE_PHONE_LINK_BORROW_STATE", path.data(),
                                                  static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return path;
}

phone_link::Options MakeOptions(const AppState& s) {
    phone_link::Options options;
    const auto directory = ModuleDirectory();
    if (!directory.empty()) options.helper_path = directory + L"\\Pulse.Link.exe";
    options.clipboard_at_start = s.appPrefs.phone_link_clipboard_enabled;
    options.isolated = s.isolatedTest;
    if (options.isolated) {
        options.bind = LanReviewAddress(s);
        options.lan_test = !options.bind.empty();
        options.borrowed_state = BorrowedReviewState(s);
        if (const auto root = FixtureRoot(); !root.empty())
            options.state_dir = (root / (!options.borrowed_state.empty() ? L"PhoneLinkReconnect"
                : options.lan_test ? L"PhoneLinkLan" : L"PhoneLink")).wstring();
        if (!options.lan_test) options.bind = L"127.0.0.1";
        options.port = !options.borrowed_state.empty() ? 39537 : options.lan_test ? 39638 : 39637;
    } else {
        options.require_existing_state = !s.appPrefs.phone_link_existing_state.empty();
        if (options.require_existing_state) options.state_dir = s.appPrefs.phone_link_existing_state;
        else if (const auto data_directory = app::GetPulseDataDir(); !data_directory.empty())
            options.state_dir = data_directory + L"\\PhoneLink";
    }
    return options;
}

std::wstring ConnectionText(const AppState& s) {
    const auto& link = Link();
    if (!s.appPrefs.phone_link_enabled) return T(I::PhoneLinkDisabled);
    if (!link.transport_error.empty()) return link.transport_error;
    const auto& snapshot = link.snapshot.value;
    if (snapshot.is_null()) return T(I::PhoneLinkStarting);
    if (snapshot.get_bool("connected")) {
        const auto peer = Text(snapshot, "peer");
        return T(I::PhoneLinkConnected) + (peer.empty() ? L"" : L" · " + peer);
    }
    if (const auto title = Text(Field(snapshot, "issue"), "title"); !title.empty()) return l10n::HantText(title);
    return T(I::PhoneLinkDisconnected);
}

std::wstring Labeled(I label, const std::wstring& body) {
    return T(label) + L"  " + body;
}

I ClipboardState(const Value& clip) {
    if (!clip.get_bool("on")) return I::PhoneLinkClipboardPaused;
    if (!clip.get_bool("syncAvailable")) return I::PhoneLinkClipboardUnavailable;
    const auto state = clip.get_string("writeState");
    if (state == "received") return I::PhoneLinkClipboardReceived;
    if (state == "written") return I::PhoneLinkClipboardWritten;
    if (state == "kept_files") return I::PhoneLinkClipboardKeptFiles;
    if (state == "kept_protected") return I::PhoneLinkClipboardKeptProtected;
    if (state == "write_failed") return I::PhoneLinkClipboardWriteFailed;
    if (state == "copied") return I::PhoneLinkClipboardCopied;
    return I::PhoneLinkClipboardReady;
}

I FileState(std::string_view state) {
    if (state == "queued") return I::PhoneLinkQueued;
    if (state == "offered") return I::PhoneLinkOffered;
    if (state == "waiting") return I::PhoneLinkWaiting;
    if (state == "connecting") return I::PhoneLinkConnecting;
    if (state == "transferring") return I::PhoneLinkTransferring;
    if (state == "verifying") return I::PhoneLinkVerifying;
    if (state == "completed") return I::PhoneLinkCompleted;
    if (state == "rejected") return I::PhoneLinkRejected;
    if (state == "cancelled") return I::PhoneLinkCancelled;
    if (state == "unconfirmed") return I::PhoneLinkUnconfirmed;
    return I::PhoneLinkFailed;
}

I ScoreState(const Value& score) {
    if (!score.get_bool("supported", true)) return I::PhoneLinkScoreUnsupported;
    const auto state = score.get_string("state");
    if (state == "waiting") return I::PhoneLinkScoreWaiting;
    if (state != "streaming") return I::PhoneLinkScoreIdle;
    return score.get_string("capture") == "live" ? I::PhoneLinkScoreStreaming : I::PhoneLinkScorePaused;
}

bool Mutate(Value cmd, AfterReply after = {}) {
    auto& link = Link();
    if (link.Send(std::move(cmd), std::move(after))) {
        link.operation_error.clear();
        return true;
    }
    link.operation_error = T(I::PhoneLinkCommandBusy);
    return false;
}

bool Confirm(HWND owner, I text) {
    return MessageBoxW(owner, T(text).c_str(), T(I::PhoneLinkSettings).c_str(),
                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
}

std::wstring PickPath(HWND owner, bool folder, const std::wstring& name = {}) {
    IFileDialog* dialog = nullptr;
    const CLSID& clsid = folder ? CLSID_FileOpenDialog : CLSID_FileSaveDialog;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return {};
    const auto title = T(folder ? I::PhoneLinkIdentityChoose : I::PhoneLinkFileAccept);
    dialog->SetTitle(title.c_str());
    FILEOPENDIALOGOPTIONS flags{};
    if (SUCCEEDED(dialog->GetOptions(&flags))) {
        flags |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
        if (folder) flags |= FOS_PICKFOLDERS;
        else flags &= ~FOS_OVERWRITEPROMPT;
        dialog->SetOptions(flags);
    }
    if (!name.empty()) dialog->SetFileName(name.c_str());
    std::wstring path;
    if (SUCCEEDED(dialog->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR raw = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) && raw) path = raw;
            CoTaskMemFree(raw);
            item->Release();
        }
    }
    dialog->Release();
    return path;
}

using Action = ui::PhoneLinkAction;
using Row = ui::PhoneLinkRowView;
using Section = ui::PhoneLinkSectionView;
using Button = ui::PhoneLinkButtonView;

bool SettingsVisible(AppState& s) {
    return IsSettingsTab(ActiveTab(s)) && s.settings.page() == ui::kSettingsPagePhoneLink &&
           s.settingsSearchQuery.empty();
}

void OpenPhoneLinkSettings(AppState& s) {
    if (s.hwndSettingsSearchEdit) {
        SetWindowTextW(s.hwndSettingsSearchEdit, L"");
        ShowWindow(s.hwndSettingsSearchEdit, SW_HIDE);
    }
    s.settingsSearchQuery.clear();
    OpenSettingsTab(s, ui::kSettingsPagePhoneLink);
    Link().BindPage(s.hwnd);
    Link().requested = true;
}

bool SavePhoneLinkSettings(AppState& s) {
    if (!s.isolatedTest && s.appPrefs.Save()) return true;
    if (s.isolatedTest) {
        const auto root = FixtureRoot();
        if (!root.empty() && pulse::WriteUtf8FileAtomic((root / L"app.json").wstring(), s.appPrefs.ToJson()))
            return true;
    }
    Link().operation_error = T(I::PhoneLinkSaveError);
    s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkCommandFailed), Link().operation_error);
    return false;
}

Button MakeButton(Action action, I label, bool enabled = true) {
    return {action, T(label), enabled};
}

Row& AddCard(Section& section, std::wstring title, std::wstring detail = {}) {
    auto& row = section.rows.emplace_back();
    row.title = std::move(title);
    row.detail = std::move(detail);
    return row;
}

void AddSwitch(Section& section, I title, Action action, bool checked, bool enabled, std::wstring detail = {}) {
    auto& row = AddCard(section, T(title), std::move(detail));
    row.kind = Row::Kind::Switch;
    row.toggle = action;
    row.checked = checked;
    row.enabled = enabled;
}

void AddText(Section& section, I title, bool compose, bool can_send) {
    auto& row = AddCard(section, T(title));
    row.kind = Row::Kind::Text;
    if (compose) row.buttons.push_back(MakeButton(Action::SendMessage, I::PhoneLinkMessageSend, can_send));
    row.buttons.push_back(MakeButton(Action::CloseText, I::PhoneLinkClose));
}

std::wstring TransferSummary(const Task& task, bool selected) {
    auto line = T(task.receive ? I::PhoneLinkFileReceive : I::PhoneLinkFileSend) + L" · " + T(FileState(task.state));
    if (task.size > 0 && !Terminal(task.state)) {
        const int percent = static_cast<int>(std::clamp(100.0 * task.bytes / task.size, 0.0, 100.0));
        line += L" · " + std::to_wstring(percent) + L"%";
    }
    if (selected && !task.detail.empty()) line += L"\r\n" + l10n::HantText(task.detail);
    return line;
}

ui::PhoneLinkSettingsView BuildPhoneLinkSettings(AppState& s) {
    const auto& link = Link();
    const auto& snapshot = link.snapshot.value;
    const SettingsPageState empty;
    const auto& page = link.page.window == s.hwnd ? link.page : empty;
    const auto& clip = Field(snapshot, "clipboard");
    const bool enabled = s.appPrefs.phone_link_enabled;
    const bool ready = enabled && snapshot.get_bool("serverReady");
    const bool free = ready && !link.command_pending;
    const bool connected = ready && snapshot.get_bool("connected");
    const bool trusted = snapshot.get_bool("trusted");
    const bool pair_open = Field(snapshot, "pair").get_bool("open") || page.qr;
    const bool clip_on = clip.get_bool("on");
    const bool can_view = free && clip_on && clip.get_bool("canCopy");
    const auto& pending = Field(snapshot, "pending");
    const auto existing = s.isolatedTest ? BorrowedReviewState(s) : s.appPrefs.phone_link_existing_state;

    ui::PhoneLinkSettingsView view;
    auto& general = view.sections.emplace_back();
    AddSwitch(general, I::PhoneLinkEnabled, Action::Enable, enabled, link.stopped.load(), ConnectionText(s));
    AddSwitch(general, I::PhoneLinkAtSignIn, Action::StartAtSignIn, s.appPrefs.phone_link_at_sign_in, enabled);

    auto& pairing = view.sections.emplace_back();
    pairing.title = T(I::PhoneLinkPairingSection);
    auto& identity = AddCard(pairing, T(I::PhoneLinkIdentity),
                             existing.empty() ? T(I::PhoneLinkIdentityDefault) : existing);
    if (!s.isolatedTest) {
        const bool change_identity = !enabled && link.stopped.load();
        identity.buttons.push_back(MakeButton(Action::ChooseIdentity, I::PhoneLinkIdentityChoose, change_identity));
        if (!existing.empty())
            identity.buttons.push_back(MakeButton(Action::ResetIdentity, I::PhoneLinkIdentityReset, change_identity));
    }
    auto address = Text(snapshot, "address");
    auto fingerprint = Text(snapshot, "fingerprint");
    if (ready && (trusted || !address.empty() || !fingerprint.empty())) {
        std::wstring detail;
        if (!address.empty()) detail = Labeled(I::PhoneLinkAddress, address);
        if (!fingerprint.empty()) {
            if (!detail.empty()) detail += L"\r\n";
            detail += Labeled(I::PhoneLinkFingerprint, fingerprint);
        }
        auto& device = AddCard(pairing, {}, std::move(detail));
        if (trusted) {
            device.buttons.push_back(MakeButton(Action::Disconnect, I::PhoneLinkDisconnect, free && connected));
            if (!s.isolatedTest || existing.empty())
                device.buttons.push_back(MakeButton(Action::Revoke, I::PhoneLinkRevoke, free));
        }
    }
    if (enabled && !trusted && !pair_open && (!s.isolatedTest || existing.empty())) {
        AddCard(pairing, {}).buttons.push_back(
            MakeButton(Action::OpenPairing, I::PhoneLinkPairOpen, free && !link.close_pair_when_idle));
    }
    if (!trusted && pair_open) {
        auto& code = AddCard(pairing, T(I::PhoneLinkPairScan));
        if (page.qr) {
            code.kind = Row::Kind::Qr;
            view.qr = page.qr;
        }
        code.buttons.push_back(MakeButton(Action::ClosePairing, I::PhoneLinkPairClose, free));
    }
    view.pending_pair = ready && !trusted && !link.close_pair_when_idle
        ? pending.get_string("request_id") : std::string{};
    if (!view.pending_pair.empty()) {
        auto& confirmation = AddCard(pairing, Labeled(I::PhoneLinkPairPending, Text(pending, "name")),
                                     Text(pending, "fingerprint"));
        confirmation.buttons = {MakeButton(Action::AcceptPairing, I::PhoneLinkPairAccept, free),
                                MakeButton(Action::RejectPairing, I::PhoneLinkPairReject, free)};
    }

    auto& clipboard = view.sections.emplace_back();
    clipboard.title = T(I::PhoneLinkClipboardSection);
    AddSwitch(clipboard, I::PhoneLinkClipboard, Action::ToggleClipboard, clip_on, free, T(ClipboardState(clip)));
    auto& clip_actions = AddCard(clipboard, {});
    clip_actions.buttons = {MakeButton(Action::ReadClipboard, I::PhoneLinkClipboardRead, can_view),
                            MakeButton(Action::CopyClipboard, I::PhoneLinkClipboardCopy, can_view && !s.isolatedTest)};
    if (page.text_mode == TextMode::Clipboard && connected && clip_on && clip.get_bool("canCopy"))
        AddText(clipboard, I::PhoneLinkClipboardRead, false, false);

    auto& files = view.sections.emplace_back();
    files.title = T(I::PhoneLinkFiles);
    const auto& tasks = link.snapshot.tasks;
    if (tasks.empty()) AddCard(files, T(I::PhoneLinkFilesEmpty));
    for (size_t i = 0; i < tasks.size(); ++i) {
        const auto& task = tasks[i];
        const bool selected = task.key == page.selected;
        auto& row = AddCard(files, task.name, TransferSummary(task, selected));
        row.kind = Row::Kind::Transfer;
        row.transfer = static_cast<int>(i);
        row.checked = selected;
        if (!selected) continue;
        if (task.receive && task.state == "offered") {
            row.buttons = {MakeButton(Action::AcceptTransfer, I::PhoneLinkFileAccept, free),
                           MakeButton(Action::RejectTransfer, I::PhoneLinkFileReject, free)};
        } else if (!Terminal(task.state)) {
            row.buttons.push_back(MakeButton(Action::CancelTransfer, I::PhoneLinkFileCancel, free));
        } else if (!task.receive && (task.state == "failed" || task.state == "unconfirmed")) {
            row.buttons.push_back(MakeButton(Action::RetryTransfer, I::PhoneLinkFileRetry, free));
        } else if (task.receive && task.state == "completed" && !task.path.empty()) {
            row.buttons.push_back(MakeButton(Action::RevealTransfer, I::PhoneLinkFileReveal));
        }
    }

    auto& messages = view.sections.emplace_back();
    messages.title = T(I::PhoneLinkMessages);
    auto& message_actions = AddCard(messages, {});
    message_actions.buttons.push_back(MakeButton(Action::ShowMessages, I::PhoneLinkMessages, connected && free));
    if (page.text_mode != TextMode::Compose)
        message_actions.buttons.push_back(MakeButton(Action::ComposeMessage, I::PhoneLinkMessageTitle, connected && free));
    if (connected && page.text_mode == TextMode::History)
        AddText(messages, I::PhoneLinkMessages, false, false);
    else if (connected && page.text_mode == TextMode::Compose)
        AddText(messages, I::PhoneLinkMessageTitle, true, free);

    const auto issue = Text(Field(snapshot, "issue"), "details");
    if (!link.operation_error.empty() || !issue.empty())
        AddCard(view.sections.front(), link.operation_error.empty() ? l10n::HantText(issue) : link.operation_error);
    return view;
}

bool InPageGeneration(AppState& s, UINT_PTR serial) {
    const auto& link = Link();
    return link.page_serial == serial && link.page.window == s.hwnd && SettingsVisible(s);
}

std::wstring EditText(HWND edit) {
    if (!edit) return {};
    const int size = GetWindowTextLengthW(edit);
    std::wstring text(static_cast<size_t>(size) + 1, L'\0');
    text.resize(static_cast<size_t>(GetWindowTextW(edit, text.data(), size + 1)));
    return text;
}

void RefreshPage(AppState& s) {
    if (!SettingsVisible(s)) return;
    if (s.settings.scroll() > 0.0f) {
        const auto vm = BuildVm(s, false);
        const auto maximum = s.renderer.SettingsMaxScroll(vm, static_cast<float>(s.compositor.Width()),
                                                          static_cast<float>(s.compositor.Height()));
        s.settings.SetScroll(s.settings.scroll(), maximum);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ShowText(AppState& s, TextMode mode, std::wstring text = {}) {
    auto& page = Link().page;
    page.ClearText();
    page.text_mode = mode;
    page.text = std::move(text);
    page.focus_editor = mode == TextMode::Compose;

    const auto vm = BuildVm(s, false);
    const float width = static_cast<float>(s.compositor.Width()), height = static_cast<float>(s.compositor.Height());
    D2D1_RECT_F viewport{};
    const auto field = s.renderer.PhoneLinkTextBounds(vm, width, height, viewport);
    if (field.bottom <= field.top) return;
    const float below = field.bottom + 54.0f * s.scale - viewport.bottom;
    const float above = field.top - 40.0f * s.scale - viewport.top;
    const float delta = below > 0.0f ? below : (std::min)(above, 0.0f);
    s.settings.SetScroll(s.settings.scroll() + delta, s.renderer.SettingsMaxScroll(vm, width, height));
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

LRESULT CALLBACK TextEditProc(HWND edit, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    if (msg == WM_NCDESTROY && Link().page.editor == edit) Link().page.editor = nullptr;
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        SetFocus(reinterpret_cast<HWND>(ref));
        return 0;
    }
    return DefSubclassProc(edit, msg, wp, lp);
}

void ExecuteTransfer(AppState& s, Action action, int index) {
    auto& link = Link();
    const auto& tasks = link.snapshot.tasks;
    if (index < 0 || static_cast<size_t>(index) >= tasks.size()) return;
    const auto& task = tasks[static_cast<size_t>(index)];
    if (action == Action::SelectTransfer) {
        link.page.selected = task.key;
        return;
    }
    if (task.key != link.page.selected) return;

    const auto key = task.key;
    switch (action) {
    case Action::AcceptTransfer: {
        if (!task.receive || task.state != "offered") return;
        const auto serial = link.page_serial;
        const auto path = PickPath(s.hwnd, false, task.name);
        if (path.empty() || !InPageGeneration(s, serial)) return;
        const auto* current = link.snapshot.Find(key);
        if (!current || !current->receive || current->state != "offered") {
            s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkFileIncoming), T(I::PhoneLinkFileExpired));
            return;
        }
        auto cmd = TaskCommand("file_accept", key);
        cmd.set("path", json::Utf8(path));
        Mutate(std::move(cmd));
        break;
    }
    case Action::RejectTransfer:
        if (task.receive && task.state == "offered") Mutate(TaskCommand("file_reject", key));
        break;
    case Action::CancelTransfer:
        if (!Terminal(task.state) && !(task.receive && task.state == "offered")) Mutate(TaskCommand("file_cancel", key));
        break;
    case Action::RetryTransfer:
        if (!task.receive && (task.state == "failed" || task.state == "unconfirmed"))
            Mutate(TaskCommand("file_retry", key));
        break;
    case Action::RevealTransfer:
        if (task.receive && task.state == "completed" && !task.path.empty()) {
            const auto file = std::filesystem::path(task.path);
            OpenFolderTab(s, file.parent_path().wstring());
            if (auto* tab = ActiveTab(s)) SelectNameInTab(s, *tab, file.filename().wstring());
        }
        break;
    default:
        break;
    }
}

void NoticeIncoming(AppState& s, ULONGLONG now) {
    auto& link = Link();
    if (link.notice_session != link.snapshot.file_session) {
        link.notice_session = link.snapshot.file_session;
        link.noticed.clear();
    }
    if (link.tray_offer || now < link.next_notice) return;
    for (const auto& task : link.snapshot.tasks) {
        if (!task.receive || task.state != "offered" || !link.noticed.insert(task.key.id).second) continue;
        link.offer_notice = task.key;
        link.next_notice = now + 30000;
        ++link.offer_serial;
        if (!link.offer_serial) ++link.offer_serial;
        const auto title = T(I::PhoneLinkFileIncoming);
        link.tray_offer = s.tray_controller.ShowNotification(title, task.name);
        if (!link.tray_offer)
            s.notification_toast.ShowActionCard(s.hwnd, ui::fluent::InfoBarKind::Informational,
                title, task.name, {{T(I::PhoneLinkFileReview), WM_PHONE_LINK_OFFER, link.offer_serial}});
        break;
    }
}

} // namespace

std::vector<std::wstring> PhoneLinkFileSelection(AppState& s) {
    if (!s.appPrefs.phone_link_enabled) return {};
    if (!IsolatedAllowed(s) || s.core.safeMode) return {};
    const auto* tab = ActiveTab(s);
    if (!tab || IsRecycleTab(tab) || IsDeviceTab(tab)) return {};
    std::vector<std::wstring> paths;
    for (const int index : tab->SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab->EntryCount() || !tab->EntryVisible(index)) return {};
        const auto entry = tab->EntryAt(static_cast<size_t>(index));
        if (entry.is_dir || entry.change_record_only || entry.is_reparse || entry.pc_device || entry.pc_launcher) return {};
        auto path = EntryFullPath(*tab, index);
        if (!IsLocalFilePath(path)) return {};
        paths.push_back(std::move(path));
    }
    return paths;
}

void PhoneLinkSendFiles(AppState& s, const std::vector<std::wstring>& paths) {
    if (paths.empty() || PhoneLinkFileSelection(s) != paths) return;
    auto& link = Link();
    if (link.snapshot.file_session.empty()) {
        s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkSend), T(I::PhoneLinkNeedsPhone));
        return;
    }
    if (paths.size() > 16) {
        s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkSend), T(I::PhoneLinkFileBatchLimit));
        return;
    }
    if (!Mutate(QueueCommand(link.snapshot.file_session, paths), [](AppState& current, const Value&, bool ok) {
            if (ok) current.notification_toast.Show(current.hwnd, T(I::PhoneLinkFileQueueAccepted), L"", false);
        }))
        s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkSend), link.operation_error);
}

void PhoneLinkShowScore(AppState& s, POINT anchor) {
    if (!IsolatedAllowed(s) || s.core.safeMode || !EnsureMenu(s)) return;
    const auto& link = Link();
    const auto& score = Field(link.snapshot.value, "score");
    const bool supported = score.get_bool("supported", true);
    const bool available = score.get_bool("available");
    const bool ready = s.appPrefs.phone_link_enabled && available && !link.command_pending;
    const auto state = score.get_string("state");
    const bool running = state == "streaming" || state == "waiting";
    std::vector<ui::FluentMenuItem> items;
    auto row = [&](int command, std::wstring name, bool enabled, bool divider = false) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = std::move(name);
        item.enabled = enabled;
        item.separator_after = divider;
        items.push_back(std::move(item));
    };
    auto state_text = s.appPrefs.phone_link_enabled && (available || !supported) ? T(ScoreState(score)) : ConnectionText(s);
    if (const auto notice = Text(score, "notice"); !notice.empty()) state_text += L" · " + l10n::HantText(notice);
    row(0, std::move(state_text), false, true);
    row(1, T(I::PhoneLinkScoreSelect), ready);
    row(2, T(I::PhoneLinkScoreResume), ready && score.get_bool("resumable"));
    row(3, T(I::PhoneLinkScoreStop), ready && running);
    if (ready) row(0, T(score.get_bool("hotkey") ? I::PhoneLinkScoreHotkey : I::PhoneLinkScoreNoHotkey), false);
    row(4, T(I::PhoneLinkSettings), true);
    s.menu->SetTheme(s.darkMode, s.accentColor);
    const int cmd = s.menu->TrackPopup(anchor, std::move(items));
    if (cmd == 4) {
        OpenPhoneLinkSettings(s);
    } else if (cmd == 1) {
        const HWND owner = s.hwnd;
        const bool minimize = !s.isolatedTest;
        if (minimize) {
            if (link.client) link.client->AllowHelperForeground();
            ShowWindow(owner, SW_MINIMIZE);
        }
        const bool requested = Mutate(Command("score_select"), [owner, minimize](AppState& current, const Value&, bool ok) {
                if (minimize && !ok && current.core.windows.Lookup(owner) && IsIconic(owner)) ShowWindow(owner, SW_RESTORE);
            });
        if (!requested && minimize) ShowWindow(owner, SW_RESTORE);
    } else if (cmd == 2) {
        Mutate(Command("score_resume"));
    } else if (cmd == 3) {
        Mutate(Command("score_stop"));
    }
}

void FillPhoneLinkSettings(AppState& s, ui::WindowViewModel& vm) {
    if (vm.settings_open && vm.settings_page == ui::kSettingsPagePhoneLink && vm.settings_search_query.empty() &&
        IsolatedAllowed(s) && !s.core.safeMode)
        vm.settings_phone_link = BuildPhoneLinkSettings(s);
}

bool IsPhoneLinkTextEditor(HWND window) {
    return window && window == Link().page.editor;
}

void LayoutPhoneLinkText(AppState& s, const ui::WindowViewModel& vm) {
    auto& link = Link();
    auto& page = link.page;
    if (page.window != s.hwnd) return;
    if (!SettingsVisible(s)) {
        link.BindPage(nullptr);
        return;
    }
    page.drawn_pair = vm.settings_phone_link.pending_pair;
    if (page.text_mode == TextMode::None) return;
    D2D1_RECT_F viewport{};
    const auto field = s.renderer.PhoneLinkTextBounds(vm, static_cast<float>(s.compositor.Width()),
                                                      static_cast<float>(s.compositor.Height()), viewport);
    const float pad = 6.0f * s.scale;
    const RECT bounds{static_cast<LONG>(std::ceil(field.left + pad)),
                      static_cast<LONG>(std::ceil((std::max)(field.top + pad, viewport.top))),
                      static_cast<LONG>(std::floor(field.right - pad)),
                      static_cast<LONG>(std::floor((std::min)(field.bottom - pad, viewport.bottom)))};
    if (bounds.right <= bounds.left || bounds.bottom - bounds.top < 20.0f * s.scale) {
        if (page.editor && IsWindowVisible(page.editor)) ShowWindow(page.editor, SW_HIDE);
        return;
    }
    if (!page.editor) {
        const bool read_only = page.text_mode != TextMode::Compose;
        page.editor = ui::CreateRedirectedChildEdit(s.hwnd, page.text.c_str(),
            ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL | (read_only ? ES_READONLY : 0));
        if (!page.editor) return;
        SetWindowLongPtrW(page.editor, GWL_STYLE, GetWindowLongPtrW(page.editor, GWL_STYLE) & ~ES_AUTOHSCROLL);
        SetWindowSubclass(page.editor, TextEditProc, 1, reinterpret_cast<DWORD_PTR>(s.hwnd));
        SendMessageW(page.editor, EM_SETLIMITTEXT, 65536, 0);
    }
    EnsureEditVisuals(s);
    if (SendMessageW(page.editor, WM_GETFONT, 0, 0) != reinterpret_cast<LRESULT>(s.editFont))
        SendMessageW(page.editor, WM_SETFONT, reinterpret_cast<WPARAM>(s.editFont), TRUE);
    if (!EqualRect(&page.editor_rect, &bounds) || !IsWindowVisible(page.editor)) {
        page.editor_rect = bounds;
        SetWindowPos(page.editor, HWND_TOP, bounds.left, bounds.top, bounds.right - bounds.left,
                     bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    if (std::exchange(page.focus_editor, false)) SetFocus(page.editor);
}

void HandlePhoneLinkSettings(AppState& s, Action action, int transfer) {
    if (!SettingsVisible(s) || !IsolatedAllowed(s) || s.core.safeMode) return;
    auto& link = Link();
    link.BindPage(s.hwnd);
    auto& page = link.page;
    const auto serial = link.page_serial;
    if (transfer >= 0) {
        ExecuteTransfer(s, action, transfer);
        RefreshPage(s);
        return;
    }
    switch (action) {
    case Action::Enable:
        if (!link.stopped.load() || (s.appPrefs.phone_link_enabled && !PhoneLinkMayExit(s))) break;
        s.appPrefs.phone_link_enabled = !s.appPrefs.phone_link_enabled;
        if (!SavePhoneLinkSettings(s)) s.appPrefs.phone_link_enabled = !s.appPrefs.phone_link_enabled;
        else if (s.appPrefs.phone_link_enabled) link.requested = true;
        else link.Stop(false);
        break;
    case Action::StartAtSignIn:
        s.appPrefs.phone_link_at_sign_in = !s.appPrefs.phone_link_at_sign_in;
        if (!SavePhoneLinkSettings(s)) s.appPrefs.phone_link_at_sign_in = !s.appPrefs.phone_link_at_sign_in;
        break;
    case Action::ChooseIdentity:
    case Action::ResetIdentity: {
        if (s.isolatedTest || s.appPrefs.phone_link_enabled || !link.stopped.load()) break;
        const bool choose = action == Action::ChooseIdentity;
        const auto path = choose ? PickPath(s.hwnd, true) : std::wstring{};
        if ((choose && path.empty()) || !InPageGeneration(s, serial) || s.appPrefs.phone_link_enabled) break;
        auto previous = std::exchange(s.appPrefs.phone_link_existing_state, path);
        if (!SavePhoneLinkSettings(s)) s.appPrefs.phone_link_existing_state = std::move(previous);
        break;
    }
    case Action::OpenPairing:
        page.pairing_requested = Mutate(Command("open_pairing"), [serial](AppState& current, const Value& data, bool ok) {
            if (!InPageGeneration(current, serial)) return;
            auto& runtime = Link();
            if (!ok) {
                runtime.page.pairing_requested = false;
                return;
            }
            runtime.page.qr_snapshot = runtime.snapshot_serial;
            auto rows = QrRows(Field(data, "pair"));
            if (rows.empty()) runtime.operation_error = T(I::PhoneLinkComponentProtocol);
            else runtime.page.qr = std::make_shared<const std::vector<std::string>>(std::move(rows));
        });
        break;
    case Action::ClosePairing:
        if (Mutate(Command("close_pairing"))) page.qr.reset();
        break;
    case Action::AcceptPairing:
    case Action::RejectPairing: {
        const auto request = Field(link.snapshot.value, "pending").get_string("request_id");
        if (!request.empty() && request == page.drawn_pair)
            Mutate(PairingCommand(request, action == Action::AcceptPairing));
        break;
    }
    case Action::Disconnect: Mutate(Command("disconnect")); break;
    case Action::Revoke:
        if (Confirm(s.hwnd, I::PhoneLinkRevokeConfirm) && InPageGeneration(s, serial)) Mutate(Command("revoke"));
        break;
    case Action::ToggleClipboard: {
        const bool enabled = !Field(link.snapshot.value, "clipboard").get_bool("on");
        Value command = Command("set_clipboard");
        command.set("enabled", enabled);
        Mutate(std::move(command), [enabled](AppState& current, const Value&, bool ok) {
            if (!ok || current.appPrefs.phone_link_clipboard_enabled == enabled) return;
            current.appPrefs.phone_link_clipboard_enabled = enabled;
            SavePhoneLinkSettings(current);
        });
        break;
    }
    case Action::CopyClipboard:
        if (!s.isolatedTest) Mutate(Command("copy_clipboard"));
        break;
    case Action::ReadClipboard:
        Mutate(Command("clipboard_full"), [serial](AppState& current, const Value& data, bool ok) {
            if (!ok || !InPageGeneration(current, serial)) return;
            auto text = Text(data, "text");
            ShowText(current, TextMode::Clipboard, text.empty() ? T(I::PhoneLinkClipboardEmpty) : std::move(text));
        });
        break;
    case Action::ShowMessages:
        Mutate(Command("messages"), [serial](AppState& current, const Value& data, bool ok) {
            if (!ok || !InPageGeneration(current, serial)) return;
            std::wstring log;
            for (const auto& record : Field(data, "records").items()) {
                const bool received = record.get_string("direction") == "receive";
                log += T(received ? I::PhoneLinkFileReceive : I::PhoneLinkFileSend);
                if (!received)
                    log += L" · " + T(record.get_bool("delivered") ? I::PhoneLinkMessageDelivered :
                        I::PhoneLinkMessageAwaiting);
                log += L"\r\n" + Text(record, "text") + L"\r\n\r\n";
            }
            ShowText(current, TextMode::History, log.empty() ? T(I::PhoneLinkMessagesEmpty) : std::move(log));
        });
        break;
    case Action::ComposeMessage: ShowText(s, TextMode::Compose); break;
    case Action::SendMessage: {
        if (page.text_mode != TextMode::Compose) break;
        auto text = EditText(page.editor);
        if (text.empty()) break;
        auto command = Command("send");
        command.set("text", json::Utf8(text));
        Mutate(std::move(command), [serial, text = std::move(text)](AppState& current, const Value&, bool ok) {
            if (!ok || !InPageGeneration(current, serial)) return;
            auto& current_page = Link().page;
            if (current_page.text_mode == TextMode::Compose && EditText(current_page.editor) == text)
                SetWindowTextW(current_page.editor, L"");
        });
        break;
    }
    case Action::CloseText: page.ClearText(); break;
    default: break;
    }
    RefreshPage(s);
}

void PhoneLinkOpenOffer(AppState& s, UINT_PTR notice) {
    auto& link = Link();
    if (notice ? link.tray_offer || link.offer_serial != notice : !link.tray_offer) return;
    link.tray_offer = false;
    link.next_notice = 0;
    const auto offered = std::exchange(link.offer_notice, {});
    if (!offered) return;
    if (!IsolatedAllowed(s) || s.core.safeMode) return;
    s.notification_toast.DismissFor(s.hwnd, WM_PHONE_LINK_OFFER);
    OpenPhoneLinkSettings(s);
    const auto* task = link.snapshot.Find(offered);
    if (!task || !task->receive || task->state != "offered") {
        s.notification_toast.ShowError(s.hwnd, T(I::PhoneLinkFileIncoming), T(I::PhoneLinkFileExpired));
        return;
    }
    link.page.selected = offered;
    const int index = static_cast<int>(task - link.snapshot.tasks.data());
    const auto vm = BuildVm(s, false);
    const float width = static_cast<float>(s.compositor.Width()), height = static_cast<float>(s.compositor.Height());
    s.settings.SetScroll(s.renderer.PhoneLinkTransferOffset(vm, index, width, height),
                         s.renderer.SettingsMaxScroll(vm, width, height));
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void PhoneLinkDismissTrayOffer() {
    auto& link = Link();
    if (!link.tray_offer) return;
    link.tray_offer = false;
    link.offer_notice = {};
    link.next_notice = 0;
}

void PhoneLinkTick(AppState& s) {
    if (!s.startupComplete || !IsolatedAllowed(s) || s.core.safeMode || s.shot.active || s.menushot ||
        s.colorpickshot || s.colorpickdialog || ShellTagHeadlessLaunch()) return;
    if (s.core.windows.MostRecent() && s.core.windows.MostRecent() != &s) return;
    auto& link = Link();
    if (!link.opened_lan_settings && !LanReviewAddress(s).empty()) {
        link.opened_lan_settings = true;
        OpenPhoneLinkSettings(s);
    }
    const bool showing = SettingsVisible(s);
    const bool rebound = link.BindPage(showing ? s.hwnd : nullptr);
    if (showing) link.requested = true;
    const bool changed = link.Pump(s);
    if (showing && link.page.window == s.hwnd && (changed || rebound)) {
        auto& page = link.page;
        const auto& snapshot = link.snapshot.value;
        if (snapshot.get_bool("trusted") ||
            (!Field(snapshot, "pair").get_bool("open") && !link.command_pending && page.qr_snapshot != link.snapshot_serial)) {
            page.pairing_requested = false;
            page.qr.reset();
        }
        const auto& clip = Field(snapshot, "clipboard");
        if (!snapshot.get_bool("connected") ||
            (page.text_mode == TextMode::Clipboard && (!clip.get_bool("on") || !clip.get_bool("canCopy")))) page.ClearText();
        if (page.selected && !link.snapshot.Find(page.selected)) page.selected = {};
        RefreshPage(s);
    }
    const auto now = GetTickCount64();
    if (s.appPrefs.phone_link_enabled && !link.client && now >= link.next_start &&
        (link.requested || !s.core.phone_link_sign_in_launch || s.appPrefs.phone_link_at_sign_in)) {
        link.Start(MakeOptions(s));
    }
    if (link.client && now >= link.next_poll && !link.command_pending && !link.polling) {
        if (link.Send(Command("snapshot"), {}, true)) link.next_poll = now + (showing ? 450 : 1000);
    }
    if (link.close_pair_when_idle && !link.command_pending && link.Send(Command("close_pairing")))
        link.close_pair_when_idle = false;
    NoticeIncoming(s, now);
}

bool PhoneLinkMayExit(AppState& s) {
    const auto& link = Link();
    const bool active = std::any_of(link.snapshot.tasks.begin(), link.snapshot.tasks.end(), [](const Task& task) {
        return !Terminal(task.state) && !(task.receive && task.state == "offered");
    });
    return !active || Confirm(s.hwnd, I::PhoneLinkTransferExit);
}

void PhoneLinkStop() {
    Link().Stop(true);
}

} // namespace pulse

#endif
