#include "app_input.h"
#include "app_commands.h"
#include "app_runtime.h"
#include "group_wheel_ui.h"
#include "../ui/ui_motion.h"
#include <dwmapi.h>
#include "../ui/quick_preview_window.h"
#include "../ui/ui_renderer.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <cmath>
#include <commctrl.h>
#include <psapi.h>
#include "../common/windows_compat.h"

bool SaveOwnWindowCompositionProbe(HWND hwnd, const std::filesystem::path& path);

namespace pulse::ui {
struct DetailsPreviewProbe {
#include "details_preview_animation_probe.inc"
    static uint64_t Generation(QuickPreviewWindow& preview) { return preview.generation_; }
    static void LogState(QuickPreviewWindow& preview, FILE* log) {
        fprintf(log, "[STATE] hwnd=%p visible=%d embedded=%d native_kind=%d markdown_data=%d generation=%llu path=%ls\n",
                static_cast<void*>(preview.hwnd_), preview.visible(), preview.embedded_,
                static_cast<int>(preview.native_kind_), preview.markdown_.HasData(),
                static_cast<unsigned long long>(preview.generation_), preview.item_.path.c_str());
        fflush(log);
    }
    static bool ShowFixture(QuickPreviewWindow& p, const std::filesystem::path& folder,
                            const wchar_t* name, bool safe_mode = true, bool activate = false) {
        const auto path = folder / name;
        QuickPreviewItem item;
        item.path = path.wstring();
        item.name = name;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(item.path.c_str(), GetFileExInfoStandard, &data)) return false;
        item.attrs = data.dwFileAttributes;
        item.size = (uint64_t{data.nFileSizeHigh} << 32) | data.nFileSizeLow;
        item.modified = (uint64_t{data.ftLastWriteTime.dwHighDateTime} << 32) |
                        data.ftLastWriteTime.dwLowDateTime;
        p.Show(item, false, WindowEffect::None, safe_mode, nullptr, activate);
        return true;
    }
    template<class Pump, class Check>
    static void PdfFind(QuickPreviewWindow& p, const Pump& pump, const Check& check,
                        const std::filesystem::path& folder, const wchar_t* name,
                        uint32_t page_count, bool has_text, bool partial, size_t matches) {
        const auto path = folder / name;
        if (!ShowFixture(p, folder, name)) {
            check(false, "PDF fixture exists");
            return;
        }
        const auto start = GetTickCount64();
        while (!p.pdf_text_loaded_ && !p.pdf_text_failed_ && GetTickCount64() - start < 8000) pump(15);
        p.SetSearchQuery(L"PreviewNeedle");
        BYTE previous_keys[256]{}, keys[256]{};
        const bool keyboard_state = GetKeyboardState(previous_keys) != FALSE;
        if (keyboard_state) memcpy(keys, previous_keys, sizeof(keys));
        keys[VK_CONTROL] |= 0x80;
        const bool ctrl_f = keyboard_state && SetKeyboardState(keys);
        if (ctrl_f) {
            SendMessageW(p.hwnd(), WM_KEYDOWN, 'F', 0);
            SetKeyboardState(previous_keys);
        }
        const auto rendered = GetTickCount64();
        while (!p.displayed_page_w_ && GetTickCount64() - rendered < 3000) pump(15);
        while (matches && (p.pdf_geometry_page_ != 0 || p.pdf_geometry_.empty()) &&
               GetTickCount64() - rendered < 3000) pump(15);
        pump(100);
        const bool first_glyph = !matches || (!p.pdf_geometry_.empty() && p.pdf_geometry_.front().offset == 0 &&
             std::abs(p.pdf_geometry_.front().rect.left - 60.0f / 360.0f) < 0.025f &&
             p.pdf_geometry_.front().rect.top > 0.45f && p.pdf_geometry_.front().rect.bottom < 0.62f);
        const auto layout = p.ComputePagesLayout();
        const bool whole_page = page_count > 1 || layout.page_w * p.PageAspect(0) + layout.margin * 2.0f <=
            layout.view.bottom - layout.view.top + 1.0f;
        check(ctrl_f && first_glyph && whole_page && p.displayed_page_w_ && p.find_open_ && !p.embedded_ && p.native_kind_ == QuickPreviewWindow::NativeKind::Pages &&
              p.pages_count_ == page_count && p.pdf_text_loaded_ && !p.pdf_text_failed_ &&
              p.pdf_has_text_ == has_text && p.pdf_text_partial_ == partial &&
              p.pdf_find_matches_.size() == matches, "Quick Look PDF find state matches real host payload");
        if (p.compositor_.Dc())
            check(Capture(p, (path.wstring() + L".ui.png")), "capture rendered PDF find bar");
        if (matches == 2) {
            p.FindNext(1);
            pump(200);
            const auto second_offset = p.pdf_find_matches_.size() > 1 ? p.pdf_find_matches_[1].offset : UINT32_MAX;
            const auto second = std::find_if(p.pdf_geometry_.begin(), p.pdf_geometry_.end(),
                [=](const auto& box) { return box.offset == second_offset; });
            check(p.pdf_find_index_ == 1 && second != p.pdf_geometry_.end() &&
                  std::abs(second->rect.left - 230.0f / 360.0f) < 0.025f &&
                  Capture(p, (path.wstring() + L".second.ui.png")),
                  "next match on the same page uses its own glyph position");
        }
        if (page_count == 201) {
            check(p.pdf_find_scan_end_ == 200 && !p.pdf_find_scan_active_, "page 201 is not searched before user asks");
            const auto field = p.FindFieldRect();
            SendMessageW(p.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON,
                MAKELPARAM(static_cast<int>(field.right - 24 * p.scale_), static_cast<int>((field.top + field.bottom) / 2)));
            const auto started = GetTickCount64();
            while ((p.pdf_find_scan_active_ || p.pdf_geometry_page_ != 200) &&
                   GetTickCount64() - started < 7000) pump(15);
            check(p.pdf_find_matches_.size() == 2 && p.pdf_find_matches_.front().page == 200 &&
                  p.pdf_find_scan_end_ == 201 && !p.pdf_text_partial_ &&
                  p.pdf_geometry_page_ == 200 && !p.pdf_geometry_.empty() &&
                  Capture(p, (path.wstring() + L".continued.ui.png")),
                  "clicking continuation finds page 201 and highlights the exact text");
            SetWindowTextW(p.find_edit_, L"no-match-after-all-pages");
            p.SyncFindFromEdit();
            SendMessageW(p.find_edit_, WM_KEYDOWN, VK_RETURN, 0);
            const auto no_match_start = GetTickCount64();
            while (p.pdf_find_scan_active_ && GetTickCount64() - no_match_start < 7000) pump(15);
            check(p.pdf_find_scan_end_ == 201 && !p.pdf_text_partial_ &&
                  p.pdf_find_any_text_ && p.pdf_find_matches_.empty(),
                  "searching all readable pages with zero results is not classified as a scan-only PDF");
        }
        p.Close();
        pump(250);
    }
    template<class Pump, class Check>
    static void PdfContinuation(QuickPreviewWindow& p, const Pump& pump, const Check& check,
                                const std::filesystem::path& folder, FILE* log) {
        const auto wait = [&](const auto& ready, DWORD timeout) {
            const auto start = GetTickCount64();
            while (!ready() && GetTickCount64() - start < timeout) pump(10);
            return ready();
        };
        const auto search = [&](const wchar_t* value) {
            if (!p.find_open_) p.OpenFind();
            SetWindowTextW(p.find_edit_, value);
            p.SyncFindFromEdit();
        };
        const auto key = [&](WPARAM value) { SendMessageW(p.find_edit_, WM_KEYDOWN, value, 0); };
        const auto loaded = [&] { return p.pdf_text_loaded_; };
        if (!ShowFixture(p, folder, L"thousand.pdf") || !wait(loaded, 8000)) {
            check(false, "1000-page synthetic fixture loads");
            return;
        }
        // Isolate local Ctrl+F from a file-search query inherited by the reusable preview window.
        p.SetSearchQuery(L"");
        search(L"PreviewNeedle");
        key(VK_RETURN);
        check(p.pdf_find_matches_.size() == 2 && p.pdf_find_index_ == 1 &&
              p.pdf_find_scan_end_ == 200 && !p.pdf_find_scan_active_,
              "Enter walks existing matches before scanning the remaining pages");
        key(VK_RETURN);
        p.Render(); // Submit a real batch before cancellation.
        const bool entered = p.pdf_find_scan_active_ && p.pdf_find_scan_end_ < 1000;
        key(VK_ESCAPE);
        pump(250);
        fprintf(log, "[STATE] after Escape: had_batch=%d open=%d active=%d cursor=%u matches=%zu inherited_query=%zu\n",
            entered, p.find_open_, p.pdf_find_scan_active_, p.pdf_find_scan_end_,
            p.pdf_find_matches_.size(), p.search_query_.size());
        check(entered && !p.find_open_ && !p.pdf_find_scan_active_ && p.find_query_.empty() &&
              p.pdf_find_scan_end_ == 200 && p.pdf_find_matches_.empty(),
              "Escape closes find and stops advancing a requested PDF scan");
        search(L"word absent from this PDF");
        key(VK_RETURN);
        p.Render();
        const bool queued = p.pdf_find_scan_active_;
        search(L"PreviewNeedle");
        pump(250);
        check(queued && !p.pdf_find_scan_active_ && p.pdf_find_scan_end_ == 200 &&
              p.pdf_find_matches_.size() == 2 && p.pdf_find_matches_.back().page == 0,
              "changing the query does not navigate to results of the old scan");

        const auto memory = []() -> uint64_t {
            PROCESS_MEMORY_COUNTERS_EX counter{};
            counter.cb = sizeof(counter);
            return GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counter),
                sizeof(counter)) ? counter.PrivateUsage : 0;
        };
        const auto cpu = []() -> uint64_t {
            FILETIME created{}, exited{}, kernel{}, user{};
            if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
            return ((uint64_t{kernel.dwHighDateTime} << 32) | kernel.dwLowDateTime) +
                   ((uint64_t{user.dwHighDateTime} << 32) | user.dwLowDateTime);
        };
        const auto base = memory();
        uint64_t peak = base;
        const auto cpu_start = cpu();
        const auto start = GetTickCount64();
        key(VK_RETURN);
        key(VK_RETURN);
        const bool completed = wait([&] {
            peak = (std::max)(peak, memory());
            return !p.pdf_find_scan_active_ && p.pdf_geometry_page_ == 999 && p.displayed_page_ == 999;
        }, 18000);
        fprintf(log, "[MEASURE] 1000-page fixture | elapsed_ms=%llu | ui_process_cpu_ms=%.2f | ui_process_private_base=%llu | ui_process_private_sampled_peak=%llu | retained_text_pages=%zu\n",
            GetTickCount64() - start, (cpu() - cpu_start) / 10000.0, base, peak, p.pdf_page_text_.size());
        fflush(log);
        check(completed && p.pdf_find_scan_end_ == 1000 && !p.pdf_text_partial_ &&
              p.pdf_find_matches_.size() == 4 && p.pdf_find_index_ == 2 &&
              p.pdf_find_matches_[2].page == 999 && !p.pdf_geometry_.empty(),
              "1000-page document reaches its last match without wrapping early");
        check(base > 0 && peak - base < 128ull * 1024 * 1024 && p.pdf_page_text_.size() <= 200,
              "continuation does not accumulate all page text or exceed the UI memory guard");
        search(L"still absent from every page");
        key(VK_RETURN);
        p.Render();
        const auto generation = p.generation_;
        const bool pending = p.pdf_find_scan_active_;
        const bool switched = ShowFixture(p, folder, L"one-image.pdf") && wait(loaded, 8000);
        pump(250);
        check(pending && switched && p.generation_ != generation && p.pdf_find_scan_end_ == 1 &&
              p.pdf_find_matches_.empty() && !p.pdf_find_scan_active_ && !p.pdf_find_any_text_,
              "switching PDFs discards in-flight search and cannot reveal stale results");
        p.Close();
        pump(250);
    }
    template<class Pump, class Check>
    static void OfficeReading(QuickPreviewWindow& p, const Pump& pump, const Check& check,
                              const std::filesystem::path& folder, FILE* log) {
        if (!ShowFixture(p, folder, L"word-fixture.docx", false, true)) {
            check(false, "Office fidelity DOCX fixture exists");
            return;
        }
        const auto wait = [&](const auto& ready, DWORD timeout) {
            const auto start = GetTickCount64();
            while (!ready() && GetTickCount64() - start < timeout) pump(15);
            return ready();
        };
        const auto reading = [&] {
            return p.native_kind_ == QuickPreviewWindow::NativeKind::Markdown && p.markdown_.HasData();
        };
        const bool rendered = wait(reading, 8000);
        const auto& text = p.markdown_.PlainText();
        const wchar_t* labels[2]{};
        p.ToggleLabels(labels);
        const std::wstring_view first(labels[0]), second(labels[1]);
        const bool labels_ok = (first == L"阅读版" && second == L"系统版式") ||
            (first == L"閱讀版" && second == L"系統版面") ||
            (first == L"Reading view" && second == L"System layout");
        check(rendered && !p.options_.prefer_system && labels_ok &&
              text.find(L"FootnoteUniquePulseContent") != std::wstring::npos &&
              text.find(L"BeforeManualBreak") < text.find(L"PageTwoAnchor") &&
              Capture(p, (folder / L"word-reading.png").wstring()),
              "Office reading view renders body order and recovered footnote with explicit mode labels");
        const auto click_mode = [&](int index) {
            const auto rect = p.MarkdownToggleRect(index);
            const auto point = MAKELPARAM(static_cast<int>((rect.left + rect.right) / 2),
                                          static_cast<int>((rect.top + rect.bottom) / 2));
            SendMessageW(p.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, point);
        };
        const bool clickable = p.header_.tools_visible;
        if (clickable) click_mode(1);
        const bool requested = p.options_.prefer_system;
        const bool can_host = PreviewHandlerHost::CanHost(p.item_.path);
        if (requested && can_host)
            wait([&] { return p.handler_.Presented() || p.handler_.state() == PreviewHandlerHost::State::Failed; }, 12000);
        pump(140);
        const bool system_shown = p.handler_.Presented();
        const bool fallback_shown = !system_shown &&
            (!can_host || p.handler_.state() == PreviewHandlerHost::State::Failed) &&
            reading() && p.preview_notice_height_ > 0;
        fprintf(log, "[STATE] system-layout requested=%d registered=%d presented=%d fallback=%d handler=%d\n",
            requested, can_host, system_shown, fallback_shown, static_cast<int>(p.handler_.state()));
        fflush(log);
        check(clickable && requested && (system_shown || fallback_shown),
              "system-layout control presents a handler or retains a readable, labelled fallback");
        if (p.header_.tools_visible) click_mode(0);
        check(wait(reading, 5000) && !p.options_.prefer_system &&
              p.markdown_.PlainText().find(L"FootnoteUniquePulseContent") != std::wstring::npos,
              "returning to reading view restores the recovered footnote");
        p.Close();
        pump(250);
    }
    // The independent Excel overlay is not in the Pulse D2D snapshot.
    // Compare PrintWindow with the composed HWND: the former can omit GPU layers.
    static bool CaptureProvider(HWND preview, const std::filesystem::path& path, FILE* log,
                                bool composition = false) {
        struct Target { HWND overlay = nullptr; } target;
        if (!IsWindowVisible(preview)) return false;
        EnumWindows([](HWND window, LPARAM context) -> BOOL {
            DWORD pid = 0;
            wchar_t name[64]{};
            GetWindowThreadProcessId(window, &pid);
            if (pid != GetCurrentProcessId() || !IsWindowVisible(window) ||
                !GetClassNameW(window, name, ARRAYSIZE(name)) ||
                wcscmp(name, L"PulsePreviewHandlerHost") != 0) return TRUE;
            reinterpret_cast<Target*>(context)->overlay = window;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&target));
        RECT bounds{};
        if (!target.overlay || !GetWindowRect(target.overlay, &bounds)) return false;
        if (composition) {
            auto composed_png = path;
            composed_png.replace_extension(L".png");
            if (SaveOwnWindowCompositionProbe(target.overlay, composed_png)) return true;
        }
        HDC screen = nullptr;
        if (composition) {
            // Where WGC is unavailable, sample only the verified, unobscured
            // test surface. Never save a frame that might contain another app.
            const RECT desktop{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
            // Raise this disposable overlay only; don't move, hide, or capture
            // any existing application. Suppress capture if occlusion remains.
            SetWindowPos(target.overlay, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            Sleep(80);
            InflateRect(&bounds, -6, -6);
            if (bounds.left < desktop.left || bounds.top < desktop.top ||
                bounds.right > desktop.right || bounds.bottom > desktop.bottom || IsRectEmpty(&bounds)) {
                fprintf(log, "[STATE] composed capture unavailable: bounds=%ld,%ld,%ld,%ld\n",
                    bounds.left, bounds.top, bounds.right, bounds.bottom);
                return false;
            }
            for (HWND above = GetWindow(target.overlay, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV)) {
                if (!IsWindowVisible(above)) continue;
                DWORD cloaked = 0;
                if (SUCCEEDED(DwmGetWindowAttribute(above, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
                RECT area{}, overlap{};
                if (GetWindowRect(above, &area) && IntersectRect(&overlap, &bounds, &area)) {
                    DWORD overlapping_pid = 0;
                    GetWindowThreadProcessId(above, &overlapping_pid);
                    fprintf(log, "[STATE] composed capture unavailable: overlapping window is %s (intersection %ld x %ld)\n",
                        overlapping_pid == GetCurrentProcessId() ? "in the test process" : "external",
                        overlap.right - overlap.left, overlap.bottom - overlap.top);
                    return false;
                }
            }
            const POINT center{(bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2};
            if (GetAncestor(WindowFromPoint(center), GA_ROOT) != target.overlay) {
                fprintf(log, "[STATE] composed capture unavailable: overlay is not visible at center\n");
                return false;
            }
            DwmFlush();
            screen = GetDC(nullptr);
            if (!screen) return false;
        }
        const LONG w = bounds.right - bounds.left, h = bounds.bottom - bounds.top;
        HDC memory = w > 0 && h > 0 && w <= 8192 && h <= 8192 ? CreateCompatibleDC(screen) : nullptr;
        if (!memory) {
            if (screen) ReleaseDC(nullptr, screen);
            return false;
        }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* pixels = nullptr;
        HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        bool saved = false;
        if (bitmap && pixels) {
            const auto old = SelectObject(memory, bitmap);
            const bool captured = screen
                ? BitBlt(memory, 0, 0, w, h, screen, bounds.left, bounds.top, SRCCOPY | CAPTUREBLT) != FALSE
                : PrintWindow(target.overlay, memory, 2u) != FALSE;
            if (captured) {
                FILE* output = nullptr;
                if (_wfopen_s(&output, path.c_str(), L"wb") == 0) {
                    const auto bytes = static_cast<DWORD>(w) * static_cast<DWORD>(h) * 4u;
                    BITMAPFILEHEADER header{};
                    header.bfType = 0x4d42;
                    header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
                    header.bfSize = header.bfOffBits + bytes;
                    saved = std::fwrite(&header, sizeof(header), 1, output) == 1 &&
                            std::fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, output) == 1 &&
                            std::fwrite(pixels, bytes, 1, output) == 1;
                    saved = std::fclose(output) == 0 && saved;
                }
            }
            SelectObject(memory, old);
        }
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(memory);
        if (screen) ReleaseDC(nullptr, screen);
        return saved;
    }
    template<class Pump, class Check>
    static void ExcelSystemLayout(QuickPreviewWindow& p, const Pump& pump, const Check& check,
                                  const std::filesystem::path& folder, FILE* log) {
        if (!ShowFixture(p, folder, L"chart-fixture.xlsx", false, true)) {
            check(false, "Excel chart fixture exists");
            return;
        }
        p.SetAlwaysOnTop(true);
        RECT workspace{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &workspace, 0))
            SetWindowPos(p.hwnd_, nullptr, workspace.left + 40, workspace.top + 40,
                         (std::min)(1280L, workspace.right - workspace.left - 80),
                         (std::min)(820L, workspace.bottom - workspace.top - 80),
                         SWP_NOZORDER | SWP_NOACTIVATE);
        const auto wait = [&](const auto& ready, DWORD timeout) {
            const auto start = GetTickCount64();
            while (!ready() && GetTickCount64() - start < timeout) pump(15);
            return ready();
        };
        const auto cells = [&] {
            return p.native_kind_ == QuickPreviewWindow::NativeKind::Table && p.table_.IsSpreadsheet() &&
                p.table_.PlainText().find(L"SeriesAnchor") != std::wstring::npos;
        };
        const bool native = wait(cells, 8000);
        check(native && p.table_.PlainText().find(L"ChartUniquePulseTitle") == std::wstring::npos &&
            Capture(p, (folder / L"excel-table.png").wstring()), "native Excel table displays the sheet cells");
        const auto click_mode = [&](int index) {
            if (!p.header_.tools_visible) return false;
            const auto rect = p.MarkdownToggleRect(index);
            const auto point = MAKELPARAM(static_cast<int>((rect.left + rect.right) / 2),
                                          static_cast<int>((rect.top + rect.bottom) / 2));
            SendMessageW(p.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, point);
            return true;
        };
        const bool clicked = click_mode(1);
        const bool can_host = PreviewHandlerHost::CanHost(p.item_.path);
        if (clicked && can_host) wait([&] {
            return p.handler_.Presented() || p.handler_.state() == PreviewHandlerHost::State::Failed;
        }, 12000);
        pump(350);
        const bool shown = p.handler_.Presented();
        fprintf(log, "[STATE] Excel system-layout clicked=%d registered=%d presented=%d handler=%d\n",
            clicked, can_host, shown, static_cast<int>(p.handler_.state()));
        fflush(log);
        check(clicked && p.options_.prefer_system && shown &&
            CaptureProvider(p.hwnd_, folder / L"excel-system.bmp", log), "capture actual Excel provider surface");
        if (shown) {
            pump(1250);
            check(CaptureProvider(p.hwnd_, folder / L"excel-system-composed.bmp", log, true),
                  "capture the composed pixels of the isolated Excel overlay");
        }
        check(click_mode(0) && wait(cells, 5000) && !p.options_.prefer_system &&
            !p.handler_.Presented(), "switch back restores the native Excel table");
        p.Close();
        pump(250);
    }
    template<class Pump, class Check>
    static void ParquetSample(QuickPreviewWindow& p, const Pump& pump, const Check& check,
                              const std::filesystem::path& folder, FILE* log) {
        const auto wait = [&](const auto& ready, DWORD timeout) {
            const auto start = GetTickCount64();
            while (!ready() && GetTickCount64() - start < timeout) pump(15);
            return ready();
        };
        if (!ShowFixture(p, folder, L"valid.parquet", false)) {
            check(false, "Parquet fixture exists");
            return;
        }
        const auto started = GetTickCount64();
        const bool table = wait([&] {
            return p.native_kind_ == QuickPreviewWindow::NativeKind::Table &&
                p.native_preview_.HasResult() && p.table_.HasData();
        }, 14000);
        fprintf(log, "[STATE] parquet table=%d registered=%d native_result=%d kind=%u elapsed_ms=%llu\n",
            table, p.native_preview_.Available(p.owner_, p.item_.path), p.native_preview_.HasResult(),
            static_cast<unsigned>(p.native_kind_), GetTickCount64() - started);
        const auto& text = p.table_.PlainText();
        check(table && text.find(L"\u4E0A\u6D77") != std::wstring::npos &&
            text.find(L"a,\"b\"\\nnext") != std::wstring::npos &&
            text.find(L"\u2205") != std::wstring::npos &&
            Capture(p, (folder / L"parquet-preview.png").wstring()),
            "real SDK provider opens a Parquet sample as a Pulse table and preserves quoted Unicode cells");
        check(table && text.find(L"\n63\t") != std::wstring::npos &&
            text.find(L"\n64\t") == std::wstring::npos && std::any_of(p.footer_parts_.begin(), p.footer_parts_.end(),
                [](const auto& part) { return part.find(L"PARQUET") != std::wstring::npos; }) &&
            std::any_of(p.footer_parts_.begin(), p.footer_parts_.end(), [](const auto& part) {
                return part.find(pulse::l10n::Get(pulse::l10n::StringId::Truncated_2)) != std::wstring::npos;
            }), "native preview shows only the first 64 rows and labels them as a truncated Parquet table");
        const bool stale_switch = ShowFixture(p, folder, L"bad.parquet", false);
        pump(900);
        check(stale_switch && p.native_kind_ != QuickPreviewWindow::NativeKind::Table &&
              p.table_.PlainText().find(L"\u4E0A\u6D77") == std::wstring::npos,
              "corrupt Parquet never shows the former file's rows");
        p.Close();
        pump(200);
    }
    static bool Playing(QuickPreviewWindow& preview) { return preview.video_.active(); }
    static bool Markdown(QuickPreviewWindow& preview) {
        preview.Render();
        return preview.native_kind_ == QuickPreviewWindow::NativeKind::Markdown && preview.markdown_.HasData();
    }
    static D2D1_POINT_2F Scroll(QuickPreviewWindow& preview) {
        return {preview.markdown_.scroll_x_, preview.markdown_.scroll_};
    }
    template<class Check>
    static void ScrollbarInput(QuickPreviewWindow& preview, const Check& check) {
        const auto point = [](float x, float y) { return MAKELPARAM(static_cast<int>(x), static_cast<int>(y)); };
        for (bool horizontal : {false, true}) {
            preview.Render();
            const auto bar = preview.markdown_.Scrollbar(horizontal);
            check(bar.maximum > 0 && bar.travel > 0, horizontal ? "wide Markdown has horizontal scrollbar" :
                  "long Markdown has vertical scrollbar");
            if (bar.maximum <= 0 || bar.travel <= 0) continue;
            const float x = (bar.thumb.left + bar.thumb.right) * 0.5f;
            const float y = (bar.thumb.top + bar.thumb.bottom) * 0.5f;
            const float before = horizontal ? preview.markdown_.scroll_x_ : preview.markdown_.scroll_;
            SendMessageW(preview.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, point(x, y));
            check(preview.markdown_.DraggingScrollbar() && GetCapture() == preview.hwnd_ && !preview.selecting_,
                  "Markdown thumb routes to scrollbar capture, not text selection");
            const float delta = (std::min)(bar.travel * 0.2f, 40.0f * preview.scale_);
            SendMessageW(preview.hwnd_, WM_MOUSEMOVE, MK_LBUTTON,
                         point(x + (horizontal ? delta : 0), y + (horizontal ? 0 : delta)));
            const float after = horizontal ? preview.markdown_.scroll_x_ : preview.markdown_.scroll_;
            check(after > before && preview.sel_anchor_ == preview.sel_focus_ && !preview.selecting_,
                  "HWND thumb drag scrolls content without selecting text");
            SendMessageW(preview.hwnd_, WM_LBUTTONUP, 0,
                         point(x + (horizontal ? delta : 0), y + (horizontal ? 0 : delta)));
            check(!preview.markdown_.DraggingScrollbar() && GetCapture() != preview.hwnd_ &&
                  (horizontal ? preview.markdown_.scroll_x_ : preview.markdown_.scroll_) == after,
                  "button up preserves final scroll and ends Markdown scrollbar capture");
            preview.Render();
            const auto moved = preview.markdown_.Scrollbar(horizontal);
            const float tx = horizontal ? moved.hit.left + 1 : (moved.hit.left + moved.hit.right) * 0.5f;
            const float ty = horizontal ? (moved.hit.top + moved.hit.bottom) * 0.5f : moved.hit.top + 1;
            SendMessageW(preview.hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, point(tx, ty));
            check(!preview.markdown_.DraggingScrollbar() && !preview.selecting_,
                  "track click pages instead of beginning thumb or text drag");
            SendMessageW(preview.hwnd_, WM_LBUTTONUP, 0, point(tx, ty));
            check((horizontal ? preview.markdown_.scroll_x_ : preview.markdown_.scroll_) < after && !preview.selecting_,
                  "HWND track click pages Markdown without text selection");
            for (const UINT cancel : {WM_CANCELMODE, WM_CAPTURECHANGED}) {
                preview.Render();
                const auto current = preview.markdown_.Scrollbar(horizontal);
                const auto thumb = point((current.thumb.left + current.thumb.right) * 0.5f,
                                         (current.thumb.top + current.thumb.bottom) * 0.5f);
                SendMessageW(preview.hwnd_, cancel == WM_CAPTURECHANGED ? WM_LBUTTONDBLCLK : WM_LBUTTONDOWN,
                             MK_LBUTTON, thumb);
                check(preview.markdown_.DraggingScrollbar() && GetCapture() == preview.hwnd_ &&
                      !preview.selecting_ && preview.sel_anchor_ == preview.sel_focus_,
                      "click or double-click starts thumb drag without text selection");
                if (cancel == WM_CAPTURECHANGED) ReleaseCapture();
                else SendMessageW(preview.hwnd_, cancel, 0, 0);
                check(!preview.markdown_.DraggingScrollbar() && GetCapture() != preview.hwnd_,
                      "cancel or capture loss ends Markdown scrollbar drag");
            }
        }
        preview.markdown_.Scroll(-2.0f);
        preview.markdown_.ScrollHorizontal(-2.0f);
        preview.Render();
        check(preview.markdown_.scroll_ > 0.0f && preview.markdown_.scroll_x_ > 0.0f,
              "flyout preservation baseline has nonzero vertical and horizontal Markdown scroll");
    }
    static VideoPreview::State Media(QuickPreviewWindow& preview) { return preview.video_.Snapshot(); }
    static void SetVolume(QuickPreviewWindow& preview, float value) { preview.SetPlaybackVolume(value); }
    static float Opacity(QuickPreviewWindow& preview) { return preview.PlaybackBarOpacity(); }
    static bool CompactMedia(QuickPreviewWindow& preview) {
        const auto g = preview.PlaybackLayout();
        const auto content = preview.ContentRect();
        return preview.PlaybackHeight() <= 80.1f*preview.scale_ &&
            g.buttons[g.play_index].right-g.buttons[g.play_index].left <= 28.1f*preview.scale_ &&
            content.bottom-content.top > preview.PlaybackHeight()*1.5f &&
            g.volume_track.right > g.volume_track.left &&
            g.audio_tracks.right > g.audio_tracks.left && g.subtitles.right > g.subtitles.left;
    }
    static bool Loaded(QuickPreviewWindow& preview) {
        return preview.native_kind_ != QuickPreviewWindow::NativeKind::None || preview.video_.active();
    }
    static bool Capture(QuickPreviewWindow& preview, const std::wstring& path) {
        preview.Render();
        return preview.compositor_.SaveSnapshot(path.c_str());
    }

    struct PixelSample {
        bool bitmap = false, pages = false;
        uint32_t w = 0, h = 0, page = UINT32_MAX;
        float u = 0, v = 0;
        D2D1_RECT_F dest{}, view{};
    };
    template<class Preview>
    static PixelSample Sample(Preview& p, POINT anchor) {
        PixelSample f{};
        f.bitmap = p.native_kind_ == QuickPreviewWindow::NativeKind::Bitmap;
        f.pages = p.native_kind_ == QuickPreviewWindow::NativeKind::Pages;
        f.view = p.ContentRect();
        if (f.pages) {
            const auto l = p.ComputePagesLayout();
            f.view = l.view;
            f.page = p.CurrentPage(l);
            const float view_w = l.view.right - l.view.left;
            const float x = l.page_w + 2*l.margin <= view_w ? l.view.left + (view_w - l.page_w)*0.5f :
                l.view.left + l.margin - p.pages_pan_x_;
            const float y = l.view.top + p.PageTop(l, f.page) - p.pages_scroll_;
            f.dest = { x, y, x + l.page_w, y + l.page_w*p.PageAspect(f.page) };
            if constexpr (requires { p.displayed_page_w_; p.displayed_page_h_; p.displayed_page_; }) {
                if (p.displayed_page_ == f.page) { f.w = p.displayed_page_w_; f.h = p.displayed_page_h_; }
            }
        } else if (f.bitmap) {
            f.w = p.decoded_w_; f.h = p.decoded_h_;
            f.dest = p.ImageDest(f.view);
            if (p.image_fit_ && f.w && f.h) {
                const float vw = f.view.right - f.view.left, vh = f.view.bottom - f.view.top;
                const float k = (std::min)(vw / f.w, vh / f.h);
                const float x = f.view.left + (vw - f.w*k)*0.5f, y = f.view.top + (vh - f.h*k)*0.5f;
                f.dest = { x, y, x + f.w*k, y + f.h*k };
            }
        }
        f.u = (anchor.x - f.dest.left) / (std::max)(1.f, f.dest.right - f.dest.left);
        f.v = (anchor.y - f.dest.top) / (std::max)(1.f, f.dest.bottom - f.dest.top);
        return f;
    }
    static size_t PrivateBytes() {
        PROCESS_MEMORY_COUNTERS_EX m{};
        return GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m),
            sizeof(m)) ? m.PrivateUsage : 0;
    }
    static bool Sharp(const PixelSample& f) {
        return (f.bitmap || f.pages) && f.w && f.h &&
            f.w + 2.f >= (f.dest.right-f.dest.left)*0.97f && f.h + 2.f >= (f.dest.bottom-f.dest.top)*0.97f;
    }
    template<class Pump, class Check>
    static void Clarity(QuickPreviewWindow& p, const Pump& pump, const Check& check, FILE* log,
                        const std::filesystem::path& folder, const wchar_t* name, bool pages, ULONGLONG start) {
        const auto ready = [&]() {
            const auto f = Sample(p, POINT{});
            return p.visible() && p.embedded_ && p.item_.name == name &&
                (pages ? f.pages : f.bitmap) && f.w > 0 && f.h > 0;
        };
        while (!ready() && GetTickCount64()-start < 15000) pump(10);
        check(ready(), "selected fixture decoded by real embedded viewer");
        if (!ready()) { LogState(p, log); return; }
        const auto fit_ms = GetTickCount64()-start;
        const auto fit = Sample(p, POINT{});
        POINT center{ static_cast<LONG>((fit.view.left + fit.view.right)*0.5f),
                      static_cast<LONG>((fit.view.top + fit.view.bottom)*0.5f) };
        const auto before = Sample(p, center);
        const auto fit_mem = PrivateBytes();
        POINT screen = center; ClientToScreen(p.hwnd_, &screen);
        const auto zoom_at = GetTickCount64();
        SendMessageW(p.hwnd_, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA*11), MAKELPARAM(screen.x,screen.y));
        const auto immediate = Sample(p,center);
        PixelSample now = immediate;
        unsigned samples = 0, missing = 0;
        ULONGLONG previous_tick = zoom_at, max_sample_gap = 0;
        while ((!Sharp(now) || (now.dest.right-now.dest.left) <= 1.5f*(before.dest.right-before.dest.left)) &&
               GetTickCount64()-zoom_at < 4000) {
            pump(10);
            now = Sample(p,center);
            const auto tick = GetTickCount64();
            max_sample_gap = (std::max)(max_sample_gap,tick-previous_tick);
            previous_tick = tick;
            ++samples;
            if (!now.w || !now.h) ++missing;
        }
        const auto clear_ms = GetTickCount64()-zoom_at;
        // Let late asynchronous work settle too; a transient sharp frame is not sufficient.
        pump(350);
        now = Sample(p,center);
        const bool sharp = Sharp(now);
        const float width = now.dest.right-now.dest.left, height = now.dest.bottom-now.dest.top;
        const float dx = (now.u - before.u)*width, dy = (now.v-before.v)*height;
        fprintf(log, "[CLARITY] name=%ls dpi=%u first_bitmap_or_pages_ms=%llu fit_bitmap=%ux%u fit_draw=%.1fx%.1f "
                "zoom_bitmap=%ux%u zoom_draw=%.1fx%.1f page=%u fit_center=%.4f,%.4f zoom_center=%.4f,%.4f "
                "center_drift_px=%.2f,%.2f viewport_center=%ld,%ld sharp_seen_within_ms=%lld "
                "pulse_private_bytes_fit=%zu pulse_private_bytes_zoom=%zu\n",
                name, compat::WindowDpi(p.hwnd_), fit_ms, before.w, before.h, before.dest.right-before.dest.left,
                before.dest.bottom-before.dest.top,now.w,now.h,width,height,now.page,before.u,before.v,now.u,now.v,
                dx,dy,center.x,center.y,sharp ? static_cast<long long>(clear_ms) : -1LL,fit_mem,PrivateBytes());
        fprintf(log, "[SAMPLES] name=%ls zoom_polls=%u observed_missing_bitmap=%u max_poll_gap_ms=%llu poll_ms=10 timeout_ms=4000\n",
                name,samples,missing,max_sample_gap);
        check(width >= 2.f*(before.dest.right-before.dest.left), "real wheel input magnifies sidebar artwork");
        check(std::fabs(dx) <= 3.f && std::fabs(dy) <= 3.f && before.page == now.page,
              "viewport center retains the same content point within three display pixels");
        check(sharp, "drawn bitmap covers the magnified physical pixel rectangle");
        const auto png = folder / (std::wstring(name) + L".zoom.png");
        check(Capture(p,png.wstring()), "capture final composited sidebar artwork");
    }

    static bool ControlsFit(QuickPreviewWindow& preview) {
        RECT client{}; GetClientRect(preview.hwnd(), &client);
        const auto g = preview.PlaybackLayout();
        for (const auto r : {g.track, g.volume, g.audio_tracks, g.subtitles, g.speed}) {
            if (r.right > r.left && r.bottom > r.top &&
                (r.left < 0 || r.top < 0 || r.right > client.right || r.bottom > client.bottom)) return false;
        }
        return true;
    }
};
}

namespace {

// Capture the desktop composition, including child HWNDs; a compositor-only
// snapshot cannot expose the child-airspace regression this probe exercises.
bool CaptureDetailsScreen(HWND hwnd, const std::filesystem::path& path) {
    if (GetForegroundWindow() != hwnd) return false;
    DwmFlush();
    RECT client{};
    GetClientRect(hwnd, &client);
    POINT origin{};
    ClientToScreen(hwnd, &origin);
    if (client.right <= 0 || client.bottom <= 0) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = client.right;
    info.bmiHeader.biHeight = -client.bottom;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    const DWORD bytes = static_cast<DWORD>(client.right) * static_cast<DWORD>(client.bottom) * 4;
    HDC screen = GetDC(nullptr);
    HDC memory = screen ? CreateCompatibleDC(screen) : nullptr;
    void* pixels = nullptr;
    HBITMAP bitmap = memory ? CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0) : nullptr;
    HGDIOBJ old = bitmap ? SelectObject(memory, bitmap) : nullptr;
    bool okay = bitmap && BitBlt(memory, 0, 0, client.right, client.bottom, screen,
                                origin.x, origin.y, SRCCOPY | CAPTUREBLT);
    if (okay) {
        GdiFlush();
        BITMAPFILEHEADER header{};
        header.bfType = 0x4d42;
        header.bfOffBits = sizeof(header) + sizeof(BITMAPINFOHEADER);
        header.bfSize = header.bfOffBits + bytes;
        FILE* output = nullptr;
        okay = _wfopen_s(&output, path.c_str(), L"wb") == 0 && output;
        if (output) {
            okay = fwrite(&header, sizeof(header), 1, output) == 1 &&
                fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, output) == 1 &&
                fwrite(pixels, bytes, 1, output) == 1;
            okay = fclose(output) == 0 && okay;
        }
    }
    if (old) SelectObject(memory, old);
    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    if (screen) ReleaseDC(nullptr, screen);
    return okay;
}

bool DetailsRegionMatches(HWND parent, HWND preview, const D2D1_RECT_F& cover) {
    RECT window{};
    GetWindowRect(preview, &window);
    RECT bounds{0, 0, window.right - window.left, window.bottom - window.top};
    RECT cut{static_cast<LONG>(std::floor(cover.left)), static_cast<LONG>(std::floor(cover.top)),
             static_cast<LONG>(std::ceil(cover.right)), static_cast<LONG>(std::ceil(cover.bottom))};
    MapWindowPoints(parent, nullptr, reinterpret_cast<POINT*>(&cut), 2);
    OffsetRect(&cut, -window.left, -window.top);
    RECT overlap{};
    if (!IntersectRect(&overlap, &bounds, &cut)) return false;
    HRGN expected = CreateRectRgnIndirect(&bounds);
    HRGN hole = CreateRectRgnIndirect(&cut);
    HRGN actual = CreateRectRgn(0, 0, 0, 0);
    bool okay = expected && hole && actual;
    if (okay) {
        CombineRgn(expected, expected, hole, RGN_DIFF);
        okay = GetWindowRgn(preview, actual) != ERROR && EqualRgn(expected, actual);
    }
    if (expected) DeleteObject(expected);
    if (hole) DeleteObject(hole);
    if (actual) DeleteObject(actual);
    return okay;
}

bool DetailsRegionRestored(HWND preview) {
    HRGN region = CreateRectRgn(0, 0, 0, 0);
    if (!region) return false;
    const bool restored = GetWindowRgn(preview, region) == ERROR;
    DeleteObject(region);
    return restored;
}

LRESULT CALLBACK CountDetailsPaint(HWND hwnd, UINT message, WPARAM wp, LPARAM lp,
    UINT_PTR, DWORD_PTR data) {
    if (message == WM_PAINT) ++*reinterpret_cast<unsigned*>(data);
    return DefSubclassProc(hwnd, message, wp, lp);
}

} // namespace

int RunDetailsPreviewProbe(pulse::AppState& s, const wchar_t* report) {
    using namespace pulse;
    FILE* log = nullptr; _wfopen_s(&log, report, L"w");
    if (!log || !s.isolatedTest) return 2;
    int failures = 0;
    const auto check = [&](bool okay, const char* name) {
        fprintf(log, "[%s] %s\n", okay ? "PASS" : "FAIL", name); fflush(log);
        failures += !okay;
    };
    const auto pump = [](DWORD ms) {
        const auto end = GetTickCount64() + ms;
        MSG msg{};
        while (GetTickCount64() < end) {
            while (GetTickCount64() < end && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg); DispatchMessageW(&msg);
            }
            Sleep(1);
        }
    };
    if (GetEnvironmentVariableW(L"PULSE_TEST_PREVIEW_PDF_FIND", nullptr, 0)) {
        ui::QuickPreviewWindow p;
        if (!p.Initialize(s.hwnd, WM_APP + 801, WM_APP + 802)) { fclose(log); return 4; }
        const auto folder = std::filesystem::path(report).parent_path();
        ui::DetailsPreviewProbe::PdfFind(p, pump, check, folder, L"one-text.pdf", 1, true, false, 2);
        ui::DetailsPreviewProbe::PdfFind(p, pump, check, folder, L"one-image.pdf", 1, false, false, 0);
        ui::DetailsPreviewProbe::PdfFind(p, pump, check, folder, L"limited.pdf", 201, false, true, 0);
        ui::DetailsPreviewProbe::PdfContinuation(p, pump, check, folder, log);
        fclose(log); return failures ? 1 : 0;
    }
    if (GetEnvironmentVariableW(L"PULSE_TEST_PREVIEW_OFFICE_READING", nullptr, 0)) {
        ui::QuickPreviewWindow p;
        if (!p.Initialize(s.hwnd, WM_APP + 801, WM_APP + 802)) { fclose(log); return 4; }
        ui::DetailsPreviewProbe::OfficeReading(p, pump, check, std::filesystem::path(report).parent_path(), log);
        fclose(log); return failures ? 1 : 0;
    }
    if (GetEnvironmentVariableW(L"PULSE_TEST_PREVIEW_EXCEL_SYSTEM", nullptr, 0)) {
        ui::QuickPreviewWindow p;
        if (!p.Initialize(s.hwnd, WM_APP + 801, WM_APP + 802)) { fclose(log); return 4; }
        ui::DetailsPreviewProbe::ExcelSystemLayout(p, pump, check, std::filesystem::path(report).parent_path(), log);
        fclose(log); return failures ? 1 : 0;
    }
    if (GetEnvironmentVariableW(L"PULSE_TEST_PREVIEW_PARQUET_SAMPLE", nullptr, 0)) {
        ui::QuickPreviewWindow p;
        if (!p.Initialize(s.hwnd, WM_APP + 801, WM_APP + 802)) { fclose(log); return 4; }
        ui::DetailsPreviewProbe::ParquetSample(p, pump, check, std::filesystem::path(report).parent_path(), log);
        fclose(log); return failures ? 1 : 0;
    }
    const bool occlusion_only = GetEnvironmentVariableW(L"PULSE_TEST_DETAILS_PREVIEW_OCCLUSION", nullptr, 0) != 0;
    const bool sync_only = GetEnvironmentVariableW(L"PULSE_TEST_DETAILS_PREVIEW_SYNC", nullptr, 0) != 0;
    auto* tab = ActiveTab(s);
    if (!tab || tab->EntryCount() < (occlusion_only || sync_only ? 1u : 2u)) { fclose(log); return 3; }
    const auto folder = std::filesystem::path(report).parent_path();
    s.showDetailsPanel = true;
    s.renderer.SetDetailsPanelVisible(true);
    s.detailsPreviewEnabled = true;
    ShowWindow(s.hwnd, SW_RESTORE);
    const int dpi = static_cast<int>(96.0f * s.scale);
    SetWindowPos(s.hwnd, nullptr, 50, 50, MulDiv(1200, dpi, 96), MulDiv(800, dpi, 96), SWP_NOZORDER);
    SetForegroundWindow(s.hwnd);
    SetFocus(s.hwnd);
    const auto select = [&](int index) {
        tab->SelectOnly(index);
        InvalidateRect(s.hwnd, nullptr, FALSE); UpdateWindow(s.hwnd);
        SyncDetailsPreview(s); pump(700);
    };

    if (GetEnvironmentVariableW(L"PULSE_TEST_DETAILS_PREVIEW_ANIMATION", nullptr, 0)) {
        s.renderer.SetDetailsPanelWidth(364.0f);
        const bool avif_only = GetEnvironmentVariableW(L"PULSE_TEST_DETAILS_PREVIEW_AVIF", nullptr, 0) != 0;
        for (const wchar_t* name : {L"moving.gif",L"moving.apng",L"moving.webp",L"moving.avif"}) {
            if (avif_only != (wcscmp(name,L"moving.avif") == 0)) continue;
            size_t i = 0;
            while (i < tab->EntryCount() && tab->EntryAt(i).name != name) ++i;
            check(i < tab->EntryCount(), "animation file visible in real tab");
            if (i == tab->EntryCount()) continue;
            tab->SelectOnly(static_cast<int>(i)); InvalidateRect(s.hwnd,nullptr,FALSE);
            UpdateWindow(s.hwnd); SyncDetailsPreview(s);
            ui::DetailsPreviewProbe::Animation(s.detailsPreview,pump,check,log,folder,name);
        }
        fclose(log); return failures ? 1 : 0;
    }
    if (GetEnvironmentVariableW(L"PULSE_TEST_DETAILS_PREVIEW_CLARITY", nullptr, 0)) {
        wchar_t width_text[16]{};
        const bool width_set = GetEnvironmentVariableW(L"PULSE_TEST_CLARITY_WIDTH",width_text,ARRAYSIZE(width_text)) > 0;
        const int dip_width = width_set ? std::clamp(_wtoi(width_text),280,480) : 364;
        s.renderer.SetDetailsPanelWidth(static_cast<float>(dip_width));
        fprintf(log,"[CONFIG] requested_sidebar_width_dip=%d\n",dip_width);
        const auto pick = [&](const wchar_t* name) {
            for (size_t i = 0; i < tab->EntryCount(); ++i) {
                if (tab->EntryAt(i).name != name) continue;
                tab->SelectOnly(static_cast<int>(i)); InvalidateRect(s.hwnd,nullptr,FALSE);
                UpdateWindow(s.hwnd); SyncDetailsPreview(s); return true;
            }
            return false;
        };
        const bool formats = GetEnvironmentVariableW(L"PULSE_TEST_CLARITY_FORMATS", nullptr, 0) != 0;
        const wchar_t* names[] = {formats ? L"bars.svg" : L"bars.png",
                                  formats ? L"one.ai" : L"one.pdf",
                                  formats ? L"sniffed.unknownpicture" : L"three.pdf"};
        for (const auto name : names) {
            const auto start = GetTickCount64();
            if (!pick(name)) { check(false,"fixture present in actual directory listing"); continue; }
            ui::DetailsPreviewProbe::Clarity(s.detailsPreview,pump,check,log,folder,name,
                wcscmp(name,L"three.pdf") == 0,start);
        }
        pick(names[1]); pick(names[2]); pick(names[0]);
        pump(1200);
        const auto latest = ui::DetailsPreviewProbe::Sample(s.detailsPreview,POINT{});
        check(s.detailsPreview.item().name == names[0] && latest.bitmap && latest.w && latest.h &&
              std::abs(static_cast<float>(latest.w) / latest.h - 1.5f) < 0.01f,
              "rapid PDF/PDF/PNG switching retains the final raster dimensions and identity");
        fprintf(log,"FAILURES=%d\n",failures);
        fclose(log); return failures ? 1 : 0;
    }

    if (sync_only) {
        select(0);
        auto& preview = s.detailsPreview;
        check(preview.visible(), "selected file opens embedded preview");
        const auto generation = ui::DetailsPreviewProbe::Generation(preview);
        ValidateRect(preview.hwnd(), nullptr);
        for (int i = 0; i < 30; ++i) SyncDetailsPreview(s);
        check(!GetUpdateRect(preview.hwnd(), nullptr, FALSE),
            "unchanged details sync does not repaint embedded preview");
        check(ui::DetailsPreviewProbe::Generation(preview) == generation,
            "unchanged details sync preserves preview generation");
        auto accent = s.accentColor;
        accent.a = 0.25f;
        preview.SetAccent(accent);
        check(!GetUpdateRect(preview.hwnd(), nullptr, FALSE),
            "alpha-only accent input remains opaque without repaint");
        accent.r = accent.r < 0.5f ? 0.75f : 0.25f;
        preview.SetAccent(accent);
        check(GetUpdateRect(preview.hwnd(), nullptr, FALSE) != FALSE,
            "changed accent schedules preview repaint");
        ValidateRect(preview.hwnd(), nullptr);
        preview.SetAccent(accent);
        check(!GetUpdateRect(preview.hwnd(), nullptr, FALSE),
            "repeated changed accent does not schedule another repaint");
        preview.SetAccent(s.accentColor);
        UpdateWindow(preview.hwnd());
        pump(500);
        const auto parent_style = GetWindowLongPtrW(s.hwnd, GWL_STYLE);
        check((parent_style & WS_CLIPCHILDREN) != 0, "main window clips independently rendered child previews");
        ValidateRect(preview.hwnd(), nullptr);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        check(!GetUpdateRect(preview.hwnd(), nullptr, FALSE),
            "parent invalidation leaves independent child preview valid");
        UpdateWindow(s.hwnd);
        const auto scroll_before = tab->scroll_y;
        const int selected_before = tab->selected_index;
        const auto path_before = preview.item().path;
        unsigned child_paints = 0;
        const bool observed = SetWindowSubclass(preview.hwnd(), CountDetailsPaint, 3,
            reinterpret_cast<DWORD_PTR>(&child_paints)) != FALSE;
        check(observed, "wheel probe observes embedded preview paints");
        RECT client{};
        GetClientRect(s.hwnd, &client);
        POINT wheel{(client.right - client.left) / 2, (client.bottom - client.top) / 2};
        ClientToScreen(s.hwnd, &wheel);
        for (int i = 0; i < 20; ++i) {
            SendMessageW(s.hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)),
                MAKELPARAM(wheel.x, wheel.y));
            UpdateWindow(s.hwnd);
            SyncDetailsPreview(s);
            pump(20);
        }
        pump(400);
        if (observed) RemoveWindowSubclass(preview.hwnd(), CountDetailsPaint, 3);
        check(tab->scroll_y > scroll_before, "twenty list wheel messages move the file listing");
        check(tab->selected_index == selected_before && preview.item().path == path_before &&
            ui::DetailsPreviewProbe::Generation(preview) == generation,
            "list wheel scrolling preserves selected file and preview generation");
        check(observed && child_paints == 0,
            "list wheel scrolling does not repaint unchanged static preview");
        fprintf(log, "[WHEEL] scroll_before=%.1f scroll_after=%.1f child_paints=%u\n",
            scroll_before, tab->scroll_y, child_paints);
        const auto previous_history = s.ops.UndoToJson();
        std::wstring sources;
        for (int i = 0; i < 1000; ++i) {
            if (i) sources += L",";
            sources += L"\"C:/details-scroll-fixture/item-" + std::to_wstring(i) + L".txt\"";
        }
        std::wstring history = L"[";
        for (int i = 0; i < 12; ++i) {
            if (i) history += L",";
            history += L"{\"type\":0,\"sup\":true,\"dest\":\"C:/details-scroll-fixture/dest\",\"name\":\"\",\"src\":[";
            history += sources + L"]}";
        }
        history += L"]";
        check(s.ops.UndoFromJson(history), "isolated history fixture loads twelve thousand source paths");
        s.undoHistoryOpen = false;
        const auto closed_vm = BuildVm(s);
        check(closed_vm.status.history.size() <= 1 && !closed_vm.status.undo_label.empty(),
            "closed history BuildVm keeps only pill summary and undo label");
        s.undoHistoryOpen = true;
        const auto open_vm = BuildVm(s);
        check(open_vm.status.history.size() == 12,
            "open history BuildVm includes all twelve operation rows");
        s.undoHistoryOpen = false;
        check(s.ops.UndoFromJson(previous_history), "isolated history fixture restores prior history");
        preview.Close();
        fprintf(log, "failures=%d\n", failures);
        fclose(log);
        return failures ? 1 : 0;
    }
    if (occlusion_only) {
        // Suppress first-run teaching bubbles for this isolated capture only.
        s.teachTip = s.teachCandidate = -1;
        s.teachShownThisSession = true;
        // Keep the 1200-DIP window above the renderer's 1000-DIP details
        // visibility breakpoint. The wide pane still overlaps both flyouts.
        s.renderer.SetDetailsPanelWidth(450.0f);
        int markdown = -1;
        for (int i = 0; i < static_cast<int>(tab->EntryCount()); ++i) {
            if (_wcsicmp(std::filesystem::path(tab->EntryAt(i).name).extension().c_str(), L".md") == 0) {
                markdown = i;
                break;
            }
        }
        check(markdown >= 0, "isolated fixture contains long, wide Markdown");
        if (markdown >= 0) {
            select(markdown);
            auto& preview = s.detailsPreview;
            // Allow a cold helper launch plus bounded transport retries before
            // declaring readiness failed; this is not a UI-fixture fallback.
            const auto deadline = GetTickCount64() + 20000;
            while (!ui::DetailsPreviewProbe::Markdown(preview) && GetTickCount64() < deadline) pump(50);
            const auto bounds = s.renderer.DetailsPreviewBounds();
            fprintf(log, "[STATE] details=%d enabled=%d loading=%d selected=%zu iconic=%d quick_preview=%d bounds=%.1f,%.1f,%.1f,%.1f scale=%.2f\n",
                    s.showDetailsPanel, s.detailsPreviewEnabled, tab->loading,
                    static_cast<size_t>(tab->SelectedCount()), IsIconic(s.hwnd), s.quickPreview->visible(),
                    bounds.left, bounds.top, bounds.right, bounds.bottom, s.scale);
            ui::DetailsPreviewProbe::LogState(preview, log);
            const bool ready = ui::DetailsPreviewProbe::Markdown(preview);
            check(ready, "fixture uses native Markdown child");
            if (!ready) {
                CaptureDetailsScreen(s.hwnd, folder / L"details-native-not-ready.bmp");
                preview.Close();
                fprintf(log, "[STATE] dependent scrollbar/occlusion checks not run: native Markdown unavailable\nfailures=%d\n", failures);
                fclose(log);
                return 1;
            }
            ui::DetailsPreviewProbe::ScrollbarInput(preview, check);
            const auto generation = ui::DetailsPreviewProbe::Generation(preview);
            const auto scroll = ui::DetailsPreviewProbe::Scroll(preview);
            const HWND child = preview.hwnd();
            const auto preserved = [&] {
                const auto now = ui::DetailsPreviewProbe::Scroll(preview);
                return child == preview.hwnd() && preview.visible() &&
                    ui::DetailsPreviewProbe::Generation(preview) == generation &&
                    now.x == scroll.x && now.y == scroll.y;
            };
            SetFocus(s.hwnd);
            for (bool sort : {true, false}) {
                if (sort) OpenSortWheel(s);
                else OpenGroupWheel(s);
                auto& wheel = s.renderer.GroupWheelPicker();
                check(wheel.IsOpen() && DetailsRegionMatches(s.hwnd, child, wheel.OcclusionBounds()),
                      sort ? "sort flyout excludes overlapping child before first frame" :
                             "group flyout excludes overlapping child before first frame");
                pump(350);
                for (int i = 0; i < 30; ++i) SyncDetailsPreview(s);
                check(preserved(), "flyout and repeated sync preserve Markdown scroll, HWND and generation");
                check(CaptureDetailsScreen(s.hwnd, folder / (sort ? L"details-sort-occlusion.bmp" : L"details-group-occlusion.bmp")),
                      "actual desktop composition captured with flyout over child");
                wheel.Close();
                SyncDetailsPreview(s);
                if (wheel.Visible()) {
                    check(DetailsRegionMatches(s.hwnd, child, wheel.OcclusionBounds()),
                          "child stays clipped during closing animation");
                }
                pump(450);
                SyncDetailsPreview(s);
                check(!wheel.Visible() && DetailsRegionRestored(child) && preserved(),
                      "closing restores full child without reload or scroll reset");
            }
            // Explicit animated fixture also exercises close/reopen when the
            // desktop has animations disabled; no user preference is changed.
            auto& wheel = s.renderer.GroupWheelPicker();
            ui::GroupWheelData data;
            data.options.emplace_back();
            RECT client{}; GetClientRect(s.hwnd, &client);
            RECT child_rect{}; GetWindowRect(child, &child_rect);
            MapWindowPoints(nullptr, s.hwnd, reinterpret_cast<POINT*>(&child_rect), 2);
            const D2D1_RECT_F anchor{static_cast<float>(child_rect.left), 60.0f * s.scale,
                                   static_cast<float>(child_rect.right), 80.0f * s.scale};
            const D2D1_RECT_F client_bounds{0, 0, static_cast<float>(client.right), static_cast<float>(client.bottom)};
            wheel.Open(data, anchor, client_bounds, s.scale, true);
            SyncDetailsPreview(s);
            wheel.Tick(ui::motion::NowMs() + 300);
            wheel.Close();
            SyncDetailsPreview(s);
            check(!wheel.IsOpen() && wheel.Visible() && DetailsRegionMatches(s.hwnd, child, wheel.OcclusionBounds()),
                  "animated close retains occlusion before its final tick");
            wheel.Open(data, anchor, client_bounds, s.scale, true);
            SyncDetailsPreview(s);
            check(DetailsRegionMatches(s.hwnd, child, wheel.OcclusionBounds()) && preserved(),
                  "reopen during fade keeps child clipped and session unchanged");
            wheel.Close();
            wheel.Tick(ui::motion::NowMs() + 300);
            SyncDetailsPreview(s);
            check(!wheel.Visible() && DetailsRegionRestored(child) && preserved(),
                  "final animation tick restores preview without reloading");
            preview.SetEmbeddedOcclusion({-100, -100, -50, -50});
            check(DetailsRegionRestored(child) && preserved(), "nonoverlapping flyout leaves preview intact");
            InvalidateRect(s.hwnd, nullptr, FALSE); UpdateWindow(s.hwnd); pump(100);
            check(CaptureDetailsScreen(s.hwnd, folder / L"details-occlusion-restored.bmp"),
                  "actual restored desktop composition captured");
        }
        s.detailsPreview.Close();
        fprintf(log, "failures=%d\n", failures); fclose(log);
        return failures ? 1 : 0;
    }
    select(0);
    auto& preview = s.detailsPreview;
    check(preview.visible() && preview.embedded() && GetParent(preview.hwnd()) == s.hwnd &&
          (GetWindowLongPtrW(preview.hwnd(), GWL_STYLE) & WS_CHILD), "sidebar uses child QuickPreviewWindow");
    check(GetFocus() == s.hwnd, "initial sidebar preview does not steal list focus");
    const auto generation = ui::DetailsPreviewProbe::Generation(preview);
    for (int i = 0; i < 30; ++i) SyncDetailsPreview(s);
    check(ui::DetailsPreviewProbe::Generation(preview) == generation, "unchanged selection does not restart preview");
    for (int i = 0; i < static_cast<int>(tab->EntryCount()); ++i) {
        select(i); pump(1800);
        check(preview.item().name == tab->EntryAt(i).name, "selected item identity matches preview");
        check(ui::DetailsPreviewProbe::Loaded(preview), "fixture loads through shared preview engine");
        check(ui::DetailsPreviewProbe::ControlsFit(preview), "narrow sidebar controls fit client");
        if (ui::DetailsPreviewProbe::Playing(preview)) {
            check(ui::DetailsPreviewProbe::CompactMedia(preview), "compact media gives picture priority and retains controls");
            const auto before = ui::DetailsPreviewProbe::Media(preview);
            pump(800);
            const auto after = ui::DetailsPreviewProbe::Media(preview);
            check(after.ready && SUCCEEDED(after.error) && !after.playing &&
                  after.position == before.position,
                  "embedded media loads paused and does not advance");
            SendMessageW(preview.hwnd(), WM_KEYDOWN, VK_SPACE, 0); pump(800);
            const auto started = ui::DetailsPreviewProbe::Media(preview);
            check(started.playing && started.position > after.position,
                  "embedded media plays and advances after manual start");
            ui::DetailsPreviewProbe::SetVolume(preview, 0.35f); pump(300);
            check(std::abs(ui::DetailsPreviewProbe::Media(preview).volume - 0.35f) < 0.01f,
                  "sidebar volume reaches shared player");
            SendMessageW(preview.hwnd(), WM_KEYDOWN, VK_SPACE, 0); pump(300);
            check(!ui::DetailsPreviewProbe::Media(preview).playing && preview.visible(),
                  "Space in sidebar pauses without closing");
            SendMessageW(preview.hwnd(), WM_KEYDOWN, VK_SPACE, 0); pump(300);
            SendMessageW(preview.hwnd(), WM_KEYDOWN, VK_ESCAPE, 0);
            check(preview.visible() && GetFocus() == s.hwnd, "Escape returns focus without reopen loop");
        }
        const auto path = folder / (L"sidebar-" + std::to_wstring(i) + L".png");
        check(ui::DetailsPreviewProbe::Capture(preview, path.wstring()), "sidebar screenshot saved");
    }
    tab->SelectOnly(0); InvalidateRect(s.hwnd,nullptr,FALSE); UpdateWindow(s.hwnd); SyncDetailsPreview(s);
    tab->SelectOnly(1); InvalidateRect(s.hwnd,nullptr,FALSE); UpdateWindow(s.hwnd); SyncDetailsPreview(s);
    pump(800);
    check(preview.item().name == tab->EntryAt(1).name, "rapid switching keeps latest item");
    tab->SelectAll(); SyncDetailsPreview(s);
    check(!preview.visible() && !ui::DetailsPreviewProbe::Playing(preview), "multiple selection closes and stops preview");
    tab->ClearSelection(); SyncDetailsPreview(s);
    check(!preview.visible(), "empty selection stays closed");
    select(0);
    s.detailsPreviewEnabled = false; SyncDetailsPreview(s);
    check(!preview.visible(), "disabled sidebar preview closes");
    s.detailsPreviewEnabled = true; select(0);
    ToggleQuickPreview(s); pump(600); SyncDetailsPreview(s);
    check(s.quickPreview->visible() && !preview.visible(), "Space preview excludes sidebar playback");
    s.quickPreview->Close(); pump(600); SyncDetailsPreview(s);
    check(preview.visible(), "sidebar resumes after Space preview closes");
    ShowWindow(s.hwnd, SW_MINIMIZE); pump(300); SyncDetailsPreview(s);
    check(!preview.visible() && !ui::DetailsPreviewProbe::Playing(preview), "minimize stops sidebar preview");
    ShowWindow(s.hwnd, SW_RESTORE); select(0);
    s.showDetailsPanel = false; SyncDetailsPreview(s);
    check(!preview.visible(), "hidden details panel closes preview");
    s.showDetailsPanel = true;
    s.renderer.SetDetailsPanelVisible(true);
    s.renderer.SetDetailsPanelWidth(300.0f);
    SetThemeMode(s, 2);
    select(static_cast<int>(tab->EntryCount()) - 1); pump(1500);
    check(ui::DetailsPreviewProbe::ControlsFit(preview), "minimum width dark sidebar controls fit");
    pump(2600);
    check(ui::DetailsPreviewProbe::Opacity(preview) == 1.0f, "sidebar playback controls remain visible when idle");
    check(ui::DetailsPreviewProbe::Capture(preview, (folder / L"sidebar-dark-narrow.png").wstring()),
          "dark narrow sidebar screenshot saved");
    if (GetEnvironmentVariableW(L"PULSE_TEST_DETAILS_PREVIEW_HOLD", nullptr, 0)) {
        fprintf(log, "[STATE] visual inspection ready\n"); fflush(log);
        pump(60000);
    }
    s.detailsPreview.Close();
    fprintf(log, "failures=%d\n", failures); fclose(log);
    return failures ? 1 : 0;
}

