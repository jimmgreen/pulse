#pragma once
#include "ai_assistant_voice.h"
#include "shortcut_page.h"
#include "shortcut_settings.h"
#include "keymap.h"
#include "system_ctx_model.h"
#include "../ui/ai_panel_voice.h"

// Exercise the production popovers without starting a microphone, calling a model,
// applying registry operations, or leaving shortcuts changed in the isolated profile.
static int RunRemainingGlassProbe(AppState& s, const wchar_t* output) {
    if (!s.isolatedTest || !GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR",nullptr,0)) return 2;
    namespace u = pulse::ui;
    std::ofstream log{std::filesystem::path(output)};
    const auto dir = std::filesystem::path(output).parent_path();
    int failures = 0;
    auto check = [&](bool pass, const char* label) {
        log << (pass ? "[PASS] " : "[FAIL] ") << label << std::endl; failures += !pass;
    };
    s.appPrefs.persist=false;
    s.appPrefs.window_effect=L"liquid-glass";
    s.appPrefs.window_glass.rate=0;
    s.appPrefs.background_image=(dir/L"underlay.bmp").wstring();
    s.appPrefs.window_glass.menus=true;
    u::Compositor::SetFrameCopyEnabled(false);
    static thread_local std::vector<D2D1_RECT_F> plates;
    auto client = [&]{ return D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height())); };
    auto paint = [&](u::WindowViewModel& v) {
        auto* dc=s.compositor.Dc(); dc->BeginDraw();
        s.renderer.Render(v,client(),u::MakeTheme(s.darkMode,s.accentColor));
        return SUCCEEDED(dc->EndDraw());
    };
    std::string prefix;
    auto pair = [&](const char* name, u::WindowViewModel v) {
        std::vector<D2D1_RECT_F> drawn;
        const auto file=prefix+"-"+name;
        for (int mode=0;mode<2;++mode) {
            v.window_glass.menus=mode!=0;
            for (int i=0;i<2;++i) {paint(v); if(!i) Sleep(300);}
            plates.clear();
            u::flyout_probe::painted=[](const D2D1_RECT_F& r){plates.push_back(r);};
            const bool rendered=paint(v);
            u::flyout_probe::painted=nullptr;
            check(rendered,"actual window renderer EndDraw");
            if(!mode) check(plates.empty(),"material toggle off does not paint an optical plate");
            else drawn=plates;
            check(s.compositor.SaveSnapshot((dir/(file+(mode?"-glass.png":"-control.png"))).c_str()),"captured actual client framebuffer");
        }
        for(const auto& r:drawn) log<<"plate "<<file<<" "<<r.left<<" "<<r.top<<" "<<r.right<<" "<<r.bottom<<std::endl;
        check(!drawn.empty(),file.c_str());
        return drawn;
    };
    auto click = [&](D2D1_RECT_F button, u::HitTestResult::Region region,int id){
        const int x=static_cast<int>((button.left+button.right)*.5f),y=static_cast<int>((button.top+button.bottom)*.5f);
        auto hit=s.renderer.HitTest(BuildVm(s,false),client(),static_cast<float>(x),static_cast<float>(y));
        const bool ok=button.right>button.left && x>=0 && x<client().right && y>=0 && y<client().bottom && hit.region==region && hit.index==id;
        log<<"hit expected="<<id<<" found="<<hit.index<<" region="<<static_cast<int>(hit.region)<<" x/y="<<x<<"/"<<y<<std::endl;
        if(ok){SendMessageW(s.hwnd,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(x,y)); SendMessageW(s.hwnd,WM_LBUTTONUP,0,MAKELPARAM(x,y));}
        return ok;
    };
    auto key=[&](UINT key,bool ctrl=false,bool shift=false){
        BYTE saved[256]{},keys[256]{};GetKeyboardState(saved);
        keys[VK_CONTROL]=keys[VK_LCONTROL]=ctrl?0x80:0;keys[VK_SHIFT]=keys[VK_LSHIFT]=shift?0x80:0;
        SetKeyboardState(keys);SendMessageW(s.hwnd,WM_KEYDOWN,key,1);SetKeyboardState(saved);
    };
    for(int dip:{1200,780}){
        prefix=std::to_string(dip);
        RECT pos{0,0,static_cast<LONG>(dip*s.scale),static_cast<LONG>(850*s.scale)};
        AdjustWindowRectEx(&pos,static_cast<DWORD>(GetWindowLongPtrW(s.hwnd,GWL_STYLE)),FALSE,static_cast<DWORD>(GetWindowLongPtrW(s.hwnd,GWL_EXSTYLE)));
        SetWindowPos(s.hwnd,nullptr,10,10,pos.right-pos.left,pos.bottom-pos.top,SWP_NOZORDER|SWP_NOACTIVATE);
        RECT actual{};GetClientRect(s.hwnd,&actual);s.compositor.Resize(actual.right,actual.bottom);
        auto layout=[&]{u::fluent::Painter p(&s.compositor);return u::MakeSettingsLayout(BuildVm(s,false),client(),s.scale,s.renderer.TitleBarHeight(),28*s.scale,&p);};
        OpenSettingsTab(s,7);s.settings.SetScroll(0,0);SetFocus(s.hwnd);Render(s);
        const int command=static_cast<int>(app::KeyAction::CopyPath);
        auto recorder=[&]{
            ShortcutsAction(s,u::kScKeyBase+command*4);
            Render(s);
            return s.settings.Shortcuts().View()->pop.kind==u::ShortcutPopView::Record;
        };
        check(recorder(),"real shortcut action opens recorder");
        key(VK_F8);Render(s);
        check(s.settings.Shortcuts().View()->pop.can_save,"recorded F8 can save");
        pair("recorder",BuildVm(s,false));
        check(click(layout().shortcuts.pop_save,u::HitTestResult::SettingsShortcuts,u::kScPopSave),"click actual save target");
        Render(s);
        check(s.settings.Shortcuts().View()->toast_undo,"saving isolated shortcut shows undo");
        pair("undo",BuildVm(s,false));
        check(click(layout().shortcuts.toast_undo,u::HitTestResult::SettingsShortcuts,u::kScToastUndo),"click actual undo target");
        check(app::ActiveKeymap().IsDefault(app::KeyAction::CopyPath),"undo restores production keymap");
        check(recorder(),"reopen recorder");
        key('C',true);Render(s);
        check(s.settings.Shortcuts().View()->pop.level>=2,"existing Ctrl+C enters conflict UI");
        pair("conflict",BuildVm(s,false));
        key(VK_ESCAPE);Render(s);
        check(s.settings.Shortcuts().View()->pop.kind==u::ShortcutPopView::None,"Escape closes conflict without changing binding");
        s.settings.SetScroll(0,0);Render(s);
        check(click(layout().shortcuts.more,u::HitTestResult::SettingsShortcuts,u::kScMore),"more button opens through actual hit");
        Render(s);pair("more",BuildVm(s,false));
        key(VK_ESCAPE);Render(s);check(s.settings.Shortcuts().View()->pop.kind==u::ShortcutPopView::None,"Escape dismisses more menu");
        OpenSettingsTab(s,6);s.settings.SetScroll(0,0);Render(s);
        auto& model=s.settings.SystemCtx();model.SelectScene(0);
        bool queued=false;
        for(int scene=0;scene<5&&!queued;++scene){
            model.SelectScene(scene);
            for(int i=0;i<80;++i){auto v=BuildVm(s,false);if(v.settings_sysctx && !v.settings_sysctx->rows.empty()) break;Sleep(30);}
            auto view=model.View();
            if(view)for(size_t row=0;row<view->rows.size()&&!queued;++row){const auto& r=view->rows[row];if(r.locked||r.read_only||r.depth)continue;
                model.ToggleRow(static_cast<int>(row)); queued=model.View()->pending>0; }
        }
        check(queued,"system menu change is only queued, never applied");
        if(queued){
            Render(s);pair("pending",BuildVm(s,false));
            const auto bar=layout().sysctx;
            check(click(bar.discard,u::HitTestResult::SettingsSysCtx,u::kSysCtxDiscard),"real pending bar discard target");
            check(model.View()->pending==0,"discard removes pending change");
            model.DiscardPending();
        }
        // Leave settings and use a known answer as content; selection is created by
        // the rendered text layout, never by setting a selected/visible flag.
        auto vm=BuildVm(s,false);
        vm.settings_open=false;vm.ai_panel.empty=false;vm.ai_panel.setup=false;
        u::AiBlockView block;block.kind=u::AiBlockKind::Text;block.id=177;block.text=L"Select these words for the file report.";vm.ai_panel.blocks={block};
        auto& ai=s.renderer.AiPanel();ai.SetState(true,u::AiPanelMode::Docked,false);AiVoiceFill(s,vm);
        paint(vm);paint(vm);
        auto find=[&](auto predicate)->POINT{
            auto rect=client();
            for(int y=(std::max)(0L,static_cast<LONG>(rect.top));y<rect.bottom;y+=4)
                for(int x=(std::max)(0L,static_cast<LONG>(rect.left));x<rect.right;x+=4)if(predicate(static_cast<float>(x),static_cast<float>(y)))return {x,y};
            return {-1,-1};
        };
        auto mic=find([&](float x,float y){return ai.HitTest(x,y).part==u::AiPanelPart::MicMenu;});
        check(mic.x>=0,"voice chevron actually hit");
        if(mic.x>=0)AiVoiceActivate(s,ai.HitTest(static_cast<float>(mic.x),static_cast<float>(mic.y)));
        AiVoiceFill(s,vm);check(AiVoiceMenuOpen(s)&&!vm.ai_panel.voice.listening,"actual voice menu opened without recording");
        pair("voice",vm);
        auto pause=find([&](float x,float y){return ai.HitTest(x,y).part==u::AiPanelPart::VoicePause;});
        check(pause.x>=0,"voice option is hit inside visible menu");
        check(AiVoiceEscape(s)&&!AiVoiceMenuOpen(s),"Escape dismisses voice menu");
        vm.ai_panel.voice = {}; // BuildVm starts with a fresh voice view each production frame.
        AiVoiceFill(s,vm);paint(vm);Sleep(300);paint(vm);
        check(!vm.ai_panel.voice.menu && find([&](float x,float y){return ai.HitTest(x,y).part==u::AiPanelPart::VoicePause;}).x<0,
              "dismissed voice options no longer paint or hit");
        auto word=find([&](float x,float y){return ai.OverText(x,y);});
        check(word.x>=0,"real selectable glyph hit");
        if(word.x>=0){
            check(ai.BeginSelect(static_cast<float>(word.x),static_cast<float>(word.y),2,false),"double-click starts actual word selection");
            ai.EndSelect();paint(vm);
            check(ai.HasSelection()&&!ai.SelectionText(false).empty(),"selection contains actual text");
            const auto selection_plates=pair("selection",vm);
            check(selection_plates.size()==1,"selection toolbar is the only optical plate left");
            check(find([&](float x,float y){return ai.HitTest(x,y).part==u::AiPanelPart::SelQuote;}).x>=0,"quote hit on visible selection mini toolbar");
            ai.ClearSelection();paint(vm);
            check(!ai.HasSelection() && find([&](float x,float y){return ai.HitTest(x,y).part==u::AiPanelPart::SelQuote;}).x<0,
                  "selection and mini toolbar close and no longer hit");
        }
        ai.SetState(false,u::AiPanelMode::Docked,false);
    }
    log<<"failures="<<failures<<std::endl;return failures?1:0;
}
