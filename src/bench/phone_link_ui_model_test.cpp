#include "../app/phone_link_ui_model.h"
#include "../ui/ui_view_model.h"

#include <cstdio>

namespace {
int failures = 0;
void Check(bool good, const char* check) {
    std::printf("[%s] %s\n", good ? "PASS" : "FAIL", check);
    if (!good) ++failures;
}

void CheckInlineSettingsLayout() {
    using namespace pulse::ui;
    using Action = PhoneLinkAction;
    using Kind = PhoneLinkRowView::Kind;
    PhoneLinkSettingsView view;
    auto& connection = view.sections.emplace_back();
    auto& enabled = connection.rows.emplace_back();
    enabled.kind = Kind::Switch;
    enabled.title = L"Enable Phone Link";
    enabled.toggle = Action::Enable;
    auto& queue = view.sections.emplace_back();
    queue.title = L"File transfers";
    auto& task = queue.rows.emplace_back();
    task.kind = Kind::Transfer;
    task.title = L"谱架.txt";
    task.transfer = 6;
    task.buttons = {{Action::AcceptTransfer, L"Receive and save as…", true},
                    {Action::RejectTransfer, L"Decline", false}};
    queue.rows.emplace_back().kind = Kind::Text;

    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        const PhoneLinkSettingsMetrics metrics{
            [scale](std::wstring_view, float) { return 24.0f * scale; },
            [scale](std::wstring_view) { return 138.0f * scale; }
        };
        const float width = 294.0f * scale;
        const auto layout = LayoutPhoneLinkSettings(view, 0.0f, width, 36.0f * scale, scale, metrics);
        const auto& positions = layout.sections[1].rows[0];
        const auto& first = positions.buttons[0];
        const auto& second = positions.buttons[1];
        Check(first.bottom < second.top && first.right < width && second.right < width,
              "narrow settings wrap actions inside their card");
        const auto accept_hit = HitPhoneLinkSettings(view, layout, first.left + scale, first.top + scale);
        const auto disabled_hit = HitPhoneLinkSettings(view, layout, second.left + scale, second.top + scale);
        Check(accept_hit.region == HitTestResult::PhoneLinkSettings &&
              accept_hit.index == static_cast<int>(Action::AcceptTransfer) && accept_hit.sub_index == 6 &&
              disabled_hit.region == HitTestResult::None, "route the enabled inline action to the matching file row");
        const auto& editor = layout.text;
        Check(editor.top > positions.card.bottom && editor.bottom < layout.bottom,
              "inline text stays inside the page scroll extent");
    }
}
}

int main() {
    using namespace pulse;
    using namespace pulse::phone_link::ui_model;
    json::Value reply;
    const bool valid = json::Parse(R"({"connected":true,"files":{"supported":true,"session":"s1","tasks":[
        {"id":"offer","name":"合成乐谱.txt","direction":"receive","state":"offered","size":120,"bytes":0},
        {"id":"done","name":"same-name.txt","direction":"receive","state":"completed","path":"C:\\fixture\\done.txt"}]}})", reply);
    Check(valid, "parse synthetic file snapshot");
    Snapshot state;
    state.Set(std::move(reply));
    const auto* offer = state.Find({"s1", "offer"});
    Check(offer && offer->receive && offer->state == "offered" && offer->size == 120, "route incoming task by file session and ID");
    const auto* completed = state.Find({"s1", "done"});
    Check(completed && completed->path == L"C:\\fixture\\done.txt" && Terminal(completed->state), "expose completed receive path");

    Check(json::Parse(R"({"connected":true,"files":{"supported":true,"session":"s2","tasks":[
        {"id":"offer","direction":"receive","state":"offered"}]}})", reply), "parse replacement connection snapshot");
    state.Set(std::move(reply));
    Check(!state.Find({"s1", "offer"}) && state.Find({"s2", "offer"}), "replace session without reusing stale consent");

    const auto batch = QueueCommand("s2", {L"C:\\fixture files\\谱面.txt", L"\\\\?\\D:\\scores\\take 2.txt"});
    Check(json::Parse(json::Serialize(batch), reply), "serialize queue batch as JSON");
    const auto& paths = Field(reply, "paths");
    Check(reply.get_string("action") == "queue_files" && reply.get_string("session") == "s2" &&
          paths.size() == 2 && json::Wide(paths.at(0).as_string()) == L"C:\\fixture files\\谱面.txt" &&
          json::Wide(paths.at(1).as_string()) == L"\\\\?\\D:\\scores\\take 2.txt", "preserve Unicode and batch order");
    Check(IsLocalFilePath(L"C:\\fixture\\a.txt") && IsLocalFilePath(L"\\\\?\\D:\\fixture\\a.txt") &&
          !IsLocalFilePath(L"\\\\server\\share\\a.txt") && !IsLocalFilePath(L"pulse:device:example") &&
          !IsLocalFilePath(L"C:relative.txt"), "reject virtual, UNC and drive-relative selections");

    auto code = json::Value::Object();
    auto matrix = json::Value::Array();
    for (size_t row = 0; row != 21; ++row) matrix.push(std::string(21, row % 2 == 0 ? '0' : '1'));
    code.set("matrix", matrix);
    Check(QrRows(code).size() == 21, "accept a square QR matrix with valid modules");
    auto malformed = json::Value::Array();
    for (size_t row = 0; row != 21; ++row) malformed.push(std::string(21, row == 3 ? 'x' : '1'));
    code.set("matrix", std::move(malformed));
    Check(QrRows(code).empty(), "reject malformed matrix data before rendering");

    const auto action = TaskCommand("file_accept", {"s2", "offer"});
    Check(action.get_string("session") == "s2" && action.get_string("id") == "offer", "bind acceptance to original request");
    const auto pair = PairingCommand("original-request", false);
    Check(pair.get_string("request_id") == "original-request" && !pair.get_bool("accept", true),
          "decline only the displayed pairing request");
    CheckInlineSettingsLayout();
    return failures ? 1 : 0;
}
