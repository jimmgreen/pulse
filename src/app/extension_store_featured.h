// extension_store_featured.h - 发现's 精选 banner: the catalog items it cycles
// through, the slide on screen, and its moves (a timer, ‹ ›, the dots).
#pragma once

namespace pulse {
struct AppState;
namespace ui { struct ExtensionStoreView; }

inline constexpr unsigned long long kStoreFeaturedDwellMs = 6000;  // a slide stays this long
inline constexpr unsigned long long kStoreFeaturedMoveMs = 360;    // the slide-and-fade between two

// Fills view.featured (from view.items) and where the banner is; keeps the slide
// across catalog refreshes by its id.
void FillStoreFeatured(AppState& s, ui::ExtensionStoreView& view);
// UI tick: the next slide once a slide has been up kStoreFeaturedDwellMs, unless
// held (pointer on the banner or on its slide's card, a choice menu open, window in
// the background, animations off, the page not on screen). True while a move is
// under way (frames wanted).
bool TickStoreFeatured(AppState& s);
// ‹ (-1) › (+1), and a dot: one slide.
void StepStoreFeatured(AppState& s, int delta);
void ShowStoreFeatured(AppState& s, int slide);
// A move is under way: the frame pump keeps painting.
bool StoreFeaturedMoving(const AppState& s);

}  // namespace pulse
