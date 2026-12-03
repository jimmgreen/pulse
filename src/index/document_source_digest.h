#pragma once
#include <windows.h>
#include <wincrypt.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cwchar>

#pragma comment(lib, "advapi32.lib")

namespace pulse::index::document {

using SourceDigest = std::array<uint8_t, 32>;
inline constexpr uint64_t kMaximumDigestBytes = 256u * 1024;

// The caller owns this synchronous, stable read handle and its file position.
// Never reopen by path here: the digest must describe the source held during
// extraction. Restore the offset even on errors; no proof is returned on failure.
inline bool DigestSource(HANDLE file, uint64_t bytes, SourceDigest& result) noexcept {
    result = {};
    if (!bytes || bytes > kMaximumDigestBytes || file == INVALID_HANDLE_VALUE || GetFileType(file) != FILE_TYPE_DISK)
        return false;
    wchar_t actual[MAX_PATH + 64]{}, fs_name[32]{};
    const DWORD len = GetFinalPathNameByHandleW(file, actual, ARRAYSIZE(actual), FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (!len || len >= ARRAYSIZE(actual) || wcsncmp(actual, L"\\\\?\\Volume{", 11) != 0) return false;
    wchar_t* end = wcsstr(actual + 11, L"}\\");
    if (!end) return false;
    end[2] = 0;
    if (GetDriveTypeW(actual) != DRIVE_FIXED ||
        !GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, nullptr, fs_name, ARRAYSIZE(fs_name)) ||
        wcscmp(fs_name, L"NTFS") != 0) return false;
    LARGE_INTEGER size{}, previous{}, zero{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart != static_cast<LONGLONG>(bytes) ||
        !SetFilePointerEx(file, zero, &previous, FILE_CURRENT) || !SetFilePointerEx(file, zero, nullptr, FILE_BEGIN))
        return false;
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    bool ok = CryptAcquireContextW(&provider, nullptr, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES,
        CRYPT_VERIFYCONTEXT | CRYPT_SILENT) && CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash);
    std::array<BYTE, 8192> block;
    auto remaining = static_cast<DWORD>(bytes);
    while (ok && remaining) {
        const auto wanted = (std::min)(remaining, static_cast<DWORD>(block.size()));
        DWORD got = 0;
        ok = ReadFile(file, block.data(), wanted, &got, nullptr) && got && got <= wanted &&
            CryptHashData(hash, block.data(), got, 0);
        if (ok) remaining -= got;
    }
    SourceDigest digest{};
    DWORD count = static_cast<DWORD>(digest.size());
    if (ok) ok = CryptGetHashParam(hash, HP_HASHVAL, digest.data(), &count, 0) && count == digest.size();
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    if (!SetFilePointerEx(file, previous, nullptr, FILE_BEGIN) || !ok) return false;
    result = digest;
    return true;
}
}
