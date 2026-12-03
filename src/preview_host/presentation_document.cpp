#include "presentation_document.h"
#include "../ipc/preview_protocol.h"
#include "../common/presentation_canvas.h"
#include "compound_file.h"
#include "doc_payload.h"
#include "zip_entry.h"
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <map>
#include <objidl.h>
#include <set>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <xmllite.h>

namespace pulse::preview {
namespace {
constexpr size_t kMaxSlides = 512;
constexpr size_t kPartLimit = 16u << 20;
constexpr size_t kMediaLimit = 32u << 20;
constexpr size_t kTotalLimit = 128u << 20;

using Microsoft::WRL::ComPtr;
using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID,
                                             const D2D1_FACTORY_OPTIONS*, void**);
using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

template <typename Fn>
Fn ResolveSlideDll(const wchar_t* dll, const char* name) {
    const HMODULE module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return module ? reinterpret_cast<Fn>(GetProcAddress(module, name)) : nullptr;
}

IDWriteFactory* SlideDWrite() {
    static ComPtr<IDWriteFactory> factory = [] {
        ComPtr<IDWriteFactory> f;
        static const auto create = ResolveSlideDll<DWriteCreateFactoryFn>(L"dwrite.dll", "DWriteCreateFactory");
        if (create)
            create(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                   reinterpret_cast<IUnknown**>(f.GetAddressOf()));
        return f;
    }();
    return factory.Get();
}

ID2D1Factory* SlideD2D() {
    static ComPtr<ID2D1Factory> factory = [] {
        ComPtr<ID2D1Factory> f;
        static const auto create = ResolveSlideDll<D2D1CreateFactoryFn>(L"d2d1.dll", "D2D1CreateFactory");
        D2D1_FACTORY_OPTIONS options{};
        if (create)
            create(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &options,
                   reinterpret_cast<void**>(f.GetAddressOf()));
        return f;
    }();
    return factory.Get();
}

struct SlideBox {
    double x = -1.0, y = 0.0, w = 0.0, h = 0.0;
    bool Valid() const noexcept { return x >= 0.0 && w > 0.001 && h > 0.001; }
};

enum class SlidePhKind { None, Title, CenterTitle, Subtitle, Body };

struct SlidePara {
    std::wstring text;
    uint8_t align = 0;  // 0=inherit/left, 1=center, 2=right
    double points = 0.0;
    bool bold = false;
    bool has_color = false;
    uint32_t rgb = 0;
};

struct SlideShape {
    SlidePhKind kind = SlidePhKind::None;
    SlideBox box;
    bool has_fill = false;
    uint32_t fill_rgb = 0;
    std::vector<SlidePara> paragraphs;
};

struct SlidePicture {
    SlideBox box;
    std::wstring rel_id;
    std::string media_part;
    std::vector<uint8_t> bytes;
};

struct SlideTable {
    SlideBox box;
    std::vector<std::vector<std::wstring>> rows;
};

struct Slide {
    std::vector<std::wstring> text;
    // Legacy placeholder text points into the current slide's text-header list.
    std::vector<std::pair<size_t, uint32_t>> outline_refs;
    bool has_bg = false;
    uint32_t bg_rgb = 0xFFFFFF;
    std::vector<SlideShape> shapes;
    std::vector<SlidePicture> pictures;
    std::vector<SlideTable> tables;
    std::wstring part_w;
    bool can_render_canvas = false;
    std::wstring rendered_image;
    UINT rendered_edge = 0;
};

struct PptxFileStamp {
    uint64_t size = 0;
    uint64_t mtime = 0;
    bool operator==(const PptxFileStamp& o) const noexcept { return size == o.size && mtime == o.mtime; }
};

bool GetPptxStamp(const std::wstring& path, PptxFileStamp& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    stamp.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    stamp.mtime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                  data.ftLastWriteTime.dwLowDateTime;
    return true;
}

struct PptxSession {
    std::wstring path;
    PptxFileStamp stamp{};
    double slide_w_pt = 720.0;
    double slide_h_pt = 540.0;
    std::vector<Slide> slides;
    PreviewImageCache image_cache;
};
PptxSession g_pptx_session;

using XmlVisitor = std::function<void(IXmlReader*, XmlNodeType, std::wstring_view)>;
std::wstring Attr(IXmlReader* r, const wchar_t* name, const wchar_t* ns = nullptr) {
    std::wstring result;
    if (r->MoveToAttributeByName(name, ns) == S_OK) {
        const wchar_t* p = nullptr;
        UINT n = 0;
        if (SUCCEEDED(r->GetValue(&p, &n)) && p) result.assign(p, n);
    }
    r->MoveToElement();
    return result;
}
std::wstring RelIdAttr(IXmlReader* r) {
    auto id = Attr(r, L"id", L"http://schemas.openxmlformats.org/officeDocument/2006/relationships");
    if (id.empty()) id = Attr(r, L"id", L"http://purl.oclc.org/ooxml/officeDocument/relationships");
    return id;
}
std::wstring EmbedAttr(IXmlReader* r) {
    auto id = Attr(r, L"embed", L"http://schemas.openxmlformats.org/officeDocument/2006/relationships");
    if (id.empty()) id = Attr(r, L"embed", L"http://purl.oclc.org/ooxml/officeDocument/relationships");
    return id;
}
bool ParseHexRgb(const std::wstring& s, uint32_t& rgb) {
    if (s.size() != 6) return false;
    uint32_t v = 0;
    for (wchar_t c : s) {
        uint32_t d = 0;
        if (c >= L'0' && c <= L'9') d = static_cast<uint32_t>(c - L'0');
        else if (c >= L'a' && c <= L'f') d = static_cast<uint32_t>(c - L'a' + 10);
        else if (c >= L'A' && c <= L'F') d = static_cast<uint32_t>(c - L'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    rgb = v;
    return true;
}
bool ParseSchemeRgb(const std::wstring& s, uint32_t& rgb) {
    if (s == L"lt1" || s == L"bg1") { rgb = 0xFFFFFF; return true; }
    if (s == L"lt2" || s == L"bg2") { rgb = 0xF3F5F8; return true; }
    if (s == L"dk1" || s == L"tx1") { rgb = 0x1F2328; return true; }
    if (s == L"dk2" || s == L"tx2") { rgb = 0x334155; return true; }
    if (s == L"accent1") { rgb = 0x2563EB; return true; }
    if (s == L"accent2") { rgb = 0xEA580C; return true; }
    if (s == L"accent3") { rgb = 0x64748B; return true; }
    if (s == L"accent4") { rgb = 0xD97706; return true; }
    if (s == L"accent5") { rgb = 0x0284C7; return true; }
    if (s == L"accent6") { rgb = 0x16A34A; return true; }
    return false;
}
double ToDouble(const std::wstring& s) {
    return s.empty() ? 0.0 : std::wcstod(s.c_str(), nullptr);
}
bool HasVisibleText(const std::wstring& s) {
    for (wchar_t c : s)
        if (!std::iswspace(c) && c != 0x3000) return true;
    return false;
}
double Luminance(uint32_t rgb) {
    const double r = static_cast<double>((rgb >> 16) & 0xFF) / 255.0;
    const double g = static_cast<double>((rgb >> 8) & 0xFF) / 255.0;
    const double b = static_cast<double>(rgb & 0xFF) / 255.0;
    return 0.2126 * r + 0.7152 * g + 0.0722 * b;
}
SlidePhKind PhKind(const std::wstring& type) {
    if (type == L"title") return SlidePhKind::Title;
    if (type == L"ctrTitle") return SlidePhKind::CenterTitle;
    if (type == L"subTitle") return SlidePhKind::Subtitle;
    if (type.empty() || type == L"body" || type == L"obj") return SlidePhKind::Body;
    return SlidePhKind::None;
}
SlideBox DefaultPhBox(SlidePhKind kind) {
    switch (kind) {
    case SlidePhKind::Title: return {0.06, 0.05, 0.88, 0.16};
    case SlidePhKind::CenterTitle: return {0.10, 0.26, 0.80, 0.24};
    case SlidePhKind::Subtitle: return {0.14, 0.53, 0.72, 0.18};
    case SlidePhKind::Body: return {0.06, 0.24, 0.88, 0.66};
    default: return {0.06, 0.24, 0.88, 0.66};
    }
}
double DefaultPhPoints(SlidePhKind kind) {
    switch (kind) {
    case SlidePhKind::Title:
    case SlidePhKind::CenterTitle: return 38.0;
    case SlidePhKind::Subtitle: return 22.0;
    case SlidePhKind::Body: return 20.0;
    default: return 18.0;
    }
}

bool RenderSlideToPng(const Slide& slide, double width_pt, double height_pt,
                      UINT edge, std::vector<unsigned char>& png_out) {
    png_out.clear();
    if (!SlideD2D() || !SlideDWrite()) return false;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return false;
    const double aspect = (std::clamp)(width_pt / (std::max)(1.0, height_pt), 0.5, 3.0);
    const UINT w = aspect >= 1.0 ? edge : static_cast<UINT>(std::lround(edge * aspect));
    const UINT h = aspect >= 1.0 ? static_cast<UINT>(std::lround(edge / aspect)) : edge;
    if (!w || !h) return false;

    ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap)))
        return false;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(SlideD2D()->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt))) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    const float W = static_cast<float>(w);
    const float H = static_cast<float>(h);
    const float scale = W / static_cast<float>((std::max)(1.0, width_pt));
    const uint32_t bg = slide.has_bg ? slide.bg_rgb : 0xFFFFFFu;

    auto make_brush = [&](uint32_t rgb, float alpha = 1.0f) {
        ComPtr<ID2D1SolidColorBrush> b;
        rt->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), &b);
        return b;
    };

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(bg));

    // Draw embedded media pictures first so text overlays remain readable.
    for (const auto& pic : slide.pictures) {
        if (pic.bytes.empty() || !pic.box.Valid()) continue;
        ComPtr<IStream> stream;
        stream.Attach(SHCreateMemStream(pic.bytes.data(), static_cast<UINT>(pic.bytes.size())));
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        if (!stream ||
            FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) || FAILED(wic->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                         nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            continue;
        ComPtr<ID2D1Bitmap> d2d_bmp;
        if (FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &d2d_bmp))) continue;
        const D2D1_RECT_F dst = D2D1::RectF(
            static_cast<float>(pic.box.x) * W, static_cast<float>(pic.box.y) * H,
            static_cast<float>(pic.box.x + pic.box.w) * W, static_cast<float>(pic.box.y + pic.box.h) * H);
        rt->DrawBitmap(d2d_bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    // Draw tables inside graphicFrames.
    for (const auto& tbl : slide.tables) {
        if (tbl.rows.empty() || !tbl.box.Valid()) continue;
        size_t cols = 0;
        for (const auto& row : tbl.rows) cols = (std::max)(cols, row.size());
        if (!cols) continue;
        const D2D1_RECT_F dst = D2D1::RectF(
            static_cast<float>(tbl.box.x) * W, static_cast<float>(tbl.box.y) * H,
            static_cast<float>(tbl.box.x + tbl.box.w) * W, static_cast<float>(tbl.box.y + tbl.box.h) * H);
        const float cw = (dst.right - dst.left) / static_cast<float>(cols);
        const float rh = (std::max)(18.0f, (dst.bottom - dst.top) / static_cast<float>(tbl.rows.size()));
        const bool dark_bg = Luminance(bg) < 0.45;
        auto header_bg = make_brush(dark_bg ? 0x334155u : 0xE8EEF5u);
        auto cell_bg = make_brush(dark_bg ? 0x1E293Bu : 0xFFFFFFu, 0.92f);
        auto border = make_brush(dark_bg ? 0x475569u : 0xCBD5E1u);
        auto ink = make_brush(dark_bg ? 0xF1F5F9u : 0x1E293Bu);
        ComPtr<IDWriteTextFormat> fmt;
        SlideDWrite()->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        (std::clamp)(12.0f * scale, 10.0f, 18.0f), L"zh-cn", &fmt);
        if (fmt) {
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        rt->PushAxisAlignedClip(dst, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t r = 0; r < tbl.rows.size(); ++r) {
            const float y0 = dst.top + rh * static_cast<float>(r);
            const float y1 = y0 + rh;
            if (y0 > dst.bottom) break;
            for (size_t c = 0; c < cols; ++c) {
                const float x0 = dst.left + cw * static_cast<float>(c);
                const D2D1_RECT_F cell = D2D1::RectF(x0, y0, x0 + cw, y1);
                rt->FillRectangle(cell, r == 0 ? header_bg.Get() : cell_bg.Get());
                rt->DrawRectangle(cell, border.Get(), 1.0f);
                if (fmt && c < tbl.rows[r].size() && !tbl.rows[r][c].empty()) {
                    const D2D1_RECT_F pad = D2D1::RectF(x0 + 6.0f, y0 + 2.0f, x0 + cw - 6.0f, y1 - 2.0f);
                    rt->DrawText(tbl.rows[r][c].c_str(), static_cast<UINT32>(tbl.rows[r][c].size()),
                                 fmt.Get(), pad, ink.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }
        rt->PopAxisAlignedClip();
    }

    // Draw shapes and styled paragraphs.
    for (const auto& shape : slide.shapes) {
        const SlideBox box = shape.box.Valid() ? shape.box : DefaultPhBox(shape.kind);
        const D2D1_RECT_F dst = D2D1::RectF(
            static_cast<float>(box.x) * W, static_cast<float>(box.y) * H,
            static_cast<float>(box.x + box.w) * W, static_cast<float>(box.y + box.h) * H);
        const float box_w = dst.right - dst.left;
        const float box_h = dst.bottom - dst.top;
        if (box_w < 4.0f || box_h < 4.0f) continue;
        if (shape.has_fill) {
            auto fill = make_brush(shape.fill_rgb);
            if (fill) rt->FillRoundedRectangle(D2D1::RoundedRect(dst, 6.0f, 6.0f), fill.Get());
        }
        const uint32_t surface_rgb = shape.has_fill ? shape.fill_rgb : bg;
        const bool dark_surface = Luminance(surface_rgb) < 0.45;
        const bool is_title = shape.kind == SlidePhKind::Title || shape.kind == SlidePhKind::CenterTitle;
        const bool default_center = shape.kind == SlidePhKind::CenterTitle || shape.kind == SlidePhKind::Subtitle;
        float y = dst.top + 4.0f;
        const float pad_x = shape.has_fill ? 10.0f : 4.0f;
        const float inner_w = (std::max)(8.0f, box_w - pad_x * 2.0f);
        rt->PushAxisAlignedClip(dst, D2D1_ANTIALIAS_MODE_ALIASED);
        for (const auto& para : shape.paragraphs) {
            if (para.text.empty()) {
                y += (std::max)(8.0f, 12.0f * scale);
                continue;
            }
            if (y >= dst.bottom) break;
            const double pt = para.points > 0.0 ? para.points : DefaultPhPoints(shape.kind);
            float px = (std::clamp)(static_cast<float>(pt) * scale, 10.0f, 72.0f);
            DWRITE_TEXT_ALIGNMENT align = default_center ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING;
            if (para.align == 1) align = DWRITE_TEXT_ALIGNMENT_CENTER;
            else if (para.align == 2) align = DWRITE_TEXT_ALIGNMENT_TRAILING;
            const bool bold = para.bold || is_title;
            uint32_t ink_rgb = para.has_color ? para.rgb : (dark_surface ? 0xF8FAFCu : (is_title ? 0x111827u : 0x334155u));
            // Keep unreadable near-identical ink legible against the slide/shape surface.
            if (std::abs(Luminance(ink_rgb) - Luminance(surface_rgb)) < 0.16)
                ink_rgb = dark_surface ? 0xF8FAFCu : 0x111827u;
            auto brush = make_brush(ink_rgb);
            ComPtr<IDWriteTextFormat> fmt;
            if (!brush ||
                FAILED(SlideDWrite()->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                                                       bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                       px, L"zh-cn", &fmt)))
                continue;
            fmt->SetTextAlignment(align);
            ComPtr<IDWriteTextLayout> layout;
            const float avail_h = (std::max)(px * 1.2f, dst.bottom - y);
            if (FAILED(SlideDWrite()->CreateTextLayout(para.text.c_str(), static_cast<UINT32>(para.text.size()),
                                                       fmt.Get(), inner_w, avail_h, &layout)))
                continue;
            DWRITE_TEXT_METRICS m{};
            layout->GetMetrics(&m);
            if (m.height > avail_h * 1.08f && shape.paragraphs.size() == 1 && px > 13.0f) {
                px = (std::max)(11.0f, px * (std::max)(0.62f, std::sqrt(avail_h / m.height)));
                fmt.Reset();
                layout.Reset();
                if (SUCCEEDED(SlideDWrite()->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                                                              bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                              px, L"zh-cn", &fmt))) {
                    fmt->SetTextAlignment(align);
                    if (SUCCEEDED(SlideDWrite()->CreateTextLayout(para.text.c_str(),
                                                                  static_cast<UINT32>(para.text.size()),
                                                                  fmt.Get(), inner_w, avail_h, &layout)))
                        layout->GetMetrics(&m);
                }
            }
            if (layout) {
                rt->DrawTextLayout(D2D1::Point2F(dst.left + pad_x, y), layout.Get(), brush.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
                y += m.height + px * 0.25f;
            }
        }
        rt->PopAxisAlignedClip();
    }

    // Subtle 1px border frame so white slides separate cleanly on light backgrounds.
    if (auto frame_brush = make_brush(Luminance(bg) < 0.45 ? 0x475569u : 0xCBD5E1u)) {
        rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), frame_brush.Get(), 1.0f);
    }

    if (FAILED(rt->EndDraw())) return false;
    rt.Reset();

    // Encode rendered bitmap as PNG into an in-memory IStream.
    ComPtr<IStream> mem;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem))) return false;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(mem.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h)))
        return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf)) || FAILED(frame->WriteSource(bitmap.Get(), nullptr)) ||
        FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return false;

    STATSTG stat{};
    if (FAILED(mem->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart < 8 ||
        stat.cbSize.QuadPart > (16ull << 20))
        return false;
    HGLOBAL hmem = nullptr;
    if (FAILED(GetHGlobalFromStream(mem.Get(), &hmem)) || !hmem) return false;
    const void* locked = GlobalLock(hmem);
    if (!locked) return false;
    const auto* bytes = static_cast<const unsigned char*>(locked);
    png_out.assign(bytes, bytes + static_cast<size_t>(stat.cbSize.QuadPart));
    GlobalUnlock(hmem);
    return !png_out.empty();
}

bool Xml(const std::vector<uint8_t>& bytes, const XmlVisitor& visit) {
    using Factory = HRESULT(WINAPI*)(REFIID, void**, IMalloc*);
    static const Factory create = [] {
        auto module = LoadLibraryExW(L"xmllite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? reinterpret_cast<Factory>(GetProcAddress(module, "CreateXmlReader")) : nullptr;
    }();
    if (!create || bytes.empty()) return false;
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
    ComPtr<IXmlReader> reader;
    if (!stream ||
        FAILED(create(__uuidof(IXmlReader), reinterpret_cast<void**>(reader.GetAddressOf()), nullptr)))
        return false;
    reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
    reader->SetProperty(XmlReaderProperty_MaxElementDepth, 128);
    if (FAILED(reader->SetInput(stream.Get()))) return false;
    XmlNodeType type{};
    HRESULT hr;
    while ((hr = reader->Read(&type)) == S_OK) {
        const wchar_t* p = nullptr;
        UINT n = 0;
        reader->GetLocalName(&p, &n);
        visit(reader.Get(), type, p ? std::wstring_view(p, n) : std::wstring_view{});
    }
    return hr == S_FALSE;
}
struct Rel {
    std::wstring target, type;
};
bool Rels(const std::vector<uint8_t>& bytes, std::map<std::wstring, Rel>& rels) {
    bool valid = true;
    return Xml(bytes,
               [&](IXmlReader* r, XmlNodeType t, std::wstring_view n) {
                   if (t != XmlNodeType_Element || n != L"Relationship" ||
                       Attr(r, L"TargetMode") == L"External")
                       return;
                   auto id = Attr(r, L"Id");
                   if (id.empty() || !rels.emplace(id, Rel{Attr(r, L"Target"), Attr(r, L"Type")}).second)
                       valid = false;
               }) &&
           valid;
}
bool RenderSinglePptxSlide(const std::wstring& path, Slide& slide, double slide_w_pt, double slide_h_pt,
                           PreviewImageCache& image_cache, UINT edge, bool* missing_pic_out = nullptr) {
    if (!slide.rendered_image.empty() && slide.rendered_edge >= edge) return true;
    bool loaded_any_pic = false;
    bool missing_pic = false;
    if (!slide.pictures.empty() && !slide.part_w.empty()) {
        const std::wstring& sp = slide.part_w;
        const size_t s = sp.find_last_of(L'/');
        const std::wstring sdir = s == std::wstring::npos ? L"" : sp.substr(0, s + 1);
        const std::wstring sfile = sp.substr(s == std::wstring::npos ? 0 : s + 1);
        std::vector<uint8_t> rel_bytes;
        std::map<std::wstring, Rel> srels;
        if (ReadZipEntry(path, ToUtf8(sdir + L"_rels/" + sfile + L".rels"), kPartLimit, rel_bytes, nullptr) &&
            Rels(rel_bytes, srels)) {
            for (auto& pic : slide.pictures) {
                const auto it = srels.find(pic.rel_id);
                if (it == srels.end()) {
                    missing_pic = true;
                    continue;
                }
                pic.media_part = ToUtf8(ResolvePartName(sdir, it->second.target));
                if (ReadZipEntry(path, pic.media_part, kMediaLimit, pic.bytes, nullptr) && !pic.bytes.empty()) {
                    loaded_any_pic = true;
                } else {
                    pic.bytes.clear();
                    missing_pic = true;
                }
            }
        } else {
            missing_pic = true;
        }
    }
    if (missing_pic_out) *missing_pic_out = missing_pic;

    bool has_text = false;
    for (const auto& t : slide.text) {
        if (HasVisibleText(t)) { has_text = true; break; }
    }
    bool ok = false;
    if (has_text || loaded_any_pic) {
        std::vector<unsigned char> png;
        if (RenderSlideToPng(slide, slide_w_pt, slide_h_pt, edge, png)) {
            auto file = image_cache.Store(png, L".png");
            if (!file.empty()) {
                slide.rendered_image = std::move(file);
                slide.rendered_edge = edge;
                ok = true;
            }
        }
    }
    // Always release decoded image buffers immediately after rendering.
    for (auto& pic : slide.pictures) {
        std::vector<uint8_t>{}.swap(pic.bytes);
    }
    return ok;
}

bool LoadPptxSession(const std::wstring& path, PptxSession& session, size_t& total,
                     uint32_t& read, bool& cut) {
    session = PptxSession{};
    session.path = path;
    GetPptxStamp(path, session.stamp);
    std::vector<uint8_t> bytes;
    auto part = [&](const std::wstring& name) {
        if (!ReadZipEntry(path, ToUtf8(name), kPartLimit, bytes, nullptr)) return false;
        if (bytes.size() > kTotalLimit - read) return false;
        read += static_cast<uint32_t>(bytes.size());
        return true;
    };
    std::map<std::wstring, Rel> roots;
    if (!part(L"_rels/.rels") || !Rels(bytes, roots)) return false;
    std::wstring main;
    for (const auto& [id, r] : roots)
        if (r.type.ends_with(L"/officeDocument")) main = ResolvePartName(L"", r.target);
    if (main.empty() || !part(main)) return false;
    std::vector<std::wstring> ids;
    bool presentation = false;
    double slide_w_pt = 720.0, slide_h_pt = 540.0;
    if (!Xml(bytes,
             [&](IXmlReader* r, XmlNodeType t, std::wstring_view n) {
                 if (t != XmlNodeType_Element) return;
                 if (n == L"presentation") presentation = true;
                 if (n == L"sldSz") {
                     const double cx = ToDouble(Attr(r, L"cx"));
                     const double cy = ToDouble(Attr(r, L"cy"));
                     if (cx > 12700.0 && cy > 12700.0) {
                         slide_w_pt = cx / 12700.0;
                         slide_h_pt = cy / 12700.0;
                     }
                 }
                 if (n == L"sldId") {
                     ++total;
                     if (ids.size() < kMaxSlides) {
                         ids.push_back(RelIdAttr(r));
                     } else
                         cut = true;
                 }
             }) ||
        !presentation || ids.empty())
        return false;
    session.slide_w_pt = slide_w_pt;
    session.slide_h_pt = slide_h_pt;
    auto slash = main.find_last_of(L'/');
    std::wstring dir = slash == std::wstring::npos ? L"" : main.substr(0, slash + 1);
    std::wstring filename = main.substr(slash == std::wstring::npos ? 0 : slash + 1);
    std::map<std::wstring, Rel> rels;
    if (!part(dir + L"_rels/" + filename + L".rels") || !Rels(bytes, rels)) return false;
    std::vector<std::wstring> part_w;
    std::vector<std::string> parts;
    part_w.reserve(ids.size());
    parts.reserve(ids.size());
    for (const auto& id : ids) {
        auto found = rels.find(id);
        if (found == rels.end() || !found->second.type.ends_with(L"/slide")) return false;
        std::wstring resolved = ResolvePartName(dir, found->second.target);
        parts.push_back(ToUtf8(resolved));
        part_w.push_back(std::move(resolved));
    }
    session.slides.resize(ids.size());
    const double slide_w_emu = slide_w_pt * 12700.0;
    const double slide_h_emu = slide_h_pt * 12700.0;
    bool ok = VisitZipEntries(path, parts, kPartLimit, [&](size_t index, const auto& slide_bytes) {
        if (slide_bytes.size() > kTotalLimit - read) return false;
        read += static_cast<uint32_t>(slide_bytes.size());
        Slide slide;
        slide.part_w = part_w[index];
        bool in_text = false, root = false;
        std::wstring paragraph;
        std::vector<std::wstring> stack;
        bool in_bg = false, in_sp = false, in_pic = false, in_gframe = false;
        bool in_sp_pr = false, in_rpr = false, in_tbl = false;
        SlideShape cur_shape;
        SlidePara cur_para;
        bool have_para = false;
        SlidePicture cur_pic;
        SlideTable cur_tbl;
        SlideBox gframe_box;
        std::wstring cell_text;
        bool in_tc = false;
        bool has_unrendered_artwork = false;
        if (!Xml(slide_bytes,
                 [&](IXmlReader* r, XmlNodeType t, std::wstring_view n) {
                     if (t == XmlNodeType_Element) {
                         const bool empty = r->IsEmptyElement() != FALSE;
                         if (n == L"sld") root = true;
                         if (n == L"bg") in_bg = true;
                         if (n == L"sp") {
                             in_sp = true;
                             cur_shape = SlideShape{};
                         } else if (n == L"pic") {
                             in_pic = true;
                             cur_pic = SlidePicture{};
                         } else if (n == L"graphicFrame") {
                             in_gframe = true;
                             gframe_box = SlideBox{};
                             has_unrendered_artwork = true;
                         } else if (n == L"oleObj") {
                             has_unrendered_artwork = true;
                         } else if (n == L"spPr" && (in_sp || in_pic)) {
                             in_sp_pr = !empty;
                         } else if (n == L"rPr") {
                             in_rpr = !empty;
                             if (have_para) {
                                 const double sz = ToDouble(Attr(r, L"sz")) / 100.0;
                                 if (sz > 0.0 && cur_para.points == 0.0) cur_para.points = sz;
                                 const auto b_attr = Attr(r, L"b");
                                 if (b_attr == L"1" || b_attr == L"true") cur_para.bold = true;
                             }
                         } else if (n == L"ph" && in_sp) {
                             cur_shape.kind = PhKind(Attr(r, L"type"));
                         } else if ((n == L"off" || n == L"ext") && !stack.empty() && stack.back() == L"xfrm") {
                             SlideBox* target = in_sp ? &cur_shape.box
                                              : in_pic ? &cur_pic.box
                                              : in_gframe ? &gframe_box
                                              : nullptr;
                             if (target) {
                                 if (n == L"off") {
                                     target->x = ToDouble(Attr(r, L"x")) / slide_w_emu;
                                     target->y = ToDouble(Attr(r, L"y")) / slide_h_emu;
                                 } else {
                                     target->w = ToDouble(Attr(r, L"cx")) / slide_w_emu;
                                     target->h = ToDouble(Attr(r, L"cy")) / slide_h_emu;
                                 }
                             }
                         } else if ((n == L"srgbClr" || n == L"schemeClr") && !stack.empty() &&
                                    stack.back() == L"solidFill") {
                             uint32_t rgb = 0;
                             const bool got = n == L"srgbClr" ? ParseHexRgb(Attr(r, L"val"), rgb)
                                                              : ParseSchemeRgb(Attr(r, L"val"), rgb);
                             if (got) {
                                 if (in_bg && !slide.has_bg) {
                                     slide.has_bg = true;
                                     slide.bg_rgb = rgb;
                                 } else if (in_rpr && have_para && !cur_para.has_color) {
                                     cur_para.has_color = true;
                                     cur_para.rgb = rgb;
                                 } else if (in_sp && in_sp_pr && !cur_shape.has_fill) {
                                     cur_shape.has_fill = true;
                                     cur_shape.fill_rgb = rgb;
                                 }
                             }
                         } else if (n == L"blip" && in_pic) {
                             const auto embed = EmbedAttr(r);
                             if (!embed.empty()) cur_pic.rel_id = embed;
                         } else if (n == L"tbl" && in_gframe) {
                             in_tbl = !empty;
                             cur_tbl = SlideTable{};
                             cur_tbl.box = gframe_box;
                         } else if (n == L"tr" && in_tbl) {
                             if (cur_tbl.rows.size() < 24) cur_tbl.rows.emplace_back();
                         } else if (n == L"tc" && in_tbl && !cur_tbl.rows.empty()) {
                             in_tc = !empty;
                             cell_text.clear();
                         } else if (n == L"p") {
                             if (in_sp) {
                                 cur_para = SlidePara{};
                                 have_para = !empty;
                             }
                         } else if (n == L"pPr" && have_para) {
                             const auto algn = Attr(r, L"algn");
                             if (algn == L"ctr") cur_para.align = 1;
                             else if (algn == L"r") cur_para.align = 2;
                         } else if (n == L"t") {
                             in_text = !empty;
                         } else if (n == L"br") {
                             paragraph += L'\n';
                             if (have_para) cur_para.text += L'\n';
                             if (in_tc) cell_text += L' ';
                         }
                         if (!empty) stack.emplace_back(n);
                     } else if (t == XmlNodeType_EndElement) {
                         if (!stack.empty()) stack.pop_back();
                         if (n == L"t") in_text = false;
                         if (n == L"rPr") in_rpr = false;
                         if (n == L"spPr") in_sp_pr = false;
                         if (n == L"bg") in_bg = false;
                         if (n == L"tc" && in_tc) {
                             in_tc = false;
                             if (!cur_tbl.rows.empty() && cur_tbl.rows.back().size() < 16)
                                 cur_tbl.rows.back().push_back(std::move(cell_text));
                             cell_text.clear();
                         }
                         if (n == L"tbl" && in_tbl) {
                             in_tbl = false;
                             if (!cur_tbl.rows.empty() && slide.tables.size() < 8)
                                 slide.tables.push_back(std::move(cur_tbl));
                         }
                         if (n == L"p") {
                             if (!paragraph.empty()) slide.text.push_back(std::move(paragraph));
                             paragraph.clear();
                             if (have_para) {
                                 if (cur_shape.paragraphs.size() < 32)
                                     cur_shape.paragraphs.push_back(std::move(cur_para));
                                 cur_para = SlidePara{};
                                 have_para = false;
                             }
                         }
                         if (n == L"sp" && in_sp) {
                             in_sp = false;
                             in_sp_pr = false;
                             bool any_text = false;
                             for (const auto& p : cur_shape.paragraphs)
                                 if (HasVisibleText(p.text)) { any_text = true; break; }
                             if ((any_text || cur_shape.has_fill) && slide.shapes.size() < 48)
                                 slide.shapes.push_back(std::move(cur_shape));
                         }
                         if (n == L"pic" && in_pic) {
                             in_pic = false;
                             in_sp_pr = false;
                             if (!cur_pic.rel_id.empty() && cur_pic.box.Valid() && slide.pictures.size() < 16) {
                                 slide.pictures.push_back(std::move(cur_pic));
                             } else {
                                 has_unrendered_artwork = true;
                             }
                         }
                         if (n == L"graphicFrame") in_gframe = false;
                     } else if (in_text && (t == XmlNodeType_Text || t == XmlNodeType_CDATA ||
                                            t == XmlNodeType_Whitespace)) {
                         const wchar_t* p = nullptr;
                         UINT len = 0;
                         if (SUCCEEDED(r->GetValue(&p, &len)) && p) {
                             paragraph.append(p, len);
                             if (have_para && cur_para.text.size() < 4000) cur_para.text.append(p, len);
                             if (in_tc && cell_text.size() < 256) cell_text.append(p, len);
                         }
                     }
                 }) ||
            !root)
            return false;
        if (!paragraph.empty()) slide.text.push_back(std::move(paragraph));
        if (has_unrendered_artwork) cut = true;
        bool has_text = false;
        for (const auto& t : slide.text) {
            if (HasVisibleText(t)) { has_text = true; break; }
        }
        slide.can_render_canvas = has_text || !slide.pictures.empty();
        session.slides[index] = std::move(slide);
        return true;
    });
    if (!ok) {
        session = PptxSession{};
        return false;
    }
    return true;
}

bool Pptx(const std::wstring& path, std::vector<Slide>& slides, size_t& total, uint32_t& read, bool& cut) {
    if (!LoadPptxSession(path, g_pptx_session, total, read, cut)) return false;
    // First-screen-instant: rasterize only the first content slide immediately (~6-8ms);
    // all remaining slides (unlimited count) render on-demand via MakePresentationSlideCanvas.
    if (!g_pptx_session.slides.empty() && g_pptx_session.slides[0].can_render_canvas) {
        bool missing_pic = false;
        RenderSinglePptxSlide(path, g_pptx_session.slides[0], g_pptx_session.slide_w_pt,
                              g_pptx_session.slide_h_pt, g_pptx_session.image_cache, kSlideBaseEdge, &missing_pic);
        if (missing_pic) cut = true;
    }
    slides.resize(g_pptx_session.slides.size());
    for (size_t i = 0; i < g_pptx_session.slides.size(); ++i) {
        slides[i].text = g_pptx_session.slides[i].text;
        slides[i].rendered_image = g_pptx_session.slides[i].rendered_image;
        slides[i].can_render_canvas = g_pptx_session.slides[i].can_render_canvas;
    }
    return true;
}
struct Rec {
    uint16_t type = 0, instance = 0;
    bool container = false;
    size_t body = 0, end = 0;
};
bool Record(const std::vector<uint8_t>& s, size_t at, size_t end, Rec& r) {
    if (at > end || end > s.size() || end - at < 8) return false;
    r.type = CfbU16(s, at + 2);
    r.instance = CfbU16(s, at) >> 4;
    r.container = (CfbU16(s, at) & 15) == 15;
    r.body = at + 8;
    size_t len = CfbU32(s, at + 4);
    if (len > end - r.body) return false;
    r.end = r.body + len;
    return true;
}
std::wstring AtomText(const std::vector<uint8_t>& s, const Rec& r, size_t& budget, bool& cut) {
    std::wstring out;
    for (size_t p = r.body; p < r.end; p += r.type == 4000 ? 2 : 1) {
        wchar_t c = r.type == 4000 ? static_cast<wchar_t>(CfbU16(s, p)) : static_cast<wchar_t>(s[p]);
        if (c == L'\r' || c == 11) c = L'\n';
        if (c) {
            if (!budget) {
                cut = true;
                break;
            }
            out += c;
            --budget;
        }
    }
    return out;
}
bool WalkText(const std::vector<uint8_t>& s, size_t at, size_t end, Slide& slide, bool& cut, size_t& budget,
              size_t& nodes, unsigned depth = 0) {
    if (depth > 32) return false;
    while (at < end) {
        if (!budget || ++nodes > 1000000) {
            cut = true;
            return true;
        }
        Rec r;
        if (!Record(s, at, end, r)) return false;
        at = r.end;
        if (r.type == 3998) {
            if (r.end - r.body < 4) return false;
            slide.outline_refs.emplace_back(slide.text.size(), CfbU32(s, r.body));
            slide.text.emplace_back();
        } else if (r.type == 4000 || r.type == 4008) {
            if (r.type == 4000 && (r.end - r.body) % 2) return false;
            auto text = AtomText(s, r, budget, cut);
            if (!text.empty()) slide.text.push_back(std::move(text));
        } else if (r.container && !WalkText(s, r.body, r.end, slide, cut, budget, nodes, depth + 1))
            return false;
        // Drawing records can include artwork that the text reader does not render.
        if (r.type == 0xF00B) cut = true;
    }
    return true;
}
bool Ppt(const std::wstring& path, std::vector<Slide>& slides, size_t& total, uint32_t& read, bool& cut) {
    CompoundFile cfb;
    if (!cfb.Open(path)) return false;
    std::vector<uint8_t> s, current;
    if (!cfb.ReadStream(L"Current User", 4096, current) || current.size() < 28 ||
        CfbU16(current, 2) != 4086 || CfbU32(current, 12) != 0xE391C05F ||
        !cfb.ReadStream(L"PowerPoint Document", kTotalLimit, s))
        return false;
    read = static_cast<uint32_t>(s.size() + current.size());
    std::map<uint32_t, uint32_t> persist;
    std::set<uint32_t> edits;
    uint32_t edit = CfbU32(current, 16), doc_id = 0;
    size_t persist_entries = 0;
    while (edit) {
        if (!edits.insert(edit).second || edits.size() > 4096) return false;
        Rec e;
        if (!Record(s, edit, s.size(), e) || e.type != 4085 || e.end - e.body < 28) return false;
        if (e.end - e.body >= 32 && CfbU32(s, e.body + 28) != 0) return false;
        if (!doc_id) doc_id = CfbU32(s, e.body + 16);
        Rec p;
        if (!Record(s, CfbU32(s, e.body + 12), s.size(), p) || (p.type != 6002 && p.type != 6001))
            return false;
        size_t pos = p.body;
        while (pos < p.end) {
            if (p.end - pos < 4) return false;
            uint32_t bits = CfbU32(s, pos), id = bits & 0xFFFFF, count = bits >> 20;
            pos += 4;
            if (!count || count > (p.end - pos) / 4 || count > 0x100000u - id ||
                count > 1000000 - persist_entries)
                return false;
            persist_entries += count;
            for (uint32_t i = 0; i < count; ++i, pos += 4)
                persist.emplace(id + i, CfbU32(s, pos));
        }
        edit = CfbU32(s, e.body + 8);
    }
    auto doc = persist.find(doc_id);
    Rec d;
    if (doc == persist.end() || !Record(s, doc->second, s.size(), d) || d.type != 1000) return false;
    bool found_list = false;
    size_t budget = ipc::kPreviewMaxTableChars, nodes = 0;
    size_t resolved_budget = ipc::kPreviewMaxTableChars;
    for (size_t pos = d.body; pos < d.end;) {
        Rec list;
        if (!Record(s, pos, d.end, list)) return false;
        pos = list.end;
        if (list.type != 4080 || list.instance != 0) continue;
        if (found_list) return false;
        found_list = true;
        Slide* active = nullptr;
        std::vector<std::wstring> list_texts;
        auto finish_slide = [&]() {
            if (!active) return true;
            // Do not append a second copy of placeholder text. Resolve only the
            // actual OutlineTextRefAtom slots, or use the list for list-only files.
            for (const auto& [slot, index] : active->outline_refs) {
                if (index >= list_texts.size()) return false;
                const size_t length = (std::min)(resolved_budget, list_texts[index].size());
                active->text[slot] = list_texts[index].substr(0, length);
                resolved_budget -= length;
                if (length < list_texts[index].size()) cut = true;
            }
            if (active->text.empty()) active->text = std::move(list_texts);
            list_texts.clear();
            return true;
        };
        for (size_t p = list.body; p < list.end;) {
            if (++nodes > 1000000) return false;
            Rec r;
            if (!Record(s, p, list.end, r)) return false;
            p = r.end;
            if (r.type == 1011) {
                if (r.end - r.body < 16) return false;
                if (!finish_slide()) return false;
                ++total;
                active = nullptr;
                if (slides.size() >= kMaxSlides) {
                    cut = true;
                    continue;
                }
                auto entry = persist.find(CfbU32(s, r.body));
                Rec slide;
                if (entry == persist.end() || !Record(s, entry->second, s.size(), slide) ||
                    slide.type != 1006)
                    return false;
                slides.emplace_back();
                active = &slides.back();
                if (!WalkText(s, slide.body, slide.end, *active, cut, budget, nodes)) return false;
            } else if (active && r.type == 3999) {
                if (r.end - r.body < 4) return false;
                list_texts.emplace_back();
            } else if (active && (r.type == 4000 || r.type == 4008)) {
                if (r.type == 4000 && (r.end - r.body) % 2) return false;
                auto text = AtomText(s, r, budget, cut);
                if (list_texts.empty()) return false;
                list_texts.back() += text;
            }
        }
        if (!finish_slide()) return false;
    }
    return found_list && !slides.empty();
}
} // namespace
bool MakePresentationDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                              bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    File file;
    uint8_t magic[8]{};
    if (!file.Open(path) || !file.ReadAt(0, magic, sizeof(magic))) return false;
    bool zip = magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4;
    static constexpr uint8_t cfb[] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    if (!zip && memcmp(magic, cfb, 8) != 0) return false;
    std::vector<Slide> slides;
    size_t total = 0;
    if (!(zip ? Pptx(path, slides, total, bytes_read, truncated)
              : Ppt(path, slides, total, bytes_read, truncated)))
        return false;
    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    out.Record(std::wstring(L"M\t") + (zip ? L"pptx" : L"ppt") + L"\t" + std::to_wstring(total));
    size_t loaded = 0;
    for (size_t i = 0; i < slides.size() && !out.full(); ++i) {
        const std::wstring title = std::to_wstring(i + 1);
        out.Record(L"P\t" + title);
        out.Record(L"C\t1\t" + std::to_wstring(i) + L"\t0\t" + title);
        if (!slides[i].rendered_image.empty()) {
            out.Image(slides[i].rendered_image, L"Slide " + title);
        } else if (zip && slides[i].can_render_canvas) {
            // Advertise on-demand visual canvas availability for deferred slides.
            out.Record(L"D\t" + std::to_wstring(i));
        }
        for (const auto& text : slides[i].text) {
            out.Begin(L'p');
            out.Text(text);
            out.End();
            if (out.full()) break;
        }
        if (!out.full()) ++loaded;
    }
    truncated = truncated || out.full() || loaded < total;
    payload = std::move(out.str());
    payload += L"V\tchapters\t" + std::to_wstring(loaded) + L"\t" + std::to_wstring(total) + L"\n";
    return !slides.empty();
}

bool MakePresentationSlideCanvas(const std::wstring& path, uint32_t token,
                                 std::wstring& image_path_out) {
    image_path_out.clear();
    const uint32_t slide_index = token & 0xffffu;
    const UINT tier = token >> 16;
    if (tier != 0 && tier != 1536 && tier != 2048) return false;
    PptxFileStamp stamp{};
    if (!GetPptxStamp(path, stamp)) return false;
    if (g_pptx_session.path != path || !(g_pptx_session.stamp == stamp) || g_pptx_session.slides.empty()) {
        size_t total = 0;
        uint32_t read = 0;
        bool cut = false;
        if (!LoadPptxSession(path, g_pptx_session, total, read, cut)) return false;
    }
    if (slide_index >= g_pptx_session.slides.size()) return false;
    auto& slide = g_pptx_session.slides[slide_index];
    if (!slide.can_render_canvas) return false;
    if (!RenderSinglePptxSlide(path, slide, g_pptx_session.slide_w_pt, g_pptx_session.slide_h_pt,
                               g_pptx_session.image_cache, tier ? tier : kSlideBaseEdge)) {
        return false;
    }
    image_path_out = slide.rendered_image;
    return !image_path_out.empty();
}
} // namespace pulse::preview
