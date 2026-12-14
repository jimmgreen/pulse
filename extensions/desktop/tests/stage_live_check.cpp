// stage_live_check.cpp - 台前调度 on the real desktop, with fixture apps only: the catalog's allow-list keeps every
// other window out, so the user's own windows are never minimised. What a private desktop cannot show is checked
// here: real DWM composition (the strip, the cards, hover), the flights captured frame by frame with Desktop
// Duplication, and the edge over a fullscreen app with injected mouse input (a held button, then a rest and a push).
// The cursor position and the foreground window are put back at the end. Run it by hand; it is not part of ctest.
#include "host/stage/stage_manager.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace st = pulse::desktop::stage;

namespace {
int g_fail = 0, g_cases = 0;
void Check(bool ok, const char* name) {
    ++g_cases;
    g_fail += ok ? 0 : 1;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}
uint64_t Now() { return GetTickCount64(); }

// ---- fixture apps -------------------------------------------------------------------------------
struct FixtureLook { const wchar_t* name; COLORREF color; };
LRESULT CALLBACK FixtureProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    // The fixture keeps the mouse while its button is held, so injected drags never reach another window.
    if (m == WM_LBUTTONDOWN) { SetCapture(w); return 0; }
    if (m == WM_LBUTTONUP) { if (GetCapture() == w) ReleaseCapture(); return 0; }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(w, &ps);
        RECT r{};
        GetClientRect(w, &r);
        const COLORREF c = static_cast<COLORREF>(GetWindowLongPtrW(w, GWLP_USERDATA));
        HBRUSH b = CreateSolidBrush(c);
        FillRect(dc, &r, b);
        DeleteObject(b);
        // A lighter sidebar and some lines, so a card reads as a window and not a flat swatch.
        RECT side{r.left, r.top, r.left + (r.right - r.left) / 5, r.bottom};
        HBRUSH sb = CreateSolidBrush(RGB(std::min(255, GetRValue(c) + 40), std::min(255, GetGValue(c) + 40), std::min(255, GetBValue(c) + 40)));
        FillRect(dc, &side, sb);
        DeleteObject(sb);
        wchar_t title[128]{};
        GetWindowTextW(w, title, ARRAYSIZE(title));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        HFONT f = CreateFontW(-(r.bottom - r.top) / 10, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, f);
        RECT tr = r;
        tr.left = side.right + 30;
        DrawTextW(dc, title, -1, &tr, DT_SINGLELINE | DT_VCENTER);
        SelectObject(dc, old);
        DeleteObject(f);
        EndPaint(w, &ps);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

int RunFixture(const std::wstring& app, const std::wstring& kind, int count, COLORREF color) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW wc{};
    wc.lpfnWndProc = FixtureProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PulseStageLiveFixture";
    RegisterClassW(&wc);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const LONG mw = mi.rcWork.right - mi.rcWork.left, mh = mi.rcWork.bottom - mi.rcWork.top;
    for (int i = 1; i <= std::max(1, count); ++i) {
        const std::wstring title = app + L" " + std::to_wstring(i);
        HWND h = nullptr;
        if (kind == L"full") {
            const RECT r = mi.rcMonitor;
            // Always on top, so the injected input of the check can only ever land on it.
            h = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, title.c_str(), WS_POPUP, r.left, r.top, r.right - r.left,
                                r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        } else {
            // Each app its own place: Beta (the one the check follows) upper left, clear of the strip; Alpha on the
            // right half, so another Pulse's 神奇效果 for Alpha's windows (down to its Dock) stays off Beta's flights.
            LONG x = mi.rcWork.left + mw * 3 / 10 + i * mw / 30, y = mi.rcWork.top + mh / 8 + i * mh / 30, ww = mw / 2, wh = mh * 6 / 10;
            if (app.find(L"Beta") != std::wstring::npos) { x = mi.rcWork.left + mw * 12 / 100; y = mi.rcWork.top + mh * 6 / 100; ww = mw * 36 / 100; wh = mh * 42 / 100; }
            else if (app.find(L"Alpha") != std::wstring::npos) { x = mi.rcWork.left + mw * 52 / 100 + i * mw / 40; y = mi.rcWork.top + mh * 22 / 100 + i * mh / 30; ww = mw * 40 / 100; wh = mh * 55 / 100; }
            else if (app.find(L"Gamma") != std::wstring::npos) { x = mi.rcWork.left + mw * 14 / 100; y = mi.rcWork.top + mh * 55 / 100; ww = mw * 30 / 100; wh = mh * 36 / 100; }
            h = CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW, x, y, ww, wh, nullptr, nullptr, wc.hInstance, nullptr);
        }
        if (!h) return 1;
        SetWindowLongPtrW(h, GWLP_USERDATA, static_cast<LONG_PTR>(color));
        ShowWindow(h, SW_SHOWNOACTIVATE);
        UpdateWindow(h);
    }
    const ULONGLONG end = GetTickCount64() + 120000;
    MSG msg{};
    while (GetTickCount64() < end) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    }
    return 0;
}

// ---- Desktop Duplication recorder ------------------------------------------------------------------
// Each frame the compositor presents: when it came, and the bounding box of pixels of one fixture colour.
struct Box { LONG l = 0, t = 0, r = 0, b = 0; bool any = false; LONG w() const { return r - l; } };
struct FrameInfo { double ms = 0; Box box; Box outside; };   // outside: leaving out the recorder's ignore rect

class Recorder {
public:
    bool Init() {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev_, nullptr, &ctx_)))
            return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIOutput> out;
        if (FAILED(dev_.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->EnumOutputs(0, &out)) || FAILED(out.As(&out1_)))
            return false;
        DXGI_OUTPUT_DESC desc{};
        out->GetDesc(&desc);
        origin_ = POINT{desc.DesktopCoordinates.left, desc.DesktopCoordinates.top};
        return SUCCEEDED(out1_->DuplicateOutput(dev_.Get(), &dup_));
    }
    int Lost() const { return lost_; }   // times the duplication had to be made again (a desktop or mode switch)
    double ProcMs() const { return proc_n_ ? proc_ms_ / proc_n_ : 0.0; }   // copying and scanning one frame, on average
    // Records for `ms` milliseconds on a worker; `match` picks the tracked colour.
    // `marks`: times (ms from the start) to keep the whole frame of, to look at afterwards.
    // Pixels the same as when the recording started never count: the user's own windows and wallpaper may
    // hold the tracked colour (a photo on the desktop), and they stay put while the flights move.
    // `within`: only pixels there count (empty: the whole screen). The flights stay between the strip and the
    // window; elsewhere the user's own desktop may change in the tracked colour meanwhile (a live widget).
    void Start(COLORREF color, int ms, std::vector<double> marks = {}, RECT ignore = {}, bool baseline = true, RECT within = {}) {
        ignore_ = ignore;
        within_ = within;
        UINT bw = 0, bh = 0;
        baseline_.clear();
        if (baseline && (!Grab(baseline_, bw, bh) || bw != sw_ || bh != sh_)) baseline_.clear();
        frames_.clear();
        snaps_.clear();
        marks_ = std::move(marks);
        color_ = color;
        worker_ = std::thread([this, ms] { Loop(ms); });
    }
    struct Snap { double ms = 0; std::vector<uint32_t> px; UINT w = 0, h = 0; };
    const std::vector<Snap>& Snaps() const { return snaps_; }
    std::vector<FrameInfo> Finish() {
        if (worker_.joinable()) worker_.join();
        return frames_;
    }
    // One full frame now, as BGRA (for screenshots).
    bool Grab(std::vector<uint32_t>& px, UINT& w, UINT& h) {
        for (int tries = 0; tries < 4; ++tries)
            if (Acquire(150, &px, &w, &h, nullptr)) return true;
        // Duplication only hands out frames when something changed: a still screen is the last frame copied.
        if (!staging_) return false;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        px.resize(static_cast<size_t>(sw_) * sh_);
        const auto* base = static_cast<const uint8_t*>(m.pData);
        for (UINT y = 0; y < sh_; ++y) memcpy(px.data() + static_cast<size_t>(y) * sw_, base + static_cast<size_t>(y) * m.RowPitch, sw_ * 4);
        ctx_->Unmap(staging_.Get(), 0);
        w = sw_;
        h = sh_;
        return true;
    }

private:
    bool Acquire(UINT timeout, std::vector<uint32_t>* px, UINT* pw, UINT* ph, Box* box, Box* outside = nullptr) {
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        if (!dup_) {
            if (FAILED(out1_->DuplicateOutput(dev_.Get(), &dup_))) { Sleep(10); return false; }
        }
        const HRESULT hr = dup_->AcquireNextFrame(timeout, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
        if (FAILED(hr)) {   // DXGI_ERROR_ACCESS_LOST and the like: a new duplication on the next try
            ++lost_;
            dup_.Reset();
            return false;
        }
        bool ok = false;
        LARGE_INTEGER p0{}, p1{}, pf{};
        QueryPerformanceCounter(&p0);
        ComPtr<ID3D11Texture2D> tex;
        if (fi.LastPresentTime.QuadPart != 0 && SUCCEEDED(res.As(&tex))) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (!staging_ || sw_ != d.Width || sh_ != d.Height) {
                D3D11_TEXTURE2D_DESC s = d;
                s.Usage = D3D11_USAGE_STAGING;
                s.BindFlags = 0;
                s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                s.MiscFlags = 0;
                staging_.Reset();
                dev_->CreateTexture2D(&s, nullptr, &staging_);
                sw_ = d.Width;
                sh_ = d.Height;
            }
            ctx_->CopyResource(staging_.Get(), tex.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                const auto* base = static_cast<const uint8_t*>(m.pData);
                if (px) {
                    px->resize(static_cast<size_t>(sw_) * sh_);
                    for (UINT y = 0; y < sh_; ++y) memcpy(px->data() + static_cast<size_t>(y) * sw_, base + static_cast<size_t>(y) * m.RowPitch, sw_ * 4);
                    *pw = sw_;
                    *ph = sh_;
                }
                if (box) {
                    const int tr = GetRValue(color_), tg = GetGValue(color_), tb = GetBValue(color_);
                    *box = Box{};
                    if (outside) *outside = Box{};
                    auto grow = [](Box& bx, LONG sx, LONG sy) {
                        if (!bx.any) bx = Box{sx, sy, sx, sy, true};
                        bx.l = std::min(bx.l, sx); bx.t = std::min(bx.t, sy);
                        bx.r = std::max(bx.r, sx); bx.b = std::max(bx.b, sy);
                    };
                    for (UINT y = 0; y < sh_; y += 3) {
                        const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(y) * m.RowPitch);
                        for (UINT x = 0; x < sw_; x += 3) {
                            const uint32_t p = row[x];
                            const int r = (p >> 16) & 0xFF, g = (p >> 8) & 0xFF, b = p & 0xFF;
                            if (std::abs(r - tr) < 26 && std::abs(g - tg) < 26 && std::abs(b - tb) < 26) {
                                const LONG sx = static_cast<LONG>(x) + origin_.x, sy = static_cast<LONG>(y) + origin_.y;
                                if (!IsRectEmpty(&within_) && !PtInRect(&within_, POINT{sx, sy})) continue;
                                if (!baseline_.empty()) {
                                    const uint32_t q = baseline_[static_cast<size_t>(y) * sw_ + x];
                                    if (std::abs(static_cast<int>((q >> 16) & 0xFF) - r) < 10 && std::abs(static_cast<int>((q >> 8) & 0xFF) - g) < 10 &&
                                        std::abs(static_cast<int>(q & 0xFF) - b) < 10)
                                        continue;   // was there before: not the flight
                                }
                                grow(*box, sx, sy);
                                if (outside && !PtInRect(&ignore_, POINT{sx, sy})) grow(*outside, sx, sy);
                            }
                        }
                    }
                }
                ctx_->Unmap(staging_.Get(), 0);
                ok = true;
            }
        }
        dup_->ReleaseFrame();
        QueryPerformanceCounter(&p1);
        QueryPerformanceFrequency(&pf);
        if (ok) {
            proc_ms_ += 1000.0 * static_cast<double>(p1.QuadPart - p0.QuadPart) / static_cast<double>(pf.QuadPart);
            ++proc_n_;
        }
        return ok;
    }
    void Loop(int ms) {
        LARGE_INTEGER f{}, t0{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        for (;;) {
            LARGE_INTEGER t{};
            QueryPerformanceCounter(&t);
            const double el = 1000.0 * static_cast<double>(t.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart);
            if (el > ms) break;
            Box b, o;
            const bool keep = snaps_.size() < marks_.size() && el >= marks_[snaps_.size()];
            Snap sn;
            if (Acquire(30, keep ? &sn.px : nullptr, &sn.w, &sn.h, &b, &o)) {
                frames_.push_back(FrameInfo{el, b, o});
                if (keep) { sn.ms = el; snaps_.push_back(std::move(sn)); }
            }
        }
    }
    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGIOutput1> out1_;
    RECT ignore_{};
    RECT within_{};
    std::vector<uint32_t> baseline_;
    ComPtr<IDXGIOutputDuplication> dup_;
    int lost_ = 0;
    double proc_ms_ = 0;
    int proc_n_ = 0;
    ComPtr<ID3D11Texture2D> staging_;
    UINT sw_ = 0, sh_ = 0;
    POINT origin_{};
    COLORREF color_ = 0;
    std::thread worker_;
    std::vector<FrameInfo> frames_;
    std::vector<double> marks_;
    std::vector<Snap> snaps_;
};

bool SavePng(const std::vector<uint32_t>& px, UINT w, UINT h, const RECT& crop, const std::filesystem::path& file) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return false;
    const UINT cw = static_cast<UINT>(std::min<LONG>(crop.right, static_cast<LONG>(w)) - crop.left);
    const UINT ch = static_cast<UINT>(std::min<LONG>(crop.bottom, static_cast<LONG>(h)) - crop.top);
    std::vector<uint32_t> part(static_cast<size_t>(cw) * ch);
    for (UINT y = 0; y < ch; ++y)
        for (UINT x = 0; x < cw; ++x) part[static_cast<size_t>(y) * cw + x] = px[static_cast<size_t>(y + crop.top) * w + x + crop.left] | 0xFF000000u;
    ComPtr<IWICBitmap> bmp;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppBGRA, cw * 4, cw * ch * 4, reinterpret_cast<BYTE*>(part.data()), &bmp)) ||
        FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) || FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(cw, ch)))
        return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&pf);
    return SUCCEEDED(frame->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

// A flight seen in the captured frames, judged on its own clock: from the first frame the box moves, for
// `phase_ms`, while the picture is the only thing moving (a leaving picture fades into its card from 0.8 of the
// flight; an arriving window comes back under its picture at 0.95). Each step is weighed against the time it
// took: the recorder misses frames when the compositor outpaces it, and a missed frame is not a jump. The fastest
// an ease-out cubic of `flight_ms` moves is 3 / flight_ms of the way per ms (at its start); a step faster than
// 1.3 times that over its interval is a jump.
// `metric` reads one number off a frame's box: the width (a window growing out of its card), or the left edge
// (a window flying left into the strip).
struct FlightStats {
    int frames = 0;
    double span_ms = 0, first_ms = 0;   // first_ms: the first moving frame, from the start of the recording
    double worst_step = 0;              // of the way, in one recorded step
    double worst_speed = 0;             // the fastest step against the ease-out's peak speed (1 = as fast as it gets)
    bool monotonic = true;
    LONG v0 = 0, v1 = 0;
};
template <class Metric>
FlightStats Analyse(const std::vector<FrameInfo>& fr, bool increasing, Metric metric, double phase_ms, double flight_ms = 420.0) {
    FlightStats s;
    std::vector<const FrameInfo*> seen;
    for (const auto& f : fr)
        if (f.box.any) seen.push_back(&f);
    size_t a = 0;
    while (a + 1 < seen.size() && metric(seen[a + 1]->box) == metric(seen[a]->box)) ++a;
    if (a + 1 >= seen.size()) return s;
    // The frame before the first move is where the flight started from.
    std::vector<const FrameInfo*> phase{seen[a]};
    const double t0 = seen[a + 1]->ms;
    for (size_t i = a + 1; i < seen.size() && seen[i]->ms <= t0 + phase_ms; ++i) phase.push_back(seen[i]);
    s.frames = static_cast<int>(phase.size()) - 1;
    s.first_ms = t0;
    s.span_ms = phase.back()->ms - t0;
    s.v0 = metric(phase.front()->box);
    s.v1 = metric(phase.back()->box);
    const double total = std::fabs(static_cast<double>(s.v1 - s.v0));
    for (size_t i = 1; i < phase.size() && total > 0; ++i) {
        const double d = static_cast<double>(metric(phase[i]->box) - metric(phase[i - 1]->box));
        const double dt = std::max(1.0, phase[i]->ms - phase[i - 1]->ms);
        if (increasing ? d < -6 : d > 6) s.monotonic = false;   // the recorder samples every 3rd pixel
        s.worst_step = std::max(s.worst_step, std::fabs(d) / total);
        s.worst_speed = std::max(s.worst_speed, (std::fabs(d) / total) / (3.0 * dt / flight_ms));
    }
    return s;
}
bool Steady(const FlightStats& f, bool increasing) {
    return f.frames >= 10 && f.monotonic && f.worst_speed <= 1.3 && (increasing ? f.v1 > f.v0 : f.v1 < f.v0);
}

// The machine's adapters and where their outputs are: the compositor's speed depends on what drives the screen.
void PrintAdapters() {
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        std::printf("       adapter %u: %ls (%s%llu MB)\n", i, d.Description, (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "software, " : "",
                    static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20));
        ComPtr<IDXGIOutput> o;
        for (UINT j = 0; a->EnumOutputs(j, &o) == S_OK; ++j, o.Reset()) {
            DXGI_OUTPUT_DESC od{};
            o->GetDesc(&od);
            std::printf("         output %u: %ls %ldx%ld at %ld,%ld\n", j, od.DeviceName, od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                        od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, od.DesktopCoordinates.left, od.DesktopCoordinates.top);
        }
    }
}

// How many frames a second this screen actually shows: a small window of our own, moved every few ms, recorded.
// A virtual display adapter (remote desktop, streaming) may compose far below the panel's refresh; how smooth a
// flight is cannot be judged there.
double MeasureScreenFps(class Recorder& rec, const RECT& mon);

// A frame that caught a picture on its way between `window` and the strip: smaller than the window and off
// towards the strip (the installed Pulse's own 神奇效果 squeezes a minimised window down to the Dock instead, which
// keeps it about its centre). The strip itself is left out of the boxes by the recorder.
bool MidFlightSeen(const std::vector<FrameInfo>& frames, const RECT& window, bool strip_on_right) {
    const LONG w = window.right - window.left, cx = (window.left + window.right) / 2;
    for (const auto& f : frames) {
        if (!f.outside.any) continue;
        const LONG bw = f.outside.w(), bc = (f.outside.l + f.outside.r) / 2;
        const bool towards_strip = strip_on_right ? bc > cx + w / 10 : bc < cx - w / 10;
        if (bw > w * 15 / 100 && bw < w * 92 / 100 && towards_strip) return true;
    }
    return false;
}

// Every recorded frame of a flight (time from the start of the recording, the metric, the gap to the frame
// before): to tell a jump in the animation from frames the recorder did not get.
template <class Metric>
void PrintSeries(const char* what, const std::vector<FrameInfo>& fr, Metric metric) {
    std::printf("       %s, frame by frame (ms:value):", what);
    int n = 0;
    for (const auto& f : fr) {
        if (!f.box.any) continue;
        std::printf("%s%.0f:%ld", (n++ % 10) ? " " : "\n         ", f.ms, static_cast<long>(metric(f.box)));
    }
    std::printf("\n");
}

// Another Pulse on this desktop (the user's own) plays its 神奇效果 when our fixtures go down: a topmost window of
// its own that can lie over a flight. While it shows, what the recorder sees is not our flight alone.
std::atomic<bool> g_watch_genie{false};
std::atomic<bool> g_genie_seen{false};
bool OtherGenieVisible() {
    for (HWND h = FindWindowW(L"PulseDockGenieOverlay", nullptr); h; h = FindWindowExW(nullptr, h, L"PulseDockGenieOverlay", nullptr)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != GetCurrentProcessId() && IsWindowVisible(h)) return true;
    }
    return false;
}

void Pump(DWORD ms, st::StageManager* mgr, HWND notify, UINT notify_msg) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (mgr && msg.hwnd == notify && msg.message == notify_msg) mgr->Sync(Now());
            else DispatchMessageW(&msg);
        }
        if (g_watch_genie && OtherGenieVisible()) g_genie_seen = true;
        if (mgr) mgr->Tick(Now());
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 8, QS_ALLINPUT);
    }
}

void MoveRelative(int dx, int dy) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &in, sizeof(in));
}
void Button(bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    SendInput(1, &in, sizeof(in));
}
double MeasureScreenFps(Recorder& rec, const RECT& mon) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = CreateSolidBrush(RGB(255, 0, 255));
    wc.lpszClassName = L"PulseStageLiveProbe";
    RegisterClassW(&wc);
    const int size = 120, y = mon.top + (mon.bottom - mon.top) / 3;
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED, wc.lpszClassName, L"",
                             WS_POPUP, mon.left + 400, y, size, size, nullptr, nullptr, wc.hInstance, nullptr);
    if (!w) return 0;
    SetLayeredWindowAttributes(w, 0, 255, LWA_ALPHA);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    UpdateWindow(w);
    Pump(200, nullptr, nullptr, 0);
    constexpr int kMs = 700;
    rec.Start(RGB(255, 0, 255), kMs, {}, {}, false);   // the probe's colour is ours alone: no baseline
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < kMs) {
        const int x = mon.left + 400 + static_cast<int>((GetTickCount64() - t0) * 2);
        SetWindowPos(w, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        Pump(4, nullptr, nullptr, 0);
    }
    const auto fr = rec.Finish();
    DestroyWindow(w);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    DeleteObject(wc.hbrBackground);
    int moved = 0;
    for (size_t i = 1; i < fr.size(); ++i)
        if (fr[i].box.any && fr[i - 1].box.any && fr[i].box.l != fr[i - 1].box.l) ++moved;
    return moved * 1000.0 / kMs;
}

void CheckMenuWindows() {
    MONITORINFO info{sizeof(info)};
    Check(GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info) != FALSE, "menu: monitor");
    const RECT m = info.rcMonitor;
    const auto popup = [](HWND owner) {
        return CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"menu", WS_POPUP | WS_VISIBLE,
                               120, 32, 300, 64, owner, nullptr, nullptr, nullptr);
    };
    const auto check = [&](HWND w, st::ForegroundKind expected, const char* label) {
        st::RevealInput in;
        // The fixture is the foreground application. Use a different PID for the desktop host.
        in.foreground = st::ClassifyForeground(w, m, 0);
        const auto result = expected == st::ForegroundKind::Normal ? st::Reveal::Shown : st::Reveal::Hidden;
        Check(w && in.foreground == expected && st::DecideReveal(in) == result, label);
    };
    const HWND app = CreateWindowW(L"STATIC", L"app", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                   80, 60, 480, 320, nullptr, nullptr, nullptr, nullptr);
    if (app) {
        const HWND menu = popup(app);
        const HWND sub = menu ? popup(menu) : nullptr;
        ShowWindow(app, SW_MAXIMIZE);
        check(menu, st::ForegroundKind::Covering, "menu: maximized owner keeps strip hidden");
        check(sub, st::ForegroundKind::Covering, "menu: nested popup inherits maximized owner");
        ShowWindow(app, SW_RESTORE);
        check(sub, st::ForegroundKind::Normal, "menu: restored owner allows ordinary desktop behavior");
        DestroyWindow(app);
    } else Check(false, "menu: create app");
    const HWND full = CreateWindowW(L"STATIC", L"fullscreen", WS_POPUP | WS_VISIBLE,
                                    m.left, m.top, m.right - m.left, m.bottom - m.top, nullptr, nullptr, nullptr, nullptr);
    if (full) {
        check(popup(full), st::ForegroundKind::Fullscreen, "menu: borderless owner still requires edge push");
        DestroyWindow(full);
    } else Check(false, "menu: create fullscreen app");
}

// Input services can keep windows alive on helper threads. Run the fixture in
// its own process, then check that the private desktop closes after it exits.
int CheckMenuReveal() {
    wchar_t exe[32768]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (!n || n >= ARRAYSIZE(exe)) return 2;
    auto name = L"PulseStageMenus-" + std::to_wstring(GetCurrentProcessId());
    HDESK desk = nullptr;
    std::thread creator([&] { desk = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr); });
    creator.join();
    if (!desk) return 2;
    STARTUPINFOW start{sizeof(start)};
    start.lpDesktop = name.data();
    PROCESS_INFORMATION process{};
    auto cmd = L"\"" + std::wstring(exe) + L"\" --menus-child " + name;
    DWORD result = 2;
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &process)) {
        CloseHandle(process.hThread);
        if (WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0)
            GetExitCodeProcess(process.hProcess, &result);
        CloseHandle(process.hProcess);
    }
    Check(result == 0, "menu: isolated popup tests");
    Check(CloseDesktop(desk) != FALSE, "menu: private desktop closed");
    return g_fail ? 1 : 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 6 && std::wstring(argv[1]) == L"--fixture")
        return RunFixture(argv[2], argv[3], _wtoi(argv[4]), static_cast<COLORREF>(wcstoul(argv[5], nullptr, 16)));
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc == 3 && std::wstring(argv[1]) == L"--menus-child") {
        wchar_t name[128]{};
        DWORD size = 0;
        if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, name, sizeof(name), &size) ||
            !std::wstring(name).starts_with(L"PulseStageMenus-") || std::wstring(name) != argv[2]) return 2;
        CheckMenuWindows();
        return g_fail ? 1 : 0;
    }
    // Reject split or misspelled test flags before entering the interactive check.
    if (argc > 1 && std::wstring(argv[1]) == L"--menus")
        return argc == 2 ? CheckMenuReveal() : 2;
    for (int i = 1; i < argc; ++i)
        if (argv[i][0] == L'-' && std::wstring(argv[i]) != L"--no-record") return 2;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    PrintAdapters();
    // --no-record: no Desktop Duplication (its 4K copies share the GPU with the compositor), for timings alone.
    bool no_record = false;
    std::filesystem::path out = std::filesystem::temp_directory_path() / L"pulse-stage-live";
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--no-record") no_record = true;
        else out = argv[i];
    }
    std::filesystem::create_directories(out);
    const HWND user_fg = GetForegroundWindow();
    ANIMATIONINFO anim_before{sizeof(anim_before), 0};
    SystemParametersInfoW(SPI_GETANIMATION, sizeof(anim_before), &anim_before, 0);
    POINT user_cursor{};
    GetCursorPos(&user_cursor);

    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const RECT mon = mi.rcMonitor;
    const POINT centre{(mon.left + mon.right) / 2, (mon.top + mon.bottom) / 2};
    SetCursorPos(centre.x, centre.y);   // away from the edge for the first part

    wchar_t self[32768]{};
    GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
    const auto scratch = std::filesystem::temp_directory_path() / (L"PulseStageLive-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(scratch);
    std::vector<HANDLE> procs;
    auto spawn = [&](const std::wstring& app, const wchar_t* kind, int count, COLORREF color) {
        const auto exe = scratch / (app + L".exe");
        CopyFileW(self, exe.c_str(), FALSE);
        wchar_t col[16]{};
        swprintf_s(col, L"%06lX", static_cast<unsigned long>(color));
        std::wstring cmd = L"\"" + exe.wstring() + L"\" --fixture " + app + L" " + kind + L" " + std::to_wstring(count) + L" " + col;
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            procs.push_back(pi.hProcess);
        }
    };
    auto find = [](const wchar_t* title) { return FindWindowW(L"PulseStageLiveFixture", title); };
    const COLORREF kRed = RGB(224, 39, 79), kBlue = RGB(47, 109, 240), kGreen = RGB(18, 161, 80), kCad = RGB(33, 39, 48);
    spawn(L"StageLiveGamma", L"app", 1, kGreen);
    spawn(L"StageLiveBeta", L"app", 1, kRed);
    Sleep(500);
    spawn(L"StageLiveAlpha", L"app", 2, kBlue);
    HWND gamma = nullptr, beta = nullptr, a1 = nullptr, a2 = nullptr;
    for (int i = 0; i < 200 && !(gamma && beta && a1 && a2); ++i) {
        Sleep(25);
        gamma = find(L"StageLiveGamma 1"); beta = find(L"StageLiveBeta 1"); a1 = find(L"StageLiveAlpha 1"); a2 = find(L"StageLiveAlpha 2");
    }
    auto cleanup = [&]() {
        for (HANDLE h : procs) { TerminateProcess(h, 0); WaitForSingleObject(h, 3000); CloseHandle(h); }
        std::error_code ec;
        std::filesystem::remove_all(scratch, ec);
        SetCursorPos(user_cursor.x, user_cursor.y);
        if (user_fg && IsWindow(user_fg)) SetForegroundWindow(user_fg);
    };
    Check(gamma && beta && a1 && a2, "fixture apps on the real desktop");
    if (!(gamma && beta && a1 && a2)) { cleanup(); return 2; }
    Sleep(400);

    Recorder rec;
    const bool recording = !no_record && rec.Init();
    if (no_record) std::printf("[SKIP] desktop duplication: --no-record (flights and screenshots are not checked)\n");
    else Check(recording, "desktop duplication available");
    // Smoothness is judged only on a screen that shows enough frames for it to mean something.
    const double screen_fps = recording ? MeasureScreenFps(rec, mon) : 0.0;
    const bool judge_smooth = screen_fps >= 30.0;
    if (recording) std::printf("       this screen shows %.0f frames a second (a window of our own moved every 4 ms)\n", screen_fps);

    WNDCLASSW nc{};
    nc.lpfnWndProc = DefWindowProcW;
    nc.hInstance = GetModuleHandleW(nullptr);
    nc.lpszClassName = L"PulseStageLiveNotify";
    RegisterClassW(&nc);
    HWND notify = CreateWindowExW(0, nc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nc.hInstance, nullptr);
    constexpr UINT kNotify = WM_APP + 60;

    st::StageManager mgr([](HWND h) { SetForegroundWindow(h); });
    mgr.SetNotify(notify, kNotify);
    mgr.SetOnlyApps({L"stagelivealpha.exe", L"stagelivebeta.exe", L"stagelivegamma.exe", L"stagelivecad.exe"});
    st::StageOptions opt;
    opt.work = mi.rcWork;
    opt.scale = static_cast<float>(GetDpiForSystem()) / 96.0f;
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &light, &size);
    opt.dark = light == 0;
    mgr.SetOptions(opt);
    const RECT band = st::LayoutStrip(mi.rcWork, opt.scale, 0, false).band;
    auto shot = [&](const wchar_t* name, const RECT& crop) {
        std::vector<uint32_t> px;
        UINT w = 0, h = 0;
        if (!recording || !rec.Grab(px, w, h)) return false;
        return SavePng(px, w, h, crop, out / name);
    };
    const RECT band_crop{band.left, band.top, band.right + static_cast<LONG>(60 * opt.scale), band.bottom};

    // 1. On: Alpha (in front) stays, Beta and Gamma fly into the strip. Windows of a background process may be
    // placed behind the user's window in any order, so the fixtures are stacked explicitly first.
    for (HWND h : {gamma, beta, a1, a2}) SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Pump(300, nullptr, notify, kNotify);
    auto under = [](POINT p) { return GetAncestor(WindowFromPoint(p), GA_ROOT); };
    // Alpha in front, as a user's click would put it (the user's own window in front, maximised, would cover the
    // strip's place and keep it in). The click is sent only when Alpha is what the pointer is over.
    {
        RECT r{};
        GetWindowRect(a2, &r);
        const POINT p{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        SetCursorPos(p.x, p.y);
        Pump(60, nullptr, notify, kNotify);
        if (under(p) == a2) {
            Button(true);
            Button(false);
            Pump(300, nullptr, notify, kNotify);
        }
        SetCursorPos(centre.x, centre.y);
        // Another window in front (the user is at the machine): the run would measure the user's desktop, not ours.
        if (GetForegroundWindow() != a2) {
            wchar_t cls[64]{};
            GetClassNameW(GetForegroundWindow(), cls, ARRAYSIZE(cls));
            std::printf("[SKIP] the desktop is in use (in front: %ls): Alpha could not be put in front; nothing was measured\n", cls);
            DestroyWindow(notify);
            cleanup();
            return 3;
        }
        Check(true, "Alpha is in front before turning on");
    }
    auto timing = [&](const char* what) {
        const auto& t = mgr.LastSwitch();
        std::printf("       %s: %.1f ms (pictures %.1f, cards %.1f, flights %.1f, apply %.1f); %d flights, %d restored as they land, "
                    "%d cached pictures\n",
                    what, t.Total(), t.pictures_ms, t.cards_ms, t.flights_ms, t.apply_ms, t.flights, t.later, t.from_cache);

    };
    const std::vector<double> marks{30, 100, 180, 260, 340, 460};
    // Turning on waits for the pictures first (up to 0.8 s): its flight comes later.
    const std::vector<double> leave_marks{300, 500, 650, 800, 950, 1100};
    RECT beta_rect{};
    GetWindowRect(beta, &beta_rect);
    auto save_snaps = [&](const wchar_t* prefix) {
        for (const auto& sn : rec.Snaps())
            SavePng(sn.px, sn.w, sn.h, RECT{0, 0, static_cast<LONG>(sn.w), static_cast<LONG>(sn.h)},
                    out / (std::wstring(prefix) + L"-" + std::to_wstring(static_cast<int>(sn.ms)) + L"ms.png"));
    };
    QUERY_USER_NOTIFICATION_STATE quns_before{};
    SHQueryUserNotificationState(&quns_before);
    const RECT flight_area{mon.left, mon.top, beta_rect.right + 16, mon.bottom};   // from the strip to Beta's window
    if (recording) rec.Start(kRed, 1400, leave_marks, band_crop, true, flight_area);
    g_genie_seen = false;
    g_watch_genie = true;
    mgr.SetEnabled(true, mon, Now());
    Pump(1400, &mgr, notify, kNotify);
    const auto leave = recording ? rec.Finish() : std::vector<FrameInfo>{};
    g_watch_genie = false;
    const bool leave_disturbed = g_genie_seen;
    save_snaps(L"leave");
    Pump(500, &mgr, notify, kNotify);
    auto describe = [&](const char* when) {
        const auto* s = mgr.Model().Stage();
        std::printf("       %s: stage %zu windows, strip %zu cards, mode %d; iconic a1=%d a2=%d beta=%d gamma=%d\n", when,
                    s ? s->windows.size() : 0, mgr.Model().Strip().size(), static_cast<int>(mgr.StripMode()), IsIconic(a1) ? 1 : 0,
                    IsIconic(a2) ? 1 : 0, IsIconic(beta) ? 1 : 0, IsIconic(gamma) ? 1 : 0);
        const HWND fg = GetForegroundWindow();
        wchar_t cls[64]{}, title[64]{};
        GetClassNameW(fg, cls, ARRAYSIZE(cls));
        GetWindowTextW(fg, title, ARRAYSIZE(title));
        RECT fr{};
        GetWindowRect(fg, &fr);
        std::printf("       foreground %ls \"%ls\" kind %d zoomed %d at %ld,%ld-%ld,%ld\n", cls, title, static_cast<int>(mgr.Foreground()),
                    IsZoomed(fg) ? 1 : 0, fr.left, fr.top, fr.right, fr.bottom);
        const HWND strip = mgr.View().StripHwnd();
        RECT sr{};
        if (strip) GetWindowRect(strip, &sr);
        std::printf("       strip window %p visible %d at %ld,%ld-%ld,%ld\n", static_cast<void*>(strip), strip && IsWindowVisible(strip) ? 1 : 0,
                    sr.left, sr.top, sr.right, sr.bottom);
    };
    describe("after on");
    timing("turning on, the switch itself");
    auto batch = [&](const char* when) {
        const auto b = mgr.Pictures().LastBatch();
        std::printf("       pictures %s: %d batches, the last %d of %d windows in %.0f ms; Beta %d Gamma %d Alpha %d/%d\n", when,
                    mgr.Pictures().Batches(), b.got, b.asked, b.ms, mgr.HasPicture(beta) ? 1 : 0, mgr.HasPicture(gamma) ? 1 : 0,
                    mgr.HasPicture(a1) ? 1 : 0, mgr.HasPicture(a2) ? 1 : 0);
    };
    batch("after on");
    Check(!IsIconic(a1) && !IsIconic(a2) && IsIconic(beta) && IsIconic(gamma), "on: Alpha stays, Beta and Gamma are tucked away");
    Check(mgr.StripMode() == st::StageView::Mode::Shown, "on: the strip is out over the desktop");
    // Until just before the picture fades into its card (at 0.8 of the flight): 0.72 of it is 98 % of the way.
    const FlightStats ls = Analyse(leave, false, [](const Box& b) { return b.l; }, 420.0 * 0.72);
    PrintSeries("leaving flight (Beta), left edge", leave, [](const Box& b) { return b.l; });
    std::printf("       leaving flight (Beta): %d frames in its first %.0f ms, left edge %ld -> %ld px, largest step %.0f %% of the way, "
                "fastest step %.2f of the ease-out's peak%s\n",
                ls.frames, ls.span_ms, ls.v0, ls.v1, ls.worst_step * 100.0, ls.worst_speed, ls.monotonic ? "" : ", not monotonic");
    std::printf("       another Pulse's 神奇效果 showed during it: %s\n", leave_disturbed ? "yes (kept off Beta's path)" : "no");
    if (recording && judge_smooth) Check(Steady(ls, false), "flight: a window flies steadily into its card");
    else if (recording) std::printf("[SKIP] flight smoothness: this screen shows %.0f frames a second; a 0.42 s flight cannot be judged\n", screen_fps);
    if (recording) Check(MidFlightSeen(leave, beta_rect, false), "flight: the leaving window's picture is seen on its way to the strip");
    if (recording) Check(shot(L"live-strip.png", band_crop), "screenshot: the strip");

    // 2. Hover: the card straightens and its name shows.
    mgr.View().SimulateHover(0);
    Pump(350, &mgr, notify, kNotify);
    if (recording) Check(shot(L"live-hover.png", band_crop), "screenshot: a hovered card");
    mgr.View().SimulateHover(-1);
    Pump(300, &mgr, notify, kNotify);

    // 3. Pick Beta: it flies out of its card to its place, Alpha flies into the strip.
    const auto* bg = mgr.Model().GroupOf(reinterpret_cast<st::WinId>(beta));
    // As a user would: the pointer onto Beta's card (only the cursor moves: no click is sent), a moment's
    // hover, then the click. The hover is when the windows on the stage get their pictures taken.
    std::vector<RECT> card;
    if (bg && mgr.View().CardMinis(bg->id, card) && !card.empty()) {
        SetCursorPos((card.back().left + card.back().right) / 2, (card.back().top + card.back().bottom) / 2);
        Pump(450, &mgr, notify, kNotify);
    }
    batch("after the hover");
    const HWND layer = FindWindowW(L"PulseStageFlights", nullptr);
    Check(layer && IsWindowVisible(layer), "the flight layer waits, up and empty, before the click");
    {
        // The layer is a topmost window as large as the screen bar a pixel: Windows must not take it for a fullscreen
        // app (that would hold back notifications for as long as 台前调度 is on).
        QUERY_USER_NOTIFICATION_STATE q{};
        const bool ok = SUCCEEDED(SHQueryUserNotificationState(&q));
        std::printf("       notification state: %d before turning on, %d with the layer up\n", static_cast<int>(quns_before), static_cast<int>(q));
        if (quns_before == QUNS_BUSY || quns_before == QUNS_RUNNING_D3D_FULL_SCREEN)
            std::printf("[SKIP] fullscreen state: something was already taken for a fullscreen app before turning on\n");
        else Check(ok && q != QUNS_BUSY && q != QUNS_RUNNING_D3D_FULL_SCREEN, "the flight layer is not taken for a fullscreen app");
    }
    // The card itself (Beta's picture, in the strip) is not the flight.
    if (recording) rec.Start(kRed, 900, marks, band_crop, true, flight_area);
    g_genie_seen = false;
    g_watch_genie = true;
    LARGE_INTEGER qf{}, q0{}, q1{};
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q0);
    if (bg) mgr.Pick(bg->id, Now());
    QueryPerformanceCounter(&q1);
    const double pick_ms = 1000.0 * static_cast<double>(q1.QuadPart - q0.QuadPart) / static_cast<double>(qf.QuadPart);
    {
        // Mid-flight, the layer must not take the pointer: a click lands on the window under it.
        const RECT to = [&] { WINDOWPLACEMENT wp{sizeof(wp)}; GetWindowPlacement(beta, &wp); return wp.rcNormalPosition; }();
        const POINT p{(to.left + to.right) / 2, (to.top + to.bottom) / 2};
        Pump(120, &mgr, notify, kNotify);
        const HWND hit = GetAncestor(WindowFromPoint(p), GA_ROOT);
        Check(layer && IsWindowVisible(layer) && hit != layer, "mid-flight: the pointer goes through the flight layer");
        std::printf("       120 ms after the click: Alpha minimised %d/%d, Beta minimised %d\n", IsIconic(a1) ? 1 : 0, IsIconic(a2) ? 1 : 0,
                    IsIconic(beta) ? 1 : 0);
    }
    Pump(900, &mgr, notify, kNotify);
    const auto arrive = recording ? rec.Finish() : std::vector<FrameInfo>{};
    g_watch_genie = false;
    const bool arrive_disturbed = g_genie_seen;
    SetCursorPos(centre.x, centre.y);
    save_snaps(L"arrive");
    Pump(400, &mgr, notify, kNotify);
    Check(!IsIconic(beta) && IsIconic(a1) && IsIconic(a2), "pick: Beta up, Alpha down");
    std::printf("       pick took %.1f ms on the calling thread\n", pick_ms);
    timing("pick");
    Check(pick_ms < 60.0, "pick: the click is answered within 60 ms");
    // Until just before the window comes back under its picture (at 0.95 of the flight): 0.88 is 99.8 % of the way.
    const FlightStats as = Analyse(arrive, true, [](const Box& b) { return b.w(); }, 420.0 * 0.88);
    PrintSeries("arriving flight (Beta), width", arrive, [](const Box& b) { return b.w(); });
    std::printf("       arriving flight (Beta): %d frames in its first %.0f ms (moving %.0f ms after the click), width %ld -> %ld px, "
                "largest step %.0f %% of the way, fastest step %.2f of the ease-out's peak%s\n",
                as.frames, as.span_ms, as.first_ms, as.v0, as.v1, as.worst_step * 100.0, as.worst_speed, as.monotonic ? "" : ", not monotonic");
    std::printf("       another Pulse's 神奇效果 showed during it: %s\n", arrive_disturbed ? "yes (kept off Beta's path)" : "no");
    if (recording && judge_smooth) Check(Steady(as, true), "flight: a picked window grows steadily out of its card");
    else if (recording) std::printf("[SKIP] flight smoothness (pick): this screen shows %.0f frames a second\n", screen_fps);
    if (recording) Check(MidFlightSeen(arrive, beta_rect, false), "flight: the picked window's picture is seen on its way out of its card");
    if (recording) Check(shot(L"live-pick.png", RECT{mon.left, mon.top, mon.right, mon.bottom}), "screenshot: after the pick");

    // 4. Maximised Beta covers the band: the strip slides away.
    ShowWindow(beta, SW_MAXIMIZE);
    Pump(700, &mgr, notify, kNotify);
    Check(mgr.StripMode() == st::StageView::Mode::Hidden, "maximised: the strip makes way");
    ShowWindow(beta, SW_RESTORE);
    Pump(500, &mgr, notify, kNotify);

    // 5. A fullscreen app in front.
    spawn(L"StageLiveCad", L"full", 1, kCad);
    HWND cad = nullptr;
    for (int i = 0; i < 200 && !cad; ++i) { Pump(25, &mgr, notify, kNotify); cad = find(L"StageLiveCad 1"); }
    Pump(300, &mgr, notify, kNotify);
    SetCursorPos(centre.x, centre.y);
    // Input is injected only while the fixture itself is what the pointer is over.
    const bool safe = cad && under(centre) == cad && under(POINT{mon.left, centre.y}) == cad;
    if (!safe) {
        std::printf("[SKIP] fullscreen input steps: the fixture is not under the pointer, nothing was injected\n");
    } else {
        Button(true);   // a click on the fullscreen fixture makes it the foreground, as a user's would
        Button(false);
        Pump(900, &mgr, notify, kNotify);
        Check(GetForegroundWindow() == cad && mgr.Foreground() == st::ForegroundKind::Fullscreen, "fullscreen: the fixture is in front");
        Check(mgr.StripMode() == st::StageView::Mode::Hidden, "fullscreen: the strip is away");
        const HWND fl = FindWindowW(L"PulseStageFlights", nullptr);
        Check(!fl || !IsWindowVisible(fl), "fullscreen: the empty flight layer is down, nothing of ours over the app");
        // 5a. Drawing with the button held, all the way to the edge and past it: nothing comes out.
        Button(true);
        for (int i = 0; i < 40; ++i) { MoveRelative(-std::max<LONG>(20, (centre.x - mon.left) / 30), 0); Pump(15, &mgr, notify, kNotify); }
        for (int i = 0; i < 20; ++i) { MoveRelative(-25, 0); Pump(30, &mgr, notify, kNotify); }
        const bool held_hidden = mgr.StripMode() == st::StageView::Mode::Hidden;
        Button(false);
        Check(held_hidden, "fullscreen: a held button dragged past the edge does not bring the strip out");
        // 5b. Away and back, a rest at the edge: still nothing without the push.
        SetCursorPos(centre.x, centre.y);
        Pump(500, &mgr, notify, kNotify);
        SetCursorPos(mon.left, centre.y);
        Pump(650, &mgr, notify, kNotify);
        Check(mgr.StripMode() == st::StageView::Mode::Hidden, "fullscreen: resting at the edge alone is not enough");
        // 5c. Push past the edge.
        for (int i = 0; i < 12; ++i) { MoveRelative(-12, 0); Pump(20, &mgr, notify, kNotify); }
        Pump(400, &mgr, notify, kNotify);
        Check(mgr.StripMode() == st::StageView::Mode::Overlay, "fullscreen: rest + push brings the strip out over it");
        Check(st::FillsMonitor(cad, mon) && GetForegroundWindow() == cad, "fullscreen: the app keeps its size and the focus");
        {
            // Over the app the strip's window is only its sheet: the band above and below it stays the app's.
            const HWND strip = mgr.View().StripHwnd();
            RECT rb{};
            const int kind = strip ? GetWindowRgnBox(strip, &rb) : ERROR;
            std::printf("       the strip's window region: kind %d, %ld,%ld-%ld,%ld of a %ld px band\n", kind, rb.left, rb.top, rb.right, rb.bottom,
                        band.bottom - band.top);
            Check(kind != ERROR && kind != NULLREGION && rb.bottom - rb.top < (band.bottom - band.top) * 9 / 10,
                  "fullscreen: the strip's window is only the sheet around the cards");
            const POINT above{band.left + (band.right - band.left) / 2, band.top + rb.top - 60};
            Check(rb.top > 80 && under(above) == cad, "fullscreen: above the sheet, the band is the app's (its clicks go to it)");
            Check(mgr.HasSheetBackdrop(), "fullscreen: the sheet's glass has a picture of what is under it");
        }
        if (recording) Check(shot(L"live-fullscreen-reveal.png", band_crop), "screenshot: the strip over the fullscreen app");
        // 5d. Leave: it goes back.
        SetCursorPos(centre.x, centre.y);
        Pump(800, &mgr, notify, kNotify);
        Check(mgr.StripMode() == st::StageView::Mode::Hidden, "fullscreen: moving away puts it back");
    }

    // 6. Off: everything comes back.
    mgr.SetEnabled(false, mon, Now());
    Pump(800, &mgr, notify, kNotify);
    Check(!IsIconic(a1) && !IsIconic(a2) && !IsIconic(beta) && !IsIconic(gamma), "off: every fixture window is back");
    Pump(600, &mgr, notify, kNotify);
    ANIMATIONINFO ai{sizeof(ai), 0};
    SystemParametersInfoW(SPI_GETANIMATION, sizeof(ai), &ai, 0);
    Check(ai.iMinAnimate == anim_before.iMinAnimate, "the system's minimise animation setting is as it was");

    DestroyWindow(notify);
    cleanup();
    std::printf("       desktop duplication was made again %d times; copying and scanning a frame took %.1f ms on average\n", rec.Lost(),
                rec.ProcMs());
    std::printf("Stage live check: %d cases, %d failures -> %ls\n", g_cases, g_fail, out.c_str());
    return g_fail ? 1 : 0;
}
