// Interactive Windows integration check. Only creates and clicks its own fixture windows.
#define main PulseDesktopProductionEntry
#include "host/host_main.cpp"
#undef main
namespace {
LRESULT CALLBACK FlowFixtureProc(HWND w,UINT m,WPARAM wp,LPARAM lp) {
    if (m==WM_PAINT) {
        PAINTSTRUCT ps{}; HDC dc=BeginPaint(w,&ps); RECT r{}; GetClientRect(w,&r);
        bool left=GetWindowLongPtrW(w,GWLP_USERDATA)==1;
        HBRUSH b=CreateSolidBrush(left?RGB(21,113,186):RGB(198,67,35));
        FillRect(dc,&r,b); DeleteObject(b);
        SetTextColor(dc,RGB(255,255,255)); SetBkMode(dc,TRANSPARENT);
        DrawTextW(dc,left?L"Window A":L"Window B",-1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        EndPaint(w,&ps); return 0;
    }
    return DefWindowProcW(w,m,wp,lp);
}
void PumpFlow(DWORD ms) {
    ULONGLONG end=GetTickCount64()+ms;
    do { MSG msg{}; while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg); DispatchMessageW(&msg);} Sleep(4); } while(GetTickCount64()<end);
}
struct DesktopPreviewHostTestPeer {
 static int TestQuietFlow() {
    DesktopHostSession h({},0);
    auto& cfg=h.state_.settings;
    cfg.dock_enabled=true;cfg.dock_style=1;cfg.dock_hide_mode=0;cfg.dock_position=0;
    cfg.dock_system_area=false;cfg.dock_magnification=true;cfg.dock_window_preview=true;
    auto& d=h.live_data_.dock;
    for(int i=0;i<4;++i){render::DockBarItem a; a.kind=render::DockBarItemKind::App;
        a.key=std::to_wstring(i);a.running=true; a.windows={GetDesktopWindow()};d.items.push_back(a);}
    const model::RectI work{0,0,1440,900};
    d.ComputeGeometry(work,cfg,-1,0,0);
    const auto rest=d.items;
    int fail=0;
    auto check=[&](bool ok,const char* msg){printf("[%s] %s\n",ok?"PASS":"FAIL",msg);if(!ok)++fail;};
    bool stable=true;
    for(int i=0;i<4;++i){
        d.ComputeGeometry(work,cfg,rest[i].draw_cx,1.f,0);
        for(size_t j=0;j<rest.size();++j) stable &= d.items[j].draw_cx==rest[j].draw_cx &&
            d.items[j].draw_cy==rest[j].draw_cy && d.items[j].draw_size==rest[j].draw_size && d.items[j].scale==1.f;
    }
    check(stable && d.flow_style,"Flow hover keeps all four icons fixed even when magnification is enabled");
    h.dock_bar_pointer_inside_=true; h.dock_bar_reveal_=1.f; h.dock_bar_should_hide_=false;
    h.dock_bar_hovered_idx_=0;h.dock_bar_target_x_=rest[0].draw_cx;
    double now=NowAnimMs();
    for(int i=0;i<8;++i)h.TickMotionAnimations(now+=16.);
    auto& f=d.flow_feedback;
    check(f.hot==0 && f.alpha==1.f && !f.Pending(0),"host settles exactly on hovered slot");
    check(h.DockHoverTarget().tip==-1,"running window preview suppresses name");
    h.dock_bar_hovered_idx_=2;h.TickMotionAnimations(now+=16.);
    check(f.hot==2 && f.alpha>0.f && f.alpha<1.f,"crossing jumps straight to new slot without a trail");
    f.Advance(2,.1f,now);f.Advance(-1,.065f,now+65.);
    check(f.hot==2 && f.alpha>.49f && f.alpha<.51f,"halfway through exit fade");
    f.Advance(-1,.066f,now+131.);
    check(f.hot==-1 && !f.Pending(-1),"exit fade settles");
    f.released=2;f.released_ms=now;
    check(f.PressScale(2,true,now)==.96f && f.PressScale(2,false,now+50.)>.96f &&
          f.PressScale(2,false,now+100.)==1.f && f.PressScale(1,false,now)==1.f,"press recovers in 100ms without affecting neighbours");
    cfg.dock_style=0;cfg.dock_max_scale_x100=150;
    d.ComputeGeometry(work,cfg,-1,0,0);d.ComputeGeometry(work,cfg,d.items[0].rest_cx,1.f,0);
    check(!d.flow_style && d.items[0].scale>1.f,"regular Dock keeps magnification");
    return fail;
 }
 static int Run() {
    if(GetEnvironmentVariableW(L"PULSE_QUIET_ONLY",nullptr,0)) return TestQuietFlow();
    if(GetEnvironmentVariableW(L"PULSE_WIDGET_ONLY",nullptr,0)) {
        DesktopHostSession widgets({},0);
        return TestWidgets(widgets);
    }
    WNDCLASSW wc{}; wc.lpfnWndProc=FlowFixtureProc; wc.hInstance=GetModuleHandleW(nullptr); wc.lpszClassName=L"PulseFlowSmokeWindow";
    if(!RegisterClassW(&wc))return 2;
    HWND windows[2]{};
    for(int i=0;i<2;++i){
        HWND w=CreateWindowExW(WS_EX_APPWINDOW,wc.lpszClassName,L"Flow fixture",WS_OVERLAPPEDWINDOW,40+i*350,50,330,210,nullptr,nullptr,wc.hInstance,nullptr);
        if(!w)return 3;
        windows[i]=w; SetWindowLongPtrW(w,GWLP_USERDATA,i+1); ShowWindow(w,SW_SHOWNORMAL); UpdateWindow(w);
    }
    PumpFlow(180);
    DesktopHostSession host({},0);
    auto& cfg=host.state_.settings; cfg.dock_enabled=true; cfg.dock_style=1; cfg.dock_hide_mode=0; cfg.dock_position=0;
    cfg.dock_system_area=false; cfg.tiles_enabled=false; cfg.organize_enabled=false;
    auto& d=host.live_data_.dock; render::DockBarItem app;
    app.key=L"flow-smoke"; app.title=L"Flow fixture"; app.kind=render::DockBarItemKind::App;
    app.running=true; app.windows={windows[0],windows[1]}; d.items={app};
    host.dock_bar_reveal_=1.f; host.dock_bar_should_hide_=false;
    RECT work{}; SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
    const auto extent=host.mount_.ScreenPxToClientDip({work.right,work.bottom});
    d.ComputeGeometry(model::RectI{0,0,static_cast<int>(extent.x),static_cast<int>(extent.y)},cfg,-1,0.f,NowAnimMs());
    const auto icon=host.DockItemClientRect(0);
    const int x=icon.x+icon.w/2, y=icon.y+icon.h/2;
    auto hover=[&](){bool handled=false;host.OnSurfaceMessage(nullptr,WM_MOUSEMOVE,0,MAKELPARAM(x,y),handled);};
    int fail=0;
    auto check=[&](bool ok,const char* msg){printf("[%s] %s\n",ok?"PASS":"FAIL",msg);if(!ok)++fail;};
    cfg.dock_window_preview=false;
    SetWindowTextW(windows[1],L"Flow second"); hover();
    check(d.flow_style && host.dock_bar_hovered_idx_==0,"Flow icon hit via WM_MOUSEMOVE");
    check(!d.flow_open_target && d.flow_pills.empty() && !host.dock_preview_.IsOpen(),"disabled: no text strip and no thumbnails");
    // Do not reset the layout: enabling previews must work without leaving the icon.
    SetWindowTextW(windows[1],L"Flow fixture");cfg.dock_window_preview=true;
    auto& pv=host.dock_preview_;
    const auto start=GetTickCount64(); hover();
    check(!pv.IsOpen(),"no flash on entering icon");
    for(int i=0;i<20&&!pv.IsOpen();++i){PumpFlow(40);host.TickDockPreview(GetTickCount64());}
    printf("dwell_to_show_ms=%llu\n",GetTickCount64()-start);
    PumpFlow(450);
    check(pv.IsOpen()&&IsWindowVisible(pv.Hwnd())&&pv.Layout().shown==2,"visible DWM panel for two same-title windows");
    check(d.flow_pills.empty()&&!d.flow_open_target&&icon==host.DockItemClientRect(0),"no inline buttons or icon displacement");
    if(pv.IsOpen()&&pv.Layout().shown==2){
        const auto layout=pv.Layout();
        check(layout.panel.bottom<=host.BuildDockStackRequest(0).icon_screen.top,"panel above icon");
        HDC screen=GetDC(nullptr); DwmFlush();
        for(int i=0;i<2;++i){
            RECT t=layout.thumbs[i]; int tx=t.left+(t.right-t.left)/4,ty=t.top+(t.bottom-t.top)*2/3;
            const auto color=GetPixel(screen,tx,ty);
            printf("card%d rgb=%d,%d,%d\n",i,GetRValue(color),GetGValue(color),GetBValue(color));
            check(i?GetRValue(color)>GetBValue(color)+65:GetBValue(color)>GetRValue(color)+65,"thumbnail contains expected source color");
        }
        // Store only the inside of this smoke test's own visible popup, not the desktop.
        const RECT panelRect=layout.panel;
        const int ox=panelRect.left+10,oy=panelRect.top+10;
        const int width=panelRect.right-ox-10,height=panelRect.bottom-oy-10;
        if(width>0 && height>0 && WindowFromPoint({ox+width/2,oy+height/2})==pv.Hwnd()) {
            BITMAPINFO bi{};auto& header=bi.bmiHeader;header.biSize=sizeof(header);header.biWidth=width;
            header.biHeight=-height;header.biPlanes=1;header.biBitCount=32;header.biCompression=BI_RGB;
            void* data=nullptr;HBITMAP bitmap=CreateDIBSection(screen,&bi,DIB_RGB_COLORS,&data,nullptr,0);
            HDC memory=CreateCompatibleDC(screen);auto old=SelectObject(memory,bitmap);
            if(data && BitBlt(memory,0,0,width,height,screen,ox,oy,SRCCOPY|CAPTUREBLT)) {
                GdiFlush();BITMAPFILEHEADER fh{};fh.bfType=0x4d42;fh.bfOffBits=sizeof(fh)+sizeof(header);
                fh.bfSize=fh.bfOffBits+width*height*4;
                FILE* f=nullptr;if(!fopen_s(&f,"flow-smoke-panel.bmp","wb")) {
                    fwrite(&fh,1,sizeof(fh),f);fwrite(&header,1,sizeof(header),f);fwrite(data,4,width*height,f);fclose(f);
                }
            }
            SelectObject(memory,old);DeleteObject(bitmap);DeleteDC(memory);
        }
        SetWindowLongPtrW(windows[0],GWLP_USERDATA,2);InvalidateRect(windows[0],nullptr,TRUE);
        UpdateWindow(windows[0]);PumpFlow(240);DwmFlush();
        const RECT thumb=layout.thumbs[0];
        const COLORREF updated=GetPixel(screen,thumb.left+(thumb.right-thumb.left)/4,thumb.top+(thumb.bottom-thumb.top)*2/3);
        check(GetRValue(updated)>GetBValue(updated)+65,"visible card follows a live source repaint");
        ReleaseDC(nullptr,screen);
        RECT r=layout.cards[0]; POINT pt{(r.left+r.right)/2,(r.top+r.bottom)/2};
        check(pv.KeepsHoverAtScreenPoint(pt),"moving onto card retains hover");
        HWND target=pv.Windows()[0]; HWND panel=pv.Hwnd();
        check(target==windows[0],"first card maps to first same-title HWND");
        printf("fixture_foreground_before=%d\n",pulse::desktop::host::DockAppHandoff::Pid(GetForegroundWindow())==GetCurrentProcessId());
        // Foreground activation requires an actual input event, not a posted button-up.
        // Only opt in on an isolated interactive desktop; never click an unrelated window.
        if(GetEnvironmentVariableW(L"PULSE_FLOW_MANUAL_CLICK",nullptr,0)>0){
            printf("Click the first preview card within 20 seconds.\n");
            const auto deadline=GetTickCount64()+20000;
            while(pv.IsOpen() && GetTickCount64()<deadline) PumpFlow(12);
            check(!pv.IsOpen(),"manual click received before timeout");
        }else if(GetEnvironmentVariableW(L"PULSE_FLOW_INTERACTIVE_CLICK",nullptr,0)>0){
            POINT old{},current{};
            if(GetCursorPos(&old)&&WindowFromPoint(pt)==panel&&SetCursorPos(pt.x,pt.y)){
                PumpFlow(45);
                if(GetCursorPos(&current)&&current.x==pt.x&&current.y==pt.y&&pv.IsOpen()&&
                    WindowFromPoint(current)==panel&&pv.Hwnd()==panel){
                    INPUT clicks[2]{};clicks[0].type=clicks[1].type=INPUT_MOUSE;
                    clicks[0].mi.dwFlags=MOUSEEVENTF_LEFTDOWN;clicks[1].mi.dwFlags=MOUSEEVENTF_LEFTUP;
                    check(SendInput(2,clicks,sizeof(INPUT))==2,"Windows delivered native mouse input to preview");
                }
                PumpFlow(130);
                if(GetCursorPos(&current)&&current.x==pt.x&&current.y==pt.y)SetCursorPos(old.x,old.y);
            }
        }else{
            ScreenToClient(panel,&pt);
            for(UINT m:{WM_MOUSEMOVE,WM_LBUTTONDOWN,WM_LBUTTONUP}) SendMessageW(panel,m,m==WM_LBUTTONDOWN?MK_LBUTTON:0,MAKELPARAM(pt.x,pt.y));
        }
        PumpFlow(160);
        check(!pv.IsOpen(),"click closes preview");
        check(GetForegroundWindow()==target,"click activates first source window");
        printf("fixture_foreground_after=%d active_target=%d\n",pulse::desktop::host::DockAppHandoff::Pid(GetForegroundWindow())==GetCurrentProcessId(),GetActiveWindow()==target);
    }
    // Minimize before layout: the DWM thumbnail size can change when the source minimizes.
    ShowWindow(windows[1],SW_MINIMIZE);PumpFlow(250);
    host.dock_preview_hover_.Reset();hover();PumpFlow(230);host.TickDockPreview(GetTickCount64());PumpFlow(150);
    check(pv.IsOpen()&&pv.Layout().shown==2,"reopen preview before restore");
    if(pv.IsOpen()&&pv.Layout().shown==2){
        HWND panel=pv.Hwnd();const auto r=pv.Layout().cards[1];
        check(pv.Windows()[1]==windows[1]&&IsIconic(windows[1]),"second source starts minimized");
        POINT pt{(r.left+r.right)/2,(r.top+r.bottom)/2};ScreenToClient(panel,&pt);
        for(UINT m:{WM_MOUSEMOVE,WM_LBUTTONDOWN,WM_LBUTTONUP}) SendMessageW(panel,m,m==WM_LBUTTONDOWN?MK_LBUTTON:0,MAKELPARAM(pt.x,pt.y));
        for(int i=0;i<20 && IsIconic(windows[1]);++i) PumpFlow(40);
        PumpFlow(100);
        printf("restore_panel_open=%d iconic=%d visible=%d\n",pv.IsOpen(),IsIconic(windows[1]),IsWindowVisible(windows[1]));
        check(!pv.IsOpen()&&!IsIconic(windows[1])&&IsWindowVisible(windows[1]),"second same-title card restores minimized source");
    }
    host.dock_preview_hover_.Reset();hover();PumpFlow(230);host.TickDockPreview(GetTickCount64());PumpFlow(150);
    if(pv.IsOpen()&&pv.Layout().shown==2){
        HWND panel=pv.Hwnd();const auto r=pv.Layout().closes[1]; POINT pt{(r.left+r.right)/2,(r.top+r.bottom)/2};
        ScreenToClient(panel,&pt);
        for(UINT m:{WM_MOUSEMOVE,WM_LBUTTONDOWN,WM_LBUTTONUP}) SendMessageW(panel,m,m==WM_LBUTTONDOWN?MK_LBUTTON:0,MAKELPARAM(pt.x,pt.y));
        PumpFlow(240);
    }
    check(IsWindow(windows[0])&&!IsWindow(windows[1]),"second card close button closes only its source");
    pv.Close();for(auto w:windows)if(IsWindow(w))DestroyWindow(w);
    cfg.dock_enabled=false;host.dock_bar_pointer_inside_=false;
    auto send=[&](UINT m,WPARAM k,int cx,int cy){bool handled=false;host.OnSurfaceMessage(nullptr,m,k,MAKELPARAM(cx,cy),handled);};
    host.drag_start_pt_={100,100};host.pending_item_drag_=true;
    host.interaction_.selected_paths.insert(L"fixture.txt");
    send(WM_MOUSEMOVE,MK_LBUTTON,105,100);
    check(!host.interaction_.dragging_items,"icon remains pending at 5 DIP");
    send(WM_MOUSEMOVE,MK_LBUTTON,106,100);
    check(host.interaction_.dragging_items,"icon starts at 6 DIP");
    for(int n=0;n<100;++n)send(WM_MOUSEMOVE,MK_LBUTTON,106+n,100+n);
    check(host.interaction_.drag_cursor_pos.x==205 && host.interaction_.drag_cursor_pos.y==199,"icon tracks 100 pointer movements");
    send(WM_KEYDOWN,VK_ESCAPE,0,0);
    check(!host.interaction_.dragging_items&&!host.pending_item_drag_&&!host.interaction_.drop_hint_visible,"Escape clears icon drag");
    return fail + TestWidgets(host);
 }
 static int TestWidgets(DesktopHostSession& host) {
    int fail=0;
    auto check=[&](bool ok,const char* msg){printf("[%s] %s\n",ok?"PASS":"FAIL",msg);if(!ok)++fail;};
    auto send=[&](UINT m,WPARAM k,int cx,int cy){bool handled=false;host.OnSurfaceMessage(nullptr,m,k,MAKELPARAM(cx,cy),handled);};
    auto& cfg=host.state_.settings;
    cfg.dock_enabled=false; cfg.organize_enabled=false;
    cfg.tiles_enabled=true;
    if(!host.overlays_.Initialize({}))return 4;
    const auto warmStart=NowAnimMs();
    check(host.overlays_.PrepareWidgetResources()&&!IsWindowVisible(host.overlays_.OverlayHwnd()),"idle preparation does not display an overlay");
    printf("idle_resources_ms=%.2f\n",NowAnimMs()-warmStart);
    for(int n=0;n<3;++n){double base=NowAnimMs();DwmFlush();printf("idle_flush_ms=%.2f\n",NowAnimMs()-base);}
    host.state_.todos.resize(1000);
    check(host.MakeWidgetDetail(model::TileKind::Battery).todos.empty() &&
          host.MakeWidgetDetail(model::TileKind::Calendar).todos.size()==1000,"only calendar copies the todo list");
    host.state_.todos.clear();
    for(auto kind:{model::TileKind::Battery,model::TileKind::System}){
        model::DesktopTile t;t.kind=kind;t.id="fixture";t.size={1,1};t.free_placed=true;t.x=140;t.y=120;t.w=t.h=110;
        host.state_.tiles={t};
        // Counterbalance warm/cold order within the same process. The first sample primes text.
        const bool compare=GetEnvironmentVariableW(L"PULSE_WIDGET_COMPARE",nullptr,0)>0;
        for(int n=0;n<(compare?13:3);++n){
            if(compare && n>0){
                const bool cold=n%4==1 || n%4==0;
                if(cold) host.overlays_.Dismiss(); // second dismissal explicitly tears down the hidden chain
                printf("mode=%s ",host.overlays_.HasActiveSwapChain()?"reuse":"rebuild");
            }
            send(WM_LBUTTONDOWN,MK_LBUTTON,195,175);
            double startClick=NowAnimMs();send(WM_LBUTTONUP,0,195,175);double dispatch=NowAnimMs()-startClick;
            const double handoff=NowAnimMs()-startClick;
            printf("including_focus_ms=%.2f focused=%d\n",handoff,GetFocus()==host.overlays_.OverlayHwnd());
            check(GetFocus()==host.overlays_.OverlayHwnd(),"widget receives local keyboard focus");
            DwmFlush();double flushed=NowAnimMs()-startClick;
            printf("%s release_handler_ms=%.2f flush_ms=%.2f\n",kind==model::TileKind::Battery?"Battery":"System",dispatch,flushed);
            if(n==1) PostMessageW(host.overlays_.OverlayHwnd(),WM_APP+73,0,0);
            PumpFlow(90);
            check(host.overlays_.WidgetDetailShows(kind)&&IsWindowVisible(host.overlays_.OverlayHwnd()),"widget click opens visible detail");
            host.overlays_.Dismiss();PumpFlow(80);
        }
    }
    if(GetEnvironmentVariableW(L"PULSE_WIDGET_ONLY",nullptr,0)) {
        for(auto kind:{model::TileKind::Clock,model::TileKind::Calendar,model::TileKind::DiskRing,model::TileKind::Countdown,model::TileKind::Weather}) {
            cfg.weather_city=L"北京";
            host.state_.tiles.front().kind=kind;
            host.OpenWidgetDetailForTile(host.state_.tiles.front(),kind,{140,120,110,110});
            PumpFlow(100);
            check(host.overlays_.WidgetDetailShows(kind)&&IsWindowVisible(host.overlays_.OverlayHwnd()),"resized widget detail is visible");
            if (kind==model::TileKind::Calendar) {
                const double begin=NowAnimMs();
                for(int j=0;j<8;++j) host.RefreshWidgetDetail(kind);
                printf("calendar_8_refresh_mean_ms=%.3f\n",(NowAnimMs()-begin)/8.);
                check(host.overlays_.WidgetDetailShows(kind),"calendar survives repeated refreshes");
            }
            host.overlays_.Dismiss();PumpFlow(50);
        }
    }
    if(GetEnvironmentVariableW(L"PULSE_WIDGET_ONLY",nullptr,0)) {
        host.OpenWidgetDetailForTile(host.state_.tiles.front(),model::TileKind::Battery,{140,120,110,110});
        host.overlays_.Dismiss();PumpFlow(80);
        check(!host.overlays_.IsOpen()&&!IsWindowVisible(host.overlays_.OverlayHwnd())&&GetFocus()!=host.overlays_.OverlayHwnd(),
              "immediate dismissal does not reactivate hidden detail");
    }
    printf("warm_detail_surface=%d\n",host.overlays_.HasActiveSwapChain());
    PumpFlow(2200);
    check(!host.overlays_.HasActiveSwapChain()&&!host.overlays_.IsOpen(),"idle releases widget surface");
    host.overlays_.Shutdown();return fail;
 }
};
}
int main(){setvbuf(stdout,nullptr,_IONBF,0);SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);int result=DesktopPreviewHostTestPeer::Run();CoUninitialize();return result;}

