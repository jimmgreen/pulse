// app_drawer_catalog_test.cpp - Comprehensive unit tests for AppDrawerCatalog model.
#include "host/model/app_drawer_catalog.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using namespace pulse::desktop::model;

int g_pass_count = 0;
int g_fail_count = 0;

void CheckImpl(bool cond, const char* expr, const char* file, int line) {
    if (!cond) {
        std::printf("  [ASSERT FAIL] %s:%d: %s\n", file, line, expr);
        ++g_fail_count;
    }
}

#define CHECK(expr) CheckImpl(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

template <typename Fn>
void RunCase(const char* name, Fn&& fn) {
    const int fails_before = g_fail_count;
    fn();
    if (g_fail_count == fails_before) {
        std::printf("[PASS] %s\n", name);
        ++g_pass_count;
    } else {
        std::printf("[FAIL] %s\n", name);
    }
}

AppDrawerRawItem MakeApp(std::wstring id,
                         std::wstring name,
                         std::wstring target = {},
                         std::wstring aumid = {},
                         std::wstring folder = {},
                         int64_t installed_utc = 1700000000,
                         bool is_uwp = false) {
    AppDrawerRawItem r;
    r.app_id = std::move(id);
    r.display_name = std::move(name);
    r.target_path = std::move(target);
    r.aumid = std::move(aumid);
    r.start_menu_folder = std::move(folder);
    r.installed_utc = installed_utc;
    r.is_uwp = is_uwp;
    if (!r.aumid.empty()) {
        r.launch_uri = L"shell:AppsFolder\\" + r.aumid;
    } else {
        r.launch_uri = r.target_path;
    }
    return r;
}

void VerifyQueryInvariants(const AppDrawerQueryResult& qr) {
    CHECK(qr.total_visible == qr.items.size());
    std::unordered_set<size_t> seen;
    size_t indexed_total = 0;
    for (const auto& sec : qr.sections) {
        CHECK(!sec.item_indices.empty());
        for (size_t idx : sec.item_indices) {
            CHECK(idx < qr.items.size());
            CHECK(seen.insert(idx).second);
            ++indexed_total;
        }
    }
    CHECK(indexed_total == qr.items.size());
}

void TestBuiltinCategoriesAndLabels() {
    const auto& cats = BuiltinAppDrawerCategories();
    CHECK(cats.size() == 9);
    CHECK(IsBuiltinAppDrawerCategory(kAppCatSystem));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatOffice));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatDev));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatSocial));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatMedia));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatDesign));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatBrowser));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatGames));
    CHECK(IsBuiltinAppDrawerCategory(kAppCatOther));
    CHECK(!IsBuiltinAppDrawerCategory(kAppCatAll));
    CHECK(!IsBuiltinAppDrawerCategory("custom:1"));

    CHECK(IsCustomAppDrawerCategory("custom:1"));
    CHECK(IsCustomAppDrawerCategory("custom:42"));
    CHECK(!IsCustomAppDrawerCategory("custom:"));
    CHECK(!IsCustomAppDrawerCategory(kAppCatDev));

    CHECK(!AppDrawerSortModeLabel(AppDrawerSortMode::Smart).empty());
    CHECK(!AppDrawerSortModeLabel(AppDrawerSortMode::NameAsc).empty());
    CHECK(!AppDrawerSortModeLabel(AppDrawerSortMode::NameDesc).empty());
    CHECK(!AppDrawerSortModeLabel(AppDrawerSortMode::RecentUsed).empty());
    CHECK(!AppDrawerSortModeLabel(AppDrawerSortMode::RecentInstalled).empty());

    CHECK(!AppDrawerViewModeLabel(AppDrawerViewMode::CategoryTabs).empty());
    CHECK(!AppDrawerViewModeLabel(AppDrawerViewMode::GroupedByCat).empty());
    CHECK(!AppDrawerViewModeLabel(AppDrawerViewMode::GroupedByAlpha).empty());
}

void TestPinyinAndAlphaBuckets() {
    // Individual Hanzi & Level-2 exception characters
    CHECK(ComputePinyinInitial(L'微') == L'w');
    CHECK(ComputePinyinInitial(L'信') == L'x');
    CHECK(ComputePinyinInitial(L'网') == L'w');
    CHECK(ComputePinyinInitial(L'易') == L'y');
    CHECK(ComputePinyinInitial(L'云') == L'y');
    CHECK(ComputePinyinInitial(L'哔') == L'b');
    CHECK(ComputePinyinInitial(L'哩') == L'l');
    CHECK(ComputePinyinInitial(L'钉') == L'd');
    CHECK(ComputePinyinInitial(L'飞') == L'f');
    CHECK(ComputePinyinInitial(L'书') == L's');
    CHECK(ComputePinyinInitial(L'腾') == L't');
    CHECK(ComputePinyinInitial(L'讯') == L'x');
    CHECK(ComputePinyinInitial(L'剪') == L'j');
    CHECK(ComputePinyinInitial(L'映') == L'y');
    CHECK(ComputePinyinInitial(L'酷') == L'k');
    CHECK(ComputePinyinInitial(L'狗') == L'g');
    CHECK(ComputePinyinInitial(L'搜') == L's');
    CHECK(ComputePinyinInitial(L'咪') == L'm');
    CHECK(ComputePinyinInitial(L'咕') == L'g');
    CHECK(ComputePinyinInitial(L'炫') == L'x');
    CHECK(ComputePinyinInitial(L'迅') == L'x');
    CHECK(ComputePinyinInitial(L'雷') == L'l');
    CHECK(ComputePinyinInitial(L'魅') == L'm');
    CHECK(ComputePinyinInitial(L'拼') == L'p');
    CHECK(ComputePinyinInitial(L'抖') == L'd');
    CHECK(ComputePinyinInitial(L'快') == L'k');
    CHECK(ComputePinyinInitial(L'虎') == L'h');
    CHECK(ComputePinyinInitial(L'牙') == L'y');
    CHECK(ComputePinyinInitial(L'斗') == L'd');
    CHECK(ComputePinyinInitial(L'鱼') == L'y');
    CHECK(ComputePinyinInitial(L'知') == L'z');
    CHECK(ComputePinyinInitial(L'乎') == L'h');
    CHECK(ComputePinyinInitial(L'小') == L'x');
    CHECK(ComputePinyinInitial(L'红') == L'h');
    CHECK(ComputePinyinInitial(L'淘') == L't');
    CHECK(ComputePinyinInitial(L'宝') == L'b');
    CHECK(ComputePinyinInitial(L'京') == L'j');
    CHECK(ComputePinyinInitial(L'东') == L'd');
    CHECK(ComputePinyinInitial(L'支') == L'z');
    CHECK(ComputePinyinInitial(L'付') == L'f');
    CHECK(ComputePinyinInitial(L'浏') == L'l');
    CHECK(ComputePinyinInitial(L'昕') == L'x');
    CHECK(ComputePinyinInitial(L'喵') == L'm');
    CHECK(ComputePinyinInitial(L'穹') == L'q');
    CHECK(ComputePinyinInitial(L'A') == L'a');
    CHECK(ComputePinyinInitial(L'z') == L'z');
    CHECK(ComputePinyinInitial(L'７') == L'\0');
    CHECK(ComputePinyinInitial(L'7') == L'\0');
    CHECK(ComputePinyinInitial(L'-') == L'\0');

    // Multi-character Chinese & English CamelCase/acronym initials
    CHECK(ComputePinyinInitials(L"微信") == L"wx");
    CHECK(ComputePinyinInitials(L"网易云音乐") == L"wyyyl");
    CHECK(ComputePinyinInitials(L"哔哩哔哩") == L"blbl");
    CHECK(ComputePinyinInitials(L"钉钉") == L"dd");
    CHECK(ComputePinyinInitials(L"飞书") == L"fs");
    CHECK(ComputePinyinInitials(L"腾讯会议") == L"txhy");
    CHECK(ComputePinyinInitials(L"腾讯QQ") == L"txqq");
    CHECK(ComputePinyinInitials(L"剪映") == L"jy");
    CHECK(ComputePinyinInitials(L"VS Code") == L"vsc");
    CHECK(ComputePinyinInitials(L"Visual Studio") == L"vs");
    CHECK(ComputePinyinInitials(L"Visual Studio Code") == L"vsc");
    CHECK(ComputePinyinInitials(L"PowerToys") == L"pt");
    CHECK(ComputePinyinInitials(L"OBS Studio") == L"obss");
    CHECK(ComputePinyinInitials(L"WPS Office") == L"wpso");
    CHECK(ComputePinyinInitials(L"AutoCAD") == L"acad");
    CHECK(ComputePinyinInitials(L"CADReader") == L"cadr");
    CHECK(ComputePinyinInitials(L"WeChat") == L"wc");
    CHECK(ComputePinyinInitials(L"PotPlayer") == L"pp");

    // Alpha buckets
    CHECK(ComputeAlphaBucket(L"微信") == L'W');
    CHECK(ComputeAlphaBucket(L"网易云音乐") == L'W');
    CHECK(ComputeAlphaBucket(L"哔哩哔哩") == L'B');
    CHECK(ComputeAlphaBucket(L"钉钉") == L'D');
    CHECK(ComputeAlphaBucket(L"飞书") == L'F');
    CHECK(ComputeAlphaBucket(L"腾讯会议") == L'T');
    CHECK(ComputeAlphaBucket(L"瀏覽器") == L'L');
    CHECK(ComputeAlphaBucket(L"騰訊") == L'T');
    CHECK(ComputeAlphaBucket(L"VS Code") == L'V');
    CHECK(ComputeAlphaBucket(L"  chrome") == L'C');
    CHECK(ComputeAlphaBucket(L"7-Zip") == L'#');
    CHECK(ComputeAlphaBucket(L"360安全浏览器") == L'#');
    CHECK(ComputeAlphaBucket(L"") == L'#');
    CHECK(ComputeAlphaBucket(L"   ") == L'#');
}

void TestSmartAutoClassification() {
    // 1. Social
    CHECK(ClassifyApp(MakeApp(L"wechat", L"微信", L"C:\\Program Files\\Tencent\\WeChat\\WeChat.exe", {}, L"Tencent")) == kAppCatSocial);
    CHECK(ClassifyApp(MakeApp(L"qq", L"QQ", L"C:\\Program Files\\Tencent\\QQ\\QQ.exe", {}, L"Tencent")) == kAppCatSocial);
    CHECK(ClassifyApp(MakeApp(L"dingtalk", L"钉钉", L"C:\\Program Files\\DingTalk\\DingTalk.exe")) == kAppCatSocial);
    CHECK(ClassifyApp(MakeApp(L"feishu", L"飞书", L"C:\\Users\\u\\AppData\\Local\\Feishu\\Feishu.exe")) == kAppCatSocial);
    CHECK(ClassifyApp(MakeApp(L"wemeet", L"腾讯会议", L"C:\\Program Files\\Tencent\\WeMeet\\wemeetapp.exe", {}, L"Tencent")) == kAppCatSocial);
    CHECK(ClassifyApp(MakeApp(L"discord", L"Discord", L"C:\\Users\\u\\AppData\\Local\\Discord\\Discord.exe")) == kAppCatSocial);

    // 2. Browser
    CHECK(ClassifyApp(MakeApp(L"edge", L"Microsoft Edge", L"C:\\Program Files\\Microsoft\\Edge\\msedge.exe")) == kAppCatBrowser);
    CHECK(ClassifyApp(MakeApp(L"chrome", L"Google Chrome", L"C:\\Program Files\\Google\\Chrome\\chrome.exe")) == kAppCatBrowser);
    CHECK(ClassifyApp(MakeApp(L"firefox", L"Mozilla Firefox", L"C:\\Program Files\\Mozilla Firefox\\firefox.exe")) == kAppCatBrowser);
    CHECK(ClassifyApp(MakeApp(L"clash", L"Clash Verge", L"C:\\Program Files\\Clash Verge\\clash-verge.exe")) == kAppCatBrowser);
    CHECK(ClassifyApp(MakeApp(L"qqbrowser", L"QQ浏览器", {}, {}, L"Tencent")) == kAppCatBrowser);

    // 3. Dev
    CHECK(ClassifyApp(MakeApp(L"vscode", L"Visual Studio Code", L"C:\\Users\\u\\AppData\\Local\\Programs\\Microsoft VS Code\\Code.exe")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"vs2022", L"Visual Studio 2022", L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\Common7\\IDE\\devenv.exe", {}, L"Visual Studio 2022")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"cursor", L"Cursor", L"C:\\Users\\u\\AppData\\Local\\Programs\\cursor\\Cursor.exe")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"antigravity", L"Antigravity", L"C:\\Users\\u\\AppData\\Local\\Programs\\Antigravity\\Antigravity.exe")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"pycharm", L"PyCharm Professional", L"C:\\Program Files\\JetBrains\\PyCharm\\bin\\pycharm64.exe", {}, L"JetBrains")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"wt", L"Windows Terminal", {}, L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App", {}, 1700000000, true)) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"gitbash", L"Git Bash", L"C:\\Program Files\\Git\\git-bash.exe", {}, L"Git")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"python", L"Python 3.12 (64-bit)", L"C:\\Python312\\python.exe", {}, L"Python 3.12")) == kAppCatDev);
    CHECK(ClassifyApp(MakeApp(L"docker", L"Docker Desktop", L"C:\\Program Files\\Docker\\Docker\\Docker Desktop.exe")) == kAppCatDev);

    // 4. Office
    CHECK(ClassifyApp(MakeApp(L"wps", L"WPS Office", L"C:\\Users\\u\\AppData\\Local\\Kingsoft\\WPS Office\\ksolaunch.exe", {}, L"WPS Office")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"word", L"Word", L"C:\\Program Files\\Microsoft Office\\root\\Office16\\WINWORD.EXE", {}, L"Microsoft Office")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"notion", L"Notion", L"C:\\Users\\u\\AppData\\Local\\Programs\\Notion\\Notion.exe")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"obsidian", L"Obsidian", L"C:\\Users\\u\\AppData\\Local\\Obsidian\\Obsidian.exe")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"acrobat", L"Adobe Acrobat", L"C:\\Program Files\\Adobe\\Acrobat DC\\Acrobat\\Acrobat.exe", {}, L"Adobe")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"autocad", L"AutoCAD 2025", L"C:\\Program Files\\Autodesk\\AutoCAD 2025\\acad.exe", {}, L"Autodesk")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"cadreader", L"CAD快速看图", L"C:\\Program Files\\CADReader\\CADReader.exe")) == kAppCatOffice);
    CHECK(ClassifyApp(MakeApp(L"txdoc", L"腾讯文档", {}, {}, L"Tencent")) == kAppCatOffice);

    // 5. Design
    CHECK(ClassifyApp(MakeApp(L"ps", L"Adobe Photoshop 2025", L"C:\\Program Files\\Adobe\\Adobe Photoshop 2025\\Photoshop.exe", {}, L"Adobe")) == kAppCatDesign);
    CHECK(ClassifyApp(MakeApp(L"figma", L"Figma", L"C:\\Users\\u\\AppData\\Local\\Figma\\Figma.exe")) == kAppCatDesign);
    CHECK(ClassifyApp(MakeApp(L"blender", L"Blender", L"C:\\Program Files\\Blender Foundation\\Blender\\blender.exe")) == kAppCatDesign);
    CHECK(ClassifyApp(MakeApp(L"pr", L"Adobe Premiere Pro", L"C:\\Program Files\\Adobe\\Premiere Pro\\Adobe Premiere Pro.exe", {}, L"Adobe")) == kAppCatDesign);
    CHECK(ClassifyApp(MakeApp(L"snipaste", L"Snipaste", L"C:\\Tools\\Snipaste\\Snipaste.exe")) == kAppCatDesign);
    CHECK(ClassifyApp(MakeApp(L"jianying", L"剪映专业版", L"C:\\Users\\u\\AppData\\Local\\JianyingPro\\JianyingPro.exe")) == kAppCatDesign);

    // 6. Media (including disambiguation vs Tencent/QQ)
    CHECK(ClassifyApp(MakeApp(L"bili", L"哔哩哔哩", L"C:\\Program Files\\bilibili\\bilibili.exe")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"cloudmusic", L"网易云音乐", L"C:\\Program Files\\NetEase\\CloudMusic\\cloudmusic.exe")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"qqmusic", L"QQ音乐", L"C:\\Program Files\\Tencent\\QQMusic\\QQMusic.exe", {}, L"Tencent")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"qqmusic_nameonly", L"QQ音乐", {}, {}, L"Tencent")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"txvideo", L"腾讯视频", {}, {}, L"Tencent")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"potplayer", L"PotPlayer", L"C:\\Program Files\\DAUM\\PotPlayer\\PotPlayerMini64.exe")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"vlc", L"VLC media player", L"C:\\Program Files\\VideoLAN\\VLC\\vlc.exe", {}, L"VideoLAN")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"obs", L"OBS Studio", L"C:\\Program Files\\obs-studio\\bin\\64bit\\obs64.exe", {}, L"OBS Studio")) == kAppCatMedia);
    CHECK(ClassifyApp(MakeApp(L"spotify", L"Spotify", {}, L"SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify", {}, 1700000000, true)) == kAppCatMedia);

    // 7. Games
    CHECK(ClassifyApp(MakeApp(L"steam", L"Steam", L"C:\\Program Files (x86)\\Steam\\steam.exe", {}, L"Steam")) == kAppCatGames);
    CHECK(ClassifyApp(MakeApp(L"epic", L"Epic Games Launcher", L"C:\\Program Files (x86)\\Epic Games\\Launcher\\EpicGamesLauncher.exe")) == kAppCatGames);
    CHECK(ClassifyApp(MakeApp(L"wegame", L"WeGame", L"C:\\Program Files\\WeGame\\wegame.exe")) == kAppCatGames);
    CHECK(ClassifyApp(MakeApp(L"bnet", L"Battle.net", L"C:\\Program Files (x86)\\Battle.net\\Battle.net Launcher.exe")) == kAppCatGames);

    // 8. System
    CHECK(ClassifyApp(MakeApp(L"settings", L"设置", {}, L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel", {}, 1700000000, true)) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"control", L"控制面板", L"C:\\Windows\\System32\\control.exe")) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"powertoys", L"PowerToys", L"C:\\Program Files\\PowerToys\\PowerToys.exe")) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"7zip", L"7-Zip File Manager", L"C:\\Program Files\\7-Zip\\7zFM.exe", {}, L"7-Zip")) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"everything", L"Everything", L"C:\\Program Files\\Everything\\Everything.exe")) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"bandizip", L"Bandizip", L"C:\\Program Files\\Bandizip\\Bandizip.exe")) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"geek", L"Geek Uninstaller", L"C:\\Tools\\geek.exe")) == kAppCatSystem);
    CHECK(ClassifyApp(MakeApp(L"wxime", L"微信输入法")) == kAppCatSystem);

    // 9. Other + word-boundary safety
    CHECK(ClassifyApp(MakeApp(L"mystery", L"ZetaFooBar Utility", L"C:\\Apps\\zetafoobar.exe")) == kAppCatOther);
    CHECK(ClassifyApp(MakeApp(L"digital_other", L"Digital Folio", L"C:\\Apps\\digitalfolio.exe")) == kAppCatOther);
}

void TestNoiseFilter() {
    // Noise must be filtered
    CHECK(IsAppDrawerNoise(L""));
    CHECK(IsAppDrawerNoise(L"   "));
    CHECK(IsAppDrawerNoise(L"Uninstall Google Chrome"));
    CHECK(IsAppDrawerNoise(L"卸载微信"));
    CHECK(IsAppDrawerNoise(L"ReadMe"));
    CHECK(IsAppDrawerNoise(L"Git Release Notes"));
    CHECK(IsAppDrawerNoise(L"Python 3.12 Manuals (64-bit)"));
    CHECK(IsAppDrawerNoise(L"Visit Official Website"));
    CHECK(IsAppDrawerNoise(L"官方网站"));
    CHECK(IsAppDrawerNoise(L"7-Zip Help"));
    CHECK(IsAppDrawerNoise(L"x64 Native Tools Command Prompt for VS 2022"));
    CHECK(IsAppDrawerNoise(L"x86_x64 Cross Tools Command Prompt for VS 2022"));
    CHECK(IsAppDrawerNoise(L"Developer Command Prompt for VS 2022"));
    CHECK(IsAppDrawerNoise(L"Developer PowerShell for VS 2022"));
    CHECK(IsAppDrawerNoise(L"SomeApp", L"C:\\Apps\\SomeApp\\unins000.exe"));
    CHECK(IsAppDrawerNoise(L"SomeApp Guide", L"C:\\Apps\\SomeApp\\manual.chm"));
    CHECK(IsAppDrawerNoise(L"SomeApp Home", L"C:\\Apps\\SomeApp\\site.url"));

    // Legitimate utilities & real developer terminals MUST NOT be filtered
    CHECK(!IsAppDrawerNoise(L"Geek Uninstaller", L"C:\\Program Files\\Geek Uninstaller\\geek.exe"));
    CHECK(!IsAppDrawerNoise(L"Revo Uninstaller"));
    CHECK(!IsAppDrawerNoise(L"Windows Terminal"));
    CHECK(!IsAppDrawerNoise(L"PowerShell 7 (x64)"));
    CHECK(!IsAppDrawerNoise(L"Command Prompt"));
    CHECK(!IsAppDrawerNoise(L"命令提示符"));
    CHECK(!IsAppDrawerNoise(L"Git Bash", L"C:\\Program Files\\Git\\git-bash.exe"));
    CHECK(!IsAppDrawerNoise(L"Visual Studio Code", L"C:\\Programs\\VSCode\\Code.exe"));
    CHECK(!IsAppDrawerNoise(L"Visual Studio 2022"));
    CHECK(!IsAppDrawerNoise(L"Python 3.12 (64-bit)"));
    CHECK(!IsAppDrawerNoise(L"微信"));
}

void TestSortModesAndViewModes() {
    constexpr int64_t kNow = 1794000000LL;
    AppDrawerCatalog catalog;
    catalog.SetApps({
        MakeApp(L"wx", L"微信", L"C:\\WeChat.exe", {}, {}, 1700000100),
        MakeApp(L"bili", L"哔哩哔哩", L"C:\\bilibili.exe", {}, {}, 1700000500),
        MakeApp(L"dd", L"钉钉", L"C:\\DingTalk.exe", {}, {}, 1700000200),
        MakeApp(L"fs", L"飞书", L"C:\\Feishu.exe", {}, {}, 1700000300),
        MakeApp(L"tx", L"腾讯会议", L"C:\\wemeet.exe", {}, {}, 1700000400),
        MakeApp(L"vsc", L"VS Code", L"C:\\Code.exe", {}, {}, 1700000600),
        MakeApp(L"7z", L"7-Zip", L"C:\\7zFM.exe", {}, {}, 1700000050),
    });

    // Pin 飞书 and record launches on 钉钉 (frequent + recent) and 腾讯会议 (older)
    CHECK(catalog.SetPinned(L"fs", true));
    CHECK(catalog.RecordLaunch(L"dd", kNow - 1800));
    CHECK(catalog.RecordLaunch(L"dd", kNow - 600));
    CHECK(catalog.RecordLaunch(L"dd", kNow - 60));
    CHECK(catalog.RecordLaunch(L"tx", kNow - 86400 * 30));

    // 1. Smart sort (CategoryTabs): pinned section (飞书), then unpinned sorted by smart score (钉钉 > 腾讯会议 > remaining A-Z: 哔哩哔哩, VS Code, 微信, 7-Zip)
    {
        CHECK(!catalog.SetSortMode(AppDrawerSortMode::Smart)); // already default
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        CHECK(qr.sections.size() == 2);
        CHECK(qr.sections[0].id == "pinned");
        CHECK(qr.sections[0].alpha_key == kAppAlphaPinned);
        CHECK(qr.sections[0].item_indices.size() == 1);
        CHECK(qr.items[0].raw.app_id == L"fs");
        CHECK(qr.items[1].raw.app_id == L"dd");
        CHECK(qr.items[2].raw.app_id == L"tx");
        CHECK(qr.items[3].raw.app_id == L"bili");
        CHECK(qr.items[4].raw.app_id == L"vsc");
        CHECK(qr.items[5].raw.app_id == L"wx");
        CHECK(qr.items[6].raw.app_id == L"7z");
        // active_alpha_keys: ★, B, D, T, V, W, #
        const std::vector<wchar_t> expected_keys = {kAppAlphaPinned, L'B', L'D', L'T', L'V', L'W', L'#'};
        CHECK(qr.active_alpha_keys == expected_keys);
    }

    // 2. NameAsc sort
    {
        CHECK(catalog.SetSortMode(AppDrawerSortMode::NameAsc));
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        CHECK(qr.items[0].raw.app_id == L"fs");   // pinned
        CHECK(qr.items[1].raw.app_id == L"bili"); // B
        CHECK(qr.items[2].raw.app_id == L"dd");   // D
        CHECK(qr.items[3].raw.app_id == L"tx");   // T
        CHECK(qr.items[4].raw.app_id == L"vsc");  // V
        CHECK(qr.items[5].raw.app_id == L"wx");   // W
        CHECK(qr.items[6].raw.app_id == L"7z");   // #
    }

    // 3. NameDesc sort (Z..A, '#' stays at end)
    {
        CHECK(catalog.SetSortMode(AppDrawerSortMode::NameDesc));
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        CHECK(qr.items[0].raw.app_id == L"fs");   // pinned
        CHECK(qr.items[1].raw.app_id == L"wx");   // W
        CHECK(qr.items[2].raw.app_id == L"vsc");  // V
        CHECK(qr.items[3].raw.app_id == L"tx");   // T
        CHECK(qr.items[4].raw.app_id == L"dd");   // D
        CHECK(qr.items[5].raw.app_id == L"bili"); // B
        CHECK(qr.items[6].raw.app_id == L"7z");   // #
        const std::vector<wchar_t> expected_desc = {kAppAlphaPinned, L'W', L'V', L'T', L'D', L'B', L'#'};
        CHECK(qr.active_alpha_keys == expected_desc);
    }

    // 4. RecentUsed sort
    {
        CHECK(catalog.SetSortMode(AppDrawerSortMode::RecentUsed));
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        CHECK(qr.items[0].raw.app_id == L"fs"); // pinned
        CHECK(qr.items[1].raw.app_id == L"dd"); // kNow - 60
        CHECK(qr.items[2].raw.app_id == L"tx"); // kNow - 30d
        CHECK(qr.items[3].raw.app_id == L"bili"); // never used, NameAsc fallback
    }

    // 5. RecentInstalled sort
    {
        CHECK(catalog.SetSortMode(AppDrawerSortMode::RecentInstalled));
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        CHECK(qr.items[0].raw.app_id == L"fs");   // pinned
        CHECK(qr.items[1].raw.app_id == L"vsc");  // 1700000600
        CHECK(qr.items[2].raw.app_id == L"bili"); // 1700000500
        CHECK(qr.items[3].raw.app_id == L"tx");   // 1700000400
        CHECK(qr.items[4].raw.app_id == L"dd");   // 1700000200
        CHECK(qr.items[5].raw.app_id == L"wx");   // 1700000100
        CHECK(qr.items[6].raw.app_id == L"7z");   // 1700000050
    }

    // 6. GroupedByCat view
    {
        CHECK(catalog.SetSortMode(AppDrawerSortMode::NameAsc));
        CHECK(catalog.SetViewMode(AppDrawerViewMode::GroupedByCat));
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        // Sections: pinned (fs), system (7z), dev (vsc), social (dd, tx, wx), media (bili)
        CHECK(qr.sections.size() == 5);
        CHECK(qr.sections[0].id == "pinned");
        CHECK(qr.sections[1].id == "cat:builtin:system");
        CHECK(qr.sections[2].id == "cat:builtin:dev");
        CHECK(qr.sections[3].id == "cat:builtin:social");
        CHECK(qr.sections[3].item_indices.size() == 3);
        CHECK(qr.sections[4].id == "cat:builtin:media");
        CHECK(qr.active_alpha_keys.empty());
    }

    // 7. GroupedByAlpha view (NameAsc & NameDesc)
    {
        CHECK(catalog.SetViewMode(AppDrawerViewMode::GroupedByAlpha));
        const auto qr = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr);
        CHECK(qr.sections.size() == 7); // ★, B, D, T, V, W, #
        CHECK(qr.sections[0].id == "pinned");
        CHECK(qr.sections[0].alpha_key == kAppAlphaPinned);
        CHECK(qr.sections[1].id == "alpha:B");
        CHECK(qr.sections[1].title == L"B");
        CHECK(qr.sections[6].id == "alpha:#");
        CHECK(qr.sections[6].alpha_key == L'#');
        const std::vector<wchar_t> expected_alpha = {kAppAlphaPinned, L'B', L'D', L'T', L'V', L'W', L'#'};
        CHECK(qr.active_alpha_keys == expected_alpha);

        CHECK(catalog.SetSortMode(AppDrawerSortMode::NameDesc));
        const auto qr_desc = catalog.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(qr_desc);
        CHECK(qr_desc.sections[1].id == "alpha:W");
        CHECK(qr_desc.sections[5].id == "alpha:B");
        CHECK(qr_desc.sections[6].id == "alpha:#");
    }

    // 8. Pinned virtual category tab & recency/tie-break edge cases & natural numeric sort
    {
        CHECK(catalog.SetViewMode(AppDrawerViewMode::CategoryTabs));
        CHECK(catalog.SetSortMode(AppDrawerSortMode::NameAsc));
        const auto pinned_tab = catalog.Query(kAppCatPinned, {}, kNow);
        VerifyQueryInvariants(pinned_tab);
        CHECK(pinned_tab.total_visible == 1);
        CHECK(pinned_tab.sections.size() == 1);
        CHECK(pinned_tab.sections[0].id == "pinned");
        CHECK(pinned_tab.items[0].raw.app_id == L"fs");

        // Empty custom category stays empty (does NOT fall back to all), while unknown ID falls back to all
        const std::string empty_custom = catalog.CreateCustomCategory(L"空分类");
        const auto empty_res = catalog.Query(empty_custom, {}, kNow);
        VerifyQueryInvariants(empty_res);
        CHECK(empty_res.total_visible == 0);
        CHECK(empty_res.sections.empty());

        const auto unknown_res = catalog.Query("custom:99999", {}, kNow);
        VerifyQueryInvariants(unknown_res);
        CHECK(unknown_res.total_visible == 7);

        // Smart sort recency boost with equal launch counts + RecentUsed launch_count tie-break + natural App 2 < App 10
        AppDrawerCatalog edge;
        edge.SetApps({
            MakeApp(L"a10", L"App 10"),
            MakeApp(L"a2", L"App 2"),
            MakeApp(L"recent", L"Beta Recent"),
            MakeApp(L"stale", L"Alpha Stale"),
        });
        for (int i = 0; i < 5; ++i) {
            edge.RecordLaunch(L"recent", kNow - 3600);
            edge.RecordLaunch(L"stale", kNow - 86400 * 30);
        }
        const auto smart_qr = edge.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(smart_qr);
        CHECK(smart_qr.items[0].raw.app_id == L"recent"); // same launch_count=5, more recent wins
        CHECK(smart_qr.items[1].raw.app_id == L"stale");
        CHECK(smart_qr.items[2].raw.app_id == L"a2");     // natural numeric: App 2 < App 10
        CHECK(smart_qr.items[3].raw.app_id == L"a10");

        // RecentUsed tie-break: same last_launched_utc -> higher launch_count wins
        edge.RecordLaunch(L"a2", kNow - 100);
        edge.RecordLaunch(L"a10", kNow - 100);
        edge.RecordLaunch(L"a10", kNow - 100);
        edge.SetSortMode(AppDrawerSortMode::RecentUsed);
        const auto ru_qr = edge.Query(kAppCatAll, {}, kNow);
        VerifyQueryInvariants(ru_qr);
        CHECK(ru_qr.items[0].raw.app_id == L"a10");
        CHECK(ru_qr.items[1].raw.app_id == L"a2");
    }
}

void TestCrossCategorySearchAndFilters() {
    AppDrawerCatalog catalog;
    catalog.SetApps({
        MakeApp(L"wx", L"微信", L"C:\\Tencent\\WeChat.exe"),
        MakeApp(L"vsc", L"VS Code", L"C:\\VSCode\\Code.exe"),
        MakeApp(L"bili", L"哔哩哔哩", L"C:\\bilibili.exe"),
        MakeApp(L"edge", L"Microsoft Edge", L"C:\\Edge\\msedge.exe", L"Microsoft.MicrosoftEdge_8wekyb3d8bbwe!Edge"),
        MakeApp(L"pt", L"PowerToys", L"C:\\PowerToys\\PowerToys.exe"),
    });

    // Category filter narrows results when search is empty
    {
        const auto dev_only = catalog.Query(kAppCatDev);
        VerifyQueryInvariants(dev_only);
        CHECK(dev_only.total_visible == 1);
        CHECK(dev_only.items[0].raw.app_id == L"vsc");
    }

    // Search ignores active_category_id (search "wx" while on dev tab!)
    {
        const auto res = catalog.Query(kAppCatDev, L"wx");
        VerifyQueryInvariants(res);
        CHECK(res.total_visible == 1);
        CHECK(res.items[0].raw.app_id == L"wx");
    }

    // Search by Pinyin initials ("blbl"), CamelCase ("vsc", "pt"), exe basename ("msedge"), category name ("开发工具")
    CHECK(catalog.Query(kAppCatAll, L"blbl").total_visible == 1);
    CHECK(catalog.Query(kAppCatAll, L"vsc").items[0].raw.app_id == L"vsc");
    CHECK(catalog.Query(kAppCatAll, L"pt").items[0].raw.app_id == L"pt");
    CHECK(catalog.Query(kAppCatAll, L"msedge").items[0].raw.app_id == L"edge");
    CHECK(catalog.Query(kAppCatAll, L"开发工具").items[0].raw.app_id == L"vsc");

    // Multi-token AND search
    CHECK(catalog.Query(kAppCatAll, L"micro edge").total_visible == 1);
    CHECK(catalog.Query(kAppCatAll, L"micro chrome").total_visible == 0);
}

void TestQueryDrawerHomeAndSearch() {
    AppDrawerCatalog catalog;
    catalog.SetApps({
        MakeApp(L"wx", L"微信", L"C:\\Tencent\\WeChat.exe"),
        MakeApp(L"vsc", L"VS Code", L"C:\\VSCode\\Code.exe"),
        MakeApp(L"vs", L"Visual Studio", L"C:\\VS\\devenv.exe"),
        MakeApp(L"edge", L"Microsoft Edge", L"C:\\Edge\\msedge.exe"),
        MakeApp(L"pt", L"PowerToys", L"C:\\PowerToys\\PowerToys.exe"),
        MakeApp(L"zip", L"7-Zip", L"C:\\7z\\7zFM.exe"),
        MakeApp(L"hid", L"Hidden App", L"C:\\Hidden\\hid.exe"),
    });
    catalog.SetHidden(L"hid", true);

    // Nothing pinned or launched yet: the home view has an empty frequent row and one name-ordered section.
    {
        const auto res = catalog.QueryDrawer(kAppCatAll, L"", 1800000000);
        VerifyQueryInvariants(res);
        CHECK(res.frequent_indices.empty());
        CHECK(res.sections.size() == 1);
        CHECK(res.sections[0].id == "all");
        CHECK(res.total_visible == 6);
        CHECK(res.hidden_count == 1);
    }

    // Pinned apps lead the frequent row, then used apps by usage; unused apps never appear.
    catalog.SetPinned(L"pt", true);
    catalog.RecordLaunch(L"vsc", 1799990000);
    catalog.RecordLaunch(L"vsc", 1799990100);
    catalog.RecordLaunch(L"wx", 1799990200);
    {
        const auto res = catalog.QueryDrawer(kAppCatAll, L"", 1800000000);
        VerifyQueryInvariants(res);
        CHECK(res.frequent_indices.size() == 3);
        CHECK(res.frequent_indices.size() <= kAppDrawerFrequentCount);
        if (res.frequent_indices.size() == 3) {
            CHECK(res.items[res.frequent_indices[0]].raw.app_id == L"pt");
            CHECK(res.items[res.frequent_indices[1]].raw.app_id == L"vsc");
            CHECK(res.items[res.frequent_indices[2]].raw.app_id == L"wx");
        }
        // The grid still contains every visible app exactly once.
        CHECK(res.sections.size() == 1 && res.sections[0].item_indices.size() == 6);
    }

    // A category view has no frequent row and keeps the category section id.
    {
        const auto res = catalog.QueryDrawer(kAppCatDev, L"", 1800000000);
        VerifyQueryInvariants(res);
        CHECK(res.frequent_indices.empty());
        CHECK(res.sections.size() == 1);
        CHECK(res.sections[0].id == std::string("cat:") + std::string(kAppCatDev));
    }

    // Search: one section, relevance ranked (exact/prefix before substring), best hit first.
    {
        const auto res = catalog.QueryDrawer(kAppCatAll, L"vs", 1800000000);
        VerifyQueryInvariants(res);
        CHECK(res.frequent_indices.empty());
        CHECK(res.sections.size() == 1);
        CHECK(res.total_visible >= 2);
        if (!res.sections.empty() && !res.sections[0].item_indices.empty()) {
            CHECK(res.sections[0].item_indices[0] == 0);
            // "VS Code" and "Visual Studio" both begin with "vs"; "Microsoft Edge" must not outrank them.
            const auto& first = res.items[0].raw.app_id;
            CHECK(first == L"vsc" || first == L"vs");
        }
        const auto wx = catalog.QueryDrawer(kAppCatDev, L"wx", 1800000000);
        CHECK(wx.total_visible == 1 && wx.items[0].raw.app_id == L"wx");
        const auto none = catalog.QueryDrawer(kAppCatAll, L"zzzqq", 1800000000);
        CHECK(none.total_visible == 0 && none.items.empty());
    }

    // Search surfaces hidden apps only when show_hidden is enabled, same as Query().
    {
        const auto res = catalog.QueryDrawer(kAppCatAll, L"hidden", 1800000000);
        CHECK(res.total_visible == catalog.Query(kAppCatAll, L"hidden", 1800000000).total_visible);
    }

    // Grouped view modes defer to Query().
    {
        catalog.SetViewMode(AppDrawerViewMode::GroupedByAlpha);
        const auto res = catalog.QueryDrawer(kAppCatAll, L"", 1800000000);
        VerifyQueryInvariants(res);
        CHECK(res.frequent_indices.empty());
        CHECK(!res.active_alpha_keys.empty());
    }
}

void TestCustomCategoriesPinHideReset() {
    AppDrawerCatalog catalog;
    catalog.SetApps({
        MakeApp(L"vsc", L"VS Code", L"C:\\Code.exe"),
        MakeApp(L"wx", L"微信", L"C:\\WeChat.exe"),
        MakeApp(L"steam", L"Steam", L"C:\\steam.exe"),
    });

    // Create / Rename / Move / Delete custom categories
    CHECK(catalog.CreateCustomCategory(L"   ").empty());
    const std::string c1 = catalog.CreateCustomCategory(L"  常用工作  ");
    const std::string c2 = catalog.CreateCustomCategory(L"摸鱼");
    CHECK(c1 == "custom:1");
    CHECK(c2 == "custom:2");
    CHECK(catalog.FindCategory(c1)->name == L"常用工作");

    CHECK(!catalog.RenameCustomCategory(kAppCatDev, L"hack")); // cannot rename builtin
    CHECK(!catalog.RenameCustomCategory(c1, L"   "));          // blank rejected
    CHECK(catalog.RenameCustomCategory(c1, L"日常办公"));
    CHECK(catalog.FindCategory(c1)->name == L"日常办公");

    // Move apps to custom category
    CHECK(!catalog.SetManualCategory(L"vsc", "custom:999")); // invalid id rejected
    CHECK(catalog.SetManualCategory(L"vsc", c1));
    CHECK(catalog.FindItem(L"vsc")->category_id == c1);
    CHECK(catalog.FindItem(L"vsc")->has_manual_category);
    CHECK(catalog.CategoryCount(c1) == 1);
    CHECK(catalog.CategoryCount(kAppCatDev) == 0);

    // Pin, hide, and launch usage
    CHECK(catalog.TogglePinned(L"wx"));
    CHECK(catalog.PinnedCount() == 1);
    CHECK(catalog.SetHidden(L"steam", true));
    CHECK(catalog.HiddenCount() == 1);
    CHECK(catalog.CategoryCount(kAppCatAll, false) == 2);
    CHECK(catalog.CategoryCount(kAppCatAll, true) == 3);
    // Built-in Games category is empty when hidden apps are excluded
    {
        const auto cats_hidden_off = catalog.Categories(false);
        const bool has_games_off = std::any_of(cats_hidden_off.begin(), cats_hidden_off.end(),
                                               [](const AppDrawerCategory& c) { return c.id == kAppCatGames; });
        CHECK(!has_games_off);

        CHECK(catalog.SetShowHidden(true));
        const auto cats_hidden_on = catalog.Categories(false);
        const bool has_games_on = std::any_of(cats_hidden_on.begin(), cats_hidden_on.end(),
                                              [](const AppDrawerCategory& c) { return c.id == kAppCatGames; });
        CHECK(has_games_on);
        CHECK(catalog.SetShowHidden(false));
    }

    CHECK(catalog.RecordLaunch(L"vsc", 1790000100));
    CHECK(catalog.RecordLaunch(L"vsc", 1790000200));
    CHECK(catalog.FindItem(L"vsc")->launch_count == 2);
    CHECK(catalog.FindItem(L"vsc")->last_launched_utc == 1790000200);

    // Delete custom category -> vsc automatically falls back to auto_category_id (builtin:dev),
    // and last_category resets to "all"
    CHECK(catalog.SetLastCategory(c1));
    CHECK(catalog.DeleteCustomCategory(c1));
    CHECK(!catalog.FindCategory(c1).has_value());
    CHECK(catalog.FindItem(L"vsc")->category_id == kAppCatDev);
    CHECK(!catalog.FindItem(L"vsc")->has_manual_category);
    CHECK(catalog.State().last_category == kAppCatAll);

    // Next custom category ID must remain monotonic (custom:3, never reusing custom:1)
    const std::string c3 = catalog.CreateCustomCategory(L"工具集");
    CHECK(c3 == "custom:3");
    CHECK(catalog.SetManualCategory(L"wx", kAppCatOffice));
    CHECK(catalog.FindItem(L"wx")->category_id == kAppCatOffice);
    CHECK(catalog.FindItem(L"wx")->has_manual_category);

    // ResetAllCategories clears custom categories & manual overrides, while keeping pins, hidden, and launch stats
    CHECK(catalog.ResetAllCategories());
    CHECK(catalog.State().custom_categories.empty());
    CHECK(catalog.FindItem(L"wx")->category_id == kAppCatSocial);
    CHECK(!catalog.FindItem(L"wx")->has_manual_category);
    CHECK(catalog.FindItem(L"wx")->pinned);
    CHECK(catalog.FindItem(L"steam")->hidden);
    CHECK(catalog.FindItem(L"vsc")->launch_count == 2);
    CHECK(catalog.FindItem(L"vsc")->last_launched_utc == 1790000200);
    // Second reset is a no-op
    CHECK(!catalog.ResetAllCategories());
}

void TestJsonPersistenceAndRecovery() {
    AppDrawerCatalog catalog;
    catalog.SetApps({
        MakeApp(L"C:/Program Files/App/App.exe", L"My App", L"C:\\Program Files\\App\\App.exe"),
        MakeApp(L"wx", L"微信", L"C:\\WeChat.exe"),
    });

    CHECK(catalog.SetSortMode(AppDrawerSortMode::RecentUsed));
    CHECK(catalog.SetViewMode(AppDrawerViewMode::GroupedByAlpha));
    CHECK(catalog.SetShowHidden(true));
    const std::string custom_id = catalog.CreateCustomCategory(L"研发常用");
    CHECK(catalog.SetLastCategory(custom_id));
    CHECK(catalog.SetManualCategory(L"wx", custom_id));
    CHECK(catalog.SetPinned(L"wx", true));
    CHECK(catalog.RecordLaunch(L"wx", 1794001234));
    // Add and then clear a pin so default override is pruned & omitted from JSON
    CHECK(catalog.SetPinned(L"C:\\Program Files\\App\\App.exe", true));
    CHECK(catalog.SetPinned(L"C:\\Program Files\\App\\App.exe", false));

    const std::string json_str = SerializeAppDrawerStateJson(catalog.State());
    CHECK(json_str.find("app.exe") == std::string::npos); // empty/default override omitted!
    CHECK(json_str.find("custom:1") != std::string::npos);

    AppDrawerState loaded;
    std::string err;
    CHECK(DeserializeAppDrawerStateJson(json_str, loaded, &err));
    CHECK(loaded.sort_mode == AppDrawerSortMode::RecentUsed);
    CHECK(loaded.view_mode == AppDrawerViewMode::GroupedByAlpha);
    CHECK(loaded.show_hidden == true);
    CHECK(loaded.last_category == custom_id);
    CHECK(loaded.next_custom_id >= 2);
    CHECK(loaded.custom_categories.size() == 1);
    CHECK(loaded.custom_categories[0].name == L"研发常用");
    CHECK(loaded.overrides.size() == 1);
    CHECK(loaded.overrides.at(L"wx").pinned == true);
    CHECK(loaded.overrides.at(L"wx").manual_category_id == custom_id);
    CHECK(loaded.overrides.at(L"wx").launch_count == 1);
    CHECK(loaded.overrides.at(L"wx").last_launched_utc == 1794001234);

    // Atomic file save & load in temp directory
    wchar_t tmp_dir_buf[MAX_PATH]{};
    const DWORD tmp_len = GetTempPathW(MAX_PATH, tmp_dir_buf);
    CHECK(tmp_len > 0);
    const std::filesystem::path test_dir =
        std::filesystem::path(tmp_dir_buf) / L"pulse_app_drawer_test_tmp";
    std::error_code ec;
    std::filesystem::remove_all(test_dir, ec);
    const std::wstring state_file = (test_dir / L"desktop_app_drawer.json").wstring();

    CHECK(SaveAppDrawerStateFile(state_file, catalog.State()));
    CHECK(std::filesystem::exists(state_file));
    CHECK(!std::filesystem::exists(state_file + L".tmp")); // atomic rename cleaned up tmp

    AppDrawerState file_loaded;
    CHECK(LoadAppDrawerStateFile(state_file, file_loaded));
    CHECK(file_loaded.sort_mode == AppDrawerSortMode::RecentUsed);
    CHECK(file_loaded.custom_categories.size() == 1);
    CHECK(file_loaded.overrides.at(L"wx").launch_count == 1);

    // SetState before SetApps applies persisted overrides cleanly
    AppDrawerCatalog restored;
    restored.SetState(file_loaded);
    restored.SetApps({MakeApp(L"WX", L"微信", L"C:\\WeChat.exe")});
    CHECK(restored.FindItem(L"wx")->pinned);
    CHECK(restored.FindItem(L"wx")->category_id == custom_id);
    CHECK(restored.FindItem(L"wx")->launch_count == 1);

    // Corrupt JSON recovery -> returns false & resets to clean defaults
    {
        std::ofstream bad(state_file, std::ios::binary | std::ios::trunc);
        bad << "{ this is not valid json !!!";
    }
    AppDrawerState recovered;
    recovered.show_hidden = true;
    CHECK(!LoadAppDrawerStateFile(state_file, recovered));
    CHECK(recovered.sort_mode == AppDrawerSortMode::Smart);
    CHECK(recovered.view_mode == AppDrawerViewMode::CategoryTabs);
    CHECK(recovered.show_hidden == false);
    CHECK(recovered.last_category == kAppCatAll);
    CHECK(recovered.custom_categories.empty());
    CHECK(recovered.overrides.empty());

    // Missing file recovery
    AppDrawerState missing_state;
    CHECK(!LoadAppDrawerStateFile((test_dir / L"does_not_exist.json").wstring(), missing_state));
    CHECK(missing_state.sort_mode == AppDrawerSortMode::Smart);

    // Dangling custom category in JSON is sanitized on load; UTF-8 BOM + numeric enums accepted
    {
        const std::string dangling_json =
            "\xEF\xBB\xBF"
            R"({"version":1,"sort_mode":2,"view_mode":1,"last_category":"custom:99","overrides":{"wx":{"category":"custom:99","pinned":true}}})";
        AppDrawerState st;
        CHECK(DeserializeAppDrawerStateJson(dangling_json, st));
        CHECK(st.sort_mode == AppDrawerSortMode::NameDesc);
        CHECK(st.view_mode == AppDrawerViewMode::GroupedByCat);
        CHECK(st.last_category == kAppCatAll);
        CHECK(st.overrides.at(L"wx").manual_category_id.empty());
        CHECK(st.overrides.at(L"wx").pinned == true);
    }

    // DefaultAppDrawerStateFilePath derivation
    const std::wstring derived =
        DefaultAppDrawerStateFilePath(L"C:\\Users\\Test\\AppData\\Local\\Pulse\\desktop_layout_state.json");
    CHECK(derived == L"C:\\Users\\Test\\AppData\\Local\\Pulse\\desktop_app_drawer.json");

    std::filesystem::remove_all(test_dir, ec);
}

void TestNormalizationAndDeduplication() {
    CHECK(NormalizeAppId(L"  \"C:/Program Files/App/App.exe\"  ") == L"c:\\program files\\app\\app.exe");
    CHECK(NormalizeAppId(L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App") == L"microsoft.windowsterminal_8wekyb3d8bbwe!app");

    // Duplicate app_id merges richer metadata instead of duplicating items
    AppDrawerCatalog catalog;
    catalog.SetApps({
        MakeApp(L"C:/Tools/Code.exe", L"VS Code", {}, {}, {}, 100),
        MakeApp(L"c:\\tools\\code.exe", L"VS Code", L"C:\\Tools\\Code.exe", {}, L"Microsoft VS Code", 200),
    });
    CHECK(catalog.TotalCount() == 1);
    const auto item = catalog.FindItem(L"C:/Tools/Code.exe");
    CHECK(item.has_value());
    CHECK(item->raw.target_path == L"C:\\Tools\\Code.exe");
    CHECK(item->raw.start_menu_folder == L"Microsoft VS Code");
    CHECK(item->raw.installed_utc == 200);
    CHECK(item->category_id == kAppCatDev);
}

} // namespace

int main() {
    RunCase("BuiltinCategoriesAndLabels", TestBuiltinCategoriesAndLabels);
    RunCase("PinyinAndAlphaBuckets", TestPinyinAndAlphaBuckets);
    RunCase("SmartAutoClassification", TestSmartAutoClassification);
    RunCase("NoiseFilter", TestNoiseFilter);
    RunCase("SortModesAndViewModes", TestSortModesAndViewModes);
    RunCase("CrossCategorySearchAndFilters", TestCrossCategorySearchAndFilters);
    RunCase("QueryDrawerHomeAndSearch", TestQueryDrawerHomeAndSearch);
    RunCase("CustomCategoriesPinHideReset", TestCustomCategoriesPinHideReset);
    RunCase("JsonPersistenceAndRecovery", TestJsonPersistenceAndRecovery);
    RunCase("NormalizationAndDeduplication", TestNormalizationAndDeduplication);

    std::printf("\nSummary: %d passed, %d failed\n", g_pass_count, g_fail_count);
    return g_fail_count == 0 ? 0 : 1;
}
