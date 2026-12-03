#pragma once

#ifdef PULSE_WITH_PHONE_LINK

#include <d2d1.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::ui {

struct HitTestResult;

enum class PhoneLinkAction {
    None, Enable, StartAtSignIn, ChooseIdentity, ResetIdentity,
    OpenPairing, ClosePairing, AcceptPairing, RejectPairing, Disconnect, Revoke,
    ToggleClipboard, ReadClipboard, CopyClipboard, ShowMessages, ComposeMessage, SendMessage, CloseText,
    SelectTransfer, AcceptTransfer, RejectTransfer, CancelTransfer, RetryTransfer, RevealTransfer
};

struct PhoneLinkButtonView {
    PhoneLinkAction action = PhoneLinkAction::None;
    std::wstring label;
    bool enabled = true;
};

struct PhoneLinkRowView {
    enum class Kind { Card, Switch, Transfer, Qr, Text };

    Kind kind = Kind::Card;
    std::wstring title, detail;
    std::vector<PhoneLinkButtonView> buttons;
    PhoneLinkAction toggle = PhoneLinkAction::None;
    int transfer = -1;
    bool enabled = true;
    bool checked = false;
};

struct PhoneLinkSectionView {
    std::wstring title;
    std::vector<PhoneLinkRowView> rows;
};

struct PhoneLinkSettingsView {
    std::vector<PhoneLinkSectionView> sections;
    std::shared_ptr<const std::vector<std::string>> qr;
    std::string pending_pair;
};

struct PhoneLinkRowLayout {
    D2D1_RECT_F card{}, title{}, detail{}, control{};
    std::vector<D2D1_RECT_F> buttons;
};

struct PhoneLinkSectionLayout {
    D2D1_RECT_F heading{};
    std::vector<PhoneLinkRowLayout> rows;
};

struct PhoneLinkSettingsLayout {
    std::vector<PhoneLinkSectionLayout> sections;
    D2D1_RECT_F text{};
    float bottom = 0;
};

struct PhoneLinkSettingsMetrics {
    std::function<float(std::wstring_view, float)> caption_height;
    std::function<float(std::wstring_view)> button_width;
};

PhoneLinkSettingsLayout LayoutPhoneLinkSettings(const PhoneLinkSettingsView& view,
    float left, float right, float top, float scale, const PhoneLinkSettingsMetrics& metrics);
HitTestResult HitPhoneLinkSettings(const PhoneLinkSettingsView& view,
    const PhoneLinkSettingsLayout& layout, float x, float y);

} // namespace pulse::ui

#endif
