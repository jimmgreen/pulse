#pragma once

#include "compound_file.h"
#include "doc_payload.h"
#include "office_metafile_records.h"
#include "preview_file_stamp.h"
#include "request_cancel.h"
#include "xls_format.h"
#include "../common/worksheet_drawings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>

namespace pulse::preview::xls {

// OfficeArt records have their own boundaries. A BIFF CONTINUE can split any
// field, and the drawing stream can be interleaved with OBJ and TXO records.
// Keep slices into the already indexed Workbook, even for unused blips.
struct ImageParts {
    struct Part { size_t offset, start, size; };
    std::vector<Part> parts;
    size_t size = 0;

    void Add(size_t at, size_t n) {
        if (!n || parts.size() >= 65536) return;
        parts.push_back({size, at, n});
        size += n;
    }

    bool Copy(const std::vector<uint8_t>& s, size_t offset, void* out, size_t n) const {
        if (offset > size || n > size - offset) return false;
        auto it = std::lower_bound(parts.begin(), parts.end(), offset,
            [](const Part& a, size_t pos) { return a.offset + a.size <= pos; });
        auto* dest = static_cast<uint8_t*>(out);
        while (n) {
            if (it == parts.end() || IsCurrentRequestCancelled()) return false;
            const size_t skip = offset - it->offset;
            const size_t take = (std::min)(n, it->size - skip);
            std::memcpy(dest, s.data() + it->start + skip, take);
            dest += take;
            offset += take;
            n -= take;
            ++it;
        }
        return true;
    }
};

struct ArtReader {
    const std::vector<uint8_t>& s;
    const ImageParts& parts;
    struct Record {
        uint16_t version = 0, type = 0;
        size_t body = 0, end = 0;
        unsigned Instance() const { return version >> 4; }
    };

    uint16_t Word(size_t p) const {
        uint16_t n = 0;
        parts.Copy(s, p, &n, sizeof(n));
        return n;
    }
    uint32_t Dword(size_t p) const {
        uint32_t n = 0;
        parts.Copy(s, p, &n, sizeof(n));
        return n;
    }
    bool Next(size_t& pos, size_t limit, Record& r) const {
        if (pos > limit || limit - pos < 8 || IsCurrentRequestCancelled()) return false;
        const size_t length = Dword(pos + 4);
        if (length > limit - pos - 8) return false;
        r = {Word(pos), Word(pos + 2), pos + 8, pos + 8 + length};
        pos = r.end;
        return true;
    }
};

// Old IMDATA uses a 12-byte OS/2 header and three-byte palette entries.
// Normalize it to an uncompressed Windows BMP for the existing image decoder.
inline bool WrapDib(std::vector<uint8_t>& data) {
    const size_t header = CfbU32(data, 0);
    const bool core = header == 12;
    if ((!core && header != 40 && header != 108 && header != 124) || header > data.size()) return false;
    const uint32_t w = core ? CfbU16(data, 4) : CfbU32(data, 4);
    const int64_t signed_h = core ? CfbU16(data, 6) : static_cast<int32_t>(CfbU32(data, 8));
    if (!w || w > 32768 || !signed_h || std::abs(signed_h) > 32768 ||
        CfbU16(data, core ? 8 : 12) != 1 || (!core && CfbU32(data, 16) != 0)) return false;
    const auto bpp = CfbU16(data, core ? 10 : 14);
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return false;
    const size_t h = static_cast<size_t>(std::abs(signed_h));
    const size_t row = (static_cast<size_t>(w) * bpp + 7) / 8;
    const size_t stride = (row + 3) & ~size_t{3};
    const size_t used = core ? 0 : CfbU32(data, 32);
    const size_t colors = used ? used : bpp <= 8 ? size_t{1} << bpp : 0;
    if (colors > 256 || h * stride > (23u << 20)) return false;
    const size_t input = header + colors * (core ? 3 : 4);
    if (input > data.size()) return false;
    const size_t source_stride = core && data.size() - input == h * row ? row : stride;
    if (source_stride * h > data.size() - input) return false;
    const size_t output = 54 + colors * 4;
    std::vector<uint8_t> bmp(output + h * stride);
    const auto put = [&](size_t p, uint32_t n) { std::memcpy(bmp.data() + p, &n, 4); };
    bmp[0] = 'B';
    bmp[1] = 'M';
    put(2, static_cast<uint32_t>(bmp.size()));
    put(10, static_cast<uint32_t>(output));
    put(14, 40);
    put(18, w);
    put(22, static_cast<uint32_t>(signed_h));
    put(26, 1u | (static_cast<uint32_t>(bpp) << 16));
    put(34, static_cast<uint32_t>(h * stride));
    put(46, static_cast<uint32_t>(colors));
    for (size_t i = 0; i < colors; ++i)
        std::memcpy(bmp.data() + 54 + i * 4, data.data() + header + i * (core ? 3 : 4), 3);
    for (size_t r = 0; r < h; ++r) {
        if (!(r % 256) && IsCurrentRequestCancelled()) return false;
        std::memcpy(bmp.data() + output + stride * r, data.data() + input + source_stride * r, row);
    }
    data.swap(bmp);
    return true;
}

struct SheetImages {
    enum class Kind { Png, Jpeg, Dib, Emf, Wmf };
    struct Image {
        size_t offset = 0, size = 0;
        Kind kind = Kind::Png;
    };
    struct Picture {
        Image image;
        std::array<unsigned, 8> anchor{}; // col, dx/1024, row, dy/256 (twice)
        unsigned flips = 0;
        int angle = 0;
    };
    std::vector<Picture> pictures;
    ImageParts media, shapes;
    unsigned join = 0;
    size_t group_end = 0, object = 0;
    double default_width = 69, default_height = 20;

    void Add(Picture pic) {
        const auto& a = pic.anchor;
        if (!pic.image.size || pictures.size() >= kSheetDrawingLimit ||
            a[0] > 255 || a[4] > 255 || a[1] > 1024 || a[5] > 1024 || a[3] > 256 || a[7] > 256 ||
            a[0] * 1024 + a[1] >= a[4] * 1024 + a[5] || a[2] * 256 + a[3] >= a[6] * 256 + a[7]) return;
        pictures.push_back(pic);
    }

    void Observe(const std::vector<uint8_t>& s, unsigned type, size_t b, size_t n, bool globals) {
        if (!g_xlsx_image_store) return;
        if (type != 0x003c) join = type;
        if (globals) {
            if (join == 0x00eb) media.Add(b, n); // MSODRAWINGGROUP
            group_end = media.size;
            return;
        }
        if (join == 0x00ec) shapes.Add(b, n); // MSODRAWING
        if (type == 0x0225 && n >= 4) {
            const auto twips = CfbU16(s, b + 2);
            if (twips && twips <= 8200) default_height = twips / 15.0;
        } else if ((type == 0x0055 || type == 0x0099) && n >= 2) {
            const double chars = CfbU16(s, b) / (type == 0x0099 ? 256.0 : 1.0);
            if (chars > 0 && chars <= 255) default_width = chars * 7 + 5;
        }
        // A pre-OfficeArt OBJ stores its own anchor. Only its immediately
        // following IMDATA belongs to it. Never load an OLE or linked file.
        if (object && type == 0x007f && n >= 8 && CfbU16(s, b) == 9 && pictures.size() < kSheetDrawingLimit) {
            const size_t length = CfbU32(s, b + 4);
            if (length >= 12 && length <= (24u << 20) && length >= n - 8) {
                Picture pic;
                pic.image = {media.size, length, Kind::Dib};
                for (size_t i = 0; i < 8; ++i) pic.anchor[i] = CfbU16(s, object + 10 + i * 2);
                media.Add(b + 8, n - 8);
                for (size_t p = b + n; media.size - pic.image.offset < length && p + 4 <= s.size();) {
                    if (IsCurrentRequestCancelled() || CfbU16(s, p) != 0x003c) break;
                    const size_t len = CfbU16(s, p + 2);
                    if (!len || p + 4 + len > s.size() || len > length - (media.size - pic.image.offset)) break;
                    media.Add(p + 4, len);
                    p += 4 + len;
                }
                if (media.size - pic.image.offset == length) Add(pic);
            }
        }
        object = type == 0x005d && n >= 26 && CfbU16(s, b + 4) == 8 &&
                 !(CfbU16(s, b) == 0x15 && CfbU16(s, b + 2) == 18) ? b : 0;
    }

    // A BStore index is one-based and includes unsupported image kinds.
    // Accept only a native inline blip with the UID named by this FBSE.
    static Image Blip(const ArtReader& r, const ArtReader::Record& entry) {
        const size_t b = entry.body;
        if (entry.type != 0xf007 || entry.end - b < 36) return {};
        size_t pos = b + 36 + (r.Word(b + 32) >> 8);
        const size_t length = r.Dword(b + 20);
        if (pos > entry.end || length > entry.end - pos || length < 25 || length > (24u << 20)) return {};
        ArtReader::Record image;
        const size_t end = pos + length;
        if (!r.Next(pos, end, image) || image.end != end) return {};
        const unsigned subtype = image.Instance() & ~1u;
        const auto format = office_art::BlipFormat(image.type, image.Instance());
        Kind kind;
        if (image.type == 0xf01e && subtype == 0x6e0) kind = Kind::Png;
        else if (image.type == 0xf01d && (subtype == 0x46a || subtype == 0x6e2)) kind = Kind::Jpeg;
        else if (image.type == 0xf01f && subtype == 0x7a8) kind = Kind::Dib;
        else if (format == office_art::Metafile::Emf) kind = Kind::Emf;
        else if (format == office_art::Metafile::Wmf) kind = Kind::Wmf;
        else return {};
        const bool dual = (image.Instance() & 1u) != 0;
        const size_t start = image.body + (dual ? 32 : 16) + (format == office_art::Metafile::None);
        if (start + 8 > end) return {};
        std::array<uint8_t, 16> uid{}, match{};
        if (!r.parts.Copy(r.s, b + 2, uid.data(), 16) || !r.parts.Copy(r.s, image.body, match.data(), 16))
            return {};
        if (uid != match && (!dual || !r.parts.Copy(r.s, image.body + 16, match.data(), 16) || uid != match))
            return {};
        return {start, end - start, kind};
    }

    void Shape(const ArtReader& r, const ArtReader::Record& shape, const std::vector<Image>& images) {
        Picture pic;
        bool anchor = false, picture = false;
        unsigned id = 0;
        size_t p = shape.body;
        ArtReader::Record rec;
        while (r.Next(p, shape.end, rec)) {
            const size_t b = rec.body, n = rec.end - b;
            if (rec.type == 0xf00a && n >= 8) {
                const auto flags = r.Dword(b + 4);
                if (flags & 0x18u) return; // deleted or OLE object
                picture = rec.Instance() == 75;
                pic.flips = (flags >> 6) & 3u;
            } else if (rec.type == 0xf00b && n / 6 >= rec.Instance()) {
                for (size_t i = 0; i < rec.Instance(); ++i) {
                    const size_t f = b + 6 * i;
                    const auto key = r.Word(f);
                    if (key == 0x4104) id = r.Dword(f + 2); // fBid + pib
                    else if (key == 4) {
                        const auto fixed = static_cast<int32_t>(r.Dword(f + 2));
                        pic.angle = static_cast<int>(std::lround(fixed * (60000.0 / 65536.0))) % 21600000;
                    }
                }
            } else if (rec.type == 0xf010 && n >= 18) {
                for (size_t i = 0; i < 8; ++i) pic.anchor[i] = r.Word(b + 2 + 2 * i);
                anchor = true;
            }
        }
        if (picture && anchor && id && id <= images.size()) {
            pic.image = images[id - 1];
            Add(pic);
        }
    }

    void Finish(const std::vector<uint8_t>& s) {
        if (!group_end || !shapes.size) return;
        const ArtReader group{s, media}, drawing{s, shapes};
        std::vector<Image> images;
        size_t p = 0;
        ArtReader::Record root, child, entry;
        if (!group.Next(p, group_end, root) || root.type != 0xf000) return;
        p = root.body;
        while (group.Next(p, root.end, child)) {
            if (child.type != 0xf001) continue;
            size_t b = child.body;
            while (images.size() < 65536 && group.Next(b, child.end, entry))
                images.push_back(Blip(group, entry));
            break;
        }
        if (images.empty()) return;
        p = 0;
        if (!drawing.Next(p, shapes.size, root) || root.type != 0xf002) return;
        p = root.body;
        while (drawing.Next(p, root.end, child)) {
            if (child.type != 0xf003) continue;
            size_t b = child.body;
            while (pictures.size() < kSheetDrawingLimit && drawing.Next(b, child.end, entry))
                if (entry.type == 0xf004) Shape(drawing, entry, images);
        }
    }

    bool Deferred() const { return pictures.size() > kInitialDrawings; }

    std::wstring Store(const std::vector<uint8_t>& s, const Image& image, PreviewImageCache& cache,
                       size_t& remaining) const {
        if (image.size > remaining) return {};
        remaining -= image.size;
        std::vector<uint8_t> bytes(image.size);
        if (!media.Copy(s, image.offset, bytes.data(), image.size)) return {};
        std::wstring_view ext;
        if (image.kind == Kind::Png && std::memcmp(bytes.data(), "\x89PNG\r\n\x1A\n", 8) == 0) ext = L".png";
        else if (image.kind == Kind::Jpeg && std::memcmp(bytes.data(), "\xff\xd8\xff", 3) == 0) ext = L".jpg";
        else if (image.kind == Kind::Dib && WrapDib(bytes)) ext = L".bmp";
        else if (image.kind == Kind::Emf || image.kind == Kind::Wmf) {
            const auto format = image.kind == Kind::Emf ? office_art::Metafile::Emf : office_art::Metafile::Wmf;
            if (!office_art::ReadMetafile(format, bytes, remaining, bytes))
                return {};
            ext = office_art::MetafileExtension(bytes);
        } else return {};
        return g_xlsx_image_store(cache, bytes, ext);
    }

    void Record(std::wstring& out, const SheetStyles& styles, const Picture& pic, size_t token,
                const std::wstring& text, const PreviewFileStamp& stamp) const {
        const auto& a = pic.anchor;
        out += token ? L"G\tdefer" : L"G\tpic";
        for (size_t i : {size_t{0}, size_t{4}}) {
            const auto width = styles.widths[a[i]];
            const auto height = styles.heights.find(a[i + 2]);
            const double w = width ? width * 0.7 : default_width;
            const double h = height == styles.heights.end() ? default_height : height->second * (2.0 / 15.0);
            out += L'\t' + std::to_wstring(a[i]) + L'\t' + std::to_wstring(a[i + 2]) +
                   L'\t' + std::to_wstring(std::lround(w * a[i + 1] * (9525.0 / 1024))) +
                   L'\t' + std::to_wstring(std::lround(h * a[i + 3] * (9525.0 / 256)));
        }
        out += L"\t00000000\t00000000\t00000000\t1100\t0\t" + std::to_wstring(stamp.size) +
               L'\t' + std::to_wstring(stamp.write_time) + L'\t' + text;
        if (pic.flips || pic.angle)
            out += L"\t0\t0\t1000000\t1000000\t" + std::to_wstring(pic.flips) + L"\t0";
        if (pic.angle) out += L"\t500000 500000 " + std::to_wstring(pic.angle) + L"\t-";
        out += L'\n';
    }

    bool Append(std::wstring& out, const std::vector<uint8_t>& s, const SheetStyles& styles,
                uint32_t chunk, auto escape) const {
        const size_t first = chunk ? static_cast<size_t>(chunk - kDrawingChunkBase) * kDrawingBatch : 0;
        if (chunk && (!Deferred() || first >= pictures.size())) return false;
        const size_t end = chunk ? (std::min)(first + kDrawingBatch, pictures.size()) : pictures.size();
        PreviewImageCache cache;
        struct Cached { std::wstring path; PreviewFileStamp stamp; };
        size_t remaining = 96u << 20;
        std::map<size_t, Cached> stored;
        for (size_t i = first; i < end; ++i) {
            if (IsCurrentRequestCancelled()) return false;
            const auto& pic = pictures[i];
            if (!chunk && Deferred()) {
                const auto token = kDrawingChunkBase + i / kDrawingBatch;
                Record(out, styles, pic, token, std::to_wstring(token), {});
                continue;
            }
            auto [it, inserted] = stored.try_emplace(pic.image.offset);
            auto& value = it->second;
            if (inserted) {
                const auto path = Store(s, pic.image, cache, remaining);
                if (path.empty()) continue;
                value.stamp = ReadPreviewFileStamp(path);
                value.path = escape(path);
            }
            if (value.stamp.valid && value.path.size() <= 4096)
                Record(out, styles, pic, 0, value.path, value.stamp);
        }
        return !IsCurrentRequestCancelled();
    }
};

} // namespace pulse::preview::xls
