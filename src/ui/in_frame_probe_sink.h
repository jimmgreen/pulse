#pragma once
#include <d2d1.h>
namespace pulse::ui::flyout_probe {
inline thread_local void (*painted)(const D2D1_RECT_F&) = nullptr;
}
