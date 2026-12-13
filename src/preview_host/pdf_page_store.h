#pragma once

#include "preview_file_stamp.h"
#include "request_cancel.h"
#include <bcrypt.h>
#include <compressapi.h>
#include <wincrypt.h>
#include <dpapi.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "cabinet.lib")
#pragma comment(lib, "crypt32.lib")

namespace pulse::preview::pdf_store {

struct Key {
    PreviewFileStamp stamp;
    uint32_t page = 0, edge = 0;
    uint64_t change_time = 0;
};

struct Image {
    UINT width = 0, height = 0, source_width = 0, source_height = 0;
    std::vector<unsigned char> pixels;
};

namespace detail {
namespace fs = std::filesystem;

inline std::optional<std::wstring> Environment(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
    if (!n) return L"";
    std::wstring value(n, L'\0');
    DWORD count = GetEnvironmentVariableW(name, value.data(), n);
    if (count >= n) return L"";
    value.resize(count);
    return value;
}

inline fs::path Root() {
    fs::path dir;
    if (auto forced = Environment(L"PULSE_TEST_PDF_CACHE")) {
        if (_wcsicmp(forced->c_str(), L"off") == 0) return {};
        dir = *forced;
    } else if (auto test = Environment(L"PULSE_TEST_DATA_DIR")) {
        if (test->empty()) return {};
        dir = fs::absolute(*test) / L"pdf_pages";
    } else if (auto local = Environment(L"LOCALAPPDATA")) {
        dir = fs::path(*local) / L"Pulse" / L"pdf_pages";
    }
    if (!dir.is_absolute() || dir.root_name().native().size() != 2) return {};
    return dir;
}

// Read the loaded renderer's build stamp, independent of the installation path.
inline uint64_t Renderer() noexcept {
    const auto base = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"pdfium.dll"));
    if (!base) return 0;
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (pe->Signature != IMAGE_NT_SIGNATURE) return 0;
    return (uint64_t{pe->FileHeader.TimeDateStamp} << 32) | pe->OptionalHeader.SizeOfImage;
}

// Bump when changing the PDF render flags, pixel format or encoding.
constexpr DWORD kVersion = 1;
using Identity = std::array<uint64_t, 9>;

inline Identity Identify(const Key& key) noexcept {
    const auto& stamp = key.stamp;
    if (!stamp.valid || !stamp.volume || !stamp.size || !stamp.file_index || !stamp.write_time || !key.change_time ||
        key.edge < 16 || key.edge > 4096 || key.page >= 0x7fffffffu) return {};
    return {Renderer(), kVersion, stamp.volume, stamp.file_index, stamp.size, stamp.write_time,
            key.change_time, key.page, key.edge};
}

inline std::wstring Name(uint64_t number, const wchar_t* suffix) {
    std::wstring name = L"pdf-";
    for (int shift = 60; shift >= 0; shift -= 4)
        name += L"0123456789abcdef"[(number >> shift) & 15];
    return name + suffix;
}

inline fs::path Path(const fs::path& root, const Identity& id) {
    // This hash is only a filename. DPAPI binds the full identity even on collisions.
    uint64_t hash = 14695981039346656037ull;
    for (auto word : id) {
        for (int byte = 0; byte < 8; ++byte, word >>= 8)
            hash = (hash ^ (word & 0xff)) * 1099511628211ull;
    }
    return root / Name(hash, L".ppc");
}

struct Header {
    DWORD version = kVersion, width = 0, height = 0, source_width = 0, source_height = 0;
    DWORD key_bytes = 0;
    BYTE tag[16]{};
};
static_assert(sizeof(Header) == 40);

inline DWORD PixelBytes(const Header& h, UINT edge) noexcept {
    if (h.version != kVersion || !h.width || !h.height || (std::max)(h.width, h.height) != edge ||
        edge > 4096 || !h.source_width || !h.source_height ||
        h.source_width > (1u << 24) || h.source_height > (1u << 24)) return 0;
    return h.width * h.height * 4;
}

struct Blob : DATA_BLOB {
    Blob() : DATA_BLOB{} {}
    ~Blob() {
        if (pbData) {
            SecureZeroMemory(pbData, cbData);
            LocalFree(pbData);
        }
    }
};

// Wrap only a fresh per-page key and nonce with current-user DPAPI. AES-GCM
// authenticates the dimensions and the complete payload before decompression.
inline bool Transform(bool save, Identity& id, Header& header, DATA_BLOB& wrapped,
                      BYTE* pixels, DWORD bytes) noexcept {
    struct Secrets {
        BYTE material[32 + 12]{};
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_KEY_HANDLE key = nullptr;
        ~Secrets() {
            SecureZeroMemory(material, sizeof(material));
            if (key) BCryptDestroyKey(key);
            if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    } secret;
    DATA_BLOB entropy{sizeof(id), reinterpret_cast<BYTE*>(id.data())};
    DATA_BLOB input{sizeof(secret.material), secret.material};
    if (save) {
        if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, input.pbData, input.cbData, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) ||
            !CryptProtectData(&input, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &wrapped))
            return false;
        header.key_bytes = wrapped.cbData;
    } else {
        Blob decoded;
        if (!CryptUnprotectData(&wrapped, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &decoded) ||
            decoded.cbData != input.cbData) return false;
        std::memcpy(input.pbData, decoded.pbData, input.cbData);
    }
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&secret.algorithm, BCRYPT_AES_ALGORITHM, nullptr, 0)) ||
        !BCRYPT_SUCCESS(BCryptSetProperty(secret.algorithm, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)), sizeof(BCRYPT_CHAIN_MODE_GCM), 0)) ||
        !BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(secret.algorithm, &secret.key, nullptr, 0, secret.material, 32, 0)))
        return false;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO auth{};
    BCRYPT_INIT_AUTH_MODE_INFO(auth);
    auth.pbNonce = secret.material + 32;
    auth.cbNonce = 12;
    auth.pbAuthData = reinterpret_cast<BYTE*>(&header);
    auth.cbAuthData = offsetof(Header, tag);
    auth.pbTag = header.tag;
    auth.cbTag = sizeof(header.tag);
    ULONG written = 0;
    const auto transform = save ? BCryptEncrypt : BCryptDecrypt;
    return BCRYPT_SUCCESS(transform(secret.key, pixels, bytes, &auth, nullptr, 0,
                                    pixels, bytes, &written, 0)) && written == bytes;
}

struct File {
    HANDLE handle;
    ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    bool Read(void* data, DWORD size) const noexcept {
        DWORD done = 0;
        return ReadFile(handle, data, size, &done, nullptr) && size == done;
    }
    bool Write(const void* data, DWORD size) const noexcept {
        DWORD done = 0;
        return WriteFile(handle, data, size, &done, nullptr) && size == done;
    }
};

inline void Trim(const fs::path& dir, uint64_t budget = 256ull << 20, size_t limit = 256) {
    struct Entry { fs::path file; uint64_t time, size; };
    std::vector<Entry> entries;
    uint64_t total = 0;
    auto ticks = [](FILETIME t) { return (uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    WIN32_FIND_DATAW data{};
    struct Scan {
        HANDLE handle;
        ~Scan() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
    } scan{FindFirstFileExW((dir / L"pdf-*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0)};
    if (scan.handle == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring_view name(data.cFileName);
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ||
            name.size() != 24 || !name.starts_with(L"pdf-") ||
            name.substr(4, 16).find_first_not_of(L"0123456789abcdef") != std::wstring_view::npos) continue;
        const auto time = ticks(data.ftLastWriteTime);
        if (name.ends_with(L".tmp")) {
            if (ticks(now) > time && ticks(now) - time > 24ull * 3600 * 10000000)
                DeleteFileW((dir / name).c_str());
        } else if (name.ends_with(L".ppc")) {
            const auto size = (uint64_t{data.nFileSizeHigh} << 32) | data.nFileSizeLow;
            entries.push_back({dir / name, time, size});
            total += size;
        }
    } while (FindNextFileW(scan.handle, &data));
    if (total <= budget && entries.size() <= limit) return;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
    size_t count = entries.size();
    for (const auto& entry : entries) {
        if (total <= budget && count <= limit) break;
        if (DeleteFileW(entry.file.c_str())) {
            --count;
            total -= entry.size;
        }
    }
}
} // namespace detail

inline bool Load(const Key& key, Image& out) noexcept {
    using namespace detail;
    try {
        if (IsCurrentRequestCancelled()) return false;
        auto id = Identify(key);
        if (!id.front()) return false;
        const auto root = Root();
        if (root.empty()) return false;
        File file{CreateFileW(Path(root, id).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        Header h;
        LARGE_INTEGER size{};
        if (file.handle == INVALID_HANDLE_VALUE || !GetFileSizeEx(file.handle, &size) ||
            !file.Read(&h, sizeof(h)) || !h.key_bytes || h.key_bytes > 4096) return false;
        const auto raw = PixelBytes(h, key.edge);
        const auto prefix = static_cast<LONGLONG>(sizeof(h)) + h.key_bytes;
        if (!raw || size.QuadPart <= prefix || size.QuadPart > prefix + raw) return false;
        const auto bytes = static_cast<DWORD>(size.QuadPart - prefix);
        BYTE wrapped[4096];
        DATA_BLOB blob{h.key_bytes, wrapped};
        if (!file.Read(wrapped, h.key_bytes) || IsCurrentRequestCancelled()) return false;
        Image page{h.width, h.height, h.source_width, h.source_height, {}};
        std::unique_ptr<BYTE[]> compressed;
        if (bytes < raw) compressed = std::make_unique_for_overwrite<BYTE[]>(bytes);
        else page.pixels.resize(raw);
        BYTE* data = compressed ? compressed.get() : page.pixels.data();
        if (!file.Read(data, bytes) || IsCurrentRequestCancelled() ||
            !Transform(false, id, h, blob, data, bytes) || IsCurrentRequestCancelled()) return false;
        if (compressed) {
            page.pixels.resize(raw);
            DECOMPRESSOR_HANDLE decoder = nullptr;
            if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &decoder)) return false;
            SIZE_T written = 0;
            const bool ok = Decompress(decoder, data, bytes, page.pixels.data(), raw, &written) && written == raw;
            CloseDecompressor(decoder);
            if (!ok || IsCurrentRequestCancelled()) return false;
        }
        out = std::move(page);
        return true;
    } catch (...) {
        return false;
    }
}

inline void Save(const Key& key, const Image& image) noexcept {
    using namespace detail;
    try {
        if (IsCurrentRequestCancelled()) return;
        auto id = Identify(key);
        if (!id.front()) return;
        Header h{kVersion, image.width, image.height, image.source_width, image.source_height};
        const auto raw = PixelBytes(h, key.edge);
        if (!raw || image.pixels.size() != raw) return;
        const auto root = Root();
        if (root.empty()) return;
        std::error_code ec;
        fs::create_directories(root, ec);
        if (ec) return;
        auto data = std::make_unique_for_overwrite<BYTE[]>(raw);
        // XPRESS needs no extra sizing pass. Use raw BGRA when it would expand.
        COMPRESSOR_HANDLE encoder = nullptr;
        SIZE_T written = 0;
        if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS, nullptr, &encoder)) return;
        const bool packed = Compress(encoder, image.pixels.data(), raw, data.get(), raw, &written) &&
                            written > 0 && written < raw;
        CloseCompressor(encoder);
        if (IsCurrentRequestCancelled()) return;
        if (!packed) std::memcpy(data.get(), image.pixels.data(), raw);
        const auto bytes = packed ? static_cast<DWORD>(written) : raw;
        Blob wrapped;
        if (!Transform(true, id, h, wrapped, data.get(), bytes) || wrapped.cbData > 4096 ||
            IsCurrentRequestCancelled()) return;
        uint64_t random = 0;
        if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&random), sizeof(random),
                                            BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return;
        const auto temporary = root / Name(random, L".tmp");
        const auto target = Path(root, id);
        bool complete = false;
        {
            File file{CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr)};
            if (file.handle == INVALID_HANDLE_VALUE) return;
            complete = file.Write(&h, sizeof(h)) && file.Write(wrapped.pbData, wrapped.cbData) &&
                       file.Write(data.get(), bytes);
        }
        if (!complete || IsCurrentRequestCancelled() ||
            !MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(temporary.c_str());
            return;
        }
        Trim(root);
    } catch (...) {
        // A cache failure must never fail a rendered preview.
    }
}

} // namespace pulse::preview::pdf_store
