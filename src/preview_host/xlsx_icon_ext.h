// Standard SpreadsheetML and Office 2010 (x14) icon rules share the same
// thresholds. x14 writes their values in child xm:f elements, and its target
// range in an xm:sqref sibling after the rules.
#pragma once

#include "../common/worksheet_icons.h"
#include "request_cancel.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::preview::xlsx {

inline bool ReadIconFlag(std::string_view value, bool& flag) {
    if (value.empty()) return true;
    if (value == "1" || value == "true") flag = true;
    else if (value == "0" || value == "false") flag = false;
    else return false;
    return true;
}

template<class Reader>
bool ReadSimpleText(Reader& x, std::wstring& out, size_t limit) {
    using K = typename Reader::Kind;
    if (x.self_closing()) return false;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        if (k == K::Close) return !out.empty();
        if (k != K::Text) return false;
        out += x.Text();
        if (out.size() > limit) return false;
    }
    return false;
}

template<class Reader, class Rule>
bool ReadIconPoint(Reader& x, Rule& rule) {
    using K = typename Reader::Kind;
    bool inclusive = true;
    const auto raw = x.Attr("val");
    if (raw.size() > 4096 || x.Attr("type").size() > 16 || !ReadIconFlag(x.Attr("gte"), inclusive)) return false;
    const std::string type(x.Attr("type"));
    std::wstring value = Reader::Unescape(Reader::Utf8(raw));
    if (!x.self_closing()) {
        for (;;) {
            const auto k = x.Next();
            if (k == K::End || IsCurrentRequestCancelled()) return false;
            if (k == K::Close && x.name() == "cfvo") break;
            if (k == K::Text && x.Text().find_first_not_of(L" \t\r\n") == std::wstring::npos) continue;
            if (k != K::Open || x.name() != "f" || !value.empty() || !ReadSimpleText(x, value, 1024)) return false;
        }
    }
    return value.size() <= 1024 && rule.AddIconPoint(type, value, inclusive);
}

template<class Reader, class Rule>
bool ReadIconRule(Reader& x, Rule& rule) {
    using K = typename Reader::Kind;
    const auto id = x.Attr("id");
    if (id.size() <= 128) rule.link = Reader::Utf8(id);
    if (x.self_closing() || id.size() > 128) return false;
    bool valid = true, inside = false, custom = false;
    for (auto k = x.Next(); k != K::End && !IsCurrentRequestCancelled(); k = x.Next()) {
        const auto n = x.name();
        if (k == K::Close) {
            if (n == "cfRule") {
                return valid && !inside && rule.icon_count && rule.points.size() == rule.icon_count &&
                       (custom ? rule.icons.size() == rule.icon_count : rule.icons.empty());
            }
            if (n == "iconSet") inside = false;
        } else if (k == K::Open && n == "id" && !inside) {
            if (!rule.link.empty() || !ReadSimpleText(x, rule.link, 128)) valid = false;
        } else if (valid && k == K::Open) {
            if (n == "iconSet") {
                auto name = x.Attr("iconSet");
                if (name.empty()) name = "3TrafficLights1";
                const auto count = WorksheetIconCount(ParseWorksheetIcon(name));
                if (count < 3 || count > 5 || rule.icon_count || x.self_closing() ||
                    !ReadIconFlag(x.Attr("custom"), custom) || !ReadIconFlag(x.Attr("showValue"), rule.show_value) ||
                    !ReadIconFlag(x.Attr("reverse"), rule.reverse)) {
                    valid = false;
                    continue;
                }
                rule.icon_name = Reader::Utf8(name);
                rule.icon_count = count;
                inside = true;
            } else if (n == "cfvo") {
                valid = inside && rule.icons.empty() && ReadIconPoint(x, rule);
            } else if (n == "cfIcon") {
                const auto name = x.Attr("iconSet"), raw = x.Attr("iconId");
                const auto icon = ParseWorksheetIcon(name);
                if (!inside || !custom || icon == WorksheetIcon::None || rule.icons.size() >= rule.icon_count ||
                    (raw.empty() && icon != WorksheetIcon::NoIcons)) {
                    valid = false;
                    continue;
                }
                unsigned level = 0;
                if (!raw.empty()) {
                    const auto end = raw.data() + raw.size();
                    const auto result = std::from_chars(raw.data(), end, level);
                    if (result.ec != std::errc{} || result.ptr != end || level >= WorksheetIconCount(icon)) {
                        valid = false;
                        continue;
                    }
                }
                rule.icons.push_back({Reader::Utf8(name), level});
            } else if (n != "ext" && n != "extLst") valid = false;
        }
    }
    return false;
}

// Excel may encode a compatibility rule and a richer x14 rule with the
// same identifier. Never let the fallback win over a custom NoIcons slot
// or an unsupported extension that we cannot render faithfully.
template<class Rule>
void MergeIconRules(std::vector<Rule>& rules) {
    for (auto& ext : rules) {
        if (!ext.extended) continue;
        for (auto& base : rules) {
            if (base.extended || base.type != "iconSet") continue;
            if (!ext.link.empty() && !base.link.empty()) {
                if (base.link != ext.link) continue;
            } else if (!ext.priority || ext.priority != base.priority ||
                       ext.regions != base.regions) continue;
            if (!ext.priority) ext.priority = base.priority;
            if (!ext.has_stop) ext.stop = base.stop;
            base.type.clear();
        }
    }
    std::erase_if(rules, [](const Rule& rule) { return rule.type.empty() || rule.regions.empty(); });
}

} // namespace pulse::preview::xlsx
