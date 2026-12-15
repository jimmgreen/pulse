#pragma once
#include "dialog_auto_registration.h"
#include "dialog_bundle.h"

namespace pulse::dialog_auto {
bool IsLegacyDeliveryName(std::wstring_view name) noexcept;
// local_app_data is the Known Folder, never taken from the journal. This lease
// authenticates the bundle, not any sibling files or the parent delivery root.
bool TryLeaseLegacyDelivery(const std::wstring& local_app_data, Architecture architecture,
    const std::wstring& dll_path, dialog_bundle::BundleLease& lease, DWORD* error = nullptr);
bool InLegacyDeliveryTree(const std::wstring& local_app_data, const std::wstring& dll_path);
bool InNamedLegacyDelivery(const std::wstring& local_app_data, const std::wstring& dll_path);
}
