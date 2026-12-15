#pragma once
#include "../ui/ui_renderer_internal.h"
#include "../ui/window_glass_controls.h"

static int RunGlassRateProbe(AppState& s, const wchar_t* output) {
    if (!s.isolatedTest || !GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr, 0)) return 2;
    std::ofstream log{std::filesystem::path(output)};
    int failures = 0;
    auto check = [&](bool good, const char* label) {
        log << (good ? "[PASS] " : "[FAIL] ") << label << std::endl;
        failures += !good;
    };
    s.appPrefs.persist = false;
    s.appPrefs.window_effect = L"liquid-glass";
    s.appPrefs.window_glass.rate = 0;
    s.appPrefs.window_glass.battery = false;
    OpenSettingsTab(s, 0);
    const float old_scale = s.scale;
    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        s.scale = scale;
        s.renderer.SetScale(scale);
        for (int width : {720, 1120}) {
            SetWindowPos(s.hwnd, nullptr, 10, 10, width, 1000, SWP_NOACTIVATE | SWP_NOZORDER);
            s.compositor.Resize(width, 1000);
            const auto rect = D2D1::RectF(0, 0, static_cast<float>(width), 1000);
            ui::fluent::Painter painter(&s.compositor);
            auto layout = [&] {
                return ui::MakeSettingsLayout(BuildVm(s, false), rect, scale,
                    s.renderer.TitleBarHeight(), 28 * scale, &painter);
            };
            s.settings.SetScroll(0, s.renderer.SettingsMaxScroll(BuildVm(s, false), rect.right, rect.bottom));
            const auto page = layout();
            s.settings.SetScroll(page.glass_rate.top - page.content.top - 20 * scale,
                s.renderer.SettingsMaxScroll(BuildVm(s, false), rect.right, rect.bottom));
            log << "width=" << width << " scale=" << scale << std::endl;
            for (int index : {0, 1, 2, 3, 0}) {
                const auto visible = layout();
                const auto cell = visible.glass_rates[index];
                check(cell.right > cell.left && cell.top >= visible.content.top &&
                    cell.bottom <= visible.content.bottom, "rate cell visible and nonempty");
                check(cell.right-cell.left >= 72*scale, "full rate label fits with control padding");
                const int x = static_cast<int>((cell.left + cell.right) / 2);
                const int y = static_cast<int>((cell.top + cell.bottom) / 2);
                const auto hit = s.renderer.HitTest(BuildVm(s, false), rect, static_cast<float>(x), static_cast<float>(y));
                check(hit.region == ui::HitTestResult::SettingsToggle && hit.index == ui::kGlassRateHit + index,
                    "painted rate cell matches production hit test");
                SendMessageW(s.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x,y));
                SendMessageW(s.hwnd, WM_LBUTTONUP, 0, MAKELPARAM(x,y));
                check(s.appPrefs.window_glass.rate == ui::kGlassRates[index], "actual click applies intended rate");
                app::AppPrefs saved;
                check(saved.FromJson(s.appPrefs.ToJson()) && saved.window_glass.rate == ui::kGlassRates[index],
                    "selected rate survives production serialization");
            }
            Render(s);
            const auto path = std::filesystem::path(output).parent_path() /
                (L"rate-" + std::to_wstring(width) + L"-" + std::to_wstring(static_cast<int>(scale*100)) + L".png");
            check(s.compositor.SaveSnapshot(path.c_str()), "actual settings frame saved");
        }
    }
    s.scale = old_scale;
    s.renderer.SetScale(old_scale);
    log << "failures=" << failures << std::endl;
    return failures ? 1 : 0;
}
