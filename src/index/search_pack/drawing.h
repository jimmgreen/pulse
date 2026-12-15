#pragma once
#include "assets.h"
#include "../document_protocol.h"
#include <objbase.h>
#include <wrl/client.h>
#include <memory>

namespace pulse::index::drawing {
// Windows Framework v4 hosting ABI (mscoree.idl). The native Windows SDK
// build does not require the separate .NET Framework developer pack.
struct __declspec(uuid("90F1A06C-7712-4762-86B5-7A5EBA6BDB02")) RuntimeHost : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Start() = 0;
    virtual HRESULT STDMETHODCALLTYPE Stop() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetHostControl(IUnknown*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCLRControl(IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnloadAppDomain(DWORD, BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE ExecuteInAppDomain(DWORD, HRESULT (STDMETHODCALLTYPE*)(void*), void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentAppDomainId(DWORD*) = 0;
    virtual HRESULT STDMETHODCALLTYPE ExecuteApplication(PCWSTR, DWORD, PCWSTR*, DWORD, PCWSTR*, int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE ExecuteInDefaultAppDomain(PCWSTR, PCWSTR, PCWSTR, PCWSTR, DWORD*) = 0;
};

inline Microsoft::WRL::ComPtr<RuntimeHost> Load() {
    if (!enhanced::HasAsset(L"Pulse.Drawing.dll") || !enhanced::HasAsset(L"ACadSharp.dll")) return {};
    // Keep the shim and the runtime alive only within this document worker.
    const auto shim = LoadLibraryExW(L"mscoree.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!shim) return {};
    using Bind = HRESULT(STDAPICALLTYPE*)(PCWSTR, PCWSTR, DWORD, REFCLSID, REFIID, void**);
    const auto bind = reinterpret_cast<Bind>(GetProcAddress(shim, "CorBindToRuntimeEx"));
    constexpr CLSID host = {0x90f1a06e, 0x7712, 0x4762, {0x86, 0xb5, 0x7a, 0x5e, 0xba, 0x6b, 0xdb, 0x02}};
    Microsoft::WRL::ComPtr<RuntimeHost> runtime;
    if (!bind || FAILED(bind(L"v4.0.30319", L"wks", 0, host, IID_PPV_ARGS(&runtime))) ||
        !runtime || FAILED(runtime->Start())) return {};
    return runtime;
}

inline HRESULT Extract(HANDLE file, std::wstring& body) {
    static const auto runtime = Load();
    if (!runtime) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    // Pass the already validated, share-locked file handle. No path reopening,
    // external references or temporary plaintext files are needed.
    wchar_t* output = nullptr;
    const std::wstring args = std::to_wstring(reinterpret_cast<uintptr_t>(file)) + L"," +
        std::to_wstring(reinterpret_cast<uintptr_t>(&output)) + L"," + std::to_wstring(document::kMaximumTextChars);
    DWORD error = ERROR_BAD_FORMAT;
    const HRESULT hr = runtime->ExecuteInDefaultAppDomain((enhanced::Directory() / L"Pulse.Drawing.dll").c_str(),
        L"Pulse.Search.DrawingText", L"Read", args.c_str(), &error);
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(output, &CoTaskMemFree);
    if (FAILED(hr)) return hr;
    if (error) return HRESULT_FROM_WIN32(error);
    if (!output) return E_UNEXPECTED;
    body.assign(output);
    return S_OK;
}
} // namespace pulse::index::drawing
