// Pulse.Preview.exe: serves preview requests from Pulse over a named pipe.
// Decoding lives in preview_decoders.cpp, details-pane properties in
// preview_properties.cpp; this file only runs the request loop.

#include "../ipc/preview_protocol.h"
#include "../ipc/preview_shared_channel.h"
#include "../common/current_user_security.h"
#include "../common/crash_reporter.h"
#include "preview_decoders.h"
#include "request_cancel.h"
#include "gif_decoder.h"
#include "decode_budget.h"
#include "folder_thumbnail.h"
#include "archive_member.h"
#include "preview_integrity.h"
#include "../common/runtime_log.h"
#include "../common/preview_diagnostics.h"
#include "preview_file_utils.h"
#include "preview_properties.h"
#include <windows.h>
#include <objbase.h>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <string>
#include <vector>
#include <algorithm>

using namespace pulse;
using preview::ExtensionOf;
using preview::IsOfflinePlaceholder;
using preview::PreviewPropertyValue;
using preview::ReadProperties;
using preview::ReadMediaDurationMs;

namespace {

constexpr DWORD kPipeBufferBytes = 128u * 1024u;

bool WriteString(HANDLE pipe, const std::wstring& value) {
    const uint32_t chars = static_cast<uint32_t>(value.size());
    return ipc::WriteAll(pipe, &chars, sizeof(chars)) &&
        (chars == 0 || ipc::WriteAll(pipe, value.data(), chars * sizeof(wchar_t)));
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    // No system error boxes from this background process or the decoders it
    // starts (they inherit the mode): failures are reported in the preview.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (__argc < 2) return 2;
    const DWORD owner = wcstoul(__wargv[1], nullptr, 10);
    bool process_pipe = false;
    bool use_shared_slot = false;
    for (int i = 2; i < __argc; ++i) {
        if (wcscmp(__wargv[i], L"--process-pipe") == 0) process_pipe = true;
        else if (wcscmp(__wargv[i], L"--shared-slot") == 0) use_shared_slot = true;
    }
    const std::wstring pipeName = ipc::PreviewPipeName(owner, process_pipe ? GetCurrentProcessId() : 0);
    CurrentUserSecurityAttributes pipeSecurity;
    if (!pipeSecurity) return 3;
    ipc::PreviewSharedSlot shared_slot;
    if (use_shared_slot) {
        shared_slot.Create(ipc::PreviewSharedSlotName(owner, GetCurrentProcessId()), pipeSecurity.get());
    }
    HANDLE pipe = CreateNamedPipeW(pipeName.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, kPipeBufferBytes, kPipeBufferBytes, 0, pipeSecurity.get());
    // Overlap client connection with diagnostic setup, before reading any requests.
#ifdef PULSE_PREVIEW_MAPPING_TEST
    const std::wstring test_log_root = __argc > 3 ? __wargv[3] : L"";
    crash::Initialize({crash::ProcessRole::Preview, false, test_log_root});
#else
    crash::Initialize({crash::ProcessRole::Preview, false, {}});
#endif
    struct DiagnosticsShutdown { ~DiagnosticsShutdown() { crash::Shutdown(); } } diagnostics_shutdown;
    if (pipe == INVALID_HANDLE_VALUE) return 3;
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError()!=ERROR_PIPE_CONNECTED) { CloseHandle(pipe); return 4; }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    uint64_t request_count = 0;
    size_t peak_pixels = 0;
    std::vector<uint8_t> send_buffer;
    std::vector<uint8_t> pixels;
    for (;;) {
        ipc::PreviewRequest req;
        if (!ipc::ReadAll(pipe, &req, sizeof(req)) || (req.magic!=ipc::kPreviewMagic && req.magic!=ipc::kPreviewBudgetRequestMagic) ||
            req.path_chars==0 || req.path_chars>32768) break;
        std::wstring path(req.path_chars, L'\0');
        if (!ipc::ReadAll(pipe, path.data(), req.path_chars*sizeof(wchar_t))) break;
        const uint64_t pregranted = (req.flags & ipc::kPreviewRequestFlagPreGranted64M)
            ? ipc::kPreviewPreGrantedBudgetBytes : 0;
        preview::DecodeBudgetSession budget_session{pipe, req.request_id, req.generation, pregranted};
        preview::DecodeBudgetScope budget_scope(req.magic == ipc::kPreviewBudgetRequestMagic &&
            req.kind == ipc::PreviewRequestKind::Content ? &budget_session : nullptr);
        preview::RequestCancelScope cancel_scope(
            shared_slot.IsOpen() ? &shared_slot.Control()->cancel_request_id : nullptr, req.request_id);
        const auto request_started = GetTickCount64();
        const auto path_id = preview::DiagnosticPathId(path);
        if (!(req.flags & ipc::kPreviewRequestFlagGrid)) diagnostics::runtime::TextEvent("preview_host_request",
            {{"extension", preview::DiagnosticExtension(path)}}, {{"request", req.request_id},
            {"generation", req.generation}, {"path_id", path_id}, {"pixels", req.pixel_size},
            {"kind", static_cast<uint32_t>(req.kind)}, {"flags", req.flags}});
        const auto terminal = [&](const char* event, uint32_t stage, DWORD error,
                                  diagnostics::runtime::Level level) {
            diagnostics::runtime::TextEvent(event, {{"extension", preview::DiagnosticExtension(path)}}, {{"request", req.request_id},
                {"generation", req.generation}, {"elapsed_ms", GetTickCount64() - request_started},
                {"stage", stage}, {"error", error}, {"flags", req.flags},
                {"path_id", path_id}, {"pixels", req.pixel_size},
                {"kind", static_cast<uint32_t>(req.kind)}}, level);
        };
        pixels.clear();
        std::wstring previewText;
        std::wstring errorText;
        std::vector<PreviewPropertyValue> properties;
        UINT w=0,h=0,stride=0;
        UINT source_w=0, source_h=0;
        ipc::PreviewResponse response{};
        response.request_id=req.request_id;
        response.generation=req.generation;

        bool made = false;
        bool document_image_ready = true;
        if (req.flags & ipc::kPreviewRequestFlagDocumentImage) {
            WIN32_FILE_ATTRIBUTE_DATA metadata{};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &metadata)) {
                document_image_ready = false;
                errorText = L"path-unavailable";
            } else {
                req.attrs = metadata.dwFileAttributes;
                document_image_ready = !(req.attrs & FILE_ATTRIBUTE_DIRECTORY) && !IsOfflinePlaceholder(req.attrs);
                if (!document_image_ready) errorText = IsOfflinePlaceholder(req.attrs) ?
                    L"offline-placeholder" : L"document-image-directory";
            }
        }
        if (!document_image_ready) {
            response.kind = ipc::PreviewContentKind::Unsupported;
            response.status = 1;
            response.error_chars = static_cast<uint32_t>(errorText.size());
            response.integrity.state = preview::IntegrityState::Failed;
            response.integrity.reason = preview::IntegrityReason::Unavailable;
        } else if (req.kind == ipc::PreviewRequestKind::Properties) {
            if (!IsOfflinePlaceholder(req.attrs))
                properties = ReadProperties(path, (req.flags & ipc::kPreviewRequestFlagRichText) != 0);
            response.property_count = static_cast<uint32_t>(properties.size());
            response.status = 0;
            made = true;
        } else if ((req.flags & ipc::kPreviewRequestFlagFolderThumbnail) != 0) {
            SetLastError(ERROR_SUCCESS);
            // A card with a chosen cover comes as "<folder>|<picture>" ('|' never occurs in a path).
            const bool card = (req.flags & ipc::kPreviewRequestFlagFolderCard) != 0;
            const size_t bar = card ? path.find(ipc::kPreviewArchiveMemberSeparator) : std::wstring::npos;
            const std::wstring folder = bar == std::wstring::npos ? path : path.substr(0, bar);
            const std::wstring cover = bar == std::wstring::npos ? std::wstring{} : path.substr(bar + 1);
            if ((req.attrs & FILE_ATTRIBUTE_DIRECTORY) && !IsOfflinePlaceholder(req.attrs))
                made = preview::DecodeFolderThumbnail(folder, std::clamp(req.pixel_size, 32u, 512u),
                    pixels, w, h, stride,
                    (req.flags & ipc::kPreviewRequestFlagFolderSingle) != 0,
                    (req.flags & ipc::kPreviewRequestFlagFolderRefresh) != 0, card, cover,
                    (req.flags & ipc::kPreviewRequestFlagFolderPortraitAtlas) != 0);
            response.kind = made ? ipc::PreviewContentKind::Bitmap : ipc::PreviewContentKind::Unsupported;
            response.status = made ? 0 : GetLastError() == ERROR_TIMEOUT ? ERROR_TIMEOUT : 1;
        } else if ((req.flags & ipc::kPreviewRequestFlagArchiveMember) != 0) {
            // A picture inside an archive (Quick Look's archive thumbnail view).
            made = preview::DecodeArchiveMemberThumbnail(path, ipc::ClampPreviewPixelSize(req.pixel_size, false),
                pixels, w, h, stride, source_w, source_h, &errorText);
            response.kind = made ? ipc::PreviewContentKind::Bitmap : ipc::PreviewContentKind::Unsupported;
            response.status = made ? 0 : 1;
            response.error_chars = static_cast<uint32_t>(errorText.size());
            response.integrity.state = made ? preview::IntegrityState::Complete : preview::IntegrityState::Failed;
            if (!made) response.integrity.reason = preview::IntegrityReason::Unavailable;
        } else {
            const std::wstring extension = ExtensionOf(path);
            const UINT cap = ipc::ClampPreviewPixelSize(req.pixel_size, false);
            const preview::DecodeRequest decode{req, path, extension,
                (req.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0, IsOfflinePlaceholder(req.attrs),
                cap, (req.flags & ipc::kPreviewRequestFlagGrid) != 0 ||
                     cap <= preview::kGridThumbnailEdge, pipe};
            preview::DecodeResult result;
            const ULONGLONG decode_started = GetTickCount64();
            try { made = preview::DecodeContent(decode, result); }
            catch (const preview::DecodeBudgetDenied&) {
                result = {}; result.error = L"decode-memory-budget"; made = false;
            }
            if (result.error == L"pdf-thumbnail-budget")
                diagnostics::runtime::Event("pdf_thumbnail_budget", {
                    {"elapsed_ms", GetTickCount64() - decode_started},
                    {"request", req.request_id}, {"generation", req.generation}, {"pixels", cap}},
                    diagnostics::runtime::Level::Warning);
            // Content evidence is independent of poster/codec availability and
            // travels even with a Hex/Unsupported result; leave user text alone.
            if (preview::ConfirmTransportStream(decode)) response.flags |= ipc::kPreviewFlagTransportStream;
            response.integrity = preview::DescribeIntegrity(result, made);
            if (!decode.grid) diagnostics::runtime::Event("preview_decode_integrity", {
                {"request", req.request_id}, {"generation", req.generation},
                {"state", static_cast<uint32_t>(response.integrity.state)},
                {"reason", static_cast<uint32_t>(response.integrity.reason)},
                {"unit", static_cast<uint32_t>(response.integrity.unit)},
                {"loaded", response.integrity.loaded}, {"total", response.integrity.total},
                {"kind", static_cast<uint32_t>(result.kind)}, {"index", req.frame_index}},
                made ? diagnostics::runtime::Level::Info : diagnostics::runtime::Level::Error);
            pixels = std::move(result.pixels);
            w = result.width; h = result.height; stride = result.stride;
            source_w = result.source_width; source_h = result.source_height;
            previewText = std::move(result.text);
            errorText = std::move(result.error);
            response.kind = result.kind;
            response.frame_count = result.frame_count;
            const uint32_t decoded_duration_ms = result.duration_ms;
            response.frame_delay_ms = result.frame_delay_ms;
            response.loop_count = result.loop_count;
            response.flags |= (static_cast<uint32_t>(result.text_encoding) <<
                               ipc::kPreviewFlagEncodingShift) & ipc::kPreviewFlagEncodingMask;
            const bool truncated = result.truncated;
            const uint32_t bytesRead = result.bytes_read;
            response.status = made ? 0 : 1;
            if (!made) {
                response.kind = ipc::PreviewContentKind::Unsupported;
                if (IsOfflinePlaceholder(req.attrs)) errorText = L"offline-placeholder";
                else if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
                    errorText = L"path-unavailable";
            }
            response.text_chars = static_cast<uint32_t>(previewText.size());
            response.error_chars = static_cast<uint32_t>(errorText.size());
            response.bytes_read = bytesRead;
            if (result.scalable_raster) response.flags |= ipc::kPreviewFlagScalableRaster;
            if (result.embedded_psd) response.flags |= ipc::kPreviewFlagEmbeddedPsd;
            if (truncated) response.flags |= ipc::kPreviewFlagTruncated;
            // Grid thumbnails mark videos with their playing time.
            if (made && response.kind == ipc::PreviewContentKind::Bitmap &&
                (req.flags & ipc::kPreviewRequestFlagGrid) != 0 && !IsOfflinePlaceholder(req.attrs))
                response.duration_ms = decoded_duration_ms ? decoded_duration_ms : ReadMediaDurationMs(path);
        }
        if (preview::IsCurrentRequestCancelled()) {
            made = false;
            pixels.clear();
            previewText.clear();
            errorText = L"cancelled";
            properties.clear();
            w = h = stride = source_w = source_h = 0;
            response.kind = ipc::PreviewContentKind::Unsupported;
            response.status = ERROR_CANCELLED;
            response.mapping_chars = 0;
            response.text_chars = 0;
            response.error_chars = static_cast<uint32_t>(errorText.size());
            response.property_count = 0;
            response.flags = 0;
            response.bytes_read = 0;
            response.integrity.state = preview::IntegrityState::Failed;
            response.integrity.reason = preview::IntegrityReason::Unavailable;
        }
        response.width=w; response.height=h; response.stride=stride;
        response.source_width = source_w;
        response.source_height = source_h;
        HANDLE mapping=nullptr; void* view=nullptr; std::wstring mappingName;
        size_t inline_bytes = 0;
        if (made && response.kind == ipc::PreviewContentKind::Bitmap) {
            peak_pixels = (std::max)(peak_pixels, pixels.size());
#ifdef PULSE_PREVIEW_MAPPING_TEST
            const bool fail_create = req.request_id == 1 && __argc > 2 && wcscmp(__wargv[2], L"--test-map-create-failure") == 0;
            const bool fail_view = req.request_id == 1 && __argc > 2 && wcscmp(__wargv[2], L"--test-map-view-failure") == 0;
#else
            constexpr bool fail_create = false, fail_view = false;
#endif
            const uint64_t expected_bytes = static_cast<uint64_t>(stride) * h;
            const bool size_valid = !pixels.empty() && expected_bytes == pixels.size() && expected_bytes <= 0xFFFFFFFFull;
            const bool can_send = response.status == 0 && !fail_create && !fail_view;
            const bool can_inline = can_send && (req.flags & ipc::kPreviewRequestFlagInlineBitmap) &&
                pixels.size() <= ipc::kPreviewMaxInlineBitmapBytes;
            // Avoid a second full copy and a blocked pipe write for large grid tiles.
            const bool prefer_slot = !can_inline || ((req.flags & ipc::kPreviewRequestFlagGrid) &&
                sizeof(response) + pixels.size() > kPipeBufferBytes);
            if (!size_valid) {
                response.status = 2;
                response.integrity.state = preview::IntegrityState::Failed;
                response.integrity.reason = preview::IntegrityReason::Unavailable;
            } else if (prefer_slot && can_send && (req.flags & ipc::kPreviewRequestFlagSharedSlot) &&
                       shared_slot.EnsureCommitted(pixels.size())) {
                std::memcpy(shared_slot.Payload(), pixels.data(), pixels.size());
                shared_slot.PublishPayload(req.request_id, static_cast<uint32_t>(pixels.size()));
                response.flags |= ipc::kPreviewFlagSharedSlot;
            } else if (can_inline) {
                inline_bytes = pixels.size();
                response.flags |= ipc::kPreviewFlagInlineBitmap;
            } else {
                mappingName=L"Local\\PulsePreviewMap-"+std::to_wstring(GetCurrentProcessId())+L"-"+
                            std::to_wstring(req.request_id)+L"-"+std::to_wstring(GetTickCount64());
                if (fail_create) SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                if (!fail_create) mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,
                    static_cast<DWORD>(pixels.size()),mappingName.c_str());
                if (mapping && fail_view) SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                if (mapping && !fail_view) view=MapViewOfFile(mapping,FILE_MAP_WRITE,0,0,pixels.size());
                if (!view) {
                    const DWORD error = GetLastError();
                    terminal("preview_host_mapping_failure", mapping ? 2 : 1, error,
                        diagnostics::runtime::Level::Error);
                    response.status=2; mappingName.clear();
                    if (mapping) { CloseHandle(mapping); mapping = nullptr; }
                    response.integrity.state = preview::IntegrityState::Failed;
                    response.integrity.reason = preview::IntegrityReason::Unavailable;
                }
                else memcpy(view,pixels.data(),pixels.size());
            }
        }
        response.mapping_chars=static_cast<uint32_t>(mappingName.size());
        const size_t text_bytes = static_cast<size_t>(response.text_chars) * sizeof(wchar_t);
        const size_t error_bytes = static_cast<size_t>(response.error_chars) * sizeof(wchar_t);
        const size_t map_bytes = static_cast<size_t>(response.mapping_chars) * sizeof(wchar_t);
        size_t props_bytes = 0;
        for (const auto& property : properties) {
            props_bytes += sizeof(uint32_t) * 2u + (property.label.size() + property.value.size()) * sizeof(wchar_t);
        }
        const size_t total_wire = sizeof(response) + map_bytes + text_bytes + error_bytes + props_bytes + inline_bytes;
        bool ok = false;
        if (total_wire == sizeof(response)) {
            ok = ipc::WriteAll(pipe, &response, sizeof(response));
        } else if (total_wire <= (512u * 1024u)) {
            send_buffer.resize(total_wire);
            uint8_t* dst = send_buffer.data();
            auto append = [&](const void* src, size_t n) noexcept {
                if (!n) return;
                std::memcpy(dst, src, n);
                dst += n;
            };
            append(&response, sizeof(response));
            append(mappingName.data(), map_bytes);
            append(previewText.data(), text_bytes);
            append(errorText.data(), error_bytes);
            for (const auto& property : properties) {
                const uint32_t lc = static_cast<uint32_t>(property.label.size());
                const uint32_t vc = static_cast<uint32_t>(property.value.size());
                append(&lc, sizeof(lc));
                append(property.label.data(), lc * sizeof(wchar_t));
                append(&vc, sizeof(vc));
                append(property.value.data(), vc * sizeof(wchar_t));
            }
            append(pixels.data(), inline_bytes);
            ok = ipc::WriteAll(pipe, send_buffer.data(), static_cast<DWORD>(send_buffer.size()));
        } else {
            ok = ipc::WriteAll(pipe, &response, sizeof(response));
            if (ok && !mappingName.empty()) ok = ipc::WriteAll(pipe, mappingName.data(), static_cast<DWORD>(map_bytes));
            if (ok && !previewText.empty()) ok = ipc::WriteAll(pipe, previewText.data(), static_cast<DWORD>(text_bytes));
            if (ok && !errorText.empty()) ok = ipc::WriteAll(pipe, errorText.data(), static_cast<DWORD>(error_bytes));
            for (const auto& property : properties) {
                if (!ok) break;
                ok = WriteString(pipe, property.label) && WriteString(pipe, property.value);
            }
            if (ok && inline_bytes) ok = ipc::WriteAll(pipe, pixels.data(), static_cast<DWORD>(inline_bytes));
        }
        DWORD response_error = ok ? ERROR_SUCCESS : GetLastError();
        uint32_t response_stage = 3; // Response bytes written; ACK is a separate terminal stage.
        if (ok && response.mapping_chars != 0) {
            unsigned char ack=0; ok=ipc::ReadAll(pipe,&ack,1);
            response_stage = 4;
            if (!ok) response_error = GetLastError();
        }
        if (!ok) terminal("preview_host_response_failure", response_stage, response_error,
            diagnostics::runtime::Level::Error);
        else if (!(req.flags & ipc::kPreviewRequestFlagGrid) || response.status == 2)
            terminal("preview_host_response", response_stage, static_cast<DWORD>(response.status),
                response.status ? diagnostics::runtime::Level::Error : diagnostics::runtime::Level::Info);
        if (view) UnmapViewOfFile(view); if (mapping) CloseHandle(mapping);
        if (!ok) break;
        // Only the folder renderer fills an existing buffer. Other decoders
        // replace it, so retaining the previous image doubles the next peak.
        if (!(req.flags & ipc::kPreviewRequestFlagFolderThumbnail))
            std::vector<uint8_t>().swap(pixels);
        ++request_count;
        if (peak_pixels >= (32u << 20) || (request_count % 64) == 0) {
            DWORD queued = 0;
            if (PeekNamedPipe(pipe, nullptr, 0, nullptr, &queued, nullptr) && queued == 0) {
                std::vector<uint8_t>().swap(pixels);
                std::vector<uint8_t>().swap(send_buffer);
                _heapmin();
                HeapCompact(GetProcessHeap(), 0);
                peak_pixels = 0;
            }
        }
    }
    preview::ReleasePreviewThreadCaches();
    preview::ShutdownFolderThumbnailResources();
    preview::ResetGifDecodeCache();
    CoUninitialize(); DisconnectNamedPipe(pipe); CloseHandle(pipe); return 0;
}
