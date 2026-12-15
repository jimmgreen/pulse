#include <windows.h>
#include <cstdio>
static HMONITOR active = reinterpret_cast<HMONITOR>(1);
static ULONGLONG millis = 100;
static unsigned queries = 0;
static DWORD second_rate = 144;
static HMONITOR FakeMonitor(HWND,DWORD) { return active; }
static BOOL FakeInfo(HMONITOR, MONITORINFOEXW*) { return TRUE; }
static BOOL FakeSettings(LPCWSTR, DWORD, DEVMODEW* out) {
    ++queries;out->dmDisplayFrequency=active==reinterpret_cast<HMONITOR>(1)?60:second_rate;return TRUE;
}
#define GetTickCount64() (millis)
#define MonitorFromWindow FakeMonitor
#define GetMonitorInfoW FakeInfo
#define EnumDisplaySettingsW FakeSettings
#include "../ui/glass_display_rate.h"
int main() {
    bool correct=true;
    for(int i=0;i<500;++i) {
        active=reinterpret_cast<HMONITOR>(static_cast<INT_PTR>(1+i%2));
        correct &= pulse::ui::GlassDisplayRate(nullptr,-1)==(i%2?144u:60u);
    }
    std::printf("alternating=500 correct=%d mode_queries=%u expected=2\n",correct,queries);
    if(!correct || queries!=2)return 1;
    for (int fixed : {0,30,60}) if (pulse::ui::GlassDisplayRate(nullptr,fixed)!=static_cast<unsigned>(fixed)) return 2;
    if(queries!=2)return 3;
    second_rate=360; millis+=1001;
    for(int i=0;i<2;++i) { active=reinterpret_cast<HMONITOR>(static_cast<INT_PTR>(1+i));pulse::ui::GlassDisplayRate(nullptr,-1); }
    std::printf("expired_mode_queries=%u expected=4\n",queries);
    if(queries!=4 || pulse::ui::GlassDisplayRate(nullptr,-1)!=360)return 4;
    second_rate=1; millis+=1001;
    if(pulse::ui::GlassDisplayRate(nullptr,-1)!=60)return 5;
    puts("PASS fixed choices, per-monitor cache, mode switch to 360Hz, unknown mode fallback");
    return 0;
}
