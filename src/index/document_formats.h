#pragma once
#include <initializer_list>
#include <string_view>

namespace pulse::index::document {
enum class Format { Other, OpenXml, Filter, Wps, Package, Design };

inline Format FormatFor(std::wstring_view extension) noexcept {
    // Reader admission and the isolated document host must agree.
    if (extension.size() < 3 || extension.size() > 5 || extension.front() != L'.') return Format::Other;
    wchar_t key[5]{};
    for (size_t i = 0; i < extension.size(); ++i) {
        const auto ch = extension[i];
        key[i] = ch >= L'A' && ch <= L'Z' ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
    }
    const std::wstring_view lower(key, extension.size());
    for (auto ext : {L".docx", L".xlsx", L".pptx", L".docm", L".xlsm", L".pptm",
                     L".dotx", L".xltx", L".potx", L".ppsx", L".dotm", L".xltm", L".potm", L".ppsm"})
        if (lower == ext) return Format::OpenXml;
    for (auto ext : {L".doc", L".xls", L".ppt", L".rtf"}) if (lower == ext) return Format::Filter;
    for (auto ext : {L".wps", L".et", L".dps"}) if (lower == ext) return Format::Wps;
    for (auto ext : {L".odt", L".ods", L".odp", L".epub", L".ofd", L".zip", L".rar", L".7z"})
        if (lower == ext) return Format::Package;
    for (auto ext : {L".dxf", L".dwg", L".psd", L".psb"}) if (lower == ext) return Format::Design;
    return Format::Other;
}
} // namespace pulse::index::document
