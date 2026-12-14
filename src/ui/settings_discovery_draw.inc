// DrawSettings: both the header and the cards use the hit-test layout.
{
    const auto& h = lay.hub;
    const auto& hub = vm.settings_hub;
    using A = HubAction;
    using M = HubMode;
    using Id = l10n::StringId;
    using Align = fluent::HorizontalAlignment;
    const auto mode = hub.mode;
    const float u = scale_;
    const auto ink = glass_mode ? GlassAccentInk(theme.accent, dark_ui) : theme.accent;
    const auto muted = theme.text_secondary;
    const auto label = [&](Id id) { return l10n::Get(id); };
    const auto hot = [&](A op,int id=0) { return IsHovered(vm,HitTestResult::SettingsHub,HubKey(op,id)); };
    const auto box = [](const D2D1_RECT_F& r) { return r.right>r.left && r.bottom>r.top; };
    auto rect_at = [u](float x,float y,float w,float height) {
        return D2D1::RectF(x,y,x+w*u,y+height*u);
    };
    auto fill = [&](const D2D1_RECT_F& r, D2D1_COLOR_F color, float radius=9.0f) {
        if (!box(r)) return;
        MakeBrush(dc,color,brFillInput_);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r,radius*u,radius*u),brFillInput_.get());
    };
    auto card = [&](const D2D1_RECT_F& r) {
        if (!box(r)) return;
        fill(r, theme.surface_card, 11);
        MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r,11*u,11*u),brStrokeDivider_.get(),1.0f);
    };
    auto glyph = [&](const D2D1_RECT_F& r, const wchar_t* symbol, D2D1_COLOR_F color, bool hover=false) {
        if (!box(r)) return;
        if (hover) fill(r,theme.fill_hover,6);
        DrawIconText(r.left, r.top, r.right-r.left, r.bottom-r.top, symbol, L"", color, 0.84f);
    };
    auto text = [&](const std::wstring& str, D2D1_RECT_F r, D2D1_COLOR_F color, int style=0, Align align=Align::Left) {
        if (!box(r) || str.empty()) return;
        IDWriteTextFormat* format = style == 1 ? compositor_->SmallFormat() :
            style == 2 ? compositor_->HeaderFormat() : style == 3 ? compositor_->TabActiveFormat() : compositor_->TextFormat();
        painter_.DrawText(str,r,format,color,align);
    };
    auto link = [&](D2D1_RECT_F r,Id id,A op,bool primary=false) {
        if (!box(r)) return;
        if (primary || hot(op)) fill(r,primary ? theme.accent : theme.fill_hover,7);
        text(label(id),r,primary ? D2D1::ColorF(0xffffff) : ink,0,Align::Center);
    };
    if (main_search) {
        if (!compact_nav) {
            auto title_bounds = h.header;
            title_bounds.right = h.theme.left;
            text(label(Id::Settings),title_bounds,theme.text,2);
            glyph(h.theme,dark_ui ? L"\xE706" : L"\xE708",muted,hot(A::LightDark));
        }
        glyph(h.back,L"\xE72B",hub.back_label.empty() || mode == M::Edit ? theme.text_disabled : muted,hot(A::Back));
        glyph(h.forward,L"\xE72A",!hub.forward || mode == M::Edit ? theme.text_disabled : muted,hot(A::Forward));
    } else if (box(h.back)) {
        if (!hub.back_label.empty()) {
            auto back = h.back;
            glyph(rect_at(back.left,back.top,30,32),L"\xE72B",ink,hot(A::Back));
            back.left += 32*u;
            text(label(Id::SettingsHubReturn) + L"  " + hub.back_label,back,ink);
        }
        if (hub.forward) glyph(h.forward,L"\xE72A",muted,hot(A::Forward));
    }
    if (mode != M::None) {
        SettingsContentClip hub_clip(dc, lay);
        dc->PushAxisAlignedClip(lay.content,D2D1_ANTIALIAS_MODE_ALIASED);
        const bool home = mode == M::Home;
        const bool edit = mode == M::Edit;
        const bool results = mode == M::Results;
        const bool history = mode == M::Recent;
        const bool narrow_hub = HubSearchBox(lay.content,u).right-HubSearchBox(lay.content,u).left < 570*u;
        static constexpr Id scene_title[] = {Id::SettingsHubBrowse, Id::SettingsHubTabs, Id::SettingsHubFind,
            Id::SettingsHubSave, Id::SettingsHubExplorer, Id::SettingsHubPrivacy, Id::SettingsHubTray,
            Id::SettingsHubSimple, Id::SettingsHubPreview, Id::SettingsHubSort};
        static constexpr Id scene_hint[] = {Id::SettingsHubBrowseHint, Id::SettingsHubTabsHint, Id::SettingsHubFindHint,
            Id::SettingsHubSaveHint, Id::SettingsHubExplorerHint, Id::SettingsHubPrivacyHint, Id::SettingsHubTrayHint,
            Id::SettingsHubSimpleHint, Id::SettingsHubPreviewHint, Id::SettingsHubSortHint};
        auto heading = [&](const D2D1_RECT_F& r, Id title_id, Id button_id, A action) {
            if (!box(r)) return;
            const auto button = D2D1::RectF(r.right-112*u,r.top,r.right,r.bottom);
            text(label(title_id), D2D1::RectF(r.left,r.top,button.left,r.bottom),theme.text,2);
            if (hot(action)) fill(button,theme.fill_hover,7);
            auto bt = button;
            bt.right -= 19*u;
            text(label(button_id),bt,ink,1,Align::Right);
            glyph(rect_at(bt.right,bt.top,18,32),action == A::Customize ? L"\xE70F" : L"\xE76C",ink);
        };
        if (home) {
            heading(h.quick,Id::SettingsHubQuick,Id::SettingsHubCustomize,A::Customize);
            heading(h.scenes,Id::SettingsHubScenes,Id::SettingsHubMoreScenes,A::Scenes);
            heading(h.recent,Id::SettingsHubRecent,Id::SettingsHubMore,A::Recent);
        } else {
            auto name = h.title;
            auto sub = name;
            name.bottom = name.top+31*u;
            sub.top = name.bottom;
            std::wstring main_text, hint;
            if (edit) {
                main_text = label(Id::SettingsHubEdit);
                if (!narrow_hub) name.right = h.tertiary.left-8*u;
                if (!narrow_hub && name.right-name.left > 320*u) {
                    sub.right = name.right;
                    sub.top -= 4*u;
                    sub.bottom += 2*u;
                    hint = label(Id::SettingsHubEditHint);
                }
                link(h.tertiary,Id::SettingsHubResetPins,A::Suggested);
                link(h.secondary,Id::Cancel,A::Cancel);
                link(h.primary,Id::Save,A::Done,true);
            } else if (mode == M::Scene && hub.scene >= 0 && hub.scene < 10) {
                main_text = label(scene_title[hub.scene]);
                hint = label(scene_hint[hub.scene]);
                DrawSettingsSceneArt(dc,brFillInput_.get(),rect_at(name.left,name.top,61,54),hub.scene);
                name.left += 72*u;
                sub.left = name.left;
                link(h.primary,Id::SettingsHubMoreScenes,A::Scenes);
            } else if (mode == M::Scenes) {
                main_text = label(Id::SettingsHubScenes);
            } else if (results) {
                main_text = label(Id::SettingsHubSearchResults) + L"  ·  " + std::to_wstring(hub.items.size());
                hint = label(hub.items.empty() ? Id::SettingsHubSearchHint : Id::SettingsHubResultHint);
            } else if (history) {
                main_text = label(Id::SettingsHubRecent);
                hint = label(Id::SettingsHubHistoryHint);
            } else {
                main_text = label(Id::SettingsHubChanged) + L"  ·  " + std::to_wstring(hub.changed);
                hint = label(Id::SettingsHubChangedHint);
                link(h.primary,hub.undo_defaults ? Id::SettingsHubRestoreBatch : Id::SettingsHubResetAll,
                     hub.undo_defaults ? A::UndoAll : A::ResetAll);
            }
            if (box(h.primary) && !narrow_hub && !edit) name.right = sub.right = h.primary.left-8*u;
            text(main_text,name,theme.text,2);
            text(hint,sub,muted,1);
        }
        card(h.card);
        if (edit && box(h.pinned)) text(label(Id::SettingsHubPinned),h.pinned,muted,3);
        if (box(h.available)) {
            if (edit) {
                auto caption = h.available;
                caption.bottom = caption.top;
                caption.top -= 37*u;
                text(label(Id::SettingsHubAvailable),caption,muted,3);
            }
            card(h.available);
            if ((home || history) && static_cast<int>(hub.items.size()) == hub.pinned_count)
                text(label(Id::SettingsHubEmptyRecent),h.available,muted,1,Align::Center);
        }
        if (box(h.empty)) {
            card(h.empty);
            text(label(home ? Id::SettingsHubEmptyQuick : mode == M::Changed ? Id::SettingsHubEmptyChanged :
                Id::SettingsNoMatches),h.empty,muted,0,Align::Center);
            if (box(lay.search_empty_clear)) {
                fluent::ButtonSpec clear;
                clear.bounds = lay.search_empty_clear;
                const auto clear_text = label(Id::Clear);
                clear.text = clear_text;
                clear.state.hovered = IsHovered(vm,HitTestResult::SettingsSearchClear);
                painter_.DrawButton(clear);
                if (results) link(h.primary,Id::SettingsHubScenes,A::Scenes);
            }
        }
        for (int i = 0; i < static_cast<int>(h.tiles.size()); ++i) {
            const auto& tile = h.tiles[i];
            if (tile.bottom < lay.content.top || tile.top > lay.content.bottom) continue;
            const bool over = hot(A::Scene,i);
            static constexpr UINT32 colors[] = {0xF8AE31,0x529AFF,0x9569F9,0x15BCA8,0x5386E6,
                                                0x419685,0x9671DA,0x6C86BD,0x4284AE,0xDE8750};
            card(tile);
            fill(tile,D2D1::ColorF(colors[i],over ? 0.18f : dark_ui ? 0.12f : 0.09f),11);
            const bool low = tile.bottom-tile.top < 120*u;
            DrawSettingsSceneArt(dc,brFillInput_.get(),rect_at(tile.left+10*u,tile.top+7*u,low ? 52.0f : 64.0f,low ? 46.0f : 57.0f),i);
            glyph(rect_at(tile.right-38*u,tile.top+8*u,28,28),L"\xE72A",over ? ink : muted);
            const float x = tile.left+15*u;
            text(label(scene_title[i]),D2D1::RectF(x,tile.bottom-59*u,tile.right-8*u,tile.bottom-33*u),theme.text,3);
            text(label(scene_hint[i]),D2D1::RectF(x,tile.bottom-34*u,tile.right-8*u,tile.bottom-8*u),muted,1);
        }
        if (box(h.drag_gap)) {
            const auto& gap = h.drag_gap;
            const float y = h.drag_slot > hub.drag_held ? gap.bottom-u : gap.top+u;
            fill(D2D1::RectF(gap.left+8*u,y-u,gap.right-8*u,y+u),ink,1);
        }
        for (const auto& line : h.lines) {
            const auto& item = hub.items[line.index];
            const auto& r = line.bounds;
            if (r.bottom <= lay.content.top || r.top >= lay.content.bottom) continue;
            const int id = item.id;
            const bool quick = home && line.index < hub.pinned_count;
            const bool log = history || (home && !quick);
            const bool selected = results && vm.settings_search_selected == line.index;
            const bool draggable = edit && item.pinned && hub.pinned_count > 1 && vm.settings_search_query.empty();
            const bool held = draggable && line.index == hub.drag_held;
            const bool over = hub.drag_held < 0 && (draggable ? hot(A::Drag,id) :
                hot(A::Reveal,item.prerequisite && !log ? item.prerequisite : id));
            const float mid = (r.top+r.bottom)/2;
            if (held) {
                const auto surface = D2D1::RectF(r.left+2*u,r.top+2*u,r.right-2*u,r.bottom-2*u);
                fill(D2D1::RectF(surface.left-u,surface.top+3*u,surface.right+u,surface.bottom+6*u),
                     D2D1::ColorF(0x142238,dark_ui ? 0.32f : 0.16f),7);
                fill(surface,WithAlpha(theme.surface_card,1.0f),7);
                MakeBrush(dc,ink,brStrokeDivider_);
                dc->DrawRoundedRectangle(D2D1::RoundedRect(surface,7*u,7*u),brStrokeDivider_.get(),u);
            } else if (selected || over) {
                fill(D2D1::RectF(r.left+2*u,r.top+2*u,r.right-2*u,r.bottom-2*u),
                    selected ? WithAlpha(theme.accent,0.12f) : theme.fill_hover,8);
            }
            if (selected) fill(rect_at(r.left,mid-17*u,3,34),theme.accent,1.5f);
            if (!line.first && !held) {
                MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
                FillRect(dc,brStrokeDivider_.get(),r.left+14*u,r.top,r.right-r.left-28*u,1);
            }
            if (quick && r.left > h.card.left+1) {
                MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
                FillRect(dc,brStrokeDivider_.get(),r.left,r.top+8*u,1,r.bottom-r.top-16*u);
            }
            float right = r.right-14*u;
            for (const auto& b : {line.pin,line.reset,line.control})
                if (box(b)) right = (std::min)(right,b.left-6*u);
            float x = r.left+14*u;
            if (draggable) {
                for (int col = 0; col < 2; ++col) for (int dot = -1; dot <= 1; ++dot) {
                    const float gx = x + (4.0f+col*3.5f)*u, gy = mid+dot*4.5f*u;
                    fill(D2D1::RectF(gx-1.1f*u,gy-1.1f*u,gx+1.1f*u,gy+1.1f*u),held || over ? ink : muted,1.1f);
                }
                x += 21*u;
            }
            const bool show_icon = quick ? right-x > 196*u : !narrow_hub;
            if (show_icon) {
                const auto item_id = static_cast<Id>(id);
                const wchar_t* symbol = L"\xE713";
                auto tint = ink;
                switch (item_id) {
                case Id::SettingsLaunch: symbol=L"\xE7E8";break;
                case Id::SettingsKeepRunning: symbol=L"\xE74E";tint=D2D1::ColorF(0x448BDE);break;
                case Id::SettingsShowHidden: symbol=L"\xE7B3";tint=D2D1::ColorF(0x14A491);break;
                case Id::SettingsConfirmDelete: symbol=L"\xE74D";tint=D2D1::ColorF(0xDE8735);break;
                case Id::GlobalSearchDoubleCtrl: symbol=L"\xE765";break;
                case Id::PreviewTrigger: symbol=L"\xE8B2";tint=D2D1::ColorF(0x448BDE);break;
                case Id::SettingsTabLayout: case Id::SettingsNewTabOpen: symbol=L"\xE8FD";break;
                case Id::SettingsRowHeight: case Id::SettingsItemCheckboxes: symbol=L"\xEA37";break;
                default: break;
                }
                const float size = quick ? 34.0f : 22.0f;
                const auto tile = rect_at(x,mid-size*0.5f*u,size,size);
                if (quick) fill(tile,WithAlpha(tint,dark_ui ? 0.22f : 0.11f));
                glyph(tile,symbol,quick ? tint : muted);
                x = tile.right+(quick ? 12 : 9)*u;
            }
            if (log) {
                const float time_w = (right-x > 480*u ? 108 : 0)*u;
                const float split = narrow_hub ? x : x+(right-time_w-x)*0.51f;
                text(item.label,D2D1::RectF(x,narrow_hub ? mid-27*u : r.top,
                    narrow_hub ? right : split-8*u,narrow_hub ? mid-2*u : r.bottom),over ? ink : theme.text);
                text(item.before + L"   →   " + item.value,D2D1::RectF(split,narrow_hub ? mid : r.top,
                    right-time_w,narrow_hub ? mid+24*u : r.bottom),muted,1);
                if (time_w) text(item.timestamp,D2D1::RectF(right-time_w,r.top,right,r.bottom),muted,1,Align::Right);
            } else {
                const bool triple = !quick && !edit;
                const float name_y = mid-(triple ? 34 : 23)*u;
                const auto title_rect = D2D1::RectF(x,name_y,right,name_y+24*u);
                if (results || (edit && !vm.settings_search_query.empty()))
                    draw_search_match(item.label,title_rect,compositor_->TabActiveFormat(),over ? ink : theme.text,ink);
                else text(item.label,title_rect,over ? ink : theme.text,3);
                if (triple)
                    text(item.category,D2D1::RectF(x,mid-10*u,right,mid+10*u),muted,1);
                text(edit ? item.category : item.detail,
                    D2D1::RectF(x,mid+(triple ? 11 : 1)*u,right,mid+(triple ? 33 : 23)*u),
                    item.prerequisite && !edit ? ink : muted,1);
                if (item.modified && !quick && !edit)
                    fill(rect_at(r.left+5*u,mid-2*u,4,4),theme.accent,2);
            }
            if (box(line.control)) {
                fluent::ControlState state;
                state.enabled = item.writable;
                state.checked = item.checked;
                state.hovered = item.writable && hot(A::Control,id);
                if (item.toggle) painter_.DrawSwitch(line.control,L"",state);
                else {
                    fill(line.control,state.hovered ? theme.fill_hover : WithAlpha(theme.text,0.06f),7);
                    auto choice = line.control;
                    choice.right -= 23*u;
                    text(item.value,choice,state.enabled ? theme.text : theme.text_disabled,1,Align::Center);
                    glyph(rect_at(choice.right,choice.top,20,32),L"\xE70D",muted);
                }
            }
            if (box(line.reset)) {
                const bool hover = hot(log ? A::Restore : A::Reset,id);
                glyph(line.reset,L"\xE7A7",!item.can_restore ? theme.text_disabled : hover ? ink : muted,hover);
            }
            if (box(line.pin)) {
                const auto sym = edit ? (item.pinned ? L"\xE711" : L"\xE710") : (item.pinned ? L"\xE77A" : L"\xE718");
                glyph(line.pin,sym,item.pinned || hot(A::Pin,id) ? ink : muted,hot(A::Pin,id));
            }
        }
        for (const auto& button : h.buttons) {
            if (HubOperation(button.key) != A::Clear) continue;
            card(button.bounds);
            for (const auto& option : h.buttons) {
                if (HubOperation(option.key) != A::Find) continue;
                const int term = HubId(option.key);
                const bool hovered = hot(A::Find,term);
                fill(option.bounds,WithAlpha(ink,hovered ? 0.16f : 0.07f),7);
                text(label(static_cast<Id>(term)),option.bounds,ink,1,Align::Center);
            }
        }
        dc->PopAxisAlignedClip();
        if (lay.content_h > lay.content.bottom-lay.content.top) {
            auto bar = SettingsScrollbar(lay,scale_,vm);
            bar.offset = vm.settings_scroll;
            painter_.DrawScrollbar(bar);
        }
        return;
    }
}
