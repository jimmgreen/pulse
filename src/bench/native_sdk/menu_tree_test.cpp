#include "../../app/extensions/native/menu_tree.h"
#include <cstdio>
#include <string>

namespace {
using namespace pulse;
using namespace pulse::extensions::native;
using sdk::menu::Path;
struct Item {
    std::string package;
    std::string group;
    int token;
    uint32_t group_icon = 0;
    uint32_t flags = PULSE_COMMAND_GROUP_SUBMENU;
};
struct Row {
    std::string label;
    std::string key;
    uint32_t icon = 0;
    int token = 0;
    std::vector<Row> children;
};
int checks = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::printf("[FAIL] line %d %s\n", __LINE__, #expr); return 1; } } while(false)
bool Reject(std::initializer_list<std::string_view> parts) {
    try { (void)Path(parts); }
    catch (const std::invalid_argument&) { return true; }
    return false;
}
}

int main() {
    CHECK(Reject({"Only"}));
    CHECK(Reject({"One","Two","Three","Four"}));
    CHECK(Reject({"", "Missing"}));
    CHECK(Reject({"Tools", " Leading"}));
    CHECK(Reject({"Tools", "Trailing "}));
    CHECK(Reject({"Tools", "Bad\nline"}));
    CHECK(Reject({"Tools", std::string_view("a\0b", 3)}));
    CHECK(Reject({"Tools", Path({"A","B"})}));
    CHECK(Reject({"Tools", std::string(23,'x')}));
    CHECK(Path({"Tools", std::string(22,'x')}).size() == 32);
    CHECK(sdk::menu::Split("Files/Tools").count == 0);
    CHECK(sdk::menu::Split("A > B").count == 0);
    CHECK(sdk::menu::Split("A › B › C › D").count == 0);
    CHECK(sdk::menu::Split("A › ").count == 0);
    CHECK(sdk::menu::Split("普通组").count == 0);
    const auto localized = Path({"归档","打包","常用"});
    CHECK(sdk::menu::Split(localized).parts[2] == "常用");
    const std::vector<Item> items{
        {"a",Path({"Tools","Build"}),101},
        {"b",Path({"Tools","Build"}),102,9},
        {"a",Path({"Tools","Open"}),103,4},
        {"a",Path({"Tools","Build","Zip"}),104,3},
        {"a",Path({"Tools","Build"}),105},
        {"a",Path({"Tools","Build","Zip"}),106},
        {"a",Path({"Files","Open"}),107},
        {"a","Tools/Build",108},
        {"a",Path({"Tools","Build"}),109,0,0},
        {"a",Path({"Tools","Open"}),110,0,PULSE_COMMAND_GROUP_SUBMENU | PULSE_COMMAND_CHECKED}
    };
    std::vector<bool> placed(items.size());
    const auto project = [&](size_t i) {
        return menu_tree::Project<Row>(items, placed, i,
            [](std::string_view label, std::string_view key, uint32_t icon) {
                return Row{std::string(label), std::string(key), icon, 0, {}};
            },
            [](auto& rows, const Item& item) { rows.push_back(Row{{},{},0,item.token,{}}); });
    };
    auto root = project(0);
    CHECK(root.label == "Tools" && root.icon == 4);
    CHECK(root.children.size() == 2);
    const auto& build = root.children[0];
    CHECK(build.label == "Build" && build.key == items[0].group && build.icon == 3);
    CHECK(build.children.size() == 3);
    CHECK(build.children[0].token == 101 && build.children[2].token == 105);
    const auto& zip = build.children[1];
    CHECK(zip.label == "Zip" && zip.key == items[3].group);
    CHECK(zip.children.size() == 2 && zip.children[0].token == 104 && zip.children[1].token == 106);
    const auto& open = root.children[1];
    CHECK(open.children.size() == 2 && open.children[0].token == 103 && open.children[1].token == 110);
    CHECK(!placed[1] && !placed[6] && !placed[7] && !placed[8]);
    CHECK(project(1).children[0].children[0].token == 102);
    CHECK(project(6).label == "Files");
    CHECK(!menu_tree::Path(items[8]).count);
    std::printf("[PASS] %d menu path and projection checks\n", checks);
}
