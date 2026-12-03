// email_document.h — RFC 5322 / MIME (.eml) structured preview into PULSEMD\t1.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::preview {

bool IsEmailExtension(std::wstring_view extension);

bool MakeEmailDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                       bool& truncated);

} // namespace pulse::preview
