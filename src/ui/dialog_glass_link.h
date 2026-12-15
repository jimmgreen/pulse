#pragma once
#include "ui_compositor.h"
#include <commctrl.h>
#include <cmath>
#include <memory>
#include <unordered_map>

namespace pulse::ui::dialog_glass {
enum class Policy { Default, Optical, Solid };
struct SampledGrid {
    static constexpr size_t kSide = 16;
    uint32_t pixels[kSide * kSide]{};
    RECT sampled_rect{};
    RECT window_rect{};
    uint64_t generation = 0;
    float saturation = 1.78f;
    D2D1_COLOR_F glass_tint{};
    bool frosted = true;
    bool valid = false;
};

struct Session {
    float radius_px = -1;
    virtual ~Session() = default;
    virtual bool CompleteFrame() const { return true; }
    virtual bool CopySampledGrid(SampledGrid&) const { return false; }
    virtual bool Draw(Compositor&, const D2D1_RECT_F&, float, bool, bool&) = 0;
};
struct Host {
    void* context;
    Policy (*policy)(void*);
    std::unique_ptr<Session> (*open)(void*, HWND);
    bool (*realtime)(void*) = nullptr;
};
struct Popup { HWND owner; std::unique_ptr<Session> session; bool sampled = false; };

inline thread_local void (*capture_for_test)(Compositor&) = nullptr;
inline thread_local std::unordered_map<HWND, Host> hosts;
inline thread_local std::unordered_map<HWND, Popup> popups;

inline RECT FloorCeilRect(const D2D1_RECT_F& r, LONG ox = 0, LONG oy = 0) noexcept {
    return {ox + static_cast<LONG>(std::floor(r.left)), oy + static_cast<LONG>(std::floor(r.top)),
            ox + static_cast<LONG>(std::ceil(r.right)), oy + static_cast<LONG>(std::ceil(r.bottom))};
}
inline HWND Owner(HWND popup, HWND anchor = nullptr) {
    for (HWND w = anchor ? anchor : GetWindow(popup, GW_OWNER); w; w = GetWindow(w, GW_OWNER))
        if (hosts.contains(w)) return w;
    return nullptr;
}
inline Host* FindHost(HWND popup, HWND anchor = nullptr) {
    const auto it = hosts.find(Owner(popup, anchor));
    return it == hosts.end() ? nullptr : &it->second;
}
inline Policy Mode(HWND popup, HWND anchor = nullptr) {
    const auto* h = FindHost(popup, anchor);
    return h ? h->policy(h->context) : Policy::Default;
}
inline bool Realtime(HWND popup, HWND anchor = nullptr) {
    const auto* h = FindHost(popup, anchor);
    return h && h->policy(h->context) == Policy::Optical && h->realtime && h->realtime(h->context);
}
inline LRESULT CALLBACK Lifetime(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    const auto* pos = msg == WM_WINDOWPOSCHANGED ? reinterpret_cast<const WINDOWPOS*>(lp) : nullptr;
    if (msg == WM_DESTROY || msg == WM_NCDESTROY || (msg == WM_SHOWWINDOW && !wp) || (pos && (pos->flags & SWP_HIDEWINDOW))) {
        RemoveWindowSubclass(hwnd, Lifetime, id);
        popups.erase(hwnd);
    } else if (pos && !(pos->flags & SWP_NOMOVE)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}
inline const Popup* ActivePopup(HWND hwnd) {
    const auto it = popups.find(hwnd);
    return (it != popups.end() && it->second.sampled) ? &it->second : nullptr;
}
inline bool HasOpticalPixels(HWND hwnd) { return ActivePopup(hwnd) && IsWindowVisible(hwnd); }
inline bool HasCompleteFrame(HWND hwnd) { const auto* p = ActivePopup(hwnd); return p && p->session->CompleteFrame(); }
inline bool CopySampledGrid(HWND hwnd, SampledGrid& out) {
    const auto* p = ActivePopup(hwnd);
    return p && p->session && p->session->CopySampledGrid(out);
}
inline void RemoveOwner(HWND owner) {
    std::erase_if(popups, [owner](const auto& e) { return e.second.owner == owner; });
    hosts.erase(owner);
}
inline void Reset(HWND window) { popups.erase(window); }
inline void Presented(HWND owner) {
    for (const auto& [w, p] : popups) if (p.owner == owner && IsWindowVisible(w)) InvalidateRect(w, nullptr, FALSE);
}
inline bool Draw(Compositor& compositor, const D2D1_RECT_F& area, float scale, bool dark, bool& light,
                 HWND anchor = nullptr, HWND actual_surface = nullptr, float radius = -1,
                 bool prepare_hidden = false) {
    const HWND popup = actual_surface ? actual_surface : compositor.Hwnd();
    const HWND owner = Owner(popup, anchor);
    const auto it = owner ? hosts.find(owner) : hosts.end();
    const Policy mode = it == hosts.end() ? Policy::Default : it->second.policy(it->second.context);
    auto session = popups.find(popup);
    if (session != popups.end() && (session->second.owner != owner || mode != Policy::Optical)) {
        popups.erase(session);
        session = popups.end();
    }
    if (!owner || mode != Policy::Optical || (!prepare_hidden && !IsWindowVisible(popup))) return false;
    if (!it->second.realtime || !it->second.realtime(it->second.context)) {
        RECT client{}, box = FloorCeilRect(area);
        GetClientRect(owner, &client);
        MapWindowPoints(popup, owner, reinterpret_cast<POINT*>(&box), 2);
        if (box.left < client.left || box.top < client.top || box.right > client.right || box.bottom > client.bottom) {
            Reset(popup);
            return false;
        }
    }
    if (session == popups.end()) {
        if (!SetWindowSubclass(popup, Lifetime, 0x676c, 0)) return false;
        auto value = it->second.open(it->second.context, popup);
        if (!value) { RemoveWindowSubclass(popup, Lifetime, 0x676c); return false; }
        session = popups.emplace(popup, Popup{owner, std::move(value)}).first;
    }
    session->second.session->radius_px = radius;
    return session->second.sampled = session->second.session->Draw(compositor, area, scale, dark, light);
}
} // namespace pulse::ui::dialog_glass
