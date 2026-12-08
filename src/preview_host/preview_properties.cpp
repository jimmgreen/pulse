#include "preview_properties.h"
#include "preview_file_utils.h"
#include "video_codec.h"
#include "image_pack.h"
#include "raw_pack.h"
#include "raw_preview.h"
#include "media_pack.h"
#include "../common/preview_extensions.h"
#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wrl/client.h>
#include <algorithm>
#include <string>
#include <vector>

using namespace pulse;
using Microsoft::WRL::ComPtr;
using preview::PreviewPropertyValue;

namespace {

std::wstring FormatProperty(IPropertyStore* store, REFPROPERTYKEY key) {
    std::wstring display;
    if (!store) return display;
    PROPVARIANT value{};
    PropVariantInit(&value);
    if (SUCCEEDED(store->GetValue(key, &value)) && value.vt != VT_EMPTY && value.vt != VT_NULL) {
        PWSTR formatted = nullptr;
        if (SUCCEEDED(PSFormatForDisplayAlloc(key, value, PDFF_DEFAULT, &formatted)) &&
            formatted && *formatted)
            display = IsEqualPropertyKey(key, PKEY_Video_Compression)
                ? preview::VideoCodecDisplayName(formatted) : std::wstring(formatted);
        CoTaskMemFree(formatted);
    }
    PropVariantClear(&value);
    return display;
}

void AddProperty(IPropertyStore* store, REFPROPERTYKEY key, const wchar_t* label,
                 std::vector<PreviewPropertyValue>& out, size_t max_rows = 6) {
    if (!store || out.size() >= max_rows) return;
    std::wstring display = FormatProperty(store, key);
    if (!display.empty()) out.push_back({ label, std::move(display) });
}

bool ReadUintProperty(IPropertyStore* store, REFPROPERTYKEY key, uint32_t& value) {
    if (!store) return false;
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    bool ok = false;
    if (SUCCEEDED(store->GetValue(key, &pv))) {
        if (pv.vt == VT_UI4) { value = pv.uintVal; ok = true; }
        else if (pv.vt == VT_I4 && pv.lVal > 0) { value = static_cast<uint32_t>(pv.lVal); ok = true; }
    }
    PropVariantClear(&pv);
    return ok;
}

} // namespace

namespace pulse::preview {

static std::vector<PreviewPropertyValue> ReadShellProperties(const std::wstring& path, bool rich) {
    std::vector<PreviewPropertyValue> out;
    const std::wstring shell_path = ShellPath(path);
    ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreFromParsingName(shell_path.c_str(), nullptr, GPS_BESTEFFORT,
                                                 IID_PPV_ARGS(&store)))) return out;
    return ReadPropertiesFromStore(path, store.Get(), rich);
}

std::vector<PreviewPropertyValue> ReadPropertiesFromStore(const std::wstring& path, IPropertyStore* store,
                                                          bool rich) {
    std::vector<PreviewPropertyValue> out;
    const std::wstring extension = ExtensionOf(path);
    if (IsImageExtension(extension) || IsFamilyExtension(PreviewFamily::Raw, extension)) {
        AddProperty(store, PKEY_Image_Dimensions, L"尺寸", out);
        AddProperty(store, PKEY_Photo_DateTaken, L"拍摄时间", out);
        AddProperty(store, PKEY_Photo_CameraModel, L"相机", out);
        if (rich) {
            // Quick Look's info drawer: the exposure on one row.
            constexpr size_t kRich = 12;
            AddProperty(store, PKEY_Photo_LensModel, L"镜头", out, kRich);
            std::wstring exposure;
            for (const PROPERTYKEY* key : {&PKEY_Photo_FNumber, &PKEY_Photo_ExposureTime, &PKEY_Photo_ISOSpeed})
                if (std::wstring part = FormatProperty(store, *key); !part.empty())
                    exposure += (exposure.empty() ? L"" : L" \x00B7 ") + part;
            if (!exposure.empty()) out.push_back({ L"参数", exposure });
            AddProperty(store, PKEY_Photo_FocalLength, L"焦距", out, kRich);
            AddProperty(store, PKEY_Image_BitDepth, L"位深", out, kRich);
        }
    } else if (IsVideoExtension(extension)) {
        AddProperty(store, PKEY_Media_Duration, L"时长", out);
        uint32_t width = 0, height = 0;
        if (out.size() < 6 && ReadUintProperty(store, PKEY_Video_FrameWidth, width) &&
            ReadUintProperty(store, PKEY_Video_FrameHeight, height) &&
            width > 0 && height > 0) {
            wchar_t dims[64];
            swprintf_s(dims, L"%u x %u", width, height);
            out.push_back({ L"分辨率", dims });
        }
        AddProperty(store, PKEY_Video_FrameRate, L"帧率", out);
        AddProperty(store, PKEY_Video_Compression, L"编码格式", out);
    } else if (IsAudioExtension(extension)) {
        AddProperty(store, PKEY_Title, L"标题", out);
        AddProperty(store, PKEY_Music_Artist, L"艺术家", out);
        AddProperty(store, PKEY_Music_AlbumTitle, L"专辑", out);
        AddProperty(store, PKEY_Media_Duration, L"时长", out);
        AddProperty(store, PKEY_Audio_EncodingBitrate, L"比特率", out);
        AddProperty(store, PKEY_Audio_SampleRate, L"采样率", out);
        if (rich) {
            constexpr size_t kRich = 12;
            AddProperty(store, PKEY_Audio_ChannelCount, L"声道", out, kRich);
            AddProperty(store, PKEY_Music_Genre, L"流派", out, kRich);
            AddProperty(store, PKEY_Media_Year, L"年份", out, kRich);
        }
    } else if (IsOneOf(extension, {L".pdf", L".doc", L".docx", L".xls", L".xlsx", L".ppt", L".pptx", L".odt", L".ods", L".odp"})) {
        AddProperty(store, PKEY_Title, L"标题", out);
        AddProperty(store, PKEY_Author, L"作者", out);
        AddProperty(store, PKEY_Document_PageCount, L"页数", out);
    }
    return out;
}

std::vector<PreviewPropertyValue> ReadProperties(const std::wstring& path, bool rich) {
    const std::wstring extension = ExtensionOf(path);
    if (IsFamilyExtension(PreviewFamily::Raw, extension)) {
        const size_t limit = rich ? 12u : 6u;
        std::vector<PreviewPropertyValue> out;
        ReadRawProperties(path, rich, out, limit);
        if (std::none_of(out.begin(), out.end(),
                         [](const PreviewPropertyValue& row) { return row.label == L"尺寸"; })) {
            std::vector<PreviewPropertyValue> shell_rows = ReadShellProperties(path, rich);
            for (auto& row : shell_rows) {
                if (out.size() >= limit) break;
                if (std::none_of(out.begin(), out.end(),
                                 [&](const PreviewPropertyValue& existing) { return existing.label == row.label; })) {
                    out.push_back(std::move(row));
                }
            }
            if (out.size() < 6u && RawPackAvailable() &&
                std::none_of(out.begin(), out.end(),
                             [](const PreviewPropertyValue& row) { return row.label == L"尺寸"; })) {
                RawPackProperties(path, out, 6u);
            }
        }
        return out;
    }
    std::vector<PreviewPropertyValue> out = ReadShellProperties(path, rich);
    // FFmpeg preview pack: fill in what Windows could not read - containers
    // it has no property handler for (FLV, RMVB, APE...) or streams it has no
    // decoder for. Files the shell describes fully never start ffprobe.
    constexpr size_t kMaxRows = 6;
    const bool video = IsMediaPackVideoExtension(extension);
    if (out.size() < kMaxRows && (video || IsMediaPackAudioExtension(extension)) && MediaPackAvailable()) {
        auto has = [&](const wchar_t* label) {
            return std::any_of(out.begin(), out.end(), [&](const PreviewPropertyValue& row) { return row.label == label; });
        };
        if (!has(L"时长") || (video && !has(L"编码格式"))) MediaPackProperties(path, out, kMaxRows);
    }
    // Image preview pack: pictures Windows has no property handler for
    // (AVIF, JPEG XL, EXR...). Reads headers only.
    if (out.size() < kMaxRows && IsImagePackExtension(extension) && ImagePackAvailable() &&
        std::none_of(out.begin(), out.end(), [](const PreviewPropertyValue& row) { return row.label == L"尺寸"; }))
        ImagePackProperties(path, out, kMaxRows);
    return out;
}

uint32_t ReadMediaDurationMs(const std::wstring& path) {
    if (!IsOneOf(ExtensionOf(path), {L".mp4", L".mkv", L".mov", L".avi", L".webm", L".wmv",
                                     L".m4v", L".mpg", L".mpeg", L".ts", L".mts", L".m2ts",
                                     L".3gp", L".flv"}))
        return 0;
    ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreFromParsingName(ShellPath(path).c_str(), nullptr, GPS_BESTEFFORT,
                                                 IID_PPV_ARGS(&store))) || !store) return 0;
    PROPVARIANT value{};
    PropVariantInit(&value);
    uint32_t ms = 0;
    // 100 ns units; clamp to what fits the response (about 49 days).
    if (SUCCEEDED(store->GetValue(PKEY_Media_Duration, &value)) && value.vt == VT_UI8)
        ms = static_cast<uint32_t>((std::min)(value.uhVal.QuadPart / 10000ull, 0xFFFFFFFFull));
    PropVariantClear(&value);
    return ms;
}

} // namespace pulse::preview
