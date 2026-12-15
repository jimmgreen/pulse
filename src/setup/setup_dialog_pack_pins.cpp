#include "setup_dialog_pack_pins.h"

#include "../app/pack_catalog.h"
#include "../common/dialog_bridge_paths.h"

#include <windows.h>
#include <cwchar>

#if defined(PULSE_DIALOG_PACK_NO_CATALOG)
#elif __has_include("dialog_pack_catalog.h")
#include "dialog_pack_catalog.h"
#define PULSE_SETUP_HAS_DIALOG_PACK_CATALOG 1
#endif

namespace pulse::setup {

std::wstring CompiledDialogPackPins() {
#ifdef PULSE_SETUP_HAS_DIALOG_PACK_CATALOG
    const app::PackRelease& release = app::kDialogPackRelease;
    if (!release.files || !release.file_count) return {};
    static constexpr const wchar_t* kRequired[] = {
        dialog_bridge_paths::kStubDllName64,
        dialog_bridge_paths::kCoreDllName64,
        dialog_bridge_paths::kBrokerExeName,
        dialog_bridge_paths::kOverlayExeName,
    };
    for (const wchar_t* required : kRequired) {
        bool found = false;
        for (size_t i = 0; i < release.file_count && !found; ++i) {
            const wchar_t* name = release.files[i].name;
            found = name && CompareStringOrdinal(name, -1, required, -1, TRUE) == CSTR_EQUAL;
        }
        if (!found) return {};
    }
    std::wstring pins;
    for (size_t i = 0; i < release.file_count; ++i) {
        const app::PackFile& file = release.files[i];
        if (!file.name || !*file.name || !file.sha256 || std::wcslen(file.sha256) != 64) return {};
        if (!pins.empty()) pins += L',';
        pins += file.name;
        pins += L'=';
        pins += file.sha256;
    }
    return pins;
#else
    return {};
#endif
}

} // namespace pulse::setup
