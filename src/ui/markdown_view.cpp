// markdown_view.cpp — see markdown_view.h.
#include "markdown_view.h"
#include "office_shapes.h"
#include "word_pagination.h"
#include "math_formula.h"
#include "syntax_highlight.h"
#include "thumbnail_cache.h"
#include "typography.h"
#include "../common/localization.h"
#include "../ipc/preview_protocol.h"
#include "../common/presentation_canvas.h"
#include <algorithm>
#include <cmath>
#include <climits>
#include <cwctype>
#include <initializer_list>
#include <wrl/implements.h>

namespace pulse::ui {
namespace {

// Words as a reader counts them: each CJK character is one, a run of letters
// or digits is another.
uint32_t CountWords(const std::wstring& text) {
    uint32_t words = 0;
    bool in_word = false;
    for (const wchar_t c : text) {
        const bool cjk = (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x4DBF) ||
                         (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) ||
                         (c >= 0xF900 && c <= 0xFAFF);
        if (cjk) {
            ++words;
            in_word = false;
        } else if (iswalnum(c) || c == L'\'' || c == L'_') {
            if (!in_word) ++words;
            in_word = true;
        } else {
            in_word = false;
        }
    }
    return words;
}

template <class T> using WrlPtr = Microsoft::WRL::ComPtr<T>;

enum : uint32_t {
    kBold = 1, kItalic = 2, kCode = 4, kStrike = 8, kLink = 16, kImage = 32,
    kUnderline = 64, kMath = 128, kDisplayMath = 256, kSuperscript = 512, kSubscript = 1024
};

// DirectWrite has no per-range baseline offset. An inline layout also works
// for fonts and scripts which have no dedicated OpenType super/sub glyphs.
class ScriptInline final : public Microsoft::WRL::RuntimeClass<
        Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDWriteInlineObject> {
public:
    ScriptInline(WrlPtr<IDWriteTextLayout> layout, DWRITE_INLINE_OBJECT_METRICS metrics)
        : layout_(std::move(layout)), metrics_(metrics) {}
    HRESULT STDMETHODCALLTYPE Draw(void* context, IDWriteTextRenderer* renderer, FLOAT x, FLOAT y, BOOL, BOOL rtl,
                                   IUnknown*) override {
        return layout_->Draw(context, renderer, rtl ? x - metrics_.width : x, y);
    }
    HRESULT STDMETHODCALLTYPE GetMetrics(DWRITE_INLINE_OBJECT_METRICS* metrics) override {
        if (!metrics) return E_POINTER;
        *metrics = metrics_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOverhangMetrics(DWRITE_OVERHANG_METRICS* metrics) override {
        return layout_->GetOverhangMetrics(metrics);
    }
    HRESULT STDMETHODCALLTYPE GetBreakConditions(DWRITE_BREAK_CONDITION* before,
                                                 DWRITE_BREAK_CONDITION* after) override {
        if (!before || !after) return E_POINTER;
        *before = *after = DWRITE_BREAK_CONDITION_NEUTRAL;
        return S_OK;
    }
private:
    WrlPtr<IDWriteTextLayout> layout_;
    DWRITE_INLINE_OBJECT_METRICS metrics_{};
};

std::wstring Unescape(std::wstring_view field) {
    std::wstring out;
    out.reserve(field.size());
    for (size_t i = 0; i < field.size(); ++i) {
        if (field[i] == L'\\' && i + 1 < field.size()) {
            const wchar_t n = field[++i];
            out += n == L't' ? L'\t' : n == L'n' ? L'\n' : n;
        } else {
            out += field[i];
        }
    }
    return out;
}

std::wstring PercentDecode(std::wstring_view text) {
    std::wstring out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'%' && i + 2 < text.size() && std::iswxdigit(text[i + 1]) && std::iswxdigit(text[i + 2])) {
            out += static_cast<wchar_t>(std::wcstoul(std::wstring(text.substr(i + 1, 2)).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

uint32_t DocumentRgb(std::wstring_view s) {
    if (s.size() != 6) return UINT32_MAX;
    uint32_t rgb = 0;
    for (wchar_t c : s) {
        rgb <<= 4;
        if (c >= L'0' && c <= L'9') rgb += c - L'0';
        else if (c >= L'A' && c <= L'F') rgb += c - L'A' + 10;
        else if (c >= L'a' && c <= L'f') rgb += c - L'a' + 10;
        else return UINT32_MAX;
    }
    return rgb;
}

// An explicit paper/highlight color remains the same in both themes. Adapt
// dark ink only when the theme has replaced the original white paper.
uint32_t DocumentInk(uint32_t ink, uint32_t background, bool dark) {
    const auto brightness = [](uint32_t rgb) {
        return ((rgb >> 16) * 299u + ((rgb >> 8) & 255u) * 587u + (rgb & 255u) * 114u) / 1000u;
    };
    if (background != UINT32_MAX)
        return ink != UINT32_MAX ? ink : brightness(background) < 132 ? 0xffffffu : 0x161616u;
    if (!dark || ink == UINT32_MAX || brightness(ink) >= 145) return ink;
    const auto lighten = [](uint32_t c) { return c + (255u - c) * 3u / 5u; };
    return (lighten(ink >> 16) << 16) | (lighten((ink >> 8) & 255u) << 8) | lighten(ink & 255u);
}

uint32_t ToU32(std::wstring_view v) {
    uint32_t n = 0;
    for (wchar_t c : v) { if (c < L'0' || c > L'9') break; n = n * 10 + static_cast<uint32_t>(c - L'0'); }
    return n;
}

std::vector<std::wstring_view> Split(std::wstring_view line, wchar_t separator) {
    std::vector<std::wstring_view> fields;
    size_t start = 0;
    while (true) {
        const size_t at = line.find(separator, start);
        if (at == std::wstring_view::npos) { fields.push_back(line.substr(start)); break; }
        fields.push_back(line.substr(start, at - start));
        start = at + 1;
    }
    return fields;
}

// Fenced code info string -> an extension HighlightSyntax knows.
std::wstring FenceExtension(std::wstring lang) {
    for (auto& c : lang) c = static_cast<wchar_t>(std::towlower(c));
    static const struct { const wchar_t* name; const wchar_t* ext; } kAlias[] = {
        {L"c++", L".cpp"}, {L"cpp", L".cpp"}, {L"cxx", L".cpp"}, {L"c", L".c"}, {L"h", L".h"},
        {L"c#", L".cs"}, {L"cs", L".cs"}, {L"csharp", L".cs"}, {L"java", L".java"},
        {L"js", L".js"}, {L"javascript", L".js"}, {L"jsx", L".jsx"}, {L"ts", L".ts"},
        {L"typescript", L".ts"}, {L"tsx", L".tsx"}, {L"py", L".py"}, {L"python", L".py"},
        {L"sh", L".sh"}, {L"bash", L".sh"}, {L"shell", L".sh"}, {L"zsh", L".sh"}, {L"console", L".sh"},
        {L"ps", L".ps1"}, {L"ps1", L".ps1"}, {L"powershell", L".ps1"}, {L"pwsh", L".ps1"},
        {L"bat", L".bat"}, {L"cmd", L".bat"}, {L"batch", L".bat"}, {L"json", L".json"},
        {L"jsonc", L".jsonc"}, {L"xml", L".xml"}, {L"html", L".html"}, {L"svg", L".svg"},
        {L"yaml", L".yaml"}, {L"yml", L".yaml"}, {L"toml", L".toml"}, {L"ini", L".ini"},
        {L"css", L".css"}, {L"scss", L".scss"}, {L"sql", L".sql"}, {L"rust", L".rs"}, {L"rs", L".rs"},
        {L"go", L".go"}, {L"golang", L".go"}, {L"php", L".php"}, {L"cmake", L".cmake"},
        {L"qml", L".qml"}, {L"md", L".md"}, {L"markdown", L".md"}, {L"log", L".log"},
    };
    for (const auto& a : kAlias) if (lang == a.name) return a.ext;
    return lang.empty() ? std::wstring() : L"." + lang;
}

D2D1_RECT_F R(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }

float HeadingSize(int level) {
    static constexpr float kSizes[] = {26.0f, 21.0f, 17.5f, 15.5f, 14.5f, 14.0f};
    return kSizes[std::clamp(level, 1, 6) - 1];
}

// Keep the three outermost heading levels. A later stream packet can
// introduce a higher level, in which case the old entries need re-filtering.
void UpdateOutline(const auto& blocks, auto& toc, size_t start) {
    int top = 6;
    if (toc.empty()) start = 0;
    if (start) {
        const auto& first = toc.front();
        top = static_cast<int>(ToU32(blocks[first.block].arg)) - first.level;
    }
    const int old_top = top;
    for (size_t i = start; i < blocks.size(); ++i)
        if (blocks[i].kind == L'h')
            top = (std::min)(top, static_cast<int>(ToU32(blocks[i].arg)));
    if (top < old_top) start = 0;
    if (!start) toc.clear();
    for (size_t i = start; i < blocks.size(); ++i) {
        const auto& b = blocks[i];
        if (b.kind != L'h' || b.text.empty()) continue;
        const int level = static_cast<int>(ToU32(b.arg));
        if (level > top + 2) continue;
        auto& entry = toc.emplace_back();
        entry.level = (std::max)(0, level - top);
        entry.block = static_cast<int>(i);
        entry.title = b.text;
    }
    if (toc.size() < 3) toc.clear();
}

} // namespace

// Notebook markers: l<label> code cell, n<label> cell output (no box).
static bool NotebookMarker(const std::wstring& marker) {
    return !marker.empty() && (marker[0] == L'l' || marker[0] == L'n');
}
static bool NotebookOutput(const std::wstring& marker) { return !marker.empty() && marker[0] == L'n'; }

// ---------------------------------------------------------------- model

MarkdownView::~MarkdownView() {
    if (image_session_) image_session_->active = false;
}

void MarkdownView::Clear() {
    EndScrollbarDrag();
    payload_identity_.reset();
    ++text_revision_;
    image_metadata_.Reset();
    if (image_session_) image_session_->active = false;
    image_session_.reset();
    parsed_ = false;
    decltype(payload_){}.swap(payload_);
    shared_payload_.reset();
    path_.clear();
    decltype(source_){}.swap(source_);
    decltype(plain_){}.swap(plain_);
    decltype(blocks_){}.swap(blocks_);
    decltype(tables_){}.swap(tables_);
    gutter_ = 0;
    notebook_ = false;
    kernel_.clear();
    cells_ = 0;
    format_.clear();
    document_inks_.clear();
    doc_title_.clear();
    doc_author_.clear();
    words_ = 0;
    headings_ = 0;
    decltype(all_blocks_){}.swap(all_blocks_);
    decltype(all_tables_){}.swap(all_tables_);
    decltype(sections_){}.swap(sections_);
    decltype(toc_){}.swap(toc_);
    section_ = 0;
    pending_block_ = -1;
    pending_end_ = pending_reveal_ = false;
    overscroll_ = 0.0f;
    footer_y_ = -1.0f;
    footer_rect_ = {};
    toc_rect_ = {};
    toc_scroll_ = 0.0f;
    toc_follow_ = true;
    scroll_ = 0.0f;
    scroll_x_ = 0.0f;
    scrollbar_hover_ = 0;
    relayout_ = true;
    doc_height_ = 0.0f;
    stream_truncated_ = false;
    stream_exhausted_ = false;
    stream_chunks_applied_ = false;
    received_header_ = false;
    section_starts_.clear();
    page_bands_.clear();
    column_rules_.clear();
    word_bounds_.clear();
    pending_body_anchor_ = 0;
    next_stream_chunk_ = 1;
}

bool MarkdownView::SetPayload(const std::shared_ptr<const std::wstring>& payload, const std::wstring& file_path) {
    if (payload && payload_identity_.lock() == payload && parsed_ && file_path == path_) {
        return true;
    }
    if (!payload) return false;
    const bool accepted = SetPayloadImpl(*payload, file_path, payload);
    if (accepted) {
        StorePayload(*payload, payload);
        payload_identity_ = payload;
    }
    return accepted;
}

bool MarkdownView::SetPayload(const std::wstring& payload, const std::wstring& file_path) {
    return SetPayloadImpl(payload, file_path, {});
}

bool MarkdownView::SetPayloadImpl(const std::wstring& payload, const std::wstring& file_path,
                           std::shared_ptr<const std::wstring> owner) {
    payload_identity_.reset();
    if (parsed_ && payload == Payload() && file_path == path_) return true;
    Clear();
    if (payload.rfind(L"PULSEMD\t1\n", 0) != 0) return false;
    image_session_ = std::make_shared<DocumentImageSession>();
    StorePayload(payload, std::move(owner));
    path_ = file_path;
    const size_t slash = file_path.find_last_of(L"\\/");
    base_dir_ = slash == std::wstring::npos ? std::wstring() : file_path.substr(0, slash);

    const std::wstring_view all(Payload());
    // Word stores its count after the body. Identify both formats before
    // reading image extents and table properties.
    const size_t last_record = all.rfind(L'\n', all.find_last_not_of(L"\r\n"));
    if (last_record != std::wstring_view::npos && all.substr(last_record).starts_with(L"\nM\tdocx\t"))
        format_ = L"docx";
    else if (last_record != std::wstring_view::npos && all.substr(last_record).starts_with(L"\nM\tdoc\t"))
        format_ = L"doc";
    size_t pos = all.find(L'\n') + 1;
    int table = -1, row = -1, col = 0;
    MathBudget math;
    word::Reader properties;
    while (pos < all.size()) {
        size_t end = all.find(L'\n', pos);
        if (end == std::wstring_view::npos) end = all.size();
        const std::wstring_view line = all.substr(pos, end - pos);
        pos = end + 1;
        if (line.empty()) continue;
        const auto f = Split(line, L'\t');
        if (f[0] == L"L" && table < 0 && (format_ == L"docx" ||
            (format_ == L"doc" && f.size() >= 4 && f[1] == L"float"))) {
            properties.Read(f);
        } else if (f[0] == L"A" && f.size() == 3 && f[1] == L"section" && table < 0) {
            const auto id = ToU32(f[2]);
            if (id >= 2 && (section_starts_.empty() || id > section_starts_.back().first))
                section_starts_.emplace_back(id, blocks_.size());
        } else if (f[0] == L"S" && f.size() >= 2) {
            source_ = Unescape(f[1]);
        } else if (f[0] == L"G" && f.size() >= 2) {
            gutter_ = static_cast<int>((std::min)(ToU32(f[1]), 8u));
        } else if (f[0] == L"P" && f.size() >= 2) {
            Section section;
            section.name = Unescape(f[1]);
            section.begin = blocks_.size();
            sections_.push_back(std::move(section));
        } else if (f[0] == L"D" && f.size() >= 2) {
            const size_t idx = static_cast<size_t>(ToU32(f[1]));
            if (idx < sections_.size() && idx + 1 == sections_.size() &&
                sections_[idx].begin == blocks_.size()) {
                // Reserve the canvas slot once. Flipping a long deck must not
                // move every later block and renumber thousands of sections.
                sections_[idx].deferred_canvas = true;
                blocks_.emplace_back().kind = 0;
            }
        } else if (f[0] == L"C" && f.size() >= 5) {
            TocEntry entry;
            entry.level = static_cast<int>((std::min)(ToU32(f[1]), 6u));
            entry.section = static_cast<int>(ToU32(f[2]));
            entry.block = static_cast<int>(ToU32(f[3]));
            entry.title = Unescape(f[4]);
            toc_.push_back(std::move(entry));
        } else if (f[0] == L"M" && f.size() >= 2) {
            format_.assign(f[1]);
            const bool word_counted = format_ == L"docx" || format_ == L"doc" || format_ == L"rtf" ||
                                      format_ == L"odt" || format_ == L"eml";
            if (word_counted && f.size() >= 3) words_ = ToU32(f[2]);
            if (f.size() >= 3 && !word_counted) doc_title_ = Unescape(f[2]);
            if (f.size() >= 4) doc_author_ = Unescape(f[3]);
        } else if (f[0] == L"I" && f.size() >= 3) {
            notebook_ = true;
            kernel_ = Unescape(f[1]);
            cells_ = ToU32(f[2]);
        } else if (f[0] == L"T" && f.size() >= 4) {
            BeginTable(f, table, row);
        } else if (f[0] == L"R") {
            if (table >= 0) tables_[table].BeginRow(f, format_ == L"docx", row, col);
        } else if (f[0] == L"E") {
            table = -1;
        } else if (f[0] == L"B" && f.size() >= 8) {
            Block b = DecodeBlock(f, math);
            if (b.kind == L't' && !AddTableCell(b, table, row, col)) continue;
            b.word = properties.Take();
            b.image = b.kind == L'p' && b.runs.size() == 1 && (b.runs[0].flags & kImage) &&
                      b.runs[0].start == 0 && b.runs[0].length == b.text.size();

            blocks_.push_back(std::move(b));
        }
    }
    bool have_block = false;
    for (Block& b : blocks_) {
        if (!b.kind) {
            b.plain_start = static_cast<uint32_t>(plain_.size() + (have_block ? 1 : 0));
            continue;
        }
        if (have_block) plain_ += b.table >= 0 && b.col > 0 ? L'\t' : L'\n';
        have_block = true;
        b.plain_start = static_cast<uint32_t>(plain_.size());
        plain_ += b.text;
    }
    parsed_ = true;
    for (const Block& b : blocks_)
        if (b.kind == L'h') ++headings_;
    if (format_.empty()) words_ = CountWords(plain_);
    if (!sections_.empty()) {
        if (sections_[0].begin > 0) sections_.insert(sections_.begin(), Section{});
        for (size_t i = 0; i < sections_.size(); ++i)
            sections_[i].end = i + 1 < sections_.size() ? sections_[i + 1].begin : blocks_.size();
        toc_.erase(std::remove_if(toc_.begin(), toc_.end(),
                                  [&](const TocEntry& e) { return e.section >= SectionCount(); }),
                   toc_.end());
        all_blocks_ = std::move(blocks_);
        all_tables_ = std::move(tables_);
        blocks_.clear();
        tables_.clear();
        ShowSection(0);
    } else {
        UpdateOutline(blocks_, toc_, 0);
    }
    return true;
}

bool MarkdownView::ShowSection(int index, int block, bool at_end) {
    if (sections_.empty() || index < 0 || index >= SectionCount()) return false;
    EndScrollbarDrag();
    // Keep the picture sizes learnt while the old section was on screen.
    if (section_ >= 0 && section_ < SectionCount()) {
        const Section& old = sections_[section_];
        if (blocks_.size() == old.end - old.begin)
            for (size_t i = 0; i < blocks_.size(); ++i)
                if (blocks_[i].image) all_blocks_[old.begin + i].image_aspect = blocks_[i].image_aspect;
    }
    const Section& section = sections_[index];
    const size_t begin = section.begin + (section.deferred_canvas && !all_blocks_[section.begin].kind ? 1 : 0);
    blocks_.assign(all_blocks_.begin() + static_cast<std::ptrdiff_t>(begin),
                   all_blocks_.begin() + static_cast<std::ptrdiff_t>(section.end));
    tables_.clear();
    std::vector<int> remap(all_tables_.size(), -1);
    for (Block& b : blocks_) {
        b.layout.Reset();
        if (b.table < 0 || b.table >= static_cast<int>(remap.size())) continue;
        int& mapped = remap[b.table];
        if (mapped < 0) {
            Table copy = all_tables_[b.table];
            for (int& cell : copy.cells) cell -= static_cast<int>(begin);
            tables_.push_back(std::move(copy));
            mapped = static_cast<int>(tables_.size()) - 1;
        }
        b.table = mapped;
    }
    section_ = index;
    scroll_ = 0.0f;
    scroll_x_ = 0.0f;
    overscroll_ = 0.0f;
    doc_height_ = 0.0f;
    relayout_ = true;
    pending_end_ = at_end;
    pending_block_ = at_end ? -1 : (std::max)(0, block);
    pending_reveal_ = false;
    toc_follow_ = true;
    return true;
}

void MarkdownView::BeginTable(const std::vector<std::wstring_view>& f, int& table, int& row) {
    Table t;
    t.columns = static_cast<int>((std::min)(ToU32(f[1]), 64u));
    t.quote = static_cast<int>(ToU32(f[2]));
    t.indent = static_cast<int>(ToU32(f[3]));
    if (format_ == L"docx" && f.size() > 4 && f[4].size() <= 64 * 11) {
        for (const auto width : Split(f[4], L',')) {
            const auto twips = ToU32(width);
            if (!twips) { t.grid.clear(); break; }
            t.grid.push_back(static_cast<float>(twips));
        }
        if (static_cast<int>(t.grid.size()) != t.columns) t.grid.clear();
    }
    if (format_ == L"docx" && f.size() > 5 && f[5] == L"v" && !blocks_.empty() && blocks_.back().table >= 0) {
        auto& previous = tables_[blocks_.back().table];
        if (previous.columns == t.columns && previous.grid == t.grid &&
            (previous.header_rows || !previous.merge_roots.empty())) {
            table = blocks_.back().table;
            row = previous.rows - 1;
            previous.h = 0;  // The old last row may now be part of a taller cell.
            return;
        }
    }
    tables_.push_back(std::move(t));
    table = static_cast<int>(tables_.size()) - 1;
    row = -1;
}

void MarkdownView::Table::BeginRow(const std::vector<std::wstring_view>& fields, bool docx,
                                    int& row, int& col) {
    ++row;
    col = 0;
    rows = row + 1;
    if (!docx) return;
    for (size_t i = 1; i < fields.size(); ++i) {
        if (fields[i] == L"header" && row == header_rows) ++header_rows;
        if (fields[i] == L"page" && row && (page_breaks.empty() || page_breaks.back() != row))
            page_breaks.push_back(row);
    }
}

void MarkdownView::Table::PositionRows(const std::vector<Block>& blocks, float scale,
                                       float first_room, float next_room) {
    page_starts.clear();
    header_height = 0;
    // A saved break can fall inside a vertically merged cell. Move it to
    // the next intact row instead of painting the header through the merge.
    std::vector<bool> continuation;
    if (vertical && (!page_breaks.empty() || next_room > 0)) {
        continuation.resize(rows);
        for (int i : cells) {
            const auto& b = blocks[i];
            for (int r = b.row + 1; r < rows && r < b.row + b.row_span; ++r) continuation[r] = true;
        }
    }
    if ((!page_breaks.empty() || next_room > 0) && header_rows < rows &&
        (continuation.empty() || !continuation[header_rows])) {
        for (int r = 0; r < header_rows; ++r) header_height += row_h[r];
        if (next_room > 0 && header_height + row_h[header_rows] > next_room) header_height = 0;
    }
    size_t next = 0;
    h = 0.f;
    float limit = first_room;
    int first_body = header_rows;
    for (int r = 0; r < rows; ++r) {
        if (r >= header_rows && (continuation.empty() || !continuation[r])) {
            float group = row_h[r];
            if (!continuation.empty())
                for (int k = r + 1; k < rows && continuation[k]; ++k) group += row_h[k];
            const bool saved = next < page_breaks.size() && r >= page_breaks[next];
            const bool overflow = next_room > 0 && r > first_body && h + group > limit + .5f;
            if (saved || overflow) {
                while (next < page_breaks.size() && page_breaks[next] <= r) ++next;
                page_starts.push_back(r);
                h += 14.f * scale;
                limit = h + next_room;
                h += header_height;
                first_body = r;
            }
        }
        row_y[r] = h;
        h += row_h[r];
    }
}

bool MarkdownView::AddTableCell(Block& b, int table, int row, int& col) {
    if (table < 0 || row < 0 || col >= tables_[table].columns) return false;
    auto& t = tables_[table];
    b.table = table;
    b.row = row;
    b.col = col++;
    b.header = b.marker == L"h";
    b.marker.clear();
    if (format_ != L"docx" || b.span > t.columns - b.col) b.span = 1;
    // The wire format keeps a slot per grid column. Exclude covered slots
    // from layout, hit testing and the searchable/copyable text alike.
    if (t.merged && !t.cells.empty()) {
        auto& prev = blocks_[t.cells.back()];
        if (prev.row == row && b.col < prev.col + prev.span) {
            if (b.text.empty()) return false;
            prev.span = b.col - prev.col;  // Preserve text from a malformed row.
        }
    }
    t.merged |= b.span > 1;
    if (format_ == L"docx" && b.vertical_merge == 1) {
        if (t.merge_roots.empty()) t.merge_roots.assign(t.columns, -1);
        t.merge_roots[b.col] = static_cast<int>(t.cells.size());
    } else if (!t.merge_roots.empty()) {
        auto& root = t.merge_roots[b.col];
        if (b.vertical_merge == 2 && b.text.empty() && root >= 0) {
            auto& start = blocks_[t.cells[root]];
            if (start.span == b.span && start.row + start.row_span == b.row) {
                ++start.row_span;
                b.row_span = 0;
                t.vertical = true;
            }
        }
        if (b.row_span) root = -1;
    }
    t.cells.push_back(static_cast<int>(blocks_.size()));
    return true;
}

MarkdownView::Block MarkdownView::DecodeBlock(const std::vector<std::wstring_view>& f, MathBudget& math) {
    Block b;
    b.kind = f[1].empty() ? L'p' : f[1][0];
    b.arg = Unescape(f[2]);
    b.quote = static_cast<int>((std::min)(ToU32(f[3]), 16u));
    b.indent = static_cast<int>((std::min)(ToU32(f[4]), 16u));
    b.marker.assign(f[5]);
    b.text = Unescape(f[6]);
    if (f.size() > 8) b.alignment = ToU32(f[8]);
    if (f.size() > 9) b.fill = DocumentRgb(f[9]);
    if (b.kind == L't' && f.size() > 10) b.span = static_cast<int>(std::clamp(ToU32(f[10]), 1u, 64u));
    if (b.kind == L't' && f.size() > 11) b.vertical_merge = ToU32(f[11]);
    for (const auto run_text : Split(f[7], L';')) {
        if (run_text.empty()) continue;
        const auto parts = Split(run_text, L',');
        if (parts.size() < 3) continue;
        Run run;
        run.start = ToU32(parts[0]);
        run.length = ToU32(parts[1]);
        run.flags = ToU32(parts[2]);
        if (parts.size() >= 4) run.target = PercentDecode(Unescape(parts[3]));
        if (run.start > b.text.size()) continue;
        run.length = (std::min)(run.length, static_cast<uint32_t>(b.text.size()) - run.start);
        if (run.flags & (kMath | kDisplayMath)) {
            const size_t cost = (std::max)(static_cast<size_t>(run.length), run.target.size());
            if (math.count >= 256 || cost > 4096 || cost > 65536 - math.chars)
                run.flags &= ~(kMath | kDisplayMath);
            else {
                ++math.count;
                math.chars += cost;
            }
        }
        if (parts.size() > 4) run.ink = DocumentRgb(parts[4]);
        if (parts.size() > 5) run.highlight = DocumentRgb(parts[5]);
        if (parts.size() > 6) run.half_points = ToU32(parts[6]);
        if (parts.size() > 7 && parts[7].size() <= 192) run.family = PercentDecode(Unescape(parts[7]));
        b.runs.push_back(std::move(run));
    }
    return b;
}

uint32_t MarkdownView::VisibleSlideRefinement() const noexcept {
    if (!Presentation() || section_ < 0 || section_ >= SectionCount() || blocks_.empty()) return 0;
    const auto& slide = blocks_.front();
    if (!slide.image || slide.image_aspect <= 0 || slide.y + slide.h <= scroll_ ||
        slide.y >= scroll_ + view_.bottom - view_.top) return 0;
    const uint32_t edge = preview::SlideCanvasTier((std::max)(slide.w, slide.h) * 1.25f);
    return edge > (std::max)(preview::kSlideBaseEdge, sections_[section_].refinement_edge) ? edge : 0;
}

void MarkdownView::ReceiveSlideRefinement(uint32_t edge, const std::wstring& path) {
    if (section_ < 0 || section_ >= SectionCount()) return;
    auto& sec = sections_[section_];
    sec.refinement_edge = edge;
    sec.pending_canvas = path; // Empty on failure: keep the last drawable canvas.
}

bool MarkdownView::NeedsSectionCanvas(int& section_index) const noexcept {
    if (sections_.empty()) return false;
    if (section_ >= 0 && section_ < SectionCount()) {
        if (sections_[section_].deferred_canvas && !sections_[section_].canvas_loaded) {
            section_index = section_;
            return true;
        }
        // Silently prefetch the next slide in the background for instant 0ms page flip.
        if (section_ + 1 < SectionCount() &&
            sections_[section_ + 1].deferred_canvas && !sections_[section_ + 1].canvas_loaded) {
            section_index = section_ + 1;
            return true;
        }
    }
    return false;
}

void MarkdownView::FailSectionCanvas(int section_index) noexcept {
    if (section_index >= 0 && section_index < SectionCount()) {
        sections_[section_index].canvas_loaded = true;
    }
}

bool MarkdownView::ApplySectionCanvas(int section_index, const std::wstring& image_path) {
    if (section_index < 0 || section_index >= SectionCount() || image_path.empty()) return false;
    Section& sec = sections_[section_index];
    if (!sec.deferred_canvas || sec.canvas_loaded || sec.begin >= all_blocks_.size()) return false;
    sec.canvas_loaded = true;

    const std::wstring alt = L"Slide " + (sec.name.empty() ? std::to_wstring(section_index + 1) : sec.name);
    Block img;
    img.kind = L'p';
    img.text = alt;
    img.runs.push_back({0, static_cast<uint32_t>(alt.size()), kImage, image_path});
    img.image = true;
    img.plain_start = all_blocks_[sec.begin].plain_start;
    all_blocks_[sec.begin] = img;
    if (section_ == section_index) {
        blocks_.insert(blocks_.begin(), std::move(img));
        for (Table& t : tables_) {
            for (int& cell : t.cells) ++cell;
        }
        relayout_ = true;
    }
    return true;
}

bool MarkdownView::NeedsStreamChunk(uint32_t& chunk_index) const noexcept {
    if (!parsed_ || !sections_.empty() || !stream_truncated_ || stream_exhausted_) return false;
    if (blocks_.size() >= 40000u || next_stream_chunk_ == 0 || next_stream_chunk_ >= 0xFFFFu) return false;
    const float view_h = (std::max)(1.0f, view_.bottom - view_.top);
    if (doc_height_ > view_h && scroll_ < doc_height_ - view_h * 2.5f) return false;
    chunk_index = next_stream_chunk_;
    return true;
}

bool MarkdownView::AppendChunkPayload(const std::wstring& payload, uint32_t* inserted_chars,
                                      uint32_t* insertion_offset) {
    if (inserted_chars) *inserted_chars = 0;
    if (insertion_offset) *insertion_offset = 0;
    if (!parsed_ || !sections_.empty() || payload.rfind(L"PULSEMDCHUNK\t1\n", 0) != 0) return false;
    size_t pos = payload.find(L'\n') + 1;
    uint32_t chunk_index = 0;
    bool has_more = false;
    bool got_header = false;
    int table = -1, row = -1, col = 0;
    const auto old_headings = headings_;
    const size_t old_block_count = blocks_.size();
    const size_t old_table_count = tables_.size();
    size_t header_end = 0, prefix_blocks = 0, insert_at = 0;
    uint32_t header_section = 1;
    MathBudget math;
    word::Reader properties;
    bool late_paper = false;
    while (pos < payload.size()) {
        size_t end = payload.find(L'\n', pos);
        if (end == std::wstring::npos) end = payload.size();
        const std::wstring_view line(payload.data() + pos, end - pos);
        pos = end + 1;
        if (line.empty()) continue;
        const auto f = Split(line, L'\t');
        if (f[0] == L"H" && f.size() >= 3 && !got_header) {
            chunk_index = ToU32(f[1]);
            has_more = f[2] == L"1";
            if (chunk_index != next_stream_chunk_) return false;
            // A Word section's running header is identified at its end.
            // Decode it with the normal block and table reader, then move it
            // to the saved start of that section, even across stream packets.
            constexpr std::wstring_view begin = L"A\theader\tbegin";
            if (format_ == L"docx" && pos <= payload.size() && std::wstring_view(payload).substr(pos).starts_with(begin)) {
                pos += begin.size();
                const auto eol = payload.find(L'\n', pos);
                if (eol == std::wstring::npos) return false;
                if (eol != pos) {
                    if (payload[pos] != L'\t') return false;
                    header_section = ToU32(std::wstring_view(payload).substr(pos + 1, eol - pos - 1));
                    const auto it = std::find_if(section_starts_.rbegin(), section_starts_.rend(),
                        [&](const auto& entry) { return entry.first == header_section; });
                    if (it == section_starts_.rend() || it->second > old_block_count) return false;
                    insert_at = it->second;
                } else if (received_header_) {
                    return false;
                }
                pos = eol + 1;
                header_end = payload.find(L"\nA\theader\tend\n", pos);
                if (header_end == std::wstring::npos) return false;
                ++header_end;
            }
            got_header = true;
        } else if (!got_header) {
            continue;
        } else if (header_end && static_cast<size_t>(line.data() - payload.data()) == header_end) {
            prefix_blocks = blocks_.size() - old_block_count;
            // A long section may only supply its paper settings at EOF.
            // It need not contain any actual header text.
            if (auto pending = properties.Take(); pending && pending->paper.defined && insert_at < old_block_count) {
                auto& target = blocks_[insert_at].word;
                if (!target) target = std::make_shared<word::Properties>();
                target->paper = pending->paper;
                late_paper = true;
            }
            properties = {};
            table = -1;
        } else if (f[0] == L"L" && table < 0 && (format_ == L"docx" ||
                   (format_ == L"doc" && f.size() >= 4 && f[1] == L"float"))) {
            properties.Read(f);
        } else if (format_ == L"docx" && f[0] == L"A" && f.size() == 3 && f[1] == L"section" && table < 0) {
            const auto id = ToU32(f[2]);
            if (id >= 2 && (section_starts_.empty() || id > section_starts_.back().first))
                section_starts_.emplace_back(id, blocks_.size());
        } else if (!has_more && (format_ == L"docx" || format_ == L"doc") && f.size() >= 3 &&
                   f[0] == L"M" && f[1] == format_) {
            // The host only knows the total after reading the final block.
            words_ = ToU32(f[2]);
        } else if (f[0] == L"T" && f.size() >= 4) {
            BeginTable(f, table, row);
        } else if (f[0] == L"R") {
            if (table >= 0) tables_[table].BeginRow(f, format_ == L"docx", row, col);
        } else if (f[0] == L"E") {
            table = -1;
        } else if (f[0] == L"B" && f.size() >= 8) {
            Block b = DecodeBlock(f, math);
            if (b.kind == L't' && !AddTableCell(b, table, row, col)) continue;
            b.word = properties.Take();
            b.image = b.kind == L'p' && b.runs.size() == 1 && (b.runs[0].flags & kImage) &&
                      b.runs[0].start == 0 && b.runs[0].length == b.text.size();
            blocks_.push_back(std::move(b));
        }
    }
    if (!got_header) return false;
    if (prefix_blocks) {
        if (header_section == 1) received_header_ = true;
        for (auto& [id, block] : section_starts_) {
            if (id == header_section) block = SIZE_MAX;
            else if (block >= insert_at && block < old_block_count) block += prefix_blocks;
        }
        for (auto& entry : toc_)
            if (entry.block >= static_cast<int>(insert_at)) entry.block += static_cast<int>(prefix_blocks);
        if (pending_body_anchor_ && pending_body_anchor_ >= insert_at) pending_body_anchor_ += prefix_blocks;
        const bool within_body = insert_at < old_block_count;
        const auto offset = within_body ? blocks_[insert_at].plain_start : static_cast<uint32_t>(plain_.size());
        std::rotate(blocks_.begin() + insert_at, blocks_.begin() + old_block_count,
                    blocks_.begin() + old_block_count + prefix_blocks);
        for (size_t i = 0; i < tables_.size(); ++i) {
            for (int& cell : tables_[i].cells) {
                if (i < old_table_count) {
                    if (cell >= static_cast<int>(insert_at)) cell += static_cast<int>(prefix_blocks);
                } else if (cell < static_cast<int>(old_block_count + prefix_blocks)) {
                    cell -= static_cast<int>(old_block_count - insert_at);
                }
            }
        }
        std::wstring prefix;
        if (!within_body && insert_at) prefix += L'\n';
        for (size_t i = 0; i < prefix_blocks; ++i) {
            auto& b = blocks_[insert_at + i];
            if (i) prefix += b.table >= 0 && b.col > 0 ? L'\t' : L'\n';
            b.plain_start = offset + static_cast<uint32_t>(prefix.size());
            prefix += b.text;
            if (b.kind == L'h') ++headings_;
        }
        if (within_body) prefix += L'\n';
        const auto shift = static_cast<uint32_t>(prefix.size());
        for (size_t i = insert_at + prefix_blocks; i < old_block_count + prefix_blocks; ++i)
            blocks_[i].plain_start += shift;
        if (pending_reveal_ && pending_offset_ >= offset) pending_offset_ += shift;
        if (pending_block_ >= static_cast<int>(insert_at)) pending_block_ += static_cast<int>(prefix_blocks);
        if (inserted_chars) *inserted_chars = shift;
        if (insertion_offset) *insertion_offset = offset;
        plain_.insert(offset, prefix);
    }
    for (size_t i = old_block_count + prefix_blocks; i < blocks_.size(); ++i) {
        Block& b = blocks_[i];
        if (i) plain_ += b.table >= 0 && b.col > 0 ? L'\t' : L'\n';
        b.plain_start = static_cast<uint32_t>(plain_.size());
        plain_ += b.text;
        if (b.kind == L'h') ++headings_;
    }
    if (format_ == L"docx") {
        const bool outline_was_empty = toc_.empty();
        if (headings_ >= 3 && old_headings != headings_)
            UpdateOutline(blocks_, toc_, prefix_blocks ? 0 : old_block_count);
        // Preserve the visible paragraph when a late header moves the text
        // or an outline first appears and changes the available line width.
        if ((prefix_blocks || late_paper || outline_was_empty != toc_.empty()) && scroll_ > 0 && !pending_body_anchor_) {
            for (size_t i = 0; i < old_block_count; ++i) {
                const size_t body = i >= insert_at ? i + prefix_blocks : i;
                if (blocks_[body].box_bottom < scroll_) continue;
                pending_body_anchor_ = body;
                previous_body_top_ = blocks_[body].box_top;
                break;
            }
        }
    }
    if (format_.empty()) words_ = CountWords(plain_);
    stream_chunks_applied_ = true;
    stream_truncated_ = has_more;
    stream_exhausted_ = !has_more;
    next_stream_chunk_ = chunk_index + 1;
    ++text_revision_;
    relayout_ = true;
    return true;
}

// ---------------------------------------------------------------- layout

bool MarkdownView::EnsureFormats(IDWriteFactory2* factory, float scale) {
    if (!factory) return false;
    if (factory == factory_ && scale == format_scale_ && body_) return true;
    factory_ = factory;
    format_scale_ = scale;
    body_.Reset(); code_.Reset(); marker_.Reset(); label_.Reset();
    typography::CreateTextFormat(factory, {typography::FontRole::Text, 14.5f * scale}, &body_);
    typography::CreateTextFormat(factory, {typography::FontRole::Monospace, 13.0f * scale}, &code_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, 14.5f * scale}, &marker_);
    typography::CreateTextFormat(factory, {typography::FontRole::Monospace, 11.5f * scale}, &label_);
    if (!body_ || !code_ || !marker_ || !label_) return false;
    label_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    label_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    label_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    for (IDWriteTextFormat* f : {body_.Get(), code_.Get(), marker_.Get()}) {
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    }
    body_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    code_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    marker_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    wchar_t family[128]{};
    mono_family_.clear();
    if (SUCCEEDED(code_->GetFontFamilyName(family, static_cast<UINT32>(std::size(family))))) mono_family_ = family;
    // Contents sidebar: one line per entry, ellipsis when it does not fit.
    toc_format_.Reset(); toc_sub_format_.Reset();
    typography::CreateTextFormat(factory, {typography::FontRole::Text, 12.5f * scale}, &toc_format_);
    typography::CreateTextFormat(factory, {typography::FontRole::Text, 12.0f * scale}, &toc_sub_format_);
    for (IDWriteTextFormat* f : {toc_format_.Get(), toc_sub_format_.Get()}) {
        if (!f) continue;
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        WrlPtr<IDWriteInlineObject> sign;
        factory->CreateEllipsisTrimmingSign(f, &sign);
        const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        f->SetTrimming(&trimming, sign.Get());
    }
    // Book text reads in a serif face (mockup .read), when one is installed.
    serif_cjk_.clear();
    serif_latin_.clear();
    WrlPtr<IDWriteFontCollection> fonts;
    if (SUCCEEDED(factory->GetSystemFontCollection(&fonts, FALSE)) && fonts) {
        auto find = [&](std::initializer_list<const wchar_t*> names) {
            for (const wchar_t* name : names) {
                UINT32 index = 0;
                BOOL exists = FALSE;
                if (SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists) return std::wstring(name);
            }
            return std::wstring();
        };
        serif_cjk_ = find({L"Noto Serif SC", L"Source Han Serif SC", L"思源宋体", L"SimSun"});
        serif_latin_ = find({L"Georgia", L"Cambria", L"Times New Roman"});
    }
    layout_scale_ = 0;
    relayout_ = true;
    return true;
}

void MarkdownView::EnsureBrushes(ID2D1DeviceContext* dc, bool dark) {
    if (brush_owner_ == dc && brush_ && brushes_dark_ == dark) return;
    brush_owner_ = dc;
    brushes_dark_ = dark;
    document_inks_.clear();
    brush_.Reset(); link_brush_.Reset(); dim_brush_.Reset();
    for (auto& b : syntax_brushes_) b.Reset();
    dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush_);
    dc->CreateSolidColorBrush(D2D1::ColorF(dark ? 0x60CDFF : 0x005FB8), &link_brush_);
    dc->CreateSolidColorBrush(dark ? D2D1::ColorF(0xFFFFFF, 0.55f) : D2D1::ColorF(0x000000, 0.55f), &dim_brush_);
    for (size_t i = 1; i < static_cast<size_t>(SyntaxToken::Count) && i < std::size(syntax_brushes_); ++i)
        dc->CreateSolidColorBrush(D2D1::ColorF(SyntaxTokenRgb(static_cast<SyntaxToken>(i), dark)), &syntax_brushes_[i]);
    layout_scale_ = 0;
    relayout_ = true;  // drawing effects hold brushes
}

static DWRITE_TEXT_ALIGNMENT ParagraphAlignment(uint32_t alignment) {
    if (alignment == 1) return DWRITE_TEXT_ALIGNMENT_CENTER;
    if (alignment == 2) return DWRITE_TEXT_ALIGNMENT_TRAILING;
    if (alignment == 3) return DWRITE_TEXT_ALIGNMENT_JUSTIFIED;
    return DWRITE_TEXT_ALIGNMENT_LEADING;
}

WrlPtr<IDWriteTextLayout> MarkdownView::MakeLayout(IDWriteFactory2* factory, const Block& b,
                                                   float width, bool wrap) {
    WrlPtr<IDWriteTextLayout> layout;
    const bool mono = b.kind == L'c' || b.kind == L'x';
    IDWriteTextFormat* format = mono ? code_.Get() : body_.Get();
    if (!format) return layout;
    if (FAILED(factory->CreateTextLayout(b.text.data(), static_cast<UINT32>(b.text.size()), format,
                                         (std::max)(1.0f, width), 1.0e6f, &layout)) || !layout)
        return layout;
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (wrap && b.alignment) layout->SetTextAlignment(ParagraphAlignment(b.alignment));
    const DWRITE_TEXT_RANGE all{0, static_cast<UINT32>(b.text.size())};
    const float base = mono ? 13.0f * scale_ : 14.5f * scale_;
    if (b.kind == L'h') {
        const int level = static_cast<int>(ToU32(b.arg));
        layout->SetFontSize(HeadingSize(level) * scale_, all);
        layout->SetFontWeight(level <= 2 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD, all);
    }
    if (b.header) layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, all);
    if (b.kind == L'c' && brush_owner_) {
        const std::wstring ext = FenceExtension(b.arg);
        if (!ext.empty())
            for (const SyntaxSpan& span : HighlightSyntax(ext, b.text)) {
                const auto index = static_cast<size_t>(span.token);
                if (index > 0 && index < std::size(syntax_brushes_) && syntax_brushes_[index])
                    layout->SetDrawingEffect(syntax_brushes_[index].Get(), {span.start, span.length});
            }
    }
    if (b.kind == L'x' && dim_brush_) layout->SetDrawingEffect(dim_brush_.Get(), all);
    if (format_ == L"epub" && (b.kind == L'p' || b.kind == L'h') && b.table < 0 && !b.image) {
        bool cjk = false;
        for (size_t i = 0; i < b.text.size() && i < 64 && !cjk; ++i) cjk = b.text[i] >= 0x3000 && b.text[i] <= 0x9FFF;
        const std::wstring& family = cjk ? serif_cjk_ : serif_latin_;
        if (!family.empty()) layout->SetFontFamilyName(family.c_str(), all);
        if (b.kind == L'p') {
            const float spacing = 14.5f * scale_ * 1.8f;
            layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, spacing, spacing * 0.72f);
        }
    }
    unsigned script_count = 0;
    for (const Run& run : b.runs) {
        const DWRITE_TEXT_RANGE range{run.start, run.length};
        if (run.flags & kBold) layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
        if (run.flags & kItalic) layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
        if (run.flags & kStrike) layout->SetStrikethrough(TRUE, range);
        if (run.flags & kUnderline) layout->SetUnderline(TRUE, range);
        if (run.half_points)
            layout->SetFontSize(std::clamp(static_cast<float>(run.half_points) * (2.0f / 3.0f), 6.0f, 384.0f) * scale_, range);
        if (!run.family.empty()) layout->SetFontFamilyName(run.family.c_str(), range);
        if ((run.flags & kCode) && !mono_family_.empty()) {
            layout->SetFontFamilyName(mono_family_.c_str(), range);
            FLOAT size = base;
            layout->GetFontSize(run.start, &size);
            layout->SetFontSize(size * 0.9f, range);
        }
        if ((run.flags & kLink) && link_brush_) {
            layout->SetDrawingEffect(link_brush_.Get(), range);
            layout->SetUnderline(TRUE, range);
        }
        if (brush_owner_ && (run.ink != UINT32_MAX || run.highlight != UINT32_MAX)) {
            const uint32_t rgb = DocumentInk(run.ink, run.highlight == UINT32_MAX ? b.fill : run.highlight, brushes_dark_);
            auto it = document_inks_.find(rgb);
            if (it == document_inks_.end() && document_inks_.size() < 1024) {
                WrlPtr<ID2D1SolidColorBrush> ink;
                if (SUCCEEDED(brush_owner_->CreateSolidColorBrush(HexColor(rgb), &ink)))
                    it = document_inks_.emplace(rgb, std::move(ink)).first;
            }
            if (it != document_inks_.end()) layout->SetDrawingEffect(it->second.Get(), range);
        }
        if ((run.flags & kImage) && !b.image && dim_brush_) {
            layout->SetDrawingEffect(dim_brush_.Get(), range);
            layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
        }
        if ((format_ == L"docx" || format_ == L"doc") && (run.flags & (kSuperscript | kSubscript)) && run.length) {
            float size = base;
            layout->GetFontSize(run.start, &size);
            layout->SetFontSize(size * 0.68f, range);
            // Long runs must remain breakable. Cap auxiliary layouts even for
            // malformed documents that alternate script on every character.
            if (run.length > 64 || ++script_count > 128) continue;
            Block script;
            script.text = b.text.substr(run.start, run.length);
            script.fill = b.fill;
            script.header = b.header;
            script.runs.push_back(run);
            script.runs[0].start = 0;
            script.runs[0].flags &= ~(kSuperscript | kSubscript | kMath | kDisplayMath);
            auto child = MakeLayout(factory, script, 1.0e5f, false);
            if (!child) continue;
            child->SetFontSize(size * 0.68f, {0, run.length});
            DWRITE_TEXT_METRICS m{};
            DWRITE_LINE_METRICS line{};
            UINT32 count = 0;
            if (FAILED(child->GetMetrics(&m)) || m.widthIncludingTrailingWhitespace > width ||
                FAILED(child->GetLineMetrics(&line, 1, &count)) || count != 1) continue;
            const float shift = (run.flags & kSuperscript) ? 0.38f * size : -0.2f * size;
            const float baseline = (std::max)(0.f, line.baseline + shift);
            const DWRITE_INLINE_OBJECT_METRICS metrics{m.widthIncludingTrailingWhitespace,
                (std::max)(line.height, baseline), baseline, FALSE};
            auto object = Microsoft::WRL::Make<ScriptInline>(std::move(child), metrics);
            if (object) layout->SetInlineObject(object.Get(), range);
        }
    }
    bool display_rendered = false;
    for (const Run& run : b.runs) {
        if (!(run.flags & (kMath | kDisplayMath))) continue;
        const bool display = (run.flags & kDisplayMath) != 0;
        std::wstring_view source(b.text.data() + run.start, run.length);
        if (format_ == L"docx" && !run.target.empty() && !(run.flags & (kImage | kLink))) {
            // Word keeps a linear version in the text for search, copy and
            // fallback when the local math font cannot lay this expression out.
            source = run.target;
        } else {
            size_t delimiter = display ? 2 : 1;
            if (source.starts_with(display ? L"\\[" : L"\\(") &&
                source.ends_with(display ? L"\\]" : L"\\)")) {
                delimiter = 2;
            } else if (!source.starts_with(display ? L"$$" : L"$") ||
                       !source.ends_with(display ? L"$$" : L"$")) {
                continue;
            }
            if (source.size() <= delimiter * 2) continue;
            source = source.substr(delimiter, source.size() - delimiter * 2);
        }
        float size = base;
        layout->GetFontSize(run.start, &size);
        const bool applied = ApplyMathInline(factory, layout.Get(), {run.start, run.length},
            source,
            display ? (std::max)(size, 18.0f * scale_) : size, display, width, scale_);
        display_rendered = display_rendered || (display && applied);
    }
    if (b.kind == L'm' && display_rendered)
        layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (b.word && b.word->line > 0 && b.table < 0 && !b.image) {
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(layout->GetMetrics(&m)) && m.lineCount) {
            const float natural = m.height / m.lineCount;
            float spacing = b.word->rule ? b.word->line * scale_ / 15.f :
                natural * (std::min)(10.f, b.word->line / 240.f);
            if (b.word->rule == 2 || display_rendered) spacing = (std::max)(natural, spacing);
            // Reserve enough height for the glyphs even if the author supplied
            // a zero/tiny interval. Avoid cutting off tall equations.
            spacing = std::clamp(spacing, natural * .8f, (std::max)(natural, 480.f * scale_));
            layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, spacing, natural * .78f + (spacing - natural) * .5f);
        }
    }
    if (b.word && b.word->drawing.frame && b.table < 0 && !b.image)
        b.word->drawing.frame->AlignLines(layout.Get(), width);
    return layout;
}

float MarkdownView::ContentWidth(float view_width) const noexcept {
    if (Presentation()) return (std::max)(40.0f * scale_, view_width - 56.0f * scale_);
    return (std::max)(40.0f * scale_, (std::min)(view_width - 56.0f * scale_, 880.0f * scale_));
}

bool MarkdownView::WindowWordLayout() const noexcept {
    return format_ == L"docx" && sections_.empty() && blocks_.size() >= 64;
}

// Shape text only near the viewport. Keep measured heights when evicting old
// layouts, and pin the reading position as offscreen estimates become exact.
void MarkdownView::PrepareWordViewport(size_t target) {
    if (!WindowWordLayout() || !factory_ || relayout_) return;
    const float height = (std::max)(80.0f * scale_, view_.bottom - view_.top);
    const bool at_end = target == SIZE_MAX && scroll_ > 0 && scroll_ + height >= doc_height_ - 0.5f;
    const auto first = word_bounds_.empty() ? std::lower_bound(blocks_.begin(), blocks_.end(), scroll_,
        [this](const Block& b, float y) { return RowBottom(b) < y; }) :
        blocks_.begin() + (std::lower_bound(word_bounds_.begin(), word_bounds_.end(), scroll_,
            [](const WordBound& b, float y) { return b.bottom < y; }) - word_bounds_.begin());
    const size_t anchor = target != SIZE_MAX ? target : at_end ? blocks_.size() - 1 :
        (std::min)(static_cast<size_t>(first - blocks_.begin()), blocks_.size() - 1);
    const float offset = target == SIZE_MAX ? scroll_ - blocks_[anchor].box_top : 0;
    bool measured = false, height_changed = false;
    const auto measure = [&](Block& b) {
        if (b.table >= 0)
            return b.col == 0 ? RowBottom(b) - b.box_top : 0.f;
        if (!b.layout && !b.image && (b.kind == L'p' || b.kind == L'h')) {
            b.layout = MakeLayout(factory_, b, b.w);
            DWRITE_TEXT_METRICS metrics{};
            if (b.layout && SUCCEEDED(b.layout->GetMetrics(&metrics))) {
                const float measured_height = (std::max)(1.f, metrics.height);
                height_changed |= b.h != measured_height;
                b.h = measured_height;
                measured = true;
            }
        }
        return b.h;
    };
    size_t start = anchor, end = anchor + 1;
    const float anchor_height = measure(blocks_[anchor]);
    const float within = (std::min)(offset, (std::max)(0.f, anchor_height - 1.f));
    float above = height * (at_end || target != SIZE_MAX ? 1.6f : 0.65f) + 64.f * scale_;
    float below = height * 1.65f + 64.f * scale_ - anchor_height + within;
    // The previous pass already knows the exact gaps between paragraphs.
    // Count those as well as text height, keeping the same prefetch distance.
    const auto gap = [&](size_t i) {
        return (std::max)(0.f, blocks_[i].box_top - RowBottom(blocks_[i - 1]));
    };
    while (start && above > 0) {
        above -= gap(start);
        above -= measure(blocks_[--start]);
    }
    while (end < blocks_.size() && below > 0) {
        below -= gap(end);
        below -= measure(blocks_[end++]);
    }
    // A repeated footer can be visible long before the source paragraph
    // enters the viewport. Only shape the sources of nearby copies.
    const float nearby = blocks_[anchor].box_top;
    // A later column can intersect the viewport even after several screens'
    // worth of earlier-column paragraphs in document order.
    const auto measure_columns = [&](float center) {
        bool changed = false;
        const auto begin = std::lower_bound(word_bounds_.begin(), word_bounds_.end(), center - height,
            [](const WordBound& b, float y) { return b.bottom < y; });
        for (auto it = begin; it != word_bounds_.end() && it->top <= center + height * 2; ++it) {
            auto& b = blocks_[it - word_bounds_.begin()];
            if (b.box_bottom < center - height || b.box_top > center + height * 2) continue;
            const float old = b.h;
            measure(b);
            changed |= b.h != old;
        }
        return changed;
    };
    if (!word_bounds_.empty()) measure_columns(target == SIZE_MAX ? scroll_ : nearby);
    const auto band = std::lower_bound(page_bands_.begin(), page_bands_.end(), nearby - height,
        [](const PageBand& a, float y) { return a.bottom < y; });
    for (auto it = band; it != page_bands_.end() && it->top <= nearby + height * 2; ++it) {
        for (size_t i = it->first; i < it->end; ++i) measure(blocks_[i]);
    }
    if (!measured) return;
    // Returning to an evicted paragraph restores its DirectWrite layout,
    // but its measured height is still valid at this width and scale.
    if (height_changed) {
        Layout(factory_, layout_width_, layout_scale_);
        // The first measured column can move the beginning of the next
        // column. Measure that newly visible range once, never the full file.
        if (!word_bounds_.empty() && measure_columns(target == SIZE_MAX ? scroll_ : blocks_[anchor].box_top))
            Layout(factory_, layout_width_, layout_scale_);
    }
    if (height_changed && target == SIZE_MAX) {
        scroll_ = at_end ? doc_height_ : blocks_[anchor].box_top + within;
        ClampScroll();
    }
    const float center = !word_bounds_.empty() && target == SIZE_MAX ? scroll_ : blocks_[anchor].box_top;
    for (auto& b : blocks_) {
        if (b.table < 0 && (!b.word || b.word->margin == word::Margin::Body) &&
            (b.kind == L'p' || b.kind == L'h') && (b.box_bottom < center - height * 5 || b.box_top > center + height * 5))
            b.layout.Reset();
    }
}

void MarkdownView::Layout(IDWriteFactory2* factory, float width, float scale) {
    scale_ = scale;
    const float s = scale;
    const float W = ContentWidth(width);
    const bool windowed = WindowWordLayout();
    const bool reuse = windowed && layout_scale_ == scale && std::abs(layout_width_ - width) <= 0.5f;
    float y = 22.0f * s;
    word::Paper paper;
    word::Flow flow;
    const Block* prev = nullptr;
    for (size_t i = 0; i < blocks_.size(); ++i) {
        Block& b = blocks_[i];
        if (b.word && b.word->paper.defined) paper = b.word->paper;
        const float page_width = paper.BodyWidth(W, s);
        const auto columns = paper.TextColumns(page_width, s);
        const bool in_columns = columns.count > 1 && b.table < 0 &&
            (!b.word || b.word->margin == word::Margin::Body) && !(b.kind == L'r' && b.arg == L"page");
        const float body_width = in_columns ? columns.Width(b.word ? b.word->measured_column : -1) : page_width;
        const bool floating = b.word && b.word->drawing.floating;
        auto* frame = b.word ? b.word->drawing.frame.get() : nullptr;
        const bool textbox = frame && !b.image && b.table < 0;
        const float base_indent = b.indent * 26.0f * s + (floating ? 0.f : b.quote * 18.0f * s);
        const float indent = in_columns ? (std::min)(base_indent, columns.width - 40.f * s) : base_indent;
        const float side = (W - page_width) * .5f;
        const float margin = side + std::clamp((paper.left - paper.right) * s / 30.f, -side, side);
        b.flow_bottom = 0;
        if (flow.bottom > 0 && (y >= flow.bottom || floating || frame || b.table >= 0 ||
            b.image || (b.kind != L'p' && b.kind != L'h') || indent > flow.width * .5f ||
            (b.word && (b.word->paper.defined || b.word->margin != word::Margin::Body)))) {
            y = (std::max)(y, flow.bottom);
            flow = {};
        }
        b.flow_bottom = flow.bottom;
        const float x0 = indent + (flow.bottom > 0 ? flow.x : margin);
        float avail = (std::max)(40.0f * s, (flow.bottom > 0 ? flow.width : body_width) - indent);
        if (!frame && format_ == L"docx" && b.kind == L'p' && b.quote && !b.image && !b.arg.empty()) {
            const auto cx = ToU32(b.arg);
            if (cx) avail = (std::min)(avail, (std::max)(40.f * s, cx / 9525.f * s));
        }
        if (b.table >= 0) {
            Table& t = tables_[b.table];
            if (t.cells.empty() || t.cells[0] != static_cast<int>(i)) continue;
            if (prev) y += 6.0f * s;
            if (reuse && t.h > 0 && t.x == x0 && t.available == avail) {
                const float shift = y - t.y;
                t.y = y;
                for (int cell : t.cells) {
                    Block& c = blocks_[cell];
                    c.y += shift;
                    c.box_top += shift;
                    c.box_bottom += shift;
                }
                y += t.h + 16.0f * s;
                prev = &b;
                continue;
            }
            t.available = avail;
            float padx = 10.0f * s;
            const float pady = 6.0f * s;
            std::vector<float> natural(t.columns, 24.0f * s);
            if (t.grid.empty()) for (int cell : t.cells) {
                Block& c = blocks_[cell];
                if (!c.row_span) continue;
                c.layout = MakeLayout(factory, c, 1.0e5f, false);
                DWRITE_TEXT_METRICS m{};
                if (c.layout && SUCCEEDED(c.layout->GetMetrics(&m))) {
                    const float share = m.widthIncludingTrailingWhitespace / c.span;
                    for (int j = c.col; j < c.col + c.span; ++j) natural[j] = (std::max)(natural[j], share);
                } else
                    c.layout.Reset();
            }
            float sum = 0.0f;
            for (float n : natural) sum += n;
            float room = avail - t.columns * padx * 2.0f;
            t.col_w.assign(t.columns, 0.0f);
            if (!t.grid.empty()) {
                // 1 DIP = 15 twips. Keep the same proportions across batches,
                // allowing horizontal scrolling when even minimums cannot fit.
                float total = 0;
                for (float twips : t.grid) total += twips;
                const float floor = 34.f * s;
                float remaining = (std::max)(floor * t.columns, (std::min)(avail, total * s / 15.f));
                if (remaining < 84.f * s * t.columns) padx = 5.f * s;
                for (;;) {
                    const float factor = total > 0 ? remaining / total : 0;
                    bool pinned = false;
                    for (int c = 0; c < t.columns; ++c) {
                        if (t.col_w[c] > 0 || t.grid[c] * factor >= floor) continue;
                        t.col_w[c] = floor;
                        total -= t.grid[c];
                        remaining -= floor;
                        pinned = true;
                    }
                    if (!pinned) {
                        for (int c = 0; c < t.columns; ++c)
                            if (t.col_w[c] == 0) t.col_w[c] = t.grid[c] * factor;
                        break;
                    }
                }
            } else if (format_ == L"docx" && sum > room) {
                // Preserve short headings and numbers first. Only the space
                // left after the longest unbreakable words is shared by
                // columns whose content can usefully wrap.
                padx = 5.0f * s;
                room = avail - t.columns * padx * 2.0f;
                for (int cell : t.cells) {
                    const auto& c = blocks_[cell];
                    float word = 0;
                    if (c.span == 1 && c.layout && SUCCEEDED(c.layout->DetermineMinWidth(&word)))
                        t.col_w[c.col] = (std::max)(t.col_w[c.col], std::ceil(word) + 1.f);
                }
                float required = 0;
                for (int c = 0; c < t.columns; ++c) {
                    t.col_w[c] = (std::min)(natural[c], (std::max)(32.f * s, t.col_w[c]));
                    required += t.col_w[c];
                }
                if (required > room) {
                    // Very long tokens can still break. Keep a readable
                    // floor for truly wide tables and allow horizontal pan.
                    required = 0;
                    for (int c = 0; c < t.columns; ++c) {
                        t.col_w[c] = (std::min)(natural[c], 32.f * s);
                        required += t.col_w[c];
                    }
                }
                const float fraction = sum > required ? std::clamp((room - required) / (sum - required), 0.f, 1.f) : 0.f;
                for (int c = 0; c < t.columns; ++c)
                    t.col_w[c] += (natural[c] - t.col_w[c]) * fraction + 2.f * padx;
            } else {
                for (int c = 0; c < t.columns; ++c) {
                    const float w = sum <= room ? natural[c] : (std::max)(48.0f * s, natural[c] * room / sum);
                    t.col_w[c] = w + padx * 2.0f;
                }
            }
            t.col_x.assign(t.columns, 0.0f);
            float cx = 0.0f;
            for (int c = 0; c < t.columns; ++c) { t.col_x[c] = cx; cx += t.col_w[c]; }
            t.x = x0; t.y = y; t.w = cx;
            t.row_y.assign(t.rows, 0.0f);
            t.row_h.assign(t.rows, 0.0f);
            for (int cell : t.cells) {
                Block& c = blocks_[cell];
                if (!c.row_span) continue;
                const float cell_width = (std::max)(1.f, t.CellWidth(c) - padx * 2.0f);
                // Reuse the styled measurement. At natural width, fractional
                // rounding in a second wrap pass can strand a final letter
                // on its own line. Only compressed columns need soft wrapping.
                // Inline equations still need the final width at creation.
                if (!t.grid.empty() || c.span > 1 || format_ != L"docx" || !c.layout ||
                    std::any_of(c.runs.begin(), c.runs.end(), [](const Run& r) {
                        return (r.flags & (kMath | kDisplayMath | kSuperscript | kSubscript)) != 0;
                    }) ||
                    FAILED(c.layout->SetMaxWidth(cell_width)) ||
                    (cell_width + .01f < natural[c.col] && FAILED(c.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP))) ||
                    (c.alignment && FAILED(c.layout->SetTextAlignment(ParagraphAlignment(c.alignment))))) {
                    c.layout = MakeLayout(factory, c, cell_width);
                }
                DWRITE_TEXT_METRICS m{};
                c.h = 0;
                if (c.layout && SUCCEEDED(c.layout->GetMetrics(&m))) {
                    c.h = m.height + pady * 2.0f;
                    if (c.row_span == 1) t.row_h[c.row] = (std::max)(t.row_h[c.row], c.h);
                }
                if (c.layout && !c.alignment) {
                    const DWRITE_TEXT_ALIGNMENT align = c.arg == L"c" ? DWRITE_TEXT_ALIGNMENT_CENTER
                        : c.arg == L"r" ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING;
                    c.layout->SetTextAlignment(align);
                }
            }
            for (auto& h : t.row_h) if (h <= 0) h = 28.f * s;
            // The other cells determine normal row heights. Only distribute
            // the missing height of a tall merged cell over the rows it spans.
            if (t.vertical) for (int cell : t.cells) {
                const auto& c = blocks_[cell];
                if (c.row_span <= 1) continue;
                float missing = c.h;
                for (int j = 0; j < c.row_span; ++j) missing -= t.row_h[c.row + j];
                if (missing > 0) {
                    const float extra = missing / c.row_span;
                    for (int j = 0; j < c.row_span; ++j) t.row_h[c.row + j] += extra;
                }
            }
            t.PositionRows(blocks_, s);
            for (int cell : t.cells) {
                Block& c = blocks_[cell];
                c.x = t.x + t.col_x[c.col] + padx;
                c.y = t.y + t.row_y[c.row] + pady;
                c.w = t.CellWidth(c) - padx * 2.0f;
                c.box_top = t.y + t.row_y[c.row];
                const int end = c.row + (std::max)(1, c.row_span);
                c.box_bottom = t.y + t.row_y[end - 1] + t.row_h[end - 1];
                c.h = (c.row_span > 1 ? c.box_bottom - c.box_top : t.row_h[c.row]) - pady * 2.0f;
            }
            y += t.h + 16.0f * s;
            prev = &b;
            continue;
        }
        // Space above.
        if (b.word && b.word->before > 0) {
            const float previous = prev && prev->word && prev->word->after >= 0 ?
                prev->word->after / 15.f : prev ? 12.f : 0.f;
            y += (std::max)(0.f, b.word->before / 15.f - previous) * s;
        }
        if (prev) {
            if (b.kind == L'h' && (!b.word || b.word->before < 0)) y += (ToU32(b.arg) <= 2 ? 14.0f : 10.0f) * s;
            else if (b.indent > 0 && prev->indent > 0 && prev->kind == L'p' && b.kind == L'p' && !b.marker.empty() &&
                     !NotebookMarker(b.marker))
                y -= 6.0f * s;  // list items sit closer than paragraphs
        }
        const float picture_room = avail;
        if (frame) {
            avail = frame->Width(avail, s, paper.width, b.word->drawing.width);
            if (textbox) {
                if (!frame->fill.empty()) b.fill = DocumentRgb(frame->fill);
                avail = frame->ContentWidth(avail, s);
            }
            if (floating && frame->wrap != word::Frame::Wrap::Behind) y += frame->top * s / 9525.f;
        } else if (b.word && b.word->drawing.width > 0) {
            avail = (std::min)(avail, (std::max)(1.f, b.word->drawing.width * s / 9525.f));
        }
        const bool reset_measurement = !reuse || b.w != avail;
        b.x = x0;
        b.w = avail;
        if (reset_measurement) {
            b.layout.Reset();
            b.h = 0;
            if (b.word) b.word->line_ends.clear();
        }
        if (b.kind == L'r') {
            if (format_ == L"docx" && b.arg == L"column" && in_columns) {
                b.box_top = b.box_bottom = b.y = y;
                b.h = 0;
                prev = nullptr;
                continue;
            }
            const bool page = (format_ == L"docx" || format_ == L"doc") && b.arg == L"page";
            b.y = y + (page ? 12.0f : 8.0f) * s;
            b.h = (page ? 14.0f : 2.0f) * s;
            b.box_top = b.y; b.box_bottom = b.y + b.h;
            y = b.y + b.h + 18.0f * s;
        } else if (b.image) {
            b.y = y;
            if (b.word && ((b.word->drawing.width > 0 && b.word->drawing.height > 0) ||
                           (b.word->drawing.picture && b.image_aspect > 0))) {
                const auto& shape = b.word->drawing;
                if (shape.picture) {
                    auto& picture = *shape.picture;
                    // Fit after rotation. An upright tall image may fit at full
                    // size even when its unrotated width exceeds the column.
                    const float page_h = paper.BodyHeight(s);
                    float natural_w = shape.width * s / 9525.f, natural_h = shape.height * s / 9525.f;
                    if (frame && frame->pct_width)
                        natural_w = (frame->page_width && paper.width > 0 ? paper.width * s / 15.f : picture_room)
                                  * (frame->pct_width / 100000.f);
                    if (frame && frame->pct_height)
                        natural_h = (frame->page_height && paper.height > 0 ? paper.height * s / 15.f : page_h)
                                  * (frame->pct_height / 100000.f);
                    if (!natural_w || !natural_h) {
                        const float pixels = shape.pixel_aspect > 0 ? shape.pixel_aspect : b.image_aspect;
                        const float ratio = pixels * picture.source_h / picture.source_w;
                        if (!natural_w) natural_w = natural_h > 0 ? natural_h / ratio : picture_room;
                        if (!natural_h) natural_h = natural_w * ratio;
                    }
                    picture.Fit(natural_w, natural_h, picture_room, page_h, b.w, b.h);
                    b.image_aspect = b.h / b.w;
                } else {
                    float aspect = static_cast<float>(shape.height) / shape.width;
                    if (frame && (frame->pct_width || frame->pct_height))
                        aspect = frame->Height(paper.BodyHeight(s), s, paper.height, shape.height) / b.w;
                    if (format_ != L"doc") b.image_aspect = aspect;
                    b.h = (std::min)(b.w * aspect, paper.BodyHeight(s));
                    b.w = b.h / aspect;
                }
                const float free = (std::max)(0.f, body_width - indent - b.w);
                if (b.alignment == 1) b.x += free * .5f;
                else if (b.alignment == 2) b.x += free;
            } else if (b.image_path.empty()) {
                b.w = (std::min)(avail, 360.0f * s);
                b.h = 44.0f * s;
            } else if (b.image_aspect > 0.0f) {
                b.w = avail;
                const bool slide = Presentation() && i == 0;
                float max_height = 520.0f * s;
                if (slide) max_height = (std::max)(160.0f * s, view_.bottom - view_.top - 44.0f * s);
                else if (format_ == L"docx" || format_ == L"doc") {
                    max_height = (std::max)(max_height, avail * 1.5f);
                    // DrawingML extents are in EMUs (914400 per inch).
                    const uint32_t cx = ToU32(b.arg);
                    if (cx) b.w = (std::min)(avail, (std::max)(1.f, cx / 9525.f * s));
                }
                b.h = (std::min)(b.w * b.image_aspect, max_height);
                b.w = b.h / b.image_aspect;
                if (slide || b.alignment == 1) b.x += (avail - b.w) * 0.5f;
                else if (b.alignment == 2) b.x += avail - b.w;
            } else {
                b.w = avail;
                b.h = 160.0f * s;
            }
            b.box_top = b.y; b.box_bottom = b.y + b.h;
            y += b.h + 14.0f * s;
        } else if (b.kind == L'c' && NotebookOutput(b.marker)) {
            // Notebook text output: monospace, no box (mockup .out).
            b.layout = MakeLayout(factory, b, avail);
            DWRITE_TEXT_METRICS m{};
            if (b.layout) b.layout->GetMetrics(&m);
            b.box_top = y;
            b.y = y + 2.0f * s;
            b.h = (std::max)(m.height, 1.0f);
            b.box_bottom = b.y + b.h + 2.0f * s;
            y = b.box_bottom + 12.0f * s;
        } else if (b.kind == L'c' || b.kind == L'x') {
            const float pad = 12.0f * s;
            b.layout = MakeLayout(factory, b, avail - pad * 2.0f);
            DWRITE_TEXT_METRICS m{};
            if (b.layout) b.layout->GetMetrics(&m);
            b.box_top = y;
            b.x = x0 + pad;
            b.y = y + pad * 0.85f;
            b.w = avail - pad * 2.0f;
            b.h = m.height;
            b.box_bottom = b.y + b.h + pad * 0.85f;
            y = b.box_bottom + 14.0f * s;
        } else {
            if (windowed && (b.kind == L'p' || b.kind == L'h')) {
                if (b.h <= 0) {
                    // This only contributes to the offscreen scrollbar extent.
                    const float lines = std::ceil(static_cast<float>(b.text.size()) * 8.f * s / avail);
                    b.h = (std::max)(1.f, lines) * 20.f * s;
                }
            } else {
                b.layout = MakeLayout(factory, b, avail);
                DWRITE_TEXT_METRICS m{};
                if (b.layout) b.layout->GetMetrics(&m);
                b.h = (std::max)(m.height, 1.0f);
            }
            b.y = y;
            b.box_top = b.y; b.box_bottom = b.y + b.h;
            y += b.h;
            if (b.word && b.word->after >= 0) y += (std::max)(b.kind == L'h' ? 8.f : 0.f, b.word->after / 15.f) * s;
            else if (b.kind == L'h') y += (ToU32(b.arg) <= 2 ? 16.0f : 8.0f) * s;  // room for the rule under h1/h2
            else y += 12.0f * s;
        }
        if (textbox) {
            const float top = frame->pad_top * s / 9525.f, bottom = frame->pad_bottom * s / 9525.f;
            const float height = frame->Height(paper.BodyHeight(s), s, paper.height, b.word->drawing.height);
            const float free = (std::max)(0.f, height - top - bottom - b.h);
            b.y += top + frame->vertical * free;
            b.box_bottom += top + free + bottom;
            y += top + free + bottom;
            frame->x = b.x;
            b.x += frame->inset;
        }
        if (floating) {
            const auto& drawing = b.word->drawing;
            using Align = word::Drawing::Align;
            const float room = (std::max)(0.f, body_width - (textbox ? frame->width : b.w));
            float x = drawing.x * s / 9525.f;
            if (drawing.page_x) x -= (std::max)(0, paper.left) * s / 15.f;
            if (b.image && drawing.picture) x += (drawing.picture->placed_w - b.w) * .5f;
            if (drawing.horizontal == Align::Start) x = 0;
            else if (drawing.horizontal == Align::Center) x = room * .5f;
            else if (drawing.horizontal == Align::End) x = room;
            b.x = margin + std::clamp(x, 0.f, room);
            if (frame) {
                frame->x = b.x;
                if (textbox) b.x += frame->inset;
                else frame->width = b.w;
                if (b.word->margin == word::Margin::Body &&
                    flow.Begin(*frame, margin, body_width, s, b.box_bottom)) {
                    y = b.box_top;
                } else {
                    y = (std::max)(y, b.box_bottom + frame->bottom * s / 9525.f);
                }
            }
        }
        prev = &b;
    }
    y = (std::max)(y, flow.bottom);
    if (format_ == L"docx") PaginateWord(y, s, W);
    footer_y_ = -1.0f;
    if (!sections_.empty() && section_ + 1 < SectionCount()) {
        footer_y_ = y + 8.0f * s;
        y += 64.0f * s;
    }
    doc_width_ = W;
    for (const auto& table : tables_) doc_width_ = (std::max)(doc_width_, table.x + table.w);
    doc_height_ = y + 24.0f * s;
    relayout_ = false;
    ClampScroll();
}

// Retain the original block and DirectWrite text offsets. Page bands add
// vertical space only, including when a paragraph crosses several pages.
void MarkdownView::PaginateWord(float& bottom, float s, float width) {
    using word::Margin;
    using word::Variant;
    page_bands_.clear();
    word_bounds_.clear();
    column_rules_.clear();
    if (blocks_.empty()) return;
    const float gap = 14.f * s, pad = 6.f * s;
    float shift = 0, page_top = blocks_.front().box_top;
    word::Paper paper;
    struct Source {
        size_t first = SIZE_MAX, end = 0;
        float height = 0;
    };
    Source headers[3]{}, footers[3]{};
    size_t number = 1;
    bool multiple_columns = false;
    const auto role = [](const Block& b) { return b.word ? b.word->margin : Margin::Body; };
    const auto hard = [](const Block& b) { return b.kind == L'r' && b.arg == L"page"; };
    for (size_t start = 0, end = 0; start < blocks_.size(); start = end) {
        const auto& initial = blocks_[start];
        if (initial.word && initial.word->paper.defined) paper = initial.word->paper;
        end = start + 1;
        while (end < blocks_.size() && !(blocks_[end].word && blocks_[end].word->paper.defined)) ++end;
        const float capacity = paper.BodyHeight(s);
        const float body_width = paper.BodyWidth(width, s);
        const auto columns = paper.TextColumns(body_width, s);
        multiple_columns |= columns.count > 1;
        const float side = (width - body_width) * .5f;
        const float margin = side + std::clamp((paper.left - paper.right) * s / 30.f, -side, side);
        int column = 0;
        float origin_y = -1, deepest = 0, tail = 0, balance = 0;
        bool pending_column = false;
        const auto column_break = [](const Block& b) { return b.kind == L'r' && b.arg == L"column"; };
        if (columns.count > 1) {
            // Balance a short uninterrupted section. Explicit breaks and
            // spanning objects retain the positions chosen by the author.
            size_t first = end, last = end;
            for (size_t j = start; j < end; ++j) {
                const auto& b = blocks_[j];
                if (role(b) != Margin::Body) continue;
                if (b.table >= 0 || b.image || b.kind == L'r' || (b.word && b.word->drawing.frame)) {
                    first = end;
                    break;
                }
                if (first == end) first = j;
                last = j;
            }
            if (first < end && last - first + 1 >= static_cast<size_t>(columns.count))
                balance = (blocks_[last].box_bottom - blocks_[first].box_top) / columns.count;
        }
        const auto finish_columns = [&] {
            if (columns.rule && deepest > origin_y && origin_y >= 0)
                for (int k = 1; k <= column; ++k)
                    column_rules_.push_back({margin + columns.Divider(k), origin_y, deepest});
            pending_column = false;
            origin_y = -1;
            deepest = tail = 0;
            column = 0;
        };
        const auto span_columns = [&] {
            if (origin_y < 0) return;
            // A short last column must not pull the footer or a full-width
            // table up through the preceding, taller columns.
            shift += (std::max)(0.f, deepest - tail);
            finish_columns();
        };
        if (paper.page_number >= 0) number = static_cast<size_t>(paper.page_number);
        for (int k = 0; k < 3; ++k) {
            if (!(paper.flags & (1 << (k * 2)))) headers[k] = {};
            if (!(paper.flags & (2 << (k * 2)))) footers[k] = {};
        }
        for (size_t j = start; j < end;) {
            const auto& b = blocks_[j];
            const auto kind = role(b);
            if (kind == Margin::Body) { ++j; continue; }
            const size_t first = j++;
            while (j < end && role(blocks_[j]) == kind && blocks_[j].word->variant == b.word->variant) ++j;
            const float height = blocks_[j - 1].box_bottom - b.box_top;
            if (height <= 0 || height > capacity * .35f) continue;
            auto& slots = kind == Margin::Header ? headers : footers;
            slots[static_cast<unsigned>(b.word->variant)] = {first, j, height};
        }
        size_t page = 0;
        const auto source = [&](const Source* slots, size_t index) -> const Source& {
            if (!index && (paper.flags & 64)) return slots[static_cast<int>(Variant::First)];
            if ((paper.flags & 128) && !((number + index) & 1)) return slots[static_cast<int>(Variant::Even)];
            return slots[0];
        };
        auto space = [&](const Source& part) { return part.end ? part.height + pad : 0.f; };
        auto add = [&](float y, const Source& part) {
            if (part.end) page_bands_.push_back({y, y + part.height, part.first, part.end});
        };
        auto turn = [&](float at) {
            float y = (std::max)(at, deepest);
            finish_columns();
            const auto& footer = source(footers, page);
            if (footer.end) {
                add(y + pad, footer);
                y += space(footer);
            }
            page_bands_.push_back({y, y + gap});
            page_top = y + gap;
            const auto& header = source(headers, ++page);
            add(page_top, header);
            return page_top + space(header) - at;
        };
        auto limit = [&] { return page_top + capacity - space(source(footers, page)); };
        if (start && paper.start >= 2 && paper.start <= 4 && !hard(blocks_[start - 1]) && !hard(initial)) {
            const float top = initial.box_top + shift;
            page_bands_.push_back({top, top + gap});
            shift += gap;
            page_top = top + gap;
        }
        for (size_t i = start; i < end; ++i) {
            Block& b = blocks_[i];
            if (b.word) {
                b.word->splits.clear();
                b.word->column_slices = false;
            }
            const bool body = role(b) == Margin::Body;
            const bool column_body = columns.count > 1 && body && b.table < 0 && !hard(b);
            if (!column_body) span_columns();
            else if (column_break(b)) {
                if (origin_y < 0) origin_y = b.box_top + shift;
                pending_column = true;
                b.y = b.box_top = b.box_bottom = b.y + shift;
                continue;
            }
            if (hard(b)) {
                // A saved break already supplies the separator. Word stores
                // running margins once, sometimes at the far end of a section.
                if (i > start && role(blocks_[i - 1]) == Margin::Body) {
                    const auto& footer = source(footers, page);
                    add(b.box_top + shift, footer);
                    shift += space(footer);
                }
                b.y += shift;
                b.box_top += shift;
                b.box_bottom += shift;
                page_top = b.box_bottom;
                ++page;
                if (i + 1 < end && role(blocks_[i + 1]) == Margin::Body) {
                    const auto& header = source(headers, page);
                    add(page_top + pad, header);
                    shift += space(header);
                }
                continue;
            }
            if (b.table >= 0) {
                auto& t = tables_[b.table];
                if (t.cells.empty() || t.cells.front() != static_cast<int>(i) || t.row_h.empty()) continue;
                if (body) {
                    const float old_h = t.h;
                    const int first_rows = (std::min)(t.rows, t.header_rows + 1);
                    float minimum = 0;
                    for (int r = 0; r < first_rows; ++r) minimum += t.row_h[r];
                    if (t.y + shift + minimum > limit() && t.y + shift > page_top + pad && minimum < capacity)
                        shift += turn(t.y + shift);
                    const float top = t.y + shift;
                    const auto available = [&](size_t n) {
                        return capacity - space(source(headers, n)) - space(source(footers, n));
                    };
                    const float room = (std::min)(available(page + 1), available(page + 2));
                    t.PositionRows(blocks_, s, limit() - top, room);
                    float extra = 0;
                    size_t split = 0;
                    for (int r = 0; r < t.rows; ++r) {
                        if (split < t.page_starts.size() && r == t.page_starts[split]) {
                            const float at = top + t.row_y[r] + extra - gap - t.header_height;
                            extra += turn(at) - gap;
                            ++split;
                        }
                        t.row_y[r] += extra;
                    }
                    t.y = top;
                    t.h += extra;
                    shift += t.h - old_h;
                } else t.y += shift;
                for (int index : t.cells) {
                    auto& cell = blocks_[index];
                    cell.box_top = t.y + t.row_y[cell.row];
                    cell.y = cell.box_top + pad;
                    const int last = cell.row + (std::max)(cell.row_span, 1) - 1;
                    cell.box_bottom = t.y + t.row_y[last] + t.row_h[last];
                }
                continue;
            }
            float top = b.box_top + shift;
            float height = b.box_bottom - b.box_top;
            float height_delta = 0;
            if (b.word && b.word->drawing.floating) {
                const auto& d = b.word->drawing;
                const float room = (std::max)(0.f, limit() - page_top - height);
                const float origin = d.page_y || d.column_y ? page_top : top;
                float target = origin + d.y * s / 9525.f;
                if (d.page_y) target -= (std::max)(paper.top, 0) * s / 15.f;
                if (b.image && d.picture) target += (d.picture->placed_h - height) * .5f;
                if (d.vertical == word::Drawing::Align::Center) target = origin + room * .5f;
                else if (d.vertical == word::Drawing::Align::End) target = origin + room;
                else if (d.vertical == word::Drawing::Align::Start) target = origin;
                const float move = (std::max)(0.f, (std::min)(page_top + room, target) - top);
                top += move;
                shift += move;
            }
            float keep = height;
            for (size_t k = i; k + 1 < end && k < i + 32 && blocks_[k].word && blocks_[k].word->keep_next; ++k) {
                const auto& next = blocks_[k + 1];
                if (role(next) != Margin::Body || hard(next) || column_break(next)) break;
                keep = RowBottom(next) - b.box_top;
                if (next.table >= 0 || keep > capacity) break;
            }
            if (column_body) {
                if (origin_y < 0) origin_y = top;
                const float need = keep <= capacity ? (std::max)(keep, height) : height;
                const bool another = column + 1 < columns.count;
                const float end_y = balance && another ? (std::min)(limit(), origin_y + balance) : limit();
                if (pending_column || (top > origin_y + pad && top + need > end_y + .5f && need <= capacity)) {
                    if (another && (pending_column || origin_y + need <= limit() + .5f)) {
                        ++column;
                        shift += origin_y - top;
                    } else {
                        shift += turn(top);
                        origin_y = b.box_top + shift;
                    }
                    top = b.box_top + shift;
                    pending_column = false;
                }
                if (columns.grid && !b.image && !b.flow_bottom && (b.kind == L'p' || b.kind == L'h') &&
                    !(b.word && (b.word->drawing.frame || b.word->drawing.floating))) {
                    // Ordinary paragraphs use the exact destination width.
                    // A paragraph spanning unequal columns keeps one shaped
                    // text stream at their shared safe width.
                    if (!b.word) b.word = std::make_shared<word::Properties>();
                    const auto fit = [&](int index) {
                        const float room = (std::max)(40.f * s, columns.Width(index) - (b.x - margin));
                        b.word->measured_column = index;
                        if (std::abs(room - b.w) < .1f) return;
                        const float old = b.h;
                        b.w = room;
                        b.word->line_ends.clear();
                        if (b.layout && factory_) b.layout = MakeLayout(factory_, b, room);
                        DWRITE_TEXT_METRICS m{};
                        if (b.layout && SUCCEEDED(b.layout->GetMetrics(&m))) b.h = (std::max)(1.f, m.height);
                        else b.h = (std::max)(1.f, std::ceil(static_cast<float>(b.text.size()) * 8.f * s / room)) * 20.f * s;
                        height_delta += b.h - old;
                        height += b.h - old;
                        keep += b.h - old;
                        b.box_bottom += b.h - old;
                    };
                    fit(column);
                    if (top + height > limit() + .5f) fit(-1);
                }
            }
            if (body && top + keep > limit() + .5f && keep <= capacity && top > page_top + pad &&
                (keep > height || b.image || (b.word && (b.word->keep_lines || b.word->drawing.frame)))) {
                shift += turn(top);
                top = b.box_top + shift;
            }
            int first_column = column;
            float first_slice_top = top, last_slice_bottom = 0;
            if (body && top + height > limit() + .5f && !b.image && !(b.word && b.word->drawing.frame)) {
                // Cache natural line ends for viewport eviction. Do not shape
                // the rest of a long document just to estimate page positions.
                if (b.layout && (!b.word || b.word->line_ends.empty())) {
                    UINT32 count = 0;
                    b.layout->GetLineMetrics(nullptr, 0, &count);
                    if (count > 1 && count <= 32768) {
                        std::vector<DWRITE_LINE_METRICS> lines(count);
                        if (SUCCEEDED(b.layout->GetLineMetrics(lines.data(), count, &count))) {
                            if (!b.word) b.word = std::make_shared<word::Properties>();
                            float pos = 0;
                            for (const auto& line : lines) b.word->line_ends.push_back(pos += line.height);
                        }
                    }
                }
                if (b.word && !b.word->line_ends.empty()) {
                    const auto& ends = b.word->line_ends;
                    size_t begin = 0;
                    float pushed = 0;
                    while (begin < ends.size() && top + ends.back() + pushed > limit() + .5f) {
                        const auto it = std::upper_bound(ends.begin() + begin, ends.end(), limit() - top - pushed + .5f);
                        size_t cut = static_cast<size_t>(it - ends.begin());
                        if (b.word->widow && ends.size() - cut == 1 && cut > begin) --cut;
                        if (b.word->widow && cut == begin + 1) cut = begin;
                        if (cut == begin && !begin && top > page_top + space(source(headers, page)) + pad) {
                            if (column_body && column + 1 < columns.count && origin_y >= 0 && top > origin_y + pad) {
                                ++column;
                                shift += origin_y - top;
                            } else {
                                shift += turn(top);
                                if (column_body) origin_y = b.box_top + shift;
                            }
                            top = b.box_top + shift;
                            first_slice_top = top;
                            first_column = column;
                            continue;
                        }
                        cut = (std::max)(cut, begin + 1);
                        if (cut >= ends.size()) break;
                        const float offset = ends[cut - 1], at = top + offset + pushed;
                        if (column_body) {
                            b.word->column_slices = true;
                            deepest = (std::max)(deepest, at);
                            last_slice_bottom = (std::max)(last_slice_bottom, at);
                            if (column + 1 < columns.count && origin_y >= 0) {
                                ++column;
                                pushed = origin_y - top - offset;
                            } else {
                                pushed += turn(at);
                                origin_y = top + offset + pushed;
                            }
                            first_slice_top = (std::min)(first_slice_top, top + offset + pushed);
                        } else pushed += turn(at);
                        b.word->splits.push_back({offset, pushed, columns.Offset(column) - columns.Offset(first_column)});
                        begin = cut;
                    }
                } else if (height < capacity && top > page_top + space(source(headers, page)) + pad) {
                    shift += turn(top);
                }
            }
            b.y += shift;
            b.box_top += shift;
            if (b.flow_bottom > 0) b.flow_bottom += shift;
            if (b.word && !b.word->splits.empty()) shift += b.word->splits.back().shift;
            b.box_bottom += shift;
            if (column_body) {
                if (origin_y < 0) origin_y = (std::max)(page_top, b.box_top);
                const bool slices = b.word && b.word->column_slices;
                const float dx = columns.Offset(slices ? first_column : column);
                b.x += dx;
                if (b.word && b.word->drawing.frame) b.word->drawing.frame->x += dx;
                tail = b.box_bottom;
                deepest = (std::max)(deepest, tail);
                if (slices) {
                    b.box_top = (std::min)(b.box_top, first_slice_top);
                    b.box_bottom = (std::max)(b.box_bottom, last_slice_bottom);
                }
            }
            shift += height_delta;
        }
        span_columns();
        number += page + 1;
    }
    bottom += shift;
    if (multiple_columns) {
        // Prefix maxima and suffix minima keep viewport seeks logarithmic
        // without reordering the source blocks used by copy, links and find.
        word_bounds_.resize(blocks_.size());
        float high = 0, low = bottom;
        for (size_t i = 0; i < blocks_.size(); ++i) {
            high = (std::max)(high, RowBottom(blocks_[i]));
            word_bounds_[i].bottom = high;
            const auto j = blocks_.size() - 1 - i;
            low = (std::min)(low, blocks_[j].box_top);
            word_bounds_[j].top = low;
        }
    }
}

float MarkdownView::WordSourceY(float y) const {
    const auto it = std::lower_bound(page_bands_.begin(), page_bands_.end(), y,
        [](const PageBand& a, float pos) { return a.bottom < pos; });
    if (it == page_bands_.end() || it->first == SIZE_MAX || y < it->top) return y;
    return blocks_[it->first].box_top + y - it->top;
}

void MarkdownView::ClampScroll() {
    const float view = view_.bottom - view_.top;
    scroll_ = std::clamp(scroll_, 0.0f, (std::max)(0.0f, doc_height_ - view));
    const float width = view_.right - view_.left;
    const float margin = (std::max)(28.0f * scale_, (width - ContentWidth(width)) * 0.5f);
    scroll_x_ = std::clamp(scroll_x_, 0.0f, (std::max)(0.0f, doc_width_ + margin * 2 - width));
    origin_x_ = view_.left + margin - scroll_x_;
}

// ---------------------------------------------------------------- drawing

void MarkdownView::DrawRanges(ID2D1DeviceContext* dc, const Block& b, float ox, float oy,
                              uint32_t start, uint32_t end, const D2D1_COLOR_F& color) {
    if (!b.layout || end <= start) return;
    const uint32_t bs = b.plain_start, be = b.plain_start + static_cast<uint32_t>(b.text.size());
    const uint32_t a = (std::max)(start, bs), z = (std::min)(end, be);
    if (z <= a) return;
    UINT32 count = 0;
    b.layout->HitTestTextRange(a - bs, z - a, 0, 0, nullptr, 0, &count);
    if (!count) return;
    std::vector<DWRITE_HIT_TEST_METRICS> m(count);
    if (FAILED(b.layout->HitTestTextRange(a - bs, z - a, 0, 0, m.data(), count, &count))) return;
    brush_->SetColor(color);
    for (UINT32 i = 0; i < count; ++i)
        dc->FillRectangle(R(ox + m[i].left, oy + m[i].top, ox + m[i].left + m[i].width,
                            oy + m[i].top + m[i].height), brush_.Get());
}

bool MarkdownView::SidebarVisible(float width) const noexcept {
    return !toc_hidden_ && !toc_.empty() && width >= 640.0f * scale_;
}

bool MarkdownView::Draw(ID2D1DeviceContext* dc, IDWriteFactory2* factory, const D2D1_RECT_F& rect,
                        const Theme& theme, bool dark, float scale, ThumbnailCache* images,
                        uint64_t generation, uint32_t sel_start, uint32_t sel_end,
                        SearchHighlights matches) {
    if (!dc || !parsed_ || !EnsureFormats(factory, scale)) return false;
    scale_ = scale;
    D2D1_RECT_F doc = rect;
    toc_rect_ = {};
    if (SidebarVisible(rect.right - rect.left)) {
        toc_rect_ = R(rect.left, rect.top, rect.left + 190.0f * scale, rect.bottom);
        doc.left = toc_rect_.right;
    }
    const bool repaint = DrawDocument(dc, factory, doc, theme, dark, scale, images, generation,
                                      sel_start, sel_end, matches);
    if (toc_rect_.right > toc_rect_.left) DrawToc(dc, toc_rect_, theme, dark);
    if (!format_.empty() && !CurrentSectionHasContent() && brush_) {
        const std::wstring message = pulse::l10n::Get(pulse::l10n::StringId::PreviewNativeDocumentEmpty);
        const float width = (std::max)(1.0f, doc.right - doc.left - 48.0f * scale);
        const float height = (std::max)(1.0f, doc.bottom - doc.top);
        WrlPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(factory->CreateTextLayout(message.data(), static_cast<UINT32>(message.size()),
                body_.Get(), width, height, &layout))) {
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            brush_->SetColor(WithAlpha(theme.text, 0.7f));
            dc->PushAxisAlignedClip(doc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            dc->DrawTextLayout(D2D1::Point2F(doc.left + 24.0f * scale, doc.top), layout.Get(), brush_.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            dc->PopAxisAlignedClip();
        }
    }
    return repaint;
}

bool MarkdownView::PaintBlocks(ID2D1DeviceContext* dc, const Theme& theme, bool dark, ThumbnailCache* images,
                               uint64_t generation, uint32_t sel_start, uint32_t sel_end, SearchHighlights matches,
                               size_t first, size_t end, float oy, float top_doc, float bottom_doc) {
    bool repaint = false;
    const auto rect = view_;
    const auto s = scale_;
    auto* factory = factory_;
    auto first_visible = blocks_.begin() + first;
    auto last_visible = blocks_.begin() + end;
    const D2D1_COLOR_F subtle = WithAlpha(theme.text, dark ? 0.07f : 0.05f);
    const D2D1_COLOR_F line = WithAlpha(theme.text, dark ? 0.16f : 0.14f);
    const D2D1_COLOR_F selection_color = WithAlpha(theme.accent, dark ? 0.40f : 0.28f);

    auto first_quote = first_visible;
    if (first_quote != last_visible && first_quote->table >= 0) {
        const auto& cells = tables_[first_quote->table].cells;
        if (!cells.empty()) first_quote = blocks_.begin() + cells.front();
    }

    // Quote bars: one per level across consecutive blocks inside the quote.
    for (int level = 1; level <= 8; ++level) {
        float run_top = -1.0f, run_bottom = 0.0f;
        auto flush = [&] {
            if (run_top < 0.0f) return;
            const float bx = origin_x_ + (level - 1) * 18.0f * s;
            brush_->SetColor(WithAlpha(theme.text, dark ? 0.28f : 0.22f));
            dc->FillRectangle(R(bx, oy + run_top - 2.0f * s, bx + 3.0f * s, oy + run_bottom + 2.0f * s), brush_.Get());
            run_top = -1.0f;
        };
        bool any = false;
        for (auto it = first_quote; it != last_visible; ++it) {
            const Block& b = *it;
            if (b.table >= 0 && (tables_[b.table].cells.empty() || &blocks_[tables_[b.table].cells[0]] != &b)) continue;
            const float top = b.table >= 0 ? tables_[b.table].y : b.box_top;
            const float bottom = b.table >= 0 ? tables_[b.table].y + tables_[b.table].h : b.box_bottom;
            if (b.quote >= level && !(b.word && b.word->drawing.floating)) {
                any = true;
                if (run_top < 0.0f) run_top = top;
                run_bottom = bottom;
            } else {
                flush();
            }
        }
        flush();
        if (!any) break;
    }

    for (const Table& t : tables_) {
        if (t.y > bottom_doc || t.y + t.h < top_doc || t.cells.empty() ||
            static_cast<size_t>(t.cells.front()) >= end || static_cast<size_t>(t.cells.back()) < first) continue;
        const float tx = origin_x_ + t.x, ty = oy + t.y;
        if (t.rows > 0 && !t.row_h.empty() && blocks_[t.cells[0]].header) {
            brush_->SetColor(subtle);
            dc->FillRectangle(R(tx, ty, tx + t.w, ty + t.row_h[0]), brush_.Get());
        }
        for (int index : t.cells) {
            const auto& cell = blocks_[index];
            if (!cell.row_span || cell.fill == UINT32_MAX || cell.box_bottom < top_doc || cell.box_top > bottom_doc)
                continue;
            const float x = tx + t.col_x[cell.col], y = ty + t.row_y[cell.row];
            brush_->SetColor(HexColor(cell.fill));
            dc->FillRectangle(R(x, y, x + t.CellWidth(cell), oy + cell.box_bottom), brush_.Get());
        }
        brush_->SetColor(line);
        for (int r = 0; r <= t.rows; ++r) {
            if (t.vertical && r && r < t.rows) continue;
            const float yy = ty + (r < t.rows ? t.row_y[r] : t.h);
            dc->FillRectangle(R(tx, yy, tx + t.w, yy + 1.0f), brush_.Get());
        }
        for (int c = 0; c <= t.columns; ++c) {
            if (t.merged && c && c < t.columns) continue;
            const float xx = tx + (c < t.columns ? t.col_x[c] : t.w);
            float start_y = ty;
            for (int row : t.page_starts) {
                const float end_y = ty + t.row_y[row - 1] + t.row_h[row - 1];
                if (end_y >= rect.top && start_y < rect.bottom)
                    dc->FillRectangle(R(xx, start_y, xx + 1.f, end_y), brush_.Get());
                start_y = ty + t.row_y[row];
            }
            dc->FillRectangle(R(xx, start_y, xx + 1.0f, ty + t.h), brush_.Get());
        }
        if (t.merged || t.vertical) {
            for (int index : t.cells) {
                const auto& cell = blocks_[index];
                if (!cell.row_span || cell.box_bottom < top_doc || cell.box_top > bottom_doc) continue;
                const float xx = tx + t.col_x[cell.col];
                const float yy = oy + cell.box_top;
                if (t.merged && cell.col)
                    dc->FillRectangle(R(xx, yy, xx + 1.0f, oy + cell.box_bottom), brush_.Get());
                if (t.vertical && cell.row)
                    dc->FillRectangle(R(xx, yy, xx + t.CellWidth(cell), yy + 1.0f), brush_.Get());
            }
        }
        // Repeat the original layouts at page boundaries without creating
        // extra searchable text, records, or copies of the DirectWrite runs.
        for (int row : t.page_starts) {
            const float start = ty + t.row_y[row - 1] + t.row_h[row - 1];
            const float header_y = ty + t.row_y[row] - t.header_height;
            if (start > rect.bottom) break;
            if (ty + t.row_y[row] < rect.top) continue;
            if (t.header_height <= 0) continue;
            for (int i : t.cells) {
                const auto& cell = blocks_[i];
                if (cell.row >= t.header_rows) break;
                if (!cell.row_span) continue;
                const float left = tx + t.col_x[cell.col];
                const float top = header_y + t.row_y[cell.row];
                const float bottom = header_y + (cell.box_bottom - t.y);
                if (top > rect.bottom || bottom < rect.top) continue;
                const auto bounds = R(left, top, left + t.CellWidth(cell), bottom);
                brush_->SetColor(cell.fill == UINT32_MAX ? subtle : HexColor(cell.fill));
                dc->FillRectangle(bounds, brush_.Get());
                brush_->SetColor(line);
                dc->DrawRectangle(bounds, brush_.Get(), 1.f);
                if (!cell.layout) continue;
                const float bx = origin_x_ + cell.x, by = header_y + (cell.y - t.y);
                for (const auto& run : cell.runs) {
                    if (run.highlight == UINT32_MAX || !run.length) continue;
                    const auto offset = cell.plain_start + run.start;
                    DrawRanges(dc, cell, bx, by, offset, offset + run.length, HexColor(run.highlight));
                }
                for (const auto& hit : matches.Intersecting(cell.plain_start, uint64_t{cell.plain_start} + cell.text.size()))
                    DrawRanges(dc, cell, bx, by, hit.start, hit.start + hit.length,
                               hit.current ? HexColor(0xF59E0B, .75f) : HexColor(0xFACC15, dark ? .35f : .45f));
                DrawRanges(dc, cell, bx, by, sel_start, sel_end, selection_color);
                brush_->SetColor(cell.fill == UINT32_MAX ? theme.text :
                                 HexColor(DocumentInk(UINT32_MAX, cell.fill, dark)));
                DrawMathTextLayout(dc, cell.layout.Get(), D2D1::Point2F(bx, by), brush_.Get());
            }
        }
    }

    const auto paint_text = [&](const Block& b, float bx, float by, bool first_slice, bool last_slice) {
        if (b.fill != UINT32_MAX && b.table < 0 && !(b.word && b.word->drawing.frame)) {
            brush_->SetColor(HexColor(b.fill));
            dc->FillRectangle(R(bx, by, bx + b.w, by + b.h), brush_.Get());
        }
        // Inline code chips and character highlights share text hit testing.
        for (const Run& run : b.runs) {
            if (run.highlight != UINT32_MAX && run.length) {
                const uint32_t start = b.plain_start + run.start;
                DrawRanges(dc, b, bx, by, start, start + run.length, HexColor(run.highlight));
            }
            if (!(run.flags & kCode) || !run.length) continue;
            UINT32 count = 0;
            b.layout->HitTestTextRange(run.start, run.length, 0, 0, nullptr, 0, &count);
            if (!count) continue;
            std::vector<DWRITE_HIT_TEST_METRICS> m(count);
            if (FAILED(b.layout->HitTestTextRange(run.start, run.length, 0, 0, m.data(), count, &count))) continue;
            brush_->SetColor(WithAlpha(theme.text, dark ? 0.12f : 0.08f));
            for (UINT32 k = 0; k < count; ++k)
                dc->FillRoundedRectangle(D2D1::RoundedRect(R(bx + m[k].left - 3.0f * s, by + m[k].top + 1.0f * s,
                    bx + m[k].left + m[k].width + 3.0f * s, by + m[k].top + m[k].height - 1.0f * s), 3.0f * s, 3.0f * s),
                    brush_.Get());
        }
        for (const Highlight h : matches.Intersecting(b.plain_start, uint64_t{b.plain_start} + b.text.size()))
            DrawRanges(dc, b, bx, by, h.start, h.start + h.length,
                       h.current ? HexColor(0xF59E0B, 0.75f) : HexColor(0xFACC15, dark ? 0.35f : 0.45f));
        DrawRanges(dc, b, bx, by, sel_start, sel_end, selection_color);
        brush_->SetColor(b.fill != UINT32_MAX ? HexColor(DocumentInk(UINT32_MAX, b.fill, dark)) :
                         b.quote > 0 && !(b.word && b.word->drawing.floating) ? theme.text_secondary : theme.text);
        const bool has_inline = std::any_of(b.runs.begin(), b.runs.end(), [](const Run& run) {
            return (run.flags & (kMath | kDisplayMath | kSuperscript | kSubscript)) != 0;
        });
        if (has_inline) DrawMathTextLayout(dc, b.layout.Get(), D2D1::Point2F(bx, by), brush_.Get());
        else dc->DrawTextLayout(D2D1::Point2F(bx, by), b.layout.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
        if (last_slice && b.kind == L'h' && ToU32(b.arg) <= 2) {
            brush_->SetColor(line);
            dc->FillRectangle(R(bx, by + b.h + 6.0f * s, bx + b.w, by + b.h + 7.0f * s), brush_.Get());
        }
        // List marker in the gutter left of the first line.
        if (first_slice && !b.marker.empty() && b.table < 0 && !NotebookMarker(b.marker)) {
            DWRITE_LINE_METRICS lm{};
            UINT32 lines = 0;
            b.layout->GetLineMetrics(&lm, 1, &lines);
            const float lh = lm.height > 0 ? lm.height : 20.0f * s;
            if (b.marker[0] == L't') {
                const float box = 14.0f * s;
                const float cx = bx - 20.0f * s, cy = by + lh * 0.5f;
                const D2D1_RECT_F r = R(cx - box * 0.5f, cy - box * 0.5f, cx + box * 0.5f, cy + box * 0.5f);
                const bool checked = b.marker == L"t1";
                if (checked) {
                    brush_->SetColor(theme.accent);
                    dc->FillRoundedRectangle(D2D1::RoundedRect(r, 3.0f * s, 3.0f * s), brush_.Get());
                    brush_->SetColor(D2D1::ColorF(0xFFFFFF));
                    dc->DrawLine({cx - 4.0f * s, cy}, {cx - 1.2f * s, cy + 3.0f * s}, brush_.Get(), 1.6f * s);
                    dc->DrawLine({cx - 1.2f * s, cy + 3.0f * s}, {cx + 4.2f * s, cy - 3.2f * s}, brush_.Get(), 1.6f * s);
                } else {
                    brush_->SetColor(theme.text_secondary);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(R(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f),
                                                               3.0f * s, 3.0f * s), brush_.Get(), 1.2f * s);
                }
            } else {
                std::wstring mark;
                if (b.marker[0] == L'o') mark = b.marker.substr(1) + L".";
                else {
                    const int level = b.indent - gutter_;
                    mark = level <= 1 ? L"\x2022" : level == 2 ? L"\x25E6" : L"\x25AA";
                }
                brush_->SetColor(theme.text_secondary);
                dc->DrawTextW(mark.data(), static_cast<UINT32>(mark.size()), marker_.Get(),
                              R(bx - 40.0f * s, by, bx - 8.0f * s, by + lh), brush_.Get());
            }
        }
    };

    for (auto it = first_visible; it != last_visible; ++it) {
        Block& b = *it;
        if (!b.row_span || b.box_bottom < top_doc || b.box_top > bottom_doc) continue;
        const float bx = origin_x_ + b.x, by = oy + b.y;
        // Notebook In [n]: / Out[n]: label, right-aligned in the gutter.
        if (NotebookMarker(b.marker) && b.marker.size() > 1 && label_ && (b.kind == L'c' || b.image)) {
            float lh = 20.0f * s;
            if (b.layout && !b.image) {
                DWRITE_LINE_METRICS lm{};
                UINT32 lines = 0;
                b.layout->GetLineMetrics(&lm, 1, &lines);
                if (lm.height > 0) lh = lm.height;
            }
            const float right = origin_x_ + b.indent * 26.0f * s + b.quote * 18.0f * s - 10.0f * s;
            const std::wstring label = b.marker.substr(1);
            brush_->SetColor(WithAlpha(theme.text, 0.5f));
            dc->DrawTextW(label.data(), static_cast<UINT32>(label.size()), label_.Get(),
                          R(right - 64.0f * s, by, right, by + lh), brush_.Get());
        }
        if (b.kind == L'c' && NotebookOutput(b.marker)) {
            // no box
        } else if (b.kind == L'c' || b.kind == L'x') {
            brush_->SetColor(subtle);
            const float left = origin_x_ + b.indent * 26.0f * s + b.quote * 18.0f * s;
            dc->FillRoundedRectangle(D2D1::RoundedRect(R(left, oy + b.box_top, left + b.w + 24.0f * s,
                                                         oy + b.box_bottom), 6.0f * s, 6.0f * s), brush_.Get());
        } else if (b.kind == L'r') {
            if ((format_ == L"docx" || format_ == L"doc") && b.arg == L"page") {
                brush_->SetColor(subtle);
                dc->FillRectangle(R(rect.left, by, rect.right, by + b.h), brush_.Get());
                brush_->SetColor(line);
                dc->FillRectangle(R(rect.left, by, rect.right, by + 1.f), brush_.Get());
                dc->FillRectangle(R(rect.left, by + b.h - 1.f, rect.right, by + b.h), brush_.Get());
                continue;
            }
            brush_->SetColor(line);
            dc->FillRectangle(R(bx, by, bx + b.w, by + b.h), brush_.Get());
            continue;
        } else if (b.image) {
            if (!b.image_metadata_ready && !b.runs.empty()) {
                const auto info = image_metadata_.Lookup(b.runs[0].target, base_dir_, notify_);
                if (info.ready) {
                    b.image_metadata_ready = true;
                    b.image_path = info.path;
                    b.image_attrs = info.attrs;
                    b.image_size = info.size;
                    b.image_modified = info.modified;
                    if (!info.path.empty()) { relayout_ = true; repaint = true; }
                }
            }
            const D2D1_RECT_F box = R(bx, by, bx + b.w, by + b.h);
            bool drawn = false;
            if (!b.image_path.empty() && images) {
                const auto* picture = b.word ? b.word->drawing.picture.get() : nullptr;
                const bool word_extent = (format_ == L"doc" || format_ == L"docx") && b.word &&
                    ((b.word->drawing.width > 0 && b.word->drawing.height > 0) || (picture && picture->placed_w > 0));
                // Word's author-specified aspect and the bitmap pixel aspect
                // differ for both cropped and non-uniformly scaled images.
                float& pixel_aspect = word_extent && format_ == L"docx" ? b.word->drawing.pixel_aspect : b.image_aspect;
                float extent = (std::max)(b.w, b.h);
                if (picture)
                    extent = (std::min)(static_cast<float>(ipc::kPreviewMaxPixelSize),
                                        (std::max)(extent, picture->DecodeEdge()));
                const bool slide = Presentation() && &b == &blocks_.front() &&
                                   section_ >= 0 && section_ < SectionCount();
                // Hold the previous bitmap at its own tier across a resize or
                // refinement. A different bucket would enqueue the same PNG again.
                const uint32_t pixels = slide
                    ? (std::max)(preview::kSlideBaseEdge, sections_[section_].loaded_edge)
                    : ipc::BucketPreviewPixelSize(static_cast<uint32_t>(extent));
                uint32_t src_w = 0, src_h = 0, dec_w = 0, dec_h = 0;
                D2D1_RECT_F dest = pixel_aspect > 0.0f ? box : R(bx, by, bx + 1.0f, by + 1.0f);
                auto draw_image = [&](const std::wstring& path, DWORD attrs, uint64_t modified, uint64_t bytes,
                                      uint32_t edge) {
                    return images->Draw(dc, dest, path, attrs, edge,
                    generation, modified, bytes, pixel_aspect > 0.0f ? 1.0f : 0.0f,
                    nullptr, nullptr, nullptr, false, nullptr, nullptr, nullptr, nullptr, nullptr, 0,
                    nullptr, nullptr, nullptr, &dec_w, &dec_h, &src_w, &src_h,
                    nullptr, nullptr, false, nullptr, nullptr, nullptr, image_session_);
                };
                PreviewDrawResult r = PreviewDrawResult::Pending;
                if (slide) {
                    auto& sec = sections_[section_];
                    if (!sec.pending_canvas.empty()) {
                        const auto info = image_metadata_.Lookup(sec.pending_canvas, base_dir_, notify_);
                        if (info.ready) {
                            if (!info.path.empty())
                                r = draw_image(info.path, info.attrs, info.modified, info.size, sec.refinement_edge);
                            if (r == PreviewDrawResult::Bitmap) {
                                sec.loaded_edge = sec.refinement_edge;
                                auto& saved = all_blocks_[sec.begin];
                                b.runs[0].target = saved.runs[0].target = sec.pending_canvas;
                                b.image_path = info.path; b.image_attrs = info.attrs;
                                b.image_modified = info.modified; b.image_size = info.size;
                                saved.image_metadata_ready = false;
                                saved.image_path.clear();
                            }
                            if (info.path.empty() || r != PreviewDrawResult::Pending) sec.pending_canvas.clear();
                        }
                    }
                }
                if (word_extent) {
                    if (pixel_aspect <= 0) {
                        // Probe the cached bitmap invisibly once, so the first
                        // visible frame already has the document's aspect.
                        r = draw_image(b.image_path, b.image_attrs, b.image_modified, b.image_size, pixels);
                        if (r == PreviewDrawResult::Bitmap && dec_w && dec_h)
                            pixel_aspect = static_cast<float>(dec_h) / dec_w;
                    }
                    if (pixel_aspect > 0) {
                        const word::PictureMapping mapping(dc, box, pixel_aspect, picture);
                        dest = mapping.destination;
                        r = dest.right > 0 ? draw_image(b.image_path, b.image_attrs, b.image_modified, b.image_size, pixels)
                                           : PreviewDrawResult::Failed;
                        if (r == PreviewDrawResult::Bitmap && dec_w && dec_h) {
                            const float ratio = static_cast<float>(dec_h) / dec_w;
                            repaint |= pixel_aspect != ratio;
                            pixel_aspect = ratio;
                        }
                    }
                } else if (r != PreviewDrawResult::Bitmap)
                    r = draw_image(b.image_path, b.image_attrs, b.image_modified, b.image_size, pixels);
                if (!src_w || !src_h) { src_w = dec_w; src_h = dec_h; }
                if (r == PreviewDrawResult::Bitmap && src_w && src_h) {
                    if (b.image_aspect <= 0.0f) {
                        b.image_aspect = static_cast<float>(src_h) / static_cast<float>(src_w);
                        relayout_ = true;
                        repaint = true;
                        if (slide) {
                            // The first, transparent probe just uploaded this bitmap.
                            // Paint it now. Subsequent text needs the new slide height.
                            const float available = ContentWidth(rect.right - rect.left);
                            const float limit = (std::max)(160.f * s, rect.bottom - rect.top - 44.f * s);
                            b.h = (std::min)(available * b.image_aspect, limit);
                            b.w = b.h / b.image_aspect;
                            b.x = (available - b.w) * .5f;
                            b.box_bottom = b.y + b.h;
                            dest = R(origin_x_ + b.x, by, origin_x_ + b.x + b.w, by + b.h);
                            draw_image(b.image_path, b.image_attrs, b.image_modified, b.image_size,
                                       (std::max)(pixels, sections_[section_].loaded_edge));
                            break;
                        }
                    }
                    drawn = b.image_aspect > 0.0f;
                }
            }
            if (!drawn) {
                brush_->SetColor(subtle);
                dc->FillRoundedRectangle(D2D1::RoundedRect(box, 6.0f * s, 6.0f * s), brush_.Get());
                std::wstring label = L"\xD83D\xDDBC  " + b.text;
                if (b.image_metadata_ready && b.image_path.empty())
                    label += pulse::l10n::Get(pulse::l10n::StringId::RemoteOrMissingImageNotLoaded).c_str();
                WrlPtr<IDWriteTextLayout> tl;
                factory->CreateTextLayout(label.data(), static_cast<UINT32>(label.size()), body_.Get(),
                                          (std::max)(1.0f, b.w - 24.0f * s), b.h, &tl);
                if (tl) {
                    tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    brush_->SetColor(theme.text_secondary);
                    dc->DrawTextLayout(D2D1::Point2F(bx + 12.0f * s, by), tl.Get(), brush_.Get(),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
            DrawRanges(dc, b, bx, by, sel_start, sel_end, selection_color);
            continue;
        }
        if (!b.layout) continue;
        if (b.word && b.word->drawing.frame && b.table < 0) {
            const auto& f = *b.word->drawing.frame;
            const auto stroke = DocumentRgb(f.stroke);
            const auto frame_box = R(bx - f.inset, oy + b.box_top, bx - f.inset + f.width, oy + b.box_bottom);
            office::DrawShape(dc, brush_.Get(), office::Shape(f.kind) ? std::wstring_view(f.kind) : L"rect",
                              frame_box, 0, std::clamp(f.stroke_width / 9525.f, .25f, 64.f) * s,
                              b.fill == UINT32_MAX ? D2D1_COLOR_F{} : HexColor(b.fill),
                              stroke == UINT32_MAX || !f.stroke_width ? D2D1_COLOR_F{} : HexColor(stroke));
            if (!f.lines.empty()) {
                for (const auto& slice : f.lines) {
                    if (by + slice.bottom < rect.top || by + slice.top > rect.bottom) continue;
                    dc->PushAxisAlignedClip(R(rect.left, by + slice.top, rect.right, by + slice.bottom),
                                            D2D1_ANTIALIAS_MODE_ALIASED);
                    paint_text(b, bx + slice.dx, by, slice.top == 0, slice.bottom >= b.h);
                    dc->PopAxisAlignedClip();
                }
                continue;
            }
        }
        if (!b.word || b.word->splits.empty()) {
            paint_text(b, bx, by, true, true);
        } else {
            // Paint the same shaped layout in page slices. Its clusters,
            // inline objects, links and selection offsets remain untouched.
            const auto& parts = b.word->splits;
            float offset = 0, shift = 0, dx = 0;
            for (size_t n = 0; n <= parts.size(); ++n) {
                const bool last = n == parts.size();
                const float bottom = last ? b.h : parts[n].offset;
                const float y = by + shift;
                if (y + offset > rect.bottom && !b.word->column_slices) break;
                if (y + offset <= rect.bottom && y + bottom >= rect.top) {
                    dc->PushAxisAlignedClip(R(rect.left, y + offset, rect.right, y + bottom + (last ? 8.f * s : 0)),
                                            D2D1_ANTIALIAS_MODE_ALIASED);
                    paint_text(b, bx + dx, y, n == 0, last);
                    dc->PopAxisAlignedClip();
                }
                if (!last) {
                    offset = bottom;
                    shift = parts[n].shift;
                    dx = parts[n].dx;
                }
            }
        }
    }

    return repaint;
}

bool MarkdownView::DrawDocument(ID2D1DeviceContext* dc, IDWriteFactory2* factory, const D2D1_RECT_F& rect,
                                const Theme& theme, bool dark, float scale, ThumbnailCache* images,
                                uint64_t generation, uint32_t sel_start, uint32_t sel_end,
                                SearchHighlights matches) {
    if (rect.left != view_.left || rect.top != view_.top || rect.right != view_.right ||
        rect.bottom != view_.bottom || scale != layout_scale_) EndScrollbarDrag();
    if (Presentation() && rect.bottom - rect.top != view_.bottom - view_.top) relayout_ = true;
    view_ = rect;
    footer_rect_ = {};
    scale_ = scale;
    EnsureBrushes(dc, dark);
    if (!brush_) return false;
    const float width = rect.right - rect.left;
    if (relayout_ || std::abs(width - layout_width_) > 0.5f || scale != layout_scale_ || dark != layout_dark_) {
        Layout(factory, width, scale);
        layout_width_ = width;
        layout_scale_ = scale;
        layout_dark_ = dark;
    }
    if (pending_body_anchor_ && pending_body_anchor_ < blocks_.size()) {
        scroll_ += blocks_[pending_body_anchor_].box_top - previous_body_top_;
        pending_body_anchor_ = 0;
    }
    if (pending_block_ >= 0 || pending_end_ || pending_reveal_) {
        if (pending_end_) scroll_ = doc_height_;
        else if (pending_block_ > 0 && pending_block_ < static_cast<int>(blocks_.size()))
            scroll_ = BlockTop(pending_block_) - 16.0f * scale;
        else if (pending_block_ == 0) scroll_ = 0.0f;
        pending_block_ = -1;
        pending_end_ = false;
        ClampScroll();
        if (pending_reveal_) { pending_reveal_ = false; Reveal(pending_offset_); }
    }
    ClampScroll();
    PrepareWordViewport();
    const float s = scale;
    const float W = ContentWidth(width);
    origin_x_ = rect.left + (std::max)(28.0f * s, (width - W) * 0.5f) - scroll_x_;
    const float oy = rect.top - scroll_;
    const float top_doc = scroll_ - 40.0f * s, bottom_doc = scroll_ + (rect.bottom - rect.top) + 40.0f * s;
    bool repaint = false;
    const D2D1_COLOR_F subtle = WithAlpha(theme.text, dark ? 0.07f : 0.05f);
    const D2D1_COLOR_F line = WithAlpha(theme.text, dark ? 0.16f : 0.14f);

    dc->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // Word lays out blocks in document order, with a common vertical
    // interval for all cells in a row. Seek straight to the visible rows.
    auto first_visible = blocks_.begin(), last_visible = blocks_.end();
    if (WindowWordLayout()) {
        if (!word_bounds_.empty()) {
            const auto first = std::lower_bound(word_bounds_.begin(), word_bounds_.end(), top_doc,
                [](const WordBound& b, float y) { return b.bottom < y; });
            const auto last = std::upper_bound(first, word_bounds_.end(), bottom_doc,
                [](float y, const WordBound& b) { return y < b.top; });
            first_visible += first - word_bounds_.begin();
            last_visible = blocks_.begin() + (last - word_bounds_.begin());
        } else {
            first_visible = std::lower_bound(blocks_.begin(), blocks_.end(), top_doc,
                [this](const Block& b, float y) { return RowBottom(b) < y; });
            last_visible = std::upper_bound(first_visible, blocks_.end(), bottom_doc,
                [](float y, const Block& b) { return y < b.box_top; });
        }
        // A preceding anchor may still paint text in a visible continuation.
        if (first_visible != last_visible && first_visible->table >= 0) {
            const auto& t = tables_[first_visible->table];
            if (t.vertical && !t.cells.empty()) first_visible = blocks_.begin() + t.cells.front();
        }
    }
    for (const auto& rule : column_rules_) {
        if (rule.bottom < top_doc || rule.top > bottom_doc) continue;
        brush_->SetColor(line);
        dc->DrawLine(D2D1::Point2F(origin_x_ + rule.x, oy + rule.top),
                     D2D1::Point2F(origin_x_ + rule.x, oy + rule.bottom), brush_.Get(), (std::max)(1.f, s));
    }
    repaint |= PaintBlocks(dc, theme, dark, images, generation, sel_start, sel_end, matches,
                           first_visible - blocks_.begin(), last_visible - blocks_.begin(), oy, top_doc, bottom_doc);
    const auto begin = std::lower_bound(page_bands_.begin(), page_bands_.end(), top_doc,
        [](const PageBand& a, float pos) { return a.bottom < pos; });
    for (auto band = begin; band != page_bands_.end() && band->top <= bottom_doc; ++band) {
        const auto area = R(rect.left, oy + band->top, rect.right, oy + band->bottom);
        if (band->first == SIZE_MAX) {
            brush_->SetColor(subtle);
            dc->FillRectangle(area, brush_.Get());
            brush_->SetColor(line);
            dc->FillRectangle(R(rect.left, area.top, rect.right, area.top + 1.f), brush_.Get());
            dc->FillRectangle(R(rect.left, area.bottom - 1.f, rect.right, area.bottom), brush_.Get());
        } else {
            const float source = blocks_[band->first].box_top;
            dc->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_ALIASED);
            repaint |= PaintBlocks(dc, theme, dark, images, generation, sel_start, sel_end, matches,
                                   band->first, band->end, oy + band->top - source, source,
                                   source + band->bottom - band->top);
            dc->PopAxisAlignedClip();
        }
    }

    // Next chapter: a rule and a centred link under the last block.
    if (footer_y_ >= 0.0f && section_ + 1 < SectionCount() && factory && link_brush_ &&
        !(relayout_ && Presentation())) {
        const float fy = oy + footer_y_;
        brush_->SetColor(line);
        dc->FillRectangle(R(origin_x_, fy, origin_x_ + W, fy + 1.0f * s), brush_.Get());
        std::wstring label = pulse::l10n::Get(Presentation()
            ? pulse::l10n::StringId::PreviewNextSlide : pulse::l10n::StringId::NextChapter).c_str();
        const std::wstring& name = sections_[section_ + 1].name;
        if (!name.empty()) label += L"  ·  " + name.substr(0, 60);
        label += L"  ›";
        WrlPtr<IDWriteTextLayout> text;
        if (SUCCEEDED(factory->CreateTextLayout(label.data(), static_cast<UINT32>(label.size()), body_.Get(),
                                                W, 30.0f * s, &text)) && text) {
            text->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TEXT_METRICS m{};
            text->GetMetrics(&m);
            const float tw = (std::min)(m.width, W);
            const float tx = origin_x_ + (W - tw) * 0.5f, ty = fy + 20.0f * s;
            dc->DrawTextLayout(D2D1::Point2F(tx, ty), text.Get(), link_brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            footer_rect_ = R(tx - 12.0f * s, ty - 8.0f * s, tx + tw + 12.0f * s, ty + m.height + 8.0f * s);
        }
    }

    // Drawing and input share geometry; the hit lane is wider than the ink.
    for (bool horizontal : {false, true}) {
        const auto bar = Scrollbar(horizontal);
        if (bar.maximum <= 0.0f) continue;
        const int axis = horizontal ? 2 : 1;
        const float alpha = scrollbar_drag_ == axis ? 0.45f : scrollbar_hover_ == axis ? 0.36f : 0.25f;
        brush_->SetColor(WithAlpha(theme.text, alpha));
        dc->FillRoundedRectangle(D2D1::RoundedRect(bar.thumb, 2.0f * s, 2.0f * s), brush_.Get());
    }
    dc->PopAxisAlignedClip();
    return repaint;
}

// ---------------------------------------------------------------- input

MarkdownView::ScrollbarGeometry MarkdownView::Scrollbar(bool horizontal) const {
    ScrollbarGeometry bar;
    if (!parsed_ || relayout_) return bar;
    const float width = view_.right - view_.left, height = view_.bottom - view_.top;
    if (width <= 0.0f || height <= 0.0f) return bar;
    const float margin = (std::max)(28.0f * scale_, (width - ContentWidth(width)) * 0.5f);
    const float extent_x = doc_width_ + margin * 2.0f;
    const float viewport = horizontal ? width : height;
    const float extent = horizontal ? extent_x : doc_height_;
    if (extent <= viewport + 1.0f) return bar;
    const bool other = horizontal ? doc_height_ > height + 1.0f : extent_x > width + 1.0f;
    const float start = (horizontal ? view_.left : view_.top) + 4.0f * scale_;
    const float track = (std::max)(0.0f, viewport - (other ? 18.0f : 8.0f) * scale_);
    const float thumb = (std::min)(track, (std::max)(24.0f * scale_, track * viewport / extent));
    bar.maximum = extent - viewport;
    bar.travel = track - thumb;
    const float position = horizontal ? scroll_x_ : scroll_;
    const float offset = start + bar.travel * std::clamp(position / bar.maximum, 0.0f, 1.0f);
    // Keep the painted thumb clear of Quick Look's outer 3 DIP resize edge.
    if (horizontal) {
        bar.hit = R(start, (std::max)(view_.top, view_.bottom - 14.0f * scale_), start + track, view_.bottom);
        bar.thumb = R(offset, view_.bottom - 9.0f * scale_, offset + thumb, view_.bottom - 5.0f * scale_);
    } else {
        bar.hit = R((std::max)(view_.left, view_.right - 14.0f * scale_), start, view_.right, start + track);
        bar.thumb = R(view_.right - 9.0f * scale_, offset, view_.right - 5.0f * scale_, offset + thumb);
    }
    return bar;
}

bool MarkdownView::OverScrollbar(float x, float y) const {
    for (bool horizontal : {false, true}) {
        const auto bar = Scrollbar(horizontal);
        if (bar.maximum > 0.0f && x >= bar.hit.left && x < bar.hit.right &&
            y >= bar.hit.top && y < bar.hit.bottom) return true;
    }
    return false;
}

bool MarkdownView::ScrollbarHover(float x, float y) {
    int hit = 0;
    for (bool horizontal : {false, true}) {
        const auto bar = Scrollbar(horizontal);
        if (bar.maximum > 0.0f && x >= bar.hit.left && x < bar.hit.right &&
            y >= bar.hit.top && y < bar.hit.bottom) {
            hit = horizontal ? 2 : 1;
            break;
        }
    }
    if (hit == scrollbar_hover_) return false;
    scrollbar_hover_ = hit;
    return true;
}

bool MarkdownView::Leave() {
    if (scrollbar_hover_ == 0) return false;
    scrollbar_hover_ = 0;
    return true;
}

bool MarkdownView::ScrollbarMouseDown(float x, float y) {
    EndScrollbarDrag();
    for (bool horizontal : {false, true}) {
        const auto bar = Scrollbar(horizontal);
        if (bar.maximum <= 0.0f || x < bar.hit.left || x >= bar.hit.right ||
            y < bar.hit.top || y >= bar.hit.bottom) continue;
        const float point = horizontal ? x : y;
        const float start = horizontal ? bar.thumb.left : bar.thumb.top;
        const float end = horizontal ? bar.thumb.right : bar.thumb.bottom;
        float& position = horizontal ? scroll_x_ : scroll_;
        if (point >= start && point < end && bar.travel > 0.0f) {
            scrollbar_drag_ = horizontal ? 2 : 1;
            scrollbar_press_ = point;
            scrollbar_start_ = position;
        } else {
            const float viewport = horizontal ? view_.right - view_.left : view_.bottom - view_.top;
            position += (point < start ? -1.0f : 1.0f) * viewport * 0.9f;
            ClampScroll();
        }
        return true;
    }
    return false;
}

bool MarkdownView::ScrollbarMouseMove(float x, float y) {
    if (!DraggingScrollbar()) return false;
    const bool horizontal = scrollbar_drag_ == 2;
    const auto bar = Scrollbar(horizontal);
    if (bar.travel <= 0.0f) { EndScrollbarDrag(); return false; }
    float& position = horizontal ? scroll_x_ : scroll_;
    const float before = position;
    position = scrollbar_start_ + ((horizontal ? x : y) - scrollbar_press_) * bar.maximum / bar.travel;
    ClampScroll();
    return before != position;
}

bool MarkdownView::Scroll(float wheel_steps) {
    const float before = scroll_;
    scroll_ -= wheel_steps * 56.0f * scale_;
    ClampScroll();
    return scroll_ != before;
}

bool MarkdownView::ScrollHorizontal(float wheel_steps) {
    const float before = scroll_x_;
    scroll_x_ -= wheel_steps * 56.0f * scale_;
    ClampScroll();
    return before != scroll_x_;
}

bool MarkdownView::Key(UINT vk) {
    if (vk == VK_LEFT || vk == VK_RIGHT) return ScrollHorizontal(vk == VK_LEFT ? 1.0f : -1.0f);
    const float view = view_.bottom - view_.top;
    const float before = scroll_;
    if (!sections_.empty() && !relayout_) {
        const float end = (std::max)(0.0f, doc_height_ - view);
        if (vk == VK_NEXT && scroll_ >= end - 0.5f && section_ + 1 < SectionCount()) return ShowSection(section_ + 1);
        if (vk == VK_PRIOR && scroll_ <= 0.5f && section_ > 0) return ShowSection(section_ - 1, 0, true);
    }
    switch (vk) {
    case VK_PRIOR: scroll_ -= view * 0.9f; break;
    case VK_NEXT: scroll_ += view * 0.9f; break;
    case VK_HOME: scroll_ = 0.0f; break;
    case VK_END: scroll_ = doc_height_; break;
    case VK_UP: scroll_ -= 40.0f * scale_; break;
    case VK_DOWN: scroll_ += 40.0f * scale_; break;
    default: return false;
    }
    ClampScroll();
    return scroll_ != before;
}

int MarkdownView::BlockAt(float x, float& doc_y) const {
    doc_y = WordSourceY(doc_y);
    // Repeated headers use the same character offsets and links as the
    // original row. Translate the pointer before testing the text layout.
    for (const auto& t : tables_) {
        if (t.header_height <= 0 || doc_y < t.y || doc_y >= t.y + t.h ||
            x < origin_x_ + t.x || x > origin_x_ + t.x + t.w) continue;
        const auto it = std::upper_bound(t.page_starts.begin(), t.page_starts.end(), doc_y - t.y,
            [&](float y, int row) { return y < t.row_y[row]; });
        if (it != t.page_starts.end()) {
            const auto shift = t.row_y[*it] - t.header_height;
            if (doc_y >= t.y + shift) doc_y -= shift;
        }
        break;
    }
    int best = -1;
    float best_distance = 1.0e9f;
    for (size_t i = 0; i < blocks_.size(); ++i) {
        const Block& b = blocks_[i];
        if (!b.row_span || (b.table >= 0 && b.box_bottom <= b.box_top)) continue;
        if (b.kind == L'r' && b.arg == L"column" && !b.h) continue;
        const float top = b.table >= 0 ? b.box_top : b.y;
        const float bottom = b.table >= 0 || (b.word && !b.word->splits.empty()) ? b.box_bottom : b.y + b.h;
        float dy = doc_y < top ? top - doc_y : doc_y > bottom ? doc_y - bottom : 0.0f;
        if (b.word && b.word->column_slices) {
            dy = b.word->LocalPoint(x - origin_x_ - b.x, doc_y - b.y, b.w, b.h).distance;
        } else if (b.word && b.word->drawing.floating && b.word->drawing.frame) {
            const auto& f = *b.word->drawing.frame;
            const float left = origin_x_ + f.x, right = left + f.width;
            dy += x < left ? left - x : x > right ? x - right : 0.0f;
        } else if (b.table >= 0) {
            const auto& t = tables_[b.table];
            const float left = origin_x_ + t.x + t.col_x[b.col], right = left + t.CellWidth(b);
            dy += x < left ? left - x : x > right ? x - right : 0.0f;
        } else if (!word_bounds_.empty()) {
            const float left = origin_x_ + b.x, right = left + b.w;
            dy += x < left ? left - x : x > right ? x - right : 0.f;
        }
        if (dy < best_distance) { best_distance = dy; best = static_cast<int>(i); }
        if (dy == 0.0f && b.table < 0) break;
    }
    return best;
}

bool MarkdownView::HitTest(float x, float y, uint32_t& offset) const {
    if (!parsed_ || blocks_.empty()) return false;
    float doc_y = y - view_.top + scroll_;
    const int index = BlockAt(x, doc_y);
    if (index < 0) return false;
    const Block& b = blocks_[index];
    offset = b.plain_start;
    if (!b.layout) {
        if (doc_y > b.y + b.h * 0.5f) offset += static_cast<uint32_t>(b.text.size());
        return true;
    }
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    const float tx = x - origin_x_ - b.x, ty = doc_y - b.y;
    const auto point = b.word ? b.word->LocalPoint(tx, ty, b.w, b.h) : word::Properties::Point{tx, ty, 0};
    if (FAILED(b.layout->HitTestPoint(point.x, point.y, &trailing, &inside, &m))) return true;
    const uint32_t trailing_length = m.length;
    offset += (std::min)(m.textPosition + (trailing ? trailing_length : 0u), static_cast<uint32_t>(b.text.size()));
    return true;
}

std::wstring MarkdownView::LinkAt(float x, float y) const {
    if (!parsed_) return {};
    float doc_y = y - view_.top + scroll_;
    const int index = BlockAt(x, doc_y);
    if (index < 0) return {};
    const Block& b = blocks_[index];
    if (!b.layout || doc_y < b.box_top || doc_y > b.box_bottom) return {};
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    const float tx = x - origin_x_ - b.x, ty = doc_y - b.y;
    const auto point = b.word ? b.word->LocalPoint(tx, ty, b.w, b.h) : word::Properties::Point{tx, ty, 0};
    if (point.distance > 0 || FAILED(b.layout->HitTestPoint(point.x, point.y, &trailing, &inside, &m)) || !inside)
        return {};
    for (const Run& run : b.runs)
        if ((run.flags & kLink) && m.textPosition >= run.start && m.textPosition < run.start + run.length)
            return run.target;
    return {};
}

bool MarkdownView::CurrentSectionHasContent() const noexcept {
    for (const auto& block : blocks_) {
        if (block.image) return true;
        for (const wchar_t c : block.text)
            if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n' && c != 0x3000) return true;
    }
    return false;
}

void MarkdownView::Reveal(uint32_t offset) {
    if (WindowWordLayout() && relayout_) {
        pending_reveal_ = true;
        pending_offset_ = offset;
        return;
    }
    if (!sections_.empty()) {
        // The offset may sit in another chapter: show it, reveal after layout.
        size_t lo = 0, hi = all_blocks_.size();
        while (hi - lo > 1) {
            const size_t mid = (lo + hi) / 2;
            if (all_blocks_[mid].plain_start <= offset) lo = mid; else hi = mid;
        }
        int target = section_;
        for (size_t i = 0; i < sections_.size(); ++i)
            if (lo >= sections_[i].begin && lo < sections_[i].end) { target = static_cast<int>(i); break; }
        if (target != section_ || relayout_) {
            if (target != section_) ShowSection(target);
            pending_block_ = -1;
            pending_reveal_ = true;
            pending_offset_ = offset;
            return;
        }
    }
    if (blocks_.empty()) return;
    const auto next = std::upper_bound(blocks_.begin(), blocks_.end(), offset,
        [](uint32_t pos, const Block& b) { return pos < b.plain_start; });
    const size_t index = next == blocks_.begin() ? 0 : static_cast<size_t>(next - blocks_.begin() - 1);
    PrepareWordViewport(index);
    const Block& b = blocks_[index];
    float y = b.y, h = (std::max)(b.h, 20.0f * scale_);
    float x = b.x, hit_width = 1.0f;
    if (b.layout) {
        FLOAT px = 0, py = 0;
        DWRITE_HIT_TEST_METRICS m{};
        const uint32_t local = (std::min)(offset - b.plain_start, static_cast<uint32_t>(b.text.size()));
        if (SUCCEEDED(b.layout->HitTestTextPosition(local, FALSE, &px, &py, &m))) {
            y = b.y + (b.word ? b.word->TextY(py) : py);
            h = m.height;
            x += px + (b.word ? b.word->TextX(py) : 0.f);
            hit_width = m.width;
        }
    }
    // A table lookup must expose the cell, not merely the first matched glyph.
    // Oversized cells still use the caret range so their text remains traversable.
    if (b.table >= 0 && b.w <= view_.right - view_.left - 40.0f * scale_) {
        x = b.x;
        hit_width = b.w;
    }
    const float left = origin_x_ + x, right = left + hit_width;
    if (left < view_.left + 20.0f * scale_) scroll_x_ -= view_.left + 20.0f * scale_ - left;
    else if (right > view_.right - 20.0f * scale_) scroll_x_ += right - view_.right + 20.0f * scale_;
    const float view = view_.bottom - view_.top;
    if (y < scroll_ + 20.0f * scale_) scroll_ = y - 40.0f * scale_;
    else if (y + h > scroll_ + view - 20.0f * scale_) scroll_ = y + h - view + 60.0f * scale_;
    ClampScroll();
}

// ---------------------------------------------------------------- chapters

float MarkdownView::BlockTop(int index) const {
    if (index < 0 || index >= static_cast<int>(blocks_.size())) return 0.0f;
    const Block& b = blocks_[index];
    return b.table >= 0 && b.table < static_cast<int>(tables_.size()) ? tables_[b.table].y : b.box_top;
}

int MarkdownView::ActiveTocEntry() const {
    int best = -1;
    const float top = scroll_ + 32.0f * scale_;
    for (size_t i = 0; i < toc_.size(); ++i) {
        const TocEntry& e = toc_[i];
        if (e.section < section_) best = static_cast<int>(i);
        else if (e.section == section_ &&
                 (e.block <= 0 || relayout_ || e.block >= static_cast<int>(blocks_.size()) || BlockTop(e.block) <= top))
            best = static_cast<int>(i);
    }
    return best;
}

void MarkdownView::ClampTocScroll() {
    const float content = 24.0f * scale_ + static_cast<float>(toc_.size()) * 26.0f * scale_;
    const float view = toc_rect_.bottom - toc_rect_.top;
    toc_scroll_ = std::clamp(toc_scroll_, 0.0f, (std::max)(0.0f, content - view));
}

int MarkdownView::TocRowAt(float x, float y) const {
    if (toc_rect_.right <= toc_rect_.left || x < toc_rect_.left || x >= toc_rect_.right ||
        y < toc_rect_.top || y >= toc_rect_.bottom)
        return -1;
    const float at = y - toc_rect_.top - 12.0f * scale_ + toc_scroll_;
    if (at < 0.0f) return -1;
    const size_t row = static_cast<size_t>(at / (26.0f * scale_));
    return row < toc_.size() ? static_cast<int>(row) : -1;
}

void MarkdownView::DrawToc(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, const Theme& theme, bool dark) {
    if (!brush_ || !toc_format_ || !factory_) return;
    const float s = scale_;
    const float row_h = 26.0f * s;
    brush_->SetColor(ThemePackColorOr("surfaceSheet", dark, dark ? D2D1::ColorF(0x1C1C1C) : D2D1::ColorF(0xEEEEEE)));
    dc->FillRectangle(rect, brush_.Get());
    brush_->SetColor(ThemePackColorOr("strokeDivider", dark, dark ? D2D1::ColorF(0x333333) : D2D1::ColorF(0xDDDDDD)));
    dc->FillRectangle(R(rect.right - 1.0f * s, rect.top, rect.right, rect.bottom), brush_.Get());
    const int active = ActiveTocEntry();
    if (toc_follow_ && active >= 0) {
        const float y = 12.0f * s + active * row_h;
        const float view = rect.bottom - rect.top;
        if (y < toc_scroll_ + row_h) toc_scroll_ = y - row_h * 2.0f;
        else if (y + row_h > toc_scroll_ + view - row_h) toc_scroll_ = y + row_h * 3.0f - view;
        toc_follow_ = false;
    }
    ClampTocScroll();
    dc->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    float y = rect.top + 12.0f * s - toc_scroll_;
    for (size_t i = 0; i < toc_.size(); ++i, y += row_h) {
        if (y + row_h < rect.top) continue;
        if (y > rect.bottom) break;
        const TocEntry& e = toc_[i];
        const bool on = static_cast<int>(i) == active;
        const D2D1_RECT_F row = R(rect.left + 8.0f * s, y, rect.right - 9.0f * s, y + row_h);
        if (on) {
            brush_->SetColor(dark ? D2D1::ColorF(0xFFFFFF, 0.08f) : D2D1::ColorF(0xFFFFFF));
            dc->FillRoundedRectangle(D2D1::RoundedRect(row, 5.0f * s, 5.0f * s), brush_.Get());
        }
        const float pad = (10.0f + 14.0f * static_cast<float>((std::min)(e.level, 4))) * s;
        IDWriteTextFormat* format = e.level > 0 && toc_sub_format_ ? toc_sub_format_.Get() : toc_format_.Get();
        const float width = (std::max)(1.0f, row.right - row.left - pad - 8.0f * s);
        WrlPtr<IDWriteTextLayout> text;
        if (FAILED(factory_->CreateTextLayout(e.title.data(), static_cast<UINT32>(e.title.size()), format,
                                              width, row_h, &text)) || !text)
            continue;
        if (on) text->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, {0, static_cast<UINT32>(e.title.size())});
        brush_->SetColor(WithAlpha(theme.text, on ? 1.0f : 0.8f));
        dc->DrawTextLayout(D2D1::Point2F(row.left + pad, y), text.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    dc->PopAxisAlignedClip();
}

bool MarkdownView::Click(float x, float y) {
    if (!parsed_) return false;
    if (toc_rect_.right > toc_rect_.left && x >= toc_rect_.left && x < toc_rect_.right &&
        y >= toc_rect_.top && y < toc_rect_.bottom) {
        const int row = TocRowAt(x, y);
        if (row >= 0) {
            if (sections_.empty()) pending_block_ = toc_[row].block;
            else ShowSection(toc_[row].section, toc_[row].block);
            toc_follow_ = false;  // the clicked row is already in view
        }
        return true;
    }
    if (footer_rect_.right > footer_rect_.left && x >= footer_rect_.left && x < footer_rect_.right &&
        y >= footer_rect_.top && y < footer_rect_.bottom) {
        ShowSection(section_ + 1);
        return true;
    }
    return false;
}

bool MarkdownView::IsClickable(float x, float y) const {
    if (TocRowAt(x, y) >= 0) return true;
    return footer_rect_.right > footer_rect_.left && x >= footer_rect_.left && x < footer_rect_.right &&
           y >= footer_rect_.top && y < footer_rect_.bottom;
}

bool MarkdownView::ScrollAt(float x, float y, float wheel_steps) {
    if (toc_rect_.right > toc_rect_.left && x >= toc_rect_.left && x < toc_rect_.right &&
        y >= toc_rect_.top && y < toc_rect_.bottom) {
        const float before = toc_scroll_;
        toc_scroll_ -= wheel_steps * 78.0f * scale_;
        ClampTocScroll();
        return toc_scroll_ != before;
    }
    const bool moved = Scroll(wheel_steps);
    if (moved || sections_.empty() || relayout_) {
        overscroll_ = 0.0f;
        return moved;
    }
    // Already at the end of the chapter and still wheeling down.
    if (wheel_steps < 0.0f && section_ + 1 < SectionCount()) {
        overscroll_ -= wheel_steps;
        if (overscroll_ >= 4.0f) return ShowSection(section_ + 1);
    } else {
        overscroll_ = 0.0f;
    }
    return false;
}

} // namespace pulse::ui
