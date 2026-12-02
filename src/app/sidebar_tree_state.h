// sidebar_tree_state.h — What the sidebar folder tree remembers per window:
// the folders it has read and, for each, the sections whose row of it is open
// (a folder pinned in two places opens independently). Only folders that are
// open, or were read while an ancestor is open, keep an entry; collapsing a
// row drops the entries below it.
#pragma once
#include "../fs/fs_snapshot.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pulse::app {

struct SidebarTreeFolder {
    enum class State : uint8_t { Idle, Loading, Ready, Failed };
    struct Child {
        std::wstring name;
        DWORD attrs = 0;
        // This subfolder's own entry in SidebarTree::folders, when it has one
        // (it was opened); cleared when that entry is dropped.
        SidebarTreeFolder* node = nullptr;
    };
    std::wstring path;        // normalized
    std::wstring parent_key;  // key of the folder that lists this one
    std::vector<Child> children;  // subfolders, in the worker's name order
    // Subfolder counts by attribute class: the leaf test and "show more" need
    // the visible count every frame without scanning the children.
    uint32_t plain = 0, hidden = 0, hidden_system = 0;
    // Sections whose row of this folder is open -> subfolders that row shows.
    std::vector<std::pair<int, size_t>> open;
    // The listing the children came from; a newer one replaces them.
    std::weak_ptr<const std::vector<fs::DirEntry>> source;
    uint64_t generation = 0;  // the read this folder waits for (0: none)
    uint64_t read_at = 0;     // GetTickCount64 when the children were taken
    State state = State::Idle;
    bool listed = false;      // children hold a real listing
};

struct SidebarTree {
    // Folder key (normalized, lowercase path) -> its entry. Node-based: the
    // Child::node pointers into it stay valid until that entry is erased.
    std::unordered_map<std::wstring, SidebarTreeFolder> folders;
    // Sidebar row path -> folder key, so a frame does not normalize them again.
    std::unordered_map<std::wstring, std::wstring> row_keys;
    uint64_t revalidated_at = 0;  // GetTickCount64 of the last activation re-check
};

} // namespace pulse::app
