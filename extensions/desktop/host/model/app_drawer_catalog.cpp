// app_drawer_catalog.cpp - Android-style App Drawer catalog model implementation.
#include "app_drawer_catalog.h"

#include "../../../../src/common/json_value.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <limits>
#include <unordered_set>

namespace pulse::desktop::model {
namespace {

// ---------------------------------------------------------------------------
// Small String & Unicode Utilities
// ---------------------------------------------------------------------------

constexpr bool IsAsciiUpper(wchar_t ch) noexcept {
    return ch >= L'A' && ch <= L'Z';
}

constexpr bool IsAsciiLower(wchar_t ch) noexcept {
    return ch >= L'a' && ch <= L'z';
}

constexpr bool IsAsciiAlpha(wchar_t ch) noexcept {
    return IsAsciiUpper(ch) || IsAsciiLower(ch);
}

constexpr bool IsAsciiDigit(wchar_t ch) noexcept {
    return ch >= L'0' && ch <= L'9';
}

constexpr bool IsAsciiAlnum(wchar_t ch) noexcept {
    return IsAsciiAlpha(ch) || IsAsciiDigit(ch);
}

constexpr wchar_t ToAsciiLower(wchar_t ch) noexcept {
    return IsAsciiUpper(ch) ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
}

constexpr wchar_t FoldFullwidthAscii(wchar_t ch) noexcept {
    if (ch >= 0xFF21 && ch <= 0xFF3A) return static_cast<wchar_t>(L'A' + (ch - 0xFF21));
    if (ch >= 0xFF41 && ch <= 0xFF5A) return static_cast<wchar_t>(L'a' + (ch - 0xFF41));
    if (ch >= 0xFF10 && ch <= 0xFF19) return static_cast<wchar_t>(L'0' + (ch - 0xFF10));
    return ch;
}

bool IsSpaceChar(wchar_t ch) noexcept {
    return ch <= 0x20 || ch == 0x00A0 || ch == 0x3000 || std::iswspace(ch) != 0;
}

std::wstring TrimWide(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && IsSpaceChar(sv[start])) ++start;
    size_t end = sv.size();
    while (end > start && IsSpaceChar(sv[end - 1])) --end;
    return std::wstring(sv.substr(start, end - start));
}

std::wstring SanitizeCategoryName(std::wstring_view raw) {
    std::wstring cleaned;
    cleaned.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch < 0x20 || ch == 0x7F) {
            cleaned.push_back(L' ');
        } else {
            cleaned.push_back(ch);
        }
    }
    std::wstring trimmed = TrimWide(cleaned);
    constexpr size_t kMaxCategoryNameChars = 48;
    if (trimmed.size() > kMaxCategoryNameChars) {
        trimmed.resize(kMaxCategoryNameChars);
        trimmed = TrimWide(trimmed);
    }
    return trimmed;
}

std::wstring LowerWide(std::wstring_view sv) {
    if (sv.empty()) return {};
    bool all_ascii = true;
    for (wchar_t ch : sv) {
        if (ch > 0x7F) {
            all_ascii = false;
            break;
        }
    }
    if (all_ascii) {
        std::wstring out;
        out.reserve(sv.size());
        for (wchar_t ch : sv) out.push_back(ToAsciiLower(ch));
        return out;
    }

    const int src_len = static_cast<int>(sv.size());
    const int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                                     sv.data(), src_len, nullptr, 0,
                                     nullptr, nullptr, 0);
    if (needed <= 0) {
        std::wstring fallback;
        fallback.reserve(sv.size());
        for (wchar_t ch : sv) fallback.push_back(ToAsciiLower(FoldFullwidthAscii(ch)));
        return fallback;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                  sv.data(), src_len, out.data(), needed,
                  nullptr, nullptr, 0);
    for (wchar_t& ch : out) {
        ch = ToAsciiLower(FoldFullwidthAscii(ch));
    }
    return out;
}

std::wstring ExtractFileNameLower(std::wstring_view path) {
    if (path.empty()) return {};
    size_t end = path.size();
    while (end > 0 && (path[end - 1] == L'\\' || path[end - 1] == L'/')) --end;
    const size_t sep = path.find_last_of(L"\\/", end > 0 ? end - 1 : 0);
    const std::wstring_view name = (sep == std::wstring_view::npos)
                                       ? path.substr(0, end)
                                       : path.substr(sep + 1, end - sep - 1);
    return LowerWide(name);
}

std::wstring ExtractStemLower(std::wstring_view path) {
    std::wstring fn = ExtractFileNameLower(path);
    const size_t dot = fn.rfind(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        fn.resize(dot);
    }
    return fn;
}

std::wstring ExtractExtensionLower(std::wstring_view path) {
    const std::wstring fn = ExtractFileNameLower(path);
    const size_t dot = fn.rfind(L'.');
    if (dot == std::wstring::npos) return {};
    return fn.substr(dot);
}

bool ContainsSubstr(std::wstring_view haystack, std::wstring_view needle) noexcept {
    return !needle.empty() && haystack.find(needle) != std::wstring_view::npos;
}

// ASCII word-boundary match: prevents "ide" matching "video", "git" matching "digital", etc.
bool ContainsAsciiToken(std::wstring_view haystack, std::wstring_view token) noexcept {
    if (token.empty() || haystack.size() < token.size()) return false;
    size_t pos = 0;
    while ((pos = haystack.find(token, pos)) != std::wstring_view::npos) {
        const bool left_ok = (pos == 0) || !IsAsciiAlnum(haystack[pos - 1]);
        const size_t after = pos + token.size();
        const bool right_ok = (after >= haystack.size()) || !IsAsciiAlnum(haystack[after]);
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

bool StartsWithAscii(std::wstring_view s, std::wstring_view prefix) noexcept {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

// ---------------------------------------------------------------------------
// GB2312 Level-1 Pinyin Boundary Table + Level-2 / App Exception Table
// ---------------------------------------------------------------------------

struct Gb2312PinyinBound {
    uint16_t code;
    wchar_t initial;
};

// Exact 23 GB2312 Level-1 Hanzi boundary code points (big-endian (lead<<8)|trail).
constexpr std::array<Gb2312PinyinBound, 23> kGb2312Level1Bounds = {{
    {0xB0A1, L'a'}, {0xB0C5, L'b'}, {0xB2C1, L'c'}, {0xB4EE, L'd'},
    {0xB6EA, L'e'}, {0xB7A2, L'f'}, {0xB8C1, L'g'}, {0xB9FE, L'h'},
    {0xBBF7, L'j'}, {0xBFA6, L'k'}, {0xC0AC, L'l'}, {0xC2E8, L'm'},
    {0xC4C3, L'n'}, {0xC5B6, L'o'}, {0xC5BE, L'p'}, {0xC6DA, L'q'},
    {0xC8BB, L'r'}, {0xC8F6, L's'}, {0xCBFA, L't'}, {0xCDDA, L'w'},
    {0xCEF4, L'x'}, {0xD1B9, L'y'}, {0xD4D1, L'z'},
}};

struct PinyinException {
    wchar_t ch;
    wchar_t initial;
};

// Explicit map for common Level-2 Hanzi, Traditional Chinese UI/app characters,
// and frequently used software brand characters (sorted strictly by Unicode code point
// at startup via static helper or constexpr check).
constexpr PinyinException kRawPinyinExceptions[] = {
    // Explicit app/brand Level-2 & common Hanzi
    {L'哔', L'b'}, {L'哩', L'l'}, {L'腾', L't'}, {L'讯', L'x'},
    {L'钉', L'd'}, {L'飞', L'f'}, {L'剪', L'j'}, {L'映', L'y'},
    {L'酷', L'k'}, {L'狗', L'g'}, {L'搜', L's'}, {L'咪', L'm'},
    {L'咕', L'g'}, {L'炫', L'x'}, {L'迅', L'x'}, {L'雷', L'l'},
    {L'魅', L'm'}, {L'拼', L'p'}, {L'抖', L'd'}, {L'快', L'k'},
    {L'微', L'w'}, {L'网', L'w'}, {L'易', L'y'}, {L'云', L'y'},
    {L'虎', L'h'}, {L'牙', L'y'}, {L'斗', L'd'}, {L'鱼', L'y'},
    {L'知', L'z'}, {L'乎', L'h'}, {L'小', L'x'}, {L'红', L'h'},
    {L'书', L's'}, {L'淘', L't'}, {L'宝', L'b'}, {L'京', L'j'},
    {L'东', L'd'}, {L'支', L'z'}, {L'付', L'f'},
    // Level-2 software / OS / brand / game Hanzi verified outside GB2312 Level-1
    {L'浏', L'l'}, {L'昕', L'x'}, {L'喵', L'm'}, {L'穹', L'q'},
    {L'睿', L'r'}, {L'逍', L'x'}, {L'彗', L'h'}, {L'猬', L'w'},
    {L'咚', L'd'}, {L'啰', L'l'}, {L'晖', L'h'}, {L'遨', L'a'},
    {L'弈', L'y'}, {L'岚', L'l'}, {L'骁', L'x'}, {L'鲲', L'k'},
    {L'麒', L'q'}, {L'麟', L'l'}, {L'皓', L'h'}, {L'昊', L'h'},
    {L'晟', L's'}, {L'昱', L'y'}, {L'曦', L'x'}, {L'曜', L'y'},
    {L'炜', L'w'}, {L'煜', L'y'}, {L'烨', L'y'}, {L'喆', L'z'},
    {L'淼', L'm'}, {L'鑫', L'x'}, {L'焱', L'y'}, {L'垚', L'y'},
    {L'茗', L'm'}, {L'莓', L'm'}, {L'梓', L'z'}, {L'桦', L'h'},
    {L'楠', L'n'}, {L'榕', L'r'}, {L'芙', L'f'}, {L'茉', L'm'},
    {L'薇', L'w'}, {L'栀', L'z'}, {L'薰', L'x'}, {L'鹦', L'y'},
    {L'鹉', L'w'}, {L'隼', L's'}, {L'鹄', L'h'}, {L'莺', L'y'},
    {L'鹭', L'l'}, {L'鸾', L'l'}, {L'蛟', L'j'}, {L'蟒', L'm'},
    {L'蜥', L'x'}, {L'蜴', L'y'}, {L'蜻', L'q'}, {L'蜓', L't'},
    {L'蛎', L'l'}, {L'琥', L'h'}, {L'珀', L'p'}, {L'瑙', L'n'},
    {L'翡', L'f'}, {L'璀', L'c'}, {L'璨', L'c'}, {L'瑾', L'j'},
    {L'瑜', L'y'}, {L'璇', L'x'}, {L'玑', L'j'}, {L'璞', L'p'},
    {L'玺', L'x'}, {L'璧', L'b'}, {L'咔', L'k'}, {L'哒', L'd'},
    {L'嘀', L'd'}, {L'嗒', L'd'}, {L'啵', L'b'}, {L'嘟', L'd'},
    {L'噜', L'l'}, {L'叽', L'j'}, {L'呱', L'g'}, {L'咩', L'm'},
    {L'哞', L'm'}, {L'嗷', L'a'}, {L'唳', L'l'}, {L'啾', L'j'},
    {L'啁', L'z'}, {L'啭', L'z'}, {L'嘤', L'y'}, {L'呓', L'y'},
    {L'喃', L'n'}, {L'啧', L'z'}, {L'咂', L'z'}, {L'啐', L'c'},
    {L'啖', L'd'}, {L'呃', L'e'}, {L'嗝', L'g'}, {L'鼾', L'h'},
    {L'唏', L'x'}, {L'嗨', L'h'}, {L'嗯', L'e'}, {L'喔', L'o'},
    {L'噢', L'o'}, {L'咦', L'y'}, {L'呗', L'b'}, {L'咧', L'l'},
    {L'喽', L'l'}, {L'噻', L's'}, {L'呦', L'y'}, {L'唠', L'l'},
    {L'叨', L'd'}, {L'囔', L'n'}, {L'吖', L'a'},
    // Common Traditional Chinese software & system characters
    {L'騰', L't'}, {L'應', L'y'}, {L'瀏', L'l'}, {L'檔', L'd'},
    {L'樂', L'l'}, {L'遊', L'y'}, {L'戲', L'x'}, {L'開', L'k'},
    {L'發', L'f'}, {L'辦', L'b'}, {L'機', L'j'}, {L'畫', L'h'},
    {L'圖', L't'}, {L'軟', L'r'}, {L'體', L't'}, {L'資', L'z'},
    {L'夾', L'j'}, {L'網', L'w'}, {L'電', L'd'}, {L'腦', L'n'},
    {L'設', L's'}, {L'計', L'j'}, {L'視', L's'}, {L'訊', L'x'},
    {L'記', L'j'}, {L'終', L'z'}, {L'統', L't'}, {L'覽', L'l'},
    {L'書', L's'}, {L'飛', L'f'}, {L'雲', L'y'}, {L'極', L'j'},
    {L'點', L'd'}, {L'萬', L'w'}, {L'興', L'x'}, {L'廣', L'g'},
    {L'聯', L'l'}, {L'達', L'd'}, {L'華', L'h'}, {L'為', L'w'},
    {L'東', L'd'}, {L'寶', L'b'}, {L'紅', L'h'}, {L'藍', L'l'},
    {L'綠', L'l'}, {L'無', L'w'}, {L'絕', L'j'}, {L'區', L'q'},
    {L'鐵', L't'}, {L'鳴', L'm'}, {L'壞', L'h'}, {L'壓', L'y'},
    {L'縮', L's'}, {L'驅', L'q'}, {L'動', L'd'}, {L'錄', L'l'},
    {L'轉', L'z'}, {L'換', L'h'}, {L'掃', L's'}, {L'傳', L'c'},
    {L'輸', L's'}, {L'載', L'z'}, {L'測', L'c'}, {L'監', L'j'},
    {L'備', L'b'}, {L'還', L'h'}, {L'虛', L'x'}, {L'擬', L'n'},
    {L'遠', L'y'}, {L'讀', L'd'}, {L'寫', L'x'}, {L'編', L'b'},
    {L'輯', L'j'}, {L'譯', L'y'}, {L'詞', L'c'}, {L'語', L'y'},
    {L'聽', L't'}, {L'劇', L'j'}, {L'購', L'g'}, {L'銀', L'y'},
    {L'財', L'c'}, {L'務', L'w'}, {L'稅', L's'}, {L'預', L'y'},
    {L'約', L'y'}, {L'導', L'd'}, {L'買', L'm'}, {L'賣', L'm'},
};

const std::vector<PinyinException>& SortedPinyinExceptions() {
    static const std::vector<PinyinException> table = [] {
        std::vector<PinyinException> v(std::begin(kRawPinyinExceptions),
                                       std::end(kRawPinyinExceptions));
        std::sort(v.begin(), v.end(), [](const PinyinException& a, const PinyinException& b) {
            return a.ch < b.ch;
        });
        v.erase(std::unique(v.begin(), v.end(), [](const PinyinException& a, const PinyinException& b) {
            return a.ch == b.ch;
        }), v.end());
        return v;
    }();
    return table;
}

wchar_t LookupPinyinException(wchar_t ch) noexcept {
    const auto& tbl = SortedPinyinExceptions();
    const auto it = std::lower_bound(tbl.begin(), tbl.end(), ch,
                                     [](const PinyinException& e, wchar_t c) { return e.ch < c; });
    if (it != tbl.end() && it->ch == ch) return it->initial;
    return L'\0';
}

// ---------------------------------------------------------------------------
// Classification Engine Helpers
// ---------------------------------------------------------------------------

enum class CatIdx : size_t {
    System = 0,
    Office = 1,
    Dev = 2,
    Social = 3,
    Media = 4,
    Design = 5,
    Browser = 6,
    Games = 7,
    Other = 8,
};

constexpr std::array<std::string_view, 9> kCatIdByIdx = {
    kAppCatSystem,
    kAppCatOffice,
    kAppCatDev,
    kAppCatSocial,
    kAppCatMedia,
    kAppCatDesign,
    kAppCatBrowser,
    kAppCatGames,
    kAppCatOther,
};

struct ExeRule {
    std::wstring_view stem;
    CatIdx cat;
    int weight;
};

struct KeywordRule {
    std::wstring_view kw;
    CatIdx cat;
    int weight;
    bool ascii_token; // true -> require ASCII word boundaries
};

constexpr ExeRule kExeRules[] = {
    // Social
    {L"wechat", CatIdx::Social, 110},
    {L"weixin", CatIdx::Social, 110},
    {L"wxwork", CatIdx::Social, 110},
    {L"qq", CatIdx::Social, 100},
    {L"qqnt", CatIdx::Social, 110},
    {L"tim", CatIdx::Social, 100},
    {L"dingtalk", CatIdx::Social, 110},
    {L"dingtalklauncher", CatIdx::Social, 110},
    {L"feishu", CatIdx::Social, 110},
    {L"lark", CatIdx::Social, 105},
    {L"telegram", CatIdx::Social, 110},
    {L"discord", CatIdx::Social, 110},
    {L"slack", CatIdx::Social, 110},
    {L"ms-teams", CatIdx::Social, 110},
    {L"teams", CatIdx::Social, 105},
    {L"zoom", CatIdx::Social, 105},
    {L"wemeetapp", CatIdx::Social, 110},
    {L"wemeet", CatIdx::Social, 110},
    {L"whatsapp", CatIdx::Social, 110},
    {L"signal", CatIdx::Social, 105},
    {L"skype", CatIdx::Social, 110},
    {L"kook", CatIdx::Social, 105},
    {L"aliim", CatIdx::Social, 105},
    {L"aliworkbench", CatIdx::Social, 105},

    // Browser & Network
    {L"msedge", CatIdx::Browser, 115},
    {L"chrome", CatIdx::Browser, 115},
    {L"firefox", CatIdx::Browser, 115},
    {L"brave", CatIdx::Browser, 115},
    {L"opera", CatIdx::Browser, 115},
    {L"vivaldi", CatIdx::Browser, 115},
    {L"arc", CatIdx::Browser, 105},
    {L"chromium", CatIdx::Browser, 115},
    {L"qqbrowser", CatIdx::Browser, 120},
    {L"360chrome", CatIdx::Browser, 115},
    {L"360se", CatIdx::Browser, 115},
    {L"sogouexplorer", CatIdx::Browser, 115},
    {L"quark", CatIdx::Browser, 110},
    {L"centbrowser", CatIdx::Browser, 115},
    {L"clash-verge", CatIdx::Browser, 115},
    {L"clash for windows", CatIdx::Browser, 115},
    {L"clash", CatIdx::Browser, 110},
    {L"flclash", CatIdx::Browser, 115},
    {L"clashnyanpasu", CatIdx::Browser, 115},
    {L"v2rayn", CatIdx::Browser, 115},
    {L"nekoray", CatIdx::Browser, 115},
    {L"nekobox", CatIdx::Browser, 115},
    {L"shadowsocks", CatIdx::Browser, 110},
    {L"wireguard", CatIdx::Browser, 110},
    {L"tailscale-ipn", CatIdx::Browser, 110},
    {L"thunder", CatIdx::Browser, 105},
    {L"idman", CatIdx::Browser, 105},
    {L"motrix", CatIdx::Browser, 105},
    {L"qbittorrent", CatIdx::Browser, 105},
    {L"filezilla", CatIdx::Browser, 105},
    {L"baidunetdisk", CatIdx::Browser, 105},
    {L"alidrive", CatIdx::Browser, 105},

    // Dev
    {L"code", CatIdx::Dev, 115},
    {L"code - insiders", CatIdx::Dev, 115},
    {L"devenv", CatIdx::Dev, 120},
    {L"cursor", CatIdx::Dev, 115},
    {L"antigravity", CatIdx::Dev, 115},
    {L"windsurf", CatIdx::Dev, 115},
    {L"trae", CatIdx::Dev, 110},
    {L"zed", CatIdx::Dev, 110},
    {L"sublime_text", CatIdx::Dev, 115},
    {L"notepad++", CatIdx::Dev, 115},
    {L"idea64", CatIdx::Dev, 115},
    {L"idea", CatIdx::Dev, 110},
    {L"pycharm64", CatIdx::Dev, 115},
    {L"pycharm", CatIdx::Dev, 115},
    {L"clion64", CatIdx::Dev, 115},
    {L"clion", CatIdx::Dev, 115},
    {L"goland64", CatIdx::Dev, 115},
    {L"webstorm64", CatIdx::Dev, 115},
    {L"rider64", CatIdx::Dev, 115},
    {L"datagrip64", CatIdx::Dev, 115},
    {L"phpstorm64", CatIdx::Dev, 115},
    {L"rubymine64", CatIdx::Dev, 115},
    {L"jetbrains-toolbox", CatIdx::Dev, 115},
    {L"studio64", CatIdx::Dev, 115},
    {L"wt", CatIdx::Dev, 115},
    {L"windowsterminal", CatIdx::Dev, 115},
    {L"pwsh", CatIdx::Dev, 110},
    {L"powershell", CatIdx::Dev, 110},
    {L"cmd", CatIdx::Dev, 105},
    {L"git-bash", CatIdx::Dev, 115},
    {L"git-cmd", CatIdx::Dev, 115},
    {L"mintty", CatIdx::Dev, 110},
    {L"wezterm-gui", CatIdx::Dev, 115},
    {L"alacritty", CatIdx::Dev, 115},
    {L"tabby", CatIdx::Dev, 110},
    {L"xshell", CatIdx::Dev, 110},
    {L"mobaxterm", CatIdx::Dev, 110},
    {L"putty", CatIdx::Dev, 110},
    {L"finalshell", CatIdx::Dev, 110},
    {L"termius", CatIdx::Dev, 110},
    {L"githubdesktop", CatIdx::Dev, 115},
    {L"sourcetree", CatIdx::Dev, 115},
    {L"gitkraken", CatIdx::Dev, 115},
    {L"python", CatIdx::Dev, 110},
    {L"pythonw", CatIdx::Dev, 110},
    {L"docker desktop", CatIdx::Dev, 115},
    {L"docker", CatIdx::Dev, 110},
    {L"postman", CatIdx::Dev, 115},
    {L"insomnia", CatIdx::Dev, 110},
    {L"apifox", CatIdx::Dev, 115},
    {L"dbeaver", CatIdx::Dev, 115},
    {L"navicat", CatIdx::Dev, 115},
    {L"wireshark", CatIdx::Dev, 110},
    {L"fiddler", CatIdx::Dev, 110},
    {L"cmake-gui", CatIdx::Dev, 115},
    {L"vmware", CatIdx::Dev, 105},
    {L"virtualbox", CatIdx::Dev, 105},
    {L"gvim", CatIdx::Dev, 110},
    {L"nvim-qt", CatIdx::Dev, 110},
    {L"winmergeu", CatIdx::Dev, 110},
    {L"bcompare", CatIdx::Dev, 110},

    // Office
    {L"wps", CatIdx::Office, 115},
    {L"wpsoffice", CatIdx::Office, 115},
    {L"ksolaunch", CatIdx::Office, 115},
    {L"et", CatIdx::Office, 95},
    {L"wpp", CatIdx::Office, 100},
    {L"winword", CatIdx::Office, 115},
    {L"excel", CatIdx::Office, 115},
    {L"powerpnt", CatIdx::Office, 115},
    {L"onenote", CatIdx::Office, 115},
    {L"outlook", CatIdx::Office, 110},
    {L"olk", CatIdx::Office, 110},
    {L"visio", CatIdx::Office, 115},
    {L"winproj", CatIdx::Office, 110},
    {L"mspub", CatIdx::Office, 110},
    {L"msaccess", CatIdx::Office, 110},
    {L"soffice", CatIdx::Office, 115},
    {L"notion", CatIdx::Office, 115},
    {L"obsidian", CatIdx::Office, 115},
    {L"typora", CatIdx::Office, 115},
    {L"logseq", CatIdx::Office, 115},
    {L"xmind", CatIdx::Office, 115},
    {L"acrobat", CatIdx::Office, 115},
    {L"acrord32", CatIdx::Office, 115},
    {L"foxitpdfreader", CatIdx::Office, 115},
    {L"foxitreader", CatIdx::Office, 115},
    {L"sumatrapdf", CatIdx::Office, 115},
    {L"acad", CatIdx::Office, 115},
    {L"cadreader", CatIdx::Office, 115},
    {L"zwcad", CatIdx::Office, 115},
    {L"gcad", CatIdx::Office, 115},
    {L"notepad", CatIdx::Office, 105},
    {L"thunderbird", CatIdx::Office, 110},
    {L"foxmail", CatIdx::Office, 110},
    {L"yuque", CatIdx::Office, 110},
    {L"youdaodict", CatIdx::Office, 105},
    {L"deepl", CatIdx::Office, 105},
    {L"calibre", CatIdx::Office, 105},
    {L"ticktick", CatIdx::Office, 110},

    // Design
    {L"photoshop", CatIdx::Design, 120},
    {L"illustrator", CatIdx::Design, 120},
    {L"indesign", CatIdx::Design, 120},
    {L"adobe premiere pro", CatIdx::Design, 120},
    {L"afterfx", CatIdx::Design, 120},
    {L"lightroom", CatIdx::Design, 120},
    {L"figma", CatIdx::Design, 120},
    {L"blender", CatIdx::Design, 120},
    {L"snipaste", CatIdx::Design, 120},
    {L"pixpin", CatIdx::Design, 115},
    {L"sharex", CatIdx::Design, 110},
    {L"jianyingpro", CatIdx::Design, 120},
    {L"capcut", CatIdx::Design, 120},
    {L"resolve", CatIdx::Design, 115},
    {L"krita", CatIdx::Design, 115},
    {L"gimp-2.10", CatIdx::Design, 115},
    {L"gimp", CatIdx::Design, 115},
    {L"inkscape", CatIdx::Design, 115},
    {L"mspaint", CatIdx::Design, 115},
    {L"paintdotnet", CatIdx::Design, 115},
    {L"cinema 4d", CatIdx::Design, 115},
    {L"maya", CatIdx::Design, 115},
    {L"3dsmax", CatIdx::Design, 115},
    {L"unity", CatIdx::Design, 110},
    {L"unrealengine", CatIdx::Design, 110},
    {L"eagle", CatIdx::Design, 110},
    {L"pureref", CatIdx::Design, 110},
    {L"canva", CatIdx::Design, 115},
    {L"pixso", CatIdx::Design, 115},
    {L"mastergo", CatIdx::Design, 115},
    {L"bcut", CatIdx::Design, 115},

    // Media
    {L"bilibili", CatIdx::Media, 120},
    {L"cloudmusic", CatIdx::Media, 120},
    {L"qqmusic", CatIdx::Media, 125},
    {L"kugou", CatIdx::Media, 120},
    {L"kwmusic", CatIdx::Media, 120},
    {L"potplayermini64", CatIdx::Media, 120},
    {L"potplayermini", CatIdx::Media, 120},
    {L"potplayer", CatIdx::Media, 120},
    {L"vlc", CatIdx::Media, 120},
    {L"mpv", CatIdx::Media, 115},
    {L"mpc-hc64", CatIdx::Media, 115},
    {L"mpc-be64", CatIdx::Media, 115},
    {L"obs64", CatIdx::Media, 120},
    {L"obs32", CatIdx::Media, 120},
    {L"obs", CatIdx::Media, 115},
    {L"spotify", CatIdx::Media, 120},
    {L"foobar2000", CatIdx::Media, 115},
    {L"aimp", CatIdx::Media, 115},
    {L"musicbee", CatIdx::Media, 115},
    {L"audacity", CatIdx::Media, 115},
    {L"qqlive", CatIdx::Media, 120},
    {L"qyclient", CatIdx::Media, 115},
    {L"youkumediacenter", CatIdx::Media, 115},
    {L"douyin", CatIdx::Media, 115},
    {L"soda", CatIdx::Media, 105},
    {L"itunes", CatIdx::Media, 115},
    {L"handbrake", CatIdx::Media, 110},
    {L"formatfactory", CatIdx::Media, 110},
    {L"bandicam", CatIdx::Media, 110},
    {L"imageglass", CatIdx::Media, 110},
    {L"honeyview", CatIdx::Media, 110},

    // Games
    {L"steam", CatIdx::Games, 120},
    {L"epicgameslauncher", CatIdx::Games, 120},
    {L"wegame", CatIdx::Games, 120},
    {L"tgp_daemon", CatIdx::Games, 115},
    {L"battle.net", CatIdx::Games, 120},
    {L"battle.net launcher", CatIdx::Games, 120},
    {L"eadesktop", CatIdx::Games, 115},
    {L"upc", CatIdx::Games, 110},
    {L"galaxyclient", CatIdx::Games, 115},
    {L"riotclientservices", CatIdx::Games, 120},
    {L"playnite.desktopapp", CatIdx::Games, 115},
    {L"yuanshen", CatIdx::Games, 120},
    {L"genshinimpact", CatIdx::Games, 120},
    {L"starrail", CatIdx::Games, 120},
    {L"zenlesszonezero", CatIdx::Games, 120},
    {L"hyp", CatIdx::Games, 110},
    {L"minecraftlauncher", CatIdx::Games, 120},
    {L"minecraft", CatIdx::Games, 120},
    {L"robloxplayerbeta", CatIdx::Games, 120},
    {L"retroarch", CatIdx::Games, 115},
    {L"dnplayer", CatIdx::Games, 115},
    {L"mumuplayer", CatIdx::Games, 115},
    {L"uu", CatIdx::Games, 105},

    // System
    {L"powertoys", CatIdx::System, 120},
    {L"7zfm", CatIdx::System, 120},
    {L"winrar", CatIdx::System, 115},
    {L"bandizip", CatIdx::System, 120},
    {L"peazip", CatIdx::System, 115},
    {L"nanazip", CatIdx::System, 115},
    {L"everything", CatIdx::System, 120},
    {L"listary", CatIdx::System, 115},
    {L"utools", CatIdx::System, 110},
    {L"geek", CatIdx::System, 120},
    {L"geek64", CatIdx::System, 120},
    {L"bcuninstaller", CatIdx::System, 115},
    {L"hibituninstaller", CatIdx::System, 115},
    {L"revouninstaller", CatIdx::System, 115},
    {L"control", CatIdx::System, 120},
    {L"taskmgr", CatIdx::System, 120},
    {L"regedit", CatIdx::System, 120},
    {L"explorer", CatIdx::System, 115},
    {L"pulse", CatIdx::System, 115},
    {L"mstsc", CatIdx::System, 115},
    {L"calc", CatIdx::System, 115},
    {L"snippingtool", CatIdx::System, 115},
    {L"msconfig", CatIdx::System, 115},
    {L"perfmon", CatIdx::System, 115},
    {L"resmon", CatIdx::System, 115},
    {L"dxdiag", CatIdx::System, 115},
    {L"dism++x64", CatIdx::System, 115},
    {L"dism++", CatIdx::System, 115},
    {L"wiztree64", CatIdx::System, 115},
    {L"wiztree", CatIdx::System, 115},
    {L"spacesniffer", CatIdx::System, 115},
    {L"rufus", CatIdx::System, 115},
    {L"diskgenius", CatIdx::System, 115},
    {L"cpuz", CatIdx::System, 115},
    {L"gpuz", CatIdx::System, 115},
    {L"hwinfo64", CatIdx::System, 115},
    {L"aida64", CatIdx::System, 115},
    {L"msiafterburner", CatIdx::System, 115},
    {L"crystaldiskinfo", CatIdx::System, 115},
    {L"crystaldiskmark", CatIdx::System, 115},
    {L"todesk", CatIdx::System, 110},
    {L"sunloginclient", CatIdx::System, 110},
    {L"anydesk", CatIdx::System, 110},
    {L"rustdesk", CatIdx::System, 110},
    {L"teamviewer", CatIdx::System, 110},
    {L"bitwarden", CatIdx::System, 110},
    {L"keepass", CatIdx::System, 110},
    {L"keepassxc", CatIdx::System, 110},
    {L"1password", CatIdx::System, 110},
    {L"hrtray", CatIdx::System, 115},
    {L"sysdiag", CatIdx::System, 115},
    {L"translucenttb", CatIdx::System, 110},
    {L"trafficmonitor", CatIdx::System, 110},
    {L"eartrumpet", CatIdx::System, 110},
};

constexpr KeywordRule kAumidRules[] = {
    // System UWP
    {L"windows.immersivecontrolpanel", CatIdx::System, 115, false},
    {L"microsoft.windowscalculator", CatIdx::System, 110, false},
    {L"microsoft.windowsstore", CatIdx::System, 105, false},
    {L"microsoft.windowsalarms", CatIdx::System, 105, false},
    {L"microsoft.bingweather", CatIdx::System, 100, false},
    {L"microsoft.screensketch", CatIdx::System, 105, false},
    {L"microsoft.sechealthui", CatIdx::System, 110, false},
    {L"microsoft.yourphone", CatIdx::System, 100, false},
    {L"microsoft.quickassist", CatIdx::System, 105, false},
    {L"microsoft.powertoys", CatIdx::System, 115, false},
    {L"file-type-association.eartrumpet", CatIdx::System, 105, false},
    {L"eartrumpet", CatIdx::System, 105, false},
    {L"nanazip", CatIdx::System, 110, false},
    {L"microsoft.windows.explorer", CatIdx::System, 110, false},
    {L"microsoft.windows.controlpanel", CatIdx::System, 115, false},
    // Dev UWP
    {L"microsoft.windowsterminal", CatIdx::Dev, 115, false},
    {L"canonicalgroup", CatIdx::Dev, 105, false},
    {L"thedebianproject", CatIdx::Dev, 105, false},
    {L"pythonsoftwarefoundation", CatIdx::Dev, 110, false},
    {L"microsoft.visualstudio", CatIdx::Dev, 115, false},
    {L"microsoft.vscode", CatIdx::Dev, 115, false},
    // Office UWP
    {L"microsoft.windowsnotepad", CatIdx::Office, 105, false},
    {L"microsoft.microsoftstickynotes", CatIdx::Office, 105, false},
    {L"microsoft.office", CatIdx::Office, 110, false},
    {L"microsoft.outlookforwindows", CatIdx::Office, 105, false},
    {L"microsoft.todos", CatIdx::Office, 105, false},
    {L"microsoft.windowscommunicationsapps", CatIdx::Office, 100, false},
    {L"microsoft.whiteboard", CatIdx::Office, 105, false},
    // Design UWP
    {L"microsoft.paint", CatIdx::Design, 110, false},
    {L"microsoft.mspaint", CatIdx::Design, 110, false},
    {L"clipchamp", CatIdx::Design, 110, false},
    // Media UWP
    {L"microsoft.windows.photos", CatIdx::Media, 110, false},
    {L"microsoft.zunevideo", CatIdx::Media, 110, false},
    {L"microsoft.zunemusic", CatIdx::Media, 110, false},
    {L"microsoft.windowscamera", CatIdx::Media, 105, false},
    {L"microsoft.windowssoundrecorder", CatIdx::Media, 105, false},
    {L"spotifyab.spotifymusic", CatIdx::Media, 115, false},
    {L"appleinc.applemusic", CatIdx::Media, 115, false},
    {L"appleinc.appletv", CatIdx::Media, 115, false},
    {L"bilibili", CatIdx::Media, 110, false},
    {L"netflix", CatIdx::Media, 110, false},
    // Social UWP
    {L"whatsapp", CatIdx::Social, 110, false},
    {L"telegram", CatIdx::Social, 110, false},
    {L"msteams", CatIdx::Social, 110, false},
    {L"microsoftteams", CatIdx::Social, 110, false},
    {L"wechat", CatIdx::Social, 110, false},
    {L"tencent.qq", CatIdx::Social, 100, false},
    // Browser UWP
    {L"microsoft.microsoftedge", CatIdx::Browser, 115, false},
    {L"mozilla.firefox", CatIdx::Browser, 115, false},
    // Games UWP
    {L"microsoft.gamingapp", CatIdx::Games, 115, false},
    {L"microsoft.xbox", CatIdx::Games, 110, false},
    {L"microsoft.microsoftsolitairecollection", CatIdx::Games, 110, false},
    {L"microsoft.minecraftuwp", CatIdx::Games, 115, false},
};

constexpr KeywordRule kFolderRules[] = {
    {L"jetbrains", CatIdx::Dev, 65, false},
    {L"visual studio", CatIdx::Dev, 65, false},
    {L"python", CatIdx::Dev, 60, true},
    {L"git", CatIdx::Dev, 60, true},
    {L"docker", CatIdx::Dev, 60, true},
    {L"node.js", CatIdx::Dev, 60, false},
    {L"nodejs", CatIdx::Dev, 60, false},
    {L"anaconda", CatIdx::Dev, 60, false},
    {L"cmake", CatIdx::Dev, 60, true},
    {L"mingw", CatIdx::Dev, 60, false},
    {L"msys2", CatIdx::Dev, 60, false},
    {L"android studio", CatIdx::Dev, 65, false},
    {L"开发", CatIdx::Dev, 55, false},

    {L"microsoft office", CatIdx::Office, 65, false},
    {L"wps office", CatIdx::Office, 65, false},
    {L"libreoffice", CatIdx::Office, 65, false},
    {L"onlyoffice", CatIdx::Office, 65, false},
    {L"autodesk", CatIdx::Office, 60, false},
    {L"foxit", CatIdx::Office, 55, false},
    {L"办公", CatIdx::Office, 55, false},

    {L"adobe", CatIdx::Design, 50, false},
    {L"blender", CatIdx::Design, 60, false},
    {L"figma", CatIdx::Design, 60, false},
    {L"blackmagic design", CatIdx::Design, 60, false},
    {L"maxon", CatIdx::Design, 60, false},
    {L"设计", CatIdx::Design, 50, false},

    {L"steam", CatIdx::Games, 65, true},
    {L"epic games", CatIdx::Games, 65, false},
    {L"wegame", CatIdx::Games, 65, false},
    {L"battle.net", CatIdx::Games, 65, false},
    {L"blizzard", CatIdx::Games, 65, false},
    {L"ubisoft", CatIdx::Games, 65, false},
    {L"electronic arts", CatIdx::Games, 60, false},
    {L"riot games", CatIdx::Games, 65, false},
    {L"gog.com", CatIdx::Games, 60, false},
    {L"games", CatIdx::Games, 55, true},
    {L"游戏", CatIdx::Games, 60, false},

    {L"windows system", CatIdx::System, 60, false},
    {L"windows administrative tools", CatIdx::System, 65, false},
    {L"windows tools", CatIdx::System, 60, false},
    {L"administrative tools", CatIdx::System, 60, false},
    {L"system tools", CatIdx::System, 60, false},
    {L"windows accessories", CatIdx::System, 45, false},
    {L"windows ease of access", CatIdx::System, 55, false},
    {L"windows 附件", CatIdx::System, 45, false},
    {L"windows 系统", CatIdx::System, 60, false},
    {L"windows 管理工具", CatIdx::System, 65, false},
    {L"系统工具", CatIdx::System, 60, false},
    {L"7-zip", CatIdx::System, 60, false},
    {L"powertoys", CatIdx::System, 60, false},
    {L"sysinternals", CatIdx::System, 55, false},

    {L"videolan", CatIdx::Media, 60, false},
    {L"obs studio", CatIdx::Media, 65, false},
    {L"potplayer", CatIdx::Media, 65, false},
    {L"影音", CatIdx::Media, 55, false},

    {L"tencent", CatIdx::Social, 15, false}, // weak hint; overridden by 腾讯视频/文档/QQ音乐
};

constexpr KeywordRule kNameRules[] = {
    // High-specificity compound rules (disambiguate multi-product brands first!)
    {L"qq音乐", CatIdx::Media, 95, false},
    {L"qq music", CatIdx::Media, 95, false},
    {L"qq浏览器", CatIdx::Browser, 95, false},
    {L"qq browser", CatIdx::Browser, 95, false},
    {L"qq影音", CatIdx::Media, 95, false},
    {L"腾讯视频", CatIdx::Media, 95, false},
    {L"腾讯文档", CatIdx::Office, 95, false},
    {L"腾讯会议", CatIdx::Social, 95, false},
    {L"腾讯qq", CatIdx::Social, 95, false},
    {L"微信读书", CatIdx::Office, 90, false},
    {L"微信输入法", CatIdx::System, 95, false},
    {L"企业微信", CatIdx::Social, 95, false},
    {L"geek uninstaller", CatIdx::System, 95, false},
    {L"revo uninstaller", CatIdx::System, 95, false},
    {L"hibit uninstaller", CatIdx::System, 95, false},
    {L"bulk crap uninstaller", CatIdx::System, 95, false},
    {L"adobe acrobat", CatIdx::Office, 95, false},
    {L"adobe reader", CatIdx::Office, 95, false},
    {L"cad快速看图", CatIdx::Office, 95, false},
    {L"cadreader", CatIdx::Office, 95, false},
    {L"autocad", CatIdx::Office, 95, false},
    {L"microsoft edge", CatIdx::Browser, 95, false},
    {L"google chrome", CatIdx::Browser, 95, false},
    {L"mozilla firefox", CatIdx::Browser, 95, false},
    {L"visual studio code", CatIdx::Dev, 95, false},
    {L"vs code", CatIdx::Dev, 95, false},
    {L"vscode", CatIdx::Dev, 95, false},
    {L"visual studio", CatIdx::Dev, 90, false},
    {L"windows terminal", CatIdx::Dev, 95, false},
    {L"android studio", CatIdx::Dev, 95, false},
    {L"obs studio", CatIdx::Media, 95, false},
    {L"网易云音乐", CatIdx::Media, 95, false},
    {L"酷狗音乐", CatIdx::Media, 95, false},
    {L"酷我音乐", CatIdx::Media, 95, false},
    {L"咪咕音乐", CatIdx::Media, 95, false},
    {L"汽水音乐", CatIdx::Media, 95, false},
    {L"哔哩哔哩", CatIdx::Media, 95, false},
    {L"bilibili", CatIdx::Media, 95, false},
    {L"剪映", CatIdx::Design, 95, false},
    {L"万兴喵影", CatIdx::Design, 95, false},
    {L"必剪", CatIdx::Design, 90, false},
    {L"美图秀秀", CatIdx::Design, 90, false},
    {L"nvidia control panel", CatIdx::System, 90, false},
    {L"nvidia 控制面板", CatIdx::System, 90, false},
    {L"control panel", CatIdx::System, 90, false},
    {L"控制面板", CatIdx::System, 90, false},
    {L"任务管理器", CatIdx::System, 90, false},
    {L"task manager", CatIdx::System, 90, false},
    {L"文件资源管理器", CatIdx::System, 90, false},
    {L"file explorer", CatIdx::System, 90, false},
    {L"远程桌面", CatIdx::System, 85, false},
    {L"remote desktop", CatIdx::System, 85, false},
    {L"截图工具", CatIdx::System, 85, false},
    {L"snipping tool", CatIdx::System, 85, false},
    {L"windows 安全中心", CatIdx::System, 90, false},
    {L"windows security", CatIdx::System, 90, false},
    {L"microsoft store", CatIdx::System, 85, false},
    {L"应用商店", CatIdx::System, 85, false},
    {L"epic games", CatIdx::Games, 95, false},
    {L"battle.net", CatIdx::Games, 95, false},
    {L"战网", CatIdx::Games, 95, false},
    {L"league of legends", CatIdx::Games, 95, false},
    {L"英雄联盟", CatIdx::Games, 95, false},
    {L"无畏契约", CatIdx::Games, 95, false},
    {L"星穹铁道", CatIdx::Games, 95, false},
    {L"绝区零", CatIdx::Games, 95, false},
    {L"黑神话", CatIdx::Games, 95, false},

    // Social
    {L"微信", CatIdx::Social, 75, false},
    {L"wechat", CatIdx::Social, 80, false},
    {L"weixin", CatIdx::Social, 80, false},
    {L"qq", CatIdx::Social, 60, true},
    {L"tim", CatIdx::Social, 60, true},
    {L"钉钉", CatIdx::Social, 85, false},
    {L"dingtalk", CatIdx::Social, 85, false},
    {L"飞书", CatIdx::Social, 85, false},
    {L"feishu", CatIdx::Social, 85, false},
    {L"lark", CatIdx::Social, 75, true},
    {L"telegram", CatIdx::Social, 85, false},
    {L"discord", CatIdx::Social, 85, false},
    {L"slack", CatIdx::Social, 85, true},
    {L"teams", CatIdx::Social, 75, true},
    {L"zoom", CatIdx::Social, 75, true},
    {L"whatsapp", CatIdx::Social, 85, false},
    {L"skype", CatIdx::Social, 80, false},
    {L"signal", CatIdx::Social, 70, true},
    {L"阿里旺旺", CatIdx::Social, 80, false},
    {L"千牛", CatIdx::Social, 75, false},
    {L"小红书", CatIdx::Social, 75, false},
    {L"知乎", CatIdx::Social, 70, false},
    {L"kook", CatIdx::Social, 75, true},
    {L"开黑啦", CatIdx::Social, 75, false},
    {L"会议", CatIdx::Social, 45, false},

    // Browser & Network
    {L"浏览器", CatIdx::Browser, 80, false},
    {L"browser", CatIdx::Browser, 75, true},
    {L"chrome", CatIdx::Browser, 80, true},
    {L"chromium", CatIdx::Browser, 80, false},
    {L"edge", CatIdx::Browser, 70, true},
    {L"firefox", CatIdx::Browser, 85, false},
    {L"火狐", CatIdx::Browser, 85, false},
    {L"brave", CatIdx::Browser, 75, true},
    {L"opera", CatIdx::Browser, 75, true},
    {L"vivaldi", CatIdx::Browser, 85, false},
    {L"clash", CatIdx::Browser, 85, true},
    {L"mihomo", CatIdx::Browser, 80, false},
    {L"v2ray", CatIdx::Browser, 85, false},
    {L"shadowsocks", CatIdx::Browser, 85, false},
    {L"nekobox", CatIdx::Browser, 85, false},
    {L"nekoray", CatIdx::Browser, 85, false},
    {L"sing-box", CatIdx::Browser, 85, false},
    {L"wireguard", CatIdx::Browser, 80, false},
    {L"tailscale", CatIdx::Browser, 80, false},
    {L"openvpn", CatIdx::Browser, 80, false},
    {L"zerotier", CatIdx::Browser, 80, false},
    {L"vpn", CatIdx::Browser, 60, true},
    {L"夸克", CatIdx::Browser, 75, false},
    {L"迅雷", CatIdx::Browser, 75, false},
    {L"网盘", CatIdx::Browser, 65, false},
    {L"云盘", CatIdx::Browser, 65, false},
    {L"qbittorrent", CatIdx::Browser, 80, false},
    {L"motrix", CatIdx::Browser, 75, false},
    {L"filezilla", CatIdx::Browser, 80, false},
    {L"winscp", CatIdx::Browser, 75, false},

    // Dev
    {L"cursor", CatIdx::Dev, 85, true},
    {L"antigravity", CatIdx::Dev, 90, false},
    {L"windsurf", CatIdx::Dev, 85, false},
    {L"jetbrains", CatIdx::Dev, 85, false},
    {L"intellij", CatIdx::Dev, 85, false},
    {L"pycharm", CatIdx::Dev, 85, false},
    {L"clion", CatIdx::Dev, 85, false},
    {L"goland", CatIdx::Dev, 85, false},
    {L"webstorm", CatIdx::Dev, 85, false},
    {L"rider", CatIdx::Dev, 75, true},
    {L"datagrip", CatIdx::Dev, 85, false},
    {L"phpstorm", CatIdx::Dev, 85, false},
    {L"rubymine", CatIdx::Dev, 85, false},
    {L"sublime", CatIdx::Dev, 80, false},
    {L"notepad++", CatIdx::Dev, 85, false},
    {L"terminal", CatIdx::Dev, 80, true},
    {L"终端", CatIdx::Dev, 80, false},
    {L"powershell", CatIdx::Dev, 80, false},
    {L"command prompt", CatIdx::Dev, 75, false},
    {L"命令提示符", CatIdx::Dev, 75, false},
    {L"git", CatIdx::Dev, 75, true},
    {L"github", CatIdx::Dev, 80, false},
    {L"sourcetree", CatIdx::Dev, 85, false},
    {L"gitkraken", CatIdx::Dev, 85, false},
    {L"python", CatIdx::Dev, 80, true},
    {L"anaconda", CatIdx::Dev, 80, false},
    {L"jupyter", CatIdx::Dev, 80, false},
    {L"node.js", CatIdx::Dev, 80, false},
    {L"docker", CatIdx::Dev, 85, true},
    {L"podman", CatIdx::Dev, 80, false},
    {L"postman", CatIdx::Dev, 85, false},
    {L"apifox", CatIdx::Dev, 85, false},
    {L"insomnia", CatIdx::Dev, 80, false},
    {L"dbeaver", CatIdx::Dev, 85, false},
    {L"navicat", CatIdx::Dev, 85, false},
    {L"wireshark", CatIdx::Dev, 80, false},
    {L"fiddler", CatIdx::Dev, 80, false},
    {L"cmake", CatIdx::Dev, 80, true},
    {L"wezterm", CatIdx::Dev, 85, false},
    {L"alacritty", CatIdx::Dev, 85, false},
    {L"tabby", CatIdx::Dev, 80, true},
    {L"mobaxterm", CatIdx::Dev, 85, false},
    {L"xshell", CatIdx::Dev, 85, false},
    {L"putty", CatIdx::Dev, 80, true},
    {L"finalshell", CatIdx::Dev, 85, false},
    {L"termius", CatIdx::Dev, 80, false},
    {L"ubuntu", CatIdx::Dev, 75, true},
    {L"debian", CatIdx::Dev, 75, true},
    {L"wsl", CatIdx::Dev, 75, true},
    {L"vmware", CatIdx::Dev, 75, false},
    {L"virtualbox", CatIdx::Dev, 75, false},
    {L"neovim", CatIdx::Dev, 85, false},
    {L"vim", CatIdx::Dev, 75, true},
    {L"emacs", CatIdx::Dev, 80, true},
    {L"ide", CatIdx::Dev, 65, true},
    {L"sdk", CatIdx::Dev, 55, true},
    {L"compiler", CatIdx::Dev, 65, true},
    {L"debugger", CatIdx::Dev, 65, true},

    // Office
    {L"wps", CatIdx::Office, 85, true},
    {L"office", CatIdx::Office, 75, true},
    {L"word", CatIdx::Office, 70, true},
    {L"excel", CatIdx::Office, 80, true},
    {L"powerpoint", CatIdx::Office, 80, false},
    {L"onenote", CatIdx::Office, 85, false},
    {L"outlook", CatIdx::Office, 80, false},
    {L"visio", CatIdx::Office, 80, true},
    {L"libreoffice", CatIdx::Office, 85, false},
    {L"onlyoffice", CatIdx::Office, 85, false},
    {L"notion", CatIdx::Office, 85, true},
    {L"obsidian", CatIdx::Office, 85, false},
    {L"typora", CatIdx::Office, 85, false},
    {L"logseq", CatIdx::Office, 85, false},
    {L"evernote", CatIdx::Office, 80, false},
    {L"印象笔记", CatIdx::Office, 85, false},
    {L"有道云笔记", CatIdx::Office, 85, false},
    {L"语雀", CatIdx::Office, 85, false},
    {L"幕布", CatIdx::Office, 80, false},
    {L"石墨文档", CatIdx::Office, 85, false},
    {L"金山文档", CatIdx::Office, 85, false},
    {L"xmind", CatIdx::Office, 85, false},
    {L"思维导图", CatIdx::Office, 80, false},
    {L"acrobat", CatIdx::Office, 85, false},
    {L"foxit", CatIdx::Office, 80, false},
    {L"福昕", CatIdx::Office, 85, false},
    {L"sumatrapdf", CatIdx::Office, 85, false},
    {L"pdf", CatIdx::Office, 60, true},
    {L"cad", CatIdx::Office, 70, true},
    {L"浩辰", CatIdx::Office, 80, false},
    {L"中望", CatIdx::Office, 80, false},
    {L"solidworks", CatIdx::Office, 80, false},
    {L"matlab", CatIdx::Office, 80, false},
    {L"记事本", CatIdx::Office, 75, false},
    {L"notepad", CatIdx::Office, 70, true},
    {L"便笺", CatIdx::Office, 75, false},
    {L"sticky notes", CatIdx::Office, 75, false},
    {L"滴答清单", CatIdx::Office, 80, false},
    {L"ticktick", CatIdx::Office, 80, false},
    {L"todo", CatIdx::Office, 60, true},
    {L"thunderbird", CatIdx::Office, 80, false},
    {L"foxmail", CatIdx::Office, 80, false},
    {L"邮箱", CatIdx::Office, 65, false},
    {L"词典", CatIdx::Office, 70, false},
    {L"翻译", CatIdx::Office, 65, false},
    {L"deepl", CatIdx::Office, 80, false},
    {L"阅读器", CatIdx::Office, 70, false},
    {L"文档", CatIdx::Office, 55, false},
    {L"笔记", CatIdx::Office, 65, false},
    {L"日历", CatIdx::Office, 60, false},

    // Design
    {L"photoshop", CatIdx::Design, 90, false},
    {L"illustrator", CatIdx::Design, 90, false},
    {L"indesign", CatIdx::Design, 90, false},
    {L"premiere", CatIdx::Design, 90, false},
    {L"after effects", CatIdx::Design, 90, false},
    {L"lightroom", CatIdx::Design, 90, false},
    {L"creative cloud", CatIdx::Design, 80, false},
    {L"figma", CatIdx::Design, 90, false},
    {L"blender", CatIdx::Design, 90, false},
    {L"snipaste", CatIdx::Design, 90, false},
    {L"pixpin", CatIdx::Design, 85, false},
    {L"sharex", CatIdx::Design, 80, false},
    {L"capcut", CatIdx::Design, 90, false},
    {L"davinci", CatIdx::Design, 85, false},
    {L"krita", CatIdx::Design, 85, false},
    {L"gimp", CatIdx::Design, 85, true},
    {L"inkscape", CatIdx::Design, 85, false},
    {L"affinity", CatIdx::Design, 80, false},
    {L"coreldraw", CatIdx::Design, 85, false},
    {L"paint", CatIdx::Design, 70, true},
    {L"画图", CatIdx::Design, 80, false},
    {L"cinema 4d", CatIdx::Design, 85, false},
    {L"3ds max", CatIdx::Design, 85, false},
    {L"maya", CatIdx::Design, 80, true},
    {L"zbrush", CatIdx::Design, 85, false},
    {L"houdini", CatIdx::Design, 85, false},
    {L"canva", CatIdx::Design, 85, false},
    {L"即时设计", CatIdx::Design, 85, false},
    {L"墨刀", CatIdx::Design, 85, false},
    {L"蓝湖", CatIdx::Design, 80, false},
    {L"醒图", CatIdx::Design, 85, false},
    {L"clipchamp", CatIdx::Design, 85, false},
    {L"剪辑", CatIdx::Design, 70, false},
    {L"贴图", CatIdx::Design, 65, false},

    // Media
    {L"potplayer", CatIdx::Media, 90, false},
    {L"vlc", CatIdx::Media, 90, true},
    {L"mpv", CatIdx::Media, 85, true},
    {L"obs", CatIdx::Media, 85, true},
    {L"spotify", CatIdx::Media, 90, false},
    {L"foobar2000", CatIdx::Media, 85, false},
    {L"musicbee", CatIdx::Media, 85, false},
    {L"audacity", CatIdx::Media, 85, false},
    {L"itunes", CatIdx::Media, 85, false},
    {L"apple music", CatIdx::Media, 90, false},
    {L"爱奇艺", CatIdx::Media, 90, false},
    {L"优酷", CatIdx::Media, 90, false},
    {L"芒果tv", CatIdx::Media, 90, false},
    {L"抖音", CatIdx::Media, 85, false},
    {L"快手", CatIdx::Media, 85, false},
    {L"虎牙", CatIdx::Media, 85, false},
    {L"斗鱼", CatIdx::Media, 85, false},
    {L"喜马拉雅", CatIdx::Media, 85, false},
    {L"音乐", CatIdx::Media, 75, false},
    {L"视频", CatIdx::Media, 65, false},
    {L"影音", CatIdx::Media, 75, false},
    {L"播放器", CatIdx::Media, 75, false},
    {L"media player", CatIdx::Media, 80, false},
    {L"媒体播放器", CatIdx::Media, 80, false},
    {L"电影和电视", CatIdx::Media, 80, false},
    {L"movies & tv", CatIdx::Media, 80, false},
    {L"照片", CatIdx::Media, 70, false},
    {L"photos", CatIdx::Media, 70, true},
    {L"相机", CatIdx::Media, 70, false},
    {L"camera", CatIdx::Media, 70, true},
    {L"录音机", CatIdx::Media, 75, false},
    {L"sound recorder", CatIdx::Media, 75, false},
    {L"看图", CatIdx::Media, 70, false},
    {L"格式工厂", CatIdx::Media, 80, false},
    {L"handbrake", CatIdx::Media, 80, false},
    {L"bandicam", CatIdx::Media, 80, false},
    {L"直播", CatIdx::Media, 70, false},
    {L"netflix", CatIdx::Media, 85, false},
    {L"youtube", CatIdx::Media, 80, false},
    {L"twitch", CatIdx::Media, 80, false},

    // Games
    {L"steam", CatIdx::Games, 90, true},
    {L"wegame", CatIdx::Games, 90, false},
    {L"xbox", CatIdx::Games, 85, true},
    {L"ubisoft", CatIdx::Games, 85, false},
    {L"gog galaxy", CatIdx::Games, 85, false},
    {L"playnite", CatIdx::Games, 85, false},
    {L"minecraft", CatIdx::Games, 90, false},
    {L"roblox", CatIdx::Games, 90, false},
    {L"genshin", CatIdx::Games, 90, false},
    {L"原神", CatIdx::Games, 90, false},
    {L"崩坏", CatIdx::Games, 85, false},
    {L"鸣潮", CatIdx::Games, 85, false},
    {L"米哈游", CatIdx::Games, 85, false},
    {L"valorant", CatIdx::Games, 90, false},
    {L"overwatch", CatIdx::Games, 85, false},
    {L"守望先锋", CatIdx::Games, 85, false},
    {L"魔兽世界", CatIdx::Games, 85, false},
    {L"炉石传说", CatIdx::Games, 85, false},
    {L"雷电模拟器", CatIdx::Games, 85, false},
    {L"mumu模拟器", CatIdx::Games, 85, false},
    {L"bluestacks", CatIdx::Games, 85, false},
    {L"小黑盒", CatIdx::Games, 85, false},
    {L"加速器", CatIdx::Games, 70, false},
    {L"solitaire", CatIdx::Games, 80, false},
    {L"游戏", CatIdx::Games, 70, false},
    {L"game", CatIdx::Games, 55, true},

    // System
    {L"settings", CatIdx::System, 80, true},
    {L"设置", CatIdx::System, 75, false},
    {L"powertoys", CatIdx::System, 90, false},
    {L"7-zip", CatIdx::System, 90, false},
    {L"7zip", CatIdx::System, 90, false},
    {L"winrar", CatIdx::System, 85, false},
    {L"bandizip", CatIdx::System, 90, false},
    {L"peazip", CatIdx::System, 85, false},
    {L"nanazip", CatIdx::System, 85, false},
    {L"everything", CatIdx::System, 85, true},
    {L"listary", CatIdx::System, 85, false},
    {L"utools", CatIdx::System, 80, false},
    {L"quicker", CatIdx::System, 80, true},
    {L"autohotkey", CatIdx::System, 80, false},
    {L"计算器", CatIdx::System, 85, false},
    {L"calculator", CatIdx::System, 85, true},
    {L"时钟", CatIdx::System, 75, false},
    {L"clock", CatIdx::System, 70, true},
    {L"天气", CatIdx::System, 75, false},
    {L"weather", CatIdx::System, 75, true},
    {L"注册表", CatIdx::System, 85, false},
    {L"registry", CatIdx::System, 80, true},
    {L"设备管理器", CatIdx::System, 85, false},
    {L"磁盘管理", CatIdx::System, 85, false},
    {L"系统信息", CatIdx::System, 85, false},
    {L"system information", CatIdx::System, 85, false},
    {L"dism++", CatIdx::System, 85, false},
    {L"wiztree", CatIdx::System, 85, false},
    {L"spacesniffer", CatIdx::System, 85, false},
    {L"rufus", CatIdx::System, 85, true},
    {L"diskgenius", CatIdx::System, 85, false},
    {L"cpu-z", CatIdx::System, 85, false},
    {L"gpu-z", CatIdx::System, 85, false},
    {L"hwinfo", CatIdx::System, 85, false},
    {L"aida64", CatIdx::System, 85, false},
    {L"afterburner", CatIdx::System, 85, false},
    {L"crystaldisk", CatIdx::System, 85, false},
    {L"鲁大师", CatIdx::System, 85, false},
    {L"火绒", CatIdx::System, 85, false},
    {L"安全卫士", CatIdx::System, 85, false},
    {L"电脑管家", CatIdx::System, 85, false},
    {L"驱动", CatIdx::System, 65, false},
    {L"向日葵", CatIdx::System, 80, false},
    {L"todesk", CatIdx::System, 80, false},
    {L"anydesk", CatIdx::System, 80, false},
    {L"rustdesk", CatIdx::System, 80, false},
    {L"teamviewer", CatIdx::System, 80, false},
    {L"bitwarden", CatIdx::System, 80, false},
    {L"keepass", CatIdx::System, 80, false},
    {L"1password", CatIdx::System, 80, false},
    {L"输入法", CatIdx::System, 80, false},
    {L"压缩", CatIdx::System, 65, false},
    {L"清理", CatIdx::System, 60, false},
    {L"优化", CatIdx::System, 55, false},
    {L"壁纸", CatIdx::System, 65, false},
    {L"wallpaper", CatIdx::System, 65, true},
    {L"pulse", CatIdx::System, 75, true},
};

// ---------------------------------------------------------------------------
// Sorting & Search Helpers
// ---------------------------------------------------------------------------

int AlphaBucketRank(wchar_t bucket) noexcept {
    if (bucket >= L'A' && bucket <= L'Z') return static_cast<int>(bucket - L'A');
    return 26;
}

std::wstring BuildNameSortKey(std::wstring_view display_name) {
    std::wstring key;
    key.reserve(display_name.size());
    for (wchar_t raw_ch : display_name) {
        const wchar_t ch = FoldFullwidthAscii(raw_ch);
        if (IsAsciiAlnum(ch)) {
            key.push_back(ToAsciiLower(ch));
        } else if (IsSpaceChar(ch) || ch == L'-' || ch == L'_' || ch == L'.') {
            if (!key.empty() && key.back() != L' ') key.push_back(L' ');
        } else {
            const wchar_t py = ComputePinyinInitial(ch);
            if (py != L'\0') {
                key.push_back(py);
            } else {
                key.push_back(ch);
            }
        }
    }
    while (!key.empty() && key.back() == L' ') key.pop_back();
    return key;
}

struct SortableItemView {
    size_t source_index = 0;
    const AppDrawerItem* item = nullptr;
    std::wstring sort_key;
    double smart_score = 0.0;
};

double ComputeSmartScore(const AppDrawerItem& item, int64_t now_utc) noexcept {
    if (item.launch_count == 0 && item.last_launched_utc <= 0) return 0.0;
    const double cnt = static_cast<double>(std::min<uint32_t>(item.launch_count, 500u));
    const double freq = cnt * 2.0 + std::log2(1.0 + static_cast<double>(item.launch_count)) * 8.0;
    double recency = 0.0;
    if (item.last_launched_utc > 0 && now_utc > 0) {
        const double age_hours =
            std::max(0.0, static_cast<double>(now_utc - item.last_launched_utc) / 3600.0);
        recency = 24.0 / (1.0 + age_hours / 24.0);
    }
    return freq + recency;
}

bool CompareNameAscView(const SortableItemView& a, const SortableItemView& b) noexcept {
    const int ra = AlphaBucketRank(a.item->alpha_bucket);
    const int rb = AlphaBucketRank(b.item->alpha_bucket);
    if (ra != rb) return ra < rb;
    const int kc = StrCmpLogicalW(a.sort_key.c_str(), b.sort_key.c_str());
    if (kc != 0) return kc < 0;
    const int nc = StrCmpLogicalW(a.item->raw.display_name.c_str(), b.item->raw.display_name.c_str());
    if (nc != 0) return nc < 0;
    return a.item->raw.app_id < b.item->raw.app_id;
}

bool CompareNameDescView(const SortableItemView& a, const SortableItemView& b) noexcept {
    const int ra = AlphaBucketRank(a.item->alpha_bucket);
    const int rb = AlphaBucketRank(b.item->alpha_bucket);
    if (ra != rb) {
        // Keep '#' bucket last even in Z-A mode so letters Z..A appear first.
        if (ra == 26) return false;
        if (rb == 26) return true;
        return ra > rb;
    }
    const int kc = StrCmpLogicalW(a.sort_key.c_str(), b.sort_key.c_str());
    if (kc != 0) return kc > 0;
    const int nc = StrCmpLogicalW(a.item->raw.display_name.c_str(), b.item->raw.display_name.c_str());
    if (nc != 0) return nc > 0;
    return a.item->raw.app_id > b.item->raw.app_id;
}

void SortViewsByMode(std::vector<SortableItemView>& views,
                     AppDrawerSortMode mode,
                     bool respect_pinned) {
    std::stable_sort(views.begin(), views.end(),
                     [mode, respect_pinned](const SortableItemView& a, const SortableItemView& b) {
        if (respect_pinned && a.item->pinned != b.item->pinned) {
            return a.item->pinned;
        }
        switch (mode) {
            case AppDrawerSortMode::NameAsc:
                return CompareNameAscView(a, b);
            case AppDrawerSortMode::NameDesc:
                return CompareNameDescView(a, b);
            case AppDrawerSortMode::RecentUsed:
                if (a.item->last_launched_utc != b.item->last_launched_utc) {
                    return a.item->last_launched_utc > b.item->last_launched_utc;
                }
                if (a.item->launch_count != b.item->launch_count) {
                    return a.item->launch_count > b.item->launch_count;
                }
                return CompareNameAscView(a, b);
            case AppDrawerSortMode::RecentInstalled:
                if (a.item->raw.installed_utc != b.item->raw.installed_utc) {
                    return a.item->raw.installed_utc > b.item->raw.installed_utc;
                }
                return CompareNameAscView(a, b);
            case AppDrawerSortMode::Smart:
            default: {
                const double diff = a.smart_score - b.smart_score;
                if (std::fabs(diff) > 1e-6) {
                    return diff > 0.0;
                }
                return CompareNameAscView(a, b);
            }
        }
    });
}

std::vector<std::wstring> SplitSearchTokens(std::wstring_view query) {
    std::vector<std::wstring> tokens;
    std::wstring cur;
    for (wchar_t ch : query) {
        if (IsSpaceChar(ch)) {
            if (!cur.empty()) {
                tokens.push_back(LowerWide(cur));
                cur.clear();
            }
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) {
        tokens.push_back(LowerWide(cur));
    }
    return tokens;
}

bool IsDefaultOverride(const AppDrawerOverride& ov) noexcept {
    return ov.manual_category_id.empty() &&
           !ov.pinned &&
           !ov.hidden &&
           ov.launch_count == 0 &&
           ov.last_launched_utc == 0;
}

// ---------------------------------------------------------------------------
// JSON Enum Helpers
// ---------------------------------------------------------------------------

std::string_view SortModeToString(AppDrawerSortMode mode) noexcept {
    switch (mode) {
        case AppDrawerSortMode::NameAsc: return "name_asc";
        case AppDrawerSortMode::NameDesc: return "name_desc";
        case AppDrawerSortMode::RecentUsed: return "recent_used";
        case AppDrawerSortMode::RecentInstalled: return "recent_installed";
        case AppDrawerSortMode::Smart:
        default: return "smart";
    }
}

AppDrawerSortMode ParseSortMode(const pulse::json::Value* v) noexcept {
    if (!v) return AppDrawerSortMode::Smart;
    if (v->is_string()) {
        const std::string& s = v->as_string();
        if (s == "name_asc") return AppDrawerSortMode::NameAsc;
        if (s == "name_desc") return AppDrawerSortMode::NameDesc;
        if (s == "recent_used") return AppDrawerSortMode::RecentUsed;
        if (s == "recent_installed") return AppDrawerSortMode::RecentInstalled;
        return AppDrawerSortMode::Smart;
    }
    int64_t n = 0;
    if (v->get_int(n, 0, 4)) {
        return static_cast<AppDrawerSortMode>(n);
    }
    return AppDrawerSortMode::Smart;
}

std::string_view ViewModeToString(AppDrawerViewMode mode) noexcept {
    switch (mode) {
        case AppDrawerViewMode::GroupedByCat: return "grouped_by_cat";
        case AppDrawerViewMode::GroupedByAlpha: return "grouped_by_alpha";
        case AppDrawerViewMode::CategoryTabs:
        default: return "category_tabs";
    }
}

AppDrawerViewMode ParseViewMode(const pulse::json::Value* v) noexcept {
    if (!v) return AppDrawerViewMode::CategoryTabs;
    if (v->is_string()) {
        const std::string& s = v->as_string();
        if (s == "grouped_by_cat") return AppDrawerViewMode::GroupedByCat;
        if (s == "grouped_by_alpha") return AppDrawerViewMode::GroupedByAlpha;
        return AppDrawerViewMode::CategoryTabs;
    }
    int64_t n = 0;
    if (v->get_int(n, 0, 2)) {
        return static_cast<AppDrawerViewMode>(n);
    }
    return AppDrawerViewMode::CategoryTabs;
}

uint32_t ParseCustomIdNumber(std::string_view id) noexcept {
    if (id.size() <= kAppCustomCategoryPrefix.size() ||
        id.substr(0, kAppCustomCategoryPrefix.size()) != kAppCustomCategoryPrefix) {
        return 0;
    }
    uint64_t val = 0;
    for (size_t i = kAppCustomCategoryPrefix.size(); i < id.size(); ++i) {
        const char c = id[i];
        if (c < '0' || c > '9') return 0;
        val = val * 10u + static_cast<uint64_t>(c - '0');
        if (val > std::numeric_limits<uint32_t>::max()) return 0;
    }
    return static_cast<uint32_t>(val);
}

} // namespace

// ---------------------------------------------------------------------------
// Built-in Category Table & Label Helpers
// ---------------------------------------------------------------------------

const std::vector<AppDrawerCategory>& BuiltinAppDrawerCategories() {
    static const std::vector<AppDrawerCategory> kBuiltin = {
        {std::string(kAppCatSystem),  L"系统工具", L'\xE713', true, 10},
        {std::string(kAppCatOffice),  L"办公效率", L'\xE8A5', true, 20},
        {std::string(kAppCatDev),     L"开发工具", L'\xE943', true, 30},
        {std::string(kAppCatSocial),  L"社交通讯", L'\xE8BD', true, 40},
        {std::string(kAppCatMedia),   L"影音娱乐", L'\xE8D6', true, 50},
        {std::string(kAppCatDesign),  L"图形设计", L'\xE790', true, 60},
        {std::string(kAppCatBrowser), L"网络浏览", L'\xE774', true, 70},
        {std::string(kAppCatGames),   L"游戏",     L'\xE7FC', true, 80},
        {std::string(kAppCatOther),   L"其他",     L'\xE71D', true, 90},
    };
    return kBuiltin;
}

bool IsBuiltinAppDrawerCategory(std::string_view category_id) noexcept {
    for (const auto& cat : BuiltinAppDrawerCategories()) {
        if (cat.id == category_id) return true;
    }
    return false;
}

bool IsCustomAppDrawerCategory(std::string_view category_id) noexcept {
    return category_id.size() > kAppCustomCategoryPrefix.size() &&
           category_id.substr(0, kAppCustomCategoryPrefix.size()) == kAppCustomCategoryPrefix;
}

std::wstring_view AppDrawerSortModeLabel(AppDrawerSortMode mode) noexcept {
    switch (mode) {
        case AppDrawerSortMode::NameAsc:         return L"名称 A–Z";
        case AppDrawerSortMode::NameDesc:        return L"名称 Z–A";
        case AppDrawerSortMode::RecentUsed:      return L"最近使用";
        case AppDrawerSortMode::RecentInstalled: return L"最近安装";
        case AppDrawerSortMode::Smart:
        default:                                 return L"智能排序";
    }
}

std::wstring_view AppDrawerViewModeLabel(AppDrawerViewMode mode) noexcept {
    switch (mode) {
        case AppDrawerViewMode::GroupedByCat:   return L"按分类分组";
        case AppDrawerViewMode::GroupedByAlpha: return L"按首字母分组";
        case AppDrawerViewMode::CategoryTabs:
        default:                                return L"分类标签";
    }
}

// ---------------------------------------------------------------------------
// Pinyin Initial, Initials & Alpha Bucket
// ---------------------------------------------------------------------------

wchar_t ComputePinyinInitial(wchar_t ch) noexcept {
    const wchar_t folded = FoldFullwidthAscii(ch);
    if (IsAsciiAlpha(folded)) {
        return ToAsciiLower(folded);
    }

    if (const wchar_t exc = LookupPinyinException(ch); exc != L'\0') {
        return exc;
    }

    if (ch < 0x4E00 || ch > 0x9FFF) {
        return L'\0';
    }

    char mb[4]{};
    BOOL used_default = FALSE;
    const int n = WideCharToMultiByte(936, 0, &ch, 1, mb, static_cast<int>(sizeof(mb)),
                                      nullptr, &used_default);
    if (n != 2 || used_default != FALSE) {
        return L'\0';
    }
    const uint16_t gb = (static_cast<uint16_t>(static_cast<uint8_t>(mb[0])) << 8) |
                        static_cast<uint16_t>(static_cast<uint8_t>(mb[1]));
    if (gb < 0xB0A1 || gb > 0xD7F9) {
        return L'\0';
    }
    wchar_t result = L'a';
    for (const auto& b : kGb2312Level1Bounds) {
        if (gb >= b.code) {
            result = b.initial;
        } else {
            break;
        }
    }
    return result;
}

std::wstring ComputePinyinInitials(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());

    size_t i = 0;
    while (i < text.size()) {
        const wchar_t raw_ch = text[i];
        const wchar_t folded = FoldFullwidthAscii(raw_ch);
        if (IsAsciiAlpha(folded)) {
            // Collect contiguous Latin run, then split into CamelCase sub-words.
            std::wstring run;
            while (i < text.size()) {
                const wchar_t c = FoldFullwidthAscii(text[i]);
                if (!IsAsciiAlpha(c)) break;
                run.push_back(c);
                ++i;
            }

            size_t ws = 0;
            while (ws < run.size()) {
                size_t we = ws + 1;
                while (we < run.size()) {
                    const bool prev_lower = IsAsciiLower(run[we - 1]);
                    const bool cur_upper = IsAsciiUpper(run[we]);
                    const bool prev_upper = IsAsciiUpper(run[we - 1]);
                    const bool next_lower = (we + 1 < run.size()) && IsAsciiLower(run[we + 1]);
                    if ((prev_lower && cur_upper) || (prev_upper && cur_upper && next_lower)) {
                        break;
                    }
                    ++we;
                }
                const std::wstring_view sub(run.data() + ws, we - ws);
                bool all_upper = true;
                for (wchar_t c : sub) {
                    if (!IsAsciiUpper(c)) {
                        all_upper = false;
                        break;
                    }
                }
                if (all_upper && sub.size() >= 2 && sub.size() <= 4) {
                    // Preserve short acronyms (VS, QQ, OBS, WPS, CAD, VLC, etc.).
                    for (wchar_t c : sub) out.push_back(ToAsciiLower(c));
                } else {
                    out.push_back(ToAsciiLower(sub[0]));
                }
                ws = we;
            }
            continue;
        }

        const wchar_t py = ComputePinyinInitial(raw_ch);
        if (py != L'\0') {
            out.push_back(py);
        }
        ++i;
    }

    return out;
}

wchar_t ComputeAlphaBucket(std::wstring_view display_name) noexcept {
    size_t i = 0;
    while (i < display_name.size() && IsSpaceChar(display_name[i])) ++i;
    if (i >= display_name.size()) return L'#';

    const wchar_t initial = ComputePinyinInitial(display_name[i]);
    if (initial >= L'a' && initial <= L'z') {
        return static_cast<wchar_t>(initial - L'a' + L'A');
    }
    return L'#';
}

// ---------------------------------------------------------------------------
// Smart Auto-Classification
// ---------------------------------------------------------------------------

std::string ClassifyApp(const AppDrawerRawItem& raw) {
    std::array<int, 9> scores{};
    auto add_score = [&](CatIdx cat, int w) {
        scores[static_cast<size_t>(cat)] += w;
    };

    const std::wstring exe_stem = ExtractStemLower(raw.target_path);
    const std::wstring target_lower = LowerWide(raw.target_path);
    std::wstring aumid_lower = LowerWide(raw.aumid);
    if (aumid_lower.empty()) {
        const std::wstring uri_lower = LowerWide(raw.launch_uri);
        constexpr std::wstring_view kAppsPrefix = L"shell:appsfolder\\";
        if (StartsWithAscii(uri_lower, kAppsPrefix)) {
            aumid_lower = uri_lower.substr(kAppsPrefix.size());
        }
    }
    const std::wstring folder_lower = LowerWide(raw.start_menu_folder);
    const std::wstring name_lower = LowerWide(raw.display_name);

    // 1. Exact exe stem match (highest confidence).
    if (!exe_stem.empty()) {
        for (const auto& r : kExeRules) {
            if (exe_stem == r.stem) {
                add_score(r.cat, r.weight);
            }
        }
    }

    // 2. AUMID match (UWP & packaged apps).
    if (!aumid_lower.empty()) {
        for (const auto& r : kAumidRules) {
            if (ContainsSubstr(aumid_lower, r.kw)) {
                add_score(r.cat, r.weight);
            }
        }
    }

    // 3. Start Menu folder & target install path folder hints.
    if (!folder_lower.empty()) {
        for (const auto& r : kFolderRules) {
            const bool matched = r.ascii_token ? ContainsAsciiToken(folder_lower, r.kw)
                                               : ContainsSubstr(folder_lower, r.kw);
            if (matched) add_score(r.cat, r.weight);
        }
    }
    if (!target_lower.empty()) {
        for (const auto& r : kFolderRules) {
            const bool matched = r.ascii_token ? ContainsAsciiToken(target_lower, r.kw)
                                               : ContainsSubstr(target_lower, r.kw);
            if (matched) add_score(r.cat, r.weight / 2);
        }
    }

    // 4. Display name weighted keyword rules.
    if (!name_lower.empty()) {
        for (const auto& r : kNameRules) {
            const bool matched = r.ascii_token ? ContainsAsciiToken(name_lower, r.kw)
                                               : ContainsSubstr(name_lower, r.kw);
            if (matched) add_score(r.cat, r.weight);
        }
    }

    int best_score = 0;
    size_t best_idx = static_cast<size_t>(CatIdx::Other);
    for (size_t i = 0; i < static_cast<size_t>(CatIdx::Other); ++i) {
        if (scores[i] > best_score) {
            best_score = scores[i];
            best_idx = i;
        }
    }
    return std::string(kCatIdByIdx[best_idx]);
}

// ---------------------------------------------------------------------------
// Noise Filter
// ---------------------------------------------------------------------------

bool IsAppDrawerNoise(std::wstring_view name, std::wstring_view target) noexcept {
    const std::wstring trimmed = TrimWide(name);
    if (trimmed.empty()) return true;

    const std::wstring lower = LowerWide(trimmed);

    // Explicit allowlist for real standalone uninstaller / system utilities.
    constexpr std::wstring_view kAllowedUtilities[] = {
        L"geek uninstaller",
        L"revo uninstaller",
        L"hibit uninstaller",
        L"iobit uninstaller",
        L"bulk crap uninstaller",
        L"bcuninstaller",
        L"total uninstall",
        L"ashampoo uninstaller",
    };
    for (const auto allow : kAllowedUtilities) {
        if (ContainsSubstr(lower, allow)) return false;
    }

    // Check target path for help files, URL links, and uninstaller binaries.
    if (!target.empty()) {
        const std::wstring ext = ExtractExtensionLower(target);
        if (ext == L".chm" || ext == L".hlp" || ext == L".htm" || ext == L".html" ||
            ext == L".url" || ext == L".txt") {
            return true;
        }
        const std::wstring stem = ExtractStemLower(target);
        if (StartsWithAscii(stem, L"unins") || stem == L"uninst" || stem == L"uninstall" ||
            ContainsSubstr(stem, L"uninstaller") || ContainsSubstr(stem, L"uninstall_")) {
            return true;
        }
    }

    // Substring noise patterns (uninstaller / readme / help / website / license).
    constexpr std::wstring_view kNoiseSubstr[] = {
        L"uninstall", L"卸载", L"解除安装",
        L"readme", L"read me", L"自述",
        L"release notes", L"发行说明", L"更新日志", L"changelog",
        L"documentation", L"api docs", L"module docs",
        L"website", L"web site", L"官方网站", L"官网", L"homepage",
        L"manual", L"用户手册", L"使用手册", L"操作手册", L"说明文档", L"使用说明",
        L"license", L"许可协议", L"eula",
        L"帮助", L"技术支持",
        // Visual Studio / Windows SDK compiler command-prompt clutter
        L"native tools command prompt",
        L"cross tools command prompt",
        L"developer command prompt",
        L"developer powershell",
        L"windows app cert kit",
        L"debuggable package manager",
        L"python manuals",
    };
    for (const auto pat : kNoiseSubstr) {
        if (ContainsSubstr(lower, pat)) return true;
    }

    // Word-boundary noise tokens (avoid false positives like "helper" if needed,
    // while still filtering "Help" / "Get Help" / "SDK Help").
    constexpr std::wstring_view kNoiseTokens[] = {
        L"help",
        L"uninst",
    };
    for (const auto tok : kNoiseTokens) {
        if (ContainsAsciiToken(lower, tok)) return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// Normalization & State Path
// ---------------------------------------------------------------------------

std::wstring NormalizeAppId(std::wstring_view raw_id) {
    std::wstring s = TrimWide(raw_id);
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = TrimWide(std::wstring_view(s).substr(1, s.size() - 2));
    }
    if (s.empty()) return {};
    s = LowerWide(s);
    // Normalize path separators when it looks like a filesystem path (drive letter or UNC).
    const bool looks_like_path =
        (s.size() >= 2 && IsAsciiAlpha(s[0]) && s[1] == L':') ||
        (s.size() >= 2 && ((s[0] == L'\\' && s[1] == L'\\') || (s[0] == L'/' && s[1] == L'/')));
    if (looks_like_path) {
        for (wchar_t& ch : s) {
            if (ch == L'/') ch = L'\\';
        }
    }
    return s;
}

std::wstring DefaultAppDrawerStateFilePath(std::wstring_view layout_state_path) {
    if (!layout_state_path.empty()) {
        const std::filesystem::path base(layout_state_path);
        if (base.has_parent_path()) {
            return (base.parent_path() / L"desktop_app_drawer.json").wstring();
        }
        return L"desktop_app_drawer.json";
    }

    PWSTR local_app_data = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local_app_data)) &&
        local_app_data != nullptr) {
        std::filesystem::path p(local_app_data);
        CoTaskMemFree(local_app_data);
        return (p / L"Pulse" / L"desktop_app_drawer.json").wstring();
    }
    if (local_app_data != nullptr) {
        CoTaskMemFree(local_app_data);
    }
    return L"desktop_app_drawer.json";
}

// ---------------------------------------------------------------------------
// JSON Serialization & Atomic Persistence
// ---------------------------------------------------------------------------

std::string SerializeAppDrawerStateJson(const AppDrawerState& state) {
    using pulse::json::Value;

    Value root = Value::Object();
    root.set("version", 1);
    root.set("sort_mode", SortModeToString(state.sort_mode));
    root.set("view_mode", ViewModeToString(state.view_mode));
    root.set("show_hidden", state.show_hidden);
    root.set("last_category", state.last_category.empty() ? std::string(kAppCatAll) : state.last_category);
    root.set("next_custom_id", static_cast<uint64_t>(std::max<uint32_t>(1u, state.next_custom_id)));

    Value cats = Value::Array();
    for (const auto& cat : state.custom_categories) {
        if (!IsCustomAppDrawerCategory(cat.id) || cat.name.empty()) continue;
        Value c = Value::Object();
        c.set("id", cat.id);
        c.set("name", pulse::json::Utf8(cat.name));
        c.set("glyph", static_cast<int>(cat.glyph));
        c.set("sort_order", cat.sort_order);
        cats.push(std::move(c));
    }
    root.set("custom_categories", std::move(cats));

    // Sort override keys for deterministic output and skip all-default entries.
    std::vector<std::wstring> keys;
    keys.reserve(state.overrides.size());
    for (const auto& [k, ov] : state.overrides) {
        if (!k.empty() && !IsDefaultOverride(ov)) {
            keys.push_back(k);
        }
    }
    std::sort(keys.begin(), keys.end());

    Value overrides = Value::Object();
    for (const auto& k : keys) {
        const auto it = state.overrides.find(k);
        if (it == state.overrides.end()) continue;
        const AppDrawerOverride& ov = it->second;
        if (IsDefaultOverride(ov)) continue;

        Value o = Value::Object();
        if (!ov.manual_category_id.empty()) {
            o.set("category", ov.manual_category_id);
        }
        if (ov.pinned) {
            o.set("pinned", true);
        }
        if (ov.hidden) {
            o.set("hidden", true);
        }
        if (ov.launch_count > 0) {
            o.set("launch_count", static_cast<uint64_t>(ov.launch_count));
        }
        if (ov.last_launched_utc > 0) {
            o.set("last_launched_utc", ov.last_launched_utc);
        }
        overrides.set(pulse::json::Utf8(k), std::move(o));
    }
    root.set("overrides", std::move(overrides));

    return pulse::json::Serialize(root);
}

bool DeserializeAppDrawerStateJson(std::string_view utf8_json,
                                   AppDrawerState& out_state,
                                   std::string* out_error) {
    out_state = AppDrawerState{};

    // Strip optional UTF-8 BOM.
    if (utf8_json.size() >= 3 &&
        static_cast<unsigned char>(utf8_json[0]) == 0xEF &&
        static_cast<unsigned char>(utf8_json[1]) == 0xBB &&
        static_cast<unsigned char>(utf8_json[2]) == 0xBF) {
        utf8_json.remove_prefix(3);
    }

    pulse::json::Value root;
    if (!pulse::json::Parse(utf8_json, root, out_error) || !root.is_object()) {
        if (out_error && out_error->empty()) {
            *out_error = "root JSON value is not an object";
        }
        out_state = AppDrawerState{};
        return false;
    }

    AppDrawerState parsed;
    parsed.sort_mode = ParseSortMode(root.find("sort_mode"));
    parsed.view_mode = ParseViewMode(root.find("view_mode"));
    parsed.show_hidden = root.get_bool("show_hidden", false);
    parsed.last_category = root.get_string("last_category", kAppCatAll);
    if (parsed.last_category.empty()) {
        parsed.last_category = std::string(kAppCatAll);
    }

    uint32_t max_seen_custom = 0;
    if (const auto* ncid = root.find("next_custom_id")) {
        int64_t v = 1;
        if (ncid->get_int(v, 1, static_cast<int64_t>(std::numeric_limits<uint32_t>::max()))) {
            parsed.next_custom_id = static_cast<uint32_t>(v);
        }
    }

    std::unordered_set<std::string> seen_custom_ids;
    if (const auto* cats = root.find("custom_categories"); cats && cats->is_array()) {
        int fallback_order = 100;
        for (const auto& item : cats->items()) {
            if (!item.is_object()) continue;
            const std::string id = item.get_string("id");
            const std::wstring name = SanitizeCategoryName(pulse::json::Wide(item.get_string("name")));
            if (!IsCustomAppDrawerCategory(id) || name.empty()) continue;
            if (!seen_custom_ids.insert(id).second) continue;

            AppDrawerCategory cat;
            cat.id = id;
            cat.name = name;
            cat.builtin = false;
            cat.glyph = L'\xE8EC';
            if (const auto* g = item.find("glyph")) {
                int64_t gv = 0;
                if (g->get_int(gv, 1, 0xFFFF)) {
                    cat.glyph = static_cast<wchar_t>(gv);
                }
            }
            cat.sort_order = fallback_order;
            if (const auto* so = item.find("sort_order")) {
                int64_t sv = fallback_order;
                if (so->get_int(sv, -100000, 100000)) {
                    cat.sort_order = static_cast<int>(sv);
                }
            }
            fallback_order += 10;

            const uint32_t num = ParseCustomIdNumber(id);
            if (num > max_seen_custom) max_seen_custom = num;
            parsed.custom_categories.push_back(std::move(cat));
        }
    }
    if (parsed.next_custom_id <= max_seen_custom) {
        parsed.next_custom_id = max_seen_custom + 1u;
    }

    if (const auto* ovs = root.find("overrides"); ovs && ovs->is_object()) {
        const auto& keys = ovs->keys();
        const auto& vals = ovs->items();
        const size_t count = std::min(keys.size(), vals.size());
        for (size_t i = 0; i < count; ++i) {
            if (!vals[i].is_object()) continue;
            const std::wstring norm_id = NormalizeAppId(pulse::json::Wide(keys[i]));
            if (norm_id.empty()) continue;

            const auto& obj = vals[i];
            AppDrawerOverride ov;
            ov.manual_category_id = obj.get_string("category");
            if (ov.manual_category_id.empty()) {
                ov.manual_category_id = obj.get_string("manual_category_id");
            }
            if (!ov.manual_category_id.empty() &&
                !IsBuiltinAppDrawerCategory(ov.manual_category_id) &&
                seen_custom_ids.find(ov.manual_category_id) == seen_custom_ids.end()) {
                ov.manual_category_id.clear();
            }
            ov.pinned = obj.get_bool("pinned", false);
            ov.hidden = obj.get_bool("hidden", false);
            if (const auto* lc = obj.find("launch_count")) {
                int64_t v = 0;
                if (lc->get_int(v, 0, static_cast<int64_t>(std::numeric_limits<uint32_t>::max()))) {
                    ov.launch_count = static_cast<uint32_t>(v);
                }
            }
            if (const auto* lu = obj.find("last_launched_utc")) {
                int64_t v = 0;
                if (lu->get_int(v, 0, int64_t{1} << 53)) {
                    ov.last_launched_utc = v;
                }
            }

            if (!IsDefaultOverride(ov)) {
                parsed.overrides[norm_id] = std::move(ov);
            }
        }
    }

    // Sanitize last_category if pointing to a deleted/unknown category.
    if (parsed.last_category != kAppCatAll &&
        parsed.last_category != kAppCatPinned &&
        !IsBuiltinAppDrawerCategory(parsed.last_category) &&
        seen_custom_ids.find(parsed.last_category) == seen_custom_ids.end()) {
        parsed.last_category = std::string(kAppCatAll);
    }

    out_state = std::move(parsed);
    return true;
}

bool SaveAppDrawerStateFile(const std::wstring& path, const AppDrawerState& state) {
    if (path.empty()) return false;

    const std::filesystem::path target_path(path);
    if (target_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(target_path.parent_path(), ec);
    }

    const std::string payload = SerializeAppDrawerStateJson(state);
    const std::wstring tmp_path = path + L".tmp";

    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool ok = true;
    const char* ptr = payload.data();
    size_t remaining = payload.size();
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }
    if (ok) {
        ok = (FlushFileBuffers(h) != FALSE);
    }
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }

    if (!MoveFileExW(tmp_path.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }
    return true;
}

bool LoadAppDrawerStateFile(const std::wstring& path, AppDrawerState& out_state) {
    out_state = AppDrawerState{};
    if (path.empty()) return false;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (4LL << 20)) {
        CloseHandle(h);
        return false;
    }

    std::string bytes(static_cast<size_t>(sz.QuadPart), '\0');
    size_t total_read = 0;
    while (total_read < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - total_read, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, bytes.data() + total_read, chunk, &got, nullptr)) {
            CloseHandle(h);
            return false;
        }
        if (got == 0) break;
        total_read += got;
    }
    CloseHandle(h);
    bytes.resize(total_read);

    return DeserializeAppDrawerStateJson(bytes, out_state, nullptr);
}

// ---------------------------------------------------------------------------
// AppDrawerCatalog Implementation
// ---------------------------------------------------------------------------

void AppDrawerCatalog::SetApps(std::vector<AppDrawerRawItem> raw_items) {
    raw_items_.clear();
    raw_items_.reserve(raw_items.size());

    std::unordered_map<std::wstring, size_t> seen;
    seen.reserve(raw_items.size());

    for (auto& item : raw_items) {
        item.display_name = TrimWide(item.display_name);
        if (item.display_name.empty()) continue;

        std::wstring key_source = item.app_id;
        if (key_source.empty()) {
            if (!item.aumid.empty()) key_source = item.aumid;
            else if (!item.target_path.empty()) key_source = item.target_path;
            else if (!item.launch_uri.empty()) key_source = item.launch_uri;
            else key_source = item.display_name;
        }
        const std::wstring norm_id = NormalizeAppId(key_source);
        if (norm_id.empty()) continue;
        item.app_id = norm_id;

        if (const auto it = seen.find(norm_id); it != seen.end()) {
            // Merge richer metadata from duplicate scan sources (e.g. Start Menu .lnk + AppsFolder).
            AppDrawerRawItem& existing = raw_items_[it->second];
            if (existing.target_path.empty() && !item.target_path.empty()) {
                existing.target_path = std::move(item.target_path);
            }
            if (existing.shortcut_path.empty() && !item.shortcut_path.empty()) {
                existing.shortcut_path = std::move(item.shortcut_path);
            }
            if (existing.start_menu_folder.empty() && !item.start_menu_folder.empty()) {
                existing.start_menu_folder = std::move(item.start_menu_folder);
            }
            if (existing.aumid.empty() && !item.aumid.empty()) {
                existing.aumid = std::move(item.aumid);
            }
            if (existing.launch_uri.empty() && !item.launch_uri.empty()) {
                existing.launch_uri = std::move(item.launch_uri);
            }
            if (item.installed_utc > existing.installed_utc) {
                existing.installed_utc = item.installed_utc;
            }
            continue;
        }

        seen.emplace(norm_id, raw_items_.size());
        raw_items_.push_back(std::move(item));
    }

    RebuildItems();
}

void AppDrawerCatalog::SetState(const AppDrawerState& state) {
    state_ = state;
    if (state_.next_custom_id == 0) state_.next_custom_id = 1;

    // Sanitize custom categories and ensure next_custom_id stays strictly above existing IDs.
    std::vector<AppDrawerCategory> clean_cats;
    std::unordered_set<std::string> seen_ids;
    uint32_t max_custom = 0;
    for (auto& cat : state_.custom_categories) {
        const std::wstring clean_name = SanitizeCategoryName(cat.name);
        if (!IsCustomAppDrawerCategory(cat.id) || clean_name.empty()) continue;
        if (!seen_ids.insert(cat.id).second) continue;
        cat.name = clean_name;
        cat.builtin = false;
        if (cat.glyph == 0) cat.glyph = L'\xE8EC';
        const uint32_t num = ParseCustomIdNumber(cat.id);
        if (num > max_custom) max_custom = num;
        clean_cats.push_back(std::move(cat));
    }
    state_.custom_categories = std::move(clean_cats);
    if (state_.next_custom_id <= max_custom) {
        state_.next_custom_id = max_custom + 1u;
    }

    // Normalize override keys and clear dangling manual categories.
    std::unordered_map<std::wstring, AppDrawerOverride> clean_overrides;
    for (const auto& [raw_key, raw_ov] : state_.overrides) {
        const std::wstring norm_id = NormalizeAppId(raw_key);
        if (norm_id.empty()) continue;
        AppDrawerOverride ov = raw_ov;
        if (!ov.manual_category_id.empty() && !IsValidCategoryId(ov.manual_category_id)) {
            ov.manual_category_id.clear();
        }
        if (!IsDefaultOverride(ov)) {
            clean_overrides[norm_id] = std::move(ov);
        }
    }
    state_.overrides = std::move(clean_overrides);

    if (state_.last_category != kAppCatAll &&
        state_.last_category != kAppCatPinned &&
        !IsValidCategoryId(state_.last_category)) {
        state_.last_category = std::string(kAppCatAll);
    }

    RebuildItems();
}

bool AppDrawerCatalog::IsValidCategoryId(std::string_view category_id) const noexcept {
    if (IsBuiltinAppDrawerCategory(category_id)) return true;
    for (const auto& cat : state_.custom_categories) {
        if (cat.id == category_id) return true;
    }
    return false;
}

void AppDrawerCatalog::PruneOverrideIfDefault(const std::wstring& norm_id) {
    const auto it = state_.overrides.find(norm_id);
    if (it != state_.overrides.end() && IsDefaultOverride(it->second)) {
        state_.overrides.erase(it);
    }
}

void AppDrawerCatalog::RebuildItems() {
    items_.clear();
    id_to_index_.clear();
    items_.reserve(raw_items_.size());
    id_to_index_.reserve(raw_items_.size());

    for (const auto& raw : raw_items_) {
        AppDrawerItem item;
        item.raw = raw;
        item.auto_category_id = ClassifyApp(raw);
        item.category_id = item.auto_category_id;
        item.has_manual_category = false;
        item.alpha_bucket = ComputeAlphaBucket(raw.display_name);
        item.pinyin_initials = ComputePinyinInitials(raw.display_name);

        if (const auto it = state_.overrides.find(raw.app_id); it != state_.overrides.end()) {
            const AppDrawerOverride& ov = it->second;
            item.pinned = ov.pinned;
            item.hidden = ov.hidden;
            item.launch_count = ov.launch_count;
            item.last_launched_utc = ov.last_launched_utc;
            if (!ov.manual_category_id.empty() && IsValidCategoryId(ov.manual_category_id)) {
                item.category_id = ov.manual_category_id;
                item.has_manual_category = true;
            }
        }

        id_to_index_.emplace(raw.app_id, items_.size());
        items_.push_back(std::move(item));
    }
}

std::vector<AppDrawerCategory> AppDrawerCatalog::Categories(bool include_empty_builtin) const {
    std::vector<AppDrawerCategory> out;
    const auto& builtins = BuiltinAppDrawerCategories();
    out.reserve(builtins.size() + state_.custom_categories.size());

    for (const auto& cat : builtins) {
        if (include_empty_builtin || CategoryCount(cat.id, state_.show_hidden) > 0) {
            out.push_back(cat);
        }
    }
    for (const auto& cat : state_.custom_categories) {
        out.push_back(cat);
    }
    return out;
}

std::optional<AppDrawerCategory> AppDrawerCatalog::FindCategory(std::string_view category_id) const {
    for (const auto& cat : BuiltinAppDrawerCategories()) {
        if (cat.id == category_id) return cat;
    }
    for (const auto& cat : state_.custom_categories) {
        if (cat.id == category_id) return cat;
    }
    return std::nullopt;
}

size_t AppDrawerCatalog::CategoryCount(std::string_view category_id, bool include_hidden) const {
    size_t count = 0;
    for (const auto& item : items_) {
        if (!include_hidden && item.hidden) continue;
        if (category_id == kAppCatAll) {
            ++count;
        } else if (category_id == kAppCatPinned) {
            if (item.pinned) ++count;
        } else if (item.category_id == category_id) {
            ++count;
        }
    }
    return count;
}

size_t AppDrawerCatalog::PinnedCount() const noexcept {
    size_t count = 0;
    for (const auto& item : items_) {
        if (!state_.show_hidden && item.hidden) continue;
        if (item.pinned) ++count;
    }
    return count;
}

size_t AppDrawerCatalog::HiddenCount() const noexcept {
    size_t count = 0;
    for (const auto& item : items_) {
        if (item.hidden) ++count;
    }
    return count;
}

std::optional<AppDrawerItem> AppDrawerCatalog::FindItem(std::wstring_view app_id) const {
    const std::wstring norm_id = NormalizeAppId(app_id);
    const auto it = id_to_index_.find(norm_id);
    if (it == id_to_index_.end()) return std::nullopt;
    return items_[it->second];
}

AppDrawerQueryResult AppDrawerCatalog::Query(std::string_view active_category_id,
                                             std::wstring_view search_query,
                                             int64_t now_utc) const {
    AppDrawerQueryResult res;
    res.hidden_count = HiddenCount();

    const int64_t effective_now = (now_utc > 0) ? now_utc : static_cast<int64_t>(std::time(nullptr));
    const std::vector<std::wstring> search_tokens = SplitSearchTokens(search_query);
    const bool searching = !search_tokens.empty();

    // Build category name lookup for search matching across category labels.
    std::unordered_map<std::string, std::wstring> cat_names_lower;
    if (searching) {
        for (const auto& cat : BuiltinAppDrawerCategories()) {
            cat_names_lower.emplace(cat.id, LowerWide(cat.name));
        }
        for (const auto& cat : state_.custom_categories) {
            cat_names_lower.emplace(cat.id, LowerWide(cat.name));
        }
    }

    auto matches_search = [&](const AppDrawerItem& item) -> bool {
        const std::wstring name_l = LowerWide(item.raw.display_name);
        const std::wstring target_fn = ExtractFileNameLower(item.raw.target_path);
        const std::wstring aumid_l = LowerWide(item.raw.aumid);
        const auto cat_it = cat_names_lower.find(item.category_id);
        const std::wstring_view cat_name_l =
            (cat_it != cat_names_lower.end()) ? std::wstring_view(cat_it->second) : std::wstring_view{};

        for (const auto& tok : search_tokens) {
            const bool hit =
                ContainsSubstr(name_l, tok) ||
                ContainsSubstr(item.pinyin_initials, tok) ||
                ContainsSubstr(target_fn, tok) ||
                ContainsSubstr(aumid_l, tok) ||
                ContainsSubstr(cat_name_l, tok);
            if (!hit) return false;
        }
        return true;
    };

    auto make_view = [&](size_t idx) -> SortableItemView {
        const AppDrawerItem& it = items_[idx];
        return SortableItemView{
            idx,
            &it,
            BuildNameSortKey(it.raw.display_name),
            ComputeSmartScore(it, effective_now),
        };
    };

    // -----------------------------------------------------------------------
    // Case 1: Active Search (matches across ALL categories, ignoring active tab)
    // -----------------------------------------------------------------------
    if (searching) {
        std::vector<SortableItemView> matched;
        matched.reserve(items_.size());
        for (size_t i = 0; i < items_.size(); ++i) {
            if (!state_.show_hidden && items_[i].hidden) continue;
            if (matches_search(items_[i])) {
                matched.push_back(make_view(i));
            }
        }
        SortViewsByMode(matched, state_.sort_mode, true);

        res.items.reserve(matched.size());
        if (!matched.empty()) {
            AppDrawerSection sec;
            sec.id = "all";
            sec.title = L"搜索结果";
            sec.alpha_key = 0;
            sec.item_indices.reserve(matched.size());
            for (const auto& v : matched) {
                sec.item_indices.push_back(res.items.size());
                res.items.push_back(*v.item);
            }
            res.sections.push_back(std::move(sec));
        }
        res.total_visible = res.items.size();
        return res;
    }

    // -----------------------------------------------------------------------
    // Case 2: GroupedByCat (Pinned section + non-empty Builtin & Custom sections)
    // -----------------------------------------------------------------------
    if (state_.view_mode == AppDrawerViewMode::GroupedByCat) {
        std::vector<SortableItemView> pinned;
        std::unordered_map<std::string, std::vector<SortableItemView>> by_cat;

        for (size_t i = 0; i < items_.size(); ++i) {
            if (!state_.show_hidden && items_[i].hidden) continue;
            if (items_[i].pinned) {
                pinned.push_back(make_view(i));
            } else {
                by_cat[items_[i].category_id].push_back(make_view(i));
            }
        }

        if (!pinned.empty()) {
            SortViewsByMode(pinned, state_.sort_mode, false);
            AppDrawerSection sec;
            sec.id = "pinned";
            sec.title = L"已固定";
            sec.alpha_key = kAppAlphaPinned;
            sec.item_indices.reserve(pinned.size());
            for (const auto& v : pinned) {
                sec.item_indices.push_back(res.items.size());
                res.items.push_back(*v.item);
            }
            res.sections.push_back(std::move(sec));
        }

        auto append_cat = [&](const AppDrawerCategory& cat) {
            const auto it = by_cat.find(cat.id);
            if (it == by_cat.end() || it->second.empty()) return;
            SortViewsByMode(it->second, state_.sort_mode, false);
            AppDrawerSection sec;
            sec.id = "cat:" + cat.id;
            sec.title = cat.name;
            sec.alpha_key = 0;
            sec.item_indices.reserve(it->second.size());
            for (const auto& v : it->second) {
                sec.item_indices.push_back(res.items.size());
                res.items.push_back(*v.item);
            }
            res.sections.push_back(std::move(sec));
        };

        for (const auto& cat : BuiltinAppDrawerCategories()) {
            append_cat(cat);
        }
        for (const auto& cat : state_.custom_categories) {
            append_cat(cat);
        }

        res.total_visible = res.items.size();
        return res;
    }

    // -----------------------------------------------------------------------
    // Case 3: GroupedByAlpha (Pinned section + A..Z & # sections + full rail)
    // -----------------------------------------------------------------------
    if (state_.view_mode == AppDrawerViewMode::GroupedByAlpha) {
        std::vector<SortableItemView> pinned;
        std::array<std::vector<SortableItemView>, 27> buckets;

        for (size_t i = 0; i < items_.size(); ++i) {
            if (!state_.show_hidden && items_[i].hidden) continue;
            if (items_[i].pinned) {
                pinned.push_back(make_view(i));
            } else {
                const int rank = AlphaBucketRank(items_[i].alpha_bucket);
                buckets[static_cast<size_t>(rank)].push_back(make_view(i));
            }
        }

        if (!pinned.empty()) {
            SortViewsByMode(pinned, state_.sort_mode, false);
            AppDrawerSection sec;
            sec.id = "pinned";
            sec.title = L"已固定";
            sec.alpha_key = kAppAlphaPinned;
            sec.item_indices.reserve(pinned.size());
            for (const auto& v : pinned) {
                sec.item_indices.push_back(res.items.size());
                res.items.push_back(*v.item);
            }
            res.sections.push_back(std::move(sec));
            res.active_alpha_keys.push_back(kAppAlphaPinned);
        }

        std::array<int, 27> order{};
        if (state_.sort_mode == AppDrawerSortMode::NameDesc) {
            for (int k = 0; k < 26; ++k) order[static_cast<size_t>(k)] = 25 - k;
            order[26] = 26; // '#' stays last
        } else {
            for (int k = 0; k < 27; ++k) order[static_cast<size_t>(k)] = k;
        }

        for (int rank : order) {
            auto& vec = buckets[static_cast<size_t>(rank)];
            if (vec.empty()) continue;
            SortViewsByMode(vec, state_.sort_mode, false);

            const wchar_t key = (rank < 26) ? static_cast<wchar_t>(L'A' + rank) : L'#';
            AppDrawerSection sec;
            sec.id = std::string("alpha:") + static_cast<char>(key);
            sec.title = std::wstring(1, key);
            sec.alpha_key = key;
            sec.item_indices.reserve(vec.size());
            for (const auto& v : vec) {
                sec.item_indices.push_back(res.items.size());
                res.items.push_back(*v.item);
            }
            res.sections.push_back(std::move(sec));
            res.active_alpha_keys.push_back(key);
        }

        res.total_visible = res.items.size();
        return res;
    }

    // -----------------------------------------------------------------------
    // Case 4: CategoryTabs (default)
    // -----------------------------------------------------------------------
    std::string effective_cat(active_category_id);
    if (effective_cat.empty() ||
        (effective_cat != kAppCatAll &&
         effective_cat != kAppCatPinned &&
         !IsValidCategoryId(effective_cat))) {
        effective_cat = std::string(kAppCatAll);
    }

    std::vector<SortableItemView> pinned;
    std::vector<SortableItemView> unpinned;

    for (size_t i = 0; i < items_.size(); ++i) {
        const AppDrawerItem& it = items_[i];
        if (!state_.show_hidden && it.hidden) continue;

        if (effective_cat == kAppCatPinned) {
            if (it.pinned) pinned.push_back(make_view(i));
            continue;
        }
        if (effective_cat != kAppCatAll && it.category_id != effective_cat) {
            continue;
        }
        if (it.pinned) {
            pinned.push_back(make_view(i));
        } else {
            unpinned.push_back(make_view(i));
        }
    }

    const bool alpha_rail_supported =
        (state_.sort_mode == AppDrawerSortMode::Smart ||
         state_.sort_mode == AppDrawerSortMode::NameAsc ||
         state_.sort_mode == AppDrawerSortMode::NameDesc);

    if (!pinned.empty()) {
        SortViewsByMode(pinned, state_.sort_mode, false);
        AppDrawerSection sec;
        sec.id = "pinned";
        sec.title = L"已固定";
        sec.alpha_key = kAppAlphaPinned;
        sec.item_indices.reserve(pinned.size());
        for (const auto& v : pinned) {
            sec.item_indices.push_back(res.items.size());
            res.items.push_back(*v.item);
        }
        res.sections.push_back(std::move(sec));
        if (alpha_rail_supported) {
            res.active_alpha_keys.push_back(kAppAlphaPinned);
        }
    }

    if (!unpinned.empty()) {
        SortViewsByMode(unpinned, state_.sort_mode, false);
        AppDrawerSection sec;
        if (effective_cat == kAppCatAll) {
            sec.id = "all";
            sec.title = L"全部应用";
        } else {
            sec.id = "cat:" + effective_cat;
            const auto cat = FindCategory(effective_cat);
            sec.title = cat ? cat->name : L"";
        }
        sec.alpha_key = 0;
        sec.item_indices.reserve(unpinned.size());

        std::array<bool, 27> seen_bucket{};
        for (const auto& v : unpinned) {
            sec.item_indices.push_back(res.items.size());
            res.items.push_back(*v.item);
            seen_bucket[static_cast<size_t>(AlphaBucketRank(v.item->alpha_bucket))] = true;
        }
        res.sections.push_back(std::move(sec));

        if (alpha_rail_supported) {
            if (state_.sort_mode == AppDrawerSortMode::NameDesc) {
                for (int k = 25; k >= 0; --k) {
                    if (seen_bucket[static_cast<size_t>(k)]) {
                        res.active_alpha_keys.push_back(static_cast<wchar_t>(L'A' + k));
                    }
                }
                if (seen_bucket[26]) res.active_alpha_keys.push_back(L'#');
            } else {
                for (int k = 0; k < 26; ++k) {
                    if (seen_bucket[static_cast<size_t>(k)]) {
                        res.active_alpha_keys.push_back(static_cast<wchar_t>(L'A' + k));
                    }
                }
                if (seen_bucket[26]) res.active_alpha_keys.push_back(L'#');
            }
        }
    } else if (effective_cat == kAppCatPinned && !pinned.empty() && alpha_rail_supported) {
        // Also populate letter keys on the Pinned tab for convenience.
        std::array<bool, 27> seen_bucket{};
        for (const auto& v : pinned) {
            seen_bucket[static_cast<size_t>(AlphaBucketRank(v.item->alpha_bucket))] = true;
        }
        if (state_.sort_mode == AppDrawerSortMode::NameDesc) {
            for (int k = 25; k >= 0; --k) {
                if (seen_bucket[static_cast<size_t>(k)]) {
                    res.active_alpha_keys.push_back(static_cast<wchar_t>(L'A' + k));
                }
            }
            if (seen_bucket[26]) res.active_alpha_keys.push_back(L'#');
        } else {
            for (int k = 0; k < 26; ++k) {
                if (seen_bucket[static_cast<size_t>(k)]) {
                    res.active_alpha_keys.push_back(static_cast<wchar_t>(L'A' + k));
                }
            }
            if (seen_bucket[26]) res.active_alpha_keys.push_back(L'#');
        }
    }

    res.total_visible = res.items.size();
    return res;
}

namespace {

// Lower is better: exact name, name prefix, initials prefix, word prefix, name substring,
// initials substring, then any other field (target file name, AUMID, category).
int SearchRelevanceRank(const AppDrawerItem& item, const std::vector<std::wstring>& tokens) {
    const std::wstring name_l = LowerWide(item.raw.display_name);
    int worst = 0;
    for (const auto& tok : tokens) {
        int rank = 6;
        if (name_l == tok) {
            rank = 0;
        } else if (name_l.compare(0, tok.size(), tok) == 0) {
            rank = 1;
        } else if (item.pinyin_initials.compare(0, tok.size(), tok) == 0) {
            rank = 2;
        } else {
            bool word_prefix = false;
            for (size_t pos = name_l.find(tok); pos != std::wstring::npos; pos = name_l.find(tok, pos + 1)) {
                if (pos == 0 || IsSpaceChar(name_l[pos - 1]) || name_l[pos - 1] == L'-' ||
                    name_l[pos - 1] == L'_' || name_l[pos - 1] == L'.') {
                    word_prefix = true;
                    break;
                }
            }
            if (word_prefix) {
                rank = 3;
            } else if (ContainsSubstr(name_l, tok)) {
                rank = 4;
            } else if (ContainsSubstr(item.pinyin_initials, tok)) {
                rank = 5;
            }
        }
        worst = std::max(worst, rank);
    }
    return worst;
}

} // namespace

AppDrawerQueryResult AppDrawerCatalog::QueryDrawer(std::string_view active_category_id,
                                                   std::wstring_view search_query,
                                                   int64_t now_utc) const {
    const int64_t effective_now = (now_utc > 0) ? now_utc : static_cast<int64_t>(std::time(nullptr));
    const std::vector<std::wstring> tokens = SplitSearchTokens(search_query);

    if (!tokens.empty()) {
        AppDrawerQueryResult res = Query(active_category_id, search_query, effective_now);
        if (res.sections.size() != 1) return res;
        std::vector<size_t> order(res.items.size());
        std::vector<int> ranks(res.items.size());
        for (size_t i = 0; i < order.size(); ++i) {
            order[i] = i;
            ranks[i] = SearchRelevanceRank(res.items[i], tokens);
        }
        std::stable_sort(order.begin(), order.end(),
                         [&ranks](size_t a, size_t b) { return ranks[a] < ranks[b]; });
        std::vector<AppDrawerItem> sorted;
        sorted.reserve(res.items.size());
        for (size_t idx : order) sorted.push_back(std::move(res.items[idx]));
        res.items = std::move(sorted);
        auto& sec = res.sections[0];
        for (size_t i = 0; i < sec.item_indices.size(); ++i) sec.item_indices[i] = i;
        return res;
    }

    if (state_.view_mode != AppDrawerViewMode::CategoryTabs) {
        return Query(active_category_id, search_query, effective_now);
    }

    AppDrawerQueryResult res;
    res.hidden_count = HiddenCount();

    std::string effective_cat(active_category_id);
    if (effective_cat.empty() ||
        (effective_cat != kAppCatAll && effective_cat != kAppCatPinned &&
         !IsValidCategoryId(effective_cat))) {
        effective_cat = std::string(kAppCatAll);
    }
    const bool is_all = (effective_cat == kAppCatAll);

    std::vector<SortableItemView> views;
    for (size_t i = 0; i < items_.size(); ++i) {
        const AppDrawerItem& it = items_[i];
        if (!state_.show_hidden && it.hidden) continue;
        if (effective_cat == kAppCatPinned) {
            if (!it.pinned) continue;
        } else if (!is_all && it.category_id != effective_cat) {
            continue;
        }
        views.push_back(SortableItemView{i, &it, BuildNameSortKey(it.raw.display_name),
                                         ComputeSmartScore(it, effective_now)});
    }

    // The "all" grid is a plain name-ordered list (pins live in the frequent row);
    // an explicit non-Smart sort mode is still honoured.
    const AppDrawerSortMode grid_mode =
        (is_all && state_.sort_mode == AppDrawerSortMode::Smart) ? AppDrawerSortMode::NameAsc
                                                                 : state_.sort_mode;
    std::vector<SortableItemView> grid = views;
    SortViewsByMode(grid, grid_mode, !is_all);

    std::vector<size_t> source_to_result(items_.size(), static_cast<size_t>(-1));
    if (!grid.empty()) {
        AppDrawerSection sec;
        if (is_all) {
            sec.id = "all";
            sec.title = L"全部应用";
        } else if (effective_cat == kAppCatPinned) {
            sec.id = "pinned";
            sec.title = L"已固定";
        } else {
            sec.id = "cat:" + effective_cat;
            const auto cat = FindCategory(effective_cat);
            sec.title = cat ? cat->name : L"";
        }
        sec.item_indices.reserve(grid.size());
        for (const auto& v : grid) {
            source_to_result[v.source_index] = res.items.size();
            sec.item_indices.push_back(res.items.size());
            res.items.push_back(*v.item);
        }
        res.sections.push_back(std::move(sec));
    }

    if (is_all) {
        std::vector<SortableItemView> by_use = views;
        SortViewsByMode(by_use, AppDrawerSortMode::Smart, true);
        for (const auto& v : by_use) {
            if (res.frequent_indices.size() >= kAppDrawerFrequentCount) break;
            const bool used = v.item->launch_count > 0 || v.item->last_launched_utc > 0;
            if (!v.item->pinned && !used) break; // used apps sort ahead of unused ones
            res.frequent_indices.push_back(source_to_result[v.source_index]);
        }
    }

    res.total_visible = res.items.size();
    return res;
}

// ---------------------------------------------------------------------------
// State Mutations
// ---------------------------------------------------------------------------

bool AppDrawerCatalog::SetSortMode(AppDrawerSortMode mode) {
    if (state_.sort_mode == mode) return false;
    state_.sort_mode = mode;
    return true;
}

bool AppDrawerCatalog::SetViewMode(AppDrawerViewMode mode) {
    if (state_.view_mode == mode) return false;
    state_.view_mode = mode;
    return true;
}

bool AppDrawerCatalog::SetShowHidden(bool show_hidden) {
    if (state_.show_hidden == show_hidden) return false;
    state_.show_hidden = show_hidden;
    return true;
}

bool AppDrawerCatalog::SetLastCategory(std::string_view category_id) {
    if (category_id != kAppCatAll &&
        category_id != kAppCatPinned &&
        !IsValidCategoryId(category_id)) {
        return false;
    }
    if (state_.last_category == category_id) return false;
    state_.last_category = std::string(category_id);
    return true;
}

bool AppDrawerCatalog::TogglePinned(std::wstring_view app_id) {
    const std::wstring norm_id = NormalizeAppId(app_id);
    if (norm_id.empty()) return false;
    bool currently_pinned = false;
    if (const auto it = state_.overrides.find(norm_id); it != state_.overrides.end()) {
        currently_pinned = it->second.pinned;
    }
    return SetPinned(norm_id, !currently_pinned);
}

bool AppDrawerCatalog::SetPinned(std::wstring_view app_id, bool pinned) {
    const std::wstring norm_id = NormalizeAppId(app_id);
    if (norm_id.empty()) return false;

    const auto existing = state_.overrides.find(norm_id);
    if (existing == state_.overrides.end()) {
        if (!pinned) return false;
        AppDrawerOverride ov;
        ov.pinned = true;
        state_.overrides.emplace(norm_id, std::move(ov));
    } else {
        if (existing->second.pinned == pinned) return false;
        existing->second.pinned = pinned;
        PruneOverrideIfDefault(norm_id);
    }

    if (const auto idx_it = id_to_index_.find(norm_id); idx_it != id_to_index_.end()) {
        items_[idx_it->second].pinned = pinned;
    }
    return true;
}

bool AppDrawerCatalog::SetHidden(std::wstring_view app_id, bool hidden) {
    const std::wstring norm_id = NormalizeAppId(app_id);
    if (norm_id.empty()) return false;

    const auto existing = state_.overrides.find(norm_id);
    if (existing == state_.overrides.end()) {
        if (!hidden) return false;
        AppDrawerOverride ov;
        ov.hidden = true;
        state_.overrides.emplace(norm_id, std::move(ov));
    } else {
        if (existing->second.hidden == hidden) return false;
        existing->second.hidden = hidden;
        PruneOverrideIfDefault(norm_id);
    }

    if (const auto idx_it = id_to_index_.find(norm_id); idx_it != id_to_index_.end()) {
        items_[idx_it->second].hidden = hidden;
    }
    return true;
}

bool AppDrawerCatalog::SetManualCategory(std::wstring_view app_id, std::string_view category_id) {
    const std::wstring norm_id = NormalizeAppId(app_id);
    if (norm_id.empty() || !IsValidCategoryId(category_id)) return false;

    auto& ov = state_.overrides[norm_id];
    if (ov.manual_category_id == category_id) return false;
    ov.manual_category_id = std::string(category_id);

    if (const auto idx_it = id_to_index_.find(norm_id); idx_it != id_to_index_.end()) {
        auto& item = items_[idx_it->second];
        item.category_id = ov.manual_category_id;
        item.has_manual_category = true;
    }
    return true;
}

bool AppDrawerCatalog::ClearManualCategory(std::wstring_view app_id) {
    const std::wstring norm_id = NormalizeAppId(app_id);
    if (norm_id.empty()) return false;

    const auto it = state_.overrides.find(norm_id);
    if (it == state_.overrides.end() || it->second.manual_category_id.empty()) {
        return false;
    }
    it->second.manual_category_id.clear();
    PruneOverrideIfDefault(norm_id);

    if (const auto idx_it = id_to_index_.find(norm_id); idx_it != id_to_index_.end()) {
        auto& item = items_[idx_it->second];
        item.category_id = item.auto_category_id;
        item.has_manual_category = false;
    }
    return true;
}

bool AppDrawerCatalog::RecordLaunch(std::wstring_view app_id, int64_t now_utc) {
    const std::wstring norm_id = NormalizeAppId(app_id);
    if (norm_id.empty()) return false;

    const int64_t ts = (now_utc > 0) ? now_utc : static_cast<int64_t>(std::time(nullptr));
    auto& ov = state_.overrides[norm_id];
    if (ov.launch_count < std::numeric_limits<uint32_t>::max()) {
        ++ov.launch_count;
    }
    if (ts > ov.last_launched_utc) {
        ov.last_launched_utc = ts;
    }

    if (const auto idx_it = id_to_index_.find(norm_id); idx_it != id_to_index_.end()) {
        auto& item = items_[idx_it->second];
        item.launch_count = ov.launch_count;
        item.last_launched_utc = ov.last_launched_utc;
    }
    return true;
}

std::string AppDrawerCatalog::CreateCustomCategory(std::wstring_view name) {
    const std::wstring clean = SanitizeCategoryName(name);
    if (clean.empty()) return {};

    if (state_.next_custom_id == 0) state_.next_custom_id = 1;
    std::string id;
    for (;;) {
        id = std::string(kAppCustomCategoryPrefix) + std::to_string(state_.next_custom_id++);
        if (!IsValidCategoryId(id)) break;
    }

    int next_order = 100;
    for (const auto& cat : state_.custom_categories) {
        next_order = std::max(next_order, cat.sort_order + 10);
    }

    AppDrawerCategory cat;
    cat.id = id;
    cat.name = clean;
    cat.glyph = L'\xE8EC';
    cat.builtin = false;
    cat.sort_order = next_order;
    state_.custom_categories.push_back(std::move(cat));
    return id;
}

bool AppDrawerCatalog::RenameCustomCategory(std::string_view category_id,
                                            std::wstring_view new_name) {
    const std::wstring clean = SanitizeCategoryName(new_name);
    if (clean.empty() || !IsCustomAppDrawerCategory(category_id)) return false;

    for (auto& cat : state_.custom_categories) {
        if (cat.id == category_id) {
            if (cat.name == clean) return false;
            cat.name = clean;
            return true;
        }
    }
    return false;
}

bool AppDrawerCatalog::DeleteCustomCategory(std::string_view category_id) {
    if (!IsCustomAppDrawerCategory(category_id)) return false;

    const auto it = std::find_if(state_.custom_categories.begin(), state_.custom_categories.end(),
                                 [category_id](const AppDrawerCategory& c) {
        return c.id == category_id;
    });
    if (it == state_.custom_categories.end()) return false;

    state_.custom_categories.erase(it);

    // Clear manual category overrides pointing to the deleted custom category.
    for (auto ov_it = state_.overrides.begin(); ov_it != state_.overrides.end();) {
        if (ov_it->second.manual_category_id == category_id) {
            ov_it->second.manual_category_id.clear();
            if (IsDefaultOverride(ov_it->second)) {
                ov_it = state_.overrides.erase(ov_it);
                continue;
            }
        }
        ++ov_it;
    }

    if (state_.last_category == category_id) {
        state_.last_category = std::string(kAppCatAll);
    }

    RebuildItems();
    return true;
}

bool AppDrawerCatalog::ResetAllCategories() {
    bool changed = false;

    if (!state_.custom_categories.empty()) {
        state_.custom_categories.clear();
        changed = true;
    }

    for (auto ov_it = state_.overrides.begin(); ov_it != state_.overrides.end();) {
        if (!ov_it->second.manual_category_id.empty()) {
            ov_it->second.manual_category_id.clear();
            changed = true;
            if (IsDefaultOverride(ov_it->second)) {
                ov_it = state_.overrides.erase(ov_it);
                continue;
            }
        }
        ++ov_it;
    }

    if (IsCustomAppDrawerCategory(state_.last_category)) {
        state_.last_category = std::string(kAppCatAll);
        changed = true;
    }

    if (changed) {
        RebuildItems();
    }
    return changed;
}

} // namespace pulse::desktop::model
