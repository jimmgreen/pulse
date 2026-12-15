#include "presentation_document.h"
#include "xlsx_charts.h"
#include <deque>
#include "../ipc/preview_protocol.h"
#include "../common/presentation_canvas.h"
#include "compound_file.h"
#include "doc_payload.h"
#include "metafile_raster.h"
#include "office_metafile_records.h"
#include "presentation_chart.h"
#include "presentation_geometry.h"
#include "presentation_paths.h"
#include "request_cancel.h"
#include "preview_file_stamp.h"
#include "zip_entry.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <map>
#include <memory>
#include <numbers>
#include <objidl.h>
#include <set>
#include <shlwapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <xmllite.h>
#include "preview_codec_utils.h"
#if PULSE_HAS_RUST_ARCHIVE
#include "slide_png.h"
#endif
#include "xlsx_chart_workers.h"

namespace pulse::preview {
namespace {
constexpr size_t kPartLimit = 16u << 20;
constexpr size_t kMediaLimit = 32u << 20;
constexpr size_t kTotalLimit = 128u << 20;

using Microsoft::WRL::ComPtr;

IDWriteFactory* SlideDWrite() { return codec_utils::SharedDWriteFactory<IDWriteFactory>(); }

ID2D1Factory* SlideD2D() {
    // Worksheet charts can render concurrently. Keep each software target
    // and all geometry created for it on the same single-threaded factory.
    static const auto create = codec_utils::ResolveSystemDll<codec_utils::D2D1CreateFactoryFn>(
        L"d2d1.dll", "D2D1CreateFactory");
    static thread_local ComPtr<ID2D1Factory> factory = [] {
        ComPtr<ID2D1Factory> local;
        if (create) create(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                           reinterpret_cast<void**>(local.GetAddressOf()));
        return local;
    }();
    return factory.Get();
}

struct SlideBox {
    double x = -1.0, y = 0.0, w = 0.0, h = 0.0;
    double degrees = 0;
    bool flip_h = false, flip_v = false;
    D2D1::Matrix3x2F transform = D2D1::Matrix3x2F::Identity();
    bool Valid(bool allow_flat = false) const noexcept {
        const bool extent = allow_flat ? w >= 0 && h >= 0 && (w > 0 || h > 0) : w > 0.001 && h > 0.001;
        return extent && std::abs(x) < 1000 && std::abs(y) < 1000 && w < 1000 && h < 1000 && x + w > 0;
    }

    // Coordinates are normalized per axis. Rotate in physical slide space
    // so a quarter turn on a widescreen slide preserves the object's size.
    void Orient(double aspect) {
        if ((!degrees && !flip_h && !flip_v) || !(aspect > 0) || !std::isfinite(aspect)) return;
        const double radians = degrees * (std::numbers::pi / 180.0);
        const double c = std::cos(radians), s = std::sin(radians);
        const double a = flip_h ? -c : c, b = (flip_h ? -s : s) * aspect;
        const double d = flip_v ? -c : c, e = (flip_v ? s : -s) / aspect;
        const double cx = x + w * 0.5, cy = y + h * 0.5;
        transform = D2D1::Matrix3x2F(static_cast<float>(a), static_cast<float>(b),
            static_cast<float>(e), static_cast<float>(d), static_cast<float>(cx - cx * a - cy * e),
            static_cast<float>(cy - cx * b - cy * d));
    }

    void Place(const SlideBox& parent, double sx, double sy, double tx, double ty) {
        if (!(sx > 0 && sy > 0) || !std::isfinite(sx) || !std::isfinite(sy)) return;
        x = x * sx + tx;
        y = y * sy + ty;
        w *= sx;
        h *= sy;
        if (!transform.IsIdentity()) {
            // The box is already in the parent coordinate system. Rebase
            // its local rotation through the same scale and translation.
            const auto to_parent = D2D1::Matrix3x2F(static_cast<float>(sx), 0, 0, static_cast<float>(sy),
                                                   static_cast<float>(tx), static_cast<float>(ty));
            const auto to_child = D2D1::Matrix3x2F(static_cast<float>(1 / sx), 0, 0, static_cast<float>(1 / sy),
                                                  static_cast<float>(-tx / sx), static_cast<float>(-ty / sy));
            transform = to_child * transform * to_parent;
        }
        if (!parent.transform.IsIdentity()) transform = transform * parent.transform;
        flip_h ^= parent.flip_h;
        flip_v ^= parent.flip_v;
    }

    D2D1::Matrix3x2F Pixels(float width, float height) const {
        return D2D1::Matrix3x2F::Scale(1.f / width, 1.f / height) * transform *
               D2D1::Matrix3x2F::Scale(width, height);
    }
};

struct SlideGroup {
    SlideBox outer{0, 0, 1, 1}, child{0, 0, 0, 0};
    bool hidden = false;
    void Apply(SlideBox& box) const {
        if (child.w <= 0 || child.h <= 0 || outer.w <= 0 || outer.h <= 0) return;
        const double sx = outer.w / child.w, sy = outer.h / child.h;
        box.Place(outer, sx, sy, outer.x - child.x * sx, outer.y - child.y * sy);
    }
};

enum class SlidePhKind { None, Title, CenterTitle, Subtitle, Body };

enum class SlideScript : uint8_t { Unspecified, Hans, Hant, Jpan, Hang };

struct SlideTextStyle {
    double points = 0.0;
    int bold = -1; // inherit from the placeholder
    bool italic = false, underline = false, strike = false;
    bool italic_set = false, underline_set = false, strike_set = false;
    bool has_color = false;
    uint32_t rgb = 0;
    SlideScript script = SlideScript::Unspecified;
    std::wstring latin, east_asian;
    bool operator==(const SlideTextStyle&) const = default;
};

struct SlideTextRun {
    DWRITE_TEXT_RANGE range{};
    SlideTextStyle style;
};

struct SlideBullet {
    std::wstring symbol, face;
    bool specified = false;
};

struct SlidePara {
    SlideBullet bullet;
    std::wstring text;
    uint8_t align = 0; // 0=inherit, 1=center, 2=right, 3=left
    uint8_t level = 0;
    SlideTextStyle style;
    std::vector<SlideTextRun> runs;
};

struct SlideDefault {
    SlideBullet bullet;
    SlideTextStyle style;
    uint8_t align = 0;
};
using SlideLevels = std::map<uint8_t, SlideDefault>;

struct SlideTextFrame {
    double text_outline_pt = 0;
    uint32_t text_outline_rgb = 0;
    bool has_fill = false;
    uint32_t fill_rgb = 0;
    std::vector<SlidePara> paragraphs;
};

using SlideGeometry = presentation_geometry::Shape;
using SlideGradient = presentation_geometry::Gradient;

struct SlideFrame {
    SlideBox box;
    std::wstring placeholder_type;
    SlideGeometry geometry = SlideGeometry::Rectangle;
    presentation_paths::ShapePaths paths;
    bool explicit_geometry = false;
};

struct SlideShape : SlideTextFrame, SlideFrame {
    SlidePhKind kind = SlidePhKind::None;
    std::wstring placeholder;
    SlideGradient gradient;
    float opacity = 1.0f;
    bool has_line = false;
    uint32_t line_rgb = 0;
    double line_pt = 1.0;
    uint8_t anchor = 0;
    bool diagram_label = false;
    bool no_fill = false, no_line = false, has_width = false, has_anchor = false;
    bool legacy_frame = false;
    SlideLevels levels;
};

struct SlidePicture : SlideFrame {
    uint32_t legacy_id = 0;
    std::wstring rel_id, placeholder;
    double inset_l = 0.0, inset_t = 0.0, inset_r = 0.0, inset_b = 0.0;
    // DrawingML srcRect in fractions of the original image, before stretching.
    double left = 0.0, top = 0.0, right = 0.0, bottom = 0.0;
};

struct SlideCell : SlideTextFrame {
    size_t col_span = 1, row_span = 1;
    bool merged = false;
};

struct SlideTable {
    SlideBox box;
    std::vector<double> widths, heights;
    std::vector<std::vector<SlideCell>> rows;
};

struct SlideChart {
    SlideBox box;
    std::wstring rel_id;
};

struct SlideDiagram {
    SlideBox box;
    std::wstring rel_id, layout_id, colors_id;
};

struct SlideLayer {
    enum Kind { Shape, Picture, Table, Chart, Diagram } kind;
    size_t index;
};

struct SlidePage {
    std::vector<std::wstring> text;
    std::vector<std::wstring> diagram_text;
    std::wstring part_w, rendered_image;
    UINT rendered_edge = 0;
    bool rendered_partial = false, legacy_canvas = false;
};

struct SlideColorMap {
    std::array<uint8_t, 12> slots{};
    bool use_master = false;
};

struct Slide : SlidePage {
    // Legacy placeholder text points into the current slide's text-header list.
    std::vector<std::pair<size_t, uint32_t>> outline_refs;
    bool has_bg = false;
    uint32_t bg_rgb = 0xFFFFFF;
    SlideGradient bg_gradient;
    SlidePicture background;
    std::vector<SlideShape> shapes;
    std::vector<SlidePicture> pictures;
    std::vector<SlideTable> tables;
    std::vector<SlideChart> charts;
    std::vector<SlideDiagram> diagrams;
    bool show_master = true;
    SlideColorMap color_map;
    SlideLevels title_style, body_style, other_style;
    std::vector<SlideLayer> layers;
    bool has_text = false;
};

struct Rel {
    std::wstring target, type;
};

using SlideRels = std::map<std::wstring, Rel>;

struct DesignPart {
    Slide content;
    SlideRels rels;
    std::wstring parent;
    std::map<std::wstring, SlideFrame> placeholders;
    std::map<std::wstring, size_t> styles;
};
constexpr uint32_t kThemeFallback[] = {0xFFFFFF, 0xF3F5F8, 0x1F2328, 0x334155, 0x2563EB, 0xEA580C,
                                       0x64748B, 0xD97706, 0x0284C7, 0x16A34A, 0x0563C1, 0x954F72};
struct SlideThemeFonts {
    std::wstring latin, east_asian;
    std::map<SlideScript, std::wstring> scripts;
};

struct SlidePalette {
    SlideThemeFonts major, minor;
    std::array<uint32_t, 12> colors{};
    std::array<uint8_t, 12> mapping{};
    SlidePalette() { colors.fill(UINT32_MAX); }
    const wchar_t* Family(const std::wstring& name, SlideScript script) const {
        if (name.empty() || name.front() != L'+') return name.c_str();
        const auto& fonts = name.starts_with(L"+mj-") ? major : minor;
        if (name.ends_with(L"-lt")) return fonts.latin.c_str();
        if (!fonts.east_asian.empty()) return fonts.east_asian.c_str();
        auto face = fonts.scripts.find(script);
        return face == fonts.scripts.end() ? L"" : face->second.c_str();
    }
    void Map(const SlideColorMap& map) {
        for (size_t i = 0; i < mapping.size(); ++i)
            if (map.slots[i]) mapping[i] = map.slots[i];
    }
    uint32_t Resolve(uint32_t rgb) const {
        uint32_t slot = rgb >> 24;
        if (!slot || slot > 16) return rgb & 0xffffffu;
        // Slots 13..16 are bg1, bg2, tx1, tx2. Direct lt*/dk* references
        // always name a physical theme color and bypass the mapping.
        if (slot > 4) {
            if (slot > 12) slot -= 12;
            if (mapping[slot - 1]) slot = mapping[slot - 1];
        }
        return colors[slot - 1] != UINT32_MAX ? colors[slot - 1] : kThemeFallback[slot - 1];
    }
};
struct LegacyDeck;
struct PptxSession {
    std::wstring path;
    PreviewFileStamp stamp{};
    double slide_w_pt = 720.0;
    double slide_h_pt = 540.0;
    std::vector<SlidePage> slides;
    std::shared_ptr<LegacyDeck> legacy;
    Slide drawing;
    uint32_t drawing_bytes = 0;
    bool drawing_partial = false, indexed = false;
    PreviewImageCache image_cache;
    std::map<std::wstring, DesignPart> designs;
    std::map<std::wstring, SlidePalette> themes;
    size_t total = 0;
    uint32_t read = 0;
    bool cut = false;
    size_t layout_bytes = 0;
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
std::wstring DiagramRelation(IXmlReader* r, const wchar_t* key) {
    auto id = Attr(r, key, L"http://schemas.openxmlformats.org/officeDocument/2006/relationships");
    if (id.empty()) id = Attr(r, key, L"http://purl.oclc.org/ooxml/officeDocument/relationships");
    if (id.size() > 256) id.clear();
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
constexpr std::array<std::wstring_view, 12> kThemeSlots{
    L"lt1", L"lt2", L"dk1", L"dk2", L"accent1", L"accent2", L"accent3", L"accent4",
    L"accent5", L"accent6", L"hlink", L"folHlink"};

// Keep the scheme index alongside its RGB fallback until the slide's master is known.
bool ParseSchemeRgb(std::wstring_view name, uint32_t& rgb) {
    constexpr std::wstring_view logical[] = {L"bg1", L"bg2", L"tx1", L"tx2"};
    for (uint32_t i = 0; i < std::size(logical); ++i) {
        if (logical[i] == name) {
            rgb = ((i + 13) << 24) | kThemeFallback[i];
            return true;
        }
    }
    for (uint32_t i = 0; i < kThemeSlots.size(); ++i) {
        if (kThemeSlots[i] == name) {
            rgb = ((i + 1) << 24) | kThemeFallback[i];
            return true;
        }
    }
    return false;
}

double ToDouble(const std::wstring& s) {
    return s.empty() ? 0.0 : std::wcstod(s.c_str(), nullptr);
}
bool XmlTrue(const std::wstring& s) { return s == L"1" || s == L"true" || s == L"on"; }

bool ValidTypeface(const std::wstring& name) {
    return !name.empty() && name.size() <= 128 &&
           (name.front() != L'+' || name == L"+mj-lt" || name == L"+mn-lt" ||
            name == L"+mj-ea" || name == L"+mn-ea");
}

SlideScript EastAsianScript(std::wstring_view lang) {
    if (lang == L"Hant" || lang.starts_with(L"zh-Hant") || lang == L"zh-TW" ||
        lang == L"zh-HK" || lang == L"zh-MO") return SlideScript::Hant;
    if (lang == L"Hans" || lang.starts_with(L"zh-")) return SlideScript::Hans;
    if (lang == L"Jpan" || lang.starts_with(L"ja-")) return SlideScript::Jpan;
    if (lang == L"Hang" || lang.starts_with(L"ko-")) return SlideScript::Hang;
    return SlideScript::Unspecified;
}

void ReadStyleAttributes(IXmlReader* r, SlideTextStyle& style) {
    auto script = EastAsianScript(Attr(r, L"lang"));
    if (script == SlideScript::Unspecified) script = EastAsianScript(Attr(r, L"altLang"));
    if (script != SlideScript::Unspecified) style.script = script;
    const double sz = ToDouble(Attr(r, L"sz")) / 100.0;
    if (sz > 0.0 && sz <= 4000.0) style.points = sz;
    if (const auto b = Attr(r, L"b"); !b.empty()) style.bold = XmlTrue(b) ? 1 : 0;
    if (const auto i = Attr(r, L"i"); !i.empty()) { style.italic = XmlTrue(i); style.italic_set = true; }
    if (const auto u = Attr(r, L"u"); !u.empty()) { style.underline = u != L"none"; style.underline_set = true; }
    if (const auto st = Attr(r, L"strike"); !st.empty()) { style.strike = st != L"noStrike"; style.strike_set = true; }
}

double CropFraction(const std::wstring& value) {
    const double v = ToDouble(value);
    if (!std::isfinite(v)) return 0;
    return v / (value.ends_with(L'%') ? 100.0 : 100000.0);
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

// A bitmap belongs to one Direct2D target. Placements may share pixels, but
// each one is drawn at its original position in the slide's shape tree.
struct SlideResources {
    struct Source {
        std::vector<uint8_t> bytes;
        ComPtr<ID2D1Bitmap> bitmap;
        size_t uses = 0;
        bool failed = false;
        double extent_x = 0, extent_y = 0;

        void Use(const SlidePicture& pic) {
            ++uses;
            // Reuse at the largest placement, including the part hidden by
            // cropping. A subsequent full-size copy must not use a tiny logo.
            extent_x = (std::max)(extent_x, pic.box.w / (std::max)(0.001, 1.0 - pic.left - pic.right));
            extent_y = (std::max)(extent_y, pic.box.h / (std::max)(0.001, 1.0 - pic.top - pic.bottom));
        }

        UINT Edge(float w, float h) const {
            const double pixels = (std::max)(extent_x * w, extent_y * h);
            return static_cast<UINT>(std::clamp(std::ceil(pixels * 1.25), 128.0, 4096.0));
        }
    };
    std::vector<std::string> parts;
    std::vector<Source> sources;
    struct Item { const Slide* source; SlideLayer layer; };
    std::vector<Item> layers;
    const SlidePicture* background = nullptr;
    std::map<const SlideChart*, std::string> chart_parts;
    std::vector<Slide> diagrams;
    SlidePalette palette;
    uint32_t paper = 0xffffff;
    const SlideGradient* paper_gradient = nullptr;
    presentation_paths::PageBudget path_budget;
    bool painted = false;
    void Place(const SlidePicture& pic, const SlideRels& rels, const std::wstring& dir);
    std::map<const SlidePicture*, size_t> placements;
    size_t cache_bytes = 0;

    void Prepare(const std::wstring& path);
    bool Draw(const std::wstring& path, const SlidePicture& pic, IWICImagingFactory* wic,
              ID2D1RenderTarget* rt, float w, float h);
};

void DrawSlideText(ID2D1RenderTarget* rt, const SlideTextFrame& frame, D2D1_RECT_F dst,
                   SlidePhKind kind, uint32_t surface, float scale, float unit, uint8_t anchor, bool cell,
                   const SlidePalette& palette, bool auto_fit = false) {
    const float width = dst.right - dst.left, height = dst.bottom - dst.top;
    if (frame.paragraphs.empty() || width <= 0.0f || height <= 0.0f) return;
    const bool title = kind == SlidePhKind::Title || kind == SlidePhKind::CenterTitle;
    const bool center = kind == SlidePhKind::CenterTitle || kind == SlidePhKind::Subtitle;
    const bool dark = Luminance(surface) < 0.45;
    const uint32_t fallback = dark ? 0xF8FAFCu : (title ? 0x111827u : cell ? 0x1E293Bu : 0x334155u);
    const auto weight = [title](const SlideTextStyle& style) {
        return (style.bold < 0 ? title : style.bold != 0) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    };
    const auto font_size = [=](const SlideTextStyle& style) {
        const double pt = style.points > 0.0 ? style.points : cell ? 12.0 : DefaultPhPoints(kind);
        return (std::clamp)(static_cast<float>(pt) * scale, 1.0f, 4096.0f);
    };
    struct Line {
        ComPtr<IDWriteTextLayout> layout;
        ComPtr<ID2D1SolidColorBrush> ink;
        float offset = 0.0f;
    };
    std::vector<Line> lines;
    float y = 0.0f, bottom = 0.0f;
    for (const auto& para : frame.paragraphs) {
        if (y >= height) break;
        if (para.text.empty()) {
            y += (std::max)(8.0f * unit, 12.0f * scale);
            continue;
        }
        const auto& base = para.style;
        const float px = font_size(base);
        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(SlideDWrite()->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight(base),
                base.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, px, L"zh-cn", &fmt))) continue;
        if (para.align == 1 || (!para.align && center)) fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        else if (para.align == 2) fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        Line line;
        line.offset = y;
        // Decorate only the visual text. Search stays verbatim and its run
        // offsets still refer to the unprefixed paragraph.
        std::wstring decorated;
        if (!para.bullet.symbol.empty()) decorated = para.bullet.symbol + L"\u2002" + para.text;
        const auto& text = decorated.empty() ? para.text : decorated;
        const auto range_of = [&](const SlideTextRun& run) {
            auto range = run.range;
            range.startPosition += static_cast<UINT32>(text.size() - para.text.size());
            return range;
        };
        const UINT32 length = static_cast<UINT32>(text.size());
        const float available = height - y;
        if (FAILED(SlideDWrite()->CreateTextLayout(text.c_str(), length, fmt.Get(), width,
                                                   available, &line.layout)) ||
            FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(base.has_color ? palette.Resolve(base.rgb) : fallback), &line.ink)))
            continue;

        // DirectWrite ranges count UTF-16 code units. Apply runs after the
        // paragraph defaults so a later non-bold run can override a title.
        auto apply_style = [&](const SlideTextStyle& style, DWRITE_TEXT_RANGE range) {
            if (!range.length) return;
            auto* layout = line.layout.Get();
            layout->SetFontWeight(weight(style.bold < 0 ? base : style), range);
            const bool italic = style.italic_set ? style.italic : base.italic;
            layout->SetFontStyle(italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, range);
            layout->SetFontSize(style.points ? font_size(style) : px, range);
            layout->SetUnderline(style.underline_set ? style.underline : base.underline, range);
            layout->SetStrikethrough(style.strike_set ? style.strike : base.strike, range);
            if (style.has_color && (!base.has_color || style.rgb != base.rgb)) {
                ComPtr<ID2D1SolidColorBrush> ink;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(palette.Resolve(style.rgb)), &ink)))
                    layout->SetDrawingEffect(ink.Get(), range);
            }
            const auto script = style.script == SlideScript::Unspecified ? base.script : style.script;
            const auto* latin = palette.Family(style.latin, script);
            if (*latin) layout->SetFontFamilyName(latin, range);
            // Reapply inherited East Asian fonts after a Latin override on a mixed run.
            const auto* family = palette.Family(style.east_asian.empty() ? base.east_asian : style.east_asian, script);
            if (!*family) return;
            const auto east_asian = [](wchar_t c) {
                return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) ||
                       (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF);
            };
            const UINT32 end = range.startPosition + range.length;
            for (UINT32 i = range.startPosition; i < end;) {
                if (!east_asian(text[i])) { ++i; continue; }
                const UINT32 start = i++;
                while (i < end && east_asian(text[i])) ++i;
                layout->SetFontFamilyName(family, {start, i - start});
            }
        };
        if (base.underline || base.strike || !base.latin.empty() || !base.east_asian.empty())
            apply_style(base, {0, length});
        for (const auto& run : para.runs) apply_style(run.style, range_of(run));
        if (!decorated.empty()) {
            const auto* face = palette.Family(para.bullet.face, base.script);
            if (*face) line.layout->SetFontFamilyName(face, {0, static_cast<UINT32>(para.bullet.symbol.size())});
        }
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(line.layout->GetMetrics(&metrics))) continue;
        if (auto_fit) {
            float size = px;
            for (int step = 0; step < 10 && (metrics.height > available || metrics.width > width); ++step) {
                if (IsCurrentRequestCancelled()) return;
                size = (std::max)(1.f, size * .84f);
                if (FAILED(line.layout->SetFontSize(size, {0, length}))) break;
                for (const auto& run : para.runs)
                    if (run.style.points)
                        line.layout->SetFontSize((std::max)(1.f, font_size(run.style) * size / px), range_of(run));
                if (FAILED(line.layout->GetMetrics(&metrics)) || size == 1.f) break;
            }
        } else if (frame.paragraphs.size() == 1 && metrics.height > available * 1.08f) {
            const float fit = (std::max)(0.62f, std::sqrt(available / metrics.height));
            line.layout->SetFontSize(px * fit, {0, length});
            for (const auto& run : para.runs)
                line.layout->SetFontSize((run.style.points ? font_size(run.style) : px) * fit, range_of(run));
            line.layout->GetMetrics(&metrics);
        }
        bottom = y + metrics.height;
        y = bottom + px * 0.25f;
        lines.push_back(std::move(line));
    }
    const float gap = (std::max)(0.0f, height - bottom);
    const float top = dst.top + (anchor == 1 ? gap * 0.5f : anchor == 2 ? gap : 0.0f);
    rt->PushAxisAlignedClip(dst, D2D1_ANTIALIAS_MODE_ALIASED);
    ComPtr<ID2D1SolidColorBrush> outline;
    if (frame.text_outline_pt > 0)
        rt->CreateSolidColorBrush(D2D1::ColorF(palette.Resolve(frame.text_outline_rgb)), &outline);
    for (const auto& line : lines) {
        if (outline) {
            const float radius = static_cast<float>(frame.text_outline_pt) * scale;
            for (int j = 0; j < 8; ++j) {
                const float angle = static_cast<float>(j) * std::numbers::pi_v<float> / 4;
                rt->DrawTextLayout(D2D1::Point2F(dst.left + radius * std::cos(angle),
                                   top + line.offset + radius * std::sin(angle)), line.layout.Get(),
                                   outline.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        rt->DrawTextLayout(D2D1::Point2F(dst.left, top + line.offset), line.layout.Get(), line.ink.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    rt->PopAxisAlignedClip();
}

std::vector<float> TableEdges(const std::vector<double>& sizes, size_t count, float start, float end) {
    double sum = 0.0;
    if (sizes.size() == count) {
        for (double value : sizes) {
            if (value <= 0 || !std::isfinite(value)) { sum = 0; break; }
            sum += value;
        }
    }
    const bool measured = sum > 0 && std::isfinite(sum);
    std::vector<float> edges{start};
    double position = 0;
    for (size_t i = 0; i < count; ++i) {
        position += measured ? sizes[i] / sum : 1.0 / static_cast<double>(count);
        edges.push_back(start + static_cast<float>(position) * (end - start));
    }
    return edges;
}

bool DrawSlideChart(const std::wstring& path, const std::string& part, size_t& budget,
                    ID2D1RenderTarget* rt, D2D1_RECT_F box, float unit, const SlidePalette& palette);

bool CreateOfficeCanvas(IWICImagingFactory* wic, UINT w, UINT h, ComPtr<IWICBitmap>& bitmap,
                        ComPtr<ID2D1RenderTarget>& rt) {
    if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bitmap)))
        return false;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(SlideD2D()->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt))) return false;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
}

bool EncodeOfficeCanvas(IWICImagingFactory* wic, IWICBitmap* bitmap, UINT w, UINT h,
                        std::vector<unsigned char>& png_out) {
    if (IsCurrentRequestCancelled()) return false;
#if PULSE_HAS_RUST_ARCHIVE
    if (slide_png::TryEncode(bitmap, w, h, png_out)) return true;
    if (IsCurrentRequestCancelled()) return false;
#endif
    // WIC fallback for builds without the native library or a failed bitmap lock.
    ComPtr<IStream> mem;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem))) return false;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(mem.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h)))
        return false;
    // Clear always starts with opaque paper. Every pixel after compositing
    // therefore has alpha 255, so encode the same RGB values without that plane.
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&pf)) || FAILED(frame->WriteSource(bitmap, nullptr)) ||
        FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return false;

    STATSTG stat{};
    if (FAILED(mem->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart < 8 ||
        stat.cbSize.QuadPart > (72ull << 20))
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

bool RenderSlideToPng(const std::wstring& path, double width_pt, double height_pt,
                      UINT edge, SlideResources& resources, std::vector<unsigned char>& png_out, bool& missing_content) {
    png_out.clear();
    if (!SlideD2D() || !SlideDWrite()) return false;
    IWICImagingFactory* const wic = codec_utils::SharedWicFactory();
    if (!wic) return false;
    const double aspect = (std::clamp)(width_pt / (std::max)(1.0, height_pt), 0.5, 3.0);
    const UINT w = aspect >= 1.0 ? edge : static_cast<UINT>(std::lround(edge * aspect));
    const UINT h = aspect >= 1.0 ? static_cast<UINT>(std::lround(edge / aspect)) : edge;
    if (!w || !h) return false;

    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> rt;
    if (!CreateOfficeCanvas(wic, w, h, bitmap, rt)) return false;

    const float W = static_cast<float>(w);
    const float H = static_cast<float>(h);
    const float scale = W / static_cast<float>((std::max)(1.0, width_pt));
    const auto& palette = resources.palette;
    const uint32_t bg = resources.paper;

    auto make_brush = [&](uint32_t rgb, float alpha = 1.0f) {
        ComPtr<ID2D1SolidColorBrush> b;
        rt->CreateSolidColorBrush(D2D1::ColorF(rgb, alpha), &b);
        return b;
    };

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(bg));
    const auto resolve = [&](uint32_t rgb) { return palette.Resolve(rgb); };
    if (resources.paper_gradient) {
        const auto rect = D2D1::RectF(0, 0, W, H);
        if (auto fill = resources.paper_gradient->Brush(rt.Get(), rect, resolve)) {
            rt->Clear(D2D1::ColorF(0xffffffu));
            rt->FillRectangle(rect, fill.Get());
        } else missing_content = true;
    }

    const float unit = static_cast<float>(edge) / static_cast<float>(kSlideBaseEdge);
    auto bounds = [W, H](SlideBox box) {
        return D2D1::RectF(static_cast<float>(box.x) * W, static_cast<float>(box.y) * H,
                           static_cast<float>(box.x + box.w) * W, static_cast<float>(box.y + box.h) * H);
    };
    auto draw_table = [&](const SlideTable& tbl) {
        if (tbl.rows.empty() || !tbl.box.Valid()) return;
        size_t cols = 0;
        for (const auto& row : tbl.rows) cols = (std::max)(cols, row.size());
        if (!cols) return;
        const auto dst = bounds(tbl.box);
        const auto x = TableEdges(tbl.widths, cols, dst.left, dst.right);
        const auto y = TableEdges(tbl.heights, tbl.rows.size(), dst.top, dst.bottom);
        const bool dark = Luminance(bg) < 0.45;
        const uint32_t header = dark ? 0x334155u : 0xE8EEF5u;
        const uint32_t body = dark ? 0x1E293Bu : 0xFFFFFFu;
        auto border = make_brush(dark ? 0x475569u : 0xCBD5E1u);
        for (size_t r = 0; r < tbl.rows.size(); ++r) {
            for (size_t c = 0; c < tbl.rows[r].size(); ++c) {
                const auto& cell = tbl.rows[r][c];
                if (cell.merged) continue;
                const size_t right = (std::min)(cols, c + cell.col_span);
                const size_t next = (std::min)(tbl.rows.size(), r + cell.row_span);
                const auto rect = D2D1::RectF(x[c], y[r], x[right], y[next]);
                const uint32_t rgb = cell.has_fill ? palette.Resolve(cell.fill_rgb) : r == 0 ? header : body;
                if (auto fill = make_brush(rgb, cell.has_fill || !r ? 1.0f : 0.92f))
                    rt->FillRectangle(rect, fill.Get());
                if (border) rt->DrawRectangle(rect, border.Get(), unit);
                const auto inner = D2D1::RectF(rect.left + 4 * unit, rect.top + unit,
                                                rect.right - 4 * unit, rect.bottom - unit);
                DrawSlideText(rt.Get(), cell, inner, SlidePhKind::None, rgb, scale, unit, 1, true, palette);
            }
        }
    };
    auto draw_shape = [&](const SlideShape& shape) {
        const bool is_line = shape.geometry == SlideGeometry::Line;
        if (is_line && shape.box.x < 0) return;
        const bool placed = shape.box.Valid(shape.paths != nullptr) || is_line;
        const auto dst = bounds(placed ? shape.box : DefaultPhBox(shape.kind));
        const float width = dst.right - dst.left, height = dst.bottom - dst.top;
        if (!is_line && !shape.paths && (width <= 0 || height <= 0)) return;
        ComPtr<ID2D1Brush> fill;
        if (shape.has_fill && !is_line) {
            fill = shape.gradient.Brush(rt.Get(), dst, resolve);
            if (!fill) {
                if (!shape.gradient.stops.empty()) missing_content = true;
                fill = make_brush(palette.Resolve(shape.fill_rgb), shape.opacity);
            }
        }
        ComPtr<ID2D1SolidColorBrush> line;
        if (shape.has_line) line = make_brush(palette.Resolve(shape.line_rgb));
        const float stroke = (std::max)(0.5f, static_cast<float>(shape.line_pt) * scale);
        if (shape.paths && (!placed || shape.paths->empty())) {
            missing_content = true;
        } else if (shape.paths) {
            // A path may provide only the fill or only the stroke. Paint them
            // in document order so later paths can overlap earlier strokes.
            for (const auto& part : *shape.paths) {
                if (IsCurrentRequestCancelled()) return;
                if (!(part.fill && fill) && !(part.stroke && line)) continue;
                auto outline = part.Outline(SlideD2D(), dst, resources.path_budget);
                if (!outline) { missing_content = true; continue; }
                if (part.fill && fill) rt->FillGeometry(outline.Get(), fill.Get());
                if (part.stroke && line) rt->DrawGeometry(outline.Get(), line.Get(), stroke);
            }
        } else {
            auto outline = presentation_geometry::Outline(SlideD2D(), shape.geometry, dst);
            if (!outline && shape.geometry != SlideGeometry::Rectangle && !is_line) missing_content = true;
            if (fill) {
                if (outline) rt->FillGeometry(outline.Get(), fill.Get());
                else rt->FillRectangle(dst, fill.Get());
            }
            if (line) {
                if (outline) rt->DrawGeometry(outline.Get(), line.Get(), stroke);
                else if (is_line)
                    rt->DrawLine(D2D1::Point2F(dst.left, dst.top), D2D1::Point2F(dst.right, dst.bottom),
                                 line.Get(), stroke);
                else rt->DrawRectangle(dst, line.Get(), stroke);
            }
        }
        const float pad = shape.legacy_frame ? 7.2f * scale :
                          shape.diagram_label ? width * .07f : (shape.has_fill ? 10.0f : 4.0f) * unit;
        const float inset = shape.diagram_label ? height * .06f : 0;
        const float top_pad = shape.legacy_frame ? 3.6f * scale : shape.diagram_label ? inset : 4 * unit;
        const auto inner = D2D1::RectF(dst.left + pad, dst.top + top_pad,
                                       dst.right - pad, dst.bottom - inset);
        if ((shape.box.flip_h || shape.box.flip_v) && !shape.paragraphs.empty()) {
            // Flipping the shape must not mirror its text.
            const auto center = D2D1::Point2F((dst.left + dst.right) * .5f, (dst.top + dst.bottom) * .5f);
            const auto undo = D2D1::Matrix3x2F::Scale(shape.box.flip_h ? -1.f : 1.f,
                                                     shape.box.flip_v ? -1.f : 1.f, center);
            rt->SetTransform(undo * shape.box.Pixels(W, H));
        }
        DrawSlideText(rt.Get(), shape, inner, shape.kind, shape.has_fill ? palette.Resolve(shape.fill_rgb) : bg,
                      scale, unit, shape.anchor, false, palette, shape.diagram_label);
    };
    bool painted = resources.painted;
    auto draw_picture = [&](const SlidePicture& pic) {
        if (resources.Draw(path, pic, wic, rt.Get(), W, H)) painted = true;
        else missing_content = true;
    };
    if (resources.background) draw_picture(*resources.background);
    size_t chart_budget = presentation_chart::kPageBytes;
    for (const auto& [source, layer] : resources.layers) {
        const auto& slide = *source;
        if (IsCurrentRequestCancelled()) break;
        const auto& box = layer.kind == SlideLayer::Shape ? slide.shapes[layer.index].box :
                          layer.kind == SlideLayer::Picture ? slide.pictures[layer.index].box :
                          layer.kind == SlideLayer::Table ? slide.tables[layer.index].box :
                          layer.kind == SlideLayer::Chart ? slide.charts[layer.index].box :
                          slide.diagrams[layer.index].box;
        const bool transformed = !box.transform.IsIdentity();
        if (transformed) {
            const auto matrix = box.Pixels(W, H);
            if (!std::isfinite(matrix._11) || !std::isfinite(matrix._12) ||
                !std::isfinite(matrix._21) || !std::isfinite(matrix._22) ||
                !std::isfinite(matrix._31) || !std::isfinite(matrix._32)) {
                missing_content = true;
                continue;
            }
            rt->SetTransform(matrix);
        }
        switch (layer.kind) {
        case SlideLayer::Shape: draw_shape(slide.shapes[layer.index]); break;
        case SlideLayer::Picture: draw_picture(slide.pictures[layer.index]); break;
        case SlideLayer::Table: draw_table(slide.tables[layer.index]); break;
        case SlideLayer::Chart: {
            const auto& chart = slide.charts[layer.index];
            const auto part = resources.chart_parts.find(&chart);
            if (part != resources.chart_parts.end() &&
                DrawSlideChart(path, part->second, chart_budget, rt.Get(), bounds(chart.box), unit, palette))
                painted = true;
            else missing_content = true;
            break;
        }
        case SlideLayer::Diagram: missing_content = true; break; // no usable cached drawing
        }
        if (transformed || box.flip_h || box.flip_v) rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }
    if (!painted || IsCurrentRequestCancelled()) {
        rt->EndDraw();
        return false;
    }

    // Subtle 1px border frame so white slides separate cleanly on light backgrounds.
    if (auto frame_brush = make_brush(Luminance(bg) < 0.45 ? 0x475569u : 0xCBD5E1u)) {
        rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), frame_brush.Get(), 1.0f);
    }

    if (FAILED(rt->EndDraw())) return false;
    rt.Reset();

    return EncodeOfficeCanvas(wic, bitmap.Get(), w, h, png_out);
}

bool Xml(const std::vector<uint8_t>& bytes, const XmlVisitor& visit) {
    const auto create = codec_utils::CreateXmlReaderProc();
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
    size_t nodes = 0;
    while ((hr = reader->Read(&type)) == S_OK) {
        if ((nodes++ % 256) == 0 && IsCurrentRequestCancelled()) return false;
        const wchar_t* p = nullptr;
        UINT n = 0;
        reader->GetLocalName(&p, &n);
        visit(reader.Get(), type, p ? std::wstring_view(p, n) : std::wstring_view{});
    }
    return hr == S_FALSE;
}

bool DrawOfficeChart(const std::vector<uint8_t>& bytes, ID2D1RenderTarget* rt, D2D1_RECT_F box,
                     float unit, const SlidePalette& palette) {
    presentation_chart::Tree tree;
    if (!Xml(bytes, [&](IXmlReader* r, XmlNodeType t, std::wstring_view name) {
            tree.Visit(r, t, name, Attr);
        }) || IsCurrentRequestCancelled()) return false;
    presentation_chart::Model model;
    auto color = [&](const presentation_chart::Node& fill, uint32_t& rgb) {
        if (ParseHexRgb(fill[L"srgbClr"].value, rgb)) return true;
        if (!ParseSchemeRgb(fill[L"schemeClr"].value, rgb)) return false;
        rgb = palette.Resolve(rgb);
        return true;
    };
    return presentation_chart::Parse(tree, model, color) &&
           presentation_chart::Painter(rt).Draw(SlideDWrite(), model, box, unit);
}

bool DrawSlideChart(const std::wstring& path, const std::string& part, size_t& budget,
                    ID2D1RenderTarget* rt, D2D1_RECT_F box, float unit, const SlidePalette& palette) {
    if (part.empty() || !budget || IsCurrentRequestCancelled()) return false;
    std::vector<uint8_t> bytes;
    const size_t limit = (std::min)(presentation_chart::kPartBytes, budget);
    if (!ReadZipEntry(path, part, limit, bytes, nullptr)) return false;
    budget -= bytes.size();
    return DrawOfficeChart(bytes, rt, box, unit, palette);
}

bool RenderWorksheetChart(const std::vector<unsigned char>& bytes, unsigned w, unsigned h,
                          const std::vector<unsigned>& theme, std::vector<unsigned char>& png) {
    png.clear();
    if (w < 64 || h < 64 || w > 2400 || h > 2400 || bytes.empty() ||
        bytes.size() > presentation_chart::kPartBytes || IsCurrentRequestCancelled() ||
        !SlideD2D() || !SlideDWrite()) return false;
    auto* wic = codec_utils::SharedWicFactory();
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> rt;
    if (!wic || !CreateOfficeCanvas(wic, w, h, bitmap, rt)) return false;

    // Sheet themes alternate light and dark. Slide palettes group the pairs.
    SlidePalette palette;
    for (size_t i = 0; i < palette.colors.size() && i < theme.size(); ++i) {
        const size_t slot = i == 1 ? 2 : i == 2 ? 1 : i;
        if (theme[i] != UINT32_MAX) palette.colors[slot] = theme[i] & 0xffffffu;
    }
    const auto box = D2D1::RectF(0, 0, static_cast<float>(w), static_cast<float>(h));
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(D2D1::ColorF::White));
    const bool drawn = DrawOfficeChart(bytes, rt.Get(), box, 3.0f, palette);
    if (FAILED(rt->EndDraw()) || !drawn || IsCurrentRequestCancelled()) return false;
    rt.Reset();
    return EncodeOfficeCanvas(wic, bitmap.Get(), w, h, png);
}

// Table-only readers do not link the Direct2D presentation renderer.
struct RegisterWorksheetCharts {
    RegisterWorksheetCharts() {
        xlsx::g_chart_renderer = RenderWorksheetChart;
        xlsx::g_chart_render_batch = xlsx::RenderChartBatch;
    }
} g_register_worksheet_charts;

bool Rels(const std::vector<uint8_t>& bytes, std::map<std::wstring, Rel>& rels) {
    bool valid = true;
    return Xml(bytes,
               [&](IXmlReader* r, XmlNodeType t, std::wstring_view n) {
                   if (t != XmlNodeType_Element || n != L"Relationship") return;
                   const auto mode = Attr(r, L"TargetMode");
                   if (!mode.empty() && mode != L"Internal") return;
                   auto id = Attr(r, L"Id");
                   if (id.empty() || !rels.emplace(id, Rel{Attr(r, L"Target"), Attr(r, L"Type")}).second)
                       valid = false;
               }) &&
           valid;
}

ComPtr<ID2D1Bitmap> DecodeSlidePicture(IWICImagingFactory* wic, ID2D1RenderTarget* rt,
                                      std::vector<uint8_t>& bytes, bool legacy, UINT edge) {
    // The WIC stream borrows the member until CreateBitmapFromWicBitmap copies the pixels.
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    ComPtr<ID2D1Bitmap> bitmap;
    UINT width = 0, height = 0;
    if (!office_art::MetafileExtension(bytes).empty()) {
        UINT stride = 0;
        std::vector<uint8_t> pixels;
        const auto props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (!RasterizeSlideMetafile(bytes, edge, pixels, width, height, stride) ||
            IsCurrentRequestCancelled() ||
            FAILED(rt->CreateBitmap(D2D1::SizeU(width, height), pixels.data(), stride, props, &bitmap)))
            return {};
        return bitmap;
    }
    if (bytes.empty() || FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(bytes.data(), static_cast<DWORD>(bytes.size()))) ||
        FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) ||
        (legacy && (FAILED(frame->GetSize(&width, &height)) || !width || !height ||
                    width > 16384 || height > 16384 || uint64_t{width} * height > (64u << 20))) ||
        FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
        FAILED(rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &bitmap)))
        return {};
    return bitmap;
}

bool DrawSlidePicture(ID2D1RenderTarget* rt, ID2D1Bitmap* bitmap, const SlidePicture& pic, float w, float h,
                      presentation_paths::PageBudget& path_budget) {
    if (!pic.box.Valid()) return false;
    const auto frame = D2D1::RectF(
        static_cast<float>(pic.box.x) * w, static_cast<float>(pic.box.y) * h,
        static_cast<float>(pic.box.x + pic.box.w) * w, static_cast<float>(pic.box.y + pic.box.h) * h);
    D2D1_RECT_F dst = frame;
    const bool insets = pic.inset_l != 0 || pic.inset_t != 0 || pic.inset_r != 0 || pic.inset_b != 0;
    if (!insets && !pic.paths && pic.geometry == SlideGeometry::Rectangle &&
        pic.left == 0 && pic.top == 0 && pic.right == 0 && pic.bottom == 0) {
        rt->DrawBitmap(bitmap, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    }
    if (insets) {
        const float width = frame.right - frame.left, height = frame.bottom - frame.top;
        dst.left += static_cast<float>(pic.inset_l) * width;
        dst.top += static_cast<float>(pic.inset_t) * height;
        dst.right -= static_cast<float>(pic.inset_r) * width;
        dst.bottom -= static_cast<float>(pic.inset_b) * height;
        if (!std::isfinite(dst.right - dst.left) || !std::isfinite(dst.bottom - dst.top)) return false;
    }
    const auto size = bitmap->GetSize();
    D2D1_RECT_F src = D2D1::RectF(0, 0, size.width, size.height);
    auto crop = [](double start, double end, float& a, float& b, float& lo, float& hi) {
        const double extent = 1.0 - start - end;
        if (extent <= 0.0 || start >= 1.0 || end >= 1.0) return false;
        // Negative insets leave the corresponding part of the destination uncovered.
        const double span = hi - lo;
        if (start < 0) lo += static_cast<float>(span * (-start / extent));
        if (end < 0) hi -= static_cast<float>(span * (-end / extent));
        if (start > 0) a = static_cast<float>(start * b);
        if (end > 0) b = static_cast<float>((1.0 - end) * b);
        return a < b && lo < hi;
    };
    if (!crop(pic.left, pic.right, src.left, src.right, dst.left, dst.right) ||
        !crop(pic.top, pic.bottom, src.top, src.bottom, dst.top, dst.bottom)) return false;
    // Negative fillRect insets enlarge the destination, but must not draw
    // outside the frame. Clip source and destination together before rotation.
    if (insets) {
        const auto clip = [](float lo, float hi, float& x, float& y, float& a, float& b) {
            const float ratio = (b - a) / (y - x);
            if (x < lo) { a += (lo - x) * ratio; x = lo; }
            if (y > hi) { b -= (y - hi) * ratio; y = hi; }
            return x < y && a < b;
        };
        if (!clip(frame.left, frame.right, dst.left, dst.right, src.left, src.right) ||
            !clip(frame.top, frame.bottom, dst.top, dst.bottom, src.top, src.bottom)) return false;
    }
    ComPtr<ID2D1Layer> layer;
    ComPtr<ID2D1Geometry> mask;
    if (pic.paths || pic.geometry != SlideGeometry::Rectangle) {
        mask = pic.paths ? presentation_paths::Mask(SlideD2D(), *pic.paths, frame, path_budget)
                         : presentation_geometry::Outline(SlideD2D(), pic.geometry, frame);
        if (!mask || FAILED(rt->CreateLayer(nullptr, &layer))) return false;
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), mask.Get()), layer.Get());
    }
    rt->DrawBitmap(bitmap, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
    if (layer) rt->PopLayer();
    return true;
}

void SlideResources::Place(const SlidePicture& pic, const SlideRels& rels, const std::wstring& dir) {
    const auto it = rels.find(pic.rel_id);
    if (it == rels.end() || it->second.target.empty() || !it->second.type.ends_with(L"/image") ||
        it->second.target.find(L':') != std::wstring::npos) return;
    auto part = ToUtf8(ResolvePartName(dir, it->second.target));
    const size_t i = static_cast<size_t>(std::find(parts.begin(), parts.end(), part) - parts.begin());
    if (i == parts.size()) {
        parts.push_back(std::move(part));
        sources.emplace_back();
    }
    sources[i].Use(pic);
    placements.emplace(&pic, i);
}

void SlideResources::Prepare(const std::wstring& path) {
    // ZIP order can differ from z-order. Recover unread members individually if a
    // damaged or oversized sibling interrupted the batch.
    if (parts.size() > 1) {
        size_t buffered = 0;
        VisitZipEntries(path, parts, kMediaLimit, [&](size_t i, const auto& data) {
            if (data.size() > kTotalLimit - kMediaLimit - buffered) return false;
            buffered += data.size();
            sources[i].bytes = data;
            return true;
        });
    }
}

bool SlideResources::Draw(const std::wstring& path, const SlidePicture& pic, IWICImagingFactory* wic,
                       ID2D1RenderTarget* rt, float w, float h) {
    const auto found = placements.find(&pic);
    if (found == placements.end()) return false;
    const size_t i = found->second;
    auto& source = sources[i];
    if (source.failed) return false;
    ComPtr<ID2D1Bitmap> bitmap = source.bitmap;
    if (!bitmap) {
        const bool legacy = pic.legacy_id != 0;
        if (!source.bytes.empty() || (!legacy && i < parts.size() &&
            ReadZipEntry(path, parts[i], kMediaLimit, source.bytes, nullptr)))
            bitmap = DecodeSlidePicture(wic, rt, source.bytes, legacy, source.Edge(w, h));
        // A second placement may need to decode the same blip again when the
        // bitmap exceeds the per-target cache. It is not a ZIP member.
        if (!legacy || source.uses <= 1) std::vector<uint8_t>{}.swap(source.bytes);
        if (!bitmap) {
            source.failed = true;
            return false;
        }
        const auto size = bitmap->GetPixelSize();
        const uint64_t pixels = uint64_t(size.width) * size.height;
        if (source.uses > 1 && pixels <= (kMediaLimit - cache_bytes) / 4) {
            cache_bytes += static_cast<size_t>(pixels) * 4;
            source.bitmap = bitmap;
        }
    }
    return DrawSlidePicture(rt, bitmap.Get(), pic, w, h, path_budget);
}

std::wstring PlaceholderId(IXmlReader* r) {
    auto id = Attr(r, L"idx");
    if (id.size() > 16) return {};
    return id.empty() ? L"0" : id;
}

void ReadTransform(IXmlReader* r, bool offset, SlideBox& box, double width_emu, double height_emu) {
    if (offset) {
        box.x = ToDouble(Attr(r, L"x")) / width_emu;
        box.y = ToDouble(Attr(r, L"y")) / height_emu;
    } else {
        box.w = ToDouble(Attr(r, L"cx")) / width_emu;
        box.h = ToDouble(Attr(r, L"cy")) / height_emu;
    }
}

#include "presentation_master.h"

bool ReadSlideTree(const std::vector<uint8_t>& slide_bytes, Slide& slide, std::wstring_view root_name,
                   double slide_w_emu, double slide_h_emu, size_t& style_bytes, bool& cut) {
    bool in_text = false, root = false;
    std::wstring paragraph;
    enum class Parent { Other, Transform, SolidFill, BlipFill, CellProperties, BackgroundRef,
                        ShapeProperties, Stop, Stretch, FillRef, LineRef, ColorOverride };
    std::vector<Parent> stack;
    stack.reserve(24);
    std::vector<SlideGroup> groups;
    bool hidden = false;
    bool in_bg = false, in_sp = false, in_pic = false, in_gframe = false;
    bool in_sp_pr = false, in_line = false, in_tbl = false;
    double text_stroke = 0;
    bool no_fill = false, no_line = false, have_stop = false;
    SlideGradient* gradient = nullptr;
    presentation_geometry::GradientStop stop;
    const auto fraction = [](const std::wstring& s) {
        return static_cast<float>((std::clamp)(CropFraction(s), 0.0, 1.0));
    };
    bool in_run = false, in_tr = false, in_tc_pr = false, frame_drawn = false;
    size_t run_start = 0;
    SlideTextStyle run_style;
    SlideTextStyle* active_style = nullptr;
    SlideShape cur_shape;
    SlidePara cur_para;
    bool have_para = false;
    SlidePicture cur_pic;
    SlideTable cur_tbl;
    SlideBox gframe_box;
    SlideCell cur_cell;
    bool in_tc = false;
    bool has_unrendered_artwork = false;
    presentation_paths::Reader paths(style_bytes, kTotalLimit, has_unrendered_artwork);
    SlideDefaultsReader defaults;
    double local_w = 0, local_h = 0;
    if (!Xml(slide_bytes,
             [&](IXmlReader* r, XmlNodeType t, std::wstring_view n) {
                 if (defaults.depth) {
                     defaults.Visit(r, t, n, slide);
                     return;
                 }
                 if (paths.Active()) {
                     if (t == XmlNodeType_Element) {
                         paths.Start(n, [r](const wchar_t* key) { return Attr(r, key); });
                         if (r->IsEmptyElement()) paths.End();
                     } else if (t == XmlNodeType_EndElement) paths.End();
                     return;
                 }
                 if (t == XmlNodeType_Element) {
                     const bool empty = r->IsEmptyElement() != FALSE;
                     if (stack.empty() && n == root_name) {
                         root = true;
                         const auto show = Attr(r, L"showMasterSp");
                         slide.show_master = show.empty() || XmlTrue(show);
                     }
                     if ((n == L"txStyles" && root_name == L"sldMaster") || (n == L"lstStyle" && in_sp)) {
                         if (!empty) defaults.Begin(n == L"txStyles" ? nullptr : &cur_shape.levels);
                         return;
                     }
                     if (n == L"clrMap" && root_name == L"sldMaster") ReadColorMap(r, slide.color_map);
                     if (!stack.empty() && stack.back() == Parent::ColorOverride) {
                         if (n == L"masterClrMapping") slide.color_map.use_master = true;
                         if (n == L"overrideClrMapping") ReadColorMap(r, slide.color_map);
                     }
                     if (n == L"bg" && !empty) {
                         in_bg = true;
                         cur_pic = SlidePicture{};
                         cur_pic.box = {0.0, 0.0, 1.0, 1.0};
                     }
                     if ((n == L"grpSp" || n == L"spTree") && !empty) {
                         const bool parent_hidden = !groups.empty() && groups.back().hidden;
                         groups.emplace_back().hidden = parent_hidden;
                     }
                     if (n == L"sp" || n == L"cxnSp" || n == L"pic" || n == L"graphicFrame") {
                         hidden = !groups.empty() && groups.back().hidden;
                         local_w = local_h = 0;
                     }
                     if (n == L"cNvPr" && XmlTrue(Attr(r, L"hidden"))) {
                         if (in_sp || in_pic || in_gframe) hidden = true;
                         else if (!groups.empty()) groups.back().hidden = true;
                     }
                     if (n == L"sp" || n == L"cxnSp") {
                         in_sp = !empty;
                         cur_shape = SlideShape{};
                         cur_pic = SlidePicture{};
                         no_fill = no_line = false;
                         if (n == L"cxnSp") cur_shape.geometry = SlideGeometry::Line;
                     } else if (n == L"pic") {
                         in_pic = !empty;
                         cur_pic = SlidePicture{};
                     } else if (n == L"graphicFrame") {
                         in_gframe = !empty;
                         gframe_box = SlideBox{};
                         frame_drawn = false;
                     } else if (n == L"oleObj") {
                         has_unrendered_artwork = true;
                     } else if (n == L"spPr" && (in_sp || in_pic)) {
                         in_sp_pr = !empty;
                     } else if ((n == L"prstGeom" || n == L"custGeom") && in_sp_pr &&
                                !stack.empty() && stack.back() == Parent::ShapeProperties) {
                         auto& frame = in_pic ? static_cast<SlideFrame&>(cur_pic) : static_cast<SlideFrame&>(cur_shape);
                         frame.explicit_geometry = true;
                         if (n == L"custGeom") {
                             frame.geometry = SlideGeometry::Rectangle;
                             frame.paths = paths.Begin(local_w, local_h);
                             if (empty) paths.End();
                             return;
                         }
                         frame.paths.reset();
                         frame.geometry = presentation_geometry::Preset(Attr(r, L"prst"), frame.geometry);
                     } else if (n == L"noFill" && in_sp && in_sp_pr) {
                         if (in_line) no_line = true;
                         else if (!stack.empty() && stack.back() == Parent::ShapeProperties) no_fill = true;
                     } else if (n == L"gradFill" && !empty && !gradient && (in_bg ||
                                (in_sp && !stack.empty() && stack.back() == Parent::ShapeProperties))) {
                         gradient = in_bg ? &slide.bg_gradient : &cur_shape.gradient;
                         *gradient = {};
                     } else if (n == L"gs" && gradient && !empty) {
                         stop = {};
                         stop.position = fraction(Attr(r, L"pos"));
                         have_stop = false;
                     } else if (gradient && n == L"lin") {
                         const double angle = ToDouble(Attr(r, L"ang"));
                         if (std::isfinite(angle)) gradient->angle = static_cast<float>(std::fmod(angle / 60000, 360));
                         gradient->scaled = XmlTrue(Attr(r, L"scaled"));
                     } else if (gradient && n == L"path") {
                         gradient->radial = Attr(r, L"path") == L"circle";
                         if (!gradient->radial) has_unrendered_artwork = true;
                     } else if (gradient && gradient->radial && n == L"fillToRect") {
                         gradient->cx = (1 + fraction(Attr(r, L"l")) - fraction(Attr(r, L"r"))) / 2;
                         gradient->cy = (1 + fraction(Attr(r, L"t")) - fraction(Attr(r, L"b"))) / 2;
                     } else if (gradient && have_stop && n == L"shade") {
                         stop.shade = fraction(Attr(r, L"val"));
                     } else if (gradient && have_stop && n == L"tint") {
                         stop.tint = 1 - fraction(Attr(r, L"val"));
                     } else if (n == L"alpha" && gradient && have_stop) {
                         stop.opacity = fraction(Attr(r, L"val"));
                     } else if (n == L"alpha" && in_sp && in_sp_pr && !in_line && !gradient &&
                                stack.size() >= 3 && stack[stack.size() - 2] == Parent::SolidFill &&
                                stack[stack.size() - 3] == Parent::ShapeProperties) {
                         cur_shape.opacity = fraction(Attr(r, L"val"));
                     } else if (n == L"ln" && active_style && root_name == L"sp" && !empty) {
                         text_stroke = ToDouble(Attr(r, L"w")) / 12700.0;
                     } else if (n == L"ln" && in_sp && in_sp_pr) {
                         in_line = !empty;
                         const double width = ToDouble(Attr(r, L"w")) / 12700.0;
                         if (width > 0.0 && width <= 1584.0) {
                             cur_shape.line_pt = width;
                             cur_shape.has_width = true;
                         }
                     } else if (n == L"bodyPr" && in_sp) {
                         const auto anchor = Attr(r, L"anchor");
                         cur_shape.has_anchor = !anchor.empty();
                         if (anchor == L"ctr") cur_shape.anchor = 1;
                         else if (anchor == L"b") cur_shape.anchor = 2;
                     } else if ((n == L"r" || n == L"fld") && have_para) {
                         in_run = !empty;
                         run_start = cur_para.text.size();
                         run_style = cur_para.style;
                     } else if ((n == L"rPr" || n == L"defRPr") && have_para) {
                         active_style = n == L"defRPr" ? &cur_para.style : in_run ? &run_style : nullptr;
                         if (active_style) ReadStyleAttributes(r, *active_style);
                         if (empty) active_style = nullptr;
                     } else if ((n == L"latin" || n == L"ea") && active_style) {
                         auto face = Attr(r, L"typeface");
                         if (ValidTypeface(face)) {
                             if (n == L"latin") active_style->latin = std::move(face);
                             else active_style->east_asian = std::move(face);
                         }
                     } else if (n == L"ph" && in_sp) {
                         cur_shape.placeholder_type = Attr(r, L"type").substr(0, 32);
                         cur_shape.kind = PhKind(cur_shape.placeholder_type);
                         cur_shape.placeholder = PlaceholderId(r);
                     } else if (n == L"ph" && in_pic) {
                         cur_pic.placeholder_type = Attr(r, L"type").substr(0, 32);
                         cur_pic.placeholder = PlaceholderId(r);
                     } else if (n == L"xfrm" && !empty) {
                         auto* target = in_sp ? &cur_shape.box : in_pic ? &cur_pic.box : in_gframe ? &gframe_box :
                                        !groups.empty() ? &groups.back().outer : nullptr;
                         if (target) {
                             const auto angle = ToDouble(Attr(r, L"rot"));
                             if (std::isfinite(angle)) target->degrees = std::fmod(angle / 60000.0, 360.0);
                             target->flip_h = XmlTrue(Attr(r, L"flipH"));
                             target->flip_v = XmlTrue(Attr(r, L"flipV"));
                         }
                     } else if ((n == L"off" || n == L"ext" || n == L"chOff" || n == L"chExt") &&
                                !stack.empty() && stack.back() == Parent::Transform) {
                         SlideBox* target = in_sp ? &cur_shape.box
                                          : in_pic ? &cur_pic.box
                                          : in_gframe ? &gframe_box
                                          : nullptr;
                         if (target && (n == L"off" || n == L"ext")) {
                             ReadTransform(r, n == L"off", *target, slide_w_emu, slide_h_emu);
                         } else if (!target && !groups.empty()) {
                             auto& group = groups.back();
                             ReadTransform(r, n == L"off" || n == L"chOff",
                                           n.starts_with(L"ch") ? group.child : group.outer,
                                           slide_w_emu, slide_h_emu);
                         }
                     } else if ((n == L"srgbClr" || n == L"schemeClr") && !stack.empty() &&
                                (stack.back() == Parent::SolidFill || stack.back() == Parent::BackgroundRef ||
                                 stack.back() == Parent::Stop || stack.back() == Parent::FillRef ||
                                 stack.back() == Parent::LineRef)) {
                         uint32_t rgb = 0;
                         const bool got = n == L"srgbClr" ? ParseHexRgb(Attr(r, L"val"), rgb)
                                                          : ParseSchemeRgb(Attr(r, L"val"), rgb);
                         if (got) {
                             if (gradient && stack.back() == Parent::Stop) {
                                 stop.rgb = rgb;
                                 have_stop = true;
                             } else if (in_sp && stack.back() == Parent::FillRef && !cur_shape.has_fill &&
                                        !no_fill && cur_pic.rel_id.empty()) {
                                 cur_shape.has_fill = true;
                                 cur_shape.fill_rgb = rgb;
                             } else if (in_sp && stack.back() == Parent::LineRef && !cur_shape.has_line && !no_line) {
                                 cur_shape.has_line = true;
                                 cur_shape.line_rgb = rgb;
                             } else if (in_bg && !slide.has_bg) {
                                 slide.has_bg = true;
                                 slide.bg_rgb = rgb;
                             } else if (active_style && text_stroke > 0 && text_stroke <= 6) {
                                 cur_shape.text_outline_rgb = rgb;
                                 cur_shape.text_outline_pt = text_stroke;
                             } else if (active_style) {
                                 active_style->has_color = true;
                                 active_style->rgb = rgb;
                             } else if (in_tc_pr && !cur_cell.has_fill && stack.size() > 1 &&
                                        stack[stack.size() - 2] == Parent::CellProperties) {
                                 cur_cell.has_fill = true;
                                 cur_cell.fill_rgb = rgb;
                             } else if (in_sp && in_line) {
                                 cur_shape.has_line = true;
                                 cur_shape.line_rgb = rgb;
                             } else if (in_sp && in_sp_pr && !cur_shape.has_fill && stack.size() > 1 &&
                                        stack[stack.size() - 2] == Parent::ShapeProperties) {
                                 cur_shape.has_fill = true;
                                 cur_shape.fill_rgb = rgb;
                             }
                         }
                     } else if (n == L"blip" && (in_pic || ((in_bg || (in_sp && in_sp_pr && !in_line)) &&
                                                            !stack.empty() && stack.back() == Parent::BlipFill))) {
                         const auto embed = EmbedAttr(r);
                         if (!embed.empty()) cur_pic.rel_id = embed;
                         else if (in_bg) has_unrendered_artwork = true;
                     } else if (n == L"srcRect" && (in_pic || in_bg || (in_sp && in_sp_pr)) && !stack.empty() &&
                                stack.back() == Parent::BlipFill) {
                         cur_pic.left = CropFraction(Attr(r, L"l"));
                         cur_pic.top = CropFraction(Attr(r, L"t"));
                         cur_pic.right = CropFraction(Attr(r, L"r"));
                         cur_pic.bottom = CropFraction(Attr(r, L"b"));
                     } else if (n == L"fillRect" && (in_pic || in_bg || (in_sp && in_sp_pr)) &&
                                !stack.empty() && stack.back() == Parent::Stretch) {
                         cur_pic.inset_l = CropFraction(Attr(r, L"l"));
                         cur_pic.inset_t = CropFraction(Attr(r, L"t"));
                         cur_pic.inset_r = CropFraction(Attr(r, L"r"));
                         cur_pic.inset_b = CropFraction(Attr(r, L"b"));
                     } else if (n == L"relIds" && in_gframe && !frame_drawn && !hidden) {
                         auto id = DiagramRelation(r, L"dm");
                         if (!id.empty() && gframe_box.Valid() && slide.diagrams.size() < 8) {
                             slide.layers.push_back({SlideLayer::Diagram, slide.diagrams.size()});
                             slide.diagrams.push_back({gframe_box, std::move(id),
                                                       DiagramRelation(r, L"lo"), DiagramRelation(r, L"cs")});
                             frame_drawn = true;
                         }
                     } else if (n == L"chart" && in_gframe && !frame_drawn && !hidden &&
                                presentation_chart::ChartNamespace(r)) {
                         auto id = RelIdAttr(r);
                         if (!id.empty() && gframe_box.Valid() && slide.charts.size() < 8) {
                             slide.layers.push_back({SlideLayer::Chart, slide.charts.size()});
                             slide.charts.push_back({gframe_box, std::move(id)});
                             frame_drawn = true;
                         }
                     } else if (n == L"tbl" && in_gframe && !hidden) {
                         in_tbl = !empty;
                         cur_tbl = SlideTable{};
                         cur_tbl.box = gframe_box;
                     } else if (n == L"gridCol" && in_tbl) {
                         if (cur_tbl.widths.size() < 16) cur_tbl.widths.push_back(ToDouble(Attr(r, L"w")));
                     } else if (n == L"tr" && in_tbl) {
                         in_tr = !empty && cur_tbl.rows.size() < 24;
                         if (in_tr) {
                             cur_tbl.rows.emplace_back();
                             cur_tbl.heights.push_back(ToDouble(Attr(r, L"h")));
                         } else if (!empty) {
                             has_unrendered_artwork = true;
                         }
                     } else if (n == L"tc" && in_tr && !cur_tbl.rows.empty()) {
                         in_tc = !empty && cur_tbl.rows.back().size() < 16;
                         if (in_tc) {
                             cur_cell = SlideCell{};
                             const auto span = [&](const wchar_t* attr) {
                                 const double value = ToDouble(Attr(r, attr));
                                 return value > 1 && value <= 24 ? static_cast<size_t>(value) : size_t{1};
                             };
                             cur_cell.col_span = span(L"gridSpan");
                             cur_cell.row_span = span(L"rowSpan");
                             cur_cell.merged = XmlTrue(Attr(r, L"hMerge")) || XmlTrue(Attr(r, L"vMerge"));
                         } else if (cur_tbl.rows.back().size() < 16) {
                             cur_tbl.rows.back().emplace_back();
                         } else {
                             has_unrendered_artwork = true;
                         }
                     } else if (n == L"tcPr" && in_tc) {
                         in_tc_pr = !empty;
                     } else if (n == L"p" && (in_sp || in_tc)) {
                         cur_para = SlidePara{};
                         have_para = !empty;
                     } else if (have_para && n.starts_with(L"bu")) {
                         ReadBullet(r, n, cur_para.bullet);
                     } else if (n == L"pPr" && have_para) {
                         cur_para.align = ParagraphAlignment(r);
                         const auto level = Attr(r, L"lvl");
                         if (level.size() == 1 && level[0] >= L'0' && level[0] <= L'8')
                             cur_para.level = static_cast<uint8_t>(level[0] - L'0');
                     } else if (n == L"t") {
                         in_text = !empty;
                     } else if (n == L"br") {
                         paragraph += L'\n';
                         if (have_para) cur_para.text += L'\n';
                     }
                     if (!empty) {
                         stack.push_back(n == L"xfrm" ? Parent::Transform :
                                         n == L"clrMapOvr" ? Parent::ColorOverride :
                                         n == L"bgRef" && in_bg ? Parent::BackgroundRef :
                                         n == L"solidFill" ? Parent::SolidFill :
                                         n == L"spPr" ? Parent::ShapeProperties :
                                         n == L"gs" && gradient ? Parent::Stop :
                                         n == L"stretch" ? Parent::Stretch :
                                         n == L"fillRef" && in_sp && Attr(r, L"idx") != L"0" ? Parent::FillRef :
                                         n == L"lnRef" && in_sp && Attr(r, L"idx") != L"0" ? Parent::LineRef :
                                         n == L"tcPr" ? Parent::CellProperties :
                                         n == L"blipFill" ? Parent::BlipFill : Parent::Other);
                     }
                 } else if (t == XmlNodeType_EndElement) {
                     if (!stack.empty()) stack.pop_back();
                     if ((n == L"grpSp" || n == L"spTree") && !groups.empty()) groups.pop_back();
                     if (n == L"gs" && gradient && have_stop) {
                         if (gradient->stops.size() < SlideGradient::kLimit && sizeof(stop) <= kTotalLimit - style_bytes) {
                             gradient->stops.push_back(stop);
                             style_bytes += sizeof(stop);
                         } else has_unrendered_artwork = true;
                         have_stop = false;
                     }
                     if (n == L"gradFill" && gradient) {
                         auto& stops = gradient->stops;
                         if (!stops.empty()) {
                             std::stable_sort(stops.begin(), stops.end(), [](const auto& a, const auto& b) {
                                 return a.position < b.position;
                             });
                             if (in_bg) {
                                 slide.has_bg = true;
                                 slide.bg_rgb = stops.front().rgb;
                             } else {
                                 cur_shape.has_fill = true;
                                 cur_shape.fill_rgb = stops.front().rgb;
                             }
                         } else has_unrendered_artwork = true;
                         gradient = nullptr;
                         have_stop = false;
                     }
                     if (n == L"xfrm") {
                         auto* box = in_sp ? &cur_shape.box : in_pic ? &cur_pic.box : in_gframe ? &gframe_box : nullptr;
                         if (box) {
                             local_w = box->w * slide_w_emu;
                             local_h = box->h * slide_h_emu;
                             box->Orient(slide_w_emu / slide_h_emu);
                             for (auto group = groups.rbegin(); group != groups.rend(); ++group) group->Apply(*box);
                             if (!std::isfinite(box->x) || !std::isfinite(box->y) ||
                                 !std::isfinite(box->w) || !std::isfinite(box->h)) *box = {};
                         } else if (!groups.empty()) {
                             groups.back().outer.Orient(slide_w_emu / slide_h_emu);
                         }
                     }
                     if (n == L"t") in_text = false;
                     if (n == L"rPr" || n == L"defRPr") active_style = nullptr;
                     if ((n == L"r" || n == L"fld") && in_run) {
                         in_run = false;
                         const size_t end = cur_para.text.size();
                         if (have_para && end > run_start && run_style != cur_para.style) {
                             const size_t cost = sizeof(SlideTextRun) + sizeof(wchar_t) *
                                 (run_style.latin.size() + run_style.east_asian.size());
                             if (cost <= kTotalLimit - style_bytes && cur_para.runs.size() < 4096) {
                                 style_bytes += cost;
                                 const DWRITE_TEXT_RANGE range{static_cast<UINT32>(run_start),
                                                               static_cast<UINT32>(end - run_start)};
                                 cur_para.runs.push_back({range, std::move(run_style)});
                             } else {
                                 has_unrendered_artwork = true;
                             }
                         }
                     }
                     if (n == L"ln") { in_line = false; text_stroke = 0; }
                     if (n == L"tcPr") in_tc_pr = false;
                     if (n == L"tr") in_tr = false;
                     if (n == L"spPr") in_sp_pr = false;
                     if (n == L"bg" && in_bg) {
                         in_bg = false;
                         if (!cur_pic.rel_id.empty()) slide.background = std::move(cur_pic);
                     }
                     if (n == L"tc" && in_tc) {
                         in_tc = false;
                         if (!cur_tbl.rows.empty() && cur_tbl.rows.back().size() < 16)
                             cur_tbl.rows.back().push_back(std::move(cur_cell));
                     }
                     if (n == L"tbl" && in_tbl) {
                         in_tbl = false;
                         if (!cur_tbl.rows.empty() && cur_tbl.box.Valid() && slide.tables.size() < 8) {
                             slide.layers.push_back({SlideLayer::Table, slide.tables.size()});
                             slide.tables.push_back(std::move(cur_tbl));
                             frame_drawn = true;
                         }
                     }
                     if (n == L"p") {
                         if (!hidden && !paragraph.empty()) slide.text.push_back(std::move(paragraph));
                         paragraph.clear();
                         if (have_para) {
                             auto& paras = in_tc ? cur_cell.paragraphs : cur_shape.paragraphs;
                             if (paras.size() < 32) paras.push_back(std::move(cur_para));
                             else has_unrendered_artwork = true;
                             active_style = nullptr;
                             in_run = false;
                             cur_para = SlidePara{};
                             have_para = false;
                         }
                     }
                     if ((n == L"sp" || n == L"cxnSp") && in_sp) {
                         in_sp = false;
                         in_sp_pr = false;
                         cur_shape.no_fill = no_fill || !cur_pic.rel_id.empty();
                         cur_shape.no_line = no_line;
                         ApplyLevels(cur_shape, cur_shape.levels);
                         bool any_text = false;
                         for (const auto& p : cur_shape.paragraphs)
                             if (HasVisibleText(p.text)) { any_text = true; break; }
                         // Keep image fill below its own outline and text while sharing the
                         // ordinary picture decoder, per-page budget and transform.
                         if (!hidden && !cur_pic.rel_id.empty()) {
                             if ((cur_shape.box.Valid() || !cur_shape.placeholder.empty()) && slide.pictures.size() < 64) {
                                 static_cast<SlideFrame&>(cur_pic) = cur_shape;
                                 cur_pic.placeholder = cur_shape.placeholder;
                                 slide.layers.push_back({SlideLayer::Picture, slide.pictures.size()});
                                 slide.pictures.push_back(std::move(cur_pic));
                                 cur_shape.has_fill = false;
                             } else has_unrendered_artwork = true;
                         }
                         if (!hidden && (any_text || cur_shape.has_fill || cur_shape.has_line ||
                             (root_name != L"sld" && !cur_shape.placeholder.empty()))) {
                             if (slide.shapes.size() < 256) {
                                 slide.layers.push_back({SlideLayer::Shape, slide.shapes.size()});
                                 slide.shapes.push_back(std::move(cur_shape));
                             } else {
                                 has_unrendered_artwork = true;
                             }
                         }
                     }
                     if (n == L"pic" && in_pic) {
                         in_pic = false;
                         in_sp_pr = false;
                         if (hidden) return;
                         if (!cur_pic.rel_id.empty() && (cur_pic.box.Valid() || !cur_pic.placeholder.empty()) &&
                             slide.pictures.size() < 64) {
                             slide.layers.push_back({SlideLayer::Picture, slide.pictures.size()});
                             slide.pictures.push_back(std::move(cur_pic));
                         } else {
                             has_unrendered_artwork = true;
                         }
                     }
                     if (n == L"graphicFrame") {
                         in_gframe = false;
                         if (!hidden && !frame_drawn) has_unrendered_artwork = true;
                     }
                 } else if (in_text && (t == XmlNodeType_Text || t == XmlNodeType_CDATA ||
                                        t == XmlNodeType_Whitespace)) {
                     const wchar_t* p = nullptr;
                     UINT len = 0;
                     if (SUCCEEDED(r->GetValue(&p, &len)) && p) {
                         paragraph.append(p, len);
                         if (have_para) cur_para.text.append(p, len);
                     }
                 }
             }) ||
        !root)
        return false;
    if (!paragraph.empty()) slide.text.push_back(std::move(paragraph));
    if (has_unrendered_artwork) cut = true;
    slide.has_text = std::any_of(slide.text.begin(), slide.text.end(), HasVisibleText);
    return true;
}

#include "presentation_layers.h"
#include "presentation_deck.h"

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
        if (((p - r.body) & 16383) == 0 && IsCurrentRequestCancelled()) return {};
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

#include "presentation_legacy.h"
#include "presentation_legacy_images.h"

bool WalkText(const std::vector<uint8_t>& s, size_t at, size_t end, Slide& slide, bool& cut, size_t& budget,
              size_t& nodes, LegacyShapeText& shapes, unsigned depth = 0, LegacyShapeText::Frame* frame = nullptr) {
    if (depth > 32) return false;
    while (at < end) {
        if ((nodes % 256) == 0 && IsCurrentRequestCancelled()) return false;
        if (!budget || ++nodes > 1000000) {
            cut = true;
            return true;
        }
        Rec r;
        if (!Record(s, at, end, r)) return false;
        at = r.end;
        if (frame) frame->Observe(s, r);
        if (r.type == 3998) {
            if (r.end - r.body < 4) return false;
            slide.outline_refs.emplace_back(slide.text.size(), CfbU32(s, r.body));
            slide.text.emplace_back();
        } else if (r.type == 4000 || r.type == 4008) {
            if (r.type == 4000 && (r.end - r.body) % 2) return false;
            auto text = AtomText(s, r, budget, cut);
            if (!text.empty()) slide.text.push_back(std::move(text));
        } else if (r.container) {
            LegacyShapeText::Frame child;
            child.first = slide.text.size();
            const bool shape = r.type == 0xF004;
            if (r.type == 0xF003) shapes.groups.emplace_back();
            if (!WalkText(s, r.body, r.end, slide, cut, budget, nodes, shapes, depth + 1,
                          shape ? &child : frame)) return false;
            if (r.type == 0xF003) shapes.groups.pop_back();
            if (shape) shapes.Add(s, child, slide, budget, cut);
        }
        // Shape option records include routine positioning, image IDs and
        // names. The frame reader distinguishes unsupported artwork from these.
        if (!frame && (r.type == 0xF00B || r.type == 0xF122)) cut = true;
    }
    return true;
}

bool ReadLegacyPage(const LegacyDeck& deck, const LegacyDeck::Page& source, LegacyShapeText& shapes,
                    Slide& page, size_t& nodes, size_t budget, bool& cut) {
    const auto& s = deck.records;
    size_t resolved_budget = budget;
    if (!WalkText(s, source.slide.body, source.slide.end, page, cut, budget, nodes, shapes)) return false;
    std::vector<std::wstring> list;
    for (size_t pos = source.list_begin; pos < source.list_end;) {
        if (++nodes > 1000000 || (nodes % 256 == 0 && IsCurrentRequestCancelled())) return false;
        Rec r;
        if (!Record(s, pos, source.list_end, r)) return false;
        pos = r.end;
        if (r.type == 3999) {
            if (r.end - r.body < 4) return false;
            list.emplace_back();
        } else if (r.type == 4000 || r.type == 4008) {
            if (list.empty() || (r.type == 4000 && (r.end - r.body) % 2)) return false;
            list.back() += AtomText(s, r, budget, cut);
        }
    }
    // Resolve the actual placeholder slots once. Some producers only store
    // the text in SlideListWithText and supply no drawing at all.
    for (const auto& [slot, index] : page.outline_refs) {
        if (index >= list.size()) return false;
        size_t length = (std::min)(resolved_budget, list[index].size());
        if (length < list[index].size()) {
            cut = true;
            if (length && list[index][length - 1] >= 0xD800 && list[index][length - 1] <= 0xDBFF) --length;
        }
        page.text[slot] = list[index].substr(0, length);
        resolved_budget -= length;
    }
    if (page.text.empty()) page.text = std::move(list);
    else if (page.text.size() == shapes.added) {
        for (auto& text : list) page.text.push_back(std::move(text));
    }
    shapes.Finish(s, page, cut);
    return !IsCurrentRequestCancelled();
}

bool PrepareLegacySlide(PptxSession& session, size_t index, SlideResources& resources, bool& partial) {
    auto& deck = *session.legacy;
    partial = session.cut;
    if (deck.current != index || session.drawing.layers.empty()) {
        LegacyShapeText shapes;
        shapes.width = session.slide_w_pt;
        shapes.height = session.slide_h_pt;
        shapes.fonts = deck.fonts;
        Slide page;
        size_t nodes = 0;
        if (!ReadLegacyPage(deck, deck.pages[index], shapes, page, nodes, ipc::kPreviewMaxTableChars, partial) ||
            !page.legacy_canvas) return false;
        session.drawing = std::move(page);
        deck.current = index;
    }
    const auto& page = session.drawing;
    resources.paper = page.bg_rgb;
    resources.painted = !page.shapes.empty();
    for (auto layer : page.layers) resources.layers.push_back({&page, layer});
    deck.images.Prepare(deck.records, session.path, page, resources);
    return !IsCurrentRequestCancelled();
}

bool Ppt(PptxSession& session) {
    session.legacy = std::make_shared<LegacyDeck>();
    auto& deck = *session.legacy;
    auto& cut = session.cut;
    CompoundFile cfb;
    if (!cfb.Open(session.path)) return false;
    auto& s = deck.records;
    std::vector<uint8_t> current;
    if (!cfb.ReadStream(L"Current User", 4096, current) || current.size() < 28 ||
        CfbU16(current, 2) != 4086 || CfbU32(current, 12) != 0xE391C05F ||
        !cfb.ReadStream(L"PowerPoint Document", kTotalLimit, s))
        return false;
    session.read = static_cast<uint32_t>(s.size() + current.size());
    std::map<uint32_t, uint32_t> persist;
    std::set<uint32_t> edits;
    uint32_t edit = CfbU32(current, 16), doc_id = 0;
    size_t persist_entries = 0;
    while (edit) {
        if (IsCurrentRequestCancelled() || !edits.insert(edit).second || edits.size() > 4096) return false;
        Rec e;
        if (!Record(s, edit, s.size(), e) || e.type != 4085 || e.end - e.body < 28) return false;
        if (e.end - e.body >= 32 && CfbU32(s, e.body + 28) != 0) return false;
        if (!doc_id) doc_id = CfbU32(s, e.body + 16);
        Rec p;
        if (!Record(s, CfbU32(s, e.body + 12), s.size(), p) || (p.type != 6002 && p.type != 6001))
            return false;
        size_t pos = p.body;
        while (pos < p.end) {
            if (p.end - pos < 4 || IsCurrentRequestCancelled()) return false;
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
    LegacyShapeText shapes;
    bool found_list = false;
    size_t nodes = 0;
    for (size_t pos = d.body; pos < d.end;) {
        Rec list;
        if (!Record(s, pos, d.end, list)) return false;
        pos = list.end;
        if (list.type == 1001 && list.end - list.body >= 8 && !found_list) {
            const double w = CfbU32(s, list.body) / 8., h = CfbU32(s, list.body + 4) / 8.;
            if (w >= 10 && h >= 10 && w <= 10000 && h <= 10000 && w / h >= .5 && w / h <= 3) {
                session.slide_w_pt = shapes.width = w;
                session.slide_h_pt = shapes.height = h;
            }
        }
        if (list.type == 1010 && !found_list) shapes.Environment(s, list);
        if (list.type == 1035) deck.images.Index(s, list, cfb);
        if (list.type != 4080 || list.instance != 0) continue;
        if (found_list) return false;
        found_list = true;
        LegacyDeck::Page* active = nullptr;
        for (size_t p = list.body; p < list.end;) {
            if (++nodes > 1000000 || (nodes % 256 == 0 && IsCurrentRequestCancelled())) return false;
            Rec r;
            if (!Record(s, p, list.end, r)) return false;
            const size_t start = p;
            p = r.end;
            if (r.type != 1011) continue;
            if (r.end - r.body < 16) return false;
            if (active) active->list_end = start;
            active = nullptr;
            ++session.total;
            if (deck.pages.size() >= kPresentationPages) { cut = true; continue; }
            const auto entry = persist.find(CfbU32(s, r.body));
            Rec slide;
            if (entry == persist.end() || !Record(s, entry->second, s.size(), slide) || slide.type != 1006)
                return false;
            deck.pages.push_back({slide, r.end, list.end});
            active = &deck.pages.back();
        }
    }
    if (!found_list || deck.pages.empty()) return false;
    deck.fonts = shapes.fonts;
    session.slides.reserve(deck.pages.size());
    size_t room = size_t{2} * ipc::kPreviewMaxTableChars;
    const size_t reserve = room / (2 * deck.pages.size());
    // Keep only the compact directory and search labels. A page requested at
    // any resolution gets its own full text and shape budget, independent of
    // what was retained for search on the earlier pages.
    for (size_t i = 0; i < deck.pages.size(); ++i) {
        if (IsCurrentRequestCancelled()) return false;
        const size_t rest = (deck.pages.size() - i - 1) * reserve;
        const size_t quota = (std::min)(size_t{ipc::kPreviewMaxTableChars}, room - rest);
        Slide page;
        shapes.shapes_left = 256;
        shapes.paragraphs_left = 16384;
        if (!ReadLegacyPage(deck, deck.pages[i], shapes, page, nodes, quota, cut)) return false;
        auto& target = session.slides.emplace_back();
        target.legacy_canvas = page.legacy_canvas;
        SlideTextIndex text{target.text, quota};
        for (const auto& line : page.text) {
            text.paragraph = false;
            text.Append(line);
            if (text.clipped) { cut = true; break; }
        }
        room -= quota - text.remaining;
        if (!i && page.legacy_canvas) {
            session.drawing = std::move(page);
            deck.current = i;
        }
    }
    session.layout_bytes = deck.pages.size() * sizeof(LegacyDeck::Page) +
                           deck.images.entries.size() * sizeof(LegacyImages::Blip) +
                           static_cast<size_t>(deck.images.pictures.Size() / 128);
    return true;
}

bool LoadPresentation(const std::wstring& path, const PreviewFileStamp& stamp, PptxSession& session) {
    File file;
    uint8_t magic[8]{};
    if (!file.Open(path) || !file.ReadAt(0, magic, sizeof(magic))) return false;
    if (magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4)
        return LoadPptxSession(path, stamp, session);
    static constexpr uint8_t cfb[] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    if (memcmp(magic, cfb, sizeof(cfb)) != 0) return false;
    session.path = path;
    session.stamp = stamp;
    return Ppt(session) && !IsCurrentRequestCancelled() && ReadPreviewFileStamp(path) == stamp;
}
} // namespace
bool MakePresentationDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                              bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (!SelectPresentation(path, ReadPreviewFileStamp(path))) return false;
    auto& session = g_pptx_session;
    if (session.legacy) {
        auto& first = session.slides.front();
        truncated = session.cut;
        if (first.legacy_canvas) {
            bool partial = false;
            if (!RenderPresentationSlide(session, 0, kSlideBaseEdge, &partial)) {
                first.rendered_image.clear();
                truncated = true;
            }
            truncated |= partial;
        }
        bytes_read = session.read;
        return WritePresentation(session.slides, false, session.total, payload, truncated);
    }
    size_t total = 0;
    return Pptx(session, total, bytes_read, truncated) &&
           WritePresentation(session.slides, true, total, payload, truncated);
}

bool MakePresentationSlideCanvas(const std::wstring& path, uint32_t token,
                                 std::wstring& image_path_out) {
    image_path_out.clear();
    const uint32_t slide_index = token & 0xffffu;
    const UINT tier = token >> 16;
    if (tier != 0 && tier != 1536 && tier != 2048 && tier != 3072 && tier != 4096) return false;
    const auto stamp = ReadPreviewFileStamp(path);
    if (!stamp.valid) return false;
    if (!SelectPresentation(path, stamp)) return false;
    if (!RenderPresentationSlide(g_pptx_session, slide_index, tier ? tier : kSlideBaseEdge)) return false;
    image_path_out = g_pptx_session.slides[slide_index].rendered_image;
    return !image_path_out.empty();
}
} // namespace pulse::preview
