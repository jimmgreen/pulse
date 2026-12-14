// stage_capture.h - pictures of windows about to leave the stage, also when other windows cover them.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "host/stage/stage_strip_render.h"

#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace pulse::desktop::stage {

// Windows.Graphics.Capture, one frame per window, all windows at once: what DWM composes for each window
// even where other windows cover it, without the app repainting (PrintWindow makes apps such as AutoCAD
// flicker). Waits at most `timeout_ms` in all; a window without a frame by then gets null. Only where the
// host has an existing borderless capture grant. Otherwise Stage uses its
// visible-window and Dock snapshot fallbacks without creating sessions.
std::vector<std::shared_ptr<StageImage>> CaptureWindowPictures(const std::vector<HWND>& windows, int max_long_edge,
                                                               DWORD timeout_ms);
bool BorderlessWindowCaptureAvailable() noexcept;
// What a monitor shows, only `crop` of it (px from the monitor's top-left): for the glass of the strip's sheet,
// taken while the strip is away. Null when it cannot be taken.
std::shared_ptr<StageImage> CaptureMonitorPicture(HMONITOR monitor, const RECT& crop, int max_long_edge, DWORD timeout_ms);

// CaptureWindowPictures on a thread of its own. The compositor takes 100-400 ms to hand over the first frame
// of a new capture, far too long for a click to wait, so pictures are taken ahead of time and kept. Requests
// made while a batch runs go into the next one; a finished batch is posted to `notify` as `msg` (`tag`).
class PictureWorker {
public:
    struct Result {
        HWND window = nullptr;
        HMONITOR monitor = nullptr;   // a RequestMonitor picture (window null)
        uint64_t taken_ms = 0;   // GetTickCount64() when the batch started: the frame is no older than that
        std::shared_ptr<StageImage> picture;
    };
    PictureWorker() = default;
    ~PictureWorker();
    PictureWorker(const PictureWorker&) = delete;
    PictureWorker& operator=(const PictureWorker&) = delete;

    static bool Available() noexcept { return BorderlessWindowCaptureAvailable(); }
    void SetNotify(HWND notify, UINT msg, WPARAM tag) noexcept;
    void Request(const std::vector<HWND>& windows);
    void RequestMonitor(HMONITOR monitor, const RECT& crop);   // one at a time: a newer request replaces it
    std::vector<Result> Take();
    bool Idle() const;   // nothing queued and no batch running
    struct Batch { int asked = 0, got = 0; double ms = 0; };
    Batch LastBatch() const;   // diagnostics
    int Batches() const;

private:
    struct Shared;
    static void Loop(const std::shared_ptr<Shared>& s);
    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};

}  // namespace pulse::desktop::stage
