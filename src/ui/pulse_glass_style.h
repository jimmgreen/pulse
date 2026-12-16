#pragma once
#include <d2d1_1.h>
#include <memory>
#include <string_view>

namespace pulse::ui {

struct Theme;
struct WindowViewModel;
namespace glass { struct ControlState; }

// Pulse keeps its layout, input, text and automation. LiquidGlassUI owns the
// visual controls, including the material under the content.
enum class GlassWidget {
    Button, Quiet, Accent, Field, Check, Radio, Switch, Slider, Track, Segment,
    Badge, Menu, MenuItem, Tooltip, ScrollThumb, Progress, Activity, Spinner, Tag, Card, Sheet,
    Search, Chip, Divider, Count, Segmented,
    // LiquidGlassUI SplitButton (position: -1 none, 0 main, 1 drop hovered; the height follows the rect;
    // label "accent" with color.a > 0 = the accent glass in that colour)
    // and InfoBar panel + type bead (stops: 0 info, 1 success, 2 warning, 3 error).
    Split, InfoBar,
    // LiquidGlassUI Kbd keycap (Small, 20 DIP): glass face on a skirt crescent;
    // Pulse draws the legend. state.pressed sinks the cap.
    Key,
    // LiquidGlassUI Carousel 的透镜珠：浮在图片 / 视频上的玻璃（沉浸式预览的标题栏）。
    // 不取样页面背景；color.a > 0 时是强调色珠。
    Lens,
    // LiquidGlassUI ActionButton（Small，32 DIP）：label 是文字，右端分开一颗玻璃液滴（stops：0 箭头，
    // 1 火花）。position：0 空闲（液滴分开）、1 进行中（液滴融回，转圈）、2 成功（勾）。
    // color.a > 0 时是强调色玻璃。宽度由调用方给：左距 16 + 文字 + 52。
    Action
};

enum class GlassPart {
    Pane, Inspector, Tab, Navigation, Field, Selected, Command, Shelf, Status, Flyout, Sidebar, Toolbar, File, Hover,
    // LiquidGlassUI Toolbar 的面玻璃胶囊：一条操作栏（选中操作条）。
    Bar
};

// Per MainRenderer. Coordinates stay in Pulse client pixels, including partially
// repainted frames. Pickers and builds without LiquidGlassUI use the old paths.
class PulseGlassStyle {
public:
#ifdef PULSE_NATIVE_GLASS_UI
    void Begin(ID2D1DeviceContext* dc, const WindowViewModel& vm, Theme& theme,
               float scale, bool embedded, bool high_contrast);
    void BeginControls(ID2D1DeviceContext* dc, bool dark, float scale, bool disable = false);
    bool Widget(GlassWidget kind, D2D1_RECT_F rect, const glass::ControlState& state,
                D2D1_COLOR_F color = {}, float position = 0.0f, int stops = 0,
                std::wstring_view label = {});
    bool DrawBackdrop(D2D1_RECT_F bounds);
    bool Draw(GlassPart part, D2D1_RECT_F rect, bool hot = false, float alpha = 1.0f);
    // 这块区域是否落在本帧已经画下的一块玻璃上（落在上面的东西不再叠玻璃）。
    bool OnGlass(D2D1_RECT_F rect) const;
    void Reset() noexcept { state_.reset(); }
    bool Active() const noexcept { return !!state_; }
    bool Workspace() const noexcept;
    bool Refracting() const noexcept;
#else
    void Begin(ID2D1DeviceContext*, const WindowViewModel&, Theme&, float, bool, bool) {}
    void BeginControls(ID2D1DeviceContext*, bool, float, bool = false) {}
    bool Widget(GlassWidget, D2D1_RECT_F, const glass::ControlState&,
                D2D1_COLOR_F = {}, float = 0.0f, int = 0, std::wstring_view = {}) { return false; }
    bool DrawBackdrop(D2D1_RECT_F) { return false; }
    bool Draw(GlassPart, D2D1_RECT_F, bool = false, float = 1.0f) { return false; }
    bool OnGlass(D2D1_RECT_F) const { return false; }
    void Reset() noexcept {}
    bool Active() const noexcept { return false; }
    bool Workspace() const noexcept { return false; }
    bool Refracting() const noexcept { return false; }
#endif

private:
    struct State;
    std::shared_ptr<State> state_;
};

// Text, divider and fill colours tuned for content that sits on the glass
// backdrop. Windows that paint their own backdrop (DrawBackdrop) use this so
// their labels and hairlines match the main window.
#ifdef PULSE_NATIVE_GLASS_UI
void ApplyGlassWindowTheme(Theme& theme, bool dark);
#else
inline void ApplyGlassWindowTheme(Theme&, bool) {}
#endif

} // namespace pulse::ui
