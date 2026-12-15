// docx_document.cpp — DOCX to the Markdown payload (see docx_document.h).
#include "docx_document.h"

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "../ipc/preview_protocol.h"
#include "doc_payload.h"
#include "docx_floating.h"
#include "docx_layout.h"
#include "docx_math.h"
#include "legacy_word_document.h"
#include "office_doc_model.h"
#include "office_page_cache.h"
#include "preview_file_stamp.h"
#include "request_cancel.h"
#include "zip_entry.h"

namespace pulse::preview {
namespace {

constexpr size_t kMaxPartBytes = 64u * 1024u * 1024u;
constexpr size_t kMaxColumns = 64;
constexpr size_t kDocxPayloadChars = ipc::kPreviewMaxTableChars - 256;
constexpr size_t kMarginPartBytes = 512u * 1024u;
constexpr size_t kMarginPayloadChars = 128u * 1024u;

std::wstring FromUtf8(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring ReadXmlPartUtf8(const std::wstring& path, const std::string& name, size_t limit = kMaxPartBytes) {
    std::vector<unsigned char> bytes;
    if (!ReadZipEntry(path, name, limit, bytes, nullptr)) return {};
    return DecodeDocumentText(bytes);
}

std::wstring ReadXmlPart(const std::wstring& path, const std::wstring& name) {
    return ReadXmlPartUtf8(path, ToUtf8(name));
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

int ToInt(const std::wstring& s, int fallback) {
    if (s.empty()) return fallback;
    int v = 0;
    bool any = false;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') break;
        v = v * 10 + (c - L'0');
        any = true;
        if (v > 100000) break;
    }
    return any ? v : fallback;
}

enum class RelationshipKind { Other, Header, Footer, Image, Hyperlink, Settings };
struct Relationship {
    std::wstring target;
    bool external = false;
    RelationshipKind kind = RelationshipKind::Other;
};

RelationshipKind RelationshipType(std::wstring_view type) {
    constexpr std::wstring_view standard = L"http://schemas.openxmlformats.org/officeDocument/2006/relationships/";
    constexpr std::wstring_view strict = L"http://purl.oclc.org/ooxml/officeDocument/relationships/";
    if (type.starts_with(standard)) type.remove_prefix(standard.size());
    else if (type.starts_with(strict)) type.remove_prefix(strict.size());
    else return RelationshipKind::Other;
    if (type == L"header") return RelationshipKind::Header;
    if (type == L"footer") return RelationshipKind::Footer;
    if (type == L"image") return RelationshipKind::Image;
    if (type == L"hyperlink") return RelationshipKind::Hyperlink;
    if (type == L"settings") return RelationshipKind::Settings;
    return RelationshipKind::Other;
}

std::map<std::wstring, Relationship> ReadRelationships(const std::wstring& path, const std::string& rels_part,
                                                       const std::wstring& base_dir, size_t limit = kMaxPartBytes) {
    std::map<std::wstring, Relationship> rels;
    const std::wstring text = ReadXmlPartUtf8(path, rels_part, limit);
    XmlPull x(text, false);
    for (XmlPull::Kind k; !IsCurrentRequestCancelled() && (k = x.Next()) != XmlPull::Eof;) {
        if (k != XmlPull::Open || x.name() != L"Relationship") continue;
        Relationship r;
        r.external = Lower(x.Attr(L"TargetMode")) == L"external";
        r.kind = RelationshipType(x.Attr(L"Type"));
        const std::wstring target = x.Attr(L"Target");
        r.target = r.external ? target : ResolvePartName(base_dir, target);
        auto [it, inserted] = rels.try_emplace(x.Attr(L"Id"), std::move(r));
        if (!inserted) it->second = {};  // An ambiguous id cannot safely select a part.
    }
    return rels;
}

// Missing properties inherit. Explicit "auto"/"none" clear an inherited
// color, but leave the color field empty in the reading-view payload.
constexpr uint32_t kAutoColor = 0x1000000u;

uint32_t WordRgb(std::wstring_view value) {
    if (value == L"auto" || value == L"none") return kAutoColor;
    if (value.size() != 6) return kDocNoColor;
    uint32_t rgb = 0;
    for (wchar_t c : value) {
        rgb <<= 4;
        if (c >= L'0' && c <= L'9') rgb |= c - L'0';
        else if (c >= L'a' && c <= L'f') rgb |= c - L'a' + 10;
        else if (c >= L'A' && c <= L'F') rgb |= c - L'A' + 10;
        else return kDocNoColor;
    }
    return rgb;
}

// MS-OI29500 17.3.2.6: change HSL lightness while preserving saturation
// and hue. Word gives tint precedence when both modifiers are present.
uint32_t AdjustThemeColor(uint32_t rgb, uint32_t cached, bool tint, uint32_t factor) {
    const double r = (rgb >> 16) & 255u, g = (rgb >> 8) & 255u, b = rgb & 255u;
    const double light = ((std::max)({r, g, b}) + (std::min)({r, g, b})) / 2;
    const double next = tint ? 255 - (255 - light) * factor / 255 : light * factor / 255;
    const double original = (std::min)(light, 255 - light);
    const double scale = original > 0 ? (std::min)(next, 255 - next) / original : 0;
    uint32_t result = 0;
    bool matches = cached <= 0xffffff;
    for (unsigned shift : {0u, 8u, 16u}) {
        const double v = next + (((rgb >> shift) & 255u) - light) * scale;
        const auto channel = static_cast<uint32_t>((std::clamp)(v + 0.5, 0.0, 255.0));
        const auto stored = (cached >> shift) & 255u;
        if (channel > stored + 1 || stored > channel + 1) matches = false;
        result |= channel << shift;
    }
    return matches ? cached : result;  // Preserve Word's original rounding.
}

class WordTheme {
public:
    WordTheme(const std::wstring& path, const WordPackageParts& parts) : path_(path), parts_(parts) {}

    uint32_t DrawingColor(std::wstring name) {
        Load();
        if (name == L"tx1") name = L"dk1";
        else if (name == L"tx2") name = L"dk2";
        else if (name == L"bg1") name = L"lt1";
        else if (name == L"bg2") name = L"lt2";
        const auto it = colors_.find(name);
        return it == colors_.end() ? kDocNoColor : it->second;
    }

    uint32_t Color(const auto& x, bool fill = false) {
        const auto cached = WordRgb(x.Attr(fill ? L"fill" : L"val"));
        auto name = x.Attr(fill ? L"themeFill" : L"themeColor");
        if (name.empty() || name == L"none") return cached;
        Load();
        if (name == L"text1" || name == L"dark1") name = L"dk1";
        else if (name == L"text2" || name == L"dark2") name = L"dk2";
        else if (name == L"background1" || name == L"light1") name = L"lt1";
        else if (name == L"background2" || name == L"light2") name = L"lt2";
        else if (name == L"hyperlink") name = L"hlink";
        else if (name == L"followedHyperlink") name = L"folHlink";
        const auto it = colors_.find(name);
        if (it == colors_.end()) return cached;
        const auto tint = x.Attr(fill ? L"themeFillTint" : L"themeTint");
        const auto shade = x.Attr(fill ? L"themeFillShade" : L"themeShade");
        const auto& value = tint.empty() ? shade : tint;
        const auto factor = value.size() == 2 ? WordRgb(L"0000" + value) : kDocNoColor;
        return factor <= 255 ? AdjustThemeColor(it->second, cached, !tint.empty(), factor) : it->second;
    }

    std::wstring Font(const std::wstring& ref, bool east, std::wstring_view language) {
        if (!ref.starts_with(L"major") && !ref.starts_with(L"minor")) return {};
        Load();
        const auto& fonts = ref.starts_with(L"major") ? major_ : minor_;
        if (!east) return fonts.latin;
        if (!fonts.east.empty()) return fonts.east;
        if (language.empty()) language = east_language;
        if (language.starts_with(L"ja")) return fonts.japanese;
        if (language.starts_with(L"ko")) return fonts.korean;
        if (language == L"zh-TW" || language == L"zh-HK" || language == L"zh-MO" ||
            language.starts_with(L"zh-Hant")) return fonts.traditional;
        return language.starts_with(L"zh") ? fonts.simplified : std::wstring{};
    }

    std::wstring east_language;

private:
    struct Fonts { std::wstring latin, east, simplified, traditional, japanese, korean; };

    void Load() {
        if (tried_ || IsCurrentRequestCancelled()) return;
        tried_ = true;
        std::string member;
        if (!FindOpcRelationshipTarget(path_, parts_.rels, parts_.base_dir, "/theme", member))
            member = parts_.base_dir + "theme/theme1.xml";
        std::vector<unsigned char> bytes;
        if (!ReadZipEntry(path_, member, 4u * 1024 * 1024, bytes, nullptr)) return;
        const auto source = DecodeDocumentText(bytes);
        XmlPull x(source, false);
        bool palette = false;
        std::wstring slot;
        Fonts* fonts = nullptr;
        for (XmlPull::Kind k; !IsCurrentRequestCancelled() && (k = x.Next()) != XmlPull::Eof;) {
            const auto& n = x.name();
            if (k == XmlPull::Close) {
                if (n == L"clrScheme") palette = false;
                if (n == L"majorFont" || n == L"minorFont") fonts = nullptr;
                if (n == slot) slot.clear();
                continue;
            }
            if (k != XmlPull::Open) continue;
            if (n == L"clrScheme") palette = !x.self_closing();
            else if (palette) {
                if (n == L"srgbClr" || n == L"sysClr") {
                    const auto rgb = WordRgb(x.Attr(n == L"srgbClr" ? L"val" : L"lastClr"));
                    if (rgb <= 0xffffff && !slot.empty() && colors_.size() < 16) colors_[slot] = rgb;
                } else if (slot.empty() && !x.self_closing()) slot = n;
            } else if (n == L"majorFont" || n == L"minorFont") {
                fonts = n == L"majorFont" ? &major_ : &minor_;
            } else if (fonts) {
                const auto face = x.Attr(L"typeface");
                if (face.empty() || face.size() > 128) continue;
                if (n == L"latin") fonts->latin = face;
                else if (n == L"ea") fonts->east = face;
                else if (n == L"font") {
                    const auto script = x.Attr(L"script");
                    if (script == L"Hans") fonts->simplified = face;
                    else if (script == L"Hant") fonts->traditional = face;
                    else if (script == L"Jpan") fonts->japanese = face;
                    else if (script == L"Hang") fonts->korean = face;
                }
            }
        }
    }

    const std::wstring& path_;
    const WordPackageParts& parts_;
    bool tried_ = false;
    std::map<std::wstring, uint32_t> colors_;
    Fonts major_, minor_;
};

uint32_t Highlight(const std::wstring& value) {
    static constexpr std::pair<std::wstring_view, uint32_t> colors[] = {
        {L"black", 0x000000}, {L"blue", 0x0000ff}, {L"cyan", 0x00ffff}, {L"green", 0x00ff00},
        {L"magenta", 0xff00ff}, {L"red", 0xff0000}, {L"yellow", 0xffff00}, {L"white", 0xffffff},
        {L"darkBlue", 0x000080}, {L"darkCyan", 0x008080}, {L"darkGreen", 0x008000},
        {L"darkMagenta", 0x800080}, {L"darkRed", 0x800000}, {L"darkYellow", 0x808000},
        {L"darkGray", 0x808080}, {L"lightGray", 0xc0c0c0}
    };
    for (const auto& [name, rgb] : colors) if (name == value) return rgb;
    return WordRgb(value);
}

int Alignment(std::wstring_view value) {
    if (value == L"center") return 1;
    if (value == L"right" || value == L"end") return 2;
    if (value == L"both" || value == L"distribute") return 3;
    if (value == L"left" || value == L"start") return 4;
    return 0;
}

struct RunFormat {
    unsigned flags = 0, mask = 0;
    DocTextStyle text;
    std::wstring east_asia;
    unsigned hidden = 0, hidden_mask = 0;

    void Apply(const RunFormat& other) {
        flags = (flags & ~other.mask) | other.flags;
        mask |= other.mask;
        if (other.text.color != kDocNoColor) text.color = other.text.color;
        if (other.text.highlight != kDocNoColor) text.highlight = other.text.highlight;
        if (other.text.half_points) text.half_points = other.text.half_points;
        if (!other.text.font.empty()) text.font = other.text.font;
        if (!other.east_asia.empty()) east_asia = other.east_asia;
        hidden = (hidden & ~other.hidden_mask) | other.hidden;
        hidden_mask |= other.hidden_mask;
    }
};

// Both the style sheet and document runs use the same Word run properties.
void ReadRunProperties(auto& x, RunFormat& run, WordTheme& theme, std::wstring* character_style = nullptr,
                       bool defaults = false, DocxFormula* formula = nullptr) {
    if (x.self_closing()) return;
    std::wstring latin_theme, east_theme, language;
    for (XmlPull::Kind k; !IsCurrentRequestCancelled() && (k = x.Next()) != XmlPull::Eof;) {
        const auto& n = x.name();
        if (k == XmlPull::Close && n == L"rPr") break;
        if (k != XmlPull::Open) continue;
        if (formula && (n == L"sty" || n == L"scr" || n == L"nor" || n == L"lit")) {
            const auto value = x.Attr(L"val");
            if ((n == L"sty" && value != L"i" && value != L"p") ||
                (n == L"scr" && value != L"roman") || n == L"nor" || n == L"lit")
                formula->enabled = false;
        }
        unsigned flag = 0;
        if (n == L"b") flag = kDocBold;
        else if (n == L"i") flag = kDocItalic;
        else if (n == L"u") flag = kDocUnderline;
        else if (n == L"strike" || n == L"dstrike") flag = kDocStrike;
        else if (n == L"vertAlign") {
            const auto value = x.Attr(L"val");
            constexpr unsigned scripts = kDocSuperscript | kDocSubscript;
            run.mask |= scripts;
            run.flags &= ~scripts;
            if (value == L"superscript") run.flags |= kDocSuperscript;
            else if (value == L"subscript") run.flags |= kDocSubscript;
        } else if (n == L"rStyle" && character_style) *character_style = x.Attr(L"val");
        else if (n == L"color") run.text.color = theme.Color(x);
        else if (n == L"lang") language = x.Attr(L"eastAsia");
        else if (n == L"highlight") run.text.highlight = Highlight(x.Attr(L"val"));
        else if (n == L"shd" && run.text.highlight == kDocNoColor)
            run.text.highlight = theme.Color(x, true);
        else if (n == L"sz" || (n == L"szCs" && !run.text.half_points)) {
            const int size = ToInt(x.Attr(L"val"), 0);
            if (size >= 1 && size <= 3276) run.text.half_points = size;
        } else if (n == L"rFonts") {
            auto font = x.Attr(L"ascii");
            if (font.empty()) font = x.Attr(L"hAnsi");
            if (font.empty()) font = x.Attr(L"cs");
            const auto east = x.Attr(L"eastAsia");
            latin_theme = x.Attr(L"asciiTheme");
            if (latin_theme.empty()) latin_theme = x.Attr(L"hAnsiTheme");
            east_theme = x.Attr(L"eastAsiaTheme");
            if (!font.empty() && font.size() <= 128) run.text.font = std::move(font);
            if (!east.empty() && east.size() <= 128) run.east_asia = east;
        } else if (n == L"rPrChange" || n == L"Fallback") {
            x.SkipElement();
        }
        if (flag || n == L"vanish" || n == L"webHidden" || n == L"specVanish") {
            const auto value = Lower(x.Attr(L"val"));
            const bool enabled = value != L"0" && value != L"false" && value != L"off" && value != L"none";
            if (!flag) {
                const unsigned bit = n == L"vanish" ? 1u : n == L"webHidden" ? 2u : 4u;
                run.hidden_mask |= bit;
                run.hidden = enabled ? run.hidden | bit : run.hidden & ~bit;
                continue;
            }
            run.mask |= flag;
            if (enabled) run.flags |= flag;
            else run.flags &= ~flag;
        }
    }
    if (defaults && !language.empty()) theme.east_language = language;
    if (auto font = theme.Font(latin_theme, false, language); !font.empty()) run.text.font = std::move(font);
    if (auto font = theme.Font(east_theme, true, language); !font.empty()) run.east_asia = std::move(font);
}

// w:b, w:pageBreakBefore, w:titlePg etc. are on unless w:val says otherwise.
bool On(const auto& x) {
    const std::wstring v = Lower(x.Attr(L"val"));
    return !(v == L"0" || v == L"false" || v == L"off" || v == L"none");
}

struct Style {
    int heading = 0;  // 1-6
    bool quote = false;
    int num_id = -1, ilvl = -1;
    std::wstring based_on;
    RunFormat run;
    int alignment = 0;
    std::optional<bool> page_before;
    docx_layout::Paragraph layout;
    uint32_t background = kDocNoColor, cell_background = kDocNoColor;

    void Apply(const Style& other) {
        if (other.heading) heading = other.heading;
        if (other.quote) quote = true;
        if (other.num_id >= 0) num_id = other.num_id;
        if (other.ilvl >= 0) ilvl = other.ilvl;
        if (other.alignment) alignment = other.alignment;
        if (other.page_before) page_before = other.page_before;
        if (other.layout.specified()) layout.Apply(other.layout);
        if (other.background != kDocNoColor) background = other.background;
        if (other.cell_background != kDocNoColor) cell_background = other.cell_background;
        run.Apply(other.run);
    }
};

struct TableLook {
    enum : unsigned { FirstRow = 0x20, LastRow = 0x40, FirstCol = 0x80, LastCol = 0x100,
                      NoHBand = 0x200, NoVBand = 0x400 };
    unsigned bits = 0, mask = 0;
    int row_band = -1, col_band = -1;

    void Apply(const TableLook& other) {
        bits = (bits & ~other.mask) | other.bits;
        mask |= other.mask;
        if (other.row_band >= 0) row_band = other.row_band;
        if (other.col_band >= 0) col_band = other.col_band;
    }

    void Read(const auto& x) {
        if (x.name() == L"tblStyleRowBandSize") row_band = ToInt(x.Attr(L"val"), -1);
        else if (x.name() == L"tblStyleColBandSize") col_band = ToInt(x.Attr(L"val"), -1);
        else {
            const auto val = x.Attr(L"val");
            if (!val.empty() && val.size() <= 4) {
                const auto value = WordRgb(std::wstring(6 - val.size(), L'0') + val);
                if (value <= 0xffffu) {
                    mask = 0x7e0;
                    bits = value & mask;
                }
            }
            // Word writes both the legacy mask and individual overrides.
            static constexpr std::pair<std::wstring_view, unsigned> fields[] = {
                {L"firstRow", FirstRow}, {L"lastRow", LastRow}, {L"firstColumn", FirstCol},
                {L"lastColumn", LastCol}, {L"noHBand", NoHBand}, {L"noVBand", NoVBand}
            };
            for (const auto& [name, flag] : fields) {
                const auto v = Lower(x.Attr(name));
                if (v.empty()) continue;
                mask |= flag;
                if (v == L"1" || v == L"true" || v == L"on") bits |= flag;
                else bits &= ~flag;
            }
        }
    }
};

struct TableStyle {
    // Increasing keys follow Word's overlay order (MS-OI29500 17.7.6).
    enum : unsigned { Whole = 1, H1 = 2, H2 = 4, V1 = 8, V2 = 16, Left = 32, Right = 64,
                      Top = 128, Bottom = 256, NW = 512, NE = 1024, SW = 2048, SE = 4096 };
    TableLook look;
    std::map<unsigned, Style> regions;
    std::optional<XmlPull> pending;

    static unsigned Region(std::wstring_view name) {
        static constexpr std::pair<std::wstring_view, unsigned> names[] = {
            {L"wholeTable", Whole}, {L"band1Horz", H1}, {L"band2Horz", H2},
            {L"band1Vert", V1}, {L"band2Vert", V2}, {L"firstCol", Left}, {L"lastCol", Right},
            {L"firstRow", Top}, {L"lastRow", Bottom}, {L"nwCell", NW}, {L"neCell", NE},
            {L"swCell", SW}, {L"seCell", SE}
        };
        for (const auto& [type, bit] : names) if (name == type) return bit;
        return 0;
    }

    void Decode(WordTheme& theme) {
        if (!pending) return;
        XmlPull x = std::move(*pending);
        pending.reset();
        Style* rule = nullptr;
        bool paragraph = false;
        for (auto k = XmlPull::Open; !IsCurrentRequestCancelled() && k != XmlPull::Eof; k = x.Next()) {
            const auto& n = x.name();
            if (k == XmlPull::Close) {
                if (n == L"style") break;
                if (n == L"tblStylePr") rule = nullptr;
                if (n == L"pPr") paragraph = false;
                continue;
            }
            if (k != XmlPull::Open || (x.self_closing() && !rule)) continue;
            if (n == L"tblStylePr") {
                const unsigned region = Region(x.Attr(L"type"));
                if (region) rule = &regions[region];
                else x.SkipPropertyTree();
            } else if (!rule || n == L"tcPrChange" || n == L"pPrChange" || n == L"tblPrChange" ||
                       n == L"trPrChange" || n == L"Fallback") {
                x.SkipPropertyTree();
            } else if (n == L"pPr") {
                paragraph = !x.self_closing();
            } else if (n == L"jc" && paragraph) {
                rule->alignment = Alignment(x.Attr(L"val"));
            } else if (n == L"shd") {
                (paragraph ? rule->background : rule->cell_background) =
                    x.Attr(L"val") == L"nil" ? kAutoColor : theme.Color(x, true);
            } else if (n == L"rPr" && !paragraph) {
                ReadRunProperties(x, rule->run, theme);
            }
        }
    }

    unsigned Conditions(size_t row, size_t col, bool last_row, bool last_col) const {
        const unsigned bits = look.bits;
        const bool top = !row && (bits & TableLook::FirstRow), bottom = last_row && (bits & TableLook::LastRow);
        const bool left = !col && (bits & TableLook::FirstCol), right = last_col && (bits & TableLook::LastCol);
        unsigned active = Whole;
        if (!top && !bottom && !(bits & TableLook::NoHBand) && look.row_band != 0) {
            const size_t index = row - ((bits & TableLook::FirstRow) ? 1u : 0u);
            active |= (index / (std::max)(1, look.row_band)) % 2 ? H2 : H1;
        }
        if (!left && !right && !(bits & TableLook::NoVBand) && look.col_band != 0) {
            const size_t index = col - ((bits & TableLook::FirstCol) ? 1u : 0u);
            active |= (index / (std::max)(1, look.col_band)) % 2 ? V2 : V1;
        }
        if (left) active |= Left;
        if (right) active |= Right;
        if (top) active |= Top;
        if (bottom) active |= Bottom;
        if (top && left) active |= NW;
        if (top && right) active |= NE;
        if (bottom && left) active |= SW;
        if (bottom && right) active |= SE;
        return active;
    }
};

struct Styles {
    std::map<std::wstring, Style> named;
    // Pull cursors hold views into the bounded styles part. Keep it alive only
    // when there are conditional properties to decode on first table use.
    std::unique_ptr<std::wstring> source;
    std::map<std::wstring, TableStyle> tables;
    Style defaults;
    std::wstring paragraph, character, table;

    void Visit(const std::wstring& id, auto&& apply) const {
        const decltype(named)::value_type* chain[10]{};
        size_t count = 0;
        for (auto next = &id; !next->empty() && count < std::size(chain);) {
            const auto it = named.find(*next);
            if (it == named.end()) break;
            chain[count++] = &*it;
            next = &it->second.based_on;
        }
        while (count) apply(*chain[--count]);
    }

    void Apply(Style& result, const std::wstring& id) const {
        Visit(id, [&](const auto& entry) { result.Apply(entry.second); });
    }

    void ApplyTable(Style& base, TableStyle& rules, const std::wstring& id, WordTheme& theme) {
        Visit(id, [&](const auto& entry) {
            base.Apply(entry.second);
            const auto it = tables.find(entry.first);
            if (it == tables.end()) return;
            auto& style = it->second;
            style.Decode(theme);
            rules.look.Apply(style.look);
            for (const auto& [region, format] : style.regions) rules.regions[region].Apply(format);
        });
    }
};

Styles ReadStyles(const std::wstring& path, const std::string& styles_part, WordTheme& theme) {
    Styles styles;
    auto text = std::make_unique<std::wstring>(ReadXmlPartUtf8(path, styles_part));
    XmlPull x(*text, false);
    Style* cur = nullptr;
    std::wstring id;
    bool saved = false;
    bool paragraph = false;
    for (XmlPull::Kind k; !IsCurrentRequestCancelled() && (k = x.Next()) != XmlPull::Eof;) {
        if (k == XmlPull::Close) {
            if (x.name() == L"style" || x.name() == L"docDefaults") cur = nullptr;
            if (x.name() == L"pPr") paragraph = false;
            continue;
        }
        if (k != XmlPull::Open) continue;
        const std::wstring& n = x.name();
        if (n == L"latentStyles") { x.SkipPropertyTree(); continue; }
        if (n == L"docDefaults") { cur = x.self_closing() ? nullptr : &styles.defaults; continue; }
        if (n == L"style") {
            id = x.Attr(L"styleId");
            saved = false;
            cur = x.self_closing() ? nullptr : &styles.named[id];
            const auto def = x.Attr(L"default");
            if (def == L"1" || def == L"true" || def == L"on") {
                const auto type = x.Attr(L"type");
                if (type == L"character") styles.character = id;
                else if (type == L"table") styles.table = id;
                else if (type.empty() || type == L"paragraph") styles.paragraph = id;
            }
            continue;
        }
        if (!cur) continue;
        if (paragraph && cur->layout.Read(x)) continue;
        if (n == L"name") {
            const std::wstring v = Lower(x.Attr(L"val"));
            if (v == L"title") cur->heading = 1;
            else if (v.rfind(L"heading ", 0) == 0) cur->heading = ToInt(v.substr(8), 0);
            else if (v.rfind(L"\x6807\x9898 ", 0) == 0) cur->heading = ToInt(v.substr(3), 0);  // 标题 N
            else if (v == L"quote" || v == L"intense quote") cur->quote = true;
            if (cur->heading > 6) cur->heading = 0;
        } else if (n == L"basedOn") {
            cur->based_on = x.Attr(L"val");
        } else if (n == L"outlineLvl") {
            const int level = ToInt(x.Attr(L"val"), 9);
            if (level < 6 && !cur->heading) cur->heading = level + 1;
        } else if (n == L"numId") {
            cur->num_id = ToInt(x.Attr(L"val"), -1);
        } else if (n == L"ilvl") {
            cur->ilvl = ToInt(x.Attr(L"val"), -1);
        } else if (n == L"pPr") {
            paragraph = !x.self_closing();
        } else if (n == L"jc" && paragraph) {
            cur->alignment = Alignment(x.Attr(L"val"));
        } else if (n == L"pageBreakBefore" && paragraph) {
            cur->page_before = On(x);
        } else if (n == L"shd") {
            (paragraph ? cur->background : cur->cell_background) =
                x.Attr(L"val") == L"nil" ? kAutoColor : theme.Color(x, true);
        } else if (n == L"rPr" && !paragraph) {
            ReadRunProperties(x, cur->run, theme, nullptr, cur == &styles.defaults);
        } else if (n == L"tblLook" || n == L"tblStyleRowBandSize" || n == L"tblStyleColBandSize") {
            if (cur != &styles.defaults) styles.tables[id].look.Read(x);
        } else if (n == L"tblStylePr") {
            if (!saved && cur != &styles.defaults && !x.self_closing()) {
                if (text) styles.source = std::move(text);
                styles.tables[id].pending.emplace(x);
                saved = true;
            }
            x.SkipPropertyTree();
        } else if (n == L"rPr" || n == L"pPrChange" || n == L"tcPrChange" || n == L"tblPrChange") {
            x.SkipElement();
        }
    }
    styles.Apply(styles.defaults, styles.character);
    styles.Apply(styles.defaults, styles.paragraph);
    return styles;
}

struct Level { bool bullet = false, none = false; int start = 1; };
struct Numbering {
    std::map<int, std::vector<Level>> abstracts;
    std::map<int, int> nums;  // numId -> abstractNumId
    const Level* Find(int num_id, int ilvl) const {
        const auto n = nums.find(num_id);
        if (n == nums.end()) return nullptr;
        const auto a = abstracts.find(n->second);
        if (a == abstracts.end() || ilvl < 0 || ilvl >= static_cast<int>(a->second.size())) return nullptr;
        return &a->second[ilvl];
    }
};

Numbering ReadNumbering(const std::wstring& path, const std::string& numbering_part) {
    Numbering numbering;
    const std::wstring text = ReadXmlPartUtf8(path, numbering_part);
    XmlPull x(text, false);
    std::vector<Level>* abstract = nullptr;
    Level* level = nullptr;
    int num = -1;
    for (XmlPull::Kind k; !IsCurrentRequestCancelled() && (k = x.Next()) != XmlPull::Eof;) {
        const std::wstring& n = x.name();
        if (k == XmlPull::Close) {
            if (n == L"abstractNum") abstract = nullptr;
            else if (n == L"lvl") level = nullptr;
            else if (n == L"num") num = -1;
            continue;
        }
        if (k != XmlPull::Open) continue;
        if (n == L"abstractNum") {
            abstract = &numbering.abstracts[ToInt(x.Attr(L"abstractNumId"), -1)];
            abstract->assign(9, Level{});
        } else if (n == L"lvl" && abstract) {
            const int ilvl = ToInt(x.Attr(L"ilvl"), -1);
            level = ilvl >= 0 && ilvl < 9 ? &(*abstract)[ilvl] : nullptr;
        } else if (n == L"numFmt" && level) {
            const std::wstring v = x.Attr(L"val");
            level->bullet = v == L"bullet";
            level->none = v == L"none";
        } else if (n == L"start" && level) {
            level->start = ToInt(x.Attr(L"val"), 1);
        } else if (n == L"num") {
            num = ToInt(x.Attr(L"numId"), -1);
        } else if (n == L"abstractNumId" && num >= 0) {
            numbering.nums[num] = ToInt(x.Attr(L"val"), -1);
        } else if (n == L"rPr" || n == L"pPr") {
            if (level || abstract) x.SkipElement();
        }
    }
    return numbering;
}

constexpr size_t kNotePartBudget = 4u * 1024 * 1024;
constexpr size_t kNoteCountBudget = 512;
constexpr size_t kNoteTextBudget = 4096;
struct Note { std::wstring text; size_t number = 0; };
using Notes = std::map<std::wstring, Note>;

bool IsNoteId(std::wstring_view id) {
    if (!id.empty() && id.front() == L'-') id.remove_prefix(1);
    return !id.empty() && id.size() <= 10 &&
        std::all_of(id.begin(), id.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

Notes ReadNotes(const std::wstring& path, const WordPackageParts& parts, std::string_view type_suffix,
                std::wstring_view item) {
    std::string member;
    if (!FindOpcRelationshipTarget(path, parts.rels, parts.base_dir, type_suffix, member)) return {};
    std::vector<unsigned char> bytes;
    if (!ReadZipEntry(path, member, kNotePartBudget, bytes, nullptr)) return {};

    const std::wstring xml = DecodeDocumentText(bytes);
    XmlPull x(xml, false);
    Notes notes;
    for (XmlPull::Kind k; !IsCurrentRequestCancelled() && notes.size() < kNoteCountBudget &&
                          (k = x.Next()) != XmlPull::Eof;) {
        if (k != XmlPull::Open || x.name() != item || x.self_closing()) continue;
        const auto id = x.Attr(L"id");
        const auto type = x.Attr(L"type");
        if (!IsNoteId(id) || (!type.empty() && type != L"normal")) { x.SkipElement(); continue; }
        std::wstring text;
        bool in_text = false, hidden = false;
        bool paragraph_break = false;
        const auto append = [&](std::wstring_view value) {
            text.append(value.substr(0, kNoteTextBudget - text.size()));
        };
        for (XmlPull::Kind t; !IsCurrentRequestCancelled() && (t = x.Next()) != XmlPull::Eof;) {
            const auto& name = x.name();
            if (t == XmlPull::Close) {
                if (name == item) break;
                if (name == L"p") paragraph_break = !text.empty();
                if (name == L"t") in_text = false;
            } else if (t == XmlPull::Open) {
                if (name == L"del" || name == L"moveFrom" || name == L"Fallback" || name == L"rPrChange")
                    x.SkipElement();
                else if (name == L"r") hidden = false;
                else if (name == L"vanish" || name == L"webHidden" || name == L"specVanish") hidden |= On(x);
                else if (name == L"t" && !hidden && !x.self_closing())
                    in_text = true;
                else if (name == L"tab" || name == L"br" || name == L"cr")
                    append(L" ");
            } else if (in_text) {
                if (paragraph_break) { append(L"\n"); paragraph_break = false; }
                append(x.text());
            }
        }
        if (text.find_first_not_of(L" \t\r\n") != std::wstring::npos)
            notes.try_emplace(id, Note{std::move(text)});
    }
    return notes;
}

struct Piece {
    std::wstring text;
    unsigned flags = 0;
    std::wstring target;
    DocTextStyle style;
    std::wstring east_asia;
    unsigned explicit_flags = 0;

    size_t RunBudget() const {
        // Escaped target and font characters expand by at most 3x.
        if (!flags && style.empty() && east_asia.empty()) return 0;
        return 48 + 3 * (target.size() + (std::max)(style.font.size(), east_asia.size()));
    }
};
struct Picture { std::wstring path, alt, width_emu, placement; };
struct Line {
    std::vector<Piece> pieces;
    int alignment = 0;
    uint32_t background = kDocNoColor;
};
struct Callout : Line { std::wstring width_emu, placement; };
struct ParagraphPart {
    std::vector<Piece> pieces;
    std::vector<Picture> pictures;
    std::vector<Callout> callouts;
    bool column_after = false;
};
struct Para : ParagraphPart {
    Style style;
    std::wstring trailing_notes;
    int outline = 0;
    int num_id = -1, ilvl = -1;
    bool pageable = false, page_after = false;
    bool in_cell = false, cell_page = false;
    bool deferred_style = false;
    std::vector<ParagraphPart> previous_pages;

    void BreakPage(bool column = false) {
        if (!previous_pages.empty() && pieces.empty() && pictures.empty() && callouts.empty()) {
            if (!column) previous_pages.back().column_after = false;
            return;
        }
        column_after = column;
        previous_pages.push_back(std::exchange(static_cast<ParagraphPart&>(*this), {}));
    }

    size_t size() const { size_t n = 0; for (const auto& p : pieces) n += p.text.size(); return n; }
};
struct FragmentCursor { size_t piece = 0, offset = 0; };
struct Cell : Line {
    FragmentCursor cursor;
    size_t span = 1;
    unsigned vertical_merge = 0;
};

size_t CountRunWords(std::wstring_view text, bool& in_word);

// XmlPull takes a complete view. Feed it slices ending just before a tag, so
// text/entities, quoted attributes, comments and CDATA cannot straddle views.
class DocumentXml {
public:
    bool Open(const std::wstring& path, const std::string& part) { return stream_.Open(path, part); }
    void OpenPart(std::wstring source) {
        source_ = std::move(source);
        xml_ = XmlPull(source_, false);
        eof_ = true;
    }
    void Pause() noexcept { if (!eof_) stream_.Pause(); }
    bool failed() const { return failed_; }
    size_t depth() const { return depth_; }
    const std::wstring& name() const { return xml_.name(); }
    const std::wstring& text() const { return xml_.text(); }
    bool self_closing() const { return xml_.self_closing(); }
    std::wstring Attr(std::wstring_view key) const { return xml_.Attr(key); }
    std::wstring QAttr(std::wstring_view key) const { return xml_.QAttr(key); }

    // Select the first AlternateContent branch we can actually render. An
    // unsupported drawing can still have a useful VML fallback. Nested choices
    // share the output counter, so a successful inner choice also commits its parent.
    void SelectAlternative(std::wstring_view text = {}) {
        if (!alternatives_.empty() && (text.empty() || text.find_first_not_of(L" \t\r\n") != text.npos)) ++output_;
    }

    XmlPull::Kind Next() {
        for (;;) {
            const auto kind = NextRaw();
            if (kind == XmlPull::Open && name() == L"AlternateContent" && !self_closing()) {
                alternatives_.push_back({depth_, output_});
                continue;
            }
            if (alternatives_.empty()) return kind;
            const auto& group = alternatives_.back();
            if (kind == XmlPull::Close && depth_ < group.depth) {
                alternatives_.pop_back();
                continue;
            }
            if (kind == XmlPull::Open && depth_ == group.depth + (self_closing() ? 0u : 1u) &&
                (name() == L"Choice" || name() == L"Fallback")) {
                if (group.output != output_) SkipElement();
                continue;
            }
            return kind;
        }
    }

    void SkipElement() {
        if (self_closing()) return;
        const size_t level = depth_;
        while (NextRaw() != XmlPull::Eof && depth_ >= level) {}
    }

private:
    struct Alternative { size_t depth, output; };
    std::vector<Alternative> alternatives_;
    size_t output_ = 0;

    XmlPull::Kind NextRaw() {
        while (!failed_) {
            if (IsCurrentRequestCancelled()) { failed_ = true; break; }
            const auto kind = xml_.Next();
            if (kind == XmlPull::Open && !xml_.self_closing()) ++depth_;
            else if (kind == XmlPull::Close && depth_) --depth_;
            if (kind != XmlPull::Eof) return kind;
            if (eof_ || !Refill()) break;
        }
        return XmlPull::Eof;
    }

    bool ReadMore() {
        constexpr size_t kReadBytes = 32u * 1024;
        const size_t start = bytes_.size();
        const size_t capacity = (std::min)(kReadBytes, kMaxPartBytes - total_ + 1);
        bytes_.resize(start + capacity);
        size_t got = 0;
        if (!stream_.Read(bytes_.data() + start, capacity, got) || got > kMaxPartBytes - total_) {
            failed_ = true;
            return false;
        }
        if (!got) {
            eof_ = true;
            stream_.Close();
        }
        total_ += got;
        bytes_.resize(start + got);
        // Preserve the BOM for DecodeDocumentText on every UTF-16 slice.
        const bool utf16 = bytes_.size() >= 2 && ((bytes_[0] == 0xff && bytes_[1] == 0xfe) ||
                                                  (bytes_[0] == 0xfe && bytes_[1] == 0xff));
        size_t end = bytes_.size();
        if (got && utf16) {
            end &= ~size_t{1};
        } else if (got && end && bytes_.back() >= 0x80) {
            // Keep the last UTF-8 sequence for the next read if it may be partial.
            size_t lead = end - 1;
            while (lead && end - lead < 4 && (bytes_[lead] & 0xc0) == 0x80) --lead;
            if (bytes_[lead] >= 0xc0) end = lead;
        }
        unsigned char tail[4]{};
        const size_t count = bytes_.size() - end;
        std::copy_n(bytes_.data() + end, count, tail);
        bytes_.resize(end);
        source_ += DecodeDocumentText(bytes_);
        bytes_.resize(utf16 ? 2u : 0u);
        bytes_.insert(bytes_.end(), tail, tail + count);
        return true;
    }

    bool Refill() {
        source_.erase(0, consumed_);
        consumed_ = 0;
        size_t scan = 0;
        std::wstring_view terminator;
        while (!consumed_) {
            if (IsCurrentRequestCancelled()) { failed_ = true; return false; }
            if (!ReadMore()) return false;
            if (eof_) {
                consumed_ = source_.size();
                break;
            }
            for (;;) {
                if (!terminator.empty()) {
                    const auto end = source_.find(terminator, scan);
                    if (end == std::wstring::npos) {
                        scan = (std::max)(scan, source_.size() - terminator.size() + 1);
                        break;
                    }
                    scan = end + terminator.size();
                    terminator = {};
                }
                const auto tag = source_.find(L'<', scan);
                if (tag == std::wstring::npos) { scan = source_.size(); break; }
                consumed_ = scan = tag;
                const auto rest = std::wstring_view(source_).substr(tag);
                if (rest.size() < 9) break;
                if (rest.starts_with(L"<!--")) terminator = L"-->";
                else if (rest.starts_with(L"<![CDATA[")) terminator = L"]]>";
                else if (rest.starts_with(L"<?")) terminator = L"?>";
                ++scan;
            }
        }
        xml_ = XmlPull(std::wstring_view(source_).substr(0, consumed_), false);
        return consumed_ != 0;
    }

    ZipEntryStream stream_;
    size_t total_ = 0, consumed_ = 0, depth_ = 0;
    std::vector<unsigned char> bytes_;
    std::wstring source_;
    XmlPull xml_{{}, false};
    bool eof_ = false;  // A paused entry has no open handle but can still supply data.
    bool failed_ = false;
};

std::wstring SectionAnchor(uint32_t section) {
    return L"A\tsection\t" + std::to_wstring(section) + L'\n';
}

class Converter {
public:
    explicit Converter(const std::wstring& path)
        : path_(path), parts_(ResolveWordPackageParts(path)), base_dir_w_(FromUtf8(parts_.base_dir)) {}
    Converter(const Converter&) = delete;
    Converter& operator=(const Converter&) = delete;

    bool Open() { return x_.Open(path_, parts_.document); }
    void Pause() noexcept { x_.Pause(); }

    // One complete leaf, table or section margin. A numbered header must
    // be inserted at the already emitted section anchor, not appended here.
    bool Next(std::wstring& block, uint32_t* header_section = nullptr) {
        if (header_section) *header_section = 0;
        DocPayload out(kDocxPayloadChars);
        out.str().clear();
        while (!out.blocks()) {
            if (out.full() || x_.failed() || IsCurrentRequestCancelled()) return false;
            if (!rows_.empty()) {
                EmitRows(out);
                continue;
            }
            if (!leaves_.empty()) {
                if (leaves_.front().page_break || leaves_.front().column_break) {
                    pending_page_ |= leaves_.front().page_break;
                    pending_column_ |= leaves_.front().column_break;
                    leaves_.pop_front();
                } else {
                    EmitLeaf(out);
                }
                continue;
            }
            if (in_table_) {
                ParseTable();
                continue;
            }
            // Paragraph sectPr precedes the paragraph runs in XML. Drain
            // those runs before closing the section or emitting its footer.
            if (resolve_margins_) ResolveMargins();
            if (!section_header_.empty()) {
                block = std::exchange(section_header_, {});
                if (need_anchor_) {
                    block.insert(0, SectionAnchor(section_));
                    need_anchor_ = false;
                } else if (header_section) {
                    *header_section = section_;
                }
                return true;
            }
            if (!page_margins_.empty()) {
                auto& margin = page_margins_.front();
                if (header_section) *header_section = margin.first;
                block = std::move(margin.second);
                page_margins_.pop_front();
                return true;
            }
            if (end_section_) {
                end_section_ = false;
                section_ = ++last_anchor_;
                section_start_ += page_breaks_;
                page_breaks_ = 0;
                need_anchor_ = true;
                if (!section_footer_.empty()) {
                    block = std::exchange(section_footer_, {});
                    return true;
                }
            }
            const auto k = x_.Next();
            if (k == XmlPull::Eof) {
                if (!saw_document_ || x_.failed() || IsCurrentRequestCancelled()) return false;
                if (owner_ && !part_closed_) return false;
                pending_page_ = false;
                pending_column_ = false;
                if (next_note_ == note_order_.size()) {
                    if (section_footer_.empty()) break;
                    block = std::exchange(section_footer_, {});
                    return !IsCurrentRequestCancelled();
                }
                if (!note_rule_) {
                    out.Rule();
                    note_rule_ = true;
                } else {
                    out.Begin(L'p');
                    out.Text(L"[" + std::to_wstring(next_note_ + 1) + L"] ", kDocBold);
                    out.Text(note_order_[next_note_++]->text);
                    out.End();
                }
                continue;
            }
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (owner_ && !x_.depth() && n == root_) part_closed_ = true;
                if (n == L"body" && x_.depth() == 1) in_body_ = false;
                continue;
            }
            if (k != XmlPull::Open) continue;
            if (owner_ && (part_closed_ || (!saw_document_ && n != root_))) return false;
            if (!saw_document_ && n == root_) {
                saw_document_ = true;
            } else if (!saw_document_) {
                continue;
            } else if (!owner_ && n == L"body" && x_.depth() == 2) {
                in_body_ = true;
            } else if (n == L"p") {
                Para p;
                p.pageable = in_body_ && !owner_;
                ParseParagraph(p);
                Queue(p);
            } else if (n == L"oMathPara" || n == L"oMath") {
                Para p;
                p.style = StyleSheet().defaults;
                ParseMath(p);
                Queue(p);
            } else if (n == L"tbl" && !x_.self_closing()) {
                table_columns_ = table_rows_seen_ = 0;
                table_grid_.clear();
                preserve_grid_ = false;
                leading_headers_ = true;
                table_style_ = {};
                table_rules_ = {};
                auto& styles = StyleSheet();
                styles.ApplyTable(table_style_, table_rules_, styles.table, theme_);
                in_table_ = true;
            } else if (n == L"txbxContent") {
                Para box;
                ParseTextBox(box);
                Queue(box);
            } else if (n == L"sectPr" && in_body_ && x_.depth() == (x_.self_closing() ? 2u : 3u)) {
                ReadSection(true);
            } else if (n == L"sectPr" || n == L"sectPrChange" || n == L"Fallback" || n == L"del" ||
                       n == L"moveFrom") {
                x_.SkipElement();
            }
        }
        if (out.full() || x_.failed() || IsCurrentRequestCancelled()) return false;
        // Defer separators until there is real content on both sides. Keeping
        // the marker with the next block also prevents a dangling page end
        // when the response size or block count crosses a stream boundary.
        if (out.blocks()) {
            const bool starts_section = need_anchor_;
            if (need_anchor_) {
                out.str().insert(0, SectionAnchor(section_));
                need_anchor_ = false;
            }
            if ((pending_page_ && emitted_body_) || (pending_column_ && !pending_page_)) {
                DocPayload page(64);
                page.str().clear();
                page.Begin(L'r', pending_page_ ? L"page" : L"column");
                page.End(true);
                if (pending_page_ && starts_section) {
                    ++section_start_;
                } else if (pending_page_) {
                    // Section properties are at the *end* of a section. Keep
                    // only enough insertion points for first, even and default
                    // margins, using the same anchors as late section headers.
                    if (page_breaks_ < std::size(page_anchors_)) {
                        auto& anchors = page_anchors_[page_breaks_];
                        anchors.before = ++last_anchor_;
                        anchors.after = ++last_anchor_;
                        page.str().insert(0, SectionAnchor(anchors.before));
                        page.str() += SectionAnchor(anchors.after);
                    }
                    ++page_breaks_;
                }
                out.str().insert(0, page.str());
            }
            pending_page_ = false;
            pending_column_ = false;
            emitted_body_ = true;
        }
        block.swap(out.str());
        return true;
    }

    size_t words() const noexcept { return words_; }
    std::wstring TakeHeader() { return std::exchange(first_header_, {}); }

private:
    // Running headers and footers share styles and the document image budget,
    // but resolve their own relationships and have independent list counters.
    Converter(Converter& owner, const std::wstring& target, RelationshipKind kind)
        : path_(owner.path_), parts_(owner.parts_), theme_(owner.theme_), owner_(&owner),
          root_(kind == RelationshipKind::Header ? L"hdr" : L"ftr") {
        const auto slash = target.rfind(L'/');
        const size_t base = slash == std::wstring::npos ? 0 : slash + 1;
        base_dir_w_ = target.substr(0, base);
        parts_.rels = ToUtf8(base_dir_w_ + L"_rels/" + target.substr(base) + L".rels");
    }

    enum class PageType { Standard, Title, Even };

    struct MarginState {
        std::wstring standard, title, even;
        std::wstring active_id, active_content;
        PageType active_type = PageType::Standard;
    };

    bool EvenAndOddHeaders() {
        if (even_and_odd_) return *even_and_odd_;
        even_and_odd_ = false;
        const Relationship* settings = nullptr;
        for (const auto& entry : Relationships()) {
            const auto& rel = entry.second;
            if (rel.kind != RelationshipKind::Settings) continue;
            if (settings || rel.external || rel.target.empty() || rel.target.find(L':') != std::wstring::npos)
                return false;
            settings = &rel;
        }
        if (!settings || IsCurrentRequestCancelled()) return false;
        const auto xml = ReadXmlPartUtf8(path_, ToUtf8(settings->target), kMarginPartBytes);
        XmlPull x(xml, false);
        bool root = false;
        for (XmlPull::Kind k; !IsCurrentRequestCancelled() && (k = x.Next()) != XmlPull::Eof;) {
            if (k == XmlPull::Close && x.name() == L"settings") break;
            if (k != XmlPull::Open) continue;
            if (!root) {
                if (x.name() != L"settings" || x.self_closing()) return false;
                root = true;
            } else if (x.name() == L"evenAndOddHeaders") {
                even_and_odd_ = On(x);
                break;
            } else x.SkipPropertyTree();
        }
        return *even_and_odd_;
    }

    std::wstring ChangedMargin(MarginState& state, PageType type, RelationshipKind kind) {
        const auto& id = type == PageType::Title ? state.title : type == PageType::Even ? state.even : state.standard;
        if (id == state.active_id) return {};
        state.active_id = id;
        auto content = ReadMargin(id, kind);
        if (content == state.active_content) return {};
        state.active_content = content;
        return content;
    }

    void ResolveMargins() {
        resolve_margins_ = false;
        // A short section without alternate page styles retains the old
        // one-header / one-footer path, including inherited content suppression.
        const bool alternate = (!headers_.even.empty() || !footers_.even.empty() || !headers_.standard.empty() ||
                                !footers_.standard.empty()) && EvenAndOddHeaders();
        if (alternate) page_layout_.flags |= 128;
        const auto page_type = [&](uint32_t index) {
            if (!index && title_page_) return PageType::Title;
            if (alternate && !((section_start_ + index) & 1u)) return PageType::Even;
            return PageType::Standard;
        };
        const auto last = page_type(page_breaks_);
        const auto place = [&](MarginState& state, RelationshipKind kind) {
            const bool header = kind == RelationshipKind::Header;
            bool seen[3]{};
            std::wstring first_content, last_id, last_content;
            for (uint32_t index = 0; index <= page_breaks_ && index < 3 && !IsCurrentRequestCancelled(); ++index) {
                const auto type = page_type(index);
                auto& done = seen[static_cast<unsigned>(type)];
                if (done) continue;
                done = true;
                auto content = ChangedMargin(state, type, kind);
                // Different relationship IDs can still resolve to the same
                // rendered content. Reuse the prior slot when de-duplicated.
                if (!index && type == state.active_type && content.empty() && !state.active_content.empty())
                    page_layout_.flags |= (header ? 1 : 2) << (2 * static_cast<int>(type));
                if (type == last) {
                    last_id = state.active_id;
                    last_content = state.active_content;
                }
                if (!index) first_content = state.active_content;
                if (content.empty() || (index && first_content == content)) continue;
                std::wstring prefix = header ? L"L\tmargin\theader\t" : L"L\tmargin\tfooter\t";
                prefix += type == PageType::Title ? L"first\n" : type == PageType::Even ? L"even\n" : L"default\n";
                content.insert(0, prefix);
                content += L"L\tmargin\tend\n";
                layout_specified_ = true;
                if (header && !index) {
                    (section_ == 1 ? first_header_ : section_header_) = std::move(content);
                } else if (!header && type == last) {
                    section_footer_ = std::move(content);
                } else {
                    const auto anchor = header ? page_anchors_[index - 1].after : page_anchors_[index].before;
                    page_margins_.emplace_back(anchor, std::move(content));
                }
            }
            // The next section inherits the margin visible on the final page,
            // even if its content was emitted on an earlier page of this one.
            state.active_id = std::move(last_id);
            state.active_content = std::move(last_content);
            state.active_type = last;
        };
        place(headers_, RelationshipKind::Header);
        place(footers_, RelationshipKind::Footer);
        if (layout_specified_) {
            // Section dimensions arrive at sectPr. Reuse the same bounded
            // prefix and late insertion path even when there is no header.
            auto& prefix = section_ == 1 ? first_header_ : section_header_;
            prefix.insert(0, page_layout_.Record(section_));
        }
    }

    bool ReadSection(bool final_section) {
        // Missing references link to the previous section by type. An
        // explicitly invalid or external relationship must not inherit.
        struct References { std::optional<std::wstring> header, footer; };
        References standard, title, even;
        bool title_page = false, next_page = false;
        page_layout_.type = 0;
        page_layout_.flags = 0;
        page_layout_.number_start.reset();
        layout_specified_ = page_layout_.columns > 1;
        page_layout_.columns = 1;
        bool closed = x_.self_closing();
        while (!closed) {
            const auto k = x_.Next();
            if (k == XmlPull::Eof) return false;
            const auto& n = x_.name();
            if (k == XmlPull::Close && n == L"sectPr") {
                closed = true;
                break;
            }
            if (k != XmlPull::Open) continue;
            if (n == L"cols") {
                page_layout_.ReadColumns(x_);
                layout_specified_ |= page_layout_.columns > 1;
                continue;
            }
            if (page_layout_.Read(x_)) layout_specified_ = true;
            if (n == L"titlePg") title_page = title_page || On(x_);
            else if (n == L"type") next_page = x_.Attr(L"val") == L"nextPage";
            else if (n == L"pgNumType") {
                const int start = ToInt(x_.Attr(L"start"), -1);
                if (start >= 0) {
                    section_start_ = static_cast<uint32_t>(start);
                    page_layout_.number_start = start;
                    layout_specified_ = true;
                }
            } else if (n == L"headerReference" || n == L"footerReference") {
                const auto type = x_.Attr(L"type");
                if (type == L"default" || type == L"first" || type == L"even") {
                    auto& refs = type == L"first" ? title : type == L"even" ? even : standard;
                    auto& id = n == L"headerReference" ? refs.header : refs.footer;
                    id = id ? std::wstring{} : x_.QAttr(L"r:id");
                }
            }
            x_.SkipElement();  // Includes prior revisions inside sectPrChange.
        }
        const auto link = [&](std::wstring& current, std::optional<std::wstring>& ref, int bit) {
            if (!current.empty() && (!ref || current == *ref)) page_layout_.flags |= bit;
            if (ref || !current.empty()) layout_specified_ = true;
            if (ref) current = std::move(*ref);
        };
        link(headers_.standard, standard.header, 1);
        link(footers_.standard, standard.footer, 2);
        link(headers_.title, title.header, 4);
        link(footers_.title, title.footer, 8);
        link(headers_.even, even.header, 16);
        link(footers_.even, even.footer, 32);
        if (title_page) {
            page_layout_.flags |= 64;
            layout_specified_ = true;
        }
        title_page_ = title_page;
        resolve_margins_ = true;
        end_section_ = !final_section;
        return !final_section && next_page;
    }

    std::wstring ReadMargin(const std::wstring& id, RelationshipKind kind) {
        if (owner_ || id.empty() || IsCurrentRequestCancelled()) return {};
        const auto& rels = Relationships();
        const auto it = rels.find(id);
        if (it == rels.end() || it->second.kind != kind || it->second.external) return {};
        const auto& target = it->second.target;
        if (target.empty() || target.find(L':') != std::wstring::npos) return {};
        auto xml = ReadXmlPartUtf8(path_, ToUtf8(target), kMarginPartBytes);
        if (xml.empty() || IsCurrentRequestCancelled()) return {};
        Converter part(*this, target, kind);
        part.x_.OpenPart(std::move(xml));
        std::wstring result, block;
        while (part.Next(block)) {
            if (block.empty()) return result;
            if (result.size() + block.size() > kMarginPayloadChars) break;
            result += block;
        }
        return {};  // An unreadable optional part must not invalidate the body.
    }

    Styles& StyleSheet() {
        if (owner_) return owner_->StyleSheet();
        if (!styles_) styles_.emplace(ReadStyles(path_, parts_.styles, theme_));
        return *styles_;
    }

    void AddText(Para& p, std::wstring_view text, const RunFormat& run) {
        if (text.empty()) return;
        x_.SelectAlternative(text);
        const unsigned flags = run.flags | (link_.empty() ? 0u : kDocLink);
        const unsigned mask = p.deferred_style ? run.mask : 0;
        if (!p.pieces.empty() && p.pieces.back().flags == flags && p.pieces.back().target == link_ &&
            p.pieces.back().style == run.text && p.pieces.back().east_asia == run.east_asia &&
            p.pieces.back().explicit_flags == mask)
            p.pieces.back().text += text;
        else
            p.pieces.push_back({std::wstring(text), flags, link_, run.text, run.east_asia, mask});
    }

    const std::map<std::wstring, Relationship>& Relationships() {
        if (!rels_) rels_.emplace(ReadRelationships(path_, parts_.rels, base_dir_w_,
                                                    owner_ ? kMarginPartBytes : kMaxPartBytes));
        return *rels_;
    }

    void AddPicture(Para& p, const std::wstring& id, const std::wstring& alt) {
        if (id.empty() || IsCurrentRequestCancelled()) return;
        const auto& rels = Relationships();
        const auto it = rels.find(id);
        if (it == rels.end() || it->second.external || it->second.target.empty()) return;
        if (owner_ && (it->second.kind != RelationshipKind::Image || !owner_->margin_images_left_ ||
                       !owner_->margin_bytes_left_ || it->second.target.find(L':') != std::wstring::npos)) return;
        const size_t limit = owner_ ? owner_->margin_bytes_left_ : 24u * 1024u * 1024u;
        if (owner_) --owner_->margin_images_left_;
        std::vector<unsigned char> bytes;
        if (!ReadZipEntry(path_, ToUtf8(it->second.target), limit, bytes, nullptr)) return;
        if (owner_) owner_->margin_bytes_left_ -= bytes.size();
        const size_t dot = it->second.target.find_last_of(L'.');
        const std::wstring ext = dot == std::wstring::npos ? L".png" : it->second.target.substr(dot);
        const auto file = (owner_ ? owner_->images_ : images_).Store(bytes, ext);
        if (!file.empty()) {
            x_.SelectAlternative();
            p.pictures.push_back({file, alt, {}, {}});
        }
    }

    void AddNote(Para& p, std::wstring_view reference) {
        if (owner_) return;
        const auto id = x_.Attr(L"id");
        if (!IsNoteId(id)) return;
        const size_t kind = reference == L"footnoteReference" ? 0 : reference == L"endnoteReference" ? 1 : 2;
        static constexpr std::string_view suffix[] = {"/footnotes", "/endnotes", "/comments"};
        static constexpr std::wstring_view item[] = {L"footnote", L"endnote", L"comment"};
        auto& notes = notes_[kind];
        if (!notes) notes.emplace(ReadNotes(path_, parts_, suffix[kind], item[kind]));
        const auto it = notes->find(id);
        if (it == notes->end()) return;
        auto& note = it->second;
        if (!note.number) {
            note_order_.push_back(&note);
            note.number = note_order_.size();
        }
        // These labels link the reflowed copy to its note, not Word's page-specific numbering.
        const auto label = L" [" + std::to_wstring(note.number) + L"]";
        if (kind == 0) AddText(p, label, p.style.run);
        else p.trailing_notes += label;  // Review anchors can fall in the middle of a searchable word.
    }

    void ParseRun(Para& p, DocxFormula* formula = nullptr) {
        RunFormat run = p.style.run;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == L"r") return;
                continue;
            }
            if (k == XmlPull::Text) {
                if (in_text_) AddText(p, x_.text(), run);
                continue;
            }
            // Open
            if (formula && n != L"rPr" && n != L"t") formula->enabled = false;
            if (n == L"rPr") {
                RunFormat direct;
                std::wstring character;
                ReadRunProperties(x_, direct, theme_, &character, false, formula);
                if (!character.empty()) {
                    Style style;
                    StyleSheet().Apply(style, character);
                    run.Apply(style.run);
                }
                run.Apply(direct);
                if (formula) {
                    const auto& base = p.style.run.text;
                    if (run.flags || run.hidden || !character.empty() || run.text.highlight != base.highlight ||
                        (run.text.color != base.color && run.text.color != kAutoColor) ||
                        (run.text.font != base.font && run.text.font != L"Cambria Math") ||
                        run.text.half_points != base.half_points) formula->enabled = false;
                }
            } else if ((run.hidden && (owner_ || text_box_depth_ || n == L"drawing" || n == L"pict")) ||
                       n == L"moveFrom" || n == L"del") {
                if (run.hidden) x_.SelectAlternative();
                x_.SkipElement();
            } else if (n == L"t") {
                if (x_.self_closing()) continue;
                in_text_ = true;
                for (XmlPull::Kind t; (t = x_.Next()) != XmlPull::Eof;) {
                    if (t == XmlPull::Text) {
                        if (formula) formula->Literal(x_.text());
                        AddText(p, x_.text(), run);
                    } else if (t == XmlPull::Close && x_.name() == L"t") break;
                }
                in_text_ = false;
            } else if (n == L"tab" || n == L"ptab") {
                AddText(p, L"\t", run);
            } else if (n == L"br" || n == L"lastRenderedPageBreak") {
                const auto type = n == L"br" ? x_.Attr(L"type") : L"page";
                if (type == L"page") {
                    if (run.hidden || formula) continue;
                    if (p.pageable) p.BreakPage();
                    else if (p.in_cell) p.cell_page = true;
                } else if (type == L"column" && p.pageable) {
                    if (!run.hidden && !formula) p.BreakPage(true);
                } else AddText(p, L"\n", run);
            } else if (n == L"cr") {
                AddText(p, L"\n", run);
            } else if (n == L"noBreakHyphen") {
                AddText(p, L"\u2011", run);
            } else if (n == L"softHyphen") {
                AddText(p, L"\u00AD", run);
            } else if (n == L"drawing") {
                ParseDrawing(p, L"drawing");
            } else if (n == L"pict" || n == L"object") {
                ParseDrawing(p, n == L"pict" ? L"pict" : L"object");
            } else if (n == L"footnoteReference" || n == L"endnoteReference" || n == L"commentReference") {
                if (!run.hidden) AddNote(p, n);
                x_.SkipElement();
            } else if (n == L"delText" || n == L"instrText" || n == L"Fallback") {
                x_.SkipElement();
            }
        }
    }

    // One frame per textbox. Keep explicit paragraph boundaries and individual
    // rich runs, so a position or border never applies to just the first line.
    std::optional<size_t> ParseTextBox(Para& owner, docx_layout::Drawing* frame = nullptr) {
        if (x_.self_closing()) return {};
        if (text_box_depth_ >= 16) { x_.SkipElement(); return {}; }
        ++text_box_depth_;
        const auto level = x_.depth();
        auto outer_link = std::exchange(link_, {});
        std::optional<size_t> index;
        size_t breaks = 0;
        std::wstring alignment;
        bool mixed = false;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close && x_.depth() < level) break;
            if (k != XmlPull::Open) continue;
            if (n == L"p") {
                Para inner;
                ParseParagraph(inner);
                if (index) ++breaks;
                if (inner.size()) {
                    if (frame && alignment.size() < 256) {
                        const auto value = static_cast<wchar_t>(L'0' + inner.style.alignment);
                        mixed |= !alignment.empty() && value != alignment.front();
                        if (breaks > 1) alignment.append((std::min)(breaks - 1, 255 - alignment.size()), L'0');
                        alignment += value;
                        for (const auto& piece : inner.pieces) {
                            if (alignment.size() >= 256) break;
                            const auto lines = static_cast<size_t>(std::count(piece.text.begin(), piece.text.end(), L'\n'));
                            alignment.append((std::min)(lines, 256 - alignment.size()), value);
                        }
                    }
                    if (!index) {
                        index = owner.callouts.size();
                        auto& box = owner.callouts.emplace_back();
                        box.alignment = inner.style.alignment;
                        box.background = inner.style.background;
                        box.pieces = std::move(inner.pieces);
                    } else {
                        auto& pieces = owner.callouts[*index].pieces;
                        pieces.push_back({std::wstring(breaks, L'\n'), 0, {}, {}, {}});
                        breaks = 0;
                        for (auto& piece : inner.pieces) pieces.push_back(std::move(piece));
                    }
                }
                for (auto& pic : inner.pictures) owner.pictures.push_back(std::move(pic));
                for (auto& sub : inner.callouts) owner.callouts.push_back(std::move(sub));
            } else if (frame && n == L"bodyPr") {
                frame->BodyProperties(x_);
            } else if (n == L"Fallback" || n == L"del" || n == L"moveFrom") {
                x_.SkipElement();
            }
        }
        link_ = std::move(outer_link);
        --text_box_depth_;
        if (frame) {
            frame->alignments.clear();
            if (mixed) for (wchar_t code : alignment) {
                if (!frame->alignments.empty()) frame->alignments += L',';
                frame->alignments += code;
            }
        }
        return index;
    }

    void VmlPaint(docx_layout::Drawing& drawing, bool line, bool child) {
        auto& paint = line ? drawing.stroke : drawing.fill;
        const auto enabled = Lower(x_.Attr(child ? L"on" : line ? L"stroked" : L"filled"));
        if (enabled == L"f" || enabled == L"false" || enabled == L"off" || enabled == L"0") {
            paint = L"none";
            return;
        }
        if (child && paint == L"none") return;
        const auto value = x_.Attr(child ? L"color" : line ? L"strokecolor" : L"fillcolor");
        if (!value.empty()) {
            const auto rgb = value.front() == L'#' ? WordRgb(std::wstring_view(value).substr(1, 6)) : Highlight(value);
            if (rgb <= 0xffffff) paint = docx_layout::DrawingRgb(rgb);
            else if (value == L"none") paint = L"none";
        }
        if (line) {
            auto weight = docx_layout::VmlLength(x_.Attr(child ? L"weight" : L"strokeweight"), true);
            if (!weight.empty()) drawing.weight = std::move(weight);
        }
    }

    // Pictures (a:blip / v:imagedata) and embedded shape text boxes (w:txbxContent).
    void ParseDrawing(Para& p, const std::wstring& element) {
        if (x_.self_closing()) return;
        std::wstring alt;
        docx_layout::Drawing drawing;
        docx_layout::PictureTransform picture_transform;
        std::vector<docx_layout::VmlGroup> groups;
        size_t shape = 0, solid = 0, line = 0, vml = 0, deep_group = 0;
        size_t blip_fill = 0, transform = 0;
        bool hidden = false;
        // Body properties, picture strokes, relative sizes and VML wrapping
        // can all follow their content. Only retain indices into this paragraph.
        std::optional<size_t> picture, text;
        const auto finish = [&] {
            if (picture) {
                auto& image = p.pictures[*picture];
                image.width_emu = drawing.cx;
                image.placement = drawing.Record(&picture_transform);
                picture.reset();
            }
            if (text) {
                auto& box = p.callouts[*text];
                box.width_emu = drawing.cx;
                box.placement = drawing.Record();
                if (box.background == kDocNoColor && drawing.fill.size() == 6) box.background = WordRgb(drawing.fill);
                text.reset();
            }
        };
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == element) break;
                if (x_.depth() < shape) shape = 0;
                if (x_.depth() < solid) solid = 0;
                if (x_.depth() < line) line = 0;
                if (x_.depth() < blip_fill) blip_fill = 0;
                if (x_.depth() < transform) transform = 0;
                if (x_.depth() < vml) { finish(); vml = 0; drawing = {}; }
                if (x_.depth() < deep_group) deep_group = 0;
                if (!groups.empty() && x_.depth() < groups.back().depth) groups.pop_back();
            }
            if (k != XmlPull::Open) continue;
            const auto parent = x_.depth() - (!x_.self_closing() && x_.depth() ? 1u : 0u);
            if (hidden || n == L"Fallback" || n == L"del" || n == L"moveFrom") x_.SkipElement();
            else if (n == L"txbxContent" || n == L"txBody") {
                if (text) finish();
                text = ParseTextBox(p, &drawing);
            } else if (n == L"anchor" || n == L"inline") {
                finish();
                drawing = {};
                picture_transform = {};
                drawing.Distances(x_);
                if (n == L"inline") drawing.wrap = L"inline";
                else {
                    const auto value = x_.Attr(L"simplePos");
                    drawing.simple = value == L"1" || value == L"true" || value == L"on";
                    const auto behind = x_.Attr(L"behindDoc");
                    if (behind == L"1" || behind == L"true" || behind == L"on") drawing.behind = L"1";
                    else if (behind == L"0" || behind == L"false" || behind == L"off") drawing.behind = L"0";
                }
            } else if (n == L"simplePos" && drawing.simple) {
                drawing.rel_h = drawing.rel_v = L"page";
                drawing.x = docx_layout::Coordinate(x_.Attr(L"x"), true);
                drawing.y = docx_layout::Coordinate(x_.Attr(L"y"), true);
            } else if (n == L"positionH" || n == L"positionV") {
                drawing.Position(x_, n == L"positionH");
            } else if (n == L"sizeRelH" || n == L"sizeRelV") {
                drawing.RelativeSize(x_, n == L"sizeRelH");
            } else if (n == L"wrapSquare" || n == L"wrapNone" || n == L"wrapTopAndBottom" ||
                       n == L"wrapTight" || n == L"wrapThrough") {
                drawing.wrap = n;
                drawing.side = docx_layout::Keyword(x_.Attr(L"wrapText"));
                drawing.Distances(x_);
            } else if (n == L"docPr") {
                alt = x_.Attr(L"descr");
                const auto value = x_.Attr(L"hidden");
                hidden = value == L"1" || value == L"true" || value == L"on";
                if (hidden) x_.SelectAlternative();
            } else if (n == L"wsp" || n == L"pic" || n == L"sp") {
                finish();
                picture_transform = {};
                drawing.fill.clear();
                drawing.stroke.clear();
                drawing.weight.clear();
                drawing.geometry.clear();
                drawing.alignments.clear();
                drawing.vertical.clear();
                drawing.inset_l.clear();
                drawing.inset_t.clear();
                drawing.inset_r.clear();
                drawing.inset_b.clear();
            } else if (n == L"blipFill") {
                blip_fill = x_.self_closing() ? 0 : x_.depth();
            } else if (blip_fill && parent == blip_fill && n == L"srcRect") {
                picture_transform.Source(x_);
            } else if (shape && parent == shape && n == L"xfrm") {
                transform = x_.self_closing() ? 0 : x_.depth();
                picture_transform.Orientation(x_);
            } else if (transform && parent == transform && n == L"ext") {
                // The placement extent wins. Some exporters only write the
                // picture's own a:xfrm/a:ext, which is also in EMUs.
                if (drawing.cx.empty()) drawing.cx = docx_layout::Coordinate(x_.Attr(L"cx"));
                if (drawing.cy.empty()) drawing.cy = docx_layout::Coordinate(x_.Attr(L"cy"));
            } else if (n == L"bodyPr") {
                drawing.BodyProperties(x_);
            } else if (n == L"spPr") {
                shape = x_.self_closing() ? 0 : x_.depth();
            } else if (shape && parent == shape && n == L"prstGeom") {
                drawing.geometry = docx_layout::Keyword(x_.Attr(L"prst"));
            } else if (shape && parent == shape && n == L"ln") {
                line = x_.self_closing() ? 0 : x_.depth();
                drawing.weight = docx_layout::Coordinate(x_.Attr(L"w"), true);
            } else if (shape && (parent == shape || parent == line) && n == L"solidFill") {
                solid = x_.self_closing() ? 0 : x_.depth();
            } else if (shape && (parent == shape || parent == line) && n == L"noFill") {
                (line ? drawing.stroke : drawing.fill) = L"none";
            } else if (solid && (n == L"srgbClr" || n == L"schemeClr" || n == L"sysClr")) {
                const auto color = n == L"schemeClr" ? theme_.DrawingColor(x_.Attr(L"val"))
                                                     : WordRgb(x_.Attr(n == L"sysClr" ? L"lastClr" : L"val"));
                (line ? drawing.stroke : drawing.fill) = docx_layout::DrawingRgb(color);
            } else if (solid && n == L"alpha" && x_.Attr(L"val") == L"0") {
                (line ? drawing.stroke : drawing.fill) = L"none";
            } else if (n == L"shape" || (element != L"drawing" &&
                       (n == L"group" || n == L"rect" || n == L"roundrect" || n == L"oval"))) {
                if (x_.self_closing()) continue;
                auto style = Lower(x_.Attr(L"style"));
                std::erase_if(style, [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r'; });
                if (style.find(L"visibility:hidden") != std::wstring::npos || style.find(L"display:none") != std::wstring::npos) {
                    x_.SelectAlternative();
                    x_.SkipElement();
                    continue;
                }
                const auto* group = groups.empty() || deep_group ? nullptr : &groups.back();
                if (n == L"group") {
                    if (deep_group) continue;
                    if (groups.size() >= 16) { deep_group = x_.depth(); continue; }
                    docx_layout::VmlGroup child;
                    child.depth = x_.depth();
                    child.Coordinates(x_.Attr(L"coordorigin"), x_.Attr(L"coordsize"));
                    docx_layout::VmlStyle(child.frame, style, group);
                    groups.push_back(std::move(child));
                    continue;
                }
                finish();
                picture_transform = {};
                docx_layout::VmlStyle(drawing, style, group);
                vml = x_.depth();
                if (n == L"rect") drawing.geometry = L"rect";
                else if (n == L"roundrect") drawing.geometry = L"roundRect";
                else if (n == L"oval") drawing.geometry = L"ellipse";
                VmlPaint(drawing, false, false);
                VmlPaint(drawing, true, false);
            } else if (vml && (n == L"fill" || n == L"stroke")) {
                VmlPaint(drawing, n == L"stroke", true);
            } else if (vml && n == L"textbox") {
                docx_layout::VmlInset(drawing, x_.Attr(L"inset"));
            } else if (n == L"wrap" && (vml || !groups.empty())) {
                auto& target = vml ? drawing : groups.back().frame;
                target.VmlWrap(x_.Attr(L"type"));
                target.side = docx_layout::Keyword(x_.Attr(L"side"));
                if (target.side == L"both") target.side = L"bothSides";
            } else if (n == L"textpath") {
                const auto label = x_.Attr(L"string");
                if (!label.empty()) {
                    x_.SelectAlternative();
                    if (text) finish();
                    text = p.callouts.size();
                    p.callouts.emplace_back().pieces.push_back({label, 0, {}, {}, {}});
                }
            } else if (n == L"extent") {
                drawing.cx = docx_layout::Coordinate(x_.Attr(L"cx"));
                drawing.cy = docx_layout::Coordinate(x_.Attr(L"cy"));
            } else if (n == L"blip" || n == L"imagedata") {
                const auto id = x_.QAttr(n == L"blip" ? L"r:embed" : L"r:id");
                const auto index = p.pictures.size();
                AddPicture(p, id.empty() ? x_.Attr(n == L"blip" ? L"embed" : L"id") : id, alt);
                if (p.pictures.size() > index) {
                    if (picture) finish();
                    picture = index;
                }
            }
        }
        finish();
    }

    void ParseMath(Para& p) {
        if (owner_ && p.style.run.hidden) { x_.SkipElement(); return; }
        const bool display = x_.name() == L"oMathPara";
        if (display && !p.style.alignment) p.style.alignment = 1;
        const auto start = p.pieces.size();
        const auto offset = start ? p.pieces.back().text.size() : 0;
        auto& host = owner_ ? *owner_ : *this;
        DocxFormula formula;
        formula.enabled = link_.empty() && !p.deferred_style && !p.style.run.flags && !p.style.run.hidden &&
                          p.style.run.text.highlight > 0xffffff && host.math_count_ < 256 && host.math_chars_ < 65536;
        ReadDocxMath(x_, [&](std::wstring_view text) { AddText(p, text, p.style.run); },
                     [&] { ParseRun(p, &formula); }, formula);
        if (!formula.enabled || !formula.structured || x_.failed() || IsCurrentRequestCancelled() ||
            formula.source.size() > 65536 - host.math_chars_) return;

        // Keep the original runs untouched until the complete equation is
        // known to be renderable. AddText may have coalesced its first piece
        // with the text preceding the equation.
        Piece math;
        for (size_t i = start ? start - 1 : 0; i < p.pieces.size(); ++i) {
            const auto& piece = p.pieces[i];
            const auto text = std::wstring_view(piece.text).substr(i < start ? offset : 0);
            if (text.empty()) continue;
            if (piece.flags || !piece.target.empty() || text.size() > DocxFormula::kMaxSource - math.text.size()) return;
            math.text.append(text);
        }
        if (math.text.empty() || math.text.back() == L' ') return;
        ++host.math_count_;
        host.math_chars_ += formula.source.size();
        math.flags = display ? kDocDisplayMath : kDocMath;
        math.style = p.style.run.text;
        math.target = std::move(formula.source);
        p.pieces.resize(start);
        if (start) p.pieces.back().text.resize(offset);
        p.pieces.push_back(std::move(math));
    }

    void ParseParagraph(Para& p, const Style* table = nullptr) {
        if (x_.self_closing()) return;
        p.deferred_style = table && !table_rules_.regions.empty();
        if (!p.deferred_style) {
            p.style = StyleSheet().defaults;
            if (table) p.style.Apply(*table);
        } else if (owner_) {
            p.style.run.hidden = table->run.hidden;
        }
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == L"p") {
                    if (!p.trailing_notes.empty()) AddText(p, p.trailing_notes, p.style.run);
                    return;
                }
                if (n == L"hyperlink") link_.clear();
                continue;
            }
            if (k != XmlPull::Open) continue;
            if (n == L"pPr") {
                ParseParagraphProperties(p);
            } else if (n == L"r") {
                if (!x_.self_closing()) ParseRun(p);
            } else if (n == L"oMath" || n == L"oMathPara") {
                ParseMath(p);
            } else if (n == L"txbxContent" || n == L"txBody") {
                ParseTextBox(p);
            } else if (n == L"hyperlink") {
                const std::wstring id = x_.QAttr(L"r:id").empty() ? x_.Attr(L"id") : x_.QAttr(L"r:id");
                const auto& rels = Relationships();
                const auto it = rels.find(id);
                link_.clear();
                // Even a fully escaped link must fit in a fresh table row.
                if (it != rels.end() && it->second.external && it->second.target.size() <= kDocxPayloadChars / 8 &&
                    (!owner_ || it->second.kind == RelationshipKind::Hyperlink)) {
                    const std::wstring lower = Lower(it->second.target);
                    if (lower.rfind(L"http://", 0) == 0 || lower.rfind(L"https://", 0) == 0 ||
                        lower.rfind(L"mailto:", 0) == 0)
                        link_ = it->second.target;
                }
                if (x_.self_closing()) link_.clear();
            } else if (n == L"del" || n == L"moveFrom" || n == L"Fallback") {
                x_.SkipElement();
            }
            // ins, smartTag, sdt, sdtContent, fldSimple, customXml: their runs follow.
        }
    }

    void ParseParagraphProperties(Para& p) {
        if (x_.self_closing()) return;
        std::wstring style;
        int alignment = 0;
        std::optional<bool> page_before;
        docx_layout::Paragraph direct;
        uint32_t background = kDocNoColor;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close && n == L"pPr") break;
            if (k != XmlPull::Open) continue;
            if (!p.in_cell && direct.Read(x_)) continue;
            if (n == L"pStyle") style = x_.Attr(L"val");
            else if (n == L"jc") alignment = Alignment(x_.Attr(L"val"));
            else if (n == L"pageBreakBefore") page_before = On(x_);
            else if (n == L"shd") background = theme_.Color(x_, true);
            else if (n == L"numId") p.num_id = ToInt(x_.Attr(L"val"), -1);
            else if (n == L"ilvl") p.ilvl = ToInt(x_.Attr(L"val"), 0);
            else if (n == L"outlineLvl") { const int l = ToInt(x_.Attr(L"val"), 9); if (l < 6) p.outline = l + 1; }
            else if (n == L"sectPr" && p.pageable && x_.depth() == (x_.self_closing() ? 4u : 5u))
                p.page_after = ReadSection(false);
            else if (n == L"rPr" || n == L"sectPr" || n == L"pPrChange") x_.SkipElement();
        }
        if (!style.empty()) StyleSheet().Apply(p.style, style);
        if (direct.specified()) p.style.layout.Apply(direct);
        if (alignment) p.style.alignment = alignment;
        if (page_before) p.style.page_before = page_before;
        if (background != kDocNoColor) p.style.background = background;
    }

    void Count(const std::vector<Piece>& pieces) {
        bool in_word = false;
        for (const auto& piece : pieces) words_ += CountRunWords(piece.text, in_word);
    }

    struct Leaf {
        std::vector<Piece> pieces;
        int heading = 0, quote = 0, indent = 0;
        std::wstring marker;
        int alignment = 0;
        uint32_t background = kDocNoColor;
        std::wstring width_emu;
        bool page_break = false, column_break = false;
        docx_layout::Paragraph layout;
        std::wstring placement;
    };

    void QueuePageBreak(bool column = false) {
        if (leaves_.empty() || (!leaves_.back().page_break && !leaves_.back().column_break))
            leaves_.emplace_back();
        if (column) leaves_.back().column_break = true;
        else leaves_.back().page_break = true;
    }

    void QueuePictures(std::vector<Picture>& pictures, int quote, int indent, int alignment = 0) {
        for (auto& pic : pictures) {
            Leaf image{{}, 0, quote, indent, {}, alignment, kDocNoColor, std::move(pic.width_emu)};
            image.placement = std::move(pic.placement);
            image.pieces.push_back({pic.alt.empty() ? L"image" : std::move(pic.alt), kDocImage,
                                    std::move(pic.path), {}, {}});
            leaves_.push_back(std::move(image));
        }
    }

    void Queue(Para& p) {
        if (x_.failed() || IsCurrentRequestCancelled()) return;
        const Style& style = p.style;
        const int heading = p.outline ? p.outline : style.heading;
        int num_id = p.num_id >= 0 ? p.num_id : style.num_id;
        int ilvl = p.num_id >= 0 ? (p.ilvl < 0 ? 0 : p.ilvl) : style.ilvl;
        std::wstring marker;
        int indent = 0;
        if (num_id > 0 && !heading) {
            ilvl = (std::clamp)(ilvl, 0, 8);
            if (!numbering_) numbering_.emplace(ReadNumbering(path_, parts_.numbering));
            const Level* level = numbering_->Find(num_id, ilvl);
            if (level && !level->none) {
                indent = ilvl + 1;
                if (level->bullet) {
                    marker = L"u";
                } else {
                    auto& counters = counters_[num_id];
                    counters.resize(9, 0);
                    for (int deeper = ilvl + 1; deeper < 9; ++deeper) counters[deeper] = 0;
                    const int value = counters[ilvl] == 0 ? level->start : counters[ilvl] + 1;
                    counters[ilvl] = value;
                    marker = L"o" + std::to_wstring(value);
                }
            }
        }
        const int quote = style.quote ? 1 : 0;
        // Inline page breaks split the visual content, not the numbered
        // paragraph. Consume the marker only on its first text fragment.
        bool first_text = true;
        const auto queue_part = [&](ParagraphPart& part, bool last) {
            if (!part.pieces.empty()) {
                Count(part.pieces);
                leaves_.push_back({std::move(part.pieces), heading, quote, indent, std::exchange(marker, {}),
                                   style.alignment, style.background, {}});
                auto& layout = leaves_.back().layout;
                layout = style.layout;
                if (layout.specified()) {
                    if (!first_text) layout.before = 0;
                    if (!last) { layout.after = 0; layout.flags &= ~1u; }
                }
                first_text = false;
            }
            QueuePictures(part.pictures, quote, indent, style.alignment);
            for (auto& callout : part.callouts) {
                Count(callout.pieces);
                leaves_.push_back({std::move(callout.pieces), 0, (std::max)(1, quote), indent, {},
                                   callout.alignment, callout.background, std::move(callout.width_emu)});
                leaves_.back().placement = std::move(callout.placement);
            }
        };
        if (p.pageable && style.page_before.value_or(false)) QueuePageBreak();
        for (auto& previous : p.previous_pages) {
            if (IsCurrentRequestCancelled()) return;
            queue_part(previous, false);
            QueuePageBreak(previous.column_after);
        }
        queue_part(p, true);
        if (p.page_after) QueuePageBreak();
    }

    // Both a long paragraph and a single large table cell may need several
    // fragments. Reserve space for escaped text and all formatting runs.
    static void EmitFragment(DocPayload& out, const std::vector<Piece>& pieces,
                             FragmentCursor& cursor, size_t room) {
        const auto is_east = [](wchar_t c) {
            return (c >= 0x2e80 && c <= 0x9fff) || (c >= 0xac00 && c <= 0xd7af) ||
                   (c >= 0xf900 && c <= 0xfaff) || (c >= 0xff00 && c <= 0xffef);
        };
        while (cursor.piece < pieces.size() && out.text().size() < DocPayload::kMaxBlockChars &&
               !IsCurrentRequestCancelled()) {
            const auto& piece = pieces[cursor.piece];
            const auto text = std::wstring_view(piece.text).substr(cursor.offset);
            if (text.empty()) { ++cursor.piece; cursor.offset = 0; continue; }
            const size_t budget = piece.RunBudget();
            if (budget + 4 > room) break;
            size_t length = (std::min)({DocPayload::kMaxBlockChars - out.text().size(),
                                        text.size(), (room - budget) / 2});
            // A math target describes its whole range. Defer it to the next
            // fragment if the remaining block or wire budget would split it.
            const bool math = (piece.flags & (kDocMath | kDocDisplayMath)) != 0;
            if (math && length < text.size()) break;
            // Select fonts at emission time. Alternating scripts in one long
            // text node need only the runs that fit in this response.
            const bool separate = !math && !piece.east_asia.empty() && piece.east_asia != piece.style.font;
            const bool east = separate && (piece.style.font.empty() || is_east(text[0]));
            bool font_change = false;
            if (separate && !piece.style.font.empty()) {
                size_t end = 1;
                while (end < length && is_east(text[end]) == east) ++end;
                font_change = end < length;
                length = end;
            }
            if (!font_change && length < text.size()) {
                if (text[length - 1] >= 0xd800 && text[length - 1] <= 0xdbff) --length;
                // End() trims trailing spaces and breaks. Keep a separator at
                // the start of the next fragment instead of losing it here.
                size_t split = length;
                while (split && (text[split - 1] == L' ' || text[split - 1] == L'\n')) --split;
                if (split || !out.text().empty()) length = split;
            }
            if (east) {
                DocTextStyle style = piece.style;
                style.font = piece.east_asia;
                out.Text(text.substr(0, length), piece.flags, piece.target, style);
            } else {
                out.Text(text.substr(0, length), piece.flags, piece.target, piece.style);
            }
            room -= budget + 2 * length;
            if (length < text.size()) {
                cursor.offset += length;
                if (font_change) continue;
                break;
            }
            ++cursor.piece;
            cursor.offset = 0;
        }
    }

    void EmitLeaf(DocPayload& out) {
        auto& leaf = leaves_.front();
        const bool first = !leaf_cursor_.piece && !leaf_cursor_.offset;
        const size_t reserve = (leaf.layout.specified() ? 64 : 0) + (first ? leaf.placement.size() : 0);
        out.Begin(leaf.heading ? L'h' : L'p', leaf.heading ? std::to_wstring(leaf.heading) : std::move(leaf.width_emu),
                  leaf.quote, leaf.indent, std::move(leaf.marker), leaf.alignment, leaf.background);
        EmitFragment(out, leaf.pieces, leaf_cursor_, kDocxPayloadChars - 128 - reserve);
        out.End();
        const bool last = leaf_cursor_.piece == leaf.pieces.size();
        if (out.blocks()) {
            if (leaf.layout.specified()) out.str().insert(0, leaf.layout.Record(first, last));
            if (first && !leaf.placement.empty()) out.str().insert(0, leaf.placement);
        }
        if (last) {
            leaves_.pop_front();
            leaf_cursor_ = {};
        } else {
            leaf.heading = 0;
            leaf.marker.clear();
        }
    }

    void FormatTableRows() {
        std::map<unsigned, Style> resolved;
        for (size_t i = 0; i < rows_.size() && !IsCurrentRequestCancelled(); ++i) {
            auto& row = rows_[i];
            const bool last_row = !in_table_ && i + 1 == rows_.size();
            for (size_t c = 0; c < row.size(); c += row[c].span) {
                auto& cell = row[c];
                const unsigned active = table_rules_.Conditions(table_rows_seen_ + i, c, last_row,
                                                                c + cell.span == table_columns_);
                auto [it, inserted] = resolved.try_emplace(active);
                auto& format = it->second;
                if (inserted) {
                    format = table_style_;
                    for (const auto& [bit, rule] : table_rules_.regions)
                        if (active & bit) format.Apply(rule);
                }
                if (!cell.alignment) cell.alignment = format.alignment;
                if (cell.background == kDocNoColor)
                    cell.background = format.cell_background != kDocNoColor ? format.cell_background : format.background;
                for (size_t j = 1; j < cell.span; ++j) row[c + j].background = cell.background;
                const auto& run = format.run;
                // The generic header marker adds semibold and a gray wash
                // across the row. Respect an explicit weight or cleared fill.
                if (!i && ((run.mask & kDocBold) || cell.background == kAutoColor)) table_header_ = false;
                // Named paragraph/character styles and direct formatting have
                // already been applied. Fill in only the missing properties.
                for (auto& piece : cell.pieces) {
                    if (!i && (piece.explicit_flags & kDocBold)) table_header_ = false;
                    piece.flags |= run.flags & ~piece.explicit_flags;
                    if (piece.style.color == kDocNoColor) piece.style.color = run.text.color;
                    if (piece.style.highlight == kDocNoColor) piece.style.highlight = run.text.highlight;
                    if (!piece.style.half_points) piece.style.half_points = run.text.half_points;
                    if (piece.style.font.empty()) piece.style.font = run.text.font;
                    if (piece.east_asia.empty()) piece.east_asia = run.east_asia;
                }
            }
        }
    }

    struct RowMetadata { bool page = false, header = false; };

    void ParseTable() {
        // Split at a row boundary so each response contains complete tables.
        constexpr size_t kBatchRows = 250;
        constexpr size_t kBatchChars = 256u * 1024u;
        auto& rows = rows_;
        row_metadata_.clear();
        std::vector<Picture> table_pictures;
        size_t chars = 0;
        in_table_ = false;
        bool header_row = false;
        int nested = 0;
        std::vector<Cell>* row = nullptr;
        Cell* cell = nullptr;
        int span = 1;
        if (table_rows_seen_) {
            row = &rows.emplace_back();  // Opening tr consumed by the previous batch.
            row_metadata_.emplace_back();
        }
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == L"tbl") {
                    if (nested == 0) break;
                    --nested;
                } else if (nested == 0 && n == L"tc" && row && cell) {
                    // Never discard text from a malformed continuation. It
                    // remains an independent cell rather than a hidden slot.
                    if (cell->vertical_merge == 2 && !cell->pieces.empty()) cell->vertical_merge = 0;
                    const auto background = cell->background;
                    const auto extra = (std::min)(static_cast<size_t>(span - 1), kMaxColumns - row->size());
                    cell->span = 1 + extra;
                    for (size_t j = 0; j < extra; ++j) row->emplace_back().background = background;
                    cell = nullptr;
                } else if (nested == 0 && n == L"tr") {
                    row = nullptr;
                    cell = nullptr;
                }
                continue;
            }
            if (k != XmlPull::Open) continue;
            if (n == L"tbl") { if (!x_.self_closing()) ++nested; continue; }
            if (nested == 0 && n == L"tblStyle") {
                StyleSheet().ApplyTable(table_style_, table_rules_, x_.Attr(L"val"), theme_);
            } else if (!nested && n == L"tblLayout" && x_.Attr(L"type") == L"fixed") {
                preserve_grid_ = true;
            } else if (!nested && n == L"tblW" && x_.Attr(L"type") != L"auto" && ToInt(x_.Attr(L"w"), 0) > 0) {
                preserve_grid_ = true;
            } else if (!nested && n == L"gridCol" && !row && table_grid_.size() < kMaxColumns) {
                table_grid_.push_back(ToInt(x_.Attr(L"w"), 0));
            } else if (nested == 0 && n == L"shd") {
                const auto fill = x_.Attr(L"val") == L"nil" ? kAutoColor : theme_.Color(x_, true);
                if (cell) cell->background = fill;
                else if (!row) table_style_.cell_background = fill;
            } else if (!nested && (n == L"tblLook" || n == L"tblStyleRowBandSize" || n == L"tblStyleColBandSize")) {
                table_rules_.look.Read(x_);
            } else if (nested == 0 && n == L"tr") {
                // Looking ahead one row tag distinguishes a batch limit from
                // the actual end of the table without reading the next row.
                if (rows.size() >= kBatchRows || chars >= kBatchChars) {
                    in_table_ = true;
                    break;
                }
                if (!table_rows_seen_ && rows.empty() && !table_rules_.regions.empty()) {
                    if (!table_rules_.look.mask) table_rules_.look.bits = 0x04a0;
                    Style base = StyleSheet().defaults;
                    base.Apply(table_style_);
                    table_style_ = std::move(base);
                }
                rows.emplace_back();
                row_metadata_.emplace_back();
                row = &rows.back();
                cell = nullptr;
            } else if (nested == 0 && n == L"tblHeader" && row) {
                row_metadata_.back().header = On(x_);
                if (rows.size() == 1) header_row = row_metadata_.back().header;
            } else if (nested == 0 && n == L"tc" && row) {
                if (row->size() >= kMaxColumns) { x_.SkipElement(); continue; }
                row->push_back(Cell{});
                cell = &row->back();
                if (table_rules_.regions.empty()) cell->background = table_style_.cell_background;
                span = 1;
            } else if (nested == 0 && n == L"gridSpan") {
                span = (std::clamp)(ToInt(x_.Attr(L"val"), 1), 1, 64);
                if (span > 1) preserve_grid_ = true;
            } else if (nested == 0 && cell && n == L"vMerge") {
                const std::wstring v = x_.Attr(L"val");
                if (v == L"restart") cell->vertical_merge = 1;
                else if (v.empty() || v == L"continue") cell->vertical_merge = 2;
                preserve_grid_ = true;
            } else if (n == L"p") {
                Para p;
                p.in_cell = !owner_ && in_body_ && !nested && cell;
                ParseParagraph(p, &table_style_);
                for (auto& pic : p.pictures) table_pictures.push_back(std::move(pic));
                if (!cell) continue;
                if (p.in_cell && (p.cell_page || p.style.page_before.value_or(false)))
                    row_metadata_.back().page = true;
                Count(p.pieces);
                if (!p.pieces.empty()) {
                    if (cell->pieces.empty()) {
                        cell->alignment = p.style.alignment;
                        if (cell->background == kDocNoColor) cell->background = p.style.background;
                    } else {
                        cell->pieces.push_back({nested ? L" " : L"\n", 0, {}, {}, {}});
                    }
                    for (auto& piece : p.pieces) {
                        chars += piece.text.size() + piece.RunBudget();
                        std::replace(piece.text.begin(), piece.text.end(), L'\t', L' ');
                        cell->pieces.push_back(std::move(piece));
                    }
                }
                for (auto& callout : p.callouts) {
                    Count(callout.pieces);
                    if (!cell->pieces.empty()) cell->pieces.push_back({L"\n", 0, {}, {}, {}});
                    for (auto& piece : callout.pieces) {
                        chars += piece.text.size() + piece.RunBudget();
                        std::replace(piece.text.begin(), piece.text.end(), L'\t', L' ');
                        cell->pieces.push_back(std::move(piece));
                    }
                }
            } else if (n == L"Fallback" || n == L"del" || n == L"moveFrom" ||
                       n == L"tcPrChange" || n == L"tblPrChange" || n == L"tblGridChange" || n == L"trPrChange") {
                x_.SkipElement();
            }
        }
        QueuePictures(table_pictures, 0, 0);
        for (const auto& r : rows) table_columns_ = (std::max)(table_columns_, r.size());
        if (table_columns_) table_columns_ = (std::max)(table_columns_, table_grid_.size());
        const bool header_look = (table_rules_.look.bits & TableLook::FirstRow) != 0;
        table_header_ = !table_rows_seen_ && (header_look || header_row) && (rows.size() > 1 || in_table_);
        for (auto& meta : row_metadata_) {
            leading_headers_ = leading_headers_ && meta.header;
            meta.header = leading_headers_ && !owner_;
        }
        if (!table_rows_seen_) repeat_table_header_ = !row_metadata_.empty() && row_metadata_.front().header;
        if (!table_rows_seen_ && !row_metadata_.empty() && (pending_page_ || !emitted_body_))
            row_metadata_.front().page = false;
        if (!table_rules_.regions.empty()) FormatTableRows();
        table_rows_seen_ += rows.size();
        if (!table_columns_) rows.clear();
        next_row_ = 0;
    }

    void EmitRows(DocPayload& out) {
        // Keep every column in place, but leave later cells empty until the
        // current cell is complete so reading and copying stay in row order.
        constexpr size_t kRowReserve = 64 * kMaxColumns + 32;
        // Exporters seed auto-fit tables with equal placeholder grid widths.
        // Leave those columns to the reader's content-based measurement.
        // Batch boundaries do not terminate a Word table's leading repeat rows.
        const bool continuation = (next_row_ || table_rows_seen_ > rows_.size()) && next_row_ < rows_.size() &&
            (repeat_table_header_ || std::any_of(rows_[next_row_].begin(), rows_[next_row_].end(),
                                 [](const Cell& cell) { return cell.vertical_merge == 2; }));
        if (preserve_grid_ || std::any_of(table_grid_.begin(), table_grid_.end(),
                [this](int width) { return width != table_grid_.front(); }))
            out.TableBegin(table_columns_, 0, 0, table_grid_, continuation);
        else
            out.TableBegin(table_columns_, 0, 0, {}, continuation);
        while (next_row_ < rows_.size() && out.str().size() < kDocxPayloadChars / 2) {
            if (out.full() || IsCurrentRequestCancelled()) return;
            const auto meta = std::exchange(row_metadata_[next_row_], RowMetadata{});
            out.TableRow(meta.page, meta.header);
            auto& row = rows_[next_row_];
            bool complete = true;
            for (size_t c = 0; c < table_columns_; ++c) {
                auto* current = c < row.size() ? &row[c] : nullptr;
                out.Begin(L't', L"", 0, 0, table_header_ && !next_row_ ? L"h" : L"", current ? current->alignment : 0,
                          current ? current->background : table_style_.cell_background, current ? current->span : 1,
                          current ? current->vertical_merge : 0);
                if (complete && current) {
                    const size_t used = out.str().size() + kRowReserve;
                    if (used < kDocxPayloadChars)
                        EmitFragment(out, current->pieces, current->cursor, kDocxPayloadChars - used);
                    if (current->cursor.piece < current->pieces.size()) complete = false;
                }
                out.End(true);
            }
            if (!complete) break;
            ++next_row_;
        }
        out.TableEnd();
        if (next_row_ == rows_.size()) rows_.clear();
    }

    std::wstring path_;
    WordPackageParts parts_;
    std::wstring base_dir_w_;
    WordTheme theme_{path_, parts_};
    Converter* owner_ = nullptr;
    std::wstring_view root_ = L"document";
    MarginState headers_, footers_;
    docx_layout::Page page_layout_;
    bool layout_specified_ = false;
    struct PageAnchors { uint32_t before = 0, after = 0; };
    PageAnchors page_anchors_[3]{};
    std::deque<std::pair<uint32_t, std::wstring>> page_margins_;
    std::optional<bool> even_and_odd_;
    bool title_page_ = false, resolve_margins_ = false;
    uint32_t section_start_ = 1, page_breaks_ = 0, last_anchor_ = 1;
    std::wstring first_header_, section_header_, section_footer_;
    uint32_t section_ = 1;
    bool end_section_ = false, need_anchor_ = false;
    bool in_body_ = false, part_closed_ = false;
    bool pending_page_ = false, pending_column_ = false, emitted_body_ = false;
    size_t margin_images_left_ = 8, margin_bytes_left_ = 24u * 1024u * 1024u;
    DocumentXml x_;
    std::deque<Leaf> leaves_;
    FragmentCursor leaf_cursor_;
    bool saw_document_ = false, in_table_ = false;
    size_t table_columns_ = 0, table_rows_seen_ = 0;
    std::vector<int> table_grid_;
    bool preserve_grid_ = false;
    Style table_style_;
    TableStyle table_rules_;
    std::vector<std::vector<Cell>> rows_;
    std::vector<RowMetadata> row_metadata_;
    bool leading_headers_ = true, repeat_table_header_ = false;
    size_t next_row_ = 0;
    bool table_header_ = false;
    bool note_rule_ = false;
    size_t next_note_ = 0;
    std::optional<std::map<std::wstring, Relationship>> rels_;
    std::optional<Styles> styles_;
    std::optional<Notes> notes_[3];
    std::vector<const Note*> note_order_;
    std::optional<Numbering> numbering_;
    std::map<int, std::vector<int>> counters_;
    PreviewImageCache images_;
    std::wstring link_;
    unsigned text_box_depth_ = 0;
    bool in_text_ = false;
    size_t words_ = 0;
    size_t math_count_ = 0, math_chars_ = 0;
};

size_t CountRunWords(std::wstring_view text, bool& in_word) {
    size_t count = 0;
    for (wchar_t c : text) {
        const bool cjk = (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x4DBF) ||
                         (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) ||
                         (c >= 0xF900 && c <= 0xFAFF);
        if (cjk) { ++count; in_word = false; continue; }
        const bool word = std::iswalnum(c) || c == L'\'' || (c >= 0xC0 && c < 0x2000 && std::iswalpha(c));
        if (word && !in_word) ++count;
        in_word = word;
    }
    return count;
}

}  // namespace

size_t CountWords(std::wstring_view text) {
    bool in_word = false;
    return CountRunWords(text, in_word);
}

bool IsDocxExtension(std::wstring_view extension) {
    std::wstring e(extension);
    for (auto& c : e) c = static_cast<wchar_t>(std::towlower(c));
    return e == L".docx" || e == L".docm" || e == L".dotx" || e == L".dotm";
}

bool IsOdtExtension(std::wstring_view extension) {
    std::wstring e(extension);
    for (auto& c : e) c = static_cast<wchar_t>(std::towlower(c));
    return e == L".odt";
}

bool MakeOdtDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                     bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    const std::wstring xml = ReadXmlPart(path, L"content.xml");
    if (xml.empty() || xml.find(L"document-content") == std::wstring::npos) return false;
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(std::filesystem::path(path), ec);
    bytes_read = ec ? 0u : static_cast<uint32_t>((std::min)(static_cast<std::uintmax_t>(fsize), std::uintmax_t{0xFFFFFFFFu}));

    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    PreviewImageCache images;
    XmlPull x(xml, false);
    size_t words = 0;
    bool in_body = false, in_text_block = false;
    int list_depth = 0;
    int heading_level = 0;
    std::wstring current;
    bool in_table = false, in_row = false, in_cell = false;
    std::vector<std::vector<std::wstring>> table_rows;
    std::vector<Picture> pictures;

    auto flush_text_block = [&] {
        if (!in_text_block) return;
        in_text_block = false;
        if (in_cell && !table_rows.empty() && !table_rows.back().empty()) {
            if (!current.empty()) {
                if (!table_rows.back().back().empty()) table_rows.back().back() += L'\n';
                table_rows.back().back() += current;
                words += CountWords(current);
            }
        } else {
            if (!current.empty()) {
                words += CountWords(current);
                if (heading_level > 0) {
                    out.Begin(L'h', std::to_wstring(heading_level));
                } else if (list_depth > 0) {
                    out.Begin(L'p', {}, 0, (std::min)(list_depth, 6), L"u");
                } else {
                    out.Begin(L'p');
                }
                out.Text(current);
                out.End();
            }
            for (const auto& pic : pictures) out.Image(pic.path, pic.alt, 0, 0);
            pictures.clear();
        }
        current.clear();
        heading_level = 0;
    };

    for (XmlPull::Kind k; !out.full() && (k = x.Next()) != XmlPull::Eof;) {
        const std::wstring& n = x.name();
        if (k == XmlPull::Open) {
            if (n == L"text" && !in_body) {
                in_body = true;
            } else if (!in_body) {
                continue;
            } else if (n == L"list") {
                if (!x.self_closing()) ++list_depth;
            } else if (n == L"h" || n == L"p") {
                if (!x.self_closing()) {
                    in_text_block = true;
                    current.clear();
                    heading_level = n == L"h" ? (std::clamp)(ToInt(x.Attr(L"outline-level"), 1), 1, 6) : 0;
                }
            } else if (in_text_block && n == L"s") {
                const int c = (std::clamp)(ToInt(x.Attr(L"c"), 1), 1, 32);
                current.append(static_cast<size_t>(c), L' ');
            } else if (in_text_block && n == L"tab") {
                current += L'\t';
            } else if (in_text_block && n == L"line-break") {
                current += L'\n';
            } else if (n == L"image") {
                const std::wstring href = x.Attr(L"href");
                if (!href.empty() && href.find(L"://") == std::wstring::npos) {
                    std::vector<unsigned char> bytes;
                    if (ReadZipEntry(path, ToUtf8(ResolvePartName(L"", href)), 24u * 1024u * 1024u, bytes, nullptr)) {
                        const size_t dot = href.find_last_of(L'.');
                        const std::wstring ext = dot == std::wstring::npos ? L".png" : href.substr(dot);
                        const std::wstring file = images.Store(bytes, ext);
                        if (!file.empty()) pictures.push_back({file, {}, {}});
                    }
                }
            } else if (n == L"table" && !in_table) {
                in_table = !x.self_closing();
                table_rows.clear();
            } else if (in_table && n == L"table-row") {
                in_row = !x.self_closing();
                if (in_row) table_rows.emplace_back();
            } else if (in_row && n == L"table-cell") {
                in_cell = !x.self_closing();
                if (table_rows.back().size() < kMaxColumns) table_rows.back().emplace_back();
            }
        } else if (k == XmlPull::Close) {
            if (!in_body) continue;
            if (n == L"text") {
                in_body = false;
            } else if (n == L"list" && list_depth > 0) {
                --list_depth;
            } else if (n == L"h" || n == L"p") {
                flush_text_block();
            } else if (n == L"table-cell") {
                in_cell = false;
            } else if (n == L"table-row") {
                in_row = false;
            } else if (n == L"table" && in_table) {
                in_table = false;
                size_t cols = 0;
                for (const auto& r : table_rows) cols = (std::max)(cols, r.size());
                cols = (std::min)(cols, kMaxColumns);
                if (cols && !out.full()) {
                    out.TableBegin(cols);
                    for (size_t r = 0; r < table_rows.size() && !out.full(); ++r) {
                        out.TableRow();
                        for (size_t c = 0; c < cols; ++c) {
                            out.Begin(L't', L"", 0, 0, r == 0 && table_rows.size() > 1 ? L"h" : L"");
                            if (c < table_rows[r].size()) out.Text(table_rows[r][c]);
                            out.End(true);
                        }
                    }
                    out.TableEnd();
                }
                for (const auto& pic : pictures) out.Image(pic.path, pic.alt, 0, 0);
                pictures.clear();
                table_rows.clear();
            }
        } else if (k == XmlPull::Text && in_text_block) {
            current += x.text();
        }
    }
    truncated = out.full();
    if (out.blocks() == 0 && !truncated) return false;
    out.str() += L"M\todt\t" + std::to_wstring(words) + L'\n';
    payload.swap(out.str());
    return true;
}

namespace {

constexpr size_t kDocxStreamFirstBlocks = 250;
constexpr size_t kDocxStreamBatchBlocks = 300;

struct DocxStreamSession {
    DocxStreamSession(const std::wstring& source, PreviewFileStamp identity)
        : path(source), stamp(identity), converter(source) {}

    bool ReadPage(std::wstring& body, bool& more) {
        body.clear();
        bool has_prefix = !header_carry.empty();
        if (header_carry.empty()) {
            body.swap(carry);
        } else {
            // Never split a header envelope or insert it inside a table. A
            // full first response may leave only the header to send next.
            body.swap(header_carry);
            if (body.size() + carry.size() > kDocxPayloadChars) {
                more = true;
                ++next_chunk;
                return true;
            }
            body += carry;
            carry.clear();
        }
        size_t blocks = std::exchange(carry_blocks, 0);
        size_t first_end = 0;
        for (;;) {
            // Look ahead to a displayable block, including at exact page
            // boundaries. Trailing empty paragraphs must not advertise a page.
            if (pending.empty() && !converter.Next(pending, &pending_header)) return false;
            if (pending_header) {
                const auto anchor = SectionAnchor(pending_header);
                const size_t at = body.find(anchor);
                if (at != std::wstring::npos) {
                    // Both ends of this section are in the current response.
                    if (body.size() + pending.size() > kDocxPayloadChars) break;
                    const size_t insert = at + anchor.size();
                    body.insert(insert, pending);
                    if (insert <= first_end) first_end += pending.size();
                } else {
                    // Only one insertion may precede ordinary records after H.
                    // Keep the whole event pending if this packet cannot fit it.
                    if (!next_chunk || has_prefix) break;
                    const auto begin = L"A\theader\tbegin\t" + std::to_wstring(pending_header) + L'\n';
                    constexpr std::wstring_view end = L"A\theader\tend\n";
                    if (body.size() + begin.size() + pending.size() + end.size() > kDocxPayloadChars) break;
                    body.insert(0, end);
                    body.insert(0, pending);
                    body.insert(0, begin);
                    has_prefix = true;
                }
                pending_header = 0;
                pending.clear();
                continue;
            }
            if (pending.empty() || blocks >= kDocxStreamBatchBlocks ||
                body.size() + pending.size() > kDocxPayloadChars) break;
            body += pending;
            pending.clear();
            if (++blocks == kDocxStreamFirstBlocks) first_end = body.size();
        }
        more = !pending.empty();
        // Keep <=300-block documents in one response, with their exact word
        // count. For larger ones retain only the 50-block lookahead and the
        // next uncommitted block, never a vector of all future pages.
        if (next_chunk == 0 && more && blocks > kDocxStreamFirstBlocks) {
            carry.assign(body, first_end);
            carry_blocks = blocks - kDocxStreamFirstBlocks;
            body.resize(first_end);
        }
        // The first active header may be identified only by a section at
        // EOF. Tell the reader to prepend it, without scanning the body early.
        auto header = converter.TakeHeader();
        if (!header.empty()) {
            if (!next_chunk && body.size() + header.size() <= kDocxPayloadChars) {
                body.insert(0, header);
            } else {
                header_carry = L"A\theader\tbegin\n" + header + L"A\theader\tend\n";
                if (next_chunk && !has_prefix && body.size() + header_carry.size() <= kDocxPayloadChars) {
                    body.insert(0, header_carry);
                    header_carry.clear();
                } else {
                    more = true;
                }
            }
        }
        if (body.empty()) return false;
        ++next_chunk;
        return true;
    }

    std::wstring path;
    PreviewFileStamp stamp;
    Converter converter;
    uint32_t next_chunk = 0;
    uint32_t pending_header = 0;
    std::wstring pending, carry, header_carry;
    size_t carry_blocks = 0;
};
thread_local std::unique_ptr<DocxStreamSession> g_docx_stream;
thread_local OfficePageCache g_docx_first_pages;
thread_local OfficePageCache g_docx_chunks{128, 32u << 20};
// A replay needs a revision check even if no XML cursor has been opened.
struct DocxReplay {
    std::wstring path;
    PreviewFileStamp stamp{};
};
thread_local DocxReplay g_docx_replay;

bool ReadDocxPage(const std::wstring& path, uint32_t chunk_index, std::wstring& payload,
                  uint32_t& bytes_read, bool& truncated) {
    // A cancelled, failed or exhausted cursor must never answer a later request.
    auto session = std::move(g_docx_stream);
    auto replay = std::exchange(g_docx_replay, DocxReplay{});
    if (IsCurrentRequestCancelled()) return false;
    const auto stamp = ReadPreviewFileStamp(path);
    if (!stamp.valid) return false;
    if (chunk_index && ((session && session->path == path && session->stamp != stamp) ||
                        (replay.path == path && replay.stamp != stamp))) return false;
    if (session && (session->path != path || session->stamp != stamp)) session.reset();
    auto& cache = chunk_index ? g_docx_chunks : g_docx_first_pages;
    if (cache.Get(path, stamp, chunk_index, payload, bytes_read, truncated)) {
        if (truncated) {
            if (session) g_docx_stream = std::move(session);
            else g_docx_replay = {path, stamp};
        }
        return true;
    }
    if (!session || chunk_index < session->next_chunk) {
        session.reset();
        session = std::make_unique<DocxStreamSession>(path, stamp);
        if (!session->converter.Open()) return false;
    }
    std::wstring body;
    bool more = false;
    while (session->next_chunk <= chunk_index) {
        if (!session->ReadPage(body, more)) return false;
        if (!more && session->next_chunk <= chunk_index) return false;
    }
    if (IsCurrentRequestCancelled() || ReadPreviewFileStamp(path) != stamp) return false;
    payload = chunk_index ? L"PULSEMDCHUNK\t1\nH\t" + std::to_wstring(chunk_index) +
                            (more ? L"\t1\n" : L"\t0\n") : L"PULSEMD\t1\n";
    payload += body;
    if (!chunk_index || !more)
        payload += L"M\tdocx\t" + std::to_wstring(more ? 0 : session->converter.words()) + L'\n';
    bytes_read = static_cast<uint32_t>((std::min)(stamp.size, uint64_t{0xffffffffu}));
    truncated = more;
    cache.Put(path, stamp, chunk_index, payload, bytes_read, more);
    if (more) {
        session->converter.Pause();
        g_docx_stream = std::move(session);
    }
    return true;
}

}  // namespace

bool MakeDocxDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                      bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (IsCurrentRequestCancelled()) {
        g_docx_stream.reset();
        g_docx_replay = {};
        return false;
    }
    const WordFileFormat fmt = SniffWordFile(path);
    if (fmt == WordFileFormat::Binary || fmt == WordFileFormat::Rtf ||
        fmt == WordFileFormat::WordXml || fmt == WordFileFormat::Html) {
        g_docx_stream.reset();
        g_docx_replay = {};
    }
    if (fmt == WordFileFormat::Binary) {
        if (IsEncryptedOfficeCompoundFile(path)) return false;
        return MakeLegacyWordDocument(path, payload, bytes_read, truncated);
    }
    if (fmt == WordFileFormat::Rtf || fmt == WordFileFormat::WordXml || fmt == WordFileFormat::Html) {
        return MakeLegacyWordDocument(path, payload, bytes_read, truncated);
    }
    return ReadDocxPage(path, 0, payload, bytes_read, truncated);
}

bool MakeDocxDocumentChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                           bool& truncated, uint32_t chunk_index) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (!chunk_index || chunk_index >= 0xffffu) return false;
    return ReadDocxPage(path, chunk_index, payload, bytes_read, truncated);
}

}  // namespace pulse::preview
