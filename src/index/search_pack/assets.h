#pragma once
#include <windows.h>
#include <filesystem>
#include <string_view>

namespace pulse::index::enhanced {
inline const std::filesystem::path& Directory() {
    static const auto directory = [] {
        std::wstring exe(32768, L'\0');
        const DWORD size = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (!size || size >= exe.size()) return std::filesystem::path{};
        exe.resize(size);
        return std::filesystem::path(exe).parent_path();
    }();
    return directory;
}
inline bool HasAsset(const wchar_t* file) {
    if (Directory().empty()) return false;
    const auto attributes = GetFileAttributesW((Directory() / file).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}
inline bool HasOcr() {
    static const bool ready = HasAsset(L"det.onnx") && HasAsset(L"rec.onnx") &&
        HasAsset(L"dictionary.txt") && HasAsset(L"onnxruntime.dll");
    return ready;
}
inline bool ImageExtension(std::wstring_view ext) {
    for (auto name : {L".png", L".jpg", L".jpeg", L".bmp", L".tif", L".tiff"})
        if (CompareStringOrdinal(ext.data(), static_cast<int>(ext.size()), name, -1, TRUE) == CSTR_EQUAL)
            return HasOcr();
    return false;
}
} // namespace pulse::index::enhanced
