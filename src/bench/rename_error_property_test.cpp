#include "../ops/ops_error.h"
#include "../ops/ops_manager.h"
#include "../common/rename_filename.h"
#include "../common/rename_identity.h"
#include "../common/path_utils.h"
#include "../common/localization.h"
#include <windows.h>
#include <sherrors.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace pulse;
using namespace pulse::ops;

namespace {
int failures = 0;

void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}

bool Contains(const std::wstring& haystack, const wchar_t* needle) {
    return haystack.find(needle) != std::wstring::npos;
}

bool FriendlyText(const std::wstring& text) {
    return !text.empty() &&
        !Contains(text, L"\u8FDE\u5230\u7CFB\u7EDF\u4E0A\u7684\u8BBE\u5907\u6CA1\u6709\u53D1\u6325\u4F5C\u7528") &&
        !Contains(text, L"A device attached to the system is not functioning") &&
        !Contains(text, L"\u64CD\u4F5C\u6210\u529F\u5B8C\u6210") &&
        !Contains(text, L"The operation completed successfully");
}

RenameFilenameIssue ReferenceRenameFilenameProblem(const std::wstring& name) {
    if (name.empty()) return RenameFilenameIssue::Empty;
    for (const auto c : name)
        if (c < 32 || std::wstring_view(L"\\/:*?\"<>|").find(c) != std::wstring_view::npos)
            return RenameFilenameIssue::InvalidCharacter;
    if (name.back() == L'.' || name.back() == L' ') return RenameFilenameIssue::TrailingDotOrSpace;
    std::wstring stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    for (auto& c : stem) c = static_cast<wchar_t>(std::towupper(c));
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        stem == L"CONIN$" || stem == L"CONOUT$") return RenameFilenameIssue::Reserved;
    if (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
        ((stem[3] >= L'1' && stem[3] <= L'9') || stem[3] == L'\u00b9' || stem[3] == L'\u00b2' || stem[3] == L'\u00b3'))
        return RenameFilenameIssue::Reserved;
    return RenameFilenameIssue::None;
}

bool WaitOp(OpsManager& ops, uint64_t before) {
    const auto deadline = GetTickCount64() + 15000;
    while (GetTickCount64() < deadline) {
        if (ops.Status().completed_ops > before && !ops.Status().active) return true;
        Sleep(2);
    }
    return false;
}

bool ExactName(const std::wstring& full_path) {
    const std::wstring api = path::ExtendForApi(full_path);
    WIN32_FIND_DATAW data{};
    HANDLE h = FindFirstFileW(api.c_str(), &data);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    const size_t slash = full_path.find_last_of(L"\\/");
    const std::wstring leaf = slash == std::wstring::npos ? full_path : full_path.substr(slash + 1);
    return leaf == data.cFileName;
}

uint64_t ReadFileId(const std::wstring& full_path) {
    const std::wstring api = path::ExtendForApi(full_path);
    HANDLE h = CreateFileW(api.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    CloseHandle(h);
    return ok ? ((static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) : 0;
}

std::wstring RawFormatMessage(DWORD code) {
    wchar_t* raw = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<wchar_t*>(&raw), 0, nullptr);
    std::wstring text = raw ? raw : L"";
    if (raw) LocalFree(raw);
    return text;
}
} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const HINSTANCE self = GetModuleHandleW(nullptr);
    l10n::Initialize(self, L"zh-CN");

    // P1: Facility isolation and no synthetic ERROR_GEN_FAILURE (31)
    {
        Check(NormalizeHResult(static_cast<HRESULT>(0x80270027L)).kind == OpsErrorKind::SharingViolation &&
              NormalizeHResult(static_cast<HRESULT>(0x80270027L)).win32 == ERROR_SHARING_VIOLATION,
              "P1a: COPYENGINE_E_SHARING_VIOLATION_SRC maps to SharingViolation (not ERROR_HANDLE_DISK_FULL)");
        Check(NormalizeHResult(E_FAIL).kind == OpsErrorKind::Unknown &&
              NormalizeHResult(E_FAIL).win32 == ERROR_SUCCESS,
              "P1b: E_FAIL stays Unknown with win32=0 (never ERROR_GEN_FAILURE)");
        Check(NormalizeHResult(E_NOTIMPL).kind == OpsErrorKind::NotSupported &&
              NormalizeHResult(E_ABORT).kind == OpsErrorKind::Cancelled &&
              NormalizeHResult(STG_E_INVALIDNAME).kind == OpsErrorKind::InvalidName &&
              NormalizeHResult(static_cast<HRESULT>(0x80070000L)).win32 == ERROR_SUCCESS,
              "P1c: COM/Storage HRESULTs and malformed 0x80070000 never produce fake Win32 codes");

        std::mt19937 rng(0x5EED1234u);
        bool fuzzed_ok = true;
        for (int i = 0; i < 50000; ++i) {
            uint32_t fac = rng() & 0x7FFu;
            if (fac == FACILITY_WIN32 || fac == FACILITY_SHELL || fac == FACILITY_STORAGE) fac += 3u;
            const uint32_t raw_hr = 0x80000000u | (fac << 16) | (rng() & 0xFFFFu);
            const HRESULT hr = static_cast<HRESULT>(raw_hr);
            const NormalizedError norm = NormalizeHResult(hr);
            if (hr != E_ABORT && hr != E_NOTIMPL) {
                if (norm.kind != OpsErrorKind::Unknown || norm.win32 != ERROR_SUCCESS) {
                    fuzzed_ok = false;
                    break;
                }
            }
        }
        Check(fuzzed_ok, "P1d: 50,000 random non-Win32/Shell/Storage HRESULTs never fabricate Win32 errors");
    }

    // P2: Exhaustive friendly text & zero-leak checks across locales
    {
        bool p2_ok = true;
        const OpFailureContext contexts[]{OpFailureContext::Rename, OpFailureContext::Create, OpFailureContext::Transfer};
        for (const wchar_t* lang : {L"zh-CN", L"en-US", L"zh-TW"}) {
            l10n::SetLanguage(lang);
            for (const OpFailureContext ctx : contexts) {
                for (DWORD code = 0; code <= 2048; ++code) {
                    const std::wstring text = FormatWin32OpFailureText(ctx, code);
                    if (!FriendlyText(text)) { p2_ok = false; break; }
                }
                for (const HRESULT hr : {E_FAIL, E_INVALIDARG, E_NOTIMPL, E_ACCESSDENIED, E_UNEXPECTED,
                                         static_cast<HRESULT>(0x80270027L), static_cast<HRESULT>(0x80270021L),
                                         static_cast<HRESULT>(0x80270032L), static_cast<HRESULT>(0x8007001FL),
                                         static_cast<HRESULT>(STG_E_INVALIDNAME)}) {
                    const std::wstring text = FormatOpFailureText(ctx, hr);
                    if (!FriendlyText(text)) { p2_ok = false; break; }
                }
            }
        }
        l10n::SetLanguage(L"zh-CN");
        Check(p2_ok, "P2: 0..2048 Win32 codes & COM/Shell/Storage HRESULTs across zh-CN/en-US/zh-TW never emit cryptic device text or code-0 success text");
    }

    // P3 & P4: Long paths (>280 chars), Same-name no-op, Case-only rename
    {
        namespace fs = std::filesystem;
        const std::wstring pid_tag = std::to_wstring(GetCurrentProcessId());
        const fs::path base = fs::absolute(fs::path(L"bench_data") / (L"rename-prop-" + pid_tag));
        fs::create_directories(base);
        // Build nested tree past 280 chars without manual \\?\ from caller.
        std::wstring deep = base.wstring();
        for (int i = 0; i < 8; ++i) deep += L"\\subsegment_thirty_chars_abcdefg_" + std::to_wstring(i);
        fs::create_directories(path::ExtendForApi(deep));
        Check(deep.size() > 280, "P3 setup: unprefixed deep path exceeds 280 chars");

        OpsManager ops;
        ops.Start([] {}, false);

        // CreateFolder + CreateTextFile on >280-char path
        {
            const std::wstring new_dir = deep + L"\\created_folder";
            const auto b1 = ops.Status().completed_ops;
            OpRequest req; req.type = OpType::CreateFolder; req.sources = {new_dir};
            ops.Submit(req);
            Check(WaitOp(ops, b1) && ops.Status().phase == OpPhase::Completed &&
                  GetFileAttributesW(path::ExtendForApi(new_dir).c_str()) != INVALID_FILE_ATTRIBUTES,
                  "P3a: OpsManager CreateFolder succeeds on >280-char path");

            const std::wstring f1 = deep + L"\\Alpha.txt";
            const auto b2 = ops.Status().completed_ops;
            OpRequest cf; cf.type = OpType::CreateTextFile; cf.sources = {f1};
            ops.Submit(cf);
            Check(WaitOp(ops, b2) && ops.Status().phase == OpPhase::Completed &&
                  GetFileAttributesW(path::ExtendForApi(f1).c_str()) != INVALID_FILE_ATTRIBUTES,
                  "P3b: OpsManager CreateTextFile succeeds on >280-char path");

            // Write content to f1
            {
                HANDLE h = CreateFileW(path::ExtendForApi(f1).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                DWORD w = 0; const char msg[] = "deep-payload";
                if (h != INVALID_HANDLE_VALUE) { WriteFile(h, msg, sizeof(msg) - 1, &w, nullptr); CloseHandle(h); }
            }

            // Rename + Undo on >280-char path
            const std::wstring f1_renamed = deep + L"\\Beta.txt";
            const auto b3 = ops.Status().completed_ops;
            OpRequest rn; rn.type = OpType::Rename; rn.sources = {f1}; rn.new_name = L"Beta.txt";
            ops.Submit(rn);
            Check(WaitOp(ops, b3) && ops.Status().phase == OpPhase::Completed &&
                  ExactName(f1_renamed) && GetFileAttributesW(path::ExtendForApi(f1).c_str()) == INVALID_FILE_ATTRIBUTES,
                  "P3c: OpsManager Rename succeeds on >280-char path");

            // RenameIdentified on >280-char path
            RenameIdentity id{};
            const DWORD cap_err = CaptureRenameIdentity(f1_renamed, id);
            const std::wstring f1_id = deep + L"\\Gamma.txt";
            const DWORD ren_err = cap_err ? cap_err : RenameIdentified(f1_renamed, L"Gamma.txt", id);
            Check(cap_err == ERROR_SUCCESS && ren_err == ERROR_SUCCESS && ExactName(f1_id),
                  "P3d: CaptureRenameIdentity + RenameIdentified succeeds on >280-char path");

            // Collision on >280-char path with KeepBoth
            const std::wstring occupant = deep + L"\\Occupant.txt";
            const auto b4 = ops.Status().completed_ops;
            OpRequest cf2; cf2.type = OpType::CreateTextFile; cf2.sources = {occupant};
            ops.Submit(cf2); WaitOp(ops, b4);
            const auto b5 = ops.Status().completed_ops;
            OpRequest rn_keep; rn_keep.type = OpType::Rename; rn_keep.collision_policy = CollisionPolicy::KeepBoth;
            rn_keep.sources = {f1_id}; rn_keep.new_name = L"Occupant.txt";
            ops.Submit(rn_keep);
            Check(WaitOp(ops, b5) && ops.Status().phase == OpPhase::Completed &&
                  ExactName(deep + L"\\Occupant (2).txt") && ExactName(occupant),
                  "P3e: KeepBoth rename numbers cleanly without overwrite on >280-char path");

            // Undo long-path rename
            const auto b6 = ops.Status().completed_ops;
            ops.Undo();
            Check(WaitOp(ops, b6) && ops.Status().phase == OpPhase::Completed && ExactName(f1_id),
                  "P3f: Undo restores previous long-path name");

            // P4: Same-name no-op (existing & missing) + case-only rename
            const uint64_t id_before = ReadFileId(f1_id);
            const auto b7 = ops.Status().completed_ops;
            OpRequest noop; noop.type = OpType::Rename; noop.sources = {f1_id}; noop.new_name = L"Gamma.txt";
            ops.Submit(noop);
            Check(WaitOp(ops, b7) && ops.Status().phase == OpPhase::Completed &&
                  ExactName(f1_id) && ReadFileId(f1_id) == id_before,
                  "P4a: Existing file exact same-name rename is a safe no-op preserving file identity");

            const std::wstring f1_lower = deep + L"\\gamma.txt";
            const auto b8 = ops.Status().completed_ops;
            OpRequest casern; casern.type = OpType::Rename; casern.sources = {f1_id}; casern.new_name = L"gamma.txt";
            ops.Submit(casern);
            Check(WaitOp(ops, b8) && ops.Status().phase == OpPhase::Completed && ExactName(f1_lower),
                  "P4b: Case-only rename still hits filesystem and changes spelling");

            const std::wstring vanished = deep + L"\\does_not_exist.txt";
            const auto b9 = ops.Status().completed_ops;
            OpRequest missing_noop; missing_noop.type = OpType::Rename; missing_noop.sources = {vanished};
            missing_noop.new_name = L"does_not_exist.txt";
            ops.Submit(missing_noop);
            Check(WaitOp(ops, b9) && ops.Status().phase == OpPhase::Failed &&
                  ops.Status().last_error_hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND),
                  "P4c: Vanished file exact same-name rename fails with ERROR_FILE_NOT_FOUND");
        }
        ops.Stop();
        std::error_code ec;
        fs::remove_all(path::ExtendForApi(base.wstring()), ec);
    }

    // P5: 20,000 randomized fuzz strings + exhaustive reserved names oracle equivalence
    {
        bool p5_ok = true;
        const wchar_t* fixed_cases[]{
            L"", L" ", L".", L"..", L"a.", L"a ", L"CON", L"con", L"CoN.txt", L"CONIN$", L"CONIN$.log",
            L"CONOUT$", L"conout$ .txt", L"PRN", L"AUX", L"NUL", L"COM0", L"COM1", L"com9", L"COM\u00b9",
            L"COM\u00b2.txt", L"LPT\u00b3", L"CON1", L"PRN2", L"a\\b", L"a/b", L"a:b", L"a*b", L"a?b",
            L"a\"b", L"a<b>c|d", std::wstring(1, L'\0').c_str(), L"valid_name.txt", L"\u4E2D\u6587\u540D\u79F0.dng",
        };
        for (const auto* s : fixed_cases) {
            std::wstring ws(s);
            if (RenameFilenameProblem(ws) != ReferenceRenameFilenameProblem(ws)) { p5_ok = false; break; }
        }
        std::wstring with_nul = L"abc"; with_nul.push_back(L'\0'); with_nul += L"def";
        if (RenameFilenameProblem(with_nul) != ReferenceRenameFilenameProblem(with_nul)) p5_ok = false;

        std::mt19937 rng(0xCAFEBABEu);
        const std::wstring alphabet = L"abcdefconpruxltm1239.$ \\/:*?\"<>|\u00b9\u00b2\u00b3\u4E2D";
        for (int i = 0; i < 20000 && p5_ok; ++i) {
            const size_t len = rng() % 18;
            std::wstring s;
            s.reserve(len);
            for (size_t j = 0; j < len; ++j) s.push_back(alphabet[rng() % alphabet.size()]);
            if (RenameFilenameProblem(s) != ReferenceRenameFilenameProblem(s)) p5_ok = false;
        }
        Check(p5_ok, "P5: Zero-alloc RenameFilenameProblem matches oracle across 20,000+ fuzzed inputs");
    }

    // P6: Same-condition microbenchmarks
    {
        volatile size_t sink = 0;
        const DWORD test_codes[]{ERROR_ACCESS_DENIED, ERROR_SHARING_VIOLATION, ERROR_GEN_FAILURE,
                                 ERROR_PATH_NOT_FOUND, ERROR_NOT_READY, ERROR_IO_DEVICE};
        (void)Win32MessageView(ERROR_ACCESS_DENIED); // warm once as in production after first failure

        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 10000; ++i) {
            sink += RawFormatMessage(test_codes[i % std::size(test_codes)]).size();
        }
        const auto t1 = std::chrono::steady_clock::now();
        for (int i = 0; i < 10000; ++i) {
            sink += Win32MessageView(test_codes[i % std::size(test_codes)]).size();
        }
        const auto t2 = std::chrono::steady_clock::now();
        for (int i = 0; i < 10000; ++i) {
            sink += Win32MessageCached(test_codes[i % std::size(test_codes)]).size();
        }
        const auto t3 = std::chrono::steady_clock::now();
        const double raw_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double view_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        const double cached_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();
        std::printf("[METRIC] FormatMessage x10000: raw=%.2f ms vs Win32MessageView=%.3f ms (%.1fx faster), Win32MessageCached=%.3f ms (%.1fx)\n",
                    raw_ms, view_ms, raw_ms / (view_ms > 0.0001 ? view_ms : 0.0001),
                    cached_ms, raw_ms / (cached_ms > 0.0001 ? cached_ms : 0.0001));
        Check(view_ms * 50.0 < raw_ms, "P6a: Win32MessageView is >50x faster than raw FormatMessageW");

        const std::vector<std::wstring> samples{
            L"IMG_2026_0001.dng", L"Report final (2).docx", L"CONOUT$.log", L"desktop_wallpaper_4k.png",
            L"\u9879\u76EE\u6587\u6863_v12.xlsx", L"archive.tar.gz"
        };
        const auto f0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 200000; ++i) {
            sink += static_cast<size_t>(ReferenceRenameFilenameProblem(samples[i % samples.size()]));
        }
        const auto f1 = std::chrono::steady_clock::now();
        for (int i = 0; i < 200000; ++i) {
            sink += static_cast<size_t>(RenameFilenameProblem(samples[i % samples.size()]));
        }
        const auto f2 = std::chrono::steady_clock::now();
        const double ref_fn_ms = std::chrono::duration<double, std::milli>(f1 - f0).count();
        const double fast_fn_ms = std::chrono::duration<double, std::milli>(f2 - f1).count();
        std::printf("[METRIC] RenameFilenameProblem x200000: alloc+towupper=%.2f ms vs zero-alloc=%.2f ms (%.1fx faster)\n",
                    ref_fn_ms, fast_fn_ms, ref_fn_ms / (fast_fn_ms > 0.0001 ? fast_fn_ms : 0.0001));
        Check(fast_fn_ms < ref_fn_ms, "P6b: Zero-alloc RenameFilenameProblem beats allocating reference");
        (void)sink;
    }

    return failures ? 1 : 0;
}
