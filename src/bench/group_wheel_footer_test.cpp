#include "../common/windows_compat.h"
#include "../ui/group_wheel.h"
#include "../ui/fluent_components.h"
#include "../ui/FluentTokens.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <vector>
#include <wincodec.h>

namespace {
using namespace pulse;
int failures = 0;
void Check(bool good, const wchar_t* name) {
    failures += !good;
    std::wprintf(L"[%ls] %ls\n", good ? L"PASS" : L"FAIL", name);
}

void TestGroupWheelFooter(const std::filesystem::path& output) {
    const HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
        0, 0, 1000, 700, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(hwnd != nullptr, L"wheel footer: isolated owner created");
    if (!hwnd) return;
    {
        ui::Compositor compositor;
        if (!compositor.Init(hwnd)) {
            Check(false, L"wheel footer: initialize compositor");
        } else {
            constexpr float scale = 1.25f;
            compositor.RecreateTextFormats(scale);
            const auto bounds = D2D1::RectF(0, 0, 1000, 700);
            const auto toolbar = D2D1::RectF(780, 622, 840, 671);
            const auto theme = ui::MakeTheme(true, D2D1::ColorF(0x0078d4));
            auto* dc = compositor.Dc();
            ui::GroupWheel wheel;
            ui::fluent::Painter footer_painter(&compositor);
            footer_painter.SetScale(scale);
            auto unrelated_theme = theme;
            unrelated_theme.text.a = unrelated_theme.accent_text.a = 0.0f;
            const auto has_ink = [&](IWICBitmapSource* image, int button) {
                int left = 1000, right = 0, top = 700, bottom = 0;
                for (int y = 0; y < static_cast<int>(toolbar.top); y += 2) {
                    for (int x = 0; x < 1000; x += 2) {
                        if (wheel.HitFooter(static_cast<float>(x), static_cast<float>(y)) != button) continue;
                        left = std::min(left, x);
                        right = std::max(right, x);
                        top = std::min(top, y);
                        bottom = std::max(bottom, y);
                    }
                }
                // Sample the label area only, excluding the border and the keycap.
                const WICRect roi{left + 12, top + 10, (right - left) / 2 - 13, bottom - top - 20};
                if (roi.Width <= 0 || roi.Height <= 0) return false;
                const UINT stride = static_cast<UINT>(roi.Width) * 4;
                std::vector<BYTE> pixels(stride * static_cast<UINT>(roi.Height));
                if (FAILED(image->CopyPixels(&roi, stride, static_cast<UINT>(pixels.size()), pixels.data()))) return false;
                size_t bright = 0, muted = 0;
                for (size_t i = 0; i < pixels.size(); i += 4) {
                    if (std::min({pixels[i], pixels[i + 1], pixels[i + 2]}) >= 165) ++bright;
                    if (std::min({pixels[i], pixels[i + 1], pixels[i + 2]}) <= 90) ++muted;
                }
                return bright >= 12 && muted >= 12;
            };
            for (const bool sort : {true, false}) {
                ui::GroupWheelData data;
                data.sort_controls = sort;
                data.cancel_text = L"\u53D6\u6D88";
                data.apply_text = L"\u5E94\u7528";
                data.options.emplace_back();
                data.options[0].name = L"\u540D\u79F0";
                wheel.Open(std::move(data), toolbar, bounds, scale, false);
                wheel.Tick(GetTickCount64());
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0x202020));
                // Other surfaces have already used the shared painter. The wheel
                // must bind its own palette rather than inheriting their text ink.
                footer_painter.BeginFrame(unrelated_theme);
                wheel.Draw(dc, compositor.DwriteFactory(), compositor.TextFormat(), theme, &footer_painter);
                Check(SUCCEEDED(dc->EndDraw()), sort ? L"sort wheel: draws" : L"group wheel: draws");
                const auto shot = (output / (sort ? L"sort-wheel-bottom.png" : L"group-wheel-bottom.png")).wstring();
                ui::ComPtr<IWICImagingFactory> wic;
                ui::ComPtr<IWICBitmapDecoder> decoder;
                ui::ComPtr<IWICBitmapFrameDecode> frame;
                ui::ComPtr<IWICFormatConverter> image;
                const bool captured = compositor.SaveSnapshot(shot.c_str()) &&
                    SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                    SUCCEEDED(wic->CreateDecoderFromFilename(shot.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
                    SUCCEEDED(decoder->GetFrame(0, &frame)) &&
                    SUCCEEDED(wic->CreateFormatConverter(&image)) &&
                    SUCCEEDED(image->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
                        WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom));
                Check(captured && has_ink(image.get(), ui::GroupWheel::kFooterCancel),
                      sort ? L"sort wheel: Cancel text painted" : L"group wheel: Cancel text painted");
                Check(captured && has_ink(image.get(), ui::GroupWheel::kFooterApply),
                      sort ? L"sort wheel: Apply text painted" : L"group wheel: Apply text painted");
                wheel.Close();
            }
        }
    }
    DestroyWindow(hwnd);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    const std::filesystem::path output(argv[1]);
    if (!std::filesystem::is_directory(output)) return 2;
    TestGroupWheelFooter(output);
    CoUninitialize();
    return failures ? 1 : 0;
}
