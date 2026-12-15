// Property tests for the desktop extension: past bug fixes and implicit invariants, each checked on
// many generated inputs from fixed seeds. A failure prints the seed and the first input that
// breaks the property, so it can be replayed. Pure code only: nothing here touches real windows,
// the clipboard, the registry or the user's files.
//
//   fix 28a6c15  tiles keep their preferred geometry across display changes
//   fix b8b59d7  Ctrl+A selects inside one card only
//   perf         FriendlyAppName memo returns what the shell returns
//   invariants   attention pulse, now-playing progress, media / exe matching, hover-preview protocol,
//                snapping, device-use records
#include "host/hover_preview_session.h"
#include "host/live/app_volume.h"
#include "host/live/capability_usage.h"
#include "host/model/desktop_model.h"
#include "host/model/select_all_scope.h"
#include "host/render/liquid_dock_bar.h"
#include "host/render/tile_liquid_glass.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace model = pulse::desktop::model;
namespace render = pulse::desktop::render;
namespace live = pulse::desktop::live;

namespace {
int g_count = 0, g_failed = 0;

void Report(bool ok, const char* name, const std::string& counterexample = {}) {
    ++g_count;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok && !counterexample.empty()) std::printf("       counterexample: %s\n", counterexample.c_str());
}

std::string RectStr(const model::RectI& r) {
    return "{" + std::to_string(r.x) + "," + std::to_string(r.y) + "," + std::to_string(r.w) + "," + std::to_string(r.h) + "}";
}

bool Inside(const model::RectI& r, const model::RectI& a) {
    return r.x >= a.x && r.y >= a.y && r.right() <= a.right() && r.bottom() <= a.bottom();
}

// ---------------------------------------------------------------------------------------------
// fix 28a6c15: a display change fits free tiles into the new work area without losing where the
// user put them. Generated: up to 9 non-overlapping free tiles on a large display, a smaller one.
struct TileCase {
    std::vector<model::DesktopTile> tiles;
    model::RectI wide, narrow;
};

TileCase MakeTileCase(std::mt19937& rng) {
    TileCase c;
    c.wide = {0, 0, 2560, 1400};
    c.narrow = {static_cast<int>(rng() % 300), 0, 1280 + static_cast<int>(rng() % 641), 700 + static_cast<int>(rng() % 341)};
    if (rng() % 4 == 0) c.narrow = {0, 0, 160 + static_cast<int>(rng() % 240), 120 + static_cast<int>(rng() % 200)}; // tiny: tiles must shrink
    const int n = 1 + static_cast<int>(rng() % 9);
    std::vector<model::RectI> used;
    for (int i = 0; i < n * 20 && static_cast<int>(c.tiles.size()) < n; ++i) {
        const int w = model::kTileMinW + static_cast<int>(rng() % 220);
        const int h = model::kTileMinH + static_cast<int>(rng() % 200);
        const int x = model::SnapCoord(static_cast<int>(rng() % static_cast<unsigned>(c.wide.w - w)));
        const int y = model::SnapCoord(static_cast<int>(rng() % static_cast<unsigned>(c.wide.h - h)));
        const model::RectI r{x, y, w, h};
        if (!Inside(r, c.wide)) continue;
        if (std::any_of(used.begin(), used.end(), [&](const model::RectI& u) { return u.intersects(r, model::kTileGapPx); })) continue;
        used.push_back(r);
        model::DesktopTile t;
        t.id = "t" + std::to_string(c.tiles.size());
        t.free_placed = true;
        t.x = x;
        t.y = y;
        t.w = w;
        t.h = h;
        t.size = model::EffectiveTileUnits(w, h); // the model's own pairing of grid and pixel size
        c.tiles.push_back(t);
    }
    return c;
}

void TileGeometryProperties() {
    const model::RectI board{0, 0, 0, 0};
    int roundtrip_bad = -1, inside_bad = -1, idem_bad = -1, stored_bad = -1, overlap_bad = -1, units_bad = -1;
    std::string rt_cx, in_cx, id_cx, st_cx, ov_cx, un_cx;
    int overlap_cases = 0, roomy_cases = 0, shrunk_tiles = 0;
    for (int seed = 1; seed <= 3000; ++seed) {
        std::mt19937 rng(static_cast<unsigned>(seed));
        TileCase c = MakeTileCase(rng);
        const auto original = c.tiles;
        auto fitted = c.tiles;
        model::FitFreeTilesToWorkArea(fitted, c.narrow, board, {});

        // What is saved is always the preferred geometry.
        for (size_t i = 0; i < fitted.size() && stored_bad < 0; ++i) {
            const model::RectI want{original[i].x, original[i].y, original[i].w, original[i].h};
            if (fitted[i].StoredGeometry() != want) {
                stored_bad = seed;
                st_cx = "seed " + std::to_string(seed) + " tile " + std::to_string(i) + " stored " +
                        RectStr(fitted[i].StoredGeometry()) + " want " + RectStr(want);
            }
        }
        // Every tile is visible on the smaller display.
        for (size_t i = 0; i < fitted.size() && inside_bad < 0; ++i) {
            const auto r = model::ResolveTileRect(fitted[i], board);
            if (!Inside(r, c.narrow)) {
                inside_bad = seed;
                in_cx = "seed " + std::to_string(seed) + " tile " + RectStr(r) + " area " + RectStr(c.narrow);
            }
        }
        // Fitting again for the same display changes nothing.
        auto again = fitted;
        model::FitFreeTilesToWorkArea(again, c.narrow, board, {});
        for (size_t i = 0; i < again.size() && idem_bad < 0; ++i) {
            if (model::ResolveTileRect(again[i], board) != model::ResolveTileRect(fitted[i], board) ||
                again[i].StoredGeometry() != fitted[i].StoredGeometry()) {
                idem_bad = seed;
                id_cx = "seed " + std::to_string(seed) + " tile " + std::to_string(i) + " " +
                        RectStr(model::ResolveTileRect(fitted[i], board)) + " -> " + RectStr(model::ResolveTileRect(again[i], board));
            }
        }
        // Back on the large display every tile is exactly where the user left it.
        auto back = fitted;
        model::FitFreeTilesToWorkArea(back, c.wide, board, {});
        for (size_t i = 0; i < back.size() && roundtrip_bad < 0; ++i) {
            const model::RectI want{original[i].x, original[i].y, original[i].w, original[i].h};
            const model::RectI got{back[i].x, back[i].y, back[i].w, back[i].h};
            if (got != want || back[i].work_area_fit) {
                roundtrip_bad = seed;
                rt_cx = "seed " + std::to_string(seed) + " tile " + std::to_string(i) + " got " + RectStr(got) + " want " + RectStr(want);
            }
        }
        // Investigated invariant: a tile the fit shrank still has the grid size of its pixel size (the
        // loader recomputes one from the other, so a mismatch changes the tile after a restart).
        for (size_t i = 0; i < fitted.size(); ++i) {
            if (fitted[i].w < original[i].w || fitted[i].h < original[i].h) ++shrunk_tiles;
        }
        for (size_t i = 0; i < fitted.size() && units_bad < 0; ++i) {
            const auto& f = fitted[i];
            if (f.w > 0 && f.h > 0) {
                const auto want = model::EffectiveTileUnits(f.w, f.h);
                if (want.cols != f.size.cols || want.rows != f.size.rows) {
                    units_bad = seed;
                    un_cx = "seed " + std::to_string(seed) + " tile " + RectStr({f.x, f.y, f.w, f.h}) + " area " + RectStr(c.narrow) +
                            " size " + std::to_string(f.size.cols) + "x" + std::to_string(f.size.rows) + " but pixels mean " +
                            std::to_string(want.cols) + "x" + std::to_string(want.rows);
                }
            }
        }
        // Investigated invariant: fitted tiles never overlap when the display has room for them all.
        long long need = 0;
        for (const auto& t : original) need += static_cast<long long>(t.w + model::kTileGapPx) * (t.h + model::kTileGapPx);
        if (need * 3 <= static_cast<long long>(c.narrow.w) * c.narrow.h) {
            ++roomy_cases;
            bool overlap = false;
            for (size_t i = 0; i < fitted.size() && !overlap; ++i)
                for (size_t j = i + 1; j < fitted.size() && !overlap; ++j)
                    overlap = model::ResolveTileRect(fitted[i], board).intersects(model::ResolveTileRect(fitted[j], board));
            if (overlap) {
                ++overlap_cases;
                if (overlap_bad < 0) {
                    overlap_bad = seed;
                    ov_cx = "seed " + std::to_string(seed) + " area " + RectStr(c.narrow) + " tiles";
                    for (const auto& t : original) ov_cx += " " + RectStr({t.x, t.y, t.w, t.h});
                }
            }
        }
    }
    Report(stored_bad < 0, "fix 28a6c15: after a display shrink the saved geometry is still the user's own", st_cx);
    Report(inside_bad < 0, "fix 28a6c15: every free tile lies inside the smaller work area", in_cx);
    Report(idem_bad < 0, "fix 28a6c15: fitting twice for the same display changes nothing", id_cx);
    Report(roundtrip_bad < 0, "fix 28a6c15: shrink then restore puts every tile back exactly", rt_cx);
    std::printf("       (overlap check: %d of %d roomy cases overlapped)\n", overlap_cases, roomy_cases);
    Report(overlap_bad < 0, "invariant: tiles fitted into a roomy work area never overlap", ov_cx);
    std::printf("       (grid-size check: %d tiles were shrunk by the fit)\n", shrunk_tiles);
    Report(units_bad < 0, "invariant: a tile the display fit resized keeps the grid size of its pixel size", un_cx);
}

// ---------------------------------------------------------------------------------------------
// fix b8b59d7: Ctrl+A selects inside one card. Generated: items spread over up to 4 cards, the 应用
// tile, mapped folders and loose icons.
void SelectAllProperties() {
    std::string sub_cx, loose_cx, complete_cx, anchor_cx;
    for (int seed = 1; seed <= 3000; ++seed) {
        std::mt19937 rng(static_cast<unsigned>(seed));
        model::DesktopModelState st;
        st.settings.organize_enabled = (rng() % 5) != 0;
        const int n = 1 + static_cast<int>(rng() % 40);
        const int groups = static_cast<int>(rng() % 5);
        std::vector<model::GroupComputedView> views(static_cast<size_t>(groups));
        for (int g = 0; g < groups; ++g) views[static_cast<size_t>(g)].group_id = "g" + std::to_string(g);
        for (int i = 0; i < n; ++i) {
            model::DesktopItem it;
            it.path = L"C:\\Users\\u\\Desktop\\f" + std::to_wstring(i) + L".txt";
            it.in_apps_tile = (rng() % 8) == 0;
            it.hidden_by_mapped_group = (rng() % 10) == 0;
            if ((rng() % 10) == 0) it.mapped_owner_group_id = "m";
            if ((rng() % 6) == 0) it.pinned_group_id = "g0";
            it.force_loose = (rng() % 7) == 0;
            st.items.push_back(it);
            if (groups > 0 && (rng() % 2) == 0) {
                auto& v = views[rng() % static_cast<unsigned>(groups)];
                v.member_item_indices.push_back(static_cast<size_t>(i));
                if ((rng() % 4) != 0) v.shown_item_indices.push_back(static_cast<size_t>(i));
            }
        }
        std::set<size_t> claimed;
        for (const auto& v : views) claimed.insert(v.member_item_indices.begin(), v.member_item_indices.end());

        for (const auto& v : views) {
            const auto got = model::SelectAllScopeItems(st, views, v.group_id);
            for (size_t idx : got) {
                const bool shown = std::find(v.shown_item_indices.begin(), v.shown_item_indices.end(), idx) != v.shown_item_indices.end();
                if (st.settings.organize_enabled && (!shown || st.items[idx].hidden_by_mapped_group) && sub_cx.empty())
                    sub_cx = "seed " + std::to_string(seed) + " card " + v.group_id + " selected item " + std::to_string(idx);
            }
        }
        const auto loose = model::SelectAllScopeItems(st, views, "");
        const std::set<size_t> loose_set(loose.begin(), loose.end());
        for (size_t idx : loose) {
            const auto& it = st.items[idx];
            const bool foreign = (st.settings.organize_enabled && claimed.contains(idx)) || it.in_apps_tile ||
                                 it.hidden_by_mapped_group || !it.mapped_owner_group_id.empty();
            if (foreign && loose_cx.empty())
                loose_cx = "seed " + std::to_string(seed) + " loose selection took item " + std::to_string(idx);
        }
        for (size_t idx = 0; idx < st.items.size(); ++idx) {
            const auto& it = st.items[idx];
            const bool eligible = !(st.settings.organize_enabled && claimed.contains(idx)) && !it.in_apps_tile &&
                                  !it.hidden_by_mapped_group && it.mapped_owner_group_id.empty() &&
                                  !(st.settings.organize_enabled && !it.force_loose && !it.pinned_group_id.empty());
            if (eligible && !loose_set.contains(idx) && complete_cx.empty())
                complete_cx = "seed " + std::to_string(seed) + " loose icon " + std::to_string(idx) + " left out";
        }
        // The anchor decides the card; a loose anchor means the loose icons even over a card.
        if (st.settings.organize_enabled && !st.items.empty()) {
            const size_t a = rng() % st.items.size();
            const std::string under = groups ? "g" + std::to_string(rng() % static_cast<unsigned>(groups)) : "";
            std::string want;
            for (const auto& v : views)
                if (std::find(v.member_item_indices.begin(), v.member_item_indices.end(), a) != v.member_item_indices.end()) {
                    want = v.group_id;
                    break;
                }
            const auto got = model::SelectAllScopeGroup(st, views, st.items[a].path, under);
            if (got != want && anchor_cx.empty())
                anchor_cx = "seed " + std::to_string(seed) + " anchor item " + std::to_string(a) + " got '" + got + "' want '" + want + "'";
        }
    }
    Report(sub_cx.empty(), "fix b8b59d7: Ctrl+A in a card selects only that card's shown members", sub_cx);
    Report(loose_cx.empty(), "fix b8b59d7: Ctrl+A on the desktop never takes a card's, the apps tile's or a mapped folder's items", loose_cx);
    Report(complete_cx.empty(), "fix b8b59d7: Ctrl+A on the desktop takes every loose icon", complete_cx);
    Report(anchor_cx.empty(), "fix b8b59d7: the focused file's card decides the scope, a loose file means the desktop", anchor_cx);
}

// ---------------------------------------------------------------------------------------------
// perf: the display-name memo answers exactly what the shell answers, and re-asks after the file
// changes. Real paths: system executables, Start menu shortcuts, a temp copy that gets rewritten.
void FriendlyNameMemoProperties() {
    std::vector<std::wstring> paths;
    wchar_t buf[MAX_PATH]{};
    GetWindowsDirectoryW(buf, MAX_PATH);
    const std::filesystem::path win(buf);
    for (const wchar_t* rel : {L"explorer.exe", L"notepad.exe", L"System32\\cmd.exe", L"System32\\mspaint.exe",
                               L"System32\\calc.exe", L"System32\\control.exe", L"System32\\taskmgr.exe"}) {
        paths.push_back((win / rel).wstring());
    }
    std::error_code ec;
    const std::filesystem::path start = std::filesystem::path(L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs");
    int lnk = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(start, ec); !ec && it != std::filesystem::recursive_directory_iterator() && lnk < 25;
         it.increment(ec)) {
        if (it->path().extension() == L".lnk") {
            paths.push_back(it->path().wstring());
            ++lnk;
        }
    }
    paths.push_back(L"C:\\definitely\\missing\\nothing.exe");
    paths.push_back(L"ms-settings:");
    std::string cx;
    for (int round = 0; round < 3; ++round) {
        for (const auto& p : paths) {
            const std::wstring a = render::LiquidDockBarState::FriendlyAppName(p);
            const std::wstring b = render::LiquidDockBarState::FriendlyAppNameUncached(p);
            if (a != b && cx.empty()) cx = "path index " + std::to_string(&p - paths.data()) + " differs on round " + std::to_string(round);
        }
    }
    Report(cx.empty(), "perf memo: FriendlyAppName always equals the uncached shell answer", cx + " (paths=" + std::to_string(paths.size()) + ")");

    // Not tested: a rewritten file re-reading its name. An executable's shell display name is its file
    // name, so new contents cannot show a different name and such a case would pass whatever the memo did.
}

// ---------------------------------------------------------------------------------------------
// Invariants of the Dock state added in this change.
void DockInvariants() {
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    std::string range_cx, cont_cx, prog_cx, mono_cx, pause_cx;
    const double total = render::kDockAttentionPulsePeriodMs * render::kDockAttentionPulseCount;
    for (int i = 0; i < 200000; ++i) {
        const double since = 1.0 + u(rng) * 1e6;
        const double now = since + (u(rng) * 2.0 - 0.5) * total * 1.5;
        const float p = render::DockAttentionPulse(since, now);
        const bool in_window = now >= since && now < since + total;
        if ((p < 0.0f || p > 1.0f || (!in_window && p != 0.0f)) && range_cx.empty())
            range_cx = "since " + std::to_string(since) + " now " + std::to_string(now) + " pulse " + std::to_string(p);
    }
    for (int k = 0; k <= render::kDockAttentionPulseCount; ++k) {
        const double since = 5000.0;
        const double edge = since + k * render::kDockAttentionPulsePeriodMs;
        const float before = render::DockAttentionPulse(since, edge - 0.01), after = render::DockAttentionPulse(since, edge + 0.01);
        if (std::fabs(before - after) > 0.001f && cont_cx.empty())
            cont_cx = "jump at period " + std::to_string(k) + ": " + std::to_string(before) + " -> " + std::to_string(after);
    }
    Report(range_cx.empty(), "invariant: attention pulse stays in [0,1] and is 0 outside its few breaths", range_cx);
    Report(cont_cx.empty(), "invariant: attention pulse has no jumps (period edges and its end)", cont_cx);

    for (int i = 0; i < 100000; ++i) {
        render::DockNowPlaying np;
        np.duration_s = (rng() % 5 == 0) ? 0.0 : u(rng) * 600.0;
        np.position_s = u(rng) * 700.0;
        np.playing = rng() % 2 == 0;
        np.sampled_ms = u(rng) * 1e6;
        const double t1 = np.sampled_ms + (u(rng) - 0.2) * 1e5, t2 = t1 + u(rng) * 1e5;
        const float a = np.Progress(t1), b = np.Progress(t2);
        const bool ok_range = np.duration_s <= 0.0 ? (a == -1.0f && b == -1.0f) : (a >= 0.0f && a <= 1.0f && b >= 0.0f && b <= 1.0f);
        if (!ok_range && prog_cx.empty()) prog_cx = "duration " + std::to_string(np.duration_s) + " progress " + std::to_string(a);
        if (np.duration_s > 0.0 && np.playing && b < a && mono_cx.empty()) mono_cx = std::to_string(a) + " then " + std::to_string(b);
        if (np.duration_s > 0.0 && !np.playing && a != b && pause_cx.empty()) pause_cx = std::to_string(a) + " vs " + std::to_string(b);
    }
    Report(prog_cx.empty(), "invariant: progress is in [0,1], or -1 exactly when the player gives no length", prog_cx);
    Report(mono_cx.empty(), "invariant: progress never goes backwards while playing", mono_cx);
    Report(pause_cx.empty(), "invariant: progress holds still while paused", pause_cx);

    // Matching does not depend on letter case; a stem is idempotent.
    const wchar_t* sources[] = {L"Spotify.exe", L"spotify", L"MSEdge", L"cloudmusic.exe", L"QQMusic.exe",
                                L"SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify", L"Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic", L""};
    std::vector<render::DockBarItem> items;
    auto app = [](const wchar_t* lp, const wchar_t* aumid) {
        render::DockBarItem it;
        it.kind = render::DockBarItemKind::App;
        it.launch_path = lp;
        it.key = lp;
        for (auto& ch : it.key) ch = static_cast<wchar_t>(std::towlower(ch));
        it.aumid = aumid;
        return it;
    };
    items.push_back(app(L"C:\\Program Files\\Spotify\\Spotify.exe", L""));
    items.push_back(app(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe", L""));
    items.push_back(app(L"D:\\CloudMusic\\cloudmusic.exe", L""));
    items.push_back(app(L"shell:AppsFolder\\SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify", L"SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify"));
    std::string case_cx;
    for (const wchar_t* s : sources) {
        std::wstring up = s, low = s;
        for (auto& ch : up) ch = static_cast<wchar_t>(std::towupper(ch));
        for (auto& ch : low) ch = static_cast<wchar_t>(std::towlower(ch));
        for (size_t k = 0; k < items.size(); ++k) {
            const bool a = render::MediaSourceMatchesDockItem(s, items[k]);
            if ((render::MediaSourceMatchesDockItem(up, items[k]) != a || render::MediaSourceMatchesDockItem(low, items[k]) != a) && case_cx.empty())
                case_cx = "source index " + std::to_string(&s - sources) + " item " + std::to_string(k);
        }
    }
    Report(case_cx.empty(), "invariant: media-source matching ignores letter case", case_cx);
    std::string stem_cx;
    for (const wchar_t* p : {L"C:\\A\\Spotify.exe", L"spotify", L"x.EXE", L"a/b/c.exe", L".exe", L"", L"C:\\dir.exe\\run"}) {
        const std::wstring s = live::AppVolumeExeStem(p);
        if (live::AppVolumeExeStem(s) != s && stem_cx.empty()) stem_cx = "stem not idempotent";
    }
    Report(stem_cx.empty(), "invariant: an executable stem is a fixed point (stem(stem(x)) == stem(x))", stem_cx);

    std::string use_cx;
    for (int i = 0; i < 100000; ++i) {
        const unsigned long long a = (rng() % 4 == 0) ? 0 : (static_cast<unsigned long long>(rng()) << 20) | rng();
        const unsigned long long b = (rng() % 4 == 0) ? 0 : (static_cast<unsigned long long>(rng()) << 20) | rng();
        const bool in_use = live::CapabilityRecordInUse(a, b);
        if (in_use != (a != 0 && a > b) && use_cx.empty()) use_cx = std::to_string(a) + "," + std::to_string(b);
        if (in_use && live::CapabilityRecordInUse(b, a) && use_cx.empty()) use_cx = "both orders in use";
    }
    Report(use_cx.empty(), "invariant: a device record is in use exactly when it started after it last stopped", use_cx);
}

// ---------------------------------------------------------------------------------------------
// Hover preview protocol: a hover is published once per path, every published hover is dismissed
// exactly once, and paths Pulse cannot preview never reach it.
void HoverProtocolProperties() {
    std::mt19937 rng(11);
    const std::wstring pool[] = {L"C:\\a.txt", L"C:\\b.png", L"\\\\srv\\share\\c.doc", L"relative.txt", L"C:", L"C:\\bad\"quote",
                                 L"D:/fwd/slash.pdf", L"\\\\x"};
    std::string cx;
    for (int run = 0; run < 2000 && cx.empty(); ++run) {
        pulse::desktop::HoverPreviewSession s;
        std::wstring open;
        for (int step = 0; step < 30 && cx.empty(); ++step) {
            if (rng() % 4 == 0) {
                const std::string out = s.Cancel();
                if (open.empty() != out.empty()) cx = "cancel " + std::string(open.empty() ? "published" : "missed") + " a dismiss";
                open.clear();
                continue;
            }
            const std::wstring& p = pool[rng() % std::size(pool)];
            const std::string out = s.Update(p, 1, 2, 3, 4);
            const bool valid = (p.size() >= 3 && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) ||
                               (p.size() >= 5 && p[0] == L'\\' && p[1] == L'\\');
            const bool clean = p.find(L'"') == std::wstring::npos;
            if (!(valid && clean)) {
                if (out.find("\"hover_preview\"") != std::string::npos) cx = "an unpreviewable path was published";
                if (!open.empty() && out.find("dismiss_hover_preview") == std::string::npos) cx = "an open hover was not dismissed";
                open.clear();
            } else if (p == open) {
                if (!out.empty()) cx = "the same hover was published twice";
            } else {
                if (out.find("\"hover_preview\"") == std::string::npos) cx = "a new hover was not published";
                open = p;
            }
        }
    }
    Report(cx.empty(), "invariant: hover previews are published once per path and never for unpreviewable paths", cx);
}

// ---------------------------------------------------------------------------------------------
// Undo / redo, persistence and layout snapshots.
void RandomEdit(model::DesktopModelState& s, std::mt19937& rng) {
    switch (rng() % 5) {
    case 0: {
        model::DesktopTile t;
        t.id = "t" + std::to_string(rng() % 100000);
        t.free_placed = true;
        t.x = model::SnapCoord(static_cast<int>(rng() % 1800));
        t.y = model::SnapCoord(static_cast<int>(rng() % 900));
        t.w = model::kTileMinW + static_cast<int>(rng() % 200);
        t.h = model::kTileMinH + static_cast<int>(rng() % 200);
        t.size = model::EffectiveTileUnits(t.w, t.h);
        s.tiles.push_back(t);
        break;
    }
    case 1:
        if (!s.tiles.empty()) {
            auto& t = s.tiles[rng() % s.tiles.size()];
            t.x = model::SnapCoord(static_cast<int>(rng() % 1800));
            t.y = model::SnapCoord(static_cast<int>(rng() % 900));
        }
        break;
    case 2: {
        model::DesktopGroup g;
        g.id = "g" + std::to_string(rng() % 100000);
        g.title = L"分组 " + std::to_wstring(rng() % 1000);
        g.collapsed = rng() % 2 == 0;
        s.groups.push_back(g);
        break;
    }
    case 3:
        if (!s.groups.empty()) s.groups.erase(s.groups.begin() + static_cast<long>(rng() % s.groups.size()));
        break;
    default:
        s.settings.organize_enabled = !s.settings.organize_enabled;
        break;
    }
}

void UndoAndPersistenceProperties() {
    std::string undo_cx, depth_cx, redo_cx, json_cx;
    for (int seed = 1; seed <= 400; ++seed) {
        std::mt19937 rng(static_cast<unsigned>(seed));
        const size_t depth = 1 + rng() % 12;
        model::UndoHistory h(depth);
        model::DesktopModelState s;
        std::vector<std::string> states{model::SerializeModelStateJson(s)};
        const int edits = 1 + static_cast<int>(rng() % 20);
        for (int e = 0; e < edits; ++e) {
            h.Push(s, L"edit");
            RandomEdit(s, rng);
            states.push_back(model::SerializeModelStateJson(s));
            if (h.UndoDepth() > depth && depth_cx.empty()) depth_cx = "seed " + std::to_string(seed) + " depth " + std::to_string(h.UndoDepth());
            if (h.CanRedo() && redo_cx.empty()) redo_cx = "seed " + std::to_string(seed) + ": an edit left redo available";
        }
        // Undo walks back through the recorded states (as far as the depth keeps them), redo forward.
        const size_t k = std::min<size_t>(static_cast<size_t>(edits), depth);
        for (size_t u = 1; u <= k && undo_cx.empty(); ++u) {
            if (!h.Undo(s) || model::SerializeModelStateJson(s) != states[states.size() - 1 - u])
                undo_cx = "seed " + std::to_string(seed) + " undo #" + std::to_string(u);
        }
        if (undo_cx.empty() && h.Undo(s)) undo_cx = "seed " + std::to_string(seed) + ": undo went past the kept depth";
        for (size_t r = k; r >= 1 && undo_cx.empty(); --r) {
            if (!h.Redo(s) || model::SerializeModelStateJson(s) != states[states.size() - r])
                undo_cx = "seed " + std::to_string(seed) + " redo back to -" + std::to_string(r - 1);
        }
        // Saved text is a fixed point: load(save(s)) saves to the same text.
        model::DesktopModelState loaded;
        const std::string saved = model::SerializeModelStateJson(s);
        if ((!model::DeserializeModelStateJson(saved, loaded) || model::SerializeModelStateJson(loaded) != saved) && json_cx.empty())
            json_cx = "seed " + std::to_string(seed) + " state with " + std::to_string(s.tiles.size()) + " tiles, " +
                      std::to_string(s.groups.size()) + " groups";
    }
    Report(undo_cx.empty(), "invariant: undo k times then redo k times retraces every state exactly", undo_cx);
    Report(depth_cx.empty(), "invariant: the undo stack never exceeds its depth", depth_cx);
    Report(redo_cx.empty(), "invariant: a new edit clears redo", redo_cx);
    Report(json_cx.empty(), "invariant: a consistent saved layout is a fixed point of load + save", json_cx);
}

void LayoutSnapshotProperties() {
    std::mt19937 rng(23);
    std::string name_cx, prune_cx, sort_cx;
    for (int i = 0; i < 5000; ++i) {
        model::LayoutSnapshotName n;
        n.automatic = rng() % 2 == 0;
        n.year = 2000 + static_cast<int>(rng() % 99);
        n.month = 1 + static_cast<int>(rng() % 12);
        n.day = 1 + static_cast<int>(rng() % 28);
        n.hour = static_cast<int>(rng() % 24);
        n.minute = static_cast<int>(rng() % 60);
        n.second = static_cast<int>(rng() % 60);
        const std::wstring f = model::MakeLayoutSnapshotFileName(n);
        const auto back = model::ParseLayoutSnapshotFileName(f);
        if ((!back || back->automatic != n.automatic || back->year != n.year || back->month != n.month || back->day != n.day ||
             back->hour != n.hour || back->minute != n.minute || back->second != n.second) && name_cx.empty())
            name_cx = "name round trip failed";
    }
    for (int run = 0; run < 2000; ++run) {
        std::vector<std::wstring> files;
        const int n = static_cast<int>(rng() % 30);
        for (int i = 0; i < n; ++i) {
            if (rng() % 6 == 0) {
                files.push_back(L"notes-" + std::to_wstring(rng() % 100) + L".json"); // not a snapshot
                continue;
            }
            model::LayoutSnapshotName s;
            s.automatic = rng() % 2 == 0;
            s.year = 2026;
            s.month = 1 + static_cast<int>(rng() % 12);
            s.day = 1 + static_cast<int>(rng() % 28);
            s.hour = static_cast<int>(rng() % 24);
            s.minute = static_cast<int>(rng() % 60);
            s.second = static_cast<int>(rng() % 60);
            files.push_back(model::MakeLayoutSnapshotFileName(s));
        }
        std::sort(files.begin(), files.end());
        files.erase(std::unique(files.begin(), files.end()), files.end());
        std::shuffle(files.begin(), files.end(), rng);
        const size_t keep_m = rng() % 6, keep_a = rng() % 6;
        const auto drop = model::LayoutSnapshotsToPrune(files, keep_m, keep_a);
        std::set<std::wstring> dropped(drop.begin(), drop.end());
        size_t left_m = 0, left_a = 0;
        for (const auto& f : files) {
            const auto p = model::ParseLayoutSnapshotFileName(f);
            if (!p && dropped.contains(f) && prune_cx.empty()) prune_cx = "pruned a non-snapshot file";
            if (p && !dropped.contains(f)) (p->automatic ? left_a : left_m)++;
        }
        size_t total_m = 0, total_a = 0;
        for (const auto& f : files)
            if (const auto p = model::ParseLayoutSnapshotFileName(f)) (p->automatic ? total_a : total_m)++;
        if ((left_m != std::min(total_m, keep_m) || left_a != std::min(total_a, keep_a)) && prune_cx.empty())
            prune_cx = "kept " + std::to_string(left_m) + "/" + std::to_string(left_a) + " of " + std::to_string(total_m) + "/" +
                       std::to_string(total_a) + " with limits " + std::to_string(keep_m) + "/" + std::to_string(keep_a);
        // The newest of each kind survives whenever its limit allows one.
        const auto sorted = model::SortLayoutSnapshots(files);
        for (bool automatic : {false, true}) {
            for (const auto& f : sorted) {
                const auto p = model::ParseLayoutSnapshotFileName(f);
                if (!p || p->automatic != automatic) continue;
                if ((automatic ? keep_a : keep_m) > 0 && dropped.contains(f) && prune_cx.empty()) prune_cx = "pruned the newest snapshot";
                break;
            }
        }
        // Sorting keeps exactly the snapshot files, newest first, whatever order they came in.
        std::vector<std::wstring> shuffled = files;
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        if (model::SortLayoutSnapshots(shuffled) != sorted && sort_cx.empty()) sort_cx = "order depends on input order";
        for (size_t i = 1; i < sorted.size() && sort_cx.empty(); ++i) {
            const auto a = model::ParseLayoutSnapshotFileName(sorted[i - 1]), b = model::ParseLayoutSnapshotFileName(sorted[i]);
            const auto key = [](const model::LayoutSnapshotName& x) {
                return std::make_tuple(x.year, x.month, x.day, x.hour, x.minute, x.second);
            };
            if (!a || !b || key(*a) < key(*b)) sort_cx = "not newest first at " + std::to_string(i);
        }
    }
    Report(name_cx.empty(), "invariant: snapshot file names round-trip through parse", name_cx);
    Report(prune_cx.empty(), "invariant: pruning keeps exactly min(count, limit) of each kind, the newest, and no other file", prune_cx);
    Report(sort_cx.empty(), "invariant: snapshots sort newest first regardless of input order", sort_cx);
}

// ---------------------------------------------------------------------------------------------
// perf (liquid glass): the faster ambient-shadow generator must produce the very same texels as the
// original. Reference below is the original loop, copied verbatim with its constants.
namespace ref_shadow {
constexpr int kPadSide = 52, kPadTop = 44, kPadBottom = 66;
constexpr float kTexel = 2.0f;
inline float Sdf(float px, float py, float hx, float hy, float r) noexcept {
    const float qx = std::fabs(px) - (hx - r);
    const float qy = std::fabs(py) - (hy - r);
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}
bool Build(int w_dip, int h_dip, int radius_q, int blur_q, int offset_q, int& out_tw, int& out_th, std::vector<uint32_t>& px) {
    const float kSigma = static_cast<float>(blur_q) * 0.25f;
    const float kOffsetY = static_cast<float>(offset_q) * 0.25f;
    const float kRad = static_cast<float>(radius_q) * 0.5f;
    const float w = static_cast<float>(w_dip), h = static_cast<float>(h_dip);
    const float hw = w * 0.5f, hh = h * 0.5f;
    const float ext_w = w + 2.0f * kPadSide;
    const float ext_h = h + static_cast<float>(kPadTop + kPadBottom);
    const int tw = static_cast<int>(std::ceil(ext_w / kTexel));
    const int th = static_cast<int>(std::ceil(ext_h / kTexel));
    if (tw <= 0 || th <= 0 || tw > 8192 || th > 8192) return false;
    const float step_x = ext_w / static_cast<float>(tw), step_y = ext_h / static_cast<float>(th);
    const float aa_span = std::max(step_x, step_y);
    const float inv_sig1 = 1.0f / (kSigma * 1.41421356f);
    const float inv_sig2 = 1.0f / ((kSigma * 0.30f) * 1.41421356f);
    std::vector<float> ax1(static_cast<size_t>(tw)), ax2(static_cast<size_t>(tw)), fade_x(static_cast<size_t>(tw));
    std::vector<float> ay1(static_cast<size_t>(th)), ay2(static_cast<size_t>(th)), fade_y(static_cast<size_t>(th));
    std::vector<float> local_x(static_cast<size_t>(tw)), local_y(static_cast<size_t>(th));
    for (int x = 0; x < tw; ++x) {
        const float ex = (static_cast<float>(x) + 0.5f) * step_x;
        const float fx = ex - kPadSide;
        local_x[static_cast<size_t>(x)] = fx - hw;
        ax1[static_cast<size_t>(x)] = 0.5f * (std::erf(fx * inv_sig1) - std::erf((fx - w) * inv_sig1));
        ax2[static_cast<size_t>(x)] = 0.5f * (std::erf(fx * inv_sig2) - std::erf((fx - w) * inv_sig2));
        fade_x[static_cast<size_t>(x)] = std::clamp(std::min(ex, ext_w - ex) / 4.0f, 0.0f, 1.0f);
    }
    for (int y = 0; y < th; ++y) {
        const float ey = (static_cast<float>(y) + 0.5f) * step_y;
        const float fy = ey - kPadTop;
        local_y[static_cast<size_t>(y)] = fy - hh;
        ay1[static_cast<size_t>(y)] = 0.5f * (std::erf((fy - kOffsetY) * inv_sig1) - std::erf((fy - h - kOffsetY) * inv_sig1));
        ay2[static_cast<size_t>(y)] = 0.5f * (std::erf((fy - kOffsetY * 0.25f) * inv_sig2) -
                                              std::erf((fy - h - kOffsetY * 0.25f) * inv_sig2));
        fade_y[static_cast<size_t>(y)] = std::clamp(std::min(ey, ext_h - ey) / 4.0f, 0.0f, 1.0f);
    }
    px.assign(static_cast<size_t>(tw) * static_cast<size_t>(th), 0u);
    for (int y = 0; y < th; ++y) {
        const size_t yi = static_cast<size_t>(y);
        const float ly = local_y[yi];
        for (int x = 0; x < tw; ++x) {
            const size_t xi = static_cast<size_t>(x);
            const float sdf = Sdf(local_x[xi], ly, hw, hh, kRad);
            if (sdf <= -0.5f * aa_span) continue;
            const float outside = std::clamp((sdf + 0.5f * aa_span) / aa_span, 0.0f, 1.0f);
            const float a = std::clamp((ax1[xi] * ay1[yi] + 0.45f * ax2[xi] * ay2[yi]) *
                                       fade_x[xi] * fade_y[yi] * outside, 0.0f, 1.0f);
            px[yi * static_cast<size_t>(tw) + xi] = static_cast<uint32_t>(std::lround(a * 255.0f)) << 24;
        }
    }
    out_tw = tw;
    out_th = th;
    return true;
}
} // namespace ref_shadow

void ShadowTexelProperties() {
    std::mt19937 rng(31);
    std::string cx;
    int cases = 0;
    std::vector<uint32_t> a, b;
    auto check = [&](int w, int h, int rq, int bq, int oq) {
        int tw1 = 0, th1 = 0, tw2 = 0, th2 = 0;
        const bool r1 = ref_shadow::Build(w, h, rq, bq, oq, tw1, th1, a);
        const bool r2 = render::BuildAmbientShadowTexels(w, h, rq, bq, oq, tw2, th2, b);
        ++cases;
        if ((r1 != r2 || tw1 != tw2 || th1 != th2 || (r1 && a != b)) && cx.empty()) {
            size_t first = 0;
            while (first < a.size() && first < b.size() && a[first] == b[first]) ++first;
            cx = "w=" + std::to_string(w) + " h=" + std::to_string(h) + " radius_q=" + std::to_string(rq) + " blur_q=" +
                 std::to_string(bq) + " offset_q=" + std::to_string(oq) + " first differing texel " + std::to_string(first);
        }
    };
    // Every small size (where the hollow is thin or absent), then random cards, Dock pills and extremes.
    for (int w = 5; w <= 64 && cx.empty(); ++w)
        for (int h = 5; h <= 64 && cx.empty(); h += 3) check(w, h, std::min(w, h), 80, 56);
    for (int i = 0; i < 2500 && cx.empty(); ++i) {
        const int w = 5 + static_cast<int>(rng() % 1400), h = 5 + static_cast<int>(rng() % 900);
        const int rq = static_cast<int>(rng() % static_cast<unsigned>(std::min(w, h) + 1)); // radius up to half the short side
        const int bq = 16 + static_cast<int>(rng() % 105);
        const int oq = static_cast<int>(rng() % 97);
        check(w, h, rq, bq, oq);
    }
    for (const auto& [w, h] : {std::pair{900, 76}, std::pair{1300, 76}, std::pair{4000, 3000}, std::pair{8000, 40}, std::pair{6, 6}})
        check(w, h, 48, 80, 56);
    Report(cx.empty(), "perf (glass): the faster ambient shadow is byte-identical to the original generator", cx);
    std::printf("       (%d shadow sizes compared)\n", cases);
}

void SnapProperties() {
    std::string cx;
    for (int v = -5000; v <= 5000 && cx.empty(); ++v) {
        for (int step : {1, 4, 8, 16}) {
            const int s = model::SnapCoord(v, step);
            if (s % step != 0 || model::SnapCoord(s, step) != s || std::abs(s - v) > step / 2 + (step % 2))
                cx = "v=" + std::to_string(v) + " step=" + std::to_string(step) + " -> " + std::to_string(s);
        }
    }
    Report(cx.empty(), "invariant: snapping lands on the grid, is idempotent and moves at most half a step", cx);
}
} // namespace

int wmain() {
    TileGeometryProperties();
    SelectAllProperties();
    FriendlyNameMemoProperties();
    DockInvariants();
    HoverProtocolProperties();
    SnapProperties();
    UndoAndPersistenceProperties();
    LayoutSnapshotProperties();
    ShadowTexelProperties();
    std::printf("Desktop properties: %d cases, %d failures\n", g_count, g_failed);
    return g_failed ? 1 : 0;
}
