    static bool PictureLookahead(bool enabled) {
        const auto dir = std::filesystem::absolute(L"bench_data") /
            (L"picture-lookahead-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(dir);
        const auto path = (dir / L"sample.bmp").wstring();
        BITMAPFILEHEADER file = {}; file.bfType = 0x4d42; file.bfOffBits = 54; file.bfSize = 70;
        BITMAPINFOHEADER info = {}; info.biSize = 40; info.biWidth = 2; info.biHeight = 2;
        info.biBitCount = 24; info.biPlanes = 1; info.biSizeImage = 16;
        const uint8_t bgra[16] = {31,91,201,31,91,201,0,0,31,91,201,31,91,201,0,0};
        { std::ofstream stream(std::filesystem::path(path), std::ios::binary);
          stream.write(reinterpret_cast<const char*>(&file),sizeof(file));
          stream.write(reinterpret_cast<const char*>(&info),sizeof(info));
          stream.write(reinterpret_cast<const char*>(bgra),sizeof(bgra)); if (!stream) return false; }
        bool ok = true;
        const auto check = [&](bool value, const char* label) {
            std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label); ok &= value;
        };
        const auto init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        {
            ThumbnailCache cache; cache.SetQuickLookContent(true);
            if (enabled) cache.EnablePictureLookahead();
            const uint64_t modified = 15, size = file.bfSize;
            cache.SetPictureLookahead(path, FILE_ATTRIBUTE_OFFLINE, 128, 3, modified, size);
            cache.SetPictureLookahead(path, 0, 4096, 3, modified, size);
            cache.SetPictureLookahead(L"\\\\localhost\\share\\remote.jpg", 0, 128, 3, modified, size);
            check(!cache.running_, "offline, oversized target and UNC never start a host");
            if (enabled) {
                { auto video = VideoWorkerBudget().TryAcquire();
                  cache.SetPictureLookahead(path, FILE_ATTRIBUTE_NORMAL, 128, 3, modified, size);
                  check(video && !cache.running_, "active video lease suppresses speculative host startup"); }
                auto& budget = preview::SharedDecodeMemoryBudget();
                preview::DecodeMemoryBudget::Lease busy;
                check(budget.Reserve(busy, budget.Limit(), false), "occupy shared decode budget before speculative request");
                cache.SetPictureLookahead(path, FILE_ATTRIBUTE_NORMAL, 128, 3, modified, size);
                bool done = false;
                for (auto end = GetTickCount64() + 10000; !done && GetTickCount64() < end; Sleep(5)) {
                    std::lock_guard lock(cache.mutex_);
                    done = cache.queue_.empty() && !cache.lane_busy_[1];
                }
                { std::lock_guard lock(cache.mutex_);
                  check(done && cache.items_.empty() && cache.pending_.empty(),
                        "host budget denial leaves no bitmap, sticky failure, or foreground wait"); }
                cache.ClearPictureLookahead();
            }
            cache.SetPictureLookahead(path, FILE_ATTRIBUTE_NORMAL, 128, 3, modified, size);
            const auto key = cache.Key(path,128,modified,size);
            bool resident = false;
            if (enabled) {
                const auto deadline = GetTickCount64() + 10000;
                do {
                    { std::lock_guard lock(cache.mutex_);
                      auto it = cache.items_.find(key);
                      if (it != cache.items_.end()) {
                          const auto& item = it->second;
                          resident = !item.failed && item.pixels.size() >= 4 &&
                              item.pixels[0] == 31 && item.pixels[1] == 91 && item.pixels[2] == 201;
                          break;
                      } }
                    Sleep(10);
                } while (GetTickCount64() < deadline);
            }
            check(resident == enabled, enabled ? "isolated host fills exact foreground key and BGR pixels before navigation" :
                "disabled lookahead leaves foreground cold");
            if (enabled && resident) {
                std::lock_guard lock(cache.mutex_);
                cache.max_items_ = 1;
            }
            if (enabled && resident) {
                cache.SetPictureLookahead(path, FILE_ATTRIBUTE_NORMAL, 128, 4, modified+2, size);
                const auto end = GetTickCount64() + 5000;
                bool done = false;
                do {
                    { std::lock_guard lock(cache.mutex_); done = cache.queue_.empty() && !cache.lane_busy_[1]; }
                    if (!done) Sleep(5);
                } while (!done && GetTickCount64() < end);
                std::lock_guard lock(cache.mutex_);
                check(done && cache.items_.size() == 1 && cache.items_.contains(key),
                      "prediction never evicts a resident picture from a full cache");
            }
            cache.ClearPictureLookahead();
            ComPtr<ID3D11Device> d3d; ComPtr<IDXGIDevice> dxgi; ComPtr<ID2D1Device> device; ComPtr<ID2D1DeviceContext> dc;
            HRESULT hr = D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr,0,D3D11_SDK_VERSION,&d3d,nullptr,nullptr);
            if (SUCCEEDED(hr)) hr = d3d->QueryInterface(IID_PPV_ARGS(&dxgi));
            if (SUCCEEDED(hr)) hr = D2D1CreateDevice(dxgi.get(),nullptr,&device);
            if (SUCCEEDED(hr)) hr = device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE,&dc);
            ComPtr<ID2D1Bitmap1> target, readback;
            auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (SUCCEEDED(hr)) hr = dc->CreateBitmap(D2D1::SizeU(32,32),nullptr,0,&props,&target);
            props.bitmapOptions = D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
            if (SUCCEEDED(hr)) hr = dc->CreateBitmap(D2D1::SizeU(32,32),nullptr,0,&props,&readback);
            check(SUCCEEDED(hr), "WARP device, render and readback surfaces");
            if (SUCCEEDED(hr)) {
                dc->SetTarget(target.get()); cache.SetDeviceContext(dc.get()); cache.BeginFrame();
                const auto rect = D2D1::RectF(0,0,32,32);
                dc->BeginDraw();
                const auto first = cache.Draw(dc.get(),rect,path,0,128,4,modified,size,1,nullptr,nullptr,nullptr,true);
                hr = dc->EndDraw();
                check(SUCCEEDED(hr) && first == (enabled ? PreviewDrawResult::Bitmap : PreviewDrawResult::Pending),
                    enabled ? "navigation draws bitmap on its first call" : "cold navigation returns Pending on its first call");
                if (enabled) {
                    dc->BeginDraw(); dc->Clear(D2D1::ColorF(0,0.f));
                    auto fallback = cache.DrawCachedGridThumbnail(dc.get(),rect,path,0,1024,modified,size,1,false,nullptr);
                    hr = dc->EndDraw(); D2D1_MAPPED_RECT mapped{};
                    bool pixel = fallback == PreviewDrawResult::Bitmap && SUCCEEDED(hr) &&
                        SUCCEEDED(readback->CopyFromBitmap(nullptr,target.get(),nullptr)) && SUCCEEDED(readback->Map(D2D1_MAP_OPTIONS_READ,&mapped));
                    if (pixel) {
                        const auto center = mapped.bits + 16 * mapped.pitch + 16 * 4;
                        pixel = center[0] == 31 && center[1] == 91 && center[2] == 201 && center[3] == 255;
                        readback->Unmap();
                    }
                    check(pixel, "hover resident fallback paints the verified GPU pixel at another requested size");
                    check(cache.DrawCachedGridThumbnail(dc.get(),rect,path,0,1024,modified+1,size,1,false,nullptr)
                        != PreviewDrawResult::Bitmap, "cached hover fallback rejects a replaced file");
                }
            }
        }
        if (SUCCEEDED(init)) CoUninitialize();
        std::filesystem::remove(path); std::filesystem::remove(dir);
        return ok;
    }
