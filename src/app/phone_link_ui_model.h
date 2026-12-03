#pragma once

#include "../common/json_value.h"
#include "../common/path_utils.h"

#include <algorithm>
#include <utility>

namespace pulse::phone_link::ui_model {

using json::Value;

inline const Value& Field(const Value& value, std::string_view key) {
    static const Value empty;
    const auto* field = value.find(key);
    return field ? *field : empty;
}
inline std::wstring Text(const Value& value, std::string_view key) {
    return json::Wide(Field(value, key).as_string());
}
inline Value Command(const char* action) {
    Value value = Value::Object();
    value.set("action", action);
    return value;
}

inline bool Terminal(std::string_view state) {
    return state == "completed" || state == "failed" || state == "cancelled" ||
           state == "rejected" || state == "unconfirmed";
}

struct TaskKey {
    std::string session, id;
    bool operator==(const TaskKey&) const = default;
    explicit operator bool() const { return !session.empty() && !id.empty(); }
};

struct Task {
    TaskKey key;
    std::wstring name, detail, path;
    std::string state;
    bool receive = false;
    double bytes = 0.0, size = 0.0;
    bool operator==(const Task&) const = default;
};

struct Snapshot {
    Value value;
    std::vector<Task> tasks;
    std::string file_session;

    void Set(Value next) {
        value = std::move(next);
        tasks.clear();
        const Value& files = Field(value, "files");
        file_session = value.get_bool("connected") && files.get_bool("supported")
            ? files.get_string("session") : std::string{};
        if (file_session.empty()) return;
        for (const auto& row : Field(files, "tasks").items()) {
            const auto id = row.get_string("id");
            if (id.empty()) continue;
            tasks.push_back({{file_session, id}, Text(row, "name"), Text(row, "detail"), Text(row, "path"),
                row.get_string("state"), row.get_string("direction") == "receive",
                Field(row, "bytes").as_number(), Field(row, "size").as_number()});
        }
    }

    const Task* Find(const TaskKey& key) const {
        const auto it = std::find_if(tasks.begin(), tasks.end(), [&](const Task& item) { return item.key == key; });
        return it == tasks.end() ? nullptr : &*it;
    }
};

inline Value TaskCommand(const char* action, const TaskKey& key) {
    Value cmd = Command(action);
    cmd.set("session", key.session);
    cmd.set("id", key.id);
    return cmd;
}

inline Value PairingCommand(std::string_view request, bool accept) {
    Value cmd = Command("confirm_pairing");
    cmd.set("request_id", request);
    cmd.set("accept", accept);
    return cmd;
}

inline std::vector<std::string> QrRows(const Value& pair) {
    const auto* matrix = pair.find("matrix");
    if (!matrix || !matrix->is_array() || matrix->size() < 21 || matrix->size() > 177 || matrix->size() % 4 != 1)
        return {};
    std::vector<std::string> rows;
    for (const auto& row : matrix->items()) {
        const auto& bits = row.as_string();
        if (bits.size() != matrix->size() || bits.find_first_not_of("01") != std::string::npos) return {};
        rows.push_back(bits);
    }
    return rows;
}

inline bool IsLocalFilePath(std::wstring_view path) {
    const auto plain = pulse::path::StripExtendedPathPrefix(path);
    return plain.size() >= 4 && plain[1] == L':' && plain[2] == L'\\' &&
        ((plain[0] >= L'A' && plain[0] <= L'Z') || (plain[0] >= L'a' && plain[0] <= L'z'));
}

inline Value QueueCommand(std::string_view session, const std::vector<std::wstring>& paths) {
    Value list = Value::Array();
    for (const auto& path : paths) list.push(json::Utf8(path));
    Value cmd = Command("queue_files");
    cmd.set("session", session);
    cmd.set("paths", std::move(list));
    return cmd;
}

} // namespace pulse::phone_link::ui_model
