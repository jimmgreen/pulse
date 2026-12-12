// Window-specific WM_GETICON replies can take hundreds of milliseconds. Paint starts with the
// class icon; a transient pool callback refines only the cards in the current preview.
#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <mutex>
#include <vector>

namespace pulse::desktop::overlays {

class DockPreviewIcons {
public:
    struct Source { HWND window; bool needs_large; RECT damage; };
    DockPreviewIcons() = default;
    DockPreviewIcons(const DockPreviewIcons&) = delete;
    DockPreviewIcons& operator=(const DockPreviewIcons&) = delete;
    ~DockPreviewIcons() {
        Clear();
        if (work_) {
            WaitForThreadpoolWorkCallbacks(work_, TRUE);
            CloseThreadpoolWork(work_);
        }
    }

    void Clear() {
        std::lock_guard lock(mutex_);
        ++generation_;
        surface_ = nullptr;
        cards_.clear();
        next_ = 0;
    }

    void Load(HWND surface, const std::vector<Source>& sources) {
        if (!work_) work_ = CreateThreadpoolWork(Run, this, nullptr);
        if (!work_) return;
        std::lock_guard lock(mutex_);
        surface_ = surface;
        cards_.reserve(sources.size());
        for (const Source& source : sources) {
            DWORD pid = 0;
            const DWORD tid = GetWindowThreadProcessId(source.window, &pid);
            cards_.push_back(Card{source, tid, pid, {}, {}});
        }
        if (!active_ && !cards_.empty()) {
            active_ = true;
            SubmitThreadpoolWork(work_);
        }
    }

    HICON ForPaint(size_t i, HWND source, bool large_icon) {
        {
            std::lock_guard lock(mutex_);
            if (i < cards_.size() && cards_[i].source.window == source) {
                const auto h = large_icon ? cards_[i].large_icon.get() : cards_[i].small_icon.get();
                if (h) return h; // owned until the UI thread closes or switches the preview
            }
        }
        HICON h = reinterpret_cast<HICON>(GetClassLongPtrW(source, large_icon ? GCLP_HICON : GCLP_HICONSM));
        if (!h) h = reinterpret_cast<HICON>(GetClassLongPtrW(source, large_icon ? GCLP_HICONSM : GCLP_HICON));
        return h ? h : LoadIconW(nullptr, IDI_APPLICATION);
    }

private:
    struct ReleaseIcon { void operator()(HICON h) const noexcept { DestroyIcon(h); } };
    using Icon = std::unique_ptr<std::remove_pointer_t<HICON>, ReleaseIcon>;
    struct Card {
        Source source;
        DWORD tid, pid;
        Icon small_icon, large_icon;
    };
    static Icon ReadIcon(HWND source, WPARAM which) {
        DWORD_PTR result = 0;
        if (SendMessageTimeoutW(source, WM_GETICON, which, 0,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT, 60, &result) && result)
            return Icon(CopyIcon(reinterpret_cast<HICON>(result)));
        return {};
    }
    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
        static_cast<DockPreviewIcons*>(context)->Drain();
    }
    void Drain() {
        for (;;) {
            size_t index;
            uint64_t generation;
            Source source{};
            DWORD tid, pid;
            {
                std::lock_guard lock(mutex_);
                if (next_ == cards_.size()) { active_ = false; return; }
                index = next_++;
                generation = generation_;
                const Card& card = cards_[index];
                source = card.source;
                tid = card.tid;
                pid = card.pid;
            }
            DWORD current_pid = 0;
            if (!tid || GetWindowThreadProcessId(source.window, &current_pid) != tid || current_pid != pid) continue;
            Icon small_icon = ReadIcon(source.window, ICON_SMALL2);
            if (!small_icon) small_icon = ReadIcon(source.window, ICON_SMALL);
            Icon large_icon = source.needs_large ? ReadIcon(source.window, ICON_BIG) : Icon{};
            std::lock_guard lock(mutex_);
            if (generation != generation_ || (!small_icon && !large_icon) ||
                GetWindowThreadProcessId(source.window, &current_pid) != tid || current_pid != pid) continue;
            Card& card = cards_[index];
            card.small_icon = std::move(small_icon);
            card.large_icon = std::move(large_icon);
            InvalidateRect(surface_, &source.damage, FALSE);
        }
    }

    PTP_WORK work_ = nullptr;
    std::mutex mutex_;
    std::vector<Card> cards_;
    HWND surface_ = nullptr;
    uint64_t generation_ = 0;
    size_t next_ = 0;
    bool active_ = false;
};

} // namespace pulse::desktop::overlays
