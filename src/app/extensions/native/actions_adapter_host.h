#pragma once
#include "actions_adapter.h"
#include <windows.h>

namespace pulse::extensions::native {

ActionsBackend MakeActionsBackend(HWND owner);

} // namespace pulse::extensions::native
