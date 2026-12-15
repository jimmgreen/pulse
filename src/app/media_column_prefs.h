#pragma once
#include "../ui/media_column_set.h"
#include <algorithm>
#include <array>
#include <map>
#include <string>
#include <vector>

namespace pulse::app {

// Keep the automatic/manual choice separate from a folder's column edits.
// Reclassifying a folder must not reinterpret a music mask as a video mask.
struct MediaViews {
    struct Less {
        bool operator()(const std::wstring& a, const std::wstring& b) const {
            return _wcsicmp(a.c_str(), b.c_str()) < 0;
        }
    };
    using Layout = ui::MediaLayout;
    using Layouts = std::map<std::wstring, Layout, Less>;
    struct Profile {
        Layout common;
        bool shared = false;
        Layouts local, saved;
        bool operator==(const Profile&) const = default;
    };
    std::array<Profile, ui::kMediaProfileCount> profiles;
    std::map<std::wstring, int, Less> manual;
    bool operator==(const MediaViews&) const = default;

    int Override(const std::wstring& key) const {
        const auto it = manual.find(key);
        return it == manual.end() ? 0 : it->second;
    }
    void Select(const std::wstring& key, int profile) {
        if (key.empty() || profile < -1 || profile > ui::kMediaProfileCount) return;
        if (!profile) manual.erase(key);
        else manual[key] = profile;
    }
    Layout Get(const std::wstring& key, int profile) const {
        if (profile < 1 || profile > ui::kMediaProfileCount) return {};
        const auto& group = profiles[profile - 1];
        const auto it = group.local.find(key);
        auto result = it == group.local.end() || group.shared ? group.common : it->second;
        if (result.fields == ui::kDefaultMediaSelection) result.fields = ui::kDefaultMediaMasks[profile - 1];
        return result;
    }
    void Set(const std::wstring& key, int profile, const Layout& value) {
        if (key.empty() || profile < 1 || profile > ui::kMediaProfileCount) return;
        auto& group = profiles[profile - 1];
        if (group.shared) group.common = value;
        else group.local[key] = value;
    }
    void ToggleScope(const std::wstring& key, int profile) {
        if (key.empty() || profile < 1 || profile > ui::kMediaProfileCount) return;
        const auto active = Get(key, profile);
        auto& group = profiles[profile - 1];
        // Preserve individual overrides while the shared view is in use.
        group.shared = !group.shared;
        Set(key, profile, active);
    }

    // Versioned numeric fields precede the free-form path or view name.
    // A name may itself contain delimiters, quotes or non-ASCII characters.
    std::vector<std::wstring> Records() const {
        std::vector<std::wstring> result;
        for (const auto& [key, p] : manual)
            result.push_back(L"1P" + std::to_wstring(p + 1) + key);
        for (size_t i = 0; i < profiles.size(); ++i) {
            const auto& group = profiles[i];
            auto emit = [&](wchar_t kind, const Layout& view, const std::wstring& name) {
                std::wstring line = L"1";
                line += kind;
                line += static_cast<wchar_t>(L'1' + i);
                line += L"|" + std::to_wstring(view.fields) + L"|" + std::to_wstring(view.standard) + L"|";
                for (uint8_t id : view.order) {
                    if (!id) break;
                    line += std::to_wstring(id) + L",";
                }
                result.push_back(line + L"|" + name);
            };
            if (group.shared || group.common != Layout{}) emit(group.shared ? L'S' : L'G', group.common, {});
            for (const auto& [key, view] : group.local) emit(L'F', view, key);
            for (const auto& [name, view] : group.saved) emit(L'N', view, name);
        }
        return result;
    }
    void LoadRecord(const std::wstring& line) {
        if (line.size() < 4 || line[0] != L'1') return;
        if (line[1] == L'P') {
            if (line[2] >= L'0' && line[2] <= L'5') Select(line.substr(3), line[2] - L'1');
            return;
        }
        const int index = line[2] - L'1';
        Layout view;
        if (index < 0 || index >= ui::kMediaProfileCount || line[3] != L'|') return;
        size_t pos = 4;
        auto number = [&](wchar_t delimiter, uint32_t& out) {
            const size_t start = pos;
            uint64_t n = 0;
            while (pos < line.size() && line[pos] >= L'0' && line[pos] <= L'9') {
                n = n * 10 + (line[pos++] - L'0');
                if (n > UINT32_MAX) return false;
            }
            if (pos == start || pos >= line.size() || line[pos++] != delimiter) return false;
            out = static_cast<uint32_t>(n);
            return true;
        };
        if (!number(L'|', view.fields) || !number(L'|', view.standard)) return;
        if (view.fields != ui::kDefaultMediaSelection) view.fields &= ui::kAllowedMediaMasks[index];
        if (view.standard != ui::kDefaultMediaSelection) view.standard = ui::NormalizeDetailsColumns(view.standard);
        size_t n = 0;
        while (pos < line.size() && line[pos] != L'|') {
            uint32_t id = 0;
            if (!number(L',', id) || id < 2 || id >= ui::kMediaSlotBase + ui::kMediaSlots) return;
            if (n < view.order.size()) view.order[n++] = static_cast<uint8_t>(id);
        }
        if (pos == line.size()) return;
        const auto key = line.substr(pos + 1);
        auto& group = profiles[index];
        if (line[1] == L'F' && !key.empty()) group.local[key] = view;
        if (line[1] == L'N' && !key.empty() && key.size() <= 64) group.saved[key] = view;
        if ((line[1] == L'G' || line[1] == L'S') && key.empty()) {
            group.common = view;
            group.shared = line[1] == L'S';
        }
    }
};

} // namespace pulse::app
