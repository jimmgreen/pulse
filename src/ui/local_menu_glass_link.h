#pragma once
#include "fluent_menu.h"
#include "dialog_glass_link.h"

namespace pulse::ui::local_menu_glass {
// The full application supplies the optics. Standalone picker DLLs and tests
// without an explicitly registered settings owner keep their existing menus.
using Binder = void (*)(FluentMenu&, Compositor&, HWND, bool);
inline thread_local Binder binder{};
inline void Configure(FluentMenu& menu, Compositor& source, bool complete, HWND anchor = nullptr) {
    if (binder) binder(menu, source, anchor, complete);
}
}
