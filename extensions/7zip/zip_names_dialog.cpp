#include "dialogs.h"
#include "text.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <thread>

namespace {
using T = text::Id;
using N = PulseUiModelNode;
using pulse::sdk::View;
using pulse::sdk::ModelNode;
using Samples = std::array<std::string, 3>;
struct Encoding { uint32_t page; T label; };
constexpr Encoding kPages[] = {
    {0, T::ArchiveZipDefault}, {936, T::ArchiveZipGbk}, {950, T::ArchiveZipBig5}, {932, T::ArchiveZipJapanese},
    {65001, T::ArchiveZipUtf8}, {437, T::ArchiveZipDos}, {1252, T::ArchiveZipWestern}
};
uint32_t Page(const Dialogs::States& values) {
    const auto it = values.find("page");
    if (it == values.end() || it->second.size() != 1) return 0;
    const auto index = static_cast<size_t>(it->second[0] - '0');
    return index < std::size(kPages) ? kPages[index].page : 0;
}
std::string Display(std::wstring value) {
    if (value.size() > 96) {
        size_t cut = value.size() - 92;
        if (IS_LOW_SURROGATE(value[cut])) ++cut;
        value = L"…" + value.substr(cut);
    }
    for (auto& ch : value) if (ch < 32) ch = L' ';
    const auto size = static_cast<int>(value.size());
    int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), size, nullptr, 0, nullptr, nullptr);
    std::string out(bytes, '\0');
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, value.data(), size, out.data(), bytes, nullptr, nullptr);
    return out;
}
void SetSample(const PulseDialogsV1& api, uint64_t id, const Samples& files) {
    const PulseUiState values[] = {{View("file0"), View(files[0])}, {View("file1"), View(files[1])}, {View("file2"), View(files[2])}};
    api.set_states(api.context, id, values, 3);
}
} // namespace

// One worker for the open picker. Selecting an encoding supersedes the prior
// request, including replies already queued on the owner's dispatch thread.
class Dialogs::NameReader {
    std::mutex lock_;
    std::condition_variable ready_;
    std::function<void()> next_;
    bool quit_ = false;
    std::shared_ptr<std::atomic<bool>> cancelled_;
    std::thread worker_;
public:
    NameReader() : worker_([this] {
        for (;;) {
            std::function<void()> next;
            {
                std::unique_lock lock(lock_);
                ready_.wait(lock, [&] { return quit_ || next_; });
                if (quit_) return;
                next = std::exchange(next_, {});
            }
            try { next(); } catch (...) {}
        }
    }) {}
    ~NameReader() {
        Cancel();
        { std::lock_guard lock(lock_); quit_ = true; }
        ready_.notify_one();
        worker_.join();
    }
    void Cancel() {
        if (cancelled_) cancelled_->store(true);
    }
    void Read(pulse::sdk::DispatchQueue& dispatch, PulseDialogsV1 api, const std::wstring& archive,
              uint64_t id, uint32_t cp) {
        Cancel();
        const auto cancelled = cancelled_ = std::make_shared<std::atomic<bool>>(false);
        SetSample(api, id, {text::Get(T::ArchiveZipReading), {}, {}});
        std::lock_guard lock(lock_);
        next_ = [cancelled, &dispatch, api, archive, id, cp] {
            if (cancelled->load()) return;
            auto budget = engine::PreviewBudget();
            budget.zip_code_page = cp;
            budget.expand_wrappers = false;
            const auto result = engine::List(archive, [cancelled] { return cancelled->load(); },
                [](bool, std::wstring&) { return false; }, 256, budget);
            if (cancelled->load()) return;
            Samples files{};
            size_t used = 0;
            if (result.status == engine::Status::Ok) {
                for (bool non_ascii : {true, false}) {
                    for (const auto& entry : result.entries) {
                        if (used == files.size()) break;
                        if (entry.path.empty() || entry.link ||
                            std::any_of(entry.path.begin(), entry.path.end(), [](wchar_t c) { return c > 127; }) != non_ascii) continue;
                        files[used++] = Display(entry.path);
                    }
                }
            }
            if (!used) files[0] = text::Get(T::ArchiveZipNoPreview);
            dispatch.Post([cancelled, api, id, files] { if (!cancelled->load()) SetSample(api, id, files); });
        };
        ready_.notify_one();
    }
};

void Dialogs::ChooseZipNames(pulse::sdk::DispatchQueue& dispatch, const std::wstring& archive, bool can_browse,
                             std::function<void(uint32_t, bool)> chosen) {
    if (!name_reader_) name_reader_ = std::make_shared<NameReader>();
    auto request = std::make_shared<Request>();
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Get(T::ArchiveZipFix);
    request->message = text::Get(T::ArchiveZipNote);
    request->subject_kind = PULSE_DIALOG_SUBJECT_ARCHIVE;
    request->subject = Display(std::filesystem::path(archive).filename().wstring());
    request->width = 510;
    request->height = 400;
    request->buttons = {{"extract", text::Get(T::ArchiveZipTo), PULSE_DIALOG_BUTTON_PRIMARY}};
    if (can_browse) request->buttons.push_back({"browse", text::Get(T::ArchiveZipOpen), PULSE_DIALOG_BUTTON_STANDARD});
    request->cancel_button = static_cast<uint32_t>(request->buttons.size());
    request->buttons.push_back({"cancel", text::Get(T::Cancel), PULSE_DIALOG_BUTTON_STANDARD});
    std::vector<ModelNode> lines;
    for (int i = 0; i < 3; ++i) {
        const auto key = "file" + std::to_string(i);
        lines.push_back(ModelNode(PULSE_UI_MODEL_TEXT, key).String(&N::binding, "state." + key));
    }
    std::vector<std::string> encodings;
    for (const auto& item : kPages) encodings.emplace_back(text::Get(item.label));
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "encoding-root").Int(&N::gap, 10).Children({
        ModelNode(PULSE_UI_MODEL_TEXT, "page-name").String(&N::text, text::Get(T::ArchiveZipEncoding)),
        ModelNode(PULSE_UI_MODEL_SELECT, "page-picker").String(&N::state, "page").String(&N::text, text::Get(T::ArchiveZipEncoding))
            .Options(std::move(encodings)),
        ModelNode(PULSE_UI_MODEL_TEXT, "sample-title").String(&N::text, text::Get(T::ArchiveZipPreview)),
        ModelNode(PULSE_UI_MODEL_GROUP, "examples").Bool(&N::bordered, true).Int(&N::gap, 6).Children(std::move(lines))}));
    request->tree->State("page", "0").State("file0", text::Get(T::ArchiveZipReading)).State("file1", "").State("file2", "");
    const auto read = [this, &dispatch, archive](uint64_t id, uint32_t page) { name_reader_->Read(dispatch, api_, archive, id, page); };
    request->shown = [read](uint64_t id) { read(id, 0); };
    request->on_change = [read](Dialogs&, uint64_t id, const States& changes, const States&) {
        if (changes.contains("page")) read(id, Page(changes));
    };
    request->on_closed = [this, chosen = std::move(chosen), can_browse](bool ok, const std::string& button, const States& states) {
        name_reader_->Cancel();
        if (ok && (button == "extract" || (button == "browse" && can_browse))) chosen(Page(states), button == "browse");
    };
    Enqueue(std::move(request));
}
