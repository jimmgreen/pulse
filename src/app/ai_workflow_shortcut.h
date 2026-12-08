#pragma once
#include <windows.h>
#include <string>

namespace pulse {
struct AppState;
namespace ui { struct AiPanelViewModel; }
namespace workflow_shortcut {
constexpr UINT kLoaded = WM_APP + 214; // sent only to the composer EDIT
void Update(AppState& s, const std::wstring& text);
void Loaded(AppState& s);
void Dismiss(AppState& s);
bool Key(AppState& s, WPARAM vk);
bool Choose(AppState& s, int index);
void Fill(const AppState& s, ui::AiPanelViewModel& vm);
}
}
