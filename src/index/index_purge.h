#pragma once

#include <string>

namespace pulse::index {

enum class IndexPurgeScope { Machine, User };

// Removes recognized index data from an existing local root. False means the
// root could not be validated or at least one eligible file could not be removed.
bool PurgeIndexArtifacts(const std::wstring& directory, IndexPurgeScope scope);

} // namespace pulse::index
