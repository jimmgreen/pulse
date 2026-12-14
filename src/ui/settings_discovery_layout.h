#pragma once
#include "settings_discovery_ui.h"
#include <d2d1.h>
#include <algorithm>
#include <vector>

namespace pulse::ui {
struct HubButton {
    D2D1_RECT_F bounds{};
    int key = 0;
};
struct HubLine {
    D2D1_RECT_F bounds{}, control{}, pin{}, reset{};
    int index = 0;
    bool first = false;
};
struct SettingsHubLayout {
    D2D1_RECT_F header{}, back{}, forward{}, theme{}, title{}, primary{}, secondary{}, tertiary{};
    D2D1_RECT_F quick{}, scenes{}, recent{}, pinned{}, available{}, empty{}, card{}, viewport{};
    int drag_slot = -1;
    D2D1_RECT_F drag_gap{};
    std::vector<HubLine> lines;
    std::vector<D2D1_RECT_F> tiles;
    std::vector<HubButton> buttons;

    void Add(D2D1_RECT_F bounds, HubAction op, int id = 0) {
        buttons.push_back({bounds, HubKey(op, id)});
    }
};

inline D2D1_RECT_F HubSearchBox(const D2D1_RECT_F& body, float scale) {
    const float margin = std::clamp((body.right - body.left) * 0.039f, 14.0f * scale, 46.0f * scale);
    const float y = body.top + 15.0f * scale;
    return D2D1::RectF(body.left + margin, y, body.right - margin, y + 42.0f * scale);
}
} // namespace pulse::ui
