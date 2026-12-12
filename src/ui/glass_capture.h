// glass_capture.h — 常驻玻璃：Windows.Graphics.Capture 捕获窗口背后的桌面，
// 用会话排除名单 (IDisplayGraphicsCaptureSession, 24H2) 把本窗口从画面里去掉，
// 模糊后画进窗口自己的 swapchain。与 DWM 的 Mica/Acrylic 不同：不随焦点降级，
// 也不设置 WDA_EXCLUDEFROMCAPTURE（窗口在截图/录屏里照常可见）。
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <d2d1_3.h>
#include <memory>

namespace pulse::ui {

class GlassCapture {
public:
    GlassCapture();
    ~GlassCapture();
    GlassCapture(const GlassCapture&) = delete;
    GlassCapture& operator=(const GlassCapture&) = delete;

    // 24H2 + 无边框捕获能力都具备时才有画面。
    static bool Available();

    // 每帧调用。没有可用画面（首帧未到、接口不可用、窗口隐藏）时返回 false，
    // 调用方应当画不透明底色，不要留透明窗口。
    bool Draw(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest, HWND hwnd,
              ID3D11Device* d3d, bool dark, float scale);
    void Shutdown();

private:
    struct Impl;
    bool StartSession(Impl& s, ID3D11Device* device, HMONITOR monitor);
    void StopSession(Impl& s);
    std::unique_ptr<Impl> impl_;
    bool failed_ = false;
};

}  // namespace pulse::ui
