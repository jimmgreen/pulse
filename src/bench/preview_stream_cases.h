#pragma once

#include "preview_fixture_zip.h"
#include "preview_host_client.h"
#include "../ui/thumbnail_cache.h"

namespace preview_stream_cases {

using Encoding = pulse::ipc::PreviewTextEncoding;
using Kind = pulse::ipc::PreviewContentKind;
using Bytes = std::vector<unsigned char>;

static Bytes Encode(const std::wstring& value, Encoding encoding) {
    Bytes out;
    if (encoding == Encoding::Utf8 || encoding == Encoding::Utf8Bom) {
        if (encoding == Encoding::Utf8Bom) out = {0xef, 0xbb, 0xbf};
        const auto start = out.size();
        out.resize(start + value.size() * 3);
        const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), reinterpret_cast<char*>(out.data() + start),
            static_cast<int>(out.size() - start), nullptr, nullptr);
        out.resize(start + n);
        return out;
    }
    const bool big = encoding == Encoding::Utf16Be || encoding == Encoding::Utf32Be;
    const unsigned width = encoding == Encoding::Utf32Le || encoding == Encoding::Utf32Be ? 4 : 2;
    auto put = [&](uint32_t unit) {
        for (unsigned j = 0; j < width; ++j)
            out.push_back(static_cast<uint8_t>(unit >> (8 * (big ? width - 1 - j : j))));
    };
    put(0xfeff);
    for (size_t i = 0; i < value.size(); ++i) {
        uint32_t unit = value[i];
        if (width == 4 && unit >= 0xd800 && unit <= 0xdbff && i + 1 < value.size())
            unit = 0x10000 + ((unit - 0xd800) << 10) + (value[++i] - 0xdc00);
        put(unit);
    }
    return out;
}

static Bytes GzipStored(const std::string& svg) {
    std::string gzip("\x1f\x8b\x08\0\0\0\0\0\0\xff\x01", 11);
    const auto size = static_cast<uint16_t>(svg.size());
    preview_fixture::Put16(gzip, size);
    preview_fixture::Put16(gzip, static_cast<uint16_t>(~size));
    gzip += svg;
    preview_fixture::Put32(gzip, preview_fixture::Crc32(svg));
    preview_fixture::Put32(gzip, size);
    return {gzip.begin(), gzip.end()};
}

// Follow the same asynchronous cache -> host -> stream path as Quick Look,
// including the larger response limit for continuation chunks.
static bool CheckClient(const std::filesystem::path& root) {
    using namespace pulse::ui;
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &d3d, nullptr, nullptr)) || FAILED(d3d.As(&dxgi)) ||
        FAILED(D2D1CreateDevice(dxgi.Get(), nullptr, &device)) ||
        FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return false;

    ThumbnailCache cache;
    cache.SetDeviceContext(dc.Get());
    cache.SetQuickLookContent(true);
    const auto path = (root / L"cache.log").wstring();
    const std::wstring contents = std::wstring(87000, L'字') + L"\n\U0001f41f client tail";
    const auto bytes = Encode(contents, Encoding::Utf16Be);
    if (!WriteBytes(path, bytes)) return false;
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file)) return false;
    const uint64_t stamp = (uint64_t(file.ftLastWriteTime.dwHighDateTime) << 32) | file.ftLastWriteTime.dwLowDateTime;
    const auto until = GetTickCount64() + 8000;
    bool more = false;
    uint32_t used = 0;
    std::wstring joined;
    for (;;) {
        const auto state = cache.Draw(dc.Get(), D2D1::RectF(0, 0, 800, 600), path, file.dwFileAttributes,
            1024, 1, stamp, bytes.size(), 1.0f, &joined, &more, &used, true);
        if (state == PreviewDrawResult::Text) break;
        if (state != PreviewDrawResult::Pending || GetTickCount64() >= until) return false;
        Sleep(2);
    }
    if (!more || used != 24002 || joined != contents.substr(0, 12000)) return false;
    uint32_t token = 1;
    while (more && token < 8) {
        auto chunk = cache.FetchStreamChunk(path, file.dwFileAttributes, 1, stamp, bytes.size(), token, true);
        if (chunk.status == ThumbnailCache::StreamChunkStatus::Pending) {
            if (GetTickCount64() >= until) return false;
            Sleep(2);
            continue;
        }
        if (chunk.status != ThumbnailCache::StreamChunkStatus::Ready || !chunk.text ||
            chunk.text_encoding != static_cast<uint32_t>(Encoding::Utf16Be) || chunk.bytes_read <= used) return false;
        joined += *chunk.text;
        used = chunk.bytes_read;
        more = chunk.truncated;
        ++token;
    }
    return joined == contents && used == bytes.size() && !more;
}

static int Run() {
    namespace fs = std::filesystem;
    namespace ipc = pulse::ipc;
    const fs::path root = fs::absolute(fs::path(L"bench_data") /
        (L"preview-stream-" + std::to_wstring(GetCurrentProcessId())));
    if (!fs::create_directories(root)) return 2;
    SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str());
    pulse_test::Host host;
    if (!host.Start()) return 2;
    auto read = [&](const fs::path& file, pulse_test::Result& r, uint32_t token = 0) {
        r = {};
        return host.Request(file.wstring(), r, MAXDWORD, 1024, ipc::PreviewRequestKind::Content,
            ipc::kPreviewRequestFlagRichText | (token ? ipc::kPreviewRequestFlagStreamChunk : 0), token) &&
            r.response.status == 0;
    };
    auto more = [](const pulse_test::Result& r) { return (r.response.flags & ipc::kPreviewFlagTruncated) != 0; };
    auto encoding = [](const pulse_test::Result& r) {
        return static_cast<Encoding>((r.response.flags & ipc::kPreviewFlagEncodingMask) >> ipc::kPreviewFlagEncodingShift);
    };
    pulse_test::Result r;
    for (const auto enc : {Encoding::Utf8, Encoding::Utf8Bom, Encoding::Utf16Le, Encoding::Utf16Be,
                           Encoding::Utf32Le, Encoding::Utf32Be}) {
        const auto id = std::to_wstring(static_cast<uint32_t>(enc));
        const fs::path path = root / (id + L".log");
        // Put surrogate pairs at the 12000-character and 128 KiB boundaries,
        // and use U+4E0A to exercise the embedded 0x0a byte in wide encodings.
        std::wstring source(11999, L'a');
        source[25] = L'\x1b';
        source += L"\U0001f41f";
        source.append(65533, L'上');
        source += L"\U0001f41f";
        source.append(110000, L'中');
        source += L"EOF";
        const auto bytes = Encode(source, enc);
        source[25] = L'\uFFFD';
        bool ok = WriteBytes(path.wstring(), bytes);
        std::wstring joined;
        uint32_t previous = 0, token = 0;
        do {
            ok = ok && read(path, r, token) && r.response.kind == Kind::Text && encoding(r) == enc &&
                !r.text.empty() && !(r.text.back() >= 0xd800 && r.text.back() <= 0xdbff) &&
                r.response.bytes_read > previous && r.response.bytes_read <= bytes.size();
            if (!ok) break;
            previous = r.response.bytes_read;
            joined += r.text;
            ++token;
        } while (more(r) && token < 16);
        Check(ok && token > 1 && !more(r) && previous == bytes.size() && joined == source,
              (L"exact streamed text, encoding " + id).c_str());
        Check(!read(path, r, token), (L"past EOF refused, encoding " + id).c_str());
        const fs::path md = root / (id + L".md");
        std::wstring doc = L"# Hello\n\n";
        for (int i = 0; i < 4000; ++i) doc += L"**中文** \U0001f41f sample\n\n";
        doc += L"# TailMarker\n";
        const auto md_bytes = Encode(doc, enc);
        ok = WriteBytes(md.wstring(), md_bytes) && read(md, r) && r.response.kind == Kind::Markdown &&
            r.text.starts_with(L"PULSEMD\t1\n") && r.text.find(L"Hello") != r.text.npos && more(r);
        token = 0;
        while (ok && more(r) && token < 12) {
            ok = read(md, r, ++token) && r.response.kind == Kind::Markdown &&
                encoding(r) == enc && r.text.starts_with(L"PULSEMDCHUNK\t1\nH\t" + std::to_wstring(token) + L"\t");
        }
        Check(ok && !more(r) && r.response.bytes_read == md_bytes.size() &&
              r.text.find(L"TailMarker") != r.text.npos, (L"Markdown tail, encoding " + id).c_str());
    }

    const auto medium_md = root / L"medium.markdown";
    Check(WriteBytes(medium_md.wstring(), Encode(std::wstring(18000, L'x') + L"\n\n# LastTitle", Encoding::Utf8)) &&
          read(medium_md, r) && r.response.kind == Kind::Markdown && !more(r) &&
          r.text.find(L"LastTitle") != r.text.npos, L"Markdown between 12000 characters and 32 KiB retains the tail");

    const auto log = root / L"jump.log";
    std::wstring lines;
    for (int i = 0; i < 34000; ++i) lines += L"log line " + std::to_wstring(i) + L" \U0001f41f\n";
    Check(WriteBytes(log.wstring(), Encode(lines, Encoding::Utf16Be)) && read(log, r, 5),
          L"direct jump can rebuild an absent text index");
    const auto page = r.text;
    bool ok = true;
    for (int i = 0; i < 6; ++i) {
        auto other = root / (L"other-" + std::to_wstring(i) + L".log");
        ok = ok && WriteBytes(other.wstring(), Encode(std::wstring(18000, L'x'), Encoding::Utf8)) && read(other, r);
    }
    for (uint32_t i = 0; i <= 5; ++i) ok = ok && read(log, r, i);
    Check(ok && r.text == page && !page.empty(), L"random access equals sequential output after rapid switching");
    Check(WriteBytes(log.wstring(), Encode(std::wstring(20000, L'z'), Encoding::Utf8)) &&
          read(log, r, 1) && r.text == std::wstring(8000, L'z') && !more(r), L"file replacement invalidates old offsets");
    const auto replacement = root / L"replacement.tmp";
    const auto original = Encode(std::wstring(30002, L'a'), Encoding::Utf8);
    const auto updated = Encode(std::wstring(15000, L'替'), Encoding::Utf16Le);
    ok = original.size() == updated.size() && WriteBytes(log.wstring(), original) && read(log, r) &&
        WriteBytes(replacement.wstring(), updated);
    if (ok) {
        std::error_code error;
        fs::last_write_time(replacement, fs::last_write_time(log), error);
        ok = !error && fs::last_write_time(replacement) == fs::last_write_time(log) &&
            MoveFileExW(replacement.c_str(), log.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    Check(ok && read(log, r, 1) && encoding(r) == Encoding::Utf16Le && r.text == std::wstring(3000, L'替'),
          L"replacement preserving size and write time does not reuse another file's encoding");
    Check(host.Request(log.wstring(), r, FILE_ATTRIBUTE_OFFLINE, 1024, ipc::PreviewRequestKind::Content,
          ipc::kPreviewRequestFlagStreamChunk, 1) && r.response.status != 0 && !r.response.bytes_read &&
          r.text.empty(), L"offline continuation cannot expose the last preview");
    Check(WriteBytes(log.wstring(), {}) && read(log, r) && r.text.empty() && !more(r), L"empty text has no continuation");
    Check(WriteBytes(log.wstring(), {0xff, 0xfe, 0x41, 0, 0, 0xd8, 0x23}) &&
          read(log, r) && r.text == L"A\uFFFD\uFFFD" && !more(r), L"incomplete UTF-16 ends with replacement characters");
    Check(WriteBytes(log.wstring(), {0, 0, 0xfe, 0xff, 0, 0, 0, 0x41, 0, 0x11, 0, 0, 0x23}) &&
          read(log, r) && r.text == L"A\uFFFD\uFFFD" && !more(r), L"invalid UTF-32 scalar and partial unit are bounded");
    Check(WriteBytes((root / L"sample.bin").wstring(), Bytes(1000, 0)) && read(root / L"sample.bin", r) &&
          r.response.kind == Kind::Hex && more(r) && r.response.bytes_read == 256, L"binary fallback stays limited to 256 bytes");
    Bytes controls(100, 'a');
    for (size_t i : {0u, 15u, 16u, 95u, 99u}) controls[i] = 27;
    controls[5] = 9; controls[6] = 10; controls[7] = 11; controls[8] = 12; controls[9] = 13;
    Check(WriteBytes(log.wstring(), controls) && read(log, r) && r.text.size() == 100 &&
          r.text.substr(5, 5) == L"\t\n\uFFFD\uFFFD\r" && std::count(r.text.begin(), r.text.end(), L'\uFFFD') == 7,
          L"control threshold preserves whitespace and replaces controls across SIMD and tail boundaries");
    controls[50] = 1;
    Check(WriteBytes(log.wstring(), controls) && !read(log, r), L"more than five percent controls is not plain text");
    Check(WriteBytes(log.wstring(), Bytes(18000, 'a')) && read(log, r) && more(r) && r.response.bytes_read == 12000 &&
          read(log, r, 1) && !more(r) && r.text.size() == 6000, L"short ASCII file exceeding the first page retains its tail");

    const auto xml = root / L"nested.xml";
    const std::string markup = "<root><e a='v'>&amp; text</e><e>a<b/>c</e></root>";
    Check(WriteBytes(xml.wstring(), Bytes(markup.begin(), markup.end())) && read(xml, r) &&
          r.response.kind == Kind::Tree && r.text.find(L"\t& text\tattributes-v1") != r.text.npos &&
          r.text.find(L"\t3\t\tattributes-v1") != r.text.npos, L"XML retains folded text, mixed children and attributes");
    const auto json = root / L"array.json";
    std::string array = "[";
    for (int i = 0; i < 12000; ++i) array += "[1,2,3,4,5,6,7,8,9,10,11,12],";
    Check(WriteBytes(json.wstring(), Bytes(array.begin(), array.end())) && read(json, r) &&
          r.response.kind == Kind::Tree && r.text.find(L"\nN\t") == r.text.npos &&
          r.text.find(L"\teof\t") != r.text.npos, L"malformed JSON beyond the node cap still reports an error");
    array.back() = ']';
    Check(WriteBytes(json.wstring(), Bytes(array.begin(), array.end())) && read(json, r) && more(r) &&
          r.response.kind == Kind::Tree && r.text.size() <= ipc::kPreviewMaxTableChars &&
          r.text.find(L"N\t0\ta\t\t\t12000\t\n") != r.text.npos &&
          r.text.find(L"N\t1\ta\t\t\t12\t\n") != r.text.npos, L"large arrays retain full counts and complete records");

    const auto svg = root / L"shape.svg";
    const auto svgz = root / L"shape.svgz";
    const std::string shape = "<svg xmlns='http://www.w3.org/2000/svg' width='32' height='24'>"
        "<rect width='32' height='24' fill='#aa2244'/></svg>";
    pulse_test::Result plain;
    auto packed = GzipStored(shape);
    Check(WriteBytes(svg.wstring(), Bytes(shape.begin(), shape.end())) && WriteBytes(svgz.wstring(), packed) &&
          read(svg, plain) && read(svgz, r) && r.response.kind == Kind::Bitmap && HasInk(r) &&
          r.pixels == plain.pixels && r.response.source_width == 32 && r.response.source_height == 24,
          L"SVGZ and SVG render identical pixels and intrinsic size");
    packed[packed.size() - 8] ^= 1;
    Check(WriteBytes(svgz.wstring(), packed) && !read(svgz, r) && r.pixels.empty(), L"SVGZ CRC mismatch is rejected");
    packed = GzipStored(shape);
    packed.back() = 0x40;
    Check(WriteBytes(svgz.wstring(), packed) && !read(svgz, r) && r.pixels.empty(), L"SVGZ expansion above budget is rejected");
    packed = GzipStored("<svg xmlns='http://www.w3.org/2000/svg'><text>未渲染</text></svg>");
    Check(WriteBytes(svgz.wstring(), packed) && read(svgz, r) && r.response.kind == Kind::Text &&
          r.text.find(L"未渲染") != r.text.npos && r.error.starts_with(L"svg-"),
          L"unsupported SVGZ markup keeps decoded source and warning");
    Check(host.Request(svgz.wstring(), r, MAXDWORD, 128, ipc::PreviewRequestKind::Content,
          ipc::kPreviewRequestFlagGrid) && r.response.status != 0 && r.text.empty(),
          L"unsupported SVGZ grid does not send source text");
    const std::string annotated = "<svg xmlns='http://www.w3.org/2000/svg'><text>" +
        std::string(50000, 'a') + "TailMarker</text></svg>";
    Check(WriteBytes(svgz.wstring(), GzipStored(annotated)) && read(svgz, r) && more(r) &&
          r.response.kind == Kind::Text && read(svgz, r, 1) && !more(r) &&
          r.response.bytes_read == annotated.size() && r.text.ends_with(L"TailMarker</text></svg>"),
          L"SVGZ fallback continues by uncompressed XML offset");
    host.Stop();
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Check(SUCCEEDED(com) && CheckClient(root), L"Quick Look cache consumes multiple UTF-16 BE chunks through the production host");
    if (SUCCEEDED(com)) CoUninitialize();
    std::error_code ec;
    fs::remove_all(root, ec);
    Check(!ec, L"clean stream fixtures");
    std::wprintf(L"%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}

} // namespace preview_stream_cases
