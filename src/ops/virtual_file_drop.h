#pragma once

#include "../common/virtual_drop_item.h"

#include <objidl.h>
#include <shlobj.h>
#include <functional>
#include <string>
#include <vector>

namespace pulse::ops {

// Synchronously extracts validated virtual file/directory items from `source`
// into physical directory `destination` (created if missing). Safe for both
// synchronous and asynchronous IDataObject sources; must run on the apartment
// owning `source` (typically inside IDropTarget::Drop or a marshaled worker).
//
// Top-level name collisions in `destination` use Pulse KeepBoth naming
// ("name (2).ext" / "folder (2)") without overwriting existing files or
// folders, remapping all descendants of a renamed top-level folder together.
// Directory items never call GetData(CFSTR_FILECONTENTS).
bool ExtractVirtualFileDropSync(IDataObject* source,
                                std::vector<VirtualDropItem> items,
                                const std::wstring& destination,
                                std::vector<std::wstring>* created_top_paths = nullptr,
                                std::wstring* error_out = nullptr);

// Called on the source's OLE apartment inside IDropTarget::Drop.
// - Asynchronous source (IDataObjectAsyncCapability with GetAsyncMode != FALSE):
//   calls StartOperation(nullptr), marshals `source` to a background STA worker
//   thread, extracts there, calls EndOperation, then invokes `on_complete`.
// - Synchronous source: extracts synchronously before returning so `source` is
//   never touched after DoDragDrop unwinds, then invokes `on_complete`.
bool QueueVirtualFileDrop(std::wstring destination,
                          IDataObject* source,
                          std::vector<VirtualDropItem> items,
                          std::function<void(bool ok, std::vector<std::wstring> top_level)> on_complete = {});

} // namespace pulse::ops
