#include "office_ooxml.h"
#include "document_office_phases.h"
#include "office_snippet_match.h"
#include "document_protocol.h"

#include <msopc.h>
#include <xmllite.h>
#include <wrl/client.h>

#include <algorithm>
#include <limits>
#include <new>
#include <string_view>
#include <vector>

namespace pulse::index {
namespace {

using Microsoft::WRL::ComPtr;
constexpr ULONGLONG kMaxBytes = 64ull * 1024 * 1024;
constexpr size_t kMaxChars = 8u * 1024 * 1024;
constexpr HRESULT kInvalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
constexpr HRESULT kLimit = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);

enum class Kind { Word, Slide, PptComments, Shared, Sheet, Workbook, XComments };
struct Part { ComPtr<IOpcPart> value; Kind kind; bool main = false; };

// XmlLite only needs a sequential stream. Count actual bytes as well as checking
// the part's declared size, so oversized compressed content cannot bypass limits.
class BudgetStream final : public ISequentialStream {
public:
    BudgetStream(IStream* source, ULONGLONG& remaining, DocumentReadMetrics& metrics)
        : source_(source), remaining_(remaining), metrics_(metrics) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != IID_IUnknown && iid != IID_ISequentialStream) return E_NOINTERFACE;
        *result = static_cast<ISequentialStream*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --refs_;
        if (!refs) delete this;
        return refs;
    }
    void OnlyBuffered(ULONGLONG declared) noexcept { buffered_only_ = true; declared_ = declared; }
    void AllowEofProbe() noexcept { may_probe_ = true; }
    bool DeniedRefill() const noexcept { return denied_refill_; }
    HRESULT STDMETHODCALLTYPE Read(void* data, ULONG count, ULONG* read) override {
        if (read) *read = 0;
        if (!count) return S_OK;
        if (buffered_only_) {
            if (observed_eof_) return S_FALSE;
            // OPC may return S_OK on its final positive short read. Only at
            // a closed root, after that short read filled the declared part,
            // test its actual EOF once. Neither the short count nor Stat proves
            // EOF: a returned byte or failure keeps the original partial hit.
            if (may_probe_ && short_ok_ && consumed_ == declared_) {
                may_probe_ = false;
                BYTE byte = 0;
                ULONG actual = 0;
                DocumentMetricScope timing(metrics_.stream_read_us);
                ++metrics_.stream_reads;
                const HRESULT hr = source_->Read(&byte, 1, &actual);
                metrics_.stream_bytes += actual;
                if (SUCCEEDED(hr) && !actual) { observed_eof_ = true; return S_FALSE; }
            }
            denied_refill_ = true;
            return E_PENDING; // Never refill the parser during a suffix proof.
        }
        DocumentMetricScope timing(metrics_.stream_read_us);
        ++metrics_.stream_reads;
        if (!remaining_) {
            BYTE probe = 0;
            ULONG actual = 0;
            const HRESULT hr = source_->Read(&probe, 1, &actual);
            return actual ? kLimit : hr;
        }
        const ULONG allowed = static_cast<ULONG>((std::min)(remaining_, static_cast<ULONGLONG>(count)));
        ULONG actual = 0;
        const HRESULT hr = source_->Read(data, allowed, &actual);
        consumed_ += actual;
        short_ok_ = hr == S_OK && actual && actual < allowed;
        // S_OK with a positive short count alone is not an EOF certificate.
        observed_eof_ = (hr == S_FALSE && actual < allowed) || (SUCCEEDED(hr) && actual == 0);
        metrics_.stream_bytes += actual;
        if (actual > remaining_) return kLimit;
        remaining_ -= actual;
        if (read) *read = actual;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
private:
    ULONGLONG consumed_ = 0, declared_ = 0;
    bool may_probe_ = false, short_ok_ = false;
    bool observed_eof_ = false, buffered_only_ = false, denied_refill_ = false;
    ULONG refs_ = 1;
    ComPtr<IStream> source_;
    ULONGLONG& remaining_;
    DocumentReadMetrics& metrics_;
};

bool Append(std::wstring& dest, std::wstring_view text) {
    if (text.size() > kMaxChars - dest.size()) return false;
    dest.append(text);
    return true;
}

bool Separator(std::wstring& dest) {
    return dest.empty() || dest.back() == L'\n' || Append(dest, L"\n");
}

enum class Family { Other, Word, Drawing, Sheet, Presentation };

Family ParseFamily(std::wstring_view uri) {
    // Namespace URIs are compared in full; neither a prefix nor the local name identifies a searchable element.
    if (uri == L"http://schemas.openxmlformats.org/wordprocessingml/2006/main" ||
        uri == L"http://purl.oclc.org/ooxml/wordprocessingml/main") return Family::Word;
    if (uri == L"http://schemas.openxmlformats.org/spreadsheetml/2006/main" ||
        uri == L"http://purl.oclc.org/ooxml/spreadsheetml/main") return Family::Sheet;
    if (uri == L"http://schemas.openxmlformats.org/drawingml/2006/main" ||
        uri == L"http://purl.oclc.org/ooxml/drawingml/main") return Family::Drawing;
    if (uri == L"http://schemas.openxmlformats.org/presentationml/2006/main" ||
        uri == L"http://purl.oclc.org/ooxml/presentationml/main") return Family::Presentation;
    return Family::Other;
}

// XmlLite owns its names until the next Read. Retain only the actions needed
// by text and end nodes, not a string copy of every element name.
enum class Tag { Other, WordText, DrawingText, Paragraph, Break, Phonetic, SharedItem,
                 Cell, SheetName, Value, SheetText, Comment, PresentationText };

Tag ParseTag(Family family, std::wstring_view name) {
    switch (family) {
    case Family::Word:
        if (name == L"t") return Tag::WordText;
        if (name == L"p") return Tag::Paragraph;
        if (name == L"tab" || name == L"br" || name == L"cr") return Tag::Break;
        break;
    case Family::Drawing:
        if (name == L"t") return Tag::DrawingText;
        if (name == L"p") return Tag::Paragraph;
        if (name == L"br") return Tag::Break;
        break;
    case Family::Sheet:
        if (name == L"c") return Tag::Cell;
        if (name == L"v") return Tag::Value;
        if (name == L"t") return Tag::SheetText;
        if (name == L"rPh") return Tag::Phonetic;
        if (name == L"si") return Tag::SharedItem;
        if (name == L"sheet") return Tag::SheetName;
        if (name == L"comment") return Tag::Comment;
        break;
    case Family::Presentation:
        if (name == L"text") return Tag::PresentationText;
        break;
    case Family::Other: break;
    }
    return Tag::Other;
}

std::wstring Attribute(IXmlReader* reader, const wchar_t* name) {
    std::wstring result;
    if (reader->MoveToAttributeByName(name, nullptr) == S_OK) {
        const wchar_t* text = nullptr;
        UINT length = 0;
        if (SUCCEEDED(reader->GetValue(&text, &length))) result.assign(text, length);
        reader->MoveToElement();
    }
    return result;
}

bool Classify(std::wstring_view type, Part& part) {
    constexpr std::wstring_view prefix = L"application/vnd.openxmlformats-officedocument.";
    // Macro-enabled packages use Microsoft MIME types for the main part.
    // Read only their XML text. VBA payloads are never opened.
    constexpr std::wstring_view macro = L"application/vnd.ms-";
    if (type.starts_with(macro)) {
        type.remove_prefix(macro.size());
        if (type == L"word.document.macroEnabled.main+xml" ||
            type == L"word.template.macroEnabledTemplate.main+xml") part.kind = Kind::Word;
        else if (type == L"excel.sheet.macroEnabled.main+xml" ||
                 type == L"excel.template.macroEnabled.main+xml") part.kind = Kind::Workbook;
        else if (type == L"powerpoint.presentation.macroEnabled.main+xml" ||
                 type == L"powerpoint.template.macroEnabled.main+xml" ||
                 type == L"powerpoint.slideshow.macroEnabled.main+xml") part.kind = Kind::Slide;
        else return false;
        part.main = true;
        return true;
    }
    if (!type.starts_with(prefix)) return false;
    type.remove_prefix(prefix.size());
    if (type == L"wordprocessingml.document.main+xml" || type == L"wordprocessingml.template.main+xml") {
        part.kind = Kind::Word; part.main = true;
    }
    else if (type == L"wordprocessingml.header+xml" || type == L"wordprocessingml.footer+xml" ||
             type == L"wordprocessingml.comments+xml" || type == L"wordprocessingml.footnotes+xml" ||
             type == L"wordprocessingml.endnotes+xml") part.kind = Kind::Word;
    else if (type == L"presentationml.presentation.main+xml" || type == L"presentationml.template.main+xml" ||
             type == L"presentationml.slideshow.main+xml") { part.kind = Kind::Slide; part.main = true; }
    else if (type == L"presentationml.slide+xml" || type == L"presentationml.notesSlide+xml") part.kind = Kind::Slide;
    else if (type == L"presentationml.comments+xml") part.kind = Kind::PptComments;
    else if (type == L"spreadsheetml.sheet.main+xml" || type == L"spreadsheetml.template.main+xml") {
        part.kind = Kind::Workbook; part.main = true;
    }
    else if (type == L"spreadsheetml.worksheet+xml") part.kind = Kind::Sheet;
    else if (type == L"spreadsheetml.sharedStrings+xml") part.kind = Kind::Shared;
    else if (type == L"spreadsheetml.comments+xml") part.kind = Kind::XComments;
    else return false;
    return true;
}

// The normal snippet would return at the current XmlLite node. Only inspect
// already buffered closing nodes, without changing output or opening another
// part. Require the same parser EOF as exhaustive extraction, not an estimate
// from the part size. If the parser needs more source bytes, abandon the proof.
bool BufferedWordEnd(IXmlReader* reader, BudgetStream& stream, XmlNodeType node,
                     const std::vector<Tag>& stack, std::wstring_view output, ULONGLONG declared) {
    if (output.empty() || output.back() != L'\n' || stack.size() > 8) return false;
    stream.OnlyBuffered(declared);
    size_t depth = stack.size();
    for (unsigned i = 0; i < 8; ++i) {
        if (node == XmlNodeType_EndElement && depth && stack[depth - 1] == Tag::Other) --depth;
        else if (node != XmlNodeType_Whitespace || depth) return false;
        if (!depth) stream.AllowEofProbe();
        const HRESULT next = reader->Read(&node);
        if (next != S_OK) return next == S_FALSE && !depth && !stream.DeniedRefill();
    }
    return false;
}

HRESULT ReadPart(const Part& part, ULONGLONG& remaining, std::vector<std::wstring>& shared,
                 size_t& shared_chars, std::wstring& output, OfficeSnippetMatch& match, DocumentReadMetrics& metrics,
                 bool certify_last_word) {
    DocumentMetricScope timing(metrics.parts_inclusive_us);
    DocumentMetricScope opening(metrics.part_open_us);
    ComPtr<IStream> source;
    HRESULT hr = part.value->GetContentStream(&source);
    if (FAILED(hr)) return hr;
    STATSTG stat{};
    if (FAILED(hr = source->Stat(&stat, STATFLAG_NONAME))) return hr;
    if (stat.cbSize.QuadPart > remaining) return kLimit;
    ComPtr<BudgetStream> budget;
    budget.Attach(new (std::nothrow) BudgetStream(source.Get(), remaining, metrics));
    if (!budget) return E_OUTOFMEMORY;
    opening.Finish();
    ComPtr<IXmlReader> reader;
    if (FAILED(hr = CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(reader.GetAddressOf()), nullptr))) return hr;
    if (FAILED(hr = reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit))) return hr;
    if (FAILED(hr = reader->SetProperty(XmlReaderProperty_MaxElementDepth, 128))) return hr;
    if (FAILED(hr = reader->SetInput(budget.Get()))) return hr;

    std::vector<Tag> stack;
    std::wstring cell, cell_type, item;
    bool root_seen = false;
    bool in_cell = false;
    bool in_item = false;
    unsigned phonetic_depth = 0;
    auto end_element = [&](Tag tag) -> HRESULT {
        if (tag == Tag::Phonetic) --phonetic_depth;
        if (part.kind == Kind::Shared && tag == Tag::SharedItem) {
            if (shared.size() >= 1024 * 1024 || item.size() > kMaxChars - shared_chars) return kLimit;
            shared_chars += item.size();
            shared.push_back(std::move(item));
            item.clear();
            in_item = false;
        }
        if (part.kind == Kind::Sheet && tag == Tag::Cell) {
            if (cell_type == L"s") {
                if (cell.empty()) return kInvalid;
                size_t index = 0;
                for (const wchar_t ch : cell) {
                    if (ch < L'0' || ch > L'9' || index > ((std::numeric_limits<size_t>::max)() - 9) / 10) return kInvalid;
                    index = index * 10 + static_cast<size_t>(ch - L'0');
                }
                if (index >= shared.size()) return kInvalid;
                if (!Append(output, shared[index])) return kLimit;
            } else if (!Append(output, cell)) return kLimit;
            if (!Separator(output)) return kLimit;
            in_cell = false;
        }
        if (tag == Tag::Paragraph ||
            (part.kind == Kind::PptComments && tag == Tag::PresentationText) ||
            (part.kind == Kind::XComments && tag == Tag::Comment)) {
            if (!Separator(output)) return kLimit;
        }
        return S_OK;
    };

    size_t checked_size = output.size();
    XmlNodeType node{};
    while ((hr = reader->Read(&node)) == S_OK) {
        if (output.size() != checked_size) {
            checked_size = output.size();
            if (match.SnippetReady(output)) {
                if (certify_last_word && stat.cbSize.QuadPart <= 16 * 1024 &&
                    BufferedWordEnd(reader.Get(), *budget.Get(), node, stack, output, stat.cbSize.QuadPart)) return S_OK;
                return S_FALSE;
            }
        }
        if (node == XmlNodeType_Element) {
            const wchar_t* name = nullptr;
            const wchar_t* ns = nullptr;
            UINT name_length = 0, ns_length = 0;
            if (FAILED(hr = reader->GetLocalName(&name, &name_length))) return hr;
            if (FAILED(hr = reader->GetNamespaceUri(&ns, &ns_length))) return hr;
            const std::wstring_view local_name(name, name_length);
            const Family family = ParseFamily({ns, ns_length});
            const Tag tag = ParseTag(family, local_name);
            if (!root_seen) {
                root_seen = true;
                const bool valid = part.kind == Kind::Word ? family == Family::Word :
                    (part.kind == Kind::Slide || part.kind == Kind::PptComments) ? family == Family::Presentation : family == Family::Sheet;
                if (!valid) return kInvalid;
                if (part.main && !((part.kind == Kind::Word && local_name == L"document") ||
                    (part.kind == Kind::Slide && local_name == L"presentation") ||
                    (part.kind == Kind::Workbook && local_name == L"workbook"))) return kInvalid;
            }
            if (tag == Tag::Phonetic) ++phonetic_depth;
            if (part.kind == Kind::Shared && tag == Tag::SharedItem) {
                if (in_item) return kInvalid;
                item.clear();
                in_item = true;
            }
            if (part.kind == Kind::Sheet && tag == Tag::Cell) {
                if (in_cell) return kInvalid;
                in_cell = true;
                cell.clear();
                cell_type = Attribute(reader.Get(), L"t");
            }
            if (part.kind == Kind::Workbook && tag == Tag::SheetName) {
                if (!Append(output, Attribute(reader.Get(), L"name")) || !Separator(output)) return kLimit;
            }
            if (tag == Tag::Break) {
                if (!Append(output, L"\n")) return kLimit;
            }
            if (reader->IsEmptyElement()) {
                if (FAILED(hr = end_element(tag))) return hr;
            } else stack.push_back(tag);
        } else if (node == XmlNodeType_EndElement) {
            if (stack.empty()) return kInvalid;
            if (FAILED(hr = end_element(stack.back()))) return hr;
            stack.pop_back();
        } else if (node == XmlNodeType_Text || node == XmlNodeType_CDATA || node == XmlNodeType_Whitespace) {
            if (stack.empty()) continue;
            const Tag tag = stack.back();
            const wchar_t* value = nullptr;
            UINT length = 0;
            if (FAILED(hr = reader->GetValue(&value, &length))) return hr;
            const std::wstring_view text(value, length);
            if (part.kind == Kind::Shared && in_item && !phonetic_depth && tag == Tag::SheetText) {
                if (!Append(item, text)) return kLimit;
            } else if (part.kind == Kind::Sheet && in_cell && !phonetic_depth &&
                       (tag == Tag::Value || (cell_type == L"inlineStr" && tag == Tag::SheetText))) {
                if (!Append(cell, text)) return kLimit;
            } else if ((part.kind == Kind::Word && tag == Tag::WordText) ||
                       (part.kind == Kind::Slide && tag == Tag::DrawingText) ||
                       (part.kind == Kind::PptComments && tag == Tag::PresentationText) ||
                       (part.kind == Kind::XComments && !phonetic_depth && tag == Tag::SheetText)) {
                if (!Append(output, text)) return kLimit;
            }
        }
    }
    if (FAILED(hr)) return hr;
    if (!root_seen || !stack.empty() || in_cell || in_item) return kInvalid;
    return Separator(output) ? S_OK : kLimit;
}

HRESULT Extract(const std::wstring& path, std::wstring& output, OfficeSnippetMatch& match, DocumentReadMetrics& metrics, bool& complete, bool certify) {
    DocumentMetricScope package_timing(metrics.package_us);
    office_phase::Mark(office_phase::Phase::Package);
    ComPtr<IOpcFactory> factory;
    HRESULT hr = CoCreateInstance(__uuidof(OpcFactory), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IStream> stream;
    if (FAILED(hr = factory->CreateStreamOnFile(path.c_str(), OPC_STREAM_IO_READ, nullptr, FILE_ATTRIBUTE_NORMAL, &stream))) return hr;
    STATSTG stat{};
    if (FAILED(hr = stream->Stat(&stat, STATFLAG_NONAME))) return hr;
    // Pictures can dominate a package while its searchable XML stays small.
    // Keep the extracted-part budget separate from the on-disk document size.
    if (stat.cbSize.QuadPart > document::kMaximumFileBytes) return kLimit;
    ComPtr<IOpcPackage> package;
    if (FAILED(hr = factory->ReadPackageFromStream(stream.Get(), OPC_READ_DEFAULT, &package))) return hr;
    package_timing.Finish();
    DocumentMetricScope enumerate_timing(metrics.enumerate_us);
    ComPtr<IOpcPartSet> set;
    office_phase::Mark(office_phase::Phase::PartSet);
    if (FAILED(hr = package->GetPartSet(&set))) return hr;
    ComPtr<IOpcPartEnumerator> enumerator;
    office_phase::Mark(office_phase::Phase::Enumerator);
    if (FAILED(hr = set->GetEnumerator(&enumerator))) return hr;
    std::vector<Part> parts;
    size_t main_count = 0, shared_count = 0, part_count = 0;
    BOOL next = FALSE;
    office_phase::Mark(office_phase::Phase::Walk);
    while (SUCCEEDED(hr = enumerator->MoveNext(&next)) && next) {
        if (++part_count > 65536) return kLimit;
        Part part;
        if (FAILED(hr = enumerator->GetCurrent(&part.value))) return hr;
        LPWSTR type = nullptr;
        if (FAILED(hr = part.value->GetContentType(&type))) return hr;
        const bool relevant = Classify(type, part);
        CoTaskMemFree(type);
        if (!relevant) continue;
        if (part.main) ++main_count;
        if (part.kind == Kind::Shared) ++shared_count;
        parts.push_back(std::move(part));
    }
    if (FAILED(hr)) return hr;
    if (main_count != 1 || shared_count > 1) return kInvalid;
    std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) {
        const auto rank = [](const Part& p) { return p.kind == Kind::Shared ? 0 : p.main ? 1 : 2; };
        return rank(a) < rank(b);
    });
    enumerate_timing.Finish();
    ULONGLONG remaining = kMaxBytes;
    std::vector<std::wstring> shared;
    size_t shared_chars = 0;
    office_phase::Mark(office_phase::Phase::Parse);
    // Runs before the shared strings, OPC package and streams are released.
    struct FinishParts { ~FinishParts() { office_phase::Mark(office_phase::Phase::PartsDone); } } finish_parts;
    for (const Part& part : parts) {
        hr = ReadPart(part, remaining, shared, shared_chars, output, match, metrics,
            certify && part.kind == Kind::Word && &part == &parts.back());
        if (FAILED(hr)) return hr;
        if (hr == S_FALSE) return S_OK; // A part stopped before its XML EOF.
        if (match.SnippetReady(output) && &part != &parts.back()) return S_OK;
    }
    complete = true; // All classified parts reached EOF without hitting a bound.
    return S_OK;
}

}

HRESULT ExtractOfficeOpenXml(const std::wstring& path, std::wstring& output,
                            std::wstring_view stop_needle, bool case_sensitive, DocumentReadMetrics* metrics, bool* complete, bool inspect_buffered_end) {
    DocumentReadMetrics local_metrics;
    if (metrics) *metrics = {};
    output.clear();
    if (complete) *complete = false;
    try {
        std::wstring result;
        OfficeSnippetMatch match(stop_needle, case_sensitive);
        bool exhausted = false;
        const HRESULT hr = Extract(path, result, match, metrics ? *metrics : local_metrics, exhausted, complete && inspect_buffered_end);
        if (SUCCEEDED(hr)) {
            output.swap(result);
            if (complete) *complete = exhausted;
        }
        return hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

}
