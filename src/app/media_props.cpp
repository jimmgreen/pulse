#include "media_props.h"
#include "media_matroska.h"
#include "media_model_props.h"
#include <propsys.h>
#include <propkey.h>
#include <shobjidl.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <unordered_map>

namespace pulse::app::media {
namespace {

std::wstring ShellPath(const std::wstring& path) {
    // The shell parses no \\?\ paths (tabs keep the prefix).
    if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + path.substr(8);
    if (path.rfind(L"\\\\?\\", 0) == 0) return path.substr(4);
    return path;
}

std::wstring Text(IPropertyStore* store, const PROPERTYKEY& key) {
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring out;
    if (SUCCEEDED(store->GetValue(key, &v))) {
        if (v.vt == VT_LPWSTR && v.pwszVal) {
            out = v.pwszVal;
        } else if (v.vt == (VT_VECTOR | VT_LPWSTR)) {
            // Several artists: "A; B", like File Explorer.
            for (ULONG i = 0; i < v.calpwstr.cElems; ++i) {
                if (!v.calpwstr.pElems[i] || !*v.calpwstr.pElems[i]) continue;
                if (!out.empty()) out += L"; ";
                out += v.calpwstr.pElems[i];
            }
        }
    }
    PropVariantClear(&v);
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\0')) out.pop_back();
    return out;
}

uint64_t Number(IPropertyStore* store, const PROPERTYKEY& key) {
    PROPVARIANT v;
    PropVariantInit(&v);
    uint64_t out = 0;
    if (SUCCEEDED(store->GetValue(key, &v))) {
        if (v.vt == VT_UI2) out = v.uiVal;
        else if (v.vt == VT_UI4) out = v.ulVal;
        else if (v.vt == VT_UI8) out = v.uhVal.QuadPart;
        else if (v.vt == VT_I4 && v.lVal > 0) out = static_cast<uint64_t>(v.lVal);
        else if (v.vt == VT_FILETIME)
            out = (static_cast<uint64_t>(v.filetime.dwHighDateTime) << 32) | v.filetime.dwLowDateTime;
    }
    PropVariantClear(&v);
    return out;
}

uint32_t Narrow(uint64_t v) noexcept { return v > 0xFFFFFFFFull ? 0u : static_cast<uint32_t>(v); }

constexpr DWORD kNeverOpen = FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                             FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_DIRECTORY;
constexpr size_t kCacheLimit = 60000;
constexpr size_t kPublishBatch = 32;
constexpr auto kPublishInterval = std::chrono::milliseconds(150);

struct Cached {
    uint64_t mtime = 0, size = 0;
    std::shared_ptr<const Props> props;
};

// One reader for the process. Its thread is detached and lives as long as the
// process; the state it shares is never freed.
struct Shared {
    std::mutex m;
    std::condition_variable wake;
    std::deque<Job> queue;
    size_t busy = 0;             // jobs taken off the queue, not yet stored
    std::atomic<uint64_t> revision{0};
    bool started = false;
    std::unordered_map<const void*, std::weak_ptr<std::atomic<bool>>> owners;
    std::unordered_map<std::wstring, uint64_t> folder_revisions;
    uint64_t cache_reset_revision = 0;
    std::unordered_map<std::wstring, Cached> cache;
};

Shared& State() {
    static Shared* shared = new Shared();
    return *shared;
}

std::wstring FolderKey(std::wstring folder) {
    while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
    std::transform(folder.begin(), folder.end(), folder.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return folder;
}

void CancelLocked(Shared& s, const void* owner) {
    const auto found = s.owners.find(owner);
    if (found == s.owners.end()) return; // inactive panes must not scan another pane's queue on every paint
    if (const auto generation = found->second.lock()) generation->store(true, std::memory_order_release);
    s.owners.erase(found);
    std::erase_if(s.queue, [owner](const Job& job) { return job.owner == owner; });
}

bool Current(const Shared& s, const Job& job) {
    const auto it = s.cache.find(job.path);
    return it != s.cache.end() && it->second.mtime == job.mtime && it->second.size == job.size;
}

void Run() {
    Shared& s = State();
    // COM stays initialised for the life of the process (the thread never ends).
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Background mode also throttles file I/O. Avoid starving the first
    // screen of video properties under load, without competing with input.
    const HANDLE thread = GetCurrentThread();
    SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
    bool background = false;
    constexpr unsigned kInitialVideos = 16;
    std::weak_ptr<std::atomic<bool>> video_request;
    unsigned video_count = 0;
    for (;;) {
        struct Result { Job job; std::shared_ptr<const Props> props; };
        std::vector<Result> results;
        results.reserve(kPublishBatch);
        auto started = std::chrono::steady_clock::time_point{};
        do {
            Job job;
            {
                std::unique_lock lock(s.m);
                if (results.empty()) s.wake.wait(lock, [&] { return !s.queue.empty(); });
                if (s.queue.empty()) break;
                job = std::move(s.queue.front());
                s.queue.pop_front();
                // Another tab may have queued the same file before it was cached.
                if ((job.cancelled && job.cancelled->load(std::memory_order_acquire)) || Current(s, job) || std::any_of(results.begin(), results.end(), [&](const Result& r) {
                    return (!r.job.cancelled || !r.job.cancelled->load(std::memory_order_acquire)) &&
                        r.job.owner == job.owner && r.job.path == job.path &&
                        r.job.mtime == job.mtime && r.job.size == job.size;
                })) continue;
                ++s.busy;
            }
            const bool video = job.kind == Kind::Video;
            const bool first_video = video && job.cancelled != video_request.lock();
            if (first_video) {
                video_request = job.cancelled;
                video_count = 0;
            }
            const bool bulk = !video || video_count++ >= kInitialVideos;
            if (background != bulk && SetThreadPriority(thread,
                    bulk ? THREAD_MODE_BACKGROUND_BEGIN : THREAD_MODE_BACKGROUND_END)) background = bulk;
            if (results.empty()) started = std::chrono::steady_clock::now();
            auto props = std::make_shared<Props>(ReadProps(job));
            results.push_back({std::move(job), std::move(props)});
            // A slow second handler must not hold back the first usable row.
            if (first_video) break;
        } while (results.size() < kPublishBatch &&
                 std::chrono::steady_clock::now() - started < kPublishInterval);
        {
            std::lock_guard lock(s.m);
            if (!results.empty()) {
                const uint64_t next = s.revision.load(std::memory_order_relaxed) + 1;
                bool published = false;
                for (auto& result : results) {
                    const auto& job = result.job;
                    if (job.cancelled && job.cancelled->load(std::memory_order_acquire)) continue;
                    if (s.cache.size() >= kCacheLimit && !s.cache.contains(job.path)) {
                        s.cache.clear();
                        s.folder_revisions.clear();
                        s.cache_reset_revision = next;
                    }
                    s.cache[job.path] = Cached{job.mtime, job.size, std::move(result.props)};
                    const size_t slash = job.path.find_last_of(L"\\/");
                    s.folder_revisions[FolderKey(job.path.substr(0, slash))] = next;
                    published = true;
                }
                s.busy -= results.size();
                if (published) s.revision.store(next, std::memory_order_release);
            }
        }
    }
}

}  // namespace

std::wstring CameraLabel(const std::wstring& make, const std::wstring& model) {
    if (model.empty()) return make;
    if (make.empty()) return model;
    // Most makers repeat their name in the model ("Canon EOS R5", "NIKON Z 6").
    const size_t n = make.size();
    if (model.size() >= n && CompareStringOrdinal(model.c_str(), static_cast<int>(n), make.c_str(),
                                                  static_cast<int>(n), TRUE) == CSTR_EQUAL)
        return model;
    // "NIKON CORPORATION" + "NIKON Z 6": the first word is enough.
    const size_t space = make.find(L' ');
    if (space != std::wstring::npos && model.size() >= space &&
        CompareStringOrdinal(model.c_str(), static_cast<int>(space), make.c_str(),
                             static_cast<int>(space), TRUE) == CSTR_EQUAL)
        return model;
    return make + L" " + model;
}

Props ReadProps(const Job& job) {
    Props out;
    if ((job.cancelled && job.cancelled->load(std::memory_order_acquire)) ||
        job.kind == Kind::None || (job.attrs & kNeverOpen)) return out;
    if (job.kind == Kind::Model) return model::Read(job);
    const PROPERTYKEY photo_keys[] = {PKEY_Photo_DateTaken, PKEY_Image_HorizontalSize,
        PKEY_Image_VerticalSize, PKEY_Photo_CameraManufacturer, PKEY_Photo_CameraModel,
        PKEY_Photo_ISOSpeed, PKEY_Photo_LensModel};
    const PROPERTYKEY music_keys[] = {PKEY_Title, PKEY_Music_Artist, PKEY_Music_AlbumArtist,
        PKEY_Music_AlbumTitle, PKEY_Music_TrackNumber, PKEY_Media_Duration,
        PKEY_Music_Genre, PKEY_Media_Year, PKEY_Audio_EncodingBitrate, PKEY_Audio_SampleRate, PKEY_Audio_ChannelCount};
    const PROPERTYKEY video_keys[] = {PKEY_Media_Duration, PKEY_Video_FrameWidth,
        PKEY_Video_FrameHeight, PKEY_Video_FrameRate, PKEY_Video_EncodingBitrate, PKEY_Video_FourCC,
        PKEY_Video_Compression, PKEY_Title, PKEY_Audio_SampleRate, PKEY_Audio_ChannelCount};
    const PROPERTYKEY* keys = photo_keys;
    UINT count = ARRAYSIZE(photo_keys);
    if (job.kind == Kind::Music) { keys = music_keys; count = ARRAYSIZE(music_keys); }
    if (job.kind == Kind::Video) { keys = video_keys; count = ARRAYSIZE(video_keys); }
    // Worker-side fallback also works when no Shell property handler exists.
    const auto finish = [&]() {
        if (job.kind == Kind::Video &&
            (!job.cancelled || !job.cancelled->load(std::memory_order_acquire))) ReadMatroskaProps(job.path, out);
        return out;
    };
    IShellItem2* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(ShellPath(job.path).c_str(), nullptr,
                                          IID_PPV_ARGS(&item))) || !item) return finish();
    IPropertyStore* store = nullptr;
    // Ask only for columns used by this media kind, avoiding unrelated property providers.
    const HRESULT hr = item->GetPropertyStoreForKeys(keys, count, GPS_DEFAULT, IID_PPV_ARGS(&store));
    item->Release();
    if (FAILED(hr) || !store) return finish();
    if (job.kind == Kind::Music || job.kind == Kind::Video) {
        out.channels = Narrow(Number(store, PKEY_Audio_ChannelCount));
        out.sample_rate = Narrow(Number(store, PKEY_Audio_SampleRate));
    }
    switch (job.kind) {
    case Kind::Photo:
        out.iso = Narrow(Number(store, PKEY_Photo_ISOSpeed));
        out.lens = Text(store, PKEY_Photo_LensModel);
        out.taken = Number(store, PKEY_Photo_DateTaken);
        out.width = Narrow(Number(store, PKEY_Image_HorizontalSize));
        out.height = Narrow(Number(store, PKEY_Image_VerticalSize));
        out.camera = CameraLabel(Text(store, PKEY_Photo_CameraManufacturer), Text(store, PKEY_Photo_CameraModel));
        break;
    case Kind::Music:
        out.title = Text(store, PKEY_Title);
        out.artist = Text(store, PKEY_Music_Artist);
        if (out.artist.empty()) out.artist = Text(store, PKEY_Music_AlbumArtist);
        out.album = Text(store, PKEY_Music_AlbumTitle);
        out.track = Narrow(Number(store, PKEY_Music_TrackNumber));
        out.genre = Text(store, PKEY_Music_Genre);
        out.year = Narrow(Number(store, PKEY_Media_Year));
        out.bitrate = Narrow(Number(store, PKEY_Audio_EncodingBitrate));
        out.duration = Number(store, PKEY_Media_Duration);
        break;
    case Kind::Video:
        out.duration = Number(store, PKEY_Media_Duration);
        out.width = Narrow(Number(store, PKEY_Video_FrameWidth));
        out.height = Narrow(Number(store, PKEY_Video_FrameHeight));
        out.fps_milli = Narrow(Number(store, PKEY_Video_FrameRate));
        out.title = Text(store, PKEY_Title);
        out.bitrate = Narrow(Number(store, PKEY_Video_EncodingBitrate));
        if (const auto code = Narrow(Number(store, PKEY_Video_FourCC))) {
            for (unsigned shift = 0; shift < 32; shift += 8) {
                const auto c = static_cast<wchar_t>((code >> shift) & 255u);
                if (c < 32 || c > 126) { out.codec.clear(); break; }
                out.codec += c;
            }
        }
        if (out.codec.empty()) {
            out.codec = Text(store, PKEY_Video_Compression);
            if (out.codec.starts_with(L"{")) out.codec.clear();
        }
        break;
    default:
        break;
    }
    store->Release();
    return finish();
}

uint64_t Revision() {
    return State().revision.load(std::memory_order_acquire);
}

uint64_t Revision(const std::wstring& folder) {
    Shared& s = State();
    const auto key = FolderKey(folder);
    std::lock_guard lock(s.m);
    const auto found = s.folder_revisions.find(key);
    return found == s.folder_revisions.end() ? s.cache_reset_revision : found->second;
}

void Cancel(const void* owner) {
    Shared& s = State();
    std::lock_guard lock(s.m);
    CancelLocked(s, owner);
}

void Request(const void* owner, std::vector<Job> jobs) {
    Shared& s = State();
    bool start = false;
    {
        std::lock_guard lock(s.m);
        // This owner's previous folder; then its new files go first.
        CancelLocked(s, owner);
        std::erase_if(s.owners, [](const auto& entry) { return entry.second.expired(); });
        auto generation = std::make_shared<std::atomic<bool>>(false);
        s.owners[owner] = generation;
        std::deque<Job> fresh;
        for (Job& job : jobs) {
            if (job.kind == Kind::None || Current(s, job)) continue;
            job.owner = owner;
            job.cancelled = generation;
            fresh.push_back(std::move(job));
        }
        s.queue.insert(s.queue.begin(), std::make_move_iterator(fresh.begin()),
                       std::make_move_iterator(fresh.end()));
        start = !s.started && !s.queue.empty();
        if (start) s.started = true;
    }
    if (start) std::thread(Run).detach();
    s.wake.notify_one();
}

std::shared_ptr<const Props> Find(const std::wstring& path, uint64_t mtime, uint64_t size) {
    Shared& s = State();
    std::lock_guard lock(s.m);
    const auto it = s.cache.find(path);
    if (it == s.cache.end() || it->second.mtime != mtime || it->second.size != size) return nullptr;
    return it->second.props;
}

size_t Pending() {
    Shared& s = State();
    std::lock_guard lock(s.m);
    return s.queue.size() + s.busy;
}

void ForEachInFolder(const std::wstring& prefix,
                     const std::function<void(std::wstring_view name, uint64_t mtime, uint64_t size,
                                              const Props& props)>& fn) {
    if (prefix.empty()) return;
    Shared& s = State();
    std::lock_guard lock(s.m);
    for (const auto& [path, cached] : s.cache) {
        if (!cached.props || path.size() <= prefix.size() || !path.starts_with(prefix)) continue;
        const std::wstring_view name = std::wstring_view(path).substr(prefix.size());
        if (name.find(L'\\') != std::wstring_view::npos) continue;   // a subfolder's file
        fn(name, cached.mtime, cached.size, *cached.props);
    }
}

}  // namespace pulse::app::media
