#pragma once

#include <string>

namespace pulse::ops {

// Bandizip's fast drag-and-drop source publishes an empty CF_HDROP and reads
// the destination from this named mapping after IDropTarget::Drop returns.
// The mapping must stay alive for the source to open it.
bool WriteBandizipDropTarget(std::wstring destination);

} // namespace pulse::ops
