#pragma once
#include <cstdint>
#include <string>
namespace pulse::preview {
bool MakePresentationDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                              bool& truncated);
// On-demand visual rasterization of any single PPTX slide (0-based), cached by
// content hash in PreviewImageCache. Eliminates upfront multi-slide rendering stalls
// and supports presentations of arbitrary slide count.
// Low 16 bits: slide index. Zero upper bits request the base tier.
bool MakePresentationSlideCanvas(const std::wstring& path, uint32_t token,
                                 std::wstring& image_path_out);
}
