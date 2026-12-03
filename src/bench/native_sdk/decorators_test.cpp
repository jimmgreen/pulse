#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../../app/extension_decorators_ui.h"
#include "../../app/extensions/decorator_registry.h"
#include "../../app/extensions/icon_registry.h"
#include "../../app/extensions/native/decorators_adapter.h"
#include "../../app/extensions/native/diagnostics_adapter.h"
#include "../../ui/extension_decorator_types.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using namespace pulse::extensions::decorators;
using namespace pulse::extensions::native;
using namespace pulse::app;
using namespace pulse::ui;

int g_passed = 0;
int g_failed = 0;

void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    std::fflush(stdout);
    if (ok) ++g_passed;
    else ++g_failed;
}

PulseStringView V(std::string_view text) noexcept {
    return PulseStringView{text.data(), static_cast<uint32_t>(text.size())};
}

Item MakeItem(std::wstring path, uint64_t size = 128, uint64_t mtime = 133000000000000000ull, bool is_dir = false) {
    Item item;
    item.path = std::move(path);
    item.is_dir = is_dir;
    item.size = is_dir ? 0 : size;
    item.mtime = mtime;
    return item;
}

bool Near(float a, float b, float eps = 0.01f) noexcept {
    return std::fabs(a - b) <= eps;
}

} // namespace

int main() {
    // 1. Path eligibility, extension parsing, and filter matching.
    {
        Check(IsEligiblePath(L"C:\\Users\\demo\\a.txt") &&
                  IsEligiblePath(L"D:/work/sub/b.png") &&
                  IsEligiblePath(L"\\\\?\\C:\\very\\long\\path.dat") &&
                  IsEligiblePath(L"pulse:vfs:pkg.one/mount_a/dir/file.txt"),
              "IsEligiblePath allows local drive paths, extended local paths, and valid VFS paths");

        Check(!IsEligiblePath(L"") &&
                  !IsEligiblePath(L"relative\\file.txt") &&
                  !IsEligiblePath(L"C:relative.txt") &&
                  !IsEligiblePath(L"\\\\server\\share\\file.txt") &&
                  !IsEligiblePath(L"//server/share/file.txt") &&
                  !IsEligiblePath(L"\\\\?\\UNC\\server\\share\\file.txt") &&
                  !IsEligiblePath(L"\\\\?\\unc\\server\\share\\file.txt") &&
                  !IsEligiblePath(L"pulse:search:hello") &&
                  !IsEligiblePath(L"pulse:tag:0") &&
                  !IsEligiblePath(L"pulse:device:phone1") &&
                  !IsEligiblePath(L"pulse:vfs:badonly") &&
                  !IsEligiblePath(L"pulse:vfs:pkg/mnt/../escape") &&
                  !IsEligiblePath(L"shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"),
              "IsEligiblePath rejects UNC, virtual views, shell URIs, relative paths, and malformed VFS paths");

        std::vector<std::wstring> exts;
        Check(ParseExtensions(L".JPG; png ; .TIF;;", exts) && exts.size() == 3 &&
                  exts[0] == L".jpg" && exts[1] == L".png" && exts[2] == L".tif",
              "ParseExtensions normalizes case, dots, spaces, and empties");
        Check(!ParseExtensions(L".a/b", exts) && !ParseExtensions(L".x.y", exts) && !ParseExtensions(L"*", exts),
              "ParseExtensions rejects malformed patterns");

        ProviderInfo info;
        info.package_id = "acme.meta";
        info.id = "git-info";
        info.applies_to = PULSE_DECORATOR_APPLIES_FILES;
        info.extensions = {L".jpg", L".png"};
        Check(info.Key() == L"acme.meta/git-info", "ProviderInfo::Key formats as <package>/<id>");
        Check(Applies(info, MakeItem(L"C:\\x\\IMG.JPG")) &&
                  !Applies(info, MakeItem(L"C:\\x\\note.txt")) &&
                  !Applies(info, MakeItem(L"C:\\x\\photos.jpg", 0, 0, true)),
              "Applies respects files-only and case-insensitive extensions");
    }

    // 2. Adapter ABI validation, diagnostics, thread guard, and per-package limits (2 + 2).
    {
        Registry registry;
        auto sink = std::make_shared<DiagnosticsSink>();
        DecoratorsAdapter adapter("pkg.alpha", [] { return true; }, sink, nullptr, &registry);

        PulseDecoratorsV1 table{};
        Check(adapter.Query(2, &table, sizeof(table)) == PULSE_ERROR_ABI &&
                  adapter.Query(PULSE_DECORATORS_VERSION_1, &table, sizeof(table) - 1) == PULSE_ERROR_ARGUMENT &&
                  adapter.Query(PULSE_DECORATORS_VERSION_1, &table, sizeof(table)) == PULSE_OK,
              "DecoratorsAdapter::Query validates ABI version and table size");

        const auto noop_item = [](void*, const PulseItemDecorationBatch*) noexcept -> PulseStatus { return PULSE_OK; };
        const auto noop_details = [](void*, const PulseDetailsRequest*) noexcept -> PulseStatus { return PULSE_OK; };

        PulseItemDecoratorDesc idesc{};
        idesc.size = sizeof(idesc);
        idesc.id = V("bad id");
        idesc.title = V("Title");
        idesc.query = noop_item;
        PulseDecoratorHandle h = 0;
        Check(table.register_item_decorator(table.context, &idesc, &h) == PULSE_ERROR_ARGUMENT && h == 0 &&
                  sink->Read().interface_name == PULSE_DECORATORS_INTERFACE && sink->Read().field == "id",
              "register_item_decorator rejects invalid id with diagnostic");

        idesc.id = V("ok1");
        idesc.applies_to = 0x10u;
        Check(table.register_item_decorator(table.context, &idesc, &h) == PULSE_ERROR_ARGUMENT &&
                  sink->Read().field == "applies_to",
              "register_item_decorator rejects undocumented applies_to bits");

        idesc.applies_to = 0;
        idesc.title = V("bad\ntitle");
        Check(table.register_item_decorator(table.context, &idesc, &h) == PULSE_ERROR_ARGUMENT &&
                  sink->Read().field == "title",
              "register_item_decorator rejects control characters in title");

        idesc.title = V("Deco 1");
        idesc.extensions = V("*.txt");
        Check(table.register_item_decorator(table.context, &idesc, &h) == PULSE_ERROR_ARGUMENT &&
                  sink->Read().field == "extensions",
              "register_item_decorator rejects malformed extension filter");

        idesc.extensions = {};
        idesc.query = nullptr;
        Check(table.register_item_decorator(table.context, &idesc, &h) == PULSE_ERROR_ARGUMENT &&
                  sink->Read().field == "query",
              "register_item_decorator requires non-null query callback");

        // Cross-thread call must fail with PULSE_ERROR_STATE.
        idesc.query = noop_item;
        PulseStatus wrong_thread_status = PULSE_OK;
        std::thread([&] {
            PulseDecoratorHandle th = 0;
            wrong_thread_status = table.register_item_decorator(table.context, &idesc, &th);
        }).join();
        Check(wrong_thread_status == PULSE_ERROR_STATE && sink->Read().field == "thread",
              "Cross-thread adapter calls are refused with thread diagnostic");

        // Package quota: <= 2 item decorators + <= 2 details providers, unique id across kinds.
        PulseDecoratorHandle d1 = 0, d2 = 0, d3 = 0;
        Check(table.register_item_decorator(table.context, &idesc, &d1) == PULSE_OK && d1 != 0,
              "First item decorator registers");
        Check(table.register_item_decorator(table.context, &idesc, &d2) == PULSE_ERROR_STATE,
              "Duplicate id within same package is refused");
        idesc.id = V("ok2");
        Check(table.register_item_decorator(table.context, &idesc, &d2) == PULSE_OK && d2 != 0,
              "Second item decorator registers");
        idesc.id = V("ok3");
        Check(table.register_item_decorator(table.context, &idesc, &d3) == PULSE_ERROR_STATE,
              "Third item decorator in same package is refused (limit 2)");

        PulseDetailsProviderDesc pdesc{};
        pdesc.size = sizeof(pdesc);
        pdesc.id = V("ok1"); // collides with item decorator id
        pdesc.title = V("Details");
        pdesc.query = noop_details;
        PulseDecoratorHandle p1 = 0, p2 = 0, p3 = 0;
        Check(table.register_details_provider(table.context, &pdesc, &p1) == PULSE_ERROR_STATE,
              "Details provider id colliding with item decorator id in same package is refused");
        pdesc.id = V("det1");
        Check(table.register_details_provider(table.context, &pdesc, &p1) == PULSE_OK && p1 != 0,
              "First details provider registers");
        pdesc.id = V("det2");
        Check(table.register_details_provider(table.context, &pdesc, &p2) == PULSE_OK && p2 != 0,
              "Second details provider registers");
        pdesc.id = V("det3");
        Check(table.register_details_provider(table.context, &pdesc, &p3) == PULSE_ERROR_STATE,
              "Third details provider in same package is refused (limit 2)");

        // Independent package gets its own 2 + 2 quota.
        DecoratorsAdapter adapter2("pkg.beta", [] { return true; }, nullptr, nullptr, &registry);
        PulseDecoratorsV1 table2{};
        Check(adapter2.Query(PULSE_DECORATORS_VERSION_1, &table2, sizeof(table2)) == PULSE_OK,
              "Second package attaches independently");
        idesc.id = V("ok1");
        PulseDecoratorHandle b1 = 0;
        Check(table2.register_item_decorator(table2.context, &idesc, &b1) == PULSE_OK,
              "Second package can reuse id and has independent quota");
        Check(table.invalidate(table.context, b1, V("")) == PULSE_ERROR_ARGUMENT &&
                  table.unregister(table.context, b1) == PULSE_ERROR_ARGUMENT,
              "Package cannot invalidate or unregister another package's handle");
    }

    // 3. Async batching (<=64), payload validation, row_alpha clamping, icon resolution,
    //    caching by (path, size, mtime), UNC exclusion, and invalidate(path / all).
    {
        Registry registry;
        std::atomic<int> wakes{0};
        DecoratorsAdapter adapter("pkg.render", [] { return true; }, nullptr,
                                  [&] { wakes.fetch_add(1, std::memory_order_relaxed); }, &registry);
        PulseDecoratorsV1 table{};
        (void)adapter.Query(PULSE_DECORATORS_VERSION_1, &table, sizeof(table));

        struct QueryCtx {
            std::atomic<int> call_count{0};
            std::atomic<uint32_t> max_batch{0};
            std::atomic<bool> validation_ok{true};
        } qctx;

        PulseItemDecoratorDesc desc{};
        desc.size = sizeof(desc);
        desc.id = V("rich");
        desc.title = V("Rich Decorator");
        desc.user = &qctx;
        desc.query = [](void* user, const PulseItemDecorationBatch* batch) noexcept -> PulseStatus {
            auto* ctx = static_cast<QueryCtx*>(user);
            ctx->call_count.fetch_add(1, std::memory_order_relaxed);
            uint32_t prev = ctx->max_batch.load();
            while (batch->count > prev && !ctx->max_batch.compare_exchange_weak(prev, batch->count)) {}

            for (uint32_t i = 0; i < batch->count; ++i) {
                const std::string_view p(batch->items[i].path.data, batch->items[i].path.length);

                // Negative validation checks on index 0 of first batch.
                if (p.ends_with("alpha.txt")) {
                    PulseItemDecoration bad{};
                    bad.size = sizeof(bad);
                    bad.flags = PULSE_DECORATOR_ROW_TINT;
                    bad.row_alpha = -0.5f;
                    if (batch->set_decoration(batch->context, i, &bad) != PULSE_ERROR_ARGUMENT)
                        ctx->validation_ok.store(false);

                    bad.row_alpha = std::numeric_limits<float>::quiet_NaN();
                    if (batch->set_decoration(batch->context, i, &bad) != PULSE_ERROR_ARGUMENT)
                        ctx->validation_ok.store(false);

                    bad.row_alpha = 0.08f;
                    bad.row_tone = PULSE_DECORATOR_TONE_ACCENT;
                    bad.row_rgb = 0x112233u; // rgb must be 0 when tone != RGB
                    if (batch->set_decoration(batch->context, i, &bad) != PULSE_ERROR_ARGUMENT)
                        ctx->validation_ok.store(false);

                    bad.row_tone = PULSE_DECORATOR_TONE_RGB;
                    bad.row_rgb = 0xFF112233u; // upper byte must be 0
                    if (batch->set_decoration(batch->context, i, &bad) != PULSE_ERROR_ARGUMENT)
                        ctx->validation_ok.store(false);
                }

                PulseDecoratorPill pills[2]{};
                pills[0] = PulseDecoratorPill{sizeof(PulseDecoratorPill), PULSE_DECORATOR_TONE_ACCENT, 0, 0, V("Synced")};
                pills[1] = PulseDecoratorPill{sizeof(PulseDecoratorPill), PULSE_DECORATOR_TONE_RGB, 0x22AA88u, 0, V("v2")};

                PulseDecoratorBadge badges[3]{};
                badges[0] = PulseDecoratorBadge{sizeof(PulseDecoratorBadge), PULSE_DECORATOR_TONE_SUCCESS,
                                                PULSE_DECORATOR_CORNER_TOP_RIGHT, 0, V("check")};
                badges[1] = PulseDecoratorBadge{sizeof(PulseDecoratorBadge), PULSE_DECORATOR_TONE_WARNING,
                                                PULSE_DECORATOR_CORNER_BOTTOM_LEFT, 0, V("icon:lock")};
                badges[2] = PulseDecoratorBadge{sizeof(PulseDecoratorBadge), PULSE_DECORATOR_TONE_DANGER,
                                                PULSE_DECORATOR_CORNER_TOP_LEFT, 0, V("unknown-icon-xyz")};

                PulseItemDecoration deco{};
                deco.size = sizeof(deco);
                deco.flags = PULSE_DECORATOR_ROW_TINT | PULSE_DECORATOR_ROW_LEFT_BAR | PULSE_DECORATOR_NAME_COLOR;
                deco.row_tone = PULSE_DECORATOR_TONE_RGB;
                deco.row_rgb = 0x3B82F6u;
                // Exercise low clamp (0.01 -> 0.04), high clamp (0.9 -> 0.14), and default (0.0 -> 0.08).
                if (p.ends_with("alpha.txt")) deco.row_alpha = 0.01f;
                else if (p.ends_with("beta.txt")) deco.row_alpha = 0.90f;
                else deco.row_alpha = 0.0f;
                deco.name_tone = PULSE_DECORATOR_TONE_SUCCESS;
                deco.pill_count = 2;
                deco.pills = pills;
                deco.badge_count = 3;
                deco.badges = badges;

                if (batch->set_decoration(batch->context, i, &deco) != PULSE_OK) {
                    ctx->validation_ok.store(false);
                    return PULSE_ERROR_STATE;
                }
                // Double set on same index must fail.
                if (batch->set_decoration(batch->context, i, &deco) != PULSE_ERROR_ARGUMENT) {
                    ctx->validation_ok.store(false);
                }
            }
            return PULSE_OK;
        };

        PulseDecoratorHandle handle = 0;
        Check(table.register_item_decorator(table.context, &desc, &handle) == PULSE_OK,
              "Rich item decorator registers");

        ItemDecorationValue out;
        // UNC & virtual paths must never be queued.
        Check(registry.LookupItem(handle, MakeItem(L"\\\\server\\share\\alpha.txt"), out) == Lookup::NotApplicable &&
                  registry.LookupItem(handle, MakeItem(L"pulse:search:alpha"), out) == Lookup::NotApplicable &&
                  registry.Pending(handle) == 0,
              "UNC and virtual paths return NotApplicable and never queue worker calls");

        const uint64_t rev0 = registry.Revision();
        const Item a = MakeItem(L"C:\\work\\alpha.txt", 100, 133000000000000000ull);
        const Item b = MakeItem(L"C:\\work\\beta.txt", 200, 133000000000000000ull);
        const Item vfs = MakeItem(L"pulse:vfs:pkg.render/drive1/gamma.txt", 300, 133000000000000000ull);
        Check(registry.LookupItem(handle, a, out) == Lookup::Pending &&
                  registry.LookupItem(handle, b, out) == Lookup::Pending &&
                  registry.LookupItem(handle, vfs, out) == Lookup::Pending,
              "Initial local and VFS lookups return Pending non-blockingly");
        Check(registry.WaitUntilIdle(handle, 3000), "Item decorator worker drains initial batch");
        Check(registry.Revision() > rev0 && wakes.load() > 0 && qctx.validation_ok.load(),
              "Revision advances, wake fires, and invalid set_decoration calls are rejected");

        Check(registry.LookupItem(handle, a, out) == Lookup::Ready &&
                  out.has_row_tint && out.has_row_left_bar && out.has_name_color &&
                  out.row_tone == PULSE_DECORATOR_TONE_RGB && out.row_rgb == 0x3B82F6u &&
                  Near(out.row_alpha, 0.04f) &&
                  out.pills.size() == 2 && out.pills[0].text == L"Synced" && out.pills[1].rgb == 0x22AA88u &&
                  out.badges.size() == 2 && out.badges[0].icon == PULSE_ICON_CHECK &&
                  out.badges[1].icon == PULSE_ICON_LOCK,
              "Low row_alpha clamps to 0.04, pills/rgb preserved, built-in icons resolve and unknown icon is skipped");

        Check(registry.LookupItem(handle, b, out) == Lookup::Ready && Near(out.row_alpha, 0.14f),
              "High row_alpha (0.90) clamps to 0.14");
        Check(registry.LookupItem(handle, vfs, out) == Lookup::Ready && Near(out.row_alpha, 0.08f),
              "Zero row_alpha defaults to 0.08 and VFS path caches properly");

        const int calls_before_hit = qctx.call_count.load();
        Check(registry.LookupItem(handle, a, out) == Lookup::Ready && qctx.call_count.load() == calls_before_hit,
              "Cache hit on same (path, size, mtime) does not invoke plugin");

        Item a_modified = a;
        a_modified.size = 101;
        Check(registry.LookupItem(handle, a_modified, out) == Lookup::Pending,
              "Changed size invalidates cached entry and re-queues");
        registry.WaitUntilIdle(handle, 3000);
        Check(registry.LookupItem(handle, a_modified, out) == Lookup::Ready,
              "Updated (path, size, mtime) caches cleanly");

        Check(table.invalidate(table.context, handle, V("c:\\WORK\\BETA.TXT")) == PULSE_OK &&
                  registry.LookupItem(handle, b, out) == Lookup::Pending &&
                  registry.LookupItem(handle, vfs, out) == Lookup::Ready,
              "invalidate(local path) drops only that path case-insensitively");
        registry.WaitUntilIdle(handle, 3000);

        Check(table.invalidate(table.context, handle, V("")) == PULSE_OK &&
                  registry.LookupItem(handle, a_modified, out) == Lookup::Pending &&
                  registry.LookupItem(handle, vfs, out) == Lookup::Pending,
              "invalidate(empty) drops entire provider cache");
        registry.WaitUntilIdle(handle, 3000);

        // Batch chunking <= 64 on 100 files.
        qctx.max_batch.store(0);
        std::vector<Item> bulk;
        bulk.reserve(100);
        for (int i = 0; i < 100; ++i) {
            bulk.push_back(MakeItem(L"C:\\bulk\\f" + std::to_wstring(i) + L".bin", static_cast<uint64_t>(i)));
            (void)registry.LookupItem(handle, bulk.back(), out);
        }
        Check(registry.WaitUntilIdle(handle, 4000), "Bulk 100 items drain cleanly");
        bool all_ready = true;
        for (const auto& it : bulk) {
            all_ready = all_ready && registry.TryGetCachedItem(handle, it, out);
        }
        Check(all_ready && qctx.max_batch.load() >= 1 && qctx.max_batch.load() <= kMaxBatch,
              "Bulk items split into batches <= 64 and all become cached");

        // VFS single-path invalidate is case-sensitive; custom registered icon resolves.
        PulseIconLayer layer{};
        layer.size = sizeof(layer);
        layer.draw_flags = PULSE_ICON_DRAW_STROKE;
        layer.path_data = V("M 2 2 L 14 14");
        PulseIconDescriptor icon_desc{};
        icon_desc.size = sizeof(icon_desc);
        icon_desc.name = V("custom-mark");
        icon_desc.layers = &layer;
        icon_desc.layer_count = 1;
        PulseIconId custom_icon_id = 0;
        const PulseStatus icon_st =
            pulse::extensions::icons::GlobalRegistry().RegisterDynamic("pkg.render", &icon_desc, &custom_icon_id);
        Check(icon_st == PULSE_OK && custom_icon_id >= PULSE_ICON_CUSTOM_MIN,
              "Custom dynamic icon registers for badge resolution");

        PulseItemDecoratorDesc custom_desc{};
        custom_desc.size = sizeof(custom_desc);
        custom_desc.id = V("custom-ico");
        custom_desc.title = V("Custom Icon");
        custom_desc.query = [](void*, const PulseItemDecorationBatch* batch) noexcept -> PulseStatus {
            for (uint32_t i = 0; i < batch->count; ++i) {
                PulseDecoratorBadge b{sizeof(PulseDecoratorBadge), PULSE_DECORATOR_TONE_ACCENT,
                                      PULSE_DECORATOR_CORNER_TOP_LEFT, 0, V("custom-mark")};
                PulseItemDecoration d{};
                d.size = sizeof(d);
                d.badge_count = 1;
                d.badges = &b;
                (void)batch->set_decoration(batch->context, i, &d);
            }
            return PULSE_OK;
        };
        PulseDecoratorHandle custom_handle = 0;
        Check(table.register_item_decorator(table.context, &custom_desc, &custom_handle) == PULSE_OK,
              "Second item decorator in pkg.render registers");
        const Item vfs_item = MakeItem(L"pulse:vfs:pkg.render/drive1/CaseItem.txt", 42);
        (void)registry.LookupItem(custom_handle, vfs_item, out);
        registry.WaitUntilIdle(custom_handle, 3000);
        Check(registry.LookupItem(custom_handle, vfs_item, out) == Lookup::Ready &&
                  out.badges.size() == 1 && out.badges[0].icon == custom_icon_id,
              "Item decorator resolves package-local custom icon from icon_registry");
        Check(table.invalidate(table.context, custom_handle, V("pulse:vfs:pkg.render/drive1/caseitem.txt")) == PULSE_OK &&
                  registry.LookupItem(custom_handle, vfs_item, out) == Lookup::Ready &&
                  table.invalidate(table.context, custom_handle, V("pulse:vfs:pkg.render/drive1/CaseItem.txt")) == PULSE_OK &&
                  registry.LookupItem(custom_handle, vfs_item, out) == Lookup::Pending,
              "VFS invalidate matches exact path casing");
        registry.WaitUntilIdle(custom_handle, 3000);
        (void)pulse::extensions::icons::GlobalRegistry().UnregisterDynamic("pkg.render", custom_icon_id);
    }

    // 3b. Queue cap (kMaxQueued=512) and stale in-flight batch drop on invalidate.
    {
        Registry registry;
        DecoratorsAdapter adapter("pkg.queue", [] { return true; }, nullptr, nullptr, &registry);
        PulseDecoratorsV1 table{};
        (void)adapter.Query(PULSE_DECORATORS_VERSION_1, &table, sizeof(table));

        struct GateCtx {
            std::atomic<bool> entered{false};
            std::atomic<bool> release{false};
            std::atomic<bool> saw_cancel{false};
        } gate;

        PulseItemDecoratorDesc desc{};
        desc.size = sizeof(desc);
        desc.id = V("gated");
        desc.title = V("Gated");
        desc.user = &gate;
        desc.query = [](void* user, const PulseItemDecorationBatch* batch) noexcept -> PulseStatus {
            auto* g = static_cast<GateCtx*>(user);
            g->entered.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!g->release.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
                if (batch->is_cancelled(batch->context) != 0u) g->saw_cancel.store(true, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (batch->is_cancelled(batch->context) != 0u) g->saw_cancel.store(true, std::memory_order_release);
            for (uint32_t i = 0; i < batch->count; ++i) {
                PulseItemDecoration d{};
                d.size = sizeof(d);
                d.flags = PULSE_DECORATOR_ROW_TINT;
                d.row_tone = PULSE_DECORATOR_TONE_ACCENT;
                (void)batch->set_decoration(batch->context, i, &d);
            }
            return PULSE_OK;
        };

        PulseDecoratorHandle h = 0;
        (void)table.register_item_decorator(table.context, &desc, &h);
        ItemDecorationValue out;
        const Item first = MakeItem(L"C:\\q\\first.txt");
        (void)registry.LookupItem(h, first, out);
        const auto wait_enter = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < wait_enter) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        // Queue 600 more items while worker is blocked on `first`.
        for (int i = 0; i < 600; ++i) {
            (void)registry.LookupItem(h, MakeItem(L"C:\\q\\item" + std::to_wstring(i) + L".txt"), out);
        }
        const size_t pending = registry.Pending(h);
        Check(pending <= kMaxQueued + 1 && pending >= kMaxQueued,
              "Queue caps waiting backlog at kMaxQueued (512) without unbounded growth");

        // Invalidate mid-flight so stale result of `first` is dropped when batch returns.
        Check(table.invalidate(table.context, h, V("")) == PULSE_OK, "Invalidate succeeds while batch is running");
        gate.release.store(true, std::memory_order_release);
        Check(registry.WaitUntilIdle(h, 4000), "Drains after gate release");
        Check(gate.saw_cancel.load() && !registry.TryGetCachedItem(h, first, out),
              "In-flight batch observes is_cancelled after invalidate and does not cache stale value");
    }

    // 4. Multi-badge 4-corner avoidance, Details 16px convergence, name color precedence,
    //    and Details dual-pill width budgeting.
    {
        // Name color precedence: HighContrast > GitMark > ExtensionDecorator > TagTint > DefaultText.
        Check(ResolveNameColorSource(true, true, true, true) == NameColorSource::HighContrast &&
                  ResolveNameColorSource(false, true, true, true) == NameColorSource::GitMark &&
                  ResolveNameColorSource(false, false, true, true) == NameColorSource::ExtensionDecorator &&
                  ResolveNameColorSource(false, false, false, true) == NameColorSource::TagTint &&
                  ResolveNameColorSource(false, false, false, false) == NameColorSource::DefaultText,
              "ResolveNameColorSource enforces HighContrast > GitMark > Decorator > TagTint > DefaultText");

        // Cross-plugin merge: 2 item decorators + legacy pulse.columns badges.
        ItemDecorationValue d1;
        d1.has_row_tint = true;
        d1.row_tone = PULSE_DECORATOR_TONE_ACCENT;
        d1.row_alpha = 0.02f; // should clamp to 0.04
        d1.pills.push_back(PillValue{L"P1", PULSE_DECORATOR_TONE_ACCENT, 0});
        d1.pills.push_back(PillValue{L"P2", PULSE_DECORATOR_TONE_SUCCESS, 0});
        d1.badges.push_back(BadgeValue{PULSE_ICON_CHECK, true, PULSE_DECORATOR_TONE_SUCCESS, PULSE_DECORATOR_CORNER_BOTTOM_LEFT});
        d1.badges.push_back(BadgeValue{PULSE_ICON_LOCK, true, PULSE_DECORATOR_TONE_WARNING, PULSE_DECORATOR_CORNER_BOTTOM_RIGHT});

        ItemDecorationValue d2;
        d2.has_row_tint = true;
        d2.row_tone = PULSE_DECORATOR_TONE_DANGER; // ignored because d1 already won row tint
        d2.has_name_color = true;
        d2.name_tone = PULSE_DECORATOR_TONE_WARNING; // wins because d1 didn't set name color
        d2.pills.push_back(PillValue{L"P3-dropped", PULSE_DECORATOR_TONE_DANGER, 0});
        d2.badges.push_back(BadgeValue{PULSE_ICON_STAR, true, PULSE_DECORATOR_TONE_ACCENT, PULSE_DECORATOR_CORNER_TOP_LEFT});

        std::vector<ExtensionBadgeView> legacy_col_badges = {
            ExtensionBadgeView{PULSE_ICON_SHIELD, kDecoratorToneDanger, DecoratorCorner::Auto},
        };

        const ExtensionItemDecorationView merged = MergeItemDecorations({d1, d2}, legacy_col_badges);
        Check(merged.has_row_tint && merged.row_tone == PULSE_DECORATOR_TONE_ACCENT && Near(merged.row_alpha, 0.04f) &&
                  merged.has_name_color && merged.name_tone == PULSE_DECORATOR_TONE_WARNING &&
                  merged.pill_count == 2 && merged.pills[0].text == L"P1" && merged.pills[1].text == L"P2" &&
                  merged.badge_count == 3 &&
                  merged.badges[0].icon == PULSE_ICON_CHECK &&
                  merged.badges[1].icon == PULSE_ICON_LOCK &&
                  merged.badges[2].icon == PULSE_ICON_STAR,
              "MergeItemDecorations merges row/name precedence, caps pills at 2, and merges badges up to 3");

        // Legacy column badges fill remaining slots up to 3 when decorator yields fewer.
        ItemDecorationValue d_one;
        d_one.badges.push_back(BadgeValue{PULSE_ICON_CHECK, true, PULSE_DECORATOR_TONE_SUCCESS, PULSE_DECORATOR_CORNER_AUTO});
        const ExtensionItemDecorationView merged_with_legacy = MergeItemDecorations({d_one}, legacy_col_badges);
        Check(merged_with_legacy.badge_count == 2 &&
                  merged_with_legacy.badges[0].icon == PULSE_ICON_CHECK &&
                  merged_with_legacy.badges[1].icon == PULSE_ICON_SHIELD,
              "MergeItemDecorations combines pulse.decorators badges with legacy pulse.columns badges");

        // 4-corner avoidance + Details 16 DIP convergence (<=2) vs Grid 48 DIP (<=3).
        IconCornerOccupancy occ;
        occ.bottom_left = true;  // e.is_link
        occ.bottom_right = true; // IsProtectedSystemEntry
        occ.top_left = true;     // cloudTopLeft / mtimeMarked
        occ.top_right = false;

        const auto placed_details = PlaceExtensionBadges(merged.badges.data(), merged.badge_count, 16.0f, occ);
        Check(placed_details.size() == 2 &&
                  placed_details[0].corner == DecoratorCorner::TopRight && placed_details[0].stack_index == 0 &&
                  placed_details[1].corner == DecoratorCorner::TopRight && placed_details[1].stack_index == 1 &&
                  placed_details[0].stack_count == 2 && placed_details[1].stack_count == 2,
              "Details 16px converges to <=2 badges and redirects BL/BR/TL hints away from occupied built-in corners to TopRight");

        const auto placed_grid = PlaceExtensionBadges(merged.badges.data(), merged.badge_count, 48.0f, occ);
        Check(placed_grid.size() == 3 &&
                  placed_grid[0].corner == DecoratorCorner::TopRight && placed_grid[0].stack_index == 0 &&
                  placed_grid[1].corner == DecoratorCorner::TopRight && placed_grid[1].stack_index == 1 &&
                  placed_grid[2].corner == DecoratorCorner::TopRight && placed_grid[2].stack_index == 2 &&
                  placed_grid[2].stack_count == 3,
              "Grid 48px keeps 3 badges and stacks them with indices 0, 1, 2 in the free TopRight corner");

        // When TopRight is occupied (cloudTopLeft + mtimeMarked), Auto badges avoid TopRight.
        IconCornerOccupancy occ_tr;
        occ_tr.top_left = true;
        occ_tr.top_right = true;
        const ExtensionBadgeView auto_badge{PULSE_ICON_CHECK, kDecoratorToneSuccess, DecoratorCorner::Auto};
        const auto placed_avoid_tr = PlaceExtensionBadges(&auto_badge, 1, 48.0f, occ_tr);
        Check(placed_avoid_tr.size() == 1 && placed_avoid_tr[0].corner == DecoratorCorner::BottomRight,
              "Auto badge avoids TopRight when TopRight and TopLeft are occupied by built-ins");

        // Horizontal 0.72 * d micro-overlap center math.
        const BadgeCenterPoint c0 = ComputeExtensionBadgeCenter(10.0f, 20.0f, 58.0f, 68.0f, 16.0f, placed_grid[0]);
        const BadgeCenterPoint c1 = ComputeExtensionBadgeCenter(10.0f, 20.0f, 58.0f, 68.0f, 16.0f, placed_grid[1]);
        Check(Near(c0.cx, 54.0f) && Near(c0.cy, 24.0f) &&
                  Near(c1.cx, 54.0f - 0.72f * 16.0f) && Near(c1.cy, 24.0f),
              "ComputeExtensionBadgeCenter matches TopRight anchor and steps inward by 0.72 * d");

        // Inline pill width measurement & progressive clipping (System > Ext1 > Ext2).
        const float two_wide[2] = {120.0f, 120.0f}; // each clamps to 96, combined capped at 180 (96 + 4 + 80)
        Check(Near(MeasureInlinePillsWidthDip(false, 50.0f, two_wide, 2), 50.0f),
              "Non-Details views exclude extension pills from measurement");
        Check(Near(MeasureInlinePillsWidthDip(true, 0.0f, two_wide, 2), 180.0f),
              "Two wide extension pills clamp to <=96 each and <=180 total");

        const float two_pills[2] = {70.0f, 80.0f};
        const auto full_budget = BudgetInlinePills(true, 230.0f, 60.0f, two_pills, 2);
        Check(full_budget.system_visible && Near(full_budget.system_width_dip, 60.0f) &&
                  full_budget.visible_extension_pills == 2 &&
                  Near(full_budget.extension_pills[0].width_dip, 70.0f) &&
                  Near(full_budget.extension_pills[1].width_dip, 80.0f) &&
                  Near(full_budget.total_width_dip, 60.0f + 4.0f + 70.0f + 4.0f + 80.0f),
              "BudgetInlinePills shows System + Ext1 + Ext2 when space permits");

        const auto mid_budget = BudgetInlinePills(true, 150.0f, 60.0f, two_pills, 2);
        Check(mid_budget.system_visible && mid_budget.visible_extension_pills == 1 &&
                  mid_budget.extension_pills[0].visible && !mid_budget.extension_pills[1].visible &&
                  Near(mid_budget.total_width_dip, 60.0f + 4.0f + 70.0f),
              "BudgetInlinePills drops Ext2 first when remaining room < 24 DIP");

        const auto tight_budget = BudgetInlinePills(true, 75.0f, 60.0f, two_pills, 2);
        Check(tight_budget.system_visible && tight_budget.visible_extension_pills == 0 &&
                  Near(tight_budget.total_width_dip, 60.0f),
              "BudgetInlinePills preserves System pill when extension pills do not fit");

        const auto non_details_budget = BudgetInlinePills(false, 300.0f, 60.0f, two_pills, 2);
        Check(non_details_budget.system_visible && non_details_budget.visible_extension_pills == 0,
              "BudgetInlinePills suppresses extension pills outside Details view");

        const float tiny_pill[1] = {18.0f};
        const auto tiny_budget = BudgetInlinePills(true, 20.0f, 0.0f, tiny_pill, 1);
        Check(tiny_budget.visible_extension_pills == 1 && Near(tiny_budget.extension_pills[0].width_dip, 18.0f),
              "Short pill (<24 DIP) that fits without clipping is kept visible");
    }

    // 5. Details metadata cards: async cache, validation, <=4 cap, stable collapse keys,
    //    and snapshot decoration bridge.
    {
        Registry registry;
        DecoratorsAdapter pkg1("pkg.one", [] { return true; }, nullptr, nullptr, &registry);
        DecoratorsAdapter pkg2("pkg.two", [] { return true; }, nullptr, nullptr, &registry);
        DecoratorsAdapter pkg3("pkg.three", [] { return true; }, nullptr, nullptr, &registry);
        PulseDecoratorsV1 t1{}, t2{}, t3{};
        (void)pkg1.Query(PULSE_DECORATORS_VERSION_1, &t1, sizeof(t1));
        (void)pkg2.Query(PULSE_DECORATORS_VERSION_1, &t2, sizeof(t2));
        (void)pkg3.Query(PULSE_DECORATORS_VERSION_1, &t3, sizeof(t3));

        struct DetCtx {
            const char* title;
            std::atomic<int> calls{0};
            std::atomic<bool> validation_ok{true};
        };
        DetCtx c1{"Hashes"}, c2{"EXIF"}, c3{"Signature"}, c4{"License"}, c5{"Overflow"};

        const auto det_query = [](void* user, const PulseDetailsRequest* req) noexcept -> PulseStatus {
            auto* ctx = static_cast<DetCtx*>(user);
            ctx->calls.fetch_add(1, std::memory_order_relaxed);
            const std::string_view p(req->item->path.data, req->item->path.length);
            if (p.ends_with("empty.bin")) return PULSE_OK; // intentionally no section

            if (std::string_view(ctx->title) == "Hashes") {
                PulseDetailsSection bad{};
                bad.size = sizeof(bad);
                bad.row_count = 0; // must be 1..12
                bad.title = V("Hashes");
                if (req->set_section(req->context, &bad) != PULSE_ERROR_ARGUMENT) ctx->validation_ok.store(false);
            }

            PulseDetailsRow rows[2]{};
            rows[0] = PulseDetailsRow{sizeof(PulseDetailsRow), PULSE_DECORATOR_TONE_DEFAULT, 1u, 0u,
                                      V("SHA-256"), V("e3b0c44298fc1c14")};
            rows[1] = PulseDetailsRow{sizeof(PulseDetailsRow), PULSE_DECORATOR_TONE_SUCCESS, 0u, 0u,
                                      V("Status"), V("Verified")};
            PulseDetailsSection sec{};
            sec.size = sizeof(sec);
            sec.row_count = 2;
            sec.title = V(ctx->title);
            sec.rows = rows;
            if (req->set_section(req->context, &sec) != PULSE_OK) return PULSE_ERROR_STATE;
            if (req->set_section(req->context, &sec) != PULSE_ERROR_ARGUMENT) ctx->validation_ok.store(false);
            return PULSE_OK;
        };

        auto reg_det = [&](PulseDecoratorsV1& tbl, const char* id, DetCtx& ctx) {
            PulseDetailsProviderDesc d{};
            d.size = sizeof(d);
            d.id = V(id);
            d.title = V(ctx.title);
            d.query = det_query;
            d.user = &ctx;
            PulseDecoratorHandle h = 0;
            const PulseStatus st = tbl.register_details_provider(tbl.context, &d, &h);
            return st == PULSE_OK ? h : 0ull;
        };

        const uint64_t h1 = reg_det(t1, "hashes", c1);
        const uint64_t h2 = reg_det(t1, "exif", c2);
        const uint64_t h3 = reg_det(t2, "sig", c3);
        const uint64_t h4 = reg_det(t2, "lic", c4);
        const uint64_t h5 = reg_det(t3, "extra", c5);
        Check(h1 && h2 && h3 && h4 && h5, "5 details providers register across 3 packages");

        std::unordered_set<std::wstring> collapsed = {L"pkg.one/exif"};
        const std::wstring target = L"C:\\docs\\report.pdf";
        // First query queues all 5 providers without blocking.
        auto initial = QueryDetailsPanelSections(target, false, 4096, 133000000000000000ull, collapsed, &registry);
        Check(initial.empty(), "First details panel lookup is non-blocking (queues background workers)");
        for (const uint64_t h : {h1, h2, h3, h4, h5}) registry.WaitUntilIdle(h, 3000);

        auto sections = QueryDetailsPanelSections(target, false, 4096, 133000000000000000ull, collapsed, &registry);
        Check(sections.size() == 4 && c1.validation_ok.load() &&
                  sections[0].section_id == 100 && sections[0].key == L"pkg.one/hashes" && !sections[0].collapsed &&
                  sections[0].rows.size() == 2 && sections[0].rows[0].monospace && sections[0].rows[1].tone == PULSE_DECORATOR_TONE_SUCCESS &&
                  sections[1].section_id == 101 && sections[1].key == L"pkg.one/exif" && sections[1].collapsed &&
                  sections[2].section_id == 102 && sections[2].key == L"pkg.two/sig" &&
                  sections[3].section_id == 103 && sections[3].key == L"pkg.two/lic",
              "QueryDetailsPanelSections caps at 4 cards, assigns ids 100..103, preserves monospace/tone and collapse state");

        Check(ToggleDetailsExtensionCollapsed(collapsed, sections, 100) && collapsed.contains(L"pkg.one/hashes") &&
                  ToggleDetailsExtensionCollapsed(collapsed, sections, 101) && !collapsed.contains(L"pkg.one/exif") &&
                  !ToggleDetailsExtensionCollapsed(collapsed, sections, 5),
              "ToggleDetailsExtensionCollapsed toggles by stable <pkg>/<id> key and ignores built-in section ids < 100");

        // Unset details result caches as absent without re-querying.
        const std::wstring empty_file = L"C:\\docs\\empty.bin";
        (void)QueryDetailsPanelSections(empty_file, false, 0, 133000000000000000ull, collapsed, &registry);
        registry.WaitUntilIdle(h1, 3000);
        const int before_absent = c1.calls.load();
        auto empty_secs = QueryDetailsPanelSections(empty_file, false, 0, 133000000000000000ull, collapsed, &registry);
        Check(empty_secs.empty() && c1.calls.load() == before_absent,
              "Unset details query caches as absent and avoids repeat worker calls");

        // UNC details path is ignored.
        auto unc_secs = QueryDetailsPanelSections(L"\\\\nas\\share\\report.pdf", false, 4096, 133000000000000000ull, collapsed, &registry);
        Check(unc_secs.empty(), "QueryDetailsPanelSections ignores UNC paths");

        // Snapshot decoration bridge with legacy column badges on local & VFS folders.
        auto snap = std::make_shared<std::vector<pulse::fs::DirEntry>>();
        pulse::fs::DirEntry e{};
        e.name = L"photo.png";
        e.size = 512;
        snap->push_back(e);

        auto legacy_fn = [](const Item& it, std::vector<ExtensionBadgeView>& out) {
            if (it.path.ends_with(L"photo.png")) {
                out.push_back(ExtensionBadgeView{PULSE_ICON_STAR, kDecoratorToneAccent, DecoratorCorner::Auto});
            }
        };
        auto lookup_local = BuildSnapshotDecorationLookup(L"C:\\pics", snap, legacy_fn, &registry);
        auto lookup_vfs = BuildSnapshotDecorationLookup(L"pulse:vfs:pkg.one/mnt", snap, legacy_fn, &registry);
        auto lookup_unc = BuildSnapshotDecorationLookup(L"\\\\nas\\pics", snap, legacy_fn, &registry);
        ExtensionItemDecorationView view;
        Check(static_cast<bool>(lookup_local) && lookup_local(0, view) && view.badge_count == 1 &&
                  view.badges[0].icon == PULSE_ICON_STAR &&
                  static_cast<bool>(lookup_vfs) && lookup_vfs(0, view) && view.badge_count == 1 &&
                  !static_cast<bool>(lookup_unc),
              "BuildSnapshotDecorationLookup works for local and VFS snapshots and refuses UNC folders");
    }

    // 6. Safe unload: unregister(wait=true) blocks until in-flight callback sees is_cancelled
    //    and exits; Close() tracks CallbackActive() cleanly for session drain.
    {
        Registry registry;
        DecoratorsAdapter adapter("pkg.unload", [] { return true; }, nullptr, nullptr, &registry);
        PulseDecoratorsV1 table{};
        (void)adapter.Query(PULSE_DECORATORS_VERSION_1, &table, sizeof(table));

        struct BlockingCtx {
            std::atomic<bool> entered{false};
            std::atomic<bool> saw_cancelled{false};
            std::atomic<bool> exited{false};
        };
        auto* ctx = new BlockingCtx();

        PulseItemDecoratorDesc desc{};
        desc.size = sizeof(desc);
        desc.id = V("slow");
        desc.title = V("Slow");
        desc.user = ctx;
        desc.query = [](void* user, const PulseItemDecorationBatch* batch) noexcept -> PulseStatus {
            auto* c = static_cast<BlockingCtx*>(user);
            c->entered.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < deadline) {
                if (batch->is_cancelled(batch->context) != 0u) {
                    c->saw_cancelled.store(true, std::memory_order_release);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            c->exited.store(true, std::memory_order_release);
            return PULSE_OK;
        };

        PulseDecoratorHandle handle = 0;
        (void)table.register_item_decorator(table.context, &desc, &handle);
        ItemDecorationValue tmp;
        (void)registry.LookupItem(handle, MakeItem(L"C:\\slow\\a.txt"), tmp);

        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!ctx->entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < wait_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        Check(ctx->entered.load() && adapter.CallbackActive(),
              "In-flight worker callback reports CallbackActive() == true");

        const PulseStatus unreg_st = table.unregister(table.context, handle);
        const bool safe_after_unreg =
            unreg_st == PULSE_OK && ctx->saw_cancelled.load() && ctx->exited.load() && !adapter.CallbackActive();
        // Safe to free plugin user data immediately on return from unregister.
        delete ctx;
        Check(safe_after_unreg,
              "unregister blocks until in-flight callback observes is_cancelled and exits cleanly");

        // Also verify Close() + CallbackActive() for details provider drain.
        auto* dctx = new BlockingCtx();
        PulseDetailsProviderDesc ddesc{};
        ddesc.size = sizeof(ddesc);
        ddesc.id = V("slow-det");
        ddesc.title = V("Slow Details");
        ddesc.user = dctx;
        ddesc.query = [](void* user, const PulseDetailsRequest* req) noexcept -> PulseStatus {
            auto* c = static_cast<BlockingCtx*>(user);
            c->entered.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < deadline) {
                if (req->is_cancelled(req->context) != 0u) {
                    c->saw_cancelled.store(true, std::memory_order_release);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            c->exited.store(true, std::memory_order_release);
            return PULSE_OK;
        };
        PulseDecoratorHandle dhandle = 0;
        (void)table.register_details_provider(table.context, &ddesc, &dhandle);
        DetailsSectionValue dtmp;
        (void)registry.LookupDetails(dhandle, MakeItem(L"C:\\slow\\b.txt"), dtmp);
        const auto d_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!dctx->entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < d_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        adapter.Close();
        const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (adapter.CallbackActive() && std::chrono::steady_clock::now() < drain_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const bool drained = dctx->saw_cancelled.load() && dctx->exited.load() && !adapter.CallbackActive();
        delete dctx;
        Check(drained, "Close cancels in-flight details worker and CallbackActive() drains to false");
    }

    std::printf("\nSummary: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
