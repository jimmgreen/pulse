// connect_server_dialog.cpp - see connect_server_dialog.h. Same window
// pattern as batch_rename_dialog: composed popup, one hosted EDIT, own loop.
#include "edit_host.h"
#include "dialog_edit_surface.h"
#include "../common/windows_compat.h"
#include "connect_server_dialog.h"
#include "GlassTokens.h"
#include "glass_painter.h"
#include "typography.h"
#include "ui_compositor.h"
#include "window_helpers.h"
#include "surface_capture.h"
#include "../common/localization.h"

#include <commctrl.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <string>

namespace pulse::ui {
namespace {

constexpr wchar_t kClass[] = L"PulseConnectServerWindow";
constexpr float kDlgW = 520.0f;
constexpr float kTitleH = kDialogTitleBarHeight;
constexpr float kConnectH = 400.0f;  // 盘符行与按钮行留足间距，底边距与左右一致
constexpr float kRenameH = 216.0f;
constexpr int kMaxSuggestions = 4;
constexpr int kMaxLetters = 5;

// Hit ids.
constexpr int kHitConfirm = 1, kHitCancel = 2, kHitClose = 3, kHitPin = 4, kHitMap = 5, kHitField = 10;
constexpr int kHitSuggestion = 20, kHitLetter = 30;

D2D1_RECT_F Rect(float scale, float x, float y, float width, float height) {
    return pulse::ui::DipRect(scale, x, y, width, height);
}

class ConnectServerWindow {
public:
    ConnectServerDialogResult Show(HWND owner, const ConnectServerDialogSpec& spec, bool dark, D2D1_COLOR_F accent) {
        owner_ = owner;
        spec_ = spec;
        dark_ = dark;
        accent_ = accent;
        pin_ = spec.pin;
        if (spec_.free_letters.size() > static_cast<size_t>(kMaxLetters)) spec_.free_letters.resize(kMaxLetters);
        letter_ = spec_.free_letters.empty() ? 0 : spec_.free_letters.front();
        height_ = spec_.rename ? kRenameH : kConnectH;
        scale_ = static_cast<float>(pulse::compat::WindowDpi(owner ? owner : GetDesktopWindow())) / 96.0f;
        result_ = {};

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = WndProc;
        wc.lpszClassName = kClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        if (!GetClassInfoExW(wc.hInstance, kClass, &wc)) RegisterClassExW(&wc);

        const int width = static_cast<int>(kDlgW * scale_);
        const int height = static_cast<int>(height_ * scale_);
        // Born on the owner's monitor: CW_USEDEFAULT lands on the primary one and
        // the move to a screen of another scale rescaled the size (WM_DPICHANGED).
        const POINT origin = pulse::ui::OwnedWindowOrigin(owner, width, height);
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kClass, spec_.title.c_str(),
            WS_POPUP | WS_THICKFRAME | WS_SYSMENU,
            origin.x, origin.y, width, height, owner, nullptr, wc.hInstance, this);
        if (!hwnd_) return result_;
        pulse::ui::CenterOwnedWindow(hwnd_, owner_, width, height);
        if (owner_) EnableWindow(owner_, FALSE);
        LayoutEdit();
        Render();
        ShowWindow(hwnd_, SW_SHOW);
        LayoutEdit();
        SetForegroundWindow(hwnd_);
        if (edit_) {
            SetFocus(edit_);
            const int n = GetWindowTextLengthW(edit_);
            if (spec_.rename) SendMessageW(edit_, EM_SETSEL, 0, n);
            else SendMessageW(edit_, EM_SETSEL, n, n);
        }

        MSG message{};
        while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
            const bool edit_msg = message.hwnd == edit_ && edit_;
            if (!edit_msg && IsDialogMessageW(hwnd_, &message)) continue;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        done_ = true;
        if (IsWindow(hwnd_)) HideComposedDialog(hwnd_, owner_);
        DestroyEdit();
        if (IsWindow(hwnd_)) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        if (owner_) EnableWindow(owner_, TRUE);
        return result_;
    }

    // 离屏验证（--connectservershot）：隐藏窗口里按真实控件画一帧存 PNG，
    // 不显示、不抢焦点、不碰网络；首条建议选中、第二条悬停，映射盘符打开。
    bool Capture(const std::wstring& path, const ConnectServerDialogSpec& spec, bool dark, D2D1_COLOR_F accent) {
        spec_ = spec;
        dark_ = dark;
        accent_ = accent;
        pin_ = spec.pin;
        map_ = true;
        if (spec_.free_letters.size() > static_cast<size_t>(kMaxLetters)) spec_.free_letters.resize(kMaxLetters);
        letter_ = spec_.free_letters.empty() ? 0 : spec_.free_letters.front();
        height_ = spec_.rename ? kRenameH : kConnectH;
        scale_ = static_cast<float>(pulse::compat::WindowDpi(GetDesktopWindow())) / 96.0f;
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = WndProc;
        wc.lpszClassName = kClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!GetClassInfoExW(wc.hInstance, kClass, &wc)) RegisterClassExW(&wc);
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW, kClass, spec_.title.c_str(), WS_POPUP,
            -32000, -32000, static_cast<int>(kDlgW * scale_), static_cast<int>(height_ * scale_),
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_) return false;
        LayoutEdit();
        selected_ = suggestions_.empty() ? -1 : 0;
        hover_ = suggestions_.size() > 1 ? kHitSuggestion + 1 : 0;
        const bool saved = CaptureDialogSurface(path, [this] { Render(); });
        done_ = true;
        DestroyEdit();
        if (IsWindow(hwnd_)) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        return saved;
    }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<ConnectServerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<ConnectServerWindow*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
    }

    D2D1_RECT_F CloseRect() const { return Rect(scale_, kDlgW - kCaptionBeadEdge - kCaptionBeadWidth, 0, kCaptionBeadWidth, kTitleH); }
    D2D1_RECT_F LabelRect() const { return Rect(scale_, 20, 54, 480, 20); }
    D2D1_RECT_F Field() const { return Rect(scale_, 20, 76, 480, 34); }
    D2D1_RECT_F PreviewRect() const { return Rect(scale_, 20, 114, 480, 22); }
    D2D1_RECT_F NoteRect() const { return Rect(scale_, 20, 116, 480, 44); }
    D2D1_RECT_F SuggestRow(int i) const { return Rect(scale_, 20, 142 + 28.0f * static_cast<float>(i), 480, 28); }
    D2D1_RECT_F PinRect() const { return Rect(scale_, 20, 268, 320, 24); }
    D2D1_RECT_F MapRect() const { return Rect(scale_, 20, 300, 200, 24); }
    D2D1_RECT_F LetterRect(int i) const { return Rect(scale_, 230 + 50.0f * static_cast<float>(i), 299, 44, 26); }
    D2D1_RECT_F CancelRect() const { return Rect(scale_, kDlgW - 196, height_ - 52, 80, 32); }
    D2D1_RECT_F ConfirmRect() const { return Rect(scale_, kDlgW - 108, height_ - 52, 88, 32); }

    bool PinEnabled() const { return preview_.can_pin; }
    bool MapEnabled() const { return preview_.can_map && !spec_.free_letters.empty(); }
    bool CanConfirm() const { return spec_.rename || preview_.ok; }
    // A spec without a label still gets one: the primary capsule never renders blank.
    std::wstring ConfirmText() const {
        if (!spec_.confirm_text.empty()) return spec_.confirm_text;
        return l10n::Get(spec_.rename ? l10n::StringId::Rename : l10n::StringId::ConnectButton);
    }
    D2D1_COLOR_F EditForeground() const { return ColorFromRef(EditTextColor(dark_)); }
    D2D1_COLOR_F EditBackground() const { return ColorFromRef(EditBackColor(dark_)); }

    void CreateEdit() {
        edit_ = CreateChildEdit(hwnd_, spec_.initial_text.c_str(), 0);
        if (!edit_) return;
        SetWindowTheme(edit_, L"", L"");
        if (font_) SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
        SetWindowSubclass(edit_, EditProc, 1, reinterpret_cast<DWORD_PTR>(this));
    }

    void LayoutEdit() {
        if (done_ || !edit_ || !hwnd_) return;
        const D2D1_RECT_F cell = Field();
        POINT pt{ static_cast<int>(std::lround(cell.left + 10.0f * scale_)), static_cast<int>(std::lround(cell.top)) };
        const int w = std::max(40, static_cast<int>(std::lround(cell.right - cell.left - 20.0f * scale_)));
        const int cell_h = std::max(18, static_cast<int>(std::lround(cell.bottom - cell.top)));
        const int line_h = EditLineHeight(edit_, font_, cell_h);
        pt.y += std::max(0, (cell_h - line_h) / 2);
        RECT previous{};
        GetWindowRect(edit_, &previous);
        MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&previous), 2);
        const bool surface_changed = !IsWindowVisible(edit_) || previous.left != pt.x || previous.top != pt.y ||
            previous.right - previous.left != w || previous.bottom - previous.top != line_h;
        SetWindowPos(edit_, HWND_TOP, pt.x, pt.y, w, line_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (surface_changed)
            PresentChildEdit(compositor_, compositor_.TextFormat(), EditForeground(), EditBackground(), edit_);
    }

    void DestroyEdit() {
        if (edit_) { DestroyWindow(edit_); edit_ = nullptr; }
    }

    std::wstring EditText() const {
        if (!edit_) return {};
        const int n = GetWindowTextLengthW(edit_);
        std::wstring text(static_cast<size_t>(n), L'\0');
        if (n > 0) GetWindowTextW(edit_, text.data(), n + 1);
        return text;
    }

    void Sync() {
        const std::wstring text = EditText();
        preview_ = spec_.preview && !spec_.rename ? spec_.preview(text) : ConnectServerPreview{};
        suggestions_.clear();
        if (spec_.suggestions && !spec_.rename) suggestions_ = spec_.suggestions(text);
        if (suggestions_.size() > static_cast<size_t>(kMaxSuggestions)) suggestions_.resize(kMaxSuggestions);
        selected_ = -1;
    }

    void SetText(const std::wstring& text) {
        if (!edit_) return;
        SetWindowTextW(edit_, text.c_str());  // EN_CHANGE syncs
        const int n = static_cast<int>(text.size());
        SendMessageW(edit_, EM_SETSEL, n, n);
        SetFocus(edit_);
    }

    void MoveSelection(int delta) {
        const int count = static_cast<int>(suggestions_.size());
        if (count == 0) return;
        selected_ = selected_ < 0 ? (delta > 0 ? 0 : count - 1) : (selected_ + delta + count) % count;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void Complete(bool accepted) {
        if (accepted) {
            if (selected_ >= 0 && selected_ < static_cast<int>(suggestions_.size())) {
                const std::wstring path = suggestions_[static_cast<size_t>(selected_)].path;
                SetText(path);
                Sync();
            }
            if (!CanConfirm()) return;
            result_.accepted = true;
            result_.text = EditText();
            result_.pin = !spec_.rename && pin_ && PinEnabled();
            result_.map = !spec_.rename && map_ && MapEnabled() && letter_ != 0;
            result_.letter = result_.map ? letter_ : 0;
        }
        done_ = true;
        if (hwnd_) { HideComposedDialog(hwnd_, owner_); DestroyWindow(hwnd_); }
    }

    static LRESULT CALLBACK EditProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR ref) {
        auto* self = reinterpret_cast<ConnectServerWindow*>(ref);
        if (!self) return DefSubclassProc(hwnd, msg, wparam, lparam);
        switch (msg) {
        case WM_KEYDOWN:
            if (wparam == VK_ESCAPE) {
                if (self->selected_ >= 0) { self->selected_ = -1; InvalidateRect(self->hwnd_, nullptr, FALSE); }
                else self->Complete(false);
                return 0;
            }
            if (wparam == VK_RETURN) { self->Complete(true); return 0; }
            if (wparam == VK_DOWN) { self->MoveSelection(1); return 0; }
            if (wparam == VK_UP) { self->MoveSelection(-1); return 0; }
            if (wparam == VK_TAB) return 0;
            break;
        case WM_CHAR:
            if (wparam == VK_RETURN || wparam == VK_ESCAPE || wparam == VK_TAB) return 0;
            break;
        }
        const bool focus_ring = msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK;
        LRESULT result = 0;
        if (!HandleChildEditMessage(self->compositor_, self->compositor_.TextFormat(), self->EditForeground(),
                                    self->EditBackground(), EditBackBrush(self->edit_brush_), hwnd, msg, wparam,
                                    lparam, result)) {
            result = DefPresentedChildEditProc(self->compositor_, self->compositor_.TextFormat(), self->EditForeground(),
                                               self->EditBackground(), hwnd, msg, wparam, lparam);
        }
        if (focus_ring) InvalidateRect(self->hwnd_, nullptr, FALSE);
        return result;
    }

    int Hit(float x, float y) const {
        using pulse::ui::ContainsRect;
        if (ContainsRect(CloseRect(), x, y)) return kHitClose;
        if (ContainsRect(ConfirmRect(), x, y)) return kHitConfirm;
        if (ContainsRect(CancelRect(), x, y)) return kHitCancel;
        if (ContainsRect(Field(), x, y)) return kHitField;
        if (spec_.rename) return 0;
        for (int i = 0; i < static_cast<int>(suggestions_.size()); ++i)
            if (ContainsRect(SuggestRow(i), x, y)) return kHitSuggestion + i;
        if (ContainsRect(PinRect(), x, y)) return kHitPin;
        if (ContainsRect(MapRect(), x, y)) return kHitMap;
        for (int i = 0; i < static_cast<int>(spec_.free_letters.size()); ++i)
            if (ContainsRect(LetterRect(i), x, y)) return kHitLetter + i;
        return 0;
    }

    void Render() {
        if (compositor_.NeedsRecovery()) {
            if (!compositor_.Recover()) return;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
        }
        if (!compositor_.Dc()) return;
        Theme theme = MakeTheme(dark_, accent_);
        pulse::ui::BeginSurface(compositor_, painter_, theme, dark_, backdrop_enabled_, scale_);

        painter_.DrawText(spec_.title, Rect(scale_, 16, 0, 400, kTitleH), compositor_.SmallFormat(), theme.text);
        glass::ControlState close_state{};
        close_state.hovered = hover_ == kHitClose;
        close_state.pressed = pressed_ == kHitClose;
        painter_.DrawTitleBarButton(CloseRect(), glass::TitleBarButtonRole::Close, {}, close_state);
        // 玻璃下标题栏不画通栏直线（和文件对话框、标签管理一致）。
        if (!painter_.Glass().Active()) painter_.FillRoundedRect(Rect(scale_, 0, kTitleH, kDlgW, 1), 0, theme.stroke_divider);

        painter_.DrawText(spec_.label, LabelRect(), compositor_.SmallFormat(), theme.text_secondary);
        glass::ControlState field{};
        field.focused = GetFocus() == edit_;
        field.hovered = hover_ == kHitField;
        painter_.DrawTextFieldFrame(Field(), field, !dialog_glass::HasOpticalPixels(hwnd_));

        if (spec_.rename) {
            painter_.DrawText(spec_.note, NoteRect(), compositor_.SmallFormat(), theme.text_secondary);
        } else {
            if (!preview_.text.empty())
                painter_.DrawText(preview_.text, PreviewRect(), compositor_.SmallFormat(),
                                  preview_.ok ? theme.text_secondary : theme.danger);
            if (suggestions_.empty()) {
                painter_.DrawText(l10n::Get(l10n::StringId::ConnectServerHint), Rect(scale_, 28, 146, 464, 44),
                                  compositor_.SmallFormat(), theme.text_secondary);
            }
            for (int i = 0; i < static_cast<int>(suggestions_.size()); ++i) {
                const auto row = SuggestRow(i);
                const auto& item = suggestions_[static_cast<size_t>(i)];
                const glass::ControlState state{.hovered = hover_ == kHitSuggestion + i,
                    .pressed = pressed_ == kHitSuggestion + i, .selected = selected_ == i};
                // LG List：选中是静止的选中胶囊，悬停是同圆角的浅底。
                auto& glass = painter_.Glass();
                const bool lg_row = glass.Active() &&
                    ((state.selected && glass.Draw(GlassPart::File, row, state.hovered)) ||
                     (!state.selected && state.hovered && glass.Draw(GlassPart::Hover, row, state.pressed)));
                if ((state.selected || state.hovered) && !lg_row)
                    painter_.FillRoundedRect(row, 4.0f * scale_, state.selected ? theme.fill_input_hover : theme.fill_hover);
                painter_.DrawText(item.path, D2D1::RectF(row.left + 8 * scale_, row.top, row.right - 150 * scale_, row.bottom),
                                  compositor_.SmallFormat(), theme.text);
                painter_.DrawText(item.hint, D2D1::RectF(row.right - 150 * scale_, row.top, row.right - 8 * scale_, row.bottom),
                                  compositor_.SmallFormat(), theme.text_secondary, glass::HorizontalAlignment::Right);
            }

            const bool pin_enabled = PinEnabled();
            glass::ControlState pin{};
            pin.enabled = pin_enabled;
            pin.checked = pin_ && pin_enabled;
            pin.hovered = pin_enabled && hover_ == kHitPin;
            pin.pressed = pin_enabled && pressed_ == kHitPin;
            painter_.DrawCheckBox(PinRect(), l10n::Get(l10n::StringId::ConnectServerPinAfter), pin);

            const bool map_enabled = MapEnabled();
            glass::ControlState map{};
            map.enabled = map_enabled;
            map.checked = map_ && map_enabled;
            map.hovered = map_enabled && hover_ == kHitMap;
            map.pressed = map_enabled && pressed_ == kHitMap;
            painter_.DrawCheckBox(MapRect(), l10n::Get(l10n::StringId::ConnectServerMapDrive), map);
            if (spec_.free_letters.empty()) {
                painter_.DrawText(l10n::Get(l10n::StringId::ConnectServerNoFreeLetter), Rect(scale_, 230, 300, 270, 24),
                                  compositor_.SmallFormat(), theme.text_secondary);
            }
            for (int i = 0; i < static_cast<int>(spec_.free_letters.size()); ++i) {
                const wchar_t letter = spec_.free_letters[static_cast<size_t>(i)];
                glass::ControlState chip{};
                chip.enabled = map_enabled && map_;
                chip.checked = letter == letter_;
                chip.hovered = chip.enabled && hover_ == kHitLetter + i;
                chip.pressed = chip.enabled && pressed_ == kHitLetter + i;
                const std::wstring text{letter, L':'};
                painter_.DrawButton({ LetterRect(i), text, {},
                                      chip.checked && chip.enabled ? glass::ButtonKind::Primary : glass::ButtonKind::Standard,
                                      chip });
            }
        }

        glass::ControlState cancel{};
        cancel.hovered = hover_ == kHitCancel;
        cancel.pressed = pressed_ == kHitCancel;
        painter_.DrawButton({ CancelRect(), l10n::Get(l10n::StringId::Cancel), {}, glass::ButtonKind::Standard, cancel });  // LG 中性胶囊
        const std::wstring confirm_text = ConfirmText();  // outlives the wstring_view in ButtonSpec
        glass::ButtonSpec confirm{ConfirmRect(), confirm_text, {}, glass::ButtonKind::Primary,
            {CanConfirm(), hover_ == kHitConfirm, pressed_ == kHitConfirm}};
        confirm.text_format = compositor_.SmallFormat();
        painter_.DrawButton(confirm);

        // LiquidGlassUI 玻璃由 painter 画出时也要父窗口合成 EDIT，否则原生 EDIT 会盖一块实底矩形。
        dialog_field::DrawIfOptical(compositor_, edit_, compositor_.TextFormat(), theme.text,
                                    painter_.Glass().Active() || dialog_glass::HasOpticalPixels(hwnd_),
                                    !IsWindowVisible(hwnd_));
        pulse::ui::EndSurface(compositor_);
    }

    void Click(int hit) {
        if (hit == kHitConfirm) Complete(true);
        else if (hit == kHitCancel || hit == kHitClose) Complete(false);
        else if (hit == kHitPin && PinEnabled()) pin_ = !pin_;
        else if (hit == kHitMap && MapEnabled()) map_ = !map_;
        else if (hit >= kHitLetter && hit < kHitLetter + kMaxLetters && MapEnabled()) {
            map_ = true;
            letter_ = spec_.free_letters[static_cast<size_t>(hit - kHitLetter)];
        } else if (hit >= kHitSuggestion && hit < kHitSuggestion + kMaxSuggestions &&
                   hit - kHitSuggestion < static_cast<int>(suggestions_.size())) {
            SetText(suggestions_[static_cast<size_t>(hit - kHitSuggestion)].path);
        }
        if (edit_ && !done_ && hit != kHitConfirm) SetFocus(edit_);
    }

    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_CREATE:
            scale_ = static_cast<float>(pulse::compat::WindowDpi(hwnd_)) / 96.0f;
            backdrop_enabled_ = pulse::ui::ApplyBackdrop(hwnd_, dark_);
            if (!compositor_.Init(hwnd_)) return -1;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            font_ = typography::CreateEditFont(scale_);
            edit_brush_ = CreateSolidBrush(dark_ ? RGB(30, 30, 30) : RGB(255, 255, 255));
            CreateEdit();
            Sync();
            return 0;
        case WM_NCCALCSIZE:
            return 0;
        case WM_NCHITTEST: {
            const LRESULT hit = pulse::ui::BorderlessHitTest(hwnd_, lparam, kTitleH * scale_, CloseRect());
            return hit >= HTLEFT && hit <= HTBOTTOMRIGHT ? HTCLIENT : hit;
        }
        case WM_SIZE:
            if (compositor_.Dc()) compositor_.Resize(LOWORD(lparam), HIWORD(lparam));
            LayoutEdit();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_MOVE:
            compositor_.UpdateTextRenderingParams(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
            LayoutEdit();
            return 0;
        case WM_CTLCOLOREDIT: {
            const HDC hdc = reinterpret_cast<HDC>(wparam);
            if (HBRUSH brush = dialog_field::Matte(reinterpret_cast<HWND>(lparam), hdc)) return reinterpret_cast<LRESULT>(brush);
            SetTextColor(hdc, EditTextColor(dark_));
            SetBkColor(hdc, EditBackColor(dark_));
            return reinterpret_cast<LRESULT>(EditBackBrush(edit_brush_));
        }
        case WM_COMMAND:
            if (HIWORD(wparam) == EN_CHANGE) {
                Sync();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE: {
            const int next = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            if (next != hover_) { hover_ = next; InvalidateRect(hwnd_, nullptr, FALSE); }
            TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            hover_ = 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            const int hit = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            if (hit == kHitField) {
                if (edit_) SetFocus(edit_);
                pressed_ = 0;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            pressed_ = hit;
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            const int hit = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            const int pressed = pressed_;
            pressed_ = 0;
            ReleaseCapture();
            if (hit == pressed && hit != 0) Click(hit);
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
            if (wparam == VK_ESCAPE) { Complete(false); return 0; }
            if (wparam == VK_RETURN) { Complete(true); return 0; }
            break;
        case WM_CLOSE:
            Complete(false);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd_, &paint);
            Render();
            EndPaint(hwnd_, &paint);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            DestroyEdit();
            if (font_) { DeleteObject(font_); font_ = nullptr; }
            if (edit_brush_) { DeleteObject(edit_brush_); edit_brush_ = nullptr; }
            compositor_.Shutdown();
            hwnd_ = nullptr;
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    HWND edit_ = nullptr;
    HFONT font_ = nullptr;
    HBRUSH edit_brush_ = nullptr;
    Compositor compositor_;
    glass::Painter painter_;
    ConnectServerDialogSpec spec_;
    ConnectServerPreview preview_;
    std::vector<ConnectServerSuggestion> suggestions_;
    ConnectServerDialogResult result_;
    bool dark_ = false;
    bool backdrop_enabled_ = false;
    bool done_ = false;
    bool pin_ = true;
    bool map_ = false;
    wchar_t letter_ = 0;
    float scale_ = 1.0f;
    float height_ = kConnectH;
    D2D1_COLOR_F accent_ = HexColor(0x0078D4);
    int hover_ = 0;
    int pressed_ = 0;
    int selected_ = -1;
};

} // namespace

bool SaveConnectServerSnapshot(const wchar_t* png_path, bool dark, D2D1_COLOR_F accent) {
    if (!png_path) return false;
    // 示例数据（地址只是演示，不解析、不连接）。
    ConnectServerDialogSpec spec;
    spec.title = l10n::Get(l10n::StringId::ConnectServer);
    spec.label = l10n::Get(l10n::StringId::ConnectServerAddressLabel);
    spec.confirm_text = l10n::Get(l10n::StringId::ConnectButton);
    spec.initial_text = L"\\\\nas\\photos";
    spec.free_letters = {L'Z', L'Y', L'X', L'W'};
    spec.preview = [](const std::wstring& text) {
        ConnectServerPreview preview;
        preview.ok = preview.can_pin = preview.can_map = true;
        preview.text = text;
        return preview;
    };
    spec.suggestions = [](const std::wstring&) {
        return std::vector<ConnectServerSuggestion>{
            {L"\\\\nas\\photos", L"nas"}, {L"\\\\nas\\backup", L"nas"},
            {L"\\\\192.168.1.20\\share", L"192.168.1.20"}};
    };
    ConnectServerWindow window;
    return window.Capture(png_path, spec, dark, accent);
}

ConnectServerDialogResult ShowConnectServerDialog(HWND owner, const ConnectServerDialogSpec& spec,
                                                  bool dark, D2D1_COLOR_F accent) {
    ConnectServerWindow window;
    return window.Show(owner, spec, dark, accent);
}

} // namespace pulse::ui