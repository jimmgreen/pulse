#include "shell_integration_registry.h"
#include "../common/shell_open_entry.h"

#include <shlwapi.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <string_view>
#include <vector>

namespace pulse::app {
#ifdef PULSE_INTEGRATION_TEST
static thread_local IntegrationWriteHook write_hook = nullptr;
void SetIntegrationWriteHookForTesting(IntegrationWriteHook hook) { write_hook = hook; }
#endif
namespace {

// Only integration mutations record failures. The first failure explains the result.
thread_local bool t_recording = false;
thread_local ShellIntegrationFailure t_failure;

void Fail(ShellIntegrationFailureKind kind, const std::wstring& key = {}, const std::wstring& name = {},
          long status = 0) {
    if (!t_recording || t_failure.kind != ShellIntegrationFailureKind::None) return;
    t_failure.kind = kind;
    t_failure.key = key;
    t_failure.name = name;
    t_failure.status = status;
}

constexpr wchar_t kBackupRoot[] = L"Software\\Pulse\\ShellIntegration\\Backups\\v1\\";
constexpr DWORD kSnapshotMagic = 0x31534950; // PIS1; one atomic REG_BINARY value per group.

struct Recording {
    Recording() { t_recording = true; }
    ~Recording() { t_recording = false; }
};

struct Value {
    bool known = true;
    bool exists = false;
    DWORD type = REG_NONE;
    std::vector<BYTE> bytes;
    bool operator==(const Value&) const = default;
};
struct Binding { std::wstring key; std::wstring name; Value desired; };
struct Snapshot { std::vector<Value> before; std::vector<Value> written; };

bool SameValue(const Value& a, const Value& b) {
    return a.exists == b.exists && (!a.exists || (a.type == b.type && a.bytes == b.bytes));
}

Value String(const std::wstring& text) {
    Value value;
    value.exists = true;
    value.type = REG_SZ;
    value.bytes.resize((text.size() + 1) * sizeof(wchar_t));
    std::memcpy(value.bytes.data(), text.c_str(), value.bytes.size());
    return value;
}

std::wstring Text(const Value& value) {
    if (!value.exists || (value.type != REG_SZ && value.type != REG_EXPAND_SZ) ||
        value.bytes.size() % sizeof(wchar_t)) return {};
    std::wstring text(value.bytes.size() / sizeof(wchar_t), L'\0');
    if (!text.empty()) std::memcpy(text.data(), value.bytes.data(), value.bytes.size());
    while (!text.empty() && text.back() == L'\0') text.pop_back();
    return text;
}

bool Read(const std::wstring& key, const std::wstring& name, Value& value, HKEY root = HKEY_CURRENT_USER) {
    value = {};
    HKEY handle = nullptr;
    LONG status = RegOpenKeyExW(root, key.c_str(), 0, KEY_QUERY_VALUE, &handle);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return true;
    if (status != ERROR_SUCCESS) { Fail(ShellIntegrationFailureKind::ReadError, key, name, status); return false; }
    DWORD size = 0;
    status = RegQueryValueExW(handle, name.c_str(), nullptr, &value.type, nullptr, &size);
    if (status == ERROR_FILE_NOT_FOUND) { RegCloseKey(handle); value = {}; return true; }
    if (status != ERROR_SUCCESS || size > 8 * 1024 * 1024) {
        RegCloseKey(handle);
        Fail(ShellIntegrationFailureKind::ReadError, key, name, status);
        return false;
    }
    value.bytes.resize(size);
    status = RegQueryValueExW(handle, name.c_str(), nullptr, &value.type,
                             value.bytes.empty() ? nullptr : value.bytes.data(), &size);
    RegCloseKey(handle);
    if (status != ERROR_SUCCESS) { Fail(ShellIntegrationFailureKind::ReadError, key, name, status); return false; }
    value.bytes.resize(size);
    value.exists = true;
    return true;
}

bool Write(const std::wstring& key, const std::wstring& name, const Value& value) {
#ifdef PULSE_INTEGRATION_TEST
    if (write_hook && !write_hook(key, name)) {
        Fail(ShellIntegrationFailureKind::WriteError, key, name, ERROR_WRITE_FAULT);
        return false;
    }
#endif
    HKEY handle = nullptr;
    LONG status = value.exists
        ? RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &handle, nullptr)
        : RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_SET_VALUE, &handle);
    if (!value.exists && (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND)) return true;
    auto denied = [&](LONG code) {
        Fail(code == ERROR_ACCESS_DENIED ? ShellIntegrationFailureKind::AccessDenied
                                         : ShellIntegrationFailureKind::WriteError, key, name, code);
        return false;
    };
    if (status != ERROR_SUCCESS) return denied(status);
    status = value.exists
        ? RegSetValueExW(handle, name.c_str(), 0, value.type, value.bytes.empty() ? nullptr : value.bytes.data(),
                         static_cast<DWORD>(value.bytes.size()))
        : RegDeleteValueW(handle, name.c_str());
    RegCloseKey(handle);
    if (!value.exists && status == ERROR_FILE_NOT_FOUND) status = ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return denied(status);
    Value actual;
    if (!Read(key, name, actual)) return false;
    if (!SameValue(actual, value)) {
        // The call succeeded but the value is not there: something undid it.
        Fail(ShellIntegrationFailureKind::Reverted, key, name, 0);
        return false;
    }
    return true;
}

void Put(std::vector<BYTE>& bytes, DWORD number) {
    const size_t offset = bytes.size();
    bytes.resize(offset + sizeof(number));
    std::memcpy(bytes.data() + offset, &number, sizeof(number));
}
bool Take(const std::vector<BYTE>& bytes, size_t& offset, DWORD& number) {
    if (offset > bytes.size() || bytes.size() - offset < sizeof(number)) return false;
    std::memcpy(&number, bytes.data() + offset, sizeof(number));
    offset += sizeof(number);
    return true;
}
Value Encode(const Snapshot& snapshot) {
    Value encoded;
    encoded.exists = true;
    encoded.type = REG_BINARY;
    Put(encoded.bytes, kSnapshotMagic);
    Put(encoded.bytes, static_cast<DWORD>(snapshot.before.size()));
    for (size_t i = 0; i < snapshot.before.size(); ++i) {
        for (const Value* value : {&snapshot.before[i], &snapshot.written[i]}) {
            Put(encoded.bytes, (value->known ? 2u : 0u) | (value->exists ? 1u : 0u));
            Put(encoded.bytes, value->type);
            Put(encoded.bytes, static_cast<DWORD>(value->bytes.size()));
            encoded.bytes.insert(encoded.bytes.end(), value->bytes.begin(), value->bytes.end());
        }
    }
    return encoded;
}
bool Decode(const Value& encoded, size_t count, Snapshot& snapshot) {
    if (!encoded.exists || encoded.type != REG_BINARY) return false;
    size_t offset = 0;
    DWORD magic = 0, stored_count = 0;
    if (!Take(encoded.bytes, offset, magic) || magic != kSnapshotMagic ||
        !Take(encoded.bytes, offset, stored_count) || stored_count != count) return false;
    snapshot.before.resize(count);
    snapshot.written.resize(count);
    for (size_t i = 0; i < count; ++i) {
        for (Value* value : {&snapshot.before[i], &snapshot.written[i]}) {
            DWORD flags = 0, size = 0;
            if (!Take(encoded.bytes, offset, flags) || flags > 3 ||
                !Take(encoded.bytes, offset, value->type) || !Take(encoded.bytes, offset, size) ||
                size > encoded.bytes.size() - offset) return false;
            value->known = (flags & 2) != 0;
            value->exists = (flags & 1) != 0;
            value->bytes.assign(encoded.bytes.begin() + offset, encoded.bytes.begin() + offset + size);
            offset += size;
        }
    }
    return offset == encoded.bytes.size();
}

bool IsExploreCompanion(std::wstring_view group) noexcept {
    return group == L"DriveExplore" || group == L"DirectoryExplore";
}

std::vector<Binding> Bindings(const std::wstring& group, const std::wstring& exe, bool legacy_command = false) {
    std::wstring shell, verb, line;
    const std::wstring prefix = L"\"" + exe + L"\" " +
        (legacy_command ? std::wstring() : std::wstring(shell_open_entry::kArgument) + L" ");
    if (IsExploreCompanion(group)) {
        // Explicit explore normally inherits Explorer's Folder verb. Use an
        // independent ownership anchor; never change the open snapshot shape.
        const std::wstring explore = group == L"DriveExplore"
            ? L"Software\\Classes\\Drive\\shell\\explore" : L"Software\\Classes\\Directory\\shell\\explore";
        const auto command = explore + L"\\command";
        return {{command, L"", String(prefix + L"\"%1\"")}, {command, L"DelegateExecute", String(L"")},
                {explore, L"ProgrammaticAccessOnly", String(L"")}}; // no additional context-menu item
    } else if (group == L"WinE") {
        shell = L"Software\\Classes\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\\shell";
        verb = shell + L"\\opennewwindow";
        line = prefix + (legacy_command ? L"--win-e" : L"pulse:win-e");
    } else if (group == L"ThisPc") {
        shell = L"Software\\Classes\\CLSID\\{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\shell";
        verb = shell + L"\\open";
        line = prefix + L"\"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\"";
    } else if (group == L"RecycleBin") {
        // Same shape as This PC: the desktop icon runs CLSID\...\shell's default verb.
        shell = L"Software\\Classes\\CLSID\\{645FF040-5081-101B-9F08-00AA002F954E}\\shell";
        verb = shell + L"\\open";
        line = prefix + L"\"::{645FF040-5081-101B-9F08-00AA002F954E}\"";
    } else {
        shell = L"Software\\Classes\\" + group + L"\\shell";
        verb = shell + L"\\open";
        line = prefix + L"\"%1\"";
    }
    std::vector<Binding> result{{verb + L"\\command", L"", String(line)},
                                {verb + L"\\command", L"DelegateExecute", String(L"")}};
    if (group != L"WinE") result.push_back({shell, L"", String(L"open")});
    if (group == L"Directory" || group == L"Drive")
        result.push_back({verb, L"DelegateExecute", String(L"")}); // compatibility with old Pulse values
    return result;
}

std::vector<std::wstring> Groups(ShellIntegrationKind kind) {
    if (kind == ShellIntegrationKind::Folders) return {L"Directory", L"Drive", L"DriveExplore"};
    if (kind == ShellIntegrationKind::Directory) return {L"Directory"};
    if (kind == ShellIntegrationKind::Drive) return {L"Drive", L"DriveExplore"};
    if (kind == ShellIntegrationKind::DirectoryExplore) return {L"DirectoryExplore"};
    if (kind == ShellIntegrationKind::RecycleBin) return {L"RecycleBin"};
    return {kind == ShellIntegrationKind::WinE ? L"WinE" : L"ThisPc"};
}

std::vector<std::wstring> IntegrationMaintenanceGroups(ShellIntegrationKind kind) {
    auto groups = Groups(kind);
    // Folder takeover can be active without a claim on this verb; disabling or
    // upgrading it must also handle a previously enabled companion.
    if (kind == ShellIntegrationKind::Folders || kind == ShellIntegrationKind::Directory)
        groups.push_back(L"DirectoryExplore");
    return groups;
}

void ImportLegacyBackup(const std::vector<Binding>& bindings, size_t i, Value& before) {
    const wchar_t* name = i == 1 ? L"PulseBackupDelegateExecute" : L"PulseBackup";
    Value backup;
    if (i > 2 || !Read(bindings[i].key, name, backup) || !backup.exists ||
        (backup.type != REG_SZ && backup.type != REG_EXPAND_SZ)) return;
    // Old versions retained text but not the original registry type. Recover
    // that text, while retaining the incomplete marker for honest reporting.
    before = backup;
    before.known = false;
}

void DropEmptyKeys(std::wstring key) {
    while (key.size() > std::wstring_view(L"Software\\Classes").size()) {
        if (SHDeleteEmptyKeyW(HKEY_CURRENT_USER, key.c_str()) != ERROR_SUCCESS) break;
        key.resize(key.rfind(L'\\'));
    }
}

bool Flush(const std::wstring& key, bool missing_ok = false) {
    HKEY handle = nullptr;
    const LONG opened = RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_QUERY_VALUE, &handle);
    if (missing_ok && (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND)) return true;
    if (opened != ERROR_SUCCESS) return false;
    const LONG result = RegFlushKey(handle);
    RegCloseKey(handle);
    return result == ERROR_SUCCESS;
}

// Menu cleanup tools hide a verb with these values (Pulse's 系统右键菜单 page
// writes the same ones but never on open). On the open verb that Pulse makes
// the Directory/Drive default they hide Pulse itself, and Explorer then runs
// the first other verb instead - Visual Studio's AnyCode in #228. Stock
// Windows has no Directory\shell\open or Drive\shell\open, so there they
// only ever hide Pulse's command: taking over removes them, and while one is
// present the takeover is not in effect. Folder and drive snapshots keep
// their existing shape. Desktop namespace bindings also track these values.
// Tools also set NeverDefault, Extended (Shift only), OnlyInBrowserWindow or
// AppliesTo. With NeverDefault, a double-click on the desktop opened
// Explorer through Folder\shell\open. The others hide the verb in the same
// way.
constexpr const wchar_t* kHideMarkers[] = {L"HideBasedOnVelocityId", L"LegacyDisable", L"ProgrammaticAccessOnly",
                                           L"NeverDefault", L"Extended", L"OnlyInBrowserWindow", L"AppliesTo"};

bool IsDesktopNamespace(std::wstring_view group) {
    return group == L"ThisPc" || group == L"RecycleBin";
}

// Keep the old three bindings (and orphan repair signature) intact. Only the
// desktop namespaces need to restore pre-existing visibility values on release.
constexpr size_t kNamespaceBaseCount = 3;
// The order of kHideMarkers followed by CommandFlags is part of the snapshot format.
constexpr size_t kNamespaceCount = kNamespaceBaseCount + std::size(kHideMarkers) + 1;
constexpr DWORD kHiddenCommandFlag = 0x8;

bool IsVisibilitySlot(size_t count, size_t index) {
    return count == kNamespaceCount && index >= kNamespaceBaseCount;
}

std::vector<Binding> RegistrationBindings(const std::wstring& group, const std::wstring& exe) {
    auto bindings = Bindings(group, exe);
    if (IsDesktopNamespace(group)) {
        const auto verb = bindings.back().key + L"\\open";
        bindings.reserve(kNamespaceCount);
        for (const auto* name : kHideMarkers) bindings.push_back({verb, name, {}});
        bindings.push_back({verb, L"CommandFlags", {}});
    }
    return bindings;
}

void PreserveCommandFlags(std::vector<Binding>& bindings, const std::vector<Value>& current) {
    if (bindings.size() != kNamespaceCount) return;
    auto& desired = bindings.back().desired;
    desired = current.back();
    if (desired.type != REG_DWORD || desired.bytes.size() != sizeof(DWORD)) return;
    DWORD flags = 0;
    std::memcpy(&flags, desired.bytes.data(), sizeof(flags));
    flags &= ~kHiddenCommandFlag;
    std::memcpy(desired.bytes.data(), &flags, sizeof(flags));
}

bool DecodeRegistration(const Value& stored, size_t count, Snapshot& snapshot) {
    if (Decode(stored, count, snapshot)) return true;
    if (count != kNamespaceCount || !Decode(stored, kNamespaceBaseCount, snapshot)) return false;
    // Old versions never touched the markers. A present marker cannot match
    // these absent slots, so disabling an old registration leaves it alone.
    snapshot.before.resize(count);
    snapshot.written.resize(count);
    return true;
}

bool HasDefaultOpenVerb(const std::wstring& group) { return group == L"Directory" || group == L"Drive"; }

std::wstring DefaultOpenVerbKey(const std::wstring& group) {
    return L"Software\\Classes\\" + group + L"\\shell\\open";
}

bool DefaultOpenVerbHidden(const std::wstring& group) {
    if (!HasDefaultOpenVerb(group)) return false;
    for (const auto* name : kHideMarkers) {
        Value value;
        if (!Read(DefaultOpenVerbKey(group), name, value) || value.exists) return true;
    }
    return false;
}

bool UnhideDefaultOpenVerb(const std::wstring& group) {
    if (!HasDefaultOpenVerb(group)) return true;
    const std::wstring key = DefaultOpenVerbKey(group);
    bool changed = false;
    for (const auto* name : kHideMarkers) {
        Value value;
        if (!Read(key, name, value)) return false;
        if (!value.exists) continue;
        if (!Write(key, name, Value{})) return false;
        changed = true;
    }
    return !changed || Flush(key, true);
}

bool WriteDurable(const std::wstring& key, const std::wstring& name, const Value& value) {
    return Write(key, name, value) && Flush(key);
}

bool LegacyResidue(std::vector<Binding>& bindings, std::vector<Value>& current) {
    bindings.clear();
    current.clear();
    for (const auto* group : {L"Directory", L"Drive", L"WinE", L"ThisPc"}) {
        const auto group_bindings = Bindings(group, L"");
        HKEY backup = nullptr;
        const auto status = RegOpenKeyExW(HKEY_CURRENT_USER, (std::wstring(kBackupRoot) + group).c_str(),
                                         0, KEY_QUERY_VALUE, &backup);
        if (backup) RegCloseKey(backup);
        if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) return false;
        for (size_t i = 0; i < group_bindings.size(); ++i) {
            const auto& binding = group_bindings[i];
            Value actual, legacy;
            if (!Read(binding.key, binding.name, actual)) return false;
            const bool absent = i == 0 || (i == 1 && (group == std::wstring_view(L"Directory") ||
                                                                     group == std::wstring_view(L"Drive")));
            if (!SameValue(actual, absent ? Value{} : binding.desired)) return false;
            for (const auto* name : {L"PulseBackup", L"PulseBackupDelegateExecute"})
                if (!Read(binding.key, name, legacy) || legacy.exists) return false;
            bindings.push_back(binding);
            current.push_back(std::move(actual));
        }
        // The legacy namespace shape has no delegate on the verb itself.
        if (group == std::wstring_view(L"WinE") || group == std::wstring_view(L"ThisPc")) {
            auto verb = group_bindings.front().key;
            verb.resize(verb.rfind(L'\\'));
            Value value;
            for (const auto* name : {L"DelegateExecute", L"PulseBackup", L"PulseBackupDelegateExecute"})
                if (!Read(verb, name, value) || value.exists) return false;
            if (group == std::wstring_view(L"WinE")) {
                verb.resize(verb.rfind(L'\\'));
                for (const auto* name : {L"", L"PulseBackup", L"PulseBackupDelegateExecute"})
                    if (!Read(verb, name, value) || value.exists) return false;
            }
        }
    }
    return true;
}

bool ReadLegacyRepair(std::vector<Binding>& bindings, Snapshot& journal, bool& exists) {
    bindings.clear();
    std::vector<Value> expected;
    for (const auto* group : {L"Directory", L"Drive", L"WinE", L"ThisPc"}) {
        const auto entries = Bindings(group, L"");
        for (size_t i = 0; i < entries.size(); ++i) {
            bindings.push_back(entries[i]);
            const bool absent = i == 0 || (i == 1 &&
                (group == std::wstring_view(L"Directory") || group == std::wstring_view(L"Drive")));
            expected.push_back(absent ? Value{} : entries[i].desired);
        }
    }
    Value stored;
    if (!Read(std::wstring(kBackupRoot) + L"LegacyOrphanRepair", L"Snapshot", stored)) return false;
    exists = stored.exists;
    if (!exists) return true;
    if (!Decode(stored, bindings.size(), journal)) return false;
    for (size_t i = 0; i < bindings.size(); ++i)
        if (!journal.before[i].known || !journal.written[i].known ||
            !SameValue(journal.before[i], expected[i]) || journal.written[i].exists) return false;
    return true;
}

struct UpgradeJournal {
    Value stored;
    Snapshot original;
    Snapshot changes;
    Snapshot next;
};

Value EncodeUpgrade(const UpgradeJournal& journal) {
    return Encode(Snapshot{{journal.stored, Encode(journal.changes)},
                           {Encode(journal.original), Encode(journal.next)}});
}

bool DecodeUpgrade(const Value& encoded, size_t count, UpgradeJournal& journal) {
    Snapshot envelope;
    if (!Decode(encoded, 2, envelope)) return false;
    journal.stored = envelope.before[0];
    const auto unpack = [&](size_t slots) {
        return Decode(envelope.before[1], slots, journal.changes) &&
            Decode(envelope.written[0], slots, journal.original) &&
            Decode(envelope.written[1], slots, journal.next);
    };
    // An interrupted pre-marker upgrade must re-encode to exactly its original proof.
    return unpack(count) || (count == kNamespaceCount && unpack(kNamespaceBaseCount));
}

bool JournalForExecutable(const UpgradeJournal& journal, const std::wstring& exe) {
    return ShellCommandTargetsExecutable(Text(journal.original.written[0]), exe) ||
           ShellCommandTargetsExecutable(Text(journal.next.written[0]), exe);
}

bool FlushBindings(const std::vector<Binding>& bindings) {
    std::wstring_view last;
    for (const auto& binding : bindings) {
        if (binding.key != last && !Flush(binding.key, true)) return false;
        last = binding.key;
    }
    return true;
}

bool FinishUpgrade(const std::wstring& group, const UpgradeJournal& journal, bool restore) {
    auto bindings = RegistrationBindings(group, L"");
    bindings.resize(journal.changes.before.size());
    const auto key = std::wstring(kBackupRoot) + group;
    // A previous journal write may have failed to flush. Never mutate Classes
    // until this invocation has confirmed that the recovery proof is durable.
    Value proof;
    if (!Read(key, L"UpgradeJournal", proof) || !SameValue(proof, EncodeUpgrade(journal)) || !Flush(key)) return false;
    Value stored;
    if (!Read(key, L"Snapshot", stored) ||
        (!SameValue(stored, journal.stored) && !SameValue(stored, Encode(journal.next)) &&
         !(restore && !stored.exists))) return false;
    std::vector<Value> target = journal.changes.written;
    bool exact = true;
    for (size_t i = 0; i < bindings.size(); ++i) {
        if (restore && (SameValue(journal.changes.before[i], journal.original.written[i]) ||
                        SameValue(journal.changes.before[i], journal.next.written[i]) ||
                        !SameValue(journal.changes.before[i], journal.changes.written[i]))) {
            target[i] = journal.original.before[i];
            exact = target[i].known && exact;
        }
        Value current;
        if (!Read(bindings[i].key, bindings[i].name, current) ||
            (!SameValue(current, journal.changes.before[i]) &&
             !SameValue(current, journal.changes.written[i]) &&
             !(restore && SameValue(current, target[i])))) return false;
    }
    // Commit the new snapshot before any association changes, so an upgrade
    // interrupted here still has the old command plus the journal to resume.
    if (!restore && !WriteDurable(key, L"Snapshot", Encode(journal.next))) return false;
    // Restore the command last so an ordinary write failure retains its anchor.
    for (size_t n = 0; n < bindings.size(); ++n) {
        const size_t i = restore ? bindings.size() - 1 - n : n;
        Value current;
        if (!Read(bindings[i].key, bindings[i].name, current)) return false;
        if (SameValue(current, target[i])) continue;
        if (!SameValue(current, journal.changes.before[i]) &&
            !SameValue(current, journal.changes.written[i])) return false;
        if (!Write(bindings[i].key, bindings[i].name, target[i])) return false;
    }
    if (!FlushBindings(bindings)) return false;
    if (restore && !WriteDurable(key, L"Snapshot", Value{})) return false;
    if (!WriteDurable(key, L"PendingUpgrade", Value{})) return false;
    if (!WriteDurable(key, L"UpgradeJournal", Value{})) return false;
    return exact;
}

void RollbackUpgrade(const std::wstring& group, const UpgradeJournal& journal) {
    auto bindings = RegistrationBindings(group, L"");
    bindings.resize(journal.changes.before.size());
    const auto key = std::wstring(kBackupRoot) + group;
    Value proof;
    // Once the journal has been removed, the new Snapshot is already durable.
    // A failing final flush must not start a fresh, unjournaled compensation.
    if (!Read(key, L"UpgradeJournal", proof) || !SameValue(proof, EncodeUpgrade(journal))) return;
    bool restored = true;
    for (size_t i = bindings.size(); i-- > 0;) {
        if (i == 0 && !restored) break;
        Value current;
        if (!Read(bindings[i].key, bindings[i].name, current)) { restored = false; continue; }
        if (SameValue(current, journal.changes.before[i])) continue;
        if (!SameValue(current, journal.changes.written[i])) { restored = false; continue; }
        restored = Write(bindings[i].key, bindings[i].name, journal.changes.before[i]) && restored;
    }
    if (!restored) return;
    if (!FlushBindings(bindings)) return;
    if (WriteDurable(key, L"Snapshot", journal.stored))
        WriteDurable(key, L"UpgradeJournal", Value{});
}

enum class ApplyScope { Normal, Unclaimed, LegacyNamespace };

bool ApplyGroup(const std::wstring& group, const std::wstring& exe, bool on, ApplyScope scope = ApplyScope::Normal) {
    const bool require_absent = scope == ApplyScope::Unclaimed;
    const bool legacy_namespace = scope == ApplyScope::LegacyNamespace;
    auto bindings = RegistrationBindings(group, exe);
    const auto journal_key = std::wstring(kBackupRoot) + group;
    Value pending_journal;
    if (!Read(journal_key, L"UpgradeJournal", pending_journal)) return false;
    if ((require_absent || legacy_namespace) && pending_journal.exists) return false;
    if (legacy_namespace) {
        Value pending;
        if (!Read(journal_key, L"PendingUpgrade", pending) || pending.exists) return false;
    }
    if (pending_journal.exists) {
        UpgradeJournal journal;
        if (!DecodeUpgrade(pending_journal, bindings.size(), journal) ||
            !JournalForExecutable(journal, exe) ||
            (on && !ShellCommandTargetsExecutable(Text(journal.next.written[0]), exe))) {
            Fail(ShellIntegrationFailureKind::PendingUpgrade, journal_key, L"UpgradeJournal");
            return false;
        }
        if (!FinishUpgrade(group, journal, !on)) {
            Fail(ShellIntegrationFailureKind::PendingUpgrade, journal_key, L"UpgradeJournal");
            return false;
        }
        if (!on) return true;
    }
    std::vector<Value> current(bindings.size());
    for (size_t i = 0; i < bindings.size(); ++i)
        if (!Read(bindings[i].key, bindings[i].name, current[i])) return false;
    const std::wstring backup_key = std::wstring(kBackupRoot) + group;
    Value stored;
    if (!Read(backup_key, L"Snapshot", stored)) return false;
    PreserveCommandFlags(bindings, current);
    if (require_absent && (stored.exists || std::any_of(current.begin(), current.end(),
            [](const Value& value) { return value.exists; }))) return false;
    Snapshot previous;
    if (legacy_namespace) {
        // Automatic migration only repairs an unchanged registration of this
        // executable, never a newer snapshot or another handler's command.
        if (!IsDesktopNamespace(group) || !Decode(stored, kNamespaceBaseCount, previous)) return false;
        for (size_t i = 0; i < kNamespaceBaseCount; ++i) {
            if (!SameValue(current[i], previous.written[i]) ||
                (!SameValue(current[i], bindings[i].desired) &&
                 (i != 0 || !SameValue(current[i], Bindings(group, exe, true).front().desired)))) return false;
        }
        if (std::equal(current.begin() + kNamespaceBaseCount, current.end(),
                       bindings.begin() + kNamespaceBaseCount,
                       [](const Value& value, const Binding& binding) { return SameValue(value, binding.desired); }))
            return false;
    }
    const bool valid = DecodeRegistration(stored, bindings.size(), previous);
    // Explore companions never existed without a backup. A matching
    // executable is not enough to claim another program's verb.
    if (IsExploreCompanion(group) && !valid && !on) {
        if (stored.exists) Fail(ShellIntegrationFailureKind::BadBackup, backup_key, L"Snapshot");
        return !stored.exists;
    }
    const bool command_ours = (!IsExploreCompanion(group) || valid) &&
        ShellCommandTargetsExecutable(Text(current[0]), exe);
    // The snapshot proves Pulse wrote the command in place, possibly another
    // copy of it (an older install folder, a portable or development build):
    // turning off or uninstalling this copy gives that back too, and turning on
    // keeps the original values instead of recording the other copy's command.
    const bool owned = valid && current[0].exists && SameValue(current[0], previous.written[0]);
    // Older restores removed the command before clearing the other overrides.
    // Only a matching snapshot can prove ownership once that anchor is absent.
    const bool removed_anchor = valid && !current[0].exists && !previous.before[0].exists &&
        ShellCommandTargetsExecutable(Text(previous.written[0]), exe);

    if (on) {
        if (stored.exists && !valid) {
            Fail(ShellIntegrationFailureKind::BadBackup, backup_key, L"Snapshot");
            return false;
        }
        Snapshot next;
        next.before = current;
        for (size_t i = 0; i < bindings.size(); ++i) {
            next.written.push_back(bindings[i].desired);
            if ((owned || removed_anchor) &&
                (SameValue(current[i], previous.written[i]) || (removed_anchor && i == 0)))
                next.before[i] = previous.before[i];
            else if (!valid && command_ours && !IsVisibilitySlot(bindings.size(), i) &&
                     (i == 0 || SameValue(current[i], bindings[i].desired))) {
                next.before[i].known = false; // legacy state is not an original-value backup
                next.before[i].exists = false;
                next.before[i].bytes.clear();
                ImportLegacyBackup(bindings, i, next.before[i]);
            }
        }
        const Value encoded = Encode(next);
        if (!SameValue(encoded, stored) && !WriteDurable(backup_key, L"Snapshot", encoded)) return false;
        for (size_t i = 0; i < bindings.size(); ++i) {
            if (SameValue(current[i], bindings[i].desired)) continue;
            Value checked;
            const bool readable = Read(bindings[i].key, bindings[i].name, checked);
            if (readable && !SameValue(checked, current[i]))
                Fail(ShellIntegrationFailureKind::ChangedByOther, bindings[i].key, bindings[i].name);
            if (!readable || !SameValue(checked, current[i]) ||
                !Write(bindings[i].key, bindings[i].name, bindings[i].desired)) {
                bool rolled_back = true;
                for (size_t j = i + 1; j-- > 0;) {
                    if (j == 0 && !rolled_back) break;
                    if (!Read(bindings[j].key, bindings[j].name, checked)) rolled_back = false;
                    else if (SameValue(checked, bindings[j].desired))
                        rolled_back = Write(bindings[j].key, bindings[j].name, current[j]) && rolled_back;
                }
                if (rolled_back) {
                    if (group == L"DirectoryExplore" && !stored.exists) {
                        // This optional verb must have no pre-existing user key.
                        // Preserve the proof until the reverted values are durable.
                        bool flushed = true;
                        for (const auto& binding : bindings)
                            flushed = Flush(binding.key, true) && flushed;
                        if (flushed && WriteDurable(backup_key, L"Snapshot", stored)) {
                            for (const auto& binding : bindings) DropEmptyKeys(binding.key);
                            SHDeleteEmptyKeyW(HKEY_CURRENT_USER, backup_key.c_str());
                        }
                    } else {
                        Write(backup_key, L"Snapshot", stored);
                    }
                }
                return false;
            }
        }
        return true;
    }

    if (group == L"DirectoryExplore" && !owned && !removed_anchor)
        return true; // Even changed arguments to Pulse no longer prove this verb is ours.
    if (!command_ours && !owned && !removed_anchor) return true; // no evidence that these values belong to Pulse
    if (!valid) {
        // Migrate available legacy text through the same ownership checks.
        previous.before.resize(bindings.size());
        for (size_t i = 0; i < bindings.size(); ++i) {
            previous.before[i].known = false;
            ImportLegacyBackup(bindings, i, previous.before[i]);
            previous.written.push_back(i == 0 ? current[i] : bindings[i].desired);
        }
    }
    if (valid && !owned && !removed_anchor) { // someone edited Pulse's command
        Fail(ShellIntegrationFailureKind::ChangedByOther, bindings[0].key, bindings[0].name);
        return false;
    }
    bool ok = valid;
    bool write_failed = false;
    for (size_t i = bindings.size(); i-- > 0;) {
        if (i == 0 && write_failed) break; // retain the anchor so a failed restore can be retried
        Value anchor;
        if (IsVisibilitySlot(bindings.size(), i) &&
            (!valid || SameValue(previous.before[i], previous.written[i]))) continue;
        if (!Read(bindings[0].key, bindings[0].name, anchor) || !SameValue(anchor, current[0])) {
            ok = false;
            break;
        }
        Value actual;
        if (!Read(bindings[i].key, bindings[i].name, actual)) { ok = false; write_failed = true; continue; }
        if (!SameValue(actual, previous.written[i])) continue;
        if (!previous.before[i].known) {
            // Retaining our empty DelegateExecute after removing our command
            // disables Explorer's inherited handler (#81). Restore any legacy
            // backup, otherwise remove only values still matching our writes.
            if (!Write(bindings[i].key, bindings[i].name, previous.before[i])) write_failed = true;
            ok = false;
        } else if (!Write(bindings[i].key, bindings[i].name, previous.before[i])) {
            ok = false;
            write_failed = true;
        }
    }
    for (const auto& binding : bindings) DropEmptyKeys(binding.key);
    if (ok) {
        const LONG removed = RegDeleteTreeW(HKEY_CURRENT_USER, backup_key.c_str());
        ok = removed == ERROR_SUCCESS || removed == ERROR_FILE_NOT_FOUND;
    }
    return ok;
}

bool NamespaceVerbVisible(const std::wstring& verb) {
    // Check both the user registration and Windows' merged view. Never edit
    // machine policy. Open each key once, without reading marker payloads.
    for (const auto root : {HKEY_CURRENT_USER, HKEY_CLASSES_ROOT}) {
        const auto* key = verb.c_str();
        if (root == HKEY_CLASSES_ROOT) key += std::size(L"Software\\Classes\\") - 1;
        HKEY handle = nullptr;
        const auto opened = RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE, &handle);
        if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND) continue;
        if (opened != ERROR_SUCCESS) {
            Fail(ShellIntegrationFailureKind::ReadError, verb, L"", opened);
            return false;
        }
        for (const auto* name : kHideMarkers) {
            DWORD size = 0;
            const auto status = RegQueryValueExW(handle, name, nullptr, nullptr, nullptr, &size);
            if (status == ERROR_FILE_NOT_FOUND) continue;
            RegCloseKey(handle);
            Fail(status == ERROR_SUCCESS ? ShellIntegrationFailureKind::Reverted :
                ShellIntegrationFailureKind::ReadError, verb, name, status);
            return false;
        }
        DWORD flags = 0, type = 0, size = sizeof(flags);
        const auto status = RegQueryValueExW(handle, L"CommandFlags", nullptr, &type,
                                             reinterpret_cast<BYTE*>(&flags), &size);
        RegCloseKey(handle);
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND && status != ERROR_MORE_DATA) {
            Fail(ShellIntegrationFailureKind::ReadError, verb, L"CommandFlags", status);
            return false;
        }
        if (status == ERROR_SUCCESS && type == REG_DWORD && size == sizeof(flags) && (flags & kHiddenCommandFlag)) {
            Fail(ShellIntegrationFailureKind::Reverted, verb, L"CommandFlags");
            return false;
        }
    }
    return true;
}

bool GroupActive(const std::wstring& group, const std::wstring& exe) {
    const auto bindings = Bindings(group, exe);
    for (size_t i = 0; i < bindings.size(); ++i) {
        const auto& binding = bindings[i];
        Value actual;
        if (!Read(binding.key, binding.name, actual)) return false;
        if (!SameValue(actual, binding.desired) &&
            (i != 0 || !SameValue(actual, Bindings(group, exe, true).front().desired))) return false;
    }
    if (IsDesktopNamespace(group)) return NamespaceVerbVisible(bindings.back().key + L"\\open");
    return !DefaultOpenVerbHidden(group);
}

bool KeyAbsent(HKEY root, const std::wstring& path) {
    HKEY key = nullptr;
    const LONG status = RegOpenKeyExW(root, path.c_str(), 0, KEY_QUERY_VALUE, &key);
    if (key) RegCloseKey(key);
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

bool MachineFolderExploreIsStock(const std::wstring& verb) {
    if (KeyAbsent(HKEY_LOCAL_MACHINE, verb)) return true;
    // Only shadow the built-in Explorer delegate, not an application that
    // registered a machine-wide inherited explore handler.
    Value value;
    for (const auto* name : {L"ExplorerCommandHandler", L"DelegateExecute", L"SubCommands", L"ExtendedSubCommandsKey"})
        if (!Read(verb, name, value, HKEY_LOCAL_MACHINE) || value.exists) return false;
    if (!KeyAbsent(HKEY_LOCAL_MACHINE, verb + L"\\DropTarget") ||
        !KeyAbsent(HKEY_LOCAL_MACHINE, verb + L"\\ddeexec")) return false;
    const auto command = verb + L"\\command";
    return Read(command, L"", value, HKEY_LOCAL_MACHINE) && !value.exists &&
        Read(command, L"DelegateExecute", value, HKEY_LOCAL_MACHINE) &&
        CompareStringOrdinal(Text(value).c_str(), -1, L"{11dbb47c-a525-400b-9e80-a54615a090c0}", -1, TRUE) == CSTR_EQUAL;
}

constexpr wchar_t kDirectoryExploreGroup[] = L"DirectoryExplore";

bool DirectoryExploreActive(const std::wstring& exe) {
    const auto bindings = Bindings(kDirectoryExploreGroup, exe);
    Value stored, anchor;
    Snapshot snapshot;
    return Read(std::wstring(kBackupRoot) + kDirectoryExploreGroup, L"Snapshot", stored) &&
        Decode(stored, bindings.size(), snapshot) &&
        Read(bindings.front().key, L"", anchor) &&
        SameValue(anchor, bindings.front().desired) &&
        SameValue(anchor, snapshot.written.front()) &&
        GroupActive(kDirectoryExploreGroup, exe);
}

bool EnableDirectoryExplore(const std::wstring& exe) {
    const std::wstring verb = L"Software\\Classes\\Directory\\shell\\explore";
    const std::wstring inherited = L"Software\\Classes\\Folder\\shell\\explore";
    const std::wstring backup = std::wstring(kBackupRoot) + kDirectoryExploreGroup;
    if (!GroupActive(L"Directory", exe)) {
        Fail(ShellIntegrationFailureKind::ChangedByOther, L"Software\\Classes\\Directory\\shell\\open");
        return false;
    }
    Value stored, journal;
    if (!Read(backup, L"Snapshot", stored) || !Read(backup, L"UpgradeJournal", journal)) return false;
    if (journal.exists) {
        Fail(ShellIntegrationFailureKind::PendingUpgrade, backup, L"UpgradeJournal");
        return false;
    }
    if (stored.exists) {
        Snapshot snapshot;
        if (!Decode(stored, Bindings(kDirectoryExploreGroup, exe).size(), snapshot)) {
            Fail(ShellIntegrationFailureKind::BadBackup, backup, L"Snapshot");
            return false;
        }
        if (DirectoryExploreActive(exe)) return true;
        Fail(ShellIntegrationFailureKind::ChangedByOther, verb);
        return false;
    }
    if (!KeyAbsent(HKEY_CURRENT_USER, backup) || !KeyAbsent(HKEY_CURRENT_USER, verb) ||
        !KeyAbsent(HKEY_CURRENT_USER, inherited) || !MachineFolderExploreIsStock(verb) ||
        !MachineFolderExploreIsStock(inherited)) {
        Fail(ShellIntegrationFailureKind::ChangedByOther, verb);
        return false;
    }
    return ApplyGroup(kDirectoryExploreGroup, exe, true, ApplyScope::Unclaimed);
}

} // namespace

bool ReconcileFolderExploreOnce(const std::wstring& exe) {
    if (exe.empty() || !GroupActive(L"Directory", exe) || HasLegacyShellIntegrationResidue() ||
        DirectoryExploreActive(exe)) return false;
    constexpr wchar_t state[] = L"Software\\Pulse\\ShellIntegration";
    constexpr wchar_t attempted_name[] = L"DirectoryExploreReconcileV1";
    Value attempted;
    if (!Read(state, attempted_name, attempted) || attempted.exists ||
        !Write(state, attempted_name, String(L"1"))) return false;
    return EnableDirectoryExplore(exe);
}

bool ShellCommandTargetsExecutable(const std::wstring& command, const std::wstring& exe) {
    size_t start = 0;
    while (start < command.size() && iswspace(command[start])) ++start;
    size_t end = start;
    if (start < command.size() && command[start] == L'"') {
        end = command.find(L'"', ++start);
        if (end == std::wstring::npos) return false;
    } else {
        while (end < command.size() && !iswspace(command[end])) ++end;
    }
    return !exe.empty() && end - start == exe.size() &&
        CompareStringOrdinal(command.data() + start, static_cast<int>(end - start),
                             exe.data(), static_cast<int>(exe.size()), TRUE) == CSTR_EQUAL;
}

std::wstring ShellIntegrationCommandExecutable(ShellIntegrationKind kind) {
    const auto groups = Groups(kind);
    if (groups.empty()) return {};
    const auto bindings = Bindings(groups.front(), L"pulse.exe");
    Value actual;
    if (!Read(bindings.front().key, bindings.front().name, actual) || !actual.exists) return {};
    const std::wstring command = Text(actual);
    size_t start = 0;
    while (start < command.size() && iswspace(command[start])) ++start;
    size_t end = start;
    if (start < command.size() && command[start] == L'"') {
        end = command.find(L'"', ++start);
        if (end == std::wstring::npos) return {};
    } else {
        while (end < command.size() && !iswspace(command[end])) ++end;
    }
    return command.substr(start, end - start);
}

bool ApplyShellIntegration(ShellIntegrationKind kind, const std::wstring& exe, bool on, bool compatibility_upgrade) {
    t_failure = {};
    if (exe.empty()) { t_failure.kind = ShellIntegrationFailureKind::Unknown; return false; }
    // Do not record damaged legacy overrides as the next "original" state.
    // The explicit repair action must release them before enabling again.
    if (on && HasLegacyShellIntegrationResidue()) {
        t_failure.kind = ShellIntegrationFailureKind::LegacyResidue;
        return false;
    }
    Recording recording;
    if (kind == ShellIntegrationKind::DirectoryExplore && on) {
        if (compatibility_upgrade) {
            Fail(ShellIntegrationFailureKind::ChangedByOther, std::wstring(kBackupRoot) + kDirectoryExploreGroup);
            return false;
        }
        return EnableDirectoryExplore(exe);
    }
    bool ok = true;
    for (const auto& group : on ? Groups(kind) : IntegrationMaintenanceGroups(kind)) {
        if (group == L"DriveExplore" && on) {
            if (!ok) continue;
            if (compatibility_upgrade) {
                bool changed = false;
                ok = MigrateDriveExplore(exe, true, changed) && GroupActive(group, exe);
                if (!ok) Fail(ShellIntegrationFailureKind::ChangedByOther, Bindings(group, exe).front().key);
                continue;
            }
        }
        if (compatibility_upgrade && on && GroupActive(group, exe)) continue;
        const bool applied = ApplyGroup(group, exe, on) && (!on || (IsDesktopNamespace(group)
            ? GroupActive(group, exe) : UnhideDefaultOpenVerb(group)));
        if (!applied && t_failure.kind == ShellIntegrationFailureKind::None) {
            t_failure.kind = ShellIntegrationFailureKind::Unknown;
            t_failure.key = std::wstring(kBackupRoot) + group;
        }
        ok = applied && ok;
    }
    if (kind == ShellIntegrationKind::Folders && on && ok)
        // A foreign, unknown, or failed optional route is not a failure of
        // the normal folder association, and a damaged snapshot is never reused.
        EnableDirectoryExplore(exe);
    if (ok) t_failure = {};
    return ok;
}

ShellIntegrationFailure LastShellIntegrationFailure() { return t_failure; }

const wchar_t* ShellIntegrationFailureName(ShellIntegrationFailureKind kind) noexcept {
    switch (kind) {
    case ShellIntegrationFailureKind::None: return L"ok";
    case ShellIntegrationFailureKind::AccessDenied: return L"access-denied";
    case ShellIntegrationFailureKind::WriteError: return L"write-error";
    case ShellIntegrationFailureKind::Reverted: return L"reverted-after-write";
    case ShellIntegrationFailureKind::ReadError: return L"read-error";
    case ShellIntegrationFailureKind::LegacyResidue: return L"legacy-residue";
    case ShellIntegrationFailureKind::BadBackup: return L"bad-backup";
    case ShellIntegrationFailureKind::PendingUpgrade: return L"pending-upgrade";
    case ShellIntegrationFailureKind::ChangedByOther: return L"changed-by-other";
    case ShellIntegrationFailureKind::Unknown: break;
    }
    return L"unknown";
}

bool ReconcileLegacyNamespaceOpen(ShellIntegrationKind kind, const std::wstring& exe) {
    t_failure = {};
    if (exe.empty() || (kind != ShellIntegrationKind::ThisPc && kind != ShellIntegrationKind::RecycleBin))
        return false;
    const auto group = Groups(kind).front();
    Recording recording;
    if (!ApplyGroup(group, exe, true, ApplyScope::LegacyNamespace)) return false;
    return GroupActive(group, exe);
}

bool MigrateLegacyWinECommand(const std::wstring& exe) {
    if (exe.empty()) return false;
    const auto bindings = Bindings(L"WinE", exe);
    Value command;
    if (!Read(bindings.front().key, bindings.front().name, command)) return false;
    if (Text(command) != L"\"" + exe + L"\"") return true;
    return ApplyShellIntegration(ShellIntegrationKind::WinE, exe, true);
}

bool MigrateDriveExplore(const std::wstring& exe, bool folder_scope, bool& changed) {
    changed = false;
    if (exe.empty()) return false;
    if (!folder_scope || !GroupActive(L"Drive", exe)) return true;
    // This is a capability added to an already active Drive registration, not
    // permission to repair drift or replace an existing verb on startup.
    const std::wstring verb = L"Software\\Classes\\Drive\\shell\\explore";
    const std::wstring inherited = L"Software\\Classes\\Folder\\shell\\explore";
    if (!KeyAbsent(HKEY_CURRENT_USER, std::wstring(kBackupRoot) + L"DriveExplore") ||
        !KeyAbsent(HKEY_CURRENT_USER, verb) || !KeyAbsent(HKEY_LOCAL_MACHINE, verb) ||
        !KeyAbsent(HKEY_CURRENT_USER, inherited) || !MachineFolderExploreIsStock(inherited)) return true;
    changed = ApplyGroup(L"DriveExplore", exe, true, ApplyScope::Unclaimed);
    return changed;
}

bool ReadShellIntegration(ShellIntegrationKind kind, const std::wstring& exe) {
    if (exe.empty()) return false;
    if (kind == ShellIntegrationKind::DirectoryExplore) return DirectoryExploreActive(exe);
    for (const auto& group : Groups(kind))
        if (!GroupActive(group, exe)) return false;
    return true;
}

bool HasShellIntegrationOwnership(ShellIntegrationKind kind, const std::wstring& exe) {
    if (exe.empty()) return false;
    for (const auto& group : IntegrationMaintenanceGroups(kind)) {
        const auto bindings = RegistrationBindings(group, exe);
        Value pending;
        UpgradeJournal journal;
        if (Read(std::wstring(kBackupRoot) + group, L"UpgradeJournal", pending) && pending.exists &&
            DecodeUpgrade(pending, bindings.size(), journal) && JournalForExecutable(journal, exe)) return true;
        const auto& binding = bindings.front();
        Value actual;
        if (!Read(binding.key, binding.name, actual)) continue;
        if (!IsExploreCompanion(group) && ShellCommandTargetsExecutable(Text(actual), exe)) return true;
        Value stored;
        Snapshot snapshot;
        const bool proven = Read(std::wstring(kBackupRoot) + group, L"Snapshot", stored) &&
            DecodeRegistration(stored, bindings.size(), snapshot);
        // Another copy of Pulse wrote it (ApplyGroup): this copy restores it.
        if (actual.exists) {
            if (proven && SameValue(actual, snapshot.written[0])) return true;
            continue;
        }
        if (!proven || snapshot.before[0].exists ||
            !ShellCommandTargetsExecutable(Text(snapshot.written[0]), exe)) continue;
        // A previous restore may have removed the command first. Keep repair
        // available while a snapshot-proven override still masks Explorer.
        for (size_t i = 1; i < bindings.size(); ++i) {
            if (Read(bindings[i].key, bindings[i].name, actual) &&
                (actual.exists || IsVisibilitySlot(bindings.size(), i)) && SameValue(actual, snapshot.written[i]) &&
                !SameValue(actual, snapshot.before[i])) return true;
        }
    }
    return false;
}

bool HasLegacyShellIntegrationResidue() {
    std::vector<Binding> bindings;
    Snapshot journal;
    bool exists = false;
    if (!ReadLegacyRepair(bindings, journal, exists)) {
        std::vector<Value> current;
        return LegacyResidue(bindings, current);
    }
    if (exists) {
        for (size_t i = 0; i < bindings.size(); ++i) {
            Value actual;
            if (journal.before[i].exists && Read(bindings[i].key, bindings[i].name, actual) &&
                SameValue(actual, journal.before[i])) return true;
        }
        return false;
    }
    std::vector<Value> current;
    return LegacyResidue(bindings, current);
}

bool RepairLegacyShellIntegrationResidue() {
    std::vector<Binding> bindings;
    Snapshot journal;
    bool exists = false;
    if (!ReadLegacyRepair(bindings, journal, exists)) return false;
    // Retain an exact backup before deleting anything. Never overwrite an
    // earlier repair record, including after an interrupted repair.
    const std::wstring backup_key = std::wstring(kBackupRoot) + L"LegacyOrphanRepair";
    if (!exists) {
        std::vector<Value> current;
        if (!LegacyResidue(bindings, current)) return false;
        journal = Snapshot{current, std::vector<Value>(current.size())};
        if (!WriteDurable(backup_key, L"Snapshot", Encode(journal))) return false;
    } else if (!Flush(backup_key)) return false;
    bool remaining = false;
    for (size_t i = 0; i < bindings.size(); ++i) {
        Value actual;
        if (!Read(bindings[i].key, bindings[i].name, actual) ||
            (actual.exists && !SameValue(actual, journal.before[i]))) return false;
        remaining = remaining || actual.exists;
    }
    if (!remaining) return false;
    for (size_t i = 0; i < bindings.size(); ++i) {
        Value actual;
        if (!Read(bindings[i].key, bindings[i].name, actual)) return false;
        if (!actual.exists) continue;
        if (!SameValue(actual, journal.before[i]) ||
            !WriteDurable(bindings[i].key, bindings[i].name, Value{})) return false;
    }
    for (const auto& binding : bindings) DropEmptyKeys(binding.key);
    return true;
}

bool PrepareShellIntegrationUpgrade(ShellIntegrationKind kind, const std::wstring& exe) {
    if (exe.empty()) return false;
    // A move can discover this companion after its parent was independently
    // removed. Release only the orphan; do not infer opt-in for Directory/open.
    if (kind == ShellIntegrationKind::DirectoryExplore && !GroupActive(L"Directory", exe))
        return ApplyShellIntegration(kind, exe, false);
    bool ok = true;
    for (const auto& group : IntegrationMaintenanceGroups(kind)) {
        auto bindings = RegistrationBindings(group, exe);
        Value pending_journal;
        if (!Read(std::wstring(kBackupRoot) + group, L"UpgradeJournal", pending_journal)) { ok = false; continue; }
        if (pending_journal.exists) {
            UpgradeJournal journal;
            ok = DecodeUpgrade(pending_journal, bindings.size(), journal) && JournalForExecutable(journal, exe) && ok;
            continue; // The durable journal already owns this upgrade's backup.
        }
        const std::wstring key = std::wstring(kBackupRoot) + group;
        Value stored;
        if (!Read(key, L"Snapshot", stored)) { ok = false; continue; }
        // The old uninstaller still has to be able to read its own snapshot.
        Snapshot snapshot;
        if (IsDesktopNamespace(group) && (!stored.exists || Decode(stored, kNamespaceBaseCount, snapshot)))
            bindings.resize(kNamespaceBaseCount);
        std::vector<Value> current(bindings.size());
        bool readable = true;
        for (size_t i = 0; i < bindings.size(); ++i)
            readable = Read(bindings[i].key, bindings[i].name, current[i]) && readable;
        if (!readable) { ok = false; continue; }
        if (!ShellCommandTargetsExecutable(Text(current[0]), exe)) continue;
        if (IsExploreCompanion(group) && !stored.exists) continue;
        const bool valid = Decode(stored, bindings.size(), snapshot);
        if (stored.exists && (!valid || !SameValue(current[0], snapshot.written[0]))) { ok = false; continue; }
        if (!valid) {
            snapshot.before = current;
            for (size_t i = 0; i < bindings.size(); ++i) {
                if (i == 0 || SameValue(current[i], bindings[i].desired)) {
                    snapshot.before[i] = {};
                    snapshot.before[i].known = false;
                    ImportLegacyBackup(bindings, i, snapshot.before[i]);
                }
                snapshot.written.push_back(i == 0 ? current[i] : bindings[i].desired);
            }
            if (!Write(key, L"Snapshot", Encode(snapshot))) { ok = false; continue; }
        } else {
            for (size_t i = 1; i < bindings.size(); ++i)
                if (!SameValue(current[i], snapshot.written[i])) snapshot.before[i] = current[i];
            const auto updated = Encode(snapshot);
            if (!SameValue(updated, stored) && !Write(key, L"Snapshot", updated)) { ok = false; continue; }
        }
        ok = Write(key, L"PendingUpgrade", String(exe)) && ok;
    }
    return ok;
}

bool UpgradeShellIntegration(ShellIntegrationKind kind, const std::wstring& previous_exe,
                             const std::wstring& exe) {
    if (previous_exe.empty() || exe.empty()) return false;
    if (kind == ShellIntegrationKind::DirectoryExplore && !GroupActive(L"Directory", exe))
        return ApplyShellIntegration(kind, previous_exe, false);
    bool ok = true;
    for (const auto& group : IntegrationMaintenanceGroups(kind)) {
        const auto old = RegistrationBindings(group, previous_exe);
        auto wanted = RegistrationBindings(group, exe);
        const std::wstring backup_key = std::wstring(kBackupRoot) + group;
        Value pending_journal;
        if (!Read(backup_key, L"UpgradeJournal", pending_journal)) { ok = false; continue; }
        if (group == kDirectoryExploreGroup && !GroupActive(L"Directory", exe)) {
            // The base group is processed first. Never rebind the optional
            // group if the base association could not be restored.
            ok = ApplyGroup(group, previous_exe, false) && ok;
            continue;
        }
        if (pending_journal.exists) {
            UpgradeJournal journal;
            if (!DecodeUpgrade(pending_journal, old.size(), journal) ||
                !ShellCommandTargetsExecutable(Text(journal.original.written[0]), previous_exe) ||
                !ShellCommandTargetsExecutable(Text(journal.next.written[0]), exe)) { ok = false; continue; }
            ok = FinishUpgrade(group, journal, false) && ok;
            continue;
        }
        std::vector<Value> current(old.size());
        bool readable = true;
        for (size_t i = 0; i < old.size(); ++i)
            readable = Read(old[i].key, old[i].name, current[i]) && readable;
        if (!readable) { ok = false; continue; }
        Value stored;
        if (!Read(backup_key, L"Snapshot", stored)) { ok = false; continue; }
        // Never acquire an explore companion during installer/portable moves.
        if (IsExploreCompanion(group) && !stored.exists) continue;
        Snapshot snapshot;
        const bool valid = DecodeRegistration(stored, old.size(), snapshot);
        if (stored.exists && !valid) { ok = false; continue; }
        Value pending;
        if (!Read(backup_key, L"PendingUpgrade", pending)) { ok = false; continue; }
        const bool restored_by_uninstaller = valid && Text(pending) == previous_exe &&
            SameValue(current[0], snapshot.before[0]);
        if (current[0].exists && !ShellCommandTargetsExecutable(Text(current[0]), previous_exe) &&
            !restored_by_uninstaller) continue;
        if (group == kDirectoryExploreGroup && valid && !SameValue(current[0], snapshot.written[0]) &&
            !restored_by_uninstaller)
            continue; // Lost outside this installer transaction; no silent reacquire.
        if (valid && (!ShellCommandTargetsExecutable(Text(snapshot.written[0]), previous_exe) ||
            (current[0].exists && !SameValue(current[0], snapshot.written[0]) && !restored_by_uninstaller))) {
            ok = false;
            continue;
        }
        if (!valid) {
            snapshot.before = current;
            for (size_t i = 0; i < old.size(); ++i) {
                // A pre-snapshot uninstaller may already have erased these.
                if (!IsVisibilitySlot(old.size(), i) &&
                    (!current[i].exists || i == 0 || SameValue(current[i], old[i].desired))) {
                    snapshot.before[i].known = false;
                    snapshot.before[i].exists = false;
                    snapshot.before[i].bytes.clear();
                    ImportLegacyBackup(old, i, snapshot.before[i]);
                }
                snapshot.written.push_back(old[i].desired);
            }
        }
        // A v1 namespace snapshot predates the marker slots. Capture the exact
        // marker values still present at rebind, including their registry types.
        Snapshot legacy;
        const bool old_namespace = IsDesktopNamespace(group) && valid &&
            Decode(stored, kNamespaceBaseCount, legacy);
        if (old_namespace) {
            for (size_t i = kNamespaceBaseCount; i < old.size(); ++i) snapshot.before[i] = current[i];
        }
        PreserveCommandFlags(wanted, current);
        UpgradeJournal journal;
        journal.stored = stored;
        journal.original = snapshot;
        journal.changes.before = current;
        journal.changes.written = current;
        journal.next = snapshot;
        for (size_t i = 0; i < wanted.size(); ++i) {
            const bool visibility = IsVisibilitySlot(wanted.size(), i);
            const bool drifted = !SameValue(current[i], snapshot.written[i]) &&
                !(restored_by_uninstaller && SameValue(current[i], snapshot.before[i]));
            if (visibility && drifted && valid && !old_namespace) continue;
            journal.next.written[i] = wanted[i].desired;
            if (!visibility && current[i].exists && drifted) continue;
            journal.changes.written[i] = wanted[i].desired;
        }
        if (!WriteDurable(backup_key, L"UpgradeJournal", EncodeUpgrade(journal))) { ok = false; continue; }
        if (!FinishUpgrade(group, journal, false)) {
            RollbackUpgrade(group, journal);
            ok = false;
        }
    }
    return ok;
}

} // namespace pulse::app
