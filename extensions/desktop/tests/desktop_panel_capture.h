#pragma once

#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace pulse::desktop::test {

// Print the client and its controls into a DIB. No input desktop, screen DC,
// cursor movement or foreground window is needed. Unset means no output.
inline bool CapturePanel(HWND window, const wchar_t* filename) {
    constexpr auto key = L"PULSE_DESKTOP_PANEL_CAPTURE";
    const DWORD length = GetEnvironmentVariableW(key, nullptr, 0);
    if (!length) return true;
    std::wstring folder(length, L'\0');
    const DWORD copied = GetEnvironmentVariableW(key, folder.data(), length);
    if (!copied || copied >= length) return false;
    folder.resize(copied);
    if (!window || !filename || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return false;
    wchar_t desktop[256]{};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop,
                                   sizeof(desktop), &needed)) return false;
    const std::wstring_view name(desktop);
    if (!name.starts_with(L"PulseRuleEditorTest-") && !name.starts_with(L"PulseQuickAccessQA-")) return false;

    const std::filesystem::path leaf(filename);
    if (leaf.has_parent_path() || leaf.extension() != L".bmp") return false;
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    if (error) return false;
    RECT bounds{};
    if (!GetClientRect(window, &bounds) || IsRectEmpty(&bounds)) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = bounds.right;
    info.bmiHeader.biHeight = -bounds.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    const size_t pixels = static_cast<size_t>(bounds.right) * static_cast<size_t>(bounds.bottom);
    if (pixels > (MAXDWORD - sizeof(BITMAPFILEHEADER) - sizeof(BITMAPINFOHEADER)) / 4) return false;
    info.bmiHeader.biSizeImage = static_cast<DWORD>(pixels * 4);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib) {
        DeleteDC(dc);
        return false;
    }
    const auto previous = SelectObject(dc, dib);
    const int base = SaveDC(dc);
    SendMessageW(window, WM_PRINT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
    RestoreDC(dc, base);
    // Give each child its own viewport. Parent clipping and layered EDITs can
    // otherwise leave holes when relying solely on the PRF_CHILDREN flag.
    HWND first = GetWindow(window, GW_CHILD);
    for (HWND child = first ? GetWindow(first, GW_HWNDLAST) : nullptr;
         child; child = GetWindow(child, GW_HWNDPREV)) {
        if (!IsWindowVisible(child)) continue;
        RECT r{};
        if (!GetWindowRect(child, &r) || IsRectEmpty(&r)) continue;
        MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&r), 2);
        const int saved = SaveDC(dc);
        IntersectClipRect(dc, r.left, r.top, r.right, r.bottom);
        SetViewportOrgEx(dc, r.left, r.top, nullptr);
        SendMessageW(child, WM_PRINT, reinterpret_cast<WPARAM>(dc),
                     PRF_CLIENT | PRF_ERASEBKGND | PRF_NONCLIENT | PRF_CHILDREN);
        RestoreDC(dc, saved);
    }
    GdiFlush();
    SelectObject(dc, previous);
    DeleteDC(dc);
    auto* data = static_cast<uint32_t*>(bits);
    for (size_t i = 0; i < pixels; ++i) data[i] |= 0xff000000u;
    BITMAPFILEHEADER header{};
    header.bfType = 0x4d42;
    header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
    header.bfSize = header.bfOffBits + info.bmiHeader.biSizeImage;
    std::ofstream out(std::filesystem::path(folder) / leaf, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    out.write(reinterpret_cast<const char*>(&info.bmiHeader), sizeof(info.bmiHeader));
    out.write(static_cast<const char*>(bits), info.bmiHeader.biSizeImage);
    out.close();
    DeleteObject(dib);
    return static_cast<bool>(out);
}

} // namespace pulse::desktop::test
