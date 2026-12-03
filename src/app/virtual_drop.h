#pragma once

#include "../common/virtual_drop_item.h"

#include <shlobj.h>
#include <string>
#include <vector>

namespace pulse {

struct AppState;

inline constexpr UINT kVirtualDropDoneMessage = WM_APP + 155;

struct VirtualDropDonePayload {
    bool ok = false;
    std::wstring destination;
    std::vector<std::wstring> top_level;
};

DWORD ResolveVirtualFileDrop(AppState& s, const std::vector<std::wstring>& names, POINT pt, DWORD keys, DWORD allowed);
DWORD ExecuteVirtualFileDrop(AppState& s, const std::vector<std::wstring>& names,
                             std::vector<VirtualDropItem> items, IDataObject* data,
                             POINT pt, DWORD keys, DWORD allowed);
void CompleteVirtualFileDrop(AppState& s, bool ok, const std::wstring& destination,
                             const std::vector<std::wstring>& top_level);

DWORD ResolveBandizipFastDrop(AppState& s, POINT pt, DWORD keys, DWORD allowed);
std::wstring ExecuteBandizipFastDrop(AppState& s, POINT pt, DWORD keys, DWORD allowed);

// Side-effect-free physical writable folder resolver for 7-Zip / NanaZip direct
// SetTargetFolder extraction (no 259-char limit; empty => fall back to CF_HDROP).
std::wstring ResolveDirectDropFolder(AppState& s, POINT pt, DWORD keys, DWORD allowed);

} // namespace pulse
