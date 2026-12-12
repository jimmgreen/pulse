#pragma once
#include "media_props.h"
#include <algorithm>
#include <charconv>
#include <cstring>
#include <fstream>
#include <filesystem>

namespace pulse::app::media::model {

inline std::string_view Word(std::string_view& line) {
    const auto start = line.find_first_not_of(" \t\r");
    if (start == line.npos || line[start] == '#') { line = {}; return {}; }
    line.remove_prefix(start);
    const auto end = line.find_first_of(" \t\r#");
    const auto word = line.substr(0, end);
    line.remove_prefix(word.size());
    return word;
}

inline uint32_t Count(std::string_view& line) {
    const auto word = Word(line);
    if (word.empty()) return 0;
    uint32_t n = 0;
    const auto r = std::from_chars(word.data(), word.data() + word.size(), n);
    return r.ec == std::errc{} && r.ptr == word.data() + word.size() ? n : 0;
}

// Only mesh metadata. Never follow material or texture references. PLY/OFF
// need only their header, binary STL only its facet count and actual size.
// Text meshes above the budget stay unknown rather than showing partial counts.
inline Props Read(const Job& job) {
    const auto dot = job.path.find_last_of(L'.');
    if (dot == std::wstring::npos) return {};
    const auto ext = job.path.c_str() + dot;
    const bool obj = !_wcsicmp(ext, L".obj"), stl = !_wcsicmp(ext, L".stl");
    const bool ply = !_wcsicmp(ext, L".ply"), off = !_wcsicmp(ext, L".off");
    if (!obj && !stl && !ply && !off) return {};
    std::ifstream file(std::filesystem::path(job.path), std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length <= 0) return {};
    file.seekg(0);
    Props out;
    if (stl && length >= 84) {
        char header[84];
        if (!file.read(header, sizeof(header))) return {};
        uint32_t triangles = 0;
        std::memcpy(&triangles, header + 80, sizeof(triangles));
        if (84 + 50LL * triangles == length) {
            out.faces = triangles; // STL has no indexed vertex table
            return out;
        }
        file.seekg(0);
    }
    constexpr std::streamoff budget = 16 * 1024 * 1024;
    if ((obj || stl) && length > budget) return {};
    const auto limit = obj || stl ? length : std::min<std::streamoff>(length, 65536);
    std::string bytes(static_cast<size_t>(limit), '\0');
    for (std::streamoff pos = 0; pos < limit;) {
        if (job.cancelled && job.cancelled->load(std::memory_order_relaxed)) return {};
        const auto chunk = std::min<std::streamoff>(65536, limit - pos);
        if (!file.read(bytes.data() + pos, chunk)) return {};
        pos += chunk;
    }
    std::string_view input(bytes);
    if (input.starts_with("\xEF\xBB\xBF")) input.remove_prefix(3);
    bool signature = false, in_facet = false;
    unsigned lines = 0, corners = 0;
    while (!input.empty()) {
        if (!(++lines % 1024) && job.cancelled && job.cancelled->load(std::memory_order_relaxed)) return {};
        const auto end = input.find('\n');
        auto line = input.substr(0, end);
        input.remove_prefix(line.size() + (end != input.npos));
        if (line.find('\0') != line.npos) return {};
        const auto key = Word(line);
        if (key.empty()) continue;
        if (obj) {
            if (key == "v" || key == "f") {
                if (Word(line).empty() || Word(line).empty() || Word(line).empty()) return {};
                if (key == "v") ++out.vertices;
                else ++out.faces; // count polygons, not triangles after tessellation
            }
        } else if (!signature) {
            if (key != (ply ? "ply" : off ? "OFF" : "solid")) return {};
            signature = true;
        } else if (ply) {
            if (key == "end_header") return out;
            if (key == "element") {
                const auto type = Word(line);
                if (type == "vertex") out.vertices = Count(line);
                if (type == "face") out.faces = Count(line);
            }
        } else if (off) {
            auto first = key;
            out.vertices = Count(first);
            out.faces = Count(line);
            return out;
        } else if (key == "facet") {
            if (in_facet) return {};
            in_facet = true;
            corners = 0;
        } else if (key == "vertex") {
            if (!in_facet) return {};
            ++corners;
        } else if (key == "endfacet") {
            if (!in_facet || corners != 3) return {};
            ++out.faces;
            in_facet = false;
        } else if (key == "endsolid") {
            if (in_facet) return {};
            signature = false;
        }
    }
    if ((obj && out.vertices) || (stl && !signature && !in_facet)) return out;
    return {};
}

} // namespace pulse::app::media::model
