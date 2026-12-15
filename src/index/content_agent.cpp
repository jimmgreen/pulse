#include "content_agent.h"
#include "content_search.h"
#include "content_search_protocol.h"
#include "content_instant_session.h"
#ifdef PULSE_SEARCH_ENHANCED
#include "search_pack/semantic.h"
#endif
#include "content_session_office_cache.h"
#include "content_change_tracker.h"
#include "content_folders.h"
#include "../common/current_user_security.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <vector>
#include <thread>
#include <mutex>
#include <map>
#include <memory>
#include <set>

namespace pulse::index {
namespace {

bool ReadAll(HANDLE pipe, void* output, DWORD size) {
    auto* bytes = static_cast<uint8_t*>(output);
    while (size) {
        DWORD read = 0;
        if (!ReadFile(pipe, bytes, size, &read, nullptr) || !read) return false;
        bytes += read;
        size -= read;
    }
    return true;
}

bool WriteAll(HANDLE pipe, const void* input, DWORD size) {
    const auto* bytes = static_cast<const uint8_t*>(input);
    while (size) {
        DWORD written = 0;
        if (!WriteFile(pipe, bytes, size, &written, nullptr) || !written) return false;
        bytes += written;
        size -= written;
    }
    return true;
}

bool ParseRequest(const std::vector<uint8_t>& payload, ContentSearchRequest& request) {
    ipc::PayloadReader reader(payload.data(), payload.size());
    uint32_t mode = 0;
    uint32_t flags = 0;
    uint32_t maximum_hits = 0;
    if (!reader.GetU64(request.generation) || !reader.GetU32(mode) ||
        !reader.GetU32(flags) || !reader.GetU64(request.maximum_file_bytes) ||
        !reader.GetU32(maximum_hits) || !reader.GetString(request.root) ||
        !reader.GetString(request.needle)) return false;
    if (mode > static_cast<uint32_t>(ContentSearchMode::Duplicates) ||
        request.root.size() > 32768 || request.needle.size() > 4096 ||
        request.maximum_file_bytes > 64ull * 1024ull * 1024ull ||
        (mode == static_cast<uint32_t>(ContentSearchMode::Duplicates) && maximum_hits > 10000)) return false;
    request.mode = static_cast<ContentSearchMode>(mode);
    request.recursive = (flags & 1) != 0;
    request.case_sensitive = (flags & 2) != 0;
    request.skip_system_locations = (flags & 4) != 0;
    request.whole_word = (flags & 8) != 0;
    const bool roots_only = (flags & 16) != 0 && request.mode == ContentSearchMode::Content;
    request.allow_uncovered_root = (flags & 32) != 0;
    request.progressive_hits = (flags & 64) != 0;
    request.related_hits = (flags & 128) != 0;
    request.maximum_hits = maximum_hits;
    if (reader.remaining() >= 12) {
        uint32_t extra_roots = 0;
        if (!reader.GetU64(request.minimum_file_bytes) || !reader.GetU32(extra_roots) ||
            extra_roots > 32) return false;
        std::vector<std::wstring> extras;
        extras.reserve(extra_roots);
        for (uint32_t i = 0; i < extra_roots; ++i) {
            std::wstring extra;
            if (!reader.GetString(extra) || extra.empty() || extra.size() > 32768) return false;
            extras.push_back(std::move(extra));
        }
        if (!request.root.empty()) request.roots.push_back(request.root);
        request.roots.insert(request.roots.end(), extras.begin(), extras.end());
        // The root field was only the first folder of a multi-folder search.
        if (roots_only) request.root.clear();
        if (reader.remaining() >= 12) {
            uint32_t match_mode = 0;
            uint32_t extra_needles = 0;
            if (!reader.GetU32(match_mode) || !reader.GetU32(extra_needles) ||
                extra_needles > 32 || match_mode > 2) return false;
            request.match_mode = static_cast<ContentMatchMode>(match_mode);
            request.needles.reserve(extra_needles);
            for (uint32_t i = 0; i < extra_needles; ++i) {
                std::wstring needle;
                if (!reader.GetString(needle) || needle.size() > 4096) return false;
                if (!needle.empty()) request.needles.push_back(std::move(needle));
            }
            uint32_t excluded = 0;
            if (!reader.GetU32(excluded) || excluded > 32) return false;
            request.excluded_needles.reserve(excluded);
            for (uint32_t i = 0; i < excluded; ++i) {
                std::wstring needle;
                if (!reader.GetString(needle) || needle.size() > 4096) return false;
                if (!needle.empty()) request.excluded_needles.push_back(std::move(needle));
            }
            uint32_t candidates = 0;
            if (!reader.GetU32(candidates) || candidates > 10000) return false;
            request.candidate_paths.reserve(candidates);
            for (uint32_t i = 0; i < candidates; ++i) {
                std::wstring path;
                if (!reader.GetString(path) || path.empty() || path.size() > 32768) return false;
                request.candidate_paths.push_back(std::move(path));
            }
        }
    } else if (!request.root.empty()) {
        request.roots.push_back(request.root);
    }
    if (reader.remaining() && !reader.GetString(request.filename_query)) return false;
    if (reader.remaining()) {
        uint32_t sort = 0, descending = 0;
        if (!reader.GetU32(sort) || sort > 5 || !reader.GetU32(descending) || descending > 1) return false;
        request.sort = static_cast<ContentResultSort>(sort); request.sort_desc = descending != 0;
    }
    if (request.mode == ContentSearchMode::Duplicates && request.roots.empty() && request.candidate_paths.empty()) return false;
    if (request.root.empty() && !request.roots.empty() && !roots_only) request.root = request.roots.front();
    if (reader.remaining()) {
        uint32_t version = 0;
        if (!reader.GetU32(version) || version != 1 || !reader.GetU64(request.session_id)) return false;
    }
    if (reader.remaining() && (!reader.GetU64(request.maximum_document_bytes) || !request.maximum_document_bytes ||
        request.maximum_document_bytes > 512ull * 1024 * 1024)) return false;
    if (reader.remaining()) {
        uint32_t task_scan = 0;
        if (!reader.GetU32(task_scan) || task_scan > 1) return false;
        request.task_scan = task_scan != 0;
    }
    return reader.remaining() == 0;
}

bool SendBatch(HANDLE pipe, const ContentSearchProgress& progress,
               const std::vector<ContentHit>& hits) {
    ipc::PayloadWriter writer;
    writer.PutU64(progress.generation);
    writer.PutU64(progress.scanned_files);
    writer.PutU64(progress.scanned_bytes);
    uint32_t flags = progress.done ? 1u : 0u;
    if (progress.truncated) flags |= 2u;
    if (progress.live) flags |= 4u;
    if (progress.delta) flags |= 8u;
    writer.PutU32(flags);
    writer.PutU32(progress.error);
    writer.PutU32(static_cast<uint32_t>(progress.phase));
    writer.PutU64(progress.total_files);
    writer.PutString(progress.current_root);
    writer.PutU32(static_cast<uint32_t>(hits.size()));
    for (const auto& hit : hits) {
        writer.PutString(hit.path);
        writer.PutString(hit.name);
        writer.PutString(hit.snippet);
        writer.PutU64(hit.size);
        writer.PutU64(hit.modified);
        writer.PutU32(hit.line);
        writer.PutU32(hit.group | (hit.removed ? 0x80000000u : 0u));
    }
    writer.PutU64(progress.index_revision);
    writer.PutU32(static_cast<uint32_t>(hits.size()));
    for(const auto& hit:hits) writer.PutU64(hit.file_id);
    content::PutSubscriptionStatus(writer, progress);
    const auto header = content::Header(content::RSP_BATCH,
        static_cast<uint32_t>(writer.data().size()));
    return WriteAll(pipe, &header, sizeof(header)) &&
        (writer.data().empty() || WriteAll(pipe, writer.data().data(),
                                          static_cast<DWORD>(writer.data().size())));
}

} // namespace

int RunContentAgent(const std::wstring& token) {
    if (token.empty() || token.size() > 64 ||
        !std::all_of(token.begin(), token.end(), [](wchar_t c) {
            return iswalnum(c) || c == L'-' || c == L'_';
        })) return ERROR_INVALID_PARAMETER;
    CurrentUserSecurityAttributes security;
    if (!security) return ERROR_ACCESS_DENIED;
    const std::wstring pipe_name = content::PipeName(token);
    HANDLE pipe = CreateNamedPipeW(pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 64 * 1024, 64 * 1024, 0, security.get());
    if (pipe == INVALID_HANDLE_VALUE) return static_cast<int>(GetLastError());
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
        const DWORD error = GetLastError();
        CloseHandle(pipe);
        return static_cast<int>(error);
    }
    ipc::MsgHeader header{};
    if (!ReadAll(pipe, &header, sizeof(header)) || header.magic != content::kMagic ||
        header.type != content::REQ_SEARCH || header.payload_size > content::kMaximumPayload) {
        CloseHandle(pipe);
        return ERROR_INVALID_DATA;
    }
    std::vector<uint8_t> payload(header.payload_size);
    if (header.payload_size && !ReadAll(pipe, payload.data(), header.payload_size)) {
        CloseHandle(pipe);
        return ERROR_BROKEN_PIPE;
    }
    ContentSearchRequest request;
    if (!ParseRequest(payload, request)) {
        CloseHandle(pipe);
        return ERROR_INVALID_DATA;
    }
    std::atomic<bool> cancelled{false};
    const bool ok = RunContentSearch(request, cancelled,
        [pipe](const ContentSearchProgress& progress, std::vector<ContentHit> hits) {
            return SendBatch(pipe, progress, hits);
        });
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    return ok ? 0 : ERROR_CANCELLED;
}

int RunPersistentContentAgent(const std::wstring& token, DWORD parent_pid, bool read_only) {
    return RunPersistentContentAgent(token, parent_pid, read_only ? ContentAgentMode::Observer : ContentAgentMode::LegacyWriter);
}
int RunPersistentContentAgent(const std::wstring& token, DWORD parent_pid, ContentAgentMode mode) {
    if (token.empty() || token.size() > 64 || !parent_pid ||
        !std::all_of(token.begin(), token.end(), [](wchar_t c) { return iswalnum(c) || c == L'-' || c == L'_'; })) return ERROR_INVALID_PARAMETER;
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    if (!parent) return static_cast<int>(GetLastError());
    CurrentUserSecurityAttributes security;
    if (!security) { CloseHandle(parent); return ERROR_ACCESS_DENIED; }
    const auto database_path = mode == ContentAgentMode::Instant ? config_storage::DatabasePath() : std::wstring{};
    ContentIndex index(database_path, mode);
    std::atomic<bool> stopping{false};
    HANDLE accept_thread = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
            &accept_thread, THREAD_TERMINATE, FALSE, 0)) {
        const DWORD error = GetLastError();
        CloseHandle(parent);
        return static_cast<int>(error);
    }
    HANDLE shutdown_requested = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE accept_finished = shutdown_requested ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
    if (!accept_finished) {
        const DWORD error = GetLastError();
        if (shutdown_requested) CloseHandle(shutdown_requested);
        CloseHandle(accept_thread);
        CloseHandle(parent);
        return static_cast<int>(error);
    }
    std::thread monitor([&] {
        HANDLE events[]{parent, shutdown_requested, accept_finished};
        const DWORD wake = WaitForMultipleObjects(3, events, FALSE, INFINITE);
        if (wake != WAIT_OBJECT_0 && wake != WAIT_OBJECT_0 + 1) return;
        stopping = true;
        // Cancellation only affects an already-pending synchronous call. If stop
        // arrived just before ConnectNamedPipe, retry until the accept loop exits.
        do {
            CancelSynchronousIo(accept_thread);
        } while (WaitForSingleObject(accept_finished, 10) == WAIT_TIMEOUT);
    });
    struct Handler { std::thread thread; std::shared_ptr<std::atomic<bool>> done, shutdown_reply; };
    std::vector<Handler> handlers;
    std::mutex sessions_mu;
    std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> sessions;
    std::set<uint64_t> cancelled_generations;
    // One bounded cache for the most recently searched tab, never one per handler.
    uint64_t office_session = 0, office_generation = 0;
    std::shared_ptr<ContentSessionOfficeCache> office_cache;
#ifdef PULSE_SEARCH_ENHANCED
    std::shared_ptr<enhanced::Session> semantic_cache;
#endif
    std::shared_ptr<ContentChangeTracker> changes;
    // A folder writer belongs to this on-demand agent, never the file-name
    // service. Client shutdown or loss of the parent tears it down too.
    std::mutex folders_mu;
    std::unique_ptr<ContentIndex> folders;
    const auto folder_db = mode == ContentAgentMode::Instant ? FolderDatabasePath() : std::wstring{};
    const auto pipe_name = content::PipeName(token);
    while (!stopping.load()) {
        for (auto it = handlers.begin(); it != handlers.end();) {
            if (it->done->load()) { it->thread.join(); it = handlers.erase(it); } else ++it;
        }
        HANDLE pipe = CreateNamedPipeW(pipe_name.c_str(), PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            16, 64 * 1024, 64 * 1024, 0, security.get());
        if (pipe == INVALID_HANDLE_VALUE) break;
        if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(pipe); if (stopping) break; continue; }
        if (stopping) { CloseHandle(pipe); break; }
        auto done = std::make_shared<std::atomic<bool>>(false);
        auto shutdown_reply = std::make_shared<std::atomic<bool>>(false);
        handlers.push_back({std::thread([&, pipe, done, shutdown_reply] {
            ipc::MsgHeader header{};
            bool valid = ReadAll(pipe, &header, sizeof(header)) && header.magic == content::kMagic && header.payload_size <= content::kMaximumPayload;
            std::vector<uint8_t> payload(valid ? header.payload_size : 0);
            if (valid && !payload.empty()) valid = ReadAll(pipe, payload.data(), header.payload_size);
            if (valid && (header.type == content::REQ_SEARCH || header.type == content::REQ_SUBSCRIBE)) {
                ContentSearchRequest request;
                if (ParseRequest(payload, request) && request.mode == ContentSearchMode::Content) {
                    if (mode == ContentAgentMode::Instant) {
                        const auto normalize = [](auto& path) { return content_remote::Normalize(path); };
                        if (!normalize(request.root) || !std::all_of(request.roots.begin(), request.roots.end(), normalize) ||
                            !std::all_of(request.candidate_paths.begin(), request.candidate_paths.end(), normalize)) {
                            ContentSearchProgress invalid;
                            invalid.generation = request.generation;
                            invalid.done = true;
                            invalid.error = ERROR_INVALID_PARAMETER;
                            SendBatch(pipe, invalid, {});
                            FlushFileBuffers(pipe);
                            DisconnectNamedPipe(pipe);
                            CloseHandle(pipe);
                            *done = true;
                            return;
                        }
                        if (content_remote::Unc(request.root) || mounted::IsExplicit(request.root))
                            request.allow_uncovered_root = false;
                    }
                    auto cancel = std::make_shared<std::atomic<bool>>(false);
                    request.subscribe = header.type == content::REQ_SUBSCRIBE;
#ifdef PULSE_SEARCH_ENHANCED
                    const bool semantic = !enhanced::SemanticText(request).empty();
                    if (semantic && request.task_scan) request.subscribe = false;
                    std::shared_ptr<enhanced::Session> embeddings;
#endif
                    std::shared_ptr<ContentSessionOfficeCache> memo;
                    std::shared_ptr<ContentChangeTracker> tracker;
                    {
                        std::lock_guard lock(sessions_mu);
                        *cancel = cancelled_generations.contains(request.generation);
                        sessions[request.generation] = cancel;
                        if (mode == ContentAgentMode::Instant && !*cancel && request.session_id) {
                            if (office_session != request.session_id) {
#ifdef PULSE_SEARCH_ENHANCED
                                semantic_cache.reset();
#endif
                                if (office_cache) office_cache->Retire();
                                office_cache.reset();
                                changes.reset();
                                office_session = request.session_id;
                                office_generation = 0;
                            }
                            if (!office_cache) {
                                try { office_cache = std::make_shared<ContentSessionOfficeCache>(); }
                                catch (const std::bad_alloc&) {} // optional; normal search still works
                            }
                            office_generation = (std::max)(office_generation, request.generation);
                            if (office_cache) office_cache->BeginGeneration(request.generation);
                            memo = office_cache;
#ifdef PULSE_SEARCH_ENHANCED
                            if (!semantic) semantic_cache.reset();
                            else {
                                if (!semantic_cache) semantic_cache = enhanced::NewSession();
                                embeddings = semantic_cache;
                            }
#endif
                            if (!changes) {
                                try { changes = std::make_shared<ContentChangeTracker>(); }
                                catch (const std::bad_alloc&) {}
                            }
                            tracker = changes;
                        }
                    }
                    do {
                        uint64_t revision = request.after_revision;
                        std::vector<std::wstring> elected;
                        const auto refresh = [&](const std::vector<std::wstring>& changed) {
                            if (elected.empty() || *cancel || stopping) return;
                            std::vector<std::wstring> requested;
                            std::erase_if(elected, [&](const auto& root) {
                                if (!changed.empty() && std::none_of(changed.begin(), changed.end(), [&](const auto& path) {
                                    return ContentPathUnder(ContentScopeKey(path), ContentScopeKey(root));
                                })) return false;
                                requested.push_back(root);
                                return true;
                            });
                            if (requested.empty()) return;
                            std::lock_guard lock(folders_mu);
                            if (!folders) folders = std::make_unique<ContentIndex>(
                                folder_db, ContentAgentMode::LegacyWriter, requested);
                            else folders->RefreshRoots(requested);
                        };
                        const auto send = [&](const auto& progress, auto hits) {
                            if (progress.done) revision = progress.index_revision;
                            // A live deletion can arrive without another SearchTask.
                            const bool sent = SendBatch(pipe, progress, hits);
                            if (sent && progress.delta && !elected.empty() && !hits.empty()) {
                                std::vector<std::wstring> paths;
                                for (const auto& hit : hits) paths.push_back(hit.path);
                                refresh(paths);
                            }
                            return sent;
                        };
                        if (mode == ContentAgentMode::Instant) {
                            ContentIndex query(database_path, ContentAgentMode::Instant);
                            query.BindSessionOfficeCache(memo);
#ifdef PULSE_SEARCH_ENHANCED
                            query.BindSemanticSession(embeddings);
#endif
                            const auto selected = ReadContentFolders(folder_db);
                            bool local_feed = false;
                            const auto external = [](const auto& path) {
                                return content_remote::Unc(path) || mounted::IsExplicit(path);
                            };
                            bool remote = external(request.root) ||
                                std::any_of(request.roots.begin(), request.roots.end(), external);
                            if (!selected.roots.empty()) {
                                auto live = query.Configuration();
                                auto scoped = selected;
                                std::erase_if(scoped.roots, [&](const auto& root) {
                                    return !SelectedForQuery(root, request.root);
                                });
                                auto allowed = SelectedContentFolders(live, scoped);
                                if (!allowed.roots.empty() && config_storage::SameConfig(scoped, allowed)) {
                                    IncludeNetworkFolders(live, allowed);
                                    const auto roots = ContentTaskRoots(live, request);
                                    local_feed = live.shared_scope && std::any_of(roots.begin(), roots.end(),
                                        [&](const auto& path) { return !external(path); });
                                    std::erase_if(allowed.roots, [&](const auto& root) {
                                        const auto key = ContentScopeKey(root.path);
                                        return std::none_of(roots.begin(), roots.end(), [&](const auto& path) {
                                            return ContentPathUnder(key, path) || ContentPathUnder(path, key);
                                        });
                                    });
                                    for (const auto& root : allowed.roots) {
                                        remote |= external(root.path);
                                        // A narrowed search must not schedule a second walk of
                                        // siblings outside the user's current provider scope.
                                        if (OnDemandRoot(root) && (!request.recursive || !request.candidate_paths.empty() ||
                                            !request.filename_query.empty() || request.minimum_file_bytes ||
                                            ContentScopeKey(request.root) != ContentScopeKey(root.path))) continue;
                                        elected.push_back(root.path);
                                    }
                                    if (!allowed.roots.empty()) query.UseFolderCache(folder_db, refresh, allowed);
                                }
                            }
                            // The local file feed cannot prove continuity on SMB.
                            // Each remote request must check the live directory.
                            if (remote) {
                                request.subscribe = request.subscribe && local_feed;
                                request.after_revision = 0;
                            } else query.BindChangeTracker(tracker);
                            RunInstantContentSession(query, request, *cancel, send);
                            break;
                        }
                        const bool ok = request.task_scan && !request.incremental && !request.after_revision
                            ? index.SearchTask(request, *cancel, send) : index.Search(request, *cancel, send);
                        if (!ok || !request.subscribe || cancel->load() || stopping.load()) break;
                        request.after_revision = revision;
                        request.incremental = true;
                        while (!cancel->load() && !stopping.load() && !index.WaitForRevision(revision, *cancel, 250)) {}
                    } while (!cancel->load() && !stopping.load());
                    { std::lock_guard lock(sessions_mu); sessions.erase(request.generation); }
                }
            } else if (valid) {
                ipc::PayloadReader reader(payload.data(), payload.size());
                DWORD error = 0;
                ContentIndexStatus folder_status;
                ContentIndexConfig selected;
                const bool managing = header.type == content::REQ_FOLDERS || header.type == content::REQ_FOLDER_STATUS;
                switch (header.type) {
                case content::REQ_FOLDERS:
                case content::REQ_FOLDER_STATUS: {
                    std::lock_guard lock(folders_mu);
                    if (folder_db.empty()) { error = ERROR_NOT_SUPPORTED; break; }
                    if (header.type == content::REQ_FOLDERS) {
                        ContentIndexConfig input;
                        if (!content::GetConfig(reader, input) || reader.remaining()) { error = ERROR_INVALID_PARAMETER; break; }
                        const auto live = ContentIndex(database_path, ContentAgentMode::Instant).Configuration();
                        const auto previous = ReadContentFolders(folder_db);
                        std::vector<std::wstring> added;
                        for (auto& root : input.roots) {
                            const auto old = std::find_if(previous.roots.begin(), previous.roots.end(), [&](const auto& item) {
                                return mounted::PathEqual(item.path, root.path);
                            });
                            // Do not reinterpret an existing cloud binding as a new
                            // SMB/WebDAV selection while editing a different folder.
                            if (old != previous.roots.end() && !old->mount_device.empty()) {
                                root = *old;
                                continue;
                            }
                            if (!content_remote::Normalize(root.path)) { error = ERROR_INVALID_PARAMETER; break; }
                            if (old == previous.roots.end()) {
                                root.mount_device = mounted::DeviceKey(root.path);
                                if (OnDemandRoot(root)) added.push_back(root.path);
                            }
                        }
                        if (error) break;
                        const auto next = SelectedContentFolders(live, input);
                        // Validate the canonical path, including exclusions and
                        // reparse points, before authorizing a writer.
                        ContentIndex setup(folder_db, ContentAgentMode::Instant);
                        if (next.roots.size() != input.roots.size() ||
                            std::any_of(next.roots.begin(), next.roots.end(), [](const auto& root) {
                                const auto key = ContentScopeKey(root.path) + L"\\";
                                return IsInternalContentPath(root.path) || key.find(L"\\..\\") != std::wstring::npos ||
                                    key.find(L"\\.\\") != std::wstring::npos || key.find(L'\0') != std::wstring::npos;
                            }) || !(folders ? *folders : setup).Configure(next)) {
                            error = ERROR_INVALID_PARAMETER;
                        } else if (!folders) {
                            folders = std::make_unique<ContentIndex>(folder_db, ContentAgentMode::LegacyWriter, added);
                        } else if (!added.empty()) folders->RefreshRoots(added);
                    }
                    selected = ReadContentFolders(folder_db);
                    if (folders) {
                        folder_status = folders->Status();
                        if (!folder_status.error && (!config_storage::SameConfig(folders->Configuration(), selected) ||
                            !folders->WaitUntilIdle(0))) folder_status.indexing = true;
                    } else if (!error) error = ERROR_NOT_READY;
                    break;
                }
                case content::REQ_CONFIG: { ContentIndexConfig config; if (!content::GetConfig(reader, config) || !index.Configure(config)) error = ERROR_INVALID_PARAMETER; break; }
                case content::REQ_CANCEL: {
                    uint64_t generation = 0;
                    if (!reader.GetU64(generation)) break;
                    std::lock_guard lock(sessions_mu);
                    cancelled_generations.insert(generation);
                    if (cancelled_generations.size() > 256) cancelled_generations.erase(cancelled_generations.begin());
                    const auto it = sessions.find(generation);
                    if (it != sessions.end()) *it->second = true;
                    // An explicit close (unlike an inter-generation cancel) carries a session.
                    uint64_t closed = 0;
                    if (reader.GetU64(closed) && closed && closed == office_session && generation >= office_generation) {
                        if (office_cache) office_cache->Retire();
                        office_cache.reset();
                        changes.reset();
#ifdef PULSE_SEARCH_ENHANCED
                        semantic_cache.reset();
#endif
                        office_session = office_generation = 0;
                    }
                    break;
                }
                case content::REQ_PAUSE: index.Pause(true); break;
                case content::REQ_RESUME: index.Pause(false); break;
                case content::REQ_REBUILD: index.Rebuild(); break;
                case content::REQ_SHUTDOWN: *shutdown_reply = true; stopping = true; SetEvent(shutdown_requested); break;
                case content::REQ_STATUS: break;
                default: error = ERROR_INVALID_PARAMETER; break;
                }
                auto status = managing ? folder_status : index.Status(); if (error) status.error = error;
                ipc::PayloadWriter writer; content::PutStatus(writer, status);
                content::PutConfig(writer, managing ? selected : index.Configuration());
                const auto response = content::Header(content::RSP_STATUS, static_cast<uint32_t>(writer.data().size()));
                WriteAll(pipe, &response, sizeof(response)); WriteAll(pipe, writer.data().data(), static_cast<DWORD>(writer.data().size()));
            }
            FlushFileBuffers(pipe); DisconnectNamedPipe(pipe); CloseHandle(pipe); *done = true;
        }), done, shutdown_reply});
    }
    SetEvent(accept_finished);
    monitor.join();
    stopping = true;
    { std::lock_guard lock(sessions_mu); for (auto& entry : sessions) *entry.second = true; }
    // FlushFileBuffers on the shutdown pipe waits for the client to read
    // the ACK. Cancelling it immediately can discard even a buffered header.
    // Give only this handler a bounded drain interval with its parent alive.
    const ULONGLONG drain_until = GetTickCount64() + 750;
    for (;;) {
        bool all_done = true;
        const bool drain = GetTickCount64() < drain_until &&
            WaitForSingleObject(parent, 0) == WAIT_TIMEOUT;
        for (auto& handler : handlers) {
            if (handler.done->load()) continue;
            all_done = false;
            if (!drain || !handler.shutdown_reply->load())
                CancelSynchronousIo(handler.thread.native_handle());
        }
        if (all_done) break;
        Sleep(5);
    }
    for (auto& handler : handlers) handler.thread.join();
    CloseHandle(accept_finished); CloseHandle(shutdown_requested);
    CloseHandle(parent); CloseHandle(accept_thread);
    return 0;
}
} // namespace pulse::index
