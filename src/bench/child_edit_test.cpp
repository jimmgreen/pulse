#include "../ui/edit_host.h"
#include "../ui/FluentTokens.h"
#include "../ui/ui_compositor.h"
#include "../ui/typography.h"
#include "../ui/icon_name_layout.h"
#include "../ui/lumatext_renderer.h"
#include "../common/localization.h"
#include <cstdio>
#include <string>
#include <commctrl.h>
#include <dwmapi.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <utility>

namespace {
int failures = 0;
bool force_present_failure = false;
bool probe_frame_publication = false;
bool probe_filter_resize = false;
bool probe_filter_dark = false;
void Check(bool ok, const char* message) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
    if (!ok) ++failures;
}
LRESULT CALLBACK EditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto& compositor = *reinterpret_cast<pulse::ui::Compositor*>(data);
    auto* format = force_present_failure ? nullptr : compositor.TextFormat();
    const auto foreground = probe_filter_resize ? pulse::ui::ColorFromRef(pulse::ui::EditTextColor(probe_filter_dark)) : D2D1::ColorF(1, 1, 1);
    DWORD flags = 0;
    const bool redirected = GetLayeredWindowAttributes(hwnd, nullptr, nullptr, &flags) && (flags & LWA_ALPHA);
    const auto background = probe_frame_publication ? D2D1::ColorF(0.0f, 1.0f, 0.0f)
        : probe_filter_resize ? pulse::ui::ColorFromRef(pulse::ui::EditBackColor(probe_filter_dark)) : D2D1::ColorF(0, redirected ? 1.0f : 0.0f);
    LRESULT result = 0;
    if (pulse::ui::HandleChildEditMessage(compositor, format, foreground,
        background, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)), hwnd, msg, wp, lp, result)) return result;
    return pulse::ui::DefPresentedChildEditProc(compositor, format, foreground,
        background, hwnd, msg, wp, lp);
}
LRESULT CALLBACK FilterResizeOwnerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COMMAND && HIWORD(wp) == EN_CHANGE) {
        const HWND edit = reinterpret_cast<HWND>(lp);
        RECT rc{}; GetWindowRect(edit, &rc);
        // Same reentrant shrink/grow as SyncFilterEditor -> LayoutFilterEditor.
        SetWindowPos(edit, nullptr, 0, 0, GetWindowTextLengthW(edit) ? 260 : 300,
            rc.bottom - rc.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
bool CaptureFilterInk(HWND edit, bool dark, int scale_index) {
    RECT rc{}; GetClientRect(edit, &rc);
    HDC source=GetDC(edit), dc=CreateCompatibleDC(source);
    BITMAPINFO info{}; info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth=rc.right; info.bmiHeader.biHeight=-rc.bottom;
    info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32; info.bmiHeader.biCompression=BI_RGB;
    void* pixels=nullptr; HBITMAP bmp=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
    const auto old=SelectObject(dc,bmp);
    const bool copied=BitBlt(dc,0,0,rc.right,rc.bottom,source,0,0,SRCCOPY)!=FALSE; GdiFlush();
    unsigned ink=0; const auto* data=static_cast<const uint32_t*>(pixels);
    if(copied) for(int i=0;i<rc.right*rc.bottom;++i) if(dark ? (data[i]&255)>160 : (data[i]&255)<100) ++ink;
    wchar_t path[180]{}; swprintf_s(path,L"bench_data/filter_text_feedback/filter-%s-%d.bmp",dark?L"dark":L"light",scale_index);
    FILE* out=nullptr; _wfopen_s(&out,path,L"wb");
    if(out){BITMAPFILEHEADER header{};header.bfType=0x4d42;header.bfOffBits=sizeof(header)+sizeof(info.bmiHeader);header.bfSize=header.bfOffBits+rc.right*rc.bottom*4;
        fwrite(&header,sizeof(header),1,out);fwrite(&info.bmiHeader,sizeof(info.bmiHeader),1,out);fwrite(pixels,4,rc.right*rc.bottom,out);fclose(out);}
    SelectObject(dc,old);DeleteObject(bmp);DeleteDC(dc);ReleaseDC(edit,source);
    std::printf("[PIXEL] dark=%d scale=%d ink=%u copied=%d\n",dark,scale_index,ink,copied);
    return copied&&ink>20;
}
int guarded_paints = 0;
LRESULT CALLBACK FrameProbeProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg != WM_PAINT) return DefSubclassProc(hwnd, msg, wp, lp);
    BYTE alpha = 255; DWORD flags = 0;
    Check(GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && alpha == 0,
        "show/resize paint starts before redirected surface publication");
    const LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
    RECT client{}; GetClientRect(hwnd, &client);
    HDC dc = GetDC(hwnd);
    GdiFlush();
    const COLORREF pixel = GetPixel(dc, client.right - 2, client.bottom - 2);
    ReleaseDC(hwnd, dc);
    if (pixel != RGB(0, 255, 0))
        std::printf("[DIAG] redirected DC pixel=%08lx expected=0000ff00 size=%ldx%ld\n",
            static_cast<unsigned long>(pixel), client.right, client.bottom);
    Check(pixel == RGB(0, 255, 0), "actual redirected DC has initialized background before reveal");
    ++guarded_paints;
    return result;
}
bool HasRenderedText(pulse::ui::Compositor& compositor, HWND edit, bool dark = true) {
    RECT rect{};
    GetClientRect(edit, &rect);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = rect.right;
    info.bmiHeader.biHeight = -rect.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!dc || !bitmap) {
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        return false;
    }
    const auto old = SelectObject(dc, bitmap);
    const bool painted = compositor.PaintLumaEdit(edit, dc, compositor.TextFormat(),
        pulse::ui::ColorFromRef(pulse::ui::EditTextColor(dark)),
        pulse::ui::ColorFromRef(pulse::ui::EditBackColor(dark)));
    GdiFlush();
    int ink = 0;
    bool background_matches = false;
    const auto* data = static_cast<const std::uint32_t*>(pixels);
    if (painted) {
        const COLORREF background = pulse::ui::EditBackColor(dark);
        const std::uint32_t expected = (GetRValue(background) << 16) |
            (GetGValue(background) << 8) | GetBValue(background);
        background_matches = (data[rect.right * rect.bottom - 1] & 0xffffffu) == expected;
        for (int i = 0; i < rect.right * rect.bottom; ++i)
            if (dark ? (data[i] & 0xff) > 160 : (data[i] & 0xff) < 100) ++ink;
    }
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    if (!painted || ink <= 20) {
        const auto* stats = compositor.GetLumaTextStats();
        std::printf("[DIAG] edit painted=%d ink=%d size=%ldx%ld format=%d builds=%llu hits=%llu\n",
            painted ? 1 : 0, ink, rect.right, rect.bottom, compositor.TextFormat() ? 1 : 0,
            static_cast<unsigned long long>(stats ? stats->edit_layout_builds : 0),
            static_cast<unsigned long long>(stats ? stats->edit_layout_cache_hits : 0));
    }
    return painted && ink > 20 && background_matches;
}

void CheckEditLayoutCache(HWND parent, pulse::ui::Compositor& compositor) {
    // Init creates graphics resources; production callers initialize formats
    // separately before presenting editors, as the other fixtures do below.
    compositor.RecreateTextFormats(1.0f);
    Check(compositor.TextFormat() != nullptr, "initialize cache fixture text format");
    HWND edit = pulse::ui::CreateChildEdit(parent, L"cache 中文");
    Check(edit != nullptr, "create isolated edit layout cache fixture");
    if (!edit) return;
    SetWindowPos(edit, nullptr, 20, 30, 320, 30, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(parent, SW_SHOWNOACTIVATE);
    Check(HasRenderedText(compositor, edit), "warm actual DirectWrite editor layout");
    auto builds = compositor.GetLumaTextStats()->edit_layout_builds;
    const auto hits = compositor.GetLumaTextStats()->edit_layout_cache_hits;
    Check(HasRenderedText(compositor, edit) && HasRenderedText(compositor, edit) &&
        compositor.GetLumaTextStats()->edit_layout_builds == builds &&
        compositor.GetLumaTextStats()->edit_layout_cache_hits >= hits + 2,
        "unchanged editor repaints reuse layout without reshaping");
    SetWindowTextW(edit, L"changed 中文");
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "text change rebuilds editor layout");
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    SetWindowPos(edit, nullptr, 20, 30, 320, 45, SWP_NOZORDER | SWP_NOACTIVATE);
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "height change rebuilds editor layout");
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    pulse::ui::typography::InvalidateCaches();
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "font generation change rebuilds editor layout with the same format pointer");
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    compositor.RecreateTextFormats(1.5f);
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "new format and font size rebuild editor layout");
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    compositor.TextFormat()->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT);
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "in-place reading direction change rebuilds editor layout");
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    compositor.TextFormat()->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 28.0f, 22.0f);
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "in-place line spacing change rebuilds editor layout");
    compositor.RecreateTextFormats(1.0f);
    for (int i = 0; i < 5; ++i) {
        const std::wstring text = L"bounded layout " + std::to_wstring(i);
        SetWindowTextW(edit, text.c_str());
        Check(HasRenderedText(compositor, edit), "populate bounded editor layout slots");
    }
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    SetWindowTextW(edit, L"bounded layout 0");
    Check(HasRenderedText(compositor, edit) && compositor.GetLumaTextStats()->edit_layout_builds > builds,
        "fifth distinct layout evicts the oldest of four retained slots");
    const std::wstring long_text(4097, L'a');
    SetWindowTextW(edit, long_text.c_str());
    builds = compositor.GetLumaTextStats()->edit_layout_builds;
    Check(HasRenderedText(compositor, edit) && HasRenderedText(compositor, edit) &&
        compositor.GetLumaTextStats()->edit_layout_builds == builds + 2,
        "oversized editor text is rendered without cache retention");
    DestroyWindow(edit);
    ShowWindow(parent, SW_HIDE);
}
void CheckSelectionSync(pulse::ui::Compositor& compositor, HWND edit) {
    const std::wstring text = L"0123456789abcdef";
    auto set_text = [&](const std::wstring& value) {
        SendMessageW(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(value.c_str()));
    };
    auto point = [&](int index) {
        float width = 0;
        compositor.MeasureLumaText(text.substr(0, static_cast<size_t>(index)), compositor.TextFormat(), width);
        return MAKELPARAM(static_cast<int>(width + 2.5f), 10);
    };
    auto click = [&](int index, bool shift = false) {
        SendMessageW(edit, WM_LBUTTONDOWN, MK_LBUTTON | (shift ? MK_SHIFT : 0), point(index));
        SendMessageW(edit, WM_LBUTTONUP, 0, point(index));
    };
    auto selection = [&] {
        DWORD first = 0, last = 0;
        SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&first), reinterpret_cast<LPARAM>(&last));
        return std::pair{first, last};
    };
    set_text(text); click(5);
    SendMessageW(edit, WM_KEYDOWN, VK_HOME, 0);
    click(10, true);
    auto range = selection();
    Check(range.first == 0 && range.second == 10, "mouse then native Home then Shift-click uses current caret anchor");
    SendMessageW(edit, WM_CHAR, L'X', 0);
    wchar_t content[128]{};
    GetWindowTextW(edit, content, ARRAYSIZE(content));
    Check(std::wstring(content) == L"Xabcdef", "typing replaces the visibly selected current range");
    // #116: an IME composition starts from a caret, never from a selection.
    set_text(L"a.txt");
    SendMessageW(edit, EM_SETSEL, 0, 1);
    SendMessageW(edit, WM_IME_STARTCOMPOSITION, 0, 0);
    GetWindowTextW(edit, content, ARRAYSIZE(content));
    Check(std::wstring(content) == L".txt" && selection() == std::pair<DWORD, DWORD>{0, 0},
        "IME composition deletes the selected stem before it starts");
    SendMessageW(edit, WM_IME_ENDCOMPOSITION, 0, 0);
    set_text(L"a.txt");
    SendMessageW(edit, EM_SETSEL, 1, 1);
    SendMessageW(edit, WM_IME_STARTCOMPOSITION, 0, 0);
    GetWindowTextW(edit, content, ARRAYSIZE(content));
    Check(std::wstring(content) == L"a.txt" && selection() == std::pair<DWORD, DWORD>{1, 1},
        "IME composition at a caret leaves the text alone");
    SendMessageW(edit, WM_IME_ENDCOMPOSITION, 0, 0);
    set_text(text);
    SendMessageW(edit, EM_SETSEL, 8, 3);
    click(5, true);
    Check(selection() == std::pair<DWORD, DWORD>{5, 8}, "programmatic reverse selection keeps its original active end and anchor");
    {
        BYTE keys[256]{};
        GetKeyboardState(keys);
        const BYTE prev_shift = keys[VK_SHIFT];
        keys[VK_SHIFT] = 0x80;
        SetKeyboardState(keys);
        SendMessageW(edit, EM_SETSEL, 8, 3);
        SendMessageW(edit, WM_KEYDOWN, VK_LEFT, 0);
        const auto after_left = selection();
        SendMessageW(edit, WM_KEYDOWN, VK_RIGHT, 0);
        const auto after_right = selection();
        keys[VK_SHIFT] = prev_shift;
        SetKeyboardState(keys);
        Check(after_left == std::pair<DWORD, DWORD>{2, 8} && after_right == std::pair<DWORD, DWORD>{3, 8},
              "Shift+Left/Right after reverse selection moves the active end instead of the anchor (#617)");
    }
    SendMessageW(edit, EM_SETSEL, 0, -1);
    click(5, true);
    Check(selection() == std::pair<DWORD, DWORD>{0, 5}, "select-all followed by Shift-click starts at the new native anchor");
    set_text(text); click(2);
    SendMessageW(edit, WM_LBUTTONDOWN, MK_LBUTTON, point(2));
    SendMessageW(edit, WM_MOUSEMOVE, MK_LBUTTON, point(7));
    SendMessageW(edit, WM_LBUTTONUP, 0, point(7));
    Check(selection() == std::pair<DWORD, DWORD>{2, 7}, "internal mouse EM_SETSEL preserves the drag anchor");
    SendMessageW(edit, EM_SETSEL, 4, 4);
    SendMessageW(edit, WM_KEYDOWN, VK_RIGHT, 0);
    click(9, true);
    Check(selection() == std::pair<DWORD, DWORD>{5, 9}, "native arrow updates the subsequent mouse anchor");
    HWND other = pulse::ui::CreateChildEdit(GetParent(edit), L"other field");
    SetWindowSubclass(other, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
    SetWindowPos(other, nullptr, 20, 90, 180, 30, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    pulse::ui::PresentChildEdit(compositor, compositor.TextFormat(),
        D2D1::ColorF(1, 1, 1), D2D1::ColorF(0, 0, 0), other);
    SendMessageW(edit, EM_SETSEL, 8, 3);
    SendMessageW(other, EM_SETSEL, 7, 7);
    DestroyWindow(other);
    click(5, true);
    Check(selection() == std::pair<DWORD, DWORD>{5, 8},
        "another editor and its destruction cannot leak a stale anchor to this field");
    RECT rect{}; GetClientRect(edit, &rect);
    SetWindowPos(edit, nullptr, 0, 0, 90, rect.bottom, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    set_text(L"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
    click(2); SendMessageW(edit, WM_KEYDOWN, VK_END, 0);
    SendMessageW(edit, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(45, 10));
    SendMessageW(edit, WM_LBUTTONUP, 0, MAKELPARAM(45, 10));
    range = selection();
    Check(range.first == range.second && range.first > 40,
        "click after native End uses the same scrolled text origin as painting");
    SetWindowPos(edit, nullptr, 0, 0, rect.right, rect.bottom, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    set_text(L"show 中文");
}

void CheckUiFontFamily(pulse::ui::Compositor& compositor) {
    using namespace pulse::ui;
    pulse::l10n::SetLanguage(L"zh-CN");
    typography::SetUiFontScale(100);
    typography::InvalidateCaches();
    compositor.RecreateTextFormats(1.0f);

    const auto& families = typography::UiFontFamilies(compositor.DwriteFactory());
    bool unique = true, no_symbols = true;
    std::wstring first_family;
    for (size_t i = 1; i < families.size(); ++i) {
        if (first_family.empty()) first_family = families[i].family;
        std::wstring lower = families[i].family;
        for (wchar_t& c : lower) c = static_cast<wchar_t>(std::towlower(c));
        for (const wchar_t* marker : {L"wingdings", L"webdings", L"marlett", L"mdl2", L"icons", L"emoji"}) {
            if (lower.find(marker) != std::wstring::npos) no_symbols = false;
        }
        for (size_t j = i + 1; j < families.size(); ++j) {
            if (_wcsicmp(families[i].family.c_str(), families[j].family.c_str()) == 0) unique = false;
        }
    }
    std::wprintf(L"[FONTS] count=%zu first=%s\n", families.size(),
        first_family.empty() ? L"-" : first_family.c_str());
    Check(families.size() > 10 && families.front().family.empty(),
        "font picker lists installed families behind a system-default entry");
    Check(unique, "font picker lists each family once");
    Check(no_symbols, "font picker hides glyph and emoji families");

    const std::wstring original = typography::UiFontFamily();
    const std::uint64_t generation = typography::Generation();
    IDWriteTextFormat* plain = nullptr;
    typography::CreateTextFormat(compositor.DwriteFactory(), {typography::FontRole::Text, 14.0f}, &plain);
    wchar_t plain_family[128]{};
    if (plain) plain->GetFontFamilyName(plain_family, 128);
    const float plain_advance = typography::MeasureAdvance(compositor.DwriteFactory(), plain, L"AVAVAVAV");
    HFONT plain_edit = typography::CreateEditFont(1.0f);
    LOGFONTW plain_edit_details{};
    GetObjectW(plain_edit, sizeof(plain_edit_details), &plain_edit_details);
    std::wprintf(L"[FONTS] default text=%s edit=%s\n", plain_family, plain_edit_details.lfFaceName);
    Check(plain && plain_family[0] != 0 && std::wstring(plain_family) != L"Times New Roman",
        "an empty setting keeps the language default family");

    typography::SetUiFontFamily(L"Times New Roman");
    Check(typography::Generation() > generation, "choosing a family bumps the format generation");
    IDWriteTextFormat* custom = nullptr;
    typography::CreateTextFormat(compositor.DwriteFactory(), {typography::FontRole::Text, 14.0f}, &custom);
    wchar_t custom_family[128]{};
    if (custom) custom->GetFontFamilyName(custom_family, 128);
    const float custom_advance = typography::MeasureAdvance(compositor.DwriteFactory(), custom, L"AVAVAVAV");
    std::wprintf(L"[FONTS] advance plain=%.3f custom=%.3f\n", plain_advance, custom_advance);
    Check(custom && _wcsicmp(custom_family, L"Times New Roman") == 0,
        "a chosen installed family reaches DirectWrite text");
    Check(std::abs(custom_advance - plain_advance) > 0.5f,
        "the chosen family changes measured advances");
    HFONT edit_font = typography::CreateEditFont(1.0f);
    LOGFONTW edit_details{};
    Check(edit_font && GetObjectW(edit_font, sizeof(edit_details), &edit_details) == static_cast<int>(sizeof(edit_details)) &&
        _wcsicmp(edit_details.lfFaceName, L"Times New Roman") == 0,
        "native edit controls use the chosen family");
    if (edit_font) DeleteObject(edit_font);

    const std::wstring long_name =
        L"2026年度结构设计施工图-地下车库-最终审核修改版本-第十二版-含变更说明.dwg";
    const auto layout = [&](IDWriteTextFormat* format) {
        return icon_name::LayoutIconName(&compositor, compositor.DwriteFactory(), format,
            long_name, 150.0f, 2);
    };
    const auto fits = [&](const icon_name::IconNameLayout& truncated, IDWriteTextFormat* format) {
        size_t start = 0;
        const std::wstring& shown = truncated.shown;
        while (start <= shown.size()) {
            size_t end = shown.find(L'\u2028', start);
            if (end == std::wstring::npos) end = shown.size();
            if (end > start && typography::MeasureLine(&compositor, format,
                    shown.substr(start, end - start)) > 150.0f + 0.5f) return false;
            if (end == shown.size()) break;
            start = end + 1;
        }
        return true;
    };
    const auto plain_layout = layout(compositor.FileNameFormat());
    const auto custom_layout = layout(custom);
    std::wprintf(L"[FONTS] long name plain=%zu custom=%zu truncated=%d/%d\n",
        plain_layout.shown.size(), custom_layout.shown.size(),
        plain_layout.truncated, custom_layout.truncated);
    Check(plain_layout.truncated && custom_layout.truncated &&
        fits(plain_layout, compositor.FileNameFormat()) && fits(custom_layout, custom),
        "long filenames truncate to the widths of the family actually drawn");

    typography::SetUiFontFamily(L"Pulse Missing Family 12345");
    IDWriteTextFormat* missing = nullptr;
    typography::CreateTextFormat(compositor.DwriteFactory(), {typography::FontRole::Text, 14.0f}, &missing);
    wchar_t missing_family[128]{};
    if (missing) missing->GetFontFamilyName(missing_family, 128);
    Check(missing && _wcsicmp(missing_family, plain_family) == 0,
        "an uninstalled family falls back to the original text family");
    edit_font = typography::CreateEditFont(1.0f);
    LOGFONTW missing_edit_details{};
    if (edit_font) GetObjectW(edit_font, sizeof(missing_edit_details), &missing_edit_details);
    std::wprintf(L"[FONTS] missing edit=%s plain=%s\n",
        missing_edit_details.lfFaceName, plain_edit_details.lfFaceName);
    Check(edit_font && _wcsicmp(missing_edit_details.lfFaceName, plain_edit_details.lfFaceName) == 0,
        "native edits fall back with the same missing family");
    if (edit_font) DeleteObject(edit_font);

    if (!first_family.empty()) {
        typography::SetUiFontFamily(first_family);
        IDWriteTextFormat* applied = nullptr;
        typography::CreateTextFormat(compositor.DwriteFactory(), {typography::FontRole::Text, 14.0f}, &applied);
        wchar_t applied_family[128]{};
        if (applied) applied->GetFontFamilyName(applied_family, 128);
        Check(applied && _wcsicmp(applied_family, first_family.c_str()) == 0,
            "an installed family is selectable by its registered name");
        if (applied) applied->Release();
    }

    typography::SetUiFontFamily(original);
    if (plain) plain->Release();
    if (custom) custom->Release();
    if (missing) missing->Release();
    if (plain_edit) DeleteObject(plain_edit);
}
}
LRESULT CALLBACK ClipHostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if ((msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORSTATIC) &&
        !GetPropW(hwnd, L"Pulse.Test.SkipEditMatte") &&
        pulse::ui::SetEditRasterMatte(reinterpret_cast<HWND>(lp), reinterpret_cast<HDC>(wp), RGB(10, 15, 20)))
        return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_NCCALCSIZE && wp) return 0;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
void CheckClipChildrenParentPainted() {
    // Regression: a WS_CLIPCHILDREN + WS_EX_NOREDIRECTIONBITMAP host whose
    // DirectComposition target is topmost=FALSE (the main window and global
    // search) punches a solid hole through its foreground surface for visible
    // non-layered children unless the child carries WS_EX_TRANSPARENT.
    WNDCLASSW wc{};
    wc.lpfnWndProc = ClipHostProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PulseClipChildrenEditHost";
    RegisterClassW(&wc);
    HWND host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"", WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_CLIPCHILDREN,
        -30000, -30000, 420, 120, nullptr, nullptr, wc.hInstance, nullptr);
    Check(host != nullptr, "clipchildren parent-painted host initializes");
    if (!host) return;
    SetWindowPos(host, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    MARGINS empty{};
    DwmExtendFrameIntoClientArea(host, &empty);
    pulse::ui::Compositor compositor;
    Check(compositor.Init(host), "clipchildren parent-painted compositor initializes");
    if (!compositor.Dc()) { DestroyWindow(host); return; }
    compositor.RecreateTextFormats(1.0f);
    ShowWindow(host, SW_SHOWNOACTIVATE);
    auto pump = [] {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    };

    auto capture_stats = [&](HWND edit, int& outer_bright, int& bright_bg, int& dark_ink, int& pure_black, int& pure_white) -> bool {
        auto* dc = compositor.Dc();
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.82f, 0.86f, 0.90f, 1.0f));
        const bool drawn = pulse::ui::DrawPulsePaintedChildEdit(compositor, compositor.TextFormat(),
            D2D1::ColorF(0.04f, 0.06f, 0.08f, 1.0f), D2D1::ColorF(0, 0, 0, 0),
            edit, D2D1::RectF(20.0f, 30.0f, 340.0f, 62.0f));
        const HRESULT end_hr = dc->EndDraw();
        const HRESULT pres_hr = compositor.Present();
        pump();
        DwmFlush();
        Sleep(30);
        pump();
        if (!drawn || FAILED(end_hr) || FAILED(pres_hr)) {
            std::printf("[CLIPCHILDREN-ERR] drawn=%d end_hr=%08lx pres_hr=%08lx dcomp=%d\n",
                drawn ? 1 : 0, static_cast<unsigned long>(end_hr), static_cast<unsigned long>(pres_hr),
                compositor.UsesTransparentComposition() ? 1 : 0);
            return false;
        }

        RECT wr{}, er{};
        GetWindowRect(host, &wr);
        GetWindowRect(edit, &er);
        const int w = wr.right - wr.left, h = wr.bottom - wr.top;
        const int ex0 = (std::max)(0L, er.left - wr.left + 2);
        const int ey0 = (std::max)(0L, er.top - wr.top + 2);
        const int ex1 = (std::min)(static_cast<LONG>(w), er.right - wr.left - 2);
        const int ey1 = (std::min)(static_cast<LONG>(h), er.bottom - wr.top - 2);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        HDC mem = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(mem, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        bool captured = false;
        outer_bright = bright_bg = dark_ink = pure_black = pure_white = 0;
        if (mem && bmp && pixels) {
            HGDIOBJ old = SelectObject(mem, bmp);
            captured = PrintWindow(host, mem, PW_RENDERFULLCONTENT) != FALSE;
            GdiFlush();
            const auto* data = static_cast<const uint32_t*>(pixels);
            if (captured) {
                for (int y = 4; y < 20 && y < h; ++y) {
                    for (int x = 4; x < 60 && x < w; ++x) {
                        const uint32_t p = data[y * w + x];
                        const int b = p & 255, g = (p >> 8) & 255, r = (p >> 16) & 255;
                        if (r > 180 && g > 190 && b > 200) ++outer_bright;
                    }
                }
                for (int y = ey0; y < ey1; ++y) {
                    for (int x = ex0; x < ex1; ++x) {
                        const uint32_t p = data[y * w + x];
                        const int b = p & 255, g = (p >> 8) & 255, r = (p >> 16) & 255;
                        if (r == 0 && g == 0 && b == 0) ++pure_black;
                        if (r == 255 && g == 255 && b == 255) ++pure_white;
                        if (r > 180 && g > 190 && b > 200) ++bright_bg;
                        if (r < 90 && g < 90 && b < 90) ++dark_ink;
                    }
                }
            }
            SelectObject(mem, old);
        }
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        return captured;
    };

    auto inspect = [&](HWND edit, const char* label) {
        SetWindowSubclass(edit, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
        SetWindowPos(edit, nullptr, 20, 30, 320, 32, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        const LONG_PTR ex = GetWindowLongPtrW(edit, GWL_EXSTYLE);
        Check(!(ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT),
            (std::string(label) + ": non-layered child sets WS_EX_TRANSPARENT").c_str());

        int outer_bright = 0, bright_bg = 0, dark_ink = 0, pure_black = 0, pure_white = 0;
        const bool captured = capture_stats(edit, outer_bright, bright_bg, dark_ink, pure_black, pure_white);
        std::printf("[CLIPCHILDREN] %s captured=%d outer_bright=%d bright_bg=%d dark_ink=%d pure_black=%d pure_white=%d\n",
            label, captured ? 1 : 0, outer_bright, bright_bg, dark_ink, pure_black, pure_white);
        Check(captured && outer_bright > 500 && pure_black == 0 && pure_white == 0 && bright_bg > 1000 && dark_ink > 20,
            (std::string(label) + ": DWM-composed capture preserves parent glass background and glyphs").c_str());

        RECT er{};
        GetWindowRect(edit, &er);
        const POINT client_mid{180, 46};
        const LRESULT ht = SendMessageW(edit, WM_NCHITTEST, 0,
            MAKELPARAM((er.left + er.right) / 2, (er.top + er.bottom) / 2));
        Check(ChildWindowFromPointEx(host, client_mid, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED) == edit &&
            ht == HTCLIENT,
            (std::string(label) + ": child retains direct hit-testing").c_str());
    };

    if (HWND plain = pulse::ui::CreatePulsePaintedChildEdit(host, L"测试文档.docx", 0, true)) {
        inspect(plain, "CreatePulsePaintedChildEdit");
        // Negative control: stripping WS_EX_TRANSPARENT reproduces the WS_CLIPCHILDREN hole.
        SetWindowLongPtrW(plain, GWL_EXSTYLE, GetWindowLongPtrW(plain, GWL_EXSTYLE) & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT));
        SetWindowPos(plain, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        int outer_bright = 0, bright_bg = 0, dark_ink = 0, pure_black = 0, pure_white = 0;
        const bool neg_captured = capture_stats(plain, outer_bright, bright_bg, dark_ink, pure_black, pure_white);
        std::printf("[CLIPCHILDREN] negative-control captured=%d outer_bright=%d bright_bg=%d pure_black=%d\n",
            neg_captured ? 1 : 0, outer_bright, bright_bg, pure_black);
        Check(neg_captured && outer_bright > 500 && pure_black > 5000 && bright_bg == 0,
            "negative control: without WS_EX_TRANSPARENT, WS_CLIPCHILDREN punches a solid black hole");
        DestroyWindow(plain);
    } else {
        Check(false, "CreatePulsePaintedChildEdit creates edit");
    }

    if (HWND hosted = pulse::ui::CreateRedirectedChildEdit(host, L"测试文档.docx")) {
        Check(pulse::ui::SetChildEditParentPainted(hosted, true), "SetChildEditParentPainted(true) succeeds");
        inspect(hosted, "SetChildEditParentPainted");
        Check(pulse::ui::SetChildEditParentPainted(hosted, false), "SetChildEditParentPainted(false) succeeds");
        const LONG_PTR restored_ex = GetWindowLongPtrW(hosted, GWL_EXSTYLE);
        Check((restored_ex & WS_EX_LAYERED) != 0 && (restored_ex & WS_EX_TRANSPARENT) == 0,
            "restoring layered mode clears WS_EX_TRANSPARENT to avoid click-through");
        Check(pulse::ui::SetChildEditParentPainted(hosted, true), "re-entering parent-painted mode succeeds");
        inspect(hosted, "SetChildEditParentPainted-reenter");
        DestroyWindow(hosted);
    } else {
        Check(false, "CreateRedirectedChildEdit creates edit");
    }

    if (!compositor.CustomEditEnabled()) {
        // No cooperating WM_CTLCOLOR handling: the opaque native draws on
        // both mattes. The parent must not publish that fitted rectangle.
        if (HWND orphan = pulse::ui::CreatePulsePaintedChildEdit(host, L"unhandled matte", 0, true)) {
            SetWindowSubclass(orphan, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
            SetWindowPos(orphan, nullptr, 20, 30, 320, 32, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            SetPropW(host, L"Pulse.Test.SkipEditMatte", reinterpret_cast<HANDLE>(1));
            int outer_bright = 0, bright_bg = 0, dark_ink = 0, pure_black = 0, pure_white = 0;
            const bool captured = capture_stats(orphan, outer_bright, bright_bg, dark_ink, pure_black, pure_white);
            Check(!captured && pulse::ui::PulsePaintedChildEditError(orphan) != ERROR_SUCCESS,
                "unhandled native text matte is rejected instead of publishing a black or white rectangle");
            RemovePropW(host, L"Pulse.Test.SkipEditMatte");
            DestroyWindow(orphan);
        } else Check(false, "unhandled matte fixture creates edit");
    }
    ShowWindow(host, SW_HIDE);
    DestroyWindow(host);
}

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
if (argc == 2 && std::wstring_view(argv[1]) == L"--clipchildren-parent-painted") {
        const HWND foreground = GetForegroundWindow();
        CheckClipChildrenParentPainted();
        Check(GetForegroundWindow() == foreground, "clipchildren test preserves foreground window");
        CoUninitialize();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--ui-font-family") {
        HWND host = CreateWindowW(L"STATIC", L"", WS_POPUP, -30000, -30000,
            420, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        pulse::ui::Compositor compositor;
        Check(host && compositor.Init(host), "initialize the font-family test compositor");
        if (host && compositor.DwriteFactory()) {
            compositor.RecreateTextFormats(1.0f);
            CheckUiFontFamily(compositor);
        }
        if (host) DestroyWindow(host);
        CoUninitialize();
        std::printf("FAILURES=%d\n", failures);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--wrapped-selection") {
        HWND host = CreateWindowW(L"STATIC", L"", WS_POPUP, -30000, -30000,
            420, 220, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        pulse::ui::Compositor compositor;
        Check(host && compositor.Init(host), "initialize the real editor compositor");
        if (host && !failures) for (const float scale : {1.0f, 1.5f}) {
            compositor.RecreateTextFormats(scale);
            constexpr wchar_t name[] = L"0123456789-ABCDEFGHIJ-0123456789-example.txt";
            HWND edit = pulse::ui::CreateRedirectedChildEdit(host, name);
            Check(edit != nullptr, "create native wrapped rename editor");
            if (!edit) continue;
            SetWindowSubclass(edit, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
            SetPropW(edit, L"Pulse.EditWrap", reinterpret_cast<HANDLE>(1));
            SetWindowPos(edit, nullptr, 4, 4, static_cast<int>(110 * scale), static_cast<int>(130 * scale),
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            ShowWindow(host, SW_SHOWNOACTIVATE);
            Check(compositor.PresentLumaEdit(edit, compositor.TextFormat(), D2D1::ColorF(1, 1, 1),
                D2D1::ColorF(0, 0, 0, 1)), "paint and track the real wrapped text layout");
            const auto range = [&] {
                DWORD lo = 0, hi = 0;
                SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&lo), reinterpret_cast<LPARAM>(&hi));
                return std::pair{lo, hi};
            };
            constexpr DWORD end = static_cast<DWORD>(std::size(name) - 1);
            SendMessageW(edit, EM_SETSEL, end, end);
            BYTE keys[256]{};
            const bool keyboard_read = GetKeyboardState(keys) != FALSE;
            const BYTE old_shift = keys[VK_SHIFT];
            keys[VK_SHIFT] = 0x80;
            Check(keyboard_read && SetKeyboardState(keys), "set Shift state only on the test GUI thread");
            SendMessageW(edit, WM_KEYDOWN, VK_UP, 1);
            const auto up = range();
            SendMessageW(edit, WM_KEYDOWN, VK_LEFT, 1);
            const auto left = range();
            SendMessageW(edit, WM_KEYDOWN, VK_RIGHT, 1);
            const auto right = range();
            keys[VK_SHIFT] = old_shift;
            if (keyboard_read) SetKeyboardState(keys);
            std::printf("scale=%.1f shift_up=%lu,%lu shift_left=%lu,%lu shift_right=%lu,%lu\n",
                scale, up.first, up.second, left.first, left.second, right.first, right.second);
            Check(up.first > 0 && up.first < end && up.second == end,
                "Shift+Up creates a reverse selection from the preceding wrapped line");
            Check(left.first + 1 == up.first && left.second == end && right == up,
                "Shift+Left expands the leading edge, and Shift+Right reverses it (#617)");
            DestroyWindow(edit);
        }
        if (host) DestroyWindow(host);
        CoUninitialize();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--filter-reentrant-resize") {
        probe_filter_resize=true;
        WNDCLASSW wc{};wc.lpfnWndProc=FilterResizeOwnerProc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"PulseFilterResizeFixture";RegisterClassW(&wc);
        for(bool dark:{false,true}) for(int dpi:{96,144,192}) {
            probe_filter_dark=dark;
            HWND host=CreateWindowW(wc.lpszClassName,L"",WS_POPUP,-30000,-30000,600,120,nullptr,nullptr,wc.hInstance,nullptr);
            pulse::ui::Compositor compositor;Check(host&&compositor.Init(host),"real compositor initializes");
            compositor.RecreateTextFormats(dpi/96.0f);ShowWindow(host,SW_SHOWNOACTIVATE);
            HWND edit=pulse::ui::CreateRedirectedChildEdit(host);
            SetWindowSubclass(edit,EditProc,1,reinterpret_cast<DWORD_PTR>(&compositor));pulse::ui::GuardRedirectedChildEditFrames(edit);
            SetWindowPos(edit,nullptr,0,0,300,dpi/3,SWP_NOZORDER|SWP_NOACTIVATE);ShowWindow(edit,SW_SHOWNOACTIVATE);
            SendMessageW(edit,WM_CHAR,L'A',1);SendMessageW(edit,WM_CHAR,L'中',1);
            BYTE alpha=0;DWORD flags=0;GetLayeredWindowAttributes(edit,nullptr,&alpha,&flags);
            wchar_t text[32]{};GetWindowTextW(edit,text,32);Check(std::wstring(text)==L"A中","typed text exists in native input model");
            Check(alpha==255&&!GetPropW(edit,L"Pulse.EditFramePending"),"reentrant input resize completes opaque frame publication");
            Check(CaptureFilterInk(edit,dark,dpi)&&alpha==255,"actual redirected surface has visible contrasting text pixels");
            SendMessageW(edit,EM_SETSEL,0,-1);SendMessageW(edit,WM_CLEAR,0,0);
            SendMessageW(edit,WM_CHAR,L'B',1);GetLayeredWindowAttributes(edit,nullptr,&alpha,&flags);
            Check(alpha==255,"clear then retype remains visible");
            DestroyWindow(edit);DestroyWindow(host);
        }
        UnregisterClassW(wc.lpszClassName,wc.hInstance);CoUninitialize();std::printf("FAILURES=%d\n",failures);return failures?1:0;
    }
    if (argc == 2 && (std::wstring(argv[1]) == L"--filter-frame-publication" ||
        std::wstring(argv[1]) == L"--filter-frame-publication-unguarded")) {
        probe_frame_publication = true;
        HWND host = CreateWindowW(L"STATIC", L"", WS_POPUP, -30000, -30000,
            600, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        pulse::ui::Compositor compositor;
        Check(host && compositor.Init(host), "publication host initializes");
        compositor.RecreateTextFormats(1.0f);
        ShowWindow(host, SW_SHOWNOACTIVATE);
        HWND edit = pulse::ui::CreateRedirectedChildEdit(host, L"filter 中文");
        SetWindowSubclass(edit, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
        SetWindowSubclass(edit, FrameProbeProc, 2, 0);
        if (std::wstring(argv[1]) != L"--filter-frame-publication-unguarded")
            pulse::ui::GuardRedirectedChildEditFrames(edit);
        for (int cycle = 0; cycle < 3; ++cycle) {
            ShowWindow(edit, SW_HIDE);
            SetWindowPos(edit, nullptr, 0, 0, 300 + cycle * 40, 30, SWP_NOZORDER | SWP_NOACTIVATE);
            const int before = guarded_paints;
            ShowWindow(edit, SW_SHOWNOACTIVATE);
            BYTE alpha = 0; DWORD flags = 0;
            Check(guarded_paints > before && GetLayeredWindowAttributes(edit, nullptr, &alpha, &flags) && alpha == 255,
                "first/repeated show publishes only after synchronous paint");
            const int before_resize = guarded_paints;
            SetWindowPos(edit, nullptr, 0, 0, 320 + cycle * 40, 35, SWP_NOZORDER | SWP_NOACTIVATE);
            Check(guarded_paints > before_resize && GetLayeredWindowAttributes(edit, nullptr, &alpha, &flags) && alpha == 255,
                "visible resize repaints before publication");
        }
        DestroyWindow(edit); DestroyWindow(host);
        CoUninitialize(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--first-frame-alpha") {
        HWND host = CreateWindowW(L"STATIC", L"", WS_POPUP, -30000, -30000,
            400, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        for (const bool init_failure : {false, true}) {
            SetEnvironmentVariableW(L"PULSE_TEST_LUMATEXT_INIT_FAILURE", init_failure ? L"1" : nullptr);
            pulse::ui::Compositor compositor;
            Check(host && compositor.Init(host), "first-frame host initializes");
            Check(compositor.CustomEditEnabled() == !init_failure,
                "fault injection selects the intended editor backend");
            HWND edit = pulse::ui::CreateRedirectedChildEdit(host);
            Check(edit != nullptr, "first-frame editor initializes");
            SetWindowPos(edit, nullptr, 0, 0, 300, 30, SWP_NOZORDER | SWP_NOACTIVATE);
            SetLayeredWindowAttributes(edit, 0, 0, LWA_ALPHA);
            if (init_failure) pulse::ui::SynchronizeChildEditBackend(compositor, edit);
            else Check(!pulse::ui::PresentChildEdit(compositor, nullptr,
                D2D1::ColorF(0, 0, 0), D2D1::ColorF(1, 1, 1), edit), "null format forces presentation fallback");
            BYTE alpha = 255; DWORD flags = 0;
            Check(GetLayeredWindowAttributes(edit, nullptr, &alpha, &flags) && alpha == 0,
                init_failure ? "initialization fallback preserves hidden first frame" : "presentation fallback preserves hidden first frame");
            SetLayeredWindowAttributes(edit, 0, 255, LWA_ALPHA);
            Check(GetLayeredWindowAttributes(edit, nullptr, &alpha, &flags) && alpha == 255,
                "host can reveal the prepared native editor");
            DestroyWindow(edit);
        }
        SetEnvironmentVariableW(L"PULSE_TEST_LUMATEXT_INIT_FAILURE", nullptr);
        DestroyWindow(host); CoUninitialize(); return failures ? 1 : 0;
    }
    const HWND foreground = GetForegroundWindow();
    HWND parent = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE, L"STATIC", L"",
        WS_POPUP, -30000, -30000, 700, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    {
        SetEnvironmentVariableW(L"PULSE_TEST_LUMATEXT_INIT_FAILURE", L"1");
        pulse::ui::Compositor compositor;
        Check(parent && compositor.Init(parent), "composition survives a late text engine initialization failure");
        Check(!compositor.LumaTextEnabled(), "partially initialized text engine does not suppress native editing");
        SetEnvironmentVariableW(L"PULSE_TEST_LUMATEXT_INIT_FAILURE", nullptr);
    }
    {
        pulse::ui::Compositor compositor;
        Check(parent && compositor.Init(parent), "create composition host for native child editors");
        Check(compositor.LumaTextEnabled(), "LumaText remains enabled");
        CheckEditLayoutCache(parent, compositor);
        for (const auto [redirected, scale] : {std::pair{false, 1.0f}, std::pair{false, 1.5f},
                std::pair{true, 1.0f}, std::pair{true, 1.5f}}) {
            compositor.RecreateTextFormats(scale);
            HWND edit = pulse::ui::CreateChildEdit(parent, L"show 中文");
            Check(edit && IsChild(parent, edit) && GetAncestor(edit, GA_ROOT) == parent &&
                !(GetWindowLongPtrW(edit, GWL_STYLE) & WS_POPUP), "editor is a real child, not an owned top-level popup");
            if (!edit) continue;
            DWORD initial_flags = 0;
            BYTE initial_alpha = 0;
            Check(GetLayeredWindowAttributes(edit, nullptr, &initial_alpha, &initial_flags) &&
                (initial_flags & LWA_ALPHA) && initial_alpha == 255,
                "shared factory initializes an opaque redirected surface without host setup");
            if (!redirected) {
                // Retain low-level uploaded-surface coverage explicitly; production
                // hosts must inherit the factory's redirected default.
                const LONG_PTR style = GetWindowLongPtrW(edit, GWL_EXSTYLE);
                SetWindowLongPtrW(edit, GWL_EXSTYLE, style & ~WS_EX_LAYERED);
                SetWindowLongPtrW(edit, GWL_EXSTYLE, style | WS_EX_LAYERED);
            }
            SetWindowSubclass(edit, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
            SetWindowPos(edit, nullptr, 20, 30, static_cast<int>(320 * scale), static_cast<int>(30 * scale),
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            ShowWindow(parent, SW_SHOWNOACTIVATE);
            SendMessageW(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"show 中文"));
            Check(compositor.PresentLumaEdit(edit, compositor.TextFormat(), D2D1::ColorF(1, 1, 1),
                D2D1::ColorF(0, redirected ? 1.0f : 0.0f)), "editor presents after native redraw suppression");
            Check(HasRenderedText(compositor, edit), "rendered editor contains visible Unicode glyph pixels");
            if (redirected) {
                for (const bool dark : {false, true, false}) {
                    Check(compositor.PresentLumaEdit(edit, compositor.TextFormat(),
                        pulse::ui::ColorFromRef(pulse::ui::EditTextColor(dark)),
                        pulse::ui::ColorFromRef(pulse::ui::EditBackColor(dark))) &&
                        HasRenderedText(compositor, edit, dark),
                        "redirected filter surface presents contrasting glyphs after theme changes");
                }
            }
            RECT before{}, after{};
            GetWindowRect(edit, &before);
            Check(compositor.PresentLumaEdit(edit, compositor.TextFormat(), D2D1::ColorF(1, 1, 1),
                D2D1::ColorF(0.1f, 0.1f, 0.1f)), "LumaText presents a child bitmap at 100 and 150 percent scale");
            GetWindowRect(edit, &after);
            Check(EqualRect(&before, &after), "text repaint does not move the child into screen coordinates");
            SendMessageW(edit, EM_SETSEL, 0, 4);
            SendMessageW(edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"debug"));
            wchar_t text[64]{};
            GetWindowTextW(edit, text, ARRAYSIZE(text));
            Check(std::wstring(text) == L"debug 中文", "native Unicode editing and selection remain functional");
            SendMessageW(edit, WM_UNDO, 0, 0);
            GetWindowTextW(edit, text, ARRAYSIZE(text));
            Check(std::wstring(text) == L"show 中文", "native undo remains functional");
            for (const auto mode : {pulse::ui::typography::TextRenderMode::Auto,
                    pulse::ui::typography::TextRenderMode::Sharp,
                    pulse::ui::typography::TextRenderMode::Smooth,
                    pulse::ui::typography::TextRenderMode::Auto}) {
                pulse::ui::typography::SetTextRenderMode(mode);
                const bool luma_ui = mode == pulse::ui::typography::TextRenderMode::Auto;
                Check(compositor.LumaTextAvailable() && compositor.LumaTextEnabled() == luma_ui &&
                    compositor.CustomEditEnabled(), "inputs retain DirectWrite presentation across all UI modes");
                DWORD flags = 0;
                const bool opaque = GetLayeredWindowAttributes(edit, nullptr, nullptr, &flags) && (flags & LWA_ALPHA);
                Check(opaque == redirected, "existing editor preserves its original presentation surface");
                const auto before_draws = compositor.GetLumaTextStats()->edit_directwrite_draws;
                const auto before_lt_glyphs = compositor.GetLumaTextStats()->freetype_glyphs +
                                              compositor.GetLumaTextStats()->cache_hits;
                Check(HasRenderedText(compositor, edit) &&
                    compositor.GetLumaTextStats()->edit_directwrite_draws > before_draws,
                    "every text mode draws actual DirectWrite input glyph pixels");
                const auto after_lt_glyphs = compositor.GetLumaTextStats()->freetype_glyphs +
                                             compositor.GetLumaTextStats()->cache_hits;
                Check(luma_ui ? (after_lt_glyphs > before_lt_glyphs) : (after_lt_glyphs == before_lt_glyphs),
                    "Auto text mode rasterizes input glyphs with LumaText; Sharp/Smooth use DirectWrite");
                Check(compositor.GetLumaTextStats()->edit_rendering_mode ==
                    (mode == pulse::ui::typography::TextRenderMode::Sharp ? DWRITE_RENDERING_MODE_GDI_CLASSIC
                                                                       : DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC),
                    "input uses the list's rendering parameters for the selected mode");
                IDWriteTextLayout* layout = nullptr;
                compositor.DwriteFactory()->CreateTextLayout(L"show 中文", 7, compositor.TextFormat(),
                    1.0e6f, 30 * scale, &layout);
                Check(layout != nullptr, "create independent DirectWrite selection reference");
                if (layout) {
                    float x = 0, y = 0;
                    DWRITE_HIT_TEST_METRICS hit{};
                    layout->HitTestTextPosition(3, FALSE, &x, &y, &hit);
                    const int hit_x = static_cast<int>(x + hit.width * 0.25f + 2.0f);
                    SendMessageW(edit, EM_SETSEL, 0, 0);
                    const auto before_hits = compositor.GetLumaTextStats()->edit_directwrite_hits;
                    SetCapture(edit);
                    SendMessageW(edit, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(hit_x, 4));
                    SendMessageW(edit, WM_LBUTTONUP, 0, MAKELPARAM(hit_x, 4));
                    DWORD lo = 0, hi = 0;
                    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&lo), reinterpret_cast<LPARAM>(&hi));
                    Check(lo == 0 && hi == 3 && compositor.GetLumaTextStats()->edit_directwrite_hits > before_hits,
                        "real editor drag selection matches DirectWrite cluster hit positions");
                    layout->Release();
                }
                SendMessageW(edit, EM_SETSEL, 0, 4);
                SendMessageW(edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"mode"));
                SendMessageW(edit, WM_UNDO, 0, 0);
                GetWindowTextW(edit, text, ARRAYSIZE(text));
                Check(std::wstring(text) == L"show 中文", "selection and undo survive backend migration");
                HWND fresh = pulse::ui::CreateChildEdit(parent, L"new 中文");
                SetWindowSubclass(fresh, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
                SetWindowPos(fresh, nullptr, 20, 80, 320, 30, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                pulse::ui::PresentChildEdit(compositor, compositor.TextFormat(), D2D1::ColorF(1, 1, 1),
                    D2D1::ColorF(0, 0, 0), fresh);
                flags = 0;
                const bool fresh_native = GetLayeredWindowAttributes(fresh, nullptr, nullptr, &flags) && (flags & LWA_ALPHA);
                Check(fresh_native && !GetPropW(fresh, L"Pulse.NativeEditFallback"),
                    "new editor keeps redirected DirectWrite presentation in every mode");
                force_present_failure = true;
                SendMessageW(fresh, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"fail 中文"));
                force_present_failure = false;
                Check(GetPropW(fresh, L"Pulse.NativeEditFallback") &&
                    !pulse::ui::PresentChildEdit(compositor, compositor.TextFormat(), D2D1::ColorF(1, 1, 1),
                        D2D1::ColorF(0, 0, 0), fresh), "each text mode retains sticky native fallback after presentation failure");
                SendMessageW(fresh, EM_SETSEL, 0, 4);
                SendMessageW(fresh, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"safe"));
                SendMessageW(fresh, WM_UNDO, 0, 0);
                GetWindowTextW(fresh, text, ARRAYSIZE(text));
                Check(std::wstring(text) == L"fail 中文", "each mode preserves native input and undo after presentation failure");
                DestroyWindow(fresh);
            }
            CheckSelectionSync(compositor, edit);
            RECT owner{};
            GetWindowRect(parent, &owner);
            SetWindowPos(parent, nullptr, owner.left + 70, owner.top + 40, 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            GetWindowRect(edit, &after);
            Check(after.left == before.left + 70 && after.top == before.top + 40,
                "moving parent moves child without manual repositioning");
            force_present_failure = true;
            SendMessageW(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"fallback"));
            force_present_failure = false;
            LRESULT handled = 0;
            Check(!pulse::ui::HandleChildEditMessage(compositor, compositor.TextFormat(),
                D2D1::ColorF(1, 1, 1), D2D1::ColorF(0, 0, 0), nullptr,
                edit, WM_PAINT, 0, 0, handled), "presentation failure restores native paint handling");
            SendMessageW(edit, EM_SETSEL, 0, -1);
            SendMessageW(edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"native 中文"));
            GetWindowTextW(edit, text, ARRAYSIZE(text));
            Check(std::wstring(text) == L"native 中文", "editing remains functional after presentation failure");
            pulse::ui::typography::SetTextRenderMode(pulse::ui::typography::TextRenderMode::Sharp);
            pulse::ui::typography::SetTextRenderMode(pulse::ui::typography::TextRenderMode::Auto);
            Check(!pulse::ui::PresentChildEdit(compositor, compositor.TextFormat(), D2D1::ColorF(1, 1, 1),
                D2D1::ColorF(0, 0, 0), edit), "backend changes preserve a presentation-failure fallback");
            ShowWindow(parent, SW_HIDE);
            Check(!IsWindowVisible(edit), "parent hide automatically hides the editor");
            DestroyWindow(edit);
            {
                pulse::ui::typography::SetTextRenderMode(pulse::ui::typography::TextRenderMode::Auto);
                compositor.HibernateHiddenSurface();
                ShowWindow(parent, SW_SHOWNOACTIVATE);
                compositor.EnsureAwake();
                HWND wake_edit = pulse::ui::CreateChildEdit(parent, L"测试用是");
                SetWindowSubclass(wake_edit, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
                SetWindowPos(wake_edit, nullptr, 20, 80, 320, 30, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                const auto before_wake_lt = compositor.GetLumaTextStats()->freetype_glyphs +
                                            compositor.GetLumaTextStats()->cache_hits;
                const bool presented = pulse::ui::PresentChildEdit(compositor, compositor.TextFormat(),
                    pulse::ui::ColorFromRef(pulse::ui::EditTextColor(false)),
                    pulse::ui::ColorFromRef(pulse::ui::EditBackColor(false)), wake_edit);
                const auto after_wake_lt = compositor.GetLumaTextStats()->freetype_glyphs +
                                           compositor.GetLumaTextStats()->cache_hits;
                Check(presented && !GetPropW(wake_edit, L"Pulse.NativeEditFallback") &&
                    after_wake_lt > before_wake_lt,
                    "waking from tray hibernation recreates LumaText edit renderer without native fallback");
                DestroyWindow(wake_edit);
                ShowWindow(parent, SW_HIDE);
            }
        }
        {
            HWND plain = pulse::ui::CreatePulsePaintedChildEdit(parent, L"filter 中文", 0, true);
            Check(plain && !(GetWindowLongPtrW(plain, GWL_EXSTYLE) & WS_EX_LAYERED),
                "filter input has no independent layered surface");
            if (plain) {
                SetWindowSubclass(plain, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
                SetWindowPos(plain, nullptr, 20, 30, 320, 30, SWP_NOZORDER | SWP_NOACTIVATE);
                SendMessageW(plain, EM_SETSEL, 2, 5);
                compositor.Dc()->BeginDraw();
                const bool drawn = pulse::ui::DrawPulsePaintedChildEdit(compositor, nullptr,
                    D2D1::ColorF(1, 1, 1), D2D1::ColorF(0, 0, 0), plain, D2D1::RectF(20, 30, 340, 60));
                const HRESULT hr = compositor.Dc()->EndDraw();
                Check(drawn && SUCCEEDED(hr), "filter raster fallback draws into parent frame");
                DWORD from = 0, to = 0;
                SendMessageW(plain, EM_GETSEL, reinterpret_cast<WPARAM>(&from), reinterpret_cast<LPARAM>(&to));
                Check(from == 2 && to == 5 && GetWindowTextLengthW(plain) == 9,
                    "parent raster fallback preserves native text and selection");
                DestroyWindow(plain);
            }
        }
        for (const bool fail : {false, true}) {
            // A dialog field's first bitmap right after it is shown (#41): a
            // failed present must leave a visible, clickable native editor.
            HWND fresh = pulse::ui::CreateChildEdit(parent, L"typed 中文");
            if (!fresh) continue;
            SetWindowSubclass(fresh, EditProc, 1, reinterpret_cast<DWORD_PTR>(&compositor));
            SetWindowPos(fresh, nullptr, 20, 30, 320, 30, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            ShowWindow(parent, SW_SHOWNOACTIVATE);
            const bool shown = pulse::ui::PresentChildEdit(compositor, fail ? nullptr : compositor.TextFormat(),
                D2D1::ColorF(1, 1, 1), D2D1::ColorF(0, 0, 0), fresh);
            BYTE alpha = 0;
            DWORD flags = 0;
            const bool opaque_native = GetLayeredWindowAttributes(fresh, nullptr, &alpha, &flags) &&
                (flags & LWA_ALPHA) && alpha == 255;
            LRESULT handled = 0;
            const bool native_paint = !pulse::ui::HandleChildEditMessage(compositor, compositor.TextFormat(),
                D2D1::ColorF(1, 1, 1), D2D1::ColorF(0, 0, 0), nullptr, fresh, WM_PAINT, 0, 0, handled);
            if (fail) {
                Check(!shown && opaque_native, "failed initial present leaves an opaque native editor");
                Check(native_paint, "failed initial present hands painting to the native editor");
                Check(!pulse::ui::PresentChildEdit(compositor, compositor.TextFormat(),
                    D2D1::ColorF(1, 1, 1), D2D1::ColorF(0, 0, 0), fresh),
                    "later presents keep the native fallback instead of painting over it");
            } else {
                Check(shown && opaque_native && !native_paint, "initial present draws custom text on the redirected surface");
            }
            ShowWindow(parent, SW_HIDE);
            DestroyWindow(fresh);
        }
        HWND edit = pulse::ui::CreateChildEdit(parent);
        DestroyWindow(parent);
        Check(!IsWindow(edit), "destroying parent automatically destroys its editor");
    }
    CheckClipChildrenParentPainted();
    Check(GetForegroundWindow() == foreground, "tests preserve the user's foreground window");
    CoUninitialize();
    return failures ? 1 : 0;
}
