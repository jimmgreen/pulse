// stage_capture.cpp - see stage_capture.h.
#include "host/stage/stage_capture.h"

#include <appmodel.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>

namespace pulse::desktop::stage {
namespace {
using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
namespace wgdd = winrt::Windows::Graphics::DirectX::Direct3D11;
using ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

struct CaptureDevice {
    ComPtr<ID3D11Device> d3d;
    ComPtr<ID3D11DeviceContext> ctx;
    wgdd::IDirect3DDevice device{nullptr};
};

// Keep a warm device per capture thread, never a process-wide immediate
// context. The worker releases it before uninitializing its apartment.
thread_local CaptureDevice capture;

CaptureDevice* Device() {
    if (capture.device && capture.d3d->GetDeviceRemovedReason() == S_OK) return &capture;
    capture = {};
    CaptureDevice dev;
    ComPtr<IDXGIDevice> dxgi;
    winrt::com_ptr<::IInspectable> inspectable;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev.d3d, nullptr, &dev.ctx)) ||
        FAILED(dev.d3d.As(&dxgi)) ||
        FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()))) return nullptr;
    dev.device = inspectable.try_as<wgdd::IDirect3DDevice>();
    if (!dev.device) return nullptr;
    capture = std::move(dev);
    return &capture;
}

// A frame (premultiplied BGRA) into a picture whose long edge is at most `max_long_edge`, by box averaging.
std::shared_ptr<StageImage> ToPicture(CaptureDevice& dev, const wgc::Direct3D11CaptureFrame& frame, int max_long_edge,
                                      const RECT* crop = nullptr) {
    ComPtr<ID3D11Texture2D> tex;
    try {
        auto access = frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
        if (FAILED(access->GetInterface(IID_PPV_ARGS(&tex)))) return nullptr;
    } catch (...) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const auto content = frame.ContentSize();
    UINT cw = std::min<UINT>(d.Width, static_cast<UINT>(std::max(1, content.Width)));
    UINT ch = std::min<UINT>(d.Height, static_cast<UINT>(std::max(1, content.Height)));
    D3D11_BOX box{0, 0, 0, cw, ch, 1};
    if (crop) {
        box.left = static_cast<UINT>(std::clamp<LONG>(crop->left, 0, static_cast<LONG>(cw)));
        box.top = static_cast<UINT>(std::clamp<LONG>(crop->top, 0, static_cast<LONG>(ch)));
        box.right = static_cast<UINT>(std::clamp<LONG>(crop->right, static_cast<LONG>(box.left), static_cast<LONG>(cw)));
        box.bottom = static_cast<UINT>(std::clamp<LONG>(crop->bottom, static_cast<LONG>(box.top), static_cast<LONG>(ch)));
        cw = box.right - box.left;
        ch = box.bottom - box.top;
    }
    if (cw < 8 || ch < 8) return nullptr;
    const float f = std::max(1.0f, static_cast<float>(std::max(cw, ch)) / static_cast<float>(std::max(16, max_long_edge)));
    const UINT ow = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<float>(cw) / f)));
    const UINT oh = std::max<UINT>(1, static_cast<UINT>(std::lround(static_cast<float>(ch) / f)));
    auto img = std::make_shared<StageImage>();
    img->width = static_cast<int>(ow);
    img->height = static_cast<int>(oh);
    img->bgra.resize(static_cast<size_t>(ow) * oh);
    // Keep the staging allocation near 4 MiB even at 4K. Boundaries follow
    // output rows so every sample of a box stays in the same readback.
    constexpr UINT kStagingBudget = 4u * 1024u * 1024u;
    const UINT budget_rows = kStagingBudget / (cw * 4u);
    const UINT step = std::clamp<UINT>(std::min(ch, budget_rows) * oh / ch, 1, oh);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = cw;
    sd.Height = (step * ch + oh - 1) / oh;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev.d3d->CreateTexture2D(&sd, nullptr, &staging))) return nullptr;
    const UINT top = box.top;
    for (UINT start = 0; start < oh; start += step) {
        const UINT end = std::min(oh, start + step);
        const UINT first = start * ch / oh;
        box.top = top + first;
        box.bottom = top + end * ch / oh;
        dev.ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(dev.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return nullptr;
        const auto* base = static_cast<const uint8_t*>(m.pData);
        for (UINT y = start; y < end; ++y) {
            const UINT y0 = y * ch / oh, y1 = std::max(y0 + 1, (y + 1) * ch / oh);
            for (UINT x = 0; x < ow; ++x) {
                const UINT x0 = x * cw / ow, x1 = std::max(x0 + 1, (x + 1) * cw / ow);
                uint32_t sum[4] = {0, 0, 0, 0};
                uint32_t n = 0;
                // At most a 4×4 grid of samples per output pixel: enough to keep text and edges from shimmering.
                const UINT sx = std::max<UINT>(1, (x1 - x0) / 4), sy = std::max<UINT>(1, (y1 - y0) / 4);
                for (UINT yy = y0; yy < y1; yy += sy) {
                    const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(yy - first) * m.RowPitch);
                    for (UINT xx = x0; xx < x1; xx += sx) {
                        const uint32_t p = row[xx];
                        sum[0] += p & 0xFF; sum[1] += (p >> 8) & 0xFF; sum[2] += (p >> 16) & 0xFF; sum[3] += p >> 24;
                        ++n;
                    }
                }
                img->bgra[static_cast<size_t>(y) * ow + x] =
                    (sum[0] / n) | ((sum[1] / n) << 8) | ((sum[2] / n) << 16) | ((sum[3] / n) << 24);
            }
        }
        dev.ctx->Unmap(staging.Get(), 0);
    }
    return img;
}

// Only the desktop on the screen is composed: a locked session or a private test desktop gives no frames.
bool OnInputDesktop() noexcept {
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    wchar_t a[128]{}, b[128]{};
    DWORD n = 0;
    const bool same = GetUserObjectInformationW(input, UOI_NAME, a, sizeof(a), &n) &&
                      GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, b, sizeof(b), &n) &&
                      _wcsicmp(a, b) == 0;
    CloseDesktop(input);
    return same;
}

// A successful IsBorderRequired(false) setter is not proof of permission.
// Never prompt from the background or start a session without an existing grant.
bool HasBorderlessGrant() noexcept {
    namespace access = winrt::Windows::Security::Authorization::AppCapabilityAccess;
    try {
        return access::AppCapability::Create(L"graphicsCaptureWithoutBorder").CheckAccess() ==
               access::AppCapabilityAccessStatus::Allowed;
    } catch (...) {
        return false;
    }
}
}  // namespace

bool BorderlessWindowCaptureAvailable() noexcept {
    static const bool ok = [] {
        UINT32 size = 0;
        if (GetCurrentPackageFullName(&size, nullptr) != ERROR_INSUFFICIENT_BUFFER) return false;
        try {
            return HasBorderlessGrant() && wgc::GraphicsCaptureSession::IsSupported() &&
                   winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                       L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired");
        } catch (...) {
            return false;
        }
    }();
    return ok;
}

namespace {
struct Target {
    HWND window = nullptr;
    HMONITOR monitor = nullptr;
    RECT crop{};   // monitor targets only
};
std::vector<std::shared_ptr<StageImage>> CaptureTargets(const std::vector<Target>& windows, int max_long_edge, DWORD timeout_ms);
}  // namespace

std::vector<std::shared_ptr<StageImage>> CaptureWindowPictures(const std::vector<HWND>& windows, int max_long_edge, DWORD timeout_ms) {
    std::vector<Target> t;
    t.reserve(windows.size());
    for (HWND h : windows) t.push_back(Target{h, nullptr, {}});
    return CaptureTargets(t, max_long_edge, timeout_ms);
}

std::shared_ptr<StageImage> CaptureMonitorPicture(HMONITOR monitor, const RECT& crop, int max_long_edge, DWORD timeout_ms) {
    if (!monitor) return nullptr;
    auto out = CaptureTargets({Target{nullptr, monitor, crop}}, max_long_edge, timeout_ms);
    return out.empty() ? nullptr : out.front();
}

namespace {
std::vector<std::shared_ptr<StageImage>> CaptureTargets(const std::vector<Target>& windows, int max_long_edge, DWORD timeout_ms) {
    std::vector<std::shared_ptr<StageImage>> out(windows.size());
    // Permission may have been revoked since the host queued this batch.
    if (windows.empty() || !BorderlessWindowCaptureAvailable() || !OnInputDesktop() || !HasBorderlessGrant()) return out;
    CaptureDevice* dev = Device();
    if (!dev) return out;
    struct Job {
        wgc::GraphicsCaptureItem item{nullptr};
        wgc::Direct3D11CaptureFramePool pool{nullptr};
        wgc::GraphicsCaptureSession session{nullptr};
        bool done = true;
    };
    std::vector<Job> jobs(windows.size());
    try {
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        for (size_t i = 0; i < windows.size(); ++i) {
            Job& j = jobs[i];
            try {
                const Target& t = windows[i];
                if (t.monitor) {
                    winrt::check_hresult(interop->CreateForMonitor(t.monitor, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(j.item)));
                } else {
                    if (!IsWindow(t.window) || IsIconic(t.window)) continue;
                    winrt::check_hresult(interop->CreateForWindow(t.window, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(j.item)));
                }
                j.pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(dev->device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 1,
                                                                             j.item.Size());
                j.session = j.pool.CreateCaptureSession(j.item);
                j.session.IsBorderRequired(false);
                if (j.session.IsBorderRequired()) continue;
                try { j.session.IsCursorCaptureEnabled(false); } catch (...) {}
                j.session.StartCapture();
                j.done = false;
            } catch (...) {
                j.done = true;   // elevated, protected, or gone: that card keeps its icon
            }
        }
    } catch (...) {
        return out;
    }
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        bool pending = false;
        for (size_t i = 0; i < jobs.size(); ++i) {
            Job& j = jobs[i];
            if (j.done) continue;
            try {
                if (auto frame = j.pool.TryGetNextFrame()) {
                    out[i] = ToPicture(*dev, frame, max_long_edge, windows[i].monitor ? &windows[i].crop : nullptr);
                    frame.Close();
                    j.done = true;
                    continue;
                }
            } catch (...) {
                j.done = true;
                continue;
            }
            pending = true;
        }
        if (!pending || GetTickCount64() >= deadline) break;
        Sleep(2);
    }
    for (auto& j : jobs) {
        try { if (j.session) j.session.Close(); } catch (...) {}
        try { if (j.pool) j.pool.Close(); } catch (...) {}
    }
    return out;
}
}  // namespace

struct PictureWorker::Shared {
    mutable std::mutex mu;
    std::condition_variable cv;
    std::vector<HWND> queue;
    HMONITOR monitor = nullptr;   // a monitor picture asked for (one at a time)
    RECT monitor_crop{};
    std::vector<Result> done;
    bool busy = false;
    bool stop = false;
    Batch last{};
    int batches = 0;
    HWND notify = nullptr;
    UINT msg = 0;
    WPARAM tag = 0;
};

PictureWorker::~PictureWorker() {
    if (!shared_) return;
    {
        std::lock_guard<std::mutex> lock(shared_->mu);
        shared_->stop = true;
        shared_->queue.clear();
    }
    shared_->cv.notify_all();
    if (thread_.joinable()) thread_.join();   // at most one batch's timeout
}

void PictureWorker::SetNotify(HWND notify, UINT msg, WPARAM tag) noexcept {
    if (!shared_) shared_ = std::make_shared<Shared>();
    std::lock_guard<std::mutex> lock(shared_->mu);
    shared_->notify = notify;
    shared_->msg = msg;
    shared_->tag = tag;
}

void PictureWorker::Request(const std::vector<HWND>& windows) {
    if (windows.empty() || !Available()) return;
    if (!shared_) shared_ = std::make_shared<Shared>();
    {
        std::lock_guard<std::mutex> lock(shared_->mu);
        for (HWND h : windows)
            if (std::find(shared_->queue.begin(), shared_->queue.end(), h) == shared_->queue.end()) shared_->queue.push_back(h);
    }
    if (!thread_.joinable()) thread_ = std::thread([s = shared_] { Loop(s); });
    shared_->cv.notify_one();
}

void PictureWorker::RequestMonitor(HMONITOR monitor, const RECT& crop) {
    if (!monitor || !Available()) return;
    if (!shared_) shared_ = std::make_shared<Shared>();
    {
        std::lock_guard<std::mutex> lock(shared_->mu);
        shared_->monitor = monitor;
        shared_->monitor_crop = crop;
    }
    if (!thread_.joinable()) thread_ = std::thread([s = shared_] { Loop(s); });
    shared_->cv.notify_one();
}

std::vector<PictureWorker::Result> PictureWorker::Take() {
    std::vector<Result> out;
    if (!shared_) return out;
    std::lock_guard<std::mutex> lock(shared_->mu);
    out.swap(shared_->done);
    return out;
}

PictureWorker::Batch PictureWorker::LastBatch() const {
    if (!shared_) return {};
    std::lock_guard<std::mutex> lock(shared_->mu);
    return shared_->last;
}

int PictureWorker::Batches() const {
    if (!shared_) return 0;
    std::lock_guard<std::mutex> lock(shared_->mu);
    return shared_->batches;
}

bool PictureWorker::Idle() const {
    if (!shared_) return true;
    std::lock_guard<std::mutex> lock(shared_->mu);
    return !shared_->busy && shared_->queue.empty() && !shared_->monitor;
}

void PictureWorker::Loop(const std::shared_ptr<Shared>& s) {
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
    for (;;) {
        std::vector<HWND> batch;
        HMONITOR monitor = nullptr;
        RECT crop{};
        {
            std::unique_lock<std::mutex> lock(s->mu);
            s->cv.wait(lock, [&] { return s->stop || !s->queue.empty() || s->monitor; });
            if (s->stop) break;
            batch.swap(s->queue);
            monitor = s->monitor;
            crop = s->monitor_crop;
            s->monitor = nullptr;
            s->busy = true;
        }
        if (monitor) {
            const uint64_t taken = GetTickCount64();
            std::shared_ptr<StageImage> pic;
            try { pic = CaptureMonitorPicture(monitor, crop, 720, 500); } catch (...) {}
            {
                std::lock_guard<std::mutex> lock(s->mu);
                Result r;
                r.monitor = monitor;
                r.taken_ms = taken;
                r.picture = std::move(pic);
                s->done.push_back(std::move(r));
                if (batch.empty()) s->busy = false;
            }
            if (batch.empty()) {
                HWND notify = nullptr;
                UINT msg = 0;
                WPARAM tag = 0;
                {
                    std::lock_guard<std::mutex> lock(s->mu);
                    notify = s->notify;
                    msg = s->msg;
                    tag = s->tag;
                }
                if (notify && IsWindow(notify)) PostMessageW(notify, msg, tag, 0);
                continue;
            }
        }
        const uint64_t taken = GetTickCount64();
        LARGE_INTEGER f{}, a{}, b{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        std::vector<std::shared_ptr<StageImage>> pictures;
        try { pictures = CaptureWindowPictures(batch, 720, 500); } catch (...) { pictures.assign(batch.size(), nullptr); }
        QueryPerformanceCounter(&b);
        Batch stats;
        stats.asked = static_cast<int>(batch.size());
        stats.ms = 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
        for (const auto& pic : pictures) stats.got += pic ? 1 : 0;
        HWND notify = nullptr;
        UINT msg = 0;
        WPARAM tag = 0;
        {
            std::lock_guard<std::mutex> lock(s->mu);
            for (size_t i = 0; i < batch.size() && i < pictures.size(); ++i) {
                Result r;   // a null picture: none to be had
                r.window = batch[i];
                r.taken_ms = taken;
                r.picture = std::move(pictures[i]);
                s->done.push_back(std::move(r));
            }
            s->busy = false;
            s->last = stats;
            ++s->batches;
            notify = s->notify;
            msg = s->msg;
            tag = s->tag;
        }
        if (notify && IsWindow(notify)) PostMessageW(notify, msg, tag, 0);
    }
    capture = {};
    winrt::uninit_apartment();
}

}  // namespace pulse::desktop::stage
