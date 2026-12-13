#pragma once
#include "../ui/form_dialog.h"
#include "../ui/file_operation_dialog.h"

// Feed the real modal UI harmless fixture metadata; never invoke an OpsManager action.
static int RunRemainingDialogProbe(pulse::AppState& s, const std::filesystem::path& out) {
    using namespace pulse;
    std::ofstream log(out/L"more-dialogs.txt");
    s.appPrefs.persist=false;s.appPrefs.window_effect=L"liquid-glass";s.appPrefs.window_glass.rate=0;
    s.appPrefs.background_image=(out.parent_path()/L"dark.png").wstring();
    // Visual checks of the Acrylic / Mica dialog card: another material, frame
    // copies on (the frosted plate), and each dialog held on screen for a grab.
    static thread_local int hold_ticks=0;
    {wchar_t effect[32]{};if(GetEnvironmentVariableW(L"PULSE_TEST_DIALOG_EFFECT",effect,32))s.appPrefs.window_effect=effect;}
    hold_ticks=GetEnvironmentVariableW(L"PULSE_TEST_DIALOG_HOLD",nullptr,0)?40:0;
    // PULSE_TEST_DIALOG_DARK: the same dialogs in the dark theme.
    const bool dk=GetEnvironmentVariableW(L"PULSE_TEST_DIALOG_DARK",nullptr,0)>0;
    ui::Compositor::SetFrameCopyEnabled(hold_ticks>0);
    struct State {AppState* app{};HWND hwnd{};std::filesystem::path snap;bool captured{},optical{},owner_disabled{};int ticks{};};
    static thread_local State run;
    const char* names[]{"form","conflict","delete","locked","transfer"};
    int fails=0;
    auto pump=[&](auto condition){
        const auto limit=GetTickCount64()+6000;
        while(condition()&&GetTickCount64()<limit){MSG msg{};while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}Sleep(10);}
    };
    for(int kind=0;kind<5;++kind)for(int optical=0;optical<=1;++optical){
        s.appPrefs.window_glass.menus=optical!=0;Render(s);
        run={};run.app=&s;run.snap=out/(std::string(names[kind])+(optical?"-glass.png":"-control.png"));
        ui::dialog_glass::capture_for_test=[](ui::Compositor& c){
            if(c.Hwnd()==run.app->hwnd || GetWindow(c.Hwnd(),GW_OWNER)!=run.app->hwnd)return;
            run.hwnd=c.Hwnd();
            if(run.ticks<5 ||run.captured || !IsWindowVisible(run.hwnd))return;
            run.optical=ui::dialog_glass::HasOpticalPixels(run.hwnd);
            run.owner_disabled=!IsWindowEnabled(run.app->hwnd);
            run.captured=c.SaveSnapshot(run.snap.c_str());
        };
        UINT_PTR timer=SetTimer(nullptr,0,85,[](HWND,UINT,UINT_PTR,DWORD){
            ++run.ticks;
            if(!IsWindow(run.hwnd))EnumThreadWindows(GetCurrentThreadId(),[](HWND h,LPARAM)->BOOL{
                if(IsWindowVisible(h)&&GetWindow(h,GW_OWNER)==run.app->hwnd){run.hwnd=h;return FALSE;}return TRUE;},0);
            if(!run.hwnd)return;
            if((run.captured && run.ticks>=hold_ticks) || run.ticks>=35+hold_ticks)PostMessageW(run.hwnd,WM_CLOSE,0,0);
            else{InvalidateRect(run.hwnd,nullptr,FALSE);InvalidateRect(run.app->hwnd,nullptr,FALSE);}
        });
        if(!timer)return 3;
        bool canceled=false;
        const auto fixture=(out/L"unchanged-fixture.txt").wstring();
        {std::ofstream f{std::filesystem::path(fixture)};f<<"untouched";}
        if(kind==0){
            ui::FormDialog form;ui::FormDialogSpec spec;spec.title=L"Form";spec.message=L"Keep the original file?";
            spec.buttons={{L"Cancel",ui::FormDialogButtonKind::Standard},{L"Confirm",ui::FormDialogButtonKind::Primary}};spec.cancel_button=0;spec.default_button=1;
            int answer=-2;spec.on_closed=[&](int index,auto&&...){answer=index;};if(form.Show(s.hwnd,std::move(spec),dk,s.accentColor))pump([&]{return form.IsOpen();});
            canceled=answer==0&&!form.IsOpen();form.Destroy();
        }else if(kind==1){
            ops::ConflictItemInfo info;info.source=fixture;info.destination=(out/L"unchanged-target.txt").wstring();
            const auto answer=ui::ShowFileConflictDialog(s.hwnd,info,dk,s.accentColor);
            canceled=answer.choice==ops::ConflictChoice::Cancel;
        }else if(kind==2){
            ui::PermanentDeleteInfo info;info.paths={fixture};
            canceled=ui::ShowPermanentDeleteDialog(s.hwnd,info,dk,s.accentColor)==ui::PermanentDeleteChoice::Cancel;
        }else if(kind==3){
            ui::LockedItemInfo info;info.path=fixture;
            canceled=ui::ShowLockedItemDialog(s.hwnd,info,dk,s.accentColor)==ui::LockedItemChoice::Cancel;
        }else {
            ui::FileOperationWindow win;
            if(win.Create(s.hwnd,{})){win.SetTheme(dk,s.accentColor);win.Show(false);
                pump([&]{return (!run.captured || run.ticks<hold_ticks) && run.ticks<35+hold_ticks && win.IsVisible();});win.Hide();canceled=!win.IsVisible();}
            win.Destroy();
        }
        KillTimer(nullptr,timer);ui::dialog_glass::capture_for_test=nullptr;
        std::ifstream f{std::filesystem::path(fixture)};std::string bytes;f>>bytes;
        const bool released=!s.compositor.TrackingFlyoutFrames()&&IsWindowEnabled(s.hwnd);
        const bool pass=run.captured && run.optical==(optical!=0) && canceled && released && bytes=="untouched";
        log<<(pass?"[PASS] ":"[FAIL] ")<<names[kind]<<" mode="<<optical<<" frame/optics/canceled/released/untouched="
           <<run.captured<<"/"<<run.optical<<"/"<<canceled<<"/"<<released<<"/"<<(bytes=="untouched")<<" ticks="<<run.ticks<<std::endl;
        fails+=!pass;
    }
    return fails?1:0;
}
