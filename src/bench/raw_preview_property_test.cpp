// raw_preview_property_test.cpp - Property-Based & End-to-End Verification for RAW Previews.
//
// Proves invariants across all 9 camera RAW container families, EXIF D4 orientation,
// 24MP latency bounds, zero-demosaic grid/card isolation, concurrent FILE_SHARE_DELETE,
// pack runner header bounds, adversarial fuzzing, and metadata/sizing parity.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../common/preview_extensions.h"
#include "../common/raw_container.h"
#include "../preview_host/pack_runner.h"
#include "../preview_host/preview_properties.h"
#include "../preview_host/raw_preview.h"
#include "preview_host_client.h"

#include <windows.h>
#include <objbase.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using namespace pulse;

namespace {

int g_checks = 0;
int g_failures = 0;

void Report(bool ok, const char* name, const std::string& detail = {}) {
    ++g_checks;
    if (ok) {
        std::printf("[PASS] %s\n", name);
    } else {
        ++g_failures;
        if (detail.empty()) std::printf("[FAIL] %s\n", name);
        else std::printf("[FAIL] %s: %s\n", name, detail.c_str());
    }
}

struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed) : state(seed) {}
    uint64_t NextU64() {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    uint32_t NextU32(uint32_t bound) {
        return bound ? static_cast<uint32_t>(NextU64() % bound) : 0u;
    }
};

double ElapsedMs(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

bool WriteFileBytes(const fs::path& p, const std::vector<uint8_t>& data) {
    std::ofstream f(p, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

// Encodes a 4-quadrant JPEG (TL=Red, TR=Green, BL=Blue, BR=White) using WIC.
bool MakeQuadrantJpeg(uint32_t w, uint32_t h, std::vector<uint8_t>& jpeg_out) {
    jpeg_out.clear();
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) {
        return false;
    }
    std::vector<uint8_t> bgr(size_t(w) * h * 3u);
    for (uint32_t y = 0; y < h; ++y) {
        const bool bot = (y >= h / 2);
        for (uint32_t x = 0; x < w; ++x) {
            const bool right = (x >= w / 2);
            uint8_t* px = &bgr[(size_t(y) * w + x) * 3u];
            if (!bot && !right) { px[0] = 10; px[1] = 10; px[2] = 245; }       // TL: Red
            else if (!bot && right) { px[0] = 10; px[1] = 245; px[2] = 10; }  // TR: Green
            else if (bot && !right) { px[0] = 245; px[1] = 10; px[2] = 10; }  // BL: Blue
            else { px[0] = 245; px[1] = 245; px[2] = 245; }                    // BR: White
        }
    }
    ComPtr<IWICBitmap> bmp;
    ComPtr<IStream> mem;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> opts;
    if (FAILED(factory->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat24bppBGR, w * 3u,
                                               static_cast<UINT>(bgr.size()), bgr.data(), &bmp)) ||
        FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) ||
        FAILED(enc->Initialize(mem.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, &opts))) {
        return false;
    }
    if (opts) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT q{};
        q.vt = VT_R4;
        q.fltVal = 0.92f;
        opts->Write(1, &opt, &q);
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->Initialize(opts.Get())) || FAILED(frame->SetSize(w, h)) ||
        FAILED(frame->SetPixelFormat(&fmt)) || FAILED(frame->WriteSource(bmp.Get(), nullptr)) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit())) {
        return false;
    }
    STATSTG st{};
    HGLOBAL hg = nullptr;
    if (FAILED(mem->Stat(&st, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(mem.Get(), &hg))) return false;
    const auto* ptr = static_cast<const uint8_t*>(GlobalLock(hg));
    if (!ptr) return false;
    jpeg_out.assign(ptr, ptr + static_cast<size_t>(st.cbSize.QuadPart));
    GlobalUnlock(hg);
    return !jpeg_out.empty();
}

// Tiny byte builder for TIFF / BMFF / CIFF test containers.
struct Bin {
    std::vector<uint8_t> b;
    bool le = true;

    void PushU8(uint8_t v) { b.push_back(v); }
    void PushU16(uint16_t v) {
        if (le) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
        else { b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v)); }
    }
    void PushU32(uint32_t v) {
        if (le) {
            b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8));
            b.push_back(uint8_t(v >> 16)); b.push_back(uint8_t(v >> 24));
        } else {
            b.push_back(uint8_t(v >> 24)); b.push_back(uint8_t(v >> 16));
            b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v));
        }
    }
    void PatchU32(size_t at, uint32_t v) {
        if (le) {
            b[at] = uint8_t(v); b[at + 1] = uint8_t(v >> 8);
            b[at + 2] = uint8_t(v >> 16); b[at + 3] = uint8_t(v >> 24);
        } else {
            b[at] = uint8_t(v >> 24); b[at + 1] = uint8_t(v >> 16);
            b[at + 2] = uint8_t(v >> 8); b[at + 3] = uint8_t(v);
        }
    }
    void PushBytes(const void* p, size_t n) {
        const auto* u = static_cast<const uint8_t*>(p);
        b.insert(b.end(), u, u + n);
    }
    void PushStr(std::string_view s) { PushBytes(s.data(), s.size()); }
    void Align2() { if (b.size() & 1u) b.push_back(0); }
};

struct IfdTagSpec {
    uint16_t tag;
    uint16_t type;
    uint32_t count;
    std::vector<uint8_t> data;
};

IfdTagSpec TagU16(uint16_t tag, bool le, std::initializer_list<uint16_t> vals) {
    Bin d{ {}, le };
    for (uint16_t v : vals) d.PushU16(v);
    return {tag, 3, static_cast<uint32_t>(vals.size()), std::move(d.b)};
}
IfdTagSpec TagU32(uint16_t tag, bool le, std::initializer_list<uint32_t> vals) {
    Bin d{ {}, le };
    for (uint32_t v : vals) d.PushU32(v);
    return {tag, 4, static_cast<uint32_t>(vals.size()), std::move(d.b)};
}
IfdTagSpec TagRat(uint16_t tag, bool le, uint32_t num, uint32_t den) {
    Bin d{ {}, le };
    d.PushU32(num);
    d.PushU32(den);
    return {tag, 5, 1, std::move(d.b)};
}
IfdTagSpec TagStr(uint16_t tag, std::string_view s) {
    std::vector<uint8_t> d(s.begin(), s.end());
    d.push_back(0);
    return {tag, 2, static_cast<uint32_t>(d.size()), std::move(d)};
}

// Writes an IFD at `out.b.size()` returning its next-IFD patch offset, resolving
// out-of-line data immediately after the IFD.
size_t EmitIfd(Bin& out, uint64_t base_offset, std::vector<IfdTagSpec> specs) {
    std::sort(specs.begin(), specs.end(), [](const auto& a, const auto& b) { return a.tag < b.tag; });
    const size_t start = out.b.size();
    out.PushU16(static_cast<uint16_t>(specs.size()));
    std::vector<size_t> patch_locs(specs.size(), SIZE_MAX);
    for (size_t i = 0; i < specs.size(); ++i) {
        out.PushU16(specs[i].tag);
        out.PushU16(specs[i].type);
        out.PushU32(specs[i].count);
        if (specs[i].data.size() <= 4) {
            out.PushBytes(specs[i].data.data(), specs[i].data.size());
            for (size_t k = specs[i].data.size(); k < 4; ++k) out.PushU8(0);
        } else {
            patch_locs[i] = out.b.size();
            out.PushU32(0);
        }
    }
    const size_t next_ifd_patch = out.b.size();
    out.PushU32(0);
    for (size_t i = 0; i < specs.size(); ++i) {
        if (patch_locs[i] == SIZE_MAX) continue;
        out.Align2();
        const uint32_t rel = static_cast<uint32_t>(out.b.size() - base_offset);
        out.PatchU32(patch_locs[i], rel);
        out.PushBytes(specs[i].data.data(), specs[i].data.size());
    }
    (void)start;
    return next_ifd_patch;
}

// Builds a synthetic DNG with IFD0 (sensor w x h, orient, EXIF) + IFD1 (embedded JPEG) + optional raw payload.
std::vector<uint8_t> BuildSyntheticDng(uint32_t sensor_w, uint32_t sensor_h, uint32_t orient,
                                       const std::vector<uint8_t>& jpeg, size_t raw_payload_bytes,
                                       bool le = true, bool with_exif = true,
                                       bool uncompressed_bayer = true) {
    Bin out{ {}, le };
    if (le) { out.PushU8('I'); out.PushU8('I'); }
    else { out.PushU8('M'); out.PushU8('M'); }
    out.PushU16(42);
    out.PushU32(8);

    std::vector<IfdTagSpec> ifd0;
    ifd0.push_back(TagU32(0x00FE, le, {0}));
    ifd0.push_back(TagU32(0x0100, le, {sensor_w}));
    ifd0.push_back(TagU32(0x0101, le, {sensor_h}));
    ifd0.push_back(TagU16(0x0102, le, {16}));
    ifd0.push_back(TagU16(0x0103, le, {1}));
    ifd0.push_back(TagU16(0x0106, le, {32803}));
    ifd0.push_back(TagU32(0x0111, le, {0}));  // StripOffsets patched later
    ifd0.push_back(TagU16(0x0112, le, {static_cast<uint16_t>(orient)}));
    ifd0.push_back(TagU16(0x0115, le, {1}));
    ifd0.push_back(TagU32(0x0117, le, {static_cast<uint32_t>(raw_payload_bytes)}));
    ifd0.push_back(TagU16(0x011C, le, {1}));
    ifd0.push_back(TagU16(0x828D, le, {2, 2}));
    {
        std::vector<uint8_t> pat = {0, 1, 1, 2};
        ifd0.push_back({0x828E, 1, 4, pat});
    }
    ifd0.push_back({0xC612, 1, 4, {1, 4, 0, 0}});
    ifd0.push_back({0xC613, 1, 4, {1, 1, 0, 0}});
    ifd0.push_back(TagStr(0xC614, "Pulse RawCam"));
    ifd0.push_back({0xC616, 1, 3, {0, 1, 2}});
    ifd0.push_back(TagU16(0xC617, le, {1}));
    ifd0.push_back(TagU16(0xC61A, le, {0}));
    ifd0.push_back(TagU32(0xC61D, le, {65535}));
    if (with_exif) {
        ifd0.push_back(TagStr(0x010F, "Leica"));
        ifd0.push_back(TagStr(0x0110, "M11"));
        ifd0.push_back(TagU32(0x8769, le, {0}));  // ExifIFD patched below
    }
    std::sort(ifd0.begin(), ifd0.end(), [](const auto& a, const auto& b) { return a.tag < b.tag; });

    // Record positions of StripOffsets and ExifIFD manually by reserving then scanning IFD0.
    const size_t ifd0_start = out.b.size();
    const size_t next0 = EmitIfd(out, 0, ifd0);
    auto find_val_offset = [&](size_t start_off, uint16_t target_tag) -> size_t {
        const uint16_t cnt = le ? (out.b[start_off] | (uint16_t(out.b[start_off + 1]) << 8))
                                : ((uint16_t(out.b[start_off]) << 8) | out.b[start_off + 1]);
        for (uint16_t i = 0; i < cnt; ++i) {
            const size_t e = start_off + 2 + size_t(i) * 12;
            const uint16_t t = le ? (out.b[e] | (uint16_t(out.b[e + 1]) << 8))
                                  : ((uint16_t(out.b[e]) << 8) | out.b[e + 1]);
            if (t == target_tag) return e + 8;
        }
        return SIZE_MAX;
    };

    if (with_exif) {
        out.Align2();
        const uint32_t exif_off = static_cast<uint32_t>(out.b.size());
        out.PatchU32(find_val_offset(ifd0_start, 0x8769), exif_off);
        std::vector<IfdTagSpec> exif = {
            TagRat(0x829A, le, 1, 250),
            TagRat(0x829D, le, 28, 10),
            TagU16(0x8827, le, {200}),
            TagStr(0x9003, "2026:12:06 14:30:05"),
            TagRat(0x920A, le, 50, 1),
            TagStr(0xA434, "Summilux-M 50mm f/1.4"),
        };
        EmitIfd(out, 0, std::move(exif));
    }

    if (!jpeg.empty()) {
        out.Align2();
        const uint32_t ifd1_off = static_cast<uint32_t>(out.b.size());
        out.PatchU32(next0, ifd1_off);
        const size_t ifd1_start = out.b.size();
        std::vector<IfdTagSpec> ifd1 = {
            TagU32(0x00FE, le, {1}),
            TagU16(0x0103, le, {7}),
            TagU32(0x0201, le, {0}),
            TagU32(0x0202, le, {static_cast<uint32_t>(jpeg.size())}),
        };
        EmitIfd(out, 0, std::move(ifd1));
        out.Align2();
        const uint32_t jpg_off = static_cast<uint32_t>(out.b.size());
        out.PatchU32(find_val_offset(ifd1_start, 0x0201), jpg_off);
        out.PushBytes(jpeg.data(), jpeg.size());
    }

    out.Align2();
    const uint32_t raw_off = static_cast<uint32_t>(out.b.size());
    out.PatchU32(find_val_offset(ifd0_start, 0x0111), raw_off);
    if (raw_payload_bytes > 0) {
        if (uncompressed_bayer) {
            out.b.resize(out.b.size() + raw_payload_bytes, 0x3A);
        }
    }
    return out.b;
}

std::vector<uint8_t> WrapBmffBox(std::string_view type, const std::vector<uint8_t>& payload) {
    Bin out{ {}, false };
    out.PushU32(static_cast<uint32_t>(8 + payload.size()));
    out.PushStr(type);
    out.PushBytes(payload.data(), payload.size());
    return out.b;
}

std::vector<uint8_t> BuildSyntheticCr3(const std::vector<uint8_t>& jpeg, uint32_t w, uint32_t h,
                                       uint32_t orient) {
    Bin ftyp{ {}, false };
    ftyp.PushStr("crx ");
    ftyp.PushU32(0);
    ftyp.PushStr("crx ");
    ftyp.PushStr("isom");
    const auto ftyp_box = WrapBmffBox("ftyp", ftyp.b);

    // Embedded CMT1 & CMT2 TIFFs inside Canon meta UUID
    Bin cmt1_tiff{ {}, true };
    cmt1_tiff.PushStr("II"); cmt1_tiff.PushU16(42); cmt1_tiff.PushU32(8);
    EmitIfd(cmt1_tiff, 0, {
        TagStr(0x010F, "Canon"),
        TagStr(0x0110, "Canon EOS R5"),
        TagU16(0x0112, true, {static_cast<uint16_t>(orient)}),
        TagStr(0x0132, "2026:12:06 16:00:00"),
    });
    Bin cmt2_tiff{ {}, true };
    cmt2_tiff.PushStr("II"); cmt2_tiff.PushU16(42); cmt2_tiff.PushU32(8);
    EmitIfd(cmt2_tiff, 0, {
        TagRat(0x829A, true, 1, 500),
        TagRat(0x829D, true, 40, 10),
        TagU16(0x8827, true, {400}),
        TagRat(0x920A, true, 85, 1),
        TagU32(0xA002, true, {w}),
        TagU32(0xA003, true, {h}),
        TagStr(0xA434, "RF85mm F1.2 L USM"),
    });

    static constexpr uint8_t kUuidMeta[16] = {0x85,0xc0,0xb6,0x87,0x82,0x0f,0x11,0xe0,0x81,0x11,0xf4,0xce,0x46,0x2b,0x6a,0x48};
    static constexpr uint8_t kUuidPrvw[16] = {0xea,0xf4,0x2b,0x5e,0x1c,0x98,0x4b,0x88,0xb9,0xfb,0xb7,0xdc,0x40,0x6e,0x4d,0x16};

    Bin meta_payload{ {}, false };
    meta_payload.PushBytes(kUuidMeta, 16);
    const auto b1 = WrapBmffBox("CMT1", cmt1_tiff.b);
    const auto b2 = WrapBmffBox("CMT2", cmt2_tiff.b);
    meta_payload.PushBytes(b1.data(), b1.size());
    meta_payload.PushBytes(b2.data(), b2.size());
    const auto meta_uuid = WrapBmffBox("uuid", meta_payload.b);

    Bin prvw_inner{ {}, false };
    for (int i = 0; i < 16; ++i) prvw_inner.PushU8(0);  // PRVW header bytes before JPEG
    prvw_inner.PushBytes(jpeg.data(), jpeg.size());
    const auto prvw_box = WrapBmffBox("PRVW", prvw_inner.b);

    Bin prvw_uuid_payload{ {}, false };
    prvw_uuid_payload.PushBytes(kUuidPrvw, 16);
    for (int i = 0; i < 8; ++i) prvw_uuid_payload.PushU8(0);
    prvw_uuid_payload.PushBytes(prvw_box.data(), prvw_box.size());
    const auto prvw_uuid = WrapBmffBox("uuid", prvw_uuid_payload.b);

    Bin out{ {}, false };
    out.PushBytes(ftyp_box.data(), ftyp_box.size());
    out.PushBytes(meta_uuid.data(), meta_uuid.size());
    out.PushBytes(prvw_uuid.data(), prvw_uuid.size());
    const auto dummy_mdat = WrapBmffBox("mdat", std::vector<uint8_t>(4096, 0xAA));
    out.PushBytes(dummy_mdat.data(), dummy_mdat.size());
    return out.b;
}

std::vector<uint8_t> BuildSyntheticRaf(const std::vector<uint8_t>& jpeg) {
    Bin out{ {}, false };
    out.PushStr("FUJIFILMCCD-RAW ");
    out.PushStr("0201");
    out.PushStr("FF123456");
    out.PushStr("X-T5");
    while (out.b.size() < 160) out.PushU8(0);
    out.PatchU32(84, 160);
    out.PatchU32(88, static_cast<uint32_t>(jpeg.size()));
    out.PushBytes(jpeg.data(), jpeg.size());
    out.b.resize(out.b.size() + 4096, 0);
    return out.b;
}

// Verify quadrant corner colors after EXIF D4 transform:
// Original quadrant layout: TL=Red(0), TR=Green(1), BL=Blue(2), BR=White(3).
enum class QColor { Red, Green, Blue, White };
QColor ClassifyPixel(const uint8_t* bgra) {
    const uint8_t b = bgra[0], g = bgra[1], r = bgra[2];
    if (r > 170 && g > 170 && b > 170) return QColor::White;
    if (r > g + 80 && r > b + 80) return QColor::Red;
    if (g > r + 80 && g > b + 80) return QColor::Green;
    return QColor::Blue;
}
std::array<QColor, 4> ExpectedCorners(uint32_t orient) {
    // Returns {TL, TR, BL, BR} after applying EXIF orientation 1..8 cleanly.
    // Note: in preview_decoders.cpp:
    //   5 -> Rotate90 CW then FlipHorizontal (transpose across main diagonal)
    //   6 -> Rotate90 CW
    //   7 -> Rotate90 CW then FlipVertical (transpose across anti-diagonal)
    //   8 -> Rotate270 CW
    switch (orient) {
    case 2: return {QColor::Green, QColor::Red, QColor::White, QColor::Blue};
    case 3: return {QColor::White, QColor::Blue, QColor::Green, QColor::Red};
    case 4: return {QColor::Blue, QColor::White, QColor::Red, QColor::Green};
    case 5: return {QColor::Red, QColor::Blue, QColor::Green, QColor::White};
    case 6: return {QColor::Blue, QColor::Red, QColor::White, QColor::Green};
    case 7: return {QColor::White, QColor::Green, QColor::Blue, QColor::Red};
    case 8: return {QColor::Green, QColor::White, QColor::Red, QColor::Blue};
    default: return {QColor::Red, QColor::Green, QColor::Blue, QColor::White};
    }
}

class MockPropertyStore final : public IPropertyStore {
public:
    std::vector<PROPERTYKEY> asked;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** obj) override {
        if (!obj) return E_POINTER;
        *obj = nullptr;
        if (id != IID_IUnknown && id != IID_IPropertyStore) return E_NOINTERFACE;
        *obj = static_cast<IPropertyStore*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* c) override { if (!c) return E_POINTER; *c = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAt(DWORD, PROPERTYKEY*) override { return E_INVALIDARG; }
    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY, REFPROPVARIANT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* val) override {
        if (!val) return E_POINTER;
        PropVariantInit(val);
        asked.push_back(key);
        return S_OK;
    }
    bool Asked(REFPROPERTYKEY key) const {
        return std::any_of(asked.begin(), asked.end(),
                           [&](const PROPERTYKEY& k) { return IsEqualPropertyKey(k, key) != 0; });
    }
};

}  // namespace

int wmain() {
    SetConsoleOutputCP(CP_UTF8);
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Report(SUCCEEDED(com_hr), "P0: COM initialized");

    const fs::path work = fs::absolute(L"bench_data") / (L"raw-prop-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(work);
    SplitMix64 rng(0x52415750524F5053ULL);

    // Prepare reusable 640x480 quadrant JPEG and 3000x2000 quadrant JPEG
    std::vector<uint8_t> jpg_quad, jpg_3k;
    Report(MakeQuadrantJpeg(640, 480, jpg_quad) && MakeQuadrantJpeg(3000, 2000, jpg_3k),
           "P0: encoded synthetic quadrant & 3000x2000 JPEGs via WIC");

    // Isolate LOCALAPPDATA to an empty directory so RawPack is NOT used unless explicitly tested
    wchar_t prev_localappdata[32768]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", prev_localappdata, ARRAYSIZE(prev_localappdata));
    const fs::path empty_profile = work / L"empty_profile";
    fs::create_directories(empty_profile);
    SetEnvironmentVariableW(L"LOCALAPPDATA", empty_profile.c_str());

    // -------------------------------------------------------------------------
    // P1: Orientation Invariance (algebra + end-to-end 1..8 pixel corners)
    // -------------------------------------------------------------------------
    {
        bool algebra_ok = true;
        for (uint32_t i = 0; i < 1000; ++i) {
            const uint32_t sw = 4000u + rng.NextU32(4000u);
            const uint32_t sh = 2000u + rng.NextU32(1800u);  // sw > sh
            const uint32_t co = rng.NextU32(10u);
            const uint32_t jo = rng.NextU32(10u);
            const bool prerot = rng.NextU32(2u) == 1u;
            const uint32_t jw = prerot ? 1080u : 1620u;
            const uint32_t jh = prerot ? 1620u : 1080u;
            const uint32_t eff = raw_container::ResolvePreviewOrientation(sw, sh, co, jw, jh, jo);
            if (eff < 1u || eff > 8u) algebra_ok = false;
            const uint32_t norm_jo = (jo >= 1u && jo <= 8u) ? jo : 1u;
            const uint32_t norm_co = (co >= 1u && co <= 8u) ? co : 1u;
            if (norm_jo != 1u && eff != norm_jo) algebra_ok = false;
            if (norm_jo == 1u && norm_co >= 5u && prerot && eff != 1u) algebra_ok = false;
            if (norm_jo == 1u && !(norm_co >= 5u && prerot) && eff != norm_co) algebra_ok = false;
        }
        Report(algebra_ok, "P1a: ResolvePreviewOrientation invariant across 1000 randomized inputs");

        pulse_test::Host host;
        bool corners_ok = host.Start();
        for (uint32_t orient = 1; orient <= 8 && corners_ok; ++orient) {
            const fs::path p = work / (L"orient_" + std::to_wstring(orient) + L".dng");
            const auto dng = BuildSyntheticDng(640, 480, orient, jpg_quad, 1024);
            if (!WriteFileBytes(p, dng)) { corners_ok = false; break; }
            pulse_test::Result res;
            if (!host.Request(p.wstring(), res, MAXDWORD, 512, ipc::PreviewRequestKind::Content,
                              ipc::kPreviewRequestFlagRichText) ||
                res.response.kind != ipc::PreviewContentKind::Bitmap || res.pixels.empty()) {
                corners_ok = false;
                break;
            }
            const UINT w = res.response.width, h = res.response.height, stride = res.response.stride;
            if (orient >= 5u && (h <= w || res.response.source_width != 480 || res.response.source_height != 640)) {
                corners_ok = false;
                break;
            }
            if (orient < 5u && (w <= h || res.response.source_width != 640 || res.response.source_height != 480)) {
                corners_ok = false;
                break;
            }
            auto sample = [&](double fx, double fy) -> QColor {
                const UINT sx = std::clamp<UINT>(static_cast<UINT>(w * fx), 0, w - 1);
                const UINT sy = std::clamp<UINT>(static_cast<UINT>(h * fy), 0, h - 1);
                return ClassifyPixel(&res.pixels[size_t(sy) * stride + size_t(sx) * 4u]);
            };
            const auto exp = ExpectedCorners(orient);
            if (sample(0.15, 0.15) != exp[0] || sample(0.85, 0.15) != exp[1] ||
                sample(0.15, 0.85) != exp[2] || sample(0.85, 0.85) != exp[3]) {
                std::printf("  orient=%u pixel mismatch w=%u h=%u got=[%d,%d,%d,%d] exp=[%d,%d,%d,%d]\n",
                            orient, w, h,
                            int(sample(0.15, 0.15)), int(sample(0.85, 0.15)),
                            int(sample(0.15, 0.85)), int(sample(0.85, 0.85)),
                            int(exp[0]), int(exp[1]), int(exp[2]), int(exp[3]));
                corners_ok = false;
            }
        }
        Report(corners_ok, "P1b: D4 EXIF orientations 1..8 transform corners & source_dims cleanly end-to-end");
    }

    // -------------------------------------------------------------------------
    // P2: 24MP Portrait DNG Quick Look & Grid Latency Bound
    // -------------------------------------------------------------------------
    {
        const fs::path dng_rot = work / L"bench_24mp_portrait.dng";
        const auto dng = BuildSyntheticDng(6000, 4000, 6, jpg_3k, 48u * 1024u * 1024u);
        Report(WriteFileBytes(dng_rot, dng), "P2a: wrote 48MB 24MP portrait DNG fixture");

        pulse_test::Host host;
        bool started = host.Start();
        pulse_test::Result warm, ql, grid;
        // Warm COM/WIC once on tiny request
        host.Request((work / L"orient_1.dng").wstring(), warm, MAXDWORD, 256,
                     ipc::PreviewRequestKind::Content, ipc::kPreviewRequestFlagGrid);

        const auto t_ql = std::chrono::steady_clock::now();
        const bool ok_ql = started && host.Request(dng_rot.wstring(), ql, MAXDWORD, 2048,
                                                   ipc::PreviewRequestKind::Content,
                                                   ipc::kPreviewRequestFlagRichText);
        const double ms_ql = ElapsedMs(t_ql);

        const auto t_grid = std::chrono::steady_clock::now();
        const bool ok_grid = started && host.Request(dng_rot.wstring(), grid, MAXDWORD, 256,
                                                     ipc::PreviewRequestKind::Content,
                                                     ipc::kPreviewRequestFlagGrid);
        const double ms_grid = ElapsedMs(t_grid);

        std::printf("  [METRIC] 24MP Portrait DNG: QuickLook 2048px = %.2f ms (%ux%u, src=%ux%u), Grid 256px = %.2f ms (%ux%u)\n",
                    ms_ql, ql.response.width, ql.response.height, ql.response.source_width, ql.response.source_height,
                    ms_grid, grid.response.width, grid.response.height);

        Report(ok_ql && ql.response.kind == ipc::PreviewContentKind::Bitmap &&
                   ql.response.height == 2048 && ql.response.width >= 1360 && ql.response.width <= 1370 &&
                   ql.response.source_width == 4000 && ql.response.source_height == 6000 && ms_ql < 150.0,
               "P2b: 24MP portrait DNG Quick Look decodes upright in <150ms");
        Report(ok_grid && grid.response.kind == ipc::PreviewContentKind::Bitmap &&
                   grid.response.height == 256 && grid.response.width >= 169 && grid.response.width <= 173 &&
                   ms_grid < 50.0,
               "P2c: 24MP portrait DNG Grid decodes upright in <50ms");
    }

    // -------------------------------------------------------------------------
    // P3: Zero-Demosaic Grid & Card Invariant + Bounded I/O
    // -------------------------------------------------------------------------
    {
        const fs::path dng_rot = work / L"bench_24mp_portrait.dng";
        raw_container::RawContainerInfo info;
        uint64_t bytes_read = 0;
        const bool inspected = raw_container::InspectRawFile(dng_rot.wstring(), info, &bytes_read);
        Report(inspected && !info.jpegs.empty() && bytes_read < (2ull << 20),
               "P3a: 24MP RAW header inspection reads < 2MB instead of 48MB");

        // Large sensor DNG with NO embedded preview: Grid & Card must NOT full-demosaic!
        const fs::path dng_noprev = work / L"no_preview_sensor.dng";
        const auto raw_noprev = BuildSyntheticDng(4000, 3000, 1, {}, 24u * 1024u * 1024u);
        WriteFileBytes(dng_noprev, raw_noprev);

        pulse_test::Host host;
        bool ok_host = host.Start();
        pulse_test::Result grid_r, card_r;
        const bool req_g = ok_host && host.Request(dng_noprev.wstring(), grid_r, MAXDWORD, 256,
                                                   ipc::PreviewRequestKind::Content,
                                                   ipc::kPreviewRequestFlagGrid);
        const bool req_c = ok_host && host.Request(dng_noprev.wstring(), card_r, MAXDWORD, 512,
                                                   ipc::PreviewRequestKind::Content,
                                                   ipc::kPreviewRequestFlagCard | ipc::kPreviewRequestFlagRichText);
        Report(req_g && grid_r.response.kind != ipc::PreviewContentKind::Bitmap &&
                   req_c && card_r.response.kind != ipc::PreviewContentKind::Bitmap,
               "P3b: preview-less RAW in Grid or Card mode never triggers full WIC sensor demosaic");
    }

    // -------------------------------------------------------------------------
    // P4: Concurrent FILE_SHARE_DELETE Concurrency Invariant (0b6ea5e)
    // -------------------------------------------------------------------------
    {
        const fs::path target = work / L"share_delete_test.dng";
        WriteFileBytes(target, BuildSyntheticDng(640, 480, 1, jpg_quad, 1024));
        raw_container::Win32FileReader reader;
        bool opened = reader.Open(target.wstring());
        HANDLE del_h = CreateFileW(target.wstring().c_str(), DELETE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool del_ok = (del_h != INVALID_HANDLE_VALUE);
        if (del_ok) CloseHandle(del_h);
        reader.Close();
        Report(opened && del_ok, "P4: concurrent DELETE handle succeeds while Win32FileReader holds RAW open");
    }

    // -------------------------------------------------------------------------
    // P5: PackRunner FrameHeader Bounds Invariant (5000 trials)
    // -------------------------------------------------------------------------
    {
        bool ok = true;
        for (int i = 0; i < 5000 && ok; ++i) {
            imgpack::FrameHeader h{};
            h.magic = (rng.NextU32(8) == 0) ? 0x12345678u : imgpack::kMagic;
            h.version = (rng.NextU32(8) == 0) ? 99u : imgpack::kVersion;
            const UINT cap = rng.NextU32(16000u);
            h.width = rng.NextU32(12000u);
            h.height = rng.NextU32(12000u);
            h.stride = (rng.NextU32(5) == 0) ? (h.width * 4u + 4u) : (h.width * 4u);
            h.source_width = rng.NextU32(30000u);
            h.source_height = rng.NextU32(30000u);
            const bool req_src = (i & 1) != 0;
            const bool got = preview::pack_runner::ValidPackHeader(h, cap, req_src);
            const UINT limit = (std::min)(cap ? cap : imgpack::kMaxCap, imgpack::kMaxCap);
            const bool expected = h.magic == imgpack::kMagic && h.version == imgpack::kVersion &&
                h.width > 0 && h.height > 0 && h.width <= limit && h.height <= limit &&
                h.stride == h.width * 4u &&
                (!req_src || (h.source_width > 0 && h.source_height > 0)) &&
                (uint64_t(h.source_width) * h.source_height <= imgpack::kMaxSourcePixels);
            if (got != expected) ok = false;
        }
        Report(ok, "P5: ValidPackHeader enforces magic, cap<=kMaxCap, stride, and kMaxSourcePixels (5000 trials)");
    }

    // -------------------------------------------------------------------------
    // P6: Best Preview Selection Monotonicity & Lossless SOF3 Rejection
    // -------------------------------------------------------------------------
    {
        bool ok = true;
        // Inject a SOF3 (Lossless JPEG) Bayer strip alongside a real SOF0 preview into CR2-like container
        Bin cr2{ {}, true };
        cr2.PushStr("II"); cr2.PushU16(42); cr2.PushU32(8);
        const size_t ifd0_s = cr2.b.size();
        const size_t next0 = EmitIfd(cr2, 0, {
            TagU32(0x0100, true, {6000}), TagU32(0x0101, true, {4000}),
            TagU16(0x0103, true, {7}), TagU32(0x0111, true, {0}),
            TagU32(0x0117, true, {static_cast<uint32_t>(jpg_quad.size())}),
        });
        const uint32_t sub_off = static_cast<uint32_t>(cr2.b.size());
        cr2.PatchU32(next0, sub_off);
        std::vector<uint8_t> sof3_fake = {0xFF, 0xD8, 0xFF, 0xC3, 0x00, 0x0B, 14, 0x0F, 0xA0, 0x17, 0x70, 0x01};
        sof3_fake.resize(128, 0);
        const size_t ifd1_s = cr2.b.size();
        EmitIfd(cr2, 0, {
            TagU32(0x0100, true, {6000}), TagU32(0x0101, true, {4000}),
            TagU16(0x0103, true, {7}), TagU16(0x0106, true, {32803}),
            TagU32(0x0111, true, {0}), TagU32(0x0117, true, {static_cast<uint32_t>(sof3_fake.size())}),
        });
        auto patch_tag = [&](size_t s, uint16_t tag, uint32_t val) {
            const uint16_t cnt = cr2.b[s] | (uint16_t(cr2.b[s + 1]) << 8);
            for (uint16_t i = 0; i < cnt; ++i) {
                const size_t e = s + 2 + size_t(i) * 12;
                if ((cr2.b[e] | (uint16_t(cr2.b[e + 1]) << 8)) == tag) { cr2.PatchU32(e + 8, val); break; }
            }
        };
        const uint32_t p0 = static_cast<uint32_t>(cr2.b.size());
        patch_tag(ifd0_s, 0x0111, p0);
        cr2.PushBytes(jpg_quad.data(), jpg_quad.size());
        const uint32_t p1 = static_cast<uint32_t>(cr2.b.size());
        patch_tag(ifd1_s, 0x0111, p1);
        cr2.PushBytes(sof3_fake.data(), sof3_fake.size());

        raw_container::RawContainerInfo cr2_info;
        const bool cr2_ok = raw_container::InspectRaw(
            cr2.b.size(),
            [&](uint64_t o, void* d, size_t n) { std::memcpy(d, cr2.b.data() + o, n); return true; },
            cr2_info);
        if (!cr2_ok || cr2_info.jpegs.size() != 1 || cr2_info.jpegs[0].width != 640) ok = false;

        // Randomized selection monotonicity across 1000 trials
        for (int t = 0; t < 1000 && ok; ++t) {
            raw_container::RawContainerInfo ci;
            ci.sensor_width = 6000;
            ci.sensor_height = 4000;
            ci.jpegs.push_back({100, 8000, 160, 120, 1, true, false, false});
            ci.jpegs.push_back({9000, 60000, 640, 427, 1, true, false, false});
            ci.jpegs.push_back({80000, 180000, 1620, 1080, 1, true, false, false});
            ci.jpegs.push_back({300000, 900000, 6000, 4000, 1, false, false, false});
            const uint32_t cap = std::array<uint32_t, 5>{128, 256, 512, 1024, 2048}[rng.NextU32(5)];
            const bool allow_small = rng.NextU32(2) == 1;
            const auto sel = raw_container::SelectBestPreview(ci, cap, allow_small);
            if (sel.type != raw_container::SelectedPreview::Type::Jpeg) { ok = false; break; }
            const uint32_t picked_edge = ci.jpegs[sel.index].width;
            if (cap <= 640 && picked_edge != 640) ok = false;
            else if (cap > 640 && cap <= 1620 && picked_edge != 1620) ok = false;
            else if (cap > 1620 && picked_edge != 6000) ok = false;

            // Quality floor for Quick Look rejects isolated 160x120 EXIF thumbnail
            raw_container::RawContainerInfo tiny_only;
            tiny_only.sensor_width = 4800; tiny_only.sensor_height = 3600;
            tiny_only.jpegs.push_back({100, 8000, 160, 120, 1, true, false, false});
            const auto sel_ql = raw_container::SelectBestPreview(tiny_only, 2048, false);
            const auto sel_grid = raw_container::SelectBestPreview(tiny_only, 128, true);
            if (sel_ql.type != raw_container::SelectedPreview::Type::None || !sel_ql.has_fallback_jpeg) ok = false;
            if (sel_grid.type != raw_container::SelectedPreview::Type::Jpeg) ok = false;
        }
        Report(ok, "P6: Best preview selection picks smallest>=cap, rejects SOF3 Bayer & 160px QuickLook floor (1000 trials)");
    }

    // -------------------------------------------------------------------------
    // P7: All 9 RAW Container Families Round-Trip
    // -------------------------------------------------------------------------
    {
        bool all_ok = true;
        auto inspect_vec = [&](const std::vector<uint8_t>& buf, raw_container::RawContainerInfo& out) {
            return raw_container::InspectRaw(buf.size(),
                [&](uint64_t off, void* dst, size_t len) {
                    if (off + len > buf.size()) return false;
                    std::memcpy(dst, buf.data() + off, len);
                    return true;
                }, out);
        };

        // 1. CR3 (Orient=6)
        {
            const auto cr3 = BuildSyntheticCr3(jpg_quad, 8192, 5464, 6);
            raw_container::RawContainerInfo ci;
            uint32_t ow = 0, oh = 0;
            const bool hit = inspect_vec(cr3, ci) && !ci.jpegs.empty() &&
                raw_container::OrientedDimensions(ci, ow, oh) &&
                ow == 5464 && oh == 8192 && ci.exif.model == "Canon EOS R5" &&
                ci.exif.lens == "RF85mm F1.2 L USM" && ci.exif.iso == 400;
            if (!hit) all_ok = false;
            Report(hit, "P7.1: CR3 (ISOBMFF ftypcrx + CMT1/CMT2/PRVW) round-trip");
        }
        // 2. RAF (Fuji)
        {
            const auto raf = BuildSyntheticRaf(jpg_quad);
            raw_container::RawContainerInfo ci;
            const bool hit = inspect_vec(raf, ci) && ci.jpegs.size() == 1 &&
                ci.jpegs[0].width == 640 && ci.exif.make == "FUJIFILM" && ci.exif.model == "X-T5";
            if (!hit) all_ok = false;
            Report(hit, "P7.2: RAF (FUJIFILMCCD-RAW) round-trip");
        }
        // 3. Big-endian TIFF RAW (PEF/MM DNG, Orient=8)
        {
            const auto be_dng = BuildSyntheticDng(4928, 3264, 8, jpg_quad, 1024, false, true);
            raw_container::RawContainerInfo ci;
            uint32_t ow = 0, oh = 0;
            const bool hit = inspect_vec(be_dng, ci) && !ci.jpegs.empty() &&
                raw_container::OrientedDimensions(ci, ow, oh) && ow == 3264 && oh == 4928;
            if (!hit) all_ok = false;
            Report(hit, "P7.3: Big-endian MM TIFF/PEF round-trip");
        }
        // 4. Panasonic RW2 (0x0055 + 0x002E + crop tags)
        {
            Bin rw2{ {}, true };
            rw2.PushStr("II"); rw2.PushU16(0x0055); rw2.PushU32(8);
            const size_t ifd0_s = rw2.b.size();
            EmitIfd(rw2, 0, {
                TagU16(0x0002, true, {5200}), TagU16(0x0003, true, {3900}),
                TagU16(0x0004, true, {10}), TagU16(0x0005, true, {20}),
                TagU16(0x0006, true, {3850}), TagU16(0x0007, true, {5140}),
                TagU16(0x0112, true, {6}),
                {0x002E, 7, static_cast<uint32_t>(jpg_quad.size()), {0, 0, 0, 0}},
            });
            const uint32_t joff = static_cast<uint32_t>(rw2.b.size());
            const uint16_t cnt = rw2.b[ifd0_s] | (uint16_t(rw2.b[ifd0_s + 1]) << 8);
            for (uint16_t i = 0; i < cnt; ++i) {
                const size_t e = ifd0_s + 2 + size_t(i) * 12;
                if ((rw2.b[e] | (uint16_t(rw2.b[e + 1]) << 8)) == 0x002E) { rw2.PatchU32(e + 8, joff); break; }
            }
            rw2.PushBytes(jpg_quad.data(), jpg_quad.size());
            raw_container::RawContainerInfo ci;
            uint32_t ow = 0, oh = 0;
            const bool hit = inspect_vec(rw2.b, ci) && !ci.jpegs.empty() &&
                raw_container::OrientedDimensions(ci, ow, oh) && ow == 3840 && oh == 5120;
            if (!hit) all_ok = false;
            Report(hit, "P7.4: Panasonic RW2 (0x0055 + 0x002E JpgFromRaw + sensor crop) round-trip");
        }
        // 5. Nikon NEF Type 3 MakerNote
        {
            Bin nef{ {}, true };
            nef.PushStr("II"); nef.PushU16(42); nef.PushU32(8);
            const size_t ifd0_s = nef.b.size();
            EmitIfd(nef, 0, {
                TagU32(0x0100, true, {6000}), TagU32(0x0101, true, {4000}),
                TagU32(0x8769, true, {0}),
            });
            const uint32_t exif_off = static_cast<uint32_t>(nef.b.size());
            nef.PatchU32(ifd0_s + 2 + 2 * 12 + 8, exif_off);
            const size_t exif_s = nef.b.size();
            EmitIfd(nef, 0, {
                {0x927C, 7, 128, {0, 0, 0, 0}},
            });
            const uint32_t mn_off = static_cast<uint32_t>(nef.b.size());
            nef.PatchU32(exif_s + 2 + 8, mn_off);
            // Build MakerNote buffer: "Nikon\0\x02\0\0\0" + relative TIFF at mn_off + 10
            nef.PushStr("Nikon"); nef.PushU8(0); nef.PushU8(2); nef.PushU8(0); nef.PushU8(0); nef.PushU8(0);
            const uint64_t mn_base = mn_off + 10;
            nef.PushStr("II"); nef.PushU16(42); nef.PushU32(8);
            const size_t mn_ifd_s = nef.b.size();
            EmitIfd(nef, mn_base, { TagU32(0x0011, true, {0}) });
            const uint32_t prev_ifd_rel = static_cast<uint32_t>(nef.b.size() - mn_base);
            nef.PatchU32(mn_ifd_s + 2 + 8, prev_ifd_rel);
            const size_t prev_ifd_s = nef.b.size();
            EmitIfd(nef, mn_base, {
                TagU32(0x0201, true, {0}),
                TagU32(0x0202, true, {static_cast<uint32_t>(jpg_quad.size())}),
            });
            const uint32_t jpg_rel = static_cast<uint32_t>(nef.b.size() - mn_base);
            nef.PatchU32(prev_ifd_s + 2 + 8, jpg_rel);
            const uint32_t mn_end = static_cast<uint32_t>(nef.b.size());
            nef.PatchU32(exif_s + 2 + 4, mn_end - mn_off);
            nef.PushBytes(jpg_quad.data(), jpg_quad.size());
            raw_container::RawContainerInfo ci;
            const bool hit = inspect_vec(nef.b, ci) && !ci.jpegs.empty() && ci.jpegs[0].width == 640;
            if (!hit) all_ok = false;
            Report(hit, "P7.5: Nikon NEF Type 3 MakerNote PreviewIFD round-trip");
        }
        // 6. Olympus ORF ("IIRO" + OLYMPUS\0II MakerNote)
        {
            Bin orf{ {}, true };
            orf.PushStr("II"); orf.PushU16(0x4F52); orf.PushU32(8);
            const size_t ifd0_s = orf.b.size();
            EmitIfd(orf, 0, { TagU32(0x0100, true, {5184}), TagU32(0x0101, true, {3888}), TagU32(0x8769, true, {0}) });
            const uint32_t exif_off = static_cast<uint32_t>(orf.b.size());
            orf.PatchU32(ifd0_s + 2 + 2 * 12 + 8, exif_off);
            const size_t exif_s = orf.b.size();
            EmitIfd(orf, 0, { {0x927C, 7, 128, {0, 0, 0, 0}} });
            const uint32_t mn_off = static_cast<uint32_t>(orf.b.size());
            orf.PatchU32(exif_s + 2 + 8, mn_off);
            orf.PushStr("OLYMPUS"); orf.PushU8(0); orf.PushStr("II"); orf.PushU16(3);
            const size_t mn_s = orf.b.size();
            EmitIfd(orf, mn_off, { TagU32(0x2020, true, {0}) });
            const uint32_t cs_rel = static_cast<uint32_t>(orf.b.size() - mn_off);
            orf.PatchU32(mn_s + 2 + 8, cs_rel);
            const size_t cs_s = orf.b.size();
            EmitIfd(orf, mn_off, {
                TagU32(0x0101, true, {0}),
                TagU32(0x0102, true, {static_cast<uint32_t>(jpg_quad.size())}),
            });
            const uint32_t jpg_rel = static_cast<uint32_t>(orf.b.size() - mn_off);
            orf.PatchU32(cs_s + 2 + 8, jpg_rel);
            orf.PatchU32(exif_s + 2 + 4, static_cast<uint32_t>(orf.b.size()) - mn_off);
            orf.PushBytes(jpg_quad.data(), jpg_quad.size());
            raw_container::RawContainerInfo ci;
            const bool hit = inspect_vec(orf.b, ci) && !ci.jpegs.empty() && ci.sensor_width == 5184;
            if (!hit) all_ok = false;
            Report(hit, "P7.6: Olympus ORF (0x4F52 + OLYMPUS MakerNote) round-trip");
        }
        // 7. Canon CRW (CIFF HEAPCCDR)
        {
            Bin crw{ {}, true };
            crw.PushStr("II"); crw.PushU32(26); crw.PushStr("HEAPCCDR");
            while (crw.b.size() < 26) crw.PushU8(0);
            const uint32_t jpg_off = static_cast<uint32_t>(crw.b.size() - 26);
            crw.PushBytes(jpg_quad.data(), jpg_quad.size());
            const uint32_t info_off = static_cast<uint32_t>(crw.b.size() - 26);
            crw.PushU32(3072); crw.PushU32(2048); crw.PushU32(0); crw.PushU32(90);
            const uint32_t root_off = static_cast<uint32_t>(crw.b.size() - 26);
            crw.PushU16(2);
            crw.PushU16(0x2007); crw.PushU32(static_cast<uint32_t>(jpg_quad.size())); crw.PushU32(jpg_off);
            crw.PushU16(0x1810); crw.PushU32(16); crw.PushU32(info_off);
            crw.PushU32(root_off);
            raw_container::RawContainerInfo ci;
            uint32_t ow = 0, oh = 0;
            const bool hit = inspect_vec(crw.b, ci) && !ci.jpegs.empty() &&
                raw_container::OrientedDimensions(ci, ow, oh) && ow == 2048 && oh == 3072;
            if (!hit) all_ok = false;
            Report(hit, "P7.7: Canon CRW (CIFF HEAPCCDR) round-trip");
        }
        // 8. Uncompressed 8-bit RGB reduced preview SubIFD in DNG
        {
            Bin dng{ {}, true };
            dng.PushStr("II"); dng.PushU16(42); dng.PushU32(8);
            const size_t ifd0_s = dng.b.size();
            EmitIfd(dng, 0, {
                TagU32(0x00FE, true, {1}),
                TagU32(0x0100, true, {64}), TagU32(0x0101, true, {48}),
                TagU16(0x0102, true, {8, 8, 8}), TagU16(0x0103, true, {1}),
                TagU16(0x0106, true, {2}), TagU32(0x0111, true, {0}),
                TagU16(0x0112, true, {6}), TagU16(0x0115, true, {3}),
                TagU32(0x0117, true, {64u * 48u * 3u}), TagU16(0x011C, true, {1}),
            });
            const uint32_t rgb_off = static_cast<uint32_t>(dng.b.size());
            const uint16_t cnt = dng.b[ifd0_s] | (uint16_t(dng.b[ifd0_s + 1]) << 8);
            for (uint16_t i = 0; i < cnt; ++i) {
                const size_t e = ifd0_s + 2 + size_t(i) * 12;
                if ((dng.b[e] | (uint16_t(dng.b[e + 1]) << 8)) == 0x0111) { dng.PatchU32(e + 8, rgb_off); break; }
            }
            std::vector<uint8_t> rgb(64u * 48u * 3u, 0);
            for (size_t i = 0; i < 64u * 48u; ++i) { rgb[i * 3 + 0] = 200; rgb[i * 3 + 1] = 100; rgb[i * 3 + 2] = 50; }
            dng.PushBytes(rgb.data(), rgb.size());
            const fs::path rgb_dng = work / L"rgb8_thumb.dng";
            WriteFileBytes(rgb_dng, dng.b);
            preview::RawExtractedPreview ex;
            std::vector<uint8_t> out;
            UINT ow = 0, oh = 0, os = 0;
            const bool hit = preview::ExtractRawPreview(rgb_dng.wstring(), 512, true, ex) &&
                ex.kind == preview::RawExtractedPreview::Kind::Rgb8 &&
                preview::DecodeRawRgbPreview(ex, 512, out, ow, oh, os) &&
                ow == 48 && oh == 64 && out[0] == 50 && out[1] == 100 && out[2] == 200 && out[3] == 255;
            if (!hit) all_ok = false;
            Report(hit, "P7.8: Uncompressed 8-bit RGB preview IFD + orientation decode");
        }
        (void)all_ok;
    }

    // -------------------------------------------------------------------------
    // P8: Adversarial Fuzzing & Malformed Cycle Safety (5000 inputs)
    // -------------------------------------------------------------------------
    {
        bool fuzz_ok = true;
        auto run_fuzz_buf = [&](const std::vector<uint8_t>& buf, uint64_t virtual_size) -> bool {
            uint32_t ops = 0;
            raw_container::RawContainerInfo ci;
            raw_container::InspectRaw(virtual_size,
                [&](uint64_t off, void* dst, size_t len) {
                    if (++ops > raw_container::kMaxReadOps * 2u) return false;
                    if (off + len > buf.size()) return false;
                    std::memcpy(dst, buf.data() + off, len);
                    return true;
                }, ci);
            for (const auto& j : ci.jpegs) {
                if (!raw_container::CheckedSlice(j.offset, j.length, virtual_size)) return false;
            }
            for (const auto& r : ci.rgbs) {
                if (!raw_container::CheckedSlice(r.offset, r.length, virtual_size)) return false;
            }
            return ops <= raw_container::kMaxReadOps + 32u;
        };

        // Self-loop & overflow traps
        {
            Bin loop{ {}, true };
            loop.PushStr("II"); loop.PushU16(42); loop.PushU32(8);
            loop.PushU16(2);
            loop.PushU16(0x014A); loop.PushU16(4); loop.PushU32(1); loop.PushU32(8);  // SubIFD points to self
            loop.PushU16(0x0201); loop.PushU16(4); loop.PushU32(1); loop.PushU32(0xFFFFFFFFu);
            loop.PushU32(8);  // next IFD points to self
            if (!run_fuzz_buf(loop.b, loop.b.size())) fuzz_ok = false;

            Bin cr3_zero{ {}, false };
            cr3_zero.PushU32(20); cr3_zero.PushStr("ftypcrx "); cr3_zero.PushU32(0); cr3_zero.PushStr("crx ");
            cr3_zero.PushU32(0); cr3_zero.PushStr("moov");
            cr3_zero.PushU32(1); cr3_zero.PushStr("trak"); cr3_zero.PushU32(0); cr3_zero.PushU32(4);  // invalid largesize=4 < 16
            if (!run_fuzz_buf(cr3_zero.b, cr3_zero.b.size())) fuzz_ok = false;
        }

        const std::vector<std::vector<uint8_t>> seeds = {
            BuildSyntheticDng(4000, 3000, 6, jpg_quad, 256),
            BuildSyntheticCr3(jpg_quad, 4000, 3000, 3),
            BuildSyntheticRaf(jpg_quad),
        };
        for (int i = 0; i < 5000 && fuzz_ok; ++i) {
            std::vector<uint8_t> mutated;
            if (i % 5 == 0) {
                const size_t sz = rng.NextU32(512);
                mutated.resize(sz);
                for (size_t k = 0; k < sz; ++k) mutated[k] = static_cast<uint8_t>(rng.NextU32(256));
            } else {
                mutated = seeds[static_cast<size_t>(i) % seeds.size()];
                if (i % 7 == 0 && mutated.size() > 16) {
                    mutated.resize(16 + rng.NextU32(static_cast<uint32_t>(mutated.size() - 16)));
                } else if (!mutated.empty()) {
                    const uint32_t flips = 1u + rng.NextU32(8u);
                    for (uint32_t f = 0; f < flips; ++f) {
                        const size_t at = rng.NextU32(static_cast<uint32_t>(mutated.size()));
                        mutated[at] ^= static_cast<uint8_t>(1u << rng.NextU32(8u));
                    }
                }
            }
            if (!run_fuzz_buf(mutated, mutated.size())) fuzz_ok = false;
        }
        Report(fuzz_ok, "P8: 5000 adversarial cycles, integer overflows, truncations & random mutations stay safe and bounded");
    }

    // -------------------------------------------------------------------------
    // P9: Offline Cloud Placeholder Unread Invariant
    // -------------------------------------------------------------------------
    {
        pulse_test::Host host;
        pulse_test::Result r;
        const bool ok = host.Start() &&
            host.Request((work / L"orient_1.dng").wstring(), r, FILE_ATTRIBUTE_OFFLINE | 0x00400000u) &&
            r.response.kind != ipc::PreviewContentKind::Bitmap && r.error == L"offline-placeholder";
        Report(ok, "P9: offline cloud placeholder RAW stays unread");
    }

    // -------------------------------------------------------------------------
    // P10: Fast In-Process RAW Properties & Sizing Parity
    // -------------------------------------------------------------------------
    {
        const auto dng_props = BuildSyntheticDng(6000, 4000, 6, jpg_quad, 1024, true, true);
        const fs::path p = work / L"props_check.dng";
        WriteFileBytes(p, dng_props);

        const auto t0 = std::chrono::steady_clock::now();
        const auto rows = preview::ReadProperties(p.wstring(), true);
        const double ms = ElapsedMs(t0);

        auto has = [&](const wchar_t* label, std::wstring_view substr) {
            return std::any_of(rows.begin(), rows.end(), [&](const preview::PreviewPropertyValue& r) {
                return r.label == label && r.value.find(substr) != std::wstring_view::npos;
            });
        };
        const bool props_ok = ms < 15.0 &&
            has(L"尺寸", L"4000 x 6000") &&
            has(L"相机", L"Leica M11") &&
            has(L"拍摄时间", L"2026/12/06 14:30:05") &&
            has(L"镜头", L"Summilux-M 50mm f/1.4") &&
            has(L"参数", L"f/2.8") &&
            has(L"参数", L"1/250 s") &&
            has(L"参数", L"ISO 200") &&
            has(L"焦距", L"50 mm");
        Report(props_ok, "P10a: ReadProperties extracts oriented RAW dims & rich EXIF in <15ms without RawPack");

        bool store_ok = true;
        for (const auto ext : preview::formats::kRaw) {
            MockPropertyStore store;
            preview::ReadPropertiesFromStore(L"photo" + std::wstring(ext), &store, false);
            if (!store.Asked(PKEY_Image_Dimensions) || !store.Asked(PKEY_Photo_DateTaken) ||
                !store.Asked(PKEY_Photo_CameraModel)) {
                store_ok = false;
                break;
            }
        }
        Report(store_ok, "P10b: ReadPropertiesFromStore covers every extension in formats::kRaw");

        uint32_t pw = 0, ph = 0;
        const bool probe_ok = raw_container::ProbeRawDimensionsFile(p.wstring(), pw, ph) &&
            pw == 4000 && ph == 6000;
        Report(probe_ok, "P10c: ProbeRawDimensionsFile returns exact oriented RAW sensor dims");
    }

    SetEnvironmentVariableW(L"LOCALAPPDATA", *prev_localappdata ? prev_localappdata : nullptr);
    std::error_code ec;
    fs::remove_all(work, ec);
    Report(!ec, "P0: cleaned isolated RAW property fixtures");
    if (SUCCEEDED(com_hr)) CoUninitialize();

    std::printf("RAW Preview Properties: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
