// folder_card_pictures.h - The files a folder card can show as its cover (its
// first picture, or one chosen with 封面图片 / 设为文件夹封面): pictures the
// preview host decodes itself (0) and videos it takes from the shell's
// thumbnail cache (1). Shared by the host and the context menu, so a menu only
// offers what the card can draw.
#pragma once
#include <cwctype>
#include <string>
#include <string_view>

namespace pulse {

// 0 picture, 1 video, 2 anything else; `name` is a file name or path.
inline int FolderCardPictureRank(std::wstring_view name) {
    const size_t dot = name.find_last_of(L'.');
    const size_t slash = name.find_last_of(L"\\/");
    if (dot == std::wstring_view::npos || (slash != std::wstring_view::npos && dot < slash)) return 2;
    std::wstring ext(name.substr(dot));
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    ext += L';';
    static constexpr std::wstring_view kPictures = L".jpg;.jpeg;.png;.bmp;.gif;.webp;.tif;.tiff;.heic;.heif;.avif;.ico;";
    static constexpr std::wstring_view kVideos = L".mp4;.mkv;.avi;.mov;.wmv;.webm;.m4v;.mpeg;.mpg;";
    const auto listed = [&](std::wstring_view list) {
        for (size_t at = list.find(ext); at != std::wstring_view::npos; at = list.find(ext, at + 1))
            if (at == 0 || list[at - 1] == L';') return true;
        return false;
    };
    return listed(kPictures) ? 0 : listed(kVideos) ? 1 : 2;
}

}  // namespace pulse
