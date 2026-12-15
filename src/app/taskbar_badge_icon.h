#pragma once
// Icons for the taskbar progress (taskbar_progress.cpp): the state badge shown
// as the button's overlay and the glyphs of the thumbnail toolbar buttons.
// Drawn per DPI size; the caller destroys them (DestroyIcon).
#include <windows.h>
#include <cstdint>
#include "taskbar_progress_model.h"

namespace pulse {
enum class ThumbGlyph : uint8_t { Pause, Resume, Show, Cancel };

// A round badge in the overlay's bottom-right corner, ringed in the taskbar's
// surface color `ring_rgb` so it separates from the Pulse icon. Null for None.
HICON MakeTaskbarBadgeIcon(app::TaskbarBadge badge, uint32_t ring_rgb, int size);
// A thumbnail-toolbar glyph; `light_glyph`: white for a dark flyout, else near black.
HICON MakeThumbButtonIcon(ThumbGlyph glyph, bool light_glyph, int size);
// The taskbar follows the Windows mode (SystemUsesLightTheme), not Pulse's theme.
bool TaskbarUsesLightTheme();
}  // namespace pulse
