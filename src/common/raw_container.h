#pragma once
// raw_container.h - Header-only, zero-COM/WIC, cycle-safe camera RAW container parser.
//
// Parses embedded JPEG / 8-bit RGB previews, true sensor dimensions, EXIF
// orientation, and camera/exposure metadata from the leading bytes (and tiny
// non-contiguous trailer/offset slices) of camera RAW files without decoding
// sensor Bayer/X-Trans data or touching Windows Shell / WIC codecs:
//   - TIFF-family RAWs: DNG, CR2, NEF, NRW, ARW, SR2, SRF, PEF, SRW, RWL,
//     3FR, FFF, IIQ, KDC, DCR, MOS, MRW, ERF, X3F (TIFF-wrapped),
//     Olympus ORF (0x4F52/0x5352), Panasonic RW2 (0x0055, tag 0x002E)
//   - Canon CR3 (ISO BMFF "ftypcrx ": CMT1/CMT2/THMB/PRVW UUIDs & moov/trak)
//   - Fujifilm RAF ("FUJIFILMCCD-RAW ")
//   - Canon CRW (CIFF "HEAPCCDR")

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::raw_container {

inline constexpr uint32_t kMaxPreviewBytes = 32u * 1024u * 1024u;
inline constexpr uint32_t kMaxIfds = 64u;
inline constexpr uint32_t kMaxIfdEntries = 512u;
inline constexpr uint32_t kMaxSubIfdsPerIfd = 16u;
inline constexpr uint32_t kMaxBmffBoxes = 256u;
inline constexpr uint32_t kMaxBmffDepth = 8u;
inline constexpr uint32_t kMaxCiffRecords = 128u;
inline constexpr uint32_t kMaxCiffDepth = 4u;
inline constexpr uint32_t kMaxReadOps = 2048u;
inline constexpr size_t kHeaderCacheBytes = 128u * 1024u;

struct RawJpegCandidate {
    uint64_t offset = 0;
    uint32_t length = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t jpeg_orientation = 1;
    bool from_preview_tag = false;
    bool is_progressive = false;
    bool needs_coefficients = false;
};

struct RawRgbCandidate {
    uint64_t offset = 0;
    uint32_t length = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct RawExifMetadata {
    std::string make;
    std::string model;
    std::string date_taken;
    std::string lens;
    double f_number = 0.0;
    uint32_t exp_num = 0;
    uint32_t exp_den = 0;
    uint32_t iso = 0;
    double focal_mm = 0.0;
    uint32_t bit_depth = 0;
};

struct RawContainerInfo {
    uint32_t sensor_width = 0;
    uint32_t sensor_height = 0;
    uint32_t orientation = 1;
    RawExifMetadata exif;
    std::vector<RawJpegCandidate> jpegs;
    std::vector<RawRgbCandidate> rgbs;
};

using ReadAtFn = std::function<bool(uint64_t offset, void* dst, size_t len)>;

inline constexpr bool CheckedSlice(uint64_t offset, uint64_t len, uint64_t file_size) noexcept {
    return offset <= file_size && len <= file_size - offset;
}

class Win32FileReader {
public:
    Win32FileReader() = default;
    ~Win32FileReader() { Close(); }
    Win32FileReader(const Win32FileReader&) = delete;
    Win32FileReader& operator=(const Win32FileReader&) = delete;

    bool Open(const std::wstring& path) {
        Close();
        handle_ = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(handle_, &sz) || sz.QuadPart <= 0) {
            Close();
            return false;
        }
        file_size_ = static_cast<uint64_t>(sz.QuadPart);
        const size_t head_len = static_cast<size_t>((std::min<uint64_t>)(file_size_, kHeaderCacheBytes));
        header_.resize(head_len);
        size_t done = 0;
        while (done < head_len) {
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(done);
            ov.OffsetHigh = 0;
            DWORD got = 0;
            if (!ReadFile(handle_, header_.data() + done, static_cast<DWORD>(head_len - done), &got, &ov) ||
                got == 0) {
                Close();
                return false;
            }
            done += got;
        }
        bytes_read_ = head_len;
        read_ops_ = 1;
        return true;
    }

    void Close() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
        file_size_ = 0;
        header_.clear();
    }

    bool ReadAt(uint64_t offset, void* dst, size_t len) {
        if (len == 0) return true;
        if (!dst || !CheckedSlice(offset, len, file_size_)) return false;
        if (offset < header_.size() && offset + len <= header_.size()) {
            std::memcpy(dst, header_.data() + static_cast<size_t>(offset), len);
            return true;
        }
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        size_t copied = 0;
        if (offset < header_.size()) {
            copied = header_.size() - static_cast<size_t>(offset);
            std::memcpy(dst, header_.data() + static_cast<size_t>(offset), copied);
        }
        auto* out = static_cast<uint8_t*>(dst) + copied;
        size_t rem = len - copied;
        uint64_t pos = offset + copied;
        while (rem > 0) {
            const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(rem, 16u * 1024u * 1024u));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            DWORD got = 0;
            if (!ReadFile(handle_, out, chunk, &got, &ov) || got == 0) return false;
            out += got;
            rem -= got;
            pos += got;
            bytes_read_ += got;
            ++read_ops_;
        }
        return true;
    }

    bool ReadSlice(uint64_t offset, uint32_t len, std::vector<uint8_t>& out) {
        if (len == 0 || !CheckedSlice(offset, len, file_size_)) return false;
        out.resize(len);
        if (!ReadAt(offset, out.data(), len)) {
            out.clear();
            return false;
        }
        return true;
    }

    uint64_t FileSize() const noexcept { return file_size_; }
    uint64_t BytesRead() const noexcept { return bytes_read_; }
    uint32_t ReadOps() const noexcept { return read_ops_; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    uint64_t file_size_ = 0;
    std::vector<uint8_t> header_;
    uint64_t bytes_read_ = 0;
    uint32_t read_ops_ = 0;
};

namespace detail {

inline uint16_t Le16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
inline uint16_t Be16(const uint8_t* p) noexcept {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}
inline uint32_t Le32(const uint8_t* p) noexcept {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint32_t Be32(const uint8_t* p) noexcept {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline uint64_t Be64(const uint8_t* p) noexcept {
    return (uint64_t(Be32(p)) << 32) | uint64_t(Be32(p + 4));
}
inline uint16_t U16(const uint8_t* p, bool le) noexcept { return le ? Le16(p) : Be16(p); }
inline uint32_t U32(const uint8_t* p, bool le) noexcept { return le ? Le32(p) : Be32(p); }

inline std::string TrimAscii(std::string_view s) {
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    while (!s.empty() && (s.front() == '\0' || s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\0') break;
        if (c >= 0x20 && c < 0x7F) out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

inline uint32_t ValidOrientation(uint32_t v) noexcept {
    return (v >= 1u && v <= 8u) ? v : 1u;
}

inline void MergeExif(RawExifMetadata& dst, const RawExifMetadata& src) {
    if (dst.make.empty() && !src.make.empty()) dst.make = src.make;
    if (dst.model.empty() && !src.model.empty()) dst.model = src.model;
    if (dst.date_taken.empty() && !src.date_taken.empty()) dst.date_taken = src.date_taken;
    if (dst.lens.empty() && !src.lens.empty()) dst.lens = src.lens;
    if (dst.f_number <= 0.0 && src.f_number > 0.0) dst.f_number = src.f_number;
    if (dst.exp_den == 0 && src.exp_num > 0 && src.exp_den > 0) {
        dst.exp_num = src.exp_num;
        dst.exp_den = src.exp_den;
    }
    if (dst.iso == 0 && src.iso > 0) dst.iso = src.iso;
    if (dst.focal_mm <= 0.0 && src.focal_mm > 0.0) dst.focal_mm = src.focal_mm;
    if (dst.bit_depth == 0 && src.bit_depth > 0) dst.bit_depth = src.bit_depth;
}

struct ReadSession {
    uint64_t file_size = 0;
    const ReadAtFn& read_at;
    uint32_t ops = 0;

    bool Read(uint64_t offset, void* dst, size_t len) {
        if (len == 0) return true;
        if (ops >= kMaxReadOps) return false;
        if (!CheckedSlice(offset, len, file_size)) return false;
        ++ops;
        return read_at(offset, dst, len);
    }
};

struct TiffEntry {
    uint16_t tag = 0;
    uint16_t type = 0;
    uint32_t count = 0;
    uint8_t value[4]{};
};

inline bool ReadTiffTagUint(const TiffEntry& e, bool le, uint64_t base_offset,
                            ReadSession& io, uint32_t& out) {
    if (e.count == 0) return false;
    if (e.type == 3) {  // SHORT
        if (e.count <= 2) {
            out = U16(e.value, le);
            return true;
        }
        const uint32_t off = U32(e.value, le);
        if (uint64_t(off) > io.file_size - base_offset) return false;
        uint8_t b[2]{};
        if (!io.Read(base_offset + off, b, 2)) return false;
        out = U16(b, le);
        return true;
    }
    if (e.type == 4) {  // LONG
        if (e.count == 1) {
            out = U32(e.value, le);
            return true;
        }
        const uint32_t off = U32(e.value, le);
        if (uint64_t(off) > io.file_size - base_offset) return false;
        uint8_t b[4]{};
        if (!io.Read(base_offset + off, b, 4)) return false;
        out = U32(b, le);
        return true;
    }
    if (e.type == 1) {  // BYTE
        if (e.count <= 4) {
            out = e.value[0];
            return true;
        }
        const uint32_t off = U32(e.value, le);
        if (uint64_t(off) > io.file_size - base_offset) return false;
        uint8_t b = 0;
        if (!io.Read(base_offset + off, &b, 1)) return false;
        out = b;
        return true;
    }
    return false;
}

inline bool ReadTiffTagUintList(const TiffEntry& e, bool le, uint64_t base_offset,
                                ReadSession& io, uint32_t max_items, std::vector<uint32_t>& out) {
    out.clear();
    if (e.count == 0 || e.count > max_items) return false;
    const size_t elem = (e.type == 3) ? 2u : (e.type == 4 || e.type == 13) ? 4u : (e.type == 1) ? 1u : 0u;
    if (elem == 0) return false;
    const uint64_t bytes = uint64_t(e.count) * elem;
    std::vector<uint8_t> raw(static_cast<size_t>(bytes));
    if (bytes <= 4) {
        std::memcpy(raw.data(), e.value, static_cast<size_t>(bytes));
    } else {
        const uint32_t rel = U32(e.value, le);
        if (base_offset > io.file_size || uint64_t(rel) > io.file_size - base_offset) return false;
        if (!io.Read(base_offset + rel, raw.data(), static_cast<size_t>(bytes))) return false;
    }
    out.resize(e.count);
    for (uint32_t i = 0; i < e.count; ++i) {
        if (elem == 1) out[i] = raw[i];
        else if (elem == 2) out[i] = U16(&raw[size_t(i) * 2], le);
        else out[i] = U32(&raw[size_t(i) * 4], le);
    }
    return true;
}

inline bool ReadTiffTagRational(const TiffEntry& e, bool le, uint64_t base_offset,
                                ReadSession& io, uint32_t& num, uint32_t& den) {
    if ((e.type != 5 && e.type != 10) || e.count == 0) return false;
    const uint32_t rel = U32(e.value, le);
    if (base_offset > io.file_size || uint64_t(rel) > io.file_size - base_offset) return false;
    uint8_t b[8]{};
    if (!io.Read(base_offset + rel, b, 8)) return false;
    if (e.type == 10) {
        const int32_t snum = static_cast<int32_t>(U32(b, le));
        const int32_t sden = static_cast<int32_t>(U32(b + 4, le));
        if (snum <= 0 || sden <= 0) return false;
        num = static_cast<uint32_t>(snum);
        den = static_cast<uint32_t>(sden);
        return true;
    }
    num = U32(b, le);
    den = U32(b + 4, le);
    return den != 0;
}

inline std::string ReadTiffTagString(const TiffEntry& e, bool le, uint64_t base_offset, ReadSession& io) {
    if ((e.type != 2 && e.type != 7) || e.count == 0) return {};
    const uint32_t n = (std::min<uint32_t>)(e.count, 256u);
    std::string raw(n, '\0');
    if (e.count <= 4) {
        std::memcpy(raw.data(), e.value, n);
    } else {
        const uint32_t rel = U32(e.value, le);
        if (base_offset > io.file_size || uint64_t(rel) > io.file_size - base_offset) return {};
        if (!io.Read(base_offset + rel, raw.data(), n)) return {};
    }
    return TrimAscii(raw);
}

// Parse an in-memory TIFF/Exif block (used for JPEG APP1, MakerNotes, or CR3 CMT1/CMT2)
// for EXIF orientation & camera/exposure metadata.
inline void ParseMemoryTiffExif(const uint8_t* tiff, size_t size, uint32_t& orientation_out,
                                RawExifMetadata* exif_out, uint32_t* width_out = nullptr,
                                uint32_t* height_out = nullptr) {
    if (!tiff || size < 8) return;
    const bool le = (tiff[0] == 'I' && tiff[1] == 'I');
    const bool be = (tiff[0] == 'M' && tiff[1] == 'M');
    if (!le && !be) return;
    if (U16(tiff + 2, le) != 42u) return;

    auto read_mem_str = [&](uint32_t count, const uint8_t* val) -> std::string {
        if (count == 0) return {};
        const uint32_t n = (std::min<uint32_t>)(count, 256u);
        if (count <= 4) return TrimAscii(std::string_view(reinterpret_cast<const char*>(val), n));
        const uint32_t off = U32(val, le);
        if (off >= size || n > size - off) return {};
        return TrimAscii(std::string_view(reinterpret_cast<const char*>(tiff + off), n));
    };
    auto read_mem_uint = [&](uint16_t type, uint32_t count, const uint8_t* val, uint32_t& out) -> bool {
        if (count == 0) return false;
        if (type == 3) {
            if (count <= 2) { out = U16(val, le); return true; }
            const uint32_t off = U32(val, le);
            if (off + 2 > size) return false;
            out = U16(tiff + off, le);
            return true;
        }
        if (type == 4) {
            if (count == 1) { out = U32(val, le); return true; }
            const uint32_t off = U32(val, le);
            if (off + 4 > size) return false;
            out = U32(tiff + off, le);
            return true;
        }
        return false;
    };
    auto read_mem_rat = [&](uint16_t type, uint32_t count, const uint8_t* val, uint32_t& num, uint32_t& den) -> bool {
        if ((type != 5 && type != 10) || count == 0) return false;
        const uint32_t off = U32(val, le);
        if (off > size || 8 > size - off) return false;
        num = U32(tiff + off, le);
        den = U32(tiff + off + 4, le);
        return den != 0 && num > 0;
    };

    std::vector<uint32_t> queue;
    std::vector<uint32_t> visited;
    const uint32_t ifd0 = U32(tiff + 4, le);
    if (ifd0 >= 8 && ifd0 < size) queue.push_back(ifd0);

    for (size_t qi = 0; qi < queue.size() && visited.size() < 16; ++qi) {
        const uint32_t at = queue[qi];
        if (at + 2 > size || std::find(visited.begin(), visited.end(), at) != visited.end()) continue;
        visited.push_back(at);
        const uint32_t count = U16(tiff + at, le);
        if (count == 0 || count > kMaxIfdEntries || at + 2 + uint64_t(count) * 12 + 4 > size) continue;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = tiff + at + 2 + size_t(i) * 12;
            const uint16_t tag = U16(e, le);
            const uint16_t type = U16(e + 2, le);
            const uint32_t cnt = U32(e + 4, le);
            const uint8_t* val = e + 8;
            if (tag == 0x0112 && orientation_out == 1) {
                uint32_t v = 1;
                if (read_mem_uint(type, cnt, val, v) && v >= 1 && v <= 8) orientation_out = v;
            } else if (tag == 0x8769) {
                uint32_t sub = 0;
                if (read_mem_uint(type, cnt, val, sub) && sub >= 8 && sub < size) queue.push_back(sub);
            } else if (exif_out) {
                if (tag == 0x010F && exif_out->make.empty() && type == 2) exif_out->make = read_mem_str(cnt, val);
                else if (tag == 0x0110 && exif_out->model.empty() && type == 2) exif_out->model = read_mem_str(cnt, val);
                else if ((tag == 0x9003 || (tag == 0x0132 && exif_out->date_taken.empty())) && type == 2)
                    exif_out->date_taken = read_mem_str(cnt, val);
                else if (tag == 0xA434 && exif_out->lens.empty() && type == 2) exif_out->lens = read_mem_str(cnt, val);
                else if (tag == 0x829A && exif_out->exp_den == 0) {
                    uint32_t n = 0, d = 0;
                    if (read_mem_rat(type, cnt, val, n, d)) { exif_out->exp_num = n; exif_out->exp_den = d; }
                } else if (tag == 0x829D && exif_out->f_number <= 0.0) {
                    uint32_t n = 0, d = 0;
                    if (read_mem_rat(type, cnt, val, n, d)) exif_out->f_number = double(n) / double(d);
                } else if (tag == 0x8827 && exif_out->iso == 0) {
                    uint32_t v = 0;
                    if (read_mem_uint(type, cnt, val, v)) exif_out->iso = v;
                } else if (tag == 0x920A && exif_out->focal_mm <= 0.0) {
                    uint32_t n = 0, d = 0;
                    if (read_mem_rat(type, cnt, val, n, d)) exif_out->focal_mm = double(n) / double(d);
                }
            }
            if (width_out && tag == 0xA002 && *width_out == 0) {
                uint32_t v = 0;
                if (read_mem_uint(type, cnt, val, v)) *width_out = v;
            } else if (height_out && tag == 0xA003 && *height_out == 0) {
                uint32_t v = 0;
                if (read_mem_uint(type, cnt, val, v)) *height_out = v;
            }
        }
    }
}

// Strict 8-bit SOF0/SOF1/SOF2 JPEG header validator.
// Rejects SOF3/SOF7/SOF11/SOF15 (Lossless JPEG CFA strips) and >8-bit streams.
inline bool InspectJpegCandidate(ReadSession& io, uint64_t offset, uint32_t length, bool from_preview_tag,
                                 RawJpegCandidate& out, RawExifMetadata* fallback_exif) {
    out = {};
    if (length < 64 || length > kMaxPreviewBytes || !CheckedSlice(offset, length, io.file_size)) return false;
    const size_t head_len = static_cast<size_t>((std::min<uint32_t>)(length, 65536u));
    std::vector<uint8_t> buf(head_len);
    if (!io.Read(offset, buf.data(), head_len)) return false;
    if (head_len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) return false;

    uint32_t w = 0, h = 0, jpg_orient = 1;
    bool progressive = false, non_baseline = false, valid_sof = false;
    RawExifMetadata app1_exif;
    bool app1_exif_seen = false;

    size_t at = 2;
    while (at + 4 <= head_len) {
        if (buf[at] != 0xFF) break;
        const uint8_t marker = buf[at + 1];
        if (marker == 0xFF) { ++at; continue; }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            at += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) break;
        const uint32_t seg_len = Be16(buf.data() + at + 2);
        if (seg_len < 2 || at + 2 + seg_len > head_len) break;
        const uint8_t* body = buf.data() + at + 4;
        const size_t body_len = seg_len - 2;

        if (marker == 0xE1 && !app1_exif_seen && body_len > 14 && std::memcmp(body, "Exif\0\0", 6) == 0) {
            app1_exif_seen = true;
            ParseMemoryTiffExif(body + 6, body_len - 6, jpg_orient, fallback_exif ? &app1_exif : nullptr);
        } else if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            // ONLY baseline / extended sequential / progressive 8-bit JPEGs (SOF0/SOF1/SOF2).
            if (marker != 0xC0 && marker != 0xC1 && marker != 0xC2) return false;
            if (body_len < 5) return false;
            const uint8_t precision = body[0];
            if (precision != 8) return false;
            h = Be16(body + 1);
            w = Be16(body + 3);
            if (w == 0 || h == 0) return false;
            progressive = (marker == 0xC2);
            non_baseline = (marker != 0xC0 && marker != 0xC1);
            valid_sof = true;
            break;
        }
        at += 2 + seg_len;
    }

    if (!valid_sof) return false;
    out.offset = offset;
    out.length = length;
    out.width = w;
    out.height = h;
    out.jpeg_orientation = ValidOrientation(jpg_orient);
    out.from_preview_tag = from_preview_tag;
    out.is_progressive = progressive;
    out.needs_coefficients = non_baseline;
    if (fallback_exif && app1_exif_seen) MergeExif(*fallback_exif, app1_exif);
    return true;
}

inline void AddUniqueJpeg(std::vector<RawJpegCandidate>& list, const RawJpegCandidate& cand) {
    for (auto& existing : list) {
        if (existing.offset == cand.offset && existing.length == cand.length) {
            existing.from_preview_tag = existing.from_preview_tag || cand.from_preview_tag;
            return;
        }
    }
    if (list.size() < 32) list.push_back(cand);
}

inline void AddUniqueRgb(std::vector<RawRgbCandidate>& list, const RawRgbCandidate& cand) {
    for (const auto& existing : list) {
        if (existing.offset == cand.offset && existing.length == cand.length) return;
    }
    if (list.size() < 16) list.push_back(cand);
}

inline bool ReadIfdHeader(ReadSession& io, uint64_t ifd_abs, bool le,
                          std::vector<TiffEntry>& entries, uint32_t& next_ifd) {
    entries.clear();
    next_ifd = 0;
    uint8_t cnt_buf[2]{};
    if (!io.Read(ifd_abs, cnt_buf, 2)) return false;
    const uint16_t count = U16(cnt_buf, le);
    if (count == 0 || count > kMaxIfdEntries) return false;
    const size_t body_bytes = size_t(count) * 12u + 4u;
    std::vector<uint8_t> raw(body_bytes);
    if (!io.Read(ifd_abs + 2, raw.data(), body_bytes)) return false;
    entries.resize(count);
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* p = raw.data() + size_t(i) * 12u;
        entries[i].tag = U16(p, le);
        entries[i].type = U16(p + 2, le);
        entries[i].count = U32(p + 4, le);
        std::memcpy(entries[i].value, p + 8, 4);
    }
    next_ifd = U32(raw.data() + size_t(count) * 12u, le);
    return true;
}

inline void ParseExifIfdAndMakerNote(ReadSession& io, uint64_t exif_abs, bool le, uint64_t base_offset,
                                     RawContainerInfo& info, uint32_t& exif_w, uint32_t& exif_h,
                                     bool& got_preview_from_mn) {
    std::vector<TiffEntry> entries;
    uint32_t dummy_next = 0;
    if (!ReadIfdHeader(io, exif_abs, le, entries, dummy_next)) return;

    struct DeferredMn {
        uint64_t abs_off = 0;
        uint32_t len = 0;
    };
    DeferredMn mn{};

    for (const auto& e : entries) {
        if (e.tag == 0x9003 && info.exif.date_taken.empty()) {
            info.exif.date_taken = ReadTiffTagString(e, le, base_offset, io);
        } else if (e.tag == 0xA434 && info.exif.lens.empty()) {
            info.exif.lens = ReadTiffTagString(e, le, base_offset, io);
        } else if (e.tag == 0x829A && info.exif.exp_den == 0) {
            uint32_t n = 0, d = 0;
            if (ReadTiffTagRational(e, le, base_offset, io, n, d)) {
                info.exif.exp_num = n;
                info.exif.exp_den = d;
            }
        } else if (e.tag == 0x829D && info.exif.f_number <= 0.0) {
            uint32_t n = 0, d = 0;
            if (ReadTiffTagRational(e, le, base_offset, io, n, d)) {
                info.exif.f_number = double(n) / double(d);
            }
        } else if (e.tag == 0x8827 && info.exif.iso == 0) {
            uint32_t v = 0;
            if (ReadTiffTagUint(e, le, base_offset, io, v)) info.exif.iso = v;
        } else if (e.tag == 0x920A && info.exif.focal_mm <= 0.0) {
            uint32_t n = 0, d = 0;
            if (ReadTiffTagRational(e, le, base_offset, io, n, d)) {
                info.exif.focal_mm = double(n) / double(d);
            }
        } else if (e.tag == 0xA002 && exif_w == 0) {
            ReadTiffTagUint(e, le, base_offset, io, exif_w);
        } else if (e.tag == 0xA003 && exif_h == 0) {
            ReadTiffTagUint(e, le, base_offset, io, exif_h);
        } else if (e.tag == 0x927C && e.count >= 16 && e.count <= 256u * 1024u) {
            const uint32_t rel = U32(e.value, le);
            if (base_offset <= io.file_size && CheckedSlice(base_offset + rel, e.count, io.file_size)) {
                mn.abs_off = base_offset + rel;
                mn.len = e.count;
            }
        }
    }

    if (mn.len == 0) return;
    std::vector<uint8_t> head(static_cast<size_t>((std::min<uint32_t>)(mn.len, 64u)));
    if (!io.Read(mn.abs_off, head.data(), head.size())) return;

    // Nikon Type 3 MakerNote: "Nikon\0\x02..." + embedded TIFF header at +10.
    if (head.size() >= 18 && std::memcmp(head.data(), "Nikon\0", 6) == 0 && head[6] == 2) {
        const uint64_t mn_tiff = mn.abs_off + 10;
        const uint8_t* th = head.data() + 10;
        const bool mn_le = (th[0] == 'I' && th[1] == 'I');
        const bool mn_be = (th[0] == 'M' && th[1] == 'M');
        if ((mn_le || mn_be) && U16(th + 2, mn_le) == 42u) {
            const uint32_t ifd_rel = U32(th + 4, mn_le);
            if (ifd_rel >= 8 && CheckedSlice(mn_tiff, ifd_rel, io.file_size)) {
                std::vector<TiffEntry> mn_entries;
                uint32_t dummy = 0;
                if (ReadIfdHeader(io, mn_tiff + ifd_rel, mn_le, mn_entries, dummy)) {
                    for (const auto& me : mn_entries) {
                        if (me.tag == 0x0011) {  // NikonPreviewIFD
                            uint32_t prev_rel = 0;
                            if (ReadTiffTagUint(me, mn_le, mn_tiff, io, prev_rel) &&
                                prev_rel >= 8 && CheckedSlice(mn_tiff, prev_rel, io.file_size)) {
                                std::vector<TiffEntry> p_entries;
                                uint32_t pdummy = 0;
                                if (ReadIfdHeader(io, mn_tiff + prev_rel, mn_le, p_entries, pdummy)) {
                                    uint32_t jpg_rel = 0, jpg_len = 0;
                                    for (const auto& pe : p_entries) {
                                        if (pe.tag == 0x0201) ReadTiffTagUint(pe, mn_le, mn_tiff, io, jpg_rel);
                                        else if (pe.tag == 0x0202) ReadTiffTagUint(pe, mn_le, mn_tiff, io, jpg_len);
                                    }
                                    if (jpg_rel && jpg_len >= 64 && CheckedSlice(mn_tiff, jpg_rel, io.file_size)) {
                                        RawJpegCandidate cand;
                                        if (InspectJpegCandidate(io, mn_tiff + jpg_rel, jpg_len, true, cand, nullptr)) {
                                            AddUniqueJpeg(info.jpegs, cand);
                                            got_preview_from_mn = true;
                                        }
                                    }
                                }
                            }
                        } else if (me.tag == 0x0084 && info.exif.lens.empty()) {
                            // Nikon LensData / focal info handled as string if ASCII
                        }
                    }
                }
            }
        }
        return;
    }

    // Olympus MakerNote: "OLYMPUS\0II" + IFD at +12 (offsets relative to mn.abs_off)
    // or "OLYMP\0" + IFD at +8 (offsets relative to outer base_offset).
    bool is_oly2 = head.size() >= 16 && std::memcmp(head.data(), "OLYMPUS\0II", 10) == 0;
    bool is_oly1 = !is_oly2 && head.size() >= 12 && std::memcmp(head.data(), "OLYMP\0", 6) == 0;
    if (is_oly2 || is_oly1) {
        const bool mn_le = is_oly2 ? true : le;
        const uint64_t mn_base = is_oly2 ? mn.abs_off : base_offset;
        const uint64_t mn_ifd = mn.abs_off + (is_oly2 ? 12u : 8u);
        std::vector<TiffEntry> mn_entries;
        uint32_t dummy = 0;
        if (ReadIfdHeader(io, mn_ifd, mn_le, mn_entries, dummy)) {
            uint32_t thumb_start = 0, thumb_len = 0, cs_rel = 0;
            for (const auto& me : mn_entries) {
                if (me.tag == 0x0100 && me.count >= 64) {
                    const uint32_t rel = U32(me.value, mn_le);
                    if (CheckedSlice(mn_base, rel, io.file_size)) {
                        RawJpegCandidate cand;
                        if (InspectJpegCandidate(io, mn_base + rel, me.count, true, cand, nullptr)) {
                            AddUniqueJpeg(info.jpegs, cand);
                            got_preview_from_mn = true;
                        }
                    }
                } else if (me.tag == 0x2020) {
                    ReadTiffTagUint(me, mn_le, mn_base, io, cs_rel);
                } else if (me.tag == 0x0101) {
                    ReadTiffTagUint(me, mn_le, mn_base, io, thumb_start);
                } else if (me.tag == 0x0102) {
                    ReadTiffTagUint(me, mn_le, mn_base, io, thumb_len);
                }
            }
            if (thumb_start && thumb_len >= 64 && CheckedSlice(mn_base, thumb_start, io.file_size)) {
                RawJpegCandidate cand;
                if (InspectJpegCandidate(io, mn_base + thumb_start, thumb_len, true, cand, nullptr)) {
                    AddUniqueJpeg(info.jpegs, cand);
                    got_preview_from_mn = true;
                }
            }
            if (cs_rel >= 12 && CheckedSlice(mn_base, cs_rel, io.file_size)) {
                std::vector<TiffEntry> cs_entries;
                uint32_t cdummy = 0;
                if (ReadIfdHeader(io, mn_base + cs_rel, mn_le, cs_entries, cdummy)) {
                    uint32_t pstart = 0, plen = 0;
                    for (const auto& ce : cs_entries) {
                        if (ce.tag == 0x0101) ReadTiffTagUint(ce, mn_le, mn_base, io, pstart);
                        else if (ce.tag == 0x0102) ReadTiffTagUint(ce, mn_le, mn_base, io, plen);
                    }
                    if (pstart && plen >= 64 && CheckedSlice(mn_base, pstart, io.file_size)) {
                        RawJpegCandidate cand;
                        if (InspectJpegCandidate(io, mn_base + pstart, plen, true, cand, nullptr)) {
                            AddUniqueJpeg(info.jpegs, cand);
                            got_preview_from_mn = true;
                        }
                    }
                }
            }
        }
    }
}

inline bool InspectTiffFamily(ReadSession& io, uint64_t base_offset, uint64_t max_end, RawContainerInfo& info) {
    uint8_t hdr[8]{};
    if (!CheckedSlice(base_offset, 8, max_end) || !io.Read(base_offset, hdr, 8)) return false;
    const bool le = (hdr[0] == 'I' && hdr[1] == 'I');
    const bool be = (hdr[0] == 'M' && hdr[1] == 'M');
    if (!le && !be) return false;
    const uint16_t magic = U16(hdr + 2, le);
    // 42: standard TIFF/DNG/CR2/NEF/ARW/PEF/SRW/DCR/IIQ
    // 0x4F52 / 0x5352: Olympus ORF ("IIRO" / "IIRS" / "MMOR")
    // 0x0055: Panasonic RW2 ("IIU\0")
    const bool valid_magic = (magic == 42u) || (magic == 0x4F52u) || (magic == 0x5352u) || (magic == 0x0055u);
    if (!valid_magic) return false;
    const bool rw2 = (magic == 0x0055u);

    const uint32_t root_rel = U32(hdr + 4, le);
    if (root_rel < 8 || uint64_t(root_rel) >= max_end - base_offset) return false;

    struct IfdNode {
        uint64_t abs_off = 0;
        bool is_ifd0 = false;
    };
    std::vector<IfdNode> queue;
    std::vector<uint64_t> visited;
    queue.push_back({base_offset + root_rel, true});

    uint32_t cfa_w = 0, cfa_h = 0;
    uint32_t full_w = 0, full_h = 0;
    uint32_t crop_w = 0, crop_h = 0;
    uint32_t rw2_sensor_w = 0, rw2_sensor_h = 0;
    uint32_t rw2_top = 0, rw2_left = 0, rw2_bottom = 0, rw2_right = 0;
    uint32_t exif_w = 0, exif_h = 0;
    bool got_ifd0_orient = false;
    bool got_any_orient = false;

    for (size_t qi = 0; qi < queue.size() && visited.size() < kMaxIfds; ++qi) {
        const IfdNode node = queue[qi];
        if (node.abs_off < base_offset + 8 || node.abs_off + 6 > max_end) continue;
        if (std::find(visited.begin(), visited.end(), node.abs_off) != visited.end()) continue;
        visited.push_back(node.abs_off);

        std::vector<TiffEntry> entries;
        uint32_t next_rel = 0;
        if (!ReadIfdHeader(io, node.abs_off, le, entries, next_rel)) continue;

        uint32_t subfile = 0;
        uint32_t w = 0, h = 0;
        uint32_t compression = 1;
        uint32_t photometric = 0xFFFFu;
        uint32_t spp = 1;
        uint32_t planar = 1;
        uint32_t strip_off = 0, strip_len = 0;
        uint32_t strip_off_count = 0, strip_len_count = 0;
        uint32_t jpg_off = 0, jpg_len = 0;
        std::vector<uint32_t> bits;
        std::vector<uint32_t> subifds;
        uint32_t exif_rel = 0;

        for (const auto& e : entries) {
            switch (e.tag) {
            case 0x00FE: ReadTiffTagUint(e, le, base_offset, io, subfile); break;
            case 0x0100: ReadTiffTagUint(e, le, base_offset, io, w); break;
            case 0x0101: ReadTiffTagUint(e, le, base_offset, io, h); break;
            case 0x0102: ReadTiffTagUintList(e, le, base_offset, io, 8, bits); break;
            case 0x0103: ReadTiffTagUint(e, le, base_offset, io, compression); break;
            case 0x0106: ReadTiffTagUint(e, le, base_offset, io, photometric); break;
            case 0x010F:
                if (info.exif.make.empty()) info.exif.make = ReadTiffTagString(e, le, base_offset, io);
                break;
            case 0x0110:
                if (info.exif.model.empty()) info.exif.model = ReadTiffTagString(e, le, base_offset, io);
                break;
            case 0x0111:
                strip_off_count = e.count;
                if (e.count == 1) ReadTiffTagUint(e, le, base_offset, io, strip_off);
                break;
            case 0x0112: {
                uint32_t v = 1;
                if (ReadTiffTagUint(e, le, base_offset, io, v) && v >= 1 && v <= 8) {
                    if (node.is_ifd0) {
                        info.orientation = v;
                        got_ifd0_orient = true;
                        got_any_orient = true;
                    } else if (!got_ifd0_orient && !got_any_orient) {
                        info.orientation = v;
                        got_any_orient = true;
                    }
                }
                break;
            }
            case 0x0115: ReadTiffTagUint(e, le, base_offset, io, spp); break;
            case 0x0117:
                strip_len_count = e.count;
                if (e.count == 1) ReadTiffTagUint(e, le, base_offset, io, strip_len);
                break;
            case 0x011C: ReadTiffTagUint(e, le, base_offset, io, planar); break;
            case 0x0132:
                if (info.exif.date_taken.empty()) info.exif.date_taken = ReadTiffTagString(e, le, base_offset, io);
                break;
            case 0x014A: ReadTiffTagUintList(e, le, base_offset, io, kMaxSubIfdsPerIfd, subifds); break;
            case 0x0201: ReadTiffTagUint(e, le, base_offset, io, jpg_off); break;
            case 0x0202: ReadTiffTagUint(e, le, base_offset, io, jpg_len); break;
            case 0x8769: ReadTiffTagUint(e, le, base_offset, io, exif_rel); break;
            case 0xC620: {  // DefaultCropSize (2 values: w, h)
                std::vector<uint32_t> vals;
                if (e.count >= 2 && (e.type == 3 || e.type == 4) && ReadTiffTagUintList(e, le, base_offset, io, 2, vals) &&
                    vals.size() == 2 && vals[0] > 0 && vals[1] > 0) {
                    if (uint64_t(vals[0]) * vals[1] > uint64_t(crop_w) * crop_h) {
                        crop_w = vals[0];
                        crop_h = vals[1];
                    }
                } else if (e.count >= 2 && e.type == 5 && CheckedSlice(base_offset, U32(e.value, le) + 16ull, max_end)) {
                    uint8_t rb[16]{};
                    if (io.Read(base_offset + U32(e.value, le), rb, 16)) {
                        const uint32_t nw = U32(rb, le), dw = U32(rb + 4, le);
                        const uint32_t nh = U32(rb + 8, le), dh = U32(rb + 12, le);
                        if (dw && dh && nw / dw > 0 && nh / dh > 0) {
                            crop_w = nw / dw;
                            crop_h = nh / dh;
                        }
                    }
                }
                break;
            }
            default:
                if (rw2 && node.is_ifd0) {
                    if (e.tag == 0x0002) ReadTiffTagUint(e, le, base_offset, io, rw2_sensor_w);
                    else if (e.tag == 0x0003) ReadTiffTagUint(e, le, base_offset, io, rw2_sensor_h);
                    else if (e.tag == 0x0004) ReadTiffTagUint(e, le, base_offset, io, rw2_top);
                    else if (e.tag == 0x0005) ReadTiffTagUint(e, le, base_offset, io, rw2_left);
                    else if (e.tag == 0x0006) ReadTiffTagUint(e, le, base_offset, io, rw2_bottom);
                    else if (e.tag == 0x0007) ReadTiffTagUint(e, le, base_offset, io, rw2_right);
                    else if (e.tag == 0x002E && e.count >= 64 && e.count <= kMaxPreviewBytes) {
                        const uint32_t rel = U32(e.value, le);
                        if (CheckedSlice(base_offset, rel, max_end)) {
                            RawJpegCandidate cand;
                            if (InspectJpegCandidate(io, base_offset + rel, e.count, true, cand, nullptr))
                                AddUniqueJpeg(info.jpegs, cand);
                        }
                    }
                }
                break;
            }
        }

        // Sensor & bit depth tracking from full-resolution IFDs.
        const bool is_reduced = (subfile & 1u) != 0;
        if (!is_reduced && w > 0 && h > 0) {
            const bool is_cfa = (photometric == 32803u || photometric == 34892u);
            if (is_cfa) {
                if (uint64_t(w) * h > uint64_t(cfa_w) * cfa_h) { cfa_w = w; cfa_h = h; }
                if (!bits.empty() && bits[0] >= 8 && bits[0] <= 32) info.exif.bit_depth = bits[0];
            } else if (compression != 6u && compression != 7u) {
                if (uint64_t(w) * h > uint64_t(full_w) * full_h) { full_w = w; full_h = h; }
                if (!bits.empty() && bits[0] >= 8 && bits[0] <= 32 && info.exif.bit_depth == 0)
                    info.exif.bit_depth = bits[0];
            }
        }

        // Preview candidate 1: explicit JPEGInterchangeFormat (0x0201/0x0202).
        if (jpg_off >= 8 && jpg_len >= 64 && CheckedSlice(base_offset, jpg_off, max_end)) {
            RawJpegCandidate cand;
            if (InspectJpegCandidate(io, base_offset + jpg_off, jpg_len, true, cand, nullptr))
                AddUniqueJpeg(info.jpegs, cand);
        }

        // Preview candidate 2: single-strip JPEG-compressed IFD (not CFA/LinearRaw).
        if ((compression == 6u || compression == 7u) && photometric != 32803u && photometric != 34892u &&
            strip_off_count == 1 && strip_len_count == 1 && strip_off >= 8 && strip_len >= 64 &&
            CheckedSlice(base_offset, strip_off, max_end)) {
            RawJpegCandidate cand;
            if (InspectJpegCandidate(io, base_offset + strip_off, strip_len, false, cand, nullptr))
                AddUniqueJpeg(info.jpegs, cand);
        }

        // Preview candidate 3: uncompressed 8-bit RGB reduced-resolution preview IFD (e.g. DNG SubIFD).
        const bool bits_all_8 = (bits.size() == 3 && bits[0] == 8 && bits[1] == 8 && bits[2] == 8);
        if (is_reduced && compression == 1u && photometric == 2u && spp == 3u && planar == 1u && bits_all_8 &&
            w > 0 && h > 0 && w <= 4096u && h <= 4096u &&
            strip_off_count == 1 && strip_len_count == 1 && strip_off >= 8 &&
            strip_len >= uint64_t(w) * h * 3u && strip_len <= kMaxPreviewBytes &&
            CheckedSlice(base_offset + strip_off, strip_len, max_end)) {
            AddUniqueRgb(info.rgbs, RawRgbCandidate{base_offset + strip_off, static_cast<uint32_t>(uint64_t(w) * h * 3u), w, h});
        }

        if (exif_rel >= 8 && CheckedSlice(base_offset, exif_rel, max_end)) {
            bool mn_hit = false;
            ParseExifIfdAndMakerNote(io, base_offset + exif_rel, le, base_offset, info, exif_w, exif_h, mn_hit);
            (void)mn_hit;
        }
        for (uint32_t srel : subifds) {
            if (srel >= 8 && CheckedSlice(base_offset, srel, max_end) && queue.size() < kMaxIfds) {
                queue.push_back({base_offset + srel, false});
            }
        }
        if (next_rel >= 8 && CheckedSlice(base_offset, next_rel, max_end) && queue.size() < kMaxIfds) {
            queue.push_back({base_offset + next_rel, false});
        }
    }

    if (rw2) {
        if (rw2_right > rw2_left && rw2_bottom > rw2_top) {
            info.sensor_width = rw2_right - rw2_left;
            info.sensor_height = rw2_bottom - rw2_top;
        } else if (rw2_sensor_w && rw2_sensor_h) {
            info.sensor_width = rw2_sensor_w;
            info.sensor_height = rw2_sensor_h;
        }
    }
    if (!info.sensor_width || !info.sensor_height) {
        if (crop_w && crop_h) {
            info.sensor_width = crop_w;
            info.sensor_height = crop_h;
        } else if (cfa_w && cfa_h) {
            info.sensor_width = cfa_w;
            info.sensor_height = cfa_h;
        } else if (full_w && full_h) {
            info.sensor_width = full_w;
            info.sensor_height = full_h;
        } else if (exif_w && exif_h) {
            info.sensor_width = exif_w;
            info.sensor_height = exif_h;
        }
    }
    return true;
}

inline bool ReadBmffBoxHeader(ReadSession& io, uint64_t pos, uint64_t end,
                              uint64_t& box_size, uint32_t& header_size, char type[4]) {
    if (pos + 8 > end) return false;
    uint8_t h[16]{};
    if (!io.Read(pos, h, 8)) return false;
    uint64_t sz = Be32(h);
    std::memcpy(type, h + 4, 4);
    header_size = 8;
    if (sz == 1) {
        if (pos + 16 > end || !io.Read(pos + 8, h + 8, 8)) return false;
        sz = Be64(h + 8);
        header_size = 16;
    } else if (sz == 0) {
        sz = end - pos;
    }
    if (sz < header_size || sz > end - pos) return false;
    box_size = sz;
    return true;
}

inline void ParseCr3EmbeddedJpegInBox(ReadSession& io, uint64_t payload_start, uint64_t payload_end,
                                      bool from_preview_tag, RawContainerInfo& info) {
    if (payload_end <= payload_start + 64) return;
    const uint64_t avail = payload_end - payload_start;
    if (avail > kMaxPreviewBytes + 64u) return;
    const size_t probe_len = static_cast<size_t>((std::min<uint64_t>)(avail, 64u));
    uint8_t head[64]{};
    if (!io.Read(payload_start, head, probe_len)) return;
    for (size_t i = 0; i + 2 <= probe_len; ++i) {
        if (head[i] == 0xFF && head[i + 1] == 0xD8) {
            const uint64_t jpg_off = payload_start + i;
            const uint64_t rem = payload_end - jpg_off;
            if (rem >= 64 && rem <= kMaxPreviewBytes) {
                RawJpegCandidate cand;
                if (InspectJpegCandidate(io, jpg_off, static_cast<uint32_t>(rem), from_preview_tag, cand, nullptr))
                    AddUniqueJpeg(info.jpegs, cand);
            }
            return;
        }
    }
}

inline void ParseCr3TiffPayload(ReadSession& io, uint64_t start, uint64_t end, RawContainerInfo& info) {
    const uint64_t len = end - start;
    if (len < 16 || len > 512u * 1024u) return;
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    if (!io.Read(start, buf.data(), buf.size())) return;
    uint32_t w = 0, h = 0;
    ParseMemoryTiffExif(buf.data(), buf.size(), info.orientation, &info.exif, &w, &h);
    if (w && h && !info.sensor_width) {
        info.sensor_width = w;
        info.sensor_height = h;
    }
}

inline void WalkCr3BoxTree(ReadSession& io, uint64_t start, uint64_t end, uint32_t depth,
                           uint32_t& box_budget, RawContainerInfo& info,
                           uint64_t& trak_chunk0, uint32_t& trak_sample0_sz,
                           uint32_t& trak_w, uint32_t& trak_h) {
    if (depth > kMaxBmffDepth) return;
    static constexpr uint8_t kUuidMeta[16] = {0x85, 0xc0, 0xb6, 0x87, 0x82, 0x0f, 0x11, 0xe0,
                                              0x81, 0x11, 0xf4, 0xce, 0x46, 0x2b, 0x6a, 0x48};
    static constexpr uint8_t kUuidPrvw[16] = {0xea, 0xf4, 0x2b, 0x5e, 0x1c, 0x98, 0x4b, 0x88,
                                              0xb9, 0xfb, 0xb7, 0xdc, 0x40, 0x6e, 0x4d, 0x16};

    uint64_t pos = start;
    while (pos + 8 <= end && box_budget > 0) {
        --box_budget;
        uint64_t box_sz = 0;
        uint32_t hdr_sz = 0;
        char type[4]{};
        if (!ReadBmffBoxHeader(io, pos, end, box_sz, hdr_sz, type)) break;
        const uint64_t payload = pos + hdr_sz;
        const uint64_t box_end = pos + box_sz;
        const std::string_view tag(type, 4);

        if (tag == "mdat" || tag == "free" || tag == "skip") {
            pos = box_end;
            continue;
        }
        if (tag == "moov" || tag == "mdia" || tag == "minf" || tag == "stbl") {
            WalkCr3BoxTree(io, payload, box_end, depth + 1, box_budget, info,
                           trak_chunk0, trak_sample0_sz, trak_w, trak_h);
        } else if (tag == "trak") {
            uint64_t tc0 = 0;
            uint32_t ts0 = 0, tw = 0, th = 0;
            WalkCr3BoxTree(io, payload, box_end, depth + 1, box_budget, info, tc0, ts0, tw, th);
            if (tc0 > 0 && ts0 >= 64 && ts0 <= kMaxPreviewBytes && CheckedSlice(tc0, ts0, io.file_size)) {
                RawJpegCandidate cand;
                if (InspectJpegCandidate(io, tc0, ts0, false, cand, nullptr)) AddUniqueJpeg(info.jpegs, cand);
            }
            if (tw && th && uint64_t(tw) * th > uint64_t(info.sensor_width) * info.sensor_height) {
                info.sensor_width = tw;
                info.sensor_height = th;
            }
        } else if (tag == "stsz") {
            uint8_t b[16]{};
            const uint64_t plen = box_end - payload;
            if (plen >= 12 && io.Read(payload, b, static_cast<size_t>((std::min<uint64_t>)(plen, 16u)))) {
                const uint32_t def_sz = Be32(b + 4);
                const uint32_t sample_cnt = Be32(b + 8);
                if (sample_cnt > 0) {
                    if (def_sz > 0) trak_sample0_sz = def_sz;
                    else if (plen >= 16) trak_sample0_sz = Be32(b + 12);
                }
            }
        } else if (tag == "stco") {
            uint8_t b[12]{};
            if (box_end - payload >= 12 && io.Read(payload, b, 12) && Be32(b + 4) > 0) {
                trak_chunk0 = Be32(b + 8);
            }
        } else if (tag == "co64") {
            uint8_t b[16]{};
            if (box_end - payload >= 16 && io.Read(payload, b, 16) && Be32(b + 4) > 0) {
                trak_chunk0 = Be64(b + 8);
            }
        } else if (tag == "stsd") {
            // FullBox(4) + entry_count(4) + SampleEntryHeader(8) + reserved(6)+dref(2)+predef(16)+w(2)+h(2) = 40..44B
            uint8_t b[44]{};
            if (box_end - payload >= 44 && io.Read(payload, b, 44) && Be32(b + 4) > 0) {
                const uint32_t vw = Be16(b + 32);
                const uint32_t vh = Be16(b + 34);
                if (vw >= 16 && vh >= 16) { trak_w = vw; trak_h = vh; }
            }
        } else if (tag == "uuid" && box_end - payload >= 16) {
            uint8_t uuid[16]{};
            if (io.Read(payload, uuid, 16)) {
                if (std::memcmp(uuid, kUuidMeta, 16) == 0) {
                    WalkCr3BoxTree(io, payload + 16, box_end, depth + 1, box_budget, info,
                                   trak_chunk0, trak_sample0_sz, trak_w, trak_h);
                } else if (std::memcmp(uuid, kUuidPrvw, 16) == 0) {
                    // Canon PRVW UUID wraps an 8-byte FullBox/reserved header OR starts directly with child boxes.
                    uint64_t sub = payload + 16;
                    if (box_end - sub >= 8) {
                        uint8_t peek[8]{};
                        if (io.Read(sub, peek, 8) && std::memcmp(peek + 4, "PRVW", 4) != 0 && box_end - sub >= 16) {
                            sub += 8;
                        }
                    }
                    WalkCr3BoxTree(io, sub, box_end, depth + 1, box_budget, info,
                                   trak_chunk0, trak_sample0_sz, trak_w, trak_h);
                }
            }
        } else if (tag == "CMT1" || tag == "CMT2") {
            ParseCr3TiffPayload(io, payload, box_end, info);
        } else if (tag == "THMB" || tag == "PRVW") {
            ParseCr3EmbeddedJpegInBox(io, payload, box_end, true, info);
        }
        pos = box_end;
    }
}

inline bool InspectCr3(ReadSession& io, const uint8_t* hdr16, RawContainerInfo& info) {
    if (io.file_size < 16 || std::memcmp(hdr16 + 4, "ftyp", 4) != 0) return false;
    const uint32_t ftyp_sz = Be32(hdr16);
    if (ftyp_sz < 16 || ftyp_sz > 256 || ftyp_sz > io.file_size) return false;
    std::vector<uint8_t> ftyp(ftyp_sz);
    if (!io.Read(0, ftyp.data(), ftyp_sz)) return false;
    bool is_cr3 = (std::memcmp(ftyp.data() + 8, "crx ", 4) == 0);
    for (size_t i = 16; !is_cr3 && i + 4 <= ftyp_sz; i += 4) {
        if (std::memcmp(ftyp.data() + i, "crx ", 4) == 0) is_cr3 = true;
    }
    if (!is_cr3) return false;

    uint32_t budget = kMaxBmffBoxes;
    uint64_t tc0 = 0;
    uint32_t ts0 = 0, tw = 0, th = 0;
    WalkCr3BoxTree(io, ftyp_sz, io.file_size, 0, budget, info, tc0, ts0, tw, th);
    return true;
}

inline bool InspectRaf(ReadSession& io, const uint8_t* hdr16, RawContainerInfo& info) {
    if (io.file_size < 104 || std::memcmp(hdr16, "FUJIFILMCCD-RAW ", 16) != 0) return false;
    uint8_t hdr[104]{};
    if (!io.Read(0, hdr, sizeof(hdr))) return false;
    info.exif.make = "FUJIFILM";
    info.exif.model = TrimAscii(std::string_view(reinterpret_cast<const char*>(hdr + 28), 32));
    const uint32_t jpg_off = Be32(hdr + 84);
    const uint32_t jpg_len = Be32(hdr + 88);
    if (jpg_off >= 92 && jpg_len >= 64 && jpg_len <= kMaxPreviewBytes &&
        CheckedSlice(jpg_off, jpg_len, io.file_size)) {
        RawJpegCandidate cand;
        if (InspectJpegCandidate(io, jpg_off, jpg_len, true, cand, &info.exif)) {
            AddUniqueJpeg(info.jpegs, cand);
            if (!info.sensor_width || !info.sensor_height) {
                info.sensor_width = cand.width;
                info.sensor_height = cand.height;
            }
            if (info.orientation == 1 && cand.jpeg_orientation != 1) {
                info.orientation = cand.jpeg_orientation;
            }
        }
    }
    return true;
}

inline void WalkCiffDir(ReadSession& io, bool le, uint64_t dir_off, uint64_t heap_start, uint64_t heap_end,
                        uint32_t depth, uint32_t& budget, RawContainerInfo& info) {
    if (depth > kMaxCiffDepth || dir_off < heap_start || dir_off + 2 > heap_end) return;
    uint8_t cnt_b[2]{};
    if (!io.Read(dir_off, cnt_b, 2)) return;
    const uint16_t count = U16(cnt_b, le);
    if (count == 0 || count > kMaxCiffRecords || dir_off + 2 + uint64_t(count) * 10 > heap_end) return;
    std::vector<uint8_t> recs(size_t(count) * 10);
    if (!io.Read(dir_off + 2, recs.data(), recs.size())) return;

    for (uint16_t i = 0; i < count && budget > 0; ++i) {
        --budget;
        const uint8_t* r = recs.data() + size_t(i) * 10;
        const uint16_t type_tag = U16(r, le);
        const uint16_t storage = type_tag >> 14;
        const uint16_t fmt = (type_tag >> 11) & 7u;
        const uint16_t tag_id = type_tag & 0x3FFFu;
        if (storage != 0) continue;  // in heap; value-in-record directories skipped unless needed
        const uint32_t len = U32(r + 2, le);
        const uint32_t off = U32(r + 6, le);
        if (!CheckedSlice(heap_start, off, heap_end) || !CheckedSlice(heap_start + off, len, heap_end)) continue;
        const uint64_t abs_val = heap_start + off;

        if (fmt == 5 || fmt == 6) {  // subdirectory in heap: last 4 bytes hold dir offset relative to heap_start
            if (len >= 4) {
                uint8_t drel_b[4]{};
                if (io.Read(abs_val + len - 4, drel_b, 4)) {
                    const uint32_t sub_dir = U32(drel_b, le);
                    WalkCiffDir(io, le, heap_start + sub_dir, abs_val, abs_val + len - 4, depth + 1, budget, info);
                }
            }
        } else if (tag_id == 0x2007 && len >= 64 && len <= kMaxPreviewBytes) {
            RawJpegCandidate cand;
            if (InspectJpegCandidate(io, abs_val, len, true, cand, &info.exif))
                AddUniqueJpeg(info.jpegs, cand);
        } else if (tag_id == 0x1810 && len >= 16) {
            uint8_t im[16]{};
            if (io.Read(abs_val, im, 16)) {
                const uint32_t w = U32(im, le), h = U32(im + 4, le);
                const int32_t rot = static_cast<int32_t>(U32(im + 12, le));
                if (w && h) { info.sensor_width = w; info.sensor_height = h; }
                if (rot == 90) info.orientation = 6;
                else if (rot == 180 || rot == -180) info.orientation = 3;
                else if (rot == 270 || rot == -90) info.orientation = 8;
            }
        } else if (tag_id == 0x080A && len >= 2 && len <= 128) {
            std::vector<uint8_t> mm(len);
            if (io.Read(abs_val, mm.data(), len)) {
                size_t nul = 0;
                while (nul < mm.size() && mm[nul] != 0) ++nul;
                info.exif.make = TrimAscii(std::string_view(reinterpret_cast<const char*>(mm.data()), nul));
                if (nul + 1 < mm.size()) {
                    info.exif.model = TrimAscii(std::string_view(reinterpret_cast<const char*>(mm.data() + nul + 1),
                                                                 mm.size() - (nul + 1)));
                }
            }
        }
    }
}

inline bool InspectCrw(ReadSession& io, const uint8_t* hdr16, RawContainerInfo& info) {
    if (io.file_size < 26) return false;
    const bool le = (hdr16[0] == 'I' && hdr16[1] == 'I');
    const bool be = (hdr16[0] == 'M' && hdr16[1] == 'M');
    if ((!le && !be) || std::memcmp(hdr16 + 6, "HEAPCCDR", 8) != 0) return false;
    const uint32_t hdr_len = U32(hdr16 + 2, le);
    if (hdr_len < 14 || hdr_len + 4 > io.file_size) return false;
    uint8_t root_b[4]{};
    if (!io.Read(io.file_size - 4, root_b, 4)) return false;
    const uint32_t root_rel = U32(root_b, le);
    uint32_t budget = kMaxCiffRecords;
    WalkCiffDir(io, le, uint64_t(hdr_len) + root_rel, hdr_len, io.file_size - 4, 0, budget, info);
    return true;
}

}  // namespace detail

// Formal orientation resolution for an embedded JPEG / preview buffer:
// 1. If the preview JPEG carries an explicit orientation != 1, honor it directly
//    (never compose / double-rotate with container orientation).
// 2. If container_orientation >= 5 (90/270 swap) while sensor & JPEG have opposite
//    landscape/portrait parity (sensor_w > sensor_h != jpeg_w > jpeg_h), the camera
//    already physically rotated the embedded preview -> return 1!
// 3. Otherwise apply container_orientation.
inline uint32_t ResolvePreviewOrientation(uint32_t sensor_w, uint32_t sensor_h, uint32_t container_orient,
                                          uint32_t jpeg_w, uint32_t jpeg_h, uint32_t jpeg_orient) noexcept {
    jpeg_orient = detail::ValidOrientation(jpeg_orient);
    container_orient = detail::ValidOrientation(container_orient);
    if (jpeg_orient != 1u) return jpeg_orient;
    if (container_orient == 1u) return 1u;
    if (container_orient >= 5u && sensor_w > 0 && sensor_h > 0 && sensor_w != sensor_h &&
        jpeg_w > 0 && jpeg_h > 0 && jpeg_w != jpeg_h &&
        ((sensor_w > sensor_h) != (jpeg_w > jpeg_h))) {
        return 1u;
    }
    return container_orient;
}

inline bool OrientedDimensions(const RawContainerInfo& info, uint32_t& out_w, uint32_t& out_h) noexcept {
    uint32_t w = info.sensor_width;
    uint32_t h = info.sensor_height;
    uint32_t orient = detail::ValidOrientation(info.orientation);
    if (w == 0 || h == 0) {
        const RawJpegCandidate* best = nullptr;
        for (const auto& j : info.jpegs) {
            if (!best || uint64_t(j.width) * j.height > uint64_t(best->width) * best->height) best = &j;
        }
        if (best) {
            w = best->width;
            h = best->height;
            if (orient == 1u) orient = detail::ValidOrientation(best->jpeg_orientation);
        } else if (!info.rgbs.empty()) {
            const RawRgbCandidate* br = &info.rgbs[0];
            for (const auto& r : info.rgbs) {
                if (uint64_t(r.width) * r.height > uint64_t(br->width) * br->height) br = &r;
            }
            w = br->width;
            h = br->height;
        }
    }
    if (w == 0 || h == 0) {
        out_w = 0;
        out_h = 0;
        return false;
    }
    if (orient >= 5u) std::swap(w, h);
    out_w = w;
    out_h = h;
    return true;
}

inline bool AspectMatches(uint32_t cw, uint32_t ch, uint32_t sw, uint32_t sh) noexcept {
    if (!cw || !ch || !sw || !sh) return true;
    const double rc = double(cw) / double(ch);
    const double rs = double(sw) / double(sh);
    const double ratio1 = rc / rs;
    const double ratio2 = rc * rs;  // accounts for pre-rotated preview (swapped axes)
    return (ratio1 >= 0.94 && ratio1 <= 1.06) || (ratio2 >= 0.94 && ratio2 <= 1.06);
}

struct SelectedPreview {
    enum class Type { None, Jpeg, Rgb8 } type = Type::None;
    size_t index = 0;
    bool has_fallback_jpeg = false;
    size_t fallback_jpeg_index = 0;
};

inline SelectedPreview SelectBestPreview(const RawContainerInfo& info, uint32_t requested_edge,
                                         bool allow_small_preview) noexcept {
    SelectedPreview sel;
    if (info.jpegs.empty() && info.rgbs.empty()) return sel;

    const uint32_t sensor_edge = (std::max)(info.sensor_width, info.sensor_height);
    const uint32_t min_quick_edge = (std::min)(requested_edge, 640u);
    const uint32_t min_grid_edge = (std::min)(requested_edge, 64u);

    auto quality_ok = [&](uint32_t edge) -> bool {
        if (allow_small_preview) return edge >= min_grid_edge;
        return edge >= min_quick_edge || (sensor_edge > 0 && uint64_t(edge) * 2u >= sensor_edge);
    };

    // Track largest aspect-matched / overall JPEG for last-resort Quick Look fallback.
    size_t best_fallback = 0;
    uint64_t best_fallback_area = 0;
    bool best_fallback_aspect = false;
    for (size_t i = 0; i < info.jpegs.size(); ++i) {
        const auto& j = info.jpegs[i];
        const bool match = AspectMatches(j.width, j.height, info.sensor_width, info.sensor_height);
        const uint64_t area = uint64_t(j.width) * j.height;
        if (best_fallback_area == 0 || (match && !best_fallback_aspect) ||
            (match == best_fallback_aspect && area > best_fallback_area)) {
            best_fallback = i;
            best_fallback_area = area;
            best_fallback_aspect = match;
        }
    }
    if (!info.jpegs.empty()) {
        sel.has_fallback_jpeg = true;
        sel.fallback_jpeg_index = best_fallback;
    }

    auto pick_jpeg = [&](bool require_aspect_match) -> bool {
        size_t best_ge = SIZE_MAX;
        uint32_t best_ge_edge = UINT32_MAX;
        uint32_t best_ge_len = UINT32_MAX;

        size_t best_lt = SIZE_MAX;
        uint32_t best_lt_edge = 0;

        for (size_t i = 0; i < info.jpegs.size(); ++i) {
            const auto& j = info.jpegs[i];
            if (require_aspect_match &&
                !AspectMatches(j.width, j.height, info.sensor_width, info.sensor_height)) {
                continue;
            }
            const uint32_t edge = (std::max)(j.width, j.height);
            if (!quality_ok(edge)) continue;
            if (edge >= requested_edge) {
                if (edge < best_ge_edge || (edge == best_ge_edge && j.length < best_ge_len)) {
                    best_ge = i;
                    best_ge_edge = edge;
                    best_ge_len = j.length;
                }
            } else {
                if (edge > best_lt_edge) {
                    best_lt = i;
                    best_lt_edge = edge;
                }
            }
        }
        if (best_ge != SIZE_MAX) {
            sel.type = SelectedPreview::Type::Jpeg;
            sel.index = best_ge;
            return true;
        }
        if (best_lt != SIZE_MAX) {
            sel.type = SelectedPreview::Type::Jpeg;
            sel.index = best_lt;
            return true;
        }
        return false;
    };

    if (pick_jpeg(true)) return sel;
    if (allow_small_preview && pick_jpeg(false)) return sel;

    size_t best_rgb = SIZE_MAX;
    uint32_t best_rgb_edge = 0;
    for (size_t i = 0; i < info.rgbs.size(); ++i) {
        const auto& r = info.rgbs[i];
        const uint32_t edge = (std::max)(r.width, r.height);
        if (!quality_ok(edge)) continue;
        if (best_rgb == SIZE_MAX || edge > best_rgb_edge) {
            best_rgb = i;
            best_rgb_edge = edge;
        }
    }
    if (best_rgb != SIZE_MAX) {
        sel.type = SelectedPreview::Type::Rgb8;
        sel.index = best_rgb;
    }
    return sel;
}

template <class ReadFn>
inline bool InspectRaw(uint64_t file_size, ReadFn&& read_fn, RawContainerInfo& out) {
    out = RawContainerInfo{};
    if (file_size < 16) return false;
    ReadAtFn wrapped = [&](uint64_t off, void* dst, size_t len) { return read_fn(off, dst, len); };
    detail::ReadSession io{file_size, wrapped, 0};

    uint8_t hdr[16]{};
    if (!io.Read(0, hdr, sizeof(hdr))) return false;

    if (detail::InspectCr3(io, hdr, out)) return true;
    if (detail::InspectRaf(io, hdr, out)) return true;
    if (detail::InspectCrw(io, hdr, out)) return true;
    if (detail::InspectTiffFamily(io, 0, file_size, out)) return true;
    return false;
}

inline bool InspectRawFile(const std::wstring& path, RawContainerInfo& out, uint64_t* bytes_read_out = nullptr) {
    out = RawContainerInfo{};
    Win32FileReader reader;
    if (!reader.Open(path)) return false;
    const bool ok = InspectRaw(reader.FileSize(),
                               [&](uint64_t off, void* dst, size_t len) { return reader.ReadAt(off, dst, len); },
                               out);
    if (bytes_read_out) *bytes_read_out = reader.BytesRead();
    return ok;
}

inline bool ProbeRawDimensionsFile(const std::wstring& path, uint32_t& out_w, uint32_t& out_h) {
    out_w = 0;
    out_h = 0;
    RawContainerInfo info;
    if (!InspectRawFile(path, info)) return false;
    return OrientedDimensions(info, out_w, out_h);
}

}  // namespace pulse::raw_container
