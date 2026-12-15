#pragma once

#include "os_version.h"
#include <memory>
#include <new>
#include <span>

namespace pulse::process {

// A parent can die inside CreateProcess, before it gets a chance to assign a
// suspended child to the job. Bind at creation wherever the OS supports it.
inline bool CreateJobChild(HANDLE job, const wchar_t* exe, wchar_t* command, DWORD flags,
                           const wchar_t* directory, const STARTUPINFOW& startup,
                           std::span<HANDLE> inherited, PROCESS_INFORMATION& child) {
#ifdef PROC_THREAD_ATTRIBUTE_JOB_LIST
    constexpr DWORD_PTR job_list = PROC_THREAD_ATTRIBUTE_JOB_LIST;
#else
    // The Windows 8.1 target hides the SDK name ProcThreadAttributeJobList.
    constexpr DWORD_PTR job_list = ProcThreadAttributeValue(13, FALSE, TRUE, FALSE);
#endif
    static const bool bind_at_creation = os::TrueWindowsBuild() >= 10240;
    const DWORD count = (bind_at_creation ? 1u : 0u) + (inherited.empty() ? 0u : 1u);
    STARTUPINFOEXW si{};
    si.StartupInfo = startup;
    si.StartupInfo.cb = count ? sizeof(si) : sizeof(si.StartupInfo);
    std::unique_ptr<BYTE[]> storage;
    if (count) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
        if (!bytes) return false;
        storage.reset(new (std::nothrow) BYTE[bytes]);
        if (!storage) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return false;
        }
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
        if (!InitializeProcThreadAttributeList(si.lpAttributeList, count, 0, &bytes)) return false;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    if (!bind_at_creation) flags |= CREATE_SUSPENDED;
    const bool created =
        (!bind_at_creation || UpdateProcThreadAttribute(si.lpAttributeList, 0, job_list,
                                                        &job, sizeof(job), nullptr, nullptr)) &&
        (inherited.empty() || UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                       inherited.data(), inherited.size_bytes(), nullptr, nullptr)) &&
        CreateProcessW(exe, command, nullptr, nullptr, !inherited.empty(), flags, nullptr,
                       directory, &si.StartupInfo, &child);
    const DWORD error = GetLastError();
    if (si.lpAttributeList) DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!created) {
        SetLastError(error);
        return false;
    }
    if (!bind_at_creation &&
        (!AssignProcessToJobObject(job, child.hProcess) || ResumeThread(child.hThread) == DWORD(-1))) {
        const DWORD start_error = GetLastError();
        TerminateProcess(child.hProcess, start_error);
        WaitForSingleObject(child.hProcess, 1000);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        child = {};
        SetLastError(start_error);
        return false;
    }
    return true;
}

}  // namespace pulse::process
