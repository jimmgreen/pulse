#pragma once

#include "host/render/dock_icon_jobs.h"

namespace pulse::desktop::render {

struct DockCacheTestAccess {
    static void ReportIcons(const DockBarIconCache& cache, const std::vector<DockBarItem>& items) {
        for (size_t i = 0; i < items.size(); ++i) {
            const auto found = cache.cache_.find(items[i].key);
            if (found == cache.cache_.end()) {
                std::printf("[ICON] item=%zu no entry\n", i);
            } else if (!found->second.bitmap) {
                std::printf("[ICON] item=%zu pending=%llu retry=%llu now=%llu\n", i,
                            found->second.pending, found->second.retry_after, GetTickCount64());
            }
        }
    }

    static bool HasIcons(const DockBarIconCache& cache, const std::vector<DockBarItem>& items) {
        for (const auto& item : items) {
            const auto it = cache.cache_.find(item.key);
            if (it == cache.cache_.end() || !it->second.bitmap) return false;
        }
        return !items.empty();
    }

    static bool Run(HWND owner, HWND sample, HWND other, ID2D1DeviceContext* dc, unsigned& requests) {
        DockBarIconCache cache;
        cache.SetOwner(owner);
        DockBarItem item;
        item.key = L"bench:test-window";
        item.windows = {sample};
        const auto read = [&] { return cache.GetOrLoad(dc, item, false); };
        bool dropped = false;
        const auto settled = [&](bool drop_first = false) {
            const auto end = GetTickCount64() + (drop_first ? 6500 : 4000);
            while (GetTickCount64() < end) {
                MSG msg{};
                while (PeekMessageW(&msg, owner, kDockIconsReady, kDockIconsReady, PM_REMOVE)) {
                    // Recreate the mailbox after PostMessage fails without exhausting
                    // the private thread's queue. Keep the real decode and upload.
                    if (drop_first && !dropped) {
                        std::lock_guard lock(cache.jobs_->mutex_);
                        if (cache.jobs_->done_.size() != 1 || !cache.jobs_->todo_.empty()) return false;
                        cache.jobs_->notified_ = false;
                        dropped = true;
                    } else {
                        cache.ConsumeReady();
                    }
                }
                const auto found = cache.cache_.find(item.key);
                if (found != cache.cache_.end() && !found->second.pending) return true;
                MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_SENDMESSAGE | QS_POSTMESSAGE, MWMO_INPUTAVAILABLE);
            }
            return false;
        };
        const auto check = [](bool ok, const char* what) {
            std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
            return ok;
        };
        const auto start = requests;
        for (int i = 0; i < 500; ++i) (void)read();
        if (!check(requests == start && cache.cache_.size() == 1 && cache.cache_.begin()->second.pending,
                   "500 paint lookups queue one miss and never send WM_GETICON on the painting thread")) return false;
        if (!check(settled() && requests == start + 2 && !read(),
                   "missing window icon checks exactly the large and small sizes")) return false;
        for (int i = 0; i < 500; ++i) (void)read();
        if (!check(!cache.cache_.begin()->second.pending && requests == start + 2,
                   "a missing icon is not re-queried during its retry window")) return false;

        const HICON application = LoadIconW(nullptr, IDI_APPLICATION);
        if (!application) return false;
        SendMessageW(sample, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(application));
        cache.cache_.begin()->second.retry_after = GetTickCount64();
        if (!check(!read() && settled() && read(), "late icon decodes, uploads and replaces its fallback")) return false;
        const auto warm = requests;
        for (int i = 0; i < 500; ++i) (void)read();
        if (!check(requests == warm, "positive cache hits perform no window calls")) return false;

        cache.Clear();
        if (!check(!read() && settled(true) && dropped && read() && requests == warm + 1,
                   "a lost final notification retries without another paint or icon request")) return false;

        // Don't dispatch WM_GETICON on the test window until both bounded
        // requests have expired. The worker must recover when its owner wakes up.
        const auto hold_until_complete = [&] {
            const auto end = GetTickCount64() + 4000;
            while (GetTickCount64() < end) {
                {
                    std::lock_guard lock(cache.jobs_->mutex_);
                    if (!cache.jobs_->done_.empty()) return true;
                }
                Sleep(4);
            }
            return false;
        };
        cache.Clear();
        if (!check(!read() && cache.jobs_ && hold_until_complete() && settled() && read(),
                   "a timed-out window icon recovers once the owner dispatches again")) return false;

        cache.Clear();
        (void)read();
        if (!cache.jobs_ || !hold_until_complete()) return false;
        cache.ConsumeReady();
        if (!hold_until_complete()) return false;
        cache.ConsumeReady();
        if (!check(!cache.cache_.begin()->second.pending && !read() &&
                   !cache.cache_.begin()->second.pending,
                   "a repeatedly unresponsive icon stops at one retry")) return false;

        cache.Clear();
        (void)read();
        item.windows = {other};
        (void)read();
        if (!check(settled() && !read(), "replacement window rejects the earlier successful icon")) return false;
        item.windows = {sample};
        (void)read();
        if (!check(settled() && read(), "a different source bypasses a negative cache entry immediately")) return false;

        cache.Clear();
        (void)read();
        cache.Clear();
        item.windows = {other};
        (void)read();
        if (!check(settled() && !read() && cache.cache_.size() == 1,
                   "reset during a read cannot publish an old bitmap into the new device cache")) return false;
        for (int i = 0; i < 400; ++i) {
            item.key = L"bench:churn:" + std::to_wstring(i);
            if (cache.cache_.size() < 192) {
                cache.cache_[item.key].touched = ++cache.serial_;
            } else {
                (void)read();
                break;
            }
        }
        return check(cache.cache_.size() == 192 && cache.cache_.contains(item.key) &&
                     !cache.cache_.contains(L"bench:test-window"), "cache evicts an older entry at capacity");
    }
};

} // namespace pulse::desktop::render
