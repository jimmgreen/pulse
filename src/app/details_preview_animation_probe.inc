    // Input, decoded dimensions and snapshots all come from the actual embedded viewer.
    template<class Pump, class Check>
    static void Animation(QuickPreviewWindow& p, const Pump& pump, const Check& check, FILE* log,
                          const std::filesystem::path& folder, const wchar_t* name) {
        const auto until = [&](auto predicate, DWORD ms) {
            const auto end = GetTickCount64() + ms;
            while (!predicate() && GetTickCount64() < end) pump(5);
            return predicate();
        };
        const bool started = until([&] { return p.visible() && p.embedded_ && p.item_.name == name &&
            p.animation_started_ && p.frame_count_ == 3 && p.animation_active_; }, 25000);
        check(started, "real sidebar starts a three-frame animation");
        if (!started) { LogState(p,log); return; }
        const auto initial = p.frame_index_;
        auto t = GetTickCount64();
        // Pause on green (index 1), never infer the shown frame from a submitted seek.
        bool progressed = until([&] { return p.frame_index_ != initial && p.animation_active_; }, 6000);
        const auto next_ms = GetTickCount64()-t;
        const bool green = until([&] { return p.frame_index_ == 1 && p.animation_active_; }, 6000);
        check(progressed && green && p.decoded_w_ == 512, "playback advances at playback resolution");
        if (!green) return;
        const auto delay = p.frame_delay_ms_;
        SendMessageW(p.hwnd_, WM_KEYDOWN, VK_SPACE, 0);
        const bool paused = !p.animation_active_ && p.frame_index_ == 1;
        check(paused, "Space pauses the displayed middle frame");
        const auto v = p.ContentRect();
        POINT center{static_cast<LONG>((v.left+v.right)*0.5f),static_cast<LONG>((v.top+v.bottom)*0.5f)};
        POINT screen = center; ClientToScreen(p.hwnd_, &screen);
        const auto fit = p.ImageDest(v);
        SendMessageW(p.hwnd_, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA*11), MAKELPARAM(screen.x,screen.y));
        const bool refined = until([&]{ return p.decoded_w_ == 1152 && p.decoded_h_ == 648; },6000);
        pump(400);
        const auto zoom = p.ImageDest(p.ContentRect());
        const auto stationary_w = p.decoded_w_, stationary_h = p.decoded_h_;
        check(refined && p.frame_index_ == 1 && !p.animation_active_ && zoom.right-zoom.left > 1.5f*(fit.right-fit.left),
              "magnification refines the same paused frame to its source pixels");
        check(Capture(p,(folder / (std::wstring(name)+L".paused.png")).wstring()),"capture paused compositor pixels");
        SendMessageW(p.hwnd_, WM_KEYDOWN, VK_SPACE, 0);
        t = GetTickCount64();
        bool red = until([&]{ return p.frame_index_ == 2 && p.animation_active_ && p.decoded_w_ == 512; },6000);
        const auto resume_ms = GetTickCount64()-t;
        const auto resume_delay = p.frame_delay_ms_;
        check(red, "Space resumes at the next frame and playback budget");
        if (red) check(Capture(p,(folder / (std::wstring(name)+L".resumed.png")).wstring()),"capture resumed compositor pixels");
        fprintf(log,"[ANIMATION] name=%ls first=%u transition_ms=%llu paused_frame=1 delay_ms=%u zoom=%ux%u resumed_frame=%u delay_ms=%u resume_ms=%llu center=%ld,%ld\n",
            name,initial,next_ms,delay,stationary_w,stationary_h,p.frame_index_,resume_delay,resume_ms,center.x,center.y);
        fflush(log);
    }
