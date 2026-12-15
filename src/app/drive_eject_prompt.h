#pragma once
#include "drive_verbs.h"
#include "../common/localization.h"
#include "../ui/confirm_dialog.h"
#include <algorithm>

namespace pulse::app {

inline std::wstring EjectOwnerLabel(const ops::LockOwner& owner) {
    if (!owner.pid) return owner.image_name;
    if (owner.image_name.size() > 26) return L"PID " + std::to_wstring(owner.pid) + L" · " + owner.image_name;
    return owner.image_name + L" (PID " + std::to_wstring(owner.pid) + L")";
}

inline void DescribeEjectBlock(ui::ConfirmDialogSpec& spec, const DriveVerbResult& result) {
    using I = l10n::StringId;
    using B = app::EjectBlock;
    auto message = I::TheDeviceIsInUseCloseAnyProgramsOrWindowsThatMightBeUsingFil;
    switch (result.block) {
    case B::App: message = I::EjectBlockedApp; break;
    case B::Explorer: message = I::EjectBlockedExplorer; break;
    case B::Service: message = I::EjectBlockedService; break;
    case B::Handles: message = I::EjectBlockedHandles; break;
    case B::Pending: message = I::EjectBlockedPending; break;
    case B::Driver: message = I::EjectBlockedDriver; break;
    case B::Device: message = I::EjectBlockedDevice; break;
    case B::Unknown: message = I::EjectBlockedUnknown; break;
    case B::PulseReads: message = I::EjectBlockedPulseReads; break;
    case B::PulseIndex: message = I::EjectBlockedPulseIndex; break;
    case B::None: break;
    }
    spec.message = l10n::Get(message);
    if (result.block == B::PulseIndex && result.error != ERROR_DEVICE_IN_USE) {
        wchar_t code[64]{};
        swprintf_s(code, l10n::Get(I::ErrorCodeFormat).c_str(), result.error);
        spec.note = code;
    }
    if (result.owners.empty()) {
        if (!result.veto_name.empty()) spec.note = l10n::Get(I::InUseBy) + result.veto_name;
        return;
    }
    if (result.owners.size() > 1) spec.message = l10n::Get(I::EjectOwners);
    spec.item_glyph = L"\xECAA";
    for (const auto& owner : result.owners) {
        spec.items.push_back(EjectOwnerLabel(owner));
        spec.item_glyphs.push_back(!_wcsicmp(owner.image_name.c_str(), L"explorer.exe") ? L"\xE8B7" : L"\xECAA");
    }
    const bool can_end = std::any_of(result.owners.begin(), result.owners.end(),
        [](const auto& owner) { return owner.closable; });
    if (can_end) spec.secondary_text = l10n::Get(I::EjectEndProcess);
    else {
        spec.note = l10n::Get(I::EjectEndUnavailable);
        if (spec.items.size() > 5) spec.secondary_text = l10n::Get(I::EjectShowOwners);
    }
    if (result.end_error) {
        wchar_t code[64]{};
        swprintf_s(code, l10n::Get(I::ErrorCodeFormat).c_str(), result.end_error);
        spec.note = l10n::Get(I::CouldNotEndProcess) + result.veto_name + L" · " + code;
    }
}

inline ui::ConfirmDialogSpec ConfirmEndEjectOwner(const ops::LockOwner& owner) {
    using I = l10n::StringId;
    ui::ConfirmDialogSpec spec;
    spec.title = l10n::Get(I::EjectEndQuestion);
    spec.message = l10n::Get(_wcsicmp(owner.image_name.c_str(), L"explorer.exe") == 0
        ? I::EjectEndExplorer : I::EjectEndWarning);
    spec.item_glyph = !_wcsicmp(owner.image_name.c_str(), L"explorer.exe") ? L"\xE8B7" : L"\xECAA";
    spec.items.push_back(EjectOwnerLabel(owner));
    spec.confirm_text = l10n::Get(I::LockedItemEndRetry);
    spec.cancel_text = l10n::Get(I::Cancel);
    spec.default_choice = ui::ConfirmChoice::Cancel;
    spec.danger = true;
    spec.tone = ui::ConfirmTone::Danger;
    return spec;
}

} // namespace pulse::app
