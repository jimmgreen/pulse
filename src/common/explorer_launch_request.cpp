#include "explorer_launch_request.h"
#include <shellapi.h>
#include <cwctype>
#include <memory>
#include <vector>
namespace pulse::explorer_launch {
namespace {
int Hex(wchar_t ch) {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
    if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
    return -1;
}
bool DecodeUrl(std::wstring_view raw, std::wstring& decoded) {
    decoded.clear();
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] != L'%') { decoded += raw[i++]; continue; }
        std::string bytes;
        while (i < raw.size() && raw[i] == L'%') {
            if (i + 2 >= raw.size() || Hex(raw[i + 1]) < 0 || Hex(raw[i + 2]) < 0) return false;
            const char byte = static_cast<char>((Hex(raw[i + 1]) << 4) | Hex(raw[i + 2]));
            if (!byte) return false;
            bytes += byte; i += 3;
        }
        const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
        if (!size) return false;
        std::wstring part(static_cast<size_t>(size), L'\0');
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), part.data(), size)) return false;
        decoded += part;
    }
    return true;
}
bool RawArguments(std::wstring_view command, std::vector<std::wstring_view>& out) {
    size_t at = 0;
    while (at < command.size()) {
        while (at < command.size() && (command[at] == L' ' || command[at] == L'\t')) ++at;
        if (at == command.size()) break;
        const size_t begin = at;
        bool quoted = false;
        size_t slashes = 0;
        for (; at < command.size(); ++at) {
            const wchar_t ch = command[at];
            if (!quoted && (ch == L' ' || ch == L'\t')) break;
            if (ch == L'"' && !(slashes % 2)) quoted = !quoted;
            slashes = ch == L'\\' ? slashes + 1 : 0;
        }
        // A literal trailing backslash from a quoted folder template can
        // escape the closing quote. Validate the exact operand below.
        if (quoted && !command.substr(begin, at - begin).ends_with(L"\\\"")) return false;
        out.push_back(command.substr(begin, at - begin));
    }
    return true;
}
bool DriveAbsolute(std::wstring_view path) {
    return path.size() >= 3 && ((path[0] >= L'A' && path[0] <= L'Z') ||
        (path[0] >= L'a' && path[0] <= L'z')) && path[1] == L':' && path[2] == L'\\';
}
bool ValidPathText(std::wstring_view path) {
    if (path.find_first_of(L"\"<>|?*") != path.npos || path.find(L':', 2) != path.npos) return false;
    for (const auto ch : path) if (ch < 32) return false;
    return true;
}

// Explorer switches may share one argument with the target, or be
// separated by spaces. /root and other namespace-changing options cannot
// be represented by a single folder or selection.
enum class Switch { None, NewWindow, Explore, Select };
Switch LeadingSwitch(std::wstring_view token) {
    if (token.empty() || token.front() != L'/') return Switch::None;
    const auto comma = token.find(L',');
    const auto name = token.substr(0, comma);
    if (name.size() == 2 && name.front() == L'/') {
        if (name[1] == L'e' || name[1] == L'E') return Switch::Explore;
        if (name[1] == L'n' || name[1] == L'N') return Switch::NewWindow;
    }
    if (name.size() == 7 && !_wcsnicmp(name.data(), L"/select", 7)) return Switch::Select;
    return Switch::None;
}

struct Modifiers {
    bool select = false, explore = false, new_window = false;
    bool Take(Switch flag) {
        if (select || (flag == Switch::Explore && explore) || (flag == Switch::NewWindow && new_window))
            return false;
        if (flag == Switch::Select) select = true;
        if (flag == Switch::Explore) explore = true;
        if (flag == Switch::NewWindow) new_window = true;
        return true;
    }
};

browse::Match ParseOperands(std::wstring_view command, int count, const wchar_t* const* args,
                           const wchar_t* working_directory, browse::Request& out);
browse::Match ResolveOperand(std::wstring value, bool select, const wchar_t* working_directory, browse::Request& out);
}
std::wstring Quote(std::wstring_view value) {
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        result.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        result += ch; slashes = 0;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}
std::wstring SystemExplorer() {
    wchar_t path[32768]{};
    const UINT size = GetWindowsDirectoryW(path, ARRAYSIZE(path));
    return size && size < ARRAYSIZE(path) ? std::wstring(path, size) + L"\\explorer.exe" : L"";
}
browse::Match Classify(const wchar_t* application, const wchar_t* command, DWORD flags,
                       const wchar_t* working_directory, browse::Request& out) {
    using browse::Match;
    out = {};
    // Electron adds CREATE_NO_WINDOW even to visible GUI execFile calls.
    // Both Explorer and our bridge are GUI-subsystem executables; preserve this
    // no-console flag unchanged, without admitting debugging/suspended launches.
    constexpr DWORD allowed = CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW;
    if (!command || !*command) return Match::Unrelated;
    int count = 0;
    wchar_t** args = CommandLineToArgvW(command, &count);
    if (!args) return application && *application &&
        !_wcsicmp(application, SystemExplorer().c_str()) ? Match::Unsupported : Match::Unrelated;
    const auto free_args = [](wchar_t** value) { LocalFree(value); };
    const std::unique_ptr<wchar_t*, decltype(free_args)> owned_args(args, free_args);
    if (!count) return Match::Unrelated;
    const wchar_t* image = application && *application ? application : args[0];
    // Basename matching is not identity: a cwd/PATH impostor stays untouched.
    const auto explorer = SystemExplorer();
    if (explorer.empty() || _wcsicmp(image, explorer.c_str())) return Match::Unrelated;
    // Explorer without a browsing operand can initialize the desktop shell.
    if (count == 1) return Match::Unrelated;
    if (flags & ~allowed) return Match::Unsupported;
    return ParseOperands(command, count, args, working_directory, out);
}

browse::Match ClassifyManagerArguments(std::wstring_view command, int argc,
                                      const wchar_t* const* argv, browse::Request& out) {
    out = {};
    if (!argv || argc < 2 || !argv[1]) return browse::Match::Unrelated;
    // A rooted Explorer tree cannot be represented by an ordinary open.
    if (!_wcsnicmp(argv[1], L"/root,", 6) || (argc > 2 && !_wcsicmp(argv[1], L"/root")))
        return browse::Match::Unsupported;
    if (LeadingSwitch(argv[1]) == Switch::None && _wcsnicmp(argv[1], L"file:", 5))
        return browse::Match::Unrelated;
    return ParseOperands(command, argc, argv, nullptr, out);
}

browse::Match ClassifyShellParameters(std::wstring_view parameters, browse::Request& out) {
    out = {};
    Modifiers flags;
    const auto end = parameters.find_last_not_of(L" \t");
    if (end == parameters.npos) return browse::Match::Unsupported;
    parameters = parameters.substr(0, end + 1);
    for (;;) {
        parameters.remove_prefix(parameters.find_first_not_of(L" \t"));
        const auto word = parameters.substr(0, parameters.find_first_of(L" \t"));
        const auto flag = LeadingSwitch(word);
        if (flag == Switch::None) break;
        if (!flags.Take(flag)) return browse::Match::Unsupported;
        const auto comma = word.find(L',');
        parameters.remove_prefix(comma == word.npos ? word.size() : comma + 1);
        if (parameters.empty()) return browse::Match::Unsupported;
    }
    if (parameters.size() >= 2 && parameters.front() == L'"' && parameters.back() == L'"') {
        parameters.remove_prefix(1);
        parameters.remove_suffix(1);
    } else if (parameters.find(L',') != parameters.npos || parameters.find(L" /") != parameters.npos) {
        return browse::Match::Unsupported;
    }
    if (parameters.empty()) return browse::Match::Unsupported;
    return ResolveOperand(std::wstring(parameters), flags.select, nullptr, out);
}

namespace {
browse::Match ParseOperands(std::wstring_view command, int count, const wchar_t* const* args,
                           const wchar_t* working_directory, browse::Request& out) {
    using browse::Match;
    std::vector<std::wstring_view> raw;
    if (!RawArguments(command, raw) || raw.size() != static_cast<size_t>(count)) return Match::Unsupported;
    Modifiers flags;
    int operand = 1;
    std::wstring_view token = args[operand];
    auto raw_operand = raw[operand];
    for (;;) {
        const auto flag = LeadingSwitch(token);
        if (flag == Switch::None) break;
        if (!flags.Take(flag)) return Match::Unsupported;
        const auto comma = token.find(L',');
        if (comma != token.npos && comma + 1 < token.size()) {
            // Keep the raw quotes on just the operand for comma validation.
            if (raw_operand.starts_with(token.substr(0, comma + 1))) raw_operand.remove_prefix(comma + 1);
            token.remove_prefix(comma + 1);
        } else {
            if (++operand >= count || !args[operand]) return Match::Unsupported;
            token = args[operand];
            raw_operand = raw[operand];
        }
    }
    if (count != operand + 1 || token.empty()) return Match::Unsupported;
    std::wstring value(token);
    if (!flags.select && value.back() == L'"' && raw_operand.starts_with(L'"') && raw_operand.ends_with(L"\\\"")) {
        value.back() = L'\\';
        if (raw_operand.substr(1, raw_operand.size() - 2) != value) return Match::Unsupported;
        return ResolveOperand(std::move(value), false, working_directory, out);
    }
    // Commas are literal only inside a separately quoted path operand. Quoting
    // the entire /select,token does not disambiguate Explorer's comma grammar.
    if (value.find(L',') != value.npos && raw_operand != Quote(value)) return Match::Unsupported;
    return ResolveOperand(std::move(value), flags.select, working_directory, out);
}

browse::Match ResolveOperand(std::wstring value, bool select, const wchar_t* working_directory, browse::Request& out) {
    using browse::Match;
    if (value.front() == L'/' || value.front() == L'-' || value.starts_with(L"::") ||
        !_wcsnicmp(value.c_str(), L"shell:", 6)) return Match::Unsupported;
    bool url = false;
    if (value.size() >= 8 && !_wcsnicmp(value.c_str(), L"file:///", 8)) {
        url = true;
        if (value.find_first_of(L"?#") != std::wstring::npos) return Match::Unsupported;
        std::wstring decoded;
        if (!DecodeUrl(std::wstring_view(value).substr(8), decoded)) return Match::Unsupported;
        value = std::move(decoded);
    } else if (!_wcsnicmp(value.c_str(), L"file:", 5)) {
        return Match::Unsupported;
    }
    for (auto& ch : value) if (ch == L'/') ch = L'\\';
    if (value.empty() || value.starts_with(L"\\\\") || !ValidPathText(value)) return Match::Unsupported;
    if (!DriveAbsolute(value)) {
        if (url || value.find(L':') != value.npos || !working_directory || !*working_directory)
            return Match::Unsupported;
        std::wstring cwd = working_directory;
        for (auto& ch : cwd) if (ch == L'/') ch = L'\\';
        if (!DriveAbsolute(cwd) || !ValidPathText(cwd)) return Match::Unsupported;
        value = value.front() == L'\\' ? cwd.substr(0, 2) + value : cwd + L"\\" + value;
        const DWORD size = GetFullPathNameW(value.c_str(), 0, nullptr, nullptr);
        if (!size) return Match::Unsupported;
        std::wstring absolute(size, L'\0');
        const DWORD length = GetFullPathNameW(value.c_str(), size, absolute.data(), nullptr);
        if (!length || length >= size) return Match::Unsupported;
        absolute.resize(length); value = std::move(absolute);
    }
    out.intent = select ? browse::Intent::Reveal : browse::Intent::OpenFolder;
    out.path = std::move(value);
    return Match::Supported;
}
}
bool Resolve(const wchar_t* application, const wchar_t* command, DWORD flags, Request& out) {
    out = {};
    browse::Request request;
    if (Classify(application, command, flags, nullptr, request) != browse::Match::Supported) return false;
    out.select = request.intent == browse::Intent::Reveal;
    out.path = std::move(request.path);
    return true;
}
}
