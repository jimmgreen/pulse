#include "ui_model.h"
#include "../../../common/json_value.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <windows.h>

namespace pulse::extensions::native {
namespace {
// Public ABI identities map to semantic names independently of the private enum order.
constexpr std::pair<uint32_t, std::string_view> kModelTypeNames[] = {
    {PULSE_UI_MODEL_STACK, "stack"},
    {PULSE_UI_MODEL_GRID, "grid"},
    {PULSE_UI_MODEL_GROUP, "group"},
    {PULSE_UI_MODEL_SCROLL_VIEW, "scrollView"},
    {PULSE_UI_MODEL_TEXT, "text"},
    {PULSE_UI_MODEL_BUTTON, "button"},
    {PULSE_UI_MODEL_TEXT_INPUT, "textInput"},
    {PULSE_UI_MODEL_CHECKBOX, "checkbox"},
    {PULSE_UI_MODEL_SELECT, "select"},
    {PULSE_UI_MODEL_PROGRESS, "progress"},
    {PULSE_UI_MODEL_DIVIDER, "divider"},
    {PULSE_UI_MODEL_TABS, "tabs"},
    {PULSE_UI_MODEL_TAB, "tab"},
    {PULSE_UI_MODEL_LIST, "list"},
    {PULSE_UI_MODEL_SWITCH, "switch"},
    {PULSE_UI_MODEL_RADIO, "radio"},
    {PULSE_UI_MODEL_SLIDER, "slider"},
    {PULSE_UI_MODEL_SEGMENTED, "segmented"},
    {PULSE_UI_MODEL_BADGE, "badge"},
    {PULSE_UI_MODEL_TAG, "tag"},
    {PULSE_UI_MODEL_INFO_BAR, "infoBar"},
    {PULSE_UI_MODEL_SPLIT_BUTTON, "splitButton"},
    {PULSE_UI_MODEL_MENU_BUTTON, "menuButton"},
    {PULSE_UI_MODEL_SIDEBAR_ITEM, "sidebarItem"},
    {PULSE_UI_MODEL_BREADCRUMB, "breadcrumb"},
    {PULSE_UI_MODEL_EMPTY_STATE, "emptyState"},
    {PULSE_UI_MODEL_VIRTUAL_LIST, "virtualList"},
    {PULSE_UI_MODEL_TREE, "tree"},
    {PULSE_UI_MODEL_DATA_TABLE, "dataTable"},
    {PULSE_UI_MODEL_COMMAND_SEARCH, "commandSearch"},
    {PULSE_UI_MODEL_SPLIT_PANE, "splitPane"},
    {PULSE_UI_MODEL_SIDEBAR_SECTION, "sidebarSection"},
    {PULSE_UI_MODEL_FILE_ROW, "fileRow"},
    {PULSE_UI_MODEL_STATUS_BAR, "statusBar"},
    {PULSE_UI_MODEL_CANVAS, "canvas"},
    {PULSE_UI_MODEL_OPTION_CARD, "optionCard"},
    {PULSE_UI_MODEL_SETTINGS_ROW, "settingsRow"},
    {PULSE_UI_MODEL_IMAGE, "image"},
    {PULSE_UI_MODEL_MENU_PREVIEW, "menuPreview"},
};
static_assert(std::size(kModelTypeNames) == 39);
constexpr std::string_view ModelTypeName(uint32_t type) {
    for (const auto &entry : kModelTypeNames)
        if (entry.first == type)
            return entry.second;
    return {};
}
std::string SafeIdPreview(PulseStringView view) {
    if (!view.data || view.length == 0 || view.length > 64) return {};
    std::string out;
    out.reserve(view.length);
    for (uint32_t i = 0; i < view.length; ++i) {
        const char c = view.data[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-')
            out.push_back(c);
        else
            return {};
    }
    return out;
}
struct Rejected {
    PulseStatus status;
    std::string message;
};
struct Builder {
    UiModelCapabilities capabilities;
    size_t bytes = 0, nodes = 0, menus = 0, rows = 0;
    std::set<const void *> seen_nodes, seen_menus, seen_rows;
    // Optional presentation keyed by node ID; merged into the matching node's DOM entry.
    std::map<std::string, std::vector<std::pair<std::string, json::Value>>> extras;
    std::set<std::string> merged_extras;
    std::vector<std::string> scopes;

    struct Scope {
        Builder &builder;
        Scope(Builder &b, std::string segment) : builder(b) { builder.scopes.push_back(std::move(segment)); }
        ~Scope() { builder.scopes.pop_back(); }
    };

    std::string CurrentSubject() const {
        std::string path;
        for (const auto &seg : scopes) {
            if (!path.empty() && !seg.empty() && seg.front() != '[')
                path.push_back('.');
            path += seg;
        }
        return path;
    }

    [[noreturn]] void Fail(const std::string &message, PulseStatus status = PULSE_ERROR_ARGUMENT) {
        const auto subject = CurrentSubject();
        throw Rejected{status, subject.empty() ? message : (subject + ": " + message)};
    }
    [[noreturn]] void FailField(const char *field, const std::string &message,
                                PulseStatus status = PULSE_ERROR_ARGUMENT) {
        const auto subject = CurrentSubject();
        const std::string prefix = subject.empty() ? std::string(field) : (subject + "." + field);
        throw Rejected{status, prefix + ": " + message};
    }

    std::string Text(PulseStringView view, const char *field = nullptr) {
        if (view.length > 4096 || (view.length && !view.data) || view.length > 262144 - bytes) {
            if (field) FailField(field, "invalid string or total UTF-8 budget exceeded");
            Fail("invalid string or total UTF-8 budget exceeded");
        }
        std::string text(view.data ? view.data : "", view.length);
        if (text.find('\0') != std::string::npos ||
            (!text.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                                   static_cast<int>(text.size()), nullptr, 0))) {
            if (field) FailField(field, "invalid UTF-8 or embedded NUL");
            Fail("invalid UTF-8 or embedded NUL");
        }
        bytes += view.length;
        return text;
    }
    void Present(uint32_t present, const char *field = nullptr) {
        if (present > 1) {
            if (field) FailField(field, "presence must be zero or one");
            Fail("presence must be zero or one");
        }
    }
    void Field(json::Value &object, const char *name, PulseUiModelString value) {
        Present(value.present, name);
        if (value.present)
            object.set(name, Text(value.value, name));
        else if (value.value.data || value.value.length)
            FailField(name, "data on absent field");
    }
    void Field(json::Value &object, const char *name, PulseUiModelBool value) {
        Present(value.present, name);
        if (value.value > 1 || (!value.present && value.value))
            FailField(name, "invalid boolean");
        if (value.present)
            object.set(name, value.value != 0);
    }
    void Field(json::Value &object, const char *name, PulseUiModelInt value) {
        Present(value.present, name);
        if ((!value.present && value.value) || value.value < -(int64_t{1} << 53) || value.value > (int64_t{1} << 53))
            FailField(name, "invalid integer");
        if (value.present)
            object.set(name, value.value);
    }
    template <class T> bool Array(const char *field, uint32_t present, const T *data, uint32_t count, uint32_t limit) {
        Present(present, field);
        if (count > limit || (count && !data) || (!present && (data || count)))
            FailField(field, "invalid bounded array");
        return present != 0;
    }
    void Strings(json::Value &object, const char *name, PulseUiModelStrings input, uint32_t limit = 128) {
        if (!Array(name, input.present, input.data, input.count, limit))
            return;
        auto values = json::Value::Array();
        for (uint32_t i = 0; i < input.count; ++i)
            values.push(Text(input.data[i], name));
        object.set(name, std::move(values));
    }
    json::Value States(const char *collection_name, const PulseUiState *entries, uint32_t count) {
        if (count > (std::string_view(collection_name) == "states" ? 128u : 64u) || (count && !entries))
            FailField(collection_name, "state/update count exceeds collection limit");
        auto array = json::Value::Array();
        for (uint32_t i = 0; i < count; ++i) {
            Scope scope(*this, std::string(collection_name) + "[" + std::to_string(i) + "]");
            auto value = json::Value::Object();
            value.set("key", Text(entries[i].key, "key"));
            value.set("value", Text(entries[i].value, "value"));
            array.push(std::move(value));
        }
        return array;
    }
    void Menu(json::Value &object, const char *name, PulseUiModelMenus input, size_t depth) {
        if (!Array(name, input.present, input.data, input.count, 128))
            return;
        auto array = json::Value::Array();
        // Arrays written before detail/group/primary were appended hold PULSE_UI_MODEL_MENU_ITEM_SIZE_V1
        // records: step by the first record's size, every record must share it, and fields past it stay absent.
        const auto *base = reinterpret_cast<const unsigned char *>(input.data);
        uint32_t stride = 0;
        if (input.count) {
            std::memcpy(&stride, base, sizeof(stride));
            if (stride != sizeof(PulseUiModelMenuItem) && stride != PULSE_UI_MODEL_MENU_ITEM_SIZE_V1) {
                Scope scope(*this, std::string(name) + "[0]");
                Fail("menu depth/budget/cycle or invalid record size");
            }
        }
        const bool extended = stride == sizeof(PulseUiModelMenuItem);
        for (uint32_t i = 0; i < input.count; ++i) {
            const unsigned char *record = base + static_cast<size_t>(i) * stride;
            PulseUiModelMenuItem source{};
            std::memcpy(&source, record, stride);
            Scope scope(*this, std::string(name) + "[" + std::to_string(i) + "]");
            if (depth > 4 || ++menus > 128 || source.size != stride || !seen_menus.insert(record).second)
                Fail("menu depth/budget/cycle or invalid record size");
            auto value = json::Value::Object();
            Field(value, "id", source.id);
            Field(value, "text", source.text);
            Field(value, "command", source.command);
            Field(value, "glyph", source.glyph);
            Field(value, "shortcut", source.shortcut);
            Field(value, "enabled", source.enabled);
            Field(value, "checked", source.checked);
            Field(value, "separator", source.separator);
            if (extended) {
                Field(value, "detail", source.detail);
                Field(value, "group", source.group);
                Field(value, "primary", source.primary);
            }
            Menu(value, "children", source.children, depth + 1);
            array.push(std::move(value));
        }
        object.set(name, std::move(array));
    }
    void Rows(json::Value &object, PulseUiModelRows input, size_t depth) {
        if (!Array("rows", input.present, input.data, input.count, 4096))
            return;
        auto array = json::Value::Array();
        for (uint32_t i = 0; i < input.count; ++i) {
            const auto &source = input.data[i];
            Scope scope(*this, "rows[" + std::to_string(i) + "]");
            if (depth > 8 || ++rows > 4096 || source.size != sizeof(source) || !seen_rows.insert(&source).second)
                Fail("row depth/budget/cycle or invalid record size");
            auto value = json::Value::Object();
            value.set("id", Text(source.id, "id"));
            Field(value, "text", source.text);
            Field(value, "glyph", source.glyph);
            Field(value, "command", source.command);
            Field(value, "enabled", source.enabled);
            Field(value, "expanded", source.expanded);
            Strings(value, "cells", source.cells, 16);
            if (source.children.present) {
                auto nested = json::Value::Object();
                Rows(nested, source.children, depth + 1);
                value.set("children", *nested.find("rows"));
            } else if (source.children.count || source.children.data)
                FailField("children", "data on absent row children");
            array.push(std::move(value));
        }
        object.set("rows", std::move(array));
    }
    json::Value Node(const PulseUiModelNode &source, size_t depth, std::string segment) {
        const auto id_hint = SafeIdPreview(source.id);
        if (!id_hint.empty()) segment += "(" + id_hint + ")";
        Scope scope(*this, std::move(segment));
        if (source.size != sizeof(source))
            FailField("size", "invalid node record size");
        if (ModelTypeName(source.type).empty())
            FailField("type", "unsupported node type");
        if (depth > 12 || ++nodes > 384 || !seen_nodes.insert(&source).second)
            Fail("node depth/budget/cycle exceeded");
        auto value = json::Value::Object();
        if (source.data_source) {
            if (!capabilities.connected)
                FailField("data_source", "native UI data provider is not connected", PULSE_ERROR_UNAVAILABLE);
            const auto& spec = *source.data_source;
            if (spec.size != sizeof(spec)) FailField("data_source", "invalid data source size");
            const auto name = Text(spec.source, "data_source.source");
            if (name == "context.directoryEntries") {
                if (!capabilities.context || !capabilities.directory)
                    FailField("data_source", "requires context.read and files.readCurrentDirectory", PULSE_ERROR_PERMISSION);
            } else if (name == "context.transferTask") {
                if (!capabilities.operations)
                    FailField("data_source", "requires operations.own", PULSE_ERROR_PERMISSION);
            } else {
                FailField("data_source", "source is not available for native panels", PULSE_ERROR_UNAVAILABLE);
            }
            auto provider = json::Value::Object();
            provider.set("source", name);
            Field(provider, "pageSize", spec.page_size);
            Field(provider, "filterState", spec.filter_state);
            Field(provider, "sortState", spec.sort_state);
            Field(provider, "statusState", spec.status_state);
            Field(provider, "errorState", spec.error_state);
            Field(provider, "progressState", spec.progress_state);
            value.set("dataSource", std::move(provider));
        }
        const auto node_id = Text(source.id, "id");
        value.set("id", node_id);
        value.set("type", ModelTypeName(source.type));
        if (const auto extra = extras.find(node_id); extra != extras.end() && merged_extras.insert(node_id).second)
            for (const auto &[name, field] : extra->second)
                value.set(name, field);
        // Named scalar mappings follow the existing model/schema property names exactly.
        Field(value, "text", source.text);
        Field(value, "command", source.command);
        Field(value, "binding", source.binding);
        Field(value, "state", source.state);
        Field(value, "orientation", source.orientation);
        Field(value, "placeholder", source.placeholder);
        Field(value, "glyph", source.glyph);
        Field(value, "keycap", source.keycap);
        Field(value, "detail", source.detail);
        Field(value, "message", source.message);
        Field(value, "color", source.color);
        Field(value, "closeCommand", source.close_command);
        Field(value, "enabledBinding", source.enabled_binding);
        Field(value, "visibleBinding", source.visible_binding);
        Field(value, "role", source.role);
        Field(value, "alignment", source.alignment);
        Field(value, "badgeText", source.badge_text);
        Field(value, "status", source.status);
        Field(value, "trailingGlyph", source.trailing_glyph);
        Field(value, "summary", source.summary);
        Field(value, "filterText", source.filter_text);
        Field(value, "filterCommand", source.filter_command);
        Field(value, "sortCommand", source.sort_command);
        Field(value, "modified", source.modified);
        Field(value, "fileType", source.file_type);
        Field(value, "fileSize", source.file_size);
        Field(value, "helper", source.helper);
        Field(value, "countLabel", source.count_label);
        Field(value, "actionText", source.action_text);
        Field(value, "centerText", source.center_text);
        Field(value, "rightText", source.right_text);
        Field(value, "kind", source.kind);
        Field(value, "checked", source.checked);
        Field(value, "enabled", source.enabled);
        Field(value, "visible", source.visible);
        Field(value, "iconOnly", source.icon_only);
        Field(value, "bordered", source.bordered);
        Field(value, "selected", source.selected);
        Field(value, "current", source.current);
        Field(value, "separator", source.separator);
        Field(value, "dot", source.dot);
        Field(value, "moveIntent", source.move_intent);
        Field(value, "expanded", source.expanded);
        Field(value, "cut", source.cut);
        Field(value, "missing", source.missing);
        Field(value, "ready", source.ready);
        Field(value, "value", source.value);
        Field(value, "columns", source.columns);
        Field(value, "gap", source.gap);
        Field(value, "minHeight", source.min_height);
        Field(value, "minWidth", source.min_width);
        Field(value, "maxWidth", source.max_width);
        Field(value, "maxHeight", source.max_height);
        Field(value, "flex", source.flex);
        Field(value, "stops", source.stops);
        Field(value, "itemCount", source.item_count);
        Field(value, "capacity", source.capacity);
        Field(value, "freeBytes", source.free_bytes);
        Field(value, "totalBytes", source.total_bytes);
        if (const auto *binding = value.find("binding"); binding && binding->as_string().starts_with("context.")) {
            if (!capabilities.connected)
                FailField("binding", "native UI context resolver is not connected", PULSE_ERROR_UNAVAILABLE);
            if (binding->as_string() == "context.transferStatus") {
                if (!capabilities.operations) FailField("binding", "requires operations.own", PULSE_ERROR_PERMISSION);
            } else if (!capabilities.context) {
                FailField("binding", "requires context.read", PULSE_ERROR_PERMISSION);
            }
        }
        Strings(value, "options", source.options);
        Strings(value, "tagColors", source.tag_colors);
        Menu(value, "menu", source.menu, 1);
        Menu(value, "actions", source.actions, 1);
        Rows(value, source.rows, 1);
        if (Array("data_columns", source.data_columns.present, source.data_columns.data, source.data_columns.count, 16)) {
            if (source.columns.present)
                FailField("data_columns", "integer and data columns are mutually exclusive");
            auto columns = json::Value::Array();
            for (uint32_t i = 0; i < source.data_columns.count; ++i) {
                const auto &column = source.data_columns.data[i];
                Scope col_scope(*this, "data_columns[" + std::to_string(i) + "]");
                if (column.size != sizeof(column))
                    FailField("size", "invalid column size");
                auto entry = json::Value::Object();
                entry.set("id", Text(column.id, "id"));
                entry.set("text", Text(column.text, "text"));
                Field(entry, "width", column.width);
                columns.push(std::move(entry));
            }
            value.set("columns", std::move(columns));
        }
        if (source.validation) {
            const auto &validation = *source.validation;
            Scope val_scope(*this, "validation");
            if (validation.size != sizeof(validation))
                FailField("size", "invalid validation size");
            auto entry = json::Value::Object();
            Field(entry, "required", validation.required);
            Field(entry, "minLength", validation.min_length);
            Field(entry, "maxLength", validation.max_length);
            entry.set("message", Text(validation.message, "message"));
            value.set("validation", std::move(entry));
        }
        if (Array("children", source.children.present, source.children.data, source.children.count, 384)) {
            auto children = json::Value::Array();
            for (uint32_t i = 0; i < source.children.count; ++i)
                children.push(Node(source.children.data[i], depth + 1, "children[" + std::to_string(i) + "]"));
            value.set("children", std::move(children));
        }
        return value;
    }
};
} // namespace
PulseStatus ConvertUiModel(const PulseUiModelTree *input, UiTree &output, std::set<std::string> &commands,
                           std::string &error, UiModelCapabilities capabilities) {
    error.clear();
    try {
        Builder builder;
        builder.capabilities = capabilities;
        if (!input || (input->size != sizeof(*input) && input->size != PULSE_UI_MODEL_TREE_SIZE_V1) ||
            !input->root || input->command_count > 256 ||
            (input->command_count && !input->commands) || input->action_count > 64 ||
            (input->action_count && !input->actions))
            builder.FailField("size", "invalid native UI tree");
        std::vector<std::string> command_ids;
        std::set<std::string> unique_commands;
        for (uint32_t i = 0; i < input->command_count; ++i) {
            Builder::Scope scope(builder, "commands[" + std::to_string(i) + "]");
            auto id = builder.Text(input->commands[i]);
            if (id.empty() || id.size() > 64 ||
                !std::all_of(id.begin(), id.end(),
                             [](char c) {
                                 return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                        c == '.' || c == '_' || c == '-';
                             }) ||
                !unique_commands.insert(id).second)
                builder.Fail("invalid or duplicate callback command ID");
            command_ids.push_back(std::move(id));
        }
        const bool has_extras = input->size >= sizeof(*input) && (input->extras || input->extra_count);
        if (has_extras) {
            if (input->extra_count > 384 || (input->extra_count && !input->extras) ||
                (!input->extra_count && input->extras))
                builder.FailField("extras", "invalid bounded array");
            for (uint32_t i = 0; i < input->extra_count; ++i) {
                const auto &source = input->extras[i];
                Builder::Scope scope(builder, "extras[" + std::to_string(i) + "]");
                if (source.size != sizeof(source))
                    builder.FailField("size", "invalid extra record size");
                auto id = builder.Text(source.node, "node");
                if (id.empty() || builder.extras.contains(id))
                    builder.FailField("node", "empty or duplicate node ID");
                auto holder = json::Value::Object();
                builder.Field(holder, "padding", source.padding);
                builder.Field(holder, "tooltip", source.tooltip);
                builder.Field(holder, "pointerState", source.pointer_state);
                std::vector<std::pair<std::string, json::Value>> fields;
                for (const auto *name : {"padding", "tooltip", "pointerState"})
                    if (const auto *field = holder.find(name))
                        fields.emplace_back(name, *field);
                if (fields.empty())
                    builder.Fail("extra sets no property");
                builder.extras.emplace(std::move(id), std::move(fields));
            }
        }
        auto document = json::Value::Object();
        document.set("version", 1);
        document.set("state", builder.States("states", input->states, input->state_count));
        document.set("root", builder.Node(*input->root, 1, "root"));
        for (const auto &[id, fields] : builder.extras) {
            if (!builder.merged_extras.contains(id)) {
                Builder::Scope scope(builder, "extras(" + SafeIdPreview({id.data(), static_cast<uint32_t>(id.size())}) + ")");
                builder.FailField("node", "no node with this ID");
            }
        }
        if (input->action_count) {
            auto actions = json::Value::Array();
            for (uint32_t i = 0; i < input->action_count; ++i) {
                const auto &source = input->actions[i];
                std::string seg = "actions[" + std::to_string(i) + "]";
                if (const auto hint = SafeIdPreview(source.id); !hint.empty()) seg += "(" + hint + ")";
                Builder::Scope scope(builder, std::move(seg));
                if (source.size != sizeof(source))
                    builder.FailField("size", "invalid action size");
                auto action = json::Value::Object();
                if (source.data_operation) {
                    if (!capabilities.connected)
                        builder.FailField("data_operation", "native UI data operations are not connected", PULSE_ERROR_UNAVAILABLE);
                    const auto& data = *source.data_operation;
                    if (data.size != sizeof(data)) builder.FailField("data_operation", "invalid operation size");
                    auto operation = json::Value::Object();
                    operation.set("target", builder.Text(data.target, "data_operation.target"));
                    operation.set("operation", builder.Text(data.operation, "data_operation.operation"));
                    action.set("dataOperation", std::move(operation));
                }
                action.set("id", builder.Text(source.id, "id"));
                if (source.update_count || !source.data_operation)
                    action.set("updates", builder.States("updates", source.updates, source.update_count));
                builder.Strings(action, "validate", source.validate, 64);
                actions.push(std::move(action));
            }
            document.set("actions", std::move(actions));
        }
        UiTree validated;
        if (!ParseUiTree(document, command_ids, validated, error))
            return PULSE_ERROR_ARGUMENT;
        output = std::move(validated);
        commands = std::move(unique_commands);
        return PULSE_OK;
    } catch (const Rejected &rejected) {
        error = rejected.message;
        return rejected.status;
    } catch (...) {
        error = "native UI conversion failed";
        return PULSE_ERROR_INITIALIZATION;
    }
}
} // namespace pulse::extensions::native
