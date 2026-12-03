#pragma once
#include "../common/text_decode.h"
#include "document_protocol.h"
#include "document_source_digest.h"
#include <functional>
#include <memory>

namespace pulse::index {
class DocumentReadPool;
// One query shares up to four warm parsers across its PDF/Office readers.
std::shared_ptr<DocumentReadPool> CreateDocumentReadPool();
bool IsOfficeDocumentExtension(std::wstring_view extension) noexcept;
bool IsExtractedDocumentExtension(std::wstring_view extension) noexcept;
bool IsIndexedContentExtension(std::wstring_view extension) noexcept;
// A foreground scan owns its parser and releases it when the task returns.
// Nested scopes on the same thread share the parser.
class DocumentReadSession {
public:
    DocumentReadSession();
    explicit DocumentReadSession(const std::shared_ptr<DocumentReadPool>& pool);
    ~DocumentReadSession();
    DocumentReadSession(const DocumentReadSession&) = delete;
    DocumentReadSession& operator=(const DocumentReadSession&) = delete;
private:
    std::shared_ptr<DocumentReadPool> previous_pool_;
    bool replaced_pool_ = false;
};
// Background indexing retains the bounded, idle-expiring parser.
bool ReadSearchableDocument(const std::wstring& path, uint64_t maximum_bytes,
                            std::wstring& output, uint64_t& bytes_read, DWORD* error,
                            text::Encoding encoding = text::Encoding::Auto,
                            const std::function<bool()>& cancelled = {},
                            std::wstring_view stop_needle = {}, bool case_sensitive = false,
                            DocumentReadMetrics* metrics = nullptr);
// Only true for untruncated searchable OOXML text paired with the version
// from the parser's own pinned handle. A successful snippet/legacy read has
// no proof; requesting it does not change the extraction or stopping rule.
struct DocumentBodyProof {
    document::FileVersion version{};
    bool complete = false;
};
bool ReadSearchableDocument(const std::wstring& path, uint64_t maximum_bytes,
                            std::wstring& output, uint64_t& bytes_read, DWORD* error,
                            text::Encoding encoding, const std::function<bool()>& cancelled,
                            std::wstring_view stop_needle, bool case_sensitive,
                            DocumentReadMetrics* metrics, DocumentBodyProof* proof);
// Cache admission requires the digest of the exact compressed input parsed by
// the child; size and Windows timestamps alone can collide on a fast rewrite.
struct DocumentDigestProof {
    document::FileVersion version{};
    bool complete = false;
    document::SourceDigest digest{};
};
bool ReadSearchableDocument(const std::wstring& path, uint64_t maximum_bytes,
                            std::wstring& output, uint64_t& bytes_read, DWORD* error,
                            text::Encoding encoding, const std::function<bool()>& cancelled,
                            std::wstring_view stop_needle, bool case_sensitive,
                            DocumentReadMetrics* metrics, DocumentDigestProof* proof);
}
