// settings_page_ids.h - Settings page numbers named in both app/ and ui/
// that are not part of the sidebar order (kSettingsNavOrder).
#pragma once

namespace pulse::ui {

// Pages 13 and 14 belonged to the removed AI settings; the number stays so
// saved page indices and the sidebar order keep their meaning.
inline constexpr int kSettingsPageNativeExtensions = 15;
#ifdef PULSE_WITH_PHONE_LINK
inline constexpr int kSettingsPagePhoneLink = 16;
inline constexpr int kSettingsPageMax = kSettingsPagePhoneLink;
#else
inline constexpr int kSettingsPageMax = kSettingsPageNativeExtensions;
#endif

} // namespace pulse::ui
