// Isolated HWND integration test. Uses the shipping EDIT subclass and store;
// no system input, clipboard, provider, or installed Pulse window is involved.
#include "../app/app_state.h"
#include "../app/ai_assistant_chat.h"
#include "../app/ai_workflow_store.h"
#include "../common/localization.h"
#include "../ui/ui_view_model.h"
#include "../ui/ui_renderer.h"
#include "../ui/ui_motion.h"
#include <commctrl.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace pulse::workflow_probe {
// Compile the same test against the pre-shortcut VM for a behavioral baseline.
template<class Panel>
std::vector<std::wstring> Names(const Panel& panel) {
    if constexpr (requires { panel.workflow_names; }) return panel.workflow_names;
    else return {};
}
template<class Part>
bool IsChoice(Part part) {
    if constexpr (requires { Part::WorkflowChoice; }) return part == Part::WorkflowChoice;
    else return false;
}
template<class Panel>
bool HasEmptyHint(const Panel& panel) {
    if constexpr (requires { panel.workflow_hint; }) return !panel.workflow_hint.empty();
    else return false;
}
template<class Panel>
int Selected(const Panel& panel) {
    if constexpr (requires { panel.workflow_selected; }) return panel.workflow_selected;
    else return -1;
}

void Pump(DWORD ms) {
    const auto until = GetTickCount64() + ms;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (GetTickCount64() >= until) break;
        }
        if (GetTickCount64() < until) Sleep(1);
    } while (GetTickCount64() < until);
}

int Run(const std::filesystem::path& output) {
    const auto profile = std::filesystem::absolute(output) /
        (L"workflow-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!std::filesystem::create_directories(profile / L"Pulse") ||
        !SetEnvironmentVariableW(L"LOCALAPPDATA", profile.c_str()) ||
        !SetEnvironmentVariableW(L"APPDATA", profile.c_str()) ||
        !SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", (profile / L"Pulse").c_str()) ||
        !SetEnvironmentVariableW(L"PULSE_AI_DEMO", L"1") ||
        !SetEnvironmentVariableW(L"PULSE_AI_DEMO_ANSWER", L"")) return 2;
    const auto station = L"PulseWorkflow-" + std::to_wstring(GetCurrentProcessId());
    const auto previous_desktop = GetThreadDesktop(GetCurrentThreadId());
    const auto desktop = CreateDesktopW(station.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) {
        std::printf("private desktop error=%lu\n", GetLastError()); return 3;
    }
    if (FAILED(OleInitialize(nullptr))) return 3;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    if (!InitCommonControlsEx(&controls)) return 3;
    l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    unsigned failures = 0;
    const auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        std::fflush(stdout);
        failures += !ok;
        return ok;
    };
    const std::vector<app::ai::WorkflowRule> rules{
        {"archive", "归档报告", "", "先检查报告。\n列出归档建议。", 1},
        {"photos", "整理照片", "", "按日期分组。", 2},
    };
    if (!check(app::ai::WorkflowsFilePath() == (profile / L"Pulse" / L"ai" / L"workflows.json").native() &&
               app::ai::SaveWorkflows(rules), "real store writes two isolated workflows")) return 3;

    auto state = std::make_unique<AppState>();
    AppState& s = *state;
    s.hwnd = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 760, 550, nullptr, nullptr,
                             GetModuleHandleW(nullptr), nullptr);
    if (!s.hwnd) return 3;
    s.worker.Start([](app::WorkResult) {});
    AiAssistantOpen(s, false);
    const HWND edit = s.aiAssistant.edit;
    if (!check(edit && GetParent(edit) == s.hwnd && !IsWindowVisible(s.hwnd),
               "shipping composer exists under hidden owner on private desktop")) return 3;
    auto& comp = s.compositor;
    if (!check(comp.Init(s.hwnd), "private desktop compositor initializes")) return 3;
    comp.Resize(320, 550);
    comp.RecreateTextFormats(1.0f);
    auto& panel = s.renderer.AiPanel();
    const auto draw = [&] {
        auto vm = std::make_unique<ui::WindowViewModel>();
        FillAiAssistantVm(s, *vm);
        const auto now = ui::motion::NowMs();
        const auto r = D2D1::RectF(0, 0, 320, 550);
        const auto theme = ui::MakeTheme(false, D2D1::ColorF(0x527d70));
        panel.Tick(now);
        comp.Dc()->BeginDraw();
        comp.Dc()->Clear(theme.bg);
        panel.Draw(&comp, vm->ai_panel, theme, r, r.right, r, 1.0f, now);
        return SUCCEEDED(comp.Dc()->EndDraw());
    };
    if (!check(draw(), "draw narrow 320 DIP assistant panel")) return 3;
    AiAssistantLayout(s);
    SetFocus(edit);
    if (!check(GetFocus() == edit && s.aiAssistant.edit_visible && s.aiAssistant.focused,
               "production layout places the real focused EDIT")) return 3;
    const auto names = [&] {
        auto vm = std::make_unique<ui::WindowViewModel>();
        FillAiAssistantVm(s, *vm);
        return Names(vm->ai_panel);
    };
    const auto wait_names = [&](std::vector<std::wstring> expected) {
        std::sort(expected.begin(), expected.end());
        const auto until = GetTickCount64() + 1600;
        do {
            Pump(5);
            auto actual = names();
            std::sort(actual.begin(), actual.end());
            if (actual == expected) return true;
        } while (GetTickCount64() < until);
        return false;
    };
    const auto type = [&](std::wstring_view words) {
        for (const wchar_t ch : words) SendMessageW(edit, WM_CHAR, ch, 1);
    };
    const auto read = [&] {
        std::wstring result(static_cast<size_t>(GetWindowTextLengthW(edit)) + 1, L'\0');
        result.resize(static_cast<size_t>(GetWindowTextW(edit, result.data(), static_cast<int>(result.size()))));
        std::erase(result, L'\r');
        return result;
    };
    type(L"/");
    if (check(wait_names({L"归档报告", L"整理照片"}), "slash lists both saved names")) {
        check(draw() && comp.SaveSnapshot((output / L"workflow-320.png").c_str()), "save actual narrow candidate frame");
        POINT row{-1, -1};
        const auto current = names();
        for (int y = 0; y < 550 && row.x < 0; y += 2) {
            const auto h = panel.HitTest(160, static_cast<float>(y));
            if (IsChoice(h.part) && h.index == 1) row = {160, y};
        }
        if (check(row.x >= 0, "second painted workflow exposes a narrow-layout hit target")) {
            const bool clicked = AiAssistantMouseDown(s, row.x, row.y) && AiAssistantMouseUp(s, row.x, row.y);
            check(clicked && read() == (current.at(1) == L"整理照片" ? L"按日期分组。" : L"先检查报告。\n列出归档建议。") &&
                  Chat(s).blocks.empty() && !Chat(s).busy, "mouse down/up inserts the clicked rule without sending");
        }
        SetWindowTextW(edit, L"");
        type(L"/");
    }
    type(L"归档");
    const bool hit = check(wait_names({L"归档报告"}), "Chinese keyword leaves the matching saved workflow");
    if (hit) {
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 1);
        SendMessageW(edit, WM_CHAR, L'\r', 1);
        Pump(20);
        check(read() == L"先检查报告。\n列出归档建议。" && names().empty(),
              "Enter replaces query with exact multiline steps and dismisses choices");
        SendMessageW(edit, EM_SETSEL, static_cast<WPARAM>(-1), -1);
        type(L"好");
        check(edit == s.aiAssistant.edit && read() == L"先检查报告。\n列出归档建议。好",
              "inserted steps remain editable in the same HWND");
        check(Chat(s).blocks.empty() && !Chat(s).busy, "choice Enter sends no turn");
        SendMessageW(edit, EM_SETSEL, 0, 0);
        SendMessageW(edit, WM_KEYDOWN, VK_DOWN, 1);
        DWORD caret = 0;
        SendMessageW(edit, EM_GETSEL, 0, reinterpret_cast<LPARAM>(&caret));
        check(caret >= read().find(L'\n') + 1, "Down moves the ordinary multiline caret after choices close");
    }
    SetWindowTextW(edit, L"");
    type(L"/整理");
    if (check(wait_names({L"整理照片"}), "new query reopens choices")) {
        SendMessageW(edit, WM_KEYDOWN, VK_ESCAPE, 1);
        SendMessageW(edit, WM_CHAR, 27, 1);
        Pump(35);
        check(read() == L"/整理" && s.aiAssistant.open && names().empty(),
              "Escape dismisses choices without changing draft or closing panel");
    }
    for (const auto* path : {L"/归档/报告", L"C:/归档报告", L"普通/归档", L"/不存在"}) {
        SetWindowTextW(edit, L"");
        type(path);
        Pump(90);
        check(read() == path && names().empty(), "path or unmatched draft has no choices and remains intact");
    }
    SetWindowTextW(edit, L"");
    std::vector<app::ai::WorkflowRule> long_rules;
    std::vector<std::wstring> long_names;
    for (int i = 1; i <= 8; ++i) {
        const auto id = std::to_string(i);
        long_rules.push_back({id, "rule" + id, "", "step" + id, i});
        long_names.push_back(L"rule" + std::to_wstring(i));
    }
    if (check(app::ai::SaveWorkflows(long_rules), "write eight isolated rules exceeding the five-row viewport")) {
        type(L"/");
        if (check(wait_names(long_names), "all eight saved rules remain available")) {
            const auto last_visible = [&] {
                for (int y = 0; y < 550; y += 2) {
                    const auto h = panel.HitTest(160, static_cast<float>(y));
                    if (IsChoice(h.part) && h.index == 7) return true;
                }
                return false;
            };
            check(draw() && !last_visible(), "last rule starts outside narrow visible rows");
            const auto trace_key = [&](const char* key, int n) {
                auto vm = std::make_unique<ui::WindowViewModel>();
                FillAiAssistantVm(s, *vm);
                const auto draft = read();
                char utf8[256]{};
                WideCharToMultiByte(CP_UTF8, 0, draft.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
                std::printf("key=%s count=%d selected=%d matches=%zu focused=%d shift=%d ctrl=%d alt=%d draft=%s\n",
                            key, n, Selected(vm->ai_panel), Names(vm->ai_panel).size(), GetFocus() == edit,
                            GetKeyState(VK_SHIFT) < 0, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_MENU) < 0, utf8);
            };
            trace_key("before", 0);
            for (int i = 0; i < 7; ++i) {
                SendMessageW(edit, WM_KEYDOWN, VK_DOWN, 1);
                trace_key("Down", i + 1);
            }
            check(draw() && last_visible(), "Down scrolls the last rule into a painted hit target");
            const auto chosen = names().at(7);
            SendMessageW(edit, WM_KEYDOWN, VK_TAB, 1);
            SendMessageW(edit, WM_CHAR, L'\t', 1);
            trace_key("Tab", 1);
            check(read() == L"step" + chosen.substr(4) && names().empty() && Chat(s).blocks.empty() && !Chat(s).busy,
                  "Tab inserts the last visible rule without sending");
        }
    }
    SetWindowTextW(edit, L"");
    if (check(app::ai::SaveWorkflows({}), "clear only the isolated rule fixture")) {
        type(L"/");
        bool hint = false;
        const auto until = GetTickCount64() + 1600;
        do {
            Pump(5);
            auto vm = std::make_unique<ui::WindowViewModel>();
            FillAiAssistantVm(s, *vm);
            hint = HasEmptyHint(vm->ai_panel);
        } while (!hint && GetTickCount64() < until);
        if (check(hint && names().empty(), "empty store shows a hint instead of selectable rows")) {
            SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 1);
            check(read() == L"/" && Chat(s).blocks.empty() && !Chat(s).busy, "empty slash Enter does not send");
        }
        SetWindowTextW(edit, L"");
        check(app::ai::SaveWorkflows({{"new", "新规则", "", "新步骤", 3}}), "save a new isolated workflow");
        type(L"/新");
        if (check(wait_names({L"新规则"}), "next invocation sees newly saved workflow")) {
            SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 1);
            SendMessageW(edit, WM_CHAR, L'\r', 1);
            type(L"！");
            if (check(read() == L"新步骤！" && Chat(s).blocks.empty(), "edited expansion still awaits explicit send")) {
                SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 1);
                SendMessageW(edit, WM_CHAR, L'\r', 1);
                size_t turns = 0;
                bool exact = false;
                for (const auto& block : Chat(s).blocks) if (block.kind == ui::AiBlockKind::User) {
                    ++turns;
                    exact = block.text == L"新步骤！";
                }
                check(read().empty() && exact && turns == 1, "second explicit Enter sends exactly one edited user turn via offline demo");
            }
        }
    }
    s.worker.Stop();
    Pump(20);
    AiAssistantDestroy(s);
    DestroyWindow(s.hwnd);
    s.hwnd = nullptr;
    state.reset();
    OleUninitialize();
    if (SetThreadDesktop(previous_desktop)) CloseDesktop(desktop);
    std::printf("workflow_failures=%u\n", failures);
    return failures ? 1 : 0;
}
} // namespace pulse::workflow_probe
