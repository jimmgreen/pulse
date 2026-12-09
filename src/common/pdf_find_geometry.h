#pragma once
#include <cstdint>

namespace pulse {
inline constexpr uint32_t kPdfTextIndexToken = 0x80000000u;
inline constexpr uint32_t kPdfTextContinueToken = 0xa0000000u;
inline constexpr uint32_t kPdfTextContinuePages = 32;
inline constexpr uint32_t kPdfFindMaxMatches = 5000;
inline constexpr uint32_t kPdfGeometryToken = 0x90000000u;
inline constexpr uint32_t kPdfGeometryPageMask = 0x000fffffu;
inline constexpr uint32_t kPdfGeometryMaxChars = 12000;
inline constexpr int kPdfGeometryUnits = 10000;
} // namespace pulse
