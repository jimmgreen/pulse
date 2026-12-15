#pragma once
#include <cstdint>

namespace pulse {
inline constexpr uint32_t kPdfTextIndexToken = 0x80000000u;
inline constexpr uint32_t kPdfTextContinueToken = 0xa0000000u;
// Window-driven prefix requests yield between groups of pages so the same
// preview worker can service navigation. Keep the original index token for
// clients that expect a complete prefix in one response.
inline constexpr uint32_t kPdfTextBatchToken = 0xb0000000u;
inline constexpr uint32_t kPdfTextBatchPages = 16;
inline constexpr uint32_t kPdfTextPrefixPages = 200;
inline constexpr uint32_t kPdfTextPrefixChars = 1536 * 1024;
inline constexpr uint32_t kPdfTextContinuePages = 32;
inline constexpr uint32_t kPdfFindMaxMatches = 5000;
inline constexpr uint32_t kPdfGeometryToken = 0x90000000u;
inline constexpr uint32_t kPdfGeometryPageMask = 0x000fffffu;
inline constexpr uint32_t kPdfGeometryMaxChars = 12000;
inline constexpr int kPdfGeometryUnits = 10000;
} // namespace pulse
