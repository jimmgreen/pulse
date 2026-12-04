#pragma once
#include <windows.h>

namespace pulse::ui {
// Call on the provider STA, after its last picker has been destroyed and
// before dismantling the host apartment. A queue supplied by the host is
// never owned or shut down by Pulse.
HRESULT ShutdownOwnedWindowGlassQueue() noexcept;
}
