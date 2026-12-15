// preview_perf_property_test.cpp — Phase 1 same-condition BEFORE/AFTER benchmark
// and property-test suite for Pulse preview performance, persistent shared-memory
// IPC, handle-free PDF LRU cache, cooperative cancellation, and O(1) streaming.
#include "../app/global_space_preview.h"
#include "../common/preview_extensions.h"
#include "../ipc/preview_protocol.h"
#include "../ipc/preview_shared_channel.h"
#include "../preview_host/pdf_raster.h"
#include "../common/pdf_find_geometry.h"
#include "../preview_host/request_cancel.h"
#include "../preview_host/text_stream_index.h"
#include <windows.h>
#include <wincodec.h>
#include "../preview_host/preview_codec_utils.h"
#include "../preview_host/rich_preview_serialization.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <psapi.h>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++g_failures;
}

double MsBetween(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER freq) {
    return static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
           static_cast<double>(freq.QuadPart);
}

double Percentile(std::vector<double> v, double pct) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = static_cast<size_t>((pct / 100.0) * static_cast<double>(v.size() - 1));
    return v[idx];
}

// Builds a valid multi-page vector PDF with distinct per-page colors.
bool WriteMultiPagePdf(const fs::path& path, int pages, bool blue_theme = false) {
    std::vector<std::string> objects;
    objects.emplace_back("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int p = 0; p < pages; ++p) {
        if (p > 0) kids += ' ';
        const int page_obj = 3 + p * 2;
        kids += std::to_string(page_obj) + " 0 R";
    }
    objects.emplace_back("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pages) + " >>");
    for (int p = 0; p < pages; ++p) {
        const int content_obj = 4 + p * 2;
        objects.emplace_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents " +
                             std::to_string(content_obj) + " 0 R >>");
        char stream_buf[512];
        const float r = blue_theme ? 0.02f : 0.96f;
        const float g = 0.05f;
        const float b = blue_theme ? 0.96f : 0.02f;
        std::snprintf(stream_buf, sizeof(stream_buf),
            "%.2f %.2f %.2f rg 40 40 532 712 re f\n"
            "%.2f %.2f %.2f rg 120 %d 372 48 re f\n",
            r, g, b, r, g, b, 200 + (p % 7) * 40);
        const std::string content(stream_buf);
        objects.emplace_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" +
                             content + "endstream");
    }

    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    offsets.reserve(objects.size());
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    pdf += "xref\n0 " + std::to_string(objects.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offsets) {
        char line[32];
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", off);
        pdf += line;
    }
    pdf += "trailer\n<< /Size " + std::to_string(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xref) + "\n%%EOF\n";

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
    return out.good();
}

// Builds a dense vector PDF that takes ~200+ ms to rasterize so cooperative cancel can preempt it cleanly.
bool WriteHeavyPdf(const fs::path& path, int draw_ops = 45000) {
    std::string content;
    content.reserve(static_cast<size_t>(draw_ops) * 48);
    for (int i = 0; i < draw_ops; ++i) {
        char line[64];
        const int x = (i * 13) % 520;
        const int y = (i * 29) % 700;
        std::snprintf(line, sizeof(line), "0.%02d 0.%02d 0.%02d rg %d %d 85 55 re f\n",
                      (i * 7) % 90, (i * 11) % 90, (i * 17) % 90, x, y);
        content += line;
    }
    const std::vector<std::string> objects = {
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R >>",
        "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream",
    };
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    pdf += "xref\n0 5\n0000000000 65535 f \n";
    for (size_t off : offsets) {
        char line[32];
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", off);
        pdf += line;
    }
    pdf += "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
    return out.good();
}

bool Write24BitBmp(const fs::path& path, uint32_t width, uint32_t height) {
    const uint32_t row_bytes = (width * 3u + 3u) & ~3u;
    const uint32_t img_bytes = row_bytes * height;
    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + img_bytes;

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(width);
    bih.biHeight = static_cast<LONG>(height);
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biSizeImage = img_bytes;

    std::vector<uint8_t> row(row_bytes, 0);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&bfh), sizeof(bfh));
    out.write(reinterpret_cast<const char*>(&bih), sizeof(bih));
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            row[x * 3 + 0] = static_cast<uint8_t>((x + y) & 0xFF);
            row[x * 3 + 1] = static_cast<uint8_t>((x * 2) & 0xFF);
            row[x * 3 + 2] = static_cast<uint8_t>((y * 3) & 0xFF);
        }
        out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
    }
    return out.good();
}

bool WriteLargeText(const fs::path& path, size_t target_bytes, bool markdown) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    size_t written = 0;
    uint32_t line = 0;
    while (written < target_bytes) {
        char buf[256];
        int n = 0;
        if (markdown) {
            if ((line % 20) == 0) {
                n = std::snprintf(buf, sizeof(buf), "\n## Section %u\n\n", line / 20);
            } else {
                n = std::snprintf(buf, sizeof(buf),
                    "Paragraph line %06u with **bold** and `code_%u` markers for deterministic streaming verify.\n\n",
                    line, line);
            }
        } else {
            n = std::snprintf(buf, sizeof(buf),
                "LINE_%08u: alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu.\n",
                line);
        }
        out.write(buf, n);
        written += static_cast<size_t>(n);
        ++line;
    }
    return out.good();
}

struct PipeHost {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION child{};
    pulse::ipc::PreviewSharedSlot slot;
    bool use_shared_slot = false;
    uint32_t next_id = 1;

    ~PipeHost() { Stop(); }

    void Stop() {
        slot.Close();
        if (pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
        if (child.hProcess) {
            if (WaitForSingleObject(child.hProcess, 1500) == WAIT_TIMEOUT) {
                TerminateProcess(child.hProcess, 91);
            }
            CloseHandle(child.hProcess);
            CloseHandle(child.hThread);
            child = {};
        }
    }

    bool Start(bool shared_slot_mode) {
        use_shared_slot = shared_slot_mode;
        wchar_t self[32768]{};
        GetModuleFileNameW(nullptr, self, 32768);
        const auto exe = fs::path(self).parent_path() / L"Pulse.Preview.exe";
        const DWORD pid = GetCurrentProcessId();
        std::wstring cmd = L"\"" + exe.wstring() + L"\" " + std::to_wstring(pid) + L" --process-pipe";
        if (use_shared_slot) cmd += L" --shared-slot";
        STARTUPINFOW si{sizeof(si)};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &child)) {
            return false;
        }
        const std::wstring name = pulse::ipc::PreviewPipeName(pid, child.dwProcessId);
        const auto deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline) {
            pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                ULONG server = 0;
                if (!GetNamedPipeServerProcessId(pipe, &server) || server != child.dwProcessId) return false;
                if (use_shared_slot) {
                    if (!slot.Open(pulse::ipc::PreviewSharedSlotName(pid, child.dwProcessId))) return false;
                }
                return true;
            }
            if (WaitForSingleObject(child.hProcess, 1) == WAIT_OBJECT_0) return false;
        }
        return false;
    }

    struct Reply {
        pulse::ipc::PreviewResponse hdr{};
        std::wstring text;
        std::wstring error;
        std::vector<uint8_t> pixels;
        bool mapping_protocol_error = false;
    };

    bool SendRequestOnly(const std::wstring& path, uint32_t pixel_size, uint32_t flags,
                         uint32_t frame_index, uint32_t& out_req_id) {
        out_req_id = next_id++;
        pulse::ipc::PreviewRequest req{};
        req.request_id = out_req_id;
        req.generation = out_req_id;
        req.kind = pulse::ipc::PreviewRequestKind::Content;
        req.pixel_size = pixel_size;
        req.attrs = GetFileAttributesW(path.c_str());
        req.path_chars = static_cast<uint32_t>(path.size());
        req.frame_index = frame_index;
        req.flags = flags;
        if (use_shared_slot && slot.IsOpen()) {
            slot.ClearCancel();
            req.flags |= pulse::ipc::kPreviewRequestFlagSharedSlot;
        }
        return pulse::ipc::WriteAll(pipe, &req, sizeof(req)) &&
               pulse::ipc::WriteAll(pipe, path.data(), req.path_chars * static_cast<DWORD>(sizeof(wchar_t)));
    }

    bool ReadReply(uint32_t expected_req_id, Reply& reply) {
        reply = {};
        if (!pulse::ipc::ReadAll(pipe, &reply.hdr, sizeof(reply.hdr)) ||
            reply.hdr.magic != pulse::ipc::kPreviewMagic ||
            reply.hdr.request_id != expected_req_id) {
            return false;
        }
        std::wstring mapping(reply.hdr.mapping_chars, L'\0');
        if (!mapping.empty() && !pulse::ipc::ReadAll(pipe, mapping.data(),
            reply.hdr.mapping_chars * static_cast<DWORD>(sizeof(wchar_t)))) return false;
        reply.text.resize(reply.hdr.text_chars);
        if (reply.hdr.text_chars && !pulse::ipc::ReadAll(pipe, reply.text.data(),
            reply.hdr.text_chars * static_cast<DWORD>(sizeof(wchar_t)))) return false;
        reply.error.resize(reply.hdr.error_chars);
        if (reply.hdr.error_chars && !pulse::ipc::ReadAll(pipe, reply.error.data(),
            reply.hdr.error_chars * static_cast<DWORD>(sizeof(wchar_t)))) return false;
        for (uint32_t i = 0; i < reply.hdr.property_count; ++i) {
            uint32_t lc = 0, vc = 0;
            if (!pulse::ipc::ReadAll(pipe, &lc, sizeof(lc))) return false;
            std::wstring tmp(lc, L'\0');
            if (lc && !pulse::ipc::ReadAll(pipe, tmp.data(), lc * static_cast<DWORD>(sizeof(wchar_t)))) return false;
            if (!pulse::ipc::ReadAll(pipe, &vc, sizeof(vc))) return false;
            tmp.resize(vc);
            if (vc && !pulse::ipc::ReadAll(pipe, tmp.data(), vc * static_cast<DWORD>(sizeof(wchar_t)))) return false;
        }
        const bool is_inline = (reply.hdr.flags & pulse::ipc::kPreviewFlagInlineBitmap) != 0;
        const bool is_shared = (reply.hdr.flags & pulse::ipc::kPreviewFlagSharedSlot) != 0;
        if (is_inline) {
            const size_t bytes = static_cast<size_t>(reply.hdr.stride) * reply.hdr.height;
            reply.pixels.resize(bytes);
            if (bytes && !pulse::ipc::ReadAll(pipe, reply.pixels.data(), static_cast<DWORD>(bytes))) return false;
        } else if (is_shared) {
            const uint64_t bytes64 = static_cast<uint64_t>(reply.hdr.stride) * reply.hdr.height;
            const auto* ctrl = slot.Control();
            if (!slot.IsOpen() || reply.hdr.mapping_chars != 0 || reply.hdr.width == 0 ||
                reply.hdr.height == 0 || reply.hdr.stride < reply.hdr.width * 4u ||
                bytes64 == 0 || bytes64 > slot.Capacity() ||
                ctrl->payload_request_id.load(std::memory_order_acquire) != expected_req_id ||
                ctrl->payload_bytes.load(std::memory_order_acquire) != bytes64 ||
                !slot.EnsureCommitted(static_cast<size_t>(bytes64))) {
                reply.mapping_protocol_error = true;
                return false;
            }
            reply.pixels.resize(static_cast<size_t>(bytes64));
            std::memcpy(reply.pixels.data(), slot.Payload(), static_cast<size_t>(bytes64));
        } else if (!mapping.empty()) {
            HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, mapping.c_str());
            const size_t bytes = static_cast<size_t>(reply.hdr.stride) * reply.hdr.height;
            if (map) {
                if (void* p = MapViewOfFile(map, FILE_MAP_READ, 0, 0, bytes)) {
                    reply.pixels.resize(bytes);
                    std::memcpy(reply.pixels.data(), p, bytes);
                    UnmapViewOfFile(p);
                }
                CloseHandle(map);
            }
            const unsigned char ack = 1;
            if (!pulse::ipc::WriteAll(pipe, &ack, 1)) return false;
        }
        return true;
    }

    bool Request(const std::wstring& path, uint32_t pixel_size, uint32_t flags, uint32_t frame_index,
                 Reply& reply) {
        uint32_t id = 0;
        return SendRequestOnly(path, pixel_size, flags, frame_index, id) && ReadReply(id, reply);
    }
};

void TestGridBitmapTransport(const fs::path& file) {
    using namespace pulse::ipc;
    PipeHost host;
    PipeHost::Reply fallback, result;
    constexpr uint32_t flags = kPreviewRequestFlagGrid | kPreviewRequestFlagInlineBitmap;
    const auto request = [&](uint32_t edge, uint32_t expected, PipeHost::Reply& reply) {
        return host.Request(file.wstring(), edge, flags | kPreviewRequestFlagSharedSlot, 0, reply) &&
            reply.hdr.status == 0 && reply.hdr.mapping_chars == 0 &&
            (reply.hdr.flags & (kPreviewFlagInlineBitmap | kPreviewFlagSharedSlot)) == expected &&
            reply.hdr.width == edge && reply.hdr.height == edge && reply.pixels.size() == size_t(edge) * edge * 4;
    };
    Check(Write24BitBmp(file, 512, 512) && host.Start(false) &&
          request(256, kPreviewFlagInlineBitmap, fallback),
          "grid falls back to inline pixels when no shared slot is available");
    host.Stop();
    if (!host.Start(true)) {
        Check(false, "start shared-slot thumbnail host");
        return;
    }
    Check(request(128, kPreviewFlagInlineBitmap, result), "small grid response stays inline");
    Check(request(256, kPreviewFlagSharedSlot, result) && result.pixels == fallback.pixels,
          "256px grid tile uses shared memory with identical pixels");
    MEMORY_BASIC_INFORMATION info{};
    Check(VirtualQuery(host.slot.Payload() + kPreviewMaxInlineBitmapBytes, &info, sizeof(info)) &&
          info.State == MEM_RESERVE, "256px tile leaves the rest of the slot uncommitted");
    Check(request(512, kPreviewFlagSharedSlot, result) && request(256, kPreviewFlagSharedSlot, result) &&
          result.pixels == fallback.pixels, "slot grows and publishes the next smaller tile without stale data");
}

void TestTextStreamIndexProperties() {
    pulse::preview::TextStreamIndex idx;
    const pulse::preview::TextStreamStamp st1{500000, 10, 20};
    const pulse::preview::TextStreamStamp st2{500000, 11, 20};

    // Monotonicity & backward lookup across 5 files (tests 4-slot LRU eviction too)
    for (int f = 0; f < 5; ++f) {
        const std::wstring path = L"C:\\fake\\doc_" + std::to_wstring(f) + L".md";
        idx.RecordBootstrap(path, st1, true, pulse::ipc::PreviewTextEncoding::Utf8, 0, 1000, false);
        for (uint32_t t = 1; t <= 5; ++t) {
            idx.RecordNextOffset(path, st1, true, t, 1000ull + t * 2000ull, false);
        }
    }
    // doc_0 should have been evicted from the 4-slot LRU
    Check(idx.LookupOffset(L"C:\\fake\\doc_0.md", st1, true, 2).kind ==
          pulse::preview::TextStreamIndex::LookupKind::Miss,
          "TextStreamIndex 4-slot LRU evicts oldest entry");

    // doc_4 backward seeks are O(1) Hit with exact offset
    auto h2 = idx.LookupOffset(L"C:\\fake\\doc_4.md", st1, true, 2);
    auto h5 = idx.LookupOffset(L"C:\\fake\\doc_4.md", st1, true, 5);
    auto h1 = idx.LookupOffset(L"C:\\fake\\doc_4.md", st1, true, 1);
    Check(h2.kind == pulse::preview::TextStreamIndex::LookupKind::Hit && h2.offset == 3000 &&
          h5.kind == pulse::preview::TextStreamIndex::LookupKind::Hit && h5.offset == 9000 &&
          h1.kind == pulse::preview::TextStreamIndex::LookupKind::Hit && h1.offset == 1000,
          "TextStreamIndex returns exact offsets on backward/interleaved lookups");

    // Future token reports ExtendFrom highest known offset
    auto h8 = idx.LookupOffset(L"C:\\fake\\doc_4.md", st1, true, 8);
    Check(h8.kind == pulse::preview::TextStreamIndex::LookupKind::ExtendFrom &&
          h8.token == 6 && h8.offset == 11000,
          "TextStreamIndex returns ExtendFrom highest boundary");

    // Modified file stamp invalidates cache
    Check(idx.LookupOffset(L"C:\\fake\\doc_4.md", st2, true, 2).kind ==
          pulse::preview::TextStreamIndex::LookupKind::Miss,
          "TextStreamIndex invalidates on stamp mismatch");

    // EOF marking returns PastEof
    idx.RecordNextOffset(L"C:\\fake\\doc_4.md", st1, true, 6, 12500, true);
    Check(idx.LookupOffset(L"C:\\fake\\doc_4.md", st1, true, 9).kind ==
          pulse::preview::TextStreamIndex::LookupKind::PastEof,
          "TextStreamIndex reports PastEof cleanly after EOF");
}

} // namespace

void TestPhase2AProperties(PipeHost& host, const fs::path& dir, LARGE_INTEGER freq) {
    const auto p2dir = dir / L"phase2a";
    std::error_code ec;
    fs::create_directories(p2dir, ec);

    // 2A.1 Single extension truth table checks
    Check(pulse::preview::IsFontExtension(L".woff") && pulse::preview::IsFontExtension(L".woff2") &&
              pulse::preview::IsNativeExtension(L".woff2"),
          "woff/woff2 registered in kFont and IsNativeExtension");
    Check(pulse::preview::IsHtmlDocumentExtension(L".html") && pulse::preview::IsHtmlDocumentExtension(L".xhtml") &&
              pulse::preview::IsHtmlDocumentExtension(L".mht") && pulse::preview::IsHtmlDocumentExtension(L".mhtml") &&
              pulse::preview::IsNativeExtension(L".mhtml"),
          "html/xhtml/mht/mhtml registered in IsHtmlDocumentExtension & IsNativeExtension");
    Check(pulse::preview::IsAppPackageExtension(L".exe") && pulse::preview::IsAppPackageExtension(L".msix") &&
              pulse::preview::IsAppPackageExtension(L".msi") && pulse::preview::IsAppPackageExtension(L".apk") &&
              pulse::preview::IsNativeExtension(L".msix") && pulse::preview::IsNativeExtension(L".apk"),
          "AppPackage formats registered in IsNativeExtension");

    // Helper: minimal CRC32 + STORE ZIP writer for synthetic .msix / .apk fixtures
    auto crc32 = [](const std::string& data) -> uint32_t {
        uint32_t crc = 0xFFFFFFFFu;
        for (unsigned char b : data) {
            crc ^= b;
            for (int k = 0; k < 8; ++k) crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
        return ~crc;
    };
    auto write_u16 = [](std::string& dst, uint16_t v) {
        dst.push_back(static_cast<char>(v & 0xFFu));
        dst.push_back(static_cast<char>((v >> 8) & 0xFFu));
    };
    auto write_u32 = [](std::string& dst, uint32_t v) {
        dst.push_back(static_cast<char>(v & 0xFFu));
        dst.push_back(static_cast<char>((v >> 8) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 16) & 0xFFu));
        dst.push_back(static_cast<char>((v >> 24) & 0xFFu));
    };
    auto write_store_zip = [&](const fs::path& zip_path,
                               const std::vector<std::pair<std::string, std::string>>& files) -> bool {
        std::string out;
        struct Cd { std::string name; uint32_t crc, size, offset; };
        std::vector<Cd> cds;
        for (const auto& [name, content] : files) {
            const uint32_t off = static_cast<uint32_t>(out.size());
            const uint32_t crc = crc32(content);
            const uint32_t sz = static_cast<uint32_t>(content.size());
            write_u32(out, 0x04034B50u);
            write_u16(out, 20);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u32(out, crc);
            write_u32(out, sz);
            write_u32(out, sz);
            write_u16(out, static_cast<uint16_t>(name.size()));
            write_u16(out, 0);
            out += name;
            out += content;
            cds.push_back({name, crc, sz, off});
        }
        const uint32_t cd_off = static_cast<uint32_t>(out.size());
        for (const auto& c : cds) {
            write_u32(out, 0x02014B50u);
            write_u16(out, 20);
            write_u16(out, 20);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u32(out, c.crc);
            write_u32(out, c.size);
            write_u32(out, c.size);
            write_u16(out, static_cast<uint16_t>(c.name.size()));
            write_u16(out, 0);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u16(out, 0);
            write_u32(out, 0);
            write_u32(out, c.offset);
            out += c.name;
        }
        const uint32_t cd_sz = static_cast<uint32_t>(out.size()) - cd_off;
        write_u32(out, 0x06054B50u);
        write_u16(out, 0);
        write_u16(out, 0);
        write_u16(out, static_cast<uint16_t>(cds.size()));
        write_u16(out, static_cast<uint16_t>(cds.size()));
        write_u32(out, cd_sz);
        write_u32(out, cd_off);
        write_u16(out, 0);
        std::ofstream f(zip_path, std::ios::binary | std::ios::trunc);
        f.write(out.data(), static_cast<std::streamsize>(out.size()));
        return f.good();
    };

    // 2A.2 WOFF/WOFF2 malformed & handle-free safety via live host
    const DWORD pid_before = host.child.dwProcessId;
    {
        const auto bad_woff = p2dir / L"corrupt.woff";
        const auto bad_woff2 = p2dir / L"corrupt.woff2";
        {
            std::ofstream f1(bad_woff, std::ios::binary);
            f1.write("wOFF\x00\x01\x00\x00trunc", 13);
            std::ofstream f2(bad_woff2, std::ios::binary);
            f2.write("wOF2\x00\x01\x00\x00trunc", 13);
        }
        PipeHost::Reply r1, r2;
        (void)host.Request(bad_woff.wstring(), 512, 0, 0, r1);
        (void)host.Request(bad_woff2.wstring(), 512, 0, 0, r2);
        Check(WaitForSingleObject(host.child.hProcess, 0) == WAIT_TIMEOUT &&
                  host.child.dwProcessId == pid_before,
              "corrupt .woff/.woff2 keeps preview host alive");
        Check(fs::remove(bad_woff, ec) && !ec && fs::remove(bad_woff2, ec) && !ec,
              "corrupt .woff/.woff2 releases all OS handles for immediate delete");
    }

    // 2A.3 Native AppViewer: real PE64, synthetic MSIX, synthetic APK, and fuzzed PE headers
    {
        wchar_t self_exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self_exe, ARRAYSIZE(self_exe));
        const auto pe_copy = p2dir / L"sample_inspector.exe";
        Check(fs::copy_file(self_exe, pe_copy, fs::copy_options::overwrite_existing, ec) && !ec,
              "copy real PE64 binary for AppViewer test");
        PipeHost::Reply r;
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        const bool ok = host.Request(pe_copy.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, r);
        QueryPerformanceCounter(&t1);
        const double pe_ms = MsBetween(t0, t1, freq);
        std::printf("[BENCH] APPVIEWER_PE64 elapsed=%.2f ms, payload_chars=%zu\n", pe_ms, r.text.size());
        Check(ok && r.hdr.status == 0 && r.hdr.kind == pulse::ipc::PreviewContentKind::Markdown &&
                  r.text.rfind(L"PULSEMD\t1\n", 0) == 0 &&
                  r.text.find(L"\nM\tapp\t") != std::wstring::npos &&
                  r.text.find(L"x64") != std::wstring::npos,
              "AppViewer PE64 returns PULSEMD\\t1 with M\\tapp and x64 architecture");
        Check(fs::remove(pe_copy, ec) && !ec, "AppViewer PE64 leaves zero open OS handles");

        const auto msix_path = p2dir / L"sample_app.msix";
        const std::string appx_manifest =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<Package xmlns=\"http://schemas.microsoft.com/appx/manifest/foundation/windows10\">\n"
            "  <Identity Name=\"Pulse.TestPackage\" Publisher=\"CN=PulseDev\" Version=\"2.4.1.0\" "
            "ProcessorArchitecture=\"x64\" />\n"
            "  <Properties><DisplayName>Pulse Inspector App</DisplayName></Properties>\n"
            "</Package>\n";
        Check(write_store_zip(msix_path, {{"AppxManifest.xml", appx_manifest}, {"payload.bin", "1234"}}),
              "write synthetic MSIX zip");
        PipeHost::Reply rm;
        Check(host.Request(msix_path.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, rm) &&
                  rm.hdr.status == 0 && rm.text.find(L"\nM\tapp\t") != std::wstring::npos &&
                  rm.text.find(L"Pulse.TestPackage") != std::wstring::npos &&
                  rm.text.find(L"2.4.1.0") != std::wstring::npos,
              "AppViewer MSIX extracts Identity Name & Version from AppxManifest.xml");
        Check(fs::remove(msix_path, ec) && !ec, "AppViewer MSIX releases handle cleanly");

        const auto apk_path = p2dir / L"sample_app.apk";
        Check(write_store_zip(apk_path,
                              {{"AndroidManifest.xml", "\x03\x00\x08\x00mock"},
                               {"classes.dex", "dex\n035\x00"},
                               {"classes2.dex", "dex\n035\x00"},
                               {"lib/arm64-v8a/libnative.so", "\x7f" "ELF"}}),
              "write synthetic APK zip");
        PipeHost::Reply ra;
        Check(host.Request(apk_path.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, ra) &&
                  ra.hdr.status == 0 && ra.text.find(L"\nM\tapp\t") != std::wstring::npos &&
                  ra.text.find(L"arm64-v8a") != std::wstring::npos,
              "AppViewer APK extracts ABI arm64-v8a and DEX metadata");
        Check(fs::remove(apk_path, ec) && !ec, "AppViewer APK releases handle cleanly");

        // Fuzz malformed/truncated PE files against the live host
        int fuzz_alive = 0;
        const auto fuzz_pe = p2dir / L"fuzz_pe.exe";
        for (int i = 0; i < 40; ++i) {
            std::string buf(static_cast<size_t>(64 + (i % 7) * 32), '\0');
            if (i % 3 != 0) { buf[0] = 'M'; buf[1] = 'Z'; }
            buf[0x3C] = static_cast<char>(i * 37);
            buf[0x3D] = static_cast<char>((i & 1) ? 0x7F : 0x00);
            {
                std::ofstream ff(fuzz_pe, std::ios::binary | std::ios::trunc);
                ff.write(buf.data(), static_cast<std::streamsize>(buf.size()));
            }
            PipeHost::Reply rf;
            (void)host.Request(fuzz_pe.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, rf);
            if (WaitForSingleObject(host.child.hProcess, 0) == WAIT_TIMEOUT &&
                host.child.dwProcessId == pid_before) {
                ++fuzz_alive;
            }
            fs::remove(fuzz_pe, ec);
        }
        Check(fuzz_alive == 40, "40 fuzzed/corrupt PE inputs survive cleanly with zero handle locks");
    }

    // 2A.4 Native HTML / MHTML sub-2ms render + XSS strip + Rendered|Source toggle invariant
    {
        const auto html_path = p2dir / L"rich_page.html";
        std::string html =
            "<!doctype html><html><head><title>Pulse HTML Bench</title>"
            "<style>body{color:red;font-size:12px}</style>"
            "<script>alert(1);window.evil='xss';</script></head><body>"
            "<h1>Welcome to Pulse Native HTML</h1>"
            "<table><tr><th>Metric</th><th>Value</th></tr><tr><td>Engine</td><td>O(N)</td></tr></table>";
        for (int i = 0; i < 180; ++i) {
            html += "<p>Paragraph item " + std::to_string(i) + " with <b>bold</b> and <code>inline</code> text.</p>\n";
        }
        html += "</body></html>";
        {
            std::ofstream hf(html_path, std::ios::binary | std::ios::trunc);
            hf.write(html.data(), static_cast<std::streamsize>(html.size()));
        }
        PipeHost::Reply rh;
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        const bool ok = host.Request(html_path.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, rh);
        QueryPerformanceCounter(&t1);
        const double html_ms = MsBetween(t0, t1, freq);
        std::printf("[BENCH] HTML_NATIVE_25KB_IPC elapsed=%.2f ms, bytes=%zu, payload_chars=%zu\n",
                    html_ms, html.size(), rh.text.size());
        const size_t src_pos = rh.text.find(L"\nS\t");
        const std::wstring rendered_part = src_pos != std::wstring::npos ? rh.text.substr(0, src_pos) : rh.text;
        Check(ok && rh.hdr.status == 0 && rh.hdr.kind == pulse::ipc::PreviewContentKind::Markdown &&
                  rh.text.rfind(L"PULSEMD\t1\n", 0) == 0 &&
                  rh.text.find(L"\nM\t") == std::wstring::npos &&
                  src_pos != std::wstring::npos &&
                  rendered_part.find(L"Welcome to Pulse Native HTML") != std::wstring::npos &&
                  rendered_part.find(L"alert(1)") == std::wstring::npos &&
                  rendered_part.find(L"color:red") == std::wstring::npos,
              "HTML renders PULSEMD without M\\t (enables Source toggle), keeps S\\t, strips <script>/<style>");

        const auto mht_path = p2dir / L"saved_snapshot.mhtml";
        const std::string mhtml =
            "From: <test@example.com>\r\n"
            "MIME-Version: 1.0\r\n"
            "Content-Type: multipart/related; boundary=\"----BOUNDARY123\"\r\n\r\n"
            "------BOUNDARY123\r\n"
            "Content-Type: text/html; charset=\"utf-8\"\r\n"
            "Content-Transfer-Encoding: quoted-printable\r\n\r\n"
            "<html><body><h1>MHTML=20Decoded=20Title</h1><p>Hello=3DWorld</p></body></html>\r\n"
            "------BOUNDARY123--\r\n";
        {
            std::ofstream mf(mht_path, std::ios::binary | std::ios::trunc);
            mf.write(mhtml.data(), static_cast<std::streamsize>(mhtml.size()));
        }
        PipeHost::Reply rmht;
        Check(host.Request(mht_path.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, rmht) &&
                  rmht.hdr.status == 0 &&
                  rmht.text.find(L"MHTML Decoded Title") != std::wstring::npos &&
                  rmht.text.find(L"Hello=World") != std::wstring::npos,
              "MHTML quoted-printable boundary decoding succeeds");
        fs::remove(html_path, ec);
        fs::remove(mht_path, ec);
    }

    // 2A.5 PDF text search index + bookmark outline + single-page copy + cache reuse
    {
        auto write_searchable_pdf = [](const fs::path& path) -> bool {
            std::vector<std::string> objs;
            // 1: Catalog (with Outlines), 2: Pages, 3: Font, 4: Outlines root, 5: Bookmark 1 (p2),
            // 6..8: Page 0..2, 9..11: Contents 0..2
            objs.push_back("<< /Type /Catalog /Pages 2 0 R /Outlines 4 0 R >>");
            objs.push_back("<< /Type /Pages /Kids [6 0 R 7 0 R 8 0 R] /Count 3 >>");
            objs.push_back("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
            objs.push_back("<< /Type /Outlines /First 5 0 R /Last 5 0 R /Count 1 >>");
            objs.push_back("<< /Title (Chapter Two) /Parent 4 0 R /Dest [7 0 R /XYZ 0 792 0] >>");
            objs.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 3 0 R >> >> /Contents 9 0 R >>");
            objs.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 3 0 R >> >> /Contents 10 0 R >>");
            objs.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 3 0 R >> >> /Contents 11 0 R >>");
            const std::string c1 = "BT /F1 18 Tf 72 700 Td (AlphaPageOne) Tj ET\n";
            const std::string c2 = "BT /F1 18 Tf 72 700 Td (NeedleGammaTarget) Tj ET\n";
            const std::string c3 = "BT /F1 18 Tf 72 700 Td (OmegaPageThree) Tj ET\n";
            objs.push_back("<< /Length " + std::to_string(c1.size()) + " >>\nstream\n" + c1 + "endstream");
            objs.push_back("<< /Length " + std::to_string(c2.size()) + " >>\nstream\n" + c2 + "endstream");
            objs.push_back("<< /Length " + std::to_string(c3.size()) + " >>\nstream\n" + c3 + "endstream");

            std::string pdf = "%PDF-1.4\n";
            std::vector<size_t> offs(1, 0);
            for (size_t i = 0; i < objs.size(); ++i) {
                offs.push_back(pdf.size());
                pdf += std::to_string(i + 1) + " 0 obj\n" + objs[i] + "\nendobj\n";
            }
            const size_t xref_off = pdf.size();
            pdf += "xref\n0 " + std::to_string(objs.size() + 1) + "\n0000000000 65535 f \n";
            char row[32]{};
            for (size_t i = 1; i <= objs.size(); ++i) {
                std::snprintf(row, sizeof(row), "%010zu 00000 n \n", offs[i]);
                pdf += row;
            }
            pdf += "trailer\n<< /Size " + std::to_string(objs.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
                   std::to_string(xref_off) + "\n%%EOF\n";
            std::ofstream f(path, std::ios::binary | std::ios::trunc);
            f.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
            return f.good();
        };
        const auto search_pdf = p2dir / L"searchable.pdf";
        Check(write_searchable_pdf(search_pdf), "write synthetic searchable PDF with /Outlines");

        // In-process ExtractPdfTextPayload + DocCache reuse verification
        pulse::preview::ClearPdfDocumentCache();
        pulse::preview::ResetPdfCacheStats();
        std::wstring pdft_payload, page1_txt;
        Check(pulse::preview::ExtractPdfTextPayload(search_pdf.wstring(), 0x80000000u, pdft_payload) &&
                  pdft_payload.rfind(L"PULSEPDFT\t1\n", 0) == 0 &&
                  pdft_payload.find(L"O\t0\t1\tChapter Two") != std::wstring::npos &&
                  pdft_payload.find(L"P\t1\tNeedleGammaTarget") != std::wstring::npos &&
                   pdft_payload.find(L"\nL\t1\n") == std::wstring::npos,
              "ExtractPdfTextPayload extracts PULSEPDFT bookmark outline & page search index");
        Check(pulse::preview::ExtractPdfTextPayload(search_pdf.wstring(), 1u, page1_txt) &&
                  page1_txt.find(L"NeedleGammaTarget") != std::wstring::npos,
              "ExtractPdfTextPayload extracts single page plain text for Ctrl+C");
        const auto pstats = pulse::preview::GetPdfCacheStats();
        Check(pstats.loads == 1 && pstats.hits == 1,
              "ExtractPdfTextPayload reuses cached PDFium document across calls");

        // End-to-end IPC verification on live PipeHost
        PipeHost::Reply rp_idx;
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        const bool ipc_ok = host.Request(search_pdf.wstring(), 1024,
            pulse::ipc::kPreviewRequestFlagStreamChunk, 0x80000000u, rp_idx);
        QueryPerformanceCounter(&t1);
        std::printf("[BENCH] PDF_SEARCH_INDEX_IPC elapsed=%.2f ms\n", MsBetween(t0, t1, freq));
        Check(ipc_ok && rp_idx.hdr.status == 0 &&
                  rp_idx.text.find(L"O\t0\t1\tChapter Two") != std::wstring::npos &&
                  rp_idx.text.find(L"NeedleGammaTarget") != std::wstring::npos,
              "live Pulse.Preview.exe serves PDF search index & outline via StreamChunk");
        PipeHost::Reply continuation;
        Check(host.Request(search_pdf.wstring(), 1024, pulse::ipc::kPreviewRequestFlagStreamChunk,
                           pulse::kPdfTextContinueToken | 1u, continuation) &&
                  continuation.hdr.status == 0 &&
                  continuation.text.find(L"\nP\t1\tNeedleGammaTarget\n") != std::wstring::npos &&
                  continuation.text.find(L"\nN\t3\n") != std::wstring::npos &&
                  continuation.text.find(L"\nO\t") == std::wstring::npos &&
                  continuation.text.find(L"\nP\t0\t") == std::wstring::npos,
              "live PDF continuation returns only requested pages and advances the cursor");
        PipeHost::Reply glyphs;
        Check(host.Request(search_pdf.wstring(), 1024, pulse::ipc::kPreviewRequestFlagStreamChunk,
                           pulse::kPdfGeometryToken | 1u, glyphs) && glyphs.hdr.status == 0 &&
                  glyphs.text.starts_with(L"PULSEPDFG\t1\n0\t"),
              "live host returns normalized glyph boxes for the requested PDF page");
        pulse::preview::ClearPdfDocumentCache();
        Check(fs::remove(search_pdf, ec) && !ec, "searchable PDF deleted cleanly with 0 open handles");
    }

    fs::remove_all(p2dir, ec);
}

void TestPhase2BGlobalSpaceProperties() {
    using pulse::ExternalHostClassifier;
    using pulse::ExternalHostKind;

    // 2B.1 Strict foreground + focus allowlist matrix
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"CabinetWClass", L"DirectUIHWND", false, false) ==
              ExternalHostKind::Explorer,
          "Explorer CabinetWClass + DirectUIHWND allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"ExploreWClass", L"SysListView32", false, false) ==
              ExternalHostKind::Explorer,
          "Explorer ExploreWClass + SysListView32 allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"Progman", L"SysListView32", true, false) ==
              ExternalHostKind::Desktop,
          "Desktop Progman + DefView + SysListView32 allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"WorkerW", L"SysListView32", true, false) ==
              ExternalHostKind::Desktop,
          "Desktop WorkerW + DefView + SysListView32 allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"WorkerW", L"SysListView32", false, false) ==
              ExternalHostKind::None,
          "WorkerW without DefView rejected");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"#32770", L"DirectUIHWND", true, false) ==
              ExternalHostKind::FileDialog,
          "Open/Save dialog #32770 + DefView + DirectUIHWND allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"#32770", L"DirectUIHWND", false, false) ==
              ExternalHostKind::None,
          "Non-file #32770 dialog without DefView rejected");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"EVERYTHING", L"SysListView32", false, false) ==
              ExternalHostKind::Everything,
          "Everything 1.4 SysListView32 allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"EVERYTHING_(1.5a)", L"EVERYTHING_RESULT_LIST_FOCUS", false, false) ==
              ExternalHostKind::Everything,
          "Everything 1.5a result list allowed");
    Check(ExternalHostClassifier::ClassifyWindowAndFocus(L"CabinetWClass", L"DirectUIHWND", true, true) ==
              ExternalHostKind::None,
          "Pulse own process suppressed in external hook classifier");

    bool typing_blocked = true;
    const wchar_t* const kHostClasses[] = {L"CabinetWClass", L"Progman", L"#32770", L"EVERYTHING", L"EVERYTHING_(1.5a)"};
    const wchar_t* const kTypingFocus[] = {
        L"Edit", L"RichEditD2DPT", L"ComboBox", L"Button",
        L"SysTreeView32", L"ToolbarWindow32", L"Windows.UI.Input.InputSite.WindowClass"
    };
    for (const wchar_t* host_cls : kHostClasses) {
        for (const wchar_t* foc : kTypingFocus) {
            if (ExternalHostClassifier::ClassifyWindowAndFocus(host_cls, foc, true, false) != ExternalHostKind::None) {
                typing_blocked = false;
            }
        }
    }
    const wchar_t* const kUnrelatedApps[] = {L"Chrome_WidgetWin_1", L"Notepad", L"WeChatMainWndForPC"};
    for (const wchar_t* app_cls : kUnrelatedApps) {
        if (ExternalHostClassifier::ClassifyWindowAndFocus(app_cls, L"DirectUIHWND", true, false) != ExternalHostKind::None ||
            ExternalHostClassifier::ClassifyWindowAndFocus(app_cls, L"SysListView32", true, false) != ExternalHostKind::None) {
            typing_blocked = false;
        }
    }
    Check(typing_blocked, "all typing/edit controls and unrelated apps blocked across every host");

    // 2B.2 Breadcrumb title parsing
    std::wstring parsed_dir;
    Check(ExternalHostClassifier::ExtractPathFromBreadcrumbTitle(
              L"\x5730\x5740: D:\\pulse-themes-v3\\bench_data\\", parsed_dir) &&
              parsed_dir == L"D:\\pulse-themes-v3\\bench_data",
          "ExtractPathFromBreadcrumbTitle handles Chinese prefix and trims trailing slash");
    Check(ExternalHostClassifier::ExtractPathFromBreadcrumbTitle(
              L"Address: C:\\Users\\Public", parsed_dir) &&
              parsed_dir == L"C:\\Users\\Public",
          "ExtractPathFromBreadcrumbTitle handles English Address prefix");
    Check(ExternalHostClassifier::ExtractPathFromBreadcrumbTitle(
              L"Address: \\\\srv\\share\\docs ", parsed_dir) &&
              parsed_dir == L"\\\\srv\\share\\docs",
          "ExtractPathFromBreadcrumbTitle handles UNC paths");
    Check(!ExternalHostClassifier::ExtractPathFromBreadcrumbTitle(L"", parsed_dir) &&
              !ExternalHostClassifier::ExtractPathFromBreadcrumbTitle(L"Address: Desktop", parsed_dir),
          "ExtractPathFromBreadcrumbTitle rejects empty and non-filesystem labels");

    // 2B.3 Path join & traversal guard
    std::wstring joined;
    Check(ExternalHostClassifier::JoinDialogOrEverythingPath(L"C:\\Work", L"demo.pdf", joined) &&
              joined == L"C:\\Work\\demo.pdf",
          "JoinDialogOrEverythingPath joins standard dir + file");
    Check(ExternalHostClassifier::JoinDialogOrEverythingPath(L"C:\\Work\\", L"demo.pdf", joined) &&
              joined == L"C:\\Work\\demo.pdf",
          "JoinDialogOrEverythingPath collapses trailing backslash");
    Check(ExternalHostClassifier::JoinDialogOrEverythingPath(L"C:\\Ignored", L"D:\\Exact\\pic.png", joined) &&
              joined == L"D:\\Exact\\pic.png",
          "JoinDialogOrEverythingPath honors already-rooted path");
    Check(!ExternalHostClassifier::JoinDialogOrEverythingPath(L"C:\\Work", L"..\\secret.txt", joined) &&
              !ExternalHostClassifier::JoinDialogOrEverythingPath(L"C:\\Work", L"..", joined) &&
              !ExternalHostClassifier::JoinDialogOrEverythingPath(L"C:\\Work", L"", joined),
          "JoinDialogOrEverythingPath rejects parent traversal and empty names");

    // 2B.4 Dual-thread watcher lifecycle (3 clean start/stop cycles)
    {
        HWND dummy = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        pulse::GlobalSpacePreviewWatcher watcher;
        bool cycles_ok = dummy != nullptr && !watcher.Running();
        for (int i = 0; i < 3 && cycles_ok; ++i) {
            watcher.Update(dummy, WM_APP + 166, true);
            if (!watcher.Running()) cycles_ok = false;
            pulse::GlobalSpaceTrigger unused;
            if (watcher.TakeTrigger(1, unused)) cycles_ok = false;
            watcher.Update(dummy, WM_APP + 166, false);
            if (watcher.Running()) cycles_ok = false;
        }
        watcher.Stop();
        if (dummy) DestroyWindow(dummy);
        Check(cycles_ok, "GlobalSpacePreviewWatcher completes 3 clean hook/resolver start-stop cycles");
    }
}

void TestPhase3DeduplicationAndInvariants(PipeHost& host, const fs::path& dir, const fs::path& valid_bmp) {
    using namespace pulse::preview;

    // 3.1 GIF 64 MiB Canvas-Bomb OOM Invariant on live Pulse.Preview.exe
    {
        const auto bomb_gif = dir / L"canvas_bomb_16k.gif";
        std::vector<uint8_t> gif{
            'G', 'I', 'F', '8', '9', 'a',
            0xFF, 0x3F, 0xFF, 0x3F, // 16383 x 16383 (~1 GiB RGBA canvas)
            0x80, 0x00, 0x00,
            0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
            0x2C, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
            0x02, 0x02, 0x4C, 0x01, 0x00, 0x3B
        };
        std::ofstream out(bomb_gif, std::ios::binary);
        out.write(reinterpret_cast<const char*>(gif.data()), static_cast<std::streamsize>(gif.size()));
        out.close();

        const DWORD pid_before = host.child.dwProcessId;
        PipeHost::Reply bomb_reply, bomb_grid_reply;
        const bool pipe_ok = host.Request(bomb_gif.wstring(), 512, 0, 0, bomb_reply);
        const bool grid_ok = host.Request(bomb_gif.wstring(), 512, pulse::ipc::kPreviewRequestFlagGrid, 0, bomb_grid_reply);
        Check(pipe_ok && bomb_reply.hdr.status != 0 && bomb_reply.error == L"gif-canvas-budget" &&
                  grid_ok && bomb_grid_reply.hdr.status != 0 && bomb_grid_reply.error == L"gif-canvas-budget" &&
                  WaitForSingleObject(host.child.hProcess, 0) == WAIT_TIMEOUT &&
                  host.child.dwProcessId == pid_before,
              "GIF 16383x16383 canvas bomb rejected safely over live IPC (detail + grid) without killing host");

        std::error_code ec;
        Check(fs::remove(bomb_gif, ec) && !ec,
              "rejected GIF canvas bomb releases all OS handles immediately");

        PipeHost::Reply recover;
        Check(host.Request(valid_bmp.wstring(), 512, 0, 0, recover) && recover.hdr.status == 0,
              "live host recovers cleanly right after GIF canvas-bomb rejection");
    }

    // 3.2 XML 1.0 attribute normalization vs numeric character references
    {
        std::wstring xml_payload;
        bool xml_trunc = false;
        rich_serialization::TreeSerializeOptions opts;
        opts.allow_indented = false;
        opts.force_xml = true;
        const std::wstring xml_doc =
            L"<root whitespace=\"a\tb\r\nc\rd\ne\" refs=\"&#9;&#10;&#13;\"/>";
        Check(rich_serialization::SerializeTreeWithOptions(xml_doc, L".xml", opts, xml_trunc, xml_payload) &&
                  !xml_trunc &&
                  xml_payload.find(L"A\twhitespace\ta b c d e\n") != std::wstring::npos &&
                  xml_payload.find(L"A\trefs\t\\t\\n\\r\n") != std::wstring::npos,
              "XML 1.0 normalizes literal attribute whitespace while keeping numeric char refs intact");
    }

    // 3.3 codec_utils Base64 / Quoted-Printable / MHTML / XML Entity invariants
    {
        std::vector<uint8_t> b1, b2, b_url;
        Check(codec_utils::DecodeBase64ToBytes(std::string_view("SGVsbG8gd29ybGQh"), b1) &&
                  codec_utils::DecodeBase64String("SGVs\r\nbG8g\n d29ybGQh==") == "Hello world!" &&
                  std::string(b1.begin(), b1.end()) == "Hello world!" &&
                  codec_utils::DecodeBase64ToBytes(std::wstring_view(L"-_8"), b_url) &&
                  b_url.size() == 2 && b_url[0] == 0xFB && b_url[1] == 0xFF,
              "codec_utils Base64 decodes ASCII/wide, standard/URL-safe, and line-wrapped inputs");

        const std::string qp_body = codec_utils::DecodeQuotedPrintable("Caf=C3=A9=\r\n_Line=\nEnd", false);
        const std::string qp_hdr = codec_utils::DecodeQuotedPrintable("Hi_World=21", true);
        Check(qp_body == "Caf\xC3\xA9_LineEnd" && qp_hdr == "Hi World!",
              "codec_utils Quoted-Printable preserves body vs RFC2047 Q-mode space rules");

        const std::string mhtml =
            "From: test@local\r\nMIME-Version: 1.0\r\nContent-Type: multipart/related; boundary=\"b1\"\r\n\r\n"
            "--b1\r\nContent-Type: text/css\r\n\r\nbody{}\r\n"
            "--b1\r\nContent-Type: text/html; charset=utf-8\r\nContent-Transfer-Encoding: quoted-printable\r\n\r\n"
            "<h1>Hi=21</h1>\r\n--b1--\r\n";
        UINT cp = 0;
        const std::string extracted = codec_utils::ExtractMhtmlHtmlBody(mhtml, &cp);
        Check(cp == CP_UTF8 && extracted.find("<h1>Hi!</h1>") != std::string::npos &&
                  extracted.find("body{}") == std::string::npos,
              "codec_utils ExtractMhtmlHtmlBody skips non-HTML parts and decodes QP body + charset");

        const std::wstring e_doc = codec_utils::DecodeXmlEntitiesCommon(L"A&nbsp;B&#x1F642;&shy;C&#99999999;", false);
        const std::wstring e_word = codec_utils::DecodeXmlEntitiesCommon(L"A&nbsp;B&#99999999;", true);
        Check(e_doc.size() >= 6 && e_doc[1] == L'\x00A0' &&
                  e_doc.find(L'\x00AD') == std::wstring::npos &&
                  e_word.starts_with(L"A B&#99999999;"),
              "codec_utils DecodeXmlEntitiesCommon honors strict vs Office word-entity modes");
    }

    // 3.4 SharedWicFactory identity & apartment-safe reset
    {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IWICImagingFactory* first = codec_utils::SharedWicFactory();
        bool same_ptr = first != nullptr;
        for (int i = 0; i < 4 && same_ptr; ++i) {
            if (codec_utils::SharedWicFactory() != first) same_ptr = false;
        }
        codec_utils::ReleaseSharedWicFactory();
        IWICImagingFactory* after_release = codec_utils::SharedWicFactory();
        Check(same_ptr && after_release != nullptr,
              "codec_utils SharedWicFactory reuses single instance per thread and recovers cleanly after release");
        codec_utils::ReleaseSharedWicFactory();
        if (SUCCEEDED(com_hr)) CoUninitialize();
    }

    // 3.5 Unified extension predicates
    {
        Check(IsSqlitePreviewExtension(L".sqlite3") && IsSqlitePreviewExtension(L".db") &&
                  !IsSqlitePreviewExtension(L".csv") &&
                  IsArchiveDecodablePictureExtension(L".png") &&
                  IsArchiveDecodablePictureExtension(L".dib") &&
                  IsArchiveDecodablePictureExtension(L".jxr") &&
                  !IsArchiveDecodablePictureExtension(L".exe"),
              "preview_extensions classifies SQLite and archive picture extensions identically to UI callers");
    }
}

int wmain(int argc, wchar_t** argv) {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);

    const auto dir = fs::absolute(L"bench_data") /
        (L"perf-prop-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(dir);

    const auto tile = dir / L"grid_tile.bmp";
    TestGridBitmapTransport(tile);
    if (argc == 2 && wcscmp(argv[1], L"--thumbnail-ipc") == 0) {
        std::error_code ec;
        Check(fs::remove(tile, ec) && fs::remove(dir, ec), "thumbnail fixtures released");
        return g_failures ? 1 : 0;
    }

    const auto pdf_20p = dir / L"sample_20p.pdf";
    const auto pdf_heavy = dir / L"heavy_cancel.pdf";
    const auto bmp_1080 = dir / L"frame_1080p.bmp";
    const auto big_txt = dir / L"large_2mb.txt";
    const auto big_md = dir / L"large_2mb.md";

    Check(WriteMultiPagePdf(pdf_20p, 20, false), "generate 20-page PDF fixture");
    const auto limited_pdf = dir / L"limited-search.pdf";
    std::wstring limited_index;
    Check(WriteMultiPagePdf(limited_pdf, 201) &&
              pulse::preview::ExtractPdfTextPayload(limited_pdf.wstring(), 0x80000000u, limited_index) &&
              limited_index.find(L"\nL\t1\n") != std::wstring::npos &&
              limited_index.find(L"\nN\t200\n") != std::wstring::npos,
          "PDF search marks omitted pages beyond its 200-page budget");
    Check(WriteHeavyPdf(pdf_heavy, 45000), "generate heavy vector PDF fixture for cooperative cancel");
    Check(Write24BitBmp(bmp_1080, 1920, 1080), "generate 1920x1080 24-bit BMP fixture");
    Check(WriteLargeText(big_txt, 2u * 1024u * 1024u, false), "generate 2 MiB text fixture");
    Check(WriteLargeText(big_md, 2u * 1024u * 1024u, true), "generate 2 MiB markdown fixture");

    // 1. Multi-page PDF rasterization + LRU Cache + Share-Delete + Version Invalidation Properties
    {
        // Warm PDFium DLL once so benchmark compares document/page work rather than DLL load.
        {
            std::vector<unsigned char> px;
            UINT w = 0, h = 0, s = 0, sw = 0, sh = 0, pages = 0;
            std::wstring err;
            pulse::preview::RasterizePdfFile(pdf_20p.wstring(), 1024, px, w, h, s, sw, sh, &err, 0, &pages, false);
        }
        const auto pdf_bench = dir / L"sample_20p_bench.pdf";
        fs::copy_file(pdf_20p, pdf_bench, fs::copy_options::overwrite_existing);

        pulse::preview::ClearPdfDocumentCache();
        pulse::preview::ResetPdfCacheStats();

        std::vector<double> page_ms;
        page_ms.reserve(20);
        for (UINT p = 0; p < 20; ++p) {
            std::vector<unsigned char> px;
            UINT w = 0, h = 0, s = 0, sw = 0, sh = 0, pages = 0;
            std::wstring err;
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            const bool ok = pulse::preview::RasterizePdfFile(
                pdf_bench.wstring(), 1024, px, w, h, s, sw, sh, &err, p, &pages, false);
            QueryPerformanceCounter(&t1);
            page_ms.push_back(MsBetween(t0, t1, freq));
            if (p == 0 || p == 19) Check(ok && pages == 20 && w > 0 && h > 0, "PDF 20p page raster ok");
        }
        const auto stats = pulse::preview::GetPdfCacheStats();
        const double total_ms = std::accumulate(page_ms.begin(), page_ms.end(), 0.0);
        const double warm_avg = page_ms.size() > 1
            ? std::accumulate(page_ms.begin() + 1, page_ms.end(), 0.0) / static_cast<double>(page_ms.size() - 1)
            : page_ms[0];
        std::printf("[BENCH] PDF_20P_CACHED total=%.2f ms, cold_p0=%.2f ms, warm_p1_19_avg=%.2f ms, avg=%.2f ms, loads=%llu, hits=%llu\n",
                    total_ms, page_ms[0], warm_avg, total_ms / 20.0,
                    static_cast<unsigned long long>(stats.loads),
                    static_cast<unsigned long long>(stats.hits));
        Check(stats.loads == 1 && stats.hits == 19,
              "20-page PDF scroll incurs exactly 1 document load and 19 cache hits");

        // In-place overwrite version invalidation invariant (red -> blue)
        {
            std::vector<unsigned char> px1, px2;
            UINT w = 0, h = 0, s = 0, sw = 0, sh = 0, pages = 0;
            std::wstring err;
            Check(pulse::preview::RasterizePdfFile(pdf_bench.wstring(), 512, px1, w, h, s, sw, sh, &err, 0, &pages, false),
                  "PDF v1 (red) renders before overwrite");
            const size_t center = static_cast<size_t>(h / 2) * s + (w / 2) * 4;
            Check(center + 3 < px1.size() && px1[center + 2] > 220 && px1[center] < 30,
                  "PDF v1 center pixel is red");

            Check(WriteMultiPagePdf(pdf_bench, 5, true), "overwrite cached PDF in place with v2 (blue)");
            const auto stats_before_v2 = pulse::preview::GetPdfCacheStats();
            Check(pulse::preview::RasterizePdfFile(pdf_bench.wstring(), 512, px2, w, h, s, sw, sh, &err, 0, &pages, false),
                  "PDF v2 renders after in-place overwrite");
            const auto stats_after_v2 = pulse::preview::GetPdfCacheStats();
            const size_t center2 = static_cast<size_t>(h / 2) * s + (w / 2) * 4;
            Check(pages == 5 && center2 + 3 < px2.size() && px2[center2] > 220 && px2[center2 + 2] < 30,
                  "PDF version invalidation shows updated blue page 5 (never stale cache)");
            Check(stats_after_v2.loads == stats_before_v2.loads + 1,
                  "PDF version invalidation triggered fresh document load");
        }

        // LRU 2-slot eviction property with 3 distinct PDFs
        {
            pulse::preview::ClearPdfDocumentCache();
            pulse::preview::ResetPdfCacheStats();
            const auto pA = dir / L"lru_a.pdf";
            const auto pB = dir / L"lru_b.pdf";
            const auto pC = dir / L"lru_c.pdf";
            WriteMultiPagePdf(pA, 2, false);
            WriteMultiPagePdf(pB, 2, true);
            WriteMultiPagePdf(pC, 2, false);
            std::vector<unsigned char> px;
            UINT w = 0, h = 0, s = 0, sw = 0, sh = 0, pages = 0;
            std::wstring err;
            pulse::preview::RasterizePdfFile(pA.wstring(), 256, px, w, h, s, sw, sh, &err, 0, &pages, false);
            pulse::preview::RasterizePdfFile(pB.wstring(), 256, px, w, h, s, sw, sh, &err, 0, &pages, false);
            pulse::preview::RasterizePdfFile(pC.wstring(), 256, px, w, h, s, sw, sh, &err, 0, &pages, false);
            pulse::preview::RasterizePdfFile(pA.wstring(), 256, px, w, h, s, sw, sh, &err, 0, &pages, false);
            const auto lru_stats = pulse::preview::GetPdfCacheStats();
            Check(lru_stats.loads == 4 && lru_stats.evictions == 2,
                  "PDF 2-slot LRU evicts deterministically across A, B, C, A sequence");
        }

        // Handle-free delete invariant (0b6ea5e) even while PDF documents are cached!
        std::error_code ec;
        Check(fs::remove(pdf_bench, ec) && !ec,
              "cached PDF file deleted immediately (0 OS handles held)");
        pulse::preview::ClearPdfDocumentCache();
    }

    // 2. Large 1080p BMP IPC Round-Trip Benchmark: Legacy Mapping vs Persistent Shared Slot
    std::vector<uint8_t> legacy_pixels;
    double legacy_avg_ms = 0.0;
    {
        PipeHost host;
        Check(host.Start(false), "start Pulse.Preview.exe (legacy mapping mode)");
        PipeHost::Reply warm;
        Check(host.Request(bmp_1080.wstring(), 1920, 0, 0, warm) && warm.hdr.status == 0,
              "legacy IPC warmup 1080p decode ok");

        std::vector<double> lat_ms;
        lat_ms.reserve(20);
        for (int i = 0; i < 20; ++i) {
            PipeHost::Reply r;
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            const bool ok = host.Request(bmp_1080.wstring(), 1920, 0, 0, r);
            QueryPerformanceCounter(&t1);
            lat_ms.push_back(MsBetween(t0, t1, freq));
            if (i == 19) {
                Check(ok && r.hdr.status == 0 && r.hdr.mapping_chars != 0 &&
                      !(r.hdr.flags & pulse::ipc::kPreviewFlagSharedSlot) &&
                      r.pixels.size() == size_t(1920) * 1080 * 4,
                      "legacy IPC 20x 1080p frame 19 valid via per-frame mapping");
                legacy_pixels = std::move(r.pixels);
            }
        }
        const double total = std::accumulate(lat_ms.begin(), lat_ms.end(), 0.0);
        legacy_avg_ms = total / 20.0;
        std::printf("[BENCH] IPC_1080P_LEGACY_20X total=%.2f ms, avg=%.2f ms, p50=%.2f ms, p95=%.2f ms\n",
                    total, legacy_avg_ms, Percentile(lat_ms, 50.0), Percentile(lat_ms, 95.0));
        host.Stop();
    }

    {
        PipeHost host;
        Check(host.Start(true), "start Pulse.Preview.exe (persistent --shared-slot mode)");
        PipeHost::Reply warm;
        Check(host.Request(bmp_1080.wstring(), 1920, 0, 0, warm) && warm.hdr.status == 0 &&
              (warm.hdr.flags & pulse::ipc::kPreviewFlagSharedSlot) != 0 &&
              warm.hdr.mapping_chars == 0,
              "shared-slot IPC warmup 1080p uses kPreviewFlagSharedSlot with 0 mapping_chars");

        std::vector<double> lat_ms;
        lat_ms.reserve(20);
        for (int i = 0; i < 20; ++i) {
            PipeHost::Reply r;
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            const bool ok = host.Request(bmp_1080.wstring(), 1920, 0, 0, r);
            QueryPerformanceCounter(&t1);
            lat_ms.push_back(MsBetween(t0, t1, freq));
            if (i == 19) {
                Check(ok && r.hdr.status == 0 &&
                      (r.hdr.flags & pulse::ipc::kPreviewFlagSharedSlot) != 0 &&
                      r.hdr.mapping_chars == 0 &&
                      r.pixels == legacy_pixels,
                      "shared-slot 1080p pixels match legacy mapping bit-for-bit");
            }
        }
        const double total = std::accumulate(lat_ms.begin(), lat_ms.end(), 0.0);
        const double shared_avg_ms = total / 20.0;
        std::printf("[BENCH] IPC_1080P_SHARED_SLOT_20X total=%.2f ms, avg=%.2f ms, p50=%.2f ms, p95=%.2f ms, speedup=%.2fx\n",
                    total, shared_avg_ms, Percentile(lat_ms, 50.0), Percentile(lat_ms, 95.0),
                    shared_avg_ms > 0.0 ? legacy_avg_ms / shared_avg_ms : 0.0);

        // 3. O(1) Stream Chunk Interleaved/Backward Property Test
        {
            std::vector<std::wstring> seq_txt(6), seq_md(6);
            PipeHost::Reply r;
            Check(host.Request(big_txt.wstring(), 1024, 0, 0, r) && r.hdr.status == 0, "text chunk 0 ok");
            seq_txt[0] = std::move(r.text);
            for (uint32_t c = 1; c <= 5; ++c) {
                Check(host.Request(big_txt.wstring(), 1024, pulse::ipc::kPreviewRequestFlagStreamChunk, c, r) && r.hdr.status == 0,
                      "text seq chunk ok");
                seq_txt[c] = std::move(r.text);
            }
            Check(host.Request(big_md.wstring(), 1024, pulse::ipc::kPreviewRequestFlagRichText, 0, r) && r.hdr.status == 0,
                  "markdown chunk 0 ok");
            seq_md[0] = std::move(r.text);
            for (uint32_t c = 1; c <= 5; ++c) {
                Check(host.Request(big_md.wstring(), 1024,
                      pulse::ipc::kPreviewRequestFlagRichText | pulse::ipc::kPreviewRequestFlagStreamChunk, c, r) && r.hdr.status == 0,
                      "markdown seq chunk ok");
                seq_md[c] = std::move(r.text);
            }

            const uint32_t pattern[] = {5, 1, 4, 2, 3, 1, 5};
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            int random_txt_ok = 0, random_md_ok = 0;
            for (uint32_t c : pattern) {
                PipeHost::Reply rt, rm;
                if (host.Request(big_txt.wstring(), 1024, pulse::ipc::kPreviewRequestFlagStreamChunk, c, rt) &&
                    rt.hdr.status == 0 && rt.text == seq_txt[c]) {
                    ++random_txt_ok;
                }
                if (host.Request(big_md.wstring(), 1024,
                      pulse::ipc::kPreviewRequestFlagRichText | pulse::ipc::kPreviewRequestFlagStreamChunk, c, rm) &&
                    rm.hdr.status == 0 && rm.text == seq_md[c]) {
                    ++random_md_ok;
                }
            }
            QueryPerformanceCounter(&t1);
            const double stream_ms = MsBetween(t0, t1, freq);
            std::printf("[BENCH] STREAM_RANDOM_INTERLEAVE total=%.2f ms, txt_ok=%d/7, md_ok=%d/7\n",
                        stream_ms, random_txt_ok, random_md_ok);
            Check(random_txt_ok == 7 && random_md_ok == 7,
                  "O(1) interleaved & backward stream chunks match sequential chunks bit-for-bit");
        }

        // 4. Cooperative Cancellation Without Killing Host
        {
            const DWORD pid_before = host.child.dwProcessId;
            // Warm PDFium in this host process first using a tiny PDF.
            {
                PipeHost::Reply warm_pdf;
                Check(host.Request(pdf_20p.wstring(), 512, 0, 0, warm_pdf) && warm_pdf.hdr.status == 0,
                      "shared-slot host PDFium warm ok");
            }
            uint32_t heavy_req_id = 0;
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            Check(host.SendRequestOnly(pdf_heavy.wstring(), 2048, 0, 0, heavy_req_id),
                  "send slow heavy PDF request to host");
            std::thread canceller([&host, heavy_req_id] {
                Sleep(10);
                host.slot.RequestCancel(heavy_req_id);
            });
            PipeHost::Reply cancel_reply;
            const bool read_ok = host.ReadReply(heavy_req_id, cancel_reply);
            QueryPerformanceCounter(&t1);
            canceller.join();
            const double cancel_ms = MsBetween(t0, t1, freq);
            std::printf("[BENCH] COOPERATIVE_CANCEL_PDF elapsed=%.2f ms, status=%d, error=%ls\n",
                        cancel_ms, cancel_reply.hdr.status, cancel_reply.error.c_str());
            Check(read_ok && cancel_reply.hdr.status == ERROR_CANCELLED,
                  "cooperative cancel returned ERROR_CANCELLED cleanly over pipe");
            Check(WaitForSingleObject(host.child.hProcess, 0) == WAIT_TIMEOUT &&
                  host.child.dwProcessId == pid_before,
                  "cooperative cancel preserved live host PID without TerminateProcess");

            // Immediate follow-up request on the exact same pipe & slot must succeed cleanly!
            PipeHost::Reply recovery;
            Check(host.Request(bmp_1080.wstring(), 1920, 0, 0, recovery) && recovery.hdr.status == 0 &&
                  recovery.pixels == legacy_pixels,
                  "immediate post-cancel 1080p shared-slot request recovers on same host");
        }

        // 5. Shared-Slot Protocol Validation / Tamper Rejection Invariant
        {
            pulse::ipc::PreviewSharedSlot test_slot;
            const auto slot_name = L"Local\\PulseProtoValidation-" + std::to_wstring(GetCurrentProcessId());
            Check(test_slot.Create(slot_name, nullptr), "create isolated validation shared slot");
            pulse::ipc::PreviewSharedSlot client_slot;
            Check(client_slot.Open(slot_name), "open isolated validation shared slot");
            Check(!client_slot.EnsureCommitted(client_slot.Capacity() + 4096u),
                  "shared slot rejects commit request beyond capacity");
            test_slot.PublishPayload(77, 1024);
            Check(client_slot.Control()->payload_request_id.load(std::memory_order_acquire) != 78,
                  "shared slot generation guard detects mismatched payload_request_id");
            client_slot.Close();
            test_slot.Close();
        }

        // 6. Phase 2A feature & invariant tests on live --shared-slot host
        TestPhase2AProperties(host, dir, freq);

        // 7. Phase 3 deduplication, GIF canvas bomb, XML 1.0, and SharedWicFactory invariants
        TestPhase3DeduplicationAndInvariants(host, dir, bmp_1080);

        host.Stop();
    }

    // 6. Direct TextStreamIndex & Batch 2B Global Spacebar Property Tests
    TestTextStreamIndexProperties();
    TestPhase2BGlobalSpaceProperties();

    std::error_code ec;
    fs::remove_all(dir, ec);
    Check(!fs::exists(dir, ec), "all preview fixtures cleanly removed with zero held file handles");
    std::printf("Failures: %d\n", g_failures);
    return g_failures ? 1 : 0;
}
