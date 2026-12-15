#pragma once
#include <string>

namespace pulse {
struct AppState;
namespace ui { struct GitPackView; }

std::wstring GitPackDisplayName();
void FillGitPackView(ui::GitPackView& view);
bool GitPackAction(AppState& s, int action);
void TickGitPackInstall(AppState& s);
bool RetryGitPackInstall(AppState& s);
} // namespace pulse
