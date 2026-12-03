#pragma once

#ifdef PULSE_WITH_PHONE_LINK

#include <windows.h>
#include <string>
#include <vector>

namespace pulse {

struct AppState;
namespace ui {
struct WindowViewModel;
enum class PhoneLinkAction;
}

inline constexpr int kPhoneLinkSendCommand = 5401;
inline constexpr int kPhoneLinkScoreCommand = 5402;
inline constexpr UINT WM_PHONE_LINK_OFFER = WM_APP + 145;

std::vector<std::wstring> PhoneLinkFileSelection(AppState& s);
void PhoneLinkSendFiles(AppState& s, const std::vector<std::wstring>& paths);
void PhoneLinkShowScore(AppState& s, POINT anchor);
void FillPhoneLinkSettings(AppState& s, ui::WindowViewModel& vm);
void LayoutPhoneLinkText(AppState& s, const ui::WindowViewModel& vm);
bool IsPhoneLinkTextEditor(HWND window);
void HandlePhoneLinkSettings(AppState& s, ui::PhoneLinkAction action, int transfer);
void PhoneLinkOpenOffer(AppState& s, UINT_PTR notice = 0);
void PhoneLinkDismissTrayOffer();
void PhoneLinkTick(AppState& s);
bool PhoneLinkMayExit(AppState& s);
void PhoneLinkStop();

} // namespace pulse
#endif
