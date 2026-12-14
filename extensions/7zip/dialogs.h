// dialogs.h - the extension's dialogs over pulse.dialogs. UI thread only. The
// host shows one dialog per session, so requests wait in a queue.
#pragma once
#include <pulse/dialogs.h>
#include <pulse/client.hpp>
#include "engine.h"
#include "password_vault.h"
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct CompressChoice {
    std::wstring name;
    engine::CreateOptions options;
    bool separate = false;
    bool verify = false;
};

class Dialogs {
public:
    explicit Dialogs(const PulseDialogsV1& api) : api_(api) {}
    Dialogs(const PulseDialogsV1& api, pulse::seven_zip::PasswordVault::Post post, std::wstring directory = {})
        : api_(api), vault_(std::make_shared<pulse::seven_zip::PasswordVault>(std::move(post), std::move(directory))) {}
    void ManagePasswords();
    // `done(ok, password, keep)`; ok is false when cancelled or the dialog could not show.
    // `remembering` adds the switch that keeps the password for this session.
    using PendingSave = std::shared_ptr<pulse::seven_zip::PasswordAction>;
    void AskPassword(const std::wstring& archive, bool retry, bool remembering, std::function<void(bool, std::wstring, bool)> done,
                     PendingSave pending = {});
    void SaveAfterExtraction(PendingSave pending);
    void ChooseZipNames(pulse::sdk::DispatchQueue& dispatch, const std::wstring& archive, bool can_browse,
                        std::function<void(uint32_t, bool)> chosen);
    // Worker entry point. Only dispatch and cancellation are touched off the UI thread.
    bool BrowsePassword(pulse::sdk::DispatchQueue& dispatch, const std::wstring& archive, bool retry,
                        const engine::Cancelled& cancelled, std::wstring& password);
    struct CompressSource {
        std::wstring base;          // default archive name without extension
        std::string title, detail;  // "a.txt and 2 more", "Saves to folder"
        bool folder = false;        // the first item is a folder (the card's picture)
        size_t count = 1;
        pulse::seven_zip::PasswordSnapshot presets;
    };
    void ChooseCompression(const CompressSource& source, int format, int level, const std::string& error,
                           std::function<void(bool, CompressChoice)> done);
    void ShowChecksums(const std::vector<engine::HashResult>& results, std::function<void(bool copy)> done);
    // A passed test: what was read, and 智能解压 when `can_extract`. done(true) = extract.
    void ShowTestResult(const std::wstring& archive, uint64_t files, uint64_t bytes, uint64_t seconds, bool can_extract,
                        std::function<void(bool extract)> done);

    using States = std::map<std::string, std::string>;
    struct Request {
        std::string title, message;
        std::string heading, subject, subject_detail;
        uint32_t icon = PULSE_DIALOG_ICON_NONE, subject_kind = PULSE_DIALOG_SUBJECT_NONE;
        struct Button { std::string id, text; uint32_t kind; };
        std::vector<Button> buttons;
        uint32_t default_button = 0, cancel_button = PULSE_DIALOG_NO_BUTTON, width = 0, height = 0;
        std::optional<pulse::sdk::ModelTree> tree;
        std::function<void(Dialogs&, uint64_t, const States&, const States&)> on_change;
        std::function<void(bool, const std::string&, const States&)> on_closed;
        std::function<bool()> active;
        std::function<void(uint64_t)> shown;
        uint64_t dialog_id = 0;
        States states;
        Dialogs* owner = nullptr;
        ~Request();
    };
private:
    using Snapshot = pulse::seven_zip::PasswordSnapshot;
    using PasswordDone = std::function<void(bool, std::wstring, bool)>;
    using CompressionDone = std::function<void(bool, CompressChoice)>;
    void PasswordForm(const std::wstring& archive, bool retry, bool remembering, PasswordDone done,
                      Snapshot list, const std::string& error, std::function<bool()> active = {}, PendingSave pending = {});
    void CompressionForm(const CompressSource& source, int format, int level, const std::string& error,
                         CompressionDone done, Snapshot list, const States& previous = {});
    void EditPreset(CompressSource source, States options, CompressionDone done, Snapshot passwords,
                    const std::string& error = {});
    void ShowManager(Snapshot list, const std::string& notice, bool success, size_t selected);
    void ChangePassword(std::shared_ptr<pulse::seven_zip::PasswordAction> action);
    void ResolvePassword(Snapshot list, const States& states, std::function<void(std::wstring)> done);
    static size_t Selected(const States& states);
    static pulse::sdk::ModelNode PasswordPicker(Snapshot list);
    void Enqueue(std::shared_ptr<Request> request);
    void Next();
    static void PULSE_CALL Changed(void* user, uint64_t dialog, const PulseUiState* changes, uint32_t count);
    static void PULSE_CALL Closed(void* user, uint64_t dialog, PulseStatus status, PulseStringView button,
                                  const PulseUiState* states, uint32_t count);
    PulseDialogsV1 api_;
    std::deque<std::shared_ptr<Request>> queue_;
    std::shared_ptr<Request> current_;
    std::shared_ptr<pulse::seven_zip::PasswordVault> vault_;
    class NameReader;
    std::shared_ptr<NameReader> name_reader_;
};
