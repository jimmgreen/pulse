#pragma once
#include "../ui/confirm_dialog.h"
#include "../ui/quick_pick_dialog.h"
#include "../ui/connect_server_dialog.h"
#include "../ui/advanced_search_dialog.h"
#include "../ui/batch_rename_dialog.h"
#include "../ui/dialog_glass_link.h"
#include "global_search_window.h"
#include "app_hosted_edit.h"
#include "app_commands.h"
#include "../ui/toolbar_picker.h"
#include "staging_shelf_controller.h"
namespace pulse::ui { HWND ProbeToolbarPicker(const wchar_t*, POINT*, const wchar_t*); }
#include <thread>
void Render(pulse::AppState&);

static int RunOwnedDialogGlassProbe(pulse::AppState& s, const std::filesystem::path& out) {
    using namespace pulse;
    struct Check { AppState* app{}; std::filesystem::path dir; int stage{}, ticks{}; HWND dialog{};
        bool captured{}, optical{}, overlap{}, field_visible{}, field_typed{}; std::ofstream log; };
    Check probe; probe.app=&s; probe.dir=out; probe.log.open(out/L"dialogs.txt");
    static Check* current; current=&probe;
    ui::Compositor::SetFrameCopyEnabled(true);
    s.appPrefs.persist=false; s.appPrefs.window_effect=L"liquid-glass"; s.appPrefs.window_glass.rate=0;
    const auto image=(out.parent_path()/L"dark.png").wstring();
    s.appPrefs.background_image=image; s.darkMode=false;
    // PULSE_TEST_DIALOG_LENIENT: log instead of stopping, so every dialog gets its shot;
    // PULSE_TEST_DIALOG_DARK: the field dialogs in the dark theme.
    const bool lenient=GetEnvironmentVariableW(L"PULSE_TEST_DIALOG_LENIENT",nullptr,0)>0;
    const bool dk=GetEnvironmentVariableW(L"PULSE_TEST_DIALOG_DARK",nullptr,0)>0;
    ui::ConfirmDialogSpec spec;
    spec.title=L"Pulse optical probe"; spec.message=L"Isolated confirm window";
    for (probe.stage=0; probe.stage<2; ++probe.stage) {
        s.appPrefs.window_glass.menus=probe.stage==0;
        Render(s);
        probe.captured=probe.optical=probe.overlap=false; probe.ticks=0; probe.dialog=nullptr;
        ui::dialog_glass::capture_for_test=[](ui::Compositor& c) {
            auto& x=*current; x.dialog=c.Hwnd();
            if (x.ticks<12 || x.captured) return;
            x.optical=ui::dialog_glass::HasOpticalPixels(x.dialog);
            x.captured=c.SaveSnapshot((x.dir/(x.stage?L"confirm-solid.png":L"confirm-glass.png")).c_str());
        };
        const UINT_PTR timer=SetTimer(nullptr,0,40,[](HWND,UINT,UINT_PTR,DWORD) {
            auto& x=*current; ++x.ticks;
            if (!IsWindow(x.dialog)) {
                if (x.ticks>80) EnumThreadWindows(GetCurrentThreadId(), [](HWND w,LPARAM app)->BOOL {
                    if (GetWindow(w,GW_OWNER)==reinterpret_cast<HWND>(app)) PostMessageW(w,WM_CLOSE,0,0);
                    return TRUE;
                },reinterpret_cast<LPARAM>(x.app->hwnd));
                return;
            }
            if (x.ticks==4 && !x.stage) {
                x.app->compositor.TrackFlyoutFrames(true);
                x.app->compositor.TrackFlyoutFrames(false);
                x.overlap=x.app->compositor.TrackingFlyoutFrames();
            }
            if (x.captured || x.ticks>80) PostMessageW(x.dialog,WM_CLOSE,0,0);
            else InvalidateRect(x.dialog,nullptr,FALSE);
        });
        if (!timer) return 21;
        ui::ShowConfirmDialog(s.hwnd,spec,false,s.accentColor);
        KillTimer(nullptr,timer); ui::dialog_glass::capture_for_test=nullptr;
        probe.log<<"confirm stage="<<probe.stage<<" captured="<<probe.captured<<" optics="<<probe.optical
            <<" overlap="<<probe.overlap<<" released="<<!s.compositor.TrackingFlyoutFrames()<<" ticks="<<probe.ticks<<std::endl;
        if (!lenient && (!probe.captured || probe.optical!=(probe.stage==0) || (!probe.stage && !probe.overlap) || s.compositor.TrackingFlyoutFrames())) return 22;
    }
    s.appPrefs.window_glass.menus=true; Render(s);
    if (GetEnvironmentVariableW(L"PULSE_TEST_DIALOG_FIELD",nullptr,0)) {
        ui::QuickPickDialogSpec pick; pick.title=L"Dialog field"; pick.placeholder=L"输入查询";
        pick.items.push_back({"fixture",L"Fixture",L"Isolated entry"});
        MONITORINFO monitor{sizeof(monitor)};
        if (GetMonitorInfoW(MonitorFromWindow(s.hwnd,MONITOR_DEFAULTTONEAREST),&monitor)) {
            const auto r=monitor.rcWork;
            SetWindowPos(s.hwnd,HWND_TOP,r.left,r.top,r.right-r.left,r.bottom-r.top,SWP_NOACTIVATE);
        }
        for (int kind=0;kind<4;++kind) {
        probe.stage=kind; probe.field_visible=probe.field_typed=false;
        probe.dialog=nullptr; probe.ticks=0; probe.captured=false; probe.optical=false;
        ui::dialog_glass::capture_for_test=[](ui::Compositor& c) {
            auto& x=*current; x.dialog=c.Hwnd(); if (x.ticks<12 || x.captured) return;
            HWND edit=GetFocus();
            if (!edit || GetParent(edit)!=c.Hwnd()) edit=nullptr;
            if (!edit) return;
            RECT r{};GetClientRect(edit,&r);
            HDC dc=GetDC(edit); const auto color=GetPixel(dc,r.right-6,r.bottom/2); ReleaseDC(edit,dc);
            MapWindowPoints(edit,c.Hwnd(),reinterpret_cast<POINT*>(&r),2);
            const auto layered=!!(GetWindowLongPtrW(edit,GWL_EXSTYLE)&WS_EX_LAYERED);
            x.optical=ui::dialog_glass::HasOpticalPixels(x.dialog);
            wchar_t val[80]{}; GetWindowTextW(edit,val,80);
            x.field_typed=std::wstring_view(val).find(L'中')!=std::wstring_view::npos;
            x.field_visible=!layered;
            x.captured=c.SaveSnapshot((x.dir/(std::to_wstring(x.stage)+L"-field.png")).c_str());
            x.log<<"field "<<x.stage<<" typed="<<x.field_typed<<" optics="<<x.optical<<" focus="<<(GetFocus()==edit)<<" layered="<<layered<<" dc="<<color
                <<" rect="<<r.left<<' '<<r.top<<' '<<r.right<<' '<<r.bottom<<std::endl;
        };
        HWND clock = CreateWindowExW(0,L"STATIC",L"",0,0,0,0,0,HWND_MESSAGE,nullptr,GetModuleHandleW(nullptr),nullptr);
        if (!clock || !SetWindowSubclass(clock,[](HWND w,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR,DWORD_PTR)->LRESULT {
            if (msg != WM_APP+255) return DefSubclassProc(w,msg,wp,lp);
            auto& x=*current; ++x.ticks;
            if (x.stage==3 && !IsWindow(x.dialog)) x.dialog=FindWindowW(L"PulseBatchRenameWindow",nullptr);
            if (x.stage==3 && (x.ticks==1 || x.ticks==12 || x.ticks==80))
                x.log<<"batch tick="<<x.ticks<<" hwnd="<<IsWindow(x.dialog)<<" optics="<<ui::dialog_glass::HasOpticalPixels(x.dialog)<<std::endl;
            if (x.dialog) {
                if(x.ticks==6) {
                    HWND edit=nullptr;
                    do {edit=FindWindowExW(x.dialog,edit,L"EDIT",nullptr);} while(edit && (!IsWindowVisible(edit) || !IsWindowEnabled(edit)));
                    if (edit) { SetFocus(edit); SendMessageW(edit,EM_SETSEL,0,-1); }
                    SendMessageW(edit,WM_CHAR,L'中',0);
                }
                if(x.captured || x.ticks>80) PostMessageW(x.dialog,WM_CLOSE,0,0);
                else InvalidateRect(x.dialog,nullptr,FALSE);
            }
            return 0;
        },1,0)) return 32;
        std::jthread tick([clock](std::stop_token stop){
            while(!stop.stop_requested()) { Sleep(40); PostMessageW(clock,WM_APP+255,0,0); }
        });
        if (kind==0) ui::ShowQuickPickDialog(s.hwnd,pick,dk,s.accentColor);
        else if (kind==1) {
            ui::ConnectServerDialogSpec connection; connection.title=L"Connection"; connection.label=L"Server"; connection.confirm_text=L"Connect";
            ui::ShowConnectServerDialog(s.hwnd,connection,dk,s.accentColor);
        } else if (kind==2) ui::ShowAdvancedSearchDialog(s.hwnd,{},dk,s.accentColor);
        else {
            const auto sample=out/L"rename-fixture.txt";
            std::ofstream(sample)<<"test fixture";
            const auto result=ui::ShowBatchRenameDialog(s.hwnd,{sample.wstring()},dk,s.accentColor);
            if(!std::filesystem::exists(sample)) return 28;
        }
        tick.request_stop(); tick.join(); DestroyWindow(clock); ui::dialog_glass::capture_for_test=nullptr;
        probe.log<<"field-end "<<kind<<" ticks="<<probe.ticks<<" captured="<<probe.captured<<std::endl;
        if (!lenient && (!probe.captured || !probe.optical || !probe.field_visible || !probe.field_typed || s.compositor.TrackingFlyoutFrames())) return 26+kind;
        }
    }
    // The toolbar search box while searching (same control as quick search's box).
    ShowAddressSearch(s);
    for (int i=0;i<16;++i) { Render(s); Sleep(20); }
    probe.log<<"toolbar-search searching="<<s.addressSearching<<" saved="
        <<s.compositor.SaveSnapshot((out/L"toolbar-search.png").c_str())<<std::endl;
    ExitAddressSearch(s);
    for (int i=0;i<4;++i) Render(s);
    // Customize-toolbar picker, light and dark, after its open animation.
    {
        static std::filesystem::path picker_png; static int picker_ticks;
        const bool dark_before=s.darkMode;
        for (int pass=0;pass<2;++pass) {
            s.darkMode=pass==1; picker_ticks=0;
            picker_png=out/(pass?L"toolbar-picker-dark.png":L"toolbar-picker-light.png");
            const UINT_PTR timer=SetTimer(nullptr,0,120,[](HWND,UINT,UINT_PTR,DWORD) {
                if (++picker_ticks<6) return;
                if (picker_ticks==6) ui::ProbeToolbarPicker(nullptr,nullptr,picker_png.c_str());
                ui::CloseToolbarPicker();
            });
            ShowToolbarCustomize(s);
            KillTimer(nullptr,timer);
            probe.log<<"toolbar-picker pass="<<pass<<" saved="<<std::filesystem::exists(picker_png)<<std::endl;
        }
        s.darkMode=dark_before;
        for (int i=0;i<4;++i) Render(s);
    }
    // Quick preview (Space) over a Markdown file and a text file, light and dark.
    if (app::Tab* tab=ActiveTab(s)) {
        const bool dark_before=s.darkMode;
        auto pump=[](int n) { for (int i=0;i<n;++i) { MSG m; while (PeekMessageW(&m,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } Sleep(25); } };
        auto find=[&](const wchar_t* want)->int {
            for (size_t i=0;i<tab->EntryCount();++i) {
                const auto& e=tab->EntryAt(i);
                if (e.is_dir) continue;
                if (_wcsicmp(std::filesystem::path(e.name).extension().c_str(),want)==0) return static_cast<int>(i);
            }
            return -1;
        };
        for (int k=0;k<2;++k) for (int pass=0;pass<2;++pass) {
            // Looked up every pass: the listing can refresh (and reorder) between shots.
            const int row=find(k?L".txt":L".md");
            ui::QuickPreviewItem item;
            if (row<0 || !QuickPreviewItemForRow(s,*tab,row,item)) continue;
            probe.log<<"quick-preview item "<<k<<" pass="<<pass<<" row="<<row<<std::endl;
            s.darkMode=pass==1;
            OpenQuickPreview(s,item,false);
            pump(70);
            const auto png=out/((k?std::wstring(L"qp-text-"):std::wstring(L"qp-md-"))+(pass?L"dark.png":L"light.png"));
            probe.log<<"quick-preview "<<k<<" pass="<<pass<<" saved="<<s.quickPreview->SaveSnapshot(png.c_str())<<std::endl;
            // The composited window as it is on screen (DWM corners, border and shadow included).
            if (HWND w=FindWindowW(L"Pulse.QuickPreview",nullptr); w && IsWindowVisible(w)) {
                SetWindowPos(w,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE); pump(16);
                RECT r{}; GetWindowRect(w,&r); InflateRect(&r,24,24);
                const int cw=r.right-r.left, ch=r.bottom-r.top;
                HDC screen=GetDC(nullptr); HDC mem=CreateCompatibleDC(screen);
                BITMAPINFO bi{}; bi.bmiHeader={sizeof(BITMAPINFOHEADER),cw,-ch,1,32,BI_RGB};
                void* bits=nullptr; HBITMAP bmp=CreateDIBSection(screen,&bi,DIB_RGB_COLORS,&bits,nullptr,0);
                HGDIOBJ old=SelectObject(mem,bmp); BitBlt(mem,0,0,cw,ch,screen,r.left,r.top,SRCCOPY|CAPTUREBLT);
                SelectObject(mem,old);
                auto bmpPath=png; bmpPath.replace_extension(L".screen.bmp");
                if (FILE* f=_wfopen(bmpPath.c_str(),L"wb")) {
                    const DWORD size=static_cast<DWORD>(cw)*ch*4;
                    BITMAPFILEHEADER fh{0x4D42,static_cast<DWORD>(sizeof(BITMAPFILEHEADER)+sizeof(BITMAPINFOHEADER)+size),0,0,
                                        static_cast<DWORD>(sizeof(BITMAPFILEHEADER)+sizeof(BITMAPINFOHEADER))};
                    fwrite(&fh,sizeof(fh),1,f); fwrite(&bi.bmiHeader,sizeof(BITMAPINFOHEADER),1,f); fwrite(bits,size,1,f); fclose(f);
                }
                DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr,screen);
                probe.log<<"quick-preview screen "<<cw<<"x"<<ch<<std::endl;
            }
            s.quickPreview->Close();
            pump(10);
        }
        // The media previews over a fixture folder (photos with the filmstrip gallery, a PDF with an
        // outline, audio, video), light and dark: the window and the screen around it.
        auto grab=[](RECT r, const std::filesystem::path& bmpPath) {
            const int cw=r.right-r.left, ch=r.bottom-r.top;
            HDC screen=GetDC(nullptr); HDC mem=CreateCompatibleDC(screen);
            BITMAPINFO bi{}; bi.bmiHeader={sizeof(BITMAPINFOHEADER),cw,-ch,1,32,BI_RGB};
            void* bits=nullptr; HBITMAP bmp=CreateDIBSection(screen,&bi,DIB_RGB_COLORS,&bits,nullptr,0);
            HGDIOBJ old=SelectObject(mem,bmp); BitBlt(mem,0,0,cw,ch,screen,r.left,r.top,SRCCOPY|CAPTUREBLT);
            SelectObject(mem,old);
            if (FILE* f=_wfopen(bmpPath.c_str(),L"wb")) {
                const DWORD size=static_cast<DWORD>(cw)*ch*4;
                BITMAPFILEHEADER fh{0x4D42,static_cast<DWORD>(sizeof(BITMAPFILEHEADER)+sizeof(BITMAPINFOHEADER)+size),0,0,
                                    static_cast<DWORD>(sizeof(BITMAPFILEHEADER)+sizeof(BITMAPINFOHEADER))};
                fwrite(&fh,sizeof(fh),1,f); fwrite(&bi.bmiHeader,sizeof(BITMAPINFOHEADER),1,f); fwrite(bits,size,1,f); fclose(f);
            }
            DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr,screen);
        };
        const auto fixture=out.parent_path()/L"qpfix";
        if (std::filesystem::exists(fixture)) {
            NavigateTo(s,fixture.wstring());
            for (int i=0;i<160;++i) { tab=ActiveTab(s); if (tab && tab->EntryCount()>=6) break; pump(1); Render(s); }
            tab=ActiveTab(s);
            probe.log<<"qpfix entries="<<(tab?tab->EntryCount():0)<<std::endl;
            const wchar_t* kinds[4]={L".jpg",L".pdf",L".wav",L".mp4"};
            const wchar_t* names[4]={L"qp-gallery-",L"qp-pdf-",L"qp-audio-",L"qp-video-"};
            for (int k=0;k<4 && tab;++k) for (int pass=0;pass<2;++pass) {
                const int row=find(kinds[k]);
                if (row<0) { probe.log<<"qp media "<<k<<" missing"<<std::endl; continue; }
                s.darkMode=pass==1;
                for (int i=0;i<4;++i) Render(s);
                tab->selected_index=row;
                for (int i=0;i<80 && s.quickPreview->visible();++i) pump(1);   // the last preview's close animation
                ToggleQuickPreview(s);
                for (int tries=0;tries<3 && !s.quickPreview->visible();++tries) { pump(20); ToggleQuickPreview(s); }
                probe.log<<"qp media "<<k<<" toggled="<<s.quickPreview->visible()<<std::endl;
                if (!s.quickPreview->visible()) {
                    ui::QuickPreviewItem item;
                    if (QuickPreviewItemForRow(s,*tab,row,item)) OpenQuickPreview(s,item,false);
                }
                pump(k==3?120:90);
                // The immersive chrome (filmstrip, arrows, playback bar) shows while the pointer moves over
                // the window: a posted move (no real input) wakes it for the shot.
                if (HWND w=FindWindowW(L"Pulse.QuickPreview",nullptr); w && IsWindowVisible(w)) {
                    RECT c{}; GetClientRect(w,&c);
                    for (int i=0;i<24;++i) {
                        PostMessageW(w,WM_MOUSEMOVE,0,MAKELPARAM(c.right/2+(i&1),c.bottom*11/20));
                        pump(1);
                    }
                    pump(16);
                }
                const auto png=out/(std::wstring(names[k])+(pass?L"dark.png":L"light.png"));
                probe.log<<"qp media "<<k<<" pass="<<pass<<" saved="<<s.quickPreview->SaveSnapshot(png.c_str())<<std::endl;
                if (HWND w=FindWindowW(L"Pulse.QuickPreview",nullptr); w && IsWindowVisible(w)) {
                    SetWindowPos(w,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE); pump(16);
                    RECT r{}; GetWindowRect(w,&r); InflateRect(&r,24,24);
                    auto bmpPath=png; bmpPath.replace_extension(L".screen.bmp"); grab(r,bmpPath);
                }
                s.quickPreview->Close();
                pump(10);
            }
            // The tray: the sidebar shelf, its expanded list, the drop layer; then the floating shelf.
            std::vector<std::wstring> files;
            for (const auto& e : std::filesystem::directory_iterator(fixture))
                if (e.is_regular_file() && files.size()<5) files.push_back(e.path().wstring());
            s.tray.Clear(); s.tray.Collect(files,false);
            RECT owner{}; GetWindowRect(s.hwnd,&owner);
            for (int pass=0;pass<2;++pass) {
                s.darkMode=pass==1;
                const wchar_t* tail=pass?L"-dark.png":L".png";
                s.trayView.open=false;
                for (int i=0;i<40;++i) { Render(s); pump(1); }
                probe.log<<"tray compact saved="<<s.compositor.SaveSnapshot((out/(std::wstring(L"tray-compact")+tail)).c_str())<<std::endl;
                s.trayView.open=true; s.trayView.opened_at=GetTickCount64()-4000;
                for (int i=0;i<40;++i) { Render(s); pump(1); }
                probe.log<<"tray open saved="<<s.compositor.SaveSnapshot((out/(std::wstring(L"tray-open")+tail)).c_str())<<std::endl;
                s.trayView.open=false;
                s.dragFilesOver=true; s.dropTray=true;
                for (int i=0;i<40;++i) { Render(s); pump(1); }
                probe.log<<"tray drop saved="<<s.compositor.SaveSnapshot((out/(std::wstring(L"tray-drop")+tail)).c_str())<<std::endl;
                s.dragFilesOver=false; s.dropTray=false;
                for (int i=0;i<10;++i) { Render(s); pump(1); }
            }
            if (!StagingShelfVisible(s)) StartStagingShelf(s);
            for (int pass=0;pass<2;++pass) {
                s.darkMode=pass==1;
                for (int expanded=0;expanded<2;++expanded) {
                    const POINT at{owner.left+160,owner.top+140};
                    StagePathsToShelf(s,files,10,false);
                    ShowStagingShelf(s,at,expanded==1);
                    for (int i=0;i<40;++i) { Render(s); pump(1); }
                    const RECT r{at.x-60,at.y-60,at.x+520,at.y+700};
                    grab(r,out/(std::wstring(expanded?L"shelf-open":L"shelf-compact")+(pass?L"-dark.screen.bmp":L".screen.bmp")));
                    probe.log<<"shelf "<<expanded<<" pass="<<pass<<" visible="<<StagingShelfVisible(s)<<std::endl;
                    if (StagingShelfVisible(s)) ToggleStagingShelf(s);
                    pump(12);
                }
            }
            s.tray.Clear();
            for (int i=0;i<6;++i) Render(s);
        }
        s.darkMode=dark_before;
    }
    // Every settings page (segmented choices, tab rows): light at three scroll offsets, dark at the top.
    {
        const bool dark_before=s.darkMode;
        for (int pass=0;pass<2;++pass) {
            s.darkMode=pass==1;
            for (int page=0;page<=12;++page) {
                OpenSettingsTab(s,page);
                for (int scroll=0;scroll<(pass?1:3);++scroll) {
                    s.settings.SetScroll(static_cast<float>(scroll*700),4000.0f);
                    for (int i=0;i<10;++i) { Render(s); Sleep(15); }
                    const auto png=out/(L"settings-"+std::to_wstring(page)+L"-"+std::to_wstring(scroll)+(pass?L"-dark.png":L".png"));
                    probe.log<<"settings page="<<page<<" scroll="<<scroll<<" pass="<<pass<<" saved="<<s.compositor.SaveSnapshot(png.c_str())<<std::endl;
                }
            }
        }
        s.darkMode=dark_before;
        for (int i=0;i<4;++i) Render(s);
    }
    // PULSE_TEST_SEARCH_PLAIN: no background image, the way most people run it.
    const bool plain=GetEnvironmentVariableW(L"PULSE_TEST_SEARCH_PLAIN",nullptr,0)>0;
    GlobalSearchWindow search; search.SetAppearance(dk,ui::WindowEffect::LiquidGlass,plain?std::wstring():image,s.accentColor);
    if (!search.Show(s.hwnd,dk,s.scale,L"",true,L"probe")) return 23;
    HWND window=GetAncestor(GetFocus(),GA_ROOT);
    if (!window || window==s.hwnd) return 24;
    RECT owner{}; GetWindowRect(s.hwnd,&owner);
    SetWindowPos(window,HWND_TOP,owner.left+100,owner.top+85,650,440,SWP_NOACTIVATE);
    for (int i=0;i<24;++i) {
        Render(s); RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW); Sleep(25);
    }
    // PULSE_TEST_SEARCH_HOLD: keep quick search on screen ~6 s (marker file first) so a
    // screen grab can see what the presented frame cannot (translucent backdrop).
    if (GetEnvironmentVariableW(L"PULSE_TEST_SEARCH_HOLD",nullptr,0)>0) {
        std::ofstream(out/L"search-shown.txt")<<"1";
        for (int i=0;i<240;++i) {
            MSG m; while (PeekMessageW(&m,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            Render(s); RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW); Sleep(25);
        }
    }
    const HWND edit=GetFocus();
    const bool focus=edit && GetParent(edit)==window && !(GetWindowLongPtrW(edit,GWL_EXSTYLE)&WS_EX_LAYERED);
    const bool optical=ui::dialog_glass::HasOpticalPixels(window);
    const bool saved=search.SavePresentedSnapshot((out/L"global-glass.png").wstring());
    SendMessageW(edit,EM_SETSEL,0,-1); SendMessageW(edit,EM_REPLACESEL,TRUE,reinterpret_cast<LPARAM>(L"窗口"));
    wchar_t text[16]{}; GetWindowTextW(edit,text,16);
    // A popover straddling the edge of its owner must not stretch/repeat the
    // owner's edge texel. Moving it fully back should reacquire a fresh frame.
    SetWindowPos(window,HWND_TOP,owner.right-40,owner.top+85,0,0,SWP_NOSIZE|SWP_NOACTIVATE);
    RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW);
    bool away=!ui::dialog_glass::HasOpticalPixels(window) && !s.compositor.TrackingFlyoutFrames();
    SetWindowPos(window,HWND_TOP,owner.left+100,owner.top+85,0,0,SWP_NOSIZE|SWP_NOACTIVATE);
    for(int i=0;i<8;++i){RedrawWindow(window,nullptr,nullptr,RDW_INVALIDATE|RDW_UPDATENOW);Render(s);}
    bool back=ui::dialog_glass::HasOpticalPixels(window);
    probe.log<<"outside owner fallback and release="<<away<<" returned optics="<<back<<std::endl;
    search.Hide();
    probe.log<<"global focus="<<focus<<" optics="<<optical<<" captured="<<saved<<" text="<<(wcscmp(text,L"窗口")==0)
        <<" released="<<!s.compositor.TrackingFlyoutFrames()<<std::endl;
    current=nullptr;
    return away && back && focus && optical && saved && !wcscmp(text,L"窗口") && !s.compositor.TrackingFlyoutFrames()?0:25;
}
