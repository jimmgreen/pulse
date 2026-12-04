#pragma once
#include "ui_compositor.h"
#include <commctrl.h>
#include <memory>
#include <cmath>
#include <unordered_map>

namespace pulse::ui::dialog_glass {
enum class Policy { Default, Optical, Solid };
struct Session {
    float radius_px = -1;
    virtual ~Session() = default;
    virtual bool CompleteFrame() const { return true; }
    virtual bool Draw(Compositor&, const D2D1_RECT_F&, float, bool, bool&) = 0;
};
struct Host {
    void* context;
    Policy (*policy)(void*);
    std::unique_ptr<Session> (*open)(void*, HWND);
    bool (*realtime)(void*) = nullptr;
};
struct Popup {
    HWND owner;
    std::unique_ptr<Session> session;
    bool sampled = false;
};
inline thread_local void (*capture_for_test)(Compositor&) = nullptr;
inline thread_local std::unordered_map<HWND, Host> hosts;
inline thread_local std::unordered_map<HWND, Popup> popups;
inline HWND Owner(HWND popup, HWND anchor = nullptr) {
    for (HWND w = anchor ? anchor : GetWindow(popup, GW_OWNER); w; w = GetWindow(w, GW_OWNER))
        if (hosts.contains(w)) return w;
    return nullptr;
}
inline Policy Mode(HWND popup, HWND anchor = nullptr) {
    const auto host = hosts.find(Owner(popup, anchor));
    return host == hosts.end() ? Policy::Default : host->second.policy(host->second.context);
}
inline bool Realtime(HWND popup, HWND anchor = nullptr) {
    const auto host = hosts.find(Owner(popup, anchor));
    return host != hosts.end() && host->second.policy(host->second.context) == Policy::Optical &&
        host->second.realtime && host->second.realtime(host->second.context);
}
inline LRESULT CALLBACK Lifetime(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_DESTROY || msg == WM_NCDESTROY || (msg == WM_SHOWWINDOW && !wp) ||
        (msg == WM_WINDOWPOSCHANGED && (reinterpret_cast<WINDOWPOS*>(lp)->flags & SWP_HIDEWINDOW))) {
        RemoveWindowSubclass(hwnd, Lifetime, id);
        popups.erase(hwnd);
    }
    if (msg == WM_WINDOWPOSCHANGED) {
        const auto* pos = reinterpret_cast<const WINDOWPOS*>(lp);
        if (!(pos->flags & SWP_NOMOVE) && !(pos->flags & SWP_HIDEWINDOW)) InvalidateRect(hwnd,nullptr,FALSE);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}
inline bool HasOpticalPixels(HWND hwnd) {
    const auto found = popups.find(hwnd);
    return found != popups.end() && found->second.sampled && IsWindowVisible(hwnd);
}
inline bool HasCompleteFrame(HWND hwnd) {
    const auto found = popups.find(hwnd);
    return found != popups.end() && found->second.sampled && found->second.session->CompleteFrame();
}
inline void RemoveOwner(HWND owner) {
    std::erase_if(popups, [owner](const auto& entry) { return entry.second.owner == owner; });
    hosts.erase(owner);
}
inline void Reset(HWND window) {
    popups.erase(window);
}
inline void Presented(HWND owner) {
    for (const auto& [window, popup] : popups)
        if (popup.owner == owner && IsWindowVisible(window)) InvalidateRect(window, nullptr, FALSE);
}
inline bool Draw(Compositor& compositor, const D2D1_RECT_F& area, float scale, bool dark, bool& light, HWND anchor = nullptr,
                 HWND actual_surface = nullptr, float radius = -1) {
    const HWND popup = actual_surface ? actual_surface : compositor.Hwnd();
    const HWND owner = Owner(popup, anchor);
    const auto mode = Mode(popup, anchor);
    auto session = popups.find(popup);
    if (session != popups.end() && (session->second.owner != owner || mode != Policy::Optical)) {
        popups.erase(session);
        session = popups.end();
    }
    if (!owner || mode != Policy::Optical || !IsWindowVisible(popup)) return false;
    // A static lens can only sample a complete patch of its owner. Release the
    // owner frame subscription when the patch straddles the edge. Realtime may
    // instead attach HostBackdrop to the actual popup in this case.
    if (!Realtime(popup, anchor)) {
        RECT host{}, box{static_cast<LONG>(std::floor(area.left)), static_cast<LONG>(std::floor(area.top)),
                         static_cast<LONG>(std::ceil(area.right)), static_cast<LONG>(std::ceil(area.bottom))};
        GetClientRect(owner, &host);
        MapWindowPoints(popup, owner, reinterpret_cast<POINT*>(&box), 2);
        if (box.left < host.left || box.top < host.top || box.right > host.right || box.bottom > host.bottom) {
            Reset(popup);
            return false;
        }
    }
    if (session == popups.end() && !SetWindowSubclass(popup, Lifetime, 0x676c, 0)) return false;
    if (session == popups.end()) {
        auto& host = hosts.at(owner);
        auto value = host.open(host.context, popup);
        if (!value) return false;
        session = popups.emplace(popup, Popup{owner,std::move(value)}).first;
    }
    session->second.session->radius_px = radius;
    session->second.sampled = session->second.session->Draw(compositor, area, scale, dark, light);
    return session->second.sampled;
}
}
