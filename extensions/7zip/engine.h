// engine.h - 7-Zip engine for the Pulse 7-Zip extension. Every function here
// blocks: call it on a worker. No function shows UI; passwords arrive through
// the AskPassword callback, which the caller may route to the UI thread.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace engine {

enum class Status {
    Ok,
    Cancelled,
    NeedPassword,
    WrongPassword,
    Unsupported,
    InvalidArchive,
    IoError,
    LimitReached,
    InvalidInput,
    WorkerCrashed,
    WorkerTimedOut,
    WorkerMemoryLimit
};

struct Entry {
    std::wstring path;      // archive-relative, '\' separators
    uint64_t size = 0, packed = 0;
    uint64_t modified = 0;  // FILETIME ticks, 0 when absent
    uint32_t attributes = 0;
    bool dir = false, encrypted = false, link = false;
};

struct Listing {
    Status status = Status::InvalidArchive;
    std::string error;
    std::wstring format;    // 7-Zip handler name: 7z, zip, Rar5, tar ...
    std::vector<Entry> entries;
    bool truncated = false; // stopped at max_entries
    bool nested = false;    // opened through an outer format (tar.gz, split volumes)
};

struct Progress {
    std::wstring current;
    uint64_t completed_bytes = 0, total_bytes = 0, completed_items = 0, total_items = 0;
};

using Cancelled = std::function<bool()>;
using Report = std::function<void(const Progress&)>;
// Returns false to cancel. `retry` is true after a wrong password.
using AskPassword = std::function<bool(bool retry, std::wstring& password)>;

struct Budget {
    uint64_t max_total_bytes = 64ull << 30;
    uint64_t max_single_bytes = 32ull << 30;
    uint64_t min_free_disk_bytes = 256ull << 20;
    size_t max_entries = 500000;
    size_t max_path_bytes = 64u << 20;
    uint32_t max_duration_ms = 0;
    bool expand_wrappers = true;
    uint32_t zip_code_page = 0;  // Explicit legacy filename override for this operation only.

    static constexpr Budget PreviewBudget() noexcept {
        Budget budget;
        budget.max_total_bytes = 32ull << 20;
        budget.max_single_bytes = 32ull << 20;
        budget.min_free_disk_bytes = 256ull << 20;
        budget.max_entries = 65536;
        budget.max_path_bytes = 8u << 20;
        budget.max_duration_ms = 8000;
        budget.expand_wrappers = true;
        return budget;
    }
    static constexpr Budget DefaultExtractBudget() noexcept {
        return Budget{};
    }
};

constexpr Budget PreviewBudget() noexcept { return Budget::PreviewBudget(); }
constexpr Budget DefaultExtractBudget() noexcept { return Budget::DefaultExtractBudget(); }

// Formats 7z.dll can open, as "name: ext ext ..." lines (diagnostics, settings page).
std::vector<std::wstring> SupportedFormats();
// Lowercase dotted extensions the context-menu commands register (at most 32).
std::vector<std::string> ArchiveExtensions();

Listing List(const std::wstring& path, const Cancelled& cancelled, const AskPassword& password,
             size_t max_entries = SIZE_MAX, const Budget& budget = Budget::PreviewBudget());

struct ExtractResult {
    Status status = Status::IoError;
    std::string error;
    uint64_t files = 0, bytes = 0, skipped_links = 0;
    uint32_t worker_pid = 0;       // filled by the out-of-process client
    uint64_t worker_peak_bytes = 0;
};
// Into an existing empty directory. Never overwrites, never follows or creates
// links. test_only: decode and check every item, write nothing.
ExtractResult Extract(const std::wstring& path, const std::wstring& destination, bool test_only,
                      const Cancelled& cancelled, const Report& report, const AskPassword& password,
                      const Budget& budget = Budget::DefaultExtractBudget());

// Extracts one regular archive file (`entry_path`) into a non-existent `destination_file`
// whose parent directory exists. Never overwrites, never follows or creates links.
ExtractResult ExtractEntry(const std::wstring& archive_path, const std::wstring& entry_path,
                           const std::wstring& destination_file, const Cancelled& cancelled,
                           const Report& report, const AskPassword& password,
                           const Budget& budget = Budget::DefaultExtractBudget());

// Only the selected items, in one pass over the archive: `entries` are archive-relative ('\\' or '/'),
// a folder takes everything below it. Output paths are relative to `base` (the archive folder the
// selection was made in, "" = root), so "docs\\a.txt" picked inside "docs" lands as "a.txt".
// `destination` must be an existing empty folder; callers move the result where it belongs.
ExtractResult ExtractSelected(const std::wstring& archive_path, const std::vector<std::wstring>& entries,
                              const std::wstring& base, const std::wstring& destination,
                              const Cancelled& cancelled, const Report& report, const AskPassword& password,
                              const Budget& budget = Budget::DefaultExtractBudget());

// Editing an archive in place. 7-Zip rewrites it to a temporary file beside it (unchanged items
// are copied without recompressing where the format allows) and swaps it in with ReplaceFileW.
struct Change {
    enum class Kind : uint32_t { Put = 0, Delete = 1, Rename = 2 };
    Kind kind = Kind::Put;
    std::wstring path;    // archive-relative; Put: where `source` lands (replacing what is there),
                          // Delete/Rename: the item, a folder with everything below it
    std::wstring source;  // Put: a file or folder on disk
    std::wstring target;  // Rename: the new archive-relative path
};
struct ModifyResult {
    Status status = Status::IoError;
    std::string error;
    std::wstring backup;  // the archive as it was before, when a backup folder was given
    uint64_t added = 0, removed = 0, renamed = 0;
};
ModifyResult Modify(const std::wstring& archive_path, const std::vector<Change>& changes,
                    const std::wstring& backup_dir, const Cancelled& cancelled, const Report& report,
                    const AskPassword& password);
// Formats Modify writes (Listing::format, case-insensitive). Wrapped (Listing::nested) and split
// archives stay read-only.
inline bool WritableFormat(const std::wstring& format) noexcept {
    std::wstring lower;
    for (wchar_t ch : format) lower += (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
    return lower == L"7z" || lower == L"zip" || lower == L"tar";
}

enum class Format { SevenZip, Zip, Tar, TarGz, TarXz, TarBz2 };
struct CreateOptions {
    Format format = Format::SevenZip;
    unsigned level = 5;             // 0 store, 1 fastest, 3 fast, 5 normal, 7 maximum, 9 ultra
    bool solid = true;              // 7z
    std::wstring password;          // empty: no encryption (7z, zip)
    bool encrypt_names = false;     // 7z: header encryption
    bool zip_aes = true;            // zip: AES-256 (false: ZipCrypto)
    uint64_t volume_size = 0;       // bytes; 0 = one file (.001 .002 ... otherwise)
};
struct CreateResult {
    Status status = Status::IoError;
    std::string error;
    std::vector<std::wstring> outputs;  // files written into the destination
    uint64_t files = 0, bytes = 0, skipped = 0;
    uint32_t worker_pid = 0;       // filled by the out-of-process client
    uint64_t worker_peak_bytes = 0;
};
// `name` is the archive file name with its extension; written into the existing
// empty directory `destination`.
CreateResult Create(const std::vector<std::wstring>& sources, const std::wstring& destination,
                    const std::wstring& name, const CreateOptions& options,
                    const Cancelled& cancelled, const Report& report);
std::wstring FormatExtension(Format format);  // ".7z", ".tar.gz" ...

struct HashResult {
    std::wstring path;
    uint64_t size = 0;
    std::string crc32, sha1, sha256;  // lowercase hex
    std::string error;
};
std::vector<HashResult> Hash(const std::vector<std::wstring>& files, const Cancelled& cancelled, const Report& report);

// Archive-relative name check shared by extraction and tests.
bool SafeRelativePath(const std::wstring& path);
// Stops any warm background worker process held by the client (no-op in-process).
void ShutdownWorkers() noexcept;
} // namespace engine
