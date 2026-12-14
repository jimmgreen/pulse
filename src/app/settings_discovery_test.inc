// Isolated settings probe, invoked through PULSE_TEST_SETTINGS_SEARCH.
static int RunSettingsDiscoveryTest(pulse::AppState& s, const wchar_t* output) {
    using namespace pulse;
    using I = l10n::StringId;
    using H = ui::HitTestResult;
    using A = ui::HubAction;
    using M = ui::HubMode;
    const auto base = std::filesystem::path(output).parent_path();
    std::ofstream log{std::filesystem::path(output)};
    int failures = 0;
    auto check = [&](bool ok, const char* text) {
        log << (ok ? "[PASS] " : "[FAIL] ") << text << std::endl;
        if (!ok) ++failures;
        return ok;
    };
    if (!check(s.isolatedTest && GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR",nullptr,0),
               "isolated app and preferences required")) return 1;
    const auto language = s.appPrefs.language;
    // A hook-only build can load the local profile on startup even though
    // --test-instance disables writes. Exercise known values in memory.
    app::AppPrefs fixture;
    fixture.launch_on_startup = true; // Enable the start-in-tray result without writing to Windows.
    if (!check(!s.appPrefs.persist && s.appPrefs.FromJson(fixture.ToJson()),
               "fixture uses known initial preferences with persistence disabled")) return 1;
    l10n::SetLanguage(L"zh-CN");
    auto viewport = [&](int w,int h,float scale) {
        s.compositor.Resize(w,h);
        s.scale = scale;
        s.compositor.RecreateTextFormats(scale);
        s.renderer.SetScale(scale);
    };
    viewport(1366,850,1.0f);
    const auto window = [&] {
        return D2D1::RectF(0,0,static_cast<float>(s.compositor.Width()),static_cast<float>(s.compositor.Height()));
    };
    const auto layout = [&](const ui::WindowViewModel& vm) {
        ui::fluent::Painter painter(&s.compositor);
        painter.SetScale(s.scale);
        return ui::MakeSettingsLayout(vm,window(),s.scale,s.renderer.TitleBarHeight(),s.renderer.StatusHeightDip()*s.scale,&painter);
    };
    auto shot = [&](const wchar_t* name,bool dark=false) {
        auto vm = BuildVm(s,false);
        vm.dark = dark;
        vm.backdrop_enabled = false;
        s.renderer.UpdateTabLayout(vm,window().right);
        auto* dc = s.compositor.Dc();
        dc->BeginDraw();
        s.renderer.Render(vm,window(),ui::MakeTheme(dark,s.accentColor));
        check(SUCCEEDED(dc->EndDraw()),"settings render on actual Direct2D target");
        check(s.compositor.SaveSnapshot((base/name).c_str()),"saved native screenshot");
    };
    auto press = [&](A op,int id=0) {
        const auto vm = BuildVm(s,false);
        const auto lay = layout(vm);
        const int key = ui::HubKey(op,id);
        for (const auto& button : lay.hub.buttons) {
            if (button.key != key) continue;
            const auto& r = button.bounds;
            const float x = op == A::Reveal ? r.left+18*s.scale : (r.left+r.right)*0.5f;
            const auto hit = s.renderer.HitTest(vm,window(),x,(r.top+r.bottom)*0.5f);
            if (hit.region != H::SettingsHub || hit.index != key) {
                log << "expected=" << key << " hit=" << hit.region << "/" << hit.index << std::endl;
                return false;
            }
            return HandleSettingsControl(s,hit);
        }
        log << "missing control " << key << std::endl;
        return false;
    };
    auto search = [&](const wchar_t* query) {
        StartSettingsSearch(s);
        SetWindowTextW(s.hwndSettingsSearchEdit,query);
        SetFocus(s.hwnd);
    };
    OpenSettingsTab(s,ui::kSettingsHome);
    auto home = BuildVm(s,false);
    check(home.settings_open && home.settings_hub.mode==M::Home && home.settings_hub.pinned_count==6,
          "settings home is a real settings tab with six suggested shortcuts");
    shot(L"home.png");
    StartSettingsSearch(s);
    const auto suggestions = layout(BuildVm(s,false));
    const auto find = std::find_if(suggestions.hub.buttons.begin(), suggestions.hub.buttons.end(),
        [](const auto& entry) { return ui::HubOperation(entry.key) == A::Find; });
    if (check(find != suggestions.hub.buttons.end(),"focus offers search hints")) {
        shot(L"suggestions.png");
        const auto& r = find->bounds;
        const auto point = MAKELPARAM(static_cast<int>((r.left+r.right)*0.5f),static_cast<int>((r.top+r.bottom)*0.5f));
        SendMessageW(s.hwnd,WM_LBUTTONDOWN,MK_LBUTTON,point);
        SendMessageW(s.hwnd,WM_LBUTTONUP,0,point);
        const auto after = BuildVm(s,false);
        check(after.settings_hub.mode==M::Results && !after.settings_hub.items.empty() &&
            after.settings_hub.items.front().id==ui::HubId(find->key) && GetFocus()==s.hwndSettingsSearchEdit,
            "clicking a suggestion fills the editor and opens its results");
    }
    SendMessageW(s.hwndSettingsSearchEdit,WM_KEYDOWN,VK_ESCAPE,0);
    for (auto [width,height,scale] : {std::tuple{1366,768,1.0f},std::tuple{620,800,1.0f},
                                    std::tuple{1344,960,1.5f},std::tuple{1000,780,1.25f}}) {
        viewport(width,height,scale);
        const auto vm = BuildVm(s,false);
        const auto lay = layout(vm);
        bool nav = true;
        for (int page : ui::kSettingsNavOrder) {
            const auto& row = lay.nav_row[page];
            const auto hit = s.renderer.HitTest(vm,window(),(row.left+row.right)/2,(row.top+row.bottom)/2);
            nav &= hit.region==H::SettingsNav && hit.index==page && row.bottom <= lay.body.bottom;
        }
        check(nav,"all settings categories reachable at this size and scale");
        check(lay.search_box.bottom<=lay.content.top && lay.hub.tiles.size()==4 &&
              lay.hub.lines.size()>=6 && lay.hub.lines.front().bounds.bottom<=lay.hub.scenes.top,
              "sticky search and home sections do not overlap");
        if (width==620) shot(L"narrow.png");
        if (width==1344) { l10n::SetLanguage(L"en-US"); shot(L"english-150.png",true); }
        if (width==1000) { l10n::SetLanguage(L"zh-TW"); shot(L"traditional-125.png"); }
    }
    viewport(1366,850,1.0f);
    l10n::SetLanguage(L"zh-CN");
    const int hidden=static_cast<int>(I::SettingsShowHidden);
    const bool original = s.appPrefs.show_hidden_files;
    const auto hover = s.hoverRegion, index = s.hoverControlIndex;
    s.hoverRegion = H::SettingsHub;
    s.hoverControlIndex = ui::HubKey(A::Pin,hidden);
    check(TooltipForHover(s)==l10n::Get(I::SettingsHubUnpin),"pin tooltip reads current state without rebuilding the view");
    s.hoverRegion = hover;
    s.hoverControlIndex = index;
    check(press(A::Control,hidden) && s.appPrefs.show_hidden_files!=original,"home switch changes real preference");
    shot(L"home-modified.png",true);
    check(press(A::Recent) && BuildVm(s,false).settings_hub.mode==M::Recent,"recent modifications open from home");
    check(press(A::Restore,hidden) && s.appPrefs.show_hidden_files==original,"history restores previous preference");
    check(press(A::Back) && press(A::Scenes) && BuildVm(s,false).settings_hub.mode==M::Scenes,"back to home and all scenes");
    shot(L"scenes.png");
    check(press(A::Scene,0) && BuildVm(s,false).settings_hub.items.size()>=7,"scene contains related settings");
    shot(L"browse.png");
    check(press(A::Reveal,hidden) && s.settings.page()==9 && s.settingsSearchTarget==hidden,"scene jumps to native file list setting");
    shot(L"file-list.png");
    const auto file_vm = BuildVm(s,false);
    const auto file_layout = layout(file_vm);
    const auto row = file_layout.hidden_files_row;
    // Use the renderer's measured destination, including any rows above it
    // that wrapped with the active font, just like the visible focus marker.
    const float mark = file_layout.content_origin + 20*s.scale +
        s.renderer.SettingsDestinationOffset(file_vm,hidden,window().right,window().bottom);
    const float cx = row.right-40*s.scale, cy = mark+(row.bottom-row.top)*0.5f;
    const auto real_hit = s.renderer.HitTest(file_vm,window(),cx,cy);
    log << "file list " << cx << "," << cy << " scroll=" << file_vm.settings_scroll << " hit="
        << real_hit.region << "/" << real_hit.index << " ";
    check(real_hit.region==H::SettingsToggle && real_hit.index==5,"original row hits the hidden files switch");
    const auto click = MAKELPARAM(static_cast<int>(cx),static_cast<int>(cy));
    SendMessageW(s.hwnd,WM_LBUTTONDOWN,MK_LBUTTON,click);
    check(s.buttonPress.active && s.buttonPress.hit.index==5,"mouse down captures the original control");
    SendMessageW(s.hwnd,WM_LBUTTONUP,0,click);
    check(s.appPrefs.show_hidden_files!=original,"original file list control changes the same preference");
    check(press(A::Back) && BuildVm(s,false).settings_hub.mode==M::Scene,"return to scene");
    app::SelectSettingsPlace(s,ui::kSettingsRecent);
    check(press(A::Restore,hidden) && s.appPrefs.show_hidden_files==original,
          "recent changes can undo a change from an original category page");
    app::SelectSettingsPlace(s,ui::kSettingsHome);
    const auto drag_point = [](float x,float y) {
        return MAKELPARAM(static_cast<int>(std::lround(x)),static_cast<int>(std::lround(y)));
    };
    const auto begin_drag = [&](int from,int to,bool grip) {
        const auto lay = layout(BuildVm(s,false));
        if (from < 0 || to < 0 || (std::max)(from,to) >= static_cast<int>(lay.hub.lines.size())) return LPARAM{};
        const auto& src = lay.hub.lines[from].bounds;
        const auto& dst = lay.hub.lines[to].bounds;
        const float x = src.left + (grip ? 19 : 104)*s.scale;
        const float y = (src.top+src.bottom)*0.5f;
        const auto end = drag_point(x,(dst.top+dst.bottom)*0.5f);
        SendMessageW(s.hwnd,WM_LBUTTONDOWN,MK_LBUTTON,drag_point(x,y));
        SendMessageW(s.hwnd,WM_MOUSEMOVE,MK_LBUTTON,drag_point(x,y+1));
        check(GetCapture()==s.hwnd && s.settings.menu_drag_item()>=app::kPinnedSettingDragBase &&
              !s.settings.menu_drag_live(),"pin reuses menu drag threshold and capture");
        SendMessageW(s.hwnd,WM_MOUSEMOVE,MK_LBUTTON,end);
        return end;
    };
    auto& draft = s.settingsDiscovery.draft;
    check(press(A::Customize),"open editor for drag");
    const auto drag_to = begin_drag(2,1,true);
    check(s.settings.menu_drag_live() && layout(BuildVm(s,false)).hub.drag_slot==1 &&
          draft.size()==6 && draft[2]==hidden,"drag previews the gap without changing the draft");
    shot(L"drag.png");
    SendMessageW(s.hwnd,WM_LBUTTONUP,0,drag_to);
    check(GetCapture()!=s.hwnd && draft.size()==6 && draft[1]==hidden && press(A::Done),"custom order saved");
    home=BuildVm(s,false);
    check(home.settings_hub.items.size()>=2 && home.settings_hub.items[1].id==hidden,"pinned order updates");
    check(press(A::Customize),"open pin editor");
    shot(L"edit.png");
    const auto saved_order = draft;
    const auto old_prefs = s.appPrefs.settings_discovery;
    const auto stationary = begin_drag(0,0,false);
    SendMessageW(s.hwnd,WM_LBUTTONUP,0,stationary);
    check(draft==saved_order && s.settingsDiscovery.editing,"plain click does not reorder or unpin");
    begin_drag(1,5,false);
    SendMessageW(s.hwnd,WM_KEYDOWN,VK_ESCAPE,0);
    check(draft==saved_order && s.settingsDiscovery.editing && GetCapture()!=s.hwnd &&
          s.settings.menu_drag_item()<0,"Escape only cancels the drag");
    begin_drag(1,5,true);
    if (GetCapture()==s.hwnd) ReleaseCapture();
    check(draft==saved_order && s.settings.menu_drag_item()<0,"capture loss cancels the drag");
    const auto down = begin_drag(1,5,false);
    SendMessageW(s.hwnd,WM_LBUTTONUP,0,down);
    check(draft.size()==6 && draft.back()==hidden && s.appPrefs.settings_discovery==old_prefs,
          "whole-row drag to last changes only the draft");
    const auto up = begin_drag(5,0,true);
    SendMessageW(s.hwnd,WM_LBUTTONUP,0,up);
    check(draft.size()==6 && draft.front()==hidden,"drag to first slot");
    search(L"显示隐藏文件");
    const auto filtered = layout(BuildVm(s,false));
    check(!filtered.hub.lines.empty() && std::none_of(filtered.hub.buttons.begin(),filtered.hub.buttons.end(),
        [](const auto& b) { return ui::HubOperation(b.key)==A::Drag; }),"filtered editor cannot reorder invisible items");
    search(L"");
    check(press(A::Cancel) && press(A::Customize) && draft==saved_order,"cancel discards the reordered draft");
    const auto candidates = BuildVm(s,false).settings_hub.items;
    for (const auto& item : candidates) {
        if (draft.size()>=22) break;
        if (item.pinned) continue;
        H add;
        add.region=H::SettingsHub;
        add.index=ui::HubKey(A::Pin,item.id);
        HandleSettingsControl(s,add);
    }
    viewport(960,740,1.25f);
    const auto scroll_layout = layout(BuildVm(s,false));
    const auto moving = draft.empty() ? -1 : draft.front();
    begin_drag(0,1,true);
    const auto edge = drag_point(scroll_layout.hub.card.left+20*s.scale,scroll_layout.content.bottom-4*s.scale);
    SendMessageW(s.hwnd,WM_MOUSEMOVE,MK_LBUTTON,edge);
    const auto deadline = GetTickCount64()+2000;
    while (s.settings.scroll()<140 && GetTickCount64()<deadline) {
        MSG timer{};
        if (PeekMessageW(&timer,s.hwnd,WM_TIMER,WM_TIMER,PM_REMOVE)) DispatchMessageW(&timer);
        else Sleep(5);
    }
    const int landing = layout(BuildVm(s,false)).hub.drag_slot;
    check(s.settings.scroll()>=140 && landing>1,"stationary pointer scrolls a long pinned list at 125 percent");
    shot(L"drag-scroll.png",true);
    SendMessageW(s.hwnd,WM_LBUTTONUP,0,edge);
    check(landing>=0 && landing<static_cast<int>(draft.size()) && draft[landing]==moving,
          "drop matches the preview after edge scrolling");
    s.settings.SetScroll(0,0);
    viewport(1366,850,1.0f);
    check(press(A::Cancel) && press(A::Customize) && draft==saved_order,"cancel after scrolling keeps the saved order");
    check(press(A::Pin,hidden) && press(A::Cancel) && BuildVm(s,false).settings_hub.pinned_count==6,
          "cancel keeps original home order");
    struct QueryCase { const wchar_t* query; I title; };
    const QueryCase queries[] = {
        {L"开机启动",I::SettingsLaunch},{L"双击 Ctrl",I::GlobalSearchDoubleCtrl},{L"删除确认",I::SettingsConfirmDelete},
        {L"关闭到托盘",I::SettingsKeepRunning},{L"多排标签",I::SettingsTabLayout},{L"竖排标签",I::SettingsVerticalTabs},
        {L"空格预览",I::PreviewTrigger},{L"最近文件",I::SettingsRecentItems},{L"悬停选中",I::SettingsHoverSelect},
        {L"窗口间距",I::SettingsArrangeGap},{L"Win+E",I::SettingsWinE},{L"开机自启",I::SettingsLaunch},
        {L"双击Ctrl",I::GlobalSearchDoubleCtrl},{L"kaijiziqi",I::SettingsLaunch},{L"ycwj",I::SettingsShowHidden},
    };
    for (const auto& test : queries) {
        search(test.query);
        const auto vm=BuildVm(s,false);
        log << "expected id=" << static_cast<int>(test.title) << " actual="
            << (vm.settings_hub.items.empty() ? 0 : vm.settings_hub.items.front().id) << " ";
        check(!vm.settings_hub.items.empty() && vm.settings_hub.items.front().id==static_cast<int>(test.title),
              "spoken name resolves to expected first result");
        if (test.title==I::SettingsArrangeGap) check(vm.settings_hub.items.size()==1,"window gap excludes other tab settings");
    }
    search(L"托盘");
    shot(L"search.png");
    const auto hits = BuildVm(s,false).settings_hub.items;
    if (check(hits.size()>1,"multiple tray settings")) {
        s.settingsSearchSelected = 1;
        OpenSettingsSearchResult(s,1);
        check(s.settingsSearchQuery.empty() && s.settingsSearchTarget==hits[1].id,"search opens selected destination");
        shot(L"target.png");
        check(press(A::Back) && s.settingsSearchQuery==L"托盘" && s.settingsSearchSelected==1,"back restores query and focus row");
    }
    search(L"悬停选中");
    check(press(A::Reveal,static_cast<int>(I::SettingsClickOpen)) && s.settings.page()==9,
          "disabled hover selection links to its real prerequisite");
    search(L"悬停选中");
    OpenSettingsSearchResult(s,0);
    check(s.settingsSearchTarget==static_cast<int>(I::SettingsClickOpen),"Enter and mouse open the same prerequisite");
    search(L"显示隐藏文件");
    check(press(A::Control,hidden) && s.appPrefs.show_hidden_files!=original,"result changes real preference");
    check(press(A::Pin,hidden),"pin toggle on search result");
    app::SelectSettingsPlace(s,ui::kSettingsChanged);
    shot(L"changed.png");
    check(press(A::Reset,hidden) && s.appPrefs.show_hidden_files==original,"reset from modified list");
    app::AppPrefs loaded;
    check(loaded.FromJson(s.appPrefs.ToJson()) && loaded.settings_discovery==s.appPrefs.settings_discovery &&
          loaded.settings_discovery.size()>1,"pins and numeric history round trip in real app preferences");
    search(L"__not-a-setting__");
    check(BuildVm(s,false).settings_hub.items.empty(),"no false match");
    shot(L"empty.png");
    check(press(A::Scenes) && BuildVm(s,false).settings_hub.mode==M::Scenes,"no-match recovery by task");
    check(press(A::Back) && s.settingsSearchQuery==L"__not-a-setting__","back restores the unsuccessful search");
    check(press(A::Find,static_cast<int>(I::SettingsLaunch)) && s.settingsSearchQuery==l10n::Get(I::SettingsLaunch),
          "no-match screen offers a working alternative query");
    app::SelectSettingsPlace(s,ui::kSettingsHome);
    check(BuildVm(s,false).settings_hub.pinned_count==5,"navigating away clears query and retains pins");

    // Verify that the existing title-button drag still uses its own slots
    // after the pin editor releases the shared gesture controller.
    OpenSettingsTab(s,ui::kSettingsPageUiLayout);
    const auto title_vm = BuildVm(s,false);
    const float first = s.renderer.SettingsTitleRowTop(title_vm,window(),0);
    const float second = s.renderer.SettingsTitleRowTop(title_vm,window(),1);
    if (check(second>first,"title buttons retain their native drag layout")) {
        s.settings.BeginMenuDrag(kSettingsTitleDragBase,first+12,12);
        s.settings.MenuDragMove(second+12);
        const auto preview = BuildVm(s,false);
        check(preview.settings_uil_title_drag==0 && preview.settings_hub.drag_held<0 &&
            s.renderer.SettingsTitleDropSlot(preview,window())==1,"title-button and pinned-setting drags are independent");
        s.settings.EndMenuDrag();
    }
    l10n::SetLanguage(language);
    log << "failures=" << failures << std::endl;
    return failures ? 1 : 0;
}
