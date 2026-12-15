#pragma once

#include "entry_sort.h"
#include "folder_view_prefs.h"
#include "media_column_prefs.h"
#include "media_props.h"
#include "../fs/fs_snapshot.h"
#include "../ui/ui_view_model.h"
#include "../common/text_format.h"

namespace pulse::app {

// Snapshot-bound metadata shared by the main browser and picker hosts.
struct MediaColumnsState {
    fs::SnapshotPtr snapshot;
    std::wstring path, key;
    std::wstring prefix;   // the folder, ending in a backslash
    media::Kind kind = media::Kind::None;
    int profile_override = 0;
    bool reading = false;
    bool dimensions_only = false;
    bool nested = false;
};

namespace browser_media {

inline uint64_t Ticks(const FILETIME& t) noexcept {
    return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

inline std::wstring Prefix(const std::wstring& folder) {
    return !folder.empty() && folder.back() == L'\\' ? folder : folder + L"\\";
}

// Local folders only: on a share every read would cross the network.
inline bool Eligible(const std::wstring& path) {
    if (path.empty() || fs::IsVirtualPath(path) || fs::IsUncPath(path)) return false;
    return !path.starts_with(L"\\\\") || (path.starts_with(L"\\\\?\\") && !path.starts_with(L"\\\\?\\UNC\\"));
}

// Tree rows carry absolute paths. Two children can have the same leaf and
// timestamp, so a root-relative lookup would silently display the wrong file.
inline std::wstring MediaPath(const std::wstring& prefix, const fs::DirEntry& entry) {
    return entry.full_path.empty() ? prefix + entry.name : entry.full_path;
}

inline media::Kind Classify(const std::vector<fs::DirEntry>& entries, bool* has_photos = nullptr) {
    media::Tally tally;
    for (const auto& e : entries) tally.Add(e.name, e.is_dir);
    if (has_photos) *has_photos = tally.photo != 0;
    return media::Classify(tally);
}

// Every host owns its cancellation key. No provider calls during painting.
inline std::shared_ptr<const MediaColumnsState> Build(const void* owner, const fs::SnapshotPtr& snapshot,
                                                       const std::wstring& folder, const MediaViews& views,
                                                       bool sorting_or_grouping, bool compact_photo_hint = false) {
    auto state = std::make_shared<MediaColumnsState>();
    state->snapshot = snapshot;
    state->path = folder;
    state->key = FolderPrefKey(folder);
    state->profile_override = views.Override(state->key);
    if (state->profile_override > 0) {
        state->kind = static_cast<media::Kind>(state->profile_override);
    } else if (state->profile_override == 0) {
        bool photos = false;
        state->kind = Classify(*snapshot, &photos);
        state->dimensions_only = compact_photo_hint && photos && state->kind == media::Kind::None;
    }
    state->reading = state->dimensions_only || (state->kind != media::Kind::None && (sorting_or_grouping ||
        views.Get(state->key, static_cast<int>(state->kind)).fields != 0));
    if (!state->reading) { media::Cancel(owner); return state; }
    state->prefix = Prefix(folder);
    std::vector<media::Job> jobs;
    for (const fs::DirEntry& e : *snapshot) {
        if (e.is_dir) continue;
        const media::Kind kind = media::KindOfName(e.name);
        if (kind == media::Kind::None || (state->dimensions_only && kind != media::Kind::Photo)) continue;
        // A model scan is useful only in the model profile. In mixed audio and
        // video folders keep shared properties such as duration available.
        if ((kind == media::Kind::Model) != (state->kind == media::Kind::Model)) continue;
        media::Job job;
        job.path = MediaPath(state->prefix, e);
        if (!e.full_path.empty()) {
            if (!Eligible(e.full_path)) continue;
            if (job.path.size() != state->prefix.size() + e.name.size() ||
                !job.path.starts_with(state->prefix)) state->nested = true;
        }
        job.mtime = Ticks(e.mtime);
        job.size = e.size;
        job.attrs = e.attrs;
        job.kind = kind;
        jobs.push_back(std::move(job));
    }
    media::Request(owner, std::move(jobs));
    return state;
}

inline std::wstring Cell(const MediaColumnsState& state, int source, ui::SortColumn column) {
    if (!state.snapshot || source < 0 || static_cast<size_t>(source) >= state.snapshot->size()) return {};
    const fs::DirEntry& e = (*state.snapshot)[static_cast<size_t>(source)];
    if (e.is_dir) return {};
    const auto props = media::Find(MediaPath(state.prefix, e), Ticks(e.mtime), e.size);
    if (!props) return {};
    switch (column) {
    case ui::SortColumn::MediaTaken: {
        if (!props->taken) return {};
        FILETIME ft{static_cast<DWORD>(props->taken & 0xFFFFFFFFu), static_cast<DWORD>(props->taken >> 32)};
        return format::LocalFileTime(ft);
    }
    case ui::SortColumn::MediaDims: return media::FormatDimensions(props->width, props->height);
    case ui::SortColumn::MediaCamera: return props->camera;
    case ui::SortColumn::MediaTitle: return props->title;
    case ui::SortColumn::MediaArtist: return props->artist;
    case ui::SortColumn::MediaAlbum: return props->album;
    case ui::SortColumn::MediaDuration: return media::FormatDuration(props->duration);
    case ui::SortColumn::MediaFps: return media::FormatFrameRate(props->fps_milli);
    case ui::SortColumn::MediaTrack: return props->track ? std::to_wstring(props->track) : L"";
    case ui::SortColumn::MediaGenre: return props->genre;
    case ui::SortColumn::MediaYear: return props->year ? std::to_wstring(props->year) : L"";
    case ui::SortColumn::MediaBitrate:
        return props->bitrate ? std::to_wstring((props->bitrate + 500ull) / 1000) + L" kbps" : L"";
    case ui::SortColumn::MediaSampleRate:
        return props->sample_rate ? std::to_wstring(props->sample_rate) + L" Hz" : L"";
    case ui::SortColumn::MediaChannels: return props->channels ? std::to_wstring(props->channels) : L"";
    case ui::SortColumn::MediaCodec: return props->codec;
    case ui::SortColumn::MediaVertices: return props->vertices ? std::to_wstring(props->vertices) : L"";
    case ui::SortColumn::MediaFaces: return props->faces ? std::to_wstring(props->faces) : L"";
    case ui::SortColumn::MediaIso: return props->iso ? std::to_wstring(props->iso) : L"";
    case ui::SortColumn::MediaLens: return props->lens;
    default: return {};
    }
}

inline void Decorate(ui::PaneViewModel& out, const std::shared_ptr<const MediaColumnsState>& state,
                     const MediaViews& views) {
    if (!state || state->kind == media::Kind::None) return;
    out.media_layout = views.Get(state->key, static_cast<int>(state->kind));
    out.media_columns = static_cast<uint8_t>(state->kind);
    if (!state->reading || !out.media_layout.fields) return;
    out.media_cell = [state](int source, ui::SortColumn column) { return Cell(*state, source, column); };
}

inline void SortKeys(const std::wstring& folder, const std::vector<fs::DirEntry>& entries, ui::SortColumn column,
              std::vector<MediaSortKey>& keys) {
    keys.clear();
    keys.assign(entries.size(), MediaSortKey{});
    const std::wstring prefix = Prefix(folder);
    std::wstring path;
    for (size_t i = 0; i < entries.size(); ++i) {
        const fs::DirEntry& e = entries[i];
        if (e.is_dir) continue;
        if (e.full_path.empty()) { path = prefix; path += e.name; }
        else path = e.full_path;
        const auto props = media::Find(path, Ticks(e.mtime), e.size);
        if (!props) continue;
        MediaSortKey& key = keys[i];
        switch (column) {
        case ui::SortColumn::MediaTaken: key.number = props->taken; key.known = key.number != 0; break;
        case ui::SortColumn::MediaDims:
            key.number = uint64_t{props->width} * props->height;
            key.known = key.number != 0;
            break;
        case ui::SortColumn::MediaCamera: key.text = props->camera; key.known = !key.text.empty(); break;
        case ui::SortColumn::MediaTitle: key.text = props->title; key.known = !key.text.empty(); break;
        case ui::SortColumn::MediaArtist:
            // Then by album and track, so each album plays in order.
            key.text = props->artist + L'\x1F' + props->album;
            key.number = props->track;
            key.known = !props->artist.empty();
            break;
        case ui::SortColumn::MediaAlbum:
            key.text = props->album;
            key.number = props->track;
            key.known = !key.text.empty();
            break;
        case ui::SortColumn::MediaDuration: key.number = props->duration; key.known = key.number != 0; break;
        case ui::SortColumn::MediaFps: key.number = props->fps_milli; key.known = key.number != 0; break;
        case ui::SortColumn::MediaTrack: key.number = props->track; key.known = key.number != 0; break;
        case ui::SortColumn::MediaGenre: key.text = props->genre; key.known = !key.text.empty(); break;
        case ui::SortColumn::MediaYear: key.number = props->year; key.known = key.number != 0; break;
        case ui::SortColumn::MediaBitrate: key.number = props->bitrate; key.known = key.number != 0; break;
        case ui::SortColumn::MediaSampleRate: key.number = props->sample_rate; key.known = key.number != 0; break;
        case ui::SortColumn::MediaChannels: key.number = props->channels; key.known = key.number != 0; break;
        case ui::SortColumn::MediaCodec: key.text = props->codec; key.known = !key.text.empty(); break;
        case ui::SortColumn::MediaVertices: key.number = props->vertices; key.known = key.number != 0; break;
        case ui::SortColumn::MediaFaces: key.number = props->faces; key.known = key.number != 0; break;
        case ui::SortColumn::MediaIso: key.number = props->iso; key.known = key.number != 0; break;
        case ui::SortColumn::MediaLens: key.text = props->lens; key.known = !key.text.empty(); break;
        default: break;
        }
    }
}

} // namespace browser_media
} // namespace pulse::app
