#include "../app/drop_staging.h"
#include "../common/archiver_temp.h"

#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

using namespace pulse::app;
namespace fsys = std::filesystem;

namespace {
int passed = 0;
int failed = 0;
void Check(bool condition, const wchar_t* name) {
    ++(condition ? passed : failed);
    wprintf(L"[%s] %s\n", condition ? L"PASS" : L"FAIL", name);
}
void Write(const fsys::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}
std::string Read(const fsys::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}
void ForceRemove(const fsys::path& root) {
    std::error_code ec;
    for (auto it = fsys::recursive_directory_iterator(root, ec); !ec && it != fsys::recursive_directory_iterator(); ++it)
        SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
    fsys::remove_all(root, ec);
}
int enum_mode = 0;
int enum_files = 0;
HANDLE WINAPI TestFirst(LPCWSTR pattern, FINDEX_INFO_LEVELS level, LPVOID data,
                       FINDEX_SEARCH_OPS search, LPVOID filter, DWORD flags) {
    if (enum_mode == 1 || (enum_mode == 3 && std::wstring(pattern).find(L"denied") != std::wstring::npos)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    const HANDLE result = FindFirstFileExW(pattern, level, data, search, filter, flags);
    if (result != INVALID_HANDLE_VALUE && static_cast<WIN32_FIND_DATAW*>(data)->cFileName[0] != L'.') ++enum_files;
    return result;
}
BOOL WINAPI TestNext(HANDLE find, LPWIN32_FIND_DATAW data) {
    if (enum_mode == 2 && enum_files > 0) { SetLastError(ERROR_CRC); return FALSE; }
    const BOOL result = FindNextFileW(find, data);
    if (result && data->cFileName[0] != L'.') ++enum_files;
    return result;
}
}  // namespace

int wmain() {
    const fsys::path root = fsys::temp_directory_path() /
        (L"pulse-drop-staging-test-" + std::to_wstring(GetCurrentProcessId()));
    ForceRemove(root);
    const fsys::path temp = root / L"temp";
    const fsys::path stage_root = temp / L"PulseDrop";
    const fsys::path extract = temp / L"7zE44D7D628";
    const fsys::path other = root / L"other";
    fsys::create_directories(extract / L"sub");
    fsys::create_directories(other);
    Write(extract / L"plugin.dll", "plugin bytes");
    Write(extract / L"sub" / L"inner.txt", "inner");
    Write(extract / L"locked.txt", "read only");
    SetFileAttributesW((extract / L"locked.txt").c_str(), FILE_ATTRIBUTE_READONLY);
    Write(other / L"keep.txt", "elsewhere");

    Check(IsTemporaryDropSource((extract / L"plugin.dll").wstring(), temp.wstring(), stage_root.wstring()),
          L"an archive extraction under the temp folder is temporary");
    Check(IsTemporaryDropSource(L"\\\\?\\" + (extract / L"plugin.dll").wstring(), temp.wstring() + L"\\", stage_root.wstring()),
          L"long-path prefixes and trailing separators do not matter");
    Check(!IsTemporaryDropSource((other / L"keep.txt").wstring(), temp.wstring(), stage_root.wstring()),
          L"a source outside the temp folder is not temporary");
    Check(!IsTemporaryDropSource((root / L"temp2" / L"x.txt").wstring(), temp.wstring(), stage_root.wstring()),
          L"a sibling sharing the temp folder's name prefix is not temporary");
    Check(!IsTemporaryDropSource((stage_root / L"1-1-1" / L"x.txt").wstring(), temp.wstring(), stage_root.wstring()),
          L"Pulse's own stage is never staged again");
    Check(!TempDirectory().empty() && TempDirectory().find(L'~') == std::wstring::npos,
          L"the temp folder is reported in long form");

    const std::vector<std::wstring> sources{(extract / L"plugin.dll").wstring(), (extract / L"sub").wstring(),
                                            (other / L"keep.txt").wstring(), (extract / L"locked.txt").wstring()};
    std::vector<std::wstring> staged;
    const bool any = StageDropSources(sources, temp.wstring(), stage_root.wstring(), staged);
    Check(any && staged.size() == 4, L"temporary sources are staged");
    Check(staged[2] == sources[2], L"other sources pass through unchanged");
    const fsys::path staged_dll = staged[0];
    Check(staged[0] != sources[0] && staged_dll.filename() == L"plugin.dll" &&
          staged_dll.parent_path().filename() == L"7zE44D7D628" &&
          staged_dll.parent_path().parent_path().parent_path() == stage_root,
          L"a staged file keeps its name under a folder named like its original parent");

    // The archive manager deletes its extraction once the drop returns.
    ForceRemove(extract);
    Check(!fsys::exists(extract), L"fixture: the archive manager removed its temporary folder");
    Check(Read(staged[0]) == "plugin bytes", L"the staged file survives the archive manager's cleanup");
    Check(Read(fsys::path(staged[1]) / L"inner.txt") == "inner", L"a staged folder keeps its contents");
    Check(Read(staged[3]) == "read only" &&
          (GetFileAttributesW(staged[3].c_str()) & FILE_ATTRIBUTE_READONLY) != 0,
          L"a read-only file is staged as a copy that stays read-only");

    std::vector<std::wstring> untouched;
    Check(!StageDropSources({(other / L"keep.txt").wstring()}, temp.wstring(), stage_root.wstring(), untouched) &&
          untouched.size() == 1 && untouched[0] == (other / L"keep.txt").wstring(),
          L"nothing is staged when no source is temporary");

    const fsys::path fault_source = temp / L"fault-source";
    const fsys::path fault_stage = temp / L"FaultStage";
    fsys::create_directory(fault_source);
    DropStageError error;
    std::vector<std::wstring> fault_staged;
    Check(StageDropSources({fault_source.wstring()}, temp.wstring(), fault_stage.wstring(), fault_staged, &error) &&
          error.code == ERROR_SUCCESS && fsys::is_empty(fault_staged[0]), L"real empty source directory stages successfully");
    SweepDropStages(fault_stage.wstring(), true);
    Write(fault_source / L"first.txt", "prefix copied before enumeration fails");
    Write(fault_source / L"second.txt", "unseen suffix");
    fsys::create_directory(fault_source / L"denied");
    Write(fault_source / L"denied" / L"secret.txt", "deep subtree");
    const DropEnumerationApi api{TestFirst, TestNext};
    for (enum_mode = 1; enum_mode <= 3; ++enum_mode) {
        enum_files = 0;
        const std::vector<std::wstring> batch{(other / L"keep.txt").wstring(), fault_source.wstring()};
        // The directory whose enumeration failed is reported: the dropped root when
        // its first lookup fails, else "denied", which NTFS enumerates first.
        const std::wstring failed_directory = (enum_mode == 1 ? fault_source : fault_source / L"denied").wstring();
        Check(!StageDropSources(batch, temp.wstring(), fault_stage.wstring(), fault_staged, &error, api) &&
              error.code == static_cast<DWORD>(enum_mode == 2 ? ERROR_CRC : ERROR_ACCESS_DENIED) && error.source == failed_directory &&
              fault_staged == batch && fsys::is_empty(fault_stage) && Read(fault_source / L"first.txt").size() > 0,
              L"first/middle/deep enumeration error rejects complete batch and removes partial stage");
    }
    enum_mode = 0;

    // 999999 is not a multiple of four, so no process can have it.
    const fsys::path dead = stage_root / L"999999-1-1";
    fsys::create_directories(dead / L"x");
    Write(dead / L"x" / L"left.txt", "left over");
    const fsys::path unrelated = stage_root / L"notes";
    fsys::create_directories(unrelated);
    SweepDropStages(stage_root.wstring(), false);
    Check(!fsys::exists(dead), L"a stage left by an exited process is swept");
    Check(fsys::exists(staged_dll), L"this process's stage survives the startup sweep");
    Check(fsys::exists(unrelated), L"folders that are not stages are left alone");
    SweepDropStages(stage_root.wstring(), true);
    Check(!fsys::exists(staged_dll.parent_path().parent_path()),
          L"this process's stage, read-only copy included, is removed at exit");

    // Bandizip Mode A: Shift+move stages temp sources before async Move so
    // closing Bandizip mid-transfer cannot lose the extracted file.
    const fsys::path bnz_extract = temp / L"BNZ.7a3f1c2b";
    const fsys::path bnz_dest = root / L"bnz_dest";
    fsys::create_directories(bnz_extract);
    fsys::create_directories(bnz_dest);
    const fsys::path bnz_file = bnz_extract / L"archive.bin";
    Write(bnz_file, "bandizip payload");
    std::vector<std::wstring> bnz_staged;
    const auto bnz_stage_res = SubmitStagedDrop({bnz_file.wstring()}, temp.wstring(), stage_root.wstring(),
                                                [&](const std::vector<std::wstring>& paths) { bnz_staged = paths; });
    ForceRemove(bnz_extract);
    const fsys::path bnz_moved = bnz_dest / L"archive.bin";
    const bool bnz_move_ok = bnz_stage_res && !bnz_stage_res.error && bnz_staged.size() == 1 &&
        MoveFileExW(bnz_staged[0].c_str(), bnz_moved.c_str(), MOVEFILE_COPY_ALLOWED) != 0;
    Check(bnz_move_ok && Read(bnz_moved) == "bandizip payload",
          L"staged Bandizip Mode A source survives cleanup and completes Shift+Move");
    SweepDropStages(stage_root.wstring(), true);

    // Bandizip Mode A with a custom same-volume userTempPath (outside %TEMP%):
    // staging against the BNZ.<hex> root protects the file identically.
    const fsys::path custom_bnz = other / L"BNZ.5a3c9e12";
    fsys::create_directories(custom_bnz);
    const fsys::path custom_file = custom_bnz / L"doc.txt";
    Write(custom_file, "custom temp");
    std::vector<std::wstring> custom_staged;
    const auto custom_res = SubmitStagedDrop({custom_file.wstring()}, custom_bnz.wstring(), stage_root.wstring(),
                                             [&](const std::vector<std::wstring>& paths) { custom_staged = paths; });
    ForceRemove(custom_bnz);
    Check(custom_res && !custom_res.error && custom_staged.size() == 1 &&
          fsys::path(custom_staged[0]).parent_path().filename() == L"BNZ.5a3c9e12" &&
          Read(custom_staged[0]) == "custom temp",
          L"custom same-volume BNZ.<hex> root stages and survives cleanup");
    SweepDropStages(stage_root.wstring(), true);

    // Bandizip Mode A cancelled/wrong-password extraction: BNZ.<hex> never
    // recreated (ERROR_PATH_NOT_FOUND) or empty (ERROR_FILE_NOT_FOUND).
    const fsys::path missing_dir_file = temp / L"BNZ.deadbeef" / L"secret.txt";
    const DWORD missing_dir_attrs = GetFileAttributesW(missing_dir_file.c_str());
    const DWORD missing_dir_err = GetLastError();
    bool missing_dir_submitted = false;
    const auto missing_dir_res = SubmitStagedDrop({missing_dir_file.wstring()}, temp.wstring(), stage_root.wstring(),
                                                  [&](const std::vector<std::wstring>&) { missing_dir_submitted = true; });
    Check(missing_dir_attrs == INVALID_FILE_ATTRIBUTES && missing_dir_err == ERROR_PATH_NOT_FOUND &&
          missing_dir_res.error == ERROR_PATH_NOT_FOUND && !missing_dir_submitted,
          L"cancelled Mode A missing BNZ.<hex> folder surfaces ERROR_PATH_NOT_FOUND");

    const fsys::path empty_bnz = temp / L"BNZ.cafebabe";
    fsys::create_directories(empty_bnz);
    const fsys::path missing_leaf_file = empty_bnz / L"secret.txt";
    const DWORD missing_leaf_attrs = GetFileAttributesW(missing_leaf_file.c_str());
    const DWORD missing_leaf_err = GetLastError();
    bool missing_leaf_submitted = false;
    const auto missing_leaf_res = SubmitStagedDrop({missing_leaf_file.wstring()}, temp.wstring(), stage_root.wstring(),
                                                   [&](const std::vector<std::wstring>&) { missing_leaf_submitted = true; });
    Check(missing_leaf_attrs == INVALID_FILE_ATTRIBUTES && missing_leaf_err == ERROR_FILE_NOT_FOUND &&
          missing_leaf_res.error == ERROR_FILE_NOT_FOUND && !missing_leaf_submitted,
          L"cancelled Mode A empty BNZ.<hex> folder surfaces ERROR_FILE_NOT_FOUND");

    // Universal archiver_temp.h classification: ordinary Explorer %TEMP% files
    // are external temp (copy hint + silent missing abort) but NOT archiver temp
    // (so Shift+Move moves directly without leaving a hardlink copy behind).
    const fsys::path explorer_temp_file = temp / L"explorer_note.txt";
    Write(explorer_temp_file, "from explorer temp");
    Check(pulse::common::AreAllExternalTempPaths({explorer_temp_file.wstring()}, temp.wstring(), {}, stage_root.wstring()) &&
          !pulse::common::AreAllArchiverTempPaths({explorer_temp_file.wstring()}, {}, stage_root.wstring()),
          L"ordinary Explorer %TEMP% file is external temp but excluded from archiver Shift+Move staging");

    // All four archivers (Bandizip, 7-Zip/NanaZip, WinRAR, PeaZip) in custom
    // directories outside %TEMP%: recognized by AreAllArchiverTempPaths and
    // staged via EffectiveTempRootForStage so files survive archiver cleanup.
    struct ArchiverCase {
        fsys::path folder;
        fsys::path file;
        std::string bytes;
        const wchar_t* label;
    };
    const std::vector<ArchiverCase> archiver_cases = {
        {other / L"7zE1A2B3C4D", other / L"7zE1A2B3C4D" / L"from_7z.txt", "7z payload",
         L"7-Zip/NanaZip custom temp stages via EffectiveTempRootForStage and survives cleanup"},
        {other / L"Rar$DRa54096.31578.rartemp", other / L"Rar$DRa54096.31578.rartemp" / L"from_rar.txt", "rar payload",
         L"WinRAR custom temp stages via EffectiveTempRootForStage and survives cleanup"},
        {other / L"peazip-tmp" / L".pztmp" / L".pdtmpAb12_-",
         other / L"peazip-tmp" / L".pztmp" / L".pdtmpAb12_-" / L"source" / L"from_pea.txt", "pea payload",
         L"PeaZip custom temp stages via EffectiveTempRootForStage and survives cleanup"},
    };
    for (const auto& tc : archiver_cases) {
        fsys::create_directories(tc.file.parent_path());
        Write(tc.file, tc.bytes);
        const std::vector<std::wstring> batch{tc.file.wstring()};
        const bool classified =
            pulse::common::AreAllExternalTempPaths(batch, temp.wstring(), {}, stage_root.wstring()) &&
            pulse::common::AreAllArchiverTempPaths(batch, {}, stage_root.wstring());
        const std::wstring eff_root =
            pulse::common::EffectiveTempRootForStage(batch, temp.wstring(), stage_root.wstring(), true);
        std::vector<std::wstring> arc_staged;
        const auto arc_res = SubmitStagedDrop(batch, eff_root, stage_root.wstring(),
                                              [&](const std::vector<std::wstring>& paths) { arc_staged = paths; });
        ForceRemove(tc.folder);
        Check(classified && arc_res && !arc_res.error && arc_staged.size() == 1 &&
              Read(arc_staged[0]) == tc.bytes,
              tc.label);
        SweepDropStages(stage_root.wstring(), true);
    }

    const auto guest = other / L"AppData" / L"Local" / L"Temp" /
        L"vmware-Administrator-994294241" / L"VMwareDnD" / L"2225246c";
    const auto clip = guest / L"视频.mp4";
    fsys::create_directories(guest);
    Write(clip, "original media");
    std::vector<std::wstring> vm_staged;
    std::wstring owned;
    const auto vm = StageDropSources({clip.wstring(), (other / L"keep.txt").wstring()},
        temp.wstring(), stage_root.wstring(), vm_staged, owned);
    fsys::remove(clip);
    Write(clip, "replacement");
    Check(vm.any && !vm.error && !owned.empty() && vm_staged.size() == 2 &&
          Read(vm_staged[0]) == "original media" && vm_staged[1] == (other / L"keep.txt").wstring(),
          L"VMware redirected temporary file is preserved before path replacement; ordinary file passes through");
    DiscardDropStageDirectory(stage_root.wstring(), (other / L"keep.txt").wstring());
    DiscardDropStageDirectory(stage_root.wstring(), owned);
    Check(!owned.empty() && !fsys::exists(owned) && Read(clip) == "replacement" &&
          Read(other / L"keep.txt") == "elsewhere", L"discard removes only the private staged copy");
    using pulse::common::IsVmwareTransferPath;
    Check(IsVmwareTransferPath(LR"(\\?\C:\Users\ADMINI~1\AppData\Local\Temp\vmware-A-B-12\VMwareDnD\A1bc2345\视频.mp4)") &&
          !IsVmwareTransferPath(LR"(\\server\Temp\vmware-A-12\VMwareDnD\a1bc2345\x)") &&
          !IsVmwareTransferPath(LR"(C:\Temp\vmware-A-12\VMwareDnD\a1bc2345\..\x)") &&
          !IsVmwareTransferPath(LR"(C:\Temp\vmware-A-12\VMwareDnD\a1bc2345\x:ads)") &&
          !IsVmwareTransferPath(LR"(C:\Temp\vmware-A-12\VMwareDnD\notes\x)") &&
          !IsVmwareTransferPath(LR"(C:\Docs\VMwareDnD\a1bc2345\x.mp4)"),
          L"VMware path matcher accepts the local transfer layout, not shares, traversal, streams or lookalikes");

    // 7-Zip pre-placeholder directory & WinRAR bare hover filename detection
    // (rejected for Quick Access / Favorites pinning).
    Check(pulse::common::Is7ZipPrePlaceholderDir((temp / L"7zE1A2B3C4D").wstring(), temp.wstring()) &&
          !pulse::common::Is7ZipPrePlaceholderDir((temp / L"7zO1A2B3C4D").wstring(), temp.wstring()) &&
          !pulse::common::Is7ZipPrePlaceholderDir((other / L"7zE1A2B3C4D").wstring(), temp.wstring()) &&
          pulse::common::IsBarePlaceholderFilename(L"readme.txt") &&
          !pulse::common::IsBarePlaceholderFilename((other / L"keep.txt").wstring()),
          L"7-Zip pre-placeholder dir and WinRAR bare hover filename detected accurately");

    // Staged files inside PulseDrop must never be re-classified as external/archiver temp.
    const fsys::path recheck_stage = stage_root / L"1234-1-1" / L"BNZ.7a3f1c2b" / L"x.txt";
    Check(!pulse::common::IsExternalTempPath(recheck_stage.wstring(), temp.wstring(), stage_root.wstring()) &&
          !pulse::common::AreAllArchiverTempPaths({recheck_stage.wstring()}, {}, stage_root.wstring()),
          L"PulseDrop staged copy is never re-classified as external archiver temp");

    ForceRemove(root);
    wprintf(L"%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
