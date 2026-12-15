// tree_document.cpp — see tree_document.h.
#include "tree_document.h"

#include "rich_preview_serialization.h"
#include "table_document.h"

#include <algorithm>
#include <string_view>

namespace pulse::preview {
namespace {

constexpr size_t kMaxBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxTreeDocumentNodes = 150000u;
constexpr int kMaxTreeDocumentDepth = 256;

bool IsJsonLines(std::wstring_view extension) {
    return extension == L".jsonl" || extension == L".ndjson";
}

}  // namespace

bool IsJsonExtension(std::wstring_view extension) {
    static constexpr std::wstring_view kJson[] = {
        L".json", L".jsonc", L".geojson", L".webmanifest", L".har", L".topojson", L".jsonld",
        L".babelrc", L".eslintrc", L".prettierrc", L".code-workspace"};
    return IsJsonLines(extension) ||
           std::find(std::begin(kJson), std::end(kJson), extension) != std::end(kJson);
}

bool IsXmlExtension(std::wstring_view extension) {
    static constexpr std::wstring_view kXml[] = {
        L".xml", L".xsd", L".xsl", L".xslt", L".plist", L".csproj", L".vbproj", L".fsproj",
        L".vcxproj", L".props", L".targets", L".resx", L".xaml", L".nuspec", L".gpx", L".kml",
        L".rss", L".atom", L".opml", L".wsdl", L".xlf", L".xliff", L".manifest", L".config",
        L".filters", L".pubxml", L".storyboard", L".xib", L".tmx", L".dae"};
    return std::find(std::begin(kXml), std::end(kXml), extension) != std::end(kXml);
}

bool MakeTreeDocument(const std::wstring& path, std::wstring_view extension, std::wstring& payload,
                      uint32_t& bytes_read, bool& truncated, ipc::PreviewTextEncoding& encoding) {
    std::wstring text;
    bool cut = false;
    const bool lines = IsJsonLines(extension);
    if (!ReadTextFile(path, lines ? 256u * 1024u : kMaxBytes, text, cut, bytes_read, encoding)) return false;
    if (text.find(L'\0') != std::wstring::npos) return false;  // binary (bplist...)
    size_t first = 0;
    while (first < text.size() && (text[first] == L' ' || text[first] == L'\t' || text[first] == L'\r' ||
                                   text[first] == L'\n' || text[first] == L'\xFEFF')) {
        ++first;
    }
    const bool json = IsJsonExtension(extension);
    if (first >= text.size() && !lines) return false;
    if (!json && text[first] != L'<') return false;

    rich_serialization::TreeSerializeOptions opts;
    opts.max_nodes = kMaxTreeDocumentNodes;
    opts.max_depth = kMaxTreeDocumentDepth;
    opts.max_payload_chars = ipc::kPreviewMaxTableChars;
    opts.allow_indented = false;
    opts.ndjson = lines;
    opts.input_cut = cut;
    opts.force_json = json;
    opts.force_xml = !json;
    return rich_serialization::SerializeTreeWithOptions(text, extension, opts, truncated, payload);
}

}  // namespace pulse::preview
