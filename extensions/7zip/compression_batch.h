#pragma once
#include "dialogs.h"
#include <windows.h>
#include <filesystem>
#include <map>
#include <set>

namespace pulse::seven_zip {

// Reserve input names too: a.zip selected alongside a.txt must never become
// the destination for a.txt. Other existing outputs go through host conflicts.
class BatchNames {
    struct Less {
        bool operator()(const std::wstring& a, const std::wstring& b) const {
            return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        }
    };
    std::set<std::wstring, Less> used_;
    std::map<std::wstring, unsigned, Less> counters_;
    std::wstring extension_;
    size_t limit_;
public:
    BatchNames(const std::vector<std::wstring>& paths, engine::Format format, bool split = false)
        : extension_(engine::FormatExtension(format)), limit_(split ? 244 : 255) {
        for (const auto& path : paths) {
            const auto leaf = std::filesystem::path(path).filename();
            used_.insert(leaf.wstring());
            const auto suffix = leaf.extension().wstring();
            if (suffix.size() >= 4 && suffix.find_first_not_of(L"0123456789", 1) == std::wstring::npos)
                used_.insert(leaf.stem().wstring());
        }
    }
    std::wstring Next(const std::wstring& path) {
        const std::filesystem::path source(path);
        std::error_code ec;
        auto base = (std::filesystem::is_directory(source, ec) ? source.filename() : source.stem()).wstring();
        while (!base.empty() && (base.back() == L'.' || base.back() == L' ')) base.pop_back();
        if (base.empty()) base = L"Archive";
        auto& number = counters_[base];
        for (;;) {
            const auto tail = (++number == 1 ? std::wstring{} : L" (" + std::to_wstring(number) + L")") + extension_;
            // Leave room for the numeric volume suffix and don't cut a UTF-16 pair.
            size_t length = (std::min)(base.size(), limit_ - tail.size());
            if (length && IS_HIGH_SURROGATE(base[length - 1])) --length;
            auto name = base.substr(0, length) + tail;
            if (used_.insert(name).second) return name;
        }
    }
};

// One exclusive host stage per batch. No publication until every requested
// archive (and optional read-back) succeeds. Never fan out N worker processes.
using BatchReport = std::function<void(size_t, size_t, bool, const std::wstring&, const engine::Progress&)>;
struct BatchResult {
    engine::CreateResult created;
    std::wstring current;
    bool checking = false;
};

inline BatchResult CreateBatch(const std::vector<std::wstring>& sources, const std::wstring& stage,
                               const CompressChoice& choice, const engine::Cancelled& cancelled, const BatchReport& report) {
    BatchResult batch;
    auto& result = batch.created;
    const size_t count = choice.separate ? sources.size() : 1;
    std::optional<BatchNames> names;
    if (choice.separate) names.emplace(sources, choice.options.format, choice.options.volume_size != 0);
    for (size_t index = 0; index < count; ++index) {
        if (cancelled && cancelled()) { result.status = engine::Status::Cancelled; return batch; }
        batch.current = names ? names->Next(sources[index]) : choice.name;
        batch.checking = false;
        const auto progress = [&](const engine::Progress& p) {
            if (report) report(index, count, batch.checking, batch.current, p);
        };
        progress({});
        const std::vector<std::wstring> item = names ? std::vector<std::wstring>{sources[index]} : std::vector<std::wstring>{};
        auto made = engine::Create(names ? item : sources, stage, batch.current, choice.options, cancelled, progress);
        if (made.status != engine::Status::Ok) {
            result = std::move(made);
            return batch;
        }
        if (choice.verify) {
            batch.checking = true;
            progress({});
            if (cancelled && cancelled()) { result.status = engine::Status::Cancelled; return batch; }
            engine::AskPassword password;
            if (!choice.options.password.empty()) password = [&](bool retry, std::wstring& value) {
                if (retry) return false;
                value = choice.options.password;
                return true;
            };
            const auto first = std::filesystem::path(stage) / (batch.current + (choice.options.volume_size ? L".001" : L""));
            const auto checked = engine::Extract(first.wstring(), {}, true, cancelled, progress, password);
            if (checked.status != engine::Status::Ok) {
                result.status = checked.status;
                result.error = checked.error;
                result.worker_pid = checked.worker_pid;
                result.worker_peak_bytes = checked.worker_peak_bytes;
                return batch;
            }
        }
        result.files += made.files;
        result.bytes += made.bytes;
        result.skipped += made.skipped;
        result.status = engine::Status::Ok;
    }
    return batch;
}
} // namespace pulse::seven_zip
