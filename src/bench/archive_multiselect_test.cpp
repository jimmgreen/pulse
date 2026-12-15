// Run via run_archive_multiselect_test.py (real ZIP, hidden D2D target, dedicated worker).
#include "../app/preview_archive_batch.h"
#include "../preview_host/archive_listing.h"
#include "../ui/archive_preview.h"
#include "../ui/ui_compositor.h"
#include "../../extensions/7zip/worker_client.h"
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>

namespace fs = std::filesystem;
using pulse::ui::ArchivePreview;
using Paths = std::vector<std::wstring>;

namespace {
int failures = 0;
void Check(bool ok, const char* message) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
    if (!ok) ++failures;
}
Paths Picks(const ArchivePreview& v, bool prune = true) {
    Paths paths;
    for (const auto& e : v.SelectedEntries(prune)) paths.push_back(e.path);
    return paths;
}
struct Bounds {
    float left = 10000, top = 10000, right = -1, bottom = -1;
    void Add(float x, float y) {
        left = (std::min)(left, x); right = (std::max)(right, x);
        top = (std::min)(top, y); bottom = (std::max)(bottom, y);
    }
    D2D1_POINT_2F Center() const { return {(left + right) / 2, (top + bottom) / 2}; }
};
using Hits = std::map<std::wstring, Bounds>;
constexpr unsigned width = 1000, height = 790;
struct Surface {
    pulse::ui::Compositor& compositor;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target;
    ID2D1DeviceContext* Dc() const { return compositor.Dc(); }
    bool Init() {
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(Dc()->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, props, &target))) return false;
        Dc()->SetTarget(target.Get()); Dc()->SetDpi(96, 96);
        return true;
    }
    void Draw(ArchivePreview& v) {
        Dc()->BeginDraw(); Dc()->Clear(D2D1::ColorF(D2D1::ColorF::White));
        v.Draw(Dc(), &compositor, D2D1::RectF(0, 0, width, height),
               pulse::ui::MakeTheme(false, pulse::ui::HexColor(0x0078d4)), 1, true);
        Check(SUCCEEDED(Dc()->EndDraw()), "offscreen production draw");
    }
    std::vector<uint32_t> Read() const {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> readable;
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                   target->GetPixelFormat());
        if (FAILED(Dc()->CreateBitmap(target->GetPixelSize(), nullptr, 0, props, &readable)) ||
            FAILED(readable->CopyFromBitmap(nullptr, target.Get(), nullptr))) return {};
        D2D1_MAPPED_RECT map{};
        if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &map))) return {};
        std::vector<uint32_t> pixels(width * height);
        for (unsigned y = 0; y < height; ++y) memcpy(&pixels[y * width], map.bits + y * map.pitch, width * 4);
        readable->Unmap(); return pixels;
    }
};
size_t Changed(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, const Bounds& r) {
    if (a.size() != width * height || b.size() != a.size()) return 0;
    size_t count = 0;
    for (int y = int(r.top); y <= int(r.bottom); ++y)
        for (int x = int(r.left); x <= int(r.right); ++x)
            count += a[y * width + x] != b[y * width + x];
    return count;
}
// Discover actual row/tile hit bounds rather than reproducing layout geometry in the test.
Hits HitMap(ArchivePreview& v) {
    Hits result;
    for (float y = 4; y < height; y += 5)
        for (float x = 6; x < width; x += 11)
            if (v.SelectAt(x, y)) result[v.SelectedPath()].Add(x, y);
    v.SelectAt(-1, -1);
    return result;
}
void Click(ArchivePreview& v, D2D1_POINT_2F p, bool ctrl = false, bool shift = false) {
    v.Click(p.x, p.y, ctrl, shift); v.Release(p.x, p.y);
}
bool Extract(const Paths& selected, const fs::path& zip, const fs::path& out) {
    if (!fs::create_directory(out)) return false;
    const auto status = pulse::app::ExtractPreviewBatch(selected, out, [&](const Paths& group, const fs::path& dest) -> PulseStatus {
        const auto base = fs::path(group.front()).parent_path().wstring();
        for (const auto& name : group) if (fs::path(name).parent_path() != base) return PULSE_ERROR_ARGUMENT;
        const auto result = engine::ExtractSelected(zip.wstring(), group, base, dest.wstring(), {}, {}, {});
        if (result.status != engine::Status::Ok) std::printf("worker: %s\n", result.error.c_str());
        return result.status == engine::Status::Ok ? PULSE_OK : PULSE_ERROR_STATE;
    });
    return status == PULSE_OK;
}
void Run(Surface& surface, const std::wstring& payload, const fs::path& zip, const fs::path& out, bool grid) {
    std::printf("--- %s ---\n", grid ? "grid" : "tree");
    ArchivePreview v;
    if (!v.SetPayload(payload, zip.wstring(), fs::file_size(zip))) { Check(false, "parse archive"); return; }
    v.SetGridMode(grid); v.SetSort(ArchivePreview::SortKey::Name, false); surface.Draw(v);
    const auto hits = HitMap(v);
    if (!hits.contains(L"a.txt") || !hits.contains(L"b.txt") || !hits.contains(L"c.txt") ||
        !hits.contains(L"left") || !hits.contains(L"right")) { Check(false, "hit-test real archive rows or tiles"); return; }
    const auto a = hits.at(L"a.txt").Center(), b = hits.at(L"b.txt").Center(), c = hits.at(L"c.txt").Center();
    const auto left = hits.at(L"left").Center();
    const Paths ac{L"a.txt", L"c.txt"}, abc{L"a.txt", L"b.txt", L"c.txt"};
    surface.Draw(v); const auto background = surface.Read();
    Click(v, a); Check(Picks(v) == Paths{L"a.txt"}, "plain click selects exactly one");
    Click(v, c, true);
    Check(Picks(v) == ac && v.SelectionCount() == 2, "Ctrl-click selects distinct files in display order");
    surface.Draw(v); const auto painted = surface.Read();
    Check(Changed(background, painted, hits.at(L"a.txt")) > 25 && Changed(background, painted, hits.at(L"c.txt")) > 25 &&
          !Changed(background, painted, hits.at(L"b.txt")), "both selected items visibly change; intervening unselected item does not");
    v.SelectAt(a.x, a.y);
    Check(Picks(v) == ac, "right click on a selected member retains both");
    v.Click(a.x, a.y);
    Check(v.CanDragSelection() && Picks(v) == ac, "drag threshold sees both before release");
    if (!grid) Check(Extract(Picks(v), zip, out / L"siblings"), "real 7-Zip worker extracts both selected root members");
    v.CancelPress(); Check(Picks(v) == ac && !v.CanDragSelection(), "ending drag does not collapse selection");
    v.SelectAt(b.x, b.y); Check(Picks(v) == Paths{L"b.txt"}, "right click outside replaces selection");
    Click(v, a); Click(v, c, false, true); Check(Picks(v) == abc, "Shift-click selects inclusive range");
    Click(v, b, true); Check(Picks(v) == ac, "Ctrl-click toggles selected member off");
    Click(v, a); Check(Picks(v) == Paths{L"a.txt"}, "plain click and release on selected member collapses group");
    v.Key(VK_END, false, true); Check(Picks(v) == abc, "Shift-End extends from anchor");
    v.Key(VK_HOME, true); Check(Picks(v) == abc, "Ctrl-Home moves focus without changing selected set");
    v.Key(VK_SPACE, true); Check(v.SelectionCount() == 4, "Ctrl-Space toggles focused row");
    v.Key('A', true); Check(v.SelectionCount() == (grid ? 5u : 7u), "Ctrl-A selects every visible item");
    Click(v, a); Click(v, c, true);
    v.SetSort(ArchivePreview::SortKey::Name, true);
    Check(Picks(v) == Paths{L"c.txt", L"a.txt"}, "descending reorder retains identities and updates enumeration order");
    v.SetSort(ArchivePreview::SortKey::Name, false);
    v.SetFilter(L"same.txt"); v.Key('A', true);
    const Paths twins{L"left\\same.txt", L"right\\same.txt"};
    Check(Picks(v) == twins && v.SelectionCount() == 2, "filtered select-all excludes context folders and hidden files");
    if (!grid) Check(Extract(Picks(v), zip, out / L"parents"), "real worker retains both parent paths for identical leaf names");
    v.SetFilter(L""); surface.Draw(v);
    Click(v, a);
    // Begin in blank content below the last item; end inside the last rows/tiles.
    const float end_x = grid ? (std::min)(b.x, c.x) : b.x;
    const float end_y = (std::min)(b.y, c.y);
    const float start_x = grid ? (std::max)(b.x, c.x) : end_x + 20;
    const float start_y = (std::max)(hits.at(L"c.txt").bottom, hits.at(L"b.txt").bottom) + 35;
    v.Click(start_x, start_y);
    Check(v.BoxSelecting() && !v.CanDragSelection(), "blank press arms marquee, not outbound drag");
    v.MoveBox(end_x, end_y); surface.Draw(v);
    Check(Picks(v) == Paths{L"b.txt", L"c.txt"}, "marquee selects only intersected two items");
    v.Key(VK_ESCAPE); Check(!v.BoxSelecting() && Picks(v) == Paths{L"a.txt"}, "Escape restores pre-marquee selection");
    v.Click(start_x, start_y, false, true); v.MoveBox(end_x, end_y); v.Release(end_x, end_y);
    Check(!v.BoxSelecting() && Picks(v) == abc, "Shift-marquee unions with prior selection on release");
    v.SelectAt(start_x, start_y); Check(!v.HasSelection(), "context click on background clears selection");
    Click(v, left);
    if (grid) {
        Check(v.GridFolderPath().empty() && Picks(v) == Paths{L"left"}, "single-click folder selects without entering");
        Check(v.DoubleClick(left.x, left.y) && v.GridFolderPath() == L"left" && !v.HasSelection(),
              "double click enters folder and clears old selection");
        v.Key(VK_HOME); Check(Picks(v) == Paths{L"left\\same.txt"}, "keyboard selects child in current folder");
        v.Key(VK_BACK); Check(v.GridFolderPath().empty() && Picks(v) == Paths{L"left"}, "back selects the folder just visited");
    } else {
        if (!hits.contains(twins.front())) { Check(false, "expanded tree has nested file"); return; }
        const auto child = hits.at(twins.front()).Center();
        Click(v, child, true);
        Check(v.SelectionCount() == 2 && Picks(v) == Paths{L"left"} && Picks(v, false) == Paths{L"left", twins.front()},
              "recursive operations prune child under selected ancestor; explicit paths retain both");
        if (!v.SelectedEntries().empty()) {
            const auto entry = v.SelectedEntries().front();
            Check(entry.dir && entry.unpacked == 10, "folder drag has recursive byte total");
        }
        Check(Extract(Picks(v), zip, out / L"ancestor"), "selected parent extracts child once");
        v.DoubleClick(left.x, left.y); surface.Draw(v);
        Check(!HitMap(v).contains(twins.front()), "double click collapses tree branch");
    }
    Click(v, a);
    Check(v.SetPayload(payload, L"another.zip", fs::file_size(zip)) && !v.HasSelection(), "switching archive clears previous selection");
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 4) { std::fprintf(stderr, "usage: test REAL.zip EMPTY-OUTPUT-DIR ABSOLUTE-WORKER.exe\n"); return 2; }
    const fs::path zip = argv[1], out = argv[2], worker = argv[3];
    if (!fs::is_regular_file(zip) || !fs::is_directory(out) || !fs::is_empty(out) || !fs::is_regular_file(worker)) return 2;
    worker_client::ScopedWorkerExecutable scoped(fs::absolute(worker).wstring());
    std::wstring payload, error; uint32_t bytes = 0;
    if (!pulse::preview::MakeArchiveListing(zip.wstring(), payload, bytes, &error)) { std::wprintf(L"Listing: %ls\n", error.c_str()); return 2; }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    HWND w = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, width, height, nullptr, nullptr, nullptr, nullptr);
    if (!w) return 2;
    {
        pulse::ui::Compositor compositor;
        Surface surface{compositor, {}};
        if (!compositor.Init(w) || !surface.Init()) { Check(false, "hidden D2D compositor initialization"); }
        else {
            Run(surface, payload, zip, out, false); Run(surface, payload, zip, out, true);
            ArchivePreview dir;
            const std::wstring folder = L"PULSEARC\t1\tDIR\t-\t0\n0\td\t4\t-\t-\tfolder\n1\t-\t4\t-\t-\tfile\n0\t-\t1\t-\t-\tsecond.txt\n";
            dir.SetPayload(folder, L"Folder", 4); dir.SetGridMode(false); surface.Draw(dir);
            const auto hit = HitMap(dir);
            if (!hit.contains(L"folder")) Check(false, "ordinary folder listing has folder row");
            else {
                Check(!hit.contains(L"folder\\file"), "ordinary DIR starts with its folder collapsed");
                Click(dir, hit.at(L"folder").Center()); surface.Draw(dir);
                Check(HitMap(dir).contains(L"folder\\file"), "ordinary DIR preview still opens on single click");
            }
            surface.Dc()->SetTarget(nullptr);
        }
    }
    DestroyWindow(w); CoUninitialize();
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

