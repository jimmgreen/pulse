#include "../ui/fluent_components.h"
#include "../ui/pulse_glass_color_picker.h"
#include "../ui/tab_mru_view.h"
#include "../ui/window_switcher_view.h"
#include "../ui/pulse_glass_style.h"
#include "../ui/ui_view_model.h"
#include "../ui/FluentTokens.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <memory>

namespace {
using namespace pulse::ui;
using Microsoft::WRL::ComPtr;
int failures = 0;
void Check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

// A successful EndDraw alone does not guarantee that a translucent title bar
// has any pixels beneath it. Read the canvas outside the test lenses.
bool HasCanvas(ID2D1DeviceContext* dc, ID2D1Bitmap1* target, bool dark) {
    ComPtr<ID2D1Bitmap1> copy;
    const D2D1_SIZE_U size = target->GetPixelSize();
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, target->GetPixelFormat());
    if (FAILED(dc->CreateBitmap(size, nullptr, 0, props, &copy)) ||
        FAILED(copy->CopyFromBitmap(nullptr, target, nullptr))) return false;
    D2D1_MAPPED_RECT data{};
    if (FAILED(copy->Map(D2D1_MAP_OPTIONS_READ, &data))) return false;
    const auto* top = data.bits + 4 * data.pitch + 4 * 8;
    const auto* bottom = data.bits + (size.height - 5) * data.pitch + 4 * (size.width - 9);
    const bool ok = top[3] == 255 && bottom[3] == 255 && (top[1] < 128) == dark &&
        (top[0] != bottom[0] || top[1] != bottom[1] || top[2] != bottom[2]);
    return SUCCEEDED(copy->Unmap()) && ok;
}

float Linear(float s) {
    return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

float PixelLuminance(const BYTE* pixel) {
    return 0.2126f * Linear(pixel[2] / 255.0f) + 0.7152f * Linear(pixel[1] / 255.0f) +
           0.0722f * Linear(pixel[0] / 255.0f);
}

void VerifyFrostedOverlay(ID2D1DeviceContext* dc, ID2D1Bitmap1* target, bool dark) {
    ComPtr<ID2D1SolidColorBrush> bright;
    if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), &bright))) {
        Check(false, "frosted backdrop fixture");
        return;
    }
    PulseGlassStyle popup;
    popup.BeginControls(dc, dark, 1, false);
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0, 0, 0));
    dc->FillRectangle(D2D1::RectF(300, 0, 600, 420), bright.Get());
    Check(popup.Widget(GlassWidget::Menu, {40, 40, 560, 380}, {.selected = true}, {}, 14),
          "frosted overlay accepts an already composed backdrop");
    if (FAILED(dc->EndDraw())) { Check(false, "overlay draw submitted"); return; }

    ComPtr<ID2D1Bitmap1> copy;
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, target->GetPixelFormat());
    if (FAILED(dc->CreateBitmap(target->GetPixelSize(), nullptr, 0, props, &copy)) ||
        FAILED(copy->CopyFromBitmap(nullptr, target, nullptr))) {
        Check(false, "overlay pixels available for readback");
        return;
    }
    D2D1_MAPPED_RECT data{};
    if (FAILED(copy->Map(D2D1_MAP_OPTIONS_READ, &data))) { Check(false, "map frosted overlay"); return; }
    const auto pixel = [&](int x, int y) { return data.bits + y * data.pitch + 4 * x; };
    const float black = PixelLuminance(pixel(100, 204));
    const float white = PixelLuminance(pixel(500, 204));
    const BYTE light_ink[] = {255, 247, 242};
    const BYTE dark_ink[] = {61, 36, 18};
    const float foreground = PixelLuminance(dark ? light_ink : dark_ink);
    const auto contrast = [foreground](float bg) {
        return (std::max(foreground, bg) + 0.05f) / (std::min(foreground, bg) + 0.05f);
    };
    Check(white > black + 0.022f, "frosted overlay preserves the real backdrop");
    Check(std::min(contrast(black), contrast(white)) >= 4.5f, "fixed text contrasts with both backdrop extremes");
    Check(pixel(20, 204)[0] == 0 && pixel(580, 204)[0] == 255 &&
          pixel(40, 40)[0] < 8, "plate bounds and corner remain clipped");
    Check(SUCCEEDED(copy->Unmap()), "frosted readback released");
}

void ExerciseColorPicker(ID2D1DeviceContext* dc, bool dark, float scale) {
    using Picker = PulseGlassColorPicker;
    using Decision = Picker::Decision;
    Picker picker(0xff2fdff1u, dark, false);
    Check(picker.Value() == 0xff2fdff1u, "picker opens on the caller's exact RGB");
    Check(picker.Paint(dc, 5, scale, 12 * scale), "picker renders a LiquidGlassUI top layer");
    picker.Down(40, 337);
    picker.Up(40, 337);
    Check(picker.Value() == 0xffff3b30u, "preset remains a pending change");
    // The first preset is coral (#ff3b30). Set the hue to 0 before testing the SV extrema.
    picker.Down(30, 241);
    picker.Up(30, 241);
    picker.Down(31, 74);
    picker.Move(250, 71);
    picker.Up(250, 71);
    Check(picker.Value() == 0xffff0000u, "saturation/value drag reaches pure red");
    picker.Down(140, 241);
    picker.Up(140, 241);
    Check(picker.Value() == 0xff00ffffu, "hue track selects cyan");
    picker.Down(140, 267);
    picker.Up(140, 267);
    Check((picker.Value() >> 24) == 128u, "opacity is independent of hue");
    for (wchar_t c : std::wstring_view(L"#789abc42")) picker.Character(c);
    Check(picker.Key(VK_RETURN) == Decision::Continue && picker.Value() == 0x42789abcu,
          "library RGBA input commits to a local ARGB draft");
    picker.Character(L'F');
    Check(picker.Key(VK_ESCAPE) == Decision::Continue && picker.Value() == 0x42789abcu,
          "escape reverts text editing");
    Check(picker.Key(VK_ESCAPE) == Decision::Cancel, "second escape cancels popup");
    Picker confirm(0xff800040u, dark, true);
    for (int i = 0; i < 90; ++i) confirm.Tick(1.0f / 60);
    Check(confirm.Paint(dc, 5, scale, 12 * scale), "animated picker settles on the device");
    confirm.Key(VK_RIGHT);
    const auto adjusted = confirm.Value();
    confirm.Key(VK_DOWN);
    Check(confirm.Value() != adjusted, "keyboard changes brightness");
    for (wchar_t c : std::wstring_view(L"12DE34")) confirm.Character(c);
    Check(confirm.Commit() == 0xff12de34u, "confirmation accepts pending Hex input");
    Picker enter(0xff113355u, dark, false);
    Check(enter.Key(VK_RETURN) == Decision::Accept && enter.Commit() == 0xff113355u,
          "enter accepts the unchanged RGB");
}

void ExerciseWidgets(PulseGlassStyle& style, float scale) {
    const auto tint = D2D1::ColorF(0x1770df);
    const auto draw = [&](GlassWidget kind, float x, float y, float w, float h, int state) {
        fluent::ControlState control{};
        control.checked = state == 1 || state == 2;
        control.hovered = state == 1;
        control.pressed = state == 2;
        control.focused = state == 2;
        control.enabled = state != 3;
        return style.Widget(kind, {x * scale, y * scale, (x + w) * scale, (y + h) * scale},
                            control, tint, 0.4f, 4);
    };
    for (int state = 0; state < 4; ++state) {
        const float y = 74.0f + 40.0f * static_cast<float>(state);
        Check(draw(GlassWidget::Switch, 20, y, 42, 22, state) &&
              draw(GlassWidget::Check, 74, y, 18, 18, state) &&
              draw(GlassWidget::Radio, 107, y, 18, 18, state), "switch, checkbox, radio states");
        Check(draw(GlassWidget::Slider, 142, y, 111, 24, state) &&
              draw(GlassWidget::Segment, 270, y, 46, 26, state) &&
              draw(GlassWidget::Button, 328, y, 56, 26, state), "slider, segment, button states");
    }
    fluent::ControlState moving{};
    moving.checked = true;
    moving.check_progress = 0.5f;
    Check(style.Widget(GlassWidget::Switch, {440, 100, 482, 122}, moving, tint), "mid-transition liquid switch");
    Check(draw(GlassWidget::Field, 14, 240, 110, 28, 2) &&
          draw(GlassWidget::Progress, 140, 250, 105, 6, 0) &&
          draw(GlassWidget::Badge, 266, 242, 50, 20, 0), "focused input, progress, badge");
    Check(draw(GlassWidget::Search, 26, 8, 230, 40, 2) &&
          style.Widget(GlassWidget::Chip, {20 * scale, 60 * scale, 170 * scale, 84 * scale}, {}, {}, 0, 0, L"Ctrl + K") &&
          style.Widget(GlassWidget::Count, {177 * scale, 60 * scale, 212 * scale, 82 * scale}, {}, tint, 0, 0, L"2") &&
          style.Widget(GlassWidget::Divider, {12 * scale, 88 * scale, 285 * scale, 120 * scale}, {}, {}, 0, 0, L"Navigation"),
          "search, shortcut chip, count and caption divider");
    for (float half : {-1.0f, 0.0f, 1.0f})
        Check(style.Widget(GlassWidget::Split, {20 * scale, 128 * scale, 92 * scale, 160 * scale}, {}, tint, half),
              "split button with each half hovered");
    for (int severity = 0; severity < 4; ++severity)
        Check(style.Widget(GlassWidget::InfoBar, {12 * scale, 200 * scale, 300 * scale, 232 * scale}, {}, tint, 0, severity),
              "info bar panel and type bead");
    for (int count : {2, 3, 4}) {
        for (int i = 0; i < count; ++i)
            Check(style.Widget(GlassWidget::Segmented, {24, 122, 306, 158}, {}, {}, static_cast<float>(i), count),
                  "complete equal-width segmented track");
    }
    for (float phase : {0.72f, 0.14f}) {
        Check(style.Widget(GlassWidget::Activity, {26, 286, 195, 292}, {}, tint, phase) &&
              style.Widget(GlassWidget::Spinner, {210, 270, 244, 304}, {}, tint, phase) &&
              style.Widget(GlassWidget::Tag, {252, 284, 264, 296}, {}, tint),
              "busy controls and tag draw before and after wrap");
    }
}

void ExerciseSwitchers(ID2D1DeviceContext* dc, PulseGlassStyle& style, const Theme& theme) {
    ComPtr<IDWriteFactory> factory;
    ComPtr<IDWriteTextFormat> font;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) ||
        FAILED(factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13, L"en-us", &font))) {
        Check(false, "switcher text formats");
        return;
    }
    constexpr D2D1_RECT_F client{0, 0, 600, 420};
    TabMruView recent;
    TabMruData tabs;
    tabs.rows = {{L"Photos", L"C:\\Sample"}, {L"Video", L"C:\\Sample"}};
    tabs.hints = {{{true, L"Esc"}, {false, L"Close"}}};
    recent.Show(tabs, client, 1, nullptr);
    WindowSwitcherView switcher;
    WindowSwitcherData windows;
    for (const auto* name : {L"Photos", L"Video"}) {
        WindowSwitcherCard card;
        card.name = name;
        card.tabs = {name};
        windows.cards.push_back(std::move(card));
    }
    switcher.Show(windows, client, 1, nullptr);
    int plates = 0;
    const auto surface = [&](D2D1_RECT_F r, float, Theme&, float opacity) {
        const bool drawn = style.Draw(GlassPart::Flyout, r, false, opacity);
        if (drawn) ++plates;
        return drawn;
    };
    Sleep(300); // Allow both real opening motions to settle before the single offscreen draw.
    Check(recent.SetHover(1) && switcher.SetHover(1), "both switchers accept a second-item hover");
    recent.Draw(dc, factory.Get(), font.Get(), theme, surface, &style);
    switcher.Draw(dc, factory.Get(), font.Get(), theme, surface, &style);
    Check(plates == 2, "both switchers draw into the shared glass scene");
    bool row_hit = false, card_hit = false;
    for (int y = 0; y < 420; y += 8) {
        for (int x = 0; x < 600; x += 8) {
            row_hit |= recent.HitRow(static_cast<float>(x), static_cast<float>(y)) == 1;
            card_hit |= switcher.HitCard(static_cast<float>(x), static_cast<float>(y)) == 1;
        }
    }
    Check(row_hit && card_hit, "switcher hit regions follow their second items");
    recent.Hide();
    switcher.Hide();
}

bool Run() {
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Bitmap1> bitmap;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) ||
        FAILED(d3d.As(&dxgi)) || FAILED(D2D1CreateDevice(dxgi.Get(), nullptr, &device)) ||
        FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)) ||
        FAILED(dc->CreateBitmap({600, 420}, nullptr, 0, D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                         D2D1_ALPHA_MODE_PREMULTIPLIED)), &bitmap))) return false;
    dc->SetTarget(bitmap.Get());
    PulseGlassStyle style;
    auto vm = std::make_unique<WindowViewModel>();
    vm->window_effect = WindowEffect::MicaAlt;
    Theme theme{};
    constexpr D2D1_RECT_F full{0, 0, 600, 420};
    for (int pass = 0; pass < 2; ++pass) {
        vm->dark = pass != 0;
        style.Begin(dc.Get(), *vm, theme, pass ? 1.5f : 1.0f, false, false);
        Check(style.Active(), "native material enabled");
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0.0f));
        dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        Check(style.DrawBackdrop(full), "LiquidGlassUI host drew backdrop");
        Check(style.Draw(GlassPart::Pane, {16, 90, 420, 404}) && style.Refracting(), "real panel refraction");
        Check(!style.Widget(GlassWidget::Button, {100, 200, 160, 226}, {}) &&
              !style.Widget(GlassWidget::Chip, {180, 200, 240, 222}, {}, {}, 0, 0, L"main"),
              "controls on panel glass stay plain (no glass on glass)");
        ExerciseSwitchers(dc.Get(), style, theme);
        // The switchers are a top layer; the widget gallery below starts a fresh sheet.
        Check(style.Widget(GlassWidget::Sheet, full, {}), "fresh sheet layer");
        ExerciseWidgets(style, pass ? 1.5f : 1.0f);
        ExerciseColorPicker(dc.Get(), vm->dark, pass ? 1.5f : 1.0f);
        dc->SetTransform(D2D1::Matrix3x2F::Translation(2, 3));
        Check(style.Draw(GlassPart::Field, {35, 22, 398, 72}, true), "address lens");
        Check(style.Workspace() && style.Draw(GlassPart::Sidebar, {10, 20, 162, 394}) &&
              style.Draw(GlassPart::Toolbar, {175, 20, 580, 74}), "independent sidebar and navigation surfaces");
        Check(style.Widget(GlassWidget::Sheet, {172, 90, 580, 385}, {}) &&
              style.Draw(GlassPart::File, {207, 128, 565, 172}), "kit card and file selection");
        Check(!style.Draw(GlassPart::Selected, {0, 0, 0, 3}), "degenerate plate skipped");
        D2D1_MATRIX_3X2_F after{};
        dc->GetTransform(&after);
        Check(after._11 == 1 && after._22 == 1 && after._31 == 2 && after._32 == 3 &&
              dc->GetTextAntialiasMode() == D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE, "host D2D state restored");
        const HRESULT hr = dc->EndDraw();
        if (FAILED(hr)) std::printf("EndDraw: 0x%08lx\n", static_cast<unsigned long>(hr));
        Check(SUCCEEDED(hr), "WARP submitted optical passes");
        Check(SUCCEEDED(hr) && HasCanvas(dc.Get(), bitmap.Get(), vm->dark), "opaque themed canvas behind title and footer");
    }
    // This target uses DIPs at 150%, like the global search surface.
    dc->SetDpi(144, 144);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->BeginDraw();
    dc->Clear(D2D1::ColorF(0, 0.0f));
    style.BeginControls(dc.Get(), false, 1.0f, false);
    Check(style.DrawBackdrop({0, 0, 400, 280}), "search backdrop at 144 dpi");
    Check(style.Widget(GlassWidget::Accent, {300, 210, 390, 256}, {}, D2D1::ColorF(0x007aff)),
          "search chip at 144 dpi");
    float dx{}, dy{};
    dc->GetDpi(&dx, &dy);
    Check(dx == 144 && dy == 144, "target DPI restored after glass draw");
    Check(SUCCEEDED(dc->EndDraw()) && HasCanvas(dc.Get(), bitmap.Get(), false),
          "DIP canvas reaches bottom right pixel area at 150 percent");
    dc->SetDpi(96, 96);
    PulseGlassStyle popup;
    popup.BeginControls(dc.Get(), false, 1.0f, false);
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    Check(popup.Widget(GlassWidget::Menu, full, {}), "detached menu surface");
    ExerciseWidgets(popup, 1.0f);
    Check(SUCCEEDED(dc->EndDraw()), "detached control host submitted");
    VerifyFrostedOverlay(dc.Get(), bitmap.Get(), false);
    VerifyFrostedOverlay(dc.Get(), bitmap.Get(), true);
    vm->background_image = L"user-wallpaper";
    style.Begin(dc.Get(), *vm, theme, 1.0f, false, false);
    Check(!style.DrawBackdrop(full), "wallpaper remains owned by Pulse");
    Check(style.Workspace(), "wallpaper keeps the glass workspace layout");
    vm->background_image.clear();
    vm->window_effect = WindowEffect::LiquidGlass;
    style.Begin(dc.Get(), *vm, theme, 1.0f, false, false);
    Check(!style.DrawBackdrop(full), "live desktop remains owned by Pulse");
    Check(style.Workspace(), "live material keeps the glass workspace layout");
    style.Begin(dc.Get(), *vm, theme, 1.0f, true, false);
    Check(!style.Active(), "embedded picker keeps its renderer");
    style.Begin(dc.Get(), *vm, theme, 1.0f, false, true);
    Check(!style.Active(), "high contrast keeps its renderer");
    vm->safe_mode = true;
    style.Begin(dc.Get(), *vm, theme, 1.0f, false, false);
    Check(!style.Active(), "safe mode keeps its renderer");
    return true;
}
} // namespace

int main() {
    SetEnvironmentVariableW(L"PULSE_GLASS_UI", L"regular");
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init)) return 2;
    const bool created = Run();
    CoUninitialize();
    Check(created, "offscreen graphics device");
    return failures == 0 ? 0 : 1;
}
