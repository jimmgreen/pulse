#pragma once

// Native AppViewer inspector for executables and installer packages
// (.exe, .dll, .sys, .ocx, .scr, .msi, .msp, .appx, .msix, .appxbundle,
// .msixbundle, .apk) rendered into PULSEMD\t1. Runs offline in Pulse.Preview.exe
// with FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE and bounded reads.

#include "../common/preview_extensions.h"
#include "compound_file.h"
#include "doc_payload.h"
#include "zip_entry.h"
#include <windows.h>
#include <wincrypt.h>
#include <winver.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::preview {

namespace app_detail {

inline std::wstring AsciiToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        std::wstring out;
        out.reserve(s.size());
        for (unsigned char c : s) out.push_back(static_cast<wchar_t>(c));
        return out;
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::wstring AcpToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return AsciiToWide(s);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline uint16_t ReadU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t ReadU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t ReadU64(const uint8_t* p) noexcept {
    return static_cast<uint64_t>(ReadU32(p)) | (static_cast<uint64_t>(ReadU32(p + 4)) << 32);
}

inline std::wstring FormatBytes(uint64_t bytes) {
    wchar_t buf[64];
    if (bytes < 1024ull) {
        std::swprintf(buf, ARRAYSIZE(buf), L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < (1024ull << 10)) {
        std::swprintf(buf, ARRAYSIZE(buf), L"%.1f KB (%llu B)",
                      static_cast<double>(bytes) / 1024.0, static_cast<unsigned long long>(bytes));
    } else if (bytes < (1024ull << 20)) {
        std::swprintf(buf, ARRAYSIZE(buf), L"%.2f MB (%llu B)",
                      static_cast<double>(bytes) / (1024.0 * 1024.0), static_cast<unsigned long long>(bytes));
    } else {
        std::swprintf(buf, ARRAYSIZE(buf), L"%.2f GB (%llu B)",
                      static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), static_cast<unsigned long long>(bytes));
    }
    return buf;
}

inline std::wstring FormatUnixUtc(uint32_t ts) {
    if (ts == 0 || ts == 0xFFFFFFFFu) return L"-";
    const uint64_t ft_ticks = (static_cast<uint64_t>(ts) + 11644473600ull) * 10000000ull;
    FILETIME ft{static_cast<DWORD>(ft_ticks & 0xFFFFFFFFull), static_cast<DWORD>(ft_ticks >> 32)};
    SYSTEMTIME st{};
    if (!FileTimeToSystemTime(&ft, &st)) return L"-";
    wchar_t buf[64];
    std::swprintf(buf, ARRAYSIZE(buf), L"%04u-%02u-%02u %02u:%02u:%02u UTC",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

inline std::wstring FileNameOf(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

inline void EmitKvTable(DocPayload& doc, const std::vector<std::pair<std::wstring, std::wstring>>& rows) {
    if (rows.empty()) return;
    doc.TableBegin(2);
    doc.TableRow();
    doc.Begin(L't', L"l", 0, 0, L"h");
    doc.Text(L"Property");
    doc.End(true);
    doc.Begin(L't', L"l", 0, 0, L"h");
    doc.Text(L"Value");
    doc.End(true);
    for (const auto& [k, v] : rows) {
        if (doc.full()) break;
        doc.TableRow();
        doc.Begin(L't', L"l");
        doc.Text(k, kDocBold);
        doc.End(true);
        doc.Begin(L't', L"l");
        doc.Text(v.empty() ? std::wstring_view(L"-") : std::wstring_view(v));
        doc.End(true);
    }
    doc.TableEnd();
}

struct VersionDynApi {
    using SizeFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using InfoFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using QueryFn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    SizeFn get_size = nullptr;
    InfoFn get_info = nullptr;
    QueryFn query = nullptr;
    bool ready = false;

    VersionDynApi() {
        HMODULE mod = LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return;
        get_size = reinterpret_cast<SizeFn>(GetProcAddress(mod, "GetFileVersionInfoSizeW"));
        get_info = reinterpret_cast<InfoFn>(GetProcAddress(mod, "GetFileVersionInfoW"));
        query = reinterpret_cast<QueryFn>(GetProcAddress(mod, "VerQueryValueW"));
        ready = get_size && get_info && query;
    }
};

struct CryptDynApi {
    using QueryObjFn = BOOL(WINAPI*)(DWORD, const void*, DWORD, DWORD, DWORD, DWORD*, DWORD*, DWORD*,
                                    HCERTSTORE*, HCRYPTMSG*, const void**);
    using GetNameFn = DWORD(WINAPI*)(PCCERT_CONTEXT, DWORD, DWORD, void*, LPWSTR, DWORD);
    using EnumCertsFn = PCCERT_CONTEXT(WINAPI*)(HCERTSTORE, PCCERT_CONTEXT);
    using FreeCertFn = BOOL(WINAPI*)(PCCERT_CONTEXT);
    using CloseStoreFn = BOOL(WINAPI*)(HCERTSTORE, DWORD);
    using CloseMsgFn = BOOL(WINAPI*)(HCRYPTMSG);
    using KeyUsageFn = BOOL(WINAPI*)(DWORD, PCERT_INFO, BYTE*, DWORD);
    QueryObjFn query_obj = nullptr;
    GetNameFn get_name = nullptr;
    EnumCertsFn enum_certs = nullptr;
    FreeCertFn free_cert = nullptr;
    CloseStoreFn close_store = nullptr;
    CloseMsgFn close_msg = nullptr;
    KeyUsageFn key_usage = nullptr;
    bool ready = false;

    CryptDynApi() {
        HMODULE mod = LoadLibraryExW(L"crypt32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return;
        query_obj = reinterpret_cast<QueryObjFn>(GetProcAddress(mod, "CryptQueryObject"));
        get_name = reinterpret_cast<GetNameFn>(GetProcAddress(mod, "CertGetNameStringW"));
        enum_certs = reinterpret_cast<EnumCertsFn>(GetProcAddress(mod, "CertEnumCertificatesInStore"));
        free_cert = reinterpret_cast<FreeCertFn>(GetProcAddress(mod, "CertFreeCertificateContext"));
        close_store = reinterpret_cast<CloseStoreFn>(GetProcAddress(mod, "CertCloseStore"));
        close_msg = reinterpret_cast<CloseMsgFn>(GetProcAddress(mod, "CryptMsgClose"));
        key_usage = reinterpret_cast<KeyUsageFn>(GetProcAddress(mod, "CertGetIntendedKeyUsage"));
        ready = query_obj && get_name && enum_certs && free_cert && close_store && close_msg;
    }
};

inline void ReadPeVersionStrings(const std::wstring& path,
                                 std::vector<std::pair<std::wstring, std::wstring>>& rows) {
    static VersionDynApi api;
    if (!api.ready) return;
    DWORD dummy = 0;
    const DWORD size = api.get_size(path.c_str(), &dummy);
    if (!size || size > 4u * 1024u * 1024u) return;
    std::vector<uint8_t> buf(size);
    if (!api.get_info(path.c_str(), 0, size, buf.data())) return;

    struct LangCp { WORD lang; WORD cp; };
    LangCp* trans = nullptr;
    UINT trans_len = 0;
    std::vector<std::pair<WORD, WORD>> probes;
    if (api.query(buf.data(), L"\\VarFileInfo\\Translation",
                  reinterpret_cast<LPVOID*>(&trans), &trans_len) && trans && trans_len >= 4) {
        const size_t count = trans_len / sizeof(LangCp);
        for (size_t i = 0; i < count && i < 4; ++i) probes.emplace_back(trans[i].lang, trans[i].cp);
    }
    probes.emplace_back(0x0409, 0x04B0);
    probes.emplace_back(0x0804, 0x04B0);

    static constexpr const wchar_t* kKeys[] = {
        L"ProductName", L"FileDescription", L"FileVersion", L"ProductVersion",
        L"CompanyName", L"OriginalFilename", L"LegalCopyright"
    };
    for (const wchar_t* key : kKeys) {
        for (const auto& [lang, cp] : probes) {
            wchar_t sub[128];
            std::swprintf(sub, ARRAYSIZE(sub), L"\\StringFileInfo\\%04x%04x\\%ls", lang, cp, key);
            void* val = nullptr;
            UINT chars = 0;
            if (api.query(buf.data(), sub, &val, &chars) && val && chars > 1) {
                std::wstring s(static_cast<const wchar_t*>(val), chars);
                while (!s.empty() && s.back() == L'\0') s.pop_back();
                if (!s.empty()) {
                    rows.emplace_back(key, std::move(s));
                    break;
                }
            }
        }
    }
}

inline std::wstring ReadEmbeddedSignerSubject(const std::wstring& path) {
    static CryptDynApi api;
    if (!api.ready) return {};
    HCERTSTORE store = nullptr;
    HCRYPTMSG msg = nullptr;
    DWORD encoding = 0, content_type = 0, format_type = 0;
    constexpr DWORD kPkcs7SignedEmbeddedFlag = 1u << 10; // CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBEDDED
    if (!api.query_obj(CERT_QUERY_OBJECT_FILE, path.c_str(),
                       kPkcs7SignedEmbeddedFlag,
                       CERT_QUERY_FORMAT_FLAG_BINARY, 0, &encoding, &content_type,
                       &format_type, &store, &msg, nullptr)) {
        return {};
    }
    std::wstring signer;
    if (store) {
        PCCERT_CONTEXT best = nullptr;
        PCCERT_CONTEXT cur = nullptr;
        while ((cur = api.enum_certs(store, cur)) != nullptr) {
            // Prefer a non-CA leaf certificate with Code Signing / common name
            wchar_t name[256]{};
            if (api.get_name(cur, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, ARRAYSIZE(name)) > 1) {
                if (signer.empty()) signer = name;
                BYTE usage = 0;
                if (api.key_usage &&
                    api.key_usage(X509_ASN_ENCODING, cur->pCertInfo, &usage, 1) &&
                    (usage & CERT_DIGITAL_SIGNATURE_KEY_USAGE)) {
                    signer = name;
                    if (best) api.free_cert(best);
                    best = nullptr;
                    break;
                }
            }
        }
        if (cur) api.free_cert(cur);
        api.close_store(store, 0);
    }
    if (msg) api.close_msg(msg);
    return signer;
}

inline bool BuildPeDocument(const std::wstring& path, std::wstring& out, uint32_t& bytes_read, bool& truncated) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    const bool size_ok = GetFileSizeEx(f, &fsz) && fsz.QuadPart >= 64;
    const size_t cap = 64u * 1024u;
    std::vector<uint8_t> head;
    if (size_ok) {
        const DWORD want = static_cast<DWORD>((std::min<uint64_t>)(static_cast<uint64_t>(fsz.QuadPart), cap));
        head.resize(want);
        DWORD got = 0;
        if (!ReadFile(f, head.data(), want, &got, nullptr) || got < 64) head.clear();
        else head.resize(got);
    }
    CloseHandle(f);
    if (head.size() < 64 || head[0] != 'M' || head[1] != 'Z') return false;

    const uint32_t pe_off = ReadU32(head.data() + 0x3C);
    if (pe_off < 0x40 || static_cast<uint64_t>(pe_off) + 24u > head.size()) return false;
    if (memcmp(head.data() + pe_off, "PE\0\0", 4) != 0) return false;

    const uint8_t* coff = head.data() + pe_off + 4;
    const uint16_t machine = ReadU16(coff + 0);
    const uint16_t sections = ReadU16(coff + 2);
    const uint32_t timestamp = ReadU32(coff + 4);
    const uint16_t opt_size = ReadU16(coff + 16);
    const uint16_t chars = ReadU16(coff + 18);

    const size_t opt_at = static_cast<size_t>(pe_off) + 24u;
    if (opt_at + 2u > head.size()) return false;
    const uint16_t opt_magic = ReadU16(head.data() + opt_at);
    const bool pe64 = opt_magic == 0x020Bu;
    const bool pe32 = opt_magic == 0x010Bu;
    if (!pe64 && !pe32) return false;
    if (opt_at + opt_size > head.size()) return false;

    uint16_t subsystem = 0, dll_chars = 0;
    uint32_t rva_count = 0;
    bool has_clr = false;
    if (pe32 && opt_size >= 96) {
        subsystem = ReadU16(head.data() + opt_at + 68);
        dll_chars = ReadU16(head.data() + opt_at + 70);
        rva_count = ReadU32(head.data() + opt_at + 92);
        if (rva_count >= 15 && opt_size >= 96 + 15 * 8) {
            has_clr = ReadU32(head.data() + opt_at + 96 + 14 * 8) != 0;
        }
    } else if (pe64 && opt_size >= 112) {
        subsystem = ReadU16(head.data() + opt_at + 68);
        dll_chars = ReadU16(head.data() + opt_at + 70);
        rva_count = ReadU32(head.data() + opt_at + 108);
        if (rva_count >= 15 && opt_size >= 112 + 15 * 8) {
            has_clr = ReadU32(head.data() + opt_at + 112 + 14 * 8) != 0;
        }
    }

    auto arch_name = [machine]() -> std::wstring {
        switch (machine) {
        case 0x8664: return L"x64 (AMD64)";
        case 0x014C: return L"x86 (i386)";
        case 0xAA64: return L"ARM64";
        case 0x01C4: return L"ARM Thumb-2";
        default: {
            wchar_t b[24];
            std::swprintf(b, ARRAYSIZE(b), L"0x%04X", machine);
            return b;
        }
        }
    };
    auto sub_name = [subsystem]() -> std::wstring {
        switch (subsystem) {
        case 1: return L"Native / Driver";
        case 2: return L"Windows GUI";
        case 3: return L"Windows Console";
        case 10: case 11: case 12: return L"EFI";
        default: return std::to_wstring(subsystem);
        }
    };

    std::wstring sec_flags;
    auto add_flag = [&](const wchar_t* label) {
        if (!sec_flags.empty()) sec_flags += L", ";
        sec_flags += label;
    };
    if (dll_chars & 0x0040) add_flag(L"ASLR");
    if (dll_chars & 0x0020) add_flag(L"High-Entropy VA");
    if (dll_chars & 0x0100) add_flag(L"DEP/NX");
    if (dll_chars & 0x4000) add_flag(L"Control Flow Guard");
    if (sec_flags.empty()) sec_flags = L"None";

    std::vector<std::pair<std::wstring, std::wstring>> rows;
    rows.emplace_back(L"Format", pe64 ? L"PE32+ (64-bit)" : L"PE32 (32-bit)");
    rows.emplace_back(L"Architecture", arch_name());
    rows.emplace_back(L"Image Role", (chars & 0x2000) ? L"Dynamic Link Library (DLL)" : L"Executable Image (EXE)");
    rows.emplace_back(L"Subsystem", sub_name());
    rows.emplace_back(L"Runtime", has_clr ? L".NET / CLR Managed" : L"Native Binary");
    rows.emplace_back(L"File Size", FormatBytes(static_cast<uint64_t>(fsz.QuadPart)));
    rows.emplace_back(L"Build Time", FormatUnixUtc(timestamp));
    rows.emplace_back(L"Sections", std::to_wstring(sections));
    rows.emplace_back(L"Mitigations", sec_flags);

    const std::wstring signer = ReadEmbeddedSignerSubject(path);
    rows.emplace_back(L"Digital Signature", signer.empty() ? L"Unsigned" : (L"Signed (" + signer + L")"));
    ReadPeVersionStrings(path, rows);

    DocPayload doc(256u * 1024u);
    doc.Record(L"M\tapp\t" + arch_name());
    doc.Begin(L'h', L"1");
    doc.Text(FileNameOf(path));
    doc.End();
    EmitKvTable(doc, rows);

    out = std::move(doc.str());
    bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(static_cast<uint64_t>(fsz.QuadPart), 0xFFFFFFFFull));
    truncated = false;
    return true;
}

inline std::pair<std::wstring, std::wstring> MapMsiPropName(uint32_t prop_id) {
    switch (prop_id) {
    case 2: return {L"Title", L""};
    case 3: return {L"Subject", L""};
    case 4: return {L"Author", L""};
    case 5: return {L"Keywords", L""};
    case 6: return {L"Comments", L""};
    case 7: return {L"Platform / Template", L""};
    case 9: return {L"Package Code (UUID)", L""};
    case 14: return {L"Page / Word Count", L""};
    case 18: return {L"Creating Application", L""};
    default: return {L"", L""};
    }
}

inline bool BuildMsiDocument(const std::wstring& path, std::wstring& out, uint32_t& bytes_read, bool& truncated) {
    CompoundFile cf;
    if (!cf.Open(path)) return false;
    std::vector<uint8_t> stream;
    if (!cf.ReadStream(L"\x0005SummaryInformation", 512u * 1024u, stream, true) || stream.size() < 48) {
        return false;
    }
    if (ReadU16(stream.data()) != 0xFFFEu) return false;
    const uint32_t num_sections = ReadU32(stream.data() + 24);
    if (num_sections == 0 || 28 + 20 > stream.size()) return false;
    const uint32_t sec_off = ReadU32(stream.data() + 28 + 16);
    if (sec_off + 8 > stream.size()) return false;
    const uint32_t prop_count = (std::min<uint32_t>)(ReadU32(stream.data() + sec_off + 4), 128u);
    if (sec_off + 8 + static_cast<size_t>(prop_count) * 8 > stream.size()) return false;

    uint32_t codepage = CP_ACP;
    std::vector<std::pair<uint32_t, uint32_t>> ids_offs;
    ids_offs.reserve(prop_count);
    for (uint32_t i = 0; i < prop_count; ++i) {
        const uint32_t id = ReadU32(stream.data() + sec_off + 8 + i * 8);
        const uint32_t rel = ReadU32(stream.data() + sec_off + 12 + i * 8);
        ids_offs.emplace_back(id, rel);
        if (id == 1 && static_cast<uint64_t>(sec_off) + rel + 8 <= stream.size()) {
            const uint32_t vt = ReadU32(stream.data() + sec_off + rel);
            if (vt == 2 || vt == 3) {
                codepage = static_cast<uint32_t>(ReadU16(stream.data() + sec_off + rel + 4));
            }
        }
    }

    std::vector<std::pair<std::wstring, std::wstring>> rows;
    rows.emplace_back(L"Package Type", L"Windows Installer (MSI)");
    for (const auto& [id, rel] : ids_offs) {
        auto label = MapMsiPropName(id).first;
        if (label.empty()) continue;
        const size_t at = static_cast<size_t>(sec_off) + rel;
        if (at + 8 > stream.size()) continue;
        const uint32_t vt = ReadU32(stream.data() + at);
        std::wstring value;
        if (vt == 30) { // VT_LPSTR
            const uint32_t len = ReadU32(stream.data() + at + 4);
            if (len > 0 && at + 8 + len <= stream.size()) {
                std::string raw(reinterpret_cast<const char*>(stream.data() + at + 8), len);
                while (!raw.empty() && raw.back() == '\0') raw.pop_back();
                const int wchars = MultiByteToWideChar(codepage == 65001 ? CP_UTF8 : CP_ACP, 0,
                    raw.data(), static_cast<int>(raw.size()), nullptr, 0);
                if (wchars > 0) {
                    value.resize(static_cast<size_t>(wchars));
                    MultiByteToWideChar(codepage == 65001 ? CP_UTF8 : CP_ACP, 0,
                        raw.data(), static_cast<int>(raw.size()), value.data(), wchars);
                } else {
                    value = AsciiToWide(raw);
                }
            }
        } else if (vt == 31) { // VT_LPWSTR
            const uint32_t chars = ReadU32(stream.data() + at + 4);
            if (chars > 0 && at + 8 + static_cast<size_t>(chars) * 2 <= stream.size()) {
                for (uint32_t k = 0; k < chars; ++k) {
                    const wchar_t ch = static_cast<wchar_t>(ReadU16(stream.data() + at + 8 + k * 2));
                    if (ch == L'\0') break;
                    value.push_back(ch);
                }
            }
        } else if (vt == 2 || vt == 3 || vt == 19) { // I2/I4/UI4
            value = std::to_wstring(vt == 2 ? ReadU16(stream.data() + at + 4) : ReadU32(stream.data() + at + 4));
        }
        if (!value.empty()) rows.emplace_back(std::move(label), std::move(value));
    }
    const std::wstring signer = ReadEmbeddedSignerSubject(path);
    rows.emplace_back(L"Digital Signature", signer.empty() ? L"Unsigned" : (L"Signed (" + signer + L")"));

    DocPayload doc(128u * 1024u);
    doc.Record(L"M\tapp\tMSI");
    doc.Begin(L'h', L"1");
    doc.Text(FileNameOf(path));
    doc.End();
    EmitKvTable(doc, rows);

    out = std::move(doc.str());
    bytes_read = static_cast<uint32_t>(stream.size());
    truncated = false;
    return true;
}

inline bool BuildAppxDocument(const std::wstring& path, std::wstring& out, uint32_t& bytes_read, bool& truncated) {
    std::vector<unsigned char> xml_bytes;
    const bool bundle = !ReadZipEntry(path, "AppxManifest.xml", 2u * 1024u * 1024u, xml_bytes, nullptr);
    if (bundle && !ReadZipEntry(path, "AppxMetadata/AppxBundleManifest.xml", 2u * 1024u * 1024u, xml_bytes, nullptr)) {
        return false;
    }
    const std::wstring xml = DecodeDocumentText(xml_bytes);
    if (xml.empty()) return false;

    std::wstring pkg_name, pkg_version, pkg_publisher, pkg_arch;
    std::wstring display_name, publisher_display, description;
    std::vector<std::wstring> capabilities;

    XmlPull pull(xml, false);
    for (auto kind = pull.Next(); kind != XmlPull::Eof; kind = pull.Next()) {
        if (kind != XmlPull::Open) continue;
        const std::wstring& tag = pull.name();
        if (tag == L"Identity") {
            if (pkg_name.empty()) pkg_name = pull.Attr(L"Name");
            if (pkg_version.empty()) pkg_version = pull.Attr(L"Version");
            if (pkg_publisher.empty()) pkg_publisher = pull.Attr(L"Publisher");
            if (pkg_arch.empty()) pkg_arch = pull.Attr(L"ProcessorArchitecture");
        } else if (tag == L"DisplayName" || tag == L"PublisherDisplayName" || tag == L"Description") {
            std::wstring text;
            if (!pull.self_closing()) {
                for (auto inner = pull.Next(); inner != XmlPull::Eof && inner != XmlPull::Close; inner = pull.Next()) {
                    if (inner == XmlPull::Text) text += pull.text();
                }
            }
            if (tag == L"DisplayName" && display_name.empty()) display_name = text;
            else if (tag == L"PublisherDisplayName" && publisher_display.empty()) publisher_display = text;
            else if (tag == L"Description" && description.empty()) description = text;
        } else if (tag == L"Capability" || tag == L"DeviceCapability") {
            auto cap = pull.Attr(L"Name");
            if (!cap.empty() && capabilities.size() < 40) capabilities.push_back(std::move(cap));
        }
    }

    std::vector<std::pair<std::wstring, std::wstring>> rows;
    rows.emplace_back(L"Package Type", bundle ? L"Windows App Bundle" : L"Windows App Package (MSIX/APPX)");
    if (!display_name.empty()) rows.emplace_back(L"Display Name", display_name);
    if (!pkg_name.empty()) rows.emplace_back(L"Identity Name", pkg_name);
    if (!pkg_version.empty()) rows.emplace_back(L"Version", pkg_version);
    if (!pkg_arch.empty()) rows.emplace_back(L"Architecture", pkg_arch);
    if (!publisher_display.empty()) rows.emplace_back(L"Publisher", publisher_display);
    if (!pkg_publisher.empty()) rows.emplace_back(L"Publisher DN", pkg_publisher);
    if (!description.empty()) rows.emplace_back(L"Description", description);

    DocPayload doc(128u * 1024u);
    doc.Record(L"M\tapp\t" + (pkg_arch.empty() ? std::wstring(L"MSIX") : pkg_arch));
    doc.Begin(L'h', L"1");
    doc.Text(display_name.empty() ? FileNameOf(path) : display_name);
    doc.End();
    EmitKvTable(doc, rows);
    if (!capabilities.empty()) {
        doc.Begin(L'h', L"2");
        doc.Text(L"Capabilities");
        doc.End();
        for (const auto& cap : capabilities) {
            doc.Begin(L'l', {}, 0, 0, L"u");
            doc.Text(cap, kDocCode);
            doc.End();
        }
    }

    out = std::move(doc.str());
    bytes_read = static_cast<uint32_t>(xml_bytes.size());
    truncated = false;
    return true;
}

inline bool BuildApkDocument(const std::wstring& path, std::wstring& out, uint32_t& bytes_read, bool& truncated) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz{};
    const bool size_ok = GetFileSizeEx(f, &fsz) && fsz.QuadPart >= 22;
    if (!size_ok) { CloseHandle(f); return false; }

    // Scan ZIP End-of-Central-Directory from file tail (bounded 66 KiB read).
    const uint64_t file_size = static_cast<uint64_t>(fsz.QuadPart);
    const DWORD tail_len = static_cast<DWORD>((std::min<uint64_t>)(file_size, 66u * 1024u));
    std::vector<uint8_t> tail(tail_len);
    LARGE_INTEGER seek{};
    seek.QuadPart = static_cast<LONGLONG>(file_size - tail_len);
    DWORD got = 0;
    const bool tail_ok = SetFilePointerEx(f, seek, nullptr, FILE_BEGIN) &&
                         ReadFile(f, tail.data(), tail_len, &got, nullptr) && got == tail_len;
    if (!tail_ok) { CloseHandle(f); return false; }

    size_t eocd = std::string::npos;
    for (size_t i = tail.size() - 22; ; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) { CloseHandle(f); return false; }
    const uint32_t cd_size = ReadU32(tail.data() + eocd + 12);
    const uint32_t cd_off = ReadU32(tail.data() + eocd + 16);
    if (cd_size == 0 || cd_size > 16u * 1024u * 1024u || static_cast<uint64_t>(cd_off) + cd_size > file_size) {
        CloseHandle(f);
        return false;
    }
    std::vector<uint8_t> cd(cd_size);
    seek.QuadPart = static_cast<LONGLONG>(cd_off);
    got = 0;
    const bool cd_ok = SetFilePointerEx(f, seek, nullptr, FILE_BEGIN) &&
                       ReadFile(f, cd.data(), cd_size, &got, nullptr) && got == cd_size;
    CloseHandle(f);
    if (!cd_ok) return false;

    bool has_manifest = false;
    uint32_t dex_count = 0;
    uint32_t entry_count = 0;
    uint64_t uncomp_total = 0;
    std::vector<std::string> abis;
    std::vector<std::string> certs;

    size_t pos = 0;
    while (pos + 46 <= cd.size()) {
        if (ReadU32(cd.data() + pos) != 0x02014B50u) break;
        const uint32_t uncomp = ReadU32(cd.data() + pos + 24);
        const uint16_t name_len = ReadU16(cd.data() + pos + 28);
        const uint16_t extra_len = ReadU16(cd.data() + pos + 30);
        const uint16_t comment_len = ReadU16(cd.data() + pos + 32);
        if (pos + 46 + name_len + extra_len + comment_len > cd.size()) break;
        std::string_view name(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        pos += 46u + name_len + extra_len + comment_len;
        ++entry_count;
        uncomp_total += uncomp;

        if (name == "AndroidManifest.xml") has_manifest = true;
        else if (name.starts_with("classes") && name.ends_with(".dex")) ++dex_count;
        else if (name.starts_with("lib/")) {
            const size_t slash2 = name.find('/', 4);
            if (slash2 != std::string_view::npos && slash2 > 4) {
                std::string abi(name.substr(4, slash2 - 4));
                if (std::find(abis.begin(), abis.end(), abi) == abis.end()) abis.push_back(std::move(abi));
            }
        } else if (name.starts_with("META-INF/") &&
                   (name.ends_with(".RSA") || name.ends_with(".DSA") || name.ends_with(".EC"))) {
            certs.emplace_back(name);
        }
    }
    if (!has_manifest && dex_count == 0) return false;

    std::wstring abi_list;
    for (size_t i = 0; i < abis.size(); ++i) {
        if (i > 0) abi_list += L", ";
        abi_list += AsciiToWide(abis[i]);
    }
    if (abi_list.empty()) abi_list = L"Architecture-Independent (DEX only)";

    std::vector<std::pair<std::wstring, std::wstring>> rows;
    rows.emplace_back(L"Package Type", L"Android Package (APK)");
    rows.emplace_back(L"Package Size", FormatBytes(file_size));
    rows.emplace_back(L"Uncompressed Size", FormatBytes(uncomp_total));
    rows.emplace_back(L"Archive Entries", std::to_wstring(entry_count));
    rows.emplace_back(L"DEX Bytecode Files", std::to_wstring(dex_count));
    rows.emplace_back(L"Native ABIs", abi_list);
    rows.emplace_back(L"Signing Certs", certs.empty() ? L"V2/V3 APK Signature or Unsigned" : AsciiToWide(certs[0]));

    DocPayload doc(128u * 1024u);
    doc.Record(L"M\tapp\tAPK");
    doc.Begin(L'h', L"1");
    doc.Text(FileNameOf(path));
    doc.End();
    EmitKvTable(doc, rows);

    out = std::move(doc.str());
    bytes_read = static_cast<uint32_t>((std::min<uint64_t>)(file_size, 0xFFFFFFFFull));
    truncated = false;
    return true;
}

} // namespace app_detail

inline bool MakeAppPackageDocument(const std::wstring& path, std::wstring_view extension,
                                   std::wstring& out, uint32_t& bytes_read, bool& truncated) {
    out.clear();
    bytes_read = 0;
    truncated = false;
    if (extension == L".exe" || extension == L".dll" || extension == L".sys" ||
        extension == L".ocx" || extension == L".scr") {
        return app_detail::BuildPeDocument(path, out, bytes_read, truncated);
    }
    if (extension == L".msi" || extension == L".msp") {
        return app_detail::BuildMsiDocument(path, out, bytes_read, truncated);
    }
    if (extension == L".appx" || extension == L".msix" ||
        extension == L".appxbundle" || extension == L".msixbundle") {
        return app_detail::BuildAppxDocument(path, out, bytes_read, truncated);
    }
    if (extension == L".apk") {
        return app_detail::BuildApkDocument(path, out, bytes_read, truncated);
    }
    return false;
}

} // namespace pulse::preview
