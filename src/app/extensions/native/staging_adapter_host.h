#pragma once
#include "../../../common/picker_layout_settings.h"
#include "staging_adapter.h"
#include "../runtime.h"
namespace pulse::extensions::native {
StagingBackend MakeStagingBackend(HWND owner, CallerBinding caller);
void SetStagingConfirmObserver(std::function<void(HWND)> observer);
void SetStagingPickerObserver(std::function<void(HWND)> observer);
void SetStagingPickerLayoutStoreForTest(std::function<picker_layout::Store(const std::wstring&)> factory);
}
