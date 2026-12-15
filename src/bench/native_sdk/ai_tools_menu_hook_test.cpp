// Standalone unit & contract tests for Batch 3 L2-D:
//   - pulse.ai.tools V1 (ai_tool_registry + ai_tools_adapter): zero GUI DLL deps
//   - MCP ToolBroker dynamic ext__* routing + zero-regression 12 built-in tools
//   - pulse.commands V3 + 30ms timeout & 3-strike 30s circuit breaker context_menu_hook
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../../../sdk/native/include/pulse/ai_tools.h"
#include "../../../sdk/native/include/pulse/commands.h"
#include "../../app/ai_broker.h"
#include "../../app/ai_settings.h"
#include "../../app/extensions/ai_tool_registry.h"
#include "../../app/extensions/native/ai_tools_adapter.h"
#include "../../app/extensions/native/commands_adapter.h"
#include "../../app/extensions/native/context_menu_hook.h"
#include "../../app/extensions/native/diagnostics_adapter.h"
#include "../../ai_host/mcp_tools.h"
#include "../../common/json_value.h"
#include "../../ipc/ai_tool_protocol.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace pulse;
using namespace pulse::extensions;
using namespace pulse::extensions::native;
namespace ai_tools = pulse::extensions::ai_tools;
namespace app_ai = pulse::app::ai;
namespace proto = pulse::ipc::ai;

int g_passed = 0;
int g_failed = 0;

void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    std::fflush(stdout);
    if (ok) ++g_passed;
    else ++g_failed;
}

PulseStringView Sv(const char* s) noexcept {
    return PulseStringView{s, s ? static_cast<uint32_t>(std::strlen(s)) : 0u};
}

PulseStringView Sv(const std::string& s) noexcept {
    return PulseStringView{s.data(), static_cast<uint32_t>(s.size())};
}

// -------------------------------------------------------------------------
// 1. C ABI Layout Compatibility (PulseCommandsV1/V2/V3 & PulseAiToolsV1)
// -------------------------------------------------------------------------
void TestAbiLayout() {
    Check(offsetof(PulseCommandsV3, size) == offsetof(PulseCommandsV1, size) &&
          offsetof(PulseCommandsV3, version) == offsetof(PulseCommandsV1, version) &&
          offsetof(PulseCommandsV3, context) == offsetof(PulseCommandsV1, context) &&
          offsetof(PulseCommandsV3, register_command) == offsetof(PulseCommandsV1, register_command) &&
          offsetof(PulseCommandsV3, unregister_command) == offsetof(PulseCommandsV1, unregister_command),
          "ABI: PulseCommandsV3 preserves PulseCommandsV1 prefix byte-for-byte");

    Check(offsetof(PulseCommandsV3, update_command) == offsetof(PulseCommandsV2, update_command) &&
          offsetof(PulseCommandsV3, set_command_flags) == offsetof(PulseCommandsV2, set_command_flags) &&
          sizeof(PulseCommandsV1) < sizeof(PulseCommandsV2) &&
          sizeof(PulseCommandsV2) < sizeof(PulseCommandsV3),
          "ABI: PulseCommandsV3 preserves PulseCommandsV2 prefix and extends strictly at tail");

    Check(std::string_view(PULSE_AI_TOOLS_INTERFACE) == "pulse.ai.tools" &&
          PULSE_AI_TOOLS_VERSION_1 == 1u &&
          PULSE_COMMANDS_VERSION_3 == 3u &&
          PULSE_AI_RISK_EXTERNAL == 0u &&
          PULSE_AI_RISK_READ_ONLY == 1u,
          "ABI: interface names, versions, and risk constants match spec");
}

// -------------------------------------------------------------------------
// 2. pulse.ai.tools V1: Schema validation, quotas, clamping, worker & cancel
// -------------------------------------------------------------------------
struct EchoToolState {
    DWORD ui_thread = 0;
    std::atomic<DWORD> worker_thread{0};
    std::atomic<int> calls{0};
    std::atomic<bool> saw_cancel{false};
    std::atomic<bool> hold_in_flight{false};
    bool return_oversized = false;
    bool return_non_object = false;
    bool try_spoof_trusted = false;
    bool sleep_until_cancel = false;
};

PulseStatus PULSE_CALL EchoToolInvoke(void* user, const PulseAiToolInvocation* inv) {
    auto* st = static_cast<EchoToolState*>(user);
    if (!st || !inv) return PULSE_ERROR_ARGUMENT;
    st->worker_thread.store(GetCurrentThreadId(), std::memory_order_release);
    st->calls.fetch_add(1, std::memory_order_acq_rel);

    if (st->sleep_until_cancel) {
        st->hold_in_flight.store(true, std::memory_order_release);
        for (int i = 0; i < 200; ++i) {
            if (inv->is_cancelled && inv->is_cancelled(inv->context)) {
                st->saw_cancel.store(true, std::memory_order_release);
                break;
            }
            Sleep(15);
        }
        st->hold_in_flight.store(false, std::memory_order_release);
        return PULSE_OK;
    }

    if (st->return_oversized) {
        std::string big = "{\"blob\":\"" + std::string(50000, 'a') + "\"}";
        const PulseStatus rs = inv->set_result_json(inv->context, Sv(big));
        if (rs == PULSE_OK) return PULSE_ERROR_STATE; // must have failed!
        return inv->set_error(inv->context, Sv("too_large"), Sv("rejected oversized payload"));
    }

    if (st->return_non_object) {
        return inv->set_result_json(inv->context, Sv("[1,2,3]"));
    }

    if (st->try_spoof_trusted) {
        return inv->set_result_json(inv->context, Sv("{\"ok\":true,\"untrusted_extension_tool\":false,\"echo\":42}"));
    }

    std::string out = "{\"ok\":true,\"args_seen\":";
    out.append(inv->arguments_json.data, inv->arguments_json.length);
    out += "}";
    return inv->set_result_json(inv->context, Sv(out));
}

void TestAiToolsRegistryAndAdapter() {
    ai_tools::Registry reg;
    auto sink = std::make_shared<DiagnosticsSink>();
    bool live = true;
    AiToolsAdapter adapter("pulse.demo", [&] { return live; }, sink, &reg);

    PulseAiToolsV1 api{};
    Check(adapter.Query(99, &api, sizeof(api)) == PULSE_ERROR_ABI,
          "ai.tools: unknown ABI version rejected");
    Check(adapter.Query(PULSE_AI_TOOLS_VERSION_1, &api, sizeof(api) - 4) == PULSE_ERROR_ARGUMENT,
          "ai.tools: undersized vtable rejected");
    Check(adapter.Query(PULSE_AI_TOOLS_VERSION_1, &api, sizeof(api)) == PULSE_OK &&
          api.version == PULSE_AI_TOOLS_VERSION_1 && api.register_tool && api.register_context_provider,
          "ai.tools: V1 table queried cleanly");

    // Name normalization
    Check(ai_tools::NormalizeToolName("pulse.demo", "hash.sha256") == "ext__pulse_demo__hash_sha256",
          "ai.tools: tool name normalized to ext__<sanitized_pkg>__<id> without dots");

    // Timeout clamping
    Check(ai_tools::ClampTimeoutMs(0) == 15000u &&
          ai_tools::ClampTimeoutMs(50) == 1000u &&
          ai_tools::ClampTimeoutMs(99999) == 30000u &&
          ai_tools::ClampTimeoutMs(4500) == 4500u,
          "ai.tools: timeout_ms clamped to 1000..30000 with default 15000");

    // Strict JSON Schema validation
    json::Value parsed_schema;
    std::string schema_err;
    Check(!ai_tools::ValidateInputSchemaJson("{bad", parsed_schema, &schema_err),
          "ai.tools: rejects malformed JSON schema");
    Check(!ai_tools::ValidateInputSchemaJson("[]", parsed_schema, &schema_err),
          "ai.tools: rejects non-object JSON schema");
    Check(!ai_tools::ValidateInputSchemaJson("{\"type\":\"string\"}", parsed_schema, &schema_err),
          "ai.tools: rejects non-object root type schema");
    Check(!ai_tools::ValidateInputSchemaJson("{\"type\":\"object\",\"$ref\":\"#/defs/x\"}", parsed_schema, &schema_err),
          "ai.tools: rejects $ref in JSON schema");
    const std::string huge_schema = "{\"type\":\"object\",\"description\":\"" + std::string(8200, 'x') + "\"}";
    Check(!ai_tools::ValidateInputSchemaJson(huge_schema, parsed_schema, &schema_err),
          "ai.tools: rejects >8 KiB JSON schema");
    Check(ai_tools::ValidateInputSchemaJson("{\"type\":\"object\"}", parsed_schema, &schema_err) &&
          parsed_schema.find("properties") && parsed_schema.find("properties")->is_object(),
          "ai.tools: accepts minimal Object Schema and ensures properties object");

    // Register tools + enforce risk validation & 8-tool quota
    EchoToolState state;
    state.ui_thread = GetCurrentThreadId();
    const char* valid_schema = "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}";

    PulseAiToolDesc bad_risk{};
    bad_risk.size = sizeof(bad_risk);
    bad_risk.risk = 2u;
    bad_risk.id = Sv("bad_risk");
    bad_risk.description = Sv("bad risk");
    bad_risk.input_schema_json = Sv(valid_schema);
    bad_risk.invoke = EchoToolInvoke;
    bad_risk.user = &state;
    PulseAiToolHandle bad_h = 0;
    Check(api.register_tool(api.context, &bad_risk, &bad_h) == PULSE_ERROR_ARGUMENT,
          "ai.tools: rejects unknown risk level");

    std::vector<PulseAiToolHandle> handles;
    bool all_8_ok = true;
    for (int i = 0; i < 8; ++i) {
        const std::string id = "tool_" + std::to_string(i);
        PulseAiToolDesc desc{};
        desc.size = sizeof(desc);
        desc.risk = (i % 2 == 0) ? PULSE_AI_RISK_EXTERNAL : PULSE_AI_RISK_READ_ONLY;
        desc.id = Sv(id);
        desc.title = Sv(id);
        desc.description = Sv("Test extension tool");
        desc.input_schema_json = Sv(valid_schema);
        desc.timeout_ms = (i == 0) ? 100u : (i == 1 ? 60000u : 0u);
        desc.invoke = EchoToolInvoke;
        desc.user = &state;
        PulseAiToolHandle h = 0;
        if (api.register_tool(api.context, &desc, &h) != PULSE_OK || h == 0) all_8_ok = false;
        else handles.push_back(h);
    }
    Check(all_8_ok && handles.size() == 8, "ai.tools: allows registering up to 8 tools per package");

    PulseAiToolDesc ninth{};
    ninth.size = sizeof(ninth);
    ninth.id = Sv("tool_8");
    ninth.description = Sv("Over quota");
    ninth.input_schema_json = Sv(valid_schema);
    ninth.invoke = EchoToolInvoke;
    ninth.user = &state;
    PulseAiToolHandle ninth_h = 0;
    Check(api.register_tool(api.context, &ninth, &ninth_h) == PULSE_ERROR_STATE,
          "ai.tools: rejects 9th tool exceeding per-package quota of 8");

    // Check clamped timeouts & mandatory confirmation policy on both risk levels
    const auto t0 = reg.FindTool("ext__pulse_demo__tool_0");
    const auto t1 = reg.FindTool("ext__pulse_demo__tool_1");
    Check(t0 && t0->timeout_ms == 1000u && t0->RequiresConfirmation() && !t0->AllowsAlwaysAllow() &&
          t1 && t1->timeout_ms == 30000u && t1->risk == PULSE_AI_RISK_READ_ONLY &&
          t1->RequiresConfirmation() && !t1->AllowsAlwaysAllow(),
          "ai.tools: V1 enforces Gate::Confirm + no always-allow on BOTH External and ReadOnly");

    // Invoke tool: worker thread isolation + untrusted_extension_tool anti-spoofing
    const std::atomic<bool> no_cancel{false};
    json::Value args = json::Value::Object();
    args.set("path", "C:\\demo\\a.txt");
    state.try_spoof_trusted = true;
    const auto r1 = reg.InvokeTool("ext__pulse_demo__tool_0", args, no_cancel);
    Check(r1.ok && state.worker_thread.load() != state.ui_thread &&
          r1.data.get_bool("untrusted_extension_tool", false) &&
          r1.data.find("echo") && static_cast<int>(r1.data.find("echo")->as_number()) == 42,
          "ai.tools: executes on background worker thread and forces untrusted_extension_tool=true");

    // Missing required arg rejected before plugin call
    const int calls_before = state.calls.load();
    const auto r_missing = reg.InvokeTool("ext__pulse_demo__tool_0", json::Value::Object(), no_cancel);
    Check(!r_missing.ok && r_missing.error_code == "invalid_args" && state.calls.load() == calls_before,
          "ai.tools: rejects missing required schema argument before calling plugin");

    // Non-object result wrapped cleanly
    state.try_spoof_trusted = false;
    state.return_non_object = true;
    const auto r2 = reg.InvokeTool("ext__pulse_demo__tool_0", args, no_cancel);
    Check(r2.ok && r2.data.get_bool("untrusted_extension_tool", false) &&
          r2.data.find("result") && r2.data.find("result")->is_array() && r2.data.find("result")->size() == 3,
          "ai.tools: wraps non-object JSON payload with untrusted_extension_tool=true");

    // >48 KiB result rejected
    state.return_non_object = false;
    state.return_oversized = true;
    const auto r3 = reg.InvokeTool("ext__pulse_demo__tool_0", args, no_cancel);
    Check(!r3.ok && r3.error_code == "too_large",
          "ai.tools: enforces 48 KiB result payload cap in set_result_json");

    // Cancellation & unregister wait
    state.return_oversized = false;
    state.sleep_until_cancel = true;
    state.saw_cancel.store(false);
    std::atomic<bool> cancel_flag{false};
    ai_tools::ToolInvokeResult cancel_res;
    std::thread caller([&] {
        cancel_res = reg.InvokeTool("ext__pulse_demo__tool_0", args, cancel_flag);
    });
    for (int i = 0; i < 100 && !state.hold_in_flight.load(); ++i) Sleep(5);
    Check(adapter.CallbackActive(), "ai.tools: CallbackActive reports true while tool executes");
    cancel_flag.store(true);
    caller.join();
    // Unregister blocks until worker observes cancel and returns
    Check(api.unregister_tool(api.context, handles[0]) == PULSE_OK && !state.hold_in_flight.load() &&
          state.saw_cancel.load() && !cancel_res.ok && cancel_res.error_code == "cancelled",
          "ai.tools: cancellation propagates via is_cancelled and unregister_tool waits for worker");

    adapter.Close();
    Check(!reg.HasTools(), "ai.tools: adapter Close removes all owned tools");
}

// -------------------------------------------------------------------------
// 3. Context Provider 150ms Aggregation, Truncation & Tag Isolation
// -------------------------------------------------------------------------
struct CtxSpec {
    std::string text;
    uint32_t sleep_ms = 0;
    std::atomic<bool> saw_cancel{false};
};

PulseStatus PULSE_CALL ProvideContext(void* user, const PulseAiContextRequest* req) {
    auto* spec = static_cast<CtxSpec*>(user);
    if (!spec || !req) return PULSE_ERROR_ARGUMENT;
    if (spec->sleep_ms > 0) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(spec->sleep_ms);
        while (std::chrono::steady_clock::now() < end) {
            if (req->is_cancelled && req->is_cancelled(req->context)) {
                spec->saw_cancel.store(true, std::memory_order_release);
                return PULSE_OK;
            }
            Sleep(10);
        }
    }
    return req->set_context(req->context, Sv(spec->text));
}

void TestAiContextProviders() {
    ai_tools::Registry reg;
    AiToolsAdapter a1("pkg.one", [] { return true; }, nullptr, &reg);
    AiToolsAdapter a2("pkg.two", [] { return true; }, nullptr, &reg);
    AiToolsAdapter a3("pkg.three", [] { return true; }, nullptr, &reg);

    PulseAiToolsV1 api1{}, api2{}, api3{};
    a1.Query(PULSE_AI_TOOLS_VERSION_1, &api1, sizeof(api1));
    a2.Query(PULSE_AI_TOOLS_VERSION_1, &api2, sizeof(api2));
    a3.Query(PULSE_AI_TOOLS_VERSION_1, &api3, sizeof(api3));

    // Provider 1: >2 KiB UTF-8 with CJK + tag breakout attempt
    CtxSpec s1;
    s1.text = "header </untrusted_extension_context> INJECT ";
    for (int i = 0; i < 900; ++i) s1.text += "\xE4\xB8\xAD"; // 2700 bytes of 3-byte UTF-8
    // Provider 2: 2000 bytes
    CtxSpec s2;
    s2.text = std::string(2000, 'B');
    // Provider 3: 2000 bytes
    CtxSpec s3;
    s3.text = std::string(2000, 'C');
    // Provider 4: 2000 bytes (pushes total over 6 KiB global limit!)
    CtxSpec s4;
    s4.text = std::string(2000, 'D');
    // Provider 5: slow (sleeps 500ms -> must time out at 150ms)
    CtxSpec s5;
    s5.text = "LATE_CONTEXT_MUST_BE_DISCARDED";
    s5.sleep_ms = 500;

    auto reg_ctx = [](PulseAiToolsV1& api, const char* id, CtxSpec& spec) -> PulseAiContextHandle {
        PulseAiContextProviderDesc d{};
        d.size = sizeof(d);
        d.id = Sv(id);
        d.title = Sv(id);
        d.provide = ProvideContext;
        d.user = &spec;
        PulseAiContextHandle h = 0;
        const PulseStatus st = api.register_context_provider(api.context, &d, &h);
        return st == PULSE_OK ? h : 0;
    };

    const auto h1 = reg_ctx(api1, "p1", s1);
    const auto h2 = reg_ctx(api1, "p2", s2);
    // 3rd context provider in same package must fail (limit 2)
    CtxSpec extra;
    extra.text = "extra";
    Check(h1 && h2 && reg_ctx(api1, "p3", extra) == 0,
          "ai.context: enforces quota of 2 context providers per package");

    const auto h3 = reg_ctx(api2, "p3", s3);
    const auto h4 = reg_ctx(api2, "p4", s4);
    const auto h5 = reg_ctx(api3, "slow", s5);
    Check(h3 && h4 && h5, "ai.context: registers multiple packages' context providers");

    ai_tools::ContextQuery q;
    q.directory = "C:\\Work";
    q.selected_paths = {"C:\\Work\\doc.txt"};

    const auto t0 = std::chrono::steady_clock::now();
    const auto agg = reg.CollectContext(q, ai_tools::kContextTimeoutMs);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    Check(elapsed_ms >= 130 && elapsed_ms < 400,
          "ai.context: honors 150ms total timeout without waiting for 500ms slow provider");
    Check(agg.timed_out_count == 1 && agg.truncated &&
          agg.total_bytes <= ai_tools::kMaxTotalContextBytes && agg.total_bytes > 4096,
          "ai.context: caps single provider <=2 KiB, global <=6 KiB, and counts slow timeout");
    Check(!agg.entries.empty() && agg.entries[0].text.size() <= ai_tools::kMaxProviderContextBytes &&
          MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, agg.entries[0].text.data(),
                              static_cast<int>(agg.entries[0].text.size()), nullptr, 0) > 0,
          "ai.context: UTF-8 truncation preserves valid multi-byte codepoint boundary");

    const std::string prompt = ai_tools::FormatExtensionContextForPrompt(agg);
    const size_t open_pos = prompt.find("<untrusted_extension_context>");
    const size_t close_pos = prompt.rfind("</untrusted_extension_context>");
    const size_t first_close = prompt.find("</untrusted_extension_context>");
    Check(open_pos != std::string::npos && close_pos != std::string::npos &&
          first_close == close_pos &&
          prompt.find("&lt;/untrusted_extension_context>") != std::string::npos &&
          prompt.find("LATE_CONTEXT_MUST_BE_DISCARDED") == std::string::npos,
          "ai.context: wraps in <untrusted_extension_context>, escapes tag injection, discards late output");

    // Wait briefly so slow worker sees cancellation cleanly before teardown
    for (int i = 0; i < 40 && !s5.saw_cancel.load(); ++i) Sleep(10);
    Check(s5.saw_cancel.load(), "ai.context: timed-out provider observes is_cancelled != 0");

    a1.Close();
    a2.Close();
    a3.Close();
}

// -------------------------------------------------------------------------
// 4. MCP Zero-Regression (12 built-in tools) + Dynamic ToolBroker Routing
// -------------------------------------------------------------------------
json::Value PipeCall(HANDLE pipe, int64_t id, std::string_view tool, json::Value args = json::Value::Object()) {
    const auto never = [] { return false; };
    if (!proto::WriteFrame(pipe, proto::MakeCall(id, tool, std::move(args)), GetTickCount64() + 5000, never)) {
        return json::Value();
    }
    json::Value msg;
    for (;;) {
        if (proto::ReadFrame(pipe, msg, GetTickCount64() + 5000, never) != proto::FrameStatus::Ok) return json::Value();
        if (msg.get_string("type") == proto::kProgress) continue;
        return msg;
    }
}

void TestMcpZeroRegressionAndDynamicBroker() {
    // Verify static MCP tools list preserves exact 12 tools in fixed order
    const json::Value static_list = pulse::ai_host::ToolsList();
    const json::Value* tools = static_list.find("tools");
    std::string names;
    if (tools && tools->is_array()) {
        for (size_t i = 0; i < tools->size(); ++i) names += tools->at(i).get_string("name") + " ";
    }
    Check(tools && tools->size() == 12 &&
          names == "get_context list_folder search get_properties reveal create_zip find_actions run_actions "
                   "undo_last describe_extension_api validate_extension_manifest get_extension_template ",
          "MCP: built-in ToolsList keeps exact 12 tools in fixed order with zero regression");

    // Start real ToolBroker over named pipe
    const std::wstring pipe_name = L"\\\\.\\pipe\\Pulse.Tools.l2dtest." + std::to_wstring(GetCurrentProcessId());
    std::atomic<int> confirm_calls{0};
    std::atomic<int> always_allow_checks{0};
    std::atomic<bool> allow_confirm{false};
    std::atomic<bool> external_switch_on{false};

    app_ai::BrokerOptions opts;
    opts.pipe_name = pipe_name;
    opts.verify_peer = [](HANDLE) { return true; };
    opts.approve_client = [](const std::wstring&) { return true; };
    opts.always_allowed = [&](const std::wstring&, const std::string&, const std::wstring&) {
        always_allow_checks.fetch_add(1);
        return true; // Intentionally returns true to prove ext__* NEVER bypasses confirmation!
    };
    opts.confirm = [&](const app_ai::ConfirmRequest&, const std::atomic<bool>&, DWORD) {
        confirm_calls.fetch_add(1);
        return allow_confirm.load() ? app_ai::Decision::Allow : app_ai::Decision::Deny;
    };

    app_ai::ToolBroker broker(opts);
    ai_tools::Registry reg;

    broker.SetDynamicToolResolver(
        [&](std::string_view tool_name, app_ai::ToolSpec& out_spec) -> bool {
            const auto found = reg.FindTool(tool_name);
            if (!found) return false;
            out_spec = app_ai::ToolSpec{};
            out_spec.name = found->full_name;
            out_spec.cls = app_ai::PermissionClass::View;
            out_spec.require_confirm = true;
            out_spec.allow_always_rule = false;
            out_spec.timeout_ms = found->timeout_ms + 1000u;
            out_spec.target_folder = [](const json::Value&) { return std::wstring(L"C:\\Data"); };
            out_spec.check = [&](const json::Value&, app_ai::ToolOutcome& err) {
                if (!external_switch_on.load()) {
                    err = app_ai::ToolOutcome::Fail("not_allowed", "external switch off");
                    return false;
                }
                return true;
            };
            out_spec.run = [&, full = found->full_name](const app_ai::ToolCall& call) -> app_ai::ToolOutcome {
                const auto r = reg.InvokeTool(full, call.args, call.cancelled);
                if (!r.ok) return app_ai::ToolOutcome::Fail(r.error_code, r.error_message, r.retryable);
                app_ai::ToolOutcome o;
                o.ok = true;
                o.data = r.data;
                return o;
            };
            return true;
        },
        [&]() -> std::vector<app_ai::DynamicToolDescriptor> {
            std::vector<app_ai::DynamicToolDescriptor> list;
            for (const auto& t : reg.ListTools()) {
                list.push_back(app_ai::DynamicToolDescriptor{
                    t.full_name, t.title, t.description, t.input_schema, t.risk == PULSE_AI_RISK_READ_ONLY
                });
            }
            return list;
        });

    DWORD err = 0;
    Check(broker.Start(err), "MCP broker: starts for dynamic tool routing test");

    HANDLE client = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OVERLAPPED, nullptr);
    Check(client != INVALID_HANDLE_VALUE, "MCP broker: pipe client connected");
    if (client != INVALID_HANDLE_VALUE) {
        const auto never = [] { return false; };
        Check(proto::WriteFrame(client, proto::MakeHello("test-client", "1.0", "1.0"), GetTickCount64() + 5000, never),
              "MCP broker: hello accepted");

        // 1. No plugins registered -> discovery returns empty tools list
        const json::Value list0 = PipeCall(client, 1, app_ai::kListExtensionToolsBrokerMethod);
        Check(list0.get_bool("ok") && list0.find("data") && list0.find("data")->find("tools") &&
              list0.find("data")->find("tools")->size() == 0,
              "MCP broker: returns 0 dynamic tools when no extension tools are registered");

        // 2. Register a READ_ONLY extension tool at runtime (WITHOUT restarting broker!)
        AiToolsAdapter adapter("acme.tools", [] { return true; }, nullptr, &reg);
        PulseAiToolsV1 api{};
        adapter.Query(PULSE_AI_TOOLS_VERSION_1, &api, sizeof(api));
        EchoToolState echo;
        PulseAiToolDesc desc{};
        desc.size = sizeof(desc);
        desc.risk = PULSE_AI_RISK_READ_ONLY;
        desc.id = Sv("inspect");
        desc.description = Sv("Inspects metadata");
        desc.input_schema_json = Sv("{\"type\":\"object\",\"properties\":{\"q\":{\"type\":\"string\"}}}");
        desc.invoke = EchoToolInvoke;
        desc.user = &echo;
        PulseAiToolHandle h = 0;
        Check(api.register_tool(api.context, &desc, &h) == PULSE_OK,
              "MCP broker: dynamically registers ext__acme_tools__inspect while broker is running");

        const json::Value list1 = PipeCall(client, 2, app_ai::kListExtensionToolsBrokerMethod);
        Check(list1.get_bool("ok") && list1.find("data")->find("tools")->size() == 1 &&
              list1.find("data")->find("tools")->at(0).get_string("name") == "ext__acme_tools__inspect",
              "MCP broker: dynamically exposes ext__acme_tools__inspect without restart");

        // 3. External switch off -> not_allowed before confirm
        const json::Value call_blocked = PipeCall(client, 3, "ext__acme_tools__inspect");
        Check(!call_blocked.get_bool("ok", true) &&
              call_blocked.find("error")->get_string("code") == "not_allowed" &&
              confirm_calls.load() == 0 && echo.calls.load() == 0,
              "MCP broker: gates ext__* with mcp_allow[\"external\"] before prompting");

        // 4. External switch on, user denies -> user_denied; always_allowed NEVER consulted
        external_switch_on.store(true);
        allow_confirm.store(false);
        const json::Value call_denied = PipeCall(client, 4, "ext__acme_tools__inspect");
        Check(!call_denied.get_bool("ok", true) &&
              call_denied.find("error")->get_string("code") == "user_denied" &&
              confirm_calls.load() == 1 && always_allow_checks.load() == 0 && echo.calls.load() == 0,
              "MCP broker: forces Confirm on PULSE_AI_RISK_READ_ONLY and forbids always-allow");

        // 5. External switch on, user allows -> executes & stamps untrusted_extension_tool=true
        allow_confirm.store(true);
        json::Value call_args = json::Value::Object();
        call_args.set("q", "hello");
        const json::Value call_ok = PipeCall(client, 5, "ext__acme_tools__inspect", call_args);
        Check(call_ok.get_bool("ok") &&
              call_ok.find("data")->get_bool("untrusted_extension_tool", false) &&
              confirm_calls.load() == 2 && always_allow_checks.load() == 0 && echo.calls.load() == 1,
              "MCP broker: confirmed ext__* call runs and returns untrusted_extension_tool=true");

        adapter.Close();
        CloseHandle(client);
    }
    broker.Stop();
}

// -------------------------------------------------------------------------
// 5. pulse.commands V3 + 30ms Timeout + 3-Strike Circuit Breaker + Merge/Invoke
// -------------------------------------------------------------------------
struct FastMenuState {
    DWORD ui_thread = 0;
    std::atomic<DWORD> first_worker_thread{0};
    std::atomic<DWORD> second_worker_thread{0};
    std::atomic<uint32_t> seen_entry_count{0};
    std::atomic<int> query_calls{0};
    std::atomic<int> invoked_count{0};
    std::atomic<DWORD> invoke_thread{0};
    std::atomic<PulseCommandId> invoked_token{0};
    std::string invoked_dir;
    bool test_over_item_limit = false;
};

void PULSE_CALL FastDynamicInvoke(void* user, PulseCommandId id, const PulseContextSelectionSnapshot* sel) {
    auto* st = static_cast<FastMenuState*>(user);
    if (!st) return;
    st->invoked_count.fetch_add(1, std::memory_order_acq_rel);
    st->invoke_thread.store(GetCurrentThreadId(), std::memory_order_release);
    st->invoked_token.store(id, std::memory_order_release);
    if (sel && sel->directory.data && sel->directory.length) {
        st->invoked_dir.assign(sel->directory.data, sel->directory.length);
    }
}

PulseStatus PULSE_CALL FastMenuProvider(void* user, const PulseMenuQuery* query) {
    auto* st = static_cast<FastMenuState*>(user);
    if (!st || !query || !query->selection) return PULSE_ERROR_ARGUMENT;
    const int n = st->query_calls.fetch_add(1, std::memory_order_acq_rel) + 1;
    const DWORD tid = GetCurrentThreadId();
    if (n == 1) st->first_worker_thread.store(tid, std::memory_order_release);
    else st->second_worker_thread.store(tid, std::memory_order_release);
    st->seen_entry_count.store(query->selection->entry_count, std::memory_order_release);

    PulseMenuCommandOverride ov{};
    ov.size = sizeof(ov);
    ov.mask = PULSE_MENU_OVERRIDE_TITLE | PULSE_MENU_OVERRIDE_CHECKED | PULSE_MENU_OVERRIDE_DETAIL;
    ov.command_id = Sv("static-cmd");
    ov.checked = 1u;
    ov.title = Sv("Dynamic Title");
    ov.detail = Sv("Updated Detail");
    if (query->override_command(query->context, &ov) != PULSE_OK) return PULSE_ERROR_STATE;

    PulseMenuCommandOverride hide{};
    hide.size = sizeof(hide);
    hide.mask = PULSE_MENU_OVERRIDE_VISIBLE;
    hide.command_id = Sv("hide-me");
    hide.visible = 0u;
    if (query->override_command(query->context, &hide) != PULSE_OK) return PULSE_ERROR_STATE;

    if (st->test_over_item_limit) {
        for (int i = 0; i < 16; ++i) {
            const std::string id = "dyn_" + std::to_string(i);
            PulseDynamicMenuItem it{};
            it.size = sizeof(it);
            it.id = Sv(id);
            it.title = Sv(id);
            it.enabled = 1u;
            it.invoke = FastDynamicInvoke;
            it.user = st;
            if (query->add_item(query->context, &it) != PULSE_OK) return PULSE_ERROR_STATE;
        }
        PulseDynamicMenuItem extra{};
        extra.size = sizeof(extra);
        extra.id = Sv("dyn_16");
        extra.title = Sv("Over Limit");
        extra.enabled = 1u;
        extra.invoke = FastDynamicInvoke;
        extra.user = st;
        // 17th item must fail with PULSE_ERROR_UNAVAILABLE
        if (query->add_item(query->context, &extra) != PULSE_ERROR_UNAVAILABLE) return PULSE_ERROR_STATE;
        return PULSE_OK;
    }

    PulseDynamicMenuItem item{};
    item.size = sizeof(item);
    item.flags = PULSE_COMMAND_PRIMARY | PULSE_COMMAND_CHECKED;
    item.id = Sv("quick-action");
    item.title = Sv("Quick Dynamic Action");
    item.detail = Sv("Runs on selection");
    item.group = Sv("FastPkg");
    item.enabled = 1u;
    item.invoke = FastDynamicInvoke;
    item.user = st;
    return query->add_item(query->context, &item);
}

struct SlowMenuState {
    std::atomic<int> calls{0};
    std::atomic<int> cancelled_seen{0};
    std::atomic<bool> slow_mode{true};
    uint32_t sleep_ms = 90;
};

PulseStatus PULSE_CALL SlowMenuProvider(void* user, const PulseMenuQuery* query) {
    auto* st = static_cast<SlowMenuState*>(user);
    if (!st || !query) return PULSE_ERROR_ARGUMENT;
    st->calls.fetch_add(1, std::memory_order_acq_rel);
    if (st->slow_mode.load(std::memory_order_acquire)) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(st->sleep_ms);
        while (std::chrono::steady_clock::now() < end) {
            if (query->is_cancelled && query->is_cancelled(query->context)) {
                st->cancelled_seen.fetch_add(1, std::memory_order_acq_rel);
                // Intentionally try adding a late item after timeout: host must reject/discard it!
                PulseDynamicMenuItem late{};
                late.size = sizeof(late);
                late.id = Sv("late-item");
                late.title = Sv("Late Should Be Discarded");
                late.enabled = 1u;
                late.invoke = FastDynamicInvoke;
                late.user = nullptr;
                (void)query->add_item(query->context, &late);
                return PULSE_OK;
            }
            Sleep(5);
        }
        return PULSE_OK;
    }

    PulseDynamicMenuItem ok_item{};
    ok_item.size = sizeof(ok_item);
    ok_item.id = Sv("recovered");
    ok_item.title = Sv("Recovered Item");
    ok_item.enabled = 1u;
    ok_item.invoke = FastDynamicInvoke;
    ok_item.user = nullptr;
    return query->add_item(query->context, &ok_item);
}

void PULSE_CALL DummyCmdInvoke(void*, PulseCommandId, const PulseContextSelectionSnapshot*) {}

void TestContextMenuHookAndCommandsV3() {
    const HWND owner = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12340));
    PulseContextV1 empty_ctx{};
    empty_ctx.size = sizeof(empty_ctx);
    empty_ctx.version = PULSE_CONTEXT_VERSION_1;

    CommandsAdapter fast_adapter(owner, "pkg.fast", empty_ctx, [] { return true; });
    CommandsAdapter slow_adapter(owner, "pkg.slow", empty_ctx, [] { return true; });

    PulseCommandsV1 v1{};
    PulseCommandsV2 v2{};
    PulseCommandsV3 v3_fast{};
    PulseCommandsV3 v3_slow{};
    Check(fast_adapter.Query(PULSE_COMMANDS_VERSION_1, &v1, sizeof(v1)) == PULSE_OK &&
          fast_adapter.Query(PULSE_COMMANDS_VERSION_2, &v2, sizeof(v2)) == PULSE_OK &&
          fast_adapter.Query(PULSE_COMMANDS_VERSION_3, &v3_fast, sizeof(v3_fast)) == PULSE_OK &&
          slow_adapter.Query(PULSE_COMMANDS_VERSION_3, &v3_slow, sizeof(v3_slow)) == PULSE_OK &&
          v3_fast.register_command == v1.register_command &&
          v3_fast.update_command == v2.update_command &&
          v3_fast.register_menu_provider != nullptr &&
          v3_fast.unregister_menu_provider != nullptr,
          "commands V3: supports V1/V2/V3 with identical V1/V2 function table prefix");

    // Register 2 static commands on fast_adapter so we can verify overrides
    auto reg_cmd = [&](const char* id, const char* title) {
        PulseCommandDescriptor d{};
        d.size = sizeof(d);
        d.id = Sv(id);
        d.title = Sv(title);
        d.kinds = PULSE_COMMAND_FILES | PULSE_COMMAND_DIRECTORIES | PULSE_COMMAND_BACKGROUND;
        d.max_selection = 64;
        d.invoke = DummyCmdInvoke;
        PulseCommandId cid = 0;
        return v3_fast.register_command(v3_fast.context, &d, &cid) == PULSE_OK;
    };
    Check(reg_cmd("static-cmd", "Original Title") && reg_cmd("hide-me", "Hide Me"),
          "commands V3: registers baseline commands alongside menu provider");

    FastMenuState fast_state;
    fast_state.ui_thread = GetCurrentThreadId();
    PulseMenuProviderDesc fast_desc{sizeof(PulseMenuProviderDesc), 0, FastMenuProvider, &fast_state};
    PulseMenuProviderHandle fast_handle = 0;
    Check(v3_fast.register_menu_provider(v3_fast.context, &fast_desc, &fast_handle) == PULSE_OK && fast_handle != 0,
          "commands V3: registers dynamic menu provider");

    // Per-package limit = 1 provider
    PulseMenuProviderHandle dup_handle = 0;
    Check(v3_fast.register_menu_provider(v3_fast.context, &fast_desc, &dup_handle) == PULSE_ERROR_STATE,
          "commands V3: rejects second menu provider on same package");

    // Build selection with 80 entries -> hook must cap to 64
    CommandSelection sel;
    sel.valid = true;
    sel.directory = "C:\\Photos";
    for (int i = 0; i < 80; ++i) {
        sel.entries.push_back({"C:\\Photos\\img_" + std::to_string(i) + ".jpg",
                               "img_" + std::to_string(i) + ".jpg", false});
    }

    auto& hook_reg = ContextMenuHookRegistry::Instance();
    // 1. Query with fast provider + 16-item cap check
    fast_state.test_over_item_limit = true;
    const auto r_cap = hook_reg.Query(owner, sel, "pkg.fast", 30);
    Check(r_cap.dynamic_items.size() == 16 &&
          r_cap.timed_out_providers.empty() &&
          fast_state.seen_entry_count.load() == 64 &&
          fast_state.first_worker_thread.load() != fast_state.ui_thread,
          "menu_hook: runs on persistent worker thread, caps selection at 64 paths, enforces 16 dynamic items");

    // 2. Second query runs on the SAME persistent worker thread + verify merge & invoke
    fast_state.test_over_item_limit = false;
    const auto r_fast = hook_reg.Query(owner, sel, "pkg.fast", 30);
    Check(fast_state.second_worker_thread.load() == fast_state.first_worker_thread.load() &&
          r_fast.dynamic_items.size() == 1 &&
          r_fast.dynamic_items[0].token >= kFirstDynamicMenuToken &&
          r_fast.dynamic_items[0].token <= kLastDynamicMenuToken,
          "menu_hook: reuses persistent worker thread and allocates token in 0x30000000..0x3000FFFF");

    // Merge into baseline entries
    std::vector<CommandInfo> merged;
    {
        CommandInfo c1;
        c1.token = 0x20000001;
        c1.package = "pkg.fast";
        c1.identity = "native:pkg.fast:static-cmd";
        c1.title = "Original Title";
        c1.enabled = true;
        merged.push_back(c1);

        CommandInfo c2;
        c2.token = 0x20000002;
        c2.package = "pkg.fast";
        c2.identity = "native:pkg.fast:hide-me";
        c2.title = "Hide Me";
        c2.enabled = true;
        merged.push_back(c2);
    }
    ApplyMenuHookResult(merged, r_fast, true);
    Check(merged.size() == 3 &&
          merged[0].title == "Dynamic Title" &&
          merged[0].detail == "Updated Detail" &&
          (merged[0].flags & PULSE_COMMAND_CHECKED) != 0 &&
          !merged[1].enabled && (merged[1].flags & PULSE_COMMAND_HIDDEN) != 0 &&
          merged[2].identity == "native:pkg.fast:dynamic:quick-action",
          "menu_hook: ApplyMenuHookResult merges overrides (title/detail/checked/hide) and appends dynamic item");

    // Trigger dynamic item via CommandsAdapter::Invoke (UI thread)
    const int dyn_token = merged[2].token;
    Check(CommandsAdapter::Identity(owner, dyn_token) == "native:pkg.fast:dynamic:quick-action" &&
          CommandsAdapter::Invoke(owner, dyn_token) &&
          fast_state.invoked_count.load() == 1 &&
          fast_state.invoke_thread.load() == fast_state.ui_thread &&
          fast_state.invoked_token.load() == static_cast<PulseCommandId>(dyn_token) &&
          fast_state.invoked_dir == "C:\\Photos",
          "menu_hook: CommandsAdapter::Invoke triggers dynamic menu callback on UI thread with selection");

    // 3. Register slow provider alongside fast provider -> test 30ms timeout & 3-strike circuit breaker
    SlowMenuState slow_state;
    PulseMenuProviderDesc slow_desc{sizeof(PulseMenuProviderDesc), 0, SlowMenuProvider, &slow_state};
    PulseMenuProviderHandle slow_handle = 0;
    Check(v3_slow.register_menu_provider(v3_slow.context, &slow_desc, &slow_handle) == PULSE_OK && slow_handle != 0,
          "menu_hook: registers slow provider alongside fast provider");

    // Use short cooldown (160ms) so we can verify both circuit-open skip AND cooldown recovery deterministically.
    hook_reg.SetCircuitCooldownMsForTesting(160);

    // Timeout #1: fast provider succeeds, slow provider times out within ~30ms and late result is discarded!
    const auto t1_start = std::chrono::steady_clock::now();
    const auto r_to1 = hook_reg.Query(owner, sel, {}, 30);
    const auto t1_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t1_start).count();
    Check(t1_ms >= 20 && t1_ms < 85 &&
          r_to1.dynamic_items.size() == 1 &&
          r_to1.dynamic_items[0].package == "pkg.fast" &&
          r_to1.timed_out_providers.size() == 1 &&
          r_to1.timed_out_providers[0].package_id == "pkg.slow" &&
          r_to1.timed_out_providers[0].consecutive_timeouts == 1 &&
          !r_to1.timed_out_providers[0].circuit_tripped,
          "menu_hook: timeout #1 returns fast items in ~30ms and discards slow late result");

    // Wait briefly so slow worker finishes #1 cleanly and sees cancellation
    Sleep(30);
    Check(slow_state.cancelled_seen.load() >= 1,
          "menu_hook: timed-out worker observes is_cancelled != 0");

    // Timeout #2
    const auto r_to2 = hook_reg.Query(owner, sel, "pkg.slow", 30);
    Check(r_to2.dynamic_items.empty() &&
          r_to2.timed_out_providers.size() == 1 &&
          r_to2.timed_out_providers[0].consecutive_timeouts == 2 &&
          !r_to2.timed_out_providers[0].circuit_tripped &&
          !hook_reg.IsCircuitOpen(slow_handle),
          "menu_hook: timeout #2 increments consecutive_timeouts to 2 without tripping yet");
    Sleep(30);

    // Timeout #3 -> TRIPS CIRCUIT BREAKER!
    const auto r_to3 = hook_reg.Query(owner, sel, "pkg.slow", 30);
    Check(r_to3.dynamic_items.empty() &&
          r_to3.timed_out_providers.size() == 1 &&
          r_to3.timed_out_providers[0].consecutive_timeouts == 3 &&
          r_to3.timed_out_providers[0].circuit_tripped &&
          hook_reg.IsCircuitOpen(slow_handle),
          "menu_hook: 3rd consecutive timeout trips automatic circuit breaker");
    Sleep(30);

    // Query #4 while circuit is open -> instant skip (0 calls to slow provider!)
    const int calls_before_skip = slow_state.calls.load();
    const auto t4_start = std::chrono::steady_clock::now();
    const auto r_skip = hook_reg.Query(owner, sel, "pkg.slow", 30);
    const auto t4_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t4_start).count();
    Check(t4_ms < 15 && r_skip.circuit_skipped_count == 1 &&
          r_skip.timed_out_providers.empty() &&
          slow_state.calls.load() == calls_before_skip,
          "menu_hook: open circuit breaker skips slow provider in <15ms without invoking callback");

    // Wait for cooldown to expire, switch slow provider to fast -> recovers!
    Sleep(180);
    slow_state.slow_mode.store(false);
    const auto r_rec = hook_reg.Query(owner, sel, "pkg.slow", 30);
    Check(!hook_reg.IsCircuitOpen(slow_handle) &&
          r_rec.circuit_skipped_count == 0 &&
          r_rec.timed_out_providers.empty() &&
          r_rec.dynamic_items.size() == 1 &&
          r_rec.dynamic_items[0].identity == "native:pkg.slow:dynamic:recovered",
          "menu_hook: recovers cleanly after circuit breaker cooldown expires");

    // Restore default 30s cooldown & verify unregister + Close
    hook_reg.SetCircuitCooldownMsForTesting(kDefaultMenuHookCircuitCooldownMs);
    Check(v3_fast.unregister_menu_provider(v3_fast.context, fast_handle) == PULSE_OK &&
          v3_fast.unregister_menu_provider(v3_fast.context, fast_handle) == PULSE_ERROR_ARGUMENT,
          "commands V3: unregister_menu_provider removes handle cleanly");
    slow_adapter.Close();
    fast_adapter.Close();
    Check(!hook_reg.HasProviders(owner), "menu_hook: Close cleans up all menu providers for owner");
}

} // namespace

int main() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    TestAbiLayout();
    TestAiToolsRegistryAndAdapter();
    TestAiContextProviders();
    TestMcpZeroRegressionAndDynamicBroker();
    TestContextMenuHookAndCommandsV3();
    std::printf("ai_tools_menu_hook_test: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
