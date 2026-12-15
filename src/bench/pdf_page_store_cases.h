#pragma once

#include "../preview_host/pdf_page_store.h"
#include <chrono>
#include <fstream>
#include <random>
#include <thread>

inline void TestPdfPageStore(const std::filesystem::path& directory) {
    namespace fs = std::filesystem;
    namespace store = pulse::preview::pdf_store;
    namespace detail = pulse::preview::pdf_store::detail;
    const auto root = fs::absolute(directory) / (L"page-store-" + std::to_wstring(GetTickCount64()));
    std::error_code ec;
    if (!fs::create_directory(root, ec)) {
        Check(false, "create isolated PDF page store");
        return;
    }
    struct Fixture {
        fs::path path;
        std::optional<std::wstring> cache = detail::Environment(L"PULSE_TEST_PDF_CACHE");
        std::optional<std::wstring> data = detail::Environment(L"PULSE_TEST_DATA_DIR");
        ~Fixture() {
            const BOOL data_ok = SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", data ? data->c_str() : nullptr);
            const BOOL cache_ok = SetEnvironmentVariableW(L"PULSE_TEST_PDF_CACHE", cache ? cache->c_str() : nullptr);
            Check(data_ok && cache_ok, "restore PDF cache environment");
            std::error_code error;
            fs::remove_all(path, error);
            Check(!error, "remove isolated PDF page store");
        }
    } fixture{root};
    if (!SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", root.c_str()) ||
        !SetEnvironmentVariableW(L"PULSE_TEST_PDF_CACHE", root.c_str()) || detail::Root() != root) {
        Check(false, "isolate PDF page store environment");
        return;
    }

    const store::Key key{{8192, 100, 200, 300, true}, 2, 64, 400};
    const auto file = detail::Path(root, detail::Identify(key));
    store::Image source{64, 31, 1024, 496, std::vector<unsigned char>(64 * 31 * 4, 0xff)};
    source.pixels[777] = 0x19;
    store::Image result;
    const auto matches = [&] {
        return result.pixels == source.pixels && result.width == source.width && result.height == source.height &&
               result.source_width == source.source_width && result.source_height == source.source_height;
    };
    Check(!store::Load(key, result), "empty PDF page store misses");
    store::Save(key, source);
    if (!store::Load(key, result) || !matches() || !fs::exists(file)) {
        Check(false, "first persistent PDF page preserves dimensions and pixels");
        return;
    }
    Check(fs::file_size(file) < source.pixels.size(), "lossless PDF page hit uses compressed storage");
    auto changed = key;
    ++changed.page;
    const auto second = detail::Path(root, detail::Identify(changed));
    Check(!store::Load(changed, result) && fs::copy_file(file, second, ec) &&
          !store::Load(changed, result) && matches(), "renamed PDF cache entry cannot satisfy another page");
    changed = key;
    ++changed.edge;
    Check(!store::Load(changed, result), "PDF cache requires exact render edge");
    const auto rejected = [&](auto mutate) {
        auto other = key;
        mutate(other);
        return !store::Load(other, result) && matches();
    };
    Check(rejected([](auto& k) { ++k.stamp.file_index; }) && rejected([](auto& k) { ++k.stamp.volume; }) &&
          rejected([](auto& k) { ++k.stamp.size; }) && rejected([](auto& k) { ++k.stamp.write_time; }) &&
          rejected([](auto& k) { ++k.change_time; }) && rejected([](auto& k) { k.stamp.valid = false; }) &&
          rejected([](auto& k) { k.change_time = 0; }) && rejected([](auto& k) { k.edge = 4097; }),
          "PDF cache tracks file revision, volume, identity and accepts only bounded valid keys");

    auto wrong = source;
    wrong.pixels.pop_back();
    store::Save(key, wrong);
    wrong = source;
    wrong.source_height = 0;
    store::Save(key, wrong);
    wrong = source;
    wrong.width = 0xffffffffu;
    store::Save(key, wrong);
    Check(store::Load(key, result) && matches(), "bad PDF page lengths and dimensions cannot overwrite a hit");
    auto alter = [&](std::streamoff offset) {
        std::fstream stream(file, std::ios::binary | std::ios::in | std::ios::out);
        stream.seekg(offset);
        char byte = 0;
        stream.read(&byte, 1);
        stream.seekp(offset);
        stream.put(static_cast<char>(byte ^ 1));
        stream.close();
        return stream.good() && !store::Load(key, result) && matches();
    };
    Check(alter(offsetof(detail::Header, version)), "unsupported PDF cache version rejected");
    store::Save(key, source);
    Check(alter(offsetof(detail::Header, source_width)), "altered PDF page metadata fails authentication");
    store::Save(key, source);
    Check(alter(static_cast<std::streamoff>(fs::file_size(file) - 1)), "damaged PDF ciphertext rejected");
    fs::resize_file(file, sizeof(detail::Header) - 1);
    Check(!store::Load(key, result) && matches(), "truncated PDF cache cannot publish partial results");

    std::mt19937 noise(93);
    for (auto& pixel : source.pixels) pixel = static_cast<unsigned char>(noise());
    store::Save(key, source);
    Check(store::Load(key, result) && matches(), "PDF cache replaces corrupt data with exact high-entropy pixels");
    {
        std::ifstream stream(file, std::ios::binary);
        std::vector<unsigned char> stored(static_cast<size_t>(fs::file_size(file)));
        stream.read(reinterpret_cast<char*>(stored.data()), static_cast<std::streamsize>(stored.size()));
        Check(stream.good() && std::search(stored.begin(), stored.end(), source.pixels.begin(),
              source.pixels.begin() + 64) == stored.end(), "incompressible PDF pixels are encrypted at rest");
    }
    {
        std::atomic<uint32_t> cancel{17};
        pulse::preview::RequestCancelScope scope(&cancel, 17);
        wrong = source;
        wrong.pixels[0] ^= 1;
        store::Save(key, wrong);
        Check(!store::Load(key, result) && matches(), "cancelled PDF cache lookup publishes nothing");
    }
    Check(store::Load(key, result) && matches(), "cancelled PDF cache write leaves previous generation intact");

    const auto unrelated = root / L"other.ppc";
    const auto abandoned = root / detail::Name(777, L".tmp");
    const auto pending = root / detail::Name(778, L".tmp");
    for (const auto& path : {unrelated, abandoned, pending}) std::ofstream(path).put('x');
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(48);
    fs::last_write_time(abandoned, old);
    fs::last_write_time(second, old);
    detail::Trim(root, 1u << 20, 1);
    Check(!fs::exists(second) && !fs::exists(abandoned) && fs::exists(pending) &&
          fs::exists(unrelated) && store::Load(key, result) && matches(),
          "PDF cache count limit removes oldest entries and only abandoned temp files");
    detail::Trim(root, 1);
    Check(!fs::exists(file) && fs::exists(unrelated) && fs::exists(pending),
          "PDF cache byte limit respects unrelated files and active writers");

    std::thread writer([&] { store::Save(key, wrong); });
    store::Save(key, source);
    writer.join();
    Check(store::Load(key, result) && (matches() || result.pixels == wrong.pixels),
          "concurrent PDF cache writers publish a complete image");
    detail::Trim(root, 1);
    if (!SetEnvironmentVariableW(L"PULSE_TEST_PDF_CACHE", L"off")) {
        Check(false, "disable PDF page store");
        return;
    }
    store::Save(key, source);
    Check(detail::Root().empty() && !fs::exists(file) && !store::Load(key, result), "disabled PDF cache skips I/O");
    Check(SetEnvironmentVariableW(L"PULSE_TEST_PDF_CACHE", L"relative") && detail::Root().empty(),
          "relative PDF cache override cannot escape test isolation");
    Check(SetEnvironmentVariableW(L"PULSE_TEST_PDF_CACHE", nullptr) && detail::Root() == root / L"pdf_pages",
          "test data directory isolates default PDF page store");
}
