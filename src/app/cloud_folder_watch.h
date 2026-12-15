#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace pulse::app {

// Shell notifications complement the filesystem watcher for visible sync folders.
class CloudFolderWatchSet {
public:
    using Enqueue = std::function<bool(std::function<void()>)>;
    using Changed = std::function<void(const std::wstring&)>;

    CloudFolderWatchSet();
    ~CloudFolderWatchSet();
    void Sync(const std::vector<std::wstring>& folders, const Enqueue& enqueue, const Changed& changed);

private:
    class Folder;
    std::map<std::wstring, std::unique_ptr<Folder>> folders_;
};

} // namespace pulse::app
