#pragma once
// hosted_surfaces.h - child pages shown through their top-level window's own composition.
//
// DWM shows a child window's composition opaque over its parent: a plugin's settings page docked
// on a translucent window (liquid glass, live or static) could only cover the glass with an
// opaque wash. A hosted child instead hands its swap chain to the window that hosts it (the main
// window), which shows it as a visual of its own tree, over its frame and its backdrop, at the
// child window's place while that window is shown and inside it. The child window stays, empty,
// for input and accessibility; moving, parking and hiding it moves the visual with the owner's
// next commit, so a page switch lands in one composition.
#include <windows.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

namespace pulse::ui::hosted {

struct Placement {
    HWND child = nullptr;
    IDXGISwapChain1* chain = nullptr;  // kept alive by the registry while registered
    RECT rect{};                       // the child's client area in the owner's client pixels
    RECT clip{};                       // what of it its ancestors leave showing (owner pixels)
    bool visible = false;              // shown, and inside the owner
};

namespace detail {
struct Entry {
    HWND child = nullptr;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> chain;
};
struct Registry {
    std::mutex lock;
    std::map<HWND, std::vector<Entry>> owners;
};
inline Registry& Get() {
    static Registry* registry = new Registry;  // never destroyed: compositors unregister during teardown
    return *registry;
}
}  // namespace detail

// The window whose tree hosts its children's pages (the main window).
inline void EnableOwner(HWND owner) {
    auto& r = detail::Get();
    std::lock_guard guard(r.lock);
    r.owners.try_emplace(owner);
}
inline void DisableOwner(HWND owner) {
    auto& r = detail::Get();
    std::lock_guard guard(r.lock);
    r.owners.erase(owner);
}
inline bool OwnerHosts(HWND owner) {
    if (!owner) return false;
    auto& r = detail::Get();
    std::lock_guard guard(r.lock);
    return r.owners.count(owner) != 0;
}
// The hosting window of a child window: its top-level ancestor, when that hosts.
inline HWND HostFor(HWND window) {
    const HWND root = window ? GetAncestor(window, GA_ROOT) : nullptr;
    return OwnerHosts(root) ? root : nullptr;
}

// A child's swap chain (replacing an earlier one of the same child); the owner repaints to show it.
inline void Register(HWND owner, HWND child, IDXGISwapChain1* chain) {
    {
        auto& r = detail::Get();
        std::lock_guard guard(r.lock);
        const auto found = r.owners.find(owner);
        if (found == r.owners.end()) return;
        auto& list = found->second;
        const auto it = std::find_if(list.begin(), list.end(), [&](const detail::Entry& e) { return e.child == child; });
        if (it != list.end()) it->chain = chain;
        else list.push_back({child, chain});
    }
    if (IsWindow(owner)) InvalidateRect(owner, nullptr, FALSE);
}
// The owner repaints so that its tree drops the visual (a stale one would keep the last frame).
inline void Unregister(HWND owner, HWND child) {
    {
        auto& r = detail::Get();
        std::lock_guard guard(r.lock);
        const auto found = r.owners.find(owner);
        if (found == r.owners.end()) return;
        std::erase_if(found->second, [&](const detail::Entry& e) { return e.child == child; });
    }
    if (IsWindow(owner)) InvalidateRect(owner, nullptr, FALSE);
}

// Where each hosted child is now, in registration order (later ones above: a panel's tree
// registers after its panel).
inline std::vector<Placement> Placements(HWND owner) {
    std::vector<Placement> out;
    auto& r = detail::Get();
    std::lock_guard guard(r.lock);
    const auto found = r.owners.find(owner);
    if (found == r.owners.end()) return out;
    RECT owner_client{};
    GetClientRect(owner, &owner_client);
    for (const auto& e : found->second) {
        if (!IsWindow(e.child) || !e.chain) continue;
        Placement p;
        p.child = e.child;
        p.chain = e.chain.Get();
        RECT client{};
        GetClientRect(e.child, &client);
        MapWindowPoints(e.child, owner, reinterpret_cast<POINT*>(&client), 2);
        p.rect = client;
        // Clipped by every window between it and the owner, and by the owner itself.
        RECT clip = client;
        for (HWND w = GetParent(e.child); w && w != owner; w = GetParent(w)) {
            RECT parent{};
            GetClientRect(w, &parent);
            MapWindowPoints(w, owner, reinterpret_cast<POINT*>(&parent), 2);
            IntersectRect(&clip, &clip, &parent);
        }
        IntersectRect(&clip, &clip, &owner_client);
        p.clip = clip;
        p.visible = IsWindowVisible(e.child) && !IsRectEmpty(&clip);
        out.push_back(p);
    }
    return out;
}

}  // namespace pulse::ui::hosted
