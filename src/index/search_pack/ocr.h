#pragma once
#include <windows.h>
#include <string>

namespace pulse::index::enhanced {
HRESULT RecognizeImage(HANDLE file, uint64_t bytes, std::wstring& output);
HRESULT RecognizePage(const unsigned char* bgra, unsigned width, unsigned height, std::wstring& output);
} // namespace pulse::index::enhanced
