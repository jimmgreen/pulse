// Rendering stays in the presentation host. Standalone table readers do not
// link Direct2D, DirectWrite, WIC or the optional PNG encoder.
#pragma once

#include <vector>

namespace pulse::preview::xlsx {

inline bool (*g_chart_renderer)(const std::vector<unsigned char>& xml, unsigned width_px, unsigned height_px,
                                const std::vector<unsigned>& theme, std::vector<unsigned char>& png) = nullptr;

} // namespace pulse::preview::xlsx
