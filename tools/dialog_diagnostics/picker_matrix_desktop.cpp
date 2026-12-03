// Test harness launcher. Every invocation creates its own non-input Win32 desktop;
// it never switches the input desktop. A job owns only the new process tree.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <cstdio>
#include <cwchar>
namespace {
std::wstring Quote(const wchar_t* s) {
    std::wstring out=L"\""; size_t bs=0;
    for (;*s;++s) {
        if (*s==L'\\') { ++bs; continue; }
        if (*s==L'\"') { out.append(bs*2+1,L'\\'); out+=L'\"'; }
        else { out.append(bs,L'\\'); out+=*s; }
        bs=0;
    }
    out.append(2*bs,L'\\');out+=L'\"';return out;
}
}
int wmain(int argc,wchar_t** argv) {
    if (argc<2 || std::wcslen(argv[1])<4 || argv[1][1]!=L':' || argv[1][2]!=L'\\') return 2;
    const std::wstring name=L"Pulse.Matrix."+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64());
    HANDLE job=CreateJobObjectW(nullptr,nullptr); if (!job)return 3;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};lim.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job,JobObjectExtendedLimitInformation,&lim,sizeof(lim))) { CloseHandle(job);return 3; }
    HDESK desk=CreateDesktopW(name.c_str(),nullptr,nullptr,0,GENERIC_ALL,nullptr);if(!desk){CloseHandle(job);return 3;}
    std::wstring cmd;for(int i=1;i<argc;++i){if(i>1)cmd+=L' ';cmd+=Quote(argv[i]);}
    STARTUPINFOW si{};si.cb=sizeof(si);si.lpDesktop=const_cast<wchar_t*>(name.c_str());PROCESS_INFORMATION pi{};DWORD rc=3;
    if (CreateProcessW(argv[1],cmd.data(),nullptr,nullptr,FALSE,CREATE_SUSPENDED|CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)) {
        if (AssignProcessToJobObject(job,pi.hProcess) && ResumeThread(pi.hThread)!=static_cast<DWORD>(-1)) {
            if(WaitForSingleObject(pi.hProcess,420000)==WAIT_OBJECT_0)GetExitCodeProcess(pi.hProcess,&rc);else rc=90;
        } else { TerminateProcess(pi.hProcess,3); }
        CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
    }
    CloseHandle(job);CloseDesktop(desk);return static_cast<int>(rc);
}
