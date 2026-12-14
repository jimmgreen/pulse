#pragma once
#include "drive_eject_owners.h"
#include <cfgmgr32.h>
#include <winevt.h>
#include <memory>
#pragma comment(lib, "wevtapi.lib")

namespace pulse::app::eject_detail {

inline ULONGLONG Clock() {
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

inline void SetProgram(DriveVerbResult& result, const wchar_t* path, DWORD pid) {
    const auto* leaf = wcsrchr(path, L'\\');
    result.veto_name = leaf ? leaf + 1 : path;
    result.block = _wcsicmp(result.veto_name.c_str(), L"explorer.exe") == 0 ? EjectBlock::Explorer : EjectBlock::App;
    if (pid && !result.veto_name.empty()) result.veto_name += L" (PID " + std::to_wstring(pid) + L")";
}

// An open-handle veto identifies a volume, not an application. Kernel-PnP 225
// can supply the missing program. Never attribute a prior attempt or another disk.
inline bool ReadBlocker(const wchar_t* device, ULONGLONG since, ULONGLONG until, DriveVerbResult& result) {
    if (!device || !*device || until < since) return false;
    using Event = std::unique_ptr<void, decltype(&EvtClose)>;
    const auto now = Clock();
    if (now < since) return false;
    const auto query = L"*[System[Provider[@Name='Microsoft-Windows-Kernel-PnP'] and EventID=225 and "
        L"TimeCreated[timediff(@SystemTime) <= " + std::to_wstring((now - since) / 10000 + 1000) + L"]]]";
    Event events(EvtQuery(nullptr, L"System", query.c_str(), EvtQueryChannelPath | EvtQueryReverseDirection), EvtClose);
    if (!events) return false;
    const wchar_t* fields[] = {
        L"Event/System/TimeCreated/@SystemTime",
        L"Event/EventData/Data[@Name='DeviceInstance']",
        L"Event/EventData/Data[@Name='ProcessName']",
        L"Event/EventData/Data[@Name='ProcessId']"
    };
    Event context(EvtCreateRenderContext(ARRAYSIZE(fields), fields, EvtRenderContextValues), EvtClose);
    if (!context) return false;
    for (unsigned i = 0; i < 32; ++i) {
        EVT_HANDLE raw{};
        DWORD count{};
        if (!EvtNext(events.get(), 1, &raw, 100, 0, &count)) break;
        Event event(raw, EvtClose);
        EVT_VARIANT data[256]{};
        DWORD used{}, properties{};
        if (!EvtRender(context.get(), event.get(), EvtRenderEventValues, sizeof(data), data, &used, &properties) ||
            properties != ARRAYSIZE(fields) || data[0].Type != EvtVarTypeFileTime ||
            data[0].FileTimeVal < since || data[0].FileTimeVal > until ||
            data[1].Type != EvtVarTypeString || _wcsicmp(data[1].StringVal, device) != 0 ||
            data[2].Type != EvtVarTypeString || !*data[2].StringVal) continue;
        const DWORD pid = data[3].Type == EvtVarTypeUInt32 ? data[3].UInt32Val : 0;
        if (result.owners.empty()) SetProgram(result, data[2].StringVal, pid);
        ops::LockOwner owner;
        owner.pid = pid;
        const auto* leaf = wcsrchr(data[2].StringVal, L'\\');
        owner.image_name = leaf ? leaf + 1 : data[2].StringVal;
        if (owner.image_name.empty() || std::any_of(result.owners.begin(), result.owners.end(),
                [&](const auto& listed) { return listed.pid == pid && listed.image_name == owner.image_name; })) continue;
        owner.closable = MayEnd(owner, since);
        result.owners.push_back(std::move(owner));
    }
    return !result.owners.empty();
}

inline DWORD ExplainVeto(PNP_VETO_TYPE veto, const wchar_t* name, DriveVerbResult& result) {
    switch (veto) {
    case PNP_VetoInsufficientRights: return ERROR_ACCESS_DENIED;
    case PNP_VetoIllegalDeviceRequest:
    case PNP_VetoNonDisableable:
    case PNP_VetoLegacyDevice: return ERROR_NOT_SUPPORTED;
    case PNP_VetoInsufficientPower: return ERROR_INSUFFICIENT_POWER;
    case PNP_VetoAlreadyRemoved: return ERROR_DEVICE_NOT_CONNECTED;
    case PNP_VetoWindowsApp: SetProgram(result, name, 0); break;
    case PNP_VetoWindowsService:
        result.block = EjectBlock::Service;
        result.veto_name = name;
        break;
    case PNP_VetoDriver:
    case PNP_VetoLegacyDriver:
        result.block = EjectBlock::Driver;
        result.veto_name = name;
        break;
    case PNP_VetoPendingClose: result.block = EjectBlock::Pending; break;
    case PNP_VetoOutstandingOpen: result.block = EjectBlock::Handles; break;
    case PNP_VetoDevice: result.block = EjectBlock::Device; break;
    default: result.block = EjectBlock::Unknown; break;
    }
    return ERROR_DEVICE_IN_USE;
}
} // namespace pulse::app::eject_detail
