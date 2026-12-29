#include "operation_smoothing.h"
#include "local_menu_glass_link.h"
#include "file_operation_progress_state.h"
#include "../common/windows_compat.h"
#include "file_operation_dialog.h"
#include "../app/frame_pump.h"
#include "glass_display_rate.h"
#include "../ops/operation_presentation.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "../common/runtime_log.h"
#include "typography.h"
#include "window_helpers.h"
#include "dialog_dpi_placement.h"
#include "ui_motion.h"
#include "store_icons.h"

#include <windowsx.h>
#include <commctrl.h>
#include <commoncontrols.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <imm.h>
#include <wincodec.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "windowscodecs.lib")


namespace {
// After a dialog is centred on its owner: when that move crossed onto a screen
// of another scale and no WM_DPICHANGED reached the (still hidden) window, feed
// it one so its scale matches the monitor, then centre it at the new size.
void SettleWindowDpi(HWND hwnd, HWND owner, float scale, UINT dpi) {
    if (!hwnd || !pulse::ui::placement::NeedsDpiSync(scale, dpi)) return;
    RECT placed{};
    GetWindowRect(hwnd, &placed);
    SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(dpi, dpi), reinterpret_cast<LPARAM>(&placed));
    GetWindowRect(hwnd, &placed);
    pulse::ui::CenterOwnedWindow(hwnd, owner, placed.right - placed.left, placed.bottom - placed.top);
}

// The flight captures the card's client surface, not the DWM frame/shadow.
RECT ClientScreenRect(HWND hwnd) {
    RECT client{};
    if (!hwnd || !GetClientRect(hwnd, &client)) return RECT{};
    POINT origin{0, 0};
    ClientToScreen(hwnd, &origin);
    return RECT{origin.x, origin.y, origin.x + client.right, origin.y + client.bottom};
}
} // namespace

namespace pulse::ui {
// Shared with the native-task render probe: external terminal states must not
// inherit the built-in transfer assumption that Completed always means 100%.
float OperationDisplayPercent(const ops::OpStatus& status) {
    if (status.phase == ops::OpPhase::Completed &&
        (!status.external || status.external_outcome == ops::ExternalOutcome::Completed)) return 100.0f;
    return status.percent;
}
std::wstring ExternalOperationDisplayTitle(const ops::OpStatus& status) {
    if (status.active) return status.summary.empty() ? status.external_title : status.summary;
    const auto label = status.external_outcome == ops::ExternalOutcome::Cancelled ? l10n::StringId::Canceled
        : status.external_outcome == ops::ExternalOutcome::Partial ? l10n::StringId::OpPartialBadge
        : status.external_outcome == ops::ExternalOutcome::Completed ? l10n::StringId::OpCompleted
        : l10n::StringId::OpFailed;
    return status.external_title + L" \u00b7 " + l10n::Get(label);
}
namespace {

// Footer bands: faint shading over Mica or solid, a see-through sheet over
// acrylic (对话框亚克力 ④).
D2D1_COLOR_F OpFooter(HWND hwnd, bool backdrop, bool dark) {
    if (backdrop && IsAcrylicBackdrop(hwnd)) return GlassSheet(dark);
    return dark ? HexColor(0x000000, 0.2f) : HexColor(0x000000, 0.045f);
}

constexpr wchar_t kTransferClass[] = L"PulseFileOperationWindow";
constexpr wchar_t kConflictClass[] = L"PulseFileConflictWindow";
constexpr wchar_t kDeleteClass[] = L"PulsePermanentDeleteWindow";
constexpr wchar_t kLockedClass[] = L"PulseLockedItemWindow";
constexpr UINT_PTR kRenderTimer = 1;
constexpr UINT_PTR kZoomTimer = 7;
constexpr UINT kProgressPaint = WM_APP + 0x264;
constexpr UINT kProgressFrameMessage = WM_APP + 0x4F;
// Progress window (DIPs). The footer
// stays anchored to the bottom edge; everything above it is laid out from the
// top: title 8, route 34, percent 58, graph 110–174, rows 182–218.
constexpr float kDlgW = 440.0f;
constexpr float kTitleH = kDialogTitleBarHeight;    // drag strip
constexpr float kCaptionH = kDialogTitleBarHeight;  // minimize / close buttons fill it
constexpr float kPadX = 16.0f;
constexpr float kFooterH = 56.0f;
constexpr float kContentH = 230.0f;   // above the footer, collapsed
constexpr float kCollapsedH = kContentH + kFooterH;
constexpr float kDetailsBlockH = 98.0f;
constexpr float kDetailedH = kCollapsedH + kDetailsBlockH;
// Permission view (HTML 1j): no numbers, graph or rows, only the title, the
// route and the shield's message (at most three lines from 62), so the card
// shrinks to that while Windows asks and grows back afterwards.
constexpr float kAuthorizationH = 140.0f + kFooterH;
// Partial failure: the failed items are listed in place of the percent,
// graph and rows; the window grows or shrinks to fit the list.
constexpr float kFailListTop = 90.0f;
constexpr float kFailRowH = 52.0f;
constexpr size_t kFailMaxRows = 4;
constexpr float kFailMoreH = 22.0f;
constexpr int kHitItemSkip = 9;
constexpr int kHitKeepOpen = 10;
constexpr int kHitOpen = 8;
constexpr int kHitFailRow = 20;   // + visible row
constexpr int kHitTaskAction = 40; // + action index
constexpr int kHitBackground = 12;
constexpr int kHitCopyDetails = 13;
// Other-operations strip, above the footer: + row * 4 + part (0 the row,
// 1 pause/resume, 2 cancel).
constexpr int kHitTaskRow = 60;
constexpr float kTaskRowH = 44.0f;
constexpr float kTaskStripPadY = 6.0f;
constexpr size_t kTaskMaxRows = 4;  // the 3 others that can run beside the shown one, + 1 queued
constexpr float kTaskMoreH = 20.0f;
constexpr int kHitTaskMore = 58;         // the "+N" / "show less" line
constexpr size_t kTimeGraphPoints = ops::OpSpeedGraph::kMaxTimePoints;
constexpr float kPi = 3.14159265f;

// No graph for a plugin task without byte progress, or while a host operation writes its output.
bool CompactTaskProgress(const ops::OpStatus& status) {
    return status.external && (status.speed_basis == ops::OpSpeedBasis::None || status.external_linked != 0);
}
size_t TextLines(const std::wstring& text, size_t cap) {
    if (text.empty()) return 0;
    return (std::min)(cap, static_cast<size_t>(std::count(text.begin(), text.end(), L'\n')) + 1);
}
// A plugin task with named steps shows them under the route while it runs.
constexpr float kTaskStepsH = 28.0f;
bool ShowsTaskSteps(const ops::OpStatus& status) {
    return status.external && status.active && status.external_steps.size() >= 2;
}
// An ended plugin task that explained its failure: a callout replaces the numbers.
bool ShowsTaskCallout(const ops::OpStatus& status) {
    return status.external && !status.active && status.external_outcome != ops::ExternalOutcome::Completed &&
        status.external_outcome != ops::ExternalOutcome::Cancelled &&
        (!status.external_detail.empty() || !status.external_assurance.empty() || !status.external_actions.empty() ||
         !status.external_log.empty());
}

constexpr float kTaskLogLineH = 16.0f;
// Content height of the callout view: callout, assurance line, diagnostics block.
float TaskCalloutHeight(const ops::OpStatus& status) {
    float h = (status.source_label.empty() ? 40.0f : 58.0f) + 2.0f;
    h += 12.0f + 20.0f + 18.0f * static_cast<float>(TextLines(status.external_detail, 2)) + 10.0f;
    if (!status.external_assurance.empty()) h += 28.0f;
    if (!status.external_log.empty()) h += 10.0f + 16.0f + kTaskLogLineH * static_cast<float>(TextLines(status.external_log, 3));
    return h + 14.0f;
}
float TaskLayoutReduction(const ops::OpStatus& status) {
    if (ShowsTaskCallout(status)) return kContentH - TaskCalloutHeight(status);
    return (status.external && status.source_label.empty() ? 18.0f : 0.0f) +
        (CompactTaskProgress(status) ? 60.0f : 0.0f) - (ShowsTaskSteps(status) ? kTaskStepsH : 0.0f);
}
// A plugin task always shows its details while it runs (HTML 解压进度); it has no toggle.
bool ShowsTransferDetails(const ops::OpStatus& status, bool detailed) {
    return (detailed || status.external) && status.active && !CompactTaskProgress(status);
}
bool LooksLikeArchive(const std::wstring& label) {
    const auto dot = label.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = label.substr(dot + 1);
    for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
    for (const wchar_t* known : {L"7z", L"zip", L"rar", L"tar", L"gz", L"xz", L"bz2", L"tgz", L"txz", L"tbz2", L"zst",
                                 L"iso", L"cab", L"wim", L"lzma", L"zipx", L"001"})
        if (ext == known) return true;
    return false;
}
bool CopyText(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    bool ok = false;
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
        if (auto* data = static_cast<wchar_t*>(GlobalLock(memory))) {
            memcpy(data, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(memory);
            ok = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
        }
        if (!ok) GlobalFree(memory);
    }
    CloseClipboard();
    return ok;
}
// Buttons of an ended plugin task (retry, re-enter password, ...); never on a cancel.
bool ShowsTaskActions(const ops::OpStatus& status) {
    return status.external && !status.active && status.external_outcome != ops::ExternalOutcome::Cancelled &&
        !status.external_actions.empty();
}

using pulse::ui::ScaleDip;

struct TransferChrome {
    D2D1_RECT_F more{};
    D2D1_RECT_F item_skip{};
    D2D1_RECT_F keep_open{};
    D2D1_RECT_F minimize{};
    D2D1_RECT_F close{};
    D2D1_RECT_F details{};
    D2D1_RECT_F pause{};
    D2D1_RECT_F cancel{};
    D2D1_RECT_F retry{};
    D2D1_RECT_F skip{};
    D2D1_RECT_F open{};
    D2D1_RECT_F actions[3]{};
    D2D1_RECT_F background{};
    D2D1_RECT_F copy_details{};
};

struct TransferLabels {
    bool show_item_skip = false;
    bool show_keep_open = false;
    std::wstring keep_open;
    std::wstring details;
    std::wstring pause;
    const wchar_t* pause_glyph = L"\xF8AE";
    std::wstring cancel;
    std::wstring retry;
    std::wstring skip;
    bool show_details = true;
    bool show_retry = false;
    bool show_skip = false;
    bool actions_enabled = true;   // false while a retry is in flight
    std::wstring retry_reserve;    // widest retry label, keeps the layout fixed
    bool show_pause = true;
    // Partial failure: 打开目标文件夹, and the cancel slot becomes 重试失败项.
    bool show_open = false;
    std::wstring open;
    bool cancel_primary = false;
    bool cancel_retries = false;
    // An ended plugin task's own buttons, left to right; primary = accent.
    std::vector<std::wstring> actions;
    int primary_action = -1;
    bool show_background = false;   // 在后台继续 (plugin task running)
    bool show_copy_details = false; // 复制详情 (plugin task explained failure)
};

// A pause shows from the click on: the worker reports Paused only at its next
// check, which a buffered write held by the cache throttle can delay.
bool ShowsPaused(const ops::OpStatus& status) {
    if (status.phase == ops::OpPhase::Paused) return true;
    return status.active && status.pause_requested &&
           (status.phase == ops::OpPhase::Running || status.phase == ops::OpPhase::Scanning);
}

// Asked for, not yet confirmed by the worker: the chip reads 正在暂停….
bool PauseInFlight(const ops::OpStatus& status) {
    return status.phase != ops::OpPhase::Paused && ShowsPaused(status);
}

// The strip's waiting tasks need the person when a conflict waits for an answer.
int TaskStripRank(const ops::OpStatus& status) {
    if (status.phase == ops::OpPhase::WaitingForConflict ||
        status.authorization == ops::AuthorizationState::ActionRequired) return 0;
    return status.phase == ops::OpPhase::Queued ? 2 : 1;
}

// The strip's pause/resume state: running and paused, or held in the queue.
bool StripShowsPaused(const ops::OpStatus& status) {
    return ShowsPaused(status) || (status.phase == ops::OpPhase::Queued && status.pause_requested);
}

bool SupportsItemSkip(const ops::OpStatus& status) {
    // Nothing is being copied or deleted yet while the list is still being built.
    return status.active && status.authorization == ops::AuthorizationState::None &&
        status.phase != ops::OpPhase::Scanning && !TransferIsFinishingCopy(status) &&
        (status.type == ops::OpType::Copy || status.type == ops::OpType::Move ||
         status.type == ops::OpType::RealDelete || status.type == ops::OpType::RecycleDelete);
}

TransferLabels MakeTransferLabels(const ops::OpStatus& status, bool detailed,
                                  const TransferFailureView& partial = {}) {
    TransferLabels labels;
    labels.details = detailed ? l10n::Get(l10n::StringId::OpSummary)
                              : l10n::Get(l10n::StringId::OpDetails);
    const bool paused = ShowsPaused(status);
    labels.pause = paused ? l10n::Get(l10n::StringId::OpResume) : l10n::Get(l10n::StringId::OpPause);
    labels.pause_glyph = paused ? L"\xEDDA" : L"\xF8AE";  // solid, as the HTML (F5B0 is the toolbar split icon)
    const bool emptying = status.type == ops::OpType::EmptyRecycle;
    const bool authorization = status.authorization != ops::AuthorizationState::None;
    labels.show_details = !authorization && !partial.on && status.active;
    labels.show_retry = status.active && status.authorization == ops::AuthorizationState::ActionRequired
        && status.phase != ops::OpPhase::Cancelling;
    labels.show_skip = labels.show_retry && status.can_skip_authorization;
    labels.actions_enabled = !status.authorization_retrying;
    labels.retry = l10n::Get(l10n::StringId::OpRetryAuthorization);
    const std::wstring retrying = l10n::Get(l10n::StringId::Retrying).c_str();
    labels.retry_reserve = retrying.size() > labels.retry.size() ? retrying : labels.retry;
    if (!labels.actions_enabled) labels.retry = retrying;
    labels.skip = l10n::Get(l10n::StringId::OpSkipAuthorization);
    labels.show_pause = !authorization && !emptying && status.active && status.can_pause;
    labels.cancel = status.active && !emptying
        ? l10n::Get(l10n::StringId::Cancel) : l10n::Get(l10n::StringId::Close);
    labels.cancel_primary = !status.active && status.phase == ops::OpPhase::Completed;
    if (partial.on && !status.active) {
        labels.show_open = partial.can_open;
        labels.open = l10n::Get(l10n::StringId::OpOpenDestination);
        labels.cancel_retries = partial.can_retry;
        labels.cancel_primary = partial.can_retry;
        if (partial.can_retry) labels.cancel = l10n::Get(l10n::StringId::OpRetryFailedItems);
    } else if (!status.active && partial.can_open &&
               (status.type == ops::OpType::Copy || status.type == ops::OpType::Move) &&
               (status.phase == ops::OpPhase::Completed || status.phase == ops::OpPhase::Failed)) {
        labels.show_open = true;
        labels.open = l10n::Get(l10n::StringId::OpOpenDestination);
    }
    if (partial.can_retry_copy_remainder) {
        labels.show_retry = true;
        labels.retry = labels.retry_reserve = l10n::Get(l10n::StringId::OpRetryCopyRemainder);
    }
    if (partial.native_handoff) {
        labels.show_open = true;
        labels.open = l10n::Get(status.active ? l10n::StringId::SettingsSecExplorer
                                               : l10n::StringId::OpenDeniedFolderNative);
    }
    if (status.external) {
        labels.show_details = false; // always shown while it runs
        labels.show_background = status.active && status.phase != ops::OpPhase::Cancelling;
        labels.show_copy_details = ShowsTaskCallout(status);
        labels.show_pause = labels.show_retry = labels.show_skip = labels.show_open = false;
        labels.cancel_retries = false;
        labels.cancel = l10n::Get(status.active ? l10n::StringId::Cancel : l10n::StringId::Close);
        if (ShowsTaskActions(status)) {
            for (size_t i = 0; i < status.external_actions.size() && i < 3; ++i) {
                labels.actions.push_back(status.external_actions[i].text);
                if (status.external_actions[i].primary && labels.primary_action < 0) labels.primary_action = static_cast<int>(i);
            }
            labels.cancel_primary = false;
        }
    }
    return labels;
}

TransferChrome MakeTransferChrome(float scale, float width, float height,
                                  const fluent::Painter& painter, const TransferLabels& labels) {
    TransferChrome chrome;
    const float title = ScaleDip(scale, kCaptionH);
    const float caption = ScaleDip(scale, kCaptionButtonWidth);
    chrome.close = D2D1::RectF(width - caption, 0, width, title);
    chrome.minimize = D2D1::RectF(width - caption * 2.0f, 0, width - caption, title);
    const float footer_h = ScaleDip(scale, kFooterH);
    const float footer_top = height - footer_h;
    const float pad = ScaleDip(scale, kPadX);
    const float gap = ScaleDip(scale, 8.0f);
    const float btn_h = painter.MeasureButtonHeight();
    const float y0 = footer_top + (footer_h - btn_h) * 0.5f;
    const float y1 = y0 + btn_h;

    const float cancel_w = painter.MeasureButtonWidth(labels.cancel);
    chrome.cancel = D2D1::RectF(width - pad - cancel_w, y0, width - pad, y1);
    if (labels.show_pause) {
        const float pause_w = (std::max)(
            painter.MeasureButtonWidth(l10n::Get(l10n::StringId::OpPause), L"\xF8AE"),
            painter.MeasureButtonWidth(l10n::Get(l10n::StringId::OpResume), L"\xEDDA"));
        chrome.pause = D2D1::RectF(chrome.cancel.left - gap - pause_w, y0,
                                   chrome.cancel.left - gap, y1);
    }
    float next_right = chrome.cancel.left - gap;
    if (labels.show_open) {
        const float open_w = painter.MeasureButtonWidth(labels.open);
        chrome.open = D2D1::RectF(next_right - open_w, y0, next_right, y1);
        next_right = chrome.open.left - gap;
    }
    if (labels.show_keep_open) {
        const float keep_open_w = painter.MeasureButtonWidth(labels.keep_open);
        chrome.keep_open = D2D1::RectF(next_right - keep_open_w, y0, next_right, y1);
        next_right = chrome.keep_open.left - gap;
    }
    if (labels.show_retry) {
        const float retry_w = (std::max)(painter.MeasureButtonWidth(labels.retry),
                                         painter.MeasureButtonWidth(labels.retry_reserve));
        chrome.retry = D2D1::RectF(next_right - retry_w, y0, next_right, y1);
    }
    if (labels.show_background) {
        const float w = painter.MeasureButtonWidth(l10n::Get(l10n::StringId::OpContinueInBackground));
        chrome.background = D2D1::RectF(next_right - w, y0, next_right, y1);
        next_right = chrome.background.left - gap;
    }
    if (labels.show_copy_details)
        chrome.copy_details = D2D1::RectF(pad - ScaleDip(scale, 8.0f), y0,
            pad - ScaleDip(scale, 8.0f) + painter.MeasureButtonWidth(l10n::Get(l10n::StringId::OpCopyDetails)), y1);
    for (size_t i = labels.actions.size(); i-- > 0;) {
        const float w = painter.MeasureButtonWidth(labels.actions[i]);
        chrome.actions[i] = D2D1::RectF(next_right - w, y0, next_right, y1);
        next_right = chrome.actions[i].left - gap;
    }
    const float details_x = pad - ScaleDip(scale, 8.0f);
    // The permission view has no details: 跳过此项 takes that slot, a ghost
    // button like the other dialogs' way out.
    if (labels.show_skip)
        chrome.skip = D2D1::RectF(details_x, y0, details_x + painter.MeasureButtonWidth(labels.skip), y1);
    if (labels.show_details) chrome.details = painter.FitButtonBounds(D2D1::RectF(details_x, y0, details_x, y1),
                                             labels.details, L"\xE70D");
    if (labels.show_item_skip) {
        const float right = labels.show_pause ? chrome.pause.left - gap : chrome.cancel.left - gap;
        const float w = painter.MeasureButtonWidth(l10n::Get(l10n::StringId::OpSkipCurrentItem));
        chrome.item_skip = D2D1::RectF(right - w, y0, right, y1);
    }
    if (labels.show_details) chrome.more = D2D1::RectF(chrome.details.right + gap, y0,
        chrome.details.right + gap + ScaleDip(scale, 30.0f), y1);
    return chrome;
}

void DrawEllipsizedText(Compositor& compositor, IDWriteTextFormat* format,
                        const D2D1_RECT_F& bounds, const std::wstring& text,
                        const D2D1_COLOR_F& color, bool wrap = false) {
    auto* factory = compositor.DwriteFactory();
    auto* dc = compositor.Dc();
    if (!factory || !dc || !format || text.empty()) return;
    const float width = bounds.right - bounds.left;
    const float height = bounds.bottom - bounds.top;
    if (width <= 0.0f || height <= 0.0f) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                         format, width, height, &layout))) return;
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(factory->CreateEllipsisTrimmingSign(format, &ellipsis))) {
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        layout->SetTrimming(&trimming, ellipsis.get());
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(color, &brush))) return;
    compositor.DrawTextLayout(D2D1::Point2F(bounds.left, bounds.top), layout.get(), brush.get(),
                              D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float TextWidth(IDWriteFactory2* factory, IDWriteTextFormat* format, const std::wstring& text) {
    if (!factory || !format || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                         format, 100000.0f, 1000.0f, &layout))) return 0.0f;
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.widthIncludingTrailingWhitespace;
}

ComPtr<ID2D1Factory> FactoryOf(ID2D1DeviceContext* dc) {
    ComPtr<ID2D1Factory> factory;
    if (dc) dc->GetFactory(&factory);
    return factory;
}

ComPtr<ID2D1StrokeStyle> RoundStroke(ID2D1Factory* factory) {
    ComPtr<ID2D1StrokeStyle> style;
    if (factory) {
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND), nullptr, 0, &style);
    }
    return style;
}

// Clockwise arc from `start_deg` (0 = 12 o'clock) spanning `span_deg`.
void StrokeArc(ID2D1DeviceContext* dc, D2D1_POINT_2F center, float radius, float start_deg,
               float span_deg, D2D1_COLOR_F color, float stroke) {
    if (!dc || span_deg <= 0.0f || radius <= 0.0f) return;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(color, &brush))) return;
    if (span_deg >= 359.5f) {
        dc->DrawEllipse(D2D1::Ellipse(center, radius, radius), brush.get(), stroke);
        return;
    }
    auto factory = FactoryOf(dc);
    if (!factory.get()) return;
    const float a0 = (start_deg - 90.0f) * kPi / 180.0f;
    const float a1 = (start_deg + span_deg - 90.0f) * kPi / 180.0f;
    ComPtr<ID2D1PathGeometry> path;
    if (FAILED(factory->CreatePathGeometry(&path))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(&sink))) return;
    sink->BeginFigure(D2D1::Point2F(center.x + radius * std::cos(a0), center.y + radius * std::sin(a0)),
                      D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(
        D2D1::Point2F(center.x + radius * std::cos(a1), center.y + radius * std::sin(a1)),
        D2D1::SizeF(radius, radius), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
        span_deg > 180.0f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) return;
    auto style = RoundStroke(factory.get());
    dc->DrawGeometry(path.get(), brush.get(), stroke, style.get());
}

// Speed area (the HTML's svg): midpoint-x cubic segments, a fading fill under
// the curve and a 1.5-DIP line on top.
void DrawSpeedArea(ID2D1DeviceContext* dc, const D2D1_RECT_F& plot,
                   const std::vector<D2D1_POINT_2F>& points, D2D1_COLOR_F line_color,
                   D2D1_COLOR_F fill_color, float scale) {
    if (!dc || points.size() < 2) return;
    auto factory = FactoryOf(dc);
    if (!factory.get()) return;
    auto add_curve = [&](ID2D1GeometrySink* sink) {
        for (size_t i = 1; i < points.size(); ++i) {
            const float mx = (points[i - 1].x + points[i].x) * 0.5f;
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(mx, points[i - 1].y),
                                                D2D1::Point2F(mx, points[i].y), points[i]));
        }
    };
    ComPtr<ID2D1PathGeometry> area;
    if (SUCCEEDED(factory->CreatePathGeometry(&area))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(area->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(points.front().x, plot.bottom), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(points.front());
            add_curve(sink.get());
            sink->AddLine(D2D1::Point2F(points.back().x, plot.bottom));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            ComPtr<ID2D1GradientStopCollection> stops;
            ComPtr<ID2D1LinearGradientBrush> fill;
            const D2D1_GRADIENT_STOP colors[] = {
                {0.0f, fill_color}, {1.0f, WithAlpha(fill_color, fill_color.a * 0.12f)} };
            if (SUCCEEDED(sink->Close()) &&
                SUCCEEDED(dc->CreateGradientStopCollection(colors, ARRAYSIZE(colors), &stops)) &&
                SUCCEEDED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(plot.left, plot.top), D2D1::Point2F(plot.left, plot.bottom)),
                    stops.get(), &fill)))
                dc->FillGeometry(area.get(), fill.get());
        }
    }
    ComPtr<ID2D1PathGeometry> line;
    if (SUCCEEDED(factory->CreatePathGeometry(&line))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(line->Open(&sink))) {
            sink->BeginFigure(points.front(), D2D1_FIGURE_BEGIN_HOLLOW);
            add_curve(sink.get());
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            ComPtr<ID2D1SolidColorBrush> brush;
            if (SUCCEEDED(sink->Close()) && SUCCEEDED(dc->CreateSolidColorBrush(line_color, &brush))) {
                auto style = RoundStroke(factory.get());
                dc->DrawGeometry(line.get(), brush.get(), 1.5f * scale, style.get());
            }
        }
    }
}

// Clips to a rounded rectangle until PopLayer (the graph track's corners).
bool PushRoundedClip(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius) {
    auto factory = FactoryOf(dc);
    if (!factory.get()) return false;
    ComPtr<ID2D1RoundedRectangleGeometry> geometry;
    if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rect, radius, radius), &geometry)))
        return false;
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), geometry.get()), nullptr);
    return true;
}

enum class StatusIcon { None, Ok, Error, Warning, Shield };

// The HTML's 16-DIP status icons at (x, y) DIPs: a filled circle (triangle
// for a warning) with a white mark; dark on the light dark-theme colours.
void DrawStatusIcon(ID2D1DeviceContext* dc, StatusIcon kind, float x, float y, float scale,
                    D2D1_COLOR_F color, bool dark_mark) {
    if (!dc || kind == StatusIcon::None) return;
    auto factory = FactoryOf(dc);
    if (!factory.get()) return;
    auto at = [&](float px, float py) { return D2D1::Point2F((x + px) * scale, (y + py) * scale); };
    auto style = RoundStroke(factory.get());
    ComPtr<ID2D1SolidColorBrush> fill;
    ComPtr<ID2D1SolidColorBrush> mark;
    if (FAILED(dc->CreateSolidColorBrush(color, &fill)) ||
        FAILED(dc->CreateSolidColorBrush(dark_mark ? HexColor(0x000000, 0.86f) : HexColor(0xFFFFFF), &mark)))
        return;
    auto path = [&](std::initializer_list<D2D1_POINT_2F> pts, bool closed) {
        ComPtr<ID2D1PathGeometry> geometry;
        if (FAILED(factory->CreatePathGeometry(&geometry))) return geometry;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geometry->Open(&sink))) return ComPtr<ID2D1PathGeometry>();
        auto it = pts.begin();
        sink->BeginFigure(*it, closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        for (++it; it != pts.end(); ++it) sink->AddLine(*it);
        sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        if (FAILED(sink->Close())) return ComPtr<ID2D1PathGeometry>();
        return geometry;
    };
    const float stroke = 1.4f * scale;
    if (kind == StatusIcon::Shield) {
        // Two-tone shield (the UAC mark), built from cubic halves.
        ComPtr<ID2D1SolidColorBrush> blue;
        ComPtr<ID2D1SolidColorBrush> gold;
        if (FAILED(dc->CreateSolidColorBrush(HexColor(0x2F6FD6), &blue)) ||
            FAILED(dc->CreateSolidColorBrush(HexColor(0xF2B90F), &gold)))
            return;
        for (int half = 0; half < 2; ++half) {
            ComPtr<ID2D1PathGeometry> geometry;
            if (FAILED(factory->CreatePathGeometry(&geometry))) return;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geometry->Open(&sink))) return;
            sink->BeginFigure(at(8.0f, 1.5f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(at(13.5f, 3.5f));
            sink->AddLine(at(13.5f, 7.7f));
            sink->AddBezier(D2D1::BezierSegment(at(13.5f, 11.0f), at(11.2f, 13.6f), at(8.0f, 14.5f)));
            if (half == 0) {
                sink->AddBezier(D2D1::BezierSegment(at(4.8f, 13.6f), at(2.5f, 11.0f), at(2.5f, 7.7f)));
                sink->AddLine(at(2.5f, 3.5f));
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (FAILED(sink->Close())) return;
            dc->FillGeometry(geometry.get(), half == 0 ? blue.get() : gold.get());
        }
        return;
    }
    if (kind == StatusIcon::Warning) {
        auto triangle = path({ at(8.0f, 1.9f), at(14.6f, 14.1f), at(1.4f, 14.1f) }, true);
        if (triangle.get()) {
            dc->FillGeometry(triangle.get(), fill.get());
            dc->DrawGeometry(triangle.get(), fill.get(), 1.2f * scale, style.get());
        }
        dc->DrawLine(at(8.0f, 5.9f), at(8.0f, 9.4f), mark.get(), stroke, style.get());
        dc->FillEllipse(D2D1::Ellipse(at(8.0f, 11.9f), 0.9f * scale, 0.9f * scale), mark.get());
        return;
    }
    dc->FillEllipse(D2D1::Ellipse(at(8.0f, 8.0f), 7.5f * scale, 7.5f * scale), fill.get());
    if (kind == StatusIcon::Ok) {
        auto check = path({ at(4.8f, 8.2f), at(6.9f, 10.3f), at(11.2f, 5.9f) }, false);
        if (check.get()) dc->DrawGeometry(check.get(), mark.get(), stroke, style.get());
    } else {
        dc->DrawLine(at(5.6f, 5.6f), at(10.4f, 10.4f), mark.get(), stroke, style.get());
        dc->DrawLine(at(10.4f, 5.6f), at(5.6f, 10.4f), mark.get(), stroke, style.get());
    }
}

// Pause (two bars) or play (a rounded triangle) centred in `bounds` (pixels),
// `size` pixels tall: the strip's small buttons, drawn rather than glyphs.
void DrawPausePlayMark(ID2D1DeviceContext* dc, bool play, D2D1_RECT_F bounds, float size, D2D1_COLOR_F color) {
    if (!dc) return;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(color, &brush))) return;
    const float cx = (bounds.left + bounds.right) * 0.5f;
    const float cy = (bounds.top + bounds.bottom) * 0.5f;
    const float h = size;
    if (!play) {
        const float bar = (std::max)(h * 0.26f, 1.0f);
        const float gap = h * 0.22f;
        const float r = bar * 0.35f;
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - gap * 0.5f - bar, cy - h * 0.5f,
            cx - gap * 0.5f, cy + h * 0.5f), r, r), brush.get());
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + gap * 0.5f, cy - h * 0.5f,
            cx + gap * 0.5f + bar, cy + h * 0.5f), r, r), brush.get());
        return;
    }
    auto factory = FactoryOf(dc);
    if (!factory.get()) return;
    ComPtr<ID2D1PathGeometry> geometry;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) return;
    const float w = h * 0.86f;
    const float left = cx - w * 0.42f;  // optical centre of a triangle sits left of its box's
    sink->BeginFigure(D2D1::Point2F(left, cy - h * 0.5f), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(left + w, cy));
    sink->AddLine(D2D1::Point2F(left, cy + h * 0.5f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return;
    dc->FillGeometry(geometry.get(), brush.get());
    // Soften the corners like the Fluent mark.
    auto style = RoundStroke(factory.get());
    dc->DrawGeometry(geometry.get(), brush.get(), (std::max)(h * 0.12f, 1.0f), style.get());
}

D2D1_RECT_F Rect(float scale, float x, float y, float width, float height) {
    return pulse::ui::DipRect(scale, x, y, width, height);
}

std::wstring LeafName(const std::wstring& path) {
    std::wstring_view view = path;
    while (view.size() > 1 && (view.back() == L'\\' || view.back() == L'/'))
        view.remove_suffix(1);
    const size_t slash = view.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? std::wstring(view)
                                             : std::wstring(view.substr(slash + 1));
}

std::wstring ParentName(const std::wstring& path) {
    std::wstring copy = path;
    while (copy.size() > 1 && (copy.back() == L'\\' || copy.back() == L'/')) copy.pop_back();
    const size_t slash = copy.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return copy;
    return LeafName(copy.substr(0, slash));
}

// Speed comes in one of two units: bytes for copy/move/empty-recycle, items for
// delete/restore. Formatting in one place keeps the current readout and the peak
// label in step with whichever unit the task actually tracks.
std::wstring FormatSpeedText(ops::OpSpeedBasis basis, double value) {
    if (basis != ops::OpSpeedBasis::Items)
        return pulse::format::ByteSize(static_cast<uint64_t>(value)) + L"/s";
    // Item rates are small: deleting a folder tree of many files reports one item per
    // several seconds, so rounding to whole items would print a flat "0 items/s" while
    // the graph visibly moves. Keep decimals below 10 and trim the trailing zeros.
    if (value >= 10.0)
        return pulse::format::GroupedInt(static_cast<uint64_t>(value + 0.5)) + L" " +
            l10n::Get(l10n::StringId::OpItemsPerSecond);
    wchar_t text[32]{};
    if (value >= 1.0) swprintf_s(text, L"%.1f", value);
    else if (value >= 0.01) swprintf_s(text, L"%.2f", value);
    else wcscpy_s(text, L"0");
    std::wstring number = text;
    if (number.find(L'.') != std::wstring::npos) {
        while (!number.empty() && number.back() == L'0') number.pop_back();
        if (!number.empty() && number.back() == L'.') number.pop_back();
    }
    return number + L" " + l10n::Get(l10n::StringId::OpItemsPerSecond);
}

std::wstring FormatDuration(uint64_t seconds) {
    if (seconds == 0) return l10n::Get(l10n::StringId::OpEstimating).c_str();
    if (seconds < 60) return std::to_wstring(seconds) + l10n::Get(l10n::StringId::OpSeconds).c_str();
    const uint64_t minutes = seconds / 60;
    if (minutes < 60) return std::to_wstring(minutes) + l10n::Get(l10n::StringId::OpMinutes).c_str()
        + std::to_wstring(seconds % 60) + l10n::Get(l10n::StringId::OpSeconds).c_str();
    return std::to_wstring(minutes / 60) + l10n::Get(l10n::StringId::OpHours).c_str()
        + std::to_wstring(minutes % 60) + l10n::Get(l10n::StringId::OpMinutesEnd).c_str();
}

// 已用时间 counts from zero, so 0 s is a real value rather than "estimating".
std::wstring FormatElapsed(uint64_t seconds) {
    if (seconds < 60) return std::to_wstring(seconds) + l10n::Get(l10n::StringId::OpSeconds).c_str();
    return FormatDuration(seconds);
}

// File conflict: what arrives and what
// is there side by side (the shell's icon, size, time, 更大 / 较新 in green),
// then the three choices as list rows. Hover or keyboard focus lights a row
// with the WinUI selection bar; each row says what it will do (保留两者 names
// the copy). R / S / K; 对其余 N 个冲突执行相同操作 sits in the footer.

// The shell's icon for a name of that type (no disk access), at least
// `pixels` tall where the shell has one; null when it has none.
HICON ShellTypeIcon(const std::wstring& name, bool directory, float pixels) {
    SHFILEINFOW info{};
    const DWORD attributes = directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (!SHGetFileInfoW(name.c_str(), attributes, &info, sizeof(info),
                        SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES))
        return nullptr;
    IImageList* list = nullptr;
    const int size = pixels <= 16.5f ? SHIL_SMALL : pixels <= 32.5f ? SHIL_LARGE : SHIL_EXTRALARGE;
    if (FAILED(SHGetImageList(size, __uuidof(IImageList), reinterpret_cast<void**>(&list))) || !list)
        return nullptr;
    HICON icon = nullptr;
    if (FAILED(list->GetIcon(info.iIcon, ILD_TRANSPARENT, &icon))) icon = nullptr;
    list->Release();
    return icon;
}

// An icon as a bitmap on `dc`; `wic` is created on first use.
ComPtr<ID2D1Bitmap> BitmapFromIcon(ID2D1DeviceContext* dc, ComPtr<IWICImagingFactory>& wic, HICON icon) {
    ComPtr<ID2D1Bitmap> bitmap;
    if (!dc || !icon) return bitmap;
    if (!wic.get() && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                              IID_PPV_ARGS(&wic))))
        return bitmap;
    ComPtr<IWICBitmap> source;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateBitmapFromHICON(icon, &source)) || FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeMedianCut)) ||
        FAILED(dc->CreateBitmapFromWicBitmap(converter.get(), nullptr, &bitmap)))
        bitmap.reset();
    return bitmap;
}

// 32-DIP blank page (the HTML's file icon) for when the shell has no icon.
void DrawPageIcon(ID2D1DeviceContext* dc, float x, float y, float s) {
    auto factory = FactoryOf(dc);
    if (!factory.get()) return;
    auto P = [&](float px, float py) { return D2D1::Point2F(x + px * s, y + py * s); };
    ComPtr<ID2D1PathGeometry> page;
    ComPtr<ID2D1PathGeometry> fold;
    if (FAILED(factory->CreatePathGeometry(&page)) || FAILED(factory->CreatePathGeometry(&fold))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(page->Open(&sink))) {
        sink->BeginFigure(P(7, 3), D2D1_FIGURE_BEGIN_FILLED);
        const D2D1_POINT_2F points[] = { P(19, 3), P(26, 10), P(26, 29), P(6, 29), P(6, 3) };
        sink->AddLines(points, ARRAYSIZE(points));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
    }
    sink.reset();
    if (SUCCEEDED(fold->Open(&sink))) {
        sink->BeginFigure(P(19, 3), D2D1_FIGURE_BEGIN_FILLED);
        const D2D1_POINT_2F points[] = { P(19, 10), P(26, 10) };
        sink->AddLines(points, ARRAYSIZE(points));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(HexColor(0xFFFFFF), &brush))) return;
    dc->FillGeometry(page.get(), brush.get());
    brush->SetColor(HexColor(0xE9ECF0));
    dc->FillGeometry(fold.get(), brush.get());
    brush->SetColor(HexColor(0x9AA1AB));
    dc->DrawGeometry(page.get(), brush.get(), s);
    dc->DrawGeometry(fold.get(), brush.get(), s);
}

// The choice glyphs (20 DIP, 1.3 stroke): 0 replace, 1 skip, 2 keep both.
void DrawChoiceGlyph(ID2D1DeviceContext* dc, int index, float x, float y, float s, D2D1_COLOR_F color) {
    auto factory = FactoryOf(dc);
    if (!factory.get()) return;
    auto P = [&](float px, float py) { return D2D1::Point2F(x + px * s, y + py * s); };
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
    auto polyline = [&](std::initializer_list<D2D1_POINT_2F> points) {
        auto it = points.begin();
        sink->BeginFigure(*it, D2D1_FIGURE_BEGIN_HOLLOW);
        for (++it; it != points.end(); ++it) sink->AddLine(*it);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    };
    auto arc = [&](D2D1_POINT_2F to) {
        sink->AddArc(D2D1::ArcSegment(to, D2D1::SizeF(1.5f * s, 1.5f * s), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    };
    if (index == 0) {
        polyline({ P(4, 7.5f), P(15, 7.5f), P(12, 4.5f) });
        polyline({ P(16, 12.5f), P(5, 12.5f), P(8, 15.5f) });
    } else if (index == 1) {
        polyline({ P(4.5f, 5.5f), P(9, 10), P(4.5f, 14.5f) });
        polyline({ P(10.5f, 5.5f), P(15, 10), P(10.5f, 14.5f) });
    } else {
        // The sheet behind, where the front one does not cover it.
        sink->BeginFigure(P(7.5f, 6.5f), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(P(7.5f, 5));
        arc(P(9, 3.5f));
        sink->AddLine(P(15, 3.5f));
        arc(P(16.5f, 5));
        sink->AddLine(P(16.5f, 12));
        arc(P(15, 13.5f));
        sink->AddLine(P(12.5f, 13.5f));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    }
    if (FAILED(sink->Close())) return;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(dc->CreateSolidColorBrush(color, &brush))) return;
    auto style = RoundStroke(factory.get());
    dc->DrawGeometry(path.get(), brush.get(), 1.3f * s, style.get());
    if (index == 2)
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 3.5f * s, y + 6.5f * s, x + 12.5f * s, y + 16.5f * s),
                                                   1.5f * s, 1.5f * s),
                                 brush.get(), 1.3f * s, style.get());
}

class ConflictWindow final : public PendingFileConflict, public std::enable_shared_from_this<ConflictWindow> {
public:
    ~ConflictWindow() override {
        if (hwnd_) DestroyWindow(hwnd_);
    }
    bool Reparent(HWND owner) override {
        if (!hwnd_ || !IsWindow(owner)) return false;
        SetLastError(ERROR_SUCCESS);
        if (!SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner)) && GetLastError()) return false;
        owner_ = owner;
        return true;
    }
    bool Present(HWND owner, const ops::ConflictItemInfo& conflict, bool dark, D2D1_COLOR_F accent,
                 std::function<void(ConflictDialogResult)> answer) {
        answer_ = std::move(answer);
        if (!Create(owner, conflict, dark, accent)) return false;
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        return true;
    }
    bool Snapshot(const wchar_t* path) {
        const bool previous = compositor_.FrameCopyEnabled();
        compositor_.SetFrameCopyEnabled(true);
        Render();
        const bool saved = compositor_.SaveSnapshot(path);
        compositor_.SetFrameCopyEnabled(previous);
        return saved;
    }
    bool Create(HWND owner, const ops::ConflictItemInfo& conflict, bool dark, D2D1_COLOR_F accent) {
        owner_ = owner;
        conflict_ = conflict;
        conflict_.source = path::FriendlyPathText(conflict_.source);
        conflict_.destination = path::FriendlyPathText(conflict_.destination);
        source_dir_ = ParentPath(conflict_.source);
        destination_dir_ = ParentPath(conflict_.destination);
        dark_ = dark;
        accent_ = accent;
        scale_ = static_cast<float>(pulse::compat::WindowDpi(owner)) / 96.0f;
        weight_[1] = 0.0f;
        weight_[2] = RecommendSkip() ? 1.0f : 0.0f;
        weight_[3] = 0.0f;
        diagnostics::runtime::Event("operation_conflict_ui_begin", {{"task", conflict.task_id}, {"token", conflict.token}});

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = WndProc;
        wc.lpszClassName = kConflictClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        if (!GetClassInfoExW(wc.hInstance, kConflictClass, &wc)) RegisterClassExW(&wc);

        const int width = static_cast<int>(kConflictW * scale_);
        const int height = static_cast<int>(HeightDip() * scale_);
        // Born on the owner's monitor, not at CW_USEDEFAULT (the primary one):
        // with 100% and 150% screens mixed, the move there rescaled the size.
        const POINT origin = pulse::ui::OwnedWindowOrigin(owner, width, height);
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kConflictClass, l10n::Get(l10n::StringId::OpConflictTitle).c_str(),
            WS_POPUP | WS_THICKFRAME | WS_SYSMENU,
            origin.x, origin.y, width, height, owner, nullptr,
            wc.hInstance, this);
        if (!hwnd_) {
            diagnostics::runtime::Event("operation_conflict_ui_create_failed", {{"task", conflict.task_id},
                {"token", conflict.token}, {"error", GetLastError()}}, diagnostics::runtime::Level::Error);
            return false;
        }
        diagnostics::runtime::Event("operation_conflict_ui_created", {{"task", conflict.task_id}, {"token", conflict.token}});
        const UINT placed_dpi = pulse::ui::CenterOwnedWindowDip(hwnd_, owner_, kConflictW, HeightDip());
        SettleWindowDpi(hwnd_, owner_, scale_, placed_dpi);
        return true;
    }
    ConflictDialogResult Show(HWND owner, const ops::ConflictItemInfo& conflict,
                              bool dark, D2D1_COLOR_F accent) {
        if (!Create(owner, conflict, dark, accent)) return result_;
        EnableWindow(owner_, FALSE);
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        // Without keyboard focus Windows sends letters as WM_SYSKEYDOWN, so
        // R / S / K, Tab and Enter would only work with Alt held.
        SetFocus(hwnd_);

        MSG message{};
        while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (IsWindow(hwnd_)) { HideComposedDialog(hwnd_, owner_); DestroyWindow(hwnd_); }
        hwnd_ = nullptr;
        EnableWindow(owner_, TRUE);
        diagnostics::runtime::Event("operation_conflict_ui_end", {{"task", conflict.task_id}, {"token", conflict.token},
            {"choice", static_cast<uint64_t>(result_.choice)}, {"apply_all", result_.apply_to_all}});
        return result_;
    }

private:
    static constexpr float kConflictW = 500.0f;
    static constexpr float kPad = 24.0f;
    static constexpr float kCompareTop = 94.0f;
    static constexpr float kCompareH = 86.0f;
    static constexpr float kVerdictTop = 191.0f;
    static constexpr float kActionsTop = 223.0f;
    static constexpr float kActionH = 67.0f;
    static constexpr float kBottomBtnTop = 444.0f;
    static constexpr float kBottomBtnH = 32.0f;
    static constexpr float kHeightDip = 498.0f;
    static constexpr UINT_PTR kAnimTimer = 2;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<ConflictWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            self = static_cast<ConflictWindow*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        // Closing or handing off the main window can release its last reference
        // while a nested window message is being dispatched.
        const auto keep_alive = self->weak_from_this().lock();
        if (message == WM_NCDESTROY) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            self->hwnd_ = nullptr;
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
        return self->Handle(message, wparam, lparam);
    }

    static std::wstring ParentPath(const std::wstring& path) {
        std::wstring copy = path;
        while (copy.size() > 3 && (copy.back() == L'\\' || copy.back() == L'/')) copy.pop_back();
        const size_t slash = copy.find_last_of(L"\\/");
        if (slash == std::wstring::npos) return copy;
        return copy.substr(0, slash == 2 && copy[1] == L':' ? 3 : slash);
    }

    static std::wstring UpperFileBadge(const std::wstring& name, bool directory) {
        if (directory) return {};
        const size_t dot = name.find_last_of(L'.');
        if (dot == std::wstring::npos || dot == 0 || dot + 1 >= name.size()) return {};
        const std::wstring_view ext(name.data() + dot + 1, name.size() - dot - 1);
        if (ext.size() > 5) return {};
        std::wstring upper;
        upper.reserve(ext.size());
        for (wchar_t ch : ext) {
            if (!((ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z')))
                return {};
            upper.push_back(static_cast<wchar_t>(std::towupper(ch)));
        }
        if (upper.size() > 4) upper.resize(4);
        return upper;
    }

    static D2D1_COLOR_F BadgeColorForExt(const std::wstring& upper) {
        auto in = [&](std::initializer_list<const wchar_t*> list) {
            for (const wchar_t* item : list) if (upper == item) return true;
            return false;
        };
        if (upper == L"PDF") return HexColor(0xE43025);
        if (in({L"DOC", L"DOCX", L"DOCM", L"RTF", L"ODT", L"WPS"})) return HexColor(0x2563EB);
        if (in({L"XLS", L"XLSX", L"XLSM", L"XLSB", L"CSV", L"ODS", L"ET"})) return HexColor(0x16A34A);
        if (in({L"PPT", L"PPTX", L"PPTM", L"ODP", L"DPS"})) return HexColor(0xEA580C);
        if (in({L"PNG", L"JPG", L"JPEG", L"GIF", L"BMP", L"WEBP", L"SVG", L"ICO", L"HEIC", L"TIF", L"PSD"}))
            return HexColor(0x9333EA);
        if (in({L"MP4", L"MKV", L"AVI", L"MOV", L"WMV", L"WEBM", L"FLV", L"M4V"})) return HexColor(0xDB2777);
        if (in({L"MP3", L"WAV", L"FLAC", L"AAC", L"OGG", L"M4A", L"WMA"})) return HexColor(0x0D9488);
        if (in({L"ZIP", L"RAR", L"7Z", L"TAR", L"GZ", L"XZ", L"CAB", L"ISO", L"ZST"})) return HexColor(0xCA8A04);
        if (in({L"DWG", L"DXF", L"DWF", L"DWT"})) return HexColor(0x0891B2);
        if (in({L"EXE", L"MSI", L"BAT", L"CMD"})) return HexColor(0x65A30D);
        if (in({L"DLL", L"SYS", L"LIB", L"OBJ"})) return HexColor(0x3B82F6);
        if (in({L"PY", L"JS", L"TS", L"CPP", L"C", L"H", L"CS", L"RS", L"GO", L"JSON", L"XML", L"HTML", L"CSS"}))
            return HexColor(0xD97706);
        return HexColor(0x526071);
    }

    bool ShowsApplyAll() const { return conflict_.remaining > 1; }
    float HeightDip() const { return kHeightDip; }
    size_t Ordinal() const { return (std::max)(conflict_.ordinal, static_cast<size_t>(1)); }
    size_t Total() const {
        return Ordinal() - 1 + (std::max)(conflict_.remaining, static_cast<size_t>(1));
    }
    static ULONGLONG FileTimeTicks(const FILETIME& ft) {
        return (static_cast<ULONGLONG>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }
    // 较新 only when the shown times differ: within a minute both read the same.
    static bool NewerThan(const FILETIME& a, const FILETIME& b) {
        const ULONGLONG ta = FileTimeTicks(a);
        const ULONGLONG tb = FileTimeTicks(b);
        return ta != 0 && tb != 0 && ta > tb + 60ull * 10000000ull;
    }
    bool BothTimesKnown() const {
        return FileTimeTicks(conflict_.source_modified) != 0 &&
               FileTimeTicks(conflict_.destination_modified) != 0;
    }
    bool SourceNewer() const { return NewerThan(conflict_.source_modified, conflict_.destination_modified); }
    bool DestinationNewer() const { return NewerThan(conflict_.destination_modified, conflict_.source_modified); }
    bool Files() const { return !conflict_.source_is_directory && !conflict_.destination_is_directory; }
    bool IdenticalSizeAndTime() const {
        return Files() && conflict_.source_size == conflict_.destination_size &&
               BothTimesKnown() && !SourceNewer() && !DestinationNewer();
    }
    bool RecommendSkip() const { return IdenticalSizeAndTime(); }

    std::wstring EffectiveKeepBothName() const {
        if (!conflict_.keep_both_name.empty()) return conflict_.keep_both_name;
        const std::wstring leaf = LeafName(conflict_.destination);
        if (leaf.empty()) return {};
        if (!conflict_.destination_is_directory) {
            const size_t dot = leaf.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0) {
                return leaf.substr(0, dot) + L" (2)" + leaf.substr(dot);
            }
        }
        return leaf + L" (2)";
    }

    D2D1_RECT_F CloseRect() const { return Rect(scale_, kConflictW - kCaptionButtonWidth, 0.0f, kCaptionButtonWidth, kDialogTitleBarHeight); }
    D2D1_RECT_F CompareCardRect() const {
        return Rect(scale_, kPad, kCompareTop, kConflictW - kPad * 2.0f, kCompareH);
    }
    D2D1_RECT_F ChoicesCardRect() const {
        return Rect(scale_, kPad, kActionsTop, kConflictW - kPad * 2.0f, kActionH * 3.0f);
    }
    // side 1 = existing destination (left), side 0 = incoming source (right).
    static float ColumnX(int side) { return side == 0 ? kConflictW * 0.5f + 0.5f : kPad; }
    static float ColumnW() { return (kConflictW - kPad * 2.0f) * 0.5f - 0.5f; }
    D2D1_RECT_F PathRect(int side) const {
        return Rect(scale_, ColumnX(side), kCompareTop, ColumnW(), kCompareH);
    }
    D2D1_RECT_F ActionRect(int index) const {
        return Rect(scale_, kPad, kActionsTop + index * kActionH, kConflictW - kPad * 2.0f, kActionH);
    }
    D2D1_RECT_F CancelRect() const {
        const float w = (std::max)(painter_.MeasureButtonWidth(l10n::Get(l10n::StringId::Cancel)),
                                   ScaleDip(scale_, 96.0f));
        const float h = ScaleDip(scale_, kBottomBtnH);
        const float right = (kConflictW - kPad) * scale_;
        const float top = kBottomBtnTop * scale_;
        return D2D1::RectF(right - w, top, right, top + h);
    }
    D2D1_RECT_F ApplyRect() const {
        const auto cancel = CancelRect();
        return D2D1::RectF(kPad * scale_, kBottomBtnTop * scale_,
                           (std::max)(kPad * scale_, cancel.left - ScaleDip(scale_, 12.0f)),
                           (kBottomBtnTop + kBottomBtnH) * scale_);
    }

    int Hit(float x, float y) const {
        if (pulse::ui::ContainsRect(CloseRect(), x, y)) return 7;
        for (int i = 0; i < 3; ++i) if (pulse::ui::ContainsRect(ActionRect(i), x, y)) return i + 1;
        if (ShowsApplyAll() && pulse::ui::ContainsRect(ApplyRect(), x, y)) return 4;
        if (pulse::ui::ContainsRect(CancelRect(), x, y)) return 6;
        return 0;
    }

    void Complete(ops::ConflictChoice choice) {
        if (done_) return;
        result_.choice = choice;
        result_.apply_to_all = apply_all_;
        done_ = true;
        auto answer = std::move(answer_);
        const auto response = result_;
        if (hwnd_) { HideComposedDialog(hwnd_, answer ? nullptr : owner_); DestroyWindow(hwnd_); }
        if (answer) answer(response);
    }

    // Preview of the hovered (or focused) choice: 1 replace, 2 skip, 3 keep.
    int Preview() const {
        if (hover_ >= 1 && hover_ <= 3) return hover_;
        if (keyboard_focus_ && focus_ <= 2) return focus_ + 1;
        return 0;
    }

    float TargetWeight(int choice_one_based) const {
        const int preview = Preview();
        if (preview != 0) return preview == choice_one_based ? 1.0f : 0.0f;
        return (choice_one_based == 2 && RecommendSkip()) ? 1.0f : 0.0f;
    }

    void Animate() {
        const ULONGLONG now = GetTickCount64();
        const float dt = anim_tick_ == 0 ? 16.0f : static_cast<float>((std::min)(now - anim_tick_, 100ull));
        anim_tick_ = now;
        const float k = 1.0f - std::exp(-dt / 70.0f);
        bool moving = false;
        for (int i = 1; i <= 3; ++i) {
            const float target = TargetWeight(i);
            weight_[i] += (target - weight_[i]) * k;
            if (std::fabs(target - weight_[i]) < 0.01f) weight_[i] = target;
            else moving = true;
        }
        if (!moving) { KillTimer(hwnd_, kAnimTimer); anim_tick_ = 0; }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void Kick() {
        anim_tick_ = 0;
        SetTimer(hwnd_, kAnimTimer, 15, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void CreateFormats() {
        auto* factory = compositor_.DwriteFactory();
        auto make = [&](ComPtr<IDWriteTextFormat>& out, typography::FontRole role, float size,
                        DWRITE_FONT_WEIGHT weight) {
            out.reset();
            if (!factory) return;
            typography::TextFormatSpec spec;
            spec.role = role;
            spec.size = size * scale_;
            spec.weight = weight;
            if (FAILED(typography::CreateTextFormat(factory, spec, &out)) || !out.get()) return;
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        };
        make(head_format_, typography::FontRole::Display, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(sub_format_, typography::FontRole::Text, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
        make(sub_strong_format_, typography::FontRole::Text, 13.0f, DWRITE_FONT_WEIGHT_MEDIUM);
        make(size_format_, typography::FontRole::Text, 14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(choice_title_format_, typography::FontRole::Text, 14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(meta_format_, typography::FontRole::Text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL);
        make(meta_bold_format_, typography::FontRole::Text, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(rec_badge_format_, typography::FontRole::Text, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(key_format_, typography::FontRole::Text, 11.5f, DWRITE_FONT_WEIGHT_MEDIUM);
        make(file_badge_format_, typography::FontRole::Text, 7.5f, DWRITE_FONT_WEIGHT_BOLD);
    }

    struct TextSegment {
        std::wstring text;
        IDWriteTextFormat* format = nullptr;
        D2D1_COLOR_F color{};
    };

    void DrawSegmentedLine(const D2D1_RECT_F& bounds, std::initializer_list<TextSegment> segments) {
        auto* factory = compositor_.DwriteFactory();
        if (!factory || bounds.right <= bounds.left) return;
        float x = bounds.left;
        for (const auto& seg : segments) {
            if (seg.text.empty() || !seg.format) continue;
            const float avail = bounds.right - x;
            if (avail <= 2.0f) break;
            const float w = TextWidth(factory, seg.format, seg.text);
            if (w <= avail + 0.5f) {
                painter_.DrawText(seg.text, D2D1::RectF(x, bounds.top, x + w + 2.0f, bounds.bottom),
                                  seg.format, seg.color);
                x += w;
            } else {
                DrawEllipsizedText(compositor_, seg.format, D2D1::RectF(x, bounds.top, bounds.right, bounds.bottom),
                                   seg.text, seg.color);
                break;
            }
        }
    }

    void DrawItemTypeIcon(const Theme& theme, const std::wstring& name, bool directory,
                          float icon_x_dip, float icon_y_dip, bool high_contrast) {
        auto* dc = compositor_.Dc();
        auto factory = FactoryOf(dc);
        if (!dc || !factory.get()) return;
        const float s = scale_;
        if (directory) {
            // Clean 28x22 vector folder centered in the 28x34 icon slot.
            auto P = [&](float px, float py) { return D2D1::Point2F((icon_x_dip + px) * s, (icon_y_dip + 5.0f + py) * s); };
            ComPtr<ID2D1PathGeometry> back;
            if (SUCCEEDED(factory->CreatePathGeometry(&back))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(back->Open(&sink))) {
                    sink->BeginFigure(P(1.0f, 4.0f), D2D1_FIGURE_BEGIN_FILLED);
                    const D2D1_POINT_2F pts[] = { P(10.5f, 4.0f), P(13.0f, 6.8f), P(27.0f, 6.8f),
                                                  P(27.0f, 22.0f), P(1.0f, 22.0f) };
                    sink->AddLines(pts, ARRAYSIZE(pts));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                }
                ComPtr<ID2D1SolidColorBrush> brush;
                if (SUCCEEDED(dc->CreateSolidColorBrush(theme.icon_folder, &brush))) {
                    dc->FillGeometry(back.get(), brush.get());
                }
            }
            painter_.FillRoundedRect(Rect(s, icon_x_dip + 1.0f, icon_y_dip + 13.0f, 26.0f, 14.0f),
                                     ScaleDip(s, 2.5f),
                                     high_contrast ? theme.icon_folder : MixColor(theme.icon_folder, HexColor(0xFFFFFF), 0.16f));
            return;
        }

        // Crisp 25x34 outlined page with dog-ear fold + colored extension badge pill.
        const float px = icon_x_dip + 2.0f;
        const float py = icon_y_dip;
        const float pw = 25.0f;
        const float ph = 34.0f;
        const float fold = 7.5f;
        auto P = [&](float dx, float dy) { return D2D1::Point2F((px + dx) * s, (py + dy) * s); };
        ComPtr<ID2D1PathGeometry> page;
        ComPtr<ID2D1PathGeometry> corner;
        if (FAILED(factory->CreatePathGeometry(&page)) || FAILED(factory->CreatePathGeometry(&corner))) return;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(page->Open(&sink))) {
            const float r = 2.5f;
            auto arc = [&](D2D1_POINT_2F to) {
                sink->AddArc(D2D1::ArcSegment(to, D2D1::SizeF(r * s, r * s), 0.0f,
                                              D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            };
            sink->BeginFigure(P(r, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(P(pw - fold, 0.0f));
            sink->AddLine(P(pw, fold));
            sink->AddLine(P(pw, ph - r));
            arc(P(pw - r, ph));
            sink->AddLine(P(r, ph));
            arc(P(0.0f, ph - r));
            sink->AddLine(P(0.0f, r));
            arc(P(r, 0.0f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
        }
        sink.reset();
        if (SUCCEEDED(corner->Open(&sink))) {
            sink->BeginFigure(P(pw - fold, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(P(pw - fold, fold));
            sink->AddLine(P(pw, fold));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
        }
        const D2D1_COLOR_F page_fill = high_contrast ? theme.bg
            : dark_ ? WithAlpha(HexColor(0xFFFFFF), 0.032f) : HexColor(0xFFFFFF);
        const D2D1_COLOR_F page_stroke = high_contrast ? theme.text
            : WithAlpha(theme.text, dark_ ? 0.13f : 0.22f);
        ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(dc->CreateSolidColorBrush(page_fill, &brush))) return;
        auto style = RoundStroke(factory.get());
        dc->FillGeometry(page.get(), brush.get());
        brush->SetColor(page_stroke);
        dc->DrawGeometry(page.get(), brush.get(), 1.2f * s, style.get());
        dc->DrawGeometry(corner.get(), brush.get(), 1.1f * s, style.get());

        const std::wstring badge = UpperFileBadge(name, false);
        if (!badge.empty() && file_badge_format_.get()) {
            const float text_w = TextWidth(compositor_.DwriteFactory(), file_badge_format_.get(), badge) / s;
            const float bw = (std::max)(19.5f, (std::min)(26.0f, text_w + 5.5f));
            const float bh = 10.0f;
            const auto pill = Rect(s, icon_x_dip, py + 19.5f, bw, bh);
            const D2D1_COLOR_F pill_fill = high_contrast ? theme.accent : BadgeColorForExt(badge);
            painter_.FillRoundedRect(pill, ScaleDip(s, 2.0f), pill_fill);
            painter_.DrawText(badge, pill, file_badge_format_.get(),
                              high_contrast ? theme.accent_text : HexColor(0xFFFFFF),
                              fluent::HorizontalAlignment::Center, pill_fill);
        }
    }

    // One side of the comparison card: side 1 = existing (left), side 0 = incoming (right).
    void DrawCompareColumn(const Theme& theme, int side, D2D1_COLOR_F ok_badge, bool high_contrast) {
        const bool source = side == 0;
        const float s = scale_;
        const float col_x = ColumnX(side);
        const float col_w = ColumnW();
        const float icon_x = col_x + 16.0f;
        const float icon_y = kCompareTop + 26.0f;
        const float tx = col_x + 56.0f;
        const float tw = (std::max)(20.0f, col_w - 68.0f);
        const bool moving = conflict_.type == ops::OpType::Move;

        const std::wstring item_name = LeafName(source ? conflict_.source : conflict_.destination);
        const bool directory = source ? conflict_.source_is_directory : conflict_.destination_is_directory;
        DrawItemTypeIcon(theme, item_name, directory, icon_x, icon_y, high_contrast);

        const l10n::StringId role_id = !source ? l10n::StringId::OpConflictExistingLabel
            : moving ? l10n::StringId::OpConflictIncomingMoveLabel
                     : l10n::StringId::OpConflictIncomingCopyLabel;
        const std::wstring dir_leaf = LeafName(source ? source_dir_ : destination_dir_);
        const D2D1_COLOR_F folder_ink = high_contrast ? theme.text
            : WithAlpha(theme.text, dark_ ? 0.72f : 0.78f);
        DrawSegmentedLine(Rect(s, tx, kCompareTop + 13.0f, tw, 18.0f), {
            { l10n::Get(role_id) + L" \x00B7 ", meta_format_.get(), theme.text_secondary },
            { dir_leaf, meta_format_.get(), folder_ink },
        });

        const uint64_t size = source ? conflict_.source_size : conflict_.destination_size;
        const uint64_t other = source ? conflict_.destination_size : conflict_.source_size;
        const bool larger = Files() && size > other;
        const std::wstring size_str = directory ? l10n::Get(l10n::StringId::OpFolderKind)
                                                : pulse::format::ByteSize(size);
        if (larger) {
            DrawSegmentedLine(Rect(s, tx, kCompareTop + 33.0f, tw, 20.0f), {
                { size_str, size_format_.get(), theme.text },
                { L" \x00B7 ", meta_format_.get(), theme.text_secondary },
                { l10n::Get(l10n::StringId::OpLarger), rec_badge_format_.get(), ok_badge },
            });
        } else {
            DrawEllipsizedText(compositor_, size_format_.get(),
                               Rect(s, tx, kCompareTop + 33.0f, tw, 20.0f), size_str, theme.text);
        }

        const bool newer = source ? SourceNewer() : DestinationNewer();
        const std::wstring time_str = pulse::format::LocalFileTime(
            source ? conflict_.source_modified : conflict_.destination_modified,
            l10n::Get(l10n::StringId::OpUnknown).c_str());
        if (newer) {
            DrawSegmentedLine(Rect(s, tx, kCompareTop + 54.0f, tw, 18.0f), {
                { time_str, meta_format_.get(), theme.text_secondary },
                { L" \x00B7 ", meta_format_.get(), theme.text_secondary },
                { l10n::Get(l10n::StringId::OpNewer), rec_badge_format_.get(), ok_badge },
            });
        } else {
            DrawEllipsizedText(compositor_, meta_format_.get(),
                               Rect(s, tx, kCompareTop + 54.0f, tw, 18.0f), time_str, theme.text_secondary);
        }
    }

    std::wstring VerdictSummaryText() const {
        using l10n::StringId;
        if (!Files()) return l10n::Get(StringId::OpConflictFoldersSummary);
        if (IdenticalSizeAndTime()) return l10n::Get(StringId::OpConflictSameSizeTime);
        const bool moving = conflict_.type == ops::OpType::Move;
        const bool src_newer = SourceNewer();
        const bool dst_newer = DestinationNewer();
        const bool src_larger = conflict_.source_size > conflict_.destination_size;
        const bool dst_larger = conflict_.destination_size > conflict_.source_size;
        if (src_newer) {
            if (src_larger) return l10n::Get(moving ? StringId::OpConflictIncomingNewerLargerMove
                                                    : StringId::OpConflictIncomingNewerLargerCopy);
            if (dst_larger) return l10n::Get(moving ? StringId::OpConflictIncomingNewerSmallerMove
                                                    : StringId::OpConflictIncomingNewerSmallerCopy);
            return l10n::Get(moving ? StringId::OpConflictIncomingNewerSameSizeMove
                                    : StringId::OpConflictIncomingNewerSameSizeCopy);
        }
        if (dst_newer) {
            if (dst_larger) return l10n::Get(StringId::OpConflictExistingNewerLarger);
            if (src_larger) return l10n::Get(StringId::OpConflictExistingNewerSmaller);
            return l10n::Get(StringId::OpConflictExistingNewerSameSize);
        }
        if (src_larger) return l10n::Get(moving ? StringId::OpConflictIncomingLargerMove
                                                : StringId::OpConflictIncomingLargerCopy);
        if (dst_larger) return l10n::Get(StringId::OpConflictExistingLarger);
        return l10n::Get(StringId::OpConflictSameSizeOnly);
    }

    void DrawVerdictRow(const Theme& theme, D2D1_COLOR_F ok_ink) {
        auto* dc = compositor_.Dc();
        auto factory = FactoryOf(dc);
        if (!dc || !factory.get()) return;
        const float s = scale_;
        const bool same = IdenticalSizeAndTime();
        const D2D1_COLOR_F icon_color = same ? ok_ink : WithAlpha(theme.text, dark_ ? 0.48f : 0.45f);
        const float cx = (kPad + 7.0f) * s;
        const float cy = (kVerdictTop + 10.0f) * s;
        const float r = 6.5f * s;

        ComPtr<ID2D1SolidColorBrush> brush;
        if (SUCCEEDED(dc->CreateSolidColorBrush(icon_color, &brush))) {
            auto style = RoundStroke(factory.get());
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush.get(), 1.3f * s, style.get());
            if (same) {
                ComPtr<ID2D1PathGeometry> check;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(factory->CreatePathGeometry(&check)) && SUCCEEDED(check->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(cx - 2.9f * s, cy + 0.2f * s), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(D2D1::Point2F(cx - 0.8f * s, cy + 2.3f * s));
                    sink->AddLine(D2D1::Point2F(cx + 3.1f * s, cy - 2.0f * s));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close()))
                        dc->DrawGeometry(check.get(), brush.get(), 1.35f * s, style.get());
                }
            } else {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 2.8f * s), 0.85f * s, 0.85f * s), brush.get());
                dc->DrawLine(D2D1::Point2F(cx, cy - 0.5f * s), D2D1::Point2F(cx, cy + 3.2f * s),
                             brush.get(), 1.3f * s, style.get());
            }
        }
        DrawEllipsizedText(compositor_, meta_format_.get(),
                           Rect(s, kPad + 20.0f, kVerdictTop, kConflictW - kPad * 2.0f - 20.0f, 20.0f),
                           VerdictSummaryText(), theme.text_secondary);
    }

    void DrawChoice(const Theme& theme, int index, const std::wstring& title,
                    const std::wstring& detail_lead, const std::wstring& detail_bold,
                    const wchar_t* key, D2D1_COLOR_F accent, D2D1_COLOR_F rec_ink,
                    D2D1_COLOR_F text3, bool high_contrast) {
        const float s = scale_;
        const auto row = ActionRect(index);
        const float lit = weight_[index + 1];
        const bool pressed = pressed_ == index + 1 && hover_ == index + 1;
        const bool recommended = index == 1 && RecommendSkip();
        const D2D1_COLOR_F bar_color = recommended ? rec_ink : accent;

        if (pressed || lit > 0.01f) {
            const float factor = pressed ? 0.72f : lit;
            D2D1_COLOR_F row_fill{};
            if (high_contrast) {
                row_fill = WithAlpha(theme.fill_selected, 0.35f * factor);
            } else if (recommended) {
                row_fill = WithAlpha(rec_ink, (dark_ ? 0.125f : 0.09f) * factor);
            } else {
                row_fill = dark_ ? HexColor(0xFFFFFF, 0.055f * factor)
                                 : WithAlpha(HexColor(0x527D70), 0.075f * factor);
            }
            painter_.FillRoundedRect(row, 0.0f, row_fill);
        }
        if (lit > 0.01f) {
            const auto bar = D2D1::RectF(row.left, row.top + ScaleDip(s, 10.0f),
                                         row.left + ScaleDip(s, 3.0f), row.bottom - ScaleDip(s, 10.0f));
            painter_.FillRoundedRect(bar, ScaleDip(s, 1.5f), WithAlpha(bar_color, lit));
        }
        if (index > 0) {
            const D2D1_COLOR_F div = high_contrast ? theme.stroke_divider
                : WithAlpha(theme.text, dark_ ? 0.075f : 0.085f);
            painter_.FillRoundedRect(D2D1::RectF(row.left, row.top, row.right, row.top + 1.0f), 0.0f, div);
        }

        const float row_y = kActionsTop + index * kActionH;
        const D2D1_COLOR_F glyph_color = (recommended && lit > 0.25f) ? rec_ink
            : (lit > 0.5f ? theme.text : theme.text_secondary);
        DrawChoiceGlyph(compositor_.Dc(), index, (kPad + 17.0f) * s, (row_y + 23.5f) * s, s, glyph_color);

        const float tx = kPad + 50.0f;
        const float key_left_dip = kConflictW - kPad - 16.0f - 22.0f;
        const float text_w = key_left_dip - 12.0f - tx;
        if (recommended) {
            DrawSegmentedLine(Rect(s, tx, row_y + 12.0f, text_w, 22.0f), {
                { title, choice_title_format_.get(), theme.text },
                { L"  ", meta_format_.get(), theme.text_secondary },
                { l10n::Get(l10n::StringId::OpRecommended), rec_badge_format_.get(), rec_ink },
            });
        } else {
            DrawEllipsizedText(compositor_, choice_title_format_.get(),
                               Rect(s, tx, row_y + 12.0f, text_w, 22.0f), title, theme.text);
        }

        if (!detail_bold.empty()) {
            DrawSegmentedLine(Rect(s, tx, row_y + 35.0f, text_w, 20.0f), {
                { detail_lead, meta_format_.get(), theme.text_secondary },
                { detail_bold, meta_bold_format_.get(), theme.text },
            });
        } else {
            DrawEllipsizedText(compositor_, meta_format_.get(),
                               Rect(s, tx, row_y + 35.0f, text_w, 20.0f), detail_lead, theme.text_secondary);
        }

        const auto key_box = Rect(s, key_left_dip, row_y + 23.5f, 22.0f, 20.0f);
        painter_.FillRoundedRect(key_box, ScaleDip(s, 4.0f), WithAlpha(theme.text, dark_ ? 0.06f : 0.045f));
        painter_.StrokeRoundedRect(key_box, ScaleDip(s, 4.0f),
                                   high_contrast ? theme.stroke_divider : WithAlpha(theme.text, dark_ ? 0.08f : 0.11f));
        painter_.DrawText(key, key_box, key_format_.get(), text3, fluent::HorizontalAlignment::Center);
    }

    void Render() {
        if (compositor_.NeedsRecovery()) {
            if (!compositor_.Recover()) return;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            CreateFormats();
        }
        if (!compositor_.Dc()) return;
        if (!head_format_.get()) CreateFormats();
        auto* dc = compositor_.Dc();
        const float s = scale_;
        const bool high_contrast = IsHighContrast();
        Theme theme = high_contrast ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
        pulse::ui::BeginSurface(compositor_, painter_, theme, dark_, high_contrast, backdrop_enabled_, s);
        const bool eff_dark = high_contrast ? dark_ : (0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b < 0.5f);
        const D2D1_COLOR_F accent = high_contrast || !eff_dark ? theme.accent
            : D2D1::ColorF(theme.accent.r + (1.0f - theme.accent.r) * 0.28f,
                           theme.accent.g + (1.0f - theme.accent.g) * 0.28f,
                           theme.accent.b + (1.0f - theme.accent.b) * 0.28f, 1.0f);
        const D2D1_COLOR_F rec_ink = high_contrast ? theme.accent
            : ThemePackColorOr("success", eff_dark, eff_dark ? HexColor(0x86BFA5) : HexColor(0x1B7F56));
        const D2D1_COLOR_F verdict_ok = high_contrast ? theme.accent
            : ThemePackColorOr("success", eff_dark, eff_dark ? HexColor(0x6CCB5F) : HexColor(0x16823D));
        const D2D1_COLOR_F text3 = WithAlpha(theme.text, eff_dark ? 0.544f : 0.48f);
        const bool moving = conflict_.type == ops::OpType::Move;

        fluent::ControlState close_state{};
        close_state.hovered = hover_ == 7;
        close_state.pressed = pressed_ == 7 && hover_ == 7;
        painter_.DrawTitleBarButton(CloseRect(), fluent::TitleBarButtonRole::Close, {}, close_state);

        // Headline, then route subtitle (and n / m when there are more).
        DrawEllipsizedText(compositor_, head_format_.get(),
                           Rect(s, kPad, 24.0f, kConflictW - kPad - 52.0f, 28.0f),
                           l10n::Get(l10n::StringId::OpConflictLead) + LeafName(conflict_.destination) +
                               l10n::Get(l10n::StringId::OpQuoteClose),
                           theme.text);

        std::wstring count_tail;
        if (Total() > 1) {
            count_tail = L"  \x00B7  " + l10n::Get(l10n::StringId::OpConflictCountLead) +
                pulse::format::GroupedInt(Ordinal()) + l10n::Get(l10n::StringId::OpConflictCountSep) +
                pulse::format::GroupedInt(Total()) + l10n::Get(l10n::StringId::OpConflictCountEnd);
        }
        DrawSegmentedLine(Rect(s, kPad, 57.0f, kConflictW - kPad * 2.0f, 20.0f), {
            { l10n::Get(moving ? l10n::StringId::OpConflictMoveFrom : l10n::StringId::OpConflictCopyFrom),
              sub_format_.get(), theme.text_secondary },
            { LeafName(source_dir_), sub_strong_format_.get(), theme.text },
            { l10n::Get(moving ? l10n::StringId::OpConflictMoveTo : l10n::StringId::OpConflictCopyTo),
              sub_format_.get(), theme.text_secondary },
            { LeafName(destination_dir_), sub_strong_format_.get(), theme.text },
            { count_tail, sub_format_.get(), theme.text_secondary },
        });

        // Contained comparison card.
        const auto cmp_card = CompareCardRect();
        const D2D1_COLOR_F cmp_fill = high_contrast ? theme.fill_input
            : dark_ ? HexColor(0x000000, 0.20f) : HexColor(0x000000, 0.032f);
        painter_.FillRoundedRect(cmp_card, ScaleDip(s, 8.0f), cmp_fill);
        if (!dark_ || high_contrast) {
            painter_.StrokeRoundedRect(cmp_card, ScaleDip(s, 8.0f),
                                       high_contrast ? theme.stroke_card : theme.stroke_divider);
        }
        DrawCompareColumn(theme, 1, rec_ink, high_contrast);
        DrawCompareColumn(theme, 0, rec_ink, high_contrast);
        painter_.FillRoundedRect(Rect(s, kConflictW * 0.5f - 0.5f, kCompareTop + 14.0f, 1.0f, kCompareH - 28.0f),
                                 0.0f, high_contrast ? theme.stroke_divider : WithAlpha(theme.text, dark_ ? 0.09f : 0.10f));

        // Verdict strip.
        DrawVerdictRow(theme, verdict_ok);

        // Unified rounded 3-choice card.
        const auto choices_card = ChoicesCardRect();
        const D2D1_COLOR_F choices_bg = high_contrast ? theme.bg
            : dark_ ? WithAlpha(HexColor(0xFFFFFF), 0.012f) : theme.surface_card;
        painter_.FillRoundedRect(choices_card, ScaleDip(s, 8.0f), choices_bg);

        auto factory = FactoryOf(dc);
        ComPtr<ID2D1RoundedRectangleGeometry> choices_clip;
        bool clipped = false;
        if (factory.get() && SUCCEEDED(factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(choices_card, ScaleDip(s, 8.0f), ScaleDip(s, 8.0f)), &choices_clip)) &&
            choices_clip.get()) {
            dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), choices_clip.get()), nullptr);
            clipped = true;
        }

        const bool files = Files();
        const std::wstring replace_sub = files
            ? l10n::Get(moving ? l10n::StringId::OpReplaceMoveSub : l10n::StringId::OpReplaceCopySub)
            : l10n::Get(l10n::StringId::OpReplaceDesc);
        const std::wstring skip_sub = l10n::Get(files ? l10n::StringId::OpSkipFileSub
                                                      : l10n::StringId::OpSkipItemSub);
        const std::wstring keep_name = EffectiveKeepBothName();
        const std::wstring keep_lead = keep_name.empty()
            ? l10n::Get(l10n::StringId::OpKeepBothDesc)
            : l10n::Get(moving ? l10n::StringId::OpKeepMoveAsLead : l10n::StringId::OpKeepCopyAsLead);

        DrawChoice(theme, 0, l10n::Get(l10n::StringId::OpReplaceShort), replace_sub, {}, L"R",
                   accent, rec_ink, text3, high_contrast);
        DrawChoice(theme, 1, l10n::Get(l10n::StringId::OpSkipShort), skip_sub, {}, L"S",
                   accent, rec_ink, text3, high_contrast);
        DrawChoice(theme, 2, l10n::Get(l10n::StringId::OpKeepBoth), keep_lead, keep_name, L"K",
                   accent, rec_ink, text3, high_contrast);

        if (clipped) dc->PopLayer();

        painter_.StrokeRoundedRect(choices_card, ScaleDip(s, 8.0f),
                                   high_contrast ? theme.text
                                                 : dark_ ? WithAlpha(HexColor(0xFFFFFF), 0.09f) : theme.stroke_card);
        if (keyboard_focus_ && focus_ >= 0 && focus_ <= 2) {
            painter_.StrokeRoundedRect(ActionRect(focus_), ScaleDip(s, 6.0f), theme.text, 1.5f * s);
        }

        // Bottom row: apply-to-all checkbox on the left, Cancel button on the right.
        if (ShowsApplyAll()) {
            fluent::ControlState check{};
            check.checked = apply_all_;
            check.hovered = hover_ == 4;
            check.pressed = pressed_ == 4 && hover_ == 4;
            check.focused = keyboard_focus_ && focus_ == 3;
            check.keyboard_focus = check.focused;
            const std::wstring label = l10n::Get(conflict_.remaining_is_snapshot ? l10n::StringId::OpApplyKnownLead : l10n::StringId::OpApplyRestLead) +
                pulse::format::GroupedInt(conflict_.remaining - 1) + l10n::Get(conflict_.remaining_is_snapshot ? l10n::StringId::OpApplyKnownEnd : l10n::StringId::OpApplyRestEnd);
            painter_.DrawCheckBox(ApplyRect(), label, check);
        }
        fluent::ControlState cancel_state{};
        cancel_state.hovered = hover_ == 6;
        cancel_state.pressed = pressed_ == 6 && hover_ == 6;
        cancel_state.focused = keyboard_focus_ && focus_ == (ShowsApplyAll() ? 4 : 3);
        cancel_state.keyboard_focus = cancel_state.focused;
        painter_.DrawButton({ CancelRect(), l10n::Get(l10n::StringId::Cancel), {}, fluent::ButtonKind::Standard,
                              cancel_state });
        SetPathTip(1, PathRect(0));
        SetPathTip(2, PathRect(1));
        pulse::ui::EndSurface(compositor_);
    }

    void Choose(int index) {
        Complete(index == 0 ? ops::ConflictChoice::Replace
                 : index == 1 ? ops::ConflictChoice::Skip
                              : ops::ConflictChoice::KeepBoth);
    }

    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_CREATE:
            scale_ = static_cast<float>(pulse::compat::WindowDpi(hwnd_)) / 96.0f;
            backdrop_enabled_ = pulse::ui::ApplyBackdrop(hwnd_, dark_);
            if (!compositor_.Init(hwnd_)) return -1;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            CreateFormats();
            CreatePathTips();
            weight_[1] = 0.0f;
            weight_[2] = RecommendSkip() ? 1.0f : 0.0f;
            weight_[3] = 0.0f;
            // R / S / K are shortcuts here, not text: keep a Chinese IME from
            // swallowing them as composition (they would only work with Alt).
            ImmAssociateContextEx(hwnd_, nullptr, 0);
            return 0;
        case WM_NCCALCSIZE:
            return 0;
        case WM_NCHITTEST: {
            const LRESULT hit = pulse::ui::BorderlessHitTest(hwnd_, lparam, kDialogTitleBarHeight * scale_, CloseRect());
            return hit >= HTLEFT && hit <= HTBOTTOMRIGHT ? HTCLIENT : hit;
        }
        case WM_SIZE:
            if (compositor_.Dc()) compositor_.Resize(LOWORD(lparam), HIWORD(lparam));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_MOVE:
            compositor_.UpdateTextRenderingParams(
                MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
            return 0;
        case WM_DPICHANGED: {
            scale_ = HIWORD(wparam) / 96.0f;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetScale(scale_);
            CreateFormats();
            // Size from the DIP layout, not the suggested rect: that one only
            // rescales the current pixels, which may not match the old DPI.
            const RECT next = pulse::ui::placement::DpiChangedRect(
                *reinterpret_cast<RECT*>(lparam), kConflictW, HeightDip(), HIWORD(wparam));
            SetWindowPos(hwnd_, nullptr, next.left, next.top, next.right - next.left, next.bottom - next.top,
                         SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_TIMER:
            if (wparam == kAnimTimer) { Animate(); return 0; }
            break;
        case WM_MOUSEMOVE: {
            const int next = Hit(static_cast<float>(GET_X_LPARAM(lparam)),
                                 static_cast<float>(GET_Y_LPARAM(lparam)));
            if (next != hover_) { hover_ = next; Kick(); }
            TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            hover_ = 0;
            Kick();
            return 0;
        case WM_LBUTTONDOWN:
            pressed_ = Hit(static_cast<float>(GET_X_LPARAM(lparam)),
                           static_cast<float>(GET_Y_LPARAM(lparam)));
            keyboard_focus_ = false;
            SetCapture(hwnd_);
            Kick(); // a focus preview fades once the mouse takes over
            return 0;
        case WM_LBUTTONUP: {
            const int hit = Hit(static_cast<float>(GET_X_LPARAM(lparam)),
                                static_cast<float>(GET_Y_LPARAM(lparam)));
            const int pressed = pressed_;
            pressed_ = 0;
            ReleaseCapture();
            if (hit == pressed) {
                if (hit >= 1 && hit <= 3) { focus_ = hit - 1; Choose(hit - 1); return 0; }
                if (hit == 4) apply_all_ = !apply_all_;
                else if (hit == 6 || hit == 7) { Complete(ops::ConflictChoice::Cancel); return 0; }
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN: {
            if (wparam == VK_PROCESSKEY) {
                const UINT vk = ImmGetVirtualKey(hwnd_);
                if (vk && vk != VK_PROCESSKEY) wparam = vk;
            }
            if (wparam == 'R') { Choose(0); return 0; }
            if (wparam == 'S') { Choose(1); return 0; }
            if (wparam == 'K') { Choose(2); return 0; }
            if (wparam == VK_ESCAPE) { Complete(ops::ConflictChoice::Cancel); return 0; }
            const int count = ShowsApplyAll() ? 5 : 4;
            if (wparam == VK_TAB || wparam == VK_DOWN || wparam == VK_UP) {
                const bool back = wparam == VK_UP || (wparam == VK_TAB && GetKeyState(VK_SHIFT) < 0);
                if (keyboard_focus_) focus_ = (focus_ + (back ? count - 1 : 1)) % count;
                keyboard_focus_ = true;
                Kick();
                return 0;
            }
            if (wparam == VK_RETURN || wparam == VK_SPACE) {
                if (focus_ <= 2) { Choose(focus_); return 0; }
                if (focus_ == 3 && ShowsApplyAll()) apply_all_ = !apply_all_;
                else { Complete(ops::ConflictChoice::Cancel); return 0; }
                keyboard_focus_ = true;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            break;
        }
        case WM_ACTIVATE:
            if (LOWORD(wparam) != WA_INACTIVE) SetFocus(hwnd_);
            return 0;
        case WM_SYSKEYDOWN:
            // No focus: plain keys arrive here with the Alt bit clear.
            if (!(lparam & (1 << 29)) && wparam != VK_F10) return Handle(WM_KEYDOWN, wparam, lparam);
            if (wparam == 'R') { Choose(0); return 0; }
            if (wparam == 'S') { Choose(1); return 0; }
            if (wparam == 'K') { Choose(2); return 0; }
            break;
        case WM_CLOSE:
            Complete(ops::ConflictChoice::Cancel);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd_, &paint);
            Render();
            EndPaint(hwnd_, &paint);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            KillTimer(hwnd_, kAnimTimer);
            compositor_.Shutdown();
            done_ = true;
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    void CreatePathTips() {
        INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_BAR_CLASSES };
        InitCommonControlsEx(&controls);
        tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
            WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
            hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!tooltip_) return;
        SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, static_cast<LPARAM>(560 * scale_));
        for (UINT id : { 1u, 2u }) {
            TOOLINFOW info{ sizeof(info) };
            info.uFlags = TTF_SUBCLASS;
            info.hwnd = hwnd_;
            info.uId = id;
            info.lpszText = const_cast<wchar_t*>(
                (id == 1 ? conflict_.source : conflict_.destination).c_str());
            SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
        }
    }

    void SetPathTip(UINT id, const D2D1_RECT_F& box) {
        if (!tooltip_) return;
        TOOLINFOW info{ sizeof(info) };
        info.hwnd = hwnd_;
        info.uId = id;
        info.rect = { static_cast<LONG>(std::floor(box.left)), static_cast<LONG>(std::floor(box.top)),
                      static_cast<LONG>(std::ceil(box.right)), static_cast<LONG>(std::ceil(box.bottom)) };
        SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&info));
    }

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    HWND tooltip_ = nullptr;
    Compositor compositor_;
    fluent::Painter painter_{ &compositor_ };
    ops::ConflictItemInfo conflict_;
    std::wstring source_dir_;
    std::wstring destination_dir_;
    ConflictDialogResult result_;
    std::function<void(ConflictDialogResult)> answer_;
    D2D1_COLOR_F accent_ = HexColor(0x0078D4);
    float scale_ = 1.0f;
    bool dark_ = false;
    bool backdrop_enabled_ = false;
    bool apply_all_ = false;
    bool done_ = false;
    bool keyboard_focus_ = false;
    int hover_ = 0;
    int pressed_ = 0;
    int focus_ = 0;
    float weight_[4] = {};
    ULONGLONG anim_tick_ = 0;
    ComPtr<IDWriteTextFormat> head_format_;
    ComPtr<IDWriteTextFormat> sub_format_;
    ComPtr<IDWriteTextFormat> sub_strong_format_;
    ComPtr<IDWriteTextFormat> size_format_;
    ComPtr<IDWriteTextFormat> choice_title_format_;
    ComPtr<IDWriteTextFormat> meta_format_;
    ComPtr<IDWriteTextFormat> meta_bold_format_;
    ComPtr<IDWriteTextFormat> rec_badge_format_;
    ComPtr<IDWriteTextFormat> key_format_;
    ComPtr<IDWriteTextFormat> file_badge_format_;
};

// Permanent delete: the question as the
// headline, why it can't be undone under it (a warning line with the reason
// where there is no Recycle Bin), the first three items in a bordered list
// with "and N more", then 改为移到回收站 · 取消 · 永久删除. Enter deletes; a
// focus ring shows only once the keyboard moves focus.
class PermanentDeleteWindow {
public:
    PermanentDeleteChoice Show(HWND owner, const PermanentDeleteInfo& info, bool dark, D2D1_COLOR_F accent) {
        owner_ = owner;
        info_ = info;
        dark_ = dark;
        accent_ = accent;
        scale_ = static_cast<float>(pulse::compat::WindowDpi(owner)) / 96.0f;
        Measure();
        for (size_t i = 0; i < items_.size(); ++i)
            icons_[i] = ShellTypeIcon(items_[i].name, items_[i].directory, 16.0f * scale_);

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = WndProc;
        wc.lpszClassName = kDeleteClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!GetClassInfoExW(wc.hInstance, kDeleteClass, &wc)) RegisterClassExW(&wc);

        const int width = static_cast<int>(kW * scale_);
        const int height = static_cast<int>(HeightDip() * scale_);
        const POINT origin = pulse::ui::OwnedWindowOrigin(owner, width, height);
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kDeleteClass,
            l10n::Get(l10n::StringId::PermanentDelete).c_str(), WS_POPUP | WS_THICKFRAME | WS_SYSMENU,
            origin.x, origin.y, width, height, owner, nullptr, wc.hInstance, this);
        if (!hwnd_) { ReleaseIcons(); return choice_; }
        const UINT placed_dpi = pulse::ui::CenterOwnedWindowDip(hwnd_, owner_, kW, HeightDip());
        SettleWindowDpi(hwnd_, owner_, scale_, placed_dpi);
        if (owner_) EnableWindow(owner_, FALSE);
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);

        MSG message{};
        while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (IsWindow(hwnd_)) { HideComposedDialog(hwnd_, owner_); DestroyWindow(hwnd_); }
        hwnd_ = nullptr;
        if (owner_) EnableWindow(owner_, TRUE);
        ReleaseIcons();
        return choice_;
    }

private:
    // Layout in DIPs: headline 18, reason / warning 46, list from 82 (34-DIP
    // rows inside a 1 px border), 20 below it, then the 64-DIP footer.
    static constexpr float kW = 440.0f;
    static constexpr float kPad = 24.0f;
    static constexpr float kListTop = 82.0f;
    static constexpr float kRowH = 34.0f;
    static constexpr float kFooterH = 64.0f;
    static constexpr size_t kMaxRows = 3;

    struct Item {
        std::wstring name;
        bool directory = false;
        bool sized = false;
        uint64_t bytes = 0;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<PermanentDeleteWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<PermanentDeleteWindow*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
    }

    // Names and sizes for the list; the counts only when the selection is
    // small enough to stat every item (a folder's size would need a walk).
    void Measure() {
        files_ = folders_ = 0;
        total_ = 0;
        const bool stat_all = info_.metadata.size() == info_.paths.size();
        totals_known_ = stat_all;
        for (size_t i = 0; i < info_.paths.size(); ++i) {
            if (!stat_all && i >= kMaxRows) break;
            Item item;
            item.name = LeafName(info_.paths[i]);
            if (item.name.empty()) item.name = info_.paths[i];
            if (i < info_.metadata.size() && info_.metadata[i].Valid()) {
                item.directory = info_.metadata[i].Directory();
                if (!item.directory) {
                    item.bytes = info_.metadata[i].bytes;
                    item.sized = true;
                }
            } else totals_known_ = false;
            item.directory ? ++folders_ : ++files_;
            total_ += item.bytes;
            if (items_.size() < kMaxRows) items_.push_back(std::move(item));
        }
    }

    std::wstring Headline() const {
        if (info_.paths.size() == 1 && !items_.empty())
            return l10n::Get(l10n::StringId::PermDeleteOneLead) + items_.front().name +
                   l10n::Get(l10n::StringId::PermDeleteOneEnd);
        return l10n::Get(l10n::StringId::PermDeleteManyLead) + pulse::format::GroupedInt(info_.paths.size()) +
               l10n::Get(l10n::StringId::PermDeleteManyEnd);
    }

    // Why there is no Recycle Bin here; empty when there is one.
    std::wstring Reason() const {
        if (!info_.no_recycle_bin) return {};
        using Reason = PermanentDeleteInfo::NoBinReason;
        std::wstring text = l10n::Get(info_.no_bin_reason == Reason::Disabled   ? l10n::StringId::RecycleBinOffForDrive
                                      : info_.no_bin_reason == Reason::TooLarge ? l10n::StringId::RecycleBinTooSmallForItem
                                                                                : l10n::StringId::NetworkLocationsAndRemovableDrivesHaveNoRecycleBin);
        while (!text.empty() && text.back() == L' ') text.pop_back();
        if (info_.no_bin_reason != Reason::Disabled) text += l10n::Get(l10n::StringId::PermDeleteCantUndo);
        return text;
    }

    // What the whole selection holds: "共 3.1 MB", or folders · files.
    std::wstring Counts() const {
        if (!totals_known_) return {};
        if (folders_ == 0) return l10n::Get(l10n::StringId::PermDeleteTotalLead) + pulse::format::ByteSize(total_);
        std::wstring counts = pulse::format::GroupedInt(folders_) + l10n::Get(l10n::StringId::Folders);
        if (files_) counts += L" \x00B7 " + pulse::format::GroupedInt(files_) + l10n::Get(l10n::StringId::PermDeleteFiles);
        return counts;
    }

    size_t MoreCount() const { return info_.paths.size() > items_.size() ? info_.paths.size() - items_.size() : 0; }
    size_t RowCount() const { return items_.size() + (MoreCount() ? 1 : 0); }
    float FooterTop() const { return kListTop + 2.0f + static_cast<float>(RowCount()) * kRowH +
        (Counts().empty() ? 20.0f : 42.0f); }
    float HeightDip() const { return FooterTop() + kFooterH; }

    D2D1_RECT_F CloseRect() const { return Rect(scale_, kW - kCaptionButtonWidth, 0, kCaptionButtonWidth, kDialogTitleBarHeight); }
    // 0 改为移到回收站 (left, flush with the text after its padding), 1 cancel, 2 delete.
    D2D1_RECT_F ButtonRect(int which) const {
        const float h = painter_.MeasureButtonHeight();
        const float top = (FooterTop() + kFooterH * 0.5f) * scale_ - h * 0.5f;
        auto width = [&](l10n::StringId id) {
            return (std::max)(painter_.MeasureButtonWidth(l10n::Get(id)), ScaleDip(scale_, 80.0f));
        };
        if (which == 0) {
            const float left = (kPad - 12.0f) * scale_;
            return D2D1::RectF(left, top, left + width(l10n::StringId::PermDeleteSwitchToBin), top + h);
        }
        const float right = (kW - kPad) * scale_;
        const float delete_w = width(l10n::StringId::PermanentDelete);
        if (which == 2) return D2D1::RectF(right - delete_w, top, right, top + h);
        const float cancel_right = right - delete_w - ScaleDip(scale_, 8.0f);
        return D2D1::RectF(cancel_right - width(l10n::StringId::Cancel), top, cancel_right, top + h);
    }

    // Focus order: [recycle,] cancel, delete. Delete starts focused (Enter).
    int FocusCount() const { return info_.offer_recycle ? 3 : 2; }
    int FocusTarget(int focus) const { return info_.offer_recycle ? focus : focus + 1; } // 0 bin, 1 cancel, 2 delete

    int Hit(float x, float y) const {
        if (pulse::ui::ContainsRect(CloseRect(), x, y)) return 4;
        if (pulse::ui::ContainsRect(ButtonRect(2), x, y)) return 3;
        if (pulse::ui::ContainsRect(ButtonRect(1), x, y)) return 2;
        if (info_.offer_recycle && pulse::ui::ContainsRect(ButtonRect(0), x, y)) return 1;
        return 0;
    }

    void Complete(PermanentDeleteChoice choice) {
        choice_ = choice;
        done_ = true;
        if (hwnd_) { HideComposedDialog(hwnd_, owner_); DestroyWindow(hwnd_); }
    }

    void Activate(int target) {
        if (target == 0) Complete(PermanentDeleteChoice::Recycle);
        else if (target == 2) Complete(PermanentDeleteChoice::Delete);
        else Complete(PermanentDeleteChoice::Cancel);
    }

    void CreateFormats() {
        auto* factory = compositor_.DwriteFactory();
        auto make = [&](ComPtr<IDWriteTextFormat>& out, typography::FontRole role, float size, DWRITE_FONT_WEIGHT weight) {
            out.reset();
            if (!factory) return;
            typography::TextFormatSpec spec;
            spec.role = role;
            spec.size = size * scale_;
            spec.weight = weight;
            if (FAILED(typography::CreateTextFormat(factory, spec, &out)) || !out.get()) return;
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        };
        make(head_format_, typography::FontRole::Display, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(sub_format_, typography::FontRole::Text, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
        make(meta_format_, typography::FontRole::Text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    }

    void ReleaseIcons() {
        for (HICON& icon : icons_) {
            if (icon) DestroyIcon(icon);
            icon = nullptr;
        }
    }

    ID2D1Bitmap* IconBitmap(size_t index) {
        if (!icon_bitmaps_[index].get()) icon_bitmaps_[index] = BitmapFromIcon(compositor_.Dc(), wic_, icons_[index]);
        return icon_bitmaps_[index].get();
    }

    void Render() {
        if (compositor_.NeedsRecovery()) {
            if (!compositor_.Recover()) return;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            CreateFormats();
            for (auto& bitmap : icon_bitmaps_) bitmap.reset();
        }
        auto* dc = compositor_.Dc();
        if (!dc) return;
        if (!head_format_.get()) CreateFormats();
        const float s = scale_;
        const bool high_contrast = IsHighContrast();
        Theme theme = high_contrast ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
        pulse::ui::BeginSurface(compositor_, painter_, theme, dark_, high_contrast, backdrop_enabled_, s);
        const bool eff_dark = high_contrast ? dark_ : (0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b < 0.5f);
        const D2D1_COLOR_F warn = high_contrast ? theme.danger : ThemePackColorOr("danger", eff_dark, eff_dark ? HexColor(0xFF99A4) : HexColor(0xC42B1C));
        const D2D1_COLOR_F stroke = high_contrast ? theme.text
            : eff_dark ? HexColor(0xFFFFFF, 0.0698f) : HexColor(0x000000, 0.0578f);

        fluent::ControlState close_state{};
        close_state.hovered = hover_ == 4;
        close_state.pressed = pressed_ == 4;
        painter_.DrawTitleBarButton(CloseRect(), fluent::TitleBarButtonRole::Close, {}, close_state);

        DrawEllipsizedText(compositor_, head_format_.get(), Rect(s, kPad, 18, kW - kPad - 64, 24), Headline(),
                           theme.text);
        const std::wstring reason = Reason();
        DrawStatusIcon(dc, StatusIcon::Warning, kPad, 48, s, warn, dark_ && !high_contrast);
        DrawEllipsizedText(compositor_, sub_format_.get(), Rect(s, kPad + 24, 46, kW - kPad * 2 - 24, 20),
                           reason.empty() ? l10n::Get(l10n::StringId::PermDeleteWarn) : reason, warn);

        // The list: a 1 px border, 34-DIP rows split by dividers.
        const size_t rows = RowCount();
        const float list_h = 2.0f + static_cast<float>(rows) * kRowH;
        const auto box = Rect(s, kPad, kListTop, kW - kPad * 2, list_h);
        const float half = 0.5f;
        painter_.StrokeRoundedRect(D2D1::RectF(box.left + half, box.top + half, box.right - half, box.bottom - half),
                                   ScaleDip(s, 6.0f), stroke, 1.0f);
        const float x0 = kPad + 1.0f + 12.0f;
        const float x1 = kW - kPad - 1.0f - 12.0f;
        for (size_t i = 0; i < rows; ++i) {
            const float y = kListTop + 1.0f + static_cast<float>(i) * kRowH;
            if (i > 0) {
                const float line = std::round(y * s);
                painter_.FillRoundedRect(D2D1::RectF(box.left + 1.0f, line, box.right - 1.0f, line + 1.0f), 0,
                                         theme.stroke_divider);
            }
            if (i >= items_.size()) {
                const std::wstring more = l10n::Get(l10n::StringId::PermDeleteMoreLead) +
                    pulse::format::GroupedInt(MoreCount()) + l10n::Get(l10n::StringId::PermDeleteMoreEnd);
                const float more_w = TextWidth(compositor_.DwriteFactory(), meta_format_.get(), more) / s;
                painter_.DrawText(more, Rect(s, x0, y, more_w + 2, kRowH), meta_format_.get(), theme.text_secondary);
                continue;
            }
            const Item& item = items_[i];
            const auto icon = Rect(s, x0, y + 9, 16, 16);
            if (ID2D1Bitmap* bitmap = IconBitmap(i))
                dc->DrawBitmap(bitmap, icon, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            else
                DrawPageIcon(dc, icon.left, icon.top, s * 0.5f);
            const std::wstring size = item.directory ? l10n::Get(l10n::StringId::Folder)
                                    : item.sized ? pulse::format::ByteSize(item.bytes) : std::wstring();
            const float size_w = size.empty() ? 0.0f : TextWidth(compositor_.DwriteFactory(), meta_format_.get(), size) / s;
            DrawEllipsizedText(compositor_, sub_format_.get(),
                               Rect(s, x0 + 26, y, x1 - x0 - 26 - (size.empty() ? 0.0f : size_w + 12), kRowH),
                               item.name, theme.text);
            if (!size.empty())
                painter_.DrawText(size, Rect(s, x1 - size_w - 1, y, size_w + 2, kRowH), meta_format_.get(),
                                  theme.text_secondary);
        }

        const std::wstring total = Counts();
        if (!total.empty())
            DrawEllipsizedText(compositor_, meta_format_.get(),
                               Rect(s, kPad, kListTop + list_h + 8, kW - kPad * 2, 20),
                               total, theme.text_secondary);

        // Footer: the band all the file-operation dialogs share.
        RECT client{};
        GetClientRect(hwnd_, &client);
        const float footer = FooterTop() * s;
        painter_.FillRoundedRect(D2D1::RectF(0, footer, static_cast<float>(client.right), static_cast<float>(client.bottom)), 0,
                                 OpFooter(hwnd_, backdrop_enabled_, dark_));
        painter_.FillRoundedRect(D2D1::RectF(0, footer, static_cast<float>(client.right), footer + 1.0f), 0, theme.stroke_divider);
        const int focus_target = keyboard_focus_ ? FocusTarget(focus_) : -1;
        auto state = [&](int hit, int target) {
            fluent::ControlState st{};
            st.hovered = hover_ == hit;
            st.pressed = pressed_ == hit;
            st.focused = focus_target == target;
            st.keyboard_focus = st.focused;
            return st;
        };
        if (info_.offer_recycle)
            painter_.DrawButton({ ButtonRect(0), l10n::Get(l10n::StringId::PermDeleteSwitchToBin), {},
                                  fluent::ButtonKind::Transparent, state(1, 0) });
        painter_.DrawButton({ ButtonRect(1), l10n::Get(l10n::StringId::Cancel), {}, fluent::ButtonKind::Standard,
                              state(2, 1) });
        painter_.DrawButton({ ButtonRect(2), l10n::Get(l10n::StringId::PermanentDelete), {},
                              fluent::ButtonKind::Danger, state(3, 2) });
        pulse::ui::EndSurface(compositor_);
    }

    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_CREATE:
            scale_ = static_cast<float>(pulse::compat::WindowDpi(hwnd_)) / 96.0f;
            backdrop_enabled_ = pulse::ui::ApplyBackdrop(hwnd_, dark_);
            if (!compositor_.Init(hwnd_)) return -1;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            CreateFormats();
            ImmAssociateContextEx(hwnd_, nullptr, 0);
            focus_ = FocusCount() - 2; // Cancel, with or without the Recycle alternative
            keyboard_focus_ = true;
            return 0;
        case WM_NCCALCSIZE:
            return 0;
        case WM_NCHITTEST: {
            const LRESULT hit = pulse::ui::BorderlessHitTest(hwnd_, lparam, kDialogTitleBarHeight * scale_, CloseRect());
            return hit >= HTLEFT && hit <= HTBOTTOMRIGHT ? HTCLIENT : hit;
        }
        case WM_SIZE:
            if (compositor_.Dc()) compositor_.Resize(LOWORD(lparam), HIWORD(lparam));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_MOVE:
            compositor_.UpdateTextRenderingParams(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
            return 0;
        case WM_DPICHANGED: {
            scale_ = HIWORD(wparam) / 96.0f;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetScale(scale_);
            CreateFormats();
            const RECT next = pulse::ui::placement::DpiChangedRect(
                *reinterpret_cast<RECT*>(lparam), kW, HeightDip(), HIWORD(wparam));
            SetWindowPos(hwnd_, nullptr, next.left, next.top, next.right - next.left, next.bottom - next.top,
                         SWP_NOZORDER | SWP_NOOWNERZORDER);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const int next = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            if (next != hover_) { hover_ = next; InvalidateRect(hwnd_, nullptr, FALSE); }
            TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            hover_ = 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            pressed_ = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            const int hit = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            const int pressed = pressed_;
            pressed_ = 0;
            ReleaseCapture();
            if (hit == pressed && hit != 0) {
                if (hit == 1) Complete(PermanentDeleteChoice::Recycle);
                else if (hit == 3) Complete(PermanentDeleteChoice::Delete);
                else Complete(PermanentDeleteChoice::Cancel);
                return 0;
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wparam) != WA_INACTIVE) SetFocus(hwnd_);
            return 0;
        case WM_SYSKEYDOWN:
            if (!(lparam & (1 << 29)) && wparam != VK_F10) return Handle(WM_KEYDOWN, wparam, lparam);
            break;
        case WM_KEYDOWN:
            if (wparam == VK_PROCESSKEY) {
                const UINT vk = ImmGetVirtualKey(hwnd_);
                if (vk && vk != VK_PROCESSKEY) wparam = vk;
            }
            if (wparam == VK_ESCAPE) { Complete(PermanentDeleteChoice::Cancel); return 0; }
            if (wparam == VK_RETURN || wparam == VK_SPACE) {
                if (!(lparam & (1LL << 30))) Activate(FocusTarget(focus_));
                return 0;
            }
            if (wparam == VK_TAB || wparam == VK_LEFT || wparam == VK_RIGHT) {
                const bool back = wparam == VK_LEFT || (wparam == VK_TAB && GetKeyState(VK_SHIFT) < 0);
                focus_ = (focus_ + (back ? FocusCount() - 1 : 1)) % FocusCount();
                keyboard_focus_ = true;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_CLOSE:
            Complete(PermanentDeleteChoice::Cancel);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd_, &paint);
            Render();
            EndPaint(hwnd_, &paint);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            compositor_.Shutdown();
            done_ = true;
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Compositor compositor_;
    fluent::Painter painter_{ &compositor_ };
    PermanentDeleteInfo info_;
    std::vector<Item> items_;
    size_t files_ = 0;
    size_t folders_ = 0;
    uint64_t total_ = 0;
    bool totals_known_ = false;
    PermanentDeleteChoice choice_ = PermanentDeleteChoice::Cancel;
    D2D1_COLOR_F accent_ = HexColor(0x0078D4);
    float scale_ = 1.0f;
    bool dark_ = false;
    bool backdrop_enabled_ = false;
    bool done_ = false;
    bool keyboard_focus_ = false;
    int hover_ = 0;
    int pressed_ = 0;
    int focus_ = 0;
    ComPtr<IDWriteTextFormat> head_format_;
    ComPtr<IDWriteTextFormat> sub_format_;
    ComPtr<IDWriteTextFormat> meta_format_;
    HICON icons_[kMaxRows] = {};
    ComPtr<ID2D1Bitmap> icon_bitmaps_[kMaxRows];
    ComPtr<IWICImagingFactory> wic_;
};

// File in use: 460 DIP. The programs
// holding the item, each with its own icon (切换到程序 when it has a window).
// The dialog watches the programs and the file and continues on its own once
// the file is free, so retrying is only a 立即重试 link on the waiting line;
// the buttons are 跳过此项 · 结束进程并重试 (when every owner may be ended) ·
// 取消.
class LockedItemWindow {
public:
    LockedItemChoice Show(HWND owner, const LockedItemInfo& info, bool dark, D2D1_COLOR_F accent) {
        owner_ = owner;
        info_ = info;
        dark_ = dark;
        accent_ = accent;
        scale_ = static_cast<float>(pulse::compat::WindowDpi(owner)) / 96.0f;
        gone_.assign(info_.owners.size(), false);
        windows_.assign(info_.owners.size(), nullptr);
        icons_.assign(info_.owners.size(), nullptr);
        bitmaps_.resize(info_.owners.size());
        LoadIcons();
        FindOwnerWindows();
        focus_ = DefaultFocus();
        opened_ = GetTickCount64();

        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = WndProc;
        wc.lpszClassName = kLockedClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!GetClassInfoExW(wc.hInstance, kLockedClass, &wc)) RegisterClassExW(&wc);

        const int width = static_cast<int>(kW * scale_);
        const int height = static_cast<int>(HeightDip() * scale_);
        const POINT origin = pulse::ui::OwnedWindowOrigin(owner, width, height);
        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kLockedClass,
            l10n::Get(l10n::StringId::LockedItemTitle).c_str(), WS_POPUP | WS_THICKFRAME | WS_SYSMENU,
            origin.x, origin.y, width, height, owner, nullptr, wc.hInstance, this);
        if (hwnd_) {
            const UINT placed_dpi = pulse::ui::CenterOwnedWindowDip(hwnd_, owner_, kW, HeightDip());
            SettleWindowDpi(hwnd_, owner_, scale_, placed_dpi);
            if (owner_) EnableWindow(owner_, FALSE);
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            SetFocus(hwnd_);
            StartWatcher();
            SetTimer(hwnd_, kPingTimer, 50, nullptr);
            MSG message{};
            while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (IsWindow(hwnd_)) { HideComposedDialog(hwnd_, owner_); DestroyWindow(hwnd_); }
            hwnd_ = nullptr;
            if (owner_) EnableWindow(owner_, TRUE);
        }
        StopWatcher();
        for (HICON icon : icons_) if (icon) DestroyIcon(icon);
        return choice_;
    }

private:
    static constexpr float kW = 460.0f;
    static constexpr float kPad = 24.0f;
    static constexpr float kListTop = 82.0f;
    static constexpr float kRowH = 56.0f;
    static constexpr float kMoreH = 34.0f;
    static constexpr size_t kMaxRows = 4;
    static constexpr UINT_PTR kPingTimer = 4;
    static constexpr UINT kWatchMessage = WM_APP + 41;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<LockedItemWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<LockedItemWindow*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        return self ? self->Handle(message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
    }

    // ---- layout (DIP) ----------------------------------------------------
    // Headline 18, sub 46, the programs from 82 (56-DIP rows in a 1 px
    // border), the waiting line 12 below, 20 more, then the 64-DIP footer.
    size_t Rows() const { return (std::min)(info_.owners.size(), kMaxRows); }
    bool HasMore() const { return info_.owners.size() > kMaxRows; }
    float ListH() const {
        return 2.0f + static_cast<float>((std::max)(Rows(), static_cast<size_t>(1))) * kRowH + (HasMore() ? kMoreH : 0.0f);
    }
    float WaitTop() const { return kListTop + ListH() + 12.0f; }
    float FooterTop() const { return WaitTop() + 20.0f + 20.0f; }
    float HeightDip() const { return FooterTop() + 64.0f; }
    D2D1_RECT_F CloseRect() const { return Rect(scale_, kW - kCaptionButtonWidth, 0, kCaptionButtonWidth, kDialogTitleBarHeight); }
    float ButtonTop() const { return (FooterTop() + 32.0f) * scale_ - painter_.MeasureButtonHeight() * 0.5f; }
    float ButtonW(l10n::StringId id) const {
        return (std::max)(painter_.MeasureButtonWidth(l10n::Get(id)), ScaleDip(scale_, 80.0f));
    }
    D2D1_RECT_F CancelRect() const {
        const float right = (kW - kPad) * scale_, top = ButtonTop();
        return D2D1::RectF(right - ButtonW(l10n::StringId::Cancel), top, right, top + painter_.MeasureButtonHeight());
    }
    D2D1_RECT_F EndRect() const {
        const float right = CancelRect().left - ScaleDip(scale_, 8.0f), top = ButtonTop();
        return D2D1::RectF(right - ButtonW(l10n::StringId::LockedItemEndRetry), top, right,
                           top + painter_.MeasureButtonHeight());
    }
    D2D1_RECT_F SkipRect() const {
        const float left = (kPad - 12.0f) * scale_, top = ButtonTop();
        return D2D1::RectF(left, top, left + ButtonW(l10n::StringId::LockSkip), top + painter_.MeasureButtonHeight());
    }
    float LinkW(l10n::StringId id) const {
        return TextWidth(compositor_.DwriteFactory(), link_format_.get(), l10n::Get(id)) / scale_ + 2.0f;
    }
    D2D1_RECT_F RetryRect() const {
        const float w = LinkW(l10n::StringId::LockRetryNow);
        return Rect(scale_, kW - kPad - w, WaitTop(), w, 20);
    }
    D2D1_RECT_F SwitchRect(size_t row) const {
        const float w = LinkW(l10n::StringId::LockSwitchTo);
        return Rect(scale_, kW - kPad - 13 - w, kListTop + 1 + static_cast<float>(row) * kRowH + 18, w, 20);
    }

    // Focus order follows the reading order: 立即重试, [跳过此项,]
    // [结束进程并重试,] 取消. Ending processes loses unsaved work, so Enter
    // cancels by default when it is offered; otherwise Enter retries.
    std::vector<int> FocusOrder() const { // 0 skip, 1 retry, 2 end, 3 cancel
        std::vector<int> order;
        if (!released_) order.push_back(1);
        if (info_.can_skip) order.push_back(0);
        if (info_.can_end) order.push_back(2);
        order.push_back(3);
        return order;
    }
    int DefaultFocus() const { return info_.can_end ? 3 : 1; }
    void MoveFocus(bool back) {
        const std::vector<int> order = FocusOrder();
        size_t at = 0;
        while (at < order.size() && order[at] != focus_) ++at;
        if (at == order.size()) at = order.size() - 1;
        at = (at + (back ? order.size() - 1 : 1)) % order.size();
        focus_ = order[at];
    }

    int Hit(float x, float y) const {
        if (pulse::ui::ContainsRect(CloseRect(), x, y)) return 4;
        if (pulse::ui::ContainsRect(CancelRect(), x, y)) return 2;
        if (info_.can_end && pulse::ui::ContainsRect(EndRect(), x, y)) return 3;
        if (info_.can_skip && pulse::ui::ContainsRect(SkipRect(), x, y)) return 1;
        if (!released_ && pulse::ui::ContainsRect(RetryRect(), x, y)) return 5;
        for (size_t i = 0; i < Rows(); ++i)
            if (windows_[i] && !gone_[i] && pulse::ui::ContainsRect(SwitchRect(i), x, y)) return 10 + static_cast<int>(i);
        return 0;
    }

    void Complete(LockedItemChoice choice) {
        choice_ = choice;
        done_ = true;
        if (hwnd_) { HideComposedDialog(hwnd_, owner_); DestroyWindow(hwnd_); }
    }

    void Activate(int target) {
        if (target == 0) Complete(LockedItemChoice::Skip);
        else if (target == 1) Complete(LockedItemChoice::Retry);
        else if (target == 2 && info_.can_end) Complete(LockedItemChoice::EndAndRetry);
        else Complete(LockedItemChoice::Cancel);
    }

    // ---- owners -----------------------------------------------------------
    struct FindWindowContext { DWORD pid; HWND found; };
    static BOOL CALLBACK FindOwnerWindow(HWND hwnd, LPARAM param) {
        auto* context = reinterpret_cast<FindWindowContext*>(param);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != context->pid || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
        if (GetWindowTextLengthW(hwnd) == 0) return TRUE;
        context->found = hwnd;
        return FALSE;
    }

    void FindOwnerWindows() {
        for (size_t i = 0; i < info_.owners.size(); ++i) {
            FindWindowContext context{ info_.owners[i].pid, nullptr };
            if (!gone_[i] && context.pid) EnumWindows(FindOwnerWindow, reinterpret_cast<LPARAM>(&context));
            windows_[i] = context.found;
        }
    }

    void SwitchTo(size_t index) {
        HWND target = index < windows_.size() ? windows_[index] : nullptr;
        if (!target || !IsWindow(target)) return;
        if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
        AllowSetForegroundWindow(info_.owners[index].pid);
        SetForegroundWindow(target);
    }

    void LoadIcons() {
        const int size = static_cast<int>(std::lround(24.0f * scale_));
        for (auto& bitmap : bitmaps_) bitmap.reset();
        for (HICON& icon : icons_) {
            if (icon) DestroyIcon(icon);
            icon = nullptr;
        }
        FindOwnerWindows();
        for (size_t i = 0; i < info_.owners.size() && i < kMaxRows; ++i) {
            // Window icons can differ from the executable (hosted applications).
            // These handles are borrowed; retain only a private, DPI-sized copy.
            if (HWND window = windows_[i]) {
                for (const WPARAM kind : { WPARAM(ICON_BIG), WPARAM(ICON_SMALL2) }) {
                    DWORD_PTR result = 0;
                    if (SendMessageTimeoutW(window, WM_GETICON, kind,
                                            static_cast<LPARAM>(std::lround(96.0f * scale_)),
                                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 100, &result) && result)
                        icons_[i] = static_cast<HICON>(CopyImage(reinterpret_cast<HICON>(result),
                                                                IMAGE_ICON, size, size, 0));
                    if (icons_[i]) break;
                }
                if (!icons_[i]) {
                    HICON borrowed = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICON));
                    if (!borrowed) borrowed = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICONSM));
                    if (borrowed) icons_[i] = static_cast<HICON>(CopyImage(borrowed, IMAGE_ICON, size, size, 0));
                }
            }
            if (icons_[i]) continue;
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, info_.owners[i].pid);
            if (!process) continue;
            wchar_t image[32768]{};
            DWORD length = ARRAYSIZE(image);
            if (QueryFullProcessImageNameW(process, 0, image, &length)) {
                HICON icon = nullptr;
                UINT id = 0;
                if (PrivateExtractIconsW(image, 0, size, size, &icon, &id, 1, 0) == 1 && icon) icons_[i] = icon;
                else if (icon) DestroyIcon(icon);
            }
            CloseHandle(process);
        }
        // Programs without an icon of their own (console tools, ended
        // processes) get the shell's generic application icon.
        for (size_t i = 0; i < info_.owners.size() && i < kMaxRows; ++i)
            if (!icons_[i]) icons_[i] = ShellTypeIcon(L"program.exe", false, 24.0f * scale_);
    }

    ID2D1Bitmap* IconBitmap(size_t index) {
        if (index >= icons_.size() || !icons_[index]) return nullptr;
        if (!bitmaps_[index].get()) bitmaps_[index] = BitmapFromIcon(compositor_.Dc(), wic_, icons_[index]);
        return bitmaps_[index].get();
    }

    // ---- watching ---------------------------------------------------------
    // Owner badges reflect process lifetime. Automatic retry also needs
    // consecutive successful probes for this operation on the worker.
    static bool OwnerGone(const ops::LockOwner& owner) {
        HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.pid);
        if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
        bool gone = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
        if (!gone && (owner.start_time.dwLowDateTime | owner.start_time.dwHighDateTime)) {
            FILETIME created{}, exited{}, kernel{}, user{};
            if (GetProcessTimes(process, &created, &exited, &kernel, &user))
                gone = CompareFileTime(&created, &owner.start_time) != 0; // the PID was reused
        }
        CloseHandle(process);
        return gone;
    }

    static bool ItemFree(const std::wstring& path, ops::OpType type) {
        // An executable image may allow exclusive reads while Windows still
        // rejects disposition. This probe alone never proves an owner exited.
        const DWORD access = type == ops::OpType::Copy ? GENERIC_READ : DELETE;
        HANDLE file = CreateFileW(path.c_str(), access, 0, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        CloseHandle(file);
        return true;
    }

    void StartWatcher() {
        stop_ = false;
        const HWND target = hwnd_;
        const std::vector<ops::LockOwner> owners = info_.owners;
        const std::wstring path = info_.path;
        watcher_ = std::thread([this, target, owners, path, type = info_.type] {
            unsigned ready_samples = 0;
            while (!stop_.load()) {
                uint64_t mask = 0;
                bool all_gone = !owners.empty();
                for (size_t i = 0; i < owners.size(); ++i) {
                    const bool gone = OwnerGone(owners[i]);
                    if (gone && i < 64) mask |= 1ull << i;
                    all_gone = all_gone && gone;
                }
                const bool ready = all_gone && !path.empty() && ItemFree(path, type);
                ready_samples = ready ? ready_samples + 1 : 0;
                watch_mask_.store(mask);
                ready_samples_.store(ready_samples);
                PostMessageW(target, kWatchMessage, 0, 0);
                for (int slice = 0; slice < 10 && !stop_.load(); ++slice) Sleep(50);
            }
        });
    }

    void StopWatcher() {
        stop_ = true;
        if (watcher_.joinable()) watcher_.join();
    }

    void OnWatch() {
        const uint64_t mask = watch_mask_.load();
        const unsigned samples = ready_samples_.load();
        bool changed = false;
        for (size_t i = 0; i < gone_.size() && i < 64; ++i) {
            const bool gone = (mask >> i) & 1u;
            if (gone && !gone_[i]) { gone_[i] = true; changed = true; }
        }
        if (changed) FindOwnerWindows();
        if (released_ != (samples >= 2)) {
            released_ = samples >= 2;
            released_at_ = GetTickCount64();
            if (released_ && focus_ == 1) focus_ = FocusOrder().front();
            changed = true;
        }
        // Only a fresh worker observation may complete the countdown. A new
        // lock or a missing item resets the wait, even if the UI was busy.
        if (samples >= 4 && GetTickCount64() - released_at_ >= 900) {
            Complete(LockedItemChoice::Retry);
            return;
        }
        if (changed) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // ---- drawing ----------------------------------------------------------
    void CreateFormats() {
        auto* factory = compositor_.DwriteFactory();
        auto make = [&](ComPtr<IDWriteTextFormat>& out, typography::FontRole role, float size, DWRITE_FONT_WEIGHT weight) {
            out.reset();
            if (!factory) return;
            typography::TextFormatSpec spec;
            spec.role = role;
            spec.size = size * scale_;
            spec.weight = weight;
            if (FAILED(typography::CreateTextFormat(factory, spec, &out)) || !out.get()) return;
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        };
        make(head_format_, typography::FontRole::Display, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        make(sub_format_, typography::FontRole::Text, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
        make(name_format_, typography::FontRole::Text, 14.0f, DWRITE_FONT_WEIGHT_NORMAL);
        make(meta_format_, typography::FontRole::Text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
        make(link_format_, typography::FontRole::Text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    }

    std::wstring Verb() const {
        switch (info_.type) {
        case ops::OpType::RealDelete: return l10n::Get(l10n::StringId::LockVerbDelete);
        case ops::OpType::Move: return l10n::Get(l10n::StringId::LockVerbMove);
        case ops::OpType::Copy: return l10n::Get(l10n::StringId::LockVerbCopy);
        case ops::OpType::Rename:
        case ops::OpType::BatchRename: return l10n::Get(l10n::StringId::LockVerbRename);
        default: return l10n::Get(l10n::StringId::LockVerbRecycle);
        }
    }

    // A text link: accent text, underlined while hovered, a focus ring after
    // keyboard use.
    void DrawLink(const std::wstring& text, const D2D1_RECT_F& r, bool hovered, bool focused, D2D1_COLOR_F color,
                  const Theme& theme) {
        painter_.DrawText(text, r, link_format_.get(), color);
        const float s = scale_;
        if (hovered) {
            const float y = std::round((r.top + r.bottom) * 0.5f + ScaleDip(s, 7.0f));
            painter_.FillRoundedRect(D2D1::RectF(r.left, y, r.right - ScaleDip(s, 2.0f), y + (std::max)(1.0f, std::round(s))), 0,
                                     color);
        }
        if (focused) {
            const float g = ScaleDip(s, 3.0f);
            painter_.StrokeRoundedRect(D2D1::RectF(r.left - g, r.top - ScaleDip(s, 1.0f), r.right + g, r.bottom + ScaleDip(s, 1.0f)),
                                       ScaleDip(s, 4.0f), theme.text, ScaleDip(s, 2.0f));
        }
    }

    void Render() {
        if (compositor_.NeedsRecovery()) {
            if (!compositor_.Recover()) return;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            CreateFormats();
            for (auto& bitmap : bitmaps_) bitmap.reset();
        }
        if (!compositor_.Dc()) return;
        if (!head_format_.get()) CreateFormats();
        auto* dc = compositor_.Dc();
        const float s = scale_;
        const bool high_contrast = IsHighContrast();
        Theme theme = high_contrast ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
        pulse::ui::BeginSurface(compositor_, painter_, theme, dark_, high_contrast, backdrop_enabled_, s);
        const bool eff_dark = high_contrast ? dark_ : (0.2126f * theme.bg.r + 0.7152f * theme.bg.g + 0.0722f * theme.bg.b < 0.5f);
        auto mix = [](D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
            return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a);
        };
        const D2D1_COLOR_F accent = high_contrast ? theme.accent
            : eff_dark ? mix(theme.accent, HexColor(0xFFFFFF), 0.28f) : theme.accent;
        const D2D1_COLOR_F link = high_contrast ? theme.accent
            : eff_dark ? mix(theme.accent, HexColor(0xFFFFFF), 0.45f) : mix(theme.accent, HexColor(0x000000), 0.2f);
        const D2D1_COLOR_F ok = high_contrast ? theme.accent : ThemePackColorOr("success", eff_dark, eff_dark ? HexColor(0x6CCB5F) : HexColor(0x0F7B0F));
        const D2D1_COLOR_F track = high_contrast ? WithAlpha(theme.text, 0.12f)
            : eff_dark ? HexColor(0xFFFFFF, 0.06f) : HexColor(0x000000, 0.045f);
        const bool keyboard = keyboard_focus_;

        fluent::ControlState close_state{};
        close_state.hovered = hover_ == 4;
        close_state.pressed = pressed_ == 4;
        painter_.DrawTitleBarButton(CloseRect(), fluent::TitleBarButtonRole::Close, {}, close_state);

        const std::wstring leaf = LeafName(info_.path);
        DrawEllipsizedText(compositor_, head_format_.get(), Rect(s, kPad, 18, kW - kPad - 64, 24),
                           l10n::Get(l10n::StringId::LockSubLead) + leaf + l10n::Get(l10n::StringId::LockInUseEnd),
                           theme.text);
        DrawEllipsizedText(compositor_, sub_format_.get(), Rect(s, kPad, 46, kW - kPad * 2, 20),
                           l10n::Get(l10n::StringId::LockCloseLead) + Verb() + l10n::Get(l10n::StringId::LockCloseEnd),
                           theme.text_secondary);

        // Program cards use the same soft surface as the HTML's owner rows.
        const auto box = Rect(s, kPad, kListTop, kW - kPad * 2, ListH());
        const float x0 = kPad + 13.0f;
        const float x1 = kW - kPad - 13.0f;
        auto divider = [&](float y) {
            const float line = std::round(y * s);
            painter_.FillRoundedRect(D2D1::RectF(box.left + 1.0f, line, box.right - 1.0f, line + 1.0f), 0, theme.stroke_divider);
        };
        for (size_t i = 0; i < Rows(); ++i) {
            const ops::LockOwner& owner = info_.owners[i];
            const float y = kListTop + 1.0f + static_cast<float>(i) * kRowH;
            painter_.FillRoundedRect(Rect(s, kPad, y, kW - kPad * 2, kRowH - 4.0f), ScaleDip(s, 6.0f),
                                     WithAlpha(theme.text, dark_ ? 0.08f : 0.04f));
            const auto icon = Rect(s, x0, y + 16, 24, 24);
            if (ID2D1Bitmap* bitmap = IconBitmap(i))
                dc->DrawBitmap(bitmap, icon, gone_[i] ? 0.55f : 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            else
                DrawPageIcon(dc, icon.left, icon.top, s * 0.75f);

            std::wstring right_text;
            float right_w = 0.0f;
            if (gone_[i]) {
                right_text = l10n::Get(l10n::StringId::LockClosed);
                right_w = TextWidth(compositor_.DwriteFactory(), meta_format_.get(), right_text) / s + 2.0f;
                painter_.DrawText(right_text, Rect(s, x1 - right_w, y, right_w, kRowH), meta_format_.get(), ok);
            } else if (windows_[i]) {
                const auto r = SwitchRect(i);
                right_w = (r.right - r.left) / s;
                DrawLink(l10n::Get(l10n::StringId::LockSwitchTo), r, hover_ == 10 + static_cast<int>(i), false, link, theme);
            }
            const float text_w = x1 - (x0 + 36) - (right_w > 0 ? right_w + 12 : 0.0f);
            const std::wstring name = !owner.app_name.empty() ? owner.app_name
                                    : !owner.image_name.empty() ? owner.image_name : L"PID " + std::to_wstring(owner.pid);
            DrawEllipsizedText(compositor_, name_format_.get(), Rect(s, x0 + 36, y + 9, text_w, 20), name,
                               gone_[i] ? theme.text_secondary : theme.text);
            std::wstring meta = owner.image_name.empty() ? std::wstring() : owner.image_name + L" \x00B7 ";
            meta += L"PID " + std::to_wstring(owner.pid);
            DrawEllipsizedText(compositor_, meta_format_.get(), Rect(s, x0 + 36, y + 29, text_w, 18), meta,
                               theme.text_secondary);
        }
        if (HasMore()) {
            const float y = kListTop + 1.0f + static_cast<float>(Rows()) * kRowH;
            divider(y);
            painter_.DrawText(l10n::Get(l10n::StringId::LockMoreLead) +
                                  pulse::format::GroupedInt(info_.owners.size() - Rows()) +
                                  l10n::Get(l10n::StringId::LockMoreEnd),
                              Rect(s, x0, y, x1 - x0, kMoreH), meta_format_.get(), theme.text_secondary);
        }

        // Waiting: a spinning ring and 立即重试; a check once the file is free.
        const float wy = WaitTop();
        if (released_) {
            DrawStatusIcon(dc, StatusIcon::Ok, kPad, wy + 2, s, ok, dark_ && !high_contrast);
            painter_.DrawText(l10n::Get(l10n::StringId::LockReleased), Rect(s, kPad + 22, wy, kW - kPad * 2 - 22, 20),
                              meta_format_.get(), ok);
        } else {
            const D2D1_POINT_2F center = D2D1::Point2F(ScaleDip(s, kPad + 7.0f), ScaleDip(s, wy + 10.0f));
            const float radius = ScaleDip(s, 6.0f), width = ScaleDip(s, 2.0f);
            StrokeArc(dc, center, radius, 0.0f, 360.0f, track, width);
            const float turn = static_cast<float>((GetTickCount64() - opened_) % 900) / 900.0f * 360.0f;
            StrokeArc(dc, center, radius, turn - 45.0f, 90.0f, accent, width);
            const auto retry = RetryRect();
            painter_.DrawText(l10n::Get(l10n::StringId::LockWaiting),
                              Rect(s, kPad + 22, wy, (retry.left / s) - kPad - 22 - 8, 20), meta_format_.get(),
                              theme.text_secondary);
            DrawLink(l10n::Get(l10n::StringId::LockRetryNow), retry, hover_ == 5, keyboard && focus_ == 1, link, theme);
        }

        // Footer: the band all the file-operation dialogs share.
        RECT client{};
        GetClientRect(hwnd_, &client);
        const float footer = FooterTop() * s;
        painter_.FillRoundedRect(D2D1::RectF(0, footer, static_cast<float>(client.right), static_cast<float>(client.bottom)), 0,
                                 OpFooter(hwnd_, backdrop_enabled_, dark_));
        painter_.FillRoundedRect(D2D1::RectF(0, footer, static_cast<float>(client.right), footer + 1.0f), 0, theme.stroke_divider);
        auto state = [&](int hit, int target) {
            fluent::ControlState st{};
            st.hovered = hover_ == hit;
            st.pressed = pressed_ == hit;
            st.focused = keyboard && focus_ == target;
            st.keyboard_focus = st.focused;
            return st;
        };
        if (info_.can_skip)
            painter_.DrawButton({ SkipRect(), l10n::Get(l10n::StringId::LockSkip), {}, fluent::ButtonKind::Transparent,
                                  state(1, 0) });
        if (info_.can_end)
            painter_.DrawButton({ EndRect(), l10n::Get(l10n::StringId::LockedItemEndRetry), {},
                                  fluent::ButtonKind::Standard, state(3, 2) });
        painter_.DrawButton({ CancelRect(), l10n::Get(l10n::StringId::Cancel), {}, fluent::ButtonKind::Standard,
                              state(2, 3) });
        pulse::ui::EndSurface(compositor_);
    }

    LRESULT Handle(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_CREATE:
            scale_ = static_cast<float>(pulse::compat::WindowDpi(hwnd_)) / 96.0f;
            backdrop_enabled_ = pulse::ui::ApplyBackdrop(hwnd_, dark_);
            if (!compositor_.Init(hwnd_)) return -1;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetCompositor(&compositor_);
            painter_.SetScale(scale_);
            CreateFormats();
            ImmAssociateContextEx(hwnd_, nullptr, 0);
            return 0;
        case WM_NCCALCSIZE:
            return 0;
        case WM_NCHITTEST: {
            const LRESULT hit = pulse::ui::BorderlessHitTest(hwnd_, lparam, kDialogTitleBarHeight * scale_, CloseRect());
            return hit >= HTLEFT && hit <= HTBOTTOMRIGHT ? HTCLIENT : hit;
        }
        case WM_SIZE:
            if (compositor_.Dc()) compositor_.Resize(LOWORD(lparam), HIWORD(lparam));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_MOVE:
            compositor_.UpdateTextRenderingParams(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
            return 0;
        case WM_DPICHANGED: {
            scale_ = HIWORD(wparam) / 96.0f;
            compositor_.RecreateTextFormats(scale_);
            painter_.SetScale(scale_);
            CreateFormats();
            LoadIcons();
            const RECT next = pulse::ui::placement::DpiChangedRect(
                *reinterpret_cast<RECT*>(lparam), kW, HeightDip(), HIWORD(wparam));
            SetWindowPos(hwnd_, nullptr, next.left, next.top, next.right - next.left, next.bottom - next.top,
                         SWP_NOZORDER | SWP_NOOWNERZORDER);
            return 0;
        }
        case kWatchMessage:
            OnWatch();
            return 0;
        case WM_TIMER:
            if (wparam == kPingTimer) {
                // Only the ring animates.
                if (released_) return 0;
                RECT strip{ static_cast<LONG>((kPad - 2) * scale_), static_cast<LONG>((WaitTop() + 1) * scale_),
                            static_cast<LONG>((kPad + 17) * scale_), static_cast<LONG>((WaitTop() + 19) * scale_) };
                InvalidateRect(hwnd_, &strip, FALSE);
                return 0;
            }
            break;
        case WM_MOUSEMOVE: {
            const int next = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            if (next != hover_) { hover_ = next; InvalidateRect(hwnd_, nullptr, FALSE); }
            TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd_, 0 };
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            hover_ = 0;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            pressed_ = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            const int hit = Hit(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
            const int pressed = pressed_;
            pressed_ = 0;
            ReleaseCapture();
            if (hit == pressed && hit != 0) {
                if (hit >= 10) { SwitchTo(static_cast<size_t>(hit - 10)); InvalidateRect(hwnd_, nullptr, FALSE); return 0; }
                if (hit == 1) Activate(0);
                else if (hit == 5) Activate(1);
                else if (hit == 3) Activate(2);
                else Complete(LockedItemChoice::Cancel);
                return 0;
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wparam) != WA_INACTIVE) SetFocus(hwnd_);
            return 0;
        case WM_SYSKEYDOWN:
            if (!(lparam & (1 << 29)) && wparam != VK_F10) return Handle(WM_KEYDOWN, wparam, lparam);
            break;
        case WM_KEYDOWN:
            if (wparam == VK_PROCESSKEY) {
                const UINT vk = ImmGetVirtualKey(hwnd_);
                if (vk && vk != VK_PROCESSKEY) wparam = vk;
            }
            if (wparam == VK_ESCAPE) { Complete(LockedItemChoice::Cancel); return 0; }
            if (wparam == VK_RETURN || wparam == VK_SPACE) { Activate(focus_); return 0; }
            if (wparam == VK_TAB || wparam == VK_LEFT || wparam == VK_RIGHT) {
                MoveFocus(wparam == VK_LEFT || (wparam == VK_TAB && GetKeyState(VK_SHIFT) < 0));
                keyboard_focus_ = true;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_CLOSE:
            Complete(LockedItemChoice::Cancel);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd_, &paint);
            Render();
            EndPaint(hwnd_, &paint);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            KillTimer(hwnd_, kPingTimer);
            compositor_.Shutdown();
            done_ = true;
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Compositor compositor_;
    fluent::Painter painter_{ &compositor_ };
    LockedItemInfo info_;
    std::vector<bool> gone_;
    std::vector<HWND> windows_;
    std::vector<HICON> icons_;
    std::vector<ComPtr<ID2D1Bitmap>> bitmaps_;
    ComPtr<IWICImagingFactory> wic_;
    std::thread watcher_;
    std::atomic<bool> stop_{ false };
    std::atomic<uint64_t> watch_mask_{ 0 };
    std::atomic<unsigned> ready_samples_{ 0 };
    LockedItemChoice choice_ = LockedItemChoice::Cancel;
    D2D1_COLOR_F accent_ = HexColor(0x0078D4);
    float scale_ = 1.0f;
    bool dark_ = false;
    bool backdrop_enabled_ = false;
    bool done_ = false;
    bool released_ = false;
    ULONGLONG released_at_ = 0;
    ULONGLONG opened_ = 0;
    bool keyboard_focus_ = false;
    int hover_ = 0;
    int pressed_ = 0;
    int focus_ = 0;
    ComPtr<IDWriteTextFormat> head_format_;
    ComPtr<IDWriteTextFormat> sub_format_;
    ComPtr<IDWriteTextFormat> name_format_;
    ComPtr<IDWriteTextFormat> meta_format_;
    ComPtr<IDWriteTextFormat> link_format_;
};

} // namespace

FileOperationWindow::FileOperationWindow() : painter_(&compositor_) {}
FileOperationWindow::~FileOperationWindow() { Destroy(); }

bool FileOperationWindow::Create(HWND owner, FileOperationCallbacks callbacks) {
    if (hwnd_) return true;
    positioned_ = false;
    hover_ = pressed_ = 0;
    owner_ = owner;
    callbacks_ = std::move(callbacks);
    dark_ = ShouldUseDarkMode(ThemeMode::Auto);
    accent_ = GetAccentColor();

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = WndProc;
    wc.lpszClassName = kTransferClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    if (!GetClassInfoExW(wc.hInstance, kTransferClass, &wc)) RegisterClassExW(&wc);
    const UINT owner_dpi = pulse::compat::WindowDpi(owner_);
    const int width = MulDiv(static_cast<int>(kDlgW), owner_dpi, 96);
    const int height = MulDiv(static_cast<int>(kCollapsedH), owner_dpi, 96);
    // Born on the owner's monitor so WM_CREATE reads the DPI the size was
    // computed for (CW_USEDEFAULT puts it on the primary monitor).
    const POINT origin = pulse::ui::OwnedWindowOrigin(owner_, width, height);
    hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kTransferClass, l10n::Get(l10n::StringId::OpWindow).c_str(),
        WS_POPUP | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX,
        origin.x, origin.y, width, height, owner_, nullptr,
        wc.hInstance, this);
    if (hwnd_) {
        flight_.Prepare(owner_, width, height);
        frame_pump_ = std::make_unique<pulse::app::FramePump>();
        frame_pump_->Start(hwnd_, kProgressFrameMessage);
    }
    return hwnd_ != nullptr;
}

void FileOperationWindow::Destroy() {
    if (frame_pump_) {
        frame_pump_->Stop();
        frame_pump_.reset();
    }
    flight_.Shutdown();
    closing_ = opening_ = false;
    success_dismiss_at_ = 0;
    success_hiding_task_.reset();
    pending_locate_task_ = 0;
    if (hwnd_) { HideComposedDialog(hwnd_); DestroyWindow(hwnd_); }
    hwnd_ = nullptr;
}

void FileOperationWindow::SetTheme(bool dark, D2D1_COLOR_F accent) {
    dark_ = dark;
    accent_ = accent;
    if (hwnd_) {
        ApplyWindowTheme();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void FileOperationWindow::SetTaskStart(uint64_t task_id,
                                       std::chrono::steady_clock::time_point started) {
    if (task_id == 0 || task_id != status_.task_id) return;
    if (started.time_since_epoch().count() == 0) return;
    const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    const ULONGLONG now = GetTickCount64();
    if (age <= 0 || static_cast<ULONGLONG>(age) >= now) return;
    task_start_tick_ = now - static_cast<ULONGLONG>(age);
}

void FileOperationWindow::CreateCardFormats() {
    auto* factory = compositor_.DwriteFactory();
    auto make = [&](ComPtr<IDWriteTextFormat>& out, typography::FontRole role, float size,
                    DWRITE_FONT_WEIGHT weight) {
        out.reset();
        if (!factory) return;
        typography::TextFormatSpec spec;
        spec.role = role;
        spec.size = size * scale_;
        spec.weight = weight;
        if (FAILED(typography::CreateTextFormat(factory, spec, &out)) || !out.get()) return;
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    };
    make(pct_format_, typography::FontRole::Display, 40.0f, DWRITE_FONT_WEIGHT_LIGHT);
    make(unit_format_, typography::FontRole::Display, 18.0f, DWRITE_FONT_WEIGHT_NORMAL);
    make(title_format_, typography::FontRole::Text, 16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    make(speed_format_, typography::FontRole::Text, 15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    make(label_format_, typography::FontRole::Text, 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    make(value_format_, typography::FontRole::Text, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    make(chip_format_, typography::FontRole::Text, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    make(glyph_format_, typography::FontRole::Icon, 12.0f, DWRITE_FONT_WEIGHT_NORMAL);
    make(tile_glyph_format_, typography::FontRole::Icon, 18.0f, DWRITE_FONT_WEIGHT_NORMAL);
    mono_format_.reset();
    if (factory && SUCCEEDED(factory->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 12.0f * scale_, typography::LocaleName(), &mono_format_)) && mono_format_.get()) {
        mono_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        mono_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (glyph_format_.get()) glyph_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (tile_glyph_format_.get()) tile_glyph_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
}

namespace {
bool IsPartialFailure(const ops::OpStatus& status) {
    return !status.active && status.phase == ops::OpPhase::Failed && !TransferStoppedWithError(status) &&
           (status.type == ops::OpType::Copy || status.type == ops::OpType::Move ||
            status.type == ops::OpType::RecycleDelete || status.type == ops::OpType::RealDelete) &&
           status.failed_items > 0 && !status.failures.empty();
}

// "%s … %s" catalog text with grouped numbers.
std::wstring FormatCounts(l10n::StringId id, uint64_t first, uint64_t second = 0) {
    const std::wstring format = l10n::Get(id);
    const std::wstring a = pulse::format::GroupedInt(first);
    const std::wstring b = pulse::format::GroupedInt(second);
    wchar_t text[256];
    if (swprintf_s(text, format.c_str(), a.c_str(), b.c_str()) < 0) return a;
    return text;
}
}  // namespace

TransferFailureView FileOperationWindow::FailureView() const {
    TransferFailureView view;
    view.native_handoff = !status_.native_handoff_directory.empty() && callbacks_.open_native_folder &&
        ((!status_.active && status_.phase == ops::OpPhase::Failed) ||
         (status_.active && status_.authorization == ops::AuthorizationState::ActionRequired &&
          !status_.authorization_retrying && status_.phase != ops::OpPhase::Cancelling));
    view.can_open = !status_.destination_dir.empty() && callbacks_.open_folder != nullptr;
    view.can_retry_copy_remainder = status_.type == ops::OpType::Copy && TransferStoppedWithError(status_) &&
        callbacks_.can_retry_copy_remainder && callbacks_.retry_copy_remainder &&
        callbacks_.can_retry_copy_remainder(status_.task_id);
    if (!board_) return view;
    view.on = true;
    if (callbacks_.retry_failed)
        view.can_retry = std::any_of(board_->rows.begin(), board_->rows.end(), [](const FailureRow& row) {
            return row.state == FailureRow::State::Failed && row.failure.retryable;
        });
    return view;
}

bool FileOperationWindow::TracksRetry(uint64_t task_id) const {
    return board_ && task_id != 0 &&
           std::find(board_->retry_tasks.begin(), board_->retry_tasks.end(), task_id) != board_->retry_tasks.end();
}

size_t FileOperationWindow::VisibleFailureRows() const {
    return board_ ? (std::min)(board_->rows.size(), kFailMaxRows) : 0;
}

float FileOperationWindow::FailureBlockDip() const {
    if (!board_) return 0.0f;
    const float list_h = static_cast<float>(VisibleFailureRows()) * kFailRowH +
                         (board_->unlisted > 0 ? kFailMoreH : 0.0f) + 2.0f;
    return kFailListTop + list_h + 14.0f - kContentH;
}

// The task that failed, with what its retries have fixed since: once nothing
// is left it reads as a success (and closes itself like one).
ops::OpStatus FileOperationWindow::BoardStatus() const {
    ops::OpStatus status = board_->status;
    uint64_t failed = board_->unlisted;
    uint64_t retried = 0;
    for (const auto& row : board_->rows)
        if (row.state != FailureRow::State::Done) ++failed;
        else ++retried;
    status.failed_items = failed;
    // A delete's title counts what is gone, the retried items included.
    if (status.type == ops::OpType::RecycleDelete || status.type == ops::OpType::RealDelete)
        status.completed_items += retried;
    if (failed == 0 && !TransferStoppedWithError(status)) {
        status.phase = ops::OpPhase::Completed;
        status.last_error.clear();
    }
    return status;
}

void FileOperationWindow::RetryFailureRows(const std::vector<size_t>& rows) {
    if (!board_ || !callbacks_.retry_failed) return;
    std::map<uint64_t, std::vector<size_t>> by_task;   // origin task -> its indices
    for (size_t r : rows) {
        if (r >= board_->rows.size()) continue;
        const FailureRow& row = board_->rows[r];
        if (row.state == FailureRow::State::Failed && row.failure.retryable) by_task[row.origin_task].push_back(row.origin_index);
    }
    for (const auto& [task, indices] : by_task) {
        const auto spawns = callbacks_.retry_failed(task, indices);
        for (const auto& spawn : spawns) {
            board_->retry_tasks.push_back(spawn.task_id);
            for (size_t index : spawn.items) {
                for (auto& row : board_->rows) {
                    if (row.state != FailureRow::State::Failed || row.origin_task != task ||
                        row.origin_index != index) continue;
                    row.retry_task = spawn.task_id;
                    row.state = FailureRow::State::Retrying;
                }
            }
        }
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void FileOperationWindow::FinishRetry(const ops::OpStatus& done) {
    for (auto& row : board_->rows) {
        // Only rows still waiting on it: the same finish arrives repeatedly.
        if (row.state != FailureRow::State::Retrying || row.retry_task != done.task_id) continue;
        row.retry_task = 0;
        const auto found = std::find_if(done.failures.begin(), done.failures.end(), [&](const ops::OpFailure& failure) {
            return _wcsicmp(failure.source.c_str(), row.failure.source.c_str()) == 0;
        });
        if (done.phase == ops::OpPhase::Completed) {
            row.state = FailureRow::State::Done;
        } else if (found != done.failures.end()) {
            // Failed again: its next retry goes through the retry's list.
            row.failure = *found;
            row.origin_task = done.task_id;
            row.origin_index = static_cast<size_t>(found - done.failures.begin());
            row.state = FailureRow::State::Failed;
        } else if (done.failed_items == 0) {
            // The retry stopped as a whole (or was cancelled).
            row.state = FailureRow::State::Failed;
            if (!done.last_error.empty()) {
                const size_t bar = done.last_error.rfind(L" | ");
                row.failure.reason = l10n::ServiceErrorText(
                    bar == std::wstring::npos ? done.last_error : done.last_error.substr(0, bar));
            }
        } else {
            row.state = FailureRow::State::Done;
        }
    }
}

void FileOperationWindow::Update(const ops::OpStatus& incoming) {
    if (incoming.task_id != status_.task_id || incoming.active != status_.active) {
        if (incoming.task_id != status_.task_id) FlushPaintStats();
        std::fill(std::begin(presentation_tick_), std::end(presentation_tick_), 0);
    }
    status_update_tick_ = GetTickCount64();
    ops::OpStatus status = incoming;
    const bool had_board = board_.has_value();
    if (board_) {
        const bool spawned = incoming.task_id != 0 &&
            std::find(board_->retry_tasks.begin(), board_->retry_tasks.end(), incoming.task_id) !=
                board_->retry_tasks.end();
        if (spawned || incoming.task_id == board_->task_id) {
            if (spawned && !incoming.active && (incoming.phase == ops::OpPhase::Completed ||
                                                incoming.phase == ops::OpPhase::Failed))
                FinishRetry(incoming);
            // Retries that finished while another one was being reported.
            if (callbacks_.task_outcome) {
                std::vector<uint64_t> waiting;
                for (const auto& row : board_->rows)
                    if (row.state == FailureRow::State::Retrying && row.retry_task != incoming.task_id &&
                        std::find(waiting.begin(), waiting.end(), row.retry_task) == waiting.end())
                        waiting.push_back(row.retry_task);
                for (uint64_t task : waiting)
                    if (const auto outcome = callbacks_.task_outcome(task))
                        if (!outcome->active) FinishRetry(*outcome);
            }
            status = BoardStatus();
        } else {
            board_.reset();
            board_scroll_ = 0;
            failure_buttons_.clear();
        }
    }
    if (!board_ && IsPartialFailure(status)) {
        FailureBoard board;
        board.task_id = status.task_id;
        board.status = status;
        for (size_t i = 0; i < status.failures.size(); ++i) {
            FailureRow row;
            row.failure = status.failures[i];
            row.origin_task = status.task_id;
            row.origin_index = i;
            board.rows.push_back(std::move(row));
        }
        board.unlisted = status.failed_items > status.failures.size()
            ? status.failed_items - status.failures.size() : 0;
        board_ = std::move(board);
        board_scroll_ = 0;
    }
    if (had_board != board_.has_value()) ResizeForDetails(false);
    // Cancel the completed card's flight before its old tick can hide incoming live progress.
    // Manual hides have no success owner and must not be reversed by a status update.
    const bool resume_success = status.active && closing_ && success_hiding_task_.has_value();
    if (resume_success) {
        pending_locate_task_ = 0;
        EndZoom();
    }
    // Status notifications are independent of frame ticks. In particular,
    // never resample a layered window twice in one display interval.
    if (!flight_.Active() || flight_.GpuActive()) TickZoom();
    const bool new_task = status.task_id != status_.task_id;
    const ULONGLONG now = GetTickCount64();
    if (!new_task && status.active && status_.active) {
        const bool leaving_authorization = status.authorization == ops::AuthorizationState::None &&
            status_.authorization != ops::AuthorizationState::None;
        const bool retry_ended = status_.authorization_retrying && !status.authorization_retrying;
        if (hold_until_ == 0) {
            if (leaving_authorization) hold_until_ = now + kAuthorizationExitDelayMs;
            else if (retry_ended) hold_until_ = retry_shown_tick_ + kRetryMinVisibleMs;
        }
        if ((leaving_authorization || retry_ended) && now < hold_until_) {
            held_status_ = status;  // released by the render timer if it sticks
            has_held_status_ = true;
            SyncRenderTimer();
            return;
        }
    }
    hold_until_ = 0;
    has_held_status_ = false;
    if (status.authorization_retrying && !status_.authorization_retrying) retry_shown_tick_ = now;
    const bool was_active = status_.active;
    const bool was_succeeded = !new_task && TransferCanAutoClose(status_);
    const ULONGLONG previous_dismiss_at = success_dismiss_at_;
    if (new_task || status.authorization != status_.authorization) pressed_ = 0;
    const bool layout_changed = TaskLayoutReduction(status) != TaskLayoutReduction(status_);
    const bool authorization_changed = (status.authorization != ops::AuthorizationState::None) !=
                                       (status_.authorization != ops::AuthorizationState::None);
    ops::OpStatus presented = ops::PresentOperationStatus(status);
    if (TransferHasAdvisoryEta(presented)) presented.eta_detail.stage = TransferEtaStage(presented, now);
    const bool visual_changed = new_task || layout_changed || authorization_changed || had_board != board_.has_value() ||
        presented.active != status_.active || presented.phase != status_.phase ||
        presented.pause_requested != status_.pause_requested ||
        presented.authorization != status_.authorization ||
        presented.authorization_retrying != status_.authorization_retrying ||
        presented.enumeration_complete != status_.enumeration_complete ||
        presented.percent != status_.percent ||
        presented.completed_items != status_.completed_items ||
        presented.total_items != status_.total_items ||
        presented.scanned_items != status_.scanned_items ||
        presented.scanned_bytes != status_.scanned_bytes ||
        presented.transferred_bytes != status_.transferred_bytes ||
        presented.total_bytes != status_.total_bytes ||
        presented.failed_items != status_.failed_items ||
        presented.eta_seconds != status_.eta_seconds ||
        presented.eta_detail.stage != status_.eta_detail.stage ||
        presented.eta_detail.source != status_.eta_detail.source ||
        presented.eta_detail.task_id != status_.eta_detail.task_id ||
        presented.eta_detail.processed_items != status_.eta_detail.processed_items ||
        presented.eta_detail.lower_seconds != status_.eta_detail.lower_seconds ||
        presented.eta_detail.upper_seconds != status_.eta_detail.upper_seconds ||
        presented.eta_detail.has_processed_items != status_.eta_detail.has_processed_items ||
        presented.current_item_token != status_.current_item_token ||
        static_cast<int64_t>(presented.bytes_per_second) != static_cast<int64_t>(status_.bytes_per_second) ||
        static_cast<int64_t>(presented.items_per_second) != static_cast<int64_t>(status_.items_per_second) ||
        presented.current_item != status_.current_item ||
        presented.summary != status_.summary ||
        presented.last_error != status_.last_error ||
        presented.external_step != status_.external_step ||
        presented.external_outcome != status_.external_outcome ||
        presented.external_note != status_.external_note;
    status_ = presented;
    if (new_task || !status_.active) graph_tip_started_ = 0;
    const float target_percent = OperationDisplayPercent(status_);
    if (new_task || display_percent_tick_ == 0) {
        display_stage_ = display_percent_ = target_percent;
        display_target_percent_ = target_percent;
        display_percent_tick_ = motion::NowMs();
    } else {
        // A retry can restart a task's progress; follow it immediately instead
        // of animating the bar backwards.
        if (target_percent + 0.5f < display_percent_) display_stage_ = display_percent_ = target_percent;
        display_target_percent_ = target_percent;
    }
    if (new_task) {
        graph_.Reset();
        SyncGraph();   // a card built late starts with the run so far
        task_start_tick_ = (status_.started_tick != 0 && status_.started_tick <= now) ? status_.started_tick : now;
        task_end_tick_ = 0;
        success_dismiss_at_ = 0;
        auto_close_ = true;
        keep_open_requested_ = false;
        locate_after_ = false;
        pending_locate_task_ = 0;
    } else if (status_.started_tick != 0 && status_.started_tick < task_start_tick_) {
        task_start_tick_ = status_.started_tick;
    }
    const bool finished = !status_.active &&
        (status_.phase == ops::OpPhase::Completed || status_.phase == ops::OpPhase::Failed);
    if (!finished) {
        task_end_tick_ = 0;
    } else if (status_.ended_tick != 0 && status_.ended_tick >= task_start_tick_) {
        task_end_tick_ = status_.ended_tick;
    } else if (task_end_tick_ == 0) {
        task_end_tick_ = now;
    }
    const bool succeeded = TransferCanAutoClose(status_);
    if (succeeded && status_.failed_items == 0) {
        SyncGraph();
        graph_.Complete();
    }
    SyncSuccessDismiss();
    if (hwnd_ && TickSuccessDismiss(motion::NowMs())) return;
    if (succeeded && !was_succeeded && auto_close_ && locate_after_ &&
        hwnd_ && !Shown() && callbacks_.locate_results) {
        if (closing_) pending_locate_task_ = status_.task_id;
        else callbacks_.locate_results(status_.task_id);
    }
    if (!hwnd_) return;
    if (authorization_changed || new_task || was_active != status_.active || layout_changed)
        ResizeForDetails(authorization_changed);
    if (resume_success) {
        flight_activate_ = false;
        FinishShowFromStatus();
    }
    const bool armed_dismiss = previous_dismiss_at == 0 && success_dismiss_at_ != 0;
    if (visual_changed || armed_dismiss) InvalidateProgress();
    SyncRenderTimer();
}

bool FileOperationWindow::FlightAnimationsEnabled() const {
    return flight_animations_override_.value_or(motion::SystemAnimationsEnabled());
}

void FileOperationWindow::Show(bool activate, bool from_status) {
    if (!hwnd_) return;
    const bool interrupted = closing_ || opening_;
    const RECT initial = flight_.Bounds();
    const float initial_alpha = flight_.Opacity();
    const bool had_flight = flight_.Active();
    if (interrupted) EndZoom();
    pending_locate_task_ = 0;
    const bool was_visible = IsWindowVisible(hwnd_) != FALSE;
    const bool zoom = (from_status || interrupted) && !was_visible && FlightAnimationsEnabled();
    if (!positioned_) {
        // The window is reused: the owner may have moved to a screen with
        // another scale since it was created. Size for the DPI it lands on.
        RECT rect{};
        GetWindowRect(hwnd_, &rect);
        const UINT dpi = pulse::ui::CenterOwnedWindowDip(
            hwnd_, owner_, kDlgW, static_cast<float>(rect.bottom - rect.top) / scale_);
        SettleWindowDpi(hwnd_, owner_, scale_, dpi);
        positioned_ = true;
    }
    if (!was_visible) SyncGraph();
    flight_activate_ = activate;
    if (zoom) {
        // The card already presented its content. Reuse that target instead
        // of a synchronous Render()/Lumatext pass on the restore path; only
        // fall back to a fresh frame when the surface was recreated/resized.
        const bool held = flight_.GpuPrepared() && compositor_.HoldCurrentFrame();
        if (!held) {
            compositor_.CaptureNextFrame();
            Render();
        }
        const RECT full = ClientScreenRect(hwnd_);
        POINT anchor = StatusZoomOrigin();
        ClientToScreen(hwnd_, &anchor);
        const bool started = flight_.Start(compositor_, owner_, full, anchor, true, kShowZoomMs,
                          (IsHighContrast() ? MakeHighContrastTheme() : MakeTheme(dark_, accent_)).bg,
                          had_flight ? &initial : nullptr, initial_alpha);
        compositor_.ReleaseHeldFrame();
        compositor_.CancelCaptureNextFrame();
        if (started) {
            opening_ = true;
            ScheduleZoom(kShowZoomMs);
            return;
        }
    }
    FinishShowFromStatus();
}

POINT FileOperationWindow::StatusZoomOrigin() const {
    RECT client{};
    GetClientRect(hwnd_, &client);
    // Bottom-right, where the pill sits, unless the app says exactly where.
    POINT point{ client.right, client.bottom };
    if (callbacks_.status_anchor) {
        if (const auto anchor = callbacks_.status_anchor()) {
            point = *anchor;
            ScreenToClient(hwnd_, &point);
        }
    }
    return point;
}

void FileOperationWindow::EndZoom() {
    if (frame_pump_) frame_pump_->Disarm();
    flight_.Stop();
    closing_ = false;
    opening_ = false;
    success_hiding_task_.reset();
    if (!hwnd_) return;
    KillTimer(hwnd_, kZoomTimer);
    compositor_.ClearZoom();
    // The card keeps its normal frame/backdrop throughout the flight now: the
    // overlay carries the client surface, so landing no longer needs a
    // synchronous DWM style/frame switch or a full-window repaint.
    if (IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void FileOperationWindow::HideToStatus(bool after_success) {
    if (!after_success) success_hiding_task_.reset();
    if (!hwnd_ || closing_) return;
    const bool was_opening = opening_;
    const RECT initial = flight_.Bounds();
    const float initial_alpha = flight_.Opacity();
    const bool had_flight = flight_.Active();
    if (opening_) EndZoom();
    success_hiding_task_ = after_success ? std::optional<uint64_t>(status_.task_id) : std::nullopt;
    if ((!IsWindowVisible(hwnd_) && !was_opening) || IsIconic(hwnd_) || !FlightAnimationsEnabled()) {
        closing_ = was_opening;
        FinishHideToStatus();
        return;
    }
    KillTimer(hwnd_, kRenderTimer);
    // Capture the already presented GPU frame as a D2D bitmap (no readback);
    // the overlay draws it once and DirectComposition animates scale/opacity.
    // Do not synchronously re-render the card on the click path.
    const bool held = flight_.GpuPrepared() && compositor_.HoldCurrentFrame();
    if (!held) {
        compositor_.CaptureNextFrame();
        Render();
    }
    const RECT full = ClientScreenRect(hwnd_);
    POINT anchor = StatusZoomOrigin();
    ClientToScreen(hwnd_, &anchor);
    closing_ = true;
    const bool started = flight_.Start(compositor_, owner_, full, anchor, false, kHideZoomMs,
                       (IsHighContrast() ? MakeHighContrastTheme() : MakeTheme(dark_, accent_)).bg,
                       had_flight ? &initial : nullptr, initial_alpha);
    compositor_.ReleaseHeldFrame();
    compositor_.CancelCaptureNextFrame();
    if (!started) {
        FinishHideToStatus();
        return;
    }
    ShowWindow(hwnd_, SW_HIDE);
    ScheduleZoom(kHideZoomMs);
}

static UINT DisplayTimerMs(HWND hwnd) {
    return (std::max)(USER_TIMER_MINIMUM, static_cast<int>(std::lround(1000.0 / WindowDisplayRate(hwnd))));
}

void FileOperationWindow::ScheduleZoom(UINT duration) {
    // GPU motion runs independently. Only the layered fallback needs frames.
    if (flight_.GpuActive()) {
        if (frame_pump_) frame_pump_->Disarm();
        zoom_until_ = motion::NowMs() + duration;
        SetTimer(hwnd_, kZoomTimer, duration, nullptr);
    } else if (frame_pump_ && frame_pump_->Running()) {
        frame_pump_->Arm();
    } else {
        SetTimer(hwnd_, kZoomTimer, DisplayTimerMs(hwnd_), nullptr);
    }
}

void FileOperationWindow::TickZoom() {
    if (!(closing_ || opening_)) return;
    if (flight_.Active() && !flight_.Tick()) {
        return;
    }
    if (closing_) FinishHideToStatus();
    else FinishShowFromStatus();
}

void FileOperationWindow::FinishHideToStatus() {
    if (!hwnd_) return;
    if (success_hiding_task_ && (*success_hiding_task_ != status_.task_id ||
        !TransferCanAutoClose(status_) || !other_tasks_.empty())) {
        pending_locate_task_ = 0;
        if (!TransferCanAutoClose(status_) || !other_tasks_.empty()) {
            flight_activate_ = false;
            FinishShowFromStatus();
        } else {
            EndZoom();
        }
        return;
    }
    const bool was_shown = closing_ || opening_ || IsWindowVisible(hwnd_) != FALSE;
    KillTimer(hwnd_, kRenderTimer);
    render_timer_ms_ = 0;
    ShowWindow(hwnd_, SW_HIDE);
    EndZoom();
    FlushPaintStats();
    const uint64_t locate = pending_locate_task_;
    pending_locate_task_ = 0;
    if (was_shown && callbacks_.reached_status) callbacks_.reached_status();
    if (locate && callbacks_.locate_results) callbacks_.locate_results(locate);
}

void FileOperationWindow::FinishShowFromStatus() {
    if (!hwnd_) return;
    EndZoom();
    Render();
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER |
                 (flight_activate_ ? 0 : SWP_NOACTIVATE) | SWP_SHOWWINDOW);
    SyncSuccessDismiss();
    SyncRenderTimer();
    if (flight_activate_) SetForegroundWindow(hwnd_);
}

void FileOperationWindow::SyncSuccessDismiss() {
    if (!auto_close_ || !TransferCanAutoClose(status_) || !other_tasks_.empty() || !Shown()) {
        success_dismiss_at_ = 0;
        return;
    }
    // A success hold belongs to one task, and only starts once all other work has ended.
    if (success_dismiss_at_ == 0 || success_dismiss_task_id_ != status_.task_id) {
        success_dismiss_task_id_ = status_.task_id;
        success_dismiss_at_ = motion::NowMs() + kSuccessDismissMs;
    }
}

bool FileOperationWindow::TickSuccessDismiss(ULONGLONG now) {
    if (closing_ || !Shown() || success_dismiss_at_ == 0 || !auto_close_ || now < success_dismiss_at_)
        return false;
    const uint64_t task = success_dismiss_task_id_;
    success_dismiss_at_ = 0;
    if (task != status_.task_id || !TransferCanAutoClose(status_) || !other_tasks_.empty())
        return false;
    const HWND window = hwnd_;
    diagnostics::runtime::Event("operation_ui_success_close", {{"task", task},
        {"type", static_cast<uint64_t>(status_.type)}});
    if (callbacks_.dismiss_task) callbacks_.dismiss_task(task);
    else if (callbacks_.dismiss) callbacks_.dismiss();
    // The callback can replace the task, hide the card, or tear down its window.
    if (!hwnd_ || hwnd_ != window || status_.task_id != task || !Shown() || !auto_close_ ||
        !TransferCanAutoClose(status_) || !other_tasks_.empty()) return true;
    success_dismiss_at_ = 0;
    pending_locate_task_ = locate_after_ ? task : 0;
    HideToStatus(true);
    return true;
}

bool FileOperationWindow::Shown() const {
    return hwnd_ && !closing_ && (opening_ || IsWindowVisible(hwnd_));
}

std::vector<FluentMenuItem> FileOperationWindow::MoreItems() const {
    std::vector<FluentMenuItem> items;
    auto add = [&](int command, l10n::StringId id, const wchar_t* glyph = L"") -> FluentMenuItem& {
        FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(id);
        item.glyph = glyph;
        items.push_back(std::move(item));
        return items.back();
    };
    if (callbacks_.more_action) {
        if (!status_.destination_dir.empty()) add(1, l10n::StringId::OpOpenDestination, L"\xE8B7").mnemonic = L'D';
        add(2, l10n::StringId::OpOpenSource, L"\xE8B7");
        if (!status_.destination_dir.empty()) add(3, l10n::StringId::OpCopyDestination, L"\xE8C8");
        items.back().separator_after = true;
    }
    auto& heading = add(0, l10n::StringId::OpAfterCompletion);
    heading.heading = true;
    if (callbacks_.locate_results && !status_.destination_dir.empty()) {
        auto& locate = add(4, l10n::StringId::OpLocateAfter);
        locate.checked = locate_after_;
    }
    auto& keep = add(5, l10n::StringId::OpKeepWindow);
    keep.checked = !auto_close_;
    keep.separator_after = true;
    add(6, l10n::StringId::OpHideToStatus, L"\xE921").shortcut = L"Esc";
    return items;
}

void FileOperationWindow::RunMoreAction(int command) {
    if (command >= 1 && command <= 3 && callbacks_.more_action)
        callbacks_.more_action(status_.task_id, command);
    else if (command == 4) locate_after_ = !locate_after_;
    else if (command == 5) {
        keep_open_requested_ = auto_close_;
        SetAutoClose(!keep_open_requested_);
    } else if (command == 6) RequestDismiss();
}

void FileOperationWindow::ShowMoreMenu() {
    FluentMenu menu;
    if (!menu.Create(hwnd_, &compositor_, scale_)) return;
    menu.SetTheme(dark_, accent_);
    const auto labels = MakeTransferLabels(status_, detailed_, FailureView());
    const auto chrome = MakeTransferChrome(scale_, static_cast<float>(compositor_.Width()),
        static_cast<float>(compositor_.Height()), painter_, labels);
    auto items = MoreItems();
    FluentMenuModel model;
    model.SetItems(items);
    model.Layout(compositor_.DwriteFactory(), scale_);
    POINT point{static_cast<LONG>(chrome.more.left),
        static_cast<LONG>(chrome.more.top - model.HeightPx() - ScaleDip(scale_, 6.0f))};
    ClientToScreen(hwnd_, &point);
    const auto task = status_.task_id;
    local_menu_glass::Configure(menu, compositor_, !backdrop_enabled_);
    const int command = menu.TrackPopup(point, std::move(items));
    if (status_.task_id == task) RunMoreAction(command);
}

void FileOperationWindow::SetAutoClose(bool on) {
    auto_close_ = on && !keep_open_requested_;
    SyncSuccessDismiss();
    SyncRenderTimer();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void FileOperationWindow::Hide() {
    pending_locate_task_ = 0;
    success_dismiss_at_ = 0;
    success_hiding_task_.reset();
    if (!hwnd_) return;
    KillTimer(hwnd_, kRenderTimer);
    render_timer_ms_ = 0;
    ShowWindow(hwnd_, SW_HIDE);
    if (closing_ || opening_) EndZoom();
    FlushPaintStats();
}

// A card shrinking into the status pill already counts as gone.
bool FileOperationWindow::IsVisible() const {
    return Shown();
}

bool FileOperationWindow::CanFollowNextTask() const {
    return Shown() || (hwnd_ && closing_ && success_hiding_task_ &&
        *success_hiding_task_ == status_.task_id && TransferCanAutoClose(status_));
}

void FileOperationWindow::ApplyWindowTheme() {
    backdrop_enabled_ = pulse::ui::ApplyBackdrop(hwnd_, dark_);
}

void FileOperationWindow::SetOtherTasks(std::vector<ops::OpStatus> tasks, size_t omitted_queued) {
    std::erase_if(tasks, [&](const ops::OpStatus& task) { return !task.active || task.task_id == status_.task_id; });
    std::stable_sort(tasks.begin(), tasks.end(), [](const ops::OpStatus& a, const ops::OpStatus& b) {
        return TaskStripRank(a) < TaskStripRank(b);
    });
    const float before = TaskStripDip();
    other_tasks_ = std::move(tasks);
    other_task_count_ = other_tasks_.size() + omitted_queued;
    if (other_tasks_.size() <= kTaskMaxRows) strip_expanded_ = false;  // nothing left to show all of
    // The strip grows the card downwards: the body is laid out from the top
    // and the footer from the bottom, so neither moves.
    if (TaskStripDip() != before) ResizeForDetails(false);
    if (closing_ && success_hiding_task_ && !other_tasks_.empty()) {
        pending_locate_task_ = 0;
        flight_activate_ = false;
        FinishShowFromStatus();
    }
    SyncSuccessDismiss();
    SyncRenderTimer();
    if (hwnd_ && (before > 0 || !other_tasks_.empty())) InvalidateProgress();
}

size_t FileOperationWindow::TaskStripRows() const {
    return (std::min)(other_tasks_.size(), strip_expanded_ ? kTaskExpandedRows : kTaskMaxRows);
}

bool FileOperationWindow::TaskStripHasMoreLine() const {
    return other_tasks_.size() > kTaskMaxRows;
}

D2D1_RECT_F FileOperationWindow::TaskMoreLine() const {
    const float s = (std::max)(scale_, 0.001f);
    const float dip_w = static_cast<float>(compositor_.Width()) / s;
    const float dip_h = static_cast<float>(compositor_.Height()) / s;
    const float y = dip_h - kFooterH - TaskStripDip() + kTaskStripPadY + kTaskRowH * static_cast<float>(TaskStripRows());
    return D2D1::RectF(kPadX + 18.0f, y - 1.0f, dip_w - kPadX, y + kTaskMoreH - 1.0f);
}

float FileOperationWindow::TaskStripDip() const {
    const size_t rows = TaskStripRows();
    if (rows == 0) return 0.0f;
    return kTaskStripPadY * 2.0f + kTaskRowH * static_cast<float>(rows) +
           (TaskStripHasMoreLine() ? kTaskMoreH : 0.0f);
}

FileOperationWindow::TaskRowGeometry FileOperationWindow::TaskRow(size_t index) const {
    const float s = (std::max)(scale_, 0.001f);
    const float dip_w = static_cast<float>(compositor_.Width()) / s;
    const float dip_h = static_cast<float>(compositor_.Height()) / s;
    const float y = dip_h - kFooterH - TaskStripDip() + kTaskStripPadY + kTaskRowH * static_cast<float>(index);
    TaskRowGeometry g{};
    g.row = D2D1::RectF(kPadX - 8.0f, y + 2.0f, dip_w - kPadX + 8.0f, y + kTaskRowH - 2.0f);
    g.cancel = D2D1::RectF(dip_w - kPadX - 28.0f, y + 8.0f, dip_w - kPadX, y + 36.0f);
    g.pause = D2D1::RectF(g.cancel.left - 32.0f, g.cancel.top, g.cancel.left - 4.0f, g.cancel.bottom);
    if (index < other_tasks_.size()) {
        const auto& task = other_tasks_[index];
        g.has_pause = task.can_pause &&
            task.phase != ops::OpPhase::WaitingForConflict && task.phase != ops::OpPhase::Cancelling &&
            task.authorization == ops::AuthorizationState::None;
    }
    return g;
}

void FileOperationWindow::ResizeForDetails(bool preserve_center) {
    if (!hwnd_) return;
    RECT rect{};
    GetWindowRect(hwnd_, &rect);
    const int width = rect.right - rect.left;
    const int old_height = rect.bottom - rect.top;
    const float height_dip = status_.authorization != ops::AuthorizationState::None
        ? kAuthorizationH : (ShowsTransferDetails(status_, detailed_) ? kDetailedH : kCollapsedH) +
            FailureBlockDip() - TaskLayoutReduction(status_);
    const int height = static_cast<int>((height_dip + TaskStripDip()) * scale_);
    const int y = preserve_center ? rect.top - (height - old_height) / 2 : rect.top;
    SetWindowPos(hwnd_, nullptr, rect.left, y, width, height,
                 SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
}

int FileOperationWindow::HitTestControl(float x, float y) const {
    auto labels = MakeTransferLabels(status_, detailed_, FailureView());
    labels.show_item_skip = static_cast<bool>(callbacks_.skip_current) && SupportsItemSkip(status_);
    labels.show_keep_open = success_dismiss_at_ != 0 && auto_close_;
    labels.keep_open = l10n::Get(l10n::StringId::OpKeepOpen);
    if (labels.show_open && callbacks_.locate_results && status_.phase == ops::OpPhase::Completed)
        labels.open = l10n::Get(l10n::StringId::OpLocateResults);
    if (preparation_only_) labels.show_details = false;
    const auto chrome = MakeTransferChrome(scale_,
        static_cast<float>(compositor_.Width()), static_cast<float>(compositor_.Height()),
        painter_, labels);
    if (labels.show_item_skip && status_.current_item_token && status_.phase != ops::OpPhase::Cancelling &&
        pulse::ui::ContainsRect(chrome.item_skip, x, y)) return kHitItemSkip;
    if (labels.show_keep_open && pulse::ui::ContainsRect(chrome.keep_open, x, y)) return kHitKeepOpen;
    if (pulse::ui::ContainsRect(chrome.close, x, y)) return 1;
    if (pulse::ui::ContainsRect(chrome.minimize, x, y)) return 2;
    for (size_t i = 0, rows = TaskStripRows(); i < rows; ++i) {
        const auto g = TaskRow(i);
        const auto px = [&](D2D1_RECT_F r) { return D2D1::RectF(r.left * scale_, r.top * scale_, r.right * scale_, r.bottom * scale_); };
        const int base = kHitTaskRow + static_cast<int>(i) * 4;
        if (pulse::ui::ContainsRect(px(g.cancel), x, y)) return base + 2;
        if (g.has_pause && pulse::ui::ContainsRect(px(g.pause), x, y)) return base + 1;
        // A queued task has nothing to show in the card yet.
        if (pulse::ui::ContainsRect(px(g.row), x, y))
            return other_tasks_[i].phase == ops::OpPhase::Queued || !callbacks_.select_task ? 0 : base;
    }
    if (TaskStripHasMoreLine()) {
        const auto line = TaskMoreLine();
        if (pulse::ui::ContainsRect(D2D1::RectF(line.left * scale_, line.top * scale_, line.right * scale_,
                                                line.bottom * scale_), x, y)) return kHitTaskMore;
    }
    if (board_ && !status_.active) {
        for (const auto& [row, bounds] : failure_buttons_)
            if (pulse::ui::ContainsRect(bounds, x, y)) return kHitFailRow + static_cast<int>(row);
    }
    if (labels.show_open && pulse::ui::ContainsRect(chrome.open, x, y)) return kHitOpen;
    for (size_t i = 0; i < labels.actions.size(); ++i)
        if (pulse::ui::ContainsRect(chrome.actions[i], x, y)) return kHitTaskAction + static_cast<int>(i);
    if (labels.show_background && pulse::ui::ContainsRect(chrome.background, x, y)) return kHitBackground;
    if (labels.show_copy_details && pulse::ui::ContainsRect(chrome.copy_details, x, y)) return kHitCopyDetails;
    if (labels.show_retry && labels.actions_enabled && pulse::ui::ContainsRect(chrome.retry, x, y)) return 6;
    if (labels.show_skip && labels.actions_enabled && pulse::ui::ContainsRect(chrome.skip, x, y)) return 7;
    if (labels.show_pause && pulse::ui::ContainsRect(chrome.pause, x, y)) return 3;
    if (pulse::ui::ContainsRect(chrome.cancel, x, y)) return 4;
    if (labels.show_details && pulse::ui::ContainsRect(chrome.more, x, y)) return 11;
    if (labels.show_details && pulse::ui::ContainsRect(chrome.details, x, y)) return 5;
    return 0;
}

void FileOperationWindow::RequestDismiss(bool to_status) {
    success_dismiss_at_ = 0;
    if (callbacks_.dismiss_task) callbacks_.dismiss_task(status_.task_id);
    else if (callbacks_.dismiss) callbacks_.dismiss();
    if (to_status) HideToStatus();
    else Hide();
}

void FileOperationWindow::RequestCancel() {
    const bool emptying = status_.type == ops::OpType::EmptyRecycle;
    const bool cancelling = status_.active && status_.phase != ops::OpPhase::Completed &&
        status_.phase != ops::OpPhase::Failed && !emptying;
    if (cancelling && callbacks_.cancel_task) callbacks_.cancel_task(status_.task_id);
    else if (cancelling && callbacks_.cancel) callbacks_.cancel();
    // A cancelled task leaves nothing in the pill to go to; 关闭 on a finished
    // card returns it to the pill like the title-bar buttons.
    RequestDismiss(!cancelling);
}

bool FileOperationWindow::SampleGraph(ULONGLONG now) {
    if (!graph_.Due(now)) return false;
    if (status_.phase != ops::OpPhase::Running || ShowsPaused(status_)) {
        graph_.last_tick = now;
        return false;
    }
    if (status_.speed_basis == ops::OpSpeedBasis::None) return false;
    const size_t before = graph_.points.size();
    const double last_v = before ? graph_.points.back().v : -1.0;
    const float last_x = before ? graph_.points.back().x : -1.0f;
    // Sample whichever unit this task tracks: byte transfers and
    // empty-recycle feed the byte rate, delete and restore the item rate.
    graph_.Sample(now, status_.percent, status_.speed_basis == ops::OpSpeedBasis::Items
        ? status_.items_per_second : status_.bytes_per_second);
    if (!CompactTaskProgress(status_) && graph_.by_progress && graph_.points.size() >= 2 && last_x >= 0.0f &&
        graph_.points.back().x > last_x) {
        graph_tip_started_ = motion::NowMs();
    } else {
        graph_tip_started_ = 0;
    }
    return graph_.points.size() != before ||
        (before > 0 && (graph_.points.back().v != last_v || graph_.points.back().x != last_x));
}

bool FileOperationWindow::NeedsContinuousAnimation() const {
    // A running task in the strip below without a percentage animates its bar.
    for (const auto& task : other_tasks_)
        if (task.active && task.phase != ops::OpPhase::Queued && !ShowsPaused(task) &&
            OperationDisplayPercent(task) < 0.0f)
            return true;
    if (!status_.active || ShowsPaused(status_)) return false;
    if (status_.phase == ops::OpPhase::WaitingForConflict ||
        status_.phase == ops::OpPhase::Cancelling ||
        status_.authorization != ops::AuthorizationState::None)
        return false;
    return status_.phase == ops::OpPhase::Scanning ||
        status_.percent < 0.0f ||
        !status_.enumeration_complete;
}

void FileOperationWindow::InvalidateProgress() {
    InvalidateRect(hwnd_, nullptr, FALSE);
    // A continuous stream of posted messages can keep both WM_PAINT and
    // WM_TIMER waiting. Give dirty progress one coalesced turn in that stream,
    // outside the status callback. Normal paints still run at their own pace.
    if (progress_paint_pending_ || closing_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_)) return;
    const auto last_paint = presentation_tick_[2];
    if (last_paint && GetTickCount64() - last_paint < 40) return;
    progress_paint_pending_ = PostMessageW(hwnd_, kProgressPaint, 0, 0) != FALSE;
}

void FileOperationWindow::AdvanceDisplayPercent() {
    const uint64_t now = motion::NowMs();
    if (display_percent_tick_ == 0) {
        display_percent_tick_ = now;
        return;
    }
    const float dt = std::min(0.25f, static_cast<float>(now - display_percent_tick_) / 1000.0f);
    display_percent_tick_ = now;
    if (dt <= 0.0f) return;
    pulse_progress::advance(display_percent_, display_stage_, display_target_percent_, dt, status_.active);
}

bool FileOperationWindow::DisplayPercentMoving() const {
    return pulse_progress::moving(display_percent_, display_target_percent_);
}

bool FileOperationWindow::ProgressAnimationPending() const {
    return DisplayPercentMoving() || graph_tip_started_ != 0 || (success_dismiss_at_ != 0 && auto_close_);
}

void FileOperationWindow::SyncRenderTimer() {
    if (!hwnd_) return;
    // A flight owns its wake-up even though the source HWND is hidden.
    if ((opening_ || closing_) && flight_.Active()) return;
    const bool visible = !closing_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
    const bool need_timer = visible && (status_.active || (success_dismiss_at_ != 0 && auto_close_) || has_held_status_);
    if (!need_timer) {
        if (frame_pump_) frame_pump_->Disarm();
        if (render_timer_ms_ != 0) {
            KillTimer(hwnd_, kRenderTimer);
            render_timer_ms_ = 0;
        }
        return;
    }
    // Progress and the close countdown follow the compositor clock.
    // Keep a timer for the fallback path and idle sampling.
    if (frame_pump_ && frame_pump_->Running() && ProgressAnimationPending()) {
        if (!frame_pump_->Armed()) frame_pump_->Arm();
        if (render_timer_ms_ != 0) {
            KillTimer(hwnd_, kRenderTimer);
            render_timer_ms_ = 0;
        }
        return;
    }
    if (frame_pump_) frame_pump_->Disarm();
    const UINT desired = (NeedsContinuousAnimation() || has_held_status_) ? 33u
        : (ProgressAnimationPending() ? DisplayTimerMs(hwnd_) : 125u);
    if (render_timer_ms_ != desired) {
        render_timer_ms_ = SetTimer(hwnd_, kRenderTimer, desired, nullptr) ? desired : 0;
    }
    // A resumed task can stall before the first tick. Measure from the time
    // its visible timer is armed, never across the previous hidden interval.
    if (render_timer_ms_ && status_.active && !presentation_tick_[1])
        presentation_tick_[1] = GetTickCount64();
}

void FileOperationWindow::FlushPaintStats() {
    if (paint_count_ == 0) return;
    diagnostics::runtime::Event("operation_window_paint_stats", {
        {"task", paint_task_id_},
        {"paints", paint_count_},
        {"slow_paints", slow_paint_count_},
        {"total_ms", paint_total_ms_},
        {"max_ms", paint_max_ms_}
    });
    paint_count_ = 0;
    slow_paint_count_ = 0;
    paint_total_ms_ = 0;
    paint_max_ms_ = 0;
    paint_task_id_ = 0;
}

// The engine samples every run in the background; while the card was not
// on screen it holds the only record, so take it whenever it knows more.
void FileOperationWindow::SyncGraph() {
    if (!callbacks_.speed_history || status_.task_id == 0) return;
    auto history = callbacks_.speed_history(status_.task_id);
    if (history.points.empty()) return;
    if (history.by_progress == graph_.by_progress && !graph_.points.empty() &&
        graph_.by_progress && history.points.back().x < graph_.points.back().x) return;
    if (history.by_progress == graph_.by_progress && !graph_.by_progress &&
        history.points.size() <= graph_.points.size()) return;
    const ULONGLONG tick = graph_.last_tick;
    graph_ = std::move(history);
    graph_tip_started_ = 0;
    if (tick > graph_.last_tick) graph_.last_tick = tick;
}

// Paint/timer gaps do not imply stalled input. Runtime Event writes off-thread.
void FileOperationWindow::ObservePresentation(unsigned kind, ULONGLONG now, ULONGLONG elapsed) {
    if (kind == 0 || kind >= 5) return;
    const auto previous = presentation_tick_[kind];
    presentation_tick_[kind] = now;
    const bool visible = hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
    if (!visible || (kind != 3 && !status_.active)) return;
    if (kind != 3) elapsed = previous ? now - previous : 0;
    if (elapsed < (kind == 3 ? 50u : 250u) ||
        (presentation_report_[kind] && now - presentation_report_[kind] < 1000)) return;
    presentation_report_[kind] = now;
    diagnostics::runtime::Event("operation_window_slow", {{"kind", kind}, {"elapsed_ms", elapsed},
        {"task", status_.task_id}, {"type", static_cast<uint64_t>(status_.type)},
        {"phase", static_cast<uint64_t>(status_.phase)}, {"active", status_.active},
        {"opening", opening_}, {"closing", closing_},
        {"foreground", GetForegroundWindow() == hwnd_},
        {"status_age_ms", status_update_tick_ ? now - status_update_tick_ : 0}});
}

void FileOperationWindow::Render() {
    if (rendering_) return;
    struct RenderGuard { bool& f; explicit RenderGuard(bool& r) : f(r) { f = true; } ~RenderGuard() { f = false; } } guard(rendering_);
    const auto render_started = GetTickCount64();
    if (compositor_.NeedsRecovery()) {
        if (!compositor_.Recover()) return;
        compositor_.RecreateTextFormats(scale_);
        painter_.SetCompositor(&compositor_);
        painter_.SetScale(scale_);
        CreateCardFormats();
    }
    auto* dc = compositor_.Dc();
    if (!dc) return;
    if (!pct_format_.get()) CreateCardFormats();
    const bool high_contrast = IsHighContrast();
    Theme theme = high_contrast ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
    pulse::ui::BeginSurface(compositor_, painter_, theme, dark_, high_contrast, backdrop_enabled_,
                 scale_, DialogOpticalPlate::Stable);
    const float s = scale_;
    const float width = static_cast<float>(compositor_.Width());
    const float height = static_cast<float>(compositor_.Height());
    const float dip_w = width / std::max(s, 0.001f);
    const float content_w = dip_w - kPadX * 2.0f;
    auto* factory = compositor_.DwriteFactory();
    auto labels = MakeTransferLabels(status_, detailed_, FailureView());
    labels.show_item_skip = static_cast<bool>(callbacks_.skip_current) && SupportsItemSkip(status_);
    labels.show_keep_open = success_dismiss_at_ != 0 && auto_close_;
    labels.keep_open = l10n::Get(l10n::StringId::OpKeepOpen);
    if (labels.show_open && callbacks_.locate_results && status_.phase == ops::OpPhase::Completed)
        labels.open = l10n::Get(l10n::StringId::OpLocateResults);
    if (preparation_only_) labels.show_details = false;
    const auto chrome = MakeTransferChrome(s, width, height, painter_, labels);
    const ULONGLONG now = GetTickCount64();
    const auto graph_tip_age = graph_tip_started_ ? motion::NowMs() - graph_tip_started_ : 0;
    if (graph_tip_age >= ops::OpSpeedGraph::kIntervalMs) graph_tip_started_ = 0;

    const bool authorization = status_.authorization != ops::AuthorizationState::None;
    const bool requesting = status_.authorization == ops::AuthorizationState::Requesting;
    const bool failed = status_.phase == ops::OpPhase::Failed || (status_.external && !status_.active &&
        status_.external_outcome != ops::ExternalOutcome::Completed);
    const bool paused = ShowsPaused(status_);
    const bool pausing = PauseInFlight(status_);
    const bool waiting = status_.phase == ops::OpPhase::WaitingForConflict;
    const bool scanning = !TransferTerminal(status_) &&
        (status_.phase == ops::OpPhase::Scanning || !status_.enumeration_complete);
    const bool completed = status_.phase == ops::OpPhase::Completed && !failed;
    const bool cancelling = status_.phase == ops::OpPhase::Cancelling;
    const bool finishing_copy = TransferIsFinishingCopy(status_);
    // Partial failure: the rest went through, the failed items are listed.
    const bool partial = failed && board_.has_value();
    const bool moving = status_.type == ops::OpType::Move;
    const bool deleting = status_.type == ops::OpType::RecycleDelete
                       || status_.type == ops::OpType::RealDelete;
    const uint64_t partial_failed = partial ? status_.failed_items : 0;
    // A delete counts what it removed: items it skipped are neither.
    const uint64_t partial_done = deleting ? status_.completed_items
        : status_.total_items > partial_failed ? status_.total_items - partial_failed : 0;
    const bool restoring = status_.type == ops::OpType::RestoreRecycle;
    const bool emptying = status_.type == ops::OpType::EmptyRecycle;
    // 新建 and 重命名 go through the same window (opened from the status pill)
    // and must not read as a copy.
    const bool creating = status_.type == ops::OpType::CreateFolder
                       || status_.type == ops::OpType::CreateTextFile;
    const bool renaming = status_.type == ops::OpType::Rename
                       || status_.type == ops::OpType::BatchRename;
    const bool byte_basis = status_.speed_basis == ops::OpSpeedBasis::Bytes;
    const ops::OpSpeedBasis shown_basis = status_.speed_basis == ops::OpSpeedBasis::None
        ? ops::OpSpeedBasis::Bytes : status_.speed_basis;

    // Colours: the accent carries the
    // progress; paused, waiting and failed turn the graph grey. Status colours
    // show only in the title icon and the graph's end dot.
    auto mix = [](D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
        return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a);
    };
    const D2D1_COLOR_F accent = high_contrast ? theme.accent
        : dark_ ? mix(theme.accent, HexColor(0xFFFFFF), 0.28f) : theme.accent;
    const D2D1_COLOR_F link = high_contrast ? theme.accent
        : dark_ ? mix(theme.accent, HexColor(0xFFFFFF), 0.45f) : mix(theme.accent, HexColor(0x000000), 0.2f);
    const D2D1_COLOR_F text3 = WithAlpha(theme.text, dark_ ? 0.544f : 0.446f);
    const D2D1_COLOR_F ok_color = high_contrast ? theme.accent : ThemePackColorOr("success", dark_, dark_ ? HexColor(0x6CCB5F) : HexColor(0x0F7B0F));
    const D2D1_COLOR_F warn_color = high_contrast ? theme.accent : ThemePackColorOr("warning", dark_, dark_ ? HexColor(0xFCE100) : HexColor(0x9D5D00));
    const D2D1_COLOR_F bad_color = high_contrast ? theme.danger : ThemePackColorOr("danger", dark_, dark_ ? HexColor(0xFF99A4) : HexColor(0xC42B1C));
    const D2D1_COLOR_F track = high_contrast ? WithAlpha(theme.text, 0.12f)
        : dark_ ? HexColor(0xFFFFFF, 0.06f) : HexColor(0x000000, 0.045f);
    const D2D1_COLOR_F stroke = high_contrast ? theme.text
        : dark_ ? HexColor(0xFFFFFF, 0.0698f) : HexColor(0x000000, 0.0578f);
    AdvanceDisplayPercent();
    const float displayed_percent = display_percent_;
    const float fraction = displayed_percent < 0.0f ? 0.0f
        : std::clamp(displayed_percent / 100.0f, 0.0f, 1.0f);
    const bool list_mode = board_.has_value() && !authorization;

    const uint64_t item_count = status_.total_items > 0 ? status_.total_items
        : (std::max)(status_.completed_items, static_cast<uint64_t>(1));
    const std::wstring items_suffix = l10n::Get(l10n::StringId::OpItemsSuffix);
    std::wstring title;
    if (emptying) {
        if (failed) title = l10n::Get(l10n::StringId::OpCannotEmpty);
        else if (completed) title = l10n::Get(l10n::StringId::OpEmptied);
        else title = l10n::Get(l10n::StringId::OpEmptying);
    } else if (failed && (creating || renaming)) {
        title = l10n::Get(renaming ? l10n::StringId::CannotRename
            : status_.type == ops::OpType::CreateFolder ? l10n::StringId::CannotCreateFolder
            : l10n::StringId::CannotCreateFile);
    } else if (completed && (creating || renaming)) {
        title = l10n::Get(creating ? l10n::StringId::OpCreatedPrefix : l10n::StringId::OpRenamedPrefix) +
            pulse::format::GroupedInt((std::max)(status_.completed_items, static_cast<uint64_t>(1))) +
            items_suffix;
    } else if (!paused && !scanning && (creating || renaming)) {
        title = l10n::Get(creating ? l10n::StringId::OpCreatingPrefix : l10n::StringId::OpRenamingPrefix) +
            pulse::format::GroupedInt(item_count) + items_suffix;
    } else if (partial) {
        title = FormatCounts(deleting ? l10n::StringId::OpDeletePartialTitle
                             : moving ? l10n::StringId::OpMovePartialTitle : l10n::StringId::OpCopyPartialTitle,
                             partial_done, partial_failed);
    } else if (failed) {
        title = l10n::Get(deleting ? l10n::StringId::OpDeleteFailed : restoring ? l10n::StringId::OpRestoreFailed
            : moving ? l10n::StringId::OpMoveFailed : l10n::StringId::OpCopyFailed);
    } else if (completed) {
        title = l10n::Get(deleting ? l10n::StringId::OpDeletedPrefix : restoring ? l10n::StringId::OpRestoredPrefix
            : moving ? l10n::StringId::OpMovedPrefix : l10n::StringId::OpCopiedPrefix)
            + pulse::format::GroupedInt(status_.completed_items) + items_suffix;
    } else if (authorization) {
        // The title says what needs it.
        title = l10n::Get(status_.type == ops::OpType::Copy ? l10n::StringId::OpAuthTitleCopy
            : moving ? l10n::StringId::OpAuthTitleMove
            : deleting ? l10n::StringId::OpAuthTitleDelete
                       : l10n::StringId::OpAuthorizationRequired);
    } else if (paused && !pausing) {
        title = l10n::Get(deleting ? l10n::StringId::OpDeletePaused : restoring ? l10n::StringId::OpRestorePaused
            : moving ? l10n::StringId::OpMovePaused : l10n::StringId::OpCopyPaused);
    } else if (!status_.enumeration_complete) {
        title = l10n::Get(deleting ? l10n::StringId::OpDeleting : l10n::StringId::OpCopying);
    } else if (scanning) {
        title = l10n::Get(l10n::StringId::OpPreparingList);
    } else {
        title = l10n::Get(deleting ? l10n::StringId::OpDeletingPrefix : restoring ? l10n::StringId::OpRestoringPrefix
            : moving ? l10n::StringId::OpMovingPrefix : l10n::StringId::OpCopyingPrefix)
            + pulse::format::GroupedInt(item_count) + items_suffix;
    }
    if (status_.external) title = ExternalOperationDisplayTitle(status_);
    if (preparation_only_)
        title = l10n::Get(l10n::StringId::Delete) + L" · " + l10n::Get(l10n::StringId::OpPreparing);
    // Title, with a status icon once the task has ended.
    StatusIcon title_icon = StatusIcon::None;
    D2D1_COLOR_F icon_color = ok_color;
    if (authorization) title_icon = StatusIcon::None;
    else if (partial) { title_icon = StatusIcon::Warning; icon_color = bad_color; }
    else if (failed) { title_icon = StatusIcon::Error; icon_color = bad_color; }
    else if (completed) title_icon = StatusIcon::Ok;
    const float title_x = title_icon == StatusIcon::None ? kPadX : kPadX + 24.0f;
    const float title_right = chrome.minimize.left / s - 8.0f;
    if (title_icon != StatusIcon::None)
        DrawStatusIcon(dc, title_icon, kPadX, 12.0f, s, icon_color, dark_ && !high_contrast);
    DrawEllipsizedText(compositor_, title_format_.get(), Rect(s, title_x, 8, title_right - title_x, 24),
                       title, theme.text);

    // Route: one line of text, source → destination.
    const std::wstring src = status_.source_label.empty()
        ? l10n::Get(l10n::StringId::OpSourceShort) : status_.source_label;
    const bool two_ends = (!status_.destination_label.empty() && !deleting && !emptying && !restoring
                       && !creating && !renaming) || deleting;
    if (!status_.external || !status_.source_label.empty()) {
        const float y = 34.0f, h = 16.0f;
        if (emptying) {
            if (TransferShowsEmptyingSubtitle(status_))
                DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX, y, content_w, h),
                                   l10n::Get(l10n::StringId::OpEmptyingSub), theme.text_secondary);
        } else if (status_.external) {
            // Plugin task route (HTML 解压进度): drawn chips, an archive end shows the archive tile.
            const D2D1_COLOR_F folder = high_contrast ? theme.accent : ThemePackColorOr("iconFolder", dark_, dark_ ? HexColor(0xFFCD70) : HexColor(0xD8A43E));
            const D2D1_COLOR_F chip = WithAlpha(theme.text, high_contrast ? 0.0f : dark_ ? 0.07f : 0.045f);
            const bool has_destination = !status_.destination_label.empty();
            constexpr float icon_w = 14.0f, chip_pad = 7.0f, arrow_w = 20.0f;
            const float chrome_w = (icon_w + 5.0f + chip_pad * 2.0f) * (has_destination ? 2.0f : 1.0f) +
                                   (has_destination ? arrow_w : 0.0f);
            float a = TextWidth(factory, label_format_.get(), src) / s + 1.0f;
            float b = has_destination ? TextWidth(factory, label_format_.get(), status_.destination_label) / s + 1.0f : 0.0f;
            const float avail = (std::max)(40.0f, content_w - chrome_w);
            if (a + b > avail) {
                const float half = avail * 0.5f;
                if (!has_destination) a = avail;
                else if (a < half) b = avail - a;
                else if (b < half) a = avail - b;
                else { a = half; b = half; }
            }
            auto end = [&](float x, const std::wstring& label, float text_w) {
                const float w = chip_pad * 2.0f + icon_w + 5.0f + text_w;
                painter_.FillRoundedRect(Rect(s, x, y - 2.0f, w, h + 4.0f), ScaleDip(s, 5.0f), chip);
                const auto icon = Rect(s, x + chip_pad, y + 1.0f, icon_w, icon_w);
                if (LooksLikeArchive(label) && !high_contrast)
                    DrawProductTile(dc, icon, ProductArt::SevenZip, theme.accent, StoreIcon::Box);
                else DrawStoreIcon(dc, LooksLikeArchive(label) ? StoreIcon::Box : StoreIcon::Folder, icon, folder, 1.3f);
                DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, x + chip_pad + icon_w + 5.0f, y, text_w, h), label, theme.text);
                return x + w;
            };
            float x = end(kPadX, src, a);
            if (has_destination) {
                DrawStoreIcon(dc, StoreIcon::ChevronRight, Rect(s, x + 4.0f, y + 2.0f, 12.0f, 12.0f), text3, 1.4f);
                end(x + arrow_w, status_.destination_label, b);
            }
        } else if (two_ends) {
            const std::wstring arrow = L"\xE72A";
            const bool to_bin = status_.type == ops::OpType::RecycleDelete;
            const std::wstring destination = deleting
                ? l10n::Get(to_bin ? l10n::StringId::RecycleBin : l10n::StringId::PermanentDelete)
                : status_.destination_label;
            const float arrow_w = TextWidth(factory, label_format_.get(), arrow) / s + 8.0f;
            constexpr float icon_w = 14.0f;
            constexpr float icon_gap = 5.0f;
            const float path_icons_w = icon_w * 2.0f + icon_gap * 2.0f;
            float a = TextWidth(factory, label_format_.get(), src) / s + 1.0f;
            float b = TextWidth(factory, label_format_.get(), destination) / s + 1.0f;
            const float avail = content_w - arrow_w - path_icons_w;
            if (a + b > avail) {
                const float half = avail * 0.5f;
                if (a < half) b = avail - a;
                else if (b < half) a = avail - b;
                else { a = half; b = half; }
            }
            const D2D1_COLOR_F folder = high_contrast ? theme.accent
                : ThemePackColorOr("iconFolder", dark_, dark_ ? HexColor(0xFFCD70) : HexColor(0xBCA270));
            const D2D1_COLOR_F destination_icon = deleting
                ? (high_contrast ? theme.accent : bad_color) : folder;
            float x = kPadX;
            painter_.DrawGlyphWithFormat(L"\xE8B7", Rect(s, x, y, icon_w, h), folder, glyph_format_.get());
            x += icon_w + icon_gap;
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, x, y, a, h), src, theme.text);
            x += a;
            painter_.DrawGlyphWithFormat(arrow, Rect(s, x, y, arrow_w, h), text3, glyph_format_.get());
            x += arrow_w;
            painter_.DrawGlyphWithFormat(deleting ? L"\xE74D" : L"\xE8B7",
                Rect(s, x, y, icon_w, h), destination_icon, glyph_format_.get());
            x += icon_w + icon_gap;
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, x, y, b, h), destination, theme.text);
        } else {
            const D2D1_COLOR_F folder = high_contrast ? theme.accent
                : ThemePackColorOr("iconFolder", dark_, dark_ ? HexColor(0xFFCD70) : HexColor(0xBCA270));
            painter_.DrawGlyphWithFormat(L"\xE8B7", Rect(s, kPadX, y, 14, h), folder, glyph_format_.get());
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX + 19, y, content_w - 19, h),
                               src, theme.text);
        }
    }

    // Title-bar buttons.
    fluent::ControlState minimize{};
    minimize.hovered = hover_ == 2;
    minimize.pressed = pressed_ == 2;
    painter_.DrawTitleBarButton(chrome.minimize, fluent::TitleBarButtonRole::Minimize, {}, minimize);
    fluent::ControlState close{};
    close.hovered = hover_ == 1;
    close.pressed = pressed_ == 1;
    painter_.DrawTitleBarButton(chrome.close, fluent::TitleBarButtonRole::Close, {}, close);

    const double live_speed = status_.speed_basis == ops::OpSpeedBasis::Items
        ? status_.items_per_second : status_.bytes_per_second;
    const double peak_speed = status_.speed_basis == ops::OpSpeedBasis::Items
        ? status_.peak_items_per_second : status_.peak_bytes_per_second;
    const ULONGLONG end_tick = task_end_tick_ != 0 ? task_end_tick_ : now;
    const uint64_t elapsed_ms = task_start_tick_ != 0 && end_tick > task_start_tick_
        ? end_tick - task_start_tick_ : 0;
    const double elapsed_s = static_cast<double>(elapsed_ms) / 1000.0;
    const bool child_work = TransferHasChildWork(status_);
    // A folder delete's percentage counts selected top-level items, so it can sit at
    // 0% while thousands of children go. Until there is an estimate of the whole
    // tree, the large number is the child count and the line below says what is left.
    const bool count_hero = child_work && !completed && !failed && [&] {
        const auto stage = TransferEtaStage(status_, now);
        return stage == ops::EtaStage::Learning || stage == ops::EtaStage::Unknown;
    }();
    const double done_amount = byte_basis ? static_cast<double>(status_.transferred_bytes)
        : static_cast<double>(child_work ? status_.eta_detail.processed_items : status_.completed_items);
    const double average = elapsed_s >= 0.25 ? done_amount / elapsed_s : 0.0;

    // Keep the initial settle period. A workload ETA includes per-item work,
    // so its valid countdown can exceed remaining-bytes / MB/s for tiny files.
    // External/other backends retain the byte-rate sanity check.
    const uint64_t left_bytes = status_.total_bytes > status_.transferred_bytes
        ? status_.total_bytes - status_.transferred_bytes : 0;
    const double rate_eta = byte_basis && status_.bytes_per_second > 0.0
        ? static_cast<double>(left_bytes) / status_.bytes_per_second : 0.0;
    const bool workload_eta = !status_.external && (status_.type == ops::OpType::Copy ||
        status_.type == ops::OpType::Move || status_.type == ops::OpType::RealDelete ||
        status_.type == ops::OpType::RecycleDelete);
    const bool eta_unsettled = elapsed_ms < 3000 ||
        (!workload_eta && rate_eta > 0.0 && static_cast<double>(status_.eta_seconds) > rate_eta * 4.0 + 30.0);
    const auto advisory_eta = TransferAdvisoryEtaText(status_, now, [](uint64_t seconds) { return FormatDuration(seconds); });
    const std::wstring time_text = status_.external && status_.external_outcome == ops::ExternalOutcome::Cancelled ? l10n::Get(l10n::StringId::Canceled)
        : status_.external && status_.external_outcome == ops::ExternalOutcome::Partial ? l10n::Get(l10n::StringId::OpPartialBadge)
        : partial ? std::wstring(L"\x2014")
        : failed ? l10n::Get(l10n::StringId::OpIncomplete)
        : completed ? l10n::Get(l10n::StringId::OpCompleted)
        : paused ? l10n::Get(l10n::StringId::OpPaused)
        : waiting ? l10n::Get(l10n::StringId::OpWaiting)
        : emptying ? l10n::Get(l10n::StringId::OpEmptying)
        : status_.phase == ops::OpPhase::Verifying ? l10n::Get(l10n::StringId::Verifying)
        : advisory_eta ? *advisory_eta
        : status_.speed_basis == ops::OpSpeedBasis::None ? l10n::Get(l10n::StringId::OpNoEstimate)
        : status_.eta_seconds == 0 || eta_unsettled ? l10n::Get(l10n::StringId::OpEstimating)
        : l10n::Get(l10n::StringId::OpApprox) + FormatDuration(status_.eta_seconds);
    const uint64_t remain_items = status_.total_items > status_.completed_items
        ? status_.total_items - status_.completed_items : 0;
    std::wstring remain_text;
    if (status_.total_items > 0) {
        if (byte_basis && status_.total_bytes > 0)
            remain_text = pulse::format::GroupedInt(remain_items) + l10n::Get(l10n::StringId::OpCountBytes)
                + pulse::format::ByteSize(left_bytes) + L")";
        else remain_text = pulse::format::GroupedInt(remain_items) + l10n::Get(l10n::StringId::OpCountSuffix);
    }
    const std::wstring remain_line = finishing_copy ? std::wstring()
        : count_hero ? (remain_text.empty() ? std::wstring()
            : l10n::Get(l10n::StringId::OpRemainingShort) + L" " + remain_text)
        : child_work
        ? l10n::Get(l10n::StringId::OpProcessedItems) + L" " + pulse::format::GroupedInt(status_.eta_detail.processed_items) +
            l10n::Get(l10n::StringId::OpCountSuffix)
        : remain_text.empty() || (failed && remain_items == 0) ? std::wstring()
        : l10n::Get(status_.enumeration_complete ? l10n::StringId::OpRemainingShort : l10n::StringId::OpDiscoveredPending) + L" " + remain_text;
    const std::wstring dot = L"  \x00B7  ";
    const std::wstring took = l10n::Get(l10n::StringId::OpTookLead) + FormatElapsed(elapsed_ms / 1000);

    const bool task_steps = ShowsTaskSteps(status_);
    const float route_reduction = (status_.external && status_.source_label.empty() ? 18.0f : 0.0f) -
        (task_steps ? kTaskStepsH : 0.0f);
    const bool compact_progress = CompactTaskProgress(status_);
    if (task_steps) {
        // 1 解压到临时位置 ——— 2 写入目标: done steps carry a check, the current one is filled.
        const float y = 58.0f - (status_.source_label.empty() ? 18.0f : 0.0f) + 2.0f;
        const float step_dot = 16.0f;
        const size_t count = status_.external_steps.size();
        const size_t current = (std::max<size_t>)(status_.external_step, 1);
        std::vector<float> label_w;
        float total = 0.0f;
        for (const auto& step : status_.external_steps) {
            label_w.push_back(TextWidth(factory, label_format_.get(), step) / s + 1.0f);
            total += step_dot + 6.0f + label_w.back();
        }
        const float line_w = count > 1 ? (std::max)(16.0f, (std::min)(56.0f, (content_w - total) / static_cast<float>(count - 1) - 16.0f)) : 0.0f;
        float x = kPadX;
        for (size_t i = 0; i < count; ++i) {
            const bool done = i + 1 < current, on = i + 1 == current;
            const auto circle = Rect(s, x, y, step_dot, step_dot);
            const auto ellipse = D2D1::Ellipse(D2D1::Point2F((circle.left + circle.right) * 0.5f, (circle.top + circle.bottom) * 0.5f),
                                               ScaleDip(s, step_dot * 0.5f - 0.5f), ScaleDip(s, step_dot * 0.5f - 0.5f));
            ComPtr<ID2D1SolidColorBrush> brush;
            if (SUCCEEDED(dc->CreateSolidColorBrush(done || on ? accent : text3, &brush))) {
                if (done || on) dc->FillEllipse(ellipse, brush.get());
                else dc->DrawEllipse(ellipse, brush.get(), ScaleDip(s, 1.2f));
            }
            const D2D1_COLOR_F on_accent = high_contrast ? theme.bg : HexColor(0xFFFFFF);
            if (done) DrawStoreIcon(dc, StoreIcon::Check, Rect(s, x + 3.0f, y + 3.0f, 10.0f, 10.0f), on_accent, 2.0f);
            else painter_.DrawText(std::to_wstring(i + 1), Rect(s, x, y - 1.0f, step_dot, step_dot + 2.0f), label_format_.get(),
                                   on ? on_accent : text3, fluent::HorizontalAlignment::Center);
            x += step_dot + 6.0f;
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, x, y - 1.0f, label_w[i], 18.0f),
                               status_.external_steps[i], on ? theme.text : done ? theme.text_secondary : text3);
            x += label_w[i] + 8.0f;
            if (i + 1 < count) {
                painter_.FillRoundedRect(Rect(s, x, y + step_dot * 0.5f - 0.75f, line_w, 1.5f), ScaleDip(s, 0.75f),
                                         done ? accent : track);
                x += line_w + 8.0f;
            }
        }
    }
    const float hero_y = 58.0f - route_reduction;
    const float graph_top = 110.0f - route_reduction;
    const float graph_h = compact_progress ? 4.0f : 64.0f;
    const float rows_top = graph_top + graph_h + 8.0f;
    const float row_h = 18.0f;
    const bool indeterminate = TransferIndeterminate(status_);
    const bool unknown_terminal_progress = TransferTerminal(status_) && displayed_percent < 0.0f;

    if (preparation_only_) {
        DrawEllipsizedText(compositor_, value_format_.get(),
            Rect(s, kPadX, hero_y + 10.0f, content_w, 24.0f),
            l10n::Get(l10n::StringId::OpPreparingList), theme.text);
        DrawEllipsizedText(compositor_, label_format_.get(),
            Rect(s, kPadX, graph_top + 12.0f, content_w, row_h),
            pulse::format::GroupedInt(status_.total_items) + items_suffix, theme.text_secondary);
    } else if (authorization) {
        // Permission view (HTML 1j): the shield beside a two-line message in
        // place of the numbers and the graph. The first line says what is
        // needed or what went wrong; the second, while Windows asks, that it
        // asks once for the whole operation, otherwise which item is waiting.
        DrawStatusIcon(dc, StatusIcon::Shield, kPadX, hero_y + 2.0f, s, warn_color, false);
        const std::wstring explanation = requesting
            ? l10n::Get(l10n::StringId::OpAuthorizationPrompt)
            : status_.last_error.empty() ? l10n::Get(l10n::StringId::OpAuthNotGrantedShort)
                                        : l10n::ServiceErrorText(status_.last_error);
        DrawEllipsizedText(compositor_, chip_format_.get(),
            Rect(s, kPadX + 24, hero_y, content_w - 24, 20), explanation, theme.text);
        const std::wstring detail = requesting
            ? l10n::Get(l10n::StringId::OpAuthorizationOnce)
            : l10n::Get(l10n::StringId::OpItemPrefix) + (status_.current_item.empty() ? src : status_.current_item);
        DrawEllipsizedText(compositor_, label_format_.get(),
            Rect(s, kPadX + 24, hero_y + 22, content_w - 24, row_h), detail, theme.text_secondary);
        if (requesting && !status_.current_item.empty())
            DrawEllipsizedText(compositor_, label_format_.get(),
                Rect(s, kPadX + 24, hero_y + 22 + row_h, content_w - 24, row_h),
                l10n::Get(l10n::StringId::OpItemPrefix) + status_.current_item, text3);
    } else if (ShowsTaskCallout(status_)) {
        // The plugin said what went wrong and what stayed safe (HTML 解压失败).
        const std::wstring headline = status_.last_error.empty()
            ? l10n::Get(status_.external_outcome == ops::ExternalOutcome::Partial ? l10n::StringId::OpPartialBadge : l10n::StringId::OpFailed)
            : l10n::ServiceErrorText(status_.last_error);
        std::vector<std::wstring> lines;
        for (size_t at = 0; at <= status_.external_detail.size() && lines.size() < 2 && !status_.external_detail.empty();) {
            const size_t end = status_.external_detail.find(L'\n', at);
            lines.push_back(status_.external_detail.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at));
            if (end == std::wstring::npos) break;
            at = end + 1;
        }
        const float box_y = hero_y + 2.0f;
        const float box_h = 12.0f + 20.0f + 18.0f * static_cast<float>(lines.size()) + 10.0f;
        const auto box = Rect(s, kPadX, box_y, content_w, box_h);
        painter_.FillRoundedRect(box, ScaleDip(s, 6.0f), WithAlpha(bad_color, high_contrast ? 0.0f : dark_ ? 0.14f : 0.07f));
        painter_.StrokeRoundedRect(box, ScaleDip(s, 6.0f), WithAlpha(bad_color, high_contrast ? 1.0f : 0.28f));
        DrawStoreIcon(dc, StoreIcon::Warn, Rect(s, kPadX + 12.0f, box_y + 13.0f, 18.0f, 18.0f), bad_color, 1.5f);
        const float text_x = kPadX + 40.0f, text_w = content_w - 52.0f;
        DrawEllipsizedText(compositor_, chip_format_.get(), Rect(s, text_x, box_y + 12.0f, text_w, 20.0f), headline, theme.text);
        for (size_t i = 0; i < lines.size(); ++i)
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, text_x, box_y + 32.0f + 18.0f * static_cast<float>(i), text_w, 18.0f),
                               lines[i], theme.text_secondary);
        float below = box_y + box_h;
        if (!status_.external_assurance.empty()) {
            const float y = below + 10.0f;
            DrawStoreIcon(dc, StoreIcon::Shield, Rect(s, kPadX + 1.0f, y + 1.0f, 15.0f, 15.0f), ok_color, 1.4f);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX + 23.0f, y, content_w - 23.0f, row_h),
                               status_.external_assurance, theme.text);
            below = y + row_h;
        }
        if (!status_.external_log.empty()) {
            const size_t count = TextLines(status_.external_log, 3);
            const auto block = Rect(s, kPadX, below + 10.0f, content_w, 16.0f + kTaskLogLineH * static_cast<float>(count));
            painter_.FillRoundedRect(block, ScaleDip(s, 6.0f), track);
            size_t at = 0;
            for (size_t line = 0; line < count; ++line) {
                const size_t end = status_.external_log.find(L'\n', at);
                const std::wstring text = status_.external_log.substr(at, end == std::wstring::npos ? std::wstring::npos : end - at);
                DrawEllipsizedText(compositor_, mono_format_.get() ? mono_format_.get() : label_format_.get(),
                    Rect(s, kPadX + 10.0f, below + 18.0f + kTaskLogLineH * static_cast<float>(line), content_w - 20.0f, kTaskLogLineH),
                    text, theme.text_secondary);
                if (end == std::wstring::npos) break;
                at = end + 1;
            }
        }
    } else if (!list_mode) {
        // --- Hero: percent on the left, speed or state on the right --------
        const D2D1_RECT_F right_box = Rect(s, dip_w - kPadX - 220.0f, hero_y + 4.0f, 220.0f, 20.0f);
        if (unknown_terminal_progress) {
            DrawEllipsizedText(compositor_, value_format_.get(), Rect(s, kPadX, hero_y + 10.0f, content_w * 0.55f, 20.0f),
                l10n::Get(failed ? l10n::StringId::OpIncomplete : l10n::StringId::OpCompleted), theme.text_secondary);
        } else if (indeterminate) {
            DrawEllipsizedText(compositor_, value_format_.get(), Rect(s, kPadX, hero_y + 10.0f, content_w * 0.55f, 20.0f),
                               l10n::Get(status_.external ? l10n::StringId::OpPreparing : !status_.enumeration_complete && deleting
                                   ? (paused ? l10n::StringId::OpPaused : l10n::StringId::OpDeleting)
                                   : !status_.enumeration_complete ? l10n::StringId::OpScanningAndCopying :
                                   (scanning ? l10n::StringId::OpScanning : l10n::StringId::OpPreparing)),
                               theme.text);
            if (status_.scanned_items > 0) {
                std::wstring found = pulse::format::GroupedInt(status_.scanned_items);
                found += status_.scanned_bytes > 0
                    ? l10n::Get(l10n::StringId::OpCountBytes) + pulse::format::ByteSize(status_.scanned_bytes) + L")"
                    : l10n::Get(l10n::StringId::OpCountSuffix);
                painter_.DrawText(found, right_box, value_format_.get(), theme.text_secondary,
                                  fluent::HorizontalAlignment::Right);
            } else if (status_.total_items > 0) {
                std::wstring found = pulse::format::GroupedInt(status_.total_items);
                found += (byte_basis || scanning) && status_.total_bytes > 0
                    ? l10n::Get(l10n::StringId::OpCountBytes) + pulse::format::ByteSize(status_.total_bytes) + L")"
                    : l10n::Get(l10n::StringId::OpCountSuffix);
                painter_.DrawText(found, right_box, value_format_.get(), theme.text_secondary,
                                  fluent::HorizontalAlignment::Right);
            }
        } else {
            const bool muted = failed || paused || cancelling;
            if (count_hero) {
                const std::wstring count = pulse::format::GroupedInt(status_.eta_detail.processed_items);
                std::wstring unit = l10n::Get(l10n::StringId::OpCountSuffix);
                while (!unit.empty() && unit.front() == L' ') unit.erase(unit.begin());
                const float count_w = TextWidth(factory, pct_format_.get(), count) / s;
                painter_.DrawText(count, Rect(s, kPadX - 1, hero_y, count_w + 4, 44), pct_format_.get(),
                                  muted ? theme.text_secondary : theme.text);
                painter_.DrawText(unit, Rect(s, kPadX + count_w + 3, hero_y + 17, 80, 24), unit_format_.get(),
                                  theme.text_secondary);
            } else {
            const int whole = static_cast<int>(std::floor(fraction * 100.0f + (completed ? 0.5f : 0.0f)));
            const std::wstring pct = std::to_wstring(whole);
            const float pct_w = TextWidth(factory, pct_format_.get(), pct) / s;
            painter_.DrawText(pct, Rect(s, kPadX - 1, hero_y, pct_w + 4, 44), pct_format_.get(),
                              muted ? theme.text_secondary : theme.text);
            painter_.DrawText(L"%", Rect(s, kPadX + pct_w + 1, hero_y + 17, 20, 24), unit_format_.get(),
                              theme.text_secondary);
            }
        }
        if (!indeterminate) {
            std::wstring state;
            if (completed) {
                painter_.DrawText(took, right_box, speed_format_.get(), theme.text,
                                  fluent::HorizontalAlignment::Right);
                if (average > 0.0) {
                    painter_.DrawText(l10n::Get(l10n::StringId::OpAverageLead) + FormatSpeedText(shown_basis, average),
                                      Rect(s, dip_w - kPadX - 220.0f, hero_y + 26.0f, 220.0f, 18.0f),
                                      label_format_.get(), theme.text_secondary, fluent::HorizontalAlignment::Right);
                }
            } else if (failed) {
                if (!unknown_terminal_progress) state = l10n::Get(l10n::StringId::OpIncomplete);
            }
            else if (cancelling) state = l10n::Get(l10n::StringId::OpCancelling);
            else if (pausing) state = l10n::Get(l10n::StringId::OpPausing);
            else if (paused) state = l10n::Get(l10n::StringId::OpPaused);
            else if (waiting) state = l10n::Get(l10n::StringId::OpWaiting);
            else if (finishing_copy) state = time_text;
            else if (status_.external && status_.external_linked != 0)
                painter_.DrawText(l10n::Get(l10n::StringId::OpTaskWritingPrefix) + pulse::format::GroupedInt(item_count) +
                                  items_suffix, right_box, speed_format_.get(), theme.text, fluent::HorizontalAlignment::Right);
            else if (status_.speed_basis == ops::OpSpeedBasis::None) state.clear();
            // A folder delete counts top-level folders in items_per_second; while the
            // children are what is being counted, show their rate (as the details do).
            else if ((child_work ? average : live_speed) <= 0.0) state = l10n::Get(l10n::StringId::OpEstimating);
            else painter_.DrawText(FormatSpeedText(shown_basis, child_work ? average : live_speed), right_box, speed_format_.get(),
                                   theme.text, fluent::HorizontalAlignment::Right);
            if (!state.empty())
                painter_.DrawText(state, right_box, value_format_.get(), paused ? warn_color : theme.text_secondary,
                                  fluent::HorizontalAlignment::Right);
            if (!completed && !failed && !cancelling && status_.speed_basis != ops::OpSpeedBasis::None) {
                const std::wstring sub = status_.external && status_.external_linked != 0
                    ? l10n::Get(l10n::StringId::OpTaskThroughPulse) : paused || waiting ? std::wstring()
                    // "Total unknown" under a large percentage reads as a contradiction; the
                    // details panel still explains why there is no time.
                    : child_work && TransferEtaStage(status_, now) == ops::EtaStage::Unknown ? std::wstring() : time_text;
                // Paused or waiting: the remaining count is already the line under the graph.
                if (!sub.empty() && sub != state) {
                    painter_.DrawText(sub, Rect(s, dip_w - kPadX - 220.0f, hero_y + 26.0f, 220.0f, 18.0f),
                                      label_format_.get(), theme.text_secondary, fluent::HorizontalAlignment::Right);
                }
            }
        }

        // --- Speed graph: a flat track, the area up to the progress ---------
        const auto plot = Rect(s, kPadX, graph_top, content_w, graph_h);
        const float radius = ScaleDip(s, compact_progress ? 2.0f : 4.0f);
        // Without a speed graph the plate holds the same thin capsule bar as every
        // progress bar, centred, so the change to a determinate bar does not jump.
        const auto capsule = compact_progress
            ? plot
            : Rect(s, kPadX + 16.0f, graph_top + graph_h * 0.5f - 2.0f, (std::max)(content_w - 32.0f, 0.0f), 4.0f);
        if (!compact_progress) painter_.FillRoundedRect(plot, radius, track);
        const bool clipped = PushRoundedClip(dc, plot, radius);
        if (indeterminate) {
            fluent::ProgressSpec bar{};
            bar.bounds = capsule;
            bar.indeterminate = true;
            bar.animation_progress = static_cast<float>(now % 1700) / 1700.0f;
            painter_.DrawProgressBar(bar);
        } else if (compact_progress) {
            fluent::ProgressSpec bar{};
            bar.bounds = capsule;
            bar.value = unknown_terminal_progress ? 0.0f : fraction;
            bar.muted = failed || cancelling;
            painter_.DrawProgressBar(bar);
        } else {
            auto tip = graph_.points.empty() ? ops::OpGraphPoint{} : graph_.points.back();
            if (graph_tip_started_ && graph_.points.size() >= 2) {
                // Reveal the measured segment over one sample interval.
                const auto& previous = graph_.points[graph_.points.size() - 2];
                const double t = static_cast<double>(graph_tip_age) / ops::OpSpeedGraph::kIntervalMs;
                tip.x = std::lerp(previous.x, tip.x, static_cast<float>(t));
                tip.v = std::lerp(previous.v, tip.v, t);
            }
            double max_value = tip.v;
            for (size_t i = 0; i + 1 < graph_.points.size(); ++i)
                max_value = (std::max)(max_value, graph_.points[i].v);
            if (graph_.points.size() >= 2 && max_value > 0.0) {
                const float plot_w = plot.right - plot.left;
                const float top = plot.top + ScaleDip(s, 8.0f);
                const float bottom = plot.bottom - ScaleDip(s, 6.0f);
                const double ceiling = max_value * 1.08;
                std::vector<D2D1_POINT_2F> points;
                points.reserve(graph_.points.size());
                const size_t span = (std::max)(graph_.points.size(), kTimeGraphPoints) - 1;
                for (size_t i = 0; i < graph_.points.size(); ++i) {
                    const auto& point = i + 1 == graph_.points.size() ? tip : graph_.points[i];
                    const float x = graph_.by_progress ? plot.left + plot_w * point.x
                        : plot.left + plot_w * static_cast<float>(i) / static_cast<float>(span);
                    const float y = bottom - (bottom - top) * static_cast<float>(point.v / ceiling);
                    points.push_back(D2D1::Point2F(x, y));
                }
                const bool grey = paused || waiting || failed || cancelling;
                const D2D1_COLOR_F line = grey ? text3 : accent;
                const D2D1_COLOR_F fill = WithAlpha(grey ? theme.text : accent,
                                                    grey ? 0.10f : (dark_ ? 0.20f : 0.13f));
                DrawSpeedArea(dc, plot, points, line, fill, s);
                ComPtr<ID2D1SolidColorBrush> dot_brush;
                if (SUCCEEDED(dc->CreateSolidColorBrush(completed ? ok_color : failed ? bad_color : line, &dot_brush)))
                    dc->FillEllipse(D2D1::Ellipse(points.back(), ScaleDip(s, 3.0f), ScaleDip(s, 3.0f)),
                                    dot_brush.get());
            } else {
                fluent::ProgressSpec bar{};
                bar.bounds = capsule;
                bar.value = unknown_terminal_progress ? 0.0f : fraction;
                bar.muted = paused || waiting || failed || cancelling;
                painter_.DrawProgressBar(bar);
            }
        }
        if (clipped) dc->PopLayer();

        // --- Rows under the graph -------------------------------------------
        if (failed) {
            // pulse_shell errors are Simplified; known messages are localized and
            // file names are kept as they are on disk.
            const std::wstring error = status_.last_error.empty() ? l10n::Get(status_.external_outcome == ops::ExternalOutcome::Cancelled ? l10n::StringId::Canceled : status_.external_outcome == ops::ExternalOutcome::Partial ? l10n::StringId::OpPartialBadge : l10n::StringId::OpFailed)
                                                                  : l10n::ServiceErrorText(status_.last_error);
            DrawEllipsizedText(compositor_, chip_format_.get(), Rect(s, kPadX, rows_top + 2, content_w, row_h),
                               error, theme.text);
            std::wstring failure_detail = remain_line;
            if (status_.type == ops::OpType::Copy && TransferStoppedWithError(status_) && status_.total_items > 0) {
                failure_detail = l10n::Get(l10n::StringId::OpCopiedPrefix) +
                    pulse::format::GroupedInt(status_.completed_items) + items_suffix;
                if (status_.total_bytes > 0) failure_detail += dot + pulse::format::ByteSize(status_.transferred_bytes);
            }
            if (!failure_detail.empty())
                DrawEllipsizedText(compositor_, label_format_.get(),
                                   Rect(s, kPadX, rows_top + 2 + row_h, content_w, row_h), failure_detail,
                                   theme.text_secondary);
        } else if (completed) {
            const std::wstring result = !status_.destination_label.empty()
                ? l10n::Get(l10n::StringId::OpDestination) + L": " + status_.destination_label
                : l10n::Get(l10n::StringId::OpAllCompleted);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX, rows_top, content_w, row_h),
                               result, theme.text);
            std::wstring line = pulse::format::GroupedInt(status_.completed_items) + items_suffix;
            if (byte_basis && status_.total_bytes > 0) line += dot + pulse::format::ByteSize(status_.total_bytes);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX, rows_top + row_h, content_w, row_h),
                               line, theme.text_secondary);
        } else {
            std::wstring item_line;
            if (finishing_copy)
                item_line = status_.destination_label.empty() ? std::wstring() :
                    l10n::Get(l10n::StringId::OpDestination) + L": " + status_.destination_label;
            else if (TransferShowsEmptyingSubtitle(status_) && status_.current_item.empty())
                item_line = l10n::Get(l10n::StringId::OpEmptyingSub);
            else if (!status_.external || !status_.current_item.empty() || !status_.source_label.empty())
                // Just the name: the route above already says where. Some backends
                // (permanent delete, authorization) report the full path, which the
                // authorization prompt keeps.
                item_line = l10n::Get(l10n::StringId::OpItemPrefix) +
                (status_.current_item.empty() ? src : status_.external ? status_.current_item : LeafName(status_.current_item));
            std::wstring counter;
            if (status_.total_items > 0 && !scanning && !child_work)
                counter = pulse::format::GroupedInt(status_.completed_items) + L" / " +
                          pulse::format::GroupedInt(status_.total_items);
            const float counter_w = counter.empty() ? 0.0f
                : TextWidth(factory, label_format_.get(), counter) / s + 8.0f;
            DrawEllipsizedText(compositor_, label_format_.get(),
                               Rect(s, kPadX, rows_top, content_w - counter_w, row_h), item_line,
                               scanning ? theme.text_secondary : theme.text);
            if (!counter.empty())
                painter_.DrawText(counter, Rect(s, dip_w - kPadX - counter_w, rows_top, counter_w, row_h),
                                  label_format_.get(), text3, fluent::HorizontalAlignment::Right);
            std::wstring second;
            if (child_work) second = remain_line;
            else if (!status_.enumeration_complete) {
                second = l10n::Get(l10n::StringId::OpCopiedPrefix) +
                    pulse::format::GroupedInt(status_.completed_items) + l10n::Get(l10n::StringId::OpCountSuffix);
                if (byte_basis) second += dot + pulse::format::ByteSize(status_.transferred_bytes);
            } else if (!scanning && !remain_line.empty()) {
                second = remain_line;
            }
            if (!second.empty())
                DrawEllipsizedText(compositor_, label_format_.get(),
                                   Rect(s, kPadX, rows_top + row_h, content_w, row_h), second, theme.text_secondary);
        }
    }

    // --- Failed items (partial failure) --------------------------------------
    const float fail_block = FailureBlockDip();
    failure_buttons_.clear();
    if (list_mode) {
        std::wstring summary = took;
        if (average > 0.0) summary += dot + l10n::Get(l10n::StringId::OpAverageLead) + FormatSpeedText(shown_basis, average);
        DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX, hero_y, content_w, row_h),
                           summary, theme.text_secondary);

        const float list_top = kFailListTop;
        const size_t visible = VisibleFailureRows();
        board_scroll_ = (std::min)(board_scroll_, board_->rows.size() - visible);
        const float list_h = static_cast<float>(visible) * kFailRowH +
                             (board_->unlisted > 0 ? kFailMoreH : 0.0f);
        const auto box = Rect(s, kPadX, list_top, content_w, list_h + 2.0f);
        painter_.StrokeRoundedRect(box, ScaleDip(s, 6.0f), stroke);
        const std::wstring retry_label = l10n::Get(l10n::StringId::RecoveryRetry);
        const std::wstring retrying_label = l10n::Get(l10n::StringId::Retrying);
        const std::wstring done_label = l10n::Get(l10n::StringId::OpCompleted);
        const float retry_w = TextWidth(factory, label_format_.get(), retry_label) / s + 16.0f;
        const float rows_y = list_top + 1.0f;
        for (size_t v = 0; v < visible; ++v) {
            const size_t index = board_scroll_ + v;
            if (index >= board_->rows.size()) break;
            const FailureRow& row = board_->rows[index];
            const float y = rows_y + kFailRowH * static_cast<float>(v);
            if (v > 0) {
                const float line = ScaleDip(s, y);
                painter_.FillRoundedRect(D2D1::RectF(box.left + 1.0f, line, box.right - 1.0f, line + 1.0f), 0,
                                         theme.stroke_divider);
            }
            const bool done = row.state == FailureRow::State::Done;
            painter_.DrawGlyphWithFormat(L"\xE8A5", Rect(s, kPadX + 8, y + 6, 18, 18), theme.text_secondary,
                                         glyph_format_.get());
            const std::wstring name = LeafName(row.failure.source);
            float action_left = kPadX + content_w - 6.0f;
            if (row.state == FailureRow::State::Failed && row.failure.retryable && callbacks_.retry_failed) {
                const auto button = Rect(s, action_left - retry_w, y + (kFailRowH - 24.0f) * 0.5f, retry_w, 24.0f);
                failure_buttons_.push_back({ v, button });
                const bool hot = hover_ == kHitFailRow + static_cast<int>(v);
                const bool down = pressed_ == kHitFailRow + static_cast<int>(v);
                if (hot || down)
                    painter_.FillRoundedRect(button, ScaleDip(s, 4.0f),
                                             WithAlpha(theme.text, down ? 0.06f : (dark_ ? 0.06f : 0.037f)));
                painter_.DrawText(retry_label, button, label_format_.get(), link,
                                  fluent::HorizontalAlignment::Center);
                action_left -= retry_w + 4.0f;
            } else if (row.state == FailureRow::State::Retrying || done) {
                const std::wstring& label = done ? done_label : retrying_label;
                const float w = TextWidth(factory, label_format_.get(), label) / s + 2.0f;
                const D2D1_COLOR_F color = done ? ok_color : theme.text_secondary;
                const float right = action_left - 2.0f;
                painter_.DrawText(label, Rect(s, right - w, y, w, kFailRowH), label_format_.get(), color,
                                  fluent::HorizontalAlignment::Right);
                if (done)
                    painter_.DrawGlyphWithFormat(L"\xE73E", Rect(s, right - w - 18.0f, y, 14, kFailRowH), color,
                                                 glyph_format_.get());
                action_left = right - w - (done ? 22.0f : 4.0f);
            }
            const float text_x = kPadX + 34.0f;
            const float text_w = (std::max)(action_left - text_x - 6.0f, 0.0f);
            DrawEllipsizedText(compositor_, chip_format_.get(), Rect(s, text_x, y + 6, text_w, 18),
                               name, theme.text);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, text_x, y + 25, text_w, 18),
                               done ? done_label : row.failure.reason,
                               done ? ok_color : row.state == FailureRow::State::Retrying
                                   ? theme.text_secondary : bad_color);
        }
        if (board_->unlisted > 0) {
            const float y = rows_y + kFailRowH * static_cast<float>(visible);
            const float line = ScaleDip(s, y);
            painter_.FillRoundedRect(D2D1::RectF(box.left + 1.0f, line, box.right - 1.0f, line + 1.0f), 0,
                                     theme.stroke_divider);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX + 10, y, content_w - 20, kFailMoreH),
                               FormatCounts(l10n::StringId::OpMoreFailures, board_->unlisted), text3);
        }
        if (board_->rows.size() > visible && visible > 0) {
            // Wheel-scrolled: a thin thumb shows where the view is.
            const float track_h = static_cast<float>(visible) * kFailRowH - 8.0f;
            const float thumb = (std::max)(16.0f, track_h * static_cast<float>(visible) /
                                                      static_cast<float>(board_->rows.size()));
            const float at = rows_y + 4.0f + (track_h - thumb) * static_cast<float>(board_scroll_) /
                             static_cast<float>(board_->rows.size() - visible);
            painter_.FillRoundedRect(Rect(s, kPadX + content_w - 6.0f, at, 2.0f, thumb), ScaleDip(s, 1.0f),
                                     WithAlpha(theme.text, 0.25f));
        }
    }

    // --- Details: a two-column label / value list ------------------------------
    if (ShowsTransferDetails(status_, detailed_) && !authorization && !preparation_only_) {
        const float top = kContentH + fail_block - TaskLayoutReduction(status_);
        painter_.FillRoundedRect(Rect(s, kPadX, top, content_w, kDetailsBlockH - 12.0f), ScaleDip(s, 6.0f),
                                 WithAlpha(theme.text, dark_ ? 0.08f : 0.04f));
        const std::wstring detail_labels[6] = {
            l10n::Get(l10n::StringId::OpProcessedItems), l10n::Get(l10n::StringId::OpTransferredBytes),
            l10n::Get(l10n::StringId::OpAverageSpeed), l10n::Get(l10n::StringId::OpPeakSpeed),
            l10n::Get(l10n::StringId::OpElapsed), l10n::Get(l10n::StringId::OpRemainingTime) };
        const std::wstring detail_values[6] = {
            child_work ? pulse::format::GroupedInt(status_.eta_detail.processed_items) : status_.total_items > 0
                ? pulse::format::GroupedInt(status_.completed_items) + L" / " + pulse::format::GroupedInt(status_.total_items)
                : pulse::format::GroupedInt(status_.completed_items),
            byte_basis && status_.total_bytes > 0
                ? pulse::format::ByteSize(status_.transferred_bytes) + L" / " + pulse::format::ByteSize(status_.total_bytes)
                : std::wstring(L"\x2014"),
            average > 0.0 ? FormatSpeedText(shown_basis, average) : std::wstring(L"\x2014"),
            peak_speed > 0.0 ? FormatSpeedText(shown_basis, peak_speed) : std::wstring(L"\x2014"),
            FormatElapsed(elapsed_ms / 1000), time_text };
        const float col_w = (content_w - 24.0f - 16.0f) * 0.5f;
        for (int i = 0; i < 6; ++i) {
            const float x = kPadX + 12.0f + (col_w + 16.0f) * static_cast<float>(i % 2);
            const float y = top + 10.0f + 24.0f * static_cast<float>(i / 2);
            const float value_w = (std::min)(col_w * 0.66f,
                TextWidth(factory, label_format_.get(), detail_values[i]) / s + 1.0f);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, x, y, col_w - value_w - 8.0f, 18), detail_labels[i],
                               theme.text_secondary);
            DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, x + col_w - value_w, y, value_w, 18), detail_values[i],
                               theme.text);
        }
    }

    // --- Other operations -------------------------------------------------
    // Each other task running or queued: what it works on, how far, and its
    // own pause and cancel. A row needing a choice comes first.
    if (const size_t rows = TaskStripRows(); rows > 0) {
        const float strip_top = height / s - kFooterH - TaskStripDip();
        const float line = ScaleDip(s, strip_top);
        painter_.FillRoundedRect(D2D1::RectF(0, line, width, line + 1.0f), 0, theme.stroke_divider);
        const auto px = [&](D2D1_RECT_F r) { return D2D1::RectF(r.left * s, r.top * s, r.right * s, r.bottom * s); };
        for (size_t i = 0; i < rows; ++i) {
            const ops::OpStatus& task = other_tasks_[i];
            const auto g = TaskRow(i);
            const int base = kHitTaskRow + static_cast<int>(i) * 4;
            const bool task_queued = task.phase == ops::OpPhase::Queued;
            const bool task_choice = TaskStripRank(task) == 0;
            const bool task_paused = StripShowsPaused(task);
            const bool task_deleting = task.type == ops::OpType::RecycleDelete || task.type == ops::OpType::RealDelete;
            const auto hover_fill = [&](int id) {
                return WithAlpha(theme.text, pressed_ == id ? 0.06f : (dark_ ? 0.06f : 0.037f));
            };
            if (!task_queued && (hover_ == base || pressed_ == base))
                painter_.FillRoundedRect(px(g.row), ScaleDip(s, 4.0f), hover_fill(base));
            const float y = g.row.top - 2.0f;
            const StoreIcon kind = task_choice ? StoreIcon::Warn : task.type == ops::OpType::Move ? StoreIcon::Cut
                : task_deleting ? StoreIcon::Trash : StoreIcon::Copy;
            DrawStoreIcon(dc, kind, Rect(s, kPadX, y + 6.0f, 16.0f, 16.0f),
                          task_choice ? warn_color : theme.text_secondary, 1.3f);

            // Buttons: pause / resume, cancel.
            for (int part = 1; part <= 2; ++part) {
                if (part == 1 && !g.has_pause) continue;
                const auto bounds = px(part == 1 ? g.pause : g.cancel);
                const int id = base + part;
                if (hover_ == id || pressed_ == id)
                    painter_.FillRoundedRect(bounds, ScaleDip(s, 4.0f), hover_fill(id));
                const D2D1_COLOR_F mark = part == 2 && hover_ == id ? bad_color : theme.text_secondary;
                if (part == 1) {
                    DrawPausePlayMark(dc, task_paused, bounds, ScaleDip(s, 10.0f), mark);
                } else {
                    const float cx = (g.cancel.left + g.cancel.right) * 0.5f, cy = (g.cancel.top + g.cancel.bottom) * 0.5f;
                    DrawStoreIcon(dc, StoreIcon::Close, Rect(s, cx - 6.0f, cy - 6.0f, 12.0f, 12.0f), mark, 1.4f);
                }
            }

            // State on the right of the first line, name on the left.
            const float right = (g.has_pause ? g.pause.left : g.cancel.left) - 6.0f;
            const float pct = OperationDisplayPercent(task);
            const std::wstring state = task_choice ? l10n::Get(l10n::StringId::OpNeedsChoice)
                : task_paused ? l10n::Get(l10n::StringId::OpPaused)
                : task_queued ? l10n::Get(l10n::StringId::OpQueuedWaiting)
                : pct >= 0.0f ? std::to_wstring(static_cast<int>(std::floor(pct))) + L"%" : std::wstring();
            const float state_w = state.empty() ? 0.0f : TextWidth(factory, label_format_.get(), state) / s + 2.0f;
            if (!state.empty())
                painter_.DrawText(state, Rect(s, right - state_w, y + 4.0f, state_w, 18.0f), label_format_.get(),
                                  task_choice ? warn_color : theme.text_secondary, fluent::HorizontalAlignment::Right);
            const float name_x = kPadX + 26.0f;
            const std::wstring name = task.source_label.empty()
                ? l10n::Get(l10n::StringId::OpSourceShort) : task.source_label;
            DrawEllipsizedText(compositor_, chip_format_.get(),
                               Rect(s, name_x, y + 4.0f, (std::max)(right - state_w - 8.0f - name_x, 0.0f), 18.0f),
                               name, theme.text);
            // Second line: its progress, or why it waits.
            if (task_queued) {
                const auto reason = task_paused ? l10n::StringId::OpQueuedHeld
                    : task.wait_reason == ops::OpWaitReason::SamePlace ? l10n::StringId::OpWaitSamePlace
                    : task.wait_reason == ops::OpWaitReason::LanesFull ? l10n::StringId::OpWaitLanesFull
                    : task.wait_reason == ops::OpWaitReason::NetworkTurn ? l10n::StringId::OpWaitNetworkTurn
                    : l10n::StringId::OpWaitTurn;
                DrawEllipsizedText(compositor_, label_format_.get(),
                                   Rect(s, name_x, y + 23.0f, (std::max)(right - name_x, 0.0f), 16.0f),
                                   l10n::Get(reason), text3);
            } else {
                fluent::ProgressSpec bar{};
                bar.bounds = Rect(s, name_x, y + 28.0f, (std::max)(right - name_x, 0.0f), 4.0f);
                bar.value = pct < 0.0f ? 0.0f : std::clamp(pct / 100.0f, 0.0f, 1.0f);
                bar.paused = task_paused || task_choice;
                bar.indeterminate = pct < 0.0f && !bar.paused;
                bar.animation_progress = static_cast<float>(GetTickCount64() % 1700) / 1700.0f;
                painter_.DrawProgressBar(bar);
            }
        }
        if (TaskStripHasMoreLine()) {
            // Collapsed: "+N more", which shows them all. Expanded: "show less"
            // (with what still does not fit counted in front of it).
            std::wstring more;
            if (other_task_count_ > rows)
                more = l10n::Get(l10n::StringId::OpMoreTasksPrefix) +
                    pulse::format::GroupedInt(other_task_count_ - rows) + l10n::Get(l10n::StringId::OpMoreTasksSuffix);
            if (strip_expanded_) more += (more.empty() ? L"" : L" · ") + l10n::Get(l10n::StringId::OpStripShowLess);
            const auto more_line = TaskMoreLine();
            const bool hot = hover_ == kHitTaskMore || pressed_ == kHitTaskMore;
            if (hot) painter_.FillRoundedRect(Rect(s, more_line.left, more_line.top, more_line.right - more_line.left, more_line.bottom - more_line.top),
                                              ScaleDip(s, 4.0f), WithAlpha(theme.text, dark_ ? 0.06f : 0.037f));
            DrawEllipsizedText(compositor_, label_format_.get(),
                               Rect(s, kPadX + 26.0f, more_line.top + 1.0f, content_w - 26.0f, 16.0f), more, link);
        }
    }

    // --- Footer -----------------------------------------------------------
    const float footer_top = height - ScaleDip(s, kFooterH);
    painter_.FillRoundedRect(D2D1::RectF(0, footer_top, width, height), 0,
        OpFooter(hwnd_, backdrop_enabled_, dark_));
    painter_.FillRoundedRect(D2D1::RectF(0, footer_top, width, footer_top + 1.0f), 0, theme.stroke_divider);
    if (success_dismiss_at_ != 0 && auto_close_) {
        const auto animation_now = motion::NowMs();
        const float remaining = std::clamp(
            static_cast<float>(success_dismiss_at_ > animation_now ? success_dismiss_at_ - animation_now : 0) /
                static_cast<float>(kSuccessDismissMs), 0.0f, 1.0f);
        painter_.FillRoundedRect(D2D1::RectF(0, footer_top, width * remaining,
            footer_top + ScaleDip(s, 2.0f)), 0, ok_color);
    }

    if (labels.show_keep_open) {
        fluent::ControlState keep_state{};
        keep_state.hovered = hover_ == kHitKeepOpen;
        keep_state.pressed = pressed_ == kHitKeepOpen;
        painter_.DrawButton({chrome.keep_open, labels.keep_open, {}, fluent::ButtonKind::Transparent, keep_state});
    }
    fluent::ControlState detail_state{};
    detail_state.hovered = hover_ == 5;
    detail_state.pressed = pressed_ == 5;
    if (labels.show_details) painter_.DrawButton({ chrome.details, labels.details,
        detailed_ ? L"\xE70E" : L"\xE70D", fluent::ButtonKind::Transparent, detail_state });
    if (labels.show_details) {
        fluent::ControlState more_state{};
        more_state.hovered = hover_ == 11;
        more_state.pressed = pressed_ == 11;
        painter_.DrawButton({chrome.more, {}, L"\xE712", fluent::ButtonKind::Transparent, more_state});
    }
    if (labels.show_pause) {
        fluent::ControlState pause_state{};
        pause_state.enabled = status_.active && !failed && !cancelling && !waiting;
        pause_state.hovered = hover_ == 3;
        pause_state.pressed = pressed_ == 3;
        painter_.DrawButton({ chrome.pause, labels.pause, labels.pause_glyph,
                              paused ? fluent::ButtonKind::Primary : fluent::ButtonKind::Standard,
                              pause_state });
    }
    if (status_.external && status_.active && !labels.show_details && !status_.external_note.empty()) {
        const float right = (labels.show_pause ? chrome.pause.left : chrome.cancel.left) / s - 12.0f;
        const float y = (footer_top + ScaleDip(s, kFooterH * 0.5f)) / s - 9.0f;
        DrawStoreIcon(dc, StoreIcon::Info, Rect(s, kPadX, y + 2.0f, 14.0f, 14.0f), theme.text_secondary, 1.3f);
        DrawEllipsizedText(compositor_, label_format_.get(), Rect(s, kPadX + 20.0f, y, (std::max)(0.0f, right - kPadX - 20.0f), 18.0f),
                           status_.external_note, theme.text_secondary);
    }
    if (labels.show_background) {
        fluent::ControlState state{};
        state.hovered = hover_ == kHitBackground;
        state.pressed = pressed_ == kHitBackground;
        painter_.DrawButton({chrome.background, l10n::Get(l10n::StringId::OpContinueInBackground), {},
                             fluent::ButtonKind::Transparent, state});
    }
    if (labels.show_copy_details) {
        fluent::ControlState state{};
        state.hovered = hover_ == kHitCopyDetails;
        state.pressed = pressed_ == kHitCopyDetails;
        painter_.DrawButton({chrome.copy_details, l10n::Get(l10n::StringId::OpCopyDetails), {},
                             fluent::ButtonKind::Transparent, state});
    }
    for (size_t i = 0; i < labels.actions.size(); ++i) {
        fluent::ControlState state{};
        state.hovered = hover_ == kHitTaskAction + static_cast<int>(i);
        state.pressed = pressed_ == kHitTaskAction + static_cast<int>(i);
        painter_.DrawButton({chrome.actions[i], labels.actions[i], {},
            static_cast<int>(i) == labels.primary_action ? fluent::ButtonKind::Primary : fluent::ButtonKind::Standard, state});
    }
    if (labels.show_retry) {
        fluent::ControlState retry_state{};
        retry_state.hovered = hover_ == 6;
        retry_state.pressed = pressed_ == 6;
        retry_state.enabled = labels.actions_enabled;
        painter_.DrawButton({ chrome.retry, labels.retry, {},
                              fluent::ButtonKind::Primary, retry_state });
    }
    if (labels.show_skip) {
        fluent::ControlState skip_state{};
        skip_state.hovered = hover_ == 7;
        skip_state.pressed = pressed_ == 7;
        skip_state.enabled = labels.actions_enabled;
        painter_.DrawButton({ chrome.skip, labels.skip, {},
                              fluent::ButtonKind::Transparent, skip_state });
    }
    if (labels.show_open) {
        fluent::ControlState open_state{};
        open_state.hovered = hover_ == kHitOpen;
        open_state.pressed = pressed_ == kHitOpen;
        painter_.DrawButton({ chrome.open, labels.open, {}, fluent::ButtonKind::Standard, open_state });
    }
    if (labels.show_item_skip) {
        fluent::ControlState state{};
        state.enabled = status_.current_item_token != 0 && status_.phase != ops::OpPhase::Cancelling;
        state.hovered = hover_ == kHitItemSkip;
        state.pressed = pressed_ == kHitItemSkip;
        painter_.DrawButton({chrome.item_skip, l10n::Get(l10n::StringId::OpSkipCurrentItem), {},
            fluent::ButtonKind::Standard, state});
    }
    fluent::ControlState cancel_state{};
    cancel_state.enabled = !cancelling;
    cancel_state.hovered = hover_ == 4;
    cancel_state.pressed = pressed_ == 4;
    painter_.DrawButton({ chrome.cancel, labels.cancel, {},
                          labels.cancel_primary ? fluent::ButtonKind::Primary : fluent::ButtonKind::Standard,
                          cancel_state });
    pulse::ui::EndSurface(compositor_);
    const ULONGLONG render_end = GetTickCount64();
    const ULONGLONG render_ms = render_end - render_started;
    last_rendered_elapsed_sec_ = elapsed_ms / 1000;
    paint_task_id_ = status_.task_id;
    ++paint_count_;
    paint_total_ms_ += render_ms;
    if (render_ms >= 16) ++slow_paint_count_;
    if (render_ms > paint_max_ms_) paint_max_ms_ = render_ms;
    ObservePresentation(3, render_end, render_ms);
}

LRESULT CALLBACK FileOperationWindow::WndProc(HWND hwnd, UINT message,
                                               WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<FileOperationWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<FileOperationWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    }
    return self ? self->HandleMessage(message, wparam, lparam)
                : DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT FileOperationWindow::HandleMessage(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE:
        scale_ = static_cast<float>(pulse::compat::WindowDpi(hwnd_)) / 96.0f;
        ApplyWindowTheme();
        // Secondary progress surface: never VSync-stall the shared UI thread's DXGI queue.
        compositor_.SetSyncInterval(0);
        if (!compositor_.Init(hwnd_)) return -1;
        compositor_.RecreateTextFormats(scale_);
        painter_.SetCompositor(&compositor_);
        painter_.SetScale(scale_);
        CreateCardFormats();
        // The window is created hidden and kept for reuse; its timer only runs
        // while shown and paces itself to the active animation state.
        return 0;
    case WM_SHOWWINDOW:
        std::fill(std::begin(presentation_tick_), std::end(presentation_tick_), 0);
        if (!wparam) {
            if (frame_pump_) frame_pump_->Disarm();
            if (render_timer_ms_ != 0) {
                KillTimer(hwnd_, kRenderTimer);
                render_timer_ms_ = 0;
            }
            FlushPaintStats();
        } else {
            SyncRenderTimer();
        }
        break;
    case WM_NCCALCSIZE:
        return 0;
    case WM_NCHITTEST: {
        auto labels = MakeTransferLabels(status_, detailed_, FailureView());
        labels.show_item_skip = static_cast<bool>(callbacks_.skip_current) && SupportsItemSkip(status_);
        labels.show_keep_open = success_dismiss_at_ != 0 && auto_close_;
        labels.keep_open = l10n::Get(l10n::StringId::OpKeepOpen);
        if (labels.show_open && callbacks_.locate_results && status_.phase == ops::OpPhase::Completed)
            labels.open = l10n::Get(l10n::StringId::OpLocateResults);
        if (preparation_only_) labels.show_details = false;
        const auto chrome = MakeTransferChrome(scale_,
            static_cast<float>(compositor_.Width()), static_cast<float>(compositor_.Height()),
            painter_, labels);
        // The painted caption buttons extend into the sizing frame. Keep
        // their whole visible area clickable, including the top-right edge.
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd_, &point);
        const auto buttons = D2D1::RectF(chrome.minimize.left, 0, chrome.close.right, chrome.close.bottom);
        if (ContainsRect(buttons, static_cast<float>(point.x), static_cast<float>(point.y))) return HTCLIENT;
        return pulse::ui::BorderlessHitTest(hwnd_, lparam, ScaleDip(scale_, kTitleH), buttons);
    }
    case WM_GETMINMAXINFO: {
        if (status_.authorization == ops::AuthorizationState::None) break;
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        info->ptMinTrackSize = { static_cast<LONG>(kDlgW * scale_),
                                 static_cast<LONG>(kAuthorizationH * scale_) };
        return 0;
    }
    case WM_SIZE:
        if (wparam == SIZE_MINIMIZED || presentation_minimized_)
            std::fill(std::begin(presentation_tick_), std::end(presentation_tick_), 0);
        presentation_minimized_ = wparam == SIZE_MINIMIZED;
        SyncRenderTimer();
        if (compositor_.Dc() && wparam != SIZE_MINIMIZED)
            compositor_.Resize(LOWORD(lparam), HIWORD(lparam));
        if (wparam != SIZE_MINIMIZED && IsWindowVisible(hwnd_) && !IsIconic(hwnd_) && !rendering_) {
            RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
        } else {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_ENTERSIZEMOVE:
        break;
    case WM_MOVE:
        compositor_.UpdateTextRenderingParams(
            MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
        return 0;
    case WM_DPICHANGED: {
        scale_ = HIWORD(wparam) / 96.0f;
        compositor_.RecreateTextFormats(scale_);
        painter_.SetScale(scale_);
        CreateCardFormats();
        // Width from the DIP layout, height re-derived by ResizeForDetails:
        // the suggested rect only rescales pixels that may not match the old DPI.
        const auto* suggested = reinterpret_cast<RECT*>(lparam);
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                     pulse::ui::placement::DipToPx(kDlgW, HIWORD(wparam)),
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        ResizeForDetails(false);
        return 0;
    }
case kProgressPaint:
        progress_paint_pending_ = false;
        if (!closing_ && !rendering_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_) &&
            GetUpdateRect(hwnd_, nullptr, FALSE)) {
            if (status_.active) SampleGraph(GetTickCount64());
            UpdateWindow(hwnd_);
            if (graph_tip_started_) SyncRenderTimer();
        }
        return 0;
    case kProgressFrameMessage:
        if ((opening_ || closing_) && flight_.Active()) {
            // Keep this post outstanding while scaling. Never queue another
            // CPU frame before its measured cost has updated the budget.
            if (!flight_.GpuActive()) {
                const auto start = motion::NowMs();
                TickZoom();
                // Expensive CPU resampling must leave time for input. Small
                // frames regain full display cadence as the card shrinks.
                if (flight_.Active() && !flight_.GpuActive() && frame_pump_)
                    frame_pump_->ArmPaced((std::min)(32.0, (motion::NowMs() - start) * 3.5));
            }
            if (frame_pump_) frame_pump_->FrameConsumed();
            return 0;
        }
        if (frame_pump_) frame_pump_->FrameConsumed();
        if (closing_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_) || !ProgressAnimationPending()) {
            if (frame_pump_) frame_pump_->Disarm();
            SyncRenderTimer();
            return 0;
        }
        if (TickSuccessDismiss(motion::NowMs())) return 0;
        if (status_.active) SampleGraph(GetTickCount64());
        Render();
        SyncRenderTimer();
        return 0;
    case WM_TIMER:
        if (wparam == kZoomTimer) {
            if (flight_.Active() && !flight_.GpuActive() && frame_pump_ && frame_pump_->Running())
                return 0; // stale timer from a reversed GPU flight
            ObservePresentation(4, GetTickCount64());
            TickZoom();
            if (flight_.GpuActive()) {
                const auto now = motion::NowMs();
                SetTimer(hwnd_, kZoomTimer, now < zoom_until_ ?
                    static_cast<UINT>(zoom_until_ - now) : DisplayTimerMs(hwnd_), nullptr);
            }
            return 0;
        }
        if (wparam == kRenderTimer && (closing_ || !IsWindowVisible(hwnd_))) {
            KillTimer(hwnd_, kRenderTimer);
            render_timer_ms_ = 0;
            return 0;
        }
        if (wparam == kRenderTimer && has_held_status_ && GetTickCount64() >= hold_until_) {
            const ops::OpStatus held = held_status_;
            Update(held);
        }
        if (wparam == kRenderTimer) {
            const ULONGLONG now = GetTickCount64();
            ObservePresentation(1, now);
            if (success_dismiss_at_ != 0 && auto_close_) {
                if (!TickSuccessDismiss(motion::NowMs())) InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            AdvanceDisplayPercent();
            if (!status_.active) {
                if (DisplayPercentMoving()) InvalidateRect(hwnd_, nullptr, FALSE);
                SyncRenderTimer();
                return 0;
            }
            const bool sampled = SampleGraph(now);
            const uint64_t elapsed_sec = task_start_tick_ != 0 && now > task_start_tick_
                ? (now - task_start_tick_) / 1000 : 0;
            const bool sec_changed = detailed_ && elapsed_sec != last_rendered_elapsed_sec_;
            if (NeedsContinuousAnimation() || ProgressAnimationPending() || sampled || sec_changed)
                InvalidateRect(hwnd_, nullptr, FALSE);
            SyncRenderTimer();
            return 0;
        }
        break;
    case WM_MOUSEMOVE: {
        const int next = HitTestControl(static_cast<float>(GET_X_LPARAM(lparam)),
                                        static_cast<float>(GET_Y_LPARAM(lparam)));
        if (next != hover_) { hover_ = next; InvalidateRect(hwnd_, nullptr, FALSE); }
        TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, hwnd_, 0 };
        TrackMouseEvent(&track);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (board_ && board_->rows.size() > kFailMaxRows) {
            const short delta = GET_WHEEL_DELTA_WPARAM(wparam);
            const size_t last = board_->rows.size() - kFailMaxRows;
            if (delta > 0 && board_scroll_ > 0) --board_scroll_;
            else if (delta < 0 && board_scroll_ < last) ++board_scroll_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_MOUSELEAVE:
        hover_ = 0;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_RBUTTONDOWN:
        return 0;
    case WM_LBUTTONDOWN:
        if (closing_) return 0;   // already on its way into the pill
        pressed_ = HitTestControl(static_cast<float>(GET_X_LPARAM(lparam)),
                                  static_cast<float>(GET_Y_LPARAM(lparam)));
        // Header controls dismiss the card without canceling the operation.
        SetCapture(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        const int hit = HitTestControl(static_cast<float>(GET_X_LPARAM(lparam)),
                                       static_cast<float>(GET_Y_LPARAM(lparam)));
        const int pressed = pressed_;
        pressed_ = 0;
        ReleaseCapture();
        if (hit == pressed) {
            auto labels = MakeTransferLabels(status_, detailed_, FailureView());
            labels.show_item_skip = static_cast<bool>(callbacks_.skip_current) && SupportsItemSkip(status_);
            labels.show_keep_open = success_dismiss_at_ != 0 && auto_close_;
            labels.keep_open = l10n::Get(l10n::StringId::OpKeepOpen);
            if (labels.show_open && callbacks_.locate_results && status_.phase == ops::OpPhase::Completed)
                labels.open = l10n::Get(l10n::StringId::OpLocateResults);
            if (preparation_only_) labels.show_details = false;
            diagnostics::runtime::Event("operation_ui_action", {{"task", status_.task_id},
                {"type", static_cast<uint64_t>(status_.type)}, {"phase", static_cast<uint64_t>(status_.phase)},
                {"control", static_cast<uint64_t>(hit)}, {"active", status_.active}});
            if (hit == kHitTaskMore) {
                strip_expanded_ = !strip_expanded_;
                ResizeForDetails(false);
            } else if (hit >= kHitTaskRow) {
                const size_t index = static_cast<size_t>(hit - kHitTaskRow) / 4;
                const int part = (hit - kHitTaskRow) % 4;
                if (index < other_tasks_.size()) {
                    const ops::OpStatus task = other_tasks_[index];
                    if (part == 0 && callbacks_.select_task) {
                        callbacks_.select_task(task.task_id);
                    } else if (part == 1) {
                        if (StripShowsPaused(task)) { if (callbacks_.resume_task) callbacks_.resume_task(task.task_id); }
                        else if (callbacks_.pause_task) callbacks_.pause_task(task.task_id);
                    } else if (part == 2 && callbacks_.cancel_task) {
                        callbacks_.cancel_task(task.task_id);
                    }
                }
            } else if (hit == kHitItemSkip && callbacks_.skip_current && status_.current_item_token) {
                callbacks_.skip_current(status_.task_id, status_.current_item_token);
            } else if (hit == 11) {
                ShowMoreMenu();
            } else if (hit == kHitKeepOpen) {
                keep_open_requested_ = true;
                SetAutoClose(false);
            } else if (hit == 4 && labels.cancel_retries && board_) {
                std::vector<size_t> rows(board_->rows.size());
                for (size_t i = 0; i < rows.size(); ++i) rows[i] = i;
                RetryFailureRows(rows);
            } else if (hit == 1 || hit == 2) {
                RequestDismiss();
            } else if (hit == 4) {
                RequestCancel();
            } else if (hit == kHitOpen && FailureView().native_handoff) {
                const auto folder = status_.native_handoff_directory;
                if (status_.active && callbacks_.cancel_task) callbacks_.cancel_task(status_.task_id);
                callbacks_.open_native_folder(folder);
            } else if (hit == kHitOpen && (callbacks_.open_folder || callbacks_.locate_results) && !status_.destination_dir.empty()) {
                if (callbacks_.locate_results && status_.phase == ops::OpPhase::Completed) {
                    const auto task = status_.task_id;
                    RequestDismiss();
                    callbacks_.locate_results(task);
                } else if (callbacks_.open_folder) callbacks_.open_folder(status_.destination_dir);
            } else if (hit == kHitBackground) {
                RequestDismiss(true);
            } else if (hit == kHitCopyDetails) {
                std::wstring text = ExternalOperationDisplayTitle(status_);
                for (const auto* part : {&status_.last_error, &status_.external_detail, &status_.external_log})
                    if (!part->empty()) text += L"\r\n" + *part;
                CopyText(hwnd_, text);
            } else if (hit >= kHitTaskAction && hit < kHitTaskAction + 3) {
                const size_t index = static_cast<size_t>(hit - kHitTaskAction);
                if (index < status_.external_actions.size()) {
                    const auto task = status_.task_id;
                    const auto action = status_.external_actions[index].id;
                    RequestDismiss();
                    if (callbacks_.task_action) callbacks_.task_action(task, action);
                }
            } else if (hit >= kHitFailRow && board_) {
                RetryFailureRows({ board_scroll_ + static_cast<size_t>(hit - kHitFailRow) });
            } else if (hit == 3 && status_.active &&
                     status_.phase != ops::OpPhase::WaitingForConflict &&
                     status_.phase != ops::OpPhase::Cancelling) {
                if (ShowsPaused(status_)) {
                    if (callbacks_.resume_task) callbacks_.resume_task(status_.task_id);
                    else if (callbacks_.resume) callbacks_.resume();
                } else {
                    if (callbacks_.pause_task) callbacks_.pause_task(status_.task_id);
                    else if (callbacks_.pause) callbacks_.pause();
                }
            } else if (hit == 6 && FailureView().can_retry_copy_remainder) {
                callbacks_.retry_copy_remainder(status_.task_id);
            } else if ((hit == 6 || hit == 7) && status_.active &&
                       status_.authorization == ops::AuthorizationState::ActionRequired &&
                       status_.phase != ops::OpPhase::Cancelling) {
                if (hit == 6 && callbacks_.retry_authorization)
                    callbacks_.retry_authorization(status_.task_id);
                else if (hit == 7 && status_.can_skip_authorization && callbacks_.skip_authorization)
                    callbacks_.skip_authorization(status_.task_id);
            } else if (hit == 5) {
                detailed_ = !detailed_;
                ResizeForDetails(true);
            }
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            if (!closing_) RequestDismiss();
            return 0;
        }
        break;
    case WM_CLOSE:
        if (!closing_) RequestDismiss();
        return 0;
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_MINIMIZE) {
            RequestDismiss();
            return 0;
        }
        break;
    case WM_PAINT: {
        ObservePresentation(2, GetTickCount64());
        PAINTSTRUCT paint{};
        BeginPaint(hwnd_, &paint);
        Render();
        EndPaint(hwnd_, &paint);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        FlushPaintStats();
        progress_paint_pending_ = false;
        flight_.Stop();
        KillTimer(hwnd_, kZoomTimer);
        KillTimer(hwnd_, kRenderTimer);
        render_timer_ms_ = 0;
        compositor_.Shutdown();
        hwnd_ = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd_, message, wparam, lparam);
}

std::shared_ptr<PendingFileConflict> PresentFileConflict(HWND owner, const ops::ConflictItemInfo& conflict,
    bool dark, D2D1_COLOR_F accent, std::function<void(ConflictDialogResult)> answer) {
    auto window = std::make_shared<ConflictWindow>();
    if (!window->Present(owner, conflict, dark, accent, std::move(answer))) return {};
    return window;
}

ConflictDialogResult ShowFileConflictDialog(HWND owner,
                                            const ops::ConflictItemInfo& conflict,
                                            bool dark,
                                            D2D1_COLOR_F accent) {
    ConflictWindow window;
    return window.Show(owner, conflict, dark, accent);
}

bool SaveFileConflictDialogFrame(HWND window, const std::wstring& path) {
    wchar_t name[64]{};
    if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId() ||
        !GetClassNameW(window, name, 64) || wcscmp(name, kConflictClass)) return false;
    auto* view = reinterpret_cast<ConflictWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return view && view->Snapshot(path.c_str());
}

PermanentDeleteChoice ShowPermanentDeleteDialog(HWND owner, const PermanentDeleteInfo& info,
                                                bool dark, D2D1_COLOR_F accent) {
    PermanentDeleteWindow window;
    return window.Show(owner, info, dark, accent);
}

LockedItemChoice ShowLockedItemDialog(HWND owner, const LockedItemInfo& info, bool dark,
                                      D2D1_COLOR_F accent) {
    LockedItemWindow window;
    return window.Show(owner, info, dark, accent);
}


} // namespace pulse::ui
