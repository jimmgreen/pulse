#include "external_picker.h"
#include "../../src/ipc/picker_client.h"
#include <objbase.h>
#include <cstring>
#include <filesystem>
#include <new>

namespace pulse::external_picker {
namespace wire = ipc::picker;
namespace {
Result Error(DWORD code) { return {Status::Failed, code, {}, 0}; }
std::u16string Text(const std::wstring& s) { return {s.begin(), s.end()}; }
}
Result Pick(const std::wstring& exe, HWND owner, const Options& o) noexcept {
    return PickCancelable(exe, owner, o, nullptr);
}
Result PickCancelable(const std::wstring& exe, HWND owner, const Options& o, HANDLE cancel) noexcept {
    try {
        const std::filesystem::path runtime(exe);
        // Never resolve an executable relative to the open document or search PATH.
        if (exe.size() < 4 || exe[1] != L':' || exe[2] != L'\\' || !runtime.is_absolute() ||
            exe.find(L'\0') != exe.npos || _wcsicmp(runtime.filename().c_str(), L"pulse.exe") != 0)
            return Error(ERROR_BAD_PATHNAME);
        if (owner && GetWindowThreadProcessId(owner, nullptr) != GetCurrentThreadId())
            return Error(ERROR_INVALID_WINDOW_HANDLE);
        if ((!o.directory.empty() && !std::filesystem::path(o.directory).is_absolute()) ||
            (o.action == Action::Save && o.multiple) || (o.action == Action::Folder && !o.filters.empty()) ||
            (o.action != Action::Save && (!o.suggested_name.empty() || !o.default_extension.empty())) ||
            o.filters.size() > wire::kMaxFilters || (o.filters.empty() ? o.filter_index != 0 : o.filter_index >= o.filters.size()))
            return Error(ERROR_INVALID_PARAMETER);
        GUID id{};
        if (FAILED(CoCreateGuid(&id))) return Error(ERROR_GEN_FAILURE);
        wire::Request q;
        switch (o.action) {
        case Action::Open:
            q.required_capabilities = wire::Open | wire::LocalOpenAccessV1;
            q.options = wire::ValidateLocalOpenAccessV1;
            if (!o.filters.empty()) { q.required_capabilities |= wire::AdvisoryFilters; q.options |= wire::AdvisoryFileFilters; }
            break;
        case Action::Folder: q.operation = wire::Operation::PickFolder; q.required_capabilities = wire::Folder; break;
        case Action::Save:
            q.operation = wire::Operation::SaveFile;
            q.required_capabilities = wire::Save | wire::LocalSaveAccessV1;
            q.options = wire::OverwritePrompt | wire::ValidateLocalSaveAccessV1 | wire::SaveNativeDefaults;
            break;
        default: return Error(ERROR_INVALID_PARAMETER);
        }
        if (o.multiple) { q.required_capabilities |= wire::MultiSelect; q.options |= wire::AllowMultiSelect; }
        if (!o.filters.empty()) q.required_capabilities |= wire::Filters;
        q.initial_directory = Text(o.directory); q.filename = Text(o.suggested_name);
        q.default_extension = Text(o.default_extension); q.filter_index = o.filter_index;
        for (const auto& f : o.filters) q.filters.push_back({Text(f.label), Text(f.pattern)});
        wire::Message request{{}, std::move(q)};
        static_assert(sizeof(id) == sizeof(request.request_id));
        std::memcpy(request.request_id.data(), &id, sizeof(id));
        // The shared client owns modality, validates the request id, cardinality,
        // capability negotiation and terminal state, including cancellation.
        const auto out = wire::RunPickerClientDetailed(exe, std::move(request), owner, cancel);
        const auto* r = std::get_if<wire::Response>(&out.response.body);
        if (!r) return Error(ERROR_INVALID_DATA);
        if (r->status == wire::Status::Cancelled) return {Status::Cancelled, 0, {}, 0};
        if (r->status == wire::Status::Unsupported) return {Status::Unsupported, ERROR_NOT_SUPPORTED, {}, 0};
        if (r->status != wire::Status::Accepted) return Error(r->error_code ? r->error_code : ERROR_GEN_FAILURE);
        Result result{Status::Accepted, 0, {}, r->filter_index};
        for (const auto& path : r->paths) result.paths.emplace_back(path.begin(), path.end());
        return result;
    } catch (const std::bad_alloc&) { return Error(ERROR_NOT_ENOUGH_MEMORY); }
    catch (...) { return Error(ERROR_GEN_FAILURE); }
}
} // namespace pulse::external_picker
