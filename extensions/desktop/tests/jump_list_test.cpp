// jump_list_test.cpp - the Dock menu's jump list: reading Windows' own jump list records.
#include "host/live/jump_list.h"

#include <cstdio>
#include <cstring>

using namespace pulse::desktop::live;

namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}

template <typename T>
void Put(std::vector<BYTE>& out, size_t at, T value) {
    if (out.size() < at + sizeof(T)) out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}

// One DestList entry in the Windows 10/11 layout.
void AddEntry(std::vector<BYTE>& out, const std::wstring& path, int pin, int64_t last, int store) {
    const size_t at = out.size();
    out.resize(at + 130 + path.size() * 2 + 4 + static_cast<size_t>(store), 0);
    Put<int64_t>(out, at + 100, last);
    Put<int>(out, at + 108, pin);
    Put<short>(out, at + 128, static_cast<short>(path.size()));
    std::memcpy(out.data() + at + 130, path.data(), path.size() * 2);
    Put<int>(out, at + 130 + path.size() * 2, store);
}

void AddCounted(std::vector<BYTE>& out, const std::wstring& text) {
    const size_t at = out.size();
    Put<uint16_t>(out, at, static_cast<uint16_t>(text.size()));
    out.resize(at + 2 + text.size() * 2);
    std::memcpy(out.data() + at + 2, text.data(), text.size() * 2);
}
} // namespace

int main() {
    std::vector<BYTE> dest(32, 0);
    AddEntry(dest, L"C:\\Work\\report.docx", -1, 200, 0);
    AddEntry(dest, L"D:\\Code\\pulse", 1, 100, 12);
    AddEntry(dest, L"\\\\nas\\share\\plan.xlsx", -1, 300, 3);
    const std::vector<DestEntry> entries = ParseDestList(dest);
    Check(entries.size() == 3, "every entry of the DestList is read, whatever its trailing store size");
    Check(entries.size() == 3 && entries[0].path == L"C:\\Work\\report.docx" && entries[0].pin == -1 && entries[0].last == 200,
          "an entry carries its path, pin position and last use");
    Check(entries.size() == 3 && entries[1].path == L"D:\\Code\\pulse" && entries[1].pin == 1, "a pinned entry keeps its order");
    Check(entries.size() == 3 && entries[2].path == L"\\\\nas\\share\\plan.xlsx", "an entry after a non-empty store is found");

    std::vector<BYTE> truncated = dest;
    truncated.resize(truncated.size() - 5);
    Check(ParseDestList(truncated).size() == 2, "a cut-off last entry is dropped, not read past the end");
    Check(ParseDestList(std::vector<BYTE>(16, 0)).empty(), "a stream shorter than its header has no entries");
    std::vector<BYTE> bogus(32, 0);
    AddEntry(bogus, L"C:\\x", 0, 0, 0);
    Put<int>(bogus, 32 + 130 + 8, 1 << 30);
    Check(ParseDestList(bogus).empty(), "a store size past the end stops the walk");

    // A shell link with a name, working directory and arguments (unicode strings, no id list, no link info).
    std::vector<BYTE> link(0x4C, 0);
    Put<uint32_t>(link, 0, 0x4C);
    Put<uint32_t>(link, 20, 0x4u | 0x10u | 0x20u | 0x80u);
    AddCounted(link, L"新建无痕窗口");
    AddCounted(link, L"C:\\Apps");
    AddCounted(link, L"--incognito");
    LinkStrings strings;
    Check(ParseLinkStrings(link.data(), link.size(), strings) && strings.name == L"新建无痕窗口" &&
              strings.work_dir == L"C:\\Apps" && strings.args == L"--incognito" && strings.relative.empty(),
          "a task's name, working directory and arguments come from the link's strings");
    std::vector<BYTE> with_ids(0x4C, 0);
    Put<uint32_t>(with_ids, 0, 0x4C);
    Put<uint32_t>(with_ids, 20, 0x1u | 0x4u | 0x80u);
    Put<uint16_t>(with_ids, 0x4C, 6);
    with_ids.resize(0x4C + 2 + 6, 0);
    AddCounted(with_ids, L"Code");
    LinkStrings after_ids;
    Check(ParseLinkStrings(with_ids.data(), with_ids.size(), after_ids) && after_ids.name == L"Code",
          "the item id list is skipped before the strings");
    std::vector<BYTE> short_link = link;
    short_link.resize(0x4C + 4);
    LinkStrings partial;
    Check(!ParseLinkStrings(short_link.data(), short_link.size(), partial), "a cut-off string is refused");
    Check(!ParseLinkStrings(dest.data(), dest.size(), partial), "a buffer that is not a link is refused");

    Check(IsWorkspaceFile(L"D:\\Code\\pulse.code-workspace") && IsWorkspaceFile(L"D:\\x\\App.SLN") &&
              !IsWorkspaceFile(L"D:\\x\\notes.txt") && !IsWorkspaceFile(L"D:\\proj.sln\\readme"),
          "workspaces are told by their extension, not a folder's");
    Check(IsRemotePath(L"\\\\nas\\share\\a.txt") && IsRemotePath(L"\\\\?\\UNC\\nas\\share") &&
              IsRemotePath(L"//nas/share") && !IsRemotePath(L"C:\\Windows") && !IsRemotePath(L"\\\\?\\C:\\Windows"),
          "network shares are known without asking the network");

    std::printf("\n%d/%d passed\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
