#include "dialogs.h"
#include "compression_batch.h"
#include "text.h"
#include "worker_client.h"
#include "../../src/app/extensions/native/ui_model.h"
#include <utility>
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
namespace fs = std::filesystem;
using pulse::sdk::View;
using namespace pulse::seven_zip;
using States = Dialogs::States;

void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    std::fflush(stdout);
    if (!ok) throw std::runtime_error(label);
}

std::string Copy(PulseStringView value) {
    return value.data ? std::string(value.data, value.length) : std::string{};
}

std::string Read(const fs::path& file) {
    std::ifstream stream(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

// Drive the plugin's real SDK requests and completions without touching
// a user's profile, open windows, clipboard or installed archive associations.
struct Host {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> work;
    States states;
    std::vector<std::string> options, buttons;
    PulseDialogStateChanged changed = nullptr;
    PulseDialogClosed closed = nullptr;
    uint64_t id = 0;
    void* user = nullptr;
    bool masks = true;
    bool notice = false;
    bool Post(std::function<void()> fn) {
        { std::lock_guard lock(mutex); work.push_back(std::move(fn)); }
        ready.notify_one();
        return true;
    }
    PulseDispatchV1 Dispatch() {
        PulseDispatchV1 api{};
        api.context = this;
        api.post = [](void* ctx, PulseDispatchCallback callback, void* user, uint64_t* token) -> PulseStatus {
            static std::atomic<uint64_t> sequence = 0;
            *token = ++sequence;
            static_cast<Host*>(ctx)->Post([callback, user] { callback(user); });
            return PULSE_OK;
        };
        api.cancel = [](void*, uint64_t) -> PulseStatus { return PULSE_ERROR_STATE; };
        return api;
    }
    template<class F> void Pump(F complete) {
        while (!complete()) {
            std::function<void()> fn;
            {
                std::unique_lock lock(mutex);
                if (!ready.wait_for(lock, std::chrono::seconds(12), [&] { return !work.empty(); }))
                    throw std::runtime_error("UI completion timed out");
                fn = std::move(work.front());
                work.pop_front();
            }
            fn();
        }
    }
    void Wait() { Pump([&] { return closed != nullptr; }); }
    void Inspect(const PulseUiModelNode& node) {
        const auto state = Copy(node.state.value);
        if (state == "password" || state == "confirm") masks &= Copy(node.kind.value) == "password";
        if (state == "saved")
            for (uint32_t i = 0; i < node.options.count; ++i) options.push_back(Copy(node.options.data[i]));
        if (node.type == PULSE_UI_MODEL_INFO_BAR) notice = true;
        for (uint32_t i = 0; i < node.children.count; ++i) Inspect(node.children.data[i]);
    }
    void Set(const PulseUiState* values, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) states[Copy(values[i].key)] = Copy(values[i].value);
    }
    PulseDialogsV1 Api() {
        PulseDialogsV1 api{};
        api.context = this;
        api.show = [](void* ctx, const PulseDialogRequest* r, PulseDialogStateChanged change,
                      PulseDialogClosed close, void* owner, uint64_t* token) -> PulseStatus {
            auto& h = *static_cast<Host*>(ctx);
            if (h.closed || !r->button_count || r->button_count > 3 || r->cancel_button >= r->button_count)
                throw std::runtime_error("invalid dialog lifecycle");
            h.buttons.clear();
            for (uint32_t i = 0; i < r->button_count; ++i) h.buttons.push_back(Copy(r->buttons[i].id));
            h.states.clear();
            h.options.clear();
            h.notice = false;
            if (r->model) {
                pulse::extensions::UiTree tree;
                std::set<std::string> commands;
                std::string error;
                if (pulse::extensions::native::ConvertUiModel(r->model, tree, commands, error) != PULSE_OK)
                    throw std::runtime_error("host rejected form: " + error);
                h.Set(r->model->states, r->model->state_count);
                h.Inspect(*r->model->root);
            }
            h.changed = change;
            h.closed = close;
            h.user = owner;
            *token = ++h.id;
            return PULSE_OK;
        };
        api.close = [](void* ctx, uint64_t) -> PulseStatus {
            static_cast<Host*>(ctx)->Answer("cancel");
            return PULSE_OK;
        };
        api.set_states = [](void* ctx, uint64_t, const PulseUiState* values, uint32_t count) -> PulseStatus {
            static_cast<Host*>(ctx)->Set(values, count);
            return PULSE_OK;
        };
        return api;
    }
    void Change(std::string key, std::string value) {
        if (!states.contains(key)) throw std::runtime_error("undeclared state");
        states[key] = value;
        const PulseUiState update{View(key), View(value)};
        if (changed) changed(user, id, &update, 1);
    }
    void Answer(const std::string& button) {
        if (!closed || std::find(buttons.begin(), buttons.end(), button) == buttons.end())
            throw std::runtime_error("missing button");
        auto data = std::move(states);
        std::vector<PulseUiState> batch;
        for (const auto& [k, v] : data) batch.push_back({View(k), View(v)});
        auto finish = std::exchange(closed, nullptr);
        finish(user, id, PULSE_OK, View(button), batch.data(), static_cast<uint32_t>(batch.size()));
    }
    void Save(std::string name, const std::string& password) {
        Change("label", std::move(name));
        Change("password", password);
        Change("confirm", password);
        Answer("save");
        Wait();
    }
};

void TestBatch(const fs::path& root) {
    Host host;
    Dialogs dialogs(host.Api(), [&](auto fn) { return host.Post(std::move(fn)); }, (root / L"batch-vault").wstring());
    bool accepted = false;
    CompressChoice choice;
    dialogs.ChooseCompression({L"All", "One and 2 more", "Test", false, 3}, 0, 3, {},
        [&](bool ok, CompressChoice value) { accepted = ok; choice = std::move(value); });
    host.Wait();
    Check(host.states["together"] == "true" && host.states["custom"] == "false" && host.states["verify"] == "false",
          "multi-select defaults to one archive with no extra work");
    host.Change("name", "my bundle");
    host.Change("batch", "1");
    host.Change("format", "1");
    Check(host.states["together"] == "false" && host.states["separate"] == "true" &&
          host.states["batchhint"].find("3") != std::string::npos && host.states["batchhint"].find("zip") != std::string::npos,
          "separate mode replaces the name field with a live count and format");
    host.Change("batch", "0");
    Check(host.states["together"] == "true" && host.states["name"] == "my bundle", "switching back retains typed name");
    host.Change("batch", "1");
    host.Change("format", "0");
    host.Change("volume", "5");
    host.Change("verify", "true");
    host.Change("protect", "true");
    Check(host.states["custom"] == "true", "only custom volume selection reveals the amount and unit");
    for (const auto& invalid : {"0", "2.5", "-1", "18446744073709551616"}) {
        host.Change("amount", invalid);
        host.Answer("start");
        host.Wait();
        Check(!accepted && host.notice && host.states["batch"] == "1" && host.states["verify"] == "true" &&
              host.states["amount"] == invalid && host.states["custom"] == "true", "invalid volume keeps the batch choices");
    }
    host.Change("amount", "1");
    host.Change("level", "0");
    host.Change("password", "temp-batch");
    host.Change("confirm", "temp-batch");
    host.Answer("start");
    Check(accepted && choice.separate && choice.name.empty() && choice.verify && choice.options.volume_size == (1ull << 20) &&
          choice.options.password == L"temp-batch", "custom encrypted batch with verification accepted in one form");
    auto inputs = root / L"batch-inputs";
    auto stage = root / L"batch-stage";
    fs::create_directories(inputs / L"工程.1");
    fs::create_directory(stage);
    std::ofstream(inputs / L"abc.txt", std::ios::binary) << std::string(1200000, 'a');
    std::ofstream(inputs / L"ABC.dat", std::ios::binary) << "two";
    std::ofstream(inputs / L"工程.1" / L"file", std::ios::binary) << "three";
    const std::vector<std::wstring> items{(inputs / L"abc.txt").wstring(), (inputs / L"ABC.dat").wstring(),
                                          (inputs / L"工程.1").wstring()};
    std::set<size_t> verified;
    const auto result = CreateBatch(items, stage.wstring(), choice, [] { return false; },
        [&](size_t index, size_t, bool checking, const std::wstring&, const engine::Progress&) {
            if (checking) verified.insert(index);
        });
    if (result.created.status != engine::Status::Ok)
        std::printf("batch worker status=%d verify=%d error=%s\n", int(result.created.status), result.checking, result.created.error.c_str());
    Check(result.created.status == engine::Status::Ok && verified.size() == 3 &&
          fs::exists(stage / L"abc.7z.002") && fs::exists(stage / L"ABC (2).7z.001") && fs::exists(stage / L"工程.1.7z.001"),
          "real worker writes and checks encrypted split volumes, unique stems and dotted folders");
    for (const auto& [leaf, expected] : std::vector<std::pair<std::wstring, std::wstring>>{
             {L"abc.7z.001", L"abc.txt"}, {L"ABC (2).7z.001", L"ABC.dat"}, {L"工程.1.7z.001", L"工程.1\\file"}}) {
        const auto dest = root / (leaf + L".unpacked");
        fs::create_directory(dest);
        const auto res = engine::Extract((stage / leaf).wstring(), dest.wstring(), false, [] { return false; }, {},
            [](bool, std::wstring& pw) { pw = L"temp-batch"; return true; });
        Check(res.status == engine::Status::Ok && fs::exists(dest / expected) &&
              Read(dest / expected) == Read(inputs / expected), "each split archive round-trips its own file bytes");
    }
    BatchNames reserved({L"D:\\A.zip", L"D:\\A.txt"}, engine::Format::Zip);
    Check(reserved.Next(L"D:\\A.txt") == L"A (2).zip", "another selected source is never a batch output name");
    choice.options = {};
    choice.options.format = engine::Format::Zip;
    const auto broken = root / L"broken-stage";
    fs::create_directory(broken);
    bool damaged = false;
    const auto bad = CreateBatch(items, broken.wstring(), choice, [] { return false; },
        [&](size_t, size_t, bool checking, const std::wstring& name, const engine::Progress&) {
            if (checking && !damaged) {
                std::ofstream(broken / name, std::ios::binary | std::ios::trunc) << "invalid";
                damaged = true;
            }
        });
    Check(bad.checking && damaged && bad.created.status != engine::Status::Ok && !fs::exists(broken / L"ABC (2).zip"),
          "corrupt staged archive fails verification before the next item or publication");
    const auto interrupted = root / L"cancel-stage";
    fs::create_directory(interrupted);
    bool cancel = false;
    const auto stopped = CreateBatch(items, interrupted.wstring(), choice, [&] { return cancel; },
        [&](size_t, size_t, bool checking, const auto&, const auto&) { if (checking) cancel = true; });
    Check(stopped.created.status == engine::Status::Cancelled && !fs::exists(interrupted / L"ABC (2).zip"),
          "cancel at verification never starts the next archive");
}

void TestPresetsAndSave(const fs::path& root) {
    const auto folder = root / L"preset-vault";
    Host host;
    Dialogs dialogs(host.Api(), [&](auto fn) { return host.Post(std::move(fn)); }, folder.wstring());
    bool accepted = false;
    CompressChoice choice;
    auto open = [&](size_t count) {
        dialogs.ChooseCompression({L"Client", "Client", "Workspace", true, count}, 1, 3, {},
            [&](bool ok, CompressChoice value) { accepted = ok; choice = std::move(value); });
        host.Wait();
    };
    auto edit = [&](const char* command) { host.Answer(command); host.Wait(); };
    open(3);
    host.Change("name", "private-name");
    host.Change("format", "0");
    host.Change("batch", "1");
    host.Change("level", "4");
    host.Change("volume", "5");
    host.Change("unit", "1");
    host.Change("amount", "2");
    host.Change("verify", "true");
    host.Change("solid", "false");
    host.Change("protect", "true");
    host.Change("password", "discard-this");
    host.Change("confirm", "discard-this");
    edit("preset");
    host.Change("label", "客户交付");
    edit("save");
    Check(host.states["preset"] == "1" && host.states["batch"] == "1" && host.states["name"] == "private-name" &&
          host.states["password"].empty() && host.states["confirm"].empty() && fs::exists(folder / L"presets.v1") &&
          !fs::exists(folder / L"passwords.v1"), "save preset without creating a password or starting compression");
    host.Answer("cancel");
    open(3);
    host.Change("password", "another-secret");
    host.Change("preset", "1");
    Check(host.states["format"] == "0" && host.states["level"] == "4" && host.states["separate"] == "true" &&
          host.states["verify"] == "true" && host.states["solid"] == "false" && host.states["name"] == "Client" &&
          host.states["protecting"] == "true" && host.states["manual"] == "true" && host.states["saved"] == "0" &&
          host.states["custom"] == "true" && host.states["amount"] == "2" && host.states["password"].empty(),
          "applying a preset updates dependent controls, preserves current name and clears stale credentials");
    edit("start");
    Check(!accepted && host.notice && host.states["protect"] == "true", "encrypted preset requires a fresh secret");
    host.Change("password", "fresh");
    host.Change("confirm", "fresh");
    host.Answer("start");
    Check(accepted && choice.separate && choice.verify && choice.options.password == L"fresh" &&
          choice.options.encrypt_names && choice.options.volume_size == (2ull << 30) && !choice.options.solid,
          "preset produces the intended protected split compression options");
    open(1);
    host.Change("preset", "1");
    Check(host.states["together"] == "true" && host.states["batch"] == "0", "single selection ignores multi-item mode");
    edit("preset");
    host.Change("copy", "true");
    edit("save");
    Check(host.notice && host.states["copy"] == "true" && host.states["label"] == "客户交付",
          "duplicate name retains the save-as choice without overwriting");
    host.Change("label", "Copy");
    edit("save");
    Check(host.states["preset"] == "2", "save-as selects the new preset");
    edit("preset");
    host.Change("label", "Renamed");
    edit("save");
    edit("preset");
    Check(host.states["label"] == "Renamed", "renamed preset is immediately editable");
    edit("remove");
    edit("cancel");
    Check(host.states["preset"] == "2", "declining delete preserves the selected preset");
    edit("preset");
    edit("remove");
    edit("delete");
    Check(host.states["preset"] == "0" && host.states["verify"] == "true", "deleting keeps the current compression settings");
    host.Answer("cancel");

    auto pending = std::make_shared<PasswordAction>();
    std::wstring secret;
    auto ask = [&] {
        dialogs.AskPassword(L"project.zip", false, true, [&](bool, auto password, bool) { secret = std::move(password); }, pending);
        host.Wait();
    };
    ask();
    Check(host.states["saveAfter"] == "false" && host.states["alias"] == "project", "credential storage is opt-in");
    host.Change("saveAfter", "true");
    host.Change("password", "manual");
    host.Answer("ok");
    Check(secret == L"manual" && pending->snapshot && pending->name == "project" && pending->password.empty() &&
          !fs::exists(folder / L"passwords.v1"), "password prompt records intent only, not an unverified secret");
    pending->password = "manual";
    dialogs.SaveAfterExtraction(std::move(pending));
    pending = std::make_shared<PasswordAction>();
    ask();
    Check(host.states["alias"] == "project (2)" && host.options.size() == 2 && host.options[1] == "project",
          "successful save appears in next picker with a unique suggested name");
    host.Change("saveAfter", "true");
    host.Change("alias", "PROJECT");
    host.Change("password", "unverified");
    edit("ok");
    Check(host.notice && host.states["showAlias"] == "true" && host.states["alias"] == "PROJECT" && !pending->snapshot,
          "duplicate alias keeps the editor open and does not replace an existing entry");
    secret.clear();
    host.Change("saved", "1");
    host.Answer("ok");
    host.Pump([&] { return !secret.empty(); });
    Check(secret == L"manual" && !pending->snapshot && pending->name.empty(), "choosing a stored password clears the pending save");
}

void Test(const fs::path& root) {
    Host host;
    auto post = [&](std::function<void()> fn) { return host.Post(std::move(fn)); };
    auto folder = root / L"独立密码库";
    auto data = folder / "passwords.v1";
    const std::string secret = " not-a-real-key-密码! ";
    const std::wstring expected = L" not-a-real-key-密码! ";
    const auto name = "测试项目";
    {
        Dialogs dialogs(host.Api(), post, folder.wstring());
        dialogs.ManagePasswords();
        host.Wait();
        Check(host.options.empty() && !fs::exists(data), "first visit does not create a vault");
        host.Change("label", name);
        host.Change("password", secret);
        host.Answer("save");
        host.Wait();
        Check(host.notice && !fs::exists(data), "mismatch does not write a password");
        host.Save(name, secret);
        const auto contents = Read(data);
        Check(host.options.size() == 2 && host.options[1] == name && !contents.empty() &&
              contents.find(secret) == contents.npos && contents.find(name) == contents.npos,
              "only names appear in options and the complete stored record is encrypted");
        Check(host.states["password"].empty() && host.states["confirm"].empty() && host.masks,
              "opening an existing entry never populates its password fields");
        host.Change("saved", "0");
        host.Save(name, "another key");
        Check(host.notice && Read(data) == contents, "duplicate display names do not overwrite a password");
        host.Change("saved", "0");
        host.Save("second", "one");
        host.Change("first", "true");
        host.Save("updated", "two");
        Check(host.options.size() == 3 && host.options[1] == "updated" && host.options[2] == name,
              "edit and promote a saved password");
        host.Change("saved", "2");
        Check(host.states["label"] == name && host.states["password"].empty(), "changing selection clears secret inputs");
        host.Save("renamed", "");
        Check(host.options[2] == "renamed", "rename without retyping the password");
        host.Answer("close");
    }
    Dialogs dialogs(host.Api(), post, folder.wstring());
    {
        pulse::sdk::DispatchQueue dispatch(host.Dispatch());
        std::atomic<bool> cancel = false;
        const auto ask = [&] {
            std::wstring value;
            const auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(12);
            const auto ok = dialogs.BrowsePassword(dispatch, L"locked.7z", false,
                [&] { return cancel.load() || std::chrono::steady_clock::now() > stop; }, value);
            return ok ? value : std::wstring{};
        };
        bool complete = false;
        auto reply = std::async(std::launch::async, [&] {
            auto value = ask();
            host.Post([&] { complete = true; });
            return value;
        });
        host.Wait();
        Check(host.states.at("keep") == "false" && host.states.at("password").empty() && host.options.size() == 3,
              "browse prompt offers saved names, no global remember switch or prefilled password");
        host.Change("saved", "2");
        host.Answer("ok");
        host.Pump([&] { return complete; });
        Check(reply.get() == expected, "VFS worker receives the exact saved password from the UI dispatch queue");
        auto abandoned = std::async(std::launch::async, ask);
        host.Wait();
        cancel.store(true);
        host.Pump([&] { return !host.closed; });
        Check(abandoned.get().empty(), "navigation cancels a visible prompt without leaking the answer");
    }
    const auto source = root / "payload.txt";
    const std::string payload(12000, 'x');
    std::ofstream(source, std::ios::binary) << payload;
    bool answered = false;
    CompressChoice choice;
    const auto compress = [&](int format) {
        answered = false;
        dialogs.ChooseCompression({L"payload", "payload.txt", "folder", false}, format, 3, {},
            [&](bool ok, CompressChoice result) { answered = ok; choice = std::move(result); });
        host.Wait();
    };
    compress(0);
    Check(host.options.size() == 3 && host.states.at("saved") == "0", "reopening the vault defaults to manual entry");
    host.Change("protect", "true");
    host.Change("volume", "2");
    host.Change("names", "false");
    host.Change("solid", "false");
    host.Answer("start");
    host.Wait();
    Check(!answered && host.notice && host.states["protect"] == "true",
          "empty encryption fields never silently create an unencrypted archive");
    Check(host.states["volume"] == "2" && host.states["names"] == "false" && host.states["solid"] == "false",
          "validation preserves volume, filename encryption and solid archive choices");
    host.Answer("cancel");
    compress(1);
    host.Change("protect", "true");
    host.Change("saved", "2");
    host.Answer("start");
    host.Pump([&] { return answered || host.closed; });
    Check(!answered && host.notice && host.states["protect"] == "true",
          "ZIP rejects a saved Unicode password before dispatch and keeps protection on");
    const std::string long_secret(100, 'Z');
    host.Change("password", long_secret);
    host.Change("confirm", long_secret);
    host.Answer("start");
    host.Pump([&] { return answered || host.closed; });
    Check(!answered && host.notice && host.states["protect"] == "true",
          "ZIP AES rejects a 100-byte manual password without truncation");
    host.Change("password", long_secret.substr(1));
    host.Change("confirm", long_secret.substr(1));
    host.Answer("start");
    Check(answered && choice.options.password.size() == 99, "ZIP AES accepts its 99-byte boundary");
    for (int format : {0, 1}) {
        compress(format);
        host.Change("protect", "true");
        host.Change("password", "ignored");
        host.Change("saved", format == 0 ? "2" : "1");
        Check(host.states["manual"] == "false" && host.states["mismatch"] == "false",
              "a saved selection replaces manual entry without revealing the secret");
        host.Answer("start");
        host.Pump([&] { return answered; });
        Check(choice.options.password == (format == 0 ? expected : L"two") && choice.options.encrypt_names == (format == 0),
              format == 0 ? "7z receives the selected Unicode password including spaces" :
                            "ZIP receives the updated ASCII password");
        const auto dest = root / (format ? "zip" : "7z");
        const auto out = root / (format ? "unzip" : "un7z");
        fs::create_directory(dest);
        fs::create_directory(out);
        const auto never = [] { return false; };
        const auto created = engine::Create({source.wstring()}, dest.wstring(), choice.name, choice.options, never, {});
        const auto archive = dest / choice.name;
        Check(created.status == engine::Status::Ok && fs::is_regular_file(archive),
              format ? "7-Zip worker created a ZIP archive" : "7-Zip worker created a 7z archive");
        const auto wrong = engine::Extract(archive.wstring(), out.wstring(), true, never, {},
            [](bool retry, std::wstring& value) { value = L"not-correct"; return !retry; });
        Check(wrong.status == engine::Status::WrongPassword, "the actual archive rejects an incorrect password");
        bool accepted = false;
        std::wstring password;
        bool session_copy = true;
        dialogs.AskPassword(archive.wstring(), true, true, [&](bool ok, std::wstring pw, bool keep) {
            session_copy = keep;
            accepted = ok; password = std::move(pw);
        });
        host.Wait();
        Check(host.notice && host.states["password"].empty(), "retry shows an error without leaking a password");
        host.Change("saved", format == 0 ? "2" : "1");
        host.Answer("ok");
        host.Pump([&] { return accepted; });
        Check(!session_copy, "vault entry is not copied into automatic session guesses");
        const auto extracted = engine::Extract(archive.wstring(), out.wstring(), false, never, {},
            [&](bool, std::wstring& value) { value = password; return true; });
        Check(extracted.status == engine::Status::Ok && Read(out / source.filename()) == payload,
              format ? "saved password extracts ZIP byte-for-byte" : "saved password extracts 7z byte-for-byte");
    }
    bool complete = false;
    dialogs.AskPassword(L"sample.7z", false, false, [&](bool ok, std::wstring value, bool keep) {
        complete = ok && value == L"two" && !keep;
    });
    host.Wait();
    host.Change("saved", "1");
    host.Answer("ok");
    host.Pump([&] { return complete; });
    Check(complete, "updated secret resolves by name with session memory disabled");
    compress(1);
    host.Change("protect", "true");
    host.Change("saved", "1");
    host.Change("format", "2");
    host.Answer("start");
    Check(answered && choice.options.password.empty() && choice.options.format == engine::Format::Tar,
          "switching to tar does not reuse a hidden password");

    // A second settings session changes the vault while a compression dialog is open.
    compress(0);
    host.Change("protect", "true");
    host.Change("saved", "1");
    Host other;
    Dialogs other_dialogs(other.Api(), [&](auto fn) { return other.Post(std::move(fn)); }, folder.wstring());
    other_dialogs.ManagePasswords();
    other.Wait();
    const auto before = Read(data);
    other.Answer("remove");
    other.Wait();
    other.Answer("cancel");
    other.Wait();
    Check(Read(data) == before, "cancelling deletion leaves the encrypted bytes intact");
    other.Answer("remove");
    other.Wait();
    other.Answer("delete");
    other.Wait();
    Check(other.options.size() == 2 && other.options[1] == "renamed", "deletion removes only the confirmed entry");
    other.Answer("close");
    host.Answer("start");
    host.Pump([&] { return answered || host.closed; });
    Check(!answered && host.notice && host.options.size() == 2 && host.states["protect"] == "true",
          "stale index cannot encrypt with a different key or downgrade to plaintext");
    host.Answer("cancel");
    dialogs.ManagePasswords();
    host.Wait();
    host.Change("label", "unsaved");
    host.Answer("close");
    const auto original = Read(data);
    auto damaged = original;
    damaged.back() ^= 0x31;
    std::ofstream(data, std::ios::binary | std::ios::trunc).write(damaged.data(), static_cast<std::streamsize>(damaged.size()));
    dialogs.ManagePasswords();
    host.Wait();
    Check(host.buttons.size() == 1 && Read(data) == damaged, "corrupt vault is blocked without overwriting it");
    host.Answer("close");
    complete = false;
    dialogs.AskPassword(L"sample.7z", false, false, [&](bool ok, std::wstring value, bool keep) {
        complete = ok && value == L"manual" && !keep;
    });
    host.Wait();
    host.Change("password", "manual");
    host.Answer("ok");
    Check(complete && Read(data) == damaged, "manual entry remains available when DPAPI rejects the vault");
    std::ofstream(data, std::ios::binary | std::ios::trunc).write(original.data(), static_cast<std::streamsize>(original.size()));
    for (const auto language : {"zh-CN", "zh-TW", "en-US"}) {
        text::SetHostLanguage(language);
        dialogs.ManagePasswords();
        host.Wait();
        Check(host.masks && host.options.size() == 2 && host.options[1] == "renamed" &&
              !host.options[0].empty(), "localized manager model and cancelled change");
        host.Answer("close");
    }
    Check(std::distance(fs::directory_iterator(folder), fs::directory_iterator{}) == 1, "no abandoned lock or temporary file");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const auto root = fs::absolute(argv[1]);
    if (!fs::create_directory(root)) return 2;
    int status = 0;
    try { Test(root); TestBatch(root); TestPresetsAndSave(root); }
    catch (const std::exception& e) {
        std::printf("[FAIL] %s\n", e.what());
        status = 1;
    }
    engine::ShutdownWorkers();
    return status;
}
