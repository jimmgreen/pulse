// Included inside pulse::ops: independent execution state, shared admission/history.
namespace {
bool InteractiveRequestShape(const OpRequest& req) {
    if (req.sources.empty() || IsShellTransferRequest(req) || req.is_undo || req.undo_group ||
        req.generated_output || req.generated_directory_replay || req.duplicate_cleanup || req.lock_retry ||
        req.only_if_empty || !req.close_first.empty() || req.rename_authorized || req.rename_completed ||
        req.authorized_rename_identity || !req.authorized_rename_identities.empty() ||
        (!req.template_file.empty() && (req.type != OpType::CreateTextFile || !req.template_data.empty())) ||
        req.template_data.size() > 1024 * 1024 ||
        !req.new_names.empty()) return false;
    if (req.collision_policy != CollisionPolicy::System &&
        !(req.collision_policy == CollisionPolicy::KeepBoth && (req.type == OpType::CreateFolder ||
          req.type == OpType::CreateTextFile || req.type == OpType::Rename || req.type == OpType::Copy ||
          req.type == OpType::Move))) return false;
    switch (req.type) {
    case OpType::CreateFolder: case OpType::CreateTextFile: case OpType::Rename:
    case OpType::Copy: case OpType::Move: case OpType::RealDelete: case OpType::RecycleDelete: return true;
    default: return false;
    }
}

bool InteractiveKnownShape(const OpRequest& req) {
    if (req.sources.empty() || IsShellTransferRequest(req) || req.generated_output || req.generated_directory_replay ||
        req.is_undo || req.duplicate_cleanup || req.authorized_rename_identity || !req.authorized_rename_identities.empty())
        return false;
    switch (req.type) {
    case OpType::Rename: return req.sources.size() == 1 && IsRenameFilename(req.new_name);
    case OpType::Copy: case OpType::Move:
        return !req.dest_dir.empty() && (req.new_name.empty() ||
            (req.type == OpType::Move && req.sources.size() == 1 && IsRenameFilename(req.new_name)));
    case OpType::CreateFolder: case OpType::CreateTextFile: case OpType::RecycleDelete: case OpType::RealDelete: return true;
    default: return false;
    }
}
std::vector<interactive_names::Root> InteractiveRoots(const OpRequest& req) {
    using interactive_names::Family;
    std::vector<interactive_names::Root> roots;
    if (!InteractiveKnownShape(req)) return roots;
    for (const auto& source : req.sources) {
        auto original = interactive_names::Make(source);
        if (original.parent.empty() || original.leaf.empty()) return {};
        const bool keep = req.collision_policy == CollisionPolicy::KeepBoth;
        if (keep && req.type == OpType::CreateFolder) original.family = Family::NumberedDirectory;
        if (keep && req.type == OpType::CreateTextFile) original.family = Family::NumberedFile;
        if (req.type == OpType::Copy || req.type == OpType::Move)
            roots.push_back(interactive_names::Make(JoinPath(req.dest_dir,
                req.new_name.empty() ? original.leaf : req.new_name), Family::Transfer));
        else if (req.type == OpType::Rename)
            roots.push_back({original.parent, req.new_name, keep ? Family::NumberedUnknown : Family::Exact});
        // A copy only reads its source; a move, rename or delete changes it.
        original.read = req.type == OpType::Copy;
        roots.push_back(std::move(original));
    }
    if (!req.template_file.empty()) {
        auto tmpl = interactive_names::Make(req.template_file);
        tmpl.read = true;
        roots.push_back(std::move(tmpl));
    }
    // Recycles on one volume share its Recycle Bin (payload names, index, quota):
    // a footprint on the bin keeps them in order with each other.
    if (req.type == OpType::RecycleDelete) {
        std::set<std::wstring> bins;
        for (const auto& source : req.sources) {
            const auto plain = pulse::path::StripExtendedPathPrefix(source);
            if (plain.size() >= 3 && plain[1] == L':') bins.insert(std::wstring(1, static_cast<wchar_t>(std::towupper(plain[0]))) + L":\\$Recycle.Bin");
        }
        for (const auto& bin : bins) roots.push_back(interactive_names::Make(bin));
    }
    return roots;
}
using InteractiveFootprint = std::vector<interactive_names::Root>;
wchar_t InteractiveDrive(const InteractiveFootprint& roots) {
    wchar_t letter = 0;
    for (const auto& root : roots) {
        if (root.parent.size() < 3 || root.parent[1] != L':' || root.parent[2] != L'\\') return 0;
        const auto current = static_cast<wchar_t>(std::towupper(root.parent[0]));
        if (letter && current != letter) return 0;
        letter = current;
    }
    return letter;
}
bool InteractiveRequestsConflict(const InteractiveFootprint& left, wchar_t left_drive,
                                const InteractiveFootprint& right, wchar_t right_drive) {
    if (left.empty() || right.empty()) return true;
    const auto overlap = [](const auto& a, const auto& b) {
        for (const auto& x : a) for (const auto& y : b)
            if (!(x.read && y.read) && interactive_names::Overlaps(x, y)) return true;
        return false;
    };
    if (left_drive && left_drive == right_drive) return overlap(left, right);
    auto a = left, b = right;
    if (!interactive_names::NormalizeVolumes(a, b, [](wchar_t key, std::wstring& result) {
        const wchar_t mount[]{key, L':', L'\\', L'\0'};
        wchar_t volume[MAX_PATH]{};
        if (!GetVolumeNameForVolumeMountPointW(mount, volume, MAX_PATH)) return false;
        result = volume; return true;
    })) return true;
    return overlap(a, b);
}

// Admission checks run only on the scheduler, never on the window thread.
// Reject namespace aliases and reparse ancestors rather than guessing identities.
struct InteractivePathProof {
    std::set<std::wstring> volumes, plain_directories;
    // Links met on the way (as written -> where they lead, \\?\Volume{...}\...).
    std::vector<std::pair<std::wstring, std::wstring>> aliases;
};
bool InteractivePlainPath(const std::wstring& input, bool may_be_missing, InteractivePathProof& proof) {
    const auto value = pulse::path::StripExtendedPathPrefix(input);
    if (value.size() < 3 || value[1] != L':' || value[2] != L'\\' ||
        value.find(L'~') != std::wstring::npos || value.find(L'/') != std::wstring::npos ||
        value.find(L':', 2) != std::wstring::npos || value.find(L"\\\\") != std::wstring::npos) return false;
    const std::filesystem::path path(value);
    for (const auto& component : path) {
        const auto part = component.wstring();
        if (component == L"." || component == L".." || (!part.empty() && (part.back() == L'.' || part.back() == L' '))) return false;
    }
    const auto root = path.root_path().wstring();
    if (!proof.volumes.contains(root)) {
        // Local disks, USB sticks included; a share's names cannot be proven to be its only names.
        const UINT type = GetDriveTypeW(root.c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) return false;
        wchar_t volume[MAX_PATH]{};
        if (!GetVolumeNameForVolumeMountPointW(root.c_str(), volume, MAX_PATH)) return false;
        proof.volumes.insert(root);
    }
    auto current = path;
    bool first = true;
    for (;;) {
        const auto name = current.wstring();
        if (proof.plain_directories.contains(name)) break;
        const DWORD attrs = GetFileAttributesW(LongPathForApi(name).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            if (!first || !may_be_missing || (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)) return false;
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            const auto api = LongPathForApi(name);
            const auto kind = ClassifyInteractiveReparse(api);
            if (kind == InteractiveReparse::Unsafe) return false;
            if (kind == InteractiveReparse::Link) {
                // Where it leads is fully resolved, links above it included:
                // the footprint gets that place as well as these names.
                const bool known = std::any_of(proof.aliases.begin(), proof.aliases.end(),
                    [&](const auto& alias) { return interactive_names::Equal(alias.first, name); });
                if (!known) {
                    auto target = ResolveInteractiveLink(api);
                    if (target.empty() || proof.aliases.size() >= 64) return false;
                    proof.aliases.emplace_back(name, std::move(target));
                }
                break;
            }
            // In place (cloud placeholder, dedup, WOF): plain.
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) proof.plain_directories.insert(name);
            else if (!first) return false;
        }
        else if (attrs & FILE_ATTRIBUTE_DIRECTORY) proof.plain_directories.insert(name);
        else if (!first) return false;
        if (current == current.root_path()) break;
        const auto parent = current.parent_path();
        if (parent.empty() || parent == current) return false;
        current = parent;
        first = false;
    }
    return true;
}

bool InteractivePlainRequest(const OpRequest& req, InteractivePathProof& proof) {
    if (!InteractiveKnownShape(req)) return false;
    bool batched = false;
    if (req.sources.size() >= SourceListing::kMinSourcesPerFolder) {
        const auto parent = ParentOf(req.sources.front());
        const auto same_parent = [&](const std::wstring& p) {
            const auto slash = p.rfind(L'\\');
            const auto length = !parent.empty() && parent.back() == L'\\' ? parent.size() - 1 : parent.size();
            return slash == length && !p.compare(0, parent.size(), parent);
        };
        if (!parent.empty() && std::all_of(req.sources.begin(), req.sources.end(), same_parent)) {
            if (!InteractivePlainPath(parent, false, proof)) return false;
            std::vector<std::wstring> leaves;
            leaves.reserve(req.sources.size());
            for (const auto& path : req.sources) leaves.push_back(FileName(path));
            InteractiveSiblingListing siblings;
            if (siblings.Read(parent, leaves, GetTickCount64() + 100)) {
                for (const auto& name : leaves)
                    if (siblings.Get(name) == InteractiveSiblingListing::Kind::Unsafe) return false;
                batched = true;
            }
        }
    }
    if (!batched) for (const auto& source : req.sources) if (!InteractivePlainPath(source, true, proof)) return false;
    return (req.dest_dir.empty() || InteractivePlainPath(req.dest_dir, false, proof)) &&
        (req.template_file.empty() || InteractivePlainPath(req.template_file, false, proof));
}
bool InteractivePlainRequest(const OpRequest& req) {
    InteractivePathProof proof; // Never carry a positive reparse proof across admissions.
    return InteractivePlainRequest(req, proof);
}

// Each footprint entry reached through a link also stands where the link leads.
void AddInteractiveAliasRoots(InteractiveFootprint& roots,
                              const std::vector<std::pair<std::wstring, std::wstring>>& aliases) {
    if (aliases.empty()) return;
    const size_t count = roots.size();
    for (size_t i = 0; i < count; ++i) {
        const std::wstring full = roots[i].parent + roots[i].leaf;
        for (const auto& [link, target] : aliases) {
            if (!interactive_names::Starts(full, link) ||
                (full.size() > link.size() && full[link.size()] != L'\\')) continue;
            auto mirrored = interactive_names::Make(target + full.substr(link.size()), roots[i].family);
            mirrored.read = roots[i].read;
            roots.push_back(std::move(mirrored));
        }
    }
}

// Places a target-tree walk found links leading to: written into, whole.
void AddInteractiveLinkRoots(InteractiveFootprint& roots, const std::vector<std::wstring>& links) {
    for (const auto& link : links) roots.push_back(interactive_names::Make(link));
}

// Everything a request may touch: exact places by name, plus whole volumes and
// the network where names prove nothing (interactive_scope.h).
struct InteractiveScope {
    InteractiveFootprint roots;
    std::set<std::wstring> volumes;   // \\?\volume{...}\, lowercase
    bool network = false;
    bool everything = false;
    bool walk_target = true;          // the target tree is local: walk it for links
};
enum class InteractiveClash { None, Names, Volume, Network, Unknown };

// A request whose paths are all plain and local (InteractivePlainRequest).
InteractiveScope PlainInteractiveScope(const OpRequest& req, const InteractivePathProof& proof) {
    InteractiveScope scope;
    scope.roots = InteractiveRoots(req);
    AddInteractiveAliasRoots(scope.roots, proof.aliases);
    if (scope.roots.empty()) scope.everything = true;
    return scope;
}

// Any other request: names where they can be proven, widened elsewhere.
InteractiveScope WideInteractiveScope(const OpRequest& req, InteractiveDriveCache& drives) {
    InteractiveScope scope;
    auto roots = InteractiveRoots(req);
    if (roots.empty()) { scope.everything = true; return scope; }
    InteractivePathProof proof;
    for (auto& root : roots) {
        const std::wstring full = root.parent + root.leaf;
        if (full.size() >= 2 && full[0] == L'\\' && full[1] == L'\\') {
            const auto server = InteractiveUncServer(full);
            if (InteractiveIsLocalServer(server)) { scope.everything = true; return scope; }
            scope.network = true;
            continue;
        }
        if (full.size() < 3 || full[1] != L':' || full[2] != L'\\') { scope.everything = true; return scope; }
        const UINT type = drives.Type(full[0]);
        if (type == DRIVE_REMOTE) {
            const auto& server = drives.MappedServer(full[0]);
            if (server.empty() || InteractiveIsLocalServer(server)) { scope.everything = true; return scope; }
            scope.network = true;
            continue;
        }
        if ((type == DRIVE_FIXED || type == DRIVE_REMOVABLE) && InteractivePlainPath(full, true, proof)) {
            scope.roots.push_back(root);
            continue;
        }
        const auto& volume = drives.Volume(full[0]);
        if (volume.empty()) { scope.everything = true; return scope; }
        scope.volumes.insert(volume);
    }
    AddInteractiveAliasRoots(scope.roots, proof.aliases);
    if (!req.dest_dir.empty()) {
        const auto& dest = req.dest_dir;
        scope.walk_target = dest.size() >= 3 && dest[1] == L':' && dest[2] == L'\\' &&
            drives.Type(dest[0]) != DRIVE_REMOTE;
    }
    return scope;
}

InteractiveClash InteractiveScopesClash(const InteractiveScope& a, const InteractiveScope& b, InteractiveDriveCache& drives) {
    if (a.everything || b.everything) return InteractiveClash::Unknown;
    if (a.network && b.network) return InteractiveClash::Network;
    const auto touches = [&](const InteractiveScope& wide, const InteractiveScope& other) {
        if (wide.volumes.empty()) return false;
        for (const auto& volume : other.volumes) if (wide.volumes.contains(volume)) return true;
        for (const auto& root : other.roots) {
            const auto volume = drives.VolumeOfParent(root.parent);
            if (volume.empty() || wide.volumes.contains(volume)) return true;
        }
        return false;
    };
    if (touches(a, b) || touches(b, a)) return InteractiveClash::Volume;
    if (!a.roots.empty() && !b.roots.empty() &&
        InteractiveRequestsConflict(a.roots, InteractiveDrive(a.roots), b.roots, InteractiveDrive(b.roots)))
        return InteractiveClash::Names;
    return InteractiveClash::None;
}

// A queued undo never runs in a lane, but what comes after it may: it touches
// the places its reversed request names, every one of them changed (undoing a
// copy deletes the copies). Shapes not known by name stand for everything.
InteractiveScope UndoInteractiveScope(const OpRequest& undo, InteractiveDriveCache& drives) {
    OpRequest named = undo;
    named.is_undo = false;
    named.undo_group = 0;
    if (!InteractiveKnownShape(named)) return InteractiveScope{.everything = true};
    auto scope = WideInteractiveScope(named, drives);
    for (auto& root : scope.roots) root.read = false;
    return scope;
}

// A copy, move or permanent delete with network paths: may run in a lane
// beside local work (never beside another network operation).
bool InteractiveWideEligible(const OpRequest& req) {
    return InteractiveRequestShape(req) && InteractiveKnownShape(req) && req.sources.size() <= 20000 &&
        (req.type == OpType::Copy || req.type == OpType::Move || req.type == OpType::RealDelete);
}

bool InteractiveTargetTreeKnown(const OpRequest& req, InteractiveTreeWalkBudget& budget,
                                std::vector<std::wstring>* links = nullptr) {
    if (req.type != OpType::Copy && req.type != OpType::Move) return true;
    std::vector<std::wstring> pending;
    bool batched = false;
    if (req.sources.size() >= SourceListing::kMinSourcesPerFolder) {
        std::vector<std::wstring> leaves;
        leaves.reserve(req.sources.size());
        for (const auto& source : req.sources) leaves.push_back(FileName(source));
        InteractiveSiblingListing siblings;
        if (siblings.Read(req.dest_dir, leaves, budget.deadline)) {
            for (const auto& name : leaves) {
                if (!budget.Visit()) return false;
                const auto kind = siblings.Get(name);
                if (kind == InteractiveSiblingListing::Kind::Unsafe) return false;
                if (kind == InteractiveSiblingListing::Kind::Directory) pending.push_back(JoinPath(req.dest_dir, name));
            }
            batched = true;
        }
    }
    if (!batched) for (const auto& source : req.sources)
        pending.push_back(JoinPath(req.dest_dir, req.type == OpType::Move && req.sources.size() == 1 && !req.new_name.empty()
            ? req.new_name : FileName(source)));
    return WalkPlainInteractiveTargets(pending, budget, LongPathForApi, JoinPath, links);
}

// Whether a request may run in a lane beside other operations. Any size,
// folders and several items are fine; what must hold is that every path is a
// plain local path (InteractivePlainRequest) and the items are not links. A
// taken target is fine too: the lane asks about the conflict itself, and the
// scheduler walks the target tree for links before admitting the request.
bool InteractiveEligibleFile(const OpRequest& req, InteractivePathProof& proof) {
    constexpr size_t kMaxLaneSources = 20000;  // beyond this, the checks below cost more than queueing
    if (!InteractiveRequestShape(req) || req.sources.size() > kMaxLaneSources || !InteractivePlainRequest(req, proof))
        return false;
    const bool create = req.type == OpType::CreateFolder || req.type == OpType::CreateTextFile;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!req.template_file.empty() && (!GetFileAttributesExW(LongPathForApi(req.template_file).c_str(),
        GetFileExInfoStandard, &data) || (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        data.nFileSizeHigh || data.nFileSizeLow > 1024 * 1024)) return false;
    if (create) {
        return req.collision_policy == CollisionPolicy::KeepBoth ||
            GetFileAttributesW(LongPathForApi(req.sources.front()).c_str()) == INVALID_FILE_ATTRIBUTES;
    }
    for (const auto& source : req.sources) {
        // The item itself may be a cloud placeholder; a link stays out (copying a
        // link is not copying what it leads to).
        if (!GetFileAttributesExW(LongPathForApi(source).c_str(), GetFileExInfoStandard, &data) ||
            ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
             ClassifyInteractiveReparse(LongPathForApi(source)) != InteractiveReparse::Plain)) return false;
        if (req.type == OpType::Copy || req.type == OpType::Move) {
            const auto target = JoinPath(req.dest_dir, req.new_name.empty() ? FileName(source) : req.new_name);
            if (!InteractivePlainPath(target, true, proof)) return false;
        } else if (req.type == OpType::Rename) {
            const auto target = JoinPath(ParentOf(source), req.new_name);
            if (!InteractivePlainPath(target, true, proof)) return false;
            // A KeepBoth rename only tries the reserved numbered names without replacing anything.
            if (GetFileAttributesW(LongPathForApi(target).c_str()) != INVALID_FILE_ATTRIBUTES &&
                req.collision_policy != CollisionPolicy::KeepBoth) return false;
        }
    }
    return true;
}
}

std::shared_ptr<OpsManager> OpsManager::InteractiveExecutor(uint64_t task_id) const {
    if (!task_id) return nullptr;
    std::lock_guard lock(mutex_);
    for (const auto& lane : lanes_)
        if (lane.item && lane.item->seq == task_id) return lane.executor;
    return nullptr;
}

bool OpsManager::AnyLaneBusyLocked() const {
    return std::any_of(lanes_.begin(), lanes_.end(), [](const Lane& lane) { return lane.item.has_value(); });
}

std::shared_ptr<OpsManager> OpsManager::PresentedInteractiveExecutor() const {
    std::lock_guard lock(mutex_);
    std::shared_ptr<OpsManager> first;
    for (const auto& lane : lanes_) {
        if (!lane.item) continue;
        const auto child = lane.executor->Status();
        if (child.authorization != AuthorizationState::None || child.phase == OpPhase::WaitingForConflict)
            return lane.executor;
        if (!first) first = lane.executor;
    }
    return active_item_ ? nullptr : first;
}

std::vector<OpStatus> OpsManager::ActiveStatuses(bool include_queued) const {
    return TaskList(include_queued ? SIZE_MAX : 0).tasks;
}

OpsManager::TaskListSnapshot OpsManager::TaskList(size_t queued_limit) const {
    TaskListSnapshot snapshot;
    auto& result = snapshot.tasks;
    std::vector<std::shared_ptr<OpsManager>> busy;
    {
        std::lock_guard lock(mutex_);
        if (active_item_ && status_.active && status_.task_id == active_item_->seq) result.push_back(StatusLocked());
        for (const auto& lane : lanes_) if (lane.item) busy.push_back(lane.executor);
    }
    for (const auto& executor : busy) {
        auto status = executor->Status();
        if (status.active) result.push_back(std::move(status));
    }
    if (queued_limit) {
        std::lock_guard lock(mutex_);
        const bool lanes_full = std::all_of(lanes_.begin(), lanes_.end(), [](const Lane& lane) { return lane.item.has_value(); });
        // Only running rows can be duplicated between the two snapshots.
        // Waiting requests have unique sequence numbers, even during replay.
        const size_t running = result.size();
        std::vector<const QueueItem*> pending;
        pending.reserve((std::min)(queued_limit, queue_.size()));
        for (const auto& item : queue_) {
            const auto type = item.req.type;
            if (item.cancel_requested || item.controlled || !item.open_path.empty() || !item.open_paths.empty() ||
                (type != OpType::Copy && type != OpType::Move && type != OpType::RecycleDelete && type != OpType::RealDelete))
                continue;
            // A lane merged back or the main worker took it between the two locks.
            if (std::any_of(result.begin(), result.end(), [&](const OpStatus& s) { return s.task_id == item.seq; })) continue;
            if (pending.size() < queued_limit) {
                pending.push_back(&item);
            } else {
                const auto older = [](const auto* left, const auto* right) { return left->seq < right->seq; };
                if (snapshot.omitted_queued == 0) std::make_heap(pending.begin(), pending.end(), older);
                ++snapshot.omitted_queued;
                // A history request may have been pushed to the front with a
                // newer id. Match the full list's task-id order in that case.
                if (item.seq < pending.front()->seq) {
                    std::pop_heap(pending.begin(), pending.end(), older);
                    pending.back() = &item;
                    std::push_heap(pending.begin(), pending.end(), older);
                }
            }
        }
        result.reserve(running + pending.size());
        for (const auto* value : pending) {
            const auto& item = *value;
            OpStatus queued;
            queued.active = true;
            queued.type = item.req.type;
            queued.phase = OpPhase::Queued;
            queued.task_id = item.seq;
            queued.total_items = item.req.sources.size();
            queued.source_label = item.req.sources.empty() ? std::wstring() : FileName(item.req.sources.front());
            queued.destination_label = FileName(item.req.dest_dir);
            queued.wait_reason = item.wait_reason != OpWaitReason::None ? item.wait_reason
                : lanes_full ? OpWaitReason::LanesFull : OpWaitReason::None;
            queued.pause_requested = item.transfer_paused;
            result.push_back(std::move(queued));
        }
    }
    const auto by_id = [](const OpStatus& a, const OpStatus& b) { return a.task_id < b.task_id; };
    if (!std::is_sorted(result.begin(), result.end(), by_id)) std::sort(result.begin(), result.end(), by_id);
    return snapshot;
}

bool OpsManager::InteractiveBlocksLocked(const QueueItem& item) const {
    // A delete cannot pause inside its backend. Keep it queued until the user
    // resumes it, including when the primary worker is the only one running.
    if (item.transfer_paused && !item.cancel_requested &&
        (item.req.type == OpType::RealDelete || item.req.type == OpType::RecycleDelete)) return true;
    // The main worker starts the next queued item when no lane runs, or when
    // the scheduler cleared that item against the lanes running now (or fewer
    // of them): it then cannot touch what they touch. Otherwise a queued item
    // waiting for one lane would also wait for every lane started after it.
    if (!AnyLaneBusyLocked()) return false;
    if (item.copy_remainder || item.seq == 0 || item.seq != primary_cleared_seq_ || item.cancel_requested) return true;
    for (const auto& lane : lanes_)
        if (lane.item && std::find(primary_cleared_lanes_.begin(), primary_cleared_lanes_.end(), lane.item->seq) ==
            primary_cleared_lanes_.end()) return true;
    return false;
}

// The scheduler: merges lanes that finished, and starts queued work in a free
// lane when it cannot touch anything running (the main worker's operation or
// any lane's) or anything queued ahead of it. Whatever it cannot prove safe
// stays in the queue in order; a path really shared with a running operation
// is the one reason to wait.
void OpsManager::InteractiveThread() {
    InteractiveTreeWatch target_watch;
    uint64_t watched_primary = 0;
    bool cached_tree = false, watch_next_walk = false;
    std::vector<uint64_t> last_running;
    const auto merge_lane = [&](size_t index) {
        auto& lane = lanes_[index];
        auto& executor = *lane.executor;
        std::scoped_lock lock(mutex_, executor.mutex_);
        if (!lane.item || executor.active_item_ || !executor.queue_.empty()) return false;
        for (auto& entry : executor.undo_) {
            ClearRedoLocked();
            entry.redo_cleared = std::exchange(redo_cleared_pending_, false) || entry.redo_cleared;
            InsertUndoLocked(std::move(entry));
            ++undo_json_revision_;
        }
        executor.undo_.clear();
        TrimUndoHistory(undo_);
        for (auto& completed : executor.completions_) completions_.push_back(std::move(completed));
        executor.completions_.clear();
        for (auto& finished : executor.finished_tasks_) finished_tasks_.push_back(std::move(finished));
        executor.finished_tasks_.clear();
        for (auto& retry : executor.failed_retries_) failed_retries_.push_back(std::move(retry));
        executor.failed_retries_.clear();
        for (auto& retry : executor.copy_remainders_) copy_remainders_.push_back(std::move(retry));
        executor.copy_remainders_.clear();
        while (copy_remainders_.size() > 4) copy_remainders_.pop_front();
        while (failed_retries_.size() > 8) failed_retries_.pop_front();
        lock_retries_.merge(executor.lock_retries_);
        executor.lock_retries_.clear();
        while (lock_retries_.size() > 16) lock_retries_.erase(lock_retries_.begin());
        for (auto& final : executor.final_statuses_) {
            final.terminal_sequence = ++terminal_sequence_;
            final.completed_ops = ++status_.completed_ops;
            if (retained_task_ids_.contains(final.task_id)) retained_final_statuses_.insert_or_assign(final.task_id, final);
            final_statuses_.push_back(final);
            if (!active_item_) status_ = final;
        }
        executor.final_statuses_.clear();
        while (final_statuses_.size() > 16) final_statuses_.pop_front();
        lane.item.reset();
        BumpUiRevision();
        return true;
    };
    const auto lane_finished_locked = [&](size_t index) {
        const auto& lane = lanes_[index];
        if (!lane.item) return false;
        std::lock_guard child_lock(lane.executor->mutex_);
        return !lane.executor->active_item_ && lane.executor->queue_.empty();
    };
    // A cancelled waiting transfer has no worker, partial output or undo to
    // unwind. Retire it even if every worker is held at a conflict or paused.
    // Session-bound requests and history still finish on their owning worker.
    const auto retire_cancelled = [&](const QueueItem& item) {
        if (!item.cancel_requested || item.controlled || item.copy_remainder ||
            !item.open_path.empty() || !item.open_paths.empty() || !InteractiveRequestShape(item.req)) return false;
        const auto type = item.req.type;
        if (type != OpType::Copy && type != OpType::Move &&
            type != OpType::RealDelete && type != OpType::RecycleDelete) return false;
        OpStatus final;
        final.task_id = item.seq;
        final.type = type;
        final.phase = OpPhase::Failed;
        final.can_pause = false;
        final.started_tick = final.ended_tick = GetTickCount64();
        final.last_error_hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        final.last_error = l10n::Get(l10n::StringId::Canceled);
        final.summary = std::wstring(OpVerb(type)) + l10n::Get(l10n::StringId::Canceled_2).c_str();
        final.total_items = item.req.sources.size();
        final.source_label = FileName(item.req.sources.front());
        final.destination_dir = item.req.dest_dir;
        final.destination_label = FileName(item.req.dest_dir);
        final.terminal_sequence = ++terminal_sequence_;
        final.completed_ops = ++status_.completed_ops;
        FinishedTask receipt;
        receipt.task_id = item.seq;
        receipt.type = type;
        receipt.sources = item.req.sources;
        receipt.final_status = final;
        finished_tasks_.push_back(std::move(receipt));
        if (retained_task_ids_.contains(item.seq)) retained_final_statuses_.insert_or_assign(item.seq, final);
        if (!active_item_ && !AnyLaneBusyLocked()) status_ = final;
        final_statuses_.push_back(std::move(final));
        while (final_statuses_.size() > 16) final_statuses_.pop_front();
        return true;
    };
    for (;;) {
        QueueItem candidate;
        std::vector<QueueItem> running, predecessors;
        size_t position = 0;
        size_t free_lane = lanes_.size();
        bool merge = false;
        bool cancellations = false;
        bool for_primary = false;  // clearing the queue head for the idle main worker
        bool has_primary = false;  // running.front() is the main worker's operation
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] {
                if (!running_ || stopping_) return true;
                if (queued_cancel_pending_) { cancellations = true; return true; }
                for (size_t i = 0; i < lanes_.size(); ++i) if (lane_finished_locked(i)) { merge = true; return true; }
                // What runs changed: what waited for it gets another look.
                std::vector<uint64_t> now;
                if (active_item_) now.push_back(active_item_->seq);
                for (const auto& lane : lanes_) if (lane.item) now.push_back(lane.item->seq);
                if (now != last_running) {
                    last_running = now;
                    interactive_serial_only_.clear();
                    // A clearance holds for the lanes it saw: with others, look again.
                    primary_checked_seq_ = 0;
                    primary_cleared_seq_ = 0;
                }
                if (now.empty() || history_replay_ || recovery_cleanup_active_ || !recovery_cleanup_roots_.empty())
                    return false;
                if (active_item_ && (active_item_->controlled || active_item_->copy_remainder || active_item_->cancel_requested ||
                    active_item_->transfer_cancelled)) return false;
                // The main worker is idle only because lanes run: see whether the
                // head of the queue may start on it beside them.
                if (!active_item_ && !queue_.empty()) {
                    const auto& head = queue_.front();
                    if (head.seq != primary_checked_seq_ && head.seq != primary_cleared_seq_ && !head.cancel_requested && !head.copy_remainder &&
                        head.open_path.empty() && head.open_paths.empty()) { for_primary = true; return true; }
                }
                free_lane = lanes_.size();
                for (size_t i = 0; i < lanes_.size(); ++i) if (!lanes_[i].item) { free_lane = i; break; }
                if (free_lane == lanes_.size()) return false;
                // An undo or a controlled job keeps its place in the queue; what
                // comes after it may still start when it cannot touch what the
                // undo will (its scope is checked as a predecessor).
                for (position = 0; position < queue_.size(); ++position) {
                    const auto& item = queue_[position];
                    if (!item.controlled && !item.copy_remainder && !item.cancel_requested && !item.transfer_paused &&
                        !interactive_serial_only_.contains(item.seq) && InteractiveRequestShape(item.req)) return true;
                }
                return false;
            });
            if (!running_ || stopping_) break;
            if (cancellations) {
                queued_cancel_pending_ = false;
                std::erase_if(queue_, retire_cancelled);
                // A later job may have been rejected only because it touched the
                // cancelled predecessor. Re-evaluate it against all remaining jobs.
                interactive_serial_only_.clear();
                primary_checked_seq_ = 0;
                BumpUiRevision();
            } else if (for_primary) {
                position = 0;
                candidate = queue_.front();
                for (const auto& lane : lanes_) if (lane.item) running.push_back(*lane.item);
            } else if (!merge) {
                // The wait predicate selected this row under the same lock.
                candidate = queue_[position];
                has_primary = active_item_.has_value();
                if (active_item_) running.push_back(*active_item_);
                for (const auto& lane : lanes_) if (lane.item) running.push_back(*lane.item);
            }
        }
        if (cancellations) {
            cv_.notify_all();
            NotifyStatusChanged();
            PersistJournal();
            continue;
        }
        if (merge) {
            bool merged = false;
            for (size_t i = 0; i < lanes_.size(); ++i) merged = merge_lane(i) || merged;
            if (merged) {
                cv_.notify_all();
                NotifyStatusChanged();
                PersistJournal();
            }
            continue;
        }

        const auto started = GetTickCount64();
        uint32_t reject = 0;
        // Footprints: the names each request touches, plus where any link on
        // the way leads (interactive_links.h); target-tree walks add the places
        // links inside a target lead to.
        // Scopes: plain local requests by name; network paths, unprovable
        // names and unknown requests widened (interactive_scope.h).
        InteractiveDriveCache drives;
        const auto scope_of = [&](const OpRequest& req) {
            InteractivePathProof proof;
            return InteractivePlainRequest(req, proof) ? PlainInteractiveScope(req, proof) : WideInteractiveScope(req, drives);
        };
        // Which scope met which: names or a volume -> "same place", the
        // network -> "network turn", unknown -> just waits its turn.
        const auto clash_reject = [](InteractiveClash clash, uint32_t place) {
            return clash == InteractiveClash::Network ? 128u : clash == InteractiveClash::Unknown ? 4u : place;
        };
        InteractivePathProof candidate_proof;
        bool eligible = false;
        InteractiveScope scope;
        if (for_primary) {
            // The main worker runs any request: it needs a scope, not a lane shape.
            scope = candidate.controlled ? InteractiveScope{.everything = true}
                : candidate.req.is_undo ? UndoInteractiveScope(candidate.req, drives)
                : scope_of(candidate.req);
            eligible = !scope.everything;
            if (!eligible) reject = 2u;
        } else {
            const bool plain_candidate = InteractiveEligibleFile(candidate.req, candidate_proof);
            eligible = plain_candidate || InteractiveWideEligible(candidate.req);
            scope = plain_candidate ? PlainInteractiveScope(candidate.req, candidate_proof)
                : WideInteractiveScope(candidate.req, drives);
            if (!plain_candidate && scope.everything) reject = 2u;
        }
        std::vector<InteractiveScope> running_scopes(running.size());
        for (size_t i = 0; i < running.size() && !reject; ++i) {
            running_scopes[i] = running[i].req.is_undo ? UndoInteractiveScope(running[i].req, drives)
                : scope_of(running[i].req);
            if (const auto clash = InteractiveScopesClash(scope, running_scopes[i], drives); clash != InteractiveClash::None)
                reject = clash_reject(clash, 1u);
        }
        if (!reject && !eligible) reject = 2u;
        // A busy destination can block hundreds of requests. Reject those
        // against the running set first, without cloning the entire prefix
        // under the UI's queue lock on every attempt.
        if (!reject && position) {
            std::lock_guard lock(mutex_);
            if (queued_cancel_pending_ || queue_.size() <= position || queue_[position].seq != candidate.seq ||
                queue_[position].cancel_requested || queue_[position].transfer_paused) continue;
            predecessors.assign(queue_.begin(), queue_.begin() + static_cast<std::ptrdiff_t>(position));
        }
        std::vector<InteractiveScope> prior_scopes(predecessors.size());
        for (size_t i = 0; i < predecessors.size() && !reject; ++i) {
            // Cancelled while queued: it ends without touching anything (CancelTask).
            if (predecessors[i].cancel_requested && !predecessors[i].controlled) continue;
            prior_scopes[i] = predecessors[i].controlled ? InteractiveScope{.everything = true}
                : predecessors[i].req.is_undo ? UndoInteractiveScope(predecessors[i].req, drives)
                : scope_of(predecessors[i].req);
            if (const auto clash = InteractiveScopesClash(scope, prior_scopes[i], drives); clash != InteractiveClash::None)
                reject = clash_reject(clash, 8u);
        }
        // Walks are bounded by a deadline the scheduler extends only while the
        // candidate keeps its place in the queue.
        InteractiveTreeWalkBudget budget{stopping_, [&] {
            std::lock_guard lock(mutex_);
            if (!running_ || stopping_ || queued_cancel_pending_ || history_replay_ || recovery_cleanup_active_ ||
                !recovery_cleanup_roots_.empty() || queue_.size() <= predecessors.size()) return false;
            for (size_t i = 0; i < predecessors.size(); ++i)
                if (queue_[i].seq != predecessors[i].seq) return false;
            const auto& item = queue_[predecessors.size()];
            return item.seq == candidate.seq && !item.cancel_requested;
        }, GetTickCount64() + 250};
        bool reused_tree = false;
        bool found_links = false;
        uint32_t target_proof = 0;
        // Every place a running operation writes must be in its footprint: a
        // link inside its target tree adds where it leads.
        for (size_t i = 0; i < running.size() && !reject; ++i) {
            const auto& other = running[i];
            const bool primary = has_primary && i == 0;
            std::vector<std::wstring> links;
            PrimaryTargetTreeState tree_state;
            if (primary) {
                std::lock_guard lock(mutex_);
                if (primary_target_tree_.task_id == other.seq && primary_target_tree_.ready) tree_state = primary_target_tree_;
            }
            if (tree_state.ready) {
                if (!running_scopes[i].walk_target) { target_proof = 4u; }
                else if (tree_state.unsafe) { target_proof = 3u; reject = 16u; }
                else if (tree_state.safe_without_walk) { target_proof = 2u; reused_tree = true; }
                else {
                    target_proof = 1u;
                    auto pending = tree_state.preexisting_dirs;
                    if (!WalkPlainInteractiveTargets(pending, budget, LongPathForApi, JoinPath, &links)) reject = 16u;
                }
            } else {
                // A single concrete destination of the main worker is watched after an
                // expensive walk, so the many small requests beside one big merge do
                // not walk it again; never reused across changes or task ids, nor
                // when the walk found links (their places must be listed each time).
                const bool single_transfer = primary && other.req.sources.size() == 1 &&
                    (other.req.type == OpType::Copy || other.req.type == OpType::Move);
                if (watched_primary != other.seq) {
                    watched_primary = primary ? other.seq : watched_primary;
                    cached_tree = watch_next_walk = false;
                    target_watch.Reset();
                }
                std::wstring path;
                if (single_transfer && (cached_tree || watch_next_walk))
                    path = LongPathForApi(JoinPath(other.req.dest_dir, other.req.new_name.empty()
                        ? FileName(other.req.sources.front()) : other.req.new_name));
                reused_tree = single_transfer && cached_tree && !path.empty() && target_watch.Unchanged(other.seq, path);
                if (reused_tree) continue;
                if (single_transfer) {
                    cached_tree = false;
                    if (!path.empty()) target_watch.Arm(other.seq, path);
                }
                if (running_scopes[i].walk_target && !InteractiveTargetTreeKnown(other.req, budget, &links)) reject = 16u;
                if (single_transfer) {
                    cached_tree = !reject && links.empty() && !path.empty() && target_watch.Unchanged(other.seq, path);
                    watch_next_walk = budget.visited >= 64;
                    if (!cached_tree) target_watch.Reset();
                }
            }
            if (!links.empty()) { found_links = true; AddInteractiveLinkRoots(running_scopes[i].roots, links); }
        }
        // The candidate's own target, now that a taken one is allowed (a merge).
        if (!reject) {
            std::vector<std::wstring> links;
            if (scope.walk_target && !InteractiveTargetTreeKnown(candidate.req, budget, &links)) reject = 64u;
            if (!links.empty()) { found_links = true; AddInteractiveLinkRoots(scope.roots, links); }
        }
        for (size_t i = 0; i < predecessors.size() && !reject; ++i) {
            if (predecessors[i].cancel_requested && !predecessors[i].controlled) continue;
            std::vector<std::wstring> links;
            if (prior_scopes[i].walk_target && !InteractiveTargetTreeKnown(predecessors[i].req, budget, &links)) reject = 32u;
            if (!links.empty()) { found_links = true; AddInteractiveLinkRoots(prior_scopes[i].roots, links); }
        }
        // Places found through links in the trees: compare again with them.
        if (!reject && found_links) {
            for (size_t i = 0; i < running.size() && !reject; ++i)
                if (const auto clash = InteractiveScopesClash(scope, running_scopes[i], drives); clash != InteractiveClash::None)
                    reject = clash_reject(clash, 1u);
            for (size_t i = 0; i < predecessors.size() && !reject; ++i)
                if (const auto clash = InteractiveScopesClash(scope, prior_scopes[i], drives); clash != InteractiveClash::None)
                    reject = clash_reject(clash, 8u);
        }
        if (budget.interrupted) continue;  // a superseded walk is not a negative proof
        diagnostics::runtime::Event("ops_interactive_admission", {
            {"candidate_type", static_cast<uint32_t>(candidate.req.type)},
            {"running", static_cast<uint32_t>(running.size())},
            {"lane", static_cast<uint32_t>(free_lane)},
            {"predecessors", static_cast<uint32_t>(position)},
            {"reject", reject},
            {"target_proof", target_proof},
            {"visited", static_cast<uint32_t>(budget.visited)}, {"reused_tree", reused_tree ? 1u : 0u},
            {"walk_continuations", static_cast<uint32_t>(budget.continuations)},
            {"walk_ms", static_cast<uint32_t>(GetTickCount64() - started)}
        });
        if (for_primary) {
            std::unique_lock lock(mutex_);
            if (!running_ || stopping_) break;
            if (queue_.empty() || queue_.front().seq != candidate.seq || active_item_) continue;
            // Lanes started since the check were not compared: look again.
            bool unchanged = true;
            for (const auto& lane : lanes_)
                if (lane.item && std::none_of(running.begin(), running.end(),
                        [&](const QueueItem& item) { return item.seq == lane.item->seq; })) unchanged = false;
            if (!unchanged) continue;
            primary_checked_seq_ = candidate.seq;
            if (!reject) {
                primary_cleared_seq_ = candidate.seq;
                primary_cleared_lanes_.clear();
                for (const auto& item : running) primary_cleared_lanes_.push_back(item.seq);
            } else {
                queue_.front().wait_reason = (reject & 1u) ? OpWaitReason::SamePlace
                    : (reject & 128u) ? OpWaitReason::NetworkTurn : OpWaitReason::None;
                BumpUiRevision();
            }
            lock.unlock();
            cv_.notify_all();
            continue;
        }
        {
            std::unique_lock lock(mutex_);
            if (!running_ || stopping_) break;
            if (queued_cancel_pending_ || queue_.size() <= position || queue_[position].seq != candidate.seq ||
                queue_[position].cancel_requested || queue_[position].transfer_paused) continue;
            if (history_replay_ || recovery_cleanup_active_ || !recovery_cleanup_roots_.empty()) continue;
            auto it = queue_.begin() + static_cast<std::ptrdiff_t>(position);
            bool unchanged = true;
            for (size_t i = 0; i < predecessors.size(); ++i) if (queue_[i].seq != predecessors[i].seq) unchanged = false;
            // Everything running now must have been checked: a newly started
            // operation (the main worker took the next item) means checking again.
            const auto checked = [&](uint64_t seq) {
                return std::any_of(running.begin(), running.end(), [&](const QueueItem& item) { return item.seq == seq; });
            };
            if (active_item_ && !checked(active_item_->seq)) unchanged = false;
            if (active_item_ && (active_item_->controlled || active_item_->copy_remainder || active_item_->cancel_requested || active_item_->transfer_cancelled))
                unchanged = false;
            for (const auto& lane : lanes_) if (lane.item && !checked(lane.item->seq)) unchanged = false;
            if (!unchanged) continue;
            if (reject) {
                interactive_serial_only_.insert(candidate.seq);
                // A path shared with what runs or waits ahead; anything else
                // (links, network, an unreadable target) only waits its turn.
                it->wait_reason = (reject & (1u | 8u)) ? OpWaitReason::SamePlace
                    : (reject & 128u) ? OpWaitReason::NetworkTurn : OpWaitReason::None;
                BumpUiRevision();
                continue;
            }
            if (lanes_[free_lane].item) continue;
            candidate = *it;
            lanes_[free_lane].item = candidate;
            last_running.push_back(candidate.seq);
            BumpUiRevision();
            queue_.erase(it);
            auto& executor = *lanes_[free_lane].executor;
            executor.SetUiWindow(UiWindow());
            executor.SetVerifyCopies(VerifyCopies());
            {
                std::lock_guard child_lock(executor.mutex_);
                executor.next_seq_ = candidate.seq + 1;
                executor.queue_.push_back(candidate);
            }
            executor.cv_.notify_all();
        }
        PersistJournal();
        cv_.notify_all();
        NotifyStatusChanged();
    }
    // Shutting down: stop what still runs in lanes and keep its outcome.
    for (size_t i = 0; i < lanes_.size(); ++i) {
        bool busy = false;
        { std::lock_guard lock(mutex_); busy = lanes_[i].item.has_value(); }
        if (!busy) continue;
        lanes_[i].executor->Stop();
        merge_lane(i);
    }
}
