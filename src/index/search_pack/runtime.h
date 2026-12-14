#pragma once
#include "assets.h"
#include <bit>
#include <fstream>
#include <stdexcept>
#include <vector>

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#undef ORT_API_MANUAL_INIT

namespace pulse::index::enhanced {
// No import-library dependency. Plain search, previews and text-layer PDFs
// do not initialize the runtime. The search and parser processes own its lifetime.
inline Ort::Env& Runtime() {
    static Ort::Env env = [] {
        if (!HasAsset(L"onnxruntime.dll")) throw std::runtime_error("missing search runtime");
        const HMODULE module = LoadLibraryExW((Directory() / L"onnxruntime.dll").c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) throw std::runtime_error("cannot load search runtime");
        const auto get = std::bit_cast<decltype(&OrtGetApiBase)>(GetProcAddress(module, "OrtGetApiBase"));
        const auto* api = get ? get()->GetApi(ORT_API_VERSION) : nullptr;
        if (!api) { FreeLibrary(module); throw std::runtime_error("incompatible search runtime"); }
        Ort::InitApi(api);
        return Ort::Env(ORT_LOGGING_LEVEL_ERROR, "Pulse.Search");
    }();
    return env;
}
inline Ort::Session Model(const wchar_t* name, int intra_threads = 2) {
    auto& env = Runtime();
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(intra_threads);
    options.SetInterOpNumThreads(1);
    options.AddConfigEntry("session.intra_op.allow_spinning", "0");
    options.DisableCpuMemArena();
    options.DisableMemPattern();
    return Ort::Session(env, (Directory() / name).c_str(), options);
}
inline std::vector<std::wstring> Words(const wchar_t* file) {
    std::ifstream input(Directory() / file);
    std::vector<std::wstring> result;
    for (std::string line; std::getline(input, line);) {
        if (line.size() > 4096 || result.size() >= 65536) throw std::runtime_error("invalid vocabulary");
        const int bytes = static_cast<int>(line.size());
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line.data(), bytes, nullptr, 0);
        if (!n && bytes) throw std::runtime_error("invalid vocabulary encoding");
        auto& word = result.emplace_back(n, L'\0');
        if (n) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line.data(), bytes, word.data(), n);
    }
    if (!input.eof() || result.empty()) throw std::runtime_error("missing vocabulary");
    return result;
}
} // namespace pulse::index::enhanced
