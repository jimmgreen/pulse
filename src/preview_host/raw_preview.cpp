#include "raw_preview.h"
#include "pack_runner.h"
#include "../common/fast_bmp_thumb.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pulse::preview {
namespace {

std::wstring AsciiToWide(std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

bool StartsWithCaseInsensitive(std::string_view text, std::string_view prefix) noexcept {
    if (prefix.empty() || text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

std::wstring FormatExifDate(std::string_view raw) {
    std::string s(raw);
    if (s.size() >= 10 && s[4] == ':' && s[7] == ':') {
        s[4] = '/';
        s[7] = '/';
    }
    return AsciiToWide(s);
}

std::wstring FormatCameraModel(std::string_view make, std::string_view model) {
    if (make.empty()) return AsciiToWide(model);
    if (model.empty()) return AsciiToWide(make);
    if (StartsWithCaseInsensitive(model, make)) return AsciiToWide(model);
    return AsciiToWide(make) + L" " + AsciiToWide(model);
}

std::wstring FormatDoubleTrimmed(double v) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"%.1f", v);
    std::wstring s(buf);
    if (const size_t dot = s.find(L'.'); dot != std::wstring::npos) {
        while (s.size() > dot + 1 && s.back() == L'0') s.pop_back();
        if (s.back() == L'.') s.pop_back();
    }
    return s;
}

std::wstring FormatAperture(double f_number) {
    if (f_number <= 0.0 || !std::isfinite(f_number)) return {};
    return L"f/" + FormatDoubleTrimmed(f_number);
}

std::wstring FormatExposure(uint32_t num, uint32_t den) {
    if (!num || !den) return {};
    if (num >= den) {
        const double sec = double(num) / double(den);
        return FormatDoubleTrimmed(sec) + L" s";
    }
    const double recip = double(den) / double(num);
    const uint32_t r = static_cast<uint32_t>(std::lround(recip));
    if (r >= 2 && std::abs(recip - double(r)) < 0.15) {
        return L"1/" + std::to_wstring(r) + L" s";
    }
    wchar_t buf[48]{};
    swprintf_s(buf, L"%.3f s", double(num) / double(den));
    return buf;
}

void AppendRow(std::vector<PreviewPropertyValue>& rows, size_t max_rows, const wchar_t* label,
               std::wstring value) {
    if (value.empty() || rows.size() >= max_rows || pack_runner::HasPropertyRow(rows, label)) return;
    rows.push_back({label, std::move(value)});
}

}  // namespace

bool ExtractRawPreview(const std::wstring& path, UINT cap, bool allow_small_preview,
                       RawExtractedPreview& out) {
    out = RawExtractedPreview{};
    raw_container::Win32FileReader reader;
    if (!reader.Open(path)) return false;
    raw_container::RawContainerInfo info;
    if (!raw_container::InspectRaw(reader.FileSize(),
                                   [&](uint64_t off, void* dst, size_t len) { return reader.ReadAt(off, dst, len); },
                                   info)) {
        return false;
    }

    out.container_orientation =
        (info.orientation >= 1u && info.orientation <= 8u) ? info.orientation : 1u;
    raw_container::OrientedDimensions(info, out.source_width, out.source_height);

    const auto sel = raw_container::SelectBestPreview(info, cap, allow_small_preview);
    if (sel.has_fallback_jpeg && sel.fallback_jpeg_index < info.jpegs.size()) {
        out.has_small_fallback = true;
        out.fallback_jpeg = info.jpegs[sel.fallback_jpeg_index];
    }

    if (sel.type == raw_container::SelectedPreview::Type::Jpeg && sel.index < info.jpegs.size()) {
        const auto& cand = info.jpegs[sel.index];
        if (!reader.ReadSlice(cand.offset, cand.length, out.bytes)) return false;
        out.kind = RawExtractedPreview::Kind::Jpeg;
        out.width = cand.width;
        out.height = cand.height;
        out.jpeg_is_progressive = cand.is_progressive;
        out.jpeg_needs_coefficients = cand.needs_coefficients;
        out.effective_orientation = raw_container::ResolvePreviewOrientation(
            info.sensor_width, info.sensor_height, out.container_orientation,
            cand.width, cand.height, cand.jpeg_orientation);
        return true;
    }

    if (sel.type == raw_container::SelectedPreview::Type::Rgb8 && sel.index < info.rgbs.size()) {
        const auto& cand = info.rgbs[sel.index];
        if (!reader.ReadSlice(cand.offset, cand.length, out.bytes)) return false;
        out.kind = RawExtractedPreview::Kind::Rgb8;
        out.width = cand.width;
        out.height = cand.height;
        out.effective_orientation = raw_container::ResolvePreviewOrientation(
            info.sensor_width, info.sensor_height, out.container_orientation,
            cand.width, cand.height, 1u);
        return true;
    }

    return false;
}

bool ReadRawJpegSlice(const std::wstring& path, const raw_container::RawJpegCandidate& cand,
                      std::vector<uint8_t>& out) {
    out.clear();
    if (cand.length == 0 || cand.length > raw_container::kMaxPreviewBytes) return false;
    raw_container::Win32FileReader reader;
    if (!reader.Open(path)) return false;
    return reader.ReadSlice(cand.offset, cand.length, out);
}

bool DecodeRawRgbPreview(const RawExtractedPreview& preview, UINT cap, std::vector<uint8_t>& out,
                         UINT& width, UINT& height, UINT& stride) {
    out.clear();
    width = height = stride = 0;
    if (preview.kind != RawExtractedPreview::Kind::Rgb8 || !preview.width || !preview.height) return false;
    const uint64_t expected = uint64_t(preview.width) * preview.height * 3u;
    if (preview.bytes.size() < expected || expected > raw_container::kMaxPreviewBytes) return false;

    const UINT sw = preview.width;
    const UINT sh = preview.height;
    std::vector<uint8_t> pbgra(static_cast<size_t>(sw) * sh * 4u);
    const uint8_t* src = preview.bytes.data();
    uint8_t* dst = pbgra.data();
    const size_t pixels = static_cast<size_t>(sw) * sh;
    for (size_t i = 0; i < pixels; ++i) {
        dst[i * 4 + 0] = src[i * 3 + 2];
        dst[i * 4 + 1] = src[i * 3 + 1];
        dst[i * 4 + 2] = src[i * 3 + 0];
        dst[i * 4 + 3] = 255u;
    }

    const UINT clamped_cap = (std::max)(16u, cap);
    const UINT longest = (std::max)(sw, sh);
    if (longest > clamped_cap) {
        const double ratio = static_cast<double>(clamped_cap) / longest;
        width = (std::max)(1u, static_cast<UINT>(sw * ratio + 0.5));
        height = (std::max)(1u, static_cast<UINT>(sh * ratio + 0.5));
        if (!DownsamplePbgraExactArea(pbgra.data(), sw, sh, sw * 4u, width, height, out)) {
            out.clear();
            width = height = stride = 0;
            return false;
        }
    } else {
        width = sw;
        height = sh;
        out = std::move(pbgra);
    }
    stride = width * 4u;
    if (!ApplyExifOrientationPbgra(out, width, height, stride, preview.effective_orientation)) {
        out.clear();
        width = height = stride = 0;
        return false;
    }
    return true;
}

bool ReadRawProperties(const std::wstring& path, bool rich, std::vector<PreviewPropertyValue>& rows,
                       size_t max_rows) {
    if (rows.size() >= max_rows) return false;
    raw_container::RawContainerInfo info;
    if (!raw_container::InspectRawFile(path, info)) return false;

    const size_t before = rows.size();
    uint32_t ow = 0, oh = 0;
    if (raw_container::OrientedDimensions(info, ow, oh)) {
        AppendRow(rows, max_rows, L"尺寸", std::to_wstring(ow) + L" x " + std::to_wstring(oh));
    }
    AppendRow(rows, max_rows, L"拍摄时间", FormatExifDate(info.exif.date_taken));
    AppendRow(rows, max_rows, L"相机", FormatCameraModel(info.exif.make, info.exif.model));
    if (rich) {
        AppendRow(rows, max_rows, L"镜头", AsciiToWide(info.exif.lens));
        std::wstring exposure;
        auto add_part = [&](std::wstring part) {
            if (part.empty()) return;
            if (!exposure.empty()) exposure += L" \x00B7 ";
            exposure += std::move(part);
        };
        add_part(FormatAperture(info.exif.f_number));
        add_part(FormatExposure(info.exif.exp_num, info.exif.exp_den));
        if (info.exif.iso > 0) add_part(L"ISO " + std::to_wstring(info.exif.iso));
        AppendRow(rows, max_rows, L"参数", std::move(exposure));
        if (info.exif.focal_mm > 0.0 && std::isfinite(info.exif.focal_mm)) {
            AppendRow(rows, max_rows, L"焦距", FormatDoubleTrimmed(info.exif.focal_mm) + L" mm");
        }
        if (info.exif.bit_depth > 0) {
            AppendRow(rows, max_rows, L"位深", std::to_wstring(info.exif.bit_depth));
        }
    }
    return rows.size() > before;
}

}  // namespace pulse::preview
