// sidebar_tree_state.h — What the sidebar folder tree remembers per window:
// which rows are open (by section, so a folder pinned in two places opens
// independently) and the subfolders read for each folder.
#pragma once
#include "../fs/fs_snapshot.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulse::app {

struct SidebarTreeFolder {
    enum class State : uint8_t { Idle, Loading, Ready, Failed };
    struct Child {
        std::wstring path;  // normalized full path
        std::wstring name;
        DWORD attrs = 0;
    };
    std::wstring path;      // normalized
    std::vector<Child> children;  // subfolders, in the worker's name order
    // The listing the children came from; a newer one in the store replaces them.
    std::weak_ptr<const std::vector<fs::DirEntry>> source;
    uint64_t generation = 0;  // the read this folder waits for (0: none)
    State state = State::Idle;
    bool listed = false;      // children hold a real listing
};

struct SidebarTree {
    // "section|folder key" -> how many subfolders the open row shows.
    std::unordered_map<std::wstring, size_t> open;
    // Folder key (lowercase path) -> its subfolders.
    std::unordered_map<std::wstring, SidebarTreeFolder> folders;
};

} // namespace pulse::app
