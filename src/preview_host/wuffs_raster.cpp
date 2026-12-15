#include "wuffs_raster.h"
#include "decode_budget.h"
#include <algorithm>
#include <cstring>

// Compile only the raster codecs and SVGZ decompressor we need. The generated
// implementation is private to this TU and has no CPU-specific instruction paths.
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__AVOID_CPU_ARCH
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BASE
#define WUFFS_CONFIG__MODULE__CRC32
#define WUFFS_CONFIG__MODULE__DEFLATE
#define WUFFS_CONFIG__MODULE__GZIP
#define WUFFS_CONFIG__MODULE__QOI
#define WUFFS_CONFIG__MODULE__TARGA
#define WUFFS_CONFIG__MODULE__WBMP
#define WUFFS_CONFIG__DST_PIXEL_FORMAT__ENABLE_ALLOWLIST
#define WUFFS_CONFIG__DST_PIXEL_FORMAT__ALLOW_BGRA_PREMUL
#pragma warning(push, 0)
#include "../../third_party/wuffs/wuffs-v0.4.c"
#pragma warning(pop)

namespace pulse::preview {
namespace {
template <class Decoder>
bool Frame(std::span<uint8_t> input, unsigned cap, std::vector<uint8_t>& pixels,
           unsigned& width, unsigned& height, unsigned& stride, unsigned& source_width, unsigned& source_height) {
    auto decoder = Decoder::alloc();
    if (!decoder) return false;
    auto src = wuffs_base__ptr_u8__reader(input.data(), input.size(), true);
    wuffs_base__image_config info{};
    if (!decoder->decode_image_config(&info, &src).is_ok()) return false;
    const unsigned w = info.pixcfg.width(), h = info.pixcfg.height();
    const uint64_t area = uint64_t(w) * h, work = decoder->workbuf_len().min_incl;
    if (!w || !h || w > 65535 || h > 65535 || area > 16'777'216 || work > (4u << 20)) return false;
    const unsigned edge = (std::max)(w, h), fit = (std::min)(cap, edge);
    const unsigned ow = (std::max)(1u, unsigned((uint64_t(w) * fit + edge / 2) / edge));
    const unsigned oh = (std::max)(1u, unsigned((uint64_t(h) * fit + edge / 2) / edge));
    RequireDecodeMemory(input.size() + work + area * 4 + uint64_t(ow) * oh * 8 + (4u << 20));
    std::vector<uint8_t> raw(size_t(area) * 4), scratch(static_cast<size_t>(work));
    info.pixcfg.set(WUFFS_BASE__PIXEL_FORMAT__BGRA_PREMUL, WUFFS_BASE__PIXEL_SUBSAMPLING__NONE, w, h);
    wuffs_base__pixel_buffer bitmap{};
    if (!bitmap.set_from_slice(&info.pixcfg, wuffs_base__make_slice_u8(raw.data(), raw.size())).is_ok() ||
        !decoder->decode_frame(&bitmap, &src, WUFFS_BASE__PIXEL_BLEND__SRC,
            wuffs_base__make_slice_u8(scratch.data(), scratch.size()), nullptr).is_ok()) return false;
    if (ow == w && oh == h) pixels.swap(raw);
    else {
        std::vector<uint8_t> scaled(size_t(ow) * oh * 4);
        // The full image already exists. Preserve thin features in a thumbnail
        // by averaging premultiplied channels, rather than dropping most samples.
        for (unsigned y = 0; y < oh; ++y) {
            const unsigned y0 = y * h / oh, y1 = (y + 1) * h / oh;
            for (unsigned x = 0; x < ow; ++x) {
                const unsigned x0 = x * w / ow, x1 = (x + 1) * w / ow;
                const unsigned n = (x1 - x0) * (y1 - y0);
                uint64_t sum[4]{};
                for (unsigned sy = y0; sy < y1; ++sy) {
                    const auto* p = raw.data() + (size_t(sy) * w + x0) * 4;
                    for (unsigned sx = x0; sx < x1; ++sx, p += 4)
                        for (unsigned c = 0; c < 4; ++c) sum[c] += p[c];
                }
                for (unsigned c = 0; c < 4; ++c)
                    scaled[(size_t(y) * ow + x) * 4 + c] = static_cast<uint8_t>((sum[c] + n / 2) / n);
            }
        }
        pixels.swap(scaled);
    }
    width = ow; height = oh; stride = ow * 4; source_width = w; source_height = h;
    return true;
}
}
bool DecodeGzip(std::span<uint8_t> input, size_t max_bytes, std::vector<uint8_t>& output) {
    output.clear();
    if (input.size() < 18 || input[0] != 0x1f || input[1] != 0x8b) return false;
    // ISIZE is only an allocation hint. Check the CRC, exact output length and
    // end of the single member, including when the actual expansion is larger.
    const auto* tail = input.data() + input.size() - 4;
    const size_t size = tail[0] | (uint32_t(tail[1]) << 8) | (uint32_t(tail[2]) << 16) | (uint32_t(tail[3]) << 24);
    if (!size || size > max_bytes) return false;
    auto decoder = wuffs_gzip__decoder::alloc();
    if (!decoder) return false;
    std::vector<uint8_t> bytes(size);
    auto src = wuffs_base__ptr_u8__reader(input.data(), input.size(), true);
    auto dst = wuffs_base__ptr_u8__writer(bytes.data(), bytes.size());
    uint8_t work[WUFFS_GZIP__DECODER_WORKBUF_LEN_MAX_INCL_WORST_CASE]{};
    if (!decoder->transform_io(&dst, &src, wuffs_base__make_slice_u8(work, sizeof(work))).is_ok() ||
        src.meta.ri != input.size() || dst.meta.wi != size) return false;
    output.swap(bytes);
    return true;
}

bool DecodeWuffsRaster(std::span<uint8_t> input, std::wstring_view ext, unsigned cap,
        std::vector<uint8_t>& pixels, unsigned& width, unsigned& height, unsigned& stride,
        unsigned& source_width, unsigned& source_height) {
    if (!cap || cap > ipc::kPreviewMaxPixelSize) return false;
    if (ext == L".qoi") {
        constexpr uint8_t end[] = {0, 0, 0, 0, 0, 0, 0, 1};
        if (input.size() < 22 || std::memcmp(input.data() + input.size() - 8, end, 8)) return false;
        return Frame<wuffs_qoi__decoder>(input, cap, pixels, width, height, stride, source_width, source_height);
    }
    if (ext == L".tga") return Frame<wuffs_targa__decoder>(input, cap, pixels, width, height, stride, source_width, source_height);
    if (ext == L".wbmp") return Frame<wuffs_wbmp__decoder>(input, cap, pixels, width, height, stride, source_width, source_height);
    return false;
}
}
