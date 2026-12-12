#pragma once
#include <cstdint>
#include <string>
namespace pulse::preview {
bool MakePresentationDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                              bool& truncated);
// Rasterize one indexed PPTX page, independent of the search text budget.
// The directory currently exposes up to 16,384 slides.
// Low 16 bits: slide index. Zero upper bits request the base tier.
bool MakePresentationSlideCanvas(const std::wstring& path, uint32_t token,
                                 std::wstring& image_path_out);
}
