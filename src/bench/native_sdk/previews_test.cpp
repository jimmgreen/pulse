#include "../../app/extensions/native/previews_adapter.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
using namespace pulse::extensions::native;
namespace {
int failures = 0, passes = 0;
void Check(bool value, const char* label) { std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label); value ? ++passes : ++failures; }
PulseStringView View(const char* text) { return {text, static_cast<uint32_t>(std::strlen(text))}; }
struct Provider {
    std::atomic<int> entered{0}, returned{0};
    std::atomic<bool> hold{false}, cancelled{false};
    std::atomic<int> mode{0};
    static PulseStatus PULSE_CALL Run(void* user, const PulsePreviewRequest* request) {
        auto& self = *static_cast<Provider*>(user); ++self.entered;
        while (self.hold) { if (request->cancelled(request->context)) self.cancelled = true; std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        PulseStatus status = PULSE_OK;
        const int mode = self.mode;
        if (mode == 2) status = PULSE_ERROR_LOAD;
        else if (mode != 3) {
            PulsePreviewResult result{}; result.size = sizeof(result);
            if (mode >= 12) {
                char text[] = "Preview model";
                PulseUiModelNode root{}; root.size = sizeof(root); root.type = PULSE_UI_MODEL_BUTTON;
                root.id = View("preview-button"); root.text = {1, View(text)}; root.command = {1, View("update")};
                PulseUiState state{View("message"), View("before")};
                PulseUiState update{View("message"), View("after")};
                PulseUiModelAction action{}; action.size = sizeof(action); action.id = View("update");
                action.updates = &update; action.update_count = 1;
                PulseUiModelTree tree{}; tree.size = sizeof(tree); tree.root = &root;
                tree.states = &state; tree.state_count = 1; tree.actions = &action; tree.action_count = 1;
                const auto command = View("native-callback");
                if (mode == 13) root.type = PULSE_UI_MODEL_COUNT;
                if (mode == 14) { tree.commands = &command; tree.command_count = 1; }
                result.kind = PULSE_PREVIEW_UI_MODEL; result.model = &tree;
                status = request->publish(request->context, &result); text[0] = 'X';
            } else if (mode == 1 || mode == 5) {
                uint8_t pixels[]{1,2,3,255};
                result.kind = PULSE_PREVIEW_BITMAP; result.width = 1; result.height = 1; result.stride = 4;
                result.pixels = pixels; result.byte_count = mode == 5 ? 3 : 4;
                status = request->publish(request->context, &result); pixels[0] = 200;
            } else {
                char name[] = "folder/file.txt";
                PulsePreviewArchiveEntry row{View(name), 12, 7, 0, PULSE_PREVIEW_ENTRY_ENCRYPTED};
                result.kind = PULSE_PREVIEW_ARCHIVE; result.format = View("fixture"); result.incomplete = 1;
                result.entries = &row; result.entry_count = mode == 4 ? 0u : mode == 6 ? 4097u : 1u;
                const std::string long_format(128, 'F');
                if (mode == 7) result.format = View("");
                if (mode == 8) result.format = View("bad\tformat");
                if (mode == 9) result.format = View("bad\nformat");
                if (mode == 10) result.format = View("bad\x7f");
                if (mode == 11) result.format = View(long_format.c_str());
                status = request->publish(request->context, &result); name[0] = 'X';
            }
        }
        ++self.returned; return status;
    }
};
bool Wait(const std::function<bool()>& ready) {
    auto end = GetTickCount64() + 5000;
    do { if (ready()) return true; Sleep(1); } while (GetTickCount64() < end);
    return false;
}
}
int main() {
    HWND owner = reinterpret_cast<HWND>(1);
    Provider provider;
    PreviewsAdapter adapter(owner, [] { return true; });
    PulsePreviewV1 api{};
    PulsePreviewV2 api2{};
    Check(adapter.Query(1, &api, sizeof(api)) == PULSE_OK &&
          adapter.Query(2, &api, sizeof(api)) == PULSE_ERROR_ARGUMENT &&
          adapter.Query(2, &api2, sizeof(api2)) == PULSE_OK &&
          adapter.Query(3, &api2, sizeof(api2)) == PULSE_ERROR_ABI, "query validates ABI V1/V2");
    PulsePreviewProvider descriptor{sizeof(descriptor), View(".zip"), Provider::Run, &provider};
    PulsePreviewProviderId id = 0, duplicate = 0;
    Check(api.register_provider(api.context, &descriptor, &id) == PULSE_OK && id, "provider registration");
    Check(api.register_provider(api.context, &descriptor, &duplicate) == PULSE_ERROR_STATE && !duplicate, "same owner duplicate extension rejected");
    auto invalid_descriptor = descriptor; invalid_descriptor.extension = View("ZIP");
    Check(api.register_provider(api.context, &invalid_descriptor, &duplicate) == PULSE_ERROR_ARGUMENT && !duplicate &&
        api.register_provider(api.context, nullptr, &duplicate) == PULSE_ERROR_ARGUMENT, "invalid extension and missing descriptor rejected");
    Check(PreviewsAdapter::Available(owner, L"C:\\a.ZIP") && !PreviewsAdapter::Available(reinterpret_cast<HWND>(2), L"C:\\a.zip"), "availability respects owner and case");
    PulseStatus wrong = PULSE_OK; PreviewResponse wrong_request;
    std::thread other([&] { wrong = api.unregister_provider(api.context, id); wrong_request = PreviewsAdapter::Request(owner, L"C:\\a.zip", 0, 0, 64, 1); }); other.join();
    Check(wrong == PULSE_ERROR_STATE && wrong_request.status == PreviewStatus::Unavailable, "wrong thread cannot reach owner registry");
    auto request = [&](uint64_t surface, const wchar_t* path = L"C:\\a.zip", uint64_t modified = 1, uint64_t size = 2, uint32_t pixels = 64) {
        return PreviewsAdapter::Request(owner, path, modified, size, pixels, surface);
    };
    PreviewResponse response;
    Check(Wait([&] { response = request(1); return response.status != PreviewStatus::Pending; }) && response.status == PreviewStatus::Ready &&
        response.result->entries[0].path == L"folder/file.txt" && response.result->entries[0].encrypted && response.result->archive_text &&
        response.result->archive_text->find(L"PULSEARC") == 0, "archive payload copied and serialized on worker");
    const auto initial = provider.entered.load(); request(1);
    Check(provider.entered == initial, "complete file identity caches result");
    Check(Wait([&] { return request(1, L"C:\\a.zip", 2, 2, 64).status == PreviewStatus::Ready; }) && provider.entered == initial + 1, "modified identity invalidates cache");
    Check(Wait([&] { return request(1, L"C:\\a.zip", 2, 3, 128).status == PreviewStatus::Ready; }) && provider.entered == initial + 2, "size and requested pixels invalidate cache");
    provider.hold = true; provider.cancelled = false;
    const auto before_hold = provider.entered.load();
    request(2); Check(Wait([&] { return provider.entered > before_hold; }), "worker unload gate becomes active");
    const auto before = provider.entered.load();
    request(2, L"C:\\b.zip"); request(2, L"C:\\c.zip");
    Check(Wait([&] { return provider.cancelled.load(); }) && provider.entered <= before + 1, "surface replacement cancels stale workers and bounds concurrency");
    provider.hold = false;
    Check(Wait([&] { response = request(2, L"C:\\c.zip"); return response.status == PreviewStatus::Ready; }), "latest deferred surface completes after capacity frees");
    provider.hold = true; provider.cancelled = false; const auto before_cancel = provider.entered.load(); request(3);
    Check(Wait([&] { return provider.entered > before_cancel; }), "cancel test worker starts");
    Check(request(3, L"C:\\unsupported.txt").status == PreviewStatus::Unavailable && Wait([&] { return provider.cancelled.load(); }), "unsupported replacement cancels previous job");
    provider.hold = false; Check(Wait([&] { return !adapter.CallbackActive(); }), "cancelled worker fully returns");
    for (int mode : {1,2,3,4,5,6,7,8,9,10,11,12,13,14}) {
        provider.mode = mode; PreviewsAdapter::Cancel(owner, 4);
        Check(Wait([&] { response = request(4); return response.status != PreviewStatus::Pending; }), "provider completion is observable");
        if (mode == 1) Check(response.status == PreviewStatus::Ready && response.result->pixels[0] == 1, "bitmap bytes copied");
        else if (mode == 4) Check(response.status == PreviewStatus::Ready && response.result->entries.empty(), "empty archive succeeds");
        else if (mode == 11) Check(response.status == PreviewStatus::Ready && response.result->format.size() == 128, "128-byte valid format accepted");
        else if (mode == 12) Check(response.status == PreviewStatus::Ready && response.result->model &&
            response.result->model->root.text == "Preview model" && response.result->model->actions.size() == 1 &&
            response.result->model->actions[0].updates[0].value == "after", "UI model copied with parsed local state action");
        else if (mode == 14) Check(response.status == PreviewStatus::Failed && response.error == PULSE_ERROR_UNAVAILABLE,
            "UI model native callbacks rejected without publishing");
        else Check(response.status == PreviewStatus::Failed, "provider error, absent output or invalid payload fails");
    }
    Check(request(5, L"relative.zip").error == PULSE_ERROR_ARGUMENT && request(5, L"C:\\a.zip", 1, 2, 4097).error == PULSE_ERROR_ARGUMENT,
        "path and pixel input limits checked");
    Check(request(5, L"\\\\server\\a.zip").error == PULSE_ERROR_ARGUMENT &&
        request(5, L"\\\\.\\device.zip").error == PULSE_ERROR_ARGUMENT,
        "malformed UNC and device namespace paths rejected");
    provider.mode = 0; provider.hold = true; provider.cancelled = false; const auto before_close = provider.entered.load(); request(6);
    Check(Wait([&] { return provider.entered > before_close; }), "close test worker active");
    adapter.Close();
    Check(adapter.CallbackActive() && !PreviewsAdapter::Available(owner, L"C:\\a.zip") && Wait([&] { return provider.cancelled.load(); }), "close immediately cancels but retains unload gate until return");
    provider.hold = false;
    Check(Wait([&] { return !adapter.CallbackActive(); }), "worker return releases unload gate");
    Provider second; PreviewsAdapter fresh(owner, [] { return true; }); fresh.Query(1, &api, sizeof(api)); descriptor.user = &second;
    Check(api.register_provider(api.context, &descriptor, &id) == PULSE_OK, "closed provider no longer reserves extension");
    Check(Wait([&] { return request(7).status == PreviewStatus::Ready; }), "replacement provider can serve owner");
    Check(api.unregister_provider(api.context, id) == PULSE_OK && request(7).status == PreviewStatus::Unavailable, "unregister invalidates cached result");
    Check(api.register_provider(api.context, &descriptor, &id) == PULSE_OK, "provider registers for draining test");
    second.hold = true;
    const auto second_before = second.entered.load();
    request(8); request(9); request(10);
    Check(Wait([&] { return second.entered == second_before + 2; }), "two workers run while third surface waits");
    second.hold = false;
    Check(Wait([&] { fresh.Poll(); return second.entered == second_before + 3 && !fresh.CallbackActive(); }),
        "UI poll starts deferred surface without another request");
    second.hold = true; second.cancelled = false;
    const auto unregister_before = second.entered.load(); request(11);
    Check(Wait([&] { return second.entered > unregister_before; }), "unregister test enters callback");
    Check(api.unregister_provider(api.context, id) == PULSE_ERROR_STATE && !PreviewsAdapter::Available(owner, L"C:\\a.zip") &&
        Wait([&] { return second.cancelled.load(); }), "unregister retires and cancels but requires userdata until callback drains");
    second.hold = false;
    Check(Wait([&] { return !fresh.CallbackActive(); }) && api.unregister_provider(api.context, id) == PULSE_OK,
        "unregister retry succeeds only after provider return");

    // V2 rich formats (TEXT/MARKDOWN/TABLE/TREE/HEX), VFS path acceptance, and interactive UI_MODEL commands.
    {
        struct V2Provider {
            std::atomic<int> mode{0};
            std::string last_cmd_path;
            std::string last_cmd_id;
            uint64_t last_surface_id = 0;
            PulsePreviewV2 api2{};
            static PulseStatus PULSE_CALL Run(void* user, const PulsePreviewRequest* req) noexcept {
                auto& self = *static_cast<V2Provider*>(user);
                const int m = self.mode.load();
                PulsePreviewResult res{};
                res.size = sizeof(res);
                if (m == 0) {
                    res.kind = PULSE_PREVIEW_TEXT;
                    res.text_content = View("hello v2 text");
                } else if (m == 1) {
                    res.kind = PULSE_PREVIEW_MARKDOWN;
                    res.text_content = View("# Heading\n\nBody text");
                } else if (m == 2) {
                    res.kind = PULSE_PREVIEW_TABLE;
                    res.format = View("csv");
                    res.text_content = View("name,val\na,1\nb,2\n");
                } else if (m == 3) {
                    res.kind = PULSE_PREVIEW_TREE;
                    res.format = View("json");
                    res.text_content = View(R"({"alpha":1,"nested":{"beta":true}})");
                } else if (m == 4) {
                    res.kind = PULSE_PREVIEW_HEX;
                    static const uint8_t bytes[4] = {0x00, 0x41, 0x7F, 0xFF};
                    res.text_content = PulseStringView{reinterpret_cast<const char*>(bytes), 4};
                } else {
                    PulseUiState st{View("count"), View("0")};
                    PulseStringView cmd = View("inc");
                    PulseUiModelNode root{};
                    root.size = sizeof(root);
                    root.type = PULSE_UI_MODEL_BUTTON;
                    root.id = View("btn");
                    root.text = {1, View("Click")};
                    root.command = {1, cmd};
                    PulseUiModelTree tree{sizeof(tree), &root, &st, 1, nullptr, 0, &cmd, 1, nullptr, 0};
                    res.kind = PULSE_PREVIEW_UI_MODEL;
                    res.model = &tree;
                    return req->publish(req->context, &res);
                }
                return req->publish(req->context, &res);
            }
            static void PULSE_CALL OnCmd(void* user, uint64_t surface_id, PulseStringView path,
                                         PulseStringView cmd) noexcept {
                auto& self = *static_cast<V2Provider*>(user);
                self.last_surface_id = surface_id;
                self.last_cmd_path.assign(path.data ? path.data : "", path.length);
                self.last_cmd_id.assign(cmd.data ? cmd.data : "", cmd.length);
                PulseUiState next{View("count"), View("1")};
                (void)self.api2.set_states(self.api2.context, surface_id, &next, 1);
            }
        } v2p;
        PreviewsAdapter v2_adapter(owner, [] { return true; });
        Check(v2_adapter.Query(PULSE_PREVIEW_VERSION_2, &v2p.api2, sizeof(v2p.api2)) == PULSE_OK, "V2 query succeeds");
        PulsePreviewProviderV2 desc2{sizeof(desc2), View(".v2doc"), V2Provider::Run, &v2p, 0, V2Provider::OnCmd};
        PulsePreviewProviderId v2_id = 0;
        Check(v2p.api2.register_provider_v2(v2p.api2.context, &desc2, &v2_id) == PULSE_OK && v2_id != 0,
              "V2 register_provider_v2 succeeds");
        const wchar_t* vfs_path = L"pulse:vfs:com.test.vfs/mount1/sub/demo.v2doc";
        Check(PreviewsAdapter::Available(owner, vfs_path), "VFS path with dotted package id is preview-eligible");

        v2p.mode = 0;
        Check(Wait([&] { response = request(20, vfs_path, 1, 13, 64); return response.status != PreviewStatus::Pending; }) &&
                  response.status == PreviewStatus::Ready && response.result->kind == PULSE_PREVIEW_TEXT &&
                  response.result->payload_text && *response.result->payload_text == L"hello v2 text",
              "V2 TEXT preview succeeds on VFS path");

        v2p.mode = 1;
        Check(Wait([&] { response = request(21, L"C:\\doc.v2doc", 2, 20, 64); return response.status != PreviewStatus::Pending; }) &&
                  response.status == PreviewStatus::Ready && response.result->kind == PULSE_PREVIEW_MARKDOWN &&
                  response.result->payload_text && !response.result->payload_text->empty(),
              "V2 MARKDOWN preview parses markdown document on worker");

        v2p.mode = 2;
        Check(Wait([&] { response = request(22, L"C:\\tbl.v2doc", 3, 20, 64); return response.status != PreviewStatus::Pending; }) &&
                  response.status == PreviewStatus::Ready && response.result->kind == PULSE_PREVIEW_TABLE &&
                  response.result->payload_text && response.result->payload_text->find(L"PULSETBL\t1") == 0,
              "V2 TABLE preview serializes CSV to PULSETBL");

        v2p.mode = 3;
        Check(Wait([&] { response = request(23, L"C:\\tree.v2doc", 4, 20, 64); return response.status != PreviewStatus::Pending; }) &&
                  response.status == PreviewStatus::Ready && response.result->kind == PULSE_PREVIEW_TREE &&
                  response.result->payload_text && response.result->payload_text->find(L"PULSETREE\t1") == 0,
              "V2 TREE preview serializes JSON to PULSETREE");

        v2p.mode = 4;
        Check(Wait([&] { response = request(24, L"C:\\bin.v2doc", 5, 4, 64); return response.status != PreviewStatus::Pending; }) &&
                  response.status == PreviewStatus::Ready && response.result->kind == PULSE_PREVIEW_HEX &&
                  response.result->payload_text && response.result->payload_text->find(L"00 41 7F FF") != std::wstring::npos,
              "V2 HEX preview formats raw bytes including NUL");

        v2p.mode = 5;
        Check(Wait([&] { response = request(25, L"C:\\ui.v2doc", 6, 10, 64); return response.status != PreviewStatus::Pending; }) &&
                  response.status == PreviewStatus::Ready && response.result->kind == PULSE_PREVIEW_UI_MODEL &&
                  response.result->model != nullptr && response.result->interactive,
              "V2 interactive UI_MODEL preview allows declared commands");

        std::string applied_state_val;
        PreviewSurfaceCallbacks cbs;
        cbs.is_open = [] { return true; };
        cbs.set_states = [&](const std::vector<pulse::extensions::UiStateEntry>& updates) {
            if (!updates.empty()) applied_state_val = updates[0].value;
            return true;
        };
        cbs.update_model = [](const pulse::extensions::UiTree&) { return true; };
        PreviewsAdapter::AttachSurface(owner, 25, std::move(cbs));
        Check(PreviewsAdapter::CommandEnabled(owner, 25, "inc") && !PreviewsAdapter::CommandEnabled(owner, 25, "other"),
              "V2 interactive surface exposes declared command whitelist");
        PreviewsAdapter::DispatchCommand(owner, 25, "inc");
        Check(v2p.last_surface_id == 25 && v2p.last_cmd_id == "inc" && v2p.last_cmd_path == "C:\\ui.v2doc" &&
                  applied_state_val == "1",
              "V2 DispatchCommand invokes on_command and reentrant set_states updates surface");
        PreviewsAdapter::DetachSurface(owner, 25);
        v2_adapter.Close();
    }

    std::printf("%d PASS, %d FAIL\n", passes, failures); return failures ? 1 : 0;
}
