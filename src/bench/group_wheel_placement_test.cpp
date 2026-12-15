#include "../ui/group_wheel_placement.h"

#include <cmath>
#include <cstdio>

using pulse::ui::PlaceGroupWheel;
namespace {
int failed = 0;
void Check(bool b, const char* s) { std::printf("[%s] %s\n", b ? "PASS" : "FAIL", s); failed += !b; }
bool Inside(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left >= b.left && a.top >= b.top && a.right <= b.right && a.bottom <= b.bottom &&
        a.left < a.right && a.top < a.bottom;
}
}
int main() {
    const D2D1_RECT_F client{0, 0, 1000, 700};
    const D2D1_RECT_F top_anchor{105, 36, 148, 64};
    const D2D1_RECT_F bottom_anchor{105, 652, 148, 684};
    const auto top = PlaceGroupWheel(top_anchor, client, 1.0f);
    const auto bottom = PlaceGroupWheel(bottom_anchor, client, 1.0f);
    Check(Inside(top, client) && top.top >= top_anchor.bottom, "top toolbar keeps a downward menu");
    Check(Inside(bottom, client) && bottom.bottom <= bottom_anchor.top,
          "bottom toolbar opens above and keeps the entire menu visible");
    const D2D1_RECT_F compact{12, 25, 340, 290};
    const D2D1_RECT_F compact_bottom{240, 230, 320, 280};
    const auto narrow = PlaceGroupWheel(compact_bottom, compact, 1.25f);
    Check(Inside(narrow, compact), "narrow high-DPI pane keeps the wheel in the client");
    const auto short_window = PlaceGroupWheel({100, 125, 150, 167}, {0, 0, 360, 194}, 1.5f);
    Check(Inside(short_window, {0, 0, 360, 194}), "short high-DPI pane does not lose the wheel offscreen");
    const auto wide_right = PlaceGroupWheel({930, 31, 995, 65}, client, 1.0f);
    Check(Inside(wide_right, client) && std::abs(wide_right.right - 988.0f) < 0.1f,
          "rightmost anchor clamps to client rather than hiding labels");
    return failed ? 1 : 0;
}
