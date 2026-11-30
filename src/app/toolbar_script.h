#pragma once

#include "../common/command_line.h"
#include "../common/path_utils.h"
#include <cwchar>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pulse::app
{

enum class ToolbarScriptKind { Unsupported, PowerShell, Batch };

struct ToolbarScript
{
    std::wstring m_path;
    std::wstring m_name;
    std::wstring m_arguments;

    bool operator==(const ToolbarScript&) const = default;
};

inline ToolbarScriptKind toolbar_script_kind(const std::wstring& path)
{
    const size_t dot = path.find_last_of(L'.');
    if(dot == std::wstring::npos) return ToolbarScriptKind::Unsupported;

    const wchar_t* extension = path.c_str() + dot;
    if(_wcsicmp(extension, L".ps1") == 0) return ToolbarScriptKind::PowerShell;
    if(_wcsicmp(extension, L".bat") == 0 || _wcsicmp(extension, L".cmd") == 0)
        return ToolbarScriptKind::Batch;
    return ToolbarScriptKind::Unsupported;
}

inline const ToolbarScript* find_toolbar_script(const std::vector<ToolbarScript>& scripts,
                                                const std::wstring& path)
{
    for(const auto& script : scripts)
    {
        if(_wcsicmp(script.m_path.c_str(), path.c_str()) == 0) return &script;
    }
    return nullptr;
}

struct ToolbarAppSlot
{
    size_t m_app_index;
    bool m_script_group = false;
};

inline std::vector<ToolbarAppSlot> toolbar_app_slots(std::span<const std::wstring> apps,
                                                    const std::vector<ToolbarScript>& scripts)
{
    std::vector<ToolbarAppSlot> slots;
    slots.reserve(apps.size());
    size_t first_script_slot = static_cast<size_t>(-1);
    for(size_t i = 0; i < apps.size(); ++i)
    {
        if(find_toolbar_script(scripts, apps[i]))
        {
            if(first_script_slot < slots.size())
            {
                slots[first_script_slot].m_script_group = true;
                continue;
            }
            first_script_slot = slots.size();
        }
        slots.push_back({i});
    }
    return slots;
}

struct ToolbarScriptLaunch
{
    std::wstring m_program;
    std::wstring m_arguments;
};

inline ToolbarScriptLaunch toolbar_script_launch(const ToolbarScript& script)
{
    switch(toolbar_script_kind(script.m_path))
    {
    case ToolbarScriptKind::PowerShell:
    {
        wchar_t system[MAX_PATH]{};
        const UINT length = GetSystemDirectoryW(system, MAX_PATH);
        if(length == 0 || length >= MAX_PATH) return {};

        std::wstring program = std::wstring(system, length) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring arguments = L"-NoProfile -File " + QuoteWindowsArgument(path::StripExtendedPathPrefix(script.m_path));
        if(!script.m_arguments.empty()) arguments += L" " + script.m_arguments;
        return {std::move(program), std::move(arguments)};
    }
    case ToolbarScriptKind::Batch:
        return {script.m_path, script.m_arguments};
    default:
        return {};
    }
}

} // namespace pulse::app
