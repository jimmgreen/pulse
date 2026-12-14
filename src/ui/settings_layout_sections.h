// Included inside ui_renderer_internal.h's anonymous namespace.
// Default file manager card helpers shared by layout, drawing and tests.
struct IntegrationBadgeInfo { std::wstring text; fluent::BadgeKind kind = fluent::BadgeKind::Neutral; };
// Desired integration choices are retained independently of the master switch.
inline bool IntegrationHasProblem(const WindowViewModel& vm) {
    return vm.settings_integration_state==2 || vm.settings_integration_state==3;
}
inline IntegrationBadgeInfo MakeIntegrationBadge(const WindowViewModel& vm) {
    using I=l10n::StringId;
    if(vm.settings_integration_state==3) return {l10n::Get(I::IntegrationFailed),fluent::BadgeKind::Danger};
    if(vm.settings_integration_state==2) return {l10n::Get(I::IntegrationPartial),fluent::BadgeKind::Warning};
    if(!vm.settings_integration_enabled) return {l10n::Get(I::IntegrationOff),fluent::BadgeKind::Neutral};
    return {l10n::Get(I::IntegrationOn),fluent::BadgeKind::Success};
}
inline std::wstring IntegrationProblemTitle(const WindowViewModel& vm) {
    using I=l10n::StringId;
    if(vm.settings_integration_state==3) return l10n::Get(I::IntegrationFailTitle);
    return l10n::Get(vm.settings_integration_other_exe.empty() ? I::IntegrationDriftTitle : I::IntegrationOtherTitle);
}
inline std::wstring IntegrationProblemMessage(const WindowViewModel& vm) {
    if(vm.settings_integration_state==3)
        return vm.settings_integration_summary.empty() ? l10n::Get(l10n::StringId::IntegrationFailed) : vm.settings_integration_summary;
    if(vm.settings_integration_state!=2) return {};
    return vm.settings_integration_other_exe.empty() ? l10n::Get(l10n::StringId::IntegrationDriftDesc)
                                                     : vm.settings_integration_other_exe;
}
inline l10n::StringId IntegrationRetryLabel(const WindowViewModel& vm) {
    using I=l10n::StringId;
    if(vm.settings_integration_state==3) return I::IntegrationRetry;
    return vm.settings_integration_other_exe.empty() ? I::IntegrationReapply : I::IntegrationUseThis;
}
// The footer: one plain sentence about what happens now.
inline std::wstring IntegrationGuidance(const WindowViewModel& vm) {
    using I=l10n::StringId;
    if(!vm.settings_integration_enabled) return l10n::Get(I::IntegrationInactiveHint);
    if(vm.settings_integration_just_enabled) return l10n::Get(I::IntegrationJustOn);
    // Taking over works only while Pulse runs, and closing the window ends
    // Pulse unless it keeps running (AppPrefs::KeepsRunningInBackground).
    // The compatibility fallback requires Pulse to remain running.
    if(vm.settings_integration_folders_compat && !vm.settings_keep_running) return l10n::Get(I::IntegrationHintKeepCompat);
    if(vm.settings_integration_folders_compat && !vm.settings_launch_on_startup) return l10n::Get(I::IntegrationHintLaunchCompat);
    if(vm.settings_integration_experimental && !vm.settings_keep_running) return l10n::Get(I::IntegrationHintKeep);
    if(vm.settings_integration_experimental && !vm.settings_launch_on_startup) return l10n::Get(I::IntegrationHintLaunch);
    return l10n::Get(I::IntegrationOnFoot);
}
inline std::wstring IntegrationHint(const WindowViewModel& vm) {
    return IntegrationGuidance(vm);
}
inline bool IntegrationShowsTry(const WindowViewModel& vm) {
    return vm.settings_integration_enabled && !IntegrationHasProblem(vm);
}
inline constexpr l10n::StringId kIntegrationCover[]={l10n::StringId::IntegrationFolders,
    l10n::StringId::ThisPc,l10n::StringId::SettingsWinE};
inline constexpr int IntegrationChoiceCount(int row) { return row == 0 ? 2 : row == 2 ? 4 : 3; }
inline bool IntegrationCoverActive(const WindowViewModel& vm,int i) {
    return vm.settings_integration_enabled && (i==0 ? vm.settings_integration_folders_active
        : i==1 ? vm.settings_integration_this_pc_active : vm.settings_integration_win_e_active);
}

// A general page section's one-line description and drawn icon (the side column).
struct SettingsSectionInfo { l10n::StringId desc; StoreIcon icon; };
// 界面布局 › 三套有什么不同: label, 专注, 标准, 工作台 per row.
inline constexpr l10n::StringId kUilCompare[11][4] = {
    {l10n::StringId::UilCmp0L,l10n::StringId::UilCmp0Z,l10n::StringId::UilCmp0S,l10n::StringId::UilCmp0P},
    {l10n::StringId::UilCmp1L,l10n::StringId::UilCmp1Z,l10n::StringId::UilCmp1S,l10n::StringId::UilCmp1P},
    {l10n::StringId::UilCmp2L,l10n::StringId::UilCmp2Z,l10n::StringId::UilCmp2S,l10n::StringId::UilCmp2P},
    {l10n::StringId::UilCmp3L,l10n::StringId::UilCmp3Z,l10n::StringId::UilCmp3S,l10n::StringId::UilCmp3P},
    {l10n::StringId::UilCmp4L,l10n::StringId::UilCmp4Z,l10n::StringId::UilCmp4S,l10n::StringId::UilCmp4P},
    {l10n::StringId::UilCmp5L,l10n::StringId::UilCmp5Z,l10n::StringId::UilCmp5S,l10n::StringId::UilCmp5P},
    {l10n::StringId::UilCmp6L,l10n::StringId::UilCmp6Z,l10n::StringId::UilCmp6S,l10n::StringId::UilCmp6P},
    {l10n::StringId::UilCmp7L,l10n::StringId::UilCmp7Z,l10n::StringId::UilCmp7S,l10n::StringId::UilCmp7P},
    {l10n::StringId::UilCmp8L,l10n::StringId::UilCmp8Z,l10n::StringId::UilCmp8S,l10n::StringId::UilCmp8P},
    {l10n::StringId::UilCmp9L,l10n::StringId::UilCmp9Z,l10n::StringId::UilCmp9S,l10n::StringId::UilCmp9P},
    {l10n::StringId::UilCmp10L,l10n::StringId::UilCmp10Z,l10n::StringId::UilCmp10S,l10n::StringId::UilCmp10P},
};

inline SettingsSectionInfo SectionInfo(l10n::StringId title) {
    using I = l10n::StringId;
    switch (title) {
    case I::SettingsSecThemeColor: return {I::SecDescThemeColor, StoreIcon::Palette};
    case I::SettingsSecBackground: return {I::SecDescBackground, StoreIcon::Image};
    case I::SettingsSecTextLanguage: return {I::SecDescTextLanguage, StoreIcon::Lines};
    case I::SettingsSecOpenSelect: return {I::SecDescOpenSelect, StoreIcon::Open};
    case I::SettingsSecVisibleItems: return {I::SecDescVisibleItems, StoreIcon::Eye};
    case I::SettingsSecListLook: return {I::SecDescListLook, StoreIcon::ListView};
    case I::ListMtimeHint: return {I::SecDescMtime, StoreIcon::Sort};
    case I::SettingsSecSyncStatus: return {I::SecDescSync, StoreIcon::Refresh};
    case I::SettingsSecTabs: return {I::SecDescTabs, StoreIcon::Tabs};
    case I::SettingsSecOpenLocation: return {I::SecDescOpenLocation, StoreIcon::Folder};
    case I::SettingsSecOpenWindows: return {I::SecDescOpenWindows, StoreIcon::Panes};
    case I::SettingsSecArrangeWindows: return {I::SecDescArrange, StoreIcon::Sidebar};
    case I::SettingsIntegration: return {I::SecDescIntegration, StoreIcon::Pc};
    case I::StartupDialogsTitle: return {I::SecDescDialogs, StoreIcon::OpenWith};
    case I::SettingsSecStartupTray: return {I::SecDescStartupTray, StoreIcon::Power};
    case I::SettingsSecExplorer: return {I::SecDescExplorer, StoreIcon::Path};
    case I::StartupRestoreSection: return {I::SecDescRestore, StoreIcon::Undo};
    case I::SettingsSecDelete: return {I::SecDescDelete, StoreIcon::Trash};
    case I::SettingsSecStaging: return {I::SecDescStaging, StoreIcon::Box};
    case I::SettingsSecChanges: return {I::SecDescChanges, StoreIcon::Lines};
    case I::SidebarNetworkLocations: return {I::SecDescNetwork, StoreIcon::Disk};
    case I::UilSecStart: return {I::SecDescUilStart, StoreIcon::Palette};
    case I::UilSecWindow: return {I::SecDescUilWindow, StoreIcon::Sidebar};
    case I::UilSecList: return {I::SecDescUilList, StoreIcon::ListView};
    case I::UilSecTitle: return {I::SecDescUilTitle, StoreIcon::Tabs};
    case I::UilSecCompare: return {I::SecDescUilCompare, StoreIcon::Lines};
    case I::UilSecToolbar: return {I::SecDescUilToolbar, StoreIcon::Lines};
    case I::UilSecProfile: return {I::SecDescUilProfile, StoreIcon::Lines};
    default: return {I::SecDescThemeColor, StoreIcon::None};
    }
}
inline constexpr float kSectionSideMinPage = 900.0f;  // DIP of page width that earns the side column

float LayoutSettingsGeneral(SettingsLayout& l, const WindowViewModel& vm, float scale,
                            float y, const fluent::Painter* painter) {
    using I = l10n::StringId;
    // Wide pages: the section titles take a column of their own and the cards
    // sit right of it, so the extra width is structure instead of empty card.
    const float page_left = l.content.left + 20*scale, right = l.content.right - 20*scale;
    const bool glass = painter && painter->GlassWorkspace();
    const bool side = !glass && right - page_left >= kSectionSideMinPage*scale;
    const float side_w = side ? (right - page_left >= 1120*scale ? 220.0f : 184.0f)*scale : 0.0f;
    const bool grid = glass && right - page_left >= 820.0f * scale;
    const float left = side ? page_left + side_w + 28*scale : page_left;
    l.section_side = side;
    const bool narrow = right - left < 560*scale;
    const float seg_h = narrow ? 98.0f : 64.0f;
    const float child_inset = 28.0f*scale;
    // Rows stack inside the current group card; a dependent (child) row is inset
    // and sits on a tinted band, and dividers separate neighbours.
    int group_index = -1;
    float group_top = 0.0f;
    bool group_has_row = false, previous_child = false;
    float band_top = -1.0f;
    auto close_band = [&]() {
        if (band_top >= 0.0f) l.child_bands.push_back(D2D1::RectF(left, band_top, right, y));
        band_top = -1.0f;
    };
    auto end_group = [&]() {
        close_band();
        if (group_index >= 0 && group_has_row) l.group[group_index] = D2D1::RectF(left, group_top, right, y);
        if (side && group_index >= 0) {
            // The column block: tile, title, description; the group is at least as tall.
            const float top = l.section[group_index].top;
            const auto desc = l10n::Get(SectionInfo(l.section_title[group_index]).desc);
            const float desc_h = painter ? painter->MeasureWrappedCaptionHeight(desc, side_w) : 40*scale;
            l.section_tile[group_index] = D2D1::RectF(page_left, top + 4*scale, page_left + 32*scale, top + 36*scale);
            l.section_name[group_index] = D2D1::RectF(page_left, top + 44*scale, page_left + side_w, top + 68*scale);
            l.section_desc[group_index] = D2D1::RectF(page_left, top + 70*scale, page_left + side_w, top + 70*scale + desc_h);
            // 界面布局: the switching keys under 起点, each mode's defaults under 标题栏按钮.
            const auto t = l.section_title[group_index];
            // Keys wrap two to a line in the narrow column; each mode's line may wrap too.
            float hint_h = 0.0f;
            if (t == I::UilSecStart) hint_h = side_w < 250*scale ? 74.0f : 50.0f;
            else if (t == I::UilSecTitle) {
                for (const I id : {I::UilHintTbZen, I::UilHintTbStandard, I::UilHintTbPro})
                    hint_h += (painter ? painter->MeasureWrappedCaptionHeight(l10n::Get(id), side_w) : 20*scale)/scale + 4.0f;
            }
            float column_bottom = l.section_desc[group_index].bottom;
            if (hint_h > 0.0f) {
                l.section_hint[group_index] = D2D1::RectF(page_left, column_bottom + 10*scale, page_left + side_w, column_bottom + (10 + hint_h)*scale);
                column_bottom = l.section_hint[group_index].bottom;
            }
            // A group laid out by hand (the integration card) only reaches its own height.
            if (group_has_row) y = (std::max)(y, column_bottom + 22*scale);
            l.section[group_index] = D2D1::RectF(page_left, top, page_left + side_w, (std::max)(y, column_bottom));
        }
        group_has_row = false;
    };
    auto section = [&](I title) {
        end_group();
        if (l.section_count >= 8) return;
        if (side) {
            // A rule between groups; the title column and the card start on one line.
            if (l.section_count) { y += 18*scale; l.section_rule[l.section_count] = y; y += 18*scale; }
            else y += 26*scale;
            group_index = l.section_count++;
            l.section_title[group_index] = title;
            l.section[group_index] = D2D1::RectF(page_left, y, page_left + side_w, y + 30*scale);
            group_top = y;
            return;
        }
        y += (l.section_count == 0 ? 22.0f : 26.0f)*scale;
        group_index = l.section_count++;
        l.section_title[group_index] = title;
        l.section[group_index] = D2D1::RectF(left, y, right, y + 30*scale);
        y += 32*scale;
        group_top = y;
    };
    auto row = [&](float h, bool child = false) {
        if (group_has_row) {
            if (child && previous_child) l.dividers.push_back(D2D1::RectF(left + child_inset + 16*scale, y, right - 16*scale, y));
            else if (!child) { close_band(); l.dividers.push_back(D2D1::RectF(left + 16*scale, y, right - 16*scale, y)); }
        }
        if (child && band_top < 0.0f) band_top = y;
        if (!child && group_index >= 0) ++l.section_rows[group_index];
        group_has_row = true; previous_child = child;
        const float breathing_room = glass && !child && h >= 60.0f && h <= 72.0f ? 6.0f : 0.0f;
        auto r = D2D1::RectF(child ? left + child_inset : left, y, right, y + (h + breathing_room)*scale);
        y = r.bottom;
        return r;
    };
    // 并排卡片里的下拉框和分段控件从文字列（+54，与标题、说明左对齐）开始，不再贴卡片边。
    auto choice = [&](D2D1_RECT_F r, float width) {
        const bool paired = grid && r.right-r.left < right-left-40*scale;
        return D2D1::RectF(paired ? r.left+54*scale : narrow ? r.left+16*scale : r.right-(width+16)*scale,
            r.bottom-44*scale, r.right-16*scale, r.bottom-12*scale);
    };
    auto segments = [&](D2D1_RECT_F r, D2D1_RECT_F* output, int count, float width) {
        auto c=choice(r,width); const float w=(c.right-c.left)/count;
        for(int i=0;i<count;++i) output[i]=D2D1::RectF(c.left+i*w,c.top,c.left+(i+1)*w,c.bottom);
    };
    auto fitted_segments = [&](D2D1_RECT_F& r, D2D1_RECT_F* output, std::initializer_list<I> labels) {
        std::vector<float> widths;
        float total=0;
        for(const auto id:labels) {
            const float measured=painter ? painter->MeasureButtonWidth(l10n::Get(id))+12*scale : (l10n::Get(id).size()*13.0f+28)*scale;
            const float width=(std::max)(56*scale,measured);
            widths.push_back(width);total+=width;
        }
        const float available=r.right-r.left-32*scale;
        const float shrink=(std::min)(1.0f,available/total);
        const bool stacked=narrow || available-total<300*scale;
        // A narrow row (seg_h 98) already holds the stacked line; only a short row grows.
        if(stacked && r.bottom-r.top<90*scale) {r.bottom+=44*scale;y+=44*scale;}
        float x=stacked ? r.left+16*scale : r.right-16*scale-total*shrink;
        for(size_t i=0;i<widths.size();++i) {
            const float width=widths[i]*shrink;
            output[i]=D2D1::RectF(x,r.bottom-44*scale,x+width,r.bottom-12*scale);x+=width;
        }
    };
    // Keep both columns in the same layout pass as the hit rectangles. Seal
    // preceding rows into a sheet before starting the next pair of controls.
    auto pair_cards = [&](D2D1_RECT_F& a, D2D1_RECT_F& b, float height, float ratio = 0.5f) {
        close_band();
        const float gap = 12.0f * scale;
        if (group_has_row) {
            l.glass_tiles.push_back(D2D1::RectF(left, group_top, right, y));
            y += gap;
        }
        const float mid = left + (right - left - gap) * ratio;
        a = D2D1::RectF(left, y, mid, y + height * scale);
        b = D2D1::RectF(mid + gap, y, right, a.bottom);
        l.glass_tiles.push_back(a);
        l.glass_tiles.push_back(b);
        l.section_rows[group_index] += 2;
        y = a.bottom + gap;
        group_top = y;
        group_has_row = previous_child = false;
    };
    auto switch_pair = [&](D2D1_RECT_F& a, D2D1_RECT_F& b) {
        if (grid) pair_cards(a, b, 84.0f);
        else { a = row(64); b = row(64); }
    };
    auto button_w = [&](I id, float fallback) {
        return painter ? painter->MeasureButtonWidth(l10n::Get(id)) : fallback*scale;
    };
    const int page = vm.settings_page;
    if (page == 0) {
        section(I::SettingsSecThemeColor);
        if (grid) {
            pair_cards(l.theme_row, l.accent_card, 156.0f);
            pair_cards(l.theme_pack_card, l.icon_theme_card, 124.0f);
        } else {
            l.theme_row = row(narrow ? 142.0f : 112.0f);
            l.theme_pack_card = row(seg_h);
            l.icon_theme_card = row(seg_h);
            l.accent_card = row(96);
        }
        // 并排时主题小样与文字列对齐（首个小样左缘 = +54），底边留 18。
        const float tw = (std::min)(96*scale, (l.theme_row.right-l.theme_row.left-(grid ? 66 : 32)*scale)/3);
        const float tile_left = grid ? l.theme_row.left+50*scale : narrow ? left+16*scale : right-16*scale-3*tw;
        const float tile_bottom = l.theme_row.bottom-(grid ? 18 : 12)*scale;
        for(int i=0;i<3;++i) l.theme_tile[i]=D2D1::RectF(tile_left+i*tw+4*scale,
            tile_bottom-78*scale,tile_left+(i+1)*tw-4*scale,tile_bottom);
        l.theme_pack_choice=choice(l.theme_pack_card,176);
        l.icon_theme_choice=choice(l.icon_theme_card,176);
        const float picker=kBloomPickerDip*scale;
        // 并排时色盘和主题小样同一套排法：从文字列开始，竖直居中在小样那一行。
        const float color_y = grid ? l.accent_card.bottom - 57*scale : l.accent_card.top + 48*scale;
        const float picker_left = grid ? l.accent_card.left+54*scale : right-16*scale-picker;
        l.accent_picker=D2D1::RectF(picker_left,color_y-picker/2,picker_left+picker,color_y+picker/2);
        {
            const bool open=(vm.settings_expanded & 32u)!=0;
            // The separate glass disclosure toggles. The well always says Custom.
            const float bw = button_w(open && !glass ? I::AccentCustomDone : I::AccentCustom, 72) +
                             (glass ? 28 : 22) * scale;
            const float mid=color_y;
            if (grid) {
                // AccentButtons 把「自定义」画在 bounds 左侧 40 处、调色键在 bounds 右端：整组从色盘右侧 20 开始。
                const float bl = l.accent_picker.right+60*scale;
                l.accent_custom_button=D2D1::RectF(bl,mid-16*scale,bl+bw,mid+16*scale);
            } else {
                l.accent_custom_button=D2D1::RectF(l.accent_picker.left-20*scale-bw,mid-16*scale,l.accent_picker.left-20*scale,mid+16*scale);
            }
            if(open) {
                l.accent_custom_head=row(64,true);
                l.accent_custom_swatch=D2D1::RectF(right-16*scale-120*scale,l.accent_custom_head.top+16*scale,
                    right-16*scale,l.accent_custom_head.top+48*scale);
                for(int i=0;i<3;++i) {
                    l.accent_slider_row[i]=row(seg_h,true);
                    segments(l.accent_slider_row[i],l.accent_slider_cells[i],3,narrow ? 300.0f : 360.0f);
                }
            }
        }
        // The tiles reuse SettingsEffect's existing hit regions and controller.
        const int effect_columns = right-left < 440*scale ? 2 : right-left < 610*scale ? 3 : 5;
        const int effect_rows = (kWindowEffectCount + effect_columns - 1) / effect_columns;
        const float effect_top = 66.0f;
        const float effect_tile_h = 94.0f;
        const float effect_row_pitch = 102.0f;
        l.effect_card=row(effect_top+effect_row_pitch*effect_rows+10.0f);
        l.effect_choice = {};
        // 卡片里的小样、分段从标题文字列开始（玻璃网格 +54，否则 +16），和上方并排卡片对齐。
        const float content_inset = (grid ? 54.0f : 16.0f) * scale;
        const float effect_gap=10*scale;
        const float effect_width=(right-left-content_inset-16*scale-effect_gap*(effect_columns-1))/effect_columns;
        for(int i=0;i<kWindowEffectCount;++i) {
            const float tile_x=left+content_inset+(i%effect_columns)*(effect_width+effect_gap);
            const float tile_y=l.effect_card.top+effect_top*scale+(i/effect_columns)*effect_row_pitch*scale;
            l.effect_row[i]=D2D1::RectF(tile_x,tile_y,tile_x+effect_width,tile_y+effect_tile_h*scale);
        }
        if (vm.window_effect == WindowEffect::LiquidGlass) {
            const int cols = right-left < 540*scale ? 2 : 4;
            const int rows = (4 + cols - 1) / cols;
            const float style_top = 62.0f;
            const float style_tile_h = 100.0f;
            const float style_row_pitch = 108.0f;
            l.glass_style = row(style_top + rows*style_row_pitch + 6.0f, true);
            const float style_gap = 10.0f*scale;
            const float w = (l.glass_style.right-l.glass_style.left-content_inset-16*scale-style_gap*(cols-1))/cols;
            for (int i=0; i<4; ++i) {
                const float x=l.glass_style.left+content_inset+(i%cols)*(w+style_gap);
                const float top=l.glass_style.top+(style_top+(i/cols)*style_row_pitch)*scale;
                l.glass_preset[i]=D2D1::RectF(x,top,x+w,top+style_tile_h*scale);
            }
            auto glass_slider=[&](int k) {
                l.glass_slider[k]=row(seg_h,true);
                segments(l.glass_slider[k],l.glass_cells[k],3,narrow ? 300.0f : 270.0f);
            };
            const bool wrap_rates = right-left-32*scale < 320*scale;
            l.glass_rate=row(wrap_rates ? 181.0f : 137.0f,true);
            const float rate_width=(std::min)(368*scale,l.glass_rate.right-l.glass_rate.left-content_inset-16*scale);
            const int rate_columns=wrap_rates ? 2 : 4;
            for(int i=0;i<4;++i) {
                const float top=l.glass_rate.bottom-(wrap_rates ? 88.0f : 44.0f)*scale+(i/rate_columns)*44*scale;
                l.glass_rates[i]=D2D1::RectF(l.glass_rate.left+content_inset+(i%rate_columns)*rate_width/rate_columns,
                    top,l.glass_rate.left+content_inset+(i%rate_columns+1)*rate_width/rate_columns,top+32*scale);
            }
            glass_slider(0);
            for(int i=0;i<4;++i) l.glass_switches[i]=row(i==3 ? 80.0f : 64.0f,true);
            l.glass_advanced=row(64,true);
            if (vm.settings_expanded & (1u<<kGlassAdvancedBit))
                for (int k=1;k<7;++k) glass_slider(k);
        }
        l.frame_look_card=row(seg_h,true); segments(l.frame_look_card,l.frame_look_row,3,282);
        l.menu_acrylic_row=row(64);

        section(I::SettingsSecBackground);
        l.wallpaper_card=row(narrow ? 124.0f : 84.0f);
        l.wallpaper_preview=D2D1::RectF(left+16*scale,l.wallpaper_card.top+14*scale,left+112*scale,l.wallpaper_card.top+70*scale);
        {
            const float cw=button_w(I::Clear,80), bw=button_w(I::ChooseImage,120);
            const float top=narrow ? l.wallpaper_card.bottom-44*scale : (l.wallpaper_card.top+l.wallpaper_card.bottom)/2-16*scale;
            l.wallpaper_clear=D2D1::RectF(right-16*scale-cw,top,right-16*scale,top+32*scale);
            l.wallpaper_choose=D2D1::RectF(l.wallpaper_clear.left-8*scale-bw,top,l.wallpaper_clear.left-8*scale,top+32*scale);
        }
        l.wallpaper_blur_card=row(seg_h,true); segments(l.wallpaper_blur_card,l.wallpaper_blur_row,3,282);
        l.wallpaper_look_card=row(seg_h); segments(l.wallpaper_look_card,l.wallpaper_look_row,3,282);

        section(I::SettingsSecTextLanguage);
        l.language_card=row(seg_h); l.language_choice=choice(l.language_card,176);
        l.text_render_card=row(seg_h); fitted_segments(l.text_render_card,l.text_render_row,{I::TextRenderAuto,I::TextRenderSharp,I::TextRenderSmooth});
        l.ui_font_size_card=row(seg_h); fitted_segments(l.ui_font_size_card,l.ui_font_size_row,{I::UiFontSmall,I::UiFontDefault,I::UiFontLarge,I::UiFontLarger});
    } else if (page == 9) {
        section(I::SettingsSecOpenSelect);
        if (grid) {
            auto& mode = vm.settings_single_click ? l.name_highlight_card : l.double_click_interval_card;
            pair_cards(l.click_open_card, mode, 122.0f);
            segments(l.click_open_card, l.click_open_row, 2, 176);
            if (vm.settings_single_click) {
                segments(mode, l.name_highlight_row, 2, 220);
                switch_pair(l.hover_select_row, l.item_checkbox_row);
            } else {
                l.double_click_interval_choice = choice(mode, 176);
                l.item_checkbox_row = row(64);
            }
            l.blank_click_row = row(seg_h);
            fitted_segments(l.blank_click_row, l.blank_click_choice, {I::SettingsBlankClickOff,I::Back,I::Up});
        } else {
            l.click_open_card=row(seg_h); fitted_segments(l.click_open_card,l.click_open_row,{I::ClickOpenDouble,I::ClickOpenSingle});
            if (!vm.settings_single_click) {
                const float text_w=right-left-54*scale-(176+16)*scale-12*scale;
                const bool stack=!narrow && painter && text_w>0 &&
                    painter->MeasureWrappedCaptionHeight(l10n::Get(I::SettingsDoubleClickIntervalDesc),text_w)>
                        painter->MeasureWrappedCaptionHeight(L"\x4E2D",text_w)+0.5f*scale;
                l.double_click_interval_card=row(stack ? 98.0f : seg_h);
                l.double_click_interval_choice=choice(l.double_click_interval_card,176);
                if(stack) l.double_click_interval_choice=D2D1::RectF(left+54*scale,
                    l.double_click_interval_card.bottom-44*scale,left+230*scale,
                    l.double_click_interval_card.bottom-12*scale);
            }
            if(vm.settings_single_click) {
                l.name_highlight_card=row(seg_h,true); fitted_segments(l.name_highlight_card,l.name_highlight_row,{I::NameHighlightHover,I::NameHighlightAlways});
                l.hover_select_row=row(64,true);
            }
            l.item_checkbox_row=row(64);
            {
                // Its description is long: when it would not fit on one line left
                // of the choices, the choices go under it (aligned with the text)
                // instead of cutting it off.
                const float text_w=right-left-54*scale-(282+16)*scale-12*scale;
                const std::wstring desc=l10n::Get(I::SettingsBlankClickBackDesc);
                const bool stack=!narrow && painter && text_w>0 &&
                    painter->MeasureWrappedCaptionHeight(desc,text_w)>painter->MeasureWrappedCaptionHeight(L"\x4E2D",text_w)+0.5f*scale;
                // Stacked: title, wrapped caption, a breathing gap, then the choices.
                // Grows with the interface font and with a caption that wraps.
                float stack_h=98.0f;
                if(stack) {
                    const float font=static_cast<float>(vm.settings_ui_font_scale)/100.0f;
                    const float full_w=right-left-70*scale;
                    const float wraps=painter->MeasureWrappedCaptionHeight(desc,full_w)-painter->MeasureWrappedCaptionHeight(L"\x4E2D",full_w);
                    stack_h=104.0f+32.0f*(font-1.0f)+(std::max)(0.0f,wraps)/scale;
                }
                l.blank_click_row=row(stack ? stack_h : seg_h);
                if(stack) {
                    const float x0=l.blank_click_row.left+54*scale,w=(std::min)(282*scale,l.blank_click_row.right-16*scale-x0)/3;
                    for(int i=0;i<3;++i) l.blank_click_choice[i]=D2D1::RectF(x0+i*w,l.blank_click_row.bottom-44*scale,x0+(i+1)*w,l.blank_click_row.bottom-12*scale);
                } else {
                    fitted_segments(l.blank_click_row,l.blank_click_choice,{I::SettingsBlankClickOff,I::Back,I::Up});
                }
            }
        }

        section(I::SettingsSecVisibleItems);
        switch_pair(l.hidden_files_row, l.protected_files_row);
        l.folder_sort_card=row(seg_h); fitted_segments(l.folder_sort_card,l.folder_sort_row,{I::SortWheelFolderTop,I::SortWheelFolderFollow,I::SortWheelFolderMixed});

        section(I::SettingsSecListLook);
        l.density_card=row(seg_h); fitted_segments(l.density_card,l.density_row,{I::SettingsDensityCompact,I::SettingsDensityStandard,I::SettingsDensityRoomy});
        switch_pair(l.list_style_row[1], l.list_style_row[0]);
        for (int i = 2; i < 8; i += 2) switch_pair(l.list_style_row[i], l.list_style_row[i + 1]);
        {
            // 卡片封面 under 卡片式文件夹: the eight textures as tiles below the title.
            const float inner=right-left-child_inset-32*scale;
            const int cols=inner>=8*76*scale ? 8 : 4;
            const float tw=(std::min)(96*scale,inner/cols), th=tw*0.8f+22*scale;
            const int rows=8/cols;
            l.folder_look_row=row(60.0f+rows*(th+6*scale)/scale+8.0f,true);
            for(int i=0;i<8;++i) {
                const float tx=l.folder_look_row.left+16*scale+(i%cols)*tw;
                const float ty=l.folder_look_row.top+58*scale+(i/cols)*(th+6*scale);
                l.folder_look_tile[i]=D2D1::RectF(tx+3*scale,ty,tx+tw-3*scale,ty+th);
            }
        }
        l.folder_glass_card=row(seg_h,true); segments(l.folder_glass_card,l.folder_glass_row,3,282);
        for(int i=8;i<11;++i) l.list_style_row[i]=row(64,true);
        {
            // 缩略图缓存: title, description, then the usage bar; the button
            // is as wide as its longest label so it does not jump.
            l.thumb_cache_row=row(narrow ? 108.0f : 88.0f);
            const float bw=(std::max)({button_w(I::ThumbCacheClear,96),button_w(I::ThumbCacheClearing,96),
                button_w(I::ThumbCacheDone,96)});
            const float mid=(l.thumb_cache_row.top+l.thumb_cache_row.bottom)/2;
            l.thumb_cache_button=D2D1::RectF(right-16*scale-bw,mid-16*scale,right-16*scale,mid+16*scale);
        }
        l.alias_mark_row=row(64);
        l.tree_sticky_row=row(64);
        l.scroll_past_end_row=row(64);

        section(I::ListMtimeHint);
        l.mtime_style_card=row(seg_h); fitted_segments(l.mtime_style_card,l.mtime_style_row,{I::MtimeStyleOff,I::MtimeStyleDot,I::MtimeStyleBar,I::MtimeStyleText});
        if(vm.settings_mtime.style!=0) {
            l.mtime_range_card=row(seg_h,true); fitted_segments(l.mtime_range_card,l.mtime_range_row,{I::MtimeRangeToday,I::MtimeRange3,I::MtimeRange7,I::MtimeRange30});
            l.mtime_palette_card=row(seg_h,true); fitted_segments(l.mtime_palette_card,l.mtime_palette_row,{I::MtimePaletteAccent,I::MtimePaletteHeat,I::MtimePaletteTeal,I::MtimePaletteAmber,I::MtimePaletteAurora,I::MtimePaletteGraphite});
            for(auto& mtime_row : l.mtime_toggle_row) mtime_row=row(64,true);
        }

        section(I::SettingsSecSyncStatus);
        for(auto& sync : l.sync_row) sync=row(64);
    } else if (page == 10) {
        section(I::SettingsSecTabs);
        if (grid) {
            pair_cards(l.tab_active_style_card, l.tab_layout_card, 192.0f, 0.46f);
            auto previews = [&](D2D1_RECT_F card, D2D1_RECT_F* tiles, int count) {
                const float gap = 8 * scale;
                // 小样从标题文字列（+54）开始，与其他卡片里的内容对齐。
                const float w = (card.right - card.left - 70 * scale - (count - 1) * gap) / count;
                for (int i = 0; i < count; ++i) {
                    const float x = card.left + 54 * scale + i * (w + gap);
                    tiles[i] = D2D1::RectF(x, card.bottom - 114 * scale, x + w, card.bottom - 16 * scale);
                }
            };
            previews(l.tab_active_style_card, l.tab_active_style_choices, 2);
            previews(l.tab_layout_card, l.tab_layout_choices, 3);
        } else {
            const float style_tile_w=216*scale;
            const int style_cols=(right-left-32*scale >= style_tile_w*2+10*scale) ? 2 : 1;
            const int style_rows=(2+style_cols-1)/style_cols;
            l.tab_active_style_card=row(72.0f+style_rows*108.0f);
            for(int i=0;i<2;++i) {
                const float cx=left+16*scale+(i%style_cols)*(style_tile_w+10*scale);
                const float cy=l.tab_active_style_card.top+64*scale+(i/style_cols)*108*scale;
                l.tab_active_style_choices[i]=D2D1::RectF(cx,cy,cx+(std::min)(style_tile_w,right-left-32*scale),cy+98*scale);
            }
            const float tile_width=156*scale;
            const int columns=(std::max)(1,(std::min)(3,static_cast<int>((right-left-22*scale)/(tile_width+10*scale))));
            const int tile_rows=(3+columns-1)/columns;
            l.tab_layout_card=row(72.0f+tile_rows*104.0f);
            for(int i=0;i<3;++i) {
                const float cx=left+16*scale+(i%columns)*(tile_width+10*scale);
                const float cy=l.tab_layout_card.top+64*scale+(i/columns)*104*scale;
                l.tab_layout_choices[i]=D2D1::RectF(cx,cy,cx+(std::min)(tile_width,right-left-32*scale),cy+94*scale);
            }
        }
        const bool stack_rows=right-left<760*scale;
        l.tab_rows_card=row(stack_rows ? 112.0f : 76.0f);
        if(stack_rows) {
            const auto r=l.tab_rows_card;
            const float cell=(std::min)(192*scale,r.right-r.left-32*scale)/3;
            for(int i=0;i<3;++i) l.tab_rows_choices[i]=D2D1::RectF(r.left+16*scale+i*cell,r.bottom-44*scale,r.left+16*scale+(i+1)*cell,r.bottom-12*scale);
        } else segments(l.tab_rows_card,l.tab_rows_choices,3,192);
        switch_pair(l.vertical_tabs_row, l.pinned_names_row);
        switch_pair(l.close_tab_double_click_row, l.sidebar_new_tab_row);
        switch_pair(l.close_last_tab_row, l.dim_inactive_panes_row);

        section(I::SettingsSecOpenLocation);
        l.home_folder_card=row(seg_h);
        {
            const float rw=button_w(I::ThisPc,80), cw=button_w(I::SettingsHomeFolderPick,120);
            l.home_folder_reset=D2D1::RectF(right-16*scale-rw,y-44*scale,right-16*scale,y-12*scale);
            l.home_folder_choose=D2D1::RectF(l.home_folder_reset.left-8*scale-cw,y-44*scale,l.home_folder_reset.left-8*scale,y-12*scale);
        }
        if (grid) {
            pair_cards(l.startup_open_card, l.new_tab_open_card, 124.0f);
            segments(l.startup_open_card, l.startup_open_row, 2, 300);
            segments(l.new_tab_open_card, l.new_tab_open_row, 2, 300);
        } else {
            l.startup_open_card=row(seg_h); fitted_segments(l.startup_open_card,l.startup_open_row,{I::StartupOpenLastTabs,I::OpenDefaultLocation});
            l.new_tab_open_card=row(seg_h); fitted_segments(l.new_tab_open_card,l.new_tab_open_row,{I::NewTabOpenCurrent,I::OpenDefaultLocation});
        }
        section(I::SettingsSecOpenWindows);
        if (grid) {
            pair_cards(l.open_pulse_icon_card, l.new_window_shows_card, 124.0f);
            segments(l.open_pulse_icon_card, l.open_pulse_icon_row, 3, 300);
            segments(l.new_window_shows_card, l.new_window_shows_row, 3, 300);
        } else {
            l.open_pulse_icon_card=row(narrow ? 108.0f : 64.0f); fitted_segments(l.open_pulse_icon_card,l.open_pulse_icon_row,{I::ExternalOpenWindow,I::ExternalOpenTab,I::OpenWindowActivate});
            l.new_window_shows_card=row(narrow ? 108.0f : 64.0f); fitted_segments(l.new_window_shows_card,l.new_window_shows_row,{I::OpenWindowStartup,I::OpenWindowThisPc,I::NewTabOpenCurrent});
        }
        l.external_open_card=row(seg_h); fitted_segments(l.external_open_card,l.external_open_row,{I::ExternalOpenSmart,I::ExternalOpenTab,I::ExternalOpenWindow});

        section(I::SettingsSecArrangeWindows);
        l.arrange_minimized_row=row(64);
        l.arrange_gap_card=row(narrow ? 108.0f : 64.0f); fitted_segments(l.arrange_gap_card,l.arrange_gap_row,{I::ArrangeGapNone,I::ArrangeGapSix});
    } else if (page == 11) {
        auto wrap_height = [&](std::wstring_view value, float width) {
            return painter ? painter->MeasureWrappedCaptionHeight(value,(std::max)(40*scale,width))/scale : 64.0f;
        };
        // The lead and the three overview tiles describe the whole page: full width, also beside a side column.
        const float lead_h=wrap_height(l10n::Get(I::StartupIntegrationLead),right-page_left);
        l.startup_lead=D2D1::RectF(page_left,y+12*scale,right,y+(24+lead_h)*scale);y=l.startup_lead.bottom+12*scale;
        const bool overview_stack=right-page_left<680*scale;
        const float overview_w=overview_stack ? right-page_left : (right-page_left-20*scale)/3;
        for(int i=0;i<3;++i) {
            const float x=page_left+(overview_stack ? 0 : i*(overview_w+10*scale));
            const float top=y+(overview_stack ? i*82*scale : 0);
            l.startup_overview[i]=D2D1::RectF(x,top,x+overview_w,top+72*scale);
        }
        y=l.startup_overview[2].bottom;
        section(I::SettingsIntegration);
        end_group();   // the integration card is laid out and drawn on its own
        l.integration_section=l.section[0];
        {
        auto irow = [&](float h) { auto r = D2D1::RectF(left, y, right, y+h*scale); y=r.bottom; return r; };
    const float integration_top=y;
    auto caption_height=[&](std::wstring_view value,float width) {
        return value.empty() ? 0.0f : painter
            ? painter->MeasureWrappedCaptionHeight(value,(std::max)(40*scale,width)) : 42*scale;
    };
    {
        const auto badge=MakeIntegrationBadge(vm);
        const float badge_w=painter ? painter->MeasureBadgeWidth(badge.text) : 96*scale;
        const float switch_left=right-60*scale;
        float text_right=switch_left-24*scale-badge_w;
        const bool stacked=text_right-(left+54*scale)<220*scale;
        if(stacked) text_right=switch_left-12*scale;
        const float desc_h=caption_height(l10n::Get(l10n::StringId::IntegrationMasterDesc),text_right-left-54*scale);
        const float body=35*scale+desc_h+(stacked ? 30*scale : 0.0f)+14*scale;
        l.default_manager_row=irow((std::max)(64.0f,body/scale));
        const float top=l.default_manager_row.top;
        l.integration_badge=stacked
            ? D2D1::RectF(left+54*scale,top+35*scale+desc_h+6*scale,left+54*scale+badge_w,top+35*scale+desc_h+28*scale)
            : D2D1::RectF(text_right+12*scale,top+21*scale,text_right+12*scale+badge_w,top+43*scale);
        l.integration_text_right=text_right;
    }
    if(IntegrationHasProblem(vm)) {
        const float bar_left=left+16*scale, bar_right=right-16*scale;
        const float msg_h=caption_height(IntegrationProblemMessage(vm),bar_right-bar_left-60*scale);
        const auto retry_text=l10n::Get(IntegrationRetryLabel(vm));
        const float retry_w=!vm.settings_integration_can_retry ? 0.0f
            : painter ? painter->MeasureButtonWidth(retry_text) : 96*scale;
        const float restore_w=!vm.settings_integration_can_restore ? 0.0f
            : painter ? painter->MeasureButtonWidth(l10n::Get(l10n::StringId::IntegrationRestore)) : 200*scale;
        const float button_left=bar_left+52*scale, button_right=bar_right-12*scale;
        const bool stack=retry_w>0 && restore_w>0 && button_left+retry_w+8*scale+restore_w>button_right;
        const float buttons_h=(retry_w>0 || restore_w>0) ? (stack ? 72*scale : 32*scale) : 0.0f;
        y+=4*scale;
        l.integration_bar=D2D1::RectF(bar_left,y,bar_right,y+32*scale+msg_h+(buttons_h>0 ? 10*scale+buttons_h : 0.0f)+12*scale);
        y=l.integration_bar.bottom+12*scale;
        const float button_top=l.integration_bar.top+32*scale+msg_h+10*scale;
        if(retry_w>0) l.integration_retry=D2D1::RectF(button_left,button_top,(std::min)(button_left+retry_w,button_right),button_top+32*scale);
        if(restore_w>0) {
            const float x=retry_w>0 && !stack ? l.integration_retry.right+8*scale : button_left;
            const float top=retry_w>0 && stack ? button_top+40*scale : button_top;
            l.integration_restore=D2D1::RectF(x,top,(std::min)(x+restore_w,button_right),top+32*scale);
        }
    }
    l.integration_list_head=irow(32);
    const float item_text_left=left+84*scale, item_text_right=right-16*scale;
    const I cover_desc[]={I::StartupFolderDesc,I::StartupThisPcDesc,I::StartupWinEDesc};
    // Pair the two short routes. Win+E has four choices and a longer
    // description, so it keeps the full width below them.
    if (grid) {
        const float cell_w = (right-left-44*scale)*0.5f;
        const float desc_w = cell_w-70*scale;
        const float desc_h = (std::max)(caption_height(l10n::Get(cover_desc[0]), desc_w),
                                         caption_height(l10n::Get(cover_desc[1]), desc_w));
        y += 6*scale;
        for (int i=0; i<2; ++i) {
            const float x = left+16*scale+i*(cell_w+12*scale);
            l.integration_cover[i] = D2D1::RectF(x, y, x+cell_w, y+94*scale+desc_h);
        }
        y = l.integration_cover[1].bottom+8*scale;
    }
    for(int i=0;i<3;++i) {
        const bool paired = grid && i<2;
        const int count=IntegrationChoiceCount(i);
        const float choice_w=(i==0 ? 220.0f : i==2 ? 440.0f : 300.0f)*scale;
        const bool stacked=paired || right-left<(i==2 ? 760.0f : 640.0f)*scale;
        const bool wrapped=i==2 && right-left-70*scale<choice_w;
        const int columns=wrapped ? 2 : count;
        const float choice_h=(wrapped ? 72.0f : 32.0f)*scale;
        if (!paired) {
            const float text_right=stacked ? right-16*scale : right-16*scale-choice_w-16*scale;
            const float desc_h=caption_height(l10n::Get(cover_desc[i]),text_right-left-54*scale);
            l.integration_cover[i]=irow((std::max)(64.0f,46.0f+desc_h/scale)+(stacked ? choice_h/scale+10.0f : 0.0f));
        }
        const auto r=l.integration_cover[i];
        // 并排的子卡片也从标题文字列（+54）开始放分段。
        const float choice_left=stacked ? r.left+54*scale : r.right-16*scale-choice_w;
        const float choice_top=stacked ? r.bottom-choice_h-(paired ? 14 : 10)*scale : (r.top+r.bottom)*0.5f-16*scale;
        l.integration_choice[i]=D2D1::RectF(choice_left,choice_top,r.right-16*scale,choice_top+choice_h);
        const float w=(l.integration_choice[i].right-choice_left)/columns;
        for(int j=0;j<count;++j) {
            const float top=choice_top+(j/columns)*40*scale;
            l.integration_segments[i][j]=D2D1::RectF(choice_left+(j%columns)*w,top,choice_left+(j%columns+1)*w,top+32*scale);
        }
    }
    l.recycle_bin_row=irow((std::max)(60.0f,43.0f+caption_height(l10n::Get(I::SettingsRecycleBinDesc),item_text_right-item_text_left)/scale));
    l.integration_options_head=irow(32);
    auto item_row=[&](l10n::StringId desc,float text_right,float extra=0.0f) {
        const float h=caption_height(l10n::Get(desc),text_right-left-132*scale);
        return irow((std::max)(52.0f,(31*scale+h+12*scale)/scale)+extra);
    };
    // Match the optional feature badge; stack it below the title on narrow pages.
    l.explorer_windows_row=item_row(l10n::StringId::IntegrationExperimentalDesc,item_text_right,right-left<600*scale ? 24.0f : 0.0f);
    l.folders_compat_row=item_row(l10n::StringId::IntegrationCompatDesc,item_text_right);
    {
        // Footer: the try-it button (while on) and one sentence about what happens now.
        const auto hint=IntegrationHint(vm);
        const float foot_left=left+54*scale;
        y+=6*scale;
        const float top=y+12*scale;
        float text_left=foot_left, text_top=top+6*scale, bottom=top;
        if(IntegrationShowsTry(vm)) {
            const auto label=l10n::Get(l10n::StringId::IntegrationTry);
            const float w=painter ? painter->MeasureButtonWidth(label,L"\xE7F4") : 200*scale;
            l.integration_try=D2D1::RectF(foot_left,top,(std::min)(foot_left+w,item_text_right),top+32*scale);
            bottom=l.integration_try.bottom;
            if(item_text_right-(l.integration_try.right+12*scale)>=200*scale) text_left=l.integration_try.right+12*scale;
            else text_top=l.integration_try.bottom+8*scale;
        }
        if(vm.settings_integration_just_enabled) text_left+=24*scale;
        const float text_h=caption_height(hint,item_text_right-text_left);
        l.integration_hint_text=D2D1::RectF(text_left,text_top,item_text_right,text_top+text_h);
        bottom=(std::max)(bottom,l.integration_hint_text.bottom);
        if(vm.settings_integration_enabled && (vm.settings_integration_experimental || vm.settings_integration_folders_compat) && (!vm.settings_keep_running || !vm.settings_launch_on_startup)) {
            const auto action=l10n::Get(vm.settings_keep_running ? I::IntegrationEnableLaunch : I::IntegrationEnableKeep);
            const float width=painter ? painter->MeasureButtonWidth(action) : 240*scale;
            l.integration_hint_action=D2D1::RectF(foot_left,bottom+10*scale,(std::min)(item_text_right,foot_left+width),bottom+42*scale);
            bottom=l.integration_hint_action.bottom;
        }
        l.integration_hint=D2D1::RectF(left,y,right,bottom+14*scale);
        y=l.integration_hint.bottom;
    }
    l.integration_card=D2D1::RectF(left,integration_top,right,y);
        }
        section(I::StartupDialogsTitle);
        l.dialog_management_section=l.section[l.section_count-1];
        const bool info_problem=vm.settings_dialog_conflict || vm.settings_dialog_failed;
        const auto badge_text=l10n::Get(info_problem ? I::StartupNeedsAttention : vm.settings_dialog_enabled ? I::StartupLaunchOn : I::StartupLaunchOff);
        const float badge_w=painter ? painter->MeasureBadgeWidth(badge_text) : 90*scale;
        const bool badge_stack=right-left<600*scale;
        const float title_width=(std::max)(40*scale,right-left-(badge_stack ? 132*scale : 156*scale+badge_w));
        const float title_h=painter ? painter->MeasureWrappedBodyHeight(l10n::Get(I::StartupDialogsToggle),title_width)/scale : 40.0f;
        l.dialog_toggle_row=row(28+title_h+wrap_height(l10n::Get(I::StartupDialogsDesc),title_width)+(badge_stack?30.0f:0.0f));
        const auto toggle=l.dialog_toggle_row;
        l.dialog_badge=badge_stack ? D2D1::RectF(left+54*scale,toggle.bottom-34*scale,left+54*scale+badge_w,toggle.bottom-12*scale)
            : D2D1::RectF(right-84*scale-badge_w,toggle.top+21*scale,right-84*scale,toggle.top+43*scale);
        {
            const float adaptive_w=(std::max)(40*scale,right-left-126*scale);
            const float adaptive_title_h=painter ? painter->MeasureWrappedBodyHeight(l10n::Get(I::DialogAdaptiveLegacy),adaptive_w)/scale : 40.0f;
            l.dialog_adaptive_row=row((std::max)(68.0f,30+adaptive_title_h+wrap_height(l10n::Get(I::DialogAdaptiveLegacyDesc),adaptive_w)));
        }
        if(!vm.settings_dialog_status.empty()) {
            if(info_problem) {
                const float bar_w=right-left-32*scale;
                const float retry_w=(std::min)(button_w(I::IntegrationRetry,90),(std::max)(40*scale,bar_w-52*scale));
                const bool inline_retry=bar_w-retry_w-68*scale>=240*scale;
                if(inline_retry) {
                    const float msg_h=wrap_height(vm.settings_dialog_status,bar_w-retry_w-68*scale);
                    const float bar_h=(std::max)(64.0f,32.0f+msg_h+12.0f);
                    l.dialog_management_status=row(bar_h+16.0f);
                    const float bar_top=l.dialog_management_status.top+8*scale, bar_bottom=l.dialog_management_status.bottom-8*scale;
                    const float bx2=right-30*scale;
                    const float by=(bar_top+bar_bottom-32*scale)*0.5f;
                    l.dialog_retry_button=D2D1::RectF(bx2-retry_w,by,bx2,by+32*scale);
                } else {
                    const float msg_h=wrap_height(vm.settings_dialog_status,bar_w-52*scale);
                    const float bar_h=32.0f+msg_h+10.0f+32.0f+12.0f;
                    l.dialog_management_status=row(bar_h+16.0f);
                    const float bar_left=left+16*scale, bar_right=right-16*scale;
                    const float button_top=l.dialog_management_status.top+(8.0f+32.0f+msg_h+10.0f)*scale;
                    l.dialog_retry_button=D2D1::RectF(bar_left+40*scale,button_top,(std::min)(bar_right-12*scale,bar_left+40*scale+retry_w),button_top+32*scale);
                }
            } else {
                l.dialog_management_status=row(24.0f+wrap_height(vm.settings_dialog_status,right-left-32*scale));
            }
        }
        if(vm.settings_dialog_enabled) {
            l.dialog_scope_button=row(42);
        }
        if(!vm.settings_dialog_enabled || vm.settings_dialog_scope_expanded) {
            l.startup_dialog_info=startup_info::Layout(left,right,y,scale,painter);
            l.dialog_management_intro=D2D1::RectF(left,y,right,l.startup_dialog_info.bottom);
            y=l.startup_dialog_info.bottom;
        }
        auto action_row=[&](I desc,I action,D2D1_RECT_F& control,float extra=0.0f) {
            const float bw=(std::min)(button_w(action,150),right-left-40*scale);
            const float text_width=right-left-(narrow?80*scale:100*scale+bw+extra);
            const float h=50+wrap_height(l10n::Get(desc),text_width);
            auto r=row(h+(narrow?44.0f:0.0f));
            const float bx=narrow?left+54*scale:right-20*scale-bw;
            const float by=narrow?r.bottom-44*scale:r.top+16*scale;
            control=D2D1::RectF(bx,by,(std::min)(right-20*scale,bx+bw),by+32*scale);
            return r;
        };
        // 「某个软件没用上 Pulse？」和「测试对话框」入口已移除；只有正在记录时保留一行，用来结束记录。
        if(vm.settings_dialog_feedback_recording)
            l.dialog_feedback_row=action_row(I::DialogFeedbackRecording,I::DialogFeedbackFinish,l.dialog_feedback_button);
        // 不接管的软件: the heading with 添加软件, then one row per program with a remove button.
        l.dialog_exclusions_row=action_row(I::DialogExclusionsDesc,I::DialogExclusionsAdd,l.dialog_exclusions_add_button);
        for(const auto& record:vm.settings_dialog_exclusions) {
            const float height=painter ? dialog_records::RowHeight(*painter,record,right-left,scale)/scale
                : dialog_records::kPad*2+dialog_records::kHead;
            l.dialog_exclusion_rows.push_back(row(height));
            const auto placed=l.dialog_exclusion_rows.back();
            const float top=placed.top+(dialog_records::kPad+(dialog_records::kTitleH-28.0f)*0.5f)*scale;
            l.dialog_exclusion_remove_buttons.push_back(
                D2D1::RectF(placed.right-(dialog_records::kSide+28.0f)*scale,top,placed.right-dialog_records::kSide*scale,top+28*scale));
        }
        const bool removable_records=std::any_of(vm.settings_dialog_records.begin(),vm.settings_dialog_records.end(),[](const auto& record){return record.removable;});
        const float clear_w=removable_records ? button_w(I::DialogHistoryClear,90) : 0.0f;
        l.dialog_history_heading=action_row(I::DialogHistoryDesc,I::DialogHistoryRefresh,l.dialog_refresh_button,clear_w>0 ? clear_w+8*scale : 0.0f);
        if(clear_w>0) {
            // Beside 检查最新记录: on its left in a wide row, on its right when the buttons wrap below the text.
            const auto refresh=l.dialog_refresh_button;
            const float cx=narrow ? refresh.right+8*scale : refresh.left-8*scale-clear_w;
            if(cx>=left+20*scale && cx+clear_w<=right-20*scale) l.dialog_clear_button=D2D1::RectF(cx,refresh.top,cx+clear_w,refresh.bottom);
        }
        const auto& history_note=vm.settings_dialog_history_note.empty() ? l10n::Get(I::DialogHistoryEmpty) : vm.settings_dialog_history_note;
        l.dialog_history_note=row(24+wrap_height(history_note,(std::max)(40*scale,right-left-40*scale)));
        int previous_group=0;
        for(const auto& record:vm.settings_dialog_records) {
            if(record.group && record.group!=previous_group)
                l.dialog_history_groups.push_back({row(dialog_records::kGroupH),record.group});
            previous_group=record.group;
            const float height=painter ? dialog_records::RowHeight(*painter,record,right-left,scale)/scale
                : dialog_records::kPad*2+dialog_records::kHead+(record.detail.empty() ? 0.0f : 64.0f);
            l.dialog_history_rows.push_back(row(height));
            const auto placed=l.dialog_history_rows.back();
            // A 28px subtle button at the row's top right, centered on the name line.
            const float top=placed.top+(dialog_records::kPad+(dialog_records::kTitleH-28.0f)*0.5f)*scale;
            l.dialog_history_delete_buttons.push_back(record.removable || record.retry ?
                D2D1::RectF(placed.right-(dialog_records::kSide+28.0f)*scale,top,placed.right-dialog_records::kSide*scale,top+28*scale) : D2D1_RECT_F{});
        }
        l.dialog_application_row=action_row(I::StartupDiagnosticsDesc,I::StartupDiagnosticsExport,l.dialog_export_button);
        auto jump_row=[&](I title,I desc) {
            const float width=(std::max)(40*scale,right-left-126*scale);
            const float title_h=painter ? painter->MeasureWrappedBodyHeight(l10n::Get(title),width)/scale : 40.0f;
            return row((std::max)(68.0f,30+title_h+wrap_height(l10n::Get(desc),width)));
        };
        l.dialog_jump_row=jump_row(I::DialogJumpBar,I::DialogJumpBarDesc);
        l.dialog_jump_auto_row=jump_row(I::DialogJumpAuto,I::DialogJumpAutoDesc);
        section(I::SettingsSecStartupTray);
        l.startup_row[0]=row(64);
        l.start_in_tray_row=row(64,true);
        l.startup_row[1]=row(64);
        l.notify_icon_card=row(seg_h); fitted_segments(l.notify_icon_card,l.notify_icon_row,{I::NotifyIconAlways,I::NotifyIconBackground,I::NotifyIconNever});

        section(I::SettingsSecExplorer);
        l.shell_tags_row=row(52+wrap_height(l10n::Get(I::SettingsShellTagsDesc),right-left-126*scale));
        section(I::StartupRestoreSection);
        const float restore_w=button_w(I::StartupRestoreAction,130);
        const float restore_text_width=right-left-(narrow?108*scale:128*scale+restore_w);
        l.startup_restore_row=row(52+wrap_height(l10n::Get(I::StartupRestoreDesc),restore_text_width)+(narrow?44.0f:0.0f));
        const auto restore=l.startup_restore_row;
        const float restore_x=narrow?left+54*scale:right-20*scale-restore_w;
        const float restore_y=narrow?restore.bottom-44*scale:restore.top+16*scale;
        l.startup_restore_button=D2D1::RectF(restore_x,restore_y,(std::min)(right-20*scale,restore_x+restore_w),restore_y+32*scale);

    } else if (page == kSettingsPageUiLayout) {
        // 起点: three cards with the miniature window (side by side, stacked when narrow).
        {
            const float bw=button_w(I::UilBackToFolder,140);
            l.uil_back=D2D1::RectF(l.content.right-20*scale-bw,l.page_heading.top+2*scale,l.content.right-20*scale,l.page_heading.top+34*scale);
        }
        section(I::UilSecStart);
        {
            const float inner_l = grid ? left : left+16*scale;
            const float inner_r = grid ? right : right-16*scale;
            const float gap=12*scale;
            const bool stack=right-left<620*scale;
            if (grid) {
                const float w = (inner_r - inner_l - gap) * 0.48f;
                const float preview_w = (std::min)(440*scale, w-24*scale);
                const float preview_h = preview_w * 10.0f / 16.0f;
                const float h = preview_h + 108*scale;
                const float side_h = (h-gap)*0.5f;
                const int selected = std::clamp(vm.settings_uil_mode, 0, 2);
                l.uil_start_row = D2D1::RectF(left, y, right, y+h);
                for (int i=0, slot=0; i<3; ++i) {
                    if (i == selected) {
                        l.uil_card[i] = D2D1::RectF(left, y, left+w, y+h);
                        const float x = left + (w-preview_w)*0.5f;
                        l.uil_preview[i] = D2D1::RectF(x, y+12*scale, x+preview_w, y+12*scale+preview_h);
                    } else {
                        const float top = y + slot++ * (h+gap)*0.5f;
                        const float x = left+w+gap;
                        const float ph = (side_h-24*scale);
                        l.uil_card[i] = D2D1::RectF(x, top, right, top+side_h);
                        l.uil_preview[i] = D2D1::RectF(x+12*scale, top+12*scale,
                                                     x+12*scale+ph*1.6f, top+side_h-12*scale);
                    }
                }
                y += h + gap;
                group_top = y;
            } else if(!stack) {
                const float cw=(inner_r-inner_l-2*gap)/3, pw=cw-24*scale, ph=pw*10.0f/16.0f;
                const auto r=row((16*scale+12*scale+ph+10*scale+24*scale+40*scale+12*scale+16*scale)/scale);
                l.uil_start_row=r;
                for(int i=0;i<3;++i) {
                    l.uil_card[i]=D2D1::RectF(inner_l+i*(cw+gap),r.top+16*scale,inner_l+i*(cw+gap)+cw,r.bottom-16*scale);
                    l.uil_preview[i]=D2D1::RectF(l.uil_card[i].left+12*scale,l.uil_card[i].top+12*scale,l.uil_card[i].right-12*scale,l.uil_card[i].top+12*scale+ph);
                }
            } else {
                const auto r=row(16+3*92+2*12+16);
                l.uil_start_row=r;
                for(int i=0;i<3;++i) {
                    const float top=r.top+16*scale+i*104*scale;
                    l.uil_card[i]=D2D1::RectF(inner_l,top,inner_r,top+92*scale);
                    l.uil_preview[i]=D2D1::RectF(inner_l+12*scale,top+12*scale,inner_l+120*scale,top+12*scale+67.5f*scale);
                }
            }
        }
        {
            // The diff bar: unchanged, or 自定义 with a chip per changed option and 恢复.
            if(vm.settings_uil_diff.empty()) l.uil_diff_row=row(52);
            else {
                static constexpr I kModeNames[]={I::SetupModeZen,I::SetupModeStandard,I::SetupModePro};
                std::wstring restore=l10n::Get(I::UilRestoreTo);
                if(const auto at=restore.find(L"{mode}"); at!=std::wstring::npos) restore.replace(at,6,l10n::Get(kModeNames[std::clamp(vm.settings_uil_mode,0,2)]));
                const float rw=painter ? painter->MeasureButtonWidth(restore) : 120*scale;
                const float chip_l=left+46*scale, chip_r=narrow ? right-16*scale : right-32*scale-rw;
                float cx=chip_l, cy=40*scale;
                std::vector<D2D1_RECT_F> chips;
                for(const int id:vm.settings_uil_diff) {
                    const auto label=l10n::Get(static_cast<I>(id));
                    const float w=(std::max)(36*scale,(painter ? painter->MeasureButtonWidth(label) : (label.size()*13.0f+24)*scale)+(glass ? 6.0f : -8.0f)*scale);
                    if(cx>chip_l && cx+w>chip_r) { cx=chip_l; cy+=30*scale; }
                    chips.push_back(D2D1::RectF(cx,cy,cx+w,cy+24*scale));
                    cx+=w+6*scale;
                }
                const float chips_bottom=cy+24*scale+14*scale;
                const auto r=row((chips_bottom+(narrow ? 44*scale : 0.0f))/scale);
                l.uil_diff_row=r;
                for(auto c:chips) { c.top+=r.top; c.bottom+=r.top; l.uil_chip.push_back(c); }
                l.uil_restore=narrow ? D2D1::RectF(chip_l,r.bottom-44*scale,chip_l+rw,r.bottom-12*scale)
                                     : D2D1::RectF(right-16*scale-rw,r.top+12*scale,right-16*scale,r.top+44*scale);
            }
        }
        // 三套有什么不同: one card, a header row and eleven rows of three columns.
        section(I::UilSecCompare);
        {
            const float label_w=(narrow ? 72.0f : 96.0f)*scale, inner_l=left+8*scale, inner_r=right-8*scale;
            const float col_w=(inner_r-inner_l-label_w)/3;
            float ys[13]{};
            float cy=8*scale;
            ys[0]=cy; cy+=40*scale;
            for(int r=0;r<11;++r) {
                ys[r+1]=cy;
                float h=20*scale;
                for(int k=0;k<4;++k) {
                    const float wdt=(k==0 ? label_w : col_w)-20*scale;
                    if(painter) h=(std::max)(h,painter->MeasureWrappedCaptionHeight(l10n::Get(kUilCompare[r][k]),wdt));
                }
                cy+=h+16*scale;
            }
            const auto card=row((cy+8*scale)/scale);
            l.uil_cmp_card=card;
            for(int k=0;k<12;++k) l.uil_cmp_y[k]=card.top+ys[k];
            l.uil_cmp_y[12]=card.top+cy;
            l.uil_cmp_x[0]=inner_l; l.uil_cmp_x[1]=inner_l+label_w;
            for(int k=2;k<5;++k) l.uil_cmp_x[k]=l.uil_cmp_x[1]+(k-1)*col_w;
        }
        section(I::UilSecWindow);
        l.uil_seg_card[0]=row(seg_h); fitted_segments(l.uil_seg_card[0],l.uil_seg[0],{I::LayoutSegDocked,I::LayoutSegFloating,I::LayoutSegHidden});
        if (grid) {
            pair_cards(l.uil_side_card, l.uil_full_card, 124.0f);
            segments(l.uil_side_card, l.uil_side, 2, 300);
            segments(l.uil_full_card, l.uil_full, 2, 300);
        } else {
            l.uil_side_card=row(seg_h,true); fitted_segments(l.uil_side_card,l.uil_side,{I::UilSegLeft,I::UilSegRight});
            l.uil_full_card=row(seg_h,true); fitted_segments(l.uil_full_card,l.uil_full,{I::LayoutSegOff,I::SetupOn});
        }
        if (grid) {
            pair_cards(l.uil_lite_card, l.uil_tray_card, 124.0f);
            segments(l.uil_lite_card, l.uil_lite, 2, 300);
            segments(l.uil_tray_card, l.uil_tray, 2, 300);
        } else {
            l.uil_lite_card=row(seg_h,true); fitted_segments(l.uil_lite_card,l.uil_lite,{I::UilSegLite,I::UilSegFull});
            l.uil_tray_card=row(seg_h,true); fitted_segments(l.uil_tray_card,l.uil_tray,{I::UilSegTrayAlways,I::UilSegTrayOnUse});
        }
        if (grid) {
            pair_cards(l.uil_details_card, l.uil_ext_card, 124.0f);
            segments(l.uil_details_card, l.uil_details, 2, 300);
            segments(l.uil_ext_card, l.uil_ext, 2, 300);
        } else {
            l.uil_details_card=row(seg_h,true); fitted_segments(l.uil_details_card,l.uil_details,{I::UilSegRight,I::UilSegBottom});
            l.uil_ext_card=row(seg_h,true); fitted_segments(l.uil_ext_card,l.uil_ext,{I::UilSegRight,I::UilSegBottom});
        }
        l.uil_cards_card=row(seg_h,true); fitted_segments(l.uil_cards_card,l.uil_cards,{I::LayoutSegOff,I::SetupOn});
        l.uil_toggle_row[0]=row(64);        // 标签页
        if (grid) {
            pair_cards(l.uil_tablayout_card, l.uil_tabrows_card, 124.0f);
            segments(l.uil_tablayout_card, l.uil_tablayout, 4, 300);
            segments(l.uil_tabrows_card, l.uil_tabrows, 3, 300);
        } else {
            l.uil_tablayout_card=row(seg_h,true); fitted_segments(l.uil_tablayout_card,l.uil_tablayout,{I::UilTabList,I::TabLayoutScroll,I::UilTabGrid,I::UilTabFit});
            l.uil_tabrows_card=row(seg_h,true); fitted_segments(l.uil_tabrows_card,l.uil_tabrows,{I::TabRowsTwo,I::TabRowsThree,I::TabRowsFour});
        }
        l.uil_seg_card[2]=row(seg_h); fitted_segments(l.uil_seg_card[2],l.uil_seg[2],{I::LayoutSegOwnRow,I::LayoutSegInTitle});
        l.uil_addr_title_card=row(seg_h,true); fitted_segments(l.uil_addr_title_card,l.uil_addr_title,{I::LayoutSegOff,I::SetupOn});
        l.uil_seg_card[1]=row(seg_h); fitted_segments(l.uil_seg_card[1],l.uil_seg[1],{I::LayoutSegFullCommands,I::LayoutSegInlineCommands,I::LayoutSegCollapsed});
        if (grid) {
            pair_cards(l.uil_cmd_card, l.uil_labels_card, 124.0f);
            segments(l.uil_cmd_card, l.uil_cmd, 2, 300);
            segments(l.uil_labels_card, l.uil_labels, 2, 300);
        } else {
            l.uil_cmd_card=row(seg_h,true); fitted_segments(l.uil_cmd_card,l.uil_cmd,{I::LayoutSegTop,I::UilSegBottom});
            l.uil_labels_card=row(seg_h,true); fitted_segments(l.uil_labels_card,l.uil_labels,{I::UilSegShowText,I::UilSegIconOnly});
        }
        l.uil_toggle_row[6]=row(64);        // 选中时的快捷操作
        switch_pair(l.uil_toggle_row[2], l.uil_toggle_row[3]);
        section(I::UilSecList);
        l.uil_seg_card[4]=row(seg_h); fitted_segments(l.uil_seg_card[4],l.uil_seg[4],{I::UilViewDetails,I::UilViewIcons});
        l.uil_seg_card[3]=row(seg_h); fitted_segments(l.uil_seg_card[3],l.uil_seg[3],{I::LayoutSegCompact,I::LayoutSegStandard,I::LayoutSegRoomy});
        switch_pair(l.uil_toggle_row[5], l.uil_toggle_row[7]);
        // 尺寸: 侧边栏宽度, 列表行高, 搜索框宽度 sliders (concept v5's 尺寸 group).
        section(I::UilSecSize);
        for(int k=0;k<3;++k) { l.uil_size_card[k]=row(seg_h); segments(l.uil_size_card[k],l.uil_size_row[k],3,282); }
        // 命令栏按钮: the customize picker, then 排序 / 筛选 / 分组.
        section(I::UilSecToolbar);
        {
            l.uil_tbc_row=row(64);
            const float bw=button_w(I::UilTbcOpen,96);
            l.uil_tbc_button=D2D1::RectF(l.uil_tbc_row.right-16*scale-bw,l.uil_tbc_row.top+16*scale,l.uil_tbc_row.right-16*scale,l.uil_tbc_row.top+48*scale);
            for(int i=0;i<3;++i) l.uil_tbc_toggle[i]=row(64,true);
        }
        section(I::UilSecTitle);
        {
            const int n=(std::min)(static_cast<int>(vm.settings_uil_title.size()),12);
            for(int i=0;i<n;++i) {
                const auto r=row(48);
                l.uil_tb_row[i]=r;
                const bool divider=vm.settings_uil_title[static_cast<size_t>(i)].first<0;
                l.uil_tb_switch[i]=divider ? D2D1::RectF(r.right-48*scale,r.top+8*scale,r.right-16*scale,r.top+40*scale)
                                           : D2D1::RectF(r.right-60*scale,r.top+8*scale,r.right-16*scale,r.top+40*scale);
            }
            l.uil_tb_count=n;
            if(vm.settings_uil_title_warn) l.uil_tb_warn=row(narrow ? 76.0f : 58.0f);
            const auto r=row(60);
            l.uil_tb_actions=r;
            const float rw=button_w(I::UilTbReset,96), aw=button_w(I::UilTbAddDivider,110);
            l.uil_tb_reset=D2D1::RectF(r.right-16*scale-rw,r.top+14*scale,r.right-16*scale,r.top+46*scale);
            l.uil_tb_add=D2D1::RectF(l.uil_tb_reset.left-8*scale-aw,r.top+14*scale,l.uil_tb_reset.left-8*scale,r.top+46*scale);
        }
        // 界面方案: export, import, the profile text (view / copy).
        section(I::UilSecProfile);
        {
            for(int i=0;i<3;++i) l.uil_pf_row[i]=row(64);
            const float ew=button_w(I::UilPfExportBtn,88), iw=button_w(I::UilPfImportBtn,88);
            const float cw=button_w(I::UilPfCopy,80)+22*scale, vw=(std::max)(button_w(I::UilPfView,72),button_w(I::UilPfHide,72));
            auto at=[&](D2D1_RECT_F r,float rgt,float w) { return D2D1::RectF(rgt-w,r.top+16*scale,rgt,r.top+48*scale); };
            l.uil_pf_button[0]=at(l.uil_pf_row[0],right-16*scale,ew);
            l.uil_pf_button[1]=at(l.uil_pf_row[1],right-16*scale,iw);
            l.uil_pf_button[3]=at(l.uil_pf_row[2],right-16*scale,cw);
            l.uil_pf_button[2]=at(l.uil_pf_row[2],l.uil_pf_button[3].left-8*scale,vw);
            if(vm.settings_uil_show_profile) {
                const int n=static_cast<int>(std::count(vm.settings_uil_profile.begin(),vm.settings_uil_profile.end(),L'\n'))+1;
                l.uil_pf_text=row(24.0f+n*17.0f,true);
            }
        }
    } else {
        section(I::SettingsSecDelete);
        l.confirm_delete_row=row(64);

        section(I::SettingsSecStaging);
        if (grid) {
            pair_cards(l.shelf_shake_row, l.shelf_sensitivity_card, 118.0f);
            segments(l.shelf_sensitivity_card, l.shelf_sensitivity_row, 3, 280);
            pair_cards(l.shelf_position_card, l.tray_icon_card, 118.0f);
            segments(l.shelf_position_card, l.shelf_position_row, 3, 280);
            segments(l.tray_icon_card, l.tray_icon_row, 3, 280);
            switch_pair(l.shelf_auto_hide_row, l.tray_hide_row);
        } else {
            l.shelf_shake_row=row(64);
            l.shelf_sensitivity_card=row(seg_h,true); fitted_segments(l.shelf_sensitivity_card,l.shelf_sensitivity_row,{I::SettingsShelfSensLow,I::SettingsShelfSensMed,I::SettingsShelfSensHigh});
            l.shelf_position_card=row(seg_h); fitted_segments(l.shelf_position_card,l.shelf_position_row,{I::SettingsShelfPosCursor,I::SettingsShelfPosLast,I::SettingsShelfPosRightEdge});
            l.shelf_auto_hide_row=row(64);
            l.tray_icon_card=row(seg_h); fitted_segments(l.tray_icon_card,l.tray_icon_row,{I::SettingsTraySmall,I::SettingsTrayStandard,I::SettingsTrayLarge});
            l.tray_hide_row=row(64);
        }

        section(I::SettingsSecChanges);
        l.change_tracking_row=row(64);
        l.change_days_row=row(seg_h,true); fitted_segments(l.change_days_row,l.change_days,{I::ChangeToday,I::ChangeLast3Days,I::ChangeLast7Days});
        l.recent_items_row=row(64);

        section(I::SidebarNetworkLocations);
        l.lan_discovery_row=row(64);
        l.lan_cache_card=row(seg_h,true); fitted_segments(l.lan_cache_card,l.lan_cache_row,{I::LanCache10Min,I::LanCache1Hour,I::LanCacheSession});
        switch_pair(l.network_recent_row, l.hidden_shares_row);
        l.network_clear_row=row(64);
        {
            const float bw=button_w(I::Clear,72);
            l.network_clear_button=D2D1::RectF(l.network_clear_row.right-16*scale-bw,l.network_clear_row.top+16*scale,
                                               l.network_clear_row.right-16*scale,l.network_clear_row.top+48*scale);
        }
    }
    end_group();
    y+=14*scale; l.footer=D2D1::RectF(left,y,right,y+28*scale); y+=28*scale+16*scale;
    return y;
}

float LayoutSettingsContent(SettingsLayout& l, const WindowViewModel& vm, float scale,
                           float y, const fluent::Painter* painter) {
    const float left=l.content.left+20*scale,right=l.content.right-20*scale;
    const bool narrow=right-left<560*scale;
    auto row=[&](float h) { auto r=D2D1::RectF(left,y,right,y+h*scale);y=r.bottom;return r; };
    y+=14*scale; l.section[1]=row(28);
    l.content_header=row(72);
    l.content_types=row(narrow ? 236.0f : 160.0f);
    if(vm.settings_content_folders.empty()) l.content_empty=row(84);
    else if (!vm.settings_content_instant) {
        auto r=row(52);
        const float bw=painter ? painter->MeasureButtonWidth(l10n::Get(vm.settings_content_paused ? l10n::StringId::ContentIndexResume : l10n::StringId::ContentIndexPause)) : 150*scale;
        l.content_pause=D2D1::RectF(left+16*scale,r.top+10*scale,left+16*scale+bw,r.bottom-10*scale);
    }
    l.content_options=row(64);
    if(!vm.settings_content_instant && !vm.settings_content_folders.empty()) l.content_rebuild=row(64);
    l.group[1]=D2D1::RectF(left,l.content_header.top,right,y);
    y+=8*scale; l.footer=row(40);
    y+=24*scale;
    return y;
}

// ---- 预览增强包 page (5) ---------------------------------------------------
// Texts shared by layout (measuring) and drawing. l10n::Pick converts to
// Traditional Chinese at run time, like the Quick Look format catalog.
namespace pack_text {
inline const wchar_t* Title() { return l10n::Get(l10n::StringId::QuickPreview).c_str(); }
inline const wchar_t* Intro() { return l10n::Get(l10n::StringId::HoverOverOrPressSpaceToPreviewFilesChooseHowExploreFormatSup).c_str(); }
inline const wchar_t* TriggerSection() { return l10n::Get(l10n::StringId::PreviewTrigger).c_str(); }
inline const wchar_t* TriggerTitle() { return l10n::Get(l10n::StringId::OpenPreviews).c_str(); }
inline const wchar_t* TriggerDesc(int trigger) {
    return trigger == 1
        ? l10n::Get(l10n::StringId::SelectAFileAndPressSpace).c_str()
        : l10n::Get(l10n::StringId::RestThePointerOnAFileForAPreviewCardSpaceStillOpensTheFullPr).c_str();
}
inline const wchar_t* TriggerChoice(int i) {
    return i == 0 ? l10n::Get(l10n::StringId::Hover).c_str() : l10n::Get(l10n::StringId::Space).c_str();
}
inline const wchar_t* DelayTitle() { return l10n::Get(l10n::StringId::HoverDelay).c_str(); }
inline const wchar_t* DelayDesc() { return l10n::Get(l10n::StringId::HowLongThePointerRestsBeforeTheCardAppears).c_str(); }
inline const wchar_t* DelayChoice(int i) {
    if (i == 0) return l10n::Get(l10n::StringId::S03S).c_str();
    if (i == 1) return l10n::Get(l10n::StringId::S05S).c_str();
    return l10n::Get(l10n::StringId::S08S).c_str();
}
inline const wchar_t* SizeTitle() { return l10n::Get(l10n::StringId::CardSize).c_str(); }
inline const wchar_t* SizeDesc() {
    return l10n::Get(l10n::StringId::FollowsTheContentSShapeHoldCtrlToEnlarge).c_str();
}
inline const wchar_t* SizeChoice(int i) {
    if (i == 0) return l10n::Get(l10n::StringId::UiFontSmall).c_str();
    if (i == 1) return l10n::Get(l10n::StringId::Medium).c_str();
    if (i == 2) return l10n::Get(l10n::StringId::UiFontLarge).c_str();
    return l10n::Get(l10n::StringId::HoverSizeXLarge).c_str();
}
inline const wchar_t* HoldTitle() { return l10n::Get(l10n::StringId::HoldPreviewTitle).c_str(); }
inline const wchar_t* HoldDesc() { return l10n::Get(l10n::StringId::HoldPreviewDesc).c_str(); }
inline const wchar_t* HoldChoice(int i) {
    if (i == 0) return l10n::Get(l10n::StringId::HoldPreviewOff).c_str();
    return DelayChoice(i - 1);
}
inline const wchar_t* WindowSection() { return l10n::Get(l10n::StringId::PreviewWindowSection).c_str(); }
inline const wchar_t* WindowSizeTitle() { return l10n::Get(l10n::StringId::PreviewSizeTitle).c_str(); }
inline const wchar_t* WindowSizeDesc() { return l10n::Get(l10n::StringId::PreviewSizeDesc).c_str(); }
inline const wchar_t* WindowSizeChoice(int i) {
    using I = l10n::StringId;
    static constexpr I ids[5] = {I::PreviewSizeFit, I::PreviewSizeStandard, I::PreviewSizeLarge,
                                 I::PreviewSizeMaximized, I::PreviewSizeFullScreen};
    return l10n::Get(ids[i < 0 || i > 4 ? 0 : i]).c_str();
}
inline const wchar_t* RememberTitle() { return l10n::Get(l10n::StringId::PreviewRememberSize).c_str(); }
inline const wchar_t* RememberDesc() { return l10n::Get(l10n::StringId::PreviewRememberDesc).c_str(); }
inline const wchar_t* SpaceTitle() { return l10n::Get(l10n::StringId::PreviewSpaceTitle).c_str(); }
inline const wchar_t* SpaceDesc() { return l10n::Get(l10n::StringId::PreviewSpaceDesc).c_str(); }
inline const wchar_t* SpaceChoice(int i) {
    return i == 0 ? l10n::Get(l10n::StringId::PreviewSpaceClose).c_str()
                  : l10n::Get(l10n::StringId::PreviewSpacePlay).c_str();
}
inline const wchar_t* LoopTitle() { return l10n::Get(l10n::StringId::PreviewLoopTitle).c_str(); }
inline const wchar_t* LoopDesc() { return l10n::Get(l10n::StringId::PreviewLoopDesc).c_str(); }
inline const wchar_t* LoopChoice(int i) {
    if (i == 0) return l10n::Get(l10n::StringId::PreviewLoopAnimations).c_str();
    if (i == 1) return l10n::Get(l10n::StringId::PreviewLoopAll).c_str();
    return l10n::Get(l10n::StringId::PreviewLoopNone).c_str();
}
inline const wchar_t* PacksSection() { return l10n::Get(l10n::StringId::PreviewPacks).c_str(); }
inline const wchar_t* PacksIntro() { return l10n::Get(l10n::StringId::PacksPageIntro).c_str(); }
inline const wchar_t* ManagePacks() { return l10n::Get(l10n::StringId::ManagePacks).c_str(); }
inline const wchar_t* SearchSection() { return l10n::Get(l10n::StringId::PackSearchSection).c_str(); }
inline const wchar_t* ContentTitle() { return l10n::Get(l10n::StringId::ContentPackTitle).c_str(); }
inline const wchar_t* ContentDesc() { return l10n::Get(l10n::StringId::ContentPackDesc).c_str(); }
inline const wchar_t* ContentMeta() { return l10n::Get(l10n::StringId::ContentPackMeta).c_str(); }
inline const wchar_t* OcrTitle() { return l10n::Get(l10n::StringId::OcrPackTitle).c_str(); }
inline const wchar_t* OcrDesc() { return l10n::Get(l10n::StringId::OcrPackDesc).c_str(); }
inline const wchar_t* ComingSoon() { return l10n::Get(l10n::StringId::PackComingSoon).c_str(); }
// app::ContentPackState: 0 bundled (dev build), 1 ready, 2 missing, 3 outdated, 4 damaged, 5 unavailable.
inline bool ContentReady(const WindowViewModel& vm) {
    return vm.settings_content_pack_state == 0 || vm.settings_content_pack_state == 1;
}
inline bool ContentAvailable(const WindowViewModel& vm) { return vm.settings_content_pack_state != 5; }
inline const wchar_t* ContentPrimary(const WindowViewModel& vm) {
    return ContentReady(vm) ? l10n::Get(l10n::StringId::ManageContentIndex).c_str()
                            : l10n::Get(l10n::StringId::DownloadAndInstall).c_str();
}
inline std::wstring UpdateAll(int count) {
    return std::wstring(l10n::Get(l10n::StringId::UpdateAllPacks).c_str()) + L" (" + std::to_wstring(count) + L")";
}
inline const wchar_t* FormatsSection() { return l10n::Get(l10n::StringId::Formats).c_str(); }
inline std::wstring FormatsSummary(const WindowViewModel& vm) {
    const int packs = int(vm.settings_pack_media_installed) + int(vm.settings_pack_images_installed) +
                      int(vm.settings_pack_raw_installed);
    int codecs = 0;
    for (int i = 0; i < kPreviewCodecCount; ++i) if (vm.settings_preview_codecs & (1u << i)) ++codecs;
    const auto count = std::to_wstring(PreviewFormatCount());
    std::wstring result = l10n::IsChinese()
        ? l10n::Cn(L"共 ") + count + l10n::Cn(L" 种格式 · 增强包 ") + std::to_wstring(packs) + L"/3"
        : count + L" formats · Preview packs " + std::to_wstring(packs) + L"/3";
    if (vm.settings_preview_codecs & kPreviewCodecsDetected)
        result += std::wstring(l10n::Get(l10n::StringId::SystemExtensions_2).c_str()) + std::to_wstring(codecs) + L"/4";
    else result += l10n::Get(l10n::StringId::CheckingSystemExtensions).c_str();
    return result;
}
inline const wchar_t* FormatsTitle() { return l10n::Get(l10n::StringId::SupportedFormats).c_str(); }
inline const wchar_t* SystemTitle() { return l10n::Get(l10n::StringId::SystemExtensions).c_str(); }
inline const wchar_t* Legend(int source) {
    if (source == 0) return l10n::Get(l10n::StringId::BuiltIn).c_str();
    if (source == 1) return l10n::Get(l10n::StringId::PreviewPack).c_str();
    return l10n::Get(l10n::StringId::PackOrSystemExtension).c_str();
}
inline const wchar_t* LegendNote() { return l10n::Get(l10n::StringId::DashedEnhancedSupportIsNotEnabled).c_str(); }
inline const wchar_t* SystemHint(const WindowViewModel& vm) { return vm.settings_pack_images_installed && vm.settings_pack_images_enabled
    ? l10n::Get(l10n::StringId::TheImagePackIsEnabledItDecodesHEICAVIFWithoutTheCorrespondin).c_str()
    : l10n::Get(l10n::StringId::TheImagePackAlsoSupportsHEICAVIFWithoutAMicrosoftAccount).c_str(); }

inline const wchar_t* OpenFolder() { return l10n::Get(l10n::StringId::OpenFolder).c_str(); }
inline const wchar_t* Media() { return l10n::Get(l10n::StringId::Media).c_str(); }
inline const wchar_t* Advanced() { return l10n::Get(l10n::StringId::Advanced_2).c_str(); }
inline const wchar_t* MediaTitle() { return l10n::Get(l10n::StringId::FFmpegMedia).c_str(); }
inline const wchar_t* MediaDesc() { return l10n::Get(l10n::StringId::ThumbnailsPlayingTimeAndMediaDetailsForVideosWindowsHasNoDec).c_str(); }
inline const wchar_t* MediaMeta() { return l10n::Get(l10n::StringId::LGPL21DecodeOnlyBuildNoGPLParts).c_str(); }
inline const wchar_t* Images() { return l10n::Get(l10n::StringId::Images_2).c_str(); }
inline const wchar_t* ImagesTitle() { return l10n::Get(l10n::StringId::ModernImageFormats).c_str(); }
inline const wchar_t* ImagesDesc() { return l10n::Get(l10n::StringId::PreviewIPhonePhotosHEICAVIFJPEGXLAndHDREXRPicturesWithoutThe).c_str(); }
inline const wchar_t* ImagesMeta() { return l10n::Get(l10n::StringId::LibheifDav1dLibjxlOpenEXRLGPL30BSD).c_str(); }
inline const wchar_t* RawTitle() { return l10n::Get(l10n::StringId::RAWCameraPhotos).c_str(); }
inline const wchar_t* RawDesc() { return l10n::Get(l10n::StringId::UseLibRawForPreviewsAndThumbnailsOfCameraOriginalsSuchAsCR2C).c_str(); }
inline const wchar_t* RawMeta() { return L"LibRaw · LGPL-2.1 / CDDL"; }
inline const wchar_t* Install() { return l10n::Get(l10n::StringId::DownloadAndInstall).c_str(); }
inline const wchar_t* Remove() { return l10n::Get(l10n::StringId::Remove_2).c_str(); }
inline const wchar_t* CustomTitle() { return l10n::Get(l10n::StringId::UseExistingFFmpeg).c_str(); }
inline const wchar_t* CustomDesc() { return l10n::Get(l10n::StringId::OptionalSourceTurnOffToUseThePulseManagedPack).c_str(); }
inline const wchar_t* NoCustom() { return l10n::Get(l10n::StringId::NoFfmpegExeChosen).c_str(); }
inline const wchar_t* Browse() { return l10n::Get(l10n::StringId::Browse).c_str(); }
inline const wchar_t* UseDetected() { return l10n::Get(l10n::StringId::UseFound).c_str(); }
inline const wchar_t* RemoveTitle() { return l10n::Get(l10n::StringId::RemovePacksWhenUninstallingPulse).c_str(); }
inline const wchar_t* RemoveDesc() { return l10n::Get(l10n::StringId::OtherwiseTheyStayAndWorkAgainAfterReinstallingPulse).c_str(); }
inline const wchar_t* AutoUpdateTitle() { return l10n::Get(l10n::StringId::UpdatePreviewPacksAutomatically).c_str(); }
inline const wchar_t* AutoUpdateDesc() { return l10n::Get(l10n::StringId::RunsWithThePulseUpdateCheckAndDownloadsInTheBackground).c_str(); }
inline const wchar_t* Note() { return l10n::Get(l10n::StringId::PacksRunInTheIsolatedPreviewProcessACrashOrTimeoutOnlyAffect).c_str(); }
inline std::wstring Bytes(uint64_t bytes) {
    wchar_t text[48]{};
    if (bytes >= 1024ull * 1024 * 1024) swprintf_s(text, L"%.1f GB", bytes / (1024.0 * 1024 * 1024));
    else if (bytes >= 1024ull * 1024) swprintf_s(text, L"%.0f MB", bytes / (1024.0 * 1024));
    else swprintf_s(text, L"%.0f KB", bytes / 1024.0);
    return text;
}
inline std::wstring Summary(const WindowViewModel& vm) {
    if (!vm.settings_pack_installed) return l10n::Get(l10n::StringId::NoPreviewPacksInstalled).c_str();
    wchar_t text[128]{};
    swprintf_s(text, l10n::Get(l10n::StringId::UInstalledS).c_str(),
               vm.settings_pack_installed, Bytes(vm.settings_pack_bytes).c_str());
    return text;
}
inline std::wstring Found(const std::wstring& path) {
    return std::wstring(l10n::Get(l10n::StringId::Found).c_str()) + path;
}
struct Badge { std::wstring text; fluent::BadgeKind kind = fluent::BadgeKind::Neutral; };
inline Badge ContentBadge(const WindowViewModel& vm) {
    switch (vm.settings_content_pack_state) {
    case 0: return {l10n::Get(l10n::StringId::ContentPackBundled).c_str(), fluent::BadgeKind::Success};
    case 1: return {l10n::Get(l10n::StringId::Installed).c_str(), fluent::BadgeKind::Success};
    case 3: case 4: return {l10n::Get(l10n::StringId::ContentPackRepair).c_str(), fluent::BadgeKind::Warning};
    default: return {l10n::Get(l10n::StringId::NotInstalled).c_str(), fluent::BadgeKind::Neutral};
    }
}
inline Badge OcrBadge() { return {l10n::Get(l10n::StringId::PackPlanned).c_str(), fluent::BadgeKind::Neutral}; }
inline const wchar_t* PrimaryLabel(bool available, bool installed, bool installing) {
    if (installing) return l10n::Get(l10n::StringId::Cancel).c_str();
    if (installed) return Remove();
    return available ? Install() : l10n::Get(l10n::StringId::NotPublished).c_str();
}
inline bool PrimaryEnabled(bool available, bool installed, bool installing) {
    return available || installed || installing;
}
// The AI pack: settings_ai_pack_state holds app::AiPackState (the content
// pack's values). Usable (bundled or installed): 管理 opens the AI page (kSettingsPageAi), which
// holds the uninstall.
inline const wchar_t* AiSection() { return l10n::Get(l10n::StringId::AiPackSection).c_str(); }
inline const wchar_t* AiTitle() { return l10n::Get(l10n::StringId::AiPackTitle).c_str(); }
inline const wchar_t* AiDesc() { return l10n::Get(l10n::StringId::AiPackDesc).c_str(); }
inline const wchar_t* AiMeta() { return l10n::Get(l10n::StringId::AiPackMeta).c_str(); }
inline bool AiInstalled(const WindowViewModel& vm) { return vm.settings_ai_pack_state == 1; }
inline bool AiUsable(const WindowViewModel& vm) { return vm.settings_ai_pack_state == 0 || AiInstalled(vm); }
inline bool AiAvailable(const WindowViewModel& vm) { return vm.settings_ai_pack_state != 5; }
inline Badge AiBadge(const WindowViewModel& vm) {
    switch (vm.settings_ai_pack_state) {
    case 0: return {l10n::Get(l10n::StringId::ContentPackBundled).c_str(), fluent::BadgeKind::Success};
    case 1: return {l10n::Get(l10n::StringId::Installed).c_str(), fluent::BadgeKind::Success};
    case 3: case 4: return {l10n::Get(l10n::StringId::ContentPackRepair).c_str(), fluent::BadgeKind::Warning};
    default: return {l10n::Get(l10n::StringId::NotInstalled).c_str(), fluent::BadgeKind::Neutral};
    }
}
inline const wchar_t* AiPrimary(const WindowViewModel& vm) {
    if (AiUsable(vm) && !vm.settings_ai_pack_installing) return l10n::Get(l10n::StringId::AiManage).c_str();
    return PrimaryLabel(AiAvailable(vm), AiInstalled(vm), vm.settings_ai_pack_installing);
}
inline bool AiPrimaryEnabled(const WindowViewModel& vm) {
    return AiUsable(vm) || PrimaryEnabled(AiAvailable(vm), AiInstalled(vm), vm.settings_ai_pack_installing);
}
inline PackAction AiAction(const WindowViewModel& vm) {
    if (vm.settings_ai_pack_installing) return PackAction::AiCancel;
    return AiUsable(vm) ? PackAction::AiManage : PackAction::AiInstall;
}
// "更新到 1.0.2" beside 卸载 while an installed pack is older than the
// catalog; empty (no button) while it downloads or when it is current.
inline std::wstring UpdateLabel(bool installed, bool installing, const std::wstring& version) {
    if (!installed || installing || version.empty()) return {};
    return std::wstring(l10n::Get(l10n::StringId::UpdateTo).c_str()) + version;
}
inline Badge PackBadge(bool available, bool installed, bool installing, bool enabled, const std::wstring& version) {
    if (installing) return {installed ? l10n::Get(l10n::StringId::Updating).c_str() : l10n::Get(l10n::StringId::Installing).c_str(),
                            fluent::BadgeKind::Accent};
    if (!installed) return {l10n::Pick(available ? L"未安装" : L"尚未发布", available ? L"Not installed" : L"Not published"), fluent::BadgeKind::Neutral};
    if (!enabled) return {l10n::Get(l10n::StringId::Off).c_str(), fluent::BadgeKind::Neutral};
    std::wstring text = l10n::Get(l10n::StringId::Installed).c_str();
    if (!version.empty()) text += L" " + version;
    return {text, fluent::BadgeKind::Success};
}
// The user's own FFmpeg is selected and valid: the pack is not used at all.
inline bool MediaLocalInUse(const WindowViewModel& vm) {
    return vm.settings_pack_use_custom && vm.settings_pack_ffmpeg == 2 && !vm.settings_pack_installing;
}
inline Badge MediaBadge(const WindowViewModel& vm) {
    if (MediaLocalInUse(vm))
        return {l10n::Get(l10n::StringId::MediaPackUnused).c_str(), fluent::BadgeKind::Neutral};
    return PackBadge(vm.settings_pack_media_available, vm.settings_pack_media_installed,
        vm.settings_pack_installing, true, vm.settings_pack_version);
}
inline const wchar_t* Primary(const WindowViewModel& vm) {
    // Nothing to download while the local FFmpeg is used; an installed pack can still be removed.
    if (MediaLocalInUse(vm) && !vm.settings_pack_media_installed) return L"";
    return PrimaryLabel(vm.settings_pack_media_available, vm.settings_pack_media_installed, vm.settings_pack_installing);
}
inline std::wstring MediaNotice(const WindowViewModel& vm) {
    if (!vm.settings_pack_notice.empty() || !MediaLocalInUse(vm)) return vm.settings_pack_notice;
    return l10n::Get(vm.settings_pack_media_installed ? l10n::StringId::MediaPackLocalNoticeInstalled
                                                      : l10n::StringId::MediaPackLocalNotice).c_str();
}
inline std::wstring MediaUpdate(const WindowViewModel& vm) {
    if (MediaLocalInUse(vm)) return {};
    return UpdateLabel(vm.settings_pack_media_installed, vm.settings_pack_installing, vm.settings_pack_update_version);
}
inline const wchar_t* SourceTitle() { return l10n::Get(l10n::StringId::EnableMediaEnhancement).c_str(); }
inline const wchar_t* SourceStatus(const WindowViewModel& vm) {
    if (!vm.settings_pack_use_custom && !vm.settings_pack_media_installed)
        return vm.settings_pack_media_available
            ? l10n::Get(l10n::StringId::NoMediaSourceAvailableDownloadAPackOrChooseExistingFFmpeg).c_str()
            : l10n::Get(l10n::StringId::NoMediaSourceAvailableChooseExistingFFmpeg).c_str();
    if (vm.settings_pack_use_custom && vm.settings_pack_ffmpeg != 2)
        return l10n::Get(l10n::StringId::SourceExistingFFmpegInvalidPathChooseAgain).c_str();
    if (!vm.settings_pack_ffmpeg_enabled)
        return vm.settings_pack_use_custom
            ? l10n::Get(l10n::StringId::OffSelectedSourceExistingFFmpeg).c_str()
            : l10n::Get(l10n::StringId::OffSelectedSourcePulseManagedPack).c_str();
    if (vm.settings_pack_use_custom)
        return l10n::Get(l10n::StringId::SourceExistingFFmpegUserFileNotVerified).c_str();
    return l10n::Get(l10n::StringId::SourcePulseManagedPack).c_str();
}
// "正在下载… 42%" while a pack downloads.
inline std::wstring Downloading(float progress) {
    const int percent = static_cast<int>(progress * 100.0f + 0.5f);
    return std::wstring(l10n::Get(l10n::StringId::Downloading).c_str()) +
           std::to_wstring(percent < 0 ? 0 : percent > 100 ? 100 : percent) + L"%";
}
inline std::wstring Downloading(const WindowViewModel& vm) { return Downloading(vm.settings_pack_progress); }
inline Badge ImagesBadge(const WindowViewModel& vm) {
    return PackBadge(vm.settings_pack_images_available, vm.settings_pack_images_installed,
        vm.settings_pack_images_installing, vm.settings_pack_images_enabled, vm.settings_pack_images_version);
}
inline const wchar_t* ImagesPrimary(const WindowViewModel& vm) {
    return PrimaryLabel(vm.settings_pack_images_available, vm.settings_pack_images_installed, vm.settings_pack_images_installing);
}
inline bool ShowsImagesEnable(const WindowViewModel& vm) { return vm.settings_pack_images_installed; }
inline std::wstring ImagesUpdate(const WindowViewModel& vm) {
    return UpdateLabel(vm.settings_pack_images_installed, vm.settings_pack_images_installing,
                       vm.settings_pack_images_update_version);
}
inline Badge RawBadge(const WindowViewModel& vm) {
    return PackBadge(vm.settings_pack_raw_available, vm.settings_pack_raw_installed,
        vm.settings_pack_raw_installing, vm.settings_pack_raw_enabled, vm.settings_pack_raw_version);
}
inline const wchar_t* RawPrimary(const WindowViewModel& vm) {
    return PrimaryLabel(vm.settings_pack_raw_available, vm.settings_pack_raw_installed, vm.settings_pack_raw_installing);
}
inline bool ShowsRawEnable(const WindowViewModel& vm) { return vm.settings_pack_raw_installed; }
inline std::wstring RawUpdate(const WindowViewModel& vm) {
    return UpdateLabel(vm.settings_pack_raw_installed, vm.settings_pack_raw_installing, vm.settings_pack_raw_update_version);
}
// Switch and path rows exist once there is something to switch.
inline bool ShowsEnable(const WindowViewModel& vm) { return vm.settings_pack_ffmpeg != 0 || vm.settings_pack_use_custom; }
inline bool ShowsPath(const WindowViewModel&) {
    return true;
}
inline bool ShowsDetect(const WindowViewModel& vm) {
    return !vm.settings_pack_detected_path.empty() &&
        _wcsicmp(vm.settings_pack_detected_path.c_str(), vm.settings_pack_custom_path.c_str()) != 0;
}
// 高级 > 下载源 and 测速.
inline const wchar_t* DownloadSourceTitle() { return l10n::Get(l10n::StringId::DownloadSourceTitle).c_str(); }
inline const wchar_t* DownloadSourceDesc() { return l10n::Get(l10n::StringId::DownloadSourceDesc).c_str(); }
// By stored value (app::UpdateSource): 0 自动, 1 GitHub, 2 镜像 1, 3 镜像 2.
inline const wchar_t* SourceName(uint32_t source) {
    using I = l10n::StringId;
    const I ids[] = {I::UpdateSourceAuto, I::UpdateSourceGitHub, I::UpdateSourceMirror1, I::UpdateSourceMirror2};
    return l10n::Get(ids[source < 4 ? source : 0]).c_str();
}
inline const wchar_t* SpeedTestTitle() { return l10n::Get(l10n::StringId::SpeedTestTitle).c_str(); }
inline const wchar_t* SpeedTestDesc() { return l10n::Get(l10n::StringId::SpeedTestDesc).c_str(); }
inline bool SpeedTestRan(const WindowViewModel& vm) {
    for (const int ms : vm.settings_pack_speed_ms) if (ms != -1) return true;
    return false;
}
inline bool SpeedTestRunning(const WindowViewModel& vm) {
    for (const int ms : vm.settings_pack_speed_ms) if (ms == -2) return true;
    return false;
}
inline const wchar_t* SpeedTestButton(const WindowViewModel& vm) {
    return l10n::Get(SpeedTestRan(vm) ? l10n::StringId::SpeedTestAgain : l10n::StringId::SpeedTestStart).c_str();
}
// Milliseconds as "320 ms" / "1.2 s".
inline std::wstring SpeedTime(int ms) {
    wchar_t text[32]{};
    if (ms < 1000) swprintf_s(text, L"%d ms", ms);
    else swprintf_s(text, L"%.1f s", static_cast<double>(ms) / 1000.0);
    return text;
}
// 测速 row `row` (0 镜像 1, 1 镜像 2, 2 GitHub): the source, GitHub with its proxy.
inline std::wstring SpeedRowName(const WindowViewModel& vm, int row) {
    if (row == 0) return SourceName(2);
    if (row == 1) return SourceName(3);
    if (vm.settings_pack_proxy.empty()) return SourceName(1);
    std::wstring text = l10n::Get(l10n::StringId::SpeedTestViaProxy);
    const size_t at = text.find(L"{proxy}");
    if (at != std::wstring::npos) text.replace(at, 7, vm.settings_pack_proxy);
    return text;
}
inline std::wstring SpeedRowStatus(int ms) {
    using I = l10n::StringId;
    if (ms == -1) return l10n::Get(I::SpeedTestNotRun);
    if (ms == -2) return l10n::Get(I::SpeedTestRunning);
    if (ms < 0) return l10n::Get(I::SpeedTestFail);
    std::wstring text = l10n::Get(I::SpeedTestOk);
    const size_t at = text.find(L"{time}");
    if (at != std::wstring::npos) text.replace(at, 6, SpeedTime(ms));
    return text;
}
} // namespace pack_text

namespace store_text {
struct StatusNotice {
    std::wstring_view text;
    fluent::InfoBarKind kind = fluent::InfoBarKind::Informational;
};
inline StatusNotice Notice(const ExtensionStoreView& view, bool browse, bool installed) {
    using N = ExtensionStoreView::NoticeKind;
    using K = fluent::InfoBarKind;
    if (!view.notice.empty()) {
        const auto kind = view.notice_kind == N::Error ? K::Error : view.notice_kind == N::Warning ? K::Warning
            : view.notice_kind == N::Success ? K::Success : K::Informational;
        return {view.notice, kind};
    }
    if (installed && !view.installed_error.empty()) return {view.installed_error, K::Error};
    if (browse && view.state == ExtensionStoreView::State::Offline && !view.install_completed)
        return {l10n::Get(l10n::StringId::StoreOfflineDesc), K::Warning};
    return {};
}
inline StatusNotice RestartNotice(const ExtensionStoreView& view) {
    const bool installed = view.install_completed && view.pending_restart;
    return {l10n::Get(installed ? l10n::StringId::ExtensionStoreInstalledRestart : l10n::StringId::StoreRestart),
        installed ? fluent::InfoBarKind::Success : fluent::InfoBarKind::Warning};
}
inline bool CanRestart(const ExtensionStoreView& view) { return !view.installed_busy; }
inline const std::wstring& State(const ExtensionStoreView& view) {
    using I = l10n::StringId;
    switch (view.state) {
    case ExtensionStoreView::State::Loading: return l10n::Get(I::StoreLoading);
    case ExtensionStoreView::State::Online:
    case ExtensionStoreView::State::Offline:
        if (view.catalog_refreshing) return l10n::Get(I::StoreCatalogChecking);
        return l10n::Get(view.state == ExtensionStoreView::State::Online ? I::StoreOnline : I::StoreOffline);
    case ExtensionStoreView::State::Failed: return l10n::Get(I::StoreFailed);
    default: return l10n::Get(I::StoreIdle);
    }
}
inline bool CanRefresh(const ExtensionStoreView& view) {
    return !view.busy && view.state != ExtensionStoreView::State::Loading;
}
inline bool CanRefreshInstalled(const ExtensionStoreView& view) {
    return !view.installed_busy && !view.installed_loading;
}
inline bool CanInstallFromFile(const ExtensionStoreView& view) {
    return !view.busy && !view.installed_busy;
}
inline const std::wstring& Developer(const ExtensionStoreView& view) {
    return l10n::Get(view.developer_mode ? l10n::StringId::StoreDeveloperOn : l10n::StringId::StoreDeveloper);
}
inline const std::wstring& Tab(int index) {
    using I = l10n::StringId;
    return l10n::Get(index == 0 ? I::StoreBrowse : index == 1 ? I::StoreInstalled : I::StoreManage);
}
inline const std::wstring& InstalledIntro() { return l10n::Get(l10n::StringId::StoreInstalledIntro); }
inline const std::wstring& InstalledBadge(const InstalledExtensionItem& item) {
    if (item.development_index >= 0) return l10n::Get(l10n::StringId::StoreDevBadge);
    return l10n::Get(item.enabled ? l10n::StringId::StoreExtensionEnabled : l10n::StringId::StoreExtensionDisabled);
}
}

#include "settings_layout_store.h"

float LayoutSettingsInstalled(SettingsLayout& l, const WindowViewModel& vm, float s,
                              float y, const fluent::Painter* painter) {
    using I = l10n::StringId;
    const auto& view = vm.settings_store_view;
    const float left = l.content.left + 20*s, right = l.content.right - 20*s;
    const float font = static_cast<float>(vm.settings_ui_font_scale)/100;
    const float bh = 32*s*font;
    auto height = [&](std::wstring_view value, float width) {
        return value.empty() ? 0.0f : painter ? painter->MeasureWrappedCaptionHeight(value, (std::max)(1.0f,width)) : 40*s*font;
    };
    auto width = [&](std::wstring_view value) {
        return painter ? painter->MeasureButtonWidth(value) : 144*s*font;
    };
    auto caption = [&](std::wstring_view value, float inset = 0.0f) {
        const auto r = D2D1::RectF(left+inset,y,right-inset,y+height(value,right-left-2*inset));
        y = r.bottom+20*s; return r;
    };
    store_view::LayoutSearch(l,s,font,y);
    l.store_refresh = D2D1::RectF(left,y,(std::min)(right,left+width(l10n::Get(I::Refresh))),y+bh);
    {
        const float fw = (std::min)(right - left, width(l10n::Get(I::StoreInstallFromFile)));
        if (l.store_refresh.right + 8*s + fw <= right) {
            l.store_install_file = D2D1::RectF(l.store_refresh.right + 8*s, y, l.store_refresh.right + 8*s + fw, y + bh);
        } else {
            l.store_install_file = D2D1::RectF(left, l.store_refresh.bottom + 8*s, left + fw, l.store_refresh.bottom + 8*s + bh);
        }
        // 开发者: developer mode switch and 从文件夹加载 (menu), after 从文件安装.
        const float dw = (std::min)(right - left, width(store_text::Developer(view)));
        if (l.store_install_file.right + 8*s + dw <= right) {
            l.store_developer = D2D1::RectF(l.store_install_file.right + 8*s, l.store_install_file.top,
                l.store_install_file.right + 8*s + dw, l.store_install_file.bottom);
        } else {
            l.store_developer = D2D1::RectF(left, l.store_install_file.bottom + 8*s, left + dw, l.store_install_file.bottom + 8*s + bh);
        }
    }
    y = (std::max)((std::max)(l.store_refresh.bottom, l.store_install_file.bottom), l.store_developer.bottom)+12*s;
    if (view.installed_loading) l.store_state = caption(l10n::Get(I::StoreInstalledLoading));
    else if (!view.installed_error.empty()) l.store_state = caption(l10n::Get(I::StoreInstalledFailed));
    store_view::LayoutStatusBanners(l, view, false, true, false, left, right, s, font, y, painter);
    if (view.installed.empty() && !view.installed_loading && view.installed_error.empty()) {
        l.store_empty = caption(l10n::Get(I::StoreInstalledEmpty),16*s);
    }
    l.installed_items.resize(view.installed.size());
    size_t displayed=0;
    for (size_t installed_index=0;installed_index<view.installed.size();++installed_index) {
        const auto& item=view.installed[installed_index];
        if(!store_view::Contains(item.name,view.search) && !store_view::Contains(item.id,view.search) && !store_view::Contains(item.publisher,view.search)) continue;
        ++displayed;
        SettingsLayout::InstalledCard c;
        const float tl=left+72*s, tr=right-16*s;
        const auto catalog=std::find_if(view.items.begin(),view.items.end(),[&](const auto& value) {
            return std::wstring(value.id.begin(),value.id.end())==item.id && store_view::HasSettings(view,value);
        });
        const bool settings=catalog!=view.items.end();
        const float settings_w=settings ? width(l10n::Get(I::Settings)) : 0;
        const float actions_w=40*s+32*s+(settings ? settings_w+8*s : 0)+8*s;
        const bool inline_actions=right-left >= 760*s*font && tr-tl-actions_w >= 280*s*font;
        const float text_right=inline_actions ? tr-actions_w-20*s : tr;
        const float tw=text_right-tl;
        float cy=y+14*s, fx=tl, line_bottom=cy;
        c.icon=D2D1::RectF(left+14*s,cy,left+58*s,cy+44*s);
        auto flowing_field=[&](std::wstring_view value,bool badge=false) {
            if(value.empty()) return D2D1::RectF();
            const float fw=(std::min)(tw,painter ? (badge ? painter->MeasureBadgeWidth(value) : painter->MeasureButtonWidth(value)) :
                (static_cast<float>(value.size())*7+16)*s*font);
            if(fx>tl && fx+fw>text_right) {fx=tl;cy=line_bottom+4*s;}
            const float fh=badge ? 24*s*font : (std::max)(22*s*font,height(value,fw));
            const auto r=D2D1::RectF(fx,cy,fx+fw,cy+fh);
            fx=r.right+8*s; line_bottom=(std::max)(line_bottom,r.bottom); return r;
        };
        c.name=flowing_field(item.name);
        c.version=flowing_field(item.version);
        c.badge=flowing_field(store_text::InstalledBadge(item),true);
        cy=line_bottom+4*s; fx=tl;
        c.id=flowing_field(item.id);
        c.publisher=flowing_field(item.publisher);
        cy=line_bottom+4*s;
        auto description=[&](std::wstring_view value) {
            if(value.empty()) return D2D1::RectF();
            const auto r=D2D1::RectF(tl,cy,text_right,cy+height(value,tw));
            cy=r.bottom+4*s; return r;
        };
        if(item.native_code) c.native_code=description(l10n::Get(I::StoreNativeCode));
        c.status=description(item.status); c.notice=description(item.notice);
        const float text_bottom=(std::max)(cy,c.icon.bottom);
        float ax=inline_actions ? tr-actions_w : left+14*s;
        const float actions_left=ax;
        float ay=inline_actions ? y+14*s : text_bottom+8*s;
        float actions_bottom=ay;
        auto action=[&](float requested,bool toggle=false) {
            const float aw=(std::min)(tr-actions_left,requested);
            if(ax>actions_left && ax+aw>tr) {ax=actions_left;ay=actions_bottom+8*s;}
            const float ah=toggle ? 20*s : bh;
            const auto r=D2D1::RectF(ax,ay+(bh-ah)/2,ax+aw,ay+(bh+ah)/2);
            ax=r.right+8*s; actions_bottom=(std::max)(actions_bottom,ay+bh); return r;
        };
        if(settings) c.settings=action(settings_w);
        if(item.development_index < 0) { if(item.enabled) c.disable=action(40*s,true); else c.enable=action(40*s,true); }
        c.more=action(32*s);
        c.bounds=D2D1::RectF(left,y,right,(std::max)(text_bottom,actions_bottom)+14*s);
        l.installed_items[installed_index]=c; y=c.bounds.bottom+8*s;
    }
    if(displayed==0 && !view.installed.empty() && !view.search.empty()) l.store_no_match=caption(l10n::Get(I::StoreNoMatch),16*s);
    return y+24*s;
}

inline int HitTestSettingsStore(const SettingsLayout& l, const WindowViewModel& vm, float x, float y) {
    if (vm.settings_page != 8) return -1;
    const auto ContainsPt = [](D2D1_RECT_F r,float px,float py) {
        return r.right>r.left && r.bottom>r.top && px>=r.left && px<r.right && py>=r.top && py<r.bottom;
    };
    const auto& view=vm.settings_store_view;
    if (ContainsPt(l.store_restart_button,x,y))
        return store_text::CanRestart(view) ? static_cast<int>(PackAction::StoreRestartNow) : -1;
    if (ContainsPt(l.store_notice_button,x,y))
        return store_text::CanRefresh(view) ? static_cast<int>(PackAction::StoreNoticeRefresh) : -1;
    if (l.ext_detail.on) {
        const auto& d = l.ext_detail;
        const int detail_index = store_view::ActiveDetailItem(view);
        if (ContainsPt(d.crumb, x, y)) return static_cast<int>(PackAction::StoreDetailBack);
        if (detail_index >= 0 && detail_index < static_cast<int>(view.items.size()) &&
            view.items[static_cast<size_t>(detail_index)].action_enabled &&
            ContainsPt(d.install_button, x, y))
            return static_cast<int>(PackAction::StoreDetailInstall);
        if (ContainsPt(d.enable, x, y) || ContainsPt(d.enable_label, x, y)) return static_cast<int>(PackAction::StoreDetailEnable);
        if (ContainsPt(d.more, x, y)) return static_cast<int>(PackAction::StoreDetailMore);
        // Every tab the layout placed (设置, 右键菜单, the plugin's own tabs, 概览, 关于), not the
        // first four: with a plugin tab such as 支持格式, 关于 is the fifth.
        for (int i = 0; i < d.tab_count && i < SettingsLayout::DetailHeader::kMaxTabs; ++i)
            if (ContainsPt(d.tabs[i], x, y)) return d.tab_actions[i];
        if (ContainsPt(d.fact_source, x, y) || ContainsPt(d.about_source, x, y))
            return static_cast<int>(PackAction::SzSource);
        if (ContainsPt(d.fact_homepage, x, y) || ContainsPt(d.about_homepage, x, y))
            return static_cast<int>(PackAction::StoreDetailHomepage);
        return -1;
    }
    if (ContainsPt(l.store_tabs[0],x,y)) return static_cast<int>(PackAction::StoreBrowse);
    if (ContainsPt(l.store_tabs[1],x,y)) return static_cast<int>(PackAction::StoreInstalled);
    if (ContainsPt(l.store_tabs[2],x,y)) return static_cast<int>(PackAction::StoreManage);
    if (!vm.settings_store_browse && vm.settings_store_installed) {
        if (store_text::CanRefreshInstalled(view) && ContainsPt(l.store_refresh,x,y)) return static_cast<int>(PackAction::InstalledRefresh);
        if (store_text::CanInstallFromFile(view) && ContainsPt(l.store_install_file,x,y)) return static_cast<int>(PackAction::StoreInstallFromFile);
        if (store_text::CanInstallFromFile(view) && ContainsPt(l.store_developer,x,y)) return static_cast<int>(PackAction::StoreDeveloper);
        if (view.installed_busy) return -1;
        for (size_t i=0;i<l.installed_items.size() && i<view.installed.size() && i<10000;++i) {
            const auto& c=l.installed_items[i]; const auto& item=view.installed[i];
            const int index=static_cast<int>(i);
            int settings_catalog = -1;
            int detail_catalog = -1;
            for(size_t k=0;k<view.items.size() && k<10000;++k) {
                const auto& catalog=view.items[k];
                if (std::wstring(catalog.id.begin(),catalog.id.end())==item.id) {
                    if (detail_catalog < 0) detail_catalog = static_cast<int>(k);
                    if (store_view::HasSettings(view,catalog) && settings_catalog < 0) settings_catalog = static_cast<int>(k);
                }
            }
            if (ContainsPt(c.settings,x,y))
                return settings_catalog >= 0 ? static_cast<int>(PackAction::StoreItemSettingsBase)+settings_catalog : -1;
            if (ContainsPt(c.enable,x,y))
                return (!item.enabled && item.can_enable) ? static_cast<int>(PackAction::InstalledEnableBase)+index : -1;
            if (ContainsPt(c.disable,x,y))
                return (item.enabled && item.can_disable) ? static_cast<int>(PackAction::InstalledDisableBase)+index : -1;
            if (ContainsPt(c.more,x,y)) return static_cast<int>(PackAction::InstalledMoreBase)+index;
            if (detail_catalog >= 0 && ContainsPt(c.bounds,x,y))
                return static_cast<int>(PackAction::StoreItemDetailBase)+detail_catalog;
        }
        return -1;
    }
    if (!vm.settings_store_browse) return -1;
    if (store_text::CanInstallFromFile(view) && ContainsPt(l.store_install_file,x,y)) return static_cast<int>(PackAction::StoreInstallFromFile);
    for(int i=0;i<ExtensionStoreView::kCategoryCount;++i) if(ContainsPt(l.store_chips[i],x,y)) return static_cast<int>(PackAction::StoreChipBase)+i;
    if(ContainsPt(l.store_failed_sources,x,y)) return static_cast<int>(PackAction::StoreSources);
    // A plugin's full-width card (quick settings or showcase), in its list or as the 精选 slide.
    const auto hit_plugin_cards = [&](float px, float py) -> int {
        for (const auto& gq : l.store_generic_quick) {
            if (gq.quick_index < 0 || static_cast<size_t>(gq.quick_index) >= view.quick_cards.size()) continue;
            if (gq.item_index < 0 || static_cast<size_t>(gq.item_index) >= view.items.size() || gq.item_index >= 10000) continue;
            const auto& qc = view.quick_cards[static_cast<size_t>(gq.quick_index)];
            const auto& item = view.items[static_cast<size_t>(gq.item_index)];
            if (qc.available) {
                for (const auto& ctrl : gq.controls) {
                    if (!ctrl.disabled && ContainsPt(ctrl.bounds, px, py)) return ctrl.action;
                }
            }
            if (item.action_enabled && !item.button_label.empty() && ContainsPt(gq.card.button, px, py))
                return static_cast<int>(PackAction::StoreItemBase) + gq.item_index;
            if (store_view::HasSettings(view, item) && ContainsPt(gq.card.settings, px, py))
                return static_cast<int>(PackAction::StoreItemSettingsBase) + gq.item_index;
            if (py < gq.section.top && ContainsPt(gq.card.bounds, px, py))
                return static_cast<int>(PackAction::StoreItemDetailBase) + gq.item_index;
        }
        for (const auto& sc : l.store_showcases) {
            if (sc.item_index < 0 || static_cast<size_t>(sc.item_index) >= view.items.size() || sc.item_index >= 10000) continue;
            const auto& item = view.items[static_cast<size_t>(sc.item_index)];
            if (ContainsPt(sc.card.button, px, py))  // greyed (not for this Pulse): no click, as on a grid card
                return item.action_enabled && !item.button_label.empty() ? static_cast<int>(PackAction::StoreItemBase) + sc.item_index : -1;
            if (store_view::HasSettings(view, item) && ContainsPt(sc.card.settings, px, py))
                return static_cast<int>(PackAction::StoreItemSettingsBase) + sc.item_index;
            if (ContainsPt(sc.card.bounds, px, py))
                return static_cast<int>(PackAction::StoreItemDetailBase) + sc.item_index;
        }
        return -1;
    };
    if (l.store_featured.on && ContainsPt(l.store_featured.bounds, x, y)) {
        const auto& f = l.store_featured;
        using P = PackAction;
        if (ContainsPt(f.prev, x, y)) return static_cast<int>(P::StoreFeaturedPrev);
        if (ContainsPt(f.next, x, y)) return static_cast<int>(P::StoreFeaturedNext);
        for (size_t i = 0; i < f.dots.size(); ++i)
            if (ContainsPt(f.dots[i], x, y)) return static_cast<int>(P::StoreFeaturedDotBase) + static_cast<int>(i);
        // The slide's own card acts as it does in its list; the rest of the banner is no click
        // of its own, only a place where the pointer holds the banner.
        const int card = hit_plugin_cards(x, y);
        return card >= 0 ? card : static_cast<int>(P::StoreFeaturedCard);
    }
    if (const int card = hit_plugin_cards(x, y); card >= 0) return card;
    for(const auto& c:l.store_packs) {
        const auto info=store_view::Pack(vm,c.pack);
        if(info.action_enabled && ContainsPt(c.button,x,y)) return static_cast<int>(info.action);
        if(!info.secondary.empty() && ContainsPt(c.secondary,x,y)) return static_cast<int>(info.secondary_action);
    }
    if (ContainsPt(l.store_manage,x,y)) return static_cast<int>(PackAction::StoreManage);
    if (store_text::CanRefresh(view) && ContainsPt(l.store_refresh,x,y)) return static_cast<int>(PackAction::StoreRefresh);
    if (view.busy && ContainsPt(l.store_cancel,x,y)) return static_cast<int>(PackAction::StoreCancel);
    for (size_t i=0;i<l.store_items.size() && i<view.items.size() && i<10000;++i) {
        if (ContainsPt(l.store_items[i].button,x,y))
            return (view.items[i].action_enabled && !view.items[i].button_label.empty()) ? static_cast<int>(PackAction::StoreItemBase)+static_cast<int>(i) : -1;
        if (ContainsPt(l.store_items[i].settings,x,y))
            return store_view::HasSettings(view,view.items[i]) ? static_cast<int>(PackAction::StoreItemSettingsBase)+static_cast<int>(i) : -1;
        if (ContainsPt(l.store_items[i].bounds,x,y))
            return static_cast<int>(PackAction::StoreItemDetailBase)+static_cast<int>(i);
    }
    return -1;
}

float LayoutSettingsPacks(SettingsLayout& l, const WindowViewModel& vm, float scale,
                          float y, const fluent::Painter* painter) {
    const float left = l.content.left + 20*scale, right = l.content.right - 20*scale;
    auto row = [&](float h) { auto r = D2D1::RectF(left, y, right, y + h*scale); y = r.bottom; return r; };
    auto button_w = [&](std::wstring_view text) { return painter ? painter->MeasureButtonWidth(text) : 96*scale; };
    auto caption_h = [&](std::wstring_view text, float width) {
        return text.empty() ? 0.0f : painter
            ? painter->MeasureWrappedCaptionHeight(text, (std::max)(40*scale, width)) : 40*scale;
    };
    const float font = static_cast<float>(vm.settings_ui_font_scale) / 100.0f;
    const float open_w = button_w(pack_text::OpenFolder());
    // 快速预览 (page 5): how previews open and which formats they cover, then a
    // card leading to the 增强包 page (8), which holds the packs themselves.
    if (vm.settings_page != 8) {
    // 导语与第一组标题之间留 24（与其他设置页一致）。
    y += caption_h(pack_text::Intro(), right - left) + 24*scale;
    // 预览方式: one card per choice row, segments at the right (below when narrow).
    {
        const bool narrow = right - left < 560*scale;
        auto segments = [&](D2D1_RECT_F r, D2D1_RECT_F* output, int count, float width, bool stack = false) {
            // Inline segments stay centred when a wrapped description makes the row taller.
            const bool below = narrow || stack;
            const float mid = (r.top + r.bottom)*0.5f + 4*scale;
            // 并排卡片里放在下方的分段从标题文字列（+54）开始；窄布局仍贴 +16。
            const float inset = (stack && !narrow ? 54.0f : 16.0f) * scale;
            const auto c = D2D1::RectF(below ? r.left + inset : r.right - (width + 16)*scale,
                below ? r.bottom - 44*scale : mid - 16*scale, r.right - 16*scale,
                below ? r.bottom - 12*scale : mid + 16*scale);
            const float w = (c.right - c.left) / static_cast<float>(count);
            for (int i = 0; i < count; ++i)
                output[i] = D2D1::RectF(c.left + w*static_cast<float>(i), c.top, c.left + w*static_cast<float>(i + 1), c.bottom);
        };
        const float h = narrow ? 112.0f : 64.0f + 8.0f*(font - 1.0f)*4.0f;
        // Row height in DIP: the base height plus any lines the description wraps onto.
        auto fit = [&](std::wstring_view desc, float width, bool stack = false) {
            const bool below = narrow || stack;
            const float base = below && !narrow ? 112.0f : h;
            const float desc_w = below ? right - left - 70*scale
                                       : right - left - 54*scale - (width + 32)*scale;
            const float extra = caption_h(desc, desc_w) - caption_h(L"x", desc_w);
            return base + (std::max)(0.0f, extra) / scale;
        };
        const bool grid = painter && painter->GlassWorkspace() && right-left >= 820*scale*font;
        auto pair = [&](D2D1_RECT_F& a, D2D1_RECT_F& b, std::wstring_view desc_a, std::wstring_view desc_b) {
            const float gap = 12*scale, w = (right-left-gap)*0.5f;
            const float desc_w = w-70*scale;
            const float height = 90*scale + (std::max)({caption_h(desc_a, desc_w), caption_h(desc_b, desc_w), 28*scale});
            a = D2D1::RectF(left, y, left+w, y+height);
            b = D2D1::RectF(right-w, y, right, y+height);
            y += height;
        };
        l.trigger_section = row(28*font);
        if (grid) {
            pair(l.trigger_row, l.hold_row, pack_text::TriggerDesc(vm.settings_preview_trigger), pack_text::HoldDesc());
            segments(l.trigger_row, l.trigger_choice, 2, 220*font, true);
            segments(l.hold_row, l.hold_choice, 4, 300*font, true);
            if (vm.settings_preview_trigger == 0) {
                y += 12*scale;
                pair(l.hover_delay_row, l.hover_size_row, pack_text::DelayDesc(), pack_text::SizeDesc());
                segments(l.hover_delay_row, l.hover_delay_choice, 3, 240*font, true);
                segments(l.hover_size_row, l.hover_size_choice, 4, 300*font, true);
            }
        } else {
            l.trigger_row = row(fit(pack_text::TriggerDesc(vm.settings_preview_trigger), 220*font));
            segments(l.trigger_row, l.trigger_choice, 2, 220*font);
            if (vm.settings_preview_trigger == 0) {
                y += 8*scale;
                l.hover_delay_row = row(fit(pack_text::DelayDesc(), 240*font));
                segments(l.hover_delay_row, l.hover_delay_choice, 3, 240*font);
                y += 8*scale;
                l.hover_size_row = row(fit(pack_text::SizeDesc(), 300*font));
                segments(l.hover_size_row, l.hover_size_choice, 4, 300*font);
            }
            y += 8*scale;
            l.hold_row = row(fit(pack_text::HoldDesc(), 300*font));
            segments(l.hold_row, l.hold_choice, 4, 300*font);
        }
        y += 24*scale;
        // 预览窗口: five sizes need more room before they sit beside the text.
        const bool stack_sizes = right - left < 820*scale;
        l.window_section = row(28*font);
        l.preview_size_row = row(fit(pack_text::WindowSizeDesc(), 420*font, stack_sizes));
        segments(l.preview_size_row, l.preview_size_choice, 5, 420*font, stack_sizes);
        y += 8*scale;
        l.preview_remember_row = row((caption_h(pack_text::RememberDesc(), right - left - 126*scale) + 47*scale) / scale);
        y += (grid ? 12 : 8)*scale;
        if (grid) {
            pair(l.space_row, l.loop_row, pack_text::SpaceDesc(), pack_text::LoopDesc());
            segments(l.space_row, l.space_choice, 2, 260*font, true);
            segments(l.loop_row, l.loop_choice, 3, 320*font, true);
        } else {
            l.space_row = row(fit(pack_text::SpaceDesc(), 260*font));
            segments(l.space_row, l.space_choice, 2, 260*font);
            y += 8*scale;
            l.loop_row = row(fit(pack_text::LoopDesc(), 320*font));
            segments(l.loop_row, l.loop_choice, 3, 320*font);
        }
        y += 24*scale;
    }
    l.preview_section = row(28*font);
    const float header_top = y;
    l.preview_header_title = D2D1::RectF(left + 54*scale, y + 12*scale, right - 48*scale, y + (12 + 26*font)*scale);
    l.preview_header_summary = D2D1::RectF(left + 54*scale, l.preview_header_title.bottom, right - 48*scale,
        l.preview_header_title.bottom + caption_h(pack_text::FormatsSummary(vm), right - left - 102*scale));
    y = l.preview_header_summary.bottom + 12*scale;
    l.disclosure[2] = D2D1::RectF(left, header_top, right, y);
    if (vm.settings_expanded & 4u) {
        l.preview_legend = D2D1::RectF(left + 54*scale, y + 4*scale, right - 16*scale, y + 4*scale);
        float legend_x = l.preview_legend.left, legend_y = l.preview_legend.top;
        for (int i = 0; i < 3; ++i) {
            const float width = painter ? painter->MeasureBadgeWidth(pack_text::Legend(i)) : (i == 2 ? 180 : 100)*scale;
            if (legend_x > l.preview_legend.left && legend_x + width > l.preview_legend.right) {
                legend_x = l.preview_legend.left; legend_y += 30*font*scale;
            }
            l.preview_legend_chip[i] = D2D1::RectF(legend_x, legend_y, (std::min)(legend_x + width, l.preview_legend.right), legend_y + 24*font*scale);
            legend_x += width + 10*scale;
        }
        const bool inline_note = l.preview_legend.right - legend_x > 250*font*scale;
        const float note_left = inline_note ? legend_x + 6*scale : l.preview_legend.left;
        const float note_top = inline_note ? legend_y + 2*scale : legend_y + 32*font*scale;
        l.preview_legend_note = D2D1::RectF(note_left, note_top, right - 16*scale,
            note_top + caption_h(pack_text::LegendNote(), right - 16*scale - note_left));
        y = (std::max)(legend_y + 24*font*scale, l.preview_legend_note.bottom) + 14*scale;
        l.preview_legend.bottom = y;
        l.preview_formats = D2D1::RectF(left, y, right, y);
        y += LayoutPreviewFormats(l.preview_formats, scale, nullptr, nullptr, caption_h);
        l.preview_formats.bottom = y;
    }
    l.preview_group = D2D1::RectF(left, header_top, right, y);
    y += 24*scale; l.preview_codec_section = row(28*font);
    const float codecs_top = y;
    const bool stacked_codecs = right - left < 620*font*scale;
    for (int i = 0; i < kPreviewCodecCount; ++i) {
        const auto info = PreviewCodec(i);
        const bool detected = (vm.settings_preview_codecs & kPreviewCodecsDetected) != 0;
        const bool has = (vm.settings_preview_codecs & (1u << i)) != 0;
        const bool button = detected && !has && info.store_id;
        const auto status = !detected ? l10n::Get(l10n::StringId::Checking).c_str() : has
            ? l10n::Get(l10n::StringId::Installed).c_str() : l10n::Get(l10n::StringId::NotInstalled).c_str();
        const float badge_w = painter ? painter->MeasureBadgeWidth(status) : 110*scale;
        const float bw = button ? button_w(l10n::Get(l10n::StringId::Get).c_str()) : 0;
        const float text_right = stacked_codecs ? right - 16*scale : right - 28*scale - badge_w - (button ? bw + 10*scale : 0);
        const float desc_h = caption_h(info.description, text_right - left - 54*scale);
        const float text_h = 14*scale + 26*font*scale + desc_h;
        const float row_h = (std::max)(64*scale, text_h + (stacked_codecs ? 46 : 12)*scale);
        l.preview_codec_row[i] = row(row_h / scale);
        const auto r = l.preview_codec_row[i];
        l.preview_codec_text[i] = D2D1::RectF(left + 54*scale, r.top + 10*scale, text_right, r.top + text_h);
        const float controls_y = stacked_codecs ? r.bottom - 42*scale : (r.top + r.bottom - 32*scale)/2;
        if (button) l.preview_codec_button[i] = D2D1::RectF(right - 16*scale - bw, controls_y, right - 16*scale, controls_y + 32*scale);
        const float badge_right = button ? l.preview_codec_button[i].left - 10*scale : right - 16*scale;
        l.preview_codec_badge[i] = D2D1::RectF(badge_right - badge_w, controls_y + (32 - 24*font)*scale/2,
                                            badge_right, controls_y + (32 + 24*font)*scale/2);
    }
    l.preview_codec_hint = D2D1::RectF(left + 16*scale, y + 12*scale, right - 16*scale,
        y + 12*scale + caption_h(pack_text::SystemHint(vm), right - left - 32*scale));
    y = l.preview_codec_hint.bottom + 14*scale;
    l.preview_codec_group = D2D1::RectF(left, codecs_top, right, y);
    y += 30*scale; l.pack_section = row(32*font);
    {
        const bool compact = right - left < 560*font*scale;
        l.pack_summary = row(compact ? 116.0f : 76.0f);
        const float manage_w = button_w(pack_text::ManagePacks());
        l.pack_manage = D2D1::RectF(right - 16*scale - manage_w, l.pack_summary.bottom - 48*scale,
                                    right - 16*scale, l.pack_summary.bottom - 16*scale);
    }
    return y + 24*scale;
    }
    if (store_view::ActiveDetailItem(vm.settings_store_view) >= 0) {
        return LayoutExtensionDetail(l,vm,scale,y-44*scale,painter);
    }
    y += caption_h(vm.settings_store_browse ? l10n::Get(l10n::StringId::StoreIntro).c_str()
        : vm.settings_store_installed ? store_text::InstalledIntro().c_str() : pack_text::PacksIntro(), right - left) + 18*scale;
    // Keep a single segmented rail beside the title and search when it
    // fits. Long translations can still use measured, wrapping tabs.
    const float tab_h = 36*font*scale;
    float widths[3]{};
    for (int i=0; i<3; ++i)
        widths[i] = (std::min)(right-left,painter ? painter->MeasureButtonWidth(store_view::Tab(i)) + (i == 1 ? 36*scale : 0) : (i == 1 ? 156 : 120)*font*scale);
    const float cell = (std::max)({110*font*scale, widths[0], widths[1], widths[2]});
    const bool segmented = painter && painter->GlassWorkspace() && right-left >= cell*3;
    const bool search = vm.settings_store_browse || vm.settings_store_installed;
    const bool dock = segmented && font <= 1.10f &&
        right-left >= cell*3+(280*font+(search ? 296 : 16))*scale;
    const float tab_w = dock ? cell : (right-left)/3;
    float tab_x = left;
    if (!dock) {
        for (int i=0;i<3;++i) {
            const float w = segmented ? tab_w : widths[i];
            if (!segmented && tab_x > left && tab_x+w > right) { tab_x=left; y+=tab_h+8*scale; }
            l.store_tabs[i]=D2D1::RectF(tab_x,y,tab_x+w,y+tab_h);
            tab_x+=w+(segmented ? 0 : 4*scale);
        }
        y += tab_h+18*scale;
    }
    if (vm.settings_store_browse) y = LayoutSettingsStore(l,vm,scale,y,painter);
    else if (vm.settings_store_installed) y = LayoutSettingsInstalled(l,vm,scale,y,painter);
    if (dock) {
        const float end = search ? l.store_search.left-16*scale : right;
        const float top = (l.page_heading.top+l.page_heading.bottom-tab_h)/2;
        l.page_heading.right = end-3*tab_w-16*scale;
        for (int i=0; i<3; ++i)
            l.store_tabs[i] = D2D1::RectF(end-(3-i)*tab_w,top,end-(2-i)*tab_w,top+tab_h);
    }
    if (search) return y;
    store_view::LayoutStatusBanners(l, vm.settings_store_view, false, false, false,
        left, right, scale, font, y, painter);
    l.pack_native_settings = row((std::max)(76.0f*scale, 49.0f*scale +
        caption_h(l10n::Get(l10n::StringId::NativeExtensionSettingsIntro).c_str(), (std::max)(1.0f, right-left-126*scale))) / scale);
    y += 8*scale;

    // Summary: how many packs, their disk use and where they live; 全部更新
    // left of 打开文件夹 while some pack has a newer release.
    const bool compact_pack = right - left < 560*font*scale;
    l.pack_summary = row(compact_pack ? 116.0f : 76.0f);
    l.pack_open = D2D1::RectF(right - 16*scale - open_w, l.pack_summary.bottom - 48*scale,
                              right - 16*scale, l.pack_summary.bottom - 16*scale);
    if (vm.settings_pack_updates > 0) {
        const float all_w = button_w(pack_text::UpdateAll(vm.settings_pack_updates));
        l.pack_update_all = D2D1::RectF(l.pack_open.left - 8*scale - all_w, l.pack_open.top,
                                        l.pack_open.left - 8*scale, l.pack_open.bottom);
    }

    // One pack card: icon, title + badge (+ switch), description, meta line
    // with the primary button (and 更新到 left of it), and the last action's
    // message.
    const float text_left = left + 54*scale, inner_right = right - 16*scale;
    struct CardRects { D2D1_RECT_F *card, *badge, *enable, *primary, *update, *notice; float* desc_h; };
    auto card_layout = [&](const CardRects& out, bool shows_enable, const pack_text::Badge& badge,
                           std::wstring_view desc, std::wstring_view primary, std::wstring_view update,
                           const std::wstring& notice) {
        const float top = y;
        float badge_right = inner_right;
        const float badge_top = top + (compact_pack ? 44*font : 19)*scale;
        if (shows_enable) {
            *out.enable = D2D1::RectF(inner_right - 42*scale, badge_top - 5*scale, inner_right, badge_top + 27*scale);
            badge_right = out.enable->left - 12*scale;
        }
        const float badge_w = painter ? painter->MeasureBadgeWidth(badge.text) : 96*scale;
        *out.badge = D2D1::RectF(badge_right - badge_w, badge_top, badge_right, badge_top + 24*font*scale);
        *out.desc_h = caption_h(desc, inner_right - text_left);
        const float desc_top = compact_pack ? out.badge->bottom + 12*scale : top + 40*scale;
        const float footer = desc_top + *out.desc_h + 12*scale;
        const float primary_w = primary.empty() ? 0.0f : button_w(primary);
        *out.primary = primary.empty() ? D2D1::RectF(inner_right, footer, inner_right, footer + 32*scale)
                                       : D2D1::RectF(inner_right - primary_w, footer, inner_right, footer + 32*scale);
        if (!update.empty()) {
            const float update_w = button_w(update);
            *out.update = D2D1::RectF(out.primary->left - 8*scale - update_w, footer,
                                      out.primary->left - 8*scale, footer + 32*scale);
        }
        float bottom = footer + 32*scale + 14*scale;
        if (!notice.empty()) {
            const float notice_h = caption_h(notice, inner_right - text_left - 12*scale);
            *out.notice = D2D1::RectF(text_left - 8*scale, bottom - 4*scale, inner_right, bottom + notice_h + 12*scale);
            bottom = out.notice->bottom + 12*scale;
        }
        *out.card = D2D1::RectF(left, top, right, bottom);
        y = bottom;
    };

    // Media: the FFmpeg pack card.
    y += 24*scale; l.pack_media_section = row(28);
    card_layout({&l.pack_card, &l.pack_badge, &l.pack_enable, &l.pack_primary, &l.pack_update, &l.pack_notice,
                 &l.pack_desc_h},
                false, pack_text::MediaBadge(vm), pack_text::MediaDesc(),
                pack_text::Primary(vm), pack_text::MediaUpdate(vm), pack_text::MediaNotice(vm));

    // Optional existing FFmpeg is adjacent to the independently installable media pack.
    y += 12*scale;
    const float source_top = y;
    const bool source_switch = pack_text::ShowsEnable(vm);
    const float source_text_width = right - left - (source_switch ? 88 : 32)*scale;
    l.pack_source_status = row((caption_h(pack_text::SourceStatus(vm), source_text_width) + 47*scale) / scale);
    if (source_switch) {
        const float cy = (l.pack_source_status.top + l.pack_source_status.bottom) * 0.5f;
        l.pack_enable = D2D1::RectF(inner_right - 42*scale, cy - 16*scale, inner_right, cy + 16*scale);
    }
    l.pack_custom_row = row((caption_h(pack_text::CustomDesc(), right - left - 126*scale) + 47*scale) / scale);
    if (pack_text::ShowsPath(vm)) {
        l.pack_path_row = row(pack_text::ShowsDetect(vm) ? 110.0f : 90.0f);
        const float browse_w = button_w(pack_text::Browse());
        const float button_top = l.pack_path_row.bottom - 44*scale;
        l.pack_browse = D2D1::RectF(inner_right - browse_w, button_top, inner_right, button_top + 32*scale);
        if (pack_text::ShowsDetect(vm)) {
            const float detect_w = button_w(pack_text::UseDetected());
            l.pack_detect = D2D1::RectF(l.pack_browse.left - 8*scale - detect_w, button_top,
                                        l.pack_browse.left - 8*scale, button_top + 32*scale);
        }
    }
    l.pack_source_group = D2D1::RectF(left, source_top, right, y);

    // Images: the image pack card.
    y += 24*scale; l.pack_images_section = row(28);
    card_layout({&l.pack_images_card, &l.pack_images_badge, &l.pack_images_enable, &l.pack_images_primary,
                 &l.pack_images_update, &l.pack_images_notice, &l.pack_images_desc_h},
                pack_text::ShowsImagesEnable(vm), pack_text::ImagesBadge(vm), pack_text::ImagesDesc(),
                pack_text::ImagesPrimary(vm), pack_text::ImagesUpdate(vm), vm.settings_pack_images_notice);

    // RAW camera photos card.
    y += 12*scale;
    card_layout({&l.pack_raw_card, &l.pack_raw_badge, &l.pack_raw_enable, &l.pack_raw_primary,
                 &l.pack_raw_update, &l.pack_raw_notice, &l.pack_raw_desc_h},
                pack_text::ShowsRawEnable(vm), pack_text::RawBadge(vm), pack_text::RawDesc(),
                pack_text::RawPrimary(vm), pack_text::RawUpdate(vm), vm.settings_pack_raw_notice);


    // 搜索: the 内容搜索 module (its index status as the notice) and OCR, planned.
    y += 24*scale; l.pack_search_section = row(28);
    card_layout({&l.pack_content_card, &l.pack_content_badge, &l.pack_content_enable, &l.pack_content_primary,
                 &l.pack_content_update, &l.pack_content_notice, &l.pack_content_desc_h},
                false, pack_text::ContentBadge(vm), pack_text::ContentDesc(), pack_text::ContentPrimary(vm), {},
                pack_text::ContentReady(vm) ? vm.settings_content_status : std::wstring{});
    y += 12*scale;
    card_layout({&l.pack_ocr_card, &l.pack_ocr_badge, &l.pack_ocr_enable, &l.pack_ocr_primary,
                 &l.pack_ocr_update, &l.pack_ocr_notice, &l.pack_ocr_desc_h},
                false, pack_text::OcrBadge(), pack_text::OcrDesc(), pack_text::ComingSoon(), {}, std::wstring{});

    // AI: the AI pack (MCP server; the assistant comes later).
    y += 24*scale; l.pack_ai_section = row(28);
    card_layout({&l.pack_ai_card, &l.pack_ai_badge, &l.pack_ai_enable, &l.pack_ai_primary,
                 &l.pack_ai_update, &l.pack_ai_notice, &l.pack_ai_desc_h},
                false, pack_text::AiBadge(vm), pack_text::AiDesc(), pack_text::AiPrimary(vm), {}, std::wstring{});

    // Background updates and the uninstall choice remain separate from the media source.
    y += 24*scale; l.pack_advanced_section = row(28);
    const float group_top = y;
    {
        // 下载源: the drop-down at the right of its row.
        const float choice_w = 220*scale;
        l.pack_dl_row = row((caption_h(pack_text::DownloadSourceDesc(), right - left - 304*scale) + 47*scale) / scale);
        const float cy = (l.pack_dl_row.top + l.pack_dl_row.bottom) * 0.5f;
        l.pack_dl_choice = D2D1::RectF(right - 16*scale - choice_w, cy - 16*scale, right - 16*scale, cy + 16*scale);
    }
    l.pack_auto_update_row = row((caption_h(pack_text::AutoUpdateDesc(), right - left - 126*scale) + 47*scale) / scale);
    l.pack_remove_row = row((caption_h(pack_text::RemoveDesc(), right - left - 126*scale) + 47*scale) / scale);
    l.pack_group = D2D1::RectF(left, group_top, right, y);
    {
        // 测速: title, caption and the button, then a row per source.
        y += 12*scale;
        const float top = y;
        const float bw = (std::max)(button_w(pack_text::SpeedTestButton(vm)), 88*scale);
        const float header_h = caption_h(pack_text::SpeedTestDesc(), right - left - 84*scale - bw) + 47*scale;
        l.pack_speed_button = D2D1::RectF(right - 16*scale - bw, top + 14*scale, right - 16*scale, top + 46*scale);
        float ry = top + header_h + 4*scale;
        for (auto& r : l.pack_speed_row) {
            r = D2D1::RectF(left + 54*scale, ry, right - 16*scale, ry + 36*scale);
            ry = r.bottom;
        }
        l.pack_speed_list = D2D1::RectF(left + 54*scale, top + header_h + 4*scale, right - 16*scale, ry);
        y = ry + 16*scale;
        l.pack_speed_card = D2D1::RectF(left, top, right, y);
    }
    y += 12*scale;
    l.pack_note = D2D1::RectF(left, y, right, y + caption_h(pack_text::Note(), right - left - 8*scale) + 4*scale);
    y = l.pack_note.bottom + 24*scale;
    return y;
}