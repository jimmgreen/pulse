#pragma once
#include <windows.h>
namespace pulse::ui {
inline constexpr UINT kWindowUnderlayFrame = WM_APP + 0x61d;
inline constexpr UINT_PTR kWindowUnderlayPoll = 0x57474c53;
}
