#pragma once
#include "assets.h"
#include "semantic_file.h"
#include "../content_config_storage.h"
#include "../index_directory_security.h"
#include <bcrypt.h>
#include <compressapi.h>
#include <wincrypt.h>
#include <dpapi.h>
#include <array>
#include <atomic>
#include <map>
#include <vector>

#pragma comment(lib, "cabinet.lib")
#pragma comment(lib, "crypt32.lib")

namespace pulse::index::enhanced {
using Vector = std::array<float, 512>;
using Digest = std::array<BYTE, 32>;
struct Embedding {
    Vector value{};
    bool ready = false;
};
using Cache = std::map<Digest, Embedding>;
inline constexpr size_t kMaxPassages = 4096;

// One optional per-user snapshot. Only hashes of the actual passage and
// lossless vectors go on disk. Membership, paths and queries are never stored.
class SemanticStore {
    // Small scopes barely amortize hashing the model and opening the snapshot.
    static constexpr size_t kMinPassages = 32;
    static constexpr size_t kRecord = sizeof(Digest) + sizeof(Vector);
    static constexpr size_t kBlock = 128 * kRecord;
    static constexpr size_t kHeader = sizeof(kVectorMagic) - 1;
    static constexpr size_t kMaxBytes = kMaxPassages * kRecord + (kMaxPassages / 128) * 4096 + kHeader;
    struct Handle {
        HANDLE file;
        ~Handle() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
        bool Regular() const {
            BY_HANDLE_FILE_INFORMATION info{};
            return file != INVALID_HANDLE_VALUE && GetFileType(file) == FILE_TYPE_DISK &&
                GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 1 &&
                !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                          FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_DEVICE));
        }
        bool Read(void* dst, DWORD size) const {
            DWORD done = 0;
            return ReadFile(file, dst, size, &done, nullptr) && done == size;
        }
    };
    struct Blob : DATA_BLOB {
        Blob() : DATA_BLOB{} {}
        ~Blob() { LocalFree(pbData); }
    };
    struct Codec {
        COMPRESSOR_HANDLE encoder = nullptr;
        DECOMPRESSOR_HANDLE decoder = nullptr;
        ~Codec() {
            if (encoder) CloseCompressor(encoder);
            if (decoder) CloseDecompressor(decoder);
        }
    };

    // Bind each protected block to the exact model and tokenizer. Increment
    // the format marker when tokenization or pooling semantics change.
    static Digest ModelKey(BCRYPT_ALG_HANDLE sha) {
        struct Hash {
            BCRYPT_HASH_HANDLE handle = nullptr;
            ~Hash() { if (handle) BCryptDestroyHash(handle); }
        } hash;
        if (!sha || BCryptCreateHash(sha, &hash.handle, nullptr, 0, nullptr, 0, 0) < 0) return {};
        std::array<BYTE, 65536> buf;
        for (auto name : {L"bge-zh-int8.onnx", L"vocab.txt"}) {
            Handle source{CreateFileW((Directory() / name).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
            if (!source.Regular()) return {};
            for (;;) {
                DWORD bytes = 0;
                if (!ReadFile(source.file, buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr)) return {};
                if (!bytes) break;
                if (BCryptHashData(hash.handle, buf.data(), bytes, 0) < 0) return {};
            }
        }
        Digest key{};
        if (BCryptFinishHash(hash.handle, key.data(), static_cast<ULONG>(key.size()), 0) < 0) return {};
        return key;
    }

    static DATA_BLOB Entropy(BCRYPT_ALG_HANDLE sha) {
        // With no existing snapshot, defer the model read until after delivery.
        static auto key = ModelKey(sha);
        if (key == Digest{}) return {};
        return {static_cast<DWORD>(key.size()), key.data()};
    }

    std::filesystem::path path_;
    bool opened_ = false;
    bool dirty_ = false;

    size_t Read(Cache& live, BCRYPT_ALG_HANDLE sha, const std::atomic<bool>& cancelled) {
        PrivateIndexDirectoryLock lock;
        if (!lock.Acquire(path_.parent_path())) return 0;
        Handle file{CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        LARGE_INTEGER length{};
        if (!file.Regular() || !GetFileSizeEx(file.file, &length) || length.QuadPart <= LONG64(kHeader) ||
            length.QuadPart > LONG64(kMaxBytes) || !HasVectorHeader(file.file)) return 0;
        Codec codec;
        if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &codec.decoder)) return 0;
        std::vector<BYTE> encrypted(kBlock + 4096), raw(kBlock);
        auto entropy = Entropy(sha);
        if (!entropy.pbData) return 0;
        size_t remaining = static_cast<size_t>(length.QuadPart) - kHeader;
        size_t count = 0;
        while (remaining && !cancelled) {
            DWORD bytes = 0;
            if (remaining < sizeof(bytes) || !file.Read(&bytes, sizeof(bytes)) || !bytes ||
                bytes > encrypted.size() || bytes > remaining - sizeof(bytes) || !file.Read(encrypted.data(), bytes)) return 0;
            remaining -= sizeof(bytes) + bytes;
            DATA_BLOB input{bytes, encrypted.data()};
            Blob decoded;
            if (!CryptUnprotectData(&input, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &decoded) ||
                !decoded.cbData)
                return 0;
            const BYTE padding = decoded.pbData[decoded.cbData - 1];
            if (!padding || padding > 16 || padding >= decoded.cbData) return 0;
            SIZE_T size = 0;
            if (!Decompress(codec.decoder, decoded.pbData, decoded.cbData - padding, raw.data(), raw.size(), &size) ||
                !size || size % kRecord || size > raw.size()) return 0;
            count += size / kRecord;
            if (count > kMaxPassages) return 0;
            for (size_t i = 0; i < size; i += kRecord) {
                Digest key{};
                std::memcpy(key.data(), raw.data() + i, key.size());
                const auto it = live.find(key);
                if (it == live.end()) continue;
                std::memcpy(it->second.value.data(), raw.data() + i + key.size(), sizeof(Vector));
                it->second.ready = true;
            }
        }
        return count;
    }

    bool Write(const Cache& live, BCRYPT_ALG_HANDLE sha, const std::atomic<bool>& cancelled) {
        Codec codec;
        if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &codec.encoder)) return false;
        auto entropy = Entropy(sha);
        if (!entropy.pbData) return false;
        std::vector<BYTE> raw(kBlock), packed(kBlock + 2048);
        std::vector<BYTE> output(kVectorMagic, kVectorMagic + kHeader);
        output.reserve(kHeader + live.size() * kRecord);
        auto it = live.begin();
        while (it != live.end()) {
            if (cancelled) return false;
            size_t used = 0;
            for (; it != live.end() && used < kBlock; ++it) {
                if (!it->second.ready) return false;
                std::memcpy(raw.data() + used, it->first.data(), sizeof(Digest));
                std::memcpy(raw.data() + used + sizeof(Digest), it->second.value.data(), sizeof(Vector));
                used += kRecord;
            }
            SIZE_T bytes = 0;
            if (!Compress(codec.encoder, raw.data(), used, packed.data(), packed.size() - 16, &bytes)) return false;
            // DPAPI was much faster on these blocks at lengths 15 mod 16.
            // Pad the compressed stream inside the protected payload.
            const SIZE_T padded = (bytes + 1) | SIZE_T{15};
            std::memset(packed.data() + bytes, static_cast<int>(padded - bytes), padded - bytes);
            DATA_BLOB input{static_cast<DWORD>(padded), packed.data()};
            Blob sealed;
            if (!CryptProtectData(&input, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &sealed) ||
                sealed.cbData > kBlock + 4096) return false;
            const auto off = output.size();
            output.resize(off + sizeof(DWORD) + sealed.cbData);
            std::memcpy(output.data() + off, &sealed.cbData, sizeof(DWORD));
            std::memcpy(output.data() + off + sizeof(DWORD), sealed.pbData, sealed.cbData);
        }
        // The cache is disposable. Build it before taking a short exclusive
        // handle. A torn write only loses the last incomplete protected block.
        PrivateIndexDirectoryLock lock;
        CurrentUserSecurityAttributes security;
        if (cancelled || !security || output.size() > kMaxBytes || !lock.Acquire(path_.parent_path())) return false;
        Handle file{CreateFileW(path_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, security.get(), OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        const bool existing = GetLastError() == ERROR_ALREADY_EXISTS;
        if (!file.Regular() || (existing && !HasVectorHeader(file.file)) ||
            !SetFilePointerEx(file.file, {}, nullptr, FILE_BEGIN)) return false;
        DWORD written = 0;
        return WriteFile(file.file, output.data(), static_cast<DWORD>(output.size()), &written, nullptr) &&
            written == output.size() && SetEndOfFile(file.file);
    }

public:
    void Restore(Cache& live, BCRYPT_ALG_HANDLE sha, const std::atomic<bool>& cancelled) noexcept try {
        if (opened_ || live.size() < kMinPassages || cancelled) return;
        opened_ = true;
        const auto database = config_storage::DatabasePath();
        if (database.empty()) return;
        path_ = std::filesystem::path(database).parent_path() / kVectorFile;
        dirty_ = Read(live, sha, cancelled) != live.size();
    } catch (...) { path_.clear(); }

    void MarkDirty() noexcept { dirty_ = true; }

    void Save(const Cache& live, BCRYPT_ALG_HANDLE sha, const std::atomic<bool>& cancelled) noexcept try {
        if (dirty_ && !path_.empty() && !cancelled && live.size() >= kMinPassages && live.size() <= kMaxPassages)
            dirty_ = !Write(live, sha, cancelled);
    } catch (...) {} // An unavailable cache never prevents a live search.
};
} // namespace pulse::index::enhanced
