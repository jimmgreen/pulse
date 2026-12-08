// jump_list.cpp - see jump_list.h.
#include "host/live/jump_list.h"

#include <objbase.h>
#include <propsys.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <appmodel.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <set>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace pulse::desktop::live {
namespace {

constexpr BYTE kFooter[4] = {0xAB, 0xFB, 0xBF, 0xBA};
constexpr BYTE kLnkHead[20] = {0x4C, 0x00, 0x00, 0x00, 0x01, 0x14, 0x02, 0x00, 0x00, 0x00,
                               0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
constexpr size_t kNotFound = static_cast<size_t>(-1);
constexpr size_t kMaxRecent = 6;     // the automatic list's rows in the menu
constexpr size_t kMaxPerSection = 10;

// PKEY_Title and PKEY_AppUserModel_ID, declared here so propkey.h's definitions stay out.
const PROPERTYKEY kTitle = {{0xF29F85E0, 0x4FF9, 0x1068, {0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9}}, 2};
const PROPERTYKEY kAppUserModelId = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};

std::wstring Fold(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring BaseName(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

template <typename T>
T Read(const std::vector<BYTE>& bytes, size_t at) {
    T value{};
    if (at + sizeof(T) <= bytes.size()) std::memcpy(&value, bytes.data() + at, sizeof(T));
    return value;
}

size_t FindBytes(const std::vector<BYTE>& data, size_t from, const BYTE* pattern, size_t size) {
    if (size == 0 || data.size() < size) return kNotFound;
    for (size_t i = from; i + size <= data.size(); ++i)
        if (std::memcmp(data.data() + i, pattern, size) == 0) return i;
    return kNotFound;
}

std::vector<BYTE> ReadFileBytes(const std::wstring& path) {
    std::vector<BYTE> bytes;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return bytes;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 24)) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr)) bytes.clear();
        else bytes.resize(got);
    }
    CloseHandle(file);
    return bytes;
}

std::vector<BYTE> ReadStream(IStorage* storage, const wchar_t* name) {
    std::vector<BYTE> bytes;
    ComPtr<IStream> stream;
    if (FAILED(storage->OpenStream(name, nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &stream)) || !stream) return bytes;
    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart <= 0 || stat.cbSize.QuadPart > (1 << 24))
        return bytes;
    bytes.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    size_t filled = 0;
    while (filled < bytes.size()) {  // a stream can return less than asked: keep reading
        ULONG got = 0;
        if (FAILED(stream->Read(bytes.data() + filled, static_cast<ULONG>(bytes.size() - filled), &got)) || got == 0) break;
        filled += got;
    }
    bytes.resize(filled);
    return bytes;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &path)) && path) out = path;
    CoTaskMemFree(path);
    return out;
}

std::wstring ShellDisplayName(const std::wstring& parsing_name, SIGDN kind) {
    ComPtr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(parsing_name.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item) return {};
    PWSTR text = nullptr;
    std::wstring out;
    if (SUCCEEDED(item->GetDisplayName(kind, &text)) && text) out = text;
    CoTaskMemFree(text);
    return out;
}

bool IsDirectory(const std::wstring& path) {
    if (IsRemotePath(path)) return false;  // never wait on an unreachable server
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// A local entry whose file is gone is dropped (opening it would land on Documents); a network one is kept unasked.
bool StillThere(const std::wstring& path) {
    if (path.starts_with(L"::") || IsRemotePath(path)) return true;
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// "knownfolder:{GUID}" and "::{GUID}" are shell names; the shell knows their real path.
bool ResolveShellPath(std::wstring& path) {
    if (!path.starts_with(L"knownfolder:") && !path.starts_with(L"::")) return true;
    const std::wstring resolved = ShellDisplayName(path, SIGDN_DESKTOPABSOLUTEPARSING);
    if (resolved.empty()) return false;
    path = resolved;
    return true;
}

JumpItem ItemForPath(const std::wstring& parsing_name) {
    JumpItem item;
    std::wstring path = parsing_name;
    if (path.starts_with(L"knownfolder:") || path.starts_with(L"::")) {
        item.name = ShellDisplayName(parsing_name, SIGDN_NORMALDISPLAY);
        ResolveShellPath(path);
    }
    if (item.name.empty()) item.name = BaseName(path);
    if (item.name.empty()) item.name = path;  // a drive root
    item.target = path;
    if (path.starts_with(L"::")) {
        item.folder = true;  // 此电脑, 网络 and other shell folders: Explorer opens them
    } else if (IsRemotePath(path)) {
        // Never asked (see IsRemotePath): a name without a file extension is taken for a folder. Opening is the
        // same either way; only the menu's glyph depends on it.
        const std::wstring name = BaseName(path);
        const size_t dot = name.find_last_of(L'.');
        const size_t ext = dot == std::wstring::npos ? 0 : name.size() - dot - 1;
        bool plain = ext >= 1 && ext <= 5;
        for (size_t i = dot == std::wstring::npos ? name.size() : dot + 1; i < name.size(); ++i)
            plain = plain && std::iswalnum(name[i]) && name[i] < 0x80;
        item.folder = !plain;
    } else {
        item.folder = IsDirectory(path);
    }
    return item;
}

// The title the taskbar shows for a link that carries no name string lives in the link's property store, which
// only the shell reads: the link is written once to a cache file and asked for its title.
std::wstring LinkTitleFromShell(const BYTE* data, size_t size) {
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    if (local.empty() || size == 0) return {};
    const std::wstring folder = local + L"\\Pulse\\desktop\\jumplist";
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ull;
    }
    wchar_t name[32]{};
    swprintf_s(name, L"%016llX.lnk", static_cast<unsigned long long>(hash));
    const std::wstring file = folder + L"\\" + name;
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
        SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
        HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return {};
        DWORD written = 0;
        WriteFile(handle, data, static_cast<DWORD>(size), &written, nullptr);
        CloseHandle(handle);
        // Keep the cache small: at most 128 links, the oldest go.
        std::vector<std::pair<uint64_t, std::wstring>> files;
        WIN32_FIND_DATAW found{};
        HANDLE search = FindFirstFileW((folder + L"\\*.lnk").c_str(), &found);
        if (search != INVALID_HANDLE_VALUE) {
            do {
                files.emplace_back((static_cast<uint64_t>(found.ftLastWriteTime.dwHighDateTime) << 32) |
                                       found.ftLastWriteTime.dwLowDateTime, found.cFileName);
            } while (FindNextFileW(search, &found));
            FindClose(search);
        }
        if (files.size() > 128) {
            std::sort(files.begin(), files.end());
            for (size_t i = 0; i + 128 < files.size(); ++i)
                if (_wcsicmp(files[i].second.c_str(), name) != 0) DeleteFileW((folder + L"\\" + files[i].second).c_str());
        }
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreFromParsingName(file.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))) || !store)
        return {};
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring title;
    if (SUCCEEDED(store->GetValue(kTitle, &value)) && value.vt == VT_LPWSTR && value.pwszVal) title = value.pwszVal;
    PropVariantClear(&value);
    return title;
}

bool LoadShellLink(const BYTE* data, size_t size, JumpItem& item, bool need_title) {
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(data, static_cast<UINT>(size)));
    if (!stream) return false;
    ComPtr<IPersistStream> persist;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&persist))) || !persist ||
        FAILED(persist->Load(stream.Get())))
        return false;
    ComPtr<IShellLinkW> link;
    if (FAILED(persist.As(&link)) || !link) return false;
    wchar_t target[1024]{};
    wchar_t args[2048]{};
    wchar_t dir[1024]{};
    link->GetPath(target, ARRAYSIZE(target), nullptr, SLGP_RAWPATH);
    link->GetArguments(args, ARRAYSIZE(args));
    link->GetWorkingDirectory(dir, ARRAYSIZE(dir));
    // The raw path keeps variables like %ProgramFiles% (the link may come from another account or machine).
    const auto expand = [](const wchar_t* raw) {
        wchar_t expanded[2048]{};
        const DWORD n = ExpandEnvironmentStringsW(raw, expanded, ARRAYSIZE(expanded));
        return n > 0 && n <= ARRAYSIZE(expanded) ? std::wstring(expanded) : std::wstring(raw);
    };
    item.program = expand(target);
    item.args = args;
    item.work_dir = expand(dir);
    LinkStrings strings;
    ParseLinkStrings(data, size, strings);
    item.name = strings.name;
    // A name like "@C:\...\app.dll,-123" is a resource the shell resolves.
    if (item.name.starts_with(L"@")) {
        wchar_t resolved[512]{};
        if (SUCCEEDED(SHLoadIndirectString(item.name.c_str(), resolved, ARRAYSIZE(resolved), nullptr))) item.name = resolved;
    }
    if (item.name.empty() && need_title) item.name = LinkTitleFromShell(data, size);
    return true;
}

// One category of a custom destinations file.
struct CustomCategory {
    int type = 0;   // 0 = custom (named), 1 = known (frequent / recent), 2 = tasks
    int known = 0;  // type 1: 1 = frequent, 2 = recent
    std::wstring title;
    std::vector<JumpItem> items;
};

std::vector<CustomCategory> ParseCustom(const std::vector<BYTE>& raw, bool need_title) {
    std::vector<CustomCategory> categories;
    if (raw.size() < 24) return categories;  // a 12 byte header, an empty category and its footer
    size_t chunk_start = 0;
    while (chunk_start < raw.size()) {
        const size_t footer = FindBytes(raw, chunk_start, kFooter, 4);
        if (footer == kNotFound) break;
        const size_t chunk_size = footer - chunk_start + 4;
        const size_t category_at = chunk_start == 0 ? 12 : 0;
        CustomCategory category;
        category.type = Read<int>(raw, chunk_start + category_at);
        size_t cursor = category_at + 4;
        if (category.type == 0) {
            const short chars = Read<short>(raw, chunk_start + cursor);
            cursor += 2;
            if (chars > 0 && chunk_start + cursor + static_cast<size_t>(chars) * 2 <= raw.size())
                category.title.assign(reinterpret_cast<const wchar_t*>(raw.data() + chunk_start + cursor), static_cast<size_t>(chars));
            if (category.title.starts_with(L"@")) {
                wchar_t resolved[256]{};
                if (SUCCEEDED(SHLoadIndirectString(category.title.c_str(), resolved, ARRAYSIZE(resolved), nullptr)))
                    category.title = resolved;
            }
        } else if (category.type == 1) {
            category.known = Read<int>(raw, chunk_start + cursor);
        }
        // The links are shell link records, each after a 16 byte class id.
        size_t at = chunk_start + category_at;
        while (true) {
            const size_t start = FindBytes(raw, at, kLnkHead, sizeof(kLnkHead));
            if (start == kNotFound || start >= footer) break;
            const size_t next = FindBytes(raw, start + 4, kLnkHead, sizeof(kLnkHead));
            size_t end = (next == kNotFound || next > footer) ? footer : next;
            if (next != kNotFound && next <= footer && end - 16 > start) end -= 16;
            JumpItem item;
            if (LoadShellLink(raw.data() + start, end - start, item, need_title) && !item.program.empty()) {
                if (item.name.empty()) item.name = BaseName(item.program);
                item.target = item.program;
                category.items.push_back(std::move(item));
            }
            at = start + 4;
        }
        categories.push_back(std::move(category));
        chunk_start += chunk_size;
    }
    return categories;
}

struct ShellRecent {
    std::wstring name, path;
};

// The shell's own document lists of an AppUserModelID (what it shows when no jump list file is known).
std::vector<ShellRecent> ShellDocumentList(const std::wstring& app_id, APPDOCLISTTYPE kind, size_t max) {
    std::vector<ShellRecent> out;
    if (app_id.empty() || max == 0) return out;
    ComPtr<IApplicationDocumentLists> lists;
    if (FAILED(CoCreateInstance(CLSID_ApplicationDocumentLists, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&lists))) ||
        !lists || FAILED(lists->SetAppID(app_id.c_str())))
        return out;
    ComPtr<IObjectArray> array;
    if (FAILED(lists->GetList(kind, 0, IID_PPV_ARGS(&array))) || !array) return out;
    UINT count = 0;
    array->GetCount(&count);
    for (UINT i = 0; i < count && out.size() < max; ++i) {
        ComPtr<IShellItem> item;
        if (FAILED(array->GetAt(i, IID_PPV_ARGS(&item))) || !item) continue;
        PWSTR name = nullptr;
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) && name &&
            SUCCEEDED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &path)) && path)
            out.push_back({name, path});
        CoTaskMemFree(name);
        CoTaskMemFree(path);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// The index: program path -> file hash (from the custom files' tasks) and item path -> file hash (from the
// automatic files' entries). A key two files share is ambiguous and dropped rather than guessed.

struct FileIndex {
    std::mutex lock;
    bool ready = false;
    bool building = false;
    ULONGLONG built_at = 0;
    uint64_t generation = 0;
    std::map<std::wstring, std::wstring> by_exe;
    std::map<std::wstring, std::wstring> by_path;
};

FileIndex& Index() {
    static FileIndex index;
    return index;
}

bool IsGenericHost(const std::wstring& folded_exe) {
    static constexpr const wchar_t* kHosts[] = {L"explorer.exe", L"cmd.exe", L"powershell.exe", L"pwsh.exe",
                                                L"rundll32.exe", L"conhost.exe", L"wscript.exe", L"cscript.exe"};
    const std::wstring name = BaseName(folded_exe);
    return std::any_of(std::begin(kHosts), std::end(kHosts), [&](const wchar_t* host) { return name == host; });
}

void Record(std::map<std::wstring, std::wstring>& map, const std::wstring& key, const std::wstring& hash) {
    if (key.empty() || hash.empty()) return;
    const auto [it, inserted] = map.emplace(key, hash);
    if (!inserted && !it->second.empty() && it->second != hash) it->second.clear();
}

void BuildIndex(const std::atomic<bool>& stop) {
    const std::wstring recent = KnownFolder(FOLDERID_Recent);
    if (recent.empty()) return;
    std::map<std::wstring, std::wstring> by_exe, by_path;
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((recent + L"\\CustomDestinations\\*.customDestinations-ms").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (stop.load(std::memory_order_relaxed)) break;
            const std::wstring hash = std::wstring(found.cFileName).substr(0, 16);
            for (const CustomCategory& category : ParseCustom(ReadFileBytes(recent + L"\\CustomDestinations\\" + found.cFileName), false))
                for (const JumpItem& item : category.items) {
                    const std::wstring folded = Fold(item.program);
                    if (!IsGenericHost(folded)) Record(by_exe, folded, hash);
                }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    search = FindFirstFileW((recent + L"\\AutomaticDestinations\\*.automaticDestinations-ms").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (stop.load(std::memory_order_relaxed)) break;
            const std::wstring hash = std::wstring(found.cFileName).substr(0, 16);
            ComPtr<IStorage> storage;
            const std::wstring full = recent + L"\\AutomaticDestinations\\" + found.cFileName;
            if (FAILED(StgOpenStorage(full.c_str(), nullptr, STGM_READ | STGM_SHARE_DENY_WRITE, nullptr, 0, &storage)) || !storage)
                continue;
            for (const DestEntry& entry : ParseDestList(ReadStream(storage.Get(), L"DestList"))) {
                std::wstring path = entry.path;
                if (ResolveShellPath(path)) Record(by_path, Fold(path), hash);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    if (stop.load(std::memory_order_relaxed)) return;
    FileIndex& index = Index();
    std::lock_guard<std::mutex> guard(index.lock);
    index.by_exe = std::move(by_exe);
    index.by_path = std::move(by_path);
    index.ready = true;
    index.built_at = GetTickCount64();
    ++index.generation;
}

struct IndexRunner {
    std::mutex mutex;
    std::atomic<bool> stop{false};
    std::thread worker;
    ~IndexRunner() {
        stop.store(true, std::memory_order_relaxed);
        std::thread done;
        {
            std::lock_guard<std::mutex> guard(mutex);
            done = std::move(worker);
        }
        if (done.joinable()) done.join();
    }
};

IndexRunner& Runner() {
    static IndexRunner runner;
    return runner;
}

// The app's file from the index: the shell's recent documents of its AppUserModelID first (the file that lists
// most of them), then its program path. Empty while the index is not ready.
std::wstring FindHash(const std::wstring& app_id, const std::wstring& exe_path) {
    FileIndex& index = Index();
    {
        std::lock_guard<std::mutex> guard(index.lock);
        if (!index.ready) return {};
    }
    const std::vector<ShellRecent> docs = ShellDocumentList(app_id, ADLT_RECENT, 16);  // COM: outside the lock
    std::lock_guard<std::mutex> guard(index.lock);
    std::map<std::wstring, size_t> hits;
    std::wstring best;
    size_t best_count = 0;
    for (const ShellRecent& doc : docs) {
        const auto it = index.by_path.find(Fold(doc.path));
        if (it == index.by_path.end() || it->second.empty()) continue;
        if (const size_t count = ++hits[it->second]; count > best_count) {
            best_count = count;
            best = it->second;
        }
    }
    if (!best.empty()) return best;
    if (!exe_path.empty())
        if (const auto it = index.by_exe.find(Fold(exe_path)); it != index.by_exe.end() && !it->second.empty()) return it->second;
    return {};
}

std::wstring ResolveHash(const std::wstring& app_id, const std::wstring& exe_path) {
    static std::mutex cache_lock;
    static std::map<std::wstring, std::wstring> cache;
    static uint64_t cached_generation = 0;
    uint64_t generation = 0;
    bool stale = false;
    {
        FileIndex& index = Index();
        std::lock_guard<std::mutex> guard(index.lock);
        generation = index.generation;
        stale = !index.ready || GetTickCount64() - index.built_at > 60000;
    }
    const std::wstring key = app_id + L"|" + Fold(exe_path);
    {
        std::lock_guard<std::mutex> guard(cache_lock);
        if (generation != cached_generation || cache.size() >= 256) {
            cache.clear();
            cached_generation = generation;
        }
        if (const auto it = cache.find(key); it != cache.end()) return it->second;
    }
    const std::wstring hash = FindHash(app_id, exe_path);
    if (!hash.empty()) {
        std::lock_guard<std::mutex> guard(cache_lock);
        cache[key] = hash;
    } else if (stale) {
        StartJumpListIndex();  // the index may be older than the app's first jump list
    }
    return hash;
}

std::vector<JumpItem> RecentItems(const std::vector<DestEntry>& entries, const std::wstring& exe_path, size_t max) {
    std::vector<JumpItem> items;
    const bool explorer = Fold(BaseName(exe_path)) == L"explorer.exe";
    for (const DestEntry& entry : entries) {
        if (items.size() >= max) break;
        JumpItem item = ItemForPath(entry.path);
        // The app opened it, so the app reopens it (Explorer's own entries are folders it opens itself).
        if (!exe_path.empty() && !explorer && !(item.folder && IsGenericHost(Fold(exe_path)))) {
            item.program = exe_path;
            item.args = L"\"" + item.target + L"\"";
        }
        items.push_back(std::move(item));
    }
    return items;
}

// Fallback without a known file: the shell's document lists, as folders, workspaces and files.
std::vector<JumpSection> FallbackSections(const std::wstring& app_id, const std::wstring& exe_path) {
    std::vector<JumpSection> sections;
    if (app_id.empty()) return sections;
    JumpSection folders{JumpSectionKind::Folders, {}, {}};
    JumpSection workspaces{JumpSectionKind::Workspaces, {}, {}};
    JumpSection files{JumpSectionKind::Recent, {}, {}};
    std::set<std::wstring> seen;
    const auto take = [&](JumpSection& into, const ShellRecent& doc, bool folder) {
        if (into.items.size() >= kMaxRecent || !StillThere(doc.path) || !seen.insert(Fold(doc.path)).second) return;
        JumpItem item;
        item.name = doc.name;
        item.target = doc.path;
        item.folder = folder;
        if (!exe_path.empty() && !IsGenericHost(Fold(exe_path))) {
            item.program = exe_path;
            item.args = L"\"" + doc.path + L"\"";
        }
        into.items.push_back(std::move(item));
    };
    for (const ShellRecent& doc : ShellDocumentList(app_id, ADLT_FREQUENT, 24))
        if (IsDirectory(doc.path)) take(folders, doc, true);
    for (const ShellRecent& doc : ShellDocumentList(app_id, ADLT_RECENT, 24)) {
        const bool folder = IsDirectory(doc.path);
        take(folder ? folders : IsWorkspaceFile(doc.path) ? workspaces : files, doc, folder);
    }
    for (JumpSection* section : {&folders, &workspaces, &files})
        if (!section->items.empty()) sections.push_back(std::move(*section));
    return sections;
}

} // namespace

bool IsRemotePath(const std::wstring& path) {
    size_t offset = 0;
    if (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\")) {
        if (path.starts_with(L"\\\\?\\") && path.size() >= 8 && _wcsnicmp(path.c_str() + 4, L"UNC\\", 4) == 0) return true;
        offset = 4;
    } else if (path.size() >= 2 && (path[0] == L'\\' || path[0] == L'/') && (path[1] == L'\\' || path[1] == L'/')) {
        return true;  // \\server\share
    }
    if (path.size() >= offset + 3 && path[offset + 1] == L':' && (path[offset + 2] == L'\\' || path[offset + 2] == L'/')) {
        const wchar_t drive = path[offset];
        if ((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z')) {
            const wchar_t root[4] = {drive, L':', L'\\', 0};
            const UINT type = GetDriveTypeW(root);
            return type == DRIVE_REMOTE || type == DRIVE_NO_ROOT_DIR;  // a mapped share, or a letter that is gone
        }
    }
    return false;
}

bool IsWorkspaceFile(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return false;
    static constexpr const wchar_t* kKinds[] = {L".code-workspace", L".sln", L".slnx", L".vcxproj", L".uvprojx",
                                                L".workspace", L".sublime-project", L".uproject", L".pro", L".csproj"};
    const wchar_t* ext = path.c_str() + dot;
    return std::any_of(std::begin(kKinds), std::end(kKinds), [&](const wchar_t* kind) { return _wcsicmp(ext, kind) == 0; });
}

bool ParseLinkStrings(const BYTE* data, size_t size, LinkStrings& out) {
    if (!data || size < 0x4C) return false;
    uint32_t header = 0;
    std::memcpy(&header, data, 4);
    if (header != 0x4C) return false;
    uint32_t flags = 0;
    std::memcpy(&flags, data + 20, 4);
    size_t at = 0x4C;
    if (flags & 0x1) {  // an item id list first, with its own size
        if (at + 2 > size) return false;
        uint16_t length = 0;
        std::memcpy(&length, data + at, 2);
        at += 2 + length;
    }
    if (flags & 0x2) {  // then the link info block
        if (at + 4 > size) return false;
        uint32_t length = 0;
        std::memcpy(&length, data + at, 4);
        at += length;
    }
    const bool unicode = (flags & 0x80) != 0;
    const auto read = [&](std::wstring& into) -> bool {
        if (at + 2 > size) return false;
        uint16_t count = 0;
        std::memcpy(&count, data + at, 2);
        at += 2;
        if (unicode) {
            if (at + static_cast<size_t>(count) * 2 > size) return false;
            into.assign(reinterpret_cast<const wchar_t*>(data + at), count);
            at += static_cast<size_t>(count) * 2;
        } else {
            if (at + count > size) return false;
            into.clear();
            if (count > 0) {
                const char* src = reinterpret_cast<const char*>(data + at);
                if (const int need = MultiByteToWideChar(CP_ACP, 0, src, count, nullptr, 0); need > 0) {
                    into.resize(static_cast<size_t>(need));
                    MultiByteToWideChar(CP_ACP, 0, src, count, into.data(), need);
                }
            }
            at += count;
        }
        return true;
    };
    return (!(flags & 0x4) || read(out.name)) && (!(flags & 0x8) || read(out.relative)) &&
           (!(flags & 0x10) || read(out.work_dir)) && (!(flags & 0x20) || read(out.args));
}

// The DestList stream, Windows 10/11 layout (version 3 and later): a 32 byte header, then per entry a 130 byte
// fixed part (FILETIME of the last use at 100, pin position at 108, path length at 128), the path, and a
// 4 byte size of what follows it.
std::vector<DestEntry> ParseDestList(const std::vector<BYTE>& raw) {
    std::vector<DestEntry> entries;
    if (raw.size() < 32) return entries;
    size_t at = 32;
    while (at + 130 <= raw.size()) {
        const short chars = Read<short>(raw, at + 128);
        if (chars <= 0) break;
        const size_t record = 128 + 2 + static_cast<size_t>(chars) * 2;
        if (at + record + 4 > raw.size()) break;
        DestEntry entry;
        entry.path.assign(reinterpret_cast<const wchar_t*>(raw.data() + at + 130), static_cast<size_t>(chars));
        entry.pin = Read<int>(raw, at + 108);
        entry.last = Read<int64_t>(raw, at + 100);
        const int store = Read<int>(raw, at + record);
        if (store < 0 || at + record + 4 + static_cast<size_t>(store) > raw.size()) break;
        if (!entry.path.empty()) entries.push_back(std::move(entry));
        at += record + 4 + static_cast<size_t>(store);
    }
    return entries;
}

void StartJumpListIndex() {
    FileIndex& index = Index();
    {
        std::lock_guard<std::mutex> guard(index.lock);
        if (index.building) return;
        index.building = true;
    }
    IndexRunner& runner = Runner();
    std::thread previous;
    {
        std::lock_guard<std::mutex> guard(runner.mutex);
        previous = std::move(runner.worker);
    }
    if (previous.joinable()) previous.join();
    std::lock_guard<std::mutex> guard(runner.mutex);
    if (runner.stop.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> index_guard(index.lock);
        index.building = false;
        return;
    }
    runner.worker = std::thread([&runner] {
        // A worker without a message pump must not own an STA: the UI thread's shell calls would marshal into it.
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        if (SUCCEEDED(com) || com == RPC_E_CHANGED_MODE) BuildIndex(runner.stop);
        if (SUCCEEDED(com)) CoUninitialize();
        FileIndex& idx = Index();
        std::lock_guard<std::mutex> index_guard(idx.lock);
        idx.building = false;
    });
}

std::wstring ResolveShortcutProgram(const std::wstring& path) {
    if (path.size() < 4 || _wcsicmp(path.c_str() + path.size() - 4, L".lnk") != 0 || IsRemotePath(path)) return path;
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || !link ||
        FAILED(link.As(&file)) || FAILED(file->Load(path.c_str(), STGM_READ)))
        return path;
    wchar_t target[MAX_PATH * 2]{};
    if (FAILED(link->GetPath(target, ARRAYSIZE(target), nullptr, 0)) || !target[0]) return path;  // no Resolve: no search
    return target;
}

std::wstring ImplicitAppId(const std::wstring& exe_path) {
    // A program without an AppUserModelID of its own is filed under one Windows derives from its path: the
    // known folder it lives in as its GUID, then the rest of the path ("{6D809377-...}\\Notepad++\\notepad++.exe").
    if (exe_path.size() < 4 || _wcsicmp(exe_path.c_str() + exe_path.size() - 4, L".exe") != 0 || IsRemotePath(exe_path)) return {};
    struct Known { const KNOWNFOLDERID* id; const wchar_t* guid; };
    static const Known kFolders[] = {
        {&FOLDERID_ProgramFilesX64, L"{6D809377-6AF0-444B-8957-A3773F02200E}"},
        {&FOLDERID_ProgramFilesX86, L"{7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA8E}"},
        {&FOLDERID_System, L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}"},
        {&FOLDERID_SystemX86, L"{D65231B0-B2F1-4857-A4CE-A8E7C6EA7D27}"},
        {&FOLDERID_Windows, L"{F38BF404-1D43-42F2-9305-67DE0B28FC23}"},
        {&FOLDERID_UserProgramFiles, L"{5CD7AEE2-2219-4A67-B85D-6C9CE15660CB}"},
        {&FOLDERID_LocalAppData, L"{F1B32785-6FBA-4FCF-9D55-7B8E7F157091}"},
        {&FOLDERID_RoamingAppData, L"{3EB685DB-65F9-4CF6-A03A-E3EF65729F3D}"},
    };
    std::wstring best;
    size_t best_len = 0;
    for (const Known& known : kFolders) {
        const std::wstring root = KnownFolder(*known.id);
        if (root.size() <= best_len || exe_path.size() <= root.size() + 1 ||
            _wcsnicmp(exe_path.c_str(), root.c_str(), root.size()) != 0 || exe_path[root.size()] != L'\\')
            continue;
        best = std::wstring(known.guid) + exe_path.substr(root.size());
        best_len = root.size();
    }
    return best.empty() ? exe_path : best;
}

std::wstring ResolveJumpAppId(const std::wstring& aumid, const std::wstring& launch_path, HWND window) {
    if (!aumid.empty()) return aumid;
    const bool local = !launch_path.empty() && launch_path.size() >= 3 && launch_path[1] == L':' && !IsRemotePath(launch_path);
    if (local) {
        ComPtr<IPropertyStore> store;
        if (SUCCEEDED(SHGetPropertyStoreFromParsingName(launch_path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))) && store) {
            PROPVARIANT value;
            PropVariantInit(&value);
            std::wstring id;
            if (SUCCEEDED(store->GetValue(kAppUserModelId, &value)) && value.vt == VT_LPWSTR && value.pwszVal) id = value.pwszVal;
            PropVariantClear(&value);
            if (!id.empty()) return id;
        }
    }
    if (window && IsWindow(window)) {
        // An id the app set on its window (Chrome's profiles, Electron apps).
        ComPtr<IPropertyStore> store;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(window, IID_PPV_ARGS(&store))) && store) {
            PROPVARIANT value;
            PropVariantInit(&value);
            std::wstring id;
            if (SUCCEEDED(store->GetValue(kAppUserModelId, &value)) && value.vt == VT_LPWSTR && value.pwszVal) id = value.pwszVal;
            PropVariantClear(&value);
            if (!id.empty()) return id;
        }
    }
    DWORD running_pid = 0;
    if (window) GetWindowThreadProcessId(window, &running_pid);
    if (running_pid != 0) {
        if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, running_pid)) {
            wchar_t id[256]{};
            UINT32 length = ARRAYSIZE(id);
            const LONG rc = GetApplicationUserModelId(process, &length, id);
            CloseHandle(process);
            if (rc == ERROR_SUCCESS && length > 1) return id;
        }
    }
    if (_wcsicmp(BaseName(launch_path).c_str(), L"explorer.exe") == 0) return L"Microsoft.Windows.Explorer";
    return ImplicitAppId(ResolveShortcutProgram(launch_path));
}

std::vector<JumpSection> LoadJumpSections(const std::wstring& app_id, const std::wstring& exe_path) {
    const std::wstring hash = ResolveHash(app_id, exe_path);
    if (hash.empty()) return FallbackSections(app_id, exe_path);
    const std::wstring recent_dir = KnownFolder(FOLDERID_Recent);
    std::vector<JumpSection> sections;
    if (recent_dir.empty()) return sections;

    // The automatic file: pinned entries and the recent list.
    std::vector<DestEntry> pinned_entries, recent_entries;
    {
        ComPtr<IStorage> storage;
        const std::wstring path = recent_dir + L"\\AutomaticDestinations\\" + hash + L".automaticDestinations-ms";
        if (SUCCEEDED(StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_SHARE_DENY_WRITE, nullptr, 0, &storage)) && storage) {
            for (DestEntry& entry : ParseDestList(ReadStream(storage.Get(), L"DestList"))) {
                if (entry.pin <= 0 && recent_entries.size() >= 24) continue;
                std::wstring real = entry.path;
                if (!ResolveShellPath(real) || !StillThere(real)) continue;
                entry.path = entry.path.starts_with(L"knownfolder:") ? entry.path : real;
                (entry.pin > 0 ? pinned_entries : recent_entries).push_back(std::move(entry));
            }
        }
    }
    // The DestList is in insertion order; the menu lists the latest first.
    std::stable_sort(recent_entries.begin(), recent_entries.end(), [](const DestEntry& a, const DestEntry& b) { return a.last > b.last; });
    std::stable_sort(pinned_entries.begin(), pinned_entries.end(), [](const DestEntry& a, const DestEntry& b) { return a.pin < b.pin; });
    if (!pinned_entries.empty()) {
        JumpSection pinned{JumpSectionKind::Pinned, {}, RecentItems(pinned_entries, exe_path, kMaxPerSection)};
        sections.push_back(std::move(pinned));
    }

    // The custom file: the app's categories, in its order (named, then known, then tasks, as the taskbar shows them).
    bool recent_covered = false;
    std::vector<JumpSection> named, known, tasks;
    for (CustomCategory& category : ParseCustom(ReadFileBytes(recent_dir + L"\\CustomDestinations\\" + hash + L".customDestinations-ms"), true)) {
        JumpSection section;
        section.items = std::move(category.items);
        if (section.items.size() > kMaxPerSection) section.items.resize(kMaxPerSection);
        if (category.type == 1) {
            section.kind = category.known == 1 ? JumpSectionKind::Frequent : JumpSectionKind::Recent;
            recent_covered = true;
            // A known category is not stored in the file: its rows are the automatic list.
            if (section.items.empty()) section.items = RecentItems(recent_entries, exe_path, kMaxRecent);
        } else if (category.type == 2) {
            section.kind = JumpSectionKind::Tasks;
        } else {
            section.kind = JumpSectionKind::Custom;
            section.title = std::move(category.title);
        }
        if (section.items.empty()) continue;
        (category.type == 2 ? tasks : category.type == 1 ? known : named).push_back(std::move(section));
    }
    // An app that registered categories opted out of the automatic list (Chrome lists its closed tabs and tasks,
    // not the files it was asked to open), as on the taskbar.
    if (!recent_covered && named.empty() && !recent_entries.empty()) {
        JumpSection recent{JumpSectionKind::Recent, {}, RecentItems(recent_entries, exe_path, kMaxRecent)};
        known.push_back(std::move(recent));
    }
    for (auto* group : {&named, &known, &tasks})
        for (JumpSection& section : *group) sections.push_back(std::move(section));
    if (sections.empty()) return FallbackSections(app_id, exe_path);
    return sections;
}

} // namespace pulse::desktop::live
