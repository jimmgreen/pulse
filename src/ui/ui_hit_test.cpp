#include "toolbar_layout.h"
#include "tab_pager_layout.h"
// ui_hit_test.cpp — Hit testing and tab-strip queries.
#include "ui_renderer.h"
#include "address_search_layout.h"
#include "ui_renderer_internal.h"
#include "settings_page_ids.h"
#include "../common/localization.h"
#include "tab_shape.h"
#include "bloom_accent_picker.h"
#include "typography.h"
#include "../app/resource.h"
#include "../app/places.h"
#include "../common/text_format.h"
#include <windowsx.h>
#include <d2d1effects.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <string_view>

namespace pulse::ui {

bool MainRenderer::TabItemRect(const WindowViewModel& vm, float window_w, int index,
                               D2D1_RECT_F* out) const {
    if (!out || index < 0 || index >= static_cast<int>(vm.tabs.size())) return false;
    if (vm.tabs[static_cast<size_t>(index)].hidden) return false; // collapsed group
    const TabStripMetrics m = ComputeTabStrip(vm, window_w);
    *out = m.ItemRect(vm, static_cast<size_t>(index));
    return out->right > out->left && out->bottom > out->top;
}

bool MainRenderer::TabGroupChipRect(const WindowViewModel& vm, float window_w,
                                    int group_index, D2D1_RECT_F* out) const {
    if (!out) return false;
    const TabStripMetrics m = ComputeTabStrip(vm, window_w);
    for (const auto& chip : m.chips) {
        if (chip.group != group_index) continue;
        *out = D2D1::RectF(chip.left, chip.top + 4.0f * scale_, chip.left + chip.width,
                           chip.top + m.h - 4.0f * scale_);
        return true;
    }
    return false;
}

float MainRenderer::TabPitchPx(const WindowViewModel& vm, float window_w) const {
    return ComputeTabStrip(vm, window_w).pitch;
}

bool MainRenderer::TagItemRect(const WindowViewModel& vm, float w, float h, int group,
                               int item, D2D1_RECT_F* out) const {
    if (!out) return false;
    std::vector<SidebarSlot> slots;
    LayoutSidebar(vm, SidebarRect(w, h), scale_, slots);
    for (const auto& slot : slots) {
        if (slot.kind == SidebarSlot::Tag && slot.group == group && slot.item == item) {
            *out = slot.rc;
            return true;
        }
    }
    return false;
}

bool MainRenderer::SidebarRowRect(const WindowViewModel& vm, float w, float h, int section_id,
                                  int item, D2D1_RECT_F* out) const {
    if (!out || section_id < 0 || item < 0) return false;
    std::vector<SidebarSlot> slots;
    LayoutSidebar(vm, SidebarRect(w, h), scale_, slots);
    for (const auto& slot : slots) {
        if (slot.kind != SidebarSlot::Item && slot.kind != SidebarSlot::Drive &&
            slot.kind != SidebarSlot::Tag) continue;
        if (slot.group < 0 || slot.group >= static_cast<int>(vm.sidebar.size())) continue;
        if (vm.sidebar[slot.group].id != section_id || slot.item != item) continue;
        *out = slot.rc;
        return true;
    }
    return false;
}

int MainRenderer::SettingsSliderValueAt(const WindowViewModel& vm, const D2D1_RECT_F& rect,
                                        int which, float x) const {
    const SettingsLayout lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_,
                                                  status_height_, &painter_);
    // 0 look, 1 blur, 2..4 the custom accent's hue / saturation / lightness,
    // 5 侧边栏与标题栏.
    if (which >= 2 && which <= 4)
        return SettingsSliderValue(SettingsSlider(lay.accent_slider_cells[which - 2], scale_), x, which == 2 ? 360 : 100);
    if (which >= kGlassSliderDrag && which < kGlassSliderDrag+7) {
        const int k=which-kGlassSliderDrag;
        return kGlassSliderMin[k]+SettingsSliderValue(SettingsSlider(lay.glass_cells[k], scale_, 65), x, kGlassSliderMax[k]-kGlassSliderMin[k]);
    }
    if (which == 5) return SettingsSliderValue(SettingsSlider(lay.frame_look_row, scale_), x, kFrameTransparencyMax);
    if (which == 6) return SettingsSliderValue(SettingsSlider(lay.folder_glass_row, scale_), x, 100);
    // 7..9 界面布局 › 尺寸: sidebar width, row height, search box width.
    if (which >= 7 && which <= 9) {
        const int k = which - 7;
        return kUiMetricMin[k] + SettingsSliderValue(SettingsSlider(lay.uil_size_row[k], scale_, kUiMetricValueW), x,
                                                     kUiMetricMax[k] - kUiMetricMin[k]);
    }
    return which == 0
        ? SettingsSliderValue(SettingsSlider(lay.wallpaper_look_row, scale_), x, kPanelTransparencyMax)
        : SettingsSliderValue(SettingsSlider(lay.wallpaper_blur_row, scale_), x, kWallpaperBlurMax);
}

float MainRenderer::AssistantThinkPositionAt(const WindowViewModel& vm, const D2D1_RECT_F& rect, float x) const {
    const SettingsLayout lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_,
                                                  status_height_, &painter_);
    const int stops = asst_text::ThinkSegments(vm.settings_assistant);
    const D2D1_RECT_F& r = lay.assistant.think_slider;
    if (stops < 2 || r.right <= r.left) return -1.0f;
    return glass::StepSliderPositionAt(r, stops, x, scale_);
}

HitTestResult MainRenderer::HitTest(const WindowViewModel& vm, const D2D1_RECT_F& rect, float x, float y) const {
    frame_height_ = rect.bottom;
    HitTestResult r;
    if (x < rect.left || x >= rect.right || y < rect.top || y >= rect.bottom) return r;
    // Embedded hosts own the title strip and footer controls.
    if (embedded_ && (y < title_bar_height_ || y >= rect.bottom - status_height_)) return r;

    const auto layout_hit = PaneLayoutControlsVisible(vm, embedded_ || !StatusBarShown()) ? PaneLayoutHit(vm, rect, x, y, scale_,
        compositor_ ? compositor_->DwriteFactory() : nullptr,
        compositor_ ? compositor_->SmallFormat() : nullptr, status_height_) : HitTestResult{};
    if (layout_hit.region != HitTestResult::None) return layout_hit;
    if (vm.status.history_open) {
        const auto bounds = UndoHistoryBounds(vm, rect, scale_, status_height_);
        if (ContainsPt(bounds, x, y)) {
            r.region = HitTestResult::UndoHistorySurface;
            for (int index = vm.status.history_offset; index < std::min(vm.status.history_offset + 7, static_cast<int>(vm.status.history.size())); ++index) {
                const float top = UndoHistoryRowTop(vm, bounds, static_cast<size_t>(index), scale_);
                if (y < top || y >= top + kUndoHistoryRowHeight * scale_ || y >= bounds.bottom - 30 * scale_) continue;
                r.region = HitTestResult::UndoHistoryRow; r.index = index;
                const bool row_hot = vm.hover_region == HitTestResult::UndoHistoryRow && vm.hover_control_index == index;
                r.sub_index = 2;
                if (row_hot && y >= top + 9 * scale_ && y < top + 35 * scale_ && x < bounds.right - 7 * scale_) {
                    if (vm.status.history[index].elsewhere && x >= bounds.right - 160 * scale_ && x < bounds.right - 105 * scale_) r.sub_index = 1;
                    else if (vm.status.history[index].supported && x >= bounds.right - 105 * scale_) r.sub_index = 0;
                }
                break;
            }
            return r;
        }
    }
    if (vm.change_popover.visible) {
        const auto popup = ChangePopoverRect(vm.change_popover, rect, scale_);
        if (ContainsPt(popup, x, y)) {
            r.region = HitTestResult::ChangeOpen;
            r.index = vm.change_popover.row_index;
            r.pane_index = vm.change_popover.pane_index;
            return r;
        }
    }
    if (vm.tray_deck.cmp_shown && tray_panel_rc_.bottom > tray_panel_rc_.top) {
        const TrayCardGeom cg = TrayCompareCardGeometry(tray_panel_rc_, scale_, rect.right);
        if (ContainsPt(cg.box, x, y)) {
            r.region = HitTestResult::TrayShelf;
            r.index = static_cast<int>(TrayShelfHit::Card);
            const int content = vm.tray_deck.compare.content;
            if (ContainsPt(cg.close, x, y)) {
                r.index = static_cast<int>(TrayShelfHit::CardClose);
            } else if (ContainsPt(cg.res, x, y) && (content == 0 || (content == 3 && vm.tray_deck.compare.text == 1))) {
                r.index = static_cast<int>(TrayShelfHit::CardAction);
                r.sub_index = content == 0 ? 1 : 2;
            }
            return r;
        }
    }
    if (vm.teach.visible) {
        const TeachBubbleLayout t = TeachBubbleIn(rect, ContentRect(rect.right, rect.bottom), status_height_, scale_);
        if (t.card.right - t.card.left >= 200.0f * scale_ && ContainsPt(t.card, x, y)) {
            r.region = ContainsPt(t.primary, x, y) ? HitTestResult::TeachPrimary
                     : ContainsPt(t.close, x, y) ? HitTestResult::TeachDismiss
                     : ContainsPt(t.never, x, y) ? HitTestResult::TeachNever
                     : HitTestResult::TeachBubble;
            return r;
        }
    }
    // Title bar. With vertical tabs the address row sits up here; those
    // points fall through to the toolbar branch below.
    bool titleToolbar = false;
    if (TitleAddress() && y < title_bar_height_) {
        const float sbw = EffectiveSidebarWidth(rect.right);
        const auto row = ToolbarLayoutAt(rect.right, NewButtonWidthPx(rect.right - sbw < 600 * scale_));
        for (const auto& nav : row.navigation) titleToolbar = titleToolbar || ContainsPt(nav, x, y);
        titleToolbar = titleToolbar || ContainsPt(row.address, x, y) || ContainsPt(row.search, x, y) ||
            (vm.address_searching && ContainsPt(SearchBarRect(rect.right), x, y));
    }
    if (y < title_bar_height_ && !titleToolbar) {
        const float ctrlW = CaptionCellDip(glass_style_.Active() && !IsHighContrast()) * scale_;
        const TitleChrome chrome = MakeTitleChrome(rect.right, scale_, title_bar_height_, ui_chrome_.title_buttons, CaptionCellDip(glass_style_.Active() && !IsHighContrast()));
        TitleBrandWidth(vm, rect.right);
        // Before the toggle: on the rail the window dot sits on its corner (M7c).
        if (ContainsPt(WindowIdentityRect(vm, rect.right), x, y)) {
            r.region = HitTestResult::WindowIdentity;
            return r;
        }
        if (ContainsPt(SidebarToggleRect(rect.right), x, y)) {
            r.region = HitTestResult::SidebarToggle;
            return r;
        }
        if (!embedded_ && !TabStripShown() && ContainsPt(ToolbarLayoutAt(rect.right, 0).tab_list, x, y)) {
            r.region = HitTestResult::TabScroll;
            r.index = 0;
            return r;
        }
        const TabStripMetrics strip = ComputeTabStrip(vm, rect.right);
        const bool strip_on = TabStripShown();
        if (strip_on && !strip.hidden_indices.empty() && ContainsPt(strip.overflow_button,x,y)) {
            r.region=HitTestResult::TabScroll; r.index=0;
            r.label=L"+"+std::to_wstring(strip.hidden_indices.size());
            for (const int index : strip.hidden_indices) r.label += L"\n"+vm.tabs[static_cast<size_t>(index)].title;
            return r;
        }
        if (strip_on && !strip.item_rects.empty() && strip.total_rows > strip.rows) {
            const auto pager = MakeTabPagerLayout(rect.right, TabRowDip() * scale_, strip.rows, scale_);
            if (tab_first_row_ > 0 && ContainsPt(pager.up, x, y)) {
                r.region = HitTestResult::TabScroll; r.index = -1; return r;
            }
            if (tab_first_row_ < strip.total_rows - strip.rows && ContainsPt(pager.down, x, y)) {
                r.region = HitTestResult::TabScroll; r.index = 1; return r;
            }
        }
        auto hitTab = [&](int i) -> bool {
            if (vm.tabs[static_cast<size_t>(i)].hidden) return false;
            // A scrolling strip only shows tabs between its arrows.
            if (strip.overflow && (x < strip.view_left || x >= strip.view_right)) return false;
            const float tabW = strip.Width(vm, static_cast<size_t>(i));
            const float extra = i < static_cast<int>(strip.extra.size())
                ? strip.extra[static_cast<size_t>(i)] : 0.0f;
            float tabLeft = strip.x0
                + (static_cast<float>(i) + vm.tabs[static_cast<size_t>(i)].x_offset) * strip.pitch
                + extra;
            if (vm.tab_drag_index >= 0 && i >= vm.tab_drag_index &&
                i < vm.tab_drag_index + std::max(1, vm.tab_drag_count)) {
                // Floating run: positions follow the drag cursor, skipping
                // hidden (collapsed) members just like the draw path.
                float fx = vm.tab_drag_x;
                for (int k = vm.tab_drag_index; k < i; ++k)
                    if (!vm.tabs[static_cast<size_t>(k)].hidden) fx += strip.Width(vm,static_cast<size_t>(k))+2.0f*scale_;
                tabLeft = fx;
            }
            if (!strip.item_rects.empty()) {
                const auto item = strip.ItemRect(vm, static_cast<size_t>(i));
                if (!(vm.tab_layout == 0 && vm.tab_drag_index >= 0 && i >= vm.tab_drag_index &&
                    i < vm.tab_drag_index + std::max(1,vm.tab_drag_count))) tabLeft = item.left;
                if (y < item.top || y >= item.bottom) return false;
            }
            if (x < tabLeft || x >= tabLeft + tabW) return false;
            r.index = i;
            const bool icon_only = static_cast<size_t>(i) < strip.icon_only.size() && strip.icon_only[static_cast<size_t>(i)];
            const bool show_close = !icon_only && (TabCloseVisible(vm, i, tabW, scale_) ||
                                                   strip.AtFitWidth(static_cast<size_t>(i)));
            const float close_hit = (kTabClosePadDip + kTabCloseSizeDip) * scale_;
            r.region = show_close && x >= tabLeft + tabW - close_hit
                ? HitTestResult::TabClose : HitTestResult::Tab;
            return true;
        };
        if (strip_on) {
        if (strip.overflow && y >= strip.y && y < strip.y + strip.h) {
            if (strip.scroll > 0.5f && x >= strip.view_left - strip.arrow_w && x < strip.view_left) {
                r.region = HitTestResult::TabScroll; r.index = -1; return r;
            }
            if (strip.scroll < strip.max_scroll - 0.5f &&
                x >= strip.view_right && x < strip.view_right + strip.arrow_w) {
                r.region = HitTestResult::TabScroll; r.index = 1; return r;
            }
        }
        // Raised run is on top, so it wins overlapping hits.
        if (vm.tab_drag_index >= 0 && vm.tab_drag_index < static_cast<int>(vm.tabs.size())) {
            const int dragN = std::max(1, vm.tab_drag_count);
            for (int k = vm.tab_drag_index;
                 k < vm.tab_drag_index + dragN && k < static_cast<int>(vm.tabs.size()); ++k)
                if (hitTab(k)) return r;
        }
        // Group chips: strip slots between tabs, click opens the group popup.
        for (const auto& chip : strip.chips) {
            if (strip.overflow && (x < strip.view_left || x >= strip.view_right)) break;
            if (x >= chip.left && x < chip.left + chip.width &&
                y >= chip.top + 4.0f * scale_ && y < chip.top + strip.h - 4.0f * scale_) {
                r.region = HitTestResult::TabGroup;
                r.index = chip.group;
                return r;
            }
        }
        for (int i = 0; i < static_cast<int>(vm.tabs.size()); ++i) {
            if (vm.tab_drag_index >= 0 && i >= vm.tab_drag_index &&
                i < vm.tab_drag_index + std::max(1, vm.tab_drag_count)) continue;
            if (hitTab(i)) return r;
        }
        const float cx = strip.new_x;
        if (x >= cx && x < cx + 32.0f * scale_ && y >= strip.new_y && y < strip.new_y + strip.h) {
            r.region = HitTestResult::TabNew;
            return r;
        }
        }
        if (y >= TitleControlsHeight()) return r;
        for (int i = 0; i < chrome.count; ++i) {
            const TitleChrome::Slot& slot = chrome.slots[static_cast<size_t>(i)];
            if (x < slot.left || x >= slot.left + chrome.button_w) continue;
            static constexpr HitTestResult::Region kRegions[kTitleButtonKinds] = {
                HitTestResult::WindowManageButton, HitTestResult::TitleLayoutButton, HitTestResult::SettingsButton,
                HitTestResult::ThemeToggle, HitTestResult::TitleAiButton, HitTestResult::TitleTrayButton};
            r.region = kRegions[static_cast<size_t>(std::clamp(slot.kind, 0, kTitleButtonKinds - 1))];
            return r;
        }
        // Liquid beads sit 6 DIP clear of the edge (as drawn); the edge itself
        // still closes, so the corner stays an easy target.
        float ctrlX = rect.right - ctrlW -
            ((glass_style_.Active() && !IsHighContrast()) ? 6.0f * scale_ : 0.0f);
        if (x >= ctrlX) { r.region = HitTestResult::Close; return r; }
        ctrlX -= ctrlW;
        if (x >= ctrlX) { r.region = HitTestResult::Maximize; return r; }
        ctrlX -= ctrlW;
        if (x >= ctrlX) { r.region = HitTestResult::Minimize; return r; }
        return r;
    }

    if (vm.settings_open) {
        const SettingsLayout lay = MakeSettingsLayout(vm, rect, scale_, title_bar_height_,
                                                      status_height_, &painter_);
        if (y >= rect.bottom - status_height_) {
            r.region = StatusBarHitRegion(vm, rect, x, y, scale_, status_height_,
                                          compositor_, &r.index);
            if (r.region == HitTestResult::StatusBarTask) {
                if (!ContainsPt(task_pill_rect_, x, y)) r.region = HitTestResult::StatusBar;
                for (int i = 0; i < 3; ++i)
                    if (task_action_rects_[i].right > task_action_rects_[i].left &&
                        ContainsPt(task_action_rects_[i], x, y)) r.sub_index = i;
            }
            return r;
        }
        if (lay.content_radius > 0.0f && ContainsPt(lay.content, x, y) && !ContainsPt(lay.search_box, x, y)) {
            const auto mask = lay.ContentMask();
            const float dx = x - std::clamp(x, mask.rect.left + mask.radiusX, mask.rect.right - mask.radiusX);
            const float dy = y - std::clamp(y, mask.rect.top + mask.radiusY, mask.rect.bottom - mask.radiusY);
            if (!ContainsPt(mask.rect, x, y) || dx * dx + dy * dy > mask.radiusX * mask.radiusX) return r;
        }
        // The scrollbar drawn over the content's right edge: press and drag
        // it like the file list's (sub_index 3). A little wider than drawn.
        if (lay.content_h > (lay.content.bottom - lay.content.top) + 1.0f &&
            x >= lay.content.right - 14.0f * scale_ && x < lay.content.right &&
            y >= lay.content.top && y < lay.content.bottom) {
            r.region = HitTestResult::Scrollbar;
            r.sub_index = 3;
            return r;
        }
        if (ContainsPt(lay.search_clear, x, y) || ContainsPt(lay.search_empty_clear, x, y)) { r.region = HitTestResult::SettingsSearchClear; return r; }
        if (ContainsPt(lay.nav_toggle, x, y)) { r.region = HitTestResult::SettingsNavToggle; r.index = lay.nav_toggle_mode; return r; }
        if (ContainsPt(lay.search_box, x, y)) { r.region = HitTestResult::SettingsFind; return r; }
        if (!vm.settings_search_query.empty() && ContainsPt(lay.content, x, y)) {
            for (size_t i = 0; i < lay.search_results.size(); ++i) {
                if (ContainsPt(lay.search_results[i], x, y)) { r.region = HitTestResult::SettingsSearchResult; r.index = static_cast<int>(i); return r; }
            }
            return r;
        }
        for (int i = 0; i < kSettingsNavCount; ++i) {
            if (ContainsPt(lay.nav_row[i], x, y)) {
                r.region = HitTestResult::SettingsNav;
                r.index = i;
                return r;
            }
        }
        if (ContainsPt(lay.content, x, y)) {
            if (vm.settings_page == kSettingsPageUiLayout) {
                if(ContainsPt(lay.uil_back,x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=4;return r;}
                for(int i=0;i<3;++i) if(ContainsPt(lay.uil_card[i],x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=i;return r;}
                for(int v=0;v<2;++v) {
                    if(vm.settings_uil_seg[0]!=2 && ContainsPt(lay.uil_side[v],x,y)) {r.region=HitTestResult::SettingsUiSide;r.index=v;return r;}
                    if(vm.settings_uil_seg[0]==0 && ContainsPt(lay.uil_full[v],x,y)) {r.region=HitTestResult::SettingsUiFull;r.index=v;return r;}
                    if(ContainsPt(lay.uil_cards[v],x,y)) {r.region=HitTestResult::SettingsUiCards;r.index=v;return r;}
                    if(vm.settings_uil_addr_title_on && ContainsPt(lay.uil_addr_title[v],x,y)) {r.region=HitTestResult::SettingsUiAddrTitle;r.index=v;return r;}
                    if(vm.settings_uil_seg[0]!=2 && ContainsPt(lay.uil_lite[v],x,y)) {r.region=HitTestResult::SettingsUiLite;r.index=v;return r;}
                    if(ContainsPt(lay.uil_tray[v],x,y)) {r.region=HitTestResult::SettingsUiTray;r.index=v;return r;}
                    if(ContainsPt(lay.uil_details[v],x,y)) {r.region=HitTestResult::SettingsUiDetails;r.index=v;return r;}
                    if(ContainsPt(lay.uil_ext[v],x,y)) {r.region=HitTestResult::SettingsUiExtDock;r.index=v;return r;}
                    if(vm.settings_uil_seg[1]==0 && ContainsPt(lay.uil_cmd[v],x,y)) {r.region=HitTestResult::SettingsUiCmdDock;r.index=v;return r;}
                    if(vm.settings_uil_seg[1]==0 && ContainsPt(lay.uil_labels[v],x,y)) {r.region=HitTestResult::SettingsUiLabels;r.index=v;return r;}
                }
                const bool tabs_on=vm.settings_uil_toggle[0] && !vm.settings_vertical_tabs;
                for(int v=0;v<4;++v)
                    if(tabs_on && ContainsPt(lay.uil_tablayout[v],x,y)) {r.region=HitTestResult::SettingsUiTabLayout;r.index=v;return r;}
                for(int v=0;v<3;++v) {
                    if(tabs_on && vm.tab_layout!=0 && ContainsPt(lay.uil_tabrows[v],x,y)) {r.region=HitTestResult::SettingsTabRows;r.index=v;return r;}
                }
                // 尺寸 sliders: index carries the value under the pointer.
                static constexpr HitTestResult::Region kSizeRegions[]={HitTestResult::SettingsUiSidebarWidth,
                    HitTestResult::SettingsUiRowHeight,HitTestResult::SettingsUiSearchWidth};
                for(int k=0;k<3;++k) {
                    const D2D1_RECT_F* cells=lay.uil_size_row[k];
                    if(cells[0].right<=cells[0].left || (k==0 && vm.settings_uil_seg[0]==2)) continue;
                    const auto zone=D2D1::RectF(cells[0].left-12*scale_,cells[0].top-8*scale_,cells[2].right,cells[2].bottom+8*scale_);
                    if(ContainsPt(zone,x,y)) {
                        r.region=kSizeRegions[k];
                        r.index=kUiMetricMin[k]+SettingsSliderValue(SettingsSlider(cells,scale_,kUiMetricValueW),x,kUiMetricMax[k]-kUiMetricMin[k]);
                        return r;
                    }
                }
                if(ContainsPt(lay.uil_tbc_button,x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=5;return r;}
                for(int i=0;i<3;++i) if(ContainsPt(lay.uil_tbc_toggle[i],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=310+i;return r;}
                for(int i=0;i<4;++i) if(ContainsPt(lay.uil_pf_button[i],x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=60+i;return r;}
                if(ContainsPt(lay.uil_restore,x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=3;return r;}
                static constexpr HitTestResult::Region kSegRegions[]={HitTestResult::SettingsUiSidebar,HitTestResult::SettingsUiCommands,
                    HitTestResult::SettingsUiAddress,HitTestResult::SettingsUiDensity,HitTestResult::SettingsUiView};
                static constexpr int kSegCounts[]={3,3,2,3,2};
                for(int k=0;k<5;++k) for(int v=0;v<kSegCounts[k];++v) {
                    if (k==2 && (vm.settings_vertical_tabs || (v==1 && vm.settings_uil_toggle[0]))) continue;
                    if(ContainsPt(lay.uil_seg[k][v],x,y)) {r.region=kSegRegions[k];r.index=v;return r;}
                }
                for(int t=0;t<9;++t) {
                    if((t==1 && vm.settings_uil_seg[0]==2) || (t==8 && vm.settings_uil_seg[1]!=0)) continue;  // faded, inert
                    if(ContainsPt(lay.uil_toggle_row[t],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=300+t;return r;}
                }
                for(int i=0;i<lay.uil_tb_count && i<static_cast<int>(vm.settings_uil_title.size());++i) {
                    const bool divider=vm.settings_uil_title[static_cast<size_t>(i)].first<0;
                    const int base=100+i*4;
                    if(ContainsPt(lay.uil_tb_switch[i],x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=divider ? base+3 : base;return r;}
                    if(ContainsPt(lay.uil_tb_row[i],x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=base+1;return r;}
                }
                if(ContainsPt(lay.uil_tb_add,x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=90;return r;}
                if(!vm.settings_uil_title_default && ContainsPt(lay.uil_tb_reset,x,y)) {r.region=HitTestResult::SettingsUiLayout;r.index=91;return r;}
                return r;
            }
            // 右键菜单 layer card 系统右键菜单 (the Pulse card is the current page).
            if (ContainsPt(lay.ctx_layer[1], x, y)) {
                r.region = HitTestResult::SettingsCtxPivot; r.index = 6; return r;
            }
            // The hint where Windows and other software went: also page 6, hovered on its own.
            if (ContainsPt(lay.context_system_hint, x, y)) {
                r.region = HitTestResult::SettingsNav; r.index = 6; return r;
            }
            if (ContainsPt(lay.context_icon_style_row, x, y)) {
                r.region = HitTestResult::SettingsToggle; r.index = 69; return r;
            }
            if (ContainsPt(lay.context_open_with_mru_choice, x, y)) {
                r.region = HitTestResult::SettingsDropdown; r.index = kSettingsDropdownOpenWithMru; return r;
            }
            for(int i=0;i<4;++i) if(ContainsPt(lay.disclosure[i],x,y)) {
                r.region=HitTestResult::SettingsDisclosure;r.index=i;return r;
            }
            for(int i=0;i<kPreviewCodecCount;++i) if(ContainsPt(lay.preview_codec_button[i],x,y)) {
                r.region=HitTestResult::SettingsPreviewStore;r.index=i;return r;
            }
            for(int i=0;i<3;++i) if(ContainsPt(lay.theme_tile[i],x,y)) {
                const int values[]={1,2,0};r.region=HitTestResult::SettingsTheme;r.index=values[i];return r;
            }
            if(ContainsPt(lay.theme_pack_choice,x,y)) {r.region=HitTestResult::SettingsDropdown;r.index=14;return r;}
            if(ContainsPt(lay.icon_theme_choice,x,y)) {r.region=HitTestResult::SettingsDropdown;r.index=15;return r;}
            if(ContainsPt(lay.effect_choice,x,y) || ContainsPt(lay.language_choice,x,y)) {
                r.region=HitTestResult::SettingsDropdown;r.index=ContainsPt(lay.effect_choice,x,y) ? 0 : 1;return r;
            }
            if(ContainsPt(lay.performance_row,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=4;return r;}
            if (vm.window_effect==WindowEffect::LiquidGlass && vm.settings_page==0) {
                for(int i=0;i<4;++i) {
                    if(ContainsPt(lay.glass_preset[i],x,y)) { r.region=HitTestResult::SettingsToggle; r.index=kGlassPresetHit+i; return r; }
                    if(i<3 && ContainsPt(lay.glass_switches[i],x,y)) { r.region=HitTestResult::SettingsToggle; r.index=kGlassToggleHit+i; return r; }
                }
                for(int i=0;i<4;++i) if(ContainsPt(lay.glass_rates[i],x,y)) { r.region=HitTestResult::SettingsToggle; r.index=kGlassRateHit+i; return r; }
                if(ContainsPt(lay.glass_advanced,x,y)) { r.region=HitTestResult::SettingsDisclosure; r.index=kGlassAdvancedBit; return r; }
                for(int k=0;k<7;++k) {
                    const auto* c=lay.glass_cells[k];
                    if(c[0].bottom<=c[0].top || !ContainsPt(D2D1::RectF(c[0].left,c[0].top,c[2].right,c[2].bottom),x,y)) continue;
                    r.region=HitTestResult::SettingsToggle; r.index=kGlassSliderHit+k;
                    r.sub_index=kGlassSliderMin[k]+SettingsSliderValue(SettingsSlider(c,scale_,65),x,kGlassSliderMax[k]-kGlassSliderMin[k]);
                    return r;
                }
            }
            if(ContainsPt(lay.menu_acrylic_row,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=36;return r;}
            if(vm.settings_folder_card_style)
                for(int i=0;i<8;++i) if(ContainsPt(lay.folder_look_tile[i],x,y)) {r.region=HitTestResult::SettingsFolderLook;r.index=i;return r;}
            if(vm.settings_folder_card_style && lay.folder_glass_card.bottom>lay.folder_glass_card.top) {
                const auto& cells=lay.folder_glass_row;
                if(ContainsPt(D2D1::RectF(cells[0].left-12.0f*scale_,cells[0].top-8.0f*scale_,cells[2].right,cells[2].bottom+8.0f*scale_),x,y)) {
                    r.region=HitTestResult::SettingsFolderGlass;
                    r.index=SettingsSliderValue(SettingsSlider(lay.folder_glass_row,scale_),x,100);
                    return r;
                }
            }
            for(int list_row=0;list_row<11;++list_row)
                if((list_row<8 || vm.settings_folder_card_style) && ContainsPt(lay.list_style_row[list_row],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=list_row<3 ? 17+list_row : (list_row==3 ? 22 : list_row==4 ? 33 : list_row==5 ? 34 : list_row==6 ? 80 : list_row==7 ? 87 : 80+list_row);return r;}
            if(ContainsPt(lay.double_click_interval_choice,x,y)) {
                r.region=HitTestResult::SettingsDropdown;r.index=13;return r;
            }
            // 鼠标与选择 (the rows hidden without single-click are empty rects).
            for(int i=0;i<2;++i) {
                if(ContainsPt(lay.click_open_row[i],x,y)) {r.region=HitTestResult::SettingsClickMode;r.index=i;return r;}
                if(ContainsPt(lay.name_highlight_row[i],x,y)) {r.region=HitTestResult::SettingsNameBand;r.index=i;return r;}
            }
            if(ContainsPt(lay.arrange_minimized_row,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=81;return r;}
            if(ContainsPt(lay.hover_select_row,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=77;return r;}
            if(ContainsPt(lay.item_checkbox_row,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=78;return r;}
            // 修改时间提示 (the hidden rows are empty rects) and sync status.
            for(int i=0;i<6;++i) {
                if(i<4 && ContainsPt(lay.mtime_style_row[i],x,y)) {r.region=HitTestResult::SettingsMtimeStyle;r.index=i;return r;}
                if(i<4 && ContainsPt(lay.mtime_range_row[i],x,y)) {r.region=HitTestResult::SettingsMtimeRange;r.index=i;return r;}
                if(ContainsPt(lay.mtime_palette_row[i],x,y)) {r.region=HitTestResult::SettingsMtimePalette;r.index=i;return r;}
                if(i<5 && (i!=2 || vm.settings_change_tracking) && ContainsPt(lay.mtime_toggle_row[i],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=70+i;return r;}
                if(i<2 && ContainsPt(lay.sync_row[i],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=75+i;return r;}
            }
            const D2D1_RECT_F actions[]={lay.content_pause,lay.content_options,lay.content_rebuild};
            for(int i=0;i<3;++i) if(ContainsPt(actions[i],x,y)) {r.region=HitTestResult::SettingsContentAction;r.index=i+1;return r;}

            if (IsGeneralSettingsPage(vm.settings_page)) {
                if(vm.settings_page==11) {
                    for(int i=0;i<3;++i) if(ContainsPt(lay.startup_overview[i],x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=20+i;return r;}
                    if(vm.settings_dialog_available && !vm.settings_dialog_busy && !vm.settings_integration_restore_busy) {
                        if(!vm.settings_dialog_api_test_running && lay.dialog_feedback_button.right>lay.dialog_feedback_button.left && ContainsPt(lay.dialog_feedback_button,x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=18;return r;}
                        if(!vm.settings_dialog_api_test_running && !vm.settings_dialog_feedback_recording && lay.dialog_api_test_button.right>lay.dialog_api_test_button.left && ContainsPt(lay.dialog_api_test_button,x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=17;return r;}
                        if(ContainsPt(lay.dialog_clear_button,x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=16;return r;}
                        for(size_t i=0;i<lay.dialog_history_delete_buttons.size() && i<12;++i)
                            if(ContainsPt(lay.dialog_history_delete_buttons[i],x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=100+static_cast<int>(i);return r;}
                        if(ContainsPt(lay.dialog_exclusions_add_button,x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=19;return r;}
                        for(size_t i=0;i<lay.dialog_exclusion_remove_buttons.size() && i<128;++i)
                            if(ContainsPt(lay.dialog_exclusion_remove_buttons[i],x,y)) {r.region=HitTestResult::SettingsDialogManagement;r.index=200+static_cast<int>(i);return r;}
                    }
                    const D2D1_RECT_F controls[]={lay.dialog_toggle_row,lay.dialog_retry_button,lay.dialog_export_button,lay.dialog_scope_button,lay.startup_restore_button,lay.dialog_refresh_button};
                    const int dialog_actions[]={10,11,12,13,15,4};
                    for(int i=0;i<6;++i) {
                        const bool available=vm.settings_dialog_available && !vm.settings_dialog_busy && !vm.settings_integration_restore_busy;
                        const bool restore=vm.settings_integration_enabled || vm.settings_integration_state>=2 || vm.settings_dialog_enabled || vm.settings_dialog_conflict || vm.settings_dialog_failed || vm.settings_shell_tags;
                        if((i==3 || (available && (i!=4 || restore))) && ContainsPt(controls[i],x,y)) {
                            r.region=HitTestResult::SettingsDialogManagement;r.index=dialog_actions[i];return r;
                        }
                    }
                }
                if(vm.settings_page==11 && vm.settings_integration_restore_busy) return r;
                if (vm.settings_dialog_enabled && ContainsPt(lay.dialog_adaptive_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 45; return r;
                }
                if (ContainsPt(lay.dialog_jump_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 41; return r;
                }
                if (vm.settings_dialog_jump_bar && ContainsPt(lay.dialog_jump_auto_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 42; return r;
                }

                if(vm.settings_integration_enabled) for(int i=0;i<3;++i) {
                    for(int j=0;j<IntegrationChoiceCount(i);++j) if(ContainsPt(lay.integration_segments[i][j],x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=20+i*3+j;return r;}
                }
                if(ContainsPt(lay.default_manager_row,x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=0;return r;}
                if(vm.settings_integration_enabled) {
                    if(ContainsPt(lay.explorer_windows_row,x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=4;return r;}
                    if(ContainsPt(lay.recycle_bin_row,x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=7;return r;}
                    if(ContainsPt(lay.folders_compat_row,x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=9;return r;}
                }
                if(ContainsPt(lay.integration_hint_action,x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=vm.settings_keep_running ? 11 : 10;return r;}
                if(ContainsPt(lay.integration_try,x,y)) {r.region=HitTestResult::SettingsIntegration;r.index=8;return r;}
                if(vm.settings_integration_can_retry && ContainsPt(lay.integration_retry,x,y)) {
                    r.region=HitTestResult::SettingsIntegration;r.index=5;return r;
                }
                if(vm.settings_integration_can_restore && ContainsPt(lay.integration_restore,x,y)) {
                    r.region=HitTestResult::SettingsIntegration;r.index=6;return r;
                }
                if (glass_style_.Active()) {
                    const auto buttons = AccentButtons(lay.accent_custom_button, scale_);
                    if (ContainsPt(buttons.choose, x, y) ||
                        (lay.accent_custom_swatch.right > lay.accent_custom_swatch.left &&
                         ContainsPt(lay.accent_custom_swatch, x, y))) {
                        r.region = HitTestResult::SettingsAccentCustom; r.index = 1; return r;
                    }
                    if (ContainsPt(buttons.adjust, x, y)) {
                        r.region = HitTestResult::SettingsAccentCustom; r.index = 0; return r;
                    }
                } else if (ContainsPt(lay.accent_custom_button, x, y)) {
                    r.region = HitTestResult::SettingsAccentCustom; r.index = 0; return r;
                }
                for (int i = 0; i < 3; ++i) {
                    const auto* cells = lay.accent_slider_cells[i];
                    if (lay.accent_slider_row[i].bottom <= lay.accent_slider_row[i].top) continue;
                    const auto zone = D2D1::RectF(cells[0].left - 12.0f * scale_, cells[0].top - 8.0f * scale_,
                                                  cells[2].right, cells[2].bottom + 8.0f * scale_);
                    if (ContainsPt(zone, x, y)) {
                        r.region = HitTestResult::SettingsAccentSlider;
                        r.sub_index = i;
                        r.index = SettingsSliderValue(SettingsSlider(cells, scale_), x, i == 0 ? 360 : 100);
                        return r;
                    }
                }
                // 外观 › 主题色: each swatch is a bloom dot (0 follows Windows).
                for (int k = 0; k < kAccentSwatchCount; ++k) {
                    const auto& sw = lay.accent_swatch[k];
                    if (sw.right > sw.left &&
                        ContainsPt(D2D1::RectF(sw.left - 3.0f * scale_, sw.top - 5.0f * scale_, sw.right + 3.0f * scale_, sw.bottom + 5.0f * scale_), x, y)) {
                        r.region = HitTestResult::SettingsAccent;
                        r.index = kAccentSwatchDot[k];
                        return r;
                    }
                }
                if (vm.settings_bloom && lay.accent_picker.right > lay.accent_picker.left) {
                    vm.settings_bloom->SetDisk(lay.accent_picker);
                    const int dot = vm.settings_bloom->HitDot(x, y);
                    if (dot >= 0) {
                        r.region = HitTestResult::SettingsAccent;
                        r.index = dot;
                        return r;
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.density_row[i], x, y)) {
                        r.region = HitTestResult::SettingsDensity;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.text_render_row[i], x, y)) {
                        r.region = HitTestResult::SettingsTextRender;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 4; ++i) {
                    if (ContainsPt(lay.ui_font_size_row[i], x, y)) {
                        r.region = HitTestResult::SettingsUiFontSize;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.folder_sort_row[i], x, y)) {
                        r.region = HitTestResult::SettingsFolderSort;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.notify_icon_row[i], x, y)) {
                        r.region = HitTestResult::SettingsNotifyIcon;
                        r.index = i;
                        return r;
                    }
                    if (i < 3 && ContainsPt(lay.open_pulse_icon_row[i], x, y)) {
                        r.region = HitTestResult::SettingsOpenPulseIcon; r.index = i; return r;
                    }
                    if (i < 3 && ContainsPt(lay.new_window_shows_row[i], x, y)) {
                        r.region = HitTestResult::SettingsNewWindowShows; r.index = i; return r;
                    }
                    if (i < 2 && ContainsPt(lay.arrange_gap_row[i], x, y)) {
                        r.region = HitTestResult::SettingsArrangeGap; r.index = i; return r;
                    }
                    if (ContainsPt(lay.external_open_row[i], x, y)) {
                        r.region = HitTestResult::SettingsExternalOpen;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 2; ++i) {
                    if (ContainsPt(lay.tab_active_style_choices[i], x, y)) {
                        r.region = HitTestResult::SettingsTabActiveStyle;
                        r.index = i;
                        return r;
                    }
                }
                if (!vm.settings_vertical_tabs) for(int i=0;i<3;++i) {
                    if(ContainsPt(lay.tab_layout_choices[i],x,y)) {r.region=HitTestResult::SettingsTabLayout;r.index=i;return r;}
                    if(vm.tab_layout && ContainsPt(lay.tab_rows_choices[i],x,y)) {r.region=HitTestResult::SettingsTabRows;r.index=i;return r;}
                }
                for (int i = 0; i < 2; ++i) {
                    if (ContainsPt(lay.startup_open_row[i], x, y)) {
                        r.region = HitTestResult::SettingsStartupOpen;
                        r.index = i;
                        return r;
                    }
                    if (ContainsPt(lay.new_tab_open_row[i], x, y)) {
                        r.region = HitTestResult::SettingsNewTabOpen;
                        r.index = i;
                        return r;
                    }
                }
                if (ContainsPt(lay.home_folder_choose, x, y)) {
                    r.region = HitTestResult::SettingsHomeFolder;
                    r.index = 0;
                    return r;
                }
                if (ContainsPt(lay.home_folder_reset, x, y)) {
                    r.region = HitTestResult::SettingsHomeFolder;
                    r.index = 1;
                    return r;
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.tray_icon_row[i], x, y)) {
                        r.region = HitTestResult::SettingsTrayIcon;
                        r.index = i;
                        return r;
                    }
                    if (vm.settings_shelf_shake && ContainsPt(lay.shelf_sensitivity_row[i], x, y)) {
                        r.region = HitTestResult::SettingsShelfSensitivity;
                        r.index = i;
                        return r;
                    }
                    if (ContainsPt(lay.shelf_position_row[i], x, y)) {
                        r.region = HitTestResult::SettingsShelfPosition;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.language_segment[i], x, y)) {
                        r.region = HitTestResult::SettingsLanguage;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < kWindowEffectCount; ++i) {
                    if (WindowEffectSupported(static_cast<WindowEffect>(i)) && ContainsPt(lay.effect_row[i], x, y)) {
                        r.region = HitTestResult::SettingsEffect;
                        r.index = i;
                        return r;
                    }
                }
                if (ContainsPt(lay.wallpaper_choose, x, y)) {
                    r.region = HitTestResult::SettingsWallpaper;
                    r.index = 0;
                    return r;
                }
                if (ContainsPt(lay.wallpaper_clear, x, y)) {
                    r.region = HitTestResult::SettingsWallpaper;
                    r.index = 1;
                    return r;
                }
                // Sliders: index carries the value under the pointer.
                const auto slider_zone = [&](const D2D1_RECT_F* cells) {
                    return D2D1::RectF(cells[0].left - 12.0f * scale_, cells[0].top - 8.0f * scale_,
                                       cells[2].right, cells[2].bottom + 8.0f * scale_);
                };
                if (vm.window_effect != WindowEffect::None && vm.backdrop_enabled &&
                    ContainsPt(slider_zone(lay.frame_look_row), x, y)) {
                    r.region = HitTestResult::SettingsFrameLook;
                    r.index = SettingsSliderValue(SettingsSlider(lay.frame_look_row, scale_), x,
                                                  kFrameTransparencyMax);
                    return r;
                }
                if (ContainsPt(slider_zone(lay.wallpaper_look_row), x, y)) {
                    r.region = HitTestResult::SettingsWallpaperLook;
                    r.index = SettingsSliderValue(SettingsSlider(lay.wallpaper_look_row, scale_), x,
                                                  kPanelTransparencyMax);
                    return r;
                }
                if (!vm.background_image.empty() && ContainsPt(slider_zone(lay.wallpaper_blur_row), x, y)) {
                    r.region = HitTestResult::SettingsWallpaperBlur;
                    r.index = SettingsSliderValue(SettingsSlider(lay.wallpaper_blur_row, scale_), x,
                                                  kWallpaperBlurMax);
                    return r;
                }
                if (ContainsPt(lay.hidden_files_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle;
                    r.index = 5;
                    return r;
                }
                if (ContainsPt(lay.protected_files_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 16; return r;
                }
                if (ContainsPt(lay.pinned_names_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle;
                    r.index = 6;
                    return r;
                }
                if (ContainsPt(lay.thumb_cache_button, x, y)) {
                    r.region = HitTestResult::SettingsThumbCache; r.index = 0; return r;
                }
                if (ContainsPt(lay.alias_mark_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 39; return r;
                }
                if (ContainsPt(lay.tree_sticky_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 79; return r;
                }
                if (ContainsPt(lay.scroll_past_end_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 84; return r;
                }
                if (ContainsPt(lay.vertical_tabs_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 23; return r;
                }
                if (ContainsPt(lay.tray_hide_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 37; return r;
                }
                if (ContainsPt(lay.shelf_shake_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 82; return r;
                }
                if (ContainsPt(lay.shelf_auto_hide_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 83; return r;
                }
                if (ContainsPt(lay.hints_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 24; return r;
                }
                if (vm.settings_tips_seen && ContainsPt(lay.hints_reset_button, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 25; return r;
                }
                if (ContainsPt(lay.shell_tags_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 21; return r;
                }
                for (int i = 0; i < 3; ++i) if (ContainsPt(lay.blank_click_choice[i], x, y)) {
                    r.region = HitTestResult::SettingsBlankClick; r.index = i; return r;
                }
                if (ContainsPt(lay.change_tracking_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 8; return r;
                }
                if (ContainsPt(lay.recent_items_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 86; return r;
                }
                for (int i = 0; i < 3; ++i) if (vm.settings_change_tracking && ContainsPt(lay.change_days[i], x, y)) {
                    r.region = HitTestResult::SettingsChangeDays; r.index = i; return r;
                }
                for (int i = 0; i < 2; ++i) {
                    if (ContainsPt(lay.startup_row[i], x, y)) {
                        r.region = HitTestResult::SettingsToggle;
                        r.index = i + 1;
                        return r;
                    }
                }
                if (ContainsPt(lay.close_last_tab_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 26; return r;
                }
                if (ContainsPt(lay.close_tab_double_click_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 35; return r;
                }
                if (ContainsPt(lay.sidebar_new_tab_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 85; return r;
                }
                if (ContainsPt(lay.dim_inactive_panes_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 93; return r;
                }
                if (ContainsPt(lay.confirm_delete_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 32; return r;
                }
                // 文件操作 → 网络位置 (zero rects on the other pages).
                if (ContainsPt(lay.lan_discovery_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 40; return r;
                }
                for (int i = 0; i < 3; ++i) if (vm.settings_lan_discovery && ContainsPt(lay.lan_cache_row[i], x, y)) {
                    r.region = HitTestResult::SettingsLanCache; r.index = i; return r;
                }
                if (ContainsPt(lay.network_recent_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 41; return r;
                }
                if (ContainsPt(lay.hidden_shares_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 42; return r;
                }
                if (ContainsPt(lay.network_clear_button, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 46; return r;
                }
                if (vm.settings_launch_on_startup && ContainsPt(lay.start_in_tray_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 27; return r;
                }
            } else if (vm.settings_page == 1) {
                // 搜索和索引 master switch, above everything else on the page.
                if (ContainsPt(lay.search_master_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 38; return r;
                }
                if (ContainsPt(lay.global_search_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 15; return r;
                }
                if (ContainsPt(lay.global_search_hotkey_button, x, y)) {
                    r.region = HitTestResult::SettingsGlobalSearchHotkey; return r;
                }
                if (vm.settings_global_search_enabled && ContainsPt(lay.global_search_double_ctrl_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 40; return r;
                }
                for (int i = 0; i < 3; ++i) if (vm.settings_global_search_enabled && vm.settings_global_search_double_ctrl && ContainsPt(lay.global_search_gap[i], x, y)) {
                    r.region = HitTestResult::SettingsDoubleCtrlGap; r.index = i; return r;
                }
                if (vm.settings_global_search_enabled && ContainsPt(lay.global_search_apps_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 43; return r;
                }
                if (vm.settings_global_search_enabled && vm.settings_global_search_apps && ContainsPt(lay.global_search_apps_first_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 47; return r;
                }
                if (ContainsPt(lay.search_pinyin_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 9; return r;
                }
                if (!vm.settings_jump_history_empty && ContainsPt(lay.jump_history_clear, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 45; return r;
                }
                if (ContainsPt(lay.jump_history_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 44; return r;
                }
                if (ContainsPt(lay.content_index_row, x, y)) {
                    r.region = HitTestResult::SettingsContentIndex; return r;
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.index_action[i], x, y)) {
                        r.region = HitTestResult::SettingsIndexAction;
                        r.index = i;
                        return r;
                    }
                }
                for (size_t i = 0; i < lay.index_volume_rows.size(); ++i) {
                    if (ContainsPt(lay.index_volume_rows[i], x, y)) {
                        r.region = HitTestResult::SettingsIndexVolume;
                        r.index = static_cast<int>(i);
                        return r;
                    }
                }
                if (ContainsPt(lay.index_exclude_action, x, y)) {
                    r.region = HitTestResult::SettingsIndexExcludeAction;
                    r.index = 0;
                    return r;
                }
                // System folder switch shares the region: 1 switch row,
                // 2 customize, 10 + i group i (only the configurable 0-4).
                if (ContainsPt(lay.index_system_more, x, y)) {
                    r.region = HitTestResult::SettingsIndexExcludeAction;
                    r.index = 2;
                    return r;
                }
                if (ContainsPt(lay.index_system_row, x, y)) {
                    r.region = HitTestResult::SettingsIndexExcludeAction;
                    r.index = 1;
                    return r;
                }
                for (int g = 0; g < kSystemGroupConfigurable; ++g) {
                    if (ContainsPt(lay.index_system_group[g], x, y)) {
                        r.region = HitTestResult::SettingsIndexExcludeAction;
                        r.index = 10 + g;
                        return r;
                    }
                }
                for (size_t i = 0; i < lay.index_exclude_remove.size(); ++i) {
                    if (ContainsPt(lay.index_exclude_remove[i], x, y)) {
                        r.region = HitTestResult::SettingsIndexExcludeRemove;
                        r.index = static_cast<int>(i);
                        return r;
                    }
                }
                for (int i = 0; i < 2; ++i) {
                    if (ContainsPt(lay.network_action[i], x, y)) {
                        r.region = HitTestResult::SettingsNetworkAction;
                        r.index = i;
                        return r;
                    }
                }
                for (size_t i = 0; i < lay.network_remove.size(); ++i) {
                    if (ContainsPt(lay.network_remove[i], x, y)) {
                        r.region = HitTestResult::SettingsNetworkRemove;
                        r.index = static_cast<int>(i);
                        return r;
                    }
                }
            } else if (vm.settings_page == 2) {
                // Pulse menu card: presets 60-62, tabs 64-66, restore 67.
                for(int i=0;i<3;++i) {
                    if(ContainsPt(lay.pulse_preset[i],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=60+i;return r;}
                    if(ContainsPt(lay.pulse_tab[i],x,y)) {r.region=HitTestResult::SettingsToggle;r.index=64+i;return r;}
                }
                if(ContainsPt(lay.pulse_restore,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=67;return r;}
                // Preview rows: press to drag (kSettingsMenuRowHit + item);
                // the fixed rows only report hover. 68 restores the tab's order.
                if(ContainsPt(lay.pulse_order_reset,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=kSettingsMenuOrderReset;return r;}
                if(ContainsPt(lay.pulse_preview,x,y)) {
                    WindowViewModel still=vm;still.settings_menu_drag=-1;
                    for(const auto& row:LayoutPulsePreview(still,PulsePreviewBox(lay.pulse_preview,scale_),scale_).rows)
                        if(ContainsPt(row.rect,x,y)) {r.region=HitTestResult::SettingsToggle;r.index=PulseMenuRowHit(row.row);return r;}
                }
                for(size_t i=0;i<lay.context_rows.size();++i) if(ContainsPt(lay.context_rows[i],x,y)) {
                    r.region=HitTestResult::SettingsToggle;r.index=100+static_cast<int>(i);return r;
                }
            } else if (vm.settings_page == 3) {
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(i < 2 ? lay.about_action[i] : lay.release_all, x, y)) {
                        r.region = HitTestResult::SettingsAboutAction;
                        r.index = i;
                        return r;
                    }
                }
                for (int i = 0; i < 2; ++i) {
                    if (ContainsPt(lay.apps_row[i], x, y)) {
                        r.region = HitTestResult::SettingsAboutAction;
                        r.index = 3 + i;
                        return r;
                    }
                }
                for (size_t i = 0; i < lay.release_rows.size(); ++i) {
                    if (ContainsPt(lay.release_rows[i], x, y)) {
                        r.region = HitTestResult::SettingsReleaseNote;
                        r.index = static_cast<int>(i);
                        return r;
                    }
                }
                if (ContainsPt(lay.diagnostics_perf, x, y)) {
                    r.region = HitTestResult::SettingsToggle;
                    r.index = 4;
                    return r;
                }
                if (vm.settings_tips_seen && ContainsPt(lay.hints_reset_button, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 25; return r;
                }
                if (ContainsPt(lay.hints_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 24; return r;
                }
                for (int i = 0; i < 3; ++i) {
                    if (!vm.settings_diagnostics_exporting &&
                        ContainsPt(lay.diagnostics_action[i], x, y)) {
                        r.region = HitTestResult::SettingsDiagnosticsAction;
                        r.index = i;
                        return r;
                    }
                    // 备份与迁移: indexes 3..5 (SettingsController::DiagnosticsAction).
                    if (!vm.settings_transfer_busy && ContainsPt(lay.transfer_action[i], x, y)) {
                        r.region = HitTestResult::SettingsDiagnosticsAction;
                        r.index = 3 + i;
                        return r;
                    }
                }
                for (int i = 0; i < 2; ++i) {
                    const bool enabled = i == 0
                        ? vm.settings_update_enabled && !vm.settings_update_checking &&
                            !vm.settings_update_downloading && !vm.settings_update_installing
                        : vm.settings_update_available && !vm.settings_update_installing;
                    if (enabled && ContainsPt(lay.update_action[i], x, y)) {
                        r.region = HitTestResult::SettingsUpdateAction;
                        r.index = i;
                        return r;
                    }
                }
                if (ContainsPt(lay.update_auto_row, x, y)) {
                    r.region = HitTestResult::SettingsToggle; r.index = 31; return r;
                }
            } else if (vm.settings_page == kSettingsPageNativeExtensions && lay.native_head.on && y >= lay.content.top &&
                       (ContainsPt(lay.native_head.enable, x, y) || ContainsPt(lay.native_head.enable_label, x, y) ||
                        ContainsPt(lay.native_head.more, x, y))) {
                r.region = HitTestResult::SettingsPackAction;
                r.index = static_cast<int>(ContainsPt(lay.native_head.more, x, y) ? PackAction::StoreDetailMore : PackAction::StoreDetailEnable);
                return r;
            } else if (vm.settings_page == kSettingsPageNativeExtensions && lay.native_head.on) {
                if (y < lay.content.top) return r;
                for (int i = 0; i < lay.native_head.tab_count && i < SettingsLayout::DetailHeader::kMaxTabs; ++i) {
                    if (ContainsPt(lay.native_head.tabs[i], x, y)) {
                        r.region = HitTestResult::SettingsPackAction;
                        r.index = lay.native_head.tab_actions[i];
                        return r;
                    }
                }
                if (ContainsPt(lay.native_store_crumb, x, y)) {
                    r.region = HitTestResult::SettingsPackAction;
                    r.index = static_cast<int>(PackAction::StoreBrowse);
                    return r;
                }
            } else if (vm.settings_page == kSettingsPageNativeExtensions &&
                       (ContainsPt(lay.native_store_crumb, x, y) || ContainsPt(lay.native_empty_store, x, y))) {
                r.region = HitTestResult::SettingsPackAction;
                r.index = static_cast<int>(PackAction::StoreBrowse);
                return r;
            } else if (vm.settings_page == 5 || vm.settings_page == 8) {
                const int store_target = HitTestSettingsStore(lay, vm, x, y);
                if (store_target >= 0) {
                    r.region = HitTestResult::SettingsPackAction;
                    r.index = store_target;
                    return r;
                }
                // Store surfaces must not fall through to unrelated legacy pack targets.
                if (vm.settings_page == 8 && (vm.settings_store_browse || vm.settings_store_installed)) return r;
                // Buttons first: they sit inside the clickable rows.
                const std::pair<const D2D1_RECT_F*, PackAction> pack_targets[] = {
                    {&lay.pack_native_settings, PackAction::NativeSettings},
                    {&lay.pack_open, PackAction::OpenFolder},
                    {&lay.pack_update_all, PackAction::UpdateAll},
                    {&lay.pack_manage, PackAction::ManagePacks},
                    {pack_text::ContentAvailable(vm) ? &lay.pack_content_primary : &lay.pack_ocr_enable,   // ocr_enable stays empty
                     pack_text::ContentReady(vm) ? PackAction::ContentManage : PackAction::ContentInstall},
                    // A bundled host has no button; ai_enable stays empty, so never matches.
                    {pack_text::AiPrimaryEnabled(vm) ? &lay.pack_ai_primary : &lay.pack_ai_enable,
                     pack_text::AiAction(vm)},
                    {&lay.pack_primary, vm.settings_pack_media_installed && !vm.settings_pack_installing
                                            ? PackAction::Remove : PackAction::Install},
                    {&lay.pack_enable, PackAction::Enable},
                    // 更新到: empty rects (nothing to update) never match.
                    {&lay.pack_update, PackAction::Update},
                    {&lay.pack_images_update, PackAction::ImagesUpdate},
                    {&lay.pack_raw_update, PackAction::RawUpdate},
                    {&lay.pack_images_primary, vm.settings_pack_images_installed && !vm.settings_pack_images_installing
                                                   ? PackAction::ImagesRemove : PackAction::ImagesInstall},
                    {&lay.pack_images_enable, PackAction::ImagesEnable},
                    {&lay.pack_raw_primary, vm.settings_pack_raw_installed && !vm.settings_pack_raw_installing
                        ? PackAction::RawRemove : PackAction::RawInstall},
                    {&lay.pack_raw_enable, PackAction::RawEnable},
                    {&lay.pack_detect, PackAction::UseDetected},
                    {&lay.pack_browse, PackAction::Browse},
                    {&lay.pack_custom_row, PackAction::UseCustom},
                    {&lay.pack_dl_choice, PackAction::DownloadSource},
                    {&lay.pack_speed_button, PackAction::SpeedTest},
                    {&lay.pack_auto_update_row, PackAction::AutoUpdate},
                    {&lay.pack_remove_row, PackAction::RemoveOnUninstall},
                    {&lay.trigger_choice[0], PackAction::TriggerHover},
                    {&lay.trigger_choice[1], PackAction::TriggerSpace},
                    {&lay.hover_delay_choice[0], PackAction::HoverDelayShort},
                    {&lay.hover_delay_choice[1], PackAction::HoverDelayMedium},
                    {&lay.hover_delay_choice[2], PackAction::HoverDelayLong},
                    {&lay.hover_size_choice[0], PackAction::HoverSizeSmall},
                    {&lay.hover_size_choice[1], PackAction::HoverSizeMedium},
                    {&lay.hover_size_choice[2], PackAction::HoverSizeLarge},
                    {&lay.hover_size_choice[3], PackAction::HoverSizeXLarge},
                    {&lay.hold_choice[0], PackAction::HoldOff},
                    {&lay.hold_choice[1], PackAction::HoldShort},
                    {&lay.hold_choice[2], PackAction::HoldMedium},
                    {&lay.hold_choice[3], PackAction::HoldLong},
                    {&lay.preview_size_choice[0], PackAction::PreviewSizeFit},
                    {&lay.preview_size_choice[1], PackAction::PreviewSizeStandard},
                    {&lay.preview_size_choice[2], PackAction::PreviewSizeLarge},
                    {&lay.preview_size_choice[3], PackAction::PreviewSizeMaximized},
                    {&lay.preview_size_choice[4], PackAction::PreviewSizeFullScreen},
                    {&lay.preview_remember_row, PackAction::PreviewRememberSize},
                    {&lay.space_choice[0], PackAction::SpaceClose},
                    {&lay.space_choice[1], PackAction::SpacePlayPause},
                    {&lay.loop_choice[0], PackAction::LoopAnimations},
                    {&lay.loop_choice[1], PackAction::LoopAll},
                    {&lay.loop_choice[2], PackAction::LoopNone},
                };
                for (const auto& [bounds, action] : pack_targets) {
                    if (action == PackAction::Install && !pack_text::PrimaryEnabled(vm.settings_pack_media_available,
                        vm.settings_pack_media_installed, vm.settings_pack_installing)) continue;
                    if (action == PackAction::ImagesInstall && !pack_text::PrimaryEnabled(vm.settings_pack_images_available,
                        vm.settings_pack_images_installed, vm.settings_pack_images_installing)) continue;
                    if (action == PackAction::RawInstall && !pack_text::PrimaryEnabled(vm.settings_pack_raw_available,
                        vm.settings_pack_raw_installed, vm.settings_pack_raw_installing)) continue;
                    if (bounds->right > bounds->left && ContainsPt(*bounds, x, y)) {
                        r.region = HitTestResult::SettingsPackAction;
                        r.index = static_cast<int>(action);
                        return r;
                    }
                }
            } else if (vm.settings_page == 6) {
                const int target = HitTestSettingsSysCtx(lay, vm, x, y);
                if (target >= 0) {
                    r.region = HitTestResult::SettingsSysCtx;
                    r.index = target;
                    return r;
                }
            } else if (vm.settings_page == 7) {
                const int target = HitTestSettingsShortcuts(lay, vm, x, y);
                if (target >= 0) {
                    r.region = HitTestResult::SettingsShortcuts;
                    r.index = target;
                    return r;
                }
            } else if (vm.settings_page == kSettingsPageAi) {
                const int target = HitTestSettingsAi(lay, vm, x, y);
                if (target >= 0) {
                    r.region = HitTestResult::SettingsAi;
                    r.index = target;
                    return r;
                }
            } else if (vm.settings_page == kSettingsPageAssistant) {
                const int target = HitTestSettingsAssistant(lay, vm, x, y);
                if (target >= 0) {
                    r.region = HitTestResult::SettingsAssistant;
                    r.index = target;
                    return r;
                }
            } else if (vm.settings_page == 4) {
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.dup_scope[i], x, y)) {
                        r.region = HitTestResult::SettingsDupScope;
                        r.index = i;
                        return r;
                    }
                }
                if (ContainsPt(lay.dup_browse, x, y)) {
                    r.region = HitTestResult::SettingsDupBrowse;
                    return r;
                }
                for (size_t i = 0; i < lay.dup_drives.size(); ++i) {
                    if (ContainsPt(lay.dup_drives[i], x, y)) {
                        r.region = HitTestResult::SettingsDupDrive;
                        r.index = static_cast<int>(i);
                        return r;
                    }
                }
                for (int i = 0; i < 3; ++i) {
                    if (ContainsPt(lay.dup_min_size[i], x, y)) {
                        r.region = HitTestResult::SettingsDupMinSize;
                        r.index = i;
                        return r;
                    }
                }
                if (ContainsPt(lay.dup_scan, x, y)) {
                    r.region = HitTestResult::SettingsDupScan;
                    return r;
                }
                if (ContainsPt(lay.dup_cancel, x, y)) {
                    r.region = HitTestResult::SettingsDupCancel;
                    return r;
                }
                for (size_t i = 0; i < lay.dup_keep.size(); ++i) {
                    if (ContainsPt(lay.dup_keep[i], x, y)) {
                        r.region = HitTestResult::SettingsDupKeep;
                        r.index = lay.dup_keep_group[i];
                        r.sub_index = lay.dup_keep_file[i];
                        return r;
                    }
                }
                for (size_t i = 0; i < lay.dup_open.size(); ++i) {
                    if (ContainsPt(lay.dup_open[i], x, y)) {
                        r.region = HitTestResult::SettingsDupOpen;
                        r.index = lay.dup_open_group[i];
                        r.sub_index = lay.dup_open_file[i];
                        return r;
                    }
                }
                for (size_t i = 0; i < lay.dup_group_delete.size(); ++i) {
                    if (ContainsPt(lay.dup_group_delete[i], x, y)) {
                        r.region = HitTestResult::SettingsDupGroupDelete;
                        r.index = static_cast<int>(i);
                        return r;
                    }
                }
                if (ContainsPt(lay.dup_delete_all, x, y)) {
                    r.region = HitTestResult::SettingsDupDeleteAll;
                    return r;
                }
            }
        }
        r.region = HitTestResult::Pane;
        return r;
    }

    // Drawing and hit testing share both toolbar rows.
    bool inPeek = false;
    if (SidebarPeekVisible(rect.right)) {
        const D2D1_RECT_F peek = SidebarRect(rect.right, rect.bottom);
        inPeek = x >= peek.left && x < peek.right && y >= peek.top && y < peek.bottom;
    }
    // Status bar off: the floating task pill (DrawFloatingTaskPill).
    if (!embedded_ && !StatusBarShown() && !inPeek && ContainsPt(task_pill_rect_, x, y)) {
        r.region = HitTestResult::StatusBarTask;
        for (int i = 0; i < 3; ++i)
            if (task_action_rects_[i].right > task_action_rects_[i].left &&
                ContainsPt(task_action_rects_[i], x, y)) r.sub_index = i;
        return r;
    }
    if (!inPeek && SelectionChipFloats() && vm.pane.selected_count > 0 && !vm.toolbar_drop_mode) {
        const ToolbarSelectionChip sel=FloatingSelectionChip(rect.right,rect.bottom,vm.pane.selected_count,
            static_cast<int>(vm.selection_actions.size()));
        const D2D1_RECT_F card=FloatingSelectionCard(sel.chip);
        if (sel.chip.right > sel.chip.left && ContainsPt(card,x,y)) {
            r.region=HitTestResult::ToolbarSelAction; r.index=-1;
            for (int i=0;i<kSelChipSlots;++i) if (ContainsPt(sel.buttons[static_cast<size_t>(i)],x,y)) r.index=i;
            if (r.index<0 && ContainsPt(sel.label,x,y)) r.index=kSelChipLabel;
            return r;
        }
    }
    // 收藏栏: the row under the command row; its empty part still belongs to it.
    if (favorites_bar_ && !inPeek && x >= ToolbarLeft(rect.right) && x < ToolbarRight(rect.right) &&
        y >= title_bar_height_ + toolbar_height_ - kFavoritesBarHeightDip * scale_ &&
        y < title_bar_height_ + toolbar_height_) {
        const FavoritesBarLayout bar = FavoritesBarLayoutAt(vm, rect.right);
        if (bar.dock.right > bar.dock.left && ContainsPt(bar.dock, x, y)) {
            r.region = HitTestResult::FavoritesBarDock;
            r.control_bounds = bar.dock;
            return r;
        }
        r.region = HitTestResult::FavoritesBarItem;
        r.index = -1;
        for (size_t i = 0; i < bar.items.size(); ++i) {
            // A separator is part of the empty bar.
            if (!ContainsPt(bar.items[i], x, y) || (i < vm.favorites_bar.size() && vm.favorites_bar[i].separator))
                continue;
            r.index = static_cast<int>(i);
            r.control_bounds = bar.items[i];
            if (i < vm.favorites_bar.size()) {
                const auto& f = vm.favorites_bar[i];
                r.path = f.path;
                // A folder's last 20 DIP: its ⌄ (the subfolders).
                if (f.folder && !f.group && !f.offline && !bar.icon_only && vm.favorites_bar_drag < 0 &&
                    x >= bar.items[i].right - 20 * scale_)
                    r.region = HitTestResult::FavoritesBarChevron;
            }
            return r;
        }
        if (bar.first_hidden >= 0 && ContainsPt(bar.more, x, y)) {
            r.region = HitTestResult::FavoritesBarMore;
            r.index = bar.first_hidden;
            r.control_bounds = bar.more;
        }
        return r;
    }
    const D2D1_RECT_F bottomCommands = CommandRowAtBottom() ? CommandToolbarRect(rect.right) : D2D1_RECT_F{};
    // Beside a full-height sidebar the rows stop at its edge; the title bar
    // (an address row moved there) still runs the full width.
    const bool toolbarColumn = (!embedded_ && y < title_bar_height_) ||
        (x >= ToolbarLeft(rect.right) && x < ToolbarRight(rect.right));
    if (!inPeek && toolbarColumn && (y < title_bar_height_ +
        (embedded_ ? NavigationHeightDip() * scale_ : toolbar_height_) || ContainsPt(bottomCommands, x, y))) {
        const auto toolbar = ToolbarLayoutAt(rect.right,
            NewButtonWidthPx(ToolbarSpan(rect.right) < 600 * scale_), vm.pane.filter_expand);
        const HitTestResult::Region nav[] = {HitTestResult::NavBack, HitTestResult::NavForward,
            HitTestResult::NavUp, HitTestResult::NavRefresh};
        const bool searchOverlay=vm.address_searching && toolbar.merged_search;
        for (int i=0; i<4; ++i) if (ContainsPt(toolbar.navigation[i],x,y)) {r.region=nav[i]; return r;}
        // Hit-test the same rect the chrome is drawn in; toolbar.search can be wider,
        // which shifted every chip target (e.g. the options icon toggled the mode).
        const auto searchBounds=searchOverlay || vm.address_searching ? SearchBarRect(rect.right) : toolbar.search;
        if (ContainsPt(searchBounds,x,y)) {
            r.region = HitTestResult::AddressSearch;
            if (vm.address_searching) {
                const auto layout = AddressSearchLayoutFor(searchBounds);
                r.region = HitTestResult::AddressSearchInput;
                if (ContainsPt(layout.scope,x,y)) r.region=HitTestResult::AddressSearchScope;
                else if (ContainsPt(layout.name,x,y)) r.region=HitTestResult::AddressSearchMode;
                else if (ContainsPt(layout.content,x,y)) r.region=HitTestResult::AddressSearchContent;
                else if (ContainsPt(layout.close,x,y)) r.region=vm.address_editing && vm.address_search_has_text
                    ? HitTestResult::AddressSearchClear : HitTestResult::AddressSearchClose;
                else if (ContainsPt(layout.options,x,y)) r.region=HitTestResult::AddressSearchOptions;
                else if (vm.address_search_has_text && ContainsPt(layout.clear,x,y)) r.region=HitTestResult::AddressSearchClear;
            }
            return r;
        }
        if (ContainsPt(toolbar.address,x,y)) {
            r.region=HitTestResult::AddressBar;
            if (FavoritesButtonShown() && !vm.address_editing && !vm.address_searching &&
                ContainsPt(AddressFavoritesRect(rect.right),x,y)) {
                r.region=HitTestResult::AddressFavorites;
                r.control_bounds=AddressFavoritesRect(rect.right);
                return r;
            }
            if (!vm.address_editing && x < toolbar.address.right-(FavoritesButtonShown() ? 28*scale_ : 0)) {
                std::vector<BreadcrumbPlaced> placed;
                BreadcrumbStrip strip;
                BreadcrumbLayout(vm.pane,rect.right,placed,&strip);
                // A scrolled-away part of a long path is not clickable.
                const bool in_view=strip.overflow<=0.0f || (x>=strip.view.left && x<strip.view.right);
                if (in_view && !placed.empty() && placed.front().text == L"\u2026" &&
                    (toolbar.merged_search || toolbar.navigation_tier == NavigationTier::Narrow)) {
                    auto more = placed.front().rc;
                    if (placed.size() > 1) more.right = placed[1].rc.left;
                    if (ContainsPt(more, x, y)) {
                        r.region = HitTestResult::BreadcrumbArrow; r.index = -2;
                        r.path = placed.front().path; r.control_bounds = more; return r;
                    }
                }
                if (in_view) for (size_t i=0;i<placed.size();++i) {
                    if (i+1==placed.size() && (vm.pane.is_query_search ||
                        (!vm.pane.path.empty() && fs::IsVirtualPath(vm.pane.path)))) break;
                    auto arrow = placed[i].rc;
                    arrow.left = arrow.right;
                    arrow.right = i+1<placed.size() ? placed[i+1].rc.left : arrow.left+14.0f*scale_;
                    if (ContainsPt(arrow,x,y)) {
                        r.region=HitTestResult::BreadcrumbArrow; r.index=(int)i;
                        r.path=placed[i].path; r.control_bounds=arrow; return r;
                    }
                }
                if (in_view) for (size_t i=0;i<placed.size();++i) if (ContainsPt(placed[i].rc,x,y)) {
                    r.region=HitTestResult::BreadcrumbSegment; r.index=(int)i; r.path=placed[i].path; break;
                }
            }
            return r;
        }
        {
            // The folded pane header's view segment (two bands): the pane's own regions, pane 0.
            const D2D1_RECT_F view_rects[] = {toolbar.view_details, toolbar.view_icons, toolbar.view_menu};
            const HitTestResult::Region view_regions[] = {HitTestResult::PaneDetails, HitTestResult::PaneMediumIcons,
                                                          HitTestResult::PaneViewButton};
            for (int i = 0; i < 3; ++i) if (view_rects[i].right > view_rects[i].left && ContainsPt(view_rects[i], x, y)) {
                r.region = view_regions[i]; r.index = 0; r.pane_index = 0; return r;
            }
        }
        if (toolbar.sort.right>toolbar.sort.left && ContainsPt(toolbar.sort,x,y)) {r.region=HitTestResult::ToolbarSort; return r;}
        if (toolbar.group.right>toolbar.group.left && ContainsPt(toolbar.group,x,y)) {
            const bool chip=toolbar_group_>0 && toolbar.group.right-toolbar.group.left>=60*scale_;
            r.region=chip && ContainsPt(ToolbarGroupClearRect(toolbar.group,scale_),x,y)
                ? HitTestResult::ToolbarGroupClear : HitTestResult::ToolbarGroup;
            return r;
        }
        if (ContainsPt(toolbar.overflow,x,y)) {r.region=HitTestResult::ToolbarMore; return r;}
        if (toolbar.filter.right>toolbar.filter.left && ContainsPt(toolbar.filter,x,y)) {
            r.region = !vm.pane.filter_text.empty() && vm.pane.filter_expand >= 0.985f &&
                ContainsPt(FilterClearRect(rect,vm.pane.filter_expand),x,y)
                ? HitTestResult::FilterClear : HitTestResult::FilterBox;
            return r;
        }
        if (ContainsPt(toolbar.create,x,y)) {
            const bool compactNew=ToolbarCompact(rect.right);
            r.region=ContainsPt(NewArrowSegment(toolbar.create,compactNew),x,y)
                ? HitTestResult::NewButtonArrow : HitTestResult::NewButton;
            return r;
        }
        if (vm.pane.selected_count > 0 && !vm.toolbar_drop_mode) {
            const ToolbarSelectionChip sel=SelectionChipAt(toolbar,rect.right,vm.pane.selected_count,
                static_cast<int>(vm.selection_actions.size()));
            if (ContainsPt(sel.chip,x,y)) {
                // The chip body (-1) takes the right-click menu too.
                r.region=HitTestResult::ToolbarSelAction; r.index=-1;
                for (int i=0;i<kSelChipSlots;++i) if (ContainsPt(sel.buttons[static_cast<size_t>(i)],x,y)) r.index=i;
                if (r.index<0 && ContainsPt(sel.label,x,y)) r.index=kSelChipLabel;   // the selection menu
                return r;
            }
        }
        for (size_t i=0;i<toolbar.pins.size();++i) if (ContainsPt(toolbar.pins[i],x,y)) {
            r.region=HitTestResult::ToolbarPin; r.index=static_cast<int>(i); return r;
        }
        if (ContainsPt(toolbar.pin_label,x,y)) { r.region=HitTestResult::ToolbarPinLabel; return r; }
        const HitTestResult::Region commands[]={HitTestResult::Cut,HitTestResult::Copy,HitTestResult::Paste,
            HitTestResult::Rename,HitTestResult::Delete,HitTestResult::SplitButton,HitTestResult::DetailsToggle,HitTestResult::PaneColumnLayout};
        for(int i=0;i<8;++i) if(ContainsPt(toolbar.commands[i],x,y)) {r.region=commands[i]; return r;}
        return r;
    }
    // Status bar. Only the transfer summary (center-right) is a control;
    // the left folder/selection text must not reopen the copy dialog.
    if (y >= rect.bottom - status_height_) {
        r.region = StatusBarHitRegion(vm, rect, x, y, scale_, status_height_,
                                      compositor_, &r.index);
        if (r.region == HitTestResult::StatusBarTask) {
            // Use the exact visible capsule and button bounds, including compact mode.
            if (!ContainsPt(task_pill_rect_, x, y)) r.region = HitTestResult::StatusBar;
            for (int i = 0; i < 3; ++i)
                if (task_action_rects_[i].right > task_action_rects_[i].left &&
                    ContainsPt(task_action_rects_[i], x, y)) r.sub_index = i;
        }
        return r;
    }

    // Sidebar.
    D2D1_RECT_F sb = SidebarRect(rect.right, rect.bottom);
    if (x >= sb.left && x < sb.right && y >= sb.top && y < sb.bottom) {
        D2D1_RECT_F track{}, thumb{};
        float max_scroll = 0.0f;
        if (SidebarScrollbarGeometry(vm, rect.right, rect.bottom, track, thumb, max_scroll) &&
            ContainsPt(track, x, y)) {
            r.region = HitTestResult::Scrollbar;
            r.sub_index = 2; // Sidebar, independent of pane scrollbars.
            return r;
        }
        std::vector<SidebarSlot> slots;
        std::vector<SidebarGroupBand> bands;
        SidebarFavoritesLayout favorites;
        LayoutSidebar(vm, sb, scale_, slots, &bands, &favorites);
        if (ContainsPt(favorites.clip, x, y) && glass::ScrollbarHitTest(favorites.bar, x, y)) {
            r.region = HitTestResult::Scrollbar;
            r.sub_index = kSidebarFavoritesScrollbar;
            return r;
        }
        const bool compact = SidebarRailLayout(sb.right - sb.left, scale_);
        for (int i = static_cast<int>(slots.size()) - 1; i >= 0; --i) {
            const auto& slot = slots[i];
            if (!ContainsPt(slot.rc, x, y)) continue;
            if (slot.clip.bottom > slot.clip.top && !ContainsPt(slot.clip, x, y)) continue;
            if (slot.content_bottom > 0.0f && y >= slot.content_bottom) continue;  // cut off by the edge
            if (slot.kind == SidebarSlot::RailMore) continue; // decoration only
            if (slot.kind == SidebarSlot::TrayRelease) {
                r.region = HitTestResult::TrayRelease;
                r.index = slot.batch;
                return r;
            }
            if (slot.kind == SidebarSlot::TrayClear) {
                r.region = HitTestResult::TrayClear;
                return r;
            }
            if (slot.kind == SidebarSlot::Rail) {
                // Narrow rail: the short title row folds the section, and a
                // folded section's icon row reopens it. The icon row reports
                // sub_index 2 so each row lights on its own (1 stays the
                // wide header's title link).
                r.region = HitTestResult::SidebarHeader;
                r.index = slot.group;
                r.sub_index = slot.sub == 1 ? 2 : 0;
                if (slot.group >= 0 && slot.group < static_cast<int>(vm.sidebar.size())) {
                    r.sidebar_section = vm.sidebar[slot.group].id;
                    r.label = vm.sidebar[slot.group].header;
                }
                return r;
            }
            if (slot.kind == SidebarSlot::Header) {
                const float action_left = slot.rc.right - 56.0f * scale_;
                const float action_right = slot.rc.right - 28.0f * scale_;
                r.sidebar_action = vm.sidebar[slot.group].add_action;
                r.region = r.sidebar_action != SidebarAddAction::None &&
                           x >= action_left && x < action_right
                    ? HitTestResult::SidebarHeaderAction : HitTestResult::SidebarHeader;
                r.index = slot.group;
                r.sidebar_section = vm.sidebar[slot.group].id;
                r.label = vm.sidebar[slot.group].header;
                const SidebarGroup& group = vm.sidebar[slot.group];
                if (r.region == HitTestResult::SidebarHeader && group.navigable) {
                    // #80: sub_index 1 = the title link; the rest folds.
                    const D2D1_RECT_F title = painter_.SidebarSectionHeaderTitleRect(
                        slot.rc, group.header, !group.icon_glyph.empty() || group.extension_icon_id != 0);
                    if (ContainsPt(title, x, y)) r.sub_index = 1;
                }
                return r;
            }
            if (slot.kind == SidebarSlot::TrayPanel && !compact) {
                // Shelf redesign: strip / drop halves / shelf controls.
                using pulse::l10n::StringId;
                const TrayDeckView& deck = vm.tray_deck;
                const TrayShelfGeom g = TrayShelfGeometry(deck, slot.rc, scale_,
                    [this](const std::wstring& t, bool compact_text) { return ShelfMeasure(t, compact_text); });
                r.region = HitTestResult::TrayShelf;
                r.index = static_cast<int>(TrayShelfHit::Panel);
                auto zone = [&](const D2D1_RECT_F& rc, TrayShelfHit h, std::wstring tip = {}) {
                    if (!ContainsPt(rc, x, y)) return false;
                    r.index = static_cast<int>(h);
                    r.label = std::move(tip);
                    return true;
                };
                switch (static_cast<TrayStage>(deck.stage)) {
                case TrayStage::Strip:
                    // Sidebar v3 hint strip (or the Ctrl+C 收入 offer inside it).
                    if (deck.clip_count > 0 && zone(g.strip_clip, TrayShelfHit::Clip)) break;
                    zone(g.strip_box, TrayShelfHit::Strip);
                    break;
                case TrayStage::Floated:
                    // The whole "正在桌面上浮动" strip docks the shelf back.
                    zone(g.strip_box, TrayShelfHit::Dock, pulse::l10n::Get(StringId::ShelfDockTip));
                    break;
                case TrayStage::Dock:
                    break;
                case TrayStage::Drop: {
                    bool chip = false;
                    for (size_t ci = 0; ci < g.drop_chips.size() && !chip; ++ci) {
                        const int target = g.drop_chip_target[ci];
                        if (zone(g.drop_chips[ci], target == 2 ? TrayShelfHit::DropNewShelf : TrayShelfHit::DropShelfChip)) {
                            r.sub_index = target;
                            chip = true;
                        }
                    }
                    if (chip) break;
                    if (!zone(g.half[1], TrayShelfHit::DropMove)) zone(g.half[0], TrayShelfHit::DropCopy);
                    break;
                }
                case TrayStage::Open: {
                    const TrayOpenGeom og = TrayOpenGeometry(deck, slot.rc, scale_,
                        [this](const std::wstring& t, bool compact_text) { return ShelfMeasure(t, compact_text); });
                    if (zone(og.collapse, TrayShelfHit::Collapse, pulse::l10n::Get(StringId::TrayCollapseTip))) break;
                    bool done = false;
                    for (size_t fi = 0; fi < og.filters.size() && !done; ++fi)
                        if (zone(og.filters[fi], TrayShelfHit::Filter)) { r.sub_index = og.filter_id[fi]; done = true; }
                    if (done) break;
                    if (y >= og.footer.top) {
                        if (deck.checked > 0 && zone(og.none_link, TrayShelfHit::SelNone)) break;
                        if (deck.checked == 2 && zone(og.cmp, TrayShelfHit::Compare)) break;
                        if (zone(og.dd, TrayShelfHit::ReleaseMenu)) break;
                        zone(og.go, TrayShelfHit::Release);
                        break;
                    }
                    if (!ContainsPt(og.list, x, y)) break;
                    r.index = static_cast<int>(TrayShelfHit::List);
                    for (size_t ri = 0; ri < og.rows.size(); ++ri) {
                        const TrayOpenRow& row = deck.open_rows[ri];
                        if (row.group_start && zone(og.head_open[ri], TrayShelfHit::GroupOpen, row.group_path)) {
                            r.path = row.group_path;
                            r.sub_index = static_cast<int>(ri);
                            break;
                        }
                        if (row.out_t <= 0.0f && zone(og.rows[ri], TrayShelfHit::Row)) {
                            r.sub_index = static_cast<int>(ri);
                            r.path = row.path;
                            break;
                        }
                    }
                    break;
                }
                case TrayStage::Shelf: {
                    // Sidebar v3 compact card: stack, expand / tear off (shown
                    // on hover), ✕ clear, release + ▾. Nothing else.
                    if (deck.clip_count > 0 && zone(g.clip_row, TrayShelfHit::Clip)) break;
                    if (zone(g.fan, TrayShelfHit::Fan, pulse::l10n::Get(StringId::ShelfPileTip))) break;
                    if (zone(g.clear, TrayShelfHit::Clear, pulse::l10n::Get(StringId::TrayClearTip))) break;
                    if (zone(g.popout, TrayShelfHit::Popout, pulse::l10n::Get(StringId::ShelfPopoutTip))) break;
                    if (zone(g.expand, TrayShelfHit::Expand, pulse::l10n::Get(StringId::TrayExpandTip))) break;
                    if (zone(g.dd, TrayShelfHit::ReleaseMenu)) break;
                    zone(g.go, TrayShelfHit::Release);
                    break;
                }
                }
                return r;
            }
            if (slot.kind == SidebarSlot::TrayPanel) {
                // Card stack: only the top live card is interactive (the
                // peeking layers are decoration); ghosts are inert. Footer
                // pager buttons page through the stack.
                if (!compact) {
                    const TrayDeckView& deck = vm.tray_deck;
                    if (deck.live_count > 0) {
                        if (TrayDestRowH(deck, scale_) > 0.0f) {
                            for (int d = 0; d < static_cast<int>(deck.dests.size()); ++d) {
                                if (!ContainsPt(TrayDestChipRect(slot.rc, deck, scale_, d), x, y))
                                    continue;
                                r.region = HitTestResult::TrayDest;
                                r.index = d;
                                r.path = deck.dests[static_cast<size_t>(d)].path;
                                return r;
                            }
                        }
                        if (TrayStaleRowH(deck, scale_) > 0.0f) {
                            for (int b = 0; b < 2; ++b) {
                                if (!ContainsPt(TrayStaleButtonRect(slot.rc, deck, scale_, b), x, y))
                                    continue;
                                r.region = HitTestResult::TrayStale;
                                r.index = b;
                                return r;
                            }
                        }
                        const D2D1_RECT_F deck_rc = TrayDeckArea(slot.rc, deck, scale_);
                        const std::wstring index_text = TrayIndexText(deck);
                        const TrayFooterGeom f = TrayFooterGeometry(deck_rc, scale_,
                            deck.comparing ? 1 : deck.total_count, compositor_ ? MeasureTextWidth(
                                compositor_->DwriteFactory(), compositor_->SmallFormat(),
                                index_text) : 30.0f * scale_, deck.can_compare);
                        if (deck.can_compare && ContainsPt(f.compare, x, y)) {
                            r.region = HitTestResult::TrayCompare;
                            r.index = 0;
                            return r;
                        }
                        if (f.pager && ContainsPt(f.prev, x, y)) {
                            r.region = HitTestResult::TrayPrev;
                            return r;
                        }
                        if (f.pager && ContainsPt(f.next, x, y)) {
                            r.region = HitTestResult::TrayNext;
                            return r;
                        }
                        if (deck.comparing) {
                            // Compare table: only the content cell is live (before it runs).
                            const TrayCompareGeom cg = TrayCompareGeometry(deck_rc, scale_, deck.thumb_dip);
                            const bool can_diff = deck.compare.content == 3 && deck.compare.text == 1;
                            if ((deck.compare.content == 0 || can_diff) &&
                                ContainsPt(TrayCompareCell(cg, 4, 2), x, y)) {
                                r.region = HitTestResult::TrayCompare;
                                r.index = can_diff ? 2 : 1;
                            }
                            return r;
                        }
                        const TrayStackGeom g = TrayStackGeometry(deck_rc, scale_, deck.thumb_dip);
                        for (int c = 0; c < deck.live_count; ++c) {
                            const TrayCardView& card = deck.cards[static_cast<size_t>(c)];
                            if (card.ghost || card.depth > 0.5f) continue;
                            bool close_zone = false;
                            bool intent_zone = false;
                            if (!TrayCardHit(g, card, deck.spread, x, y, &close_zone,
                                             &intent_zone)) continue;
                            if (intent_zone && !close_zone && card.batch >= 0) {
                                r.region = HitTestResult::TrayIntent;
                                r.index = card.batch;
                                r.sub_index = c; // display index (hover identity)
                            } else if (close_zone) {
                                r.region = HitTestResult::TrayItemRemove;
                                r.index = card.batch;
                                r.sub_index = card.sub;
                            } else {
                                r.region = HitTestResult::TrayCard;
                                r.index = c; // display index (hover identity)
                            }
                            return r;
                        }
                    }
                }
                return r;
            }
            if (slot.kind == SidebarSlot::Item || slot.kind == SidebarSlot::Drive ||
                slot.kind == SidebarSlot::Tag) {
                if (slot.group >= 0 && slot.item >= 0) {
                    const auto& item = vm.sidebar[slot.group].items[slot.item];
                    if (item.workspace_empty && (compact || ContainsPt(WorkspaceActionRect(slot.rc, scale_, 4), x, y))) {
                        r.region = HitTestResult::SidebarWorkspaceAction;
                        r.index = slot.run;
                        r.sub_index = 4;
                        r.path = item.path;
                        return r;
                    }
                    if (!compact && item.workspace_index >= 0) {
                        for (int action = 0; action < (item.workspace_dirty ? 4 : 2); ++action) {
                            if (ContainsPt(WorkspaceActionRect(slot.rc, scale_, action), x, y)) {
                                r.region = HitTestResult::SidebarWorkspaceAction;
                                r.index = slot.run;
                                r.sub_index = action;
                                r.path = item.path;
                                return r;
                            }
                        }
                    }
                    if (!compact && item.workspace_index < 0 && SidebarItemHasUnpin(item) &&
                        ContainsPt(WorkspaceUnpinRect(slot.rc, scale_), x, y)) {
                        r.region = HitTestResult::SidebarItemAction;
                        r.index = slot.run;
                        r.path = item.path;
                        return r;
                    }
                    if (!compact && item.bar_switch &&
                        ContainsPt(SidebarBarSwitchRect(slot.rc, scale_), x, y)) {
                        r.region = HitTestResult::SidebarBarSwitch;
                        r.index = slot.run;
                        r.path = item.path;
                        return r;
                    }
                    if (!compact && item.expandable &&
                        ContainsPt(SidebarExpandRect(item.workspace_index >= 0 ? D2D1::RectF(slot.rc.left, slot.rc.top, slot.rc.right, slot.rc.top + 44.0f * scale_) : slot.rc, scale_), x, y)) {
                        r.region = HitTestResult::SidebarItemExpand;
                        r.index = slot.run;
                        r.path = item.path;
                        r.sidebar_section = vm.sidebar[slot.group].id;
                        r.sidebar_item = slot.item;
                        r.extension_item_handle = item.extension_item_handle;
                        return r;
                    }
                    r.path = item.path;
                    r.extension_item_handle = item.extension_item_handle;
                }
                r.region = HitTestResult::SidebarItem;
                r.index = slot.run;
                if (slot.group >= 0 && slot.group < static_cast<int>(vm.sidebar.size())) {
                    r.sidebar_section = vm.sidebar[slot.group].id;
                    r.sidebar_item = slot.item;
                    if (slot.item >= 0 &&
                        slot.item < static_cast<int>(vm.sidebar[slot.group].items.size())) {
                        const auto& item = vm.sidebar[slot.group].items[slot.item];
                        r.label = item.label;
                        // The rail shows only the drive letter; its tooltip
                        // carries the free space the wide row would show.
                        if (compact && item.is_drive && !item.detail.empty())
                            r.label += L" \x00B7 " + item.detail;
                    }
                }
                return r;
            }
        }
        // Empty space that sits inside a section reports that section: the
        // right-click menu must match what the cursor is over. Space below every
        // section keeps index -1 and falls back to the pane-wide menu.
        r.region = HitTestResult::SidebarBlank;
        for (const auto& band : bands) {
            if (y >= band.top && y < band.bottom) { r.index = band.group; break; }
        }
        // Report the section too, so callers can key off ids everywhere.
        if (r.index >= 0 && r.index < static_cast<int>(vm.sidebar.size()))
            r.sidebar_section = vm.sidebar[static_cast<size_t>(r.index)].id;
        return r;
    }

    // Details panel (right edge): its interactive rects come from the same
    // layout the draw path uses.
    if (vm.details_visible) {
        // Docked at the bottom: the splitter is the top edge, the well sits
        // left of the metadata column.
        const D2D1_RECT_F card = DetailsPanelRect(rect.right, rect.bottom);
        const bool bottom = DetailsAtBottom();
        const bool on_splitter = bottom
            ? std::abs(y - card.top) <= 4.0f * scale_ && x >= card.left && x < card.right
            : std::abs(x - card.left) <= 4.0f * scale_ && y >= card.top && y < card.bottom;
        if (card.right > card.left && on_splitter) {
            r.region = HitTestResult::DetailsResize;
            return r;
        }
        if (card.right > card.left && x >= card.left && x < card.right &&
            y >= card.top && y < card.bottom) {
            DetailsPanelView info_view;
            const DetailsPanelView& dv = DetailsInfoView(vm.details, bottom, info_view);
            const DetailsSplit columns = DetailsSplitOf(card, vm.details);
            if (ContainsPt(columns.well, x, y)) { r.region = HitTestResult::DetailsPreview; return r; }
            const D2D1_RECT_F panel = columns.info;
            DetailsHitRects hitRects;
            const float previewH = dv.preview_enabled
                ? DetailsPreviewHeight(panel, scale_, dv.preview_expansion, dv, InlineCommands()) : 0.0f;
            LayoutDetailsPanel(panel, scale_, dv,
                               compositor_ ? compositor_->DwriteFactory() : nullptr,
                               compositor_ ? compositor_->SmallFormat() : nullptr,
                               compositor_, previewH, hitRects, EmbeddedPickerLayout() && vm.details.preview_only);
            if (ContainsPt(hitRects.preview_enable, x, y)) { r.region = HitTestResult::DetailsPreviewEnable; return r; }
            if (ContainsPt(hitRects.preview, x, y)) { r.region = HitTestResult::DetailsPreview; return r; }
            if (ContainsPt(hitRects.preview_toggle, x, y)) { r.region = HitTestResult::DetailsPreviewToggle; return r; }
            if (EmbeddedPickerLayout() && vm.details.preview_only) {
                if (vm.details.picker_save_mode) {
                    if (!vm.details.picker_save_to_tray) {
                        if (ContainsPt(hitRects.save_after_show, x, y)) r.region = HitTestResult::DetailsSaveAfterShow;
                        else if (ContainsPt(hitRects.save_after_copy, x, y)) r.region = HitTestResult::DetailsSaveAfterCopy;
                    }
                    return r;
                }
                if (ContainsPt(hitRects.open, x, y)) r.region = HitTestResult::DetailsOpen;
                else if (ContainsPt(hitRects.copy_path, x, y)) r.region = HitTestResult::DetailsCopyPath;
                else if (ContainsPt(hitRects.new_tab, x, y)) r.region = HitTestResult::DetailsNewTab;
                return r;
            }
            if (dv.preview_only && dv.preview_enabled) return r;
            if (ContainsPt(hitRects.rename, x, y)) { r.region = HitTestResult::DetailsRename; return r; }
            if (ContainsPt(hitRects.open, x, y)) { r.region = HitTestResult::DetailsOpen; return r; }
            if (ContainsPt(hitRects.star, x, y)) { r.region = HitTestResult::DetailsStar; return r; }
            if (ContainsPt(hitRects.new_tab, x, y)) { r.region = HitTestResult::DetailsNewTab; return r; }
            if (ContainsPt(hitRects.copy_path, x, y)) { r.region = HitTestResult::DetailsCopyPath; return r; }
            if (ContainsPt(hitRects.more, x, y)) { r.region = HitTestResult::DetailsMore; return r; }
            if (ContainsPt(hitRects.tag_add, x, y)) { r.region = HitTestResult::DetailsTagAdd; return r; }
            if (ContainsPt(hitRects.attr_advanced, x, y)) { r.region = HitTestResult::DetailsAttrToggle; r.index = 2; return r; }
            if (ContainsPt(hitRects.attr_readonly, x, y)) { r.region = HitTestResult::DetailsAttrToggle; r.index = 0; return r; }
            if (ContainsPt(hitRects.attr_hidden, x, y)) { r.region = HitTestResult::DetailsAttrToggle; r.index = 1; return r; }
            if (ContainsPt(hitRects.security_change, x, y)) { r.region = HitTestResult::DetailsSecurityChange; return r; }
            if (ContainsPt(hitRects.git_open, x, y)) { r.region = HitTestResult::DetailsGitOpen; return r; }
            if (ContainsPt(hitRects.git_stage, x, y)) { r.region = HitTestResult::DetailsGitStage; return r; }
            if (ContainsPt(hitRects.git_discard, x, y)) { r.region = HitTestResult::DetailsGitDiscard; return r; }
            if (ContainsPt(hitRects.git_history, x, y)) { r.region = HitTestResult::DetailsGitHistory; return r; }
            for (int i = 0; i < 3; ++i) {
                if (ContainsPt(hitRects.git_hist_restore[i], x, y)) {
                    r.region = HitTestResult::DetailsGitRestore;
                    r.index = i;
                    return r;
                }
            }
            for (size_t i = 0; i < hitRects.preset_chips.size(); ++i) {
                if (ContainsPt(hitRects.preset_chips[i], x, y)) {
                    r.region = HitTestResult::DetailsPresetTag;
                    r.index = hitRects.preset_ids[i];
                    return r;
                }
            }
            for (size_t i = 0; i < hitRects.section_headers.size(); ++i) {
                if (ContainsPt(hitRects.section_headers[i], x, y)) {
                    r.region = HitTestResult::DetailsSection;
                    r.index = hitRects.section_ids[i];
                    return r;
                }
            }
            return r; // panel surface swallows the click
        }
    }

    // Multi-plugin extension dock Tab Strip (>= 2 docked panels).
    if (vm.extension_dock.Visible() && vm.extension_dock.ShowTabStrip()) {
        const D2D1_RECT_F dock = ExtensionDockRectFor(rect.right, rect.bottom, vm.extension_dock.dock_override);
        if (dock.right > dock.left && dock.bottom > dock.top) {
            const auto geom = ComputeExtensionDockGeometry(
                ExtensionDockRectF{dock.left, dock.top, dock.right, dock.bottom},
                vm.extension_dock.tabs.size(), scale_);
            bool is_close = false;
            const int tab_idx = HitTestExtensionDockTabStrip(geom, x, y, &is_close);
            if (tab_idx >= 0) {
                r.region = is_close ? HitTestResult::ExtensionDockTabClose : HitTestResult::ExtensionDockTab;
                r.index = tab_idx;
                if (static_cast<size_t>(tab_idx) < vm.extension_dock.tabs.size()) {
                    r.label = vm.extension_dock.tabs[static_cast<size_t>(tab_idx)].title;
                }
                return r;
            }
            if (geom.strip.Contains(x, y)) return r;
        }
    }

    // Pane content (one or more split leaves).
    D2D1_RECT_F content = ContentRect(rect.right, rect.bottom);
    if (x < content.left || x >= content.right || y < content.top || y >= content.bottom) return r;

    // The swap button only exists while its divider (or the button) is hovered,
    // so it never takes clicks meant for the pane edges underneath.
    if (vm.hover_region == static_cast<int>(HitTestResult::Splitter) && !vm.splitter_pressed) {
        for (int i = 0; i < static_cast<int>(vm.splitters.size()); ++i) {
            const auto& sp = vm.splitters[static_cast<size_t>(i)];
            if (sp.swap_rect.right <= sp.swap_rect.left) continue;
            if (vm.hover_control_index != i && vm.hover_control_index != kSplitterSwapIndex + i) continue;
            if (x >= sp.swap_rect.left && x < sp.swap_rect.right &&
                y >= sp.swap_rect.top && y < sp.swap_rect.bottom) {
                r.region = HitTestResult::Splitter;
                r.index = kSplitterSwapIndex + i;
                return r;
            }
        }
    }
    for (int i = 0; i < static_cast<int>(vm.splitters.size()); ++i) {
        const auto& sp = vm.splitters[static_cast<size_t>(i)];
        if (x >= sp.hit_rect.left && x < sp.hit_rect.right &&
            y >= sp.hit_rect.top && y < sp.hit_rect.bottom) {
            r.region = HitTestResult::Splitter;
            r.index = i;
            return r;
        }
    }

    pane_close_visible_ = vm.pane_slots.size() > 1;
    pane_expand_visible_ = vm.layout_controls.pane_names.size() > 1 && vm.layout_controls.zoom_index < 0;
    auto hitPaneBounds = [&](const PaneViewModel& paneVm, const D2D1_RECT_F& paneRect, int paneIndex, bool focused) -> HitTestResult {
        // Header controls use the full pane; below the header the column
        // view narrows the regular list to its body.
        D2D1_RECT_F paneRc = paneRect;
        HitTestResult out;
        out.pane_index = paneIndex;
        // Returning panes are still snapshot-only; never hit invisible rows below them.
        if(pane_zoom_motion_.start && pane_zoom_motion_.restoring && paneIndex!=pane_zoom_motion_.excluded) {
            out.pane_index=-1; return out;
        }
        if (x < paneRc.left || x >= paneRc.right || y < paneRc.top || y >= paneRc.bottom)
            return out;
        const auto picker_recent = EmbeddedPickerRecentRect(paneRect);
        if (EmbeddedPickerRecentHeight() > 0 && ContainsPt(picker_recent, x, y)) return out;
        if (vm.layout_controls.zoom_index >= 0) {
            auto chip=PaneZoomChipRect(paneVm,paneRc);chip.left=std::max(chip.left,chip.right-72*scale_);
            if(ContainsPt(chip,x,y)){out.region=HitTestResult::PaneExpand;out.index=paneIndex;return out;}
        }
        if (pane_expand_visible_ && ContainsPt(PaneExpandRect(paneRc), x, y)) { out.region=HitTestResult::PaneExpand;out.index=paneIndex;return out; }
        if (vm.pane_slots.size() > 1 && ContainsPt(PaneCloseRect(paneRc), x, y)) {
            out.region = HitTestResult::PaneClose;
            out.index = paneIndex;
            return out;
        }
        const D2D1_RECT_F detailsRc = PaneDetailsRect(paneRc, 1.0f, paneVm.size_control);
        if ((vm.pane_slots.size() > 1 || vm.layout_controls.zoom_index >= 0 || (focused && paneVm.header_controls_opacity > 0.05f))) {
            // The size slider can open over the title, so it goes first.
            const D2D1_RECT_F sizeRc[] = {PaneSizeSliderRect(paneVm, paneRc), PaneSizeButtonRect(paneVm, paneRc)};
            const HitTestResult::Region sizeHits[] = {HitTestResult::PaneSizeSlider, HitTestResult::PaneSizeButton};
            for (int i = 0; i < 2; ++i) if (sizeRc[i].right > sizeRc[i].left && ContainsPt(sizeRc[i], x, y)) {
                out.region = sizeHits[i]; out.index = paneIndex; return out;
            }
        }
        const bool split_hdr = !embedded_ && (vm.pane_slots.size() > 1 || vm.layout_controls.pane_names.size() > 1);
        const float hdr_title_right = PaneHeaderTitleRight(paneVm, paneRc);
        if (compositor_) {
            const D2D1_RECT_F badge_rc = split_hdr
                ? LayoutSplitPaneHeader(paneVm, paneRc, hdr_title_right, pane_header_height_, focused, scale_, compositor_).stamp_rect
                : ChangeTitleRect(paneRc, hdr_title_right, pane_header_height_, paneVm.title_change_badge, scale_, compositor_, paneVm.header_text);
            if (ContainsPt(badge_rc, x, y)) {
                out.region = HitTestResult::ChangeBadge; out.index = -1; return out;
            }
        }
        if ((vm.pane_slots.size() > 1 || vm.layout_controls.zoom_index >= 0 || (focused && paneVm.header_controls_opacity > 0.05f))) {
            const D2D1_RECT_F buttons[] = {detailsRc, PaneMediumIconsRect(paneRc, 1.0f, paneVm.size_control),
                                           PaneWallRect(paneVm, paneRc), PaneViewButtonRect(paneRc)};
            const HitTestResult::Region actions[] = {HitTestResult::PaneDetails, HitTestResult::PaneMediumIcons,
                                                     HitTestResult::PaneWall, HitTestResult::PaneViewButton};
            for (int i=0;i<4;++i) if ((i==3 || paneRc.right-paneRc.left>=280*scale_) && buttons[i].right > buttons[i].left && ContainsPt(buttons[i],x,y)) {
                out.region=actions[i]; out.index=paneIndex; return out;
            }
        }
        if (focused && paneVm.wall_hint_since) {  // the photo wall suggestion floats over the list
            const WallHintRects hint = PaneWallHintRects(paneVm, paneRect);
            if (!paneVm.wall_hint_until && hint.alpha > 0.5f && ContainsPt(hint.card, x, y)) {
                out.region = HitTestResult::PaneWallHint;
                out.index = ContainsPt(hint.button, x, y) ? 1 : ContainsPt(hint.close, x, y) ? 2 :
                            ContainsPt(hint.automatic, x, y) ? 3 : 0;
                return out;
            }
        }
        if (y >= paneRect.top + pane_header_height_ + EmbeddedPickerRecentHeight() && paneVm.column_strip.Active()) {
            if (HitTestColumnStrip(paneVm, paneRect, x, y, out)) return out;
            paneRc = PaneBodyBounds(paneVm, paneRect);
            if (x >= paneRc.right) {
                // Empty room right of the last column.
                out.region = HitTestResult::ColumnStripBlank;
                out.sub_index = -1;
                out.index = -1;
                return out;
            }
        }
        const float banner = PaneBannerHeight(paneVm, paneRc.right - paneRc.left, scale_, compositor_);
        if (banner > 0 && !paneVm.is_changes &&
            y >= paneRc.top + pane_header_height_ + EmbeddedPickerRecentHeight() && y < paneRc.top + pane_header_height_ + EmbeddedPickerRecentHeight() + banner - 4 * scale_) {
            const D2D1_RECT_F bar = D2D1::RectF(paneRc.left + 8 * scale_, paneRc.top + pane_header_height_ + EmbeddedPickerRecentHeight(),
                paneRc.right - 8 * scale_, paneRc.top + pane_header_height_ + EmbeddedPickerRecentHeight() + banner - 4 * scale_);
            PaneBannerParts parts;
            BuildPaneBanner(paneVm, bar, paneIndex, parts);
            const glass::InfoBarLayout lay = painter_.LayoutInfoBar(parts.bar);
            for (int i = 0; i < 2; ++i) {
                if (parts.regions[i] == HitTestResult::None || !ContainsPt(lay.actions[i], x, y)) continue;
                out.region = parts.regions[i];
                out.index = parts.indices[i];
                return out;
            }
            if (parts.bar.show_close && ContainsPt(lay.close, x, y)) {
                out.region = HitTestResult::PaneBannerButton;
                out.index = static_cast<int>(PaneBannerAction::Dismiss);
                return out;
            }
        }
        const float extra = PaneExtraTop(paneVm, scale_, paneRc.right - paneRc.left, compositor_) + EmbeddedPickerRecentHeight();
        // PaneListRect adds the picker band itself; extra counts it for the manual offsets below.
        const float listExtra = extra - EmbeddedPickerRecentHeight();
        const float recentTop = paneRc.top + pane_header_height_ + EmbeddedPickerRecentHeight() + banner;
        const float filterExtra = (paneVm.is_recent ? kRecentControlsDip * scale_ : 0.0f) +
                                  (paneVm.is_query_search ? kSearchFiltersDip * scale_ : 0.0f);
        const float changesTop = recentTop + filterExtra;
        if (paneVm.is_changes && y >= changesTop && y < changesTop + 36 * scale_) {
            const float cw = std::max(1.0f, (paneRc.right - paneRc.left - 16 * scale_) / 3);
            const int chip = static_cast<int>((x - paneRc.left - 8 * scale_) / cw);
            if (chip >= 0 && chip < 3 && (chip < 2 || paneVm.change_has_more)) {
                out.region = chip == 0 ? HitTestResult::ChangeTimeFilter : chip == 1 ? HitTestResult::ChangeTypeFilter : HitTestResult::ChangeMore;
                out.index = chip; return out;
            }
        }
        if (paneVm.is_tag_query && y >= changesTop &&
            y < changesTop + TagQueryBarHeight(paneVm, scale_)) {
            const TagQueryBarLayout bar = LayoutTagQueryBar(compositor_, paneVm, paneRc, changesTop, scale_);
            for (size_t i = 0; i < bar.chips.size(); ++i) {
                const D2D1_RECT_F& x_rc = bar.removes[i];
                if (x_rc.right > x_rc.left && ContainsPt(x_rc, x, y)) {
                    out.region = HitTestResult::TagQueryChipRemove;
                    out.index = static_cast<int>(i);
                    out.control_bounds = bar.chips[i];
                    return out;
                }
                if (bar.chips[i].right > bar.chips[i].left && ContainsPt(bar.chips[i], x, y)) {
                    out.region = HitTestResult::TagQueryChip;
                    out.index = static_cast<int>(i);
                    out.control_bounds = bar.chips[i];
                    return out;
                }
            }
            for (size_t i = 0; i < bar.refine.size(); ++i) {
                if (bar.refine[i].right > bar.refine[i].left && ContainsPt(bar.refine[i], x, y)) {
                    out.region = HitTestResult::TagQueryRefine;
                    out.index = static_cast<int>(i);
                    out.control_bounds = bar.refine[i];
                    return out;
                }
            }
        }
        const float columnTop = changesTop + (paneVm.is_changes ? 36 * scale_ : 0) +
                                TagQueryBarHeight(paneVm, scale_) + DupFunnelHeight(paneVm, scale_) +
                                DriveOverviewHeight(paneVm, scale_);
        float listTop = paneRc.top + pane_header_height_ + extra +
                        (ShowsColumnHeader(paneVm.view_mode) ? column_header_height_ : 0.0f);
        const float parentTop = ShowsColumnHeader(paneVm.view_mode) ? columnTop : paneRc.top + 5.0f * scale_;
        if (!paneVm.drag_parent_path.empty() && y >= parentTop && y < parentTop + 30.0f * scale_) {
            out.region = HitTestResult::DropParent;
            out.path = paneVm.drag_parent_path;
            out.pane_index = paneIndex;
            return out;
        }
        if (y >= paneRc.top && y < paneRc.top + pane_header_height_) {
            out.region = HitTestResult::PaneHeader;
            // index 0: the empty strip right of the title (and its change
            // badge), which counts as list blank space for blank double clicks.
            float titleEnd = paneRect.left + 8.0f * scale_;
            if (split_hdr) {
                titleEnd = LayoutSplitPaneHeader(paneVm, paneRect, hdr_title_right, pane_header_height_, focused, scale_, compositor_).title_end;
            } else {
                const float textLeft = paneRect.left + 8.0f * scale_;
                const float textRight = std::max(textLeft, detailsRc.left - 8.0f * scale_);
                titleEnd = textLeft;
                if (compositor_ && !paneVm.header_text.empty()) {
                    titleEnd += std::min(textRight - textLeft, MeasureLayoutText(compositor_,
                        compositor_->DwriteFactory(), compositor_->HeaderFormat(), paneVm.header_text));
                    const D2D1_RECT_F badge = ChangeTitleRect(paneRect, textRight, pane_header_height_,
                        paneVm.title_change_badge, scale_, compositor_, paneVm.header_text);
                    if (badge.right > badge.left) titleEnd = std::max(titleEnd, badge.right);
                }
            }
            if (x >= titleEnd + 6.0f * scale_) out.index = 0;
            return out;
        }
        if (paneVm.is_recent && y >= recentTop && y < columnTop) {
            for (int i = 0; i < 3; ++i) {
                if (ContainsPt(RecentFilterRect(
                        paneRc, pane_header_height_ + EmbeddedPickerRecentHeight() + banner, scale_, i), x, y)) {
                    out.region = HitTestResult::RecentFilter;
                    out.index = i;
                    return out;
                }
            }
            if (ContainsPt(RecentClearRect(
                    paneRc, pane_header_height_ + EmbeddedPickerRecentHeight() + banner, scale_), x, y)) {
                out.region = HitTestResult::RecentClear;
                out.index = paneIndex;
                return out;
            }
            out.region = HitTestResult::Pane;
            return out;
        }
        if (paneVm.is_query_search && y >= recentTop && y < recentTop + kSearchFiltersDip * scale_) {
            std::wstring labels[5];
            FillSearchFilterChipLabels(paneVm.search_query, labels);
            float widths[5]{};
            SearchFilterChipWidthsPx(painter_, scale_, labels, widths);
            for (int i = 0; i < 5; ++i) {
                if (ContainsPt(SearchFilterRect(
                        paneRc, pane_header_height_ + EmbeddedPickerRecentHeight() + banner, scale_, i, widths), x, y)) {
                    out.region = HitTestResult::SearchFilter;
                    out.index = i;
                    out.control_bounds = SearchFilterRect(
                        paneRc, pane_header_height_ + EmbeddedPickerRecentHeight() + banner, scale_, i, widths);
                    return out;
                }
            }
            out.region = HitTestResult::Pane;
            return out;
        }
        if (ShowsColumnHeader(paneVm.view_mode) && y >= columnTop && y < listTop) {
            // Column view: a caption, no sorting or column dividers.
            if (paneVm.curated_order || paneVm.column_strip.Active()) {
                out.region = HitTestResult::Pane;
                return out;
            }
            const DetailsColumnLayout columns = DetailsColumns(paneRc, paneVm);
            if (CheckGutterDip(paneVm) > 0.0f && paneVm.EntryCount() > 0 && paneVm.checkable_count != 0) {
                if (x >= columns.left && x < columns.left + CheckGutterDip(paneVm) * scale_ &&
                    (columns.count < 2 || x < columns.DividerX(0) - 4.0f * scale_)) {
                    out.region = HitTestResult::HeaderCheck;
                    out.index = paneIndex;
                    out.pane_index = paneIndex;
                    return out;
                }
            }
            // This PC columns have fixed widths:
            // a drag would write the global column widths.
            for (int divider = 0; divider < columns.count - 1 && !paneVm.this_pc_columns;
                 ++divider) {
                if (std::abs(x - columns.DividerX(divider)) <= 4.0f * scale_) {
                    out.region = HitTestResult::ColumnDivider;
                    out.index = divider;
                    return out;
                }
            }
            out.region = HitTestResult::ColumnHeader;
            int col = 0;
            while (col < columns.count - 1 && x >= columns.DividerX(col)) ++col;
            // index: the display column; sub_index: its ColumnKind (header drag).
            out.index = col;
            out.sub_index = static_cast<int>(columns.kinds[static_cast<size_t>(col)]);
            switch (columns.kinds[static_cast<size_t>(col)]) {
            case ColumnKind::Name: out.column = SortColumn::Name; break;
            case ColumnKind::Path:
                if (paneVm.content_results) out.column = SortColumn::Path;
                else out.region = HitTestResult::Pane;
                break;
            case ColumnKind::Date: out.column = SortColumn::Mtime; break;
            case ColumnKind::Type: out.column = SortColumn::Type; break;
            case ColumnKind::Size: out.column = SortColumn::Size; break;
            case ColumnKind::Created: out.column = SortColumn::Created; break;
            case ColumnKind::Accessed: out.column = SortColumn::Accessed; break;
            case ColumnKind::Status:   // display-only, but it can be dragged
                if (!columns.reorderable) out.region = HitTestResult::Pane;
                break;
            case ColumnKind::Total: out.region = HitTestResult::Pane; break;  // This PC: display-only
            // Extension columns: sortable and header menu opens on them.
            case ColumnKind::Extension0: case ColumnKind::Extension1:
            case ColumnKind::Extension2: case ColumnKind::Extension3:
                out.column = ExtensionSortColumn(ExtensionColumnIndex(columns.kinds[static_cast<size_t>(col)]));
                break;
            default: out.column = MediaSortColumn(columns.kinds[static_cast<size_t>(col)]); break;
            }
            return out;
        }
        if (y >= listTop && y < paneRc.bottom) {
            if (paneVm.search_retaining_results) {
                out.region = HitTestResult::Pane;
                return out;
            }
            if (!paneVm.loading && paneVm.EntryCount() == 0 && !paneVm.filter_text.empty() &&
                !paneVm.is_changes) {
                const int first = paneVm.is_file_system && !EmbeddedPickerLayout() ? 0 : 1;
                const SearchEmptyLayout emptyLayout = MakeSearchEmptyLayout(
                    D2D1::RectF(paneRc.left, listTop, paneRc.right, paneRc.bottom), scale_, 2 - first);
                for (int i = 0; i < 2 - first; ++i) {
                    const D2D1_RECT_F& rc = emptyLayout.buttons[i];
                    if (rc.right - rc.left < 40.0f * scale_) break;
                    if (ContainsPt(rc, x, y)) {
                        out.region = HitTestResult::FilterEmptyAction;
                        out.index = first + i;
                        return out;
                    }
                }
            }
            if (!paneVm.loading && paneVm.EntryCount() == 0 && paneVm.filter_text.empty() &&
                paneVm.is_query_search && !paneVm.is_changes) {
                app::SearchEmptyAction actions[3];
                const int count = app::SearchEmptyActions(paneVm.search_query, actions);
                const SearchEmptyLayout emptyLayout = MakeSearchEmptyLayout(
                    D2D1::RectF(paneRc.left, listTop, paneRc.right, paneRc.bottom), scale_, count);
                for (int i = 0; i < count; ++i) {
                    const D2D1_RECT_F& rc = emptyLayout.buttons[i];
                    if (rc.right - rc.left < 40.0f * scale_) break;
                    if (ContainsPt(rc, x, y)) {
                        out.region = HitTestResult::SearchEmptyAction;
                        out.index = i;
                        out.path = app::ApplySearchEmptyAction(paneVm.search_query, actions[i]);
                        return out;
                    }
                }
            }
            if (!paneVm.loading && paneVm.EntryCount() == 0 &&
                paneVm.filter_text.empty() && paneVm.is_file_system && paneVm.can_create) {
                const PaneEmptyLayout emptyLayout = MakePaneEmptyLayout(
                    D2D1::RectF(paneRc.left, listTop, paneRc.right, paneRc.bottom),
                    scale_, true);
                if (!paneVm.is_changes && emptyLayout.show_action && ContainsPt(emptyLayout.action, x, y)) {
                    out.region = HitTestResult::PaneEmptyNewFolder;
                    out.index = paneIndex;
                    return out;
                }
            }
            if (paneVm.view_mode == ViewMode::List &&
                y >= paneRc.bottom - 12.0f * scale_ &&
                MaxScrollXForPane(paneVm, paneRect) > 0.0f) {
                out.region = HitTestResult::Scrollbar;
                out.sub_index = 1;
                return out;
            }
            if (x >= paneRc.right - 14.0f * scale_) {
                out.region = HitTestResult::Scrollbar;
                return out;
            }
            if (const ListGroups* groups = paneVm.Groups()) {
                const D2D1_RECT_F list = PaneListRect(paneRc, listExtra, paneVm.view_mode);
                const ViewLayout grouped(paneVm.view_mode, list, paneVm.EntryCount(),
                                         paneVm.scroll_x, paneVm.scroll_y, scale_,
                                         ListRowHeightDip(paneVm, list), groups);
                D2D1_RECT_F header{};
                int g = grouped.StickyHeader(&header);
                if (g < 0 || !ContainsPt(header, x, y)) {
                    g = grouped.HeaderHitTest(x, y);
                    header = g >= 0 ? grouped.HeaderRect(g) : D2D1_RECT_F{};
                }
                if (g >= 0) {
                    const D2D1_RECT_F content = DetailsContentRect(header, scale_);
                    out.region = paneVm.group_select && GroupSelectVisible(content, scale_) &&
                                 ContainsPt(GroupSelectRect(content, scale_), x, y)
                        ? HitTestResult::GroupSelect : HitTestResult::GroupHeader;
                    out.index = g;
                    out.pane_index = paneIndex;
                    return out;
                }
            }
            // 滚动时固定上级: the pinned folders cover the rows under them.
            if (paneVm.tree && paneVm.view_mode == ViewMode::Details) {
                const StickyTree sticky = StickyTreeRows(paneVm, PaneListRect(paneRc, listExtra, paneVm.view_mode));
                for (const TreePin& pin : sticky.pins) {
                    const float top = sticky.top + pin.y;
                    if (y >= top && y < top + sticky.row_h) {
                        out.region = HitTestResult::TreeSticky;
                        out.index = pin.row;
                        out.pane_index = paneIndex;
                        return out;
                    }
                }
            }
            int idx = ItemFromPointInPane(paneVm, paneRect, x, y);
            if(idx>=0 && paneVm.content_results && !paneVm.content_results->Ready(static_cast<size_t>(idx))) {
                paneVm.content_results->Prefetch(static_cast<size_t>(idx));
                out.region=HitTestResult::Pane; return out;
            }
            if (idx >= 0) {
                bool onName = false;
                if (idx != paneVm.rename_index) {
                    int viewRow = paneVm.ViewIndex(idx);
                    // Details tree placeholders (loading, empty, more...) carry
                    // no row actions; their own buttons are TreeMoreActionAt.
                    const DetailsTreeRow* treeRow = paneVm.tree ? paneVm.tree->At(viewRow) : nullptr;
                    if (treeRow && treeRow->kind != TreeRowKind::Entry) viewRow = -1;
                    if (viewRow >= 0 && compositor_ && compositor_->DwriteFactory()) {
                        const D2D1_RECT_F list = PaneListRect(paneRc, listExtra, paneVm.view_mode);
                        const DetailsColumnLayout columns = DetailsColumns(list, paneVm);
                        ViewLayout layout(paneVm.view_mode, list, paneVm.EntryCount(),
                                          paneVm.scroll_x, paneVm.scroll_y, scale_,
                                          ListRowHeightDip(paneVm, list), paneVm.Groups());
                        D2D1_RECT_F nameRc = layout.NameRect(viewRow);
                        if (const float lead = DetailsLeadDip(paneVm, viewRow); lead > 0.0f)
                            nameRc.left = std::min(nameRc.right, nameRc.left + std::round(lead * scale_));
                        const D2D1_RECT_F cell = layout.ItemRect(viewRow);
                        const int checkedOrSelected = paneVm.checked_count >= 0 ? paneVm.checked_count : paneVm.selected_count;
                        const bool checkVisible = paneVm.view_mode == ViewMode::Details ||
                            paneVm.hover_index == idx || paneVm.IsRowSelected(idx) || checkedOrSelected >= 2;
                        const D2D1_RECT_F box = (checkVisible && paneVm.RowCheckable(idx))
                            ? ItemCheckRect(paneVm, cell, layout.IconRect(viewRow).left) : D2D1_RECT_F{};
                        const bool detail_check = paneVm.view_mode == ViewMode::Details;
                        const float box_base = layout.IconRect(viewRow).left;
                        const float gutter_end = box_base + CheckGutterDip(paneVm) * scale_ -
                            (treeRow && treeRow->expandable && treeRow->depth == 0 ? 3.0f * scale_ : 0.0f);
                        const bool in_check = detail_check
                            ? x >= box_base && x < gutter_end &&
                              y >= cell.top && y < cell.bottom
                            : x >= box.left - 3.0f * scale_ && x < box.right + 3.0f * scale_ &&
                              y >= box.top - 3.0f * scale_ && y < box.bottom + 3.0f * scale_;
                        if (box.right > box.left && in_check) {
                            out.region = HitTestResult::RowCheck;
                            out.index = idx;
                            out.pane_index = paneIndex;
                            return out;
                        }
                        const ListEntryView& entry = MakeVisibleEntry(paneVm, static_cast<size_t>(idx));
                        // Width of the alias, semibold label, and other painted
                        // adornments can differ from the hit-test text model.
                        // The star always belongs to the row and rect last drawn.
                        if (paneVm.view_mode == ViewMode::Details && !paneVm.column_strip.Active() &&
                            row_star_hits_.Contains({paneVm.view_generation, idx,
                                static_cast<int>(paneVm.view_mode), entry.path, entry.name,
                                entry.modified_value, entry.size_value, cell}, x, y)) {
                            out.region = HitTestResult::RowStar;
                            out.index = idx;
                            out.pane_index = paneIndex;
                            out.path = entry.path;
                            return out;
                        }
                        const auto folder_size_rect = paneVm.view_mode == ViewMode::Details
                            ? D2D1::RectF(columns.Left(ColumnKind::Size), cell.top,
                                columns.Left(ColumnKind::Size) + columns.Width(ColumnKind::Size), cell.bottom)
                            : layout.FolderSizeRect(viewRow);
                        const ItemArtworkKey size_key{paneVm.view_generation, idx, static_cast<int>(paneVm.view_mode),
                            entry.path, entry.name, entry.modified_value, entry.size_value, cell};
                        const bool on_size = paneVm.view_mode != ViewMode::Details && folder_size_hits_.Known(size_key)
                            ? folder_size_hits_.Contains(size_key, x, y) : ContainsPt(folder_size_rect, x, y);
                        if (ShowsFolderSize(paneVm.view_mode) && paneVm.folder_size_actions.contains(idx) && on_size) {
                            out.region = HitTestResult::RowFolderSize; out.index = idx; return out;
                        }
                        const std::vector<int>* tagIndices = paneVm.tag_catalog
                            ? paneVm.tag_catalog->TagIndicesForPath(entry.path) : nullptr;
                        size_t tagCount = tagIndices ? tagIndices->size() : 0;
                        if (!tagIndices && paneVm.tag_dots) {
                            const auto found = paneVm.tag_dots->find(idx);
                            if (found != paneVm.tag_dots->end()) tagCount = found->second.size();
                        }
                        const bool rowHot = paneVm.hover_index == idx ||
                            (paneVm.selected_index == idx && paneVm.selected_count == 1);
                        // Column view rows carry no row actions (see DrawPaneList).
                        const bool showActions = paneVm.view_mode == ViewMode::Details && idx != paneVm.rename_index &&
                            !paneVm.column_strip.Active() && (rowHot || entry.starred);
                        const auto changeIt = paneVm.change_badges.find(idx);
                        const ChangeBadge* change = changeIt != paneVm.change_badges.end() && HasChangeBadge(changeIt->second) ? &changeIt->second : nullptr;
                        const bool grid = paneVm.view_mode == ViewMode::ExtraLargeIcons || paneVm.view_mode == ViewMode::LargeIcons || paneVm.view_mode == ViewMode::MediumIcons;
                        if (change && grid) {
                            const float bw = std::min(ChangeBadgeWidth(*change, scale_, compositor_), cell.right - cell.left - 12 * scale_);
                            const float bx = (cell.left + cell.right - bw) * 0.5f;
                            if (ContainsPt(D2D1::RectF(bx, cell.top + 2 * scale_, bx + bw, cell.top + 20 * scale_), x, y)) {
                                out.region = HitTestResult::ChangeBadge; out.index = idx; return out;
                            }
                        }
                        const bool staged_pill = paneVm.view_mode == ViewMode::Details && !change && entry.badge.empty() &&
                            paneVm.staged && !paneVm.staged->empty() &&
                            paneVm.staged->contains(StagedPathHash(entry.path));
                        const GitMark gitMark = paneVm.GitMarkAt(idx);
                        const std::wstring gitBadgeText = gitMark == GitMark::None
                            ? std::wstring()
                            : (entry.is_dir ? GitDirBadgeText(gitMark, paneVm.GitDirCountAt(idx), paneVm.git_plain_terms)
                                            : GitMarkLabel(gitMark, paneVm.git_plain_terms));
                        const float badgeW = change && !grid ? ChangeBadgeWidth(*change, scale_, compositor_) : !entry.badge.empty()
                            ? std::min(108.0f * scale_, painter_.MeasureTagWidth(entry.badge))
                            : staged_pill ? std::min(108.0f * scale_, painter_.MeasureTagWidth(
                                pulse::l10n::Get(pulse::l10n::StringId::TrayStagedBadge)))
                            : paneVm.view_mode == ViewMode::Details && !gitBadgeText.empty() && !GitColumn(paneVm)
                            ? std::min(120.0f * scale_, painter_.MeasureTagWidth(gitBadgeText))
                            : 0.0f;
                        const bool rowSnippet = !entry.snippet.empty();
                        const DetailsNameLine nameLine =
                            MakeDetailsNameLine(nameRc, cell, scale_, rowSnippet);
                        const NameTrail trail = LayoutNameTrail(
                            nameRc.left, nameLine.y, nameLine.h,
                            paneVm.view_mode == ViewMode::Details
                                ? (paneVm.column_strip.Active() ? columns.right - 18.0f * scale_
                                                                : columns.DividerX(0) - margin_)
                                : nameRc.right, cell.top, cell.bottom, scale_,
                            entry.name, static_cast<int>(std::min<size_t>(3, tagCount)), badgeW,
                            showActions, showActions && paneVm.hover_index == idx && entry.is_dir,
                            showActions && rowHot,
                            compositor_, compositor_->DwriteFactory(), compositor_->FileNameFormat(), change != nullptr,
                            paneVm.view_mode == ViewMode::Details ? (entry.is_dir ? 3 : 2) : 0,
                            NameMatchRanges(entry.name, NameHighlightTerms(paneVm.filter_text,
                                paneVm.is_search ? paneVm.search_query : L"")),
                            row_actions_);
                        // 放到文件名上: the icon, or the name as drawn (icon grids:
                        // the whole name block under the icon), a little slop around.
                        {
                            const float slop = 4.0f * scale_;
                            const auto inside = [&](const D2D1_RECT_F& r) {
                                return r.right > r.left && x >= r.left - slop && x < r.right + slop &&
                                       y >= r.top - slop && y < r.bottom + slop;
                            };
                            const bool icon_grid = paneVm.view_mode == ViewMode::ExtraLargeIcons ||
                                paneVm.view_mode == ViewMode::LargeIcons || paneVm.view_mode == ViewMode::MediumIcons;
                            onName = inside(layout.ThumbnailRect(viewRow)) ||
                                (icon_grid ? inside(nameRc)
                                      : trail.name_w > 0.0f && x >= trail.name_x - slop &&
                                        x < trail.name_x + trail.name_w + slop && y >= cell.top && y < cell.bottom);
                        }
                        // A tag dot: the front one wins where they overlap (dot 0
                        // is drawn last), so the first dot whose right edge is
                        // past the pointer.
                        if (tagIndices && trail.tag_n > 0 && trail.tag_r > 0.0f &&
                            std::abs(y - trail.tag_cy) <= trail.tag_r + 3.0f * scale_ &&
                            x >= trail.tag_x0 - 2.0f * scale_ &&
                            x <= trail.tag_x0 + trail.tag_r * 2.0f +
                                     static_cast<float>(trail.tag_n - 1) * trail.tag_step + 2.0f * scale_) {
                            int dot = 0;
                            if (trail.tag_step > 0.0f)
                                dot = static_cast<int>(std::ceil((x - trail.tag_x0 - trail.tag_r * 2.0f) / trail.tag_step));
                            dot = std::clamp(dot, 0, (std::min)(trail.tag_n, static_cast<int>(tagIndices->size())) - 1);
                            out.region = HitTestResult::RowTagDot;
                            out.index = idx;
                            out.pane_index = paneIndex;
                            out.sub_index = (*tagIndices)[static_cast<size_t>(dot)];
                            return out;
                        }
                        if (change && !grid && ContainsPt(trail.badge, x, y)) {
                            out.region = HitTestResult::ChangeBadge; out.index = idx; return out;
                        }
                        if (staged_pill && ContainsPt(trail.badge, x, y)) {
                            out.region = HitTestResult::StagedBadge;
                            out.index = idx;
                            out.pane_index = paneIndex;
                            out.path = entry.path;
                            return out;
                        }
                        if (ContainsPt(trail.new_tab, x, y)) {
                            out.region = HitTestResult::RowNewTab;
                            out.index = idx;
                            return out;
                        }
                        if (ContainsPt(trail.more, x, y)) {
                            out.region = HitTestResult::RowMore;
                            out.index = idx;
                            return out;
                        }
                    }
                }
                out.region = HitTestResult::Row;
                out.index = idx;
                out.on_name = onName;
            } else {
                out.region = HitTestResult::Pane;
            }
            return out;
        }
        out.region = HitTestResult::Pane;
        return out;
    };

    if (!vm.pane_slots.empty()) {
        for (int i = 0; i < static_cast<int>(vm.pane_slots.size()); ++i) {
            const auto& slot = vm.pane_slots[static_cast<size_t>(i)];
            if (x >= slot.rect.left && x < slot.rect.right &&
                y >= slot.rect.top && y < slot.rect.bottom) {
                return hitPaneBounds(slot.pane, slot.rect, i, slot.focused);
            }
        }
        return r;
    }
    return hitPaneBounds(vm.pane, content, 0, true);
}

} // namespace pulse::ui
